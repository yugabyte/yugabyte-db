/*-------------------------------------------------------------------------
 *
 * yb_origin_progress.c
 *	  Durable replication origin progress.
 *
 * PG makes an origin's progress durable through the commit record and
 * checkpoints.  YB has neither, so origin.c keeps it in
 * yb_system.pg_yb_replication_origin_progress, written in the transaction
 * whose progress it records and keyed by roident, which pg_replication_origin
 * makes the same on every node.  The table lives in the yb_system database,
 * which the master creates, so every access is cross-database, as
 * LISTEN/NOTIFY's writes to pg_yb_notifications are (see async.c).
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * IDENTIFICATION
 *	  src/backend/replication/logical/yb_origin_progress.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "access/xact.h"
#include "access/yb_special_scans.h"
#include "catalog/pg_class.h"
#include "catalog/pg_namespace_d.h"
#include "catalog/pg_type.h"
#include "executor/executor.h"
#include "executor/ybModifyTable.h"
#include "miscadmin.h"
#include "pg_yb_utils.h"
#include "replication/yb_origin_progress.h"
#include "utils/memutils.h"
#include "utils/pg_lsn.h"
#include "utils/rel.h"

/* Must match the CREATE TABLE the master runs in ysql_manager.cc. */
static FormData_pg_attribute yb_progress_roident_att = {
	.attname = {"roident"},
	.atttypid = OIDOID,
	.attlen = sizeof(Oid),
	.attnum = 1,
	.atttypmod = -1,
	.attbyval = true,
	.attalign = TYPALIGN_INT,
	.attstorage = TYPSTORAGE_PLAIN,
	.attnotnull = true,
	.attislocal = true,
};

static FormData_pg_attribute yb_progress_remote_lsn_att = {
	.attname = {"remote_lsn"},
	.atttypid = PG_LSNOID,
	.attlen = sizeof(XLogRecPtr),
	.attnum = 2,
	.atttypmod = -1,
	.attbyval = FLOAT8PASSBYVAL,
	.attalign = TYPALIGN_DOUBLE,
	.attstorage = TYPSTORAGE_PLAIN,
	.attnotnull = true,
	.attislocal = true,
};

static FormData_pg_attribute *YbProgressAtts[] = {
	&yb_progress_roident_att,
	&yb_progress_remote_lsn_att,
};

#define YB_PROGRESS_NATTS lengthof(YbProgressAtts)

static Relation yb_progress_rel = NULL;

/*
 * The table, or NULL when it does not exist.  The master creates it, after
 * startup, only when ysql_yb_enable_pg_subscription is set on it.  With
 * subscriptions enabled here, a write without it is an ERROR: a worker that
 * cannot persist its progress would apply some transactions twice after a
 * restart.  It retries until the master has created the table, so a missing
 * table is not remembered.  Like ybNotificationsRel(), only the fields the YB
 * DML helpers read are populated.
 *
 * Callers check yb_enable_pg_subscription, which is PGC_POSTMASTER and so
 * fixed for the process.  With subscriptions disabled, origin progress lives
 * in memory only, as in PG without durable origins, but rows are still
 * deleted: see YbDeleteOriginProgress().
 *
 * Needs a transaction: the first call looks yb_system up in pg_database.
 */
static Relation
yb_progress_relation(bool missing_ok)
{
	Oid			reloid = InvalidOid;
	Oid			relfilenode = InvalidOid;
	MemoryContext oldcxt;
	Form_pg_class rel_form;

	Assert(IsTransactionState());

	if (yb_progress_rel)
		return yb_progress_rel;

	if (OidIsValid(YbSystemDbOid()))
		HandleYBStatus(YBCGetYbSystemTableInfo(PG_PUBLIC_NAMESPACE,
											   PgYbReplicationOriginProgressTableName,
											   &reloid, &relfilenode));
	if (!OidIsValid(reloid))
	{
		if (!missing_ok)
			ereport(ERROR,
					(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
					 errmsg("cannot persist replication origin progress"),
					 errdetail("Table %s.%s does not exist.",
							   YbSystemDbName, PgYbReplicationOriginProgressTableName),
					 errhint("Set ysql_yb_enable_pg_subscription on the masters as well as the tservers.")));
		return NULL;
	}

	oldcxt = MemoryContextSwitchTo(CacheMemoryContext);
	rel_form = (Form_pg_class) palloc0(CLASS_TUPLE_SIZE);
	rel_form->oid = reloid;
	rel_form->relfilenode = relfilenode;
	rel_form->relnamespace = PG_PUBLIC_NAMESPACE;
	rel_form->relkind = RELKIND_RELATION;
	rel_form->relnatts = YB_PROGRESS_NATTS;

	yb_progress_rel = (Relation) palloc0(sizeof(RelationData));
	yb_progress_rel->rd_rel = rel_form;
	yb_progress_rel->rd_id = reloid;
	yb_progress_rel->rd_att = CreateTupleDesc(YB_PROGRESS_NATTS, YbProgressAtts);
	yb_progress_rel->belongs_to_yb_system_db = true;
	MemoryContextSwitchTo(oldcxt);

	return yb_progress_rel;
}

/* A slot carrying just the key; the caller fills the other column. */
static TupleTableSlot *
yb_progress_key_slot(Relation rel, ReplOriginId roident)
{
	TupleTableSlot *slot = MakeSingleTupleTableSlot(RelationGetDescr(rel),
													&TTSOpsVirtual);

	ExecClearTuple(slot);
	memset(slot->tts_isnull, true, YB_PROGRESS_NATTS * sizeof(bool));
	slot->tts_values[0] = ObjectIdGetDatum(roident);
	slot->tts_isnull[0] = false;
	return slot;
}

/*
 * Reads the progress persisted for roident, in the current transaction, into
 * *remote_lsn, which is InvalidXLogRecPtr when there is none.  Returns false,
 * leaving *remote_lsn unset, when this node does not persist origin progress
 * (subscriptions are disabled or the table does not exist): progress then
 * lives in memory only.
 */
bool
YbReadOriginProgress(ReplOriginId roident, XLogRecPtr *remote_lsn)
{
	Relation	rel;
	TupleTableSlot *slot;
	HeapTuple	tuple = NULL;

	if (!yb_enable_pg_subscription)
		return false;
	rel = yb_progress_relation(true /* missing_ok */ );
	if (!rel)
		return false;

	*remote_lsn = InvalidXLogRecPtr;
	slot = yb_progress_key_slot(rel, roident);
	ExecStoreVirtualTuple(slot);
	if (YbFetchHeapTuple(rel, YBCComputeYBTupleIdFromSlot(rel, slot), &tuple))
	{
		bool		isnull;

		*remote_lsn = DatumGetLSN(heap_getattr(tuple, 2, RelationGetDescr(rel),
											   &isnull));
		heap_freetuple(tuple);
	}
	ExecDropSingleTupleTableSlot(slot);
	return true;
}

/*
 * Persists roident's progress as remote_lsn, in the current transaction, so
 * that it commits or aborts with that transaction.
 */
void
YbWriteOriginProgress(ReplOriginId roident, XLogRecPtr remote_lsn)
{
	Relation	rel;
	TupleTableSlot *slot;

	if (!yb_enable_pg_subscription)
		return;
	rel = yb_progress_relation(false /* missing_ok */ );

	slot = yb_progress_key_slot(rel, roident);
	slot->tts_values[1] = LSNGetDatum(remote_lsn);
	slot->tts_isnull[1] = false;
	ExecStoreVirtualTuple(slot);

	YBCExecuteInsertForDb(YbSystemDbOid(), rel, slot, ONCONFLICT_YB_REPLACE,
						  NULL /* ybctid */ , YB_TRANSACTIONAL);
	ExecDropSingleTupleTableSlot(slot);
}

/*
 * Forgets roident's progress, in the current transaction.  This runs whenever
 * the table exists, even with subscriptions disabled here: roidents are
 * reused, and a node with subscriptions enabled would load a row left behind
 * as the progress of the next origin to take that roident.
 */
void
YbDeleteOriginProgress(ReplOriginId roident)
{
	Relation	rel = yb_progress_relation(true /* missing_ok */ );
	TupleTableSlot *slot;
	EState	   *estate;

	if (!rel)
		return;

	estate = CreateExecutorState();
	slot = yb_progress_key_slot(rel, roident);
	ExecStoreVirtualTuple(slot);
	TABLETUPLE_YBCTID(slot) = YBCComputeYBTupleIdFromSlot(rel, slot);

	/*
	 * target_tuple_fetched lets the delete be buffered with the rest of the
	 * transaction; nothing is fetched, as in async.c.
	 */
	YBCExecuteDelete(rel, slot, NIL, true /* target_tuple_fetched */ ,
					 YB_TRANSACTIONAL, false /* changingPart */ ,
					 false /* persist_missing_row */ , estate);

	ExecDropSingleTupleTableSlot(slot);
	FreeExecutorState(estate);
}
