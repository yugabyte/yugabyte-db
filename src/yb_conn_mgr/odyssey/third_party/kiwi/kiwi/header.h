#ifndef KIWI_HEADER_H
#define KIWI_HEADER_H

/*
 * kiwi.
 *
 * postgreSQL protocol interaction library.
 */

/* YB */
#include <yb_conn_mgr_protocol.h>

typedef struct kiwi_header kiwi_header_t;

typedef enum {
	KIWI_FE_TERMINATE = 'X',
	KIWI_FE_PASSWORD_MESSAGE = 'p',
	KIWI_FE_QUERY = 'Q',
	KIWI_FE_FUNCTION_CALL = 'F',
	KIWI_FE_PARSE = 'P',
	KIWI_FE_BIND = 'B',
	KIWI_FE_DESCRIBE = 'D',
	KIWI_FE_EXECUTE = 'E',
	KIWI_FE_SYNC = 'S',
	KIWI_FE_CLOSE = 'C',
	KIWI_FE_COPY_DATA = 'd',
	KIWI_FE_COPY_DONE = 'c',
	KIWI_FE_COPY_FAIL = 'f',
	/* YB */
	KIWI_FE_AUTH = YbConnMgr_AuthPassthroughRequest,
	KIWI_FE_SET_SESSION_PARAMETER = YbConnMgr_SetSessionParameter,
	/* YB: send Parse to server, which always returns YbParseComplete */
	YB_KIWI_FE_YB_PARSE = YbConnMgr_Parse,
	/* YB: Set GUC startup defaults ('D') or session state ('S') */
	KIWI_FE_GUC_STATE = YbConnMgr_GucState,
	/* RESET ALL including resetting GUC defaults to original values */
	KIWI_FE_RESET_ALL_AND_RESET_GUC_DEFAULTS = YbConnMgr_ResetGucDefaults,
	YB_KIWI_FE_YB_THROW_ERROR = YbConnMgr_ThrowError,
} kiwi_fe_type_t;

typedef enum {
	KIWI_FE_CLOSE_PREPARED_STATEMENT = 'S',
	KIWI_FE_CLOSE_PORTAL = 'P',
	/* YB */
	/* Perform no-op on server, instructing server to return CloseComplete */
	YB_KIWI_FE_CLOSE_ONLY_CLOSE_COMPLETE = YbConnMgr_CloseNoop,
	/* YB: Unconditionally drop prepared statement (LRU eviction) */
	YB_KIWI_FE_CLOSE_FORCE = YbConnMgr_CloseForce,
} kiwi_fe_close_type_t;

typedef enum {
	KIWI_FE_DESCRIBE_PREPARED_STATEMENT = 'S',
	KIWI_FE_DESCRIBE_PORTAL = 'P',
} kiwi_fe_describe_type_t;

typedef enum {
	KIWI_BE_AUTHENTICATION = 'R',
	KIWI_BE_BACKEND_KEY_DATA = 'K',
	KIWI_BE_PARSE_COMPLETE = '1',
	KIWI_BE_BIND_COMPLETE = '2',
	KIWI_BE_CLOSE_COMPLETE = '3',
	KIWI_BE_COMMAND_COMPLETE = 'C',
	KIWI_BE_COPY_IN_RESPONSE = 'G',
	KIWI_BE_COPY_OUT_RESPONSE = 'H',
	KIWI_BE_COPY_BOTH_RESPONSE = 'W',
	KIWI_BE_COPY_DATA = 'd',
	KIWI_BE_COPY_DONE = 'c',
	KIWI_BE_COPY_FAIL = 'f',
	KIWI_BE_DATA_ROW = 'D',
	KIWI_BE_EMPTY_QUERY_RESPONSE = 'I',
	KIWI_BE_ERROR_RESPONSE = 'E',
	KIWI_BE_FUNCTION_CALL_RESPONSE = 'V',
	KIWI_BE_NEGOTIATE_PROTOCOL_VERSION = 'v',
	KIWI_BE_NO_DATA = 'n',
	KIWI_BE_NOTICE_RESPONSE = 'N',
	KIWI_BE_NOTIFICATION_RESPONSE = 'A',
	KIWI_BE_PARAMETER_DESCRIPTION = 't',
	KIWI_BE_PARAMETER_STATUS = 'S',
	KIWI_BE_PORTAL_SUSPENDED = 's',
	KIWI_BE_READY_FOR_QUERY = 'Z',
	KIWI_BE_ROW_DESCRIPTION = 'T',
	KIWI_BE_COMPRESSION = 'z',
	/* YB */
	YB_KIWI_BE_FATAL_FOR_LOGICAL_CONNECTION =
		YbConnMgr_FatalForLogicalConnection,
	YB_OID_DETAILS = YbConnMgr_OidDetails,
	/* special ParameterStatus, do not forward to client */
	YB_CONN_MGR_PARAMETER_STATUS = YbConnMgr_ParameterStatus,
	YB_BE_CLOSE_COMPLETE_PREP_STMT_NAME =
		YbConnMgr_CloseCompletePrepStmtName,
	YB_BE_YB_PARSE_COMPLETE = YbConnMgr_ParseComplete,
	YB_BE_SYNC_ACK = YbConnMgr_SyncAck,
	YB_BE_YB_QUERY_ACK = YbConnMgr_QueryAck,
	YB_KIWI_BE_OBJECT_DROPPED = YbConnMgr_ObjectDropped,
} kiwi_be_type_t;

struct kiwi_header {
	uint8_t type;
	uint32_t len;
} __attribute__((packed));

static inline char *kiwi_header_data(kiwi_header_t *header)
{
	return (char *)header + sizeof(kiwi_header_t);
}

static inline char *kiwi_fe_type_to_string(int type)
{
	switch (type) {
	case KIWI_FE_TERMINATE:
		return "Terminate";
	case KIWI_FE_PASSWORD_MESSAGE:
		return "PasswordMessage";
	case KIWI_FE_QUERY:
		return "Query";
	case KIWI_FE_FUNCTION_CALL:
		return "FunctionCall";
	case KIWI_FE_PARSE:
		return "Parse";
	case KIWI_FE_BIND:
		return "Bind";
	case KIWI_FE_DESCRIBE:
		return "Describe";
	case KIWI_FE_EXECUTE:
		return "Execute";
	case KIWI_FE_SYNC:
		return "Sync";
	case KIWI_FE_CLOSE:
		return "Close";
	case KIWI_FE_COPY_DATA:
		return "CopyData";
	case KIWI_FE_COPY_DONE:
		return "CopyDone";
	case KIWI_FE_COPY_FAIL:
		return "CopyFail";
	}
	return "Unknown";
}

static inline bool yb_kiwi_fe_is_internal_type(int type)
{
	switch (type) {
	case KIWI_FE_AUTH:
	case KIWI_FE_SET_SESSION_PARAMETER:
	case YB_KIWI_FE_YB_PARSE:
	case KIWI_FE_GUC_STATE:
	case KIWI_FE_RESET_ALL_AND_RESET_GUC_DEFAULTS:
	case YB_KIWI_FE_YB_THROW_ERROR:
		return true;
	}
	return false;
}

static inline char *kiwi_be_type_to_string(int type)
{
	switch (type) {
	case KIWI_BE_AUTHENTICATION:
		return "Authentication";
	case KIWI_BE_BACKEND_KEY_DATA:
		return "BackendKeyData";
	case KIWI_BE_PARSE_COMPLETE:
		return "ParseComplete";
	case KIWI_BE_BIND_COMPLETE:
		return "BindComplete";
	case KIWI_BE_CLOSE_COMPLETE:
		return "CloseComplete";
	case KIWI_BE_COMMAND_COMPLETE:
		return "CommandComplete";
	case KIWI_BE_COPY_IN_RESPONSE:
		return "CopyInResponse";
	case KIWI_BE_COPY_OUT_RESPONSE:
		return "CopyOutResponse";
	case KIWI_BE_COPY_BOTH_RESPONSE:
		return "CopyBothResponse";
	case KIWI_BE_COPY_DATA:
		return "CopyData";
	case KIWI_BE_COPY_DONE:
		return "CopyDone";
	case KIWI_BE_COPY_FAIL:
		return "CopyFail";
	case KIWI_BE_DATA_ROW:
		return "DataRow";
	case KIWI_BE_EMPTY_QUERY_RESPONSE:
		return "EmptyQueryResponse";
	case KIWI_BE_ERROR_RESPONSE:
		return "ErrorResponse";
	case KIWI_BE_FUNCTION_CALL_RESPONSE:
		return "FunctionCallResponse";
	case KIWI_BE_NEGOTIATE_PROTOCOL_VERSION:
		return "NegotiateProtocolVersion";
	case KIWI_BE_NO_DATA:
		return "NoData";
	case KIWI_BE_NOTICE_RESPONSE:
		return "NoticeResponse";
	case KIWI_BE_NOTIFICATION_RESPONSE:
		return "NotificationResponse";
	case KIWI_BE_PARAMETER_DESCRIPTION:
		return "ParameterDescription";
	case KIWI_BE_PARAMETER_STATUS:
		return "ParameterStatus";
	case KIWI_BE_PORTAL_SUSPENDED:
		return "PortalSuspended";
	case KIWI_BE_READY_FOR_QUERY:
		return "ReadyForQuery";
	case KIWI_BE_ROW_DESCRIPTION:
		return "RowDescription";
	case YB_KIWI_BE_FATAL_FOR_LOGICAL_CONNECTION:
		return "FatalForLogicalConnection";
	case YB_OID_DETAILS:
		return "OidDetails";
	case YB_CONN_MGR_PARAMETER_STATUS:
		return "ConnMgrParameterStatus";
	case YB_BE_CLOSE_COMPLETE_PREP_STMT_NAME:
		return "YBCloseCompletePrepStmtName";
	case YB_BE_YB_PARSE_COMPLETE:
		return "YbParseComplete";
	case YB_BE_SYNC_ACK:
		return "YBSyncAck";
	case YB_BE_YB_QUERY_ACK:
		return "YbQueryAck";
	case YB_KIWI_BE_OBJECT_DROPPED:
		return "YbObjectDropped";
	}
	return "Unknown";
}

#endif /* KIWI_HEADER_H */
