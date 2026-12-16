/*-------------------------------------------------------------------------
 *
 * nodeYbBitmapTablescan.c
 *	  Routines to support bitmapped scans of relations
 *
 * Portions Copyright (c) 1996-2018, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 * Portions Copyright (c) YugabyteDB, Inc.
 *
 * IDENTIFICATION
 *	  src/backend/executor/nodeYbBitmapTablescan.c
 *
 *-------------------------------------------------------------------------
 */
/*
 * INTERFACE ROUTINES
 *		ExecYbBitmapTableScan			scans a relation using bitmap info
 *		ExecYbBitmapTableNext			workhorse for above
 *		ExecInitYbBitmapTableScan		creates and initializes state info.
 *		ExecReScanYbBitmapTableScan	prepares to rescan the plan.
 *		ExecEndYbBitmapTableScan		releases all storage.
 */
#include "postgres.h"

#include "access/relscan.h"
#include "access/tableam.h"
#include "access/yb_scan.h"
#include "executor/executor.h"
#include "executor/nodeYbBitmapTablescan.h"
#include "nodes/nodeFuncs.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"


static TupleTableSlot *YbBitmapTableNext(YbBitmapTableScanState *node);
static TableScanDesc CreateYbBitmapTableScanDesc(YbBitmapTableScanState *scanstate);
static bool YbGetBitmapScanMightRecheck(struct PlanState *planstate);

/* ----------------------------------------------------------------
 *		YbBitmapTableNext
 *
 *		Retrieve next tuple from the YbBitmapTableScan node's currentRelation
 * ----------------------------------------------------------------
 */
static TupleTableSlot *
YbBitmapTableNext(YbBitmapTableScanState *node)
{
	YbTIDBitmap *ybtbm;
	TupleTableSlot *slot;
	YbTBMIterateResult *ybtbmres;
	ExprContext *econtext;
	YbScanDesc	ybScan;
	MemoryContext oldcontext;

	/*
	 * extract necessary information from index scan node
	 */
	econtext = node->ss.ps.ps_ExprContext;
	slot = node->ss.ss_ScanTupleSlot;
	ybtbm = node->ybtbm;
	ybtbmres = node->ybtbmres;

	/*
	 * If we haven't yet performed the underlying index scan, do it, and begin
	 * the iteration over the bitmap.
	 */
	if (!node->initialized)
	{
		ybtbm = (YbTIDBitmap *) MultiExecProcNode(outerPlanState(node));

		if (!ybtbm || !IsA(ybtbm, YbTIDBitmap))
			elog(ERROR, "unrecognized result from subplan");

		node->ybtbm = ybtbm;
		node->ybtbmiterator = yb_tbm_begin_iterate(ybtbm);
		node->ybtbmres = ybtbmres = NULL;
		node->initialized = true;
		node->work_mem_exceeded = ybtbm->work_mem_exceeded;
		node->recheck_required = ybtbm->recheck_required;
		Assert(!node->recheck_required || node->btss_might_recheck);
		node->average_ybctid_bytes = yb_tbm_get_average_bytes(ybtbm);
		node->skipped_tuples = 0;

		if (node->aggrefs)
		{
			Assert(!node->recheck_required || node->recheck_local_quals == NULL);
			/*
			 * For aggregate pushdown, we read just the aggregates from DocDB
			 * and pass that up to the aggregate node (agg pushdown wouldn't be
			 * enabled if we needed to read more than that).  Set up a dummy
			 * scan slot to hold as many attributes as there are pushed
			 * aggregates.
			 */
			TupleDesc	tupdesc = CreateTemplateTupleDesc(list_length(node->aggrefs));

			ExecInitScanTupleSlot(node->ss.ps.state, &node->ss, tupdesc,
								  &TTSOpsVirtual);

			/* Refresh the local pointer. */
			slot = node->ss.ss_ScanTupleSlot;
		}
	}

	if (!node->ss.ss_currentScanDesc)
		node->ss.ss_currentScanDesc = CreateYbBitmapTableScanDesc(node);

	ybScan = node->ss.ss_currentScanDesc->ybscan;

	/*
	 * If the bitmaps have exceeded work_mem just select everything from the
	 * main table. The correct remote filters have already been applied.
	 */
	if (node->work_mem_exceeded && !ybScan->is_exec_done)
	{
		HandleYBStatus(YBCPgExecSelect(ybScan->handle, ybScan->exec_params));
		ybScan->is_exec_done = true;
	}

	while (true)
	{
		/*
		 * If we have run out of tuples from our prefetched list, launch a new
		 * request for the next fetch_row_limit tuples.
		 * Note that while DocDB's responses would respect our row and size
		 * limits regardless of how many ybctids we send in a request, we want
		 * to limit the number of ybctids we bind to a request to limit our
		 * request size.
		 */
		if (!node->work_mem_exceeded && TupIsNull(slot))
		{
			if (ybtbmres)
				yb_tbm_free_iter_result(ybtbmres);

			const int	ybctid_size = (node->average_ybctid_bytes > 0 ?
									   node->average_ybctid_bytes :
									   26);
			const int	row_limit = ybScan->exec_params->yb_fetch_row_limit;
			const int	size_limit = (ybScan->exec_params->yb_fetch_size_limit /
									  ybctid_size);

			const int	count = Min(row_limit > 0 ? row_limit : INT_MAX,
									size_limit > 0 ? size_limit : INT_MAX);

			node->ybtbmres = ybtbmres = yb_tbm_iterate(node->ybtbmiterator,
													   count);
			if (!ybtbmres)
				break;

			/* Fetch the next yb_fetch_row_limit ybctids */
			HandleYBStatus(YBCPgFetchRequestedYbctids(ybScan->handle,
													  ybScan->exec_params,
													  ybtbmres->ybctid_vector));
		}

		/* We have yb_fetch_row_limit rows fetched, get them one by one */
		while (true)
		{
			/*
			 * Capture all fetch allocations in the short-lived context.
			 * ExecScan resets it before the next call, so the returned tuple
			 * stays valid until then.  Rechecks below must not reset it on
			 * success, or they would free the tuple about to be returned.
			 */
			oldcontext = MemoryContextSwitchTo(econtext->ecxt_per_tuple_memory);
			ybFetchNext(ybScan->handle, slot,
						RelationGetRelid(node->ss.ss_currentRelation));
			MemoryContextSwitchTo(oldcontext);

			if (ybtbmres)
				++ybtbmres->index;

			/*
			 * If we have run out results, exit this loop to fetch the next
			 * batch.
			 */
			if (TupIsNull(slot))
				break;

			/*
			 * If we are using lossy info, we have to recheck the qual
			 * conditions at every tuple.
			 * Although ExecScan rechecks, it checks only node->qual, not
			 * the index conditions
			 */
			if (node->work_mem_exceeded)
			{
				econtext->ecxt_scantuple = slot;
				if (!ExecQual(node->fallback_local_quals, econtext))
				{
					/* Fails filter, so drop it and loop back for another */
					InstrCountFiltered1(node, 1);
					ExecClearTuple(slot);
					ResetExprContext(econtext);
					continue;
				}
			}
			else if (node->recheck_required)
			{
				econtext->ecxt_scantuple = slot;
				if (!ExecQual(node->recheck_local_quals, econtext))
				{
					/* Fails recheck, so drop it and loop back for another */
					InstrCountFiltered2(node, 1);
					ExecClearTuple(slot);
					ResetExprContext(econtext);
					continue;
				}
			}

			/* OK to return this tuple */
			return slot;
		}

		/* we have gone through all the tuples from the full scan, quit. */
		if (node->work_mem_exceeded)
			return ExecClearTuple(slot);
	}

	/*
	 * if we get here it means we are at the end of the scan..
	 */
	return ExecClearTuple(slot);
}

/*
 * YbBitmapTableRecheck -- access method routine to recheck a tuple in
 * EvalPlanQual
 */
static bool
YbBitmapTableRecheck(YbBitmapTableScanState *node, TupleTableSlot *slot)
{
	ExprContext *econtext;

	/*
	 * extract necessary information from index scan node
	 */
	econtext = node->ss.ps.ps_ExprContext;

	/* Does the tuple meet the original qual conditions? */
	econtext->ecxt_scantuple = slot;
	return ExecQualAndReset(node->fallback_local_quals, econtext);
}

/* ----------------------------------------------------------------
 *		ExecYbBitmapTableScan(node)
 * ----------------------------------------------------------------
 */
static TupleTableSlot *
ExecYbBitmapTableScan(PlanState *pstate)
{
	YbBitmapTableScanState *node = castNode(YbBitmapTableScanState, pstate);

	return ExecScan(&node->ss,
					(ExecScanAccessMtd) YbBitmapTableNext,
					(ExecScanRecheckMtd) YbBitmapTableRecheck);
}

static TableScanDesc
CreateYbBitmapTableScanDesc(YbBitmapTableScanState *scanstate)
{
	YbPushdownExprs *yb_pushdown;
	TableScanDesc tsdesc;

	/* Make a copy so it can be modified */
	YbBitmapTableScan plan = *(YbBitmapTableScan *) scanstate->ss.ps.plan;

	/*
	 * If we don't need the local quals, remove them. ybcSetupTargets will
	 * add their required columns to the target if they exist.
	 */
	if (!scanstate->work_mem_exceeded)
		plan.fallback_local_quals = NULL;
	if (!scanstate->recheck_local_quals)
		plan.recheck_local_quals = NULL;

	YbResetScanPushdownCxt(scanstate->pushdown_cxt);
	yb_pushdown = YbInstantiateScanPushdownExprs(&scanstate->pushdown_cxt,
												 scanstate->ss.ps.state,
												 (scanstate->work_mem_exceeded ?
												  &plan.fallback_pushdown :
												  &plan.rel_pushdown));

	tsdesc = palloc(sizeof(TableScanDescData));
	tsdesc->rs_rd = scanstate->ss.ss_currentRelation;
	tsdesc->rs_snapshot = scanstate->ss.ps.state->es_snapshot;
	tsdesc->rs_nkeys = 0;
	tsdesc->rs_key = NULL;
	tsdesc->rs_flags = SO_TYPE_BITMAPSCAN;
	tsdesc->rs_parallel = NULL;
	tsdesc->ybscan = YbBeginScan(tsdesc->rs_rd,
								 NULL,	/* index */
								 false,	/* xs_want_itup */
								 tsdesc->rs_nkeys,
								 tsdesc->rs_key,
								 (Scan *) &plan,	/* pg_scan_plan */
								 yb_pushdown,	/* rel_pushdown */
								 NULL,	/* idx_pushdown */
								 scanstate->aggrefs,	/* aggrefs */
								 0,	/* distinct_prefixlen */
								 &scanstate->ss.ps.state->yb_exec_params,
								 false,	/* is_internal_scan */
								 false);	/* fetch_ybctids_only */

	if (scanstate->recheck_required && !scanstate->work_mem_exceeded)
	{
		YbPushdownExprs *recheck_pushdown =
			YbInstantiateScanPushdownExprs(&scanstate->pushdown_cxt,
										   scanstate->ss.ps.state,
										   &plan.recheck_pushdown);

		if (recheck_pushdown)
			YbApplyPrimaryPushdown(tsdesc->ybscan->handle, recheck_pushdown);
	}

	return tsdesc;
}

static bool
YbGetBitmapScanMightRecheck(PlanState *ps)
{
	switch (nodeTag(ps))
	{
		case T_BitmapOrState:
			{
				BitmapOrState *bos = castNode(BitmapOrState, ps);

				for (int i = 0; i < bos->nplans; i++)
					if (YbGetBitmapScanMightRecheck(bos->bitmapplans[i]))
						return true;
				return false;
			}
		case T_BitmapAndState:
			{
				BitmapAndState *bas = castNode(BitmapAndState, ps);

				for (int i = 0; i < bas->nplans; i++)
					if (!YbGetBitmapScanMightRecheck(bas->bitmapplans[i]))
						return false;
				return true;
			}
		case T_YbBitmapIndexScanState:
			return castNode(YbBitmapIndexScanState, ps)->biss_might_recheck;
		default:
			elog(ERROR, "unrecognized node type: %d", (int) nodeTag(ps));
			break;
	}
}

/* ----------------------------------------------------------------
 *		ExecReScanYbBitmapTableScan(node)
 * ----------------------------------------------------------------
 */
void
ExecReScanYbBitmapTableScan(YbBitmapTableScanState *node)
{
	PlanState  *outerPlan = outerPlanState(node);

	TableScanDesc tsdesc;

	/* rescan to release any page pin */
	tsdesc = node->ss.ss_currentScanDesc;
	/*
	 * YB initializes ss_currentScanDesc in YbBitmapTableNext rather than
	 * ExecInitYbBitmapTableScan, so the following if condition is needed.
	 */
	if (tsdesc)
	{
		/*
		 * For rescan, end the previous scan. Set the old scan to null so we
		 * recreate it when we need to.
		 */
		ybc_heap_endscan(tsdesc);
		node->ss.ss_currentScanDesc = NULL;
	}

	/* release bitmaps and buffers if any */
	if (node->ybtbmres)
		yb_tbm_free_iter_result(node->ybtbmres);
	if (node->ybtbmiterator)
		yb_tbm_end_iterate(node->ybtbmiterator);
	if (node->ybtbm)
		yb_tbm_free(node->ybtbm);

	node->ybtbm = NULL;
	node->ybtbmiterator = NULL;
	node->ybtbmres = NULL;
	node->initialized = false;
	node->recheck_required = false;

	ExecScanReScan(&node->ss);

	/*
	 * if chgParam of subnode is not null then plan will be re-scanned by
	 * first ExecProcNode.
	 */
	if (outerPlan->chgParam == NULL)
		ExecReScan(outerPlan);
}

/* ----------------------------------------------------------------
 *		ExecEndYbBitmapTableScan
 * ----------------------------------------------------------------
 */
void
ExecEndYbBitmapTableScan(YbBitmapTableScanState *node)
{
	TableScanDesc tsdesc;

	/*
	 * extract information from the node
	 */
	tsdesc = node->ss.ss_currentScanDesc;

	/*
	 * Free the exprcontext
	 */
	ExecFreeExprContext(&node->ss.ps);

	/*
	 * clear out tuple table slots
	 */
	if (node->ss.ps.ps_ResultTupleSlot)
		ExecClearTuple(node->ss.ps.ps_ResultTupleSlot);
	ExecClearTuple(node->ss.ss_ScanTupleSlot);

	/*
	 * close down subplans
	 */
	ExecEndNode(outerPlanState(node));

	/*
	 * release bitmaps and buffers if any
	 */
	if (node->ybtbmres)
		yb_tbm_free_iter_result(node->ybtbmres);
	if (node->ybtbmiterator)
		yb_tbm_end_iterate(node->ybtbmiterator);
	if (node->ybtbm)
		yb_tbm_free(node->ybtbm);

	/*
	 * close heap scan
	 */
	if (tsdesc != NULL)
		ybc_heap_endscan(tsdesc);
}

/* ----------------------------------------------------------------
 *		ExecInitYbBitmapTableScan
 *
 *		Initializes the scan's state information.
 * ----------------------------------------------------------------
 */
YbBitmapTableScanState *
ExecInitYbBitmapTableScan(YbBitmapTableScan *node, EState *estate, int eflags)
{
	YbBitmapTableScanState *scanstate;
	Relation	currentRelation;

	/* check for unsupported flags */
	Assert(!(eflags & (EXEC_FLAG_BACKWARD | EXEC_FLAG_MARK)));

	/*
	 * Assert caller didn't ask for an unsafe snapshot --- see comments at
	 * head of file.
	 */
	Assert(IsMVCCSnapshot(estate->es_snapshot));

	/*
	 * create state structure
	 */
	scanstate = makeNode(YbBitmapTableScanState);
	scanstate->ss.ps.plan = (Plan *) node;
	scanstate->ss.ps.state = estate;
	scanstate->ss.ps.ExecProcNode = ExecYbBitmapTableScan;

	scanstate->ybtbm = NULL;
	scanstate->ybtbmiterator = NULL;
	scanstate->ybtbmres = NULL;
	scanstate->recheck_required = false;
	scanstate->fallback_local_quals = NULL;
	/* may be updated below */
	scanstate->initialized = false;

	/*
	 * Miscellaneous initialization
	 *
	 * create expression context for node
	 */
	ExecAssignExprContext(estate, &scanstate->ss.ps);

	/*
	 * open the base relation and acquire appropriate lock on it.
	 */
	currentRelation = ExecOpenScanRelation(estate, node->scan.scanrelid,
										   eflags);

	/*
	 * initialize child nodes
	 *
	 * We do this after ExecOpenScanRelation because the child nodes will open
	 * indexscans on our relation's indexes, and we want to be sure we have
	 * acquired a lock on the relation first.
	 */
	outerPlanState(scanstate) = ExecInitNode(outerPlan(node), estate, eflags);

	/*
	 * get the scan type from the relation descriptor.
	 */
	ExecInitScanTupleSlot(estate, &scanstate->ss,
						  RelationGetDescr(currentRelation),
						  &TTSOpsVirtual);

	/*
	 * Initialize result type and projection.
	 */
	ExecInitResultTypeTL(&scanstate->ss.ps);
	ExecAssignScanProjectionInfo(&scanstate->ss);

	/*
	 * initialize child expressions
	 */
	scanstate->ss.ps.qual =
		ExecInitQual(node->scan.plan.qual, (PlanState *) scanstate);
	scanstate->recheck_local_quals =
		ExecInitQual(node->recheck_local_quals, (PlanState *) scanstate);
	scanstate->fallback_local_quals =
		ExecInitQual(node->fallback_local_quals, (PlanState *) scanstate);

	scanstate->ss.ss_currentRelation = currentRelation;

	scanstate->btss_might_recheck = YbGetBitmapScanMightRecheck(outerPlanState(scanstate));

	/*
	 * all done.
	 */
	return scanstate;
}
