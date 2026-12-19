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
#include "libpq/pqformat.h"
#include "libpq/yb_pqcomm_extensions.h"
#include "miscadmin.h"
#include "parser/analyze.h"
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
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/portal.h"
#include "utils/resowner.h"
#include "utils/snapmgr.h"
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

/*
 * Local id of the transaction in which a SET or RESET last finished. A
 * whole-transaction retry aborts, which undoes the SET, and rebuilds only
 * BEGIN, so it must not retry such a transaction: in a pipeline,
 * BEGIN; SET x; SELECT would run the SELECT again without the SET.
 */
static LocalTransactionId yb_set_stmt_lxid = InvalidLocalTransactionId;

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
	if (!yb_enable_legacy_transaction_restart &&
		retry_kind == YB_RETRY_TRANSACTION &&
		yb_set_stmt_lxid == MyProc->vxid.lxid)
	{
		const char *retry_err = ("query layer retry isn't possible because "
								 "a SET ran earlier in the transaction");

		edata->message = psprintf("%s (%s)", edata->message, retry_err);
		if (yb_debug_log_internal_restarts)
			elog(LOG, "%s", retry_err);
		return YB_RETRY_NONE;
	}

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
	 * READ or SERIALIZABLE block, the retry (yb_restart_transaction) starts a
	 * new DocDB transaction without aborting the PG-side transaction, and no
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
	 * (#37930).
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

	/* The caller's copy: a whole-transaction retry drops the portal. */
	result->portal_name = portal_name;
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
 * Plan a portal's statement again, as GetCachedPlan does for a Bind, after
 * DDL made its plan invalid.
 */
static void
yb_replan_portal(Portal portal)
{
	CachedPlanSource *psrc = NULL;
	CachedPlan *cplan;
	bool		snapshot_set = false;

	if (portal->prepStmtName)
	{
		PreparedStatement *pstmt = FetchPreparedStatement(portal->prepStmtName,
														  false);

		if (pstmt)
			psrc = pstmt->plansource;
	}
	else
	{
		psrc = unnamed_stmt_psrc;
		/* A later Parse may have replaced the unnamed statement. */
		if (psrc && strcmp(psrc->query_string, portal->sourceText) != 0)
			psrc = NULL;
	}
	if (!psrc)
		ereport(ERROR,
				(errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
				 errmsg("could not restart the statement: its plan was "
						"invalidated and its prepared statement is gone")));

	/* Same rule as exec_bind_message. */
	if (!ActiveSnapshotSet() &&
		(portal->portalParams || analyze_requires_snapshot(psrc->raw_parse_tree)))
	{
		PushActiveSnapshot(GetTransactionSnapshot());
		snapshot_set = true;
	}
	cplan = GetCachedPlan(psrc, portal->portalParams, NULL, NULL);
	if (snapshot_set)
		PopActiveSnapshot();

	ReleaseCachedPlan(portal->cplan, NULL);
	portal->cplan = cplan;
	portal->stmts = cplan->stmt_list;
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

	/*
	 * Taking the locks also takes in invalidations from DDL that committed
	 * since the plan was made, such as a dropped partition or index (#40927).
	 * Like CheckCachedPlan, plan again if the plan is no longer valid.
	 */
	if (portal->cplan && !portal->cplan->is_valid)
		yb_replan_portal(portal);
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

/*
 * What BEGIN set up in the aborted transaction, for the retry to set up
 * again in the new one.
 */
typedef struct YbPrevBeginInfo
{
	bool		in_block;
	char	   *isolation;
	char	   *read_only;
	char	   *deferrable;
} YbPrevBeginInfo;

/*
 * What a whole-transaction retry carries from the aborted transaction into
 * the new one.
 */
typedef struct YbRetryCarryOver
{
	YbPrevBeginInfo begin;
	/*
	 * now() must stay the time the client's transaction began, not the
	 * failed statement's start, which the new transaction would take.
	 */
	TimestampTz xact_start_timestamp;
} YbRetryCarryOver;

static void
yb_save_begin(YbPrevBeginInfo *begin)
{
	begin->in_block = IsTransactionBlock();
	begin->isolation = pstrdup(GetConfigOption("transaction_isolation",
											   false, false));
	begin->read_only = pstrdup(GetConfigOption("transaction_read_only",
											   false, false));
	begin->deferrable = pstrdup(GetConfigOption("transaction_deferrable",
												false, false));
}

static void
yb_stash_for_retry(YbRetryCarryOver *carry, bool is_read_restart)
{
	/* Collect the read point's limits so the retry's reads are capped. */
	if (is_read_restart)
		HandleYBStatus(YBCPgRestartReadPoint());
	YBCPgStashTxnStateForRetry();

	yb_save_begin(&carry->begin);
	carry->xact_start_timestamp = GetCurrentTransactionStartTimestamp();
}

/*
 * BEGIN sets only the options it is given; the new transaction already has
 * the defaults. Setting an unchanged value would still run the check hook,
 * e.g. the READ COMMITTED warning when that isolation is disabled.
 */
static void
yb_restore_begin_option(const char *name, const char *value)
{
	if (strcmp(GetConfigOption(name, false, false), value) == 0)
		return;
	(void) set_config_option(name, value,
							 superuser() ? PGC_SUSET : PGC_USERSET,
							 PGC_S_SESSION, GUC_ACTION_SET, true, 0, false);
}

static void
yb_replay_begin(const YbPrevBeginInfo *begin)
{
	if (!begin->in_block)
		return;

	/* Same steps as BEGIN: see standard_ProcessUtility, TRANS_STMT_BEGIN. */
	BeginTransactionBlock();
	yb_restore_begin_option("transaction_isolation", begin->isolation);
	yb_restore_begin_option("transaction_read_only", begin->read_only);
	yb_restore_begin_option("transaction_deferrable", begin->deferrable);
	CommitTransactionCommand();
	StartTransactionCommand();
}

static void
yb_restart_transaction_by_abort(int attempt, bool is_read_restart)
{
	MemoryContext oldcontext = CurrentMemoryContext;
	YbRetryCarryOver carry;

	if (yb_debug_log_internal_restarts)
		elog(LOG, "Restarting transaction by abort and replay");

	yb_stash_for_retry(&carry, is_read_restart);

	yb_is_retry_abort = true;
	PG_TRY();
	{
		AbortOutOfAnyTransaction();
	}
	PG_FINALLY();
	{
		yb_is_retry_abort = false;
	}
	PG_END_TRY();
	StartTransactionCommand();
	yb_replay_begin(&carry.begin);
	YBCPgApplyStashedTxnStateForRetry();
	YbSetCurrentTransactionStartTimestamp(carry.xact_start_timestamp);

	MemoryContextSwitchTo(oldcontext);

	if (!is_read_restart)
		yb_maybe_sleep_on_txn_conflict(attempt);
}

static void
yb_restart_transaction_in_place(int attempt, bool is_read_restart)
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
yb_restart_transaction(int attempt, bool is_read_restart)
{
	if (yb_enable_legacy_transaction_restart)
		yb_restart_transaction_in_place(attempt, is_read_restart);
	else
		yb_restart_transaction_by_abort(attempt, is_read_restart);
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

/*
 * What a Bind decoded for the failed statement's portal. A whole-transaction
 * retry lets the abort drop the portal like any other, and binds the
 * statement again from these in the new transaction, so the plan is taken
 * from the prepared statement as a Bind would.
 */
typedef struct YbBindInputs
{
	char	   *stmt_name;		/* NULL for the unnamed statement */
	char	   *query_string;
	ParamListInfo params;
	int			nformats;
	int16	   *formats;
} YbBindInputs;

static void
yb_save_bind_inputs(Portal portal, YbBindInputs *bind)
{
	bind->stmt_name = portal->prepStmtName ? pstrdup(portal->prepStmtName) : NULL;
	bind->query_string = pstrdup(portal->sourceText);
	bind->params = copyParamList(portal->portalParams);
	bind->nformats = 0;
	bind->formats = NULL;
	if (portal->tupDesc && portal->formats)
	{
		bind->nformats = portal->tupDesc->natts;
		bind->formats = palloc_array(int16, bind->nformats);
		memcpy(bind->formats, portal->formats, bind->nformats * sizeof(int16));
	}
}

static CachedPlanSource *
yb_bind_plansource(const YbBindInputs *bind)
{
	CachedPlanSource *psrc;

	if (bind->stmt_name)
	{
		PreparedStatement *pstmt = FetchPreparedStatement(bind->stmt_name, false);

		return pstmt ? pstmt->plansource : NULL;
	}
	psrc = unnamed_stmt_psrc;
	/* A later Parse may have replaced the unnamed statement. */
	if (psrc && strcmp(psrc->query_string, bind->query_string) != 0)
		return NULL;
	return psrc;
}

/*
 * Run a Bind again from the values the first one decoded, for a retry whose
 * abort dropped the portal. The message is rebuilt with each parameter
 * in binary if its type has a send function, else in text, and goes through
 * exec_bind_message unchanged. Its BindComplete is dropped with the rest of
 * the attempt's output.
 */
static void
yb_exec_bind_again(const char *portal_name, const char *stmt_name,
				   ParamListInfo params, int nformats, const int16 *formats)
{
	int			nparams = params ? params->numParams : 0;
	bool	   *binary = palloc0_array(bool, Max(nparams, 1));
	StringInfoData msg;

	initStringInfo(&msg);
	pq_sendstring(&msg, portal_name);
	pq_sendstring(&msg, stmt_name ? stmt_name : "");

	pq_sendint16(&msg, nparams);
	for (int i = 0; i < nparams; i++)
	{
		int16		typlen;
		bool		typbyval;
		char		typalign;
		char		typdelim;
		Oid			typioparam;
		Oid			typsend;

		get_type_io_data(params->params[i].ptype, IOFunc_send, &typlen,
						 &typbyval, &typalign, &typdelim, &typioparam,
						 &typsend);
		binary[i] = OidIsValid(typsend);
		pq_sendint16(&msg, binary[i] ? 1 : 0);
	}

	pq_sendint16(&msg, nparams);
	for (int i = 0; i < nparams; i++)
	{
		ParamExternData *prm = &params->params[i];

		if (prm->isnull)
			pq_sendint32(&msg, -1);
		else if (binary[i])
		{
			Oid			typsend;
			bool		typisvarlena;
			bytea	   *value;

			getTypeBinaryOutputInfo(prm->ptype, &typsend, &typisvarlena);
			value = OidSendFunctionCall(typsend, prm->value);
			pq_sendint32(&msg, VARSIZE(value) - VARHDRSZ);
			pq_sendbytes(&msg, VARDATA(value), VARSIZE(value) - VARHDRSZ);
		}
		else
		{
			Oid			typoutput;
			bool		typisvarlena;
			char	   *value;

			getTypeOutputInfo(prm->ptype, &typoutput, &typisvarlena);
			value = OidOutputFunctionCall(typoutput, prm->value);
			pq_sendcountedtext(&msg, value, strlen(value));
		}
	}

	pq_sendint16(&msg, nformats);
	for (int i = 0; i < nformats; i++)
		pq_sendint16(&msg, formats[i]);

	exec_bind_message(&msg);
	pfree(msg.data);
}

static void
yb_perform_retry_on_error(int attempt, ErrorData *edata,
						  YBQueryRetryData *retry_data, YbRetryKind retry_kind)
{
	const char *portal_name = retry_data->portal_name;

	if (yb_debug_log_internal_restarts)
		ereport(LOG, (errmsg("performing query layer retry, attempt number %d", attempt)));

	YbTxnError txn_error_kind = YbSqlErrorCodeToTransactionError(edata->sqlerrcode);

	if (!yb_is_retryable_error(txn_error_kind))
	{
		Assert(false);
		elog(ERROR, "unexpected txn error code: %d", edata->sqlerrcode);
	}

	YbIncrementRetryCount(txn_error_kind);

	if (retry_kind == YB_RETRY_TRANSACTION && !yb_enable_legacy_transaction_restart)
	{
		Portal		failed = portal_name ? GetPortalByName(portal_name) : NULL;
		YbBindInputs bind;

		if (failed)
			yb_save_bind_inputs(failed, &bind);
		yb_prepare_transaction_for_retry(attempt,
										 txn_error_kind == YB_TXN_RESTART_READ,
										 retry_kind);
		if (failed)
		{
			if (!bind.stmt_name && !yb_bind_plansource(&bind))
				ereport(ERROR,
						(errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
						 errmsg("could not restart the statement: a later "
								"Parse replaced its unnamed statement")));
			yb_exec_bind_again(portal_name, bind.stmt_name, bind.params,
							   bind.nformats, bind.formats);
			retry_data->query.query_string =
				GetPortalByName(portal_name)->sourceText;
		}
		YBRestoreOutputBufferPosition();
		PopAllActiveSnapshots();
		return;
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
yb_attempt_to_retry_on_error(int attempt, YBQueryRetryData *retry_data,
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
		yb_perform_retry_on_error(attempt, edata, retry_data,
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
								  YBQueryRetryData *retry_data,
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
		if (retry_data->query.command_tag == CMDTAG_SET ||
			retry_data->query.command_tag == CMDTAG_RESET)
			yb_set_stmt_lxid = MyProc->vxid.lxid;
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
					  YBQueryRetryData *retry_data,
					  YBFunctor functor,
					  const void *functor_context)
{
	bool		retry = true;

	/*
	 * Resets the retry counter after each query execution.
	 * This is done to avoid the retry counts from being carried over to the next query.
	 * The retry counts are accumulated per query within pg_stat_statements.
	 */
	YbResetRetryCounts();

	if (IsYugaByteEnabled())
		YBCPgResetRetryReadLimitCaps();

	/*
	 * Reset the flag that tracks whether a non-atomic (in-procedure) COMMIT
	 * has been executed. This flag is set in _SPI_commit() and checked in
	 * yb_is_retry_possible() to prevent unsafe retries of CALL/DO statements
	 * that have already committed work.
	 */
	yb_is_non_atomic_commit_done = false;

	yb_open_portal_at_stmt_start = YbHasOpenPortal(retry_data->portal_name);

	for (int attempt = 0; retry; ++attempt)
	{
		yb_exec_query_wrapper_one_attempt(exec_context, retry_data, functor,
										  functor_context, attempt, &retry);
	}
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
						YBQueryRetryData *restart_data,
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
		YBQueryRetryData *retry_data = yb_collect_portal_restart_data(portal_name);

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
