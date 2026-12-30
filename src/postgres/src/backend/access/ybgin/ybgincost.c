/*--------------------------------------------------------------------------
 *
 * ybgincost.c
 *	  Cost estimate routines for the Yugabyte inverted index access method.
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
 *			src/backend/access/ybgin/ybgincost.c
 *--------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/genam.h"
#include "access/gin_private.h"
#include "access/htup_details.h"
#include "access/ybgin.h"
#include "access/ybgin_private.h"
#include "catalog/pg_statistic.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "pg_yb_utils.h"
#include "utils/index_selfuncs.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/selfuncs.h"

/*
 * The most that arraycontsel() and tsmatchsel() estimate for an element that
 * ANALYZE did not list: DEFAULT_CONTAIN_SEL of array_selfuncs.c and
 * DEFAULT_TS_MATCH_SEL of ts_selfuncs.c, which are equal and local to those
 * files.
 */
#define YBGIN_UNLISTED_ELEMENT_MAX_FREQUENCY 0.005

/*
 * An entry that the statistics of an indexed column hold, with the index rows
 * of that entry as a fraction of the table's rows.
 */
typedef struct YbginEntryFrequency
{
	Datum		entry;
	Selectivity frequency;
} YbginEntryFrequency;

/*
 * The entries that the statistics of an indexed column hold.
 */
typedef struct YbginColumnEntries
{
	YbginEntryFrequency *items;
	int			nitems;
	int			maxitems;
	Selectivity unlisted_frequency; /* assumed for an entry not among them */
} YbginColumnEntries;

/*
 * A value of a column, with the fraction of the rows of its relation that
 * the value stands for.
 */
typedef struct YbginSampleValue
{
	Datum		value;
	Selectivity frequency;
} YbginSampleValue;

/*
 * Whether 'range' holds 'entry'.
 *
 * A scan reads the range of a partial match in the order of the index's key.
 * This relies on ginCompareEntries() giving that order for the entries of a
 * partial match that ybgin can run (ybginGetEntryRange()): text in the C
 * collation, which the index stores and the opclass compares byte by byte.
 */
static bool
ybgin_range_has_entry(GinState *ginstate, YbginEntryRange *range, Datum entry)
{
	int			cmp = ginCompareEntries(ginstate, 1, entry, GIN_CAT_NORM_KEY,
										range->key, GIN_CAT_NORM_KEY);

	if (!range->is_partial_match)
		return cmp == 0;

	return cmp >= 0 &&
		(!range->has_upper_bound ||
		 ginCompareEntries(ginstate, 1, entry, GIN_CAT_NORM_KEY,
						   range->upper_bound, GIN_CAT_NORM_KEY) < 0);
}

/*
 * Adds 'entry' to 'col', with the index rows that have it as a fraction of
 * the table's rows.
 */
static void
ybgin_add_column_entry(YbginColumnEntries *col, Datum entry,
					   Selectivity frequency)
{
	if (col->nitems >= col->maxitems)
	{
		col->maxitems = Max(col->maxitems * 2, 256);
		col->items = col->items ?
			repalloc(col->items, col->maxitems * sizeof(YbginEntryFrequency)) :
			palloc(col->maxitems * sizeof(YbginEntryFrequency));
	}

	col->items[col->nitems].entry = entry;
	col->items[col->nitems].frequency = frequency;
	col->nitems++;
}

/*
 * Adds the entries of 'value' to 'col', extracted as the index build
 * extracts them.  'value' is a value of the indexed column that stands for
 * 'frequency' of the table's rows.
 */
static void
ybgin_add_value_entries(GinState *ginstate, YbginColumnEntries *col,
						Datum value, Selectivity frequency)
{
	Datum	   *entries;
	GinNullCategory *categories;
	int32		nentries;

	entries = ginExtractEntries(ginstate, 1, value, false, &nentries,
								&categories);
	for (int32 i = 0; i < nentries; i++)
	{
		if (categories[i] == GIN_CAT_NORM_KEY)
			ybgin_add_column_entry(col, entries[i], frequency);
	}
}

/*
 * ybgin_sample_values
 *	  Sets *values to the values that the statistics of a column hold, each
 *	  with the fraction of the relation's rows that it stands for, and
 *	  returns their number.
 *
 * The values are the column's most common values and its histogram, the
 * values that generic_restriction_selectivity() applies an operator to.  A
 * most common value stands for the rows that have it.  The values of the
 * histogram stand in equal parts for the rows whose value is neither null
 * nor a most common value.
 *
 * The values stay in the current memory context, with the statistics that
 * they point into.
 */
static int
ybgin_sample_values(VariableStatData *vardata, YbginSampleValue **values)
{
	Form_pg_statistic stats =
		(Form_pg_statistic) GETSTRUCT(vardata->statsTuple);
	double		sumcommon = 0.0;
	AttStatsSlot mcv;
	AttStatsSlot histogram;
	int			nvalues = 0;

	/* A slot that the statistics do not have comes back with no value. */
	(void) get_attstatsslot(&mcv, vardata->statsTuple,
							STATISTIC_KIND_MCV, InvalidOid,
							ATTSTATSSLOT_VALUES | ATTSTATSSLOT_NUMBERS);
	(void) get_attstatsslot(&histogram, vardata->statsTuple,
							STATISTIC_KIND_HISTOGRAM, InvalidOid,
							ATTSTATSSLOT_VALUES);

	*values = palloc((mcv.nvalues + histogram.nvalues) *
					 sizeof(YbginSampleValue));

	for (int i = 0; i < mcv.nvalues; i++)
	{
		sumcommon += mcv.numbers[i];
		(*values)[nvalues].value = mcv.values[i];
		(*values)[nvalues].frequency = mcv.numbers[i];
		nvalues++;
	}

	for (int i = 0; i < histogram.nvalues; i++)
	{
		(*values)[nvalues].value = histogram.values[i];
		(*values)[nvalues].frequency =
			Max(1.0 - stats->stanullfrac - sumcommon, 0.0) /
			histogram.nvalues;
		nvalues++;
	}

	return nvalues;
}

/*
 * ybgin_collect_column_entries
 *	  The entries of the indexed column and the index rows of each, as far as
 *	  the column's statistics tell.
 *
 * Where ANALYZE collects the frequencies of the column's elements and the
 * elements are the index's entries, as for a tsvector or an array column,
 * the listed elements are the entries.  Otherwise the column's sample values
 * (ybgin_sample_values()) stand for the column, and the entries of each are
 * extracted.
 *
 * The entries stay in the current memory context, with the statistics that
 * they point into.
 */
static void
ybgin_collect_column_entries(GinState *ginstate, VariableStatData *vardata,
							 YbginColumnEntries *col)
{
	Form_pg_statistic stats =
		(Form_pg_statistic) GETSTRUCT(vardata->statsTuple);
	AttStatsSlot sslot;
	YbginSampleValue *values;
	int			nvalues;

	memset(col, 0, sizeof(YbginColumnEntries));

	/*
	 * After the frequency of each element, the numbers hold the minimum and
	 * the maximum frequency.  An array column has one more number after them.
	 */
	if (get_attstatsslot(&sslot, vardata->statsTuple,
						 STATISTIC_KIND_MCELEM, InvalidOid,
						 ATTSTATSSLOT_VALUES | ATTSTATSSLOT_NUMBERS) &&
		sslot.valuetype == TupleDescAttr(ginstate->origTupdesc, 0)->atttypid &&
		sslot.nnumbers >= sslot.nvalues + 2)
	{
		/* Element frequencies are fractions of the non-null rows. */
		double		nonnull = 1.0 - stats->stanullfrac;

		for (int i = 0; i < sslot.nvalues; i++)
			ybgin_add_column_entry(col, sslot.values[i],
								   sslot.numbers[i] * nonnull);

		/*
		 * ANALYZE stores a minimum frequency after the listed elements, and
		 * an element that is not listed is at most that frequent.  As
		 * arraycontsel() and tsmatchsel() do, take half of the minimum for
		 * it, and no more than their default selectivity.
		 */
		col->unlisted_frequency =
			Min(sslot.numbers[sslot.nvalues] / 2,
				YBGIN_UNLISTED_ELEMENT_MAX_FREQUENCY) * nonnull;
		return;
	}

	nvalues = ybgin_sample_values(vardata, &values);
	for (int i = 0; i < nvalues; i++)
		ybgin_add_value_entries(ginstate, col, values[i].value,
								values[i].frequency);
}

/*
 * ybgin_entry_frequency
 *	  Number of index rows that a scan reads when it reads the entries of
 *	  'range', as a fraction of the table's rows and as far as 'col' tells.
 *
 * The scan reads one index row for each entry of the range that a base row
 * has, so a base row counts once for each such entry.  The range of a
 * partial match can hold entries that 'col' does not hold besides ones that
 * it holds; the rows of those are not counted.
 */
static Selectivity
ybgin_entry_frequency(GinState *ginstate, YbginColumnEntries *col,
					  YbginEntryRange *range)
{
	Selectivity frequency = 0.0;

	for (int i = 0; i < col->nitems; i++)
	{
		if (ybgin_range_has_entry(ginstate, range, col->items[i].entry))
			frequency += col->items[i].frequency;
	}

	return Max(frequency, col->unlisted_frequency);
}

/*
 * ybgin_required_entry_selectivity
 *	  Fraction of the table's rows that a scan with 'indexquals' fetches,
 *	  where 'qual_selec' is the fraction that satisfy them.
 *
 * The scan reads the index rows of the entries that ybginSetupBinds() binds
 * (ybginGetQueryEntryRange()) and fetches the base row of each index row.
 * The other entries of the query take part only in the recheck of the
 * fetched rows.
 *
 * The fetched fraction is ybgin_entry_frequency() of the entries that the
 * scan reads, scaled by the selectivity of the predicate of a partial index,
 * no less than 'qual_selec' and no more than one.  Where the query is not a
 * constant, the scan has no entry to read or the indexed column has no
 * statistics, the fraction is 'qual_selec'.
 */
static Selectivity
ybgin_required_entry_selectivity(PlannerInfo *root, IndexOptInfo *index,
								 GinState *ginstate, List *indexquals,
								 Selectivity qual_selec)
{
	OpExpr	   *clause;
	Node	   *query;
	int			strategy;
	Oid			lefttype;
	Oid			righttype;
	VariableStatData vardata;
	Selectivity frequency = 0.0;

	if (list_length(indexquals) != 1)
		return qual_selec;
	clause = castNode(OpExpr, linitial_node(RestrictInfo, indexquals)->clause);

	/* As in gincost_opexpr(), the query must reduce to a constant. */
	query = estimate_expression_value(root, (Node *) lsecond(clause->args));
	if (IsA(query, RelabelType))
		query = (Node *) ((RelabelType *) query)->arg;
	if (!IsA(query, Const) || ((Const *) query)->constisnull)
		return qual_selec;

	get_op_opfamily_properties(clause->opno, index->opfamily[0], false,
							   &strategy, &lefttype, &righttype);

	examine_variable(root, (Node *) linitial(clause->args),
					 index->rel->relid, &vardata);
	if (HeapTupleIsValid(vardata.statsTuple) &&
		statistic_proc_security_check(&vardata,
									  ginstate->extractValueFn[0].fn_oid) &&
		statistic_proc_security_check(&vardata,
									  ginstate->compareFn[0].fn_oid))
	{
		MemoryContext tmpcxt = AllocSetContextCreate(CurrentMemoryContext,
													 "ybgin entry frequency",
													 ALLOCSET_DEFAULT_SIZES);
		MemoryContext oldcxt = MemoryContextSwitchTo(tmpcxt);
		YbginColumnEntries col;
		YbginEntryRange range;

		if (ybginGetQueryEntryRange(ginstate, strategy,
									((Const *) query)->constvalue, &range))
		{
			ybgin_collect_column_entries(ginstate, &vardata, &col);
			frequency = ybgin_entry_frequency(ginstate, &col, &range);
		}

		MemoryContextSwitchTo(oldcxt);
		MemoryContextDelete(tmpcxt);
	}
	ReleaseVariableStats(vardata);

	/*
	 * The frequency is a fraction of all the base rows, and a partial index
	 * has index rows only for the base rows that satisfy its predicate.  The
	 * entries are taken to be as frequent among those rows as among all.
	 */
	if (index->indpred != NIL)
		frequency *= clauselist_selectivity(root, index->indpred,
											index->rel->relid, JOIN_INNER,
											NULL);

	return Min(Max(qual_selec, frequency), 1.0);
}

/*
 * ybgincostestimate
 *	  Estimate the cost of a ybgin index scan.
 *
 * gincostestimate() gives the selectivity of the index clauses and marks a
 * scan that ybgin cannot run.  Its costs count the pages of an upstream GIN
 * index.  A ybgin index has none: it is a DocDB table with one row for each
 * entry of each base row, and a scan reads the rows of the entries that it
 * looks up and fetches their base rows.  So the costs are replaced by the
 * cost of that work (yb_cost_index_range_fetch()), base table fetch
 * included, because the caller charges the fetch by heap pages and a YB
 * relation has none.
 *
 * As the amcostestimate contract defines it for a lossy scan,
 * *indexSelectivity is the fraction of the table's rows that the scan
 * retrieves, which can be far above the fraction that satisfy the clauses.
 * The retrieved rows are the rows that DocDB returns: the fetched rows that
 * pass the scan's storage filters.
 */
void
ybgincostestimate(struct PlannerInfo *root, struct IndexPath *path,
				  double loop_count, Cost *indexStartupCost,
				  Cost *indexTotalCost, Selectivity *indexSelectivity,
				  double *indexCorrelation, double *indexPages)
{
	IndexOptInfo *index = path->indexinfo;
	RelOptInfo *baserel = index->rel;
	List	   *indexquals = get_quals_from_indexclauses(path->indexclauses);
	Relation	indexRel;
	GinState	ginstate;
	Form_pg_attribute key;
	Selectivity fetch_selec;
	Cardinality fetched_rows;
	Cardinality result_rows;
	QualCost	recheck_cost;
	Cost		startup_cost;
	Cost		run_cost;

	Assert(!path->yb_index_path_info.merge_scan_info);

	gincostestimate(root, path, loop_count, indexStartupCost, indexTotalCost,
					indexSelectivity, indexCorrelation, indexPages);

	if (!yb_enable_base_scans_cost_model)
		return;

	/* Lock should have already been obtained in plancat.c */
	indexRel = index_open(index->indexoid, NoLock);
	initGinState(&ginstate, indexRel);
	fetch_selec = ybgin_required_entry_selectivity(root, index, &ginstate,
												   indexquals,
												   *indexSelectivity);
	key = TupleDescAttr(ginstate.origTupdesc, 0);
	fetched_rows = clamp_row_est(fetch_selec * baserel->tuples);

	yb_cost_index_range_fetch(root, path, fetched_rows,
							  get_typavgwidth(key->atttypid, key->atttypmod),
							  &startup_cost, &run_cost, &result_rows);
	index_close(indexRel, NoLock);

	/*
	 * The executor rechecks the index clauses on every row that DocDB
	 * returns, so the cost of the recheck is spread evenly over the path's
	 * rows.  After this returns, cost_index() adds cpu_tuple_cost and the cost
	 * of every filter of the scan, storage filters included, for each of
	 * those rows, and the cost of the target list.  It does not record them
	 * as spread evenly.  A Limit therefore charges them only for the rows
	 * that follow the scan's first response, which is too little by at most
	 * their cost for the rows of one response.
	 */
	cost_qual_eval(&recheck_cost, indexquals, root);
	startup_cost += recheck_cost.startup;
	run_cost += recheck_cost.per_tuple * result_rows;
	path->path.yb_even_run_cost = recheck_cost.per_tuple * result_rows;

	*indexStartupCost = startup_cost;
	*indexTotalCost = startup_cost + run_cost;
	*indexSelectivity = fetch_selec * result_rows / fetched_rows;
}
