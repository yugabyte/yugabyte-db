/*-------------------------------------------------------------------------
 *
 * nodeYbBatchedNestLoop.c
 *	  Implementation of Yugabyte's batched nested loop join.
 *
 * Portions Copyright (c) 1996-2018, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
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
 * src/postgres/src/backend/executor/nodeYbBatchedNestLoop.c
 *
 *-------------------------------------------------------------------------
 */
/*
 *	 INTERFACE ROUTINES
 *		ExecYbBatchedNestLoop	 - process a YbBatchedNestLoop join of two plans
 *		ExecInitYbBatchedNestLoop - initialize the join
 *		ExecEndYbBatchedNestLoop  - shut down the join
 */

#include "postgres.h"

#include <math.h>

#include "access/nbtree.h"
#include "access/relation.h"
#include "catalog/pg_collation.h"
#include "executor/execdebug.h"
#include "executor/executor.h"
#include "executor/instrument.h"
#include "executor/nodeYbBatchedNestloop.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/sortsupport.h"
#include "utils/tuplesort.h"

bool		yb_bnl_enable_hashing = true;

/* Methods to help keep track of outer tuple batches */
static bool CreateBatch(YbBatchedNestLoopState *bnlstate, ExprContext *econtext);
static int	GetMaxBatchSize(YbBatchedNestLoop *plan);
static int	GetCurrentBatchSize(YbBatchedNestLoopState *bnlstate);

/* Local join methods that use the sorted array batching strategy */
static void InitSortedArray(YbBatchedNestLoopState *bnlstate);
static bool FlushTupleSortedArray(YbBatchedNestLoopState *bnlstate,
								  ExprContext *econtext);
static bool GetNewOuterTupleSortedArray(YbBatchedNestLoopState *bnlstate,
										ExprContext *econtext);
static void ResetBatchSortedArray(YbBatchedNestLoopState *bnlstate,
								  ExprContext *econtext);
static void RegisterOuterMatchSortedArray(YbBatchedNestLoopState *bnlstate,
										  ExprContext *econtext);
static bool AddTupleToOuterBatchSortedArray(YbBatchedNestLoopState *bnlstate,
											TupleTableSlot *slot);
static void FreeBatchSortedArray(YbBatchedNestLoopState *bnlstate);
static void EndSortedArray(YbBatchedNestLoopState *bnlstate);

/* Local join methods that use the hash table batching strategy */
static bool FlushTupleHash(YbBatchedNestLoopState *bnlstate, ExprContext *econtext);
static bool GetNewOuterTupleHash(YbBatchedNestLoopState *bnlstate, ExprContext *econtext);
static void ResetBatchHash(YbBatchedNestLoopState *bnlstate, ExprContext *econtext);
static void RegisterOuterMatchHash(YbBatchedNestLoopState *bnlstate,
								   ExprContext *econtext);
static bool AddTupleToOuterBatchHash(YbBatchedNestLoopState *bnlstate,
									 TupleTableSlot *slot);
static void FreeBatchHash(YbBatchedNestLoopState *bnlstate);
static void EndHash(YbBatchedNestLoopState *bnlstate);
static TupleTableSlot *ProcessSorting(YbBatchedNestLoopState *bnlstate);
static void EndSorting(YbBatchedNestLoopState *bnlstate);

static bool PutSorting(YbBatchedNestLoopState *bnlstate, TupleTableSlot *slot);

/* Wrappers for invoking local join methods with the correct strategy */
#define REGISTER_LOCAL_JOIN_FN(fn, strategy) bnlstate->fn##Impl = &fn##strategy
#define LOCAL_JOIN_FN(fn, node, ...) (*node->fn##Impl)(node, ## __VA_ARGS__)


/* ----------------------------------------------------------------
 *		ExecYbBatchedNestLoop(node)
 *
 *		Returns the tuple joined from inner and outer tuples which
 *		satisfies the qualification clause.
 *
 *		This performs the operations of nodenestloop.c in a batched fashion.
 *
 *		In order to execute in batched mode, we use a state here to denote
 *		the status of our current batch of outer tuples. The various states and
 *		overall workflow are outlined as follows:
 *
 *		- BNL_INIT:	   The current tuple batch is invalid and we must create a
 *						fresh batch and then transition to BNL_NEWINNER.
 *
 *		- BNL_NEWINNER: We need a new inner tuple. This can occur as a result of
 *						the outer tuple batch being freshly populated or the
 *						previous inner tuple running out of matches in the
 *						current outer tuple batch. We transition to BNL_MATCHING
 *						from here if new inner tuples are found or BNL_FLUSHING
 *						if else.
 *
 *		- BNL_MATCHING: The current tuple batch is valid and we have a valid
 *						inner tuple that we can match with outer tuples
 *						from the current batch. Once an inner tuple runs
 *						out of outer tuples in the current batch to match with,
 *						we go back to BNL_NEWINNER to retrieve a new inner
 *						tuple.
 *
 *		- BNL_FLUSHING: The current tuple batch is valid and we have run out of
 *						matching inner tuples. If this is an outer/anti join, we
 *						are iterating over tuples that have not been matched
 *						with any inner tuple. Once we run out of unmatched outer
 *						tuples here, we invalidate the current batch by
 *						transitioning to BNL_INIT.
 *
 * ----------------------------------------------------------------
 */
static TupleTableSlot *
ExecYbBatchedNestLoop(PlanState *pstate)
{
	YbBatchedNestLoopState *bnlstate = castNode(YbBatchedNestLoopState, pstate);
	YbBatchedNestLoop *batchnl;
	PlanState  *innerPlan;
	TupleTableSlot *innerTupleSlot;
	ExprState  *joinqual;
	ExprState  *otherqual;
	ExprContext *econtext;
	uint64_t	max_size;

	CHECK_FOR_INTERRUPTS();

	/*
	 * get information from the node
	 */
	elog(DEBUG2, "getting info from node");

	batchnl = (YbBatchedNestLoop *) bnlstate->js.ps.plan;
	joinqual = bnlstate->js.joinqual;
	otherqual = bnlstate->js.ps.qual;
	econtext = bnlstate->js.ps.ps_ExprContext;
	innerPlan = innerPlanState(bnlstate);

	/*
	 * Reset per-tuple memory context to free any expression evaluation
	 * storage allocated in the previous tuple cycle.
	 */
	ResetExprContext(econtext);
	/*
	 * Ok, everything is setup for the join so now loop until we return a
	 * qualifying join tuple.
	 */
	elog(DEBUG2, "entering main loop");

	max_size = GetMaxBatchSize(batchnl);
	bnlstate->batch_size = max_size;

	if (pstate->state->yb_exec_params.plan_limit > 0)
	{
		uint64_t	first_size = batchnl->first_batch_size;

		/*
		 * Trim the first batch to the size the planner priced.  Without one
		 * (the LIMIT was not known at plan time) trim to the rows the LIMIT
		 * needs, as if each outer row produced one output row.
		 */
		if (first_size == 0)
			first_size = Min(pstate->state->yb_exec_params.plan_limit, max_size);
		if (first_size > 0 && first_size < max_size)
		{
			if (!bnlstate->is_first_batch_done)
			{
				bnlstate->batch_size = first_size;
				bnlstate->first_batch_size = first_size;
			}

			pstate->state->yb_exec_params.plan_limit = GetCurrentBatchSize(bnlstate);
		}
	}

	Assert(bnlstate->batch_size > 0);

	for (;;)
	{
		/*
		 * We process the current batch and populate econtext->ecxt_outertuple
		 * according to the operations listed in the batching comments of this
		 * method.
		 */
		switch (bnlstate->bnl_currentstatus)
		{
			case BNL_INIT:
				if (batchnl->numSortCols > 0)
				{
					TupleTableSlot *result = ProcessSorting(bnlstate);

					if (result)
						return result;
				}

				if (CreateBatch(bnlstate, econtext))
				{
					/* Transition */
					bnlstate->is_first_batch_done = true;
					bnlstate->batch_size = GetMaxBatchSize(batchnl);
					bnlstate->bnl_currentstatus = BNL_NEWINNER;
				}
				else
					return NULL;

				/*
				 * now rescan the inner plan
				 */
				elog(DEBUG2, "rescanning inner plan");
				ExecReScan(innerPlan);

				yb_switch_fallthrough();
			case BNL_NEWINNER:
				/*
				 * we have an outerTuple batch, try to get the next inner tuple.
				 */
				elog(DEBUG2, "getting new inner tuple");

				innerTupleSlot = ExecProcNode(innerPlan);
				econtext->ecxt_innertuple = innerTupleSlot;

				LOCAL_JOIN_FN(ResetBatch, bnlstate, econtext);

				if (TupIsNull(innerTupleSlot))
				{
					/* No more inner tuples: transition */
					bnlstate->bnl_currentstatus = BNL_FLUSHING;
					continue;
				}

				bnlstate->bnl_currentstatus = BNL_MATCHING;

				yb_switch_fallthrough();
			case BNL_MATCHING:
				Assert(!TupIsNull(econtext->ecxt_innertuple));

				if (!LOCAL_JOIN_FN(GetNewOuterTuple, bnlstate, econtext))
				{
					bnlstate->bnl_currentstatus = BNL_NEWINNER;
					continue;
				}
				break;
			case BNL_FLUSHING:
				if (batchnl->nl.join.jointype == JOIN_INNER ||
					batchnl->nl.join.jointype == JOIN_SEMI)
				{
					/* This state is not applicable here: transition */
					bnlstate->bnl_currentstatus = BNL_INIT;
					continue;
				}

				if (!LOCAL_JOIN_FN(FlushTuple, bnlstate, econtext))
				{
					/* tuplestate should be clean */
					bnlstate->bnl_currentstatus = BNL_INIT;
					continue;
				}

				break;
			default:
				Assert(false);
		}

		Assert(!TupIsNull(econtext->ecxt_outertuple));

		innerTupleSlot = econtext->ecxt_innertuple;

		if (bnlstate->bnl_currentstatus == BNL_FLUSHING)
		{
			elog(DEBUG2, "no inner tuple, need new outer tuple");

			Assert(bnlstate->js.jointype == JOIN_LEFT ||
				   bnlstate->js.jointype == JOIN_ANTI);
			/*
			 * We are doing an outer join and there were no join matches
			 * for this outer tuple.  Generate a fake join tuple with
			 * nulls for the inner tuple, and return it if it passes the
			 * non-join quals.
			 */
			econtext->ecxt_innertuple = bnlstate->nl_NullInnerTupleSlot;

			elog(DEBUG2, "testing qualification for outer-join tuple");

			if (otherqual == NULL || ExecQual(otherqual, econtext))
			{
				/*
				 * qualification was satisfied so we project and return
				 * the slot containing the result tuple using
				 * ExecProject().
				 */
				elog(DEBUG2, "qualification succeeded, projecting tuple");
				TupleTableSlot *slot = ExecProject(bnlstate->js.ps.ps_ProjInfo);

				if (PutSorting(bnlstate, slot))
					continue;

				return slot;
			}
			else
				InstrCountFiltered2(bnlstate, 1);

			/*
			 * Otherwise just return to top of loop for a new outer tuple.
			 */
			continue;
		}

		/*
		 * at this point we have a new pair of inner and outer tuples so we
		 * test the inner and outer tuples to see if they satisfy the node's
		 * qualification.
		 *
		 * Only the joinquals determine MatchedOuter status, but all quals
		 * must pass to actually return the tuple.
		 */
		elog(DEBUG2, "testing qualification");

		if (ExecQual(joinqual, econtext))
		{
			LOCAL_JOIN_FN(RegisterOuterMatch, bnlstate, econtext);
			/* In an antijoin, we never return a matched tuple */

			if (bnlstate->js.jointype == JOIN_ANTI)
			{
				/*
				 * This outer tuple has been matched so never think about
				 * this outer tuple again.
				 */
				continue;		/* return to top of loop */
			}

			if (otherqual == NULL || ExecQual(otherqual, econtext))
			{
				/*
				 * qualification was satisfied so we project and return the
				 * slot containing the result tuple using ExecProject().
				 */
				elog(DEBUG2, "qualification succeeded, projecting tuple");

				TupleTableSlot *slot = ExecProject(bnlstate->js.ps.ps_ProjInfo);

				if (PutSorting(bnlstate, slot))
					continue;

				return slot;
			}
			else
				InstrCountFiltered2(bnlstate, 1);
		}
		else
			InstrCountFiltered1(bnlstate, 1);

		/*
		 * Tuple fails qual, so free per-tuple memory and try again.
		 */
		ResetExprContext(econtext);

		elog(DEBUG2, "qualification failed, looping");
	}
}

static void
EndSorting(YbBatchedNestLoopState *bnlstate)
{
	if (((YbBatchedNestLoop *) bnlstate->js.ps.plan)->numSortCols == 0)
		return;

	Tuplesortstate *sorter = bnlstate->bnl_tuple_sort;

	bnlstate->bnl_is_sorted = false;
	if (sorter)
	{
		tuplesort_end(sorter);
		bnlstate->bnl_tuple_sort = NULL;
	}
}

static bool
PutSorting(YbBatchedNestLoopState *bnlstate, TupleTableSlot *slot)
{
	if (bnlstate->bnl_tuple_sort)
	{
		tuplesort_puttupleslot(bnlstate->bnl_tuple_sort, (slot));
		return true;
	}
	return false;
}

/*
 * If we are running a sorted BNL, this method encapsulates sorting-related
 * logic. If the sorter has tuples left to be returned, each invocation of this
 * method flushes a tuple by returning it in sorted order. Else, it frees any
 * previously-held sorting resources and starts anew.
 */
static TupleTableSlot *
ProcessSorting(YbBatchedNestLoopState *bnlstate)
{
	TupleTableSlot *result_slot = bnlstate->js.ps.ps_ResultTupleSlot;
	Tuplesortstate *sorter = bnlstate->bnl_tuple_sort;
	YbBatchedNestLoop *batchnl_plan = (YbBatchedNestLoop *) bnlstate->js.ps.plan;

	if (batchnl_plan->numSortCols == 0)
		return NULL;

	if (sorter)
	{
		if (!bnlstate->bnl_is_sorted)
			tuplesort_performsort(sorter);

		bnlstate->bnl_is_sorted = true;

		/* Flush sorter. */
		bool		result = tuplesort_gettupleslot(sorter, true, false, result_slot,
													NULL);

		Assert(!result || !TTS_EMPTY(result_slot));
		if (result)
			return result_slot;

		/* Done flushing sorter, make new tuples now. */
		EndSorting(bnlstate);
	}

	if (!bnlstate->bnl_tuple_sort)
	{
		TupleDesc	result_desc = result_slot->tts_tupleDescriptor;
		int			sortopt = TUPLESORT_NONE;

		/*
		 * tuplesort_set_bound requires TUPLESORT_ALLOWBOUNDED. An unbounded
		 * sort gets a cheaper tuple context, so only ask for it when a bound
		 * is set.
		 */
		if (bnlstate->bound)
			sortopt |= TUPLESORT_ALLOWBOUNDED;

		sorter = tuplesort_begin_heap(result_desc,
									  batchnl_plan->numSortCols,
									  batchnl_plan->sortColIdx,
									  batchnl_plan->sortOperators,
									  batchnl_plan->collations,
									  batchnl_plan->nullsFirst,
									  work_mem,
									  NULL,
									  sortopt);

		if (bnlstate->bound)
			tuplesort_set_bound(sorter, bnlstate->bound);

		bnlstate->bnl_tuple_sort = sorter;
	}
	return NULL;
}

/*
 * Whether the hash batching strategy is used: hashing is enabled and at
 * least one join clause is hashable, as signified by num_hashClauseInfos.
 * Otherwise the sorted array strategy is used; EXPLAIN reports which
 * through this same test.
 */
bool
YbBnlUseHash(const YbBatchedNestLoop *plan)
{
	return yb_bnl_enable_hashing && plan->num_hashClauseInfos > 0;
}

/*
 * Initialize batch state for the hashing strategy.
 * Hashing strategy leverages a hash table to store the join keys of the outer
 * tuples participating in the batch. The hash table stores the keys only. The
 * original tuples are stored in separate lists.
 *
 * We use projections to extract the join keys from the outer and inner tuples.
 * Therefore the tuples we put into the hash table and the ones we use to lookup
 * the matches have the matching keys in the matching positions. However, the
 * column datatypes may be different. For that reason we build separate hash
 * and equality functions for the inner tuple lookup.
 */
static void
InitHash(YbBatchedNestLoopState *bnlstate)
{
	EState	   *estate = bnlstate->js.ps.state;
	YbBatchedNestLoop *plan = (YbBatchedNestLoop *) bnlstate->js.ps.plan;
	ExprContext *econtext = bnlstate->js.ps.ps_ExprContext;
	TupleDesc	innerDesc = innerPlanState(bnlstate)->ps_ResultTupleDesc;
	int			nkeys = plan->num_hashClauseInfos;

	Assert(YbBnlUseHash(plan));

	/* Outer tuple's join keys */
	List	   *outerKeytlist = NIL;
	/* Inner tuple's join keys */
	List	   *innerKeytlist = NIL;
	/* Column indexes of the join keys in the key tuples (sequential numbers) */
	AttrNumber *keyAttrs = palloc_array(AttrNumber, nkeys);
	/* Collations */
	Oid		   *collations = palloc_array(Oid, nkeys);
	/* Equality function for the hash table to compare outer key tuples */
	Oid		   *eqFuncOids = palloc_array(Oid, nkeys);
	/* Equality function to compare an inner key tuple to an outer key tuple */
	Oid		   *crossEqFuncOids = palloc_array(Oid, nkeys);
	/* Hash functions to hash an inner key tuple */
	FmgrInfo   *innerHashFunctions = palloc_array(FmgrInfo, nkeys);
	/* Hash functions to hash an outer key tuple */
	FmgrInfo   *outerHashFunctions = palloc_array(FmgrInfo, nkeys);

	YbBNLHashClauseInfo *current_hinfo = plan->hashClauseInfos;
	for (int i = 0; i < nkeys; i++)
	{
		Oid			outer_eq_oper;
		Oid			inner_hashfn;
		Oid			outer_hashfn;

		keyAttrs[i] = i + 1;
		/* Outer tuple's join key */
		Expr	   *outerExpr = current_hinfo->outerParamExpr;
		/* YB doesn't support collations with hash functions. */
		collations[i] = DEFAULT_COLLATION_OID;
		outerKeytlist = lappend(outerKeytlist,
								makeTargetEntry(outerExpr, i + 1, NULL, false));

		/* Inner tuple's join key: a column of the inner tuple or an expression */
		Expr	   *innerExpr;

		if (current_hinfo->innerHashExpr != NULL)
			innerExpr = current_hinfo->innerHashExpr;
		else
		{
			FormData_pg_attribute *attr =
				TupleDescAttr(innerDesc, current_hinfo->innerHashAttNo - 1);

			innerExpr = (Expr *) makeVar(INNER_VAR,
										 current_hinfo->innerHashAttNo,
										 attr->atttypid,
										 attr->atttypmod,
										 attr->attcollation,
										 0);
		}
		innerKeytlist = lappend(innerKeytlist,
								makeTargetEntry(innerExpr, i + 1, NULL, false));

		Assert(OidIsValid(current_hinfo->hashOp));
		/* Cross type equality function */
		crossEqFuncOids[i] = get_opcode(current_hinfo->hashOp);
		/* Hash table equality function */
		if (!get_compatible_hash_operators(current_hinfo->hashOp,
										   NULL, &outer_eq_oper))
			elog(ERROR, "could not find compatible hash operator for operator %u",
				 current_hinfo->hashOp);
		eqFuncOids[i] = get_opcode(outer_eq_oper);

		/* Hash functions for the inner and outer types */
		if (!get_op_hash_functions(current_hinfo->hashOp,
								   &inner_hashfn, &outer_hashfn))
			elog(ERROR, "could not find hash function for hash operator %u",
				 current_hinfo->hashOp);
		fmgr_info(inner_hashfn, &innerHashFunctions[i]);
		fmgr_info(outer_hashfn, &outerHashFunctions[i]);

		current_hinfo++;
	}
	/* Outer tuple projection */
	TupleDesc	outerKeyDesc = ExecTypeFromTL(outerKeytlist);
	TupleTableSlot *outerKeySlot =
		ExecInitExtraTupleSlot(estate, outerKeyDesc, &TTSOpsVirtual);
	bnlstate->outer_key_projection = ExecBuildProjectionInfo(outerKeytlist,
															 econtext,
															 outerKeySlot,
															 &bnlstate->js.ps,
															 NULL);

	/* Inner tuple projection */
	TupleDesc	innerKeyDesc = ExecTypeFromTL(innerKeytlist);
	TupleTableSlot *innerKeySlot =
		ExecInitExtraTupleSlot(estate, innerKeyDesc, &TTSOpsVirtual);
	bnlstate->inner_key_projection = ExecBuildProjectionInfo(innerKeytlist,
															 econtext,
															 innerKeySlot,
															 &bnlstate->js.ps,
															 NULL);

	bnlstate->inner_hash_fn =
		ExecBuildHash32FromAttrs(innerKeyDesc,
								 &TTSOpsVirtual,
								 innerHashFunctions,
								 collations,
								 nkeys,
								 keyAttrs,
								 &bnlstate->js.ps,
								 0);
	bnlstate->inner_lookup_fn =
		ExecBuildGroupingEqual(innerKeyDesc, outerKeyDesc,
							   &TTSOpsVirtual, &TTSOpsMinimalTuple,
							   nkeys,
							   keyAttrs,
							   crossEqFuncOids,
							   collations,
							   &bnlstate->js.ps);

	/* Per batch memory context for the hash table to work with */
	MemoryContext tablecxt = AllocSetContextCreate(CurrentMemoryContext,
												   "BNL_HASHTABLE",
												   ALLOCSET_DEFAULT_SIZES);

	bnlstate->hashtable =
		BuildTupleHashTable(&bnlstate->js.ps,
							outerKeyDesc,
							&TTSOpsVirtual,
							nkeys,
							keyAttrs,
							eqFuncOids,
							outerHashFunctions,
							collations,
							GetMaxBatchSize(plan),
							sizeof(YbNLBucketInfo),
							econtext->ecxt_per_query_memory,
							tablecxt,
							econtext->ecxt_per_tuple_memory,
							false);
	bnlstate->hashiterinit = false;
	bnlstate->current_hash_entry = NULL;
}

bool
FlushTupleHash(YbBatchedNestLoopState *bnlstate, ExprContext *econtext)
{
	/* Initialize hash iterator if not done so already */
	if (!bnlstate->hashiterinit)
	{
		InitTupleHashIterator(bnlstate->hashtable, &bnlstate->hashiter);
		bnlstate->hashiterinit = true;
		bnlstate->current_hash_entry = NULL;
	}

	/* Find the current/next bucket that we'll be using */
	TupleHashEntry entry = bnlstate->current_hash_entry;

	if (entry == NULL)
		entry = ScanTupleHashTable(bnlstate->hashtable, &bnlstate->hashiter);
	while (entry != NULL)
	{
		YbNLBucketInfo *binfo = (YbNLBucketInfo *)
			TupleHashEntryGetAdditional(bnlstate->hashtable, entry);

		while (binfo->current != NULL)
		{
			YbBucketTupleInfo *btinfo = lfirst(binfo->current);

			binfo->current = lnext(binfo->tuples, binfo->current);

			while (btinfo != NULL && !(btinfo->matched))
			{
				ExecStoreMinimalTuple(btinfo->tuple,
									  econtext->ecxt_outertuple,
									  false);
				bnlstate->current_hash_entry = entry;
				bnlstate->current_ht_tuple = btinfo;
				return true;
			}
		}
		entry = ScanTupleHashTable(bnlstate->hashtable, &bnlstate->hashiter);
	}
	TermTupleHashIterator(&bnlstate->hashiter);
	bnlstate->hashiterinit = false;
	bnlstate->current_hash_entry = NULL;
	bnlstate->current_ht_tuple = NULL;
	return false;
}

bool
GetNewOuterTupleHash(YbBatchedNestLoopState *bnlstate, ExprContext *econtext)
{
	TupleHashTable ht = bnlstate->hashtable;
	TupleTableSlot *keySlot = ExecProject(bnlstate->inner_key_projection);
	TupleHashEntry data = FindTupleHashEntry(ht,
											 keySlot,
											 bnlstate->inner_lookup_fn,
											 bnlstate->inner_hash_fn);

	/*
	 * The key projection and the hash functions allocate in the per-tuple
	 * memory, which the main loop does not reset when it moves to the next
	 * inner tuple without returning a row; release it now that the lookup is
	 * done.
	 */
	ResetExprContext(econtext);

	if (data == NULL)
	{
		/* Inner plan returned a tuple that doesn't match with anything. */
		InstrCountFiltered1(bnlstate, 1);
		return false;
	}

	YbNLBucketInfo *binfo = (YbNLBucketInfo *)
		TupleHashEntryGetAdditional(ht, data);

	while (binfo->current != NULL)
	{
		YbBucketTupleInfo *btinfo = lfirst(binfo->current);

		/* Change the bucket's state for the next invocation of this method */
		binfo->current = lnext(binfo->tuples, binfo->current);

		/*
		 * This has already been matched so no need to look at this again in a
		 * semijoin.
		 */
		if (bnlstate->js.single_match && btinfo->matched)
			continue;

		ExecStoreMinimalTuple(btinfo->tuple, econtext->ecxt_outertuple, false);

		bnlstate->current_ht_tuple = btinfo;

		Assert(data != NULL);
		return true;
	}

	/*
	 * There are no more matches for the current inner tuple so reset
	 * this bucket's state and return false.
	 */
	binfo->current = list_head(binfo->tuples);
	return false;
}

/*
 * Resets any iteration on this batch.
 */
void
ResetBatchHash(YbBatchedNestLoopState *bnlstate, ExprContext *econtext)
{
	if (bnlstate->hashiterinit)
	{
		bnlstate->hashiterinit = false;
		TermTupleHashIterator(&bnlstate->hashiterinit);
	}
	bnlstate->current_hash_entry = NULL;
	bnlstate->current_ht_tuple = NULL;
}

/*
 * Marks the current outer tuple as matched.
 * "Current outer tuple" refers to the outer tuple most recently returned by
 * GetNewOuterTupleHash.
 */
void
RegisterOuterMatchHash(YbBatchedNestLoopState *bnlstate, ExprContext *econtext)
{
	Assert(bnlstate->current_ht_tuple != NULL);
	bnlstate->current_ht_tuple->matched = true;
}

/*
 * Add the tuple in slot to the batch hash table in the appropriate bucket.
 */
bool
AddTupleToOuterBatchHash(YbBatchedNestLoopState *bnlstate,
						 TupleTableSlot *slot)
{
	TupleHashTable ht = bnlstate->hashtable;
	bool		isnew = false;

	Assert(!TupIsNull(slot));
	TupleTableSlot *keySlot = ExecProject(bnlstate->outer_key_projection);
	TupleHashEntry orig_data = LookupTupleHashEntry(ht, keySlot, &isnew, NULL);

	Assert(orig_data != NULL);
	Assert(orig_data->firstTuple != NULL);
	MemoryContext cxt = MemoryContextSwitchTo(ht->tuplescxt);
	MinimalTuple tuple = ExecCopySlotMinimalTuple(slot);
	YbNLBucketInfo *binfo = (YbNLBucketInfo *)
		TupleHashEntryGetAdditional(ht, orig_data);
	List	   *tl = binfo->tuples;
	YbBucketTupleInfo *tupinfo = palloc0(sizeof(YbBucketTupleInfo));

	tupinfo->tuple = tuple;
	tupinfo->matched = false;

	binfo->tuples = list_append_unique_ptr(tl, tupinfo);
	binfo->current = list_head(binfo->tuples);
	ExecStoreMinimalTuple(tuple, slot, false);
	MemoryContextSwitchTo(cxt);
	return true;
}

/*
 * Clean up hash state.
 */
void
FreeBatchHash(YbBatchedNestLoopState *bnlstate)
{
	Assert(bnlstate->hashtable != NULL);
	bnlstate->hashiterinit = false;
	ResetTupleHashTable(bnlstate->hashtable);
	bnlstate->current_hash_entry = NULL;
}

/*
 * Clean up and end hash state.
 */
void
EndHash(YbBatchedNestLoopState *bnlstate)
{
	(void) bnlstate;
	MemoryContextDelete(bnlstate->hashtable->tuplescxt);
	return;
}

/*
 * Sorted array batch strategy.
 *
 * Used when the hash strategy is not: hashing is disabled, or no join clause
 * is hashable.  The batch's outer tuples are copied into a per-batch memory
 * context and their entries are kept in an array.  Once the batch is full the
 * array is sorted by the outer sides of all the mergejoinable join clauses, so
 * that the outer tuples matching an inner tuple form a run of the array that
 * two binary searches find.  Every BNL has such a clause: the planner requires
 * the join filter to contain a mergejoinable batched equality.  Should none
 * qualify here, every inner tuple is matched against the whole batch, and the
 * join filter decides, as the tuplestore strategy this replaces used to.
 *
 * The clauses are strict and ANDed into the join qual, so an outer tuple with
 * a NULL key joins no inner tuple.  Such tuples stay out of the array and take
 * no IN list position.  Inner and semi joins drop them; outer and anti joins
 * set them aside and return them in the flush.
 *
 * The inner-scan parameters of the batch point into the copies, which stay
 * valid until the next batch, so they need no copies of their own (#39021).
 */

/* A mergejoinable join clause that orders the batch */
typedef struct YbBnlSortClause
{
	Expr	   *outerArg;		/* argument computed from the outer tuple */
	Expr	   *innerArg;		/* argument computed from the inner tuple */
	bool		outerIsLeft;	/* outerArg is the operator's left input */
	Oid			opfamily;		/* btree family of the equality operator */
	Oid			lefttype;		/* operator's declared input types */
	Oid			righttype;
	Oid			collation;		/* operator's input collation */
} YbBnlSortClause;

/* Execution state of a YbBnlSortClause */
typedef struct YbBnlSortKey
{
	ExprState  *outerKey;
	ExprState  *innerKey;
	bool		outerIsLeft;
	int16		outerKeyLen;
	bool		outerKeyByVal;
	SortSupportData sortSsup;	/* compares two outer keys */
	SortSupportData crossSsup;	/* compares an outer and an inner key */
} YbBnlSortKey;

typedef struct YbBnlBatchEntry
{
	Datum	   *keys;			/* outer keys, copied into the batch context;
								 * none is NULL */
	MinimalTuple tuple;			/* outer tuple, copied into the batch context */
	bool		matched;		/* joined with an inner tuple */
} YbBnlBatchEntry;

typedef struct YbBnlSortedArrayState
{
	MemoryContext batchcxt;		/* tuple and key copies; reset per batch */
	YbBnlBatchEntry *entries;	/* one per IN list position in use */
	int			nentries;
	bool		sorted;			/* entries sorted since the last insert */

	/* Outer tuples with a NULL key; always empty for inner and semi joins */
	MinimalTuple *nullTuples;
	int			nnullTuples;
	bool		dropNullKeys;	/* inner or semi join */

	int			nkeys;			/* 0 if no clause qualifies */
	YbBnlSortKey *sortKeys;
	Datum	   *outerKeys;		/* work arrays, nkeys long */
	Datum	   *innerKeys;

	/* Iteration over the current inner tuple's run, or the flush */
	bool		runStarted;
	int			cur;			/* next entry to consider */
	int			end;			/* one past the last entry of the run */
	int			last;			/* entry last returned */
} YbBnlSortedArrayState;

static bool
yb_bnl_contains_varno_walker(Node *node, int *varno)
{
	if (node == NULL)
		return false;
	if (IsA(node, Var))
		return ((Var *) node)->varno == *varno;
	return expression_tree_walker(node, yb_bnl_contains_varno_walker,
								  (void *) varno);
}

static bool
yb_bnl_contains_varno(Node *node, int varno)
{
	return yb_bnl_contains_varno_walker(node, &varno);
}

/*
 * Find the join clauses whose operator is a strict, mergejoinable equality
 * with one argument computed from the outer tuple only and the other from the
 * inner tuple only.  Equal keys under that operator compare equal in its
 * btree family, so outer tuples with other keys cannot satisfy the clause.
 * Returns a list of YbBnlSortClause.
 */
static List *
YbBnlFindSortClauses(List *joinqual)
{
	List	   *result = NIL;
	ListCell   *lc;

	foreach(lc, joinqual)
	{
		OpExpr	   *op = (OpExpr *) lfirst(lc);
		Node	   *left;
		Node	   *right;
		bool		outerIsLeft;
		ListCell   *flc;

		if (!IsA(op, OpExpr) || list_length(op->args) != 2)
			continue;

		left = linitial(op->args);
		right = lsecond(op->args);
		if (!yb_bnl_contains_varno(left, INNER_VAR) &&
			yb_bnl_contains_varno(right, INNER_VAR) &&
			!yb_bnl_contains_varno(right, OUTER_VAR))
			outerIsLeft = true;
		else if (!yb_bnl_contains_varno(right, INNER_VAR) &&
				 yb_bnl_contains_varno(left, INNER_VAR) &&
				 !yb_bnl_contains_varno(left, OUTER_VAR))
			outerIsLeft = false;
		else
			continue;

		if (!op_strict(op->opno) || contain_volatile_functions((Node *) op))
			continue;

		foreach(flc, get_mergejoin_opfamilies(op->opno))
		{
			Oid			opfamily = lfirst_oid(flc);
			int			strategy;
			Oid			lefttype;
			Oid			righttype;
			Oid			outertype;
			YbBnlSortClause *sc;

			get_op_opfamily_properties(op->opno, opfamily, false,
									   &strategy, &lefttype, &righttype);
			outertype = outerIsLeft ? lefttype : righttype;
			if (!OidIsValid(get_opfamily_member(opfamily, outertype, outertype,
												BTLessStrategyNumber)) ||
				!OidIsValid(get_opfamily_proc(opfamily, lefttype, righttype,
											  BTORDER_PROC)))
				continue;

			sc = palloc(sizeof(YbBnlSortClause));
			sc->outerArg = (Expr *) (outerIsLeft ? left : right);
			sc->innerArg = (Expr *) (outerIsLeft ? right : left);
			sc->outerIsLeft = outerIsLeft;
			sc->opfamily = opfamily;
			sc->lefttype = lefttype;
			sc->righttype = righttype;
			sc->collation = op->inputcollid;
			result = lappend(result, sc);
			break;
		}
	}
	return result;
}

/*
 * Whether the sorted array strategy has a clause to order the batch by.
 * EXPLAIN reports the strategy through this test.
 */
bool
YbBnlSortedArrayHasKey(const YbBatchedNestLoop *plan)
{
	return YbBnlFindSortClauses(plan->nl.join.joinqual) != NIL;
}

static void
InitSortedArray(YbBatchedNestLoopState *bnlstate)
{
	YbBatchedNestLoop *plan = (YbBatchedNestLoop *) bnlstate->js.ps.plan;
	YbBnlSortedArrayState *sa = palloc0(sizeof(YbBnlSortedArrayState));
	List	   *clauses = YbBnlFindSortClauses(plan->nl.join.joinqual);
	ListCell   *lc;

	sa->batchcxt = AllocSetContextCreate(CurrentMemoryContext,
										 "YbBatchedNestLoop batch",
										 ALLOCSET_DEFAULT_SIZES);
	sa->entries = palloc(GetMaxBatchSize(plan) * sizeof(YbBnlBatchEntry));
	sa->dropNullKeys = (bnlstate->js.jointype == JOIN_INNER ||
						bnlstate->js.jointype == JOIN_SEMI);
	if (!sa->dropNullKeys)
		sa->nullTuples = palloc(GetMaxBatchSize(plan) * sizeof(MinimalTuple));

	sa->nkeys = list_length(clauses);
	sa->sortKeys = palloc0(sa->nkeys * sizeof(YbBnlSortKey));
	sa->outerKeys = palloc(sa->nkeys * sizeof(Datum));
	sa->innerKeys = palloc(sa->nkeys * sizeof(Datum));

	foreach(lc, clauses)
	{
		YbBnlSortClause *sc = (YbBnlSortClause *) lfirst(lc);
		YbBnlSortKey *key = &sa->sortKeys[foreach_current_index(lc)];
		Oid			outertype = sc->outerIsLeft ? sc->lefttype : sc->righttype;

		key->outerIsLeft = sc->outerIsLeft;
		key->outerKey = ExecInitExpr(sc->outerArg, (PlanState *) bnlstate);
		key->innerKey = ExecInitExpr(sc->innerArg, (PlanState *) bnlstate);
		get_typlenbyval(exprType((Node *) sc->outerArg),
						&key->outerKeyLen, &key->outerKeyByVal);

		key->sortSsup.ssup_cxt = CurrentMemoryContext;
		key->sortSsup.ssup_collation = sc->collation;
		PrepareSortSupportFromOrderingOp(get_opfamily_member(sc->opfamily,
															 outertype,
															 outertype,
															 BTLessStrategyNumber),
										 &key->sortSsup);

		key->crossSsup.ssup_cxt = CurrentMemoryContext;
		key->crossSsup.ssup_collation = sc->collation;
		PrepareSortSupportComparisonShim(get_opfamily_proc(sc->opfamily,
														   sc->lefttype,
														   sc->righttype,
														   BTORDER_PROC),
										 &key->crossSsup);
	}

	bnlstate->bnl_sarray = sa;
}

static int
yb_bnl_entry_cmp(const void *a, const void *b, void *arg)
{
	const YbBnlBatchEntry *ea = (const YbBnlBatchEntry *) a;
	const YbBnlBatchEntry *eb = (const YbBnlBatchEntry *) b;
	YbBnlSortedArrayState *sa = (YbBnlSortedArrayState *) arg;

	for (int i = 0; i < sa->nkeys; i++)
	{
		int			result = ApplySortComparator(ea->keys[i], false,
												 eb->keys[i], false,
												 &sa->sortKeys[i].sortSsup);

		if (result != 0)
			return result;
	}
	return 0;
}

/* Compare an entry's keys with innerKeys */
static int
yb_bnl_cross_cmp(YbBnlSortedArrayState *sa, const YbBnlBatchEntry *entry)
{
	for (int i = 0; i < sa->nkeys; i++)
	{
		YbBnlSortKey *key = &sa->sortKeys[i];
		int			result;

		if (key->outerIsLeft)
			result = ApplySortComparator(entry->keys[i], false,
										 sa->innerKeys[i], false,
										 &key->crossSsup);
		else
		{
			result = ApplySortComparator(sa->innerKeys[i], false,
										 entry->keys[i], false,
										 &key->crossSsup);
			INVERT_COMPARE_RESULT(result);
		}
		if (result != 0)
			return result;
	}
	return 0;
}

/*
 * First entry at or after lo whose keys are greater than innerKeys, or greater
 * than or equal to them if !past_equal.
 */
static int
yb_bnl_bound(YbBnlSortedArrayState *sa, int lo, bool past_equal)
{
	int			hi = sa->nentries;

	while (lo < hi)
	{
		int			mid = lo + (hi - lo) / 2;
		int			cmp = yb_bnl_cross_cmp(sa, &sa->entries[mid]);

		if (cmp < 0 || (past_equal && cmp == 0))
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

/*
 * Returns false when a key of the tuple is NULL, so that it takes no IN list
 * position.  Outer and anti joins set it aside for the flush.
 */
static bool
AddTupleToOuterBatchSortedArray(YbBatchedNestLoopState *bnlstate,
								TupleTableSlot *slot)
{
	YbBnlSortedArrayState *sa = bnlstate->bnl_sarray;
	ExprContext *econtext = bnlstate->js.ps.ps_ExprContext;
	YbBnlBatchEntry *entry;
	MemoryContext oldcxt;
	bool		isnull = false;

	Assert(econtext->ecxt_outertuple == slot);
	for (int i = 0; i < sa->nkeys && !isnull; i++)
		sa->outerKeys[i] = ExecEvalExprSwitchContext(sa->sortKeys[i].outerKey,
													 econtext, &isnull);

	oldcxt = MemoryContextSwitchTo(sa->batchcxt);
	if (isnull)
	{
		if (!sa->dropNullKeys)
			sa->nullTuples[sa->nnullTuples++] = ExecCopySlotMinimalTuple(slot);
	}
	else
	{
		entry = &sa->entries[sa->nentries++];
		entry->tuple = ExecCopySlotMinimalTuple(slot);
		entry->keys = palloc(sa->nkeys * sizeof(Datum));
		for (int i = 0; i < sa->nkeys; i++)
			entry->keys[i] = datumCopy(sa->outerKeys[i],
									   sa->sortKeys[i].outerKeyByVal,
									   sa->sortKeys[i].outerKeyLen);
		entry->matched = false;
		ExecStoreMinimalTuple(entry->tuple, slot, false);
		sa->sorted = false;
	}
	MemoryContextSwitchTo(oldcxt);

	/* Any number of tuples can be dropped before the batch is complete. */
	ResetExprContext(econtext);
	return !isnull;
}

/*
 * Whether to end the batch before all the IN list positions are in use.
 *
 * The batch's tuples stay in memory rather than spill, because the inner scan
 * needs all of their keys at once, so end it when they reach work_mem.  Also
 * end it after a batch's worth of NULL-key tuples: they are ready to be
 * returned, and may be all that a LIMIT needs.
 */
static bool
yb_bnl_sorted_array_is_full(YbBatchedNestLoopState *bnlstate)
{
	YbBnlSortedArrayState *sa = bnlstate->bnl_sarray;

	return sa->nnullTuples >= GetCurrentBatchSize(bnlstate) ||
		MemoryContextMemAllocated(sa->batchcxt, true) >= (Size) work_mem * 1024;
}

/*
 * Called once the batch is complete and before each inner tuple, and before
 * the flush: sorts a newly built batch and restarts the iteration.
 */
static void
ResetBatchSortedArray(YbBatchedNestLoopState *bnlstate, ExprContext *econtext)
{
	YbBnlSortedArrayState *sa = bnlstate->bnl_sarray;

	if (!sa->sorted)
	{
		if (sa->nkeys > 0 && sa->nentries > 1)
			qsort_arg(sa->entries, sa->nentries, sizeof(YbBnlBatchEntry),
					  yb_bnl_entry_cmp, sa);
		sa->sorted = true;
	}
	sa->runStarted = false;
	sa->cur = 0;
	sa->end = 0;
}

static bool
GetNewOuterTupleSortedArray(YbBatchedNestLoopState *bnlstate,
							ExprContext *econtext)
{
	YbBnlSortedArrayState *sa = bnlstate->bnl_sarray;

	Assert(sa->sorted);
	if (!sa->runStarted)
	{
		sa->runStarted = true;
		if (sa->nkeys == 0)
		{
			sa->cur = 0;
			sa->end = sa->nentries;
		}
		else
		{
			bool		isnull = false;

			for (int i = 0; i < sa->nkeys && !isnull; i++)
				sa->innerKeys[i] =
					ExecEvalExprSwitchContext(sa->sortKeys[i].innerKey,
											  econtext, &isnull);

			/* The operators are strict: a NULL inner key matches nothing. */
			if (isnull)
				sa->cur = sa->end = 0;
			else
			{
				sa->cur = yb_bnl_bound(sa, 0, false);
				sa->end = yb_bnl_bound(sa, sa->cur, true);
			}
			if (sa->cur == sa->end)
			{
				/* The inner tuple matches no outer tuple of the batch. */
				InstrCountFiltered1(bnlstate, 1);
			}
		}
	}

	while (sa->cur < sa->end)
	{
		int			i = sa->cur++;

		/*
		 * This has already been matched so no need to look at this again in a
		 * semijoin.
		 */
		if (bnlstate->js.single_match && sa->entries[i].matched)
			continue;

		ExecStoreMinimalTuple(sa->entries[i].tuple, econtext->ecxt_outertuple,
							  false);
		sa->last = i;
		return true;
	}
	return false;
}

static void
RegisterOuterMatchSortedArray(YbBatchedNestLoopState *bnlstate,
							  ExprContext *econtext)
{
	YbBnlSortedArrayState *sa = bnlstate->bnl_sarray;

	(void) econtext;
	Assert(sa->last >= 0 && sa->last < sa->nentries);
	sa->entries[sa->last].matched = true;
}

/*
 * Returns the next outer tuple of the batch that no inner tuple matched, then
 * the ones set aside for their NULL keys.
 */
static bool
FlushTupleSortedArray(YbBatchedNestLoopState *bnlstate, ExprContext *econtext)
{
	YbBnlSortedArrayState *sa = bnlstate->bnl_sarray;

	while (sa->cur < sa->nentries)
	{
		int			i = sa->cur++;

		if (!sa->entries[i].matched)
		{
			ExecStoreMinimalTuple(sa->entries[i].tuple,
								  econtext->ecxt_outertuple, false);
			sa->last = i;
			return true;
		}
	}

	if (sa->cur < sa->nentries + sa->nnullTuples)
	{
		ExecStoreMinimalTuple(sa->nullTuples[sa->cur++ - sa->nentries],
							  econtext->ecxt_outertuple, false);
		return true;
	}
	return false;
}

static void
FreeBatchSortedArray(YbBatchedNestLoopState *bnlstate)
{
	YbBnlSortedArrayState *sa = bnlstate->bnl_sarray;

	MemoryContextReset(sa->batchcxt);
	sa->nentries = 0;
	sa->nnullTuples = 0;
	sa->sorted = false;
	sa->runStarted = false;
	sa->cur = 0;
	sa->end = 0;
	sa->last = -1;
}

static void
EndSortedArray(YbBatchedNestLoopState *bnlstate)
{
	MemoryContextDelete(bnlstate->bnl_sarray->batchcxt);
	bnlstate->bnl_sarray->batchcxt = NULL;
}

bool
CreateBatch(YbBatchedNestLoopState *bnlstate, ExprContext *econtext)
{
	YbBatchedNestLoop *batchnl = (YbBatchedNestLoop *) bnlstate->js.ps.plan;
	TupleTableSlot *outerTupleSlot = NULL;
	PlanState  *outerPlan = outerPlanState(bnlstate);
	PlanState  *innerPlan = innerPlanState(bnlstate);
	bool		batch_full = false;

	LOCAL_JOIN_FN(FreeBatch, bnlstate);

	for (int batchno = 0; batchno < GetMaxBatchSize(batchnl); batchno++)
	{
		bool		have_outer_tuple = false;

		elog(DEBUG2, "getting new outer tuple");
		while (batchno < GetCurrentBatchSize(bnlstate) &&
			   !bnlstate->bnl_outerdone && !batch_full)
		{
			outerTupleSlot = ExecProcNode(outerPlan);
			/*
			 * We want to wrap up our current batch if the outerPlan has
			 * just been exhausted but don't want future invocations of
			 * CreateBatch to attempt ExecProcNode on outerPlan.
			 */
			have_outer_tuple = !TupIsNull(outerTupleSlot);
			bnlstate->bnl_outerdone = !have_outer_tuple;
			if (!have_outer_tuple)
				break;

			elog(DEBUG2, "saving new outer tuple information");
			ExecCopySlot(econtext->ecxt_outertuple, outerTupleSlot);

			/*
			 * A tuple the strategy rejects can match no inner tuple, so it
			 * does not take an IN list position: fetch the next.
			 */
			have_outer_tuple = LOCAL_JOIN_FN(AddTupleToOuterBatch, bnlstate,
											 econtext->ecxt_outertuple);

			/*
			 * End a sorted array's batch early if it is full.  The remaining
			 * IN list positions get NULLs, as for a LIMIT-trimmed first batch.
			 * The hash strategy (bnl_sarray is NULL) limits its batches by
			 * yb_bnl_batch_size only.
			 */
			if (bnlstate->bnl_sarray != NULL)
				batch_full = yb_bnl_sorted_array_is_full(bnlstate);

			if (have_outer_tuple)
				break;
		}

		/*
		 * if there are no more outer tuples, then the join is complete, unless
		 * the sorted array set some aside for the flush.
		 */
		if (bnlstate->bnl_outerdone)
		{
			if (batchno == 0 &&
				(bnlstate->bnl_sarray == NULL ||
				 bnlstate->bnl_sarray->nnullTuples == 0))
			{
				elog(DEBUG2, "no outer tuple, ending join");
				return false;
			}
		}

		/*
		 * have_outer_tuple can be false even if bnlstate->bnl_outerdone is
		 * false if the pushed down LIMIT leads our first batch to be smaller
		 * than the outer table size, or if the batch ended early. While
		 * we decrease the size of our batch, we can't decrease the size of
		 * the inner index scan's corresponding IN list and must fill in the
		 * remaining values with NULLs.
		 */

		/*
		 * fetch the values of any outer Vars that must be passed to the
		 * inner scan, and store them in the appropriate PARAM_EXEC slots.
		 */
		ListCell   *lc;

		foreach(lc, batchnl->nl.nestParams)
		{
			NestLoopParam *nlp = (NestLoopParam *) lfirst(lc);
			int			paramno = nlp->paramno + batchno;
			ParamExecData *prm;

			prm = &(econtext->ecxt_param_exec_vals[paramno]);
			/* Param value should be an OUTER_VAR var */
			Assert(IsA(nlp->paramval, Var));
			Assert(nlp->paramval->varno == OUTER_VAR);
			Assert(nlp->paramval->varattno > 0);
			if (have_outer_tuple)
			{
				prm->value = slot_getattr(econtext->ecxt_outertuple,
										  nlp->paramval->varattno,
										  &(prm->isnull));
			}
			else
			{
				prm->isnull = true;
			}
			/* Flag parameter value as changed */
			innerPlan->chgParam = bms_add_member(innerPlan->chgParam,
												 paramno);
		}
	}

	LOCAL_JOIN_FN(ResetBatch, bnlstate, econtext);

	return true;
}

int
GetCurrentBatchSize(YbBatchedNestLoopState *bnlstate)
{
	return bnlstate->batch_size;
}

int
GetMaxBatchSize(YbBatchedNestLoop *plan)
{
	Assert(list_length(plan->nl.nestParams) > 0);
	NestLoopParam *nlp = (NestLoopParam *) linitial(plan->nl.nestParams);

	Assert(nlp->yb_batch_size > 1);
	return nlp->yb_batch_size;
}


/* ----------------------------------------------------------------
 *		ExecInitYbBatchedNestLoop
 * ----------------------------------------------------------------
 */
YbBatchedNestLoopState *
ExecInitYbBatchedNestLoop(YbBatchedNestLoop *plan, EState *estate, int eflags)
{
	YbBatchedNestLoopState *bnlstate;

	/* check for unsupported flags */
	Assert(!(eflags & (EXEC_FLAG_BACKWARD | EXEC_FLAG_MARK)));

	NL1_printf("ExecInitYbBatchedNestLoop: %s\n",
			   "initializing node");

	/*
	 * create state structure
	 */
	bnlstate = makeNode(YbBatchedNestLoopState);
	bnlstate->js.ps.plan = (Plan *) plan;
	bnlstate->js.ps.state = estate;
	bnlstate->js.ps.ExecProcNode = ExecYbBatchedNestLoop;

	/*
	 * Miscellaneous initialization
	 *
	 * create expression context for node
	 */
	ExecAssignExprContext(estate, &bnlstate->js.ps);

	/*
	 * initialize child nodes
	 *
	 * If we have no parameters to pass into the inner rel from the outer,
	 * tell the inner child that cheap rescans would be good.  If we do have
	 * such parameters, then there is no point in REWIND support at all in the
	 * inner child, because it will always be rescanned with fresh parameter
	 * values.
	 */
	outerPlanState(bnlstate) = ExecInitNode(outerPlan(plan), estate, eflags);
	if (plan->nl.nestParams == NIL)
		eflags |= EXEC_FLAG_REWIND;
	else
		eflags &= ~EXEC_FLAG_REWIND;
	innerPlanState(bnlstate) = ExecInitNode(innerPlan(plan), estate, eflags);

	PlanState  *outerPlan = outerPlanState(bnlstate);

	/*
	 * Own the outer slot even when the child's is already minimal: batch
	 * tuples are stored into it, and a child such as Unique keeps its last
	 * returned tuple in its result slot (#35565).
	 */
	bnlstate->js.ps.outerops = &TTSOpsMinimalTuple;
	bnlstate->js.ps.outeropsfixed = true;
	bnlstate->js.ps.outeropsset = true;
	bnlstate->js.ps.ps_ExprContext->ecxt_outertuple =
		ExecInitExtraTupleSlot(estate,
							   outerPlan->ps_ResultTupleDesc,
							   &TTSOpsMinimalTuple);

	/*
	 * Initialize result slot, type and projection.
	 */
	ExecInitResultTupleSlotTL(&bnlstate->js.ps, &TTSOpsMinimalTuple);
	ExecAssignProjectionInfo(&bnlstate->js.ps, NULL);

	/*
	 * initialize child expressions
	 */
	bnlstate->js.ps.qual =
		ExecInitQual(plan->nl.join.plan.qual, (PlanState *) bnlstate);
	bnlstate->js.jointype = plan->nl.join.jointype;
	bnlstate->js.joinqual =
		ExecInitQual(plan->nl.join.joinqual, (PlanState *) bnlstate);

	/*
	 * detect whether we need only consider the first matching inner tuple
	 */
	bnlstate->js.single_match = (plan->nl.join.inner_unique ||
								 plan->nl.join.jointype == JOIN_SEMI);

	bnlstate->is_first_batch_done = false;
	bnlstate->first_batch_size = 0;

	/* set up null tuples for outer joins, if needed */
	switch (plan->nl.join.jointype)
	{
		case JOIN_INNER:
		case JOIN_SEMI:
			break;
		case JOIN_LEFT:
		case JOIN_ANTI:
			bnlstate->nl_NullInnerTupleSlot =
				ExecInitNullTupleSlot(estate,
									  ExecGetResultType(innerPlanState(bnlstate)),
									  &TTSOpsVirtual);
			break;
		default:
			elog(ERROR, "unrecognized join type: %d",
				 (int) plan->nl.join.jointype);
	}

	/*
	 * finally, reset the outer tuple batch state.
	 */

	NL1_printf("ExecInitYbBatchedNestLoop: %s\n",
			   "node initialized");

	bnlstate->bnl_currentstatus = BNL_INIT;
	bnlstate->bnl_outerdone = false;

	/* Initialize sorting structures. */
	bnlstate->bnl_is_sorted = false;
	bnlstate->bnl_tuple_sort = NULL;

	if (YbBnlUseHash(plan))
	{
		InitHash(bnlstate);
		REGISTER_LOCAL_JOIN_FN(FlushTuple, Hash);
		REGISTER_LOCAL_JOIN_FN(GetNewOuterTuple, Hash);
		REGISTER_LOCAL_JOIN_FN(ResetBatch, Hash);
		REGISTER_LOCAL_JOIN_FN(RegisterOuterMatch, Hash);
		REGISTER_LOCAL_JOIN_FN(AddTupleToOuterBatch, Hash);
		REGISTER_LOCAL_JOIN_FN(FreeBatch, Hash);
		REGISTER_LOCAL_JOIN_FN(End, Hash);
	}
	else
	{
		InitSortedArray(bnlstate);
		REGISTER_LOCAL_JOIN_FN(FlushTuple, SortedArray);
		REGISTER_LOCAL_JOIN_FN(GetNewOuterTuple, SortedArray);
		REGISTER_LOCAL_JOIN_FN(ResetBatch, SortedArray);
		REGISTER_LOCAL_JOIN_FN(RegisterOuterMatch, SortedArray);
		REGISTER_LOCAL_JOIN_FN(AddTupleToOuterBatch, SortedArray);
		REGISTER_LOCAL_JOIN_FN(FreeBatch, SortedArray);
		REGISTER_LOCAL_JOIN_FN(End, SortedArray);
	}

	return bnlstate;
}

/* ----------------------------------------------------------------
 *		ExecEndYbBatchedNestLoop
 *
 *		closes down scans and frees allocated storage
 * ----------------------------------------------------------------
 */
void
ExecEndYbBatchedNestLoop(YbBatchedNestLoopState *bnlstate)
{
	NL1_printf("ExecEndYbBatchedNestLoop: %s\n",
			   "ending node processing");

	EndSorting(bnlstate);
	LOCAL_JOIN_FN(End, bnlstate);

	/*
	 * clean out the tuple table
	 */
	ExecClearTuple(bnlstate->js.ps.ps_ResultTupleSlot);

	/*
	 * close down subplans
	 */
	ExecEndNode(outerPlanState(bnlstate));
	ExecEndNode(innerPlanState(bnlstate));

	NL1_printf("ExecEndYbBatchedNestLoop: %s\n",
			   "node processing ended");
}

/* ----------------------------------------------------------------
 *		ExecReScanYbBatchedNestLoop
 * ----------------------------------------------------------------
 */
void
ExecReScanYbBatchedNestLoop(YbBatchedNestLoopState *bnlstate)
{
	PlanState  *outerPlan = outerPlanState(bnlstate);

	/*
	 * If outerPlan->chgParam is not null then plan will be automatically
	 * re-scanned by first ExecProcNode.
	 */
	if (outerPlan->chgParam == NULL)
		ExecReScan(outerPlan);

	bnlstate->is_first_batch_done = false;
	EndSorting(bnlstate);

	LOCAL_JOIN_FN(FreeBatch, bnlstate);
	bnlstate->bnl_outerdone = false;
	bnlstate->bnl_currentstatus = BNL_INIT;

	/*
	 * innerPlan is re-scanned for each new outer tuple and MUST NOT be
	 * re-scanned from here or you'll get troubles from inner index scans when
	 * outer Vars are used as run-time keys...
	 */
}
