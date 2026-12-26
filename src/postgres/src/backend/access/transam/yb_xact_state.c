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
#include "yb/yql/pggate/util/ybc_guc.h"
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
 * does not win over the transaction that it conflicted with.  Without explicit
 * session commands it is the tserver that remembers the priority.
 */
void
YbXactStateRetry(void)
{
	bool		has_priority = xact_state.has_priority;

	start_xact_state(!yb_explicit_session_commands /* use_saved_priority */ );
	if (yb_explicit_session_commands)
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
