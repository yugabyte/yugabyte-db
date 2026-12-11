/*--------------------------------------------------------------------------
 *
 * ybginutil.c
 *	  Utility routines for the Yugabyte inverted index access method.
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
 *			src/backend/access/ybgin/ybginutil.c
 *--------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/genam.h"
#include "access/gin_private.h"
#include "access/htup_details.h"
#include "access/relation.h"
#include "access/reloptions.h"
#include "catalog/pg_statistic.h"
#include "commands/yb_cmds.h"
#include "nodes/execnodes.h"
#include "nodes/nodes.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "pg_yb_utils.h"
#include "utils/index_selfuncs.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/selfuncs.h"

/*
 * Whether the index has a row with 'entry' for a base row whose indexed
 * column is 'value'.  The entries of 'value' are extracted in 'tmpcxt',
 * which is reset before returning.
 */
static bool
ybgin_value_has_entry(GinState *ginstate, Datum value, Datum entry,
					  MemoryContext tmpcxt)
{
	MemoryContext oldcxt = MemoryContextSwitchTo(tmpcxt);
	Datum	   *entries;
	GinNullCategory *categories;
	int32		nentries;
	bool		found = false;

	entries = ginExtractEntries(ginstate, 1, value, false, &nentries,
								&categories);
	for (int32 i = 0; i < nentries && !found; i++)
		found = ginCompareEntries(ginstate, 1, entries[i], categories[i],
								  entry, GIN_CAT_NORM_KEY) == 0;

	MemoryContextSwitchTo(oldcxt);
	MemoryContextReset(tmpcxt);

	return found;
}

/*
 * Fraction of the table's rows whose indexed column has 'entry', as far as
 * the column's statistics tell.
 *
 * Where ANALYZE collects the frequencies of the column's elements and the
 * elements are the index's entries, as for a tsvector or an array column,
 * the entry's frequency is read from them.  Otherwise the column's most
 * common values and its histogram stand for the column: the entries of each
 * such value are extracted as the index build extracts them, the way
 * generic_restriction_selectivity() applies an operator to those values.
 */
static Selectivity
ybgin_entry_frequency(GinState *ginstate, VariableStatData *vardata,
					  Datum entry)
{
	Form_pg_statistic stats =
		(Form_pg_statistic) GETSTRUCT(vardata->statsTuple);
	Selectivity frequency = 0.0;
	double		sumcommon = 0.0;
	double		histogram_with_entry = 0.0;
	AttStatsSlot sslot;
	MemoryContext tmpcxt;

	if (get_attstatsslot(&sslot, vardata->statsTuple,
						 STATISTIC_KIND_MCELEM, InvalidOid,
						 ATTSTATSSLOT_VALUES | ATTSTATSSLOT_NUMBERS))
	{
		/* The numbers end with the lowest and the highest frequency. */
		if (sslot.valuetype ==
			TupleDescAttr(ginstate->origTupdesc, 0)->atttypid &&
			sslot.nnumbers >= sslot.nvalues + 2)
		{
			/*
			 * An element that is not listed is at most as frequent as the
			 * least frequent listed one.  Take half of that, as
			 * arraycontsel() and tsmatchsel() do.
			 */
			frequency = sslot.numbers[sslot.nvalues] / 2;
			for (int i = 0; i < sslot.nvalues; i++)
			{
				if (ginCompareEntries(ginstate, 1,
									  sslot.values[i], GIN_CAT_NORM_KEY,
									  entry, GIN_CAT_NORM_KEY) == 0)
				{
					frequency = sslot.numbers[i];
					break;
				}
			}
			/* Element frequencies are fractions of the non-null rows. */
			frequency *= 1.0 - stats->stanullfrac;
			free_attstatsslot(&sslot);
			return frequency;
		}
		free_attstatsslot(&sslot);
	}

	tmpcxt = AllocSetContextCreate(CurrentMemoryContext,
								   "ybgin entry frequency",
								   ALLOCSET_DEFAULT_SIZES);

	if (get_attstatsslot(&sslot, vardata->statsTuple,
						 STATISTIC_KIND_MCV, InvalidOid,
						 ATTSTATSSLOT_VALUES | ATTSTATSSLOT_NUMBERS))
	{
		for (int i = 0; i < sslot.nvalues; i++)
		{
			sumcommon += sslot.numbers[i];
			if (ybgin_value_has_entry(ginstate, sslot.values[i], entry,
									  tmpcxt))
				frequency += sslot.numbers[i];
		}
		free_attstatsslot(&sslot);
	}

	if (get_attstatsslot(&sslot, vardata->statsTuple,
						 STATISTIC_KIND_HISTOGRAM, InvalidOid,
						 ATTSTATSSLOT_VALUES))
	{
		for (int i = 0; i < sslot.nvalues; i++)
		{
			if (ybgin_value_has_entry(ginstate, sslot.values[i], entry,
									  tmpcxt))
				histogram_with_entry += 1.0 / sslot.nvalues;
		}
		free_attstatsslot(&sslot);
	}

	MemoryContextDelete(tmpcxt);

	/*
	 * The histogram stands for the rows whose value is neither null nor a
	 * most common value.
	 */
	frequency += Max(1.0 - stats->stanullfrac - sumcommon, 0.0) *
		histogram_with_entry;

	return frequency;
}

/*
 * ybgin_required_entry_selectivity
 *	  Fraction of the table's rows that a scan with 'indexquals' fetches,
 *	  where 'qual_selec' is the fraction that satisfy them.
 *
 * A scan binds one entry of the query, its required entry, reads the index
 * rows of that entry and fetches the base row of each.  The other entries
 * of the query take part only in the recheck of the fetched rows.
 * startScanEntry() estimates no frequency for an entry, so startScanKey()
 * leaves the entries in the order in which the opclass extracts them from
 * the query, and the required entry of a scan that ybgin can run is the
 * first.
 *
 * The fetched fraction is the frequency of the required entry
 * (ybgin_entry_frequency()), and no less than 'qual_selec'.  A prefix is
 * looked up as the entry it spells, which is at most as frequent as the
 * entries that begin with it.  Where the query is not a constant or the
 * column has no statistics, the fraction is 'qual_selec'.
 */
static Selectivity
ybgin_required_entry_selectivity(PlannerInfo *root, IndexOptInfo *index,
								 GinState *ginstate, List *indexquals,
								 Selectivity qual_selec)
{
	OpExpr	   *clause;
	Node	   *operand;
	int			strategy;
	Oid			lefttype;
	Oid			righttype;
	Datum	   *entries;
	int32		nentries = 0;
	bool	   *partial_matches = NULL;
	Pointer    *extra_data = NULL;
	bool	   *nullFlags = NULL;
	int32		searchMode = GIN_SEARCH_MODE_DEFAULT;
	VariableStatData vardata;
	Selectivity frequency = 0.0;

	if (list_length(indexquals) != 1)
		return qual_selec;
	clause = castNode(OpExpr, linitial_node(RestrictInfo, indexquals)->clause);

	/* As in gincost_opexpr(), the query must reduce to a constant. */
	operand = estimate_expression_value(root, (Node *) lsecond(clause->args));
	if (IsA(operand, RelabelType))
		operand = (Node *) ((RelabelType *) operand)->arg;
	if (!IsA(operand, Const) || ((Const *) operand)->constisnull)
		return qual_selec;

	get_op_opfamily_properties(clause->opno, index->opfamily[0], false,
							   &strategy, &lefttype, &righttype);

	/* As in ginNewScanKey() */
	entries = (Datum *)
		DatumGetPointer(FunctionCall7Coll(&ginstate->extractQueryFn[0],
										  ginstate->supportCollation[0],
										  ((Const *) operand)->constvalue,
										  PointerGetDatum(&nentries),
										  UInt16GetDatum(strategy),
										  PointerGetDatum(&partial_matches),
										  PointerGetDatum(&extra_data),
										  PointerGetDatum(&nullFlags),
										  PointerGetDatum(&searchMode)));

	if (nentries < 1 || (nullFlags && nullFlags[0]))
		return qual_selec;

	examine_variable(root, (Node *) linitial(clause->args),
					 index->rel->relid, &vardata);
	if (HeapTupleIsValid(vardata.statsTuple) &&
		statistic_proc_security_check(&vardata,
									  ginstate->extractValueFn[0].fn_oid) &&
		statistic_proc_security_check(&vardata,
									  ginstate->compareFn[0].fn_oid))
		frequency = ybgin_entry_frequency(ginstate, &vardata, entries[0]);
	ReleaseVariableStats(vardata);

	return Max(qual_selec, frequency);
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
 * fetches, which can be far above the fraction that satisfy the clauses.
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
							  &startup_cost, &run_cost);
	index_close(indexRel, NoLock);

	/* The executor rechecks the index clauses on every fetched row. */
	cost_qual_eval(&recheck_cost, indexquals, root);
	startup_cost += recheck_cost.startup;
	run_cost += recheck_cost.per_tuple * fetched_rows;

	*indexStartupCost = startup_cost;
	*indexTotalCost = startup_cost + run_cost;
	*indexSelectivity = fetch_selec;
}

bytea *
ybginoptions(Datum reloptions, bool validate)
{
	relopt_value *options;
	int			numoptions;
	int			i;

	/*
	 * Rather than creating a new RELOPT_KIND_YBGIN, reuse RELOPT_KIND_GIN and
	 * disallow the options that aren't supported.  The downside is that most
	 * gin options will probably apply to only one of (pg)gin or ybgin.  The
	 * upside is that the unsupported options can be ignored to be compatible
	 * with existing scripts without needing modification.
	 *
	 * Since, currently, we disallow any gin reloptions being set, we should be
	 * able to change our mind later and introduce a RELOPT_KIND_YBGIN if
	 * desired.
	 *
	 * TODO(jason): ignore and clear, rather than error, on unsupported options
	 *
	 * To automatically disallow new options in case upstream postgres creates
	 * them and we import them,
	 * 1. if the relopt kind is not gin, allow
	 * 2. allow specific gin relopts (currently none)
	 * 3. disallow the rest
	 */
	options = parseRelOptions(reloptions, validate, RELOPT_KIND_GIN,
							  &numoptions);
	for (i = 0; i < numoptions; i++)
	{
		if (!options[i].isset)
			continue;
		if (options[i].gen->kinds != RELOPT_KIND_GIN)
			continue;
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("ybgin indexes do not support reloption %s",
						options[i].gen->name)));
	}

	return NULL;
}

bool
ybginvalidate(Oid opclassoid)
{
	/*
	 * Calling ginvalidate is probably right.  It's hard to tell since it
	 * doesn't work in the first place (issue #8949).
	 *
	 * TODO(jason): when it starts working, refactor to use "ybgin" instead of
	 * "gin" for error messages (probably should create a layer to accept this
	 * string and pass it down).
	 */
	return ginvalidate(opclassoid);
}

void
ybginbindschema(YbcPgStatement handle,
				struct IndexInfo *indexInfo,
				TupleDesc indexTupleDesc,
				const int16 *coloptions,
				const Oid *opclassOids,
				Datum reloptions)
{
	YBCBindCreateIndexColumns(handle,
							  indexInfo,
							  indexTupleDesc,
							  coloptions,
							  indexInfo->ii_NumIndexKeyAttrs);
}

/*
 * Given gin null category, return human-readable string.
 */
const char *
ybginNullCategoryToString(GinNullCategory category)
{
	switch (category)
	{
		case GIN_CAT_NORM_KEY:
			return "normal";
		case GIN_CAT_NULL_KEY:
			return "null-key";
		case GIN_CAT_EMPTY_ITEM:
			return "empty-item";
		case GIN_CAT_NULL_ITEM:
			return "null-item";
		case GIN_CAT_EMPTY_QUERY:
			return "empty-query";
		default:
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("unrecognized null category: %d",
							category)));
	}
}

/*
 * Given gin search mode, return human-readable string.
 */
const char *
ybginSearchModeToString(int32 searchMode)
{
	switch (searchMode)
	{
		case GIN_SEARCH_MODE_DEFAULT:
			return "default";
		case GIN_SEARCH_MODE_INCLUDE_EMPTY:
			return "include-empty";
		case GIN_SEARCH_MODE_ALL:
			return "all";
		case GIN_SEARCH_MODE_EVERYTHING:
			return "everything";
		default:
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("unrecognized search mode: %d",
							searchMode)));
	}
}
