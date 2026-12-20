/*--------------------------------------------------------------------------------------------------
 *
 * yb_virtual_wal_client.c
 *        Commands for readings records from the YB Virtual WAL exposed by the CDC service.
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
 * IDENTIFICATION
 *        src/postgres/src/backend/replication/logical/yb_virtual_wal_client.c
 *
 *--------------------------------------------------------------------------------------------------
 */

#include "postgres.h"

#include <inttypes.h>

#include "access/genam.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/pg_index.h"
#include "catalog/pg_publication.h"
#include "commands/yb_cmds.h"
#include "miscadmin.h"
#include "pg_yb_utils.h"
#include "pgstat.h"
#include "replication/slot.h"
#include "replication/walsender_private.h"
#include "replication/yb_virtual_wal_client.h"
#include "replication/yb_virtual_wal_table_reader.h"
#include "utils/builtins.h"
#include "utils/catcache.h"
#include "utils/fmgroids.h"
#include "utils/inval.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/varlena.h"
#include "utils/wait_event.h"
#include "yb/yql/pggate/util/ybc_guc.h"
#include "yb/yql/pggate/ybc_gflags.h"

/*
 * Whether this session reads the changes from public.pg_yb_cdc_changes instead of
 * the CDC service. Fixed by YBCInitVirtualWal from yb_use_table_based_cdc, so
 * that changing the GUC afterwards cannot mix the two sources.
 */
static bool use_table_reader = false;

static MemoryContext virtual_wal_context = NULL;
static MemoryContext cached_records_context = NULL;
static MemoryContext unacked_txn_list_context = NULL;
static MemoryContext decode_record_context = NULL;
static MemoryContext aborted_subtxn_sets_context = NULL;

/* Cached records received from the CDC service. */
static YbcPgChangeRecordBatch *cached_records = NULL;
static size_t cached_records_last_sent_row_idx = 0;
static bool last_getconsistentchanges_response_empty = false;
static TimestampTz last_getconsistentchanges_response_receipt_time;
static XLogRecPtr last_txn_begin_lsn = InvalidXLogRecPtr;
/* Commit LSN of the latest transaction filtered by the decoder. */
static XLogRecPtr last_filtered_commit_lsn = InvalidXLogRecPtr;

/*
 * When TrackChangesDroppedByTableReader last tracked changes, and up to where.
 */
#define DROPPED_CHANGES_ACK_INTERVAL_MS 10000
static TimestampTz last_dropped_changes_tracked_time = 0;
static XLogRecPtr last_dropped_changes_lsn = InvalidXLogRecPtr;

/*
 * What a walsender that reads the CDC table reports to its tserver, which
 * publishes the metrics of the slot from it (ReportSlotStats). The counts are
 * totals over the life of the slot. Until the tserver has answered the first
 * report with the totals from before this walsender, they hold only what this
 * walsender has sent.
 */
static char slot_stats_stream_id[sizeof(((ReplicationSlotPersistentData *) 0)->yb_stream_id)] = "";
static bool slot_stats_have_totals = false;
static uint64_t slot_stats_change_event_count = 0;
static uint64_t slot_stats_traffic_sent = 0;
/* Commit time of the last record given to the decoder. */
static XLogRecPtr slot_stats_last_sent_lsn = InvalidXLogRecPtr;
static TimestampTz slot_stats_last_report_time = 0;
static NameData slot_stats_slot_name;

/*
 * While the client has confirmed everything and there is nothing more to
 * send, the commit time that the reader reads from next: the client is caught
 * up to it. Invalid otherwise.
 */
static XLogRecPtr caught_up_lsn = InvalidXLogRecPtr;

/*
 * Aborted subtransaction sets (YbcPgAbortedSubtxnSet) of the DocDB
 * transactions being streamed, from the aborted_subtxns map of the
 * GetConsistentChanges responses. In the case of commit time ties between
 * different DocDB transactions, the virtual WAL combines them into a single
 * BEGIN/COMMIT block, so a streamed transaction can have several entries.
 * They are dropped by commit time, not by DocDB transaction id, because the
 * COMMIT of such a block carries the id of only one of them.
 */
static List *aborted_subtxn_sets = NIL;

/*
 * Marker to refresh publication's tables list. If set to true call
 * UpdatePublicationTableList before calling next GetConsistentChanges.
 */
static bool needs_publication_table_list_refresh = false;

/*
 * Set when the last refresh was caused by an explicit ALTER PUBLICATION. If true, the walsender
 * fires syscache callbacks so pgoutput re-reads the publication and re-sends RELATION messages.
 */
static bool explicit_alter_publication_detected = false;

/* The time at which the list of tables in the publication needs to be provided to the VWAL. */
static uint64_t publication_refresh_time = 0;

/*
 * record_time of the catalog write that triggered the publication refresh.
 */
static uint64_t publication_refresh_record_time = 0;
static char publication_refresh_txn_id[37] = "";

/*
 * Returned by YBCReadRecord right after it handles an explicit publication
 * refresh. It takes the transaction and LSN of the last record returned, which
 * belongs to the transaction of the catalog write that triggered the refresh:
 * that transaction's BEGIN sorts before the write and is always sent first.
 * Its xid and lsn are reset at the start of each session.
 */
static YbVirtualWalRecord publication_refresh_record = {
	.action = YB_PG_ROW_MESSAGE_ACTION_PUBLICATION_REFRESH,
};

typedef struct YbUnackedTransactionInfo
{
	TransactionId xid;
	XLogRecPtr	begin_lsn;
	XLogRecPtr	commit_lsn;
	bool		skipped;
} YBUnackedTransactionInfo;

/*
 * A List of YBUnackedTransactionInfo.
 *
 * Keeps tracked of the metadata of all transactions that are yet to be
 * confirmed as flushed by the client. Used for the calculation of restart_lsn
 * from the confirmed_flush_lsn sent by the client.
 *
 * Transactions are appended at the end of the list and removed from the start.
 *
 * Relies on the following guarantees:
 * 1. No interleaved transactions sent from the GetConsistentChanges RPC
 * 2. Only committed transactions are sent from the GetConsistentChanges RPC
 * 3. The LSN values of transaction BEGIN/COMMIT are monotonically increasing
 *    i.e. if commit_ht(t2) > commit_ht(t1), then:
 *        a) begin_lsn(t2) > begin_lsn(t1)
 *        b) commit_lsn(t2) > commit_lsn (t1).
 *    Also note that begin_lsn(t2) > commit_lsn(t1) by the guarantee of no
 *    interleaved transactions.
 *
 * The size of this list depends on how fast the client confirms the flush of
 * the streamed changes.
 */
static List *unacked_transactions = NIL;

/*
 * These represent the hash range constraints of a repliction slot and only
 * populated when hash range constraints are explicitly passed. These fields are
 * only required till Virtual WAL is initialised.
 */
static YbcReplicationSlotHashRange *slot_hash_range = NULL;

static List *YBCGetTables(List *publication_names, bool *yb_is_pub_all_tables,
						  bool missing_ok,
						  bool *skip_setting_yb_read_time);
static void YBCRemoveTablesWithoutPrimaryKeyIfNotAllowedBySlot(List **tables);

static void InitVirtualWal(List *publication_names,
						   const YbcReplicationSlotHashRange *slot_hash_range);
static void ReportSlotStats(bool exiting);
static void YbSetVirtualWalCatalogSnapshot(uint64_t read_time_ht,
										   uint64_t in_txn_limit_ht,
										   const char *docdb_txn_id);
static void YbResetVirtualWalCatalogSnapshot(void);

static void PreProcessBeforeFetchingNextBatch();

static void TrackUnackedTransaction(YbVirtualWalRecord *record);
static void AddAbortedSubtxnSets(YbcPgChangeRecordBatch *batch);
static void TrackChangesDroppedByTableReader(void);
static void AckFilteredOrSkippedTransactions(void);
static XLogRecPtr CalculateRestartLSN(XLogRecPtr confirmed_flush);
static void CleanupAckedTransactions(XLogRecPtr confirmed_flush);

static bool YbIsInVirtualWalContext(MemoryContext context);
static Oid *YBCGetTableOids(List *tables);
static void YBCRefreshReplicaIdentities(Oid *table_oids, int num_tables);
static void ValidateReplicaIdentities(Oid *table_oids, int num_tables);

/*
 * Validate that a slot statically bound to a publication is being used with
 * exactly that publication.
 */
void
YBCValidateBoundPublication(List *yb_publication_names)
{
	const char *bound_publication_name =
		NameStr(MyReplicationSlot->data.yb_bound_publication_name);

	if (bound_publication_name[0] == '\0')
		return;

	/* Elements of yb_publication_names are raw strings, not String nodes. */
	if (list_length(yb_publication_names) != 1 ||
		strcmp((const char *) linitial(yb_publication_names),
			   bound_publication_name) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("replication slot \"%s\" is bound to "
						"publication \"%s\"",
						NameStr(MyReplicationSlot->data.name),
						bound_publication_name),
				 errdetail("The slot can only be used with exactly the "
						   "publication it is bound to.")));
}

void
YBCInitVirtualWal(List *yb_publication_names)
{
	MemoryContext caller_context;

	elog(DEBUG1, "YBCInitVirtualWal");

	/*
	 * The CDC service refuses a virtual WAL while the CDC table is on, so a
	 * slot is streamed from the table then, whatever yb_use_table_based_cdc
	 * says. The exception is the notifications poller of LISTEN/NOTIFY, the
	 * only background worker that reads a slot: the CDC service keeps serving
	 * its slot from the virtual WAL.
	 */
	use_table_reader = !AmBackgroundWorkerProcess() &&
		(yb_use_table_based_cdc || *YBCGetGFlags()->TEST_cdcsdk_enable_cdc_table);
	if (use_table_reader)
	{
		if (!*YBCGetGFlags()->TEST_cdcsdk_enable_cdc_table)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("yb_use_table_based_cdc requires the CDC table (TEST_cdcsdk_enable_cdc_table)")));
		if (!am_walsender)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("streaming from the CDC table is only supported on a walsender connection")));
		if (MyReplicationSlot->yb_lsn_type != CRS_HYBRID_TIME)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("streaming from the CDC table requires a replication slot with LSN type HYBRID_TIME")));
		if (slot_hash_range != NULL)
		{
			/*
			 * Or the next START_REPLICATION of the connection would be refused
			 * too: YBCDestroyVirtualWal frees the range but keeps the pointer.
			 */
			slot_hash_range = NULL;
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("streaming from the CDC table does not support the hash_range option")));
		}

		/*
		 * The CDC table is only supported in this mode, where the DDL of a
		 * transaction is part of it and the decoder reads the catalog through
		 * the historical read context.
		 */
		if (!yb_ddl_transaction_block_enabled ||
			YBGetObjectLockMode() != YB_OBJECT_LOCK_ENABLED ||
			!yb_enable_replication_slot_transactional_ddl)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("streaming from the CDC table requires transactional DDL, table-level locks and transactional DDL replication"),
					 errdetail("ysql_yb_ddl_transaction_block_enabled is %s, enable_object_locking_for_table_locks is %s, ysql_yb_enable_replication_slot_transactional_ddl is %s.",
							   yb_ddl_transaction_block_enabled ? "true" : "false",
							   YBGetObjectLockMode() == YB_OBJECT_LOCK_ENABLED ? "true" : "false",
							   yb_enable_replication_slot_transactional_ddl ? "true" : "false"),
					 errhint("Set all three flags to true.")));
	}

	virtual_wal_context = AllocSetContextCreate(CurrentMemoryContext,
												"YB virtual WAL context",
												ALLOCSET_DEFAULT_SIZES);
	/*
	 * A separate memory context for the cached record batch that we receive
	 * from the CDC service as a child of the virtual wal context. Makes it
	 * easier to free the batch before requesting another batch.
	 */
	cached_records_context = AllocSetContextCreate(virtual_wal_context,
												   "YB cached record batch "
												   "context",
												   ALLOCSET_DEFAULT_SIZES);
	decode_record_context = AllocSetContextCreate(virtual_wal_context,
												  "YB decode record context",
												  ALLOCSET_DEFAULT_SIZES);
	aborted_subtxn_sets_context = AllocSetContextCreate(virtual_wal_context,
														"YB aborted subtxn sets "
														"context",
														ALLOCSET_DEFAULT_SIZES);
	aborted_subtxn_sets = NIL;
	/*
	 * Reset cached state for a fresh start. Ensures we don't use stale data
	 * from a previous session if Init is ever called without Destroy.
	 */
	cached_records = NULL;
	cached_records_last_sent_row_idx = 0;

	/*
	 * A separate memory context for the unacked txn list as a child of the
	 * virtual wal context.
	 */
	unacked_txn_list_context = AllocSetContextCreate(virtual_wal_context,
													 "YB unacked txn list "
													 "context",
													 ALLOCSET_DEFAULT_SIZES);
	caller_context = CurrentMemoryContext;

	/*
	 * Start a transaction to be able to read the catalog tables.
	 * Only needed when no transaction is already active, i.e. for the push
	 * model (walsender) and the notifications poller background worker. In
	 * the pull model (SQL function API), the caller's transaction is already
	 * active and provides catalog access.
	 */
	bool		is_in_txn = IsTransactionOrTransactionBlock();

	if (!is_in_txn)
		StartTransactionCommand();

	/*
	 * Allocate any data within the virtual wal context i.e. outside of the
	 * transaction context.
	 */
	MemoryContextSwitchTo(virtual_wal_context);

	InitVirtualWal(yb_publication_names, slot_hash_range);

	if (!is_in_txn)
		AbortCurrentTransaction();
	else
	{
		/*
		 * In the pull model, InitVirtualWal pins catalog reads (yb_read_time or
		 * historical read context). Since we're sharing the caller's
		 * transaction, we must reset it to avoid polluting subsequent
		 * operations in the same transaction. In the push model,
		 * AbortCurrentTransaction handles this cleanup.
		 */
		YbResetVirtualWalCatalogSnapshot();
	}
	MemoryContextSwitchTo(caller_context);

	unacked_transactions = NIL;
	last_getconsistentchanges_response_empty = false;
	last_getconsistentchanges_response_receipt_time = 0;
	last_txn_begin_lsn = InvalidXLogRecPtr;
	last_filtered_commit_lsn = InvalidXLogRecPtr;
	last_dropped_changes_tracked_time = 0;
	last_dropped_changes_lsn = InvalidXLogRecPtr;

	needs_publication_table_list_refresh = false;
	explicit_alter_publication_detected = false;
	publication_refresh_record_time = 0;
	publication_refresh_txn_id[0] = '\0';
	publication_refresh_record.lsn = InvalidXLogRecPtr;
	publication_refresh_record.xid = InvalidTransactionId;
	if (yb_enable_consistent_replication_from_hash_range &&
		slot_hash_range != NULL)
		pfree(slot_hash_range);
}

/* Is context virtual_wal_context or one of its descendants? */
static bool
YbIsInVirtualWalContext(MemoryContext context)
{
	if (virtual_wal_context == NULL)
		return false;

	for (; context != NULL; context = context->parent)
		if (context == virtual_wal_context)
			return true;

	return false;
}

void
YBCDestroyVirtualWal()
{
	MemoryContext caller_context = CurrentMemoryContext;

	if (use_table_reader)
	{
		ReportSlotStats(true /* exiting */ );
		YbTableReaderDestroy();
	}
	else
		YBCDestroyVirtualWalForCDC();

	/*
	 * On the error path CurrentMemoryContext can be inside the subtree being
	 * freed: YBCReadRecord starts transactions while cached_records_context
	 * is current, and the AbortCurrentTransaction in error recovery returns
	 * to that context (AtCleanup_Memory restores priorContext).  Leave the
	 * subtree before deleting it, and don't switch back into it afterwards.
	 */
	if (YbIsInVirtualWalContext(caller_context))
		caller_context = TopMemoryContext;
	MemoryContextSwitchTo(TopMemoryContext);

	if (unacked_txn_list_context)
		MemoryContextDelete(unacked_txn_list_context);

	if (cached_records_context)
		MemoryContextDelete(cached_records_context);

	if (aborted_subtxn_sets_context)
		MemoryContextDelete(aborted_subtxn_sets_context);

	if (virtual_wal_context)
		MemoryContextDelete(virtual_wal_context);

	/* A later destroy, e.g. from an error path, must not free these again. */
	unacked_txn_list_context = NULL;
	cached_records_context = NULL;
	virtual_wal_context = NULL;
	decode_record_context = NULL;
	unacked_transactions = NIL;
	aborted_subtxn_sets_context = NULL;

	/*
	 * Reset cached_records to avoid dangling pointer. The memory it pointed
	 * to was freed when cached_records_context was deleted above.
	 */
	cached_records = NULL;
	cached_records_last_sent_row_idx = 0;

	last_filtered_commit_lsn = InvalidXLogRecPtr;
	needs_publication_table_list_refresh = false;
	explicit_alter_publication_detected = false;
	publication_refresh_record_time = 0;
	publication_refresh_txn_id[0] = '\0';
	publication_refresh_record.lsn = InvalidXLogRecPtr;
	publication_refresh_record.xid = InvalidTransactionId;
	aborted_subtxn_sets = NIL;

	/* Reset catalog snapshot set by InitVirtualWal. */
	YbResetVirtualWalCatalogSnapshot();

	MemoryContextSwitchTo(caller_context);
}

/*
 * Reads the tables the slot streams as of the catalog snapshot the caller set,
 * or as of now if yb_ignore_read_time_in_walsender is set, in which case it
 * sets *skip_setting_yb_read_time.
 */
static List *
YBCGetTables(List *publication_names, bool *yb_is_pub_all_tables,
			 bool missing_ok, bool *skip_setting_yb_read_time)
{
	List	   *yb_publications;
	List	   *tables;

	Assert(IsTransactionState());

	if (yb_ignore_read_time_in_walsender)
	{
		/*
		 * After a YSQL major version upgrade, the catalog as of a time before
		 * the catalog upgrade finished is missing or partly restored, and a
		 * partly restored one reads without error but lacks tables. The
		 * setting is used only while no DDL runs, so the tables as of now are
		 * the tables as of the snapshot.
		 */
		elog(DEBUG1, "Reading the slot's tables as of now");
		YbResetVirtualWalCatalogSnapshot();

		/* Drop pg_publication entries cached as of the snapshot. */
		CatalogCacheFlushCatalog(PublicationRelationId);

		if (skip_setting_yb_read_time)
			*skip_setting_yb_read_time = true;
	}

	if (publication_names != NIL)
	{
		yb_publications =
			YBGetPublicationsByNames(publication_names, missing_ok);

		tables = yb_pg_get_publications_tables(yb_publications, yb_is_pub_all_tables,
											   true /* yb_expand_all_tables_pub */ );
		list_free(yb_publications);
	}
	else
	{
		/*
		 * When the plugin does not provide a publication list, we assume that
		 * it targets all the tables present in the database and it uses
		 * publish_via_partition_root = false (default).
		 */
		tables = GetAllPublicationRelations(InvalidOid, RELKIND_RELATION,
											false /* pubviaroot */ );
		*yb_is_pub_all_tables = true;
	}

	/*
	 * Remove tables without primary key if replication slot does not allow them.
	 */
	YBCRemoveTablesWithoutPrimaryKeyIfNotAllowedBySlot(&tables);

	return tables;
}

/*
 * A YB table has a primary key exactly when pg_index has a primary key index
 * for it: the primary key is the table's DocDB key, and a table without one is
 * keyed on ybrowid. One scan of pg_index, as of the catalog snapshot that the
 * caller has set, answers for every table. Opening each table instead would
 * rebuild its relcache entry, which the table reader's refresh at each change
 * to the catalog of the publication has just invalidated.
 */
static void
YBCRemoveTablesWithoutPrimaryKeyIfNotAllowedBySlot(List **tables)
{
	Relation	index_rel;
	ScanKeyData key;
	SysScanDesc scan;
	HeapTuple	tuple;
	Oid		   *pk_tables;
	int			num_pk_tables = 0;
	int			max_pk_tables = 64;
	ListCell   *lc;

	if (MyReplicationSlot->data.yb_allow_tables_without_primary_key ||
		*tables == NIL)
		return;

	pk_tables = palloc(sizeof(Oid) * max_pk_tables);
	index_rel = table_open(IndexRelationId, AccessShareLock);
	ScanKeyInit(&key, Anum_pg_index_indisprimary, BTEqualStrategyNumber,
				F_BOOLEQ, BoolGetDatum(true));
	scan = systable_beginscan(index_rel, InvalidOid, false, NULL, 1, &key);
	while (HeapTupleIsValid(tuple = systable_getnext(scan)))
	{
		if (num_pk_tables == max_pk_tables)
		{
			max_pk_tables *= 2;
			pk_tables = repalloc(pk_tables, sizeof(Oid) * max_pk_tables);
		}
		pk_tables[num_pk_tables++] = ((Form_pg_index) GETSTRUCT(tuple))->indrelid;
	}
	systable_endscan(scan);
	table_close(index_rel, AccessShareLock);

	qsort(pk_tables, num_pk_tables, sizeof(Oid), oid_cmp);
	foreach(lc, *tables)
	{
		Oid			table_oid = lfirst_oid(lc);

		if (bsearch(&table_oid, pk_tables, num_pk_tables, sizeof(Oid),
					oid_cmp) == NULL)
			*tables = foreach_delete_current(*tables, lc);
	}
	pfree(pk_tables);
}

static void
YbSetVirtualWalCatalogSnapshot(uint64_t read_time_ht, uint64_t in_txn_limit_ht,
							   const char *docdb_txn_id)
{
	if (yb_enable_replication_slot_transactional_ddl)
	{
		uint64_t	read_time = read_time_ht;
		const uint32_t *aborted_subtxn_set;
		int			aborted_subtxn_set_size;

		if (in_txn_limit_ht != PG_UINT64_MAX)
		{
			read_time = read_time_ht - 1;

			/* in_txn_limit_ht and docdb_txn_id must be set together. */
			Assert(docdb_txn_id != NULL && docdb_txn_id[0] != '\0');
		}

		aborted_subtxn_set = YBCGetAbortedSubtxnSet(docdb_txn_id,
													&aborted_subtxn_set_size);

		elog(DEBUG2,
			 "Setting historical read context for catalog snapshot to "
			 "read_time_ht: %" PRIu64 ", in_txn_limit_ht: %" PRIu64
			 ", docdb_txn_id: %s",
			 read_time, in_txn_limit_ht, docdb_txn_id);
		YBCSetHistoricalReadContextAndInvalidateCaches(read_time,
													   in_txn_limit_ht,
													   docdb_txn_id,
													   aborted_subtxn_set,
													   aborted_subtxn_set_size);
		YbCatalogCacheFlushCatalogWithoutCallbacks(PublicationRelationId);
	}
	else
	{
		elog(DEBUG2,
			 "Setting yb_read_time for catalog snapshot to read_time_ht: %" PRIu64,
			 read_time_ht);
		YBCUpdateYbReadTimeAndInvalidateRelcache(read_time_ht);
	}
}

static void
YbResetVirtualWalCatalogSnapshot(void)
{
	if (yb_enable_replication_slot_transactional_ddl)
		YBCResetHistoricalReadContextAndInvalidateRelcache();
	else
		YBCResetYbReadTimeAndInvalidateRelcache();

	/*
	 * Catalog reads under one catalog snapshot can keep using the read time
	 * first used for it, i.e. the one just reset. Drop the snapshot so that
	 * later catalog reads pick a fresh read time.
	 */
	YbInvalidateCatalogSnapshot();
}

static void
InitVirtualWal(List *publication_names,
			   const YbcReplicationSlotHashRange *slot_hash_range)
{
	List	   *tables;
	Oid		   *table_oids;
	Oid		   *yb_publication_oids;
	bool		yb_is_pub_all_tables = false;
	bool		skip_setting_yb_read_time = false;
	XLogRecPtr	resume_commit_time;

	/*
	 * A HYBRID_TIME LSN is a commit time. An ack persists as restart_lsn the
	 * commit time of the last transaction the client flushed plus 1, and as
	 * record_id_commit_time that transaction's commit time. A slot that was
	 * never acked has its consistent snapshot time there, and its snapshot has
	 * the changes that commit at that time. So the table reader starts after
	 * record_id_commit_time, and at the confirmed flush if that is later: the
	 * decoder skips only what commits below it.
	 */
	resume_commit_time =
		Max(Max(MyReplicationSlot->data.restart_lsn,
				MyReplicationSlot->data.confirmed_flush),
			MyReplicationSlot->data.yb_initial_record_commit_time_ht + 1);

	/*
	 * The table reader pins the catalog just before where it resumes, and
	 * moves it to the commit time of each change to the catalog of the
	 * publication that it reads, through the publication refresh in
	 * YBCReadRecord. Just before, so that a commit group at
	 * the resume point with a change to the catalog is refreshed at, as it
	 * would have been had the walsender not restarted. It reads
	 * pg_yb_cdc_changes itself as of now.
	 */
	if (use_table_reader)
	{
		elog(DEBUG2,
			 "Setting catalog snapshot to just before the table reader's resume point " UINT64_FORMAT,
			 resume_commit_time);
		YbSetVirtualWalCatalogSnapshot(resume_commit_time - 1, PG_UINT64_MAX, "");
	}
	else if (MyReplicationSlot->data.yb_detect_publication_changes_implicitly)
	{
		elog(DEBUG2,
			 "Setting catalog snapshot to initial_record_commit_time for %" PRIu64,
			 MyReplicationSlot->data.yb_initial_record_commit_time_ht);
		YbSetVirtualWalCatalogSnapshot(MyReplicationSlot->data.yb_initial_record_commit_time_ht,
									   PG_UINT64_MAX, "");
	}
	else
	{
		elog(DEBUG2,
			 "Setting catalog snapshot to last_pub_refresh_time for "
			 "InitVirtualWal: %" PRIu64,
			 MyReplicationSlot->data.yb_last_pub_refresh_time);
		YbSetVirtualWalCatalogSnapshot(MyReplicationSlot->data.yb_last_pub_refresh_time,
									   PG_UINT64_MAX, "");
	}

	/*
	 * Flush the pg_publication syscaches (PUBLICATIONNAME / PUBLICATIONOID) so
	 * that the by-name publication lookup in YBCGetTables below is served from
	 * storage at the catalog snapshot just set above, rather than from a
	 * catcache entry that may have been warmed earlier at a different (latest)
	 * read time.
	 */
	YbCatalogCacheFlushCatalogWithoutCallbacks(PublicationRelationId);

	/*
	 * We may encounter a failure in 2 cases:
	 *   1. When publication was created after the slot creation.
	 *   2. After PG 15 upgrade if last_pub_refresh_time lies in the period
	 * 		where YB was running PG 11.
	 * In the first case we do not expect yb_ignore_read_time_in_walsender
	 * to be true and we should throw an error.
	 * In the second case, the only way to proceed is to query
	 * the tables in the publication as of now. So, yb_ignore_read_time_in_walsender
	 * should be set and we will fetch the tables in publication as of now.
	 */
	tables = YBCGetTables(publication_names, &yb_is_pub_all_tables,
						  false /* missing_ok */ ,
						  &skip_setting_yb_read_time);

	yb_publication_oids = YBGetPublicationOidsByNames(publication_names);
	if (yb_enable_consistent_replication_from_hash_range &&
		slot_hash_range != NULL)
	{
		if (list_length(tables) != 1)
			ereport(ERROR,
					(errmsg("publication should only contain 1 table "
							"for using hash range constraints on slot."),
					 errhint("Consider using an existing publication "
							 "created before the slot that contains 1 "
							 "table. Else, alter/create new publication "
							 "and use a new slot.")));
	}
	table_oids = YBCGetTableOids(tables);

	if (use_table_reader)
	{
		/*
		 * The reader checks the replica identities for pgoutput as it reads
		 * changes (YbCacheReplicaIdentity).
		 */
		YbTableReaderInit(table_oids, list_length(tables), resume_commit_time);

		strlcpy(slot_stats_stream_id, MyReplicationSlot->data.yb_stream_id,
				sizeof(slot_stats_stream_id));
		slot_stats_have_totals = false;
		slot_stats_change_event_count = 0;
		slot_stats_traffic_sent = 0;
		slot_stats_last_sent_lsn = resume_commit_time - 1;
		slot_stats_last_report_time = 0;
		slot_stats_slot_name = MyReplicationSlot->data.name;
		caught_up_lsn = InvalidXLogRecPtr;
		ReportSlotStats(false /* exiting */ );
	}
	else
	{
		ValidateReplicaIdentities(table_oids, list_length(tables));
		YBCInitVirtualWalForCDC(MyReplicationSlot->data.yb_stream_id, table_oids,
								list_length(tables), slot_hash_range, MyProcPid,
								yb_publication_oids, list_length(publication_names),
								yb_is_pub_all_tables);
	}

	if (!use_table_reader &&
		!MyReplicationSlot->data.yb_detect_publication_changes_implicitly &&
		!skip_setting_yb_read_time)
	{
		elog(DEBUG2,
			 "Setting catalog snapshot to initial_record_commit_time for %" PRIu64,
			 MyReplicationSlot->data.yb_initial_record_commit_time_ht);
		YbSetVirtualWalCatalogSnapshot(MyReplicationSlot->data.yb_initial_record_commit_time_ht,
									   PG_UINT64_MAX, "");
	}

	pfree(table_oids);
	list_free(tables);
	pfree(yb_publication_oids);
}

MemoryContext
YBCGetDecodeRecordContext(void)
{
	Assert(decode_record_context);
	return decode_record_context;
}

YbVirtualWalRecord *
YBXLogReadRecord(XLogReaderState *state, List *publication_names,
				 char **errormsg)
{
	/* reset error state */
	*errormsg = NULL;
	state->errormsg_buf[0] = '\0';

	YBResetDecoder(state);

	YbVirtualWalRecord *record = YBCReadRecord(publication_names);

	if (record)
	{
		state->ReadRecPtr = record->lsn;
		state->EndRecPtr = record->lsn;
		state->yb_virtual_wal_record = record;
	}

	return record;
}

YbVirtualWalRecord *
YBCReadRecord(List *publication_names)
{
	MemoryContext caller_context;
	YbVirtualWalRecord *record = NULL;
	List	   *tables;
	Oid		   *table_oids;
	bool		yb_is_pub_all_tables = false;

	elog(DEBUG4, "YBCReadRecord");

	caller_context = MemoryContextSwitchTo(cached_records_context);

	/* Fetch a batch of changes from CDC service if needed. */
	if (!YBCHasCachedRecord())
	{
		/*
		 * The last GetConsistentChanges response reported an explicit
		 * publication change. Queue a record in the reorderbuffer to
		 * invalidate the publication info when the transaction is replayed.
		 *
		 * Until a record is returned in this session, nothing is queued for
		 * replay and the record has no transaction to go to, so the flag stays
		 * set: a table list refresh below invalidates the caches directly,
		 * otherwise the record follows the next records returned.
		 */
		if (yb_enable_replication_slot_transactional_ddl &&
			explicit_alter_publication_detected &&
			TransactionIdIsValid(publication_refresh_record.xid))
		{
			explicit_alter_publication_detected = false;
			MemoryContextSwitchTo(caller_context);
			return &publication_refresh_record;
		}

		PreProcessBeforeFetchingNextBatch();

		if (needs_publication_table_list_refresh)
		{
			/*
			 * We might already be inside a transaction, so don't start a new
			 * one. This can happen with transactional DDL enabled when a
			 * transaction can have publication refresh in the middle of the
			 * transaction.
			 */
			bool		is_in_txn = IsTransactionOrTransactionBlock();
			uint64_t	in_txn_limit = PG_UINT64_MAX;
			const char *docdb_txn_id = "";

			if (yb_enable_replication_slot_transactional_ddl &&
				publication_refresh_record_time != 0)
			{
				in_txn_limit = publication_refresh_record_time;
				docdb_txn_id = publication_refresh_txn_id;
			}

			if (!is_in_txn)
				StartTransactionCommand();

			if (!yb_enable_replication_slot_transactional_ddl)
				Assert(yb_read_time <= publication_refresh_time);

			elog(DEBUG2,
				 "Setting catalog snapshot to new pub_refresh_time: %" PRIu64
				 ", record_time: %" PRIu64,
				 publication_refresh_time, publication_refresh_record_time);
			YbSetVirtualWalCatalogSnapshot(publication_refresh_time, in_txn_limit,
										   docdb_txn_id);

			/*
			 * The table reader stops at every change to the catalog of the
			 * publication, explicit or not, and the publication's tables are
			 * otherwise read from catalog caches filled before the change.
			 */
			if (explicit_alter_publication_detected || use_table_reader)
			{
				ResetCatalogCaches();
				CallSystemCacheCallbacks();
			}

			/*
			 * For the table reader, a publication dropped at the refresh has
			 * no tables, as upstream's pgoutput loads publications lazily:
			 * pgoutput fails only on a change decoded while it is missing,
			 * and a publication created again before any change streams on.
			 */
			tables = YBCGetTables(publication_names, &yb_is_pub_all_tables,
								  use_table_reader /* missing_ok */ ,
								  NULL);

			table_oids = YBCGetTableOids(tables);
			if (use_table_reader)
				YbTableReaderSetTables(table_oids, list_length(tables));
			else
			{
				YBCUpdatePublicationTableList(MyReplicationSlot->data.yb_stream_id,
											  table_oids, list_length(tables));

				/* Refresh the replica identities. */
				YBCRefreshReplicaIdentities(table_oids, list_length(tables));
			}

			pfree(table_oids);
			list_free(tables);

			/*
			 * The relations opened above are as of the end of the transaction
			 * of the catalog change. With transactional DDL, a change of that
			 * transaction from before its DDL is decoded through its intents
			 * up to its own write (YBHandleRelcacheRefresh), which does not
			 * invalidate the relcache: a column that the transaction drops
			 * would be taken for dropped, and its value for null.
			 */
			if (use_table_reader)
				YBCInvalidateCachesForHistoricalReadContext();

			if (!is_in_txn)
				AbortCurrentTransaction();
			MemoryContextSwitchTo(cached_records_context);

			needs_publication_table_list_refresh = false;
			explicit_alter_publication_detected = false;
		}

		if (use_table_reader)
			TrackChangesDroppedByTableReader();
		AckFilteredOrSkippedTransactions();

		Assert(CurrentMemoryContext == cached_records_context);
		if (use_table_reader)
			ReportSlotStats(false /* exiting */ );
		if (use_table_reader)
			cached_records = YbTableReaderGetChanges();
		else
			YBCGetCDCConsistentChanges(MyReplicationSlot->data.yb_stream_id,
									   &cached_records);
		AddAbortedSubtxnSets(cached_records);

		cached_records_last_sent_row_idx = 0;
		YbWalSndTotalTimeInYBDecodeMicros = 0;
		YbWalSndTotalTimeInReorderBufferMicros = 0;
		YbWalSndTotalTimeInSendingMicros = 0;
		last_getconsistentchanges_response_receipt_time = GetCurrentTimestamp();
	}
	Assert(cached_records);

	/*
	 * The GetConsistentChanges response has indicated that it is time to
	 * refresh the publication's table list. Before calling the next
	 * GetConsistentChanges get the table list as of time
	 * publication_refresh_time and notify the updated list to Virtual WAL.
	 * With transactional DDL, the response can instead report only an explicit
	 * publication change that leaves the table list as it is.
	 */
	if (cached_records &&
		(cached_records->needs_publication_table_list_refresh ||
		 cached_records->explicit_alter_publication_detected))
	{
		needs_publication_table_list_refresh =
			cached_records->needs_publication_table_list_refresh;
		publication_refresh_time = cached_records->publication_refresh_time;
		publication_refresh_record_time = cached_records->publication_refresh_record_time;
		strlcpy(publication_refresh_txn_id, cached_records->publication_refresh_txn_id,
				sizeof(publication_refresh_txn_id));
		explicit_alter_publication_detected =
			cached_records->explicit_alter_publication_detected;
	}

	/*
	 * The table reader stopped before a change to the catalog with nothing
	 * read. The next call refreshes and reads on, without an empty response's
	 * sleep. Return to the walsender in between: a run of DDLs on other tables
	 * stops the reader at each of them, and the client must get its replies
	 * handled and its keepalives meanwhile.
	 */
	if (use_table_reader && cached_records->row_count == 0 &&
		needs_publication_table_list_refresh)
	{
		last_getconsistentchanges_response_empty = false;
		MemoryContextSwitchTo(caller_context);
		return NULL;
	}

	/*
	 * We did not get any records from CDC service, return NULL and retry in the
	 * next iteration.
	 */
	if (!cached_records || cached_records->row_count == 0)
	{
		last_getconsistentchanges_response_empty = true;
		MemoryContextSwitchTo(caller_context);
		return NULL;
	}

	last_getconsistentchanges_response_empty = false;

	record = &cached_records->rows[cached_records_last_sent_row_idx++];
	publication_refresh_record.lsn = record->lsn;
	publication_refresh_record.xid = record->xid;

	MemoryContextSwitchTo(caller_context);

	/* record should be non-null, but be conservative and check. */
	if (record)
	{
		TrackUnackedTransaction(record);
		if (use_table_reader)
		{
			slot_stats_change_event_count++;
			slot_stats_last_sent_lsn = record->lsn;
			caught_up_lsn = InvalidXLogRecPtr;
		}
	}

	return record;
}

static void
PreProcessBeforeFetchingNextBatch()
{
	long		secs;
	int			microsecs;

	/* Log the summary of time spent in processing the previous batch. */
	if (log_min_messages[MyBackendType] <= DEBUG1 &&
		last_getconsistentchanges_response_receipt_time != 0)
	{
		TimestampDifference(last_getconsistentchanges_response_receipt_time,
							GetCurrentTimestamp(), &secs, &microsecs);

		elog(DEBUG1,
			 "Walsender processing time for the last batch is (%ld s, %d us)",
			 secs, microsecs);
		elog(DEBUG1,
			 "More Information: "
			 "batch_size: %d, "
			 "yb_decode: %" PRIu64 " us, "
			 "reorder buffer: %" PRIu64 " us, "
			 "socket: %" PRIu64 " us.",
			 (cached_records) ? cached_records->row_count : 0,
			 YbWalSndTotalTimeInYBDecodeMicros,
			 YbWalSndTotalTimeInReorderBufferMicros,
			 YbWalSndTotalTimeInSendingMicros);
	}

	/* We no longer need the earlier record batch. */
	if (cached_records)
		MemoryContextReset(cached_records_context);

	/*
	 * Sleep between poll iterations to avoid busy-waiting. Needed for the
	 * push model (walsender) and the notifications poller background worker
	 * which continuously poll for new records. In the pull model (SQL
	 * function API), the caller is inside its own SQL transaction, so we
	 * skip the sleep and fetch without delay until no more records are
	 * available.
	 */
	if (!IsTransactionOrTransactionBlock())
	{
		/* Don't track idle sleep time */
		pgstat_report_wait_start(WAIT_EVENT_YB_IDLE_SLEEP);

		if (last_getconsistentchanges_response_empty)
		{
			elog(DEBUG4, "YBCReadRecord: Sleeping for %d ms due to empty response.",
				 yb_walsender_poll_sleep_duration_empty_ms);
			pg_usleep(1000L * yb_walsender_poll_sleep_duration_empty_ms);
		}
		else
		{
			elog(DEBUG4,
				 "YBCReadRecord: Sleeping for %d ms as the last "
				 "response was non-empty.",
				 yb_walsender_poll_sleep_duration_nonempty_ms);
			pg_usleep(1000L * yb_walsender_poll_sleep_duration_nonempty_ms);
		}

		pgstat_report_wait_end();
	}

	elog(DEBUG5, "YBCReadRecord: Fetching a fresh batch of changes.");
}

static void
TrackUnackedTransaction(YbVirtualWalRecord *record)
{
	MemoryContext caller_context;

	caller_context = CurrentMemoryContext;
	MemoryContextSwitchTo(unacked_txn_list_context);

	switch (record->action)
	{
		case YB_PG_ROW_MESSAGE_ACTION_BEGIN:
			{
				last_txn_begin_lsn = record->lsn;
				break;
			}

		case YB_PG_ROW_MESSAGE_ACTION_COMMIT:
			{
				YBUnackedTransactionInfo *transaction =
					palloc(sizeof(YBUnackedTransactionInfo));

				transaction->xid = record->xid;
				Assert(last_txn_begin_lsn != InvalidXLogRecPtr);
				transaction->begin_lsn = last_txn_begin_lsn;
				transaction->commit_lsn = record->lsn;
				transaction->skipped = false;

				unacked_transactions = lappend(unacked_transactions, transaction);
				break;
			}

			/* Not of interest here. */
		case YB_PG_ROW_MESSAGE_ACTION_UNKNOWN:
			yb_switch_fallthrough();
		case YB_PG_ROW_MESSAGE_ACTION_DDL:
			yb_switch_fallthrough();
		case YB_PG_ROW_MESSAGE_ACTION_PUBLICATION_REFRESH:
			yb_switch_fallthrough();
		case YB_PG_ROW_MESSAGE_ACTION_INSERT:
			yb_switch_fallthrough();
		case YB_PG_ROW_MESSAGE_ACTION_UPDATE:
			yb_switch_fallthrough();
		case YB_PG_ROW_MESSAGE_ACTION_DELETE:
			break;
	}

	MemoryContextSwitchTo(caller_context);
}

/* Copy the aborted subtxn sets of a batch, which is freed before the next one. */
static void
AddAbortedSubtxnSets(YbcPgChangeRecordBatch *batch)
{
	MemoryContext caller_context;
	int			size;

	if (!batch)
		return;

	caller_context = MemoryContextSwitchTo(aborted_subtxn_sets_context);
	for (int i = 0; i < batch->aborted_subtxn_sets_count; i++)
	{
		YbcPgAbortedSubtxnSet *batch_entry = &batch->aborted_subtxn_sets[i];
		YbcPgAbortedSubtxnSet *entry;

		if (YBCGetAbortedSubtxnSet(batch_entry->docdb_txn_id, &size))
			continue;

		entry = palloc(sizeof(YbcPgAbortedSubtxnSet));
		*entry = *batch_entry;
		entry->set = palloc(sizeof(uint32_t) * batch_entry->set_size);
		memcpy(entry->set, batch_entry->set,
			   sizeof(uint32_t) * batch_entry->set_size);
		aborted_subtxn_sets = lappend(aborted_subtxn_sets, entry);
	}
	MemoryContextSwitchTo(caller_context);
}

/* Drop the aborted subtxn sets of the transactions committed by a decoded COMMIT. */
void
YBCDropAbortedSubtxnSets(uint64_t commit_time_ht)
{
	ListCell   *lc;

	foreach(lc, aborted_subtxn_sets)
	{
		YbcPgAbortedSubtxnSet *entry = (YbcPgAbortedSubtxnSet *) lfirst(lc);

		if (entry->commit_time_ht <= commit_time_ht)
		{
			aborted_subtxn_sets = foreach_delete_current(aborted_subtxn_sets, lc);
			pfree(entry->set);
			pfree(entry);
		}
	}
}

/* Get the aborted subtxn set of a DocDB transaction being decoded. */
const uint32_t *
YBCGetAbortedSubtxnSet(const char *docdb_txn_id, int *size)
{
	ListCell   *lc;

	foreach(lc, aborted_subtxn_sets)
	{
		YbcPgAbortedSubtxnSet *entry = (YbcPgAbortedSubtxnSet *) lfirst(lc);

		if (strcmp(entry->docdb_txn_id, docdb_txn_id) == 0)
		{
			*size = entry->set_size;
			return entry->set;
		}
	}

	*size = 0;
	return NULL;
}

/*
 * Remember the commit_lsn of the last transaction that the decoder filtered
 * out. This will be acked to the Virtual WAL before the next
 * GetConsistentChanges call.
 */
void
YBCTrackFilteredTransaction(XLogRecPtr commit_lsn)
{
	last_filtered_commit_lsn = commit_lsn;
}

/*
 * Mark a streamed transaction that the client never receives: one the output
 * plugin skipped as empty, such as one that changed only unpublished tables of
 * a colocated tablet, or one with no changes to decode. The client never
 * acknowledges it.
 */
void
YBCTrackSkippedTransaction(TransactionId xid)
{
	for (int i = list_length(unacked_transactions) - 1; i >= 0; i--)
	{
		YBUnackedTransactionInfo *txn = list_nth(unacked_transactions, i);

		if (txn->xid == xid)
		{
			txn->skipped = true;
			return;
		}
	}

	/*
	 * Only a client that acknowledged an LSN it hadn't received yet can have
	 * removed it.
	 */
	elog(DEBUG1, "Skipped transaction %u is no longer unacknowledged", xid);
}

/*
 * Tracks the changes that the table reader dropped, to tables outside of the
 * publication, as a transaction that the client does not get. It is acked once
 * the client has acked the transactions before it. Without this a slot whose
 * tables are quiet would stay behind in a busy database: it would keep the
 * changes to every table, until it is invalidated.
 *
 * Each ack writes to cdc_state, so not for every batch.
 *
 * Called when every record that the reader has returned is tracked.
 */
static void
TrackChangesDroppedByTableReader(void)
{
	const XLogRecPtr dropped_up_to = YbTableReaderDroppedUpTo();
	const TimestampTz now = GetCurrentTimestamp();
	YBUnackedTransactionInfo *last_txn = NULL;
	YBUnackedTransactionInfo *dropped;
	MemoryContext caller_context;

	if (dropped_up_to <= last_dropped_changes_lsn ||
		!TimestampDifferenceExceeds(last_dropped_changes_tracked_time, now,
									DROPPED_CHANGES_ACK_INTERVAL_MS))
		return;

	last_dropped_changes_tracked_time = now;
	last_dropped_changes_lsn = dropped_up_to;

	if (unacked_transactions != NIL)
		last_txn = llast(unacked_transactions);
	if (last_txn && last_txn->commit_lsn >= dropped_up_to)
		return;
	if (last_txn && !TransactionIdIsValid(last_txn->xid))
	{
		last_txn->commit_lsn = dropped_up_to;
		return;
	}

	caller_context = MemoryContextSwitchTo(unacked_txn_list_context);
	dropped = palloc(sizeof(YBUnackedTransactionInfo));
	dropped->xid = InvalidTransactionId;
	dropped->begin_lsn = dropped_up_to;
	dropped->commit_lsn = dropped_up_to;
	dropped->skipped = true;
	unacked_transactions = lappend(unacked_transactions, dropped);
	MemoryContextSwitchTo(caller_context);
}

/*
 * Acknowledge the transactions dropped by the decoder since the last
 * GetConsistentChanges call, and the skipped transactions whose preceding
 * transactions are all acknowledged. Otherwise a skipped transaction is
 * acknowledged only by the client's acknowledgement of a later one.
 */
static void
AckFilteredOrSkippedTransactions(void)
{
	XLogRecPtr	slot_confirmed_flush;
	XLogRecPtr	confirmed_flush;
	XLogRecPtr	skipped_commit_lsn = InvalidXLogRecPtr;
	XLogRecPtr	restart_lsn;
	ListCell   *lc;

	SpinLockAcquire(&MyReplicationSlot->mutex);
	slot_confirmed_flush = MyReplicationSlot->data.confirmed_flush;
	SpinLockRelease(&MyReplicationSlot->mutex);

	confirmed_flush = slot_confirmed_flush;
	if (last_filtered_commit_lsn > confirmed_flush)
	{
		elog(DEBUG1,
			 "Acking transactions filtered by the decoder upto commit_lsn "
			 UINT64_FORMAT,
			 last_filtered_commit_lsn);
		confirmed_flush = last_filtered_commit_lsn;
	}
	last_filtered_commit_lsn = InvalidXLogRecPtr;

	foreach(lc, unacked_transactions)
	{
		YBUnackedTransactionInfo *txn = (YBUnackedTransactionInfo *) lfirst(lc);

		if (txn->commit_lsn <= confirmed_flush)
			continue;
		if (!txn->skipped)
			break;
		skipped_commit_lsn = txn->commit_lsn;
		confirmed_flush = skipped_commit_lsn;
	}

	if (skipped_commit_lsn != InvalidXLogRecPtr)
		elog(DEBUG1,
			 "Acking transactions the client never received upto commit_lsn "
			 UINT64_FORMAT,
			 skipped_commit_lsn);

	if (confirmed_flush == slot_confirmed_flush)
		return;

	restart_lsn = YBCCalculatePersistAndGetRestartLSN(confirmed_flush);

	SpinLockAcquire(&MyReplicationSlot->mutex);
	MyReplicationSlot->data.confirmed_flush = confirmed_flush;
	if (restart_lsn != InvalidXLogRecPtr)
		MyReplicationSlot->data.restart_lsn = restart_lsn;
	SpinLockRelease(&MyReplicationSlot->mutex);
}

/*
 * Whether the next YBCReadRecord returns a record that is already in hand,
 * without fetching a batch from the source.
 */
bool
YBCHasCachedRecord(void)
{
	return cached_records != NULL &&
		cached_records_last_sent_row_idx < cached_records->row_count;
}

XLogRecPtr
YBCGetFlushRecPtr(void)
{
	/*
	 * The FlushRecPtr is used by the walsender to save CPU cycles when there is
	 * no more WAL data to stream. It is compared against the LSN of the last
	 * record streamed to the client. If the walsender has sent all the data
	 * i.e. sentPtr >= flushRecPtr, walsender sleeps on a condition variable and
	 * is awakened by the PG WAL when there is more data to be streamed.
	 *
	 * This mechanism is not applicable to YSQL yet as DocDB does not provide a
	 * mechanism to check if there are more WAL entries to stream. So we always
	 * return UINT64_MAX from here so that the walsender always thinks that
	 * there is more data to be streamed and we continue to poll records from
	 * CDC service.
	 */
	return PG_UINT64_MAX;
}

XLogRecPtr
YBCCalculatePersistAndGetRestartLSN(XLogRecPtr confirmed_flush)
{
	XLogRecPtr	restart_lsn_hint = CalculateRestartLSN(confirmed_flush);
	YbcPgXLogRecPtr restart_lsn = InvalidXLogRecPtr;

	/* There was nothing to ack, so we can return early. */
	if (restart_lsn_hint == InvalidXLogRecPtr)
	{
		elog(DEBUG4,
			 "No unacked transaction were found, skipping the "
			 "persistence of confirmed_flush and restart_lsn_hint");
		return restart_lsn_hint;
	}

	elog(DEBUG1, "Updating confirmed_flush to " UINT64_FORMAT " and restart_lsn_hint to " UINT64_FORMAT,
		 confirmed_flush, restart_lsn_hint);

	/*
	 * Without a virtual WAL, the CDC service does not adjust the hint to a
	 * record boundary: a HYBRID_TIME LSN is a commit time, so a restarted
	 * walsender reads the table from it. The slot only moves forward, so what
	 * is returned is later than the hint if the slot was acked further before.
	 */
	YBCUpdateAndPersistLSN(MyReplicationSlot->data.yb_stream_id,
						   restart_lsn_hint, confirmed_flush, use_table_reader,
						   &restart_lsn);

	elog(DEBUG1, "The restart_lsn calculated by the virtual wal is %" PRIu64,
		 restart_lsn);

	CleanupAckedTransactions(confirmed_flush);
	return restart_lsn;
}

static XLogRecPtr
CalculateRestartLSN(XLogRecPtr confirmed_flush)
{
	XLogRecPtr	restart_lsn = InvalidXLogRecPtr;
	ListCell   *lc;
	YBUnackedTransactionInfo *txn;
	int			numunacked = list_length(unacked_transactions);

	if (numunacked == 0)
		return InvalidXLogRecPtr;

	elog(DEBUG1,
		 "The number of unacked transactions in the virtual wal client is %d",
		 numunacked);

	foreach(lc, unacked_transactions)
	{
		txn = (YBUnackedTransactionInfo *) lfirst(lc);

		/*
		 * The previous transaction was fully flushed by the client but this
		 * transaction hasn't been flushed or flushed partially. So if we were
		 * to restart at this point, streaming should start from the begin of
		 * this transaction which is logically equivalent to the end of the last
		 * transaction.
		 *
		 * Example: 3 unacked transactions with begin and commit lsn as follows
		 * T1: [3, 5]
		 * T2: [7, 10]
		 * T3: [11, 14]
		 * Suppose confirmed_flush = 8, then:
		 * The restart lsn could be 6 or 7 in this case. We choose 6 here as
		 * the commit_lsn(T1) + 1.
		 */
		if (confirmed_flush < txn->commit_lsn)
			break;

		/*
		 * The client has fully flushed this transaction. If there were to
		 * be any restart at this point, the streaming should start from the
		 * next unacked transaction onwards (if it exists).
		 *
		 * There are two cases here:
		 * 1. There are more transactions in the unacked_transactions list after
		 * this one: the next iteration of this 'for' loop will handle this
		 * case.
		 * 2. This is the last unacked transaction: The assignment of
		 * restart_lsn below handles this case.
		 */
		restart_lsn = txn->commit_lsn + 1;
	}

	return restart_lsn;
}

/*
 * Delete all transactions which have been fully flushed by the client and will
 * not be streamed again.
 */
static void
CleanupAckedTransactions(XLogRecPtr confirmed_flush)
{
	ListCell   *cell;
	YBUnackedTransactionInfo *txn;

	foreach(cell, unacked_transactions)
	{
		txn = (YBUnackedTransactionInfo *) lfirst(cell);

		if (txn->commit_lsn <= confirmed_flush)
		{
			unacked_transactions =
				foreach_delete_current(unacked_transactions, cell);
			pfree(txn);
		}
		else
			break;
	}
}

/*
 * Get the table Oids for the list of tables provided as arguments. It is the
 * responsibility of the caller to free the array of Oid values returned from
 * this function.
 */
static Oid *
YBCGetTableOids(List *tables)
{
	Oid		   *table_oids;

	table_oids = palloc(sizeof(Oid) * list_length(tables));
	ListCell   *lc;
	size_t		table_idx = 0;

	foreach(lc, tables)
		table_oids[table_idx++] = lfirst_oid(lc);

	return table_oids;
}

static void
YBCRefreshReplicaIdentities(Oid *table_oids, int num_tables)
{
	YbcReplicationSlotDescriptor *yb_replication_slot;
	int			replica_identity_idx = 0;

	YBCGetReplicationSlot(MyReplicationSlot->data.name.data,
						  &yb_replication_slot, /* if_exists */ false);

	/* Populate the replica identities for new tables in MyReplicationSlot. */
	for (replica_identity_idx = 0;
		 replica_identity_idx <
		 yb_replication_slot->replica_identities_count;
		 replica_identity_idx++)
	{
		YbcPgReplicaIdentityDescriptor *desc;
		YbcPgReplicaIdentityDescriptor *value;

		desc =
			&yb_replication_slot->replica_identities[replica_identity_idx];

		value =
			hash_search(MyReplicationSlot->data.yb_replica_identities,
						&desc->table_oid, HASH_ENTER, NULL);
		value->table_oid = desc->table_oid;
		value->identity_type = desc->identity_type;
	}

	/*
	 * Throw an error if the plugin being used is pgoutput and a table has been
	 * added to the publication with YB specific replica identity (CHANGE).
	 */
	ValidateReplicaIdentities(table_oids, num_tables);
}

void
ValidateAndExtractHashRange(const char *hash_range_str, uint32_t *hash_range)
{
	/* Check for non-numeric characters */
	if (strspn(hash_range_str, "0123456789") != strlen(hash_range_str))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("invalid value for hash_range")));

	unsigned long parsed_range;
	char	   *endptr;

	errno = 0;
	parsed_range = strtoul(hash_range_str, &endptr, 10);
	if (errno != 0 || *endptr != '\0')
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("invalid value for hash_range")));

	if (parsed_range > (PG_UINT16_MAX + 1))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("hash_range out of bound")));

	*hash_range = (uint32_t) parsed_range;
}

/*
 * For slots with hash range constraints, extract the start & end hash range to
 * poll on a subset of tablets for a table. The 'hash_range' option (if present)
 * will be removed from the options list as the same list is used by output plugins
 * for option validations.
 */
void
YBCGetTableHashRange(List **options)
{
	bool		hash_range_option_given = false;
	ListCell   *lc;
	List	   *option_values = NIL;
	DefElem    *hash_range_option = NULL;

	foreach(lc, *options)
	{
		DefElem    *defel = (DefElem *) lfirst(lc);

		Assert(defel->arg == NULL || IsA(defel->arg, String));

		if (strcmp(defel->defname, "hash_range") == 0)
		{
			if (!yb_enable_consistent_replication_from_hash_range)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("hash_range option is unavailable"),
						 errdetail("hash_range option can be used after "
								   "yb_enable_consistent_replication_"
								   "from_hash_range is set to true on "
								   "all nodes.")));

			if (hash_range_option_given)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant options")));
			hash_range_option_given = true;

			elog(DEBUG2, "Value for hash_range option: %s", strVal(defel->arg));
			if (!SplitIdentifierString(strVal(defel->arg), ',', &option_values))
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_NAME),
						 errmsg("invalid syntax for hash ranges")));

			if (list_length(option_values) != 2)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("hash_range option must only contain start range & end range")));

			uint32_t	extracted_start_range;

			ValidateAndExtractHashRange((char *) linitial(option_values),
										&extracted_start_range);
			uint32_t	extracted_end_range;

			ValidateAndExtractHashRange((char *) llast(option_values),
										&extracted_end_range);

			if (extracted_start_range == extracted_end_range)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("start hash range & end hash range must be different")));

			slot_hash_range = (YbcReplicationSlotHashRange *)
				palloc(sizeof(YbcReplicationSlotHashRange));
			slot_hash_range->start_range = extracted_start_range;
			slot_hash_range->end_range = extracted_end_range;

			elog(INFO, "start_range: %d, end_range: %d",
				 slot_hash_range->start_range, slot_hash_range->end_range);
			hash_range_option = defel;
		}
	}

	if (hash_range_option != NULL)
		*options = list_delete_ptr(*options, hash_range_option);

	if (option_values != NIL)
		list_free(option_values);
}

/*
 * pgoutput cannot decode a change written with replica identity CHANGE.
 */
void
YbCheckReplicaIdentityForPlugin(Oid table_oid, char identity)
{
	if (identity == YBC_YB_REPLICA_IDENTITY_CHANGE &&
		strcmp(MyReplicationSlot->data.plugin.data, PG_OUTPUT_PLUGIN) == 0)
		ereport(ERROR,
				(errmsg("replica identity CHANGE (for table: %u) is not supported for output "
						"plugin pgoutput", table_oid),
				 errhint("Consider using output plugin yboutput instead. ")));
}

/*
 * This function validates that none of the tables passed to it have replica
 * identity CHANGE when we are using pgoutput plugin.
 */
static void
ValidateReplicaIdentities(Oid *table_oids, int num_tables)
{
	if (strcmp(MyReplicationSlot->data.plugin.data, PG_OUTPUT_PLUGIN) != 0)
		return;

	for (int i = 0; i < num_tables; i++)
		YbCheckReplicaIdentityForPlugin(table_oids[i],
										YBCGetReplicaIdentityForRelation(table_oids[i]));
}

void
YbVirtualWalAddTrafficSent(Size bytes)
{
	if (use_table_reader)
		slot_stats_traffic_sent += bytes;
}

XLogRecPtr
YbVirtualWalCaughtUpLsn(void)
{
	return use_table_reader ? caught_up_lsn : InvalidXLogRecPtr;
}

/*
 * Raises the statistics that this node has of the slot to those kept with the
 * slot, which are from its walsenders on any node. The node has what earlier
 * walsenders of the slot counted on it, or nothing.
 */
static void
SeedSlotPgStats(const char *stored)
{
	PgStat_StatReplSlotEntry stored_stats;
	PgStat_StatReplSlotEntry delta = {0};
	PgStat_StatReplSlotEntry *local;

	if (MyReplicationSlot == NULL || !YbParseReplSlotStats(stored, &stored_stats))
		return;

	pgstat_clear_snapshot();
	local = pgstat_fetch_replslot(slot_stats_slot_name);
#define SEED(fld) \
	delta.fld = Max(stored_stats.fld - (local ? local->fld : 0), 0)
	SEED(spill_txns);
	SEED(spill_count);
	SEED(spill_bytes);
	SEED(stream_txns);
	SEED(stream_count);
	SEED(stream_bytes);
	SEED(mem_exceeded_count);
	SEED(total_txns);
	SEED(total_bytes);
#undef SEED
	pgstat_report_replslot(MyReplicationSlot, &delta);
}

/*
 * Moves the slot to the commit time that the reader reads from next, as if the
 * client had confirmed everything below it. Called only when that is so: the
 * reader has returned every change below that time, all of them were sent, and
 * the client has confirmed them. The slot of a database without writes would
 * otherwise stay at its last transaction: its lag would grow as if its client
 * were behind, and it would retain what it will never read.
 */
static void
AdvanceCaughtUpSlot(XLogRecPtr next_commit_time)
{
	XLogRecPtr	confirmed_flush = next_commit_time - 1;
	XLogRecPtr	slot_confirmed_flush;
	YbcPgXLogRecPtr restart_lsn = InvalidXLogRecPtr;

	SpinLockAcquire(&MyReplicationSlot->mutex);
	slot_confirmed_flush = MyReplicationSlot->data.confirmed_flush;
	SpinLockRelease(&MyReplicationSlot->mutex);

	if (confirmed_flush <= slot_confirmed_flush)
		return;

	YBCUpdateAndPersistLSN(MyReplicationSlot->data.yb_stream_id,
						   next_commit_time /* restart_lsn_hint */ ,
						   confirmed_flush, true /* table_based */ ,
						   &restart_lsn);

	SpinLockAcquire(&MyReplicationSlot->mutex);
	MyReplicationSlot->data.confirmed_flush = confirmed_flush;
	if (restart_lsn != InvalidXLogRecPtr)
		MyReplicationSlot->data.restart_lsn = restart_lsn;
	SpinLockRelease(&MyReplicationSlot->mutex);
}

/*
 * Reports the statistics of the slot to the tserver, when
 * yb_cdc_table_slot_stats_report_interval_ms has passed since the last report,
 * and always when exiting. Otherwise called between batches, when every
 * record read has been given to the decoder.
 */
static void
ReportSlotStats(bool exiting)
{
	TimestampTz now = GetCurrentTimestamp();
	XLogRecPtr	last_sent_lsn = slot_stats_last_sent_lsn;
	uint64_t	change_event_count = slot_stats_change_event_count;
	uint64_t	traffic_sent = slot_stats_traffic_sent;
	YbcStatus	status;
	char	   *pg_stats = NULL;
	char	   *stored_pg_stats = NULL;

	/* Nothing to report for a reader that never started. */
	if (slot_stats_stream_id[0] == '\0')
		return;

	if (!exiting && slot_stats_last_report_time != 0 &&
		!TimestampDifferenceExceeds(slot_stats_last_report_time, now,
									yb_cdc_table_slot_stats_report_interval_ms))
		return;
	slot_stats_last_report_time = now;

	/*
	 * With the last batch empty and no change of the publications pending,
	 * the client has been sent everything below the commit time that the
	 * reader reads from next.
	 */
	if (!exiting && last_getconsistentchanges_response_empty &&
		!needs_publication_table_list_refresh &&
		!explicit_alter_publication_detected &&
		YbTableReaderNextCommitTime() > last_sent_lsn + 1)
	{
		last_sent_lsn = slot_stats_last_sent_lsn = YbTableReaderNextCommitTime() - 1;
		if (unacked_transactions == NIL)
		{
			AdvanceCaughtUpSlot(last_sent_lsn + 1);
			caught_up_lsn = last_sent_lsn + 1;
		}
	}

	/*
	 * The node's statistics of the slot, once they include what is kept with
	 * the slot. Not from a walsender that fails before it has that: it would
	 * replace it with less.
	 */
	if (slot_stats_have_totals)
	{
		PgStat_StatReplSlotEntry *local;

		pgstat_clear_snapshot();
		local = pgstat_fetch_replslot(slot_stats_slot_name);
		if (local)
			pg_stats = YbFormatReplSlotStats(local);
	}

	status = YBCPgReportCdcTableSlotStats(slot_stats_stream_id, last_sent_lsn,
										  slot_stats_have_totals,
										  &change_event_count, &traffic_sent,
										  MyProcPid, exiting, pg_stats,
										  &stored_pg_stats);
	if (pg_stats)
		pfree(pg_stats);
	if (status)
	{
		/* The metrics of the slot go stale until a report succeeds. */
		HandleYBStatusAtErrorLevel(status, LOG);
	}
	else if (!slot_stats_have_totals)
	{
		slot_stats_change_event_count += change_event_count;
		slot_stats_traffic_sent += traffic_sent;
		slot_stats_have_totals = true;
		SeedSlotPgStats(stored_pg_stats);
	}

	if (exiting)
		slot_stats_stream_id[0] = '\0';
}
