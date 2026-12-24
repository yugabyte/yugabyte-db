/*-------------------------------------------------------------------------
 *
 * yb_oid_entry.c
 * Utilities for Ysql Connection Manager/Yugabyte (Postgres layer) integration
 * that have to be defined on the Ysql Connection Manager (Odyssey) side.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not
 * use this file except in compliance with the License.  You may obtain a copy
 * of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 * IDENTIFICATION
 *	  sources/yb_oid_entry.c
 *
 *-------------------------------------------------------------------------
 */

#include <kiwi.h>
#include <machinarium.h>
#include <odyssey.h>
#include <pthread.h>
#include "yb_oid_entry.h"

/* TODO(janand): GH#21436 Use hash map instead of list */
#define YB_INVALID_OID_IN_PKT 0

static inline void set_oid_obj_name(yb_oid_entry_t *entry, const char *name)
{
	assert(entry != NULL);

	strcpy((char *)entry->name, name);
	entry->name_len = strlen(name);
}

static inline char *parse_single_col_data_row_pkt(machine_msg_t *msg)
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
	uint32_t lag_len;
	rc = kiwi_read32(&lag_len, &pos, &pos_size);
	if (kiwi_unlikely(rc == -1)) {
		goto error;
	}

	/* user/db name */
	return pos;

error:
	return NULL;
}

static inline int update_oid_entry_from_backend(const int obj_type,
						   od_instance_t *instance,
					       od_server_t *server,
					       yb_oid_entry_t *entry)
{
	char query[240];
	if (obj_type == YB_DATABASE)
		sprintf(query,
			"SELECT datname AS db_name FROM pg_database WHERE oid IN (%d)",
			entry->oid);
	else if (obj_type == YB_USER)
		sprintf(query,
			"SELECT rolname AS user_name FROM pg_roles WHERE oid IN (%d)",
			entry->oid);

	machine_msg_t *msg = od_query_do(server, "auth query", query, NULL);
	if (msg == NULL) {
		/* od_query_do handles if msg is NULL due to errors */
		entry->status = YB_OID_DROPPED;
		return 0;
	}

	char *value = parse_single_col_data_row_pkt(msg);
	if (value == NULL) {
		/* i.e. user/db is dropped */
		entry->status = YB_OID_DROPPED;
	} else {
		set_oid_obj_name(entry, value);
	}

	machine_msg_free(msg);
	return 0;
}

static inline int update_oid_entry_via_ctrl_conn(const int obj_type, 
						od_global_t *global,
						yb_oid_entry_t *entry)
{
	od_instance_t *instance = global->instance;
	od_router_t *router = global->router;

	/* internal client */
	od_client_t *control_conn_client;
	control_conn_client =
		od_client_allocate_internal(global, "control connection");
	if (control_conn_client == NULL) {
		od_error(
			&instance->logger, "control connection",
			control_conn_client, NULL,
			"failed to allocate internal client for the control connection");
		goto failed_to_acquire_control_connection;
	}

#ifndef YB_GUC_SUPPORT_VIA_SHMEM
	yb_kiwi_var_set(&control_conn_client->startup.user,
			"control_connection_user", 24);

	yb_kiwi_var_set(&control_conn_client->startup.database,
			"control_connection_db", 22);
#else
	/* set control connection route user and database */
	kiwi_var_set(&control_conn_client->startup.user, KIWI_VAR_UNDEF,
		     "control_connection_user", 24);
	kiwi_var_set(&control_conn_client->startup.database, KIWI_VAR_UNDEF,
		     "control_connection_db", 22);
#endif

	/* route */
	od_router_status_t status;
	status = od_router_route(router, control_conn_client);
	if (status != OD_ROUTER_OK) {
		od_error(
			&instance->logger, "control connection query",
			control_conn_client, NULL,
			"failed to route internal client for control connection: %s",
			od_router_status_to_str(status));
		od_client_free_extended(control_conn_client);
		goto failed_to_acquire_control_connection;
	}

	/* attach */
	status = od_router_attach(router, control_conn_client, false,
				  control_conn_client);
	if (status != OD_ROUTER_OK) {
		od_error(
			&instance->logger, "control connection",
			control_conn_client, NULL,
			"failed to attach internal client for control connection to route: %s",
			od_router_status_to_str(status));
		od_router_unroute(router, control_conn_client);
		od_client_free_extended(control_conn_client);
		goto failed_to_acquire_control_connection;
	}

	od_server_t *server;
	server = control_conn_client->server;

	od_debug(&instance->logger, "control connection", control_conn_client,
		 server, "attached to server %s%.*s", server->id.id_prefix,
		 (int)sizeof(server->id.id), server->id.id);

	/* connect to server, if necessary */
	int rc;
	if (server->io.io == NULL) {
		rc = od_backend_connect(server, "control connection", NULL,
					control_conn_client);
		if (rc == NOT_OK_RESPONSE) {
			od_error(&instance->logger, "control connection",
				 control_conn_client, server,
				 "failed to acquire backend connection: %s",
				 od_io_error(&server->io));
			od_router_close(router, control_conn_client);
			od_router_unroute(router, control_conn_client);
			od_client_free_extended(control_conn_client);
			goto failed_to_acquire_control_connection;
		}
	}

	rc = update_oid_entry_from_backend(obj_type, instance, server, entry);

	/*
	 * close the backend connection as we don't want to reuse machines in
	 * this pool if auth-backend is enabled.
	 */
	if (instance->config.yb_use_auth_backend)
		server->offline = true;
	od_router_detach(router, control_conn_client);
	od_router_unroute(router, control_conn_client);
	od_client_free_extended(control_conn_client);

	if (rc == -1)
		return -1;

	return OK_RESPONSE;

failed_to_acquire_control_connection:
	return NOT_OK_RESPONSE;
}

/*
 * Currently below code never executes. And it's dependent upon yb_oid_entry_t which is no longer
 * been used (DB-15614). Make sure to update the below code before using it according to current
 * implementation of handling OIDs.
*/
int yb_resolve_oid_status(const int obj_type, od_global_t *global, yb_oid_entry_t *entry,
			 od_server_t *server)
{
	if (server == NULL) {
		return update_oid_entry_via_ctrl_conn(obj_type, global, entry);
	} else {
		return update_oid_entry_from_backend(obj_type, global->instance, server, entry);
	}
}

/* Return the status of the route whether it's valid or not */
int yb_is_route_invalid(void *route)
{
	return ((od_route_t *)route)->status == YB_ROUTE_INACTIVE ? YB_ROUTE_INVALID : 0;
}

static yb_conn_limit_entry_t *
yb_conn_limit_entry_find_locked(od_router_t *router, char kind, uint32_t oid)
{
	od_list_t *i;
	od_list_foreach(&router->yb_conn_limit_entries, i)
	{
		yb_conn_limit_entry_t *entry =
			od_container_of(i, yb_conn_limit_entry_t, link);
		if (entry->kind == kind && entry->oid == oid)
			return entry;
	}
	return NULL;
}

static yb_conn_limit_entry_t *
yb_conn_limit_entry_ref_locked(od_router_t *router, char kind, uint32_t oid)
{
	yb_conn_limit_entry_t *entry =
		yb_conn_limit_entry_find_locked(router, kind, oid);
	if (entry != NULL) {
		entry->refs++;
		return entry;
	}

	entry = calloc(1, sizeof(*entry));
	if (entry == NULL)
		return NULL;
	entry->kind = kind;
	entry->oid = oid;
	entry->value = yb_conn_limit_pack(YB_CONN_LIMIT_UNKNOWN, false);
	entry->refs = 1;
	od_list_init(&entry->link);
	od_list_append(&router->yb_conn_limit_entries, &entry->link);
	return entry;
}

static void yb_conn_limit_entry_unref_locked(yb_conn_limit_entry_t *entry)
{
	if (entry == NULL || --entry->refs > 0)
		return;
	od_list_unlink(&entry->link);
	free(entry);
}

yb_conn_limit_entry_t *yb_conn_limit_entry_ref(od_router_t *router, char kind,
					       uint32_t oid)
{
	pthread_mutex_lock(&router->yb_conn_limit_lock);
	yb_conn_limit_entry_t *entry =
		yb_conn_limit_entry_ref_locked(router, kind, oid);
	pthread_mutex_unlock(&router->yb_conn_limit_lock);
	return entry;
}

void yb_conn_limit_entries_unref(od_router_t *router,
				 yb_conn_limit_entry_t **role,
				 yb_conn_limit_entry_t **db)
{
	if (*role == NULL && *db == NULL)
		return;
	pthread_mutex_lock(&router->yb_conn_limit_lock);
	yb_conn_limit_entry_unref_locked(*role);
	yb_conn_limit_entry_unref_locked(*db);
	pthread_mutex_unlock(&router->yb_conn_limit_lock);
	*role = NULL;
	*db = NULL;
}

/* Reads the fields after the OID, from where read_oid_pkt stopped. */
static int yb_read_conn_limit_pkt(char *pos, uint32_t pos_size, uint32_t oid,
				  yb_conn_limit_value_t *value)
{
	uint32_t connlimit;
	char superuser;

	if (kiwi_read32(&connlimit, &pos, &pos_size) == -1 ||
	    kiwi_read8(&superuser, &pos, &pos_size) == -1)
		return -1;

	value->oid = oid;
	value->connlimit = (int)connlimit;
	value->superuser = superuser != 0;
	return 0;
}

/*
 * Updates the entry only if a route holds it. Limits learned at login are
 * applied when the client is routed or refused, so they can replace a newer
 * value from a backend start until the next login or backend start.
 *
 * held is an entry the caller's route holds, or NULL. When it is the entry
 * for value's OID, the value is written through it without the lock, since
 * the route's reference keeps it alive. Otherwise (no route, a control
 * backend, or a role or database recreated with a new OID) the list is
 * searched under the lock.
 */
static void yb_update_conn_limit(od_router_t *router, char kind,
				 yb_conn_limit_entry_t *held,
				 const yb_conn_limit_value_t *value)
{
	if (value->connlimit == YB_CONN_LIMIT_UNKNOWN)
		return;

	uint64_t packed = yb_conn_limit_pack(value->connlimit, value->superuser);

	if (held != NULL && held->oid == value->oid) {
		__atomic_store_n(&held->value, packed, __ATOMIC_SEQ_CST);
		return;
	}

	pthread_mutex_lock(&router->yb_conn_limit_lock);
	yb_conn_limit_entry_t *entry =
		yb_conn_limit_entry_find_locked(router, kind, value->oid);
	if (entry != NULL)
		__atomic_store_n(&entry->value, packed, __ATOMIC_SEQ_CST);
	pthread_mutex_unlock(&router->yb_conn_limit_lock);
}

void yb_update_conn_limits(od_router_t *router,
			   yb_conn_limit_entry_t *role_entry,
			   yb_conn_limit_entry_t *db_entry,
			   const yb_conn_limit_value_t *role,
			   const yb_conn_limit_value_t *db)
{
	yb_update_conn_limit(router, YB_OID_PKT_ROLE_CONN_LIMIT, role_entry,
			     role);
	yb_update_conn_limit(router, YB_OID_PKT_DB_CONN_LIMIT, db_entry, db);
}

void yb_conn_limit_entries_stat(od_router_t *router, od_instance_t *instance)
{
	int max_pools = instance->config.yb_max_pools;
	int max_rows = YSQL_CONN_MGR_MAX_CONN_LIMIT_STATS(max_pools);
	struct YsqlConnMgrConnLimitStats *rows =
		YSQL_CONN_MGR_CONN_LIMIT_STATS(instance->yb_stats, max_pools);
	int n = 0;
	od_list_t *i;

	pthread_mutex_lock(&router->yb_conn_limit_lock);
	od_list_foreach(&router->yb_conn_limit_entries, i)
	{
		yb_conn_limit_entry_t *entry =
			od_container_of(i, yb_conn_limit_entry_t, link);
		int connlimit;
		bool superuser;

		yb_conn_limit_entry_load(entry, &connlimit, &superuser);
		if (connlimit == YB_CONN_LIMIT_UNKNOWN)
			continue;
		/*
		 * Each of at most max_pools routes holds one role and one
		 * database entry, so there are never more than max_rows. The
		 * break only keeps a release build inside the shared memory.
		 */
		assert(n < max_rows);
		if (n == max_rows)
			break;
		rows[n].is_role = entry->kind == YB_OID_PKT_ROLE_CONN_LIMIT;
		rows[n].oid = entry->oid;
		rows[n].connlimit = connlimit;
		rows[n].superuser = superuser;
		n++;
	}
	pthread_mutex_unlock(&router->yb_conn_limit_lock);

	if (n < max_rows)
		rows[n].oid = 0;
}

static int read_oid_pkt(char *data, uint32_t data_size, char *oid_type,
			uint32_t *oid_val, char **rest, uint32_t *rest_size)
{
	char *pos = data + 1;
	uint32_t pos_size = data_size - 1;

	/* size */
	uint32_t size;
	int rc;
	rc = kiwi_read32(&size, &pos, &pos_size);
	if (kiwi_unlikely(rc == -1))
		return -1;

	/* Oid type */
	rc = kiwi_read8(oid_type, &pos, &pos_size);
	if (rc == -1)
		return -1;

	/* Oid val */
	rc = kiwi_read32(oid_val, &pos, &pos_size);
	if (rc == -1)
		return -1;

	*rest = pos;
	*rest_size = pos_size;
	return 0;
}

int yb_handle_oid_pkt_server(od_instance_t *instance, od_server_t *server,
			     machine_msg_t *msg)
{
	char oid_type;
	uint32_t oid_val;
	int route_oid;
	int db_oid = -1;
	int user_oid = -1;
	char *rest;
	uint32_t rest_size;

	int rc = read_oid_pkt(machine_msg_data(msg), machine_msg_size(msg),
			      &oid_type, &oid_val, &rest, &rest_size);
	if (rc == -1)
		return -1;

	if (oid_type == YB_OID_PKT_ROLE_CONN_LIMIT ||
	    oid_type == YB_OID_PKT_DB_CONN_LIMIT) {
		yb_conn_limit_value_t value;
		if (yb_read_conn_limit_pkt(rest, rest_size, oid_val, &value) ==
		    -1)
			return -1;
		/*
		 * A pool backend's route holds the entries of its OIDs. A control
		 * backend's route holds none, so the entry is searched for.
		 */
		od_route_t *route = server->route;
		yb_conn_limit_entry_t *held = NULL;
		if (route != NULL)
			held = oid_type == YB_OID_PKT_ROLE_CONN_LIMIT ?
				       route->yb_role_conn_limit :
				       route->yb_db_conn_limit;
		yb_update_conn_limit(server->global->router, oid_type, held,
				     &value);
		return 0;
	}

	if (oid_type == YB_OID_PKT_DB_OID) {
		route_oid = ((od_route_t *)server->route)->id.yb_db_oid;
		db_oid = route_oid;
	} else if (oid_type == YB_OID_PKT_ROLE_OID) {
		route_oid = ((od_route_t *)server->route)->id.yb_user_oid;
		user_oid = route_oid;
	}

	/* database/user dropped just before sending oid packet */
	if (oid_val == YB_INVALID_OID_IN_PKT) {
		yb_mark_routes_inactive(server->global->router, db_oid, user_oid);
		return -1;
	}

	/* control connection */
	if (!route_oid)
		return 0;

	if (route_oid != (int)oid_val) {
		/* db/user has been recreated, mark original db/user as dropped */
		yb_mark_routes_inactive(server->global->router, db_oid, user_oid);
		return -1;
	}

	return 0;
}

/*
 * Handles a limit that Postgres reports while running a client's statements,
 * after an ALTER ... CONNECTION LIMIT commits. The role or database is usually
 * not the client's own, so its entry is searched for.
 */
int yb_handle_altered_conn_limit_pkt(od_server_t *server, char *data,
				     uint32_t size)
{
	od_router_t *router = server->global->router;
	char oid_type;
	uint32_t oid_val;
	char *rest;
	uint32_t rest_size;
	yb_conn_limit_value_t value;

	if (read_oid_pkt(data, size, &oid_type, &oid_val, &rest, &rest_size) ==
	    -1)
		return -1;
	if (oid_type != YB_OID_PKT_ROLE_CONN_LIMIT &&
	    oid_type != YB_OID_PKT_DB_CONN_LIMIT)
		return 0;
	if (yb_read_conn_limit_pkt(rest, rest_size, oid_val, &value) == -1)
		return -1;

	yb_update_conn_limit(router, oid_type, NULL, &value);
	yb_wake_waiting_clients(router);
	return 0;
}

int yb_handle_oid_pkt_client(od_instance_t *instance, od_client_t *client,
			     machine_msg_t *msg)
{
	char oid_type;
	uint32_t oid_val;
	char *rest;
	uint32_t rest_size;

	if (read_oid_pkt(machine_msg_data(msg), machine_msg_size(msg),
			 &oid_type, &oid_val, &rest, &rest_size) == -1)
		return -1;

	if (oid_type == YB_OID_PKT_ROLE_CONN_LIMIT ||
	    oid_type == YB_OID_PKT_DB_CONN_LIMIT) {
		yb_conn_limit_value_t value;
		if (yb_read_conn_limit_pkt(rest, rest_size, oid_val, &value) ==
		    -1)
			return -1;
		if (oid_type == YB_OID_PKT_ROLE_CONN_LIMIT)
			client->yb_role_conn_limit = value;
		else
			client->yb_db_conn_limit = value;
		return 0;
	}

	/* Do nothing for a logical connection failure */
	if (oid_val == YB_INVALID_OID_IN_PKT)
		return 0;

	if (oid_type == YB_OID_PKT_DB_OID) {
		client->yb_db_oid = oid_val;
	} else if (oid_type == YB_OID_PKT_ROLE_OID) {
		client->yb_user_oid = oid_val;
	}

	return 0;
}

/*
 * Read the YbObjectDropped packet and set related fields on server
 * object. Marking the routes inactive here would make the relay stop at
 * the next packet, so the ErrorResponse that follows would never reach
 * the client. So, that part is separated out in `yb_apply_dropped_object`
 * which is called at RFQ or when server disconnects, whichever's earlier.
 */
int yb_handle_object_dropped_pkt(od_server_t *server, char *data,
				 uint32_t size)
{
	char *pos = data + 1;
	uint32_t pos_size = size - 1;
	uint32_t len;
	char kind;
	uint32_t oid;

	if (kiwi_read32(&len, &pos, &pos_size) == -1 ||
	    kiwi_read8(&kind, &pos, &pos_size) == -1 ||
	    kiwi_read32(&oid, &pos, &pos_size) == -1)
		return -1;

	/* TODO(#33018): Mark routes of a dropped database inactive. */
	od_route_t *route = server->route;
	if (kind == YB_DROPPED_ROLE &&
	    (uint32_t)route->id.yb_user_oid == oid)
		server->yb_role_dropped = true;

	return 0;
}

void yb_apply_dropped_object(od_server_t *server)
{
	od_route_t *route = server->route;

	if (!server->yb_role_dropped)
		return;
	server->yb_role_dropped = false;

	yb_mark_routes_inactive(server->global->router, -1,
				route->id.yb_user_oid);
}
