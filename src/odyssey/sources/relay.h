#ifndef ODYSSEY_RELAY_H
#define ODYSSEY_RELAY_H

/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

#include <odyssey.h>
#include "status.h"

typedef struct od_relay od_relay_t;

// function may rewrite packet here
typedef od_frontend_status_t (*od_relay_on_packet_t)(od_relay_t *, char *data,
						     int size);
typedef void (*od_relay_on_read_t)(od_relay_t *, int size);

struct od_relay {
	int packet;
	int packet_skip;
	uint32_t packet_transmitted;

	machine_msg_t *packet_full;
	int packet_full_pos;
	machine_iov_t *iov;
	machine_cond_t *base;
	od_io_t *src;
	od_io_t *dst;
	od_frontend_status_t error_read;
	od_frontend_status_t error_write;
	od_relay_on_packet_t on_packet;
	void *on_packet_arg;
	od_relay_on_read_t on_read;
	void *on_read_arg;

	/*
	 * YB: When true, this relay's pipeline is suspended. Pending iov data
	 * is still flushed to the destination, but no further packets are read
	 * from src->readahead. Used by the wait-RFQ-after-Sync feature to
	 * keep the client->server relay parked just past a Sync until the
	 * backend's ReadyForQuery has been forwarded back to the client.
	 */
	bool yb_paused;
};

static inline od_frontend_status_t od_relay_read(od_relay_t *relay);

static inline void od_relay_init(od_relay_t *relay, od_io_t *io)
{
	relay->packet = 0;
	relay->packet_skip = 0;
	relay->packet_full = NULL;
	relay->packet_full_pos = 0;
	relay->iov = NULL;
	relay->base = NULL;
	relay->src = io;
	relay->dst = NULL;
	relay->error_read = OD_UNDEF;
	relay->error_write = OD_UNDEF;
	relay->on_packet = NULL;
	relay->on_packet_arg = NULL;
	relay->on_read = NULL;
	relay->on_read_arg = NULL;
	relay->yb_paused = false;
}

static inline void od_relay_free(od_relay_t *relay)
{
	if (relay->packet_full) {
		machine_msg_free(relay->packet_full);
	}

	if (relay->iov) {
		machine_iov_free(relay->iov);
	}
}

static inline bool od_relay_data_pending(od_relay_t *relay)
{
	char *current = od_readahead_pos_read(&relay->src->readahead);
	char *end = od_readahead_pos(&relay->src->readahead);
	return current < end;
}

static inline int od_relay_is_client_termination(od_relay_t *relay)
{
	/*
	 * YB: Upstream returns 0 here unless relay->mode is
	 * OD_RELAY_MODE_CLIENT_TO_SERVER. There is no relay mode here, and only
	 * the client relay is stepped with no destination. Instead, return 0 in
	 * the middle of a packet, where the next byte is not a packet type.
	 */
	if (relay->packet != 0) {
		return 0;
	}

	return od_readahead_next_byte_is(&relay->src->readahead,
					 (uint8_t)KIWI_FE_TERMINATE);
}

static inline od_frontend_status_t
yb_od_relay_start_init(od_relay_t *relay, machine_cond_t *base,
	       od_frontend_status_t error_read,
	       od_frontend_status_t error_write, od_relay_on_read_t on_read,
	       void *on_read_arg, od_relay_on_packet_t on_packet,
	       void *on_packet_arg)
{
	relay->error_read = error_read;
	relay->error_write = error_write;
	relay->on_packet = on_packet;
	relay->on_packet_arg = on_packet_arg;
	relay->on_read = on_read;
	relay->on_read_arg = on_read_arg;
	relay->base = base;

	if (relay->iov == NULL) {
		relay->iov = machine_iov_create();
	}
	if (relay->iov == NULL) {
		return OD_EOOM;
	}

	/*
	 * YB: Ensure that there is never a wait on the "base" condition variable
	 * before this propogation occurs, this can lead to race conditions where
	 * signals to the condition variable can either be lost or lead to incorrect
	 * wakeup of threads.
	 */
	machine_cond_propagate(relay->src->on_read, base);
	machine_cond_propagate(relay->src->on_write, base);

	return OD_OK;
}

static inline od_frontend_status_t
yb_od_relay_start_io(od_relay_t *relay, bool reserve_session_server_connection)
{
	int rc;
	rc = od_io_read_start(relay->src);
	if (rc == -1)
		return relay->error_read;

	// If there is no new data from client we must reset read condition
	// to avoid attaching to a new server connection

	if (machine_cond_try(relay->src->on_read)) {
		rc = od_relay_read(relay);
		if (rc != OD_OK)
			return rc;
		// signal machine condition immidiatelly if we are not requested for pending data wait
		if (od_likely(!reserve_session_server_connection ||
			      od_relay_data_pending(relay))) {
			// Seems like some data arrived
			machine_cond_signal(relay->src->on_read);
		}
	}

	return OD_OK;
}

/*
 * YB: Separate the initialization of the relay from the beginning of client<->server IO
 * operations to provide more control over signalling of condition variables. This can be
 * useful to wait on server responses using custom queries instead of pipelining them to be
 * read with the server response from client operations. Note that in this case, the
 * function machine_cond_propagate() signals the "base" condition variable if applicable,
 * which could lead to sync issues when attempting to wait on it.
 */
static inline od_frontend_status_t
od_relay_start(od_relay_t *relay, machine_cond_t *base,
	       od_frontend_status_t error_read,
	       od_frontend_status_t error_write, od_relay_on_read_t on_read,
	       void *on_read_arg, od_relay_on_packet_t on_packet,
	       void *on_packet_arg, bool reserve_session_server_connection)
{
	od_frontend_status_t status;
	status = yb_od_relay_start_init(relay, base, error_read, error_write, on_read,
			       on_read_arg, on_packet, on_packet_arg);
	if (status != OD_OK)
		return status;

	status = yb_od_relay_start_io(relay, reserve_session_server_connection);
	return status;
}

static inline void od_relay_attach(od_relay_t *relay, od_io_t *dst)
{
	assert(relay->dst == NULL);
	relay->dst = dst;
}

static inline void od_relay_detach(od_relay_t *relay)
{
	if (!relay->dst)
		return;
	od_io_write_stop(relay->dst);
	relay->dst = NULL;
}

static inline int od_relay_stop(od_relay_t *relay)
{
	od_relay_detach(relay);
	od_io_read_stop(relay->src);
	return 0;
}

// Skip relaying custom packets back to the client
static inline int yb_od_skip_relay(char *data)
{
	kiwi_header_t *header;
	header = (kiwi_header_t *)data;
	if (header->type == YB_CONN_MGR_PARAMETER_STATUS)
		return 1;
	return 0;
}

// YB: We want to always process full packets, so commenting this out
#ifndef YB_SUPPORT_FOUND
static inline int od_relay_full_packet_required(char *data)
{
	kiwi_header_t *header;
	header = (kiwi_header_t *)data;
	if (header->type == KIWI_BE_PARAMETER_STATUS ||
	    header->type == KIWI_BE_READY_FOR_QUERY ||
	    header->type == KIWI_BE_ERROR_RESPONSE ||
	    header->type == KIWI_FE_PARSE || header->type == KIWI_FE_BIND ||
	    header->type == KIWI_FE_DESCRIBE)
		return 1;
	return 0;
}
#endif

static inline od_frontend_status_t od_relay_on_packet_msg(od_relay_t *relay,
							  machine_msg_t *msg)
{
	int rc;
	od_frontend_status_t status;
	char *data = machine_msg_data(msg);
	int size = machine_msg_size(msg);

	status = relay->on_packet(relay, data, size);

	/* YB: skip relaying of custom packets back to the client */
	if (yb_od_skip_relay(data)) {
		machine_msg_free(msg);
		return OD_OK;
	}

	switch (status) {
	case OD_OK:
	/* fallthrough */
	case OD_DETACH:
	/* fallthrough */
	case OD_WAIT_SYNC:
		rc = machine_iov_add(relay->iov, msg);
		if (rc == -1)
			return OD_EOOM;
		break;
	case OD_SKIP:
		status = OD_OK;
	/* fallthrough */
		yb_od_attribute_fallthrough;
	default:
		machine_msg_free(msg);
		break;
	}
	return status;
}

static inline od_frontend_status_t od_relay_on_packet(od_relay_t *relay,
						      char *data, int size)
{
	int rc;
	od_frontend_status_t status;
	status = relay->on_packet(relay, data, size);

	/* skip relaying of custom packets back to the client */
	if (yb_od_skip_relay(data)) {
		relay->packet_skip = 1;
		return OD_OK;
	}

	switch (status) {
	case OD_OK:
		/* fallthrough */
	case OD_DETACH:
		/* fallthrough */
	case OD_WAIT_SYNC:
		rc = machine_iov_add_pointer(relay->iov, data, size);
		if (rc == -1)
			return OD_EOOM;
		break;
	case OD_SKIP:
		relay->packet_skip = 1;
		status = OD_OK;
		break;
	default:
		break;
	}

	return status;
}

__attribute__((hot)) static inline od_frontend_status_t
od_relay_process(od_relay_t *relay, int *progress, char *data, int size)
{
	*progress = 0;

	/* on packet start */
	int rc;
	if (relay->packet == 0) {
		if (size < (int)sizeof(kiwi_header_t))
			return OD_UNDEF;

		uint32_t body;
		rc = kiwi_validate_header(data, sizeof(kiwi_header_t), &body);
		if (rc != 0)
			return OD_ESYNC_BROKEN;

		body -= sizeof(uint32_t);

		int total = sizeof(kiwi_header_t) + body;
		if (size >= total) {
			*progress = total;
			return od_relay_on_packet(relay, data, total);
		}

		*progress = size;

		relay->packet = total - size;
		relay->packet_skip = 0;

		/* YB: Always process full packets */
#ifndef YB_SUPPORT_FOUND
		rc = od_relay_full_packet_required(data);
		if (!rc)
			return od_relay_on_packet(relay, data, size);
#endif

		relay->packet_full = machine_msg_create(total);
		if (relay->packet_full == NULL)
			return OD_EOOM;
		char *dest;
		dest = machine_msg_data(relay->packet_full);
		memcpy(dest, data, size);
		relay->packet_full_pos = size;
		return OD_OK;
	}

	/* chunk */
	int to_parse = relay->packet;
	if (to_parse > size)
		to_parse = size;
	*progress = to_parse;
	relay->packet -= to_parse;

	if (relay->packet_full) {
		char *dest;
		dest = machine_msg_data(relay->packet_full);
		memcpy(dest + relay->packet_full_pos, data, to_parse);
		relay->packet_full_pos += to_parse;
		if (relay->packet > 0) {
			return OD_OK;
		}

		machine_msg_t *msg = relay->packet_full;
		relay->packet_full = NULL;
		relay->packet_full_pos = 0;
		return od_relay_on_packet_msg(relay, msg);
	}

	if (relay->packet_skip)
		return OD_OK;
	rc = machine_iov_add_pointer(relay->iov, data, to_parse);
	if (rc == -1)
		return OD_EOOM;

	return OD_OK;
}

static inline od_frontend_status_t od_relay_pipeline(od_relay_t *relay)
{
	/*
	 * YB: Early exit if this relay is already paused to handle spurious wakeups.
	 * These can happen since epoll is running on a separate thread.
	 */
	if (relay->yb_paused)
		return OD_OK;

	char *current = od_readahead_pos_read(&relay->src->readahead);
	char *end = od_readahead_pos(&relay->src->readahead);
	while (current < end) {
		int progress;
		od_frontend_status_t rc;
		rc = od_relay_process(relay, &progress, current, end - current);
		current += progress;
		od_readahead_pos_read_advance(&relay->src->readahead, progress);
		if (rc != OD_OK) {
			if (rc == OD_UNDEF)
				rc = OD_OK;
			/*
			 * YB: on_packet just processed a Sync and asked us to
			 * park. Mark the relay as paused so subsequent calls
			 * short-circuit, and bubble OD_WAIT_SYNC up to
			 * od_relay_step. The src read stays armed until the
			 * readahead is full (see yb_od_relay_stop_read_if_stuck()).
			 * Bytes after the Sync stay in src->readahead and will
			 * be processed once yb_resume_client_relay() resumes us.
			 */
			if (rc == OD_WAIT_SYNC)
				relay->yb_paused = true;
			return rc;
		}
	}
	return OD_OK;
}

static inline od_frontend_status_t od_relay_read(od_relay_t *relay)
{
	int to_read;
	to_read = od_readahead_left(&relay->src->readahead);
	if (to_read == 0)
		return OD_OK;

	char *pos;
	pos = od_readahead_pos(&relay->src->readahead);

	int rc;
	rc = machine_read_raw(relay->src->io, pos, to_read);
	if (rc <= 0) {
		/* retry */
		int errno_ = machine_errno();
		if (errno_ == EAGAIN || errno_ == EWOULDBLOCK ||
		    errno_ == EINTR)
			return OD_OK;
		/* error or eof */
		return relay->error_read;
	}

	od_readahead_pos_advance(&relay->src->readahead, rc);

	/* update recv stats */
	relay->on_read(relay, rc);

	return OD_OK;
}

static inline od_frontend_status_t od_relay_write(od_relay_t *relay)
{
	assert(relay->dst);

	if (!machine_iov_pending(relay->iov))
		return OD_OK;

	int rc;
	rc = machine_writev_raw(relay->dst->io, relay->iov);
	if (rc < 0) {
		/* retry or error */
		int errno_ = machine_errno();
		if (errno_ == EAGAIN || errno_ == EWOULDBLOCK ||
		    errno_ == EINTR)
			return OD_OK;
		return relay->error_write;
	}

	return OD_OK;
}

/*
 * YB: Stop reading the source once its readahead is full and cannot drain
 * (the iov is stuck on a full destination, or the relay is paused after a
 * Sync). The socket would stay readable under level-triggered epoll while
 * od_relay_read() reads nothing, so the worker would spin. The read is
 * restarted when the iov drains or by yb_resume_client_relay().
 */
static inline int yb_od_relay_stop_read_if_stuck(od_relay_t *relay)
{
	if (od_readahead_left(&relay->src->readahead) > 0)
		return 0;
	if (!relay->yb_paused && !machine_iov_pending(relay->iov))
		return 0;
	return od_io_read_stop(relay->src);
}

static inline od_frontend_status_t od_relay_step(od_relay_t *relay)
{
	/* on read event */
	int rc;
	if (machine_cond_try(relay->src->on_read)) {
		/*
		 * YB: Upstream reads here with od_relay_read_pending_aware()
		 * (odyssey 535a27e), which also signals on_read when the
		 * readahead is full but the io still has pending bytes (e.g. TLS
		 * data buffered by OpenSSL), so that they are not left unread.
		 * That is not ported here, so plain od_relay_read() is used. YB
		 * handles those pending bytes after od_readahead_reuse() below.
		 */
		rc = od_relay_read(relay);
		if (rc != OD_OK)
			return rc;

		if (relay->dst == NULL) {
			/* signal to retry on read logic */
			machine_cond_signal(relay->src->on_read);

			/*
			 * if this is client termination msg,
			 * then do no attach - just stop the client
			 */
			if (od_relay_is_client_termination(relay)) {
				return OD_STOP;
			}

			return OD_ATTACH;
		}

		rc = od_relay_pipeline(relay);

		/*
		 * YB: Signal dst->on_write here so the Sync queued in iov
		 * gets flushed to the server (otherwise we'd never get the
		 * matching ReadyForQuery and we'd deadlock). The pause only
		 * stops processing: the client is still read until the
		 * readahead is full.
		 */
		if (rc == OD_WAIT_SYNC) {
			if (machine_iov_pending(relay->iov))
				machine_cond_signal(relay->dst->on_write);
			if (yb_od_relay_stop_read_if_stuck(relay) == -1)
				return relay->error_read;
			return rc;
		}

		if (rc != OD_OK)
			return rc;

		if (machine_iov_pending(relay->iov)) {
			/* try to optimize write path and handle it right-away */
			machine_cond_signal(relay->dst->on_write);
		} else {
			od_readahead_reuse(&relay->src->readahead);
			/*
			 * YB: If the read above found the readahead full, it read
			 * nothing and the on_read signal is used up. Bytes buffered
			 * by TLS do not wake the poller, so signal on_read again, or
			 * they are never read. Signal only when the readahead has
			 * room, so the next od_relay_read() can read the pending
			 * bytes.
			 * Upstream fixed this in 535a27e by signalling from
			 * od_relay_read() whenever the readahead is full, which here
			 * would busy-loop while the relay is paused after a Sync.
			 */
			if (od_readahead_left(&relay->src->readahead) > 0 &&
			    yb_machine_tls_read_pending(relay->src->io))
				machine_cond_signal(relay->src->on_read);
		}
	}

	if (relay->dst == NULL)
		return OD_OK;

	/* on write event */
	if (machine_cond_try(relay->dst->on_write)) {
		rc = od_relay_write(relay);
		if (rc != OD_OK)
			return rc;

		if (!machine_iov_pending(relay->iov)) {
			rc = od_io_write_stop(relay->dst);
			if (rc == -1)
				return relay->error_write;

			od_readahead_reuse(&relay->src->readahead);

			/*
			 * YB: A full readahead (paused after a Sync, with bytes
			 * still unprocessed) leaves the read stopped until
			 * yb_resume_client_relay().
			 */
			if (od_readahead_left(&relay->src->readahead) > 0) {
				rc = od_io_read_start(relay->src);
				if (rc == -1)
					return relay->error_read;
			} else if (!relay->yb_paused) {
				machine_cond_signal(relay->src->on_read);
			}
		} else {
			rc = od_io_write_start(relay->dst);
			if (rc == -1)
				return relay->error_write;
		}
	}

	/* After the write attempt, so a relay that just drained is not stopped. */
	if (yb_od_relay_stop_read_if_stuck(relay) == -1)
		return relay->error_read;

	return OD_OK;
}

static inline od_frontend_status_t od_relay_flush(od_relay_t *relay)
{
	if (relay->dst == NULL)
		return OD_OK;

	if (!machine_iov_pending(relay->iov))
		return OD_OK;

	int rc;
	rc = od_relay_write(relay);
	if (rc != OD_OK)
		return rc;

	if (!machine_iov_pending(relay->iov))
		return OD_OK;

	rc = od_io_write_start(relay->dst);
	if (rc == -1)
		return relay->error_write;

	for (;;) {
		if (!machine_iov_pending(relay->iov))
			break;

		machine_cond_wait(relay->dst->on_write, UINT32_MAX);

		rc = od_relay_write(relay);
		if (rc != OD_OK) {
			od_io_write_stop(relay->dst);
			return rc;
		}
	}

	rc = od_io_write_stop(relay->dst);
	if (rc == -1)
		return relay->error_write;

	return OD_OK;
}

#endif /* ODYSSEY_RELAY_H */
