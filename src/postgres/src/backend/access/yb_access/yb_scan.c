/*--------------------------------------------------------------------------------------------------
 *
 * yb_scan.c
 *	  YugaByte catalog scan API.
 *	  This is used to access data from YugaByte's system catalog tables.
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
 * src/backend/access/yb_access/yb_scan.c
 *
 *--------------------------------------------------------------------------------------------------
 */
#include "postgres.h"

#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "access/detoast.h"
#include "access/genam.h"
#include "access/heapam.h"
#include "access/heaptoast.h"
#include "access/htup_details.h"
#include "access/nbtree.h"
#include "access/relation.h"
#include "access/relscan.h"
#include "access/sysattr.h"
#include "access/xact.h"
#include "access/yb_pg_inherits_scan.h"
#include "access/yb_scan.h"
#include "access/yb_scan_plan.h"
#include "catalog/catalog.h"
#include "catalog/heap.h"
#include "catalog/index.h"
#include "catalog/indexing.h"
#include "catalog/pg_database.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_operator.h"
#include "catalog/pg_opfamily.h"
#include "catalog/pg_type.h"
#include "catalog/yb_type.h"
#include "commands/dbcommands.h"
#include "commands/yb_analyze.h"
#include "commands/yb_tablegroup.h"
#include "lib/qunique.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/pathnodes.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/paths.h"
#include "parser/parsetree.h"
#include "pg_yb_utils.h"
#include "pgstat.h"
#include "postmaster/bgworker_internals.h"	/* for MAX_PARALLEL_WORKER_LIMIT */
#include "utils/datum.h"
#include "utils/elog.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/resowner_private.h"
#include "utils/selfuncs.h"
#include "utils/snapmgr.h"
#include "utils/spccache.h"
#include "utils/syscache.h"
#include "utils/typcache.h"
#include "yb/yql/pggate/util/ybc_guc.h"
#include "yb/yql/pggate/ybc_gflags.h"
#include "ybgate/ybgate_api.h"

typedef struct YbAttnumBmsState
{
	Bitmapset  *bms;
	const AttrNumber min_attr;
} YbAttnumBmsState;

static inline YbAttnumBmsState
ybcAttnumBmsConstruct()
{
	return (YbAttnumBmsState)
	{
		.bms = NULL,
			.min_attr = YBSystemFirstLowInvalidAttributeNumber,
	};
}

static inline void
ybcAttnumBmsDestroy(YbAttnumBmsState *state)
{
	bms_free(state->bms);
	state->bms = NULL;
}

static inline int
ybcAttnumBmsIndex(const YbAttnumBmsState *state, AttrNumber attnum)
{
	return YBAttnumToBmsIndexWithMinAttr(state->min_attr, attnum);
}

static inline AttrNumber
ybcAttnumBmsAttnum(const YbAttnumBmsState *state, int idx)
{
	return YBBmsIndexToAttnumWithMinAttr(state->min_attr, idx);
}

static inline void
ybcAttnumBmsAdd(YbAttnumBmsState *state, AttrNumber attnum)
{
	state->bms = bms_add_member(state->bms, ybcAttnumBmsIndex(state, attnum));
}

static inline void
ybcAttnumBmsDel(YbAttnumBmsState *state, AttrNumber attnum)
{
	state->bms = bms_del_member(state->bms, ybcAttnumBmsIndex(state, attnum));
}

static inline bool
ybcAttnumBmsExists(const YbAttnumBmsState *state, AttrNumber attnum)
{
	return bms_is_member(ybcAttnumBmsIndex(state, attnum), state->bms);
}

static inline bool
ybcAttnumBmsDelIfExists(YbAttnumBmsState *state, AttrNumber attnum)
{
	if (!ybcAttnumBmsExists(state, attnum))
		return false;

	ybcAttnumBmsDel(state, attnum);
	return true;
}

static inline bool
ybcAttnumBmsIsEmpty(const YbAttnumBmsState *state)
{
	return bms_is_empty(state->bms);
}

typedef struct YbScanPlanData
{
	/* The relation where to read data from */
	Relation	target_relation;

	/*
	 * Key columns of the bind relation (i.e. the relation where cols are
	 * bound).  For a sequential scan or primary index scan, this is the base
	 * table's primary key columns.  For a secondary index [only] scan, this is
	 * the secondary index's key columns.
	 * - key_cols: all of them
	 * - hash_key_cols: the subset that are HASH columns
	 * - qualified_scan_key_cols: the subset qualified from scan keys
	 */
	Bitmapset  *key_cols;
	Bitmapset  *hash_key_cols;
	Bitmapset  *qualified_scan_key_cols;

	/* Description and attnums of the columns to bind */
	TupleDesc	bind_desc;
	AttrNumber	bind_key_attnums[YB_MAX_SCAN_KEYS];
} YbScanPlanData;

typedef YbScanPlanData *YbScanPlan;

typedef struct YbDefaultSysScanData
{
	YbSysScanBaseData base;
	YbScanDesc	ybscan;
} YbDefaultSysScanData;

typedef struct YbDefaultSysScanData *YbDefaultSysScan;

static void
ybcAddAttributeColumn(YbScanPlan scan_plan, AttrNumber attnum)
{
	const int	idx = YBAttnumToBmsIndex(scan_plan->target_relation, attnum);

	if (bms_is_member(idx, scan_plan->key_cols))
		scan_plan->qualified_scan_key_cols =
			bms_add_member(scan_plan->qualified_scan_key_cols, idx);
}

/*
 * Checks if an attribute is a hash or key column and note it in the scan plan.
 */
static void
ybcCheckKeyAttribute(YbScanPlan scan_plan,
					 YbcPgTableDesc ybc_table_desc,
					 AttrNumber attnum)
{
	YbcPgColumnInfo column_info;

	HandleYBTableDescStatus(YBCPgGetColumnInfo(ybc_table_desc,
											   attnum,
											   &column_info), ybc_table_desc);

	int			idx = YBAttnumToBmsIndex(scan_plan->target_relation, attnum);

	if (column_info.is_hash)
		scan_plan->hash_key_cols = bms_add_member(scan_plan->hash_key_cols, idx);
	if (column_info.is_key)
		scan_plan->key_cols = bms_add_member(scan_plan->key_cols, idx);
}

/*
 * Get Yugabyte-specific table metadata and load it into the scan_plan.
 * Currently only key info.
 */
static void
ybcLoadTableInfo(Relation relation, YbScanPlan scan_plan)
{
	Oid			dboid = YBCGetDatabaseOid(relation);
	YbcPgTableDesc ybc_table_desc = NULL;

	HandleYBStatus(YBCPgGetTableDesc(dboid, YbGetRelfileNodeId(relation),
									 &ybc_table_desc));

	for (AttrNumber attnum = 1; attnum <= relation->rd_att->natts; attnum++)
		ybcCheckKeyAttribute(scan_plan, ybc_table_desc, attnum);
}

static Oid
ybc_get_atttypid(TupleDesc bind_desc, AttrNumber attnum)
{
	return attnum > 0 ? TupleDescAttr(bind_desc, attnum - 1)->atttypid :
		SystemAttributeDefinition(attnum)->atttypid;
}

/*
 * Bind a scan key.
 */
static void
YbBindColumn(YbScanDesc ybScan, TupleDesc bind_desc,
			 AttrNumber attnum, Datum value, bool is_null)
{
	Oid			atttypid = ybc_get_atttypid(bind_desc, attnum);
	Oid			attcollation = YBEncodingCollation(ybScan->handle, attnum,
												   ybc_get_attcollation(bind_desc,
																		attnum));

	YbcPgExpr	ybc_expr = YBCNewConstant(ybScan->handle, atttypid, attcollation,
										  value, is_null);

	HandleYBStatus(YBCPgDmlBindColumn(ybScan->handle, attnum, ybc_expr));
}

static void
YbBindColumnCondBetween(YbScanDesc ybScan,
						TupleDesc bind_desc, AttrNumber attnum,
						bool start_valid, bool start_inclusive, Datum value,
						bool end_valid, bool end_inclusive, Datum value_end)
{
	/* Special handling of quals on ybctid column. */
	if (attnum == YBTupleIdAttributeNumber)
	{
		HandleYBStatus(YBCPgDmlBindBounds(ybScan->handle,
										  start_valid ? value : 0,
										  start_inclusive,
										  end_valid ? value_end : 0,
										  end_inclusive));
		return;
	}

	Oid			atttypid = ybc_get_atttypid(bind_desc, attnum);
	Oid			attcollation = YBEncodingCollation(ybScan->handle, attnum,
												   ybc_get_attcollation(bind_desc,
																		attnum));

	YbcPgExpr	ybc_expr = (start_valid ?
							YBCNewConstant(ybScan->handle,
										   atttypid,
										   attcollation,
										   value,
										   false /* isnull */ ) :
							NULL);
	YbcPgExpr	ybc_expr_end = (end_valid ?
								YBCNewConstant(ybScan->handle,
											   atttypid,
											   attcollation,
											   value_end,
											   false /* isnull */ ) :
								NULL);

	HandleYBStatus(YBCPgDmlBindColumnCondBetween(ybScan->handle, attnum,
												 ybc_expr, start_inclusive,
												 ybc_expr_end, end_inclusive));
}

static void
YbBindColumnNotNull(YbScanDesc ybScan, TupleDesc bind_desc, AttrNumber attnum)
{
	HandleYBStatus(YBCPgDmlBindColumnCondIsNotNull(ybScan->handle, attnum));
}

/*
 * Bind an array of scan keys for a column.
 */
static void
ybcBindColumnCondIn(YbScanDesc ybScan, TupleDesc bind_desc, AttrNumber attnum,
					int nvalues, Datum *values, bool bind_to_null)
{
	Oid			atttypid = ybc_get_atttypid(bind_desc, attnum);
	Oid			attcollation = YBEncodingCollation(ybScan->handle, attnum,
												   ybc_get_attcollation(bind_desc,
																		attnum));

	YbcPgExpr	colref = YBCNewColumnRef(ybScan->handle, attnum, atttypid,
										 attcollation, NULL);

	int			total_num_values = nvalues + (bind_to_null ? 1 : 0);
	Assert(total_num_values > 0);
	YbcPgExpr  *ybc_exprs = palloc(sizeof(YbcPgExpr) * total_num_values);

	/* First, create expr for non-null values. */
	for (int i = 0; i < nvalues; i++)
		ybc_exprs[i] = YBCNewConstant(ybScan->handle, atttypid, attcollation,
									  values[i], false /* is_null */ );

	/* Create expr for NULL if bind_to_null is set. */
	if (bind_to_null)
		ybc_exprs[nvalues] = YBCNewConstant(ybScan->handle, atttypid,
											attcollation, (Datum) 0,
											true /* is_null */ );

	HandleYBStatus(YBCPgDmlBindColumnCondIn(ybScan->handle, colref,
											total_num_values, ybc_exprs));
	pfree(ybc_exprs);
}

/*
 * Bind an array of scan keys for a tuple of columns.
 */
static void
ybcBindTupleExprCondIn(YbScanDesc ybScan,
					   TupleDesc bind_desc,
					   int n_attnum_values,
					   AttrNumber *attnum,
					   int nvalues,
					   Datum *values)
{
	Assert(nvalues > 0);
	YbcPgExpr  *ybc_rhs_exprs = palloc(sizeof(YbcPgExpr) * nvalues);
	YbcPgExpr	ybc_elems_exprs[n_attnum_values];	/* VLA - scratch space */
	Oid			tupType =
		HeapTupleHeaderGetTypeId(DatumGetHeapTupleHeader(values[0]));
	Oid			tupTypmod =
		HeapTupleHeaderGetTypMod(DatumGetHeapTupleHeader(values[0]));
	YbcPgTypeAttrs type_attrs = {tupTypmod};
	TupleDesc	tupdesc = lookup_rowtype_tupdesc(tupType, tupTypmod);
	Datum		datum_values[tupdesc->natts];
	bool		is_null[tupdesc->natts];

	/* Form the lhs tuple. */
	for (int i = 0; i < n_attnum_values; i++)
	{
		Oid			atttypid = ybc_get_atttypid(bind_desc, attnum[i]);
		Oid			attcollation = YBEncodingCollation(ybScan->handle, attnum[i],
													   ybc_get_attcollation(bind_desc,
																			attnum[i]));

		ybc_elems_exprs[i] = YBCNewColumnRef(ybScan->handle, attnum[i],
											 atttypid, attcollation, NULL);
	}

	YbcPgExpr	lhs = YBCNewTupleExpr(ybScan->handle, &type_attrs,
									  n_attnum_values, ybc_elems_exprs);

	HeapTupleData tuple;

	ItemPointerSetInvalid(&(tuple.t_self));
	tuple.t_tableOid = InvalidOid;

	/* Form the list of tuples for the RHS. */
	for (int i = 0; i < nvalues; i++)
	{
		tuple.t_len = HeapTupleHeaderGetDatumLength(values[i]);
		tuple.t_data = DatumGetHeapTupleHeader(values[i]);
		heap_deform_tuple(&tuple, tupdesc, datum_values, is_null);
		for (int j = 0; j < n_attnum_values; j++)
		{
			Oid			atttypid = ybc_get_atttypid(bind_desc, attnum[j]);
			Oid			attcollation = YBEncodingCollation(ybScan->handle, attnum[j],
														   ybc_get_attcollation(bind_desc,
																				attnum[j]));

			ybc_elems_exprs[j] = YBCNewConstant(ybScan->handle, atttypid,
												attcollation, datum_values[j],
												is_null[j]);
		}

		ybc_rhs_exprs[i] = YBCNewTupleExpr(ybScan->handle, &type_attrs,
										   n_attnum_values, ybc_elems_exprs);
	}

	HandleYBStatus(YBCPgDmlBindColumnCondIn(ybScan->handle, lhs, nvalues,
											ybc_rhs_exprs));
	pfree(ybc_rhs_exprs);

	ReleaseTupleDesc(tupdesc);
}

/*
 * Utility method to bind const to column.
 */
void
YbBindDatumToColumn(YbcPgStatement stmt,
					int attr_num,
					Oid type_id,
					Oid collation_id,
					Datum datum,
					bool is_null,
					const YbcPgTypeEntity *null_type_entity)
{
	YbcPgExpr	expr;
	const YbcPgTypeEntity *type_entity;

	if (is_null && null_type_entity)
		type_entity = null_type_entity;
	else
		type_entity = YbDataTypeFromOidMod(InvalidAttrNumber, type_id);

	YbcPgCollationInfo collation_info;

	YBGetCollationInfo(collation_id, type_entity, datum, is_null,
					   &collation_info);

	HandleYBStatus(YBCPgNewConstant(stmt, type_entity,
									collation_info.collate_is_valid_non_c,
									collation_info.sortkey,
									datum, is_null, &expr));

	HandleYBStatus(YBCPgDmlBindColumn(stmt, attr_num, expr));
}

static void
YbDmlAppendTargetImpl(YbcPgStatement handle, AttrNumber attnum, Oid typid, Oid collation, Oid typmod)
{
	const YbcPgTypeAttrs type_attrs = {.typmod = typmod};

	HandleYBStatus(YBCPgDmlAppendTarget(handle,
										YBCNewColumnRef(handle, attnum, typid,
														collation, &type_attrs),
										false /* is_for_secondary_index */ ));
}

/*
 * Add a system column as target to the given statement handle.
 */
void
YbDmlAppendTargetSystem(AttrNumber attnum, YbcPgStatement handle)
{
	Assert(attnum < 0);
	YbDmlAppendTargetImpl(handle, attnum, InvalidOid /* typid */ ,
						  InvalidOid /* collation */ , -1 /* typmod */ );
}

void
YbDmlAppendTargetRegularAttr(const FormData_pg_attribute *attr,
							 YbcPgStatement handle)
{
	Assert(attr->attnum > 0);
	Assert(!attr->attisdropped);

	YbDmlAppendTargetImpl(handle, attr->attnum, attr->atttypid,
						  attr->attcollation, attr->atttypmod);

}

/*
 * Add a regular column as target to the given statement handle.
 * Assume tupdesc's relation is the same as handle's target relation.
 */
void
YbDmlAppendTargetRegular(TupleDesc tupdesc, AttrNumber attnum,
						 YbcPgStatement handle)
{
	Assert(attnum > 0);
	YbDmlAppendTargetRegularAttr(TupleDescAttr(tupdesc, attnum - 1), handle);
}

static void
ybcUpdateFKCache(YbScanDesc ybScan, Datum ybctid)
{
	if (!ybScan->exec_params)
		return;

	switch (ybScan->exec_params->rowmark)
	{
		case ROW_MARK_EXCLUSIVE:
		case ROW_MARK_NOKEYEXCLUSIVE:
		case ROW_MARK_SHARE:
		case ROW_MARK_KEYSHARE:
			YBCPgAddIntoForeignKeyReferenceCache(YbGetRelfileNodeId(ybScan->table),
												 ybctid);
			break;
		case ROW_MARK_REFERENCE:
		case ROW_MARK_COPY:
			break;
	}
}

static HeapTuple
ybcFetchNextHeapTuple(YbScanDesc ybScan, ScanDirection dir)
{
	HeapTuple	tuple = NULL;
	bool		has_data = false;
	TupleDesc	tupdesc = ybScan->target_desc;
	Datum	   *values = (Datum *) palloc0(tupdesc->natts * sizeof(Datum));
	bool	   *nulls = (bool *) palloc(tupdesc->natts * sizeof(bool));
	YbcPgSysColumns syscols;

	/*
	 * In the case of parallel scan we need to obtain boundaries from the pscan
	 * before the scan is executed. Also empty row from parallel range scan does
	 * not mean scan is done, it means the range is done and we need to pick up
	 * next. No rows from parallel range is possible, hence the loop.
	 */
	while (true)
	{
		/* Need to execute the request */
		if (!ybScan->is_exec_done)
		{
			/* Parallel mode: pick up parallel block first */
			if (ybScan->pscan != NULL)
			{
				YBParallelPartitionKeys parallel_scan = ybScan->pscan;
				const char *low_bound;
				size_t		low_bound_size;
				const char *high_bound;
				size_t		high_bound_size;

				/*
				 * If range is found, apply the boundaries, false means the scan
				 * is done for that worker.
				 */
				if (ybParallelNextRange(parallel_scan,
										&low_bound, &low_bound_size,
										&high_bound, &high_bound_size))
				{
					HandleYBStatus(YBCPgDmlApplyParallelRange(ybScan->handle,
															  low_bound,
															  low_bound_size,
															  high_bound,
															  high_bound_size));
					if (low_bound)
						pfree((void *) low_bound);
					if (high_bound)
						pfree((void *) high_bound);
				}
				else
					return NULL;
				/*
				 * Use unlimited fetch.
				 * Parallel scan range is already of limited size, it is
				 * unlikely to exceed the message size, but may save some RPCs.
				 */
				ybScan->exec_params->limit_use_default = true;
				ybScan->exec_params->yb_fetch_row_limit = 0;
				ybScan->exec_params->yb_fetch_size_limit = 0;
			}
			/* Set scan direction, if matters */
			if (ScanDirectionIsForward(dir))
				HandleYBStatus(YBCPgSetForwardScan(ybScan->handle, true));
			else if (ScanDirectionIsBackward(dir))
				HandleYBStatus(YBCPgSetForwardScan(ybScan->handle, false));

			HandleYBStatus(YBCPgExecSelect(ybScan->handle,
										   ybScan->exec_params));
			ybScan->is_exec_done = true;
		}

		/* Fetch one row. */
		YbcStatus	status = YBCPgDmlFetch(ybScan->handle,
										   tupdesc->natts,
										   (uint64_t *) values,
										   nulls,
										   &syscols,
										   &has_data);

		if (status && !IsolationIsSerializable())
		{
			const uint32_t err_code = YBCStatusPgsqlError(status);

			if (ybScan->exec_params != NULL && err_code == ERRCODE_YB_TXN_CONFLICT)
			{
				elog(DEBUG2, "Error when trying to lock row. "
					 "pg_wait_policy=%d docdb_wait_policy=%d message=%s",
					 ybScan->exec_params->pg_wait_policy,
					 ybScan->exec_params->docdb_wait_policy,
					 YBCStatusMessageBegin(status));
				YBCFreeStatus(status);
				status = NULL;
				if (ybScan->exec_params->pg_wait_policy == LockWaitError)
					ereport(ERROR,
							(errcode(ERRCODE_LOCK_NOT_AVAILABLE),
							 errmsg("could not obtain lock on row in relation \"%s\"",
									RelationGetRelationName(ybScan->table))));
				else
					ereport(ERROR,
							(errcode(ERRCODE_YB_TXN_CONFLICT),
							 errmsg("could not serialize access due to concurrent update")));
			}
			else if (err_code == ERRCODE_YB_TXN_SKIP_LOCKING)
			{
				/* For skip locking, it's correct to simply return no results. */
				has_data = false;
				YBCFreeStatus(status);
				status = NULL;
			}
		}

		HandleYBStatus(status);

		if (has_data)
		{
			tuple = heap_form_tuple(tupdesc, values, nulls);

			if (syscols.ybctid != NULL)
			{
				HEAPTUPLE_YBCTID(tuple) = PointerGetDatum(syscols.ybctid);
				ybcUpdateFKCache(ybScan, HEAPTUPLE_YBCTID(tuple));
			}
			tuple->t_tableOid = RelationGetRelid(ybScan->table);
			break;
		}
		else if (ybScan->pscan != NULL)
			ybScan->is_exec_done = false;
		else
			break;
	}
	pfree(values);
	pfree(nulls);

	return tuple;
}

static IndexTuple
ybcFetchNextIndexTuple(YbScanDesc ybScan, ScanDirection dir)
{
	IndexTuple	tuple = NULL;
	bool		has_data = false;
	Relation	index = ybScan->index;
	TupleDesc	tupdesc = ybScan->target_desc;
	Datum	   *values = (Datum *) palloc0(tupdesc->natts * sizeof(Datum));
	bool	   *nulls = (bool *) palloc(tupdesc->natts * sizeof(bool));
	YbcPgSysColumns syscols;

	/*
	 * In the case of parallel scan we need to obtain boundaries from the pscan
	 * before the scan is executed. Also empty row from parallel range scan does
	 * not mean scan is done, it means the range is done and we need to pick up
	 * next. No rows from parallel range is possible, hence the loop.
	 */
	while (true)
	{
		/* Need to execute the request */
		if (!ybScan->is_exec_done)
		{
			/* Parallel mode: pick up parallel block first */
			if (ybScan->pscan != NULL)
			{
				YBParallelPartitionKeys parallel_scan = ybScan->pscan;
				const char *low_bound;
				size_t		low_bound_size;
				const char *high_bound;
				size_t		high_bound_size;

				/*
				 * If range is found, apply the boundaries, false means the scan
				 * is done for that worker.
				 */
				if (ybParallelNextRange(parallel_scan,
										&low_bound, &low_bound_size,
										&high_bound, &high_bound_size))
				{
					HandleYBStatus(YBCPgDmlApplyParallelRange(ybScan->handle,
															  low_bound,
															  low_bound_size,
															  high_bound,
															  high_bound_size));
					if (low_bound)
						pfree((void *) low_bound);
					if (high_bound)
						pfree((void *) high_bound);
				}
				else
					return NULL;
				/*
				 * Use unlimited fetch.
				 * Parallel scan range is already of limited size, it is
				 * unlikely to exceed the message size, but may save some RPCs.
				 */
				ybScan->exec_params->limit_use_default = true;
				ybScan->exec_params->yb_fetch_row_limit = 0;
				ybScan->exec_params->yb_fetch_size_limit = 0;
			}
			/* Set scan direction, if matters */
			if (ScanDirectionIsForward(dir))
				HandleYBStatus(YBCPgSetForwardScan(ybScan->handle, true));
			else if (ScanDirectionIsBackward(dir))
				HandleYBStatus(YBCPgSetForwardScan(ybScan->handle, false));

			HandleYBStatus(YBCPgExecSelect(ybScan->handle,
										   ybScan->exec_params));
			ybScan->is_exec_done = true;
		}

		/* Fetch one row. */
		HandleYBStatus(YBCPgDmlFetch(ybScan->handle,
									 tupdesc->natts,
									 (uint64_t *) values,
									 nulls,
									 &syscols,
									 &has_data));

		if (has_data)
		{
			/*
			 * Return the IndexTuple. If this is a primary key, reorder the
			 * values first as expected in the index's column order first.
			 */
			if (index->rd_index->indisprimary)
			{
				Assert(index->rd_index->indnatts <= INDEX_MAX_KEYS);

				Datum		ivalues[INDEX_MAX_KEYS];
				bool		inulls[INDEX_MAX_KEYS];

				for (int i = 0; i < index->rd_index->indnatts; i++)
				{
					AttrNumber	attno = index->rd_index->indkey.values[i];

					ivalues[i] = values[attno - 1];
					inulls[i] = nulls[attno - 1];
				}

				tuple = index_form_tuple(RelationGetDescr(index), ivalues, inulls);
				if (syscols.ybctid != NULL)
				{
					INDEXTUPLE_BASECTID(tuple) = PointerGetDatum(syscols.ybctid);
					ybcUpdateFKCache(ybScan, INDEXTUPLE_BASECTID(tuple));
				}
			}
			else
			{
				tuple = index_form_tuple(tupdesc, values, nulls);
				if (syscols.ybbasectid != NULL)
				{
					INDEXTUPLE_BASECTID(tuple) = PointerGetDatum(syscols.ybbasectid);
					ybcUpdateFKCache(ybScan, INDEXTUPLE_BASECTID(tuple));
				}

				/* Fields used by yb_index_check() */
				if (syscols.ybuniqueidxkeysuffix != NULL)
					tuple->t_ybuniqueidxkeysuffix =
						PointerGetDatum(syscols.ybuniqueidxkeysuffix);
				if (syscols.ybctid != NULL)
					tuple->t_ybindexrowybctid = PointerGetDatum(syscols.ybctid);
			}
			break;
		}
		else if (ybScan->pscan != NULL)
			ybScan->is_exec_done = false;
		else
			break;
	}
	pfree(values);
	pfree(nulls);

	return tuple;
}

static Oid
ybcCalculateIndexRelfileNodeId(Relation rel, Relation index,
							   const YbcPgPrepareParameters *params)
{
	Assert(index);
	if (!index->rd_index->indisprimary)
		return YbGetRelfileNodeId(index);
	else if (params->index_only_scan)
		return YbGetRelfileNodeId(rel);
	return InvalidOid;
}

/*
 * True if the scan involving table and index is such that the index data is
 * sharded together with the table.
 * TODO(#25940): this logic is not completely clean, as indicated by the
 * todos below.
 */
bool
YbIsScanningEmbeddedIdx(Relation table, Relation index)
{
	YbcTableProperties yb_table_properties_table;
	bool		is_embedded;

	yb_table_properties_table = YbGetTableProperties(table);

	/*
	 * There are a few cases where embedding happens.
	 * 1. System table: all system tables and indexes are specially colocated
	 *    to the sys catalog tablet.
	 * 2. Copartitioning: some indexes may use copartitioning, which shards the
	 *    table and index together.
	 */
	is_embedded = (IsSystemRelation(table) ||
				   (index && index->rd_indam->yb_amiscopartitioned));

	/*
	 * 3. Colocation: the table and index may be colocated to the same tablet:
	 *    - If ysql_enable_colocated_tables_with_tablespaces, check that the
	 *      table and index are in the same colocation tablet using
	 *      tablegroup_oid.
	 *      - TODO(#25940): index->rd_index->indisprimary seems irrelevant and
	 *        should not be a pass condition.
	 *    - Else, simply check for colocation of the table because the index
	 *      should follow the table.
	 *      - TODO(#25940): index being NULL or pk index should not be a pass
	 *        condition.
	 *    - TODO(#25940): the gflag could be turned on/off in the lifetime of
	 *      a cluster, so it shouldn't even be involved in this logic.
	 *      Everything should be validated, likely using the tablegroup_oid
	 *      check, assuming that holds even when indexes are created when the
	 *      flag is false.
	 */
	if (*YBCGetGFlags()->ysql_enable_colocated_tables_with_tablespaces)
		is_embedded |= (yb_table_properties_table->is_colocated &&
						((index && index->rd_index->indisprimary) ||
						 (index &&
						  (YbGetTableProperties(index)->tablegroup_oid ==
						   yb_table_properties_table->tablegroup_oid))));
	else
		is_embedded |= yb_table_properties_table->is_colocated;

	return is_embedded;
}

/*
 * Set up scan plan.
 * This function sets up target and bind columns for each type of scans.
 *    SELECT <Target_columns> FROM <Table> WHERE <Binds>
 *
 * 1. SequentialScan(Table) and PrimaryIndexScan(Table): index = 0
 *    - Table can be systable or usertable.
 *    - YugaByte doesn't have a separate PrimaryIndexTable. It's a special case.
 *    - Both target and bind descriptors are specified by the <Table>
 *
 * 2. IndexScan(SysTable, Index).
 *    - Target descriptor is specifed by the SysTable.
 *    - Bind descriptor is specified by the IndexTable.
 *    - For this scan, YugaByte returns a heap-tuple, which has all user's requested data.
 *
 * 3. IndexScan(UserTable, Index)
 *    - Both target and bind descriptors are specifed by the IndexTable.
 *    - For this scan, YugaByte returns an index-tuple, which has a ybctid (ROWID) to be used for
 *      querying data from the UserTable.
 *    - TODO(neil) By batching ybctid and processing it on YugaByte for all index-scans, the target
 *      for index-scan on regular table should also be the table itself (relation).
 *
 * 4. IndexOnlyScan(Table, Index)
 *    - Table can be systable or usertable.
 *    - Both target and bind descriptors are specifed by the IndexTable.
 *    - For this scan, YugaByte ALWAYS return index-tuple, which is expected by Postgres layer.
 * 5. BitmapIndexScan(Index)
 *    - Table is null because we are only interested in getting ybctids from the index.
 */
static void
ybcSetupScanPlan(bool xs_want_itup, YbScanDesc ybScan, YbScanPlan scan_plan)
{
	Relation	relation = ybScan->table;
	Relation	index = ybScan->index;
	int			i;

	memset(scan_plan, 0, sizeof(*scan_plan));

	ybScan->prepare_params.embedded_idx = YbIsScanningEmbeddedIdx(relation,
																  index);

	if (index)
	{
		YbcPgPrepareParameters *params = &ybScan->prepare_params;

		params->index_only_scan = xs_want_itup;
		params->index_relfilenode_oid =
			ybcCalculateIndexRelfileNodeId(relation, index, params);
	}

	/* Setup descriptors for target and bind. */
	if (!index || index->rd_index->indisprimary)
	{
		/*
		 * SequentialScan or PrimaryIndexScan or BitmapIndexScan on the primary index
		 * - YugaByte does not have a separate table for PrimaryIndex.
		 * - The target table descriptor, where data is read and returned, is the main table.
		 * - The binding table descriptor, whose column is bound to values, is also the main table.
		 */
		scan_plan->target_relation = relation;
		ybcLoadTableInfo(relation, scan_plan);
		ybScan->target_desc = RelationGetDescr(relation);
		scan_plan->bind_desc = RelationGetDescr(relation);
	}
	else
	{
		/*
		 * Index-Scan: SELECT data FROM UserTable WHERE rowid IN (SELECT ybctid FROM indexTable)
		 *
		 */

		if (ybScan->prepare_params.fetch_ybctids_only)
		{
			/*
			 * BitmapIndexScan
			 * - A BitmapIndexScan accesses only the index, not the main table.
			 */
			scan_plan->target_relation = index;
			ybScan->target_desc = RelationGetDescr(index);
		}
		else if (ybScan->prepare_params.index_only_scan || relation == NULL)
		{
			/*
			 * IndexOnlyScan
			 * - This special case is optimized where data is read from index table.
			 * - The target table descriptor, where data is read and returned, is the index table.
			 * - The binding table descriptor, whose column is bound to values, is also the index table.
			 */
			scan_plan->target_relation = index;
			ybScan->target_desc = RelationGetDescr(index);
		}
		else
		{
			/*
			 * IndexScan ( SysTable / UserTable)
			 * - YugaByte will use the binds to query base-ybctid in the index table, which is then used
			 *   to query data from the main table.
			 * - The target table descriptor, where data is read and returned, is the main table.
			 * - The binding table descriptor, whose column is bound to values, is the index table.
			 */
			scan_plan->target_relation = relation;
			ybScan->target_desc = RelationGetDescr(relation);
		}

		ybcLoadTableInfo(index, scan_plan);
		scan_plan->bind_desc = RelationGetDescr(index);
	}

	/*
	 * Setup bind and target attnum of ScanKey.
	 * - The target-attnum comes from the table that is being read by the scan
	 * - The bind-attnum comes from the table that is being scan by the scan.
	 *
	 * Examples:
	 * - For IndexScan(Table, Index), Table is used for targets, but Index is for binds.
	 * - For IndexOnlyScan(Table, Index), only Index is used to setup both target and bind.
	 */
	for (i = 0; i < ybScan->nkeys; i++)
	{
		ScanKey		key = ybScan->keys[i];

		/*
		 * yb_hash_code scan keys refer to DocDB's virtual hash-code column,
		 * not a real index attribute.  Top-level yb_hash_code keys are kept
		 * in ybScan->hash_code_keys; ROW-comparison subkeys stay in
		 * ybScan->keys and need this mapping skipped.  A ROW header also has
		 * InvalidAttrNumber when its first subkey is yb_hash_code.
		 */
		if (key->sk_flags & YB_SK_SEARCHHASHCODE ||
			((key->sk_flags & SK_ROW_HEADER) &&
			 key->sk_attno == InvalidAttrNumber))
		{
			ybScan->target_key_attnums[i] = InvalidAttrNumber;
			scan_plan->bind_key_attnums[i] = InvalidAttrNumber;
		}
		else if (key->sk_attno == InvalidAttrNumber)
		{
			elog(ERROR, "unexpected scan key without attribute number");
		}
		else if (!index)
		{
			/* Sequential scan */
			ybScan->target_key_attnums[i] = key->sk_attno;
			scan_plan->bind_key_attnums[i] = key->sk_attno;
		}
		else if (index->rd_index->indisprimary)
		{
			/*
			 * PrimaryIndex scan: This is a special case in YugaByte. There is no PrimaryIndexTable.
			 * The table itself will be scanned.
			 */
			ybScan->target_key_attnums[i] = scan_plan->bind_key_attnums[i] =
				index->rd_index->indkey.values[key->sk_attno - 1];
		}
		else if (ybScan->prepare_params.index_only_scan)
		{
			/*
			 * IndexOnlyScan(Table, Index) returns IndexTuple.
			 * Use the index attnum for both targets and binds.
			 */
			scan_plan->bind_key_attnums[i] = key->sk_attno;
			ybScan->target_key_attnums[i] = key->sk_attno;
		}
		else
		{
			/*
			 * IndexScan(Table, Index) returns HeapTuple.
			 * Use Table attnum for targets. Use its Index attnum for binds.
			 */
			scan_plan->bind_key_attnums[i] = key->sk_attno;
			ybScan->target_key_attnums[i] =
				index->rd_index->indkey.values[key->sk_attno - 1];
		}
	}
}

static bool
ybc_should_pushdown_op(YbScanPlan scan_plan, AttrNumber attnum, int op_strategy)
{
	const int	idx = YBAttnumToBmsIndex(scan_plan->target_relation, attnum);

	switch (op_strategy)
	{
		case BTEqualStrategyNumber:
			return bms_is_member(idx, scan_plan->key_cols);

		case BTLessStrategyNumber:
		case BTLessEqualStrategyNumber:
		case BTGreaterEqualStrategyNumber:
		case BTGreaterStrategyNumber:
			/* range key */
			return (!bms_is_member(idx, scan_plan->hash_key_cols) &&
					bms_is_member(idx, scan_plan->key_cols));

		default:
			/* TODO: support other logical operators */
			return false;
	}
}

static bool
YbIsHashCodeSearch(ScanKey key)
{
	return (key->sk_flags & YB_SK_SEARCHHASHCODE) != 0;
}

/*
 * Is this a basic (c =/</<=/>=/> value) (in)equality condition possibly on
 * hashed values?
 * TODO: The null value case (SK_ISNULL) should always evaluate to false
 *       per SQL semantics but in DocDB it will be true. So this case
 *       will require PG filtering (for null values only).
 */
static bool
YbIsBasicOpSearch(ScanKey key)
{
	return (key->sk_flags == 0 ||
			key->sk_flags == SK_ISNULL ||
			YbIsHashCodeSearch(key));
}

/*
 * Is this a null search (c IS NULL) -- same as equality cond for DocDB.
 */
static bool
YbIsSearchNull(ScanKey key)
{
	return key->sk_flags == (SK_ISNULL | SK_SEARCHNULL);
}

/*
 * Is this a not-null search (c IS NOT NULL).
 */
static bool
YbIsSearchNotNull(ScanKey key)
{
	return key->sk_flags == (SK_ISNULL | SK_SEARCHNOTNULL);
}

/*
 * Is this an array search (c = ANY(..) or c IN ..).
 */
static bool
YbIsSearchArray(ScanKey key)
{
	return key->sk_flags & SK_SEARCHARRAY;
}

static bool
YbIsRowHeader(ScanKey key)
{
	return key->sk_flags & SK_ROW_HEADER;
}

static bool
YbSearchArrayRetainNulls(ScanKey key)
{
	return key->sk_flags & YB_SK_SEARCHARRAY_RETAIN_NULLS;
}

/*
 * Is the condition never TRUE because of c {=|<|<=|>=|>} NULL, etc.?
 */
static bool
YbIsNeverTrueNullCond(ScanKey key)
{
	return ((key->sk_flags & SK_ISNULL) != 0 &&
			(key->sk_flags & (SK_SEARCHNULL | SK_SEARCHNOTNULL)) == 0);
}

static int
YbGetLengthOfKey(const ScanKey *key_ptr)
{
	if (!YbIsRowHeader(key_ptr[0]))
		return 1;

	int			length_of_key = 0;

	while (!(key_ptr[length_of_key]->sk_flags & SK_ROW_END))
		length_of_key++;

	/* We also want to include the last element. */
	length_of_key++;
	return length_of_key;
}

/*
 * Add ordinary key to ybScan.
 */
static void
ybAddOrdinaryScanKey(ScanKey key, YbScanDesc ybScan)
{
	if (ybScan->nkeys >= YB_MAX_SCAN_KEYS)
		ereport(ERROR,
				(errcode(ERRCODE_TOO_MANY_COLUMNS),
				 errmsg("cannot use more than %d predicates in a table or index scan",
						YB_MAX_SCAN_KEYS)));
	ybScan->keys[ybScan->nkeys++] = key;
}

/*
 * Extract keys and store to ybScan.
 */
static void
ybExtractScanKeys(ScanKey keys, int nkeys, YbScanDesc ybScan)
{
	for (int i = 0; i < nkeys; ++i)
	{
		ScanKey		key = &keys[i];

		if (YbIsHashCodeSearch(key))
		{
			Assert(!YbIsRowHeader(key));
			ybScan->hash_code_keys = lappend(ybScan->hash_code_keys, key);
		}
		else
		{
			ybAddOrdinaryScanKey(key, ybScan);

			/* Extract subkeys in case of row comparison. */
			if (YbIsRowHeader(key))
			{
				ScanKey		subkey = (ScanKey) key->sk_argument;

				do
				{
					ybAddOrdinaryScanKey(subkey, ybScan);
				}
				while (((subkey++)->sk_flags & SK_ROW_END) == 0);
			}
		}
	}
}

/*
 * Return whether the given conditions are unsatisfiable regardless of the
 * values in the index because of always FALSE or UNKNOWN conditions.
 */
static bool
YbIsUnsatisfiableCondition(int nkeys, ScanKey keys[])
{
	for (int i = 0; i < nkeys; ++i)
	{
		ScanKey		key = keys[i];

		/*
		 * Look for two cases:
		 * - op null
		 * - row(a, b, c) op row(null, e, f)
		 */
		if (((key->sk_strategy != InvalidStrategy &&
			  (key->sk_flags & SK_ROW_MEMBER) == 0) ||
			 (i > 0 && YbIsRowHeader(keys[i - 1]) &&
			  key->sk_flags & SK_ROW_MEMBER)) &&
			YbIsNeverTrueNullCond(key))
		{
			elog(DEBUG1, "skipping a scan due to unsatisfiable condition");
			return true;
		}
	}
	return false;
}

static bool
YbShouldPushdownScanKey(YbScanPlan scan_plan, AttrNumber attnum,
						ScanKey key)
{
	if (YbIsHashCodeSearch(key))
		return true;

	if (YbIsBasicOpSearch(key))
	{
		/* Eq strategy for hash key, eq + ineq for range key. */
		return ybc_should_pushdown_op(scan_plan, attnum, key->sk_strategy);
	}

	if (YbIsSearchNull(key))
	{
		/* Always expect InvalidStrategy for NULL search. */
		Assert(key->sk_strategy == InvalidStrategy);
		return true;
	}

	if (YbIsSearchNotNull(key))
	{
		/* Always expect InvalidStrategy for IS NOT NULL search. */
		Assert(key->sk_strategy == InvalidStrategy);
		return true;
	}

	if (YbIsSearchArray(key))
	{
		/*
		 * Only allow equal strategy here (i.e. IN .. or = ANY(..) conditions,
		 * NOT IN will generate <> which is not a supported LSM/BTREE
		 * operator, so it should not get to this point.
		 */
		return YbCanBindSearchArray(key->sk_strategy);
	}

	if (key->sk_flags & SK_ROW_MEMBER)
	{
		/* We'll recheck if this is a valid row comparison key later. */
		return true;
	}

	/* No other operators are supported. */
	return false;
}

/* int comparator for qsort() */
static int
int_compar_cb(const void *v1, const void *v2)
{
	const int  *k1 = v1;
	const int  *k2 = v2;

	if (*k1 < *k2)
		return -1;

	if (*k1 > *k2)
		return 1;

	return 0;
}

/* Use the scan-descriptor and scan-plan to setup scan key for filtering */
static void
ybcSetupScanKeys(YbScanDesc ybScan, YbScanPlan scan_plan)
{
	bool		qualified_scan_key_cols_has_ybctid = false;

	for (int i = 0; i < ybScan->nkeys; i++)
	{
		const AttrNumber attnum = scan_plan->bind_key_attnums[i];

		if (attnum == InvalidAttrNumber)
			continue;

		int			idx = YBAttnumToBmsIndex(scan_plan->target_relation, attnum);

		if (attnum == YBTupleIdAttributeNumber)
		{
			qualified_scan_key_cols_has_ybctid = true;
			scan_plan->qualified_scan_key_cols =
				bms_add_member(scan_plan->qualified_scan_key_cols, idx);
		}

		/* SeqScan may give scan keys that are not key columns. */
		bool		is_key_column = bms_is_member(idx, scan_plan->key_cols);

		if (is_key_column &&
			YbShouldPushdownScanKey(scan_plan, attnum, ybScan->keys[i]))
		{
			scan_plan->qualified_scan_key_cols =
				bms_add_member(scan_plan->qualified_scan_key_cols, idx);
		}
	}

	/*
	 * TODO(#30756): currently, conditions on hash keys are all or nothing:
	 * either all hash keys have a condition bound or none of them.
	 */
	if (!bms_is_subset(scan_plan->hash_key_cols,
					   scan_plan->qualified_scan_key_cols))
	{
		/* TODO(#11881): delete only hash key cols in all cases. */
		if (ybScan->hash_code_keys != NIL ||
			qualified_scan_key_cols_has_ybctid)
		{
			scan_plan->qualified_scan_key_cols =
				bms_del_members(scan_plan->qualified_scan_key_cols,
								scan_plan->hash_key_cols);
		}
		else
		{
			bms_free(scan_plan->qualified_scan_key_cols);
			scan_plan->qualified_scan_key_cols = NULL;
		}
	}
}

static bool
YbNeedTupleRangeCheck(Datum value, TupleDesc bind_desc,
					  int key_length, AttrNumber bind_key_attnums[])
{
	Oid			tupType = HeapTupleHeaderGetTypeId(DatumGetHeapTupleHeader(value));
	Oid			tupTypmod = HeapTupleHeaderGetTypMod(DatumGetHeapTupleHeader(value));
	TupleDesc	val_tupdesc = lookup_rowtype_tupdesc(tupType, tupTypmod);
	bool		need_check = false;

	for (int i = 0; i < key_length; i++)
	{
		Oid			val_type = ybc_get_atttypid(val_tupdesc, i + 1);
		Oid			column_type = ybc_get_atttypid(bind_desc,
												   bind_key_attnums[i]);

		if (YbShouldRecheckEquality(column_type, val_type))
		{
			need_check = true;
			break;
		}
	}
	ReleaseTupleDesc(val_tupdesc);
	return need_check;
}

static bool
YbIsTupleInRange(Datum value, TupleDesc bind_desc,
				 int key_length, AttrNumber bind_key_attnums[])
{
	Oid			tupType = HeapTupleHeaderGetTypeId(DatumGetHeapTupleHeader(value));
	Oid			tupTypmod = HeapTupleHeaderGetTypMod(DatumGetHeapTupleHeader(value));
	TupleDesc	val_tupdesc = lookup_rowtype_tupdesc(tupType, tupTypmod);
	Datum		datum_values[val_tupdesc->natts];
	bool		datum_nulls[val_tupdesc->natts];

	HeapTupleData tuple;

	ItemPointerSetInvalid(&(tuple.t_self));
	tuple.t_tableOid = InvalidOid;
	tuple.t_len = HeapTupleHeaderGetDatumLength(value);
	tuple.t_data = DatumGetHeapTupleHeader(value);
	heap_deform_tuple(&tuple, val_tupdesc,
					  datum_values, datum_nulls);
	bool		is_in_range = true;

	for (int i = 0; i < key_length; i++)
	{
		Datum		val = datum_values[i];
		Oid			val_type = ybc_get_atttypid(val_tupdesc, i + 1);
		Oid			column_type = ybc_get_atttypid(bind_desc,
												   bind_key_attnums[i]);

		if (YbIsValueOutOfRange(column_type, val_type, val))
		{
			is_in_range = false;
			break;
		}
	}
	ReleaseTupleDesc(val_tupdesc);
	return is_in_range;
}

/*
 * We require compatible column type and value type to avoid misinterpreting the value Datum
 * using a column type that can cause wrong scan results. Returns true if the column type
 * and value type are compatible.
 */
static bool
YbCheckScanTypes(YbScanDesc ybScan, YbScanPlan scan_plan, int i)
{
	ScanKey		key = ybScan->keys[i];
	Oid			valtypid = key->sk_subtype;

	/*
	 * TODO(jason): this RECORDOID logic is hacky.  It essentially skips the
	 * whole check.  This should only arise from the (SK_ROW_HEADER |
	 * SK_SEARCHARRAY) case, and in that case, this call should be avoided to
	 * begin with since scan_plan->bind_key_attnums is irrelevant.  Or rather,
	 * bind_key_attnums usage should be completely reworked to not be used in
	 * all cases where SK_ROW_HEADER is involved.
	 */
	Oid			atttypid = (valtypid == RECORDOID ?
							RECORDOID :
							ybc_get_atttypid(scan_plan->bind_desc,
											 scan_plan->bind_key_attnums[i]));

	Assert(OidIsValid(atttypid));

	/*
	 * Example: CREATE TABLE t1(c0 REAL, c1 TEXT, PRIMARY KEY(c0 asc));
	 *          INSERT INTO t1(c0, c1) VALUES(0.4, 'SHOULD BE IN RESULT');
	 *          SELECT ALL t1.c1 FROM t1 WHERE ((0.6)>(t1.c0));
	 * Internally, c0 has float4 type, 0.6 has float8 type. If we bind 0.6 directly with
	 * column c0, float8 0.6 will be misinterpreted as float4. However, casting to float4
	 * may lose precision. Here we simply do not bind a key when there is a type mismatch
	 * by leaving start_key[idx] and end_key[idx] as NULL. For the following cases
	 * we assume that Postgres ensures there is no concern for type mismatch.
	 * (1) value type is not a valid type id
	 * (2) InvalidStrategy (for IS NULL)
	 * (3) value type is a polymorphic pseudotype
	 */
	return (!OidIsValid(valtypid) ||
			key->sk_strategy == InvalidStrategy ||
			YbIsScanCompatible(atttypid, valtypid,
							   !YbIsRowHeader(key) && !YbIsSearchArray(key),
							   key->sk_argument) ||
			IsPolymorphicType(valtypid));
}

/*
 * Return whether some scan key is an equality to an integer that its column's
 * type cannot hold.  The keys are ANDed, so no row matches such a scan,
 * whether or not the key could bind.  Only a plain scalar key qualifies, not a
 * NULL, IN array, row comparison, or hash code key.
 */
static bool
ybHasOutOfRangeEquality(YbScanDesc ybScan, YbScanPlan scan_plan)
{
	for (int i = 0; i < ybScan->nkeys; i += YbGetLengthOfKey(&ybScan->keys[i]))
	{
		ScanKey		key = ybScan->keys[i];
		Oid			col_typid;

		if (key->sk_strategy != BTEqualStrategyNumber || key->sk_flags != 0 ||
			!OidIsValid(key->sk_subtype))
			continue;
		col_typid = ybc_get_atttypid(scan_plan->bind_desc,
									 scan_plan->bind_key_attnums[i]);
		if (YbIsValueOutOfRange(col_typid, key->sk_subtype, key->sk_argument))
			return true;
	}
	return false;
}

/*
 * Per-column fold state used by ybBindOrdinaryScanKeys to merge all
 * same-column conditions (equality, inequality, SAOP, IS (NOT) NULL)
 * into a single final type for that column.
 *
 * Transitions occur as conditions are folded in: for example, encountering
 * an equality when the state is YB_FOLD_SAOP promotes to YB_FOLD_EQUALITY
 * (after verifying the equality value is in the array).  Contradictions
 * (e.g. equality outside an inequality range) cause early return.
 *
 * Which fields are applied depends on the final resolved type:
 *
 *   YB_FOLD_NONE         - none
 *   YB_FOLD_EQUALITY     - eq_value
 *   YB_FOLD_IS_NULL      - none
 *   YB_FOLD_IS_NOT_NULL  - none
 *   YB_FOLD_RANGE        - start_key / end_key
 *   YB_FOLD_SAOP         - saop_base_idx, saop_extra_idxs, saop_count, and
 *                          (optionally) start_key / end_key when inequality
 *                          bounds were accumulated before the state became
 *                          SAOP.  Those bounds are then used to cull array
 *                          elements at bind time.
 *
 * Non-applied fields may remain populated as a side effect of an earlier
 * transition.  For example, if the state was YB_FOLD_RANGE and then got
 * promoted to YB_FOLD_EQUALITY, start_key / end_key will still hold the
 * old bounds but are no longer read.  Callers must consult `type` to
 * decide which fields to use.
 */
typedef enum
{
	YB_FOLD_NONE = 0,
	YB_FOLD_EQUALITY,
	YB_FOLD_IS_NULL,
	YB_FOLD_SAOP,
	YB_FOLD_RANGE,
	YB_FOLD_IS_NOT_NULL
} YbColFoldType;

typedef struct
{
	/* Final fold type after merging all conditions */
	YbColFoldType type;

	/* Equality-bound value */
	Datum		eq_value;

	/*
	 * Inequality bounds. NULL when no lower / upper bound exists.
	 * Bound value, inclusivity, comparison function, and collation
	 * are all derived from the scan key.
	 */
	ScanKey		start_key;
	ScanKey		end_key;

	/* Index into ybScan->keys[] of the first same-column SAOP. */
	int			saop_base_idx;
	/*
	 * Indices of additional same-column SAOPs to intersect with the base.
	 * Palloc'd of size nkeys - 1 when second SAOP is encountered.
	 */
	int		   *saop_extra_idxs;
	/* Total number of SAOPs recorded */
	int			saop_count;
} YbColFoldState;

static bool
YbBindRowComparisonKeys(YbScanDesc ybScan, YbScanPlan scan_plan,
						int skey_index, YbColFoldState fold[],
						bool is_for_precheck)
{
	Relation	index = ybScan->index;
	int			length_of_key = YbGetLengthOfKey(&ybScan->keys[skey_index]);

	ScanKey		header_key = ybScan->keys[skey_index];

	ScanKey    *subkeys = &ybScan->keys[skey_index + 1];

	/*
	 * We can only push down a contiguous index-key prefix using the same
	 * comparison operation.
	 *
	 * A leading yb_hash_code subkey (sk_attno = InvalidAttrNumber,
	 * YB_SK_SEARCHHASHCODE flag) is encoded as the first PgGate row-bound
	 * value, followed by the matching hash/range key column prefix.
	 */
	bool		is_hash_index = (index->rd_indoption[0] & INDOPTION_HASH) != 0;

	int			strategy = header_key->sk_strategy;
	int			subkey_count = length_of_key - 1;
	int			first_key_subkey = 0;

	if (is_hash_index)
	{
		Assert(subkey_count > 0);

		if (!YbIsHashCodeSearch(subkeys[0]))
			return true;

		/*
		 * Hash row bounds are encoded as DocKey bounds, which can be
		 * disabled by the AutoFlag-backed GUC.
		 */
		if (!yb_allow_dockey_bounds)
			return true;

		first_key_subkey = 1;
	}

	bool		is_direction_asc =
		is_hash_index ||
		!(index->rd_indoption[subkeys[0]->sk_attno - 1] &
		  INDOPTION_DESC);

	int			max_pushdown_subkey_count =
		Min(subkey_count, index->rd_index->indnkeyatts + first_key_subkey);

	Assert(max_pushdown_subkey_count >= first_key_subkey);

	int			pushdown_subkey_count = first_key_subkey;

	for (; pushdown_subkey_count != max_pushdown_subkey_count;
		 ++pushdown_subkey_count)
	{
		ScanKey		key = subkeys[pushdown_subkey_count];

		/*
		 * Make sure that the same comparator is applied to
		 * all subkeys.
		 */
		if (strategy != key->sk_strategy)
			break;

		/* Make sure that the specified keys are contiguous. */
		if (key->sk_attno != pushdown_subkey_count + 1 - first_key_subkey)
			break;

		if (YbIsHashCodeSearch(key))
			break;

		bool		asc =
			(index->rd_indoption[key->sk_attno - 1] & INDOPTION_DESC) == 0;

		if (strategy != BTEqualStrategyNumber && asc != is_direction_asc)
			break;

		/*
		 * The pushed-down subkey bound constant is re-encoded using the index
		 * column's type (see YBCNewConstant below).  A cross-type comparison
		 * whose argument does not fit that column type (e.g. an out-of-int4
		 * range int8 constant against an int4 column) would be silently
		 * truncated, producing a wrong bound for the DocDB scan.
		 * This mirrors the YbCheckScanTypes guard applied to scalar keys.
		 */
		{
			AttrNumber	attnum =
				scan_plan->bind_key_attnums[skey_index + 1 + pushdown_subkey_count];
			Oid			col_typid =
				ybc_get_atttypid(scan_plan->bind_desc, attnum);

			if (OidIsValid(key->sk_subtype) &&
				!YbIsScanCompatible(col_typid, key->sk_subtype,
									true /* is_value_scalar */ ,
									key->sk_argument))
				break;
		}
	}

	bool		needs_recheck = true;

	if (pushdown_subkey_count <= first_key_subkey)
		return needs_recheck;

	if (is_for_precheck)
		return needs_recheck;

	YbcPgExpr  *col_values = palloc(sizeof(YbcPgExpr) *
									pushdown_subkey_count);

	if (is_hash_index)
	{
		ScanKey		hash_key = subkeys[0];

		col_values[0] = YBCNewConstant(ybScan->handle,
									   INT4OID,
									   hash_key->sk_collation,
									   hash_key->sk_argument,
									   false);
	}

	/*
	 * Prepare upper/lower bound tuples determined from this
	 * clause for bind. Care must be taken in the case
	 * that key columns in the index are ordered
	 * differently from each other. For example, consider
	 * if the underlying index has key
	 * (r1 ASC, r2 DESC, r3 ASC) and we are dealing with
	 * a clause like (r1, r2, r3) <= (40, 35, 12).
	 * We cannot simply bind (40, 35, 12) as an upper bound
	 * as that will miss tuples such as (40, 32, 0).
	 * Instead we must push down (40, Inf, 12) in this case
	 * for correctness. (Note that +Inf in this context
	 * is higher in STORAGE order than all other values not
	 * necessarily logical order, similar to the role of
	 * docdb::ValueType::kHighest.
	 */

	bool		gt = (strategy == BTGreaterEqualStrategyNumber ||
					  strategy == BTGreaterStrategyNumber);

	bool		is_inclusive = (strategy != BTGreaterStrategyNumber &&
								strategy != BTLessStrategyNumber);

	/* Whether or not the RHS values make up a DocDB upper bound */
	bool		is_upper_bound = gt ^ is_direction_asc;

	for (int subkey_index = first_key_subkey;
		 subkey_index < pushdown_subkey_count;
		 ++subkey_index)
	{
		ScanKey		current = subkeys[subkey_index];

		AttrNumber	attnum =
			scan_plan->bind_key_attnums[skey_index + 1 + subkey_index];

		col_values[subkey_index] =
			YBCNewConstant(ybScan->handle,
						   ybc_get_atttypid(scan_plan->bind_desc,
											attnum),
						   current->sk_collation,
						   current->sk_argument,
						   (current->sk_flags & SK_ISNULL) != 0 /* is_null */ );

		/*
		 * PgGate rejects IS NOT NULL binds on partition columns, and
		 * the full row comparison remains rechecked by Postgres.
		 */
		if (subkey_index == 0)
		{
			/* passing attnum here not current->sk_attno */
			int att_idx = YBAttnumToBmsIndex(scan_plan->target_relation, attnum);

			if (fold[att_idx].type == YB_FOLD_NONE)
				fold[att_idx].type = YB_FOLD_IS_NOT_NULL;
		}
	}

	if (is_upper_bound || strategy == BTEqualStrategyNumber)
	{
		HandleYBStatus(YBCPgDmlAddRowUpperBound(ybScan->handle,
												pushdown_subkey_count,
												col_values,
												is_inclusive));
	}

	if (!is_upper_bound || strategy == BTEqualStrategyNumber)
	{
		HandleYBStatus(YBCPgDmlAddRowLowerBound(ybScan->handle,
												pushdown_subkey_count,
												col_values,
												is_inclusive));
	}

	return needs_recheck;
}

static Datum
YbGetArrayConst(ScanKey *keys)
{
	/*
	 * Get array from keys.  See skey.h and ybExtractScanKeys for layout
	 * details.
	 */
	if (YbIsRowHeader(*keys))
		return (*(++keys))->sk_argument;
	return (*keys)->sk_argument;
}

/*
 * Fold two unique sorted Datum arrays by intersecting.
 *
 * The intersection is written in place at the front of dst. Underlying memory
 * allocation and pointer are preserved. The new element count is returned.
 */
static int
ybIntersectSortedArrays(Datum *dst, int dst_len, Datum *src, int src_len,
						FmgrInfo *cmp_fn, Oid collation)
{
	int			dst_iter = 0,
				src_iter = 0,
				new_elem_count = 0;

	while (dst_iter < dst_len && src_iter < src_len)
	{
		int32		cmp = DatumGetInt32(FunctionCall2Coll(cmp_fn,
														 collation,
														 dst[dst_iter],
														 src[src_iter]));

		if (cmp == 0)
		{
			dst[new_elem_count++] = dst[dst_iter];
			dst_iter++;
			src_iter++;
		}
		else if (cmp < 0)
			dst_iter++;
		else
			src_iter++;
	}
	return new_elem_count;
}

/*
 * Check whether a scalar Datum is present in a SAOP scan key's array.
 */
static bool
ybIsValueInArray(Datum value, ScanKey saop_key, Datum array_const)
{
	ArrayType  *arrayval = DatumGetArrayTypeP(array_const);
	int16		elmlen;
	bool		elmbyval;
	char		elmalign;
	Datum	   *elem_values;
	bool	   *elem_nulls;
	int			num_elems;
	bool		found = false;

	get_typlenbyvalalign(ARR_ELEMTYPE(arrayval),
						 &elmlen, &elmbyval, &elmalign);
	deconstruct_array(arrayval, ARR_ELEMTYPE(arrayval),
					  elmlen, elmbyval, elmalign,
					  &elem_values, &elem_nulls, &num_elems);

	for (int i = 0; i < num_elems; i++)
	{
		if (elem_nulls[i])
			continue;
		if (DatumGetBool(FunctionCall2Coll(&saop_key->sk_func,
										   saop_key->sk_collation,
										   value, elem_values[i])))
		{
			found = true;
			break;
		}
	}

	pfree(elem_values);
	pfree(elem_nulls);
	return found;
}

typedef struct
{
	FmgrInfo   *cmp_fn;
	Oid			collation;
} YbSortArrayContext;

/* qsort_arg comparator for ybSortAndUniqArrayElements */
static int
ybCompareArrayElements(const void *a, const void *b, void *arg)
{
	Datum		da = *((const Datum *) a);
	Datum		db = *((const Datum *) b);
	YbSortArrayContext *cxt = (YbSortArrayContext *) arg;

	return DatumGetInt32(FunctionCall2Coll(cxt->cmp_fn,
										   cxt->collation,
										   da, db));
}

/*
 * Sort array elements ascending and eliminate duplicates.  Returns the
 * resulting number of elements.  Based on _bt_sort_array_elements.
 */
static int
ybSortAndUniqArrayElements(Datum *elems, int nelems,
						   FmgrInfo *cmp_fn, Oid collation)
{
	YbSortArrayContext cxt;

	if (nelems <= 1)
		return nelems;			/* no work to do */

	cxt.cmp_fn = cmp_fn;
	cxt.collation = collation;
	qsort_arg(elems, nelems, sizeof(Datum), ybCompareArrayElements, &cxt);
	return qunique_arg(elems, nelems, sizeof(Datum),
					   ybCompareArrayElements, &cxt);
}

/*
 * Given an array, cull it by removing unsatisfiable and duplicate elements.
 *
 * Out params:
 * - scalar_null_bound: for scalar (non-row) arrays, whether a null element was
 *   found and NULLs are to be retained
 * - culled_elem_values: palloc'd culled array as a C-array of Datums
 * - culled_num_elems: culled array size
 *
 * Notable params:
 * - cmp_fn: element comparator.  Must be valid.
 * - fold_state: accumulated bounds and saop indices used to truncate and merge
 *   SAOP element arrays.  NULL when the key is a row array, or if there were
 *   no accumulated fold information.
 *
 * Returns false if the array is culled to zero elements and NULL is not bound.
 * Caller is still expected to pfree culled_elem_values in this case.
 */
static bool
YbCullArray(ArrayType *arrayval,
			ScanKey key,
			TupleDesc bind_desc,
			FmgrInfo *cmp_fn,
			bool is_row,
			int row_nkeys, AttrNumber *row_attnums,
			Oid scalar_col_typid, Oid scalar_val_typid,
			YbColFoldState *fold_state,
			bool *scalar_null_bound,
			Datum **culled_elem_values,
			int *culled_num_elems)
{
	int16		elmlen;
	bool		elmbyval;
	char		elmalign;
	Datum	   *elem_values;
	bool	   *elem_nulls;
	int			num_elems;

	get_typlenbyvalalign(ARR_ELEMTYPE(arrayval),
						 &elmlen, &elmbyval, &elmalign);

	deconstruct_array(arrayval,
					  ARR_ELEMTYPE(arrayval),
					  elmlen, elmbyval, elmalign,
					  &elem_values, &elem_nulls, &num_elems);
	*culled_elem_values = elem_values;

	int			num_valid = 0;
	bool		retain_nulls = YbSearchArrayRetainNulls(key);

	/*
	 * Filter out nulls and out-of-range elements since they'll never match.
	 *
	 * Four cases for nulls:
	 * - is_row=t, retain_nulls=t: save the value (which is a row that contains
	 *   null(s))
	 * - is_row=t, retain_nulls=f: ignore (this value cannot match)
	 * - is_row=f, retain_nulls=t: save the fact that a null was encountered
	 *   (as any further nulls encoutered are just duplicates)
	 * - is_row=f, retain_nulls=f: ignore (this value cannot match)
	 */
	if (is_row)
	{
		/*
		 * To speed up the common case, cache whether we need to do any value
		 * out-of-range checks on the elements.  Each value row has the same
		 * types as the first value row, so looking at the first value row is
		 * sufficient.
		 */
		bool row_should_check_range = (num_elems > 0 &&
									   YbNeedTupleRangeCheck(elem_values[0],
															 bind_desc,
															 row_nkeys,
															 row_attnums));

		for (int i = 0; i < num_elems; i++)
		{
			bool		row_has_nulls =
				HeapTupleHeaderHasNulls(DatumGetHeapTupleHeader(elem_values[i]));

			/*
			 * For rows, we use row_has_nulls instead of elem_nulls.
			 */
			Assert(!elem_nulls[i]);

			if (!retain_nulls && row_has_nulls)
				continue;

			if (row_should_check_range)
			{
				/*
				 * is_row has two cases:
				 * - BNL: never sets YB_SK_SEARCHARRAY_RETAIN_NULLS
				 * - INSERT ON CONFLICT batching: never needs tuple in range
				 *   check
				 * Hence, the following assert.
				 */
				Assert(!row_has_nulls);

				if (!YbIsTupleInRange(elem_values[i],
									  bind_desc,
									  row_nkeys,
									  row_attnums))
					continue;
			}

			elem_values[num_valid++] = elem_values[i];
		}
	}
	else
	{
		for (int i = 0; i < num_elems; i++)
		{
			if (elem_nulls[i])
			{
				if (retain_nulls)
					*scalar_null_bound = true;
				continue;
			}

			if (YbIsValueOutOfRange(scalar_col_typid, scalar_val_typid,
									elem_values[i]))
				continue;

			if (fold_state)
			{
				/* Drop array elements that are below the lower range bound. */
				if (fold_state->start_key &&
					!DatumGetBool(FunctionCall2Coll(&fold_state->start_key->sk_func,
													fold_state->start_key->sk_collation,
													elem_values[i],
													fold_state->start_key->sk_argument)))
					continue;

				/* Drop array elements that are above the upper range bound. */
				if (fold_state->end_key &&
					!DatumGetBool(FunctionCall2Coll(&fold_state->end_key->sk_func,
													fold_state->end_key->sk_collation,
													elem_values[i],
													fold_state->end_key->sk_argument)))
					continue;
			}

			elem_values[num_valid++] = elem_values[i];
		}
	}

	pfree(elem_nulls);

	/*
	 * If there are no non-nulls, and binding to NULL is not required, the scan
	 * qual is unsatisfiable.
	 */
	if (num_valid == 0 && !(!is_row && *scalar_null_bound))
		return false;

	/*
	 * Sort the non-null elements and eliminate any duplicates.  A scalar IN
	 * bind reaches DocDB's scan options as given, and DocDB requires those
	 * sorted and duplicate-free.  The caller's intersection also requires all
	 * arrays in the same order.  Sort ascending whatever the column's ASC or
	 * DESC sorting type is, since DocDB derives the physical option order
	 * itself from that sorting type and the scan direction.
	 */
	*culled_num_elems = ybSortAndUniqArrayElements(elem_values, num_valid,
												   cmp_fn,
												   key->sk_collation);

	return true;
}

/*
 * Bind scalar array ops and row array ops.
 *
 * In/out params:
 * - is_column_bound: tracks binding state for each column
 * - is_column_eq_or_in_bound: set for the column of a plain scalar IN that
 *   actually got bound, the ybctid batch bind included
 *
 * Out params:
 * - bail_out: set true when an empty array or contradiction makes the scan
 *   unsatisfiable, results in early return
 *
 * Notable params:
 * - skey_index: the scan key index we are focusing on
 * - fold_state: accumulated bounds and saop indices used to truncate and merge
 *   SAOP element arrays.  NULL when the key is a row array, or if there were
 *   no accumulated fold information.
 */
static void
YbBindSearchArray(YbScanDesc ybScan, YbScanPlan scan_plan,
				  int skey_index, bool is_for_precheck,
				  YbColFoldState *fold_state,
				  bool is_column_bound[],
				  bool is_column_eq_or_in_bound[],
				  bool *bail_out)
{
	/* based on _bt_preprocess_array_keys() */
	ArrayType  *arrayval;
	int			num_elems;
	Datum	   *elem_values;
	ScanKey		key = ybScan->keys[skey_index];
	AttrNumber	scalar_attnum = scan_plan->bind_key_attnums[skey_index];
	Relation	relation = ybScan->table;

	*bail_out = false;

	bool		is_row = false;
	int			row_nkeys;
	AttrNumber *row_attnums;
	Oid			scalar_col_typid;
	Oid			scalar_val_typid;
	bool		scalar_null_bound;

	if (YbIsRowHeader(key))
	{
		Bitmapset  *newly_bound_idxs = NULL;
		int			bound_idx;

		/*
		 * Get num subkeys and their attnums in this rowkey (exclude header).
		 * See skey.h and ybExtractScanKeys for layout details.
		 */
		is_row = true;
		row_nkeys = YbGetLengthOfKey(&ybScan->keys[skey_index]) - 1;
		row_attnums = &scan_plan->bind_key_attnums[skey_index + 1];

		/* If any column is already bound, give up. */
		for (int row_idx = 0; row_idx < row_nkeys; row_idx++)
		{
			bound_idx = YBAttnumToBmsIndex(relation, row_attnums[row_idx]);

			if (is_column_bound[bound_idx])
			{
				ybScan->needs_recheck = true;
				return;
			}

			newly_bound_idxs = bms_add_member(newly_bound_idxs, bound_idx);
		}

		/*
		 * All columns are bindable: mark them as bound before proceeding to
		 * bind them.
		 */
		while ((bound_idx = bms_first_member(newly_bound_idxs)) >= 0)
		{
			is_column_bound[bound_idx] = true;
		}

		bms_free(newly_bound_idxs);
	}
	else
	{
		scalar_col_typid = ybc_get_atttypid(scan_plan->bind_desc,
											scalar_attnum);
		scalar_val_typid = key->sk_subtype;
		scalar_null_bound = false;
		Assert(!is_column_bound[YBAttnumToBmsIndex(relation, scalar_attnum)]);
		is_column_bound[YBAttnumToBmsIndex(relation, scalar_attnum)] = true;
	}

	/*
	 * Resolve the element comparator once for this key: the per-array sort in
	 * YbCullArray and the SAOP intersection below must use the same ordering.
	 * Key it off the element type (sk_subtype) instead of the index opfamily
	 * because DocDB needs the array in the order its own key encoding induces,
	 * and that encoding follows the type, the column collation (which index
	 * collation matching keeps equal to sk_collation), and the column's
	 * sorting type, with no notion of opclasses.
	 */
	TypeCacheEntry *typentry = lookup_type_cache(key->sk_subtype,
												 TYPECACHE_CMP_PROC_FINFO);
	FmgrInfo   *cmp_fn = &typentry->cmp_proc_finfo;

	/*
	 * A type with no default comparator leaves cmp_fn invalid.  Such a key is
	 * recheck-only: its arrays cannot be sorted for binding nor intersected,
	 * so bind nothing and let recheck enforce the whole condition.  This is
	 * decided before the precheck return, so precheck and execution agree.
	 */
	if (!OidIsValid(cmp_fn->fn_oid))
	{
		ybScan->needs_recheck = true;
		return;
	}

	if (is_for_precheck)
		return;

	arrayval = DatumGetArrayTypeP(YbGetArrayConst(&ybScan->keys[skey_index]));
	Assert(key->sk_subtype == ARR_ELEMTYPE(arrayval));
	if (!YbCullArray(arrayval,
					 key,
					 scan_plan->bind_desc,
					 cmp_fn,
					 is_row,
					 row_nkeys, row_attnums,
					 scalar_col_typid, scalar_val_typid,
					 is_row ? NULL : fold_state,
					 &scalar_null_bound,
					 &elem_values,
					 &num_elems))
	{
		*bail_out = true;
		pfree(elem_values);
		return;
	}

	/*
	 * SAOP intersection: when the fold state records additional
	 * same-column SAOPs of the same subtype, cull each extra array
	 * against the fold bounds and intersect it into the primary array's
	 * element list.
	 */
	if (!is_row && fold_state != NULL && fold_state->saop_count > 1)
	{
		for (int j = 0; j < fold_state->saop_count - 1 && num_elems > 0; j++)
		{
			ScanKey		fold_key = ybScan->keys[fold_state->saop_extra_idxs[j]];
			ArrayType  *fold_arrayval;
			int			fold_nelems;
			Datum	   *fold_elems;
			bool		fold_null = false;

			fold_arrayval = DatumGetArrayTypeP(YbGetArrayConst(&fold_key));

			if (!YbCullArray(fold_arrayval,
							 fold_key,
							 scan_plan->bind_desc,
							 cmp_fn,
							 false,
							 0, NULL,
							 scalar_col_typid, scalar_val_typid,
							 fold_state,
							 &fold_null,
							 &fold_elems,
							 &fold_nelems))
			{
				*bail_out = true;
				pfree(elem_values);
				pfree(fold_elems);
				return;
			}

			num_elems = ybIntersectSortedArrays(elem_values,
												num_elems,
												fold_elems,
												fold_nelems,
												cmp_fn,
												key->sk_collation);

			pfree(fold_elems);
		}

		if (num_elems == 0)
		{
			*bail_out = true;
			pfree(elem_values);
			return;
		}
	}

	if (is_row)
	{
		ybcBindTupleExprCondIn(ybScan, scan_plan->bind_desc,
							   row_nkeys, row_attnums,
							   num_elems, elem_values);
	}
	else if (scalar_attnum == YBTupleIdAttributeNumber)
		YBCPgBindYbctids(ybScan->handle, num_elems, elem_values);
	else
		ybcBindColumnCondIn(ybScan, scan_plan->bind_desc,
							scalar_attnum, num_elems,
							elem_values, scalar_null_bound);

	/*
	 * A ROW IN logically pins each member column per stream, but
	 * ybcBindTupleExprCondIn binds it as one condition over the member
	 * columns together: none of them, whatever the member order, gets
	 * an equality value or a scalar IN list of its own, so none
	 * qualifies for is_column_eq_or_in_bound.  Revisit if the planner
	 * ever produces merge plans over a ROW IN.
	 */
	if (!is_row)
		is_column_eq_or_in_bound[YBAttnumToBmsIndex(relation, scalar_attnum)] =
			true;

	pfree(elem_values);
}

/*
 * Fold a new inequality scankey into the accumulated bound on one side,
 * then check for contradiction with the bound on the other side.
 *
 * is_lower_bound selects which side to update: true for the lower (start_key)
 * bound, false for the upper (end_key) bound.
 */
static bool
YbFoldInequalityBound(YbColFoldState *fs, ScanKey key, bool is_lower_bound)
{
	ScanKey    *bound = is_lower_bound ? &fs->start_key : &fs->end_key;

	/* All scan keys on the same column must share the same collation. */
	Assert(!fs->start_key || key->sk_collation == fs->start_key->sk_collation);
	Assert(!fs->end_key || key->sk_collation == fs->end_key->sk_collation);

	if (*bound)
	{
		bool		existing_bound_tighter =
			DatumGetBool(FunctionCall2Coll(&key->sk_func,
										   key->sk_collation,
										   (*bound)->sk_argument,
										   key->sk_argument));

		if (!existing_bound_tighter)
			*bound = key;
	}
	else
		*bound = key;

	/* Contradiction check once both sides exist. */
	if (fs->start_key && fs->end_key)
	{
		/*
		 * Each check runs one side's value through the other side's
		 * comparator (which may be strict or non-strict) to verify the
		 * bounds don't cross.
		 */
		bool		start_satisfies_end =
			DatumGetBool(FunctionCall2Coll(&fs->end_key->sk_func,
										   key->sk_collation,
										   fs->start_key->sk_argument,
										   fs->end_key->sk_argument));
		bool		end_satisfies_start =
			DatumGetBool(FunctionCall2Coll(&fs->start_key->sk_func,
										   key->sk_collation,
										   fs->end_key->sk_argument,
										   fs->start_key->sk_argument));

		if (!start_satisfies_end || !end_satisfies_start)
			return false;
	}
	return true;
}

/*
 * Map a merge scan stream key column to its bind relation attribute, the same
 * way ybcSetupScanPlan maps scan keys: the base relation column for a primary
 * key scan, the index attribute otherwise.
 */
static AttrNumber
ybMergeScanStreamColAttnum(Relation index,
						   const YbMergeScanStreamColInfo *info)
{
	Assert(index);
	return (index->rd_index->indisprimary ?
			index->rd_index->indkey.values[info->indexcol] :
			info->indexcol + 1);
}

/*
 * The merge scan info of a scan, or NULL if there is no scan or it is not a
 * merge scan.
 */
static YbMergeScanInfo *
ybGetMergeScanInfo(Scan *scan)
{
	if (!scan)
		return NULL;
	if (IsA(scan, IndexScan))
		return ((IndexScan *) scan)->yb_merge_scan_info;
	if (IsA(scan, IndexOnlyScan))
		return ((IndexOnlyScan *) scan)->yb_merge_scan_info;
	return NULL;
}

/*
 * Verify that every index column the planner declared in
 * yb_merge_scan_info->stream_cols got a usable bound condition: a single
 * equality value or a plain scalar IN list.  The merge scan would silently
 * return missing or misordered rows otherwise, so raise an error.
 *
 * If the executor ever turns an unbindable index condition into a filter
 * inside the per-stream storage request, which runs before the streams are
 * merged, this check must accept such a filter on the column.
 */
static void
ybValidateMergeScanBinds(YbScanDesc ybScan, YbScanPlan scan_plan,
						 YbMergeScanInfo *yb_merge_scan_info,
						 bool is_column_eq_or_in_bound[], int max_idx)
{
	ListCell   *lc;
	List	   *unconditioned = NIL;
	List	   *conditioned = NIL;

	/*
	 * Check the columns without a condition first.  When a hash column lacks
	 * one, ybcSetupScanKeys leaves every hash column unbound, and the error
	 * should name the column that lacks it.
	 */
	foreach(lc, yb_merge_scan_info->stream_cols)
	{
		YbMergeScanStreamColInfo *info =
			lfirst_node(YbMergeScanStreamColInfo, lc);

		if (info->clause)
			conditioned = lappend(conditioned, info);
		else
			unconditioned = lappend(unconditioned, info);
	}

	foreach(lc, list_concat(unconditioned, conditioned))
	{
		YbMergeScanStreamColInfo *info =
			lfirst_node(YbMergeScanStreamColInfo, lc);
		AttrNumber	attnum = ybMergeScanStreamColAttnum(ybScan->index, info);
		int			idx = YBAttnumToBmsIndex(scan_plan->target_relation,
											 attnum);

		if (idx < max_idx && is_column_eq_or_in_bound[idx])
			continue;

		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("merge scan stream key column \"%s\" has no usable bound condition",
						NameStr(TupleDescAttr(scan_plan->bind_desc,
											  attnum - 1)->attname)),
				 errdetail("The chosen query plan is not executable as declared. This is a bug."),
				 errhint("As a workaround, disable merge scan with \"SET yb_max_merge_scan_streams = 0\".")));
	}
}

/*
 * Use the scan-descriptor and scan-plan to setup binds for the queryplan.
 */
static bool
ybBindOrdinaryScanKeys(YbScanDesc ybScan, YbScanPlan scan_plan, Scan *scan,
					   bool is_for_precheck)
{
	Relation	relation = scan_plan->target_relation;

	/*
	 * Set up the arrays to store the search intervals for each PG/YSQL
	 * attribute (i.e. DocDB column).
	 * The size of the arrays will be based on the max attribute
	 * number used in the query but, as usual, offset to account for the
	 * negative attribute numbers of system attributes.
	 */
	int			max_idx = 0;

	for (int i = 0; i < ybScan->nkeys; i++)
	{
		int			idx = YBAttnumToBmsIndex(relation, scan_plan->bind_key_attnums[i]);

		if (max_idx < idx && bms_is_member(idx, scan_plan->qualified_scan_key_cols))
			max_idx = idx;
	}
	max_idx++;

	/* Find intervals for columns */

	bool		is_column_bound[max_idx];	/* VLA */

	memset(is_column_bound, 0, sizeof(bool) * max_idx);

	YbColFoldState fold[max_idx];	/* VLA - per-column fold state */

	memset(fold, 0, sizeof(YbColFoldState) * max_idx);

	bool		key_folded[ybScan->nkeys + 1]; /* VLA - per-key fold flag */

	memset(key_folded, 0, sizeof(bool) * (ybScan->nkeys + 1));

	/*
	 * Which columns are bound by a single equality value (IS NULL counts as
	 * equality to null) or a plain scalar IN list.  Row IN, inequality, and IS
	 * NOT NULL binds do not qualify.
	 */
	bool		is_column_eq_or_in_bound[max_idx]; /* VLA */

	memset(is_column_eq_or_in_bound, 0, sizeof(bool) * max_idx);

	YbMergeScanInfo *yb_merge_scan_info = ybGetMergeScanInfo(scan);

	if (yb_enable_advanced_index_cond_fold && !is_for_precheck)
	{
		/*
		 * Key pass: iterate over all scan keys and fold same-column conditions
		 * into per-column YbColFoldState entries.  Row comparisons and Row IN
		 * are bound immediately.  Contradictions cause early return.
		 */
		for (int i = 0; i < ybScan->nkeys; i += YbGetLengthOfKey(&ybScan->keys[i]))
		{
			ScanKey		key = ybScan->keys[i];

			/* Row comparison binds directly without conflicting with other bindings */
			if (YbIsRowHeader(key) && !YbIsSearchArray(key))
			{
				bool		rc = YbBindRowComparisonKeys(ybScan, scan_plan,
														i, fold,
														is_for_precheck);

				ybScan->needs_recheck |= rc;
				continue;
			}

			int			idx = YBAttnumToBmsIndex(relation,
												 scan_plan->bind_key_attnums[i]);

			if (!bms_is_member(idx, scan_plan->qualified_scan_key_cols))
			{
				ybScan->needs_recheck = true;
				continue;
			}

			if (!YbCheckScanTypes(ybScan, scan_plan, i))
			{
				ybScan->needs_recheck = true;
				continue;
			}

			/*
			 * Skip columns already bound.  In current practice Row IN comes
			 * only from internal scans, so we never see a second Row IN on
			 * the same column, but enforce it here to stay safe against
			 * future callers.
			 */
			if (is_column_bound[idx])
			{
				ybScan->needs_recheck = true;
				continue;
			}

			/* Row IN binds directly */
			if (YbIsRowHeader(key) && YbIsSearchArray(key))
			{
				bool		bail_out = false;

				YbBindSearchArray(ybScan, scan_plan, i,
								  false,
								  NULL,
								  is_column_bound,
								  is_column_eq_or_in_bound,
								  &bail_out);

				if (bail_out)
					return false;
				continue;
			}

			/* Begin fold state construction */
			YbColFoldState *fs = &fold[idx];

			/* IS NOT NULL */
			if (key->sk_strategy == InvalidStrategy &&
				YbIsSearchNotNull(key))
			{
				/* Contradicts IS NULL. */
				if (fs->type == YB_FOLD_IS_NULL)
					return false;
				if (fs->type == YB_FOLD_NONE)
					fs->type = YB_FOLD_IS_NOT_NULL;
			}
			/* IS NULL */
			else if (key->sk_strategy == InvalidStrategy &&
					 YbIsSearchNull(key))
			{
				/* Contradicts every state except NONE and IS_NULL. */
				if (fs->type != YB_FOLD_NONE &&
					fs->type != YB_FOLD_IS_NULL)
					return false;
				fs->type = YB_FOLD_IS_NULL;
			}
			/* EQUALITY */
			else if (key->sk_strategy == BTEqualStrategyNumber &&
					 YbIsBasicOpSearch(key))
			{
				switch (fs->type)
				{
					case YB_FOLD_NONE:
					case YB_FOLD_IS_NOT_NULL:
						/* State sets to EQUALITY */
						fs->type = YB_FOLD_EQUALITY;
						fs->eq_value = key->sk_argument;
						break;

					case YB_FOLD_EQUALITY:
						/* Check contradiction with current EQUALITY */
						if (!DatumGetBool(FunctionCall2Coll(&key->sk_func,
															key->sk_collation,
															fs->eq_value,
															key->sk_argument)))
							return false;
						break;

					case YB_FOLD_RANGE:
						/* State sets to EQUALITY if range is satisfied */
						if (fs->start_key &&
							!DatumGetBool(FunctionCall2Coll(&fs->start_key->sk_func,
															fs->start_key->sk_collation,
															key->sk_argument,
															fs->start_key->sk_argument)))
							return false;
						if (fs->end_key &&
							!DatumGetBool(FunctionCall2Coll(&fs->end_key->sk_func,
															fs->end_key->sk_collation,
															key->sk_argument,
															fs->end_key->sk_argument)))
							return false;
						fs->type = YB_FOLD_EQUALITY;
						fs->eq_value = key->sk_argument;
						break;

					case YB_FOLD_SAOP:
					{
						/* State sets to EQUALITY if value is in every array */
						for (int s = 0; s < fs->saop_count; s++)
						{
							int			sidx = (s == 0) ?
								fs->saop_base_idx : fs->saop_extra_idxs[s - 1];
							ScanKey		saop = ybScan->keys[sidx];
							Datum		arr = YbGetArrayConst(&ybScan->keys[sidx]);

							if (!ybIsValueInArray(key->sk_argument, saop, arr))
								return false;
						}
						fs->type = YB_FOLD_EQUALITY;
						fs->eq_value = key->sk_argument;
						break;
					}

					case YB_FOLD_IS_NULL:
						/* Contradicts IS NULL. */
						return false;
				}
			}
			/* SAOP */
			else if (key->sk_strategy == BTEqualStrategyNumber &&
					 YbIsSearchArray(key))
			{
				switch (fs->type)
				{
					case YB_FOLD_NONE:
					case YB_FOLD_IS_NOT_NULL:
					case YB_FOLD_RANGE:
						/* State sets to SAOP, record this as the base SAOP key */
						fs->type = YB_FOLD_SAOP;
						fs->saop_base_idx = i;
						fs->saop_count = 1;
						break;

					case YB_FOLD_EQUALITY:
					{
						/* Check contradiction with current EQUALITY */
						Datum		arr = YbGetArrayConst(&ybScan->keys[i]);

						if (!ybIsValueInArray(fs->eq_value, key, arr))
							return false;
						break;
					}

					case YB_FOLD_SAOP:
						if (key->sk_subtype ==
							ybScan->keys[fs->saop_base_idx]->sk_subtype)
						{
							/* Record additional SAOP key for folding */
							if (fs->saop_count == 1)
								fs->saop_extra_idxs = palloc(sizeof(int) *
															 (ybScan->nkeys - 1));
							fs->saop_extra_idxs[fs->saop_count - 1] = i;
							fs->saop_count++;
						}
						else
						{
							/* Cross-type SAOP cannot be intersected. */
							ybScan->needs_recheck = true;
							continue;
						}
						break;

					case YB_FOLD_IS_NULL:
						/* Contradicts IS NULL. */
						return false;
				}
			}
			/* INEQUALITY */
			else if (key->sk_strategy == BTGreaterEqualStrategyNumber ||
					 key->sk_strategy == BTGreaterStrategyNumber ||
					 key->sk_strategy == BTLessEqualStrategyNumber ||
					 key->sk_strategy == BTLessStrategyNumber)
			{
				/* Contradicts IS NULL. */
				if (fs->type == YB_FOLD_IS_NULL)
					return false;

				/* Check contradiction with current EQUALITY */
				if (fs->type == YB_FOLD_EQUALITY)
				{
					bool		satisfies =
						DatumGetBool(FunctionCall2Coll(&key->sk_func,
													   key->sk_collation,
													   fs->eq_value,
													   key->sk_argument));

					if (!satisfies)
						return false;
				}
				else
				{
					/* For all other states, accumulate tightest bounds */
					if (fs->type == YB_FOLD_NONE ||
						fs->type == YB_FOLD_IS_NOT_NULL)
						fs->type = YB_FOLD_RANGE;

					switch (key->sk_strategy)
					{
						case BTGreaterEqualStrategyNumber:
						case BTGreaterStrategyNumber:
							if (!YbFoldInequalityBound(fs, key, true))
								return false;
							break;

						case BTLessEqualStrategyNumber:
						case BTLessStrategyNumber:
							if (!YbFoldInequalityBound(fs, key, false))
								return false;
							break;

						case InvalidStrategy:
						case BTEqualStrategyNumber:
							pg_unreachable();
					}
				}
			}
			else
			{
				continue;
			}

			key_folded[i] = true;
		}

		/*
		 * Column pass: bind directly from resolved fold state.
		 * Columns already bound by Row IN are skipped. Any additional
		 * conditions on those columns go to recheck.
		 */
		for (int idx = 0; idx < max_idx; idx++)
		{
			YbColFoldState *fs = &fold[idx];

			/* Skip columns already bound */
			if (is_column_bound[idx])
			{
				if (fs->type != YB_FOLD_NONE)
					ybScan->needs_recheck = true;
				continue;
			}

			AttrNumber	attnum = YBBmsIndexToAttnum(relation, idx);

			switch (fs->type)
			{
				case YB_FOLD_EQUALITY:
					YbBindColumn(ybScan, scan_plan->bind_desc,
								 attnum, fs->eq_value, false);
					is_column_eq_or_in_bound[idx] = true;
					break;

				case YB_FOLD_IS_NULL:
					YbBindColumn(ybScan, scan_plan->bind_desc,
								 attnum, (Datum) 0, true);
					is_column_eq_or_in_bound[idx] = true;
					break;

				case YB_FOLD_SAOP:
				{
					/*
					 * The first SAOP key drives the bind. If any inequality
					 * bounds or additional SAOP indices were accumulated for
					 * this column, pass the fold state so YbBindSearchArray
					 * can cull and merge accordingly.
					 */
					bool		bail_out = false;

					YbBindSearchArray(ybScan, scan_plan, fs->saop_base_idx,
									  false,
									  fs,
									  is_column_bound,
									  is_column_eq_or_in_bound,
									  &bail_out);

					if (bail_out)
						return false;
					break;
				}

				case YB_FOLD_RANGE:
					YbBindColumnCondBetween(ybScan, scan_plan->bind_desc,
											attnum,
											fs->start_key != NULL,
											fs->start_key &&
											fs->start_key->sk_strategy == BTGreaterEqualStrategyNumber,
											fs->start_key ? fs->start_key->sk_argument : (Datum) 0,
											fs->end_key != NULL,
											fs->end_key &&
											fs->end_key->sk_strategy == BTLessEqualStrategyNumber,
											fs->end_key ? fs->end_key->sk_argument : (Datum) 0);
					break;

				case YB_FOLD_IS_NOT_NULL:
					YbBindColumnNotNull(ybScan, scan_plan->bind_desc,
										attnum);
					break;

				case YB_FOLD_NONE:
					break;
			}
		}

		if (yb_merge_scan_info)
			ybValidateMergeScanBinds(ybScan, scan_plan, yb_merge_scan_info,
									 is_column_eq_or_in_bound, max_idx);

		return true;
	}

	/*
	 * Non-fold path: priority-based binding. To be cleaned up.
	 *
	 * Bind the merge-scan pinned SAOPs first so that the priority-based
	 * binding below finds their columns already bound and leaves them to drive
	 * the merge streams.
	 */
	for (int i = 0; i < ybScan->nkeys; i += YbGetLengthOfKey(&ybScan->keys[i]))
	{
		ScanKey		key = ybScan->keys[i];

		if (YbIsSearchArray(key))
		{
			ListCell   *lc;

			if (yb_merge_scan_info)
			{
				Datum		this_array_const = YbGetArrayConst(&ybScan->keys[i]);

				foreach(lc, yb_merge_scan_info->stream_cols)
				{
					YbMergeScanStreamColInfo *info =
						lfirst_node(YbMergeScanStreamColInfo, lc);
					ScalarArrayOpExpr *pinned_saop;
					Const	   *pinned_array;
					AttrNumber	attnum;

					/*
					 * Only SAOPs pre-bind.  A single-value equality stream key
					 * column binds through the ordinary priority loop, where a
					 * Row IN on the same column outranks it, as it does on the
					 * fold path, and the validation below then errors.
					 * TODO(#32734): pre-bind declared equalities too once such
					 * a plan is reachable.
					 */
					if (!info->clause || !IsA(info->clause, ScalarArrayOpExpr))
						continue;

					pinned_saop = (ScalarArrayOpExpr *) info->clause;
					pinned_array = castNode(Const, lsecond(pinned_saop->args));
					attnum = ybMergeScanStreamColAttnum(ybScan->index, info);

					/*
					 * Compare that the scan key and the pinned SAOP are on the
					 * same column.  Two different columns can hold equal
					 * arrays, so comparing the arrays is not enough on its own.
					 */
					if (scan_plan->bind_key_attnums[i] != attnum)
						continue;

					/*
					 * Compare the arrays by value rather than by address.
					 */
					if (datumIsEqual(this_array_const, pinned_array->constvalue,
									 pinned_array->constbyval,
									 pinned_array->constlen))
					{
						/*
						 * If the following check fails, then the bind is not
						 * done, so the merge scan validation will report it.
						 */
						if (!YbCheckScanTypes(ybScan, scan_plan, i))
							ybScan->needs_recheck = true;
						else
						{
							bool		bail_out = false;

							/* YbBindSearchArray updates is_column_bound. */
							YbBindSearchArray(ybScan, scan_plan, i,
											  is_for_precheck,
											  NULL,
											  is_column_bound,
											  is_column_eq_or_in_bound,
											  &bail_out);

							if (bail_out)
								return false;
						}
						break;
					}
				}
			}
		}
	}

	/*
	 * Find an order of relevant keys such that for the same column, an EQUAL
	 * condition is encountered before IN or BETWEEN. is_column_bound is then
	 * used to establish priority order ROW IN > EQUAL > IN > BETWEEN.
	 * IS NOT NULL is treated as a special case of BETWEEN.
	 */
	int			noffsets = 0;
	int			offsets[ybScan->nkeys + 1]; /* VLA - scratch space: +1 to
											 * avoid zero elements */
	int			length_of_key = 0;

	for (int i = 0; i < ybScan->nkeys; i += length_of_key)
	{
		length_of_key = YbGetLengthOfKey(&ybScan->keys[i]);
		ScanKey		key = ybScan->keys[i];

		/* Check if this is full key row comparison expression */
		if (YbIsRowHeader(key) &&
			!YbIsSearchArray(key))
		{
			bool		needs_recheck = YbBindRowComparisonKeys(ybScan, scan_plan, i,
																fold,
																is_for_precheck);

			ybScan->needs_recheck |= needs_recheck;
			/*
			 * Full key RowComparison bindings don't interact
			 * or interfere too much with other bindings to the same columns.
			 * They set the upper/lower bounds of the requested scan and also
			 * apply IS NOT NULL filters on the bound LHS columns.
			 */
			continue;
		}

		int			bind_key_attnum = scan_plan->bind_key_attnums[i];
		int			idx = YBAttnumToBmsIndex(relation, bind_key_attnum);

		/* Check if this is a qualified key column. */
		if (!bms_is_member(idx, scan_plan->qualified_scan_key_cols))
		{
			ybScan->needs_recheck = true;
			continue;
		}

		/*
		 * Assign key offsets. Where n is the number of keys, and i is the
		 * clause's index in the list (i < n):
		 *  Clause Type          |    Value
		 * ----------------------+--------------
		 *  ROW IN               | -(n * 2 + i)
		 *  EQUAL, IS NULL       | -(n + i)
		 *  IN                   |     -i
		 *  BETWEEN, IS NOT NULL |      i
		 *
		 * qsort will place the larger negative values first, and a modulo
		 * operation will return the clause's original index.
		 */
		switch (key->sk_strategy)
		{
			case InvalidStrategy:
				if (YbIsSearchNotNull(key))
				{
					offsets[noffsets++] = i;
					break;
				}
				/* Should be ensured during planning. */
				Assert(YbIsSearchNull(key));
				/* fallthrough  -- treating IS NULL as (DocDB) = (null) */
				yb_switch_fallthrough();
			case BTEqualStrategyNumber:
				if (YbIsBasicOpSearch(key) || YbIsSearchNull(key))
				{
					/*
					 * Use a -ve value so that qsort places EQUAL before
					 * others
					 */
					offsets[noffsets++] = -(ybScan->nkeys + i);
				}
				else if (YbIsSearchArray(key))
				{
					/* Row IN expressions take priority over all. */
					offsets[noffsets++] = (length_of_key > 1 ?
										   -(ybScan->nkeys * 2 + i) :
										   -i);
				}
				break;
			case BTGreaterEqualStrategyNumber:
			case BTGreaterStrategyNumber:
			case BTLessStrategyNumber:
			case BTLessEqualStrategyNumber:
				offsets[noffsets++] = i;
				yb_switch_fallthrough();

			default:
				break;			/* unreachable */
		}
	}

	qsort(offsets, noffsets, sizeof(int), int_compar_cb);
	/* restore -ve offsets to +ve */
	for (int i = 0; i < noffsets; i++)
		if (offsets[i] < 0)
			offsets[i] = (-offsets[i]) % (ybScan->nkeys);
		else
			break;

	/*
	 * Bind keys for EQUALS and IN, collecting info for ranges and IS NOT NULL
	 */
	for (int k = 0; k < noffsets; k++)
	{
		int			i = offsets[k];
		ScanKey		key = ybScan->keys[i];
		int			idx = YBAttnumToBmsIndex(relation, scan_plan->bind_key_attnums[i]);

		/*
		 * YBAttnumToBmsIndex should guarantee that index is positive
		 * -- needed for hash code search below.
		 */
		Assert(idx > 0);

		/* Do not bind more than one condition to a column */
		if (is_column_bound[idx] ||
			!YbCheckScanTypes(ybScan, scan_plan, i))
		{
			ybScan->needs_recheck = true;
			continue;
		}

		switch (key->sk_strategy)
		{
			case InvalidStrategy:
				if (YbIsSearchNotNull(key))
				{
					if (fold[idx].type == YB_FOLD_NONE)
						fold[idx].type = YB_FOLD_IS_NOT_NULL;
					break;
				}

				/*
				 * Otherwise this is an IS NULL search. c IS NULL -> c = NULL
				 * (checked above)
				 */
				yb_switch_fallthrough();
			case BTEqualStrategyNumber:
				/* Bind the scan keys */
				if (YbIsBasicOpSearch(key) || YbIsSearchNull(key))
				{
					/* Either c = NULL or c IS NULL. */
					if (!is_for_precheck)
					{
						bool		is_null = (key->sk_flags & SK_ISNULL) == SK_ISNULL;

						YbBindColumn(ybScan, scan_plan->bind_desc,
									 scan_plan->bind_key_attnums[i],
									 key->sk_argument, is_null);
					}
					is_column_bound[idx] = true;
					is_column_eq_or_in_bound[idx] = true;
				}
				else if (YbIsSearchArray(key))
				{
					bool		bail_out = false;

					/* YbBindSearchArray updates is_column_bound. */
					YbBindSearchArray(ybScan, scan_plan, i,
									  is_for_precheck,
									  NULL,
									  is_column_bound,
									  is_column_eq_or_in_bound,
									  &bail_out);

					if (bail_out)
						return false;
				}
				break;

			case BTGreaterEqualStrategyNumber:
			case BTGreaterStrategyNumber:
			case BTLessEqualStrategyNumber:
			case BTLessStrategyNumber:
				/*
				 * For prechecks, we skip computation of the range bounds as we
				 * are interested in only knowing if the keys can be bound, and
				 * not what they bind to. Further, in some cases such as nested
				 * subqueries, the value datums may not yet be available during
				 * the precheck.
				 */
				if (is_for_precheck)
					break;

				{
					bool		is_lower_bound =
						(key->sk_strategy == BTGreaterEqualStrategyNumber ||
						 key->sk_strategy == BTGreaterStrategyNumber);

					if (!YbFoldInequalityBound(&fold[idx], key, is_lower_bound))
						return false;
				}
				break;

			default:
				break;			/* unreachable */
		}
	}

	/* Bind keys for BETWEEN and IS NOT NULL */
	int			min_idx = bms_first_member(scan_plan->qualified_scan_key_cols);

	min_idx = min_idx < 0 ? 0 : min_idx;
	for (int idx = min_idx; idx < max_idx; idx++)
	{
		YbColFoldState *fs = &fold[idx];

		/* There's no range key or IS NOT NULL for this query */
		if (!fs->start_key && !fs->end_key &&
			fs->type != YB_FOLD_IS_NOT_NULL)
			continue;

		/* Do not bind more than one condition to a column */
		if (is_column_bound[idx])
		{
			ybScan->needs_recheck = true;
			continue;
		}

		if (!is_for_precheck)
		{
			if (fs->start_key || fs->end_key)
			{
				YbBindColumnCondBetween(ybScan, scan_plan->bind_desc,
										YBBmsIndexToAttnum(relation, idx),
										fs->start_key != NULL,
										fs->start_key &&
										fs->start_key->sk_strategy == BTGreaterEqualStrategyNumber,
										fs->start_key ? fs->start_key->sk_argument : (Datum) 0,
										fs->end_key != NULL,
										fs->end_key &&
										fs->end_key->sk_strategy == BTLessEqualStrategyNumber,
										fs->end_key ? fs->end_key->sk_argument : (Datum) 0);
			}
			else
			{
				Assert(fs->type == YB_FOLD_IS_NOT_NULL);
				YbBindColumnNotNull(ybScan, scan_plan->bind_desc,
									YBBmsIndexToAttnum(relation, idx));
			}
		}
	}

	/*
	 * The validation is execution only: precheck callers ask whether the
	 * keys can be bound, not whether the plan's reliances hold, and some
	 * value datums are not yet available under precheck.
	 */
	if (yb_merge_scan_info && !is_for_precheck)
		ybValidateMergeScanBinds(ybScan, scan_plan, yb_merge_scan_info,
								 is_column_eq_or_in_bound, max_idx);

	return true; /* end of non-fold path. */
}

typedef struct
{
	YbcPgBoundType type;
	int64_t		value;
} YbBound;

static inline bool
YbBoundEqual(const YbBound *lhs, const YbBound *rhs)
{
	return lhs->type == rhs->type && lhs->value == rhs->value;
}

typedef struct
{
	YbBound		start;
	YbBound		end;
} YbRange;

static inline bool
YbBoundValid(const YbBound *bound)
{
	return bound->type != YB_YQL_BOUND_INVALID;
}

static inline bool
YbBoundInclusive(const YbBound *bound)
{
	return bound->type == YB_YQL_BOUND_VALID_INCLUSIVE;
}

static bool
YbIsValidRange(const YbBound *start, const YbBound *end)
{
	Assert(YbBoundValid(start) && YbBoundValid(end));
	return (start->value < end->value ||
			(start->value == end->value &&
			 YbBoundInclusive(start) &&
			 YbBoundInclusive(end)));
}

static bool
YbApplyStartBound(YbRange *range, const YbBound *start)
{
	Assert(YbIsValidRange(&range->start, &range->end));
	Assert(YbBoundValid(start));

	if (!YbIsValidRange(start, &range->end))
		return false;

	if ((range->start.value < start->value) ||
		(range->start.value == start->value && !YbBoundInclusive(start)))
	{
		range->start = *start;
	}
	return true;
}

static bool
YbApplyEndBound(YbRange *range, const YbBound *end)
{
	Assert(YbIsValidRange(&range->start, &range->end));
	Assert(YbBoundValid(end));

	if (!YbIsValidRange(&range->start, end))
		return false;

	if ((range->end.value > end->value) ||
		(range->end.value == end->value && !YbBoundInclusive(end)))
	{
		range->end = *end;
	}
	return true;
}

static inline uint16_t
YbBoundUint16Value(const YbBound *bound)
{
	Assert(bound->type == YB_YQL_BOUND_INVALID ||
		   (bound->value >= 0 && bound->value <= UINT16_MAX));
	return bound->value;
}

static bool
ybBindSearchHashCodeScanKeys(YbScanDesc ybScan, bool is_for_precheck)
{
	static const YbBound YB_MIN_HASH_BOUND = {
		.type = YB_YQL_BOUND_VALID_INCLUSIVE,
		.value = 0,
	};
	static const YbBound YB_MAX_HASH_BOUND = {
		.type = YB_YQL_BOUND_VALID_INCLUSIVE,
		.value = UINT16_MAX,
	};
	YbRange		range = {
		.start = YB_MIN_HASH_BOUND,
		.end = YB_MAX_HASH_BOUND,
	};
	ListCell   *lc;

	foreach(lc, ybScan->hash_code_keys)
	{
		ScanKey		key = (ScanKey) lfirst(lc);

		Assert(YbIsHashCodeSearch(key));
		YbBound		bound = {
			.type = YB_YQL_BOUND_VALID,
			.value = YbDatumGetInt64(key->sk_argument, key->sk_subtype)
		};

		switch (key->sk_strategy)
		{
			case BTEqualStrategyNumber:
				bound.type = YB_YQL_BOUND_VALID_INCLUSIVE;
				if (!YbApplyStartBound(&range, &bound) ||
					!YbApplyEndBound(&range, &bound))
					return false;
				break;

			case BTGreaterEqualStrategyNumber:
				bound.type = YB_YQL_BOUND_VALID_INCLUSIVE;
				yb_switch_fallthrough();
			case BTGreaterStrategyNumber:
				if (!YbApplyStartBound(&range, &bound))
					return false;
				break;

			case BTLessEqualStrategyNumber:
				bound.type = YB_YQL_BOUND_VALID_INCLUSIVE;
				yb_switch_fallthrough();
			case BTLessStrategyNumber:
				if (!YbApplyEndBound(&range, &bound))
					return false;
				break;

			default:
				break;			/* unreachable */
		}
	}

	if (is_for_precheck)
		return true;

	if (YbBoundEqual(&range.start, &YB_MIN_HASH_BOUND))
		range.start.type = YB_YQL_BOUND_INVALID;
	if (YbBoundEqual(&range.end, &YB_MAX_HASH_BOUND))
		range.end.type = YB_YQL_BOUND_INVALID;
	if (YbBoundValid(&range.start) || YbBoundValid(&range.end))
		YBCPgDmlBindHashCodes(ybScan->handle, range.start.type,
							  YbBoundUint16Value(&range.start), range.end.type,
							  YbBoundUint16Value(&range.end));

	return true;
}

/*
 * Two modes:
 * - is_for_precheck=true: return whether unsatisfiable conditions were found
 *   and set field needs_recheck in the given ybScan.  Both results are not
 *   necessarily exact and err on the side of caution:
 *   - may return false (signifying no unsatisfiable conditions) even if there
 *     are unsatisfiable conditions.
 *   - may set needs_recheck true even if recheck is not actually needed.
 * - is_for_precheck=false: same as above case but also actually performs binds
 *   to the ybScan->handle.
 *
 * TODO(jason): needs_recheck initialization should be made clearer by only
 * setting it once such as by passing it as an out-param to this function.
 * This only makes more sense if the constant params are eliminated from
 * YbScanDesc and put in some different structure.  In general, this function
 * deserves three cases of return information: bail-out, no-bail-out+recheck,
 * no-bail-out+no-recheck.
 */
static bool
ybBindScanKeys(YbScanDesc ybScan, YbScanPlan scan_plan, Scan *scan,
			   bool is_for_precheck)
{
	/*
	 * Best-effort try to determine if all keys are bound.
	 * - YBCIsSysTablePrefetchingStarted: if this scan is for system table
	 *   prefetching, it is a special case that doesn't push down conditions,
	 *   so assume the worst.
	 */
	ybScan->needs_recheck = YBCIsSysTablePrefetchingStarted();

	/*
	 * For testing, skip doing any scan key binds if
	 * yb_test_skip_binding_scan_keys=true.  Internal scans (signified by
	 * "scan" variable being NULL) do not have additional recheck mechanisms
	 * besides YB recheck, so avoid skipping binds for those as that may
	 * possibly lead to incorrect results.
	 */
	if (yb_test_skip_binding_scan_keys && scan)
	{
		/*
		 * NOTE: We set needs_recheck to true even in case there are zero scan
		 * keys.
		 */
		ybScan->needs_recheck = true;
		return true;
	}

	if (!ybBindOrdinaryScanKeys(ybScan, scan_plan, scan, is_for_precheck))
	{
		/* In case of unsatisfiable scan, recheck is trivially not needed. */
		ybScan->needs_recheck = false;
		return false;
	}

	if (!ybBindSearchHashCodeScanKeys(ybScan, is_for_precheck))
	{
		/* In case of unsatisfiable scan, recheck is trivially not needed. */
		ybScan->needs_recheck = false;
		return false;
	}

	return true;
}

static inline void
ybcPullVarattnosIntoAttnumBms(List *list, Index varno, YbAttnumBmsState *state)
{
	if (list)
		pull_varattnos_min_attr((Node *) list, varno, &state->bms,
								state->min_attr);
}

/*
 * Adds any columns referenced by the bitmap scan local quals to the
 * required_attrs bitmap.
 *
 * If the local quals will not be used, the caller is responsible for ensuring
 * that they are removed from the YbBitmapTableScan node before calling this.
 */
static void
YbAddBitmapScanRecheckColumns(YbBitmapTableScan *plan, Index target_relid,
							  YbAttnumBmsState *required_attrs)
{
	ybcPullVarattnosIntoAttnumBms(plan->fallback_local_quals, target_relid,
								  required_attrs);
	ybcPullVarattnosIntoAttnumBms(plan->recheck_local_quals, target_relid,
								  required_attrs);
}

static void
ybcAddNonDroppedAttr(const TupleDesc tup_desc,
					 AttrNumber attnum,
					 YbAttnumBmsState *attnums)
{
	if (!TupleDescAttr(tup_desc, attnum - 1)->attisdropped)
		ybcAttnumBmsAdd(attnums, attnum);
}

/*
 * Replace decoded PK column requests with a request for ybidxbasectid.
 */
static void
ybcReplacePkReqWithBasectid(IndexOnlyScan *ios_plan,
							YbAttnumBmsState *result)
{
	if (ios_plan->yb_num_decoded_pk_cols > 0)
	{
		int			phys_natts = list_length(ios_plan->indextlist) -
								 ios_plan->yb_num_decoded_pk_cols;
		bool		removed = false;
		int			bms_idx = ybcAttnumBmsIndex(result, phys_natts);

		while ((bms_idx = bms_next_member(result->bms, bms_idx)) >= 0)
		{
			bms_del_member(result->bms, bms_idx);
			removed = true;
		}
		if (removed)
			ybcAttnumBmsAdd(result, YBIdxBaseTupleIdAttributeNumber);
	}
}

/*
 * Returns list of target columns required by scan plan.
 */
static YbAttnumBmsState
ybcBuildRequiredAttrs(YbScanDesc yb_scan, YbScanPlan scan_plan,
					  Scan *pg_scan_plan)
{
	const YbcPgPrepareParameters *params = &yb_scan->prepare_params;
	const bool	is_index_only_scan = params->index_only_scan;
	bool		all_attrs_required = !params->fetch_ybctids_only;
	Relation	index = yb_scan->index;

	Assert(!is_index_only_scan || index);

	YbAttnumBmsState result = ybcAttnumBmsConstruct();

	if (params->fetch_ybctids_only)
	{
		Assert(index);
		ybcAttnumBmsAdd(&result,
						index->rd_index->indisprimary ?
						YBTupleIdAttributeNumber :
						YBIdxBaseTupleIdAttributeNumber);
		return result;
	}

	/* Catalog requests do not have a pg_scan_plan and require ybctid */
	if (!pg_scan_plan)
		ybcAttnumBmsAdd(&result, YBTupleIdAttributeNumber);
	else
	{
		Index		target_relid = (is_index_only_scan ?
									INDEX_VAR :
									pg_scan_plan->scanrelid);

		/* Collect target attributes */
		ybcPullVarattnosIntoAttnumBms(pg_scan_plan->plan.targetlist,
									  target_relid, &result);

		/* Collect local table filter attributes */
		ybcPullVarattnosIntoAttnumBms(pg_scan_plan->plan.qual, target_relid,
									  &result);

		/*
		 * Collect local YB/PG recheck attributes
		 *
		 * TODO(jason): only do this if YB/PG recheck is needed.
		 */
		if (IsA(pg_scan_plan, YbBitmapTableScan))
			YbAddBitmapScanRecheckColumns((YbBitmapTableScan *) pg_scan_plan,
										  target_relid,
										  &result);
		else if (IsA(pg_scan_plan, IndexOnlyScan))
			ybcPullVarattnosIntoAttnumBms(((IndexOnlyScan *) pg_scan_plan)->recheckqual,
										  target_relid,
										  &result);
		else if (IsA(pg_scan_plan, IndexScan))
			ybcPullVarattnosIntoAttnumBms(((IndexScan *) pg_scan_plan)->indexqualorig,
										  target_relid,
										  &result);

		/* TableOidAttrNumber is a virtual column, do not send it */
		if (ybcAttnumBmsDelIfExists(&result, TableOidAttributeNumber))
		{
			/*
			 * TODO(#18870): A HeapTuple is required to store
			 * TableOidAttrNumber. Force its creation by including ybctid.
			 */
			ybcAttnumBmsAdd(&result, YBTupleIdAttributeNumber);
		}

		/*
		 * TODO(#16717): Such placeholder target can be removed once the pg_dml
		 * fetcher can recognize empty rows in a response with no explict
		 * targets.
		 *
		 * TODO(#18870): ybctid can be large. Can we use a smaller placeholder
		 * than this? (e.g. NULL)
		 */
		if (ybcAttnumBmsIsEmpty(&result))
			ybcAttnumBmsAdd(&result, YBTupleIdAttributeNumber);

		/*
		 * Postgres uses InvalidAttrNumber as a marker that all columns are
		 * required. It must not be set as a target.
		 */
		all_attrs_required = ybcAttnumBmsDelIfExists(&result,
													 InvalidAttrNumber);
	}

	if (all_attrs_required)
	{
		TupleDesc	target_desc = yb_scan->target_desc;

		if (is_index_only_scan && index->rd_index->indisprimary)
		{
			/*
			 * Special case: For Primary-Key-ONLY-Scan, we select ONLY the
			 * primary key from the target table instead of the whole target
			 * table.
			 */
			for (int i = 0; i < index->rd_index->indnatts; ++i)
				ybcAddNonDroppedAttr(target_desc,
									 index->rd_index->indkey.values[i],
									 &result);
		}
		else
			for (AttrNumber attnum = 1; attnum <= target_desc->natts; ++attnum)
				ybcAddNonDroppedAttr(target_desc, attnum, &result);
	}

	/*
	 * For index-only scans with decoded primary key columns, do not request
	 * their values from DocDB. Instead, request ybidxbasectid for decoding.
	 */
	if (pg_scan_plan && IsA(pg_scan_plan, IndexOnlyScan))
		ybcReplacePkReqWithBasectid((IndexOnlyScan *) pg_scan_plan, &result);

	return result;
}

/*
 * For a merge scan, whether the scan has a separate index request, so that the
 * merge sort happens between the index and table requests.  This is the case
 * for a plain index scan of a secondary index that is not embedded in its
 * table.
 *
 * TODO(#38296): share this rule with the other places that decide which
 * relations a scan reads.
 */
static bool
ybHasSeparateIndexRequest(YbScanDesc ybScan)
{
	Assert(ybScan->index);
	return !(ybScan->prepare_params.index_only_scan ||
			 ybScan->index->rd_index->indisprimary ||
			 ybScan->prepare_params.embedded_idx);
}

/*
 * Map merge sort column indexattno to the attno of its value in the rows that
 * the merge compares:
 * - index attno: an index-only scan or a scan with a separate index request
 * - table attno: otherwise
 *
 * TODO(#38296): share this mapping with ybcSetupScanPlan.
 */
static AttrNumber
ybMergeSortTargetAttno(YbScanDesc ybScan, AttrNumber indexattno)
{
	AttrNumber	attno;

	if (ybScan->prepare_params.index_only_scan ||
		ybHasSeparateIndexRequest(ybScan))
		return indexattno;

	/*
	 * A table row has no value for an expression index column, so the planner
	 * keeps such columns out of the merge sort columns of an embedded index
	 * (see yb_finalize_merge_scan_info).  A primary key has no expression
	 * columns.
	 */
	attno = ybScan->index->rd_index->indkey.values[indexattno - 1];
	if (attno == InvalidAttrNumber)
		elog(ERROR, "merge sort column %d of index \"%s\" is an expression",
			 indexattno, RelationGetRelationName(ybScan->index));
	return attno;
}

/*
 * YbAddSortTarget - add specified attribute to the secondary index scan as a target
 *
 * Typically the only target on the secondary index scan is the base table ybctid.
 * However, if the secondary index scan performs merge sort of multiple streams,
 * it also needs to fetch and parse values of the sort keys, hence they are added
 * as the targets.
 *
 * TODO(#38312): append through the same path as the scan's other targets.
 */
static void
YbAddSortTarget(YbcPgStatement stmt, TupleDesc tupdesc, AttrNumber attno)
{
	Form_pg_attribute attr = TupleDescAttr(tupdesc, attno - 1);
	YbcPgTypeAttrs type_attrs = {attr->atttypmod};
	Oid			attcollation = YBEncodingCollation(stmt, attno,
												   ybc_get_attcollation(tupdesc, attno));
	YbcPgExpr	colref = YBCNewColumnRef(stmt, attno, attr->atttypid, attcollation, &type_attrs);

	HandleYBStatus(YBCPgDmlAppendTarget(stmt, colref, true /* is_for_secondary_index */ ));
}

/*
 * Sets up targets for a merge scan.  The merge compares every merge sort
 * column, so the scan must read each one.  attnums is an in/out param for the
 * main request's set of targeted columns, or it is NULL if the caller sets up
 * the main request's targets itself, which works only for a scan with a
 * separate index request.
 */
static void
ybSetupMergeSortTargets(YbScanDesc ybScan, Scan *scan,
						YbAttnumBmsState *attnums)
{
	YbMergeScanInfo *merge_scan_info = ybGetMergeScanInfo(scan);
	YbSortInfo *sort_info;
	bool		separate_index_request;

	if (!merge_scan_info)
		return;
	separate_index_request = ybHasSeparateIndexRequest(ybScan);
	if (!separate_index_request && !attnums)
		elog(ERROR, "merge scan of index \"%s\" cannot read its merge sort columns",
			 RelationGetRelationName(ybScan->index));

	sort_info = merge_scan_info->sort_cols;
	for (int i = 0; i < sort_info->numCols; i++)
	{
		AttrNumber	attno = ybMergeSortTargetAttno(ybScan,
												   sort_info->sortColIdx[i]);

		if (separate_index_request)
			YbAddSortTarget(ybScan->handle, RelationGetDescr(ybScan->index),
							attno);
		else
			ybcAttnumBmsAdd(attnums, attno);
	}
}

static void
ybcSetupTargets(YbScanDesc yb_scan, YbScanPlan scan_plan, Scan *pg_scan_plan)
{
	YbAttnumBmsState required_attrs = ybcBuildRequiredAttrs(yb_scan,
															scan_plan,
															pg_scan_plan);

	ybSetupMergeSortTargets(yb_scan, pg_scan_plan, &required_attrs);

	Assert(!ybcAttnumBmsIsEmpty(&required_attrs));
	int			idx = -1;

	while ((idx = bms_next_member(required_attrs.bms, idx)) >= 0)
	{
		const AttrNumber attnum = ybcAttnumBmsAttnum(&required_attrs, idx);

		Assert(attnum != InvalidAttrNumber);
		if (attnum > 0)
			YbDmlAppendTargetRegular(yb_scan->target_desc, attnum,
									 yb_scan->handle);
		else
			YbDmlAppendTargetSystem(attnum, yb_scan->handle);
	}
	ybcAttnumBmsDestroy(&required_attrs);
}

/*
 * Set aggregate targets into handle.  If index is not null, convert column
 * attribute numbers from table-based numbers to index-based ones.
 */
void
YbDmlAppendTargetsAggregate(List *aggrefs, Scan *outer_plan,
							TupleDesc tupdesc, Relation index,
							bool xs_want_itup, YbcPgStatement handle)
{
	ListCell   *lc;

	/* Set aggregate scan targets. */
	foreach(lc, aggrefs)
	{
		Aggref	   *aggref = lfirst_node(Aggref, lc);
		char	   *func_name = get_func_name(aggref->aggfnoid);
		ListCell   *lc_arg;
		YbcPgExpr	op_handle;
		const YbcPgTypeEntity *type_entity;

		/* Get type entity for the operator from the aggref. */
		type_entity = YbDataTypeFromOidMod(InvalidAttrNumber,
										   aggref->aggtranstype);

		/* Create operator. */
		HandleYBStatus(YBCPgNewOperator(handle, func_name, type_entity,
										aggref->aggcollid, &op_handle));

		/* Handle arguments. */
		if (aggref->aggstar)
		{
			/*
			 * Add dummy argument for COUNT(*) case, turning it into COUNT(0).
			 * We don't use a column reference as we want to count rows
			 * even if all column values are NULL.
			 */
			YbcPgExpr	const_handle;

			HandleYBStatus(YBCPgNewConstant(handle,
											type_entity,
											false /* collate_is_valid_non_c */ ,
											NULL /* collation_sortkey */ ,
											0 /* datum */ ,
											false /* is_null */ ,
											&const_handle));
			HandleYBStatus(YBCPgOperatorAppendArg(op_handle, const_handle));
		}
		else
		{
			/* Add aggregate arguments to operator. */
			foreach(lc_arg, aggref->args)
			{
				TargetEntry *tle = lfirst_node(TargetEntry, lc_arg);

				if (IsA(tle->expr, Const))
				{
					Const	   *const_node = castNode(Const, tle->expr);

					/* Already checked by yb_agg_pushdown_supported */
					Assert(const_node->constisnull || const_node->constbyval);

					YbcPgExpr	const_handle;

					HandleYBStatus(YBCPgNewConstant(handle,
													type_entity,
													false /* collate_is_valid_non_c */ ,
													NULL /* collation_sortkey */ ,
													const_node->constvalue,
													const_node->constisnull,
													&const_handle));
					HandleYBStatus(YBCPgOperatorAppendArg(op_handle,
														  const_handle));
				}
				else if (IsA(tle->expr, Var))
				{
					Var		   *var = castNode(Var, tle->expr);
					int			attno = var->varattno;

					/*
					 * Change column reference in an aggregate to attribute
					 * number. Given limited number of cases we support, we
					 * take a number of assumptions here: the outer plan is a
					 * plain Scan, and the scan's target list contains only
					 * simple Vars.
					 * Support for more generic plan shapes would require
					 * deep rework of Postgres/PgGate interactions.
					 */
					if (outer_plan)
					{
						List	   *tlist = outer_plan->plan.targetlist;

						Assert(var->varno == OUTER_VAR);
						Assert(attno > 0);
						Assert(attno <= list_length(tlist));
						TargetEntry *scan_tle = list_nth_node(TargetEntry, tlist, attno - 1);

						Assert(IsA(scan_tle->expr, Var));
						attno = castNode(Var, scan_tle->expr)->varattno;
					}
					Form_pg_attribute attr = TupleDescAttr(tupdesc, attno - 1);
					YbcPgTypeAttrs type_attrs = {attr->atttypmod};

					YbcPgExpr	arg = YBCNewColumnRef(handle,
													  attno,
													  attr->atttypid,
													  attr->attcollation,
													  &type_attrs);

					HandleYBStatus(YBCPgOperatorAppendArg(op_handle, arg));
				}
				else
				{
					/* Should never happen. */
					ereport(ERROR,
							(errcode(ERRCODE_INTERNAL_ERROR),
							 errmsg("unsupported aggregate function argument type")));
				}
			}
		}

		/* Add aggregate operator as scan target. */
		HandleYBStatus(YBCPgDmlAppendTarget(handle, op_handle,
											false /* is_for_secondary_index */ ));
	}
}

/*
 * YbDmlAppendTargets
 *
 * Add targets to the statement.  The colref list is expected to be made up of
 * YbExprColrefDesc nodes.  Unlike YbDmlAppendTargetRegular, it does not do any
 * dropped-columns checking.
 */
void
YbDmlAppendTargets(List *colrefs, YbcPgStatement handle)
{
	ListCell   *lc;
	YbcPgExpr	expr;
	YbcPgTypeAttrs type_attrs;
	YbExprColrefDesc *colref;

	foreach(lc, colrefs)
	{
		colref = lfirst_node(YbExprColrefDesc, lc);
		type_attrs.typmod = colref->typmod;
		expr = YBCNewColumnRef(handle,
							   colref->attno,
							   colref->typid,
							   colref->collid,
							   &type_attrs);
		HandleYBStatus(YBCPgDmlAppendTarget(handle, expr, false /* is_for_secondary_index */ ));
	}
}

void
YbAppendPrimaryColumnRef(YbcPgStatement dml, YbcPgExpr colref)
{
	HandleYBStatus(YbPgDmlAppendColumnRef(dml, colref,
										  false /* is_for_secondary_index */ ));
}

/*
 * YbDmlAppendColumnRefsImpl
 *
 * Add the list of column references used by pushed down expressions to the
 * statement.
 * The colref list is expected to be the list of YbExprColrefDesc nodes.
 */
static void
YbAppendColumnRefsImpl(YbcPgStatement dml, List *colrefs,
					   bool is_for_secondary_index)
{
	ListCell   *lc;

	foreach(lc, colrefs)
	{
		YbExprColrefDesc *param = lfirst_node(YbExprColrefDesc, lc);
		YbcPgTypeAttrs type_attrs = {param->typmod};

		HandleYBStatus(YbPgDmlAppendColumnRef(dml,
											  YBCNewColumnRef(dml,
															  param->attno,
															  param->typid,
															  param->collid,
															  &type_attrs),
											  is_for_secondary_index));
	}
}

void
YbAppendPrimaryColumnRefs(YbcPgStatement dml, List *colrefs)
{
	YbAppendColumnRefsImpl(dml, colrefs, false /* is_for_secondary_index */ );
}

static void
YbApplyPushdownImpl(YbcPgStatement dml, const YbPushdownExprs *pushdown,
					bool is_for_secondary_index)
{
	if (!pushdown)
		return;

	YbAppendColumnRefsImpl(dml, pushdown->colrefs, is_for_secondary_index);
	const uint32_t serialization_version = yb_major_version_upgrade_compatibility > 0
		? yb_major_version_upgrade_compatibility : YbgGetPgVersion();

	ListCell   *lc;

	foreach(lc, pushdown->quals)
	{
		Expr	   *expr = lfirst(lc);

		HandleYBStatus(YbPgDmlAppendQual(dml, YBCNewEvalExprCall(dml, expr), serialization_version,
										 is_for_secondary_index));
	}
}

void
YbApplyPrimaryPushdown(YbcPgStatement dml, const YbPushdownExprs *pushdown)
{
	YbApplyPushdownImpl(dml, pushdown, false /* is_for_secondary_index */ );
}

void
YbApplySecondaryIndexPushdown(YbcPgStatement dml, const YbPushdownExprs *pushdown)
{
	YbApplyPushdownImpl(dml, pushdown, true /* is_for_secondary_index */ );
}

/*
 * Allows to call ApplySortComparator from the PgGate, which does not know
 * Datum, SortSupport data types.
 */
static inline int
yb_sort_comparator_adapter(uint64_t datum1, bool isnull1,
						   uint64_t datum2, bool isnull2, void *state)
{
	return ApplySortComparator((Datum) datum1, isnull1,
							   (Datum) datum2, isnull2, (SortSupport) state);
}

/*
 * YbApplyMergeSortKeys - set up planned merge sort in PgGate
 *
 * Apply merge sort info to the scan. merge stream conditions are expected to be applied separately.
 * Merge sort assumes ordered data, so it is applicable to Index and IndexOnly scan with defined
 * scan order.
 */
static void
YbApplyMergeSortKeys(YbScanDesc ybScan, Scan *pg_scan_plan)
{
	YbMergeScanInfo *merge_scan_info = ybGetMergeScanInfo(pg_scan_plan);
	YbSortInfo *sort_info;
	ScanDirection indexorderdir;
	bool		reverse;

	if (!merge_scan_info)
		return;
	Assert(IsA(pg_scan_plan, IndexOnlyScan) ==
		   ybScan->prepare_params.index_only_scan);
	sort_info = merge_scan_info->sort_cols;
	indexorderdir = (IsA(pg_scan_plan, IndexScan) ?
					 ((IndexScan *) pg_scan_plan)->indexorderdir :
					 ((IndexOnlyScan *) pg_scan_plan)->indexorderdir);
	Assert(!ScanDirectionIsNoMovement(indexorderdir));
	reverse = ScanDirectionIsBackward(indexorderdir);

	/* Create and apply sort keys */
	YbcPgStatement stmt = ybScan->handle;
	YbcSortKey *yb_sort_keys = (YbcSortKey *) palloc(sort_info->numCols * sizeof(YbcSortKey));

	for (int i = 0; i < sort_info->numCols; ++i)
	{
		YbcSortKey *key = &yb_sort_keys[i];

		key->att_idx = sort_info->sortColIdx[i] - 1;
		key->value_idx = ybMergeSortTargetAttno(ybScan,
												sort_info->sortColIdx[i]) - 1;
		key->comparator = yb_sort_comparator_adapter;
		key->sortstate = palloc0(sizeof(SortSupportData));
		SortSupport sort_support = (SortSupport) key->sortstate;

		sort_support->ssup_cxt = CurrentMemoryContext;
		sort_support->ssup_collation = sort_info->collations[i];
		sort_support->ssup_nulls_first = sort_info->nullsFirst[i];
		sort_support->ssup_reverse = reverse;
		sort_support->abbreviate = false;
		PrepareSortSupportFromOrderingOp(sort_info->sortOperators[i], sort_support);
	}
	HandleYBStatus(YBCPgDmlSetMergeSortKeys(stmt, sort_info->numCols, yb_sort_keys));
}

/*
 * Before beginning execution, determine whether any kind of recheck is needed:
 * - YB recheck
 * - PG recheck
 * There is only one condition to avoid both of those: needs_recheck.  Use as
 * little resources as possible to make this determination.  This is largely a
 * dup of YbBeginScan minus the unessential parts.
 * TODO(jason): there may be room for further cleanup/optimization.
 */
bool
YbPredetermineNeedsRecheck(Scan *scan,
						   Relation relation,
						   Relation index,
						   bool xs_want_itup,
						   ScanKey keys,
						   int nkeys)
{
	YbScanDescData ybscan = {0};

	ybExtractScanKeys(keys, nkeys, &ybscan);

	if (YbIsUnsatisfiableCondition(ybscan.nkeys, ybscan.keys))
		return false;

	ybscan.table = relation;
	ybscan.index = index;

	/* Set up the scan plan */
	YbScanPlanData scan_plan;

	ybcSetupScanPlan(xs_want_itup, &ybscan, &scan_plan);

	/*
	 * Determine needs_recheck, which stays false for a scan that no row can
	 * match.  A runtime key holds (Datum) 0 until it is evaluated, which is in
	 * range for every integer type.  So only a constant can make
	 * ybHasOutOfRangeEquality return true here, and that answer holds at
	 * execution too.
	 */
	if (!ybHasOutOfRangeEquality(&ybscan, &scan_plan))
	{
		ybcSetupScanKeys(&ybscan, &scan_plan);
		(void) ybBindScanKeys(&ybscan, &scan_plan, scan,
							  true);	/* is_for_precheck */
	}

	bms_free(scan_plan.hash_key_cols);
	bms_free(scan_plan.key_cols);
	bms_free(scan_plan.qualified_scan_key_cols);
	return ybscan.needs_recheck;
}

/*
 * Begin a scan for
 *   SELECT <Targets> FROM <relation> USING <index> WHERE <Binds>
 * NOTES:
 * - "table" is the table (not index).  Must always be specified.
 * - "index" is the index, if applicable.  NULL otherwise.
 * - "nkeys" and "keys" identify which key columns are provided in the SELECT
 *   WHERE clause.  Can be 0/NULL.
 *   - nkeys = Number of keys.
 *   - keys[].sk_attno = the column's attribute number with respect to
 *     - "table" if sequential scan
 *     - "index" if index (only) scan
 *     Easy way to tell between the two cases is whether index is NULL.
 *     Note: ybc_systable_beginscan can call for either case.
 * - If "xs_want_itup" is true, Postgres layer is expecting an IndexTuple.
 * - "rel_pushdown" defines expressions to push down to the targeted relation.
 *   - sequential scan: table.
 *   - index scan: table (not index).
 *   - index only scan: index.
 * - "idx_pushdown" defines expressions to push down to the index in case of an
 *   index scan.
 */
YbScanDesc
YbBeginScan(Relation table,
			Relation index,
			bool xs_want_itup,
			int nkeys,
			ScanKey keys,
			Scan *pg_scan_plan,
			YbPushdownExprs *rel_pushdown,
			YbPushdownExprs *idx_pushdown,
			List *aggrefs,
			int distinct_prefixlen,
			YbcPgExecParameters *exec_params,
			bool is_internal_scan,
			bool fetch_ybctids_only)
{
	/* Set up Yugabyte scan description */
	YbScanDesc	ybScan = (YbScanDesc) palloc0(sizeof(YbScanDescData));

	/* Flatten keys and store the results in ybScan. */
	ybExtractScanKeys(keys, nkeys, ybScan);

	if (YbIsUnsatisfiableCondition(ybScan->nkeys, ybScan->keys))
	{
		ybScan->quit_scan = true;
		return ybScan;
	}
	ybScan->exec_params = exec_params;
	ybScan->table = table;
	ybScan->index = index;
	ybScan->quit_scan = false;
	ybScan->prepare_params.fetch_ybctids_only = fetch_ybctids_only;

	/* Set up the scan plan */
	YbScanPlanData scan_plan;

	ybcSetupScanPlan(xs_want_itup, ybScan, &scan_plan);

	if (ybHasOutOfRangeEquality(ybScan, &scan_plan))
	{
		elog(DEBUG1, "skipping a scan due to an out-of-range equality");
		ybScan->quit_scan = true;
		bms_free(scan_plan.hash_key_cols);
		bms_free(scan_plan.key_cols);
		return ybScan;
	}

	ybcSetupScanKeys(ybScan, &scan_plan);

	ybScan->handle = YbNewSelect(table, &ybScan->prepare_params);

	/* Set up binds */
	if (!ybBindScanKeys(ybScan, &scan_plan, pg_scan_plan,
						false /* is_for_precheck */ ))
	{
		ybScan->quit_scan = true;
		bms_free(scan_plan.hash_key_cols);
		bms_free(scan_plan.key_cols);
		bms_free(scan_plan.qualified_scan_key_cols);
		return ybScan;
	}

	/*
	 * Set up targets.  There are two separate cases:
	 * - aggregate pushdown
	 * - not aggregate pushdown
	 * This ought to be reworked once aggregate pushdown supports a mix of
	 * non-aggregate and aggregate targets.
	 */
	if (aggrefs != NIL)
	{
		YbDmlAppendTargetsAggregate(aggrefs, pg_scan_plan, ybScan->target_desc,
									index, xs_want_itup, ybScan->handle);

		/*
		 * TODO(#38305): once merge scans are refused aggregate pushdown, no
		 * merge scan reaches this branch, so drop this call and make the
		 * attnums of ybSetupMergeSortTargets required.
		 */
		ybSetupMergeSortTargets(ybScan, pg_scan_plan, NULL);
	}
	else
		ybcSetupTargets(ybScan, &scan_plan, pg_scan_plan);

	YbApplyPrimaryPushdown(ybScan->handle, rel_pushdown);
	YbApplySecondaryIndexPushdown(ybScan->handle, idx_pushdown);

	/*
	 * Set the current syscatalog version (will check that we are up to
	 * date). Avoid it for internal syscatalog requests because that is the way
	 * it has been since the early days of YSQL. For tighter correctness, it
	 * should be sent for syscatalog requests, but this will result in more
	 * cases of catalog version mismatch.
	 * TODO(jason): revisit this for #15080.
	 *
	 * Initdb and walsender don't have local catalog version, so ignore for
	 * those cases as well.
	 */
	if (!(is_internal_scan && IsSystemRelation(table)) &&
		!IsBootstrapProcessingMode() &&
		MyBackendType != B_WAL_SENDER &&
		MyBackendType != YB_YSQL_CONN_MGR_WAL_SENDER)
		YbSetCatalogCacheVersion(ybScan->handle,
								 YbGetCatalogCacheVersion());

	/* Set distinct prefix length. */
	if (distinct_prefixlen > 0)
		YBCPgSetDistinctPrefixLength(ybScan->handle, distinct_prefixlen);

	YbApplyMergeSortKeys(ybScan, pg_scan_plan);

	bms_free(scan_plan.hash_key_cols);
	bms_free(scan_plan.key_cols);
	bms_free(scan_plan.qualified_scan_key_cols);
	return ybScan;
}

/*
 * There are two levels of recheck:
 * - YB recheck
 * - PG recheck
 * If YB recheck can make perfect yes/no decisions, then PG recheck is not
 * needed.
 *
 * Since the logic for determining whether YB recheck can make perfect
 * decisions and for actually performing the YB recheck are tightly coupled,
 * this function shares the code for both modes:
 * - For determining whether PG recheck may be needed: tup is NULL, and
 *   return...
 *   - false: tuples definitely will not need PG recheck
 *   - true: tuples might perform PG recheck
 * - For actually executing YB recheck: tup is not NULL, and return...
 *   - false: in case PG recheck is...
 *     - needed: tup needs PG recheck
 *     - not needed: tup is a valid match
 *   - true: tup definitely mismatches
 */
static bool
ybRecheck(HeapTuple tup, YbScanDesc ybScan)
{
	ScanKey    *keys = ybScan->keys;
	AttrNumber *sk_attno = ybScan->target_key_attnums;
	bool		is_determining_pg_recheck_mode = !tup;

	/*
	 * Neither YB recheck nor PG recheck is needed if all scan keys are bound.
	 * The caller is expected to avoid calling this function in that case.
	 */
	Assert(ybScan->needs_recheck);

	/*
	 * Index Only Scan never goes through YB recheck, so it makes no sense to
	 * call this function in that case.
	 */
	Assert(!ybScan->prepare_params.index_only_scan);

	for (int i = 0; i < ybScan->nkeys; i += YbGetLengthOfKey(&keys[i]))
	{
		/* TODO: support expressions */
		if (sk_attno[i] == InvalidAttrNumber)
		{
			if (is_determining_pg_recheck_mode)
				return true;
			continue;
		}

		/*
		 * res_datum is ill-defined when length of key is not 1, but such cases
		 * would continue/return before we get to read res_datum.
		 *
		 * Both res_datum and is_null are ill-defined when
		 * is_determining_pg_recheck_mode, but we don't read those values in
		 * that case.
		 */
		ScanKey		key = keys[i];
		bool		is_null = false;
		Datum		res_datum = (tup ?
								 heap_getattr(tup, sk_attno[i],
											  ybScan->target_desc, &is_null) :
								 PointerGetDatum(NULL));

		if (key->sk_flags & SK_SEARCHNULL)
		{
			if (is_determining_pg_recheck_mode || is_null)
				continue;
			else
				return true;
		}

		if (key->sk_flags & SK_SEARCHNOTNULL)
		{
			if (is_determining_pg_recheck_mode || !is_null)
				continue;
			else
				return true;
		}

		if (key->sk_flags == 0)
		{
			bool		matches;

			if (is_determining_pg_recheck_mode)
				continue;
			if (is_null)
				return true;

			matches = DatumGetBool(FunctionCall2Coll(&key->sk_func,
													 key->sk_collation,
													 res_datum,
													 key->sk_argument));

			if (!matches)
				return true;
		}

		/* TODO: support the different search options like SK_SEARCHARRAY. */
		if (is_determining_pg_recheck_mode)
			return true;
	}

	return false;
}

/*
 * Whether rows returned by DocDB may need to go through PG recheck.  This
 * function is ready to be called after calling ybBindScanKeys, which sets some
 * variables that are read here.  There is an implicit assumption that this
 * returns false for heap/system scans.
 */
inline bool
YbNeedsPgRecheck(YbScanDesc yb_scan)
{
	if (!yb_scan->needs_recheck)
		return false;

	/*
	 * Index Only Scan does not go through YB recheck like the other scans.  So
	 * needs_recheck means we need PG recheck.
	 */
	if (yb_scan->prepare_params.index_only_scan)
		return true;

	/*
	 * If YB recheck cannot always make a clear decision, we need to fall back
	 * to PG recheck.
	 */
	return ybRecheck(NULL /* tup */ , yb_scan);
}

HeapTuple
ybc_getnext_heaptuple(YbScanDesc ybScan, ScanDirection dir)
{
	HeapTuple	tup = NULL;

	if (ybScan->quit_scan)
		return NULL;

	/* Loop over rows from pggate. */
	while (HeapTupleIsValid(tup = ybcFetchNextHeapTuple(ybScan, dir)))
	{
		if (!ybScan->needs_recheck)
			return tup;

		/*
		 * Do a YB recheck first before deferring to a PG recheck if needed.
		 * In case of heap/system scans, this is the main check, and it is
		 * unexpected to need a PG recheck as there is no such code to do that.
		 */
		if (ybRecheck(tup, ybScan))
		{
			YBCPgIncrementIndexRecheckCount();
			heap_freetuple(tup);
			continue;
		}
		break;
	}
	return tup;
}

IndexTuple
ybc_getnext_indextuple(YbScanDesc ybScan, ScanDirection dir)
{
	if (ybScan->quit_scan)
		return NULL;
	return ybcFetchNextIndexTuple(ybScan, dir);
}

bool
ybc_getnext_aggslot(IndexScanDesc scan, YbcPgStatement handle,
					bool index_only_scan)
{
	Assert(scan->yb_agg_slot);

	/*
	 * As of 2023-08-10, the relid passed into ybFetchNext is not going to
	 * be used as it is only used when there are system targets, not
	 * counting the internal ybbasectid lookup to the index.
	 * YbDmlAppendTargetsAggregate only adds that ybbasectid plus operator
	 * targets.
	 * TODO(jason): this may need to be revisited when supporting GROUP BY
	 * aggregate pushdown where system columns are directly targeted.
	 */
	ybFetchNext(handle, scan->yb_agg_slot, InvalidOid /* relid */ );
	/* For IndexScan, hack to make index_getnext think there are tuples. */
	if (!index_only_scan)
		scan->xs_hitup = (HeapTuple) 1;
	return !TTS_EMPTY(scan->yb_agg_slot);
}

void
ybc_free_ybscan(YbScanDesc ybscan)
{
	/*
	 * YB Bitmap Table Scans instantiate the biss_ScanDesc of their children
	 * Bitmap Index Scans, even if it will not be executed. Other nodes
	 * (like Index Scan) have their ScanDesc set when ExecInitIndexScan is
	 * called.
	 *
	 * If the index scan is never executed, then we never even reach this point.
	 *
	 * If the bitmap scan is never executed, it still has a valid biss_ScanDesc,
	 * even though it's YbScanDesc was not set. We need to cleanup after the
	 * biss_ScanDesc but not the YbScanDesc.
	 */
	if (PointerIsValid(ybscan))
	{
		YBCPgDeleteStatement(ybscan->handle);
		pfree(ybscan);
	}
}

static SysScanDesc
YbBuildSysScanDesc(Relation relation, Snapshot snapshot, YbSysScanBase ybscan)
{
	SysScanDesc scan_desc = palloc0(sizeof(SysScanDescData));

	scan_desc->heap_rel = relation;
	scan_desc->snapshot = snapshot;
	scan_desc->ybscan = ybscan;
	return scan_desc;
}

static SysScanDesc
YbBuildOptimizedSysTableScan(Relation relation,
							 Oid indexId,
							 bool indexOK,
							 Snapshot snapshot,
							 int nkeys,
							 ScanKey key)
{
	if (relation->rd_id == InheritsRelationId)
		return YbBuildSysScanDesc(relation,
								  snapshot,
								  yb_pg_inherits_beginscan(relation, key,
														   nkeys, indexId));
	return NULL;
}

SysScanDesc
ybc_systable_beginscan(Relation relation,
					   Oid indexId,
					   bool indexOK,
					   Snapshot snapshot,
					   int nkeys,
					   ScanKey key)
{
	SysScanDesc scan = (IsBootstrapProcessingMode() ?
						NULL :
						YbBuildOptimizedSysTableScan(relation, indexId,
													 indexOK, snapshot, nkeys,
													 key));

	return (scan ?
			scan :
			ybc_systable_begin_default_scan(relation, indexId, indexOK,
											snapshot, nkeys, key));
}

static HeapTuple
ybc_systable_getnext(YbSysScanBase default_scan)
{
	YbDefaultSysScan scan = (void *) default_scan;

	Assert(PointerIsValid(scan->ybscan));

	HeapTuple	tuple = ybc_getnext_heaptuple(scan->ybscan,
											  true);	/* is_forward_scan */

	return tuple;
}

static void
ybc_systable_endscan(YbSysScanBaseData *default_scan)
{
	YbDefaultSysScan scan = (void *) default_scan;

	ybc_free_ybscan(scan->ybscan);
	pfree(scan);
}

static YbSysScanVirtualTable yb_default_scan = {
	.next = &ybc_systable_getnext,
	.end = &ybc_systable_endscan
};

SysScanDesc
ybc_systable_begin_default_scan(Relation relation,
								Oid indexId,
								bool indexOK,
								Snapshot snapshot,
								int nkeys,
								ScanKey keys)
{
	Relation	index = NULL;

	/*
	 * Look up the index to scan with if we can. If the index is the primary key which is part
	 * of the table in YugaByte, we should scan the table directly.
	 */
	if (indexOK && !IgnoreSystemIndexes && !ReindexIsProcessingIndex(indexId))
	{
		index = RelationIdGetRelation(indexId);
		if (index->rd_index->indisprimary)
		{
			RelationClose(index);
			index = NULL;
		}

		if (index)
		{
			/*
			 * Change attribute numbers to be index column numbers.
			 * - This conversion is the same as function systable_beginscan() in file "genam.c". If we
			 *   ever reuse Postgres index code, this conversion is a must because the key entries must
			 *   match what Postgres code expects.
			 *
			 * - When selecting using INDEX, the key values are bound to the IndexTable, so index attnum
			 *   must be used for bindings.
			 */
			for (int i = 0; i < nkeys; ++i)
				keys[i].sk_attno = YbGetIndexAttnum(index, keys[i].sk_attno);
		}
	}

	YbDefaultSysScan scan = palloc0(sizeof(YbDefaultSysScanData));

	/*
	 * In case of an index scan here, it would do a full scan and use local
	 * filtering.
	 */
	scan->ybscan = YbBeginScan(relation,
							   index,
							   false,	/* xs_want_itup */
							   nkeys,
							   keys,
							   NULL,	/* pg_scan_plan */
							   NULL,	/* rel_pushdown */
							   NULL,	/* idx_pushdown */
							   NULL,	/* aggrefs */
							   0,	/* distinct_prefixlen */
							   NULL,	/* exec_params */
							   true,	/* is_internal_scan */
							   false);	/* fetch_ybctids_only */
	Assert(!YbNeedsPgRecheck(scan->ybscan));

	scan->base.vtable = &yb_default_scan;

	if (index)
		RelationClose(index);

	return YbBuildSysScanDesc(relation, snapshot, &scan->base);
}

TableScanDesc
ybc_heap_beginscan(Relation relation,
				   Snapshot snapshot,
				   int nkeys,
				   ScanKey keys,
				   uint32 flags)
{
	TableScanDesc tsdesc = palloc(sizeof(TableScanDescData));

	tsdesc->rs_rd = relation;
	tsdesc->rs_snapshot = snapshot;
	tsdesc->rs_nkeys = nkeys;
	tsdesc->rs_key = keys;
	tsdesc->rs_flags = flags;
	tsdesc->rs_parallel = NULL;
	tsdesc->ybscan = YbBeginScan(tsdesc->rs_rd,
								 NULL,	/* index */
								 false, /* xs_want_itup */
								 tsdesc->rs_nkeys,
								 tsdesc->rs_key,
								 NULL,	/* pg_scan_plan */
								 NULL,	/* rel_pushdown */
								 NULL,	/* idx_pushdown */
								 NULL,	/* aggrefs */
								 0, /* distinct_prefixlen */
								 NULL,	/* exec_params */
								 false, /* is_internal_scan */
								 false);	/* fetch_ybctids_only */

	Assert(!YbNeedsPgRecheck(tsdesc->ybscan));

	return tsdesc;
}

HeapTuple
ybc_heap_getnext(TableScanDesc tsdesc)
{
	HeapTuple	tuple;

	Assert(PointerIsValid(tsdesc->ybscan));
	tuple = ybc_getnext_heaptuple(tsdesc->ybscan, true /* is_forward_scan */ );

	return tuple;
}

void
ybc_heap_endscan(TableScanDesc tsdesc)
{
	if (tsdesc->rs_flags & SO_TEMP_SNAPSHOT)
		UnregisterSnapshot(tsdesc->rs_snapshot);
	ybc_free_ybscan(tsdesc->ybscan);
}

/*
 * Build a Scan node with a targetlist containing the columns required for
 * index backfill. This creates Var nodes for each column needed by the index,
 * allowing YbBeginScan to use its standard column projection logic.
 */
static Scan *
ybcBuildScanPlanForIndexBuild(Relation relation, IndexInfo *indexInfo)
{
	Scan	   *scan_plan;
	TupleDesc	tupdesc = RelationGetDescr(relation);
	List	   *targetlist = NIL;
	Var		   *ybctid_var;
	TargetEntry *ybctid_tle;
	int			i;
	int			idx;
	int			resno = 1;
	/*
	 * Use varno=1 since this is always scanning the base relation.
	 * Concurrent index creation in postgres is restricted to one index
	 * per table/statement (unlike the non-concurrent index creation process).
	 * As a result, we're guaranteed that only one table is involved in the process,
	 * and said table is opened for inspection first, leading to it being varno=1.
	 */
	const Index varno = 1;

	/* This function is only for Yugabyte relations */
	Assert(IsYBRelation(relation));

	/*
	 * Use YbAttnumBmsState for bitmapset operations. This handles the
	 * min_attr offset correctly for Yugabyte relations which may have
	 * different system columns than standard Postgres relations.
	 * Initialize at declaration since min_attr is const.
	 */
	YbAttnumBmsState required_attrs = ybcAttnumBmsConstruct();

	/*
	 * Always need ybctid for index entry construction. Add it directly to
	 * targetlist since it's the only system column allowed in indexes.
	 */
	ybctid_var = makeVar(varno,
						 YBTupleIdAttributeNumber,
						 BYTEAOID,
						 -1,		/* typmod */
						 InvalidOid,	/* collation */
						 0);		/* varlevelsup */
	ybctid_tle = makeTargetEntry((Expr *) ybctid_var,
								 resno++,
								 NULL,		/* resname */
								 false);	/* resjunk */
	targetlist = lappend(targetlist, ybctid_tle);

	/* Add columns directly referenced in the index */
	for (i = 0; i < indexInfo->ii_NumIndexAttrs; i++)
	{
		AttrNumber	attnum = indexInfo->ii_IndexAttrNumbers[i];

		/*
		 * attnum == 0 means this is an expression index column,
		 * which will be handled by extracting vars from ii_Expressions.
		 */
		if (attnum > 0)
			ybcAttnumBmsAdd(&required_attrs, attnum);
	}

	/*
	 * Add columns referenced in index expressions.
	 * Use ybcPullVarattnosIntoAttnumBms which handles the min_attr offset.
	 */
	ybcPullVarattnosIntoAttnumBms(indexInfo->ii_Expressions, varno,
								  &required_attrs);

	/*
	 * Add columns referenced in partial index predicate.
	 */
	ybcPullVarattnosIntoAttnumBms(indexInfo->ii_Predicate, varno,
								  &required_attrs);

	/*
	 * Build targetlist with Var nodes for each required column.
	 */
	idx = -1;
	while ((idx = bms_next_member(required_attrs.bms, idx)) >= 0)
	{
		AttrNumber	attnum = ybcAttnumBmsAttnum(&required_attrs, idx);
		Var		   *var;
		TargetEntry *tle;
		Form_pg_attribute attr;

		if (attnum == InvalidAttrNumber)
		{
			/*
			 * A whole-row reference in the index expressions or predicate.
			 * ybcBuildRequiredAttrs fetches every column for a varattno 0
			 * target.
			 */
			var = makeVar(varno,
						  InvalidAttrNumber,
						  RelationGetForm(relation)->reltype,
						  -1,		/* typmod */
						  InvalidOid,	/* collation */
						  0);		/* varlevelsup */
		}
		else
		{
			/*
			 * Only non-system columns should be in required_attrs. ybctid is
			 * handled separately above, and other system columns cannot be
			 * indexed.
			 */
			Assert(attnum > 0);

			/*
			 * Verify the column exists and is not dropped. The parser should
			 * have already rejected any attempt to create an index on a
			 * dropped or non-existent column, so this is just a sanity check.
			 */
			Assert(attnum <= tupdesc->natts);
			attr = TupleDescAttr(tupdesc, attnum - 1);
			Assert(!attr->attisdropped);

			var = makeVar(varno,
						  attnum,
						  attr->atttypid,
						  attr->atttypmod,
						  attr->attcollation,
						  0);	/* varlevelsup */
		}

		tle = makeTargetEntry((Expr *) var,
							  resno++,
							  NULL,		/* resname */
							  false);	/* resjunk */
		targetlist = lappend(targetlist, tle);
	}

	ybcAttnumBmsDestroy(&required_attrs);

	/* Create the Scan node */
	scan_plan = makeNode(Scan);
	scan_plan->scanrelid = varno;
	scan_plan->plan.targetlist = targetlist;
	scan_plan->plan.qual = NIL;	/* No quals for backfill scan */

	return scan_plan;
}

/*
 * ybc_heap_beginscan_for_index_build
 *		Begin a heap scan specifically for index build/backfill operations.
 *
 * Unlike the regular heap scan which fetches all columns, this function
 * only requests the columns needed for the index:
 *   - Columns referenced in ii_IndexAttrNumbers (index key and non-key columns)
 *   - Columns referenced in ii_Expressions (expression index columns)
 *   - Columns referenced in ii_Predicate (partial index predicate)
 *   - ybctid (always needed for index entry construction)
 *
 * This optimization significantly reduces the amount of data read from
 * DocDB during index backfill, especially for tables especially for tables
 * with many columns where a given index references only a few.
 */
TableScanDesc
ybc_heap_beginscan_for_index_build(Relation relation,
								   Snapshot snapshot,
								   IndexInfo *indexInfo,
								   YbPushdownExprs *yb_pushdown)
{
	TableScanDesc tsdesc = palloc(sizeof(TableScanDescData));
	Scan	   *pg_scan_plan;

	pg_scan_plan = ybcBuildScanPlanForIndexBuild(relation, indexInfo);

	tsdesc->rs_rd = relation;
	tsdesc->rs_snapshot = snapshot;
	tsdesc->rs_nkeys = 0;
	tsdesc->rs_key = NULL;
	tsdesc->rs_flags = SO_TYPE_SEQSCAN;
	tsdesc->rs_parallel = NULL;
	tsdesc->ybscan = YbBeginScan(tsdesc->rs_rd,
								 NULL,	/* index */
								 false, /* xs_want_itup */
								 tsdesc->rs_nkeys,
								 tsdesc->rs_key,
								 pg_scan_plan,
								 yb_pushdown,
								 NULL,	/* idx_pushdown */
								 NIL,	/* aggrefs */
								 0,		/* distinct_prefixlen */
								 NULL,	/* exec_params */
								 false, /* is_internal_scan */
								 false);	/* fetch_ybctids_only */

	return tsdesc;
}

/* --------------------------------------------------------------------------------------------- */

/*
 * ybcGetForeignRelSize
 *		Obtain relation size estimates for a foreign table
 */
void
ybcGetForeignRelSize(PlannerInfo *root,
					 RelOptInfo *baserel,
					 Oid foreigntableid)
{
	if (baserel->tuples < 0)
		baserel->tuples = YBC_DEFAULT_NUM_ROWS;

	/* Set the estimate for the total number of rows (tuples) in this table. */
	if (yb_enable_base_scans_cost_model ||
		yb_enable_optimizer_statistics)
	{
		set_baserel_size_estimates(root, baserel);
	}
	else
	{
		/*
		 * Initialize the estimate for the number of rows returned by this
		 * query.  This does not yet take into account the restriction clauses,
		 * but it will be updated later by ybcIndexCostEstimate once it
		 * inspects the clauses.
		 */
		baserel->rows = baserel->tuples;
	}

	/*
	 * Test any indexes of rel for applicability also.
	 */
	check_index_predicates(root, baserel);
}

void
ybcCostEstimate(RelOptInfo *baserel, Selectivity selectivity,
				bool is_backwards_scan, bool is_seq_scan,
				bool is_uncovered_idx_scan,
				Cost *startup_cost, Cost *total_cost,
				Oid index_tablespace_oid)
{
	if (is_seq_scan && !enable_seqscan)
		*startup_cost = disable_cost;
	else
		*startup_cost = (yb_enable_optimizer_statistics ?
						 yb_network_fetch_cost :
						 0);

	/*
	 * Yugabyte-specific per-tuple cost considerations:
	 *   - 10x the regular CPU cost to account for network/RPC + DocDB overhead.
	 *   - backwards scan scale factor as it will need that many more fetches
	 *     to get all rows/tuples.
	 *   - uncovered index scan is more costly than index-only or seq scan because
	 *     it requires extra request to the main table.
	 */
	double		tsp_cost = 0.0;
	bool		is_valid_tsp_cost = (!is_uncovered_idx_scan &&
									 get_yb_tablespace_cost(index_tablespace_oid,
															&tsp_cost));
	Cost		yb_per_tuple_cost_factor = YB_DEFAULT_PER_TUPLE_COST;

	if (is_valid_tsp_cost && yb_per_tuple_cost_factor > tsp_cost)
		yb_per_tuple_cost_factor = tsp_cost;

	Assert(!is_valid_tsp_cost || tsp_cost != 0);
	if (is_backwards_scan)
		yb_per_tuple_cost_factor *= YBC_BACKWARDS_SCAN_COST_FACTOR;
	if (is_uncovered_idx_scan)
		yb_per_tuple_cost_factor *= YBC_UNCOVERED_INDEX_COST_FACTOR;

	Cost		cost_per_tuple = (cpu_tuple_cost * yb_per_tuple_cost_factor +
								  baserel->baserestrictcost.per_tuple);

	*startup_cost += baserel->baserestrictcost.startup;

	*total_cost = (*startup_cost + cost_per_tuple * baserel->tuples *
				   selectivity);
}

/*
 * Evaluate the selectivity for yb_hash_code qualifiers.
 * Returns 1.0 if there are no yb_hash_code comparison expressions for this
 * index.
 */
static double
ybcEvalHashSelectivity(List *hashed_rinfos)
{
	bool		greatest_set = false;
	int			greatest = 0;

	bool		lowest_set = false;
	int			lowest = USHRT_MAX;
	double		selectivity;
	ListCell   *lc;

	foreach(lc, hashed_rinfos)
	{
		RestrictInfo *rinfo = (RestrictInfo *) lfirst(lc);
		Expr	   *clause = rinfo->clause;

		Assert(IsA(clause, OpExpr));
		OpExpr	   *op = (OpExpr *) clause;
		Node	   *other_operand = (Node *) lsecond(op->args);

		if (!IsA(other_operand, Const))
			continue;

		int			strategy;
		Oid			lefttype;
		Oid			righttype;

		get_op_opfamily_properties(((OpExpr *) clause)->opno,
								   INTEGER_LSM_FAM_OID,
								   false,
								   &strategy,
								   &lefttype,
								   &righttype);

		int			signed_val = ((Const *) other_operand)->constvalue;

		signed_val = signed_val < 0 ? 0 : signed_val;
		uint32_t	val = signed_val > USHRT_MAX ? USHRT_MAX : signed_val;

		/*
		 * The goal here is to calculate selectivity based on qualifiers.
		 *
		 * 1. yb_hash_code(hash_col) -- Single Key selectivity
		 * 2. yb_hash_code(hash_col) >= ABC and yb_hash_code(hash_col) <= XYZ
		 *    This specifically means that we return all the hash codes between
		 *    ABC and XYZ. YBCEvalHashValueSelectivity takes in ABC and XYZ as
		 *    arguments and finds the number of buckets to search to return what
		 *    is required. If it needs to search 16 buckets out of 48 buckets
		 *    then the selectivity is 0.33 which YBCEvalHashValueSelectivity
		 *    returns.
		 */
		switch (strategy)
		{
			case BTLessStrategyNumber:
				yb_switch_fallthrough();
			case BTLessEqualStrategyNumber:
				greatest_set = true;
				greatest = val > greatest ? val : greatest;
				break;
			case BTGreaterEqualStrategyNumber:
				yb_switch_fallthrough();
			case BTGreaterStrategyNumber:
				lowest_set = true;
				lowest = val < lowest ? val : lowest;
				break;
			case BTEqualStrategyNumber:
				return YBC_SINGLE_KEY_SELECTIVITY;
			default:
				break;
		}

		if (greatest == lowest && greatest_set && lowest_set)
			break;
	}

	if (!greatest_set && !lowest_set)
		return 1.0;

	greatest = greatest_set ? greatest : INT32_MAX;
	lowest = lowest_set ? lowest : INT32_MIN;

	selectivity = YBCEvalHashValueSelectivity(lowest, greatest);
#ifdef SELECTIVITY_DEBUG
	elog(DEBUG4, "yb_hash_code selectivity is %f", selectivity);
#endif
	return selectivity;
}

/*
 * Evaluate the selectivity for some qualified cols given the hash and key cols.
 */
static double
ybcIndexEvalClauseSelectivity(double reltuples,
							  Bitmapset *qualified_scan_key_cols,
							  bool is_unique_idx,
							  Bitmapset *hash_key_cols,
							  Bitmapset *key_cols)
{
	/*
	 * If there is no search condition, or not all of the hash columns have
	 * search conditions, it will be a full-table scan.
	 */
	if (bms_is_empty(qualified_scan_key_cols) ||
		!bms_is_subset(hash_key_cols, qualified_scan_key_cols))
	{
		return YBC_FULL_SCAN_SELECTIVITY;
	}

	/*
	 * Otherwise, it will be either a full key lookup or range scan
	 * on a hash key.
	 */
	if (bms_is_subset(key_cols, qualified_scan_key_cols))
	{
		/* For unique indexes full key guarantees single row. */
		if (is_unique_idx)
			return ((reltuples == 0) ?
					YBC_SINGLE_ROW_SELECTIVITY :
					(double) (1.0 / reltuples));
		else
			return YBC_SINGLE_KEY_SELECTIVITY;
	}

	return YBC_HASH_SCAN_SELECTIVITY;
}

Oid
ybc_get_attcollation(TupleDesc desc, AttrNumber attnum)
{
	return (attnum > 0 ?
			TupleDescAttr(desc, attnum - 1)->attcollation :
			InvalidOid);
}

bool
yb_is_hashed(Expr *clause, IndexOptInfo *index)
{
	bool		is_hashed = false;
	Node	   *leftop;

	if (IsA(clause, OpExpr))
	{
		leftop = get_leftop(clause);
		if (IsA(leftop, FuncExpr))
		{
			is_hashed = (((FuncExpr *) leftop)->funcid == F_YB_HASH_CODE);
			ListCell   *ls;

			if (is_hashed)
			{
				/*
				 * YB: We aren't going to push down a yb_hash_code call
				 * if we matched the call against an expression
				 */
				foreach(ls, index->indexprs)
				{
					Node	   *indexpr = (Node *) lfirst(ls);

					if (indexpr && IsA(indexpr, RelabelType))
						indexpr = (Node *) ((RelabelType *) indexpr)->arg;
					if (equal(indexpr, leftop))
					{
						is_hashed = false;
						break;
					}
				}
			}
		}
	}
	return is_hashed;
}

/*
 * Compute index access portion of IndexScan/IndexOnlyScan node.
 *   - Table row fetch costs are added by cost_index().
 *   - When yb_enable_optimizer_statistics is false, this function also updates
 *     baserel->rows if the current index qual is more selective than the ones
 *     seen so far.  i.e.: the table cardinality is determined by the most
 *     selective index qual regardless of the access path that is eventually
 *     chosen.
 */
void
ybcIndexCostEstimate(struct PlannerInfo *root, IndexPath *path,
					 Selectivity *selectivity, Cost *startup_cost,
					 Cost *total_cost)
{
	IndexOptInfo *indexinfo = path->indexinfo;
	bool		is_primary = false;
	RelOptInfo *baserel = path->path.parent;
	ListCell   *lc;
	bool		is_backwards_scan = path->indexscandir == BackwardScanDirection;
	bool		is_unique = indexinfo->unique;
	bool		is_partial_idx = (indexinfo->indpred != NIL &&
								  indexinfo->predOK);
	Bitmapset  *const_quals = NULL;
	List	   *hashed_rinfos = NIL;
	List	   *clauses = NIL;
	double		baserel_rows_estimate;


	if (!indexinfo->hypothetical)
	{
		/* Hypothetical index cannot be primary index */
		Relation	index = RelationIdGetRelation(indexinfo->indexoid);

		is_primary = index->rd_index->indisprimary;
		RelationClose(index);
	}

	/* Primary-index scans are always covered in Yugabyte (internally) */
	bool		is_uncovered_idx_scan = (!is_primary &&
										 path->path.pathtype != T_IndexOnlyScan);

	YbScanPlanData scan_plan;

	memset(&scan_plan, 0, sizeof(scan_plan));

	if (is_primary || indexinfo->hypothetical)
	{
		RangeTblEntry *rte = planner_rt_fetch(indexinfo->rel->relid, root);

		Assert(rte->rtekind == RTE_RELATION);
		Oid			baserel_oid = rte->relid;

		scan_plan.target_relation = RelationIdGetRelation(baserel_oid);
	}
	else
	{
		scan_plan.target_relation = RelationIdGetRelation(indexinfo->indexoid);
	}

	for (int i = 0; i < indexinfo->nkeycolumns; i++)
	{
		int			bms_idx;

		if (indexinfo->hypothetical)
			bms_idx = YBAttnumToBmsIndexWithMinAttr(YBFirstLowInvalidAttributeNumber,
													i + 1);
		else
		{
			if (is_primary)
				bms_idx = YBAttnumToBmsIndex(scan_plan.target_relation, indexinfo->indexkeys[i]);
			else
				bms_idx = YBAttnumToBmsIndex(scan_plan.target_relation, i + 1);
		}

		if (i < indexinfo->nhashcolumns)
		{
			scan_plan.hash_key_cols = bms_add_member(scan_plan.hash_key_cols, bms_idx);
		}
		scan_plan.key_cols = bms_add_member(scan_plan.key_cols, bms_idx);
	}

	/* Find out the search conditions on the key columns */
	foreach(lc, path->indexclauses)
	{
		IndexClause *iclause = lfirst_node(IndexClause, lc);
		int			indexcol = iclause->indexcol;
		ListCell   *lc2;

		foreach(lc2, iclause->indexquals)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc2);
			AttrNumber	attnum = (is_primary ?
								  path->indexinfo->indexkeys[indexcol] :
								  (indexcol + 1));
			Expr	   *clause = rinfo->clause;
			int			bms_idx = YBAttnumToBmsIndex(scan_plan.target_relation, attnum);

			if (IsA(clause, NullTest))
			{
				const_quals = bms_add_member(const_quals, bms_idx);
				ybcAddAttributeColumn(&scan_plan, attnum);
			}
			else
			{
				OpExpr	   *op = (OpExpr *) clause;
				Oid			clause_op = op->opno;
				Node	   *other_operand = (Node *) lsecond(op->args);
				Oid			opfamily = path->indexinfo->opfamily[indexcol];

				/*
				 * If specified, skip boolean index qual to avoid the row count
				 * estimate change, a side effect introduced by the fix for
				 * https://github.com/yugabyte/yugabyte-db/issues/26266
				 * for backward compatibility.  See the function header
				 * comment and around the lines updating baserel->rows, too.
				 */
				if (OidIsValid(clause_op) &&
					(!yb_ignore_bool_cond_for_legacy_estimate ||
					 !IsBooleanOpfamily(opfamily)))
				{
					ybcAddAttributeColumn(&scan_plan, attnum);
					if (other_operand && IsA(other_operand, Const))
						const_quals = bms_add_member(const_quals, bms_idx);
				}
			}

			if (yb_is_hashed(clause, path->indexinfo))
				hashed_rinfos = lappend(hashed_rinfos, rinfo);
			else
				clauses = lappend(clauses, rinfo);
		}
	}
	if (hashed_rinfos != NIL)
	{
		*selectivity = ybcEvalHashSelectivity(hashed_rinfos);
		baserel_rows_estimate = baserel->tuples * (*selectivity);
	}
	else
	{
		if (yb_enable_optimizer_statistics)
		{
			*selectivity = clauselist_selectivity(root /* PlannerInfo */ ,
												  clauses,
												  path->indexinfo->rel->relid /* varrelid */ ,
												  JOIN_INNER,
												  NULL /* SpecialJoinInfo */ );
			baserel_rows_estimate = (baserel->tuples * (*selectivity) >= 1 ?
									 baserel->tuples * (*selectivity) :
									 1);
		}
		else
		{
			*selectivity = ybcIndexEvalClauseSelectivity(baserel->tuples,
														 scan_plan.qualified_scan_key_cols,
														 is_unique,
														 scan_plan.hash_key_cols,
														 scan_plan.key_cols);
			baserel_rows_estimate = baserel->tuples * (*selectivity);
		}
	}

	path->path.rows = baserel_rows_estimate;

	/*
	 * For partial indexes, scale down the rows to account for the predicate.
	 * Do this after setting the baserel rows since this does not apply to base rel.
	 */
	if (!yb_enable_optimizer_statistics && is_partial_idx)
		*selectivity *= YBC_PARTIAL_IDX_PRED_SELECTIVITY;

	ybcCostEstimate(baserel, *selectivity, is_backwards_scan,
					false /* is_seq_scan */ , is_uncovered_idx_scan,
					startup_cost, total_cost,
					path->indexinfo->reltablespace);

	/* Merge scan should not be possible in non-CBO mode. */
	Assert(!path->yb_index_path_info.merge_scan_info);

	if (!yb_enable_optimizer_statistics)
	{
		/*
		 * Try to evaluate the number of rows this baserel might return.
		 * We cannot rely on the join conditions here (e.g. t1.c1 = t2.c2) because
		 * they may not be applied if another join path is chosen.
		 * So only use the t1.c1 = <const_value> quals (filtered above) for this.
		 */
		double		const_qual_selectivity = ybcIndexEvalClauseSelectivity(baserel->tuples,
																		   const_quals,
																		   is_unique,
																		   scan_plan.hash_key_cols,
																		   scan_plan.key_cols);

		baserel_rows_estimate = const_qual_selectivity * baserel->tuples;

		if (baserel_rows_estimate < baserel->rows)
			baserel->rows = baserel_rows_estimate;
	}

	RelationClose(scan_plan.target_relation);
}

static bool
YbFetchRowData(YbcPgStatement ybc_stmt, Relation relation, Datum ybctid,
			   Datum *values, bool *nulls, YbcPgSysColumns *syscols)
{
	bool		has_data = false;
	TupleDesc	tupdesc = RelationGetDescr(relation);

	/* Bind ybctid to identify the current row. */
	YbcPgExpr	ybctid_expr = YBCNewConstant(ybc_stmt,
											 BYTEAOID,
											 InvalidOid,
											 ybctid,
											 false);

	HandleYBStatus(YBCPgDmlBindColumn(ybc_stmt, YBTupleIdAttributeNumber,
									  ybctid_expr));

	/*
	 * Set up the scan targets. For index-based scan we need to return all "real" columns.
	 */
	for (AttrNumber attnum = 1; attnum <= tupdesc->natts; attnum++)
	{
		if (!TupleDescAttr(tupdesc, attnum - 1)->attisdropped)
			YbDmlAppendTargetRegular(tupdesc, attnum, ybc_stmt);
	}
	YbDmlAppendTargetSystem(YBTupleIdAttributeNumber, ybc_stmt);

	/*
	 * Execute the select statement.
	 * This select statement fetch the row for a specific YBCTID, LIMIT setting is not needed.
	 */
	HandleYBStatus(YBCPgExecSelect(ybc_stmt, NULL /* exec_params */ ));

	/* Fetch one row. */
	HandleYBStatus(YBCPgDmlFetch(ybc_stmt,
								 tupdesc->natts,
								 (uint64_t *) values,
								 nulls,
								 syscols,
								 &has_data));

	return has_data;
}

bool
YbFetchHeapTuple(Relation relation, Datum ybctid, HeapTuple *tuple)
{
	TupleDesc	tupdesc = RelationGetDescr(relation);
	Datum	   *values = (Datum *) palloc0(tupdesc->natts * sizeof(Datum));
	bool	   *nulls = (bool *) palloc(tupdesc->natts * sizeof(bool));
	YbcPgSysColumns syscols;

	/* Read data */
	YbcPgStatement ybc_stmt = YbNewSelect(relation, NULL /* prepare_params */ );

	const bool has_data = YbFetchRowData(ybc_stmt, relation, ybctid, values, nulls, &syscols);

	/* Write into the given tuple */
	if (has_data)
	{
		*tuple = heap_form_tuple(tupdesc, values, nulls);
		(*tuple)->t_tableOid = RelationGetRelid(relation);
		if (syscols.ybctid != NULL)
			HEAPTUPLE_YBCTID(*tuple) = PointerGetDatum(syscols.ybctid);
	}


	/* Free up memory and return data */
	pfree(values);
	pfree(nulls);
	YBCPgDeleteStatement(ybc_stmt);
	return has_data;
}

/*
 * The return value of this function depends on whether we are batching or not.
 * Currently, batching is enabled if the GUC yb_explicit_row_locking_batch_size > 1
 * and the wait policy is not "SKIP LOCKED".
 * If we are batching, then the return value is just a placeholder, as we are not
 * acquiring the lock on the row before returning.
 * Otherwise, the returned TM_Result is adjusted in case of an error in acquiring the lock.
 */
TM_Result
YBCLockTuple(Relation relation, Datum ybctid, RowMarkType mode,
			 LockWaitPolicy pg_wait_policy, EState *estate,
			 YbcIsExplicitlyLockedRowSkippedCheckHandleOptional *handle)
{
	const YbcPgExplicitRowLockParams lock_params = {
		.rowmark = mode,
		.pg_wait_policy = pg_wait_policy,
		.docdb_wait_policy = YBGetDocDBWaitPolicy(pg_wait_policy)
	};

	const Oid	relfile_oid = YbGetRelfileNodeId(relation);
	const Oid	db_oid = YBCGetDatabaseOid(relation);

	if (yb_explicit_row_locking_batch_size > 1 &&
		(lock_params.pg_wait_policy != LockWaitSkip || handle))
	{
		HandleExplicitRowLockStatus(YBCAddExplicitRowLockIntent(relfile_oid,
																ybctid, db_oid,
																&lock_params,
																YbBuildTableLocalityInfo(relation),
																handle));
		return TM_Ok;
	}

	YbcPgStatement ybc_stmt = YbNewSelect(relation, NULL /* prepare_params */ );

	/* Bind ybctid to identify the current row. */
	YbcPgExpr	ybctid_expr = YBCNewConstant(ybc_stmt, BYTEAOID, InvalidOid, ybctid, false);

	HandleYBStatus(YBCPgDmlBindColumn(ybc_stmt, YBTupleIdAttributeNumber, ybctid_expr));

	YbcPgExecParameters exec_params = {0};

	exec_params.limit_count = 1;
	exec_params.rowmark = lock_params.rowmark;
	exec_params.pg_wait_policy = lock_params.pg_wait_policy;
	exec_params.docdb_wait_policy = lock_params.docdb_wait_policy;
	exec_params.stmt_in_txn_limit_ht_for_reads =
		estate->yb_exec_params.stmt_in_txn_limit_ht_for_reads;

	TM_Result	res = TM_Ok;
	bool		has_data = false;
	Datum	   *values = NULL;
	bool	   *nulls = NULL;
	YbcPgSysColumns syscols;

	HandleYBStatus(YBCPgExecSelect(ybc_stmt, &exec_params));
	YbcStatus status = YBCPgDmlFetch(ybc_stmt, 0, (uint64_t *) values, nulls, &syscols, &has_data);
	if (!status)
		YBCPgAddIntoForeignKeyReferenceCache(relfile_oid, ybctid);
	else
	{
		const uint32_t err_code = YBCStatusPgsqlError(status);
		elog(DEBUG2, "Error when trying to lock row. "
			 "pg_wait_policy=%d docdb_wait_policy=%d message=%s err_code=%d",
			 lock_params.pg_wait_policy, lock_params.docdb_wait_policy,
			 YBCStatusMessageBegin(status), err_code);

		switch(err_code)
		{
			case ERRCODE_YB_TXN_CONFLICT:
				res = TM_Updated;
				break;
			case ERRCODE_YB_TXN_SKIP_LOCKING:
				res = TM_WouldBlock;
				break;
			default:
				HandleYBStatus(status);
				break;
		}
		YBCFreeStatus(status);
	}
	YBCPgDeleteStatement(ybc_stmt);
	return res;
}

void
YBCFlushTupleLocks()
{
	HandleExplicitRowLockStatus(YBCFlushExplicitRowLockIntents());
}

/*
 * ANALYZE support: take random sample of a YB table data
 */

/* Make a stand-in (see commands/yb_analyze.h) for a value of rawsize bytes. */
static Datum
ybMakeSizeOnlyDatum(Size rawsize, MemoryContext cxt)
{
	varatt_external toast_pointer;
	struct varlena *result;

	toast_pointer.va_rawsize = rawsize;
	toast_pointer.va_extinfo = rawsize - VARHDRSZ;	/* stored uncompressed */
	toast_pointer.va_valueid = InvalidOid;
	toast_pointer.va_toastrelid = InvalidOid;

	result = (struct varlena *) MemoryContextAlloc(cxt, TOAST_POINTER_SIZE);
	SET_VARTAG_EXTERNAL(result, VARTAG_ONDISK);
	memcpy(VARDATA_EXTERNAL(result), &toast_pointer, sizeof(toast_pointer));
	return PointerGetDatum(result);
}

/*
 * Stand in for the values of a fetched row that the statistics will not read.
 */
static void
ybAnalyzeReplaceWideValues(YbSample ybSample, TupleDesc tupdesc,
						   Datum *values, bool *nulls, MemoryContext cxt)
{
	for (int i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(tupdesc, i);
		int			cap = ybSample->width_caps[i];
		struct varlena *value = (struct varlena *) DatumGetPointer(values[i]);
		Size		rawsize;

		/* Only a varlena value has a header we can stand in for. */
		if (att->attisdropped || att->attlen != -1 ||
			nulls[i] || cap == YB_ANALYZE_WIDTH_SKIP_NONE)
			continue;
		/* Nothing to gain: heap_form_tuple stores this in fewer bytes. */
		if (VARATT_CAN_MAKE_SHORT(value))
			continue;
		rawsize = toast_raw_datum_size(values[i]);
		if (rawsize <= cap)
			continue;			/* PG reads it */

		/* this is where we skip the data: PG gets only its size */
		values[i] = ybMakeSizeOnlyDatum(rawsize, cxt);
	}
}

YbSample
ybBeginSample(Relation rel, int targrows, int *width_caps)
{
	ReservoirStateData rstate;
	TupleDesc	tupdesc = RelationGetDescr(rel);
	YbSample	ybSample = (YbSample) palloc0(sizeof(YbSampleData));

	ybSample->relation = rel;
	ybSample->targrows = targrows;
	ybSample->liverows = 0;
	ybSample->deadrows = 0;
	elog(DEBUG1, "Sampling %d rows from table %s",
		 targrows, RelationGetRelationName(rel));

	reservoir_init_selection_state(&rstate, targrows);
	/*
	 * Create new sampler command
	 */
	ybSample->handle = YbNewSample(rel, targrows, rstate.W, rstate.randstate.s0, rstate.randstate.s1);
	for (AttrNumber attnum = 1; attnum <= tupdesc->natts; attnum++)
	{
		if (!TupleDescAttr(tupdesc, attnum - 1)->attisdropped)
			YbDmlAppendTargetRegular(tupdesc, attnum, ybSample->handle);
	}

	ybSample->exec_params.yb_fetch_row_limit = yb_fetch_row_limit;
	ybSample->exec_params.yb_fetch_size_limit = yb_fetch_size_limit;
	ybSample->exec_params.rowmark = -1;

	ybSample->width_caps = width_caps;

	return ybSample;
}

/*
 * Sequentially scan next block of YB table and select rows for the sample.
 * Block is a sequence of rows from one partition, up to specific number of
 * rows or the end of the partition.
 * Algorithm selects every scanned row until targrows are selected, then it
 * select random rows, with decreasing probability, to replace one of the
 * previously selected rows.
 * The IDs of selected rows are stored in the internal buffer (reservoir).
 * Scan ends and function returns false if one of two is true:
 *  - end of the table is reached
 *  or
 *  - targrows are selected and end of a table partition is reached.
 */
bool
ybSampleNextBlock(YbSample ybSample)
{
	bool		has_more;

	HandleYBStatus(YBCPgSampleNextBlock(ybSample->handle, &has_more));
	return has_more;
}

/*
 * Fetch the rows selected for the sample into pre-allocated buffer.
 * Return number of rows fetched.
 */
int
ybFetchSample(YbSample ybSample, HeapTuple *rows)
{
	Oid			relid = RelationGetRelid(ybSample->relation);
	TupleDesc	tupdesc = RelationGetDescr(ybSample->relation);
	Datum	   *values = (Datum *) palloc0(tupdesc->natts * sizeof(Datum));
	bool	   *nulls = (bool *) palloc(tupdesc->natts * sizeof(bool));
	int			numrows = 0;
	int			sampledrows;
	bool		has_data = false;

	MemoryContext perrowcxt = AllocSetContextCreate(CurrentMemoryContext,
													"ybFetchSample row values",
													ALLOCSET_DEFAULT_SIZES);
	MemoryContext samplecxt = CurrentMemoryContext;

	/*
	 * Retrieve liverows and deadrows counters.
	 * TODO: count deadrows
	 */
	HandleYBStatus(YBCPgGetEstimatedRowCount(ybSample->handle,
											 &sampledrows,
											 &ybSample->liverows,
											 &ybSample->deadrows));
	while (numrows < sampledrows)
	{
		/*
		 * Execute equivalent of
		 *   SELECT * FROM table WHERE ybctid IN [yctid0, ybctid1, ...];
		 */
		if (!has_data)
		{
			HandleYBStatus(YBCPgExecSample(ybSample->handle,
										   &ybSample->exec_params));
		}
		YbcPgSysColumns syscols;

		/* Fetch one row; its values land in the per-row context. */
		MemoryContextSwitchTo(perrowcxt);
		HandleYBStatus(YBCPgDmlFetch(ybSample->handle,
									 tupdesc->natts,
									 (uint64_t *) values,
									 nulls,
									 &syscols,
									 &has_data));
		MemoryContextSwitchTo(samplecxt);

		if (has_data)
		{
			/*
			 * Only stand values in for a row PostgreSQL would have toasted
			 */
			if (ybSample->width_caps != NULL &&
				heap_compute_data_size(tupdesc, values, nulls) >
				TOAST_TUPLE_THRESHOLD)
				ybAnalyzeReplaceWideValues(ybSample, tupdesc, values, nulls,
										   perrowcxt);

			/* Make a heap tuple in the sample's context */
			rows[numrows] = heap_form_tuple(tupdesc, values, nulls);

			if (syscols.ybctid != NULL)
				HEAPTUPLE_YBCTID(rows[numrows]) =
					datumCopy(PointerGetDatum(syscols.ybctid), false, -1);
			rows[numrows]->t_tableOid = relid;
			++numrows;
		}
		MemoryContextReset(perrowcxt);
	}

	if (*YBCGetGFlags()->TEST_delay_after_table_analyze_ms > 0)
	{
		pg_usleep(*YBCGetGFlags()->TEST_delay_after_table_analyze_ms * 1000L);
	}

	MemoryContextDelete(perrowcxt);
	pfree(values);
	pfree(nulls);
	/* Close the DocDB statement */
	YBCPgDeleteStatement(ybSample->handle);
	return numrows;
}

/*
 * ybFetchNext
 *
 *  Fetch next row from the provided YbcPgStatement and load it into the slot.
 *
 * The statement must be ready to be fetched from, in other words it should be
 * executed, that means request is sent to the DocDB.
 *
 * Fetched values are copied from the DocDB response and memory for by-reference
 * data types is allocated from the current memory context, so be sure that
 * lifetime of that context is appropriate.
 *
 * slot is expected to be a VirtualTupleTableSlot. Its t_tableOid field is
 * updated with provided relid and ybctid field is set to returned ybctid
 * value.
 */
void
ybFetchNext(YbcPgStatement handle, TupleTableSlot *slot, Oid relid)
{
	Assert(slot != NULL);
	Assert(TTS_IS_VIRTUAL(slot));
	TupleDesc	tupdesc = slot->tts_tupleDescriptor;
	Datum	   *values = slot->tts_values;
	bool	   *nulls = slot->tts_isnull;
	YbcPgSysColumns syscols;
	bool		has_data;

	ExecClearTuple(slot);
	/* Fetch one row. */
	HandleYBStatus(YBCPgDmlFetch(handle,
								 tupdesc->natts,
								 (uint64_t *) values,
								 nulls,
								 &syscols,
								 &has_data));
	if (has_data)
	{
		slot->tts_nvalid = tupdesc->natts;
		slot->tts_flags &= ~TTS_FLAG_EMPTY; /* Not empty */
		TABLETUPLE_YBCTID(slot) = PointerGetDatum(syscols.ybctid);
		slot->tts_tableOid = relid;
	}
}

/***************************************************************************
 * Parallel scan on hash partitioned table
 *
 * Currently not in use, but may be salvaged
 ***************************************************************************/

/*
 * Number of rows per planned parallel range.
 */
int			yb_parallel_range_rows = 0;

/*
 * ybParallelWorkers
 *
 * Estimate how many parallel workers are needed to scan a relation having
 * specified number of rows.
 */
int
ybParallelWorkers(double numrows)
{
	/* yb_parallel_range_rows set to 0 disables parallelizm */
	if (yb_parallel_range_rows <= 0)
		return 0;

	/* Estimate number of parallel workers */
	double		result = ceil(numrows / (double) yb_parallel_range_rows) - 1;

	/*
	 * Cap it at compile time limit for sanity, later on the value will be
	 * further capped accoding to the configuration.
	 */
	return (result > MAX_PARALLEL_WORKER_LIMIT ?
			MAX_PARALLEL_WORKER_LIMIT :
			(int) result);
}

/******************************************************************************
 * Parallel scan on YB tables regardless of partitioning
 *
 * Based on the sequnce of the keys retrieved from the DocDB.
 * The keys are fetched and put into a cyclic buffer by any worker that finds
 * the number of keys in the buffer is too low. If not fetching keys, the
 * workers are continuously scanning ranges between the keys. Worker takes one
 * key from the buffer as the low range bound, and copies the next key as the
 * high range bound. A mutex is used to ensure that no more than one worker is
 * putting or taking rows. The very last key remaining in the buffer can not be
 * taken until the fetch is complete, because it is used as a starting key when
 * keys are requested from DocDB.
 ******************************************************************************/

/*
 * yb_estimate_parallel_size
 *
 * Calculate the size of the shared memory block to exchange information
 * between the workers.
 * TODO(#19467) The variable part of the block is a cyclic buffer to store keys.
 * It is a constant currently, but its size should be estimated before the
 * parallel scan starts. For normal operation it should hold several keys
 * (optimal number is TBD and may depend on the number of workers). However, in
 * the worst case scenario, it is safe to allow keys no longer than 1/3 of
 * the buffer. The buffer must keep the very last key, and have room before or
 * after to add one more key. In the worst case the very last key sits in the
 * middle, and the buffer 3 times bigger than the key ensures that one would
 * fit.
 */
Size
yb_estimate_parallel_size(void)
{
	Size		size = sizeof(YBParallelPartitionKeysData);

	return add_size(size, YB_PARTITION_KEY_DATA_CAPACITY);
}

/*
 * yb_init_partition_key_data
 *
 * Initialize the YBParallelPartitionKeys structure
 */
void
yb_init_partition_key_data(void *data)
{
	YBParallelPartitionKeys ppk = (YBParallelPartitionKeys) data;

	SpinLockInit(&ppk->mutex);
	ConditionVariableInit(&ppk->cv_empty);
	ppk->database_oid = InvalidOid;
	ppk->table_relfilenode_oid = InvalidOid;
	ppk->fetch_status = FETCH_STATUS_IDLE;
	ppk->low_offset = 0;
	ppk->high_offset = 0;
	ppk->key_count = 0;
	ppk->total_key_size = 0.0;
	ppk->total_key_count = 0.0;
	ppk->key_data_size = 0;
	ppk->key_data_capacity = YB_PARTITION_KEY_DATA_CAPACITY;
}

/*
 * yb_rescan_partition_key_data
 *
 * Reset the YBParallelPartitionKeys structure, that is, discard any key data
 * that may be still there. We also have to remove the table identification, as
 * an empty buffer with valid table ID would look like exhausted, not brand new,
 * and wouldn't be valid for fetch.
 */
void
yb_rescan_partition_key_data(void *data)
{
	YBParallelPartitionKeys ppk = (YBParallelPartitionKeys) data;

	/*
	 * It shouldn't be necessary to acquire the lock here, but there's no harm
	 * if we do.
	 */
	SpinLockAcquire(&ppk->mutex);
	ppk->database_oid = InvalidOid;
	ppk->table_relfilenode_oid = InvalidOid;
	ppk->fetch_status = FETCH_STATUS_IDLE;
	ppk->low_offset = 0;
	ppk->high_offset = 0;
	ppk->key_count = 0;
	ppk->total_key_size = 0.0;
	ppk->total_key_count = 0.0;
	ppk->key_data_size = 0;
	ppk->key_data_capacity = YB_PARTITION_KEY_DATA_CAPACITY;
	SpinLockRelease(&ppk->mutex);
}

typedef int yb_keylen_t;
#define KEY_LEN(ppk, key_offset) \
	(ppk)->key_data + (key_offset)
#define KEY_DATA(ppk, key_offset) \
	(ppk)->key_data + (key_offset) + sizeof(yb_keylen_t)

/*
 * yb_add_key_unsynchronized
 *
 * Copy next key into the cyclic buffer. Caller must assure exclusive access to
 * the YBParallelPartitionKeys structure.
 * Function checks for the available space in the buffer and returns false if it
 * is insufficient. Otherwise it appends the key into the buffer.
 */
static bool
yb_add_key_unsynchronized(YBParallelPartitionKeys ppk,
						  const char *key, yb_keylen_t key_len)
{
	/* Only the first key is allowed to be empty */
	Assert(key_len > 0 || ppk->key_count == 0);
	/* Special case: initially empty buffer */
	if (ppk->key_count == 0)
	{
		Assert(sizeof(key_len) + key_len <= ppk->key_data_capacity);
		memcpy(KEY_LEN(ppk, 0), &key_len, sizeof(yb_keylen_t));
		/* Update counters, etc */
		if (key_len > 0)
		{
			memcpy(KEY_DATA(ppk, 0), key, key_len);
			ppk->total_key_size += key_len;
			ppk->total_key_count += 1;
		}
		++ppk->key_count;
		ppk->key_data_size += sizeof(key_len) + key_len;
	}
	/* need to check empty space */
	else if (ppk->high_offset < ppk->low_offset)
	{
		/*
		 * Wrapped around buffer, the available space lays between the end of
		 * the high key and the beginning of the low key.
		 */
		yb_keylen_t high_key_len;

		memcpy(&high_key_len, KEY_LEN(ppk, ppk->high_offset), sizeof(yb_keylen_t));
		int			free_offset = ppk->high_offset + sizeof(int) + high_key_len;

		/* Check the room in the buffer */
		Assert(free_offset <= ppk->low_offset);
		if (ppk->low_offset - free_offset < sizeof(yb_keylen_t) + key_len)
			return false;
		memcpy(KEY_LEN(ppk, free_offset), &key_len, sizeof(yb_keylen_t));
		memcpy(KEY_DATA(ppk, free_offset), key, key_len);
		/* Update counters, etc */
		++ppk->key_count;
		ppk->high_offset = free_offset;
		ppk->total_key_size += key_len;
		ppk->total_key_count += 1;
	}
	else						/* The low_offset == high_offset iif key_count
								 * == 1 */
	{
		/*
		 * In not wrapped around buffer we maintain ppk->key_data_size
		 * pointing at the beginning of the free space.
		 */
		int			free_offset = ppk->key_data_size;

		/* Check for the trailing space capacity */
		if (ppk->key_data_capacity - free_offset >= sizeof(key_len) + key_len)
		{
			memcpy(KEY_LEN(ppk, free_offset), &key_len, sizeof(yb_keylen_t));
			memcpy(KEY_DATA(ppk, free_offset), key, key_len);
			/* Update counters, etc */
			++ppk->key_count;
			ppk->high_offset = free_offset;
			ppk->key_data_size += sizeof(key_len) + key_len;
			ppk->total_key_size += key_len;
			ppk->total_key_count += 1;
		}
		/*
		 * The key does not fit into remaining space at the end of the buffer,
		 * but there may be free space at the beginning, so we can wraparoud.
		 */
		else if (ppk->low_offset >= sizeof(key_len) + key_len)
		{
			memcpy(KEY_LEN(ppk, 0), &key_len, sizeof(yb_keylen_t));
			memcpy(KEY_DATA(ppk, 0), key, key_len);
			/* Update counters, etc */
			++ppk->key_count;
			ppk->high_offset = 0;
			ppk->total_key_size += key_len;
			ppk->total_key_count += 1;
		}
		/* No luck, let caller know */
		else
			return false;
	}
	return true;
}

/*
 * yb_remove_key_unsynchronized
 *
 * Remove the lowest key from the buffer. Caller must assure exclusive access to
 * the YBParallelPartitionKeys structure
 */
static void
yb_remove_key_unsynchronized(YBParallelPartitionKeys ppk)
{
	Assert(ppk->key_count > 0);
	yb_keylen_t key_len;

	--ppk->key_count;
	memcpy(&key_len, KEY_LEN(ppk, ppk->low_offset), sizeof(yb_keylen_t));
	/* Find offset of the next element */
	int			next = ppk->low_offset + sizeof(yb_keylen_t) + key_len;

	if (next == ppk->key_data_size)
	{
		/*
		 * The lowest key is actually the last one in the wrapped around cyclic
		 * buffer, so the next one starts from the beginning of the buffer data.
		 */
		next = 0;
		/*
		 * Also we need to update the key_data_size to point to the free space
		 * after the higest key, which will be the last after the removal,  as
		 * the buffer will no longer be wrapped around.
		 * Special case is if the lowest key is the only key in the buffer.
		 * Empty buffer is not suposed to be used, but it would make no harm
		 * to reset.
		 */
		if (ppk->key_count == 0)
		{
			ppk->high_offset = 0;
			ppk->key_data_size = 0;
		}
		else
		{
			memcpy(&key_len, KEY_LEN(ppk, ppk->high_offset), sizeof(yb_keylen_t));
			ppk->key_data_size = ppk->high_offset + sizeof(yb_keylen_t) + key_len;
		}
	}
	ppk->low_offset = next;
}

/*
 * Structure to encapsulate ppk_buffer_fetch_callback's state.
 *
 * One field, the ppk is a pointer to the YB parallel scan state, which has
 * the buffer to write the parallel keys to.
 * The other field is a counter of the discarded parallel keys.
 * Since callback discards a key due to insufficient space in the buffer, it
 * should discard all subsequent keys within the same fetch. The callback can
 * detect this by checking if the discarded value is greater than zero. Also
 * the fetcher may take the value into the account to plan the next fetch.
 */
typedef struct YbFetchKeysParam
{
	int			discarded;
	YBParallelPartitionKeys ppk;
} YbFetchKeysParam;

static void
ppk_buffer_fetch_callback(void *param, const char *key, size_t key_size)
{
	YbFetchKeysParam *fkp = (YbFetchKeysParam *) param;
	YBParallelPartitionKeys ppk = fkp->ppk;

	/* Once discarded, discard all the keys, just count them */
	if (fkp->discarded)
	{
		++fkp->discarded;
		return;
	}
	if (key_size)
	{
		bool		added;

		SpinLockAcquire(&ppk->mutex);
		/*
		 * Function is supposed to be called by the worker actively performing
		 * fetch.
		 */
		Assert(ppk->fetch_status == FETCH_STATUS_WORKING);
		added = yb_add_key_unsynchronized(ppk, key, key_size);
		SpinLockRelease(&ppk->mutex);
		/*
		 * If a value has been successfully added, notify other workers that
		 * may be waiting for available key. Key may fail to be added because
		 * the buffer has no room for it. That means the key and all subsequent
		 * messages of the block have to be discarded.
		 * Since this fetch cycle is, in fact, done, allow other workers to
		 * start another fetch, while this worker will be busy for some time
		 * throwing away remaining keys.
		 */
		if (added)
			ConditionVariableSignal(&ppk->cv_empty);
		else
			++fkp->discarded;
	}
	else
	{
		/* The last key from DocDB */
		SpinLockAcquire(&ppk->mutex);
		/* Update fetch status */
		Assert(ppk->fetch_status == FETCH_STATUS_WORKING);
		ppk->fetch_status = FETCH_STATUS_DONE;
		SpinLockRelease(&ppk->mutex);
		/*
		 * The fact that fetch is done makes very last key in the buffer
		 * available, so if there are workers waiting, let them know. One
		 * worker will be able to grab the last working range, other will be
		 * able to tell that their work is done.
		 */
		ConditionVariableBroadcast(&ppk->cv_empty);
	}
}

/*
 * yb_fetch_partition_keys
 *
 * Fetch some keys from the DocDB and put them into the parallel state
 * buffer. Function estimates how many keys to request, but if there are too
 * many keys to fit into the buffer, the remaining keys are discarded.
 */
static void
yb_fetch_partition_keys(YBParallelPartitionKeys ppk)
{
	const char *lower_bound_key = NULL;
	size_t		lower_bound_key_size = 0;
	const char *upper_bound_key = NULL;
	size_t		upper_bound_key_size = 0;
	uint64_t	max_num_ranges = YB_PARTITION_KEYS_DEFAULT_FETCH_SIZE;
	YbFetchKeysParam fkp = {0, ppk};

	/* Estimate fetch parameter values */
	SpinLockAcquire(&ppk->mutex);
	/* Until fetch is done at least one key must remain in the buffer */
	Assert(ppk->key_count > 0);
	if (ppk->total_key_count > 0)
	{
		const char *latest_key;
		yb_keylen_t key_len;
		double		average_key_size;

		/* Find average key size so far. */
		average_key_size = ppk->total_key_size / ppk->total_key_count;
		/* Account for the key length stored in the buffer */
		average_key_size += sizeof(yb_keylen_t);
		max_num_ranges =
			floor(ppk->key_data_capacity / average_key_size) - ppk->key_count;
		/* Global minimum and maximum limits for number of parallel ranges */
		if (max_num_ranges < 16)
			max_num_ranges = 16;
		else if (max_num_ranges > 1024)
			max_num_ranges = 1024;

		/*
		 * Determine starting point to fetch from.
		 * Currently the ending point is always null.
		 */
		memcpy(&key_len, KEY_LEN(ppk, ppk->high_offset), sizeof(yb_keylen_t));
		Assert(key_len);
		/*
		 * It is safe to refer the key data in place, since the latest key can
		 * not be removed from the buffer until fetch is completed.
		 */
		latest_key = KEY_DATA(ppk, ppk->high_offset);
		if (ppk->is_forward)
		{
			lower_bound_key = latest_key;
			lower_bound_key_size = key_len;
		}
		else
		{
			upper_bound_key = latest_key;
			upper_bound_key_size = key_len;
		}
	}
	SpinLockRelease(&ppk->mutex);

	/*
	 * We don't bother to take the lock to read ppk->key_data_capacity because
	 * it remains constant since its initialization. However, later on we will
	 * calculate fetch sizes and will take the lock, and capture
	 * ppk->key_data_capacity under that lock.
	 */
	HandleYBStatus(YBCGetTableKeyRanges(ppk->database_oid,
										ppk->table_relfilenode_oid,
										lower_bound_key, lower_bound_key_size,
										upper_bound_key, upper_bound_key_size,
										max_num_ranges, yb_parallel_range_size, ppk->is_forward,
										(ppk->key_data_capacity / 3) - sizeof(yb_keylen_t),
										ppk_buffer_fetch_callback, &fkp));
	SpinLockAcquire(&ppk->mutex);
	/* Update fetch status */
	if (ppk->fetch_status == FETCH_STATUS_WORKING)
		ppk->fetch_status = FETCH_STATUS_IDLE;
	else
		Assert(ppk->fetch_status == FETCH_STATUS_DONE);
	SpinLockRelease(&ppk->mutex);
	/* Log results for debugging and fine tuning */
	if (fkp.discarded)
		elog(LOG, "Had to discard %d keys out of requested %d. Plan better!",
			 fkp.discarded, (int) max_num_ranges);
	else
		elog(LOG, "Fetch of up to %d keys is completed", (int) max_num_ranges);
	/* All keys are accounted for, log stats */
	if (ppk->fetch_status == FETCH_STATUS_DONE)
		elog(LOG, "Fetch is done, received %.0f keys (%.0f bytes)",
			 ppk->total_key_count, ppk->total_key_size);
}

/*
 * ybParallelPrepare
 *
 * Assign the scan details (relation id and direction) to the parallel state.
 * In Postgres the parallel DSM block initialization routines are parameterless,
 * but for Yugabyte parallel scan we need to know some details about the scan.
 *
 * The scan details need to be set only once after the parallel state is
 * initialized, however due to the parameters, it is hard to fit into the DSM
 * initialization routines where the state is exclusive to the main worker.
 * Hence it is called by each parallel worker, and has to be idempotent in
 * concurrent environment. To achieve this, the function acquires the lock and
 * checks if the relation id is already set. If it is, the function returns
 * without making any changes. Otherwise it proceeds with the initialization.
 */
void
ybParallelPrepare(YBParallelPartitionKeys ppk, Relation relation,
							  bool is_forward)
{
	Oid database_oid = YBCGetDatabaseOid(relation);
	Oid rel_oid = YbGetRelfileNodeId(relation);
	SpinLockAcquire(&ppk->mutex);
	if (OidIsValid(ppk->table_relfilenode_oid))
	{
		Assert(ppk->table_relfilenode_oid == rel_oid &&
			   ppk->database_oid == database_oid);
		SpinLockRelease(&ppk->mutex);
		return;
	}

	/* We expect freshly initialized parallel state */
	Assert(ppk->fetch_status == FETCH_STATUS_IDLE);
	Assert(ppk->low_offset == 0);
	Assert(ppk->high_offset == 0);
	Assert(ppk->key_count == 0);

	ppk->database_oid = database_oid;
	ppk->table_relfilenode_oid = rel_oid;
	ppk->is_forward = is_forward;

	/*
	 * Put empty key as the first to be taken. Empty key corresponds to the
	 * beginning of the relation.
	 * Currently the parallel ranges start from the beginning. If the request
	 * has the scan bounds derived from the conditions, the PgGate will
	 * calculate the intersection of the scan bounds and the parallel range
	 * bounds. If the intersection is empty, the request won't be sent to DocDB
	 * for this parallel range. That way the overhead is minimized.
	 * TODO(#19465) It is possible to eliminate the overhead by taking the scan
	 * bounds from the request and using them here as the first and the last
	 * keys. We may have to change PgGate to move the conditions analysis
	 * logic earlier to take advantage of it at this point.
	 */
	yb_add_key_unsynchronized(ppk, NULL, 0);
	SpinLockRelease(&ppk->mutex);
}

typedef enum YbNextRangeResult
{
	NEXT_RANGE_WAIT,
	NEXT_RANGE_SUCCESS,
	NEXT_RANGE_FETCH,
	NEXT_RANGE_DONE
} YbNextRangeResult;

/*
 * yb_copy_key_unsynchronized
 *
 * Copy the lowest key from the buffer into newly palloc'ed space and return
 * pointer to the space in bound parameter.
 * Return NULL if the key is empty.
 */
static void
yb_copy_key_unsynchronized(YBParallelPartitionKeys ppk,
						   const char **bound,
						   size_t *bound_size)
{
	yb_keylen_t key_len;

	memcpy(&key_len, KEY_LEN(ppk, ppk->low_offset), sizeof(yb_keylen_t));
	*bound_size = key_len;
	if (key_len > 0)
	{
		*bound = (const char *) palloc(key_len);
		memcpy((void *) *bound, KEY_DATA(ppk, ppk->low_offset), key_len);
	}
	else
		*bound = NULL;
}

/*
 * ybParallelNextRange
 *
 * Take another range to work on from the parallel state.
 * If there are too few ybctids in the buffer this function may fetch some
 * first. Function may block if there are no ybctids available.
 * Return values low_bound and high_bound are the boundaries for the range.
 * If they are not NULLs, they are palloc'ed, caller must free them.
 * Function returns true if next range exists and valid bounds are returned.
 * If false is returned it means no more ranges and the worker should stop.
 */
bool
ybParallelNextRange(YBParallelPartitionKeys ppk,
					const char **low_bound,
					size_t *low_bound_size,
					const char **high_bound,
					size_t *high_bound_size)
{
	YbNextRangeResult result;

	while (true)
	{
		SpinLockAcquire(&ppk->mutex);
		/*
		 * Check if we should fetch key
		 * TODO(#19469) create config variable for key count triggering the
		 * fetch or find logic better than the magic number
		 */
		if (ppk->fetch_status == FETCH_STATUS_IDLE && ppk->key_count < 4)
		{
			/*
			 * We will fetch more ranges after mutex is released, for now,
			 * prevent other workers from attempting to fetch.
			 */
			ppk->fetch_status = FETCH_STATUS_WORKING;
			result = NEXT_RANGE_FETCH;
		}
		else
		{
			/*
			 * When performing forward scan, keys in the buffer are in the
			 * ascending order, so first one is going to be the lower bound,
			 * and second, if exists, the higher bound.
			 * When performing backward scan, keys in the buffer are in the
			 * descending order, so destination bouns are opposite.
			 */
			const char **first_key_dest_ptr = ppk->is_forward ? low_bound : high_bound;
			size_t	   *first_key_size_ptr = ppk->is_forward ? low_bound_size : high_bound_size;
			const char **second_key_dest_ptr = ppk->is_forward ? high_bound : low_bound;
			size_t	   *second_key_size_ptr = ppk->is_forward ? high_bound_size : low_bound_size;

			/* Have multiple keys, can take one. */
			if (ppk->key_count > 1)
			{
				yb_copy_key_unsynchronized(ppk, first_key_dest_ptr,
										   first_key_size_ptr);
				yb_remove_key_unsynchronized(ppk);
				yb_copy_key_unsynchronized(ppk, second_key_dest_ptr,
										   second_key_size_ptr);
				result = NEXT_RANGE_SUCCESS;
			}
			/* If the fetch is completed it is OK to take the last key. */
			else if (ppk->fetch_status == FETCH_STATUS_DONE)
			{
				if (ppk->key_count == 1)
				{
					yb_copy_key_unsynchronized(ppk, first_key_dest_ptr,
											   first_key_size_ptr);
					yb_remove_key_unsynchronized(ppk);
					*second_key_dest_ptr = NULL;
					*second_key_size_ptr = 0;
					result = NEXT_RANGE_SUCCESS;
				}
				else
				{
					/* No more data. */
					result = NEXT_RANGE_DONE;
				}
				/* The buffer should be empty now. */
				Assert(ppk->key_count == 0);
			}
			else
			{
				/* Wait otherwise. */
				result = NEXT_RANGE_WAIT;
			}
		}
		SpinLockRelease(&ppk->mutex);
		if (result == NEXT_RANGE_SUCCESS || result == NEXT_RANGE_DONE)
			/* All is done. */
			break;
		else if (result == NEXT_RANGE_FETCH)
			/* Fetch more keys and try again. */
			yb_fetch_partition_keys(ppk);
		else					/* result == NEXT_RANGE_WAIT */
		{
			elog(LOG, "ybParallelNextRange: waiting on empty queue");
			ConditionVariableSleep(&ppk->cv_empty,
								   WAIT_EVENT_YB_PARALLEL_SCAN_EMPTY);
		}
	}
	ConditionVariableCancelSleep();
	/*
	 * One value has been taken from the buffer, if there is a worker attempting
	 * to put fetched data it may be able to proceed now.
	 */
	Assert(result == NEXT_RANGE_SUCCESS || result == NEXT_RANGE_DONE);
	return result == NEXT_RANGE_SUCCESS;
}
