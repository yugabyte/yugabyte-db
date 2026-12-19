/*-------------------------------------------------------------------------
 *
 * yb_apply_prefetch.h
 *	  Lookahead over received replication messages, and local rows read in
 *	  batches for the apply worker's UPDATE and DELETE lookups.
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
#include "utils/relcache.h"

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

typedef struct YbPrefetchTable
{
	Relation	rel;
	Datum	   *ybctids;
	int			count;
} YbPrefetchTable;

/*
 * Read the tables' rows at their ybctids, one scan per table, all sent before
 * any is waited for.  Each row is cached, or cached as absent, for the
 * messages before valid_until.
 */
extern void yb_prefetch_read(YbPrefetchTable *tables, int ntables,
							 EState *estate, uint64 valid_until);

/* The most keys a run of batched lookups should collect. */
extern int	yb_prefetch_max_keys(void);

/*
 * A set of (relid, ybctid) keys in the current memory context; add returns
 * whether the key was already in it.
 */
extern HTAB *yb_prefetch_keyset_create(void);
extern bool yb_prefetch_keyset_add(HTAB *set, Oid relid, Datum ybctid);

/*
 * Take the cached row for this key, valid for the message being applied.
 * Returns false if there is none; *tuple is NULL for a row that is absent.
 */
extern bool yb_prefetch_take(Oid relid, Datum ybctid, HeapTuple *tuple);

/* Make every cached row unusable, for a change that may write any of them. */
extern void yb_prefetch_invalidate(void);

#endif							/* YB_APPLY_PREFETCH_H */
