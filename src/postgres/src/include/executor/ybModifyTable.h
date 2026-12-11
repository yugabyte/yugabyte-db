/*--------------------------------------------------------------------------------------------------
 *
 * ybModifyTable.h
 *	  prototypes for ybModifyTable.c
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
 * src/include/executor/ybModifyTable.h
 *
 *--------------------------------------------------------------------------------------------------
 */

#pragma once

#include "executor/tuptable.h"
#include "nodes/execnodes.h"

/**
 * YSQL guc variables that can be used to enable non transactional writes.
 * e.g. 'SET yb_disable_transactional_writes=true'
 * See also the corresponding entries in guc.c.
 */
extern bool yb_disable_transactional_writes;

/**
 * YSQL guc variables that can be used to enable/disable fast-path transaction
 * on colocated tables for copy.
 * e.g. 'SET yb_fast_path_for_colocated_copy=true'
 * See also the corresponding entries in guc.c.
 */
extern bool yb_fast_path_for_colocated_copy;

/**
 * YSQL guc variables that can be used to enable upsert mode for writes.
 * e.g. 'SET yb_enable_upsert_mode=true'
 * See also the corresponding entries in guc.c.
 */
extern bool yb_enable_upsert_mode;

/* ------------------------------------------------------------------------------ */
/* YugaByte modify table API. */

typedef void (*yb_bind_for_write_function) (YbcPgStatement stmt,
											void *indexstate,
											Relation index,
											Datum *values,
											bool *isnull,
											int natts,
											Datum ybbasectid,
											bool ybctid_as_value);

typedef void (*yb_assign_for_write_function) (YbcPgStatement stmt,
											  Relation index,
											  Datum *values,
											  bool *isnull,
											  int natts,
											  Datum old_ybbasectid,
											  Datum new_ybbasectid);

/*
 * Insert data into YugaByte table.
 * This function is equivalent to "heap_insert", but it sends data to DocDB (YugaByte storage).
 *
 * ybctid argument can be supplied to keep it consistent across shared inserts.
 * If non-zero, it will be used instead of generation, otherwise it will be set
 * to the generated value.
 */
extern void YBCHeapInsert(ResultRelInfo *resultRelInfo,
						  TupleTableSlot *slot,
						  YbcPgStatement blockInsertStmt,
						  EState *estate,
						  OnConflictAction onConflictAction);

/*
 * Whether INSERT ON CONFLICT read batching is possible for the given
 * resultRelInfo, given the statement's batch size (see
 * ModifyTableState.yb_ioc_batch_size).  Should be called only when the
 * inspected fields of resultRelInfo are populated.
 */
extern bool YbIsInsertOnConflictReadBatchingPossible(ResultRelInfo *resultRelInfo,
													 int batch_size);

/*
 * Combine the planner's IOC pushdown hint with properties available only after
 * the target relation is opened, then initialize the executor's conflict
 * strategy.  Pushdown takes precedence over the existing read-side
 * optimizations.
 */
extern void YbInitIocStrategy(ResultRelInfo *resultRelInfo,
							  ModifyTable *node, int batch_size);

/*
 * Insert a tuple into a YugaByte table. Will execute within a distributed
 * transaction if the table is transactional (YSQL default).
 *
 * ybctid argument can be supplied to keep it consistent across shared inserts.
 * If non-zero, it will be used instead of generation, otherwise it will be set
 * to the generated value.
 */
extern void YBCExecuteInsert(Relation rel,
							 TupleTableSlot *slot,
							 OnConflictAction onConflictAction);

/* HeapTuple based wrapper on YBCExecuteInsertForDb. */
extern void YBCExecuteInsertHeapTupleForDb(Oid dboid,
										   Relation rel,
										   HeapTuple tuple,
										   OnConflictAction onConflictAction,
										   Datum *ybctid,
										   YbcPgTransactionSetting transaction_setting);

extern void YBCExecuteInsertForDb(Oid dboid,
								  Relation rel,
								  TupleTableSlot *slot,
								  OnConflictAction onConflictAction,
								  Datum *ybctid,
								  YbcPgTransactionSetting transaction_setting);

extern void YBCApplyWriteStmt(YbcPgStatement handle, Relation relation);

/*
 * Executes a prepared write statement, keeping the statement for reuse.
 */
extern void YBCExecWriteStmt(YbcPgStatement ybc_stmt,
							 Relation rel,
							 int *rows_affected_count);

extern bool YBCExecuteIocPushdown(Relation rel,
								  TupleTableSlot *slot,
								  EState *estate,
								  OnConflictAction onConflictAction);

/*
 * Execute the insert outside of a transaction.
 * Assumes the caller checked that it is safe to do so.
 *
 * ybctid argument can be supplied to keep it consistent across shared inserts.
 * If non-zero, it will be used instead of generation, otherwise it will be set
 * to the generated value.
 */
extern void YBCExecuteNonTxnInsert(Relation rel,
								   TupleTableSlot *slot,
								   OnConflictAction onConflictAction);
extern void YBCExecuteNonTxnInsertForDb(Oid dboid,
										Relation rel,
										TupleTableSlot *slot,
										OnConflictAction onConflictAction,
										Datum *ybctid);

/*
 * Insert a tuple into the an index's backing YugaByte index table.
 */
extern void YBCExecuteInsertIndex(Relation rel,
								  Datum *values,
								  bool *isnull,
								  Datum ybctid,
								  const uint64_t *backfill_write_time,
								  yb_bind_for_write_function callback,
								  void *indexstate);
extern void YBCExecuteInsertIndexForDb(Oid dboid,
									   Relation rel,
									   Datum *values,
									   bool *isnull,
									   Datum ybctid,
									   const uint64_t *backfill_write_time,
									   yb_bind_for_write_function callback,
									   void *indexstate);

/*
 * Delete a tuple (identified by ybctid) from a YugaByte table.
 * If this is a single row op we will return false in the case that there was
 * no row to delete. This can occur because we do not first perform a scan if
 * it is a single row op. 'changingPart' indicates if this delete is part of an
 * UPDATE operation on a partitioned table that moves a row from one partition
 * to anoter.
 *
 * 'persist_missing_row' makes DocDB write the tombstone even if the row does
 * not exist; see YbExecBlindDeleteRow.  No affected-row count is returned then.
 */
extern bool YBCExecuteDelete(Relation rel,
							 TupleTableSlot *planSlot,
							 List *returning_columns,
							 bool target_tuple_fetched,
							 YbcPgTransactionSetting transaction_setting,
							 bool changingPart,
							 bool persist_missing_row,
							 EState *estate);

/*
 * Delete a tuple (identified by index columns and base table ybctid) from an
 * index's backing YugaByte index table.  'persist_missing_row' is as for
 * YBCExecuteDelete.
 */
extern void YBCExecuteDeleteIndex(Relation index,
								  Datum *values,
								  bool *isnull,
								  Datum ybctid,
								  bool persist_missing_row,
								  yb_bind_for_write_function callback,
								  void *indexstate);

extern void YBCExecuteUpdateIndex(Relation index,
								  Datum *values,
								  bool *isnull,
								  Datum oldYbctid,
								  Datum newYbctid,
								  yb_assign_for_write_function callback);

/*
 * Insert, or write tombstones for, one row and its index entries without a
 * ModifyTable node.
 */
extern void YbExecInsertRow(ResultRelInfo *resultRelInfo,
							TupleTableSlot *slot, EState *estate);
extern void YbExecBlindDeleteRow(ResultRelInfo *resultRelInfo,
								 TupleTableSlot *slot, EState *estate);

/*
 * Update a row (identified by ybctid) in a YugaByte table.
 * If this is a single row op we will return false in the case that there was
 * no row to update. This can occur because we do not first perform a scan if
 * it is a single row op.
 */
extern bool YBCExecuteUpdate(ResultRelInfo *resultRelInfo,
							 TupleTableSlot *planSlot,
							 TupleTableSlot *slot,
							 HeapTuple oldtuple,
							 EState *estate,
							 ModifyTable *mt_plan,
							 bool target_tuple_fetched,
							 YbcPgTransactionSetting transaction_setting,
							 Bitmapset *updatedCols,
							 bool canSetTag);

/*
 * Update a row (identified by the roleid) in a pg_yb_role_profile. This is a
 * stripped down and specific version of YBCExecuteUpdate. It is used by
 * auth.c, since the typical method of writing does not work at that stage of
 * the DB initialization.
 *
 * Returns true if a row was updated.
 */
extern bool YBCExecuteUpdateLoginAttempts(Oid roleid,
										  int failed_attempts,
										  char rolprfstatus);

/*
 * Replace a row in a YugaByte table by first deleting an existing row
 * (identified by ybctid) and then inserting a tuple to replace it.
 * This allows us to update a row primary key.
 *
 * This will change ybctid of a row within a tuple.
 */
extern void YBCExecuteUpdateReplace(Relation rel,
									TupleTableSlot *planSlot,
									TupleTableSlot *slot,
									EState *estate);

/* ------------------------------------------------------------------------------ */
/*
 * System tables modify-table API.
 * For system tables we identify rows to update/delete directly by primary key
 * and execute them directly (rather than needing to read ybctid first).
 * TODO This should be used for regular tables whenever possible.
 */

extern void YBCDeleteSysCatalogTuple(Relation rel, HeapTuple tuple);

extern void YBCUpdateSysCatalogTuple(Relation rel,
									 HeapTuple oldtuple,
									 HeapTuple tuple);
extern void YBCUpdateSysCatalogTupleForDb(Oid dboid,
										  Relation rel,
										  HeapTuple oldtuple,
										  HeapTuple tuple);

/* ------------------------------------------------------------------------------ */
/* Utility methods. */

extern bool YBCIsSingleRowTxnCapableRel(ResultRelInfo *resultRelInfo);

/*
 * Checks if the given statement is planned to be executed as a single-row
 * modify transaction.
 */
extern bool YbIsSingleRowModifyTxnPlanned(PlannedStmt *pstmt, EState *estate);

extern Datum YBCGetYBTupleIdFromSlot(TupleTableSlot *slot);

extern Datum YBCComputeYBTupleIdFromSlot(Relation rel, TupleTableSlot *slot);

extern YbcPgYBTupleIdDescriptor *YBCBuildUniqueIndexYBTupleId(Relation unique_index,
															  Datum *values,
															  bool *nulls);

/*
 * Returns if a table has secondary indices.
 */
extern bool YBCRelInfoHasSecondaryIndices(ResultRelInfo *resultRelInfo);

extern bool YbCanUseUpsertMode(ResultRelInfo *resultRelInfo,
							   bool is_copy_replace);

/*
 * Returns the number of seconday indices excluding primary indexes.
 */
extern int	YBCRelInfoGetSecondaryIndicesCount(ResultRelInfo *resultRelInfo);

extern bool YbSecondaryIndicesGetOneEntryPerRow(ResultRelInfo *resultRelInfo);

/*
 * Returns whether the current slot satisfies the partial index's predicate.
 */
extern bool YbIsPartialIndexPredicateSatisfied(IndexInfo *indexInfo,
											   EState *estate);

/*
 * Returns a statement inserting rows as a block of packed rows, or NULL when
 * rows of resultRelInfo have to be inserted one by one.
 */
extern YbcPgStatement YbNewInsertBlockFor(ResultRelInfo *resultRelInfo,
										  YbcPgTransactionSetting transaction_setting,
										  OnConflictAction onConflictAction);
