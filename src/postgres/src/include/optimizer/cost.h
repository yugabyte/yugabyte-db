/*-------------------------------------------------------------------------
 *
 * cost.h
 *	  prototypes for costsize.c and clausesel.c.
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/optimizer/cost.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef COST_H
#define COST_H

#include "nodes/pathnodes.h"
#include "nodes/plannodes.h"


/* defaults for costsize.c's Cost parameters */
/* NB: cost-estimation code should use the variables, not these constants! */
/* If you change these, update backend/utils/misc/postgresql.conf.sample */
#define DEFAULT_SEQ_PAGE_COST  1.0
#define DEFAULT_RANDOM_PAGE_COST  4.0
#define DEFAULT_CPU_TUPLE_COST	0.01
#define DEFAULT_CPU_INDEX_TUPLE_COST 0.005
#define DEFAULT_CPU_OPERATOR_COST  0.0025
#define DEFAULT_PARALLEL_TUPLE_COST 0.1
#define DEFAULT_PARALLEL_SETUP_COST  1000.0

/* defaults for non-Cost parameters */
#define DEFAULT_RECURSIVE_WORKTABLE_FACTOR  10.0
#define DEFAULT_EFFECTIVE_CACHE_SIZE  524288	/* measured in pages */

/* YB */
#define YB_DEFAULT_PARALLEL_TUPLE_COST  0.22
#define YB_DEFAULT_PARALLEL_SETUP_COST  4080.0
/*
 * A parallel worker starts with empty catalog caches and builds a relcache
 * entry for every table and index its plan opens.  The default is three
 * catalog reads at the local round-trip cost (yb_local_roundtrip_cost), which
 * an entry takes before the reads that a table's constraints, defaults,
 * triggers and policies add.  Charged per relation in Gather and Gather Merge
 * startup_cost.  Where a new backend preloads its catalog caches, the preload
 * terms below are charged, scaled by yb_parallel_setup_cost_per_relation over
 * this default, and this charge applies only if the preload is a minimal one,
 * which leaves user relations out.
 */
#define YB_DEFAULT_PARALLEL_SETUP_COST_PER_RELATION  60.0
/*
 * Where a new backend preloads its catalog caches, a parallel worker preloads
 * them before its first fetch, and the delay follows what is preloaded and
 * not the worker's plan.  These are the terms of that delay at the default
 * yb_parallel_setup_cost_per_relation, charged in Gather and Gather Merge
 * startup_cost: a fixed part, a part for each relation, attribute and
 * statistics row in the database, and a part for each pair of function names,
 * because the preload of pg_proc compares each row's name with the names
 * before it.
 */
#define YB_PARALLEL_PRELOAD_COST_BASE  4200.0
#define YB_PARALLEL_PRELOAD_COST_PER_RELATION  0.77
#define YB_PARALLEL_PRELOAD_COST_PER_ATTRIBUTE  0.22
#define YB_PARALLEL_PRELOAD_COST_PER_STATISTIC  0.18
#define YB_PARALLEL_PRELOAD_COST_PER_PROC_NAME_PAIR  0.002
#define YB_DEFAULT_INTERCLOUD_COST 10.0
#define	YB_DEFAULT_INTERREGION_COST 10.0
#define	YB_DEFAULT_INTERZONE_COST 9.5
#define YB_DEFAULT_LOCAL_COST 9.4
#define YB_DEFAULT_PER_TUPLE_COST 10.0
#define YB_DEFAULT_FETCH_COST 4.0
#define YB_DEFAULT_DOCDB_BLOCK_SIZE 32768
/* LSM Lookup costs */
#define YB_DEFAULT_DOCDB_NEXT_CPU_CYCLES 5
#define YB_DEFAULT_SEEK_COST_FACTOR 0.4
#define YB_DEFAULT_PREV_COST_FACTOR 2.4

/* YB: DocDB row decode and process cost */
#define YB_DEFAULT_DOCDB_MERGE_CPU_CYCLES 5
/* YB: DocDB storage filter cost */
#define YB_DEFAULT_DOCDB_REMOTE_FILTER_OVERHEAD_CYCLES 3
/* YB: Merge scan's k-way merge, in units of cpu_operator_cost per row merged */
#define YB_DEFAULT_MERGE_SCAN_ROW_COST_FACTOR 6.0
#define YB_DEFAULT_MERGE_SCAN_STREAM_COST_FACTOR 2.0
/* YB: Network transfer cost */
#define YB_DEFAULT_LOCAL_ROUNDTRIP_COST 20.0
#define YB_DEFAULT_LOCAL_TRANSFER_COST 800.0
#define YB_DEFAULT_INTER_REGION_ROUNDTRIP_COST (2 * YB_DEFAULT_LOCAL_ROUNDTRIP_COST)
#define YB_DEFAULT_INTER_REGION_TRANSFER_COST (2 * YB_DEFAULT_LOCAL_TRANSFER_COST)
#define YB_DEFAULT_INTER_ZONE_ROUNDTRIP_COST (1.1 * YB_DEFAULT_LOCAL_ROUNDTRIP_COST)
#define YB_DEFAULT_INTER_ZONE_TRANSFER_COST (1.1 * YB_DEFAULT_LOCAL_TRANSFER_COST)
/*
 * YB: TODO : Since we cannot currently estimate the number of key value pairs
 * per tuple, we use a constant heuristic value of 3.
 */
#define YB_DEFAULT_NUM_KEY_VALUE_PAIRS_PER_TUPLE 3
/*
 * YB: TODO : Since we cannot currently estimate the number of SST files per
 * table, we use a constant heuristic value of 3.
 */
#define YB_DEFAULT_NUM_SST_FILES_PER_TABLE 3
/*
 * YB: TODO : To avoid expensive seek for a key, DocDB performs a series of
 * nexts in hope to find the key among the following tuples. This configurable
 * parameter should be exposed in PG code to be used here.
 */
#define MAX_NEXTS_TO_AVOID_SEEK 2
/*
 * YB: The cost of the extra work in DocDB each time a backward scan reaches a
 * key and steps back from it (PreparePrev), on top of the seek, next and prev
 * costs.  The extra time grows with the number of SST files, which the
 * planner does not know, so this is a compromise over one to four files.
 * architecture/design/ysql-backward-seek-cost.md has the measurements behind
 * the value and the reason it is not a multiple of the seek cost.
 */
#define YB_BACKWARD_SEEK_EXTRA_CPU_CYCLES 100

typedef enum
{
	CONSTRAINT_EXCLUSION_OFF,	/* do not use c_e */
	CONSTRAINT_EXCLUSION_ON,	/* apply c_e to all rels */
	CONSTRAINT_EXCLUSION_PARTITION, /* apply c_e to otherrels only */
}			ConstraintExclusionType;

/* possible values for yb_enable_cbo */
typedef enum
{
	YB_COST_MODEL_LEGACY_IGNORE_STATS_BNL = -5,
	YB_COST_MODEL_LEGACY_BNL = -4,
	YB_COST_MODEL_LEGACY_STATS_BNL = -3,
	YB_COST_MODEL_LEGACY = -2,
	YB_COST_MODEL_LEGACY_STATS = -1,
	YB_COST_MODEL_OFF = 0,
	YB_COST_MODEL_ON,
} YbCostModel;


/*
 * prototypes for costsize.c
 *	  routines to compute costs and sizes
 */

/* parameter variables and flags (see also optimizer.h) */
extern PGDLLIMPORT Cost disable_cost;
extern PGDLLIMPORT int max_parallel_workers_per_gather;
extern PGDLLIMPORT bool enable_seqscan;
extern PGDLLIMPORT bool enable_indexscan;
extern PGDLLIMPORT bool enable_indexonlyscan;
extern PGDLLIMPORT bool enable_bitmapscan;
extern PGDLLIMPORT bool enable_tidscan;
extern PGDLLIMPORT bool enable_sort;
extern PGDLLIMPORT bool enable_incremental_sort;
extern PGDLLIMPORT bool enable_hashagg;
extern PGDLLIMPORT bool enable_nestloop;
extern PGDLLIMPORT bool enable_material;
extern PGDLLIMPORT bool enable_memoize;
extern PGDLLIMPORT bool enable_mergejoin;
extern PGDLLIMPORT bool enable_hashjoin;
extern PGDLLIMPORT bool enable_gathermerge;
extern PGDLLIMPORT bool enable_partitionwise_join;
extern PGDLLIMPORT bool enable_partitionwise_aggregate;
extern PGDLLIMPORT bool enable_parallel_append;
extern PGDLLIMPORT bool enable_parallel_hash;
extern PGDLLIMPORT bool enable_partition_pruning;
extern PGDLLIMPORT bool enable_presorted_aggregate;
extern PGDLLIMPORT bool enable_async_append;
extern PGDLLIMPORT int constraint_exclusion;

/* YB */
extern PGDLLIMPORT double yb_network_fetch_cost;
extern PGDLLIMPORT double yb_intercloud_cost;
extern PGDLLIMPORT double yb_interregion_cost;
extern PGDLLIMPORT double yb_interzone_cost;
extern PGDLLIMPORT double yb_local_cost;
extern PGDLLIMPORT double yb_seq_block_cost;
extern PGDLLIMPORT double yb_random_block_cost;
extern PGDLLIMPORT int yb_docdb_merge_cpu_cycles;
extern PGDLLIMPORT int yb_docdb_remote_filter_overhead_cycles;
extern PGDLLIMPORT double yb_docdb_next_cpu_cycles;
extern PGDLLIMPORT double yb_inter_region_roundtrip_cost;
extern PGDLLIMPORT double yb_inter_region_transfer_cost;
extern PGDLLIMPORT double yb_inter_zone_roundtrip_cost;
extern PGDLLIMPORT double yb_inter_zone_transfer_cost;
extern PGDLLIMPORT double yb_local_roundtrip_cost;
extern PGDLLIMPORT double yb_local_transfer_cost;
extern PGDLLIMPORT double yb_seek_cost_factor;
extern PGDLLIMPORT double yb_prev_cost_factor;
extern PGDLLIMPORT double yb_merge_scan_row_cost_factor;
extern PGDLLIMPORT double yb_merge_scan_stream_cost_factor;
extern PGDLLIMPORT bool yb_enable_bitmapscan;
extern PGDLLIMPORT bool yb_enable_geolocation_costing;

/*
 * YB: If true, we will always prefer batched nested loop join plans over
 * nested loop join plans.
 */
extern PGDLLIMPORT bool yb_enable_batchednl;
extern PGDLLIMPORT YbCostModel yb_enable_cbo;
extern PGDLLIMPORT bool yb_ignore_stats;
extern PGDLLIMPORT bool yb_legacy_bnl_cost;
extern PGDLLIMPORT bool yb_ignore_bool_cond_for_legacy_estimate;

extern double index_pages_fetched(double tuples_fetched, BlockNumber pages,
								  double index_pages, PlannerInfo *root);
extern void yb_cost_seqscan(Path *path, PlannerInfo *root,
							RelOptInfo *baserel, ParamPathInfo *param_info);
extern void cost_seqscan(Path *path, PlannerInfo *root, RelOptInfo *baserel,
						 ParamPathInfo *param_info);
extern void cost_samplescan(Path *path, PlannerInfo *root, RelOptInfo *baserel,
							ParamPathInfo *param_info);
extern void yb_cost_index(IndexPath *path, PlannerInfo *root,
						  double loop_count, bool partial_path);
extern void cost_index(IndexPath *path, PlannerInfo *root,
					   double loop_count, bool partial_path);
extern void cost_bitmap_heap_scan(Path *path, PlannerInfo *root, RelOptInfo *baserel,
								  ParamPathInfo *param_info,
								  Path *bitmapqual, double loop_count);
extern void yb_cost_bitmap_table_scan(Path *path, PlannerInfo *root, RelOptInfo *baserel,
									  ParamPathInfo *param_info,
									  Path *bitmapqual, double loop_count);
extern void cost_bitmap_and_node(BitmapAndPath *path, PlannerInfo *root);
extern void yb_cost_bitmap_and_node(BitmapAndPath *path, PlannerInfo *root);
extern void cost_bitmap_or_node(BitmapOrPath *path, PlannerInfo *root);
extern void yb_cost_bitmap_or_node(BitmapOrPath *path, PlannerInfo *root);
extern void cost_bitmap_tree_node(Path *path, Cost *cost, Selectivity *selec);
extern void yb_cost_bitmap_tree_node(Path *path, Cost *cost, Selectivity *selec,
									 int *ybctid_width);
extern void cost_tidscan(Path *path, PlannerInfo *root,
						 RelOptInfo *baserel, List *tidquals, ParamPathInfo *param_info);
extern void cost_tidrangescan(Path *path, PlannerInfo *root,
							  RelOptInfo *baserel, List *tidrangequals,
							  ParamPathInfo *param_info);
extern void cost_subqueryscan(SubqueryScanPath *path, PlannerInfo *root,
							  RelOptInfo *baserel, ParamPathInfo *param_info,
							  bool trivial_pathtarget);
extern void cost_functionscan(Path *path, PlannerInfo *root,
							  RelOptInfo *baserel, ParamPathInfo *param_info);
extern void cost_valuesscan(Path *path, PlannerInfo *root,
							RelOptInfo *baserel, ParamPathInfo *param_info);
extern void cost_tablefuncscan(Path *path, PlannerInfo *root,
							   RelOptInfo *baserel, ParamPathInfo *param_info);
extern void cost_ctescan(Path *path, PlannerInfo *root,
						 RelOptInfo *baserel, ParamPathInfo *param_info);
extern void cost_namedtuplestorescan(Path *path, PlannerInfo *root,
									 RelOptInfo *baserel, ParamPathInfo *param_info);
extern void cost_resultscan(Path *path, PlannerInfo *root,
							RelOptInfo *baserel, ParamPathInfo *param_info);
extern void cost_recursive_union(Path *runion, Path *nrterm, Path *rterm);
extern void cost_sort(Path *path, PlannerInfo *root,
					  List *pathkeys, int input_disabled_nodes,
					  Cost input_cost, double tuples, int width,
					  Cost comparison_cost, int sort_mem,
					  double limit_tuples);
extern void cost_incremental_sort(Path *path,
								  PlannerInfo *root, List *pathkeys, int presorted_keys,
								  int input_disabled_nodes,
								  Cost input_startup_cost, Cost input_total_cost,
								  double input_tuples, int width, Cost comparison_cost, int sort_mem,
								  double limit_tuples);
extern void cost_append(AppendPath *apath, PlannerInfo *root);
extern void cost_merge_append(Path *path, PlannerInfo *root,
							  List *pathkeys, int n_streams,
							  int input_disabled_nodes,
							  Cost input_startup_cost, Cost input_total_cost,
							  double tuples);
extern void cost_material(Path *path,
						  bool enabled, int input_disabled_nodes,
						  Cost input_startup_cost, Cost input_total_cost,
						  double tuples, int width);
extern void cost_agg(Path *path, PlannerInfo *root,
					 AggStrategy aggstrategy, const AggClauseCosts *aggcosts,
					 int numGroupCols, double numGroups,
					 List *quals,
					 int disabled_nodes,
					 Cost input_startup_cost, Cost input_total_cost,
					 double input_tuples, double input_width);
extern void cost_windowagg(Path *path, PlannerInfo *root,
						   List *windowFuncs, WindowClause *winclause,
						   int input_disabled_nodes,
						   Cost input_startup_cost, Cost input_total_cost,
						   double input_tuples);
extern void cost_group(Path *path, PlannerInfo *root,
					   int numGroupCols, double numGroups,
					   List *quals,
					   int input_disabled_nodes,
					   Cost input_startup_cost, Cost input_total_cost,
					   double input_tuples);
extern void initial_cost_nestloop(PlannerInfo *root,
								  JoinCostWorkspace *workspace,
								  JoinType jointype, uint64 enable_mask,
								  Path *outer_path, Path *inner_path,
								  JoinPathExtraData *extra);
extern void final_cost_nestloop(PlannerInfo *root, NestPath *path,
								JoinCostWorkspace *workspace,
								JoinPathExtraData *extra);
extern void initial_cost_mergejoin(PlannerInfo *root,
								   JoinCostWorkspace *workspace,
								   JoinType jointype,
								   List *mergeclauses,
								   Path *outer_path, Path *inner_path,
								   List *outersortkeys, List *innersortkeys,
								   int outer_presorted_keys,
								   JoinPathExtraData *extra);
extern void final_cost_mergejoin(PlannerInfo *root, MergePath *path,
								 JoinCostWorkspace *workspace,
								 JoinPathExtraData *extra);
extern void initial_cost_hashjoin(PlannerInfo *root,
								  JoinCostWorkspace *workspace,
								  JoinType jointype,
								  List *hashclauses,
								  Path *outer_path, Path *inner_path,
								  JoinPathExtraData *extra,
								  bool parallel_hash);
extern void final_cost_hashjoin(PlannerInfo *root, HashPath *path,
								JoinCostWorkspace *workspace,
								JoinPathExtraData *extra);
extern void cost_gather(GatherPath *path, PlannerInfo *root,
						RelOptInfo *rel, ParamPathInfo *param_info, double *rows);
extern void cost_gather_merge(GatherMergePath *path, PlannerInfo *root,
							  RelOptInfo *rel, ParamPathInfo *param_info,
							  int input_disabled_nodes,
							  Cost input_startup_cost, Cost input_total_cost,
							  double *rows);
extern void cost_subplan(PlannerInfo *root, SubPlan *subplan, Plan *plan);
extern void cost_qual_eval(QualCost *cost, List *quals, PlannerInfo *root);
extern void cost_qual_eval_node(QualCost *cost, Node *qual, PlannerInfo *root);
extern void compute_semi_anti_join_factors(PlannerInfo *root,
										   RelOptInfo *joinrel,
										   RelOptInfo *outerrel,
										   RelOptInfo *innerrel,
										   JoinType jointype,
										   SpecialJoinInfo *sjinfo,
										   List *restrictlist,
										   SemiAntiJoinFactors *semifactors);
extern void set_baserel_size_estimates(PlannerInfo *root, RelOptInfo *rel);
extern double get_parameterized_baserel_size(PlannerInfo *root,
											 RelOptInfo *rel,
											 List *param_clauses);
extern double get_parameterized_joinrel_size(PlannerInfo *root,
											 RelOptInfo *rel,
											 Path *outer_path,
											 Path *inner_path,
											 SpecialJoinInfo *sjinfo,
											 List *restrict_clauses);
extern void set_joinrel_size_estimates(PlannerInfo *root, RelOptInfo *rel,
									   RelOptInfo *outer_rel,
									   RelOptInfo *inner_rel,
									   SpecialJoinInfo *sjinfo,
									   List *restrictlist);
extern void set_subquery_size_estimates(PlannerInfo *root, RelOptInfo *rel);
extern void set_function_size_estimates(PlannerInfo *root, RelOptInfo *rel);
extern void set_values_size_estimates(PlannerInfo *root, RelOptInfo *rel);
extern void set_cte_size_estimates(PlannerInfo *root, RelOptInfo *rel,
								   double cte_rows);
extern void set_tablefunc_size_estimates(PlannerInfo *root, RelOptInfo *rel);
extern void set_namedtuplestore_size_estimates(PlannerInfo *root, RelOptInfo *rel);
extern void set_result_size_estimates(PlannerInfo *root, RelOptInfo *rel);
extern void set_foreign_size_estimates(PlannerInfo *root, RelOptInfo *rel);
extern PathTarget *set_pathtarget_cost_width(PlannerInfo *root, PathTarget *target);
extern double compute_bitmap_pages(PlannerInfo *root, RelOptInfo *baserel,
								   Path *bitmapqual, double loop_count,
								   Cost *cost_p, double *tuples_p);
extern double compute_gather_rows(Path *path);

/* YB declarations */
extern void yb_init_bnl_workspace(JoinCostWorkspace *workspace,
								  PlannerInfo *root, RelOptInfo *joinrel,
								  Path *outer_path, Path *inner_path,
								  List *pathkeys, JoinType jointype,
								  JoinPathExtraData *extra);
extern List *yb_batched_clauses(PlannerInfo *root, RelOptInfo *rel,
								List *clauses, Relids batchedrelids,
								List *groups);
extern PGDLLIMPORT double yb_parallel_setup_cost_per_relation;
extern Cardinality yb_path_startup_rows(Path *path);
extern Cost yb_path_even_run_cost(Path *path);
extern Cost yb_run_cost_for_rows(Cost run_cost, Cost even_run_cost,
								 double path_rows, double startup_rows,
								 double rows);
extern void yb_cost_append_for_one_partition(PlannerInfo *root,
											 AppendPath *apath);

#endif							/* COST_H */
