
/*
 * Odyssey.
 *
 * Scalable PostgreSQL connection pooler.
 */

#include <kiwi.h>
#include <machinarium.h>
#include <odyssey.h>
#include <time.h>

static void clear_stats(struct ConnectionStats *yb_stats, const int yb_max_pools) {
    for (int i = YB_TXN_POOL_STATS_START_INDEX; i < yb_max_pools; i++) {
        yb_stats[i].active_clients = 0;
		yb_stats[i].queued_clients = 0;
		yb_stats[i].waiting_clients = 0;
		yb_stats[i].active_servers = 0;
		yb_stats[i].idle_servers = 0;
		yb_stats[i].sticky_connections = 0;
		yb_stats[i].query_rate = 0;
		yb_stats[i].transaction_rate = 0;
		yb_stats[i].avg_wait_time_ns = 0;
    }
}

void od_router_init(od_router_t *router, od_global_t *global)
{
	pthread_mutex_init(&router->lock, NULL);
	od_rules_init(&router->rules);
	od_list_init(&router->servers);
	od_route_pool_init(&router->route_pool);
	router->clients = 0;
	router->clients_routing = 0;
	router->servers_routing = 0;

	router->global = global;

	router->router_err_logger = od_err_logger_create_default();
	router->yb_max_logical_client_version = 0;
	router->yb_backends_in_use = 0;
	/* YB */
	pthread_mutex_init(&router->yb_conn_limit_lock, NULL);
	od_list_init(&router->yb_conn_limit_entries);
}

static inline int od_router_immed_close_server_cb(od_server_t *server,
						  void **argv)
{
	od_route_t *route = server->route;

	server->route = NULL;
	od_backend_close_connection(server);
	od_backend_close(server);

	/*
	 * YB: Always close connection before removing server from pool
	 * to ensure PGPROC slot is released
	 */
	/* remove server for server pool */
	od_pg_server_pool_set(&route->server_pool, server, OD_SERVER_UNDEF);
	return 0;
}

static inline int od_router_immed_close_cb(od_route_t *route, void **argv)
{
	od_route_lock(route);
	od_server_pool_foreach(&route->server_pool, OD_SERVER_IDLE,
			       od_router_immed_close_server_cb, argv);
	od_route_unlock(route);
	return 0;
}

void od_router_free(od_router_t *router)
{
	od_list_t *i;
	od_list_t *n;
	od_list_foreach_safe(&router->servers, i, n)
	{
		od_system_server_t *server;
		server = od_container_of(i, od_system_server_t, link);
		od_system_server_free(server);
	}

	od_router_foreach(router, od_router_immed_close_cb, NULL);
	od_route_pool_free(&router->route_pool);
	od_rules_free(&router->rules);
	pthread_mutex_destroy(&router->lock);
	od_err_logger_free(router->router_err_logger);
}

inline int od_router_foreach(od_router_t *router, od_route_pool_cb_t callback,
			     void **argv)
{
	od_router_lock(router);
	int rc;
	rc = od_route_pool_foreach(&router->route_pool, callback, argv);
	od_router_unlock(router);
	return rc;
}

static inline int od_router_reload_cb(od_route_t *route, void **argv)
{
	(void)argv;

	if (!route->rule->obsolete) {
		return 0;
	}

	od_route_lock(route);
	od_route_reload_pool(route);
	od_route_unlock(route);
	return 1;
}

static inline int od_drop_obsolete_rule_connections_cb(od_route_t *route,
						       void **argv)
{
	od_list_t *i;
	od_rule_t *rule = route->rule;
	od_list_t *obsolete_rules = argv[0];
	od_list_foreach(obsolete_rules, i)
	{
		od_rule_key_t *obsolete_rule;
		obsolete_rule = od_container_of(i, od_rule_key_t, link);
		assert(rule);
		assert(obsolete_rule);
		if (strcmp(rule->user_name, obsolete_rule->usr_name) == 0 &&
		    strcmp(rule->db_name, obsolete_rule->db_name) == 0) {
			od_route_kill_client_pool(route);
			return 0;
		}
	}
	return 0;
}

int od_router_reconfigure(od_router_t *router, od_rules_t *rules)
{
	od_instance_t *instance = router->global->instance;
	od_router_lock(router);

	int updates;
	od_list_t added;
	od_list_t deleted;
	od_list_t to_drop;
	od_list_init(&added);
	od_list_init(&deleted);
	od_list_init(&to_drop);

	updates = od_rules_merge(&router->rules, rules, &added, &deleted,
				 &to_drop);

	if (updates > 0) {
		od_extention_t *extentions = router->global->extentions;
		od_list_t *i;
		od_list_t *j;
		od_module_t *modules = extentions->modules;

		od_list_foreach(&added, i)
		{
			od_rule_key_t *rk;
			rk = od_container_of(i, od_rule_key_t, link);
			od_log(&instance->logger, "reload config", NULL, NULL,
			       "added rule: %s %s", rk->usr_name, rk->db_name);
		}

		od_list_foreach(&deleted, i)
		{
			od_rule_key_t *rk;
			rk = od_container_of(i, od_rule_key_t, link);
			od_log(&instance->logger, "reload config", NULL, NULL,
			       "deleted rule: %s %s", rk->usr_name,
			       rk->db_name);
		}

		{
			void *argv[] = { &to_drop };
			od_route_pool_foreach(
				&router->route_pool,
				od_drop_obsolete_rule_connections_cb, argv);
		}

		/* reloadcallback */
		od_list_foreach(&modules->link, i)
		{
			od_module_t *module;
			module = od_container_of(i, od_module_t, link);
			if (module->od_config_reload_cb == NULL)
				continue;

			if (module->od_config_reload_cb(&added, &deleted) ==
			    OD_MODULE_CB_FAIL_RETCODE) {
				break;
			}
		}

		od_list_foreach_safe(&added, i, j)
		{
			od_rule_key_t *rk;
			rk = od_container_of(i, od_rule_key_t, link);
			od_rule_key_free(rk);
		}

		od_list_foreach_safe(&deleted, i, j)
		{
			od_rule_key_t *rk;
			rk = od_container_of(i, od_rule_key_t, link);
			od_rule_key_free(rk);
		}

		od_list_foreach_safe(&to_drop, i, j)
		{
			od_rule_key_t *rk;
			rk = od_container_of(i, od_rule_key_t, link);
			od_rule_key_free(rk);
		}

		od_route_pool_foreach(&router->route_pool, od_router_reload_cb,
				      NULL);
	}

	od_router_unlock(router);
	return updates;
}

static inline int od_router_expire_server_cb(od_server_t *server, void **argv)
{
	od_route_t *route = server->route;
	od_list_t *expire_list = argv[0];
	int *count = argv[1];

	/* remove server for server pool */
	od_pg_server_pool_set(&route->server_pool, server, OD_SERVER_UNDEF);

	od_list_append(expire_list, &server->link);
	(*count)++;

	return 0;
}

static inline int od_router_expire_server_tick_cb(od_server_t *server,
						  void **argv)
{
	od_route_t *route = server->route;
	od_list_t *expire_list = argv[0];
	int *count = argv[1];
	uint64_t *now_us = argv[2];

	/* YB: */
	int jitter = route->rule->yb_jitter_time == 0 ? 0 : rand() % route->rule->yb_jitter_time;
	od_instance_t *instance = server->global->instance;

	uint64_t lifetime = route->rule->server_lifetime_us;
	uint64_t server_life = *now_us - server->init_time_us;

	/* Database or user is dropped */
	if (yb_is_route_invalid(route))
		goto expire_server;

	if (!server->offline) {
		/* YB: Expire server if is marked for closing or we're past its expiry time */
		if (server->yb_marked_for_close ||
		    *now_us >= server->yb_expiry_time_us)
			goto expire_server;

		/* advance idle time for 1 sec */
		if (server_life < lifetime &&
		    server->idle_time < route->rule->pool->ttl + jitter) {
			/* YB NOTE: the server is within the pool's ttl. */
			server->idle_time++;
			return 0;
		}

		/* YB NOTE: the server has crossed the pool's ttl. */
		server->idle_time++;

		/*
		 * Do not expire more servers than we are allowed to connect at one time
		 * This avoids need to re-launch lot of connections together
		 */
		if (*count > route->rule->storage->server_max_routing)
			return 0;

		/*
		 * Dont expire the server connection if the min size is reached and this
		 * server hasn't been idle for >= 3 * ttl.
		 */
		if ((od_server_pool_total(&route->server_pool) <=
		     route->rule->min_pool_size) &&
		    server_life < lifetime &&
		    server->idle_time < 3 * route->rule->pool->ttl)
			return 0;
	} // else remove server because we are forced to

expire_server:
	/* remove server for server pool */
	od_pg_server_pool_set(&route->server_pool, server, OD_SERVER_UNDEF);

	/* add to expire list */
	od_list_append(expire_list, &server->link);
	(*count)++;

	return 0;
}

static inline int od_router_expire_cb(od_route_t *route, void **argv)
{
	od_route_lock(route);

	/* expire by config obsoletion */
	if (route->rule->obsolete &&
	    !od_client_pool_total(&route->client_pool)) {
		od_server_pool_foreach(&route->server_pool, OD_SERVER_IDLE,
				       od_router_expire_server_cb, argv);

		od_route_unlock(route);
		return 0;
	}

	if (!route->rule->pool->ttl) {
		od_route_unlock(route);
		return 0;
	}

	od_server_pool_foreach(&route->server_pool, OD_SERVER_IDLE,
			       od_router_expire_server_tick_cb, argv);

	od_route_unlock(route);
	return 0;
}

int od_router_expire(od_router_t *router, od_list_t *expire_list)
{
	int count = 0;
	uint64_t now_us = machine_time_us();
	void *argv[] = { expire_list, &count, &now_us };
	od_router_foreach(router, od_router_expire_cb, argv);
	return count;
}

static inline int yb_od_router_expire_stale_lcv_server_cb(od_server_t *server,
							  void **argv)
{
	uint64_t now_us = *(uint64_t *)argv[0];
	uint64_t ttl_us = UINT64_C(1000) * (/* ttl_ms */ *(int *)argv[1]);
	int64_t new_logical_client_version = *(int64_t *)argv[2];
	od_instance_t *instance = server->global->instance;
	od_debug(
		&instance->logger, "lcv expire", NULL, server,
		"now_us=%" PRIu64 ", ttl_us=%" PRIu64
		", new_logical_client_version=%" PRId64 ", server_lcv=%" PRId64,
		now_us, ttl_us, new_logical_client_version,
		server->yb_logical_client_version);

	/* We should be getting a larger LCV here, but be defensive in further checks */
	assert(server->yb_logical_client_version <= new_logical_client_version);

	/*
	 * Nothing to be done for this server as it's already on latest LCV. assert statements
	 * are compiled out in release builds, so we do this defensive check for safety.
	 */
	if (server->yb_logical_client_version >= new_logical_client_version)
		return 0;

	if (ttl_us == 0) {
		server->yb_marked_for_close = true;
		od_debug(&instance->logger, "lcv expire", NULL, server,
			 "marking server for close, server lcv=%" PRId64 ", new lcv=%" PRId64,
			 server->yb_logical_client_version,
			 new_logical_client_version);
	} else if (server->yb_expiry_time_us == UINT64_MAX) {
		/*
		 * server could already have expiry time due to some previous ALTER's TTL so we
		 * don't modify that. The backend will expire before our TTL anyway.
		 */
		server->yb_expiry_time_us = now_us + machine_lrand48() % ttl_us;
		od_debug(
			&instance->logger, "lcv expire", NULL, server,
			"setting expiry time for server, server lcv=%" PRId64 ", new lcv=%" PRId64 ", expiry_time_us=%" PRIu64,
			server->yb_logical_client_version,
			new_logical_client_version, server->yb_expiry_time_us);
	}

	return 0;
}

static inline int yb_od_router_expire_stale_lcv_route_cb(od_route_t *route,
							 void **argv)
{
	od_route_lock(route);
	od_server_pool_foreach(&route->server_pool, OD_SERVER_IDLE,
			       yb_od_router_expire_stale_lcv_server_cb, argv);
	od_server_pool_foreach(&route->server_pool, OD_SERVER_ACTIVE,
			       yb_od_router_expire_stale_lcv_server_cb, argv);
	od_route_unlock(route);
	return 0;
}

void yb_od_router_expire_stale_lcv_servers(od_router_t *router,
					   int64_t new_logical_client_version)
{
	od_instance_t *instance = router->global->instance;

	bool larger_lcv_found;
	while (true) {
		int64_t max_logical_client_version = od_atomic_u64_of(
			&router->yb_max_logical_client_version);
		larger_lcv_found =
			new_logical_client_version > max_logical_client_version;
		if (!larger_lcv_found)
			return;

		/* Atomically update to this LCV, try again if some other thread updated this */
		if (od_atomic_u64_cas(&router->yb_max_logical_client_version,
				      max_logical_client_version,
				      new_logical_client_version) !=
		    (uint64_t)max_logical_client_version)
			continue;

		od_debug(
			&instance->logger, "lcv check", NULL, NULL,
			"Found logical client version %" PRId64
			" greater than current max version %" PRId64,
			new_logical_client_version, max_logical_client_version);
		break;
	}

	/* Early exit if we are not going to close older backends */
	if (instance->config.yb_alter_guc_stale_backend_ttl_ms == -1) {
		od_debug(&instance->logger, "lcv check", NULL, NULL,
			 "Skipping stale LCV server expiration, ttl_ms is -1");
		return;
	}

	uint64_t now_us = machine_time_us();
	void *argv[] = {
		&now_us,
		&instance->config.yb_alter_guc_stale_backend_ttl_ms,
		&new_logical_client_version,
	};

	od_router_foreach(router, yb_od_router_expire_stale_lcv_route_cb, argv);
}

/* Mark the route as inactive for the provided db oid or user oid */
static inline int yb_mark_route_inactive(od_route_t *route, void **argv)
{
	int *db_oid = argv[0];
	int *user_oid = argv[1];

	od_route_lock(route);

	if (*db_oid != -1 && *db_oid == route->id.yb_db_oid) {
		route->status = YB_ROUTE_INACTIVE;
		od_route_unlock(route);
		return 0;
	}

	if (*user_oid != -1 && *user_oid == route->id.yb_user_oid) {
		route->status = YB_ROUTE_INACTIVE;
		od_route_unlock(route);
		return 0;
	}

	od_route_unlock(route);

	return 0;
}

void yb_mark_routes_inactive(od_router_t *router, int db_oid, int user_oid)
{
	void *argv[] = { &db_oid, &user_oid };
	od_router_foreach(router, yb_mark_route_inactive, argv);
}

static inline int yb_kill_idle_client_cb(od_client_t *client, void **argv)
{
	int *killed = argv[0];

	/* Safety check since od_client_kill uses client->notify_io */
	if (client->notify_io == NULL)
		return 0;

	od_client_kill(client);
	(*killed)++;
	return 0;
}

static inline int od_router_gc_cb(od_route_t *route, void **argv)
{
	od_route_pool_t *pool = argv[0];
	od_instance_t *instance = argv[1];
	/* YB */
	od_router_t *router = argv[2];
	int index = route->id.yb_stats_index;
	od_route_lock(route);

	if (route->status == YB_ROUTE_INACTIVE) {
		if (od_server_pool_active(&route->server_pool) == 0 &&
		    od_client_pool_total(&route->client_pool) == 0)
			goto clean;

		int killed = 0;
		void *kill_argv[] = { &killed };
		od_client_pool_foreach(&route->client_pool, OD_CLIENT_PENDING,
				       yb_kill_idle_client_cb, kill_argv);
		int queued = yb_od_client_pool_queue(&route->client_pool);
		for (int i = 0; i < queued; i++)
			od_route_signal(route);
		if (killed > 0 || queued > 0)
			od_log(&instance->logger, "router-gc", NULL, NULL,
			       "sent kill op to %d pending clients and woke %d"
				   " queued clients on inactive route %s.%s",
			       killed, queued, route->yb_database_name,
			       route->yb_user_name);
		goto done;
	}

	if (od_server_pool_total(&route->server_pool) > 0 ||
	    od_client_pool_total(&route->client_pool) > 0)
		goto done;

	if (!od_route_is_dynamic(route) && !route->rule->obsolete)
		goto done;

clean:
	/* remove route from route pool */
	assert(pool->count > 0);
	pool->count--;
	od_list_unlink(&route->link);

	if (index >= YB_TXN_POOL_STATS_START_INDEX) {
		instance->yb_stats[index].database_oid = -1;
		instance->yb_stats[index].user_oid = -1;
	}

	/* unref route rule */
	od_rules_unref(route->rule);
	od_route_unlock(route);

	/* YB */
	yb_conn_limit_entries_unref(router, &route->yb_role_conn_limit,
				    &route->yb_db_conn_limit);

	/* free route object */
	od_route_free(route);
	return 0;
done:
	od_route_unlock(route);
	return 0;
}

void od_router_gc(od_router_t *router)
{
	/* YB: Pass the router to free the route's connection limit entries */
	void *argv[] = { &router->route_pool, router->global->instance,
			 router };
	od_router_foreach(router, od_router_gc_cb, argv);
}

void od_router_stat(od_router_t *router, uint64_t prev_time_us,
#ifdef PROM_FOUND
		    od_prom_metrics_t *metrics,
#endif
		    od_route_pool_stat_cb_t callback, void **argv)
{
	od_router_lock(router);
	od_instance_t *instance = argv[0];
	clear_stats(instance->yb_stats,  instance->config.yb_max_pools);
	/* 
	 * TOOD: Fix data race condition. Once all the stats are cleared, if read before updating
	 * will return stale (NULL) values.
	 */
	od_route_pool_stat(&router->route_pool, prev_time_us,
#ifdef PROM_FOUND
			   metrics,
#endif
			   callback, argv);
	od_router_unlock(router);
}

static inline int yb_update_name(od_route_t *route, void **argv)
{
	int *obj_type = argv[0];
	int *oid = argv[1];
	const char *name = argv[2];
	od_route_lock(route);
	if (*obj_type == YB_DATABASE && route->id.yb_db_oid == *oid) {
		strcpy(route->yb_database_name, name);
		route->yb_database_name_len = strlen(name);
	} else if (*obj_type == YB_USER && route->id.yb_user_oid == *oid) {
		strcpy(route->yb_user_name, name);
		route->yb_user_name_len = strlen(name);
	}
	od_route_unlock(route);
	return 0;
}

/*
* Update the name of the database or user in all the routes created using
* given database_oid or user_oid.
*/
void yb_route_pool_update_name(od_router_t *router, int obj_type, int oid,
				  char *name)
{
	void *argv[] = { &obj_type, &oid, name };
	/*
	 * Restrict from using od_router_foreach as it acquires lock on router object.
	 * This function is called from od_router_route which already acquires lock
	 * on router object.
	 */
	od_route_pool_foreach(&router->route_pool, yb_update_name, argv);
}

od_router_status_t od_router_route(od_router_t *router, od_client_t *client)
{
	kiwi_be_startup_t *startup = &client->startup;
	od_instance_t *instance = router->global->instance;
	bool is_auth_backend = client->yb_is_authenticating;

	/* match route */
	assert(startup->database.value_len);
	assert(startup->user.value_len);
	assert(client->yb_db_oid >= 0);
	assert(client->yb_user_oid >= 0);

	/*
	 * yb_db_oid and yb_user_oid for external clients can't be equal to 
	 * YB_CTRL_CONN_OID.
	 */
	if (client->type != OD_POOL_CLIENT_INTERNAL)
	{
		assert(client->yb_db_oid > YB_CTRL_CONN_OID);
		assert(client->yb_user_oid > YB_CTRL_CONN_OID);
	}

	od_router_lock(router);

	/* match latest version of route rule */
	od_rule_t *rule;
	rule = od_rules_forward(&router->rules, startup->database.value,
				startup->user.value);
	if (rule == NULL) {
		od_router_unlock(router);
		return OD_ROUTER_ERROR_NOT_FOUND;
	}
	od_debug(&instance->logger, "routing", NULL, NULL,
		 "matched rule: %s %s with %s routing type", rule->db_name,
		 rule->user_name, rule->pool->routing_type);
	if (!od_rule_matches_client(rule->pool, client->type)) {
		// emulate not found error
		od_router_unlock(router);
		return OD_ROUTER_ERROR_NOT_FOUND;
	}

	/* force settings required by route */
	od_route_id_t id = { .yb_db_oid = client->yb_db_oid,
			     .yb_user_oid = client->yb_user_oid,
			     .physical_rep = client->physical_rep,
			     .logical_rep = client->logical_rep,
			     .yb_stats_index = -1 };

#ifdef LDAP_FOUND
	if (rule->ldap_storage_credentials_attr) {
		od_ldap_server_t *ldap_server = NULL;
		ldap_server =
			od_ldap_server_pull(&instance->logger, rule, false);
		if (ldap_server == NULL) {
			od_debug(&instance->logger, "routing", client, NULL,
				 "failed to get ldap connection");
			od_router_unlock(router);
			return OD_ROUTER_ERROR_NOT_FOUND;
		}
		int ldap_rc = od_ldap_server_prepare(&instance->logger,
						     ldap_server, rule, client);
		switch (ldap_rc) {
		case OK_RESPONSE: {
			od_ldap_endpoint_lock(rule->ldap_endpoint);
			ldap_server->idle_timestamp = (int)time(NULL);
			od_ldap_server_pool_set(
				rule->ldap_endpoint->ldap_search_pool,
				ldap_server, OD_SERVER_IDLE);
			od_ldap_endpoint_unlock(rule->ldap_endpoint);

			/* invalid after switching to OID based pool design */
#ifndef YB_SUPPORT_FOUND
			/* YB: commenting out code to avoid compiler errors */
			// id.user = client->ldap_storage_username;
			// id.user_len = client->ldap_storage_username_len + 1;
			rule->storage_user = client->ldap_storage_username;
			rule->storage_user_len =
				client->ldap_storage_username_len;
			rule->storage_password = client->ldap_storage_password;
			rule->storage_password_len =
				client->ldap_storage_password_len;
			// od_debug(&instance->logger, "routing", client, NULL,
			//   "route->id.user changed to %s", id.user);
#endif
			break;
		}
		case LDAP_INSUFFICIENT_ACCESS: {
			od_ldap_endpoint_lock(rule->ldap_endpoint);
			ldap_server->idle_timestamp = (int)time(NULL);
			od_ldap_server_pool_set(
				rule->ldap_endpoint->ldap_search_pool,
				ldap_server, OD_SERVER_IDLE);
			od_ldap_endpoint_unlock(rule->ldap_endpoint);
			od_router_unlock(router);
			return OD_ROUTER_INSUFFICIENT_ACCESS;
		}
		default: {
			od_debug(&instance->logger, "routing", client, NULL,
				 "closing bad ldap connection, need relogin");
			od_ldap_endpoint_lock(rule->ldap_endpoint);
			od_ldap_server_pool_set(
				rule->ldap_endpoint->ldap_search_pool,
				ldap_server, OD_SERVER_UNDEF);
			od_ldap_endpoint_unlock(rule->ldap_endpoint);
			od_ldap_server_free(ldap_server);
			od_router_unlock(router);
			return OD_ROUTER_ERROR_NOT_FOUND;
		}
		}
	}
#endif
	/* match or create dynamic route */
	od_route_t *route;
	route = od_route_pool_match(&router->route_pool, &id, rule);
	if (route == NULL) {
		if (router->route_pool.count >= instance->config.yb_max_pools) {
			od_router_unlock(router);
			od_error(
				&instance->logger, "routing", client, NULL,
				"Limit reached to create maximum number of pools");
			return OD_ROUTER_ERROR;
		}
		route = od_route_pool_new(&router->route_pool, &id, rule);
		if (route == NULL) {
			od_router_unlock(router);
			return OD_ROUTER_ERROR;
		}
		/* YB */
		if (id.yb_db_oid > YB_CTRL_CONN_OID &&
		    id.yb_user_oid > YB_CTRL_CONN_OID) {
			route->yb_role_conn_limit = yb_conn_limit_entry_ref(
				router, YB_OID_PKT_ROLE_CONN_LIMIT,
				id.yb_user_oid);
			route->yb_db_conn_limit = yb_conn_limit_entry_ref(
				router, YB_OID_PKT_DB_CONN_LIMIT, id.yb_db_oid);
		}
		od_log(&instance->logger, "routing", NULL, NULL,
		       "new route: %s %s", startup->database.value, startup->user.value);
		if (!is_auth_backend &&
			(id.yb_db_oid == YB_CTRL_CONN_OID || id.yb_user_oid == YB_CTRL_CONN_OID)) {

			/*
			 * YB: Set user and database of control connection to that of the
			 * control conn route. These are populated from the env vars
			 * `YB_YSQL_CONN_MGR_DB` and `YB_YSQL_CONN_MGR_USER`, which are
			 * sourced from the gflags `ysql_conn_mgr_internal_conn_db` and
			 * `ysql_conn_mgr_internal_conn_user` respectively.
			 */
			strcpy(route->yb_database_name, route->rule->storage_db);
			route->yb_database_name_len = strlen(route->rule->storage_db);

			strcpy(route->yb_user_name, route->rule->storage_user);
			route->yb_user_name_len = strlen(route->rule->storage_user);
		}
		else {
			strcpy(route->yb_database_name, startup->database.value);
			route->yb_database_name_len = strlen(startup->database.value);

			strcpy(route->yb_user_name, startup->user.value);
			route->yb_user_name_len = strlen(startup->user.value);
		}
	}
	else
	{
		if (route->id.yb_db_oid > YB_CTRL_CONN_OID &&
			strcmp(route->yb_database_name, startup->database.value) != 0) {
			/*
			 * The database has been renamed.
			 * We need to update the name in all the routes created using given
			 * database_oid.
			 */
			yb_route_pool_update_name(router, YB_DATABASE, client->yb_db_oid,
						  startup->database.value);
		}

		if (route->id.yb_user_oid > YB_CTRL_CONN_OID &&
			strcmp(route->yb_user_name, startup->user.value) != 0) {
			/*
			 * The user has been renamed.
			 * We need to update the name in all the routes created using given
			 * user_oid.
			 */
			yb_route_pool_update_name(router, YB_USER, client->yb_user_oid,
						  startup->user.value);
		}
	}

	/*
	 * YB: The client was routed by its OIDs, so the route holds the entries
	 * its limits belong to and they are written through without a search.
	 */
	yb_update_conn_limits(router, route->yb_role_conn_limit,
			      route->yb_db_conn_limit, &client->yb_role_conn_limit,
			      &client->yb_db_conn_limit);

	od_rules_ref(rule);

	od_route_lock(route);

	/* increase counter of new tot tcp connections */
	++route->tcp_connections;

	/* ensure route client_max limit */
	if (rule->client_max_set &&
	    od_client_pool_total(&route->client_pool) >= rule->client_max) {
		od_rules_unref(rule);
		od_route_unlock(route);
		od_router_unlock(router);

		/*
		 * we assign client's rule to pass connection limit to the place where
		 * error is handled Client does not actually belong to the pool
		 */
		client->rule = rule;

		od_router_status_t ret = OD_ROUTER_ERROR_LIMIT_ROUTE;
		if (route->extra_logging_enabled) {
			od_error_logger_store_err(route->err_logger, ret);
		}
		return ret;
	}
	od_router_unlock(router);

	/* add client to route client pool */
	od_client_pool_set(&route->client_pool, client, OD_CLIENT_PENDING);
	client->rule = rule;
	client->route = route;

	od_route_unlock(route);
	return OD_ROUTER_OK;
}

void od_router_unroute(od_router_t *router, od_client_t *client)
{
	(void)router;
	/* detach client from route */
	assert(client->route);
	assert(client->server == NULL);

	od_route_t *route = client->route;
	od_route_lock(route);
	od_client_pool_set(&route->client_pool, client, OD_CLIENT_UNDEF);
	client->route = NULL;
	od_route_unlock(route);
}

bool od_should_not_spun_connection_yet(int connections_in_pool, int pool_size,
				       int currently_routing, int max_routing)
{
	if (pool_size == 0)
		return currently_routing >= max_routing;
	/*
	 * This routine controls ramping of server connections.
	 * When we have a lot of server connections we try to avoid opening new
	 * in parallel. Meanwhile when we have no server connections we go at
	 * maximum configured parallelism.
	 *
	 * This equation means that we gradualy reduce parallelism until we reach
	 * half of possible connections in the pool.
	 */
	max_routing =
		max_routing * (pool_size - connections_in_pool * 2) / pool_size;
	if (max_routing <= 0)
		max_routing = 1;
	return currently_routing >= max_routing;
}

#define MAX_BUZYLOOP_RETRY 10

/*
 * YB: Postgres exempts superusers. With pool_timeout 0 a waiter could wait
 * forever on backends that never free up, such as sticky ones, so Postgres's
 * refusal is left to fail the client.
 */
typedef struct {
	int role;
	int db;
} yb_route_conn_limits_t;

static inline bool yb_route_is_superuser(od_route_t *route)
{
	int connlimit;
	bool superuser;

	if (route->yb_role_conn_limit == NULL)
		return false;
	yb_conn_limit_entry_load(route->yb_role_conn_limit, &connlimit,
				 &superuser);
	return superuser;
}

static inline int yb_conn_limit_load(yb_conn_limit_entry_t *entry)
{
	int limit;
	bool superuser;

	if (entry == NULL)
		return -1;
	yb_conn_limit_entry_load(entry, &limit, &superuser);
	return limit > 0 ? limit : -1;
}

static bool yb_route_conn_limits(od_route_t *route,
				 yb_route_conn_limits_t *limits)
{
	limits->role = -1;
	limits->db = -1;
	if (route->rule->pool->timeout == 0 || route->id.logical_rep ||
	    yb_route_is_superuser(route))
		return false;
	limits->role = yb_conn_limit_load(route->yb_role_conn_limit);
	limits->db = yb_conn_limit_load(route->yb_db_conn_limit);
	return limits->role > 0 || limits->db > 0;
}

/*
 * YB: Backends count wherever Postgres counts them; only routes a limit binds
 * get a share of it.
 */
typedef struct {
	uint32_t all_active;
	uint32_t db_active;
	uint32_t role_active;
	int db_in_use;
	int role_in_use;
} yb_route_usage_t;

/*
 * IMPORTANT: The caller must not hold any locks on any of the routes.
 */
static void yb_count_route_usage(od_router_t *router,
				 od_route_t *current_route,
				 yb_route_usage_t *usage)
{
	memset(usage, 0, sizeof(*usage));
	od_router_lock(router);

	od_route_pool_t *pool = &router->route_pool;
	od_list_t *i;
	od_list_foreach(&pool->list, i)
	{
		od_route_t *route;
		route = od_container_of(i, od_route_t, link);

		bool same_db = route->id.yb_db_oid == current_route->id.yb_db_oid;
		bool same_role =
			route->id.yb_user_oid == current_route->id.yb_user_oid;
		bool is_current =
			od_route_id_compare(&route->id, &current_route->id);

		od_route_lock(route);
		int servers = od_server_pool_total(&route->server_pool);
		/*
		 * The current route counts as active since we have an active
		 * request on it.
		 */
		bool active = is_current ||
			      servers + od_client_pool_total(
						&route->client_pool) > 0;
		od_route_unlock(route);

		if (same_db)
			usage->db_in_use += servers;
		if (same_role)
			usage->role_in_use += servers;

		/* Callers divide by these */
		if (!is_current && (!active || yb_is_route_invalid(route) ||
				    route->id.logical_rep))
			continue;
		usage->all_active++;
		/* The flag can flip after the caller read it */
		if (!is_current && yb_route_is_superuser(route))
			continue;
		if (same_db)
			usage->db_active++;
		if (same_role)
			usage->role_active++;
	}

	od_router_unlock(router);
}

/*
 * Return an idle server to close from a route different from the current route.
 * The route must be exceeding donor_quota and, for a filter OID >= 0, be in
 * that database or role.
 * Returns NULL if no such route is found.
 *
 * IMPORTANT: Must not hold a lock on any of the route before calling this
 * function to avoid deadlocks.
 *
 * IMPORTANT: If the route is found, the caller must unlock the route after
 * closing the idle server.
 */
static od_server_t *yb_get_idle_server_to_close(od_router_t *router,
					 od_route_t *current_route,
					 uint32_t donor_quota,
					 uint32_t recipient_quota,
					 uint32_t recipient_pool_size,
					 int db_oid, int user_oid)
{
	od_server_t *idle_server = NULL;
	od_instance_t *instance = router->global->instance;
	od_router_lock(router);

	od_route_pool_t *pool = &router->route_pool;
	od_list_t *i;
	od_list_foreach(&pool->list, i)
	{
		od_route_t *route;
		route = od_container_of(i, od_route_t, link);

		if (od_route_id_compare(&route->id, &current_route->id) ||
		    yb_is_route_invalid(route))
			continue;

		if ((db_oid >= 0 || user_oid >= 0) &&
		    (route->id.logical_rep ||
		     (db_oid >= 0 && route->id.yb_db_oid != db_oid) ||
		     (user_oid >= 0 && route->id.yb_user_oid != user_oid)))
			continue;

		od_route_lock(route);
		uint32_t route_yb_in_use =
			od_server_pool_total(&route->server_pool);
		if (route_yb_in_use > donor_quota) {
			/*
			 * YB: When the recipient route is at or over quota, only evict
			 * from a donor route that has at least two more connections than
			 * the recipient, so donating one slot never makes the recipient
			 * overshoot the donor.
			 */
			bool donor_is_up_by_two = route_yb_in_use > recipient_pool_size + 1;
			bool recipient_is_under_quota = recipient_pool_size < recipient_quota;
			if (recipient_is_under_quota || donor_is_up_by_two) {
				idle_server = od_pg_server_pool_next(
					&route->server_pool, OD_SERVER_IDLE);

				/*
				 * Note the lack of od_route_unlock(route) in this case.
				 * The caller is responsible for unlocking the route once it is done
				 * shutting down this server.
				 */
				if (idle_server) {
					od_router_unlock(router);
					return idle_server;
				}
			}
		}
		od_route_unlock(route);
	}

	od_router_unlock(router);
	return NULL;
}

/*
 * YB: Backend slot claim/release helpers.
 *
 * These use a lockless atomic counter (yb_backends_in_use) on od_router_t to
 * enforce the yb_ysql_max_connections limit across all routes.
 */
bool yb_try_claim_backend_slot(od_router_t *router)
{
	od_instance_t *instance = router->global->instance;
	if (!instance->config.yb_enable_multi_route_pool)
		return true;
	uint32_t prev = od_atomic_u32_inc(&router->yb_backends_in_use);
	if (prev >= (uint32_t)instance->config.yb_ysql_max_connections) {
		od_atomic_u32_dec(&router->yb_backends_in_use);
		od_debug(&instance->logger, "yb-backend-slot", NULL, NULL,
			 "try_claim FAILED: prev=%u, max=%d, after_rollback=%u",
			 prev, instance->config.yb_ysql_max_connections,
			 od_atomic_u32_of(&router->yb_backends_in_use));
		return false;
	}
	od_debug(&instance->logger, "yb-backend-slot", NULL, NULL,
		 "try_claim OK: prev=%u, now=%u, max=%d", prev,
		 od_atomic_u32_of(&router->yb_backends_in_use),
		 instance->config.yb_ysql_max_connections);
	return true;
}

void yb_force_claim_backend_slot(od_router_t *router)
{
	od_instance_t *instance = router->global->instance;
	if (instance->config.yb_enable_multi_route_pool) {
		uint32_t prev = od_atomic_u32_inc(&router->yb_backends_in_use);
		od_debug(&instance->logger, "yb-backend-slot", NULL, NULL,
			 "claim (unconditional): prev=%u, now=%u", prev,
			 od_atomic_u32_of(&router->yb_backends_in_use));
	}
}

void yb_release_backend_slot(od_router_t *router)
{
	od_instance_t *instance = router->global->instance;
	if (instance->config.yb_enable_multi_route_pool) {
		uint32_t prev_use =
			od_atomic_u32_dec(&router->yb_backends_in_use);
		od_debug(&instance->logger, "yb-backend-slot", NULL, NULL,
			 "release: use prev=%u now=%u", prev_use,
			 od_atomic_u32_of(&router->yb_backends_in_use));
	}
}

/*
 * od_router_attach is a function used to attach a client object to a server object.
 * client_for_router represents the internal client used for
 * route matching and server attachment. On the other hand,
 * external_client represents the actual client connection
 * currently being processed by the worker thread.
 * Since it may take some time for the server (limited by pool size)
 * to become available, read events from external_client are unsubscribed
 * to prevent potential hangs. It's important to note that
 * during control connection creation, external_client and client_for_router
 * will be different, while in all other scenarios, they will be the same.
 */
od_router_status_t od_router_attach(od_router_t *router,
				    od_client_t *client_for_router,
				    bool wait_for_idle,
				    od_client_t *external_client)
{
	(void)router;
	od_route_t *route = client_for_router->route;
	assert(route != NULL);
	od_instance_t *instance = router->global->instance;

	struct timespec start_time, end_time;
	long long time_taken_to_attach_server_ns;

	clock_gettime(CLOCK_MONOTONIC, &start_time);

	od_route_lock(route);

	/* enqueue client (pending -> queue) */
	od_client_pool_set(&route->client_pool, client_for_router,
			   OD_CLIENT_QUEUE);

	/* get client server from route server pool */
	bool restart_read = false;
	od_server_t *server;
	int busyloop_sleep = 0;
	int busyloop_retry = 0;
	bool yb_slot_claimed = false;

	const char *is_warmup_needed_flag = getenv("YB_YSQL_CONN_MGR_DOWARMUP_ALL_POOLS_MODE");
	bool is_warmup_needed = false;
	bool random_allot = false;

	is_warmup_needed = is_warmup_needed_flag != NULL && strcmp(is_warmup_needed_flag, "none") != 0;
	random_allot = is_warmup_needed && strcmp(is_warmup_needed_flag, "random") == 0;

	od_debug(&instance->logger, "router-attach", client_for_router, NULL,
		 "client_for_router logical client version = %" PRId64,
		 client_for_router->yb_logical_client_version);

	for (;;) {
		client_for_router->yb_conn_limit_wait = YB_CONN_LIMIT_WAIT_NONE;
		if (route->status == YB_ROUTE_INACTIVE) {
			od_route_unlock(route);
			return OD_ROUTER_ERROR;
		}

		/*
		 * YB: In YB_GUC_ADOPTION_CONNECTION_STATIC mode with an outdated client version,
		 * we cannot spawn new connections (they would get the latest version). Instead,
		 * we must wait for an existing backend with the matching version to become idle.
		 */
		bool yb_spawn_new_connection_if_needed = true;

		/*
		 * YB: Do version matching if required, and don't do it for internal clients
		 * (used for authentication) since LCV doesn't make sense for them
		 */
		if (instance->config.yb_alter_guc_adoption_strategy !=
			    YB_GUC_ADOPTION_FLUCTUATING &&
		    client_for_router->type == OD_POOL_CLIENT_EXTERNAL) {
			/* Mirroring the logic used in warmup mode branch */
			enum yb_idle_selection_mode selection_mode =
				YB_IDLE_SELECT_FIRST;
			if (is_warmup_needed)
				selection_mode = random_allot ?
							 YB_IDLE_SELECT_RANDOM :
							 YB_IDLE_SELECT_LAST;

			int64_t max_logical_client_version = od_atomic_u64_of(
				&router->yb_max_logical_client_version);

			server = yb_od_server_pool_idle_version_matching(
				&route->server_pool,
				client_for_router->yb_logical_client_version,
				max_logical_client_version,
				instance->config.yb_alter_guc_adoption_strategy,
				selection_mode, is_warmup_needed);

			/*
			 * We can't warmup if we're using connection_static strategy and the global
			 * LCV has progressed beyond the one needed by this client
			 */
			bool yb_should_warmup =
				is_warmup_needed &&
				od_server_pool_total(&route->server_pool) <
					route->rule->min_pool_size;
			if (instance->config.yb_alter_guc_adoption_strategy ==
				    YB_GUC_ADOPTION_CONNECTION_STATIC &&
			    max_logical_client_version >
				    client_for_router->yb_logical_client_version)
				yb_should_warmup = false;

			if (server && !yb_should_warmup)
				goto attach;

			/*
			 * Either we didn't find an idle server or we need to warmup. In the first
			 * case, we need to do the check and it is redundant in the second case
			 */
			if (instance->config.yb_alter_guc_adoption_strategy ==
				    YB_GUC_ADOPTION_CONNECTION_STATIC &&
			    max_logical_client_version >
				    client_for_router
					    ->yb_logical_client_version) {
				/*
				 * We can't spawn a new connection, but wait if there
				 * are active servers which have the same version
				 */
				yb_spawn_new_connection_if_needed = false;
				if (!yb_od_server_pool_active_has_matching_version(
					    &route->server_pool,
					    client_for_router
						    ->yb_logical_client_version)) {
					od_debug(
						&instance->logger,
						"router-attach",
						client_for_router, NULL,
						"old logical client, need to disconnect: "
						"max_logical_client_version= %" PRId64
						", and version of client = %" PRId64,
						max_logical_client_version,
						client_for_router
							->yb_logical_client_version);
					od_route_unlock(route);
					return OD_ROUTER_ERROR;
				}
			}
		} else if (is_warmup_needed) {
			if (random_allot)
				server = yb_od_server_pool_idle_random(&route->server_pool);
			else /* round_robin allotment */
				server = yb_od_server_pool_idle_last(&route->server_pool);

			if (server &&
			    (od_server_pool_total(&route->server_pool) >=
			     route->rule->min_pool_size))
				goto attach;
		} else {
			server = od_pg_server_pool_next(&route->server_pool,
						OD_SERVER_IDLE);
			if (server)
				goto attach;
		}

		if (wait_for_idle) {
			/* special case, when we are interested only in an idle connection
			 * and do not want to start a new one */
			if (route->server_pool.count_active == 0) {
				od_route_unlock(route);
				return OD_ROUTER_ERROR_TIMEDOUT;
			}
		} else if (yb_spawn_new_connection_if_needed) {
			/* YB: Only come here if spawning a new connection is allowed */
			/* Maybe start new connection, if pool_size is zero */
			/* Maybe start new connection, if we still have capacity for it */
			int connections_in_pool =
				od_server_pool_total(&route->server_pool);
			int pool_size = route->rule->pool->size;
			uint32_t currently_routing =
				od_atomic_u32_of(&router->servers_routing);
			uint32_t max_routing = (uint32_t)route->rule->storage
						       ->server_max_routing;

			bool yb_is_slot_available = false;
			yb_route_conn_limits_t yb_limits = { -1, -1 };
			yb_route_usage_t yb_usage;
			bool yb_usage_counted = false;
			bool yb_db_full = false;
			bool yb_role_full = false;
			int yb_idle_before;

			// For replication connection, PG has a different pool from ysql connections.
			// Replication connections are not detached after txn is committed similar to sticky
			// connections.They are expired after logical replication connection is closed.
			// Therefore always allow it to spin up a new physical connection. And let
			// postgres take care of the limits on number of backend connections.
			if (route->id.logical_rep) {
				yb_is_slot_available = true;
			} else if (instance->config.yb_enable_multi_route_pool) {
				/*
				 * YB: A snapshot. A spawn that races past it is
				 * refused by Postgres, then waits only if this route
				 * has an active backend.
				 */
				if (yb_route_conn_limits(route, &yb_limits)) {
					yb_idle_before =
						route->server_pool.count_idle;
					od_route_unlock(route);
					yb_count_route_usage(router, route,
							     &yb_usage);
					od_route_lock(route);
					/* YB: A backend detached while unlocked */
					if (route->server_pool.count_idle >
					    yb_idle_before)
						continue;
					yb_usage_counted = true;
					yb_db_full = yb_limits.db > 0 &&
						     yb_usage.db_in_use >=
							     yb_limits.db;
					yb_role_full = yb_limits.role > 0 &&
						       yb_usage.role_in_use >=
							       yb_limits.role;
				}
				/* YB: Atomically claim a backend slot for the multi-route pool limit */
				if (!yb_db_full && !yb_role_full) {
					yb_is_slot_available =
						yb_try_claim_backend_slot(
							router);
					yb_slot_claimed = yb_is_slot_available;
				}
			} else {
				yb_is_slot_available = pool_size == 0 ||
					connections_in_pool < pool_size;
			}

			if (yb_is_slot_available) {
				if (od_should_not_spun_connection_yet(
					    connections_in_pool,
						// TODO(#25284): The existing control of ramping up of connections utilizes
						// the pool_size which isn't applicable in the multi route algorithm.
						// Consider an alternative.
						(instance->config.yb_enable_multi_route_pool) ? 0 : pool_size,
					    (int)currently_routing,
					    (int)max_routing)) {
					if (yb_slot_claimed) {
						yb_release_backend_slot(router);
						yb_slot_claimed = false;
					}
					// concurrent server connection in progress.
					od_route_unlock(route);
					machine_sleep(busyloop_sleep);
					busyloop_retry++;
					// TODO: support this opt in configure file
					if (busyloop_retry > MAX_BUZYLOOP_RETRY)
						busyloop_sleep = 1;
					od_route_lock(route);
					continue;
				} else {
					// We are allowed to spun new server connection
					break;
				}
			} else if (instance->config.yb_enable_multi_route_pool) {
				// We have reached ysql_max_connections limit or a role/database
				// limit. We need to close a physical connection before we can
				// start a new one.
				// Find a route which has more entries than its quota and
				// get a machine from it if possible. If found, we close that
				// machine, otherwise, we add ourselves to the pending count
				// and wait.

				// We need to unlock the route before we can call
				// yb_count_route_usage and yb_get_idle_server_to_close
				// functions.
				yb_idle_before = route->server_pool.count_idle;
				od_route_unlock(route);
				if (!yb_usage_counted)
					yb_count_route_usage(router, route,
							     &yb_usage);

				/* YB: The donor is held only to the full limit */
				uint32_t global_quota =
					(uint32_t)instance->config.yb_ysql_max_connections /
					yb_usage.all_active;
				uint32_t recipient_quota = global_quota;
				uint32_t donor_quota = global_quota;
				if (yb_limits.db > 0) {
					uint32_t quota_db =
						(uint32_t)yb_limits.db /
						yb_usage.db_active;
					if (quota_db < recipient_quota)
						recipient_quota = quota_db;
					if (yb_db_full)
						donor_quota = quota_db;
				}
				if (yb_limits.role > 0) {
					uint32_t quota_role =
						(uint32_t)yb_limits.role /
						yb_usage.role_active;
					if (quota_role < recipient_quota)
						recipient_quota = quota_role;
					if (yb_role_full)
						donor_quota = quota_role;
				}
				/*
				 * YB: A limit below the number of routes it binds
				 * floors the quota to 0, which would leave an empty
				 * route waiting beside idle backends.
				 */
				if (yb_usage_counted &&
				    connections_in_pool == 0 &&
				    recipient_quota == 0)
					recipient_quota = 1;

				/*
				 * YB: Superusers can take a database over its
				 * limit; a one-for-one steal then still gets 53300.
				 */
				bool yb_over_limit =
					(yb_db_full &&
					 yb_usage.db_in_use > yb_limits.db) ||
					(yb_role_full &&
					 yb_usage.role_in_use > yb_limits.role);
				/*
				 * YB: If both db and role limits are full, freeing
				 * one server won't help. Do nothing instead
				 */
				od_server_t *idle_server = NULL;
				if ((!yb_db_full || !yb_role_full) &&
				    !yb_over_limit)
					idle_server = yb_get_idle_server_to_close(
						router, route, donor_quota,
						recipient_quota,
						connections_in_pool,
						yb_db_full ?
							route->id.yb_db_oid :
							-1,
						yb_role_full ?
							route->id.yb_user_oid :
							-1);
				if (idle_server) {
					// Close the server and make space for ourselves.
					od_route_t *idle_route = idle_server->route;
					/*
					 * YB: Transfer slot from idle server to new server. To do
					 * this, we set `yb_slot_claimed` of the idle server to true
					 * so it doesn't decrement the global counter on exit and this
					 * slot is then taken to be transferred to the new server
					 */
					idle_server->yb_slot_claimed = false;
					yb_slot_claimed = true;

					/*
					 * Close the connection first so that we attempt to make a
					 * new connection only when PGPROC slot has been released
					 */
					od_backend_close_connection(idle_server);
					od_pg_server_pool_set(&idle_route->server_pool,
							      idle_server,
							      OD_SERVER_UNDEF);
					idle_server->route = NULL;
					od_backend_close(idle_server);
					od_route_unlock(idle_route);

					// We are allowed to spun new server connection now that we
					// have made space for ourselves.
					od_route_lock(route);
					break;
				}

				// No available idle servers. We have to wait.
				od_route_lock(route);
				if (route->server_pool.count_idle >
				    yb_idle_before)
					continue;
				/* YB: Postgres checks the role limit first */
				if (yb_role_full)
					client_for_router->yb_conn_limit_wait =
						YB_CONN_LIMIT_WAIT_ROLE;
				else if (yb_db_full)
					client_for_router->yb_conn_limit_wait =
						YB_CONN_LIMIT_WAIT_DB;
			}
		}

		/*
		 * unsubscribe from pending client read events during the time we wait
		 * for an available server
		 */
		restart_read = restart_read ||
			       (bool)od_io_read_active(&external_client->io);
		od_route_unlock(route);

		int rc = od_io_read_stop(&external_client->io);
		if (rc == -1)
			return OD_ROUTER_ERROR;

		/*
		 * Wait wakeup condition for pool_timeout milliseconds.
		 *
		 * The condition triggered when a server connection
		 * put into idle state by DETACH events.
		 */
		uint32_t timeout = route->rule->pool->timeout;
		if (timeout == 0)
			timeout = UINT32_MAX;
		rc = od_route_wait(route, timeout);
		if (rc == -1)
			return OD_ROUTER_ERROR_TIMEDOUT;

		od_route_lock(route);
	}

	/* YB: Unlock the route since we don't need the lock when allocating server */
	od_route_unlock(route);

	server = od_server_allocate(
		route->rule->pool->reserve_prepared_statement);
	if (server == NULL) {
		if (yb_slot_claimed) {
			yb_release_backend_slot(router);
			yb_slot_claimed = false;
		}
		return OD_ROUTER_ERROR;
	}
	od_id_generate(&server->id, "s");
	server->global = client_for_router->global;
	server->route = route;
	server->yb_slot_claimed = yb_slot_claimed;
	yb_slot_claimed = false;

	od_route_lock(route);

attach:
	od_pg_server_pool_set(&route->server_pool, server, OD_SERVER_ACTIVE);
	od_client_pool_set(&route->client_pool, client_for_router,
			   OD_CLIENT_ACTIVE);

	client_for_router->server = server;
	server->client = client_for_router;
	server->idle_time = 0;
	server->key_client = client_for_router->key;

	if (route->id.logical_rep) {
		/*
		 * Replication connections are never detached after txn is committed
		 * similar to sticky connections. Attach phase is called once for a
		 * replication connection. So only once the sticky count is incremented
		 * to reflect on stats. Control backends are however NOT marked as
		 * sticky, as they are either automatically closed after athentication
		 * (Auth Backend) or reset and reused for further authentication
		 * (Auth Passthrough).
		 */

		server->yb_replication_connection = true;
		if(!yb_is_control_pool(server->route)) {
			route->server_pool.yb_count_sticky++;
		}
	}

	od_route_unlock(route);

	/* attach server io to clients machine context */
	if (server->io.io) {
		od_io_attach(&server->io);
	}

	/* maybe restore read events subscription */
	if (restart_read)
		od_io_read_start(&external_client->io);

    // Record the end time
    clock_gettime(CLOCK_MONOTONIC, &end_time);

    // Calculate the time taken in nanoseconds
    time_taken_to_attach_server_ns =
	    (end_time.tv_sec - start_time.tv_sec) * 1000000000LL +
	    (end_time.tv_nsec - start_time.tv_nsec);
    od_stat_t *stats = &route->stats;
    od_atomic_u64_add(&stats->wait_time, time_taken_to_attach_server_ns);

	/*
	 * YB: Instead of number of transactions, count number of route/attach 
	 * attempts for conn mgr's control backends instead as these backends
	 * do not do any transactions. This allows populating avg_wait_time_ns.
	 */
	if (yb_od_streq(CONTROL_CONN_USER, sizeof(CONTROL_CONN_USER),
			client_for_router->startup.user.value,
			client_for_router->startup.user.value_len) &&
	    yb_od_streq(CONTROL_CONN_DB, sizeof(CONTROL_CONN_DB),
			client_for_router->startup.database.value,
			client_for_router->startup.database.value_len)) {
		od_atomic_u64_inc(&stats->count_tx);
	}

	return OD_ROUTER_OK;
}

void yb_signal_all_routes(od_router_t *router, od_route_t *detached_route,
    bool enable_multi_route_pool)
{
    if (!enable_multi_route_pool) {
        if (detached_route == NULL) {
            return;
        }
        od_route_lock(detached_route);
        int signal = detached_route->client_pool.count_queue > 0;
        if (signal) {
            od_route_signal(detached_route);
        }
		od_route_unlock(detached_route);
        return;
    }

    // TODO (#28097): It can be CPU intensive for large number of routes. As every time there is a
    // detach all other pool will try to attach if they are waiting for an server to attach.
    od_router_lock(router);

    od_route_pool_t *pool = &router->route_pool;
    od_list_t *i;
    od_list_foreach(&pool->list, i)
    {
        od_route_t *route = od_container_of(i, od_route_t, link);

        od_route_lock(route);
        int signal = route->client_pool.count_queue > 0;
        if (signal) {
            od_route_signal(route);
        }
        od_route_unlock(route);
    }

    od_router_unlock(router);
}

/*
 * YB: Wakes every client waiting for a backend to look at the connection
 * limits again. yb_signal_all_routes wakes one client per route, which matches
 * the one backend a detach frees, but a raised limit can admit several.
 */
void yb_wake_waiting_clients(od_router_t *router)
{
	od_list_t *i;

	od_router_lock(router);
	od_list_foreach(&router->route_pool.list, i)
	{
		od_route_t *route = od_container_of(i, od_route_t, link);

		od_route_lock(route);
		for (int n = route->client_pool.count_queue; n > 0; n--)
			od_route_signal(route);
		od_route_unlock(route);
	}
	od_router_unlock(router);
}

void od_router_detach(od_router_t *router, od_client_t *client)
{
	(void)router;
	od_route_t *route = client->route;
	od_instance_t *instance = router->global->instance;
	bool is_parse_queue_empty = true;
	assert(route != NULL);

	/* detach from current machine event loop */
	od_server_t *server = client->server;

	/* YB: Check that we actually have a valid connection with the server 
	 * before detaching. We can arrive here even when we don't have a 
	 * valid connection. For eg. when the external client times out waiting
	 * in the queue. 
	 */
	if (server->io.io != NULL)
		od_io_detach(&server->io);

	od_route_lock(route);

	client->server = NULL;
	server->client = NULL;
	if (route->rule->pool->reserve_prepared_statement) {
		if (!yb_od_parse_queue_empty(&server->parse_queue)) {
			int pq_count = yb_od_parse_queue_count(&server->parse_queue);
			/*
			 * Invariant: by the time the client detaches from this
			 * server, every Parse/Bind/Describe issued in the
			 * extended-query protocol should have been paired with
			 * a Sync that drained the queue.  If we still have
			 * entries here, yb_drain_parse_queue_till_sync failed to
			 * clear them, which means the server's prepared-statement
			 * state is now out of sync.  Don't return this server to
			 * the pool; close it so the next attach starts from a
			 * clean backend.
			 */
			od_error(&instance->logger, "router-detach", client,
				 server,
				 "parse queue not empty on detach: %d pending "
				 "entries; closing server connection to discard "
				 "partial extended-query state",
				 pq_count);
			is_parse_queue_empty = false;
		}
		/*
		 * Empty the parse queue irrespective queue being empty or not.
		 * This is to ensure no memory is held on to by the parse queue.
		 */
		yb_od_parse_queue_free(&server->parse_queue);
	}

	/*
	 * When the server detaches after completing a transaction,
	 * some queries are issued during the reset phase, which causes the
	 * unnamed prepared statement plan cache to be dropped.
     * As a result, it is necessary to remove the saved state
	 * on Connection Manager.
	 */
	memset(&server->yb_unnamed_prep_stmt_client_id, 0,
	       sizeof(server->yb_unnamed_prep_stmt_client_id));

	uint64_t now_us = machine_time_us();
	bool server_expired = now_us >= server->yb_expiry_time_us;
	if (server_expired)
		od_debug(
			&instance->logger, "router-detach", NULL, server,
			"server crossed expiry time, will be closed. time now = %" PRIu64
			", server expiry time = %" PRIu64,
			now_us, server->yb_expiry_time_us);

	/*
	 * Drop the server connection if:
	 * 	a. Server gets OFFLINE.
	 * 	b. Client connection had used a query which required the connection to be STICKY.
	 * 	   As of D26669, these queries are:
	 * 			a. Creating TEMP TABLES.
	 * 			b. Use of WITH HOLD CURSORS.
	 *  c. Client connection is a logical or physical replication connection
	 *     (but NOT a control connection).
	 *  d. It took too long to reset state on the server.
	 *  e. The current time exceeded server's expiry time
	 *  f. The parse queue is not empty on detach.
	 */
	if (od_likely(!server->offline) && !server->yb_sticky_connection &&
	    !server->reset_timeout && !server_expired && is_parse_queue_empty) {
		od_instance_t *instance = server->global->instance;
		if ((route->id.physical_rep || route->id.logical_rep) &&
		    (!yb_is_control_pool(route))) {
			od_debug(&instance->logger, "expire-replication", NULL,
				 server, "closing replication connection");
			server->route = NULL;
			od_backend_close_connection(server);
			od_pg_server_pool_set(&route->server_pool, server,
					      OD_SERVER_UNDEF);
			od_backend_close(server);
		} else {
			od_pg_server_pool_set(&route->server_pool, server,
					      OD_SERVER_IDLE);
		}
	} else {
		od_instance_t *instance = server->global->instance;
		od_debug(&instance->logger, "expire", NULL, server,
			 "closing obsolete server connection");
		server->route = NULL;
		od_backend_close_connection(server);
		od_pg_server_pool_set(&route->server_pool, server,
				      OD_SERVER_UNDEF);
		od_backend_close(server);
	}
	od_client_pool_set(&route->client_pool, client, OD_CLIENT_PENDING);

	od_route_unlock(route);

	/* notify waiters */
	yb_signal_all_routes(router, route, instance->config.yb_enable_multi_route_pool);
}

void od_router_close(od_router_t *router, od_client_t *client)
{
	od_instance_t *instance = router->global->instance;
	od_route_t *route = client->route;
	assert(route != NULL);

	od_server_t *server = client->server;

	/*
	 * YB: Mark the role's routes inactive if the role was dropped. The normal
	 * path is at RFQ but this is added as a fallback if the backend dies
	 * after sending the error but before sending RFQ.
	 */
	yb_apply_dropped_object(server);

	od_backend_close_connection(server);

	od_route_lock(route);

	od_client_pool_set(&route->client_pool, client, OD_CLIENT_PENDING);
	od_pg_server_pool_set(&route->server_pool, server, OD_SERVER_UNDEF);
	client->server = NULL;
	server->client = NULL;
	server->route = NULL;

	od_route_unlock(route);

	assert(server->io.io == NULL);
	od_server_free(server);

	/* notify waiters */
	yb_signal_all_routes(router, route,
			     instance->config.yb_enable_multi_route_pool);
}

static inline int od_router_cancel_cmp(od_server_t *server, void **argv)
{
	/* check that server is attached and has corresponding cancellation key */
	return (server->client != NULL) &&
	       kiwi_key_cmp(&server->key_client, argv[0]);
}

static inline int od_router_cancel_cb(od_route_t *route, void **argv)
{
	od_route_lock(route);

	od_server_t *server;
	server = od_server_pool_foreach(&route->server_pool, OD_SERVER_ACTIVE,
					od_router_cancel_cmp, argv);
	if (server) {
		od_router_cancel_t *cancel = argv[1];
		cancel->id = server->id;
		cancel->key = server->key;
		cancel->storage = od_rules_storage_copy(route->rule->storage);
		od_route_unlock(route);
		if (cancel->storage == NULL)
			return -1;
		return 1;
	}

	od_route_unlock(route);
	return 0;
}

od_router_status_t od_router_cancel(od_router_t *router, kiwi_key_t *key,
				    od_router_cancel_t *cancel)
{
	/* match server by client forged key */
	void *argv[] = { key, cancel };
	int rc;
	rc = od_router_foreach(router, od_router_cancel_cb, argv);
	if (rc <= 0)
		return OD_ROUTER_ERROR_NOT_FOUND;
	return OD_ROUTER_OK;
}

static inline int od_router_kill_cb(od_route_t *route, void **argv)
{
	od_route_lock(route);
	od_route_kill_client(route, argv[0]);
	od_route_unlock(route);
	return 0;
}

void od_router_kill(od_router_t *router, od_id_t *id)
{
	void *argv[] = { id };
	od_router_foreach(router, od_router_kill_cb, argv);
}
