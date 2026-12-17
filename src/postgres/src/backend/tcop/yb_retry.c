/*-------------------------------------------------------------------------
 *
 * yb_retry.c
 *	  YugabyteDB query-layer retries of statements that fail with a
 *	  retryable transaction error. Design: see the README in this directory.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
 * implied. See the License for the specific language governing
 * permissions and limitations under the License.
 *
 * src/backend/tcop/yb_retry.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/parallel.h"
#include "access/xact.h"
#include "catalog/storage.h"
#include "catalog/yb_catalog_version.h"
#include "commands/async.h"
#include "commands/portalcmds.h"
#include "commands/prepare.h"
#include "executor/spi.h"
#include "libpq/protocol.h"
#include "libpq/yb_pqcomm_extensions.h"
#include "miscadmin.h"
#include "pg_yb_utils.h"
#include "pgstat.h"
#include "replication/slot.h"
#include "replication/walsender.h"
#include "replication/walsender_private.h"
#include "storage/proc.h"
#include "tcop/pquery.h"
#include "tcop/tcopprot.h"
#include "tcop/yb_retry.h"
#include "utils/guc.h"
#include "utils/guc_hooks.h"
#include "utils/memutils.h"
#include "utils/portal.h"
#include "utils/resowner.h"
#include "utils/snapmgr.h"
#include "utils/timeout.h"
#include "utils/timestamp.h"
#include "utils/wait_event.h"
#include "yb/yql/pggate/ybc_gflags.h"
#include "yb/yql/pggate/ybc_pggate.h"

/*
 * YB: whether or not we are executing a multi-statement query received via
 * simple query protocol
 */
bool		yb_is_multi_statement_query = false;

static bool
yb_is_begin_transaction(CommandTag command_tag)
{
	return (command_tag == CMDTAG_BEGIN ||
			command_tag == CMDTAG_START_TRANSACTION);
}

static bool
YBIsDmlCommandTag(CommandTag command_tag)
{
	return (command_tag == CMDTAG_UPDATE ||
			command_tag == CMDTAG_INSERT ||
			command_tag == CMDTAG_DELETE);
}

static bool
YBIsTransactionControlCommandTag(CommandTag command_tag)
{
	return (command_tag == CMDTAG_COMMIT ||
			command_tag == CMDTAG_ROLLBACK ||
			command_tag == CMDTAG_COMMIT_PREPARED ||
			command_tag == CMDTAG_ROLLBACK_PREPARED ||
			command_tag == CMDTAG_BEGIN ||
			command_tag == CMDTAG_START_TRANSACTION ||
			command_tag == CMDTAG_SAVEPOINT ||
			command_tag == CMDTAG_RELEASE);
}

typedef enum YbRetryKind
{
	YB_RETRY_NONE,
	YB_RETRY_STATEMENT,			/* retry just the statement (READ COMMITTED) */
	YB_RETRY_TRANSACTION,		/* restart the whole transaction */
} YbRetryKind;

/*
 * Records whether a portal from an earlier statement in this transaction is
 * still open. This is relevant in determining whether the transaction can be
 * retried. This is recorded before the first attempt because portals the failed
 * attempt itself created (PL/pgSQL loops and cursors) must be dropped by the
 * restart and not block it.
 */
static bool yb_open_portal_at_stmt_start = false;

/*
 * A whole-transaction retry aborts the transaction, which takes the session
 * back to where the last transaction ended, BEGIN undone too. So the main
 * loop copies each message it reads, whole, starting afresh with each message
 * read while no transaction is open. On a retry the copy holds exactly the
 * messages that rebuild what the abort undid; the main loop reads them again,
 * through the same code that read them the first time.
 *
 * The replay handles only a transaction whose failing statement is its first
 * statement other than BEGIN; once another statement has finished, the retry
 * is refused. So the copy stops growing then, and the statement retry's saved
 * output position is the right one to drop back to.
 *
 * The phases of one transaction, and what moves between them:
 *
 *   RECORDING      the copy grows by each message read.
 *     -> CLOSED     a statement other than BEGIN finishes.
 *     -> REQUESTED  the first such statement fails and can be retried: the
 *                   wrapper rethrows the error.
 *   CLOSED         nothing more is copied, and a failure is not retried.
 *   REQUESTED      the error handler skips the error report, aborts, and
 *                  turns the copy into the replay queue (YbAbortForReplay).
 *     -> REPLAYING_BEGIN
 *   REPLAYING_BEGIN  ReadCommand returns the queued messages, which are
 *                  copied again. These are BEGIN's, whose replies the client
 *                  may already have, so whereToSendOutput is DestNone.
 *     -> REPLAYING  the replay reaches the statement's first message
 *                   (stmt_start): whereToSendOutput is the client's again.
 *   REPLAYING      the statement's messages run again with their replies.
 *     -> RECORDING  the failed statement starts again, and it can fail and
 *                   be retried again.
 *
 * From the abort until the failed statement has run again, every transaction
 * that starts gets the carried state (see YbReplayState.carrying), including
 * a catalog refresh's, which the main loop runs between messages.
 *
 * A message read while no transaction is open starts an empty copy, in
 * RECORDING unless a replay is running. So messages that never ran, such as
 * those an aborted transaction block rejects or those skipped until Sync
 * after an error, never reach a later transaction's replay.
 */
typedef enum YbReplayPhase
{
	YB_REPLAY_RECORDING,
	YB_REPLAY_CLOSED,
	YB_REPLAY_REQUESTED,
	YB_REPLAY_REPLAYING_BEGIN,
	YB_REPLAY_REPLAYING,
} YbReplayPhase;

typedef struct YbReplayState
{
	StringInfo	input;			/* the copy; NULL until the first message */
	StringInfo	replay;			/* during a replay, the copy being read
								 * again; cursor is the next message */
	YbReplayPhase phase;

	/*
	 * Where the statement's messages start in the copy, -1 until the first
	 * message that is not BEGIN's, Sync or Flush, and the output position
	 * then. The client may already have the replies to the messages before
	 * it, which are BEGIN's, so the replay runs those without replies. From
	 * there on, a reply that reaches the client counts as sent data, which
	 * refuses the retry; so on a retry every later reply is still in the send
	 * buffer, and the replay drops them and lets each message reply again.
	 */
	int			stmt_start;
	size_t		stmt_output_pos;
	int			replay_begin_end;	/* stmt_start of the copy being replayed */
	CommandDest client_dest;	/* whereToSendOutput outside REPLAYING_BEGIN */

	/*
	 * Carried from the aborted transaction into the replayed one. now() must
	 * stay the time the client's transaction began.
	 */
	TimestampTz xact_start_timestamp;
	bool		is_read_restart;
	int			attempt;		/* the failed attempt's number */

	/*
	 * When statement_timeout and transaction_timeout expire for the failed
	 * statement's transaction, 0 for one that is not running. A replay would
	 * otherwise start both timers again, so a statement that keeps failing
	 * could run for many times its timeout; the in-place restart keeps one
	 * timer of each for all attempts.
	 */
	TimestampTz statement_deadline;
	TimestampTz transaction_deadline;

	/*
	 * From the retry's abort until the failed statement has run again:
	 * every transaction that starts meanwhile gets the carried state, and the
	 * timers keep the deadlines above. That spans the replayed statement's
	 * own start, which comes after the phase is back to RECORDING.
	 */
	bool		carrying;

	/*
	 * The replayed statement is running. A transaction that ends meanwhile is
	 * the replayed one (a procedure's COMMIT, for example), so the carried
	 * state ends with it: the next transaction is a new one.
	 */
	bool		in_replayed_stmt;
} YbReplayState;

/*
 * Each message in the copy: this header, then the body. ReadCommand returns
 * a replayed message without SocketBackend, so the copy keeps the two values
 * SocketBackend set when it read the message the first time.
 */
typedef struct YbCopiedMessage
{
	int			type;
	int			len;
	bool		extended;		/* doing_extended_query_message */
	bool		batched;		/* YbIsBatchedExecution() */
} YbCopiedMessage;

static YbReplayState yb_replay;

/*
 * Design/rationale for query-layer retries: see the README in this directory.
 */
static YbRetryKind
yb_is_retry_possible(ErrorData *edata, int attempt,
					 const YBQueryRetryData *retry_data)
{
	CommandTag	command_tag;
	YbRetryKind retry_kind = YB_RETRY_NONE;

	if (yb_debug_log_internal_restarts)
		ereport(LOG,
				(errmsg("error details: edata->message=%s, edata->filename=%s, "
						"edata->lineno=%d, edata->sqlerrcode=%s",
						edata->message, edata->filename, edata->lineno,
						unpack_sql_state(edata->sqlerrcode)),
				 edata->detail ? errdetail("%s", edata->detail) : 0,
				 edata->detail_log ? errdetail_log("%s", edata->detail_log) : 0,
				 edata->hint ? errhint("%s", edata->hint) : 0,
				 edata->context ? errcontext("%s", edata->context) : 0));

	if (!IsYugaByteEnabled())
	{
		if (yb_debug_log_internal_restarts)
			elog(LOG, "query layer retry isn't possible, YB is not enabled");
		return YB_RETRY_NONE;
	}

	/*
	 * kConflict and kReadRestartRequired are retried by restarting the whole
	 * transaction in case of Repeatable Read and Serializable isolation
	 * levels. In case of Read Committed isolation, these are retried by
	 * undoing and retrying just the statement that failed.
	 */
	bool		is_read_restart_error = edata->sqlerrcode == ERRCODE_YB_RESTART_READ;
	bool		is_conflict_error = edata->sqlerrcode == ERRCODE_YB_TXN_CONFLICT;

	/*
	 * Retrying kDeadlock and kAborted errors require restart of the whole
	 * transaction. They can't be retried by just retrying the statement that
	 * failed.
	 */
	bool		is_deadlock_error = edata->sqlerrcode == ERRCODE_YB_DEADLOCK;
	bool		is_aborted_error = edata->sqlerrcode == ERRCODE_YB_TXN_ABORTED;

	if (!is_read_restart_error && !is_conflict_error && !is_deadlock_error && !is_aborted_error)
	{
		if (yb_debug_log_internal_restarts)
			elog(LOG, "query layer retry isn't possible, txn error isn't one of "
				 "kConflict/kReadRestart/kDeadlock/kAborted");
		return YB_RETRY_NONE;
	}

	if (IsYBReadCommitted() && IsTransactionBlock() && (is_conflict_error || is_read_restart_error))
		retry_kind = YB_RETRY_STATEMENT;
	else
		retry_kind = YB_RETRY_TRANSACTION;

	/* Only one of detail_log or detail can be set */
	if (edata->detail_log)
		edata->detail_log = psprintf("%s [%s]", edata->detail_log,
									 yb_fetch_effective_transaction_isolation_level());
	else if (edata->detail)
		edata->detail = psprintf("%s [%s]", edata->detail,
								 yb_fetch_effective_transaction_isolation_level());

	if (yb_is_multi_statement_query)
	{
		const char *retry_err = ("query layer retries aren't supported for "
								 "multi-statement queries issued via the "
								 "simple query protocol, upvote github issue "
								 "#21833 if you want this");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * When retrying read committed transactions with best-effort in case of deadlock/ abort errors,
	 * note that we can't rollback and retry just the current statement as we do in read committed for
	 * kReadRestart and kConflict errors (see yb_attempt_to_retry_on_error()). There are 2 reasons
	 * for this:
	 *
	 * 1) The txn has already been aborted (directly or for breaking the deadlock).
	 * 2) For deadlock errors, even if we were to somehow ensure in docdb that the transaction is not
	 *    aborted but just removed from the wait queue to avoid (1), we can't differentiate if locks
	 *    acquired by this transaction that are part of the deadlock cycle were acquired in a previous
	 *    statement or the current statement. If acquired in a previous statement, retrying the
	 *    current statement is of no use. If acquired in the current statement, a restart could help
	 *    in resolving the deadlock since the acquired locks would be released in the retry.
	 *
	 * So, we need to restart the whole transaction if we want to retry kDeadlock/kAborted errors.
	 * And we can only do that if YBIsDataSent() is false because we can't retry the transaction if
	 * some data has already been sent to the external client as part of this transaction.
	 */
	if (IsYBReadCommitted() && (is_deadlock_error || is_aborted_error) && YBIsDataSent())
	{
		const char *retry_err = "";

		retry_err = psprintf("%s %s %s",
							 "query layer retry isn't possible, READ COMMITTED transaction was aborted",
							 (is_deadlock_error ? "to break a deadlock cycle" : ""),
							 "and some data was already sent to the user");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * This check is not strictly necessary.
	 * However, recommend read committed isolation level when
	 * increasing ysql_output_buffer_size is ineffective.
	 *
	 * This scenario is retryable if isolation is read committed instead.
	 */
	if (!IsYBReadCommitted() && YBIsDataSent() && !YBIsDataSentForCurrQuery())
	{
		const char *retry_err = "";

		retry_err = psprintf("query layer retry isn't possible because "
							 "this is not the first command in the "
							 "transaction. Consider using READ COMMITTED "
							 "isolation level.");
		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * In REPEATABLE READ and SERIALIZABLE isolation levels, retrying involves restarting the whole
	 * transaction. So, we can only retry if no data has been sent to the external client as part of
	 * the current transaction.
	 *
	 * In READ COMMITTED, we can perform retries even if data has been sent as part of the txn, but
	 * not if data has been sent as part of the current query. This is because in RC, we just have
	 * to retry the query, and not the whole transaction.
	 */
	if ((!IsYBReadCommitted() && YBIsDataSent()) ||
		(IsYBReadCommitted() && YBIsDataSentForCurrQuery()))
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "data was already transferred, consider increasing "
								 "the tserver gflag ysql_output_buffer_size");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * In batch processing using the extended query protocol, YBIsDataSent() /
	 * YBIsDataSentForCurrQuery() can be false even if earlier mutation statements have been
	 * processed. Unless it's the first statement of the batch, we cannot retry the current
	 * statement. If we do, we will lose the mutations from earlier statements (this is true
	 * irrespective of whether the retry is done by restarting the whole transaaction in RR/SR
	 * isolation, or by rolling back to the previous internal savepoint in RC).
	 */
	if (YbIsBatchedExecution() && (GetCurrentCommandId(false) > FirstCommandId))
	{
		const char *retry_err = ("query layer retries aren't supported when "
								 "executing non-first statement in batch, "
								 "will be unable to replay earlier commands");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * A transaction restart drops all of the transaction's portals, since their
	 * resource owners are freed. Portals opened by an earlier statement could
	 * still be executed later in the transaction, so refuse to restart the
	 * transaction rather than lose them.
	 *
	 * TODO(#36726): in READ COMMITTED, the refusal passes the original error,
	 * typically a serialization failure (40001), on to the application.
	 * PostgreSQL never raises that error in READ COMMITTED: a statement that
	 * hits a concurrently updated row re-reads it and continues. YSQL keeps
	 * that guarantee by retrying such errors itself (#37968), so READ
	 * COMMITTED applications are usually written without retry logic, and
	 * this error reaches the user as a failure.
	 */
	if (yb_open_portal_at_stmt_start && retry_kind == YB_RETRY_TRANSACTION)
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "a portal or cursor opened by an earlier "
								 "statement would not survive the "
								 "transaction restart");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	if (!yb_enable_legacy_transaction_restart &&
		retry_kind == YB_RETRY_TRANSACTION &&
		yb_replay.phase == YB_REPLAY_CLOSED)
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "a statement other than BEGIN ran earlier "
								 "in the transaction");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * If a non-atomic (in-procedure) COMMIT has been executed during this
	 * top-level query (e.g., inside a CALL or DO block), we cannot safely
	 * retry. Retrying would re-execute the entire CALL/DO from the beginning,
	 * but the already-committed work would persist, potentially leading to
	 * duplicate inserts or other incorrect behavior.
	 *
	 * The GUC yb_enable_retry_after_non_atomic_commit can be set to true to
	 * revert to the old behavior if a customer depends on it.
	 */
	if (yb_is_non_atomic_commit_done && !yb_enable_retry_after_non_atomic_commit)
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "a COMMIT has already been executed inside "
								 "the stored procedure or DO block. Retrying "
								 "would re-execute already-committed work. "
								 "Set yb_enable_retry_after_non_atomic_commit "
								 "to true to override.");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * In READ COMMITTED isolation, if the current statement is a DDL, then we
	 * don't support retrying it, if transactional DDL is enabled. This is
	 * because we don't support savepoint rollback for DDLs, so we can't rely
	 * on that mechanism to perform statement level retries.
	 */
	if (IsYBReadCommitted() &&
		YBIsDdlTransactionBlockEnabled() &&
		YBIsCurrentStmtDdl())
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "retrying DDL statements are not supported in "
								 "READ COMMITTED isolation level when "
								 "transactional DDL is enabled. If object "
								 "locking is enabled, kConflict and "
								 "kReadRestart errors won't occur.");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	if (attempt >= yb_max_query_layer_retries)
	{
		const char *retry_err = psprintf("yb_max_query_layer_retries set to %d are exhausted",
										 yb_max_query_layer_retries);

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	if (!retry_data)
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "the retry data is missing");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/* can only restart SELECT queries */
	if (!retry_data->query.query_string)
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "the query string is missing");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	command_tag = retry_data->query.command_tag;

	/*
	 * EXECUTE and EXPLAIN only wrap another statement, and retriability is a
	 * property of that statement, so resolve the tag down to it. For EXPLAIN
	 * without ANALYZE the wrapped statement never runs, so deciding by its tag
	 * is conservative.
	 */
	if (command_tag == CMDTAG_EXECUTE || command_tag == CMDTAG_EXPLAIN)
	{
		List	   *parsetree_list = yb_parse_query_silently(retry_data->query.query_string);
		Node	   *stmt;

		if (parsetree_list == NIL)
		{
			const char *retry_err = psprintf("query layer retry isn't possible because "
											 "the %s command could not be parsed",
											 GetCommandTagName(command_tag));

			edata->message = psprintf("%s (%s)", edata->message, retry_err);
			if (yb_debug_log_internal_restarts)
				elog(LOG, "%s", retry_err);
			return YB_RETRY_NONE;
		}

		/* Multi-statement queries were rejected above. */
		Assert(list_length(parsetree_list) == 1);
		stmt = linitial_node(RawStmt, parsetree_list)->stmt;
		Assert(stmt != NULL);

		/* EXPLAIN EXECUTE has both wrappers, so peel EXPLAIN off first. */
		if (IsA(stmt, ExplainStmt))
		{
			stmt = ((ExplainStmt *) stmt)->query;
			Assert(stmt != NULL);
		}

		if (IsA(stmt, ExecuteStmt))
		{
			PreparedStatement *prepared_stmt =
				FetchPreparedStatement(((ExecuteStmt *) stmt)->name,
									   false /* throwError */ );

			if (prepared_stmt == NULL)
			{
				const char *retry_err = ("query layer retry isn't possible because "
										 "the prepared statement for the EXECUTE "
										 "command could not be found");

				edata->message = psprintf("%s (%s)", edata->message, retry_err);
				if (yb_debug_log_internal_restarts)
					elog(LOG, "%s", retry_err);
				return YB_RETRY_NONE;
			}
			command_tag = prepared_stmt->plansource->commandTag;
		}
		else
		{
			/* EXPLAIN of a statement other than EXECUTE. */
			command_tag = CreateCommandTag(stmt);
		}
	}

	/*
	 * NB: command_tag comes from the raw parse tree, so all SELECT variants
	 * (including FOR UPDATE/SHARE/...) arrive here as plain CMDTAG_SELECT.
	 */
	bool		is_read = command_tag == CMDTAG_SELECT;
	bool		is_dml = YBIsDmlCommandTag(command_tag);

	if (command_tag == CMDTAG_COPY || command_tag == CMDTAG_COPY_FROM ||
		command_tag == CMDTAG_ANALYZE ||
		YBIsTransactionControlCommandTag(command_tag))
	{
		const char *retry_err = psprintf("query layer retries not possible for %s commands",
										 GetCommandTagName(command_tag));

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);

		return YB_RETRY_NONE;
	}

	/*
	 * Supported retries:
	 *
	 * 1. READ COMMITTED:
	 *    a. kConflict/kDeadlock/kAborted: any command tag retried
	 *       (historical RC behavior).
	 *    b. kReadRestart: SELECT/INSERT/UPDATE/DELETE, plus CALL/DO whose
	 *       body ran only the same four statements or nested CALL/DO
	 *       (extendable via yb_extra_commands_to_retry_in_proc). Other
	 *       top-level tags are retried only if listed in
	 *       yb_extra_commands_to_retry.
	 *
	 * EXECUTE and EXPLAIN are resolved above to the tag of the statement they
	 * wrap, so they follow that statement's rule rather than their own.
	 *
	 * 2. REPEATABLE READ / SERIALIZABLE:
	 *    For all error kinds, only SELECT/INSERT/UPDATE/DELETE retry by
	 *    default. CALL/DO and other tags retry only if listed in
	 *    yb_extra_commands_to_retry; when CALL/DO is opted in, the
	 *    proc-retriability gate still applies (body must be safe to
	 *    re-execute, tracked by SPI as YbProcRetryBlocked()).
	 */
	if (command_tag == CMDTAG_CALL || command_tag == CMDTAG_DO)
	{
		bool		rc_carveout = (IsYBReadCommitted() && !is_read_restart_error);
		bool		opted_in = (yb_extra_commands_to_retry != NULL &&
								yb_extra_commands_to_retry[command_tag]);

		if (!IsYBReadCommitted() && !opted_in)
		{
			const char *retry_err = psprintf("query layer retry isn't possible because "
											 "retry of %s has not been validated.",
											 GetCommandTagName(command_tag));

			edata->message = psprintf("%s (%s)", edata->message, retry_err);
			if (yb_debug_log_internal_restarts)
				elog(LOG, "%s", retry_err);
			return YB_RETRY_NONE;
		}

		if (!rc_carveout && YbProcRetryBlocked())
		{
			const char *stmt_kind = (command_tag == CMDTAG_CALL ?
									 "CALL" : "DO block");
			const char *user_err = psprintf("query layer retry isn't possible because the "
											"%s executed a statement whose retry behavior "
											"has not been validated.",
											stmt_kind);

			edata->message = psprintf("%s (%s)", edata->message, user_err);
			if (yb_debug_log_internal_restarts)
				elog(LOG, "%s", user_err);
			return YB_RETRY_NONE;
		}
	}
	else if (!(is_read || is_dml))
	{
		bool		rc_carveout = (IsYBReadCommitted() && !is_read_restart_error);
		bool		opted_in = (yb_extra_commands_to_retry != NULL &&
								yb_extra_commands_to_retry[command_tag]);

		if (!rc_carveout && !opted_in)
		{
			const char *retry_err = psprintf("query layer retry isn't possible because "
											 "retry of %s has not been validated.",
											 GetCommandTagName(command_tag));

			edata->message = psprintf("%s (%s)", edata->message, retry_err);
			if (yb_debug_log_internal_restarts)
				elog(LOG, "%s", retry_err);
			return YB_RETRY_NONE;
		}
	}

	/*
	 * A write that skipped the intents DB cannot be undone by rolling back to
	 * an internal savepoint or by restarting the transaction, so it blocks a
	 * retry whatever the statement is. It is checked last because it is a
	 * property of the transaction rather than of this statement: a statement
	 * that is already unretriable for a reason of its own - its command tag,
	 * the retry limit, data already sent to the client - reports that reason,
	 * which tells the user more than the fastpath write does.
	 */
	if (YBHasSkippedIntentsWrite())
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "we have skipped intents write");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	/*
	 * With transactional DDL, a statement whose transaction changed the catalog
	 * can't be retried, except in READ COMMITTED within a transaction block.
	 * That is a statement whose transaction has DDL transaction state: a DDL,
	 * a statement that runs one (such as a DO block or a function call), or
	 * one that registers a catalog change through YBAddDdlTxnState without a
	 * DDL statement (such as the statistics restore functions, or a write to
	 * the hint table, whose trigger bumps the catalog version).
	 *
	 * Outside a transaction block in any isolation level, and in a REPEATABLE
	 * READ or SERIALIZABLE block, the legacy retry (yb_restart_transaction,
	 * with yb_enable_legacy_transaction_restart on) starts a new DocDB
	 * transaction without aborting the PG-side transaction, and no
	 * internal subtransaction is open for it to roll back. So nothing discards
	 * the relcache and catcache entries built from the failed attempt's catalog
	 * changes, which DocDB has discarded, and the re-run can write inconsistent
	 * catalog entries (#37717) or fail on other state the failed attempt left
	 * behind. In a READ COMMITTED block, the statement runs in an internal
	 * subtransaction, and both retry paths roll it back first
	 * (yb_restart_current_stmt, and YBCRestartWriteTransaction in
	 * yb_restart_transaction), which discards the statement's own PG-side
	 * state; a commit-time error there comes from a COMMIT statement, which is
	 * never retried. Catalog changes from an earlier statement of a READ
	 * COMMITTED block are not covered when kDeadlock or kAborted restarts the
	 * whole transaction, a case refused above only once output has been sent
	 * (#37930). The default retry aborts the PG-side transaction, which
	 * discards those cache entries; the refusal applies to it as well.
	 *
	 * YBIsCurrentStmtDdl() is not enough: it is cleared once the DDL statement
	 * finishes, before the rest of the statement and before the commit, and
	 * the error may come from either. Nor is
	 * YBGetDdlUseRegularTransactionBlock() alone: the DDL transaction state is
	 * cleared before the commit RPC, so it misses an error from that RPC;
	 * YBIsDdlTxnBlockCommitInProgress() covers that window.
	 *
	 * Like the skipped-intents check above, this is a property of the
	 * transaction, so it comes after the statement's own reasons.
	 */
	if (YBIsDdlTransactionBlockEnabled() &&
		!(IsYBReadCommitted() && IsTransactionBlock()) &&
		(YBGetDdlUseRegularTransactionBlock() ||
		 YBIsDdlTxnBlockCommitInProgress()))
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "the statement changed the catalog (for "
								 "example, it ran DDL), and retrying it would "
								 "redo that without aborting the failed "
								 "attempt");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

	return retry_kind;
}

/*
 * Collect data necessary for yb_attempt_to_retry_on_error invocation.
 */
static YBQueryRetryData *
yb_collect_portal_restart_data(const char *portal_name)
{
	Portal		portal = GetPortalByName(portal_name);

	if (!PortalIsValid(portal))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_CURSOR),
				 errmsg("portal \"%s\" does not exist", portal_name)));

	Assert(!strcmp(portal->name, portal_name));

	YBQueryRetryData *result = palloc(sizeof(YBQueryRetryData));

	result->portal_name = portal->name;
	result->query.query_string = portal->sourceText;
	result->query.command_tag = portal->commandTag;
	return result;
}

/*
 * The next two functions yb_clear_portal_before_restart and
 * yb_restart_portal_after_clear performs portal restart and prepares it for
 * re-execution.
 *
 * This allows us to reuse portal's MemoryContext, which contains,
 * among other things, bound variables.
 * Some of them might be pointers to a memory within the same context
 * (e.g. arrays), so it's important to preserve the context as-is instead of
 * e.g. copying it into a fresh portal.
 *
 * Our goal is to emulate what would PortalDrop + CreatePortal do,
 * but instead of actually destroying/creating a portal, we're going to
 * reuse an existing one.
 *
 * The yb_clear_portal_before_restart function is a selective copy-paste from
 * PortalDrop routine.
 * Original comments are preserved, even though some of the described use cases
 * are not applicable here.
 */
static void
yb_clear_portal_before_restart(Portal portal)
{
	Assert((portal) != NULL);
	Assert(!portal->portalPinned);
	Assert(portal->status != PORTAL_ACTIVE);

	if (yb_debug_log_internal_restarts)
		elog(LOG, "Restarting portal %s for retry", portal->name);

	/*
	 * Allow portalcmds.c to clean up the state it knows about, in particular
	 * shutting down the executor if still active.  This step potentially runs
	 * user-defined code so failure has to be expected.  It's the cleanup
	 * hook's responsibility to not try to do that more than once, in the case
	 * that failure occurs and then we come back to drop the portal again
	 * during transaction abort.
	 *
	 * Note: in most paths of control, this will have been done already in
	 * MarkPortalDone or MarkPortalFailed.  We're just making sure.
	 */
	if ((portal->cleanup) != NULL)
	{
		portal->cleanup(portal);
		portal->cleanup = NULL;
	}

	/*
	 * If portal has a snapshot protecting its data, release that.  This needs
	 * a little care since the registration will be attached to the portal's
	 * resowner; if the portal failed, we will already have released the
	 * resowner (and the snapshot) during transaction abort.
	 */
	if (portal->holdSnapshot)
	{
		if (portal->resowner)
			UnregisterSnapshotFromOwner(portal->holdSnapshot,
										portal->resowner);
		portal->holdSnapshot = NULL;
	}

	/*
	 * Release any resources still attached to the portal.  There are several
	 * cases being covered here:
	 *
	 * Top transaction commit (indicated by isTopCommit): normally we should
	 * do nothing here and let the regular end-of-transaction resource
	 * releasing mechanism handle these resources too.  However, if we have a
	 * FAILED portal (eg, a cursor that got an error), we'd better clean up
	 * its resources to avoid resource-leakage warning messages.
	 *
	 * Sub transaction commit: never comes here at all, since we don't kill
	 * any portals in AtSubCommit_Portals().
	 *
	 * Main or sub transaction abort: we will do nothing here because
	 * portal->resowner was already set NULL; the resources were already
	 * cleaned up in transaction abort.
	 *
	 * Ordinary portal drop: must release resources.  However, if the portal
	 * is not FAILED then we do not release its locks.  The locks become the
	 * responsibility of the transaction's ResourceOwner (since it is the
	 * parent of the portal's owner) and will be released when the transaction
	 * eventually ends.
	 */
	if (portal->resowner)
	{
		bool		isCommit = (portal->status != PORTAL_FAILED);

		ResourceOwnerRelease(portal->resowner,
							 RESOURCE_RELEASE_BEFORE_LOCKS,
							 isCommit, false);
		ResourceOwnerRelease(portal->resowner,
							 RESOURCE_RELEASE_LOCKS,
							 isCommit, false);
		ResourceOwnerRelease(portal->resowner,
							 RESOURCE_RELEASE_AFTER_LOCKS,
							 isCommit, false);
		ResourceOwnerDelete(portal->resowner);
	}
	portal->resowner = NULL;

	/*
	 * Delete tuplestore if present.  We should do this even under error
	 * conditions; since the tuplestore would have been using cross-
	 * transaction storage, its temp files need to be explicitly deleted.
	 */
	if (portal->holdStore)
	{
		MemoryContext oldcontext;

		oldcontext = MemoryContextSwitchTo(portal->holdContext);
		tuplestore_end(portal->holdStore);
		MemoryContextSwitchTo(oldcontext);
		portal->holdStore = NULL;
	}

	/* delete tuplestore storage, if any */
	if (portal->holdContext)
	{
		MemoryContextDelete(portal->holdContext);
		portal->holdContext = NULL;
	}

	/*
	 * Release child memory contexts (e.g. executor state) from the
	 * previous execution attempt.  The portal's own portalContext is
	 * preserved so that bound parameters survive the restart, but the
	 * children hold executor state that will be recreated by PortalStart
	 * during re-execution.  Without this, each transparent transaction
	 * restart leaks the old EState and its YB-side objects (PgDml,
	 * PgDocOp, DocResultStream, RefCntBuffers), causing multi-GB memory
	 * bloat on large-table UPDATEs that hit repeated read-restart
	 * conflicts.
	 */
	MemoryContextDeleteChildren(portal->portalContext);

	/*
	 * Fully detach portal from transaction to keep it alive in case of
	 * transaction restart
	 */
	portal->createSubid = InvalidSubTransactionId;
	portal->activeSubid = InvalidSubTransactionId;
}

/*
 * The yb_restart_portal_after_clear is a selective copy-paste from CreatePortal
 * routine.
 */
static void
yb_restart_portal_after_clear(Portal portal)
{
	Assert((portal) != NULL);

	/* create a resource owner for the portal */
	portal->resowner = ResourceOwnerCreate(CurTransactionResourceOwner,
										   "Portal");

	/* initialize portal fields that don't start off zero */
	portal->status = PORTAL_NEW;
	portal->cleanup = PortalCleanup;
	portal->createSubid = GetCurrentSubTransactionId();
	portal->activeSubid = portal->createSubid;
	portal->strategy = PORTAL_MULTI_QUERY;
	portal->cursorOptions = CURSOR_OPT_NO_SCROLL;
	portal->atStart = true;
	portal->atEnd = true;		/* disallow fetches until query is set */
	portal->visible = true;
	portal->creation_time = GetCurrentStatementStartTimestamp();

	/* -------------------------------------------------------------------------
	 * YB NOTE:
	 *
	 * Now that our portal looks like a fresh one, time to prepare and start it.
	 */

	/*
	 * No need for GetCachedPlan + PortalDefineQuery routine, everything is in
	 * place already.
	 *
	 * But we would still need to acquire all necessary object locks again.
	 */
	YBAcquireExecutorLocksForRetry(portal->stmts);
	portal->status = PORTAL_DEFINED;
	PortalStart(portal, portal->portalParams, 0 /* eflags */ , InvalidSnapshot);

	/*
	 * no need to call PortalSetResultFormat either - formats array is already
	 * set
	 */
}

static long
yb_get_sleep_usecs_on_txn_conflict(int attempt)
{
	/* Use exponential backoff to calculate the sleep duration. */
	if (!*YBCGetGFlags()->ysql_sleep_before_retry_on_txn_conflict)
		return 0;

	/*
	 * While the guc variables are being changed, RetryMaxBackoffMsecs can be
	 * smaller than RetryMinBackoffMsecs. Return RetryMaxBackoffMsecs in this
	 * case.
	 */
	if (RetryMaxBackoffMsecs <= RetryMinBackoffMsecs)
		return RetryMaxBackoffMsecs;

	if (RetryMaxBackoffMsecs == 0 || RetryMinBackoffMsecs == 0)
		return 0;

	return (long) (PowerWithUpperLimit(RetryBackoffMultiplier, attempt,
									   1.0 * RetryMaxBackoffMsecs / RetryMinBackoffMsecs) *
				   RetryMinBackoffMsecs * 1000);
}

static void
yb_maybe_sleep_on_txn_conflict(int attempt)
{
	if (YBIsWaitQueueEnabled())
		return;

	/*
	 * If transactions are leveraging the wait queue based infrastructure for
	 * blocking semantics on conflicts, they need not sleep with exponential
	 * backoff between retries. The wait queues ensure that the transaction's
	 * read/ write rpc which faced a kConflict error is unblocked only when all
	 * conflicting transactions have ended (either committed or aborted).
	 */
	pgstat_report_wait_start(WAIT_EVENT_YB_TXN_CONFLICT_BACKOFF);
	pg_usleep(yb_get_sleep_usecs_on_txn_conflict(attempt));
	pgstat_report_wait_end();
}

static void
yb_restart_current_stmt(int attempt, bool is_read_restart)
{
	if (yb_debug_log_internal_restarts)
		elog(LOG, "Rolling back and retrying current statement. Sub-txn id: %d to %d",
			 GetCurrentSubTransactionId(), GetCurrentSubTransactionId() + 1);

	/*
	 * TODO(Piyush): Perform foreign key reference cacahe cleanup
	 * and create tests that would fail without this.
	 */

	/*
	 * Rollback to the savepoint that was started in StartTransactionCommand()
	 * for READ COMMITTED isolation.
	 */

	/* TODO(read committed): remove this once the feature is GA */
	Assert(!strcmp(GetCurrentTransactionName(),
				   YB_READ_COMMITTED_INTERNAL_SUB_TXN_NAME));
	RollbackAndReleaseCurrentSubTransaction();
	YbBeginInternalSubTransactionForReadCommittedStatement();

	if (is_read_restart)
	{
		HandleYBStatus(YBCPgRestartReadPoint());
	}
	else
	{
		HandleYBStatus(YBCPgResetTransactionReadPoint(false));
		yb_maybe_sleep_on_txn_conflict(attempt);
	}
}

void
YbRecordInputMessage(int qtype, StringInfo msg, bool extended)
{
	YbCopiedMessage header = {
		.type = qtype,
		.len = msg->len,
		.extended = extended,
		.batched = YbIsBatchedExecution(),
	};

	if (qtype == EOF)
		return;

	if (!IsTransactionOrTransactionBlock())
	{
		if (yb_replay.input)
		{
			destroyStringInfo(yb_replay.input);
			yb_replay.input = NULL;
		}
		if (!YbIsReplaying())
			yb_replay.phase = YB_REPLAY_RECORDING;
		yb_replay.stmt_start = -1;
	}

	/*
	 * Only a client's messages over the protocol are replayed, and the
	 * legacy restart never replays. If the setting is turned off later in
	 * this transaction, the copy would lack its start, so it is closed.
	 */
	if ((whereToSendOutput != DestRemote &&
		 yb_replay.phase != YB_REPLAY_REPLAYING_BEGIN) ||
		yb_enable_legacy_transaction_restart)
	{
		if (yb_replay.phase == YB_REPLAY_RECORDING)
			yb_replay.phase = YB_REPLAY_CLOSED;
		return;
	}
	if (yb_replay.phase == YB_REPLAY_CLOSED)
		return;

	if (yb_replay.input == NULL)
	{
		MemoryContext oldcontext = MemoryContextSwitchTo(TopMemoryContext);

		yb_replay.input = makeStringInfo();
		MemoryContextSwitchTo(oldcontext);
	}
	if (yb_replay.stmt_start < 0 && qtype != PqMsg_Sync && qtype != PqMsg_Flush)
	{
		yb_replay.stmt_start = yb_replay.input->len;
		yb_replay.stmt_output_pos = YBGetOutputBufferPosition();
		YBSaveOutputBufferPosition(true /* sending_non_restartable_data */ );
	}
	appendBinaryStringInfo(yb_replay.input, (char *) &header, sizeof(header));
	appendBinaryStringInfo(yb_replay.input, msg->data, msg->len);
}

/* The replay's carried state no longer applies to new transactions. */
static void
yb_replay_stop_carrying(void)
{
	if (!yb_replay.carrying)
		return;
	yb_replay.carrying = false;
	YBCPgSetPreserveTxnStateForReplay(false);
}

/* Leaves REPLAYING_BEGIN: replies reach the client again. */
static void
yb_replay_end_begin(void)
{
	whereToSendOutput = yb_replay.client_dest;
	yb_replay.phase = YB_REPLAY_REPLAYING;
}

/*
 * The next message a replay runs again, if any; ReadCommand returns it
 * before it reads the client.
 */
bool
YbReadReplayedMessage(StringInfo inBuf, int *qtype, bool *extended)
{
	StringInfo	replay = yb_replay.replay;
	YbCopiedMessage header;

	if (replay == NULL)
		return false;
	if (yb_replay.phase == YB_REPLAY_REPLAYING_BEGIN &&
		replay->cursor >= yb_replay.replay_begin_end)
		yb_replay_end_begin();
	memcpy(&header, replay->data + replay->cursor, sizeof(header));
	replay->cursor += sizeof(header);
	resetStringInfo(inBuf);
	appendBinaryStringInfo(inBuf, replay->data + replay->cursor, header.len);
	replay->cursor += header.len;
	if (replay->cursor == replay->len)
	{
		destroyStringInfo(replay);
		yb_replay.replay = NULL;
	}
	YbSetIsBatchedExecution(header.batched);
	*qtype = header.type;
	*extended = header.extended;
	return true;
}

/* Whether the message being run is one a replay runs again. */
bool
YbIsReplaying(void)
{
	return yb_replay.phase == YB_REPLAY_REPLAYING_BEGIN ||
		yb_replay.phase == YB_REPLAY_REPLAYING;
}

/*
 * Called first by the main loop's error handler. Returns whether the error
 * is a retry's. Taking the request keeps an error inside the handler from
 * being taken for a retry again.
 *
 * Any other error during a replay ends it: the error is the reply to the
 * failed statement, so the rest of the queue is dropped. A cancel during the
 * replayed BEGIN, for example, would otherwise leave the failed statement's
 * Query message to run and reply after the error.
 */
bool
YbTakeReplayRequest(void)
{
	bool		requested = yb_replay.phase == YB_REPLAY_REQUESTED;

	if (yb_replay.phase == YB_REPLAY_REPLAYING_BEGIN)
		yb_replay_end_begin();
	if (YbIsReplaying() && yb_replay.replay)
	{
		destroyStringInfo(yb_replay.replay);
		yb_replay.replay = NULL;
	}
	if (requested || YbIsReplaying())
		yb_replay.phase = YB_REPLAY_RECORDING;
	if (!requested)
		yb_replay_stop_carrying();
	return requested;
}

/* The deadlines the timers keep during a replay; 0 when none applies. */
TimestampTz
YbReplayStatementDeadline(void)
{
	return yb_replay.carrying ? yb_replay.statement_deadline : 0;
}

TimestampTz
YbReplayTransactionDeadline(void)
{
	return yb_replay.carrying ? yb_replay.transaction_deadline : 0;
}

/*
 * Called by the main loop's error handler in place of its abort: save what
 * the next transaction carries over, abort the failed transaction, and start
 * the replay of the copy.
 */
void
YbAbortForReplay(void)
{
	if (yb_debug_log_internal_restarts)
		elog(LOG, "Restarting transaction by abort and replay of its input");

	/* Collect the read point's limits so the retry's reads are capped. */
	if (yb_replay.is_read_restart)
		HandleYBStatus(YBCPgRestartReadPoint());
	YBCPgSetPreserveTxnStateForReplay(true);
	yb_replay.xact_start_timestamp = GetCurrentTransactionStartTimestamp();
	YBRestoreOutputBufferPositionTo(yb_replay.stmt_output_pos);

	AbortOutOfAnyTransaction();

	/*
	 * The failed statement is the copy's last message, so an earlier replay
	 * has handed out, and freed, all of its messages by now. The main loop
	 * copies the messages again as it reads them.
	 */
	Assert(yb_replay.replay == NULL);
	yb_replay.replay = yb_replay.input;
	yb_replay.input = NULL;
	yb_replay.replay_begin_end = yb_replay.stmt_start;

	/* The ReadyForQuery the main loop sends after this handler too. */
	yb_replay.client_dest = whereToSendOutput;
	whereToSendOutput = DestNone;
	yb_replay.phase = YB_REPLAY_REPLAYING_BEGIN;
	yb_replay.carrying = true;

	/*
	 * A cancel, or a timeout, that arrives during the backoff or the replay
	 * is for the failed statement, which is still running. It must end that
	 * statement once it starts again, not a replayed message before it: an
	 * error there would leave the session without the replayed BEGIN's block
	 * or the replayed Parse's statement, and would follow the wrong message's
	 * protocol. So cancels wait until the failed statement starts again; see
	 * yb_exec_query_wrapper. An error before that resets the count.
	 */
	HOLD_CANCEL_INTERRUPTS();
}

/* Called when a transaction ends, before pggate ends it. */
void
YbReplayTransactionEnding(void)
{
	if (yb_replay.in_replayed_stmt)
		yb_replay_stop_carrying();
}

/* Called when a transaction starts. */
void
YbApplyRetryStartTimestamp(void)
{
	/*
	 * Before pggate's transaction begins, which takes this start time: the
	 * deadlock detector aborts the youngest transaction by it, and the wait
	 * queue orders waiters by it, so the new transaction keeps the old one's.
	 */
	if (yb_replay.carrying)
		YbSetCurrentTransactionStartTimestamp(yb_replay.xact_start_timestamp);
}


static void
yb_restart_transaction(int attempt, bool is_read_restart)
{
	if (yb_debug_log_internal_restarts)
		elog(LOG, "Restarting transaction");

	/*
	 * Clean up pending deletes from the failed attempt. Since we are restarting
	 * the transaction from the beginning, any physical files scheduled for deletion
	 * (atCommit=true) should be forgotten, and any physical files created
	 * (atCommit=false) should be deleted.
	 */
	smgrDoPendingDeletes(false);

	/*
	 * The txn might or might not have performed writes. Reset the state in
	 * either case to avoid checking/tracking if a write could have been
	 * performed.
	 *
	 * TODO (#28196): Explore if we can do a full reset of the PG-side transaction state.
	 */
	YBCRestartWriteTransaction();

	if (is_read_restart)
	{
		YBCRestartTransaction();
	}
	else
	{
		/*
		 * Retry the transaction by recreating the YB state for the transaction without
		 * changing/ resetting the Pg-side transaction. This call preserves the priority of the current
		 * YB transaction so that when we retry, we re-use the same priority for the new YB transaction.
		 * Note that priorities are only used for Fail-on-Conflict concurrency control mode.
		 */
		YBCRecreateTransaction();

		/*
		 * YBCRestartWriteTransaction() above already rolled back any open
		 * PG-side subtransactions, including the per-statement RC internal
		 * subtxn. With the YB-side transaction recreated, re-register a fresh
		 * RC internal subtxn so the subsequent retry attempt has the savepoint
		 * the statement-undo path (yb_restart_current_stmt) expects.
		 */
		if (IsTransactionBlock() && IsYBReadCommitted())
			YbBeginInternalSubTransactionForReadCommittedStatement();

		yb_maybe_sleep_on_txn_conflict(attempt);
	}
}

static void
yb_prepare_transaction_for_retry(int attempt, bool is_read_restart, YbRetryKind retry_kind)
{
	Assert(retry_kind != YB_RETRY_NONE);

	if (retry_kind == YB_RETRY_STATEMENT)
	{
		/*
		 * If using RC, we can retry the failed statement by just undoing it
		 * instead of restarting the whole transaction. This is not possible if the
		 * transaction is already aborted which happens in case of a
		 * kAbort/kDeadlock error.
		 *
		 * The undo is done by rolling back to the internal savepoint registered
		 * before executing any statement in a RC transaction block.
		 */
		yb_restart_current_stmt(attempt, is_read_restart);
	}
	else
	{
		/*
		 * In this case the txn is restarted, which can be done since we haven't
		 * executed even the first statement fully and no data has been sent to
		 * the client.
		 */
		yb_restart_transaction(attempt, is_read_restart);
	}
}

static bool
yb_is_retryable_error(YbTxnError kind)
{
	if (kind == YB_TXN_CONFLICT || kind == YB_TXN_RESTART_READ ||
		kind == YB_TXN_DEADLOCK || kind == YB_TXN_ABORTED)
		return true;

	return false;
}

static void
yb_perform_retry_on_error(int attempt, ErrorData *edata,
						  const char *portal_name, YbRetryKind retry_kind)
{
	if (yb_debug_log_internal_restarts)
		ereport(LOG, (errmsg("performing query layer retry, attempt number %d", attempt)));

	YbTxnError txn_error_kind = YbSqlErrorCodeToTransactionError(edata->sqlerrcode);

	if (!yb_is_retryable_error(txn_error_kind))
	{
		Assert(false);
		elog(ERROR, "unexpected txn error code: %d", edata->sqlerrcode);
	}

	YbIncrementRetryCount(txn_error_kind);

	if (retry_kind == YB_RETRY_TRANSACTION &&
		!yb_enable_legacy_transaction_restart)
	{
		/*
		 * Back off here, as the in-place restart does. A cancel that arrives
		 * from now on stays pending across the replay; see ReadCommand.
		 */
		if (txn_error_kind != YB_TXN_RESTART_READ)
			yb_maybe_sleep_on_txn_conflict(attempt);

		/* The main loop's error handler aborts and replays; see YbAbortForReplay. */
		yb_replay.statement_deadline =
			get_timeout_active(STATEMENT_TIMEOUT) ?
			get_timeout_finish_time(STATEMENT_TIMEOUT) : 0;
		yb_replay.transaction_deadline =
			get_timeout_active(TRANSACTION_TIMEOUT) ?
			get_timeout_finish_time(TRANSACTION_TIMEOUT) : 0;
		yb_replay.is_read_restart = txn_error_kind == YB_TXN_RESTART_READ;
		yb_replay.attempt = attempt;
		yb_replay.phase = YB_REPLAY_REQUESTED;
		ReThrowError(edata);
	}

	Portal		portal = portal_name ? GetPortalByName(portal_name) : NULL;

	if (portal)
	{
		yb_clear_portal_before_restart(portal);
		/*
		 * Portal is fully detached from current transaction now. It is
		 * necessary to manually drop it in case of error happening prior to
		 * the call of the yb_restart_portal_after_clear function.
		 */
	}

	PG_TRY();
	{
		yb_prepare_transaction_for_retry(attempt, txn_error_kind == YB_TXN_RESTART_READ,
										 retry_kind);
	}
	PG_CATCH();
	{
		/*
		 * Paranoid check that portal was not removed by the transaction
		 * restart routines.
		 */
		Assert(!portal || GetPortalByName(portal_name) == portal);

		if (portal && !portal->autoHeld && !portal->portalPinned)
			PortalDrop(portal, /* isTopCommit */ false);

		PG_RE_THROW();
	}
	PG_END_TRY();

	if (portal)
	{
		/*
		 * Paranoid check that portal was not removed by the transaction
		 * restart routines.
		 */
		Assert(GetPortalByName(portal_name) == portal);
		yb_restart_portal_after_clear(portal);
	}
	YBRestoreOutputBufferPosition();
	/* Presence of triggers pushes additional snapshots. Pop all of them. */
	PopAllActiveSnapshots();
}

/*
 * Process an error that happened during execution with expected expected
 * retriable errors. Prepares the re-execution if an error is restartable,
 * otherwise - rethrows the error.
 */
static void
yb_attempt_to_retry_on_error(int attempt, const YBQueryRetryData *retry_data,
							 MemoryContext exec_context)
{
	/*
	 * Switch the context back to the original one when server started
	 * processing user request.
	 */
	MemoryContextSwitchTo(exec_context);
	ErrorData  *edata = CopyErrorData();

	YbRetryKind retry_kind = yb_is_retry_possible(edata, attempt, retry_data);

	if (retry_kind != YB_RETRY_NONE)
	{
		/*
		 * We shouldn't be retrying schema version mismatches here.
		 * Those are handled separately in YBPrepareCacheRefreshIfNeeded.
		 */
		Assert(!YBTableSchemaVersionMismatchError(edata, NULL));

		FlushErrorState();
		yb_perform_retry_on_error(attempt, edata, retry_data->portal_name,
								  retry_kind);
	}
	else
	{
		/* if we shouldn't restart - propagate the error */
		ReThrowError(edata);
	}
}

typedef void (*YBFunctor) (const void *);

static void
yb_exec_query_wrapper_one_attempt(MemoryContext exec_context,
								  const YBQueryRetryData *retry_data,
								  YBFunctor functor,
								  const void *functor_context,
								  int attempt,
								  bool *retry)
{
	int			pending_notifies_mark = YbPendingNotifiesMark();

	elog(DEBUG2, "yb_exec_query_wrapper attempt %d for %s", attempt, retry_data->query.query_string);
	YBSaveOutputBufferPosition(!yb_is_begin_transaction(retry_data->query.command_tag));
	PG_TRY();
	{
		(*functor) (functor_context);
		/*
			* Stop retrying if successful. Note, break or return could not be
			* used here, they would prevent PG_END_TRY();
			*/
		*retry = false;
	}
	PG_CATCH();
	{
		YBResetOperationsBuffering();
		if (IsInParallelMode())
			YbClearParallelContexts();
		YBResetOperationTracking();
		yb_attempt_to_retry_on_error(attempt, retry_data, exec_context);
		YbRollbackPendingNotifiesTo(pending_notifies_mark);
	}
	PG_END_TRY();
}

/*
 * The query-layer retry loop. Design/rationale: see the README in this directory.
 */
static void
yb_exec_query_wrapper(MemoryContext exec_context,
					  const YBQueryRetryData *retry_data,
					  YBFunctor functor,
					  const void *functor_context)
{
	bool		retry = true;
	bool		is_begin = yb_is_begin_transaction(retry_data->query.command_tag);
	bool		replaying = YbIsReplaying();

	/* The failed statement, run again by a replay; see YbReplayState. */
	bool		is_replayed_stmt = replaying && !is_begin;

	/* BEGIN's messages come before the statement's; see stmt_start. */
	if (is_begin && !yb_is_multi_statement_query)
		yb_replay.stmt_start = -1;

	/*
	 * Resets the retry counter after each query execution.
	 * This is done to avoid the retry counts from being carried over to the next query.
	 * The retry counts are accumulated per query within pg_stat_statements.
	 * A replay keeps the counts, and the read limit caps its retry carried
	 * over, until the failed statement has run again, as a statement retried
	 * in this loop does.
	 */
	if (!replaying)
		YbResetRetryCounts();

	if (IsYugaByteEnabled() && !replaying)
		YBCPgResetRetryReadLimitCaps();

	/* The replay is over once the failed statement starts again. */
	if (is_replayed_stmt)
		yb_replay.phase = YB_REPLAY_RECORDING;

	/*
	 * Reset the flag that tracks whether a non-atomic (in-procedure) COMMIT
	 * has been executed. This flag is set in _SPI_commit() and checked in
	 * yb_is_retry_possible() to prevent unsafe retries of CALL/DO statements
	 * that have already committed work.
	 */
	yb_is_non_atomic_commit_done = false;

	yb_open_portal_at_stmt_start = YbHasOpenPortal(retry_data->portal_name);

	/*
	 * The replay is over once the failed statement has run again, however it
	 * ends: a caller such as the catalog version retry may catch its error
	 * and run it once more, and the main loop then never sees the error.
	 */
	PG_TRY();
	{
		/* The cancel held since the retry's abort ends this statement now. */
		if (is_replayed_stmt)
		{
			yb_replay.in_replayed_stmt = true;
			RESUME_CANCEL_INTERRUPTS();
			CHECK_FOR_INTERRUPTS();
		}

		for (int attempt = is_replayed_stmt ? yb_replay.attempt + 1 : 0; retry;
			 ++attempt)
		{
			yb_exec_query_wrapper_one_attempt(exec_context, retry_data, functor,
											  functor_context, attempt, &retry);
		}
	}
	PG_FINALLY();
	{
		if (is_replayed_stmt)
		{
			yb_replay.in_replayed_stmt = false;
			yb_replay_stop_carrying();
		}
	}
	PG_END_TRY();

	/* A Query message such as "BEGIN; INSERT ..." carries BEGIN's tag. */
	if (!is_begin || yb_is_multi_statement_query)
		YbReplayStatementFinished();
}

/* A statement other than BEGIN finished; see YbReplayState. */
void
YbReplayStatementFinished(void)
{
	yb_replay.phase = YB_REPLAY_CLOSED;
}

static void
yb_exec_simple_query_impl(const void *query_arg)
{
	const YBTaggedQueryString *query = query_arg;

	exec_simple_query(query->query_string, query->command_tag);
}

/*
 * Wraps exec_simple_query, attempting to transparently do restarts when possible.
 * Accepts execution memory context to revert to in case of an error.
 */
static void
yb_exec_simple_query(const char *query_string, MemoryContext exec_context)
{
	YBQueryRetryData retry_data = {
		.portal_name = "",		/* unnamed portal is used in simple query
								 * protocol */
		.query = {
			.query_string = query_string,
			.command_tag = YbParseCommandTag(query_string),
		},
	};

	yb_exec_query_wrapper(exec_context, &retry_data,
						  &yb_exec_simple_query_impl, &retry_data.query);

	/*
	 * Fetch the updated session execution stats at the end of each query, so
	 * that stats don't accumulate across queries. The stats collected here
	 * typically correspond to completed flushes, reads associated with triggers
	 * etc.
	 */
	YbRefreshSessionStatsDuringExecution();
}

typedef struct YBExecuteMessageFunctorContext
{
	const char *portal_name;
	long		max_rows;
} YBExecuteMessageFunctorContext;

static void
yb_exec_execute_message_impl(const void *raw_ctx)
{
	const YBExecuteMessageFunctorContext *ctx = (const YBExecuteMessageFunctorContext *) (raw_ctx);

	exec_execute_message(ctx->portal_name, ctx->max_rows);
}

/*
 * Wraps exec_execute_message, attempting to transparently do restarts when possible.
 * Accepts execution memory context to revert to in case of an error.
 */
static void
yb_exec_execute_message(long max_rows,
						const YBQueryRetryData *restart_data,
						MemoryContext exec_context)
{
	YBExecuteMessageFunctorContext ctx = {
		.portal_name = restart_data->portal_name,
		.max_rows = max_rows
	};

	yb_exec_query_wrapper(exec_context, restart_data,
						  &yb_exec_execute_message_impl, &ctx);
}

void
YBPrepareCacheRefreshIfNeeded(ErrorData *edata,
							  bool consider_retry,
							  bool is_dml,
							  bool *need_retry)
{
	*need_retry = false;

	/*
	 * A retry is only required if the transaction is handled by YugaByte.
	 */
	if (!IsYugaByteEnabled())
		return;

	/*
	 * A non-DDL statement that failed due to transaction conflict does not
	 * require cache refresh.
	 */
	const bool	is_read_restart = edata->sqlerrcode == ERRCODE_YB_RESTART_READ;
	const bool	is_conflict_error = edata->sqlerrcode == ERRCODE_YB_TXN_CONFLICT;
	const bool	is_deadlock_error = edata->sqlerrcode == ERRCODE_YB_DEADLOCK;
	const bool	is_aborted_error = edata->sqlerrcode == ERRCODE_YB_TXN_ABORTED;

	/*
	 * Note that 'is_dml' could be set for a Select operation on a pg_catalog
	 * table. Even if it fails due to conflict, a retry is expected to succeed
	 * without refreshing the cache (as the schema of a PG catalog table cannot
	 * change).
	 */
	if (is_dml && (is_read_restart || is_conflict_error || is_deadlock_error || is_aborted_error))
		return;

	char	   *table_to_refresh = NULL;
	const bool	need_table_cache_refresh = YBTableSchemaVersionMismatchError(edata,
																			 &table_to_refresh);

	/*
	 * Get the latest syscatalog version from the master to check if we need
	 * to refresh the cache.
	 */
	bool		need_global_cache_refresh = false;

	/*
	 * If an operation on the PG catalog has failed at this point, the
	 * below YbGetMasterCatalogVersion() is not expected to succeed either as it
	 * would be using the same transaction as the failed operation.
	*/
	uint64_t	catalog_master_version = YB_CATCACHE_VERSION_UNINITIALIZED;

	if (!yb_non_ddl_txn_for_sys_tables_allowed && YBCIsLegacyModeForCatalogOps())
	{
		YbInvalidateCatalogSnapshot();
		catalog_master_version = YbGetMasterCatalogVersion();

		if (YbGetCatalogCacheVersion() != catalog_master_version)
		{
			need_global_cache_refresh = true;
			YbUpdateLastKnownCatalogCacheVersion(catalog_master_version);
		}
		if (*YBCGetGFlags()->log_ysql_catalog_versions)
		{
			int			elevel = need_global_cache_refresh ? LOG : DEBUG1;

			ereport(elevel,
					(errmsg("%s: got master catalog version: %" PRIu64,
							__func__, catalog_master_version)));
		}
	}
	if (!(need_global_cache_refresh || need_table_cache_refresh))
		return;

	/*
	 * Reset catalog version so that the cache gets marked as invalid and
	 * will be refreshed after the txn ends.
	 */
	if (need_global_cache_refresh)
		yb_need_cache_refresh = true;
	else if (need_table_cache_refresh)
	{
		ereport(LOG,
				(errmsg("invalidating table cache entry %s",
						table_to_refresh)));
		HandleYBStatus(YBCPgInvalidateTableCacheByTableId(table_to_refresh));
	}

	/*
	 * For single-query transactions we abort the current
	 * transaction to undo any already-applied operations
	 * and retry the query.
	 *
	 * For transaction blocks we would have to re-apply
	 * all previous queries and also continue the
	 * transaction for future queries (before commit).
	 * So we just re-throw the error in that case.
	 *
	 * Do not retry statements in a batch for the same reason.
	 *
	 */
	if (consider_retry &&
		!IsTransactionBlock() &&
		!YbIsBatchedExecution() &&
		!YBCGetDisableTransparentCacheRefreshRetry() &&
		!YBIsDataSent())
	{
		YBRestoreOutputBufferPosition();

		/* Clear error state */
		FlushErrorState();

		/*
		 * Make sure debug_query_string gets reset before we possibly clobber
		 * the storage it points at.
		 */
		debug_query_string = NULL;

		/* Abort the transaction and clean up. */
		AbortCurrentTransaction();
		if (am_walsender)
			WalSndErrorCleanup();

		if (MyReplicationSlot != NULL)
			ReplicationSlotRelease();

		ReplicationSlotCleanup(false /* synced_only */ );

		if (doing_extended_query_message)
			ignore_till_sync = true;

		xact_started = false;

		/* Refresh cache now so that the retry uses latest version. */
		if (need_global_cache_refresh)
		{
			YBStopAuthPrefetcherAndRefreshCache(catalog_master_version,
												true /* is_retry */ );
			/* The refresh may have moved past the catalog read time. */
			YbInvalidateCatalogSnapshot();
		}

		*need_retry = true;
	}
	else
	{
		if (need_global_cache_refresh)
		{
			/*
			 * TODO: This error occurs in tablet service when snapshot is outdated.
			 * We should eventually translate this type of error as a retryable error
			 * in the upper layer such as in YBCStatusPgsqlError().
			 */
			bool		isInvalidCatalogSnapshotError;

			isInvalidCatalogSnapshotError =
				strstr(edata->message,
					   "catalog snapshot used for this transaction has been invalidated") != NULL;

			/*
			 * If we got a schema-version-mismatch error while a DDL happened,
			 * this is likely caused by a conflict between the current
			 * transaction and the DDL transaction.
			 */
			if (need_table_cache_refresh || isInvalidCatalogSnapshotError)
			{
				edata->sqlerrcode = ERRCODE_T_R_SERIALIZATION_FAILURE;
			}
			ThrowErrorData(edata);
		}
		else
		{
			/*
			 * We get here if there's a DocDB schema version mismatch
			 * but not a catalog version mismatch. This can happen in several cases:
			 *
			 * 1. The DDL operation may have already incremented the schema version,
			 * so it needs to roll back the change. Even though when yb_ddl_rollback_enabled
			 * is true, DocDB will roll back to the old schema, it does not decrement the
			 * schema version while undoing the failed DDL. Instead it makes another schema
			 * version increment, resulting in two schema version increments. However since
			 * the DDL is aborted, the catalog version is not incremented.
			 *
			 * 2. The DDL has incremented the table schema version and propagated the new schema
			 * to tablet servers, but the DDL itself has not committed and therefore has not
			 * incremented the catalog version.
			 *
			 * 3. This can also happen during certain YB-specific operations,
			 * such as calling set_wal_retention_secs (which happens during
			 * xCluster setup).
			 */
			Assert(need_table_cache_refresh);
			ThrowErrorData(edata);
		}
	}
}

/*
 * Find whether the statement is a SELECT/UPDATE/INSERT/DELETE
 * with minimum parsing.
 * Note: This function will always return false if
 * yb_non_ddl_txn_for_sys_tables_allowed is set to true.
 * If include_explain is true, EXPLAIN of such a statement also counts.
 */
static bool
yb_is_dml_command_ext(const char *query_string, bool include_explain)
{
	if (yb_non_ddl_txn_for_sys_tables_allowed)
	{
		/*
		 * This guc variable is typically used to update the system catalog
		 * directly. Therefore we can assume that the user is running a non-
		 * DML statement.
		*/
		return false;
	}
	if (!query_string)
		return false;

	/*
	 * Detect and return false for replication commands since they are never a
	 * DML. This is needed to avoid parsing replication
	 * commands which have a different grammar (repl_gram.y) and will always
	 * lead to a syntax error.
	 */
	{
		yyscan_t scanner;

		replication_scanner_init(query_string, &scanner);
		if (replication_scanner_is_replication_command(scanner))
		{
			replication_scanner_finish(scanner);
			return false;
		}
	}

	List	   *parsetree_list = yb_parse_query_silently(query_string);

	if (list_length(parsetree_list) == 0)
		return false;

	Node	   *stmt = linitial_node(RawStmt, parsetree_list)->stmt;

	if (include_explain && IsA(stmt, ExplainStmt))
		stmt = ((ExplainStmt *) stmt)->query;

	CommandTag	command_tag = CreateCommandTag(stmt);

	return (command_tag == CMDTAG_DELETE ||
			command_tag == CMDTAG_INSERT ||
			command_tag == CMDTAG_SELECT ||
			command_tag == CMDTAG_UPDATE);
}

bool
yb_is_dml_command(const char *query_string)
{
	return yb_is_dml_command_ext(query_string, false);
}

/*
 * Only retry supported commands.  EXPLAIN of a DML is retryable too: e.g. it
 * can hit a schema version mismatch while an index drop alters its table.
 */
static bool
yb_check_retry_allowed(const char *query_string)
{
	return yb_is_dml_command_ext(query_string, true);
}

static void
yb_report_cache_version_restart(const char *query, ErrorData *edata)
{
	ereport(LOG,
			(errmsg("restarting statement due to catalog version mismatch"),
			 errdetail("Query: %s\nError: %s",
					   query,
					   edata->message)));
}

/*
 * Runs a Query message. On a catalog or table schema version mismatch,
 * YBPrepareCacheRefreshIfNeeded refreshes the cache and, when the statement
 * can be retried, the message runs once more.
 */
void
yb_exec_simple_query_with_catalog_retry(const char *query_string)
{
		MemoryContext yb_oldcontext = CurrentMemoryContext;

		/* YB: attempt transparent retry on error */
		PG_TRY();
		{
			if (am_walsender)
			{
				if (!exec_replication_command(query_string))
					yb_exec_simple_query(query_string,
										 yb_oldcontext);
			}
			else
				yb_exec_simple_query(query_string, yb_oldcontext);
		}
		PG_CATCH();
		{
			/* Get error data */
			ErrorData  *edata;
			MemoryContext errorcontext = MemoryContextSwitchTo(yb_oldcontext);

			edata = CopyErrorData();

			bool		need_retry = false;

			YBPrepareCacheRefreshIfNeeded(edata,
										  yb_check_retry_allowed(query_string),
										  yb_is_dml_command(query_string),
										  &need_retry);

			if (need_retry)
			{
				PG_TRY();
				{
					if (!am_walsender || !exec_replication_command(query_string))
					{
						if (yb_debug_log_internal_restarts)
						{
							yb_report_cache_version_restart(query_string, edata);
						}
						/*
						 * Free edata before restarting, in other branches
						 * the memory context will get reset after anyway.
						 */
						FreeErrorData(edata);
						yb_exec_simple_query(query_string,
											 yb_oldcontext);
					}
				}
				PG_CATCH();
				{
					errorcontext = MemoryContextSwitchTo(yb_oldcontext);
					edata = CopyErrorData();
					MemoryContextSwitchTo(errorcontext);
					ThrowErrorData(edata);
				}
				PG_END_TRY();
			}
			else
			{
				MemoryContextSwitchTo(errorcontext);
				ThrowErrorData(edata);
			}
		}			/* YB */
		PG_END_TRY();
}

/*
 * Runs an Execute message, with the same catalog version retry as
 * yb_exec_simple_query_with_catalog_retry. The retry parses and binds the
 * unnamed statement again, so it applies only to an unnamed portal without
 * parameters.
 */
void
yb_exec_execute_message_with_catalog_retry(const char *portal_name, int max_rows)
{
		MemoryContext oldcontext = CurrentMemoryContext;
		const YBQueryRetryData *retry_data = yb_collect_portal_restart_data(portal_name);

		PG_TRY();
		{
			yb_exec_execute_message(max_rows, retry_data,
									oldcontext);
		}
		PG_CATCH();
		{
			/*
			 * Get error data. Original error will be thrown in 2 cases:
			 * - query can't be restarted transparently
			 * - original error is "schema version mismatch for table"
			 *   and restarting will raise an error (workaround for #6982)
			 */
			MemoryContext errorcontext = MemoryContextSwitchTo(oldcontext);
			ErrorData  *edata = CopyErrorData();

			/*
			 * The portal recreation logic is restored to the pre-#2216 state
			 * (it was reworked in #4254).
			 */
			Portal		old_portal = GetPortalByName(portal_name);

			/*
			 * TODO Do not support retrying for prepared statements
			 * yet. (i.e. if portal is named or has params).
			 */
			bool		can_retry = (IsYugaByteEnabled() &&
									 old_portal &&
									 portal_name[0] == '\0' &&
									 !old_portal->portalParams &&
									 yb_check_retry_allowed(retry_data->query.query_string));


			/* Stuff we might need for retrying below */
			char	   *query_string = NULL;
			int			nformats = 0;
			int16	   *formats = NULL;

			if (can_retry)
			{
				/*
				 * Copy the data needed to retry before transaction
				 * abort cleans it up.
				 */
				query_string = pstrdup(retry_data->query.query_string);

				if (old_portal->formats)
				{
					nformats = old_portal->tupDesc->natts;
					formats = (int16 *) palloc(nformats * sizeof(int16));
					memcpy(formats,
						   old_portal->formats,
						   nformats * sizeof(int16));
				}
			}

			bool		need_retry = false;

			/*
			 * Execute may have been partially applied so need to
			 * cleanup (and restart) the transaction.
			 */
			YBPrepareCacheRefreshIfNeeded(edata, can_retry,
										  yb_is_dml_command(query_string),
										  &need_retry);

			if (need_retry && can_retry)
			{
				PG_TRY();
				{
					if (yb_debug_log_internal_restarts)
					{
						yb_report_cache_version_restart(query_string, edata);
					}
					FreeErrorData(edata);
					/*
					 * 1. Redo Parse: Create Cached stmt (no
					 * output)
					 */
					exec_parse_message(query_string,
									   portal_name,
									   NULL /* param_types */ ,
									   0 /* num_params */ ,
									   DestNone,
									   NULL /* yb_echo */ ,
									   0 /* yb_echo_len */ );

					/* 2. Redo the Bind step */
					Portal		portal;

					/* Create portal */
					portal = CreatePortal(portal_name, true, true);

					/* Set portal data */
					MemoryContext oldContext;

					oldContext =
						MemoryContextSwitchTo(portal->portalContext);
					char	   *stmt_name;

					if (portal_name[0])
						stmt_name = pstrdup(portal_name);
					else
						stmt_name = NULL;
					query_string = pstrdup(query_string);

					/* TODO params are none for now (see above) */
					ParamListInfo params = NULL;

					MemoryContextSwitchTo(oldContext);

					CachedPlan *cplan = GetCachedPlan(unnamed_stmt_psrc,
													  params,
													  false,
													  NULL);

					PortalDefineQuery(portal,
									  stmt_name,
									  query_string,
									  unnamed_stmt_psrc->commandTag,
									  cplan->stmt_list,
									  cplan);

					/* Start portal */
					PortalStart(portal, params, 0, InvalidSnapshot);
					/* Set the output format */
					PortalSetResultFormat(portal, nformats, formats);

					/* Now ready to retry the execute step. */
					yb_exec_execute_message(max_rows,
											retry_data,
											CurrentMemoryContext);
				}
				PG_CATCH();
				{
					errorcontext = MemoryContextSwitchTo(oldcontext);
					edata = CopyErrorData();
					MemoryContextSwitchTo(errorcontext);
					ThrowErrorData(edata);
				}
				PG_END_TRY();
			}
			else
			{
				MemoryContextSwitchTo(errorcontext);
				ThrowErrorData(edata);
			}
		}
		PG_END_TRY();
}
