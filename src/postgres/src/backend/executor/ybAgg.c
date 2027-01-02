/*--------------------------------------------------------------------------------------------------
 *
 * ybAgg.c
 *        YB routines for pushing GROUP BY aggregates down to DocDB.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
 * in compliance with the License.  You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software distributed under the License
 * is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
 * or implied.  See the License for the specific language governing permissions and limitations
 * under the License.
 *
 * IDENTIFICATION
 *        src/backend/executor/ybAgg.c
 *
 *--------------------------------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/parallel.h"
#include "catalog/pg_index.h"
#include "executor/executor.h"
#include "executor/ybAgg.h"
#include "nodes/pathnodes.h"
#include "parser/parsetree.h"
#include "pg_yb_utils.h"
#include "utils/rel.h"

static AttrNumber *yb_grouped_get_scan_col_idx(AggState *aggstate);
static bool yb_grouped_index_scan_supported(ScanState *ss,
											const AttrNumber *group_key_attnos,
											int num_group_keys);
static bool yb_grouped_keys_match_index_prefix(Relation index_rel,
											   const AttrNumber *group_key_attnos,
											   int num_group_keys);

/*
 * Checks specific to grouped pushdown. The caller has made the shared ones.
 * On success, stores the scan-slot attno of each group key in
 * yb_grp_scan_colidx.
 */
bool
yb_agg_grouped_pushdown_supported(AggState *aggstate, ScanState *ss)
{
	Agg		   *aggnode = (Agg *) aggstate->ss.ps.plan;
	AttrNumber *group_key_attnos;

	/*
	 * Reject a HAVING clause. aggstate->ss.ps.qual is the HAVING clause of
	 * this Agg, which Postgres evaluates on each finished group. It is not the
	 * filter of the scan below, which yb_agg_pushdown_supported checks.
	 *
	 * TODO(aman.mangal): support the HAVING clause with grouped pushdown.
	 */
	if (aggstate->ss.ps.qual)
		return false;

	/*
	 * Grouped pushdown is supported only on an Index Scan or an Index Only
	 * Scan.
	 */
	if (!IsA(ss, IndexScanState) && !IsA(ss, IndexOnlyScanState))
		return false;

	/*
	 * Reject a partition that the query reaches through its parent table, as
	 * a conservative choice, since grouped pushdown has not been tested with
	 * partitioned tables. Such a scan is right below this Agg with
	 * partitionwise aggregation, or when pruning leaves one partition and the
	 * planner removes the Append. The planner adds an AppendRelInfo for each
	 * partition that it expands from a parent, so a scan whose relid is a
	 * child in appendRelations was reached through the parent. A partition
	 * named directly in the query has no AppendRelInfo and is pushed down
	 * like any other table.
	 */
	if (ss->ss_currentRelation &&
		ss->ss_currentRelation->rd_rel->relispartition)
	{
		Index		scanrelid = ((Scan *) ss->ps.plan)->scanrelid;
		ListCell   *lc;

		/*
		 * Parallel workers get no appendRelations (see ExecSerializePlan),
		 * so they cannot tell how the partition was reached.
		 */
		if (IsParallelWorker())
			return false;

		foreach(lc, aggstate->ss.ps.state->es_plannedstmt->appendRelations)
		{
			if (lfirst_node(AppendRelInfo, lc)->child_relid == scanrelid)
				return false;
		}
	}

	group_key_attnos = yb_grouped_get_scan_col_idx(aggstate);
	if (group_key_attnos == NULL)
		return false;

	if (!yb_grouped_index_scan_supported(ss, group_key_attnos,
										 aggnode->numCols))
		return false;

	aggstate->yb_grp_scan_colidx = group_key_attnos;
	return true;
}

/*
 * For each grouping key, the scan-slot attno where PgGate writes its value, or
 * NULL if a key is not a plain column of the scan.
 *
 * grpColIdx cannot be used for this. It is a position in the scan's target
 * list, which is the row that the scan returns after projection. With
 * pushdown, the scan does not project. PgGate fills the scan slot directly and
 * writes each column at its own attno - 1. The two differ whenever the target
 * list does not list the columns in slot order. For example, take an
 * IndexScan on t (v, k, PRIMARY KEY (k)) for "GROUP BY k". Its target list
 * may be (k, v), so grpColIdx is 1 while k is written at attno 2.
 *
 * The target entry at grpColIdx gives the slot attno. For an IndexScan it is a
 * table Var, and the scan slot is shaped like the table, so varattno is a
 * table attno. For an IndexOnlyScan it is an INDEX_VAR, and the scan slot is
 * shaped like indextlist, so varattno is the key's position in indextlist, not
 * a table attno.
 */
static AttrNumber *
yb_grouped_get_scan_col_idx(AggState *aggstate)
{
	Agg		   *aggnode = (Agg *) aggstate->ss.ps.plan;
	PlanState  *outer_ps = outerPlanState(aggstate);
	List	   *outer_tlist = outer_ps->plan->targetlist;
	AttrNumber *attnos;

	Assert(aggnode->numCols >= 1);
	Assert(IsA(outer_ps, IndexScanState) || IsA(outer_ps, IndexOnlyScanState));

	attnos = palloc_array(AttrNumber, aggnode->numCols);
	for (int i = 0; i < aggnode->numCols; ++i)
	{
		int			group_col_idx = aggnode->grpColIdx[i];
		TargetEntry *group_tle;
		Var		   *group_var;

		/* An expression key, such as GROUP BY a + 1, has no slot attno. */
		group_tle = get_tle_by_resno(outer_tlist, group_col_idx);
		Assert(group_tle != NULL);
		if (!IsA(group_tle->expr, Var))
			return NULL;

		/* A system column or a whole-row Var has no slot attno. */
		group_var = castNode(Var, group_tle->expr);
		if (group_var->varattno <= 0)
			return NULL;

		/* set_indexonlyscan_references makes every Var an INDEX_VAR. */
		Assert(!IsA(outer_ps->plan, IndexOnlyScan) ||
			   group_var->varno == INDEX_VAR);

		attnos[i] = group_var->varattno;
	}
	return attnos;
}

/*
 * Checks that depend on the scan type. ss is an Index Scan or an Index Only
 * Scan.
 */
static bool
yb_grouped_index_scan_supported(ScanState *ss,
								const AttrNumber *group_key_attnos,
								int num_group_keys)
{
	bool		index_only = IsA(ss, IndexOnlyScanState);
	Relation	index;
	YbMergeScanInfo *merge_scan_info;

	Assert(num_group_keys >= 1);
	if (index_only)
	{
		index = castNode(IndexOnlyScanState, ss)->ioss_RelationDesc;
		merge_scan_info = ((IndexOnlyScan *) ss->ps.plan)->yb_merge_scan_info;
	}
	else
	{
		index = castNode(IndexScanState, ss)->iss_RelationDesc;
		merge_scan_info = ((IndexScan *) ss->ps.plan)->yb_merge_scan_info;
	}
	Assert(index != NULL);

	/*
	 * A merge scan merges one stream per IN value on its sort columns, which
	 * a grouped request does not return. TODO(#38305)
	 */
	if (merge_scan_info != NULL)
		return false;

	/*
	 * An Index Scan aggregates on the table tablets, which are in primary key
	 * order. A secondary Index Scan fetches table rows by ybctid, in no key
	 * order. An Index Only Scan must read a secondary index, because its scan
	 * slot holds the index columns. ybcincanreturn is false for a primary
	 * key, so the planner builds a primary Index Only Scan only for a query
	 * that reads no columns, as count(*) does.
	 */
	if (index->rd_index->indisprimary == index_only)
		return false;

	return yb_grouped_keys_match_index_prefix(index, group_key_attnos,
											  num_group_keys);
}

/*
 * True when the group keys are the leading columns of index_rel, in order.
 * Then the partials of one group arrive consecutively, and GroupAggregate can
 * merge them. A primary key scan reads table rows, so its keys are table
 * attnos. A secondary index is read by an Index Only Scan, so its keys are
 * index column positions. The access method maps scan keys the same way, see
 * ybMergeScanStreamColAttnum.
 */
static bool
yb_grouped_keys_match_index_prefix(Relation index_rel,
								   const AttrNumber *group_key_attnos,
								   int num_group_keys)
{
	Form_pg_index index_form = index_rel->rd_index;

	if (index_form->indnkeyatts < num_group_keys)
		return false;

	/*
	 * A hash column is not ordered across tablets, and hash columns come
	 * first. This check is defensive. The planner puts a sorted Agg directly
	 * on a hash scan only when an equality binds every hash column, and then
	 * it drops those columns from the group keys.
	 */
	if (YbGetIndexKeySortOrdering(index_rel) == SORTBY_HASH)
		return false;

	for (int i = 0; i < num_group_keys; ++i)
	{
		AttrNumber	index_attno = index_form->indkey.values[i];

		/* An expression column has indkey 0 and never matches. */
		if (index_attno <= 0)
			return false;

		if (group_key_attnos[i] !=
			(index_form->indisprimary ? index_attno : i + 1))
			return false;
	}
	return true;
}

/*
 * Returns the number of columns before the aggregates in a grouped pushdown
 * scan slot. That is every column of the table for an Index Scan, dropped ones
 * included, and every entry of indextlist for an Index Only Scan. pggate
 * writes aggregate number n at this position plus n, and the scan node sizes
 * its slot with it.
 */
int
YbAggScanSlotBase(Scan *plan, TupleDesc rel_desc)
{
	Assert(plan != NULL);
	if (IsA(plan, IndexOnlyScan))
		return list_length(((IndexOnlyScan *) plan)->indextlist);
	return rel_desc->natts;
}

/*
 * Builds the scan slot descriptor for aggregate pushdown. For plain pushdown,
 * the slot has one attribute per aggregate. For grouped pushdown, it has the
 * columns that the scan reads, so each group key keeps its attno, followed by
 * one attribute per aggregate. rel_desc describes the scanned table.
 */
TupleDesc
YbBuildAggScanSlotDesc(Scan *plan, TupleDesc rel_desc, List *aggrefs,
					   List *groupby_cols)
{
	int			naggs = list_length(aggrefs);
	TupleDesc	base_desc;
	TupleDesc	tupdesc;
	int			attno;
	ListCell   *lc;

	/*
	 * The executor reads the plain slot's values directly and never deforms
	 * it, so its attributes are left uninitialized.
	 */
	if (groupby_cols == NIL)
		return CreateTemplateTupleDesc(naggs);

	/*
	 * An Index Only Scan reads the index, and its group keys are indextlist
	 * positions. So its columns are those of indextlist, as
	 * ExecInitIndexOnlyScan builds them.
	 */
	base_desc = IsA(plan, IndexOnlyScan) ?
		ExecTypeFromTL(((IndexOnlyScan *) plan)->indextlist) : rel_desc;
	Assert(base_desc->natts == YbAggScanSlotBase(plan, rel_desc));

	tupdesc = CreateTemplateTupleDesc(base_desc->natts + naggs);
	for (attno = 1; attno <= base_desc->natts; attno++)
		TupleDescCopyEntry(tupdesc, attno, base_desc, attno);

	attno = base_desc->natts + 1;
	foreach(lc, aggrefs)
	{
		Aggref	   *aggref = lfirst_node(Aggref, lc);

		/*
		 * DocDB returns values typed as the aggregate transition type, see
		 * YbDmlAppendTargetsAggregate.
		 */
		TupleDescInitEntry(tupdesc, attno, NULL, aggref->aggtranstype, -1, 0);
		TupleDescInitEntryCollation(tupdesc, attno, aggref->aggcollid);
		attno++;
	}

	TupleDescFinalize(tupdesc);
	return tupdesc;
}
