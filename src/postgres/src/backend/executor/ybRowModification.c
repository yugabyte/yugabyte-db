/*-------------------------------------------------------------------------
 *
 * ybRowModification.c
 *	  The YB rows that a statement modified, so that the statement skips a
 *	  row it reaches again, as heap_update and heap_delete let it.
 *
 * When a command tries to modify a heap tuple that the same command already
 * updated or deleted, heap_update and heap_delete report TM_SelfModified, and
 * the executor skips the row: no BEFORE ROW trigger fires, no index entry is
 * written, no RETURNING row is produced, and the row is not counted.  That
 * happens when a join returns a target row more than once (UPDATE ... FROM,
 * DELETE ... USING), when the ModifyTable nodes of writable CTEs target the
 * same row, and when a cross-partition UPDATE would move a row again.
 *
 * DocDB records each write's command id in its intent and decides from it what
 * a read sees, whether a write finds its row modified by a later command
 * (27000) and whether a row lock skips its row, see
 * PgsqlWriteRequestPB::self_modified_check and
 * PgsqlReadRequestPB::lock_command_id.  It cannot decide a skip by the same
 * command: by the time the write reaches the tablet, the executor did all the
 * above for the row.  So a statement whose ModifyTable nodes may reach a row
 * twice remembers the rows they modified, and they skip a row found among
 * them before its BEFORE ROW triggers fire.
 *
 * Only the statement's own nodes modify rows with its command id, so the set
 * belongs to its EState and lives as long as the statement: the ModifyTable
 * nodes of its writable CTEs share it, and an error or a query layer restart
 * discards it with the EState.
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
 *	  src/backend/executor/ybRowModification.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "access/xact.h"
#include "catalog/partition.h"
#include "common/hashfn.h"
#include "executor/tuptable.h"
#include "executor/ybModifyTable.h"
#include "executor/ybRowModification.h"
#include "nodes/plannodes.h"
#include "parser/parsetree.h"
#include "utils/datum.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "ybctid.h"

typedef struct YbRowKey
{
	Oid			relid;			/* parent and child rows can share a ybctid */
	Datum		ybctid;
} YbRowKey;

typedef struct YbModifiedRow
{
	YbRowKey	key;
	bool		inserted;		/* inserted the key */
	bool		modified;		/* updated or deleted the snapshot's version */
	bool		deleted;		/* the latest modification deleted the row */
} YbModifiedRow;

static uint32
YbRowKeyHash(const void *key, Size keysize)
{
	const YbRowKey *k = key;

	return hash_combine(murmurhash32(k->relid),
						datum_image_hash(k->ybctid, false, -1));
}

static int
YbRowKeyMatch(const void *key1, const void *key2, Size keysize)
{
	const YbRowKey *k1 = key1;
	const YbRowKey *k2 = key2;

	return !(k1->relid == k2->relid &&
			 datum_image_eq(k1->ybctid, k2->ybctid, false, -1));
}

/*
 * Whether the plan scans one of the target relations, given by their range
 * table indexes.
 */
static bool
YbPlanScansTarget(Plan *plan, Bitmapset *targets)
{
	ListCell   *lc;

	if (plan == NULL)
		return false;

	switch (nodeTag(plan))
	{
		case T_Append:
			foreach(lc, ((Append *) plan)->appendplans)
			{
				if (YbPlanScansTarget(lfirst(lc), targets))
					return true;
			}
			return false;
		case T_MergeAppend:
			foreach(lc, ((MergeAppend *) plan)->mergeplans)
			{
				if (YbPlanScansTarget(lfirst(lc), targets))
					return true;
			}
			return false;
		case T_SubqueryScan:
			return YbPlanScansTarget(((SubqueryScan *) plan)->subplan, targets);
		case T_SeqScan:
		case T_YbSeqScan:
		case T_SampleScan:
		case T_IndexScan:
		case T_IndexOnlyScan:
		case T_BitmapHeapScan:
		case T_YbBitmapTableScan:
		case T_TidScan:
		case T_TidRangeScan:
		case T_ForeignScan:
			return bms_is_member(((Scan *) plan)->scanrelid, targets);
		default:
			break;
	}

	return (YbPlanScansTarget(outerPlan(plan), targets) ||
			YbPlanScansTarget(innerPlan(plan), targets));
}

/*
 * Whether the plan can return a row of the target more than once: a join
 * other than a semi or anti join can match it with several rows, unless the
 * target is on its outer side and the planner proved that each outer row
 * matches at most one inner row.
 */
static bool
YbPlanMayRepeatRows(Plan *plan, Bitmapset *targets)
{
	ListCell   *lc;

	if (plan == NULL)
		return false;

	switch (nodeTag(plan))
	{
		case T_NestLoop:
		case T_MergeJoin:
		case T_HashJoin:
		case T_YbBatchedNestLoop:
			{
				Join	   *join = (Join *) plan;

				if (join->jointype != JOIN_SEMI &&
					join->jointype != JOIN_ANTI &&
					(YbPlanScansTarget(innerPlan(plan), targets) ||
					 (!join->inner_unique &&
					  YbPlanScansTarget(outerPlan(plan), targets))))
					return true;
				break;
			}
		case T_Append:
			foreach(lc, ((Append *) plan)->appendplans)
			{
				if (YbPlanMayRepeatRows(lfirst(lc), targets))
					return true;
			}
			break;
		case T_MergeAppend:
			foreach(lc, ((MergeAppend *) plan)->mergeplans)
			{
				if (YbPlanMayRepeatRows(lfirst(lc), targets))
					return true;
			}
			break;
		case T_SubqueryScan:
			return YbPlanMayRepeatRows(((SubqueryScan *) plan)->subplan, targets);
		default:
			break;
	}

	return (YbPlanMayRepeatRows(outerPlan(plan), targets) ||
			YbPlanMayRepeatRows(innerPlan(plan), targets));
}

/*
 * The relation whose rows a target relation of the statement holds: the root
 * of its partition tree, which is what an INSERT into a partitioned table
 * names while its rows go to the partitions.
 */
static Oid
YbTargetTreeRoot(PlannedStmt *pstmt, int rtindex)
{
	Oid			relid = rt_fetch(rtindex, pstmt->rtable)->relid;

	if (get_rel_relispartition(relid))
		relid = llast_oid(get_partition_ancestors(relid));
	return relid;
}

/*
 * Whether another ModifyTable node of the statement targets a relation of
 * the same partition tree as the node does.
 */
static bool
YbSharesTargetWithOtherNode(PlannedStmt *pstmt, ModifyTable *node)
{
	List	   *own = NIL;
	ListCell   *lc;
	bool		result = false;

	foreach(lc, node->resultRelations)
		own = list_append_unique_oid(own,
									 YbTargetTreeRoot(pstmt, lfirst_int(lc)));

	foreach(lc, pstmt->resultRelations)
	{
		/* set_plan_refs adds each node's rootRelation as well */
		if (list_member_int(node->resultRelations, lfirst_int(lc)) ||
			lfirst_int(lc) == node->rootRelation)
			continue;
		if (list_member_oid(own, YbTargetTreeRoot(pstmt, lfirst_int(lc))))
		{
			result = true;
			break;
		}
	}

	list_free(own);
	return result;
}

/*
 * Called when a ModifyTable node is initialized: decides whether the node
 * records the rows it modifies and checks them, which it does when it may
 * reach a row twice: its subplan can return a target row more than once, or
 * another ModifyTable node of the statement targets the same table.  An
 * INSERT ... ON CONFLICT DO UPDATE records them too: a later proposed row must
 * not find a row that a DO UPDATE moved to a new key as a conflict, see
 * YbIsRowDeletedByCommand, and fails on a row that the command already
 * modified, see YbIsRowModifiedByCommand.
 */
void
YbBeginRowModifications(ModifyTableState *mtstate)
{
	EState	   *estate = mtstate->ps.state;
	ModifyTable *node = (ModifyTable *) mtstate->ps.plan;

	if (node->onConflictAction == ONCONFLICT_UPDATE)
		mtstate->yb_track_row_modifications = true;
	else if (estate->es_plannedstmt->hasModifyingCTE &&
			 YbSharesTargetWithOtherNode(estate->es_plannedstmt, node))
		mtstate->yb_track_row_modifications = true;
	else if (node->operation == CMD_UPDATE || node->operation == CMD_DELETE)
	{
		Bitmapset  *targets = NULL;
		ListCell   *lc;

		foreach(lc, node->resultRelations)
			targets = bms_add_member(targets, lfirst_int(lc));
		mtstate->yb_track_row_modifications =
			YbPlanMayRepeatRows(outerPlan(node), targets);
		bms_free(targets);
	}
	else
		mtstate->yb_track_row_modifications = false;
}

static YbModifiedRow *
YbFindModifiedRow(EState *estate, Relation rel, Datum ybctid)
{
	YbRowKey	key = {RelationGetRelid(rel), ybctid};

	if (!estate->yb_modified_rows || !ybctid)
		return NULL;

	return hash_search(estate->yb_modified_rows, &key, HASH_FIND, NULL);
}

/*
 * A node that does not fetch its target rows, like a single-row UPDATE or
 * DELETE, has no ybctid in the plan slot: compute it from the key columns of
 * keySlot, so that the row can be checked and recorded.
 */
void
YbSetRowModificationKey(ModifyTableState *mtstate, Relation rel,
						TupleTableSlot *planSlot, TupleTableSlot *keySlot)
{
	if (!mtstate->yb_skip_fetch_target_tuple ||
		TABLETUPLE_YBCTID(planSlot) != 0 ||
		(!mtstate->yb_track_row_modifications &&
		 !mtstate->ps.state->yb_modified_rows))
		return;

	TABLETUPLE_YBCTID(planSlot) = YBCComputeYBTupleIdFromSlot(rel, keySlot);
}

/*
 * Records that the node's command modified the row in the slot.
 */
void
YbRecordRowModification(ModifyTableState *mtstate, Relation rel,
						TupleTableSlot *slot, YbRowModificationKind kind)
{
	EState	   *estate = mtstate->ps.state;
	YbRowKey	key;
	YbModifiedRow *entry;
	bool		found;
	MemoryContext oldcxt;

	if (!mtstate->yb_track_row_modifications)
		return;

	key.relid = RelationGetRelid(rel);
	key.ybctid = YBCGetYBTupleIdFromSlot(slot);
	if (!key.ybctid)
		return;

	oldcxt = MemoryContextSwitchTo(estate->es_query_cxt);
	if (!estate->yb_modified_rows)
	{
		HASHCTL		ctl;

		ctl.keysize = sizeof(YbRowKey);
		ctl.entrysize = sizeof(YbModifiedRow);
		ctl.hash = YbRowKeyHash;
		ctl.match = YbRowKeyMatch;
		ctl.hcxt = estate->es_query_cxt;
		estate->yb_modified_rows =
			hash_create("YbModifiedRows", 256, &ctl,
						HASH_ELEM | HASH_FUNCTION | HASH_COMPARE |
						HASH_CONTEXT);
	}

	entry = hash_search(estate->yb_modified_rows, &key, HASH_ENTER, &found);
	if (!found)
	{
		entry->key.ybctid = datumCopy(key.ybctid, false, -1);
		entry->inserted = false;
		entry->modified = false;
	}

	/*
	 * A key that the command deleted and then inserted again keeps the
	 * deleted version, which the command's snapshot shows.
	 */
	if (kind == YB_ROW_INSERTED)
		entry->inserted = true;
	else
		entry->modified = true;
	entry->deleted = (kind == YB_ROW_DELETED);
	MemoryContextSwitchTo(oldcxt);
}

static void
YbSetSelfModifiedFailureData(TM_FailureData *tmfd, CommandId cmax)
{
	ItemPointerSetInvalid(&tmfd->ctid);
	tmfd->xmax = GetTopTransactionIdIfAny();
	tmfd->cmax = cmax;
	tmfd->traversed = false;
}

/*
 * What heap_update or heap_delete would report for the row of the plan slot,
 * as far as the statement's own command goes: TM_SelfModified if it modified
 * the row, which the executor then skips, and TM_Invisible if it inserted it,
 * which only a node that does not fetch its target rows can try.  A later
 * command's modification is for the tablet to find, see
 * PgsqlWriteRequestPB::self_modified_check.
 */
TM_Result
YbGetRowModificationResult(EState *estate, Relation rel,
						   TupleTableSlot *planSlot, TM_FailureData *tmfd)
{
	YbModifiedRow *entry;

	entry = YbFindModifiedRow(estate, rel, YBCGetYBTupleIdFromSlot(planSlot));
	if (!entry || (!entry->modified && !entry->inserted))
		return TM_Ok;

	if (!entry->modified)
		return TM_Invisible;

	YbSetSelfModifiedFailureData(tmfd, estate->es_output_cid);
	return TM_SelfModified;
}

/*
 * The check that GetTupleForTrigger makes before BEFORE ROW UPDATE or DELETE
 * triggers fire, for a YB row: returns false if the command already modified
 * the row, which the caller then skips.
 */
bool
YbCheckTupleForTrigger(EState *estate, Relation rel, HeapTuple trigtuple,
					   TM_Result *tmresult, TM_FailureData *tmfd)
{
	YbModifiedRow *entry = YbFindModifiedRow(estate, rel,
											 HEAPTUPLE_YBCTID(trigtuple));

	if (!entry || !entry->modified)
		return true;

	if (tmresult)
		*tmresult = TM_SelfModified;
	if (tmfd)
		YbSetSelfModifiedFailureData(tmfd, estate->es_output_cid);
	return false;
}

/*
 * Whether the executing command deleted the row in the slot.
 */
bool
YbIsRowDeletedByCommand(EState *estate, Relation rel, TupleTableSlot *slot)
{
	YbModifiedRow *entry;
	HeapTuple	tuple;
	bool		should_free;

	if (!estate->yb_modified_rows)
		return false;

	tuple = ExecFetchSlotHeapTuple(slot, false, &should_free);
	entry = YbFindModifiedRow(estate, rel, HEAPTUPLE_YBCTID(tuple));
	if (should_free)
		heap_freetuple(tuple);

	return entry && entry->deleted;
}

/*
 * Whether the executing command inserted, updated or deleted the row, which
 * table_tuple_lock in ExecOnConflictUpdate finds invisible.
 */
bool
YbIsRowModifiedByCommand(EState *estate, Relation rel, Datum ybctid)
{
	YbModifiedRow *entry = YbFindModifiedRow(estate, rel, ybctid);

	return entry && (entry->inserted || entry->modified);
}
