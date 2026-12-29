/*-------------------------------------------------------------------------
 *
 * ybgate_api.c
 *	  YbGate interface functions.
 *	  YbGate allows to execute Postgres code from DocDB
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
 *	  src/backend/ybgate/ybgate_api.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <pthread.h>

#include "access/htup_details.h"
#include "catalog/pg_authid.h"
#include "catalog/pg_type.h"
#include "catalog/pg_type_d.h"
#include "catalog/yb_type.h"
#include "common/int.h"
#include "executor/execExpr.h"
#include "executor/executor.h"
#include "funcapi.h"
#include "libpq/hba.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "nodes/execnodes.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/primnodes.h"
#include "pg_yb_utils.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/guc.h"
#include "utils/guc_tables.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/numeric.h"
#include "utils/pg_locale.h"
#include "utils/sampling.h"
#include "utils/syscache.h"
#include "utils/yb_rowtypes.h"
#include "yb/yql/pggate/util/ybc_util.h"
#include "ybgate/ybgate_api.h"

YbgStatus
YbgInit(const char *postgres_executable_path)
{
	PG_SETUP_ERROR_REPORTING();

	if (postgres_executable_path && postgres_executable_path[0] != '\0')
	{
		strlcpy(my_exec_path, postgres_executable_path, MAXPGPATH);
	}

	SetDatabaseEncoding(PG_UTF8);
	YbgInitDefaultLocale();

	PG_STATUS_OK();
}

/* ----------------------------------------------------------------------------- */
/*  Memory Context */
/* ----------------------------------------------------------------------------- */


YbgMemoryContext
YbgGetCurrentMemoryContext()
{
	return GetThreadLocalCurrentMemoryContext();
}

YbgMemoryContext
YbgSetCurrentMemoryContext(YbgMemoryContext memctx)
{
	return SetThreadLocalCurrentMemoryContext(memctx);
}

YbgStatus
YbgCreateMemoryContext(YbgMemoryContext parent,
					   const char *name,
					   YbgMemoryContext *memctx)
{
	PG_SETUP_ERROR_REPORTING();

	*memctx = CreateThreadLocalCurrentMemoryContext(parent, name);

	PG_STATUS_OK();
}

YbgStatus
YbgPrepareMemoryContext()
{
	PG_SETUP_ERROR_REPORTING();

	PrepareThreadLocalCurrentMemoryContext();

	PG_STATUS_OK();
}

YbgStatus
YbgResetMemoryContext()
{
	PG_SETUP_ERROR_REPORTING();

	ResetThreadLocalCurrentMemoryContext();

	PG_STATUS_OK();
}

YbgStatus
YbgDeleteMemoryContext()
{
	PG_SETUP_ERROR_REPORTING();

	DeleteThreadLocalCurrentMemoryContext();

	PG_STATUS_OK();
}

/* ----------------------------------------------------------------------------- */
/*  Types */
/* ----------------------------------------------------------------------------- */

YbgStatus
YbgGetTypeTable(YbcPgTypeEntities *types_entities)
{
	PG_SETUP_ERROR_REPORTING();

	*types_entities = YbGetTypeTable();

	PG_STATUS_OK();
}

YbgStatus
YbgGetPrimitiveTypeOid(uint32_t type_oid, char typtype, uint32_t typbasetype,
					   uint32_t *primitive_type_oid)
{
	PG_SETUP_ERROR_REPORTING();
	*primitive_type_oid = YbGetPrimitiveTypeOid(type_oid, typtype, typbasetype);
	PG_STATUS_OK();
}

/* ----------------------------------------------------------------------------- */
/*  Expression Evaluation */
/* ----------------------------------------------------------------------------- */

/*
 * Expression context for evaluating a YSQL expression from DocDB.
 * Currently includes the table row values to resolve scan variables.
 * TODO Eventually this should probably also have schema/type information.
 */
struct YbgExprContextData
{
	/* Values from table row. */
	int32_t		min_attno;
	int32_t		max_attno;
	Datum	   *attr_vals;
	Bitmapset  *attr_nulls;
};

/*
 * Evaluate an expression against an expression context.
 * Currently assumes the expression has been checked by the planner to only
 * allow immutable functions and the node types handled below.
 * WHERE clauses are compiled with the Postgres interpreter instead, see
 * YbgCompileQual. This tree walk still evaluates target expressions, and the
 * WHERE clauses that DocDB does not compile, see doc_pg_expr.cc.
 * TODO(#40574): compile those too, and then remove this tree walk.
 */
static Datum
evalExpr(YbgExprContext ctx, Expr *expr, bool *is_null)
{
	switch (expr->type)
	{
		case T_FuncExpr:
		case T_OpExpr:
			{
				Oid			funcid;
				Oid			inputcollid;
				List	   *args;
				int			nargs;
				ListCell   *lc;

				/* Get the (underlying) function info. */
				if (IsA(expr, FuncExpr))
				{
					FuncExpr   *func_expr = castNode(FuncExpr, expr);

					args = func_expr->args;
					funcid = func_expr->funcid;
					inputcollid = func_expr->inputcollid;
				}
				else			/* (IsA(expr, OpExpr)) */
				{
					OpExpr	   *op_expr = castNode(OpExpr, expr);

					args = op_expr->args;
					funcid = op_expr->opfuncid;
					inputcollid = op_expr->inputcollid;
				}

				nargs = list_length(args);
				FmgrInfo   *flinfo = palloc0(sizeof(FmgrInfo));
				FunctionCallInfo fcinfo = palloc0(SizeForFunctionCallInfo(nargs));

				fmgr_info(funcid, flinfo);
				InitFunctionCallInfoData(*fcinfo,
										 flinfo,
										 nargs,
										 inputcollid,
										 NULL,
										 NULL);
				int			i = 0;

				foreach(lc, args)
				{
					Expr	   *arg = (Expr *) lfirst(lc);

					fcinfo->args[i].value = evalExpr(ctx, arg, &fcinfo->args[i].isnull);
					/*
					 * Strict functions are guaranteed to return NULL if any of
					 * their arguments are NULL.
					 */
					if (flinfo->fn_strict && fcinfo->args[i].isnull)
					{
						*is_null = true;
						return (Datum) 0;
					}
					i++;
				}
				Datum		result = FunctionCallInvoke(fcinfo);

				*is_null = fcinfo->isnull;
				return result;
			}
		case T_ScalarArrayOpExpr:
			{
				ScalarArrayOpExpr *saop_expr = castNode(ScalarArrayOpExpr, expr);
				bool		array_null;

				/*
				 * Get the array first. Null or empty array produces quick
				 * result
				 */
				Datum		array_arg = evalExpr(ctx, lsecond(saop_expr->args), &array_null);

				if (array_null)
				{
					*is_null = true;
					return (Datum) 0;
				}
				/* deconstruct_array inputs */
				ArrayType  *arr = (ArrayType *) DatumGetPointer(array_arg);
				Oid			elemtype = ARR_ELEMTYPE(arr);
				int16_t		elmlen;
				bool		elmbyval;
				char		elmalign;

				/* deconstruct_array outputs */
				Datum	   *elems;
				bool	   *nulls;
				int			array_len;

				/* planner must have checked that elemtype is supported */
				if (!YbTypeDetails(elemtype, &elmlen, &elmbyval, &elmalign))
					Assert(false);
				deconstruct_array(arr, elemtype, elmlen, elmbyval, elmalign,
								  &elems, &nulls, &array_len);
				if (array_len == 0)
				{
					*is_null = false;
					return (Datum) !saop_expr->useOr;
				}
				/* Now get the operation function */
				FmgrInfo   *flinfo = palloc0(sizeof(FmgrInfo));
				FunctionCallInfo fcinfo = palloc0(SizeForFunctionCallInfo(2));

				fmgr_info(saop_expr->opfuncid, flinfo);
				InitFunctionCallInfoData(*fcinfo,
										 flinfo,
										 2 /* list_length(saop_expr->args) */ ,
										 saop_expr->inputcollid,
										 NULL,
										 NULL);
				fcinfo->args[0].value =
					evalExpr(ctx, linitial(saop_expr->args), &fcinfo->args[0].isnull);

				/*
				 * Strict function with null argument does not need to be
				 * evaluated
				 */
				if (flinfo->fn_strict && fcinfo->args[0].isnull)
				{
					*is_null = true;
					return (Datum) 0;
				}
				*is_null = false;
				for (int i = 0; i < array_len; i++)
				{
					fcinfo->args[1].value = elems[i];
					fcinfo->args[1].isnull = nulls[i];
					if (flinfo->fn_strict && fcinfo->args[1].isnull)
					{
						*is_null = true;
						continue;
					}
					bool		result = (bool) FunctionCallInvoke(fcinfo);

					if (fcinfo->isnull)
					{
						*is_null = true;
						continue;
					}
					if (saop_expr->useOr)
					{
						if (result)
						{
							*is_null = false;
							return (Datum) true;
						}
					}
					else
					{
						if (!result)
						{
							*is_null = false;
							return (Datum) false;
						}
					}
				}
				return *is_null ? (Datum) 0 : (Datum) !saop_expr->useOr;
			}
		case T_RelabelType:
			{
				RelabelType *rt = castNode(RelabelType, expr);

				return evalExpr(ctx, rt->arg, is_null);
			}
		case T_NullTest:
			{
				NullTest   *nt = castNode(NullTest, expr);
				bool		arg_is_null;

				evalExpr(ctx, nt->arg, &arg_is_null);
				*is_null = false;
				return (Datum) (nt->nulltesttype == IS_NULL) == arg_is_null;
			}
		case T_BoolExpr:
			{
				BoolExpr   *be = castNode(BoolExpr, expr);
				ListCell   *lc;
				Expr	   *arg;
				Datum		arg_value;
				bool		arg_is_null;

				switch (be->boolop)
				{
					case AND_EXPR:
						*is_null = false;
						foreach(lc, be->args)
						{
							arg = (Expr *) lfirst(lc);
							arg_value = evalExpr(ctx, arg, &arg_is_null);
							if (arg_is_null)
							{
								*is_null = true;
							}
							else if (!arg_value)
							{
								*is_null = false;
								return (Datum) false;
							}
						}
						return *is_null ? (Datum) 0 : (Datum) true;
					case OR_EXPR:
						*is_null = false;
						foreach(lc, be->args)
						{
							arg = (Expr *) lfirst(lc);
							arg_value = evalExpr(ctx, arg, &arg_is_null);
							if (arg_is_null)
							{
								*is_null = true;
							}
							else if (arg_value)
							{
								*is_null = false;
								return (Datum) true;
							}
						}
						return *is_null ? (Datum) 0 : (Datum) false;
					case NOT_EXPR:
						arg = (Expr *) linitial(be->args);
						arg_value = evalExpr(ctx, arg, is_null);
						return *is_null ? (Datum) 0 : (Datum) (!arg_value);
					default:
						/* Planner should ensure we never get here. */
						ereport(ERROR,
								(errcode(ERRCODE_INTERNAL_ERROR),
								 errmsg("unsupported boolop received by DocDB")));
						break;
				}
				return true;
			}
		case T_CaseExpr:
			{
				CaseExpr   *ce = castNode(CaseExpr, expr);
				ListCell   *lc;

				/*
				 * Support for implicit equality comparison would require catalog
				 * lookup to find equality operation for the argument data type.
				 */
				if (ce->arg)
					ereport(ERROR,
							(errcode(ERRCODE_INTERNAL_ERROR),
							 errmsg("unsupported CASE expression received by DocDB")));
				/*
				 * Evaluate WHEN clause expressions one by one, if any evaluation
				 * result is true, evaluate and return respective result expression
				 */
				foreach(lc, ce->args)
				{
					CaseWhen   *cw = castNode(CaseWhen, lfirst(lc));
					bool		arg_is_null;

					if (evalExpr(ctx, cw->expr, &arg_is_null))
						return evalExpr(ctx, cw->result, is_null);
				}
				/* None of the exprerssions was true, so evaluate the default. */
				if (ce->defresult)
					return evalExpr(ctx, ce->defresult, is_null);
				/* If default is not specified, return NULL */
				*is_null = true;
				return (Datum) 0;
			}
		case T_Const:
			{
				Const	   *const_expr = castNode(Const, expr);

				*is_null = const_expr->constisnull;
				return const_expr->constvalue;
			}
		case T_Var:
			{
				Var		   *var_expr = castNode(Var, expr);
				int32_t		att_idx = var_expr->varattno - ctx->min_attno;

				*is_null = bms_is_member(att_idx, ctx->attr_nulls);
				return ctx->attr_vals[att_idx];
			}
		default:
			/* Planner should ensure we never get here. */
			ereport(ERROR,
					(errcode(ERRCODE_INTERNAL_ERROR),
					 errmsg("unsupported YSQL expression received by DocDB")));
			break;
	}
	*is_null = true;
	return (Datum) 0;
}

YbgStatus
YbgExprContextCreate(int32_t min_attno, int32_t max_attno, YbgExprContext *expr_ctx)
{
	PG_SETUP_ERROR_REPORTING();

	YbgExprContext ctx = (YbgExprContext) palloc0(sizeof(struct YbgExprContextData));

	ctx->min_attno = min_attno;
	ctx->max_attno = max_attno;
	int32_t		num_attrs = max_attno - min_attno + 1;

	ctx->attr_vals = (Datum *) palloc0(sizeof(Datum) * num_attrs);
	ctx->attr_nulls = NULL;

	*expr_ctx = ctx;
	PG_STATUS_OK();
}

YbgStatus
YbgExprContextReset(YbgExprContext expr_ctx)
{
	PG_SETUP_ERROR_REPORTING();

	int32_t		num_attrs = expr_ctx->max_attno - expr_ctx->min_attno + 1;

	memset(expr_ctx->attr_vals, 0, sizeof(Datum) * num_attrs);
	expr_ctx->attr_nulls = NULL;

	PG_STATUS_OK();
}

YbgStatus
YbgExprContextAddColValue(YbgExprContext expr_ctx,
						  int32_t attno,
						  uint64_t datum,
						  bool is_null)
{
	PG_SETUP_ERROR_REPORTING();

	if (is_null)
	{
		expr_ctx->attr_nulls = bms_add_member(expr_ctx->attr_nulls, attno - expr_ctx->min_attno);
	}
	else
	{
		expr_ctx->attr_vals[attno - expr_ctx->min_attno] = (Datum) datum;
	}

	PG_STATUS_OK();
}

YbgStatus
YbgPrepareExpr(char *expr_cstring, YbgPreparedExpr *expr,
			   int yb_expression_version)
{
	PG_SETUP_ERROR_REPORTING();
	*expr = (YbgPreparedExpr) ybDeserializeNode(expr_cstring,
												yb_expression_version);
	PG_STATUS_OK();
}

YbgStatus
YbgExprType(const YbgPreparedExpr expr, int32_t *typid)
{
	PG_SETUP_ERROR_REPORTING();
	*typid = exprType((Node *) expr);
	PG_STATUS_OK();
}

YbgStatus
YbgExprTypmod(const YbgPreparedExpr expr, int32_t *typmod)
{
	PG_SETUP_ERROR_REPORTING();
	*typmod = exprTypmod((Node *) expr);
	PG_STATUS_OK();
}

YbgStatus
YbgExprCollation(const YbgPreparedExpr expr, int32_t *collid)
{
	PG_SETUP_ERROR_REPORTING();
	*collid = exprCollation((Node *) expr);
	PG_STATUS_OK();
}

YbgStatus
YbgEvalExpr(YbgPreparedExpr expr, YbgExprContext expr_ctx, uint64_t *datum, bool *is_null)
{
	PG_SETUP_ERROR_REPORTING();
	*datum = (uint64_t) evalExpr(expr_ctx, expr, is_null);
	PG_STATUS_OK();
}

struct YbgCompiledQualData
{
	TupleTableSlot *slot;
	ExprContext *econtext;
	ExprState  *qual;
};

/* The row that a request provides, for YbNotCompilableWalker. */
typedef struct YbCompileContext
{
	int32_t		natts;
	const uint32_t *typids;
} YbCompileContext;

/* True once YbInitCompiledExprs has succeeded. Read only after pthread_once. */
static bool compiled_exprs_ready = false;

/*
 * Prepares the process for compiling, once, before the first compile.
 * ExecInitQual checks that the current user may run each function. DocDB has
 * no user, and no catalog cache to look one up. The bootstrap superuser is the
 * one user that passes this check without the catalog. DocDB compiles as that
 * user. The setting is for the whole process. The interpreter also fills a
 * shared table, without a lock, the first time it prepares an expression.
 * Compiling a constant here fills it.
 *
 * It runs under pthread_once, which an error must not jump out of. So it
 * catches any error, such as out of memory. Then compiled_exprs_ready stays
 * false, and every request uses evalExpr.
 */
static void
YbInitCompiledExprs(void)
{
	MemoryContext oldctx = GetThreadLocalCurrentMemoryContext();
	volatile MemoryContext memctx = NULL;

	PG_TRY();
	{
		memctx = CreateThreadLocalCurrentMemoryContext(NULL, "ybgate init");
		SetThreadLocalCurrentMemoryContext(memctx);
		SetUserIdAndSecContext(BOOTSTRAP_SUPERUSERID, 0);
		(void) ExecInitExpr((Expr *) makeBoolConst(true, false), NULL);
		compiled_exprs_ready = true;
	}
	PG_CATCH();
	{
		/*
		 * PG_END_TRY drops the error, which is already logged. An elog here
		 * could jump out of pthread_once.
		 */
		YBC_LOG_WARNING("Could not prepare to compile pushed-down expressions. "
						"DocDB evaluates them with the tree walk.");
	}
	PG_END_TRY();

	SetThreadLocalCurrentMemoryContext(oldctx);
	if (memctx != NULL)
		MemoryContextDelete(memctx);
}

/*
 * Returns true at the first node that YbgCompileQual must not compile. The
 * request then evaluates all its clauses with evalExpr instead.
 *
 * ExecInitQual can compile any node. Some nodes need state that a DocDB thread
 * does not have, such as the catalog or the outer row of a join. This walker
 * accepts only the node types that work without that state. evalExpr also
 * evaluates each of them. A column reference must read the scan row.
 */
static bool
YbNotCompilableWalker(Node *node, void *context)
{
	if (node == NULL)
		return false;

	switch (nodeTag(node))
	{
		case T_Var:
			{
				Var		   *var = (Var *) node;
				YbCompileContext *row = (YbCompileContext *) context;

				if (var->varattno <= 0 || var->varlevelsup != 0 ||
					var->varno == INNER_VAR || var->varno == OUTER_VAR ||
					var->varreturningtype != VAR_RETURNING_DEFAULT)
					return true;

				/*
				 * The request lists the columns that its clauses read. A
				 * clause on an index expression can read an index column that
				 * the list does not have (#22241). The tree walk cannot read
				 * it either, so report it instead of falling back.
				 */
				if (var->varattno > row->natts ||
					row->typids[var->varattno - 1] != var->vartype)
					elog(ERROR, "pushed-down expression reads column %d, "
						 "which the request does not provide",
						 var->varattno);
				break;
			}
		case T_CaseExpr:
			/*
			 * YSQL does not push down CASE x WHEN ..., and the tree walk
			 * reports it. ExecInitQual needs the ELSE result, which the
			 * parser always adds.
			 */
			if (((CaseExpr *) node)->arg != NULL ||
				((CaseExpr *) node)->defresult == NULL)
				return true;
			break;
		case T_NullTest:
			/* A row-valued test needs the type cache. */
			if (((NullTest *) node)->argisrow)
				return true;
			break;
		case T_ScalarArrayOpExpr:
			{
				ScalarArrayOpExpr *saop = (ScalarArrayOpExpr *) node;

				/*
				 * The planner can hash a long IN list with functions from any
				 * hash operator family, including a user-defined one. Calling
				 * such a function needs the catalog. So the tree walk, which
				 * never hashes, evaluates such a list.
				 */
				if ((OidIsValid(saop->hashfuncid) &&
					 !is_builtin_func(saop->hashfuncid)) ||
					(OidIsValid(saop->negfuncid) &&
					 !is_builtin_func(saop->negfuncid)))
					return true;
				break;
			}
		case T_Const:
		case T_FuncExpr:
		case T_OpExpr:
		case T_RelabelType:
		case T_BoolExpr:
			break;
		default:
			return true;
	}
	return expression_tree_walker(node, YbNotCompilableWalker, context);
}

/*
 * Builds the slot's tuple descriptor by hand. TupleDescInitEntry looks types
 * up in the catalog cache, which a DocDB thread does not have.
 * TupleDescInitBuiltinEntry needs no catalog, but it knows only a few types.
 * YbTypeDetails gives the length, by-value flag and alignment of the types it
 * knows without the catalog.
 */
static TupleDesc
YbCreateRowTupleDesc(int32_t natts, const uint32_t *typids)
{
	TupleDesc	tupdesc = CreateTemplateTupleDesc(natts);

	for (int i = 0; i < natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(tupdesc, i);

		memset(att, 0, sizeof(FormData_pg_attribute));
		att->attnum = i + 1;
		att->atttypmod = -1;
		att->attstorage = TYPSTORAGE_PLAIN;
		if (OidIsValid(typids[i]))
		{
			att->atttypid = typids[i];

			/*
			 * A virtual slot never deforms or copies a row, so the layout
			 * only has to be consistent. A type that YbTypeDetails does not
			 * know gets the layout of a variable-length type.
			 */
			if (!YbTypeDetails(typids[i], &att->attlen, &att->attbyval,
							   &att->attalign))
			{
				att->attlen = -1;
				att->attbyval = false;
				att->attalign = TYPALIGN_INT;
			}
		}
		else
		{
			/*
			 * The request has no column at this attribute number. No clause
			 * reads it, see YbNotCompilableWalker.
			 */
			att->attisdropped = true;
			att->attlen = -1;
			att->attalign = TYPALIGN_CHAR;
		}
		populate_compact_attribute(tupdesc, i);
	}
	TupleDescFinalize(tupdesc);
	return tupdesc;
}

/*
 * CreateStandaloneExprContext, with a smaller memory context for the row. A
 * request creates one, and its first block is 1 kB instead of 8 kB.
 */
static ExprContext *
YbCreateRowExprContext(void)
{
	ExprContext *econtext = makeNode(ExprContext);

	econtext->ecxt_per_query_memory = CurrentMemoryContext;
	econtext->ecxt_per_tuple_memory =
		AllocSetContextCreate(CurrentMemoryContext, "ExprContext",
							  ALLOCSET_SMALL_SIZES);
	econtext->caseValue_isNull = true;
	econtext->domainValue_isNull = true;
	return econtext;
}

YbgStatus
YbgCompileQual(YbgPreparedExpr *exprs, int nexprs, int32_t natts,
			   const uint32_t *typids, YbgCompiledQual *qual,
			   uint64_t **values, bool **nulls, YbgMemoryContext *row_memory)
{
	PG_SETUP_ERROR_REPORTING();

	static pthread_once_t init_once = PTHREAD_ONCE_INIT;
	YbCompileContext row = {natts, typids};
	bool		compilable;

	*qual = NULL;
	pthread_once(&init_once, YbInitCompiledExprs);
	compilable = compiled_exprs_ready;
	for (int i = 0; i < nexprs && compilable; i++)
		compilable = !YbNotCompilableWalker((Node *) exprs[i], &row);

	if (compilable)
	{
		YbgCompiledQual result = palloc0(sizeof(struct YbgCompiledQualData));
		List	   *clauses = NIL;

		for (int i = 0; i < nexprs; i++)
			clauses = lappend(clauses, exprs[i]);

		/*
		 * The caller writes every value directly. So the slot always holds a
		 * full row, and it never has to fetch attributes.
		 */
		result->slot = MakeSingleTupleTableSlot(YbCreateRowTupleDesc(natts,
																	 typids),
												&TTSOpsVirtual);
		ExecStoreVirtualTuple(result->slot);
		result->econtext = YbCreateRowExprContext();
		result->econtext->ecxt_scantuple = result->slot;
		result->qual = ExecInitQual(clauses, NULL);

		*qual = result;
		*values = (uint64_t *) result->slot->tts_values;
		*nulls = result->slot->tts_isnull;
		*row_memory = result->econtext->ecxt_per_tuple_memory;
	}
	PG_STATUS_OK();
}

YbgStatus
YbgEvalCompiledQual(YbgCompiledQual qual, bool *result)
{
	PG_SETUP_ERROR_REPORTING();
	*result = ExecQualAndReset(qual->qual, qual->econtext);
	PG_STATUS_OK();
}

/* YB_TODO(Deepthi@yugabyte)
 * - Postgres 13 has added some new types. Need to update this function accordingly.
 * - It'd be best if you use the table "static const YbcPgTypeEntity YbTypeEntityTable[]". Just
 *   as the attributes that you need, such as (elmlen, elmbyval, ...), and fill the table with
 *   their values. That way, when upgrading we don't have to seek for location of datatypes every
 *   where and update the info.
 */
YbgStatus
YbgSplitArrayDatum(uint64_t datum,
				   const int type,
				   uint64_t **result_datum_array,
				   int *const nelems)
{
	PG_SETUP_ERROR_REPORTING();
	ArrayType  *arr = DatumGetArrayTypeP((Datum) datum);

	if (ARR_NDIM(arr) != 1 || ARR_HASNULL(arr) || ARR_ELEMTYPE(arr) != type)
		return YbgStatusCreateError("Type of given datum array does not match the given type",
									__FILE__, __LINE__);

	int16_t		elmlen;
	bool		elmbyval;
	char		elmalign;

	/*
	 * Ideally this information should come from pg_type or from caller instead of hardcoding
	 * here. However this could be okay as PG also has this harcoded in few places.
	 */
	if (!YbTypeDetails(type, &elmlen, &elmbyval, &elmalign))
	{
		return YbgStatusCreateError("Only Text type supported for split of datum of array types",
									__FILE__, __LINE__);
	}
	deconstruct_array(arr, type, elmlen, elmbyval, elmalign,
					  (Datum **) result_datum_array, NULL /* nullsp */ , nelems);
	PG_STATUS_OK();
}

/* ----------------------------------------------------------------------------- */
/*  Relation sampling */
/* ----------------------------------------------------------------------------- */

struct YbgReservoirStateData
{
	ReservoirStateData rs;
};

YbgStatus
YbgSamplerCreate(double rstate_w, uint64_t randstate_s0, uint64_t randstate_s1, YbgReservoirState *yb_rs)
{
	PG_SETUP_ERROR_REPORTING();
	YbgReservoirState rstate = (YbgReservoirState) palloc0(sizeof(struct YbgReservoirStateData));

	rstate->rs.W = rstate_w;
	rstate->rs.randstate.s0 = randstate_s0;
	rstate->rs.randstate.s1 = randstate_s1;
	*yb_rs = rstate;
	PG_STATUS_OK();
}

YbgStatus
YbgSamplerGetState(YbgReservoirState yb_rs, double *rstate_w, uint64_t *randstate_s0, uint64_t *randstate_s1)
{
	PG_SETUP_ERROR_REPORTING();
	*rstate_w = yb_rs->rs.W;
	*randstate_s0 = yb_rs->rs.randstate.s0;
	*randstate_s1 = yb_rs->rs.randstate.s1;
	PG_STATUS_OK();
}

YbgStatus
YbgSamplerRandomFract(YbgReservoirState yb_rs, double *value)
{
	PG_SETUP_ERROR_REPORTING();
	ReservoirState rs = &yb_rs->rs;

	*value = sampler_random_fract(&rs->randstate);
	PG_STATUS_OK();
}

YbgStatus
YbgReservoirGetNextS(YbgReservoirState yb_rs, double t, int n, double *s)
{
	PG_SETUP_ERROR_REPORTING();
	*s = reservoir_get_next_S(&yb_rs->rs, t, n);
	PG_STATUS_OK();
}

char *
DecodeDatum(char const *fn_name, uintptr_t datum)
{
	FmgrInfo   *finfo;

	finfo = palloc0(sizeof(FmgrInfo));
	Oid			id = fmgr_internal_function(fn_name);

	fmgr_info(id, finfo);
	char	   *tmp = OutputFunctionCall(finfo, (uintptr_t) datum);

	return tmp;
}

char *
DecodeTZDatum(char const *fn_name, uintptr_t datum, const char *timezone, bool from_YB)
{
	FmgrInfo   *finfo;

	finfo = palloc0(sizeof(FmgrInfo));
	Oid			id = fmgr_internal_function(fn_name);

	fmgr_info(id, finfo);

	YbDatumDecodeOptions decodeOptions;

	decodeOptions.timezone = timezone;
	decodeOptions.from_YB = from_YB;
	decodeOptions.range_datum_decode_options = NULL;
	return DatumGetCString(FunctionCall2(finfo, (uintptr_t) datum,
										 PointerGetDatum(&decodeOptions)));
}

char *
DecodeArrayDatum(char const *arr_fn_name, uintptr_t datum,
				 int16_t elem_len, bool elem_by_val, char elem_align, char elem_delim, bool from_YB,
				 char const *fn_name, const char *timezone, char option)
{
	FmgrInfo   *arr_finfo;

	arr_finfo = palloc0(sizeof(FmgrInfo));
	Oid			arr_id = fmgr_internal_function(arr_fn_name);

	fmgr_info(arr_id, arr_finfo);

	FmgrInfo   *elem_finfo;

	elem_finfo = palloc0(sizeof(FmgrInfo));
	Oid			elem_id = fmgr_internal_function(fn_name);

	fmgr_info(elem_id, elem_finfo);

	YbDatumDecodeOptions decodeOptions;

	decodeOptions.is_array = true;
	decodeOptions.elem_by_val = elem_by_val;
	decodeOptions.from_YB = from_YB;
	decodeOptions.elem_align = elem_align;
	decodeOptions.elem_delim = elem_delim;
	decodeOptions.option = option;
	decodeOptions.elem_len = elem_len;
	/* decodeOptions.datum = datum; */
	decodeOptions.elem_finfo = elem_finfo;
	decodeOptions.timezone = timezone;
	decodeOptions.range_datum_decode_options = NULL;

	char	   *tmp = DatumGetCString(FunctionCall2(arr_finfo, (uintptr_t) datum,
													PointerGetDatum(&decodeOptions)));

	return tmp;
}

char *
DecodeRangeDatum(char const *range_fn_name, uintptr_t datum,
				 int16_t elem_len, bool elem_by_val, char elem_align, char option, bool from_YB,
				 char const *elem_fn_name, int range_type, const char *timezone)
{
	FmgrInfo   *range_finfo;

	range_finfo = palloc0(sizeof(FmgrInfo));
	Oid			range_id = fmgr_internal_function(range_fn_name);

	fmgr_info(range_id, range_finfo);

	FmgrInfo   *elem_finfo;

	elem_finfo = palloc0(sizeof(FmgrInfo));
	Oid			elem_id = fmgr_internal_function(elem_fn_name);

	fmgr_info(elem_id, elem_finfo);

	YbDatumDecodeOptions decodeOptions;

	decodeOptions.is_array = false;
	decodeOptions.elem_by_val = elem_by_val;
	decodeOptions.from_YB = from_YB;
	decodeOptions.elem_align = elem_align;
	decodeOptions.option = option;
	decodeOptions.elem_len = elem_len;
	decodeOptions.range_type = range_type;
	/* decodeOptions.datum = datum; */
	decodeOptions.elem_finfo = elem_finfo;
	decodeOptions.timezone = timezone;
	decodeOptions.range_datum_decode_options = NULL;

	char	   *tmp = DatumGetCString(FunctionCall2(range_finfo, (uintptr_t) datum,
													PointerGetDatum(&decodeOptions)));

	return tmp;
}

char *
DecodeRangeArrayDatum(char const *arr_fn_name, uintptr_t datum,
					  int16_t elem_len, int16_t range_len, bool elem_by_val, bool range_by_val,
					  char elem_align, char range_align, char elem_delim, char option, char range_option,
					  bool from_YB, char const *elem_fn_name, char const *range_fn_name, int range_type,
					  const char *timezone)
{
	FmgrInfo   *arr_finfo;

	arr_finfo = palloc0(sizeof(FmgrInfo));
	Oid			arr_id = fmgr_internal_function(arr_fn_name);

	fmgr_info(arr_id, arr_finfo);

	FmgrInfo   *range_finfo;

	range_finfo = palloc0(sizeof(FmgrInfo));
	Oid			range_id = fmgr_internal_function(range_fn_name);

	fmgr_info(range_id, range_finfo);

	FmgrInfo   *elem_finfo;

	elem_finfo = palloc0(sizeof(FmgrInfo));
	Oid			elem_id = fmgr_internal_function(elem_fn_name);

	fmgr_info(elem_id, elem_finfo);

	YbDatumDecodeOptions range_decodeOptions;

	range_decodeOptions.is_array = false;
	range_decodeOptions.elem_by_val = range_by_val;
	range_decodeOptions.from_YB = from_YB;
	range_decodeOptions.elem_align = range_align;
	range_decodeOptions.option = range_option;
	range_decodeOptions.elem_len = range_len;
	range_decodeOptions.range_type = range_type;
	range_decodeOptions.elem_finfo = range_finfo;
	range_decodeOptions.timezone = timezone;
	range_decodeOptions.range_datum_decode_options = NULL;

	YbDatumDecodeOptions arr_decodeOptions;

	arr_decodeOptions.is_array = true;
	arr_decodeOptions.elem_by_val = elem_by_val;
	arr_decodeOptions.from_YB = from_YB;
	arr_decodeOptions.elem_align = elem_align;
	arr_decodeOptions.elem_delim = elem_delim;
	arr_decodeOptions.option = option;
	arr_decodeOptions.elem_len = elem_len;
	arr_decodeOptions.elem_finfo = elem_finfo;
	arr_decodeOptions.timezone = timezone;
	arr_decodeOptions.range_datum_decode_options = &range_decodeOptions;

	char	   *tmp = DatumGetCString(FunctionCall2(arr_finfo, (uintptr_t) datum,
													PointerGetDatum(&arr_decodeOptions)));

	return tmp;
}

char *
DecodeRecordDatum(uintptr_t datum, void *attrs, size_t natts)
{
	HeapTupleHeader rec = DatumGetHeapTupleHeader(datum);
	TupleDesc	tupdesc = CreateTupleDesc(natts, attrs);

	return DatumGetCString(YbRecordOut(rec, tupdesc));
}

uint32_t
GetRecordTypeId(uintptr_t datum)
{
	HeapTupleHeader rec = DatumGetHeapTupleHeader(datum);

	return HeapTupleHeaderGetTypeId(rec);
}

uintptr_t
HeapFormTuple(void *attrs, size_t natts, uintptr_t *values, bool *nulls)
{
	TupleDesc	tupdesc = CreateTupleDesc(natts, attrs);

	PG_RETURN_HEAPTUPLEHEADER(heap_form_tuple(tupdesc, (const Datum *) values, nulls)->t_data);
}

void
HeapDeformTuple(uintptr_t datum, void *attrs, size_t natts, uintptr_t *values,
				bool *nulls)
{
	HeapTupleHeader rec = DatumGetHeapTupleHeader(datum);
	HeapTupleData tuple;

	tuple.t_len = HeapTupleHeaderGetDatumLength(rec);
	ItemPointerSetInvalid(&(tuple.t_self));
	tuple.t_tableOid = InvalidOid;
	tuple.t_data = rec;
	TupleDesc	tupdesc = CreateTupleDesc(natts, attrs);

	/* Break down the tuple into fields */
	heap_deform_tuple(&tuple, tupdesc, (Datum *) values, nulls);
}

int
YbgGetPgVersion()
{
	return PG_MAJORVERSION_NUM;
}

YbgStatus
YbgLoadIdent(const char *ident_file_path, YbgMemoryContext ident_context)
{
	PG_SETUP_ERROR_REPORTING();
	IdentFileName = pstrdup(ident_file_path);
	if (!load_ident(ident_context, NULL /* yb_validate_conf_file */ ))
		return YbgStatusCreateError("Failed to load ident file",
									__FILE__, __LINE__);
	PG_STATUS_OK();
}

YbgStatus
YbgCheckUsermap(const char *usermap_name, const char *pg_role,
				const char *auth_user, bool case_insensitive,
				bool *matched)
{
	PG_SETUP_ERROR_REPORTING();
	*matched = check_usermap(usermap_name, pg_role, auth_user,
							 case_insensitive) == STATUS_OK;
	PG_STATUS_OK();
}

/*
 * A process outside a backend never runs InitializeGUCOptions(), so the array
 * find_option() searches is unbuilt.  Build it once: build_guc_variables()
 * replaces that global on each call.  pthread_once so this does not depend on
 * the caller's locking.
 */
static void
YbEnsureGucVariablesBuilt(void)
{
	static pthread_once_t guc_variables_built = PTHREAD_ONCE_INIT;

	pthread_once(&guc_variables_built, &build_guc_variables);
}

/*
 * Resolve a raw GUC value the way the postmaster would: base units for GUC_UNIT_*
 * integers, "on"/"off" for booleans, canonical names for enums.  Validated, never
 * assigned.  A NULL value returns the setting's compiled-in default.
 *
 * *canonical is allocated in the current memory context, which the caller owns.
 */
YbgStatus
YbgResolveGucValue(const char *name, const char *value, const char **canonical)
{
	PG_SETUP_ERROR_REPORTING();

	YbEnsureGucVariablesBuilt();
	*canonical = YbResolveGucValue(name, value);
	PG_STATUS_OK();
}

/*
 * Return, for each of the nnames settings in names, the last value assigned to it by
 * config_file - or NULL where nothing assigns it.  values must hold nnames entries.
 *
 * Values are raw file text; pass one to YbgResolveGucValue for what PG resolves it to.
 * The path must be absolute: a relative one needs DataDir, unset outside a backend.
 * A file that cannot be read, does not parse, or names an unknown parameter fails the
 * call rather than returning partial values, as a PostgreSQL reload applies nothing then.
 *
 * The returned strings are allocated in the current memory context, which the caller owns.
 *
 * Not thread-safe: guc-file.l keeps its scanner state in process-wide globals.  Callers
 * must serialize; conn mgr does so under YsqlConnMgrSupervisor's mtx_.
 */
YbgStatus
YbGetConfigFileValues(const char *config_file, const char **names, int nnames,
					   const char **values)
{
	ConfigVariable *head = NULL;
	ConfigVariable *tail = NULL;
	ConfigVariable *item;
	bool		parsed;
	int			i;

	PG_SETUP_ERROR_REPORTING();

	for (i = 0; i < nnames; i++)
		values[i] = NULL;

	/* A relative path resolves against DataDir, which a tserver never sets. */
	if (!is_absolute_path(config_file))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("configuration file path must be absolute: \"%s\"",
						config_file)));

	/*
	 * LOG, not ERROR: throwing from inside the parser skips the free of its
	 * malloc'd flex buffer.  It returns false instead, raised below.
	 */
	parsed = ParseConfigFile(config_file, true /* strict */ ,
							 NULL /* calling_file */ , 0 /* calling_lineno */ ,
							 0 /* depth */ , LOG, &head, &tail);

	/*
	 * The parser logged each problem already.  Fail rather than return partial
	 * values.
	 */
	if (!parsed)
	{
		FreeConfigVariables(head);
		ereport(ERROR,
				(errcode(ERRCODE_CONFIG_FILE_ERROR),
				 errmsg("configuration file \"%s\" contains errors",
						config_file)));
	}

	YbEnsureGucVariablesBuilt();

	/* File order, so the last assignment wins.  A named entry always has a value. */
	for (item = head; item != NULL; item = item->next)
	{
		if (item->ignore)
			continue;
		/* The entries are palloc'd, so the caller's memory context frees them. */
		if (!YbIsValidConfigFileName(item->name))
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_OBJECT),
					 errmsg("unrecognized configuration parameter \"%s\" in file \"%s\" line %d",
							item->name, item->filename, item->sourceline)));

		for (i = 0; i < nnames; i++)
		{
			if (pg_strcasecmp(item->name, names[i]) == 0)
			{
				values[i] = pstrdup(item->value);
				break;
			}
		}
	}

	FreeConfigVariables(head);

	PG_STATUS_OK();
}
