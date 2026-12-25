/*-------------------------------------------------------------------------
 *
 * yb_apply_prefetch.h
 *	  Lookahead over received replication messages, and the local rows of a
 *	  window of them read in one batch for the apply worker's lookups.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * src/include/replication/yb_apply_prefetch.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef YB_APPLY_PREFETCH_H
#define YB_APPLY_PREFETCH_H

#include "access/htup.h"
#include "nodes/execnodes.h"
#include "replication/walreceiver.h"
#include "utils/hsearch.h"

/*
 * walrcv_receive, through a queue of messages already received.  Each message
 * gets a sequence number, in arrival order; a returned buffer stays valid until
 * the next call.
 */
extern int	yb_apply_receive(WalReceiverConn *conn, char **buffer,
							 pgsocket *wait_fd);

/* Queue what has already arrived, without waiting, up to max_bytes queued. */
extern void yb_apply_receive_ahead(WalReceiverConn *conn, Size max_bytes);

extern int	yb_apply_queue_length(void);
extern void yb_apply_queue_get(int i, char **data, int *len, uint64 *seq);

/* Sequence number of the message last returned by yb_apply_receive. */
extern uint64 yb_apply_current_seq(void);

/* Sequence number the next message to arrive will get. */
extern uint64 yb_apply_next_seq(void);

/* The most bytes of rows a window reads and caches. */
#define YB_PREFETCH_BYTE_CAP (16 * 1024 * 1024)

typedef struct YbPrefetchTable
{
	Oid			relid;
	Datum	   *ybctids;
	int			count;
} YbPrefetchTable;

/*
 * A window: the messages from the one being applied up to, not including,
 * end_seq, whose UPDATEs and DELETEs read the rows of tables at their ybctids.
 * The tables and keys are allocated in yb_window_context(); the rows are read
 * at the window's first lookup.  The window closes at the first message past
 * it and when the local transaction ends.
 */
extern MemoryContext yb_window_context(void);
extern void yb_window_open(uint64 end_seq, YbPrefetchTable *tables,
						   int ntables);
extern bool yb_window_covers_current(void);
extern void yb_window_close(void);

/* The most keys the next window should collect, from the last one's rows. */
extern int	yb_window_max_keys(void);

/*
 * Take the row of a key of the open window.  Returns false if the window has
 * no entry for it; *tuple is NULL for a row that is absent.
 */
extern bool yb_window_take(EState *estate, Oid relid, Datum ybctid,
						   HeapTuple *tuple);

/*
 * A set of (relid, ybctid) keys in the current memory context; add returns
 * whether the key was already in it.
 */
extern HTAB *yb_prefetch_keyset_create(void);
extern bool yb_prefetch_keyset_add(HTAB *set, Oid relid, Datum ybctid);

#endif							/* YB_APPLY_PREFETCH_H */
