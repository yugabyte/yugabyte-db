/*-------------------------------------------------------------------------
 *
 * yb_lockrows.c
 *	  YB row-locking and conflict-handling functions.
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
 * src/backend/access/common/yb_lockrows.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/sysattr.h"
#include "access/yb_lockrows.h"
#include "access/yb_target.h"
#include "executor/executor.h"
#include "pg_yb_utils.h"
#include "utils/rel.h"
#include "utils/relcache.h"

static TM_Result YbLockTupleNow(Relation relation, Datum ybctid,
								const YbcPgExplicitRowLockParams *lock_params,
								EState *estate, bool skip_modified);

/*
 * The return value of this function depends on whether we are batching or not.
 * Currently, batching is enabled if the GUC yb_explicit_row_locking_batch_size > 1
 * and the wait policy is not "SKIP LOCKED".
 * If we are batching, then the return value is just a placeholder, as we are not
 * acquiring the lock on the row before returning.
 * Otherwise, the returned TM_Result is adjusted in case of an error in acquiring the lock.
 */
TM_Result
YBCLockTuple(Relation relation, Datum ybctid, RowMarkType mode,
			 LockWaitPolicy pg_wait_policy, EState *estate,
			 YbcIsExplicitlyLockedRowSkippedCheckHandleOptional *handle)
{
	const YbcPgExplicitRowLockParams lock_params = {
		.rowmark = mode,
		.pg_wait_policy = pg_wait_policy,
		.docdb_wait_policy = YBGetDocDBWaitPolicy(pg_wait_policy)
	};

	const Oid	relfile_oid = YbGetRelfileNodeId(relation);
	const Oid	db_oid = YBCGetDatabaseOid(relation);

	if (yb_explicit_row_locking_batch_size > 1 &&
		(lock_params.pg_wait_policy != LockWaitSkip || handle))
	{
		HandleExplicitRowLockStatus(YBCAddExplicitRowLockIntent(relfile_oid,
																ybctid, db_oid,
																&lock_params,
																YbBuildTableLocalityInfo(relation),
																handle));
		return TM_Ok;
	}

	return YbLockTupleNow(relation, ybctid, &lock_params, estate, false);
}

/*
 * Locks the row as YBCLockTuple does, unless the locking command, the
 * es_output_cid of estate, or a later command of the transaction updated or
 * deleted it, which heap_lock_tuple reports as TM_SelfModified.  The tablet
 * decides, see PgsqlReadRequestPB::lock_command_id, so the lock is not
 * batched: a batched lock reports TM_Ok before the tablet answers.
 */
TM_Result
YbLockTupleUnlessModified(Relation relation, Datum ybctid, RowMarkType mode,
						  LockWaitPolicy pg_wait_policy, EState *estate)
{
	const YbcPgExplicitRowLockParams lock_params = {
		.rowmark = mode,
		.pg_wait_policy = pg_wait_policy,
		.docdb_wait_policy = YBGetDocDBWaitPolicy(pg_wait_policy)
	};

	return YbLockTupleNow(relation, ybctid, &lock_params, estate, true);
}

static TM_Result
YbLockTupleNow(Relation relation, Datum ybctid,
			   const YbcPgExplicitRowLockParams *lock_params, EState *estate,
			   bool skip_modified)
{
	const Oid	relfile_oid = YbGetRelfileNodeId(relation);
	YbcPgStatement ybc_stmt = YbNewSelect(relation, NULL /* prepare_params */ );

	/* Bind ybctid to identify the current row. */
	YbcPgExpr	ybctid_expr = YBCNewConstant(ybc_stmt, BYTEAOID, InvalidOid, ybctid, false);

	HandleYBStatus(YBCPgDmlBindColumn(ybc_stmt, YBTupleIdAttributeNumber, ybctid_expr));

	YbcPgExecParameters exec_params = {0};

	exec_params.plan_limit = 1;
	exec_params.rowmark = lock_params->rowmark;
	exec_params.pg_wait_policy = lock_params->pg_wait_policy;
	exec_params.docdb_wait_policy = lock_params->docdb_wait_policy;
	exec_params.stmt_in_txn_limit_ht_for_reads =
		estate->yb_exec_params.stmt_in_txn_limit_ht_for_reads;
	if (skip_modified)
	{
		/* A fetch without targets reports no data even for a locked row. */
		YbDmlAppendTargetSystem(YBTupleIdAttributeNumber, ybc_stmt);
		exec_params.has_lock_command_id = true;
		exec_params.lock_command_id = estate->es_output_cid;
	}

	TM_Result	res = TM_Ok;
	bool		has_data = false;
	Datum	   *values = NULL;
	bool	   *nulls = NULL;
	YbcPgSysColumns syscols;

	HandleYBStatus(YBCPgExecSelect(ybc_stmt, &exec_params));
	YbcStatus status = YBCPgDmlFetch(ybc_stmt, 0, (uint64_t *) values, nulls, &syscols, &has_data);
	if (!status && skip_modified && !has_data)
		res = TM_SelfModified;
	else if (!status)
		YBCPgAddIntoForeignKeyReferenceCache(relfile_oid, ybctid);
	else
	{
		const uint32_t err_code = YBCStatusPgsqlError(status);
		elog(DEBUG2, "Error when trying to lock row. "
			 "pg_wait_policy=%d docdb_wait_policy=%d message=%s err_code=%d",
			 lock_params->pg_wait_policy, lock_params->docdb_wait_policy,
			 YBCStatusMessageBegin(status), err_code);

		switch(err_code)
		{
			case ERRCODE_YB_TXN_CONFLICT:
				res = TM_Updated;
				break;
			case ERRCODE_YB_TXN_SKIP_LOCKING:
				res = TM_WouldBlock;
				break;
			default:
				HandleYBStatus(status);
				break;
		}
		YBCFreeStatus(status);
	}
	YBCPgDeleteStatement(ybc_stmt);
	return res;
}

void
YBCFlushTupleLocks()
{
	HandleExplicitRowLockStatus(YBCFlushExplicitRowLockIntents());
}
