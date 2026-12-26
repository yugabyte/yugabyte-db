/*-------------------------------------------------------------------------
 *
 * yb_xact_state.c
 *	  The YugabyteDB part of the state of the current transaction.
 *
 * xact.c drives transactions, so what pggate has to know about the current
 * one is kept here and changes only in the functions of this file.  pggate
 * reads it through a const pointer.  When an operation needs something of the
 * transaction, such as a DocDB transaction for its first write, pggate says
 * so with YbXactStateRecordOperation.
 *
 * The tserver has to know when a transaction begins and when it needs a DocDB
 * transaction.  It is told where that happens here (YBCPgQueue...).
 *
 * YbXactStateGetReadTimeSource decides how the read point in use gets its read
 * time.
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
 *	  src/backend/access/transam/yb_xact_state.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/parallel.h"
#include "access/xact.h"
#include "access/yb_xact_state.h"
#include "pg_yb_utils.h"
#include "yb/yql/pggate/util/ybc_guc.h"
#include "yb/yql/pggate/ybc_gflags.h"
#include "yb/yql/pggate/ybc_pggate.h"

static YbcPgTxnState xact_state = {
	.pg_isolation_level = XACT_REPEATABLE_READ,
	.active_sub_transaction_id = TopSubTransactionId,
};

const YbcPgTxnState *
YbGetXactState(void)
{
	return &xact_state;
}

/*
 * The tserver tells transactions apart by the serial number.  Work outside of
 * a transaction gets a new one with each request.
 */
void
YbXactStateNextSerialNo(void)
{
	++xact_state.txn_serial_no;
	xact_state.active_sub_transaction_id = TopSubTransactionId;
	YBCPgQueueBeginTransaction(xact_state.txn_serial_no);
}

/*
 * The isolation level and deferrable survive the end of a transaction, since
 * their GUCs can be assigned before the next one starts.
 */
static void
reset_xact_state(void)
{
	xact_state.in_progress = false;
	xact_state.docdb_isolation_level = 0;	/* NON_TRANSACTIONAL */
	xact_state.has_priority = false;
	xact_state.read_only = false;
	xact_state.has_writes = false;
	xact_state.follower_reads = false;
	xact_state.clamp_uncertainty_window = false;
	YbXactStateNextSerialNo();
}

static void
start_xact_state(bool use_saved_priority)
{
	reset_xact_state();
	xact_state.use_saved_priority = use_saved_priority;
	xact_state.in_progress = true;
}

/*
 * Returns false when there is nothing to begin: initdb runs without
 * transactions, and an operation may have started this one already.
 */
bool
YbXactStateBegin(void)
{
	if (YBCIsInitDbModeEnvVarSet() || xact_state.in_progress)
		return false;

	start_xact_state(false /* use_saved_priority */ );
	return true;
}

/*
 * The whole transaction is retried.  The retry keeps the priority, so that it
 * does not win over the transaction that it conflicted with.
 *
 * With session workers the failed attempt has to end first, because the tserver
 * knows the transactions by their numbers.  Without them the tserver remembers
 * the priority, and ends the attempt when it sees the new number.
 */
void
YbXactStateRetry(void)
{
	if (*YBCGetGFlags()->pg_client_session_use_workers)
	{
		bool		has_priority = xact_state.has_priority;

		HandleYBStatus(YBCPgRecreateTransaction());
		start_xact_state(false /* use_saved_priority */ );
		xact_state.has_priority = has_priority;
	}
	else
	{
		start_xact_state(true /* use_saved_priority */ );
		HandleYBStatus(YBCPgRecreateTransaction());
	}
}

static void
queue_start_docdb_transaction(void)
{
	YBCPgQueueStartDistributedTransaction(xact_state.docdb_isolation_level,
										  xact_state.priority);
}

/*
 * The DocDB transaction is replaced after a read restart, and the transaction
 * goes on.
 */
void
YbXactStateRestart(void)
{
	HandleYBStatus(YBCPgRestartTransaction());
	if (xact_state.docdb_isolation_level != 0 /* NON_TRANSACTIONAL */ )
		queue_start_docdb_transaction();
}

static void
end_xact_state(void)
{
	if (xact_state.in_progress)
		reset_xact_state();
}

/*
 * If the flush of the buffered operations fails, the transaction is still in
 * progress and the abort that follows ends it.  After that the transaction is
 * over even if the commit fails.
 */
YbcStatus
YbCommitPlainTransaction(const YbcPgDdlCommitInfo *ddl_commit_info)
{
	YbcStatus	status = YBCPgPrepareToCommitPlainTransaction(ddl_commit_info);

	if (status)
		return status;

	status = YBCPgCommitPlainTransaction(ddl_commit_info);
	end_xact_state();
	return status;
}

YbcStatus
YbAbortPlainTransaction(void)
{
	YbcStatus	status = YBCPgAbortPlainTransaction();

	end_xact_state();
	return status;
}

void
YbXactStateSetActiveSubTransaction(SubTransactionId id)
{
	xact_state.active_sub_transaction_id = id;
}

/*
 * These are not read from XactIsoLevel, XactReadOnly and XactDeferrable when
 * they are needed, because those can differ: COMMIT AND CHAIN, the end of a
 * subtransaction and a catalog version increment change them without telling
 * pggate, and the retry of a whole transaction resets read_only here only.
 */
void
YbXactStateSetIsolationLevel(int pggate_isolation_level)
{
	xact_state.pg_isolation_level = pggate_isolation_level;
}

void
YbXactStateSetReadOnly(bool read_only)
{
	xact_state.read_only = read_only;
}

void
YbXactStateSetDeferrable(bool deferrable)
{
	xact_state.deferrable = deferrable;
}

void
YbXactStateSetFollowerReads(bool enabled, int32_t staleness_ms)
{
	xact_state.follower_reads = enabled;
	xact_state.follower_read_staleness_ms = staleness_ms;
}

void
YbXactStateSetClampUncertaintyWindow(bool clamp)
{
	xact_state.clamp_uncertainty_window = clamp;
}

/*
 * Parallel workers are about to use the read point in use now, at the same time
 * as this process, so it cannot get its read time from the response to the
 * first read.
 */
void
YbXactStateEnsureReadPoint(void)
{
	if (!*YBCGetGFlags()->pg_client_session_use_workers)
		HandleYBStatus(YBCPgEnsureReadPoint());
	else if (!IsParallelWorker())
		HandleYBStatus(YBCPgShareReadPoint());
}

/*
 * How the read point in use gets its read time.
 *
 * This is decided for the first request that uses the read point and not when
 * the snapshot is taken.  A strong object lock changes the answer after that,
 * but only until the end of the query: a later query of the transaction must see
 * what was committed on other nodes before it.  Also, some read points have no
 * snapshot (see YbSkipPgSnapshotManagement).
 *
 * needed_before_response is set for buffered operations, because pggate goes on
 * without waiting for the response to them.
 */
YbcReadTimeSource
YbXactStateGetReadTimeSource(bool is_catalog_snapshot,
							 bool needed_before_response)
{
	/* See ClampCatalogReadTime in pggate for why it needs no uncertainty window */
	if (is_catalog_snapshot)
		return YB_READ_TIME_PICKED_NOW_EXACT;

	/* Reads the latest data, under locks */
	if (xact_state.pg_isolation_level == XACT_SERIALIZABLE &&
		!xact_state.read_only)
		return YB_READ_TIME_PICKED_BY_TABLET;

	if (xact_state.follower_reads && xact_state.read_only)
		return YB_READ_TIME_PICKED_FOR_FOLLOWERS;

	if (yb_read_after_commit_visibility == YB_RELAXED_READ_AFTER_COMMIT_VISIBILITY ||
		xact_state.clamp_uncertainty_window)
		return YB_READ_TIME_PICKED_NOW_EXACT;

	if (yb_read_after_commit_visibility == YB_DEFERRED_READ_AFTER_COMMIT_VISIBILITY ||
		(xact_state.deferrable && xact_state.read_only))
		return YB_READ_TIME_PICKED_NOW_DEFERRED;

	if (needed_before_response ||
		(xact_state.pg_isolation_level == XACT_READ_COMMITTED &&
		 *YBCGetGFlags()->ysql_rc_force_pick_read_time_on_pg_client) ||
		(IsInParallelMode() && !yb_skip_ensure_read_time_in_parallel_execution))
		return YB_READ_TIME_PICKED_NOW;

	return YB_READ_TIME_PICKED_BY_TABLET;
}

void
YbXactStateRecordOperation(const YbcPgTxnOpNeeds *needs)
{
	if (needs->start_transaction)
		start_xact_state(false /* use_saved_priority */ );
	if (needs->is_write)
		xact_state.has_writes = true;
	if (needs->set_docdb_isolation)
		xact_state.docdb_isolation_level = needs->docdb_isolation_level;
	if (needs->set_priority)
	{
		xact_state.has_priority = true;
		xact_state.priority = needs->priority;
	}
	if (needs->set_docdb_isolation)
		queue_start_docdb_transaction();
}

void
YbXactStateDump(YbcPgSessionState *session_state)
{
	session_state->txn_serial_no = xact_state.txn_serial_no;
	session_state->active_sub_transaction_id = xact_state.active_sub_transaction_id;
}

void
YbXactStateRestore(const YbcPgSessionState *session_state)
{
	xact_state.txn_serial_no = session_state->txn_serial_no;
	xact_state.active_sub_transaction_id = session_state->active_sub_transaction_id;
}
