/* ----------
 * pg_yb_conn_mgr_protocol.h
 *
 * Constants shared between Postgres and YB Connection Manager
 * This file is also included by YSQL Connection Manager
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
 * src/common/pg_yb_conn_mgr_protocol.h
 * ----------
 */

#ifndef PG_YB_CONN_MGR_PROTOCOL_H
#define PG_YB_CONN_MGR_PROTOCOL_H

#include "pg_config_manual.h"	/* for NAMEDATALEN */

#define YB_PARAM_STATUS_REPORT_ENABLED					(1 << 0)
#define YB_PARAM_STATUS_SOURCE_STARTUP					(1 << 1)
#define YB_PARAM_STATUS_USERSET_OR_SUSET_SOURCE_SESSION (1 << 2)
#define YB_PARAM_STATUS_DEFAULT_VAL_RESET				(1 << 3)
#define YB_PARAM_STATUS_SESSION_VAL_RESET				(1 << 4)
#define YB_PARAM_STATUS_SKIP_CHECK_ON_REPLAY			(1 << 5)

/* Constants used by Connection Manager and also required in Postgres */

#define YB_LOGICAL_CLIENT_VERSION_STR "yb_logical_client_version"

/*
 * Details of a logical client that Ysql Connection Manager supplies, never the
 * client's own startup packet. They stay fixed for the client's whole session;
 * attaching another client to this backend overwrites them. Ysql Connection
 * Manager uses only the size of this struct and copies and compares it as
 * opaque bytes, so it must have no padding: keep the most strictly aligned
 * fields first. Both ship together, so the layout carries no version.
 */
typedef struct YbYcmLogicalClientInfo
{
	/* The ports are -1, and the strings "", when unknown. */
	int32_t		client_port;
	int32_t		server_port;	/* port the client connected to */
	char		client_addr[64];
	char		client_hostname[NAMEDATALEN];
	char		server_addr[64];	/* address the client connected to */
} YbYcmLogicalClientInfo;

/* Values of the type field of the YbParse packet */

typedef enum YbParseType
{
	YB_PARSE_NORMAL,		 /* only used for unnamed prep stmts */
	YB_PARSE_FORCE,			 /* used for both named & unnamed prep stmts */
	YB_PARSE_REDEPLOY,		 /* only used for named prep stmts */
	YB_UNNAMED_PARSE_FAILED, /* only used in YbParseComplete packet */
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

#endif							/* PG_YB_CONN_MGR_PROTOCOL_H */
