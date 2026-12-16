/* ----------
 * yb_ysql_conn_mgr_helper.h
 *
 * Utilities for Ysql Connection Manager/Yugabyte (Postgres layer) integration
 * that have to be defined on the PostgreSQL side.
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
 * src/include/yb_ysql_conn_mgr_helper.h
 * ----------
 */
#include "postgres.h"

#include <ctype.h>
#include <float.h>

#include "miscadmin.h"

#pragma once

/*
 * `yb_is_auth_backend` is used to identify if the backend is spawned just for
 * authentication purposes.
 */
extern bool yb_is_auth_backend;

/*
 * `yb_is_client_ysqlconnmgr` is used to identify that the current connection is
 * created by a Ysql Connection Manager.
 */
extern bool yb_is_client_ysqlconnmgr;

/*
 * `yb_is_parallel_worker` is used to identify that whether background worker is
 * of parallel worker type.
*/
extern bool yb_is_parallel_worker;

/*
 * YB: GUC storage variables for CM logical-client metadata (defined in guc.c).
 */
extern char *yb_ycm_internal_client_addr;
extern int	yb_ycm_internal_client_port;
extern char *yb_conn_mgr_client_hostname;

/* TODO (janand): Write a function to read/change yb_logical_client_shmem_key */
extern int	yb_logical_client_shmem_key;

/*
 * `ysql_conn_mgr_sticky_object_count` is the count of the database objects
 * that require a sticky connection.
 */
extern int	ysql_conn_mgr_sticky_object_count;

/*
 * `yb_ysql_conn_mgr_sticky_guc` is used to denote stickiness of a connection
 * due to the setting of GUC variables that cannot be directly supported
 * by Connection Manager.
 */
extern bool yb_ysql_conn_mgr_sticky_guc;

/*
 * `yb_ysql_conn_mgr_sticky_locks` permanently latches a connection as sticky.
 * It is set by the replication slot lock, and by session-level advisory locks
 * when yb_conn_mgr_advisory_lock_permanent_sticky is on (on acquire, or on
 * reload while locks are held). It is never cleared once set.
 */
extern bool yb_ysql_conn_mgr_sticky_locks;

/*
 * `yb_ysql_conn_mgr_sticky_lock_count` is the number of session-level
 * advisory locks currently held. The connection is sticky while it is
 * non-zero.
 */
extern int	yb_ysql_conn_mgr_sticky_lock_count;

extern bool yb_conn_mgr_advisory_lock_permanent_sticky;

/*
 * `yb_ysql_conn_mgr_sticky_nontxn_object` denotes whether the session created
 * state that a rollback does not undo. It is never cleared once set.
 */
extern bool yb_ysql_conn_mgr_sticky_nontxn_object;

extern bool yb_ysql_conn_mgr_sticky_prepare;

extern bool yb_ysql_conn_mgr_sticky_listen;

extern bool yb_ysql_conn_mgr_sticky_replication_origin;

extern bool yb_ysql_conn_mgr_sticky_cursor;

extern bool yb_conn_mgr_replication_origin_permanent_sticky;

extern bool yb_conn_mgr_prepare_permanent_sticky;

extern bool yb_conn_mgr_listen_permanent_sticky;

extern bool yb_conn_mgr_cursor_permanent_sticky;

/*
 * The "local" component of Logical Client Version. It is only incremented
 * on SIGHUPs to handle changes to PGC_BACKEND GUC variables
 */
extern uint64_t yb_conn_mgr_sighup_logical_client_version;

/*
 * Helper variable which is used so that we increment
 * `yb_conn_mgr_sighup_logical_client_version` exactly once on a config update
 * even in the presence of multiple PGC_BACKEND variables that are updated
 */
extern bool yb_conn_mgr_sighup_had_backend_guc_change;

/*
 * Set to true when this PG backend receives its first Auth Passthrough ("AP")
 * Request packet (header type 'A'), identifying it as a CM control backend for
 * the auth-passthrough flow. Backend type cannot be changed to or from control
 * backend. Thus this flag is never unset, once set.
 */
 extern bool yb_conn_mgr_is_auth_passthrough_backend;

/*
 * Address and port of the logical client currently attached to this backend,
 * forwarded by Ysql Connection Manager. "" and -1 when not set.
 */
extern char *yb_ycm_internal_client_addr;
extern int	yb_ycm_internal_client_port;

/*
 * Check whether the connection is made from Ysql Connection Manager.
 */
extern bool YbIsClientYsqlConnMgr();

/*
 * Check whether Ysql Connection Manager has forwarded the logical client's
 * address, i.e. whether yb_ycm_internal_client_addr/port replace MyProcPort.
 */
extern bool YbHasConnMgrLogicalClientAddr(void);

/*
 * TLS details of the connection that the logical client currently attached to
 * this backend has with Ysql Connection Manager, forwarded by the connection
 * manager. "" and 0 when not set. The distinguished names are base64 encoded;
 * read the decoded values with YbGetConnMgrClientSslStatus().
 */
extern int	yb_ycm_internal_client_ssl_bits;
extern char *yb_ycm_internal_client_ssl_cipher;
extern char *yb_ycm_internal_client_ssl_client_dn;
extern char *yb_ycm_internal_client_ssl_client_serial;
extern char *yb_ycm_internal_client_ssl_issuer_dn;
extern char *yb_ycm_internal_client_ssl_version;

/*
 * The same details, as pg_stat_ssl reports them. Meant to be used in place of
 * MyProcPort when YbIsClientYsqlConnMgr(): this backend's own connection is
 * the connection manager's Unix socket, which never uses SSL.
 */
struct PgBackendSSLStatus;
extern const struct PgBackendSSLStatus *YbGetConnMgrClientSslStatus(void);

/*
 * Whether the logical client's connection uses SSL, and whether the logical
 * client presented a certificate on it.
 */
extern bool YbConnMgrClientSslInUse(void);
extern bool YbConnMgrClientCertPresent(void);

/*
 * Set the GUCs with the logical client's certificate details from the
 * certificate in port, in the backend that authenticates the client on the
 * connection manager's behalf.
 */
extern void YbSetConnMgrClientCertGucs(struct Port *port);

/*
 * Add/update the changed session parameters in the shared memory.
 */
extern void YbUpdateSharedMemory();

/*
 * Clean the local list of names of changed session parameters.
 */
extern void YbCleanChangedSessionParameters();

/*
 * Add a name of session parameter to list of changed session parameters.
 */
extern void YbAddToChangedSessionParametersList(const char *parameter_name);

/*
 * Process the `SET SESSION PARAMETER` packet.
 * NOTE: Input `yb_client_id` can not be 0.
 * If yb_client_id < 0 then delete the associated shared memory segment.
 * else load the context of the associated client from the shared memory.
 */
extern void YbHandleSetSessionParam(int yb_client_id);

/*
 * Create the shared memory segment and send the shmem key to the client
 * connection as a HINT.
 *
 * NOTE: This function is only to be called during the authentication of a
 *       logical connection via the YSQL Connection Manager.
 * The authentication can happen via the `AUTHENTICATION PASSTHROUGH REQUEST`
 * packet or the lightweight authentication backend.
 *
 * Sets *database_oid to the logical client's database when it returns 0.
 */
extern int  YbCreateClientId(Oid *database_oid);
extern void YbCreateClientIdWithDatabaseOid(Oid database_oid);
extern void YbAuthPassthroughSetupLogicalClient(void);

extern void YbSetUserContext(const Oid roleid, const bool is_superuser, const char *rname);

extern bool yb_is_client_ysqlconnmgr_check_hook(bool *newval, void **extra,
												GucSource source);

extern void YbSendFatalForLogicalConnectionPacket();

extern void YbSendConnMgrObjectDropped(char kind, Oid oid);

extern bool YbGetNumYsqlConnMgrConnections(const Oid db_oid,
										   const Oid user_oid,
										   uint32_t *num_logical_conn,
										   uint32_t *num_physical_conn);

extern void yb_is_client_ysqlconnmgr_assign_hook(bool newval, void *extra);

extern void YbSendParameterStatusForConnectionManager(const char *name, const char *value);

extern int YbAuthFailedErrorLevel(const bool auth_passthrough);

/*
 * Check whether an Auth Passthrough authentication is in progress.
 * Usually expects MyProcPort as the passed arg in Auth Passthrough code flow.
 * Only returns true if all of the following are true:
 * 1) Connection Manager is active
 * 2) `port` is initialized
 * 3) `port->yb_is_auth_passthrough_req` is `true` (authentication is in
 *    progress)
 */
extern bool YbIsAuthPassthroughInProgress(struct Port *port);

extern bool YbIsConnMgrReservedStartupParameter(const char *name);
