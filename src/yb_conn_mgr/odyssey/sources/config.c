

/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

#include <kiwi.h>
#include <machinarium.h>
#include <odyssey.h>

void od_config_init(od_config_t *config)
{
	config->daemonize = 0;
	config->priority = 0;
	config->log_debug = 0;
	config->log_to_stdout = 1;
	config->log_config = 0;
	config->log_session = 1;
	config->log_query = 0;
	config->log_dir = NULL;
	config->log_max_size = 0;
	config->log_rotate_interval = 0;
	config->log_stats = 1;
	config->log_general_stats_prom = 0;
	config->log_route_stats_prom = 0;
	config->stats_interval = 3;
	config->log_format = NULL;
	config->pid_file = NULL;
	config->unix_socket_dir = NULL;
	config->locks_dir = NULL;
	config->enable_online_restart_feature = 0;
	config->bindwith_reuseport = 0;
	config->graceful_die_on_errors = 0;
	config->unix_socket_mode = NULL;

	config->log_syslog = 0;
	config->log_syslog_ident = NULL;
	config->log_syslog_facility = NULL;

	config->readahead = 8192;
	config->nodelay = 1;

	config->keepalive = 15;
	config->keepalive_keep_interval = 5;
	config->keepalive_probes = 3;
	config->keepalive_usr_timeout = 0; // use sys default

	config->workers = 1;
	config->resolvers = 1;
	config->client_max_set = 0;
	config->client_max = 0;
	config->client_max_routing = 0;
	config->server_login_retry = 1;
	config->cache_coroutine = 0;
	config->cache_msg_gc_size = 0;
	config->coroutine_stack_size = 4;
	config->hba_file = NULL;

	/* YB */
	config->yb_use_auth_backend = true;
	config->yb_cert_auth = true;
	config->yb_enable_multi_route_pool = true;
	// Same default as the value of ysql_max_connections.
	config->yb_ysql_max_connections = 300;
	config->yb_optimized_session_parameters = true;
	config->yb_max_pools = YSQL_CONN_MGR_MAX_POOLS;
	config->TEST_yb_auth_delay_ms = 0;
	config->yb_max_prepared_statements = 0;
	config->yb_tcmalloc_gc_interval = 300;
	config->yb_wait_for_rfq_on_sync = true;
	config->yb_backend_drain_timeout_ms = 100;
	config->yb_max_client_cert_size = 4096;
	config->yb_data_directory = NULL;

	od_list_init(&config->listen);
}

void od_config_reload(od_config_t *current_config, od_config_t *new_config)
{
	/* YB: Every field copied here must be _Atomic in od_config_t */
	current_config->client_max_set = new_config->client_max_set;
	current_config->client_max = new_config->client_max;
	current_config->client_max_routing = new_config->client_max_routing;
	current_config->server_login_retry = new_config->server_login_retry;

	/* YB: Update log flags on config reload as well */
	current_config->log_debug = new_config->log_debug;
	current_config->log_query = new_config->log_query;
	current_config->log_session = new_config->log_session;
	current_config->log_stats = new_config->log_stats;
	current_config->log_config = new_config->log_config;

	/* YB: Other flags update */
	current_config->yb_max_prepared_statements =
		new_config->yb_max_prepared_statements;
	current_config->yb_tcmalloc_gc_interval =
		new_config->yb_tcmalloc_gc_interval;
	current_config->yb_backend_drain_timeout_ms =
		new_config->yb_backend_drain_timeout_ms;
	current_config->yb_max_client_cert_size =
		new_config->yb_max_client_cert_size;
	current_config->yb_alter_guc_stale_backend_ttl_ms =
		new_config->yb_alter_guc_stale_backend_ttl_ms;
}

static void od_config_listen_free(od_config_listen_t *);

void od_config_free(od_config_t *config)
{
	od_list_t *i, *n;
	od_list_foreach_safe(&config->listen, i, n)
	{
		od_config_listen_t *listen;
		listen = od_container_of(i, od_config_listen_t, link);
		od_config_listen_free(listen);
	}
	if (config->log_dir)
		free(config->log_dir);
	if (config->log_format)
		free(config->log_format);
	if (config->pid_file)
		free(config->pid_file);
	if (config->unix_socket_dir)
		free(config->unix_socket_dir);
	if (config->log_syslog_ident)
		free(config->log_syslog_ident);
	if (config->log_syslog_facility)
		free(config->log_syslog_facility);
	if (config->locks_dir) {
		free(config->locks_dir);
		if (config->hba_file)
			free(config->hba_file);
	}
	if (config->yb_data_directory)
		free(config->yb_data_directory);
}

od_config_listen_t *od_config_listen_add(od_config_t *config)
{
	od_config_listen_t *listen;

	listen = (od_config_listen_t *)malloc(sizeof(*listen));
	if (listen == NULL) {
		return NULL;
	}

	memset(listen, 0, sizeof(*listen));

	listen->tls_opts = od_tls_opts_alloc();
	if (listen->tls_opts == NULL) {
		free(listen);
		return NULL;
	}

	listen->port = 6432;
	listen->backlog = 128;
	listen->client_login_timeout = 15000;

	od_list_init(&listen->link);
	od_list_append(&config->listen, &listen->link);

	return listen;
}

static void od_config_listen_free(od_config_listen_t *config)
{
	if (config->host)
		free(config->host);

	if (config->tls_opts) {
		od_tls_opts_free(config->tls_opts);
	}
	free(config);
}

/*
 * YB: Without Postgres' TLS backend, machinarium builds the client-facing
 * context and does not read these options. Refuse them: a CRL or a protocol
 * limit must not go unenforced silently. An empty value means unset, as it does
 * with the backend.
 */
static int yb_od_config_validate_listen_tls(od_tls_opts_t *opts,
					    od_logger_t *logger)
{
	const struct {
		const char *name;
		const char *value;
	} unsupported[] = {
		{ "tls_protocols", opts->tls_protocols },
		{ "yb_tls_max_protocol_version",
		  opts->yb_tls_max_protocol_version },
		{ "yb_tls_cipher_list", opts->yb_tls_cipher_list },
		{ "yb_tls_ecdh_curve", opts->yb_tls_ecdh_curve },
		{ "yb_tls_dh_params_file", opts->yb_tls_dh_params_file },
		{ "yb_tls_crl_file", opts->yb_tls_crl_file },
		{ "yb_tls_crl_dir", opts->yb_tls_crl_dir },
		{ "yb_tls_passphrase_command", opts->yb_tls_passphrase_command },
	};

	if (yb_machine_tls_has_pg_backend() ||
	    opts->tls_mode == OD_CONFIG_TLS_DISABLE)
		return 0;

	for (size_t i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]);
	     i++) {
		if (unsupported[i].value && unsupported[i].value[0] != '\0') {
			od_error(
				logger, "config", NULL, NULL,
				"listen option \"%s\" is not supported: this build has no Postgres TLS backend",
				unsupported[i].name);
			return -1;
		}
	}
	return 0;
}

int od_config_validate(od_config_t *config, od_logger_t *logger)
{
	/* workers */
	if (config->workers <= 0) {
		od_error(logger, "config", NULL, NULL, "bad workers number");
		return -1;
	}

	/* resolvers */
	if (config->resolvers <= 0) {
		od_error(logger, "config", NULL, NULL, "bad resolvers number");
		return -1;
	}

	/* coroutine_stack_size */
	if (config->coroutine_stack_size < 4) {
		od_error(logger, "config", NULL, NULL,
			 "bad coroutine_stack_size number");
		return -1;
	}

	/* log format */
	if (config->log_format == NULL) {
		od_error(logger, "config", NULL, NULL, "log is not defined");
		return -1;
	}

	/* unix_socket_mode */
	if (config->unix_socket_dir) {
		if (config->unix_socket_mode == NULL) {
			od_error(logger, "config", NULL, NULL,
				 "unix_socket_mode is not set");
			return -1;
		}
	}

	/* listen */
	if (od_list_empty(&config->listen)) {
		od_error(logger, "config", NULL, NULL,
			 "no listen servers defined");
		return -1;
	}

	od_list_t *i;
	od_list_foreach(&config->listen, i)
	{
		od_config_listen_t *listen;
		listen = od_container_of(i, od_config_listen_t, link);
		if (listen->host == NULL) {
			if (config->unix_socket_dir == NULL) {
				od_error(
					logger, "config", NULL, NULL,
					"listen host is not set and no unix_socket_dir is specified");
				return -1;
			}
		}

		/* tls options */
		if (listen->tls_opts->tls) {
			if (strcmp(listen->tls_opts->tls, "disable") == 0) {
				listen->tls_opts->tls_mode =
					OD_CONFIG_TLS_DISABLE;
			} else if (strcmp(listen->tls_opts->tls, "allow") ==
				   0) {
				listen->tls_opts->tls_mode =
					OD_CONFIG_TLS_ALLOW;
			} else if (strcmp(listen->tls_opts->tls, "require") ==
				   0) {
				listen->tls_opts->tls_mode =
					OD_CONFIG_TLS_REQUIRE;
			} else if (strcmp(listen->tls_opts->tls, "verify_ca") ==
				   0) {
				listen->tls_opts->tls_mode =
					OD_CONFIG_TLS_VERIFY_CA;
			} else if (strcmp(listen->tls_opts->tls,
					  "verify_full") == 0) {
				listen->tls_opts->tls_mode =
					OD_CONFIG_TLS_VERIFY_FULL;
			} else {
				od_error(logger, "config", NULL, NULL,
					 "unknown tls_opts->tls mode");
				return -1;
			}

			/*
			 * YB: the client-facing context is built by Postgres'
			 * be_tls_init(), which asks for a client certificate but
			 * never requires one.
			 * Refuse the modes that promise enforcement, and no plans
			 * to support these modes in conn mgr as well.
			 */
			if (listen->tls_opts->tls_mode ==
				    OD_CONFIG_TLS_VERIFY_CA ||
			    listen->tls_opts->tls_mode ==
				    OD_CONFIG_TLS_VERIFY_FULL) {
				od_error(
					logger, "config", NULL, NULL,
					"listen tls mode \"%s\" is not supported: client certificate verification is not implemented",
					listen->tls_opts->tls);
				return -1;
			}

			/* YB */
			if (yb_od_config_validate_listen_tls(listen->tls_opts,
							     logger) == -1)
				return -1;
		}
	}

	if (config->enable_online_restart_feature &&
	    !config->bindwith_reuseport) {
		od_dbg_printf_on_dvl_lvl(1, "validation error detected %s\n",
					 "");
		od_error(
			logger, "config", NULL, NULL,
			"online restart feature works only with SO_REUSEPORT. Disable "
			"online restart or/and enable bindwith_reuseport");
		return NOT_OK_RESPONSE;
	}

	return OK_RESPONSE;
}

static inline char *od_config_yes_no(int value)
{
	return value ? "yes" : "no";
}

void od_config_print(od_config_t *config, od_logger_t *logger)
{
	od_log(logger, "config", NULL, NULL, "daemonize               %s",
	       od_config_yes_no(config->daemonize));
	od_log(logger, "config", NULL, NULL, "priority                %d",
	       config->priority);
	if (config->pid_file)
		od_log(logger, "config", NULL, NULL,
		       "pid_file                %s", config->pid_file);
	if (config->unix_socket_dir) {
		od_log(logger, "config", NULL, NULL,
		       "unix_socket_dir         %s", config->unix_socket_dir);
		od_log(logger, "config", NULL, NULL,
		       "unix_socket_mode        %s", config->unix_socket_mode);
	}
	if (config->log_format)
		od_log(logger, "config", NULL, NULL,
		       "log_format              %s", config->log_format);
	if (config->log_dir)
		od_log(logger, "config", NULL, NULL,
		       "log_dir                %s", config->log_dir);
	od_log(logger, "config", NULL, NULL,
		    "log_max_size          %d", config->log_max_size);
	od_log(logger, "config", NULL, NULL,
		   	"log_rotate_interval       %d", config->log_rotate_interval);
	od_log(logger, "config", NULL, NULL, "log_to_stdout           %s",
	       od_config_yes_no(config->log_to_stdout));
	od_log(logger, "config", NULL, NULL, "log_syslog              %s",
	       od_config_yes_no(config->log_syslog));
	if (config->log_syslog_ident)
		od_log(logger, "config", NULL, NULL,
		       "log_syslog_ident        %s", config->log_syslog_ident);
	if (config->log_syslog_facility)
		od_log(logger, "config", NULL, NULL,
		       "log_syslog_facility     %s",
		       config->log_syslog_facility);
	od_log(logger, "config", NULL, NULL, "log_debug               %s",
	       od_config_yes_no(config->log_debug));
	od_log(logger, "config", NULL, NULL, "log_config              %s",
	       od_config_yes_no(config->log_config));
	od_log(logger, "config", NULL, NULL, "log_session             %s",
	       od_config_yes_no(config->log_session));
	od_log(logger, "config", NULL, NULL, "log_query               %s",
	       od_config_yes_no(config->log_query));
	od_log(logger, "config", NULL, NULL, "log_stats               %s",
	       od_config_yes_no(config->log_stats));
	od_log(logger, "config", NULL, NULL, "stats_interval          %d",
	       config->stats_interval);
	od_log(logger, "config", NULL, NULL, "readahead               %d",
	       config->readahead);
	od_log(logger, "config", NULL, NULL, "nodelay                 %s",
	       od_config_yes_no(config->nodelay));
	od_log(logger, "config", NULL, NULL, "keepalive               %d",
	       config->keepalive);
	if (config->client_max_set)
		od_log(logger, "config", NULL, NULL,
		       "client_max              %d", config->client_max);
	od_log(logger, "config", NULL, NULL, "client_max_routing      %d",
	       config->client_max_routing);
	od_log(logger, "config", NULL, NULL, "server_login_retry      %d",
	       config->server_login_retry);
	od_log(logger, "config", NULL, NULL, "cache_msg_gc_size       %d",
	       config->cache_msg_gc_size);
	od_log(logger, "config", NULL, NULL, "cache_coroutine         %d",
	       config->cache_coroutine);
	od_log(logger, "config", NULL, NULL, "coroutine_stack_size    %d",
	       config->coroutine_stack_size);
	od_log(logger, "config", NULL, NULL, "workers                 %d",
	       config->workers);
	od_log(logger, "config", NULL, NULL, "resolvers               %d",
	       config->resolvers);

	if (config->enable_online_restart_feature) {
		od_log(logger, "config", NULL, NULL,
		       "online restart enabled: OK");
	}
	if (config->graceful_die_on_errors) {
		od_log(logger, "config", NULL, NULL,
		       "graceful die enabled:   OK");
	}
	if (config->bindwith_reuseport) {
		od_log(logger, "config", NULL, NULL,
		       "socket bind with:       SO_REUSEPORT");
	}

	od_log(logger, "config", NULL, NULL, "yb_use_auth_backend     %s",
	       od_config_yes_no(config->yb_use_auth_backend));

	od_log(logger, "config", NULL, NULL, "yb_cert_auth            %s",
	       od_config_yes_no(config->yb_cert_auth));

	od_log(logger, "config", NULL, NULL, "yb_enable_multi_route_pool     %s",
	       od_config_yes_no(config->yb_enable_multi_route_pool));

	od_log(logger, "config", NULL, NULL, "yb_ysql_max_connections     %d",
	       config->yb_ysql_max_connections);

	od_log(logger, "config", NULL, NULL, "yb_optimized_session_parameters %s",
	       od_config_yes_no(config->yb_optimized_session_parameters));

	od_log(logger, "config", NULL, NULL, "yb_max_pools     %d",
	       config->yb_max_pools);

	od_log(logger, "config", NULL, NULL, "yb_tcmalloc_gc_interval     %d",
	       config->yb_tcmalloc_gc_interval);

	od_log(logger, "config", NULL, NULL, "yb_backend_drain_timeout_ms %d",
	       config->yb_backend_drain_timeout_ms);

	od_log(logger, "config", NULL, NULL, "yb_max_client_cert_size %d",
	       config->yb_max_client_cert_size);

	od_log(logger, "config", NULL, NULL, "TEST_yb_auth_delay_ms     %d",
	       config->TEST_yb_auth_delay_ms);

	od_log(logger, "config", NULL, NULL,
	       "yb_alter_guc_adoption_strategy     %s",
	       yb_od_alter_guc_adoption_strategy_keywords
		       [config->yb_alter_guc_adoption_strategy]
			       .name);

	od_log(logger, "config", NULL, NULL,
	       "yb_alter_guc_stale_backend_ttl_ms     %d",
	       config->yb_alter_guc_stale_backend_ttl_ms);

	od_log(logger, "config", NULL, NULL,
	       "yb_max_prepared_statements     %d",
	       config->yb_max_prepared_statements);

	od_log(logger, "config", NULL, NULL,
	       "yb_wait_for_rfq_on_sync        %s",
	       od_config_yes_no(config->yb_wait_for_rfq_on_sync));

#ifdef USE_SCRAM
	od_log(logger, "config", NULL, NULL, "SCRAM auth metod:       OK");
#endif

	od_log(logger, "config", NULL, NULL, "%s", "");
	od_list_t *i;
	od_list_foreach(&config->listen, i)
	{
		od_config_listen_t *listen;
		listen = od_container_of(i, od_config_listen_t, link);
		od_log(logger, "config", NULL, NULL, "listen");
		od_log(logger, "config", NULL, NULL, "  host          %s",
		       listen->host ? listen->host : "<unix socket>");
		od_log(logger, "config", NULL, NULL, "  port          %d",
		       listen->port);
		od_log(logger, "config", NULL, NULL, "  backlog       %d",
		       listen->backlog);
		if (listen->tls_opts->tls)
			od_log(logger, "config", NULL, NULL,
			       "  tls           %s", listen->tls_opts->tls);
		if (listen->tls_opts->tls_ca_file)
			od_log(logger, "config", NULL, NULL,
			       "  tls_ca_file   %s",
			       listen->tls_opts->tls_ca_file);
		if (listen->tls_opts->tls_key_file)
			od_log(logger, "config", NULL, NULL,
			       "  tls_key_file  %s",
			       listen->tls_opts->tls_key_file);
		if (listen->tls_opts->tls_cert_file)
			od_log(logger, "config", NULL, NULL,
			       "  tls_cert_file %s",
			       listen->tls_opts->tls_cert_file);
		if (listen->tls_opts->tls_protocols)
			od_log(logger, "config", NULL, NULL,
			       "  tls_protocols %s",
			       listen->tls_opts->tls_protocols);
		od_log(logger, "config", NULL, NULL, "%s", "");
	}
}
