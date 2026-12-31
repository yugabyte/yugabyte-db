/*-----------------------------------------------------------------------------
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
 * License for the specific language governing permissions and limitations under
 * the License.
 *
 *-----------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/relation.h"
#include "access/xact.h"
#include "catalog/namespace.h"
#include "catalog/pg_type_d.h"
#include "commands/event_trigger.h"
#include "commands/extension.h"
#include "commands/vacuum.h"
#include "executor/spi.h"
#include "extension_util.h"
#include "json_util.h"
#include "miscadmin.h"
#include "nodes/queryjumble.h"
#include "optimizer/optimizer.h"
#include "parser/parse_expr.h"
#include "parser/parse_relation.h"
#include "parser/parse_type.h"
#include "pg_yb_utils.h"
#include "source_ddl_end_handler.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"

PG_MODULE_MAGIC;

#define INSERT_INTO_TABLE_NUM_ARGS 3

/*
 * Extension variables.
 */

static bool enable_manual_ddl_replication = false;
char		*ddl_queue_primary_key_ddl_end_time = NULL;
char 		*ddl_queue_primary_key_queue_id = NULL;

static const struct config_enum_entry replication_role_overrides[] = {
	{"", XCLUSTER_ROLE_UNSPECIFIED, /* hidden */ false},
	{"NONE", XCLUSTER_ROLE_UNSPECIFIED, /* hidden */ false},
	{"UNSPECIFIED", XCLUSTER_ROLE_UNSPECIFIED, /* hidden */ true},
	{"NOT_AUTOMATIC_MODE", XCLUSTER_ROLE_NOT_AUTOMATIC_MODE, /* hidden */ true},
	{"UNAVAILABLE", XCLUSTER_ROLE_UNAVAILABLE, /* hidden */ true},
	{"SOURCE", XCLUSTER_ROLE_AUTOMATIC_SOURCE, /* hidden */ false},
	{"AUTOMATIC_SOURCE", XCLUSTER_ROLE_AUTOMATIC_SOURCE, /* hidden */ true},
	{"TARGET", XCLUSTER_ROLE_AUTOMATIC_TARGET, /* hidden */ false},
	{"AUTOMATIC_TARGET", XCLUSTER_ROLE_AUTOMATIC_TARGET, /* hidden */ true},
{NULL, 0, false}};

/*
 * Call FetchReplicationRole() at the start of every DDL to fill this variable
 * in before using it.
 */
static int	replication_role = XCLUSTER_ROLE_UNAVAILABLE;
static int	replication_role_override = XCLUSTER_ROLE_UNSPECIFIED;

/*
 * Capture for logical replication subscribers.  Set by FetchReplicationRole()
 * when capture_for_logical_replication is on and the database is not in
 * xCluster automatic mode, whose stricter rules then win.
 */
static bool capture_for_logical_replication = false;
static bool logical_replication_capture = false;

/*
 * Why the subscriber cannot replay the current DDL, or NULL.  Its queue entry
 * carries the reason.
 */
static char *unsupported_ddl_reason = NULL;

/*
 * The current DDL was queued before its end, by HandleSourceTableRewrite or
 * QueueCreateTableAs.
 */
static bool ddl_queued_early = false;

/*
 * Information about the current DDL.
 * The query string, location and length represent the substring of the query
 * that is currently being processed. This enables to capture only the DDL part
 * of a multi-statement query, or a FUNCTION with multiple statements.
 */
static const char *query_string = NULL;
static int	query_location = 0;
static int	query_len = 0;
static Node *parsetree = NULL;

static void
CaptureStatement(PlannedStmt *pstmt, const char *queryString)
{
	query_location = pstmt->stmt_location;
	query_len = pstmt->stmt_len;

	/*
	 * Given a possibly multi-statement source string, confine our attention
	 * to the relevant part of the string.
	 */
	query_string = CleanQuerytext(queryString, &query_location, &query_len);
	parsetree = pstmt->utilityStmt;
}

static void
ClearCapturedStatement()
{
	query_location = 0;
	query_len = 0;
	query_string = NULL;
	parsetree = NULL;
}

/*
 * Statements form a tree via nested execution.  Once a node is processed
 * (captured for replication), the rest of its subtree is ignored, since
 * replaying it on the target reproduces the subtree.  processed_ddl_depth is
 * the depth of the node being processed (0 = none); anything deeper is ignored.
 */
static int current_process_utility_depth = 0;
static int processed_ddl_depth = 0;

/*
 * Depth of a DDL operating on this extension, i.e., a CREATE, ALTER, or DROP
 * EXTENSION statement for this extension itself (0 = none).  While nonzero, we
 * are inside the subtree anchored by that statement and the extension ignores
 * every command.  This is also used to verify when we are exiting from this
 * subtree (will equal current_process_utility_depth).
 */
static int self_extension_ddl_depth = 0;

/*
 * Is the current statement nested underneath the node being processed?
 * The processed node's own invocation (equal depth) is not "inside".
 */
static bool
InsideProcessedDdlSubtree()
{
	return processed_ddl_depth != 0 &&
		   current_process_utility_depth > processed_ddl_depth;
}

/*
 * The end-of-statement handlers depend on state set by handle_ddl_start
 * (replication role, processed_ddl_depth).  Use this to skip statements it
 * did not process, such as the CREATE EXTENSION that creates our triggers.
 */
static bool
IsProcessedDdl()
{
	return processed_ddl_depth != 0 &&
		   processed_ddl_depth == current_process_utility_depth;
}

/*
 * Util functions.
 */
static void RecordTempRelationDDL();
static void HandleSourceReassignOwned(void);
static void XClusterAnalyzeRelEnd(Oid relid);
static void XClusterProcessUtility(PlannedStmt *pstmt,
								   const char *queryString,
								   bool readOnlyTree,
								   ProcessUtilityContext context,
								   ParamListInfo params,
								   QueryEnvironment *queryEnv,
								   DestReceiver *dest,
								   QueryCompletion *qc);

/*
 * Per DDL Variables.
 */

/*
 * This is updated as the DDL triggers run, ending up with the decision of
 * whether or not to replicate the DDL that is currently running.
 *
 * Once this becomes true, it remains true for the rest of the DDL.
 */
static bool yb_should_replicate_ddl = false;

/* Replayed, DROP OWNED could drop objects the publisher kept. */
#define OWNED_BY_REASON \
	"it acts on whatever the role owns, which can differ on the subscriber"

static YbcRecordTempRelationDDL_hook_type prev_YBCRecordTempRelationDDL = NULL;
static ProcessUtility_hook_type prev_ProcessUtility = NULL;
static YbAnalyzeRelEnd_hook_type prev_YbAnalyzeRelEnd = NULL;

/*
 * _PG_init gets called when the extension is loaded.
 */
void
_PG_init(void)
{
	if (IsBinaryUpgrade)
		return;

	DefineCustomBoolVariable("yb_xcluster_ddl_replication.enable_manual_ddl_replication",
							 gettext_noop("Temporarily disable automatic xCluster DDL replication - DDLs will have "
										  "to be manually executed on the target."),
							 gettext_noop("DDL strings will still be captured and replicated, but will be marked "
										  "with a 'manual_replication' flag."),
							 &enable_manual_ddl_replication,
							 false,
							 PGC_USERSET,
							 GUC_YB_CONN_MGR_STICKY,
							 NULL, NULL, NULL);

	DefineCustomStringVariable("yb_xcluster_ddl_replication.ddl_queue_primary_key_ddl_end_time",
							   gettext_noop("Internal use only: Used by HandleTargetDDLEnd function."),
							   NULL,
							   &ddl_queue_primary_key_ddl_end_time,
							   "",
							   PGC_SUSET,
							   0,
							   NULL, NULL, NULL);

	DefineCustomStringVariable("yb_xcluster_ddl_replication.ddl_queue_primary_key_query_id",
							   gettext_noop("Internal use only: Used by HandleTargetDDLEnd function."),
							   NULL,
							   &ddl_queue_primary_key_queue_id,
							   "",
							   PGC_SUSET,
							   0,
							   NULL, NULL, NULL);

	DefineCustomEnumVariable("yb_xcluster_ddl_replication.TEST_replication_role_override",
							 gettext_noop("Test override for replication role."),
							 NULL,
							 &replication_role_override,
							 XCLUSTER_ROLE_UNSPECIFIED,
							 replication_role_overrides,
							 PGC_SUSET,
							 GUC_YB_CONN_MGR_STICKY,
							 NULL, NULL, NULL);

	DefineCustomBoolVariable("yb_xcluster_ddl_replication.capture_for_logical_replication",
							 gettext_noop("Queue DDL for logical replication subscribers."),
							 gettext_noop("Statements a subscriber cannot replay run anyway and are "
										  "queued with the reason. Ignored in a database that is "
										  "in xCluster automatic mode."),
							 &capture_for_logical_replication,
							 false,
							 PGC_SUSET,
							 GUC_YB_CONN_MGR_STICKY,
							 NULL, NULL, NULL);

	prev_YBCRecordTempRelationDDL = YBCRecordTempRelationDDL_hook;
	YBCRecordTempRelationDDL_hook = RecordTempRelationDDL;

	prev_ProcessUtility = ProcessUtility_hook;
	ProcessUtility_hook = XClusterProcessUtility;

	prev_YbAnalyzeRelEnd = YbAnalyzeRelEnd_hook;
	YbAnalyzeRelEnd_hook = XClusterAnalyzeRelEnd;
}

void
FetchReplicationRole()
{
	if (replication_role_override != XCLUSTER_ROLE_UNSPECIFIED)
		replication_role = replication_role_override;
	else
		replication_role = YBCGetXClusterRole(MyDatabaseId);

	if (replication_role == XCLUSTER_ROLE_UNAVAILABLE)
	{
		ereport(ERROR,
				(errcode(ERRCODE_YB_ERROR),
				 errmsg("unable to fetch replication role")));
	}

	logical_replication_capture = false;
	if (capture_for_logical_replication &&
		replication_role != XCLUSTER_ROLE_AUTOMATIC_SOURCE &&
		replication_role != XCLUSTER_ROLE_AUTOMATIC_TARGET)
	{
		replication_role = XCLUSTER_ROLE_AUTOMATIC_SOURCE;
		logical_replication_capture = true;
	}
}

bool
IsLogicalReplicationCapture(void)
{
	return logical_replication_capture;
}

/* The first reason found is kept. */
void
RecordUnsupportedDdl(const char *reason)
{
	if (unsupported_ddl_reason == NULL)
		unsupported_ddl_reason = MemoryContextStrdup(TopMemoryContext, reason);
}

static void
ClearUnsupportedDdl(void)
{
	if (unsupported_ddl_reason != NULL)
		pfree(unsupported_ddl_reason);
	unsupported_ddl_reason = NULL;
	ddl_queued_early = false;
}

bool
IsReplicationSource()
{
	return (replication_role == XCLUSTER_ROLE_AUTOMATIC_SOURCE);
}

bool
IsReplicationTarget()
{
	return (replication_role == XCLUSTER_ROLE_AUTOMATIC_TARGET);
}

static bool
IsInAutomaticMode()
{
	return IsReplicationSource() || IsReplicationTarget();
}

bool
IsDisabled()
{
	/*
	 * Disabled if we are not in xCluster automatic mode.
	 * Disabled while inside a DDL operating on this extension.
	 * Disabled for statements nested under the node being processed.
	 */
	return !IsInAutomaticMode() ||
		   self_extension_ddl_depth != 0 ||
		   InsideProcessedDdlSubtree();
}

PG_FUNCTION_INFO_V1(get_replication_role);
Datum
get_replication_role(PG_FUNCTION_ARGS)
{
	FetchReplicationRole();
	char	   *role_name;

	switch (replication_role)
	{
		case XCLUSTER_ROLE_UNSPECIFIED:
			role_name = "unspecified";
			break;
		case XCLUSTER_ROLE_UNAVAILABLE:
			role_name = "unavailable";
			break;
		case XCLUSTER_ROLE_NOT_AUTOMATIC_MODE:
			role_name = "not_automatic_mode";
			break;
		case XCLUSTER_ROLE_AUTOMATIC_SOURCE:
			role_name = "source";
			break;
		case XCLUSTER_ROLE_AUTOMATIC_TARGET:
			role_name = "target";
			break;
		default:
			role_name = "unknown";
			break;
	}
	PG_RETURN_TEXT_P(cstring_to_text(role_name));
}

/*
 * Disallow extensions whose scripts contain complex DDLs like CREATE TABLE.
 * Called for every statement that an extension's script runs.
 */
static void
ValidateExtensionScriptStatement(CommandTag command_tag)
{
	char	   *extension_name = get_extension_name(CurrentExtensionObject);

	if (extension_name != NULL &&
		strcmp(extension_name, YB_XCLUSTER_DDL_REPLICATION_NAME) == 0)
		return;

	/*
	 * The subscriber replays CREATE EXTENSION and runs the script itself, but
	 * a table the script creates would not be subscribed.
	 */
	if (IsLogicalReplicationCapture())
	{
		if (command_tag == CMDTAG_CREATE_TABLE ||
			command_tag == CMDTAG_CREATE_TABLE_AS ||
			command_tag == CMDTAG_SELECT_INTO)
			RecordUnsupportedDdl(psprintf("extension %s runs %s in its script",
										  extension_name,
										  GetCommandTagName(command_tag)));
		return;
	}

	if (IsPassThroughDdlCommandSupported(command_tag))
		return;

	elog(ERROR,
		 "Database is replicating DDLs for xCluster. Extension %s is not "
		 "supported because it contains unsupported DDLs within the "
		 "extension script. Create the extension before adding the "
		 "database to xCluster.\n"
		 "Unsupported DDL within extension: %s\n",
		 extension_name, GetCommandTagName(command_tag));
}

static void
RecordTempRelationDDL()
{
	/*
	 * If we are manually running a DDL on a temp relation on the target, then do
	 * not block it.
	 */
	if (IsReplicationTarget())
		yb_xcluster_target_ddl_bypass = true;

	if (prev_YBCRecordTempRelationDDL)
		prev_YBCRecordTempRelationDDL();
}

void
HandleQueryStart(PlannedStmt *pstmt, const char *queryString)
{
	/*
	 * For DDLs that are handled by the handle_ddl_start event trigger,
	 * HandleTargetDDLStart will set yb_xcluster_target_ddl_bypass to false and
	 * then allow them on a case by case basis. For any DDL that is not handled
	 * by the trigger, we will set yb_xcluster_target_ddl_bypass to true and
	 * allow it to pass through.
	 */
	yb_xcluster_target_ddl_bypass = true;

	if (!InsideProcessedDdlSubtree())
		CaptureStatement(pstmt, queryString);
}

void
HandleQueryEnd()
{
	/* The DDL operating on this extension is finishing. */
	if (self_extension_ddl_depth == current_process_utility_depth)
		self_extension_ddl_depth = 0;

	/* The node being processed is finishing. */
	if (processed_ddl_depth == current_process_utility_depth)
		processed_ddl_depth = 0;

	/* Only the node that captured the statement should clear it. */
	if (!InsideProcessedDdlSubtree())
		ClearCapturedStatement();
}

static void
XClusterProcessUtility(PlannedStmt *pstmt,
					   const char *queryString,
					   bool readOnlyTree,
					   ProcessUtilityContext context,
					   ParamListInfo params,
					   QueryEnvironment *queryEnv,
					   DestReceiver *dest,
					   QueryCompletion *qc)
{
	bool is_complete_query = (context != PROCESS_UTILITY_SUBCOMMAND);

	current_process_utility_depth++;

	if (is_complete_query)
		HandleQueryStart(pstmt, queryString);

	PG_TRY();
	{
		if (prev_ProcessUtility)
			prev_ProcessUtility(pstmt, queryString, readOnlyTree, context,
								params, queryEnv, dest, qc);
		else
			standard_ProcessUtility(pstmt, queryString, readOnlyTree, context,
									params, queryEnv, dest, qc);

		if (is_complete_query && IsA(pstmt->utilityStmt, ReassignOwnedStmt))
			HandleSourceReassignOwned();
	}
	PG_FINALLY();
	{
		if (is_complete_query)
			HandleQueryEnd();
		current_process_utility_depth--;
	}
	PG_END_TRY();
}

void
InsertIntoTable(const char *table_name, int64 ddl_end_time, int64 query_id,
				Jsonb *yb_data)
{
	Oid			arg_types[INSERT_INTO_TABLE_NUM_ARGS];
	Datum		arg_vals[INSERT_INTO_TABLE_NUM_ARGS];
	StringInfoData query_buf;

	initStringInfo(&query_buf);
	appendStringInfo(&query_buf,
					 "INSERT INTO %s.%s (ddl_end_time, query_id, yb_data) values "
					 "($1,$2,$3)",
					 YB_XCLUSTER_DDL_REPLICATION_NAME, table_name);

	arg_types[0] = INT8OID;
	arg_vals[0] = Int64GetDatum(ddl_end_time);

	arg_types[1] = INT8OID;
	arg_vals[1] = Int64GetDatum(query_id);

	arg_types[2] = JSONBOID;
	arg_vals[2] = PointerGetDatum(yb_data);

	int			exec_res = SPI_execute_with_args(query_buf.data, INSERT_INTO_TABLE_NUM_ARGS, arg_types,
												 arg_vals, /* Nulls */ NULL, /* readonly */ false,
												  /* tuple-count limit */ 1);

	if (exec_res != SPI_OK_INSERT)
		elog(ERROR, "SPI_exec failed (error %d): %s", exec_res, query_buf.data);
}

void
InsertIntoReplicatedDDLs(int64 ddl_end_time, int64 query_id)
{
	/* Create memory context for handling json creation + query execution. */
	MemoryContext context_new,
				context_old;
	Oid			save_userid;
	int			save_sec_context;

	INIT_MEM_CONTEXT_AND_SPI_CONNECT("yb_xcluster_ddl_replication.InsertIntoReplicatedDDLs context");

	JsonbInState istate = {0};
	JsonbInState *state = &istate;

	(void) pushJsonbValue(state, WJB_BEGIN_OBJECT, NULL);
	(void) AddNStringJsonEntry(state, "query", query_string, query_len);
	(void) pushJsonbValue(state, WJB_END_OBJECT, NULL);
	JsonbValue *jsonb_val = state->result;
	Jsonb	   *jsonb = JsonbValueToJsonb(jsonb_val);

	InsertIntoTable(YB_XCLUSTER_REPLICATED_DDLS_TABLE_NAME, ddl_end_time,
					query_id, jsonb);

	CLOSE_MEM_CONTEXT_AND_SPI;
}

/* Starts a ddl_queue entry with the fields every DDL has. */
static void
BeginQueueEntry(JsonbInState *state, CommandTag tag, Oid userid)
{
	(void) pushJsonbValue(state, WJB_BEGIN_OBJECT, NULL);
	(void) AddNumericJsonEntry(state, "version", 1);
	(void) AddNStringJsonEntry(state, "query", query_string, query_len);
	(void) AddStringJsonEntry(state, "command_tag", GetCommandTagName(tag));

	const char *current_user = GetUserNameFromId(userid, false);

	if (current_user)
		(void) AddStringJsonEntry(state, "user", current_user);

	LOCAL_FCINFO(fcinfo, 0);
	InitFunctionCallInfoData(*fcinfo, NULL, 0, InvalidOid, NULL, NULL);
	const char *cur_schema = DatumGetCString(current_schema(fcinfo));

	if (cur_schema)
		(void) AddStringJsonEntry(state, "schema", cur_schema);
}

static void
InsertQueueEntry(JsonbInState *state)
{
	/* Construct the jsonb and insert completed row into ddl_queue table. */
	(void) pushJsonbValue(state, WJB_END_OBJECT, NULL);
	JsonbValue *jsonb_val = state->result;
	Jsonb	   *jsonb = JsonbValueToJsonb(jsonb_val);

	/*
	 * Compute the current time in micros since epoch.
	 * This is the ddl_end time, which is after all the docdb schema changes for
	 * the DDL have occurred (note that the pg catalog changes are not yet
	 * visible as the txn hasn't committed yet).
	 * Current time also give us a distinct and ordered time for DDLs within a
	 * transaction, as opposed to using now(), which is the same within a txn.
	 *
	 * TODO (#25999): We will also use this time as the safe time to run the DDL
	 * on the target, by waiting for other pollers to catch up to this safe time
	 * before running the DDL. Since this time is after the docdb schema is
	 * applied, we are fine at this point to catch up the pg catalog changes.
	 */
	TimestampTz epoch_time = (GetCurrentTimestamp() - SetEpochTimestamp());
	int64		query_id = random();

	InsertIntoTable(YB_XCLUSTER_DDL_QUEUE_TABLE_NAME, epoch_time, query_id,
					jsonb);

	/*
	 * Also insert into the replicated_ddls table to handle switchovers.
	 *
	 * During switchover, we have a middle state with A target <-> B
	 * target.  In this state, A is polling from B, and so ddl_queue on A
	 * could try to process its ddl_queue entries. But since we write to
	 * replicated_ddls on A, the ddl_queue handler will see that all DDLs
	 * in the queue have been processed.
	 */
	InsertIntoReplicatedDDLs(epoch_time, query_id);
}

/* Queues an entry that only stops the subscriber, for the recorded reason. */
static void
QueueUnsupportedDdl(CommandTag tag, Oid userid)
{
	JsonbInState istate = {0};
	JsonbInState *state = &istate;

	BeginQueueEntry(state, tag, userid);
	(void) AddStringJsonEntry(state, "unsupported", unsupported_ddl_reason);
	InsertQueueEntry(state);
}

/*
 * A manual DDL makes a logical replication subscriber differ from the publisher
 * until somebody runs it there, so that is for a superuser to decide.  Neither
 * the user a SECURITY DEFINER function runs as nor SET ROLE to an ordinary role
 * changes the answer.
 */
static void
CheckManualReplicationAllowed(void)
{
	if (superuser_arg(GetSessionUserId()) || superuser_arg(GetOuterUserId()))
		return;
	ereport(ERROR,
			(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
			 errmsg("permission denied to run DDL with "
					"yb_xcluster_ddl_replication.enable_manual_ddl_replication on"),
			 errdetail("Only a superuser may do this in a database whose DDL is "
					   "captured for logical replication.")));
}

/*
 * REASSIGN OWNED fires no event triggers, so the ProcessUtility hook calls
 * this.
 */
static void
HandleSourceReassignOwned(void)
{
	MemoryContext context_new,
				context_old;
	Oid			save_userid;
	int			save_sec_context;

	if (!capture_for_logical_replication || InsideProcessedDdlSubtree() ||
		!OidIsValid(get_extension_oid(YB_XCLUSTER_DDL_REPLICATION_NAME, true)))
		return;
	FetchReplicationRole();
	if (!IsLogicalReplicationCapture())
		return;
	if (enable_manual_ddl_replication)
		CheckManualReplicationAllowed();

	INIT_MEM_CONTEXT_AND_SPI_CONNECT("yb_xcluster_ddl_replication.HandleSourceReassignOwned context");

	if (enable_manual_ddl_replication)
	{
		JsonbInState istate = {0};
		JsonbInState *state = &istate;

		BeginQueueEntry(state, CMDTAG_REASSIGN_OWNED, save_userid);
		(void) AddBoolJsonEntry(state, "manual_replication", true);
		InsertQueueEntry(state);
	}
	else
	{
		ClearUnsupportedDdl();
		RecordUnsupportedDdl(OWNED_BY_REASON);
		QueueUnsupportedDdl(CMDTAG_REASSIGN_OWNED, save_userid);
	}

	CLOSE_MEM_CONTEXT_AND_SPI;
}

void
HandleSourceDDLEnd(EventTriggerData *trig_data)
{
	if (ddl_queued_early)
		return;

	/* Create memory context for handling json creation + query execution. */
	MemoryContext context_new,
				context_old;
	Oid			save_userid;
	int			save_sec_context;

	INIT_MEM_CONTEXT_AND_SPI_CONNECT("yb_xcluster_ddl_replication.HandleSourceDDLEnd context");

	JsonbInState istate = {0};
	JsonbInState *state = &istate;

	BeginQueueEntry(state, trig_data->tag, save_userid);

	if (enable_manual_ddl_replication)
	{
		(void) AddBoolJsonEntry(state, "manual_replication", true);
	}
	else
	{
		yb_should_replicate_ddl |= ProcessSourceEventTriggerDDLCommands(state);
		if (yb_should_replicate_ddl && unsupported_ddl_reason != NULL)
			(void) AddStringJsonEntry(state, "unsupported", unsupported_ddl_reason);
	}

	if (yb_should_replicate_ddl)
	{
		InsertQueueEntry(state);
	}

	CLOSE_MEM_CONTEXT_AND_SPI;
}

void
HandleTargetDDLEnd(EventTriggerData *trig_data)
{
	/* Manual DDLs are not captured at all on the target. */
	if (enable_manual_ddl_replication)
		return;

	/*
	 * DDLs on target are blocked in pg_client_session before they can modify
	 * the catalog, so if a user executed DDL got this far then it means this is a
	 * pass through DDL command.
	 */
	if (!yb_xcluster_automatic_mode_target_ddl)
		return;

	/*
	 * We expect ddl_queue_primary_key_* variables to have been set earlier in
	 * the transaction by the ddl_queue handler.
	 */
	int64		pkey_ddl_end_time = GetInt64FromVariable(ddl_queue_primary_key_ddl_end_time,
														 "ddl_queue_primary_key_ddl_end_time");
	int64		pkey_query_id = GetInt64FromVariable(ddl_queue_primary_key_queue_id,
													 "ddl_queue_primary_key_query_id");

	InsertIntoReplicatedDDLs(pkey_ddl_end_time, pkey_query_id);
}

void
HandleSourceSQLDrop(EventTriggerData *trig_data)
{
	if (enable_manual_ddl_replication)
		return;

	/* Create memory context for handling query execution. */
	MemoryContext context_new,
				context_old;
	Oid			save_userid;
	int			save_sec_context;

	INIT_MEM_CONTEXT_AND_SPI_CONNECT("yb_xcluster_ddl_replication.HandleSourceSQLDrop context");

	yb_should_replicate_ddl |= ProcessSourceEventTriggerDroppedObjects(trig_data->tag);

	CLOSE_MEM_CONTEXT_AND_SPI;
}

static bool
TableHasRows(Oid relid)
{
	char	   *query = psprintf("SELECT 1 FROM ONLY %s LIMIT 1",
								 quote_qualified_identifier(get_namespace_name(get_rel_namespace(relid)),
															get_rel_name(relid)));

	if (SPI_execute(query, /* readonly */ false, /* tcount */ 1) != SPI_OK_SELECT)
		elog(ERROR, "SPI_exec failed: %s", query);
	return SPI_processed > 0;
}

/*
 * The publisher sends the rows a rewrite copies as inserts, which a subscriber
 * that ran the DDL too would apply a second time.  The entry has to come before
 * those rows for the subscriber to stop on it and not on one of them, so it is
 * queued now, before the copy, and not at the end of the DDL.
 */
static void
QueueRewriteAsUnsupported(CommandTag tag, Oid userid, Oid relid)
{
	RecordUnsupportedDdl(psprintf("it rewrites table %s, whose rows the publisher sends again",
								  quote_qualified_identifier(get_namespace_name(get_rel_namespace(relid)),
															 get_rel_name(relid))));
	QueueUnsupportedDdl(tag, userid);
	ddl_queued_early = true;
}

void
HandleSourceTableRewrite(EventTriggerData *trig_data)
{
	if (enable_manual_ddl_replication)
		return;

	/* Create memory context for handling query execution. */
	MemoryContext context_new,
				context_old;
	Oid			save_userid;
	int			save_sec_context;

	INIT_MEM_CONTEXT_AND_SPI_CONNECT("yb_xcluster_ddl_replication.HandleSourceTableRewrite context");

	Oid			rewritten_oid = ProcessSourceEventTriggerTableRewrite();

	if (IsLogicalReplicationCapture() && !ddl_queued_early &&
		get_rel_persistence(rewritten_oid) != RELPERSISTENCE_TEMP &&
		TableHasRows(rewritten_oid))
		QueueRewriteAsUnsupported(trig_data->tag, save_userid, rewritten_oid);

	CLOSE_MEM_CONTEXT_AND_SPI;
}

/*
 * Why an added column's values for existing rows could differ between the
 * publisher and a subscriber that computes them itself, or NULL.  Any
 * expression that is not immutable counts, since nothing compares the two.
 */
static char *
AddedColumnReason(ParseState *pstate, ColumnDef *def)
{
	bool		has_default = false;
	ListCell   *lc;

	foreach(lc, def->constraints)
	{
		Constraint *con = lfirst_node(Constraint, lc);

		if (con->contype == CONSTR_IDENTITY)
			return psprintf("added column \"%s\" is an identity column",
							def->colname);
		if (con->contype == CONSTR_DEFAULT && con->raw_expr != NULL)
		{
			Node	   *expr = transformExpr(pstate, copyObject(con->raw_expr),
											 EXPR_KIND_COLUMN_DEFAULT);

			has_default = true;
			if (contain_mutable_functions(expr))
				return psprintf("the default of added column \"%s\" is not immutable",
								def->colname);
		}
	}

	if (list_length(def->typeName->names) == 1)
	{
		const char *typname = strVal(linitial(def->typeName->names));

		if (strcmp(typname, "smallserial") == 0 || strcmp(typname, "serial2") == 0 ||
			strcmp(typname, "serial") == 0 || strcmp(typname, "serial4") == 0 ||
			strcmp(typname, "bigserial") == 0 || strcmp(typname, "serial8") == 0)
			return psprintf("added column \"%s\" is serial", def->colname);
	}

	/* A domain's default fills the column when the column has none. */
	if (!has_default)
	{
		Node	   *typdefault = get_typdefault(typenameTypeId(pstate, def->typeName));

		if (typdefault != NULL && contain_mutable_functions(typdefault))
			return psprintf("the default of the type of added column \"%s\" is not immutable",
							def->colname);
	}
	return NULL;
}

/*
 * Runs before the ALTER TABLE does, while a USING expression still resolves
 * against the old column types.  Implicit casts are not checked.
 */
static void
CheckAlterTableExpressions(AlterTableStmt *stmt)
{
	Oid			relid = RangeVarGetRelid(stmt->relation, NoLock, true);
	Relation	rel;
	ParseState *pstate;
	ParseNamespaceItem *nsitem;
	ListCell   *lc;

	/* Not a table, or gone: the statement itself reports that. */
	if (!OidIsValid(relid) || stmt->objtype != OBJECT_TABLE)
		return;
	rel = relation_open(relid, AccessShareLock);
	if (rel->rd_rel->relpersistence == RELPERSISTENCE_TEMP)
	{
		relation_close(rel, AccessShareLock);
		return;
	}

	pstate = make_parsestate(NULL);
	nsitem = addRangeTableEntryForRelation(pstate, rel, AccessShareLock, NULL,
										   false, true);
	addNSItemToQuery(pstate, nsitem, false, true, true);

	foreach(lc, stmt->cmds)
	{
		AlterTableCmd *cmd = lfirst_node(AlterTableCmd, lc);
		char	   *reason = NULL;

		if (cmd->subtype == AT_AddColumn)
			reason = AddedColumnReason(pstate, castNode(ColumnDef, cmd->def));
		else if (cmd->subtype == AT_AlterColumnType &&
				 castNode(ColumnDef, cmd->def)->raw_default != NULL)
		{
			Node	   *expr = transformExpr(pstate,
											 copyObject(castNode(ColumnDef, cmd->def)->raw_default),
											 EXPR_KIND_ALTER_COL_TRANSFORM);

			if (contain_mutable_functions(expr))
				reason = psprintf("the USING expression for column \"%s\" is not immutable",
								  cmd->name);
		}
		if (reason != NULL)
		{
			RecordUnsupportedDdl(reason);
			break;
		}
	}

	free_parsestate(pstate);
	relation_close(rel, AccessShareLock);
}

/*
 * CREATE TABLE AS and SELECT INTO write the rows before the DDL ends.  The
 * subscriber runs the statement without its data and gets the rows from the
 * stream, so the entry has to come before them.
 */
static void
QueueCreateTableAs(CommandTag tag, CreateTableAsStmt *stmt)
{
	RangeVar   *rel = stmt->into->rel;
	MemoryContext context_new,
				context_old;
	Oid			save_userid;
	int			save_sec_context;

	if (stmt->objtype != OBJECT_TABLE || stmt->into->skipData ||
		rel->relpersistence == RELPERSISTENCE_TEMP)
		return;

	Oid			nspid = RangeVarGetCreationNamespace(rel);

	/* It fails, or IF NOT EXISTS makes it do nothing. */
	if (isAnyTempNamespace(nspid) ||
		OidIsValid(get_relname_relid(rel->relname, nspid)))
		return;

	INIT_MEM_CONTEXT_AND_SPI_CONNECT("yb_xcluster_ddl_replication.QueueCreateTableAs context");

	if (CreateTableAsStmtUsesTempRelation(stmt))
	{
		RecordUnsupportedDdl("the statement uses both temporary and permanent objects");
		QueueUnsupportedDdl(tag, save_userid);
	}
	else
	{
		JsonbInState istate = {0};
		JsonbInState *state = &istate;

		BeginQueueEntry(state, tag, save_userid);
		PushTableToCreate(state, get_namespace_name(nspid), rel->relname);
		InsertQueueEntry(state);
	}
	ddl_queued_early = true;

	CLOSE_MEM_CONTEXT_AND_SPI;
}

void
HandleSourceDDLStart(EventTriggerData *trig_data)
{
	/* By default we don't replicate. */
	yb_should_replicate_ddl = false;
	ClearUnsupportedDdl();
	if (enable_manual_ddl_replication)
	{
		if (IsLogicalReplicationCapture())
			CheckManualReplicationAllowed();

		/*
		 * Always replicate manual DDLs regardless of what they are.
		 * Will show up on the target with a manual_replication field set.
		 */
		yb_should_replicate_ddl = true;
		return;
	}

	ClearRewrittenTableOidList();

	if (!IsLogicalReplicationCapture())
		return;
	if (trig_data->tag == CMDTAG_DROP_OWNED)
	{
		/* Privileges it revokes fire neither sql_drop nor a collected command. */
		RecordUnsupportedDdl(OWNED_BY_REASON);
		yb_should_replicate_ddl = true;
	}
	else if (parsetree != NULL && IsA(parsetree, AlterTableStmt))
		CheckAlterTableExpressions((AlterTableStmt *) parsetree);
	else if (parsetree != NULL && IsA(parsetree, CreateTableAsStmt))
		QueueCreateTableAs(trig_data->tag, (CreateTableAsStmt *) parsetree);
}

/*
 * xCluster: Prevent replication from halting on phantom indexes (invalid
 * indexes that exist on the source but not the target). DDLs referencing them
 * are silently skipped rather than forcing replication to halt.
 */
static void
yb_xcluster_handle_phantom_indexes(Node *parsetree)
{
	if (yb_xcluster_automatic_mode_target_ddl)
	{
		switch (nodeTag(parsetree))
		{
			case T_DropStmt:
			{
				DropStmt *stmt = (DropStmt *) parsetree;
				if (stmt->removeType == OBJECT_INDEX)
					stmt->missing_ok = true;
				break;
			}
			case T_RenameStmt:
			{
				RenameStmt *stmt = (RenameStmt *) parsetree;
				if (stmt->renameType == OBJECT_INDEX)
					stmt->missing_ok = true;
				break;
			}
			case T_AlterTableStmt:
			{
				AlterTableStmt *stmt = (AlterTableStmt *) parsetree;
				if (stmt->objtype == OBJECT_INDEX)
					stmt->missing_ok = true;
				break;
			}
			default:
				break;
		}
	}
}

void
HandleTargetDDLStart(EventTriggerData *trig_data)
{
	yb_xcluster_target_ddl_bypass = false;

	yb_xcluster_handle_phantom_indexes(parsetree);

	/* Bypass DDLs executed in manual mode, or from the target poller. */
	if (enable_manual_ddl_replication || yb_xcluster_automatic_mode_target_ddl)
	{
		yb_xcluster_target_ddl_bypass = true;
		return;
	}

	/*
	 * Temp relations are bypassed in RecordTempRelationDDL.
	 * DDLs that are not caught by the trigger (ex CREATE DATABASE) are bypassed
	 * in XClusterProcessUtility.
	 */
}

/*
 * If the current statement is itself an extension DDL (CREATE/ALTER/DROP
 * EXTENSION), returns the name of the extension it targets.  If the current
 * statement is being run from within an extension's script, returns the name
 * of that extension.  Otherwise returns NULL.
 */
static char *
GetExtensionName(CommandTag tag)
{
	/*
	 * Postgres is in the middle of running an extension's script (see the
	 * Postgres global creating_extension); get that extension's name.
	 */
	if (creating_extension)
		return get_extension_name(CurrentExtensionObject);

	if (!IsExtensionDdl(tag) || InsideProcessedDdlSubtree())
		return NULL;

	/* Otherwise get the name from the parsetree. */
	switch (tag)
	{
		case CMDTAG_CREATE_EXTENSION:
				return ((CreateExtensionStmt *) parsetree)->extname;
		case CMDTAG_ALTER_EXTENSION:
				return ((AlterExtensionStmt *) parsetree)->extname;
		case CMDTAG_DROP_EXTENSION:
			{
				DropStmt   *stmt = (DropStmt *) parsetree;

				/* Ensure there is at least one object in the list. */
				if (stmt->objects == NULL || list_length(stmt->objects) != 1)
				{
					elog(WARNING, "Unexpected number of objects in DROP EXTENSION statement");
					return NULL;
				}

				Node	   *object = linitial(stmt->objects);

				if (!IsA(object, String))
				{
					elog(WARNING, "Unexpected object type in DROP EXTENSION statement");
					return NULL;
				}

				return strVal(castNode(String, object));
			}
		default:
			return NULL;
	}
}

/*
 * If this statement is a DDL operating on this extension, record its depth so
 * that it and everything nested beneath it is ignored.  processed_ddl_depth is
 * not reusable here since we need to ignore this DDL itself (+ its subtree).
 */
static void
DetectSelfExtensionDdl(CommandTag command_tag)
{
	char	   *extension_name = GetExtensionName(command_tag);

	if (extension_name != NULL &&
		strcmp(extension_name, YB_XCLUSTER_DDL_REPLICATION_NAME) == 0 &&
		self_extension_ddl_depth == 0)
		self_extension_ddl_depth = current_process_utility_depth;
}

PG_FUNCTION_INFO_V1(handle_ddl_start);
Datum
handle_ddl_start(PG_FUNCTION_ARGS)
{
	if (!CALLED_AS_EVENT_TRIGGER(fcinfo))	/* internal error */
		elog(ERROR, "not fired by event trigger manager");

	EventTriggerData *trig_data = (EventTriggerData *) fcinfo->context;

	FetchReplicationRole();

	if (creating_extension && IsInAutomaticMode())
		ValidateExtensionScriptStatement(trig_data->tag);

	if (IsDisabled())
		PG_RETURN_NULL();

	/* DDLs operating on this extension itself are ignored. */
	DetectSelfExtensionDdl(trig_data->tag);
	if (self_extension_ddl_depth != 0)
		PG_RETURN_NULL();

	/*
	 * Process this node: everything nested beneath it will be ignored.
	 * IsDisabled has already filtered out nested statements.
	 */
	Assert(processed_ddl_depth == 0);
	processed_ddl_depth = current_process_utility_depth;

	if (IsReplicationSource())
	{
		HandleSourceDDLStart(trig_data);
	}
	if (IsReplicationTarget())
	{
		HandleTargetDDLStart(trig_data);
	}

	PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(handle_ddl_end);
Datum
handle_ddl_end(PG_FUNCTION_ARGS)
{
	if (!CALLED_AS_EVENT_TRIGGER(fcinfo))	/* internal error */
		elog(ERROR, "not fired by event trigger manager");

	if (IsDisabled() || !IsProcessedDdl())
		PG_RETURN_NULL();

	EventTriggerData *trig_data = (EventTriggerData *) fcinfo->context;

	Assert(query_string != NULL);
	Assert(query_len > 0);

	if (IsReplicationSource())
	{
		HandleSourceDDLEnd(trig_data);
	}
	if (IsReplicationTarget())
	{
		HandleTargetDDLEnd(trig_data);
	}

	PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(handle_sql_drop);
Datum
handle_sql_drop(PG_FUNCTION_ARGS)
{
	if (!CALLED_AS_EVENT_TRIGGER(fcinfo))	/* internal error */
		elog(ERROR, "not fired by event trigger manager");

	if (IsDisabled() || !IsProcessedDdl())
		PG_RETURN_NULL();

	EventTriggerData *trig_data = (EventTriggerData *) fcinfo->context;

	if (IsReplicationSource())
	{
		HandleSourceSQLDrop(trig_data);
	}

	PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(handle_table_rewrite);
Datum
handle_table_rewrite(PG_FUNCTION_ARGS)
{
	if (!CALLED_AS_EVENT_TRIGGER(fcinfo))	/* internal error */
		elog(ERROR, "not fired by event trigger manager");

	if (IsDisabled() || !IsProcessedDdl())
		PG_RETURN_NULL();

	EventTriggerData *trig_data = (EventTriggerData *) fcinfo->context;

	if (IsReplicationSource())
	{
		HandleSourceTableRewrite(trig_data);
	}

	PG_RETURN_NULL();
}

/*
 * ANALYZE is not a DDL, so it does not fire the ddl_command_end event trigger.
 * Instead the YbAnalyzeRelEnd hook calls us once per analyzed relation, and we
 * queue an entry naming it.
 *
 * The target does not run the ANALYZE. It marks its own copy of the relation as
 * having changed enough to need one, and lets the auto analyze service pick it
 * up. Sampling on the target is what keeps the statistics consistent with the
 * data it has actually applied, and it is also what gives it extended
 * statistics, which have no import function to replicate them with.
 *
 * TODO(#34343): Because the hook is per relation, a multi relation ANALYZE
 * queues one entry per relation and the target pays a catalog lookup and an RPC
 * for each. Collect the relations and queue a single entry per statement.
 */
static void
HandleSourceAnalyzeEnd(Oid relid)
{
	/* Create memory context for handling json creation + query execution. */
	MemoryContext context_new,
				context_old;
	Oid			save_userid;
	int			save_sec_context;

	INIT_MEM_CONTEXT_AND_SPI_CONNECT("yb_xcluster_ddl_replication.HandleSourceAnalyzeEnd context");

	JsonbInState istate = {0};
	JsonbInState *state = &istate;

	(void) pushJsonbValue(state, WJB_BEGIN_OBJECT, NULL);
	(void) AddNumericJsonEntry(state, "version", 1);

	char	   *analyze_query = PushAnalyzedRelation(state, relid);

	if (analyze_query)
	{
		(void) AddStringJsonEntry(state, "query", analyze_query);
		(void) AddStringJsonEntry(state, "command_tag",
								  GetCommandTagName(CMDTAG_ANALYZE));

		const char *current_user = GetUserNameFromId(save_userid, false);

		if (current_user)
			(void) AddStringJsonEntry(state, "user", current_user);

		(void) pushJsonbValue(state, WJB_END_OBJECT, NULL);
		JsonbValue *jsonb_val = state->result;
		Jsonb	   *jsonb = JsonbValueToJsonb(jsonb_val);

		TimestampTz epoch_time = (GetCurrentTimestamp() - SetEpochTimestamp());
		int64		query_id = random();

		InsertIntoTable(YB_XCLUSTER_DDL_QUEUE_TABLE_NAME, epoch_time, query_id,
						jsonb);

		/*
		 * Also insert into the replicated_ddls table to handle switchovers, see
		 * HandleSourceDDLEnd for details.
		 */
		InsertIntoReplicatedDDLs(epoch_time, query_id);
	}

	CLOSE_MEM_CONTEXT_AND_SPI;
}

static void
XClusterAnalyzeRelEnd(Oid relid)
{
	if (prev_YbAnalyzeRelEnd)
		prev_YbAnalyzeRelEnd(relid);

	if (!yb_enable_xcluster_analyze_replication)
		return;

	if (enable_manual_ddl_replication)
		return;

	if (!ShouldReplicateAnalyzedRelation(relid))
		return;

	/*
	 * ANALYZE is only captured on the source of an automatic mode replication.
	 * On missing role, fail the ANALYZE if the extension is installed.
	 */
	int			role = (replication_role_override != XCLUSTER_ROLE_UNSPECIFIED ?
						replication_role_override :
						YBCGetXClusterRole(MyDatabaseId));

	if (role == XCLUSTER_ROLE_UNAVAILABLE &&
		OidIsValid(get_extension_oid(YB_XCLUSTER_DDL_REPLICATION_NAME, true)))
		ereport(ERROR,
				(errcode(ERRCODE_YB_ERROR),
				 errmsg("cannot replicate this ANALYZE: xCluster DDL replication is "
						"installed in this database but this universe's replication "
						"role is unavailable")));

	if (role != XCLUSTER_ROLE_AUTOMATIC_SOURCE)
		return;

	/*
	 * Unlike a DDL, ANALYZE is allowed in a read-only transaction (see
	 * ClassifyUtilityCommandAsReadOnly), but capture has to write to ddl_queue, which a
	 * read-only transaction forbids.  Warn and skip rather than fail the statement.
	 *
	 * TODO(#34537): capture the ANALYZE by writing to ddl_queue even in a read-only
	 * transaction.
	 */
	if (XactReadOnly)
	{
		ereport(WARNING,
				(errmsg("xCluster is not replicating this ANALYZE because the transaction "
						"is read-only"),
				 errhint("Run ANALYZE outside a read-only transaction, or run it on the "
						 "target.")));
		return;
	}

	HandleSourceAnalyzeEnd(relid);
}

