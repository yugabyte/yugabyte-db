
/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

#include <kiwi.h>
#include <machinarium.h>
#include <odyssey.h>

/*
 * YB TODO(mkumar): GH#24724 Implement a solution to process the quries
 * in batches rather than only increasing the size of query array.
 */
int yb_max_query_size = OD_QRY_MAX_SZ;
int yb_wait_timeout = YB_DEFAULT_WAIT_TIMEOUT;

static inline void od_frontend_close(od_client_t *client)
{
	assert(client->route == NULL);
	assert(client->server == NULL);

	od_router_t *router = client->global->router;
	od_atomic_u32_dec(&router->clients);

	od_client_free_extended(client);
}

int od_frontend_info(od_client_t *client, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	machine_msg_t *msg;
	msg = od_frontend_info_msg(client, NULL, fmt, args);
	va_end(args);
	if (msg == NULL) {
		return -1;
	}
	return od_write(&client->io, &msg);
}

int od_frontend_error(od_client_t *client, char *code, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	machine_msg_t *msg;
	msg = od_frontend_error_msg(client, NULL, code, fmt, args);
	va_end(args);
	if (msg == NULL) {
		return -1;
	}
	return od_write(&client->io, &msg);
}

int od_frontend_fatal(od_client_t *client, char *code, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	machine_msg_t *msg;
	msg = od_frontend_fatal_msg(client, NULL, code, fmt, args);
	va_end(args);
	if (msg == NULL)
		return -1;
	return od_write(&client->io, &msg);
}

int od_frontend_fatal_forward(od_client_t *client, char *code, char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	machine_msg_t *msg;
	msg = od_frontend_fatal_msg_forward(client, NULL, code, fmt, args);
	va_end(args);
	if (msg == NULL)
		return -1;
	return od_write(&client->io, &msg);
}

static inline int od_frontend_error_fwd(od_client_t *client)
{
	od_server_t *server = client->server;
	assert(server != NULL);
	assert(server->error_connect != NULL);
	kiwi_fe_error_t error;
	int rc;
	rc = kiwi_fe_read_error(machine_msg_data(server->error_connect),
				machine_msg_size(server->error_connect),
				&error);
	if (rc == -1)
		return -1;
	char text[512];
	int text_len;
	text_len =
		od_snprintf(text, sizeof(text), "odyssey: %s%.*s: %s",
			    client->id.id_prefix, (signed)sizeof(client->id.id),
			    client->id.id, error.message);
	int detail_len = error.detail ? strlen(error.detail) : 0;
	int hint_len = error.hint ? strlen(error.hint) : 0;

	machine_msg_t *msg;
	msg = kiwi_be_write_error_as(NULL, error.severity, error.code,
				     error.detail, detail_len, error.hint,
				     hint_len, text, text_len);
	if (msg == NULL)
		return -1;
	return od_write(&client->io, &msg);
}

static inline bool
od_frontend_error_is_too_many_connections(od_client_t *client)
{
	od_server_t *server = client->server;
	assert(server != NULL);
	if (server->error_connect == NULL)
		return false;
	kiwi_fe_error_t error;
	int rc;
	rc = kiwi_fe_read_error(machine_msg_data(server->error_connect),
				machine_msg_size(server->error_connect),
				&error);
	if (rc == -1)
		return false;
	return strcmp(error.code, KIWI_TOO_MANY_CONNECTIONS) == 0;
}

static inline bool
yb_frontend_error_is_db_does_not_exist(od_client_t *client)
{
	od_instance_t *instance = client->global->instance;
	od_server_t *server = client->server;
	assert(server != NULL);
	if (server->error_connect == NULL)
		return false;
	kiwi_fe_error_t error;

	int rc;
	rc = kiwi_fe_read_error(machine_msg_data(server->error_connect),
				machine_msg_size(server->error_connect),
				&error);
	if (rc == -1)
		return false;

	return strcmp(error.code, KIWI_UNDEFINED_DATABASE) == 0;
}

static inline bool
yb_frontend_error_is_role_does_not_exist(od_client_t *client)
{
	od_instance_t *instance = client->global->instance;
	od_server_t *server = client->server;
	assert(server != NULL);

	if (server->error_connect == NULL)
		return false;

	kiwi_fe_error_t error;
	int rc;

	rc = kiwi_fe_read_error(machine_msg_data(server->error_connect),
				machine_msg_size(server->error_connect),
				&error);
	if (rc == -1)
		return false;

	return strcmp(error.code, KIWI_INVALID_AUTHORIZATION_SPECIFICATION) == 0;
}

static void reject_unsupported_proto_version(od_client_t *client)
{
	od_frontend_fatal(
		client, KIWI_FEATURE_NOT_SUPPORTED,
		"unsupported frontend protocol %u.%u: server supports %u.0 to %u.%u",
		PG_PROTOCOL_MAJOR(client->startup.proto_version),
		PG_PROTOCOL_MINOR(client->startup.proto_version),
		PG_PROTOCOL_MAJOR(PG_PROTOCOL_EARLIEST),
		PG_PROTOCOL_MAJOR(PG_PROTOCOL_LATEST),
		PG_PROTOCOL_MINOR(PG_PROTOCOL_LATEST));
}

static inline int yb_is_protocol_option(kiwi_var_t *var)
{
	return strncmp(var->name, "_pq_.", sizeof("_pq_.") - 1) == 0;
}

static int has_unsupported_features(od_client_t *client)
{
	kiwi_vars_t *vars = &client->yb_startup_settings;

	for (int i = 0; i < vars->size; i++) {
		if (yb_is_protocol_option(&vars->vars[i]))
			return 1;
	}
	return 0;
}

/*
 * YB: Upstream lists only "_pq_.test_protocol_negotiation" in its reply and
 * silently drops every other "_pq_." option, so the client treats those as
 * accepted. Here every "_pq_." option is listed, so none is taken as accepted,
 * and then dropped so it never reaches the backend, which would answer it with
 * a NegotiateProtocolVersion of its own. A parameter whose name or value is too
 * long for KIWI_MAX_NAME_SIZE or KIWI_MAX_VAR_SIZE is discarded on arrival,
 * like any other startup parameter, so it is neither listed nor forwarded.
 */
static int send_negotiate(od_client_t *client)
{
	kiwi_vars_t *vars = &client->yb_startup_settings;

	/* + 1 so malloc is never called with 0 when there are no options */
	const char **unsupported =
		malloc((vars->size + 1) * sizeof(*unsupported));
	if (unsupported == NULL)
		return -1;
	size_t nunsupported = 0;

	for (int i = 0; i < vars->size; i++) {
		if (yb_is_protocol_option(&vars->vars[i]))
			unsupported[nunsupported++] = vars->vars[i].name;
	}

	machine_msg_t *msg = kiwi_be_write_protocol_negotiation(
		NULL, PG_PROTOCOL_LATEST, unsupported, nunsupported);
	free(unsupported);
	if (msg == NULL)
		return -1;

	/* the names have been copied into msg */
	for (int i = 0; i < vars->size;) {
		kiwi_var_t *var = &vars->vars[i];

		if (yb_is_protocol_option(var))
			yb_kiwi_vars_remove_if_exists(vars, var->name,
						      var->name_len);
		else
			i++;
	}

	return od_write(&client->io, &msg);
}

/*
 * YB: How a client's StartupMessage is answered:
 *
 *   3.0, no "_pq_." options:  no reply here; authentication follows.
 *   3.1+ or "_pq_." options:  NegotiateProtocolVersion(3.0, the "_pq_." names),
 *                             then authentication. The client continues at
 *                             3.0, and the options are not forwarded to the
 *                             backend.
 *   any other major version:  FATAL, sent while parsing, before this point.
 *
 * As upstream, this check runs once, after the startup loop, by which point
 * od_tls_frontend_accept has had the chance to reject the client (e.g. "SSL
 * is required").
 */
static int yb_frontend_negotiate_protocol(od_client_t *client)
{
	od_instance_t *instance = client->global->instance;

	if (PG_PROTOCOL_MINOR(client->startup.proto_version) >
		    PG_PROTOCOL_MINOR(PG_PROTOCOL_LATEST) ||
	    has_unsupported_features(client)) {
		int rc = send_negotiate(client);
		if (rc != 0) {
			od_error(&instance->logger, "startup", client, NULL,
				 "negotiation sending failed: %s",
				 od_io_error(&client->io));
			return -1;
		}
	}
	return 0;
}

/*
 * YB: Answer a GSSENCRequest with 'N': connection manager does not support
 * GSSAPI encryption.
 */
static int yb_frontend_decline_gssenc(od_client_t *client)
{
	od_instance_t *instance = client->global->instance;

	machine_msg_t *msg = machine_msg_create(sizeof(uint8_t));
	if (msg == NULL)
		return -1;
	uint8_t *type = machine_msg_data(msg);
	*type = 'N';
	if (od_write(&client->io, &msg) == -1) {
		od_error(&instance->logger, "unsupported protocol (gssapi)",
			 client, NULL, "write error: %s",
			 od_io_error(&client->io));
		return -1;
	}
	od_debug(&instance->logger, "unsupported protocol (gssapi)", client,
		 NULL, "ignoring");
	return 0;
}

static int od_frontend_startup(od_client_t *client)
{
	od_instance_t *instance = client->global->instance;
	machine_msg_t *msg;
	int rc;

	/*
	 * YB: The same rules as PostgreSQL's ProcessStartupPacket. Before its
	 * StartupMessage or CancelRequest, a client may send one SSLRequest and
	 * one GSSENCRequest, in either order, and no GSSENCRequest once TLS is
	 * established. Any other SSLRequest or GSSENCRequest gets PostgreSQL's
	 * FATAL "unsupported frontend protocol 1234.5679" (or 1234.5680), so the
	 * loop only ends on a StartupMessage or a CancelRequest.
	 *
	 * The loop is upstream odyssey's except where those rules differ:
	 * upstream closes the connection on a repeated request without the
	 * FATAL, and answers a GSSENCRequest inside TLS with 'N' instead of
	 * rejecting it.
	 */
	bool ssl_done = false;
	bool gss_done = false;

	for (;;) {
		/* YB */
		msg = od_read_startup(&client->io,
				      yb_od_client_login_time_left_ms(client));
		if (msg == NULL)
			goto error;

		rc = kiwi_be_read_startup(
			machine_msg_data(msg),
			machine_msg_size(msg) - 1 /* extra 0-terminator */,
			&client->startup, &client->yb_startup_settings);
		machine_msg_free(msg);
		if (rc != KIWI_STARTUP_READ_OK) {
			if (rc == KIWI_STARTUP_INVALID_MAJOR_ERROR)
				reject_unsupported_proto_version(client);
			goto error;
		}

		if (client->startup.is_ssl_request && !ssl_done) {
			/* client ssl request */
			rc = od_tls_frontend_accept(client, &instance->logger,
						    client->config_listen,
						    client->tls);
			if (rc == -1)
				goto error;
			/* Cleared so that the next packet's kind can be told. */
			client->startup.is_ssl_request = 0;
			ssl_done = true;
			if (client->startup.yb_ssl_established)
				gss_done = true;
			continue;
		}

		if (client->startup.unsupported_request && !gss_done) {
			/* not supported 'N' */
			if (yb_frontend_decline_gssenc(client) == -1)
				return -1;
			gss_done = true;
			continue;
		}

		if (client->startup.is_ssl_request ||
		    client->startup.unsupported_request) {
			client->startup.proto_version =
				client->startup.is_ssl_request ?
					NEGOTIATE_SSL_CODE :
					NEGOTIATE_GSS_CODE;
			reject_unsupported_proto_version(client);
			goto error;
		}

		/* StartupMessage or CancelRequest */
		break;
	}

	if (!ssl_done) {
		/* No SSLRequest: reject the client if SSL is required. */
		rc = od_tls_frontend_accept(client, &instance->logger,
					    client->config_listen, client->tls);
		if (rc == -1)
			goto error;
	}
	client->startup.is_ssl_request = ssl_done;

	if (yb_frontend_negotiate_protocol(client) == -1)
		goto error;

	rc = od_compression_frontend_setup(client, client->config_listen,
					   &instance->logger);
	if (rc == -1) {
		return -1;
	}

	return 0;

error:
	od_debug(&instance->logger, "startup", client, NULL,
		 "startup packet read error");
	od_cron_t *cron = client->global->cron;
	od_atomic_u64_inc(&cron->startup_errors);
	return -1;
}

/*
 * YB: Poll the socket of the server just attached to the client. If its
 * backend is gone, close the server and return true: the caller must then
 * attach again. Does nothing for a server that is not connected yet, or when
 * the pool has pool_attach_check disabled.
 */
bool yb_od_frontend_close_disconnected_server(od_client_t *client,
					      char *context)
{
	od_instance_t *instance = client->global->instance;
	od_router_t *router = client->global->router;
	od_server_t *server = client->server;

	if (server->io.io == NULL ||
	    !((od_route_t *)server->route)->rule->pool->attach_check)
		return false;

	int rc = od_io_poll(&server->io);
	if (rc != 0) {
		od_error(&instance->logger, context, client, server,
			 "server fd poll failed, errno=%d (%s)",
			 machine_errno(), strerror(machine_errno()));
	}

	if (machine_connected(server->io.io))
		return false;

	od_log(&instance->logger, context, client, server,
	       "server disconnected (%s), close connection and retry attach",
	       od_io_error(&server->io));
	od_router_close(router, client);
	return true;
}

static inline od_frontend_status_t
od_frontend_attach(od_client_t *client, char *context,
		   kiwi_params_t *route_params)
{
	od_instance_t *instance = client->global->instance;
	od_router_t *router = client->global->router;
	od_route_t *route = client->route;

	bool wait_for_idle = false;
	for (;;) {
		od_router_status_t status;
		status = od_router_attach(router, client, wait_for_idle, client);
		if (status != OD_ROUTER_OK) {
			if (status == OD_ROUTER_ERROR_TIMEDOUT) {
				od_error(&instance->logger, "router", client,
					 NULL,
					 "server pool wait timed out, closing");
				return OD_EATTACH_TOO_MANY_CONNECTIONS;
			}
			return OD_EATTACH;
		}

		if (yb_od_frontend_close_disconnected_server(client, context))
			continue;

		od_server_t *server = client->server;
		od_debug(&instance->logger, context, client, server,
			 "client %s%.*s attached to %s%.*s",
			 client->id.id_prefix,
			 (int)sizeof(client->id.id_prefix), client->id.id,
			 server->id.id_prefix,
			 (int)sizeof(server->id.id_prefix), server->id.id);

		/* connect to server, if necessary */
		if (server->io.io) {
			od_debug(&instance->logger, "frontend-attach", client,
				 server, "updating client lcv from %" PRId64 " to %" PRId64,
				 client->yb_logical_client_version,
				 server->yb_logical_client_version);
			client->yb_logical_client_version =
				server->yb_logical_client_version;
			return OD_OK;
		}

		/* YB: Stop client read while backend connects to avoid busy looping epoll */
		bool yb_restart_read = client->io.io &&
				       od_io_read_active(&client->io);
		if (yb_restart_read)
			od_io_read_stop(&client->io);

		int rc;
		od_atomic_u32_inc(&router->servers_routing);
		rc = od_backend_connect(server, context, route_params, client);
		od_atomic_u32_dec(&router->servers_routing);

		if (rc == -1) {
			/* In case of 'too many connections' error, retry attach attempt by
			 * waiting for a idle server connection for pool_timeout ms
			 */
			wait_for_idle =
				route->rule->pool->timeout > 0 &&
				od_frontend_error_is_too_many_connections(
					client);
			if (wait_for_idle) {
				od_router_close(router, client);
				if (instance->config.server_login_retry) {
					machine_sleep(
						instance->config
							.server_login_retry);
				}
				/* YB: Start client read only after the sleep */
				if (yb_restart_read)
					od_io_read_start(&client->io);
				continue;
			}

			/* YB */
			if (yb_restart_read)
				od_io_read_start(&client->io);

			/* YB: check auth failure status codes to update OID status */
			if (yb_frontend_error_is_db_does_not_exist(client))
				yb_mark_routes_inactive(router, ((od_route_t *)server->route)->id.yb_db_oid, -1, true);
			else if (yb_frontend_error_is_role_does_not_exist(client))
				/* YB: 28000 is also used for NOLOGIN, so the role may still exist */
				yb_mark_routes_inactive(router, -1, ((od_route_t *)server->route)->id.yb_user_oid,
							false);

			return OD_ESERVER_CONNECT;
		}

		/* YB */
		if (yb_restart_read)
			od_io_read_start(&client->io);

		/* YB: In case we create a new server but the logical client version of
		 * transactional backend is greater than the client's version then disconnect
		 * the client. This can happen for existing logical connections that are
		 * authenticated but during issuing the query, some ALTER ROLE SET or
		 * ALTER DATABASE set command has been executed that bumped up the
		 * current_version in pg_yb_logical_client_version.
		*/
		if (instance->config.yb_alter_guc_adoption_strategy ==
			    YB_GUC_ADOPTION_CONNECTION_STATIC &&
		    client->yb_logical_client_version <
			    server->yb_logical_client_version) {
			od_log(&instance->logger, context, client, server,
			       "no matching server version found for client as client's logical version = %" PRId64 " "
			       "and server's logical version = %" PRId64,
			       client->yb_logical_client_version,
			       server->yb_logical_client_version);
			return OD_ESERVER_CONNECT;
		}

		if (client->yb_logical_client_version !=
		    server->yb_logical_client_version) {
			od_debug(&instance->logger, "frontend-attach", client,
				 server, "updating client lcv from %" PRId64 " to %" PRId64,
				 client->yb_logical_client_version,
				 server->yb_logical_client_version);
		}
		client->yb_logical_client_version =
			server->yb_logical_client_version;

		return OD_OK;
	}
}

static inline od_frontend_status_t
od_frontend_attach_and_deploy(od_client_t *client, char *context)
{
	/* attach and maybe connect server */
	od_frontend_status_t status;
	status = od_frontend_attach(client, context, NULL);
	if (status != OD_OK)
		return status;
	od_server_t *server = client->server;

	/* configure server using client parameters */
	int rc;
	rc = od_deploy(client, context);
	if (rc == -1)
		return OD_ESERVER_WRITE;

	if (client->deploy_err)
		return YB_OD_DEPLOY_ERR;

	/* set number of replies to discard */
	client->server->deploy_sync = rc;

	od_server_sync_request(server, server->deploy_sync);
	return OD_OK;
}

static inline od_frontend_status_t od_frontend_setup(od_client_t *client)
{
	od_instance_t *instance = client->global->instance;
	od_route_t *route = client->route;

	if (route->rule->pool->reserve_prepared_statement) {
		if (od_client_init_hm(client) != OK_RESPONSE) {
			od_log(&instance->logger, "setup", client, NULL,
			       "failed to initialize hash map for prepared statements");
			return OD_EOOM;
		}
	}

	/* write key data message */
	machine_msg_t *stream;
	machine_msg_t *msg;
	msg = kiwi_be_write_backend_key_data(NULL, client->key.key_pid,
					     client->key.key);
	if (msg == NULL)
		return OD_EOOM;
	stream = msg;

	/* write ready message */
	msg = kiwi_be_write_ready(stream, 'I');
	if (msg == NULL) {
		machine_msg_free(stream);
		return OD_EOOM;
	}

	int rc;
	rc = od_write(&client->io, &stream);
	if (rc == -1)
		return OD_ECLIENT_WRITE;

	if (instance->config.log_session) {
		client->time_setup = machine_time_us();
		yb_od_session(&instance->logger, "setup", client, NULL,
		       "login time: %" PRIu64 " microseconds",
		       (client->time_setup - client->time_accept));
		yb_od_session(&instance->logger, "setup", client, NULL,
		       "client connection from %s to route %s.%s accepted",
		       client->peer, route->rule->db_name,
		       route->rule->user_name);
	}

	return OD_OK;
}

static inline od_frontend_status_t od_frontend_local_setup(od_client_t *client)
{
	machine_msg_t *stream;
	stream = machine_msg_create(0);

	if (stream == NULL)
		goto error;
	/* client parameters */
	machine_msg_t *msg;
	msg = kiwi_be_write_parameter_status(stream, "server_version", 15,
					     "9.6.0", 6);
	if (msg == NULL)
		goto error;
	msg = kiwi_be_write_parameter_status(stream, "server_encoding", 16,
					     "UTF-8", 6);
	if (msg == NULL)
		goto error;
	msg = kiwi_be_write_parameter_status(stream, "client_encoding", 16,
					     "UTF-8", 6);
	if (msg == NULL)
		goto error;
	msg = kiwi_be_write_parameter_status(stream, "DateStyle", 10, "ISO", 4);
	if (msg == NULL)
		goto error;
	msg = kiwi_be_write_parameter_status(stream, "TimeZone", 9, "GMT", 4);
	if (msg == NULL)
		goto error;
	/* ready message */
	msg = kiwi_be_write_ready(stream, 'I');
	if (msg == NULL)
		goto error;
	int rc;
	rc = od_write(&client->io, &stream);
	if (rc == -1)
		return OD_ECLIENT_WRITE;
	return OD_OK;
error:
	if (stream)
		machine_msg_free(stream);
	return OD_EOOM;
}

static inline bool od_eject_conn_with_rate(od_client_t *client,
					   od_server_t *server,
					   od_instance_t *instance)
{
	if (server == NULL) {
		/* server is null - client was never attached to any server so its ok to eject this conn  */
		return true;
	}
	od_thread_global **gl = od_thread_global_get();
	if (gl == NULL) {
		od_log(&instance->logger, "shutdown", client, server,
		       "drop client connection on restart, unable to throttle (wid %d)",
		       (*gl)->wid);
		/* this is clearly something bad, TODO: handle properly */
		return true;
	}

	od_conn_eject_info *info = (*gl)->info;

	struct timeval tv;
	gettimeofday(&tv, NULL);
	bool res = false;

	pthread_mutex_lock(&info->mu);
	{
		if (info->last_conn_drop_ts + /* 1 sec */ 1 > tv.tv_sec) {
			od_log(&instance->logger, "shutdown", client, server,
			       "delay drop client connection on restart, last drop was too recent (wid %d, last drop %d, curr time %ld)",
			       (*gl)->wid, info->last_conn_drop_ts, tv.tv_sec);
		} else {
			info->last_conn_drop_ts = tv.tv_sec;
			res = true;

			od_log(&instance->logger, "shutdown", client, server,
			       "drop client connection on restart (wid %d, last eject %d, curr time %ld)",
			       (*gl)->wid, info->last_conn_drop_ts, tv.tv_sec);
		}
	}
	pthread_mutex_unlock(&info->mu);

	return res;
}

static inline bool od_eject_conn_with_timeout(od_client_t *client,
					      __attribute__((unused))
					      od_server_t *server,
					      uint64_t timeout)
{
	assert(server != NULL);
	od_dbg_printf_on_dvl_lvl(1,
				 "current time %" PRIu64 ", drop horizon %" PRIu64
				 "\n",
				 machine_time_us(),
				 client->time_last_active + timeout);

	if (client->time_last_active + timeout < machine_time_us()) {
		return true;
	}

	return false;
}

/* YB declarations */
static bool yb_is_relay_paused(od_relay_t *relay);

/*
 * YB: Like Postgres, idle_session_timeout only applies to a client that is
 * idle outside a transaction block. Unlike pool_client_idle_timeout, it also
 * covers clients without a server attached, which is the usual idle state with
 * transaction pooling.
 */
static bool yb_client_idle_session_timed_out(od_client_t *client)
{
	/* The currently attached server; a caller's pointer can be stale. */
	od_server_t *server = client->server;

	if (client->yb_idle_session_timeout_us == 0)
		return false;

	if (yb_is_relay_paused(&client->relay))
		return false;

	if (server != NULL &&
	    (!server->is_allocated || server->is_transaction ||
	     !od_server_synchronized(server)))
		return false;

	return client->time_last_active + client->yb_idle_session_timeout_us <
	       machine_time_us();
}

static inline bool od_should_drop_connection(od_client_t *client,
					     od_server_t *server)
{
	od_instance_t *instance = client->global->instance;

	/* YB */
	if (yb_client_idle_session_timed_out(client)) {
		od_log(&instance->logger, "shutdown", client, client->server,
		       "drop client connection on idle_session_timeout %" PRIu64
		       " us",
		       client->yb_idle_session_timeout_us);
		od_frontend_fatal_forward(
			client, KIWI_IDLE_SESSION_TIMEOUT,
			"terminating connection due to idle-session timeout");
		return true;
	}

	switch (client->rule->pool->pool) {
	case OD_RULE_POOL_SESSION: {
		if (od_unlikely(client->rule->pool->client_idle_timeout)) {
			// as we do not unroute client in session pooling after transaction block etc
			// we should consider this case separately
			// general logic is: if client do nothing long enough we can assume this is just a stale connection
			// but we need to ensure this connection was initialized etc
			if (od_unlikely(
				    server != NULL && server->is_allocated &&
				    !server->is_transaction &&
				    /* case when we are out of any transactional block ut perform some stmt */
				    od_server_synchronized(server))) {
				if (od_eject_conn_with_timeout(
					    client, server,
					    client->rule->pool
						    ->client_idle_timeout)) {
					od_log(&instance->logger, "shutdown",
					       client, server,
					       "drop idle client connection on due timeout %" PRIu64 " sec",
					       client->rule->pool
						       ->client_idle_timeout);

					return true;
				}
			}
		}
		if (od_unlikely(
			    client->rule->pool->idle_in_transaction_timeout)) {
			// the save as above but we are going to drop client inside transaction block
			if (server != NULL && server->is_allocated &&
			    server->is_transaction &&
			    /*server is sync - that means client executed some stmts and got get result, and now just... do nothing */
			    od_server_synchronized(server)) {
				if (od_eject_conn_with_timeout(
					    client, server,
					    client->rule->pool
						    ->idle_in_transaction_timeout)) {
					od_log(&instance->logger, "shutdown",
					       client, server,
					       "drop idle in transaction connection on due timeout %" PRIu64 " sec",
					       client->rule->pool
						       ->idle_in_transaction_timeout);

					return true;
				}
			}
		}
	}
		/* fall through */
		yb_od_attribute_fallthrough;
	case OD_RULE_POOL_STATEMENT:
	case OD_RULE_POOL_TRANSACTION: {
		//TODO:: drop no more than X connection per sec/min/whatever
		if (od_likely(instance->shutdown_worker_id ==
			      INVALID_COROUTINE_ID)) {
			// try to optimize likely path
			return false;
		}

		if (od_unlikely(client->rule->storage->storage_type ==
				OD_RULE_STORAGE_LOCAL)) {
			/* local server is not very important (db like console, pgbouncer used for stats)*/
			return true;
		}

		if (od_unlikely(server == NULL)) {
			return od_eject_conn_with_rate(client, server,
						       instance);
		}
		if (!server->is_allocated) {
			return true;
		}
		if (server->state ==
			    OD_SERVER_ACTIVE /* we can drop client that are just connected and do not perform any queries */
		    && !od_server_synchronized(server)) {
			/* most probably we are not in transcation, but still executing some stmt */
			return false;
		}
		if (od_unlikely(!server->is_transaction)) {
			return od_eject_conn_with_rate(client, server,
						       instance);
		}
		return false;
	} break;
	default:
		return false;
	}
}

static inline bool yb_frontend_fatal_dropped(od_client_t *client)
{
	od_route_t *route = client->route;

	od_route_lock(route);
	bool role_dropped = route->yb_role_dropped;
	bool role_login_rejected = route->yb_role_login_rejected;
	bool db_dropped = route->yb_db_dropped;
	od_route_unlock(route);

	if (role_dropped)
		od_frontend_fatal(client, KIWI_INVALID_AUTHORIZATION_SPECIFICATION,
				  "role \"%s\" does not exist",
				  client->startup.user.value);
	else if (role_login_rejected)
		od_frontend_fatal(client, KIWI_INVALID_AUTHORIZATION_SPECIFICATION,
				  "role \"%s\" does not exist or is not permitted to log in",
				  client->startup.user.value);
	else if (db_dropped)
		od_frontend_fatal(client, KIWI_INVALID_CATALOG_NAME,
				  "database \"%s\" does not exist",
				  client->startup.database.value);
	else
		return false;
	return true;
}

static od_frontend_status_t od_frontend_ctl(od_client_t *client)
{
	uint32_t op = od_client_ctl_of(client);
	if (op & OD_CLIENT_OP_KILL) {
		od_client_ctl_unset(client, OD_CLIENT_OP_KILL);
		if (client->route)
			yb_frontend_fatal_dropped(client);
		od_client_notify_read(client);
		return OD_STOP;
	}
	return OD_OK;
}

static od_frontend_status_t od_frontend_local(od_client_t *client)
{
	od_instance_t *instance = client->global->instance;

	for (;;) {
		machine_msg_t *msg = NULL;
		for (;;) {
			/* local server is alwys null */
			if (od_should_drop_connection(client, NULL)) {
				/* Odyssey is in a state of completion, we done
                         * the last client's request and now we can drop the connection  */

				/* a sort of EAGAIN */
				return OD_ECLIENT_READ;
			}
			/* one minute */
			msg = od_read(&client->io, 60000);

			if (machine_timedout()) {
				/* retry wait to recheck exit condition */
				assert(msg == NULL);
				continue;
			}

			if (msg == NULL) {
				return OD_ECLIENT_READ;
			} else {
				break;
			}
		}

		/* client operations */
		od_frontend_status_t status;
		status = od_frontend_ctl(client);

		if (status != OD_OK)
			break;

		kiwi_fe_type_t type;
		type = *(char *)machine_msg_data(msg);

		od_debug(&instance->logger, "local", client, NULL, "%s",
			 kiwi_fe_type_to_string(type));

		if (type == KIWI_FE_TERMINATE) {
			machine_msg_free(msg);
			break;
		}

		machine_msg_t *stream = machine_msg_create(0);
		if (stream == NULL) {
			machine_msg_free(msg);
			return OD_EOOM;
		}

		int rc;
		if (type == KIWI_FE_QUERY) {
			rc = od_console_query(client, stream,
					      machine_msg_data(msg),
					      machine_msg_size(msg));
			machine_msg_free(msg);
			if (rc == -1) {
				machine_msg_free(stream);
				return OD_EOOM;
			}
		} else {
			/* unsupported */
			machine_msg_free(msg);

			od_error(&instance->logger, "local", client, NULL,
				 "unsupported request '%s'",
				 kiwi_fe_type_to_string(type));

			msg = od_frontend_errorf(client, stream,
						 KIWI_FEATURE_NOT_SUPPORTED,
						 "unsupported request '%s'",
						 kiwi_fe_type_to_string(type));
			if (msg == NULL) {
				machine_msg_free(stream);
				return OD_EOOM;
			}
		}

		/* ready */
		msg = kiwi_be_write_ready(stream, 'I');
		if (msg == NULL) {
			machine_msg_free(stream);
			return OD_EOOM;
		}

		rc = od_write(&client->io, &stream);
		if (rc == -1) {
			return OD_ECLIENT_WRITE;
		}
	}

	return OD_OK;
}

static void yb_undo_parse_queue_entry(od_server_t *server,
				      yb_od_parse_queue_entry_t *entry)
{
	od_client_t *client = server->client;

	switch (entry->kind) {
	case YB_PARSE_QUEUE_SYNC:
	case YB_PARSE_QUEUE_NAMED_REDEPLOY:
	case YB_PARSE_QUEUE_PORTAL_CLOSE:
		break;
	case YB_PARSE_QUEUE_NAMED_PARSE:
	case YB_PARSE_QUEUE_NAMED_CLOSE: {
		if (client == NULL || client->prep_stmt_ids == NULL ||
		    entry->stmt_name == NULL)
			break;
		od_hashmap_elt_t key = { entry->stmt_name,
					 strlen(entry->stmt_name) + 1 };
		yb_od_hash_64_t keyhash =
			yb_od_murmur_hash_64(key.data, key.len);
		if (entry->desc == NULL) {
			yb_od_hashmap_remove_key(client->prep_stmt_ids, keyhash,
						 &key);
			break;
		}
		od_hashmap_elt_t value = { entry->desc, entry->desc_len };
		od_hashmap_elt_t *value_ptr = &value;
		od_hashmap_insert(client->prep_stmt_ids, keyhash, &key,
				  &value_ptr);
		break;
	}
	case YB_PARSE_QUEUE_QUERY:
		if (server->sync_request > server->sync_reply) {
			server->sync_request--;
		} else {
			od_instance_t *instance = server->global->instance;
			od_error(&instance->logger, "parse queue cleanup",
				 client, server,
				 "discarded Query with no pending sync request");
		}
		server->yb_unnamed_prep_stmt_client_id =
			entry->prev_unnamed_client_id;
		break;
	case YB_PARSE_QUEUE_UNNAMED_PARSE:
	case YB_PARSE_QUEUE_UNNAMED_CLOSE:
		server->yb_unnamed_prep_stmt_client_id =
			entry->prev_unnamed_client_id;
		break;
	}
}

/*
 * YB: Invoked when the backend sends YB_BE_SYNC_ACK ('Y'). Postgres emits this
 * while handling the client's extended-query Sync message (FE type 'S').
 */
int yb_drain_parse_queue_till_sync(od_server_t *server, od_client_t *client)
{
	od_instance_t *instance = server->global->instance;
	yb_od_parse_queue_t *parse_queue = &server->parse_queue;

	if (yb_od_parse_queue_empty(parse_queue))
		return OK_RESPONSE;

	/*
	 * We have undo records for state transitions S1 -> S2 -> ... -> Sn stored
	 * as U1, U2, ..., U{n-1} respectively. We're at state Sn currently and need to
	 * apply U{n-1} to get to state S{n-1} and so on. Thus, the undo records need
	 * to be applied in reverse.
	 * For that, first collect them in an array and then iterate on it in reverse.
	 */
	int cap = yb_od_parse_queue_count(parse_queue);
	yb_od_parse_queue_entry_t *entries =
		malloc(cap * sizeof(yb_od_parse_queue_entry_t));
	if (entries == NULL) {
		od_error(&instance->logger, "parse queue cleanup", client,
			 server,
			 "failed to allocate undo buffer, skipping drain");
		return NOT_OK_RESPONSE;
	}

	int count = 0;
	while (count < cap && !yb_od_parse_queue_empty(parse_queue)) {
		if (yb_od_parse_queue_dequeue_take(parse_queue,
						   &entries[count]) != 0) {
			od_error(&instance->logger, "parse queue cleanup",
				 client, server,
				 "failed to dequeue parse queue");
			break;
		}
		yb_od_parse_queue_kind_t kind = entries[count].kind;
		count++;
		if (kind == YB_PARSE_QUEUE_SYNC)
			break;
	}

	for (int i = count - 1; i >= 0; i--)
		yb_undo_parse_queue_entry(server, &entries[i]);

	for (int i = 0; i < count; i++)
		yb_od_parse_queue_entry_release(&entries[i]);

	free(entries);
	return OK_RESPONSE;
}

static bool yb_is_relay_paused(od_relay_t *relay)
{
	return relay->yb_paused;
}

/*
 * YB: Resume the client->server relay that was paused by OD_WAIT_SYNC when
 * od_frontend_remote_client processed a Sync packet. Re-arms the client FD
 * on epoll and, if bytes pipelined after the Sync are already buffered in
 * readahead, signals on_read so od_relay_step drains them on the next
 * iteration without waiting for a new kernel event.
 */
static int yb_resume_client_relay(od_client_t *client)
{
	od_relay_t *client_relay = &client->relay;
	if (!client_relay->yb_paused)
		return 0;
	client_relay->yb_paused = false;
	if (client_relay->src && client_relay->src->io)
	{
		int rc = od_io_read_start(client_relay->src);
		if (rc == -1) {
			od_instance_t *instance = client->global->instance;
			od_error(&instance->logger, "main", client, client->server,
				 "failed to start client read after Sync: %s",
				 od_io_error(client_relay->src));
			return rc;
		}
	}
	/*
	 * Only signal on_read when the readahead already holds bytes that the
	 * paused pipeline did not get to process (e.g. queries pipelined after
	 * the Sync). If readahead is empty, level-triggered epoll will deliver
	 * the wakeup naturally once new bytes arrive from the client, avoiding
	 * a spurious OD_ATTACH that would hold a backend connection idle.
	 */
	if (client_relay->src && client_relay->src->on_read &&
	    od_relay_data_pending(client_relay))
		machine_cond_signal(client_relay->src->on_read);
	return 0;
}

static od_frontend_status_t od_frontend_remote_server(od_relay_t *relay,
						      char *data, int size)
{
	od_client_t *client = relay->on_packet_arg;
	od_server_t *server = client->server;
	od_route_t *route = client->route;
	od_instance_t *instance = client->global->instance;

	kiwi_be_type_t type = *data;
	if (instance->config.log_debug)
		od_debug(&instance->logger, "main", client, server, "%s",
			 kiwi_be_type_to_string(type));

	int is_deploy = od_server_in_deploy(server);
	int is_ready_for_query = 0;

	int rc;
	bool skip_forward_to_client = false;
	switch (type) {
	case YB_BE_CLOSE_COMPLETE_PREP_STMT_NAME:
		// YB: Custom packet not required to be forwarded to client.
		od_backend_evict_server_hashmap(server, "close prepared statement", data, size);
		skip_forward_to_client = true;
		break;
	case YB_BE_YB_PARSE_COMPLETE: {
		// YB: Custom parse complete packet not required to be forwarded to client.
		skip_forward_to_client = true;
		YbParseType yb_parse_type;
		if (yb_backend_update_prep_stmt(server, "yb parse complete", data,
						size, &yb_parse_type) == -1)
			return relay->error_read;
		if (yb_parse_type == YB_PARSE_NORMAL ||
		    yb_parse_type == YB_PARSE_FORCE) {
			machine_msg_t *pmsg = kiwi_be_write_parse_complete(NULL);
			if (pmsg == NULL)
				return relay->error_read;
			rc = machine_iov_add(relay->iov, pmsg);
			if (rc == -1) {
				machine_msg_free(pmsg);
				od_error(&instance->logger, "yb parse complete",
					 client, server, "out of memory");
				return relay->error_read;
			}
		}
		break;
	}
	case KIWI_BE_ERROR_RESPONSE:
		od_backend_error(server, "main", data, size);
		break;
	case KIWI_BE_PARAMETER_STATUS:
		od_error(
			&instance->logger, "main", client, server,
			"Refusing to parse unexpected 'S' ParameterStatus message from Postgres");
		break;
	case YB_CONN_MGR_PARAMETER_STATUS:
		rc = od_backend_update_parameter(server, "main", data, size,
						 is_deploy);
		if (rc == -1)
			return relay->error_read;
		break;
	case KIWI_BE_COPY_IN_RESPONSE:
		server->yb_in_response_received++;
		/*
		 * YB: Resume the client relay so CopyDone, CopyData
		 * packets can be forwarded to the backend if not already
		 * forwarded.
		 */
		if (yb_is_server_in_copy_in_mode(server) &&
			yb_is_relay_paused(&client->relay))
		{
			assert(instance->config.yb_wait_for_rfq_on_sync);
			/*
				* YB: Copy command has been sent via extended query
				* protocol, so don't expect a ReadyForQuery nor YB_BE_SYNC_ACK
				* packet for the sync already forwarded.
				*/
			od_server_sync_reply(server);
			/*
				* YB: A Sync was enqueued into the parse queue (see KIWI_FE_SYNC
				* handling) for which no RFQ nor YB_SYNC_ACK would be returned
				* by backend, therefore dequeue it.
				* The last entry of the parse queue must be a SYNC.
				*/
			yb_od_parse_queue_entry_t tail_entry;
			if (yb_od_parse_queue_peek_last(&server->parse_queue,
							&tail_entry) != 0) {
				od_error(&instance->logger, "copy in response resume relay", client,
						server, "failed to peek last entry in parse queue");
				return relay->error_read;
			}
			if (tail_entry.kind != YB_PARSE_QUEUE_SYNC) {
				od_error(&instance->logger, "copy in response resume relay", client,
						server, "last entry in parse queue is not a SYNC");
				return relay->error_read;
			}
			yb_od_parse_queue_remove_last(&server->parse_queue);

			/* Resume the client relay */
			rc = yb_resume_client_relay(client);
			if (rc != 0) {
				od_error(&instance->logger, "copy in response resume relay", client,
						server,
						"failed to resume client read on "
						"CopyInResponse: %s",
						od_io_error(client->relay.src));
				return relay->error_read;
			}
		}
		break;
	case KIWI_BE_COPY_OUT_RESPONSE:
		server->yb_out_response_received++;
		break;
	case KIWI_BE_COPY_DONE:
		/* should go after copy out
		* states that backend copy ended
		*/
		server->yb_done_fail_for_copy_out_response++;
		break;
	case KIWI_BE_COPY_FAIL:
		/*
		* states that backend copy failed
		*/
		return relay->error_write;
	case KIWI_BE_READY_FOR_QUERY: {
		is_ready_for_query = 1;
		od_backend_ready(server, data, size);
		/* YB: The client is idle from the end of its command. */
		client->time_last_active = machine_time_us();

		if (is_deploy)
			server->deploy_sync--;

		if (!server->synced_settings) {
			server->synced_settings = true;
			break;
		}
		/* update server stats */
		int64_t query_time = 0;
		od_stat_query_end(&route->stats, &server->stats_state,
				  server->is_transaction, &query_time);
		if (instance->config.log_debug && query_time > 0) {
			od_debug(&instance->logger, "main", server->client,
				 server, "query time: %" PRIi64 " microseconds",
				 query_time);
		}

		break;
	}
	case YB_BE_SYNC_ACK:
		if (yb_drain_parse_queue_till_sync(server, client) ==
		    NOT_OK_RESPONSE)
			return relay->error_read;
		skip_forward_to_client = true;
		break;
	case KIWI_BE_CLOSE_COMPLETE:
		yb_backend_handle_close_complete(server, "close complete");
		break;
	case YB_BE_YB_QUERY_ACK:
		skip_forward_to_client = true;
		if (!is_deploy)
			yb_backend_handle_query_ack(server, "yb query ack");
		break;
	case YB_KIWI_BE_OBJECT_DROPPED:
		skip_forward_to_client = true;
		if (yb_handle_object_dropped_pkt(server, data, size) == -1)
			return relay->error_read;
		break;
#ifndef YB_SUPPORT_FOUND
	case KIWI_BE_PARSE_COMPLETE:
		if (route->rule->pool->reserve_prepared_statement) {
			// skip msg
			is_deploy = 1;
		}
#else
	case KIWI_BE_PARSE_COMPLETE:
		if (route->rule->pool->reserve_prepared_statement) {
			od_error(&instance->logger, "main", client, server,
				 "unexpected ParseComplete packet from server");
		}
		break;
#endif
	default:
		break;
	}

	/*
	 * If route is invalid, no need to wait for READYFORQUERY packet
	 * from the backend. Physical connection will be closed.
	 */
	if (yb_is_route_invalid(server->route))
		return OD_ESERVER_READ;

	/* error was caught during the deploy phase, return and forward to client */
	if (client->deploy_err)
		return YB_OD_DEPLOY_ERR;

	/* discard replies during configuration deploy */
	if (is_deploy || skip_forward_to_client)
		return OD_SKIP;

	if (route->id.physical_rep || route->id.logical_rep) {
		// do not detach server connection on replication
		// the exceptional case in offine: ew are going to shut down here
		if (server->offline) {
			return OD_DETACH;
		}
	} else {
		if (is_ready_for_query && od_server_synchronized(server)) {
			int rc = yb_resume_client_relay(client);
			if (rc != 0) {
				od_error(&instance->logger, "wait sync", client, server,
					"failed to resume client read after Sync: %s",
					od_io_error(client->relay.src));
				return OD_ECLIENT_READ;
			}
			switch (route->rule->pool->pool) {
			case OD_RULE_POOL_STATEMENT:
				return OD_DETACH;
			case OD_RULE_POOL_TRANSACTION:
				if (!server->is_transaction) {
					/* Check for stickiness */
					if (server->yb_sticky_connection) {
						od_debug(&instance->logger, "sticky connection", client,
							server, "sticky connection established");
					} else
						return OD_DETACH;
				}
				break;
			case OD_RULE_POOL_SESSION:
				if (server->offline &&
				    !server->is_transaction) {
					return OD_DETACH;
				}
				break;
			}
		}
	}

	return OD_OK;
}

static inline od_retcode_t od_frontend_log_query(od_instance_t *instance,
						 od_client_t *client,
						 char *data, int size)
{
	uint32_t query_len;
	char *query;
	int rc;
	rc = kiwi_be_read_query(data, size, &query, &query_len);
	if (rc == -1)
		return NOT_OK_RESPONSE;

	yb_od_query(&instance->logger, "query", client, NULL, "%.*s", query_len,
	       query);
	return OK_RESPONSE;
}

static inline od_retcode_t od_frontend_log_describe(od_instance_t *instance,
						    od_client_t *client,
						    char *data, int size)
{
	uint32_t name_len;
	char *name;
	int rc;
	kiwi_fe_describe_type_t t;
	rc = kiwi_be_read_describe(data, size, &name, &name_len, &t);
	if (rc == -1)
		return NOT_OK_RESPONSE;

	od_log(&instance->logger, "describe", client, client->server,
	       "(%s) name: %.*s",
	       t == KIWI_FE_DESCRIBE_PORTAL ? "portal" : "statement", name_len,
	       name);
	return OK_RESPONSE;
}

static inline od_retcode_t od_frontend_log_execute(od_instance_t *instance,
						   od_client_t *client,
						   char *data, int size)
{
	uint32_t name_len;
	char *name;
	int rc;
	rc = kiwi_be_read_execute(data, size, &name, &name_len);
	if (rc == -1)
		return NOT_OK_RESPONSE;

	yb_od_query(&instance->logger, "execute", client, client->server,
	       "name: %.*s", name_len, name);
	return OK_RESPONSE;
}

static inline od_retcode_t od_frontend_parse_close(char *data, int size,
						   char **name,
						   uint32_t *name_len,
						   kiwi_fe_close_type_t *type)
{
	int rc;
	rc = kiwi_be_read_close(data, size, name, name_len, type);
	if (rc == -1)
		return NOT_OK_RESPONSE;
	return OK_RESPONSE;
}

static inline od_retcode_t od_frontend_log_close(od_instance_t *instance,
						 od_client_t *client,
						 char *name, uint32_t name_len,
						 kiwi_fe_close_type_t type)
{
	switch (type) {
	case KIWI_FE_CLOSE_PORTAL:
		yb_od_query(&instance->logger, "close", client, client->server,
		       "portal, name: %.*s", name_len, name);
		return OK_RESPONSE;
	case KIWI_FE_CLOSE_PREPARED_STATEMENT:
		yb_od_query(&instance->logger, "close", client, client->server,
		       "prepared statement, name: %.*s", name_len, name);
		return OK_RESPONSE;
	default:
		yb_od_query(&instance->logger, "close", client, client->server,
		       "unknown close type, name: %.*s", name_len, name);
		return NOT_OK_RESPONSE;
	}
}

static inline od_retcode_t od_frontend_log_parse(od_instance_t *instance,
						 od_client_t *client,
						 char *context, char *data,
						 int size)
{
	uint32_t query_len;
	char *query;
	uint32_t name_len;
	char *name;
	int rc;
	rc = kiwi_be_read_parse(data, size, &name, &name_len, &query,
				&query_len);
	if (rc == -1)
		return NOT_OK_RESPONSE;

	yb_od_query(&instance->logger, context, client, client->server, "%.*s %.*s",
	       name_len, name, query_len, query);
	return OK_RESPONSE;
}

static inline od_retcode_t od_frontend_log_bind(od_instance_t *instance,
						od_client_t *client, char *ctx,
						char *data, int size)
{
	uint32_t name_len;
	char *name;
	int rc;
	rc = kiwi_be_read_bind_stmt_name(data, size, &name, &name_len);
	if (rc == -1)
		return NOT_OK_RESPONSE;

	yb_od_query(&instance->logger, ctx, client, client->server, "bind %.*s",
	       name_len, name);
	return OK_RESPONSE;
}

void yb_lru_on_new_insert(od_server_t *server,
					yb_od_hash_64_t yb_stmt_hash,
					od_hashmap_elt_t *server_key_desc)
{
	od_hashmap_list_item_t *item = yb_od_hashmap_find_item(
		server->prep_stmts, yb_stmt_hash, server_key_desc);
	if (item) {
		od_list_append(&server->yb_prep_stmt_lru, &item->yb_lru_link);
		server->yb_prep_stmt_count++;
	}
}

void yb_lru_on_cache_hit(od_server_t *server,
				       yb_od_hash_64_t yb_stmt_hash,
				       od_hashmap_elt_t *server_key_desc)
{
	od_hashmap_list_item_t *item = yb_od_hashmap_find_item(
		server->prep_stmts, yb_stmt_hash, server_key_desc);
	if (item) {
		od_list_unlink(&item->yb_lru_link);
		od_list_append(&server->yb_prep_stmt_lru, &item->yb_lru_link);
	}
}

static inline machine_msg_t *od_frontend_rewrite_msg(char *data, int size,
						     int opname_start_offset,
						     int operator_name_len,
						     yb_od_hash_64_t body_hash)
{
	machine_msg_t *msg = machine_msg_create(size - operator_name_len +
						YB_OD_HASH_64_LEN);
	char *rewrite_data = machine_msg_data(msg);

	// packet header
	memcpy(rewrite_data, data, opname_start_offset);
	// prefix for opname
	od_snprintf(rewrite_data + opname_start_offset, YB_OD_HASH_64_LEN,
		    "%016" PRIx64, body_hash);
	// rest of msg
	memcpy(rewrite_data + opname_start_offset + YB_OD_HASH_64_LEN,
	       data + opname_start_offset + operator_name_len,
	       size - opname_start_offset - operator_name_len);
	// set proper size to package
	kiwi_header_set_size((kiwi_header_t *)rewrite_data,
			     size - operator_name_len + YB_OD_HASH_64_LEN);

	return msg;
}

/*
 * YB: Prepare the key using which we identify the index of the server hashmap to search.
 */
char *yb_prepare_server_key(char *stmt_name, int stmt_name_len, char *query_string,
								 int query_string_len, int *server_key_len)
{
	*server_key_len = (stmt_name_len - 1) + query_string_len;
	char *server_key = (char *)malloc(*server_key_len + 1);
	if (server_key == NULL) {
		return NULL;
	}

	/*
	 * Prune \0 at the end of only stmt_name. It is possible that
	 * the query_string contains information about parameters being used, so do
	 * not prune it.
	 */
	memcpy(server_key, stmt_name, stmt_name_len - 1);
	memcpy(server_key + stmt_name_len - 1 , query_string, query_string_len);
	server_key[*server_key_len] = '\0';

	return server_key;
}

__attribute__((format(printf, 5, 6)))
static od_frontend_status_t
yb_frontend_throw_error(od_relay_t *relay, od_client_t *client,
			od_server_t *server, char *sqlstate, char *fmt, ...)
{
	od_instance_t *instance = client->global->instance;

	char message[512];
	va_list args;
	va_start(args, fmt);
	od_vsnprintf(message, sizeof(message), fmt, args);
	va_end(args);

	od_log(&instance->logger, "throw error", client, server, "%s: %s",
	       sqlstate, message);

	machine_msg_t *msg =
		kiwi_fe_write_yb_throw_error(NULL, sqlstate, message);
	if (msg == NULL)
		return OD_EOOM;

	if (machine_iov_add(relay->iov, msg) == -1) {
		machine_msg_free(msg);
		od_error(&instance->logger, "throw error", client, server,
			 "out of memory");
		return OD_EOOM;
	}

	return OD_SKIP;
}

static od_frontend_status_t od_frontend_remote_client(od_relay_t *relay,
						      char *data, int size)
{
	/*
	 * YB: This is called during relay processing, so any message to be forwarded
	 * needs to be added to the relay->iov buffer and not written using od_write.
	 * The latter can cause a TCP deadlock in case the TCP write buffer is full
	 */
	od_client_t *client = relay->on_packet_arg;
	od_instance_t *instance = client->global->instance;
	(void)size;
	od_route_t *route = client->route;
	assert(route != NULL);

	kiwi_fe_type_t type = *data;
	if (type == KIWI_FE_TERMINATE)
		return OD_STOP;

	if (yb_kiwi_fe_is_internal_type(type)) {
		od_error(&instance->logger, "remote client", client,
			 client->server,
			 "unexpected internal packet type '%c' from client",
			 type);
		return OD_ECLIENT_READ;
	}

	/* get server connection from the route pool and write
	   configuration */
	od_server_t *server = client->server;
	assert(server != NULL);

	if (instance->config.log_debug)
		od_debug(&instance->logger, "remote client", client, server,
			 "%s", kiwi_fe_type_to_string(type));

	od_frontend_status_t retstatus = OD_OK;
	/*
	 * YB: This will be set to false if the packet produces a
	 * ReadyForQuery response
	 */
	server->yb_has_unsynced_pending_packets = true;
	switch (type) {
	case KIWI_FE_COPY_DONE:
	case KIWI_FE_COPY_FAIL:
		/* client finished copy */
		server->yb_done_fail_for_copy_in_response++;
		/*
		 * YB: CopyDone/CopyFail packets work like Sync, as the
		 * backend will exit Copy sub-protocol and then revert to
		 * simple query/extended query protocol. Then it sends a
		 * ReadyForQuery packet
		 */
		server->yb_has_unsynced_pending_packets = false;
		break;
	case KIWI_FE_QUERY:
		if (instance->config.log_query || route->rule->log_query)
			od_frontend_log_query(instance, client, data, size);
		if (route->rule->pool->reserve_prepared_statement) {
			if (yb_od_parse_queue_enqueue_query(
				    &server->parse_queue,
				    &server->yb_unnamed_prep_stmt_client_id) ==
			    -1)
				return OD_EOOM;
			server->yb_unnamed_prep_stmt_client_id = client->id;
		}
		/* update server sync state */
		od_server_sync_request(server, 1);
		break;
	case KIWI_FE_FUNCTION_CALL:
		od_server_sync_request(server, 1);
		break;
	case KIWI_FE_SYNC:
		if (yb_is_server_in_copy_in_mode(server)) {
			/* YB: User has executed COPY From, forward the packet as it is */
			break;
		}
		/* update server sync state */
		od_server_sync_request(server, 1);
		if (route->rule->pool->reserve_prepared_statement) {
			if (yb_od_parse_queue_enqueue_sync(&server->parse_queue) == -1)
				return OD_EOOM;
		}
		/*
		 * YB: When yb_wait_for_rfq_on_sync is enabled, pause the
		 * client->server relay after the Sync until the backend's
		 * matching ReadyForQuery is forwarded back to the client.
		 * This preserves extended-query batch ordering across pool
		 * boundaries.
		 */
		if (instance->config.yb_wait_for_rfq_on_sync)
			retstatus = OD_WAIT_SYNC;
		break;
	case KIWI_FE_DESCRIBE:
		if (instance->config.log_query || route->rule->log_query)
			od_frontend_log_describe(instance, client, data, size);

		if (route->rule->pool->reserve_prepared_statement) {
			uint32_t operator_name_len;
			char *operator_name;
			int rc;
			kiwi_fe_describe_type_t type;
			rc = kiwi_be_read_describe(data, size, &operator_name,
						   &operator_name_len, &type);
			if (rc == -1) {
#ifndef YB_SUPPORT_FOUND
				return OD_ECLIENT_READ;
#else // YB_SUPPORT_FOUND
				retstatus = yb_frontend_throw_error(
					relay, client, server, "08P01",
					"invalid string in message");
				break;
#endif // YB_SUPPORT_FOUND
			}
			if (type != KIWI_FE_DESCRIBE_PORTAL &&
			    type != KIWI_FE_DESCRIBE_PREPARED_STATEMENT) {
				retstatus = yb_frontend_throw_error(
					relay, client, server, "08P01",
					"invalid DESCRIBE message subtype %d",
					(int)(unsigned char)type);
				break;
			}
			if (type == KIWI_FE_DESCRIBE_PORTAL) {
				break; // skip this, we obly need to rewrite statement
			}

			/* YB: unnamed prepared statement, check if re-parse needed */
			if (operator_name[0] == '\0') {
				if (od_id_cmp(
					    &client->id,
					    &server->yb_unnamed_prep_stmt_client_id))
					break;

				if (client->yb_unnamed_prep_stmt.description ==
				    NULL) {
					retstatus = yb_frontend_throw_error(
						relay, client, server, "26000",
						"unnamed prepared statement does not exist");
					break;
				}

				machine_msg_t *msg_new = NULL;
				msg_new = kiwi_fe_write_parse_description(
					NULL, client->yb_unnamed_prep_stmt.operator_name,
					client->yb_unnamed_prep_stmt.operator_name_len,
					client->yb_unnamed_prep_stmt.description,
					client->yb_unnamed_prep_stmt.description_len,
					YB_PARSE_REDEPLOY, "", 1);

				if (instance->config.log_query ||
					route->rule->log_query) {
					od_frontend_log_parse(
						instance, client,
						"rewrite parse",
						machine_msg_data(msg_new),
						machine_msg_size(msg_new));
				}

				od_stat_parse(&route->stats);

				if (yb_od_parse_queue_enqueue_unnamed_parse(
					    &server->parse_queue,
					    &server->yb_unnamed_prep_stmt_client_id) ==
				    -1)
					return OD_EOOM;

				server->yb_unnamed_prep_stmt_client_id =
					client->id;

				rc = machine_iov_add(relay->iov, msg_new);
				if (rc == -1) {
					od_error(&instance->logger,
						 "rewrite parse", NULL, server,
						 "out of memory");
					return OD_EOOM;
				}

				break;
			}

			assert(client->prep_stmt_ids);
			int opname_start_offset =
				kiwi_be_describe_opname_offset(data, size);
			if (opname_start_offset < 0) {
				return OD_ECLIENT_READ;
			}

			od_hashmap_elt_t key;
			key.len = operator_name_len;
			key.data = operator_name;

			yb_od_hash_64_t keyhash =
				yb_od_murmur_hash_64(key.data, key.len);
			od_hashmap_elt_t *desc = od_hashmap_find(
				client->prep_stmt_ids, keyhash, &key);

			if (desc == NULL) {
				od_debug(
					&instance->logger, "remote client",
					client, server,
					"%.*s (len %d) (%" PRIu64 ") operator was not prepared by this client",
					operator_name_len, operator_name,
					operator_name_len, keyhash);
				retstatus = yb_frontend_throw_error(
					relay, client, server, "26000",
					"prepared statement \"%s\" does not exist",
					operator_name);
				break;
			}

			int server_key_len = 0;
			char *server_key = yb_prepare_server_key(operator_name, operator_name_len,
						desc->data, desc->len,
						&server_key_len);

			if (!server_key) {
				od_error(&instance->logger, "describe", client,
					 server, "failed to allocate memory");
				return OD_EOOM;
			}

			od_hashmap_elt_t server_key_desc = {server_key, server_key_len};

			yb_od_hash_64_t yb_stmt_hash = yb_od_murmur_hash_64(
				server_key_desc.data, server_key_desc.len);

			od_debug(&instance->logger, "rewrite describe", client,
				 server, "statement: %.*s, hash: %016" PRIx64,
				 (int)desc->len, (char *)desc->data, yb_stmt_hash);

			char opname[YB_OD_HASH_64_LEN];
			od_snprintf(opname, YB_OD_HASH_64_LEN, "%016" PRIx64,
				    yb_stmt_hash);

			od_hashmap_elt_t *value_ptr = od_hashmap_find(
				server->prep_stmts, yb_stmt_hash,
				&server_key_desc);
			if (value_ptr == NULL) {
				od_debug(
					&instance->logger,
					 "rewrite parse before describe", client,
					 server,
					 "deploy %.*s operator hash %016" PRIx64
					 " to server",
					 (int)server_key_desc.len,
					 (char *)server_key_desc.data, keyhash);
				free(server_key_desc.data);
				// rewrite msg
				// allocate prepered statement under name equal to yb_stmt_hash

				machine_msg_t *msg;
				msg = kiwi_fe_write_parse_description(
					NULL, opname, YB_OD_HASH_64_LEN,
					desc->data, desc->len,
					YB_PARSE_REDEPLOY,
					operator_name, operator_name_len);
				if (msg == NULL) {
					return OD_ESERVER_WRITE;
				}

				if (instance->config.log_query ||
				    route->rule->log_query) {
					od_frontend_log_parse(
						instance, client,
						"rewrite parse",
						machine_msg_data(msg),
						machine_msg_size(msg));
				}

				od_stat_parse(&route->stats);
				rc = machine_iov_add(relay->iov, msg);
				retstatus = OD_SKIP;
				if (rc == -1) {
					od_error(&instance->logger, "describe",
						 NULL, server, "out of memory");
					return OD_EOOM;
				}
				if (yb_od_parse_queue_enqueue_named_redeploy(
					    &server->parse_queue) == -1)
					return OD_EOOM;
			} else {
				yb_lru_on_cache_hit(server, yb_stmt_hash,
						    &server_key_desc);
				int *refcnt;
				refcnt = value_ptr->data;
				*refcnt = 1 + *refcnt;
				free(server_key_desc.data);
			}

			machine_msg_t *msg;
			msg = kiwi_fe_write_describe(NULL, 'S', opname,
						     YB_OD_HASH_64_LEN);

			if (msg == NULL) {
				return OD_ESERVER_WRITE;
			}

			if (instance->config.log_query ||
			    route->rule->log_query) {
				od_frontend_log_describe(instance, client,
							 machine_msg_data(msg),
							 machine_msg_size(msg));
			}

			// msg if deallocated automaictly
			rc = machine_iov_add(relay->iov, msg);
			retstatus = OD_SKIP;
			if (rc == -1) {
				od_error(&instance->logger, "describe", NULL,
					 server, "out of memory");
				return OD_EOOM;
			}
		}
		break;
	case KIWI_FE_PARSE:
		if (instance->config.log_query || route->rule->log_query)
			od_frontend_log_parse(instance, client, "parse", data,
					      size);

		if (route->rule->pool->reserve_prepared_statement) {
			/* skip client parse msg */
			kiwi_prepared_statement_t desc;
			int rc;
			rc = kiwi_be_read_parse_dest(data, size, &desc);
			if (rc) {
#ifndef YB_SUPPORT_FOUND
				return OD_ECLIENT_READ;
#else // YB_SUPPORT_FOUND
				retstatus = yb_frontend_throw_error(
					relay, client, server, "08P01",
					"invalid string in message");
				break;
#endif // YB_SUPPORT_FOUND
			}

			/* YB: unnamed prepared statement, separately track */
			if (desc.operator_name[0] == '\0') {
				if (yb_od_parse_queue_enqueue_unnamed_parse(
					    &server->parse_queue,
					    &server->yb_unnamed_prep_stmt_client_id) ==
				    -1)
					return OD_EOOM;

				server->yb_unnamed_prep_stmt_client_id = client->id;

				machine_msg_t *msg;
				msg = kiwi_fe_write_parse_description(
					NULL, desc.operator_name,
					desc.operator_name_len,
					desc.description,
					desc.description_len,
					YB_PARSE_NORMAL, "", 1);
				if (msg == NULL) {
					return OD_ESERVER_WRITE;
				}

				rc = machine_iov_add(relay->iov, msg);
				retstatus = OD_SKIP;
				if (rc == -1) {
					od_error(&instance->logger, "parse",
						 NULL, server, "out of memory");
					return OD_EOOM;
				}
				break;
			}

			yb_od_hash_64_t keyhash = yb_od_murmur_hash_64(
				desc.operator_name, desc.operator_name_len);
			od_debug(&instance->logger, "parse", client, server,
				 "saving %.*s operator hash %016" PRIx64,
				 (int)desc.operator_name_len, desc.operator_name,
				 keyhash);

			od_hashmap_elt_t key;
			key.len = desc.operator_name_len;
			key.data = desc.operator_name;

			od_hashmap_elt_t value;
			value.len = desc.description_len;
			value.data = desc.description;

			od_hashmap_elt_t *value_ptr = &value;

			assert(client->prep_stmt_ids);

#ifndef YB_SUPPORT_FOUND
			int opname_start_offset =
				kiwi_be_parse_opname_offset(data, size);
			if (opname_start_offset < 0) {
				return OD_ECLIENT_READ;
			}

			yb_od_hash_64_t body_hash = yb_od_murmur_hash_64(
				data + opname_start_offset +
					desc.operator_name_len,
				size - opname_start_offset -
					desc.operator_name_len);

			if (od_hashmap_insert(client->prep_stmt_ids, keyhash,
					      &key, &value_ptr)) {
				if (value_ptr->len != desc.description_len ||
				    strncmp(desc.description, value_ptr->data,
					    value_ptr->len) != 0) {
					value_ptr->len = desc.description_len;
					value_ptr->data = desc.description;

					/* redeploy
					* previous
					* client allocated prepared stmt with same name
					*/
					char buf[YB_OD_HASH_64_LEN];
					od_snprintf(buf, YB_OD_HASH_64_LEN,
						    "%016" PRIx64, body_hash);

					msg = kiwi_fe_write_close(
						NULL, 'S', buf,
						YB_OD_HASH_64_LEN);
					if (msg == NULL) {
						return OD_ESERVER_WRITE;
					}
					rc = od_write(&server->io, &msg);
					if (rc == -1) {
						od_error(&instance->logger,
							 "parse", NULL, server,
							 "write error: %s",
							 od_io_error(
								 &server->io));
						return OD_ESERVER_WRITE;
					}
					msg = kiwi_fe_write_parse_description(
						NULL, buf, YB_OD_HASH_64_LEN,
						desc.description,
						desc.description_len);
					if (msg == NULL) {
						return OD_ESERVER_WRITE;
					}
				} else {
					char buf[YB_OD_HASH_64_LEN];
					od_snprintf(buf, YB_OD_HASH_64_LEN,
						    "%016" PRIx64, body_hash);
					msg = kiwi_fe_write_parse_description(
						NULL, buf, YB_OD_HASH_64_LEN,
						desc.description,
						desc.description_len);
					if (msg == NULL) {
						return OD_ESERVER_WRITE;
					}
				}
			} else {
				char buf[YB_OD_HASH_64_LEN];
				od_snprintf(buf, YB_OD_HASH_64_LEN,
					    "%016" PRIx64, body_hash);
				msg = kiwi_fe_write_parse_description(
					NULL, buf, YB_OD_HASH_64_LEN,
					desc.description, desc.description_len);
				if (msg == NULL) {
					return OD_ESERVER_WRITE;
				}
			}
#endif

			od_hashmap_elt_t *prev_desc = od_hashmap_find(
				client->prep_stmt_ids, keyhash, &key);
			if (yb_od_parse_queue_enqueue_named_parse(
				    &server->parse_queue, desc.operator_name,
				    prev_desc ? prev_desc->data : NULL,
				    prev_desc ? prev_desc->len : 0) == -1)
				return OD_EOOM;

			od_hashmap_insert(client->prep_stmt_ids, keyhash, &key, &value_ptr);

			int server_key_len = 0;
			char *server_key = yb_prepare_server_key(desc.operator_name, desc.operator_name_len,
						desc.description, desc.description_len,
						&server_key_len);

			if (!server_key) {
				od_error(&instance->logger, "parse", client,
					 server, "failed to allocate memory");
				return OD_EOOM;
			}

			yb_od_hash_64_t yb_stmt_hash = yb_od_murmur_hash_64(
				server_key, server_key_len);
			free(server_key);

			char buf[YB_OD_HASH_64_LEN];
			od_snprintf(buf, YB_OD_HASH_64_LEN, "%016" PRIx64,
				    yb_stmt_hash);

			/*
			 * YB: Always send a ForceParse, it is a no-op on the
			 * backend if the prep stmt already exists.
			 */
			machine_msg_t *msg;
			msg = kiwi_fe_write_parse_description(
				NULL, buf, YB_OD_HASH_64_LEN, desc.description,
				desc.description_len, YB_PARSE_FORCE,
				desc.operator_name, desc.operator_name_len);
			if (msg == NULL) {
				return OD_ESERVER_WRITE;
			}

			if (instance->config.log_query ||
			    route->rule->log_query) {
				od_frontend_log_parse(instance, client,
						      "rewrite parse",
						      machine_msg_data(msg),
						      machine_msg_size(msg));
			}

			// stat backend parse msg
			od_stat_parse(&route->stats);

			rc = machine_iov_add(relay->iov, msg);
			retstatus = OD_SKIP;
			if (rc == -1) {
				od_error(&instance->logger, "parse", NULL,
					 server, "out of memory");
				return OD_EOOM;
			}
#ifndef YB_SUPPORT_FOUND
			machine_msg_t *pmsg;
			pmsg = kiwi_be_write_parse_complete(NULL);
			if (pmsg == NULL) {
				return OD_ESERVER_WRITE;
			}
			rc = od_write(&client->io, &pmsg);
			forwarded = 1;

			if (rc == -1) {
				od_error(&instance->logger, "parse", client,
					 NULL, "write error: %s",
					 od_io_error(&client->io));
				return OD_ESERVER_WRITE;
			}
#endif
		}
		break;
	case KIWI_FE_BIND:
		if (instance->config.log_query || route->rule->log_query)
			od_frontend_log_bind(instance, client, "bind", data,
					     size);

		if (route->rule->pool->reserve_prepared_statement) {
			uint32_t operator_name_len;
			char *operator_name;

			int rc;
			rc = kiwi_be_read_bind_stmt_name(
				data, size, &operator_name, &operator_name_len);

			if (rc == -1) {
#ifndef YB_SUPPORT_FOUND
				return OD_ECLIENT_READ;
#else // YB_SUPPORT_FOUND
				retstatus = yb_frontend_throw_error(
					relay, client, server, "08P01",
					"invalid string in message");
				break;
#endif // YB_SUPPORT_FOUND
			}

			/* YB: unnamed prepared statement, check if re-parse needed */
			if (operator_name[0] == '\0') {
				if (od_id_cmp(
					    &client->id,
					    &server->yb_unnamed_prep_stmt_client_id))
					break;

				if (client->yb_unnamed_prep_stmt.description ==
				    NULL) {
					retstatus = yb_frontend_throw_error(
						relay, client, server, "26000",
						"unnamed prepared statement does not exist");
					break;
				}

				machine_msg_t *msg_new = NULL;
				msg_new = kiwi_fe_write_parse_description(
					NULL, client->yb_unnamed_prep_stmt.operator_name,
					client->yb_unnamed_prep_stmt.operator_name_len,
					client->yb_unnamed_prep_stmt.description,
					client->yb_unnamed_prep_stmt.description_len,
					YB_PARSE_REDEPLOY, "", 1);

				if (instance->config.log_query ||
					route->rule->log_query) {
					od_frontend_log_parse(
						instance, client,
						"rewrite parse",
						machine_msg_data(msg_new),
						machine_msg_size(msg_new));
				}

				od_stat_parse(&route->stats);

				if (yb_od_parse_queue_enqueue_unnamed_parse(
					    &server->parse_queue,
					    &server->yb_unnamed_prep_stmt_client_id) ==
				    -1)
					return OD_EOOM;

				server->yb_unnamed_prep_stmt_client_id =
					client->id;

				rc = machine_iov_add(relay->iov, msg_new);
				if (rc == -1) {
					od_error(&instance->logger,
						 "rewrite parse", NULL, server,
						 "out of memory: %s",
						 od_io_error(&server->io));
					return OD_ESERVER_WRITE;
				}

				break;
			}

			int opname_start_offset =
				kiwi_be_bind_opname_offset(data, size);
			if (opname_start_offset < 0) {
				return OD_ECLIENT_READ;
			}

			od_hashmap_elt_t key;
			key.len = operator_name_len;
			key.data = operator_name;

			yb_od_hash_64_t keyhash =
				yb_od_murmur_hash_64(key.data, key.len);

			od_hashmap_elt_t *desc =
				(od_hashmap_elt_t *)od_hashmap_find(
					client->prep_stmt_ids, keyhash, &key);
			if (desc == NULL) {
				od_debug(
					&instance->logger, "remote client",
					client, server,
					"%.*s (%" PRIu64 ") operator was not prepared by this client",
					operator_name_len, operator_name,
					keyhash);
				retstatus = yb_frontend_throw_error(
					relay, client, server, "26000",
					"prepared statement \"%s\" does not exist",
					operator_name);
				break;
			}

			int server_key_len = 0;
			char *server_key = yb_prepare_server_key(operator_name, operator_name_len,
						desc->data, desc->len,
						&server_key_len);

			if (!server_key) {
				od_error(&instance->logger, "bind", client,
					 server, "failed to allocate memory");
				return OD_EOOM;
			}

			od_hashmap_elt_t server_key_desc = {server_key, server_key_len};

			yb_od_hash_64_t yb_stmt_hash = yb_od_murmur_hash_64(
				server_key_desc.data, server_key_desc.len);

			od_debug(&instance->logger, "rewrite bind", client,
				 server, "statement: %.*s, hash: %016" PRIx64,
				 (int)desc->len, (char *)desc->data, yb_stmt_hash);

			char opname[YB_OD_HASH_64_LEN];
			od_snprintf(opname, YB_OD_HASH_64_LEN, "%016" PRIx64,
				    yb_stmt_hash);

			od_hashmap_elt_t *value_ptr = od_hashmap_find(
				server->prep_stmts, yb_stmt_hash,
				&server_key_desc);
			if (value_ptr == NULL) {
				od_debug(
					&instance->logger,
					"rewrite parse before bind", client,
					server,
					"deploy %.*s operator hash %016" PRIx64 " to server",
					(int)server_key_desc.len, (char *)server_key_desc.data, keyhash);
				free(server_key_desc.data);
				// rewrite msg
				// allocate prepered statement under name equal to yb_stmt_hash

				machine_msg_t *msg;
				msg = kiwi_fe_write_parse_description(
					NULL, opname, YB_OD_HASH_64_LEN,
					desc->data, desc->len,
					YB_PARSE_REDEPLOY,
					operator_name, operator_name_len);

				if (msg == NULL) {
					return OD_ESERVER_WRITE;
				}

				if (instance->config.log_query ||
				    route->rule->log_query) {
					od_frontend_log_parse(
						instance, client,
						"rewrite parse",
						machine_msg_data(msg),
						machine_msg_size(msg));
				}

				od_stat_parse(&route->stats);
				rc = machine_iov_add(relay->iov, msg);
				retstatus = OD_SKIP;
				if (rc == -1) {
					od_error(&instance->logger,
						 "rewrite parse", NULL, server,
						 "out of memory");
					return OD_EOOM;
				}
				if (yb_od_parse_queue_enqueue_named_redeploy(
					    &server->parse_queue) == -1)
					return OD_EOOM;
			} else {
				yb_lru_on_cache_hit(server, yb_stmt_hash,
						    &server_key_desc);
				int *refcnt = value_ptr->data;
				*refcnt = 1 + *refcnt;
				free(server_key_desc.data);
			}

			machine_msg_t *msg;
			msg = od_frontend_rewrite_msg(data, size,
						      opname_start_offset,
						      operator_name_len,
						      yb_stmt_hash);

			if (msg == NULL) {
				return OD_ESERVER_WRITE;
			}

			if (instance->config.log_query ||
			    route->rule->log_query) {
				od_frontend_log_bind(instance, client,
						     "rewrite bind",
						     machine_msg_data(msg),
						     machine_msg_size(msg));
			}

			rc = machine_iov_add(relay->iov, msg);
			retstatus = OD_SKIP;

			if (rc == -1) {
				od_error(&instance->logger, "rewrite bind",
					 NULL, server, "out of memory");
				return OD_EOOM;
			}
		}
		break;
	case KIWI_FE_EXECUTE:
		if (instance->config.log_query || route->rule->log_query)
			od_frontend_log_execute(instance, client, data, size);
		break;
	case KIWI_FE_CLOSE:
		if (route->rule->pool->reserve_prepared_statement) {
			char *name;
			uint32_t name_len;
			kiwi_fe_close_type_t type;
			int rc;

			if (od_frontend_parse_close(data, size, &name,
						    &name_len,
						    &type) != OK_RESPONSE) {
#ifndef YB_SUPPORT_FOUND
				return OD_ESERVER_WRITE;
#else // YB_SUPPORT_FOUND
				retstatus = yb_frontend_throw_error(
					relay, client, server, "08P01",
					"invalid string in message");
				break;
#endif // YB_SUPPORT_FOUND
			}

			if (type == KIWI_FE_CLOSE_PREPARED_STATEMENT &&
			    name[0] == '\0') {
				if (yb_od_parse_queue_enqueue_unnamed_close(
					    &server->parse_queue,
					    &server->yb_unnamed_prep_stmt_client_id) ==
				    -1)
					return OD_EOOM;

				server->yb_unnamed_prep_stmt_client_id =
					client->id;
			} else if (type == KIWI_FE_CLOSE_PREPARED_STATEMENT) {
				od_hashmap_elt_t key;
				key.len = name_len;
				key.data = name;

				yb_od_hash_64_t keyhash =
					yb_od_murmur_hash_64(key.data, key.len);
				od_hashmap_elt_t *desc = od_hashmap_find(
					client->prep_stmt_ids, keyhash, &key);

				if (desc != NULL) {
					if (yb_od_parse_queue_enqueue_named_close(
						    &server->parse_queue, name,
						    desc->data,
						    desc->len) == -1)
						return OD_EOOM;
					yb_od_hashmap_remove_key(
						client->prep_stmt_ids, keyhash,
						&key);
				} else {
					if (yb_od_parse_queue_enqueue_named_close(
						    &server->parse_queue, NULL,
						    NULL, 0) == -1)
						return OD_EOOM;
				}

				machine_msg_t *msg;
				msg = kiwi_fe_write_close(
					NULL,
					YB_KIWI_FE_CLOSE_ONLY_CLOSE_COMPLETE,
					"", 1);

				if (msg == NULL) {
					return OD_ESERVER_WRITE;
				}

				rc = machine_iov_add(relay->iov, msg);
				retstatus = OD_SKIP;

				if (rc == -1) {
					od_error(&instance->logger,
						 "rewrite close", client,
						 server, "out of memory");
					machine_msg_free(msg);
					return OD_EOOM;
				}
			} else if (type == KIWI_FE_CLOSE_PORTAL) {
				if (yb_od_parse_queue_enqueue_portal_close(
					    &server->parse_queue) == -1)
					return OD_EOOM;
			}

			if (instance->config.log_query ||
			    route->rule->log_query) {
				od_frontend_log_close(instance, client, name,
						      name_len, type);
			}

		} else if (instance->config.log_query ||
			   route->rule->log_query) {
			char *name;
			uint32_t name_len;
			kiwi_fe_close_type_t type;

			if (od_frontend_parse_close(data, size, &name,
						    &name_len,
						    &type) != OK_RESPONSE) {
				return OD_ESERVER_WRITE;
			}

			od_frontend_log_close(instance, client, name, name_len,
					      type);
		}
		break;
	default:
		break;
	}

	/* update server stats */
	od_stat_query_start(&server->stats_state);
	return retstatus;
}

static void od_frontend_remote_server_on_read(od_relay_t *relay, int size)
{
	od_stat_t *stats = relay->on_read_arg;
	od_stat_recv_server(stats, size);
}

static void od_frontend_remote_client_on_read(od_relay_t *relay, int size)
{
	od_stat_t *stats = relay->on_read_arg;
	od_stat_recv_client(stats, size);
}

static inline od_frontend_status_t od_frontend_poll_catchup(od_client_t *client,
							    od_route_t *route,
							    uint32_t timeout)
{
	od_instance_t *instance = client->global->instance;

	od_dbg_printf_on_dvl_lvl(
		1, "client %s polling replica for catchup with timeout %d\n",
		client->id.id, timeout);
	for (int checks = 0; checks < route->rule->catchup_checks; ++checks) {
		od_dbg_printf_on_dvl_lvl(1, "current cached time %d\n",
					 machine_timeofday_sec());
		int lag = machine_timeofday_sec() - route->last_heartbeat;
		if (lag < 0) {
			lag = 0;
		}
		if ((uint32_t)lag < timeout) {
			return OD_OK;
		}
		od_debug(
			&instance->logger, "catchup", client, NULL,
			"client %s replication %d lag is over catchup timeout %d\n",
			client->id.id, lag, timeout);
		od_frontend_info(
			client,
			"replication lag %d is over catchup timeout %d\n", lag,
			timeout);
		machine_sleep(1000);
	}
	return OD_ECATCHUP_TIMEOUT;
}

static inline od_frontend_status_t
od_frontend_remote_process_server(od_server_t *server, od_client_t *client)
{
	od_frontend_status_t status = od_relay_step(&server->relay);
	int rc;
	od_instance_t *instance = client->global->instance;

	if (status == OD_DETACH) {
		/* detach on transaction or statement pooling  */
		/* write any pending data to server first */
		status = od_relay_flush(&server->relay);
		if (status != OD_OK)
			return status;

		od_relay_detach(&client->relay);
		od_relay_stop(&server->relay);

		/* cleanup server */
		rc = od_reset(server);
		if (rc != 1) {
			return OD_ESERVER_WRITE;
		}

		od_debug(&instance->logger, "detach", client, server,
			 "client %s%.*s detached from %s%.*s",
			 client->id.id_prefix,
			 (int)sizeof(client->id.id_prefix), client->id.id,
			 server->id.id_prefix,
			 (int)sizeof(server->id.id_prefix), server->id.id);

		/* push server connection back to route pool */
		od_router_t *router = client->global->router;
		od_router_detach(router, client);
		server = NULL;
	} else if (status != OD_OK) {
		return status;
	}
	return OD_OK;
}

/*
 * YB: A client paused after a Sync is read at most until its readahead is
 * full, so its EOF can sit unread behind the bytes it pipelined. Poll it for
 * a disconnect instead, about once a second, as Postgres does with
 * client_connection_check_interval. A half-closed client counts as
 * disconnected.
 *
 * The disconnect is seen before the bytes queued ahead of the FIN are read, so
 * batches the client pipelined after this Sync are dropped, not run. Postgres
 * does the same once client_connection_check_interval fires; with its default
 * of 0 it runs them.
 *
 * Poll only once the whole batch is on the server: on exit we flush the rest
 * after we stop reading the server, which blocks forever if the server is
 * blocked writing results.
 */
#define YB_PAUSED_CLIENT_POLL_MS 1000

static bool yb_paused_client_disconnected(od_client_t *client,
					  uint64_t *last_poll_ms)
{
	od_relay_t *relay = &client->relay;

	if (!yb_is_relay_paused(relay) || machine_iov_pending(relay->iov))
		return false;
	if (machine_time_ms() - *last_poll_ms < YB_PAUSED_CLIENT_POLL_MS)
		return false;
	*last_poll_ms = machine_time_ms();

	od_io_poll(relay->src);
	if (machine_connected(relay->src->io))
		return false;
	/* Name the cause in the cleanup log instead of a stale errno string. */
	snprintf(relay->src->yb_error, sizeof(relay->src->yb_error),
		 "seen by poll while paused after Sync");
	/* Level-triggered epoll would keep reporting it during the cleanup. */
	od_io_read_stop(relay->src);
	return true;
}

static od_frontend_status_t od_frontend_remote(od_client_t *client)
{
	od_route_t *route = client->route;
	client->cond = machine_cond_create();

	if (client->cond == NULL) {
		return OD_EOOM;
	}

	od_frontend_status_t status;

	/* enable client notification mechanism */
	int rc;
	rc = machine_read_start(client->notify_io, client->cond);
	if (rc == -1) {
		return OD_ECLIENT_READ;
	}

	bool reserve_session_server_connection =
		route->rule->reserve_session_server_connection;

	status = od_relay_start(&client->relay, client->cond, OD_ECLIENT_READ,
				OD_ESERVER_WRITE,
				od_frontend_remote_client_on_read,
				&route->stats, od_frontend_remote_client,
				client, reserve_session_server_connection);

	if (status != OD_OK) {
		return status;
	}

	od_server_t *server = NULL;
	od_instance_t *instance = client->global->instance;
	/* YB */
	uint64_t yb_last_poll_ms = 0;
	client->time_last_active = machine_time_us();

	for (;;) {
		for (;;) {
			if (od_should_drop_connection(client, server)) {
				/* Odyssey is going to shut down or client conn is dropped
				* due some idle timeout, we drop the connection  */
				/* a sort of EAGAIN */
				status = OD_ECLIENT_READ;
				break;
			}

			/* YB */
			if (yb_paused_client_disconnected(client,
							  &yb_last_poll_ms)) {
				od_debug(&instance->logger, "wait sync", client, server,
					 "client disconnected while paused after Sync");
				status = OD_ECLIENT_READ;
				break;
			}

// Disabled the unnecessary logs
#ifndef YB_SUPPORT_FOUND
#if OD_DEVEL_LVL != OD_RELEASE_MODE
			if (server != NULL && server->is_allocated &&
			    server->is_transaction &&
			    od_server_synchronized(server)) {
				od_dbg_printf_on_dvl_lvl(
					1,
					"here we have idle in transaction: cid %s\n",
					client->id.id);
			}
#endif
#endif
			/* one minute */
			/* YB: Or the disconnect poll interval while paused */
			if (machine_cond_wait(client->cond,
					      yb_is_relay_paused(&client->relay) ?
						      YB_PAUSED_CLIENT_POLL_MS :
						      60000) == 0) {
				client->time_last_active = machine_time_us();
#ifndef YB_SUPPORT_FOUND
				od_dbg_printf_on_dvl_lvl(
					1,
					"change client last active time %lld\n",
					client->time_last_active);
#endif
				break;
			}
		}

		if (od_frontend_status_is_err(status))
			break;

		/* client operations */
		status = od_frontend_ctl(client);
		if (status != OD_OK)
			break;

		server = client->server;

		/* attach */
		status = od_relay_step(&client->relay);
		if (status == OD_ATTACH) {
			uint32_t catchup_timeout = route->rule->catchup_timeout;
#ifndef YB_GUC_SUPPORT_VIA_SHMEM
			/* YB: This is never expected to get a variable */
			kiwi_var_t *timeout_var = yb_kiwi_vars_get(
				&client->yb_vars_session,
				"odyssey_catchup_timeout");
#else
			kiwi_var_t *timeout_var =
				kiwi_vars_get(&client->vars,
					      KIWI_VAR_ODYSSEY_CATCHUP_TIMEOUT);
#endif

			if (timeout_var != NULL) {
				/* if there is catchup pgoption variable in startup packet */
				char *end;
				uint32_t user_catchup_timeout =
					strtol(timeout_var->value, &end, 10);
				if (end == timeout_var->value +
						   timeout_var->value_len) {
					// if where is no junk after number, thats ok
					catchup_timeout = user_catchup_timeout;
				} else {
					od_error(
						&instance->logger, "catchup",
						client, NULL,
						"junk after catchup timeout, ignore value");
				}
			}

			if (catchup_timeout) {
				status = od_frontend_poll_catchup(
					client, route, catchup_timeout);
			}

			if (od_frontend_status_is_err(status))
				break;

			assert(server == NULL);

		yb_retry_attach:
			/*
			 * YB: Separate the attach and deploy phases around the initialization of the relay to
			 * allow correct handling of the condition variables used to synchronize code flow around
			 * IO operations. This should be done only if in optimized GUC support mode; it is safe
			 * to initialize the relay after deploy phase without optimization of GUC support.
			 * 
			 * Here are the sequence of operations for each mode:
			 * Without optimization: attach -> deploy -> relay_init -> relay_start
			 * With optimization: attach -> relay_init -> deploy -> relay_start
			 */
			status = od_frontend_attach(client, "main", NULL);
			if (status != OD_OK)
				break;
			server = client->server;

			if (instance->config.yb_optimized_session_parameters) {
				status = yb_od_relay_start_init(
					&server->relay, client->cond, OD_ESERVER_READ,
					OD_ECLIENT_WRITE,
					od_frontend_remote_server_on_read,
					&route->stats, od_frontend_remote_server,
					client);
				if (status != OD_OK)
					break;
			}

			int rc;
			rc = od_deploy(client, "main");
			if (rc == -1)
				status = OD_ESERVER_WRITE;

			/*
			 * YB: This return condition is only possible for optimized support
			 * for GUC variables. It occurs due to conflict-related errors when
			 * dealing with concurrent transactions; odyssey assumes that the
			 * transaction is rolled back on the server and proceeds with
			 * operations, where the server process is still in a transaction.
			 * Close the current server process and retry by attaching to a
			 * different server whenever this occurs.
			 */
			if (rc == -2) {
				assert(instance->config.yb_optimized_session_parameters);
				od_error(
					&instance->logger, "main", client, server,
					"deploy error: conflict with another transaction");
				od_router_close(client->global->router, client);
				goto yb_retry_attach;
			}

			if (client->deploy_err)
				status = YB_OD_DEPLOY_ERR;

			/* set number of replies to discard */
			client->server->deploy_sync = rc;

			od_server_sync_request(server, server->deploy_sync);

			if (status != OD_OK)
				break;

			if (!instance->config.yb_optimized_session_parameters) {
				status = yb_od_relay_start_init(
					&server->relay, client->cond, OD_ESERVER_READ,
					OD_ECLIENT_WRITE,
					od_frontend_remote_server_on_read,
					&route->stats, od_frontend_remote_server,
					client);
				if (status != OD_OK)
					break;
			}

			/*
			 * YB: Start IO operations only after concluding deploy operations in optimized
			 * GUC support mode. In unoptimized mode, we mimic upstream odyssey behavior of
			 * calling od_frontend_attach_and_deploy(), followed by od_relay_start().
			 */
			yb_od_relay_start_io(&server->relay, reserve_session_server_connection);
			od_relay_attach(&client->relay, &server->io);
			od_relay_attach(&server->relay, &client->io);

			/* retry read operation after attach */
			continue;
		} else if (status == OD_WAIT_SYNC) {
			/*
			 * YB: Park the client read by removing its FD from epoll
			 * so co-routine doesn't get woken up for any bytes the client
			 * pipelines after the Sync.
			 */
			int rc = od_io_read_stop(client->relay.src);
			if (rc != 0) {
				od_error(&instance->logger, "wait sync", client, server,
					"failed to stop client read: %s",
					od_io_error(client->relay.src));
				return OD_ECLIENT_READ;
			}
			status = OD_OK;
		} else if (status != OD_OK) {
			break;
		}

		if (server == NULL)
			continue;

		status = od_frontend_remote_process_server(server, client);
		if (status != OD_OK) {
			break;
		}
	}

	if (client->server) {
		od_server_t *curr_server = client->server;

		od_frontend_status_t flush_status;
		flush_status = od_relay_flush(&curr_server->relay);
		od_relay_stop(&curr_server->relay);
		if (flush_status != OD_OK) {
			return flush_status;
		}

		flush_status = od_relay_flush(&client->relay);
		if (flush_status != OD_OK) {
			return flush_status;
		}
	}

	od_relay_stop(&client->relay);
	return status;
}

static void od_frontend_cleanup(od_client_t *client, char *context,
				od_frontend_status_t status,
				od_error_logger_t *l)
{
	od_instance_t *instance = client->global->instance;
	od_router_t *router = client->global->router;
	od_route_t *route = client->route;
	char peer[128];
	int rc;

	od_server_t *server = client->server;

	if (od_frontend_status_is_err(status)) {
		od_error_logger_store_err(l, status);

		if (route->extra_logging_enabled &&
		    !od_route_is_dynamic(route)) {
			od_error_logger_store_err(route->err_logger, status);
		}
	}

	switch (status) {
	case OD_STOP:
	/* fallthrough */
	case OD_OK:
		/* graceful disconnect or kill */
		if (instance->config.log_session) {
			yb_od_session(&instance->logger, context, client, server,
			       "client disconnected (route %s.%s)",
			       route->rule->db_name, route->rule->user_name);
		}
		if (!client->server)
			break;

		rc = od_reset(server);
		if (rc != 1) {
			/* close backend connection */
			od_router_close(router, client);
			break;
		}
		/* push server to router server pool */
		od_router_detach(router, client);
		break;

	case OD_EOOM:
		od_error(&instance->logger, context, client, server, "%s",
			 "memory allocation error");
		if (client->server)
			od_router_close(router, client);
		break;

	case OD_EATTACH:
		assert(server == NULL);
		assert(client->route != NULL);
		if (!yb_frontend_fatal_dropped(client))
			od_frontend_fatal(client, KIWI_CONNECTION_FAILURE,
					  "failed to get remote server connection");
		break;

	case OD_EATTACH_TOO_MANY_CONNECTIONS:
		assert(server == NULL);
		assert(client->route != NULL);
		if (instance->config.yb_enable_multi_route_pool) {
			od_frontend_fatal(
				client, KIWI_TOO_MANY_CONNECTIONS,
				"too many active clients across all pools, so no space for "
				"pool %s.%s reached max connections limit %d",
				client->startup.database.value,
				client->startup.user.value,
				instance->config.yb_ysql_max_connections);
		} else {
			od_frontend_fatal(
				client, KIWI_TOO_MANY_CONNECTIONS,
				"too many active clients for user (pool_size for "
				"user %s.%s reached %d)",
				client->startup.database.value,
				client->startup.user.value,
				client->rule != NULL ? client->rule->pool->size : -1);
		}
		break;

	case OD_ECLIENT_READ:
		/*fallthrough*/
	case OD_ECLIENT_WRITE:
		/* close client connection and reuse server
			 * link in case of client errors */

		od_getpeername(client->io.io, peer, sizeof(peer), 1, 1);
		od_log(&instance->logger, context, client, server,
		       "client disconnected (read/write error, addr %s): %s, status %s",
		       peer, od_io_error(&client->io),
		       od_frontend_status_to_str(status));
		if (!client->server)
			break;
		/*
		 * Since client has been disconnected, if IOV buffer has pending data, that means
		 * write socket buffer got full at some point. So we want to avoid writing any new packet
		 * on the server socket whether from od_reset or terminate packet to avoid TCP deadlock.
		 * TODO(mkumar): GH#29417: Make conn mgr consume results from server socket even when
		 * server is synchronized. Currently od_reset consumes the results but until only server is
		 * not synchronized.
		 */
		if (server->relay.iov != NULL && machine_iov_pending(server->relay.iov)) {
			od_debug(&instance->logger, context, client, server,
					 "Client disconnected and server's IOV buffer has pending data on it. "
					 "Directly closing the server socket without sending terminate packet.");
			/*
			 * TODO(mkumar): GH#29459: Sending 'terminate' packet causes deadlock. Sending 'Sync'
			 * in order to reuse the connection can also cause deadlock. Need to investigate more.
			 * Therefore directly closing the socket and marking the server offline will cleanup
			 * the server in od_router_detach and thus killing the backend connection as well.
			 */
			od_io_close(&server->io);
			server->offline = true;
		}
		else {
			rc = od_reset(server);
			if (rc != 1) {
				/* close backend connection */
				od_log(&instance->logger, context, client, server,
					   "reset unsuccessful, closing server connection");
				od_router_close(router, client);
				break;
			}
		}
		/* push server to router server pool */
		od_router_detach(router, client);
		break;

	case OD_ESERVER_CONNECT:
		/* server attached to client and connection failed */
		if (server->error_connect && route->rule->client_fwd_error) {
			/* forward server error to client */
			od_frontend_error_fwd(client);
		} else {
			od_frontend_fatal(
				client, KIWI_CONNECTION_FAILURE,
				"failed to connect to remote server %s%.*s",
				server->id.id_prefix,
				(int)sizeof(server->id.id), server->id.id);
		}
		/* close backend connection */
		od_router_close(router, client);
		break;
	case OD_ECATCHUP_TIMEOUT:
		/* close client connection and close server
			 * connection in case of server errors */
		od_log(&instance->logger, context, client, server,
		       "replication lag is too big, failed to wait replica for catchup: status %s",
		       od_frontend_status_to_str(status));
		od_frontend_error(
			client, KIWI_CONNECTION_FAILURE,
			"remote server read/write error: failed to wait replica for catchup");
		break;
	case OD_ESERVER_READ:
	case OD_ESERVER_WRITE:
		/* close client connection and close server
			 * connection in case of server errors */
		od_log(&instance->logger, context, client, server,
		       "server disconnected (read/write error): %s, status %s",
		       od_io_error(&server->io),
		       od_frontend_status_to_str(status));
		if (!yb_frontend_fatal_dropped(client))
			od_frontend_error(client, KIWI_CONNECTION_FAILURE,
					  "remote server read/write error %s%.*s: %s",
					  server->id.id_prefix,
					  (int)sizeof(server->id.id), server->id.id,
					  od_io_error(&server->io));
		/* close backend connection */
		od_router_close(router, client);
		break;
	case OD_UNDEF:
	case OD_SKIP:
	case OD_ATTACH:
	/* fallthrough */
	case OD_DETACH:
	case OD_ESYNC_BROKEN:
		od_error(&instance->logger, context, client, server,
			 "unexpected error status %s (%d)",
			 od_frontend_status_to_str(status), (uint32)status);
		od_router_close(router, client);
		break;
	case YB_OD_DEPLOY_ERR:
		/* close both client and server connection */
		/* backend connection is not in a usable state */ 
		od_error(&instance->logger, context, client, server,
				"deploy error: %s, status %s", client->deploy_err->message,
				od_frontend_status_to_str(status));
		od_frontend_fatal(client, client->deploy_err->code, "%s",
				  client->deploy_err->message);
		/* close backend connection */
		od_router_close(router, client);
		break;
	default:
		od_error(
			&instance->logger, context, client, server,
			"unexpected error status %s (%d), possible corruption, abort()",
			od_frontend_status_to_str(status), (uint32)status);
		abort();
	}
}

static void od_application_name_add_host(od_client_t *client)
{
	/* YB: This is expected to never get executed */
	if (client == NULL || client->io.io == NULL)
		return;
	od_instance_t *instance = client->global->instance;

	char app_name_with_host[KIWI_MAX_VAR_SIZE];
	char peer_name[KIWI_MAX_VAR_SIZE];
	int app_name_len = 7;
	char *app_name = "unknown";
#ifndef YB_GUC_SUPPORT_VIA_SHMEM
	kiwi_var_t *app_name_var = yb_kiwi_vars_get(
		&client->yb_vars_session, "application_name");
#else
	kiwi_var_t *app_name_var =
		kiwi_vars_get(&client->vars, KIWI_VAR_APPLICATION_NAME);
#endif
	if (app_name_var != NULL) {
		app_name_len = app_name_var->value_len;
		app_name = app_name_var->value;
	}
	od_getpeername(client->io.io, peer_name, sizeof(peer_name), 1,
		       0); // return code ignored

	int length =
		od_snprintf(app_name_with_host, KIWI_MAX_VAR_SIZE, "%.*s - %s",
			    app_name_len, app_name, peer_name);
	if (length >= KIWI_MAX_VAR_SIZE) {
		length = KIWI_MAX_VAR_SIZE - 1;
	}
#ifndef YB_GUC_SUPPORT_VIA_SHMEM
	kiwi_vars_update(&client->yb_vars_session, "application_name", 17,
			 app_name_with_host, length + 1); // return code ignored
#else
	kiwi_vars_set(&client->vars, KIWI_VAR_APPLICATION_NAME,
		      app_name_with_host,
		      length + 1); // return code ignored
#endif
}

#ifdef YB_GUC_SUPPORT_VIA_SHMEM
/*
 * Clean the shared memory segment which is storing the client's context.
 * A control connection will be used here.
 */
int yb_clean_shmem(od_client_t *client, od_server_t *server)
{
	od_instance_t *instance = client->global->instance;
	od_route_t *route = client->route;
	machine_msg_t *msg;
	int rc = 0;

	msg = kiwi_fe_write_set_client_id(NULL, -client->client_id);

	/* Send `SET SESSION PARAMETER` packet. */
	rc = od_write(&server->io, &msg);
	if (rc == -1) {
		od_debug(&instance->logger, "clean shared memory", client, server,
			 "Unable to send `SET SESSION PARAMETER` packet");
		return -1;
	} else {
		od_debug(&instance->logger, "clean shared memory", client, server,
			 "Sent `SET SESSION PARAMETER` packet for %d", client->client_id);
	}

	client->client_id = 0;

	/* Wait for the KIWI_BE_READY_FOR_QUERY packet. */
	for (;;) {
		msg = od_read(&server->io, UINT32_MAX);
		if (msg == NULL) {
			if (!machine_timedout()) {
				od_error(&instance->logger, "clean shared memory",
					 server->client, server,
					 "read error from server: %s",
					 od_io_error(&server->io));
				return -1;
			}
		}

		kiwi_be_type_t type;
		type = *(char *)machine_msg_data(msg);
		od_debug(&instance->logger, "clean shared memory", server->client,
			 server, "Got a packet of type: %s",
			 kiwi_be_type_to_string(type));

		machine_msg_free(msg);

		if (type == KIWI_BE_READY_FOR_QUERY) {
			return 0;
		} else if (type == KIWI_BE_ERROR_RESPONSE) {
			return -1;
		}
	}
}
#endif

void od_frontend(void *arg)
{
	od_client_t *client = arg;
	od_instance_t *instance = client->global->instance;
	od_router_t *router = client->global->router;
	od_extention_t *extentions = client->global->extentions;
	od_module_t *modules = extentions->modules;

	/* log client connection */
	if (instance->config.log_session) {
		od_getpeername(client->io.io, client->peer,
			       OD_CLIENT_MAX_PEERLEN, 1, 1);
		yb_od_session(&instance->logger, "startup", client, NULL,
		       "new client connection %s", client->peer);
	}

	/* attach client io to worker machine event loop */
	int rc;
	rc = od_io_attach(&client->io);
	if (rc == -1) {
		od_error(&instance->logger, "startup", client, NULL,
			 "failed to transfer client io");
		od_client_free_extended(client);
		od_atomic_u32_dec(&router->clients_routing);
		return;
	}

	rc = machine_io_attach(client->notify_io);
	if (rc == -1) {
		od_error(&instance->logger, "startup", client, NULL,
			 "failed to transfer client notify io");
		od_client_free_extended(client);
		od_atomic_u32_dec(&router->clients_routing);
		return;
	}

	/* ensure global client_max limit */
	uint32_t clients = od_atomic_u32_inc(&router->clients);
	if (instance->config.client_max_set &&
	    clients >= (uint32_t)instance->config.client_max) {
		od_frontend_error(
			client, KIWI_TOO_MANY_CONNECTIONS,
			"too many tcp connections (global client_max %d)",
			instance->config.client_max);
		od_frontend_close(client);
		od_atomic_u32_dec(&router->clients_routing);
		return;
	}

	/* handle startup */
	rc = od_frontend_startup(client);
	if (rc == -1) {
		od_frontend_close(client);
		od_atomic_u32_dec(&router->clients_routing);
		return;
	}

	/* handle cancel request */
	if (client->startup.is_cancel) {
		od_log(&instance->logger, "startup", client, NULL,
		       "cancel request");
		od_router_cancel_t cancel;
		od_router_cancel_init(&cancel);
		rc = od_router_cancel(router, &client->startup.key, &cancel);
		if (rc == 0) {
			od_cancel(client->global, cancel.storage, &cancel.key,
				  &cancel.id);
			od_router_cancel_free(&cancel);
		}
		od_frontend_close(client);
		od_atomic_u32_dec(&router->clients_routing);
		return;
	}

	/*
	 * YB: Parse repl options once, into the client, as upstream Odyssey does
	 * in od_frontend_startup. The router builds the route id from these
	 * fields, and the control connections copy them.
	 */
	if (client->startup.replication.value_len != 0) {
		if (strcmp(client->startup.replication.value, "database") ==
		    0) {
			client->logical_rep = true;
		} else if (!parse_bool(client->startup.replication.value,
				       &client->physical_rep)) {
			char peer[128];
			od_getpeername(client->io.io, peer, sizeof(peer), 1, 1);
			od_error(
				&instance->logger, "startup", client, NULL,
				"invalid value for parameter \"replication\" for client '%s'",
				peer);
			od_frontend_error(
				client, KIWI_CONNECTION_FAILURE,
				"invalid value for parameter \"replication\"");
			od_frontend_close(client);
			od_atomic_u32_dec(&router->clients_routing);
			return;
		}
	}

	/*
	 * YB: YugabyteDB does not support physical replication, so reject a
	 * replication=true client here, before authentication. Routing does not
	 * tell physical replication pools apart from regular ones (see
	 * od_route_id_compare), and authentication already routes a control
	 * connection with the client's replication parameter. Letting the client
	 * in would make the regular pool of its user and database start physical
	 * walsender backends, which fail every regular client of that pool.
	 */
	if (client->physical_rep) {
		od_error(&instance->logger, "startup", client, NULL,
			 "rejecting physical replication connection");
		od_frontend_error(client, KIWI_FEATURE_NOT_SUPPORTED,
				  "physical replication is not supported");
		od_frontend_close(client);
		od_atomic_u32_dec(&router->clients_routing);
		return;
	}

	/* Use client id as backend key for the client.
	 *
	 * This key will be used to identify a server by
	 * user cancel requests. The key must be regenerated
	 * for each new client-server assignment, to avoid
	 * possibility of cancelling requests by a previous
	 * server owners.
	 */
	client->key.key_pid = client->id.id_a;
	client->key.key = client->id.id_b;

	/* pre-auth callback */
	od_list_t *i;
	od_list_foreach(&modules->link, i)
	{
		od_module_t *module;
		module = od_container_of(i, od_module_t, link);
		if (module->auth_attempt_cb(client) ==
		    OD_MODULE_CB_FAIL_RETCODE) {
			goto cleanup;
		}
	}

#ifdef YB_SUPPORT_FOUND
	/* HBA check */
	rc = od_hba_process(client);
#endif

	char client_ip[64];
	od_getpeername(client->io.io, client_ip, sizeof(client_ip), 1, 0);

	/*
	 * YB: Logical client's ip addr and port are set as GUC's in startup packet, so
	 * that on every attach they remain updated on the backend. The GUC's are used
	 * to update pg_stat_activity view.
	 * Client hostname GUC is updated by doing DNS lookup on the client ip addr in postgres
	 * during authentication and parameter status is returned to cache it client struct as
	 * done for any other startup guc.
	 * They are reserved parameters, so they are written before the
	 * YB_YCM_INTERNAL_END marker and not mixed with the client's own settings.
	 */
	if (client_ip[0] != '\0' && client_ip[0] != '<') {
		snprintf(client->yb_ycm_client_addr,
			 sizeof(client->yb_ycm_client_addr), "%s", client_ip);
		od_getpeername(client->io.io, client->yb_ycm_client_port,
			       sizeof(client->yb_ycm_client_port), 0, 1);
		od_debug(&instance->logger, "startup", client, NULL,
				 "client " YB_YCM_CLIENT_ADDR " = %s, " YB_YCM_CLIENT_PORT " = %s",
				 client->yb_ycm_client_addr, client->yb_ycm_client_port);
	}

	/*
	 * YB: The address and port the logical client connected to, for
	 * inet_server_addr() and inet_server_port(), sent the same way as the
	 * client's. The port always equals the ysql_conn_mgr_port flag, and so
	 * does the address when pgsql_proxy_bind_address names a single one, so
	 * Postgres could read both from the tserver. But a wildcard or
	 * multi-address bind accepts on several addresses, and only this socket
	 * knows which one the client used. Take both from it, the source of
	 * truth, rather than keep a second path for the port.
	 */
	char server_ip[64];
	od_getsockname(client->io.io, server_ip, sizeof(server_ip), 1, 0);
	if (server_ip[0] != '\0' && server_ip[0] != '<') {
		snprintf(client->yb_ycm_server_addr,
			 sizeof(client->yb_ycm_server_addr), "%s", server_ip);
		od_getsockname(client->io.io, client->yb_ycm_server_port,
			       sizeof(client->yb_ycm_server_port), 0, 1);
		od_debug(&instance->logger, "startup", client, NULL,
				 "client " YB_YCM_SERVER_ADDR " = %s, " YB_YCM_SERVER_PORT " = %s",
				 client->yb_ycm_server_addr, client->yb_ycm_server_port);
	}

	/* client authentication */
	if (rc == OK_RESPONSE)
		rc = od_auth_frontend(client);

	if (rc == OK_RESPONSE) {
		od_log(&instance->logger, "auth", client, NULL,
		       "ip '%s' user '%s.%s': host based authentication allowed",
		       client_ip, client->startup.database.value,
		       client->startup.user.value);
	} else {
		od_error(
			&instance->logger, "auth", client, NULL,
			"ip '%s' user '%s.%s': host based authentication rejected",
			client_ip, client->startup.database.value,
			client->startup.user.value);

		/* rc == -1
		 * here we ignore module retcode because auth already failed
		 * we just inform side modules that usr was trying to log in
		 */
		od_list_foreach(&modules->link, i)
		{
			od_module_t *module;
			module = od_container_of(i, od_module_t, link);
			module->auth_complete_cb(client, rc);
		}
		od_atomic_u32_dec(&router->clients_routing);
		goto cleanup;
	}

	/* auth result callback */
	od_list_foreach(&modules->link, i)
	{
		od_module_t *module;
		module = od_container_of(i, od_module_t, link);
		rc = module->auth_complete_cb(client, rc);
		if (rc != OD_MODULE_CB_OK_RETCODE) {
			// user blocked from module callback
			goto cleanup;
		}
	}

	/* route client */
	od_router_status_t router_status;
	router_status = od_router_route(router, client);

	/* routing is over */
	od_atomic_u32_dec(&router->clients_routing);

	if (od_likely(router_status == OD_ROUTER_OK)) {
		od_route_t *route = client->route;
		if (route->rule->application_name_add_host) {
			od_application_name_add_host(client);
		}

		/*
		 * YB: We never specify any variable in route->rule->vars,
		 * so this code is not needed and is hence commented out
		//override clients pg options if configured
		rc = kiwi_vars_override(&client->yb_vars_session,
					&route->rule->vars);
		if (rc == -1) {
			goto cleanup;
		}
		 */

		if (instance->config.log_session) {
			yb_od_session(&instance->logger, "startup", client, NULL,
			       "route '%s.%s' to '%s.%s'",
			       client->startup.database.value,
			       client->startup.user.value, route->rule->db_name,
			       route->rule->user_name);
		}
	} else {
		char peer[128];
		od_getpeername(client->io.io, peer, sizeof(peer), 1, 1);

		if (od_router_status_is_err(router_status)) {
			od_error_logger_store_err(router->router_err_logger,
						  router_status);
		}

		switch (router_status) {
		case OD_ROUTER_ERROR:
			od_error(&instance->logger, "startup", client, NULL,
				 "routing failed for '%s' client, closing",
				 peer);
			od_frontend_error(client, KIWI_SYSTEM_ERROR,
					  "client routing failed");
			break;
		case OD_ROUTER_INSUFFICIENT_ACCESS:
			// disabling blind ldapsearch via odyssey error messages
			// to collect user account attributes
			od_error(
				&instance->logger, "startup", client, NULL,
				"route for '%s.%s' is not found by ldapsearch for '%s' client, closing",
				client->startup.database.value,
				client->startup.user.value, peer);
			od_frontend_error(client, KIWI_SYNTAX_ERROR,
					  "incorrect password");
			break;
		case OD_ROUTER_ERROR_NOT_FOUND:
			od_error(
				&instance->logger, "startup", client, NULL,
				"route for '%s.%s' is not found for '%s' client, closing",
				client->startup.database.value,
				client->startup.user.value, peer);
			od_frontend_error(client, KIWI_UNDEFINED_DATABASE,
					  "route for '%s.%s' is not found",
					  client->startup.database.value,
					  client->startup.user.value);
			break;
		case OD_ROUTER_ERROR_LIMIT:
			od_error(
				&instance->logger, "startup", client, NULL,
				"global connection limit reached for '%s' client, closing",
				peer);

			od_frontend_error(
				client, KIWI_TOO_MANY_CONNECTIONS,
				"too many client tcp connections (global client_max)");
			break;
		case OD_ROUTER_ERROR_LIMIT_ROUTE:
			od_error(
				&instance->logger, "startup", client, NULL,
				"route connection limit reached for client '%s', closing",
				peer);
			od_frontend_error(
				client, KIWI_TOO_MANY_CONNECTIONS,
				"too many client tcp connections (client_max for user %s.%s "
				"%d)",
				client->startup.database.value,
				client->startup.user.value,
				client->rule != NULL ?
					client->rule->client_max :
					-1);
			break;
		case OD_ROUTER_ERROR_REPLICATION:
			od_error(
				&instance->logger, "startup", client, NULL,
				"invalid value for parameter \"replication\" for client '%s'",
				peer);

			od_frontend_error(
				client, KIWI_CONNECTION_FAILURE,
				"invalid value for parameter \"replication\"");
			break;
		default:
			assert(0);
			break;
		}

		od_frontend_close(client);
		return;
	}

	/* setup client and run main loop */
	od_route_t *route = client->route;

	od_frontend_status_t status;
	status = OD_UNDEF;
	switch (route->rule->storage->storage_type) {
	case OD_RULE_STORAGE_LOCAL: {
		status = od_frontend_local_setup(client);
		if (status != OD_OK)
			break;

		status = od_frontend_local(client);
		break;
	}
	case OD_RULE_STORAGE_REMOTE: {
		status = od_frontend_setup(client);
		if (status != OD_OK)
			break;

		status = od_frontend_remote(client);
		break;
	}
	}
	od_error_logger_t *l;
	l = router->route_pool.err_logger;

	od_frontend_cleanup(client, "main", status, l);

	od_list_foreach(&modules->link, i)
	{
		od_module_t *module;
		module = od_container_of(i, od_module_t, link);
		module->disconnect_cb(client, status);
	}

	/* cleanup */

cleanup:
#ifdef YB_GUC_SUPPORT_VIA_SHMEM
	/* clean shared memory associated with the client */
	if (client->client_id != 0)
		yb_execute_on_control_connection(client, yb_clean_shmem);
#endif

	/* detach client from its route */
	if (client->route != NULL)
		od_router_unroute(router, client);

	/* close frontend connection */
	od_frontend_close(client);
}

int yb_execute_on_control_connection(od_client_t *client,
				     int (*function)(od_client_t *,
						     od_server_t *))
{
	od_global_t *global = client->global;
	kiwi_var_t *user = &client->startup.user;
	od_instance_t *instance = global->instance;
	od_router_t *router = global->router;

	/* internal client */
	od_client_t *control_conn_client;
	control_conn_client =
		od_client_allocate_internal(global, "control connection");
	if (control_conn_client == NULL) {
		od_debug(
			&instance->logger, "control connection",
			control_conn_client, NULL,
			"failed to allocate internal client for the control connection");
		goto failed_to_acquire_control_connection;
	}

	if (client->startup.replication.value_len != 0) {
		yb_kiwi_var_set(&control_conn_client->startup.replication,
			client->startup.replication.value,
			client->startup.replication.value_len);
	}
	control_conn_client->physical_rep = client->physical_rep;
	control_conn_client->logical_rep = client->logical_rep;

	/* set control connection route user and database */
#ifndef YB_GUC_SUPPORT_VIA_SHMEM
	yb_kiwi_var_set(&control_conn_client->startup.user,
		     "control_connection_user", 24);
	yb_kiwi_var_set(&control_conn_client->startup.database,
		     "control_connection_db", 22);
#else
	kiwi_var_set(&control_conn_client->startup.user, KIWI_VAR_UNDEF,
		     "control_connection_user", 24);
	kiwi_var_set(&control_conn_client->startup.database, KIWI_VAR_UNDEF,
		     "control_connection_db", 22);
#endif

	/* route */
	od_router_status_t status;
	status = od_router_route(router, control_conn_client);
	if (status != OD_ROUTER_OK) {
		od_debug(
			&instance->logger, "control connection query",
			control_conn_client, NULL,
			"failed to route internal client for control connection: %s",
			od_router_status_to_str(status));

		od_client_free_extended(control_conn_client);
		goto failed_to_acquire_control_connection;
	}

	/*
	 * attach
	 *
	 * YB: A pooled control connection whose backend has died (for example
	 * after a PostgreSQL restart) is closed here, and the attach is
	 * retried, instead of failing the client's login on it.
	 */
	for (;;) {
		status = od_router_attach(router, control_conn_client, false,
					  client);
		if (status != OD_ROUTER_OK) {
			od_debug(
				&instance->logger, "control connection",
				control_conn_client, NULL,
				"failed to attach internal client for control connection to route: %s",
				od_router_status_to_str(status));
			od_router_unroute(router, control_conn_client);
			od_client_free_extended(control_conn_client);
			goto failed_to_acquire_control_connection;
		}
		if (!yb_od_frontend_close_disconnected_server(
			    control_conn_client, "control connection"))
			break;
	}

	od_server_t *server;
	server = control_conn_client->server;

	od_debug(&instance->logger, "control connection", control_conn_client,
		 server, "attached to server %s%.*s", server->id.id_prefix,
		 (int)sizeof(server->id.id), server->id.id);

	int rc = -1;

	/*
	 * YB: check for open socket here. Exit if closed.
	 * This check is an auth-specific check to allow early exit
	 * in case a client times out during authentication, where we
	 * skip requisitioning a physical backend to save time
	 * (and avoid a "cascading timeout" situation).
	 */
	if (yb_machine_io_is_socket_closed(client->io.io)) {
		od_debug(
			&instance->logger, "control connection", client, NULL,
			"socket is closed. Queued client timed out. Aborting auth");
		rc = NOT_OK_RESPONSE;
		goto cleanup;
	}

	/* connect to server, if necessary */
	if (server->io.io == NULL) {
		rc = od_backend_connect(server, "control connection", NULL,
					control_conn_client);
		if (rc == NOT_OK_RESPONSE) {
			/* [#28252] TODO: Merge the code below into the cleanup label */
			od_debug(&instance->logger, "control connection",
				 control_conn_client, server,
				 "failed to acquire backend connection: %s",
				 od_io_error(&server->io));
			od_router_close(router, control_conn_client);
			od_router_unroute(router, control_conn_client);
			od_client_free_extended(control_conn_client);
			goto failed_to_acquire_control_connection;
		}
	}

	rc = function(client, server);

	/*
	 * close the backend connection as we don't want to reuse machines in this
	 * pool if auth-backend is enabled.
	 */

cleanup:
	if (instance->config.yb_use_auth_backend)
		server->offline = true;
	od_router_detach(router, control_conn_client);
	od_router_unroute(router, control_conn_client);
	od_client_free_extended(control_conn_client);

	if (rc == -1)
		return NOT_OK_RESPONSE;

	return OK_RESPONSE;

failed_to_acquire_control_connection:
	od_frontend_fatal(client, KIWI_CONNECTION_FAILURE,
			  "failed to connect to remote server");
	return NOT_OK_RESPONSE;
}

static inline int yb_od_frontend_error_fwd(od_client_t *client)
{
	od_server_t *server = client->server;
	assert(server != NULL);
	assert(server->error_connect != NULL);
	kiwi_fe_error_t error;
	int rc;
	rc = kiwi_fe_read_error(machine_msg_data(server->error_connect),
				machine_msg_size(server->error_connect),
				&error);
	if (rc == -1)
		return -1;
	int detail_len = error.detail ? strlen(error.detail) : 0;
	int hint_len = error.hint ? strlen(error.hint) : 0;

	machine_msg_t *msg;
	msg = kiwi_be_write_error_as(NULL, error.severity, error.code,
				     error.detail, detail_len, error.hint,
				     hint_len, error.message, strlen(error.message));
	if (msg == NULL)
		return -1;
	return od_write(&client->io, &msg);
}

int yb_auth_via_auth_backend(od_client_t *client)
{
	od_global_t *global = client->global;
	kiwi_var_t *user = &client->startup.user;
	od_instance_t *instance = global->instance;
	od_router_t *router = global->router;

	assert(instance->config.yb_use_auth_backend);

	od_debug(
		&instance->logger, "auth backend",
		client, NULL,
		"yb_auth_via_auth_backend started");

	/* internal client */
	od_client_t *control_conn_client;
	control_conn_client =
		od_client_allocate_internal(global, "auth backend");
	if (control_conn_client == NULL) {
		od_debug(
			&instance->logger, "auth backend",
			client, NULL,
			"failed to allocate internal client for the auth backend");
		goto failed_to_acquire_auth_backend;
	}

	if (client->startup.replication.value_len != 0) {
		yb_kiwi_var_set(&control_conn_client->startup.replication,
			client->startup.replication.value,
			client->startup.replication.value_len);
	}
	control_conn_client->physical_rep = client->physical_rep;
	control_conn_client->logical_rep = client->logical_rep;

	/*
	 * Set control connection route user and database. The auth-backend is
	 * created from the control pool, so these values are set so that the pool
	 * gets matched in the below call to od_router_route.
	 */
#ifndef YB_GUC_SUPPORT_VIA_SHMEM
	yb_kiwi_var_set(&control_conn_client->startup.user,
		     "control_connection_user", 24);
	yb_kiwi_var_set(&control_conn_client->startup.database,
		     "control_connection_db", 22);
#else
	kiwi_var_set(&control_conn_client->startup.user, KIWI_VAR_UNDEF,
		     "control_connection_user", 24);
	kiwi_var_set(&control_conn_client->startup.database, KIWI_VAR_UNDEF,
		     "control_connection_db", 22);
#endif

	/* route */
	od_router_status_t status;
	status = od_router_route(router, control_conn_client);
	if (status != OD_ROUTER_OK) {
		od_debug(
			&instance->logger, "auth backend query",
			control_conn_client, NULL,
			"failed to route internal client for auth backend: %s",
			od_router_status_to_str(status));

		od_client_free_extended(control_conn_client);
		goto failed_to_acquire_auth_backend;
	}

	/* attach */
	status = od_router_attach(router, control_conn_client, false, client);
	if (status != OD_ROUTER_OK) {
		od_debug(
			&instance->logger, "auth backend",
			control_conn_client, NULL,
			"failed to attach internal client for auth backend to route: %s",
			od_router_status_to_str(status));
		od_router_unroute(router, control_conn_client);
		od_client_free_extended(control_conn_client);
		goto failed_to_acquire_auth_backend;
	}

	od_server_t *server;
	server = control_conn_client->server;
	server->yb_auth_backend = true;

	od_debug(&instance->logger, "auth backend", control_conn_client,
		 server, "attached to auth backend %s%.*s", server->id.id_prefix,
		 (int)sizeof(server->id.id), server->id.id);
	
	int rc;

	/*
	 * YB: check for open socket here. Exit if closed.
	 * This check is an auth-specific check to allow early exit
	 * in case a client times out during authentication, where we
	 * skip requisitioning a physical backend to save time
	 * (and avoid a "cascading timeout" situation).
	 */
	if (yb_machine_io_is_socket_closed(client->io.io)) {
		od_debug(&instance->logger, "auth backend",
			client, NULL,
			"socket is closed. Queued client timed out. Aborting auth");
		rc = NOT_OK_RESPONSE;
		goto cleanup;
	}

	/*
	 * Set the client user and database for authentication. Once, the control
	 * pool is selected for the backend, we can now set these values to the
	 * actual user and database values since we have to send them to the
	 * auth-backend.
	 */
#ifndef YB_GUC_SUPPORT_VIA_SHMEM
	yb_kiwi_var_set(&control_conn_client->startup.user,
		     client->startup.user.value, client->startup.user.value_len);
	yb_kiwi_var_set(&control_conn_client->startup.database,
		     client->startup.database.value, client->startup.database.value_len);
#else
	kiwi_var_set(&control_conn_client->startup.user, KIWI_VAR_UNDEF,
		     client->startup.user.value, client->startup.user.value_len);
	kiwi_var_set(&control_conn_client->startup.database, KIWI_VAR_UNDEF,
		     client->startup.database.value, client->startup.database.value_len);
#endif

	/* connect to server */
	assert(server->io.io == NULL);
	control_conn_client->yb_external_client = client;
	control_conn_client->yb_is_authenticating = true;
	od_getpeername(client->io.io, control_conn_client->yb_client_address,
		       sizeof(control_conn_client->yb_client_address), 1, 0);
	rc = od_backend_connect(server, "auth backend", NULL,
							control_conn_client);
	/*Store the client's logical_client_version as auth backend's logical_client_version*/
	od_debug(&instance->logger, "auth backend", client, server,
		 "setting client's logical client version to %" PRId64,
		 server->yb_logical_client_version);
	client->yb_logical_client_version = server->yb_logical_client_version;

	control_conn_client->yb_is_authenticating = false;
	if (rc == NOT_OK_RESPONSE) {
		od_debug(&instance->logger, "auth backend",
				 control_conn_client, server,
				 "failed to acquire auth-backend connection: %s",
				 od_io_error(&server->io));
		goto cleanup;
	}

	/* Set the value of the user_oid and db_oid received from the auth backend. */
	client->yb_db_oid = control_conn_client->yb_db_oid;
	client->yb_user_oid = control_conn_client->yb_user_oid;

cleanup:
	/* Send any saved errors to the client. */
	if (server->error_connect)
	{
		client->server = server;
		if (yb_od_frontend_error_fwd(client) == 0)
			client->yb_startup_rejected = true;
		client->server = NULL;
	}

	/*
	 * close the backend connection as we don't want to reuse machines in this
	 * pool.
	 */
	server->offline = true;
	od_router_detach(router, control_conn_client);
	od_router_unroute(router, control_conn_client);
	od_client_free_extended(control_conn_client);

	if (rc == NOT_OK_RESPONSE) {
		/* Skip the generic error if the client already got the actual one. */
		if (!client->yb_startup_rejected)
			od_frontend_fatal(client, KIWI_CONNECTION_FAILURE,
					  "failed to connect to remote server");
		return NOT_OK_RESPONSE;
	}

	return OK_RESPONSE;

failed_to_acquire_auth_backend:
	od_frontend_fatal(client, KIWI_CONNECTION_FAILURE,
			  "failed to connect to remote server");
	return NOT_OK_RESPONSE;
}
