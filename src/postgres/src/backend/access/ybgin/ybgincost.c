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
#include "catalog/pg_statistic.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "pg_yb_utils.h"
#include "utils/index_selfuncs.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/selfuncs.h"

/*
 * The entry that a scan looks up, as the opclass's extractQuery describes it.
 */
typedef struct YbginRequiredEntry
{
	Datum		key;
	bool		partial_match;	/* look up every entry that 'key' matches */
	StrategyNumber strategy;	/* arguments of comparePartial */
	Pointer		extra_data;
} YbginRequiredEntry;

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
	bool		sorted;			/* in the order of ginCompareEntries() */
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
 * Whether a scan that looks up 'required' reads the index rows of 'entry'.
 * For a partial match the opclass decides, as in collectMatchBitmap().  The
 * opclass's answer agrees with the scan as long as the range of entries that
 * the scan reads for a partial match (ybginSetupBindsForPartialMatch()) holds
 * the entries that the opclass accepts.
 */
static bool
ybgin_scan_reads_entry(GinState *ginstate, YbginRequiredEntry *required,
					   Datum entry)
{
	if (required->partial_match)
	{
		Datum		cmp;

		cmp = FunctionCall4Coll(&ginstate->comparePartialFn[0],
								ginstate->supportCollation[0],
								required->key, entry,
								UInt16GetDatum(required->strategy),
								PointerGetDatum(required->extra_data));
		return DatumGetInt32(cmp) == 0;
	}

	return ginCompareEntries(ginstate, 1, entry, GIN_CAT_NORM_KEY,
							 required->key, GIN_CAT_NORM_KEY) == 0;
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

	/* The numbers end with the minimum and the maximum frequency. */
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
		 * an element that is not listed is at most that frequent.  Take half
		 * of the minimum for it, as arraycontsel() and tsmatchsel() do.
		 */
		col->unlisted_frequency = sslot.numbers[sslot.nvalues] / 2 * nonnull;
		return;
	}

	nvalues = ybgin_sample_values(vardata, &values);
	for (int i = 0; i < nvalues; i++)
		ybgin_add_value_entries(ginstate, col, values[i].value,
								values[i].frequency);
}

/* qsort_arg comparator of the entries of a YbginColumnEntries */
static int
ybgin_compare_column_entries(const void *a, const void *b, void *arg)
{
	return ginCompareEntries((GinState *) arg, 1,
							 ((const YbginEntryFrequency *) a)->entry,
							 GIN_CAT_NORM_KEY,
							 ((const YbginEntryFrequency *) b)->entry,
							 GIN_CAT_NORM_KEY);
}

/*
 * ybgin_entry_frequency
 *	  Number of index rows that a scan that looks up 'required' reads, as a
 *	  fraction of the table's rows and as far as 'col' tells.
 *
 * The scan reads one index row for each base row that has the entry.  For a
 * partial match the scan reads the index rows of every entry that the opclass
 * accepts, so a base row counts once for each of its accepted entries.  A
 * partial match can accept entries that 'col' does not hold besides ones
 * that it holds; the rows of those are not counted.
 */
static Selectivity
ybgin_entry_frequency(GinState *ginstate, YbginColumnEntries *col,
					  YbginRequiredEntry *required)
{
	bool		in_order = col->sorted && !required->partial_match;
	Selectivity frequency = 0.0;
	int			first = 0;

	if (in_order)
	{
		int			end = col->nitems;

		/* Skip to the first entry that is not below the one looked up. */
		while (first < end)
		{
			int			mid = first + (end - first) / 2;

			if (ginCompareEntries(ginstate, 1, col->items[mid].entry,
								  GIN_CAT_NORM_KEY, required->key,
								  GIN_CAT_NORM_KEY) < 0)
				first = mid + 1;
			else
				end = mid;
		}
	}

	for (int i = first; i < col->nitems; i++)
	{
		if (ybgin_scan_reads_entry(ginstate, required, col->items[i].entry))
			frequency += col->items[i].frequency;
		else if (in_order)
			break;
	}

	return Max(frequency, col->unlisted_frequency);
}

/*
 * Sets 'required' to the entry that a scan with 'query' looks up, and returns
 * false where the query has none.
 *
 * A scan binds one entry of the query, its required entry.  startScanEntry()
 * estimates no frequency for an entry, so startScanKey() leaves the entries
 * in the order in which the opclass extracts them from the query, and the
 * required entry of a scan that ybgin can run is the first.
 */
static bool
ybgin_required_entry(GinState *ginstate, Datum query, StrategyNumber strategy,
					 YbginRequiredEntry *required)
{
	Datum	   *entries;
	int32		nentries = 0;
	bool	   *partial_matches = NULL;
	Pointer    *extra_data = NULL;
	bool	   *nullFlags = NULL;
	int32		searchMode = GIN_SEARCH_MODE_DEFAULT;

	/* As in ginNewScanKey() */
	entries = (Datum *)
		DatumGetPointer(FunctionCall7Coll(&ginstate->extractQueryFn[0],
										  ginstate->supportCollation[0],
										  query,
										  PointerGetDatum(&nentries),
										  UInt16GetDatum(strategy),
										  PointerGetDatum(&partial_matches),
										  PointerGetDatum(&extra_data),
										  PointerGetDatum(&nullFlags),
										  PointerGetDatum(&searchMode)));

	if (nentries < 1 || (nullFlags && nullFlags[0]))
		return false;

	required->key = entries[0];
	required->partial_match = ginstate->canPartialMatch[0] &&
		partial_matches && partial_matches[0];
	required->strategy = strategy;
	required->extra_data = extra_data ? extra_data[0] : NULL;
	return true;
}

/*
 * ybgin_entry_frequency_over_queries
 *	  ybgin_entry_frequency() of a scan whose query is a value of another
 *	  relation, as in the inner scan of a nested loop join, averaged over the
 *	  rows of that relation.
 *
 * 'queries' has the statistics of the query, and its sample values
 * (ybgin_sample_values()) stand for its values.  A null has no index rows to
 * read.  The result is zero, for no estimate, where the statistics hold no
 * value, where a value has no entry to look up, and where a value has a
 * partial match, which would take a pass over 'col' for each value.
 */
static Selectivity
ybgin_entry_frequency_over_queries(GinState *ginstate, YbginColumnEntries *col,
								   VariableStatData *queries,
								   StrategyNumber strategy)
{
	YbginSampleValue *values;
	int			nvalues = ybgin_sample_values(queries, &values);
	Selectivity frequency = 0.0;

	qsort_arg(col->items, col->nitems, sizeof(YbginEntryFrequency),
			  ybgin_compare_column_entries, ginstate);
	col->sorted = true;

	for (int i = 0; i < nvalues; i++)
	{
		YbginRequiredEntry required;

		if (!ybgin_required_entry(ginstate, values[i].value, strategy,
								  &required) ||
			required.partial_match)
			return 0.0;
		frequency += values[i].frequency *
			ybgin_entry_frequency(ginstate, col, &required);
	}

	return frequency;
}

/*
 * ybgin_required_entry_selectivity
 *	  Fraction of the table's rows that a scan with 'indexquals' fetches,
 *	  where 'qual_selec' is the fraction that satisfy them.
 *
 * The scan reads the index rows of its required entry or, for a partial
 * match, of every entry that the opclass accepts, and fetches the base row
 * of each index row.  The other entries of the query take part only in the
 * recheck of the fetched rows.
 *
 * The fetched fraction is ybgin_entry_frequency() of the required entry, no
 * less than 'qual_selec' and no more than one.  The query is a constant, or
 * it is a value of another relation that has statistics, and then the
 * fraction is the average for a row of that relation.  Where the query is
 * neither or the indexed column has no statistics, the fraction is
 * 'qual_selec'.
 */
static Selectivity
ybgin_required_entry_selectivity(PlannerInfo *root, IndexOptInfo *index,
								 GinState *ginstate, List *indexquals,
								 Selectivity qual_selec)
{
	OpExpr	   *clause;
	Node	   *query;
	bool		query_is_const;
	int			strategy;
	Oid			lefttype;
	Oid			righttype;
	VariableStatData vardata;
	VariableStatData queries;
	Selectivity frequency = 0.0;

	if (list_length(indexquals) != 1)
		return qual_selec;
	clause = castNode(OpExpr, linitial_node(RestrictInfo, indexquals)->clause);

	/* As in gincost_opexpr() */
	query = estimate_expression_value(root, (Node *) lsecond(clause->args));
	if (IsA(query, RelabelType))
		query = (Node *) ((RelabelType *) query)->arg;
	query_is_const = IsA(query, Const);
	if (query_is_const && ((Const *) query)->constisnull)
		return qual_selec;

	get_op_opfamily_properties(clause->opno, index->opfamily[0], false,
							   &strategy, &lefttype, &righttype);

	examine_variable(root, (Node *) linitial(clause->args),
					 index->rel->relid, &vardata);
	if (!query_is_const)
		examine_variable(root, query, 0, &queries);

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
		YbginRequiredEntry required;

		if (query_is_const)
		{
			if (ybgin_required_entry(ginstate, ((Const *) query)->constvalue,
									 strategy, &required) &&
				(!required.partial_match ||
				 statistic_proc_security_check(&vardata,
											   ginstate->comparePartialFn[0].fn_oid)))
			{
				ybgin_collect_column_entries(ginstate, &vardata, &col);
				frequency = ybgin_entry_frequency(ginstate, &col, &required);
			}
		}
		else if (HeapTupleIsValid(queries.statsTuple) &&
				 statistic_proc_security_check(&queries,
											   ginstate->extractQueryFn[0].fn_oid) &&
				 statistic_proc_security_check(&queries,
											   ginstate->compareFn[0].fn_oid))
		{
			ybgin_collect_column_entries(ginstate, &vardata, &col);
			frequency = ybgin_entry_frequency_over_queries(ginstate, &col,
														   &queries, strategy);
		}

		MemoryContextSwitchTo(oldcxt);
		MemoryContextDelete(tmpcxt);
	}

	if (!query_is_const)
		ReleaseVariableStats(queries);
	ReleaseVariableStats(vardata);

	return Min(Max(qual_selec, frequency), 1.0);
}

/*
 * ybgincostestimate
 *	  Estimate the cost of a ybgin index scan.
 *
 * gincostestimate() gives the selectivity of the index clauses and marks a
 * scan that ybgin cannot run.  Its costs count the pages of an upstream GIN
 * index.  A ybgin index has none: it is a DocDB table with one row for each
 * entry of each base row, and a scan reads the rows of its required entry
 * and fetches their base rows.  So the costs are replaced by the cost of
 * that work (yb_cost_index_range_fetch()), base table fetch included,
 * because the caller charges the fetch by heap pages and a YB relation has
 * none.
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

	/* The executor rechecks the index clauses on every row that DocDB returns. */
	cost_qual_eval(&recheck_cost, indexquals, root);
	startup_cost += recheck_cost.startup;
	run_cost += recheck_cost.per_tuple * result_rows;

	*indexStartupCost = startup_cost;
	*indexTotalCost = startup_cost + run_cost;
	*indexSelectivity = fetch_selec * result_rows / fetched_rows;
}
