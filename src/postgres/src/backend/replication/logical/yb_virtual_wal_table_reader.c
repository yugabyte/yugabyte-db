/*--------------------------------------------------------------------------------------------------
 *
 * yb_virtual_wal_table_reader.c
 *        Reads the change stream of a replication slot from public.pg_yb_cdc_changes instead of the
 *        CDC service.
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
 *        src/postgres/src/backend/replication/logical/yb_virtual_wal_table_reader.c
 *
 * The table is written by the CDC table poller of the tservers (see CdcTableOutputClient). This
 * file only reads it. Of its columns the reader uses:
 *
 *   commit_time         bigint   commit hybrid time of the transaction
 *   record_time         bigint   hybrid time of the record's write
 *   write_id            bigint   position of the write within its transaction
 *   transaction_id      uuid     nil for a single shard transaction
 *   relfilenode         oid      only to order rows, which tells apart the old and
 *                                new DocDB tables of a rewrite
 *   table_oid           oid      the OID of the changed table, which a rewrite keeps
 *   row_ybctid          bytea    only to order rows
 *   op                  char(1)  'I', 'U' or 'D'
 *   before, after       bytea    a serialized CdcTableImagePB, or NULL
 *   aborted_subtxns     bytea    the subtransactions of the transaction rolled
 *                                back to a savepoint, as little endian uint32s
 *                                of a SubtxnSetPB, or NULL
 *
 * An image has an entry per column, by attribute number, with the type OID of the column (0 for a
 * type that has none, which is looked up in the relation) and the column's QLValuePB, absent for a
 * NULL. These are the values that the CDC service sends a walsender, so they are converted by
 * the decoder the way those are.
 *
 * Rows are read in (commit_time, record_time, write_id, transaction_id, relfilenode, row_ybctid)
 * order. Like the CDC service does for a HYBRID_TIME slot, all rows with one commit_time are
 * streamed as one transaction whatever their transaction_id, and the LSN of every record of it is
 * that commit_time.
 *
 * The pollers write the rows of different tablets at different times, so a row can show up after
 * rows with a later commit_time, and a row that shows up after its commit_time has been read is
 * never streamed. So only commit times below the stream's safe time are read: every change that
 * commits before it is in the table. Each poller publishes the safe time of its tablet once its
 * changes are written, and the master keeps the minimum over the polled tablets of the database,
 * its CDC safe time (YBCPgGetCdcSafeTime). The safe time is fetched before the snapshot of a query
 * is taken, so that the query sees the rows that the safe time covers.
 *
 * A transaction that mixes DDL and DML is decoded as the virtual WAL decodes it with
 * yb_enable_replication_slot_transactional_ddl, which the walsender requires: each DML record
 * carries its record time and DocDB transaction id, so the decoder reads the catalog as of the
 * record, through the transaction's intents on the sys catalog tablet, which its poller retains
 * until the slot confirms the transaction. The catalog rows of a commit group become DDL and
 * publication refresh records at their position in the group.
 *
 * The table is hash partitioned on bucket_id, and the pollers write it with raw DocDB operations
 * that do not maintain a secondary index, so the primary key is the only fast access path. A query
 * reads a window of commit times with every bucket listed, so that it seeks to the range in each
 * bucket, and sorts only that window. Nothing here deletes rows. A row that does not fit this
 * layout stops the walsender with an error on every retry.
 *
 *--------------------------------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "access/transam.h"
#include "access/xact.h"
#include "catalog/pg_attribute.h"
#include "catalog/pg_class.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_publication.h"
#include "catalog/pg_publication_rel.h"
#include "catalog/yb_type.h"
#include "executor/spi.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "pg_yb_utils.h"
#include "replication/slot.h"
#include "replication/yb_virtual_wal_client.h"
#include "replication/yb_virtual_wal_table_reader.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/relcache.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"
#include "yb/yql/pggate/util/ybc_guc.h"
#include "yb/yql/pggate/ybc_pggate.h"

/*
 * Most rows read by one query. A commit group is never split across two
 * queries. yb_test_cdc_table_reader_batch_rows overrides it, so that a test can
 * fill a batch with a few rows.
 */
#define YB_TABLE_READER_BATCH_ROWS 100000

/*
 * The pollers hash the ybctid of a row into this many buckets, the hash column
 * of the table's key. Listing them all lets a query seek to a commit_time range
 * in every bucket through the primary key, instead of scanning the table. Must
 * not be less than kCdcTableNumBuckets in cdc_table_columns.h: the rows of the
 * other buckets would be lost without an error.
 */
#define YB_TABLE_READER_NUM_BUCKETS 256

/*
 * A query reads the commit times in a window of this many microseconds of
 * physical time. The window grows while a query returns few rows and shrinks
 * while it returns many, to keep the sort of one query cheap.
 */
#define YB_TABLE_READER_INITIAL_WINDOW_MICROS 100000
#define YB_TABLE_READER_MIN_WINDOW_MICROS 10000
#define YB_TABLE_READER_MAX_WINDOW_MICROS 1000000
#define YB_TABLE_READER_MAX_TARGET_ROWS 20000
#define YB_TABLE_READER_MIN_TARGET_ROWS 1000

/*
 * The least work_mem of the reader's queries, in kilobytes. The default of 4 MB
 * is less than a sort of the target number of small rows takes.
 */
#define YB_TABLE_READER_MIN_WORK_MEM_KB (32 * 1024)

/*
 * What a row takes in the sort besides the columns that the query returns: the
 * other sort keys and the sort's own bookkeeping.
 */
#define YB_TABLE_READER_SORT_ROW_OVERHEAD 128

/*
 * How long one call of YbTableReaderGetChanges reads on, in milliseconds,
 * while it finds nothing to return.
 */
#define YB_TABLE_READER_MAX_SKIP_MS 1000

#define YB_HYBRID_TIME_LOGICAL_BITS 12

/*
 * The transaction id is read as the text form of DocDB's TransactionId, NULL
 * for a single shard write. It has no alias, so the ORDER BY still sorts by
 * the uuid column.
 *
 * write_id is here only for the sort, which compares it for the rows of one
 * transaction. Ahead of the columns of variable length its offset in a row is
 * fixed. As a column that only the ORDER BY names it would come after them, and
 * every comparison would walk the row to it.
 */
#define YB_TABLE_READER_SELECT \
	"SELECT commit_time, record_time, write_id, table_oid, op::\"char\", " \
	"before, after, " \
	"NULLIF(transaction_id, '00000000-0000-0000-0000-000000000000')::text, " \
	"aborted_subtxns FROM public.pg_yb_cdc_changes "

#define YB_TABLE_READER_ORDER_BY \
	"ORDER BY commit_time, record_time, write_id, transaction_id, relfilenode, " \
	"row_ybctid"

/*
 * Output columns of YB_TABLE_READER_SELECT. Only before and after can be null:
 * the pollers write op with every row, and the others are key columns.
 */
#define YB_COL_COMMIT_TIME 1
#define YB_COL_RECORD_TIME 2
#define YB_COL_WRITE_ID 3
#define YB_COL_TABLE_OID 4
#define YB_COL_OP 5
#define YB_COL_BEFORE 6
#define YB_COL_AFTER 7
#define YB_COL_TRANSACTION_ID 8
#define YB_COL_ABORTED_SUBTXNS 9

static bool yb_reader_active = false;

static Oid *yb_reader_table_oids = NULL;
static int	yb_reader_num_tables = 0;
/*
 * table OID -> replica identity as of the pinned catalog, which a catalog
 * refresh empties. See YbTableReaderReplicaIdentity.
 */
typedef struct YbReaderReplicaIdentity
{
	Oid			table_oid;
	char		identity;
} YbReaderReplicaIdentity;
static HTAB *yb_reader_replica_identities = NULL;
/* Where the table list lives, which a catalog refresh replaces. */
static MemoryContext yb_reader_context = NULL;

/*
 * The table list from before the last catalog refresh is kept, since the
 * commit group at the refresh can have changes of tables that are in only one
 * of the two lists. The decoder decides on each of them with the catalog as of
 * the change.
 */
static Oid *yb_reader_prev_table_oids = NULL;
static int	yb_reader_prev_num_tables = 0;

/*
 * As the CDC service does for the virtual WAL, a batch stops before a commit
 * group with a change to the catalog tables that a publication depends on, and
 * the caller refreshes the catalog and the table list before the next batch.
 * The pin, yb_reader_catalog_refreshed_to, is the commit time that the reader
 * looks up the catalog as of. It moves at a refresh, and with the stream as long
 * as no such change is read, see YbMovePinToPosition.
 */
static bool yb_reader_needs_catalog_refresh = false;
static uint64 yb_reader_catalog_change_time = 0;
static uint64 yb_reader_catalog_refreshed_to = 0;

/* The next query starts at the first commit group with at least this commit_time. */
static uint64 yb_reader_next_commit_time = 0;

/* See YbTableReaderDroppedUpTo. */
static uint64 yb_reader_dropped_up_to = 0;

static TransactionId yb_reader_next_xid = FirstNormalTransactionId;

/* The current window of commit times, in microseconds of physical time. */
static uint64 yb_reader_window_micros = YB_TABLE_READER_INITIAL_WINDOW_MICROS;

/* When the current YbTableReaderGetChanges began. */
static TimestampTz yb_reader_call_start = 0;

static int	yb_reader_batch_rows = YB_TABLE_READER_BATCH_ROWS;

/* Queries over a window of commit times, with $1 and $2 as its bounds. */
static char *yb_reader_window_query = NULL;
static char *yb_reader_group_query = NULL;
/* Returns a row if the window has any. */
static char *yb_reader_any_query = NULL;

/* Their plans, prepared at the first use. */
static SPIPlanPtr yb_reader_window_plan = NULL;
static SPIPlanPtr yb_reader_group_plan = NULL;
static SPIPlanPtr yb_reader_any_plan = NULL;

/*
 * The values that the columns of the last batch point into, see
 * YBCPgNewCdcTableValues. Outside of the batch's context, so that the next
 * batch reuses their memory.
 */
static void *yb_reader_values = NULL;

void
YbTableReaderInit(const Oid *table_oids, int num_tables,
				  XLogRecPtr resume_commit_time)
{
	StringInfoData buckets;

	yb_reader_context = CurrentMemoryContext;
	yb_reader_prev_table_oids = NULL;
	yb_reader_prev_num_tables = 0;

	/*
	 * The caller pins the catalog just before the resume point, so that a
	 * commit group at the resume point with a change to the catalog makes the
	 * reader refresh at it, with the table list from before it kept for the
	 * group (YbIsGroupTable).
	 */
	Assert(resume_commit_time > 0);
	yb_reader_catalog_change_time = resume_commit_time - 1;
	YbTableReaderSetTables(table_oids, num_tables);

	yb_reader_next_commit_time = resume_commit_time;
	yb_reader_dropped_up_to = 0;
	yb_reader_next_xid = FirstNormalTransactionId;
	yb_reader_window_micros = YB_TABLE_READER_INITIAL_WINDOW_MICROS;
	yb_reader_batch_rows = yb_test_cdc_table_reader_batch_rows > 0 ?
		yb_test_cdc_table_reader_batch_rows : YB_TABLE_READER_BATCH_ROWS;

	initStringInfo(&buckets);
	for (int i = 0; i < YB_TABLE_READER_NUM_BUCKETS; i++)
		appendStringInfo(&buckets, "%s%d", i > 0 ? "," : "", i);
	yb_reader_group_query =
		psprintf(YB_TABLE_READER_SELECT "WHERE bucket_id IN (%s) "
				 "AND commit_time >= $1 AND commit_time < $2 "
				 YB_TABLE_READER_ORDER_BY, buckets.data);
	yb_reader_window_query =
		psprintf("%s LIMIT %d", yb_reader_group_query, yb_reader_batch_rows);
	yb_reader_any_query =
		psprintf("SELECT 1 FROM public.pg_yb_cdc_changes WHERE bucket_id IN (%s) "
				 "AND commit_time >= $1 AND commit_time < $2 LIMIT 1",
				 buckets.data);
	pfree(buckets.data);
	yb_reader_active = true;
}

void
YbTableReaderSetTables(const Oid *table_oids, int num_tables)
{
	MemoryContext old_context = MemoryContextSwitchTo(yb_reader_context);

	if (yb_reader_prev_table_oids)
		pfree(yb_reader_prev_table_oids);
	yb_reader_prev_table_oids = yb_reader_table_oids;
	yb_reader_prev_num_tables = yb_reader_num_tables;
	yb_reader_num_tables = num_tables;
	yb_reader_table_oids = palloc(sizeof(Oid) * Max(num_tables, 1));
	memcpy(yb_reader_table_oids, table_oids, sizeof(Oid) * num_tables);
	qsort(yb_reader_table_oids, num_tables, sizeof(Oid), oid_cmp);
	MemoryContextSwitchTo(old_context);

	/* The catalog moves with the table list. */
	if (yb_reader_replica_identities)
		hash_destroy(yb_reader_replica_identities);
	{
		HASHCTL		ctl;

		memset(&ctl, 0, sizeof(ctl));
		ctl.keysize = sizeof(Oid);
		ctl.entrysize = sizeof(YbReaderReplicaIdentity);
		ctl.hcxt = yb_reader_context;
		yb_reader_replica_identities =
			hash_create("yb table reader replica identities", 64, &ctl,
						HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	}

	yb_reader_needs_catalog_refresh = false;
	yb_reader_catalog_refreshed_to = yb_reader_catalog_change_time;
}

/*
 * The catalog tables whose changes the CDC service refreshes the publication
 * of a virtual WAL on, with transactional DDL: those that can change the
 * tables of a publication (YBCIsPublicationCatalogTable), pg_attribute, the
 * prpubid index of pg_publication_rel, and pg_namespace, the only table that
 * ALTER SCHEMA ... RENAME TO writes.
 */
static bool
YbIsPublicationCatalogTable(Oid table_oid)
{
	return YBCIsPublicationCatalogTable(table_oid) ||
		table_oid == AttributeRelationId ||
		table_oid == NamespaceRelationId ||
		table_oid == PublicationRelPrpubidIndexId;
}

void
YbTableReaderDestroy(void)
{
	/* Allocated in the virtual WAL context, which the caller deletes. */
	yb_reader_table_oids = NULL;
	yb_reader_num_tables = 0;
	yb_reader_prev_table_oids = NULL;
	yb_reader_prev_num_tables = 0;
	yb_reader_replica_identities = NULL;
	yb_reader_context = NULL;
	yb_reader_needs_catalog_refresh = false;
	yb_reader_window_query = yb_reader_group_query = NULL;
	yb_reader_any_query = NULL;
	if (yb_reader_window_plan)
		SPI_freeplan(yb_reader_window_plan);
	if (yb_reader_group_plan)
		SPI_freeplan(yb_reader_group_plan);
	if (yb_reader_any_plan)
		SPI_freeplan(yb_reader_any_plan);
	yb_reader_window_plan = yb_reader_group_plan = yb_reader_any_plan = NULL;
	if (yb_reader_values)
		YBCPgFreeCdcTableValues(yb_reader_values);
	yb_reader_values = NULL;
	yb_reader_active = false;
}

bool
YbTableReaderIsActive(void)
{
	return yb_reader_active;
}

/* Whether the pinned catalog has the table. */
static bool
YbTableInCatalog(Oid table_oid)
{
	return SearchSysCacheExists1(RELOID, ObjectIdGetDatum(table_oid));
}

/*
 * Caches the replica identity of a table of a change. pgoutput cannot decode a
 * change written with replica identity CHANGE. The table's identity is checked
 * here, for a change, rather than for each table of the publication at a
 * catalog refresh: a table created with CHANGE and altered right after would
 * otherwise fail the stream at the refresh of its creation, with no change of
 * it written with CHANGE.
 */
static void
YbCacheReplicaIdentity(Oid table_oid, char identity)
{
	YbReaderReplicaIdentity *entry;

	YbCheckReplicaIdentityForPlugin(table_oid, identity);

	entry = hash_search(yb_reader_replica_identities, &table_oid, HASH_ENTER,
						NULL);
	entry->identity = identity;
}

/*
 * The producer writes a change's images with the replica identity in force at
 * the change's commit time. That is the one in the pinned catalog: an ALTER of
 * the replica identity changes pg_class, at which the reader stops and moves
 * the pin. The decoder reads the catalog as of each record instead, which
 * inside a transaction that alters the replica identity is not the one the
 * images were written with. So the identity is looked up
 * once per pin, by YbReadBatch for the tables of its changes, and the decoder's
 * lookups are served from that.
 */
char
YbTableReaderReplicaIdentity(Oid table_oid)
{
	YbReaderReplicaIdentity *entry;
	HeapTuple	tuple;
	char		replident;

	entry = hash_search(yb_reader_replica_identities, &table_oid, HASH_FIND,
						NULL);
	if (entry)
		return entry->identity;

	/*
	 * From pg_class rather than the relcache, whose relreplident
	 * YbGetRelationWithOverwrittenReplicaIdentity overwrites.
	 */
	tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(table_oid));
	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "cache lookup failed for relation %u", table_oid);
	replident = ((Form_pg_class) GETSTRUCT(tuple))->relreplident;
	ReleaseSysCache(tuple);

	YbCacheReplicaIdentity(table_oid, replident);
	return replident;
}

/*
 * A copy of the table's row of pg_class in the catalog that the historical read
 * context is set to, NULL if that catalog does not have the table. pg_class is
 * scanned rather than looked up in the syscache, which would keep a negative
 * entry that the decoder's lookups of the table would then hit, or a row from
 * another time than the pin.
 */
static HeapTuple
YbScanPgClass(Relation pg_class, Oid table_oid)
{
	ScanKeyData key;
	SysScanDesc scan;
	HeapTuple	tuple;

	ScanKeyInit(&key, Anum_pg_class_oid, BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(table_oid));
	scan = systable_beginscan(pg_class, ClassOidIndexId, true /* indexOK */ ,
							  NULL, 1, &key);
	tuple = systable_getnext(scan);
	if (HeapTupleIsValid(tuple))
		tuple = heap_copytuple(tuple);
	systable_endscan(scan);
	return tuple;
}

/*
 * The replica identity of the table in the catalog that the historical read
 * context is set to. False if that catalog does not have the table.
 */
static bool
YbScanReplicaIdentity(Oid table_oid, char *identity)
{
	Relation	pg_class = table_open(RelationRelationId, AccessShareLock);
	HeapTuple	tuple = YbScanPgClass(pg_class, table_oid);
	bool		found = HeapTupleIsValid(tuple);

	if (found)
	{
		*identity = ((Form_pg_class) GETSTRUCT(tuple))->relreplident;
		heap_freetuple(tuple);
	}
	table_close(pg_class, AccessShareLock);
	return found;
}

/*
 * Caches the replica identity of a table of the commit group at the catalog
 * refresh that the reader read before the refresh. The group's transaction can
 * have dropped it, so that the pinned catalog does not have it. Its changes
 * were written with the identity from before the transaction, which is read as
 * of just before the commit. The decoder still finds the table: it reads the
 * catalog of each change through the transaction's intents.
 */
static void
YbCacheReplicaIdentityOfGroupTable(Oid table_oid, uint64 commit_time)
{
	char		identity;
	bool		found;

	if (hash_search(yb_reader_replica_identities, &table_oid, HASH_FIND, NULL))
		return;
	found = YbScanReplicaIdentity(table_oid, &identity);
	if (!found)
	{
		YBCSetHistoricalReadContext(commit_time - 1, PG_UINT64_MAX, "", NULL,
									0);
		found = YbScanReplicaIdentity(table_oid, &identity);
		YBCSetHistoricalReadContext(yb_reader_catalog_refreshed_to,
									PG_UINT64_MAX, "", NULL, 0);
	}
	if (!found)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_TABLE),
				 errmsg("table %u of a change in pg_yb_cdc_changes is not in the catalog as of " UINT64_FORMAT,
						table_oid, commit_time - 1)));
	YbCacheReplicaIdentity(table_oid, identity);
}

static bool
YbTableListContains(const Oid *table_oids, int num_tables, Oid table_oid)
{
	return num_tables > 0 &&
		bsearch(&table_oid, table_oids, num_tables, sizeof(Oid),
				oid_cmp) != NULL;
}

static bool
YbIsReaderTable(Oid table_oid)
{
	return YbTableListContains(yb_reader_table_oids, yb_reader_num_tables,
							   table_oid);
}

/*
 * Whether the changes of the table in the commit group are read: the group at
 * the last catalog refresh also reads those of the tables from before it.
 */
static bool
YbIsGroupTable(Oid table_oid, uint64 commit_time)
{
	if (YbIsReaderTable(table_oid))
		return true;
	return commit_time == yb_reader_catalog_refreshed_to &&
		YbTableListContains(yb_reader_prev_table_oids,
							yb_reader_prev_num_tables, table_oid);
}

static void
YbInitRow(YbcPgRowMessage *row, YbcPgRowMessageAction action,
		  uint64 commit_time_ht, uint64 record_time_ht, uint32 xid)
{
	row->action = action;
	row->lsn = commit_time_ht;
	row->xid = xid;
	row->commit_time_ht = commit_time_ht;
	row->commit_time =
		YbUnixEpochToPostgresEpoch(commit_time_ht >> YB_HYBRID_TIME_LOGICAL_BITS);
	row->record_time_ht = record_time_ht;
	row->table_oid = InvalidOid;
}

/* Fills row from the current SPI tuple. */
static void
YbFillDmlRow(YbcPgRowMessage *row, HeapTuple tuple, TupleDesc tupdesc,
			 uint64 commit_time_ht, Oid table_oid, uint32 xid, void *values)
{
	bool		isnull;
	Datum		val;
	char		op;
	bytea	   *before = NULL;
	bytea	   *after = NULL;

	val = SPI_getbinval(tuple, tupdesc, YB_COL_RECORD_TIME, &isnull);
	Assert(!isnull);
	YbInitRow(row, YB_PG_ROW_MESSAGE_ACTION_UNKNOWN, commit_time_ht,
			  DatumGetInt64(val), xid);
	row->table_oid = table_oid;

	val = SPI_getbinval(tuple, tupdesc, YB_COL_OP, &isnull);
	Assert(!isnull);
	op = DatumGetChar(val);
	switch (op)
	{
		case 'I':
			row->action = YB_PG_ROW_MESSAGE_ACTION_INSERT;
			break;
		case 'U':
			row->action = YB_PG_ROW_MESSAGE_ACTION_UPDATE;
			break;
		case 'D':
			row->action = YB_PG_ROW_MESSAGE_ACTION_DELETE;
			break;
		default:
			ereport(ERROR,
					(errcode(ERRCODE_DATA_CORRUPTED),
					 errmsg("invalid op \"%c\" in pg_yb_cdc_changes", op),
					 errdetail("commit_time: " UINT64_FORMAT, commit_time_ht)));
	}

	val = SPI_getbinval(tuple, tupdesc, YB_COL_BEFORE, &isnull);
	if (!isnull)
		before = DatumGetByteaPP(val);
	val = SPI_getbinval(tuple, tupdesc, YB_COL_AFTER, &isnull);
	if (!isnull)
		after = DatumGetByteaPP(val);
	HandleYBStatus(YBCPgCdcTableImagesToColumns(values,
												before ? VARDATA_ANY(before) : NULL,
												before ? VARSIZE_ANY_EXHDR(before) : 0,
												after ? VARDATA_ANY(after) : NULL,
												after ? VARSIZE_ANY_EXHDR(after) : 0,
												&row->cols, &row->col_count));
}

/*
 * Adds the aborted subtransactions of the row's transaction to the batch, once
 * per transaction. A commit group can have several transactions with the same
 * commit time. sets has room for an entry per row of the batch.
 */
static void
YbAddAbortedSubtxnSet(YbcPgChangeRecordBatch *batch, const YbcPgRowMessage *row,
					  HeapTuple tuple, TupleDesc tupdesc)
{
	bool		isnull;
	Datum		val;
	bytea	   *bytes;
	const unsigned char *data;
	YbcPgAbortedSubtxnSet *entry;

	if (!row->has_docdb_txn_id)
		return;
	val = SPI_getbinval(tuple, tupdesc, YB_COL_ABORTED_SUBTXNS, &isnull);
	if (isnull)
		return;
	for (int i = 0; i < batch->aborted_subtxn_sets_count; i++)
		if (strcmp(batch->aborted_subtxn_sets[i].docdb_txn_id,
				   row->docdb_txn_id) == 0)
			return;

	bytes = DatumGetByteaPP(val);
	if (VARSIZE_ANY_EXHDR(bytes) % sizeof(uint32_t) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_DATA_CORRUPTED),
				 errmsg("invalid aborted_subtxns in pg_yb_cdc_changes"),
				 errdetail("transaction_id: %s", row->docdb_txn_id)));
	entry = &batch->aborted_subtxn_sets[batch->aborted_subtxn_sets_count++];
	strlcpy(entry->docdb_txn_id, row->docdb_txn_id,
			sizeof(entry->docdb_txn_id));
	entry->commit_time_ht = row->commit_time_ht;
	data = (const unsigned char *) VARDATA_ANY(bytes);
	entry->set_size = VARSIZE_ANY_EXHDR(bytes) / sizeof(uint32_t);
	entry->set = palloc(sizeof(uint32_t) * Max(entry->set_size, 1));
	for (int i = 0; i < entry->set_size; i++)
		entry->set[i] = (uint32_t) data[4 * i] |
			((uint32_t) data[4 * i + 1] << 8) |
			((uint32_t) data[4 * i + 2] << 16) |
			((uint32_t) data[4 * i + 3] << 24);
}

/*
 * The columns of the image in the given column of the current SPI tuple, as the
 * after values of cols. False if the image is not there.
 */
static bool
YbImageColumns(HeapTuple tuple, TupleDesc tupdesc, int image_col, void *values,
			   YbcPgDatumMessage **cols, int *count)
{
	bool		isnull;
	Datum		val = SPI_getbinval(tuple, tupdesc, image_col, &isnull);
	bytea	   *image;

	*cols = NULL;
	*count = 0;
	if (isnull)
		return false;
	image = DatumGetByteaPP(val);
	HandleYBStatus(YBCPgCdcTableImagesToColumns(values, NULL, 0,
												VARDATA_ANY(image),
												VARSIZE_ANY_EXHDR(image),
												cols, count));
	return true;
}

/*
 * Finds an OID column in the columns of an image. False if the column is not
 * there.
 */
static bool
YbFindOidColumn(const YbcPgDatumMessage *cols, int count, int attnum, Oid *oid)
{
	for (int i = 0; i < count; i++)
	{
		uint64_t	datum = 0;
		bool		datum_is_null = false;

		if (cols[i].column_attr_num != attnum)
			continue;
		if (cols[i].after_op_is_null || cols[i].type_entity == NULL)
			return false;
		HandleYBStatus(YBCQLValueToDatum(cols[i].type_entity,
										 cols[i].after_op_ql_value,
										 &datum, &datum_is_null));
		if (datum_is_null)
			return false;
		*oid = DatumGetObjectId((Datum) datum);
		return true;
	}
	return false;
}

static bool
YbImageOid(HeapTuple tuple, TupleDesc tupdesc, int image_col, int attnum,
		   void *values, Oid *oid)
{
	YbcPgDatumMessage *cols;
	int			count;

	return YbImageColumns(tuple, tupdesc, image_col, values, &cols, &count) &&
		YbFindOidColumn(cols, count, attnum, oid);
}

/*
 * Whether the current SPI tuple, a change to pg_class, only updates the
 * statistics that ANALYZE keeps there. Nothing that the reader or the decoder
 * takes from the catalog depends on them, so the pin can stay: a refresh empties
 * the catalog caches, and filling them again takes hundreds of reads from the
 * master. Auto analyze updates every table that is written to.
 *
 * The change has no before image, so it is compared with the row as of just
 * before the commit, as is each change of a transaction that updates the row
 * more than once. A column that the image lacks did not change. What cannot be
 * compared counts as a change.
 */
static bool
YbIsStatisticsUpdate(HeapTuple change, TupleDesc change_desc,
					 uint64 commit_time, void *values)
{
	bool		isnull;
	Datum		op = SPI_getbinval(change, change_desc, YB_COL_OP, &isnull);
	YbcPgDatumMessage *cols;
	int			count;
	Oid			table_oid;
	Relation	pg_class;
	HeapTuple	tuple;
	bool		same;

	/* With packed rows, an UPDATE can come as an INSERT. */
	if (isnull || (DatumGetChar(op) != 'U' && DatumGetChar(op) != 'I') ||
		!YbImageColumns(change, change_desc, YB_COL_AFTER, values, &cols,
						&count) ||
		!YbFindOidColumn(cols, count, Anum_pg_class_oid, &table_oid))
		return false;

	YBCSetHistoricalReadContext(commit_time - 1, PG_UINT64_MAX, "", NULL, 0);
	pg_class = table_open(RelationRelationId, AccessShareLock);
	tuple = YbScanPgClass(pg_class, table_oid);
	same = HeapTupleIsValid(tuple);
	for (int i = 0; same && i < count; i++)
	{
		int			attnum = cols[i].column_attr_num;
		Form_pg_attribute attr;
		Datum		old_value;
		bool		old_is_null;
		uint64_t	new_value = 0;
		bool		new_is_null = cols[i].after_op_is_null;

		if (attnum == Anum_pg_class_relpages ||
			attnum == Anum_pg_class_reltuples ||
			attnum == Anum_pg_class_relallvisible ||
			attnum == Anum_pg_class_relallfrozen)
			continue;
		if (attnum <= 0 || attnum > RelationGetNumberOfAttributes(pg_class))
		{
			same = false;
			break;
		}
		attr = TupleDescAttr(RelationGetDescr(pg_class), attnum - 1);
		old_value = heap_getattr(tuple, attnum, RelationGetDescr(pg_class),
								 &old_is_null);
		if (!new_is_null)
		{
			if (cols[i].type_entity == NULL)
			{
				same = false;
				break;
			}
			HandleYBStatus(YBCQLValueToDatum(cols[i].type_entity,
											 cols[i].after_op_ql_value,
											 &new_value, &new_is_null));
		}
		same = old_is_null == new_is_null &&
			(old_is_null || datum_image_eq(old_value, (Datum) new_value,
										   attr->attbyval, attr->attlen));
	}
	if (HeapTupleIsValid(tuple))
		heap_freetuple(tuple);
	table_close(pg_class, AccessShareLock);
	YBCSetHistoricalReadContext(yb_reader_catalog_refreshed_to, PG_UINT64_MAX,
								"", NULL, 0);
	return same;
}

/*
 * Moves the pin to just before the next commit group to read. Every change up to
 * there has been read without one that needs a refresh, so the lookups of the
 * reader find the same there, and the caches stay.
 *
 * The sys catalog keeps history from the slot's restart time, for at least
 * timestamp_syscatalog_history_retention_interval_sec. A pin that stayed at the
 * last refresh would fall behind that on a walsender that streams for longer
 * without a DDL, and the next lookup that misses the caches would fail with
 * "Snapshot too old".
 */
static void
YbMovePinToPosition(void)
{
	yb_reader_catalog_refreshed_to = Max(yb_reader_catalog_refreshed_to,
										 yb_reader_next_commit_time - 1);
}

/*
 * What a catalog row of a commit group stands for in the change stream, by the
 * rules the virtual WAL follows with transactional DDL: a change to pg_class or
 * pg_attribute of a table of the group is a DDL record for that table, one to
 * pg_namespace is a DDL record without a table, and a change to the membership
 * of a publication or to a publication is a publication refresh. UNKNOWN for a
 * row that is neither. A DDL record whose table cannot be told is for
 * InvalidOid, which makes the output plugin forget all its relations: more than
 * needed, but correct.
 */
static YbcPgRowMessageAction
YbCatalogRowAction(Oid catalog_oid, HeapTuple tuple, TupleDesc tupdesc,
				   uint64 commit_time, void *values, Oid *table_oid)
{
	bool		isnull;
	Datum		val = SPI_getbinval(tuple, tupdesc, YB_COL_OP, &isnull);
	char		op = isnull ? '\0' : DatumGetChar(val);

	*table_oid = InvalidOid;
	switch (catalog_oid)
	{
		case RelationRelationId:
		case AttributeRelationId:
			if (op != 'I' && op != 'U' &&
				(op != 'D' || catalog_oid != AttributeRelationId))
				return YB_PG_ROW_MESSAGE_ACTION_UNKNOWN;
			if (YbImageOid(tuple, tupdesc,
						   op == 'D' ? YB_COL_BEFORE : YB_COL_AFTER,
						   catalog_oid == RelationRelationId ?
						   Anum_pg_class_oid : Anum_pg_attribute_attrelid,
						   values, table_oid) &&
				!YbIsGroupTable(*table_oid, commit_time))
				return YB_PG_ROW_MESSAGE_ACTION_UNKNOWN;
			return YB_PG_ROW_MESSAGE_ACTION_DDL;

		case NamespaceRelationId:
			/* With packed rows, an UPDATE can come as an INSERT. */
			if (op == 'I' || op == 'U')
				return YB_PG_ROW_MESSAGE_ACTION_DDL;
			return YB_PG_ROW_MESSAGE_ACTION_UNKNOWN;

		case PublicationRelPrpubidIndexId:
			/*
			 * Written after its pg_publication_rel row, so a read at its
			 * record time sees both. Any publication's, which only costs a
			 * rebuild of the output plugin's publication info.
			 */
			if (op == 'I' || op == 'D')
				return YB_PG_ROW_MESSAGE_ACTION_PUBLICATION_REFRESH;
			return YB_PG_ROW_MESSAGE_ACTION_UNKNOWN;

		case PublicationRelationId:
			if (op == 'U')
				return YB_PG_ROW_MESSAGE_ACTION_PUBLICATION_REFRESH;
			return YB_PG_ROW_MESSAGE_ACTION_UNKNOWN;

		default:
			return YB_PG_ROW_MESSAGE_ACTION_UNKNOWN;
	}
}

/* The work_mem of the reader's queries, in kilobytes. */
static int
YbReaderWorkMem(void)
{
	return Max(work_mem, YB_TABLE_READER_MIN_WORK_MEM_KB);
}

/*
 * The historical read context has the catalog read as of the pin
 * (yb_reader_catalog_refreshed_to). pg_yb_cdc_changes is read as of now.
 *
 * The plan is kept: parsing and planning a query with every bucket listed for
 * each window was 4% of the CPU of a walsender streaming single-row
 * transactions. An invalidation, like the one at a change of the pinned
 * catalog, makes the plan cache plan it again, here as of now too. The plan is
 * generic, as one for each window would be planned anew.
 */
static int
YbQueryAsOfNow(SPIPlanPtr *plan, const char *query, Datum *args, Oid *arg_types)
{
	volatile int ret = 0;
	char		sort_mem[32];
	int			save_nestlevel = NewGUCNestLevel();

	/* If the query fails, the abort of its transaction restores the settings. */
	snprintf(sort_mem, sizeof(sort_mem), "%d", YbReaderWorkMem());
	(void) set_config_option("work_mem", sort_mem, PGC_USERSET, PGC_S_SESSION,
							 GUC_ACTION_SAVE, true, 0, false);

	/*
	 * A query with a LIMIT of one row looks cheap as a scan of the whole table,
	 * which it is not when the window has no row.
	 */
	(void) set_config_option("enable_seqscan", "off", PGC_USERSET,
							 PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);

	YBCPgSuspendHistoricalReadContext();
	PG_TRY();
	{
		if (!*plan)
		{
			SPIPlanPtr	new_plan = SPI_prepare_cursor(query, 2, arg_types,
													  CURSOR_OPT_GENERIC_PLAN);

			if (!new_plan || SPI_keepplan(new_plan) != 0)
				elog(ERROR, "preparing a query of pg_yb_cdc_changes failed: %s",
					 SPI_result_code_string(SPI_result));
			*plan = new_plan;
		}
		ret = SPI_execute_plan(*plan, args, NULL, true /* read_only */ , 0);
	}
	PG_FINALLY();
	{
		YBCPgResumeHistoricalReadContext();
	}
	PG_END_TRY();
	AtEOXact_GUC(true, save_nestlevel);
	return ret;
}

/* Whether this YbTableReaderGetChanges has read for as long as it may. */
static bool
YbSkippedForLongEnough(void)
{
	return TimestampDifferenceExceeds(yb_reader_call_start,
									  GetCurrentTimestamp(),
									  YB_TABLE_READER_MAX_SKIP_MS);
}

/*
 * Moves the next commit_time over a period without rows, up to the safe time at
 * most, and to within about YB_TABLE_READER_MAX_WINDOW_MICROS of the next row.
 * A window for the rows themselves cannot grow past that, as it could then end
 * in a burst of changes and sort all of it. Whether a window has a row at all
 * costs the same for any length, so this doubles the window until it has one,
 * then halves it towards that row. In windows of a second, a walsender that
 * resumed after a night without changes read for a minute before the next one.
 *
 * Runs in the transaction of YbReadBatch, which has begun after the safe time
 * was fetched, so a window without rows is complete.
 */
static void
YbSkipQuietPeriod(uint64 safe_time)
{
	uint64		micros = YB_TABLE_READER_MAX_WINDOW_MICROS * 2;
	bool		found = false;

	while (yb_reader_next_commit_time < safe_time &&
		   micros > YB_TABLE_READER_MAX_WINDOW_MICROS &&
		   !YbSkippedForLongEnough())
	{
		uint64		end = Min(yb_reader_next_commit_time +
							  (micros << YB_HYBRID_TIME_LOGICAL_BITS),
							  safe_time);
		Datum		args[2];
		Oid			arg_types[2] = {INT8OID, INT8OID};
		int			ret;

		args[0] = Int64GetDatum((int64) yb_reader_next_commit_time);
		args[1] = Int64GetDatum((int64) end);
		ret = YbQueryAsOfNow(&yb_reader_any_plan, yb_reader_any_query, args,
							 arg_types);
		if (ret != SPI_OK_SELECT)
			elog(ERROR, "querying pg_yb_cdc_changes failed: %d", ret);

		if (SPI_processed > 0)
			found = true;
		else
			yb_reader_next_commit_time = end;
		micros = found ? micros / 2 : micros * 2;
	}
}

/*
 * Reads one query's worth of commit groups into batch. Returns false if the
 * table has nothing complete at or after the next commit_time.
 *
 * A query reads the commit times in a window starting at the next commit_time
 * and ending at the safe time at the latest. A window with no rows is skipped,
 * with a larger window next time, and past the largest one by
 * YbSkipQuietPeriod. If only such windows are read until YbSkippedForLongEnough,
 * returns true with no rows.
 */
static bool
YbReadBatch(YbcPgChangeRecordBatch *batch)
{
	MemoryContext caller_context = CurrentMemoryContext;
	Datum		args[2];
	Oid			arg_types[2] = {INT8OID, INT8OID};
	int			ret;
	uint64		ntuples;
	uint64		nusable;
	int64		target_rows;
	bool		full;
	bool		caught_up;
	uint64		window_end;
	uint64		group_commit_time = 0;
	uint64		last_commit_time = 0;
	bool		group_open = false;
	int			group_start_row = 0;
	int			group_start_sets = 0;
	int			nrows = 0;
	TransactionId xid = InvalidTransactionId;
	uint64		dropped_commit_time = 0;
	uint64_t	safe_time = 0;

	HandleYBStatus(YBCPgGetCdcSafeTime(MyDatabaseId,
									   MyReplicationSlot->data.yb_stream_id,
									   &safe_time));
	if (safe_time <= yb_reader_next_commit_time)
		return false;

	/*
	 * The transaction must begin after the safe time is fetched, so that its
	 * snapshot has every row below the safe time. A transaction of the caller's
	 * could read at an earlier time, and the rows it misses would be skipped for
	 * good.
	 */
	Assert(!IsTransactionOrTransactionBlock());
	StartTransactionCommand();

	/*
	 * The decoder leaves the historical read context of the last change it
	 * replayed, which would read pg_yb_cdc_changes as of that change.
	 */
	YBCPgResetHistoricalReadContext();

	/* A walsender has no snapshot of its own, and SPI requires one. */
	PushActiveSnapshot(GetTransactionSnapshot());

	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "SPI_connect failed");
	MemoryContextSwitchTo(caller_context);

	for (;;)
	{
		window_end = Min(yb_reader_next_commit_time +
						 (yb_reader_window_micros << YB_HYBRID_TIME_LOGICAL_BITS),
						 safe_time);

		args[0] = Int64GetDatum((int64) yb_reader_next_commit_time);
		args[1] = Int64GetDatum((int64) window_end);
		ret = YbQueryAsOfNow(&yb_reader_window_plan, yb_reader_window_query,
							 args, arg_types);
		if (ret != SPI_OK_SELECT)
			elog(ERROR, "querying pg_yb_cdc_changes failed: %d", ret);

		/*
		 * SPI leaves its procedure context current, which SPI_finish deletes.
		 * The batch must outlive it.
		 */
		MemoryContextSwitchTo(caller_context);

		if (SPI_processed > 0)
			break;

		/* An empty window is complete, so skip it. */
		yb_reader_next_commit_time = window_end;
		if (yb_reader_window_micros == YB_TABLE_READER_MAX_WINDOW_MICROS)
		{
			YbSkipQuietPeriod(safe_time);
			MemoryContextSwitchTo(caller_context);
		}
		caught_up = yb_reader_next_commit_time == safe_time;
		if (!caught_up)
			yb_reader_window_micros = Min(yb_reader_window_micros * 2,
										  YB_TABLE_READER_MAX_WINDOW_MICROS);
		if (caught_up || YbSkippedForLongEnough())
		{
			SPI_finish();
			PopActiveSnapshot();
			AbortCurrentTransaction();
			MemoryContextSwitchTo(caller_context);
			return !caught_up;
		}
	}

	ntuples = SPI_processed;
	nusable = ntuples;
	full = ntuples == (uint64) yb_reader_batch_rows;

	/*
	 * Keep the window near the size that returns the target number of rows:
	 * as many as sort in half of work_mem, so that the sort of the query stays
	 * in memory, between a thousand and twenty thousand. A sort that spills to
	 * disk costs the walsender CPU and makes it wait for the files. A full
	 * batch is always more than twice the target, so it shrinks the window.
	 */
	target_rows = YB_TABLE_READER_MAX_TARGET_ROWS;
	if (SPI_tuptable->vals[0]->t_len > 0)
	{
		int64		by_memory = ((int64) YbReaderWorkMem() * 1024 / 2) /
			(SPI_tuptable->vals[0]->t_len + YB_TABLE_READER_SORT_ROW_OVERHEAD);

		target_rows = Max(YB_TABLE_READER_MIN_TARGET_ROWS,
						  Min(by_memory, YB_TABLE_READER_MAX_TARGET_ROWS));
	}
	if (full || ntuples > target_rows * 2)
		yb_reader_window_micros = Max(yb_reader_window_micros / 2,
									  YB_TABLE_READER_MIN_WINDOW_MICROS);
	else if (ntuples < target_rows / 2)
		yb_reader_window_micros = Min(yb_reader_window_micros * 2,
									  YB_TABLE_READER_MAX_WINDOW_MICROS);

	/*
	 * A full batch can end in the middle of a commit group. Keep only the
	 * groups that are complete. If the batch is a single group, read all of it.
	 */
	if (full)
	{
		bool		isnull;
		uint64		first_ct = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0],
														   SPI_tuptable->tupdesc,
														   YB_COL_COMMIT_TIME,
														   &isnull));
		uint64		last_ct = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[ntuples - 1],
														  SPI_tuptable->tupdesc,
														  YB_COL_COMMIT_TIME,
														  &isnull));

		if (first_ct == last_ct)
		{
			SPI_freetuptable(SPI_tuptable);
			args[0] = Int64GetDatum((int64) first_ct);
			args[1] = Int64GetDatum((int64) first_ct + 1);
			ret = YbQueryAsOfNow(&yb_reader_group_plan, yb_reader_group_query,
								 args, arg_types);
			if (ret != SPI_OK_SELECT)
				elog(ERROR, "querying pg_yb_cdc_changes failed: %d", ret);
			MemoryContextSwitchTo(caller_context);
			ntuples = SPI_processed;
			nusable = ntuples;
		}
		else
		{
			while (nusable > 0 &&
				   DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[nusable - 1],
											   SPI_tuptable->tupdesc,
											   YB_COL_COMMIT_TIME,
											   &isnull)) == last_ct)
				nusable--;
		}
		Assert(nusable > 0);
	}

	YbMovePinToPosition();

	/*
	 * The lookups below are of the pinned catalog. The decoder leaves the
	 * historical read context of the last record that it decoded, which can be
	 * part way into the transaction at the pin. But for statistics, pg_class
	 * does not change between the pin and the change at which the reader stops,
	 * and the decoder resets the caches after a transaction with DDL, so the
	 * caches filled since the pin hold the pinned catalog.
	 */
	YBCSetHistoricalReadContext(yb_reader_catalog_refreshed_to,
								PG_UINT64_MAX, "", NULL, 0);

	/* Worst case, every row is its own commit group: BEGIN, change, COMMIT. */
	batch->rows = palloc0(sizeof(YbcPgRowMessage) * nusable * 3);
	batch->aborted_subtxn_sets =
		palloc(sizeof(YbcPgAbortedSubtxnSet) * Max(nusable, 1));
	batch->aborted_subtxn_sets_count = 0;

	for (uint64 i = 0; i < nusable; i++)
	{
		HeapTuple	tuple = SPI_tuptable->vals[i];
		TupleDesc	tupdesc = SPI_tuptable->tupdesc;
		bool		isnull;
		Datum		val;
		uint64		commit_time;
		Oid			table_oid;
		YbcPgRowMessageAction catalog_action = YB_PG_ROW_MESSAGE_ACTION_UNKNOWN;
		Oid			ddl_table_oid = InvalidOid;
		YbcPgRowMessage *row;
		Datum		txn_id;
		bool		txn_id_isnull;

		val = SPI_getbinval(tuple, tupdesc, YB_COL_COMMIT_TIME, &isnull);
		Assert(!isnull);
		commit_time = DatumGetInt64(val);
		last_commit_time = commit_time;

		if (group_open && commit_time != group_commit_time)
		{
			YbInitRow(&batch->rows[nrows++], YB_PG_ROW_MESSAGE_ACTION_COMMIT,
					  group_commit_time, 0, xid);
			group_open = false;
		}

		val = SPI_getbinval(tuple, tupdesc, YB_COL_TABLE_OID, &isnull);
		Assert(!isnull);
		table_oid = DatumGetObjectId(val);

		if (table_oid == RelationRelationId &&
			commit_time > yb_reader_catalog_refreshed_to &&
			YbIsStatisticsUpdate(tuple, tupdesc, commit_time, batch->response))
		{
			dropped_commit_time = commit_time;
			continue;
		}

		/*
		 * A change to the catalog of the publication, or of a table that the
		 * pinned catalog does not have yet: one created in this group, whose
		 * first change can sort before the group's pg_class row. The group is
		 * decoded only after the catalog is moved to its commit time. Drop what
		 * this batch has of it.
		 */
		if (commit_time > yb_reader_catalog_refreshed_to &&
			(YbIsPublicationCatalogTable(table_oid) ||
			 !YbTableInCatalog(table_oid)))
		{
			if (group_open)
			{
				nrows = group_start_row;
				batch->aborted_subtxn_sets_count = group_start_sets;
				group_open = false;
			}
			yb_reader_next_commit_time = commit_time;
			yb_reader_catalog_change_time = commit_time;
			yb_reader_needs_catalog_refresh = true;
			break;
		}
		txn_id = SPI_getbinval(tuple, tupdesc, YB_COL_TRANSACTION_ID,
							   &txn_id_isnull);
		if (YbIsPublicationCatalogTable(table_oid))
		{
			catalog_action = YbCatalogRowAction(table_oid, tuple, tupdesc,
												commit_time, batch->response,
												&ddl_table_oid);
			if (catalog_action == YB_PG_ROW_MESSAGE_ACTION_UNKNOWN)
			{
				dropped_commit_time = commit_time;
				continue;
			}

			/*
			 * The decoder reads the catalog of a DDL record through the
			 * intents of its transaction. A catalog change without one is a
			 * single shard write, which the catalog refresh before the group
			 * has read.
			 */
			if (catalog_action == YB_PG_ROW_MESSAGE_ACTION_DDL && txn_id_isnull)
			{
				dropped_commit_time = commit_time;
				continue;
			}
		}
		else
		{
			if (!YbIsGroupTable(table_oid, commit_time))
			{
				dropped_commit_time = commit_time;
				continue;
			}
			if (!YbIsReaderTable(table_oid))
				YbCacheReplicaIdentityOfGroupTable(table_oid, commit_time);
			else if (!YbTableInCatalog(table_oid))
				ereport(ERROR,
						(errcode(ERRCODE_UNDEFINED_TABLE),
						 errmsg("table %u of a change in pg_yb_cdc_changes is not in the catalog as of " UINT64_FORMAT,
								table_oid, yb_reader_catalog_refreshed_to)));
			else
				/* For the decoder, as of the pin. */
				(void) YbTableReaderReplicaIdentity(table_oid);
		}

		if (!group_open)
		{
			group_open = true;
			group_commit_time = commit_time;
			xid = yb_reader_next_xid++;
			if (yb_reader_next_xid < FirstNormalTransactionId)
				yb_reader_next_xid = FirstNormalTransactionId;
			group_start_row = nrows;
			group_start_sets = batch->aborted_subtxn_sets_count;
			YbInitRow(&batch->rows[nrows++], YB_PG_ROW_MESSAGE_ACTION_BEGIN,
					  commit_time, 0, xid);
		}

		row = &batch->rows[nrows];
		if (catalog_action != YB_PG_ROW_MESSAGE_ACTION_UNKNOWN)
		{
			val = SPI_getbinval(tuple, tupdesc, YB_COL_RECORD_TIME, &isnull);
			YbInitRow(row, catalog_action, commit_time,
					  isnull ? 0 : DatumGetInt64(val), xid);
			row->table_oid = ddl_table_oid;
		}
		else
			YbFillDmlRow(row, tuple, tupdesc, commit_time, table_oid, xid,
						 batch->response);
		/*
		 * For the decoder's catalog reads through the transaction's intents. A
		 * single shard write has none: its catalog is the one at its commit
		 * time.
		 */
		if (!txn_id_isnull)
		{
			text_to_cstring_buffer(DatumGetTextPP(txn_id), row->docdb_txn_id,
								   sizeof(row->docdb_txn_id));
			row->has_docdb_txn_id = true;
		}
		YbAddAbortedSubtxnSet(batch, row, tuple, tupdesc);
		nrows++;
	}

	if (group_open)
		YbInitRow(&batch->rows[nrows++], YB_PG_ROW_MESSAGE_ACTION_COMMIT,
				  group_commit_time, 0, xid);
	batch->row_count = nrows;

	/*
	 * A batch that is not full has every row of the window, so the next query
	 * starts after it. A full one stops after its last whole group. A batch
	 * that stopped at a change to the catalog starts again at that change.
	 */
	if (!yb_reader_needs_catalog_refresh)
		yb_reader_next_commit_time = full ? last_commit_time + 1 : window_end;

	SPI_finish();
	PopActiveSnapshot();
	AbortCurrentTransaction();
	MemoryContextSwitchTo(caller_context);

	/*
	 * If the slot has been invalidated since the check above, rows that this
	 * batch lacks can have been garbage collected.
	 */
	HandleYBStatus(YBCPgGetCdcSafeTime(MyDatabaseId,
									   MyReplicationSlot->data.yb_stream_id,
									   &safe_time));

	/* The group of a change to the catalog is read again. */
	if (dropped_commit_time != 0)
		yb_reader_dropped_up_to = Min(dropped_commit_time,
									  yb_reader_next_commit_time - 1);

	return true;
}

/*
 * A read of the CDC table that overlaps, within the uncertainty of the clocks,
 * with a write to it fails with a restart-read error, which YugabyteDB
 * retries for the statements a session runs but not for a query in a
 * transaction that this reader began. The pollers write the table while it is
 * read, so this happens: at 30K changes/s about once in 30 seconds, and it ended
 * the walsender. Begin the transaction again, which reads at a later time, and
 * read the window again.
 */
#define YB_TABLE_READER_MAX_RESTARTS 20

static bool
YbReadBatchWithRestarts(YbcPgChangeRecordBatch *batch)
{
	MemoryContext caller_context = CurrentMemoryContext;

	for (int restarts = 0;; restarts++)
	{
		volatile bool more = false;
		volatile bool restart = false;
		/* A failed read may have moved these past rows it never returned. */
		const uint64 next_commit_time = yb_reader_next_commit_time;
		const TransactionId next_xid = yb_reader_next_xid;
		const bool	needs_catalog_refresh = yb_reader_needs_catalog_refresh;
		const uint64 catalog_change_time = yb_reader_catalog_change_time;
		const uint64 catalog_refreshed_to = yb_reader_catalog_refreshed_to;

		PG_TRY();
		{
			more = YbReadBatch(batch);
		}
		PG_CATCH();
		{
			ErrorData  *edata;

			MemoryContextSwitchTo(caller_context);
			edata = CopyErrorData();
			if (restarts >= YB_TABLE_READER_MAX_RESTARTS ||
				edata->sqlerrcode != ERRCODE_YB_RESTART_READ)
			{
				FreeErrorData(edata);
				PG_RE_THROW();
			}
			FreeErrorData(edata);
			AbortCurrentTransaction();
			MemoryContextSwitchTo(caller_context);
			FlushErrorState();
			if (batch->rows)
				pfree(batch->rows);
			batch->rows = NULL;
			batch->row_count = 0;
			if (batch->aborted_subtxn_sets)
				pfree(batch->aborted_subtxn_sets);
			batch->aborted_subtxn_sets = NULL;
			batch->aborted_subtxn_sets_count = 0;
			yb_reader_next_commit_time = next_commit_time;
			yb_reader_next_xid = next_xid;
			yb_reader_needs_catalog_refresh = needs_catalog_refresh;
			yb_reader_catalog_change_time = catalog_change_time;
			yb_reader_catalog_refreshed_to = catalog_refreshed_to;
			restart = true;
		}
		PG_END_TRY();

		if (!restart)
			return more;
		ereport(LOG,
				(errmsg("a read of pg_yb_cdc_changes needs a restart, reading the window again"),
				 errdetail("Restart %d of at most %d.", restarts + 1,
						   YB_TABLE_READER_MAX_RESTARTS)));
	}
}

XLogRecPtr
YbTableReaderDroppedUpTo(void)
{
	return yb_reader_dropped_up_to;
}

YbcPgChangeRecordBatch *
YbTableReaderGetChanges(void)
{
	YbcPgChangeRecordBatch *batch = palloc0(sizeof(YbcPgChangeRecordBatch));

	/*
	 * The values of the records are not converted yet, so they must outlive
	 * the batch's records. The caller gets a batch only once the records of the
	 * last one are consumed.
	 */
	if (yb_reader_values)
		YBCPgResetCdcTableValues(yb_reader_values);
	else
		yb_reader_values = YBCPgNewCdcTableValues();
	batch->response = yb_reader_values;

	/*
	 * A query whose rows all belong to other tables yields no records. Keep
	 * reading rather than report an empty batch, which makes the caller sleep,
	 * but not for long: the walsender handles the client's replies and sends
	 * keepalives only between calls, and a client that times out would have the
	 * next walsender skip the same rows again. Each read allocates its rows in
	 * this context, which is reset only once a batch is consumed, so free what
	 * an empty read allocated.
	 */
	yb_reader_call_start = GetCurrentTimestamp();
	while (YbReadBatchWithRestarts(batch) && batch->row_count == 0 &&
		   !yb_reader_needs_catalog_refresh && !YbSkippedForLongEnough())
	{
		if (batch->rows)
		{
			pfree(batch->rows);
			batch->rows = NULL;
		}
		if (batch->aborted_subtxn_sets)
		{
			pfree(batch->aborted_subtxn_sets);
			batch->aborted_subtxn_sets = NULL;
			batch->aborted_subtxn_sets_count = 0;
		}
	}

	/*
	 * A stop before a change to the catalog of the publication is reported as
	 * a CDC service response reports a publication refresh, with no record
	 * time: the caller moves the catalog to the change and passes the
	 * publication's tables as of then to YbTableReaderSetTables.
	 */
	if (yb_reader_needs_catalog_refresh)
	{
		batch->needs_publication_table_list_refresh = true;
		batch->publication_refresh_time = yb_reader_catalog_change_time;
	}

	return batch;
}
