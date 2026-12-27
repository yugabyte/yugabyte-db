/*-------------------------------------------------------------------------
 *
 * yb_apply_prefetch.c
 *	  Lookahead over received replication messages, and the local rows of a
 *	  window of them read in one batch for the apply worker's lookups.
 *
 * An UPDATE or DELETE that needs its local row costs a waited read, and the
 * read flushes the write buffer first.  The apply worker instead decodes a
 * window of the messages it has already received (yb_form_window in
 * worker.c), reads the rows of the window's UPDATEs and DELETEs here in one
 * scan per table, and takes each from the cache when it applies the change.
 *
 * A cached row is only good for its window: past it, a change the window did
 * not see may have written the row.  So the cache lives exactly one window,
 * and is dropped when the local transaction ends.
 *
 * Both the read and the cache are bounded in bytes (YB_PREFETCH_BYTE_CAP),
 * since a narrow UPDATE of a wide row is small in the stream but the whole row
 * when read: the read pages at that size, and rows past it are not cached, so
 * their changes read them as without the cache.  The next window collects as
 * many keys as the cap holds of the rows the last one read
 * (yb_window_max_keys).
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * IDENTIFICATION
 *	  src/backend/replication/logical/yb_apply_prefetch.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/table.h"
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
} YbPrefetchEntry;

/* The open window: the messages before yb_window_end; 0 if there is none. */
static uint64 yb_window_end = 0;
static MemoryContext yb_window_cxt = NULL;
static YbPrefetchTable *yb_window_reads = NULL; /* not yet read */
static int	yb_window_nreads = 0;

/* The window's rows, in yb_window_cxt. */
static HTAB *yb_cache = NULL;

/*
 * The bytes of the rows the cache holds.  Not the context's allocation, which
 * keeps the blocks of freed rows until it is reset.
 */
static Size yb_cache_bytes = 0;

/* See yb_window_max_keys. */
static int	yb_window_key_limit = INT_MAX;

static bool yb_xact_callback_registered = false;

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
yb_prefetch_xact_callback(XactEvent event, void *arg)
{
	switch (event)
	{
		case XACT_EVENT_COMMIT:
		case XACT_EVENT_ABORT:
		case XACT_EVENT_PARALLEL_COMMIT:
		case XACT_EVENT_PARALLEL_ABORT:
			yb_window_close();
			break;
		default:
			break;
	}
}

MemoryContext
yb_window_context(void)
{
	if (!yb_xact_callback_registered)
	{
		RegisterXactCallback(yb_prefetch_xact_callback, NULL);
		yb_xact_callback_registered = true;
	}
	if (!yb_window_cxt)
		yb_window_cxt = AllocSetContextCreate(TopMemoryContext,
											  "YB apply lookup window",
											  ALLOCSET_DEFAULT_SIZES);
	return yb_window_cxt;
}

void
yb_window_open(uint64 end_seq, YbPrefetchTable *tables, int ntables)
{
	Assert(yb_window_end == 0);
	yb_window_end = end_seq;
	yb_window_reads = tables;
	yb_window_nreads = ntables;
}

bool
yb_window_covers_current(void)
{
	return yb_apply_current_seq() < yb_window_end;
}

void
yb_window_close(void)
{
	yb_window_end = 0;
	yb_window_reads = NULL;
	yb_window_nreads = 0;
	yb_cache = NULL;
	yb_cache_bytes = 0;
	if (yb_window_cxt)
		MemoryContextReset(yb_window_cxt);
}

int
yb_window_max_keys(void)
{
	return yb_window_key_limit;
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
yb_prefetch_enter_keys(Oid relid, Datum *ybctids, int count)
{
	int			i;

	for (i = 0; i < count; i++)
	{
		YbPrefetchKey key = {relid, DatumGetByteaPP(ybctids[i])};
		YbPrefetchEntry *entry;
		bool		found;

		entry = hash_search(yb_cache, &key, HASH_ENTER, &found);
		if (!found)
			entry->key.ybctid = key.ybctid;
		entry->tuple = NULL;
	}
}

/* Cache the rows the scan returns, up to the cap.  Returns the number kept. */
static int
yb_prefetch_store_rows(TableScanDesc scan, Relation rel)
{
	/* A YB scan fetches into a virtual slot (ybFetchNext). */
	TupleTableSlot *slot = MakeSingleTupleTableSlot(RelationGetDescr(rel),
													&TTSOpsVirtual);
	Oid			relid = RelationGetRelid(rel);
	int			kept = 0;

	for (;;)
	{
		YbPrefetchKey key;
		YbPrefetchEntry *entry;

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
		if (yb_cache_bytes >= YB_PREFETCH_BYTE_CAP)
		{
			hash_search(yb_cache, &entry->key, HASH_REMOVE, NULL);
			continue;
		}

		entry->tuple = ExecCopySlotHeapTuple(slot);
		HEAPTUPLE_YBCTID(entry->tuple) = PointerGetDatum(entry->key.ybctid);
		yb_cache_bytes += GetMemoryChunkSpace(entry->tuple);
		kept++;
	}
	ExecDropSingleTupleTableSlot(slot);
	return kept;
}

/*
 * Read the open window's rows.  The keys bound the rows, so the read is not
 * paged by row count, as a parallel scan reads its bounded range: a paged read
 * costs a round trip per page.  It is paged by size only, so that wide rows
 * cannot make one response unbounded.
 */
static void
yb_window_read(EState *estate)
{
	YbcPgExecParameters exec_params = estate->yb_exec_params;
	TableScanDesc *scans;
	Relation   *rels;
	MemoryContext oldcxt;
	HASHCTL		ctl;
	int			ntables = yb_window_nreads;
	int			kept = 0;
	int			i;

	yb_window_nreads = 0;
	exec_params.yb_fetch_row_limit = 0;
	exec_params.yb_fetch_size_limit = YB_PREFETCH_BYTE_CAP;

	oldcxt = MemoryContextSwitchTo(yb_window_cxt);
	ctl.keysize = sizeof(YbPrefetchKey);
	ctl.entrysize = sizeof(YbPrefetchEntry);
	ctl.hash = yb_prefetch_hash;
	ctl.match = yb_prefetch_compare;
	ctl.hcxt = yb_window_cxt;
	yb_cache = hash_create("YB apply lookup window rows", 256, &ctl,
						   HASH_ELEM | HASH_FUNCTION | HASH_COMPARE |
						   HASH_CONTEXT);

	/*
	 * The scans must see the writes this transaction has buffered.  pggate
	 * sends them with the first read only, and the scans below go out without
	 * waiting, so a second table's scan could read without them, and its rows
	 * would be cached stale or absent.  One table's scan carries them itself.
	 */
	if (ntables > 1)
		YBFlushBufferedOperations(YBCMakeFlushDebugContextEndOfTopLevelStmt());

	/* The path a TID scan takes: no plan, so every column is fetched. */
	scans = palloc(ntables * sizeof(TableScanDesc));
	rels = palloc(ntables * sizeof(Relation));
	for (i = 0; i < ntables; i++)
	{
		YbPrefetchTable *t = &yb_window_reads[i];
		YbTableScanOptions options = {0};

		/* Locked: the local transaction has applied a change to it. */
		rels[i] = table_open(t->relid, NoLock);
		qsort(t->ybctids, t->count, sizeof(Datum), yb_ybctid_cmp);
		t->count = qunique(t->ybctids, t->count, sizeof(Datum), yb_ybctid_cmp);
		yb_prefetch_enter_keys(t->relid, t->ybctids, t->count);

		options.exec_params = &exec_params;
		options.rowmark = YBC_NO_ROW_MARK;
		scans[i] = table_beginscan_tid_yb(rels[i], GetActiveSnapshot(),
										  &options);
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
		kept += yb_prefetch_store_rows(scans[i], rels[i]);
		table_endscan(scans[i]);
		table_close(rels[i], NoLock);
	}
	MemoryContextSwitchTo(oldcxt);
	elog(DEBUG2, "batched lookup of %d rows of %d tables", kept, ntables);

	if (kept > 0)
		yb_window_key_limit =
			(int) Max(Min(YB_PREFETCH_BYTE_CAP / Max(yb_cache_bytes / kept, 1),
						  INT_MAX), 1);
}

bool
yb_window_take(EState *estate, Oid relid, Datum ybctid, HeapTuple *tuple)
{
	YbPrefetchKey key = {relid, DatumGetByteaPP(ybctid)};
	YbPrefetchEntry *entry;

	if (!yb_window_covers_current())
		return false;
	if (yb_window_nreads > 0)
		yb_window_read(estate);
	if (yb_cache == NULL)
		return false;

	entry = hash_search(yb_cache, &key, HASH_FIND, NULL);
	if (entry == NULL)
		return false;

	/*
	 * The tuple stays in the cache until the window closes, since the
	 * caller's slot points into it.  No later change of the window has the
	 * same key, so no other lookup takes it.
	 */
	*tuple = entry->tuple;
	return true;
}
