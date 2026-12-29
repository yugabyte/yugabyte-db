/* ----------
 * yb_conn_mgr_protocol.h
 *
 * The private extension of the Postgres wire protocol spoken between YSQL
 * Connection Manager and the Postgres backends behind it.  Both sides include
 * this file, so it must stay self-contained: plain C, usable from C++, and no
 * Postgres or Odyssey headers.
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
 * src/yb_conn_mgr/protocol/yb_conn_mgr_protocol.h
 * ----------
 */

#ifndef YB_CONN_MGR_PROTOCOL_H
#define YB_CONN_MGR_PROTOCOL_H

/*
 * Request codes sent only by YSQL Connection Manager.  Backends reject them
 * from any other client.
 *
 * YbConnMgr_Parse shares its byte with PasswordMessage and friends.  They are
 * distinguished by the context in which the message is received.
 */
#define YbConnMgr_Parse 'p' /* acked by YbConnMgr_ParseComplete */
#define YbConnMgr_AuthPassthroughRequest 'A'
#define YbConnMgr_SetSessionParameter 's'
#define YbConnMgr_GucState 'G'
#define YbConnMgr_ResetGucDefaults 'g' /* RESET ALL, GUC defaults included */
#define YbConnMgr_ThrowError 'x'

/* Subtypes of YbConnMgr_GucState */
#define YbConnMgr_GucStateDefaults 'D' /* defaults from the startup packet */
#define YbConnMgr_GucStateSession 'S' /* values set in the session */

/* Subtypes of Close, in addition to the standard 'S' and 'P' */
#define YbConnMgr_CloseNoop 's' /* only return CloseComplete */
#define YbConnMgr_CloseForce 'F' /* drop without returning CloseComplete */

/*
 * Response codes sent only to YSQL Connection Manager, which must not forward
 * them to the client.  Parallel workers also send YbConnMgr_ObjectDropped to
 * their leader, which relays it.
 */
#define YbConnMgr_CloseCompletePrepStmtName '5'
#define YbConnMgr_ParseComplete '6'
#define YbConnMgr_ObjectDropped '7'
#define YbConnMgr_QueryAck '8'
#define YbConnMgr_FatalForLogicalConnection 'F'
#define YbConnMgr_OidDetails 'O'
#define YbConnMgr_SyncAck 'Y'
#define YbConnMgr_ParameterStatus 'r'

/*
 * Object kinds in YbConnMgr_OidDetails.  YbConnMgr_ObjectDropped carries only
 * YbConnMgr_ObjectRole today.
 */
#define YbConnMgr_ObjectDatabase 'd'
#define YbConnMgr_ObjectRole 'u'

/*
 * ReadyForQuery status for a backend that is idle, like 'I', but must stay
 * attached to its logical client.
 */
#define YbConnMgr_StatusIdleSticky 'i'

/* Values of the YB_YCM_LOGICAL_CONN_TYPE startup parameter */
#define YbConnMgr_LogicalConnEncrypted 'E'
#define YbConnMgr_LogicalConnUnencrypted 'U'
#define YbConnMgr_LogicalConnUnixSocket 'L' /* rejected by Postgres */

/* Bits of the flags field of the YbConnMgr_ParameterStatus packet */
#define YB_PARAM_STATUS_REPORT_ENABLED					(1 << 0)
#define YB_PARAM_STATUS_SOURCE_STARTUP					(1 << 1)
#define YB_PARAM_STATUS_USERSET_OR_SUSET_SOURCE_SESSION (1 << 2)
#define YB_PARAM_STATUS_DEFAULT_VAL_RESET				(1 << 3)
#define YB_PARAM_STATUS_SESSION_VAL_RESET				(1 << 4)
#define YB_PARAM_STATUS_SKIP_CHECK_ON_REPLAY			(1 << 5)

/* Name reported in YbConnMgr_ParameterStatus for the logical client version */
#define YB_LOGICAL_CLIENT_VERSION_STR "yb_logical_client_version"

/* Values of the type field of the YbConnMgr_Parse packet */
typedef enum YbParseType
{
	YB_PARSE_NORMAL,		 /* only used for unnamed prep stmts */
	YB_PARSE_FORCE,			 /* used for both named & unnamed prep stmts */
	YB_PARSE_REDEPLOY,		 /* only used for named prep stmts */
	YB_UNNAMED_PARSE_FAILED, /* only used in YbConnMgr_ParseComplete */
} YbParseType;

/*
 * Startup parameters in this namespace are set by YSQL Connection Manager.
 * External clients connecting through the connection manager must not be
 * allowed to provide them.
 */
#define YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "yb_ycm_internal_"

#define YB_YCM_USE_TSERVER_KEY_AUTH \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "use_tserver_key_auth"
#define YB_YCM_IS_CLIENT_YSQLCONNMGR \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "is_client_ysqlconnmgr"
#define YB_YCM_AUTHONLY \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "authonly"
#define YB_YCM_IS_CONTROL_CONN \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "is_control_conn"
#define YB_YCM_AUTH_REMOTE_HOST \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "auth_remote_host"
#define YB_YCM_LOGICAL_CONN_TYPE \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "logical_conn_type"

/*
 * YB: These GUCs are written by YSQL Connection Manager on every logical
 * client attach, to update pg_stat_activity with the logical client's
 * address/port.
 */
#define YB_YCM_CLIENT_ADDR \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "client_addr"
#define YB_YCM_CLIENT_PORT \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "client_port"

/*
 * YB: Address and port of the YSQL Connection Manager socket that accepted the
 * logical client, sent the same way as the client's address and port, for
 * inet_server_addr() and inet_server_port().
 */
#define YB_YCM_SERVER_ADDR \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "server_addr"
#define YB_YCM_SERVER_PORT \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "server_port"

/* YB: Startup parameter carrying the base64 encoded client certificate */
#define YB_YCM_CLIENT_CERT \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "client_cert"

/*
 * YB: Startup parameter carrying the base64 encoded tls-server-end-point hash
 * (RFC 5929) of the certificate the connection manager presented to the
 * logical client, used for SCRAM-SHA-256-PLUS channel binding.
 */
#define YB_YCM_SERVER_CERT_HASH \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "server_cert_hash"

/*
 * YB: Marks the end of the reserved startup parameters in the startup packet
 * and in the auth passthrough 'A' packet. The connection manager writes its
 * own reserved parameters first, then this marker, then the parameters that
 * came from the logical client. Postgres rejects any reserved parameter that
 * appears after the marker, so a logical client can never supply one.
 */
#define YB_YCM_INTERNAL_END \
	YB_YCM_INTERNAL_STARTUP_PARAMETER_PREFIX "end"

/* YB: Upper bound on the size of a tls-server-end-point hash (SHA-512). */
#define YB_SERVER_CERT_HASH_MAX_LEN 64

#endif							/* YB_CONN_MGR_PROTOCOL_H */
