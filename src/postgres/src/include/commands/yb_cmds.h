/*--------------------------------------------------------------------------------------------------
 *
 * yb_cmds.h
 *	  prototypes for yb_cmds.c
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
 * src/include/commands/yb_cmds.h
 *
 *--------------------------------------------------------------------------------------------------
 */

#pragma once

#include "access/htup.h"
#include "catalog/dependency.h"
#include "catalog/objectaddress.h"
#include "catalog/pg_class.h"			/* for Form_pg_class */
#include "nodes/execnodes.h"
#include "nodes/parsenodes.h"
#include "replication/walsender.h"
#include "storage/lock.h"
#include "tcop/utility.h"
#include "utils/relcache.h"
#include "yb/yql/pggate/ybc_pggate.h"

/*  Database Functions -------------------------------------------------------------------------- */

extern void YBCCreateDatabase(Oid dboid, const char *dbname, Oid src_dboid,
							  Oid next_oid, bool colocated,
							  bool *retry_on_oid_collision,
							  YbcCloneInfo *yb_clone_info);

extern void YBCDropDatabase(Oid dboid, const char *dbname);

extern void YBCReserveOids(Oid dboid, Oid next_oid, uint32 count, Oid *begin_oid, Oid *end_oid);

/*  Tablegroup Functions ------------------------------------------------------------------------ */

extern void YBCCreateTablegroup(Oid grpoid, Oid tablespace_oid);

extern void YBCDropTablegroup(Oid grpoid);

/*  Table Functions ----------------------------------------------------------------------------- */

extern void YBCCreateTable(CreateStmt *stmt,
						   char *relname,
						   char relkind,
						   TupleDesc desc,
						   Oid relationId,
						   Oid namespaceId,
						   Oid tablegroupId,
						   Oid colocationId,
						   Oid tablespaceId,
						   Oid relfileNodeId,
						   Oid oldRelfileNodeId,
						   bool isTruncate);

extern void YBCDropTable(Relation rel);

extern void YbUnsafeTruncate(Relation rel);

extern void YBCCreateIndex(const char *indexName,
						   IndexInfo *indexInfo,
						   TupleDesc indexTupleDesc,
						   const int16 *coloptions,
						   Datum reloptions,
						   Oid indexId,
						   Relation rel,
						   YbOptSplit *split_options,
						   const bool skip_index_backfill,
						   bool is_colocated,
						   Oid tablegroupId,
						   Oid colocationId,
						   Oid tablespaceId,
						   Oid indexRelfileNodeId,
						   Oid oldRelfileNodeId,
						   const Oid *opclassOids);

extern void YBCBindCreateIndexColumns(YbcPgStatement handle,
									  IndexInfo *indexInfo,
									  TupleDesc indexTupleDesc,
									  const int16 *coloptions,
									  int numIndexKeyAttrs);

extern void YBCDropIndex(Relation index);

extern void YbWriteColocatedIndexTombstone(Relation index);

extern bool YbATAltersPartitions(List **subcmds, int subcmds_size);

extern bool YbAddColumnUsesDocdbMissingValue(Expr *cooked_default);

extern List *YBCPrepareAlterTable(List **subcmds,
								  int subcmds_size,
								  Oid relationId,
								  YbcPgStatement *rollbackHandle,
								  bool isPartitionOfAlteredTable,
								  LOCKMODE lockmode);

extern void YBCExecAlterTable(YbcPgStatement handle, Oid relationId);

extern void YBCRename(Oid relationId, ObjectType renameType,
					  const char *relname,
					  const char *colname);

extern void YBCAlterTableNamespace(Form_pg_class classForm, Oid relationId);

extern void YbBackfillIndex(YbBackfillIndexStmt *stmt, DestReceiver *dest);

extern TupleDesc YbBackfillIndexResultDesc(YbBackfillIndexStmt *stmt);

extern void YBCDropSequence(Oid sequence_oid);

/*  System Validation -------------------------------------------------------------------------- */
extern void YBCValidatePlacements(const char *live_placement_info,
								  const char *read_placement_info,
								  bool check_satisfiable);

/*  Replication Slot Functions ------------------------------------------------------------------ */

extern void YBCCreateReplicationSlot(const char *slot_name,
									 const char *plugin_name,
									 CRSSnapshotAction snapshot_action,
									 uint64_t *consistent_snapshot_time,
									 YbCRSLsnType lsn_type,
									 YbCRSOrderingMode yb_ordering_mode,
									 Oid database_oid,
									 const char *yb_publication_name);

extern void YBCListSlotEntries(YbcSlotEntryDescriptor **slot_entries,
							   size_t *num_slot_entries);

extern void YBCListReplicationSlots(YbcReplicationSlotDescriptor **replication_slots,
									size_t *numreplicationslots);

extern bool YBCGetReplicationSlot(const char *slot_name,
								  YbcReplicationSlotDescriptor **replication_slot,
								  bool if_exists);

extern void YBCDropReplicationSlot(const char *slot_name, bool if_exists);

extern void
			YBCInitVirtualWalForCDC(const char *stream_id, Oid *relations,
									size_t numrelations,
									const YbcReplicationSlotHashRange *slot_hash_range,
									uint64_t active_pid, Oid *publications,
									size_t numpublications, bool yb_is_pub_all_tables,
									Oid *parent_partition_table_oids,
									size_t num_parent_partition_table_oids);

extern void YBCUpdatePublicationTableList(const char *stream_id,
										  Oid *relations,
										  size_t numrelations,
										  Oid *parent_partition_table_oids,
										  size_t num_parent_partition_table_oids);

extern void YBCAlterPublicationModifyTables(const char *publication_name,
											List *added_relids,
											List *dropped_relids);

extern void YBCDestroyVirtualWalForCDC();

extern void YBCGetCDCConsistentChanges(const char *stream_id,
									   YbcPgChangeRecordBatch **record_batch);

extern void YBCUpdateAndPersistLSN(const char *stream_id,
								   XLogRecPtr restart_lsn_hint,
								   XLogRecPtr confirmed_flush,
								   YbcPgXLogRecPtr *restart_lsn);

extern void YBCDropColumn(Relation rel, AttrNumber attnum);

extern void YBCGetLagMetrics(const char *stream_id, int64_t *lag_metric);
