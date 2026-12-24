/*--------------------------------------------------------------------------------------------------
 *
 * ybAgg.c
 *        YB routines that check whether an Agg node can push its aggregates
 *        down to DocDB.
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
#include "executor/ybAgg.h"
#include "nodes/pathnodes.h"
#include "parser/parsetree.h"
#include "utils/rel.h"

static AttrNumber *yb_grouped_get_scan_col_idx(AggState *aggstate);
static bool yb_grouped_index_scan_supported(ScanState *ss,
											const AttrNumber *group_key_attnos,
											int num_group_keys);
static bool yb_grouped_keys_match_index_prefix(Relation index_rel,
											   const AttrNumber *group_key_attnos,
											   int num_group_keys,
											   bool index_positions);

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
 * a table attno. yb_grouped_keys_match_index_prefix then checks the position
 * directly, so the i-th key must be at position i + 1.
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

	attnos = palloc(sizeof(AttrNumber) * aggnode->numCols);
	for (int i = 0; i < aggnode->numCols; ++i)
	{
		int			group_col_idx = aggnode->grpColIdx[i];
		TargetEntry *group_tle;
		Var		   *group_var;

		/*
		 * grpColIdx is a resno in the scan's target list. Only a plain column
		 * maps to a slot attno that DocDB can group by. An expression key,
		 * such as GROUP BY a + 1, is not pushed down.
		 */
		group_tle = get_tle_by_resno(outer_tlist, group_col_idx);
		if (group_tle == NULL || !IsA(group_tle->expr, Var))
			return NULL;

		group_var = castNode(Var, group_tle->expr);
		if (group_var->varattno <= 0)
			return NULL;

		if (IsA(outer_ps->plan, IndexOnlyScan) &&
			group_var->varno != INDEX_VAR)
			return NULL;

		attnos[i] = group_var->varattno;
	}
	return attnos;
}

/*
 * Checks that are specific to the scan type. ss is an Index Scan or an Index
 * Only Scan.
 *
 * First, the scan must not be a merge scan. A merge scan reads one stream per
 * IN value and merges the streams on its sort columns. A grouped request does
 * not return those columns (TODO #38305). The key-prefix check already
 * rejects every merge scan that the planner builds today. This check makes
 * the rejection explicit.
 *
 * Second, the scan must read the right kind of index. An Index Scan
 * aggregates on the table tablets, which are ordered by primary key, so the
 * scanned index must be the primary key. A secondary Index Scan fetches rows
 * by ybctid, so its rows are not in group-key order. An Index Only Scan
 * aggregates on the index tablets, so the scanned index must be a secondary
 * index.
 *
 * Third, the group keys must be an ordered prefix of the scanned index. Then
 * the partials for one group arrive consecutively and GroupAggregate can
 * merge them. A match on another index does not order this scan.
 */
static bool
yb_grouped_index_scan_supported(ScanState *ss,
								const AttrNumber *group_key_attnos,
								int num_group_keys)
{
	Assert(num_group_keys >= 1);

	if (IsA(ss, IndexScanState))
	{
		IndexScan  *plan = (IndexScan *) ss->ps.plan;
		Relation	index = castNode(IndexScanState, ss)->iss_RelationDesc;

		Assert(index != NULL);

		if (plan->yb_merge_scan_info != NULL)
			return false;

		if (!index->rd_index->indisprimary)
			return false;

		return yb_grouped_keys_match_index_prefix(index, group_key_attnos,
												  num_group_keys,
												  false /* index_positions */ );
	}
	else if (IsA(ss, IndexOnlyScanState))
	{
		IndexOnlyScan *plan = (IndexOnlyScan *) ss->ps.plan;
		Relation	index = castNode(IndexOnlyScanState, ss)->ioss_RelationDesc;

		Assert(index != NULL);

		if (plan->yb_merge_scan_info != NULL)
			return false;

		/*
		 * ybcincanreturn is false for a primary key, so the planner builds a
		 * primary Index Only Scan only when the query reads no columns, as
		 * for count(*). Grouped pushdown reads its group keys, and the scan
		 * slot setup assumes a secondary index, so reject a primary index
		 * rather than read keys at the wrong positions.
		 */
		if (index->rd_index->indisprimary)
			return false;

		return yb_grouped_keys_match_index_prefix(index, group_key_attnos,
												  num_group_keys,
												  true /* index_positions */ );
	}

	return false;
}

/*
 * True when the keys are the leading columns of index_rel, in order.
 * group_key_attnos are table attnos. When index_positions is set, as for an
 * IndexOnlyScan, they are index column positions instead.
 */
static bool
yb_grouped_keys_match_index_prefix(Relation index_rel,
								   const AttrNumber *group_key_attnos,
								   int num_group_keys, bool index_positions)
{
	Form_pg_index index_form = index_rel->rd_index;

	if (index_form->indnkeyatts < num_group_keys)
		return false;

	for (int i = 0; i < num_group_keys; ++i)
	{
		AttrNumber	key_attno = group_key_attnos[i];

		/*
		 * A hash column is not ordered across tablets. This check is
		 * defensive. The planner puts a sorted Agg directly on a hash scan
		 * only when an equality binds every hash column, and then it drops
		 * those columns from the group keys.
		 */
		if (index_rel->rd_indoption[i] & INDOPTION_HASH)
			return false;

		/* An expression key has indkey 0 and never matches. */
		if (index_form->indkey.values[i] <= 0)
			return false;

		if (index_positions ? key_attno != i + 1 :
			index_form->indkey.values[i] != key_attno)
			return false;
	}
	return true;
}
