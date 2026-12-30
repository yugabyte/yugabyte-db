
/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

#include <arpa/inet.h>
#include <assert.h>

#include <errno.h>
#include <sys/socket.h>
#include <unistd.h>

#include <kiwi.h>
#include <machinarium.h>
#include <odyssey.h>

#define YB_SHMEM_KEY_FORMAT "shmkey="

/*
 * YB: Polling interval between non-blocking read attempts while waiting for
 * the PG backend to close its socket
 */
#define YB_BACKEND_DRAIN_SLEEP_US 1000u
#define YB_EXITING_BACKEND_MAX_READS_PER_TICK 64

void od_backend_close(od_server_t *server)
{
	assert(server->route == NULL);
	assert(server->io.io == NULL);
	assert(server->tls == NULL);
	server->is_transaction = 0;
	server->yb_sticky_connection = false;
	server->reset_timeout = false;
	server->idle_time = 0;
	kiwi_key_init(&server->key);
	kiwi_key_init(&server->key_client);
	od_server_free(server);
}

static inline int od_backend_terminate(od_server_t *server)
{
	machine_msg_t *msg;
	msg = kiwi_fe_write_terminate(NULL);
	if (msg == NULL)
		return -1;

#ifndef YB_SUPPORT_FOUND
	return od_write(&server->io, &msg);
#else // YB_SUPPORT_FOUND

	/*
	 * YB: Use a direct write() on the raw fd instead of machine_write()
	 * since this function is called with locks held and we can't
	 * yield the coroutine here.
	 */
	int fd = machine_fd(server->io.io);
	void *data = machine_msg_data(msg);
	int size = machine_msg_size(msg);
	ssize_t rc = write(fd, data, size);
	machine_msg_free(msg);
	return (rc == size) ? 0 : -1;
#endif // YB_SUPPORT_FOUND
}

/*
 * YB: Gives current time of monotonic clock. This is to be preferred over
 * machine_time_us() for implementing timeouts within a single function, as
 * the machinarium function only updates time after coroutine has yielded
 */
static inline uint64_t yb_monotonic_time_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ull + ts.tv_nsec / 1000ull;
}

/*
 * YB: Drain the backend socket until the PG backend closes it (EOF). This is
 * required to avoid the race condition in which PG hasn't freed up the PGPROC
 * slot and we try to create a new connection. Since PG closes the socket after
 * freeing up the slot, we rely on that.
 *
 * The caller always proceeds with od_io_close() when we return -- the drain is
 * a best-effort wait.
 */
static inline bool yb_od_backend_drain_until_eof(od_server_t *server)
{
	od_instance_t *instance = server->global->instance;
	od_io_t *io = &server->io;
	char buf[256];
	int rc;
	uint64_t timeout_ms = instance->config.yb_backend_drain_timeout_ms;

	/* 0 skips the synchronous wait. */
	if (timeout_ms == 0)
		return false;

	uint64_t start_us = yb_monotonic_time_us();
	bool backend_closed = false;

	/*
	 * Will be called with locks held, make sure to not call any function that
	 * can yield the coroutine
	 */
	for (;;) {
		uint64_t elapsed_us = yb_monotonic_time_us() - start_us;
		if (elapsed_us >= timeout_ms * 1000llu) {
			od_debug(&instance->logger, "backend-drain", NULL,
				 server, "drain timed out after %" PRIu64 " us",
				 elapsed_us);
			rc = -1;
			break;
		}

		rc = machine_read_raw(io->io, buf, sizeof(buf));
		if (rc == 0) {
			od_debug(&instance->logger, "backend-drain", NULL,
				 server, "drain complete (EOF) after %" PRIu64 " us",
				 yb_monotonic_time_us() - start_us);
			backend_closed = true;
			break;
		}
		if (rc > 0)
			continue;

		/* rc == -1 */
		int errno_ = machine_errno();
		if (errno_ != EAGAIN && errno_ != EWOULDBLOCK &&
		    errno_ != EINTR) {
			/*
			 * Real socket error -- the connection is already
			 * broken. Treat as drained.
			 */
			od_debug(&instance->logger, "backend-drain", NULL,
				 server,
				 "drain ended with errno=%d after %" PRIu64 " us",
				 errno_, yb_monotonic_time_us() - start_us);
			backend_closed = true;
			break;
		}

		/* Sleep briefly between reads to avoid spinning on CPU. */
		usleep(YB_BACKEND_DRAIN_SLEEP_US);
	}

	od_debug(&instance->logger, "backend-drain", NULL, server,
		 "finished draining, rc=%d, elapsed=%d us", (int)rc,
		 (int)(yb_monotonic_time_us() - start_us));
	return backend_closed;
}

void yb_hold_backend_slot(od_server_t *server)
{
	od_instance_t *instance = server->global->instance;
	od_router_t *router = server->global->router;

	assert(server->yb_slot_claimed && !server->yb_backend_exited);
	server->yb_slot_claimed = false;

	yb_exiting_backend_t *backend = NULL;
	if (server->yb_exiting_fd != -1)
		backend = malloc(sizeof(*backend));
	if (backend == NULL) {
		od_error(&instance->logger, "backend", NULL, server,
			 "cannot track exit of backend (%s), releasing its connection slot now",
			 server->yb_exiting_fd == -1 ? "dup failed" :
						       "out of memory");
		if (server->yb_exiting_fd != -1)
			close(server->yb_exiting_fd);
		server->yb_exiting_fd = -1;
		yb_release_backend_slot(router);
		return;
	}
	backend->fd = server->yb_exiting_fd;
	server->yb_exiting_fd = -1;
	od_list_init(&backend->link);

	pthread_mutex_lock(&router->yb_exiting_backends_lock);
	od_list_append(&router->yb_exiting_backends, &backend->link);
	pthread_mutex_unlock(&router->yb_exiting_backends_lock);

	od_log(&instance->logger, "backend", NULL, server,
	       "backend did not exit within %d ms, holding its connection slot until it does",
	       (int)instance->config.yb_backend_drain_timeout_ms);
}

int yb_backend_release_slots_of_exited(od_router_t *router)
{
	char buf[4096];
	int released = 0;
	od_list_t *i, *n;

	pthread_mutex_lock(&router->yb_exiting_backends_lock);
	od_list_foreach_safe(&router->yb_exiting_backends, i, n)
	{
		yb_exiting_backend_t *backend =
			od_container_of(i, yb_exiting_backend_t, link);
		ssize_t rc;
		int reads = 0;
		while ((rc = recv(backend->fd, buf, sizeof(buf),
				  MSG_DONTWAIT)) > 0 &&
		       ++reads < YB_EXITING_BACKEND_MAX_READS_PER_TICK)
			;
		if (rc > 0)
			continue;
		if (rc == -1 && (errno == EAGAIN || errno == EWOULDBLOCK ||
				 errno == EINTR))
			continue;
		close(backend->fd);
		od_list_unlink(&backend->link);
		free(backend);
		yb_release_backend_slot(router);
		released++;
	}
	pthread_mutex_unlock(&router->yb_exiting_backends_lock);

	if (released > 0) {
		od_instance_t *instance = router->global->instance;
		od_debug(&instance->logger, "backend", NULL, NULL,
			 "released %d slots of exited backends", released);
	}
	return released;
}

void yb_backend_free_exiting(od_router_t *router)
{
	od_list_t *i, *n;
	od_list_foreach_safe(&router->yb_exiting_backends, i, n)
	{
		yb_exiting_backend_t *backend =
			od_container_of(i, yb_exiting_backend_t, link);
		close(backend->fd);
		free(backend);
	}
	od_list_init(&router->yb_exiting_backends);
	pthread_mutex_destroy(&router->yb_exiting_backends_lock);
}

void od_backend_close_connection(od_server_t *server)
{
	/* YB */
	yb_od_backend_close_connection(server, true);
}

void yb_od_backend_close_connection(od_server_t *server,
				    bool release_slot_if_acquired)
{
	/* YB NOTE: Log the type of the backend being closed. */
	od_instance_t *instance = server->global->instance;
	od_debug(&instance->logger, "backend", NULL, server,
		"closing %s backend connection",
		server->yb_auth_backend ? "auth" : "regular");

	server->yb_backend_exited = true;

	/* failed to connect to endpoint, so notring to do */
	if (server->io.io == NULL) {
		/* YB NOTE: Cleanup error_connect and tls even if we cannot connect */
		goto cleanup;
	}
	if (machine_connected(server->io.io)) {
		errno = 0;
		int rc = od_backend_terminate(server);
		if (rc == -1) {
			int errno_ = errno;
			server->yb_backend_exited =
				errno_ == EPIPE || errno_ == ECONNRESET;
			od_log(&instance->logger, "backend", NULL, server,
			       "failed to send Terminate, errno=%d, skipping drain",
			       errno_);
		} else {
			/*
			 * YB: Wait for backend to close socket. Dup the fd and save it so
			 * that the fd used by machinarium can be safely cleaned up and we
			 * use the new FD to check for socket closure
			 */
			server->yb_backend_exited =
				yb_od_backend_drain_until_eof(server);
		}
		if (!server->yb_backend_exited && server->yb_slot_claimed) {
			server->yb_exiting_fd = dup(machine_fd(server->io.io));
			if (server->yb_exiting_fd != -1)
				shutdown(server->yb_exiting_fd, SHUT_WR);
		}
	}

	od_io_close(&server->io);

cleanup:
	if (server->error_connect) {
		machine_msg_free(server->error_connect);
		server->error_connect = NULL;
	}

	if (server->tls) {
		machine_tls_free(server->tls);
		server->tls = NULL;
	}

	/*
	 * YB: Release the backend slot after the connection is closed, but only
	 * if this server actually claimed one. Servers created for cancel
	 * requests, logical replication, etc. never claim slots.
	 */
	if (!release_slot_if_acquired || !server->yb_slot_claimed)
		return;
	if (!server->yb_backend_exited) {
		yb_hold_backend_slot(server);
		return;
	}
	yb_release_backend_slot((od_router_t *)server->global->router);
	server->yb_slot_claimed = false;
}

/* YB: Max bytes of key data to hex-dump per log line (300 * 3 chars = 900, fits in OD_LOGLINE_MAXLEN). */
#define YB_OD_HEX_BYTES_PER_LINE 300

/* YB: Log a binary key as both text (up to first NUL) and full hex dump (split across lines). */
static void yb_od_log_key_hexdump(od_logger_t *logger, char *context,
				   od_server_t *server, int index,
				   const char *key, size_t key_len)
{
	od_error(logger, context, NULL, server,
		 "  [%d] text: %s", index, key);

	size_t offset = 0;
	while (offset < key_len) {
		char hexbuf[OD_LOGLINE_MAXLEN];
		size_t pos = 0;
		size_t line_end = offset + YB_OD_HEX_BYTES_PER_LINE;
		if (line_end > key_len)
			line_end = key_len;
		for (size_t j = offset; j < line_end; j++) {
			pos += snprintf(hexbuf + pos, sizeof(hexbuf) - pos,
					"%02x ", (unsigned char)key[j]);
		}
		od_error(logger, context, NULL, server,
			 "  [%d] hex (%zu bytes, offset %zu): %s",
			 index, key_len, offset, hexbuf);
		offset = line_end;
	}
}

void yb_evict_prep_stmt_by_keyhash(od_server_t *server, char *context, yb_od_hash_64_t keyhash)
{
	od_instance_t *instance = server->global->instance;
	od_hashmap_elt_t *matched_keys = NULL;
	int matched_count = 0;
	if (yb_od_hashmap_find_key_and_remove(server->prep_stmts, keyhash,
						&matched_keys, &matched_count)) {
		server->yb_prep_stmt_count -= matched_count;
		if (matched_count > 1) {
			od_error(&instance->logger, context, NULL, server,
				 "Got a hashmap collision for %016" PRIx64
				 ". Evicted %d entries:",
				 keyhash, matched_count);
			for (int i = 0; i < matched_count; i++) {
				yb_od_log_key_hexdump(&instance->logger,
						      context, server, i,
						      (const char *)matched_keys[i].data,
						      matched_keys[i].len);
				free(matched_keys[i].data);
			}
			free(matched_keys);
		} else {
			od_debug(&instance->logger, context, NULL, server,
				 "Evicted %016" PRIx64 " hashmap entry from server",
				 keyhash);
		}
	}
}

void od_backend_evict_server_hashmap(od_server_t *server, char *context, char *data, 
		uint32_t size)
{
	od_instance_t *instance = server->global->instance;
	od_debug(&instance->logger, context, NULL, server, "evicting hashmap entry from server");

	char *keyhash_str;
	uint32_t keyhash_str_len;
	int rc = kiwi_fe_read_yb_server_keyhash(data, size, &keyhash_str, &keyhash_str_len);
	if (rc == -1) {
		od_error(&instance->logger, context, NULL, server, 
			"failed to parse error message from server");
		return;
	}
	yb_od_hash_64_t keyhash = strtoull(keyhash_str, NULL, 16);
	yb_evict_prep_stmt_by_keyhash(server, context, keyhash);
}

static void yb_backend_record_prep_stmt(od_server_t *server, char *context,
					char *orig_name,
					uint32_t orig_name_len,
					char *description,
					uint32_t description_len, int refcnt)
{
	od_instance_t *instance = server->global->instance;
	od_client_t *client = server->client;

	int server_key_len = 0;
	char *server_key = yb_prepare_server_key(
		orig_name, orig_name_len, description, description_len,
		&server_key_len);
	if (server_key == NULL) {
		od_error(&instance->logger, context, client, server,
			 "failed to allocate server key, "
			 "skipping prep_stmts update");
		return;
	}

	yb_od_hash_64_t keyhash =
		yb_od_murmur_hash_64(server_key, server_key_len);
	od_hashmap_elt_t key_desc = { server_key, server_key_len };

	od_hashmap_elt_t value = { &refcnt, sizeof(int) };
	od_hashmap_elt_t *value_ptr = &value;

	if (od_hashmap_insert(server->prep_stmts, keyhash, &key_desc,
			      &value_ptr) == 0) {
		yb_lru_on_new_insert(server, keyhash, &key_desc);
		od_debug(&instance->logger, context, client, server,
			 "recorded %016" PRIx64 " in server prep_stmts",
			 keyhash);
	} else
		yb_lru_on_cache_hit(server, keyhash, &key_desc);
	free(server_key);
}

static void yb_backend_set_client_unnamed_prep_stmt(od_server_t *server,
						    char *context,
						    char *stmt_name,
						    char *description,
						    uint32_t description_len)
{
	od_instance_t *instance = server->global->instance;
	od_client_t *client = server->client;

	if (client == NULL)
		return;

	yb_prepared_statement_free(&client->yb_unnamed_prep_stmt);

	if (yb_prepared_statement_alloc(&client->yb_unnamed_prep_stmt,
					stmt_name, strlen(stmt_name) + 1,
					description, description_len) == -1)
		od_error(&instance->logger, context, client, server,
			 "failed to allocate unnamed prepared statement state");
}

static void yb_backend_clear_client_unnamed_prep_stmt(od_server_t *server)
{
	od_client_t *client = server->client;

	if (client == NULL)
		return;

	yb_prepared_statement_free(&client->yb_unnamed_prep_stmt);
}

void yb_backend_handle_close_complete(od_server_t *server, char *context)
{
	od_instance_t *instance = server->global->instance;
	yb_od_parse_queue_t *parse_queue = &server->parse_queue;

	if (yb_od_parse_queue_empty(parse_queue)) {
		od_error(&instance->logger, context, server->client, server,
			 "Received CloseComplete with empty queue");
		return;
	}

	yb_od_parse_queue_entry_t entry;
	if (yb_od_parse_queue_peek(parse_queue, &entry) == -1) {
		od_error(&instance->logger, context, server->client, server,
			 "Received CloseComplete, error in peeking in queue");
		return;
	}

	switch (entry.kind) {
	case YB_PARSE_QUEUE_NAMED_CLOSE:
	case YB_PARSE_QUEUE_PORTAL_CLOSE:
		break;
	case YB_PARSE_QUEUE_UNNAMED_CLOSE:
		yb_backend_clear_client_unnamed_prep_stmt(server);
		break;
	default:
		od_error(
			&instance->logger, context, server->client, server,
			"unexpected parse queue entry kind %d on CloseComplete",
			entry.kind);
		break;
	}

	if (yb_od_parse_queue_dequeue(parse_queue) != 0)
		od_error(&instance->logger, context, server->client, server,
			 "failed to dequeue parse queue on CloseComplete");
}

void yb_backend_handle_query_ack(od_server_t *server, char *context)
{
	od_instance_t *instance = server->global->instance;
	yb_od_parse_queue_t *parse_queue = &server->parse_queue;

	if (yb_od_parse_queue_empty(parse_queue)) {
		od_error(&instance->logger, context, server->client, server,
			 "Received YbQueryAck with empty queue");
		return;
	}

	yb_od_parse_queue_entry_t entry;
	if (yb_od_parse_queue_peek(parse_queue, &entry) == -1) {
		od_error(&instance->logger, context, server->client, server,
			 "Received YbQueryAck, error in peeking in queue");
		return;
	}

	if (entry.kind != YB_PARSE_QUEUE_QUERY)
		od_error(&instance->logger, context, server->client, server,
			 "unexpected parse queue entry kind %d on YbQueryAck",
			 entry.kind);
	else
		yb_backend_clear_client_unnamed_prep_stmt(server);

	if (yb_od_parse_queue_dequeue(parse_queue) != 0)
		od_error(&instance->logger, context, server->client, server,
			 "failed to dequeue parse queue on YbQueryAck");
}

int yb_backend_update_prep_stmt(od_server_t *server, char *context, char *data,
				uint32_t size, YbParseType *yb_parse_type)
{
	od_instance_t *instance = server->global->instance;

	char *stmt_name;
	char *description;
	uint32_t description_len;
	char *orig_name;
	uint32_t orig_name_len;
	char wire_parse_type;

	int rc = kiwi_fe_read_yb_parse_complete(data, size, &wire_parse_type,
						&stmt_name, &description,
						&description_len, &orig_name,
						&orig_name_len);
	if (rc == -1) {
		od_error(&instance->logger, context, server->client, server,
			 "failed to read yb parse complete packet");
		return -1;
	}

	*yb_parse_type = (YbParseType)wire_parse_type;

	switch (*yb_parse_type) {
	case YB_PARSE_NORMAL:
		/* YB_PARSE_NORMAL is only used for unnamed prep stmts */
		if (stmt_name[0] != '\0') {
			od_error(
				&instance->logger, context, server->client,
				server,
				"Unexpected named prep stmt %s, orig name %.*s found for YB_PARSE_NORMAL",
				stmt_name, orig_name_len, orig_name);
			break;
		}
		yb_backend_set_client_unnamed_prep_stmt(server, context,
							stmt_name, description,
							description_len);
		break;
	case YB_PARSE_REDEPLOY:
		if (orig_name[0] == '\0') {
			yb_backend_set_client_unnamed_prep_stmt(
				server, context, stmt_name, description,
				description_len);
			break;
		}
		yb_backend_record_prep_stmt(server, context, orig_name,
					    orig_name_len, description,
					    description_len, 1);
		break;
	case YB_PARSE_FORCE:
		yb_backend_record_prep_stmt(server, context, orig_name,
					    orig_name_len, description,
					    description_len, 0);
		break;
	case YB_UNNAMED_PARSE_FAILED:
		if (orig_name[0] == '\0')
			yb_backend_clear_client_unnamed_prep_stmt(server);
		break;
	default:
		od_error(&instance->logger, context, server->client, server,
			 "unexpected YbParse type %d", *yb_parse_type);
		return -1;
	}

	if (yb_od_parse_queue_dequeue(&server->parse_queue) != 0) {
		od_error(&instance->logger, context, server->client, server,
			 "failed to dequeue parse queue");
		return -1;
	}
	return 0;
}

/*
 * YB: Encode the client's leaf certificate for transport in a startup packet.
 *
 * Startup packet parameters are NUL terminated strings while the certificate is
 * DER, so it travels base64 encoded and Postgres decodes it back into an X509
 * to derive the CN/DN itself. On success returns a NUL terminated string owned
 * by the caller and stores its size, including the terminator, in arg_len.
 *
 * Returning NULL is not fatal. Postgres then sees a connection that presented
 * no certificate and rejects it if the matching hba rule requires one, so the
 * failure stays closed while rules that do not involve certificates keep
 * working.
 */
char *yb_encode_client_cert(od_client_t *client, int *arg_len)
{
	od_instance_t *instance;
	od_logger_t *logger;

	*arg_len = 0;

	if (client == NULL || client->yb_client_cert_der == NULL)
		return NULL;

	instance = client->global->instance;
	if (!instance->config.yb_cert_auth)
		return NULL;

	logger = &instance->logger;

	/* Runtime settable, so read it once. */
	int max_cert_size = instance->config.yb_max_client_cert_size;
	if (client->yb_client_cert_der_len > max_cert_size) {
		od_error(logger, "client cert", client, NULL,
			 "client certificate is %d bytes, above the %d byte limit "
			 "set by ysql_conn_mgr_max_client_cert_size, not forwarding it",
			 client->yb_client_cert_der_len, max_cert_size);
		return NULL;
	}

	int dst_len = pg_b64_enc_len(client->yb_client_cert_der_len) + 1;
	char *encoded = malloc(dst_len);
	if (encoded == NULL) {
		od_error(logger, "client cert", client, NULL,
			 "failed to allocate %d bytes for the client certificate",
			 dst_len);
		return NULL;
	}

	int encoded_len = pg_b64_encode((const uint8_t *)client->yb_client_cert_der,
					client->yb_client_cert_der_len, encoded,
					dst_len);
	if (encoded_len < 0) {
		od_error(logger, "client cert", client, NULL,
			 "failed to encode the client certificate");
		free(encoded);
		return NULL;
	}
	encoded[encoded_len] = '\0';

	*arg_len = encoded_len + 1;
	return encoded;
}

/*
 * YB: Check that the startup packet built from argv fits in the
 * MAX_STARTUP_PACKET_LENGTH that Postgres accepts. Postgres drops a larger one
 * without a reply, which the client sees as a bare EOF, so reject it here and
 * tell the logical client why. Returns -1 if it does not fit.
 *
 * The client's own packet is already capped at that limit, but conn mgr adds
 * its reserved parameters and the base64 client certificate to it.
 */
int yb_check_startup_packet_size(od_client_t *client, int argc,
				 kiwi_fe_arg_t *argv, int cert_len)
{
	size_t size = yb_kiwi_fe_startup_message_body_size(argc, argv);
	if (size <= PQ_SMALL_MESSAGE_LIMIT)
		return 0;

	od_instance_t *instance = client->global->instance;
	od_error(&instance->logger, "startup", client, NULL,
		 "startup packet for postgres is %zu bytes, above its limit of %d "
		 "bytes (client certificate in the packet, base64 encoded: %d "
		 "bytes), rejecting the client",
		 size, PQ_SMALL_MESSAGE_LIMIT, cert_len);
	od_frontend_fatal(
		client, KIWI_PROGRAM_LIMIT_EXCEEDED,
		"startup packet too large: %zu bytes with the parameters Connection Manager "
		"adds, above the limit of %d bytes. Send fewer or shorter startup "
		"parameters%s",
		size, PQ_SMALL_MESSAGE_LIMIT,
		cert_len > 0 ? ", or a smaller client certificate" : "");
	client->yb_startup_rejected = true;
	return -1;
}

/*
 * YB: Base64 encode the tls-server-end-point hash of the certificate conn mgr
 * presented to client, for the YB_YCM_SERVER_CERT_HASH startup parameter.
 * Returns NULL when there is none, e.g. the logical connection is not TLS;
 * Postgres then does not offer SCRAM-SHA-256-PLUS. The caller frees the
 * result.
 */
char *yb_encode_server_cert_hash(od_client_t *client, int *encoded_cert_len)
{
	unsigned char hash[YB_SERVER_CERT_HASH_MAX_LEN];
	int hash_len = 0;

	*encoded_cert_len = 0;

	if (client == NULL || !client->startup.yb_ssl_established)
		return NULL;

	od_instance_t *instance = client->global->instance;

	int rc = yb_machine_io_get_server_cert_hash(client->io.io, hash,
						    &hash_len);
	if (rc == -1 || hash_len <= 0) {
		od_log(&instance->logger, "server cert hash", client, NULL,
		       "WARNING: could not compute server certificate hash; "
		       "SCRAM-SHA-256-PLUS will not be offered");
		return NULL;
	}
	if (rc == 1)
		od_error(&instance->logger, "server cert hash", client, NULL,
		         "WARNING: server certificate hash not cached for this TLS "
		         "context, computed from the session certificate");

	int dst_len = pg_b64_enc_len(hash_len) + 1;
	char *encoded = malloc(dst_len);
	if (encoded == NULL)
		return NULL;

	int encoded_len = pg_b64_encode(hash, hash_len, encoded,
					dst_len);
	if (encoded_len < 0) {
		free(encoded);
		return NULL;
	}
	encoded[encoded_len] = '\0';

	*encoded_cert_len = encoded_len + 1;
	return encoded;
}

void od_backend_error(od_server_t *server, char *context, char *data,
		      uint32_t size)
{
	od_instance_t *instance = server->global->instance;
	kiwi_fe_error_t error;

	od_client_t *yb_server_client = server->client;
	od_client_t *yb_external_client = (yb_server_client->yb_is_authenticating) ?
					 yb_server_client->yb_external_client :
					 yb_server_client;

	int rc;
	rc = kiwi_fe_read_error(data, size, &error);
	if (rc == -1) {
		od_error(&instance->logger, context, yb_external_client, server,
			 "failed to parse error message from server");
		return;
	}

	od_error(&instance->logger, context, yb_external_client, server, "%s %s %s",
		 error.severity, error.code, error.message);

	if (error.detail) {
		od_error(&instance->logger, context, yb_external_client, server,
			 "DETAIL: %s", error.detail);
	}

	/* catch and store error to be forwarded later if we are in deploy phase */
	if (od_server_in_deploy(server)) {
		od_client_t* client = (od_client_t*) (yb_external_client);
		client->deploy_err = (kiwi_fe_error_t *) malloc(sizeof(kiwi_fe_error_t));
		kiwi_fe_read_error(data, size, client->deploy_err);
	}

	if (error.hint) {
		od_error(&instance->logger, context, yb_external_client, server,
			 "HINT: %s", error.hint);
	}
}

int od_backend_ready(od_server_t *server, char *data, uint32_t size)
{
	int status;
	int rc;

	/* YB: Mark the role's routes inactive if YbObjectDropped was received. */
	yb_apply_dropped_object(server);

	rc = kiwi_fe_read_ready(data, size, &status);
	if (rc == -1)
		return -1;

	// We piggyback the stickiness bit 'i' from the response message
	// to be absorbed by odyssey, which then in turn makes the connection
	// sticky, and then assumes the usual code workflow of being outside the 
	// transaction block.
	if (status == 'I' || status == 'i') {
		od_route_t *route = server->route;
		if (status == 'i') {
			if(!yb_is_control_pool(server->route)) {
				/* increment only if becoming sticky for the first time */
				if (!server->yb_sticky_connection) {
					/*
					 * YB: guard the route-shared sticky counter with the route
					 * lock. od_router_attach/od_router_detach mutate the same
					 * counter under this lock, so an unlocked update here races
					 * with connection churn (e.g. on ysql lease loss).
					 */
					od_route_lock(route);
					route->server_pool.yb_count_sticky++;
					od_route_unlock(route);
				}

				server->yb_sticky_connection = true;
			}
			*kiwi_header_data((kiwi_header_t *)data) = 'I';
		} else {
			/* decrement only if transitioning from sticky to unsticky */
			if (server->yb_sticky_connection) {
				od_route_lock(route);
				route->server_pool.yb_count_sticky--;
				od_route_unlock(route);
			}
			server->yb_sticky_connection = false;
		}
		/* no active transaction */
		server->is_transaction = 0;
	} else if (status == 'T' || status == 'E') {
		/* in active transaction or in interrupted
		 * transaction block */
		server->is_transaction = 1;
	}

	/* update server sync reply state */
	od_server_sync_reply(server);
	return 0;
}

static int yb_read_client_id_from_notice_pkt(od_client_t *client,
					     od_server_t *server,
					     od_instance_t *instance,
					     machine_msg_t *msg)
{
	kiwi_fe_error_t hint;
	int rc = -1;

	/* Received a NOTICE packet, it can be the HINT containing the client id */
	rc = kiwi_fe_read_notice(machine_msg_data(msg), machine_msg_size(msg),
				&hint);
	if (rc == -1) {
		od_error(&instance->logger, "read clientid", client, server,
			 "failed to parse notice message from server");
		return -1;
	}

	/*
	 * If the HINT contains the client id, store it. Ignore the data otherwise.
	 */
	char *data = hint.hint;
	if (data != NULL &&
		strncmp(data, YB_SHMEM_KEY_FORMAT, strlen(YB_SHMEM_KEY_FORMAT)) == 0) {
		assert(client->client_id == 0);
		client->client_id = atoi(data + strlen(YB_SHMEM_KEY_FORMAT));
	}

	return 0;
}

static inline int yb_send_parameter_status_async(od_relay_t *relay, char *name,
						 int name_len, char *value,
						 int value_len)
{
	machine_msg_t *msg = kiwi_be_write_parameter_status(
		NULL, name, name_len, value, value_len);
	if (msg == NULL) {
		return -1;
	}
	int rc = machine_iov_add(relay->iov, msg);
	if (rc != 0) {
		return -1;
	}
	return 0;
}

static inline int yb_send_parameter_status_sync(od_io_t *io, char *name,
						int name_len, char *value,
						int value_len)
{
	machine_msg_t *msg = kiwi_be_write_parameter_status(
		NULL, name, name_len, value, value_len);
	if (msg == NULL) {
		return -1;
	}
	int rc = od_write(io, &msg);
	if (rc != 0) {
		return -1;
	}
	return 0;
}

static inline int64_t yb_parse_logical_client_version(char *value)
{
	char *endptr;
	long long parsed_lcv;

	errno = 0;
	parsed_lcv = strtoll(value, &endptr, 10);
	if (errno != 0 || endptr == value || *endptr != '\0')
		return -1;

	return (int64_t)parsed_lcv;
}

static inline int od_backend_startup(od_server_t *server,
				     kiwi_params_t *route_params,
				     od_client_t *client)
{
	od_instance_t *instance = server->global->instance;
	od_route_t *route = server->route;

	bool is_authenticating = client->yb_is_authenticating;
	char db_name[64], user_name[64];
	int db_name_len, user_name_len;
	char yb_logical_conn_type[2];

	if (is_authenticating)
	{
		/*
		 * While authenticating, the client parameter refers to the internal
		 * control-connection client while this yb_external_client is the
		 * original client that has made the connection to the connection
		 * manager.
		 */
		assert(client->yb_external_client != NULL);
		assert(instance->config.yb_use_auth_backend);

		/*
		 * Read and use the database and user values from the client instead of
		 * the route since the route will have the user, db of the control pool.
		 * See yb_auth_via_auth_backend for more.
		 */
		strcpy(db_name, (char *)client->startup.database.value);
		db_name_len = client->startup.database.value_len;

		strcpy(user_name, (char *)client->startup.user.value);
		user_name_len = client->startup.user.value_len;

		yb_logical_conn_type[0] = (client->yb_external_client->startup.yb_ssl_established) ?
					  YB_LOGICAL_ENCRYPTED_CONN :
					  YB_LOGICAL_UNENCRYPTED_CONN;
	}
	else
	{
		strcpy(db_name, (char *)route->yb_database_name);
		db_name_len = route->yb_database_name_len + 1;

		strcpy(user_name, (char *)route->yb_user_name);
		user_name_len = route->yb_user_name_len + 1;

		/*
		 * The connection between connection manager and the backend is always
		 * unencrypted.
		 */
		yb_logical_conn_type[0] = YB_LOGICAL_UNENCRYPTED_CONN;
	}
	yb_logical_conn_type[1] = '\0';

	od_client_t *external_client = client->yb_external_client;
	int argc = 0;
	const int max_default_args = 32;
	int num_startup_args =
		external_client ? external_client->yb_startup_settings.size : 0;
	char *yb_client_cert = NULL;
	int yb_client_cert_len = 0;
	char *yb_server_cert_hash = NULL;
	int yb_server_cert_hash_len = 0;

	kiwi_fe_arg_t *argv = malloc(sizeof(kiwi_fe_arg_t) *
				     (max_default_args + 2 * num_startup_args));

	yb_kiwi_set_fe_arg(&argv[argc++], YB_NAME_AND_SIZEOF("user"));
	yb_kiwi_set_fe_arg(&argv[argc++], user_name, user_name_len);
	yb_kiwi_set_fe_arg(&argv[argc++], YB_NAME_AND_SIZEOF("database"));
	yb_kiwi_set_fe_arg(&argv[argc++], db_name, db_name_len);
	yb_kiwi_set_fe_arg(&argv[argc++],
		YB_NAME_AND_SIZEOF(YB_YCM_USE_TSERVER_KEY_AUTH));
	yb_kiwi_set_fe_arg(&argv[argc++], is_authenticating ? "0" : "1", 2);
	yb_kiwi_set_fe_arg(&argv[argc++],
			YB_NAME_AND_SIZEOF(YB_YCM_IS_CLIENT_YSQLCONNMGR));
	yb_kiwi_set_fe_arg(&argv[argc++], "1", 2);
	yb_kiwi_set_fe_arg(&argv[argc++],
			   YB_NAME_AND_SIZEOF(YB_YCM_AUTHONLY));
	yb_kiwi_set_fe_arg(&argv[argc++], is_authenticating ? "1" : "0", 2);
	yb_kiwi_set_fe_arg(&argv[argc++],
			   YB_NAME_AND_SIZEOF(YB_YCM_IS_CONTROL_CONN));
	yb_kiwi_set_fe_arg(&argv[argc++],
			yb_is_control_pool(server->route) ? "1" : "0", 2);

	if (route->id.physical_rep) {
		yb_kiwi_set_fe_arg(&argv[argc++],
				   YB_NAME_AND_SIZEOF("replication"));
		yb_kiwi_set_fe_arg(&argv[argc++], YB_NAME_AND_SIZEOF("on"));
	} else if (route->id.logical_rep) {
		yb_kiwi_set_fe_arg(&argv[argc++],
				   YB_NAME_AND_SIZEOF("replication"));
		yb_kiwi_set_fe_arg(&argv[argc++],
				   YB_NAME_AND_SIZEOF("database"));
	}

	/* write auth backend specific parameters. */
	if (is_authenticating) {
		/* override the remote host sent to the auth backend. */
		yb_kiwi_set_fe_arg(&argv[argc++],
				   YB_NAME_AND_SIZEOF(YB_YCM_AUTH_REMOTE_HOST));
		yb_kiwi_set_fe_arg(&argv[argc++], client->yb_client_address,
				   strlen(client->yb_client_address) + 1);

		/* send the connection type to the auth backend. */
		yb_kiwi_set_fe_arg(&argv[argc++],
				   YB_NAME_AND_SIZEOF(YB_YCM_LOGICAL_CONN_TYPE));
		yb_kiwi_set_fe_arg(&argv[argc++], yb_logical_conn_type, 2);

		/*
		 * Forward the certificate of the client that connected to the
		 * connection manager, so that Postgres can read its CN/DN.
		 */
		yb_client_cert = yb_encode_client_cert(external_client,
						       &yb_client_cert_len);
		if (yb_client_cert != NULL) {
			yb_kiwi_set_fe_arg(
				&argv[argc++],
				YB_NAME_AND_SIZEOF(YB_YCM_CLIENT_CERT));
			yb_kiwi_set_fe_arg(&argv[argc++], yb_client_cert,
					   yb_client_cert_len);
		}

		/* Forward the server certificate hash for SCRAM channel binding. */
		yb_server_cert_hash = yb_encode_server_cert_hash(
			external_client, &yb_server_cert_hash_len);
		if (yb_server_cert_hash != NULL) {
			yb_kiwi_set_fe_arg(
				&argv[argc++],
				YB_NAME_AND_SIZEOF(YB_YCM_SERVER_CERT_HASH));
			yb_kiwi_set_fe_arg(&argv[argc++], yb_server_cert_hash,
					   yb_server_cert_hash_len);
		}

		/* send the logical client's addr/port to the auth backend. */
		if (external_client->yb_ycm_client_addr[0] != '\0') {
			yb_kiwi_set_fe_arg(
				&argv[argc++],
				YB_NAME_AND_SIZEOF(YB_YCM_CLIENT_ADDR));
			yb_kiwi_set_fe_arg(
				&argv[argc++], external_client->yb_ycm_client_addr,
				strlen(external_client->yb_ycm_client_addr) + 1);
			yb_kiwi_set_fe_arg(
				&argv[argc++],
				YB_NAME_AND_SIZEOF(YB_YCM_CLIENT_PORT));
			yb_kiwi_set_fe_arg(
				&argv[argc++], external_client->yb_ycm_client_port,
				strlen(external_client->yb_ycm_client_port) + 1);
		}

		/* send the addr/port the logical client connected to. */
		if (external_client->yb_ycm_server_addr[0] != '\0') {
			yb_kiwi_set_fe_arg(
				&argv[argc++],
				YB_NAME_AND_SIZEOF(YB_YCM_SERVER_ADDR));
			yb_kiwi_set_fe_arg(
				&argv[argc++], external_client->yb_ycm_server_addr,
				strlen(external_client->yb_ycm_server_addr) + 1);
			yb_kiwi_set_fe_arg(
				&argv[argc++],
				YB_NAME_AND_SIZEOF(YB_YCM_SERVER_PORT));
			yb_kiwi_set_fe_arg(
				&argv[argc++], external_client->yb_ycm_server_port,
				strlen(external_client->yb_ycm_server_port) + 1);
		}
	}

	/*
	 * Must follow every reserved parameter: Postgres rejects reserved names
	 * after it, which is where the logical client's settings go.
	 */
	yb_kiwi_set_fe_arg(&argv[argc++], YB_NAME_AND_SIZEOF(YB_YCM_INTERNAL_END));
	yb_kiwi_set_fe_arg(&argv[argc++], "", 1);

	/* We only allocated max_default_args spaces for these variables, so assert that */
	assert(argc <= max_default_args);

	if (is_authenticating) {
		/*
		 * Also send external client's startup packet settings in the startup packet
		 * to auth backend
		 */
		kiwi_var_t *startup_vars =
			external_client->yb_startup_settings.vars;
		for (int i = 0; i < external_client->yb_startup_settings.size;
		     ++i) {
			yb_kiwi_set_fe_arg(&argv[argc++], startup_vars[i].name,
					   startup_vars[i].name_len);
			yb_kiwi_set_fe_arg(&argv[argc++], startup_vars[i].value,
					   startup_vars[i].value_len);
		}
	}

	/*
	 * Only the auth backend startup carries the logical client's settings and
	 * certificate, the packet of a regular backend is small and bounded.
	 */
	machine_msg_t *msg = NULL;
	if (!is_authenticating ||
	    yb_check_startup_packet_size(external_client, argc, argv,
					 yb_client_cert_len) == 0)
		msg = kiwi_fe_write_startup_message(NULL, argc, argv);
	free(argv);
	if (yb_client_cert != NULL)
		free(yb_client_cert);
	if (yb_server_cert_hash != NULL)
		free(yb_server_cert_hash);
	if (msg == NULL)
		return -1;
	int rc;
	rc = od_write(&server->io, &msg);
	if (rc == -1) {
		od_error(&instance->logger, "startup", NULL, server,
			 "write error: %s", od_io_error(&server->io));
		return -1;
	}

	/* update request count and sync state */
	od_server_sync_request(server, 1);

	while (1) {
		msg = od_read(&server->io, UINT32_MAX);
		if (msg == NULL) {
			od_error(&instance->logger, "startup", NULL, server,
				 "read error: %s", od_io_error(&server->io));
			return -1;
		}

		kiwi_be_type_t type = *(char *)machine_msg_data(msg);
		od_debug(&instance->logger, "startup", NULL, server,
			 "received packet type: %s",
			 kiwi_be_type_to_string(type));

		switch (type) {
		case KIWI_BE_READY_FOR_QUERY:
			od_backend_ready(server, machine_msg_data(msg),
					 machine_msg_size(msg));
			machine_msg_free(msg);
			return 0;
		case KIWI_BE_AUTHENTICATION:
			rc = od_auth_backend(server, msg, client);
			/*
			 * Skip freeing the message in case of authentication backend.
			 * In case of auth backend, od_auth_backend itself will free the
			 * message after forwarding the packet to the client.
			 */
			if (!is_authenticating)
				machine_msg_free(msg);
			if (rc == -1)
				return -1;
			break;
		case KIWI_BE_BACKEND_KEY_DATA:
			rc = kiwi_fe_read_key(machine_msg_data(msg),
					      machine_msg_size(msg),
					      &server->key);
			machine_msg_free(msg);
			if (rc == -1) {
				od_error(
					&instance->logger, "startup", NULL,
					server,
					"failed to parse BackendKeyData message");
				return -1;
			}
			break;
		case KIWI_BE_PARAMETER_STATUS:
			od_error(
				&instance->logger, "startup", NULL, server,
				"Did not expect ParameterStatus 'S' packet from Postgres, refusing to parse");
			return -1;
		case YB_CONN_MGR_PARAMETER_STATUS: {
			char *name;
			uint32_t name_len;
			char *value;
			uint32_t value_len;
			char flags;
			rc = kiwi_fe_read_yb_parameter(machine_msg_data(msg),
						       machine_msg_size(msg),
						       &name, &name_len, &value,
						       &value_len, &flags);
			if (rc == -1) {
				machine_msg_free(msg);
				od_error(
					&instance->logger, "startup", NULL,
					server,
					"failed to parse ParameterStatus message");
				return -1;
			}

			od_debug(
				&instance->logger,
				is_authenticating ? "auth" : "startup", NULL,
				server,
				"Received YbParameterStatus, name: %.*s, value: %.*s, flags: 0x%X",
				name_len, name, value_len, value, flags);

			/* Parse the yb_logical_client_version to store it in server */
			if (strlen(name) == 25 &&
			    strcmp(YB_LOGICAL_CLIENT_VERSION_STR, name) == 0) {
				int64_t parsed_lcv =
					yb_parse_logical_client_version(value);
				if (parsed_lcv == -1) {
					od_error(
						&instance->logger, "startup",
						NULL, server,
						"failed to parse yb_logical_client_version: %.*s",
						value_len, value);
					machine_msg_free(msg);
					return -1;
				}
				server->yb_logical_client_version = parsed_lcv;
				yb_od_router_expire_stale_lcv_servers(
					server->global->router,
					server->yb_logical_client_version);
				machine_msg_free(msg);
				break;
			}

			/* Explicitly ignoring these variables. We don't want to replay these */
			if ((name_len == sizeof(YB_YCM_IS_CLIENT_YSQLCONNMGR) &&
			     strcmp(name, YB_YCM_IS_CLIENT_YSQLCONNMGR) == 0) ||
			    (name_len == sizeof(YB_YCM_USE_TSERVER_KEY_AUTH) &&
			     strcmp(name, YB_YCM_USE_TSERVER_KEY_AUTH) == 0)) {
				machine_msg_free(msg);
				break;
			}

			if (is_authenticating &&
			    flags & YB_PARAM_STATUS_REPORT_ENABLED) {
				/*
				 * We only care about reported variables when
				 * auth backend starts
				 */
				int rc = yb_send_parameter_status_sync(
					&client->yb_external_client->io, name,
					name_len, value, value_len);
				if (rc != 0) {
					od_error(
						&instance->logger, "auth", NULL,
						server,
						"Unable to send ParameterStatus for GUC %.*s to client",
						name_len, name);
					machine_msg_free(msg);
					return rc;
				}
				yb_client_param_status_sent(
					client->yb_external_client, name,
					name_len, value, value_len);
			}

			if (is_authenticating) {
				if (flags &
				     YB_PARAM_STATUS_SOURCE_STARTUP) {
					/*
					 * The parameters here are the ones set by the startup packet in
					 * the auth backend. These are the parameters that have to be replayed
					 * in a transactional backend to get the same impact as the client's
					 * startup packet.
					 * See od_frontend_setup_params() for more details.
					 */
					yb_kiwi_vars_update_reported(
						&client->yb_external_client
							 ->yb_vars_startup,
						name, name_len, value,
						value_len,
				flags & YB_PARAM_STATUS_SKIP_CHECK_ON_REPLAY);
				}

				/*
				 * A startup value, or with no flags a default of the
				 * role, database or server.
				 */
				if (strcmp("idle_session_timeout", name) == 0)
					yb_client_set_idle_session_timeout(
						client->yb_external_client,
						value);
			} else if ((name_len != sizeof("session_authorization") ||
				strncmp(name, "session_authorization", name_len))) {
				// set server parameters, ignore startup session_authorization
				// session_authorization is sent by the server during startup,
				// if not ignored, will make every connection sticky
				if (flags &

				     YB_PARAM_STATUS_SOURCE_STARTUP)
					yb_kiwi_vars_update_reported(
						&server->yb_vars_default, name,
						name_len, value, value_len,
				flags & YB_PARAM_STATUS_SKIP_CHECK_ON_REPLAY);
				else if (flags &
					 YB_PARAM_STATUS_USERSET_OR_SUSET_SOURCE_SESSION)
					yb_kiwi_vars_update_reported(
						&server->yb_vars_session, name,
						name_len, value, value_len,
				flags & YB_PARAM_STATUS_SKIP_CHECK_ON_REPLAY);
			}

			if ((name_len != sizeof("session_authorization") ||
				strncmp(name, "session_authorization", name_len)) &&
				route_params) {
				// skip volatile params
				// we skip in_hot_standby here because it may change
				// during connection lifetime, if server was
				// promoted
				if (name_len != sizeof("in_hot_standby") ||
					strncmp(name, "in_hot_standby", name_len)) {
					kiwi_param_t *param;
					param = kiwi_param_allocate(name, name_len, value, value_len);
					if (param)
						kiwi_params_add(route_params, param);
				}
			}

			machine_msg_free(msg);
			break;
		}
		case KIWI_BE_NOTICE_RESPONSE: {
#ifdef YB_GUC_SUPPORT_VIA_SHMEM
			/*
			 * Store the client_id from the notice packet during authentication
			 * if received.
			 */
			if (is_authenticating) {
				rc = yb_read_client_id_from_notice_pkt(
					client->yb_external_client, server,
					instance, msg);
				if (rc == -1) {
					machine_msg_free(msg);
					return -1;
				}
			}
#endif
			od_client_t *client_to_forward = NULL;
			if (is_authenticating)
				client_to_forward = client->yb_external_client;
			else if (client != NULL)
				client_to_forward = client;

			if (client_to_forward != NULL) {
				rc = od_write(&client_to_forward->io, &msg);
				if (rc < 0) {
					od_error(
						&instance->logger,
						"startup notice-response",
						client_to_forward, server,
						"write error while forwarding notice-response packet: %s",
						od_io_error(
							&client_to_forward->io));
				/*
				 * YB: Don't return -1 here. The client may have
				 * disconnected, but the backend connection is still
				 * valid. Failing to forward an informational
				 * NoticeResponse should not abort startup and tear
				 * down the backend.
				 */
					break;
				}
			} else {
				machine_msg_free(msg);
			}
			break;
		}
		case YB_KIWI_BE_FATAL_FOR_LOGICAL_CONNECTION:
				yb_handle_fatalforlogicalconnection_pkt(
					is_authenticating ? client->yb_external_client : client,
					server);
			machine_msg_free(msg);
			return -1;
		case KIWI_BE_ERROR_RESPONSE:
			od_backend_error(server, "startup",
					 machine_msg_data(msg),
					 machine_msg_size(msg));
			server->error_connect = msg;
			return -1;
		case YB_OID_DETAILS:
			if (is_authenticating)
				/* Read the oid details */
				rc = yb_handle_oid_pkt_client(instance, client, msg);
			else
				rc = yb_handle_oid_pkt_server(instance, server, msg);

			machine_msg_free(msg);
			if (rc == -1)
				return -1;
			if (yb_is_route_invalid(route))
				return -1;
			break;
		case YB_KIWI_BE_OBJECT_DROPPED:
			rc = yb_handle_object_dropped_pkt(server,
							  machine_msg_data(msg),
							  machine_msg_size(msg));
			machine_msg_free(msg);
			if (rc == -1)
				return -1;
			break;
		default:
			machine_msg_free(msg);
			od_debug(&instance->logger, "startup", NULL, server,
				 "unexpected message: %s",
				 kiwi_be_type_to_string(type));
			return -1;
		}
	}
	od_unreachable();
	return 0;
}

static inline int od_backend_connect_to(od_server_t *server, char *context,
					char *host, int port,
					od_tls_opts_t *tlsopts)
{
	od_instance_t *instance = server->global->instance;
	assert(server->io.io == NULL);

	/* create io handle */
	machine_io_t *io;
	io = machine_io_create();
	if (io == NULL)
		return -1;

	/* set network options */
	machine_set_nodelay(io, instance->config.nodelay);
	if (instance->config.keepalive > 0) {
		machine_set_keepalive(io, 1, instance->config.keepalive,
				      instance->config.keepalive_keep_interval,
				      instance->config.keepalive_probes,
				      instance->config.keepalive_usr_timeout);
	}

	int rc;
	rc = od_io_prepare(&server->io, io, instance->config.readahead);
	if (rc == -1) {
		od_error(&instance->logger, context, NULL, server,
			 "failed to set server io");
		machine_close(io);
		machine_io_free(io);
		return -1;
	}

	/* set tls options */
	if (tlsopts->tls_mode != OD_CONFIG_TLS_DISABLE) {
		server->tls = od_tls_backend(tlsopts);
		if (server->tls == NULL)
			return -1;
	}

	uint64_t time_connect_start = 0;
	if (instance->config.log_session)
		time_connect_start = machine_time_us();

	struct sockaddr_un saddr_un;
	struct sockaddr_in saddr_v4;
	struct sockaddr_in6 saddr_v6;
	struct sockaddr *saddr;
	struct addrinfo *ai = NULL;

	/* resolve server address */
#ifdef YB_SUPPORT_FOUND
	/* 
	 * In upstream odyssey, checking only host value if is null isn't sufficient to identify out of
	 * host and unix socket.
	 */
	if (host && strlen(host) > 0) {
#else
	if (host) {
#endif
		/* assume IPv6 or IPv4 is specified */
		int rc_resolve = -1;
		if (strchr(host, ':')) {
			/* v6 */
			memset(&saddr_v6, 0, sizeof(saddr_v6));
			saddr_v6.sin6_family = AF_INET6;
			saddr_v6.sin6_port = htons(port);
			rc_resolve =
				inet_pton(AF_INET6, host, &saddr_v6.sin6_addr);
			saddr = (struct sockaddr *)&saddr_v6;
		} else {
			/* v4 or hostname */
			memset(&saddr_v4, 0, sizeof(saddr_v4));
			saddr_v4.sin_family = AF_INET;
			saddr_v4.sin_port = htons(port);
			rc_resolve =
				inet_pton(AF_INET, host, &saddr_v4.sin_addr);
			saddr = (struct sockaddr *)&saddr_v4;
		}

		/* schedule getaddrinfo() execution */
		if (rc_resolve != 1) {
			char rport[16];
			od_snprintf(rport, sizeof(rport), "%d", port);

			rc = machine_getaddrinfo(host, rport, NULL, &ai, 0);
			if (rc != 0) {
				od_error(&instance->logger, context, NULL,
					 server, "failed to resolve %s:%d",
					 host, port);
				return NOT_OK_RESPONSE;
			}
			assert(ai != NULL);
			saddr = ai->ai_addr;
		}
		/* connected */

	} else {
		/* set unix socket path */
		memset(&saddr_un, 0, sizeof(saddr_un));
		saddr_un.sun_family = AF_UNIX;
		saddr = (struct sockaddr *)&saddr_un;
		od_snprintf(saddr_un.sun_path, sizeof(saddr_un.sun_path),
			    "%s/.s.PGSQL.%d", instance->config.unix_socket_dir,
			    port);
#ifdef YB_SUPPORT_FOUND
		od_debug(&instance->logger, context, server->client,
			       server,
			       "Ysql Connection Manager connecting to unix socket at %s", saddr_un.sun_path);
#endif
	}

	uint64_t time_resolve = 0;
	if (instance->config.log_session) {
		time_resolve = machine_time_us() - time_connect_start;
	}

	/* connect to server */
	rc = machine_connect(server->io.io, saddr, UINT32_MAX);
	if (ai) {
		freeaddrinfo(ai);
	}

	if (rc == NOT_OK_RESPONSE) {
		if (host) {
			od_error(&instance->logger, context, server->client,
				 server, "failed to connect to %s:%d", host,
				 port);
		} else {
			od_error(&instance->logger, context, server->client,
				 server, "failed to connect to %s",
				 saddr_un.sun_path);
		}
		return NOT_OK_RESPONSE;
	}

	/* do tls handshake */
	if (tlsopts->tls_mode != OD_CONFIG_TLS_DISABLE) {
		rc = od_tls_backend_connect(server, &instance->logger, tlsopts);
		if (rc == NOT_OK_RESPONSE) {
			return NOT_OK_RESPONSE;
		}
	}

	uint64_t time_connect = 0;
	if (instance->config.log_session) {
		time_connect = machine_time_us() - time_connect_start;
	}

	/* log server connection */
	if (instance->config.log_session) {
		if (host) {
			yb_od_session(&instance->logger, context, server->client,
			       server,
			       "new server connection %s:%d (connect time: %d usec, "
			       "resolve time: %d usec)",
			       host, port, (int)time_connect,
			       (int)time_resolve);
		} else {
			yb_od_session(&instance->logger, context, server->client,
			       server,
			       "new server connection %s (connect time: %d usec, resolve "
			       "time: %d usec)",
			       saddr_un.sun_path, (int)time_connect,
			       (int)time_resolve);
		}
	}

	return 0;
}

static inline int od_storage_parse_rw_check_response(machine_msg_t *msg)
{
	char *pos = (char *)machine_msg_data(msg) + 1;
	uint32_t pos_size = machine_msg_size(msg) - 1;

	/* size */
	uint32_t size;
	int rc;
	rc = kiwi_read32(&size, &pos, &pos_size);
	if (kiwi_unlikely(rc == -1))
		goto error;
	/* count */
	uint16_t count;
	rc = kiwi_read16(&count, &pos, &pos_size);

	if (kiwi_unlikely(rc == -1))
		goto error;

	if (count != 1)
		goto error;

	/* (not used) */
	uint32_t resp_len;
	rc = kiwi_read32(&resp_len, &pos, &pos_size);
	if (kiwi_unlikely(rc == -1)) {
		goto error;
	}

	/* we expect exactly one row */
	if (resp_len != 1) {
		return NOT_OK_RESPONSE;
	}
	/* pg is in recovery false means db is open for write */
	if (pos[0] == 'f') {
		return OK_RESPONSE;
	}
	/* fallthrough to error */
error:
	return NOT_OK_RESPONSE;
}

static inline od_retcode_t od_backend_attemp_connect_with_tsa(
	od_server_t *server, char *context, kiwi_params_t *route_params,
	char *host, int port, od_tls_opts_t *opts,
	od_target_session_attrs_t attrs, od_client_t *client)
{
	assert(attrs == OD_TARGET_SESSION_ATTRS_RO ||
	       attrs == OD_TARGET_SESSION_ATTRS_RW);

	od_retcode_t rc;
	machine_msg_t *msg;

	rc = od_backend_connect_to(server, context, host, port, opts);
	if (rc == NOT_OK_RESPONSE) {
		od_backend_close_connection(server);
		return rc;
	}

	/* send startup and do initial configuration */
	rc = od_backend_startup(server, route_params, client);
	if (rc == NOT_OK_RESPONSE) {
		od_backend_close_connection(server);
		return rc;
	}

	/* Check if server is read-write */
	msg = od_query_do(server, context, "SELECT pg_is_in_recovery()", NULL);
	if (msg == NULL) {
		od_backend_close_connection(server);
		return NOT_OK_RESPONSE;
	}

	switch (attrs) {
	case OD_TARGET_SESSION_ATTRS_RW:
		rc = od_storage_parse_rw_check_response(msg);
		break;
	case OD_TARGET_SESSION_ATTRS_RO:
		/* this is primary, but we are forsed to find ro backend */
		if (od_storage_parse_rw_check_response(msg) == OK_RESPONSE) {
			rc = NOT_OK_RESPONSE;
		} else {
			rc = OK_RESPONSE;
		}
		break;
	default:
		abort();
	}
	machine_msg_free(msg);

	if (rc != OK_RESPONSE) {
		od_backend_close_connection(server);
	}
	return rc;
}

int od_backend_connect(od_server_t *server, char *context,
		       kiwi_params_t *route_params, od_client_t *client)
{
	od_route_t *route = server->route;
	assert(route != NULL);
	od_instance_t *instance = server->global->instance;

	od_rule_storage_t *storage;
	storage = route->rule->storage;

	/* connect to server */
	od_retcode_t rc;
	size_t i;

	switch (storage->target_session_attrs) {
	case OD_TARGET_SESSION_ATTRS_RW:
		for (i = 0; i < storage->endpoints_count; ++i) {
			if (od_backend_attemp_connect_with_tsa(
				    server, context, route_params,
				    storage->endpoints[i].host,
				    storage->endpoints[i].port,
				    storage->tls_opts,
				    OD_TARGET_SESSION_ATTRS_RW,
				    client) == NOT_OK_RESPONSE) {
				/*backend connection not macthed by TSA */
				assert(server->io.io == NULL);
				continue;
			}

			/* target host found! */
			od_debug(&instance->logger, context, NULL, server,
				 "primary found on %s:%d",
				 storage->endpoints[i].host,
				 storage->endpoints[i].port);

			server->endpoint_selector = i;
			return OK_RESPONSE;
		}

		od_debug(&instance->logger, context, NULL, server,
			 "failed to find primary within %s", storage->host);

		return NOT_OK_RESPONSE;
	case OD_TARGET_SESSION_ATTRS_RO:
		for (i = 0; i < storage->endpoints_count; ++i) {
			if (od_backend_attemp_connect_with_tsa(
				    server, context, route_params,
				    storage->endpoints[i].host,
				    storage->endpoints[i].port,
				    storage->tls_opts,
				    OD_TARGET_SESSION_ATTRS_RO,
				    client) == NOT_OK_RESPONSE) {
				/*backend connection not macthed by TSA */
				assert(server->io.io == NULL);
				continue;
			}

			/* target host found! */
			od_debug(&instance->logger, context, NULL, server,
				 "standby found on %s:%d",
				 storage->endpoints[i].host,
				 storage->endpoints[i].port);

			server->endpoint_selector = i;
			return OK_RESPONSE;
		}

		od_debug(&instance->logger, context, NULL, server,
			 "failed to find standby within %s", storage->host);

		return NOT_OK_RESPONSE;
	case OD_TARGET_SESSION_ATTRS_ANY:
	/* fall throught */
	default:
		/* use rr_counter here */
		rc = od_backend_connect_to(server, context,
					   storage->endpoints[0].host,
					   storage->endpoints[0].port,
					   storage->tls_opts);
		if (rc == NOT_OK_RESPONSE) {
			return NOT_OK_RESPONSE;
		}

		/* send startup and do initial configuration */
		rc = od_backend_startup(server, route_params, client);
		if (rc == OK_RESPONSE) {
			server->endpoint_selector = 0;
		}
		return rc;
	}
}

int od_backend_connect_cancel(od_server_t *server, od_rule_storage_t *storage,
			      kiwi_key_t *key)
{
	od_instance_t *instance = server->global->instance;
	/* connect to server */
	int rc;
	rc = od_backend_connect_to(
		server, "cancel",
		storage->endpoints[server->endpoint_selector].host,
		storage->endpoints[server->endpoint_selector].port,
		storage->tls_opts);
	if (rc == NOT_OK_RESPONSE) {
		return NOT_OK_RESPONSE;
	}

	/* send cancel request */
	machine_msg_t *msg;
	msg = kiwi_fe_write_cancel(NULL, key->key_pid, key->key);
	if (msg == NULL)
		return -1;

	rc = od_write(&server->io, &msg);
	if (rc == -1) {
		od_error(&instance->logger, "cancel", NULL, NULL,
			 "write error: %s", od_io_error(&server->io));
		return -1;
	}

	return 0;
}

int od_backend_update_parameter(od_server_t *server, char *context, char *data,
				uint32_t size, int server_only)
{
	od_instance_t *instance = server->global->instance;
	od_client_t *client = server->client;

	char *name;
	uint32_t name_len;
	char *value;
	uint32_t value_len;
	char flags = 0;

	int rc;
	rc = kiwi_fe_read_yb_parameter(data, size, &name, &name_len, &value,
				       &value_len, &flags);
	if (rc == -1) {
		od_error(&instance->logger, context, NULL, server,
			 "failed to parse ParameterStatus message");
		return -1;
	}

	if (!server_only && flags & YB_PARAM_STATUS_REPORT_ENABLED &&
	    !yb_client_param_status_seen(client, name, value, value_len)) {
		/* Send ParameterStatus to client if GUC_REPORT is enabled */
		int rc = yb_send_parameter_status_async(
			&server->relay, name, name_len, value, value_len);
		if (rc != 0) {
			od_error(&instance->logger, context, NULL, server,
				 "Unable to send ParameterStatus to client");
			return -1;
		}
		yb_client_param_status_sent(client, name, name_len, value,
					    value_len);
	}

	/* connection manager does not track role-dependent parameters */
	if (strcmp("role", name) == 0 || strcmp("session_authorization", name) == 0)
		return 0;

	/* update server only or client and server parameter */
	od_debug(&instance->logger, context, client, server,
		 "%.*s = %.*s, flags: 0x%X", name_len, name, value_len, value,
		 flags);

	/* YB: This means that the connection executed a command that bumped up LCV */
	if (!server_only && strcmp(YB_LOGICAL_CLIENT_VERSION_STR, name) == 0) {
		int64_t new_lcv = yb_parse_logical_client_version(value);
		if (new_lcv == -1) {
			od_error(
				&instance->logger, context, NULL, server,
				"failed to parse yb_logical_client_version: %.*s",
				value_len, value);
			return -1;
		}
		yb_od_router_expire_stale_lcv_servers(server->global->router,
						      new_lcv);
	}

	/*
	 * YB: It is possible that an earlier set variable becomes unset due
	 * to transaction rollback or RESET statement. In that case, it needs
	 * to be removed from server and client variable lists
	 */

	if (flags & YB_PARAM_STATUS_SOURCE_STARTUP)
		yb_kiwi_vars_update_reported(&server->yb_vars_default, name, name_len,
				 value, value_len,
				flags & YB_PARAM_STATUS_SKIP_CHECK_ON_REPLAY);
	else if (flags & YB_PARAM_STATUS_DEFAULT_VAL_RESET)
		yb_kiwi_vars_remove_if_exists(&server->yb_vars_default, name,
					      name_len);

	if (flags & YB_PARAM_STATUS_USERSET_OR_SUSET_SOURCE_SESSION)
		yb_kiwi_vars_update_reported(&server->yb_vars_session, name, name_len,
				 value, value_len,
				flags & YB_PARAM_STATUS_SKIP_CHECK_ON_REPLAY);
	else if (flags & YB_PARAM_STATUS_SESSION_VAL_RESET)
		yb_kiwi_vars_remove_if_exists(&server->yb_vars_session, name,
					      name_len);

	if (!server_only) {
		bool is_idle_session_timeout =
			strcmp("idle_session_timeout", name) == 0;

		if (flags & YB_PARAM_STATUS_USERSET_OR_SUSET_SOURCE_SESSION) {
			yb_kiwi_vars_update_reported(
				&client->yb_vars_session, name, name_len, value,
				value_len,
				flags & YB_PARAM_STATUS_SKIP_CHECK_ON_REPLAY);
			if (is_idle_session_timeout)
				yb_client_set_idle_session_timeout(client,
								   value);
		} else if (flags & YB_PARAM_STATUS_SESSION_VAL_RESET) {
			yb_kiwi_vars_remove_if_exists(&client->yb_vars_session,
						      name, name_len);
			/* The reported value is the one restored */
			if (is_idle_session_timeout)
				yb_client_set_idle_session_timeout(client,
								   value);
		}
	}

	return 0;
}

int od_backend_ready_wait(od_server_t *server, char *context, int count,
			  uint32_t time_ms)
{
	od_instance_t *instance = server->global->instance;
	int ready = 0;
	for (;;) {
		machine_msg_t *msg;
		msg = od_read(&server->io, time_ms);
		if (msg == NULL) {
			if (!machine_timedout()) {
				od_error(&instance->logger, context,
					 server->client, server,
					 "read error: %s",
					 od_io_error(&server->io));
			}
			/* return new status if timeout error */
			return -2;
		}
		kiwi_be_type_t type = *(char *)machine_msg_data(msg);
		od_debug(&instance->logger, context, server->client, server,
			 "%s", kiwi_be_type_to_string(type));

		if (type == KIWI_BE_PARAMETER_STATUS) {
			od_error(
				&instance->logger, context, server->client,
				server,
				"Unexpected ParameterStatus packet 'S' from postgres, refusing to parse");
			continue;
		} else if (type == YB_CONN_MGR_PARAMETER_STATUS) {
			/* update server parameter */
			int rc;
			rc = od_backend_update_parameter(server, context,
							 machine_msg_data(msg),
							 machine_msg_size(msg),
							 1);
			if (rc == -1) {
				machine_msg_free(msg);
				return -1;
			}
		} else if (type == KIWI_BE_ERROR_RESPONSE) {
			od_backend_error(server, context, machine_msg_data(msg),
					 machine_msg_size(msg));
			machine_msg_free(msg);
			continue;
		} else if (type == YB_KIWI_BE_OBJECT_DROPPED) {
			int rc = yb_handle_object_dropped_pkt(
				server, machine_msg_data(msg),
				machine_msg_size(msg));
			machine_msg_free(msg);
			if (rc == -1)
				return -1;
			continue;
		} else if (type == YB_BE_CLOSE_COMPLETE_PREP_STMT_NAME) {
			od_backend_evict_server_hashmap(server, context,
				machine_msg_data(msg), machine_msg_size(msg));
			machine_msg_free(msg);
			continue;
		} else if (type == YB_BE_YB_PARSE_COMPLETE) {
			YbParseType yb_parse_type;
			int rc = yb_backend_update_prep_stmt(
				server, context, machine_msg_data(msg),
				machine_msg_size(msg), &yb_parse_type);
			machine_msg_free(msg);
			if (rc == -1)
				return -1;
			continue;
		} else if (type == KIWI_BE_CLOSE_COMPLETE) {
			yb_backend_handle_close_complete(server, context);
			machine_msg_free(msg);
			continue;
		} else if (type == YB_BE_YB_QUERY_ACK) {
			yb_od_parse_queue_entry_t entry;
			if (yb_od_parse_queue_peek(&server->parse_queue,
						   &entry) == 0 &&
			    entry.kind == YB_PARSE_QUEUE_QUERY)
				yb_backend_handle_query_ack(server, context);
			machine_msg_free(msg);
			continue;
		} else if (type == KIWI_BE_PARSE_COMPLETE) {
			od_error(&instance->logger, context, server->client, server,
				 "unexpected ParseComplete packet from server");
			machine_msg_free(msg);
			continue;
		} else if (type == KIWI_BE_READY_FOR_QUERY) {
			od_backend_ready(server, machine_msg_data(msg),
					 machine_msg_size(msg));
			ready++;
			if (ready == count) {
				machine_msg_free(msg);
				return 0;
			}
		} else if (type == YB_BE_SYNC_ACK) {
			int rc = yb_drain_parse_queue_till_sync(server,
								server->client);
			machine_msg_free(msg);
			if (rc == NOT_OK_RESPONSE)
				return -1;
			continue;
		}
		machine_msg_free(msg);
	}
	/* never reached */
}

od_retcode_t od_backend_query_send(od_server_t *server, char *context,
				   char *query, char *param, int len)
{
	od_instance_t *instance = server->global->instance;

	machine_msg_t *msg;
	if (param) {
		msg = kiwi_fe_write_prep_stmt(NULL, query, param);
	} else {
		msg = kiwi_fe_write_query(NULL, query, len);
	}

	if (msg == NULL) {
		return NOT_OK_RESPONSE;
	}

	int rc;
	rc = od_write(&server->io, &msg);
	if (rc == -1) {
		od_error(&instance->logger, context, server->client, server,
			 "write error: %s", od_io_error(&server->io));
		return NOT_OK_RESPONSE;
	}

	/* update server sync state */
	od_server_sync_request(server, 1);
	return OK_RESPONSE;
}

od_retcode_t od_backend_query(od_server_t *server, char *context, char *query,
			      char *param, int len, uint32_t timeout,
			      uint32_t count)
{
	if (od_backend_query_send(server, context, query, param, len) ==
	    NOT_OK_RESPONSE) {
		return NOT_OK_RESPONSE;
	}
	od_retcode_t rc =
		od_backend_ready_wait(server, context, count, timeout);
	return rc;
}
