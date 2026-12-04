/*-------------------------------------------------------------------------
 *
 * pg_yb_utils.c
 *	  Utilities for YugaByte/PostgreSQL integration that have to be defined on
 *	  the PostgreSQL side.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not
 * use this file except in compliance with the License.  You may obtain a copy
 * of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 * IDENTIFICATION
 *	  src/backend/utils/misc/pg_yb_utils.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#ifdef HAVE_SYS_PRCTL_H
#include <sys/prctl.h>
#endif

#include "catalog/pg_authid.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "nodes/execnodes.h"
#include "pg_yb_utils.h"
#include "port/atomics.h"
#include "port/pg_bitutils.h"
#include "storage/ipc.h"
#include "storage/procarray.h"
#include "storage/shmem.h"
#include "utils/acl.h"
#include "utils/backend_status.h"
#include "utils/builtins.h"
#include "utils/memutils.h"
#include "utils/timestamp.h"
#include "utils/tuplestore.h"
#include "yb/yql/pggate/util/ybc_util.h"
#include "yb/yql/pggate/ybc_pggate.h"
#include "yb_tcmalloc_utils.h"

int			yb_log_heap_snapshot_on_exit_threshold = -1;
int			yb_log_heap_snapshot_on_growth_threshold = 102400;
int			yb_log_heap_snapshot_on_growth_interval = 600;
int			yb_startup_free_memory_release_threshold = 0;
int			yb_tcmalloc_skip_subrelease_short_interval = 0;
int			yb_tcmalloc_skip_subrelease_long_interval = 0;
bool		yb_tcmalloc_release_after_statement = true;
bool		yb_tcmalloc_drain_cpu_caches_after_statement = false;
bool		YbLogHeapSnapshotOnGrowthPending = false;

/*
 * The heap size, in bytes, at which this backend next logs a heap snapshot,
 * and the yb_log_heap_snapshot_on_growth_threshold value it was derived from.
 * A change to the GUC restarts the doubling from the new value.
 */
static int64 yb_heap_growth_next_log_bytes = -1;
static int	yb_heap_growth_armed_threshold_kb = -1;
static int64 yb_heap_growth_crossed_bytes = 0;
static uint32 yb_heap_growth_skipped = 0;

/*
 * Whether growth logging has started in this process, and the heap size it
 * started from.  See YbStartHeapSnapshotOnGrowth.
 */
static bool yb_heap_growth_started = false;
static int64 yb_heap_growth_baseline_bytes = 0;

/*
 * One slot per power-of-two heap size: the level a crossing falls in is the
 * floor of log2 of the threshold it crossed.  Keying by size rather than by
 * doubling step keeps backends with different thresholds in the same slots.
 */
#define YB_HEAP_GROWTH_LEVELS 64

/*
 * Node-wide rate limit for growth snapshots, shared by all backends of this
 * postmaster.  For each level: when a backend last logged a snapshot for it,
 * and how many crossings of it were skipped since.
 */
typedef struct YbHeapGrowthShmemData
{
	pg_atomic_uint64 last_logged[YB_HEAP_GROWTH_LEVELS];
	pg_atomic_uint32 skipped[YB_HEAP_GROWTH_LEVELS];
} YbHeapGrowthShmemData;

static YbHeapGrowthShmemData *yb_heap_growth_shmem = NULL;

static void YbLogHeapSnapshotProcExit(int status, Datum arg);
static bool YbClaimHeapGrowthLevel(int64 level_bytes);

static void
			YbPutHeapSnapshotTupleStore(Tuplestorestate *tupstore, TupleDesc tupdesc,
										YbcHeapSnapshotSample *sample);

Datum
yb_set_tcmalloc_sample_period(PG_FUNCTION_ARGS)
{
	int64_t		sample_period_ms = PG_GETARG_INT64(0);

	YBCSetTCMallocSamplingPeriod(sample_period_ms);
	PG_RETURN_VOID();
}

void
yb_backend_heap_snapshot_internal(bool peak_heap, FunctionCallInfo fcinfo)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	TupleDesc	tupdesc;
	Tuplestorestate *tupstore;
	MemoryContext per_query_ctx;
	MemoryContext oldcontext;

	/*
	 * Only superusers or the YbDbAdmin user are allowed to see the heap
	 * snapshot
	 */
	if (!IsYbDbAdminUser(GetUserId()))
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("only superuser or the yb_db_admin user may access the heap snapshot")));

	/* check to see if caller supports us returning a tuplestore */
	if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("set-valued function called in context that "
						"cannot accept a set")));
	if (!(rsinfo->allowedModes & SFRM_Materialize))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("materialize mode required, but it is not "
						"allowed in this context")));

	/* Build a tuple descriptor for our result type */
	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");

	per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
	oldcontext = MemoryContextSwitchTo(per_query_ctx);

	tupstore = tuplestore_begin_heap(true, false, work_mem);
	rsinfo->returnMode = SFRM_Materialize;
	rsinfo->setResult = tupstore;
	rsinfo->setDesc = tupdesc;

	MemoryContextSwitchTo(oldcontext);

	YbcHeapSnapshotSample *snapshot = NULL;
	int64_t		samples = 0;
	YbcStatus	status = YBCGetHeapSnapshot(&snapshot, &samples, peak_heap);

	HandleYBStatus(status);

	for (int i = 0; i < samples; i++)
	{
		YbPutHeapSnapshotTupleStore(tupstore, tupdesc, &snapshot[i]);
	}

	pfree(snapshot);

	/* clean up and return the tuplestore */
	tuplestore_donestoring(tupstore);
}

Datum
yb_backend_heap_snapshot(PG_FUNCTION_ARGS)
{
	yb_backend_heap_snapshot_internal(false, fcinfo);
	return (Datum) 0;
}

Datum
yb_backend_heap_snapshot_peak(PG_FUNCTION_ARGS)
{
	yb_backend_heap_snapshot_internal(true, fcinfo);
	return (Datum) 0;
}

static void
YbPutHeapSnapshotTupleStore(Tuplestorestate *tupstore, TupleDesc tupdesc,
							YbcHeapSnapshotSample *sample)
{
#define YB_BACKEND_HEAP_SNAPSHOT_COLS 6

	Datum		values[YB_BACKEND_HEAP_SNAPSHOT_COLS];
	bool		nulls[YB_BACKEND_HEAP_SNAPSHOT_COLS];

	memset(values, 0, sizeof(values));
	memset(nulls, 0, sizeof(nulls));

	values[0] = sample->estimated_bytes_is_null ?
		(Datum) 0 :
		Int64GetDatum(sample->estimated_bytes);
	nulls[0] = sample->estimated_bytes_is_null;
	values[1] = sample->estimated_count_is_null ?
		(Datum) 0 :
		Int64GetDatum(sample->estimated_count);
	nulls[1] = sample->estimated_count_is_null;
	values[2] = sample->avg_bytes_per_allocation_is_null ?
		(Datum) 0 :
		Int64GetDatum(sample->avg_bytes_per_allocation);
	nulls[2] = sample->avg_bytes_per_allocation_is_null;
	values[3] = sample->sampled_bytes_is_null ?
		(Datum) 0 :
		Int64GetDatum(sample->sampled_bytes);
	nulls[3] = sample->sampled_bytes_is_null;
	values[4] = sample->sampled_count_is_null ?
		(Datum) 0 :
		Int64GetDatum(sample->sampled_count);
	nulls[4] = sample->sampled_count_is_null;
	values[5] = sample->call_stack_is_null ?
		(Datum) 0 :
		CStringGetTextDatum(sample->call_stack);
	nulls[5] = sample->call_stack_is_null;

	tuplestore_putvalues(tupstore, tupdesc, values, nulls);
}

bool
yb_log_backend_heap_snapshot_internal(int pid, bool peak_heap)
{
	PGPROC	   *proc = BackendPidGetProc(pid);

	/*
	 * BackendPidGetProc returns NULL if the pid isn't valid; but by the time
	 * we reach kill(), a process for which we get a valid proc here might
	 * have terminated on its own.  There's no way to acquire a lock on an
	 * arbitrary process to prevent that. But since this mechanism is usually
	 * used to debug a backend running and consuming lots of memory, that it
	 * might end on its own first and its memory contexts are not logged is
	 * not a problem.
	 */
	if (proc == NULL)
	{
		/*
		 * This is just a warning so a loop-through-resultset will not abort
		 * if one backend terminated on its own during the run.
		 */
		ereport(WARNING,
				(errmsg("PID %d is not a PostgreSQL server process", pid)));
		return false;
	}

	/*
	 * Users are allowed to log the heap snapshot of another process if
	 * one of the following is true:
	 * 1. They are a member of the same role that owns the process
	 * 2. They are a superuser
	 * 3. They are the yb_db_admin user
	 */
	if (!has_privs_of_role(GetUserId(), proc->roleId) &&
		!IsYbDbAdminUser(GetUserId()))
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("insufficient privileges to log the heap snapshot of process %d", pid)));

	ProcSignalReason reason = peak_heap ? PROCSIG_LOG_HEAP_SNAPSHOT_PEAK : PROCSIG_LOG_HEAP_SNAPSHOT;

	if (SendProcSignal(pid, reason, proc->backendId) < 0)
	{
		ereport(WARNING, (errmsg("could not send signal to process %d: %m", pid)));
		return false;
	}
	return true;
}

/*
 * YSQL function to log the current heap snapshot for a backend process.
 * Mostly copied from pg_log_backend_memory_contexts.
 */
Datum
yb_log_backend_heap_snapshot(PG_FUNCTION_ARGS)
{
	int			pid = PG_GETARG_INT32(0);

	return yb_log_backend_heap_snapshot_internal(pid, false);
}

/*
 * YSQL function to log the peak heap snapshot for a backend process.
 */
Datum
yb_log_backend_heap_snapshot_peak(PG_FUNCTION_ARGS)
{
	int			pid = PG_GETARG_INT32(0);

	return yb_log_backend_heap_snapshot_internal(pid, true);
}

/*
 * HandleLogHeapSnapshotInterrupt
 *		Handle receipt of an interrupt indicating logging of heap snapshot.
 *
 * All the actual work is deferred to ProcessLogHeapSnapshotInterrupt(),
 * because we cannot safely emit a log message inside the signal handler.
 */
void
HandleLogHeapSnapshotInterrupt(void)
{
	InterruptPending = true;
	LogHeapSnapshotPending = true;
	LogHeapSnapshotPeakHeap = false;
	/* latch will be set by procsignal_sigusr1_handler */
}

/*
 * Same as HandleLogHeapSnapshotInterrupt, but sets LogHeapSnapshotPeakHeap
 * to true.
 */
void
HandleLogHeapSnapshotPeakInterrupt(void)
{
	InterruptPending = true;
	LogHeapSnapshotPending = true;
	LogHeapSnapshotPeakHeap = true;
	/* latch will be set by procsignal_sigusr1_handler */
}

/*
 * ProcessLogHeapSnapshotInterrupt
 * 		Perform logging of heap snapshot of this backend process.
 *
 * Any backend that participates in ProcSignal signaling must arrange
 * to call this function if we see LogHeapSnapshotPending set.
 * It is called from CHECK_FOR_INTERRUPTS(), which is enough because
 * the target process for logging of heap snapshot is a backend.
 */
void
ProcessLogHeapSnapshotInterrupt(void)
{
	LogHeapSnapshotPending = false;

	ereport(LOG,
			(errmsg("logging heap snapshot of PID %d", MyProcPid)));

	/*
	 * When a backend process is consuming huge memory, logging all its heap
	 * snapshot might overrun available disk space. To prevent this, we limit
	 * the number of call stacks to log to 100.
	 */
	YBCDumpTcMallocHeapProfile(LogHeapSnapshotPeakHeap, 100);
}

/*
 * Always setup the hook to log the heap snapshot when a backend process exits.
 * YbLogHeapSnapshotProcExit will decide whether to actually log the heap snapshot
 * if the peak RSS is greater than or equal to yb_log_heap_snapshot_on_exit_threshold
 * at the time of exit.
 */
void
YbSetupHeapSnapshotProcExit(void)
{
	on_proc_exit(YbLogHeapSnapshotProcExit, 0);
}

static void
YbLogHeapSnapshotProcExit(int status, Datum arg)
{
	if (yb_log_heap_snapshot_on_exit_threshold >= 0)
	{
		long		peak_rss_kb = YbGetPeakRssKb();

		if (peak_rss_kb >= yb_log_heap_snapshot_on_exit_threshold)
		{
			ereport(LOG,
					(errmsg("peak heap snapshot of PID %d (peak RSS: %ld KB, threshold: %d KB):",
							MyProcPid, peak_rss_kb, yb_log_heap_snapshot_on_exit_threshold)));
			YBCDumpTcMallocHeapProfile(true, 100);
		}
	}
}

/*
 * Connection startup frees most of what it allocates (fetched catalog data,
 * relcache build scratch), but TCMalloc keeps the freed pages in its page
 * heap, so an idle connection would hold them for its whole lifetime.  A
 * positive threshold leaves alone a backend that freed little, which saves the
 * release syscalls.
 *
 * Startup is the backend's recent demand peak, so a plain release would keep
 * free pages mapped to cover that peak.  Request more than is free: TCMalloc
 * subtracts from each request what earlier releases returned beyond their
 * request.
 */
void
YbReleaseFreeMemoryAfterStartup(void)
{
	YbcTcmallocStats stats;

	if (yb_startup_free_memory_release_threshold < 0)
		return;

	HandleYBStatus(YBCGetHeapConsumption(&stats));
	if (stats.pageheap_free_bytes >=
		(int64) yb_startup_free_memory_release_threshold * 1024)
		YBCTCMallocReleaseFreeMemory(PG_INT64_MAX);
}

/*
 * Called once the reply to a statement has been flushed, so the client does
 * not wait for it.  Without the release, a backend can keep the pages that a
 * large statement freed for the rest of its lifetime.
 *
 * The lookback GUCs apply to this release only.  The TCMalloc GC that runs
 * during statements keeps TCMalloc's own lookbacks, which hold on to the free
 * pages that cover the statement's recent peak instead of subreleasing them.
 *
 * The drain must come first: it returns the objects held in the per-CPU
 * caches to the central free lists, which can free whole spans for the
 * release to return.  It visits every size class on every CPU that the
 * backend ran on, which costs tens of microseconds per statement.
 */
void
YbReleaseTCMallocMemoryAfterStatement(void)
{
	if (yb_tcmalloc_drain_cpu_caches_after_statement)
		YBCTCMallocDrainCpuCaches();
	if (yb_tcmalloc_release_after_statement)
		YBCTCMallocReleaseMemoryToSystemWithLookbacks(PG_INT64_MAX,
													  yb_tcmalloc_skip_subrelease_short_interval,
													  yb_tcmalloc_skip_subrelease_long_interval);
}

/*
 * Called with the backend's heap size each time the memory tracker refreshes
 * it.  When the heap first reaches yb_log_heap_snapshot_on_growth_threshold,
 * or twice the baseline from YbStartHeapSnapshotOnGrowth if that is higher,
 * and again each time it doubles past that, schedule a heap snapshot log.
 *
 * The snapshot is logged while memory is growing, not when the backend dies:
 * a kernel OOM kill, a cgroup OOM kill and earlyoom's SIGKILL all leave the
 * backend no chance to run code, so an on-exit dump never fires for the
 * backends we most need to explain.
 *
 * Only one backend per node logs each level per
 * yb_log_heap_snapshot_on_growth_interval (see YbClaimHeapGrowthLevel).
 * Backends that grow through the same code path, such as hundreds of
 * connections preloading the same catalog, would otherwise all log the same
 * profile.  A backend that loses the claim keeps doubling, so it can still log
 * a higher level.
 *
 * This runs inside memory allocation, where logging is unsafe, so the work is
 * deferred to CHECK_FOR_INTERRUPTS.
 */
void
YbMaybeScheduleHeapSnapshotOnGrowth(int64 heap_bytes)
{
	if (yb_log_heap_snapshot_on_growth_threshold < 0 ||
		YbLogHeapSnapshotOnGrowthPending)
		return;

	/*
	 * The postmaster never processes interrupts, and if it advanced the
	 * threshold, every child would inherit the advanced value through fork().
	 */
	if (!IsUnderPostmaster)
		return;

	/*
	 * A client connection (MyProcPort set) starts at the end of connection
	 * startup.  B_INVALID is a process forked by the postmaster that hasn't
	 * set its type yet, which is still early in a client connection's startup.
	 */
	if (!yb_heap_growth_started)
	{
		if (MyProcPort != NULL || MyBackendType == B_INVALID)
			return;
		yb_heap_growth_started = true;
	}

	if (yb_heap_growth_armed_threshold_kb !=
		yb_log_heap_snapshot_on_growth_threshold)
	{
		yb_heap_growth_armed_threshold_kb =
			yb_log_heap_snapshot_on_growth_threshold;
		yb_heap_growth_next_log_bytes =
			Max((int64) Max(yb_heap_growth_armed_threshold_kb, 1) * 1024,
				2 * yb_heap_growth_baseline_bytes);
	}

	if (heap_bytes < yb_heap_growth_next_log_bytes)
		return;

	/*
	 * Log once per jump, even if the heap crossed several doublings since the
	 * last refresh.
	 */
	yb_heap_growth_crossed_bytes = yb_heap_growth_next_log_bytes;
	while (yb_heap_growth_next_log_bytes <= heap_bytes)
		yb_heap_growth_next_log_bytes *= 2;

	if (!YbClaimHeapGrowthLevel(yb_heap_growth_crossed_bytes))
		return;

	YbLogHeapSnapshotOnGrowthPending = true;
	InterruptPending = true;
}

/*
 * Log the peak heap snapshot scheduled by YbMaybeScheduleHeapSnapshotOnGrowth.
 * The heap is at a new high when the snapshot is scheduled, so the peak
 * profile shows that high even if memory was freed before this ran.
 *
 * Log the query id, not the query text: the text can carry user data into the
 * server log.  Join the id against pg_stat_statements to get the query.
 */
void
YbProcessLogHeapSnapshotOnGrowthInterrupt(void)
{
	YbLogHeapSnapshotOnGrowthPending = false;

	ereport(LOG,
			(errmsg("logging peak heap snapshot of PID %d: heap reached "
					INT64_FORMAT " KB, crossing the " INT64_FORMAT " KB threshold; "
					"next threshold " INT64_FORMAT " KB, baseline " INT64_FORMAT
					" KB, query id " INT64_FORMAT
					"; crossings of this level skipped since it was last logged: %u",
					MyProcPid,
					PgMemTracker.backend_cur_allocated_mem_bytes / 1024,
					yb_heap_growth_crossed_bytes / 1024,
					yb_heap_growth_next_log_bytes / 1024,
					yb_heap_growth_baseline_bytes / 1024,
					(int64) pgstat_get_my_query_id(),
					yb_heap_growth_skipped)));
	YBCDumpTcMallocHeapProfile(true, 100);
}

/*
 * Called by a client backend once connection startup is done, after the
 * memory startup freed has been released.  Startup is often a backend's
 * largest allocation: catalog preload can take hundreds of MB, and that is
 * expected, so logging it would produce a snapshot for every connection.
 * Growth logging starts only now, and its first level is at least twice the
 * heap left after startup.  A startup that itself runs away is not logged.
 *
 * Other processes have no such startup, so they log from the threshold from
 * the start.
 */
void
YbStartHeapSnapshotOnGrowth(void)
{
	YbcTcmallocStats stats;

	HandleYBStatus(YBCGetHeapConsumption(&stats));
	yb_heap_growth_baseline_bytes =
		Max(stats.heap_size_bytes - stats.pageheap_free_bytes, 0);
	yb_heap_growth_started = true;
	/* Re-arm on the next check, now from the baseline. */
	yb_heap_growth_armed_threshold_kb = -1;
}

Size
YbHeapGrowthShmemSize(void)
{
	return sizeof(YbHeapGrowthShmemData);
}

void
YbHeapGrowthShmemInit(void)
{
	bool		found;

	yb_heap_growth_shmem = ShmemInitStruct("YbHeapGrowth",
										   YbHeapGrowthShmemSize(), &found);
	if (found)
		return;

	for (int i = 0; i < YB_HEAP_GROWTH_LEVELS; i++)
	{
		pg_atomic_init_u64(&yb_heap_growth_shmem->last_logged[i], 0);
		pg_atomic_init_u32(&yb_heap_growth_shmem->skipped[i], 0);
	}
}

/*
 * Decide whether this backend logs its crossing of level_bytes: it does unless
 * another backend on the node logged the same level within
 * yb_log_heap_snapshot_on_growth_interval.  A skipped crossing is counted, and
 * the winner reports and resets the count.
 *
 * Runs inside memory allocation, so it must not allocate.
 */
static bool
YbClaimHeapGrowthLevel(int64 level_bytes)
{
	int			level;
	TimestampTz now;
	uint64		last;

	yb_heap_growth_skipped = 0;
	if (yb_log_heap_snapshot_on_growth_interval == 0 ||
		yb_heap_growth_shmem == NULL)
		return true;

	level = pg_leftmost_one_pos64((uint64) level_bytes);
	now = GetCurrentTimestamp();
	last = pg_atomic_read_u64(&yb_heap_growth_shmem->last_logged[level]);

	if ((last != 0 &&
		 !TimestampDifferenceExceeds((TimestampTz) last, now,
									 yb_log_heap_snapshot_on_growth_interval * 1000)) ||
		!pg_atomic_compare_exchange_u64(&yb_heap_growth_shmem->last_logged[level],
										&last, (uint64) now))
	{
		pg_atomic_fetch_add_u32(&yb_heap_growth_shmem->skipped[level], 1);
		return false;
	}

	yb_heap_growth_skipped =
		pg_atomic_exchange_u32(&yb_heap_growth_shmem->skipped[level], 0);
	return true;
}
