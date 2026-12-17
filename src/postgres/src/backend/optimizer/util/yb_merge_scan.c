/*-------------------------------------------------------------------------
 *
 * yb_merge_scan.c
 *	  Utilities for merge scan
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
 *	  src/backend/optimizer/util/yb_merge_scan.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/stratnum.h"
#include "access/table.h"
#include "access/transam.h"
#include "catalog/pg_operator_d.h"
#include "catalog/pg_type_d.h"
#include "commands/defrem.h"
#include "common/int.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/plannodes.h"
#include "optimizer/optimizer.h"
#include "optimizer/paths.h"
#include "optimizer/planner.h"
#include "optimizer/restrictinfo.h"
#include "optimizer/yb_merge_scan.h"
#include "parser/parsetree.h"
#include "pg_yb_utils.h"
#include "rewrite/rewriteHandler.h"
#include "utils/array.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/syscache.h"
/* GUC options */
bool		yb_enable_derived_saops;
int			yb_max_merge_scan_streams;

/*
 * Whether the given clause is an eligible SAOP.  Eligibility details are in
 * the code itself.  Return whether eligible, and if so, fill out param
 * num_elems.
 */
static bool
ybIsClauseEligibleSaop(Node *clause,
					   Expr *expr,
					   Oid opfamily,
					   Oid idxcollation,
					   int *num_elems)
{
	/*
	 * 1. Check structure is SAOP.
	 */
	if (!(clause && IsA(clause, ScalarArrayOpExpr)))
		return false;

	/*
	 * 2. Check operator (part 1).
	 */
	ScalarArrayOpExpr *opexpr = (ScalarArrayOpExpr *) clause;
	Oid			oprid = opexpr->opno;
	Expr	   *lhs = linitial(opexpr->args);
	Expr	   *rhs = lsecond(opexpr->args);

	/* Disallow NOT IN and op ALL. */
	if (!opexpr->useOr)
		return false;

	/*
	 * 3. Check LHS.
	 *
	 * We don't care about SAOPs bound to expressions besides the given expr.
	 * Strip any RelabelType node so that index columns whose type differs by
	 * only a no-op coercion (e.g. varchar to text) can still match.
	 */
	if (IsA(lhs, RelabelType))
		lhs = ((RelabelType *) lhs)->arg;
	if (!equal(lhs, expr))
		return false;

	/*
	 * 4. Check RHS.
	 *
	 * Only allow simple Const RHS:
	 * - IN (1, 2) --> Const
	 * - IN (1, random()::int) --> ArrayExpr[Const, FuncExpr]
	 * - IN (1, (5 + random()::int)) --> ArrayExpr[Const, OpExpr[Const,
	 *															 FuncExpr]]
	 * - IN (1, (SELECT count(*) FROM t)) --> ArrayExpr[Const, Param]
	 */
	if (!IsA(rhs, Const))
		return false;

	if (castNode(Const, rhs)->constisnull)
		return false;

	/*
	 * 5. Check collation.
	 *
	 * As in match_saopclause_to_indexcol (see IndexCollMatchesExprColl),
	 * reject the clause unless the index collation matches the clause's
	 * comparison collation.  A SAOP pinned here is expected to reach the
	 * executor among the index conditions, but match_saopclause_to_indexcol
	 * drops such a clause from them.
	 */
	if (OidIsValid(idxcollation) && idxcollation != opexpr->inputcollid)
		return false;

	/*
	 * 6. Check operator (part 2).
	 *
	 * This is last as it is more expensive than the other checks.
	 */
	if (get_op_opfamily_strategy(oprid, opfamily) != BTEqualStrategyNumber)
		return false;

	/*
	 * 7. Checks passed.  Collect data.
	 */
	ArrayType  *arrayval;
	int16		elmlen;
	bool		elmbyval;
	char		elmalign;
	Datum	   *elem_values;
	bool	   *elem_nulls;

	/*
	 * Fill out param num_elems.
	 *
	 * TODO(#29073): use YbCullArray to get a more accurate count and avoid the
	 * case of zero-length arrays (like arrays with only nulls as elements).
	 */
	arrayval = DatumGetArrayTypeP(castNode(Const, rhs)->constvalue);
	get_typlenbyvalalign(ARR_ELEMTYPE(arrayval),
						 &elmlen, &elmbyval, &elmalign);
	deconstruct_array(arrayval,
					  ARR_ELEMTYPE(arrayval),
					  elmlen, elmbyval, elmalign,
					  &elem_values, &elem_nulls, num_elems);

	return true;
}

/*
 * Try to derive a SAOP on the given opexpr.  Currently, this only looks for
 * operator=%(int4, int4), LHS=yb_hash_code(...), RHS=int4.
 */
static bool
ybDeriveSaopFromOpExpr(OpExpr *opexpr,
					   ScalarArrayOpExpr **best_saop,
					   int *best_num_elems)
{
	Oid			oprid = opexpr->opno;

	/* %(int4, int4) */
	if (oprid != 530)
		return false;

	Expr	   *lhs = linitial(opexpr->args);
	Expr	   *rhs = lsecond(opexpr->args);

	/* Check each operand of the modulo operator. */
	if (!(IsA(lhs, FuncExpr) && IsA(rhs, Const)))
		return false;

	FuncExpr   *funcexpr = castNode(FuncExpr, lhs);
	Const	   *const_node = castNode(Const, rhs);

	/*
	 * For now, only allow function yb_hash_code as it has the property of
	 * being immutable and always yields a non-null, non-negative number.
	 */
	if (funcexpr->funcid != F_YB_HASH_CODE)
		return false;

	/*
	 * Reject degenerate moduli.  A null modulus makes the whole expression
	 * yield null for every row, and modulo zero raises an error, so neither
	 * yields any stream.  A negative modulus buckets the same as its
	 * absolute value because yb_hash_code is non-negative, but such a schema
	 * is almost certainly a mistake, and normalizing it by negation would
	 * overflow for INT32_MIN, so do not derive from it either.
	 */
	if (const_node->constisnull)
		return false;

	int			modulus = DatumGetInt32(const_node->constvalue);

	if (modulus <= 0)
		return false;

	/*
	 * No point trying to derive a SAOP that has higher cardinality than an
	 * existing one.
	 */
	if (*best_num_elems >= 0 && modulus >= *best_num_elems)
		return false;

	/* Build the new SAOP */
	ScalarArrayOpExpr *saop = makeNode(ScalarArrayOpExpr);

	saop->opno = Int4EqualOperator;
	saop->opfuncid = F_INT4EQ;
	saop->useOr = true;
	saop->inputcollid = InvalidOid;

	saop->args = list_make1(opexpr);

	Datum	   *elems = palloc(sizeof(Datum) * modulus);

	for (int i = 0; i < modulus; ++i)
		elems[i] = i;

	ArrayType  *arr = construct_array(elems,
									  modulus,
									  INT4OID,
									  4,
									  true,
									  TYPALIGN_INT);
	Const	   *arr_const = makeConst(INT4ARRAYOID,
									  -1,
									  InvalidOid,
									  -1,
									  PointerGetDatum(arr),
									  false,
									  false);
	saop->args = lappend(saop->args, arr_const);

	/* Fill the out params. */
	*best_saop = saop;
	*best_num_elems = modulus;
	return true;
}

/*
 * Try to derive a SAOP on the given var.  Currently, this only looks for
 * generated columns and tries to derive SAOP on the generation expression.
 */
static bool
ybDeriveSaopFromVar(Var *var,
					PlannerInfo *root,
					Relids relids,
					ScalarArrayOpExpr **best_saop,
					int *best_num_elems)
{
	bool		derived = false;
	int			i = var->varattno - 1;
	int			rtindex;

	if (!bms_get_singleton_member(relids, &rtindex))
		return false;

	RangeTblEntry *rte = planner_rt_fetch(rtindex, root);
	Relation	rel = table_open(rte->relid, NoLock);
	TupleDesc	tupdesc = RelationGetDescr(rel);

	/* Parts taken from ExecInitStoredGenerated */
	/* Nothing to do if no generated columns */
	if (tupdesc->constr && tupdesc->constr->has_generated_stored)
	{
		if (TupleDescAttr(tupdesc, i)->attgenerated == ATTRIBUTE_GENERATED_STORED)
		{
			Expr	   *expr;

			/* Fetch the GENERATED AS expression tree */
			expr = (Expr *) build_column_default(rel, i + 1);
			if (expr == NULL)
				elog(ERROR, "no generation expression found for column number %d of table \"%s\"",
					 i + 1, RelationGetRelationName(rel));

			if (IsA(expr, OpExpr))
			{
				derived = ybDeriveSaopFromOpExpr(castNode(OpExpr, expr),
												 best_saop, best_num_elems);
				/*
				 * Ensure var is used instead of the generated expression for
				 * LHS of derived SAOP.
				 */
				if (derived)
					linitial((*best_saop)->args) = var;
			}
		}
	}

	table_close(rel, NoLock);
	return derived;
}

/*
 * Whether this index column is able to be part of merge scan.  If true, find
 * the best SAOP (best meaning having the smallest cardinality), and fill
 * in/out params merge_scan_cardinality and merge_scan_stream_cols.
 */
bool
yb_indexcol_can_merge_scan(PlannerInfo *root,
						   IndexOptInfo *index,
						   Expr *expr,
						   int indexcol,
						   int *merge_scan_cardinality,
						   List **merge_scan_stream_cols)
{
	ListCell   *lc;
	int			best_num_elems = -1;
	ScalarArrayOpExpr *best_saop;
	YbMergeScanStreamColInfo *stream_col_info;
	int			effective_max_merge_scan_streams;
	int			mergeValue = ybGetValueForMergeOption(index->yb_options);

	/*
	 * Abort if any of the following hold:
	 * - the caller disables merge scan (in/out param merge_scan_stream_cols is
	 *   NULL)
	 * - a pg_hint_plan IndexScan/IndexOnlyScan hint sets the index option
	 *   merge=off (index->yb_options)
	 * - the session disables merge scan (GUC yb_max_merge_scan_streams is 0 or
	 *   yb_enable_base_scans_cost_model is false).  If the hint sets merge=on,
	 *   yb_max_merge_scan_streams 0 is replaced by
	 *   YB_DEFAULT_MERGE_SCAN_MAX_STREAMS, so only
	 *   yb_enable_base_scans_cost_model can disable it.
	 * - merge scan is not supported for this relation (not a YB relation)
	 */
	if (mergeValue == 0)
		return false;

	effective_max_merge_scan_streams = yb_max_merge_scan_streams;
	if (mergeValue == 1 && effective_max_merge_scan_streams == 0)
		effective_max_merge_scan_streams = YB_DEFAULT_MERGE_SCAN_MAX_STREAMS;

	if (!(merge_scan_stream_cols &&
		  effective_max_merge_scan_streams > 0 && yb_enable_base_scans_cost_model &&
		  index->rel->is_yb_relation))
		return false;

	/*
	 * Strip any RelabelType node so that index columns whose type differs by
	 * only a no-op coercion (e.g. varchar to text) can still match.
	 */
	if (IsA(expr, RelabelType))
		expr = ((RelabelType *) expr)->arg;

	/*
	 * If same expr already used in stream_cols, then redundant.  Every entry
	 * here carries a SAOP, since yb_finalize_merge_scan_info adds the
	 * single-value equality entries only after the pathkeys walk that calls
	 * this function.
	 */
	foreach(lc, *merge_scan_stream_cols)
	{
		YbMergeScanStreamColInfo *old_stream_col_info =
			lfirst_node(YbMergeScanStreamColInfo, lc);
		Expr	   *old_lhs =
			linitial(castNode(ScalarArrayOpExpr,
							  old_stream_col_info->clause)->args);

		/*
		 * Strip any RelabelType node so that index columns whose type differs
		 * by only a no-op coercion (e.g. varchar to text) can still match.
		 */
		if (IsA(old_lhs, RelabelType))
			old_lhs = ((RelabelType *) old_lhs)->arg;
		if (equal(expr, old_lhs))
			return true;
	}

	/*
	 * Loop over index clauses looking for the smallest SAOP for this index
	 * expr.  (Parts copied from indexcol_is_bool_constant_for_query.)
	 */
	foreach(lc, index->rel->baserestrictinfo)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);
		int			num_elems;

		/*
		 * As in match_clause_to_indexcol, never match pseudoconstants to
		 * indexes.  (It might be semantically okay to do so here, but the
		 * odds of getting a match are negligible, so don't waste the cycles.)
		 */
		if (rinfo->pseudoconstant)
			continue;

		/*
		 * As in match_clause_to_index, if the clause can't be used as an
		 * indexqual because it must wait till after some lower-security-level
		 * restriction clause, reject it.  A SAOP pinned here is expected to
		 * reach the executor among the index conditions, but
		 * match_clause_to_index drops such a clause from them.
		 */
		if (!restriction_is_securely_promotable(rinfo, index->rel))
			continue;

		/*
		 * If this is an eligible SAOP index clause, keep track of it if it is
		 * better than the last one seen.
		 */
		if (ybIsClauseEligibleSaop((Node *) rinfo->clause, expr,
									   index->opfamily[indexcol],
									   index->indexcollations[indexcol],
									   &num_elems) &&
			(num_elems < best_num_elems || best_num_elems == -1))
		{
			best_num_elems = num_elems;
			best_saop = (ScalarArrayOpExpr *) rinfo->clause;

			/* Optimization when the cardinality can't get better than zero. */
			if (best_num_elems == 0 || *merge_scan_cardinality == 0)
				break;
		}
	}

	bool		derived = false;

	/*
	 * Derived SAOPs need no securely-promotable check.  They are not query
	 * clauses subject to RLS evaluation order but tautologies fabricated over
	 * the index expression, and they bind against stored index values, which
	 * the owner-defined expression already produced at write time, using the
	 * builtin int equality.
	 */
	if (yb_enable_derived_saops)
	{
		if (IsA(expr, OpExpr))
			derived = ybDeriveSaopFromOpExpr(castNode(OpExpr, expr),
											 &best_saop, &best_num_elems);
		else if (IsA(expr, Var))
			derived = ybDeriveSaopFromVar(castNode(Var, expr), root,
										  index->rel->relids,
										  &best_saop, &best_num_elems);
	}

	/* Abort if no eligible SAOP index clauses were found. */
	if (best_num_elems == -1)
		return false;

	/*
	 * Fill out param merge_scan_cardinality.  Abort upon hitting the
	 * cardinality limit.
	 */
	if (unlikely(pg_mul_s32_overflow(*merge_scan_cardinality, best_num_elems,
									 merge_scan_cardinality)) ||
		*merge_scan_cardinality > effective_max_merge_scan_streams)
		return false;

	/* Fill out param merge_scan_stream_cols. */
	stream_col_info = makeNode(YbMergeScanStreamColInfo);
	stream_col_info->clause = (Expr *) best_saop;
	stream_col_info->indexcol = indexcol;
	stream_col_info->num_elems = best_num_elems;
	stream_col_info->derived = derived;
	*merge_scan_stream_cols = lappend(*merge_scan_stream_cols,
									  stream_col_info);
	return true;
}

/*
 * Append a column to the merge sort columns in sort_info.
 */
static void
ybAppendMergeSortCol(YbSortInfo *sort_info, AttrNumber resno, Oid sortop,
					 Oid collation, bool nulls_first)
{
	sort_info->sortColIdx[sort_info->numCols] = resno;
	sort_info->sortOperators[sort_info->numCols] = sortop;
	sort_info->collations[sort_info->numCols] = collation;
	sort_info->nullsFirst[sort_info->numCols] = nulls_first;
	sort_info->numCols++;
}

/*
 * Whether the operator clause is an equality, per the index column's opfamily,
 * between index column indexcol and anything else.  match_index_to_operand
 * matches the column the way the planner matched the clause to it, ignoring a
 * RelabelType on either side.
 */
static bool
ybIsEqualityOnIndexCol(IndexOptInfo *index, int indexcol, Expr *clause)
{
	OpExpr	   *op;

	if (!is_opclause(clause) || list_length(((OpExpr *) clause)->args) != 2)
		return false;
	op = (OpExpr *) clause;
	if (get_op_opfamily_strategy(op->opno, index->opfamily[indexcol]) !=
		BTEqualStrategyNumber)
		return false;
	return match_index_to_operand(linitial(op->args), indexcol, index) ||
		match_index_to_operand(lsecond(op->args), indexcol, index);
}

/*
 * The first equality index clause on index column indexcol, or NULL if there
 * is none.
 */
Expr *
yb_equality_index_clause(IndexOptInfo *index, List *indexclauses, int indexcol)
{
	ListCell   *lc;

	foreach(lc, indexclauses)
	{
		IndexClause *iclause = lfirst_node(IndexClause, lc);
		ListCell   *lc2;

		if (iclause->indexcol != indexcol)
			continue;
		foreach(lc2, iclause->indexquals)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc2);

			if (ybIsEqualityOnIndexCol(index, indexcol, rinfo->clause))
				return rinfo->clause;
		}
	}
	return NULL;
}

/*
 * Whether index column indexcol, one build_index_pathkeys skipped as
 * redundant, is a single-value stream key: a column with an equality index
 * clause or a hash column (see yb_finalize_merge_scan_info).  If clause is not
 * NULL, also sets *clause to the column's equality index clause, if it has
 * one.
 */
static bool
ybIsSingleValueStreamCol(IndexOptInfo *index, List *indexclauses,
						 int indexcol, Expr **clause)
{
	Expr	   *eq_clause = yb_equality_index_clause(index, indexclauses,
													 indexcol);

	if (clause)
		*clause = eq_clause;
	return eq_clause != NULL || indexcol < index->nhashcolumns;
}

/*
 * Whether index column indexcol is a copy of an earlier index column, possibly
 * relabeled, and so holds the same value in every index row.
 */
static bool
ybIsCopyOfEarlierIndexCol(IndexOptInfo *index, int indexcol)
{
	Node	   *expr = (Node *) ((TargetEntry *) list_nth(index->indextlist,
														   indexcol))->expr;

	for (int i = 0; i < indexcol; i++)
	{
		if (match_index_to_operand(expr, i, index))
			return true;
	}
	return false;
}

/*
 * Whether index column indexcol, before the last merge sort column, is a gap
 * column: one the merge sorts on beyond the columns the pathkeys name.  Each
 * stream returns its rows in index order, so merging on gap columns too keeps
 * every stream in merge order.  A gap column is a range column without an
 * equality index clause that is neither a SAOP stream column nor a copy of an
 * earlier index column, and is one of three kinds (see
 * yb_finalize_merge_scan_info):
 * - a column a partial index predicate implies
 * - a column tied by a filter that runs before the merge
 * - a column tied by a filter that runs after the merge, such as a local
 *   filter or the storage table filter of a secondary index scan that is not
 *   embedded
 * Only the last kind needs the merge to sort on it, or the merged rows can
 * come out of order.  Telling the first two kinds apart takes a proof that the
 * predicate implies the column (see #37784) or knowing where each filter runs
 * (see #37785), so err on the side of correct order and treat columns of all
 * three kinds as gap columns, at a cost to the first two kinds:
 * - extra comparisons that always tie
 * - for an expression column of an embedded index scan, the pathkey cut in
 *   yb_finalize_merge_scan_info, which in the worst case leaves the index path
 *   without a merge
 */
static bool
ybIsMergeGapCol(IndexOptInfo *index, List *indexclauses, Bitmapset *saop_idxs,
				int indexcol)
{
	return (!bms_is_member(indexcol, saop_idxs) &&
			!ybIsSingleValueStreamCol(index, indexclauses, indexcol, NULL) &&
			!ybIsCopyOfEarlierIndexCol(index, indexcol));
}

/*
 * Append gap column indexcol (see ybIsMergeGapCol) to the merge sort columns
 * in sort_info.
 */
static void
ybAppendMergeGapCol(YbSortInfo *sort_info, IndexOptInfo *index,
					int indexcol, ScanDirection scandir)
{
	/* The same ordering build_index_pathkeys gives the column. */
	bool		reverse_sort = index->reverse_sort[indexcol];
	bool		nulls_first = index->nulls_first[indexcol];
	Oid			sortop;

	if (ScanDirectionIsBackward(scandir))
	{
		reverse_sort = !reverse_sort;
		nulls_first = !nulls_first;
	}
	sortop = get_opfamily_member(index->sortopfamily[indexcol],
								 index->opcintype[indexcol],
								 index->opcintype[indexcol],
								 reverse_sort ? BTGreaterStrategyNumber :
								 BTLessStrategyNumber);
	if (!OidIsValid(sortop))
		elog(ERROR, "missing ordering operator for index column %d",
			 indexcol + 1);
	ybAppendMergeSortCol(sort_info, indexcol + 1, sortop,
						 index->indexcollations[indexcol], nulls_first);
}

/*
 * Settle the stream key columns of an index path, the columns each merge
 * stream binds to one value.  stream_cols holds the SAOP columns the pathkeys
 * walk picked.  build_index_paths calls this after truncate_useless_pathkeys,
 * with the path's index clauses, so that the path's costing and its plan see
 * the same stream keys and merge sort columns.  The pathkeys are final only
 * after this call, which can truncate them on an embedded index.
 *
 * On an embedded index, a plain index scan compares each merge sort value in
 * the table row, which has no value for an expression index column.  So when
 * embedded, *pathkeys is truncated before the first pathkey that resolves to
 * an expression column or has an expression gap column before it, and
 * *yb_distinct_nkeys is set to -1 if the truncation cuts into the pathkeys
 * that span the distinct prefix.
 *
 * The pathkeys have no key for a SAOP column the pathkeys walk picked, whether
 * or not it is a stream key, so a Unique node that compares the pathkeys that
 * span the distinct prefix takes rows that differ only in such a column for
 * duplicates.  The query needs those rows when the column is in the relation's
 * target list, so *yb_distinct_nkeys is set to -1 then as well.
 *
 * Each index column before the last merge sort column is one of:
 *
 * - A SAOP column, a stream key with its SAOP.
 * - A merge sort column, not a stream key.
 * - A column the pathkeys walk skipped as redundant, one of:
 *   - A hash column, a stream key with its equality index clause, since pggate
 *     cannot merge without a condition on every hash column.
 *     ybValidateMergeScanBinds reports a hash column without an equality index
 *     clause.  TODO(#34120): merge without such a condition.
 *   - A range column with an equality index clause, a single-value stream key
 *     with that clause.  It holds one value in each stream, and the merge
 *     order relies on that.
 *   - A range column without an equality index clause, not a stream key.  It
 *     is one of:
 *     - A copy of an earlier index column, possibly relabeled.
 *     - A column a partial index predicate implies.
 *     - A column tied by filters, not a bind, to one of:
 *       - A constant, as in a broken EquivalenceClass.
 *       - An earlier merge sort column.
 *
 *     Each of these columns except a copy is a gap column (see
 *     ybIsMergeGapCol), which the merge also sorts on (see
 *     ybAppendMergeGapCol).
 *
 * No column at or after the last merge sort column is a stream key, since the
 * merge order does not depend on it.  That includes a SAOP column the pathkeys
 * walk picked there, whose streams the merge does not need.
 *
 * Returns the merge scan info, whose stream keys EXPLAIN shows, or NULL when
 * the path cannot be a merge scan.
 */
YbMergeScanInfo *
yb_finalize_merge_scan_info(IndexOptInfo *index, Relids relids,
							List *stream_cols, List *indexclauses,
							List **pathkeys, int *yb_distinct_nkeys,
							bool embedded, ScanDirection scandir)
{
	List	   *result = NIL;
	ListCell   *lc;
	Bitmapset  *saop_idxs = NULL;
	Bitmapset  *sort_idxs = NULL;
	int			last_sort_indexcol = -1;
	int			max_sort_cols;
	YbMergeScanInfo *merge_scan_info;
	YbSortInfo *sort_info;

	foreach(lc, stream_cols)
	{
		YbMergeScanStreamColInfo *info = lfirst_node(YbMergeScanStreamColInfo,
													 lc);

		saop_idxs = bms_add_member(saop_idxs, info->indexcol);
	}

	/*
	 * Find the merge sort columns and the gap columns.  (Parts copied from
	 * prepare_sort_from_pathkeys.)
	 *
	 * No check here keeps two pathkeys from resolving to the same index
	 * column, so count one merge sort column for each pathkey, as
	 * prepare_sort_from_pathkeys does.  The gap columns are distinct, since
	 * each pathkey looks for them only after the previous merge sort column,
	 * and they are key columns, since each comes before a merge sort column,
	 * so there are at most index->nkeycolumns of them.
	 */
	max_sort_cols = list_length(*pathkeys) + index->nkeycolumns;
	sort_info = makeNode(YbSortInfo);
	sort_info->sortColIdx = palloc(max_sort_cols * sizeof(AttrNumber));
	sort_info->sortOperators = palloc(max_sort_cols * sizeof(Oid));
	sort_info->collations = palloc(max_sort_cols * sizeof(Oid));
	sort_info->nullsFirst = palloc(max_sort_cols * sizeof(bool));

	foreach(lc, *pathkeys)
	{
		PathKey    *pathkey = lfirst_node(PathKey, lc);
		EquivalenceClass *ec = pathkey->pk_eclass;
		EquivalenceMember *em;
		TargetEntry *tle = NULL;
		Oid			pk_datatype = InvalidOid;
		Oid			sortop;
		ListCell   *j;
		Bitmapset  *gap_idxs = NULL;
		bool		expression_gap = false;
		int			gap_indexcol;

		/*
		 * Take the first tlist item found in the EC, skipping:
		 * - the SAOP columns in stream_cols, since such a column can belong to
		 *   a sort EquivalenceClass when a clause equates it to a sort column
		 * - the columns whose opfamily or collation is not the pathkey's
		 * TODO(#36000): take the key column build_index_pathkeys made the
		 * pathkey from.
		 * TODO(#39189): take no column for the pathkey that
		 * yb_make_hash_code_pathkey makes.
		 * TODO(#40087): also skip the columns that the pathkeys walk skipped
		 * as repeats of a SAOP stream key column.
		 */
		foreach(j, index->indextlist)
		{
			int			indexcol = foreach_current_index(j);

			/*
			 * Only key columns can be merge sort columns.  The loop reaches a
			 * non-key column when no key column matches, as for the pathkey
			 * that yb_make_hash_code_pathkey makes on yb_hash_code() of the
			 * hash columns, since no index column holds that expression.
			 */
			if (indexcol >= index->nkeycolumns)
				break;

			if (bms_is_member(indexcol, saop_idxs) ||
				index->sortopfamily[indexcol] != pathkey->pk_opfamily ||
				index->indexcollations[indexcol] != ec->ec_collation)
				continue;
			tle = (TargetEntry *) lfirst(j);
			em = find_ec_member_matching_expr(ec, tle->expr, relids);
			if (em)
			{
				/* found expr already in tlist */
				pk_datatype = em->em_datatype;
				break;
			}
			tle = NULL;
		}

		/* Not an ordering the merge can compare on. */
		if (!tle)
			return NULL;

		/*
		 * The loop above stops at the first non-key column, so this column and
		 * the gap columns before it are key columns.
		 */
		Assert(tle->resno <= index->nkeycolumns);

		for (int indexcol = last_sort_indexcol + 1; indexcol < tle->resno - 1;
			 indexcol++)
		{
			if (!ybIsMergeGapCol(index, indexclauses, saop_idxs, indexcol))
				continue;
			gap_idxs = bms_add_member(gap_idxs, indexcol);
			expression_gap |= index->indexkeys[indexcol] == 0;
		}

		/*
		 * For an embedded index scan, an expression column is not available
		 * for sort (see also #36017).  That holds for the merge sort column of
		 * this pathkey and for a gap column before it, which the merge sorts
		 * on as well, even when the gap column needs no merge (see
		 * ybIsMergeGapCol).
		 */
		if (embedded &&
			(index->indexkeys[tle->resno - 1] == 0 || expression_gap))
		{
			*pathkeys = list_truncate(*pathkeys, foreach_current_index(lc));

			/*
			 * yb_distinct_nkeys is the number of pathkeys that span the
			 * distinct prefix, or -1 if they do not span it.  The truncation
			 * can cut into those pathkeys, and then they no longer span the
			 * prefix.
			 */
			if (*yb_distinct_nkeys > list_length(*pathkeys))
				*yb_distinct_nkeys = -1;
			break;
		}
		gap_indexcol = -1;
		while ((gap_indexcol = bms_next_member(gap_idxs, gap_indexcol)) >= 0)
			ybAppendMergeGapCol(sort_info, index, gap_indexcol, scandir);
		sort_idxs = bms_add_members(sort_idxs, gap_idxs);

		/*
		 * Look up the correct sort operator from the PathKey's slightly
		 * abstracted representation.
		 */
		sortop = get_opfamily_member_for_cmptype(pathkey->pk_opfamily,
												 pk_datatype,
												 pk_datatype,
												 pathkey->pk_cmptype);
		if (!OidIsValid(sortop))	/* should not happen */
			elog(ERROR, "missing operator %d(%u,%u) in opfamily %u",
				 pathkey->pk_cmptype, pk_datatype, pk_datatype,
				 pathkey->pk_opfamily);
		ybAppendMergeSortCol(sort_info, tle->resno, sortop, ec->ec_collation,
							 pathkey->pk_nulls_first);
		sort_idxs = bms_add_member(sort_idxs, tle->resno - 1);
		last_sort_indexcol = Max(last_sort_indexcol, tle->resno - 1);
	}

	/* Construct the result in index column order. */
	for (int indexcol = 0; indexcol < last_sort_indexcol; indexcol++)
	{
		Expr	   *clause;
		YbMergeScanStreamColInfo *info;

		if (bms_is_member(indexcol, saop_idxs))
		{
			foreach(lc, stream_cols)
			{
				info = lfirst_node(YbMergeScanStreamColInfo, lc);
				if (info->indexcol == indexcol)
					result = lappend(result, info);
			}
			continue;
		}
		if (bms_is_member(indexcol, sort_idxs))
			continue;

		if (!ybIsSingleValueStreamCol(index, indexclauses, indexcol, &clause))
			continue;

		info = makeNode(YbMergeScanStreamColInfo);
		info->clause = clause;
		info->indexcol = indexcol;
		info->num_elems = 1;
		info->derived = false;
		result = lappend(result, info);
	}

	if (result == NIL)
		return NULL;

	if (*yb_distinct_nkeys >= 0)
	{
		Bitmapset  *target_attrs = NULL;
		int			indexcol = -1;

		/*
		 * TODO(#41159): pull_varattnos_min_attr takes the lowest valid
		 * attribute number, YBFirstLowInvalidAttributeNumber + 1, and the
		 * probe below subtracts YBFirstLowInvalidAttributeNumber.  The two
		 * agree only because of the + 1; name the base one way for both.
		 */
		pull_varattnos_min_attr((Node *) index->rel->reltarget->exprs,
								index->rel->relid, &target_attrs,
								YBFirstLowInvalidAttributeNumber + 1);
		while ((indexcol = bms_next_member(saop_idxs, indexcol)) >= 0)
		{
			AttrNumber	attno = index->indexkeys[indexcol];

			/*
			 * An expression column (attno 0) is not in the target list.  The
			 * target list can have the columns under the expression, and the
			 * distinct prefix has each such column as an index column of its
			 * own.
			 */
			if (attno != 0 &&
				bms_is_member(attno - YBFirstLowInvalidAttributeNumber,
							  target_attrs))
			{
				*yb_distinct_nkeys = -1;
				break;
			}
		}
	}

	merge_scan_info = makeNode(YbMergeScanInfo);
	merge_scan_info->stream_cols = result;
	merge_scan_info->sort_cols = sort_info;
	return merge_scan_info;
}

/*
 * Number of streams the planner counts for a merge scan over stream_cols:
 * the product of the number of elements in each stream column's SAOP, with
 * a single-value equality column counting as one.  The cost model and
 * EXPLAIN both use it.  The executor culls the arrays before it binds them,
 * so the scan can run fewer streams (#36359).
 */
int
yb_merge_scan_num_streams(List *stream_cols)
{
	int			num_streams = 1;
	ListCell   *lc;

	foreach(lc, stream_cols)
		num_streams *= lfirst_node(YbMergeScanStreamColInfo, lc)->num_elems;
	return num_streams;
}
