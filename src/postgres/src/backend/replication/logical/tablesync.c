/*-------------------------------------------------------------------------
 * tablesync.c
 *	  PostgreSQL logical replication: initial table data synchronization
 *
 * Copyright (c) 2012-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  src/backend/replication/logical/tablesync.c
 *
 * NOTES
 *	  This file contains code for initial table data synchronization for
 *	  logical replication.
 *
 *	  The initial data synchronization is done separately for each table,
 *	  in a separate apply worker that only fetches the initial snapshot data
 *	  from the publisher and then synchronizes the position in the stream with
 *	  the leader apply worker.
 *
 *	  There are several reasons for doing the synchronization this way:
 *	   - It allows us to parallelize the initial data synchronization
 *		 which lowers the time needed for it to happen.
 *	   - The initial synchronization does not have to hold the xid and LSN
 *		 for the time it takes to copy data of all tables, causing less
 *		 bloat and lower disk consumption compared to doing the
 *		 synchronization in a single process for the whole database.
 *	   - It allows us to synchronize any tables added after the initial
 *		 synchronization has finished.
 *
 *	  The stream position synchronization works in multiple steps:
 *	   - Apply worker requests a tablesync worker to start, setting the new
 *		 table state to INIT.
 *	   - Tablesync worker starts; changes table state from INIT to DATASYNC while
 *		 copying.
 *	   - Tablesync worker does initial table copy; there is a FINISHEDCOPY (sync
 *		 worker specific) state to indicate when the copy phase has completed, so
 *		 if the worker crashes with this (non-memory) state then the copy will not
 *		 be re-attempted.
 *	   - Tablesync worker then sets table state to SYNCWAIT; waits for state change.
 *	   - Apply worker periodically checks for tables in SYNCWAIT state.  When
 *		 any appear, it sets the table state to CATCHUP and starts loop-waiting
 *		 until either the table state is set to SYNCDONE or the sync worker
 *		 exits.
 *	   - After the sync worker has seen the state change to CATCHUP, it will
 *		 read the stream and apply changes (acting like an apply worker) until
 *		 it catches up to the specified stream position.  Then it sets the
 *		 state to SYNCDONE.  There might be zero changes applied between
 *		 CATCHUP and SYNCDONE, because the sync worker might be ahead of the
 *		 apply worker.
 *	   - Once the state is set to SYNCDONE, the apply will continue tracking
 *		 the table until it reaches the SYNCDONE stream position, at which
 *		 point it sets state to READY and stops tracking.  Again, there might
 *		 be zero changes in between.
 *
 *	  So the state progression is always: INIT -> DATASYNC -> FINISHEDCOPY
 *	  -> SYNCWAIT -> CATCHUP -> SYNCDONE -> READY.
 *
 *	  The catalog pg_subscription_rel is used to keep information about
 *	  subscribed tables and their state.  The catalog holds all states
 *	  except SYNCWAIT and CATCHUP which are only in shared memory.
 *
 *	  Example flows look like this:
 *	   - Apply is in front:
 *		  sync:8
 *			-> set in catalog FINISHEDCOPY
 *			-> set in memory SYNCWAIT
 *		  apply:10
 *			-> set in memory CATCHUP
 *			-> enter wait-loop
 *		  sync:10
 *			-> set in catalog SYNCDONE
 *			-> exit
 *		  apply:10
 *			-> exit wait-loop
 *			-> continue rep
 *		  apply:11
 *			-> set in catalog READY
 *
 *	   - Sync is in front:
 *		  sync:10
 *			-> set in catalog FINISHEDCOPY
 *			-> set in memory SYNCWAIT
 *		  apply:8
 *			-> set in memory CATCHUP
 *			-> continue per-table filtering
 *		  sync:10
 *			-> set in catalog SYNCDONE
 *			-> exit
 *		  apply:10
 *			-> set in catalog READY
 *			-> stop per-table filtering
 *			-> continue rep
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/table.h"
#include "access/xact.h"
#include "catalog/indexing.h"
#include "catalog/pg_subscription_rel.h"
#include "catalog/pg_type.h"
#include "commands/copy.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "parser/parse_relation.h"
#include "pgstat.h"
#include "replication/logicallauncher.h"
#include "replication/logicalrelation.h"
#include "replication/logicalworker.h"
#include "replication/origin.h"
#include "replication/slot.h"
#include "replication/walreceiver.h"
#include "replication/worker_internal.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/lmgr.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/rls.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/usercontext.h"
#include "utils/wait_event.h"

/* YB includes */
#include "access/genam.h"
#include "access/tableam.h"
#include "catalog/index.h"
#include "catalog/partition.h"
#include "catalog/pg_inherits.h"
#include "commands/tablecmds.h"
#include "commands/yb_cmds.h"
#include "pg_yb_utils.h"
#include "utils/fmgroids.h"
#include "utils/memutils.h"
#include "utils/relcache.h"
#include "utils/uuid.h"
#include "yb/yql/pggate/ybc_pggate.h"

List	   *table_states_not_ready = NIL;

static StringInfo copybuf = NULL;

/* YB declarations */
pg_noreturn static void YbExitNoApplyWorker(void);
static const char *yb_universe_uuid_hex(void);
static void YbRemovePartialCopy(void);
static Oid	yb_logicalrep_overlapping_sync(Oid relid, Oid subid,
										   bool copying_only,
										   Oid *other_relid);
static int	yb_overlap_errdetail(Oid relid, Oid other_relid);
static void yb_advance_sync_origin(ReplOriginId originid, XLogRecPtr startpos);
static void yb_copy_from_buffered(CopyFromState cstate);
static List *yb_target_relids(Oid relid, LOCKMODE lockmode);
static void yb_wait_for_apply_before_copy(XLogRecPtr snapshot_lsn);
static void yb_prune_copies_in_flight(bool *started_tx);
static void yb_stop_waiting_copies(XLogRecPtr pos);

/*
 * YB: Tables whose copy this apply worker let start and that are not READY
 * yet.  A replicated DDL waits for them; see YbSyncTablesBeforeDdl().
 */
static List *yb_copies_in_flight = NIL;

/* YB: a table waits for this apply worker; see YbSyncWaitsForPosition(). */
static bool yb_sync_waits_for_apply = false;

/* YB: the apply worker is waiting for those tables at a replicated DDL. */
static bool yb_waiting_at_ddl = false;

/* YB: the transaction whose replicated DDL last found none of them. */
static XLogRecPtr yb_ddl_synced_pos = InvalidXLogRecPtr;

/*
 * Wait until the relation sync state is set in the catalog to the expected
 * one; return true when it happens.
 *
 * Returns false if the table sync worker or the table itself have
 * disappeared, or the table state has been reset.
 *
 * Currently, this is used in the apply worker when transitioning from
 * CATCHUP state to SYNCDONE.
 */
static bool
wait_for_table_state_change(Oid relid, char expected_state)
{
	char		state;

	for (;;)
	{
		LogicalRepWorker *worker;
		XLogRecPtr	statelsn;

		CHECK_FOR_INTERRUPTS();

		/* YB: read the state as of now, not the last catalog read time */
		if (IsYugaByteEnabled())
			YbResetCatalogReadState();

		InvalidateCatalogSnapshot();
		state = GetSubscriptionRelState(MyLogicalRepWorker->subid,
										relid, &statelsn);

		if (state == SUBREL_STATE_UNKNOWN)
			break;

		if (state == expected_state)
			return true;

		/* Check if the sync worker is still running and bail if not. */
		LWLockAcquire(LogicalRepWorkerLock, LW_SHARED);
		worker = logicalrep_worker_find(WORKERTYPE_TABLESYNC,
										MyLogicalRepWorker->subid, relid,
										false);
		LWLockRelease(LogicalRepWorkerLock);
		if (!worker)
			break;

		(void) WaitLatch(MyLatch,
						 WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
						 1000L, WAIT_EVENT_LOGICAL_SYNC_STATE_CHANGE);

		ResetLatch(MyLatch);
	}

	return false;
}

/*
 * Wait until the apply worker changes the state of our synchronization
 * worker to the expected one.
 *
 * Used when transitioning from SYNCWAIT state to CATCHUP.
 *
 * Returns false if the apply worker has disappeared.
 */
static bool
wait_for_worker_state_change(char expected_state)
{
	int			rc;

	for (;;)
	{
		LogicalRepWorker *worker;

		CHECK_FOR_INTERRUPTS();

		/*
		 * Done if already in correct state.  (We assume this fetch is atomic
		 * enough to not give a misleading answer if we do it with no lock.)
		 */
		if (MyLogicalRepWorker->relstate == expected_state)
			return true;

		/*
		 * Bail out if the apply worker has died, else signal it we're
		 * waiting.
		 */
		LWLockAcquire(LogicalRepWorkerLock, LW_SHARED);
		worker = logicalrep_worker_find(WORKERTYPE_APPLY,
										MyLogicalRepWorker->subid, InvalidOid,
										false);
		if (worker && worker->proc)
			logicalrep_worker_wakeup_ptr(worker);
		LWLockRelease(LogicalRepWorkerLock);

		/* YB: see YbExitNoApplyWorker */
		if (IsYugaByteEnabled() &&
			!yb_logicalrep_owns_subscription(MyLogicalRepWorker->subid))
			YbExitNoApplyWorker();

		if (!worker)
			break;

		/*
		 * Wait.  We expect to get a latch signal back from the apply worker,
		 * but use a timeout in case it dies without sending one.
		 */
		rc = WaitLatch(MyLatch,
					   WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
					   1000L, WAIT_EVENT_LOGICAL_SYNC_STATE_CHANGE);

		if (rc & WL_LATCH_SET)
			ResetLatch(MyLatch);
	}

	return false;
}

/*
 * Handle table synchronization cooperation from the synchronization
 * worker.
 *
 * If the sync worker is in CATCHUP state and reached (or passed) the
 * predetermined synchronization point in the WAL stream, mark the table as
 * SYNCDONE and finish.
 */
void
ProcessSyncingTablesForSync(XLogRecPtr current_lsn)
{
	SpinLockAcquire(&MyLogicalRepWorker->relmutex);

	if (MyLogicalRepWorker->relstate == SUBREL_STATE_CATCHUP &&
		current_lsn >= MyLogicalRepWorker->relstate_lsn)
	{
		TimeLineID	tli;
		char		syncslotname[NAMEDATALEN] = {0};
		char		originname[NAMEDATALEN] = {0};

		MyLogicalRepWorker->relstate = SUBREL_STATE_SYNCDONE;
		MyLogicalRepWorker->relstate_lsn = current_lsn;

		SpinLockRelease(&MyLogicalRepWorker->relmutex);

		/*
		 * UpdateSubscriptionRelState must be called within a transaction.
		 */
		if (!IsTransactionState())
			StartTransactionCommand();

		UpdateSubscriptionRelState(MyLogicalRepWorker->subid,
								   MyLogicalRepWorker->relid,
								   MyLogicalRepWorker->relstate,
								   MyLogicalRepWorker->relstate_lsn,
								   false);

		/*
		 * End streaming so that LogRepWorkerWalRcvConn can be used to drop
		 * the slot.
		 */
		walrcv_endstreaming(LogRepWorkerWalRcvConn, &tli);

		/*
		 * Cleanup the tablesync slot.
		 *
		 * This has to be done after updating the state because otherwise if
		 * there is an error while doing the database operations we won't be
		 * able to rollback dropped slot.
		 */
		ReplicationSlotNameForTablesync(MyLogicalRepWorker->subid,
										MyLogicalRepWorker->relid,
										syncslotname,
										sizeof(syncslotname));

		/*
		 * It is important to give an error if we are unable to drop the slot,
		 * otherwise, it won't be dropped till the corresponding subscription
		 * is dropped. So passing missing_ok = false.
		 */
		ReplicationSlotDropAtPubNode(LogRepWorkerWalRcvConn, syncslotname, false);

		CommitTransactionCommand();
		pgstat_report_stat(false);

		/*
		 * Start a new transaction to clean up the tablesync origin tracking.
		 * This transaction will be ended within the FinishSyncWorker(). Now,
		 * even, if we fail to remove this here, the apply worker will ensure
		 * to clean it up afterward.
		 *
		 * We need to do this after the table state is set to SYNCDONE.
		 * Otherwise, if an error occurs while performing the database
		 * operation, the worker will be restarted and the in-memory state of
		 * replication progress (remote_lsn) won't be rolled-back which would
		 * have been cleared before restart. So, the restarted worker will use
		 * invalid replication progress state resulting in replay of
		 * transactions that have already been applied.
		 */
		StartTransactionCommand();

		ReplicationOriginNameForLogicalRep(MyLogicalRepWorker->subid,
										   MyLogicalRepWorker->relid,
										   originname,
										   sizeof(originname));

		/*
		 * Resetting the origin session removes the ownership of the slot.
		 * This is needed to allow the origin to be dropped.
		 */
		replorigin_session_reset();
		replorigin_xact_clear(true);

		/*
		 * Drop the tablesync's origin tracking if exists.
		 *
		 * There is a chance that the user is concurrently performing refresh
		 * for the subscription where we remove the table state and its origin
		 * or the apply worker would have removed this origin. So passing
		 * missing_ok = true.
		 */
		replorigin_drop_by_name(originname, true, false);

		FinishSyncWorker();
	}
	else
		SpinLockRelease(&MyLogicalRepWorker->relmutex);
}

/*
 * Handle table synchronization cooperation from the apply worker.
 *
 * Walk over all subscription tables that are individually tracked by the
 * apply process (currently, all that have state other than
 * SUBREL_STATE_READY) and manage synchronization for them.
 *
 * If there are tables that need synchronizing and are not being synchronized
 * yet, start sync workers for them (if there are free slots for sync
 * workers).  To prevent starting the sync worker for the same relation at a
 * high frequency after a failure, we store its last start time with each sync
 * state info.  We start the sync worker for the same relation after waiting
 * at least wal_retrieve_retry_interval.
 *
 * For tables that are being synchronized already, check if sync workers
 * either need action from the apply worker or have finished.  This is the
 * SYNCWAIT to CATCHUP transition.
 *
 * If the synchronization position is reached (SYNCDONE), then the table can
 * be marked as READY and is no longer tracked.
 */
void
ProcessSyncingTablesForApply(XLogRecPtr current_lsn)
{
	struct tablesync_start_time_mapping
	{
		Oid			relid;
		TimestampTz last_start_time;
	};
	static HTAB *last_start_times = NULL;
	ListCell   *lc;
	bool		started_tx;
	bool		should_exit = false;
	Relation	rel = NULL;

	Assert(!IsTransactionState());

	/* We need up-to-date sync state info for subscription tables here. */
	FetchRelationStates(NULL, NULL, &started_tx);

	yb_sync_waits_for_apply = false;

	/* YB: a replicated DDL must not wait for a table that is done. */
	if (yb_copies_in_flight != NIL)
		yb_prune_copies_in_flight(&started_tx);

	/*
	 * Prepare a hash table for tracking last start times of workers, to avoid
	 * immediate restarts.  We don't need it if there are no tables that need
	 * syncing.
	 */
	if (table_states_not_ready != NIL && !last_start_times)
	{
		HASHCTL		ctl;

		ctl.keysize = sizeof(Oid);
		ctl.entrysize = sizeof(struct tablesync_start_time_mapping);
		last_start_times = hash_create("Logical replication table sync worker start times",
									   256, &ctl, HASH_ELEM | HASH_BLOBS);
	}

	/*
	 * Clean up the hash table when we're done with all tables (just to
	 * release the bit of memory).
	 */
	else if (table_states_not_ready == NIL && last_start_times)
	{
		hash_destroy(last_start_times);
		last_start_times = NULL;
	}

	/*
	 * Process all tables that are being synchronized.
	 */
	foreach(lc, table_states_not_ready)
	{
		SubscriptionRelState *rstate = (SubscriptionRelState *) lfirst(lc);

		if (!started_tx)
		{
			StartTransactionCommand();
			started_tx = true;
		}

		Assert(get_rel_relkind(rstate->relid) != RELKIND_SEQUENCE);

		if (rstate->state == SUBREL_STATE_SYNCDONE)
		{
			/*
			 * Apply has caught up to the position where the table sync has
			 * finished.  Mark the table as ready so that the apply will just
			 * continue to replicate it normally.
			 */
			if (current_lsn >= rstate->lsn)
			{
				char		originname[NAMEDATALEN];

				rstate->state = SUBREL_STATE_READY;
				rstate->lsn = current_lsn;

				/*
				 * Remove the tablesync origin tracking if exists.
				 *
				 * There is a chance that the user is concurrently performing
				 * refresh for the subscription where we remove the table
				 * state and its origin or the tablesync worker would have
				 * already removed this origin. We can't rely on tablesync
				 * worker to remove the origin tracking as if there is any
				 * error while dropping we won't restart it to drop the
				 * origin. So passing missing_ok = true.
				 *
				 * Lock the subscription and origin in the same order as we
				 * are doing during DDL commands to avoid deadlocks. See
				 * AlterSubscription_refresh.
				 */
				LockSharedObject(SubscriptionRelationId, MyLogicalRepWorker->subid,
								 0, AccessShareLock);

				if (!rel)
					rel = table_open(SubscriptionRelRelationId, RowExclusiveLock);

				ReplicationOriginNameForLogicalRep(MyLogicalRepWorker->subid,
												   rstate->relid,
												   originname,
												   sizeof(originname));
				replorigin_drop_by_name(originname, true, false);

				/*
				 * Update the state to READY only after the origin cleanup.
				 */
				UpdateSubscriptionRelState(MyLogicalRepWorker->subid,
										   rstate->relid, rstate->state,
										   rstate->lsn, true);

				/* YB: a DDL in the next transaction need not wait for it. */
				yb_copies_in_flight = list_delete_oid(yb_copies_in_flight,
													  rstate->relid);
			}
			else
				yb_sync_waits_for_apply = true; /* YB */
		}
		else
		{
			LogicalRepWorker *syncworker;

			/* YB declarations */
			bool		yb_let_copy_start = false;

			/*
			 * Look for a sync worker for this relation.
			 */
			LWLockAcquire(LogicalRepWorkerLock, LW_SHARED);

			syncworker = logicalrep_worker_find(WORKERTYPE_TABLESYNC,
												MyLogicalRepWorker->subid,
												rstate->relid, false);

			if (syncworker)
			{
				/* Found one, update our copy of its state */
				SpinLockAcquire(&syncworker->relmutex);
				rstate->state = syncworker->relstate;
				rstate->lsn = syncworker->relstate_lsn;
				if (rstate->state == SUBREL_STATE_SYNCWAIT)
				{
					/*
					 * Sync worker is waiting for apply.  Tell sync worker it
					 * can catchup now.
					 */
					syncworker->relstate = SUBREL_STATE_CATCHUP;
					syncworker->relstate_lsn =
						Max(syncworker->relstate_lsn, current_lsn);
				}

				/*
				 * YB: every replicated DDL up to the copy's snapshot has run
				 * here, so the copy may start; see
				 * yb_wait_for_apply_before_copy().
				 */
				if (!XLogRecPtrIsInvalid(syncworker->yb_copy_snapshot_lsn) &&
					!syncworker->yb_copy_released && !yb_waiting_at_ddl)
				{
					if (syncworker->yb_copy_snapshot_lsn <= current_lsn)
					{
						syncworker->yb_copy_released = true;
						yb_let_copy_start = true;
					}
					else
						yb_sync_waits_for_apply = true;
				}
				SpinLockRelease(&syncworker->relmutex);

				if (yb_let_copy_start)
				{
					MemoryContext yb_oldctx = MemoryContextSwitchTo(CacheMemoryContext);

					yb_copies_in_flight = list_append_unique_oid(yb_copies_in_flight,
																 rstate->relid);
					MemoryContextSwitchTo(yb_oldctx);
					if (syncworker->proc)
						logicalrep_worker_wakeup_ptr(syncworker);
				}

				/* If we told worker to catch up, wait for it. */
				if (rstate->state == SUBREL_STATE_SYNCWAIT)
				{
					/* Signal the sync worker, as it may be waiting for us. */
					if (syncworker->proc)
						logicalrep_worker_wakeup_ptr(syncworker);

					/* Now safe to release the LWLock */
					LWLockRelease(LogicalRepWorkerLock);

					if (started_tx)
					{
						/*
						 * We must commit the existing transaction to release
						 * the existing locks before entering a busy loop.
						 * This is required to avoid any undetected deadlocks
						 * due to any existing lock as deadlock detector won't
						 * be able to detect the waits on the latch.
						 *
						 * Also close any tables prior to the commit.
						 */
						if (rel)
						{
							table_close(rel, NoLock);
							rel = NULL;
						}
						CommitTransactionCommand();
						pgstat_report_stat(false);
					}

					/*
					 * Enter busy loop and wait for synchronization worker to
					 * reach expected state (or die trying).
					 */
					StartTransactionCommand();
					started_tx = true;

					wait_for_table_state_change(rstate->relid,
												SUBREL_STATE_SYNCDONE);
				}
				else
					LWLockRelease(LogicalRepWorkerLock);
			}
			else
			{
				/*
				 * If there is no sync worker for this table yet, count
				 * running sync workers for this subscription, while we have
				 * the lock.
				 */
				int			nsyncworkers =
					logicalrep_sync_worker_count(MyLogicalRepWorker->subid);
				struct tablesync_start_time_mapping *hentry;
				bool		found;

				/* Now safe to release the LWLock */
				LWLockRelease(LogicalRepWorkerLock);

				/*
				 * YB: at a replicated DDL, start no copy; it would only wait
				 * for this worker.
				 */
				if (yb_waiting_at_ddl &&
					!list_member_oid(yb_copies_in_flight, rstate->relid))
					continue;

				hentry = hash_search(last_start_times, &rstate->relid,
									 HASH_ENTER, &found);
				if (!found)
					hentry->last_start_time = 0;

				launch_sync_worker(WORKERTYPE_TABLESYNC, nsyncworkers,
								   rstate->relid, &hentry->last_start_time);
			}
		}
	}

	/* Close table if opened */
	if (rel)
		table_close(rel, NoLock);


	if (started_tx)
	{
		/*
		 * Even when the two_phase mode is requested by the user, it remains
		 * as 'pending' until all tablesyncs have reached READY state.
		 *
		 * When this happens, we restart the apply worker and (if the
		 * conditions are still ok) then the two_phase tri-state will become
		 * 'enabled' at that time.
		 *
		 * Note: If the subscription has no tables then leave the state as
		 * PENDING, which allows ALTER SUBSCRIPTION ... REFRESH PUBLICATION to
		 * work.
		 */
		if (MySubscription->twophasestate == LOGICALREP_TWOPHASE_STATE_PENDING)
		{
			CommandCounterIncrement();	/* make updates visible */
			if (AllTablesyncsReady())
			{
				ereport(LOG,
						(errmsg("logical replication apply worker for subscription \"%s\" will restart so that two_phase can be enabled",
								MySubscription->name)));
				should_exit = true;
			}
		}

		CommitTransactionCommand();
		pgstat_report_stat(true);
	}

	if (should_exit)
	{
		/*
		 * Reset the last-start time for this worker so that the launcher will
		 * restart it without waiting for wal_retrieve_retry_interval.
		 */
		ApplyLauncherForgetWorkerStartTime(MySubscription->oid);

		proc_exit(0);
	}
}

/*
 * Create list of columns for COPY based on logical relation mapping.
 */
static List *
make_copy_attnamelist(LogicalRepRelMapEntry *rel)
{
	List	   *attnamelist = NIL;
	int			i;

	for (i = 0; i < rel->remoterel.natts; i++)
	{
		attnamelist = lappend(attnamelist,
							  makeString(rel->remoterel.attnames[i]));
	}


	return attnamelist;
}

/*
 * Data source callback for the COPY FROM, which reads from the remote
 * connection and passes the data back to our local COPY.
 */
static int
copy_read_data(void *outbuf, int minread, int maxread)
{
	int			bytesread = 0;
	int			avail;

	/* If there are some leftover data from previous read, use it. */
	avail = copybuf->len - copybuf->cursor;
	if (avail)
	{
		if (avail > maxread)
			avail = maxread;
		memcpy(outbuf, &copybuf->data[copybuf->cursor], avail);
		copybuf->cursor += avail;
		maxread -= avail;
		bytesread += avail;
	}

	while (maxread > 0 && bytesread < minread)
	{
		pgsocket	fd = PGINVALID_SOCKET;
		int			len;
		char	   *buf = NULL;

		for (;;)
		{
			/* Try read the data. */
			len = walrcv_receive(LogRepWorkerWalRcvConn, &buf, &fd);

			CHECK_FOR_INTERRUPTS();

			if (len == 0)
				break;
			else if (len < 0)
				return bytesread;
			else
			{
				/* Process the data */
				copybuf->data = buf;
				copybuf->len = len;
				copybuf->cursor = 0;

				avail = copybuf->len - copybuf->cursor;
				if (avail > maxread)
					avail = maxread;
				memcpy(outbuf, &copybuf->data[copybuf->cursor], avail);
				outbuf = (char *) outbuf + avail;
				copybuf->cursor += avail;
				maxread -= avail;
				bytesread += avail;
			}

			if (maxread <= 0 || bytesread >= minread)
				return bytesread;
		}

		/*
		 * Wait for more data or latch.
		 */
		(void) WaitLatchOrSocket(MyLatch,
								 WL_SOCKET_READABLE | WL_LATCH_SET |
								 WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
								 fd, 1000L, WAIT_EVENT_LOGICAL_SYNC_DATA);

		ResetLatch(MyLatch);
	}

	return bytesread;
}


/*
 * Get information about remote relation in similar fashion the RELATION
 * message provides during replication.
 *
 * This function also returns (a) the relation qualifications to be used in
 * the COPY command, and (b) whether the remote relation has published any
 * generated column.
 */
static void
fetch_remote_table_info(char *nspname, char *relname, LogicalRepRelation *lrel,
						List **qual, bool *gencol_published)
{
	WalRcvExecResult *res;
	StringInfoData cmd;
	TupleTableSlot *slot;
	Oid			tableRow[] = {OIDOID, CHAROID, CHAROID};
	Oid			attrRow[] = {INT2OID, TEXTOID, OIDOID, BOOLOID, BOOLOID};
	Oid			qualRow[] = {TEXTOID};
	bool		isnull;
	int			natt;
	StringInfo	pub_names = NULL;
	Bitmapset  *included_cols = NULL;
	int			server_version = walrcv_server_version(LogRepWorkerWalRcvConn);

	lrel->nspname = nspname;
	lrel->relname = relname;

	/* First fetch Oid and replica identity. */
	initStringInfo(&cmd);
	appendStringInfo(&cmd, "SELECT c.oid, c.relreplident, c.relkind"
					 "  FROM pg_catalog.pg_class c"
					 "  INNER JOIN pg_catalog.pg_namespace n"
					 "        ON (c.relnamespace = n.oid)"
					 " WHERE n.nspname = %s"
					 "   AND c.relname = %s",
					 quote_literal_cstr(nspname),
					 quote_literal_cstr(relname));
	res = walrcv_exec(LogRepWorkerWalRcvConn, cmd.data,
					  lengthof(tableRow), tableRow);

	if (res->status != WALRCV_OK_TUPLES)
		ereport(ERROR,
				(errcode(ERRCODE_CONNECTION_FAILURE),
				 errmsg("could not fetch table info for table \"%s.%s\" from publisher: %s",
						nspname, relname, res->err)));

	slot = MakeSingleTupleTableSlot(res->tupledesc, &TTSOpsMinimalTuple);
	if (!tuplestore_gettupleslot(res->tuplestore, true, false, slot))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("table \"%s.%s\" not found on publisher",
						nspname, relname)));

	lrel->remoteid = DatumGetObjectId(slot_getattr(slot, 1, &isnull));
	Assert(!isnull);
	lrel->replident = DatumGetChar(slot_getattr(slot, 2, &isnull));
	Assert(!isnull);
	lrel->relkind = DatumGetChar(slot_getattr(slot, 3, &isnull));
	Assert(!isnull);

	ExecDropSingleTupleTableSlot(slot);
	walrcv_clear_result(res);


	/*
	 * Get column lists for each relation.
	 *
	 * We need to do this before fetching info about column names and types,
	 * so that we can skip columns that should not be replicated.
	 */
	if (server_version >= 150000)
	{
		WalRcvExecResult *pubres;
		TupleTableSlot *tslot;
		Oid			attrsRow[] = {INT2VECTOROID};

		/* Build the pub_names comma-separated string. */
		pub_names = makeStringInfo();
		GetPublicationsStr(MySubscription->publications, pub_names, true);

		/*
		 * Fetch info about column lists for the relation (from all the
		 * publications).
		 */
		resetStringInfo(&cmd);

		if (server_version >= 190000)
		{
			/*
			 * We can pass both publication names and relid to
			 * pg_get_publication_tables() since version 19.
			 */
			appendStringInfo(&cmd,
							 "SELECT DISTINCT"
							 "  (CASE WHEN (array_length(gpt.attrs, 1) = c.relnatts)"
							 "   THEN NULL ELSE gpt.attrs END)"
							 "  FROM pg_get_publication_tables(ARRAY[%s], %u) gpt,"
							 "  pg_class c"
							 " WHERE c.oid = gpt.relid",
							 pub_names->data,
							 lrel->remoteid);
		}
		else
			appendStringInfo(&cmd,
							 "SELECT DISTINCT"
							 "  (CASE WHEN (array_length(gpt.attrs, 1) = c.relnatts)"
							 "   THEN NULL ELSE gpt.attrs END)"
							 "  FROM pg_publication p,"
							 "  LATERAL pg_get_publication_tables(p.pubname) gpt,"
							 "  pg_class c"
							 " WHERE gpt.relid = %u AND c.oid = gpt.relid"
							 "   AND p.pubname IN ( %s )",
							 lrel->remoteid,
							 pub_names->data);

		pubres = walrcv_exec(LogRepWorkerWalRcvConn, cmd.data,
							 lengthof(attrsRow), attrsRow);

		if (pubres->status != WALRCV_OK_TUPLES)
			ereport(ERROR,
					(errcode(ERRCODE_CONNECTION_FAILURE),
					 errmsg("could not fetch column list info for table \"%s.%s\" from publisher: %s",
							nspname, relname, pubres->err)));

		/*
		 * We don't support the case where the column list is different for
		 * the same table when combining publications. See comments atop
		 * fetch_relation_list. So there should be only one row returned.
		 * Although we already checked this when creating the subscription, we
		 * still need to check here in case the column list was changed after
		 * creating the subscription and before the sync worker is started.
		 */
		if (tuplestore_tuple_count(pubres->tuplestore) > 1)
			ereport(ERROR,
					errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					errmsg("cannot use different column lists for table \"%s.%s\" in different publications",
						   nspname, relname));

		/*
		 * Get the column list and build a single bitmap with the attnums.
		 *
		 * If we find a NULL value, it means all the columns should be
		 * replicated.
		 */
		tslot = MakeSingleTupleTableSlot(pubres->tupledesc, &TTSOpsMinimalTuple);
		if (tuplestore_gettupleslot(pubres->tuplestore, true, false, tslot))
		{
			Datum		cfval = slot_getattr(tslot, 1, &isnull);

			if (!isnull)
			{
				ArrayType  *arr;
				int			nelems;
				int16	   *elems;

				arr = DatumGetArrayTypeP(cfval);
				nelems = ARR_DIMS(arr)[0];
				elems = (int16 *) ARR_DATA_PTR(arr);

				for (natt = 0; natt < nelems; natt++)
					included_cols = bms_add_member(included_cols, elems[natt]);
			}

			ExecClearTuple(tslot);
		}
		ExecDropSingleTupleTableSlot(tslot);

		walrcv_clear_result(pubres);
	}

	/*
	 * Now fetch column names and types.
	 */
	resetStringInfo(&cmd);
	appendStringInfoString(&cmd,
						   "SELECT a.attnum,"
						   "       a.attname,"
						   "       a.atttypid,"
						   "       a.attnum = ANY(i.indkey)");

	/* Generated columns can be replicated since version 18. */
	if (server_version >= 180000)
		appendStringInfoString(&cmd, ", a.attgenerated != ''");

	appendStringInfo(&cmd,
					 "  FROM pg_catalog.pg_attribute a"
					 "  LEFT JOIN pg_catalog.pg_index i"
					 "       ON (i.indexrelid = pg_get_replica_identity_index(%u))"
					 " WHERE a.attnum > 0::pg_catalog.int2"
					 "   AND NOT a.attisdropped %s"
					 "   AND a.attrelid = %u"
					 " ORDER BY a.attnum",
					 lrel->remoteid,
					 (server_version >= 120000 && server_version < 180000 ?
					  "AND a.attgenerated = ''" : ""),
					 lrel->remoteid);
	res = walrcv_exec(LogRepWorkerWalRcvConn, cmd.data,
					  server_version >= 180000 ? lengthof(attrRow) : lengthof(attrRow) - 1, attrRow);

	if (res->status != WALRCV_OK_TUPLES)
		ereport(ERROR,
				(errcode(ERRCODE_CONNECTION_FAILURE),
				 errmsg("could not fetch table info for table \"%s.%s\" from publisher: %s",
						nspname, relname, res->err)));

	/* We don't know the number of rows coming, so allocate enough space. */
	lrel->attnames = palloc0_array(char *, MaxTupleAttributeNumber);
	lrel->atttyps = palloc0_array(Oid, MaxTupleAttributeNumber);
	lrel->attkeys = NULL;

	/*
	 * Store the columns as a list of names.  Ignore those that are not
	 * present in the column list, if there is one.
	 */
	natt = 0;
	slot = MakeSingleTupleTableSlot(res->tupledesc, &TTSOpsMinimalTuple);
	while (tuplestore_gettupleslot(res->tuplestore, true, false, slot))
	{
		char	   *rel_colname;
		AttrNumber	attnum;

		attnum = DatumGetInt16(slot_getattr(slot, 1, &isnull));
		Assert(!isnull);

		/* If the column is not in the column list, skip it. */
		if (included_cols != NULL && !bms_is_member(attnum, included_cols))
		{
			ExecClearTuple(slot);
			continue;
		}

		rel_colname = TextDatumGetCString(slot_getattr(slot, 2, &isnull));
		Assert(!isnull);

		lrel->attnames[natt] = rel_colname;
		lrel->atttyps[natt] = DatumGetObjectId(slot_getattr(slot, 3, &isnull));
		Assert(!isnull);

		if (DatumGetBool(slot_getattr(slot, 4, &isnull)))
			lrel->attkeys = bms_add_member(lrel->attkeys, natt);

		/* Remember if the remote table has published any generated column. */
		if (server_version >= 180000 && !(*gencol_published))
		{
			*gencol_published = DatumGetBool(slot_getattr(slot, 5, &isnull));
			Assert(!isnull);
		}

		/* Should never happen. */
		if (++natt >= MaxTupleAttributeNumber)
			elog(ERROR, "too many columns in remote table \"%s.%s\"",
				 nspname, relname);

		ExecClearTuple(slot);
	}
	ExecDropSingleTupleTableSlot(slot);

	lrel->natts = natt;

	walrcv_clear_result(res);

	/*
	 * Get relation's row filter expressions. DISTINCT avoids the same
	 * expression of a table in multiple publications from being included
	 * multiple times in the final expression.
	 *
	 * We need to copy the row even if it matches just one of the
	 * publications, so we later combine all the quals with OR.
	 *
	 * For initial synchronization, row filtering can be ignored in following
	 * cases:
	 *
	 * 1) one of the subscribed publications for the table hasn't specified
	 * any row filter
	 *
	 * 2) one of the subscribed publications has puballtables set to true
	 *
	 * 3) one of the subscribed publications is declared as TABLES IN SCHEMA
	 * that includes this relation
	 */
	if (server_version >= 150000)
	{
		/* Reuse the already-built pub_names. */
		Assert(pub_names != NULL);

		/* Check for row filters. */
		resetStringInfo(&cmd);

		if (server_version >= 190000)
		{
			/*
			 * We can pass both publication names and relid to
			 * pg_get_publication_tables() since version 19.
			 */
			appendStringInfo(&cmd,
							 "SELECT DISTINCT pg_get_expr(gpt.qual, gpt.relid)"
							 "  FROM pg_get_publication_tables(ARRAY[%s], %u) gpt",
							 pub_names->data,
							 lrel->remoteid);
		}
		else
			appendStringInfo(&cmd,
							 "SELECT DISTINCT pg_get_expr(gpt.qual, gpt.relid)"
							 "  FROM pg_publication p,"
							 "  LATERAL pg_get_publication_tables(p.pubname) gpt"
							 " WHERE gpt.relid = %u"
							 "   AND p.pubname IN ( %s )",
							 lrel->remoteid,
							 pub_names->data);

		res = walrcv_exec(LogRepWorkerWalRcvConn, cmd.data, 1, qualRow);

		if (res->status != WALRCV_OK_TUPLES)
			ereport(ERROR,
					(errmsg("could not fetch table WHERE clause info for table \"%s.%s\" from publisher: %s",
							nspname, relname, res->err)));

		/*
		 * Multiple row filter expressions for the same table will be combined
		 * by COPY using OR. If any of the filter expressions for this table
		 * are null, it means the whole table will be copied. In this case it
		 * is not necessary to construct a unified row filter expression at
		 * all.
		 */
		slot = MakeSingleTupleTableSlot(res->tupledesc, &TTSOpsMinimalTuple);
		while (tuplestore_gettupleslot(res->tuplestore, true, false, slot))
		{
			Datum		rf = slot_getattr(slot, 1, &isnull);

			if (!isnull)
				*qual = lappend(*qual, makeString(TextDatumGetCString(rf)));
			else
			{
				/* Ignore filters and cleanup as necessary. */
				if (*qual)
				{
					list_free_deep(*qual);
					*qual = NIL;
				}
				break;
			}

			ExecClearTuple(slot);
		}
		ExecDropSingleTupleTableSlot(slot);

		walrcv_clear_result(res);
		destroyStringInfo(pub_names);
	}

	pfree(cmd.data);
}

/*
 * Copy existing data of a table from publisher.
 *
 * Caller is responsible for locking the local relation.
 */
static void
copy_table(Relation rel)
{
	LogicalRepRelMapEntry *relmapentry;
	LogicalRepRelation lrel;
	List	   *qual = NIL;
	WalRcvExecResult *res;
	StringInfoData cmd;
	CopyFromState cstate;
	List	   *attnamelist;
	ParseState *pstate;
	List	   *options = NIL;
	bool		gencol_published = false;
	int			server_version = walrcv_server_version(LogRepWorkerWalRcvConn);

	/* Get the publisher relation info. */
	fetch_remote_table_info(get_namespace_name(RelationGetNamespace(rel)),
							RelationGetRelationName(rel), &lrel, &qual,
							&gencol_published);

	/* Put the relation into relmap. */
	logicalrep_relmap_update(&lrel);

	/* Map the publisher relation to local one. */
	relmapentry = logicalrep_rel_open(lrel.remoteid, NoLock);
	Assert(rel == relmapentry->localrel);

	/* Start copy on the publisher. */
	initStringInfo(&cmd);

	/*
	 * Regular or partitioned table with no row filter or generated columns.
	 *
	 * "COPY table TO" on a partitioned table is supported since v19.
	 */
	if ((lrel.relkind == RELKIND_RELATION ||
		 (lrel.relkind == RELKIND_PARTITIONED_TABLE && server_version >= 190000)) &&
		qual == NIL && !gencol_published)
	{
		appendStringInfo(&cmd, "COPY %s",
						 quote_qualified_identifier(lrel.nspname, lrel.relname));

		/* If the table has columns, then specify the columns */
		if (lrel.natts)
		{
			appendStringInfoString(&cmd, " (");

			/*
			 * XXX Do we need to list the columns in all cases? Maybe we're
			 * replicating all columns?
			 */
			for (int i = 0; i < lrel.natts; i++)
			{
				if (i > 0)
					appendStringInfoString(&cmd, ", ");

				appendStringInfoString(&cmd, quote_identifier(lrel.attnames[i]));
			}

			appendStringInfoChar(&cmd, ')');
		}

		appendStringInfoString(&cmd, " TO STDOUT");
	}
	else
	{
		/*
		 * For non-tables and tables with row filters, we need to do COPY
		 * (SELECT ...), but we can't just do SELECT * because we may need to
		 * copy only subset of columns including generated columns. For tables
		 * with any row filters, build a SELECT query with OR'ed row filters
		 * for COPY.
		 *
		 * We also need to use this same COPY (SELECT ...) syntax when
		 * generated columns are published, because copy of generated columns
		 * is not supported by the normal COPY.
		 */
		appendStringInfoString(&cmd, "COPY (SELECT ");
		for (int i = 0; i < lrel.natts; i++)
		{
			appendStringInfoString(&cmd, quote_identifier(lrel.attnames[i]));
			if (i < lrel.natts - 1)
				appendStringInfoString(&cmd, ", ");
		}

		appendStringInfoString(&cmd, " FROM ");

		/*
		 * For regular tables, make sure we don't copy data from a child that
		 * inherits the named table as those will be copied separately.
		 */
		if (lrel.relkind == RELKIND_RELATION)
			appendStringInfoString(&cmd, "ONLY ");

		appendStringInfoString(&cmd, quote_qualified_identifier(lrel.nspname, lrel.relname));
		/* list of OR'ed filters */
		if (qual != NIL)
		{
			ListCell   *lc;
			char	   *q = strVal(linitial(qual));

			appendStringInfo(&cmd, " WHERE %s", q);
			for_each_from(lc, qual, 1)
			{
				q = strVal(lfirst(lc));
				appendStringInfo(&cmd, " OR %s", q);
			}
			list_free_deep(qual);
		}

		appendStringInfoString(&cmd, ") TO STDOUT");
	}

	/*
	 * Prior to v16, initial table synchronization will use text format even
	 * if the binary option is enabled for a subscription.
	 */
	if (server_version >= 160000 && MySubscription->binary)
	{
		appendStringInfoString(&cmd, " WITH (FORMAT binary)");
		options = list_make1(makeDefElem("format",
										 (Node *) makeString("binary"), -1));
	}

	res = walrcv_exec(LogRepWorkerWalRcvConn, cmd.data, 0, NULL);
	pfree(cmd.data);
	if (res->status != WALRCV_OK_COPY_OUT)
		ereport(ERROR,
				(errcode(ERRCODE_CONNECTION_FAILURE),
				 errmsg("could not start initial contents copy for table \"%s.%s\": %s",
						lrel.nspname, lrel.relname, res->err)));
	walrcv_clear_result(res);

	copybuf = makeStringInfo();

	pstate = make_parsestate(NULL);
	(void) addRangeTableEntryForRelation(pstate, rel, AccessShareLock,
										 NULL, false, false);

	attnamelist = make_copy_attnamelist(relmapentry);

	/*
	 * YB: copy in one transaction, as upstream does, so that a failed copy
	 * leaves nothing for its retry to copy on top of.  An explicit 0 turns off
	 * both the batch commits and the non-transactional writes into a
	 * colocated table that YB's COPY otherwise uses.  With
	 * yb_tablesync_fast_path the copy keeps both, and a retry empties the
	 * table first (YbRemovePartialCopy).
	 */
	if (IsYugaByteEnabled() && !yb_tablesync_fast_path)
		options = lappend(options,
						  makeDefElem("rows_per_transaction",
									  (Node *) makeInteger(0), -1));

	cstate = BeginCopyFrom(pstate, rel, NULL, NULL, false, copy_read_data, attnamelist, options);

	/* Do the copy */
	if (IsYugaByteEnabled())
		yb_copy_from_buffered(cstate);
	else
		(void) CopyFrom(cstate);
	EndCopyFrom(cstate);

	logicalrep_rel_close(relmapentry, NoLock);
}

/*
 * Determine the tablesync slot name.
 *
 * The name must not exceed NAMEDATALEN - 1 because of remote node constraints
 * on slot name length. We append system_identifier to avoid slot_name
 * collision with subscriptions in other clusters. With the current scheme
 * pg_%u_sync_%u_UINT64_FORMAT (3 + 10 + 6 + 10 + 20 + '\0'), the maximum
 * length of slot_name will be 50.
 *
 * The returned slot name is stored in the supplied buffer (syncslotname) with
 * the given size.
 *
 * Note: We don't use the subscription slot name as part of tablesync slot name
 * because we are responsible for cleaning up these slots and it could become
 * impossible to recalculate what name to cleanup if the subscription slot name
 * had changed.
 */
void
ReplicationSlotNameForTablesync(Oid suboid, Oid relid,
								char *syncslotname, Size szslot)
{
	/*
	 * YB: every node has its own system identifier, and the slot is looked up
	 * again by name from whichever node resumes the sync or drops the
	 * subscription.  The universe UUID is what the nodes share.  With it the
	 * name is at most 62 characters, which still fits a slot name.
	 */
	if (IsYugaByteEnabled())
	{
		const char *uuid = yb_universe_uuid_hex();

		if (uuid == NULL)
		{
			/* MyLogicalRepWorker is unset in a backend running DDL. */
			if (MyLogicalRepWorker != NULL && am_tablesync_worker())
				ereport(ERROR,
						(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						 errmsg("could not determine the universe UUID, which names the tablesync slot"),
						 errhint("The universe UUID is assigned once the AutoFlag master_enable_universe_uuid_heartbeat_check is promoted.")));

			/*
			 * The master assigns the UUID once and never clears it, so no
			 * worker can have named a slot after it yet, and the caller's
			 * drop (missing_ok) of a name no worker uses is a no-op.
			 */
			uuid = "";
		}
		snprintf(syncslotname, szslot, "pg_%u_sync_%u_%s", suboid, relid,
				 uuid);
		return;
	}

	snprintf(syncslotname, szslot, "pg_%u_sync_%u_" UINT64_FORMAT, suboid,
			 relid, GetSystemIdentifier());
}

/*
 * Start syncing the table in the sync worker.
 *
 * If nothing needs to be done to sync the table, we exit the worker without
 * any further action.
 *
 * The returned slot name is palloc'ed in current memory context.
 */
static char *
LogicalRepSyncTableStart(XLogRecPtr *origin_startpos)
{
	char	   *slotname;
	char	   *err;
	char		relstate;
	XLogRecPtr	relstate_lsn;
	Relation	rel;
	AclResult	aclresult;
	WalRcvExecResult *res;
	char		originname[NAMEDATALEN];
	ReplOriginId originid;
	UserContext ucxt;
	bool		must_use_password;
	bool		run_as_owner;

	/* YB: see YbExitNoApplyWorker */
	if (IsYugaByteEnabled() &&
		!yb_logicalrep_owns_subscription(MyLogicalRepWorker->subid))
		YbExitNoApplyWorker();

	/* Check the state of the table synchronization. */
	StartTransactionCommand();
	relstate = GetSubscriptionRelState(MyLogicalRepWorker->subid,
									   MyLogicalRepWorker->relid,
									   &relstate_lsn);
	CommitTransactionCommand();

	/* Is the use of a password mandatory? */
	must_use_password = MySubscription->passwordrequired &&
		!MySubscription->ownersuperuser;

	SpinLockAcquire(&MyLogicalRepWorker->relmutex);
	MyLogicalRepWorker->relstate = relstate;
	MyLogicalRepWorker->relstate_lsn = relstate_lsn;
	SpinLockRelease(&MyLogicalRepWorker->relmutex);

	/*
	 * If synchronization is already done or no longer necessary, exit now
	 * that we've updated shared memory state.
	 */
	switch (relstate)
	{
		case SUBREL_STATE_SYNCDONE:
		case SUBREL_STATE_READY:
		case SUBREL_STATE_UNKNOWN:
			FinishSyncWorker(); /* doesn't return */
	}

	/* Calculate the name of the tablesync slot. */
	slotname = (char *) palloc(NAMEDATALEN);
	ReplicationSlotNameForTablesync(MySubscription->oid,
									MyLogicalRepWorker->relid,
									slotname,
									NAMEDATALEN);

	/*
	 * Here we use the slot name instead of the subscription name as the
	 * application_name, so that it is different from the leader apply worker,
	 * so that synchronous replication can distinguish them.
	 */
	LogRepWorkerWalRcvConn =
		walrcv_connect(MySubscriptionConninfo, true, true,
					   must_use_password,
					   slotname, &err);
	if (LogRepWorkerWalRcvConn == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_CONNECTION_FAILURE),
				 errmsg("table synchronization worker for subscription \"%s\" could not connect to the publisher: %s",
						MySubscription->name, err)));

	Assert(MyLogicalRepWorker->relstate == SUBREL_STATE_INIT ||
		   MyLogicalRepWorker->relstate == SUBREL_STATE_DATASYNC ||
		   MyLogicalRepWorker->relstate == SUBREL_STATE_FINISHEDCOPY);

	/* Assign the origin tracking record name. */
	ReplicationOriginNameForLogicalRep(MySubscription->oid,
									   MyLogicalRepWorker->relid,
									   originname,
									   sizeof(originname));

	if (MyLogicalRepWorker->relstate == SUBREL_STATE_DATASYNC)
	{
		/*
		 * We have previously errored out before finishing the copy so the
		 * replication slot might exist. We want to remove the slot if it
		 * already exists and proceed.
		 *
		 * XXX We could also instead try to drop the slot, last time we failed
		 * but for that, we might need to clean up the copy state as it might
		 * be in the middle of fetching the rows. Also, if there is a network
		 * breakdown then it wouldn't have succeeded so trying it next time
		 * seems like a better bet.
		 */
		ReplicationSlotDropAtPubNode(LogRepWorkerWalRcvConn, slotname, true);

		/* YB: a failed fast-path copy may have left rows behind. */
		if (IsYugaByteEnabled() && yb_tablesync_fast_path)
			YbRemovePartialCopy();
	}
	else if (MyLogicalRepWorker->relstate == SUBREL_STATE_FINISHEDCOPY)
	{
		/*
		 * The COPY phase was previously done, but tablesync then crashed
		 * before it was able to finish normally.
		 */
		StartTransactionCommand();

		/*
		 * The origin tracking name must already exist. It was created first
		 * time this tablesync was launched.
		 */
		originid = replorigin_by_name(originname, false);
		replorigin_session_setup(originid, 0);
		replorigin_xact_state.origin = originid;
		*origin_startpos = replorigin_session_get_progress(false);

		CommitTransactionCommand();

		goto copy_table_done;
	}

	SpinLockAcquire(&MyLogicalRepWorker->relmutex);
	MyLogicalRepWorker->relstate = SUBREL_STATE_DATASYNC;
	MyLogicalRepWorker->relstate_lsn = InvalidXLogRecPtr;
	SpinLockRelease(&MyLogicalRepWorker->relmutex);

	/*
	 * Update the state, create the replication origin, and make them visible
	 * to others.
	 */
	StartTransactionCommand();

	/*
	 * YB: The fast path commits the copy in batches, and a retry removes
	 * every row of the table (YbRemovePartialCopy), so DATASYNC must start
	 * from a table that holds nothing of the user's.  The ShareLock waits for
	 * open writers and keeps new ones out until DATASYNC commits.  It is taken
	 * on every partition too, as a writer into a partition locks only that
	 * partition.  The copy itself does not keep writers out: a retry removes
	 * whatever they wrote into the table while it ran.
	 */
	if (IsYugaByteEnabled() && yb_tablesync_fast_path &&
		relstate == SUBREL_STATE_INIT)
	{
		list_free(yb_target_relids(MyLogicalRepWorker->relid, ShareLock));
		yb_logicalrep_check_copy_target(MyLogicalRepWorker->relid,
										MyLogicalRepWorker->subid, true);
	}

	UpdateSubscriptionRelState(MyLogicalRepWorker->subid,
							   MyLogicalRepWorker->relid,
							   MyLogicalRepWorker->relstate,
							   MyLogicalRepWorker->relstate_lsn,
							   false);

	/*
	 * Create the replication origin in a separate transaction from the one
	 * that sets up the origin in shared memory. This prevents the risk that
	 * changes to the origin in shared memory cannot be rolled back if the
	 * transaction aborts.
	 */
	originid = replorigin_by_name(originname, true);
	if (!OidIsValid(originid))
		originid = replorigin_create(originname);

	CommitTransactionCommand();
	pgstat_report_stat(true);

	StartTransactionCommand();

	/*
	 * Use a standard write lock here. It might be better to disallow access
	 * to the table while it's being synchronized. But we don't want to block
	 * the main apply process from working and it has to open the relation in
	 * RowExclusiveLock when remapping remote relation id to local one.
	 */
	rel = table_open(MyLogicalRepWorker->relid, RowExclusiveLock);

	/*
	 * Start a transaction in the remote node in REPEATABLE READ mode.  This
	 * ensures that both the replication slot we create (see below) and the
	 * COPY are consistent with each other.
	 */
	res = walrcv_exec(LogRepWorkerWalRcvConn,
					  "BEGIN READ ONLY ISOLATION LEVEL REPEATABLE READ",
					  0, NULL);
	if (res->status != WALRCV_OK_COMMAND)
		ereport(ERROR,
				(errcode(ERRCODE_CONNECTION_FAILURE),
				 errmsg("table copy could not start transaction on publisher: %s",
						res->err)));
	walrcv_clear_result(res);

	/*
	 * Create a new permanent logical decoding slot. This slot will be used
	 * for the catchup phase after COPY is done, so tell it to use the
	 * snapshot to make the final data consistent.
	 */
	walrcv_create_slot(LogRepWorkerWalRcvConn,
					   slotname, false /* permanent */ , false /* two_phase */ ,
					   MySubscription->failover,
					   CRS_USE_SNAPSHOT, origin_startpos);

	/*
	 * Advance the origin to the LSN got from walrcv_create_slot and then set
	 * up the origin. The advancement is WAL logged for the purpose of
	 * recovery. Locks are to prevent the replication origin from vanishing
	 * while advancing.
	 *
	 * The purpose of doing these before the copy is to avoid doing the copy
	 * again due to any error in advancing or setting up origin tracking.
	 */
	if (!IsYugaByteEnabled())
	{
		LockRelationOid(ReplicationOriginRelationId, RowExclusiveLock);
		replorigin_advance(originid, *origin_startpos, InvalidXLogRecPtr,
						   true /* go backward */ , true /* WAL log */ );
		UnlockRelationOid(ReplicationOriginRelationId, RowExclusiveLock);
	}
	else
	{
		/*
		 * With object locking, the tserver keeps a lock until commit even
		 * after it is released, so advancing here would hold
		 * pg_replication_origin for the whole copy (until its first batch
		 * commit with yb_tablesync_fast_path), and until then no other
		 * table's sync and no CREATE SUBSCRIPTION anywhere could create an
		 * origin.  Commit the advance first.  A copy that then fails leaves
		 * the table in DATASYNC, and its retry advances from its own new
		 * slot.
		 *
		 * Under yb_subscription_replicate_ddl, wait for the apply worker
		 * first, without holding the table: a DDL it replays meanwhile may
		 * alter or drop it.
		 */
		table_close(rel, NoLock);
		CommitTransactionCommand();
		if (yb_subscription_replicate_ddl)
			yb_wait_for_apply_before_copy(*origin_startpos);
		yb_advance_sync_origin(originid, *origin_startpos);
		StartTransactionCommand();
		rel = table_open(MyLogicalRepWorker->relid, RowExclusiveLock);
	}

	replorigin_session_setup(originid, 0);
	replorigin_xact_state.origin = originid;

	/*
	 * If the user did not opt to run as the owner of the subscription
	 * ('run_as_owner'), then copy the table as the owner of the table.
	 */
	run_as_owner = MySubscription->runasowner;
	if (!run_as_owner)
		SwitchToUntrustedUser(rel->rd_rel->relowner, &ucxt);

	/*
	 * Check that our table sync worker has permission to insert into the
	 * target table.
	 */
	aclresult = pg_class_aclcheck(RelationGetRelid(rel), GetUserId(),
								  ACL_INSERT);
	if (aclresult != ACLCHECK_OK)
		aclcheck_error(aclresult,
					   get_relkind_objtype(rel->rd_rel->relkind),
					   RelationGetRelationName(rel));

	/*
	 * COPY FROM does not honor RLS policies.  That is not a problem for
	 * subscriptions owned by roles with BYPASSRLS privilege (or superuser,
	 * who has it implicitly), but other roles should not be able to
	 * circumvent RLS.  Disallow logical replication into RLS enabled
	 * relations for such roles.
	 */
	if (check_enable_rls(RelationGetRelid(rel), InvalidOid, false) == RLS_ENABLED)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("user \"%s\" cannot replicate into relation with row-level security enabled: \"%s\"",
						GetUserNameFromId(GetUserId(), true),
						RelationGetRelationName(rel))));

	/* Now do the initial data copy */
	PushActiveSnapshot(GetTransactionSnapshot());
	copy_table(rel);
	PopActiveSnapshot();

	res = walrcv_exec(LogRepWorkerWalRcvConn, "COMMIT", 0, NULL);
	if (res->status != WALRCV_OK_COMMAND)
		ereport(ERROR,
				(errcode(ERRCODE_CONNECTION_FAILURE),
				 errmsg("table copy could not finish transaction on publisher: %s",
						res->err)));
	walrcv_clear_result(res);

	if (!run_as_owner)
		RestoreUserContext(&ucxt);

	table_close(rel, NoLock);

	/* Make the copy visible. */
	CommandCounterIncrement();

	/*
	 * Update the persisted state to indicate the COPY phase is done; make it
	 * visible to others.
	 */
	UpdateSubscriptionRelState(MyLogicalRepWorker->subid,
							   MyLogicalRepWorker->relid,
							   SUBREL_STATE_FINISHEDCOPY,
							   MyLogicalRepWorker->relstate_lsn,
							   false);

	CommitTransactionCommand();

copy_table_done:

	elog(DEBUG1,
		 "LogicalRepSyncTableStart: '%s' origin_startpos lsn %X/%08X",
		 originname, LSN_FORMAT_ARGS(*origin_startpos));

	/*
	 * We are done with the initial data synchronization, update the state.
	 */
	SpinLockAcquire(&MyLogicalRepWorker->relmutex);
	MyLogicalRepWorker->relstate = SUBREL_STATE_SYNCWAIT;
	MyLogicalRepWorker->relstate_lsn = *origin_startpos;
	SpinLockRelease(&MyLogicalRepWorker->relmutex);

	/*
	 * Finally, wait until the leader apply worker tells us to catch up and
	 * then return to let LogicalRepApplyLoop do it.
	 */
	wait_for_worker_state_change(SUBREL_STATE_CATCHUP);
	return slotname;
}

/*
 * Execute the initial sync with error handling. Disable the subscription,
 * if it's required.
 *
 * Allocate the slot name in long-lived context on return. Note that we don't
 * handle FATAL errors which are probably because of system resource error and
 * are not repeatable.
 */
static void
start_table_sync(XLogRecPtr *origin_startpos, char **slotname)
{
	char	   *sync_slotname = NULL;

	Assert(am_tablesync_worker());

	PG_TRY();
	{
		/* Call initial sync. */
		sync_slotname = LogicalRepSyncTableStart(origin_startpos);
	}
	PG_CATCH();
	{
		/* YB: a kill is not a sync error (see start_apply) */
		if (IsYugaByteEnabled() && ProcDiePending)
			CHECK_FOR_INTERRUPTS();

		if (MySubscription->disableonerr)
			DisableSubscriptionAndExit();
		else
		{
			/*
			 * Report the worker failed during table synchronization. Abort
			 * the current transaction so that the stats message is sent in an
			 * idle state.
			 */
			AbortOutOfAnyTransaction();
			pgstat_report_subscription_error(MySubscription->oid);

			PG_RE_THROW();
		}
	}
	PG_END_TRY();

	/* allocate slot name in long-lived context */
	*slotname = MemoryContextStrdup(ApplyContext, sync_slotname);
	pfree(sync_slotname);
}

/*
 * Runs the tablesync worker.
 *
 * It starts syncing tables. After a successful sync, sets streaming options
 * and starts streaming to catchup with apply worker.
 */
static void
run_tablesync_worker(void)
{
	char		originname[NAMEDATALEN];
	XLogRecPtr	origin_startpos = InvalidXLogRecPtr;
	char	   *slotname = NULL;
	WalRcvStreamOptions options;

	start_table_sync(&origin_startpos, &slotname);

	ReplicationOriginNameForLogicalRep(MySubscription->oid,
									   MyLogicalRepWorker->relid,
									   originname,
									   sizeof(originname));

	set_apply_error_context_origin(originname);

	set_stream_options(&options, slotname, &origin_startpos);

	walrcv_startstreaming(LogRepWorkerWalRcvConn, &options);

	/* Apply the changes till we catchup with the apply worker. */
	start_apply(origin_startpos);
}

/* Logical Replication Tablesync worker entry point */
void
TableSyncWorkerMain(Datum main_arg)
{
	int			worker_slot = DatumGetInt32(main_arg);

	SetupApplyOrSyncWorker(worker_slot);

	run_tablesync_worker();

	FinishSyncWorker();
}

/*
 * If the subscription has no tables then return false.
 *
 * Otherwise, are all tablesyncs READY?
 *
 * Note: This function is not suitable to be called from outside of apply or
 * tablesync workers because MySubscription needs to be already initialized.
 */
bool
AllTablesyncsReady(void)
{
	bool		started_tx;
	bool		has_tables;

	/* We need up-to-date sync state info for subscription tables here. */
	FetchRelationStates(&has_tables, NULL, &started_tx);

	if (started_tx)
	{
		CommitTransactionCommand();
		pgstat_report_stat(true);
	}

	/*
	 * Return false when there are no tables in subscription or not all tables
	 * are in ready state; true otherwise.
	 */
	return has_tables && (table_states_not_ready == NIL);
}

/*
 * Return whether the subscription currently has any tables.
 *
 * Note: Unlike HasSubscriptionTables(), this function relies on cached
 * information for subscription tables. Additionally, it should not be
 * invoked outside of apply or tablesync workers, as MySubscription must be
 * initialized first.
 */
bool
HasSubscriptionTablesCached(void)
{
	bool		started_tx;
	bool		has_tables;

	/* We need up-to-date subscription tables info here */
	FetchRelationStates(&has_tables, NULL, &started_tx);

	if (started_tx)
	{
		CommitTransactionCommand();
		pgstat_report_stat(true);
	}

	return has_tables;
}

/*
 * Update the two_phase state of the specified subscription in pg_subscription.
 */
void
UpdateTwoPhaseState(Oid suboid, char new_state)
{
	Relation	rel;
	HeapTuple	tup;
	bool		nulls[Natts_pg_subscription];
	bool		replaces[Natts_pg_subscription];
	Datum		values[Natts_pg_subscription];

	Assert(new_state == LOGICALREP_TWOPHASE_STATE_DISABLED ||
		   new_state == LOGICALREP_TWOPHASE_STATE_PENDING ||
		   new_state == LOGICALREP_TWOPHASE_STATE_ENABLED);

	rel = table_open(SubscriptionRelationId, RowExclusiveLock);

	/* YB: lock before reading the row (see YbLockSubscriptionForUpdate) */
	if (IsYugaByteEnabled())
		YbLockSubscriptionForUpdate(suboid);

	tup = SearchSysCacheCopy1(SUBSCRIPTIONOID, ObjectIdGetDatum(suboid));
	if (!HeapTupleIsValid(tup))
		elog(ERROR,
			 "cache lookup failed for subscription oid %u",
			 suboid);

	/* Form a new tuple. */
	memset(values, 0, sizeof(values));
	memset(nulls, false, sizeof(nulls));
	memset(replaces, false, sizeof(replaces));

	/* And update/set two_phase state */
	values[Anum_pg_subscription_subtwophasestate - 1] = CharGetDatum(new_state);
	replaces[Anum_pg_subscription_subtwophasestate - 1] = true;

	tup = heap_modify_tuple(tup, RelationGetDescr(rel),
							values, nulls, replaces);

	/*
	 * YB: other nodes' cached rows must see the new state, or an ALTER
	 * SUBSCRIPTION there would write the old one back
	 */
	YB_BEGIN_SYS_TABLE_WRITE(YB_DDL_MODE_VERSION_INCREMENT);
	CatalogTupleUpdate(rel, &tup->t_self, tup);
	YB_END_SYS_TABLE_WRITE();

	heap_freetuple(tup);
	table_close(rel, RowExclusiveLock);
}

/*
 * Called when this node does not own the subscription.  The apply worker
 * stops its tablesync workers when it exits (yb_apply_worker_onexit in
 * worker.c), so another node can take the subscription over once its lock is
 * free; this catches a tablesync worker that was still starting then.
 */
static void
YbExitNoApplyWorker(void)
{
	ereport(LOG,
			(errmsg("logical replication table synchronization worker for subscription %u, table %u will stop because this node no longer runs the subscription's apply worker",
					MyLogicalRepWorker->subid, MyLogicalRepWorker->relid)));
	proc_exit(0);
}

/*
 * YB: The universe UUID without its dashes, so that it can be part of a
 * replication slot name, or NULL if the universe has none yet: the master
 * assigns it once the AutoFlag master_enable_universe_uuid_heartbeat_check is
 * promoted.  It comes from the master rather than this node's tserver, which
 * stores it only once a heartbeat delivers it, so that all nodes agree on
 * whether there is one.  It never changes once set, so it is fetched once per
 * process.  YBCGetUniverseUuid() raises an error for a malformed UUID; NULL
 * would make a DDL backend use an empty suffix and miss the slot a worker
 * created.
 */
static const char *
yb_universe_uuid_hex(void)
{
	static char hex[2 * UUID_LEN + 1] = "";

	if (hex[0] == '\0')
	{
		const char *uuid = NULL;
		size_t		len = 0;

		HandleYBStatus(YBCGetUniverseUuid(&uuid));
		if (uuid[0] == '\0')
			return NULL;
		for (const char *c = uuid; *c && len < 2 * UUID_LEN; c++)
			if (*c != '-')
				hex[len++] = *c;
		Assert(len == 2 * UUID_LEN);
	}
	return hex;
}

/*
 * YB: Whether the table, or any partition of it, holds a row.
 */
bool
yb_logicalrep_table_has_rows(Oid relid)
{
	List	   *relids;
	ListCell   *lc;
	bool		found = false;

	relids = yb_target_relids(relid, AccessShareLock);

	PushActiveSnapshot(GetTransactionSnapshot());
	foreach(lc, relids)
	{
		Relation	rel = table_open(lfirst_oid(lc), AccessShareLock);

		if (RELKIND_HAS_STORAGE(rel->rd_rel->relkind))
		{
			TupleTableSlot *slot = table_slot_create(rel, NULL);
			TableScanDesc scan = table_beginscan(rel, GetActiveSnapshot(),
												 0, NULL, SO_NONE);

			found = table_scan_getnextslot(scan, ForwardScanDirection, slot);
			table_endscan(scan);
			ExecDropSingleTupleTableSlot(slot);
		}
		table_close(rel, NoLock);

		if (found)
			break;
	}
	PopActiveSnapshot();

	return found;
}

/*
 * YB: Whether a table may become a sync target of subscription subid, with
 * yb_tablesync_fast_path.
 *
 * With copy_data, the table must hold no rows and nothing else may replicate
 * into it, not even another table of the same subscription: a retry of a
 * failed copy empties the table (YbRemovePartialCopy), so it must hold only
 * what this copy wrote.  Without copy_data, nothing else may still be copying
 * it, as that copy's retry would remove this table's rows.  Raising the error
 * here, in CREATE SUBSCRIPTION or REFRESH PUBLICATION, beats a worker that
 * keeps failing.
 */
void
yb_logicalrep_check_copy_target(Oid relid, Oid subid, bool copy_data)
{
	Oid			other;
	Oid			other_relid = InvalidOid;

	/*
	 * CREATE SUBSCRIPTION and REFRESH add the rows of all their tables in one
	 * command; this makes the ones already added visible to the check.
	 */
	CommandCounterIncrement();

	other = yb_logicalrep_overlapping_sync(relid, subid, !copy_data,
										   &other_relid);

	if (OidIsValid(other) && copy_data)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot copy initial data into table \"%s.%s\" because subscription \"%s\" also replicates into it",
						get_namespace_name(get_rel_namespace(relid)),
						get_rel_name(relid),
						get_subscription_name(other, false)),
				 yb_overlap_errdetail(relid, other_relid),
				 other == subid ?
				 errhint("Use copy_data = false, or publish only one of the two tables.") :
				 errhint("Use copy_data = false, or replicate the table through one subscription.")));
	if (OidIsValid(other))
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("cannot replicate into table \"%s.%s\" while subscription \"%s\" is copying its initial data",
						get_namespace_name(get_rel_namespace(relid)),
						get_rel_name(relid),
						get_subscription_name(other, false)),
				 yb_overlap_errdetail(relid, other_relid),
				 errhint("Retry once the table is ready in subscription \"%s\".",
						 get_subscription_name(other, false))));

	if (copy_data && yb_logicalrep_table_has_rows(relid))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot copy initial data into table \"%s.%s\" because it is not empty",
						get_namespace_name(get_rel_namespace(relid)),
						get_rel_name(relid)),
				 errhint("Truncate the table, or use copy_data = false.")));
}

/*
 * YB: Empty the table a failed copy left partly filled.  It was empty when it
 * entered DATASYNC, so every row in it came from that copy, or from a user
 * who wrote into the table while it was being copied: those rows cannot be
 * told apart and go too.
 *
 * This is TRUNCATE without the parts that do not fit a replica-role load.
 * ExecuteTruncateGuts() rejects a table that a foreign key references, but
 * the referencing rows came from their own table's sync and must stay.  No
 * triggers fire and no sequence restarts.  The tablet splits are kept, so the
 * next attempt does not start from the default tablet count.
 */
static void
YbRemovePartialCopy(void)
{
	Oid			relid = MyLogicalRepWorker->relid;
	Oid			other;
	Oid			other_relid = InvalidOid;
	char		relname[NAMEDATALEN];
	List	   *relids;
	ListCell   *lc;

	StartTransactionCommand();

	/* Most retries wrote nothing; spare them the DDL. */
	if (!yb_logicalrep_table_has_rows(relid))
	{
		CommitTransactionCommand();
		return;
	}

	/*
	 * Rows another table's sync wrote, of this subscription or another, are
	 * in the table too, and nothing tells them apart from this copy's.
	 * Normally refused before the copy starts
	 * (yb_logicalrep_check_copy_target), this is reached when the two were
	 * added at once, for example by two CREATE SUBSCRIPTIONs.
	 */
	other = yb_logicalrep_overlapping_sync(relid, MySubscription->oid, false,
										   &other_relid);
	if (OidIsValid(other))
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("cannot remove the unfinished initial copy of table \"%s.%s\" because subscription \"%s\" also replicates into it",
						get_namespace_name(get_rel_namespace(relid)),
						get_rel_name(relid),
						get_subscription_name(other, false)),
				 yb_overlap_errdetail(relid, other_relid),
				 other == MySubscription->oid ?
				 errhint("Remove one of the two tables from the publication.") :
				 errhint("Remove the table from one of the subscriptions.")));

	strlcpy(relname, get_rel_name(relid), sizeof(relname));

	relids = yb_target_relids(relid, AccessExclusiveLock);

	/* Creating the new DocDB tables runs SQL, which wants a snapshot. */
	PushActiveSnapshot(GetTransactionSnapshot());

	YBAddDdlTxnState(YB_DDL_MODE_VERSION_INCREMENT);

	foreach(lc, relids)
	{
		Relation	rel = table_open(lfirst_oid(lc), AccessExclusiveLock);

		if (!RELKIND_HAS_STORAGE(rel->rd_rel->relkind))
		{
			table_close(rel, NoLock);
			continue;
		}

		YbTruncateRelation(rel, true /* copy_split_options */ );
		pgstat_count_truncate(rel);
		table_close(rel, NoLock);
	}

	YBMergeDdlTxnState();

	PopActiveSnapshot();
	CommitTransactionCommand();

	ereport(LOG,
			(errmsg("logical replication table synchronization worker for subscription \"%s\" removed the rows of an unfinished initial copy from table \"%s\"",
					MySubscription->name, relname)));
}

/*
 * YB: A subscription that replicates into relid, into a partition of it, or
 * into a table it is a partition of, through any pg_subscription_rel row but
 * relid's own in subid, or InvalidOid.  It can be subid itself: a
 * subscription can sync a partitioned table and one of its partitions from
 * two publisher tables, and their rows mix just as two subscriptions' do.
 * *other_relid is set to that row's table.  With copying_only, only a row
 * that is still copying (INIT or DATASYNC) counts.
 */
static Oid
yb_logicalrep_overlapping_sync(Oid relid, Oid subid, bool copying_only,
							   Oid *other_relid)
{
	List	   *relids;
	Relation	subrel;
	Oid			other = InvalidOid;

	relids = yb_target_relids(relid, AccessShareLock);
	if (get_rel_relispartition(relid))
		relids = list_concat(relids, get_partition_ancestors(relid));

	subrel = table_open(SubscriptionRelRelationId, AccessShareLock);
	foreach_oid(target, relids)
	{
		ScanKeyData skey;
		SysScanDesc scan;
		HeapTuple	tup;

		ScanKeyInit(&skey, Anum_pg_subscription_rel_srrelid,
					BTEqualStrategyNumber, F_OIDEQ,
					ObjectIdGetDatum(target));
		scan = systable_beginscan(subrel, SubscriptionRelSrrelidSrsubidIndexId,
								  true, NULL, 1, &skey);
		while (HeapTupleIsValid(tup = systable_getnext(scan)))
		{
			Form_pg_subscription_rel form =
				(Form_pg_subscription_rel) GETSTRUCT(tup);

			if (form->srsubid == subid && form->srrelid == relid)
				continue;
			if (copying_only &&
				form->srsubstate != SUBREL_STATE_INIT &&
				form->srsubstate != SUBREL_STATE_DATASYNC)
				continue;
			other = form->srsubid;
			*other_relid = form->srrelid;
			break;
		}
		systable_endscan(scan);
		if (OidIsValid(other))
			break;
	}
	table_close(subrel, AccessShareLock);

	return other;
}

/*
 * YB: errdetail naming the table that shares rows with relid, unless it is
 * relid itself.
 */
static int
yb_overlap_errdetail(Oid relid, Oid other_relid)
{
	if (other_relid == relid)
		return 0;
	return errdetail("It replicates into table \"%s.%s\", which shares rows with \"%s.%s\".",
					 get_namespace_name(get_rel_namespace(other_relid)),
					 get_rel_name(other_relid),
					 get_namespace_name(get_rel_namespace(relid)),
					 get_rel_name(relid));
}

/*
 * YB: Advance the tablesync origin to the copy's start position, in a
 * transaction of its own.
 */
static void
yb_advance_sync_origin(ReplOriginId originid, XLogRecPtr startpos)
{
	StartTransactionCommand();
	LockRelationOid(ReplicationOriginRelationId, RowExclusiveLock);
	replorigin_advance(originid, startpos, InvalidXLogRecPtr,
					   true /* go backward */ , true /* WAL log */ );
	UnlockRelationOid(ReplicationOriginRelationId, RowExclusiveLock);
	CommitTransactionCommand();
}

/*
 * YB: CopyFrom() with its writes buffered, as ProcessUtility does around a
 * client's COPY; without it every row is a synchronous write RPC.  An error
 * turns the buffering off before it propagates, since only
 * yb_exec_query_wrapper resets it otherwise, and with disable_on_error the
 * worker still writes pg_subscription before it exits.
 */
static void
yb_copy_from_buffered(CopyFromState cstate)
{
	YBBeginOperationsBuffering();
	PG_TRY();
	{
		(void) CopyFrom(cstate);
		YBEndOperationsBuffering();
	}
	PG_CATCH();
	{
		YBResetOperationsBuffering();
		PG_RE_THROW();
	}
	PG_END_TRY();
}

/*
 * YB: Hold the copy until the apply worker has passed its snapshot.  Every
 * replicated DDL the snapshot contains has run here by then, so the table has
 * the shape of the rows about to be copied.  The apply worker lets the copy
 * start from ProcessSyncingTablesForApply(), or stops this worker when it
 * reaches a DDL.
 */
static void
yb_wait_for_apply_before_copy(XLogRecPtr snapshot_lsn)
{
	bool		told_apply = false;

	SpinLockAcquire(&MyLogicalRepWorker->relmutex);
	MyLogicalRepWorker->yb_copy_snapshot_lsn = snapshot_lsn;
	SpinLockRelease(&MyLogicalRepWorker->relmutex);

	for (;;)
	{
		LogicalRepWorker *worker;
		bool		released;

		CHECK_FOR_INTERRUPTS();

		SpinLockAcquire(&MyLogicalRepWorker->relmutex);
		released = MyLogicalRepWorker->yb_copy_released;
		SpinLockRelease(&MyLogicalRepWorker->relmutex);
		if (released)
			return;

		LWLockAcquire(LogicalRepWorkerLock, LW_SHARED);
		worker = logicalrep_worker_find(WORKERTYPE_APPLY,
										MyLogicalRepWorker->subid, InvalidOid,
										false);

		/*
		 * Wake it once.  It looks again by itself while a copy waits, and
		 * waking it on every round would keep its receive loop from ever
		 * timing out, which is when it notices a dead connection.
		 */
		if (!told_apply && worker && worker->proc)
		{
			logicalrep_worker_wakeup_ptr(worker);
			told_apply = true;
		}
		LWLockRelease(LogicalRepWorkerLock);
		if (!worker)
			YbExitNoApplyWorker();

		(void) WaitLatch(MyLatch,
						 WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
						 1000L, WAIT_EVENT_LOGICAL_SYNC_STATE_CHANGE);
		ResetLatch(MyLatch);
	}
}

/*
 * YB: Whether a table's synchronization waits for this worker's stream to pass
 * a position: a tablesync worker's own catch-up, or, as of the last
 * ProcessSyncingTablesForApply(), a copy or a finished table that waits for the
 * apply worker.
 */
bool
YbSyncWaitsForPosition(void)
{
	bool		catching_up;

	if (!am_tablesync_worker())
		return yb_sync_waits_for_apply;

	SpinLockAcquire(&MyLogicalRepWorker->relmutex);
	catching_up = MyLogicalRepWorker->relstate == SUBREL_STATE_CATCHUP;
	SpinLockRelease(&MyLogicalRepWorker->relmutex);
	return catching_up;
}

/*
 * YB: The relations that make up a sync target: the table and, if it is
 * partitioned, all its partitions, each locked in lockmode.  A writer into a
 * partition locks only the partition, so a lock meant to keep writers out
 * must reach every one.
 */
static List *
yb_target_relids(Oid relid, LOCKMODE lockmode)
{
	if (get_rel_relkind(relid) == RELKIND_PARTITIONED_TABLE)
		return find_all_inheritors(relid, lockmode, NULL);

	LockRelationOid(relid, lockmode);
	return list_make1_oid(relid);
}

/*
 * YB: A tablesync worker in catch-up has reached a transaction that changes
 * the schema.  Only the apply worker replays DDL, in commit order, so end the
 * catch-up just before the transaction ('pos') and leave it to the apply
 * worker.  Returns if the apply worker is already past the transaction, when
 * stopping would lose the changes in between.
 */
void
YbEndCatchupBeforeDdl(XLogRecPtr pos)
{
	bool		behind_apply;

	SpinLockAcquire(&MyLogicalRepWorker->relmutex);
	behind_apply = (MyLogicalRepWorker->relstate != SUBREL_STATE_CATCHUP ||
					pos < MyLogicalRepWorker->relstate_lsn);
	if (!behind_apply)
		MyLogicalRepWorker->relstate_lsn = pos;
	SpinLockRelease(&MyLogicalRepWorker->relmutex);
	if (behind_apply)
		return;

	ereport(LOG,
			(errmsg("logical replication table synchronization worker for subscription \"%s\", table %u stops before a replicated DDL",
					MySubscription->name, MyLogicalRepWorker->relid)));

	YbAbortRemoteXact();
	ProcessSyncingTablesForSync(pos);
	pg_unreachable();
}

/*
 * YB: Seed yb_copies_in_flight when the apply worker starts: the tables whose
 * copy is done according to the catalog.  A copy that was still running ended
 * with the previous apply worker (yb_apply_worker_onexit).
 */
void
YbLoadCopiesInFlight(void)
{
	ListCell   *lc;

	StartTransactionCommand();
	foreach(lc, GetSubscriptionRelations(MySubscription->oid, true, false,
										 true))
	{
		SubscriptionRelState *rstate = (SubscriptionRelState *) lfirst(lc);
		MemoryContext oldctx;

		if (rstate->state == SUBREL_STATE_INIT ||
			rstate->state == SUBREL_STATE_DATASYNC)
			continue;
		oldctx = MemoryContextSwitchTo(CacheMemoryContext);
		yb_copies_in_flight = lappend_oid(yb_copies_in_flight, rstate->relid);
		MemoryContextSwitchTo(oldctx);
	}
	CommitTransactionCommand();
}

/*
 * YB: Forget the tables that became READY, left the subscription, or are back
 * before their copy because it failed (the retry takes a new snapshot).
 */
static void
yb_prune_copies_in_flight(bool *started_tx)
{
	ListCell   *lc;

	foreach(lc, yb_copies_in_flight)
	{
		Oid			relid = lfirst_oid(lc);
		LogicalRepWorker *worker;
		bool		copying = false;
		char		state;
		XLogRecPtr	statelsn;

		LWLockAcquire(LogicalRepWorkerLock, LW_SHARED);
		worker = logicalrep_worker_find(WORKERTYPE_TABLESYNC,
										MyLogicalRepWorker->subid, relid,
										false);
		if (worker)
		{
			SpinLockAcquire(&worker->relmutex);
			copying = worker->yb_copy_released;
			SpinLockRelease(&worker->relmutex);
		}
		LWLockRelease(LogicalRepWorkerLock);
		if (copying)
			continue;

		/* The cached states are overwritten with the workers' own. */
		if (!IsTransactionState())
		{
			StartTransactionCommand();
			*started_tx = true;
		}
		YbResetCatalogReadState();
		InvalidateCatalogSnapshot();
		state = GetSubscriptionRelState(MyLogicalRepWorker->subid, relid,
										&statelsn);
		if (state == SUBREL_STATE_READY || state == SUBREL_STATE_UNKNOWN ||
			state == SUBREL_STATE_INIT || state == SUBREL_STATE_DATASYNC)
			yb_copies_in_flight = foreach_delete_current(yb_copies_in_flight,
														 lc);
	}
}

/*
 * YB: Stop the tablesync workers whose copy has not been let start, unless its
 * snapshot is known to be after 'pos', and so to contain the DDL there.  A
 * copy from an older snapshot would load rows of the old shape after the DDL
 * has run; the next worker takes a new one.
 */
static void
yb_stop_waiting_copies(XLogRecPtr pos)
{
	List	   *workers;
	List	   *relids = NIL;
	ListCell   *lc;

	LWLockAcquire(LogicalRepWorkerLock, LW_SHARED);
	workers = logicalrep_workers_find(MyLogicalRepWorker->subid, false, false);
	foreach(lc, workers)
	{
		LogicalRepWorker *w = (LogicalRepWorker *) lfirst(lc);
		XLogRecPtr	snapshot_lsn;

		/* One in the list may be resuming after its copy, with no snapshot. */
		if (w->type != WORKERTYPE_TABLESYNC ||
			list_member_oid(yb_copies_in_flight, w->relid))
			continue;
		SpinLockAcquire(&w->relmutex);
		snapshot_lsn = w->yb_copy_snapshot_lsn;
		SpinLockRelease(&w->relmutex);
		if (!XLogRecPtrIsValid(snapshot_lsn) || snapshot_lsn <= pos)
			relids = lappend_oid(relids, w->relid);
	}
	LWLockRelease(LogicalRepWorkerLock);

	foreach(lc, relids)
		logicalrep_worker_stop(WORKERTYPE_TABLESYNC, MyLogicalRepWorker->subid,
							   lfirst_oid(lc));
}

/*
 * YB: Called by the apply worker before it replays a DDL, in the transaction
 * that carries it.  'pos' is the position just before that transaction.
 *
 * A table that has started its copy is behind this transaction, and its rows
 * up to here have the shape the table has now.  So the DDL waits until every
 * such table is READY at 'pos'.  The hand-over needs this worker outside a
 * transaction, hence: abort, hand over until none is left, and exit; the
 * launcher restarts the worker and the transaction is applied again.
 */
void
YbSyncTablesBeforeDdl(XLogRecPtr pos)
{
	MemoryContext waitctx;

	if (pos == yb_ddl_synced_pos)
		return;

	yb_stop_waiting_copies(pos);
	if (yb_copies_in_flight == NIL)
	{
		/* Nothing can start a copy until this transaction ends. */
		yb_ddl_synced_pos = pos;
		return;
	}

	ereport(LOG,
			(errmsg("logical replication apply worker for subscription \"%s\" waits for table synchronization before a replicated DDL",
					MySubscription->name)));

	YbAbortRemoteXact();

	/* The publisher need not keep sending to a worker that is not reading. */
	walrcv_disconnect(LogRepWorkerWalRcvConn);
	LogRepWorkerWalRcvConn = NULL;

	yb_waiting_at_ddl = true;
	waitctx = AllocSetContextCreate(TopMemoryContext, "YbSyncTablesBeforeDdl",
									ALLOCSET_DEFAULT_SIZES);
	for (;;)
	{
		CHECK_FOR_INTERRUPTS();

		MemoryContextSwitchTo(waitctx);
		MemoryContextReset(waitctx);

		/* A copy that has not started holds a sync worker slot for nothing. */
		yb_stop_waiting_copies(PG_UINT64_MAX);
		ProcessSyncingTablesForApply(pos);
		if (yb_copies_in_flight == NIL)
			break;

		(void) WaitLatch(MyLatch,
						 WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
						 1000L, WAIT_EVENT_LOGICAL_SYNC_STATE_CHANGE);
		ResetLatch(MyLatch);
	}

	ereport(LOG,
			(errmsg("logical replication apply worker for subscription \"%s\" will restart to replay a replicated DDL",
					MySubscription->name)));

	/* Restart without waiting for wal_retrieve_retry_interval. */
	ApplyLauncherForgetWorkerStartTime(MySubscription->oid);
	proc_exit(0);
}
