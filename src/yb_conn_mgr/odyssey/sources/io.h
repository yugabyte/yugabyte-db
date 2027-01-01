#ifndef ODYSSEY_IO_H
#define ODYSSEY_IO_H

/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

#include <kiwi.h>

typedef struct od_io od_io_t;

struct od_io {
	od_readahead_t readahead;
	machine_cond_t *on_read;
	machine_cond_t *on_write;
	machine_io_t *io;
	/* YB: Propagate non-IO error from any IO method */
	char yb_error[64];
};

static inline void od_io_init(od_io_t *io)
{
	io->io = NULL;
	io->on_read = NULL;
	io->on_write = NULL;
	/* YB */
	io->yb_error[0] = '\0';
	od_readahead_init(&io->readahead);
}

static inline void od_io_free(od_io_t *io)
{
	od_readahead_free(&io->readahead);
	if (io->on_read)
		machine_cond_free(io->on_read);
	if (io->on_write)
		machine_cond_free(io->on_write);
}

static inline char *od_io_error(od_io_t *io)
{
	/* YB: If custom error is present, return that */
	if (io->yb_error[0] != '\0')
		return io->yb_error;
	return machine_error(io->io);
}

static inline int od_io_prepare(od_io_t *io, machine_io_t *io_obj,
				int readahead)
{
	int rc;
	rc = od_readahead_prepare(&io->readahead, readahead);
	if (rc == -1) {
		return -1;
	}

	/* in case we are reusing this io handle, free prev allocated
	 * cond vars
	 */
	if (io->on_read) {
		machine_cond_free(io->on_read);
	}
	if (io->on_write) {
		machine_cond_free(io->on_write);
	}

	io->on_read = machine_cond_create();
	if (io->on_read == NULL)
		return -1;
	io->on_write = machine_cond_create();
	if (io->on_write == NULL)
		return -1;

	io->io = io_obj;

	return 0;
}

static inline int od_io_close(od_io_t *io)
{
	if (io->io == NULL)
		return -1;
	int rc = machine_close(io->io);
	machine_io_free(io->io);
	io->io = NULL;
	return rc;
}

static inline int od_io_attach(od_io_t *io)
{
	return machine_io_attach(io->io);
}

static inline int od_io_detach(od_io_t *io)
{
	return machine_io_detach(io->io);
}

static inline int od_io_poll(od_io_t *io)
{
	return machine_io_poll(io->io);
}

static inline int od_io_read_active(od_io_t *io)
{
	return machine_read_active(io->io);
}

static inline int od_io_read_start(od_io_t *io)
{
	return machine_read_start(io->io, io->on_read);
}

static inline int od_io_read_stop(od_io_t *io)
{
	if (io->io != NULL) {
		return machine_read_stop(io->io);
	}

	return 0;
}

static inline int od_io_write_start(od_io_t *io)
{
	return machine_write_start(io->io, io->on_write);
}

static inline int od_io_write_stop(od_io_t *io)
{
	return machine_write_stop(io->io);
}

/* YB */
static inline int yb_od_io_read_impl(od_io_t *io, char *dest, int size,
				     uint32_t *time_ms, bool yb_total_timeout)
{
	int read_started = 0;
	int pos = 0;
	int rc;
	for (;;) {
		int unread;
		unread = od_readahead_unread(&io->readahead);
		if (unread > 0) {
			int to_read = unread;
			if (to_read > size)
				to_read = size;
			memcpy(dest + pos,
			       od_readahead_pos_read(&io->readahead), to_read);
			size -= to_read;
			pos += to_read;
			od_readahead_pos_read_advance(&io->readahead, to_read);
		}

		/*
		 * YB: Make space to pull new data into buffer in case it has been
		 * exhausted (i.e. exisitng data fully read) by (or before) the read op above.
		 */
		if (unread == 0 || od_readahead_left(&io->readahead) == 0) {
			od_readahead_reuse(&io->readahead);
		}

		if (size == 0)
			break;

		if (!read_started)
			machine_cond_signal(io->on_read);

		for (;;) {
			/* YB */
			uint64_t yb_wait_start_us = 0;
			if (yb_total_timeout && *time_ms != UINT32_MAX) {
				if (*time_ms == 0) {
					snprintf(io->yb_error, sizeof(io->yb_error),
						 "read timeout expired");
					yb_machine_errno_set(ETIMEDOUT);
					return -1;
				}
				yb_wait_start_us = machine_time_us();
			}
			rc = machine_cond_wait(io->on_read, *time_ms);
			/* YB */
			if (yb_wait_start_us != 0) {
				uint64_t yb_waited_ms =
					(machine_time_us() - yb_wait_start_us + 999) /
					1000;
				*time_ms = yb_waited_ms >= *time_ms ?
						   0 :
						   *time_ms - (uint32_t)yb_waited_ms;
			}
			if (rc == -1)
				return -1;

			int left;
			left = od_readahead_left(&io->readahead);

			rc = machine_read_raw(
				io->io, od_readahead_pos(&io->readahead), left);
			if (rc <= 0) {
				/* retry using read condition wait */
				int errno_ = machine_errno();
				if (errno_ == EAGAIN || errno_ == EWOULDBLOCK ||
				    errno_ == EINTR) {
					if (!read_started) {
						rc = od_io_read_start(io);
						if (rc == -1)
							return -1;
						read_started = 1;
					}
					continue;
				}
				/* error or unexpected eof */
				return -1;
			}

			od_readahead_pos_advance(&io->readahead, rc);
			break;
		}
	}

	if (read_started) {
		rc = od_io_read_stop(io);
		if (rc == -1)
			return -1;
	}

	return 0;
}

/* YB */
static inline int od_io_read(od_io_t *io, char *dest, int size,
			     uint32_t time_ms)
{
	return yb_od_io_read_impl(io, dest, size, &time_ms, false);
}

/* YB */
static inline int yb_od_io_read_total(od_io_t *io, char *dest, int size,
				      uint32_t *time_left_ms)
{
	return yb_od_io_read_impl(io, dest, size, time_left_ms, true);
}

static inline machine_msg_t *od_read_startup(od_io_t *io, uint32_t time_ms)
{
	uint32_t header;
	int rc;
	/* YB */
	rc = yb_od_io_read_total(io, (char *)&header, sizeof(header), &time_ms);
	if (rc == -1)
		return NULL;

	/* pre-validate startup header size, actual header parsing will be done by
	 * kiwi_be_read_startup() */
	uint32_t size;
	rc = kiwi_validate_startup_header((char *)&header, sizeof(header),
					  &size);
	if (rc == -1)
		return NULL;

	machine_msg_t *msg;
	msg = machine_msg_create(sizeof(header) + size + 1 /* for extra 0 */);
	if (msg == NULL)
		return NULL;

	char *dest;
	dest = machine_msg_data(msg);
	memcpy(dest, &header, sizeof(header));
	dest += sizeof(header);
	/* zero-terminate for possible not terminated strings */
	dest[size] = '\0';

	/* YB */
	rc = yb_od_io_read_total(io, dest, size, &time_ms);
	if (rc == -1) {
		machine_msg_free(msg);
		return NULL;
	}

	return msg;
}

static inline machine_msg_t *yb_od_read_limited(od_io_t *io, uint32_t time_ms,
						uint32_t max_size,
						bool total_timeout)
{
	kiwi_header_t header;
	int rc;
	/* YB: Reset custom error */
	io->yb_error[0] = '\0';
	rc = yb_od_io_read_impl(io, (char *)&header, sizeof(header), &time_ms,
				total_timeout);
	if (rc == -1)
		return NULL;

	/* pre-validate packet header */
	uint32_t size;
	rc = kiwi_validate_header((char *)&header, sizeof(header), &size);
	/* YB: Return NULL with custom-error in case of message format issue */
	if (rc == -1) {
		snprintf(io->yb_error, sizeof(io->yb_error),
			 "invalid message type 0x%02x or length %u",
			 (unsigned char)header.type, size);
		return NULL;
	}
	if (size > max_size) {
		snprintf(io->yb_error, sizeof(io->yb_error),
			 "message length %u exceeds limit %u", size, max_size);
		return NULL;
	}
	size -= sizeof(uint32_t);

	machine_msg_t *msg;
	msg = machine_msg_create(sizeof(header) + size);
	if (msg == NULL)
		return NULL;

	char *dest;
	dest = machine_msg_data(msg);
	memcpy(dest, &header, sizeof(header));
	dest += sizeof(header);

	rc = yb_od_io_read_impl(io, dest, size, &time_ms, total_timeout);
	if (rc == -1) {
		machine_msg_free(msg);
		return NULL;
	}

	return msg;
}

static inline machine_msg_t *od_read(od_io_t *io, uint32_t time_ms)
{
	return yb_od_read_limited(io, time_ms, UINT32_MAX, false);
}

static inline machine_msg_t *yb_od_read_auth(od_io_t *io, uint32_t time_ms)
{
	return yb_od_read_limited(io, time_ms, PG_MAX_AUTH_TOKEN_LENGTH, true);
}

/*
 * YB: Since machine_write frees up the msg object, we have modified this
 * function to take pointer to pointer. This is to defend against potential
 * double free calls
 */
static inline int od_write(od_io_t *io, machine_msg_t **msg)
{
	int rc = machine_write(io->io, *msg, UINT32_MAX);
	*msg = NULL;
	return rc;
}

#endif /* ODYSSEY_IO_H */
