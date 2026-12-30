/*-------------------------------------------------------------------------
 *
 * costsize.c
 *	  Routines to compute (and set) relation sizes and path costs
 *
 * Path costs are measured in arbitrary units established by these basic
 * parameters:
 *
 *	seq_page_cost		Cost of a sequential page fetch
 *	random_page_cost	Cost of a non-sequential page fetch
 *	cpu_tuple_cost		Cost of typical CPU time to process a tuple
 *	cpu_index_tuple_cost  Cost of typical CPU time to process an index tuple
 *	cpu_operator_cost	Cost of CPU time to execute an operator or function
 *	parallel_tuple_cost Cost of CPU time to pass a tuple from worker to leader backend
 *	parallel_setup_cost Cost of setting up shared memory for parallelism
 *
 * We expect that the kernel will typically do some amount of read-ahead
 * optimization; this in conjunction with seek costs means that seq_page_cost
 * is normally considerably less than random_page_cost.  (However, if the
 * database is fully cached in RAM, it is reasonable to set them equal.)
 *
 * We also use a rough estimate "effective_cache_size" of the number of
 * disk pages in Postgres + OS-level disk cache.  (We can't simply use
 * NBuffers for this purpose because that would ignore the effects of
 * the kernel's disk cache.)
 *
 * Obviously, taking constants for these values is an oversimplification,
 * but it's tough enough to get any useful estimates even at this level of
 * detail.  Note that all of these parameters are user-settable, in case
 * the default values are drastically off for a particular platform.
 *
 * seq_page_cost and random_page_cost can also be overridden for an individual
 * tablespace, in case some data is on a fast disk and other data is on a slow
 * disk.  Per-tablespace overrides never apply to temporary work files such as
 * an external sort or a materialize node that overflows work_mem.
 *
 * We compute two separate costs for each path:
 *		total_cost: total estimated cost to fetch all tuples
 *		startup_cost: cost that is expended before first tuple is fetched
 * In some scenarios, such as when there is a LIMIT or we are implementing
 * an EXISTS(...) sub-select, it is not necessary to fetch all tuples of the
 * path's result.  A caller can estimate the cost of fetching a partial
 * result by interpolating between startup_cost and total_cost.  In detail:
 *		actual_cost = startup_cost +
 *			(total_cost - startup_cost) * tuples_to_fetch / path->rows;
 * Note that a base relation's rows count (and, by extension, plan_rows for
 * plan nodes below the LIMIT node) are set without regard to any LIMIT, so
 * that this equation works properly.  (Note: while path->rows is never zero
 * for ordinary relations, it is zero for paths for provably-empty relations,
 * so beware of division-by-zero.)	The LIMIT is applied as a top-level
 * plan node.
 *
 * Each path stores the total number of disabled nodes that exist at or
 * below that point in the plan tree. This is regarded as a component of
 * the cost, and paths with fewer disabled nodes should be regarded as
 * cheaper than those with more. Disabled nodes occur when the user sets
 * a GUC like enable_seqscan=false. We can't necessarily respect such a
 * setting in every part of the plan tree, but we want to respect in as many
 * parts of the plan tree as possible. Simpler schemes like storing a Boolean
 * here rather than a count fail to do that. We used to disable nodes by
 * adding a large constant to the startup cost, but that distorted planning
 * in other ways.
 *
 * For largely historical reasons, most of the routines in this module use
 * the passed result Path only to store their results (rows, startup_cost and
 * total_cost) into.  All the input data they need is passed as separate
 * parameters, even though much of it could be extracted from the Path.
 * An exception is made for the cost_XXXjoin() routines, which expect all
 * the other fields of the passed XXXPath to be filled in, and similarly
 * cost_index() assumes the passed IndexPath is valid except for its output
 * values.
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/optimizer/path/costsize.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <limits.h>
#include <math.h>

#include "access/amapi.h"
#include "access/htup_details.h"
#include "access/tsmapi.h"
#include "executor/executor.h"
#include "executor/nodeAgg.h"
#include "executor/nodeHash.h"
#include "executor/nodeMemoize.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "nodes/tidbitmap.h"
#include "optimizer/clauses.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/placeholder.h"
#include "optimizer/plancat.h"
#include "optimizer/restrictinfo.h"
#include "parser/parsetree.h"
#include "utils/lsyscache.h"
#include "utils/selfuncs.h"
#include "utils/spccache.h"
#include "utils/tuplesort.h"

/* YB includes */
#include "access/sysattr.h"
#include "access/table.h"
#include "access/yb_scan_plan.h"
#include "catalog/pg_statistic.h"
#include "catalog/pg_statistic_ext.h"
#include "catalog/pg_type_d.h"
#include "commands/defrem.h"
#include "executor/ybExpr.h"
#include "optimizer/planmain.h"
#include "optimizer/planner.h"
#include "optimizer/yb_merge_scan.h"
#include "optimizer/ybplan.h"
#include "partitioning/partprune.h"
#include "pg_yb_utils.h"
#include "utils/syscache.h"


#define LOG2(x)  (log(x) / 0.693147180559945)

/*
 * Append and MergeAppend nodes are less expensive than some other operations
 * which use cpu_tuple_cost; instead of adding a separate GUC, estimate the
 * per-tuple cost as cpu_tuple_cost multiplied by this value.
 */
#define APPEND_CPU_COST_MULTIPLIER 0.5

/*
 * Maximum value for row estimates.  We cap row estimates to this to help
 * ensure that costs based on these estimates remain within the range of what
 * double can represent.  add_path() wouldn't act sanely given infinite or NaN
 * cost values.
 */
#define MAXIMUM_ROWCOUNT 1e100

/*
 * Total size of the hidden columns in each relation.
 */
#define HIDDEN_COLUMNS_SIZE 4

#define MEGA 1048576
/*
 * 1 Byte for null indicator
 * 8 Bytes for size of YBCTID
 * 1 Byte for value type (kUInt16Hash)
 * 19 Bytes for binary representation of UUID
 * 2 Bytes for double null termination
 * 2 Bytes for group termination (kGroupEnd)
 */
#define UUID_YBCTID_WIDTH 33

double		seq_page_cost = DEFAULT_SEQ_PAGE_COST;
double		random_page_cost = DEFAULT_RANDOM_PAGE_COST;
double		cpu_tuple_cost = DEFAULT_CPU_TUPLE_COST;
double		cpu_index_tuple_cost = DEFAULT_CPU_INDEX_TUPLE_COST;
double		cpu_operator_cost = DEFAULT_CPU_OPERATOR_COST;
double		parallel_tuple_cost = YB_DEFAULT_PARALLEL_TUPLE_COST; /* YB: changed PG default */
double		parallel_setup_cost = YB_DEFAULT_PARALLEL_SETUP_COST; /* YB: changed PG default */

/* Following parameters are used by the older heuristics-based cost model */
double		yb_network_fetch_cost = YB_DEFAULT_FETCH_COST;
double		yb_intercloud_cost = YB_DEFAULT_INTERCLOUD_COST;
double		yb_interregion_cost = YB_DEFAULT_INTERREGION_COST;
double		yb_interzone_cost = YB_DEFAULT_INTERZONE_COST;
double		yb_local_cost = YB_DEFAULT_LOCAL_COST;

/*
 * Following parameters are used in the newer cost model that aims to model the
 * pggate and DocDB storage layer and LSM index lookup more precisely.
 */
double		yb_seq_block_cost = DEFAULT_SEQ_PAGE_COST;
double		yb_random_block_cost = DEFAULT_RANDOM_PAGE_COST;
double		yb_docdb_next_cpu_cycles = YB_DEFAULT_DOCDB_NEXT_CPU_CYCLES;
double		yb_seek_cost_factor = YB_DEFAULT_SEEK_COST_FACTOR;
double		yb_prev_cost_factor = YB_DEFAULT_PREV_COST_FACTOR;
int			yb_docdb_merge_cpu_cycles = YB_DEFAULT_DOCDB_MERGE_CPU_CYCLES;
int			yb_docdb_remote_filter_overhead_cycles = YB_DEFAULT_DOCDB_REMOTE_FILTER_OVERHEAD_CYCLES;

double		yb_inter_region_roundtrip_cost = YB_DEFAULT_INTER_REGION_ROUNDTRIP_COST;
double		yb_inter_region_transfer_cost = YB_DEFAULT_INTER_REGION_TRANSFER_COST;
double		yb_inter_zone_roundtrip_cost = YB_DEFAULT_INTER_ZONE_ROUNDTRIP_COST;
double		yb_inter_zone_transfer_cost = YB_DEFAULT_INTER_ZONE_TRANSFER_COST;
double		yb_local_roundtrip_cost = YB_DEFAULT_LOCAL_ROUNDTRIP_COST;
double		yb_local_transfer_cost = YB_DEFAULT_LOCAL_TRANSFER_COST;
double		yb_merge_scan_row_cost_factor = YB_DEFAULT_MERGE_SCAN_ROW_COST_FACTOR;
double		yb_merge_scan_stream_cost_factor = YB_DEFAULT_MERGE_SCAN_STREAM_COST_FACTOR;
double		yb_parallel_setup_cost_per_relation = YB_DEFAULT_PARALLEL_SETUP_COST_PER_RELATION;


double		recursive_worktable_factor = DEFAULT_RECURSIVE_WORKTABLE_FACTOR;

int			effective_cache_size = DEFAULT_EFFECTIVE_CACHE_SIZE;

Cost		disable_cost = 1.0e10;
Cost		bitmap_exceeded_work_mem_disable_cost = 5.0e9;

int			max_parallel_workers_per_gather = 2;

bool		enable_seqscan = true;
bool		enable_indexscan = true;
bool		enable_indexonlyscan = true;
bool		enable_bitmapscan = true;
bool		yb_enable_bitmapscan = false;
bool		enable_tidscan = true;
bool		enable_sort = true;
bool		enable_incremental_sort = true;
bool		enable_hashagg = true;
bool		enable_nestloop = true;
bool		enable_material = true;
bool		enable_memoize = true;
bool		enable_mergejoin = true;
bool		enable_hashjoin = true;
bool		enable_gathermerge = true;
bool		enable_partitionwise_join = false;
bool		enable_partitionwise_aggregate = true; /* YB: changed to true */
bool		enable_parallel_append = true;
bool		enable_parallel_hash = true;
bool		enable_partition_pruning = true;
bool		enable_presorted_aggregate = true;
bool		enable_async_append = true;
bool		yb_enable_geolocation_costing = true;
bool		yb_enable_batchednl = false;
YbCostModel yb_enable_cbo = YB_COST_MODEL_LEGACY;
bool		yb_ignore_stats = false;
bool		yb_legacy_bnl_cost = false;
bool		yb_ignore_bool_cond_for_legacy_estimate = false;

extern int	yb_bnl_batch_size;

typedef struct
{
	PlannerInfo *root;
	QualCost	total;
} cost_qual_eval_context;

typedef enum YbIndexCondTypes
{
	NO_CONDITIONS = 1,
	EQUALITY_EXPR = 2,
	IN_EXPR = 4,
	LOWER_BOUND_INEQUALITY_EXPR = 8,
	UPPER_BOUND_INEQUALITY_EXPR = 16
} YbIndexCondTypes;

static List *extract_nonindex_conditions(List *qual_clauses, List *indexclauses);
static MergeScanSelCache *cached_scansel(PlannerInfo *root,
										 RestrictInfo *rinfo,
										 PathKey *pathkey);
static void cost_rescan(PlannerInfo *root, Path *path,
						Cost *rescan_startup_cost, Cost *rescan_total_cost);
static bool cost_qual_eval_walker(Node *node, cost_qual_eval_context *context);
static void get_restriction_qual_cost(PlannerInfo *root, RelOptInfo *baserel,
									  ParamPathInfo *param_info,
									  QualCost *qpqual_cost);
static bool has_indexed_join_quals(NestPath *path);
static double approx_tuple_count(PlannerInfo *root, JoinPath *path,
								 List *quals);
static double calc_joinrel_size_estimate(PlannerInfo *root,
										 RelOptInfo *joinrel,
										 RelOptInfo *outer_rel,
										 RelOptInfo *inner_rel,
										 double outer_rows,
										 double inner_rows,
										 SpecialJoinInfo *sjinfo,
										 List *restrictlist);
static Selectivity get_foreign_key_join_selectivity(PlannerInfo *root,
													Relids outer_relids,
													Relids inner_relids,
													SpecialJoinInfo *sjinfo,
													List **restrictlist);
static Cost append_nonpartial_cost(List *subpaths, int numpaths,
								   int parallel_workers);
static void set_rel_width(PlannerInfo *root, RelOptInfo *rel);
static int32 get_expr_width(PlannerInfo *root, const Node *expr);
static double relation_byte_size(double tuples, int width);
static double page_size(double tuples, int width);
static double get_parallel_divisor(Path *path);

/* YB declarations */
static List *yb_get_bnl_extra_quals(JoinPath *joinpath);
static Cost yb_get_lsm_seek_cost(Cardinality num_tuples,
								 int num_key_value_pairs_per_tuple,
								 int num_sst_files);
static void yb_get_roundtrip_transfer_costs(Oid tablespace_id,
											Cost *roundtrip_cost,
											Cost *transfer_cost);
static Cardinality yb_first_fetch_limit(PlannerInfo *root, Path *path,
										bool has_local_quals);
static int	yb_count_scan_relations(Path *path);
static Cost yb_parallel_catalog_setup_cost(Path *subpath);
static int	yb_count_bitmap_indexes(Path *bitmapqual);
static Cardinality yb_plan_limit_bound(PlannerInfo *root, Path *path);
static bool yb_plan_keeps_limit_bound(PlannerInfo *root, List *pathkeys,
									  Path *uniqkeys_path);
static Path *yb_path_rows_subpath(Path *path);
static double yb_worker_rows_before_leader_reads(PlannerInfo *root,
												 Path *gather_path,
												 Path *subpath);


/*
 * clamp_row_est
 *		Force a row-count estimate to a sane value.
 */
double
clamp_row_est(double nrows)
{
	/*
	 * Avoid infinite and NaN row estimates.  Costs derived from such values
	 * are going to be useless.  Also force the estimate to be at least one
	 * row, to make explain output look better and to avoid possible
	 * divide-by-zero when interpolating costs.  Make it an integer, too.
	 */
	if (nrows > MAXIMUM_ROWCOUNT || isnan(nrows))
		nrows = MAXIMUM_ROWCOUNT;
	else if (nrows <= 1.0)
		nrows = 1.0;
	else
		nrows = rint(nrows);

	return nrows;
}

/*
 * clamp_width_est
 *		Force a tuple-width estimate to a sane value.
 *
 * The planner represents datatype width and tuple width estimates as int32.
 * When summing column width estimates to create a tuple width estimate,
 * it's possible to reach integer overflow in edge cases.  To ensure sane
 * behavior, we form such sums in int64 arithmetic and then apply this routine
 * to clamp to int32 range.
 */
int32
clamp_width_est(int64 tuple_width)
{
	/*
	 * Anything more than MaxAllocSize is clearly bogus, since we could not
	 * create a tuple that large.
	 */
	if (tuple_width > MaxAllocSize)
		return (int32) MaxAllocSize;

	/*
	 * Unlike clamp_row_est, we just Assert that the value isn't negative,
	 * rather than masking such errors.
	 */
	Assert(tuple_width >= 0);

	return (int32) tuple_width;
}


/*
 * cost_seqscan
 *	  Determines and returns the cost of scanning a relation sequentially.
 *
 * 'baserel' is the relation to be scanned
 * 'param_info' is the ParamPathInfo if this is a parameterized path, else NULL
 */
void
cost_seqscan(Path *path, PlannerInfo *root,
			 RelOptInfo *baserel, ParamPathInfo *param_info)
{
	Cost		startup_cost = 0;
	Cost		cpu_run_cost;
	Cost		disk_run_cost;
	double		spc_seq_page_cost;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	uint64		enable_mask = PGS_SEQSCAN;

	/* Should only be applied to base relations */
	Assert(baserel->relid > 0);
	Assert(baserel->rtekind == RTE_RELATION);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	/* fetch estimated page cost for tablespace containing table */
	get_tablespace_page_costs(baserel->reltablespace,
							  NULL,
							  &spc_seq_page_cost);

	/*
	 * disk costs
	 */
	disk_run_cost = spc_seq_page_cost * baserel->pages;

	/* CPU costs */
	get_restriction_qual_cost(root, baserel, param_info, &qpqual_cost);

	startup_cost += qpqual_cost.startup;
	cpu_per_tuple = cpu_tuple_cost + qpqual_cost.per_tuple;
	cpu_run_cost = cpu_per_tuple * baserel->tuples;
	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->pathtarget->cost.startup;
	cpu_run_cost += path->pathtarget->cost.per_tuple * path->rows;

	/* Adjust costing for parallelism, if used. */
	if (path->parallel_workers > 0)
	{
		double		parallel_divisor = get_parallel_divisor(path);

		/* The CPU cost is divided among all the workers. */
		cpu_run_cost /= parallel_divisor;

		/*
		 * It may be possible to amortize some of the I/O cost, but probably
		 * not very much, because most operating systems already do aggressive
		 * prefetching.  For now, we assume that the disk run cost can't be
		 * amortized at all.
		 */

		/*
		 * In the case of a parallel plan, the row count needs to represent
		 * the number of tuples processed per worker.
		 */
		path->rows = clamp_row_est(path->rows / parallel_divisor);
	}
	else
		enable_mask |= PGS_CONSIDER_NONPARTIAL;

	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) == enable_mask ? 0 : 1;
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + cpu_run_cost + disk_run_cost;
}

/*
 * cost_samplescan
 *	  Determines and returns the cost of scanning a relation using sampling.
 *
 * 'baserel' is the relation to be scanned
 * 'param_info' is the ParamPathInfo if this is a parameterized path, else NULL
 */
void
cost_samplescan(Path *path, PlannerInfo *root,
				RelOptInfo *baserel, ParamPathInfo *param_info)
{
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	RangeTblEntry *rte;
	TableSampleClause *tsc;
	TsmRoutine *tsm;
	double		spc_seq_page_cost,
				spc_random_page_cost,
				spc_page_cost;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	uint64		enable_mask = 0;

	/* Should only be applied to base relations with tablesample clauses */
	Assert(baserel->relid > 0);
	rte = planner_rt_fetch(baserel->relid, root);
	Assert(rte->rtekind == RTE_RELATION);
	tsc = rte->tablesample;
	Assert(tsc != NULL);
	tsm = GetTsmRoutine(tsc->tsmhandler);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	/* fetch estimated page cost for tablespace containing table */
	get_tablespace_page_costs(baserel->reltablespace,
							  &spc_random_page_cost,
							  &spc_seq_page_cost);

	/* if NextSampleBlock is used, assume random access, else sequential */
	spc_page_cost = (tsm->NextSampleBlock != NULL) ?
		spc_random_page_cost : spc_seq_page_cost;

	/*
	 * disk costs (recall that baserel->pages has already been set to the
	 * number of pages the sampling method will visit)
	 */
	run_cost += spc_page_cost * baserel->pages;

	/*
	 * CPU costs (recall that baserel->tuples has already been set to the
	 * number of tuples the sampling method will select).  Note that we ignore
	 * execution cost of the TABLESAMPLE parameter expressions; they will be
	 * evaluated only once per scan, and in most usages they'll likely be
	 * simple constants anyway.  We also don't charge anything for the
	 * calculations the sampling method might do internally.
	 */
	get_restriction_qual_cost(root, baserel, param_info, &qpqual_cost);

	startup_cost += qpqual_cost.startup;
	cpu_per_tuple = cpu_tuple_cost + qpqual_cost.per_tuple;
	run_cost += cpu_per_tuple * baserel->tuples;
	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->pathtarget->cost.startup;
	run_cost += path->pathtarget->cost.per_tuple * path->rows;

	if (path->parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;

	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) == enable_mask ? 0 : 1;
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * cost_gather
 *	  Determines and returns the cost of gather path.
 *
 * 'rel' is the relation to be operated upon
 * 'param_info' is the ParamPathInfo if this is a parameterized path, else NULL
 * 'rows' may be used to point to a row estimate; if non-NULL, it overrides
 * both 'rel' and 'param_info'.  This is useful when the path doesn't exactly
 * correspond to any particular RelOptInfo.
 */
void
cost_gather(GatherPath *path, PlannerInfo *root,
			RelOptInfo *rel, ParamPathInfo *param_info,
			double *rows)
{
	Cost		startup_cost = 0;
	Cost		run_cost = 0;

	/* Mark the path with the correct row estimate */
	if (rows)
		path->path.rows = *rows;
	else if (param_info)
		path->path.rows = param_info->ppi_rows;
	else
		path->path.rows = rel->rows;

	startup_cost = path->subpath->startup_cost;

	run_cost = path->subpath->total_cost - path->subpath->startup_cost;

	/* Parallel setup and communication cost. */
	startup_cost += parallel_setup_cost;

	/* YB: the workers load catalog data before their first fetch. */
	startup_cost += yb_parallel_catalog_setup_cost(path->subpath);

	run_cost += parallel_tuple_cost * path->path.rows;

	/*
	 * YB: as in cost_gather_merge, what a worker does before the leader can
	 * read any of the worker's rows is charged as startup cost, but only with
	 * parallel_leader_participation off.  A Gather returns the first row that
	 * any process has, and a leader that scans has rows of its own after its
	 * first response, so the Gather's first row then costs what upstream
	 * charges for it.  Unlike in cost_gather_merge, the rows that the startup
	 * cost pays for are those of one process, because the Gather does not
	 * wait for the other processes.
	 *
	 * Passing a row to the leader costs the same for every row, so that cost
	 * is spread over all rows.  What is left of the workers' cost after the
	 * move is for their later rows.
	 */
	if (IsYugaByteEnabled() && yb_enable_base_scans_cost_model)
	{
		Path	   *subpath = path->subpath;
		Cardinality startup_rows = yb_path_startup_rows(subpath);
		Cost		subpath_even_run_cost = yb_path_even_run_cost(subpath);
		Cost		tuple_queue_cost = parallel_tuple_cost * path->path.rows;

		if (!parallel_leader_participation)
		{
			double		unread_rows;
			Cost		unread_cost;

			unread_rows = yb_worker_rows_before_leader_reads(root, &path->path,
															 subpath);
			unread_cost = yb_run_cost_for_rows(subpath->total_cost -
											   subpath->startup_cost,
											   subpath_even_run_cost,
											   subpath->rows, startup_rows,
											   unread_rows, unread_rows);
			startup_cost += unread_cost;
			run_cost -= unread_cost;
			path->path.yb_startup_rows = fmax(startup_rows, unread_rows);
			path->path.yb_even_run_cost = tuple_queue_cost;
		}
		else
		{
			path->path.yb_startup_rows = startup_rows;
			path->path.yb_even_run_cost = subpath_even_run_cost +
				tuple_queue_cost;
		}
	}

	path->path.disabled_nodes = path->subpath->disabled_nodes
		+ ((rel->pgs_mask & PGS_GATHER) != 0 ? 0 : 1);
	path->path.startup_cost = startup_cost;
	path->path.total_cost = (startup_cost + run_cost);
}

/*
 * cost_gather_merge
 *	  Determines and returns the cost of gather merge path.
 *
 * GatherMerge merges several pre-sorted input streams, using a heap that at
 * any given instant holds the next tuple from each stream. If there are N
 * streams, we need about N*log2(N) tuple comparisons to construct the heap at
 * startup, and then for each output tuple, about log2(N) comparisons to
 * replace the top heap entry with the next tuple from the same stream.
 */
void
cost_gather_merge(GatherMergePath *path, PlannerInfo *root,
				  RelOptInfo *rel, ParamPathInfo *param_info,
				  int input_disabled_nodes,
				  Cost input_startup_cost, Cost input_total_cost,
				  double *rows)
{
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	Cost		comparison_cost;
	double		N;
	double		logN;

	/* Mark the path with the correct row estimate */
	if (rows)
		path->path.rows = *rows;
	else if (param_info)
		path->path.rows = param_info->ppi_rows;
	else
		path->path.rows = rel->rows;

	/*
	 * Add one to the number of workers to account for the leader.  This might
	 * be overgenerous since the leader will do less work than other workers
	 * in typical cases, but we'll go with it for now.
	 */
	Assert(path->num_workers > 0);
	N = (double) path->num_workers + 1;
	logN = LOG2(N);

	/* Assumed cost per tuple comparison */
	comparison_cost = 2.0 * cpu_operator_cost;

	/* Heap creation cost */
	startup_cost += comparison_cost * N * logN;

	/* Per-tuple heap maintenance cost */
	run_cost += path->path.rows * comparison_cost * logN;

	/* small cost for heap management, like cost_merge_append */
	run_cost += cpu_operator_cost * path->path.rows;

	/*
	 * Parallel setup and communication cost.  Since Gather Merge, unlike
	 * Gather, requires us to block until a tuple is available from every
	 * worker, we bump the IPC cost up a little bit as compared with Gather.
	 * For lack of a better idea, charge an extra 5%.
	 */
	startup_cost += parallel_setup_cost;

	/* YB: the workers load catalog data before their first fetch. */
	startup_cost += yb_parallel_catalog_setup_cost(path->subpath);

	run_cost += parallel_tuple_cost * path->path.rows * 1.05;

	/*
	 * YB: upstream leaves in run cost everything a worker does after its
	 * first row, and a Limit above pays a share of the run cost.  But a
	 * Gather Merge returns its first row only once it has a row from every
	 * worker, and the leader can read none of a worker's rows until the
	 * worker has produced yb_worker_rows_before_leader_reads() of them.  A
	 * worker scanning a YB relation gets its rows one storage request at a
	 * time, each for a whole parallel range whatever the LIMIT
	 * (yb_scan_apply_next_parallel_range), so with a selective filter the
	 * worker makes several requests to produce that many rows.  The Gather
	 * Merge has no row to return until that work is done, so that work is
	 * startup cost, which a Limit pays in full.
	 *
	 * What upstream has put in run_cost up to here is the leader's work for
	 * each row, which is spread over all rows.  What is left of the workers'
	 * cost after the move is for their later rows.
	 */
	if (IsYugaByteEnabled() && yb_enable_base_scans_cost_model)
	{
		Path	   *subpath = path->subpath;
		double		unread_rows;
		Cardinality startup_rows = yb_path_startup_rows(subpath);
		Cost		subpath_even_run_cost = yb_path_even_run_cost(subpath);
		Cost		unread_cost;

		unread_rows = yb_worker_rows_before_leader_reads(root, &path->path,
														 subpath);
		unread_cost = yb_run_cost_for_rows(input_total_cost -
										   input_startup_cost,
										   subpath_even_run_cost,
										   subpath->rows, startup_rows,
										   unread_rows, unread_rows);
		path->path.yb_even_run_cost = run_cost;
		startup_cost += unread_cost;
		run_cost -= unread_cost;
		if (subpath->rows > 0)
			path->path.yb_startup_rows =
				fmax(startup_rows, unread_rows) * path->path.rows /
				subpath->rows;
	}

	path->path.disabled_nodes = path->subpath->disabled_nodes
		+ ((rel->pgs_mask & PGS_GATHER_MERGE) != 0 ? 0 : 1);
	path->path.startup_cost = startup_cost + input_startup_cost;
	path->path.total_cost = (startup_cost + run_cost + input_total_cost);
}

static bool
ybShouldPenalizeMergeOption(IndexPath *path)
{
	bool penalize = false;
	if (path->indexinfo->yb_options != NIL)
	{
		int mergeOptionValue = ybGetValueForMergeOption(path->indexinfo->yb_options);
		if (mergeOptionValue >= 0)
		{
			if (path->yb_index_path_info.merge_scan_info == NULL)
			{
				if (mergeOptionValue == 1)
					penalize = true;
			}
			else if (mergeOptionValue == 0)
				penalize = true;
		}
	}

	return penalize;
}

/*
 * cost_index
 *	  Determines and returns the cost of scanning a relation using an index.
 *
 * 'path' describes the indexscan under consideration, and is complete
 *		except for the fields to be set by this routine
 * 'loop_count' is the number of repetitions of the indexscan to factor into
 *		estimates of caching behavior
 *
 * In addition to rows, startup_cost and total_cost, cost_index() sets the
 * path's indextotalcost and indexselectivity fields.  These values will be
 * needed if the IndexPath is used in a BitmapIndexScan.
 *
 * NOTE: path->indexquals must contain only clauses usable as index
 * restrictions.  Any additional quals evaluated as qpquals may reduce the
 * number of returned tuples, but they won't reduce the number of tuples
 * we have to fetch from the table, so they don't reduce the scan cost.
 */
void
cost_index(IndexPath *path, PlannerInfo *root, double loop_count,
		   bool partial_path)
{
	IndexOptInfo *index = path->indexinfo;
	RelOptInfo *baserel = index->rel;
	bool		indexonly = (path->path.pathtype == T_IndexOnlyScan);
	amcostestimate_function amcostestimate;
	List	   *qpquals;
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	Cost		cpu_run_cost = 0;
	Cost		indexStartupCost;
	Cost		indexTotalCost;
	Selectivity indexSelectivity;
	double		indexCorrelation,
				csquared;
	double		spc_seq_page_cost,
				spc_random_page_cost;
	Cost		min_IO_cost,
				max_IO_cost;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	double		tuples_fetched;
	double		pages_fetched;
	double		rand_heap_pages;
	double		index_pages;
	uint64		enable_mask;

	/* Should only be applied to base relations */
	Assert(IsA(baserel, RelOptInfo) &&
		   IsA(index, IndexOptInfo));
	Assert(baserel->relid > 0);
	Assert(baserel->rtekind == RTE_RELATION);

	/*
	 * Mark the path with the correct row estimate, and identify which quals
	 * will need to be enforced as qpquals.  We need not check any quals that
	 * are implied by the index's predicate, so we can use indrestrictinfo not
	 * baserestrictinfo as the list of relevant restriction clauses for the
	 * rel.
	 */
	if (path->path.param_info)
	{
		path->path.rows = path->path.param_info->ppi_rows;
		/* qpquals come from the rel's restriction clauses and ppi_clauses */
		qpquals = list_concat(extract_nonindex_conditions(path->indexinfo->indrestrictinfo,
														  path->indexclauses),
							  extract_nonindex_conditions(path->path.param_info->ppi_clauses,
														  path->indexclauses));
	}
	else
	{
		path->path.rows = baserel->rows;
		/* qpquals come from just the rel's restriction clauses */
		qpquals = extract_nonindex_conditions(path->indexinfo->indrestrictinfo,
											  path->indexclauses);
	}

	/*
	 * is this scan type disabled?  YB: so is a path that does not follow
	 * a hint's merge= option.
	 */
	enable_mask = (indexonly ? PGS_INDEXONLYSCAN : PGS_INDEXSCAN)
		| (partial_path ? 0 : PGS_CONSIDER_NONPARTIAL);
	path->path.disabled_nodes =
		((baserel->pgs_mask & enable_mask) == enable_mask &&
		 !ybShouldPenalizeMergeOption(path)) ? 0 : 1;

	/*
	 * Call index-access-method-specific code to estimate the processing cost
	 * for scanning the index, as well as the selectivity of the index (ie,
	 * the fraction of main-table tuples we will have to retrieve) and its
	 * correlation to the main-table tuple order.  We need a cast here because
	 * pathnodes.h uses a weak function type to avoid including amapi.h.
	 */
	amcostestimate = (amcostestimate_function) index->amcostestimate;
	amcostestimate(root, path, loop_count,
				   &indexStartupCost, &indexTotalCost,
				   &indexSelectivity, &indexCorrelation,
				   &index_pages);

	/*
	 * Save amcostestimate's results for possible use in bitmap scan planning.
	 * We don't bother to save indexStartupCost or indexCorrelation, because a
	 * bitmap scan doesn't care about either.
	 */
	path->indextotalcost = indexTotalCost;
	path->indexselectivity = indexSelectivity;

	/* all costs for touching index itself included here */
	startup_cost += indexStartupCost;
	run_cost += indexTotalCost - indexStartupCost;

	/* estimate number of main-table tuples fetched */
	tuples_fetched = clamp_row_est(indexSelectivity * baserel->tuples);

	/* fetch estimated page costs for tablespace containing table */
	get_tablespace_page_costs(baserel->reltablespace,
							  &spc_random_page_cost,
							  &spc_seq_page_cost);

	/*----------
	 * Estimate number of main-table pages fetched, and compute I/O cost.
	 *
	 * When the index ordering is uncorrelated with the table ordering,
	 * we use an approximation proposed by Mackert and Lohman (see
	 * index_pages_fetched() for details) to compute the number of pages
	 * fetched, and then charge spc_random_page_cost per page fetched.
	 *
	 * When the index ordering is exactly correlated with the table ordering
	 * (just after a CLUSTER, for example), the number of pages fetched should
	 * be exactly selectivity * table_size.  What's more, all but the first
	 * will be sequential fetches, not the random fetches that occur in the
	 * uncorrelated case.  So if the number of pages is more than 1, we
	 * ought to charge
	 *		spc_random_page_cost + (pages_fetched - 1) * spc_seq_page_cost
	 * For partially-correlated indexes, we ought to charge somewhere between
	 * these two estimates.  We currently interpolate linearly between the
	 * estimates based on the correlation squared (XXX is that appropriate?).
	 *
	 * If it's an index-only scan, then we will not need to fetch any heap
	 * pages for which the visibility map shows all tuples are visible.
	 * Hence, reduce the estimated number of heap fetches accordingly.
	 * We use the measured fraction of the entire heap that is all-visible,
	 * which might not be particularly relevant to the subset of the heap
	 * that this query will fetch; but it's not clear how to do better.
	 *----------
	 */
	if (loop_count > 1)
	{
		/*
		 * For repeated indexscans, the appropriate estimate for the
		 * uncorrelated case is to scale up the number of tuples fetched in
		 * the Mackert and Lohman formula by the number of scans, so that we
		 * estimate the number of pages fetched by all the scans; then
		 * pro-rate the costs for one scan.  In this case we assume all the
		 * fetches are random accesses.
		 */
		pages_fetched = index_pages_fetched(tuples_fetched * loop_count,
											baserel->pages,
											(double) index->pages,
											root);

		if (indexonly)
			pages_fetched = ceil(pages_fetched * (1.0 - baserel->allvisfrac));

		rand_heap_pages = pages_fetched;

		max_IO_cost = (pages_fetched * spc_random_page_cost) / loop_count;

		/*
		 * In the perfectly correlated case, the number of pages touched by
		 * each scan is selectivity * table_size, and we can use the Mackert
		 * and Lohman formula at the page level to estimate how much work is
		 * saved by caching across scans.  We still assume all the fetches are
		 * random, though, which is an overestimate that's hard to correct for
		 * without double-counting the cache effects.  (But in most cases
		 * where such a plan is actually interesting, only one page would get
		 * fetched per scan anyway, so it shouldn't matter much.)
		 */
		pages_fetched = ceil(indexSelectivity * (double) baserel->pages);

		pages_fetched = index_pages_fetched(pages_fetched * loop_count,
											baserel->pages,
											(double) index->pages,
											root);

		if (indexonly)
			pages_fetched = ceil(pages_fetched * (1.0 - baserel->allvisfrac));

		min_IO_cost = (pages_fetched * spc_random_page_cost) / loop_count;
	}
	else
	{
		/*
		 * Normal case: apply the Mackert and Lohman formula, and then
		 * interpolate between that and the correlation-derived result.
		 */
		pages_fetched = index_pages_fetched(tuples_fetched,
											baserel->pages,
											(double) index->pages,
											root);

		if (indexonly)
			pages_fetched = ceil(pages_fetched * (1.0 - baserel->allvisfrac));

		rand_heap_pages = pages_fetched;

		/* max_IO_cost is for the perfectly uncorrelated case (csquared=0) */
		max_IO_cost = pages_fetched * spc_random_page_cost;

		/* min_IO_cost is for the perfectly correlated case (csquared=1) */
		pages_fetched = ceil(indexSelectivity * (double) baserel->pages);

		if (indexonly)
			pages_fetched = ceil(pages_fetched * (1.0 - baserel->allvisfrac));

		if (pages_fetched > 0)
		{
			min_IO_cost = spc_random_page_cost;
			if (pages_fetched > 1)
				min_IO_cost += (pages_fetched - 1) * spc_seq_page_cost;
		}
		else
			min_IO_cost = 0;
	}

	if (partial_path)
	{
		/*
		 * For index only scans compute workers based on number of index pages
		 * fetched; the number of heap pages we fetch might be so small as to
		 * effectively rule out parallelism, which we don't want to do.
		 */
		if (indexonly)
			rand_heap_pages = -1;

		/*
		 * Estimate the number of parallel workers required to scan index. Use
		 * the number of heap pages computed considering heap fetches won't be
		 * sequential as for parallel scans the pages are accessed in random
		 * order.
		 */
		path->path.parallel_workers = compute_parallel_worker(baserel,
															  rand_heap_pages,
															  index_pages,
															  max_parallel_workers_per_gather);

		/*
		 * Fall out if workers can't be assigned for parallel scan, because in
		 * such a case this path will be rejected.  So there is no benefit in
		 * doing extra computation.
		 */
		if (path->path.parallel_workers <= 0)
			return;

		path->path.parallel_aware = true;
	}

	/*
	 * Now interpolate based on estimated index order correlation to get total
	 * disk I/O cost for main table accesses.
	 */
	csquared = indexCorrelation * indexCorrelation;

	run_cost += max_IO_cost + csquared * (min_IO_cost - max_IO_cost);

	/*
	 * Estimate CPU costs per tuple.
	 *
	 * What we want here is cpu_tuple_cost plus the evaluation costs of any
	 * qual clauses that we have to evaluate as qpquals.
	 */
	cost_qual_eval(&qpqual_cost, qpquals, root);

	startup_cost += qpqual_cost.startup;
	cpu_per_tuple = cpu_tuple_cost + qpqual_cost.per_tuple;

	cpu_run_cost += cpu_per_tuple * tuples_fetched;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->path.pathtarget->cost.startup;
	cpu_run_cost += path->path.pathtarget->cost.per_tuple * path->path.rows;

	/* Adjust costing for parallelism, if used. */
	if (path->path.parallel_workers > 0)
	{
		double		parallel_divisor = get_parallel_divisor(&path->path);

		path->path.rows = clamp_row_est(path->path.rows / parallel_divisor);

		/* The CPU cost is divided among all the workers. */
		cpu_run_cost /= parallel_divisor;
	}

	run_cost += cpu_run_cost;

	path->path.startup_cost = startup_cost;
	path->path.total_cost = startup_cost + run_cost;
}

/*
 * extract_nonindex_conditions
 *
 * Given a list of quals to be enforced in an indexscan, extract the ones that
 * will have to be applied as qpquals (ie, the index machinery won't handle
 * them).  Here we detect only whether a qual clause is directly redundant
 * with some indexclause.  If the index path is chosen for use, createplan.c
 * will try a bit harder to get rid of redundant qual conditions; specifically
 * it will see if quals can be proven to be implied by the indexquals.  But
 * it does not seem worth the cycles to try to factor that in at this stage,
 * since we're only trying to estimate qual eval costs.  Otherwise this must
 * match the logic in create_indexscan_plan().
 *
 * qual_clauses, and the result, are lists of RestrictInfos.
 * indexclauses is a list of IndexClauses.
 */
static List *
extract_nonindex_conditions(List *qual_clauses, List *indexclauses)
{
	List	   *result = NIL;
	ListCell   *lc;

	foreach(lc, qual_clauses)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);

		if (rinfo->pseudoconstant)
			continue;			/* we may drop pseudoconstants here */
		if (is_redundant_with_indexclauses(rinfo, indexclauses))
			continue;			/* dup or derived from same EquivalenceClass */

		Assert(list_length(rinfo->yb_batched_rinfo) <= 2);
		if (rinfo->yb_batched_rinfo &&
			(list_member_ptr(indexclauses, linitial(rinfo->yb_batched_rinfo)) ||
			 (list_length(rinfo->yb_batched_rinfo) >= 2 &&
			  list_member_ptr(indexclauses, lsecond(rinfo->yb_batched_rinfo)))))
			continue;
		/* ... skip the predicate proof attempt createplan.c will try ... */
		result = lappend(result, rinfo);
	}
	return result;
}

/*
 * index_pages_fetched
 *	  Estimate the number of pages actually fetched after accounting for
 *	  cache effects.
 *
 * We use an approximation proposed by Mackert and Lohman, "Index Scans
 * Using a Finite LRU Buffer: A Validated I/O Model", ACM Transactions
 * on Database Systems, Vol. 14, No. 3, September 1989, Pages 401-424.
 * The Mackert and Lohman approximation is that the number of pages
 * fetched is
 *	PF =
 *		min(2TNs/(2T+Ns), T)			when T <= b
 *		2TNs/(2T+Ns)					when T > b and Ns <= 2Tb/(2T-b)
 *		b + (Ns - 2Tb/(2T-b))*(T-b)/T	when T > b and Ns > 2Tb/(2T-b)
 * where
 *		T = # pages in table
 *		N = # tuples in table
 *		s = selectivity = fraction of table to be scanned
 *		b = # buffer pages available (we include kernel space here)
 *
 * We assume that effective_cache_size is the total number of buffer pages
 * available for the whole query, and pro-rate that space across all the
 * tables in the query and the index currently under consideration.  (This
 * ignores space needed for other indexes used by the query, but since we
 * don't know which indexes will get used, we can't estimate that very well;
 * and in any case counting all the tables may well be an overestimate, since
 * depending on the join plan not all the tables may be scanned concurrently.)
 *
 * The product Ns is the number of tuples fetched; we pass in that
 * product rather than calculating it here.  "pages" is the number of pages
 * in the object under consideration (either an index or a table).
 * "index_pages" is the amount to add to the total table space, which was
 * computed for us by make_one_rel.
 *
 * Caller is expected to have ensured that tuples_fetched is greater than zero
 * and rounded to integer (see clamp_row_est).  The result will likewise be
 * greater than zero and integral.
 */
double
index_pages_fetched(double tuples_fetched, BlockNumber pages,
					double index_pages, PlannerInfo *root)
{
	double		pages_fetched;
	double		total_pages;
	double		T,
				b;

	/* T is # pages in table, but don't allow it to be zero */
	T = (pages > 1) ? (double) pages : 1.0;

	/* Compute number of pages assumed to be competing for cache space */
	total_pages = root->total_table_pages + index_pages;
	total_pages = Max(total_pages, 1.0);
	Assert(T <= total_pages);

	/* b is pro-rated share of effective_cache_size */
	b = (double) effective_cache_size * T / total_pages;

	/* force it positive and integral */
	if (b <= 1.0)
		b = 1.0;
	else
		b = ceil(b);

	/* This part is the Mackert and Lohman formula */
	if (T <= b)
	{
		pages_fetched =
			(2.0 * T * tuples_fetched) / (2.0 * T + tuples_fetched);
		if (pages_fetched >= T)
			pages_fetched = T;
		else
			pages_fetched = ceil(pages_fetched);
	}
	else
	{
		double		lim;

		lim = (2.0 * T * b) / (2.0 * T - b);
		if (tuples_fetched <= lim)
		{
			pages_fetched =
				(2.0 * T * tuples_fetched) / (2.0 * T + tuples_fetched);
		}
		else
		{
			pages_fetched =
				b + (tuples_fetched - lim) * (T - b) / T;
		}
		pages_fetched = ceil(pages_fetched);
	}
	return pages_fetched;
}

/*
 * get_indexpath_pages
 *		Determine the total size of the indexes used in a bitmap index path.
 *
 * Note: if the same index is used more than once in a bitmap tree, we will
 * count it multiple times, which perhaps is the wrong thing ... but it's
 * not completely clear, and detecting duplicates is difficult, so ignore it
 * for now.
 */
static double
get_indexpath_pages(Path *bitmapqual)
{
	double		result = 0;
	ListCell   *l;

	if (IsA(bitmapqual, BitmapAndPath))
	{
		BitmapAndPath *apath = (BitmapAndPath *) bitmapqual;

		foreach(l, apath->bitmapquals)
		{
			result += get_indexpath_pages((Path *) lfirst(l));
		}
	}
	else if (IsA(bitmapqual, BitmapOrPath))
	{
		BitmapOrPath *opath = (BitmapOrPath *) bitmapqual;

		foreach(l, opath->bitmapquals)
		{
			result += get_indexpath_pages((Path *) lfirst(l));
		}
	}
	else if (IsA(bitmapqual, IndexPath))
	{
		IndexPath  *ipath = (IndexPath *) bitmapqual;

		result = (double) ipath->indexinfo->pages;
	}
	else
		elog(ERROR, "unrecognized node type: %d", nodeTag(bitmapqual));

	return result;
}

/*
 * cost_bitmap_heap_scan
 *	  Determines and returns the cost of scanning a relation using a bitmap
 *	  index-then-heap plan.
 *
 * 'baserel' is the relation to be scanned
 * 'param_info' is the ParamPathInfo if this is a parameterized path, else NULL
 * 'bitmapqual' is a tree of IndexPaths, BitmapAndPaths, and BitmapOrPaths
 * 'loop_count' is the number of repetitions of the indexscan to factor into
 *		estimates of caching behavior
 *
 * Note: the component IndexPaths in bitmapqual should have been costed
 * using the same loop_count.
 */
void
cost_bitmap_heap_scan(Path *path, PlannerInfo *root, RelOptInfo *baserel,
					  ParamPathInfo *param_info,
					  Path *bitmapqual, double loop_count)
{
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	Cost		indexTotalCost;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	Cost		cost_per_page;
	Cost		cpu_run_cost;
	double		tuples_fetched;
	double		pages_fetched;
	double		spc_seq_page_cost,
				spc_random_page_cost;
	double		T;
	uint64		enable_mask = PGS_BITMAPSCAN;

	/* Should only be applied to base relations */
	Assert(IsA(baserel, RelOptInfo));
	Assert(baserel->relid > 0);
	Assert(baserel->rtekind == RTE_RELATION);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	pages_fetched = compute_bitmap_pages(root, baserel, bitmapqual,
										 loop_count, &indexTotalCost,
										 &tuples_fetched);

	startup_cost += indexTotalCost;
	T = (baserel->pages > 1) ? (double) baserel->pages : 1.0;

	/* Fetch estimated page costs for tablespace containing table. */
	get_tablespace_page_costs(baserel->reltablespace,
							  &spc_random_page_cost,
							  &spc_seq_page_cost);

	/*
	 * For small numbers of pages we should charge spc_random_page_cost
	 * apiece, while if nearly all the table's pages are being read, it's more
	 * appropriate to charge spc_seq_page_cost apiece.  The effect is
	 * nonlinear, too. For lack of a better idea, interpolate like this to
	 * determine the cost per page.
	 */
	if (pages_fetched >= 2.0)
		cost_per_page = spc_random_page_cost -
			(spc_random_page_cost - spc_seq_page_cost)
			* sqrt(pages_fetched / T);
	else
		cost_per_page = spc_random_page_cost;

	run_cost += pages_fetched * cost_per_page;

	/*
	 * Estimate CPU costs per tuple.
	 *
	 * Often the indexquals don't need to be rechecked at each tuple ... but
	 * not always, especially not if there are enough tuples involved that the
	 * bitmaps become lossy.  For the moment, just assume they will be
	 * rechecked always.  This means we charge the full freight for all the
	 * scan clauses.
	 */
	get_restriction_qual_cost(root, baserel, param_info, &qpqual_cost);

	startup_cost += qpqual_cost.startup;
	cpu_per_tuple = cpu_tuple_cost + qpqual_cost.per_tuple;
	cpu_run_cost = cpu_per_tuple * tuples_fetched;

	/* Adjust costing for parallelism, if used. */
	if (path->parallel_workers > 0)
	{
		double		parallel_divisor = get_parallel_divisor(path);

		/* The CPU cost is divided among all the workers. */
		cpu_run_cost /= parallel_divisor;

		path->rows = clamp_row_est(path->rows / parallel_divisor);
	}
	else
		enable_mask |= PGS_CONSIDER_NONPARTIAL;


	run_cost += cpu_run_cost;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->pathtarget->cost.startup;
	run_cost += path->pathtarget->cost.per_tuple * path->rows;

	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) == enable_mask ? 0 : 1;
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * cost_bitmap_tree_node
 *		Extract cost and selectivity from a bitmap tree node (index/and/or)
 */
void
cost_bitmap_tree_node(Path *path, Cost *cost, Selectivity *selec)
{
	if (IsA(path, IndexPath))
	{
		*cost = ((IndexPath *) path)->indextotalcost;
		*selec = ((IndexPath *) path)->indexselectivity;

		/*
		 * Charge a small amount per retrieved tuple to reflect the costs of
		 * manipulating the bitmap.  This is mostly to make sure that a bitmap
		 * scan doesn't look to be the same cost as an indexscan to retrieve a
		 * single tuple.
		 */
		*cost += 0.1 * cpu_operator_cost * path->rows;
	}
	else if (IsA(path, BitmapAndPath))
	{
		*cost = path->total_cost;
		*selec = ((BitmapAndPath *) path)->bitmapselectivity;
	}
	else if (IsA(path, BitmapOrPath))
	{
		*cost = path->total_cost;
		*selec = ((BitmapOrPath *) path)->bitmapselectivity;
	}
	else
	{
		elog(ERROR, "unrecognized node type: %d", nodeTag(path));
		*cost = *selec = 0;		/* keep compiler quiet */
	}
}

/*
 * cost_bitmap_and_node
 *		Estimate the cost of a BitmapAnd node
 *
 * Note that this considers only the costs of index scanning and bitmap
 * creation, not the eventual heap access.  In that sense the object isn't
 * truly a Path, but it has enough path-like properties (costs in particular)
 * to warrant treating it as one.  We don't bother to set the path rows field,
 * however.
 */
void
cost_bitmap_and_node(BitmapAndPath *path, PlannerInfo *root)
{
	Cost		totalCost;
	Selectivity selec;
	ListCell   *l;

	/*
	 * We estimate AND selectivity on the assumption that the inputs are
	 * independent.  This is probably often wrong, but we don't have the info
	 * to do better.
	 *
	 * The runtime cost of the BitmapAnd itself is estimated at 100x
	 * cpu_operator_cost for each tbm_intersect needed.  Probably too small,
	 * definitely too simplistic?
	 */
	totalCost = 0.0;
	selec = 1.0;
	foreach(l, path->bitmapquals)
	{
		Path	   *subpath = (Path *) lfirst(l);
		Cost		subCost;
		Selectivity subselec;

		cost_bitmap_tree_node(subpath, &subCost, &subselec);

		selec *= subselec;

		totalCost += subCost;
		if (l != list_head(path->bitmapquals))
			totalCost += 100.0 * cpu_operator_cost;
	}
	path->bitmapselectivity = selec;
	path->path.rows = 0;		/* per above, not used */
	path->path.disabled_nodes = 0;
	path->path.startup_cost = totalCost;
	path->path.total_cost = totalCost;
}

/*
 * cost_bitmap_or_node
 *		Estimate the cost of a BitmapOr node
 *
 * See comments for cost_bitmap_and_node.
 */
void
cost_bitmap_or_node(BitmapOrPath *path, PlannerInfo *root)
{
	Cost		totalCost;
	Selectivity selec;
	ListCell   *l;

	/*
	 * We estimate OR selectivity on the assumption that the inputs are
	 * non-overlapping, since that's often the case in "x IN (list)" type
	 * situations.  Of course, we clamp to 1.0 at the end.
	 *
	 * The runtime cost of the BitmapOr itself is estimated at 100x
	 * cpu_operator_cost for each tbm_union needed.  Probably too small,
	 * definitely too simplistic?  We are aware that the tbm_unions are
	 * optimized out when the inputs are BitmapIndexScans.
	 */
	totalCost = 0.0;
	selec = 0.0;
	foreach(l, path->bitmapquals)
	{
		Path	   *subpath = (Path *) lfirst(l);
		Cost		subCost;
		Selectivity subselec;

		cost_bitmap_tree_node(subpath, &subCost, &subselec);

		selec += subselec;

		totalCost += subCost;
		if (l != list_head(path->bitmapquals) &&
			!IsA(subpath, IndexPath))
			totalCost += 100.0 * cpu_operator_cost;
	}
	path->bitmapselectivity = Min(selec, 1.0);
	path->path.rows = 0;		/* per above, not used */
	path->path.startup_cost = totalCost;
	path->path.total_cost = totalCost;
}

/*
 * yb_cost_bitmap_tree_node
 *		Extract cost and selectivity from a bitmap tree node (index/and/or)
 */
void
yb_cost_bitmap_tree_node(Path *path, Cost *cost, Selectivity *selec, int *ybctid_width)
{
	Assert(yb_enable_base_scans_cost_model);

	if (IsA(path, IndexPath))
	{
		IndexPath  *ipath = (IndexPath *) path;

		*cost = ipath->indextotalcost;
		*selec = ipath->indexselectivity;

		/*
		 * Do not select Bitmap Scan if we expect to exceed work_mem, because
		 * we become extremely inefficient when we exceed work_mem.
		 */
		long		maxentries = yb_tbm_calculate_entries(work_mem * 1024L,
														  ipath->ybctid_width);

		Cardinality	bitmap_rows =
				clamp_row_est(ipath->indexselectivity *
							  ipath->path.parent->tuples);

		if (bitmap_rows > maxentries && *cost < bitmap_exceeded_work_mem_disable_cost)
			*cost += bitmap_exceeded_work_mem_disable_cost;

		/* Update the node cost with new calculations */
		ipath->indextotalcost = *cost;

		if (ybctid_width)
			*ybctid_width = ipath->ybctid_width;

		/*
		 * Charge a small amount per retrieved tuple to reflect the costs of
		 * manipulating the bitmap.  This is mostly to make sure that a bitmap
		 * scan doesn't look to be the same cost as an indexscan to retrieve a
		 * single tuple.
		 */
		*cost += 0.1 * cpu_operator_cost * path->rows;
	}
	else if (IsA(path, BitmapAndPath))
	{
		*cost = path->total_cost;
		*selec = ((BitmapAndPath *) path)->bitmapselectivity;
		if (ybctid_width)
			*ybctid_width = ((BitmapAndPath *) path)->ybctid_width;
	}
	else if (IsA(path, BitmapOrPath))
	{
		*cost = path->total_cost;
		*selec = ((BitmapOrPath *) path)->bitmapselectivity;
		if (ybctid_width)
			*ybctid_width = ((BitmapOrPath *) path)->ybctid_width;
	}
	else
	{
		elog(ERROR, "unrecognized node type: %d", nodeTag(path));
		*cost = *selec = 0;		/* keep compiler quiet */
	}
}

/*
 * yb_cost_bitmap_and_node
 *		Estimate the cost of a BitmapAnd node
 *
 * Note that this considers only the costs of index scanning and bitmap
 * creation, not the eventual table access.  In that sense the object isn't
 * truly a Path, but it has enough path-like properties (costs in particular)
 * to warrant treating it as one.
 */
void
yb_cost_bitmap_and_node(BitmapAndPath *path, PlannerInfo *root)
{
	Cost		startup_cost;
	Cost		run_cost;
	Selectivity selec;
	Cardinality	least_rows;
	ListCell   *l;
	int			ybctid_width_sum;
	bool		exceeded_work_mem;

	Assert(yb_enable_base_scans_cost_model);

	/*
	 * We estimate AND selectivity on the assumption that the inputs are
	 * independent.  This is probably often wrong, but we don't have the info
	 * to do better.
	 *
	 * The runtime cost of the BitmapAnd itself is estimated at
	 *   cpu_operator_cost * [estimated number of rows from each subpath]
	 *
	 * We estimate the number of rows returned as
	 *   [the smallest bitmap] * [the estimated selectivity of the AND node]
	 *
	 * We simply estimate the average ybctid width as
	 *   avg(ybctid_width for subpath.ybctid_width in subpaths]
	 * We make no effort to account for some subpaths contributing more rows,
	 * because the difference is negligible.
	 */
	startup_cost = 0.0;
	run_cost = 0.0;
	selec = 1.0;
	least_rows = path->path.parent->rows;
	ybctid_width_sum = 0;
	exceeded_work_mem = false;

	foreach(l, path->bitmapquals)
	{
		Path	   *subpath = (Path *) lfirst(l);
		Cost		subcost;
		Selectivity subselec;
		int			subybctidwidth;

		yb_cost_bitmap_tree_node(subpath, &subcost, &subselec, &subybctidwidth);

		selec *= subselec;

		if (subcost < bitmap_exceeded_work_mem_disable_cost)
			startup_cost += subcost;
		else
		{
			startup_cost += subcost - bitmap_exceeded_work_mem_disable_cost;
			exceeded_work_mem = true;
		}

		if (l != list_head(path->bitmapquals))
			run_cost += subpath->rows * cpu_operator_cost;

		least_rows = Min(least_rows, subpath->rows);

		ybctid_width_sum += subybctidwidth;
	}

	if (exceeded_work_mem)
		startup_cost += bitmap_exceeded_work_mem_disable_cost;

	path->bitmapselectivity = selec;
	path->path.rows = least_rows * selec;
	path->ybctid_width = ybctid_width_sum / list_length(path->bitmapquals);
	path->path.startup_cost = startup_cost;
	path->path.total_cost = startup_cost + run_cost;
}

/*
 * yb_cost_bitmap_or_node
 *		Estimate the cost of a BitmapOr node
 *
 * See comments for yb_cost_bitmap_and_node.
 */
void
yb_cost_bitmap_or_node(BitmapOrPath *path, PlannerInfo *root)
{
	Cost		startup_cost;
	Cost		run_cost;
	Selectivity selec;
	double		total_rows;
	ListCell   *l;
	int			ybctid_width_sum;
	bool		exceeded_work_mem;

	Assert(yb_enable_base_scans_cost_model);

	/*
	 * We estimate OR selectivity on the assumption that the inputs are
	 * non-overlapping, since that's often the case in "x IN (list)" type
	 * situations.  Of course, we clamp to 1.0 at the end.
	 *
	 * We are aware that the unions are optimized out when the inputs are
	 * BitmapIndexScans. The runtime cost of the BitmapOr itself is estimated at
	 *   cpu_operator_cost * [estimated rows from each non-index subpath]
	 *
	 * We estimate the number of rows returned as
	 *   Min([total unioned rows], [baserel rows]) * selectivity
	 *
	 * We simply estimate the average ybctid width as
	 *   avg(ybctid_width for subpath.ybctid_width in subpaths]
	 * We make no effort to account for some subpaths contributing more rows,
	 * because the difference is negligible.
	 */
	startup_cost = 0.0;
	run_cost = 0.0;
	selec = 0.0;
	total_rows = 0.0;
	ybctid_width_sum = 0;
	exceeded_work_mem = false;

	foreach(l, path->bitmapquals)
	{
		Path	   *subpath = (Path *) lfirst(l);
		Cost		subcost;
		Selectivity subselec;
		int			subybctidwidth;

		yb_cost_bitmap_tree_node(subpath, &subcost, &subselec, &subybctidwidth);

		selec += subselec;

		if (subcost < bitmap_exceeded_work_mem_disable_cost)
			startup_cost += subcost;
		else
		{
			startup_cost += subcost - bitmap_exceeded_work_mem_disable_cost;
			exceeded_work_mem = true;
		}

		if (l != list_head(path->bitmapquals) &&
			!IsA(subpath, IndexPath))
			startup_cost += subpath->rows * cpu_operator_cost;

		total_rows += subpath->rows;

		ybctid_width_sum += subybctidwidth;
	}

	/*
	 * Bitmap Or can increase the bitmap size, resulting in exceeding work_mem.
	 * If any of the subpaths or this node itself is estimated to exceed
	 * work_mem, mark this as so.
	 */
	if (exceeded_work_mem ||
		path->path.rows > yb_tbm_calculate_entries(work_mem * 1024L,
												   path->ybctid_width))
		startup_cost += bitmap_exceeded_work_mem_disable_cost;

	path->bitmapselectivity = Min(selec, 1.0);
	path->path.rows = (Min(path->path.parent->rows, total_rows) *
					   path->bitmapselectivity);
	path->ybctid_width = ybctid_width_sum / list_length(path->bitmapquals);
	path->path.startup_cost = startup_cost;
	path->path.total_cost = startup_cost + run_cost;
}

/*
 * cost_tidscan
 *	  Determines and returns the cost of scanning a relation using TIDs.
 *
 * 'baserel' is the relation to be scanned
 * 'tidquals' is the list of TID-checkable quals
 * 'param_info' is the ParamPathInfo if this is a parameterized path, else NULL
 */
void
cost_tidscan(Path *path, PlannerInfo *root,
			 RelOptInfo *baserel, List *tidquals, ParamPathInfo *param_info)
{
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	QualCost	tid_qual_cost;
	double		ntuples;
	ListCell   *l;
	double		spc_random_page_cost;
	uint64		enable_mask = 0;

	/* Should only be applied to base relations */
	Assert(baserel->relid > 0);
	Assert(baserel->rtekind == RTE_RELATION);
	Assert(tidquals != NIL);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	/* Count how many tuples we expect to retrieve */
	ntuples = 0;
	foreach(l, tidquals)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, l);
		Expr	   *qual = rinfo->clause;

		/*
		 * We must use a TID scan for CurrentOfExpr; in any other case, we
		 * should be generating a TID scan only if TID scans are allowed.
		 * Also, if CurrentOfExpr is the qual, there should be only one.
		 */
		Assert((baserel->pgs_mask & PGS_TIDSCAN) != 0 || IsA(qual, CurrentOfExpr));
		Assert(list_length(tidquals) == 1 || !IsA(qual, CurrentOfExpr));

		if (IsA(qual, ScalarArrayOpExpr))
		{
			/* Each element of the array yields 1 tuple */
			ScalarArrayOpExpr *saop = (ScalarArrayOpExpr *) qual;
			Node	   *arraynode = (Node *) lsecond(saop->args);

			ntuples += estimate_array_length(root, arraynode);
		}
		else if (IsA(qual, CurrentOfExpr))
		{
			/* CURRENT OF yields 1 tuple */
			ntuples++;
		}
		else
		{
			/* It's just CTID = something, count 1 tuple */
			ntuples++;
		}
	}

	/*
	 * The TID qual expressions will be computed once, any other baserestrict
	 * quals once per retrieved tuple.
	 */
	cost_qual_eval(&tid_qual_cost, tidquals, root);

	/* fetch estimated page cost for tablespace containing table */
	get_tablespace_page_costs(baserel->reltablespace,
							  &spc_random_page_cost,
							  NULL);

	/* disk costs --- assume each tuple on a different page */
	run_cost += spc_random_page_cost * ntuples;

	/* Add scanning CPU costs */
	get_restriction_qual_cost(root, baserel, param_info, &qpqual_cost);

	/* XXX currently we assume TID quals are a subset of qpquals */
	startup_cost += qpqual_cost.startup + tid_qual_cost.per_tuple;
	cpu_per_tuple = cpu_tuple_cost + qpqual_cost.per_tuple -
		tid_qual_cost.per_tuple;
	run_cost += cpu_per_tuple * ntuples;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->pathtarget->cost.startup;
	run_cost += path->pathtarget->cost.per_tuple * path->rows;

	/*
	 * There are assertions above verifying that we only reach this function
	 * either when baserel->pgs_mask includes PGS_TIDSCAN or when the TID scan
	 * is the only legal path, so we only need to consider the effects of
	 * PGS_CONSIDER_NONPARTIAL here.
	 */
	if (path->parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;
	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) != enable_mask ? 1 : 0;
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * cost_tidrangescan
 *	  Determines and sets the costs of scanning a relation using a range of
 *	  TIDs for 'path'
 *
 * 'baserel' is the relation to be scanned
 * 'tidrangequals' is the list of TID-checkable range quals
 * 'param_info' is the ParamPathInfo if this is a parameterized path, else NULL
 */
void
cost_tidrangescan(Path *path, PlannerInfo *root,
				  RelOptInfo *baserel, List *tidrangequals,
				  ParamPathInfo *param_info)
{
	Selectivity selectivity;
	double		pages;
	Cost		startup_cost;
	Cost		cpu_run_cost;
	Cost		disk_run_cost;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	QualCost	tid_qual_cost;
	double		ntuples;
	double		nseqpages;
	double		spc_random_page_cost;
	double		spc_seq_page_cost;
	uint64		enable_mask = PGS_TIDSCAN;

	/* Should only be applied to base relations */
	Assert(baserel->relid > 0);
	Assert(baserel->rtekind == RTE_RELATION);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	/* Count how many tuples and pages we expect to scan */
	selectivity = clauselist_selectivity(root, tidrangequals, baserel->relid,
										 JOIN_INNER, NULL);
	pages = ceil(selectivity * baserel->pages);

	if (pages <= 0.0)
		pages = 1.0;

	/*
	 * The first page in a range requires a random seek, but each subsequent
	 * page is just a normal sequential page read. NOTE: it's desirable for
	 * TID Range Scans to cost more than the equivalent Sequential Scans,
	 * because Seq Scans have some performance advantages such as scan
	 * synchronization, and we'd prefer one of them to be picked unless a TID
	 * Range Scan really is better.
	 */
	ntuples = selectivity * baserel->tuples;
	nseqpages = pages - 1.0;

	/*
	 * The TID qual expressions will be computed once, any other baserestrict
	 * quals once per retrieved tuple.
	 */
	cost_qual_eval(&tid_qual_cost, tidrangequals, root);

	/* fetch estimated page cost for tablespace containing table */
	get_tablespace_page_costs(baserel->reltablespace,
							  &spc_random_page_cost,
							  &spc_seq_page_cost);

	/* disk costs; 1 random page and the remainder as seq pages */
	disk_run_cost = spc_random_page_cost + spc_seq_page_cost * nseqpages;

	/* Add scanning CPU costs */
	get_restriction_qual_cost(root, baserel, param_info, &qpqual_cost);

	/*
	 * XXX currently we assume TID quals are a subset of qpquals at this
	 * point; they will be removed (if possible) when we create the plan, so
	 * we subtract their cost from the total qpqual cost.  (If the TID quals
	 * can't be removed, this is a mistake and we're going to underestimate
	 * the CPU cost a bit.)
	 */
	startup_cost = qpqual_cost.startup + tid_qual_cost.per_tuple;
	cpu_per_tuple = cpu_tuple_cost + qpqual_cost.per_tuple -
		tid_qual_cost.per_tuple;
	cpu_run_cost = cpu_per_tuple * ntuples;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->pathtarget->cost.startup;
	cpu_run_cost += path->pathtarget->cost.per_tuple * path->rows;

	/* Adjust costing for parallelism, if used. */
	if (path->parallel_workers > 0)
	{
		double		parallel_divisor = get_parallel_divisor(path);

		/* The CPU cost is divided among all the workers. */
		cpu_run_cost /= parallel_divisor;

		/*
		 * In the case of a parallel plan, the row count needs to represent
		 * the number of tuples processed per worker.
		 */
		path->rows = clamp_row_est(path->rows / parallel_divisor);
	}

	/*
	 * We should not generate this path type when PGS_TIDSCAN is unset, but we
	 * might need to disable this path due to PGS_CONSIDER_NONPARTIAL.
	 */
	Assert((baserel->pgs_mask & PGS_TIDSCAN) != 0);
	if (path->parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;
	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) != enable_mask ? 1 : 0;
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + cpu_run_cost + disk_run_cost;
}

/*
 * cost_subqueryscan
 *	  Determines and returns the cost of scanning a subquery RTE.
 *
 * 'baserel' is the relation to be scanned
 * 'param_info' is the ParamPathInfo if this is a parameterized path, else NULL
 * 'trivial_pathtarget' is true if the pathtarget is believed to be trivial.
 */
void
cost_subqueryscan(SubqueryScanPath *path, PlannerInfo *root,
				  RelOptInfo *baserel, ParamPathInfo *param_info,
				  bool trivial_pathtarget)
{
	Cost		startup_cost;
	Cost		run_cost;
	List	   *qpquals;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	uint64		enable_mask = 0;

	/* Should only be applied to base relations that are subqueries */
	Assert(baserel->relid > 0);
	Assert(baserel->rtekind == RTE_SUBQUERY);

	/*
	 * We compute the rowcount estimate as the subplan's estimate times the
	 * selectivity of relevant restriction clauses.  In simple cases this will
	 * come out the same as baserel->rows; but when dealing with parallelized
	 * paths we must do it like this to get the right answer.
	 */
	if (param_info)
		qpquals = list_concat_copy(param_info->ppi_clauses,
								   baserel->baserestrictinfo);
	else
		qpquals = baserel->baserestrictinfo;

	path->path.rows = clamp_row_est(path->subpath->rows *
									clauselist_selectivity(root,
														   qpquals,
														   0,
														   JOIN_INNER,
														   NULL));

	/*
	 * Cost of path is cost of evaluating the subplan, plus cost of evaluating
	 * any restriction clauses and tlist that will be attached to the
	 * SubqueryScan node, plus cpu_tuple_cost to account for selection and
	 * projection overhead.
	 */
	if (path->path.parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;
	path->path.disabled_nodes = path->subpath->disabled_nodes
		+ (((baserel->pgs_mask & enable_mask) != enable_mask) ? 1 : 0);
	path->path.startup_cost = path->subpath->startup_cost;
	path->path.total_cost = path->subpath->total_cost;

	/*
	 * However, if there are no relevant restriction clauses and the
	 * pathtarget is trivial, then we expect that setrefs.c will optimize away
	 * the SubqueryScan plan node altogether, so we should just make its cost
	 * and rowcount equal to the input path's.
	 *
	 * Note: there are some edge cases where createplan.c will apply a
	 * different targetlist to the SubqueryScan node, thus falsifying our
	 * current estimate of whether the target is trivial, and making the cost
	 * estimate (though not the rowcount) wrong.  It does not seem worth the
	 * extra complication to try to account for that exactly, especially since
	 * that behavior falsifies other cost estimates as well.
	 */
	if (qpquals == NIL && trivial_pathtarget)
		return;

	get_restriction_qual_cost(root, baserel, param_info, &qpqual_cost);

	startup_cost = qpqual_cost.startup;
	cpu_per_tuple = cpu_tuple_cost + qpqual_cost.per_tuple;
	run_cost = cpu_per_tuple * path->subpath->rows;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->path.pathtarget->cost.startup;
	run_cost += path->path.pathtarget->cost.per_tuple * path->path.rows;

	path->path.startup_cost += startup_cost;
	path->path.total_cost += startup_cost + run_cost;
}

/*
 * cost_functionscan
 *	  Determines and returns the cost of scanning a function RTE.
 *
 * 'baserel' is the relation to be scanned
 * 'param_info' is the ParamPathInfo if this is a parameterized path, else NULL
 */
void
cost_functionscan(Path *path, PlannerInfo *root,
				  RelOptInfo *baserel, ParamPathInfo *param_info)
{
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	RangeTblEntry *rte;
	QualCost	exprcost;
	uint64		enable_mask = 0;

	/* Should only be applied to base relations that are functions */
	Assert(baserel->relid > 0);
	rte = planner_rt_fetch(baserel->relid, root);
	Assert(rte->rtekind == RTE_FUNCTION);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	/*
	 * Estimate costs of executing the function expression(s).
	 *
	 * Currently, nodeFunctionscan.c always executes the functions to
	 * completion before returning any rows, and caches the results in a
	 * tuplestore.  So the function eval cost is all startup cost, and per-row
	 * costs are minimal.
	 *
	 * XXX in principle we ought to charge tuplestore spill costs if the
	 * number of rows is large.  However, given how phony our rowcount
	 * estimates for functions tend to be, there's not a lot of point in that
	 * refinement right now.
	 */
	cost_qual_eval_node(&exprcost, (Node *) rte->functions, root);

	startup_cost += exprcost.startup + exprcost.per_tuple;

	/* Add scanning CPU costs */
	get_restriction_qual_cost(root, baserel, param_info, &qpqual_cost);

	startup_cost += qpqual_cost.startup;
	cpu_per_tuple = cpu_tuple_cost + qpqual_cost.per_tuple;
	run_cost += cpu_per_tuple * baserel->tuples;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->pathtarget->cost.startup;
	run_cost += path->pathtarget->cost.per_tuple * path->rows;

	if (path->parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;
	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) != enable_mask ? 1 : 0;
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * cost_tablefuncscan
 *	  Determines and returns the cost of scanning a table function.
 *
 * 'baserel' is the relation to be scanned
 * 'param_info' is the ParamPathInfo if this is a parameterized path, else NULL
 */
void
cost_tablefuncscan(Path *path, PlannerInfo *root,
				   RelOptInfo *baserel, ParamPathInfo *param_info)
{
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	RangeTblEntry *rte;
	QualCost	exprcost;
	uint64		enable_mask = 0;

	/* Should only be applied to base relations that are functions */
	Assert(baserel->relid > 0);
	rte = planner_rt_fetch(baserel->relid, root);
	Assert(rte->rtekind == RTE_TABLEFUNC);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	/*
	 * Estimate costs of executing the table func expression(s).
	 *
	 * XXX in principle we ought to charge tuplestore spill costs if the
	 * number of rows is large.  However, given how phony our rowcount
	 * estimates for tablefuncs tend to be, there's not a lot of point in that
	 * refinement right now.
	 */
	cost_qual_eval_node(&exprcost, (Node *) rte->tablefunc, root);

	startup_cost += exprcost.startup + exprcost.per_tuple;

	/* Add scanning CPU costs */
	get_restriction_qual_cost(root, baserel, param_info, &qpqual_cost);

	startup_cost += qpqual_cost.startup;
	cpu_per_tuple = cpu_tuple_cost + qpqual_cost.per_tuple;
	run_cost += cpu_per_tuple * baserel->tuples;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->pathtarget->cost.startup;
	run_cost += path->pathtarget->cost.per_tuple * path->rows;

	if (path->parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;
	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) != enable_mask ? 1 : 0;
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * cost_valuesscan
 *	  Determines and returns the cost of scanning a VALUES RTE.
 *
 * 'baserel' is the relation to be scanned
 * 'param_info' is the ParamPathInfo if this is a parameterized path, else NULL
 */
void
cost_valuesscan(Path *path, PlannerInfo *root,
				RelOptInfo *baserel, ParamPathInfo *param_info)
{
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	uint64		enable_mask = 0;

	/* Should only be applied to base relations that are values lists */
	Assert(baserel->relid > 0);
	Assert(baserel->rtekind == RTE_VALUES);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	/*
	 * For now, estimate list evaluation cost at one operator eval per list
	 * (probably pretty bogus, but is it worth being smarter?)
	 */
	cpu_per_tuple = cpu_operator_cost;

	/* Add scanning CPU costs */
	get_restriction_qual_cost(root, baserel, param_info, &qpqual_cost);

	startup_cost += qpqual_cost.startup;
	cpu_per_tuple += cpu_tuple_cost + qpqual_cost.per_tuple;
	run_cost += cpu_per_tuple * baserel->tuples;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->pathtarget->cost.startup;
	run_cost += path->pathtarget->cost.per_tuple * path->rows;

	if (path->parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;
	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) != enable_mask ? 1 : 0;
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * cost_ctescan
 *	  Determines and returns the cost of scanning a CTE RTE.
 *
 * Note: this is used for both self-reference and regular CTEs; the
 * possible cost differences are below the threshold of what we could
 * estimate accurately anyway.  Note that the costs of evaluating the
 * referenced CTE query are added into the final plan as initplan costs,
 * and should NOT be counted here.
 */
void
cost_ctescan(Path *path, PlannerInfo *root,
			 RelOptInfo *baserel, ParamPathInfo *param_info)
{
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	uint64		enable_mask = 0;

	/* Should only be applied to base relations that are CTEs */
	Assert(baserel->relid > 0);
	Assert(baserel->rtekind == RTE_CTE);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	/* Charge one CPU tuple cost per row for tuplestore manipulation */
	cpu_per_tuple = cpu_tuple_cost;

	/* Add scanning CPU costs */
	get_restriction_qual_cost(root, baserel, param_info, &qpqual_cost);

	startup_cost += qpqual_cost.startup;
	cpu_per_tuple += cpu_tuple_cost + qpqual_cost.per_tuple;
	run_cost += cpu_per_tuple * baserel->tuples;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->pathtarget->cost.startup;
	run_cost += path->pathtarget->cost.per_tuple * path->rows;

	if (path->parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;
	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) != enable_mask ? 1 : 0;
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * cost_namedtuplestorescan
 *	  Determines and returns the cost of scanning a named tuplestore.
 */
void
cost_namedtuplestorescan(Path *path, PlannerInfo *root,
						 RelOptInfo *baserel, ParamPathInfo *param_info)
{
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	uint64		enable_mask = 0;

	/* Should only be applied to base relations that are Tuplestores */
	Assert(baserel->relid > 0);
	Assert(baserel->rtekind == RTE_NAMEDTUPLESTORE);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	/* Charge one CPU tuple cost per row for tuplestore manipulation */
	cpu_per_tuple = cpu_tuple_cost;

	/* Add scanning CPU costs */
	get_restriction_qual_cost(root, baserel, param_info, &qpqual_cost);

	startup_cost += qpqual_cost.startup;
	cpu_per_tuple += cpu_tuple_cost + qpqual_cost.per_tuple;
	run_cost += cpu_per_tuple * baserel->tuples;

	if (path->parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;
	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) != enable_mask ? 1 : 0;
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * cost_resultscan
 *	  Determines and returns the cost of scanning an RTE_RESULT relation.
 */
void
cost_resultscan(Path *path, PlannerInfo *root,
				RelOptInfo *baserel, ParamPathInfo *param_info)
{
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	QualCost	qpqual_cost;
	Cost		cpu_per_tuple;
	uint64		enable_mask = 0;

	/* Should only be applied to RTE_RESULT base relations */
	Assert(baserel->relid > 0);
	Assert(baserel->rtekind == RTE_RESULT);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	/* We charge qual cost plus cpu_tuple_cost */
	get_restriction_qual_cost(root, baserel, param_info, &qpqual_cost);

	startup_cost += qpqual_cost.startup;
	cpu_per_tuple = cpu_tuple_cost + qpqual_cost.per_tuple;
	run_cost += cpu_per_tuple * baserel->tuples;

	if (path->parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;
	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) != enable_mask ? 1 : 0;
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * cost_recursive_union
 *	  Determines and returns the cost of performing a recursive union,
 *	  and also the estimated output size.
 *
 * We are given Paths for the nonrecursive and recursive terms.
 */
void
cost_recursive_union(Path *runion, Path *nrterm, Path *rterm)
{
	Cost		startup_cost;
	Cost		total_cost;
	double		total_rows;
	uint64		enable_mask = 0;

	/* We probably have decent estimates for the non-recursive term */
	startup_cost = nrterm->startup_cost;
	total_cost = nrterm->total_cost;
	total_rows = nrterm->rows;

	/*
	 * We arbitrarily assume that about 10 recursive iterations will be
	 * needed, and that we've managed to get a good fix on the cost and output
	 * size of each one of them.  These are mighty shaky assumptions but it's
	 * hard to see how to do better.
	 */
	total_cost += 10 * rterm->total_cost;
	total_rows += 10 * rterm->rows;

	/*
	 * Also charge cpu_tuple_cost per row to account for the costs of
	 * manipulating the tuplestores.  (We don't worry about possible
	 * spill-to-disk costs.)
	 */
	total_cost += cpu_tuple_cost * total_rows;

	if (runion->parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;
	runion->disabled_nodes =
		(runion->parent->pgs_mask & enable_mask) != enable_mask ? 1 : 0;
	runion->startup_cost = startup_cost;
	runion->total_cost = total_cost;
	runion->rows = total_rows;
	runion->pathtarget->width = Max(nrterm->pathtarget->width,
									rterm->pathtarget->width);
}

/*
 * cost_tuplesort
 *	  Determines and returns the cost of sorting a relation using tuplesort,
 *    not including the cost of reading the input data.
 *
 * If the total volume of data to sort is less than sort_mem, we will do
 * an in-memory sort, which requires no I/O and about t*log2(t) tuple
 * comparisons for t tuples.
 *
 * If the total volume exceeds sort_mem, we switch to a tape-style merge
 * algorithm.  There will still be about t*log2(t) tuple comparisons in
 * total, but we will also need to write and read each tuple once per
 * merge pass.  We expect about ceil(logM(r)) merge passes where r is the
 * number of initial runs formed and M is the merge order used by tuplesort.c.
 * Since the average initial run should be about sort_mem, we have
 *		disk traffic = 2 * relsize * ceil(logM(p / sort_mem))
 *		cpu = comparison_cost * t * log2(t)
 *
 * If the sort is bounded (i.e., only the first k result tuples are needed)
 * and k tuples can fit into sort_mem, we use a heap method that keeps only
 * k tuples in the heap; this will require about t*log2(k) tuple comparisons.
 *
 * The disk traffic is assumed to be 3/4ths sequential and 1/4th random
 * accesses (XXX can't we refine that guess?)
 *
 * By default, we charge two operator evals per tuple comparison, which should
 * be in the right ballpark in most cases.  The caller can tweak this by
 * specifying nonzero comparison_cost; typically that's used for any extra
 * work that has to be done to prepare the inputs to the comparison operators.
 *
 * 'tuples' is the number of tuples in the relation
 * 'width' is the average tuple width in bytes
 * 'comparison_cost' is the extra cost per comparison, if any
 * 'sort_mem' is the number of kilobytes of work memory allowed for the sort
 * 'limit_tuples' is the bound on the number of output tuples; -1 if no bound
 */
static void
cost_tuplesort(Cost *startup_cost, Cost *run_cost,
			   double tuples, int width,
			   Cost comparison_cost, int sort_mem,
			   double limit_tuples)
{
	double		input_bytes = relation_byte_size(tuples, width);
	double		output_bytes;
	double		output_tuples;
	int64		sort_mem_bytes = sort_mem * (int64) 1024;

	/*
	 * We want to be sure the cost of a sort is never estimated as zero, even
	 * if passed-in tuple count is zero.  Besides, mustn't do log(0)...
	 */
	if (tuples < 2.0)
		tuples = 2.0;

	/* Include the default cost-per-comparison */
	comparison_cost += 2.0 * cpu_operator_cost;

	/* Do we have a useful LIMIT? */
	if (limit_tuples > 0 && limit_tuples < tuples)
	{
		output_tuples = limit_tuples;
		output_bytes = relation_byte_size(output_tuples, width);
	}
	else
	{
		output_tuples = tuples;
		output_bytes = input_bytes;
	}

	if (output_bytes > sort_mem_bytes)
	{
		/*
		 * We'll have to use a disk-based sort of all the tuples
		 */
		double		npages = ceil(input_bytes / BLCKSZ);
		double		nruns = input_bytes / sort_mem_bytes;
		double		mergeorder = tuplesort_merge_order(sort_mem_bytes);
		double		log_runs;
		double		npageaccesses;

		/*
		 * CPU costs
		 *
		 * Assume about N log2 N comparisons
		 */
		*startup_cost = comparison_cost * tuples * LOG2(tuples);

		/* Disk costs */

		/* Compute logM(r) as log(r) / log(M) */
		if (nruns > mergeorder)
			log_runs = ceil(log(nruns) / log(mergeorder));
		else
			log_runs = 1.0;
		npageaccesses = 2.0 * npages * log_runs;
		/* Assume 3/4ths of accesses are sequential, 1/4th are not */
		*startup_cost += npageaccesses *
			(seq_page_cost * 0.75 + random_page_cost * 0.25);
	}
	else if (tuples > 2 * output_tuples || input_bytes > sort_mem_bytes)
	{
		/*
		 * We'll use a bounded heap-sort keeping just K tuples in memory, for
		 * a total number of tuple comparisons of N log2 K; but the constant
		 * factor is a bit higher than for quicksort.  Tweak it so that the
		 * cost curve is continuous at the crossover point.
		 */
		*startup_cost = comparison_cost * tuples * LOG2(2.0 * output_tuples);
	}
	else
	{
		/* We'll use plain quicksort on all the input tuples */
		*startup_cost = comparison_cost * tuples * LOG2(tuples);
	}

	/*
	 * Also charge a small amount (arbitrarily set equal to operator cost) per
	 * extracted tuple.  We don't charge cpu_tuple_cost because a Sort node
	 * doesn't do qual-checking or projection, so it has less overhead than
	 * most plan nodes.  Note it's correct to use tuples not output_tuples
	 * here --- the upper LIMIT will pro-rate the run cost so we'd be double
	 * counting the LIMIT otherwise.
	 */
	*run_cost = cpu_operator_cost * tuples;
}

/*
 * cost_incremental_sort
 * 	Determines and returns the cost of sorting a relation incrementally, when
 *  the input path is presorted by a prefix of the pathkeys.
 *
 * 'presorted_keys' is the number of leading pathkeys by which the input path
 * is sorted.
 *
 * We estimate the number of groups into which the relation is divided by the
 * leading pathkeys, and then calculate the cost of sorting a single group
 * with tuplesort using cost_tuplesort().
 */
void
cost_incremental_sort(Path *path,
					  PlannerInfo *root, List *pathkeys, int presorted_keys,
					  int input_disabled_nodes,
					  Cost input_startup_cost, Cost input_total_cost,
					  double input_tuples, int width, Cost comparison_cost, int sort_mem,
					  double limit_tuples)
{
	Cost		startup_cost,
				run_cost,
				input_run_cost = input_total_cost - input_startup_cost;
	double		group_tuples,
				input_groups;
	Cost		group_startup_cost,
				group_run_cost,
				group_input_run_cost;
	List	   *presortedExprs = NIL;
	ListCell   *l;
	bool		unknown_varno = false;

	Assert(presorted_keys > 0 && presorted_keys < list_length(pathkeys));

	/*
	 * We want to be sure the cost of a sort is never estimated as zero, even
	 * if passed-in tuple count is zero.  Besides, mustn't do log(0)...
	 */
	if (input_tuples < 2.0)
		input_tuples = 2.0;

	/* Default estimate of number of groups, capped to one group per row. */
	input_groups = Min(input_tuples, DEFAULT_NUM_DISTINCT);

	/*
	 * Extract presorted keys as list of expressions.
	 *
	 * We need to be careful about Vars containing "varno 0" which might have
	 * been introduced by generate_append_tlist, which would confuse
	 * estimate_num_groups (in fact it'd fail for such expressions). See
	 * recurse_set_operations which has to deal with the same issue.
	 *
	 * Unlike recurse_set_operations we can't access the original target list
	 * here, and even if we could it's not very clear how useful would that be
	 * for a set operation combining multiple tables. So we simply detect if
	 * there are any expressions with "varno 0" and use the default
	 * DEFAULT_NUM_DISTINCT in that case.
	 *
	 * We might also use either 1.0 (a single group) or input_tuples (each row
	 * being a separate group), pretty much the worst and best case for
	 * incremental sort. But those are extreme cases and using something in
	 * between seems reasonable. Furthermore, generate_append_tlist is used
	 * for set operations, which are likely to produce mostly unique output
	 * anyway - from that standpoint the DEFAULT_NUM_DISTINCT is defensive
	 * while maintaining lower startup cost.
	 */
	foreach(l, pathkeys)
	{
		PathKey    *key = (PathKey *) lfirst(l);
		EquivalenceMember *member = (EquivalenceMember *)
			linitial(key->pk_eclass->ec_members);

		/*
		 * Check if the expression contains Var with "varno 0" so that we
		 * don't call estimate_num_groups in that case.
		 */
		if (bms_is_member(0, pull_varnos(root, (Node *) member->em_expr)))
		{
			unknown_varno = true;
			break;
		}

		/* expression not containing any Vars with "varno 0" */
		presortedExprs = lappend(presortedExprs, member->em_expr);

		if (foreach_current_index(l) + 1 >= presorted_keys)
			break;
	}

	/* Estimate the number of groups with equal presorted keys. */
	if (!unknown_varno)
		input_groups = estimate_num_groups(root, presortedExprs, input_tuples,
										   NULL, NULL);

	group_tuples = input_tuples / input_groups;
	group_input_run_cost = input_run_cost / input_groups;

	/*
	 * Estimate the average cost of sorting of one group where presorted keys
	 * are equal.
	 */
	cost_tuplesort(&group_startup_cost, &group_run_cost,
				   group_tuples, width, comparison_cost, sort_mem,
				   limit_tuples);

	/*
	 * Startup cost of incremental sort is the startup cost of its first group
	 * plus the cost of its input.
	 */
	startup_cost = group_startup_cost + input_startup_cost +
		group_input_run_cost;

	/*
	 * After we started producing tuples from the first group, the cost of
	 * producing all the tuples is given by the cost to finish processing this
	 * group, plus the total cost to process the remaining groups, plus the
	 * remaining cost of input.
	 */
	run_cost = group_run_cost + (group_run_cost + group_startup_cost) *
		(input_groups - 1) + group_input_run_cost * (input_groups - 1);

	/*
	 * Incremental sort adds some overhead by itself. Firstly, it has to
	 * detect the sort groups. This is roughly equal to one extra copy and
	 * comparison per tuple.
	 */
	run_cost += (cpu_tuple_cost + comparison_cost) * input_tuples;

	/*
	 * Additionally, we charge double cpu_tuple_cost for each input group to
	 * account for the tuplesort_reset that's performed after each group.
	 */
	run_cost += 2.0 * cpu_tuple_cost * input_groups;

	path->rows = input_tuples;

	/*
	 * We should not generate these paths when enable_incremental_sort=false.
	 * We can ignore PGS_CONSIDER_NONPARTIAL here, because if it's relevant,
	 * it will have already affected the input path.
	 */
	Assert(enable_incremental_sort);
	path->disabled_nodes = input_disabled_nodes;

	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * cost_sort
 *	  Determines and returns the cost of sorting a relation, including
 *	  the cost of reading the input data.
 *
 * NOTE: some callers currently pass NIL for pathkeys because they
 * can't conveniently supply the sort keys.  Since this routine doesn't
 * currently do anything with pathkeys anyway, that doesn't matter...
 * but if it ever does, it should react gracefully to lack of key data.
 * (Actually, the thing we'd most likely be interested in is just the number
 * of sort keys, which all callers *could* supply.)
 */
void
cost_sort(Path *path, PlannerInfo *root,
		  List *pathkeys, int input_disabled_nodes,
		  Cost input_cost, double tuples, int width,
		  Cost comparison_cost, int sort_mem,
		  double limit_tuples)

{
	Cost		startup_cost;
	Cost		run_cost;

	cost_tuplesort(&startup_cost, &run_cost,
				   tuples, width,
				   comparison_cost, sort_mem,
				   limit_tuples);

	startup_cost += input_cost;

	/*
	 * We can ignore PGS_CONSIDER_NONPARTIAL here, because if it's relevant,
	 * it will have already affected the input path.
	 */
	path->rows = tuples;
	path->disabled_nodes = input_disabled_nodes + (enable_sort ? 0 : 1);
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * append_nonpartial_cost
 *	  Estimate the cost of the non-partial paths in a Parallel Append.
 *	  The non-partial paths are assumed to be the first "numpaths" paths
 *	  from the subpaths list, and to be in order of decreasing cost.
 */
static Cost
append_nonpartial_cost(List *subpaths, int numpaths, int parallel_workers)
{
	Cost	   *costarr;
	int			arrlen;
	ListCell   *l;
	ListCell   *cell;
	int			path_index;
	int			min_index;
	int			max_index;

	if (numpaths == 0)
		return 0;

	/*
	 * Array length is number of workers or number of relevant paths,
	 * whichever is less.
	 */
	arrlen = Min(parallel_workers, numpaths);
	costarr = palloc_array(Cost, arrlen);

	/* The first few paths will each be claimed by a different worker. */
	path_index = 0;
	foreach(cell, subpaths)
	{
		Path	   *subpath = (Path *) lfirst(cell);

		if (path_index == arrlen)
			break;
		costarr[path_index++] = subpath->total_cost;
	}

	/*
	 * Since subpaths are sorted by decreasing cost, the last one will have
	 * the minimum cost.
	 */
	min_index = arrlen - 1;

	/*
	 * For each of the remaining subpaths, add its cost to the array element
	 * with minimum cost.
	 */
	for_each_cell(l, subpaths, cell)
	{
		Path	   *subpath = (Path *) lfirst(l);

		/* Consider only the non-partial paths */
		if (path_index++ == numpaths)
			break;

		costarr[min_index] += subpath->total_cost;

		/* Update the new min cost array index */
		min_index = 0;
		for (int i = 0; i < arrlen; i++)
		{
			if (costarr[i] < costarr[min_index])
				min_index = i;
		}
	}

	/* Return the highest cost from the array */
	max_index = 0;
	for (int i = 0; i < arrlen; i++)
	{
		if (costarr[i] > costarr[max_index])
			max_index = i;
	}

	return costarr[max_index];
}

/*
 * cost_append
 *	  Determines and returns the cost of an Append node.
 */
void
cost_append(AppendPath *apath, PlannerInfo *root)
{
	RelOptInfo *rel = apath->path.parent;
	ListCell   *l;
	uint64		enable_mask = PGS_APPEND;

	if (apath->path.parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;

	apath->path.disabled_nodes =
		(rel->pgs_mask & enable_mask) == enable_mask ? 0 : 1;
	apath->path.startup_cost = 0;
	apath->path.total_cost = 0;
	apath->path.rows = 0;

	if (apath->subpaths == NIL)
		return;

	if (!apath->path.parallel_aware)
	{
		List	   *pathkeys = apath->path.pathkeys;

		if (pathkeys == NIL)
		{
			Path	   *firstsubpath = (Path *) linitial(apath->subpaths);

			/*
			 * For an unordered, non-parallel-aware Append we take the startup
			 * cost as the startup cost of the first subpath.
			 */
			apath->path.startup_cost = firstsubpath->startup_cost;

			/*
			 * Compute rows, number of disabled nodes, and total cost as sums
			 * of underlying subplan values.
			 */
			foreach(l, apath->subpaths)
			{
				Path	   *subpath = (Path *) lfirst(l);

				apath->path.rows += subpath->rows;
				apath->path.disabled_nodes += subpath->disabled_nodes;
				apath->path.total_cost += subpath->total_cost;
			}
		}
		else
		{
			/*
			 * For an ordered, non-parallel-aware Append we take the startup
			 * cost as the sum of the subpath startup costs.  This ensures
			 * that we don't underestimate the startup cost when a query's
			 * LIMIT is such that several of the children have to be run to
			 * satisfy it.  This might be overkill --- another plausible hack
			 * would be to take the Append's startup cost as the maximum of
			 * the child startup costs.  But we don't want to risk believing
			 * that an ORDER BY LIMIT query can be satisfied at small cost
			 * when the first child has small startup cost but later ones
			 * don't.  (If we had the ability to deal with nonlinear cost
			 * interpolation for partial retrievals, we would not need to be
			 * so conservative about this.)
			 *
			 * This case is also different from the above in that we have to
			 * account for possibly injecting sorts into subpaths that aren't
			 * natively ordered.
			 */
			foreach(l, apath->subpaths)
			{
				Path	   *subpath = (Path *) lfirst(l);
				int			presorted_keys;
				Path		sort_path;	/* dummy for result of
										 * cost_sort/cost_incremental_sort */

				if (!pathkeys_count_contained_in(pathkeys, subpath->pathkeys,
												 &presorted_keys))
				{
					/*
					 * We'll need to insert a Sort node, so include costs for
					 * that.  We choose to use incremental sort if it is
					 * enabled and there are presorted keys; otherwise we use
					 * full sort.
					 *
					 * We can use the parent's LIMIT if any, since we
					 * certainly won't pull more than that many tuples from
					 * any child.
					 */
					if (enable_incremental_sort && presorted_keys > 0)
					{
						cost_incremental_sort(&sort_path,
											  root,
											  pathkeys,
											  presorted_keys,
											  subpath->disabled_nodes,
											  subpath->startup_cost,
											  subpath->total_cost,
											  subpath->rows,
											  subpath->pathtarget->width,
											  0.0,
											  work_mem,
											  apath->limit_tuples);
					}
					else
					{
						cost_sort(&sort_path,
								  root,
								  pathkeys,
								  subpath->disabled_nodes,
								  subpath->total_cost,
								  subpath->rows,
								  subpath->pathtarget->width,
								  0.0,
								  work_mem,
								  apath->limit_tuples);
					}

					subpath = &sort_path;
				}

				apath->path.rows += subpath->rows;
				apath->path.disabled_nodes += subpath->disabled_nodes;
				apath->path.startup_cost += subpath->startup_cost;
				apath->path.total_cost += subpath->total_cost;
			}
		}
	}
	else						/* parallel-aware */
	{
		int			i = 0;
		double		parallel_divisor = get_parallel_divisor(&apath->path);

		/* Parallel-aware Append never produces ordered output. */
		Assert(apath->path.pathkeys == NIL);

		/* Calculate startup cost. */
		foreach(l, apath->subpaths)
		{
			Path	   *subpath = (Path *) lfirst(l);

			/*
			 * Append will start returning tuples when the child node having
			 * lowest startup cost is done setting up. We consider only the
			 * first few subplans that immediately get a worker assigned.
			 */
			if (i == 0)
				apath->path.startup_cost = subpath->startup_cost;
			else if (i < apath->path.parallel_workers)
				apath->path.startup_cost = Min(apath->path.startup_cost,
											   subpath->startup_cost);

			/*
			 * Apply parallel divisor to subpaths.  Scale the number of rows
			 * for each partial subpath based on the ratio of the parallel
			 * divisor originally used for the subpath to the one we adopted.
			 * Also add the cost of partial paths to the total cost, but
			 * ignore non-partial paths for now.
			 */
			if (i < apath->first_partial_path)
				apath->path.rows += subpath->rows / parallel_divisor;
			else
			{
				double		subpath_parallel_divisor;

				subpath_parallel_divisor = get_parallel_divisor(subpath);
				apath->path.rows += subpath->rows * (subpath_parallel_divisor /
													 parallel_divisor);
				apath->path.total_cost += subpath->total_cost;
			}

			apath->path.disabled_nodes += subpath->disabled_nodes;
			apath->path.rows = clamp_row_est(apath->path.rows);

			i++;
		}

		/* Add cost for non-partial subpaths. */
		apath->path.total_cost +=
			append_nonpartial_cost(apath->subpaths,
								   apath->first_partial_path,
								   apath->path.parallel_workers);
	}

	/*
	 * Although Append does not do any selection or projection, it's not free;
	 * add a small per-tuple overhead.
	 */
	apath->path.total_cost +=
		cpu_tuple_cost * APPEND_CPU_COST_MULTIPLIER * apath->path.rows;
}

/*
 * cost_merge_append
 *	  Determines and returns the cost of a MergeAppend node.
 *
 * MergeAppend merges several pre-sorted input streams, using a heap that
 * at any given instant holds the next tuple from each stream.  If there
 * are N streams, we need about N*log2(N) tuple comparisons to construct
 * the heap at startup, and then for each output tuple, about log2(N)
 * comparisons to replace the top entry.
 *
 * (The effective value of N will drop once some of the input streams are
 * exhausted, but it seems unlikely to be worth trying to account for that.)
 *
 * The heap is never spilled to disk, since we assume N is not very large.
 * So this is much simpler than cost_sort.
 *
 * As in cost_sort, we charge two operator evals per tuple comparison.
 *
 * 'pathkeys' is a list of sort keys
 * 'n_streams' is the number of input streams
 * 'input_disabled_nodes' is the sum of the input streams' disabled node counts
 * 'input_startup_cost' is the sum of the input streams' startup costs
 * 'input_total_cost' is the sum of the input streams' total costs
 * 'tuples' is the number of tuples in all the streams
 */
void
cost_merge_append(Path *path, PlannerInfo *root,
				  List *pathkeys, int n_streams,
				  int input_disabled_nodes,
				  Cost input_startup_cost, Cost input_total_cost,
				  double tuples)
{
	RelOptInfo *rel = path->parent;
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	Cost		comparison_cost;
	double		N;
	double		logN;
	uint64		enable_mask = PGS_MERGE_APPEND;

	if (path->parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;

	/*
	 * Avoid log(0)...
	 */
	N = (n_streams < 2) ? 2.0 : (double) n_streams;
	logN = LOG2(N);

	/* Assumed cost per tuple comparison */
	comparison_cost = 2.0 * cpu_operator_cost;

	/* Heap creation cost */
	startup_cost += comparison_cost * N * logN;

	/* Per-tuple heap maintenance cost */
	run_cost += tuples * comparison_cost * logN;

	/*
	 * Although MergeAppend does not do any selection or projection, it's not
	 * free; add a small per-tuple overhead.
	 */
	run_cost += cpu_tuple_cost * APPEND_CPU_COST_MULTIPLIER * tuples;

	path->disabled_nodes =
		(rel->pgs_mask & enable_mask) == enable_mask ? 0 : 1;
	path->disabled_nodes += input_disabled_nodes;
	path->startup_cost = startup_cost + input_startup_cost;
	path->total_cost = startup_cost + run_cost + input_total_cost;
}

/*
 * cost_material
 *	  Determines and returns the cost of materializing a relation, including
 *	  the cost of reading the input data.
 *
 * If the total volume of data to materialize exceeds work_mem, we will need
 * to write it to disk, so the cost is much higher in that case.
 *
 * Note that here we are estimating the costs for the first scan of the
 * relation, so the materialization is all overhead --- any savings will
 * occur only on rescan, which is estimated in cost_rescan.
 */
void
cost_material(Path *path,
			  bool enabled, int input_disabled_nodes,
			  Cost input_startup_cost, Cost input_total_cost,
			  double tuples, int width)
{
	Cost		startup_cost = input_startup_cost;
	Cost		run_cost = input_total_cost - input_startup_cost;
	double		nbytes = relation_byte_size(tuples, width);
	double		work_mem_bytes = work_mem * (Size) 1024;

	path->rows = tuples;

	/*
	 * Whether spilling or not, charge 2x cpu_operator_cost per tuple to
	 * reflect bookkeeping overhead.  (This rate must be more than what
	 * cost_rescan charges for materialize, ie, cpu_operator_cost per tuple;
	 * if it is exactly the same then there will be a cost tie between
	 * nestloop with A outer, materialized B inner and nestloop with B outer,
	 * materialized A inner.  The extra cost ensures we'll prefer
	 * materializing the smaller rel.)	Note that this is normally a good deal
	 * less than cpu_tuple_cost; which is OK because a Material plan node
	 * doesn't do qual-checking or projection, so it's got less overhead than
	 * most plan nodes.
	 */
	run_cost += 2 * cpu_operator_cost * tuples;

	/*
	 * If we will spill to disk, charge at the rate of seq_page_cost per page.
	 * This cost is assumed to be evenly spread through the plan run phase,
	 * which isn't exactly accurate but our cost model doesn't allow for
	 * nonuniform costs within the run phase.
	 */
	if (nbytes > work_mem_bytes)
	{
		double		npages = ceil(nbytes / BLCKSZ);

		run_cost += seq_page_cost * npages;
	}

	path->disabled_nodes = input_disabled_nodes + (enabled ? 0 : 1);
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * cost_memoize_rescan
 *	  Determines the estimated cost of rescanning a Memoize node.
 *
 * In order to estimate this, we must gain knowledge of how often we expect to
 * be called and how many distinct sets of parameters we are likely to be
 * called with. If we expect a good cache hit ratio, then we can set our
 * costs to account for that hit ratio, plus a little bit of cost for the
 * caching itself.  Caching will not work out well if we expect to be called
 * with too many distinct parameter values.  The worst-case here is that we
 * never see any parameter value twice, in which case we'd never get a cache
 * hit and caching would be a complete waste of effort.
 */
static void
cost_memoize_rescan(PlannerInfo *root, MemoizePath *mpath,
					Cost *rescan_startup_cost, Cost *rescan_total_cost)
{
	EstimationInfo estinfo;
	ListCell   *lc;
	Cost		input_startup_cost = mpath->subpath->startup_cost;
	Cost		input_total_cost = mpath->subpath->total_cost;
	double		tuples = mpath->subpath->rows;
	Cardinality est_calls = mpath->est_calls;
	int			width = mpath->subpath->pathtarget->width;

	double		hash_mem_bytes;
	double		est_entry_bytes;
	Cardinality est_cache_entries;
	Cardinality ndistinct;
	double		evict_ratio;
	double		hit_ratio;
	Cost		startup_cost;
	Cost		total_cost;

	/* available cache space */
	hash_mem_bytes = get_hash_memory_limit();

	/*
	 * Set the number of bytes each cache entry should consume in the cache.
	 * To provide us with better estimations on how many cache entries we can
	 * store at once, we make a call to the executor here to ask it what
	 * memory overheads there are for a single cache entry.
	 */
	est_entry_bytes = relation_byte_size(tuples, width) +
		ExecEstimateCacheEntryOverheadBytes(tuples);

	/* include the estimated width for the cache keys */
	foreach(lc, mpath->param_exprs)
		est_entry_bytes += get_expr_width(root, (Node *) lfirst(lc));

	/* estimate on the upper limit of cache entries we can hold at once */
	est_cache_entries = floor(hash_mem_bytes / est_entry_bytes);

	/* estimate on the distinct number of parameter values */
	ndistinct = estimate_num_groups(root, mpath->param_exprs, est_calls, NULL,
									&estinfo);

	/*
	 * When the estimation fell back on using a default value, it's a bit too
	 * risky to assume that it's ok to use a Memoize node.  The use of a
	 * default could cause us to use a Memoize node when it's really
	 * inappropriate to do so.  If we see that this has been done, then we'll
	 * assume that every call will have unique parameters, which will almost
	 * certainly mean a MemoizePath will never survive add_path().
	 */
	if ((estinfo.flags & SELFLAG_USED_DEFAULT) != 0)
		ndistinct = est_calls;

	/* Remember the ndistinct estimate for EXPLAIN */
	mpath->est_unique_keys = ndistinct;

	/*
	 * Since we've already estimated the maximum number of entries we can
	 * store at once and know the estimated number of distinct values we'll be
	 * called with, we'll take this opportunity to set the path's est_entries.
	 * This will ultimately determine the hash table size that the executor
	 * will use.  If we leave this at zero, the executor will just choose the
	 * size itself.  Really this is not the right place to do this, but it's
	 * convenient since everything is already calculated.
	 */
	mpath->est_entries = Min(Min(ndistinct, est_cache_entries),
							 PG_UINT32_MAX);

	/*
	 * When the number of distinct parameter values is above the amount we can
	 * store in the cache, then we'll have to evict some entries from the
	 * cache.  This is not free. Here we estimate how often we'll incur the
	 * cost of that eviction.
	 */
	evict_ratio = 1.0 - Min(est_cache_entries, ndistinct) / ndistinct;

	/*
	 * In order to estimate how costly a single scan will be, we need to
	 * attempt to estimate what the cache hit ratio will be.  To do that we
	 * must look at how many scans are estimated in total for this node and
	 * how many of those scans we expect to get a cache hit.
	 */
	hit_ratio = ((est_calls - ndistinct) / est_calls) *
		(est_cache_entries / Max(ndistinct, est_cache_entries));

	/* Remember the hit ratio estimate for EXPLAIN */
	mpath->est_hit_ratio = hit_ratio;

	Assert(hit_ratio >= 0 && hit_ratio <= 1.0);

	/*
	 * Set the total_cost accounting for the expected cache hit ratio.  We
	 * also add on a cpu_operator_cost to account for a cache lookup. This
	 * will happen regardless of whether it's a cache hit or not.
	 */
	total_cost = input_total_cost * (1.0 - hit_ratio) + cpu_operator_cost;

	/* Now adjust the total cost to account for cache evictions */

	/* Charge a cpu_tuple_cost for evicting the actual cache entry */
	total_cost += cpu_tuple_cost * evict_ratio;

	/*
	 * Charge a 10th of cpu_operator_cost to evict every tuple in that entry.
	 * The per-tuple eviction is really just a pfree, so charging a whole
	 * cpu_operator_cost seems a little excessive.
	 */
	total_cost += cpu_operator_cost / 10.0 * evict_ratio * tuples;

	/*
	 * Now adjust for storing things in the cache, since that's not free
	 * either.  Everything must go in the cache.  We don't proportion this
	 * over any ratio, just apply it once for the scan.  We charge a
	 * cpu_tuple_cost for the creation of the cache entry and also a
	 * cpu_operator_cost for each tuple we expect to cache.
	 */
	total_cost += cpu_tuple_cost + cpu_operator_cost * tuples;

	/*
	 * Getting the first row must be also be proportioned according to the
	 * expected cache hit ratio.
	 */
	startup_cost = input_startup_cost * (1.0 - hit_ratio);

	/*
	 * Additionally we charge a cpu_tuple_cost to account for cache lookups,
	 * which we'll do regardless of whether it was a cache hit or not.
	 */
	startup_cost += cpu_tuple_cost;

	*rescan_startup_cost = startup_cost;
	*rescan_total_cost = total_cost;
}

/*
 * cost_agg
 *		Determines and returns the cost of performing an Agg plan node,
 *		including the cost of its input.
 *
 * aggcosts can be NULL when there are no actual aggregate functions (i.e.,
 * we are using a hashed Agg node just to do grouping).
 *
 * Note: when aggstrategy == AGG_SORTED, caller must ensure that input costs
 * are for appropriately-sorted input.
 */
void
cost_agg(Path *path, PlannerInfo *root,
		 AggStrategy aggstrategy, const AggClauseCosts *aggcosts,
		 int numGroupCols, double numGroups,
		 List *quals,
		 int disabled_nodes,
		 Cost input_startup_cost, Cost input_total_cost,
		 double input_tuples, double input_width)
{
	double		output_tuples;
	Cost		startup_cost;
	Cost		total_cost;
	const AggClauseCosts dummy_aggcosts = {0};

	/* Use all-zero per-aggregate costs if NULL is passed */
	if (aggcosts == NULL)
	{
		Assert(aggstrategy == AGG_HASHED);
		aggcosts = &dummy_aggcosts;
	}

	/*
	 * The transCost.per_tuple component of aggcosts should be charged once
	 * per input tuple, corresponding to the costs of evaluating the aggregate
	 * transfns and their input expressions. The finalCost.per_tuple component
	 * is charged once per output tuple, corresponding to the costs of
	 * evaluating the finalfns.  Startup costs are of course charged but once.
	 *
	 * If we are grouping, we charge an additional cpu_operator_cost per
	 * grouping column per input tuple for grouping comparisons.
	 *
	 * We will produce a single output tuple if not grouping, and a tuple per
	 * group otherwise.  We charge cpu_tuple_cost for each output tuple.
	 *
	 * Note: in this cost model, AGG_SORTED and AGG_HASHED have exactly the
	 * same total CPU cost, but AGG_SORTED has lower startup cost.  If the
	 * input path is already sorted appropriately, AGG_SORTED should be
	 * preferred (since it has no risk of memory overflow).  This will happen
	 * as long as the computed total costs are indeed exactly equal --- but if
	 * there's roundoff error we might do the wrong thing.  So be sure that
	 * the computations below form the same intermediate values in the same
	 * order.
	 */
	if (aggstrategy == AGG_PLAIN)
	{
		startup_cost = input_total_cost;
		startup_cost += aggcosts->transCost.startup;
		startup_cost += aggcosts->transCost.per_tuple * input_tuples;
		startup_cost += aggcosts->finalCost.startup;
		startup_cost += aggcosts->finalCost.per_tuple;
		/* we aren't grouping */
		total_cost = startup_cost + cpu_tuple_cost;
		output_tuples = 1;
	}
	else if (aggstrategy == AGG_SORTED || aggstrategy == AGG_MIXED)
	{
		/* Here we are able to deliver output on-the-fly */
		startup_cost = input_startup_cost;
		total_cost = input_total_cost;
		if (aggstrategy == AGG_MIXED && !enable_hashagg)
			++disabled_nodes;
		/* calcs phrased this way to match HASHED case, see note above */
		total_cost += aggcosts->transCost.startup;
		total_cost += aggcosts->transCost.per_tuple * input_tuples;
		total_cost += (cpu_operator_cost * numGroupCols) * input_tuples;
		total_cost += aggcosts->finalCost.startup;
		total_cost += aggcosts->finalCost.per_tuple * numGroups;
		total_cost += cpu_tuple_cost * numGroups;
		output_tuples = numGroups;
	}
	else
	{
		/* must be AGG_HASHED */
		startup_cost = input_total_cost;
		if (!enable_hashagg)
			++disabled_nodes;
		startup_cost += aggcosts->transCost.startup;
		startup_cost += aggcosts->transCost.per_tuple * input_tuples;
		/* cost of computing hash value */
		startup_cost += (cpu_operator_cost * numGroupCols) * input_tuples;
		startup_cost += aggcosts->finalCost.startup;

		total_cost = startup_cost;
		total_cost += aggcosts->finalCost.per_tuple * numGroups;
		/* cost of retrieving from hash table */
		total_cost += cpu_tuple_cost * numGroups;
		output_tuples = numGroups;
	}

	/*
	 * Add the disk costs of hash aggregation that spills to disk.
	 *
	 * Groups that go into the hash table stay in memory until finalized, so
	 * spilling and reprocessing tuples doesn't incur additional invocations
	 * of transCost or finalCost. Furthermore, the computed hash value is
	 * stored with the spilled tuples, so we don't incur extra invocations of
	 * the hash function.
	 *
	 * Hash Agg begins returning tuples after the first batch is complete.
	 * Accrue writes (spilled tuples) to startup_cost and to total_cost;
	 * accrue reads only to total_cost.
	 */
	if (aggstrategy == AGG_HASHED || aggstrategy == AGG_MIXED)
	{
		double		pages;
		double		pages_written = 0.0;
		double		pages_read = 0.0;
		double		spill_cost;
		double		hashentrysize;
		double		nbatches;
		Size		mem_limit;
		uint64		ngroups_limit;
		int			num_partitions;
		int			depth;

		/*
		 * Estimate number of batches based on the computed limits. If less
		 * than or equal to one, all groups are expected to fit in memory;
		 * otherwise we expect to spill.
		 */
		hashentrysize = hash_agg_entry_size(list_length(root->aggtransinfos),
											input_width,
											aggcosts->transitionSpace);
		hash_agg_set_limits(hashentrysize, numGroups, 0, &mem_limit,
							&ngroups_limit, &num_partitions);

		nbatches = Max((numGroups * hashentrysize) / mem_limit,
					   numGroups / ngroups_limit);

		nbatches = Max(ceil(nbatches), 1.0);
		num_partitions = Max(num_partitions, 2);

		/*
		 * The number of partitions can change at different levels of
		 * recursion; but for the purposes of this calculation assume it stays
		 * constant.
		 */
		depth = ceil(log(nbatches) / log(num_partitions));

		/*
		 * Estimate number of pages read and written. For each level of
		 * recursion, a tuple must be written and then later read.
		 */
		pages = relation_byte_size(input_tuples, input_width) / BLCKSZ;
		pages_written = pages_read = pages * depth;

		/*
		 * HashAgg has somewhat worse IO behavior than Sort on typical
		 * hardware/OS combinations. Account for this with a generic penalty.
		 */
		pages_read *= 2.0;
		pages_written *= 2.0;

		startup_cost += pages_written * random_page_cost;
		total_cost += pages_written * random_page_cost;
		total_cost += pages_read * seq_page_cost;

		/* account for CPU cost of spilling a tuple and reading it back */
		spill_cost = depth * input_tuples * 2.0 * cpu_tuple_cost;
		startup_cost += spill_cost;
		total_cost += spill_cost;
	}

	/*
	 * If there are quals (HAVING quals), account for their cost and
	 * selectivity.
	 */
	if (quals)
	{
		QualCost	qual_cost;

		cost_qual_eval(&qual_cost, quals, root);
		startup_cost += qual_cost.startup;
		total_cost += qual_cost.startup + output_tuples * qual_cost.per_tuple;

		output_tuples = clamp_row_est(output_tuples *
									  clauselist_selectivity(root,
															 quals,
															 0,
															 JOIN_INNER,
															 NULL));
	}

	path->rows = output_tuples;
	path->disabled_nodes = disabled_nodes;
	path->startup_cost = startup_cost;
	path->total_cost = total_cost;
}

/*
 * get_windowclause_startup_tuples
 *		Estimate how many tuples we'll need to fetch from a WindowAgg's
 *		subnode before we can output the first WindowAgg tuple.
 *
 * How many tuples need to be read depends on the WindowClause.  For example,
 * a WindowClause with no PARTITION BY and no ORDER BY requires that all
 * subnode tuples are read and aggregated before the WindowAgg can output
 * anything.  If there's a PARTITION BY, then we only need to look at tuples
 * in the first partition.  Here we attempt to estimate just how many
 * 'input_tuples' the WindowAgg will need to read for the given WindowClause
 * before the first tuple can be output.
 */
static double
get_windowclause_startup_tuples(PlannerInfo *root, WindowClause *wc,
								double input_tuples)
{
	int			frameOptions = wc->frameOptions;
	double		partition_tuples;
	double		return_tuples;
	double		peer_tuples;

	/*
	 * First, figure out how many partitions there are likely to be and set
	 * partition_tuples according to that estimate.
	 */
	if (wc->partitionClause != NIL)
	{
		double		num_partitions;
		List	   *partexprs = get_sortgrouplist_exprs(wc->partitionClause,
														root->parse->targetList);

		num_partitions = estimate_num_groups(root, partexprs, input_tuples,
											 NULL, NULL);
		list_free(partexprs);

		partition_tuples = input_tuples / num_partitions;
	}
	else
	{
		/* all tuples belong to the same partition */
		partition_tuples = input_tuples;
	}

	/* estimate the number of tuples in each peer group */
	if (wc->orderClause != NIL)
	{
		double		num_groups;
		List	   *orderexprs;

		orderexprs = get_sortgrouplist_exprs(wc->orderClause,
											 root->parse->targetList);

		/* estimate out how many peer groups there are in the partition */
		num_groups = estimate_num_groups(root, orderexprs,
										 partition_tuples, NULL,
										 NULL);
		list_free(orderexprs);
		peer_tuples = partition_tuples / num_groups;
	}
	else
	{
		/* no ORDER BY so only 1 tuple belongs in each peer group */
		peer_tuples = 1.0;
	}

	if (frameOptions & FRAMEOPTION_END_UNBOUNDED_FOLLOWING)
	{
		/* include all partition rows */
		return_tuples = partition_tuples;
	}
	else if (frameOptions & FRAMEOPTION_END_CURRENT_ROW)
	{
		if (frameOptions & FRAMEOPTION_ROWS)
		{
			/* just count the current row */
			return_tuples = 1.0;
		}
		else if (frameOptions & (FRAMEOPTION_RANGE | FRAMEOPTION_GROUPS))
		{
			/*
			 * When in RANGE/GROUPS mode, it's more complex.  If there's no
			 * ORDER BY, then all rows in the partition are peers, otherwise
			 * we'll need to read the first group of peers.
			 */
			if (wc->orderClause == NIL)
				return_tuples = partition_tuples;
			else
				return_tuples = peer_tuples;
		}
		else
		{
			/*
			 * Something new we don't support yet?  This needs attention.
			 * We'll just return 1.0 in the meantime.
			 */
			Assert(false);
			return_tuples = 1.0;
		}
	}
	else if (frameOptions & FRAMEOPTION_END_OFFSET_PRECEDING)
	{
		/*
		 * BETWEEN ... AND N PRECEDING will only need to read the WindowAgg's
		 * subnode after N ROWS/RANGES/GROUPS.  N can be 0, but not negative,
		 * so we'll just assume only the current row needs to be read to fetch
		 * the first WindowAgg row.
		 */
		return_tuples = 1.0;
	}
	else if (frameOptions & FRAMEOPTION_END_OFFSET_FOLLOWING)
	{
		Const	   *endOffset = (Const *) wc->endOffset;
		double		end_offset_value;

		/* try and figure out the value specified in the endOffset. */
		if (IsA(endOffset, Const))
		{
			if (endOffset->constisnull)
			{
				/*
				 * NULLs are not allowed, but currently, there's no code to
				 * error out if there's a NULL Const.  We'll only discover
				 * this during execution.  For now, just pretend everything is
				 * fine and assume that just the first row/range/group will be
				 * needed.
				 */
				end_offset_value = 1.0;
			}
			else
			{
				switch (endOffset->consttype)
				{
					case INT2OID:
						end_offset_value =
							(double) DatumGetInt16(endOffset->constvalue);
						break;
					case INT4OID:
						end_offset_value =
							(double) DatumGetInt32(endOffset->constvalue);
						break;
					case INT8OID:
						end_offset_value =
							(double) DatumGetInt64(endOffset->constvalue);
						break;
					default:
						end_offset_value =
							partition_tuples / peer_tuples *
							DEFAULT_INEQ_SEL;
						break;
				}
			}
		}
		else
		{
			/*
			 * When the end bound is not a Const, we'll just need to guess. We
			 * just make use of DEFAULT_INEQ_SEL.
			 */
			end_offset_value =
				partition_tuples / peer_tuples * DEFAULT_INEQ_SEL;
		}

		if (frameOptions & FRAMEOPTION_ROWS)
		{
			/* include the N FOLLOWING and the current row */
			return_tuples = end_offset_value + 1.0;
		}
		else if (frameOptions & (FRAMEOPTION_RANGE | FRAMEOPTION_GROUPS))
		{
			/* include N FOLLOWING ranges/group and the initial range/group */
			return_tuples = peer_tuples * (end_offset_value + 1.0);
		}
		else
		{
			/*
			 * Something new we don't support yet?  This needs attention.
			 * We'll just return 1.0 in the meantime.
			 */
			Assert(false);
			return_tuples = 1.0;
		}
	}
	else
	{
		/*
		 * Something new we don't support yet?  This needs attention.  We'll
		 * just return 1.0 in the meantime.
		 */
		Assert(false);
		return_tuples = 1.0;
	}

	if (wc->partitionClause != NIL || wc->orderClause != NIL)
	{
		/*
		 * Cap the return value to the estimated partition tuples and account
		 * for the extra tuple WindowAgg will need to read to confirm the next
		 * tuple does not belong to the same partition or peer group.
		 */
		return_tuples = Min(return_tuples + 1.0, partition_tuples);
	}
	else
	{
		/*
		 * Cap the return value so it's never higher than the expected tuples
		 * in the partition.
		 */
		return_tuples = Min(return_tuples, partition_tuples);
	}

	/*
	 * We needn't worry about any EXCLUDE options as those only exclude rows
	 * from being aggregated, not from being read from the WindowAgg's
	 * subnode.
	 */

	return clamp_row_est(return_tuples);
}

/*
 * cost_windowagg
 *		Determines and returns the cost of performing a WindowAgg plan node,
 *		including the cost of its input.
 *
 * Input is assumed already properly sorted.
 */
void
cost_windowagg(Path *path, PlannerInfo *root,
			   List *windowFuncs, WindowClause *winclause,
			   int input_disabled_nodes,
			   Cost input_startup_cost, Cost input_total_cost,
			   double input_tuples)
{
	Cost		startup_cost;
	Cost		total_cost;
	double		startup_tuples;
	int			numPartCols;
	int			numOrderCols;
	ListCell   *lc;

	numPartCols = list_length(winclause->partitionClause);
	numOrderCols = list_length(winclause->orderClause);

	startup_cost = input_startup_cost;
	total_cost = input_total_cost;

	/*
	 * Window functions are assumed to cost their stated execution cost, plus
	 * the cost of evaluating their input expressions, per tuple.  Since they
	 * may in fact evaluate their inputs at multiple rows during each cycle,
	 * this could be a drastic underestimate; but without a way to know how
	 * many rows the window function will fetch, it's hard to do better.  In
	 * any case, it's a good estimate for all the built-in window functions,
	 * so we'll just do this for now.
	 */
	foreach(lc, windowFuncs)
	{
		WindowFunc *wfunc = lfirst_node(WindowFunc, lc);
		Cost		wfunccost;
		QualCost	argcosts;

		argcosts.startup = argcosts.per_tuple = 0;
		add_function_cost(root, wfunc->winfnoid, (Node *) wfunc,
						  &argcosts);
		startup_cost += argcosts.startup;
		wfunccost = argcosts.per_tuple;

		/* also add the input expressions' cost to per-input-row costs */
		cost_qual_eval_node(&argcosts, (Node *) wfunc->args, root);
		startup_cost += argcosts.startup;
		wfunccost += argcosts.per_tuple;

		/*
		 * Add the filter's cost to per-input-row costs.  XXX We should reduce
		 * input expression costs according to filter selectivity.
		 */
		cost_qual_eval_node(&argcosts, (Node *) wfunc->aggfilter, root);
		startup_cost += argcosts.startup;
		wfunccost += argcosts.per_tuple;

		total_cost += wfunccost * input_tuples;
	}

	/*
	 * We also charge cpu_operator_cost per grouping column per tuple for
	 * grouping comparisons, plus cpu_tuple_cost per tuple for general
	 * overhead.
	 *
	 * XXX this neglects costs of spooling the data to disk when it overflows
	 * work_mem.  Sooner or later that should get accounted for.
	 */
	total_cost += cpu_operator_cost * (numPartCols + numOrderCols) * input_tuples;
	total_cost += cpu_tuple_cost * input_tuples;

	path->rows = input_tuples;
	path->disabled_nodes = input_disabled_nodes;
	path->startup_cost = startup_cost;
	path->total_cost = total_cost;

	/*
	 * Also, take into account how many tuples we need to read from the
	 * subnode in order to produce the first tuple from the WindowAgg.  To do
	 * this we proportion the run cost (total cost not including startup cost)
	 * over the estimated startup tuples.  We already included the startup
	 * cost of the subnode, so we only need to do this when the estimated
	 * startup tuples is above 1.0.
	 */
	startup_tuples = get_windowclause_startup_tuples(root, winclause,
													 input_tuples);

	if (startup_tuples > 1.0)
		path->startup_cost += (total_cost - startup_cost) / input_tuples *
			(startup_tuples - 1.0);
}

/*
 * cost_group
 *		Determines and returns the cost of performing a Group plan node,
 *		including the cost of its input.
 *
 * Note: caller must ensure that input costs are for appropriately-sorted
 * input.
 */
void
cost_group(Path *path, PlannerInfo *root,
		   int numGroupCols, double numGroups,
		   List *quals,
		   int input_disabled_nodes,
		   Cost input_startup_cost, Cost input_total_cost,
		   double input_tuples)
{
	double		output_tuples;
	Cost		startup_cost;
	Cost		total_cost;

	output_tuples = numGroups;
	startup_cost = input_startup_cost;
	total_cost = input_total_cost;

	/*
	 * Charge one cpu_operator_cost per comparison per input tuple. We assume
	 * all columns get compared at most of the tuples.
	 */
	total_cost += cpu_operator_cost * input_tuples * numGroupCols;

	/*
	 * If there are quals (HAVING quals), account for their cost and
	 * selectivity.
	 */
	if (quals)
	{
		QualCost	qual_cost;

		cost_qual_eval(&qual_cost, quals, root);
		startup_cost += qual_cost.startup;
		total_cost += qual_cost.startup + output_tuples * qual_cost.per_tuple;

		output_tuples = clamp_row_est(output_tuples *
									  clauselist_selectivity(root,
															 quals,
															 0,
															 JOIN_INNER,
															 NULL));
	}

	path->rows = output_tuples;
	path->disabled_nodes = input_disabled_nodes;
	path->startup_cost = startup_cost;
	path->total_cost = total_cost;
}

/*
 * initial_cost_nestloop
 *	  Preliminary estimate of the cost of a nestloop join path.
 *
 * This must quickly produce lower-bound estimates of the path's startup and
 * total costs.  If we are unable to eliminate the proposed path from
 * consideration using the lower bounds, final_cost_nestloop will be called
 * to obtain the final estimates.
 *
 * The exact division of labor between this function and final_cost_nestloop
 * is private to them, and represents a tradeoff between speed of the initial
 * estimate and getting a tight lower bound.  We choose to not examine the
 * join quals here, since that's by far the most expensive part of the
 * calculations.  The end result is that CPU-cost considerations must be
 * left for the second phase; and for SEMI/ANTI joins, we must also postpone
 * incorporation of the inner path's run cost.
 *
 * 'workspace' is to be filled with startup_cost, total_cost, and perhaps
 *		other data to be used by final_cost_nestloop
 * 'jointype' is the type of join to be performed
 * 'outer_path' is the outer input to the join
 * 'inner_path' is the inner input to the join
 * 'extra' contains miscellaneous information about the join
 */
void
initial_cost_nestloop(PlannerInfo *root, JoinCostWorkspace *workspace,
					  JoinType jointype, uint64 enable_mask,
					  Path *outer_path, Path *inner_path,
					  JoinPathExtraData *extra)
{
	int			disabled_nodes;
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	double		outer_path_rows = outer_path->rows;
	Cost		inner_rescan_start_cost;
	Cost		inner_rescan_total_cost;
	Cost		inner_run_cost;
	Cost		inner_rescan_run_cost;

	int			yb_batch_size = 1;
	bool		yb_is_batched = (IsYugaByteEnabled() &&
								 yb_bnl_batch_size > 1 &&
								 yb_is_outer_inner_batched(outer_path, inner_path));

	if (!yb_is_batched)
		enable_mask &= ~((uint64) YB_PGS_BATCHEDNL);
	else
	{
		enable_mask &= ~((uint64) PGS_NESTLOOP_PLAIN);

		if (yb_enable_base_scans_cost_model || yb_legacy_bnl_cost)
			yb_batch_size = yb_bnl_batch_size;
	}

	bool		yb_costing_bnl = yb_batch_size > 1 && !yb_legacy_bnl_cost;

	/* Count up disabled nodes. */
	disabled_nodes = (extra->pgs_mask & enable_mask) == enable_mask ? 0 : 1;
	disabled_nodes += inner_path->disabled_nodes;
	disabled_nodes += outer_path->disabled_nodes;

	/* estimate costs to rescan the inner relation */
	cost_rescan(root, inner_path,
				&inner_rescan_start_cost,
				&inner_rescan_total_cost);

	/* cost of source data */

	/*
	 * YB: the source data costs a modern BNL pays before its first output
	 * tuple, charged to startup_cost where those costs are added below, the
	 * way merge join charges its scan-start selectivities.  In BNL batch
	 * units: the leading empty batches (from yb_outer_skip_rows), then the
	 * first productive batch -- additive, not max, since the empty prefix is
	 * processed before the first productive batch.
	 * yb_outer_startup_run_cost is the outer run cost of the outer rows
	 * pulled before the first output tuple; yb_inner_startup_run_cost is the
	 * inner probe work, which for the first productive batch counts only when
	 * the BNL sorts its output (see there); yb_first_probe_saving is the part
	 * of the inner path's startup cost that the probe of a first batch trimmed
	 * by the LIMIT leaves to the later probes, and
	 * yb_first_probe_request_cost is the second request that the probe of
	 * such a batch can take.  Gated on modern BNL costing via yb_costing_bnl.
	 */
	Cost		yb_outer_startup_run_cost = 0.0;
	Cost		yb_inner_startup_run_cost = 0.0;
	Cost		yb_first_probe_saving = 0.0;
	Cost		yb_first_probe_request_cost = 0.0;

	if (yb_costing_bnl && outer_path_rows > 0)
	{
		double		batch_keys;
		double		skip_rows = workspace->yb_outer_skip_rows;
		double		first_size;
		double		first_keys;
		double		first_batch_rows;
		double		startup_outer_rows;
		bool		empty_first_batch;
		double		empty_full_batches;
		Cost		rescan_run_cost = inner_rescan_total_cost -
			inner_rescan_start_cost;
		Cost		empty_probe_full;
		Cost		empty_probe_first;
		Cardinality inner_startup_rows;
		Cardinality first_probe_rows;
		double		first_response_frac;

		if (skip_rows < 0.0)
			skip_rows = 0.0;

		/*
		 * Keys spanned by one inner probe, exactly as the inner path was
		 * costed: yb_batch_expr_size() caps the pushed-down batch by the
		 * outer cardinality (get_loop_count), so a probe covers
		 * Min(yb_bnl_batch_size, outer rows) keys, not always a full batch.
		 * This is the divisor for the per-key run cost (using a hard-coded
		 * batch would under-charge per_key when the outer is small).
		 */
		batch_keys = (outer_path_rows < yb_bnl_batch_size) ?
			outer_path_rows : yb_bnl_batch_size;

		/*
		 * Batches are fixed windows over the outer stream: the first holds
		 * yb_first_batch_size rows when the LIMIT trims it, every later one
		 * yb_bnl_batch_size (nodeYbBatchedNestloop.c).  The batch holding the
		 * first matching outer row, skip_rows in, is the first productive one,
		 * so the outer rows pulled before the first output tuple run to the
		 * end of that batch, and the batches before it are the empty ones.
		 *
		 * A parallel worker gets no LIMIT row bound, so the BNL of a partial
		 * path reads a full first batch in each worker.  The plan keeps
		 * yb_first_batch_size for the leader, which has the bound.
		 */
		if (workspace->yb_first_batch_size > 0 &&
			workspace->yb_first_batch_size < yb_bnl_batch_size &&
			outer_path->parallel_workers == 0)
			first_size = (double) workspace->yb_first_batch_size;
		else
			first_size = (double) yb_bnl_batch_size;
		first_keys = Min(first_size, batch_keys);

		Assert(skip_rows <= outer_path_rows);
		if (skip_rows < first_size)
		{
			empty_first_batch = false;
			empty_full_batches = 0.0;
			first_batch_rows = first_keys;
			startup_outer_rows = first_size;
		}
		else
		{
			empty_first_batch = true;
			empty_full_batches = floor((skip_rows - first_size) /
									   yb_bnl_batch_size);
			first_batch_rows = batch_keys;
			startup_outer_rows = first_size +
				(empty_full_batches + 1.0) * yb_bnl_batch_size;
		}
		if (startup_outer_rows > outer_path_rows)
			startup_outer_rows = outer_path_rows;

		/*
		 * Inner probe cost of an empty batch: one round trip and a seek per
		 * probed key, no transfer.  For an index inner we re-derive the seek
		 * and round-trip terms exactly as yb_cost_index computes them (those
		 * locals are not persisted on the path; estimated_num_nexts and
		 * estimated_num_prevs over-count empty probes, so they are not usable
		 * here).  For any other inner path we keep the probe's run cost.
		 * Never charge an empty batch more than a productive one of the same
		 * key count.
		 */
		empty_probe_full = rescan_run_cost;
		empty_probe_first = rescan_run_cost * first_keys / batch_keys;
		if (IsA(inner_path, IndexPath))
		{
			IndexOptInfo *index = ((IndexPath *) inner_path)->indexinfo;

			if (index != NULL && index->tuples > 0)
			{
				Cost		index_roundtrip_cost;
				Cost		index_transfer_cost;
				Cost		per_merge_cost;
				Cost		index_per_seek_cost;
				Cost		probe_cost;

				yb_get_roundtrip_transfer_costs(index->reltablespace,
												&index_roundtrip_cost,
												&index_transfer_cost);
				per_merge_cost = (YB_DEFAULT_NUM_KEY_VALUE_PAIRS_PER_TUPLE *
								  yb_docdb_merge_cpu_cycles *
								  cpu_operator_cost);
				index_per_seek_cost =
					yb_get_lsm_seek_cost(index->tuples,
										 YB_DEFAULT_NUM_KEY_VALUE_PAIRS_PER_TUPLE,
										 YB_DEFAULT_NUM_SST_FILES_PER_TABLE) +
					per_merge_cost;
				probe_cost = index_roundtrip_cost +
					batch_keys * index_per_seek_cost;
				if (probe_cost < empty_probe_full)
					empty_probe_full = probe_cost;
				probe_cost = index_roundtrip_cost +
					first_keys * index_per_seek_cost;
				if (probe_cost < empty_probe_first)
					empty_probe_first = probe_cost;
			}
		}

		/*
		 * Inner probe work done before the first output tuple: the empty
		 * batches, then the first productive batch only when the BNL sorts
		 * its output, since then the whole batch is probed before the first
		 * tuple: its per-key RUN portion scaled to the key count; its FIXED
		 * overhead (inner_rescan_start_cost == inner_path->startup_cost) is
		 * charged with the paths' startup costs below, so adding it again
		 * here would double-count.  An unsorted BNL emits on the batch's
		 * first response, which inner_path->startup_cost stands for, as it
		 * does for a plain nested loop's first probe; charging more would
		 * rank BNL behind NL on startup whenever their totals tie.
		 */
		yb_inner_startup_run_cost = empty_full_batches * empty_probe_full;
		if (empty_first_batch)
			yb_inner_startup_run_cost += empty_probe_first;
		if (workspace->yb_sorted_batches)
			yb_inner_startup_run_cost +=
				first_batch_rows * rescan_run_cost / batch_keys;

		/*
		 * The outer path's startup cost already pays for the storage work of
		 * its first rows (yb_path_startup_rows), so the outer rows pulled
		 * before the first output tuple add only the run cost that the outer
		 * path needs to produce them.  A share of the whole outer run cost
		 * would charge the rows of the outer scan's first response twice.
		 */
		yb_outer_startup_run_cost =
			fmin(yb_path_run_cost_for_rows(outer_path, startup_outer_rows),
				 outer_path->total_cost - outer_path->startup_cost);
		workspace->yb_startup_outer_rows = startup_outer_rows;

		/*
		 * The inner path is costed for probes of batch_keys keys, and its
		 * startup cost holds the storage work for the rows of such a probe's
		 * first response.  A first batch that the executor trims probes with
		 * first_keys keys, so the response holds at most the rows of
		 * first_keys of the batch_keys keys, and the storage work for the
		 * other rows of the response is not part of the first probe
		 * (yb_startup_rows_cost).  An inner path that does not record that
		 * cost keeps its startup cost.
		 */
		inner_startup_rows = yb_path_startup_rows(inner_path);
		/* The rows that the probe of the first productive batch returns. */
		first_probe_rows = inner_path->rows * first_batch_rows / batch_keys;
		if (workspace->yb_limit_bound_kept &&
			!empty_first_batch && first_keys < batch_keys &&
			first_probe_rows < inner_startup_rows)
			yb_first_probe_saving = inner_path->yb_startup_rows_cost *
				(1.0 - first_probe_rows / inner_startup_rows);

		/*
		 * The executor trims the first batch when first_size is below
		 * yb_bnl_batch_size, and with it the first fetch of that batch's
		 * probe, to as many rows as the batch holds (ExecYbBatchedNestLoop).
		 * A probe that returns more rows than that takes a second request.
		 * The request costs what the inner path's startup cost holds besides
		 * the storage work for rows.  An inner path that does not record
		 * that work is not charged.
		 */
		if (workspace->yb_limit_bound_kept &&
			!empty_first_batch && first_size < yb_bnl_batch_size &&
			inner_path->yb_startup_rows_cost > 0 &&
			clamp_row_est(first_probe_rows) > first_size)
			yb_first_probe_request_cost = inner_path->startup_cost -
				inner_path->yb_startup_rows_cost;

		/*
		 * The share of the join's rows that the startup cost pays for: the
		 * rows of the first productive batch when the BNL sorts its output,
		 * and otherwise the rows that the first response of that batch's
		 * probe gives.
		 */
		first_response_frac = 1.0;
		if (!workspace->yb_sorted_batches)
			first_response_frac = (first_probe_rows > 0) ?
				fmin(inner_startup_rows / first_probe_rows, 1.0) : 0.0;
		workspace->yb_first_batch_join_rows_frac =
			first_batch_rows / outer_path_rows;
		workspace->yb_startup_rows_frac = first_response_frac *
			workspace->yb_first_batch_join_rows_frac;

		/*
		 * The rows of that batch after those of the startup cost come in
		 * the later responses of the batch's probe.  The inner path's run
		 * cost is the cost of the later responses of a probe with batch_keys
		 * keys.  Scale that cost by the rows that the batch's probe returns
		 * after the first response, relative to the rows that a probe with
		 * batch_keys keys returns after the first response.
		 */
		if (first_response_frac < 1.0 && inner_path->rows > inner_startup_rows)
			workspace->yb_first_batch_run_cost = rescan_run_cost *
				(first_probe_rows - inner_startup_rows) /
				(inner_path->rows - inner_startup_rows);
	}

	/*
	 * NOTE: clearly, we must pay both outer and inner paths' startup_cost
	 * before we can start returning tuples, so the join's startup cost is
	 * their sum.  We'll also pay the inner path's rescan startup cost
	 * multiple times.
	 */
	startup_cost += outer_path->startup_cost + inner_path->startup_cost;
	/* YB: outer rows a BNL pulls before its first output tuple are startup */
	startup_cost += yb_outer_startup_run_cost;
	run_cost += (outer_path->total_cost - outer_path->startup_cost) -
		yb_outer_startup_run_cost;

	startup_cost -= yb_first_probe_saving;
	run_cost += yb_first_probe_saving;
	startup_cost += yb_first_probe_request_cost;
	if (outer_path_rows > yb_batch_size)
		run_cost += (outer_path_rows - yb_batch_size) * inner_rescan_start_cost
			/ yb_batch_size;

	inner_run_cost = inner_path->total_cost - inner_path->startup_cost;
	inner_rescan_run_cost = inner_rescan_total_cost - inner_rescan_start_cost;

	if ((jointype == JOIN_SEMI || jointype == JOIN_ANTI ||
		 extra->inner_unique) && (yb_batch_size == 1 || yb_legacy_bnl_cost))
	{
		/*
		 * With a SEMI or ANTI join, or if the innerrel is known unique, the
		 * executor will stop after the first match.
		 *
		 * Getting decent estimates requires inspection of the join quals,
		 * which we choose to postpone to final_cost_nestloop.
		 */

		/* Save private data for final_cost_nestloop */
		workspace->inner_run_cost = inner_run_cost;
		workspace->inner_rescan_run_cost = inner_rescan_run_cost;
	}
	else
	{
		/* Normal case; we'll scan whole input rel for each outer row */
		/*
		 * In the case of a BNL, yb_batch_size would be whatever the batch
		 * batch size of outer tuples we are working with. We effectively
		 * rescan the inner path for each outer tuple batch.  The probe work a
		 * BNL does before its first output tuple (yb_inner_startup_run_cost)
		 * is startup, never more than the inner run cost as a whole.
		 */
		Cost		yb_inner_total_run_cost = inner_run_cost;

		if (outer_path_rows > yb_batch_size)
			yb_inner_total_run_cost +=
				((outer_path_rows - yb_batch_size) / yb_batch_size) *
				inner_rescan_run_cost;
		if (yb_inner_startup_run_cost > yb_inner_total_run_cost)
			yb_inner_startup_run_cost = yb_inner_total_run_cost;
		startup_cost += yb_inner_startup_run_cost;
		run_cost += yb_inner_total_run_cost - yb_inner_startup_run_cost;
	}

	/* CPU costs left for later */

	/* Public result fields */
	workspace->disabled_nodes = disabled_nodes;
	workspace->startup_cost = startup_cost;
	workspace->total_cost = startup_cost + run_cost;
	/* Save private data for final_cost_nestloop */
	workspace->run_cost = run_cost;
}

/*
 * final_cost_nestloop
 *	  Final estimate of the cost and result size of a nestloop join path.
 *
 * 'path' is already filled in except for the rows and cost fields
 * 'workspace' is the result from initial_cost_nestloop
 * 'extra' contains miscellaneous information about the join
 */
void
final_cost_nestloop(PlannerInfo *root, NestPath *path,
					JoinCostWorkspace *workspace,
					JoinPathExtraData *extra)
{
	Path	   *outer_path = path->jpath.outerjoinpath;
	Path	   *inner_path = path->jpath.innerjoinpath;
	double		outer_path_rows = outer_path->rows;
	double		inner_path_rows = inner_path->rows;
	Cost		startup_cost = workspace->startup_cost;
	Cost		run_cost = workspace->run_cost;
	Cost		cpu_per_tuple;
	QualCost	restrict_qual_cost;
	double		ntuples;

	/* Set the number of disabled nodes. */
	path->jpath.path.disabled_nodes = workspace->disabled_nodes;

	/* Protect some assumptions below that rowcounts aren't zero */
	if (outer_path_rows <= 0)
		outer_path_rows = 1;
	if (inner_path_rows <= 0)
		inner_path_rows = 1;
	/* Mark the path with the correct row estimate */
	if (path->jpath.path.param_info)
		path->jpath.path.rows = path->jpath.path.param_info->ppi_rows;
	else
		path->jpath.path.rows = path->jpath.path.parent->rows;

	int			yb_batch_size = 1;
	bool		yb_is_batched = (IsYugaByteEnabled() &&
								 yb_bnl_batch_size > 1 &&
								 yb_is_nestloop_batched(path));

	if (yb_is_batched &&
		(yb_enable_base_scans_cost_model || yb_legacy_bnl_cost))
		yb_batch_size = yb_bnl_batch_size;

	/* For partial paths, scale row estimate. */
	if (path->jpath.path.parallel_workers > 0)
	{
		double		parallel_divisor = get_parallel_divisor(&path->jpath.path);

		path->jpath.path.rows =
			clamp_row_est(path->jpath.path.rows / parallel_divisor);
	}

	/* cost of inner-relation source data (we already dealt with outer rel) */

	/*
	 * YB: a modern-costed BNL takes the normal-case branch instead: its
	 * batched probe fetches all matches for the whole batch in one scan, so
	 * there is no per-outer-row early stop to model, and the per-probe inner
	 * row estimate already reflects the per-key match rate.
	 */
	if ((path->jpath.jointype == JOIN_SEMI || path->jpath.jointype == JOIN_ANTI ||
		 extra->inner_unique) && (yb_batch_size == 1 || yb_legacy_bnl_cost))
	{
		/*
		 * With a SEMI or ANTI join, or if the innerrel is known unique, the
		 * executor will stop after the first match.
		 */
		Cost		inner_run_cost = workspace->inner_run_cost;
		Cost		inner_rescan_run_cost = workspace->inner_rescan_run_cost;
		double		outer_matched_rows;
		double		outer_unmatched_rows;
		Selectivity inner_scan_frac;

		/*
		 * For an outer-rel row that has at least one match, we can expect the
		 * inner scan to stop after a fraction 1/(match_count+1) of the inner
		 * rows, if the matches are evenly distributed.  Since they probably
		 * aren't quite evenly distributed, we apply a fuzz factor of 2.0 to
		 * that fraction.  (If we used a larger fuzz factor, we'd have to
		 * clamp inner_scan_frac to at most 1.0; but since match_count is at
		 * least 1, no such clamp is needed now.)
		 */
		outer_matched_rows = rint(outer_path_rows * extra->semifactors.outer_match_frac);
		outer_unmatched_rows = outer_path_rows - outer_matched_rows;
		inner_scan_frac = 2.0 / (extra->semifactors.match_count + 1.0);

		/*
		 * Compute number of tuples processed (not number emitted!).  First,
		 * account for successfully-matched outer rows.
		 */

		ntuples = ((outer_matched_rows / yb_batch_size) *
				   inner_path_rows * inner_scan_frac);

		/*
		 * Now we need to estimate the actual costs of scanning the inner
		 * relation, which may be quite a bit less than N times inner_run_cost
		 * due to early scan stops.  We consider two cases.  If the inner path
		 * is an indexscan using all the joinquals as indexquals, then an
		 * unmatched outer row results in an indexscan returning no rows,
		 * which is probably quite cheap.  Otherwise, the executor will have
		 * to scan the whole inner rel for an unmatched row; not so cheap.
		 */
		if (has_indexed_join_quals(path))
		{
			/*
			 * Successfully-matched outer rows will only require scanning
			 * inner_scan_frac of the inner relation.  In this case, we don't
			 * need to charge the full inner_run_cost even when that's more
			 * than inner_rescan_run_cost, because we can assume that none of
			 * the inner scans ever scan the whole inner relation.  So it's
			 * okay to assume that all the inner scan executions can be
			 * fractions of the full cost, even if materialization is reducing
			 * the rescan cost.  At this writing, it's impossible to get here
			 * for a materialized inner scan, so inner_run_cost and
			 * inner_rescan_run_cost will be the same anyway; but just in
			 * case, use inner_run_cost for the first matched tuple and
			 * inner_rescan_run_cost for additional ones.
			 */
			if (outer_matched_rows > 0)
				run_cost += inner_run_cost * inner_scan_frac;

			if (outer_matched_rows > yb_batch_size)
				run_cost += (((outer_matched_rows - yb_batch_size) /
							  yb_batch_size) *
							 inner_rescan_run_cost * inner_scan_frac);

			/*
			 * Add the cost of inner-scan executions for unmatched outer rows.
			 * We estimate this as the same cost as returning the first tuple
			 * of a nonempty scan.  We consider that these are all rescans,
			 * since we used inner_run_cost once already.
			 */

			if (yb_batch_size == 1)
				run_cost += (outer_unmatched_rows *
							 inner_rescan_run_cost / inner_path_rows);

			/*
			 * We won't be evaluating any quals at all for unmatched rows, so
			 * don't add them to ntuples.
			 */
		}
		else
		{
			/*
			 * Here, a complicating factor is that rescans may be cheaper than
			 * first scans.  If we never scan all the way to the end of the
			 * inner rel, it might be (depending on the plan type) that we'd
			 * never pay the whole inner first-scan run cost.  However it is
			 * difficult to estimate whether that will happen (and it could
			 * not happen if there are any unmatched outer rows!), so be
			 * conservative and always charge the whole first-scan cost once.
			 * We consider this charge to correspond to the first unmatched
			 * outer row, unless there isn't one in our estimate, in which
			 * case blame it on the first matched row.
			 */

			/* First, count all unmatched join tuples as being processed */
			ntuples += ((outer_unmatched_rows / yb_batch_size) *
						inner_path_rows);

			/* Now add the forced full scan, and decrement appropriate count */
			run_cost += inner_run_cost;
			if (outer_unmatched_rows >= yb_batch_size)
				outer_unmatched_rows -= yb_batch_size;
			else if (outer_matched_rows < yb_batch_size)
				outer_matched_rows -= outer_matched_rows;
			else
				outer_matched_rows -= yb_batch_size;

			/* Add inner run cost for additional outer tuples having matches */
			if (outer_matched_rows > 0)
				run_cost += ((outer_matched_rows / yb_batch_size) *
							 inner_rescan_run_cost * inner_scan_frac);

			/* Add inner run cost for additional unmatched outer tuples */
			if (outer_unmatched_rows > 0)
				run_cost += ((outer_unmatched_rows / yb_batch_size) *
							 inner_rescan_run_cost);
		}
	}
	else
	{
		/* Normal-case source costs were included in preliminary estimate */

		/* Compute number of tuples processed (not number emitted!) */
		ntuples = (outer_path_rows / yb_batch_size) * inner_path_rows;
	}

	/* CPU costs */
	cost_qual_eval(&restrict_qual_cost, path->jpath.joinrestrictinfo, root);

	/*
	 * YB: If BNL is enabled, it is possible for the enhanced CBO to be
	 * disabled. In this case, the batched join filter will inaccurately
	 * cost the BNL higher than its classic NL counterpart. This is a
	 * temporary measure to sidestep that until we enable the CBO by default
	 * and this measure is no longer necessary.
	 * TODO: Get rid of this after CBO is GA.
	 */
	if (IsYugaByteEnabled() &&
		yb_is_outer_inner_batched(outer_path, inner_path) &&
		!yb_enable_base_scans_cost_model && !yb_legacy_bnl_cost)
	{
		restrict_qual_cost.startup = 0.0;
		restrict_qual_cost.per_tuple = 0.0;
		cost_qual_eval(&restrict_qual_cost,
					   yb_get_bnl_extra_quals(&path->jpath), root);
	}

	startup_cost += restrict_qual_cost.startup;
	cpu_per_tuple = cpu_tuple_cost + restrict_qual_cost.per_tuple;
	run_cost += cpu_per_tuple * ntuples;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->jpath.path.pathtarget->cost.startup;
	run_cost += path->jpath.path.pathtarget->cost.per_tuple * path->jpath.path.rows;

	path->jpath.path.startup_cost = startup_cost;
	path->jpath.path.total_cost = startup_cost + run_cost;

	/*
	 * YB: the startup cost of a BNL pays for the storage work of its first
	 * join rows, yb_startup_rows of them (initial_cost_nestloop), so the
	 * storage work in its run cost is for the join rows after those.  What
	 * the join does for each row is spread over all rows.
	 */
	if (yb_batch_size > 1 && !yb_legacy_bnl_cost)
	{
		Cost		later_rows_cost;

		path->jpath.path.yb_startup_rows = workspace->yb_startup_rows_frac *
			path->jpath.path.rows;
		path->jpath.path.yb_even_run_cost = cpu_per_tuple * ntuples +
			path->jpath.path.pathtarget->cost.per_tuple *
			path->jpath.path.rows;
		path->yb_first_batch_join_rows =
			workspace->yb_first_batch_join_rows_frac * path->jpath.path.rows;
		later_rows_cost = run_cost - path->jpath.path.yb_even_run_cost;
		path->yb_first_batch_run_cost_frac = 0.0;
		if (later_rows_cost > 0)
			path->yb_first_batch_run_cost_frac =
				fmin(workspace->yb_first_batch_run_cost / later_rows_cost,
					 1.0);
		path->yb_startup_outer_extra_cost =
			yb_first_rows_extra_cost(outer_path,
									 path->yb_startup_outer_rows);
	}
}

/*
 * initial_cost_mergejoin
 *	  Preliminary estimate of the cost of a mergejoin path.
 *
 * This must quickly produce lower-bound estimates of the path's startup and
 * total costs.  If we are unable to eliminate the proposed path from
 * consideration using the lower bounds, final_cost_mergejoin will be called
 * to obtain the final estimates.
 *
 * The exact division of labor between this function and final_cost_mergejoin
 * is private to them, and represents a tradeoff between speed of the initial
 * estimate and getting a tight lower bound.  We choose to not examine the
 * join quals here, except for obtaining the scan selectivity estimate which
 * is really essential (but fortunately, use of caching keeps the cost of
 * getting that down to something reasonable).
 * We also assume that cost_sort/cost_incremental_sort is cheap enough to use
 * here.
 *
 * 'workspace' is to be filled with startup_cost, total_cost, and perhaps
 *		other data to be used by final_cost_mergejoin
 * 'jointype' is the type of join to be performed
 * 'mergeclauses' is the list of joinclauses to be used as merge clauses
 * 'outer_path' is the outer input to the join
 * 'inner_path' is the inner input to the join
 * 'outersortkeys' is the list of sort keys for the outer path
 * 'innersortkeys' is the list of sort keys for the inner path
 * 'outer_presorted_keys' is the number of presorted keys of the outer path
 * 'extra' contains miscellaneous information about the join
 *
 * Note: outersortkeys and innersortkeys should be NIL if no explicit
 * sort is needed because the respective source path is already ordered.
 */
void
initial_cost_mergejoin(PlannerInfo *root, JoinCostWorkspace *workspace,
					   JoinType jointype,
					   List *mergeclauses,
					   Path *outer_path, Path *inner_path,
					   List *outersortkeys, List *innersortkeys,
					   int outer_presorted_keys,
					   JoinPathExtraData *extra)
{
	int			disabled_nodes;
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	double		outer_path_rows = outer_path->rows;
	double		inner_path_rows = inner_path->rows;
	Cost		inner_run_cost;
	double		outer_rows,
				inner_rows,
				outer_skip_rows,
				inner_skip_rows;
	Selectivity outerstartsel,
				outerendsel,
				innerstartsel,
				innerendsel;
	Path		sort_path;		/* dummy for result of
								 * cost_sort/cost_incremental_sort */

	/* Protect some assumptions below that rowcounts aren't zero */
	if (outer_path_rows <= 0)
		outer_path_rows = 1;
	if (inner_path_rows <= 0)
		inner_path_rows = 1;

	/*
	 * A merge join will stop as soon as it exhausts either input stream
	 * (unless it's an outer join, in which case the outer side has to be
	 * scanned all the way anyway).  Estimate fraction of the left and right
	 * inputs that will actually need to be scanned.  Likewise, we can
	 * estimate the number of rows that will be skipped before the first join
	 * pair is found, which should be factored into startup cost. We use only
	 * the first (most significant) merge clause for this purpose. Since
	 * mergejoinscansel() is a fairly expensive computation, we cache the
	 * results in the merge clause RestrictInfo.
	 */
	if (mergeclauses && jointype != JOIN_FULL)
	{
		RestrictInfo *firstclause = (RestrictInfo *) linitial(mergeclauses);
		List	   *opathkeys;
		List	   *ipathkeys;
		PathKey    *opathkey;
		PathKey    *ipathkey;
		MergeScanSelCache *cache;

		/* Get the input pathkeys to determine the sort-order details */
		opathkeys = outersortkeys ? outersortkeys : outer_path->pathkeys;
		ipathkeys = innersortkeys ? innersortkeys : inner_path->pathkeys;
		Assert(opathkeys);
		Assert(ipathkeys);
		opathkey = (PathKey *) linitial(opathkeys);
		ipathkey = (PathKey *) linitial(ipathkeys);
		/* debugging check */
		if (opathkey->pk_opfamily != ipathkey->pk_opfamily ||
			opathkey->pk_eclass->ec_collation != ipathkey->pk_eclass->ec_collation ||
			opathkey->pk_cmptype != ipathkey->pk_cmptype ||
			opathkey->pk_nulls_first != ipathkey->pk_nulls_first)
			elog(ERROR, "left and right pathkeys do not match in mergejoin");

		/* Get the selectivity with caching */
		cache = cached_scansel(root, firstclause, opathkey);

		if (bms_is_subset(firstclause->left_relids,
						  outer_path->parent->relids))
		{
			/* left side of clause is outer */
			outerstartsel = cache->leftstartsel;
			outerendsel = cache->leftendsel;
			innerstartsel = cache->rightstartsel;
			innerendsel = cache->rightendsel;
		}
		else
		{
			/* left side of clause is inner */
			outerstartsel = cache->rightstartsel;
			outerendsel = cache->rightendsel;
			innerstartsel = cache->leftstartsel;
			innerendsel = cache->leftendsel;
		}
		if (jointype == JOIN_LEFT ||
			jointype == JOIN_ANTI)
		{
			outerstartsel = 0.0;
			outerendsel = 1.0;
		}
		else if (jointype == JOIN_RIGHT ||
				 jointype == JOIN_RIGHT_ANTI)
		{
			innerstartsel = 0.0;
			innerendsel = 1.0;
		}
	}
	else
	{
		/* cope with clauseless or full mergejoin */
		outerstartsel = innerstartsel = 0.0;
		outerendsel = innerendsel = 1.0;
	}

	/*
	 * Convert selectivities to row counts.  We force outer_rows and
	 * inner_rows to be at least 1, but the skip_rows estimates can be zero.
	 */
	outer_skip_rows = rint(outer_path_rows * outerstartsel);
	inner_skip_rows = rint(inner_path_rows * innerstartsel);
	outer_rows = clamp_row_est(outer_path_rows * outerendsel);
	inner_rows = clamp_row_est(inner_path_rows * innerendsel);

	Assert(outer_skip_rows <= outer_rows);
	Assert(inner_skip_rows <= inner_rows);

	/*
	 * Readjust scan selectivities to account for above rounding.  This is
	 * normally an insignificant effect, but when there are only a few rows in
	 * the inputs, failing to do this makes for a large percentage error.
	 */
	outerstartsel = outer_skip_rows / outer_path_rows;
	innerstartsel = inner_skip_rows / inner_path_rows;
	outerendsel = outer_rows / outer_path_rows;
	innerendsel = inner_rows / inner_path_rows;

	Assert(outerstartsel <= outerendsel);
	Assert(innerstartsel <= innerendsel);

	/*
	 * We don't decide whether to materialize the inner path until we get to
	 * final_cost_mergejoin(), so we don't know whether to check the pgs_mask
	 * against PGS_MERGEJOIN_PLAIN or PGS_MERGEJOIN_MATERIALIZE. Instead, we
	 * just account for any child nodes here and assume that this node is not
	 * itself disabled; we can sort out the details in final_cost_mergejoin().
	 *
	 * (We could be more precise here by setting disabled_nodes to 1 at this
	 * stage if both PGS_MERGEJOIN_PLAIN and PGS_MERGEJOIN_MATERIALIZE are
	 * disabled, but that seems to against the idea of making this function
	 * produce a quick, optimistic approximation of the final cost.)
	 */
	disabled_nodes = 0;

	/* cost of source data */

	if (outersortkeys)			/* do we need to sort outer? */
	{
		/*
		 * We can assert that the outer path is not already ordered
		 * appropriately for the mergejoin; otherwise, outersortkeys would
		 * have been set to NIL.
		 */
		Assert(!pathkeys_contained_in(outersortkeys, outer_path->pathkeys));

		/*
		 * We choose to use incremental sort if it is enabled and there are
		 * presorted keys; otherwise we use full sort.
		 */
		if (enable_incremental_sort && outer_presorted_keys > 0)
		{
			cost_incremental_sort(&sort_path,
								  root,
								  outersortkeys,
								  outer_presorted_keys,
								  outer_path->disabled_nodes,
								  outer_path->startup_cost,
								  outer_path->total_cost,
								  outer_path_rows,
								  outer_path->pathtarget->width,
								  0.0,
								  work_mem,
								  -1.0);
		}
		else
		{
			cost_sort(&sort_path,
					  root,
					  outersortkeys,
					  outer_path->disabled_nodes,
					  outer_path->total_cost,
					  outer_path_rows,
					  outer_path->pathtarget->width,
					  0.0,
					  work_mem,
					  -1.0);
		}

		disabled_nodes += sort_path.disabled_nodes;
		startup_cost += sort_path.startup_cost;
		startup_cost += (sort_path.total_cost - sort_path.startup_cost)
			* outerstartsel;
		run_cost += (sort_path.total_cost - sort_path.startup_cost)
			* (outerendsel - outerstartsel);
	}
	else
	{
		disabled_nodes += outer_path->disabled_nodes;
		startup_cost += outer_path->startup_cost;
		startup_cost += (outer_path->total_cost - outer_path->startup_cost)
			* outerstartsel;
		run_cost += (outer_path->total_cost - outer_path->startup_cost)
			* (outerendsel - outerstartsel);
	}

	if (innersortkeys)			/* do we need to sort inner? */
	{
		/*
		 * We can assert that the inner path is not already ordered
		 * appropriately for the mergejoin; otherwise, innersortkeys would
		 * have been set to NIL.
		 */
		Assert(!pathkeys_contained_in(innersortkeys, inner_path->pathkeys));

		/*
		 * We do not consider incremental sort for inner path, because
		 * incremental sort does not support mark/restore.
		 */

		cost_sort(&sort_path,
				  root,
				  innersortkeys,
				  inner_path->disabled_nodes,
				  inner_path->total_cost,
				  inner_path_rows,
				  inner_path->pathtarget->width,
				  0.0,
				  work_mem,
				  -1.0);
		disabled_nodes += sort_path.disabled_nodes;
		startup_cost += sort_path.startup_cost;
		startup_cost += (sort_path.total_cost - sort_path.startup_cost)
			* innerstartsel;
		inner_run_cost = (sort_path.total_cost - sort_path.startup_cost)
			* (innerendsel - innerstartsel);
	}
	else
	{
		disabled_nodes += inner_path->disabled_nodes;
		startup_cost += inner_path->startup_cost;
		startup_cost += (inner_path->total_cost - inner_path->startup_cost)
			* innerstartsel;
		inner_run_cost = (inner_path->total_cost - inner_path->startup_cost)
			* (innerendsel - innerstartsel);
	}

	/*
	 * We can't yet determine whether rescanning occurs, or whether
	 * materialization of the inner input should be done.  The minimum
	 * possible inner input cost, regardless of rescan and materialization
	 * considerations, is inner_run_cost.  We include that in
	 * workspace->total_cost, but not yet in run_cost.
	 */

	/* CPU costs left for later */

	/* Public result fields */
	workspace->disabled_nodes = disabled_nodes;
	workspace->startup_cost = startup_cost;
	workspace->total_cost = startup_cost + run_cost + inner_run_cost;
	/* Save private data for final_cost_mergejoin */
	workspace->run_cost = run_cost;
	workspace->inner_run_cost = inner_run_cost;
	workspace->outer_rows = outer_rows;
	workspace->inner_rows = inner_rows;
	workspace->outer_skip_rows = outer_skip_rows;
	workspace->inner_skip_rows = inner_skip_rows;
}

/*
 * final_cost_mergejoin
 *	  Final estimate of the cost and result size of a mergejoin path.
 *
 * Unlike other costsize functions, this routine makes two actual decisions:
 * whether the executor will need to do mark/restore, and whether we should
 * materialize the inner path.  It would be logically cleaner to build
 * separate paths testing these alternatives, but that would require repeating
 * most of the cost calculations, which are not all that cheap.  Since the
 * choice will not affect output pathkeys or startup cost, only total cost,
 * there is no possibility of wanting to keep more than one path.  So it seems
 * best to make the decisions here and record them in the path's
 * skip_mark_restore and materialize_inner fields.
 *
 * Mark/restore overhead is usually required, but can be skipped if we know
 * that the executor need find only one match per outer tuple, and that the
 * mergeclauses are sufficient to identify a match.
 *
 * We materialize the inner path if we need mark/restore and either the inner
 * path can't support mark/restore, or it's cheaper to use an interposed
 * Material node to handle mark/restore.
 *
 * 'path' is already filled in except for the rows and cost fields and
 *		skip_mark_restore and materialize_inner
 * 'workspace' is the result from initial_cost_mergejoin
 * 'extra' contains miscellaneous information about the join
 */
void
final_cost_mergejoin(PlannerInfo *root, MergePath *path,
					 JoinCostWorkspace *workspace,
					 JoinPathExtraData *extra)
{
	Path	   *outer_path = path->jpath.outerjoinpath;
	Path	   *inner_path = path->jpath.innerjoinpath;
	double		inner_path_rows = inner_path->rows;
	List	   *mergeclauses = path->path_mergeclauses;
	List	   *innersortkeys = path->innersortkeys;
	Cost		startup_cost = workspace->startup_cost;
	Cost		run_cost = workspace->run_cost;
	Cost		inner_run_cost = workspace->inner_run_cost;
	double		outer_rows = workspace->outer_rows;
	double		inner_rows = workspace->inner_rows;
	double		outer_skip_rows = workspace->outer_skip_rows;
	double		inner_skip_rows = workspace->inner_skip_rows;
	Cost		cpu_per_tuple,
				bare_inner_cost,
				mat_inner_cost;
	QualCost	merge_qual_cost;
	QualCost	qp_qual_cost;
	double		mergejointuples,
				rescannedtuples;
	double		rescanratio;
	uint64		enable_mask = 0;

	/* Protect some assumptions below that rowcounts aren't zero */
	if (inner_path_rows <= 0)
		inner_path_rows = 1;

	/* Mark the path with the correct row estimate */
	if (path->jpath.path.param_info)
		path->jpath.path.rows = path->jpath.path.param_info->ppi_rows;
	else
		path->jpath.path.rows = path->jpath.path.parent->rows;

	/* For partial paths, scale row estimate. */
	if (path->jpath.path.parallel_workers > 0)
	{
		double		parallel_divisor = get_parallel_divisor(&path->jpath.path);

		path->jpath.path.rows =
			clamp_row_est(path->jpath.path.rows / parallel_divisor);
	}

	/*
	 * Compute cost of the mergequals and qpquals (other restriction clauses)
	 * separately.
	 */
	cost_qual_eval(&merge_qual_cost, mergeclauses, root);
	cost_qual_eval(&qp_qual_cost, path->jpath.joinrestrictinfo, root);
	qp_qual_cost.startup -= merge_qual_cost.startup;
	qp_qual_cost.per_tuple -= merge_qual_cost.per_tuple;

	/*
	 * With a SEMI or ANTI join, or if the innerrel is known unique, the
	 * executor will stop scanning for matches after the first match.  When
	 * all the joinclauses are merge clauses, this means we don't ever need to
	 * back up the merge, and so we can skip mark/restore overhead.
	 */
	if ((path->jpath.jointype == JOIN_SEMI ||
		 path->jpath.jointype == JOIN_ANTI ||
		 extra->inner_unique) &&
		(list_length(path->jpath.joinrestrictinfo) ==
		 list_length(path->path_mergeclauses)))
		path->skip_mark_restore = true;
	else
		path->skip_mark_restore = false;

	/*
	 * Get approx # tuples passing the mergequals.  We use approx_tuple_count
	 * here because we need an estimate done with JOIN_INNER semantics.
	 */
	mergejointuples = approx_tuple_count(root, &path->jpath, mergeclauses);

	/*
	 * When there are equal merge keys in the outer relation, the mergejoin
	 * must rescan any matching tuples in the inner relation. This means
	 * re-fetching inner tuples; we have to estimate how often that happens.
	 *
	 * For regular inner and outer joins, the number of re-fetches can be
	 * estimated approximately as size of merge join output minus size of
	 * inner relation. Assume that the distinct key values are 1, 2, ..., and
	 * denote the number of values of each key in the outer relation as m1,
	 * m2, ...; in the inner relation, n1, n2, ...  Then we have
	 *
	 * size of join = m1 * n1 + m2 * n2 + ...
	 *
	 * number of rescanned tuples = (m1 - 1) * n1 + (m2 - 1) * n2 + ... = m1 *
	 * n1 + m2 * n2 + ... - (n1 + n2 + ...) = size of join - size of inner
	 * relation
	 *
	 * This equation works correctly for outer tuples having no inner match
	 * (nk = 0), but not for inner tuples having no outer match (mk = 0); we
	 * are effectively subtracting those from the number of rescanned tuples,
	 * when we should not.  Can we do better without expensive selectivity
	 * computations?
	 *
	 * The whole issue is moot if we know we don't need to mark/restore at
	 * all, or if we are working from a unique-ified outer input.
	 */
	if (path->skip_mark_restore ||
		RELATION_WAS_MADE_UNIQUE(outer_path->parent, extra->sjinfo,
								 path->jpath.jointype))
		rescannedtuples = 0;
	else
	{
		rescannedtuples = mergejointuples - inner_path_rows;
		/* Must clamp because of possible underestimate */
		if (rescannedtuples < 0)
			rescannedtuples = 0;
	}

	/*
	 * We'll inflate various costs this much to account for rescanning.  Note
	 * that this is to be multiplied by something involving inner_rows, or
	 * another number related to the portion of the inner rel we'll scan.
	 */
	rescanratio = 1.0 + (rescannedtuples / inner_rows);

	/*
	 * Decide whether we want to materialize the inner input to shield it from
	 * mark/restore and performing re-fetches.  Our cost model for regular
	 * re-fetches is that a re-fetch costs the same as an original fetch,
	 * which is probably an overestimate; but on the other hand we ignore the
	 * bookkeeping costs of mark/restore.  Not clear if it's worth developing
	 * a more refined model.  So we just need to inflate the inner run cost by
	 * rescanratio.
	 */
	bare_inner_cost = inner_run_cost * rescanratio;

	/*
	 * When we interpose a Material node the re-fetch cost is assumed to be
	 * just cpu_operator_cost per tuple, independently of the underlying
	 * plan's cost; and we charge an extra cpu_operator_cost per original
	 * fetch as well.  Note that we're assuming the materialize node will
	 * never spill to disk, since it only has to remember tuples back to the
	 * last mark.  (If there are a huge number of duplicates, our other cost
	 * factors will make the path so expensive that it probably won't get
	 * chosen anyway.)	So we don't use cost_rescan here.
	 *
	 * Note: keep this estimate in sync with create_mergejoin_plan's labeling
	 * of the generated Material node.
	 */
	mat_inner_cost = inner_run_cost +
		cpu_operator_cost * inner_rows * rescanratio;

	/*
	 * If we don't need mark/restore at all, we don't need materialization.
	 */
	if (path->skip_mark_restore)
		path->materialize_inner = false;

	/*
	 * If merge joins with materialization are enabled, then choose
	 * materialization if either (a) it looks cheaper or (b) merge joins
	 * without materialization are disabled.
	 */
	else if ((extra->pgs_mask & PGS_MERGEJOIN_MATERIALIZE) != 0 &&
			 (mat_inner_cost < bare_inner_cost ||
			  (extra->pgs_mask & PGS_MERGEJOIN_PLAIN) == 0))
		path->materialize_inner = true;

	/*
	 * Regardless of what plan shapes are enabled and what the costs seem to
	 * be, we *must* materialize it if the inner path is to be used directly
	 * (without sorting) and it doesn't support mark/restore. Planner failure
	 * is not an option!
	 *
	 * Since the inner side must be ordered, and only Sorts and IndexScans can
	 * create order to begin with, and they both support mark/restore, you
	 * might think there's no problem --- but you'd be wrong.  Nestloop and
	 * merge joins can *preserve* the order of their inputs, so they can be
	 * selected as the input of a mergejoin, and they don't support
	 * mark/restore at present.
	 */
	else if (innersortkeys == NIL &&
			 !ExecSupportsMarkRestore(inner_path))
		path->materialize_inner = true;

	/*
	 * Also, force materializing if the inner path is to be sorted and the
	 * sort is expected to spill to disk.  This is because the final merge
	 * pass can be done on-the-fly if it doesn't have to support mark/restore.
	 * We don't try to adjust the cost estimates for this consideration,
	 * though.
	 *
	 * Since materialization is a performance optimization in this case,
	 * rather than necessary for correctness, we skip it if materialization is
	 * switched off.
	 */
	else if ((extra->pgs_mask & PGS_MERGEJOIN_MATERIALIZE) != 0 &&
			 innersortkeys != NIL &&
			 relation_byte_size(inner_path_rows,
								inner_path->pathtarget->width) >
			 work_mem * (Size) 1024)
		path->materialize_inner = true;
	else
		path->materialize_inner = false;

	/* Get the number of disabled nodes, not yet including this one. */
	path->jpath.path.disabled_nodes = workspace->disabled_nodes;

	/*
	 * Charge the right incremental cost for the chosen case, and update
	 * enable_mask as appropriate.
	 */
	if (path->materialize_inner)
	{
		run_cost += mat_inner_cost;
		enable_mask |= PGS_MERGEJOIN_MATERIALIZE;
	}
	else
	{
		run_cost += bare_inner_cost;
		enable_mask |= PGS_MERGEJOIN_PLAIN;
	}

	/* Incremental count of disabled nodes if this node is disabled. */
	if (path->jpath.path.parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;
	if ((extra->pgs_mask & enable_mask) != enable_mask)
		++path->jpath.path.disabled_nodes;

	/* CPU costs */

	/*
	 * The number of tuple comparisons needed is approximately number of outer
	 * rows plus number of inner rows plus number of rescanned tuples (can we
	 * refine this?).  At each one, we need to evaluate the mergejoin quals.
	 */
	startup_cost += merge_qual_cost.startup;
	startup_cost += merge_qual_cost.per_tuple *
		(outer_skip_rows + inner_skip_rows * rescanratio);
	run_cost += merge_qual_cost.per_tuple *
		((outer_rows - outer_skip_rows) +
		 (inner_rows - inner_skip_rows) * rescanratio);

	/*
	 * For each tuple that gets through the mergejoin proper, we charge
	 * cpu_tuple_cost plus the cost of evaluating additional restriction
	 * clauses that are to be applied at the join.  (This is pessimistic since
	 * not all of the quals may get evaluated at each tuple.)
	 *
	 * Note: we could adjust for SEMI/ANTI joins skipping some qual
	 * evaluations here, but it's probably not worth the trouble.
	 */
	startup_cost += qp_qual_cost.startup;
	cpu_per_tuple = cpu_tuple_cost + qp_qual_cost.per_tuple;
	run_cost += cpu_per_tuple * mergejointuples;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->jpath.path.pathtarget->cost.startup;
	run_cost += path->jpath.path.pathtarget->cost.per_tuple * path->jpath.path.rows;

	path->jpath.path.startup_cost = startup_cost;
	path->jpath.path.total_cost = startup_cost + run_cost;

	path->yb_outer_rows = outer_rows;
	path->yb_outer_skip_rows = outer_skip_rows;
	path->yb_inner_rows = inner_rows;
	path->yb_inner_skip_rows = inner_skip_rows;
}

/*
 * run mergejoinscansel() with caching
 */
static MergeScanSelCache *
cached_scansel(PlannerInfo *root, RestrictInfo *rinfo, PathKey *pathkey)
{
	MergeScanSelCache *cache;
	ListCell   *lc;
	Selectivity leftstartsel,
				leftendsel,
				rightstartsel,
				rightendsel;
	MemoryContext oldcontext;

	/* Do we have this result already? */
	foreach(lc, rinfo->scansel_cache)
	{
		cache = (MergeScanSelCache *) lfirst(lc);
		if (cache->opfamily == pathkey->pk_opfamily &&
			cache->collation == pathkey->pk_eclass->ec_collation &&
			cache->cmptype == pathkey->pk_cmptype &&
			cache->nulls_first == pathkey->pk_nulls_first)
			return cache;
	}

	/* Nope, do the computation */
	mergejoinscansel(root,
					 (Node *) rinfo->clause,
					 pathkey->pk_opfamily,
					 pathkey->pk_cmptype,
					 pathkey->pk_nulls_first,
					 &leftstartsel,
					 &leftendsel,
					 &rightstartsel,
					 &rightendsel);

	/* Cache the result in suitably long-lived workspace */
	oldcontext = MemoryContextSwitchTo(root->planner_cxt);

	cache = palloc_object(MergeScanSelCache);
	cache->opfamily = pathkey->pk_opfamily;
	cache->collation = pathkey->pk_eclass->ec_collation;
	cache->cmptype = pathkey->pk_cmptype;
	cache->nulls_first = pathkey->pk_nulls_first;
	cache->leftstartsel = leftstartsel;
	cache->leftendsel = leftendsel;
	cache->rightstartsel = rightstartsel;
	cache->rightendsel = rightendsel;

	rinfo->scansel_cache = lappend(rinfo->scansel_cache, cache);

	MemoryContextSwitchTo(oldcontext);

	return cache;
}

/*
 * initial_cost_hashjoin
 *	  Preliminary estimate of the cost of a hashjoin path.
 *
 * This must quickly produce lower-bound estimates of the path's startup and
 * total costs.  If we are unable to eliminate the proposed path from
 * consideration using the lower bounds, final_cost_hashjoin will be called
 * to obtain the final estimates.
 *
 * The exact division of labor between this function and final_cost_hashjoin
 * is private to them, and represents a tradeoff between speed of the initial
 * estimate and getting a tight lower bound.  We choose to not examine the
 * join quals here (other than by counting the number of hash clauses),
 * so we can't do much with CPU costs.  We do assume that
 * ExecChooseHashTableSize is cheap enough to use here.
 *
 * 'workspace' is to be filled with startup_cost, total_cost, and perhaps
 *		other data to be used by final_cost_hashjoin
 * 'jointype' is the type of join to be performed
 * 'hashclauses' is the list of joinclauses to be used as hash clauses
 * 'outer_path' is the outer input to the join
 * 'inner_path' is the inner input to the join
 * 'extra' contains miscellaneous information about the join
 * 'parallel_hash' indicates that inner_path is partial and that a shared
 *		hash table will be built in parallel
 */
void
initial_cost_hashjoin(PlannerInfo *root, JoinCostWorkspace *workspace,
					  JoinType jointype,
					  List *hashclauses,
					  Path *outer_path, Path *inner_path,
					  JoinPathExtraData *extra,
					  bool parallel_hash)
{
	int			disabled_nodes;
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	double		outer_path_rows = outer_path->rows;
	double		inner_path_rows = inner_path->rows;
	double		inner_path_rows_total = inner_path_rows;
	int			num_hashclauses = list_length(hashclauses);
	int			numbuckets;
	int			numbatches;
	int			num_skew_mcvs;
	size_t		space_allowed;	/* unused */
	uint64		enable_mask = PGS_HASHJOIN;

	if (outer_path->parallel_workers == 0)
		enable_mask |= PGS_CONSIDER_NONPARTIAL;

	/* Count up disabled nodes. */
	disabled_nodes = (extra->pgs_mask & enable_mask) == enable_mask ? 0 : 1;
	disabled_nodes += inner_path->disabled_nodes;
	disabled_nodes += outer_path->disabled_nodes;

	/* cost of source data */
	startup_cost += outer_path->startup_cost;
	run_cost += outer_path->total_cost - outer_path->startup_cost;
	startup_cost += inner_path->total_cost;

	/*
	 * Cost of computing hash function: must do it once per input tuple. We
	 * charge one cpu_operator_cost for each column's hash function.  Also,
	 * tack on one cpu_tuple_cost per inner row, to model the costs of
	 * inserting the row into the hashtable.
	 *
	 * XXX when a hashclause is more complex than a single operator, we really
	 * should charge the extra eval costs of the left or right side, as
	 * appropriate, here.  This seems more work than it's worth at the moment.
	 */
	startup_cost += (cpu_operator_cost * num_hashclauses + cpu_tuple_cost)
		* inner_path_rows;
	run_cost += cpu_operator_cost * num_hashclauses * outer_path_rows;

	/*
	 * If this is a parallel hash build, then the value we have for
	 * inner_rows_total currently refers only to the rows returned by each
	 * participant.  For shared hash table size estimation, we need the total
	 * number, so we need to undo the division.
	 */
	if (parallel_hash)
		inner_path_rows_total *= get_parallel_divisor(inner_path);

	/*
	 * Get hash table size that executor would use for inner relation.
	 *
	 * XXX for the moment, always assume that skew optimization will be
	 * performed.  As long as SKEW_HASH_MEM_PERCENT is small, it's not worth
	 * trying to determine that for sure.
	 *
	 * XXX at some point it might be interesting to try to account for skew
	 * optimization in the cost estimate, but for now, we don't.
	 */
	ExecChooseHashTableSize(inner_path_rows_total,
							inner_path->pathtarget->width,
							true,	/* useskew */
							parallel_hash,	/* try_combined_hash_mem */
							outer_path->parallel_workers,
							&space_allowed,
							&numbuckets,
							&numbatches,
							&num_skew_mcvs);

	/*
	 * If inner relation is too big then we will need to "batch" the join,
	 * which implies writing and reading most of the tuples to disk an extra
	 * time.  Charge seq_page_cost per page, since the I/O should be nice and
	 * sequential.  Writing the inner rel counts as startup cost, all the rest
	 * as run cost.
	 */
	if (numbatches > 1)
	{
		double		outerpages = page_size(outer_path_rows,
										   outer_path->pathtarget->width);
		double		innerpages = page_size(inner_path_rows,
										   inner_path->pathtarget->width);

		startup_cost += seq_page_cost * innerpages;
		run_cost += seq_page_cost * (innerpages + 2 * outerpages);
	}

	/* CPU costs left for later */

	/* Public result fields */
	workspace->disabled_nodes = disabled_nodes;
	workspace->startup_cost = startup_cost;
	workspace->total_cost = startup_cost + run_cost;
	/* Save private data for final_cost_hashjoin */
	workspace->run_cost = run_cost;
	workspace->numbuckets = numbuckets;
	workspace->numbatches = numbatches;
	workspace->inner_rows_total = inner_path_rows_total;
}

/*
 * final_cost_hashjoin
 *	  Final estimate of the cost and result size of a hashjoin path.
 *
 * Note: the numbatches estimate is also saved into 'path' for use later
 *
 * 'path' is already filled in except for the rows and cost fields and
 *		num_batches
 * 'workspace' is the result from initial_cost_hashjoin
 * 'extra' contains miscellaneous information about the join
 */
void
final_cost_hashjoin(PlannerInfo *root, HashPath *path,
					JoinCostWorkspace *workspace,
					JoinPathExtraData *extra)
{
	Path	   *outer_path = path->jpath.outerjoinpath;
	Path	   *inner_path = path->jpath.innerjoinpath;
	double		outer_path_rows = outer_path->rows;
	double		inner_path_rows = inner_path->rows;
	double		inner_path_rows_total = workspace->inner_rows_total;
	List	   *hashclauses = path->path_hashclauses;
	Cost		startup_cost = workspace->startup_cost;
	Cost		run_cost = workspace->run_cost;
	int			numbuckets = workspace->numbuckets;
	int			numbatches = workspace->numbatches;
	Cost		cpu_per_tuple;
	QualCost	hash_qual_cost;
	QualCost	qp_qual_cost;
	double		hashjointuples;
	double		virtualbuckets;
	Selectivity innerbucketsize;
	Selectivity innermcvfreq;
	ListCell   *hcl;

	/* Set the number of disabled nodes. */
	path->jpath.path.disabled_nodes = workspace->disabled_nodes;

	/* Mark the path with the correct row estimate */
	if (path->jpath.path.param_info)
		path->jpath.path.rows = path->jpath.path.param_info->ppi_rows;
	else
		path->jpath.path.rows = path->jpath.path.parent->rows;

	/* For partial paths, scale row estimate. */
	if (path->jpath.path.parallel_workers > 0)
	{
		double		parallel_divisor = get_parallel_divisor(&path->jpath.path);

		path->jpath.path.rows =
			clamp_row_est(path->jpath.path.rows / parallel_divisor);
	}

	/* mark the path with estimated # of batches */
	path->num_batches = numbatches;

	/* store the total number of tuples (sum of partial row estimates) */
	path->inner_rows_total = inner_path_rows_total;

	/* and compute the number of "virtual" buckets in the whole join */
	virtualbuckets = (double) numbuckets * (double) numbatches;

	/*
	 * Determine bucketsize fraction and MCV frequency for the inner relation.
	 * We use the smallest bucketsize or MCV frequency estimated for any
	 * individual hashclause; this is undoubtedly conservative.
	 *
	 * BUT: if inner relation has been unique-ified, we can assume it's good
	 * for hashing.  This is important both because it's the right answer, and
	 * because we avoid contaminating the cache with a value that's wrong for
	 * non-unique-ified paths.
	 */
	if (RELATION_WAS_MADE_UNIQUE(inner_path->parent, extra->sjinfo,
								 path->jpath.jointype))
	{
		innerbucketsize = 1.0 / virtualbuckets;
		innermcvfreq = 1.0 / inner_path_rows_total;
	}
	else
	{
		List	   *otherclauses;

		innerbucketsize = 1.0;
		innermcvfreq = 1.0;

		/* At first, try to estimate bucket size using extended statistics. */
		otherclauses = estimate_multivariate_bucketsize(root,
														inner_path->parent,
														hashclauses,
														&innerbucketsize);

		/* Pass through the remaining clauses */
		foreach(hcl, otherclauses)
		{
			RestrictInfo *restrictinfo = lfirst_node(RestrictInfo, hcl);
			Selectivity thisbucketsize;
			Selectivity thismcvfreq;

			/*
			 * First we have to figure out which side of the hashjoin clause
			 * is the inner side.
			 *
			 * Since we tend to visit the same clauses over and over when
			 * planning a large query, we cache the bucket stats estimates in
			 * the RestrictInfo node to avoid repeated lookups of statistics.
			 */
			if (bms_is_subset(restrictinfo->right_relids,
							  inner_path->parent->relids))
			{
				/* righthand side is inner */
				thisbucketsize = restrictinfo->right_bucketsize;
				if (thisbucketsize < 0)
				{
					/* not cached yet */
					estimate_hash_bucket_stats(root,
											   get_rightop(restrictinfo->clause),
											   virtualbuckets,
											   &restrictinfo->right_mcvfreq,
											   &restrictinfo->right_bucketsize);
					thisbucketsize = restrictinfo->right_bucketsize;
				}
				thismcvfreq = restrictinfo->right_mcvfreq;
			}
			else
			{
				Assert(bms_is_subset(restrictinfo->left_relids,
									 inner_path->parent->relids));
				/* lefthand side is inner */
				thisbucketsize = restrictinfo->left_bucketsize;
				if (thisbucketsize < 0)
				{
					/* not cached yet */
					estimate_hash_bucket_stats(root,
											   get_leftop(restrictinfo->clause),
											   virtualbuckets,
											   &restrictinfo->left_mcvfreq,
											   &restrictinfo->left_bucketsize);
					thisbucketsize = restrictinfo->left_bucketsize;
				}
				thismcvfreq = restrictinfo->left_mcvfreq;
			}

			if (innerbucketsize > thisbucketsize)
				innerbucketsize = thisbucketsize;
			/* Disregard zero for MCV freq, it means we have no data */
			if (thismcvfreq > 0.0 && innermcvfreq > thismcvfreq)
				innermcvfreq = thismcvfreq;
		}
	}

	/*
	 * If the bucket holding the inner MCV would exceed hash_mem, we don't
	 * want to hash unless there is really no other alternative, so apply
	 * disable_cost.  (The executor normally copes with excessive memory usage
	 * by splitting batches, but obviously it cannot separate equal values
	 * that way, so it will be unable to drive the batch size below hash_mem
	 * when this is true.)
	 */
	if (relation_byte_size(clamp_row_est(inner_path_rows * innermcvfreq),
						   inner_path->pathtarget->width) > get_hash_memory_limit())
		startup_cost += disable_cost;

	/*
	 * Compute cost of the hashquals and qpquals (other restriction clauses)
	 * separately.
	 */
	cost_qual_eval(&hash_qual_cost, hashclauses, root);
	cost_qual_eval(&qp_qual_cost, path->jpath.joinrestrictinfo, root);
	qp_qual_cost.startup -= hash_qual_cost.startup;
	qp_qual_cost.per_tuple -= hash_qual_cost.per_tuple;

	/* CPU costs */

	if (path->jpath.jointype == JOIN_SEMI ||
		path->jpath.jointype == JOIN_ANTI ||
		extra->inner_unique)
	{
		double		outer_matched_rows;
		Selectivity inner_scan_frac;

		/*
		 * With a SEMI or ANTI join, or if the innerrel is known unique, the
		 * executor will stop after the first match.
		 *
		 * For an outer-rel row that has at least one match, we can expect the
		 * bucket scan to stop after a fraction 1/(match_count+1) of the
		 * bucket's rows, if the matches are evenly distributed.  Since they
		 * probably aren't quite evenly distributed, we apply a fuzz factor of
		 * 2.0 to that fraction.  (If we used a larger fuzz factor, we'd have
		 * to clamp inner_scan_frac to at most 1.0; but since match_count is
		 * at least 1, no such clamp is needed now.)
		 */
		outer_matched_rows = rint(outer_path_rows * extra->semifactors.outer_match_frac);
		inner_scan_frac = 2.0 / (extra->semifactors.match_count + 1.0);

		startup_cost += hash_qual_cost.startup;
		run_cost += hash_qual_cost.per_tuple * outer_matched_rows *
			clamp_row_est(inner_path_rows * innerbucketsize * inner_scan_frac) * 0.5;

		/*
		 * For unmatched outer-rel rows, the picture is quite a lot different.
		 * In the first place, there is no reason to assume that these rows
		 * preferentially hit heavily-populated buckets; instead assume they
		 * are uncorrelated with the inner distribution and so they see an
		 * average bucket size of inner_path_rows / virtualbuckets.  In the
		 * second place, it seems likely that they will have few if any exact
		 * hash-code matches and so very few of the tuples in the bucket will
		 * actually require eval of the hash quals.  We don't have any good
		 * way to estimate how many will, but for the moment assume that the
		 * effective cost per bucket entry is one-tenth what it is for
		 * matchable tuples.
		 */
		run_cost += hash_qual_cost.per_tuple *
			(outer_path_rows - outer_matched_rows) *
			clamp_row_est(inner_path_rows / virtualbuckets) * 0.05;

		/* Get # of tuples that will pass the basic join */
		if (path->jpath.jointype == JOIN_ANTI)
			hashjointuples = outer_path_rows - outer_matched_rows;
		else
			hashjointuples = outer_matched_rows;
	}
	else
	{
		/*
		 * The number of tuple comparisons needed is the number of outer
		 * tuples times the typical number of tuples in a hash bucket, which
		 * is the inner relation size times its bucketsize fraction.  At each
		 * one, we need to evaluate the hashjoin quals.  But actually,
		 * charging the full qual eval cost at each tuple is pessimistic,
		 * since we don't evaluate the quals unless the hash values match
		 * exactly.  For lack of a better idea, halve the cost estimate to
		 * allow for that.
		 */
		startup_cost += hash_qual_cost.startup;
		run_cost += hash_qual_cost.per_tuple * outer_path_rows *
			clamp_row_est(inner_path_rows * innerbucketsize) * 0.5;

		/*
		 * Get approx # tuples passing the hashquals.  We use
		 * approx_tuple_count here because we need an estimate done with
		 * JOIN_INNER semantics.
		 */
		hashjointuples = approx_tuple_count(root, &path->jpath, hashclauses);
	}

	/*
	 * For each tuple that gets through the hashjoin proper, we charge
	 * cpu_tuple_cost plus the cost of evaluating additional restriction
	 * clauses that are to be applied at the join.  (This is pessimistic since
	 * not all of the quals may get evaluated at each tuple.)
	 */
	startup_cost += qp_qual_cost.startup;
	cpu_per_tuple = cpu_tuple_cost + qp_qual_cost.per_tuple;
	run_cost += cpu_per_tuple * hashjointuples;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->jpath.path.pathtarget->cost.startup;
	run_cost += path->jpath.path.pathtarget->cost.per_tuple * path->jpath.path.rows;

	path->jpath.path.startup_cost = startup_cost;
	path->jpath.path.total_cost = startup_cost + run_cost;
}


/*
 * cost_subplan
 *		Figure the costs for a SubPlan (or initplan).
 *
 * Note: we could dig the subplan's Plan out of the root list, but in practice
 * all callers have it handy already, so we make them pass it.
 */
void
cost_subplan(PlannerInfo *root, SubPlan *subplan, Plan *plan)
{
	QualCost	sp_cost;

	/*
	 * Figure any cost for evaluating the testexpr.
	 *
	 * Usually, SubPlan nodes are built very early, before we have constructed
	 * any RelOptInfos for the parent query level, which means the parent root
	 * does not yet contain enough information to safely consult statistics.
	 * Therefore, we pass root as NULL here.  cost_qual_eval() is already
	 * well-equipped to handle a NULL root.
	 *
	 * One exception is SubPlan nodes built for the initplans of MIN/MAX
	 * aggregates from indexes (cf. SS_make_initplan_from_plan).  In this
	 * case, having a NULL root is safe because testexpr will be NULL.
	 * Besides, an initplan will by definition not consult anything from the
	 * parent plan.
	 */
	cost_qual_eval(&sp_cost,
				   make_ands_implicit((Expr *) subplan->testexpr),
				   NULL);

	if (subplan->useHashTable)
	{
		/*
		 * If we are using a hash table for the subquery outputs, then the
		 * cost of evaluating the query is a one-time cost.  We charge one
		 * cpu_operator_cost per tuple for the work of loading the hashtable,
		 * too.
		 */
		sp_cost.startup += plan->total_cost +
			cpu_operator_cost * plan->plan_rows;

		/*
		 * The per-tuple costs include the cost of evaluating the lefthand
		 * expressions, plus the cost of probing the hashtable.  We already
		 * accounted for the lefthand expressions as part of the testexpr, and
		 * will also have counted one cpu_operator_cost for each comparison
		 * operator.  That is probably too low for the probing cost, but it's
		 * hard to make a better estimate, so live with it for now.
		 */
	}
	else
	{
		/*
		 * Otherwise we will be rescanning the subplan output on each
		 * evaluation.  We need to estimate how much of the output we will
		 * actually need to scan.  NOTE: this logic should agree with the
		 * tuple_fraction estimates used by make_subplan() in
		 * plan/subselect.c.
		 */
		Cost		plan_run_cost = plan->total_cost - plan->startup_cost;

		if (subplan->subLinkType == EXISTS_SUBLINK)
		{
			/* we only need to fetch 1 tuple; clamp to avoid zero divide */
			sp_cost.per_tuple += plan_run_cost / clamp_row_est(plan->plan_rows);
		}
		else if (subplan->subLinkType == ALL_SUBLINK ||
				 subplan->subLinkType == ANY_SUBLINK)
		{
			/* assume we need 50% of the tuples */
			sp_cost.per_tuple += 0.50 * plan_run_cost;
			/* also charge a cpu_operator_cost per row examined */
			sp_cost.per_tuple += 0.50 * plan->plan_rows * cpu_operator_cost;
		}
		else
		{
			/* assume we need all tuples */
			sp_cost.per_tuple += plan_run_cost;
		}

		/*
		 * Also account for subplan's startup cost. If the subplan is
		 * uncorrelated or undirect correlated, AND its topmost node is one
		 * that materializes its output, assume that we'll only need to pay
		 * its startup cost once; otherwise assume we pay the startup cost
		 * every time.
		 */
		if (subplan->parParam == NIL &&
			ExecMaterializesOutput(nodeTag(plan)))
			sp_cost.startup += plan->startup_cost;
		else
			sp_cost.per_tuple += plan->startup_cost;
	}

	subplan->disabled_nodes = plan->disabled_nodes;
	subplan->startup_cost = sp_cost.startup;
	subplan->per_call_cost = sp_cost.per_tuple;
}


/*
 * cost_rescan
 *		Given a finished Path, estimate the costs of rescanning it after
 *		having done so the first time.  For some Path types a rescan is
 *		cheaper than an original scan (if no parameters change), and this
 *		function embodies knowledge about that.  The default is to return
 *		the same costs stored in the Path.  (Note that the cost estimates
 *		actually stored in Paths are always for first scans.)
 *
 * This function is not currently intended to model effects such as rescans
 * being cheaper due to disk block caching; what we are concerned with is
 * plan types wherein the executor caches results explicitly, or doesn't
 * redo startup calculations, etc.
 */
static void
cost_rescan(PlannerInfo *root, Path *path,
			Cost *rescan_startup_cost,	/* output parameters */
			Cost *rescan_total_cost)
{
	switch (path->pathtype)
	{
		case T_FunctionScan:

			/*
			 * Currently, nodeFunctionscan.c always executes the function to
			 * completion before returning any rows, and caches the results in
			 * a tuplestore.  So the function eval cost is all startup cost
			 * and isn't paid over again on rescans. However, all run costs
			 * will be paid over again.
			 */
			*rescan_startup_cost = 0;
			*rescan_total_cost = path->total_cost - path->startup_cost;
			break;
		case T_HashJoin:

			/*
			 * If it's a single-batch join, we don't need to rebuild the hash
			 * table during a rescan.
			 */
			if (((HashPath *) path)->num_batches == 1)
			{
				/* Startup cost is exactly the cost of hash table building */
				*rescan_startup_cost = 0;
				*rescan_total_cost = path->total_cost - path->startup_cost;
			}
			else
			{
				/* Otherwise, no special treatment */
				*rescan_startup_cost = path->startup_cost;
				*rescan_total_cost = path->total_cost;
			}
			break;
		case T_CteScan:
		case T_WorkTableScan:
			{
				/*
				 * These plan types materialize their final result in a
				 * tuplestore or tuplesort object.  So the rescan cost is only
				 * cpu_tuple_cost per tuple, unless the result is large enough
				 * to spill to disk.
				 */
				Cost		run_cost = cpu_tuple_cost * path->rows;
				double		nbytes = relation_byte_size(path->rows,
														path->pathtarget->width);
				double		work_mem_bytes = work_mem * (Size) 1024;

				if (nbytes > work_mem_bytes)
				{
					/* It will spill, so account for re-read cost */
					double		npages = ceil(nbytes / BLCKSZ);

					run_cost += seq_page_cost * npages;
				}
				*rescan_startup_cost = 0;
				*rescan_total_cost = run_cost;
			}
			break;
		case T_Material:
		case T_Sort:
			{
				/*
				 * These plan types not only materialize their results, but do
				 * not implement qual filtering or projection.  So they are
				 * even cheaper to rescan than the ones above.  We charge only
				 * cpu_operator_cost per tuple.  (Note: keep that in sync with
				 * the run_cost charge in cost_sort, and also see comments in
				 * cost_material before you change it.)
				 */
				Cost		run_cost = cpu_operator_cost * path->rows;
				double		nbytes = relation_byte_size(path->rows,
														path->pathtarget->width);
				double		work_mem_bytes = work_mem * (Size) 1024;

				if (nbytes > work_mem_bytes)
				{
					/* It will spill, so account for re-read cost */
					double		npages = ceil(nbytes / BLCKSZ);

					run_cost += seq_page_cost * npages;
				}
				*rescan_startup_cost = 0;
				*rescan_total_cost = run_cost;
			}
			break;
		case T_Memoize:
			/* All the hard work is done by cost_memoize_rescan */
			cost_memoize_rescan(root, (MemoizePath *) path,
								rescan_startup_cost, rescan_total_cost);
			break;
		default:
			*rescan_startup_cost = path->startup_cost;
			*rescan_total_cost = path->total_cost;
			break;
	}
}


/*
 * cost_qual_eval
 *		Estimate the CPU costs of evaluating a WHERE clause.
 *		The input can be either an implicitly-ANDed list of boolean
 *		expressions, or a list of RestrictInfo nodes.  (The latter is
 *		preferred since it allows caching of the results.)
 *		The result includes both a one-time (startup) component,
 *		and a per-evaluation component.
 *
 * Note: in some code paths root can be passed as NULL, resulting in
 * slightly worse estimates.
 */
void
cost_qual_eval(QualCost *cost, List *quals, PlannerInfo *root)
{
	cost_qual_eval_context context;
	ListCell   *l;

	context.root = root;
	context.total.startup = 0;
	context.total.per_tuple = 0;

	/* We don't charge any cost for the implicit ANDing at top level ... */

	foreach(l, quals)
	{
		Node	   *qual = (Node *) lfirst(l);

		cost_qual_eval_walker(qual, &context);
	}

	*cost = context.total;
}

/*
 * cost_qual_eval_node
 *		As above, for a single RestrictInfo or expression.
 */
void
cost_qual_eval_node(QualCost *cost, Node *qual, PlannerInfo *root)
{
	cost_qual_eval_context context;

	context.root = root;
	context.total.startup = 0;
	context.total.per_tuple = 0;

	cost_qual_eval_walker(qual, &context);

	*cost = context.total;
}

static bool
cost_qual_eval_walker(Node *node, cost_qual_eval_context *context)
{
	if (node == NULL)
		return false;

	/*
	 * RestrictInfo nodes contain an eval_cost field reserved for this
	 * routine's use, so that it's not necessary to evaluate the qual clause's
	 * cost more than once.  If the clause's cost hasn't been computed yet,
	 * the field's startup value will contain -1.
	 */
	if (IsA(node, RestrictInfo))
	{
		RestrictInfo *rinfo = (RestrictInfo *) node;

		if (rinfo->eval_cost.startup < 0)
		{
			cost_qual_eval_context locContext;

			locContext.root = context->root;
			locContext.total.startup = 0;
			locContext.total.per_tuple = 0;

			/*
			 * For an OR clause, recurse into the marked-up tree so that we
			 * set the eval_cost for contained RestrictInfos too.
			 */
			if (rinfo->orclause)
				cost_qual_eval_walker((Node *) rinfo->orclause, &locContext);
			else
				cost_qual_eval_walker((Node *) rinfo->clause, &locContext);

			/*
			 * If the RestrictInfo is marked pseudoconstant, it will be tested
			 * only once, so treat its cost as all startup cost.
			 */
			if (rinfo->pseudoconstant)
			{
				/* count one execution during startup */
				locContext.total.startup += locContext.total.per_tuple;
				locContext.total.per_tuple = 0;
			}
			rinfo->eval_cost = locContext.total;
		}
		context->total.startup += rinfo->eval_cost.startup;
		context->total.per_tuple += rinfo->eval_cost.per_tuple;
		/* do NOT recurse into children */
		return false;
	}

	/*
	 * For each operator or function node in the given tree, we charge the
	 * estimated execution cost given by pg_proc.procost (remember to multiply
	 * this by cpu_operator_cost).
	 *
	 * Vars and Consts are charged zero, and so are boolean operators (AND,
	 * OR, NOT). Simplistic, but a lot better than no model at all.
	 *
	 * Should we try to account for the possibility of short-circuit
	 * evaluation of AND/OR?  Probably *not*, because that would make the
	 * results depend on the clause ordering, and we are not in any position
	 * to expect that the current ordering of the clauses is the one that's
	 * going to end up being used.  The above per-RestrictInfo caching would
	 * not mix well with trying to re-order clauses anyway.
	 *
	 * Another issue that is entirely ignored here is that if a set-returning
	 * function is below top level in the tree, the functions/operators above
	 * it will need to be evaluated multiple times.  In practical use, such
	 * cases arise so seldom as to not be worth the added complexity needed;
	 * moreover, since our rowcount estimates for functions tend to be pretty
	 * phony, the results would also be pretty phony.
	 */
	if (IsA(node, FuncExpr))
	{
		add_function_cost(context->root, ((FuncExpr *) node)->funcid, node,
						  &context->total);
	}
	else if (IsA(node, OpExpr) ||
			 IsA(node, DistinctExpr) ||
			 IsA(node, NullIfExpr))
	{
		/* rely on struct equivalence to treat these all alike */
		set_opfuncid((OpExpr *) node);
		add_function_cost(context->root, ((OpExpr *) node)->opfuncid, node,
						  &context->total);
	}
	else if (IsA(node, ScalarArrayOpExpr))
	{
		ScalarArrayOpExpr *saop = (ScalarArrayOpExpr *) node;
		Node	   *arraynode = (Node *) lsecond(saop->args);
		QualCost	sacosts;
		QualCost	hcosts;
		double		estarraylen = estimate_array_length(context->root, arraynode);

		set_sa_opfuncid(saop);
		sacosts.startup = sacosts.per_tuple = 0;
		add_function_cost(context->root, saop->opfuncid, NULL,
						  &sacosts);

		if (OidIsValid(saop->hashfuncid))
		{
			/* Handle costs for hashed ScalarArrayOpExpr */
			hcosts.startup = hcosts.per_tuple = 0;

			add_function_cost(context->root, saop->hashfuncid, NULL, &hcosts);
			context->total.startup += sacosts.startup + hcosts.startup;

			/* Estimate the cost of building the hashtable. */
			context->total.startup += estarraylen * hcosts.per_tuple;

			/*
			 * XXX should we charge a little bit for sacosts.per_tuple when
			 * building the table, or is it ok to assume there will be zero
			 * hash collision?
			 */

			/*
			 * Charge for hashtable lookups.  Charge a single hash and a
			 * single comparison.
			 */
			context->total.per_tuple += hcosts.per_tuple + sacosts.per_tuple;
		}
		else
		{
			/*
			 * Estimate that the operator will be applied to about half of the
			 * array elements before the answer is determined.
			 */
			context->total.startup += sacosts.startup;
			context->total.per_tuple += sacosts.per_tuple *
				estimate_array_length(context->root, arraynode) * 0.5;
		}
	}
	else if (IsA(node, Aggref) ||
			 IsA(node, WindowFunc))
	{
		/*
		 * Aggref and WindowFunc nodes are (and should be) treated like Vars,
		 * ie, zero execution cost in the current model, because they behave
		 * essentially like Vars at execution.  We disregard the costs of
		 * their input expressions for the same reason.  The actual execution
		 * costs of the aggregate/window functions and their arguments have to
		 * be factored into plan-node-specific costing of the Agg or WindowAgg
		 * plan node.
		 */
		return false;			/* don't recurse into children */
	}
	else if (IsA(node, GroupingFunc))
	{
		/* Treat this as having cost 1 */
		context->total.per_tuple += cpu_operator_cost;
		return false;			/* don't recurse into children */
	}
	else if (IsA(node, CoerceViaIO))
	{
		CoerceViaIO *iocoerce = (CoerceViaIO *) node;
		Oid			iofunc;
		Oid			typioparam;
		bool		typisvarlena;

		/* check the result type's input function */
		getTypeInputInfo(iocoerce->resulttype,
						 &iofunc, &typioparam);
		add_function_cost(context->root, iofunc, NULL,
						  &context->total);
		/* check the input type's output function */
		getTypeOutputInfo(exprType((Node *) iocoerce->arg),
						  &iofunc, &typisvarlena);
		add_function_cost(context->root, iofunc, NULL,
						  &context->total);
	}
	else if (IsA(node, ArrayCoerceExpr))
	{
		ArrayCoerceExpr *acoerce = (ArrayCoerceExpr *) node;
		QualCost	perelemcost;

		cost_qual_eval_node(&perelemcost, (Node *) acoerce->elemexpr,
							context->root);
		context->total.startup += perelemcost.startup;
		if (perelemcost.per_tuple > 0)
			context->total.per_tuple += perelemcost.per_tuple *
				estimate_array_length(context->root, (Node *) acoerce->arg);
	}
	else if (IsA(node, RowCompareExpr))
	{
		/* Conservatively assume we will check all the columns */
		RowCompareExpr *rcexpr = (RowCompareExpr *) node;
		ListCell   *lc;

		foreach(lc, rcexpr->opnos)
		{
			Oid			opid = lfirst_oid(lc);

			add_function_cost(context->root, get_opcode(opid), NULL,
							  &context->total);
		}
	}
	else if (IsA(node, MinMaxExpr) ||
			 IsA(node, SQLValueFunction) ||
			 IsA(node, XmlExpr) ||
			 IsA(node, CoerceToDomain) ||
			 IsA(node, NextValueExpr) ||
			 IsA(node, JsonExpr))
	{
		/* Treat all these as having cost 1 */
		context->total.per_tuple += cpu_operator_cost;
	}
	else if (IsA(node, SubLink))
	{
		/* This routine should not be applied to un-planned expressions */
		elog(ERROR, "cannot handle unplanned sub-select");
	}
	else if (IsA(node, SubPlan))
	{
		/*
		 * A subplan node in an expression typically indicates that the
		 * subplan will be executed on each evaluation, so charge accordingly.
		 * (Sub-selects that can be executed as InitPlans have already been
		 * removed from the expression.)
		 */
		SubPlan    *subplan = (SubPlan *) node;

		context->total.startup += subplan->startup_cost;
		context->total.per_tuple += subplan->per_call_cost;

		/*
		 * We don't want to recurse into the testexpr, because it was already
		 * counted in the SubPlan node's costs.  So we're done.
		 */
		return false;
	}
	else if (IsA(node, AlternativeSubPlan))
	{
		/*
		 * Arbitrarily use the first alternative plan for costing.  (We should
		 * certainly only include one alternative, and we don't yet have
		 * enough information to know which one the executor is most likely to
		 * use.)
		 */
		AlternativeSubPlan *asplan = (AlternativeSubPlan *) node;

		return cost_qual_eval_walker((Node *) linitial(asplan->subplans),
									 context);
	}
	else if (IsA(node, PlaceHolderVar))
	{
		/*
		 * A PlaceHolderVar should be given cost zero when considering general
		 * expression evaluation costs.  The expense of doing the contained
		 * expression is charged as part of the tlist eval costs of the scan
		 * or join where the PHV is first computed (see set_rel_width and
		 * add_placeholders_to_joinrel).  If we charged it again here, we'd be
		 * double-counting the cost for each level of plan that the PHV
		 * bubbles up through.  Hence, return without recursing into the
		 * phexpr.
		 */
		return false;
	}

	/* recurse into children */
	return expression_tree_walker(node, cost_qual_eval_walker, context);
}

/*
 * get_restriction_qual_cost
 *	  Compute evaluation costs of a baserel's restriction quals, plus any
 *	  movable join quals that have been pushed down to the scan.
 *	  Results are returned into *qpqual_cost.
 *
 * This is a convenience subroutine that works for seqscans and other cases
 * where all the given quals will be evaluated the hard way.  It's not useful
 * for cost_index(), for example, where the index machinery takes care of
 * some of the quals.  We assume baserestrictcost was previously set by
 * set_baserel_size_estimates().
 */
static void
get_restriction_qual_cost(PlannerInfo *root, RelOptInfo *baserel,
						  ParamPathInfo *param_info,
						  QualCost *qpqual_cost)
{
	if (param_info)
	{
		/* Include costs of pushed-down clauses */
		cost_qual_eval(qpqual_cost, param_info->ppi_clauses, root);

		qpqual_cost->startup += baserel->baserestrictcost.startup;
		qpqual_cost->per_tuple += baserel->baserestrictcost.per_tuple;
	}
	else
		*qpqual_cost = baserel->baserestrictcost;
}


/*
 * compute_semi_anti_join_factors
 *	  Estimate how much of the inner input a SEMI, ANTI, or inner_unique join
 *	  can be expected to scan.
 *
 * In a hash or nestloop SEMI/ANTI join, the executor will stop scanning
 * inner rows as soon as it finds a match to the current outer row.
 * The same happens if we have detected the inner rel is unique.
 * We should therefore adjust some of the cost components for this effect.
 * This function computes some estimates needed for these adjustments.
 * These estimates will be the same regardless of the particular paths used
 * for the outer and inner relation, so we compute these once and then pass
 * them to all the join cost estimation functions.
 *
 * Input parameters:
 *	joinrel: join relation under consideration
 *	outerrel: outer relation under consideration
 *	innerrel: inner relation under consideration
 *	jointype: if not JOIN_SEMI or JOIN_ANTI, we assume it's inner_unique
 *	sjinfo: SpecialJoinInfo relevant to this join
 *	restrictlist: join quals
 * Output parameters:
 *	*semifactors is filled in (see pathnodes.h for field definitions)
 */
void
compute_semi_anti_join_factors(PlannerInfo *root,
							   RelOptInfo *joinrel,
							   RelOptInfo *outerrel,
							   RelOptInfo *innerrel,
							   JoinType jointype,
							   SpecialJoinInfo *sjinfo,
							   List *restrictlist,
							   SemiAntiJoinFactors *semifactors)
{
	Selectivity jselec;
	Selectivity nselec;
	Selectivity avgmatch;
	SpecialJoinInfo norm_sjinfo;
	List	   *joinquals;
	ListCell   *l;

	SpecialJoinInfo yb_dummy_sjinfo;
	SpecialJoinInfo *yb_jselec_sjinfo = sjinfo;

	/*
	 * In an ANTI join, we must ignore clauses that are "pushed down", since
	 * those won't affect the match logic.  In a SEMI join, we do not
	 * distinguish joinquals from "pushed down" quals, so just use the whole
	 * restrictinfo list.  For other outer join types, we should consider only
	 * non-pushed-down quals, so that this devolves to an IS_OUTER_JOIN check.
	 */
	if (IS_OUTER_JOIN(jointype))
	{
		joinquals = NIL;
		foreach(l, restrictlist)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, l);

			if (!RINFO_IS_PUSHED_DOWN(rinfo, joinrel->relids))
				joinquals = lappend(joinquals, rinfo);
		}
	}
	else
		joinquals = restrictlist;

	/*
	 * YB: eqjoinsel() takes the join type from sjinfo; its jointype argument
	 * is unused.  So unless sjinfo is a SEMI or ANTI join's, jselec is
	 * estimated with a dummy semijoin of outerrel to innerrel: the sjinfo of
	 * an inner_unique join describes an inner or outer join and would give
	 * that join's own selectivity, not the fraction of outer rows that have
	 * a match.  A SEMI or ANTI sjinfo is passed as is, because it already
	 * gives the semijoin selectivity, measured on the semijoin's LHS
	 * whichever side the path puts outer.
	 */
	if (sjinfo == NULL ||
		(sjinfo->jointype != JOIN_SEMI && sjinfo->jointype != JOIN_ANTI))
	{
		init_dummy_sjinfo(&yb_dummy_sjinfo, outerrel->relids,
						  innerrel->relids);
		yb_dummy_sjinfo.jointype =
			(jointype == JOIN_ANTI) ? JOIN_ANTI : JOIN_SEMI;
		yb_jselec_sjinfo = &yb_dummy_sjinfo;
	}

	/*
	 * Get the JOIN_SEMI or JOIN_ANTI selectivity of the join clauses.
	 */
	jselec = clauselist_selectivity(root,
									joinquals,
									0,
									(jointype == JOIN_ANTI) ? JOIN_ANTI : JOIN_SEMI,
									yb_jselec_sjinfo);

	/*
	 * Also get the normal inner-join selectivity of the join clauses.
	 */
	init_dummy_sjinfo(&norm_sjinfo, outerrel->relids, innerrel->relids);

	nselec = clauselist_selectivity(root,
									joinquals,
									0,
									JOIN_INNER,
									&norm_sjinfo);

	/* Avoid leaking a lot of ListCells */
	if (IS_OUTER_JOIN(jointype))
		list_free(joinquals);

	/*
	 * jselec can be interpreted as the fraction of outer-rel rows that have
	 * any matches (this is true for both SEMI and ANTI cases).  And nselec is
	 * the fraction of the Cartesian product that matches.  So, the average
	 * number of matches for each outer-rel row that has at least one match is
	 * nselec * inner_rows / jselec.
	 *
	 * Note: it is correct to use the inner rel's "rows" count here, even
	 * though we might later be considering a parameterized inner path with
	 * fewer rows.  This is because we have included all the join clauses in
	 * the selectivity estimate.
	 */
	if (jselec > 0)				/* protect against zero divide */
	{
		avgmatch = nselec * innerrel->rows / jselec;
		/* Clamp to sane range */
		avgmatch = Max(1.0, avgmatch);
	}
	else
		avgmatch = 1.0;

	semifactors->outer_match_frac = jselec;
	semifactors->match_count = avgmatch;
}

static List *
yb_get_bnl_extra_quals(JoinPath *joinpath)
{
	bool		yb_is_batched = yb_is_outer_inner_batched(joinpath->outerjoinpath,
														  joinpath->innerjoinpath);

	if (!yb_is_batched)
		return joinpath->joinrestrictinfo;

	List	   *bnl_extra_quals = NULL;
	ListCell   *lc;

	foreach(lc, joinpath->joinrestrictinfo)
	{
		RestrictInfo *rinfo = (RestrictInfo *) lfirst(lc);

		if (!yb_can_batch_rinfo(rinfo, joinpath->outerjoinpath->parent->relids,
								joinpath->innerjoinpath->parent->relids))
			bnl_extra_quals = lappend(bnl_extra_quals, rinfo);
	}
	return bnl_extra_quals;
}

/*
 * has_indexed_join_quals
 *	  Check whether all the joinquals of a nestloop join are used as
 *	  inner index quals.
 *
 * If the inner path of a SEMI/ANTI join is an indexscan (including bitmap
 * indexscan) that uses all the joinquals as indexquals, we can assume that an
 * unmatched outer tuple is cheap to process, whereas otherwise it's probably
 * expensive.
 */
static bool
has_indexed_join_quals(NestPath *path)
{
	JoinPath   *joinpath = &path->jpath;
	Relids		joinrelids = joinpath->path.parent->relids;
	Path	   *innerpath = joinpath->innerjoinpath;
	List	   *indexclauses;
	bool		found_one;
	ListCell   *lc;

	/* If join still has quals to evaluate, it's not fast */
	/*
	 * YB: Technically, we can remove the first condition as it is redundant
	 * with the second. However, keeping it around to aid those who are merging
	 * future PG code.
	 */
	if (joinpath->joinrestrictinfo != NIL &&
		yb_get_bnl_extra_quals(joinpath))
		return false;
	/* Nor if the inner path isn't parameterized at all */
	if (innerpath->param_info == NULL)
		return false;

	/* Find the indexclauses list for the inner scan */
	switch (innerpath->pathtype)
	{
		case T_IndexScan:
		case T_IndexOnlyScan:
			indexclauses = ((IndexPath *) innerpath)->indexclauses;
			break;
		case T_BitmapHeapScan:
			{
				/* Accept only a simple bitmap scan, not AND/OR cases */
				Path	   *bmqual = ((BitmapHeapPath *) innerpath)->bitmapqual;

				if (IsA(bmqual, IndexPath))
					indexclauses = ((IndexPath *) bmqual)->indexclauses;
				else
					return false;
				break;
			}
		case T_YbBitmapTableScan:
			{
				/* Accept only a simple bitmap scan, not AND/OR cases */
				Path	   *bmqual = ((YbBitmapTablePath *) innerpath)->bitmapqual;

				if (IsA(bmqual, IndexPath))
					indexclauses = ((IndexPath *) bmqual)->indexclauses;
				else
					return false;
				break;
			}
		default:

			/*
			 * If it's not a simple indexscan, it probably doesn't run quickly
			 * for zero rows out, even if it's a parameterized path using all
			 * the joinquals.
			 */
			return false;
	}

	/*
	 * Examine the inner path's param clauses.  Any that are from the outer
	 * path must be found in the indexclauses list, either exactly or in an
	 * equivalent form generated by equivclass.c.  Also, we must find at least
	 * one such clause, else it's a clauseless join which isn't fast.
	 */
	found_one = false;
	foreach(lc, innerpath->param_info->ppi_clauses)
	{
		RestrictInfo *rinfo = (RestrictInfo *) lfirst(lc);

		if (join_clause_is_movable_into(rinfo,
										innerpath->parent->relids,
										joinrelids))
		{
			if (!is_redundant_with_indexclauses(rinfo, indexclauses))
				return false;
			found_one = true;
		}
	}
	return found_one;
}


/*
 * approx_tuple_count
 *		Quick-and-dirty estimation of the number of join rows passing
 *		a set of qual conditions.
 *
 * The quals can be either an implicitly-ANDed list of boolean expressions,
 * or a list of RestrictInfo nodes (typically the latter).
 *
 * We intentionally compute the selectivity under JOIN_INNER rules, even
 * if it's some type of outer join.  This is appropriate because we are
 * trying to figure out how many tuples pass the initial merge or hash
 * join step.
 *
 * This is quick-and-dirty because we bypass clauselist_selectivity, and
 * simply multiply the independent clause selectivities together.  Now
 * clauselist_selectivity often can't do any better than that anyhow, but
 * for some situations (such as range constraints) it is smarter.  However,
 * we can't effectively cache the results of clauselist_selectivity, whereas
 * the individual clause selectivities can be and are cached.
 *
 * Since we are only using the results to estimate how many potential
 * output tuples are generated and passed through qpqual checking, it
 * seems OK to live with the approximation.
 */
static double
approx_tuple_count(PlannerInfo *root, JoinPath *path, List *quals)
{
	double		tuples;
	double		outer_tuples = path->outerjoinpath->rows;
	double		inner_tuples = path->innerjoinpath->rows;
	SpecialJoinInfo sjinfo;
	Selectivity selec = 1.0;
	ListCell   *l;

	/*
	 * Make up a SpecialJoinInfo for JOIN_INNER semantics.
	 */
	init_dummy_sjinfo(&sjinfo, path->outerjoinpath->parent->relids,
					  path->innerjoinpath->parent->relids);

	/* Get the approximate selectivity */
	foreach(l, quals)
	{
		Node	   *qual = (Node *) lfirst(l);

		/* Note that clause_selectivity will be able to cache its result */
		selec *= clause_selectivity(root, qual, 0, JOIN_INNER, &sjinfo);
	}

	/* Apply it to the input relation sizes */
	tuples = selec * outer_tuples * inner_tuples;

	return clamp_row_est(tuples);
}


/*
 * set_baserel_size_estimates
 *		Set the size estimates for the given base relation.
 *
 * The rel's targetlist and restrictinfo list must have been constructed
 * already, and rel->tuples must be set.
 *
 * We set the following fields of the rel node:
 *	rows: the estimated number of output tuples (after applying
 *		  restriction clauses).
 *	width: the estimated average output tuple width in bytes.
 *	baserestrictcost: estimated cost of evaluating baserestrictinfo clauses.
 */
void
set_baserel_size_estimates(PlannerInfo *root, RelOptInfo *rel)
{
	double		nrows;

	/* Should only be applied to base relations */
	Assert(rel->relid > 0);

	nrows = rel->tuples *
		clauselist_selectivity(root,
							   rel->baserestrictinfo,
							   0,
							   JOIN_INNER,
							   NULL);

	rel->rows = clamp_row_est(nrows);

	cost_qual_eval(&rel->baserestrictcost, rel->baserestrictinfo, root);

	set_rel_width(root, rel);
}

/*
 * get_parameterized_baserel_size
 *		Make a size estimate for a parameterized scan of a base relation.
 *
 * 'param_clauses' lists the additional join clauses to be used.
 *
 * set_baserel_size_estimates must have been applied already.
 */
double
get_parameterized_baserel_size(PlannerInfo *root, RelOptInfo *rel,
							   List *param_clauses)
{
	List	   *allclauses;
	double		nrows;

	/*
	 * Estimate the number of rows returned by the parameterized scan, knowing
	 * that it will apply all the extra join clauses as well as the rel's own
	 * restriction clauses.  Note that we force the clauses to be treated as
	 * non-join clauses during selectivity estimation.
	 */
	allclauses = list_concat_copy(param_clauses, rel->baserestrictinfo);
	nrows = rel->tuples *
		clauselist_selectivity(root,
							   allclauses,
							   rel->relid,	/* do not use 0! */
							   JOIN_INNER,
							   NULL);
	nrows = clamp_row_est(nrows);
	/* For safety, make sure result is not more than the base estimate */
	if (nrows > rel->rows)
		nrows = rel->rows;
	return nrows;
}

/*
 * set_joinrel_size_estimates
 *		Set the size estimates for the given join relation.
 *
 * The rel's targetlist must have been constructed already, and a
 * restriction clause list that matches the given component rels must
 * be provided.
 *
 * Since there is more than one way to make a joinrel for more than two
 * base relations, the results we get here could depend on which component
 * rel pair is provided.  In theory we should get the same answers no matter
 * which pair is provided; in practice, since the selectivity estimation
 * routines don't handle all cases equally well, we might not.  But there's
 * not much to be done about it.  (Would it make sense to repeat the
 * calculations for each pair of input rels that's encountered, and somehow
 * average the results?  Probably way more trouble than it's worth, and
 * anyway we must keep the rowcount estimate the same for all paths for the
 * joinrel.)
 *
 * We set only the rows field here.  The reltarget field was already set by
 * build_joinrel_tlist, and baserestrictcost is not used for join rels.
 */
void
set_joinrel_size_estimates(PlannerInfo *root, RelOptInfo *rel,
						   RelOptInfo *outer_rel,
						   RelOptInfo *inner_rel,
						   SpecialJoinInfo *sjinfo,
						   List *restrictlist)
{
	rel->rows = calc_joinrel_size_estimate(root,
										   rel,
										   outer_rel,
										   inner_rel,
										   outer_rel->rows,
										   inner_rel->rows,
										   sjinfo,
										   restrictlist);
}

/*
 * get_parameterized_joinrel_size
 *		Make a size estimate for a parameterized scan of a join relation.
 *
 * 'rel' is the joinrel under consideration.
 * 'outer_path', 'inner_path' are (probably also parameterized) Paths that
 *		produce the relations being joined.
 * 'sjinfo' is any SpecialJoinInfo relevant to this join.
 * 'restrict_clauses' lists the join clauses that need to be applied at the
 * join node (including any movable clauses that were moved down to this join,
 * and not including any movable clauses that were pushed down into the
 * child paths).
 *
 * set_joinrel_size_estimates must have been applied already.
 */
double
get_parameterized_joinrel_size(PlannerInfo *root, RelOptInfo *rel,
							   Path *outer_path,
							   Path *inner_path,
							   SpecialJoinInfo *sjinfo,
							   List *restrict_clauses)
{
	double		nrows;

	/*
	 * Estimate the number of rows returned by the parameterized join as the
	 * sizes of the input paths times the selectivity of the clauses that have
	 * ended up at this join node.
	 *
	 * As with set_joinrel_size_estimates, the rowcount estimate could depend
	 * on the pair of input paths provided, though ideally we'd get the same
	 * estimate for any pair with the same parameterization.
	 */
	nrows = calc_joinrel_size_estimate(root,
									   rel,
									   outer_path->parent,
									   inner_path->parent,
									   outer_path->rows,
									   inner_path->rows,
									   sjinfo,
									   restrict_clauses);
	/* For safety, make sure result is not more than the base estimate */
	if (nrows > rel->rows)
		nrows = rel->rows;
	return nrows;
}

/*
 * calc_joinrel_size_estimate
 *		Workhorse for set_joinrel_size_estimates and
 *		get_parameterized_joinrel_size.
 *
 * outer_rel/inner_rel are the relations being joined, but they should be
 * assumed to have sizes outer_rows/inner_rows; those numbers might be less
 * than what rel->rows says, when we are considering parameterized paths.
 */
static double
calc_joinrel_size_estimate(PlannerInfo *root,
						   RelOptInfo *joinrel,
						   RelOptInfo *outer_rel,
						   RelOptInfo *inner_rel,
						   double outer_rows,
						   double inner_rows,
						   SpecialJoinInfo *sjinfo,
						   List *restrictlist)
{
	JoinType	jointype = sjinfo->jointype;
	Selectivity fkselec;
	Selectivity jselec;
	Selectivity pselec;
	double		nrows;

	/*
	 * Compute joinclause selectivity.  Note that we are only considering
	 * clauses that become restriction clauses at this join level; we are not
	 * double-counting them because they were not considered in estimating the
	 * sizes of the component rels.
	 *
	 * First, see whether any of the joinclauses can be matched to known FK
	 * constraints.  If so, drop those clauses from the restrictlist, and
	 * instead estimate their selectivity using FK semantics.  (We do this
	 * without regard to whether said clauses are local or "pushed down".
	 * Probably, an FK-matching clause could never be seen as pushed down at
	 * an outer join, since it would be strict and hence would be grounds for
	 * join strength reduction.)  fkselec gets the net selectivity for
	 * FK-matching clauses, or 1.0 if there are none.
	 */
	fkselec = get_foreign_key_join_selectivity(root,
											   outer_rel->relids,
											   inner_rel->relids,
											   sjinfo,
											   &restrictlist);

	/*
	 * For an outer join, we have to distinguish the selectivity of the join's
	 * own clauses (JOIN/ON conditions) from any clauses that were "pushed
	 * down".  For inner joins we just count them all as joinclauses.
	 */
	if (IS_OUTER_JOIN(jointype))
	{
		List	   *joinquals = NIL;
		List	   *pushedquals = NIL;
		ListCell   *l;

		/* Grovel through the clauses to separate into two lists */
		foreach(l, restrictlist)
		{
			RestrictInfo *rinfo = lfirst_node(RestrictInfo, l);

			if (RINFO_IS_PUSHED_DOWN(rinfo, joinrel->relids))
				pushedquals = lappend(pushedquals, rinfo);
			else
				joinquals = lappend(joinquals, rinfo);
		}

		/* Get the separate selectivities */
		jselec = clauselist_selectivity(root,
										joinquals,
										0,
										jointype,
										sjinfo);
		pselec = clauselist_selectivity(root,
										pushedquals,
										0,
										jointype,
										sjinfo);

		/* Avoid leaking a lot of ListCells */
		list_free(joinquals);
		list_free(pushedquals);
	}
	else
	{
		jselec = clauselist_selectivity(root,
										restrictlist,
										0,
										jointype,
										sjinfo);
		pselec = 0.0;			/* not used, keep compiler quiet */
	}

	/*
	 * Basically, we multiply size of Cartesian product by selectivity.
	 *
	 * If we are doing an outer join, take that into account: the joinqual
	 * selectivity has to be clamped using the knowledge that the output must
	 * be at least as large as the non-nullable input.  However, any
	 * pushed-down quals are applied after the outer join, so their
	 * selectivity applies fully.
	 *
	 * For JOIN_SEMI and JOIN_ANTI, the selectivity is defined as the fraction
	 * of LHS rows that have matches, and we apply that straightforwardly.
	 */
	switch (jointype)
	{
		case JOIN_INNER:
			nrows = outer_rows * inner_rows * fkselec * jselec;
			/* pselec not used */
			break;
		case JOIN_LEFT:
			nrows = outer_rows * inner_rows * fkselec * jselec;
			if (nrows < outer_rows)
				nrows = outer_rows;
			nrows *= pselec;
			break;
		case JOIN_FULL:
			nrows = outer_rows * inner_rows * fkselec * jselec;
			if (nrows < outer_rows)
				nrows = outer_rows;
			if (nrows < inner_rows)
				nrows = inner_rows;
			nrows *= pselec;
			break;
		case JOIN_SEMI:
			nrows = outer_rows * fkselec * jselec;
			/* pselec not used */
			break;
		case JOIN_ANTI:
			nrows = outer_rows * (1.0 - fkselec * jselec);
			nrows *= pselec;
			break;
		default:
			/* other values not expected here */
			elog(ERROR, "unrecognized join type: %d", (int) jointype);
			nrows = 0;			/* keep compiler quiet */
			break;
	}

	return clamp_row_est(nrows);
}

/*
 * get_foreign_key_join_selectivity
 *		Estimate join selectivity for foreign-key-related clauses.
 *
 * Remove any clauses that can be matched to FK constraints from *restrictlist,
 * and return a substitute estimate of their selectivity.  1.0 is returned
 * when there are no such clauses.
 *
 * The reason for treating such clauses specially is that we can get better
 * estimates this way than by relying on clauselist_selectivity(), especially
 * for multi-column FKs where that function's assumption that the clauses are
 * independent falls down badly.  But even with single-column FKs, we may be
 * able to get a better answer when the pg_statistic stats are missing or out
 * of date.
 */
static Selectivity
get_foreign_key_join_selectivity(PlannerInfo *root,
								 Relids outer_relids,
								 Relids inner_relids,
								 SpecialJoinInfo *sjinfo,
								 List **restrictlist)
{
	Selectivity fkselec = 1.0;
	JoinType	jointype = sjinfo->jointype;
	List	   *worklist = *restrictlist;
	ListCell   *lc;

	/* Consider each FK constraint that is known to match the query */
	foreach(lc, root->fkey_list)
	{
		ForeignKeyOptInfo *fkinfo = (ForeignKeyOptInfo *) lfirst(lc);
		bool		ref_is_outer;
		List	   *removedlist;
		ListCell   *cell;

		/*
		 * This FK is not relevant unless it connects a baserel on one side of
		 * this join to a baserel on the other side.
		 */
		if (bms_is_member(fkinfo->con_relid, outer_relids) &&
			bms_is_member(fkinfo->ref_relid, inner_relids))
			ref_is_outer = false;
		else if (bms_is_member(fkinfo->ref_relid, outer_relids) &&
				 bms_is_member(fkinfo->con_relid, inner_relids))
			ref_is_outer = true;
		else
			continue;

		/*
		 * If we're dealing with a semi/anti join, and the FK's referenced
		 * relation is on the outside, then knowledge of the FK doesn't help
		 * us figure out what we need to know (which is the fraction of outer
		 * rows that have matches).  On the other hand, if the referenced rel
		 * is on the inside, then all outer rows must have matches in the
		 * referenced table (ignoring nulls).  But any restriction or join
		 * clauses that filter that table will reduce the fraction of matches.
		 * We can account for restriction clauses, but it's too hard to guess
		 * how many table rows would get through a join that's inside the RHS.
		 * Hence, if either case applies, punt and ignore the FK.
		 */
		if ((jointype == JOIN_SEMI || jointype == JOIN_ANTI) &&
			(ref_is_outer || bms_membership(inner_relids) != BMS_SINGLETON))
			continue;

		/*
		 * Modify the restrictlist by removing clauses that match the FK (and
		 * putting them into removedlist instead).  It seems unsafe to modify
		 * the originally-passed List structure, so we make a shallow copy the
		 * first time through.
		 */
		if (worklist == *restrictlist)
			worklist = list_copy(worklist);

		removedlist = NIL;
		foreach(cell, worklist)
		{
			RestrictInfo *rinfo = (RestrictInfo *) lfirst(cell);
			bool		remove_it = false;
			int			i;

			/* Drop this clause if it matches any column of the FK */
			for (i = 0; i < fkinfo->nkeys; i++)
			{
				if (rinfo->parent_ec)
				{
					/*
					 * EC-derived clauses can only match by EC.  It is okay to
					 * consider any clause derived from the same EC as
					 * matching the FK: even if equivclass.c chose to generate
					 * a clause equating some other pair of Vars, it could
					 * have generated one equating the FK's Vars.  So for
					 * purposes of estimation, we can act as though it did so.
					 *
					 * Note: checking parent_ec is a bit of a cheat because
					 * there are EC-derived clauses that don't have parent_ec
					 * set; but such clauses must compare expressions that
					 * aren't just Vars, so they cannot match the FK anyway.
					 */
					if (fkinfo->eclass[i] == rinfo->parent_ec)
					{
						remove_it = true;
						break;
					}
				}
				else
				{
					/*
					 * Otherwise, see if rinfo was previously matched to FK as
					 * a "loose" clause.
					 */
					if (list_member_ptr(fkinfo->rinfos[i], rinfo))
					{
						remove_it = true;
						break;
					}
				}
			}
			if (remove_it)
			{
				worklist = foreach_delete_current(worklist, cell);
				removedlist = lappend(removedlist, rinfo);
			}
		}

		/*
		 * If we failed to remove all the matching clauses we expected to
		 * find, chicken out and ignore this FK; applying its selectivity
		 * might result in double-counting.  Put any clauses we did manage to
		 * remove back into the worklist.
		 *
		 * Since the matching clauses are known not outerjoin-delayed, they
		 * would normally have appeared in the initial joinclause list.  If we
		 * didn't find them, there are two possibilities:
		 *
		 * 1. If the FK match is based on an EC that is ec_has_const, it won't
		 * have generated any join clauses at all.  We discount such ECs while
		 * checking to see if we have "all" the clauses.  (Below, we'll adjust
		 * the selectivity estimate for this case.)
		 *
		 * 2. The clauses were matched to some other FK in a previous
		 * iteration of this loop, and thus removed from worklist.  (A likely
		 * case is that two FKs are matched to the same EC; there will be only
		 * one EC-derived clause in the initial list, so the first FK will
		 * consume it.)  Applying both FKs' selectivity independently risks
		 * underestimating the join size; in particular, this would undo one
		 * of the main things that ECs were invented for, namely to avoid
		 * double-counting the selectivity of redundant equality conditions.
		 * Later we might think of a reasonable way to combine the estimates,
		 * but for now, just punt, since this is a fairly uncommon situation.
		 */
		if (removedlist == NIL ||
			list_length(removedlist) !=
			(fkinfo->nmatched_ec - fkinfo->nconst_ec + fkinfo->nmatched_ri))
		{
			worklist = list_concat(worklist, removedlist);
			continue;
		}

		/*
		 * Finally we get to the payoff: estimate selectivity using the
		 * knowledge that each referencing row will match exactly one row in
		 * the referenced table.
		 *
		 * XXX that's not true in the presence of nulls in the referencing
		 * column(s), so in principle we should derate the estimate for those.
		 * However (1) if there are any strict restriction clauses for the
		 * referencing column(s) elsewhere in the query, derating here would
		 * be double-counting the null fraction, and (2) it's not very clear
		 * how to combine null fractions for multiple referencing columns. So
		 * we do nothing for now about correcting for nulls.
		 *
		 * XXX another point here is that if either side of an FK constraint
		 * is an inheritance parent, we estimate as though the constraint
		 * covers all its children as well.  This is not an unreasonable
		 * assumption for a referencing table, ie the user probably applied
		 * identical constraints to all child tables (though perhaps we ought
		 * to check that).  But it's not possible to have done that for a
		 * referenced table.  Fortunately, precisely because that doesn't
		 * work, it is uncommon in practice to have an FK referencing a parent
		 * table.  So, at least for now, disregard inheritance here.
		 */
		if (jointype == JOIN_SEMI || jointype == JOIN_ANTI)
		{
			/*
			 * For JOIN_SEMI and JOIN_ANTI, we only get here when the FK's
			 * referenced table is exactly the inside of the join.  The join
			 * selectivity is defined as the fraction of LHS rows that have
			 * matches.  The FK implies that every LHS row has a match *in the
			 * referenced table*; but any restriction clauses on it will
			 * reduce the number of matches.  Hence we take the join
			 * selectivity as equal to the selectivity of the table's
			 * restriction clauses, which is rows / tuples; but we must guard
			 * against tuples == 0.
			 */
			RelOptInfo *ref_rel = find_base_rel(root, fkinfo->ref_relid);
			double		ref_tuples = Max(ref_rel->tuples, 1.0);

			fkselec *= ref_rel->rows / ref_tuples;
		}
		else
		{
			/*
			 * Otherwise, selectivity is exactly 1/referenced-table-size; but
			 * guard against tuples == 0.  Note we should use the raw table
			 * tuple count, not any estimate of its filtered or joined size.
			 */
			RelOptInfo *ref_rel = find_base_rel(root, fkinfo->ref_relid);
			double		ref_tuples = Max(ref_rel->tuples, 1.0);

			fkselec *= 1.0 / ref_tuples;
		}

		/*
		 * If any of the FK columns participated in ec_has_const ECs, then
		 * equivclass.c will have generated "var = const" restrictions for
		 * each side of the join, thus reducing the sizes of both input
		 * relations.  Taking the fkselec at face value would amount to
		 * double-counting the selectivity of the constant restriction for the
		 * referencing Var.  Hence, look for the restriction clause(s) that
		 * were applied to the referencing Var(s), and divide out their
		 * selectivity to correct for this.
		 */
		if (fkinfo->nconst_ec > 0)
		{
			for (int i = 0; i < fkinfo->nkeys; i++)
			{
				EquivalenceClass *ec = fkinfo->eclass[i];

				if (ec && ec->ec_has_const)
				{
					EquivalenceMember *em = fkinfo->fk_eclass_member[i];
					RestrictInfo *rinfo = find_derived_clause_for_ec_member(root,
																			ec,
																			em);

					if (rinfo)
					{
						Selectivity s0;

						s0 = clause_selectivity(root,
												(Node *) rinfo,
												0,
												jointype,
												sjinfo);
						if (s0 > 0)
							fkselec /= s0;
					}
				}
			}
		}
	}

	*restrictlist = worklist;
	CLAMP_PROBABILITY(fkselec);
	return fkselec;
}

/*
 * set_subquery_size_estimates
 *		Set the size estimates for a base relation that is a subquery.
 *
 * The rel's targetlist and restrictinfo list must have been constructed
 * already, and the Paths for the subquery must have been completed.
 * We look at the subquery's PlannerInfo to extract data.
 *
 * We set the same fields as set_baserel_size_estimates.
 */
void
set_subquery_size_estimates(PlannerInfo *root, RelOptInfo *rel)
{
	PlannerInfo *subroot = rel->subroot;
	RelOptInfo *sub_final_rel;
	ListCell   *lc;

	/* Should only be applied to base relations that are subqueries */
	Assert(rel->relid > 0);
	Assert(planner_rt_fetch(rel->relid, root)->rtekind == RTE_SUBQUERY);

	/*
	 * Copy raw number of output rows from subquery.  All of its paths should
	 * have the same output rowcount, so just look at cheapest-total.
	 */
	sub_final_rel = fetch_upper_rel(subroot, UPPERREL_FINAL, NULL);
	rel->tuples = sub_final_rel->cheapest_total_path->rows;

	/*
	 * Compute per-output-column width estimates by examining the subquery's
	 * targetlist.  For any output that is a plain Var, get the width estimate
	 * that was made while planning the subquery.  Otherwise, we leave it to
	 * set_rel_width to fill in a datatype-based default estimate.
	 */
	foreach(lc, subroot->parse->targetList)
	{
		TargetEntry *te = lfirst_node(TargetEntry, lc);
		Node	   *texpr = (Node *) te->expr;
		int32		item_width = 0;

		/* junk columns aren't visible to upper query */
		if (te->resjunk)
			continue;

		/*
		 * The subquery could be an expansion of a view that's had columns
		 * added to it since the current query was parsed, so that there are
		 * non-junk tlist columns in it that don't correspond to any column
		 * visible at our query level.  Ignore such columns.
		 */
		if (te->resno < rel->min_attr || te->resno > rel->max_attr)
			continue;

		/*
		 * XXX This currently doesn't work for subqueries containing set
		 * operations, because the Vars in their tlists are bogus references
		 * to the first leaf subquery, which wouldn't give the right answer
		 * even if we could still get to its PlannerInfo.
		 *
		 * Also, the subquery could be an appendrel for which all branches are
		 * known empty due to constraint exclusion, in which case
		 * set_append_rel_pathlist will have left the attr_widths set to zero.
		 *
		 * In either case, we just leave the width estimate zero until
		 * set_rel_width fixes it.
		 */
		if (IsA(texpr, Var) &&
			subroot->parse->setOperations == NULL)
		{
			Var		   *var = (Var *) texpr;
			RelOptInfo *subrel = find_base_rel(subroot, var->varno);

			item_width = subrel->attr_widths[var->varattno - subrel->min_attr];
		}
		rel->attr_widths[te->resno - rel->min_attr] = item_width;
	}

	/* Now estimate number of output rows, etc */
	set_baserel_size_estimates(root, rel);
}

/*
 * set_function_size_estimates
 *		Set the size estimates for a base relation that is a function call.
 *
 * The rel's targetlist and restrictinfo list must have been constructed
 * already.
 *
 * We set the same fields as set_baserel_size_estimates.
 */
void
set_function_size_estimates(PlannerInfo *root, RelOptInfo *rel)
{
	RangeTblEntry *rte;
	ListCell   *lc;

	/* Should only be applied to base relations that are functions */
	Assert(rel->relid > 0);
	rte = planner_rt_fetch(rel->relid, root);
	Assert(rte->rtekind == RTE_FUNCTION);

	/*
	 * Estimate number of rows the functions will return. The rowcount of the
	 * node is that of the largest function result.
	 */
	rel->tuples = 0;
	foreach(lc, rte->functions)
	{
		RangeTblFunction *rtfunc = (RangeTblFunction *) lfirst(lc);
		double		ntup = expression_returns_set_rows(root, rtfunc->funcexpr);

		if (ntup > rel->tuples)
			rel->tuples = ntup;
	}

	/* Now estimate number of output rows, etc */
	set_baserel_size_estimates(root, rel);
}

/*
 * set_function_size_estimates
 *		Set the size estimates for a base relation that is a function call.
 *
 * The rel's targetlist and restrictinfo list must have been constructed
 * already.
 *
 * We set the same fields as set_tablefunc_size_estimates.
 */
void
set_tablefunc_size_estimates(PlannerInfo *root, RelOptInfo *rel)
{
	/* Should only be applied to base relations that are functions */
	Assert(rel->relid > 0);
	Assert(planner_rt_fetch(rel->relid, root)->rtekind == RTE_TABLEFUNC);

	rel->tuples = 100;

	/* Now estimate number of output rows, etc */
	set_baserel_size_estimates(root, rel);
}

/*
 * set_values_size_estimates
 *		Set the size estimates for a base relation that is a values list.
 *
 * The rel's targetlist and restrictinfo list must have been constructed
 * already.
 *
 * We set the same fields as set_baserel_size_estimates.
 */
void
set_values_size_estimates(PlannerInfo *root, RelOptInfo *rel)
{
	RangeTblEntry *rte;

	/* Should only be applied to base relations that are values lists */
	Assert(rel->relid > 0);
	rte = planner_rt_fetch(rel->relid, root);
	Assert(rte->rtekind == RTE_VALUES);

	/*
	 * Estimate number of rows the values list will return. We know this
	 * precisely based on the list length (well, barring set-returning
	 * functions in list items, but that's a refinement not catered for
	 * anywhere else either).
	 */
	rel->tuples = list_length(rte->values_lists);

	/* Now estimate number of output rows, etc */
	set_baserel_size_estimates(root, rel);
}

/*
 * set_cte_size_estimates
 *		Set the size estimates for a base relation that is a CTE reference.
 *
 * The rel's targetlist and restrictinfo list must have been constructed
 * already, and we need an estimate of the number of rows returned by the CTE
 * (if a regular CTE) or the non-recursive term (if a self-reference).
 *
 * We set the same fields as set_baserel_size_estimates.
 */
void
set_cte_size_estimates(PlannerInfo *root, RelOptInfo *rel, double cte_rows)
{
	RangeTblEntry *rte;

	/* Should only be applied to base relations that are CTE references */
	Assert(rel->relid > 0);
	rte = planner_rt_fetch(rel->relid, root);
	Assert(rte->rtekind == RTE_CTE);

	if (rte->self_reference)
	{
		/*
		 * In a self-reference, we assume the average worktable size is a
		 * multiple of the nonrecursive term's size.  The best multiplier will
		 * vary depending on query "fan-out", so make its value adjustable.
		 */
		rel->tuples = clamp_row_est(recursive_worktable_factor * cte_rows);
	}
	else
	{
		/* Otherwise just believe the CTE's rowcount estimate */
		rel->tuples = cte_rows;
	}

	/* Now estimate number of output rows, etc */
	set_baserel_size_estimates(root, rel);
}

/*
 * set_namedtuplestore_size_estimates
 *		Set the size estimates for a base relation that is a tuplestore reference.
 *
 * The rel's targetlist and restrictinfo list must have been constructed
 * already.
 *
 * We set the same fields as set_baserel_size_estimates.
 */
void
set_namedtuplestore_size_estimates(PlannerInfo *root, RelOptInfo *rel)
{
	RangeTblEntry *rte;

	/* Should only be applied to base relations that are tuplestore references */
	Assert(rel->relid > 0);
	rte = planner_rt_fetch(rel->relid, root);
	Assert(rte->rtekind == RTE_NAMEDTUPLESTORE);

	/*
	 * Use the estimate provided by the code which is generating the named
	 * tuplestore.  In some cases, the actual number might be available; in
	 * others the same plan will be re-used, so a "typical" value might be
	 * estimated and used.
	 */
	rel->tuples = rte->enrtuples;
	if (rel->tuples < 0)
		rel->tuples = 1000;

	/* Now estimate number of output rows, etc */
	set_baserel_size_estimates(root, rel);
}

/*
 * set_result_size_estimates
 *		Set the size estimates for an RTE_RESULT base relation
 *
 * The rel's targetlist and restrictinfo list must have been constructed
 * already.
 *
 * We set the same fields as set_baserel_size_estimates.
 */
void
set_result_size_estimates(PlannerInfo *root, RelOptInfo *rel)
{
	/* Should only be applied to RTE_RESULT base relations */
	Assert(rel->relid > 0);
	Assert(planner_rt_fetch(rel->relid, root)->rtekind == RTE_RESULT);

	/* RTE_RESULT always generates a single row, natively */
	rel->tuples = 1;

	/* Now estimate number of output rows, etc */
	set_baserel_size_estimates(root, rel);
}

/*
 * set_foreign_size_estimates
 *		Set the size estimates for a base relation that is a foreign table.
 *
 * There is not a whole lot that we can do here; the foreign-data wrapper
 * is responsible for producing useful estimates.  We can do a decent job
 * of estimating baserestrictcost, so we set that, and we also set up width
 * using what will be purely datatype-driven estimates from the targetlist.
 * There is no way to do anything sane with the rows value, so we just put
 * a default estimate and hope that the wrapper can improve on it.  The
 * wrapper's GetForeignRelSize function will be called momentarily.
 *
 * The rel's targetlist and restrictinfo list must have been constructed
 * already.
 */
void
set_foreign_size_estimates(PlannerInfo *root, RelOptInfo *rel)
{
	/* Should only be applied to base relations */
	Assert(rel->relid > 0);

	rel->rows = 1000;			/* entirely bogus default estimate */

	cost_qual_eval(&rel->baserestrictcost, rel->baserestrictinfo, root);

	set_rel_width(root, rel);
}


/*
 * set_rel_width
 *		Set the estimated output width of a base relation.
 *
 * The estimated output width is the sum of the per-attribute width estimates
 * for the actually-referenced columns, plus any PHVs or other expressions
 * that have to be calculated at this relation.  This is the amount of data
 * we'd need to pass upwards in case of a sort, hash, etc.
 *
 * This function also sets reltarget->cost, so it's a bit misnamed now.
 *
 * NB: this works best on plain relations because it prefers to look at
 * real Vars.  For subqueries, set_subquery_size_estimates will already have
 * copied up whatever per-column estimates were made within the subquery,
 * and for other types of rels there isn't much we can do anyway.  We fall
 * back on (fairly stupid) datatype-based width estimates if we can't get
 * any better number.
 *
 * The per-attribute width estimates are cached for possible re-use while
 * building join relations or post-scan/join pathtargets.
 */
static void
set_rel_width(PlannerInfo *root, RelOptInfo *rel)
{
	Oid			reloid = planner_rt_fetch(rel->relid, root)->relid;
	int64		tuple_width = 0;
	bool		have_wholerow_var = false;
	ListCell   *lc;

	/* Vars are assumed to have cost zero, but other exprs do not */
	rel->reltarget->cost.startup = 0;
	rel->reltarget->cost.per_tuple = 0;

	foreach(lc, rel->reltarget->exprs)
	{
		Node	   *node = (Node *) lfirst(lc);

		/*
		 * Ordinarily, a Var in a rel's targetlist must belong to that rel;
		 * but there are corner cases involving LATERAL references where that
		 * isn't so.  If the Var has the wrong varno, fall through to the
		 * generic case (it doesn't seem worth the trouble to be any smarter).
		 */
		if (IsA(node, Var) &&
			((Var *) node)->varno == rel->relid)
		{
			Var		   *var = (Var *) node;
			int			ndx;
			int32		item_width;

			Assert(var->varattno >= rel->min_attr);
			Assert(var->varattno <= rel->max_attr);

			ndx = var->varattno - rel->min_attr;

			/*
			 * If it's a whole-row Var, we'll deal with it below after we have
			 * already cached as many attr widths as possible.
			 */
			if (var->varattno == 0)
			{
				have_wholerow_var = true;
				continue;
			}

			/*
			 * The width may have been cached already (especially if it's a
			 * subquery), so don't duplicate effort.
			 */
			if (rel->attr_widths[ndx] > 0)
			{
				tuple_width += rel->attr_widths[ndx];
				continue;
			}

			/* Try to get column width from statistics */
			if (reloid != InvalidOid && var->varattno > 0)
			{
				item_width = get_attavgwidth(reloid, var->varattno);
				if (item_width > 0)
				{
					rel->attr_widths[ndx] = item_width;
					tuple_width += item_width;
					continue;
				}
			}

			/*
			 * Not a plain relation, or can't find statistics for it. Estimate
			 * using just the type info.
			 */
			item_width = get_typavgwidth(var->vartype, var->vartypmod);
			Assert(item_width > 0);
			rel->attr_widths[ndx] = item_width;
			tuple_width += item_width;
		}
		else if (IsA(node, PlaceHolderVar))
		{
			/*
			 * We will need to evaluate the PHV's contained expression while
			 * scanning this rel, so be sure to include it in reltarget->cost.
			 */
			PlaceHolderVar *phv = (PlaceHolderVar *) node;
			PlaceHolderInfo *phinfo = find_placeholder_info(root, phv);
			QualCost	cost;

			tuple_width += phinfo->ph_width;
			cost_qual_eval_node(&cost, (Node *) phv->phexpr, root);
			rel->reltarget->cost.startup += cost.startup;
			rel->reltarget->cost.per_tuple += cost.per_tuple;
		}
		else
		{
			/*
			 * We could be looking at an expression pulled up from a subquery,
			 * or a ROW() representing a whole-row child Var, etc.  Do what we
			 * can using the expression type information.
			 */
			int32		item_width;
			QualCost	cost;

			item_width = get_typavgwidth(exprType(node), exprTypmod(node));
			Assert(item_width > 0);
			tuple_width += item_width;
			/* Not entirely clear if we need to account for cost, but do so */
			cost_qual_eval_node(&cost, node, root);
			rel->reltarget->cost.startup += cost.startup;
			rel->reltarget->cost.per_tuple += cost.per_tuple;
		}
	}

	/*
	 * If we have a whole-row reference, estimate its width as the sum of
	 * per-column widths plus heap tuple header overhead.
	 */
	if (have_wholerow_var)
	{
		int64		wholerow_width = MAXALIGN(SizeofHeapTupleHeader);

		if (reloid != InvalidOid)
		{
			/* Real relation, so estimate true tuple width */
			wholerow_width += get_relation_data_width(reloid,
													  rel->attr_widths - rel->min_attr);
		}
		else
		{
			/* Do what we can with info for a phony rel */
			AttrNumber	i;

			for (i = 1; i <= rel->max_attr; i++)
				wholerow_width += rel->attr_widths[i - rel->min_attr];
		}

		rel->attr_widths[0 - rel->min_attr] = clamp_width_est(wholerow_width);

		/*
		 * Include the whole-row Var as part of the output tuple.  Yes, that
		 * really is what happens at runtime.
		 */
		tuple_width += wholerow_width;
	}

	rel->reltarget->width = clamp_width_est(tuple_width);
}

/*
 * set_pathtarget_cost_width
 *		Set the estimated eval cost and output width of a PathTarget tlist.
 *
 * As a notational convenience, returns the same PathTarget pointer passed in.
 *
 * Most, though not quite all, uses of this function occur after we've run
 * set_rel_width() for base relations; so we can usually obtain cached width
 * estimates for Vars.  If we can't, fall back on datatype-based width
 * estimates.  Present early-planning uses of PathTargets don't need accurate
 * widths badly enough to justify going to the catalogs for better data.
 */
PathTarget *
set_pathtarget_cost_width(PlannerInfo *root, PathTarget *target)
{
	int64		tuple_width = 0;
	ListCell   *lc;

	/* Vars are assumed to have cost zero, but other exprs do not */
	target->cost.startup = 0;
	target->cost.per_tuple = 0;

	foreach(lc, target->exprs)
	{
		Node	   *node = (Node *) lfirst(lc);

		tuple_width += get_expr_width(root, node);

		/* For non-Vars, account for evaluation cost */
		if (!IsA(node, Var))
		{
			QualCost	cost;

			cost_qual_eval_node(&cost, node, root);
			target->cost.startup += cost.startup;
			target->cost.per_tuple += cost.per_tuple;
		}
	}

	target->width = clamp_width_est(tuple_width);

	return target;
}

/*
 * get_expr_width
 *		Estimate the width of the given expr attempting to use the width
 *		cached in a Var's owning RelOptInfo, else fallback on the type's
 *		average width when unable to or when the given Node is not a Var.
 */
static int32
get_expr_width(PlannerInfo *root, const Node *expr)
{
	int32		width;

	if (IsA(expr, Var))
	{
		const Var  *var = (const Var *) expr;

		/* We should not see any upper-level Vars here */
		Assert(var->varlevelsup == 0);

		/* Try to get data from RelOptInfo cache */
		if (!IS_SPECIAL_VARNO(var->varno) &&
			var->varno < root->simple_rel_array_size)
		{
			RelOptInfo *rel = root->simple_rel_array[var->varno];

			if (rel != NULL &&
				var->varattno >= rel->min_attr &&
				var->varattno <= rel->max_attr)
			{
				int			ndx = var->varattno - rel->min_attr;

				if (rel->attr_widths[ndx] > 0)
					return rel->attr_widths[ndx];
			}
		}

		/*
		 * No cached data available, so estimate using just the type info.
		 */
		width = get_typavgwidth(var->vartype, var->vartypmod);
		Assert(width > 0);

		return width;
	}

	width = get_typavgwidth(exprType(expr), exprTypmod(expr));
	Assert(width > 0);
	return width;
}

/*
 * relation_byte_size
 *	  Estimate the storage space in bytes for a given number of tuples
 *	  of a given width (size in bytes).
 */
static double
relation_byte_size(double tuples, int width)
{
	return tuples * (MAXALIGN(width) + MAXALIGN(SizeofHeapTupleHeader));
}

/*
 * page_size
 *	  Returns an estimate of the number of pages covered by a given
 *	  number of tuples of a given width (size in bytes).
 */
static double
page_size(double tuples, int width)
{
	return ceil(relation_byte_size(tuples, width) / BLCKSZ);
}

/*
 * Estimate the fraction of the work that each worker will do given the
 * number of workers budgeted for the path.
 */
static double
get_parallel_divisor(Path *path)
{
	double		parallel_divisor = path->parallel_workers;

	/*
	 * Early experience with parallel query suggests that when there is only
	 * one worker, the leader often makes a very substantial contribution to
	 * executing the parallel portion of the plan, but as more workers are
	 * added, it does less and less, because it's busy reading tuples from the
	 * workers and doing whatever non-parallel post-processing is needed.  By
	 * the time we reach 4 workers, the leader no longer makes a meaningful
	 * contribution.  Thus, for now, estimate that the leader spends 30% of
	 * its time servicing each worker, and the remainder executing the
	 * parallel plan.
	 */
	if (parallel_leader_participation)
	{
		double		leader_contribution;

		leader_contribution = 1.0 - (0.3 * path->parallel_workers);
		if (leader_contribution > 0)
			parallel_divisor += leader_contribution;
	}

	return parallel_divisor;
}

/*
 * compute_bitmap_pages
 *	  Estimate number of pages fetched from heap in a bitmap heap scan.
 *
 * 'baserel' is the relation to be scanned
 * 'bitmapqual' is a tree of IndexPaths, BitmapAndPaths, and BitmapOrPaths
 * 'loop_count' is the number of repetitions of the indexscan to factor into
 *		estimates of caching behavior
 *
 * If cost_p isn't NULL, the indexTotalCost estimate is returned in *cost_p.
 * If tuples_p isn't NULL, the tuples_fetched estimate is returned in *tuples_p.
 */
double
compute_bitmap_pages(PlannerInfo *root, RelOptInfo *baserel,
					 Path *bitmapqual, double loop_count,
					 Cost *cost_p, double *tuples_p)
{
	Cost		indexTotalCost;
	Selectivity indexSelectivity;
	double		T;
	double		pages_fetched;
	double		tuples_fetched;
	double		heap_pages;
	double		maxentries;

	/*
	 * Fetch total cost of obtaining the bitmap, as well as its total
	 * selectivity.
	 */
	cost_bitmap_tree_node(bitmapqual, &indexTotalCost, &indexSelectivity);

	/*
	 * Estimate number of main-table pages fetched.
	 */
	tuples_fetched = clamp_row_est(indexSelectivity * baserel->tuples);

	T = (baserel->pages > 1) ? (double) baserel->pages : 1.0;

	/*
	 * For a single scan, the number of heap pages that need to be fetched is
	 * the same as the Mackert and Lohman formula for the case T <= b (ie, no
	 * re-reads needed).
	 */
	pages_fetched = (2.0 * T * tuples_fetched) / (2.0 * T + tuples_fetched);

	/*
	 * Calculate the number of pages fetched from the heap.  Then based on
	 * current work_mem estimate get the estimated maxentries in the bitmap.
	 * (Note that we always do this calculation based on the number of pages
	 * that would be fetched in a single iteration, even if loop_count > 1.
	 * That's correct, because only that number of entries will be stored in
	 * the bitmap at one time.)
	 */
	heap_pages = Min(pages_fetched, baserel->pages);
	maxentries = tbm_calculate_entries(work_mem * (Size) 1024);

	if (loop_count > 1)
	{
		/*
		 * For repeated bitmap scans, scale up the number of tuples fetched in
		 * the Mackert and Lohman formula by the number of scans, so that we
		 * estimate the number of pages fetched by all the scans. Then
		 * pro-rate for one scan.
		 */
		pages_fetched = index_pages_fetched(tuples_fetched * loop_count,
											baserel->pages,
											get_indexpath_pages(bitmapqual),
											root);
		pages_fetched /= loop_count;
	}

	if (pages_fetched >= T)
		pages_fetched = T;
	else
		pages_fetched = ceil(pages_fetched);

	if (maxentries < heap_pages)
	{
		double		exact_pages;
		double		lossy_pages;

		/*
		 * Crude approximation of the number of lossy pages.  Because of the
		 * way tbm_lossify() is coded, the number of lossy pages increases
		 * very sharply as soon as we run short of memory; this formula has
		 * that property and seems to perform adequately in testing, but it's
		 * possible we could do better somehow.
		 */
		lossy_pages = Max(0, heap_pages - maxentries / 2);
		exact_pages = heap_pages - lossy_pages;

		/*
		 * If there are lossy pages then recompute the number of tuples
		 * processed by the bitmap heap node.  We assume here that the chance
		 * of a given tuple coming from an exact page is the same as the
		 * chance that a given page is exact.  This might not be true, but
		 * it's not clear how we can do any better.
		 */
		if (lossy_pages > 0)
			tuples_fetched =
				clamp_row_est(indexSelectivity *
							  (exact_pages / heap_pages) * baserel->tuples +
							  (lossy_pages / heap_pages) * baserel->tuples);
	}

	if (cost_p)
		*cost_p = indexTotalCost;
	if (tuples_p)
		*tuples_p = tuples_fetched;

	return pages_fetched;
}

/*
 * compute_gather_rows
 *	  Estimate number of rows for gather (merge) nodes.
 *
 * In a parallel plan, each worker's row estimate is determined by dividing the
 * total number of rows by parallel_divisor, which accounts for the leader's
 * contribution in addition to the number of workers.  Accordingly, when
 * estimating the number of rows for gather (merge) nodes, we multiply the rows
 * per worker by the same parallel_divisor to undo the division.
 */
double
compute_gather_rows(Path *path)
{
	Assert(path->parallel_workers > 0);

	return clamp_row_est(path->rows * get_parallel_divisor(path));
}

static Cost
yb_data_transfer_cost(Cardinality round_trips,
					  Cardinality data_size,
					  Cost roundtrip_cost,
					  Cost transfer_cost)
{
	/*
	 * yb_local_roundtrip_cost: DocDB - PG one way communication cost
	 * yb_local_transfer_cost: per MB data transfer cost
	 */
	return (roundtrip_cost * round_trips +
			transfer_cost * data_size / MEGA);
}

/*
 * yb_get_pagination_metrics
 *		Computes the page count and size based on the `yb_fetch_size_limit` and
 * `yb_fetch_row_limit` GUC parameter values.
 *  The `page_size` can be a NULL pointer.
 */
static void
yb_get_pagination_metrics(Cardinality result_tuples,
						  int32 result_width,
						  Cardinality *num_pages,
						  Cardinality *page_size)
{
	Cardinality	psize;

	if (yb_fetch_size_limit == 0 &&
		yb_fetch_row_limit == 0)
	{
		*num_pages = 1;
		psize = result_tuples * result_width;
	}
	else if (yb_fetch_size_limit > 0 &&
			 (yb_fetch_row_limit == 0 ||
			  result_width * yb_fetch_row_limit > yb_fetch_size_limit))
	{
		int			max_results_per_page = yb_fetch_size_limit / result_width;

		*num_pages = ceil(result_tuples / max_results_per_page);
		psize = fmin(result_tuples, max_results_per_page) * result_width;
	}
	else
	{
		*num_pages = ceil(result_tuples / yb_fetch_row_limit);
		psize = fmin(result_tuples, yb_fetch_row_limit) * result_width;
	}

	if (page_size)
		*page_size = psize;
}

/*
 * yb_get_relation_data_width
 *		Returns the tuple width of the relation.
 */
static int32
yb_get_relation_data_width(RelOptInfo *relinfo, Oid reloid)
{
	int32		baserel_tuple_width = 0;

	if (reloid != InvalidOid)
	{
		/* Real relation, so estimate true tuple width */
		baserel_tuple_width =
			get_relation_data_width(reloid,
									relinfo->attr_widths - relinfo->min_attr);
	}
	else
	{
		/* Do what we can with info for a phony rel */
		AttrNumber	i;

		for (i = 1; i <= relinfo->max_attr; i++)
			baserel_tuple_width +=
				relinfo->attr_widths[i - relinfo->min_attr];
	}
	baserel_tuple_width += HIDDEN_COLUMNS_SIZE;
	return baserel_tuple_width;
}

/*
 * yb_get_lsm_seek_cost
 * 	  Estimates the cost of looking up a key in the LSM Index
 *
 * We use a simplified time complexity formula for computing the cost of lookup
 * which deliberately overlooks some factors that affect performance because
 * currently we cannot accurately estimate the effect of those.
 * * We ignore the effect of multiple levels in LSM and assume the complexity of
 *   lookup is O(log(n)) where n is the number of keys.
 * * We ignore that DocDB can limit the number of SST files that need to be
 *   searched by looking at the filters and min/max values for various key
 *   columns in each SST file. We assume that each SST file must be searched.
 */
static Cost
yb_get_lsm_seek_cost(Cardinality num_tuples, int num_key_value_pairs_per_tuple,
					 int num_sst_files)
{
	Cost		seek_cost;

	seek_cost = (log2(num_tuples * num_key_value_pairs_per_tuple) *
				 num_sst_files * yb_seek_cost_factor * cpu_operator_cost);
	return seek_cost;
}

/*
 * yb_get_base_table_ybctid_width
 *		Returns the width of the ybctid of the base table `baserel_oid`.
 *
 * The width follows the table's DocDB key, so it is read from the relation
 * rather than from the primary key index in the rel's indexlist: scan hints
 * prune that list, and a pruned primary key must not make a keyed table look
 * like one keyed by ybrowid.
 */
static int32
yb_get_base_table_ybctid_width(Oid baserel_oid)
{
	Relation	baserel = table_open(baserel_oid, NoLock);
	Bitmapset  *pkey = YBGetTablePrimaryKeyBms(baserel);
	int32		ybctid_width;

	if (bms_is_empty(pkey))
	{
		/* Base table has no primary key */
		ybctid_width = UUID_YBCTID_WIDTH;
	}
	else
	{
		AttrNumber	minattr = YBGetFirstLowInvalidAttributeNumber(baserel);
		int			member = -1;

		/*
		 * Add 1 byte for null indicator and 8 bytes for size of the ybctid.
		 */
		ybctid_width = 9;

		/* Aggregate the width of the key columns */
		while ((member = bms_next_member(pkey, member)) >= 0)
		{
			AttrNumber	attnum = member + minattr;

			/*
			 * attlen is negative if the attribute has variable length.  Add 1
			 * byte because DocDB uses double null termination.  Read it
			 * before get_attavgwidth(), whose syscache miss can process
			 * invalidations that rebuild rd_att.
			 */
			if (TupleDescAttr(baserel->rd_att, attnum - 1)->attlen < 0)
				++ybctid_width;

			/*
			 * For each key column, add 1 byte for value type and estimated
			 * average width of the column.
			 */
			ybctid_width += get_attavgwidth(baserel_oid, attnum) + 1;
		}

		/* Add 1 byte for the kGroupEnd(!). */
		++ybctid_width;

		if (YbGetTableProperties(baserel)->num_hash_key_columns > 0)
		{
			/*
			 * If there were hash and range keys, then the key is prefixed
			 * with a 16 bit hash value of the hash columns. Add 1 byte for
			 * the hash value type and 2 bytes for the hash value. Also add 1
			 * byte for group termination between hash and range keys.
			 */
			ybctid_width += 4;
		}
	}

	table_close(baserel, NoLock);

	return ybctid_width;
}


/*
 * yb_get_ybctid_width
 *		Returns the width of the ybctid for the `index` of the base table
 *		`baserel_oid`.
 */
static int32
yb_get_ybctid_width(Oid baserel_oid, IndexOptInfo *index, bool is_primary_index)
{
	int32		ybctid_width = 0;

	/* The primary key index is the base table itself. */
	if (is_primary_index)
		return yb_get_base_table_ybctid_width(baserel_oid);

	/* Saves recomputation only; the width does not depend on the indexlist. */
	if (index->yb_cached_ybctid_size > 0)
		return index->yb_cached_ybctid_size;

	/*
	 * Add 1 byte for null indicator and 8 bytes for size of the ybctid.
	 */
	ybctid_width += 9;

	/* Aggregate the width of the key columns in the index */
	for (int i = 0; i < index->nkeycolumns; i++)
	{
		/* We ignore system columns for which index->indexkeys[i] < 0 */
		if (index->indexkeys[i] == 0)	/* Index key is an expression */
		{
			ybctid_width += get_attavgwidth(index->indexoid, i + 1) + 1;

			if (!index->hypothetical)
			{
				Relation	indexrel = index_open(index->indexoid,
												  NoLock);
				Form_pg_attribute att = TupleDescAttr(indexrel->rd_att,
													  i);

				if (att->attlen < 0)
				{
					/*
					 * attlen is negative if the attribute has variable
					 * length. Add 1 byte because DocDB uses double
					 * null termination.
					 */
					++ybctid_width;
				}

				index_close(indexrel, NoLock);
			}
		}
		else if (index->indexkeys[i] > 0)	/* Index key is user
											 * column */
		{
			/*
			 * For each key column, add 1 byte for value type and
			 * estimated average width of the column.
			 */
			ybctid_width +=
				get_attavgwidth(baserel_oid, index->indexkeys[i]) + 1;

			Relation	baserel = table_open(baserel_oid, NoLock);
			Form_pg_attribute att = TupleDescAttr(baserel->rd_att,
												  index->indexkeys[i] - 1);

			if (att->attlen < 0)
			{
				/*
				 * attlen is negative if the attribute has variable
				 * length. Add 1 byte because DocDB uses double
				 * null termination.
				 */
				++ybctid_width;
			}
			table_close(baserel, NoLock);
		}
	}

	/* Add 1 byte for the kGroupEnd(!). */
	++ybctid_width;

	if (index->nhashcolumns > 0)
	{
		/*
		 * If there were hash and range keys, then the key is prefixed
		 * with a 16 bit hash value of the hash columns. Add 1 byte
		 * for the hash value type and 2 bytes for the hash value. Also
		 * add 1 byte for group termination between hash and range keys.
		 */
		ybctid_width += 4;
	}

	/*
	 * In the secondary index, the ybctid of the base table is part of the
	 * secondary index key. It is stored in string encoded format.
	 *
	 * We need to subtract 2 from the base table ybctid length to get the
	 * length of the string encoding. The ybctid length includes 9 bytes for
	 * the null indicator and size of the ybctid, which are not part of the
	 * string encoding. However, the string encoding needs 7 additional bytes,
	 * 1 for the value type, 4 bytes for separator and 2 bytes for double null
	 * termination.
	 */
	ybctid_width += yb_get_base_table_ybctid_width(baserel_oid) - 2;

	index->yb_cached_ybctid_size = ybctid_width;

	return ybctid_width;
}

/*
 * yb_expand_whole_row_attrs
 *		Replaces the whole-row entry of attrs, a bitmap offset by minattr as in
 *		pull_varattnos_min_attr(), with every non-dropped column of the
 *		relation.
 *
 * DocDB has no whole-row result: the executor requests each non-dropped
 * column instead (see ybcBuildRequiredAttrs()).  A column also referenced on
 * its own is already in attrs, so it is counted once.
 */
static Bitmapset *
yb_expand_whole_row_attrs(Bitmapset *attrs, AttrNumber minattr, Oid relid)
{
	int			wholerow_index;
	Relation	rel;
	TupleDesc	tupdesc;

	wholerow_index = YBAttnumToBmsIndexWithMinAttr(minattr, InvalidAttrNumber);
	if (!bms_is_member(wholerow_index, attrs))
		return attrs;

	attrs = bms_del_member(attrs, wholerow_index);

	rel = table_open(relid, NoLock);
	tupdesc = RelationGetDescr(rel);
	for (AttrNumber attnum = 1; attnum <= tupdesc->natts; attnum++)
	{
		if (TupleDescAttr(tupdesc, attnum - 1)->attisdropped)
			continue;

		attrs = bms_add_member(attrs,
							   YBAttnumToBmsIndexWithMinAttr(minattr, attnum));
	}
	table_close(rel, NoLock);

	return attrs;
}

/*
 * yb_get_docdb_result_width
 *		Determines width of the result that is transferred from DocDB to pggate.
 *
 * DocDB sends ybctid in the cases where no columns are being projected
 * from the table. This happens when there is no columns in the select list
 * and no local filters. Additionally, this also happens when the select
 * list contains count(*). In these cases, pathtarget->width is 0.
 *
 * One exception to the above rule is when no columns are being projected
 * but filters are used in the query which are pushed down as index
 * conditions for Index Scan. In this case also, the pathtarget->width is
 * 0, but DocDB returns the index key columns that are used in the filters.
 *
 * When columns are being projected, either in select list or in local
 * filters then these columns are returned from DocDB.
 */
static int32
yb_get_docdb_result_width(Path *path, PlannerInfo *root, bool is_index_path,
						  bool is_primary_index, bool is_index_only,
						  List *index_conditions, List *local_clauses,
						  RelOptInfo *baserel, Oid baserel_oid)
{
	Query	   *parse = root->parse;
	ListCell   *lc;
	Bitmapset  *attrs = NULL;
	int32		result_width = 0;
	IndexPath  *index_path = NULL;

	/*
	 * Whether the planner has already committed to fetching ybctid for this
	 * rel (target of an UPDATE/DELETE/MERGE, or a SELECT row mark).
	 * Mirrors ybcBuildRequiredAttrs() in yb_scan.c.
	 */
	bool		ybctid_required_by_cmd_or_rowmark =
		((parse->commandType == CMD_UPDATE ||
		  parse->commandType == CMD_DELETE ||
		  parse->commandType == CMD_MERGE) &&
		 baserel->relid == (Index) parse->resultRelation);

	if (!ybctid_required_by_cmd_or_rowmark)
	{
		foreach(lc, root->rowMarks)
		{
			PlanRowMark *rc = (PlanRowMark *) lfirst(lc);

			if (rc->rti == baserel->relid)
			{
				ybctid_required_by_cmd_or_rowmark = true;
				break;
			}
		}
	}

	if (is_index_path)
	{
		index_path = (IndexPath *) path;
	}

	if (is_index_path &&
		path->pathtarget->width == 0 &&
		list_length(local_clauses) == 0)
	{
		foreach(lc, index_conditions)
		{
			RestrictInfo *ri = lfirst_node(RestrictInfo, lc);

			pull_varattnos_min_attr((Node *) ri->clause, baserel->relid,
									&attrs,
									YBFirstLowInvalidAttributeNumber + 1);
		}
	}
	else
	{
		/*
		 * Collect the attributes used in each expression in the target
		 * list.
		 */

		/*
		 * TODO(#20955) : pathtarget->exprs may have aggregate functions
		 * which are pushed down to DocDB. We cannot detect aggregate
		 * pushdown during query planning at this time. So we haven't
		 * modeled this properly here for now.
		 *
		 * We assume that agg functions cannot be pushed down, and all
		 * columns used as input to these functions will need to be
		 * transferred. This produces inaccurate results in some cases,
		 * documented in the test TestPgEstimatedDocdbResultWidth.java in
		 * method testDocdbResultWidthEstimationAggregateFunctions().
		 */
		foreach(lc, path->pathtarget->exprs)
		{
			Node	   *expr = (Node *) lfirst(lc);

			pull_varattnos_min_attr(expr, baserel->relid, &attrs,
									YBFirstLowInvalidAttributeNumber + 1);
		}

		/*
		 * Collect the attributes used in each expression in the local
		 * filters.
		 */
		foreach(lc, local_clauses)
		{
			Node	   *node = lfirst(lc);
			Expr	   *local_qual = (IsA(node, RestrictInfo) ?
									  ((RestrictInfo *) node)->clause :
									  (Expr *) node);

			pull_varattnos_min_attr((Node *) local_qual, baserel->relid, &attrs,
									YBFirstLowInvalidAttributeNumber + 1);
		}
	}

	/* True if the per-attribute loop below sees ybctid in its source set. */
	bool		ybctid_in_pathtarget_or_local_clauses = false;

	/* TODO(#20956): Columns needed for rechecking need to be added */
	if (bms_num_members(attrs) > 0)
	{
		int			bms_index = -1;

		attrs = yb_expand_whole_row_attrs(attrs,
										  YBFirstLowInvalidAttributeNumber + 1,
										  baserel_oid);

		while ((bms_index = bms_next_member(attrs, bms_index)) >= 0)
		{
			/* Add 1 byte for null indicator */
			result_width += 1;

			/* Adjust for system attributes. */
			AttrNumber	attnum =
				YBBmsIndexToAttnumWithMinAttr(YBFirstLowInvalidAttributeNumber + 1,
											  bms_index);

			if (attnum < 0)
			{
				if (attnum == YBTupleIdAttributeNumber)
					ybctid_in_pathtarget_or_local_clauses = true;
				/* Ignore system attributes */
				continue;
			}

			/* The whole-row entry was replaced by its columns above. */
			Assert(attnum > 0);

			Relation	baserel = table_open(baserel_oid, NoLock);
			Form_pg_attribute att = TupleDescAttr(baserel->rd_att, attnum - 1);

			if (att->attlen < 0)
			{
				/*
				 * attlen is negative for variable size types. DocDB
				 * prefixes the value with the 8 bytes length.
				 */
				result_width += 8;
			}
			table_close(baserel, NoLock);

			result_width += get_attavgwidth(baserel_oid, attnum);
		}

		bms_free(attrs);
	}

	/*
	 * Add the ybctid result column when the request includes it (projected,
	 * or required by an UPDATE/DELETE/MERGE/rowmark).  DocDB writes it into
	 * the result tuple for any base-table fetch, including PK Index Scans
	 * (PgsqlReadOperation::PopulateResultSet's TupleIdEncoder), regardless of
	 * colocation.  Only Index Only Scans are excluded: they do no base-table
	 * fetch.  Skip when no column data is returned: the result_width == 0
	 * fallback below already counts ybctid as the full response payload.
	 */
	bool		include_ybctid_target =
		(!is_index_only &&
		 (ybctid_required_by_cmd_or_rowmark ||
		  ybctid_in_pathtarget_or_local_clauses));

	if (include_ybctid_target && result_width > 0)
	{
		int32		ybctid_target_width =
			yb_get_base_table_ybctid_width(baserel_oid);

		/* Avoid double-counting the null indicator the loop already charged. */
		if (ybctid_in_pathtarget_or_local_clauses)
			ybctid_target_width -= 1;

		if (ybctid_target_width > 0)
			result_width += ybctid_target_width;
	}

	/*
	 * result_width may be 0 in following cases,
	 * * No columns are projected from the base table,
	 *   - eg. SELECT 0 FROM test;
	 *   - In this case, DocDB will return the ybctid for each row.
	 * * Aggregate function such as count(*) is pushed down to DocDB.
	 *   - In this case, DocDB will return the count of rows in INT type.
	 */
	if (result_width == 0)
	{
		if (root->parse->hasAggs)
		{
			/*
			 * For queries with count(*), the pathtarget->width is 0.
			 * Additionally, count(*) gets pushed down to DocDB only if there
			 * are no local filters. We try to handle that case here.
			 *
			 * We may false positively identify some cases where count(*)
			 * cannot be pushed down to DocDB here and this should be improved
			 * in TODO(#20955).
			 *
			 * When count(*) is pushed down, DocDB returns 9 bytes which
			 * includes 1 byte for null indicator and 8 bytes for number of
			 * rows.
			 */
			result_width = 9;
		}
		else if (is_index_path && list_length(index_conditions) == 0)
		{
			Assert(index_path != NULL);
			result_width = yb_get_ybctid_width(baserel_oid,
											   index_path->indexinfo,
											   is_primary_index);
		}
		else
		{
			/**
			 * This happens when no columns are projected eg. `SELECT 0 FROM ...`.
			 * In this case, DocDB returns the ybctid for each row that matches
			 * the filter. To compute the network cost, we need to estimate the
			 * size of the ybctid.
			 *
			 * If the query has local filters (to be executed on PG side), then
			 * DocDB sends the columns needed for these filters, and does not need
			 * to send the ybctid.
			 */
			result_width = yb_get_base_table_ybctid_width(baserel_oid);
		}
	}

	return result_width;
}

/*
 * yb_get_roundtrip_transfer_costs
 *
 * 	Returns the round trip and transfer costs for the given tablespace.
 *  We get the "distance" of the tablespace from the local zone and use that
 *  to determine the round trip and transfer costs.
 */
static void
yb_get_roundtrip_transfer_costs(Oid tablespace_id,
								Cost *roundtrip_cost,
								Cost *transfer_cost)
{
	Assert(IsYugaByteEnabled());

	if (!yb_enable_geolocation_costing)
	{
		*roundtrip_cost = yb_local_roundtrip_cost;
		*transfer_cost = yb_local_transfer_cost;
	}
	else
	{
		YbGeolocationDistance distance = get_geolocation_distance(tablespace_id);

		switch (distance)
		{
			case UNKNOWN_DISTANCE:
				yb_switch_fallthrough();
			case ZONE_LOCAL:
				*roundtrip_cost = yb_local_roundtrip_cost;
				*transfer_cost = yb_local_transfer_cost;
				break;
			case REGION_LOCAL:
				*roundtrip_cost = yb_inter_zone_roundtrip_cost;
				*transfer_cost = yb_inter_zone_transfer_cost;
				break;
			case CLOUD_LOCAL:
				yb_switch_fallthrough();
			case INTER_CLOUD:
				*roundtrip_cost = yb_inter_region_roundtrip_cost;
				*transfer_cost = yb_inter_region_transfer_cost;
				break;
		}
	}

	return;
}

/*
 * Number of executor processes that issue DocDB RPCs for a partial path:
 * workers, plus the leader when parallel_leader_participation is on.
 * Used as the per-RPC-page divisor.  Distinct from get_parallel_divisor,
 * which models per-worker CPU-row decay and is used for path-selection cost.
 */
static double
yb_num_executors(Path *path)
{
	if (path->parallel_workers <= 0)
		return 1.0;
	return path->parallel_workers +
		(parallel_leader_participation ? 1.0 : 0.0);
}

/*
 * Number of parallel ranges an on-disk volume is split into.  The count is
 * floored at one, because a volume below yb_parallel_range_size, even an
 * empty one, is still scanned as one range.
 */
static Cardinality
yb_parallel_ranges(Cardinality range_tuples, int32 row_width)
{
	return Max(ceil(range_tuples * row_width / yb_parallel_range_size), 1.0);
}

/*
 * Parallel divisor for the work of a partial scan path that reads the given
 * number of parallel ranges.  An executor reads whole ranges, so with fewer
 * ranges than executors only some of the workers get a range, one fewer
 * than the ranges when the leader reads too.  The divisor is the one that
 * get_parallel_divisor computes for those workers.  The divisor of all the
 * workers of the path would cost the scan at less than the work of the
 * executors that read.
 */
static double
yb_get_parallel_divisor(Path *path, Cardinality ranges)
{
	Path		ranges_path;	/* dummy for get_parallel_divisor */

	ranges_path.parallel_workers =
		(int) Min((double) path->parallel_workers,
				  ranges - (parallel_leader_participation ? 1.0 : 0.0));
	return get_parallel_divisor(&ranges_path);
}

/*
 * Per-executor (= per-loop) page count for a parallel-range index walk.  The
 * swept on-disk volume is split into ceil(volume / yb_parallel_range_size)
 * parallel ranges (at least one range exists overall), which the executors
 * pull from a shared queue, so the average work per executor is
 * total_ranges / num_executors.  This mirrors PG's own parallel costing,
 * which divides the work by the parallel divisor rather than charging each
 * worker a whole unit: when there are fewer ranges than executors the share
 * is legitimately fractional (e.g. 1 range across 5 executors -> 0.2), which
 * is exactly what the EXPLAIN metric (total Storage Read Requests / nloops)
 * averages to.  Flooring the per-executor share at 1 would wrongly assert
 * every executor issues an RPC even when most sit idle, so the only floor is
 * on the total range count.  The optional SAOP floor still applies per
 * executor for IN-list probes that re-issue the scan on every executor.
 */
static Cardinality
yb_parallel_partition_pages(Cardinality range_tuples, int32 row_width,
							double num_executors,
							Cardinality saop_floor)
{
	Cardinality	pages = yb_parallel_ranges(range_tuples, row_width) /
		num_executors;

	if (saop_floor > pages)
		pages = saop_floor;
	return pages;
}

/*
 * yb_charge_startup_cost_by_first_batch
 *	  Charge a row-proportional cost of a YB scan stream, the first response's
 *	  share of it to startup_cost and the rest to run_cost.
 *
 * Before a YB scan returns its first row, DocDB must produce and ship the
 * whole first response, so the row-proportional costs (nexts, per-row seeks,
 * storage filter evaluation, block reads, transfer bytes) belong to startup
 * in the first response's share of the stream's rows.  Per-request costs
 * (the first seek and roundtrip, per-page seeks and roundtrips) are not
 * row-proportional: the callers charge them directly, since scaling a fixed
 * per-request cost by a row share would dilute it across the whole scan.
 *
 * Returns the share charged to startup_cost, for the callers that record
 * the cost of the first response's rows (yb_startup_rows_cost).
 */
static Cost
yb_charge_startup_cost_by_first_batch(Cost cost, double first_batch_frac,
									  Cost *startup_cost, Cost *run_cost)
{
	Cost		startup_share = fmax(cost, 0.0) * first_batch_frac;

	*startup_cost += startup_share;
	*run_cost += cost - startup_share;

	return startup_share;
}

/*
 * Returns the first response's share of the row-proportional cost, as
 * yb_charge_startup_cost_by_first_batch does.
 */
static Cost
yb_add_remote_filter_cost(PlannerInfo *root,
						  List *filters,
						  Cardinality num_tuples,
						  double first_batch_frac,
						  Cost *startup_cost,
						  Cost *run_cost)
{
	QualCost	qual_cost;
	Cost		per_tuple_qual_cost;

	cost_qual_eval(&qual_cost, filters, root);
	per_tuple_qual_cost = (qual_cost.per_tuple +
						   (yb_docdb_remote_filter_overhead_cycles *
							cpu_operator_cost));

	*startup_cost += qual_cost.startup;
	return yb_charge_startup_cost_by_first_batch(per_tuple_qual_cost *
												 num_tuples,
												 first_batch_frac,
												 startup_cost, run_cost);
}

/*
 * yb_cost_seqscan
 *		Determines and returns the cost of scanning a relation sequentially.
 *		This is simlar to cost_seqscan function but tailored for YB.
 *
 * 'baserel' is the relation to be scanned
 * 'param_info' is the ParamPathInfo if this is a parameterized path, else NULL
 *
 * TODO(#20955) : Aggregate pushdown to DocDB is not modeled. We should detect
 * if aggregate functions are being pushed down, in which case we need not
 * transfer rows from DocDB to pggate.
 */
void
yb_cost_seqscan(Path *path, PlannerInfo *root, RelOptInfo *baserel,
				ParamPathInfo *param_info)
{
	uint64		enable_mask = PGS_SEQSCAN;
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	Cost		even_run_cost = 0;
	int32		tuple_width = 0;
	Oid			reloid = planner_rt_fetch(baserel->relid, root)->relid;
	Cardinality	num_blocks;
	QualCost	qual_cost;

	/* TODO: Plug here the actual number of key-value pairs per tuple */
	int			num_key_value_pairs_per_tuple = YB_DEFAULT_NUM_KEY_VALUE_PAIRS_PER_TUPLE;

	/* TODO: Plug here the actual number of SST files for this index */
	int			num_sst_files = YB_DEFAULT_NUM_SST_FILES_PER_TABLE;
	Cost		per_merge_cost = 0.0;
	Cost		per_seek_cost = 0.0;
	Cost		per_next_cost = 0.0;
	List	   *pushed_down_clauses = NIL;
	List	   *local_clauses = NIL;
	ListCell   *lc;
	Cardinality	remote_filtered_rows;
	Cardinality	num_result_pages;
	Cardinality	num_nexts;
	Cardinality	num_seeks;
	int32		docdb_result_width;
	Cardinality	adjusted_baserel_tuples = baserel->tuples;
	Cost		roundtrip_cost;
	Cost		transfer_cost;
	Cardinality	first_fetch_limit;
	Cardinality	first_batch_rows;
	double		first_batch_frac;

	/* Fetch required info about the relation */
	Relation	relation = relation_open(reloid, NoLock);
	Oid			tablespace_id = relation->rd_rel->reltablespace;

	RelationClose(relation);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	/* DocDB costs */
	/* Compute tuple width */
	tuple_width = yb_get_relation_data_width(baserel, reloid);

	num_blocks = ceil(baserel->tuples * tuple_width / YB_DEFAULT_DOCDB_BLOCK_SIZE);

	/* DocDB costs for merging key-value pairs to form tuples */
	per_merge_cost = (num_key_value_pairs_per_tuple *
					  yb_docdb_merge_cpu_cycles *
					  cpu_operator_cost);

	/* Seek to first key cost */
	if (baserel->tuples > 0)
	{
		per_seek_cost = (yb_get_lsm_seek_cost(baserel->tuples,
											  num_key_value_pairs_per_tuple,
											  num_sst_files) +
						 per_merge_cost);
	}

	/* Next for remaining keys */
	per_next_cost = ((yb_docdb_next_cpu_cycles * cpu_operator_cost) +
					 per_merge_cost);

	/* Identify pushed down clauses */
	foreach(lc, baserel->baserestrictinfo)
	{
		RestrictInfo *ri = lfirst_node(RestrictInfo, lc);

		if (ri->yb_pushable)
			pushed_down_clauses = lappend(pushed_down_clauses, ri);
		else
			local_clauses = lappend(local_clauses, ri);
	}

	remote_filtered_rows =
		clamp_row_est(baserel->tuples *
					  clauselist_selectivity(root, pushed_down_clauses,
											 baserel->relid, JOIN_INNER, NULL));

	docdb_result_width = yb_get_docdb_result_width(path, root,
												   false,	/* is_index_path */
												   false,	/* is_primary_index */
												   false,	/* is_index_only */
												   NIL, /* index_conditions */
												   local_clauses,
												   baserel, reloid);

	yb_get_roundtrip_transfer_costs(tablespace_id,
									&roundtrip_cost,
									&transfer_cost);

	/* Adjust costing for parallelism, if used. */
	if (path->parallel_workers > 0)
	{
		double		parallel_divisor = get_parallel_divisor(path);

		/* See yb_num_executors for divisor choice. */
		num_result_pages = ceil(baserel->tuples * tuple_width /
								(double) yb_parallel_range_size /
								yb_num_executors(path));

		path->rows = clamp_row_est(path->rows / parallel_divisor);

		/*
		 * Divide the work of the scan among the executors that get one of
		 * its parallel ranges, see yb_get_parallel_divisor.  The row
		 * estimate above keeps the divisor of all the workers, which Gather
		 * multiplies back.
		 */
		parallel_divisor =
			yb_get_parallel_divisor(path,
									yb_parallel_ranges(baserel->tuples,
													   tuple_width));

		remote_filtered_rows = clamp_row_est(remote_filtered_rows /
											 parallel_divisor);

		adjusted_baserel_tuples = clamp_row_est(baserel->tuples /
												parallel_divisor);
	}
	else
	{
		enable_mask |= PGS_CONSIDER_NONPARTIAL;

		yb_get_pagination_metrics(remote_filtered_rows, docdb_result_width,
								  &num_result_pages, NULL);
	}

	num_seeks = num_result_pages;
	num_nexts = (num_result_pages - 1) + (adjusted_baserel_tuples - 1);

	/*
	 * First response page sizing: a full page, unless the executor will trim
	 * the request to a pushed-down LIMIT bound (yb_first_fetch_limit).
	 * A parallel range is fetched whole regardless of any LIMIT, so its
	 * "page" is the per-executor range and never trims.  The first response's
	 * share of the rows splits the row-proportional costs below between
	 * startup_cost and run_cost (yb_charge_startup_cost_by_first_batch).
	 */
	first_fetch_limit = yb_first_fetch_limit(root, path,
												 local_clauses != NIL);
	first_batch_rows = remote_filtered_rows / fmax(num_result_pages, 1.0);
	if (first_fetch_limit > 0)
		first_batch_rows = fmin(first_fetch_limit, first_batch_rows);
	first_batch_frac = fmin(first_batch_rows / remote_filtered_rows, 1.0);

	/* Block fetch cost from disk */
	startup_cost += yb_seq_block_cost;
	yb_charge_startup_cost_by_first_batch((num_blocks - 1) * yb_seq_block_cost,
										  first_batch_frac,
										  &startup_cost, &run_cost);

	/* Add cost of first seek to startup cost */
	startup_cost += per_seek_cost;
	run_cost += (num_seeks - 1) * per_seek_cost;
	yb_charge_startup_cost_by_first_batch(num_nexts * per_next_cost,
										  first_batch_frac,
										  &startup_cost, &run_cost);

	/* Network roundtrip cost is added to startup cost */
	startup_cost += roundtrip_cost;
	run_cost += (num_result_pages - 1) * roundtrip_cost;
	yb_charge_startup_cost_by_first_batch(remote_filtered_rows *
										  docdb_result_width *
										  transfer_cost / MEGA,
										  first_batch_frac,
										  &startup_cost, &run_cost);

	yb_add_remote_filter_cost(root, pushed_down_clauses,
							  adjusted_baserel_tuples, first_batch_frac,
							  &startup_cost, &run_cost);

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->pathtarget->cost.startup;
	run_cost += path->pathtarget->cost.per_tuple * path->rows;
	even_run_cost += path->pathtarget->cost.per_tuple * path->rows;

	path->yb_plan_info.estimated_docdb_result_width = docdb_result_width;
	path->yb_plan_info.estimated_num_seeks = num_seeks;
	path->yb_plan_info.estimated_num_nexts = num_nexts;
	path->yb_plan_info.estimated_num_prevs = 0;
	path->yb_plan_info.estimated_num_table_result_pages = num_result_pages;
	path->yb_plan_info.estimated_num_index_result_pages = 0;
	path->yb_plan_info.estimated_num_bmscan_nexts = 0;
	path->yb_plan_info.estimated_num_bmscan_prevs = 0;
	path->yb_plan_info.estimated_num_bmscan_seeks = 0;
	path->yb_plan_info.estimated_num_bmscan_result_pages = 0;
	path->yb_plan_info.first_fetch_limit = first_fetch_limit;
	path->yb_startup_rows = first_batch_frac * path->rows;

	/* Local filter costs */
	cost_qual_eval(&qual_cost, local_clauses, root);
	startup_cost += qual_cost.startup;
	run_cost += qual_cost.per_tuple * remote_filtered_rows;
	even_run_cost += qual_cost.per_tuple * remote_filtered_rows;

	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) == enable_mask ? 0 : 1;

	/*
	 * A fractional parallel per-executor page count (< 1) credits negative
	 * per-page terms to run_cost.  If the first response's share moved to
	 * startup_cost leaves run_cost below zero, fold the deficit back so that
	 * startup_cost never exceeds total_cost.
	 */
	if (run_cost < 0.0)
	{
		startup_cost += run_cost;
		run_cost = 0.0;
	}

	path->yb_even_run_cost = fmin(even_run_cost, run_cost);
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * yb_get_index_tuple_width
 *		Returns the tuple width of the index.
 *
 * In case of primary index, this function will return the width of the baserel
 * since the primary index is the same as the base table in YB. For a secondary
 * index it will aggregate the width of the columns used.
 */
static int32
yb_get_index_tuple_width(IndexOptInfo *index, Oid baserel_oid,
						 bool is_primary_index)
{
	int32		index_tuple_width = 0;
	int32		baserel_tuple_width = yb_get_relation_data_width(index->rel,
																 baserel_oid);

	if (is_primary_index)
	{
		/* Primary index is same as the baserel */
		index_tuple_width = baserel_tuple_width;
	}
	else
	{
		/* Aggregate the width of the columns in the secondary index */
		for (int i = 0; i < index->ncolumns; i++)
		{
			index_tuple_width +=
				index->rel->attr_widths[index->indexkeys[i] - index->rel->min_attr];
		}
		index_tuple_width += HIDDEN_COLUMNS_SIZE;
	}
	return index_tuple_width;
}

static bool
yb_exist_conditions_on_all_hash_keys(IndexOptInfo *index,
									 List **index_conditions_on_each_column)
{
	for (int index_col = 0; index_col < index->nhashcolumns; ++index_col)
	{
		if (index_conditions_on_each_column[index_col] == NIL)
			return false;
	}
	return true;
}


/*
 * Analyze the conditions on the current column, and identify the type of
 * strictest condition. Equality is the strictest, followed by IN
 * expression and inequality conditions.
 *
 * When more than one index conditions exist on a key, only the strictest
 * condition is used for looking up the index, and the other conditions is
 * applied as a filter. This decision is taken later down the line in
 * `YbBindScanKeys` function.
 *
 * TODO(#20724) : Currently the cost model does not realize that other
 * conditions are applied as filters and does not account for the cost of
 * applying these conditions as filters.
 *
 * This logic can be reused to identify non-strictest index conditions, and use
 * them as filters instead. The decision should also be propagated forward to
 * pggate to remove duplicate logic from `YbBindScanKeys`.
 *
 * 'strictest_in_batch_share', when not NULL, receives the share of the batch
 * size that the strictest condition carries when it is a batched IN list that
 * shares its batch with the batched conditions on other columns
 * (yb_batched_clauses), and 0 otherwise.
 */
static void
yb_analyze_conditions_on_current_column(PlannerInfo *root,
										RelOptInfo *baserel,
										IndexOptInfo *index,
										int index_col,
										List *index_conditions,
										YbIndexCondTypes *strictest_condition_type,
										int *strictest_in_expr_array_length,
										double *strictest_in_batch_share)
{
	/* Check if exist equality or IN conditions on the index column */
	bool		in_expr = false;
	bool		equality_expr = false;
	bool		lower_bound_inequality_expr = false;
	bool		upper_bound_inequality_expr = false;
	ListCell   *lc;

	*strictest_in_expr_array_length = INT_MAX;
	if (strictest_in_batch_share)
		*strictest_in_batch_share = 0;

	foreach(lc, index_conditions)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);
		Expr	   *clause = rinfo->clause;
		Oid			clause_op = InvalidOid;
		Node	   *other_operand = NULL;

		if (IsA(clause, OpExpr))
		{
			OpExpr	   *op = (OpExpr *) clause;

			clause_op = op->opno;
			int			op_strategy;

			op_strategy = get_op_opfamily_strategy(clause_op,
												   index->opfamily[index_col]);

			other_operand = get_rightop(clause);
			if (op_strategy == BTEqualStrategyNumber)
			{
				if (IsA(other_operand, YbBatchedExpr))
				{
					in_expr = true;

					int			in_expr_array_length;

					in_expr_array_length =
						(int) rint(yb_batch_expr_size(root, baserel->relid,
													  other_operand));

					if (*strictest_in_expr_array_length > in_expr_array_length)
					{
						*strictest_in_expr_array_length = in_expr_array_length;
						if (strictest_in_batch_share)
							*strictest_in_batch_share =
								castNode(YbBatchedExpr, other_operand)->share;
					}
				}
				else
				{
					equality_expr = true;

					/*
					 * Strictest form of condition, so no need to check
					 * further
					 */
					break;
				}
			}
			else if (op_strategy == BTLessEqualStrategyNumber ||
					 op_strategy == BTLessStrategyNumber)
			{
				upper_bound_inequality_expr = true;
			}

			else if (op_strategy == BTGreaterEqualStrategyNumber ||
					 op_strategy == BTGreaterStrategyNumber)
			{
				lower_bound_inequality_expr = true;
			}
		}
		else if (IsA(clause, RowCompareExpr))
		{
			equality_expr = true;
			/* Strictest form of condition, so no need to check further */
			break;
		}
		else if (IsA(clause, ScalarArrayOpExpr))
		{
			in_expr = true;
			ScalarArrayOpExpr *saop = (ScalarArrayOpExpr *) clause;

			clause_op = saop->opno;
			other_operand = (Node *) lsecond(saop->args);

			int			in_expr_array_length;

			in_expr_array_length = estimate_array_length(root, other_operand);
			if (*strictest_in_expr_array_length > in_expr_array_length)
			{
				*strictest_in_expr_array_length = in_expr_array_length;
				if (strictest_in_batch_share)
					*strictest_in_batch_share = 0;
			}
		}
		else if (IsA(clause, NullTest))
		{
			equality_expr = true;
			/* Strictest form of condition, so no need to check further */
			break;
		}
		else
			elog(ERROR, "unsupported indexqual type: %d",
				 (int) nodeTag(clause));
	}

	*strictest_condition_type = 0;
	if (equality_expr)
	{
		*strictest_condition_type |= EQUALITY_EXPR;
		if (strictest_in_batch_share)
			*strictest_in_batch_share = 0;
	}
	else if (in_expr)
	{
		*strictest_condition_type |= IN_EXPR;
	}
	else if (lower_bound_inequality_expr || upper_bound_inequality_expr)
	{
		/* Inequality conditions */
		if (lower_bound_inequality_expr)
		{
			*strictest_condition_type |= LOWER_BOUND_INEQUALITY_EXPR;
		}
		if (upper_bound_inequality_expr)
		{
			*strictest_condition_type |= UPPER_BOUND_INEQUALITY_EXPR;
		}
	}
	else
	{
		/* No conditions */
		*strictest_condition_type |= NO_CONDITIONS;
	}
}

static void
yb_estimate_seeks_nexts_in_index_scan(PlannerInfo *root,
									  IndexOptInfo *index,
									  RelOptInfo *baserel,
									  Oid baserel_oid,
									  Selectivity index_conditions_selectivity,
									  List **index_conditions_on_each_column,
									  Cardinality *num_seeks,
									  Cardinality *num_nexts)
{
	Cardinality *num_groups_of_index_key_prefixes;
	List	   *index_key_list = NIL;

	Assert(*num_seeks == 0);
	Assert(*num_nexts == 0);

	/*
	 * Compute the distinct count of each group of prefix keys in the index,
	 * eg. (k1), (k1, k2), (k1, k2, k3).
	 */
	num_groups_of_index_key_prefixes = palloc(sizeof(double) * index->nkeycolumns);
	for (int index_col = 0; index_col < index->nkeycolumns; ++index_col)
	{
		index_key_list = lappend
			(index_key_list,
			 ((TargetEntry *) lfirst(list_nth_cell(index->indextlist, index_col)))->expr);
		num_groups_of_index_key_prefixes[index_col] =
			yb_estimate_num_groups(root, index_key_list, index->tuples, NULL, NULL);
	}

	/*
	 * The idea is to start from the last index key, and compute the number of
	 * seeks and nexts needed for each unique combination of keys preceding the
	 * current key.
	 *
	 * Consider an index with keys (k1, k2, k3, k4),
	 * * We iterate on the keys backwards, starting from the last key, k4.
	 *
	 * * For k4, we first estimate the selectivity of all conditions on all
	 *   keys, and divide that by the distinct count of the group of preceding
	 *   keys (k1, k2, k3). This gives us the number of result rows for each
	 *   unique combination of (k1, k2, k3). This will be used to compute the
	 *   number of nexts needed for each unique combination of (k1, k2, k3).
	 *
	 *   Next, we analyze the conditions on k4 and compute the number of
	 *   seeks and nexts needed to apply these conditions. For example, if an
	 *   index  condition like k4 >= 5 exists, we must seek to k4 = 5, this is
	 *   called a seek-in. If another index condition like k4 < 10 exists, we
	 *   can do nexts until k4=10 and then we must seek to the last value of k4.
	 *   This is called a seek-out. Various types of conditions may require
	 *   different number of seeks and nexts.
	 *
	 * * Moving onto k3, we will estimate the unique values of k3 for each
	 *   unique combination of (k1, k2). We multiply the seeks and nexts
	 *   calculated so far by this number. To this number, we add seeks and
	 *   nexts needed to apply the index conditions on k3. If there are no
	 *   conditions on k3, we don't need to add additional seeks and nexts.
	 *
	 * Note: We currently assume that seek-forward optimization does not yield
	 * any benefit. This is because we do not have a way to estimate the number
	 * of rows that will be skipped by seek-forward optimization.
	 */

	/*
	 * Iterate in reverse on the keys in the index.
	 */
	YbIndexCondTypes previous_column_strictest_cond_type = NO_CONDITIONS;

	for (int index_col = index->nkeycolumns - 1; index_col >= 0; --index_col)
	{
		YbIndexCondTypes current_column_strictest_cond_type = 0;
		int			strictest_in_expr_array_length;
		double		strictest_in_batch_share;

		yb_analyze_conditions_on_current_column(root, baserel, index,
												index_col,
												index_conditions_on_each_column[index_col],
												&current_column_strictest_cond_type,
												&strictest_in_expr_array_length,
												&strictest_in_batch_share);

		/*
		 * The IN list of this column.  A batched IN list that shares its
		 * batch with other columns counts its share of the batch size: the
		 * shares cross into one target per tuple of the batch
		 * (yb_batched_clauses).
		 */
		Cardinality	in_list_length = strictest_in_expr_array_length;

		if (strictest_in_batch_share > 0)
			in_list_length = strictest_in_batch_share;

		Selectivity selectivity_current_key_conds;

		selectivity_current_key_conds =
			clauselist_selectivity(root,
								   index_conditions_on_each_column[index_col],
								   baserel->relid, JOIN_INNER, NULL);

		if (index_col == index->nkeycolumns - 1)
		{
			/*
			 * out_rows_per_prefix_key_group will contain the number of
			 * rows that match the conditions on the keys preceding the current
			 * key, including the current key, divided by the distinct count
			 * of the group of preceding keys.
			 */
			Cardinality	out_rows_per_prefix_key_group;

			if (index_col > 0)
			{
				out_rows_per_prefix_key_group =
					clamp_row_est(index->tuples * selectivity_current_key_conds /
								  num_groups_of_index_key_prefixes[index_col - 1]);
			}
			else
			{
				/*
				 * Only one key in the index.
				 */
				out_rows_per_prefix_key_group =
					clamp_row_est(index->tuples * selectivity_current_key_conds);
			}

			if (current_column_strictest_cond_type & IN_EXPR)
			{
				/*
				 * We assume that a seek will be needed for each value in the
				 * IN array and seek-forward optimization will not help. However
				 * we cap the number of seeks by the number of unique values
				 * of current key for each group of prefix keys. Otherwise we
				 * may absurdbly over-estimate seeks for IN filters.
				 *
				 * A batched IN list that shares its batch with other columns
				 * is not capped: the shares multiply to the tuples of the
				 * batch, each of which is a target, and a cap on one share
				 * would drop tuples from that count.
				 */
				if (index_col > 0 && strictest_in_batch_share == 0)
				{
					Cardinality	num_unique_values_per_prefix_group =
						num_groups_of_index_key_prefixes[index_col] /
						num_groups_of_index_key_prefixes[index_col - 1];

					if (num_unique_values_per_prefix_group < in_list_length)
					{
						*num_seeks += num_unique_values_per_prefix_group;
						*num_nexts += MAX_NEXTS_TO_AVOID_SEEK *
							num_unique_values_per_prefix_group;
					}
					else
					{
						*num_seeks += in_list_length;
						*num_nexts += MAX_NEXTS_TO_AVOID_SEEK * in_list_length;
					}
				}
				else
				{
					*num_seeks += in_list_length;
					*num_nexts += MAX_NEXTS_TO_AVOID_SEEK * in_list_length;
				}

				/*
				 * A filter like `k in (1, 2, 3, 4)` may result in more rows
				 * than the number of values in the IN list. The number of
				 * results this filter will select is estimated in
				 * `out_rows_per_prefix_key_group`. We must estimate additional
				 * nexts for these rows.
				 */
				if (out_rows_per_prefix_key_group >
					strictest_in_expr_array_length)
				{
					*num_nexts += out_rows_per_prefix_key_group -
						strictest_in_expr_array_length;
				}
			}
			else if (current_column_strictest_cond_type &
					 (EQUALITY_EXPR | LOWER_BOUND_INEQUALITY_EXPR))
			{
				/*
				 * One seek needed to find the first value that matches. Nexts
				 * for subsequent matches.
				 */
				++(*num_seeks);
				*num_nexts += MAX_NEXTS_TO_AVOID_SEEK;
				*num_nexts += out_rows_per_prefix_key_group - 1;
			}
			else
			{
				/* No conditions or only UPPER_BOUND_INEQUALITY_EXPR */
				Assert(current_column_strictest_cond_type &
					   (NO_CONDITIONS | UPPER_BOUND_INEQUALITY_EXPR));

				/* No seeks needed, only nexts. */
				*num_nexts += out_rows_per_prefix_key_group;
			}
		}
		else
		{
			/*
			 * num_unique_values_per_prefix_key_group will contain the number
			 * of unique values of current key that match the condition on the
			 * current key, divided by the distinct count of the group of
			 * preceding keys. This gives us the number unique values of
			 * current key, for each unique group of preceding keys.
			 *
			 */
			Cardinality	num_unique_values_per_prefix_key_group;

			if (index_col > 0)
			{
				num_unique_values_per_prefix_key_group =
					clamp_row_est(selectivity_current_key_conds *
								  num_groups_of_index_key_prefixes[index_col] /
								  num_groups_of_index_key_prefixes[index_col - 1]);
			}
			else
			{
				num_unique_values_per_prefix_key_group =
					clamp_row_est(selectivity_current_key_conds *
								  yb_get_attdistinctcount(baserel_oid,
														  index->indexkeys[0]));
			}

			/*
			 * The share of a batched IN list that shares its batch with
			 * other columns is the number of this column's values per value
			 * of the columns before it.
			 */
			if (strictest_in_batch_share > 0)
				num_unique_values_per_prefix_key_group =
					strictest_in_batch_share;

			if ((current_column_strictest_cond_type &
				 (LOWER_BOUND_INEQUALITY_EXPR |
				  UPPER_BOUND_INEQUALITY_EXPR |
				  NO_CONDITIONS)) &&
				(previous_column_strictest_cond_type &
				 (UPPER_BOUND_INEQUALITY_EXPR |
				  IN_EXPR |
				  EQUALITY_EXPR)))
			{
				/*
				 * In some cases, we must add an additional seek.
				 *
				 * eg. Assume a table T with index keys k1, k2, k3, k4. Assume
				 * a query, SELECT * FROM T WHERE k3 < 10.
				 * For each value of k2, after reaching k3 = 10, we would
				 * have to seek to the (k1, k2, +inf) to get to the next value
				 * of k2. This seek is refered to as a seek-out.
				 *
				 * Remember, we are iterating backwards on the index keys. A
				 * seek-out is needed if the current key has an inequality
				 * condition or no conditions. In these cases, we do not know
				 * the next value of the current key. However, a seek-out is
				 * only needed if the previous column had an equality
				 * condition, an in condition of an upper bound inequality
				 * condition. In these cases, we did not need to scan all the
				 * values of the previous key.
				 *
				 * We add one seek and nexts due to the seek-forward
				 * optimization, which we assume would not help in this
				 * scenario.
				 */
				*num_seeks += 1;
				*num_nexts += MAX_NEXTS_TO_AVOID_SEEK;
			}

			/*
			 * For each unique value of current key, we will repeat the seeks
			 * and nexts we have estimated for the keys we've iterated over so
			 * far.
			 */
			*num_seeks *= num_unique_values_per_prefix_key_group;
			*num_nexts *= num_unique_values_per_prefix_key_group;

			if (!(previous_column_strictest_cond_type &
				  (IN_EXPR |
				   EQUALITY_EXPR |
				   LOWER_BOUND_INEQUALITY_EXPR)))
			{
				/*
				 * If the current column has a condition with a lower bound, we
				 * may need to add seeks. However, this won't be needed if the
				 * previous key also had a condition with a lower bound because
				 * we have already counted seeks and won't need another one.
				 *
				 * For example, SELECT * FROM T WHERE k2 = 5 and k3 = 10.
				 *
				 * When iterating over k3, k4 had no condition and so we
				 * counted one seek for to k3 = 10 for each unique combination
				 * of (k1, k2).
				 *
				 * Now when counting seeks for k2, we need not add additional
				 * seek for k2 = 5 for each value of k1, because we can
				 * directly seek to k2 = 5 and k3 = 10.
				 */
				if (current_column_strictest_cond_type & IN_EXPR)
				{
					*num_seeks += in_list_length;
					*num_nexts += MAX_NEXTS_TO_AVOID_SEEK * in_list_length;
				}
				else if (current_column_strictest_cond_type &
						 (EQUALITY_EXPR |
						  LOWER_BOUND_INEQUALITY_EXPR))
				{
					++(*num_seeks);
					*num_nexts += MAX_NEXTS_TO_AVOID_SEEK;
				}
			}
		}

		previous_column_strictest_cond_type = current_column_strictest_cond_type;
	}

	if (*num_seeks == 0)
	{
		++(*num_seeks);
	}

	pfree(num_groups_of_index_key_prefixes);
}

static Bitmapset *
yb_get_non_pushable_attnums(IndexOptInfo *index)
{
	Bitmapset  *non_pushable_attnums = NULL;
	int			phys_natts = index->ncolumns - index->yb_num_decoded_pk_cols;

		for (int i = phys_natts; i < index->ncolumns; i++)
			non_pushable_attnums = bms_add_member(non_pushable_attnums,
												  index->indexkeys[i]);
	return non_pushable_attnums;
}

/*
 * yb_remove_or_quals_implied_by_indexclauses
 *	  Remove from an index path's non-index conditions the OR clauses that
 *	  the path's index conditions imply.
 *
 * create_indexscan_plan() removes each non-index condition that
 * predicate_implied_by() proves from the index conditions, so the plan has
 * no filter for that condition.  extract_nonindex_conditions() leaves the
 * proof out as not worth its planning time, because upstream uses the result
 * only to estimate the cost of evaluating the quals.  yb_cost_index() also
 * estimates from the result the rows that the scan's filters keep.  A
 * BitmapOr comes from an OR clause.  Each input of the BitmapOr takes its
 * index conditions from one arm of the clause and has the whole clause among
 * its non-index conditions.  When the index conditions are the whole arm,
 * they imply the clause, and counting the clause as a filter underestimates
 * the rows of the scan.
 *
 * Unlike create_indexscan_plan(), this function tries the proof for OR
 * clauses only, so that an index path without an OR clause pays no planning
 * time for the proof.
 *
 * Unlike create_indexscan_plan(), this function proves from the index
 * clauses of the path, not from the index conditions that
 * fix_indexqual_references() builds for the plan.  The plan's list has each
 * index clause that a batched nested loop join batches in its batched form
 * and adds the derived stream clauses of a merge scan, so the two proofs can
 * differ for an OR clause whose proof needs one of those clauses.
 *
 * qual_clauses is a list of RestrictInfos and is modified in place.
 * indexclauses is a list of IndexClauses.
 */
static List *
yb_remove_or_quals_implied_by_indexclauses(List *qual_clauses,
										   List *indexclauses)
{
	List	   *indexquals = NIL;	/* not computed till needed */
	ListCell   *lc;

	foreach(lc, qual_clauses)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, lc);

		/* predicate_implied_by() assumes its first input is immutable */
		if (!restriction_is_or_clause(rinfo) ||
			contain_mutable_functions((Node *) rinfo->clause))
			continue;

		if (indexquals == NIL)
			indexquals =
				get_actual_clauses(get_quals_from_indexclauses(indexclauses));

		if (predicate_implied_by(list_make1(rinfo->clause), indexquals, false))
			qual_clauses = foreach_delete_current(qual_clauses, lc);
	}

	return qual_clauses;
}

/*
 * yb_bitmap_index_selectivity
 *	  Selectivity of a bitmap index scan of the path.
 *
 * It counts the index conditions and the clauses that it expects the scan to
 * apply as storage filters.  The filters are saved in
 * path->yb_bitmap_idx_filters.  choose_bitmap_and() uses them to keep two
 * paths that apply the same clause out of one BitmapAnd.  Such a BitmapAnd
 * would count the selectivity of the clause twice.
 */
static Selectivity
yb_bitmap_index_selectivity(IndexPath *path,
							PlannerInfo *root,
							List *qpquals,
							Oid baserel_oid,
							List *index_conds)
{
	IndexOptInfo *index = path->indexinfo;
	List	   *filter_quals;
	List	   *all_index_quals = NIL;
	List	   *index_remote_quals = NIL;
	List	   *selectivity_quals;
	Selectivity	sel;

	if (path->yb_bitmap_idx_pushdowns)
		filter_quals = path->yb_bitmap_idx_pushdowns;
	else
		filter_quals = qpquals;		/* single scan node bitmap plan */

	if (filter_quals)
	{
		bool		index_only = (path->path.pathtype == T_IndexOnlyScan);
		List	   *local_quals = NIL;
		List	   *rel_remote_quals = NIL;
		List	   *rel_colrefs = NIL;
		List	   *index_colrefs = NIL;
		Bitmapset  *non_pushable_attnums = NULL;

		if (index_only && index->yb_num_decoded_pk_cols > 0)
			non_pushable_attnums = yb_get_non_pushable_attnums(index);

		yb_extract_pushdown_restrictinfos(filter_quals,
										  index,
										  true, /* bitmapindex */
										  &local_quals,
										  &rel_remote_quals,
										  &rel_colrefs,
										  &index_remote_quals,
										  &index_colrefs,
										  baserel_oid,
										  non_pushable_attnums);

		bms_free(non_pushable_attnums);
		list_free(local_quals);
		list_free(rel_remote_quals);
		list_free(rel_colrefs);
		list_free(index_colrefs);
	}

	path->yb_bitmap_idx_filters = index_remote_quals;
	all_index_quals = list_concat_copy(index_remote_quals, index_conds);

	/*
	 * As in genericcostestimate(), a partial index's predicate counts when
	 * the quals do not imply it: the bitmap holds rows of the index only.
	 */
	selectivity_quals = add_predicate_to_index_quals(index, all_index_quals);

	sel = clauselist_selectivity(root, selectivity_quals,
								 index->rel->relid, JOIN_INNER, NULL);

	if (selectivity_quals != all_index_quals)
		list_free(selectivity_quals);
	list_free(all_index_quals);

	return sel;
}

/*
 * yb_base_table_result_pages
 *	  Number of read responses (pages) the base-table fetch of a scan takes.
 *
 * Three sources:
 *   - precomputed_result_pages > 0: caller already sized the page count
 *     (e.g. colocated parallel, where DocDB bundles index+table into a
 *     single RPC per parallel index range).  Used as-is; the floor/cap
 *     blocks below still apply.
 *   - parallel without precomputed: byte-cap by the RPC layer's
 *     max-response size (parallel scans lift yb_fetch_*_limit; see
 *     yb_scan.c).
 *   - serial without precomputed: yb_get_pagination_metrics().
 */
static Cardinality
yb_base_table_result_pages(Path *path,
						   Cardinality tuples,
						   Cardinality result_tuples,
						   int32 docdb_result_width,
						   Cardinality precomputed_result_pages,
						   Cardinality max_result_pages,
						   Cardinality ybctid_batches_floor,
						   bool fetch_via_ybctid_batches)
{
	Cardinality	result_pages;

	if (precomputed_result_pages > 0.0)
		result_pages = precomputed_result_pages;
	else if (path->parallel_workers > 0)
	{
		Cardinality	page_cap = (Cardinality) YBCGetMaxRpcResponseSize();

		result_pages = ceil(result_tuples * docdb_result_width / page_cap);
		if (result_pages < 1.0)
			result_pages = 1.0;
	}
	else
	{
		yb_get_pagination_metrics(result_tuples, docdb_result_width,
								  &result_pages, NULL);
	}

	/*
	 * For ybctid-batched fetches (non-colocated index scan, bitmap heap
	 * scan), the table-fetch RPC count cannot fall below the number of
	 * ybctid batches the executor sends.  Two independent lower bounds
	 * apply: the row-based batch count (yb_fetch_row_limit; 0 means no
	 * floor) and the per-worker fan-out from the index side
	 * (ybctid_batches_floor), since byte-size pagination can split one
	 * row-batch into multiple ybctid pages.  Colocated scans bundle the
	 * index walk and table fetch into a single RPC and bypass both.
	 */
	if (fetch_via_ybctid_batches)
	{
		int32		ybctid_batch_size = (yb_fetch_row_limit > 0
										 ? yb_fetch_row_limit : INT_MAX);
		Cardinality	ybctid_batch_count =
			ceil(tuples / (Cardinality) ybctid_batch_size);

		if (result_pages < ybctid_batch_count)
			result_pages = ybctid_batch_count;
		if (result_pages < ybctid_batches_floor)
			result_pages = ybctid_batches_floor;
	}

	if (max_result_pages > 0.0 && result_pages > max_result_pages)
		result_pages = max_result_pages;

	return result_pages;
}

/*
 * yb_add_base_table_fetch_cost
 *	  Cost of looking up `tuples` base-table rows and shipping the
 *	  `result_tuples` that pass the storage filters in `result_pages`
 *	  responses (yb_base_table_result_pages); the row-proportional part is
 *	  split by first_batch_frac (yb_charge_startup_cost_by_first_batch), and
 *	  the first response's share of it is returned.
 */
static Cost
yb_add_base_table_fetch_cost(Cardinality tuples,
							 Cardinality result_tuples,
							 int32 docdb_result_width,
							 Cardinality result_pages,
							 Cost per_seek_cost,
							 Cost per_next_cost,
							 Oid tablespace_id,
							 double first_batch_frac,
							 Cardinality *num_seeks,
							 Cardinality *num_nexts,
							 Cost *startup_cost,
							 Cost *run_cost)
{
	Cost		per_roundtrip_cost;
	Cost		per_mb_transfer_cost;
	Cost		startup_share = 0;

	/* Base table lookup cost */
	*num_seeks += tuples;
	*num_nexts += tuples;

	/* Add cost of first seek to startup cost */
	*startup_cost += per_seek_cost;
	startup_share +=
		yb_charge_startup_cost_by_first_batch((tuples - 1) * per_seek_cost,
											  first_batch_frac,
											  startup_cost, run_cost);
	startup_share +=
		yb_charge_startup_cost_by_first_batch(tuples * per_next_cost,
											  first_batch_frac,
											  startup_cost, run_cost);

	/* Result transfer cost */
	yb_get_roundtrip_transfer_costs(tablespace_id,
									&per_roundtrip_cost,
									&per_mb_transfer_cost);

	/* Network roundtrip cost is added to startup cost */
	*startup_cost += per_roundtrip_cost;
	*run_cost += (result_pages - 1) * per_roundtrip_cost;
	startup_share +=
		yb_charge_startup_cost_by_first_batch(result_tuples *
											  docdb_result_width *
											  per_mb_transfer_cost / MEGA,
											  first_batch_frac,
											  startup_cost, run_cost);

	/*
	 * Seeks for pages beyond the first.  A fractional parallel per-executor
	 * page count (< 1, when there are fewer parallel ranges than executors)
	 * means an executor often processes zero pages and therefore zero seeks --
	 * never a negative number, so clamp the surplus at zero.
	 */
	Cardinality	extra_result_pages = fmax(0.0, result_pages - 1);

	*num_seeks += extra_result_pages;
	*run_cost += extra_result_pages * per_seek_cost;

	return startup_share;
}

/*
 * yb_saop_const_bounds
 *		Smallest and largest non-null element of an IN-list condition's Const
 *		array, as Consts of the element type, and the element count.  Returns
 *		false when the array is not a plain Const or its element type has no
 *		btree ordering; an empty or all-null array returns true with no bounds
 *		and 'num_elems' 0.
 */
static bool
yb_saop_const_bounds(ScalarArrayOpExpr *saop, Const **min_const,
					 Const **max_const, int *num_elems)
{
	Node	   *rhs;
	Const	   *arr_const;
	ArrayType  *arrayval;
	Oid			elemtype;
	int16		elmlen;
	bool		elmbyval;
	char		elmalign;
	Datum	   *elemValues;
	bool	   *elemNulls;
	int			numElems;
	TypeCacheEntry *typeCache;
	Oid			ltOp;
	FmgrInfo	cmpFmgr;
	bool		first = true;
	Datum		minVal = 0;
	Datum		maxVal = 0;

	*min_const = NULL;
	*max_const = NULL;
	*num_elems = 0;

	if (list_length(saop->args) != 2)
		return false;
	rhs = (Node *) lsecond(saop->args);

	/* Only handle a plain Const array; bail out on coercions. */
	if (!IsA(rhs, Const))
		return false;
	arr_const = (Const *) rhs;
	if (arr_const->constisnull)
		return true;

	arrayval = DatumGetArrayTypeP(arr_const->constvalue);
	elemtype = ARR_ELEMTYPE(arrayval);
	get_typlenbyvalalign(elemtype, &elmlen, &elmbyval, &elmalign);
	deconstruct_array(arrayval, elemtype, elmlen, elmbyval, elmalign,
					  &elemValues, &elemNulls, &numElems);
	if (numElems <= 0)
		return true;

	typeCache = lookup_type_cache(elemtype, TYPECACHE_BTREE_OPFAMILY);
	if (typeCache->btree_opf == InvalidOid)
		return false;
	ltOp = get_opfamily_member(typeCache->btree_opf, elemtype, elemtype,
							   BTLessStrategyNumber);
	if (!OidIsValid(ltOp))
		return false;
	fmgr_info(get_opcode(ltOp), &cmpFmgr);

	for (int i = 0; i < numElems; i++)
	{
		if (elemNulls[i])
			continue;
		if (first)
		{
			minVal = maxVal = elemValues[i];
			first = false;
		}
		else if (DatumGetBool(FunctionCall2Coll(&cmpFmgr, saop->inputcollid,
												maxVal, elemValues[i])))
			maxVal = elemValues[i];
		else if (DatumGetBool(FunctionCall2Coll(&cmpFmgr, saop->inputcollid,
												elemValues[i], minVal)))
			minVal = elemValues[i];
	}
	if (first)
		return true;

	*min_const = makeConst(elemtype, -1, arr_const->constcollid, elmlen,
						   minVal, false, elmbyval);
	*max_const = makeConst(elemtype, -1, arr_const->constcollid, elmlen,
						   maxVal, false, elmbyval);
	*num_elems = numElems;
	return true;
}

/*
 * yb_estimate_saop_bounding_range_selectivity
 *      For an IN-list-style ScalarArrayOpExpr (col OP ANY (Const_array)),
 *      estimate the selectivity of the bounding range
 *      [min(array), max(array)] -- the index range actually walked to
 *      expand the IN-list, as opposed to the much smaller matched
 *      selectivity (sparse IN-lists ~ 1, clustered IN-lists ~ 0).
 *
 *      Returns false (outputs unchanged) when the clause is not a SAOP,
 *      the rhs is not a non-null Const array, the executor cannot bind the
 *      array to the index column, or no btree comparator is available for
 *      the element type and the SAOP operator.
 */
static bool
yb_estimate_saop_bounding_range_selectivity(PlannerInfo *root,
											RestrictInfo *rinfo,
											Index baserel_relid,
											Selectivity *selectivity,
											int *num_array_elements)
{
	ScalarArrayOpExpr *saop;
	Node	   *lhs;
	Const	   *minConst;
	Const	   *maxConst;
	int			numElems;
	Oid			elemtype;
	TypeCacheEntry *typeCache;
	Oid			lefttype;
	Oid			righttype;
	Oid			leOp;
	Oid			geOp;
	Expr	   *geExpr;
	Expr	   *leExpr;
	List	   *cl;

	if (rinfo == NULL || !IsA(rinfo->clause, ScalarArrayOpExpr))
		return false;

	saop = (ScalarArrayOpExpr *) rinfo->clause;
	if (!yb_saop_const_bounds(saop, &minConst, &maxConst, &numElems))
		return false;
	if (minConst == NULL)
	{
		*selectivity = 0.0;
		*num_array_elements = 0;
		return true;
	}

	/*
	 * The executor binds the IN-list to the index only for the type pairs
	 * YbIsScanCompatible accepts, e.g. not (name, text); otherwise no
	 * bounding range is walked.
	 */
	op_input_types(saop->opno, &lefttype, &righttype);
	if (!YbIsScanCompatible(lefttype, righttype,
							false /* is_value_scalar */ , (Datum) 0))
		return false;

	/*
	 * Look up btree '<=', '>=' for the SAOP operator's input types in the
	 * element type's opfamily, to bound lhs.
	 */
	lhs = (Node *) linitial(saop->args);
	elemtype = minConst->consttype;
	typeCache = lookup_type_cache(elemtype, TYPECACHE_BTREE_OPFAMILY);
	leOp = get_opfamily_member(typeCache->btree_opf, lefttype, righttype,
							   BTLessEqualStrategyNumber);
	geOp = get_opfamily_member(typeCache->btree_opf, lefttype, righttype,
							   BTGreaterEqualStrategyNumber);
	if (!OidIsValid(leOp) || !OidIsValid(geOp))
		return false;

	/*
	 * Build (lhs >= minVal AND lhs <= maxVal) and ask the regular
	 * selectivity machinery to evaluate the bounding range.  This
	 * picks up histogram-based range estimates where available.
	 */
	geExpr = make_opclause(geOp, BOOLOID, false,
						   (Expr *) lhs, (Expr *) minConst,
						   InvalidOid, saop->inputcollid);
	leExpr = make_opclause(leOp, BOOLOID, false,
						   (Expr *) lhs, (Expr *) maxConst,
						   InvalidOid, saop->inputcollid);
	cl = list_make2(geExpr, leExpr);

	*selectivity = clauselist_selectivity(root, cl, baserel_relid,
										  JOIN_INNER, NULL);
	*num_array_elements = numElems;
	return true;
}

/*
 * yb_distinct_skip_cost
 *		Seek-forward share and nexts (or prevs) of one distinct scan skip that
 *		has to cover 'distance' rows to reach the next group.
 *
 * A forward skip goes through SeekForward, which tries MAX_NEXTS_TO_AVOID_SEEK
 * nexts before it seeks; with the next that read the row, a group of up to
 * MAX_NEXTS_TO_AVOID_SEEK + 1 rows is left with nexts alone.  A backward skip
 * goes through SeekPrevDocKey, which seeks unconditionally, so only a one-row
 * group, where the read itself lands on the previous group, avoids the seek,
 * and every other skip costs one seek plus the prev that follows it.  Both
 * shares ramp linearly over the last row before the threshold, so that the
 * estimate moves continuously with the group size instead of flipping at it.
 */
static void
yb_distinct_skip_cost(Cardinality distance, bool backward,
					  double *seek_forward_share, Cardinality *skip_nexts)
{
	if (backward)
	{
		*seek_forward_share = fmin(fmax(2.0 - distance, 0.0), 1.0);
		*skip_nexts = 1.0 + (1.0 - *seek_forward_share);
	}
	else
	{
		const Cardinality nexts_max = MAX_NEXTS_TO_AVOID_SEEK + 1;

		*seek_forward_share = fmin(fmax(nexts_max + 1.0 - distance, 0.0), 1.0);
		*skip_nexts = fmin(distance, nexts_max);
	}
}

/*
 * yb_distinct_group_size_profile
 *		Averages yb_distinct_skip_cost over the groups of a single-column
 *		prefix using the column's MCV frequencies, each MCV value being one
 *		group of freq * tuples rows and the values outside the list sharing the
 *		remaining rows evenly; the skip of every group starts after the
 *		'passed_share' of its rows.  Returns false without MCV statistics.
 *
 * The mean group size misjudges a skewed column: the frequent values form
 * groups that seek while the long tail skips with nexts, and the mean sits
 * between the two regimes.  The profile covers the whole column: a range
 * condition on it narrows the group count but not the mix of group sizes.
 */
static bool
yb_distinct_group_size_profile(PlannerInfo *root, Node *prefix_expr,
							   Cardinality tuples, Cardinality ndv,
							   double passed_share, bool backward,
							   double *seek_forward_share,
							   Cardinality *skip_nexts)
{
	VariableStatData vardata;
	AttStatsSlot sslot;
	double		mcv_freq = 0.0;
	double		share_sum = 0.0;
	Cardinality	nexts_sum = 0.0;
	Cardinality	rest_groups;

	examine_variable(root, prefix_expr, 0, &vardata);
	if (!HeapTupleIsValid(vardata.statsTuple) ||
		!get_attstatsslot(&sslot, vardata.statsTuple, STATISTIC_KIND_MCV,
						  InvalidOid, ATTSTATSSLOT_NUMBERS))
	{
		ReleaseVariableStats(vardata);
		return false;
	}

	for (int i = 0; i < sslot.nnumbers; i++)
	{
		double		share;
		Cardinality	nexts;

		mcv_freq += sslot.numbers[i];
		yb_distinct_skip_cost(fmax(sslot.numbers[i] * tuples, 1.0) *
							  (1.0 - passed_share),
							  backward, &share, &nexts);
		share_sum += share;
		nexts_sum += nexts;
	}

	rest_groups = fmax(ndv - sslot.nnumbers, 0.0);
	if (rest_groups > 0.0)
	{
		double		share;
		Cardinality	nexts;

		yb_distinct_skip_cost(fmax((1.0 - fmin(mcv_freq, 1.0)) * tuples /
								   rest_groups, 1.0) * (1.0 - passed_share),
							  backward, &share, &nexts);
		share_sum += rest_groups * share;
		nexts_sum += rest_groups * nexts;
	}

	*seek_forward_share = share_sum / (sslot.nnumbers + rest_groups);
	*skip_nexts = nexts_sum / (sslot.nnumbers + rest_groups);

	free_attstatsslot(&sslot);
	ReleaseVariableStats(vardata);
	return true;
}

/*
 * The values an equality or IN-list index condition lists, without the NULL
 * elements.  'cmptype' is the type the opfamily compares them as, which for
 * a polymorphic opfamily (anyenum) is not their own type 'valuetype'.
 */
typedef struct YbListedValues
{
	Oid			eq_op;			/* the condition's = operator */
	Oid			inputcollid;
	bool		is_in_list;		/* = ANY, not a single equality */
	Oid			valuetype;
	Oid			cmptype;
	int16		typlen;
	bool		typbyval;
	int			nvalues;
	Datum	   *values;
} YbListedValues;

/*
 * yb_get_listed_values
 *		Returns the values of 'clause' when it is an equality or an IN-list
 *		(= ANY) condition of opfamily 'opfamily' with a constant comparison
 *		value, NULL otherwise.
 */
static YbListedValues *
yb_get_listed_values(Expr *clause, Oid opfamily)
{
	YbListedValues *lv;
	Node	   *rhs;
	Oid			opno;
	int			strategy;
	Oid			lefttype;

	if (is_opclause(clause) && list_length(((OpExpr *) clause)->args) == 2)
	{
		opno = ((OpExpr *) clause)->opno;
		rhs = get_rightop(clause);
	}
	else if (IsA(clause, ScalarArrayOpExpr) &&
			 ((ScalarArrayOpExpr *) clause)->useOr &&
			 list_length(((ScalarArrayOpExpr *) clause)->args) == 2)
	{
		opno = ((ScalarArrayOpExpr *) clause)->opno;
		rhs = (Node *) lsecond(((ScalarArrayOpExpr *) clause)->args);
	}
	else
		return NULL;
	if (!IsA(rhs, Const) || ((Const *) rhs)->constisnull ||
		get_op_opfamily_strategy(opno, opfamily) != BTEqualStrategyNumber)
		return NULL;

	lv = (YbListedValues *) palloc(sizeof(YbListedValues));
	lv->eq_op = opno;
	get_op_opfamily_properties(opno, opfamily, false,
							   &strategy, &lefttype, &lv->cmptype);
	if (is_opclause(clause))
	{
		lv->inputcollid = ((OpExpr *) clause)->inputcollid;
		lv->is_in_list = false;
		lv->valuetype = ((Const *) rhs)->consttype;
		get_typlenbyval(lv->valuetype, &lv->typlen, &lv->typbyval);
		lv->nvalues = 1;
		lv->values = (Datum *) palloc(sizeof(Datum));
		lv->values[0] = ((Const *) rhs)->constvalue;
	}
	else
	{
		ArrayType  *arrayval = DatumGetArrayTypeP(((Const *) rhs)->constvalue);
		char		typalign;
		Datum	   *elems;
		bool	   *nulls;
		int			nelems;

		lv->inputcollid = ((ScalarArrayOpExpr *) clause)->inputcollid;
		lv->is_in_list = true;
		lv->valuetype = ARR_ELEMTYPE(arrayval);
		get_typlenbyvalalign(lv->valuetype, &lv->typlen, &lv->typbyval,
							 &typalign);
		deconstruct_array(arrayval, lv->valuetype, lv->typlen, lv->typbyval,
						  typalign, &elems, &nulls, &nelems);
		lv->values = (Datum *) palloc(sizeof(Datum) * Max(nelems, 1));
		lv->nvalues = 0;
		for (int i = 0; i < nelems; i++)
		{
			if (!nulls[i])
				lv->values[lv->nvalues++] = elems[i];
		}
	}
	return lv;
}

/*
 * yb_index_rows_before_value
 *		Selectivity of the values of 'indexkey' that a scan meeting them in
 *		ascending ('ascending') or descending order meets before 'value', the
 *		comparison value of operator 'op', plus the rows of 'value' itself when
 *		'exclusive'.  'value' need not be a constant.
 */
static Selectivity
yb_index_rows_before_value(PlannerInfo *root, RelOptInfo *baserel,
						   Expr *indexkey, Oid opfamily, Oid op, Expr *value,
						   Oid inputcollid, bool ascending, bool exclusive)
{
	int			strategy;
	Oid			lefttype;
	Oid			righttype;
	Oid			before_op;
	Expr	   *before;

	get_op_opfamily_properties(op, opfamily, false,
							   &strategy, &lefttype, &righttype);
	if (ascending)
		strategy = exclusive ? BTLessEqualStrategyNumber :
			BTLessStrategyNumber;
	else
		strategy = exclusive ? BTGreaterEqualStrategyNumber :
			BTGreaterStrategyNumber;
	before_op = get_opfamily_member(opfamily, lefttype, righttype, strategy);
	if (!OidIsValid(before_op))
		return 0.0;
	before = make_opclause(before_op, BOOLOID, false, indexkey, value,
						   InvalidOid, inputcollid);
	return clauselist_selectivity(root, list_make1(before), baserel->relid,
								  JOIN_INNER, NULL);
}

/*
 * yb_index_first_listed_value
 *		Index into first->values of the value, in ascending ('ascending') or
 *		descending order, that the constant conditions 'ranges' and the other
 *		listed values 'lists' accept, or -1 when none does.
 *
 * DocDB drops the listed values a range condition on the column rejects,
 * checks an equality against every list, and intersects IN lists of the same
 * element type; it leaves an IN list of another element type to a recheck.
 * A condition the opfamily has no operator for, at the listed values' type,
 * counts as accepting.
 */
static int
yb_index_first_listed_value(YbListedValues *first, List *ranges, List *lists,
							Oid opfamily, bool ascending)
{
	int			nchecks = list_length(ranges) + list_length(lists) - 1;
	FmgrInfo   *check_fns = (FmgrInfo *) palloc0(sizeof(FmgrInfo) *
												 Max(nchecks, 1));
	bool	   *check_valid = (bool *) palloc0(sizeof(bool) * Max(nchecks, 1));
	Oid			lt_op;
	FmgrInfo	lt_fn;
	int			first_match = -1;
	int			c;
	ListCell   *lc;

	lt_op = get_opfamily_member(opfamily, first->cmptype, first->cmptype,
								BTLessStrategyNumber);
	if (!OidIsValid(lt_op))
		return -1;
	fmgr_info(get_opcode(lt_op), &lt_fn);

	c = 0;
	foreach(lc, ranges)
	{
		OpExpr	   *op = (OpExpr *) lfirst(lc);
		int			strategy;
		Oid			lefttype;
		Oid			righttype;
		Oid			check_op;

		get_op_opfamily_properties(op->opno, opfamily, false,
								   &strategy, &lefttype, &righttype);
		check_op = get_opfamily_member(opfamily, first->cmptype, righttype,
									   strategy);
		if ((check_valid[c] = OidIsValid(check_op)))
			fmgr_info(get_opcode(check_op), &check_fns[c]);
		c++;
	}
	for_each_from(lc, lists, 1)
	{
		YbListedValues *other = (YbListedValues *) lfirst(lc);
		Oid			check_op;

		check_op = get_opfamily_member(opfamily, first->cmptype,
									   other->cmptype, BTEqualStrategyNumber);
		check_valid[c] = OidIsValid(check_op) &&
			!(first->is_in_list && other->is_in_list &&
			  first->valuetype != other->valuetype);
		if (check_valid[c])
			fmgr_info(get_opcode(check_op), &check_fns[c]);
		c++;
	}

	for (int i = 0; i < first->nvalues; i++)
	{
		Datum		value = first->values[i];
		bool		accepted = true;

		c = 0;
		foreach(lc, ranges)
		{
			OpExpr	   *op = (OpExpr *) lfirst(lc);
			Const	   *rhs = (Const *) get_rightop((Expr *) op);

			if (accepted && check_valid[c])
				accepted = DatumGetBool(FunctionCall2Coll(&check_fns[c],
														  op->inputcollid,
														  value,
														  rhs->constvalue));
			c++;
		}
		for_each_from(lc, lists, 1)
		{
			YbListedValues *other = (YbListedValues *) lfirst(lc);
			bool		listed = !check_valid[c];

			for (int j = 0; j < other->nvalues && !listed; j++)
				listed = DatumGetBool(FunctionCall2Coll(&check_fns[c],
														other->inputcollid,
														value,
														other->values[j]));
			accepted = accepted && listed;
			c++;
		}
		if (!accepted)
			continue;
		if (first_match < 0 ||
			DatumGetBool(FunctionCall2Coll(&lt_fn, first->inputcollid,
										   ascending ? value :
										   first->values[first_match],
										   ascending ?
										   first->values[first_match] :
										   value)))
			first_match = i;
	}
	return first_match;
}

/*
 * yb_distinct_rows_before_match
 *		Fraction of the rows of index column 'indexcol' that the scan meets
 *		before the first row its index conditions 'conds' accept, within each
 *		value of the index columns before it.  For the key column past a
 *		distinct prefix, that is the share of a group the scan steps over to
 *		reach the group's first match.
 *
 * The scan meets the column's values in ascending order when it runs forward
 * over an ASC column or backward over a DESC one, and in descending order
 * otherwise.  When an equality or IN-list condition lists constant values,
 * DocDB binds only the listed values that every other condition on the
 * column accepts (yb_enable_advanced_index_cond_fold, on by default), so no
 * match comes before the first of those in that order, and it decides.
 * Otherwise the tightest bound on the side the scan comes from decides: a
 * lower bound (>, >= or =) in ascending order, an upper bound (<, <= or =)
 * in descending order, at its estimated position when its comparison value
 * is not a constant.  The rows before a value are those that precede it in
 * that order, plus the value's own rows when the bound excludes it.  A
 * listed value no row holds counts as present, as it does in the group
 * count (TODO(#34776)).
 *
 * No NULL passes these conditions or IS NOT NULL, so when one is present the
 * NULLs the scan meets first are before the match too, unless the index
 * predicate keeps NULLs out of the index.
 */
static Selectivity
yb_distinct_rows_before_match(PlannerInfo *root, RelOptInfo *baserel,
							  IndexOptInfo *index, int indexcol, List *conds,
							  bool backward)
{
	Expr	   *indexkey =
		((TargetEntry *) list_nth(index->indextlist, indexcol))->expr;
	Oid			opfamily = index->opfamily[indexcol];
	bool		ascending = (backward == (index->reverse_sort != NULL &&
										  index->reverse_sort[indexcol]));
	bool		rejects_nulls = false;
	List	   *lists = NIL;
	List	   *ranges = NIL;
	List	   *bounds = NIL;
	Selectivity before = 0.0;
	ListCell   *lc;

	foreach(lc, conds)
	{
		Expr	   *clause = lfirst_node(RestrictInfo, lc)->clause;
		YbListedValues *lv;

		if (is_opclause(clause))
		{
			OpExpr	   *op = (OpExpr *) clause;
			Node	   *rhs = get_rightop(clause);

			if (list_length(op->args) != 2 ||
				get_op_opfamily_strategy(op->opno, opfamily) == 0)
				continue;
			rejects_nulls = true;
			if ((lv = yb_get_listed_values(clause, opfamily)) != NULL)
				lists = lappend(lists, lv);
			else if (!IsA(rhs, Const))
				bounds = lappend(bounds, op);
			else if (!((Const *) rhs)->constisnull)
			{
				ranges = lappend(ranges, op);
				bounds = lappend(bounds, op);
			}
		}
		else if (IsA(clause, ScalarArrayOpExpr))
		{
			ScalarArrayOpExpr *saop = (ScalarArrayOpExpr *) clause;

			/* DocDB binds an array condition only when it is an IN-list. */
			if (!saop->useOr ||
				get_op_opfamily_strategy(saop->opno, opfamily) !=
				BTEqualStrategyNumber)
				continue;
			rejects_nulls = true;
			if ((lv = yb_get_listed_values(clause, opfamily)) != NULL)
				lists = lappend(lists, lv);
		}
		else if (IsA(clause, NullTest) &&
				 ((NullTest *) clause)->nulltesttype == IS_NOT_NULL)
			rejects_nulls = true;
	}

	if (lists != NIL)
	{
		YbListedValues *first = (YbListedValues *) linitial(lists);
		int			first_match;
		Const	   *match;

		first_match = yb_index_first_listed_value(first, ranges, lists,
												  opfamily, ascending);

		/* No listed value passes the other conditions: nothing matches. */
		if (first_match < 0)
			return 0.0;
		match = makeConst(first->valuetype, -1,
						  get_typcollation(first->valuetype), first->typlen,
						  first->values[first_match], false, first->typbyval);
		before = yb_index_rows_before_value(root, baserel, indexkey, opfamily,
											first->eq_op, (Expr *) match,
											first->inputcollid, ascending,
											false);
	}
	else
	{
		foreach(lc, bounds)
		{
			OpExpr	   *op = (OpExpr *) lfirst(lc);
			Expr	   *rhs = (Expr *) get_rightop((Expr *) op);
			int			strategy = get_op_opfamily_strategy(op->opno,
															 opfamily);
			bool		exclusive;

			if (strategy == (ascending ? BTGreaterStrategyNumber :
							 BTLessStrategyNumber))
				exclusive = true;
			else if (strategy == BTEqualStrategyNumber ||
					 strategy == (ascending ? BTGreaterEqualStrategyNumber :
								  BTLessEqualStrategyNumber))
				exclusive = false;
			else
				continue;
			before = fmax(before,
						  yb_index_rows_before_value(root, baserel, indexkey,
													 opfamily, op->opno, rhs,
													 op->inputcollid,
													 ascending, exclusive));
		}
	}

	if (rejects_nulls && index->nulls_first != NULL &&
		index->nulls_first[indexcol] != backward)
	{
		NullTest   *not_null = makeNode(NullTest);

		not_null->arg = indexkey;
		not_null->nulltesttype = IS_NOT_NULL;
		not_null->argisrow = false;
		not_null->location = -1;
		if (!predicate_implied_by(list_make1(not_null), index->indpred,
								  false))
		{
			VariableStatData vardata;

			examine_variable(root, (Node *) indexkey, baserel->relid,
							 &vardata);
			if (HeapTupleIsValid(vardata.statsTuple))
				before += ((Form_pg_statistic)
						   GETSTRUCT(vardata.statsTuple))->stanullfrac;
			ReleaseVariableStats(vardata);
		}
	}

	return fmin(before, 1.0);
}

/*
 * yb_estimate_distinct_index_scan
 *		Estimates the DocDB work of a distinct index scan, which returns one
 *		row per distinct value of the index's leading 'prefixlen' key columns.
 *
 * DocDB reads the first row of each prefix group that satisfies the index
 * conditions, then skips to the next group; yb_distinct_skip_cost gives what
 * a skip costs in each scan direction.  The storage filters reference prefix
 * columns only, since the planner widens the prefix over every column a
 * non-index predicate uses, so each sees one value per group and passes or
 * rejects the group as a whole from that one row.
 *
 * Groups are counted the way yb_estimate_seeks_nexts_in_index_scan counts the
 * unique values per prefix group: an equality condition leaves one value, an
 * IN-list at most its element count.  The distance a skip covers is the swept
 * range divided by the groups visited, where only leading equality conditions
 * and the first range or IN-list condition after them narrow the sweep;
 * conditions past that point pick values inside each value of the columns
 * before them, which the next paragraph covers.  For a single-column prefix
 * under a range condition or none, the column's MCV frequencies replace that
 * mean distance (yb_distinct_group_size_profile).
 *
 * A condition on a prefix column after the first picks values inside each
 * value of the columns before it.  The scan enters each of those values from
 * the previous value's last group and steps over the rows the condition
 * rejects before the first value it accepts (yb_distinct_rows_before_match).
 * The step lands on the first group of the value, positioned for the
 * conditions on the later columns too, and the distance between groups
 * leaves the rows it crosses out.  When equalities and IN lists pin every
 * column before it, DocDB moves to the next combination of their values with
 * the condition's near bound already in its seek target.  The step is then
 * not charged; DocDB still pays it past a far bound that is exclusive or
 * absent.
 *
 * Conditions on key columns past the prefix pick rows inside each group and
 * are taken as independent of the prefix: with selectivity s over a group of m
 * rows, the group holds a match with probability 1 - (1 - s)^m.  Every group
 * visited, unless an entry step landed on it, pays a seek-forward (or
 * backward) over the rows the scan meets before any value that the conditions
 * on the first key column past the prefix accept, counted the same way.
 * Conditions on later key columns position the scan too, inside the rows of
 * the first value the columns before them accept, and that positioning is not
 * charged.  A group with a match is then left by a skip that starts from the
 * matched row; a group without one is left from where the positioning landed,
 * without a row read:
 *
 *   one group:  [rows before the first match] [match] [rest] | next group
 *                positioning                   read    exit
 *
 *   seeks     = 1 + entry_seeks                             entering values
 *               + positioned_groups * (1 - position_share)  positioning
 *               + groups * key_yield * (1 - seek_forward_share)
 *                                                           exit, matched
 *               + groups * unmatched_seeks                  exit, unmatched
 *   dir_steps = entry_steps                                 entering values
 *               + positioned_groups * position_steps        positioning
 *               + groups * key_yield * skip_nexts           read and exit
 *               + groups * unmatched_steps                  exit, unmatched
 *
 * where positioned_groups leaves out the groups the entry steps landed on.
 * When every prefix column is pinned and an IN list pins one of them, the
 * scan ends with the last group's row and does not skip after it.  A prefix
 * that equalities alone pin is one group, which the scan leaves by a skip
 * like any other.
 *
 * 'index_conditions_selectivity' covers all index conditions,
 * 'storage_filter_selectivity' the storage filters DocDB evaluates on the
 * rows it reads, and 'backward' the scan direction.
 *
 * Outputs: the seeks and the direction steps (nexts forward, prevs backward)
 * of the index walk, the groups the skip loop visits ('num_groups'), the
 * groups that yield a row ('num_result_groups'), the rows the storage filters
 * see ('num_rows_examined') and the seek-forward share ('seek_forward_frac'),
 * which sizes the block reads.
 */
static void
yb_estimate_distinct_index_scan(PlannerInfo *root,
								IndexOptInfo *index,
								RelOptInfo *baserel,
								int prefixlen,
								List **index_conditions_on_each_column,
								Selectivity index_conditions_selectivity,
								Selectivity storage_filter_selectivity,
								bool backward,
								Cardinality *num_seeks,
								Cardinality *num_dir_steps,
								Cardinality *num_groups,
								Cardinality *num_result_groups,
								Cardinality *num_rows_examined,
								double *seek_forward_frac)
{
	Cardinality	tuples = clamp_row_est(index->tuples);
	Node	   *first_col_expr = NULL;
	Cardinality	first_col_ndv = 1.0;
	bool		profile_groups = false;
	List	   *prefix_exprs = NIL;
	Cardinality	prev_ndv = 1.0;
	Cardinality	groups = 1.0;
	Selectivity prefix_selectivity = 1.0;
	Selectivity swept_selectivity = 1.0;
	bool		swept_range_open = false;
	bool		prefix_enumerated = true;
	bool		prefix_listed = false;
	Cardinality	entered_groups = 0.0;
	Cardinality	entry_rows = 0.0;
	double		entry_seeks = 0.0;
	Cardinality	entry_steps = 0.0;
	Cardinality	positioned_groups;
	Cardinality	group_rows;
	Cardinality	skip_distance;
	Cardinality	skip_nexts;
	double		seek_forward_share;
	Selectivity key_selectivity;
	double		key_yield;
	double		passed_share = 0.0;
	Cardinality	position_rows = 0.0;
	double		position_share = 1.0;
	Cardinality	position_steps = 0.0;
	Cardinality	exit_rows;
	double		unmatched_seeks;
	Cardinality	unmatched_steps;
	double		filter_yield;

	Assert(prefixlen > 0 && prefixlen <= index->nkeycolumns);
	Assert(*num_seeks == 0);
	Assert(*num_dir_steps == 0);

	for (int col = 0; col < prefixlen; col++)
	{
		List	   *conds = index_conditions_on_each_column[col];
		YbIndexCondTypes cond_type = 0;
		int			in_list_length;
		Selectivity col_selectivity = 1.0;
		Cardinality	ndv;
		Cardinality	values_per_group;

		prefix_exprs = lappend(prefix_exprs,
							   ((TargetEntry *) list_nth(index->indextlist,
														 col))->expr);
		ndv = yb_estimate_num_groups(root, prefix_exprs, tuples, NULL, NULL);

		yb_analyze_conditions_on_current_column(root, baserel, index, col,
												conds, &cond_type,
												&in_list_length, NULL);
		if (conds != NIL)
			col_selectivity = clauselist_selectivity(root, conds,
													 baserel->relid,
													 JOIN_INNER, NULL);

		if (col == 0)
		{
			first_col_expr = (Node *) llast(prefix_exprs);
			first_col_ndv = ndv;
			profile_groups = (prefixlen == 1 &&
							  !(cond_type & (EQUALITY_EXPR | IN_EXPR)));
		}

		/*
		 * Entering each value of the columns before this one, the scan steps
		 * over the rows this column's conditions reject before the first
		 * value they accept.  'groups', 'prefix_selectivity' and
		 * 'prefix_enumerated' still cover the columns before this one.  A
		 * value an earlier column's step entered is landed by that step,
		 * whose seek target carries this column's bound too, so only the
		 * other values pay this column's step.
		 */
		if (conds != NIL && !prefix_enumerated && groups > 0.0)
		{
			Cardinality	rows_before =
				clamp_row_est(prefix_selectivity * tuples) / groups *
				yb_distinct_rows_before_match(root, baserel, index, col, conds,
											  backward);

			if (rows_before > 0.0)
			{
				double		share;
				Cardinality	steps;

				yb_distinct_skip_cost(rows_before + 1.0, backward,
									  &share, &steps);
				entry_rows += groups * rows_before;
				entry_seeks += (groups - entered_groups) * (1.0 - share);
				entry_steps += (groups - entered_groups) * (steps - 1.0);
				entered_groups = groups;
			}
		}

		values_per_group = clamp_row_est(col_selectivity * ndv / prev_ndv);
		if (cond_type & EQUALITY_EXPR)
			values_per_group = 1.0;
		else if (cond_type & IN_EXPR)
			values_per_group = fmin(values_per_group,
									(Cardinality) in_list_length);
		groups *= values_per_group;
		prefix_selectivity *= col_selectivity;
		if (!(cond_type & (EQUALITY_EXPR | IN_EXPR)))
			prefix_enumerated = false;
		if (cond_type & IN_EXPR)
			prefix_listed = true;

		if (!swept_range_open)
		{
			if (cond_type & EQUALITY_EXPR)
				swept_selectivity *= col_selectivity;
			else
			{
				Selectivity range_selectivity = col_selectivity;

				if (cond_type & IN_EXPR)
				{
					/*
					 * The sweep spans the IN-list's bounding range, not just
					 * its matches; without constant bounds assume the whole
					 * column.  Hash order scatters a hash column's values, so
					 * its list spans the column whatever the values.
					 */
					ListCell   *lc;

					range_selectivity = 1.0;
					foreach(lc, col < index->nhashcolumns ? NIL : conds)
					{
						Selectivity bsel;
						int			nelems;

						if (yb_estimate_saop_bounding_range_selectivity(root,
																		lfirst_node(RestrictInfo, lc),
																		baserel->relid,
																		&bsel,
																		&nelems))
							range_selectivity = fmin(range_selectivity, bsel);
					}
				}
				swept_selectivity *= range_selectivity;
				swept_range_open = true;
			}
		}
		prev_ndv = ndv;
	}
	list_free(prefix_exprs);

	groups = clamp_row_est(groups);
	group_rows = clamp_row_est(prefix_selectivity * tuples) / groups;
	skip_distance = fmax((clamp_row_est(swept_selectivity * tuples) -
						  entry_rows) / groups,
						 group_rows);

	key_selectivity = (prefix_selectivity > 0.0) ?
		fmin(index_conditions_selectivity / prefix_selectivity, 1.0) : 1.0;
	key_yield = (key_selectivity >= 1.0) ?
		1.0 : 1.0 - pow(1.0 - key_selectivity, group_rows);
	if (prefixlen < index->nkeycolumns &&
		index_conditions_on_each_column[prefixlen] != NIL)
	{
		passed_share =
			yb_distinct_rows_before_match(root, baserel, index, prefixlen,
										  index_conditions_on_each_column[prefixlen],
										  backward);
		position_rows = group_rows * passed_share;
	}

	filter_yield = fmin(fmax(storage_filter_selectivity, 0.0), 1.0);

	/*
	 * The skip starts from the matched row, so it covers the rest of the
	 * group only; the row read it starts with is not floored away, as the
	 * positioning may have crossed into the next group and left nothing to
	 * skip.
	 */
	exit_rows = fmax(skip_distance - position_rows, 0.0);
	yb_distinct_skip_cost(exit_rows, backward,
						  &seek_forward_share, &skip_nexts);
	if (profile_groups)
		yb_distinct_group_size_profile(root, first_col_expr, tuples,
									   first_col_ndv, passed_share,
									   backward, &seek_forward_share,
									   &skip_nexts);

	/*
	 * A group without a match is left from where the positioning landed,
	 * without the row read.  Forward that is the seek-forward's nexts over
	 * the rest of the group, which grow with the rows left, so the mean rows
	 * left after the positioning carry the groups it crossed entirely.
	 * Backward the exit is a seek and the prev after it whenever the
	 * positioning landed inside the group, so the groups it crossed, whose
	 * rows the scan all meets before the first accepted value, are taken out
	 * of the share.
	 */
	if (backward)
	{
		unmatched_seeks = fmax(1.0 - key_yield - pow(passed_share, group_rows),
							   0.0);
		unmatched_steps = unmatched_seeks;
	}
	else
	{
		unmatched_seeks = (1.0 - key_yield) * (1.0 - seek_forward_share);
		unmatched_steps = (1.0 - key_yield) *
			fmin(exit_rows, (Cardinality) MAX_NEXTS_TO_AVOID_SEEK);
	}

	/*
	 * Reaching the first match is a skip over the rows before it without
	 * the row read that a skip starts with.
	 */
	if (position_rows > 0.0)
	{
		yb_distinct_skip_cost(position_rows + 1.0, backward,
							  &position_share, &position_steps);
		position_steps -= 1.0;
	}

	/*
	 * Every group visited is positioned and left by a skip; only a group
	 * with a match reads its row, the step the skip starts with.  The groups
	 * an entry step landed on were positioned by it.  When an IN list's
	 * values pin a prefix column and the other prefix columns are pinned
	 * too, the scan ends with the last group's row and does not skip after
	 * it: forward that saves the skip's seek and nexts, backward only its
	 * seek.
	 */
	*num_groups = groups;
	*num_result_groups = clamp_row_est(groups * key_yield * filter_yield);
	*num_rows_examined = clamp_row_est(groups * key_yield);
	positioned_groups = fmax(groups - entered_groups, 0.0);
	*num_seeks = 1.0 + entry_seeks +
		positioned_groups * (1.0 - position_share) +
		groups * (key_yield * (1.0 - seek_forward_share) + unmatched_seeks);
	*num_dir_steps = entry_steps + positioned_groups * position_steps +
		groups * (key_yield * skip_nexts + unmatched_steps);
	if (prefix_enumerated && prefix_listed)
	{
		*num_seeks -= key_yield * (1.0 - seek_forward_share) + unmatched_seeks;
		if (!backward)
			*num_dir_steps -= key_yield * (skip_nexts - 1.0) + unmatched_steps;
	}
	*seek_forward_frac = seek_forward_share;
}

/*
 * yb_cost_index
 *		Determines and returns the cost of scanning a relation using an index.
 *		This is simlar to cost_index function but tailored for YB.
 *
 * 'path' describes the indexscan under consideration, and is complete
 *		except for the fields to be set by this routine
 * 'loop_count' is the number of repetitions of the indexscan to factor into
 *		estimates of caching behavior.
 *
 * In addition to rows, startup_cost and total_cost, yb_cost_index() sets the
 * path's indextotalcost and indexselectivity fields, and yb_plan_info's
 * estimated_num_bmscan_* fields.  These values will be needed if the IndexPath
 * is used in a BitmapIndexScan.
 *
 * NOTE: path->indexquals must contain only clauses usable as index
 * restrictions.  Any additional quals evaluated as qpquals may reduce the
 * number of returned tuples, but they won't reduce the number of tuples
 * we have to fetch from the table, so they don't reduce the scan cost.
 *
 * YB specific cost components:
 *								PK	Non-PK	  Non-PK  Index-  Bitmap
 *									non-colo  colo	  Only	  Scan
 * =================================================================
 * (a) index SST file reads			   o		o		o	  Non-PK
 * (b) index seeks/nexts		 o	   o		o		o		o
 * (c) ybctid xfer					   o						o
 * (d) table SST file reads		 o	   o		o				PK
 * (e) base table seeks/nexts		   o		o
 * (f) result xfer				 o	   o		o		o
 *
 *	 - YB PK storage is the base table itself.	No separate base table fetch
 *	   step involved in IndexScan path using PK.  No (a), (c) and (e).
 *	 - Colocated non-PK IndexScan doesn't transfer the ybctids back and forth
 *	   between DocDB and PG.  No (c).
 *	 - An IndexScan path represents both IndexScan and BitmapIndexScan
 *	   execution nodes.	 (See "NOTE" bove.)	 In a bitmap plan, ybctids from
 *	   multiple BitmapIndexScan nodes are combined together then YbBitmapTableScan
 *	   fetches corresponding base table rows.  The cost of base table access is
 *	   computed by `yb_cost_bitmap_table_scan`.
 *
 * TODO(#20955) : Aggregate pushdown to DocDB is not modeled. We should detect
 * if aggregate functions are being pushed down, in which case we need not
 * transfer rows from DocDB to pggate.
 *
 * This scan is costed as if it pulls all of its rows, even when it is the
 * inner of a Batched Nested Loop whose LIMIT-driven first-batch optimization
 * pushes a smaller per-batch limit down at run time.  Accounting for that is
 * left to the consuming BNL node (initial_cost_nestloop), matching
 * PostgreSQL's convention that only the consumer prices in a LIMIT; pricing it
 * in here too would double-count the savings.
 *
 * A distinct index scan (yb_index_path_info.yb_distinct_prefixlen > 0) is
 * costed here too: yb_estimate_distinct_index_scan supplies the seeks and
 * direction steps of its skip loop and the prefix groups it returns, and that
 * group count takes the place of the matched-tuple count for everything
 * downstream of the index walk: result transfer, base-table lookups, storage
 * filter evaluation, the first-response share and the path's row estimate.
 * Block reads count one block per group visited once the skips seek.
 */
void
yb_cost_index(IndexPath *path, PlannerInfo *root, double loop_count,
			  bool partial_path)
{
	uint64		enable_mask;
	IndexOptInfo *index = path->indexinfo;
	bool		is_primary_index;
	Oid			index_tablespace_id = index->reltablespace;

	if (index->hypothetical)
	{
		is_primary_index = false;
	}
	else
	{
		Relation	index_rel = RelationIdGetRelation(index->indexoid);

		is_primary_index = index_rel->rd_index->indisprimary;
		RelationClose(index_rel);
	}
	RelOptInfo *baserel = index->rel;
	bool		index_only = (path->path.pathtype == T_IndexOnlyScan);
	List	   *qpquals;
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	Cost		even_run_cost = 0;
	Cost		startup_rows_cost = 0;
	Selectivity index_conditions_selectivity;
	Selectivity index_selectivity;
	Selectivity all_conditions_and_remote_filters_selectivity;
	Cardinality	num_index_tuples_matched;
	List	   *index_conditions;
	int			index_col;
	ListCell   *lc;
	RangeTblEntry *rte;
	Oid			baserel_oid;
	int32		index_tuple_width;

	/* TODO: Plug here the actual number of key-value pairs per tuple */
	int			num_key_value_pairs_per_tuple = YB_DEFAULT_NUM_KEY_VALUE_PAIRS_PER_TUPLE;

	/* TODO: Plug here the actual number of SST files for this index */
	int			num_sst_files = YB_DEFAULT_NUM_SST_FILES_PER_TABLE;
	Cost		per_merge_cost;
	Cost		index_per_seek_cost;
	Cost		baserel_per_seek_cost;

	/* TODO: Plug here the actual number of key-value pairs per tuple */
	int			num_key_value_pairs_per_tuple_baserel = YB_DEFAULT_NUM_KEY_VALUE_PAIRS_PER_TUPLE;

	/* TODO: Plug here the actual number of SST files for this index */
	int			num_sst_files_baserel = YB_DEFAULT_NUM_SST_FILES_PER_TABLE;
	Cost		per_next_cost;
	Cost		per_prev_cost;
	QualCost	qual_cost;
	List	   *base_table_pushed_down_filters = NIL;
	List	   *base_table_colrefs = NIL;
	List	   *index_pushed_down_filters = NIL;
	List	   *index_colrefs = NIL;
	List	   *local_clauses = NIL;
	Cardinality	index_total_pages;
	Cardinality	index_pages_fetched;
	Cardinality	index_random_pages_fetched;
	Cardinality	index_sequential_pages_fetched;
	List	  **index_conditions_on_each_column;
	int32		baserel_tuple_width = 0;
	int32		docdb_result_width;
	int32		ybctid_width;
	bool		baserel_is_colocated;
	bool		need_remote_index_filters;
	double		parallel_divisor = 1.0;
	Cost		index_roundtrip_cost;
	Cost		index_transfer_cost;
	Cardinality	first_fetch_limit;
	double		index_first_batch_frac;
	double		table_first_batch_frac;
	int			distinct_prefixlen = path->yb_index_path_info.yb_distinct_prefixlen;
	bool		is_distinct_scan = distinct_prefixlen > 0;
	Cardinality	distinct_groups = 0;
	Cardinality	distinct_result_groups = 0;
	Cardinality	distinct_rows_examined = 0;
	double		distinct_seek_forward_frac = 0.0;

	/* Should only be applied to base relations */
	Assert(IsA(baserel, RelOptInfo) && IsA(index, IndexOptInfo));
	Assert(baserel->relid > 0);
	Assert(baserel->rtekind == RTE_RELATION);

	/*
	 * is this scan type disabled?  So is a path that does not follow a
	 * hint's merge= option.
	 */
	enable_mask = (index_only ? PGS_INDEXONLYSCAN : PGS_INDEXSCAN)
		| (partial_path ? 0 : PGS_CONSIDER_NONPARTIAL);
	path->path.disabled_nodes =
		((baserel->pgs_mask & enable_mask) == enable_mask &&
		 !ybShouldPenalizeMergeOption(path)) ? 0 : 1;

	/*
	 * Distinct index scans are serial: indxpath.c builds no partial variant
	 * of them, so the distinct model below never divides by a parallel
	 * divisor.
	 */
	Assert(!(is_distinct_scan && partial_path));

	yb_get_roundtrip_transfer_costs(index_tablespace_id,
									&index_roundtrip_cost,
									&index_transfer_cost);

	rte = planner_rt_fetch(baserel->relid, root);
	Assert(rte->rtekind == RTE_RELATION);
	baserel_oid = rte->relid;
	baserel_is_colocated = YbGetTablePropertiesById(baserel_oid)->is_colocated;

	if (partial_path)
	{
		if (baserel->is_yb_relation)
		{
			Oid			rel_oid = ((is_primary_index || index->hypothetical) ?
								   baserel_oid :
								   path->indexinfo->indexoid);

			path->path.parallel_workers =
				yb_compute_parallel_worker(baserel,
										   YbGetTableDistributionById(rel_oid),
										   max_parallel_workers_per_gather);
		}
		else
			path->path.parallel_workers =
				compute_parallel_worker(baserel, -1, -1,
										max_parallel_workers_per_gather);

		/*
		 * Fall out if workers can't be assigned for parallel scan, because in
		 * such a case this path will be rejected.  So there is no benefit in
		 * doing extra computation.
		 */
		if (path->path.parallel_workers <= 0)
			return;

		path->path.parallel_aware = true;
	}

	/*
	 * Extract non-index conditions ie. filters.
	 *
	 * We need not check any quals that are implied by the index's predicate,
	 * so we can use indrestrictinfo not baserestrictinfo as the list of
	 * relevant restriction clauses for the rel.
	 */
	if (path->path.param_info)
	{
		path->path.rows = path->path.param_info->ppi_rows;
		/* qpquals come from the rel's restriction clauses and ppi_clauses */
		qpquals =
			list_concat(extract_nonindex_conditions(path->indexinfo->indrestrictinfo,
													path->indexclauses),
						extract_nonindex_conditions(path->path.param_info->ppi_clauses,
													path->indexclauses));
	}
	else
	{
		path->path.rows = baserel->rows;
		/* qpquals come from just the rel's restriction clauses */
		qpquals = extract_nonindex_conditions(path->indexinfo->indrestrictinfo,
											  path->indexclauses);
	}
	qpquals = yb_remove_or_quals_implied_by_indexclauses(qpquals,
														 path->indexclauses);

	/*
	 * Sort the filters into `local_clauses`, `base_table_pushed_down_clauses`
	 * and `index_pushed_down_clauses`.
	 *
	 * Remote index filters are needed for secondary index scans.
	 * * In case of primary index scan and index only scan, we group all filters
	 *   under `base_table_pushed_down_filters`.
	 */
	need_remote_index_filters =
		!index_only && !index->hypothetical && !is_primary_index;

	Bitmapset  *non_pushable_attnums = NULL;

	if (index_only && index->yb_num_decoded_pk_cols > 0)
		non_pushable_attnums = yb_get_non_pushable_attnums(index);

	yb_extract_pushdown_restrictinfos(qpquals,
									  need_remote_index_filters ? index : NULL,
									  false,	/* bitmapindex */
									  &local_clauses,
									  &base_table_pushed_down_filters,
									  &base_table_colrefs,
									  &index_pushed_down_filters,
									  &index_colrefs,
									  baserel_oid,
									  non_pushable_attnums);

	bms_free(non_pushable_attnums);

	/*
	 * The index conditions as they are estimated, a batched one in its
	 * batched form (yb_batched_clauses), sorted into
	 * `index_conditions_on_each_column`.  The scan's parameterized clauses
	 * decide which index conditions share a batch, as they do for ppi_rows.
	 */
	index_conditions = get_quals_from_indexclauses(path->indexclauses);
	if (YB_PATH_NEEDS_BATCHED_RELS(&path->path))
	{
		Relids		batchedrelids = YB_PATH_REQ_OUTER_BATCHED(&path->path);
		List	   *groups =
			yb_clause_batched_groups(path->path.param_info->ppi_clauses,
									 batchedrelids, baserel->relids);

		index_conditions = yb_batched_clauses(root, baserel, index_conditions,
											  batchedrelids, groups);
	}

	index_conditions_on_each_column = palloc0(sizeof(List *) * index->nkeycolumns);
	index_col = 0;

	ListCell   *lc_cond = list_head(index_conditions);

	foreach(lc, path->indexclauses)
	{
		IndexClause *iclause = lfirst_node(IndexClause, lc);
		int			index_qual_col = iclause->indexcol;

		while (index_col != index_qual_col)
		{
			++index_col;
			Assert(index_col < index->nkeycolumns);
		}

		for (int i = 0; i < list_length(iclause->indexquals); i++)
		{
			index_conditions_on_each_column[index_col] =
				lappend(index_conditions_on_each_column[index_col],
						lfirst(lc_cond));
			lc_cond = lnext(index_conditions, lc_cond);
		}
	}

	bool		yb_exist_conditions_on_all_hash_keys_;

	yb_exist_conditions_on_all_hash_keys_ =
		yb_exist_conditions_on_all_hash_keys(index,
											 index_conditions_on_each_column);

	if (list_length(index_conditions) > 0 && !yb_exist_conditions_on_all_hash_keys_)
	{
		/*
		 * TODO (#22005) In Index scan of hash index, if filter on any hash key
		 * is missing, then the index conditions do not get enforced on DocDB.
		 */
		list_free(index_conditions);
		index_conditions = NIL;
		for (int index_col = 0; index_col < index->nkeycolumns; ++index_col)
		{
			if (list_length(index_conditions_on_each_column[index_col]) > 0)
			{
				list_free(index_conditions_on_each_column[index_col]);
				index_conditions_on_each_column[index_col] = NIL;
			}
		}
	}

	if (list_length(index_conditions) > 0)
		index_conditions_selectivity =
			clauselist_selectivity(root, index_conditions,
								   baserel->relid, JOIN_INNER, NULL);
	else
		index_conditions_selectivity = 1.0;

	/*
	 * Selectivity of the index conditions and remote index filters together;
	 * the matched tuple count follows once the parallel divisor is known.
	 */
	List	   *index_conditions_and_filters = NIL;

	index_conditions_and_filters = list_concat(index_conditions_and_filters,
											   list_copy(index_conditions));
	if (need_remote_index_filters)
	{
		index_conditions_and_filters = list_concat(index_conditions_and_filters,
												   list_copy(index_pushed_down_filters));
	}
	else
	{
		/* Either index only lookup, or primary index lookup */
		index_conditions_and_filters = list_concat(index_conditions_and_filters,
												   list_copy(base_table_pushed_down_filters));
	}

	if (list_length(index_conditions_and_filters) > 0)
		index_selectivity =
			clauselist_selectivity(root, index_conditions_and_filters,
								   baserel->relid, JOIN_INNER, NULL);
	else
		index_selectivity = 1.0;

	/*
	 * Iterator movements are split three ways so that each counter means the
	 * same thing at every line of this function.
	 *
	 * num_dir_steps	steps that follow the scan direction: nexts for a
	 *					forward scan, prevs for a backward one.  The count is
	 *					the same either way, so it is estimated without
	 *					reference to the direction and folded into num_nexts or
	 *					num_prevs below.
	 * num_nexts		steps that are always forward whatever the scan
	 *					direction.  The base table fetch is the main one: it
	 *					looks tuples up by ybctid, and PgDmlRead::SetForwardScan
	 *					hands the direction to the secondary index request only,
	 *					so the table read never receives one.
	 * num_prevs		steps a backward scan pays on top of its direction
	 *					steps, and the folded direction steps themselves.
	 */
	Cardinality	num_seeks = 0;
	Cardinality	num_dir_steps = 0;
	Cardinality	num_nexts = 0;
	Cardinality	num_prevs = 0;

	if (is_distinct_scan)
	{
		/*
		 * The storage filters reference prefix columns only, the planner
		 * having widened the prefix over them, so DocDB evaluates them on
		 * the one row it reads per group: their selectivity, the part of
		 * index_selectivity beyond the index conditions, is a group-level
		 * yield.
		 */
		Selectivity storage_filter_selectivity =
			(index_conditions_selectivity > 0.0) ?
			index_selectivity / index_conditions_selectivity : 1.0;

		yb_estimate_distinct_index_scan(root, index, baserel,
										distinct_prefixlen,
										index_conditions_on_each_column,
										index_conditions_selectivity,
										storage_filter_selectivity,
										path->indexscandir == BackwardScanDirection,
										&num_seeks, &num_dir_steps,
										&distinct_groups,
										&distinct_result_groups,
										&distinct_rows_examined,
										&distinct_seek_forward_frac);
	}
	else if (yb_exist_conditions_on_all_hash_keys_)
	{
		/*
		 * The estimator walks the index in scan order and is direction
		 * agnostic, so its "nexts" are direction steps.
		 */
		yb_estimate_seeks_nexts_in_index_scan(root, index, baserel, baserel_oid,
											  index_conditions_selectivity,
											  index_conditions_on_each_column,
											  &num_seeks, &num_dir_steps);
	}
	else
	{
		/*
		 * TODO (#22005) In Index scan of hash index, if filter on any hash key
		 * is missing, then the index conditions do not get enforced on DocDB.
		 *
		 * In this case, we will do one seek to start of the index and nexts to
		 * find the next keys.
		 */
		num_seeks = 1;
		num_dir_steps = index->tuples;
	}

	if (path->indexscandir == BackwardScanDirection)
	{
		num_prevs += num_dir_steps;

		if (!YbUseFastBackwardScan())
		{
			/*
			 * Without the fast backward scan optimization, each tuple is
			 * still read in forward order. For each matching tuple, DocDB
			 * - seeks to the first key-value pair of the tuple,
			 * - reads the tuple, and nexts past its last key-value pair,
			 * - seeks back to the first key-value pair of the tuple,
			 * - prevs to the last key-value pair of the previous tuple.
			 *
			 * The prev is the scan direction step, already counted in
			 * num_dir_steps, so add 2 seeks and 1 next per matching tuple.
			 * This assumes one key-value pair per tuple, as in a compacted
			 * table with packed rows; each additional key-value pair would
			 * cost another next, which is not modeled, as for forward scans.
			 * A distinct scan reads one row per group with a match, so it
			 * pays these once per such group; its skips go through
			 * PreparePrev in both modes and are counted by the skip model.
			 */
			Cardinality	tuples_read = is_distinct_scan ?
				distinct_rows_examined :
				index_conditions_selectivity * index->tuples;

			num_seeks += tuples_read * 2;
			num_nexts += tuples_read;
		}
	}
	else
		num_nexts += num_dir_steps;

	/*
	 * per_merge_cost is the cost of merging DocDB key-value pairs to form a
	 * PG tuple.
	 */
	per_merge_cost = num_key_value_pairs_per_tuple *
					 yb_docdb_merge_cpu_cycles *
					 cpu_operator_cost;

	/*
	 * Estimate the seek, next and prev costs for the index.
	 */
	index_per_seek_cost = 0;
	if (index->tuples > 0)
	{
		index_per_seek_cost = (yb_get_lsm_seek_cost(index->tuples,
													num_key_value_pairs_per_tuple,
													num_sst_files) +
							   per_merge_cost);
	}
	baserel_per_seek_cost = 0;
	if (baserel->tuples > 0)
	{
		baserel_per_seek_cost =
			yb_get_lsm_seek_cost(baserel->tuples,
								 num_key_value_pairs_per_tuple_baserel,
								 num_sst_files_baserel) +
			per_merge_cost;
	}
	per_next_cost = ((yb_docdb_next_cpu_cycles * cpu_operator_cost) +
					 per_merge_cost);

	/*
	 * yb_prev_cost_factor scales the iterator step alone.  per_merge_cost is
	 * the cost of assembling a PG tuple out of key-value pairs once the
	 * iterator has been positioned, which is the same work in either
	 * direction, so it is added unscaled.
	 */
	per_prev_cost = ((yb_docdb_next_cpu_cycles * yb_prev_cost_factor *
					  cpu_operator_cost) +
					 per_merge_cost);

	/* Adjust costing for parallelism, if used. */
	Cardinality	adjusted_index_tuples = index->tuples;
	double		num_executors = yb_num_executors(&path->path);

	/*
	 * Index tuples covered by the index conditions alone (the swept
	 * range, before storage/local filters).  Parallel RPC sites
	 * partition this total across num_executors, so they use the
	 * undivided total directly.
	 */
	Cardinality	num_index_tuples_in_range_total =
		clamp_row_est(index_conditions_selectivity * index->tuples);

	/*
	 * IN-list / SAOP probe model: each ScalarArrayOpExpr element becomes
	 * its own btree probe.  Count probes (num_sa_scans) and the swept
	 * index range (saop_bounding_range_selectivity) to feed the per-worker
	 * page floor computed below.  Non-SAOP keeps num_sa_scans == 1.
	 */
	double		num_sa_scans = 1.0;
	Selectivity saop_bounding_range_selectivity = 1.0;
	bool		any_saop_bounded = false;

	foreach(lc, index_conditions)
	{
		RestrictInfo *rinfo = (RestrictInfo *) lfirst(lc);

		if (rinfo == NULL || !IsA(rinfo->clause, ScalarArrayOpExpr))
			continue;

		Selectivity bsel;
		int			n_elems;

		if (yb_estimate_saop_bounding_range_selectivity(root, rinfo,
														baserel->relid,
														&bsel, &n_elems))
		{
			if (n_elems > 1)
			{
				num_sa_scans *= n_elems;
				saop_bounding_range_selectivity *= bsel;
				any_saop_bounded = true;
			}
		}
		else
		{
			/*
			 * Bounds unavailable (e.g. non-Const rhs); fall back to
			 * estimate_array_length and leave the bounding selectivity
			 * at 1.0 (most conservative).
			 */
			ScalarArrayOpExpr *saop = (ScalarArrayOpExpr *) rinfo->clause;
			double		alength = estimate_array_length(root, lsecond(saop->args));

			if (alength > 1)
			{
				num_sa_scans *= alength;
				any_saop_bounded = true;
			}
		}
	}

	/* Finalised below once index_tuple_width is known. */
	Cardinality	saop_pages_per_worker = 0;

	index_tuple_width = yb_get_index_tuple_width(index, baserel_oid,
												 is_primary_index);

	ybctid_width = yb_get_ybctid_width(baserel_oid, index, is_primary_index);
	path->ybctid_width = ybctid_width;

	/*
	 * Effective per-row width of an on-disk secondary index entry: the
	 * indexed columns plus the encoded base-table ybctid that DocDB
	 * stores with each row.  index_tuple_width's HIDDEN_COLUMNS_SIZE
	 * filler under-approximates the ybctid encoding, so swap it for
	 * the real encoded width when sizing parallel-range partitions.
	 *
	 * For a PK the entry is the whole base row, so the encoded-key
	 * overhead (which would also be data-type/composite dependent) is a
	 * small share of the row width; the HIDDEN_COLUMNS_SIZE filler is
	 * close enough for partition sizing, so leave index_tuple_width as is.
	 */
	int32		disk_index_tuple_width =
		(is_primary_index ?
		 index_tuple_width :
		 (index_tuple_width - HIDDEN_COLUMNS_SIZE + ybctid_width));

	if (path->path.parallel_workers > 0)
	{
		parallel_divisor = get_parallel_divisor(&path->path);
		path->path.rows = clamp_row_est(path->path.rows / parallel_divisor);

		/*
		 * Divide the work of the scan among the executors that get one of
		 * the parallel ranges it reads, see yb_get_parallel_divisor.  The
		 * row estimate above keeps the divisor of all the workers, which
		 * Gather multiplies back.
		 *
		 * The scan reads the ranges that hold the tuples its index
		 * conditions select.  Without a condition on the first index column
		 * those tuples are spread over every range of the index.  The
		 * elements of an IN list are spread over the ranges of its bounding
		 * range, in at most one range for each element unless the selected
		 * tuples fill more.
		 */
		Cardinality	ranges;

		if (index_conditions_on_each_column[0] == NIL)
			ranges = yb_parallel_ranges(index->tuples, disk_index_tuple_width);
		else
		{
			ranges = yb_parallel_ranges(num_index_tuples_in_range_total,
										disk_index_tuple_width);
			if (num_sa_scans > 1.0)
				ranges =
					Max(ranges,
						Min(num_sa_scans,
							yb_parallel_ranges(saop_bounding_range_selectivity *
											   index->tuples,
											   disk_index_tuple_width)));
		}

		parallel_divisor = yb_get_parallel_divisor(&path->path, ranges);

		adjusted_index_tuples = index->tuples / parallel_divisor;
		num_seeks = ceil(num_seeks / parallel_divisor);
		num_nexts = ceil(num_nexts / parallel_divisor);
		num_prevs = ceil(num_prevs / parallel_divisor);
	}

	pfree(index_conditions_on_each_column);

	/*
	 * Index tuples that match the index conditions and remote index filters,
	 * i.e. the rows the index side hands on, and the rows in range the remote
	 * index filters are evaluated on.  A distinct index scan hands on one row
	 * per result group, and its filters see the rows the skip loop examines.
	 */
	num_index_tuples_matched =
		clamp_row_est(index_selectivity * adjusted_index_tuples);

	Cardinality	num_index_tuples_examined =
		clamp_row_est(index_conditions_selectivity * adjusted_index_tuples);

	if (is_distinct_scan)
	{
		num_index_tuples_matched = distinct_result_groups;
		num_index_tuples_examined = distinct_rows_examined;
	}

	/*
	 * Estimate the selectivity of the final result. We already computed
	 * selectivity of index conditions and filters above. But some filters
	 * may be pushed down to the base table.
	 */
	List	   *all_conditions_and_remote_filters = NIL;

	all_conditions_and_remote_filters =
		list_concat_unique(all_conditions_and_remote_filters,
						   list_copy(index_conditions_and_filters));
	all_conditions_and_remote_filters =
		list_concat_unique(all_conditions_and_remote_filters,
						   list_copy(base_table_pushed_down_filters));

	if (list_length(all_conditions_and_remote_filters) > 0)
		all_conditions_and_remote_filters_selectivity =
			clauselist_selectivity(root, all_conditions_and_remote_filters,
								   baserel->relid, JOIN_INNER, NULL);
	else
		all_conditions_and_remote_filters_selectivity = 1.0;

	/*
	 * To compute the cardinality of the result here, we multiple the
	 * selectivity with the number of tuples in the index, instead of the
	 * number of tuples in the base table, because the index may be a
	 * partial index. In this case, the predicate used for the partial index
	 * is not included in the list of filters applied, but that filter is
	 * implicitly applied through the partial index.
	 *
	 * If we multiply the selectivity with the number of tuples in base table,
	 * we may not prefer the partial index anymore.
	 */
	Cardinality	num_baserel_result_rows;

	num_baserel_result_rows =
		clamp_row_est(adjusted_index_tuples *
					  all_conditions_and_remote_filters_selectivity);

	if (is_distinct_scan)
	{
		/*
		 * A distinct index scan returns one row per result group; the
		 * base-table filters of a secondary index scan, then the local
		 * clauses, apply to those rows.  The local clauses' selectivity is
		 * taken from the clauses themselves: a ratio against the relation's
		 * row estimate would also carry the quals a partial index's
		 * predicate implies, which reach neither the index conditions nor the
		 * pushed-down filters.
		 */
		Selectivity base_filter_selectivity = (index_selectivity > 0.0) ?
			fmin(all_conditions_and_remote_filters_selectivity /
				 index_selectivity, 1.0) : 1.0;
		Selectivity local_selectivity = (local_clauses != NIL) ?
			clauselist_selectivity(root, local_clauses, baserel->relid,
								   JOIN_INNER, NULL) : 1.0;

		num_baserel_result_rows =
			clamp_row_est(distinct_result_groups * base_filter_selectivity);
		path->path.rows =
			clamp_row_est(num_baserel_result_rows * local_selectivity);
	}

	/*
	 * The LIMIT trim is decided on the final row estimate: for a distinct
	 * index scan that is its group count, which is what the DISTINCT
	 * pass-through rule in yb_first_fetch_limit has to see.
	 */
	first_fetch_limit = yb_first_fetch_limit(root, &path->path,
											 local_clauses != NIL);

	/*
	 * Per-worker SAOP page floor.  A colocated PK SAOP is dispatched by pggate
	 * as one ybctid batch to the single colocated tablet
	 * (SubstituteKeyBindsWithYbctids), so its RPCs do not scale with parallel
	 * ranges.  Every other path (non-colocated PK, IOS, non-PK, serial)
	 * sweeps one RPC per parallel-range partition (per executor when parallel).
	 */
	if (any_saop_bounded && num_sa_scans > 1.0)
	{
		if (is_primary_index && path->path.parallel_workers > 0 &&
			baserel_is_colocated)
		{
			saop_pages_per_worker = 1.0;
		}
		else
		{
			Cardinality	saop_bounding_range_tuples =
				clamp_row_est(saop_bounding_range_selectivity * index->tuples);
			Cardinality	page_cap = (path->path.parallel_workers > 0)
				? (Cardinality) yb_parallel_range_size
				: (Cardinality) (yb_fetch_size_limit > 0 ? yb_fetch_size_limit
														 : yb_parallel_range_size);
			double		executors = (path->path.parallel_workers > 0
									 ? num_executors : 1.0);

			saop_pages_per_worker =
				ceil(ceil(saop_bounding_range_tuples * index_tuple_width /
						  page_cap) / executors);
		}
		saop_pages_per_worker =
			fmin((double) num_sa_scans, fmax(saop_pages_per_worker, 1.0));
	}

	/*
	 * Compute the final result width.
	 */

	docdb_result_width = yb_get_docdb_result_width(&path->path, root,
												   true,	/* is_index_path */
												   is_primary_index,
												   index_only,
												   index_conditions,
												   local_clauses,
												   baserel, baserel_oid);

	/*
	 * Compute the cost of transfering ybctids from DocDB.
	 */
	Cost		ybctid_transfer_cost;
	Cardinality	ybctid_num_pages;

	if (path->path.parallel_workers > 0)
	{
		/*
		 * Parallel: per-executor RPC count tracks the swept on-disk index
		 * volume.  Storage filters can only shrink that stream, so it is
		 * also a safe upper bound for the post-filter RPC count.
		 */
		ybctid_num_pages =
			yb_parallel_partition_pages(num_index_tuples_in_range_total,
										disk_index_tuple_width,
										num_executors, saop_pages_per_worker);
	}
	else
	{
		/*
		 * Serial: pggate receives base-table ybctids, not the wider
		 * secondary-index entries.  Size byte-pagination by the
		 * base-table ybctid width.
		 */
		int32		tmp_ybctid_width =
			yb_get_base_table_ybctid_width(baserel_oid);

		yb_get_pagination_metrics(num_index_tuples_matched,
								  tmp_ybctid_width,
								  &ybctid_num_pages, NULL);
	}

	ybctid_transfer_cost = yb_data_transfer_cost(ybctid_num_pages,
												 num_index_tuples_matched *
												 ybctid_width,
												 index_roundtrip_cost,
												 index_transfer_cost);

	/*
	 * Index access result pages: values for a PK or index-only scan, ybctids
	 * for a non-colocated secondary index scan.  A colocated secondary index
	 * scan returns its results with the base-table fetch.
	 */
	Cardinality	index_result_num_pages = 0;
	Cost		index_result_transfer_cost = 0;

	if (is_primary_index || index_only)
	{
		if (path->path.parallel_workers > 0)
			index_result_num_pages =
				yb_parallel_partition_pages(num_index_tuples_in_range_total,
											disk_index_tuple_width,
											num_executors,
											saop_pages_per_worker);
		else
			yb_get_pagination_metrics(num_index_tuples_matched,
									  docdb_result_width,
									  &index_result_num_pages, NULL);

		index_result_transfer_cost =
			yb_data_transfer_cost(index_result_num_pages,
								  num_index_tuples_matched *
								  docdb_result_width,
								  index_roundtrip_cost,
								  index_transfer_cost);
	}
	else if (!baserel_is_colocated)
	{
		index_result_num_pages = ybctid_num_pages;
		index_result_transfer_cost = ybctid_transfer_cost;
	}

	/* base-table result pages of a non-pk IndexScan path */
	Cardinality	num_baserel_result_pages = 0;

	if (!is_primary_index && !index_only)
	{
		Cardinality	precomputed_result_pages = 0;
		Cardinality	max_baserel_result_pages = 0;

		if (path->path.parallel_workers > 0)
		{
			/*
			 * Parallel base-table partition pages.  Used as a precomputed
			 * page count for colocated (DocDB bundles the index walk and
			 * base-table fetch into a single RPC per parallel index range),
			 * and as a per-worker cap for non-colocated (filters can only
			 * shrink the ybctid stream).
			 */
			Cardinality	parallel_pages =
				yb_parallel_partition_pages(num_index_tuples_in_range_total,
											disk_index_tuple_width,
											num_executors,
											saop_pages_per_worker);

			if (baserel_is_colocated)
				precomputed_result_pages = parallel_pages;
			else
				max_baserel_result_pages = parallel_pages;
		}

		num_baserel_result_pages =
			yb_base_table_result_pages(&path->path,
									   num_index_tuples_matched,
									   num_baserel_result_rows,
									   docdb_result_width,
									   precomputed_result_pages,
									   max_baserel_result_pages,
									   baserel_is_colocated
									   ? 0 : ybctid_num_pages, /* ybctid_batches_floor */
									   !baserel_is_colocated); /* fetch_via_ybctid_batches */
	}

	/*
	 * First response sizing per result stream (see yb_first_fetch_limit for
	 * the LIMIT trim): the share of each stream's rows DocDB produces before
	 * the scan can return a row (yb_charge_startup_cost_by_first_batch).
	 * A non-PK Index Scan pulls the first index page (ybctids)
	 * and then the base-table batch for those ybctids; colocated DocDB
	 * bundles the two into a single RPC, so they trim as one stream.  PK and
	 * index-only scans have a single result stream.
	 */
	if (!is_primary_index && !index_only)
	{
		Cardinality	table_page_rows = num_baserel_result_rows /
			fmax(num_baserel_result_pages, 1.0);

		if (baserel_is_colocated)
		{
			Cardinality	table_first_rows = (first_fetch_limit > 0)
				? fmin(first_fetch_limit, table_page_rows) : table_page_rows;

			index_first_batch_frac = table_first_batch_frac =
				fmin(table_first_rows / num_baserel_result_rows, 1.0);
		}
		else
		{
			Cardinality	index_page_rows = num_index_tuples_matched /
				fmax(ybctid_num_pages, 1.0);
			Cardinality	index_first_rows = (first_fetch_limit > 0)
				? fmin(first_fetch_limit, index_page_rows) : index_page_rows;
			Cardinality	table_first_rows = table_page_rows *
				(index_first_rows / fmax(index_page_rows, 1.0));

			index_first_batch_frac =
				fmin(index_first_rows / num_index_tuples_matched, 1.0);
			table_first_batch_frac =
				fmin(table_first_rows / num_baserel_result_rows, 1.0);
		}
	}
	else
	{
		Cardinality	page_rows = num_index_tuples_matched /
			fmax(index_result_num_pages, 1.0);
		Cardinality	first_rows = (first_fetch_limit > 0)
			? fmin(first_fetch_limit, page_rows) : page_rows;

		index_first_batch_frac = table_first_batch_frac =
			fmin(first_rows / num_index_tuples_matched, 1.0);
	}

	/* Add cost of first seek to startup cost */
	startup_cost += index_per_seek_cost;
	startup_rows_cost +=
		yb_charge_startup_cost_by_first_batch((num_seeks - 1) *
											  index_per_seek_cost,
											  index_first_batch_frac,
											  &startup_cost, &run_cost);
	startup_rows_cost +=
		yb_charge_startup_cost_by_first_batch(num_nexts * per_next_cost,
											  index_first_batch_frac,
											  &startup_cost, &run_cost);
	startup_rows_cost +=
		yb_charge_startup_cost_by_first_batch(num_prevs * per_prev_cost,
											  index_first_batch_frac,
											  &startup_cost, &run_cost);

	/* Estimate the cost of evaulating the remote index filters. */
	if (list_length(index_pushed_down_filters) > 0)
	{
		startup_rows_cost +=
			yb_add_remote_filter_cost(root, index_pushed_down_filters,
									  num_index_tuples_examined,
									  index_first_batch_frac,
									  &startup_cost, &run_cost);
	}

	/*
	 * The BitmapIndexScan costs dirverges from here as it returns ybctids to
	 * pggate regardless of colocation whether PK or not.
	 */
	Cardinality	bmscan_num_seeks = num_seeks;
	Cardinality	bmscan_num_nexts = num_nexts;
	Cardinality	bmscan_num_prevs = num_prevs;
	Cost		bmscan_total_cost = startup_cost + run_cost;

	/*
	 * Disk fetch cost.
	 *
	 * In YB, primary index is same as the base table, so we don't need to
	 * estimate the cost of fetching the index from disk to memory. In case
	 * of an index only scan, we don't need to estimate the cost of
	 * fetching the base table from disk. However, in case of secondary
	 * index scan, we will add the costs of fetching both the index and base
	 * tables from the disk.
	 *
	 * Compute disk fetch costs. We make following assumptions.
	 * 1. The number of index pages actually fetched is based on selectivity of
	 *    the filter.
	 * 2. Ratio of index pages fetched at random and in sequence is same as the
	 *    ratio of seeks to nexts.
	 * 3. `cost_index` uses `loop_count` for estimating the effect of caching
	 *    when the index is rescanned. For now, we assume that tables
	 *    need to be fetched once and remain in cache. We should reconsider this
	 *    in future.
	 */
	Cost		index_sst_read_cost = 0;
	Cost		table_sst_read_cost = 0;

	if (!is_primary_index)
	{
		/* Compute the cost of fetching index from disk to memory */
		index_total_pages =
			ceil(adjusted_index_tuples * index_tuple_width /
				 YB_DEFAULT_DOCDB_BLOCK_SIZE);
		index_pages_fetched = clamp_row_est(index_selectivity * index_total_pages);
		if (is_distinct_scan)
		{
			/*
			 * While the skips are nexts the scan reads the blocks the plain scan
			 * reads; once they seek it touches one block per group it visits,
			 * at most the blocks in range.
			 */
			Cardinality	range_pages =
				clamp_row_est(index_conditions_selectivity * index_total_pages);

			index_pages_fetched =
				clamp_row_est(distinct_seek_forward_frac * index_pages_fetched +
							  (1.0 - distinct_seek_forward_frac) *
							  fmin(range_pages, distinct_groups));
		}
		index_random_pages_fetched =
			ceil(num_seeks / (num_seeks + num_nexts + num_prevs)) *
			index_pages_fetched;
		index_sequential_pages_fetched =
			index_pages_fetched - index_random_pages_fetched;

		index_sst_read_cost = index_random_pages_fetched * yb_random_block_cost;
		index_sst_read_cost += index_sequential_pages_fetched * yb_seq_block_cost;

		startup_cost += yb_random_block_cost;
		startup_rows_cost +=
			yb_charge_startup_cost_by_first_batch(index_sst_read_cost -
												  yb_random_block_cost,
												  index_first_batch_frac,
												  &startup_cost, &run_cost);
	}
	if (!index_only || is_primary_index)
	{
		/* Compute the cost of fetching the base table from disk to memory */
		baserel_tuple_width = yb_get_relation_data_width(baserel, baserel_oid);
		Cardinality	num_docdb_blocks_fetched = ceil(num_index_tuples_matched *
													baserel_tuple_width /
													YB_DEFAULT_DOCDB_BLOCK_SIZE);

		if (is_distinct_scan && is_primary_index)
		{
			/*
			 * While the skips are nexts the PK distinct scan reads the blocks
			 * the plain scan reads; once they seek it touches one block per
			 * group it visits, at most the blocks in range.  A secondary index
			 * distinct scan fetches its result groups' rows by ybctid, so the
			 * count above holds for it.
			 */
			Cardinality	range_blocks = ceil(index_conditions_selectivity *
											adjusted_index_tuples *
											baserel_tuple_width /
											YB_DEFAULT_DOCDB_BLOCK_SIZE);

			num_docdb_blocks_fetched =
				ceil(distinct_seek_forward_frac * num_docdb_blocks_fetched +
					 (1.0 - distinct_seek_forward_frac) *
					 fmin(range_blocks, distinct_groups));
		}

		/*
		 * If this is a primary index scan, pages from the disk will likely be
		 * fetched in sequential order as they are sorted by the primary key.
		 * If this is a secondary index scan, we assume that the pages are
		 * fetched in random order.
		 */
		Cost		per_block_cost = (is_primary_index ? yb_seq_block_cost :
									  yb_random_block_cost);

		table_sst_read_cost = num_docdb_blocks_fetched * per_block_cost;

		startup_cost += per_block_cost;
		startup_rows_cost +=
			yb_charge_startup_cost_by_first_batch(table_sst_read_cost -
												  per_block_cost,
												  table_first_batch_frac,
												  &startup_cost, &run_cost);
	}

	if (is_primary_index)
		bmscan_total_cost += table_sst_read_cost;
	else
		bmscan_total_cost += index_sst_read_cost;

	/*
	 * Add the cost of transferring the index access results over the network
	 * from DocDB to pggate.  Nothing to add at this step for a colocated
	 * non-PK, non-index-only path: its results ride the base-table fetch.
	 */
	if (is_primary_index || index_only || !baserel_is_colocated)
	{
		/* Network roundtrip cost is added to startup cost */
		startup_cost += index_roundtrip_cost;
		run_cost += (index_result_num_pages - 1) * index_roundtrip_cost;
		startup_rows_cost +=
			yb_charge_startup_cost_by_first_batch(index_result_transfer_cost -
												  index_result_num_pages *
												  index_roundtrip_cost,
												  index_first_batch_frac,
												  &startup_cost, &run_cost);

		/*
		 * Seeks for pages beyond the first; clamp the surplus at zero so a
		 * fractional per-executor page count (< 1) credits no negative seeks.
		 */
		Cardinality	extra_index_pages = fmax(0.0, index_result_num_pages - 1);

		num_seeks += extra_index_pages;
		run_cost += extra_index_pages * index_per_seek_cost;
	}

	/* ybctid transfer cost for bitmap scan */
	bmscan_total_cost += ybctid_transfer_cost * ybctid_num_pages;

	/* pagination cost (clamp the beyond-first-page surplus at zero) */
	Cardinality	extra_bmscan_pages = fmax(0.0, ybctid_num_pages - 1);

	bmscan_num_seeks += extra_bmscan_pages;
	bmscan_total_cost += extra_bmscan_pages * index_per_seek_cost;

	path->indextotalcost = bmscan_total_cost;
	path->indexselectivity = yb_bitmap_index_selectivity(path,
														 root,
														 qpquals,
														 baserel_oid,
														 index_conditions);

	/* base table access costs if this is a non-pk IndexScan path */
	if (!is_primary_index && !index_only)
	{
		Relation	base_rel = RelationIdGetRelation(baserel_oid);
		Oid			baserel_tablespace_id = base_rel->rd_rel->reltablespace;

		RelationClose(base_rel);

		startup_rows_cost +=
			yb_add_base_table_fetch_cost(num_index_tuples_matched,
										 num_baserel_result_rows,
										 docdb_result_width,
										 num_baserel_result_pages,
										 baserel_per_seek_cost, per_next_cost,
										 baserel_tablespace_id,
										 table_first_batch_frac,
										 &num_seeks, &num_nexts,
										 &startup_cost, &run_cost);

		/*
		 * Estimate the cost of executing the base_table_pushed_down_filters on
		 * the base table.
		 */
		if (list_length(base_table_pushed_down_filters) > 0)
		{
			startup_rows_cost +=
				yb_add_remote_filter_cost(root, base_table_pushed_down_filters,
										  num_index_tuples_matched,
										  table_first_batch_frac,
										  &startup_cost, &run_cost);
		}
	}

	path->yb_plan_info.estimated_ybctid_width = ybctid_width;
	path->yb_plan_info.estimated_docdb_result_width = docdb_result_width;
	path->yb_plan_info.estimated_num_seeks = num_seeks;
	path->yb_plan_info.estimated_num_nexts = num_nexts;
	path->yb_plan_info.estimated_num_prevs = num_prevs;
	path->yb_plan_info.estimated_num_table_result_pages = num_baserel_result_pages;
	path->yb_plan_info.estimated_num_index_result_pages = index_result_num_pages;
	path->yb_plan_info.estimated_num_bmscan_seeks = bmscan_num_seeks;
	path->yb_plan_info.estimated_num_bmscan_nexts = bmscan_num_nexts;
	path->yb_plan_info.estimated_num_bmscan_prevs = bmscan_num_prevs;
	path->yb_plan_info.estimated_num_bmscan_result_pages = ybctid_num_pages;
	path->yb_plan_info.first_fetch_limit = first_fetch_limit;
	path->path.yb_startup_rows = table_first_batch_frac * path->path.rows;
	path->path.yb_startup_rows_cost = startup_rows_cost;

	/* Local filter costs */
	cost_qual_eval(&qual_cost, local_clauses, root);
	startup_cost += qual_cost.startup;
	run_cost += qual_cost.per_tuple * num_baserel_result_rows;
	even_run_cost += qual_cost.per_tuple * num_baserel_result_rows;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->path.pathtarget->cost.startup;
	run_cost += path->path.pathtarget->cost.per_tuple * path->path.rows;
	even_run_cost += path->path.pathtarget->cost.per_tuple * path->path.rows;

	if (path->yb_index_path_info.merge_scan_info)
	{
		/*
		 * The merge's own work: per row passed up, a constant overhead plus
		 * one heap step to pick the next row from the streams, about
		 * log2(streams) comparisons, on top of the index scan's cost.  A
		 * merge scan must never beat the same index scan without the merge:
		 * it wins a slot only where an upper node uses its order.  The floor
		 * keeps it at least 2 % above that scan where the term is smaller,
		 * outside add_path's fuzz, so the plain path survives and stays the
		 * cheapest.  Part of the floor goes on startup_cost: a join or Limit
		 * over the two scans can be within the fuzz on total cost, and
		 * add_path then falls back to startup_cost before pathkeys.
		 */
		int			num_streams =
			yb_merge_scan_num_streams(path->yb_index_path_info.merge_scan_info->stream_cols);
		Cardinality merge_rows;
		Cost		merge_cost;
		Cost		plain_startup_cost = startup_cost;
		Cost		plain_total_cost = startup_cost + run_cost;

		/*
		 * A secondary index with its own read request merges the index
		 * streams and then fetches base rows by ybctid in merged order, so
		 * every matched index tuple goes through the heap before the
		 * base-table filters apply.  A primary key, an index-only scan or an
		 * embedded secondary index merges the base-table result instead.  As
		 * elsewhere in this function, a colocated base relation stands in for
		 * the embedded case.
		 *
		 * The planned stream count can be 0 or 1 (an empty or single-element
		 * IN list, see #36359), and the heap still runs once per row, so
		 * charge at least one comparison.
		 */
		merge_rows = (is_primary_index || index_only || baserel_is_colocated) ?
			num_baserel_result_rows : num_index_tuples_matched;
		merge_cost = cpu_operator_cost * merge_rows *
			(yb_merge_scan_row_cost_factor +
			 yb_merge_scan_stream_cost_factor * log2(Max(num_streams, 2)));
		startup_cost = plain_startup_cost * 1.02;
		run_cost += Max(merge_cost, 0.02 * plain_total_cost) -
			0.02 * plain_startup_cost;
		even_run_cost += Max(merge_cost, 0.02 * plain_total_cost) -
			0.02 * plain_startup_cost;
	}

	/*
	 * A fractional parallel per-executor page count (< 1) credits negative
	 * per-page terms to run_cost.  If the first response's share moved to
	 * startup_cost leaves run_cost below zero, fold the deficit back so that
	 * startup_cost never exceeds total_cost.
	 */
	if (run_cost < 0.0)
	{
		startup_cost += run_cost;
		run_cost = 0.0;
	}

	path->path.yb_even_run_cost = fmin(even_run_cost, run_cost);
	path->path.startup_cost = startup_cost;
	path->path.total_cost = startup_cost + run_cost;
}

/*
 * yb_get_bitmap_index_quals
 *	  Return the list of quals used by the Bitmap Index Scans. This includes the
 *	  index conditions themselves, and any additional remote filters that are
 *	  applied by each Bitmap Index Scan.
 *
 * 'bitmapqual' is a tree of IndexPaths, BitmapAndPaths, and BitmapOrPaths
 * 'scan_clauses' is a list of all conditions given to the bitmap path
 */
List *
yb_get_bitmap_index_quals(PlannerInfo *root, Path *bitmapqual,
						  List *scan_clauses)
{
	if (IsA(bitmapqual, BitmapAndPath))
	{
		BitmapAndPath *apath = (BitmapAndPath *) bitmapqual;
		List	   *subindexquals = NIL;
		ListCell   *l;

		foreach(l, apath->bitmapquals)
		{
			List	   *subindexqual = yb_get_bitmap_index_quals(root,
																 (Path *) lfirst(l),
																 scan_clauses);

			subindexquals = list_concat_unique(subindexquals, subindexqual);
		}

		return subindexquals;
	}
	else if (IsA(bitmapqual, BitmapOrPath))
	{
		BitmapOrPath *opath = (BitmapOrPath *) bitmapqual;
		List	   *subindexquals = NIL;
		ListCell   *l;

		foreach(l, opath->bitmapquals)
		{
			List	   *subindexqual = yb_get_bitmap_index_quals(root,
																 (Path *) lfirst(l),
																 scan_clauses);

			subindexquals = lappend(subindexquals,
									make_ands_explicit(subindexqual));
		}

		if (list_length(subindexquals) <= 1)
			return subindexquals;
		return list_make1(make_orclause(subindexquals));
	}
	else if (IsA(bitmapqual, IndexPath))
	{
		IndexPath  *ipath = (IndexPath *) bitmapqual;
		IndexScan  *iscan;
		List	   *subquals;
		List	   *subindexquals;
		ListCell   *l;

		/* Use the regular indexscan plan build machinery... */
		iscan = castNode(IndexScan,
						 create_indexscan_plan(root, ipath,
											   NIL, scan_clauses,
											   false /* indexonly */ ,
											   true /* bitmapindex */ ));

		/* Extract original index clauses, actual index quals, relevant ECs */
		subquals = NIL;
		subindexquals = NIL;
		foreach(l, ipath->indexclauses)
		{
			IndexClause *iclause = (IndexClause *) lfirst(l);
			RestrictInfo *rinfo = iclause->rinfo;

			Assert(!rinfo->pseudoconstant);
			subquals = lappend(subquals, rinfo->clause);
			subindexquals = list_concat(subindexquals,
										get_actual_clauses(iclause->indexquals));
		}
		/* We can add any index predicate conditions, too */
		foreach(l, ipath->indexinfo->indpred)
		{
			Expr	   *pred = (Expr *) lfirst(l);

			/*
			 * We know that the index predicate must have been implied by the
			 * query condition as a whole, but it may or may not be implied by
			 * the conditions that got pushed into the bitmapqual.  Avoid
			 * generating redundant conditions.
			 */
			if (!predicate_implied_by(list_make1(pred), subquals, false))
				subindexquals = lappend(subindexquals, pred);
		}

		if (iscan->yb_idx_pushdown.quals)
			subindexquals = lappend(subindexquals,
									make_ands_explicit(iscan->yb_idx_pushdown.quals));

		pfree(iscan);

		return subindexquals;
	}
	else
	{
		elog(ERROR, "unrecognized node type: %d", nodeTag(bitmapqual));
	}
}

/*
 * yb_cost_bitmap_table_scan
 *	  Determines and returns the cost of scanning a relation using a YB bitmap
 *	  index-then-table plan.
 *
 * 'baserel' is the relation to be scanned
 * 'param_info' is the ParamPathInfo if this is a parameterized path, else NULL
 * 'bitmapqual' is a tree of IndexPaths, BitmapAndPaths, and BitmapOrPaths
 * 'loop_count' is the number of repetitions of the indexscan to factor into
 *		estimates of caching behavior
 *
 * Note: the component IndexPaths in bitmapqual should have been costed
 * using the same loop_count.
 */
void
yb_cost_bitmap_table_scan(Path *path, PlannerInfo *root, RelOptInfo *baserel,
						  ParamPathInfo *param_info,
						  Path *bitmapqual, double loop_count)
{
	uint64		enable_mask = PGS_BITMAPSCAN;
	Cost		startup_cost = 0;
	Cost		run_cost = 0;
	Cost		even_run_cost = 0;
	Selectivity indexSelectivity;
	Cost		indexTotalCost;
	int32		tuple_width = 0;
	Oid			baserel_oid = planner_rt_fetch(baserel->relid, root)->relid;

	/* TODO: Plug here the actual number of key-value pairs per tuple */
	int			num_key_value_pairs_per_tuple = YB_DEFAULT_NUM_KEY_VALUE_PAIRS_PER_TUPLE;

	/* TODO: Plug here the actual number of SST files for this index */
	int			num_sst_files = YB_DEFAULT_NUM_SST_FILES_PER_TABLE;
	Cost		per_merge_cost = 0.0;
	Cost		per_seek_cost = 0.0;
	Cost		per_next_cost = 0.0;
	double		first_batch_frac;
	List	   *local_clauses = NIL;
	List	   *non_index_clauses = NIL;
	int			docdb_result_width;
	Cardinality	tuples_fetched;
	Cardinality	pages_fetched;
	Cardinality	result_tuples;
	QualCost	qual_cost;
	List	   *indexquals;
	ListCell   *l;
	Cardinality	adjusted_baserel_tuples = baserel->tuples;
	Relation	base_rel = RelationIdGetRelation(baserel_oid);
	Oid			baserel_tablespace_id = base_rel->rd_rel->reltablespace;

	RelationClose(base_rel);

	/* Should only be applied to Yugabyte base relations */
	Assert(IsA(baserel, RelOptInfo));
	Assert(baserel->relid > 0);
	Assert(baserel->rtekind == RTE_RELATION);
	Assert(baserel->is_yb_relation);
	Assert(yb_enable_bitmapscan);

	/* Mark the path with the correct row estimate */
	if (param_info)
		path->rows = param_info->ppi_rows;
	else
		path->rows = baserel->rows;

	/* Adjust costing for parallelism, if used. */
	if (path->parallel_workers > 0)
	{
		double		parallel_divisor = get_parallel_divisor(path);

		adjusted_baserel_tuples = clamp_row_est(baserel->tuples /
												parallel_divisor);
		path->rows = clamp_row_est(path->rows / parallel_divisor);
	}
	else
		enable_mask |= PGS_CONSIDER_NONPARTIAL;

	/* DocDB costs */
	/* Compute tuple width */
	tuple_width = yb_get_relation_data_width(baserel, baserel_oid);

	/*
	 * Fetch total cost of obtaining the bitmap, as well as its total
	 * selectivity.
	 */
	yb_cost_bitmap_tree_node(bitmapqual, &indexTotalCost, &indexSelectivity, NULL);
	startup_cost += indexTotalCost;

	/* add seqscan cost for the fall-back scenario when we exceed work_mem */
	if (indexTotalCost > bitmap_exceeded_work_mem_disable_cost)
	{
		yb_cost_seqscan(path, root, baserel, param_info);

		/*
		 * yb_cost_seqscan sets disabled_nodes from the sequential scan's
		 * mask, but the plan node is still a bitmap table scan, so the
		 * bitmap scan's mask decides.
		 */
		path->disabled_nodes =
			(baserel->pgs_mask & enable_mask) == enable_mask ? 0 : 1;
		path->startup_cost += startup_cost;
		path->total_cost += startup_cost;
		return;
	}

	indexquals = yb_get_bitmap_index_quals(root, bitmapqual,
										   baserel->baserestrictinfo);

	/* Determine what clauses remain to be checked by this node */
	foreach(l, baserel->baserestrictinfo)
	{
		RestrictInfo *rinfo = lfirst_node(RestrictInfo, l);
		Node	   *clause = (Node *) rinfo->clause;

		if (rinfo->pseudoconstant)
			continue;			/* we may drop pseudoconstants here */
		if (list_member(indexquals, clause))
			continue;			/* simple duplicate */
		if (!contain_mutable_functions(clause) &&
			predicate_implied_by(list_make1(clause), indexquals, false))
			continue;			/* provably implied by indexquals */
		non_index_clauses = lappend(non_index_clauses, rinfo);
	}

	/* Determine remote and local quals */
	List	   *remote_table_quals = NIL;
	List	   *table_colrefs = NIL;

	yb_extract_pushdown_restrictinfos(non_index_clauses,
									  NULL, /* index_info */
									  false,	/* bitmapindex */
									  &local_clauses,
									  &remote_table_quals,
									  &table_colrefs,
									  NULL, /* idx_remote_quals */
									  NULL, /* idx_colrefs */
									  baserel_oid,
									  NULL);

	/*
	 * The scan fetches the tuples that the bitmap holds.  For a bitmap of one
	 * index, their number follows the selectivity of the Bitmap Index Scan,
	 * as in compute_bitmap_pages(): that selectivity is estimated from
	 * RestrictInfos, so extended statistics apply to it.  A BitmapAnd
	 * multiplies and a BitmapOr adds the selectivities of its inputs, which
	 * ignores how the quals of the inputs overlap, so the quals of such a
	 * bitmap are estimated together.
	 */
	if (IsA(bitmapqual, IndexPath))
		tuples_fetched = clamp_row_est(adjusted_baserel_tuples *
									   indexSelectivity);
	else
		tuples_fetched =
			clamp_row_est(adjusted_baserel_tuples *
						  clauselist_selectivity(root, indexquals,
												 baserel->relid, JOIN_INNER,
												 NULL));

	/*
	 * DocDB returns the rows of the path before the local filters.  The
	 * path's row estimate comes from the RestrictInfos of all the scan's
	 * clauses, including a parameterized scan's join clauses, so extended
	 * statistics apply to it.  They do not apply to the bare expressions
	 * that yb_get_bitmap_index_quals() returns.
	 */
	result_tuples = path->rows;
	if (local_clauses != NIL)
	{
		Selectivity local_selectivity =
			clauselist_selectivity(root, local_clauses, baserel->relid,
								   JOIN_INNER, NULL);

		result_tuples = (local_selectivity > 0.0) ?
			clamp_row_est(path->rows / local_selectivity) : tuples_fetched;
	}
	result_tuples = Min(result_tuples, tuples_fetched);

	pages_fetched = ceil(tuples_fetched * tuple_width / YB_DEFAULT_DOCDB_BLOCK_SIZE);

	/* DocDB costs for merging key-value pairs to form tuples */
	per_merge_cost = (num_key_value_pairs_per_tuple *
					  yb_docdb_merge_cpu_cycles *
					  cpu_operator_cost);

	/* Seek to first key cost */
	if (tuples_fetched > 0)
	{
		per_seek_cost = (yb_get_lsm_seek_cost(baserel->tuples,
											  num_key_value_pairs_per_tuple,
											  num_sst_files) +
						 per_merge_cost);
	}

	/* Next for remaining keys */
	per_next_cost = ((yb_docdb_next_cpu_cycles * cpu_operator_cost) +
					 per_merge_cost);

	docdb_result_width = yb_get_docdb_result_width(path, root,
												   false,	/* is_index_path */
												   false,	/* is_primary_index */
												   false,	/* is_index_only */
												   NIL, /* index_conditions */
												   local_clauses,
												   baserel, baserel_oid);

	Cardinality	num_seeks = 0;
	Cardinality	num_nexts = 0;
	Cardinality	result_pages =
		yb_base_table_result_pages(path,
								   tuples_fetched,
								   result_tuples,
								   docdb_result_width,
								   0,	/* precomputed_result_pages */
								   0,	/* max_result_pages */
								   0.0,	/* ybctid_batches_floor */
								   true);	/* fetch_via_ybctid_batches */

	/*
	 * Charge the first response batch of the ybctid-driven table fetch to
	 * startup_cost; the index phase (indexTotalCost) is there already.
	 * Leaving it in run_cost lets a bitmap path win fuzzy total-cost ties
	 * against an Index Scan on startup order, inverting their real
	 * first-row latencies.
	 * TODO(#23566): model the bitmap table scan LIMIT push down once #21155
	 * implements it.
	 */
	first_batch_frac = 1.0 / fmax(result_pages, 1.0);

	/* Block fetch cost from disk */
	startup_cost += yb_random_block_cost;
	yb_charge_startup_cost_by_first_batch((pages_fetched - 1) *
										  yb_random_block_cost,
										  first_batch_frac,
										  &startup_cost, &run_cost);

	yb_add_base_table_fetch_cost(tuples_fetched,
								 result_tuples,
								 docdb_result_width,
								 result_pages,
								 per_seek_cost,
								 per_next_cost,
								 baserel_tablespace_id,
								 first_batch_frac,
								 &num_seeks,
								 &num_nexts,
								 &startup_cost,
								 &run_cost);

	yb_add_remote_filter_cost(root, remote_table_quals,
							  tuples_fetched, first_batch_frac,
							  &startup_cost, &run_cost);

	path->yb_plan_info.estimated_docdb_result_width = docdb_result_width;
	path->yb_plan_info.estimated_num_seeks = num_seeks;
	path->yb_plan_info.estimated_num_nexts = num_nexts;
	path->yb_plan_info.estimated_num_prevs = 0;
	path->yb_plan_info.estimated_num_table_result_pages = result_pages;
	path->yb_plan_info.estimated_num_bmscan_seeks = 0;
	path->yb_plan_info.estimated_num_bmscan_nexts = 0;
	path->yb_plan_info.estimated_num_bmscan_prevs = 0;
	path->yb_plan_info.first_fetch_limit = 0;
	path->yb_startup_rows = first_batch_frac * path->rows;
	/*
	 * Initialize to -1 to indicate the values are not set.
	 *
	 * YB_TODO(#27232) : Enhance EXPLAIN to show round trips for
	 * bitmap scans and check to see if we still need to set these
	 * valuess to -1.
	 */
	path->yb_plan_info.estimated_num_index_result_pages = -1;
	path->yb_plan_info.estimated_num_bmscan_result_pages = -1;

	/* Local filter costs */
	cost_qual_eval(&qual_cost, local_clauses, root);
	startup_cost += qual_cost.startup;
	run_cost += qual_cost.per_tuple * result_tuples;
	even_run_cost += qual_cost.per_tuple * result_tuples;

	/* tlist eval costs are paid per output row, not per tuple scanned */
	startup_cost += path->pathtarget->cost.startup;
	run_cost += path->pathtarget->cost.per_tuple * path->rows;
	even_run_cost += path->pathtarget->cost.per_tuple * path->rows;

	path->disabled_nodes =
		(baserel->pgs_mask & enable_mask) == enable_mask ? 0 : 1;

	/*
	 * A fractional parallel per-executor page count (< 1) credits negative
	 * per-page terms to run_cost.  If the first response's share moved to
	 * startup_cost leaves run_cost below zero, fold the deficit back so that
	 * startup_cost never exceeds total_cost.
	 */
	if (run_cost < 0.0)
	{
		startup_cost += run_cost;
		run_cost = 0.0;
	}

	path->yb_even_run_cost = fmin(even_run_cost, run_cost);
	path->startup_cost = startup_cost;
	path->total_cost = startup_cost + run_cost;
}

/*
 * yb_bnl_outer_skip_rows
 *	  Estimate the number of leading OUTER rows a Batched Nested Loop pulls
 *	  before it reaches the first outer key that matches anything in the inner,
 *	  when the outer is sorted on the join key.
 *
 * A BNL PROBES the inner by key (a parameterized "key = ANY(batch)" scan), so
 * the inner is never walked or skipped the way a merge-join inner is -- inner
 * sortedness is irrelevant.  The inner mismatch manifests entirely as the
 * outer skipping: low-key (or high-key, for a DESC scan) leading outer batches
 * probe the inner and return nothing until the outer reaches the inner's
 * matching range.  That leading prefix is this function's estimate.
 *
 * We require only that the OUTER is sorted on a join key: take the leading
 * outer pathkey and find a mergejoinable join clause whose equivalence class
 * matches it (no inner pathkey is needed).  Both sides' statistics are used,
 * in different roles: the INNER supplies a single boundary value, its first
 * join key in the outer's sort order, and the OUTER's own statistics estimate
 * the fraction of outer rows that sort before that boundary.  This is the
 * outer half of what initial_cost_mergejoin derives, and
 * yb_bnl_outer_skip_selectivity seeds it as mergejoinscansel does and adjusts
 * it with yb_adjust_scansel_for_restrictions: the outer's own range bounds
 * remove leading mismatches the full column counts (e.g. "outer.k >= c" with
 * c >= min(inner.k) has NO leading mismatch, yet the full-column fraction is
 * large), and the inner's bound on the side where its keys start moves its
 * first key, since the inner's restrictions apply on every probe.
 *
 * Returns 0 (the conservative fallback merge join also uses) when the outer is
 * unsorted, no mergejoinable join clause matches the leading pathkey, or the
 * statistics the estimate needs are unavailable.
 */
static double
yb_bnl_outer_skip_rows(PlannerInfo *root, Path *outer_path,
					   JoinType jointype, List *joinrestrictinfo)
{
	double		outer_path_rows = outer_path->rows;
	PathKey    *opathkey;
	EquivalenceClass *opeclass;
	ListCell   *lc;

	if (outer_path->pathkeys == NIL || outer_path_rows <= 0)
		return 0.0;

	/* An outer-side (LEFT/ANTI) join must scan the whole outer: no skip. */
	if (jointype == JOIN_LEFT || jointype == JOIN_ANTI)
		return 0.0;

	opathkey = (PathKey *) linitial(outer_path->pathkeys);
	opeclass = opathkey->pk_eclass;

	foreach(lc, joinrestrictinfo)
	{
		RestrictInfo *rinfo = (RestrictInfo *) lfirst(lc);
		double		outerstartsel;

		if (rinfo->mergeopfamilies == NIL)
			continue;

		update_mergeclause_eclasses(root, rinfo);

		/*
		 * The clause must reference the outer leading pathkey's equivalence
		 * class on one of its sides; the inner side then supplies the
		 * boundary key for the leading-mismatch fraction.
		 */
		if (rinfo->left_ec != opeclass && rinfo->right_ec != opeclass)
			continue;

		/*
		 * Fraction of the filtered outer that sorts before the inner's first
		 * matching key.  Negative means the needed stats were unavailable:
		 * fall back to the conservative no-skip estimate.
		 */
		outerstartsel =
			yb_bnl_outer_skip_selectivity(root, (Node *) rinfo->clause,
										  opathkey->pk_opfamily,
										  opathkey->pk_cmptype,
										  outer_path->parent->relids);
		if (outerstartsel < 0.0)
			return 0.0;

		return rint(outer_path_rows * outerstartsel);
	}
	return 0.0;
}

/*
 * yb_init_bnl_workspace
 *	  Populate the BNL-specific fields of `workspace`, ahead of
 *	  initial_cost_nestloop's startup adjustment.  yb_first_batch_size is
 *	  also copied onto the NestPath, so createplan.c derives the executor's
 *	  first-batch factor from the sizing that was actually costed.  For
 *	  non-BNL paths the fields are reset to their no-op defaults.
 */
void
yb_init_bnl_workspace(JoinCostWorkspace *workspace, PlannerInfo *root,
					  RelOptInfo *joinrel,
					  Path *outer_path, Path *inner_path, List *pathkeys,
					  JoinType jointype, JoinPathExtraData *extra)
{
	/*
	 * The full batch size reads as "first batch not trimmed" to every
	 * consumer, making it the safe no-op default even for non-YB rels.
	 */
	workspace->yb_first_batch_size = yb_bnl_batch_size;
	workspace->yb_outer_skip_rows = 0.0;
	workspace->yb_sorted_batches = false;
	workspace->yb_limit_bound_kept = false;
	workspace->yb_startup_rows_frac = 0.0;
	workspace->yb_first_batch_join_rows_frac = 0.0;
	workspace->yb_first_batch_run_cost = 0.0;
	workspace->yb_startup_outer_rows = 0.0;

	if (!IsYugaByteEnabled())
		return;

	/*
	 * yb_is_outer_inner_batched matches the gate initial_cost_nestloop uses
	 * to decide yb_batch_size, and is equivalent here to createplan.c's
	 * yb_is_nestloop_batched (per the disjointness asserted in
	 * yb_get_batched_relids).
	 */
	if (!yb_is_outer_inner_batched(outer_path, inner_path))
		return;

	/*
	 * The fields are consumed only under the modern cost model: legacy BNL
	 * costing ignores them, and createplan.c's legacy branch derives its own
	 * first-batch factor.
	 */
	if (!yb_enable_base_scans_cost_model)
		return;

	/* createplan.c sorts each batch's output when the join has pathkeys. */
	workspace->yb_sorted_batches = (pathkeys != NIL);

	/*
	 * The executor trims the first batch, and the first fetch of that
	 * batch's probe, only while the LIMIT's row bound is in effect
	 * (yb_plan_keeps_limit_bound).  The join path is not built yet, so no
	 * path is passed for its uniqkeys.  Those count only for a query with a
	 * DISTINCT, and no trimmed first batch is costed for such a query
	 * (root->limit_tuples below).  An Incremental Sort keeps the bound, but
	 * the first probe is then costed as that of a full batch.
	 */
	workspace->yb_limit_bound_kept =
		yb_plan_keeps_limit_bound(root, pathkeys, NULL);

	/*
	 * Decide the LIMIT-driven first-batch outer-row count.  When the
	 * optimization does not apply, leave yb_first_batch_size at the full
	 * batch size, matching the executor falling through to a full batch.
	 */
	if (yb_bnl_optimize_first_batch && root->limit_tuples > 0)
	{
		SemiAntiJoinFactors semifactors;
		double		output_tuple_per_outer_tuple;

		compute_semi_anti_join_factors(root, joinrel,
									   outer_path->parent, inner_path->parent,
									   jointype, NULL, extra->restrictlist,
									   &semifactors);
		output_tuple_per_outer_tuple =
			semifactors.outer_match_frac * semifactors.match_count;

		if (output_tuple_per_outer_tuple > 0)
		{
			double		fbs = ceil(root->limit_tuples /
								   output_tuple_per_outer_tuple);

			if (fbs < 1.0)
				fbs = 1.0;
			if (fbs > (double) yb_bnl_batch_size)
				fbs = (double) yb_bnl_batch_size;
			workspace->yb_first_batch_size = (int) fbs;
		}
	}

	/* Leading empty outer batches, when the outer is sorted on the join key. */
	workspace->yb_outer_skip_rows =
		yb_bnl_outer_skip_rows(root, outer_path, jointype,
							   extra->restrictlist);
}

/*
 * yb_first_fetch_limit
 *	  The row bound the LIMIT clause puts on this scan's first fetch
 *	  (LIMIT count + OFFSET), or 0 when the executor will not apply one.
 *
 * This is not an estimate: it is derived from the query and plan shape.  A
 * non-constant LIMIT or OFFSET leaves root->yb_limit_tuples at -1, and no
 * bound is modeled at all.
 *
 * A scan running under a Limit node has its first fetch trimmed to
 * LIMIT count + OFFSET, unless one of the executor's cancellation rules
 * applies.  Each rule clears plan_limit, and each check below mirrors one:
 *
 * - a Limit with a known bound (root->yb_limit_tuples).
 * - no grouping, aggregation, window function or set-returning function
 *   above the scan: nodeAgg.c clears the bound, and the others consume the
 *   whole input before producing.
 * - DISTINCT: a Unique over the path's own ordering keeps the bound, but
 *   only the first fetch is trimmed.  The trim is modeled when that
 *   fetch is expected to give the Unique all the rows it needs, that
 *   is, when the rows up to the bound are all distinct at the path's rows
 *   per group (duplicates are adjacent in sorted input).  Otherwise the
 *   Unique pulls a default-sized second fetch and the untrimmed costing is
 *   the closer estimate.  A group estimate within 1% of the path's rows
 *   is taken as one row per group: for several DISTINCT columns the
 *   estimate falls a little short of the rows even where every row is
 *   distinct.
 * - serial only: a parallel range is fetched whole, with the row and size
 *   limits lifted, regardless of any LIMIT
 *   (yb_scan_apply_next_parallel_range).
 * - no local quals: execScan.c clears the bound when the scan has a qual to
 *   evaluate locally.
 * - pathkeys satisfy query_pathkeys: a Sort above the scan clears the bound
 *   before pulling its input (nodeSort.c), so the bound reaches the scan
 *   only when this path needs no sort.  An Incremental Sort on a presorted
 *   prefix keeps the bound but must read past it to close its last group,
 *   again pulling a default-sized second fetch, so it is treated the same
 *   way.  A path whose uniqkeys already satisfy the DISTINCT (a distinct
 *   index scan) gets no Sort for the DISTINCT in either scan direction, so
 *   only the ORDER BY's sort_pathkeys have to be satisfied.
 * - not parameterized: the inner side of a (batched) nested loop sizes its
 *   own requests; its LIMIT interaction is the join's to model.
 *
 * The bound only sizes the first batch's share of the row-proportional
 * costs (yb_charge_startup_cost_by_first_batch); the scan is still
 * costed as a full pull, matching PostgreSQL's convention that the consumer
 * (cost_limit) prices an early stop.  Pricing the trim into total_cost here
 * too would double-count the savings.  Leaving the later, default-sized
 * fetches in run_cost also matches the executor: only the first fetch
 * carries the bound.
 */
static Cardinality
yb_first_fetch_limit(PlannerInfo *root, Path *path, bool has_local_quals)
{
	if (path->parallel_workers > 0 ||
		has_local_quals ||
		path->param_info != NULL)
		return 0.0;

	return yb_plan_limit_bound(root, path);
}

/*
 * yb_plan_keeps_limit_bound
 *	  Whether the plan between the Limit and a path with the given pathkeys
 *	  leaves the LIMIT's row bound in effect: the bound is known, the path
 *	  needs no Sort, and the query has no grouping, aggregate, window
 *	  function or set-returning function.  yb_first_fetch_limit has the
 *	  reason for each rule.
 *
 * uniqkeys_path is the path whose uniqkeys can satisfy the query's DISTINCT,
 * so that only the ORDER BY needs the pathkeys.  It is NULL for a path that
 * is not built yet, and such a path is taken to have no such uniqkeys.
 */
static bool
yb_plan_keeps_limit_bound(PlannerInfo *root, List *pathkeys,
						  Path *uniqkeys_path)
{
	Query	   *parse = root->parse;

	if (root->yb_limit_tuples <= 0)
		return false;

	if (!pathkeys_contained_in(root->query_pathkeys, pathkeys) &&
		!(parse->distinctClause &&
		  uniqkeys_path != NULL &&
		  yb_has_sufficient_uniqkeys(root, uniqkeys_path) &&
		  pathkeys_contained_in(root->sort_pathkeys, pathkeys)))
		return false;

	return !(parse->groupClause ||
			 parse->groupingSets ||
			 parse->hasAggs ||
			 parse->hasWindowFuncs ||
			 parse->hasTargetSRFs ||
			 root->hasHavingQual);
}

/*
 * yb_plan_limit_bound
 *	  The row bound the LIMIT clause puts on a path with the given path's
 *	  ordering (LIMIT count + OFFSET), or 0 when the plan above the path
 *	  clears the bound.  These are the rules of yb_first_fetch_limit that do
 *	  not depend on the scan itself.
 */
static Cardinality
yb_plan_limit_bound(PlannerInfo *root, Path *path)
{
	Query	   *parse = root->parse;

	if (!yb_plan_keeps_limit_bound(root, path->pathkeys, path))
		return 0.0;

	if (parse->distinctClause)
	{
		List	   *distinct_exprs = get_sortgrouplist_exprs(parse->distinctClause,
														   parse->targetList);
		Cardinality	ngroups = estimate_num_groups(root, distinct_exprs,
													  path->rows, NULL, NULL);
		Cardinality	needed_rows = root->yb_limit_tuples * path->rows /
			fmax(ngroups, 1.0);

		if (clamp_row_est(needed_rows) > root->yb_limit_tuples &&
			ngroups < 0.99 * path->rows)
			return 0.0;
	}

	return root->yb_limit_tuples;
}

/*
 * yb_batched_clauses
 *	  The clauses of a parameterized scan of rel in the form the scan is
 *	  estimated with: a clause that has a batched form over batchedrelids is
 *	  replaced by that form, and the others are returned as they are.
 *
 * A batched clause probes rel with a batch of outer values per rescan, and
 * eqsel multiplies its per-value selectivity by the number of values
 * (yb_batch_expr_size).  The batched clauses one batch feeds are zipped into
 * one row comparison against the batch's tuples (createplan.c), so the batch
 * probes rel once per tuple, not once per combination of the clauses' values.
 * Each of those clauses is given a share of the batch size on a copy of its
 * batched form, and the shares multiply to the batch size.  A clause with a
 * batch of its own keeps the whole batch size.
 *
 * One batch feeds the clauses whose batched relations one join batches:
 * clauses with a relation in common, since one join batches a relation, and
 * clauses linked by one of groups.  A caller that passes only some of the
 * scan's parameterized clauses passes in groups the sets of relations that
 * those clauses read together (yb_clause_batched_groups).  The links come from
 * the clauses alone, not from the groups that paths accumulate on the
 * ParamPathInfo, so the estimate does not depend on the order the paths are
 * built in.  Clauses on disjoint relations may be fed by nested joins, each
 * with a batch of its own.
 *
 * The shares are assigned in clause order, each at most the reciprocal of its
 * clause's selectivity, where eqsel would clamp it, and the last clause takes
 * the rest; the selectivities then multiply to the estimate for the batch in
 * any clause order.  yb_cost_index passes the clauses in index column order,
 * so the leading key columns take as many values as they have, and
 * yb_estimate_seeks_nexts_in_index_scan, which crosses the columns' shares as
 * IN lists, counts one target per tuple of the batch.
 *
 * As var_eq_non_const does for one value, the estimate assumes that a probe
 * tuple has rows in rel, so it matches at least one.  When the per-value
 * selectivities multiply to less than one row of rel, rel has fewer rows than
 * value combinations and its columns are not independent.  The clauses then
 * carry rows_scale factors that together raise the estimate to one row per
 * probe tuple, each clause taking as much as keeps its selectivity within
 * one.  eqsel applies them.  They scale the rows the clauses select and leave
 * the shares alone, so the seek and next estimate still counts one target per
 * tuple of the batch.
 */
List *
yb_batched_clauses(PlannerInfo *root, RelOptInfo *rel, List *clauses,
				   Relids batchedrelids, List *groups)
{
	int			nclauses = list_length(clauses);
	RestrictInfo **batched = palloc0(nclauses * sizeof(RestrictInfo *));
	Relids	   *relids = palloc0(nclauses * sizeof(Relids));
	int		   *set = palloc(nclauses * sizeof(int));
	Selectivity *sel = palloc0(nclauses * sizeof(Selectivity));
	double	   *share = palloc0(nclauses * sizeof(double));
	double	   *rows_scale = palloc0(nclauses * sizeof(double));
	List	   *result = NIL;
	ListCell   *lc;

	foreach(lc, clauses)
	{
		int			i = foreach_current_index(lc);

		batched[i] = yb_get_batched_restrictinfo(lfirst(lc), batchedrelids,
												 rel->relids);
		if (batched[i])
			relids[i] = bms_intersect(batched[i]->right_relids,
									  batchedrelids);
		set[i] = i;
	}

	/* Label the clauses one batch feeds with one set number. */
	for (int i = 0; i < nclauses; i++)
	{
		for (int j = i + 1; batched[i] && j < nclauses; j++)
		{
			bool		together = bms_overlap(relids[i], relids[j]);
			ListCell   *lc2;

			foreach(lc2, groups)
			{
				Relids		group = (Relids) lfirst(lc2);

				if (bms_overlap(relids[i], group) &&
					bms_overlap(relids[j], group))
					together = true;
			}

			if (batched[j] && together && set[j] != set[i])
			{
				int			from = set[j];

				for (int k = 0; k < nclauses; k++)
				{
					if (set[k] == from)
						set[k] = set[i];
				}
			}
		}
	}

	for (int s = 0; s < nclauses; s++)
	{
		int			last = -1;
		int			nmembers = 0;
		double		remaining = 0;
		Selectivity joint_sel = 1.0;

		/*
		 * The set's batch size, the smallest of its clauses' (each capped by
		 * its own outer rows), and the product of their per-value
		 * selectivities, estimated as for an unbatched parameterized scan.
		 */
		for (int i = 0; i < nclauses; i++)
		{
			double		batch_size;

			if (!batched[i] || set[i] != s)
				continue;

			last = i;
			nmembers++;
			batch_size = yb_batch_expr_size(root, rel->relid,
											get_rightop(batched[i]->clause));
			if (remaining == 0 || batch_size < remaining)
				remaining = batch_size;
			sel[i] = clause_selectivity(root, list_nth(clauses, i),
										rel->relid, JOIN_INNER, NULL);
			joint_sel *= sel[i];
		}

		if (nmembers < 2)
			continue;

		for (int i = 0; i < last; i++)
		{
			if (!batched[i] || set[i] != s)
				continue;

			share[i] = remaining;
			if (sel[i] > 0 && 1.0 / sel[i] < share[i])
				share[i] = 1.0 / sel[i];
			remaining /= share[i];
		}
		share[last] = remaining;

		double		rows_per_probe = rel->tuples * joint_sel;

		if (rows_per_probe > 0 && rows_per_probe < 1.0)
		{
			double		scale = 1.0 / rows_per_probe;

			for (int i = 0; i <= last && scale > 1.0; i++)
			{
				double		room;

				if (!batched[i] || set[i] != s)
					continue;

				/* The factor that takes this clause's selectivity to one. */
				room = 1.0 / (sel[i] * share[i]);
				if (room <= 1.0)
					continue;

				rows_scale[i] = Min(scale, room);
				scale /= rows_scale[i];
			}
		}
	}

	foreach(lc, clauses)
	{
		int			i = foreach_current_index(lc);
		RestrictInfo *rinfo = lfirst(lc);

		if (share[i] > 0)
		{
			YbBatchedExpr *bexpr;

			rinfo = copyObject(batched[i]);
			bexpr = castNode(YbBatchedExpr, get_rightop(rinfo->clause));
			bexpr->share = share[i];
			bexpr->rows_scale = rows_scale[i];
		}
		else if (batched[i])
			rinfo = batched[i];

		result = lappend(result, rinfo);
		bms_free(relids[i]);
	}

	pfree(batched);
	pfree(relids);
	pfree(set);
	pfree(sel);
	pfree(share);
	pfree(rows_scale);

	return result;
}

/*
 * yb_count_scan_relations
 *	  Count the relations the given path tree scans: each table, and each
 *	  index that a scan of the table uses.
 *
 * A parallel worker starts with empty catalog caches, so each of these costs
 * it a relcache build against the master before its first fetch.  An index
 * is a relation of its own: a worker reads about as much of the catalog for
 * the index as for the table.  Only the partitions left after plan-time pruning
 * are in the tree; run-time pruning is not modeled.
 *
 * A path that has inputs counts what its inputs count.  The switch has the
 * path types that can be below a Gather and scan a relation or have an input.
 * Any other type counts nothing.
 */
static int
yb_count_scan_relations(Path *path)
{
	int			count = 0;
	ListCell   *lc;

	if (path == NULL)
		return 0;

	switch (nodeTag(path))
	{
		case T_Path:
		case T_ForeignPath:
			if (path->parent->rtekind == RTE_RELATION)
				count = 1;
			break;
		case T_IndexPath:
			/* the table and the index */
			count = 2;
			break;
		case T_BitmapHeapPath:
			count = 1 +
				yb_count_bitmap_indexes(((BitmapHeapPath *) path)->bitmapqual);
			break;
		case T_YbBitmapTablePath:
			count = 1 +
				yb_count_bitmap_indexes(((YbBitmapTablePath *) path)->bitmapqual);
			break;
		case T_TidPath:
		case T_TidRangePath:
			count = 1;
			break;
		case T_AppendPath:
			foreach(lc, ((AppendPath *) path)->subpaths)
				count += yb_count_scan_relations((Path *) lfirst(lc));
			break;
		case T_MergeAppendPath:
			foreach(lc, ((MergeAppendPath *) path)->subpaths)
				count += yb_count_scan_relations((Path *) lfirst(lc));
			break;
		case T_HashPath:
		case T_MergePath:
		case T_NestPath:
			count = yb_count_scan_relations(((JoinPath *) path)->outerjoinpath) +
				yb_count_scan_relations(((JoinPath *) path)->innerjoinpath);
			break;
		case T_AggPath:
			count = yb_count_scan_relations(((AggPath *) path)->subpath);
			break;
		case T_GroupPath:
			count = yb_count_scan_relations(((GroupPath *) path)->subpath);
			break;
		case T_GroupingSetsPath:
			count = yb_count_scan_relations(((GroupingSetsPath *) path)->subpath);
			break;
		case T_IncrementalSortPath:
			count = yb_count_scan_relations(((IncrementalSortPath *) path)->spath.subpath);
			break;
		case T_LimitPath:
			count = yb_count_scan_relations(((LimitPath *) path)->subpath);
			break;
		case T_MaterialPath:
			count = yb_count_scan_relations(((MaterialPath *) path)->subpath);
			break;
		case T_MemoizePath:
			count = yb_count_scan_relations(((MemoizePath *) path)->subpath);
			break;
		case T_MinMaxAggPath:
			/* one scan for each aggregate, run as an initplan */
			foreach(lc, ((MinMaxAggPath *) path)->mmaggregates)
				count += yb_count_scan_relations(lfirst_node(MinMaxAggInfo, lc)->path);
			break;
		case T_ProjectSetPath:
			count = yb_count_scan_relations(((ProjectSetPath *) path)->subpath);
			break;
		case T_ProjectionPath:
			count = yb_count_scan_relations(((ProjectionPath *) path)->subpath);
			break;
		case T_SortPath:
			count = yb_count_scan_relations(((SortPath *) path)->subpath);
			break;
		case T_SubqueryScanPath:
			count = yb_count_scan_relations(((SubqueryScanPath *) path)->subpath);
			break;
		case T_UniquePath:
			count = yb_count_scan_relations(((UniquePath *) path)->subpath);
			break;
		default:
			break;
	}

	return count;
}

/*
 * yb_count_bitmap_indexes
 *	  Count the index scans under the bitmapqual of a bitmap scan.
 */
static int
yb_count_bitmap_indexes(Path *bitmapqual)
{
	int			count = 0;
	ListCell   *lc;

	if (IsA(bitmapqual, BitmapAndPath))
	{
		foreach(lc, ((BitmapAndPath *) bitmapqual)->bitmapquals)
			count += yb_count_bitmap_indexes((Path *) lfirst(lc));
	}
	else if (IsA(bitmapqual, BitmapOrPath))
	{
		foreach(lc, ((BitmapOrPath *) bitmapqual)->bitmapquals)
			count += yb_count_bitmap_indexes((Path *) lfirst(lc));
	}
	else
		count = 1;

	return count;
}

/*
 * yb_parallel_catalog_setup_cost
 *	  Startup cost of the catalog data the workers of a Gather or Gather
 *	  Merge load before their first fetch.
 *
 * A worker is a new backend, so its catalog caches start empty.  Without
 * catalog preloading, a worker builds a relcache entry for every table and
 * index its plan opens, each a few round trips to the master, and the charge
 * is per relation of the plan.
 *
 * Where a new backend preloads its caches (YbCatalogPreloadRequired), a
 * worker repeats the preload this backend did, and its plan's relations are
 * in the caches by then.  The delay follows what is preloaded: the relations,
 * attributes and statistics rows of the database, and the function names
 * when pg_proc is preloaded.  This backend's own preload counted them, and a
 * count, unlike the time the preload took, depends only on what the catalog
 * held then.  A cache that was not preloaded counts nothing.  A minimal
 * preload leaves user relations out, so both charges apply.
 *
 * The preload terms are scaled with yb_parallel_setup_cost_per_relation, so
 * that setting it to 0 removes the whole charge.  The workers load
 * concurrently, so the delay before the first tuple grows less than in
 * proportion to the number of workers.  The part of the delay that grows
 * with the number of workers is not charged.
 *
 * Without YB a worker reads the catalog from shared buffers, and there is no
 * charge.
 */
static Cost
yb_parallel_catalog_setup_cost(Path *subpath)
{
	Cost		cost = 0;
	bool		preload;

	if (!IsYugaByteEnabled())
		return 0;

	preload = YbCatalogPreloadRequired();
	if (preload)
	{
		double		relations = YbGetCatalogCachePreloadedRows(RELOID);
		double		attributes = YbGetCatalogCachePreloadedRows(ATTNUM);
		double		statistics = YbGetCatalogCachePreloadedRows(STATRELATTINH);
		double		proc_names = YbGetCatalogCachePreloadedLists(PROCOID);
		Cost		preload_cost;

		preload_cost = YB_PARALLEL_PRELOAD_COST_BASE +
			YB_PARALLEL_PRELOAD_COST_PER_RELATION * relations +
			YB_PARALLEL_PRELOAD_COST_PER_ATTRIBUTE * attributes +
			YB_PARALLEL_PRELOAD_COST_PER_STATISTIC * statistics +
			YB_PARALLEL_PRELOAD_COST_PER_PROC_NAME_PAIR *
			proc_names * proc_names / 2;

		cost += preload_cost * yb_parallel_setup_cost_per_relation /
			YB_DEFAULT_PARALLEL_SETUP_COST_PER_RELATION;
	}

	if (!preload || YbUseMinimalCatalogCachesPreload())
		cost += yb_parallel_setup_cost_per_relation *
			yb_count_scan_relations(subpath);

	return cost;
}

/*
 * yb_worker_rows_before_leader_reads
 *	  The number of rows a worker under the given Gather or Gather Merge
 *	  produces before the leader can read any of them.
 *
 * A worker puts its rows in a tuple queue, and the leader sees the rows in
 * the queue only once they fill a quarter of it or the worker finishes
 * (tqueue.c sends without force_flush, see shm_mq_sendv).  A worker therefore
 * produces enough rows to fill a quarter of the queue, or all of its rows,
 * before the leader can read the first of them.
 *
 * A worker finishes before filling a quarter of the queue, after LIMIT count
 * + OFFSET rows, only when the executor gives the Gather or Gather Merge the
 * LIMIT's bound (ExecSetTupleBound).  The bound passes through no node that
 * can discard or combine rows, and a LIMIT WITH TIES sets none.  The Gather
 * or Gather Merge must therefore be above the whole scan/join tree, either at
 * the topmost scan/join rel or at an upper rel, with no DISTINCT above it.
 * The Gather of a set operation does not count: the node that removes the
 * duplicates or the Sort of the query's ORDER BY can be above it.  A Sort,
 * grouping, aggregates, window functions or set-returning functions above the
 * path stop the bound as well, and yb_plan_limit_bound returns 0 for those.
 */
static double
yb_worker_rows_before_leader_reads(PlannerInfo *root, Path *gather_path,
								   Path *subpath)
{
	/* a quarter of PARALLEL_TUPLE_QUEUE_SIZE (execParallel.c) */
	const double queue_bytes = 65536 / 4;

	/* a minimal tuple's header and the queue's length word */
	double		tuple_bytes = subpath->pathtarget->width + 24;
	double		rows = ceil(queue_bytes / tuple_bytes);
	RelOptInfo *rel = gather_path->parent;

	if (root->parse->distinctClause == NIL &&
		root->parse->setOperations == NULL &&
		root->parse->limitOption != LIMIT_OPTION_WITH_TIES &&
		(IS_UPPER_REL(rel) || bms_equal(rel->relids, root->all_query_rels)))
	{
		Cardinality limit_bound = yb_plan_limit_bound(root, gather_path);

		if (limit_bound > 0 && limit_bound < rows)
			rows = limit_bound;
	}

	return fmin(rows, subpath->rows);
}

/*
 * yb_path_rows_subpath
 *	  The subpath that the path gets its rows from as it returns them, for a
 *	  path that stores no yb_startup_rows and yb_even_run_cost of its own,
 *	  or NULL for a path that stores them.
 *
 * Such a path returns its rows as it reads the rows of the subpath, so its
 * first rows take a like share of the subpath's rows, and its run cost is
 * the run cost of the subpath and the work that the path does for each row.
 * The subpath of a nested loop or a hash join is the outer side.  A nested
 * loop returns the join rows of an outer row before it reads the next outer
 * row, and a hash join reads its inner side whole before its first row.
 *
 * A path that reads more of the subpath before it returns a row is not such
 * a path.  A batched nested loop reads a batch of outer rows first, and
 * stores its own numbers (final_cost_nestloop).  An aggregate that does not
 * group sorted rows, and a hash join that returns only the inner rows
 * without a match, read the whole subpath first.
 */
static Path *
yb_path_rows_subpath(Path *path)
{
	switch (nodeTag(path))
	{
		case T_ProjectionPath:
			return ((ProjectionPath *) path)->subpath;
		case T_ProjectSetPath:
			return ((ProjectSetPath *) path)->subpath;
		case T_SubqueryScanPath:
			return ((SubqueryScanPath *) path)->subpath;
		case T_LockRowsPath:
			return ((LockRowsPath *) path)->subpath;
		case T_IncrementalSortPath:
			return ((IncrementalSortPath *) path)->spath.subpath;
		case T_UniquePath:
			return ((UniquePath *) path)->subpath;
		case T_GroupPath:
			return ((GroupPath *) path)->subpath;
		case T_AggPath:
			if (((AggPath *) path)->aggstrategy != AGG_SORTED)
				return NULL;
			return ((AggPath *) path)->subpath;
		case T_WindowAggPath:
			return ((WindowAggPath *) path)->subpath;
		case T_NestPath:
			if (yb_is_nestloop_batched((NestPath *) path))
				return NULL;
			return ((NestPath *) path)->jpath.outerjoinpath;
		case T_HashPath:
			if (((HashPath *) path)->jpath.jointype == JOIN_RIGHT_ANTI)
				return NULL;
			return ((HashPath *) path)->jpath.outerjoinpath;
		default:
			return NULL;
	}
}

/*
 * yb_path_startup_rows
 *	  The number of the path's rows that the path's startup_cost pays for
 *	  (yb_startup_rows).  A path that stores no number of its own passes on
 *	  that of its subpath (yb_path_rows_subpath): the rows that it returns
 *	  for those rows of the subpath.
 */
Cardinality
yb_path_startup_rows(Path *path)
{
	Path	   *subpath = yb_path_rows_subpath(path);

	if (subpath == NULL)
		return path->yb_startup_rows;
	if (subpath->rows <= 0)
		return 0.0;
	return yb_path_startup_rows(subpath) * path->rows / subpath->rows;
}

/*
 * yb_path_even_run_cost
 *	  The part of the path's run cost that is spread evenly over all of the
 *	  path's rows (yb_even_run_cost).  A path that stores no part of its
 *	  own (yb_path_rows_subpath) adds its own work for each row to the part
 *	  of its subpath.  For a nested loop, that work includes the scans of
 *	  the inner side.
 */
Cost
yb_path_even_run_cost(Path *path)
{
	Path	   *subpath = yb_path_rows_subpath(path);

	if (subpath == NULL)
		return path->yb_even_run_cost;

	return yb_path_even_run_cost(subpath) +
		(path->total_cost - path->startup_cost) -
		(subpath->total_cost - subpath->startup_cost);
}

/*
 * yb_run_cost_for_rows
 *	  The part of a path's run cost that producing its first 'rows' rows
 *	  takes, for a path of path_rows rows whose startup cost pays for
 *	  startup_rows of them.
 *
 * even_run_cost is the part of the run cost that is spread evenly over all
 * of the path's rows: what PostgreSQL does for each row, such as local
 * filters and the target list.  The rest of the run cost is the storage work
 * for the rows after the first startup_rows, so it is spread over those later
 * rows only.  storage_rows is the number of rows whose storage work the first
 * 'rows' rows take: 'rows' itself, or more for a path that does the storage
 * work of several rows at a time (yb_path_storage_rows).
 */
Cost
yb_run_cost_for_rows(Cost run_cost, Cost even_run_cost, double path_rows,
					 double startup_rows, double rows, double storage_rows)
{
	double		later_rows = path_rows - startup_rows;
	Cost		cost;

	if (path_rows <= 0)
		return 0.0;

	even_run_cost = fmax(fmin(even_run_cost, run_cost), 0.0);
	cost = even_run_cost * fmin(rows, path_rows) / path_rows;
	if (storage_rows > startup_rows && later_rows > 0)
		cost += (run_cost - even_run_cost) *
			fmin(storage_rows - startup_rows, later_rows) / later_rows;

	return cost;
}

/*
 * yb_bnl_later_batches
 *	  The number of batches that a batched nested loop reads after the first
 *	  batch that gives join rows (yb_first_batch_join_rows), up to the batch
 *	  that holds the last of the loop's first 'rows' rows.  It is 0 when that
 *	  first batch holds all of those rows.
 */
static double
yb_bnl_later_batches(NestPath *nest, double rows)
{
	Path	   *path = &nest->jpath.path;
	Path	   *outer_path = nest->jpath.outerjoinpath;
	double		batch_rows;

	if (rows <= nest->yb_first_batch_join_rows ||
		path->rows <= 0 || outer_path->rows <= 0)
		return 0.0;

	/*
	 * A row that a rounding error puts past the end of a batch does not
	 * count as a row of the next batch.
	 */
	batch_rows = path->rows * yb_bnl_batch_size / outer_path->rows;
	return ceil((rows - nest->yb_first_batch_join_rows) / batch_rows -
				1.0e-6);
}

/*
 * yb_path_storage_rows
 *	  The number of the path's rows whose storage work is done when the path
 *	  has returned its first 'rows' rows.  A path with a subpath that it
 *	  gets its rows from (yb_path_rows_subpath) passes on the number of the
 *	  subpath.
 *
 * yb_run_cost_for_rows() spreads the storage work evenly over the rows after
 * those of the startup cost.  That is right for a scan.  A batched nested
 * loop reads a batch of outer rows and probes the inner side with the batch
 * before it returns the first join row of the batch, so its rows do not cost
 * the same.  The number for a batched nested loop is therefore the number of
 * evenly costed rows whose storage work equals that of the loop's first
 * 'rows' rows:
 *
 * - The rows of the first batch that gives join rows, after those of the
 *   startup cost, take the later responses of that batch's probe as they
 *   come.  Together they cost yb_first_batch_run_cost_frac of the storage
 *   work, and each of them an equal part of that share.
 * - A later batch costs its outer rows and its probe, and the batch's first
 *   row pays for both.  The later batches share the rest of the storage work
 *   equally, so the number runs to the end of the batch that holds the last
 *   of 'rows' (yb_bnl_later_batches).
 */
static double
yb_path_storage_rows(Path *path, double rows)
{
	Path	   *subpath = yb_path_rows_subpath(path);

	if (IsA(path, NestPath) && subpath == NULL)
	{
		NestPath   *nest = (NestPath *) path;
		Path	   *outer_path = nest->jpath.outerjoinpath;
		double		startup_rows = path->yb_startup_rows;
		double		first_batch_join_rows = nest->yb_first_batch_join_rows;
		double		later_rows = path->rows - startup_rows;
		double		cost_frac = nest->yb_first_batch_run_cost_frac;
		double		nbatches;

		if (rows <= startup_rows || later_rows <= 0 || outer_path->rows <= 0)
			return rows;
		if (path->rows <= first_batch_join_rows)
			return fmin(rows, path->rows);

		if (rows <= first_batch_join_rows)
			return startup_rows + later_rows * cost_frac *
				(rows - startup_rows) /
				(first_batch_join_rows - startup_rows);

		nbatches = yb_bnl_later_batches(nest, rows);
		return startup_rows + later_rows *
			(cost_frac + (1.0 - cost_frac) *
			 fmin(nbatches * path->rows * yb_bnl_batch_size /
				  outer_path->rows /
				  (path->rows - first_batch_join_rows), 1.0));
	}

	/* The rows of the subpath's rows whose storage work is done. */
	if (subpath == NULL || path->rows <= 0 || subpath->rows <= 0)
		return rows;
	return yb_path_storage_rows(subpath, rows * subpath->rows / path->rows) *
		path->rows / subpath->rows;
}

/*
 * yb_path_is_sorted_by_exprs
 *	  Whether the path returns the rows that agree on all of exprs next to
 *	  each other, because the path is sorted by them: every one of exprs is
 *	  among the path's first list_length(exprs) sort keys.
 */
static bool
yb_path_is_sorted_by_exprs(Path *path, List *exprs)
{
	ListCell   *lc;

	foreach(lc, exprs)
	{
		Expr	   *expr = (Expr *) lfirst(lc);
		bool		found = false;
		ListCell   *lc2;

		foreach(lc2, path->pathkeys)
		{
			PathKey    *pathkey = lfirst_node(PathKey, lc2);

			if (foreach_current_index(lc2) >= list_length(exprs))
				break;
			if (find_ec_member_matching_expr(pathkey->pk_eclass, expr,
											 path->parent->relids) != NULL)
			{
				found = true;
				break;
			}
		}
		if (!found)
			return false;
	}

	return true;
}

/*
 * yb_memoize_first_calls_cost
 *	  What the first 'calls' calls of a Memoize node cost above their share
 *	  of the cost of all of the node's calls.  outer_path is the outer side
 *	  of the nested loop that calls the node.
 *
 * cost_memoize_rescan() costs every call by the hit ratio of all est_calls
 * calls.  The first calls have a lower hit ratio, because a key misses the
 * cache at its first call: with every key equally likely at each call, the
 * first calls hold more distinct keys than their share of all the keys,
 * which is what the hit ratio of all calls would take.  They do hold only
 * that share when the outer path is sorted by the cache keys, because the
 * calls of a key then follow each other.
 *
 * The hit ratio of the first calls is estimated as cost_memoize_rescan()
 * estimates that of all calls, from the estimates it stored in the path.
 * The calls that the lower ratio turns from hits into misses each cost a
 * scan of the subpath.
 */
static Cost
yb_memoize_first_calls_cost(MemoizePath *mpath, Path *outer_path,
							double calls)
{
	Cardinality est_calls = mpath->est_calls;
	Cardinality ndistinct = mpath->est_unique_keys;
	Cardinality first_ndistinct;
	double		first_hit_ratio;

	if (calls <= 0 || calls >= est_calls || ndistinct <= 0)
		return 0.0;

	if (yb_path_is_sorted_by_exprs(outer_path, mpath->param_exprs))
		first_ndistinct = fmax(ndistinct * calls / est_calls, 1.0);
	else
		first_ndistinct = ndistinct *
			(1.0 - pow(1.0 - 1.0 / fmax(ndistinct, 1.0), calls));

	/* Calls that are fewer than their distinct keys have no hit. */
	first_hit_ratio = fmax((calls - first_ndistinct) / calls, 0.0) *
		fmin(mpath->est_entries / first_ndistinct, 1.0);
	if (first_hit_ratio >= mpath->est_hit_ratio)
		return 0.0;

	return calls * mpath->subpath->total_cost *
		(mpath->est_hit_ratio - first_hit_ratio);
}

/*
 * yb_inner_first_scan_cost
 *	  What the first 'rows' rows of a nested loop cost above their share of
 *	  the loop's run cost, because the loop's first scan of its inner side
 *	  costs more than a rescan.  'calls' is the number of outer rows that
 *	  the rows come from.
 *
 * An inner side that keeps its rows, such as a Materialize node, reads its
 * input in the first scan only, so cost_rescan() gives a rescan a lower run
 * cost than the first scan.  The loop's run cost holds the difference once,
 * and the first rows' share of the run cost holds only their fraction of it
 * (yb_path_even_run_cost).  The loop makes the first scan for its first
 * outer row, though, so the first rows pay the whole difference, or the part
 * of it that 'calls' gives when the rows come from less than one outer row.
 *
 * As in final_cost_nestloop(), a loop that leaves the inner scan at an outer
 * row's first match (a semi or anti join, or a unique inner side) pays for
 * the whole first scan.
 */
static Cost
yb_inner_first_scan_cost(NestPath *nest, double calls, double rows)
{
	Path	   *path = &nest->jpath.path;
	Path	   *inner_path = nest->jpath.innerjoinpath;
	Cost		rescan_startup_cost;
	Cost		rescan_total_cost;
	Cost		first_scan_cost;
	double		scan_frac;

	/* cost_rescan() uses the root only for a Memoize node. */
	Assert(!IsA(inner_path, MemoizePath));
	cost_rescan(NULL, inner_path, &rescan_startup_cost, &rescan_total_cost);
	first_scan_cost = (inner_path->total_cost - inner_path->startup_cost) -
		(rescan_total_cost - rescan_startup_cost);
	if (first_scan_cost <= 0)
		return 0.0;

	/*
	 * The part of the first scan that the rows take, less the rows' share of
	 * the loop's rows: their share of the run cost holds that much of the
	 * difference already.
	 */
	scan_frac = fmin(calls, 1.0) - fmin(rows, path->rows) / path->rows;
	if (scan_frac <= 0)
		return 0.0;

	return first_scan_cost * scan_frac;
}

/*
 * yb_first_rows_extra_cost
 *	  What the path's first 'rows' rows cost above their share of the path's
 *	  run cost, because of the inner sides of the nested loops that produce
 *	  the rows: the first calls of a Memoize node miss its cache more often
 *	  than all of its calls (yb_memoize_first_calls_cost), and the first scan
 *	  of an inner side of another kind can cost more than a rescan
 *	  (yb_inner_first_scan_cost).
 *
 * A batched nested loop reads its outer side a batch at a time, so the outer
 * side has this cost for the outer rows up to the end of the batch that
 * holds the outer row of the last of the loop's first 'rows' rows
 * (yb_bnl_later_batches).  The loop's startup cost holds this cost of the
 * outer side for yb_startup_outer_rows outer rows, and the loop's run cost is
 * lower by as much (initial_cost_nestloop), so the rows' share of the run
 * cost (yb_path_storage_rows) is lower by a like share of that amount.  What
 * the rows are charged of that amount already, the amount less that share,
 * is taken off.
 *
 * A path that only passes on the rows of a subpath (yb_path_rows_subpath)
 * has this cost for the subpath's rows that its first 'rows' rows come from.
 * The inner side of a hash join is read whole before the join's first row.
 * Its nested loops produce all of their rows, which the path's cost holds,
 * so the inner side adds nothing here.
 *
 * A merge join reads each side that it does not sort only as far as the
 * join's first 'rows' rows take, so the nested loops of such a side count
 * for the side's rows up to there.  A side that the join sorts is read whole
 * and adds nothing, as the inner side of a hash join does.
 *
 * An Append reads its children one after another, so only the child that
 * holds the last of the first 'rows' rows is read in part and has this cost.
 * A Merge Append reads all of its children at once, each in proportion to
 * its rows.  The workers of a Parallel Append read several children at
 * once, and its children are not followed.
 */
Cost
yb_first_rows_extra_cost(Path *path, double rows)
{
	Path	   *subpath;

	if (!yb_enable_base_scans_cost_model)
		return 0.0;

	switch (nodeTag(path))
	{
		case T_NestPath:
			{
				NestPath   *nest = (NestPath *) path;
				Path	   *outer_path = nest->jpath.outerjoinpath;
				Path	   *inner_path = nest->jpath.innerjoinpath;
				double		calls;
				Cost		cost;

				if (path->rows <= 0)
					return 0.0;

				if (yb_is_nestloop_batched(nest))
				{
					double		later_rows;
					double		share = 1.0;

					/*
					 * The outer rows that the loop has read: those of its
					 * startup cost and the batches after them.
					 */
					calls = fmin(nest->yb_startup_outer_rows +
								 yb_bnl_later_batches(nest, rows) *
								 yb_bnl_batch_size,
								 outer_path->rows);
					later_rows = path->rows - path->yb_startup_rows;
					if (later_rows > 0)
						share = (yb_path_storage_rows(path, rows) -
								 path->yb_startup_rows) / later_rows;
					share = fmax(fmin(share, 1.0), 0.0);
					cost = yb_first_rows_extra_cost(outer_path, calls) -
						nest->yb_startup_outer_extra_cost * (1.0 - share);
					return fmax(cost, 0.0);
				}

				/* The outer rows that the join's rows come from. */
				calls = fmin(rows, path->rows) * outer_path->rows / path->rows;
				cost = yb_first_rows_extra_cost(outer_path, calls);
				if (IsA(inner_path, MemoizePath))
					cost +=
						yb_memoize_first_calls_cost((MemoizePath *) inner_path,
													outer_path, calls);
				else
					cost += yb_inner_first_scan_cost(nest, calls, rows);
				return cost;
			}
		case T_AppendPath:
			{
				AppendPath *append = (AppendPath *) path;
				double		rows_left = fmin(rows, path->rows);
				ListCell   *lc;

				if (path->parallel_aware)
					return 0.0;

				foreach(lc, append->subpaths)
				{
					Path	   *child = (Path *) lfirst(lc);

					if (rows_left < child->rows)
						return yb_first_rows_extra_cost(child, rows_left);
					rows_left -= child->rows;
				}
				return 0.0;
			}
		case T_MergeAppendPath:
			{
				MergeAppendPath *mappend = (MergeAppendPath *) path;
				double		rows_frac;
				Cost		cost = 0.0;
				ListCell   *lc;

				if (path->rows <= 0)
					return 0.0;

				rows_frac = fmin(rows, path->rows) / path->rows;
				foreach(lc, mappend->subpaths)
				{
					Path	   *child = (Path *) lfirst(lc);

					cost += yb_first_rows_extra_cost(child,
													 child->rows * rows_frac);
				}
				return cost;
			}
		case T_MergePath:
			{
				MergePath  *merge = (MergePath *) path;
				Path	   *outer_path = merge->jpath.outerjoinpath;
				Path	   *inner_path = merge->jpath.innerjoinpath;
				double		outer_skip_rows = merge->yb_outer_skip_rows;
				double		inner_skip_rows = merge->yb_inner_skip_rows;
				double		rows_frac;
				double		side_rows;
				Cost		cost = 0.0;

				if (path->rows <= 0)
					return 0.0;

				/*
				 * Of a side, the rows that the join reads before its first
				 * row, and the join's rows' share of the rest that the join
				 * reads.
				 */
				rows_frac = fmin(rows, path->rows) / path->rows;
				if (merge->outersortkeys == NIL)
				{
					side_rows = outer_skip_rows +
						(merge->yb_outer_rows - outer_skip_rows) * rows_frac;
					cost += yb_first_rows_extra_cost(outer_path, side_rows);
				}
				if (merge->innersortkeys == NIL)
				{
					side_rows = inner_skip_rows +
						(merge->yb_inner_rows - inner_skip_rows) * rows_frac;
					cost += yb_first_rows_extra_cost(inner_path, side_rows);
				}
				return cost;
			}
		default:
			break;
	}

	/* The subpath's rows that the path's rows come from. */
	subpath = yb_path_rows_subpath(path);
	if (subpath == NULL || path->rows <= 0)
		return 0.0;
	return yb_first_rows_extra_cost(subpath,
									fmin(rows, path->rows) *
									subpath->rows / path->rows);
}

/*
 * yb_path_run_cost_for_rows
 *	  The part of the path's run cost that producing the path's first 'rows'
 *	  rows takes: yb_run_cost_for_rows() with what the path stores, and what
 *	  the path's nested loops cost more for those rows
 *	  (yb_first_rows_extra_cost).
 */
Cost
yb_path_run_cost_for_rows(Path *path, double rows)
{
	return yb_run_cost_for_rows(path->total_cost - path->startup_cost,
								yb_path_even_run_cost(path), path->rows,
								yb_path_startup_rows(path), rows,
								yb_path_storage_rows(path, rows)) +
		yb_first_rows_extra_cost(path, rows);
}

/*
 * yb_cost_append_for_one_partition
 *	  Redo the costs of cost_append() for an Append whose rescans each run at
 *	  most one subpath.
 *
 * Unlike cost_append(), which sums the subpaths, this charges the Append one
 * subpath when the executor's partition pruning leaves at most one of them to
 * each rescan (yb_exec_pruning_leaves_one_subpath).  Pruning does so when the
 * join clauses of the path's parameterization equate the whole partition key
 * with values of the outer row, so summing the subpaths charges a nested loop
 * every partition of its inner table for each outer row.
 *
 * Which subpath a rescan runs depends on the values of the parameters, so
 * the subpaths are averaged, each weighted by the tuples of its partition:
 * the rescans are assumed to reach the partitions in proportion to their
 * sizes.  A partition that no rescan reaches is therefore still charged its
 * share.
 *
 * A batched Append is left as cost_append() costs it, because the keys of one
 * batch can be in several partitions.
 */
void
yb_cost_append_for_one_partition(PlannerInfo *root, AppendPath *apath)
{
	RelOptInfo *rel = apath->path.parent;
	ParamPathInfo *param_info = apath->path.param_info;
	List	   *prunequal;
	double		total_tuples = 0;
	double		rows = 0;
	Cost		startup_cost = 0;
	Cost		total_cost = 0;
	ListCell   *lc;

	if (!enable_partition_pruning ||
		param_info == NULL || param_info->ppi_clauses == NIL ||
		YB_PATH_NEEDS_BATCHED_RELS(&apath->path))
		return;

	/* cost_append() costs an ordered or parallel-aware Append its own way. */
	if (apath->path.pathkeys != NIL || apath->path.parallel_aware)
		return;

	foreach(lc, apath->subpaths)
	{
		Path	   *subpath = (Path *) lfirst(lc);

		/* The weights need the tuples of one partition for each subpath. */
		if (subpath->parent->part_scheme != NULL)
			return;

		total_tuples += subpath->parent->tuples;
	}

	/* The clauses that create_append_plan() passes for run-time pruning. */
	prunequal = list_concat(extract_actual_clauses(rel->baserestrictinfo,
												   false),
							get_actual_clauses(param_info->ppi_clauses));
	if (!yb_exec_pruning_leaves_one_subpath(root, rel, apath->subpaths,
											prunequal))
		return;

	foreach(lc, apath->subpaths)
	{
		Path	   *subpath = (Path *) lfirst(lc);
		double		weight;

		weight = (total_tuples > 0)
			? subpath->parent->tuples / total_tuples
			: 1.0 / list_length(apath->subpaths);

		rows += weight * subpath->rows;
		startup_cost += weight * subpath->startup_cost;
		total_cost += weight * subpath->total_cost;
	}

	apath->path.rows = clamp_row_est(rows);
	apath->path.startup_cost = startup_cost;
	apath->path.total_cost = total_cost +
		cpu_tuple_cost * APPEND_CPU_COST_MULTIPLIER * apath->path.rows;
}
