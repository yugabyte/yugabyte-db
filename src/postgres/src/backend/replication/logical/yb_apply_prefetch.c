/*-------------------------------------------------------------------------
 *
 * yb_apply_prefetch.c
 *	  Lookahead over received replication messages, and local rows read in
 *	  batches for the apply worker's UPDATE and DELETE lookups.
 *
 * An UPDATE or DELETE that needs its local row costs a waited read, and the
 * read flushes the write buffer first.  The apply worker instead collects the
 * keys of a run of such changes from messages it has already received (see
 * yb_prefetch_run in worker.c), reads their rows here in one scan per table,
 * and takes each from the cache when it applies the change.
 *
 * A cached row is only good for the messages its run was decoded from: past
 * them, a change the run did not see may have written the row.  So each entry
 * records the first message it is not valid for, and the whole cache is
 * dropped when the local transaction ends, since a row read in one transaction
 * may have changed before the next one starts.
 *
 * Both the read and the cache are bounded in bytes (yb_prefetch_byte_cap): the
 * read pages at that size, and rows past it in the cache are dropped, so their
 * changes read them as without the cache.  A run that reached the cap makes
 * the next runs collect no more keys than it could hold
 * (yb_prefetch_max_keys), since each dropped row's change would otherwise
 * start a run of its own.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * IDENTIFICATION
 *	  src/backend/replication/logical/yb_apply_prefetch.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/tableam.h"
#include "access/xact.h"
#include "access/yb_table_scan.h"
#include "access/yb_table_scan_options.h"
#include "common/hashfn.h"
#include "executor/tuptable.h"
#include "lib/qunique.h"
#include "pg_yb_utils.h"
#include "replication/yb_apply_prefetch.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "ybctid.h"

typedef struct YbQueuedMessage
{
	char	   *data;
	int			len;
	uint64		seq;
} YbQueuedMessage;

static MemoryContext yb_queue_cxt = NULL;
static YbQueuedMessage *yb_queue = NULL;
static int	yb_queue_head = 0;
static int	yb_queue_count = 0;
static int	yb_queue_cap = 0;
static Size yb_queue_bytes = 0;
static bool yb_queue_eos = false;	/* the stream ended after the queue */
static char *yb_returned = NULL;	/* freed at the next yb_apply_receive */
static uint64 yb_received_seq = 0;	/* last message taken from libpq */
static uint64 yb_current_seq = 0;	/* last message handed out */

typedef struct YbPrefetchKey
{
	Oid			relid;
	bytea	   *ybctid;
} YbPrefetchKey;

typedef struct YbPrefetchEntry
{
	YbPrefetchKey key;
	HeapTuple	tuple;			/* NULL: the row is absent */
	uint64		valid_until;	/* first message it is not valid for */
} YbPrefetchEntry;

static MemoryContext yb_cache_cxt = NULL;
static HTAB *yb_cache = NULL;
static bool yb_xact_callback_registered = false;

/*
 * The bytes of the rows the cache holds.  Not the context's allocation, which
 * keeps the blocks of freed rows until the transaction ends.
 */
static Size yb_cache_bytes = 0;

/* The most keys a run collects; see yb_prefetch_max_keys. */
static int	yb_prefetch_key_limit = INT_MAX;

static void
yb_queue_init(void)
{
	if (yb_queue_cxt)
		return;
	yb_queue_cxt = AllocSetContextCreate(TopMemoryContext,
										 "YB apply lookahead queue",
										 ALLOCSET_DEFAULT_SIZES);
	yb_queue_cap = 64;
	yb_queue = MemoryContextAlloc(yb_queue_cxt,
								  yb_queue_cap * sizeof(YbQueuedMessage));
}

static char *
yb_queue_copy(const char *buf, int len)
{
	char	   *copy = MemoryContextAlloc(yb_queue_cxt, len);

	memcpy(copy, buf, len);
	return copy;
}

int
yb_apply_receive(WalReceiverConn *conn, char **buffer, pgsocket *wait_fd)
{
	int			len;
	char	   *buf;

	yb_queue_init();
	if (yb_returned)
	{
		pfree(yb_returned);
		yb_returned = NULL;
	}

	if (yb_queue_count > 0)
	{
		YbQueuedMessage *m = &yb_queue[yb_queue_head];

		yb_queue_head = (yb_queue_head + 1) % yb_queue_cap;
		yb_queue_count--;
		yb_queue_bytes -= m->len;
		yb_returned = m->data;
		yb_current_seq = m->seq;
		*buffer = m->data;
		return m->len;
	}

	if (yb_queue_eos)
	{
		yb_queue_eos = false;
		return -1;
	}

	/*
	 * Copied, since libpq frees the buffer at the next walrcv_receive, which
	 * a lookahead during this message's apply would make.
	 */
	len = walrcv_receive(conn, &buf, wait_fd);
	if (len > 0)
	{
		yb_returned = yb_queue_copy(buf, len);
		yb_current_seq = ++yb_received_seq;
		*buffer = yb_returned;
	}
	else
		*buffer = buf;
	return len;
}

void
yb_apply_receive_ahead(WalReceiverConn *conn, Size max_bytes)
{
	yb_queue_init();
	while (!yb_queue_eos && yb_queue_bytes < max_bytes)
	{
		char	   *buf;
		pgsocket	fd;
		int			len = walrcv_receive(conn, &buf, &fd);
		YbQueuedMessage *m;

		if (len == 0)
			break;
		if (len < 0)
		{
			yb_queue_eos = true;
			break;
		}

		if (yb_queue_count == yb_queue_cap)
		{
			YbQueuedMessage *grown;
			int			i;

			grown = MemoryContextAlloc(yb_queue_cxt,
									   2 * yb_queue_cap * sizeof(YbQueuedMessage));
			for (i = 0; i < yb_queue_count; i++)
				grown[i] = yb_queue[(yb_queue_head + i) % yb_queue_cap];
			pfree(yb_queue);
			yb_queue = grown;
			yb_queue_head = 0;
			yb_queue_cap *= 2;
		}
		m = &yb_queue[(yb_queue_head + yb_queue_count) % yb_queue_cap];
		m->data = yb_queue_copy(buf, len);
		m->len = len;
		m->seq = ++yb_received_seq;
		yb_queue_count++;
		yb_queue_bytes += len;
	}
}

int
yb_apply_queue_length(void)
{
	return yb_queue_count;
}

void
yb_apply_queue_get(int i, char **data, int *len, uint64 *seq)
{
	YbQueuedMessage *m;

	Assert(i >= 0 && i < yb_queue_count);
	m = &yb_queue[(yb_queue_head + i) % yb_queue_cap];
	*data = m->data;
	*len = m->len;
	*seq = m->seq;
}

uint64
yb_apply_current_seq(void)
{
	return yb_current_seq;
}

uint64
yb_apply_next_seq(void)
{
	return yb_received_seq + 1;
}

static uint32
yb_prefetch_hash(const void *key, Size keysize)
{
	const YbPrefetchKey *k = key;

	return hash_any((const unsigned char *) VARDATA_ANY(k->ybctid),
					VARSIZE_ANY_EXHDR(k->ybctid)) ^ murmurhash32(k->relid);
}

static int
yb_prefetch_compare(const void *key1, const void *key2, Size keysize)
{
	const YbPrefetchKey *a = key1;
	const YbPrefetchKey *b = key2;
	Size		len = VARSIZE_ANY_EXHDR(a->ybctid);

	if (a->relid != b->relid || len != VARSIZE_ANY_EXHDR(b->ybctid))
		return 1;
	return memcmp(VARDATA_ANY(a->ybctid), VARDATA_ANY(b->ybctid), len);
}

HTAB *
yb_prefetch_keyset_create(void)
{
	HASHCTL		ctl;

	ctl.keysize = sizeof(YbPrefetchKey);
	ctl.entrysize = sizeof(YbPrefetchKey);
	ctl.hash = yb_prefetch_hash;
	ctl.match = yb_prefetch_compare;
	ctl.hcxt = CurrentMemoryContext;
	return hash_create("YB apply prefetch run keys", 256, &ctl,
					   HASH_ELEM | HASH_FUNCTION | HASH_COMPARE | HASH_CONTEXT);
}

bool
yb_prefetch_keyset_add(HTAB *set, Oid relid, Datum ybctid)
{
	YbPrefetchKey key = {relid, DatumGetByteaPP(ybctid)};
	bool		found;

	(void) hash_search(set, &key, HASH_ENTER, &found);
	return found;
}

static void
yb_prefetch_reset(void)
{
	if (yb_cache_cxt)
		MemoryContextReset(yb_cache_cxt);
	yb_cache = NULL;
	yb_cache_bytes = 0;
}

static void
yb_prefetch_free_tuple(HeapTuple tuple)
{
	yb_cache_bytes -= GetMemoryChunkSpace(tuple);
	heap_freetuple(tuple);
}

static void
yb_prefetch_xact_callback(XactEvent event, void *arg)
{
	switch (event)
	{
		case XACT_EVENT_COMMIT:
		case XACT_EVENT_ABORT:
		case XACT_EVENT_PARALLEL_COMMIT:
		case XACT_EVENT_PARALLEL_ABORT:
			yb_prefetch_reset();
			break;
		default:
			break;
	}
}

static void
yb_prefetch_init(void)
{
	HASHCTL		ctl;

	if (!yb_xact_callback_registered)
	{
		RegisterXactCallback(yb_prefetch_xact_callback, NULL);
		yb_xact_callback_registered = true;
	}
	if (!yb_cache_cxt)
		yb_cache_cxt = AllocSetContextCreate(TopMemoryContext,
											 "YB apply prefetched rows",
											 ALLOCSET_DEFAULT_SIZES);
	if (yb_cache)
		return;

	ctl.keysize = sizeof(YbPrefetchKey);
	ctl.entrysize = sizeof(YbPrefetchEntry);
	ctl.hash = yb_prefetch_hash;
	ctl.match = yb_prefetch_compare;
	ctl.hcxt = yb_cache_cxt;
	yb_cache = hash_create("YB apply prefetched rows", 256, &ctl,
						   HASH_ELEM | HASH_FUNCTION | HASH_COMPARE |
						   HASH_CONTEXT);
}

/* Drop the entries no later message can use, so the cache stays one run. */
static void
yb_prefetch_drop_expired(void)
{
	HASH_SEQ_STATUS status;
	YbPrefetchEntry *entry;
	uint64		seq = yb_apply_current_seq();

	hash_seq_init(&status, yb_cache);
	while ((entry = hash_seq_search(&status)) != NULL)
	{
		HeapTuple	tuple = entry->tuple;
		bytea	   *ybctid = entry->key.ybctid;

		if (entry->valid_until > seq)
			continue;

		/* Remove first: the lookup hashes the key's ybctid. */
		hash_search(yb_cache, &entry->key, HASH_REMOVE, NULL);
		if (tuple)
			yb_prefetch_free_tuple(tuple);
		pfree(ybctid);
	}
}

static int
yb_ybctid_cmp(const void *a, const void *b)
{
	return DatumGetInt32(DirectFunctionCall2(byteacmp,
											 *(const Datum *) a,
											 *(const Datum *) b));
}

/* Every key is absent unless the scan returns it. */
static void
yb_prefetch_enter_keys(Oid relid, Datum *ybctids, int count, uint64 valid_until)
{
	int			i;

	for (i = 0; i < count; i++)
	{
		YbPrefetchKey key = {relid, DatumGetByteaPP(ybctids[i])};
		YbPrefetchEntry *entry;
		bool		found;

		entry = hash_search(yb_cache, &key, HASH_ENTER, &found);
		if (found)
		{
			if (entry->tuple)
				yb_prefetch_free_tuple(entry->tuple);
		}
		else
		{
			MemoryContext oldcxt = MemoryContextSwitchTo(yb_cache_cxt);

			entry->key.ybctid = DatumGetByteaPCopy(ybctids[i]);
			MemoryContextSwitchTo(oldcxt);
		}
		entry->tuple = NULL;
		entry->valid_until = valid_until;
	}
}

/*
 * Four batches' worth of data.  The keys come from a batch's messages, and an
 * UPDATE's local row is about the size of its message.
 */
static int
yb_prefetch_byte_cap(void)
{
	int64		cap;

	cap = (int64) Max(yb_subscription_apply_batch_max_bytes, 1024) * 1024 * 4;

	return (int) Min(cap, INT_MAX);
}

/*
 * Cache the rows the scan returns.  Returns the number kept; *capped is set if
 * any was dropped at the cap.
 */
static int
yb_prefetch_store_rows(TableScanDesc scan, Relation rel, bool *capped)
{
	/* A YB scan fetches into a virtual slot (ybFetchNext). */
	TupleTableSlot *slot = MakeSingleTupleTableSlot(RelationGetDescr(rel),
													&TTSOpsVirtual);
	Oid			relid = RelationGetRelid(rel);
	Size		cap = yb_prefetch_byte_cap();
	int			kept = 0;

	for (;;)
	{
		YbPrefetchKey key;
		YbPrefetchEntry *entry;
		MemoryContext oldcxt;

		yb_scan_desc_fetch_next(scan, slot, relid);
		if (TupIsNull(slot))
			break;

		key.relid = relid;
		key.ybctid = DatumGetByteaPP(TABLETUPLE_YBCTID(slot));
		entry = hash_search(yb_cache, &key, HASH_FIND, NULL);
		if (entry == NULL)
			continue;			/* not asked for; cannot happen */

		/*
		 * Past the cap, forget the key rather than leave it entered: an
		 * entry without a row says the row is absent.
		 */
		if (yb_cache_bytes >= cap)
		{
			bytea	   *ybctid = entry->key.ybctid;

			/* Remove first: the lookup hashes the key's ybctid. */
			hash_search(yb_cache, &entry->key, HASH_REMOVE, NULL);
			pfree(ybctid);
			*capped = true;
			continue;
		}

		oldcxt = MemoryContextSwitchTo(yb_cache_cxt);
		entry->tuple = ExecCopySlotHeapTuple(slot);
		HEAPTUPLE_YBCTID(entry->tuple) = PointerGetDatum(entry->key.ybctid);
		MemoryContextSwitchTo(oldcxt);
		yb_cache_bytes += GetMemoryChunkSpace(entry->tuple);
		kept++;
	}
	ExecDropSingleTupleTableSlot(slot);
	return kept;
}

/*
 * The most keys a run should collect.  After a run that reached the byte cap,
 * as many as it kept rows: its dropped rows were read for nothing, and the
 * change of each would start a run of its own.  The limit doubles again after
 * a run that filled less than half the cap.
 */
int
yb_prefetch_max_keys(void)
{
	return Min(yb_prefetch_key_limit, yb_subscription_apply_prefetch_max_rows);
}

void
yb_prefetch_read(YbPrefetchTable *tables, int ntables, EState *estate,
				 uint64 valid_until)
{
	TableScanDesc *scans;
	YbcPgExecParameters exec_params = estate->yb_exec_params;
	int			i;
	int			kept = 0;
	bool		capped = false;
	Size		bytes_before;

	if (ntables == 0)
		return;

	/*
	 * The keys bound the rows, so do not page by row count, as a parallel scan
	 * reads its bounded range: a paged read costs a round trip per page.  Page
	 * by size only, so that wide rows cannot make one response unbounded.
	 */
	exec_params.yb_fetch_row_limit = 0;
	exec_params.yb_fetch_size_limit = yb_prefetch_byte_cap();

	yb_prefetch_init();
	yb_prefetch_drop_expired();
	bytes_before = yb_cache_bytes;

	/* The path a TID scan takes: no plan, so every column is fetched. */
	scans = palloc(ntables * sizeof(TableScanDesc));
	for (i = 0; i < ntables; i++)
	{
		YbPrefetchTable *t = &tables[i];
		YbTableScanOptions options = {0};

		qsort(t->ybctids, t->count, sizeof(Datum), yb_ybctid_cmp);
		t->count = qunique(t->ybctids, t->count, sizeof(Datum), yb_ybctid_cmp);
		yb_prefetch_enter_keys(RelationGetRelid(t->rel), t->ybctids, t->count,
							   valid_until);

		options.exec_params = &exec_params;
		options.rowmark = YBC_NO_ROW_MARK;
		scans[i] = table_beginscan_tid_yb(t->rel, GetActiveSnapshot(), &options);
		yb_scan_desc_bind_ybctids(scans[i], t->count, t->ybctids);

		/*
		 * Exec sends without waiting, so the scans overlap.  Until the
		 * transaction's read time is picked the tserver rejects a second
		 * request in flight, so the first request has the local tserver pick
		 * it, as it does for one request to several tablets.
		 */
		if (i == 0 && ntables > 1)
			HandleYBStatus(YBCPgEnsureReadPoint());
		yb_scan_desc_exec_select(scans[i]);
	}

	for (i = 0; i < ntables; i++)
	{
		kept += yb_prefetch_store_rows(scans[i], tables[i].rel, &capped);
		table_endscan(scans[i]);
	}
	pfree(scans);

	if (capped)
		yb_prefetch_key_limit = Max(kept, 1);
	else if (yb_prefetch_key_limit < INT_MAX &&
			 yb_cache_bytes < bytes_before + yb_prefetch_byte_cap() / 2)
		yb_prefetch_key_limit = yb_prefetch_key_limit > INT_MAX / 2 ?
			INT_MAX : yb_prefetch_key_limit * 2;
}

bool
yb_prefetch_take(Oid relid, Datum ybctid, HeapTuple *tuple)
{
	YbPrefetchKey key = {relid, DatumGetByteaPP(ybctid)};
	YbPrefetchEntry *entry;

	if (yb_cache == NULL)
		return false;

	entry = hash_search(yb_cache, &key, HASH_FIND, NULL);
	if (entry == NULL || entry->valid_until <= yb_apply_current_seq())
		return false;

	/*
	 * Taken once: the change applying it writes the row, so a later change to
	 * it must read again.  The tuple stays in the cache until the next run or
	 * the end of the local transaction, since the caller's slot points into
	 * it.
	 */
	*tuple = entry->tuple;
	entry->valid_until = 0;
	return true;
}

void
yb_prefetch_invalidate(void)
{
	HASH_SEQ_STATUS status;
	YbPrefetchEntry *entry;

	if (yb_cache == NULL)
		return;

	/* Memory stays, as for a taken row: a caller's slot may point into it. */
	hash_seq_init(&status, yb_cache);
	while ((entry = hash_seq_search(&status)) != NULL)
		entry->valid_until = 0;
}
