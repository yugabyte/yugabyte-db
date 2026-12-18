/*-------------------------------------------------------------------------
 *
 * execReplication.c
 *	  miscellaneous executor routines for logical replication
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/executor/execReplication.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/amapi.h"
#include "access/commit_ts.h"
#include "access/genam.h"
#include "access/gist.h"
#include "access/relscan.h"
#include "access/tableam.h"
#include "access/transam.h"
#include "access/xact.h"
#include "access/heapam.h"
#include "catalog/catalog.h"
#include "catalog/pg_am_d.h"
#include "commands/trigger.h"
#include "executor/executor.h"
#include "executor/nodeModifyTable.h"
#include "replication/conflict.h"
#include "replication/logicalrelation.h"
#include "storage/lmgr.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/typcache.h"

/* YB includes */
#include "catalog/pg_yb_catalog_version_d.h"
#include "executor/ybModifyTable.h"
#include "executor/ybOptimizeModifyTable.h"
#include "optimizer/ybplan.h"
#include "pg_yb_utils.h"
#include "utils/datum.h"


static bool tuples_equal(TupleTableSlot *slot1, TupleTableSlot *slot2,
						 TypeCacheEntry **eq, Bitmapset *columns);
static bool repl_index_key_equal(Relation idxrel, TupleTableSlot *slot1,
								 TupleTableSlot *slot2, ScanKey skey);

/* YB declarations */
static HeapTuple YbBuildTriggerTupleFromSlot(TupleTableSlot *searchslot,
											 bool *shouldFree,
											 ItemPointer *tid);
static List *YbExecSimpleRelationInsert(ResultRelInfo *resultRelInfo,
										EState *estate,
										TupleTableSlot *slot);
static List *YbExecSimpleRelationUpdate(ResultRelInfo *resultRelInfo,
										EState *estate,
										TupleTableSlot *searchslot,
										TupleTableSlot *slot,
										bool *row_missing);
static bool YbExecSimpleRelationDelete(ResultRelInfo *resultRelInfo,
									   EState *estate,
									   TupleTableSlot *searchslot);

/*
 * Setup a ScanKey for a search in the relation 'rel' for a tuple 'key' that
 * is setup to match 'rel' (*NOT* idxrel!).
 *
 * Returns how many columns to use for the index scan.
 *
 * This is not a generic routine, idxrel must be PK, RI, or an index that can be
 * used for a REPLICA IDENTITY FULL table. See FindUsableIndexForReplicaIdentityFull()
 * for details.
 *
 * By definition, replication identity of a rel meets all limitations associated
 * with that. Note that any other index could also meet these limitations.
 */
static int
build_replindex_scan_key(ScanKey skey, Relation rel, Relation idxrel,
						 TupleTableSlot *searchslot)
{
	int			index_attoff;
	int			skey_attoff = 0;
	Datum		indclassDatum;
	oidvector  *opclass;
	int2vector *indkey = &idxrel->rd_index->indkey;

	indclassDatum = SysCacheGetAttrNotNull(INDEXRELID, idxrel->rd_indextuple,
										   Anum_pg_index_indclass);
	opclass = (oidvector *) DatumGetPointer(indclassDatum);

	/* Build scankey for every non-expression attribute in the index. */
	for (index_attoff = 0; index_attoff < IndexRelationGetNumberOfKeyAttributes(idxrel);
		 index_attoff++)
	{
		Oid			operator;
		Oid			optype;
		Oid			opfamily;
		RegProcedure regop;
		int			table_attno = indkey->values[index_attoff];
		StrategyNumber eq_strategy;

		if (!AttributeNumberIsValid(table_attno))
		{
			/*
			 * XXX: Currently, we don't support expressions in the scan key,
			 * see code below.
			 */
			continue;
		}

		/*
		 * Load the operator info.  We need this to get the equality operator
		 * function for the scan key.
		 */
		optype = get_opclass_input_type(opclass->values[index_attoff]);
		opfamily = get_opclass_family(opclass->values[index_attoff]);
		eq_strategy = IndexAmTranslateCompareType(COMPARE_EQ, idxrel->rd_rel->relam, opfamily, false);
		operator = get_opfamily_member(opfamily, optype,
									   optype,
									   eq_strategy);

		if (!OidIsValid(operator))
			elog(ERROR, "missing operator %d(%u,%u) in opfamily %u",
				 eq_strategy, optype, optype, opfamily);

		regop = get_opcode(operator);

		/* Initialize the scankey. */
		ScanKeyInit(&skey[skey_attoff],
					index_attoff + 1,
					eq_strategy,
					regop,
					searchslot->tts_values[table_attno - 1]);

		skey[skey_attoff].sk_collation = idxrel->rd_indcollation[index_attoff];

		/* Check for null value. */
		if (searchslot->tts_isnull[table_attno - 1])
			skey[skey_attoff].sk_flags |= (SK_ISNULL | SK_SEARCHNULL);

		/*
		 * YB: a YB scan pushes a NULL search down as IS NULL, which has no
		 * operator, so build the key as the executor builds IS NULL.
		 */
		if (IsYBRelation(rel) && searchslot->tts_isnull[table_attno - 1])
			ScanKeyEntryInitialize(&skey[skey_attoff],
								   SK_ISNULL | SK_SEARCHNULL,
								   index_attoff + 1,
								   InvalidStrategy,
								   InvalidOid,	/* subtype */
								   idxrel->rd_indcollation[index_attoff],
								   InvalidOid,	/* procedure */
								   (Datum) 0);

		skey_attoff++;
	}

	/* There must always be at least one attribute for the index scan. */
	Assert(skey_attoff > 0);

	return skey_attoff;
}


/*
 * Helper function to check if it is necessary to re-fetch and lock the tuple
 * due to concurrent modifications. This function should be called after
 * invoking table_tuple_lock.
 */
static bool
should_refetch_tuple(TM_Result res, TM_FailureData *tmfd)
{
	bool		refetch = false;

	switch (res)
	{
		case TM_Ok:
			break;
		case TM_Updated:
			/* XXX: Improve handling here */
			if (ItemPointerIndicatesMovedPartitions(&tmfd->ctid))
				ereport(LOG,
						(errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
						 errmsg("tuple to be locked was already moved to another partition due to concurrent update, retrying")));
			else
				ereport(LOG,
						(errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
						 errmsg("concurrent update, retrying")));
			refetch = true;
			break;
		case TM_Deleted:
			/* XXX: Improve handling here */
			ereport(LOG,
					(errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
					 errmsg("concurrent delete, retrying")));
			refetch = true;
			break;
		case TM_Invisible:
			elog(ERROR, "attempted to lock invisible tuple");
			break;
		default:
			elog(ERROR, "unexpected table_tuple_lock status: %u", res);
			break;
	}

	return refetch;
}

/*
 * Search the relation 'rel' for tuple using the index.
 *
 * If a matching tuple is found, lock it with lockmode, fill the slot with its
 * contents, and return true.  Return false otherwise.
 *
 * 'skipduplicates' specifies whether the first matching tuple can be used
 * without comparing it against 'searchslot', unless the index scan sets
 * xs_recheck (as with a lossy GiST index for WITHOUT OVERLAPS), in which case
 * only the index key columns are compared, using the index's own equality
 * semantics. If false, all matching tuples are compared against 'searchslot',
 * which must contain a complete row.
 */
bool
RelationFindReplTupleByIndex(Relation rel, Oid idxoid,
							 bool skipduplicates,
							 LockTupleMode lockmode,
							 TupleTableSlot *searchslot,
							 TupleTableSlot *outslot)
{
	ScanKeyData skey[INDEX_MAX_KEYS];
	int			skey_attoff;
	IndexScanDesc scan;
	SnapshotData snap;
	TransactionId xwait;
	Relation	idxrel;
	bool		found;
	TypeCacheEntry **eq = NULL;

	/* Open the index. */
	idxrel = index_open(idxoid, RowExclusiveLock);

	InitDirtySnapshot(snap);

	/* Build scan key. */
	skey_attoff = build_replindex_scan_key(skey, rel, idxrel, searchslot);

	/* Start an index scan. */
	scan = index_beginscan(rel, idxrel,
						   &snap, NULL, skey_attoff, 0, SO_NONE);

retry:
	found = false;

	index_rescan(scan, skey, skey_attoff, NULL, 0);

	/* Try to find the tuple */
	while (index_getnext_slot(scan, ForwardScanDirection, outslot))
	{
		/*
		 * Avoid expensive equality check if the index is primary key or
		 * replica identity index, unless the index scan indicates that a
		 * recheck is needed.
		 */
		if (!skipduplicates)
		{
			if (eq == NULL)
				eq = palloc0_array(TypeCacheEntry *, outslot->tts_tupleDescriptor->natts);

			if (!tuples_equal(outslot, searchslot, eq, NULL))
				continue;
		}
		else if (scan->xs_recheck &&
				 !repl_index_key_equal(idxrel, outslot, searchslot, skey))
			continue;

		ExecMaterializeSlot(outslot);

		/* YB: no locker to wait for; see RelationFindReplTupleSeq. */
		if (IsYBRelation(rel))
		{
			found = true;
			break;
		}

		xwait = TransactionIdIsValid(snap.xmin) ?
			snap.xmin : snap.xmax;

		/*
		 * If the tuple is locked, wait for locking transaction to finish and
		 * retry.
		 */
		if (TransactionIdIsValid(xwait))
		{
			XactLockTableWait(xwait, NULL, NULL, XLTW_None);
			goto retry;
		}

		/* Found our tuple and it's not locked */
		found = true;
		break;
	}

	/* YB: no lock for a YB relation; see RelationFindReplTupleSeq. */
	/* Found tuple, try to lock it in the lockmode. */
	if (found && !IsYBRelation(rel))
	{
		TM_FailureData tmfd;
		TM_Result	res;

		PushActiveSnapshot(GetLatestSnapshot());

		res = table_tuple_lock(rel, &(outslot->tts_tid), GetActiveSnapshot(),
							   outslot,
							   GetCurrentCommandId(false),
							   lockmode,
							   LockWaitBlock,
							   0 /* don't follow updates */ ,
							   &tmfd);

		PopActiveSnapshot();

		if (should_refetch_tuple(res, &tmfd))
			goto retry;
	}

	index_endscan(scan);

	/* Don't release lock until commit. */
	index_close(idxrel, NoLock);

	return found;
}

/*
 * Compare the tuples in the slots by checking if they have equal values.
 *
 * If 'columns' is not null, only the columns specified within it will be
 * considered for the equality check, ignoring all other columns.
 */
static bool
tuples_equal(TupleTableSlot *slot1, TupleTableSlot *slot2,
			 TypeCacheEntry **eq, Bitmapset *columns)
{
	int			attrnum;

	Assert(slot1->tts_tupleDescriptor->natts ==
		   slot2->tts_tupleDescriptor->natts);

	slot_getallattrs(slot1);
	slot_getallattrs(slot2);

	/* Check equality of the attributes. */
	for (attrnum = 0; attrnum < slot1->tts_tupleDescriptor->natts; attrnum++)
	{
		Form_pg_attribute att;
		TypeCacheEntry *typentry;

		att = TupleDescAttr(slot1->tts_tupleDescriptor, attrnum);

		/*
		 * Ignore dropped and generated columns as the publisher doesn't send
		 * those
		 */
		if (att->attisdropped || att->attgenerated)
			continue;

		/*
		 * Ignore columns that are not listed for checking.
		 */
		if (columns &&
			!bms_is_member(att->attnum - FirstLowInvalidHeapAttributeNumber,
						   columns))
			continue;

		/*
		 * If one value is NULL and other is not, then they are certainly not
		 * equal
		 */
		if (slot1->tts_isnull[attrnum] != slot2->tts_isnull[attrnum])
			return false;

		/*
		 * If both are NULL, they can be considered equal.
		 */
		if (slot1->tts_isnull[attrnum] || slot2->tts_isnull[attrnum])
			continue;

		typentry = eq[attrnum];
		if (typentry == NULL)
		{
			typentry = lookup_type_cache(att->atttypid,
										 TYPECACHE_EQ_OPR_FINFO);
			if (!OidIsValid(typentry->eq_opr_finfo.fn_oid))
				ereport(ERROR,
						(errcode(ERRCODE_UNDEFINED_FUNCTION),
						 errmsg("could not identify an equality operator for type %s",
								format_type_be(att->atttypid))));
			eq[attrnum] = typentry;
		}

		if (!DatumGetBool(FunctionCall2Coll(&typentry->eq_opr_finfo,
											att->attcollation,
											slot1->tts_values[attrnum],
											slot2->tts_values[attrnum])))
			return false;
	}

	return true;
}

/*
 * Compare the key columns of index 'idxrel' between the two slots, using the
 * equality operators and collations of the scan key 'skey' built by
 * build_replindex_scan_key().
 */
static bool
repl_index_key_equal(Relation idxrel, TupleTableSlot *slot1,
					 TupleTableSlot *slot2, ScanKey skey)
{
	Assert(slot1->tts_tupleDescriptor->natts ==
		   slot2->tts_tupleDescriptor->natts);

	for (int i = 0; i < idxrel->rd_index->indnkeyatts; i++)
	{
		AttrNumber	keycol = idxrel->rd_index->indkey.values[i];
		Datum		value1;
		Datum		value2;
		bool		isnull1;
		bool		isnull2;

		value1 = slot_getattr(slot1, keycol, &isnull1);
		value2 = slot_getattr(slot2, keycol, &isnull2);

		/*
		 * If one value is NULL and other is not, then they are certainly not
		 * equal
		 */
		if (isnull1 != isnull2)
			return false;

		/*
		 * If both are NULL, they can be considered equal.
		 */
		if (isnull1 || isnull2)
			continue;

		if (!DatumGetBool(FunctionCall2Coll(&skey[i].sk_func,
											skey[i].sk_collation,
											value1, value2)))
			return false;
	}

	return true;
}

/*
 * Search the relation 'rel' for tuple using the sequential scan.
 *
 * If a matching tuple is found, lock it with lockmode, fill the slot with its
 * contents, and return true.  Return false otherwise.
 *
 * Note that this stops on the first matching tuple.
 *
 * This can obviously be quite slow on tables that have more than few rows.
 */
bool
RelationFindReplTupleSeq(Relation rel, LockTupleMode lockmode,
						 TupleTableSlot *searchslot, TupleTableSlot *outslot)
{
	TupleTableSlot *scanslot;
	TableScanDesc scan;
	SnapshotData snap;
	TypeCacheEntry **eq;
	TransactionId xwait;
	bool		found;
	TupleDesc	desc PG_USED_FOR_ASSERTS_ONLY = RelationGetDescr(rel);

	Assert(equalTupleDescs(desc, outslot->tts_tupleDescriptor));

	eq = palloc0_array(TypeCacheEntry *, outslot->tts_tupleDescriptor->natts);

	/* Start a heap scan. */
	InitDirtySnapshot(snap);
	scan = table_beginscan(rel, &snap, 0, NULL,
						   SO_NONE);
	scanslot = table_slot_create(rel, NULL);

retry:
	found = false;

	/*
	 * YB: no rescan of a YB scan.  table_rescan reaches heap_rescan, which
	 * resets a heap read stream a YB scan doesn't have, and crashes.  The scan
	 * was just begun and is never retried (see below).
	 */
	if (!IsYBRelation(rel))
		table_rescan(scan, NULL);

	/* Try to find the tuple */
	while (table_scan_getnextslot(scan, ForwardScanDirection, scanslot))
	{
		if (!tuples_equal(scanslot, searchslot, eq, NULL))
			continue;

		found = true;
		ExecCopySlot(outslot, scanslot);

		/*
		 * YB: nothing fills the dirty snapshot, so there is no locker to wait
		 * for; same as check_exclusion_or_unique_constraint's YB branch.
		 */
		if (IsYBRelation(rel))
			break;

		xwait = TransactionIdIsValid(snap.xmin) ?
			snap.xmin : snap.xmax;

		/*
		 * If the tuple is locked, wait for locking transaction to finish and
		 * retry.
		 */
		if (TransactionIdIsValid(xwait))
		{
			XactLockTableWait(xwait, NULL, NULL, XLTW_None);
			goto retry;
		}

		/* Found our tuple and it's not locked */
		break;
	}

	/*
	 * YB: no lock for a YB relation.  YB slots carry the row already and
	 * identify it by ybctid, while table_tuple_lock expects a buffer heap
	 * tuple addressed by ctid.
	 */
	/* Found tuple, try to lock it in the lockmode. */
	if (found && !IsYBRelation(rel))
	{
		TM_FailureData tmfd;
		TM_Result	res;

		PushActiveSnapshot(GetLatestSnapshot());

		res = table_tuple_lock(rel, &(outslot->tts_tid), GetActiveSnapshot(),
							   outslot,
							   GetCurrentCommandId(false),
							   lockmode,
							   LockWaitBlock,
							   0 /* don't follow updates */ ,
							   &tmfd);

		PopActiveSnapshot();

		if (should_refetch_tuple(res, &tmfd))
			goto retry;
	}

	table_endscan(scan);
	ExecDropSingleTupleTableSlot(scanslot);

	return found;
}

/*
 * Build additional index information necessary for conflict detection.
 */
static void
BuildConflictIndexInfo(ResultRelInfo *resultRelInfo, Oid conflictindex)
{
	for (int i = 0; i < resultRelInfo->ri_NumIndices; i++)
	{
		Relation	indexRelation = resultRelInfo->ri_IndexRelationDescs[i];
		IndexInfo  *indexRelationInfo = resultRelInfo->ri_IndexRelationInfo[i];

		if (conflictindex != RelationGetRelid(indexRelation))
			continue;

		/*
		 * This Assert will fail if BuildSpeculativeIndexInfo() is called
		 * twice for the given index.
		 */
		Assert(indexRelationInfo->ii_UniqueOps == NULL);

		BuildSpeculativeIndexInfo(indexRelation, indexRelationInfo);
	}
}

/*
 * If the tuple is recently dead and was deleted by a transaction with a newer
 * commit timestamp than previously recorded, update the associated transaction
 * ID, commit time, and origin. This helps ensure that conflict detection uses
 * the most recent and relevant deletion metadata.
 */
static void
update_most_recent_deletion_info(TupleTableSlot *scanslot,
								 TransactionId oldestxmin,
								 TransactionId *delete_xid,
								 TimestampTz *delete_time,
								 ReplOriginId *delete_origin)
{
	BufferHeapTupleTableSlot *hslot;
	HeapTuple	tuple;
	Buffer		buf;
	bool		recently_dead = false;
	TransactionId xmax;
	TimestampTz localts;
	ReplOriginId localorigin;

	hslot = (BufferHeapTupleTableSlot *) scanslot;

	tuple = ExecFetchSlotHeapTuple(scanslot, false, NULL);
	buf = hslot->buffer;

	LockBuffer(buf, BUFFER_LOCK_SHARE);

	/*
	 * We do not consider HEAPTUPLE_DEAD status because it indicates either
	 * tuples whose inserting transaction was aborted (meaning there is no
	 * commit timestamp or origin), or tuples deleted by a transaction older
	 * than oldestxmin, making it safe to ignore them during conflict
	 * detection (See comments atop worker.c for details).
	 */
	if (HeapTupleSatisfiesVacuum(tuple, oldestxmin, buf) == HEAPTUPLE_RECENTLY_DEAD)
		recently_dead = true;

	LockBuffer(buf, BUFFER_LOCK_UNLOCK);

	if (!recently_dead)
		return;

	xmax = HeapTupleHeaderGetUpdateXid(tuple->t_data);
	if (!TransactionIdIsValid(xmax))
		return;

	/* Select the dead tuple with the most recent commit timestamp */
	if (TransactionIdGetCommitTsData(xmax, &localts, &localorigin) &&
		TimestampDifferenceExceeds(*delete_time, localts, 0))
	{
		*delete_xid = xmax;
		*delete_time = localts;
		*delete_origin = localorigin;
	}
}

/*
 * Searches the relation 'rel' for the most recently deleted tuple that matches
 * the values in 'searchslot' and is not yet removable by VACUUM. The function
 * returns the transaction ID, origin, and commit timestamp of the transaction
 * that deleted this tuple.
 *
 * If 'identidxoid' is valid, it is the replica identity or primary key
 * index, and only its key columns are compared. Otherwise, all columns are
 * compared.
 *
 * 'oldestxmin' acts as a cutoff transaction ID. Tuples deleted by transactions
 * with IDs >= 'oldestxmin' are considered recently dead and are eligible for
 * conflict detection.
 *
 * Instead of stopping at the first match, we scan all matching dead tuples to
 * identify most recent deletion. This is crucial because only the latest
 * deletion is relevant for resolving conflicts.
 *
 * For example, consider a scenario on the subscriber where a row is deleted,
 * re-inserted, and then deleted again only on the subscriber:
 *
 *   - (pk, 1) - deleted at 9:00,
 *   - (pk, 1) - deleted at 9:02,
 *
 * Now, a remote update arrives: (pk, 1) -> (pk, 2), timestamped at 9:01.
 *
 * If we mistakenly return the older deletion (9:00), the system may wrongly
 * apply the remote update using a last-update-wins strategy. Instead, we must
 * recognize the more recent deletion at 9:02 and skip the update. See
 * comments atop worker.c for details. Note, as of now, conflict resolution
 * is not implemented. Consequently, the system may incorrectly report the
 * older tuple as the conflicted one, leading to misleading results.
 *
 * The commit timestamp of the deleting transaction is used to determine which
 * tuple was deleted most recently.
 */
bool
RelationFindDeletedTupleInfoSeq(Relation rel, Oid identidxoid,
								TupleTableSlot *searchslot,
								TransactionId oldestxmin,
								TransactionId *delete_xid,
								ReplOriginId *delete_origin,
								TimestampTz *delete_time)
{
	TupleTableSlot *scanslot;
	TableScanDesc scan;
	TypeCacheEntry **eq;
	Bitmapset  *indexbitmap = NULL;
	TupleDesc	desc PG_USED_FOR_ASSERTS_ONLY = RelationGetDescr(rel);

	Assert(equalTupleDescs(desc, searchslot->tts_tupleDescriptor));

	*delete_xid = InvalidTransactionId;
	*delete_origin = InvalidReplOriginId;
	*delete_time = 0;

	/*
	 * If the caller's replica identity key or primary key is unusable for
	 * locating deleted tuples (see IsIndexUsableForFindingDeletedTuple), a
	 * full table scan becomes necessary. In such cases, comparing the entire
	 * tuple is not required, since the remote tuple might not include all
	 * column values. Instead, the indexed columns alone are sufficient to
	 * identify the target tuple (see logicalrep_rel_mark_updatable).
	 */
	if (OidIsValid(identidxoid))
	{
		/* The index must have been locked already */
		Relation	idxrel = index_open(identidxoid, NoLock);

		/*
		 * The index may no longer be the replica identity if DROP INDEX
		 * CONCURRENTLY or REINDEX CONCURRENTLY ran meanwhile, but it stays
		 * unique and non-partial, which is all we rely on. See
		 * FindReplTupleInLocalRel().
		 */
		Assert(idxrel->rd_index->indisunique);
		Assert(heap_attisnull(idxrel->rd_indextuple, Anum_pg_index_indpred,
							  NULL));

		for (int i = 0; i < idxrel->rd_index->indnkeyatts; i++)
			indexbitmap = bms_add_member(indexbitmap,
										 idxrel->rd_index->indkey.values[i] -
										 FirstLowInvalidHeapAttributeNumber);

		index_close(idxrel, NoLock);
	}

	eq = palloc0_array(TypeCacheEntry *, searchslot->tts_tupleDescriptor->natts);

	/*
	 * Start a heap scan using SnapshotAny to identify dead tuples that are
	 * not visible under a standard MVCC snapshot. Tuples from transactions
	 * not yet committed or those just committed prior to the scan are
	 * excluded in update_most_recent_deletion_info().
	 */
	scan = table_beginscan(rel, SnapshotAny, 0, NULL,
						   SO_NONE);
	scanslot = table_slot_create(rel, NULL);

	table_rescan(scan, NULL);

	/* Try to find the tuple */
	while (table_scan_getnextslot(scan, ForwardScanDirection, scanslot))
	{
		if (!tuples_equal(scanslot, searchslot, eq, indexbitmap))
			continue;

		update_most_recent_deletion_info(scanslot, oldestxmin, delete_xid,
										 delete_time, delete_origin);
	}

	table_endscan(scan);
	ExecDropSingleTupleTableSlot(scanslot);

	return *delete_time != 0;
}

/*
 * Similar to RelationFindDeletedTupleInfoSeq() but using index scan to locate
 * the deleted tuple.
 *
 * 'skipduplicates' works as in RelationFindReplTupleByIndex().
 */
bool
RelationFindDeletedTupleInfoByIndex(Relation rel, Oid idxoid,
									bool skipduplicates,
									TupleTableSlot *searchslot,
									TransactionId oldestxmin,
									TransactionId *delete_xid,
									ReplOriginId *delete_origin,
									TimestampTz *delete_time)
{
	Relation	idxrel;
	ScanKeyData skey[INDEX_MAX_KEYS];
	int			skey_attoff;
	IndexScanDesc scan;
	TupleTableSlot *scanslot;
	TypeCacheEntry **eq = NULL;
	TupleDesc	desc PG_USED_FOR_ASSERTS_ONLY = RelationGetDescr(rel);

	Assert(equalTupleDescs(desc, searchslot->tts_tupleDescriptor));
	Assert(OidIsValid(idxoid));

	*delete_xid = InvalidTransactionId;
	*delete_time = 0;
	*delete_origin = InvalidReplOriginId;

	scanslot = table_slot_create(rel, NULL);

	idxrel = index_open(idxoid, RowExclusiveLock);

	/* Build scan key. */
	skey_attoff = build_replindex_scan_key(skey, rel, idxrel, searchslot);

	/*
	 * Start an index scan using SnapshotAny to identify dead tuples that are
	 * not visible under a standard MVCC snapshot. Tuples from transactions
	 * not yet committed or those just committed prior to the scan are
	 * excluded in update_most_recent_deletion_info().
	 */
	scan = index_beginscan(rel, idxrel,
						   SnapshotAny, NULL, skey_attoff, 0, SO_NONE);

	index_rescan(scan, skey, skey_attoff, NULL, 0);

	/* Try to find the tuple */
	while (index_getnext_slot(scan, ForwardScanDirection, scanslot))
	{
		/*
		 * Avoid expensive equality check if the index is primary key or
		 * replica identity index, unless the index scan indicates that a
		 * recheck is needed.
		 */
		if (!skipduplicates)
		{
			if (eq == NULL)
				eq = palloc0_array(TypeCacheEntry *, scanslot->tts_tupleDescriptor->natts);

			if (!tuples_equal(scanslot, searchslot, eq, NULL))
				continue;
		}
		else if (scan->xs_recheck &&
				 !repl_index_key_equal(idxrel, scanslot, searchslot, skey))
			continue;

		update_most_recent_deletion_info(scanslot, oldestxmin, delete_xid,
										 delete_time, delete_origin);
	}

	index_endscan(scan);

	index_close(idxrel, NoLock);

	ExecDropSingleTupleTableSlot(scanslot);

	return *delete_time != 0;
}

/*
 * Find the tuple that violates the passed unique index (conflictindex).
 *
 * If the conflicting tuple is found return true, otherwise false.
 *
 * We lock the tuple to avoid getting it deleted before the caller can fetch
 * the required information. Note that if the tuple is deleted before a lock
 * is acquired, we will retry to find the conflicting tuple again.
 */
static bool
FindConflictTuple(ResultRelInfo *resultRelInfo, EState *estate,
				  Oid conflictindex, TupleTableSlot *slot,
				  TupleTableSlot **conflictslot)
{
	Relation	rel = resultRelInfo->ri_RelationDesc;
	ItemPointerData conflictTid;
	TM_FailureData tmfd;
	TM_Result	res;

	TupleTableSlot *yb_conflict_slot = NULL;

	*conflictslot = NULL;

	/*
	 * TODO(#34102): For a YB relation, lock and report the row returned in
	 * yb_conflict_slot instead of locking by conflictTid.  Unreachable today:
	 * the YB apply path (YbExecSimpleRelationInsert/Update) passes no arbiter
	 * indexes, so no conflict is checked for here.
	 */
	Assert(!IsYBRelation(rel));

	/*
	 * Build additional information required to check constraints violations.
	 * See check_exclusion_or_unique_constraint().
	 */
	BuildConflictIndexInfo(resultRelInfo, conflictindex);

retry:
	if (ExecCheckIndexConstraints(resultRelInfo, slot, estate,
								  &conflictTid, &slot->tts_tid,
								  list_make1_oid(conflictindex),
								  &yb_conflict_slot))
	{
		if (*conflictslot)
			ExecDropSingleTupleTableSlot(*conflictslot);

		*conflictslot = NULL;
		return false;
	}

	*conflictslot = table_slot_create(rel, NULL);

	PushActiveSnapshot(GetLatestSnapshot());

	res = table_tuple_lock(rel, &conflictTid, GetActiveSnapshot(),
						   *conflictslot,
						   GetCurrentCommandId(false),
						   LockTupleShare,
						   LockWaitBlock,
						   0 /* don't follow updates */ ,
						   &tmfd);

	PopActiveSnapshot();

	if (should_refetch_tuple(res, &tmfd))
		goto retry;

	return true;
}

/*
 * Check all the unique indexes in 'recheckIndexes' for conflict with the
 * tuple in 'remoteslot' and report if found.
 */
static void
CheckAndReportConflict(ResultRelInfo *resultRelInfo, EState *estate,
					   ConflictType type, List *recheckIndexes,
					   TupleTableSlot *searchslot, TupleTableSlot *remoteslot)
{
	List	   *conflicttuples = NIL;
	TupleTableSlot *conflictslot;

	/* Check all the unique indexes for conflicts */
	foreach_oid(uniqueidx, resultRelInfo->ri_onConflictArbiterIndexes)
	{
		if (list_member_oid(recheckIndexes, uniqueidx) &&
			FindConflictTuple(resultRelInfo, estate, uniqueidx, remoteslot,
							  &conflictslot))
		{
			ConflictTupleInfo *conflicttuple = palloc0_object(ConflictTupleInfo);

			conflicttuple->slot = conflictslot;
			conflicttuple->indexoid = uniqueidx;

			GetTupleTransactionInfo(conflictslot, &conflicttuple->xmin,
									&conflicttuple->origin, &conflicttuple->ts);

			conflicttuples = lappend(conflicttuples, conflicttuple);
		}
	}

	/* Report the conflict, if found */
	if (conflicttuples)
		ReportApplyConflict(estate, resultRelInfo, ERROR,
							list_length(conflicttuples) > 1 ? CT_MULTIPLE_UNIQUE_CONFLICTS : type,
							searchslot, remoteslot, conflicttuples);
}

/*
 * Insert tuple represented in the slot to the relation, update the indexes,
 * and execute any constraints and per-row triggers.
 *
 * Caller is responsible for opening the indexes.
 */
void
ExecSimpleRelationInsert(ResultRelInfo *resultRelInfo,
						 EState *estate, TupleTableSlot *slot)
{
	bool		skip_tuple = false;
	Relation	rel = resultRelInfo->ri_RelationDesc;

	/* For now we support only tables. */
	Assert(rel->rd_rel->relkind == RELKIND_RELATION);

	CheckCmdReplicaIdentity(rel, CMD_INSERT);

	/* BEFORE ROW INSERT Triggers */
	if (resultRelInfo->ri_TrigDesc &&
		resultRelInfo->ri_TrigDesc->trig_insert_before_row)
	{
		if (!ExecBRInsertTriggers(estate, resultRelInfo, slot))
			skip_tuple = true;	/* "do nothing" */
	}

	if (!skip_tuple)
	{
		List	   *recheckIndexes = NIL;
		List	   *conflictindexes;
		bool		conflict = false;

		/* Compute stored generated columns */
		if (rel->rd_att->constr &&
			rel->rd_att->constr->has_generated_stored)
			ExecComputeStoredGenerated(resultRelInfo, estate, slot,
									   CMD_INSERT);

		/* Check the constraints of the tuple */
		if (rel->rd_att->constr)
			ExecConstraints(resultRelInfo, slot, estate, NULL /* YB: no mtstate */ );
		if (rel->rd_rel->relispartition)
			ExecPartitionCheck(resultRelInfo, slot, estate, true);

		if (IsYBRelation(rel))	/* YB: DocDB write, not the heap AM */
			recheckIndexes = YbExecSimpleRelationInsert(resultRelInfo, estate,
														slot);
		else
		{
			/* OK, store the tuple and create index entries for it */
			simple_table_tuple_insert(resultRelInfo->ri_RelationDesc, slot);

			conflictindexes = resultRelInfo->ri_onConflictArbiterIndexes;

			if (resultRelInfo->ri_NumIndices > 0)
			{
				uint32		flags;

				if (conflictindexes != NIL)
					flags = EIIT_NO_DUPE_ERROR;
				else
					flags = 0;
				recheckIndexes = ExecInsertIndexTuples(resultRelInfo,
													   estate, flags,
													   slot, conflictindexes,
													   &conflict);
			}

			/*
			 * Checks the conflict indexes to fetch the conflicting local row and
			 * reports the conflict. We perform this check here, instead of
			 * performing an additional index scan before the actual insertion and
			 * reporting the conflict if any conflicting rows are found. This is
			 * to avoid the overhead of executing the extra scan for each INSERT
			 * operation, even when no conflict arises, which could introduce
			 * significant overhead to replication, particularly in cases where
			 * conflicts are rare.
			 *
			 * XXX OTOH, this could lead to clean-up effort for dead tuples added
			 * in heap and index in case of conflicts. But as conflicts shouldn't
			 * be a frequent thing so we preferred to save the performance
			 * overhead of extra scan before each insertion.
			 */
			if (conflict)
				CheckAndReportConflict(resultRelInfo, estate, CT_INSERT_EXISTS,
									   recheckIndexes, NULL, slot);
		}						/* YB */

		/* AFTER ROW INSERT Triggers */
		ExecARInsertTriggers(estate, resultRelInfo, slot,
							 recheckIndexes, NULL);

		/*
		 * XXX we should in theory pass a TransitionCaptureState object to the
		 * above to capture transition tuples, but after statement triggers
		 * don't actually get fired by replication yet anyway
		 */

		list_free(recheckIndexes);
	}
}

/*
 * Find the searchslot tuple and update it with data in the slot,
 * update the indexes, and execute any constraints and per-row triggers.
 *
 * Caller is responsible for opening the indexes.
 *
 * YB: yb_row_missing, when not NULL, is set if the row turned out not to
 * exist.  The write-only apply path reports the row as found without reading
 * it, so that is only known once the write reports how many rows it affected.
 */
void
ExecSimpleRelationUpdate(ResultRelInfo *resultRelInfo,
						 EState *estate, EPQState *epqstate,
						 TupleTableSlot *searchslot, TupleTableSlot *slot,
						 bool *yb_row_missing)
{
	bool		skip_tuple = false;
	Relation	rel = resultRelInfo->ri_RelationDesc;
	ItemPointer tid = &(searchslot->tts_tid);

	/* YB declarations */
	HeapTuple	yb_oldtup = NULL;
	bool		yb_should_free = false;

	/*
	 * Relations that must not be a logical replication target are rejected
	 * before we get here; see CheckSubscriptionTargetRel().
	 */
	Assert(rel->rd_rel->relkind == RELKIND_RELATION);
	Assert(!IsCatalogRelation(rel));

	CheckCmdReplicaIdentity(rel, CMD_UPDATE);

	/*
	 * YB: triggers need an old tuple, and there is no ctid to fetch it by;
	 * materialize it from the slot, as the normal YB executor path does via
	 * the wholerow junk attribute.
	 */
	if (IsYBRelation(rel) &&
		resultRelInfo->ri_TrigDesc &&
		(resultRelInfo->ri_TrigDesc->trig_update_before_row ||
		 resultRelInfo->ri_TrigDesc->trig_update_after_row))
		yb_oldtup = YbBuildTriggerTupleFromSlot(searchslot,
												&yb_should_free, &tid);

	/* BEFORE ROW UPDATE Triggers */
	if (resultRelInfo->ri_TrigDesc &&
		resultRelInfo->ri_TrigDesc->trig_update_before_row)
	{
		if (!ExecBRUpdateTriggers(estate, epqstate, resultRelInfo,
								  tid, yb_oldtup, slot, NULL, NULL, false))
			skip_tuple = true;	/* "do nothing" */
	}

	if (!skip_tuple)
	{
		List	   *recheckIndexes = NIL;
		TU_UpdateIndexes update_indexes;
		List	   *conflictindexes;
		bool		conflict = false;

		/* Compute stored generated columns */
		if (rel->rd_att->constr &&
			rel->rd_att->constr->has_generated_stored)
			ExecComputeStoredGenerated(resultRelInfo, estate, slot,
									   CMD_UPDATE);

		/* Check the constraints of the tuple */
		if (rel->rd_att->constr)
			ExecConstraints(resultRelInfo, slot, estate, NULL /* YB: no mtstate */ );
		if (rel->rd_rel->relispartition)
			ExecPartitionCheck(resultRelInfo, slot, estate, true);

		if (IsYBRelation(rel))	/* YB: DocDB write, not the heap AM */
			recheckIndexes = YbExecSimpleRelationUpdate(resultRelInfo, estate,
														searchslot, slot,
														yb_row_missing);
		else
		{
			simple_table_tuple_update(rel, tid, slot, estate->es_snapshot,
									  &update_indexes);

			conflictindexes = resultRelInfo->ri_onConflictArbiterIndexes;

			if (resultRelInfo->ri_NumIndices > 0 && (update_indexes != TU_None))
			{
				uint32		flags = EIIT_IS_UPDATE;

				if (conflictindexes != NIL)
					flags |= EIIT_NO_DUPE_ERROR;
				if (update_indexes == TU_Summarizing)
					flags |= EIIT_ONLY_SUMMARIZING;
				recheckIndexes = ExecInsertIndexTuples(resultRelInfo,
													   estate, flags,
													   slot, conflictindexes,
													   &conflict);
			}

			/*
			 * Refer to the comments above the call to CheckAndReportConflict() in
			 * ExecSimpleRelationInsert to understand why this check is done at
			 * this point.
			 */
			if (conflict)
				CheckAndReportConflict(resultRelInfo, estate, CT_UPDATE_EXISTS,
									   recheckIndexes, searchslot, slot);
		}						/* YB */

		/* AFTER ROW UPDATE Triggers */
		ExecARUpdateTriggers(estate, resultRelInfo,
							 NULL, NULL,
							 tid, yb_oldtup, slot,
							 recheckIndexes, NULL, false);

		list_free(recheckIndexes);
	}

	if (yb_should_free)
		heap_freetuple(yb_oldtup);
}

/*
 * Find the searchslot tuple and delete it, and execute any constraints
 * and per-row triggers.
 *
 * Caller is responsible for opening the indexes.
 *
 * YB: yb_row_missing is set as for ExecSimpleRelationUpdate.
 */
void
ExecSimpleRelationDelete(ResultRelInfo *resultRelInfo,
						 EState *estate, EPQState *epqstate,
						 TupleTableSlot *searchslot,
						 bool *yb_row_missing)
{
	bool		skip_tuple = false;
	Relation	rel = resultRelInfo->ri_RelationDesc;
	ItemPointer tid = &searchslot->tts_tid;

	/* YB declarations */
	HeapTuple	yb_oldtup = NULL;
	bool		yb_should_free = false;

	CheckCmdReplicaIdentity(rel, CMD_DELETE);

	/*
	 * YB: triggers need an old tuple, and there is no ctid to fetch it by;
	 * materialize it from the slot.  See ExecSimpleRelationUpdate.
	 */
	if (IsYBRelation(rel) &&
		resultRelInfo->ri_TrigDesc &&
		(resultRelInfo->ri_TrigDesc->trig_delete_before_row ||
		 resultRelInfo->ri_TrigDesc->trig_delete_after_row))
		yb_oldtup = YbBuildTriggerTupleFromSlot(searchslot,
												&yb_should_free, &tid);

	/* BEFORE ROW DELETE Triggers */
	if (resultRelInfo->ri_TrigDesc &&
		resultRelInfo->ri_TrigDesc->trig_delete_before_row)
	{
		skip_tuple = !ExecBRDeleteTriggers(estate, epqstate, resultRelInfo,
										   tid, yb_oldtup, NULL, NULL, NULL, false);
	}

	if (!skip_tuple)
	{
		if (IsYBRelation(rel))	/* YB: DocDB write, not the heap AM */
		{
			bool		row_deleted =
				YbExecSimpleRelationDelete(resultRelInfo, estate, searchslot);

			if (yb_row_missing)
				*yb_row_missing = !row_deleted;
		}
		else
		{
			/* OK, delete the tuple */
			simple_table_tuple_delete(rel, tid, estate->es_snapshot);
		}						/* YB */

		/* AFTER ROW DELETE Triggers */
		ExecARDeleteTriggers(estate, resultRelInfo,
							 tid, yb_oldtup, NULL, false);
	}

	if (yb_should_free)
		heap_freetuple(yb_oldtup);
}

/*
 * Check if command can be executed with current replica identity.
 */
void
CheckCmdReplicaIdentity(Relation rel, CmdType cmd)
{
	PublicationDesc pubdesc;

	/*
	 * Skip checking the replica identity for partitioned tables, because the
	 * operations are actually performed on the leaf partitions.
	 */
	if (rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE)
		return;

	/* We only need to do checks for UPDATE and DELETE. */
	if (cmd != CMD_UPDATE && cmd != CMD_DELETE)
		return;

	/*
	 * It is only safe to execute UPDATE/DELETE if the relation does not
	 * publish UPDATEs or DELETEs, or all the following conditions are
	 * satisfied:
	 *
	 * 1. All columns, referenced in the row filters from publications which
	 * the relation is in, are valid - i.e. when all referenced columns are
	 * part of REPLICA IDENTITY.
	 *
	 * 2. All columns, referenced in the column lists are valid - i.e. when
	 * all columns referenced in the REPLICA IDENTITY are covered by the
	 * column list.
	 *
	 * 3. All generated columns in REPLICA IDENTITY of the relation, are valid
	 * - i.e. when all these generated columns are published.
	 *
	 * XXX We could optimize it by first checking whether any of the
	 * publications have a row filter or column list for this relation, or if
	 * the relation contains a generated column. If none of these exist and
	 * the relation has replica identity then we can avoid building the
	 * descriptor but as this happens only one time it doesn't seem worth the
	 * additional complexity.
	 */
	RelationBuildPublicationDesc(rel, &pubdesc);
	if (cmd == CMD_UPDATE && !pubdesc.rf_valid_for_update)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_COLUMN_REFERENCE),
				 errmsg("cannot update table \"%s\"",
						RelationGetRelationName(rel)),
				 errdetail("Column used in the publication WHERE expression is not part of the replica identity.")));
	else if (cmd == CMD_UPDATE && !pubdesc.cols_valid_for_update)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_COLUMN_REFERENCE),
				 errmsg("cannot update table \"%s\"",
						RelationGetRelationName(rel)),
				 errdetail("Column list used by the publication does not cover the replica identity.")));
	else if (cmd == CMD_UPDATE && !pubdesc.gencols_valid_for_update)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_COLUMN_REFERENCE),
				 errmsg("cannot update table \"%s\"",
						RelationGetRelationName(rel)),
				 errdetail("Replica identity must not contain unpublished generated columns.")));
	else if (cmd == CMD_DELETE && !pubdesc.rf_valid_for_delete)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_COLUMN_REFERENCE),
				 errmsg("cannot delete from table \"%s\"",
						RelationGetRelationName(rel)),
				 errdetail("Column used in the publication WHERE expression is not part of the replica identity.")));
	else if (cmd == CMD_DELETE && !pubdesc.cols_valid_for_delete)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_COLUMN_REFERENCE),
				 errmsg("cannot delete from table \"%s\"",
						RelationGetRelationName(rel)),
				 errdetail("Column list used by the publication does not cover the replica identity.")));
	else if (cmd == CMD_DELETE && !pubdesc.gencols_valid_for_delete)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_COLUMN_REFERENCE),
				 errmsg("cannot delete from table \"%s\"",
						RelationGetRelationName(rel)),
				 errdetail("Replica identity must not contain unpublished generated columns.")));

	/* If relation has replica identity we are always good. */
	if (OidIsValid(RelationGetReplicaIndex(rel)))
		return;

	/* REPLICA IDENTITY FULL is also good for UPDATE/DELETE. */
	if (rel->rd_rel->relreplident == REPLICA_IDENTITY_FULL)
		return;

	/*
	 * YB: When yb_cdcsdk_allow_dml_without_pk is true, allow UPDATE/DELETE
	 * for DEFAULT and CHANGE replica identity even without a PK.
	 * When false (default), both fall through to the error below (PG parity).
	 */
	if (IsYugaByteEnabled() &&
		(rel->rd_rel->relreplident == YB_REPLICA_IDENTITY_CHANGE ||
		 rel->rd_rel->relreplident == REPLICA_IDENTITY_DEFAULT) &&
		yb_cdcsdk_allow_dml_without_pk)
		return;

	/*
	 * YB: In per-database catalog version mode at the end of a global-impact
	 * DDL statement, we internally call yb_increment_all_db_catalog_versions
	 * which sets yb_non_ddl_txn_for_sys_tables_allowed to true in order to
	 * update pg_yb_catalog_version table. More generally, a user may want
	 * to manually set yb_non_ddl_txn_for_sys_tables_allowed to true and then
	 * perform an update on pg_yb_catalog_version table to force catalog cache
	 * refresh.
	 * NOTE: we may need to allow more system tables in YB context.
	 *
	 * TODO(#20143): Revisit if and when we introduce support for replica
	 * identity, to identify how REPLICA_IDENTITY_NOTHING is handled here.
	 */
	if (IsYugaByteEnabled() &&
		yb_non_ddl_txn_for_sys_tables_allowed)
		return;

	/*
	 * This is UPDATE/DELETE and there is no replica identity.
	 *
	 * Check if the table publishes UPDATES or DELETES.
	 */
	if (cmd == CMD_UPDATE && pubdesc.pubactions.pubupdate)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("cannot update table \"%s\" because it does not have a replica identity and publishes updates",
						RelationGetRelationName(rel)),
				 errhint("To enable updating the table, set REPLICA IDENTITY using ALTER TABLE.")));
	else if (cmd == CMD_DELETE && pubdesc.pubactions.pubdelete)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("cannot delete from table \"%s\" because it does not have a replica identity and publishes deletes",
						RelationGetRelationName(rel)),
				 errhint("To enable deleting from the table, set REPLICA IDENTITY using ALTER TABLE.")));
}


/*
 * Check that the local relation can be used as a logical replication target,
 * and that its relkind aligns with the relkind of the relation on the
 * publisher.
 *
 * The nspname and relname are only needed for error reporting.
 */
void
CheckSubscriptionTargetRel(Oid relid, char remoterelkind,
						   const char *nspname, const char *relname)
{
	char		localrelkind = get_rel_relkind(relid);

	if (localrelkind != RELKIND_RELATION &&
		localrelkind != RELKIND_PARTITIONED_TABLE &&
		localrelkind != RELKIND_SEQUENCE)
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("cannot use relation \"%s.%s\" as logical replication target",
						nspname, relname),
				 errdetail_relkind_not_supported(localrelkind)));

	/*
	 * Some relations must never be written by an apply worker.  System
	 * catalogs hold data that the server maintains for itself, and a
	 * temporary relation belongs to the session that created it.  A
	 * PostgreSQL publisher refuses to publish any of them, but the target
	 * relation is named by the publisher, which doesn't have to be a
	 * PostgreSQL server, so we can't rely on that.
	 */
	if (IsCatalogRelationOid(relid))
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("cannot use relation \"%s.%s\" as logical replication target",
						nspname, relname),
				 errdetail("This operation is not supported for system tables.")));

	/*
	 * Reject temporary relations.  Accessing a temporary relation of another
	 * session is rejected when its buffers are read, but that is much later
	 * than here, after we have already looked at its metadata.
	 */
	if (get_rel_persistence(relid) == RELPERSISTENCE_TEMP)
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("cannot use relation \"%s.%s\" as logical replication target",
						nspname, relname),
				 errdetail("This operation is not supported for temporary tables.")));

	/*
	 * Allow RELKIND_RELATION and RELKIND_PARTITIONED_TABLE to be treated
	 * interchangeably, but ensure that sequences (RELKIND_SEQUENCE) match
	 * exactly on both publisher and subscriber.
	 */
	if ((localrelkind == RELKIND_SEQUENCE && remoterelkind != RELKIND_SEQUENCE) ||
		(localrelkind != RELKIND_SEQUENCE && remoterelkind == RELKIND_SEQUENCE))
		ereport(ERROR,
				errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
		/* translator: 3rd and 4th %s are "sequence" or "table" */
				errmsg("relation \"%s.%s\" type mismatch: source \"%s\", target \"%s\"",
					   nspname, relname,
					   remoterelkind == RELKIND_SEQUENCE ? "sequence" : "table",
					   localrelkind == RELKIND_SEQUENCE ? "sequence" : "table"));
}

/*
 * Materialize a slot into a HeapTuple for the trigger functions.  They
 * assert exactly one of (tupleid, fdw_trigtuple) is valid and a YB slot has no
 * ctid, so t_self is left invalid and carries the ybctid, as in the normal YB
 * executor path.  *tid points at that t_self; free the tuple if *shouldFree.
 */
static HeapTuple
YbBuildTriggerTupleFromSlot(TupleTableSlot *searchslot,
							bool *shouldFree,
							ItemPointer *tid)
{
	HeapTuple	oldtup;

	/* Materializing, so this either returns a tuple or errors out. */
	oldtup = ExecFetchSlotHeapTuple(searchslot, true, shouldFree);
	ItemPointerSetInvalid(&(oldtup->t_self));
	oldtup->t_tableOid = searchslot->tts_tableOid;
	HEAPTUPLE_YBCTID(oldtup) = TABLETUPLE_YBCTID(searchslot);
	*tid = &(oldtup->t_self);
	return oldtup;
}

/*
 * Return true if any primary key column differs between the old and new
 * tuples of a replicated UPDATE.  updatedCols cannot answer it: on this path it
 * holds every column the publisher sent, which always includes the key.
 * datum_image_eq sizes a varlena by toast_raw_datum_size, which ignores whether
 * the header is the stored value's 1 byte or the replicated value's 4.
 */
static bool
YbReplPrimaryKeyChanged(Relation rel,
						TupleTableSlot *old_slot,
						TupleTableSlot *new_slot)
{
	Bitmapset  *pkey = YBGetTablePrimaryKeyBms(rel);
	AttrNumber	minattr = YBGetFirstLowInvalidAttributeNumber(rel);
	int			col = -1;

	while ((col = bms_next_member(pkey, col)) >= 0)
	{
		AttrNumber	attnum = col + minattr;
		Form_pg_attribute att = TupleDescAttr(RelationGetDescr(rel), attnum - 1);
		Datum		old_val,
					new_val;
		bool		old_null,
					new_null;

		old_val = slot_getattr(old_slot, attnum, &old_null);
		new_val = slot_getattr(new_slot, attnum, &new_null);

		if (old_null != new_null ||
			(!old_null &&
			 !datum_image_eq(old_val, new_val, att->attbyval, att->attlen)))
			return true;
	}
	return false;
}

/*
 * Remove the row's secondary index entries - a DocDB row write does not.
 * oldYbctid must be the storage ybctid: it is a key column of every non-unique
 * index, so a zero would write tombstones keyed on 0 and leave the real entries
 * behind.  The delete leaf gets it as a side effect of YBCExecuteDelete, hence
 * the assert.
 */
static void
YbReplDeleteIndexTuples(ResultRelInfo *resultRelInfo, Datum oldYbctid,
						TupleTableSlot *searchslot, EState *estate)
{
	HeapTuple	oldtuple;
	bool		shouldFree;

	Assert(oldYbctid != 0);

	oldtuple = ExecFetchSlotHeapTuple(searchslot, false, &shouldFree);
	ExecDeleteIndexTuples(resultRelInfo, oldYbctid, oldtuple,
						  false /* persist_missing_row */ , estate);
	if (shouldFree)
		pfree(oldtuple);
}

/*
 * Apply a replicated INSERT, returning the indexes needing recheck.
 * Separate from ExecSimpleRelationInsert so that body stays a one-line branch
 * and merges textually.  All three leaves rely on worker.c building a fresh
 * EState per change (create_edata_for_relation / finish_edata), which makes the
 * per-tuple allocations safe without pfrees.
 */
static List *
YbExecSimpleRelationInsert(ResultRelInfo *resultRelInfo, EState *estate,
						   TupleTableSlot *slot)
{
	Relation	rel = resultRelInfo->ri_RelationDesc;
	List	   *recheckIndexes = NIL;
	MemoryContext oldContext;

	oldContext = MemoryContextSwitchTo(GetPerTupleMemoryContext(estate));
	slot->tts_tableOid = RelationGetRelid(rel);

	/*
	 * A conflicting row raises DocDB's duplicate-key error, so the apply
	 * fails and retries as on PG, but without upstream's insert_exists report
	 * and conflict counter (#34102).  That includes a transaction resent after
	 * a worker restart: no durable apply progress is recorded yet, so a
	 * restarted worker starts from the slot's confirmed position (see
	 * ApplyWorkerMain).  TODO: a follow-up diff records progress durably so
	 * replayed transactions are skipped.
	 */
	YBCExecuteInsert(rel, slot, ONCONFLICT_NONE);

	if (YBCRelInfoHasSecondaryIndices(resultRelInfo))
		recheckIndexes = ExecInsertIndexTuples(resultRelInfo, estate, 0, slot,
											   NIL, NULL);

	MemoryContextSwitchTo(oldContext);
	return recheckIndexes;
}

/*
 * Apply has no ModifyTable plan; an empty one makes every plan-derived
 * step in YBCExecuteUpdate a no-op.  Read-only - unconstify at the call site
 * rather than handing out a mutable process-wide plan.
 */
static const ModifyTable yb_repl_mt_plan = {
	.plan.type = T_ModifyTable,
	.operation = CMD_UPDATE,
};

/*
 * The columns YBCExecuteUpdate may write for a replicated UPDATE.  Key
 * columns are excluded - bound via ybctid, and YBCExecuteUpdate asserts
 * updatedCols names none.  whole_row is the trigger / stored-generated case;
 * spelling the set out beats the InvalidAttrNumber sentinel, which would bind
 * every column including the key.  updatedCols must already be in rel's
 * attribute numbers.
 */
static Bitmapset *
YbReplUpdatedCols(Relation rel, Bitmapset *updatedCols, bool whole_row)
{
	TupleDesc	desc = RelationGetDescr(rel);
	AttrNumber	minattr = YBGetFirstLowInvalidAttributeNumber(rel);
	Bitmapset  *cols = NULL;

	if (!whole_row)
		cols = bms_copy(updatedCols);
	else
		for (int idx = 0; idx < desc->natts; idx++)
		{
			AttrNumber	attnum = TupleDescAttr(desc, idx)->attnum;

			if (IsRealYBColumn(rel, attnum))
				cols = bms_add_member(cols, attnum - minattr);
		}

	return bms_del_members(cols, YBGetTablePrimaryKeyBms(rel));
}

/*
 * Update the secondary indexes for a replicated UPDATE of a row that was
 * read, as an SQL UPDATE does: the planner's affected-entity map, built here
 * per row since apply has no plan, and the old and new values decide which
 * indexes it touches, so one none of whose columns changed is skipped.  The
 * skip list is cleared before the AFTER triggers, which keep their own checks.
 */
static List *
YbReplUpdateIndexTuples(ResultRelInfo *resultRelInfo, EState *estate,
						Datum oldYbctid, TupleTableSlot *searchslot,
						TupleTableSlot *slot, Bitmapset *updatedCols)
{
	Relation	rel = resultRelInfo->ri_RelationDesc;
	ModifyTable plan = yb_repl_mt_plan;
	ModifyTableState mtstate = {0};
	Bitmapset  *cols = bms_copy(updatedCols);
	TupleTableSlot *cmpslot;
	HeapTuple	oldtuple;
	bool		shouldFree;
	List	   *recheckIndexes;

	plan.yb_skip_entities = YbInitSkippableEntities(NIL);
	plan.yb_update_affected_entities =
		YbComputeAffectedEntitiesForRelation(&plan, rel, cols);
	mtstate.ps.plan = &plan.plan;
	mtstate.yb_is_update_optimization_enabled =
		plan.yb_update_affected_entities != NULL &&
		YbIsUpdateOptimizationEnabled();

	/*
	 * The comparison is bytewise, and the message's values carry 4-byte
	 * varlena headers where the stored row has 1-byte ones: compare the new
	 * row formed as a stored one is.
	 */
	cmpslot = MakeSingleTupleTableSlot(RelationGetDescr(rel), &TTSOpsHeapTuple);
	ExecStoreHeapTuple(ExecCopySlotHeapTuple(slot), cmpslot, true);

	oldtuple = ExecFetchSlotHeapTuple(searchslot, false, &shouldFree);
	YbCopySkippableEntities(&estate->yb_skip_entities, plan.yb_skip_entities);
	YbComputeModifiedColumnsAndSkippableEntities(&mtstate, resultRelInfo,
												 estate, oldtuple, cmpslot,
												 &cols,
												 false /* beforeRowUpdateTriggerFired */ );
	ExecDropSingleTupleTableSlot(cmpslot);
	recheckIndexes = YbExecUpdateIndexTuples(resultRelInfo, slot, oldYbctid,
											 oldtuple, NULL /* tupleid */ ,
											 estate, cols,
											 false /* is_pk_updated */ ,
											 yb_enable_inplace_index_update);
	YbClearSkippableEntities(&estate->yb_skip_entities);
	if (shouldFree)
		pfree(oldtuple);
	return recheckIndexes;
}

/*
 * Apply a replicated UPDATE to a DocDB-backed relation, returning the
 * indexes needing recheck.  See YbExecSimpleRelationInsert on why this is a
 * separate function.
 */
static List *
YbExecSimpleRelationUpdate(ResultRelInfo *resultRelInfo, EState *estate,
						   TupleTableSlot *searchslot, TupleTableSlot *slot,
						   bool *row_missing)
{
	Relation	rel = resultRelInfo->ri_RelationDesc;
	List	   *recheckIndexes = NIL;
	Bitmapset  *updatedCols;
	Datum		oldYbctid;
	bool		target_tuple_fetched;
	bool		pk_changed;
	bool		whole_row;
	bool		row_found = true;
	MemoryContext oldContext;

	oldContext = MemoryContextSwitchTo(GetPerTupleMemoryContext(estate));

	searchslot->tts_tableOid = RelationGetRelid(rel);
	slot->tts_tableOid = RelationGetRelid(rel);
	/*
	 * For a routed partition this maps the root's columns to the leaf's
	 * attribute numbers (PG16+), which matters for a leaf that had a column
	 * dropped.
	 */
	updatedCols = ExecGetUpdatedCols(resultRelInfo, estate);

	/*
	 * A zero ybctid encodes "nothing read this row"; derive it from the key
	 * columns then.  The old index entries are keyed by this ybctid, so capture
	 * it from searchslot before the write, never from the new tuple.
	 */
	target_tuple_fetched = (TABLETUPLE_YBCTID(searchslot) != 0);
	if (!target_tuple_fetched)
		TABLETUPLE_YBCTID(searchslot) =
			YBCComputeYBTupleIdFromSlot(rel, searchslot);
	oldYbctid = TABLETUPLE_YBCTID(searchslot);

	/*
	 * The bitmap was fixed from the message, but a BEFORE ROW UPDATE trigger or
	 * ExecComputeStoredGenerated can have changed the slot since.  Only a read
	 * row's slot is written whole: every value in it is the row's true value,
	 * where an unread row's slot has NULL for every unsent column.  A blind
	 * write is allowed only when neither of them runs.
	 */
	whole_row = target_tuple_fetched &&
		((resultRelInfo->ri_TrigDesc &&
		  resultRelInfo->ri_TrigDesc->trig_update_before_row) ||
		 (rel->rd_att->constr &&
		  rel->rd_att->constr->has_generated_stored));
	updatedCols = YbReplUpdatedCols(rel, updatedCols, whole_row);

	pk_changed = YbReplPrimaryKeyChanged(rel, searchslot, slot);
	if (pk_changed)
	{
		/*
		 * The ybctid is the row's DocDB key, so a key change cannot be applied
		 * in place - delete plus insert, as ExecUpdateAct routes it.  Neither
		 * half checks that the row exists, so it must have been read: written
		 * blind, the insert would re-create a row missing here, where PG skips
		 * the change.  YbReplUpdateNeedsLocalRow makes every key change read.
		 */
		if (!target_tuple_fetched)
			elog(ERROR, "key-changing UPDATE of an unread row in \"%s\"",
				 RelationGetRelationName(rel));
		YBCExecuteUpdateReplace(rel, searchslot, slot, estate);
	}
	else
	{
		/*
		 * An unread row may be missing, which only the write's
		 * rows-affected count reveals; canSetTag requests that count, at the
		 * cost of a synchronous write instead of a batched one.
		 */
		row_found = YBCExecuteUpdate(resultRelInfo,
									 searchslot,
									 slot,
									 NULL,	/* oldtuple */
									 estate,
									 unconstify(ModifyTable *, &yb_repl_mt_plan),
									 target_tuple_fetched,
									 YB_TRANSACTIONAL,
									 updatedCols,
									 !target_tuple_fetched);	/* canSetTag */
	}
	if (row_missing)
		*row_missing = !row_found;

	if (row_found && YBCRelInfoHasSecondaryIndices(resultRelInfo))
	{
		if (target_tuple_fetched && !pk_changed)
			recheckIndexes = YbReplUpdateIndexTuples(resultRelInfo, estate,
													 oldYbctid, searchslot,
													 slot, updatedCols);
		else
		{
			/* Only a key change: a row written unread has no secondary index. */
			Assert(pk_changed);
			YbReplDeleteIndexTuples(resultRelInfo, oldYbctid, searchslot,
									estate);
			recheckIndexes = ExecInsertIndexTuples(resultRelInfo, estate,
												   EIIT_IS_UPDATE, slot,
												   NIL, NULL);
		}
	}

	MemoryContextSwitchTo(oldContext);
	return recheckIndexes;
}

/*
 * Apply a replicated DELETE to a DocDB-backed relation.  See
 * YbExecSimpleRelationInsert on why this is a separate function.
 */
static bool
YbExecSimpleRelationDelete(ResultRelInfo *resultRelInfo, EState *estate,
						   TupleTableSlot *searchslot)
{
	Relation	rel = resultRelInfo->ri_RelationDesc;
	MemoryContext oldContext;
	bool		row_deleted;

	oldContext = MemoryContextSwitchTo(GetPerTupleMemoryContext(estate));
	searchslot->tts_tableOid = RelationGetRelid(rel);

	/*
	 * For an unread row (zero ybctid) YBCExecuteDelete derives the ybctid
	 * and requests the rows-affected count, which tells a missing row apart.
	 */
	row_deleted = YBCExecuteDelete(rel, searchslot, NIL,
								   TABLETUPLE_YBCTID(searchslot) != 0,	/* target_tuple_fetched */
								   YB_TRANSACTIONAL,
								   false,	/* changingPart */
								   false,	/* persist_missing_row */
								   estate);

	if (row_deleted && YBCRelInfoHasSecondaryIndices(resultRelInfo))
		/* YBCExecuteDelete stored the row's ybctid on searchslot. */
		YbReplDeleteIndexTuples(resultRelInfo, TABLETUPLE_YBCTID(searchslot),
								searchslot, estate);

	MemoryContextSwitchTo(oldContext);
	return row_deleted;
}
