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
 *   transaction_id      uuid     only to order rows, nil for a single shard transaction
 *   relfilenode         oid      only to order rows, which tells apart the old and
 *                                new DocDB tables of a rewrite
 *   table_oid           oid      the OID of the changed table, which a rewrite keeps
 *   row_ybctid          bytea    only to order rows
 *   op                  char(1)  'I', 'U' or 'D'
 *   before, after       bytea    a serialized CdcTableImagePB, or NULL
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
 * TODO: The table has no schema changes in it, so records are decoded against the current catalog
 * rather than the one at their commit time. A row written before an ALTER TABLE and streamed after
 * it is decoded with the new schema. See the TODO in InitVirtualWal.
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

#include "access/htup_details.h"
#include "access/xact.h"
#include "catalog/pg_class.h"
#include "catalog/yb_type.h"
#include "executor/spi.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "pg_yb_utils.h"
#include "replication/yb_virtual_wal_table_reader.h"
#include "utils/builtins.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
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
 * not be less than kNumBuckets in cdc_table_output_client.cc: the rows of the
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

#define YB_HYBRID_TIME_LOGICAL_BITS 12

#define YB_TABLE_READER_SELECT \
	"SELECT commit_time, record_time, table_oid, op::\"char\", before, after " \
	"FROM public.pg_yb_cdc_changes "

#define YB_TABLE_READER_ORDER_BY \
	"ORDER BY commit_time, record_time, write_id, transaction_id, relfilenode, " \
	"row_ybctid"

/*
 * Output columns of YB_TABLE_READER_SELECT. Only before and after can be null:
 * the pollers write op with every row, and the others are key columns.
 */
#define YB_COL_COMMIT_TIME 1
#define YB_COL_RECORD_TIME 2
#define YB_COL_TABLE_OID 3
#define YB_COL_OP 4
#define YB_COL_BEFORE 5
#define YB_COL_AFTER 6

static bool yb_reader_active = false;

static Oid *yb_reader_table_oids = NULL;
static int	yb_reader_num_tables = 0;

/* The next query starts at the first commit group with at least this commit_time. */
static uint64 yb_reader_next_commit_time = 0;

static TransactionId yb_reader_next_xid = FirstNormalTransactionId;

/* The current window of commit times, in microseconds of physical time. */
static uint64 yb_reader_window_micros = YB_TABLE_READER_INITIAL_WINDOW_MICROS;

static int	yb_reader_batch_rows = YB_TABLE_READER_BATCH_ROWS;

/* Queries over a window of commit times, with $1 and $2 as its bounds. */
static char *yb_reader_window_query = NULL;
static char *yb_reader_group_query = NULL;

void
YbTableReaderInit(const Oid *table_oids, int num_tables,
				  XLogRecPtr resume_commit_time)
{
	StringInfoData buckets;

	yb_reader_num_tables = num_tables;
	yb_reader_table_oids = palloc(sizeof(Oid) * Max(num_tables, 1));
	memcpy(yb_reader_table_oids, table_oids, sizeof(Oid) * num_tables);
	qsort(yb_reader_table_oids, num_tables, sizeof(Oid), oid_cmp);

	yb_reader_next_commit_time = resume_commit_time;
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
	pfree(buckets.data);
	yb_reader_active = true;
}

void
YbTableReaderDestroy(void)
{
	/* Allocated in the virtual WAL context, which the caller deletes. */
	yb_reader_table_oids = NULL;
	yb_reader_num_tables = 0;
	yb_reader_window_query = yb_reader_group_query = NULL;
	yb_reader_active = false;
}

bool
YbTableReaderIsActive(void)
{
	return yb_reader_active;
}

/*
 * From pg_class rather than the slot, which has the replica identities of the
 * tables as of the slot's creation and none of a table created since, and
 * rather than the relcache, whose relreplident
 * YbGetRelationWithOverwrittenReplicaIdentity overwrites. The catalog is not
 * pinned, so this is the table's current replica identity, the one the pollers
 * wrote its images with while the schema does not change.
 */
char
YbTableReaderReplicaIdentity(Oid table_oid)
{
	HeapTuple	tuple;
	char		replident;

	tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(table_oid));
	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "cache lookup failed for relation %u", table_oid);
	replident = ((Form_pg_class) GETSTRUCT(tuple))->relreplident;
	ReleaseSysCache(tuple);
	return replident;
}

static bool
YbIsReaderTable(Oid table_oid)
{
	return bsearch(&table_oid, yb_reader_table_oids, yb_reader_num_tables,
				   sizeof(Oid), oid_cmp) != NULL;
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
 * Reads one query's worth of commit groups into batch. Returns false if the
 * table has nothing complete at or after the next commit_time.
 *
 * A query reads the commit times in a window starting at the next commit_time
 * and ending at the safe time at the latest. A window with no rows is skipped,
 * with a larger window next time.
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
	uint64		window_end;
	uint64		group_commit_time = 0;
	uint64		last_commit_time = 0;
	bool		group_open = false;
	int			nrows = 0;
	TransactionId xid = InvalidTransactionId;
	uint64_t	safe_time = 0;

	HandleYBStatus(YBCPgGetCdcSafeTime(MyDatabaseId, &safe_time));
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
		ret = SPI_execute_with_args(yb_reader_window_query, 2, arg_types, args,
									NULL, true /* read_only */ , 0);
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
		if (window_end == safe_time)
		{
			SPI_finish();
			PopActiveSnapshot();
			AbortCurrentTransaction();
			MemoryContextSwitchTo(caller_context);
			return false;
		}
		yb_reader_window_micros = Min(yb_reader_window_micros * 2,
									  YB_TABLE_READER_MAX_WINDOW_MICROS);
	}

	ntuples = SPI_processed;
	nusable = ntuples;
	full = ntuples == (uint64) yb_reader_batch_rows;

	/*
	 * Keep the window near the size that returns the target number of rows:
	 * as many as sort in half of work_mem, so that the sort of the query stays
	 * in memory, between a thousand and twenty thousand. A window of 20000
	 * rows of 600 bytes spilled to disk, which was 4% of the CPU of a
	 * walsender, and more for the sorting itself. A full batch is always more
	 * than twice the target, so it shrinks the window.
	 */
	target_rows = YB_TABLE_READER_MAX_TARGET_ROWS;
	if (SPI_tuptable->vals[0]->t_len > 0)
	{
		int64		by_memory = ((int64) work_mem * 1024 / 2) /
		(SPI_tuptable->vals[0]->t_len + MAXALIGN(SizeofMinimalTupleHeader));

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
			ret = SPI_execute_with_args(yb_reader_group_query, 2, arg_types,
										args, NULL, true /* read_only */ , 0);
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

	/* Worst case, every row is its own commit group: BEGIN, change, COMMIT. */
	batch->rows = palloc0(sizeof(YbcPgRowMessage) * nusable * 3);

	for (uint64 i = 0; i < nusable; i++)
	{
		HeapTuple	tuple = SPI_tuptable->vals[i];
		TupleDesc	tupdesc = SPI_tuptable->tupdesc;
		bool		isnull;
		Datum		val;
		uint64		commit_time;
		Oid			table_oid;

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
		if (!YbIsReaderTable(table_oid))
			continue;
		if (!SearchSysCacheExists1(RELOID, ObjectIdGetDatum(table_oid)))
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_TABLE),
					 errmsg("table %u of a change in pg_yb_cdc_changes is not in the catalog",
							table_oid)));

		if (!group_open)
		{
			group_open = true;
			group_commit_time = commit_time;
			xid = yb_reader_next_xid++;
			if (yb_reader_next_xid < FirstNormalTransactionId)
				yb_reader_next_xid = FirstNormalTransactionId;
			YbInitRow(&batch->rows[nrows++], YB_PG_ROW_MESSAGE_ACTION_BEGIN,
					  commit_time, 0, xid);
		}

		YbFillDmlRow(&batch->rows[nrows++], tuple, tupdesc, commit_time,
					 table_oid, xid, batch->response);
	}

	if (group_open)
		YbInitRow(&batch->rows[nrows++], YB_PG_ROW_MESSAGE_ACTION_COMMIT,
				  group_commit_time, 0, xid);
	batch->row_count = nrows;

	/*
	 * A batch that is not full has every row of the window, so the next query
	 * starts after it. A full one stops after its last whole group.
	 */
	yb_reader_next_commit_time = full ? last_commit_time + 1 : window_end;

	SPI_finish();
	PopActiveSnapshot();
	AbortCurrentTransaction();
	MemoryContextSwitchTo(caller_context);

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
			yb_reader_next_commit_time = next_commit_time;
			yb_reader_next_xid = next_xid;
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

YbcPgChangeRecordBatch *
YbTableReaderGetChanges(void)
{
	YbcPgChangeRecordBatch *batch = palloc0(sizeof(YbcPgChangeRecordBatch));
	MemoryContextCallback *free_values = palloc(sizeof(MemoryContextCallback));

	/*
	 * The values of the records are not converted yet, so they must outlive
	 * the batch's records. The caller resets the batch's context once the
	 * records are consumed, which frees them.
	 */
	batch->response = YBCPgNewCdcTableValues();
	free_values->func = YBCPgFreeCdcTableValues;
	free_values->arg = batch->response;
	MemoryContextRegisterResetCallback(CurrentMemoryContext, free_values);

	/*
	 * A query whose rows all belong to other tables yields no records. Keep
	 * reading rather than report an empty batch, which makes the caller sleep.
	 * Each read allocates its rows in this context, which is reset only once
	 * a batch is consumed, so free those of an empty read.
	 */
	while (YbReadBatchWithRestarts(batch) && batch->row_count == 0)
	{
		if (batch->rows)
		{
			pfree(batch->rows);
			batch->rows = NULL;
		}
	}

	return batch;
}
