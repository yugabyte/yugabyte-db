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
#include "nodes/execnodes.h"
#include "pg_yb_utils.h"
#include "storage/ipc.h"
#include "storage/procarray.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/guc_hooks.h"
#include "utils/tuplestore.h"
#include "yb/yql/pggate/util/ybc_util.h"
#include "yb/yql/pggate/ybc_pggate.h"
#include "yb_tcmalloc_utils.h"

int			yb_log_heap_snapshot_on_exit_threshold = -1;
int			yb_startup_free_memory_release_threshold = 0;
int			yb_tcmalloc_skip_subrelease_short_interval = 0;
int			yb_tcmalloc_skip_subrelease_long_interval = 0;
bool		yb_tcmalloc_release_after_statement = false;
bool		yb_tcmalloc_drain_cpu_caches_after_statement = false;

static void YbLogHeapSnapshotProcExit(int status, Datum arg);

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

	if (SendProcSignal(pid, reason, GetNumberFromPGProc(proc)) < 0)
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

const char *
show_tcmalloc_sample_period(void)
{
	static char nbuf[32];

	snprintf(nbuf, sizeof(nbuf), "%" PRId64, YBCGetTCMallocSamplingPeriod());
	return nbuf;
}

void
assign_tcmalloc_sample_period(int newval, void *extra)
{
	YBCSetTCMallocSamplingPeriod(newval);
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
 *
 * With per-thread caches, the backend's thread cache can grow to most of the
 * process's thread cache budget (ysql_tcmalloc_max_total_thread_cache_bytes),
 * and TCMalloc shrinks it only on later frees, so an idle backend keeps it.  Above TCMalloc's nominal per-thread
 * cap, return the whole cache, like the drain, before the release.  Below it,
 * keep the cache warm: emptying it after every statement would restart
 * TCMalloc's slow-start growth on the next one.
 */
#define YB_TCMALLOC_IDLE_THREAD_CACHE_TRIM_BYTES (4 * 1024 * 1024)

void
YbReleaseTCMallocMemoryAfterStatement(void)
{
	if (yb_tcmalloc_drain_cpu_caches_after_statement)
		YBCTCMallocDrainCpuCaches();
	YBCTCMallocTrimThreadCacheIfAbove(YB_TCMALLOC_IDLE_THREAD_CACHE_TRIM_BYTES);
	if (yb_tcmalloc_release_after_statement)
		YBCTCMallocReleaseMemoryToSystemWithLookbacks(PG_INT64_MAX,
													  yb_tcmalloc_skip_subrelease_short_interval,
													  yb_tcmalloc_skip_subrelease_long_interval);
}

#ifdef YB_GOOGLE_TCMALLOC
/*
 * TCMalloc internal: sets TCMalloc's per_cpu_caches parameter.  The public
 * setter refuses to disable per-CPU caches unless TCMalloc is built for
 * per-thread mode; this variant skips that check.  Weak because this file is
 * also linked into the tserver and master.  In non-LTO builds they load it as
 * libyb_pgbackend.so and do not export TCMalloc's symbols, so it stays NULL.
 * In LTO builds the backend objects are linked straight into the yb-master
 * executable together with TCMalloc, so it resolves there.
 */
extern void TCMalloc_Internal_SetPerCpuCachesEnabledNoBuildRequirement(bool v);
#pragma weak TCMalloc_Internal_SetPerCpuCachesEnabledNoBuildRequirement

/* Behind MallocExtension::SetMaxTotalThreadCacheBytes; weak for the same reason. */
extern void TCMalloc_Internal_SetMaxTotalThreadCacheBytes(int64_t v);
#pragma weak TCMalloc_Internal_SetMaxTotalThreadCacheBytes

static void YbSetTCMallocCacheMode(void) __attribute__((constructor(101)));

/*
 * Keeps TCMalloc from using per-CPU caches in the postmaster and the backends
 * it forks.  A backend allocates almost entirely on one thread, so per-CPU
 * caches only leave it a separate cache on each CPU the scheduler moves it
 * to; per-thread caches keep one.
 *
 * pg_wrapper sets YB_PG_TCMALLOC_DISABLE_PER_CPU_CACHES=1 when it starts the
 * postmaster (gflag ysql_tcmalloc_per_cpu_caches).  This constructor also runs
 * in the tserver and master, and in LTO builds the weak symbol resolves there
 * (see above), so the env var check is what keeps it from turning off their
 * per-CPU caches.
 *
 * TCMalloc activates per-CPU caches in a static constructor of its own, and
 * cannot deactivate them later, so the parameter must be set before that
 * constructor runs.  TCMalloc is linked statically into the postgres
 * executable and registers no prioritized constructors, so this one, with a
 * priority, runs first.
 *
 * It also sets the total thread cache budget from
 * YB_PG_TCMALLOC_MAX_TOTAL_THREAD_CACHE_BYTES (gflag
 * ysql_tcmalloc_max_total_thread_cache_bytes).  A thread raises its own cache
 * limit until that process-wide budget is used up, and a backend has one
 * allocating thread, so the budget is in effect the backend's cache size.
 * Forked backends inherit it.
 */
static void
YbSetTCMallocCacheMode(void)
{
	const char *max_thread_cache_bytes;

	if (!YBCIsEnvVarTrue("YB_PG_TCMALLOC_DISABLE_PER_CPU_CACHES"))
		return;

	if (TCMalloc_Internal_SetPerCpuCachesEnabledNoBuildRequirement != NULL)
		TCMalloc_Internal_SetPerCpuCachesEnabledNoBuildRequirement(false);

	max_thread_cache_bytes = getenv("YB_PG_TCMALLOC_MAX_TOTAL_THREAD_CACHE_BYTES");
	if (max_thread_cache_bytes != NULL &&
		TCMalloc_Internal_SetMaxTotalThreadCacheBytes != NULL)
	{
		int64_t		bytes = strtoll(max_thread_cache_bytes, NULL, 10);

		if (bytes > 0)
			TCMalloc_Internal_SetMaxTotalThreadCacheBytes(bytes);
	}
}
#endif
