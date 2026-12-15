/*-------------------------------------------------------------------------
 *
 * yb_funcdeps.c
 *	  Functional dependencies between the expressions of a relation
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
 *	  src/backend/optimizer/path/yb_funcdeps.c
 *
 * PG finds redundant equalities through EquivalenceClasses (equivclass.c).
 * An EC records that its members are equal.  It does not record that one
 * expression of a row is computed from other columns of the row.  This file
 * records that relation as a functional dependency.  The computed expression
 * is the dependent.  The columns it is computed from are the determinants.
 *
 * Two kinds of expressions are dependents:
 * - a stored generated column;
 * - an expression key of an index.
 *
 * Example: b is generated as yb_hash_code(k) % 16.  The EC of b holds "15"
 * and the EC of k holds "7".  The value 7 falls in bucket 15.  Then
 * "b = 15 AND k = 7" returns the same rows as "k = 7".  The ECs alone cannot
 * tell.  The dependency of b on k can.
 *
 * The dependencies of a query are kept in root->yb_func_deps.  Each one
 * points to the ECs of its determinants.
 *
 * yb_clause_implied_by is the one test built on them.  It asks whether a set
 * of kept clauses implies a clause.  The answer depends on the kept set, so
 * it is not stored on the clause.  The test looks only at what a clause says.
 * It does not matter whether the query wrote the clause or the planner
 * derived it.
 *
 * The callers:
 * - yb_derive_equal_cond derives an equality on a dependent index key from
 *   the dependency.
 * - clauselist_selectivity_ext leaves the implied clauses out of a list.
 * - yb_cost_index does the same for the conditions on one index column.  Its
 *   seek model also asks which key columns an implied equality pins
 *   (yb_equality_pins_dependent).
 * - yb_batched_clauses gives an implied batched clause a batch share of one.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/stratnum.h"
#include "access/table.h"
#include "catalog/pg_attribute.h"
#include "catalog/pg_collation_d.h"
#include "catalog/pg_operator_d.h"
#include "catalog/pg_type_d.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/planmain.h"
#include "optimizer/yb_funcdeps.h"
#include "parser/parse_coerce.h"
#include "parser/parsetree.h"
#include "pg_yb_utils.h"
#include "rewrite/rewriteHandler.h"
#include "rewrite/rewriteManip.h"
#include "utils/array.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"

/* yb_hash_code is 16 bits wide. */
#define YB_HASH_CODE_DOMAIN_SIZE	65536

typedef struct YbSubstituteValuesContext
{
	List	   *vars;
	List	   *values;
} YbSubstituteValuesContext;

/* Answer to "do the kept clauses imply this clause?" */
typedef enum YbImplication
{
	YB_CLAUSE_NOT_IMPLIED,		/* cannot tell, or the clause adds a bound */
	YB_CLAUSE_IMPLIED,			/* true for every row the kept clauses allow */
	YB_CLAUSE_REFUTED			/* false for every such row */
} YbImplication;

bool		yb_enable_implied_clause_detection;

static Node *
yb_strip_relabel(Node *node)
{
	while (node && IsA(node, RelabelType))
		node = (Node *) ((RelabelType *) node)->arg;
	return node;
}

/*
 * A batched join clause wraps its outer side in a YbBatchedExpr.  For each
 * outer value it says the same thing as the unbatched clause.  Return the
 * expression inside the wrapper.
 */
static Node *
yb_strip_batched(Node *node)
{
	if (node && IsA(node, YbBatchedExpr))
		return (Node *) ((YbBatchedExpr *) node)->orig_expr;
	return node;
}

/*
 * A member of a clause list is a RestrictInfo or a bare clause.  Return the
 * bare clause.  *rinfo is set to the RestrictInfo, or to NULL for a bare
 * clause.
 */
static Node *
yb_bare_clause(Node *node, RestrictInfo **rinfo)
{
	*rinfo = IsA(node, RestrictInfo) ? (RestrictInfo *) node : NULL;
	return *rinfo ? (Node *) (*rinfo)->clause : node;
}

/* Return whether expr is target.  A Var target matches by column. */
static bool
yb_expr_matches(Node *expr, Node *target)
{
	if (expr == NULL)
		return false;
	if (IsA(target, Var))
		return (IsA(expr, Var) &&
				((Var *) expr)->varno == ((Var *) target)->varno &&
				((Var *) expr)->varattno == ((Var *) target)->varattno &&
				((Var *) expr)->varlevelsup == 0);
	return equal(expr, target);
}

/*
 * Return the base relation with range table index varno.  Return NULL if
 * the relation does not exist yet or is not a plain table.
 */
static RelOptInfo *
yb_table_rel(PlannerInfo *root, int varno)
{
	RelOptInfo *rel = find_base_rel_noerr(root, varno);

	if (rel == NULL || rel->rtekind != RTE_RELATION)
		return NULL;
	return rel;
}

/*
 * yb_value_domain_size
 *	  Return N if function can only return the values 0 .. N - 1.  Return 0
 *	  if its values are not known.
 *
 * yb_hash_code is never null or negative.  So the values are known for
 * yb_hash_code(...) and for yb_hash_code(...) % N.  The result of such an
 * expression is never null either, which the derivation of join clauses
 * relies on (yb_try_derive_equal_from_ec).
 *
 * The sign of a modulus does not change the values.  A modulus of zero gives
 * an error for every row, so nothing is known then.
 */
int
yb_value_domain_size(Node *function)
{
	Node	   *hash = yb_strip_relabel(function);
	int64		size = YB_HASH_CODE_DOMAIN_SIZE;

	if (hash == NULL)
		return 0;
	if (IsA(hash, OpExpr) && list_length(((OpExpr *) hash)->args) == 2 &&
		get_opcode(((OpExpr *) hash)->opno) == F_INT4MOD)
	{
		Node	   *modulus =
			yb_strip_relabel((Node *) lsecond(((OpExpr *) hash)->args));

		if (!IsA(modulus, Const) || ((Const *) modulus)->constisnull)
			return 0;
		size = DatumGetInt32(((Const *) modulus)->constvalue);
		if (size == 0)
			return 0;
		size = Min(i64abs(size), YB_HASH_CODE_DOMAIN_SIZE);
		hash = yb_strip_relabel((Node *) linitial(((OpExpr *) hash)->args));
	}
	if (!IsA(hash, FuncExpr) || ((FuncExpr *) hash)->funcid != F_YB_HASH_CODE)
		return 0;
	return (int) size;
}

/*
 * Build the dependency of 'dependent' on the columns that 'function' reads.
 * Return NULL if function reads anything other than a plain column of the
 * relation.
 *
 * A function that reads no column gives a dependency without determinants.
 * The dependent then has the same value in every row.
 */
static YbFuncDep *
yb_make_func_dep(Index relid, Node *dependent, Node *function)
{
	YbFuncDep  *fd;
	List	   *determinants = NIL;
	ListCell   *lc;

	foreach(lc, pull_var_clause(function, 0))
	{
		Var		   *var = lfirst_node(Var, lc);
		ListCell   *lc2;
		bool		seen = false;

		if (var->varno != relid || var->varlevelsup != 0 ||
			var->varattno <= 0)
			return NULL;
		foreach(lc2, determinants)
			seen = seen || yb_expr_matches((Node *) var, (Node *) lfirst(lc2));
		if (!seen)
			determinants = lappend(determinants, var);
	}
	fd = palloc0(sizeof(YbFuncDep));
	fd->relid = relid;
	fd->dependent = dependent;
	fd->function = function;
	fd->determinants = determinants;
	fd->domain_size = yb_value_domain_size(function);
	return fd;
}

/*
 * yb_register_func_deps
 *	  Add the dependencies of rel to root->yb_func_deps.
 *
 * This runs once per relation.  The records are kept in the planner's memory
 * context, because the first request can come from a short-lived context
 * such as GEQO's.
 */
static void
yb_register_func_deps(PlannerInfo *root, RelOptInfo *rel)
{
	MemoryContext oldcxt = MemoryContextSwitchTo(root->planner_cxt);
	RangeTblEntry *rte = planner_rt_fetch(rel->relid, root);
	List	   *deps = NIL;

	if (rte->rtekind == RTE_RELATION)
	{
		Relation	relation = table_open(rte->relid, NoLock);
		TupleDesc	tupdesc = RelationGetDescr(relation);
		List	   *indexlist = NIL;
		ListCell   *lc;

		/*
		 * rel->is_yb_relation cannot be used here.  It is set in
		 * make_one_rel, and a selectivity estimate can run before that.
		 */
		if (IsYBRelation(relation))
		{
			bool		has_generated = (tupdesc->constr &&
										 tupdesc->constr->has_generated_stored);

			/* A hint can prune rel->indexlist.  Use the full list. */
			indexlist = rel->indexlist;
			if (list_length(rel->ybHintsOrigIndexlist) > list_length(indexlist))
				indexlist = rel->ybHintsOrigIndexlist;

			for (int i = 0; has_generated && i < tupdesc->natts; i++)
			{
				Form_pg_attribute attr = TupleDescAttr(tupdesc, i);
				Node	   *function;
				YbFuncDep  *fd;

				if (attr->attisdropped ||
					attr->attgenerated != ATTRIBUTE_GENERATED_STORED)
					continue;
				function = build_column_default(relation, i + 1);
				if (function == NULL)
					continue;
				ChangeVarNodes(function, 1, rel->relid, 0);
				fd = yb_make_func_dep(rel->relid,
									  (Node *) makeVar(rel->relid, i + 1,
													   attr->atttypid,
													   attr->atttypmod,
													   attr->attcollation, 0),
									  function);
				if (fd != NULL)
					deps = lappend(deps, fd);
			}
		}
		table_close(relation, NoLock);

		foreach(lc, indexlist)
		{
			IndexOptInfo *index = lfirst_node(IndexOptInfo, lc);
			ListCell   *expr_lc = list_head(index->indexprs);

			for (int i = 0; i < index->ncolumns && expr_lc != NULL; i++)
			{
				Node	   *expr;
				YbFuncDep  *fd;
				ListCell   *lc2;
				bool		found = false;

				if (index->indexkeys[i] != 0)
					continue;
				expr = (Node *) lfirst(expr_lc);
				expr_lc = lnext(index->indexprs, expr_lc);

				/*
				 * A condition on a constant index expression would compare
				 * two constants.  Skip such a key.
				 */
				if (i >= index->nkeycolumns || !contain_var_clause(expr))
					continue;
				foreach(lc2, deps)
					found = found ||
						equal(((YbFuncDep *) lfirst(lc2))->dependent, expr);
				if (found)
					continue;
				fd = yb_make_func_dep(rel->relid, expr, expr);
				if (fd != NULL)
					deps = lappend(deps, fd);
			}
		}
	}

	root->yb_func_deps = list_concat(root->yb_func_deps, deps);
	root->yb_func_dep_relids = bms_add_member(root->yb_func_dep_relids,
											  rel->relid);
	MemoryContextSwitchTo(oldcxt);
}

/*
 * Return the EC that has expr as a member.  expr is an expression of the base
 * relation rel, without RelabelType.  The ECs must be final.
 */
static EquivalenceClass *
yb_ec_of_expr(PlannerInfo *root, RelOptInfo *rel, Node *expr)
{
	int			i = -1;

	while ((i = bms_next_member(rel->eclass_indexes, i)) >= 0)
	{
		EquivalenceClass *ec = (EquivalenceClass *) list_nth(root->eq_classes,
															 i);
		ListCell   *lc;

		if (ec->ec_has_volatile)
			continue;
		foreach(lc, ec->ec_members)
		{
			EquivalenceMember *em = (EquivalenceMember *) lfirst(lc);

			if (em->em_is_const)
				continue;
			if (yb_expr_matches(yb_strip_relabel((Node *) em->em_expr), expr))
				return ec;
		}
	}
	return NULL;
}

/*
 * Fill the EC field of fd.
 *
 * ECs can still merge before root->ec_merging_done is set.  The members of a
 * child relation are not in ec_members, which is all that yb_ec_of_expr
 * reads.  In both cases the field stays unset, and the clauses are matched by
 * expression alone.
 */
static void
yb_resolve_func_dep_ecs(PlannerInfo *root, RelOptInfo *rel, YbFuncDep *fd)
{
	MemoryContext oldcxt;
	ListCell   *lc;

	if (fd->ecs_resolved || !root->ec_merging_done ||
		rel->reloptkind != RELOPT_BASEREL)
		return;

	oldcxt = MemoryContextSwitchTo(root->planner_cxt);
	foreach(lc, fd->determinants)
		fd->determinant_ecs = lappend(fd->determinant_ecs,
									  yb_ec_of_expr(root, rel,
													(Node *) lfirst(lc)));
	fd->ecs_resolved = true;
	MemoryContextSwitchTo(oldcxt);
}

/*
 * yb_find_func_dep
 *	  Return the dependency of a computed expression of rel, or NULL.
 *
 * attnum names a column of rel.  When attnum is 0, expr is the expression.
 *
 * The record is kept for the whole planner run.  A caller must copy its
 * expressions before it changes them or stores them in a clause.
 */
YbFuncDep *
yb_find_func_dep(PlannerInfo *root, RelOptInfo *rel, AttrNumber attnum,
				 Node *expr)
{
	ListCell   *lc;

	if (!bms_is_member(rel->relid, root->yb_func_dep_relids))
		yb_register_func_deps(root, rel);

	foreach(lc, root->yb_func_deps)
	{
		YbFuncDep  *fd = (YbFuncDep *) lfirst(lc);

		if (fd->relid != rel->relid)
			continue;
		if (attnum != 0 ?
			(IsA(fd->dependent, Var) &&
			 ((Var *) fd->dependent)->varattno == attnum) :
			equal(fd->dependent, expr))
		{
			yb_resolve_func_dep_ecs(root, rel, fd);
			return fd;
		}
	}
	return NULL;
}

/*
 * Return the dependency of expr, or NULL if expr is not a computed expression
 * of a table.  The caller must strip any RelabelType from expr first.
 */
static YbFuncDep *
yb_func_dep_of_expr(PlannerInfo *root, Node *expr)
{
	RelOptInfo *rel;
	AttrNumber	attnum = 0;
	int			varno;

	if (expr == NULL)
		return NULL;
	if (IsA(expr, Var))
	{
		Var		   *var = (Var *) expr;

		if (var->varlevelsup != 0 || var->varattno <= 0)
			return NULL;
		varno = var->varno;
		attnum = var->varattno;
	}
	else if (!bms_get_singleton_member(pull_varnos(root, expr), &varno))
		return NULL;

	rel = yb_table_rel(root, varno);
	if (rel == NULL)
		return NULL;
	return yb_find_func_dep(root, rel, attnum, expr);
}

/*
 * yb_op_is_btree_equality
 *	  Return true if opno is an equality operator in some btree opfamily.
 *
 * This is a semantic equality test.  Testing the restriction estimator
 * (get_oprrest == F_EQSEL) is not: many non-equality operators borrow eqsel
 * (e.g. the geometric "same as" ~= operators), and treating such an operator
 * as equality would derive a binding the clause does not imply.
 */
static bool
yb_op_is_btree_equality(Oid opno)
{
	List	   *interpretations = get_op_index_interpretation(opno);
	ListCell   *lc;
	bool		result = false;

	foreach(lc, interpretations)
	{
		OpIndexInterpretation *interp = (OpIndexInterpretation *) lfirst(lc);

		if (interp->cmptype == COMPARE_EQ)
		{
			result = true;
			break;
		}
	}
	list_free_deep(interpretations);
	return result;
}

/*
 * Return whether an operator clause says that its two sides have the same
 * value.  rinfo is the RestrictInfo of the clause, if it has one.
 *
 * Under a nondeterministic collation, equal strings can differ.  A function
 * of the two can then differ too.
 */
static bool
yb_is_equality(RestrictInfo *rinfo, Oid opno, Oid inputcollid)
{
	if (OidIsValid(inputcollid) && inputcollid != DEFAULT_COLLATION_OID &&
		inputcollid != C_COLLATION_OID &&
		!get_collation_isdeterministic(inputcollid))
		return false;
	if (rinfo != NULL && rinfo->mergeopfamilies != NIL)
		return true;
	return yb_op_is_btree_equality(opno);
}

/*
 * yb_const_as_target_type
 *	  Return 'value' as a constant of type targettype, or NULL if the
 *	  conversion does not keep the value.
 *
 * op is an equality between an expression of type targettype and the
 * constant 'value' of another type.  target_is_left tells the side of the
 * expression.  An example is a bigint column compared with an integer literal.
 *
 * The cast must not fail.  op must also hold between its result and value.
 * Then the expression has that result in every row that passes op.  A value
 * that the type cannot hold does not pass.  An example is 7.5 for an integer
 * column.
 */
static Node *
yb_const_as_target_type(PlannerInfo *root, OpExpr *op, bool target_is_left,
						Oid targettype, Const *value)
{
	Node	   *converted;
	Node	   *holds;
	CoercionPathType pathtype;
	Oid			castfunc;

	/*
	 * coerce_to_target_type raises an error for some pairs of types that it
	 * accepts.  An example is a record constant and a composite type.  Convert
	 * only through a cast function or an I/O conversion.
	 */
	pathtype = find_coercion_pathway(targettype, value->consttype,
									 COERCION_ASSIGNMENT, &castfunc);
	if (pathtype != COERCION_PATH_FUNC && pathtype != COERCION_PATH_COERCEVIAIO)
		return NULL;

	converted = coerce_to_target_type(NULL, (Node *) value, value->consttype,
									  targettype, -1, COERCION_ASSIGNMENT,
									  COERCE_IMPLICIT_CAST, -1);
	if (converted == NULL)
		return NULL;
	converted = yb_safely_fold_substituted(root, (Expr *) converted);
	if (converted == NULL || !IsA(converted, Const) ||
		((Const *) converted)->consttype != targettype)
		return NULL;

	holds = (Node *) make_opclause(op->opno, op->opresulttype, op->opretset,
								   (Expr *) (target_is_left ?
											 converted : (Node *) value),
								   (Expr *) (target_is_left ?
											 (Node *) value : converted),
								   op->opcollid, op->inputcollid);
	holds = yb_safely_fold_substituted(root, (Expr *) holds);
	if (holds == NULL || !IsA(holds, Const) ||
		((Const *) holds)->consttype != BOOLOID ||
		!DatumGetBool(((Const *) holds)->constvalue))
		return NULL;
	return converted;
}

/*
 * yb_bound_value
 *	  Return the value that the clauses in 'kept' equate target with, or NULL.
 *
 * target is a column or an index expression of relation relid.  target_ec is
 * its EC, if known.  The members of kept are RestrictInfos or bare clauses.
 * The clause 'self' is skipped.
 *
 * Only a clause on target itself counts.  A clause on another member of
 * target_ec does not bind target, unless kept also equates the two.  So a
 * chain such as "z = y AND y = 5" is not followed.
 *
 * The value is a constant or an expression without columns of relid.  Such an
 * expression is not known at plan time, or it comes from other relations.  It
 * is returned in the form that a derived join clause substitutes for target
 * (see yb_expr_as_var_type).  An expression of a type that cannot stand in
 * place of target is not used.  yb_hash_code, for one, hashes an int4 and an
 * int8 of the same value differently.
 *
 * *usable_const is set when the value is a constant.  It is then not null and
 * it can stand in place of target.  A constant is preferred to any other
 * value.
 *
 * The type of a constant must be binary coercible to the type of target.  A
 * constant of another type would be computed on differently.  Such a constant
 * is converted to the type of target first.  With 'convert', any type is
 * converted (see yb_const_as_target_type).  Without it, only an integer of
 * another width is (see yb_safe_to_substitute_for_var).  The clause of a
 * constant that cannot be converted is not used.
 */
static Node *
yb_bound_value(PlannerInfo *root, Index relid, Node *target,
			   EquivalenceClass *target_ec, List *kept, Node *self,
			   bool convert, bool *usable_const)
{
	Node	   *result = NULL;
	ListCell   *lc;

	*usable_const = false;
	foreach(lc, kept)
	{
		Node	   *node = (Node *) lfirst(lc);
		RestrictInfo *rinfo;
		Node	   *clause = yb_bare_clause(node, &rinfo);
		OpExpr	   *op;
		Node	   *value;
		bool		target_is_left;

		if (node == self)
			continue;

		/* A clause that another EC produced is not about target. */
		if (rinfo != NULL && target_ec != NULL && rinfo->left_ec != NULL &&
			rinfo->left_ec == rinfo->right_ec &&
			rinfo->left_ec != target_ec)
			continue;
		if (!is_opclause(clause) || list_length(((OpExpr *) clause)->args) != 2)
			continue;
		op = (OpExpr *) clause;
		if (yb_expr_matches(yb_strip_relabel((Node *) linitial(op->args)),
							target))
			target_is_left = true;
		else if (yb_expr_matches(yb_strip_relabel((Node *) lsecond(op->args)),
								 target))
			target_is_left = false;
		else
			continue;
		if (!yb_is_equality(rinfo, op->opno, op->inputcollid))
			continue;

		value = yb_strip_batched((Node *) list_nth(op->args,
												   target_is_left ? 1 : 0));
		if (IsA(yb_strip_relabel(value), Const))
		{
			value = yb_strip_relabel(value);
			if (((Const *) value)->constisnull)
				continue;
			if (!IsBinaryCoercible(((Const *) value)->consttype,
								   exprType(target)))
			{
				if (convert)
					value = yb_const_as_target_type(root, op, target_is_left,
													exprType(target),
													(Const *) value);
				else if (IsA(target, Var) &&
						 yb_safe_to_substitute_for_var((Expr *) value,
													   (Var *) target))
					value = (Node *) yb_expr_as_var_type((Expr *) value,
														 (Var *) target);
				else
					value = NULL;
				if (value == NULL)
					continue;
			}
			*usable_const = true;
			return value;
		}
		if (bms_is_member(relid, pull_varnos(root, value)) ||
			contain_volatile_functions(value))
			continue;

		/*
		 * A relabel can hide a value of target's own type.  An example is a
		 * varchar column that is compared as text.  The function of the
		 * dependent reads target's own type.
		 */
		if (exprType(yb_strip_relabel(value)) == exprType(target))
			value = yb_strip_relabel(value);
		if (!IsBinaryCoercible(exprType(value), exprType(target)))
		{
			if (!IsA(target, Var) ||
				!yb_safe_to_substitute_for_var((Expr *) value, (Var *) target))
				continue;
			value = (Node *) yb_expr_as_var_type((Expr *) value,
												 (Var *) target);
		}
		if (result == NULL)
			result = value;
	}
	return result;
}

static Node *
yb_substitute_values_mutator(Node *node, YbSubstituteValuesContext *context)
{
	if (node == NULL)
		return NULL;
	if (IsA(node, Var))
	{
		ListCell   *lc_var;
		ListCell   *lc_value;

		forboth(lc_var, context->vars, lc_value, context->values)
		{
			if (yb_expr_matches(node, (Node *) lfirst(lc_var)))
				return copyObject(lfirst(lc_value));
		}
	}
	return expression_tree_mutator(node, yb_substitute_values_mutator,
								   (void *) context);
}

/*
 * yb_func_dep_value
 *	  Return the value of the dependent of fd for the rows that the clauses
 *	  in 'kept' allow.  Return NULL if kept does not bind every determinant.
 *
 * The result is a copy of the function of fd, with each determinant replaced
 * by the value that kept binds it to (see yb_bound_value).  The clause 'self'
 * is not used.
 *
 * With 'for_estimate', two more sources give a determinant its value.  The
 * derivation of index conditions leaves them out.
 * - A constant of any other type is converted to the type of the determinant
 *   (see yb_const_as_target_type).  The derivation converts only an integer
 *   of another width.
 * - A determinant that kept does not bind can be a dependent itself, with
 *   determinants that kept binds.  An example is an index expression over a
 *   generated column.
 *
 * *all_const is set when every value is a constant.  Only then can the result
 * be evaluated.  Any other value is not known at plan time, or it comes from
 * another relation.
 */
Node *
yb_func_dep_value(PlannerInfo *root, YbFuncDep *fd, List *kept, Node *self,
				  bool for_estimate, bool *all_const)
{
	YbSubstituteValuesContext context;
	int			i = 0;
	ListCell   *lc;

	context.vars = fd->determinants;
	context.values = NIL;
	*all_const = true;
	foreach(lc, fd->determinants)
	{
		Var		   *var = lfirst_node(Var, lc);
		EquivalenceClass *ec = fd->ecs_resolved ?
			(EquivalenceClass *) list_nth(fd->determinant_ecs, i) : NULL;
		bool		usable_const;
		Node	   *value = yb_bound_value(root, fd->relid, (Node *) var, ec,
										   kept, self, for_estimate,
										   &usable_const);

		if (value == NULL && for_estimate)
		{
			RelOptInfo *rel = yb_table_rel(root, fd->relid);
			YbFuncDep  *inner = rel ?
				yb_find_func_dep(root, rel, var->varattno, NULL) : NULL;

			if (inner != NULL)
				value = yb_func_dep_value(root, inner, kept, self,
										  for_estimate, &usable_const);
		}
		if (value == NULL)
			return NULL;
		*all_const = *all_const && usable_const;
		context.values = lappend(context.values, value);
		i++;
	}
	return yb_substitute_values_mutator(fd->function, &context);
}

/*
 * yb_folded_func_dep_value
 *	  Return the constant that 'value' evaluates to.  Return NULL if it
 *	  cannot be evaluated or is null.
 *
 * value is the function of fd over constants (see yb_func_dep_value).
 *
 * One query asks for the same constants many times: once for each clause
 * list and several times for each index path.  The function can be costly to
 * evaluate, so fd keeps the last result.
 */
static Node *
yb_folded_func_dep_value(PlannerInfo *root, YbFuncDep *fd, Node *value)
{
	MemoryContext oldcxt;
	Node	   *folded;

	if (fd->folded_input != NULL && equal(fd->folded_input, value))
		return fd->folded_value;

	folded = yb_safely_fold_substituted(root, (Expr *) value);
	if (folded != NULL && !IsA(folded, Const))
		folded = NULL;

	oldcxt = MemoryContextSwitchTo(root->planner_cxt);
	fd->folded_input = copyObject(value);
	fd->folded_value = copyObject(folded);
	MemoryContextSwitchTo(oldcxt);
	return fd->folded_value;
}

/*
 * Return whether the array of saop holds every value from 0 to
 * domain_size - 1.  The comparison must be the int4 equality.
 *
 * Such a clause is true for every row.  scalararraysel does not reliably
 * estimate 1 for it.  It adds up the selectivity of each element.  When the
 * sum passes 1.0 by a rounding error, it treats the elements as independent
 * and returns about 0.63 (#33251).  Without statistics it adds up the default
 * selectivity of each element.
 */
static bool
yb_array_lists_domain(ScalarArrayOpExpr *saop, int domain_size)
{
	Node	   *array = (Node *) lsecond(saop->args);
	ArrayType  *arrayval;
	Datum	   *elems;
	bool	   *nulls;
	bool	   *listed;
	int			nelems;
	int			nlisted = 0;

	if (saop->opno != Int4EqualOperator ||
		!IsA(array, Const) || ((Const *) array)->constisnull)
		return false;

	arrayval = DatumGetArrayTypeP(((Const *) array)->constvalue);
	if (ARR_NDIM(arrayval) != 1 || ARR_ELEMTYPE(arrayval) != INT4OID ||
		ARR_DIMS(arrayval)[0] < domain_size)
		return false;
	deconstruct_array(arrayval, INT4OID, sizeof(int32), true, TYPALIGN_INT,
					  &elems, &nulls, &nelems);
	listed = palloc0(domain_size * sizeof(bool));
	for (int i = 0; i < nelems; i++)
	{
		int32		elem;

		if (nulls[i])
			continue;
		elem = DatumGetInt32(elems[i]);
		if (elem >= 0 && elem < domain_size && !listed[elem])
		{
			listed[elem] = true;
			nlisted++;
		}
	}
	pfree(listed);
	pfree(elems);
	pfree(nulls);
	return nlisted == domain_size;
}

/*
 * Return whether 'other' always has the value 'value'.  value is the value
 * of a dependent, computed from values of other relations or from values
 * that are not known at plan time.
 *
 * This holds when other is the same expression.  A derived join clause has
 * this form.  It also holds when other is a dependent of its own relation,
 * computed by the same function from the same values.  An example is a join
 * on the bucket columns of two tables that are also joined on the columns the
 * buckets are computed from.
 */
static bool
yb_is_same_value(PlannerInfo *root, Node *value, Node *other)
{
	YbFuncDep  *other_fd;

	value = yb_strip_relabel(value);
	other = yb_strip_relabel(other);
	if (equal(value, other))
		return true;
	other_fd = yb_func_dep_of_expr(root, other);
	return (other_fd != NULL &&
			equal(value, yb_strip_relabel(other_fd->function)));
}

/*
 * Return clause with 'value' as argument argno and 'other' as the other
 * argument.  clause is an operator clause or an array comparison.  It is not
 * changed.  argno is 0 for an array comparison.
 */
static Expr *
yb_clause_with_args(Node *clause, int argno, Node *value, Node *other)
{
	OpExpr	   *op;

	if (IsA(clause, ScalarArrayOpExpr))
	{
		ScalarArrayOpExpr *saop = makeNode(ScalarArrayOpExpr);

		memcpy(saop, clause, sizeof(ScalarArrayOpExpr));
		saop->args = list_make2(value, other);
		return (Expr *) saop;
	}
	op = (OpExpr *) clause;
	return make_opclause(op->opno, op->opresulttype, op->opretset,
						 (Expr *) (argno == 0 ? value : other),
						 (Expr *) (argno == 0 ? other : value),
						 op->opcollid, op->inputcollid);
}

/*
 * yb_side_implied_by
 *	  Do the clauses in 'kept' imply node, with argument argno of its clause
 *	  taken as the dependent?
 *
 * clause is the bare clause of node.  It is an operator clause with two
 * arguments or an "= ANY" array comparison.  rinfo is the RestrictInfo of
 * node, if it has one.  See yb_clause_implied_by for the rules.
 */
static YbImplication
yb_side_implied_by(PlannerInfo *root, Node *node, RestrictInfo *rinfo,
				   Node *clause, int argno, List *kept)
{
	ScalarArrayOpExpr *saop = IsA(clause, ScalarArrayOpExpr) ?
		(ScalarArrayOpExpr *) clause : NULL;
	List	   *args = saop ? saop->args : ((OpExpr *) clause)->args;
	Oid			opno = saop ? saop->opno : ((OpExpr *) clause)->opno;
	Node	   *dependent = yb_strip_relabel((Node *) list_nth(args, argno));
	Node	   *other = yb_strip_batched((Node *) list_nth(args, 1 - argno));
	YbFuncDep  *fd = yb_func_dep_of_expr(root, dependent);
	Node	   *value;
	Node	   *folded;
	bool		all_const;

	if (fd == NULL ||
		!yb_is_equality(rinfo, opno, exprInputCollation(clause)))
		return YB_CLAUSE_NOT_IMPLIED;
	if (bms_is_member(fd->relid, pull_varnos(root, other)) ||
		contain_volatile_functions(other))
		return YB_CLAUSE_NOT_IMPLIED;

	if (saop && fd->domain_size > 0 &&
		yb_array_lists_domain(saop, fd->domain_size))
		return YB_CLAUSE_IMPLIED;

	value = yb_func_dep_value(root, fd, kept, node, true /* for_estimate */ ,
							  &all_const);
	if (value == NULL)
		return YB_CLAUSE_NOT_IMPLIED;

	/*
	 * A value is not known at plan time, or it comes from another relation.
	 * node is implied if it compares the dependent with the matching value.
	 * A parameter of the query is expected to be that value.
	 */
	if (!all_const || contain_var_clause(other))
	{
		Node	   *param = yb_strip_relabel(other);

		if (!saop && yb_is_same_value(root, value, other))
			return YB_CLAUSE_IMPLIED;
		if (!contain_var_clause(value) && IsA(param, Param) &&
			((Param *) param)->paramkind == PARAM_EXTERN)
			return YB_CLAUSE_IMPLIED;
		return YB_CLAUSE_NOT_IMPLIED;
	}
	if (!IsBinaryCoercible(exprType(value), exprType(dependent)))
		return YB_CLAUSE_NOT_IMPLIED;

	/*
	 * Evaluate the clause with the computed value as the dependent.  Nothing
	 * is known if the comparison cannot be evaluated.  This is the case when
	 * the other side is not a constant.
	 */
	folded = yb_folded_func_dep_value(root, fd, value);
	if (folded == NULL)
		return YB_CLAUSE_NOT_IMPLIED;

	/*
	 * A derived clause compares the dependent with the function over the
	 * constants.  It need not be evaluated again.
	 */
	if (!saop && equal(value, yb_strip_relabel(other)))
		return YB_CLAUSE_IMPLIED;
	value = folded;
	folded = yb_safely_fold_substituted(root,
										yb_clause_with_args(clause, argno,
															value, other));
	if (folded == NULL || !IsA(folded, Const) ||
		((Const *) folded)->consttype != BOOLOID)
		return YB_CLAUSE_NOT_IMPLIED;
	return DatumGetBool(((Const *) folded)->constvalue) ?
		YB_CLAUSE_IMPLIED : YB_CLAUSE_REFUTED;
}

/*
 * yb_clause_implied_by
 *	  Do the clauses in 'kept' imply node?
 *
 * node and the members of kept are RestrictInfos or bare clauses.  node
 * itself is not used as evidence if it is in kept.
 *
 * node is implied in these cases:
 * - node is an equality or an "= ANY" array comparison on a dependent, and
 *   kept binds every determinant.  Three cases follow.
 *   If all the values are constants, the dependent is computed from them.
 *   node is implied if it holds for the result, and refuted if it does not.
 *   A refuted clause is like an EC with two different constants: no row
 *   passes.  Nothing is known if node compares the dependent with a value
 *   that is not a constant.  "b = $1" keeps its selectivity next to "k = 7".
 *   If a value is not known at plan time, it is a parameter or a stable
 *   expression.  node is implied if it compares the dependent with the same
 *   function of that value (see yb_is_same_value).  A derived clause does so
 *   by construction.  node is also taken as implied if it compares the
 *   dependent with a parameter of the query.  A client that passes the key
 *   and its bucket is expected to pass a matching pair.  A constant is not
 *   expected to match.  "b = 15" keeps its selectivity next to "k = $1".
 *   If a value comes from another relation, node must compare the dependent
 *   with the matching value (see yb_is_same_value).  A comparison with
 *   anything else is not implied: "b = 15" still filters the rows of a join
 *   on the column b is computed from.
 * - node is an array comparison that lists every value of the dependent.  It
 *   is implied by any set, even an empty one.
 *
 * The EC test of PG (is_redundant_derived_clause) is not one of the cases.
 * Two clauses from one EC are redundant only when the equalities between the
 * other members are enforced below them.  PG applies the test to the quals of
 * a parameterized index scan, where that holds.  It does not hold for a clause
 * list in general.  A parameterized join has its own join clause and a clause
 * on the parameter from one EC, and both filter rows.  PG generates no
 * redundant clause from an EC in the first place.
 */
static YbImplication
yb_clause_implied_by(PlannerInfo *root, Node *node, List *kept)
{
	RestrictInfo *rinfo;
	Node	   *clause = yb_bare_clause(node, &rinfo);
	int			nsides;

	/* The dependent can be on either side of an operator clause. */
	if (is_opclause(clause) && list_length(((OpExpr *) clause)->args) == 2)
		nsides = 2;
	else if (IsA(clause, ScalarArrayOpExpr) &&
			 ((ScalarArrayOpExpr *) clause)->useOr)
		nsides = 1;
	else
		return YB_CLAUSE_NOT_IMPLIED;

	for (int argno = 0; argno < nsides; argno++)
	{
		YbImplication implication = yb_side_implied_by(root, node, rinfo,
													   clause, argno, kept);

		if (implication != YB_CLAUSE_NOT_IMPLIED)
			return implication;
	}
	return YB_CLAUSE_NOT_IMPLIED;
}

/*
 * Return whether the implication tests run for root.
 *
 * The legacy cost model keeps its estimates.  They count every clause.
 *
 * A root without a planner context was not built by the planner.  An
 * extension can build one to call clauselist_selectivity, as hypopg does.
 * Its range table and relation arrays need not match the relations in the
 * clauses, so no dependency is looked up for it.
 */
static bool
yb_implication_tests_apply(PlannerInfo *root)
{
	return (yb_enable_implied_clause_detection &&
			yb_enable_base_scans_cost_model &&
			root != NULL && root->planner_cxt != NULL);
}

/*
 * yb_equality_pins_dependent
 *	  Is node an equality on 'dependent' whose determinants the clauses in
 *	  'kept' bind?
 *
 * All rows that pass kept then have the same value of dependent, and node
 * names that value.  So dependent does not split those rows into groups.
 *
 * An array comparison does not count.  A list of every value is implied, but
 * it does not pin the expression.
 */
bool
yb_equality_pins_dependent(PlannerInfo *root, Node *node, Node *dependent,
						   List *kept)
{
	RestrictInfo *rinfo;
	Node	   *clause = yb_bare_clause(node, &rinfo);

	if (!yb_implication_tests_apply(root))
		return false;
	if (!is_opclause(clause) || list_length(((OpExpr *) clause)->args) != 2)
		return false;

	dependent = yb_strip_relabel(dependent);
	for (int argno = 0; argno < 2; argno++)
	{
		Node	   *arg = (Node *) list_nth(((OpExpr *) clause)->args, argno);

		if (yb_expr_matches(yb_strip_relabel(arg), dependent) &&
			yb_side_implied_by(root, node, rinfo, clause, argno,
							   kept) == YB_CLAUSE_IMPLIED)
			return true;
	}
	return false;
}

/*
 * yb_remove_implied_clauses
 *	  Return 'clauses' without the members that 'context' implies.  The
 *	  result is meant for a selectivity estimate over the list.
 *
 * Pass NIL as 'context' to check the list against itself.  This is right for
 * any list whose selectivity is estimated as a whole.  Pass a wider list when
 * clauses is only a part of the conditions that the estimate stands for.  An
 * example is the conditions on one index column.
 *
 * The members of context are examined in order.  A removed member leaves the
 * kept set.  It is not used to remove another one.  So when two clauses imply
 * each other, the later one stays.
 *
 * *refuted is set when the kept clauses refute a member of context.  No row
 * passes such a list.  refuted can be NULL.
 *
 * clauses itself is returned when nothing is removed.
 */
List *
yb_remove_implied_clauses(PlannerInfo *root, List *clauses, List *context,
						  bool *refuted)
{
	List	   *kept;
	List	   *dropped = NIL;
	List	   *result;
	ListCell   *lc;

	if (refuted)
		*refuted = false;
	if (!yb_implication_tests_apply(root) || clauses == NIL)
		return clauses;
	if (context == NIL)
		context = clauses;

	kept = context;
	foreach(lc, context)
	{
		Node	   *node = (Node *) lfirst(lc);

		switch (yb_clause_implied_by(root, node, kept))
		{
			case YB_CLAUSE_NOT_IMPLIED:
				break;
			case YB_CLAUSE_IMPLIED:
				if (kept == context)
					kept = list_copy(context);
				kept = list_delete_ptr(kept, node);
				dropped = lappend(dropped, node);
				break;
			case YB_CLAUSE_REFUTED:
				if (refuted)
					*refuted = true;
				break;
		}
	}
	if (dropped == NIL)
		return clauses;
	list_free(kept);
	result = list_difference_ptr(clauses, dropped);
	list_free(dropped);
	if (list_length(result) == list_length(clauses))
	{
		list_free(result);
		return clauses;
	}
	return result;
}
