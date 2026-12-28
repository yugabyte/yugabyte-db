/*-------------------------------------------------------------------------
 *
 * yb_xact_state.c
 *	  The YugabyteDB part of the state of the current transaction.
 *
 * xact.c drives transactions, so what pggate has to know about the current
 * one is kept here and changes only in the functions of this file.  pggate
 * reads it through a const pointer and never calls back into Postgres.  What
 * belongs to the DocDB transaction, such as its priority, is kept in pggate,
 * which decides when an operation needs one.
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
 * Called when something changes that the source of the read time depends on:
 * the read point, a characteristic of the transaction, a setting or parallel
 * mode.
 *
 * In parallel mode, requests of several processes use the read point without
 * waiting for each other, so it cannot get its read time from the response to
 * the first one.
 *
 * A strong object lock changes the source after the snapshot is taken, but only
 * until the end of the query: a later query of the transaction must see what
 * was committed on other nodes before it.  Also, some read points have no
 * snapshot (see YbSkipPgSnapshotManagement).
 */
void
YbXactStateUpdateReadTimeSource(void)
{
	/* Reads the latest data, under locks */
	if (xact_state.pg_isolation_level == XACT_SERIALIZABLE &&
		!xact_state.read_only)
		xact_state.read_time_source = YB_READ_TIME_PICKED_BY_TABLET;
	else if (xact_state.follower_reads && xact_state.read_only)
		xact_state.read_time_source = YB_READ_TIME_PICKED_FOR_FOLLOWERS;
	else if (yb_read_after_commit_visibility == YB_RELAXED_READ_AFTER_COMMIT_VISIBILITY ||
			 xact_state.clamp_uncertainty_window)
		xact_state.read_time_source = YB_READ_TIME_PICKED_NOW_EXACT;
	else if (yb_read_after_commit_visibility == YB_DEFERRED_READ_AFTER_COMMIT_VISIBILITY ||
			 (xact_state.deferrable && xact_state.read_only))
		xact_state.read_time_source = YB_READ_TIME_PICKED_NOW_DEFERRED;
	else if (ensured_read_point == xact_state.read_point ||
			 (IsInParallelMode() && !yb_skip_ensure_read_time_in_parallel_execution))
		xact_state.read_time_source = YB_READ_TIME_PICKED_NOW;
	else
		xact_state.read_time_source = YB_READ_TIME_PICKED_BY_TABLET;
}

/*
 * The isolation level and deferrable survive the end of a transaction, since
 * their GUCs can be assigned before the next one starts.
 */
static void
reset_xact_state(void)
{
	xact_state.in_progress = false;
	xact_state.read_only = false;
	xact_state.follower_reads = false;
	xact_state.clamp_uncertainty_window = false;
	xact_state.active_sub_transaction_id = TopSubTransactionId;
}

static void
start_xact_state(void)
{
	YbcReadPointHandle oldest = YbGetOldestReadPointHandle();

	reset_xact_state();
	xact_state.in_progress = true;
	/* The tserver tells transactions apart by the serial number */
	++xact_state.txn_serial_no;
	xact_state.read_point = next_read_point();

	/*
	 * Snapshots can outlive a transaction: the catalog snapshot, and those of a
	 * COPY that commits after each batch.
	 */
	xact_state.oldest_read_point =
		oldest != YbcInvalidReadPointHandle ? oldest : xact_state.read_point;
	YbXactStateUpdateReadTimeSource();
}

/*
 * Returns false when there is nothing to begin: initdb runs without
 * transactions, and this one may have begun already.
 */
bool
YbXactStateBegin(void)
{
	if (YBCIsInitDbModeEnvVarSet() || xact_state.in_progress)
		return false;

	start_xact_state();
	return true;
}

/* The whole transaction is retried. */
void
YbXactStateRetry(void)
{
	start_xact_state();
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

	/* An aborted subtransaction can leave parallel mode */
	YbXactStateUpdateReadTimeSource();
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
	YbXactStateUpdateReadTimeSource();
}

void
YbXactStateSetReadOnly(bool read_only)
{
	xact_state.read_only = read_only;
	YbXactStateUpdateReadTimeSource();
}

void
YbXactStateSetDeferrable(bool deferrable)
{
	xact_state.deferrable = deferrable;
	YbXactStateUpdateReadTimeSource();
}

void
YbXactStateSetFollowerReads(bool enabled, int32_t staleness_ms)
{
	xact_state.follower_reads = enabled;
	xact_state.follower_read_staleness_ms = staleness_ms;
	YbXactStateUpdateReadTimeSource();
}

void
YbXactStateSetClampUncertaintyWindow(bool clamp)
{
	xact_state.clamp_uncertainty_window = clamp;
	YbXactStateUpdateReadTimeSource();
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
	YbXactStateUpdateReadTimeSource();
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
	YbXactStateUpdateReadTimeSource();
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
	YbXactStateUpdateReadTimeSource();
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
	YbXactStateUpdateReadTimeSource();
}
