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

#include "access/xact.h"
#include "access/yb_xact_state.h"
#include "pg_yb_utils.h"
#include "storage/proc.h"
#include "utils/snapmgr.h"
#include "yb/yql/pggate/util/ybc_guc.h"
#include "yb/yql/pggate/ybc_gflags.h"
#include "yb/yql/pggate/ybc_pggate.h"

static YbcPgTxnState xact_state = {
	.pg_isolation_level = XACT_REPEATABLE_READ,
	.active_sub_transaction_id = TopSubTransactionId,
};

/* The last read point that YbXactStateEnsureReadPoint was called for. */
static YbcReadPointHandle ensured_read_point = YbcInvalidReadPointHandle;

/* NULL means the counter of this backend */
static pg_atomic_uint64 *leader_last_read_point = NULL;

const YbcPgTxnState *
YbGetXactState(void)
{
	return &xact_state;
}

/* Must be called before the worker takes its first snapshot. */
void
YbXactStateSetParallelLeader(PGPROC *leader)
{
	leader_last_read_point = &leader->yb_last_read_point;
}

static YbcReadPointHandle
next_read_point(void)
{
	return pg_atomic_add_fetch_u64(leader_last_read_point ? leader_last_read_point :
								   &MyProc->yb_last_read_point, 1);
}

/*
 * The tserver tells transactions apart by the serial number.  Work outside of
 * a transaction gets a new one with each request.
 */
void
YbXactStateNextSerialNo(void)
{
	YbcReadPointHandle oldest = YbGetOldestReadPointHandle();

	++xact_state.txn_serial_no;
	xact_state.active_sub_transaction_id = TopSubTransactionId;
	xact_state.read_point = next_read_point();

	/*
	 * Snapshots can outlive a transaction: the catalog snapshot, and those of a
	 * COPY that commits after each batch.
	 */
	xact_state.oldest_read_point =
		oldest != YbcInvalidReadPointHandle ? oldest : xact_state.read_point;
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
start_xact_state(void)
{
	reset_xact_state();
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

	start_xact_state();
	return true;
}

/*
 * The whole transaction is retried.  The retry keeps the priority, so that it
 * does not win over the transaction that it conflicted with.
 */
void
YbXactStateRetry(void)
{
	bool		has_priority = xact_state.has_priority;

	start_xact_state();
	xact_state.has_priority = has_priority;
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
 * Requests that use the read point in use now are about to be sent without
 * waiting for each other, so it cannot get its read time from the response to
 * the first one.
 */
void
YbXactStateEnsureReadPoint(void)
{
	ensured_read_point = xact_state.read_point;
}

/*
 * A new read point, for a new snapshot.  Catalog operations switch to the read
 * point of the catalog snapshot themselves, others continue with the new one.
 */
YbcReadPointHandle
YbXactStateNewReadPoint(bool is_catalog_snapshot)
{
	YbcReadPointHandle read_point = next_read_point();

	if (is_catalog_snapshot)
		return read_point;

	xact_state.read_point = read_point;
	if (xact_state.pg_isolation_level == XACT_READ_COMMITTED &&
		*YBCGetGFlags()->ysql_rc_force_pick_read_time_on_pg_client)
		ensured_read_point = read_point;
	return read_point;
}

/* Continue with the read point of a snapshot that is active again. */
void
YbXactStateSwitchReadPoint(YbcReadPointHandle read_point)
{
	/* The tserver session has forgotten the read times of older ones */
	if (read_point < xact_state.oldest_read_point)
		elog(ERROR, "read point " UINT64_FORMAT " is older than the oldest one, " UINT64_FORMAT,
			 read_point, xact_state.oldest_read_point);

	HandleYBStatus(YBCPgFlushBeforeReadPointChange(read_point));
	xact_state.read_point = read_point;
}

/*
 * How the read point in use gets its read time, if it has none yet.
 *
 * This is decided when a request needs it and not when the snapshot is taken.
 * A strong object lock changes the answer after that, but only until the end of
 * the query: a later query of the transaction must see what was committed on
 * other nodes before it.  Also, some read points have no snapshot (see
 * YbSkipPgSnapshotManagement).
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
		ensured_read_point == xact_state.read_point ||
		(IsInParallelMode() && !yb_skip_ensure_read_time_in_parallel_execution))
		return YB_READ_TIME_PICKED_NOW;

	return YB_READ_TIME_PICKED_BY_TABLET;
}

void
YbXactStateRecordOperation(const YbcPgTxnOpNeeds *needs)
{
	if (needs->start_transaction)
		start_xact_state();
	if (needs->is_write)
		xact_state.has_writes = true;
	if (needs->set_docdb_isolation)
		xact_state.docdb_isolation_level = needs->docdb_isolation_level;
	if (needs->set_priority)
	{
		xact_state.has_priority = true;
		xact_state.priority = needs->priority;
	}
}

void
YbXactStateDump(YbcPgSessionState *session_state)
{
	session_state->txn_serial_no = xact_state.txn_serial_no;
	session_state->active_sub_transaction_id = xact_state.active_sub_transaction_id;
	session_state->read_time_serial_no = xact_state.read_point;
}

void
YbXactStateRestore(const YbcPgSessionState *session_state)
{
	xact_state.txn_serial_no = session_state->txn_serial_no;
	xact_state.active_sub_transaction_id = session_state->active_sub_transaction_id;
	xact_state.read_point = session_state->read_time_serial_no;
	xact_state.oldest_read_point = session_state->read_time_serial_no;
}
