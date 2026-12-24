#ifndef OID_CLEANUP_H
#define OID_CLEANUP_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sources/instance.h"

#include <kiwi.h>
#include <argp.h>

#define YB_CTRL_CONN_OID 0
#define ROUTE_INVALID_DB_OID 1
#define ROUTE_INVALID_ROLE_OID 2
#define YB_ROUTE_INVALID 1

enum yb_oid_status { YB_OID_ACTIVE, YB_OID_DROPPED };
enum yb_oid_object { YB_USER, YB_DATABASE };
enum yb_dropped_object_kind { YB_DROPPED_ROLE = 'u' };

typedef struct {
	volatile int name_len;
	int oid;
	volatile int status;

	/* max user/db name len is 64 in yb */
	volatile char name[64];
} yb_oid_entry_t;

extern int yb_handle_oid_pkt_server(od_instance_t *instance,
				    od_server_t *server, machine_msg_t *msg);

extern int yb_resolve_oid_status(const int obj_type, od_global_t *global, yb_oid_entry_t *entry,
				od_server_t *server);

extern int yb_is_route_invalid(void *route);

extern int yb_handle_oid_pkt_client(od_instance_t *instance,
				    od_client_t *client, machine_msg_t *msg);

extern int yb_handle_altered_conn_limit_pkt(od_server_t *server, char *data,
					    uint32_t size);

extern int yb_handle_object_dropped_pkt(od_server_t *server, char *data,
					uint32_t size);

extern void yb_apply_dropped_object(od_server_t *server);

/*
 * A role's or database's connection limit, keyed by (kind, oid). Only routes
 * hold references; the entry is freed with the last route holding it.
 *
 * kind, oid, refs and link are guarded by the router's yb_conn_limit_lock.
 * value is read and written atomically, so a holder of a route's reference
 * can use it without the lock: the entry outlives the route's reference.
 */
typedef struct yb_conn_limit_entry {
	char kind;
	uint32_t oid;
	/*
	 * The limit in the low 32 bits, the superuser flag in bit 32. Kept as
	 * one value so that a reader never pairs a new limit with an old flag.
	 * The flag is only set for roles, since Postgres doesn't apply the
	 * limits to superusers.
	 */
	uint64_t value;
	int refs;
	od_list_t link;
} yb_conn_limit_entry_t;

static inline uint64_t yb_conn_limit_pack(int connlimit, bool superuser)
{
	return (uint64_t)(uint32_t)connlimit | ((uint64_t)superuser << 32);
}

static inline void yb_conn_limit_entry_load(yb_conn_limit_entry_t *entry,
					    int *connlimit, bool *superuser)
{
	uint64_t value = __atomic_load_n(&entry->value, __ATOMIC_SEQ_CST);

	*connlimit = (int)(uint32_t)value;
	*superuser = (value >> 32) != 0;
}

struct od_router;

extern yb_conn_limit_entry_t *yb_conn_limit_entry_ref(struct od_router *router,
						      char kind, uint32_t oid);

extern void yb_conn_limit_entries_unref(struct od_router *router,
					yb_conn_limit_entry_t **role,
					yb_conn_limit_entry_t **db);

extern void yb_update_conn_limits(struct od_router *router,
				  yb_conn_limit_entry_t *role_entry,
				  yb_conn_limit_entry_t *db_entry,
				  const yb_conn_limit_value_t *role,
				  const yb_conn_limit_value_t *db);

extern void yb_conn_limit_entries_stat(struct od_router *router,
				       od_instance_t *instance);

#endif
