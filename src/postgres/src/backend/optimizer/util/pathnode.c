/*-------------------------------------------------------------------------
 *
 * pathnode.c
 *	  Routines to manipulate pathlists and create path nodes
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/optimizer/util/pathnode.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "executor/nodeSetOp.h"
#include "foreign/fdwapi.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "optimizer/appendinfo.h"
#include "optimizer/clauses.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/planmain.h"
#include "optimizer/tlist.h"
#include "parser/parsetree.h"
#include "utils/memutils.h"
#include "utils/selfuncs.h"

/* YB includes */
#include "access/xact.h"
#include "access/yb_cost.h"
#include "catalog/pg_am.h"
#include "optimizer/planner.h"
#include "pg_yb_utils.h"

typedef enum
{
	COSTS_EQUAL,				/* path costs are fuzzily equal */
	COSTS_BETTER1,				/* first path is cheaper than second */
	COSTS_BETTER2,				/* second path is cheaper than first */
	COSTS_DIFFERENT,			/* neither path dominates the other on cost */
} PathCostComparison;

/*
 * STD_FUZZ_FACTOR is the normal fuzz factor for compare_path_costs_fuzzily.
 * XXX is it worth making this user-controllable?  It provides a tradeoff
 * between planner runtime and the accuracy of path cost comparisons.
 */
#define STD_FUZZ_FACTOR 1.01

static int	append_total_cost_compare(const ListCell *a, const ListCell *b);
static int	append_startup_cost_compare(const ListCell *a, const ListCell *b);
static List *reparameterize_pathlist_by_child(PlannerInfo *root,
											  List *pathlist,
											  RelOptInfo *child_rel);
static bool pathlist_is_reparameterizable_by_child(List *pathlist,
												   RelOptInfo *child_rel);
/* YB declarations */
static void yb_propagate_subqueryscan_fields(YbPathInfo *parent_fields,
											 RelOptInfo *rel, Path *subpath);
static ParamPathInfo *yb_get_partitioned_parampathinfo(PlannerInfo *root,
													   RelOptInfo *rel,
													   List *subpaths,
													   Relids required_outer);
static void yb_adjust_limit_costs_for_startup_rows(Path *subpath,
												   int64 offset_est,
												   int64 count_est,
												   LimitOption limitOption,
												   Cost *startup_cost,
												   Cost *total_cost);
static int	yb_compare_hint_rank(Path *path1, Path *path2);


/*****************************************************************************
 *		MISC. PATH UTILITIES
 *****************************************************************************/

/*
 * compare_path_costs
 *	  Return -1, 0, or +1 according as path1 is cheaper, the same cost,
 *	  or more expensive than path2 for the specified criterion.
 */
int
compare_path_costs(Path *path1, Path *path2, CostSelector criterion)
{
	/*
	 * YB: A hinted path, or one whose parallelism was forced, wins over a path
	 * that is neither, whatever it costs -- and that has to be settled ahead of
	 * the disabled-node count below.  A join order or method the user asked for
	 * is often reachable only through nodes the enable_* GUCs disable, so the
	 * hinted path tends to carry the larger count; letting the count decide
	 * first answers the hint with a plan it forbids, and says nothing.  See
	 * yb_compare_hint_rank().
	 */
	{
		int			ybRank = yb_compare_hint_rank(path1, path2);

		if (ybRank != 0)
			return ybRank;
	}

	/* Number of disabled nodes, if different, trumps all else. */
	if (unlikely(path1->disabled_nodes != path2->disabled_nodes))
	{
		if (path1->disabled_nodes < path2->disabled_nodes)
			return -1;
		else
			return +1;
	}

	if (criterion == STARTUP_COST)
	{
		if (path1->startup_cost < path2->startup_cost)
			return -1;
		if (path1->startup_cost > path2->startup_cost)
			return +1;

		/*
		 * If paths have the same startup cost (not at all unlikely), order
		 * them by total cost.
		 */
		if (path1->total_cost < path2->total_cost)
			return -1;
		if (path1->total_cost > path2->total_cost)
			return +1;
	}
	else
	{
		if (path1->total_cost < path2->total_cost)
			return -1;
		if (path1->total_cost > path2->total_cost)
			return +1;

		/*
		 * If paths have the same total cost, order them by startup cost.
		 */
		if (path1->startup_cost < path2->startup_cost)
			return -1;
		if (path1->startup_cost > path2->startup_cost)
			return +1;
	}
	return 0;
}

/*
 * compare_fractional_path_costs
 *	  Return -1, 0, or +1 according as path1 is cheaper, the same cost,
 *	  or more expensive than path2 for fetching the specified fraction
 *	  of the total tuples.
 *
 * If fraction is <= 0 or > 1, we interpret it as 1, ie, we select the
 * path with the cheaper total_cost.
 */
int
compare_fractional_path_costs(Path *path1, Path *path2,
							  double fraction)
{
	Cost		cost1,
				cost2;

	/* Number of disabled nodes, if different, trumps all else. */
	if (unlikely(path1->disabled_nodes != path2->disabled_nodes))
	{
		if (path1->disabled_nodes < path2->disabled_nodes)
			return -1;
		else
			return +1;
	}

	if (fraction <= 0.0 || fraction >= 1.0)
		return compare_path_costs(path1, path2, TOTAL_COST);
	cost1 = path1->startup_cost +
		fraction * (path1->total_cost - path1->startup_cost);
	cost2 = path2->startup_cost +
		fraction * (path2->total_cost - path2->startup_cost);
	if (cost1 < cost2)
		return -1;
	if (cost1 > cost2)
		return +1;
	return 0;
}

/*
 * compare_path_costs_fuzzily
 *	  Compare the costs of two paths to see if either can be said to
 *	  dominate the other.
 *
 * We use fuzzy comparisons so that add_path() can avoid keeping both of
 * a pair of paths that really have insignificantly different cost.
 *
 * The fuzz_factor argument must be 1.0 plus delta, where delta is the
 * fraction of the smaller cost that is considered to be a significant
 * difference.  For example, fuzz_factor = 1.01 makes the fuzziness limit
 * be 1% of the smaller cost.
 *
 * The two paths are said to have "equal" costs if both startup and total
 * costs are fuzzily the same.  Path1 is said to be better than path2 if
 * it has fuzzily better startup cost and fuzzily no worse total cost,
 * or if it has fuzzily better total cost and fuzzily no worse startup cost.
 * Path2 is better than path1 if the reverse holds.  Finally, if one path
 * is fuzzily better than the other on startup cost and fuzzily worse on
 * total cost, we just say that their costs are "different", since neither
 * dominates the other across the whole performance spectrum.
 *
 * This function also enforces a policy rule that paths for which the relevant
 * one of parent->consider_startup and parent->consider_param_startup is false
 * cannot survive comparisons solely on the grounds of good startup cost, so
 * we never return COSTS_DIFFERENT when that is true for the total-cost loser.
 * (But if total costs are fuzzily equal, we compare startup costs anyway,
 * in hopes of eliminating one path or the other.)
 */
static PathCostComparison
compare_path_costs_fuzzily(Path *path1, Path *path2, double fuzz_factor)
{
#define CONSIDER_PATH_STARTUP_COST(p)  \
	((p)->param_info == NULL ? (p)->parent->consider_startup : (p)->parent->consider_param_startup)

	/*
	 * YB: ranked ahead of the disabled-node count for the reason given in
	 * compare_path_costs.
	 */
	{
		int			ybRank = yb_compare_hint_rank(path1, path2);

		if (ybRank != 0)
			return ybRank < 0 ? COSTS_BETTER1 : COSTS_BETTER2;
	}

	/* Number of disabled nodes, if different, trumps all else. */
	if (unlikely(path1->disabled_nodes != path2->disabled_nodes))
	{
		if (path1->disabled_nodes < path2->disabled_nodes)
			return COSTS_BETTER1;
		else
			return COSTS_BETTER2;
	}

	/*
	 * Check total cost first since it's more likely to be different; many
	 * paths have zero startup cost.
	 */
	if (path1->total_cost > path2->total_cost * fuzz_factor)
	{
		/* path1 fuzzily worse on total cost */
		if (CONSIDER_PATH_STARTUP_COST(path1) &&
			path2->startup_cost > path1->startup_cost * fuzz_factor)
		{
			/* ... but path2 fuzzily worse on startup, so DIFFERENT */
			return COSTS_DIFFERENT;
		}
		/* else path2 dominates */
		return COSTS_BETTER2;
	}
	if (path2->total_cost > path1->total_cost * fuzz_factor)
	{
		/* path2 fuzzily worse on total cost */
		if (CONSIDER_PATH_STARTUP_COST(path2) &&
			path1->startup_cost > path2->startup_cost * fuzz_factor)
		{
			/* ... but path1 fuzzily worse on startup, so DIFFERENT */
			return COSTS_DIFFERENT;
		}
		/* else path1 dominates */
		return COSTS_BETTER1;
	}
	/* fuzzily the same on total cost ... */
	if (path1->startup_cost > path2->startup_cost * fuzz_factor)
	{
		/* ... but path1 fuzzily worse on startup, so path2 wins */
		return COSTS_BETTER2;
	}
	if (path2->startup_cost > path1->startup_cost * fuzz_factor)
	{
		/* ... but path2 fuzzily worse on startup, so path1 wins */
		return COSTS_BETTER1;
	}
	/* fuzzily the same on both costs */
	return COSTS_EQUAL;

#undef CONSIDER_PATH_STARTUP_COST
}

static BMS_Comparison
yb_bms_compare_ppi(Path *path1, Path *path2)
{
	Relids		path1_batchinfo = YB_PATH_REQ_OUTER_BATCHED(path1);

	Relids		path2_batchinfo = YB_PATH_REQ_OUTER_BATCHED(path2);

	if (bms_is_empty(path1_batchinfo) ^ bms_is_empty(path2_batchinfo))
		return BMS_DIFFERENT;

	return bms_subset_compare(PATH_REQ_OUTER(path1), PATH_REQ_OUTER(path2));
}

/*
 * set_cheapest
 *	  Find the minimum-cost paths from among a relation's paths,
 *	  and save them in the rel's cheapest-path fields.
 *
 * cheapest_total_path is normally the cheapest-total-cost unparameterized
 * path; but if there are no unparameterized paths, we assign it to be the
 * best (cheapest least-parameterized) parameterized path.  However, only
 * unparameterized paths are considered candidates for cheapest_startup_path,
 * so that will be NULL if there are no unparameterized paths.
 *
 * The cheapest_parameterized_paths list collects all parameterized paths
 * that have survived the add_path() tournament for this relation.  (Since
 * add_path ignores pathkeys for a parameterized path, these will be paths
 * that have best cost or best row count for their parameterization.  We
 * may also have both a parallel-safe and a non-parallel-safe path in some
 * cases for the same parameterization in some cases, but this should be
 * relatively rare since, most typically, all paths for the same relation
 * will be parallel-safe or none of them will.)
 *
 * cheapest_parameterized_paths always includes the cheapest-total
 * unparameterized path, too, if there is one; the users of that list find
 * it more convenient if that's included.
 *
 * This is normally called only after we've finished constructing the path
 * list for the rel node.
 */
void
set_cheapest(RelOptInfo *parent_rel)
{
	Path	   *cheapest_startup_path;
	Path	   *cheapest_total_path;
	Path	   *best_param_path;
	List	   *parameterized_paths;
	ListCell   *p;

	Assert(IsA(parent_rel, RelOptInfo));

	if (parent_rel->pathlist == NIL)
		elog(ERROR, "could not devise a query plan for the given query");

	cheapest_startup_path = cheapest_total_path = best_param_path = NULL;
	parameterized_paths = NIL;

	foreach(p, parent_rel->pathlist)
	{
		Path	   *path = (Path *) lfirst(p);
		int			cmp;

		if (path->param_info)
		{
			/* Parameterized path, so add it to parameterized_paths */
			parameterized_paths = lappend(parameterized_paths, path);

			/*
			 * If we have an unparameterized cheapest-total, we no longer care
			 * about finding the best parameterized path, so move on.
			 */
			if (cheapest_total_path)
				continue;

			/*
			 * Otherwise, track the best parameterized path, which is the one
			 * with least total cost among those of the minimum
			 * parameterization.
			 */
			if (best_param_path == NULL)
				best_param_path = path;
			else
			{
				switch (yb_bms_compare_ppi(path,
										   best_param_path))
				{
					case BMS_EQUAL:
						/* keep the cheaper one */
						if (compare_path_costs(path, best_param_path,
											   TOTAL_COST) < 0)
							best_param_path = path;
						break;
					case BMS_SUBSET1:
						/* new path is less-parameterized */
						best_param_path = path;
						break;
					case BMS_SUBSET2:
						/* old path is less-parameterized, keep it */
						break;
					case BMS_DIFFERENT:

						/*
						 * This means that neither path has the least possible
						 * parameterization for the rel.  We'll sit on the old
						 * path until something better comes along.
						 */
						break;
				}
			}
		}
		else
		{
			/* Unparameterized path, so consider it for cheapest slots */
			if (cheapest_total_path == NULL)
			{
				cheapest_startup_path = cheapest_total_path = path;
				continue;
			}

			/*
			 * If we find two paths of identical costs, try to keep the
			 * better-sorted one.  The paths might have unrelated sort
			 * orderings, in which case we can only guess which might be
			 * better to keep, but if one is superior then we definitely
			 * should keep that one.
			 */
			cmp = compare_path_costs(cheapest_startup_path, path, STARTUP_COST);
			if (cmp > 0 ||
				(cmp == 0 &&
				 compare_pathkeys(cheapest_startup_path->pathkeys,
								  path->pathkeys) == PATHKEYS_BETTER2))
				cheapest_startup_path = path;

			cmp = compare_path_costs(cheapest_total_path, path, TOTAL_COST);
			if (cmp > 0 ||
				(cmp == 0 &&
				 compare_pathkeys(cheapest_total_path->pathkeys,
								  path->pathkeys) == PATHKEYS_BETTER2))
				cheapest_total_path = path;
		}
	}

	/* Add cheapest unparameterized path, if any, to parameterized_paths */
	if (cheapest_total_path)
		parameterized_paths = lcons(cheapest_total_path, parameterized_paths);

	/*
	 * If there is no unparameterized path, use the best parameterized path as
	 * cheapest_total_path (but not as cheapest_startup_path).
	 */
	if (cheapest_total_path == NULL)
		cheapest_total_path = best_param_path;
	Assert(cheapest_total_path != NULL);

	parent_rel->cheapest_startup_path = cheapest_startup_path;
	parent_rel->cheapest_total_path = cheapest_total_path;
	parent_rel->cheapest_parameterized_paths = parameterized_paths;

	/*
	 * YB: Promote the cheapest unparameterized Gather/GatherMerge-containing
	 * path tracked by add_path() over the cost-chosen serial
	 * cheapest_total_path.  Falls back silently if no such path was created.
	 */
	if (IsYugaByteEnabled() &&
		yb_test_force_parallel != YB_FORCE_PARALLEL_OFF &&
		cheapest_total_path != NULL &&
		cheapest_total_path->param_info == NULL &&
		cheapest_total_path != parent_rel->yb_forced_gather_path &&
		parent_rel->yb_forced_gather_path != NULL)
	{
		List	   *forced_parameterized_paths =
			list_make1(parent_rel->yb_forced_gather_path);
		ListCell   *lc;

		/*
		 * Join path generation consumes this list, not just
		 * cheapest_total_path.
		 */
		foreach(lc, parent_rel->cheapest_parameterized_paths)
		{
			Path	   *path = (Path *) lfirst(lc);

			if (path->param_info != NULL)
				forced_parameterized_paths =
					lappend(forced_parameterized_paths, path);
		}

		parent_rel->cheapest_total_path = parent_rel->yb_forced_gather_path;
		parent_rel->cheapest_parameterized_paths = forced_parameterized_paths;
	}
}

/*
 * add_path
 *	  Consider a potential implementation path for the specified parent rel,
 *	  and add it to the rel's pathlist if it is worthy of consideration.
 *
 *	  A path is worthy if it has a better sort order (better pathkeys) or
 *	  cheaper cost (as defined below), or generates fewer rows, than any
 *    existing path that has the same or superset parameterization rels.  We
 *    also consider parallel-safe paths more worthy than others.
 *
 *    Cheaper cost can mean either a cheaper total cost or a cheaper startup
 *    cost; if one path is cheaper in one of these aspects and another is
 *    cheaper in the other, we keep both. However, when some path type is
 *    disabled (e.g. due to enable_seqscan=false), the number of times that
 *    a disabled path type is used is considered to be a higher-order
 *    component of the cost. Hence, if path A uses no disabled path type,
 *    and path B uses 1 or more disabled path types, A is cheaper, no matter
 *    what we estimate for the startup and total costs. The startup and total
 *    cost essentially act as a tiebreak when comparing paths that use equal
 *    numbers of disabled path nodes; but in practice this tiebreak is almost
 *    always used, since normally no path types are disabled.
 *
 *	  In addition to possibly adding new_path, we also remove from the rel's
 *    pathlist any old paths that are dominated by new_path --- that is,
 *    new_path is cheaper, at least as well ordered, generates no more rows,
 *    requires no outer rels not required by the old path, and is no less
 *    parallel-safe.
 *
 *	  In most cases, a path with a superset parameterization will generate
 *	  fewer rows (since it has more join clauses to apply), so that those two
 *	  figures of merit move in opposite directions; this means that a path of
 *	  one parameterization can seldom dominate a path of another.  But such
 *	  cases do arise, so we make the full set of checks anyway.
 *
 *	  There are two policy decisions embedded in this function, along with
 *	  its sibling add_path_precheck.  First, we treat all parameterized paths
 *	  as having NIL pathkeys, so that they cannot win comparisons on the
 *	  basis of sort order.  This is to reduce the number of parameterized
 *	  paths that are kept; see discussion in src/backend/optimizer/README.
 *
 *	  Second, we only consider cheap startup cost to be interesting if
 *	  parent_rel->consider_startup is true for an unparameterized path, or
 *	  parent_rel->consider_param_startup is true for a parameterized one.
 *	  Again, this allows discarding useless paths sooner.
 *
 *	  The pathlist is kept sorted by disabled_nodes and then by total_cost,
 *    with cheaper paths at the front.  Within this routine, that's simply a
 *    speed hack: doing it that way makes it more likely that we will reject
 *    an inferior path after a few comparisons, rather than many comparisons.
 *	  However, add_path_precheck relies on this ordering to exit early
 *	  when possible.
 *
 *	  NOTE: discarded Path objects are immediately pfree'd to reduce planner
 *	  memory consumption.  We dare not try to free the substructure of a Path,
 *	  since much of it may be shared with other Paths or the query tree itself;
 *	  but just recycling discarded Path nodes is a very useful savings in
 *	  a large join tree.  We can recycle the List nodes of pathlist, too.
 *
 *	  As noted in optimizer/README, deleting a previously-accepted Path is
 *	  safe because we know that Paths of this rel cannot yet be referenced
 *	  from any other rel, such as a higher-level join.  However, in some cases
 *	  it is possible that a Path is referenced by another Path for its own
 *	  rel; we must not delete such a Path, even if it is dominated by the new
 *	  Path.  Currently this occurs only for IndexPath objects, which may be
 *	  referenced as children of BitmapHeapPaths as well as being paths in
 *	  their own right.  Hence, we don't pfree IndexPaths when rejecting them.
 *	  YB: We ensure that such behavior is avoided for distinct pushdown paths
 *	  in create_distinct_paths by avoiding distinctifying already distinct
 *	  paths.
 *
 * 'parent_rel' is the relation entry to which the path corresponds.
 * 'new_path' is a potential path for parent_rel.
 *
 * Returns nothing, but modifies parent_rel->pathlist.
 */
void
add_path(RelOptInfo *parent_rel, Path *new_path)
{
	bool		accept_new = true;	/* unless we find a superior old path */
	int			insert_at = 0;	/* where to insert new item */
	List	   *new_path_pathkeys;
	ListCell   *p1;

	/*
	 * This is a convenient place to check for query cancel --- no part of the
	 * planner goes very long without calling add_path().
	 */
	CHECK_FOR_INTERRUPTS();

	/* Pretend parameterized paths have no pathkeys, per comment above */
	new_path_pathkeys = new_path->param_info ? NIL : new_path->pathkeys;

	/*
	 * Loop to check proposed new path against old paths.  Note it is possible
	 * for more than one old path to be tossed out because new_path dominates
	 * it.
	 */
	foreach(p1, parent_rel->pathlist)
	{
		Path	   *old_path = (Path *) lfirst(p1);
		bool		remove_old = false; /* unless new proves superior */
		PathCostComparison costcmp;
		PathKeysComparison keyscmp;
		BMS_Comparison outercmp;

		if (IsYugaByteEnabled() && yb_enable_planner_trace && parent_rel->ybRoot != NULL)
		{
			char		msgBuf[30];

			sprintf(msgBuf, "(UID %u) ", ybGetNextUid(parent_rel->ybRoot->glob));

			ereport(DEBUG1,
					(errmsg("\n%s add_path NODE %u add_path NODE %u\n", msgBuf, old_path->ybUniqueId,
							new_path->ybUniqueId)));
			ybTracePath(parent_rel->ybRoot, old_path, "old path");
			ybTracePath(parent_rel->ybRoot, new_path, "new path");
		}

		/*
		 * Do a fuzzy cost comparison with standard fuzziness limit.
		 */
		costcmp = compare_path_costs_fuzzily(new_path, old_path,
											 STD_FUZZ_FACTOR);

		if (IsYugaByteEnabled() && yb_enable_planner_trace && parent_rel->ybRoot != NULL)
		{
			char		msgBuf[30];

			sprintf(msgBuf, "(UID %u) ", ybGetNextUid(parent_rel->ybRoot->glob));

			char	   *cmpValue;

			switch (costcmp)
			{
				case COSTS_EQUAL:
					cmpValue = "costs equal";
					break;
				case COSTS_BETTER1:
					cmpValue = "new path cheaper";
					break;
				case COSTS_BETTER2:
					cmpValue = "old path cheaper";
					break;
				case COSTS_DIFFERENT:
					cmpValue = "costs different";
					break;
				default:
					cmpValue = NULL;
					Assert(false);
					break;
			}

			ereport(DEBUG1, (errmsg("\n%s compare_path_costs_fuzzily : %s\n", msgBuf, cmpValue)));
		}

		/*
		 * If the two paths compare differently for startup and total cost,
		 * then we want to keep both, and we can skip comparing pathkeys and
		 * required_outer rels.  If they compare the same, proceed with the
		 * other comparisons.  Row count is checked last.  (We make the tests
		 * in this order because the cost comparison is most likely to turn
		 * out "different", and the pathkeys comparison next most likely.  As
		 * explained above, row count very seldom makes a difference, so even
		 * though it's cheap to compare there's not much point in checking it
		 * earlier.)
		 */
		if (costcmp != COSTS_DIFFERENT)
		{
			/* Similarly check to see if either dominates on pathkeys */
			List	   *old_path_pathkeys;

			old_path_pathkeys = old_path->param_info ? NIL : old_path->pathkeys;
			keyscmp = compare_pathkeys(new_path_pathkeys,
									   old_path_pathkeys);

			/*
			 * YB: compare_path_costs_fuzzily() ranks paths by
			 * yb_compare_hint_rank() first, so at a join rel the only way the
			 * lower-ranked path survives here is a better sort order
			 * (COSTS_BETTER1 with PATHKEYS_BETTER2 keeps both).  Treat the
			 * orderings as equal in that case: a plan built on that path
			 * breaks the hints whatever it saves in sorting.
			 */
			if (IS_JOIN_REL(parent_rel) &&
				yb_compare_hint_rank(new_path, old_path) != 0)
				keyscmp = PATHKEYS_EQUAL;

			/*
			 * YB: If one is batched and the other isn't we consider
			 * the two parameterizations to be different.
			 */
			bool		yb_does_new_path_req_batch = YB_PATH_NEEDS_BATCHED_RELS(new_path);

			bool		yb_does_old_path_req_batch = YB_PATH_NEEDS_BATCHED_RELS(old_path);
			bool		yb_has_diff_req_batch = (yb_does_new_path_req_batch !=
												 yb_does_old_path_req_batch);

			/*
			 * YB: Force batch-requiring plans to not be pruned early. Without
			 * this protection, they'd be pruned undesirably early as these
			 * batched paths will output more rows than their unbatched
			 * equivalents.
			 */
			bool		yb_keep_all_batched_plans;

			yb_keep_all_batched_plans = (yb_has_diff_req_batch &&
										 (yb_enable_base_scans_cost_model ||
										  yb_legacy_bnl_cost));

			if (yb_prefer_bnl &&
				IsA(old_path, NestPath) && IsA(new_path, NestPath))
			{
				/*
				 * YB: If yb_prefer_bnl is on and we are comparing a classic NL
				 * with its BNL equivalent, prefer the BNL and remove the NL.
				 * Assuming that if the costs are exactly equal, the two joins are
				 * NL/BNL equivalents of each other.
				 * 3fc44600e789aaad69df0d83a9d503c693d408d2 made sure that BNL/NL
				 * equivalents have the exact same cost if
				 * the CBO (yb_enable_base_scans_cost_model) is off.
				 * TODO: Remove this entire branch once CBO is GA and let BNL's
				 * naturally overcome NL's.
				 */
				bool		yb_old_is_bnl = yb_is_nestloop_batched((NestPath *) old_path);
				bool		yb_new_is_bnl = yb_is_nestloop_batched((NestPath *) new_path);

				Relids		yb_old_outer_rels = ((NestPath *) old_path)->jpath.outerjoinpath->parent->relids;
				Relids		yb_new_outer_rels = ((NestPath *) new_path)->jpath.outerjoinpath->parent->relids;
				bool		is_different_nl_batchedness = (yb_old_is_bnl !=
														   yb_new_is_bnl);

				if (yb_prefer_bnl && is_different_nl_batchedness &&
					bms_equal(yb_old_outer_rels, yb_new_outer_rels) &&
					compare_path_costs_fuzzily(new_path,
											   old_path,
											   1.0000000001) == COSTS_EQUAL)
				{
					if (yb_old_is_bnl)
						accept_new = false; /* Reject new classic NL. */
					else
						remove_old = true;	/* Forget old classic NL. */
					break;
				}
			}

			if (keyscmp != PATHKEYS_DIFFERENT)
			{
				switch (costcmp)
				{
					case COSTS_EQUAL:
						outercmp = bms_subset_compare(PATH_REQ_OUTER(new_path),
													  PATH_REQ_OUTER(old_path));
						if (yb_keep_all_batched_plans)
						{
							outercmp = BMS_DIFFERENT;
							if (!yb_does_new_path_req_batch)
								insert_at = foreach_current_index(p1) + 1;
						}

						if (keyscmp == PATHKEYS_BETTER1)
						{
							if ((outercmp == BMS_EQUAL ||
								 outercmp == BMS_SUBSET1) &&
								new_path->rows <= old_path->rows &&
								new_path->parallel_safe >= old_path->parallel_safe)
								remove_old = true;	/* new dominates old */
						}
						else if (keyscmp == PATHKEYS_BETTER2)
						{
							if ((outercmp == BMS_EQUAL ||
								 outercmp == BMS_SUBSET2) &&
								new_path->rows >= old_path->rows &&
								new_path->parallel_safe <= old_path->parallel_safe)
								accept_new = false; /* old dominates new */
						}
						else	/* keyscmp == PATHKEYS_EQUAL */
						{
							if (outercmp == BMS_EQUAL)
							{
								/*
								 * Same pathkeys and outer rels, and fuzzily
								 * the same cost, so keep just one; to decide
								 * which, first check parallel-safety, then
								 * rows, then do a fuzzy cost comparison with
								 * very small fuzz limit.  (We used to do an
								 * exact cost comparison, but that results in
								 * annoying platform-specific plan variations
								 * due to roundoff in the cost estimates.)	If
								 * things are still tied, arbitrarily keep
								 * only the old path.  Notice that we will
								 * keep only the old path even if the
								 * less-fuzzy comparison decides the startup
								 * and total costs compare differently.
								 */
								if (new_path->parallel_safe >
									old_path->parallel_safe)
									remove_old = true;	/* new dominates old */
								else if (new_path->parallel_safe <
										 old_path->parallel_safe)
									accept_new = false; /* old dominates new */
								else if (new_path->rows < old_path->rows)
									remove_old = true;	/* new dominates old */
								else if (new_path->rows > old_path->rows)
									accept_new = false; /* old dominates new */
								else if (compare_path_costs_fuzzily(new_path,
																	old_path,
																	1.0000000001) ==
										 COSTS_EQUAL &&
										 yb_has_diff_req_batch)
								{
									/*
									 * YB: Keep both but put the batched path higher up
									 * in the queue.
									 */
									accept_new = true;
									if (yb_does_new_path_req_batch)
										insert_at = 0;
									else
										insert_at = foreach_current_index(p1) + 1;
								}
								else if (compare_path_costs_fuzzily(new_path,
																	old_path,
																	1.0000000001) == COSTS_BETTER1)
									remove_old = true;	/* new dominates old */
								else
									accept_new = false; /* old equals or
														 * dominates new */
							}
							else if (outercmp == BMS_SUBSET1 &&
									 new_path->rows <= old_path->rows &&
									 new_path->parallel_safe >= old_path->parallel_safe)
								remove_old = true;	/* new dominates old */
							else if (outercmp == BMS_SUBSET2 &&
									 new_path->rows >= old_path->rows &&
									 new_path->parallel_safe <= old_path->parallel_safe)
								accept_new = false; /* old dominates new */
							/* else different parameterizations, keep both */
						}
						break;
					case COSTS_BETTER1:
						if (keyscmp != PATHKEYS_BETTER2)
						{
							outercmp = bms_subset_compare(PATH_REQ_OUTER(new_path),
														  PATH_REQ_OUTER(old_path));

							if (yb_keep_all_batched_plans)
							{
								outercmp = BMS_DIFFERENT;
								if (!yb_does_new_path_req_batch)
									insert_at = foreach_current_index(p1) + 1;
							}

							if ((outercmp == BMS_EQUAL ||
								 outercmp == BMS_SUBSET1) &&
								new_path->rows <= old_path->rows &&
								new_path->parallel_safe >= old_path->parallel_safe)
								remove_old = true;	/* new dominates old */
						}
						break;
					case COSTS_BETTER2:
						if (keyscmp != PATHKEYS_BETTER1)
						{
							outercmp = bms_subset_compare(PATH_REQ_OUTER(new_path),
														  PATH_REQ_OUTER(old_path));

							if (yb_keep_all_batched_plans)
							{
								outercmp = BMS_DIFFERENT;
								if (!yb_does_new_path_req_batch)
									insert_at = foreach_current_index(p1) + 1;
							}

							if ((outercmp == BMS_EQUAL ||
								 outercmp == BMS_SUBSET2) &&
								new_path->rows >= old_path->rows &&
								new_path->parallel_safe <= old_path->parallel_safe)
								accept_new = false; /* old dominates new */
						}
						break;
					case COSTS_DIFFERENT:

						/*
						 * can't get here, but keep this case to keep compiler
						 * quiet
						 */
						break;
				}
			}
		}

		if (remove_old &&
			IsYugaByteEnabled() &&
			yb_test_force_parallel != YB_FORCE_PARALLEL_OFF &&
			old_path->param_info == NULL &&
			!yb_path_contains_gather(new_path) &&
			yb_path_contains_gather(old_path))
			remove_old = false;

		/*
		 * Remove current element from pathlist if dominated by new.
		 */
		if (remove_old)
		{
			parent_rel->pathlist = foreach_delete_current(parent_rel->pathlist,
														  p1);
			if (parent_rel->yb_forced_gather_path == old_path)
				parent_rel->yb_forced_gather_path = NULL;

			/*
			 * Delete the data pointed-to by the deleted cell, if possible
			 */
			/*
			 * YB: UniquePath is also generated by build_index_paths and must
			 * be preserved.
			 */
			if (!IsA(old_path, IndexPath) && !IsA(old_path, UniquePath))
				pfree(old_path);
		}
		else
		{
			bool		ybNewPathCostsMore = false;

			if (yb_compare_hint_rank(new_path, old_path) > 0)
			{
				ybNewPathCostsMore = true;
			}
			else if (new_path->disabled_nodes > old_path->disabled_nodes ||
					 (new_path->disabled_nodes == old_path->disabled_nodes &&
					  new_path->total_cost >= old_path->total_cost))
			{
				ybNewPathCostsMore = true;
			}

			if (ybNewPathCostsMore)
			{
				/*
				 * new belongs after this old path if it has more disabled
				 * nodes, fewer hint priority, or (with equal disabled nodes)
				 * a greater total cost.
				 */
				insert_at = foreach_current_index(p1) + 1;
			}
		}

		/*
		 * If we found an old path that dominates new_path, we can quit
		 * scanning the pathlist; we will not add new_path, and we assume
		 * new_path cannot dominate any other elements of the pathlist.
		 */
		if (!accept_new)
			break;
	}

	/*
	 * YB: Force-keep unparameterized paths containing Gather/GatherMerge, and
	 * record the path to promote in set_cheapest() via yb_forced_gather_path.
	 * Paths whose subtree contains a Parallel Hash Join are preferred over
	 * Gather-only paths so the shared-hash variant can be exercised.
	 */
	if (IsYugaByteEnabled() &&
		yb_test_force_parallel != YB_FORCE_PARALLEL_OFF &&
		new_path->param_info == NULL &&
		yb_path_contains_gather(new_path))
	{
		bool		new_has_phash = yb_path_contains_parallel_hash(new_path);
		bool		old_has_phash = (parent_rel->yb_forced_gather_path != NULL &&
									 yb_path_contains_parallel_hash(parent_rel->yb_forced_gather_path));

		accept_new = true;

		if (parent_rel->yb_forced_gather_path == NULL ||
			(new_has_phash && !old_has_phash) ||
			(new_has_phash == old_has_phash &&
			 compare_path_costs(new_path,
								parent_rel->yb_forced_gather_path,
								TOTAL_COST) < 0))
			parent_rel->yb_forced_gather_path = new_path;
	}

	if (accept_new)
	{
		/* Accept the new path: insert it at proper place in pathlist */
		parent_rel->pathlist =
			list_insert_nth(parent_rel->pathlist, insert_at, new_path);
	}
	else
	{
		/*
		 * Reject and recycle the new path
		 * YB: UniquePath is also generated by build_index_paths and must
		 * be preserved.
		 */
		if (!IsA(new_path, IndexPath) && !IsA(new_path, UniquePath))
			pfree(new_path);
	}
}

/*
 * add_path_precheck
 *	  Check whether a proposed new path could possibly get accepted.
 *	  We assume we know the path's pathkeys and parameterization accurately,
 *	  and have lower bounds for its costs.
 *
 * Note that we do not know the path's rowcount, since getting an estimate for
 * that is too expensive to do before prechecking.  We assume here that paths
 * of a superset parameterization will generate fewer rows; if that holds,
 * then paths with different parameterizations cannot dominate each other
 * and so we can simply ignore existing paths of another parameterization.
 * (In the infrequent cases where that rule of thumb fails, add_path will
 * get rid of the inferior path.)
 *
 * At the time this is called, we haven't actually built a Path structure,
 * so the required information has to be passed piecemeal.
 */
bool
add_path_precheck(RelOptInfo *parent_rel, int disabled_nodes,
				  Cost startup_cost, Cost total_cost,
				  List *pathkeys, Relids required_outer,
				  bool yb_needs_batched_rels)
{
	List	   *new_path_pathkeys;
	bool		consider_startup;
	ListCell   *p1;

	/* Pretend parameterized paths have no pathkeys, per add_path policy */
	new_path_pathkeys = required_outer ? NIL : pathkeys;

	/* Decide whether new path's startup cost is interesting */
	consider_startup = required_outer ? parent_rel->consider_param_startup : parent_rel->consider_startup;

	foreach(p1, parent_rel->pathlist)
	{
		Path	   *old_path = (Path *) lfirst(p1);
		PathKeysComparison keyscmp;

		/*
		 * Since the pathlist is sorted by disabled_nodes and then by
		 * total_cost, we can stop looking once we reach a path with more
		 * disabled nodes, or the same number of disabled nodes plus a
		 * total_cost larger than the new path's.
		 */
		if (unlikely(old_path->disabled_nodes != disabled_nodes))
		{
			if (disabled_nodes < old_path->disabled_nodes)
				break;
		}
		else if (total_cost <= old_path->total_cost * STD_FUZZ_FACTOR)
			break;

		/*
		 * YB: As in add_path, a path that needs batched rels and one that does
		 * not cannot dominate each other: the cost of a batched path covers a
		 * batch of outer rows, the cost of the other one outer row.
		 */
		if ((yb_enable_base_scans_cost_model || yb_legacy_bnl_cost) &&
			yb_needs_batched_rels != YB_PATH_NEEDS_BATCHED_RELS(old_path))
			continue;

		/*
		 * We are looking for an old_path with the same parameterization (and
		 * by assumption the same rowcount) that dominates the new path on
		 * pathkeys as well as both cost metrics.  If we find one, we can
		 * reject the new path.
		 *
		 * Cost comparisons here should match compare_path_costs_fuzzily.
		 */
		/* new path can win on startup cost only if consider_startup */
		if (startup_cost > old_path->startup_cost * STD_FUZZ_FACTOR ||
			!consider_startup)
		{
			/* new path loses on cost, so check pathkeys... */
			List	   *old_path_pathkeys;

			old_path_pathkeys = old_path->param_info ? NIL : old_path->pathkeys;
			keyscmp = compare_pathkeys(new_path_pathkeys,
									   old_path_pathkeys);
			if (keyscmp == PATHKEYS_EQUAL ||
				keyscmp == PATHKEYS_BETTER2)
			{
				/* new path does not win on pathkeys... */
				if (bms_equal(required_outer, PATH_REQ_OUTER(old_path)))
				{
					/* Found an old path that dominates the new one */
					return false;
				}
			}
		}
	}

	return true;
}

/*
 * add_partial_path
 *	  Like add_path, our goal here is to consider whether a path is worthy
 *	  of being kept around, but the considerations here are a bit different.
 *	  A partial path is one which can be executed in any number of workers in
 *	  parallel such that each worker will generate a subset of the path's
 *	  overall result.
 *
 *	  As in add_path, the partial_pathlist is kept sorted first by smallest
 *    number of disabled nodes and then by lowest total cost. This is depended
 *    on by multiple places, which just take the front entry as the cheapest
 *    path without searching.
 *
 *	  We don't generate parameterized partial paths for several reasons.  Most
 *	  importantly, they're not safe to execute, because there's nothing to
 *	  make sure that a parallel scan within the parameterized portion of the
 *	  plan is running with the same value in every worker at the same time.
 *	  Fortunately, it seems unlikely to be worthwhile anyway, because having
 *	  each worker scan the entire outer relation and a subset of the inner
 *	  relation will generally be a terrible plan.  The inner (parameterized)
 *	  side of the plan will be small anyway.  There could be rare cases where
 *	  this wins big - e.g. if join order constraints put a 1-row relation on
 *	  the outer side of the topmost join with a parameterized plan on the inner
 *	  side - but we'll have to be content not to handle such cases until
 *	  somebody builds an executor infrastructure that can cope with them.
 *
 *	  Because we don't consider parameterized paths here, we also don't
 *	  need to consider the row counts as a measure of quality: every path will
 *	  produce the same number of rows.  However, we do need to consider the
 *	  startup costs: this partial path could be used beneath a Limit node,
 *	  so a fast-start plan could be correct.
 *
 *	  As with add_path, we pfree paths that are found to be dominated by
 *	  another partial path; this requires that there be no other references to
 *	  such paths yet.  Hence, GatherPaths must not be created for a rel until
 *	  we're done creating all partial paths for it.  Unlike add_path, we don't
 *	  take an exception for IndexPaths as partial index paths won't be
 *	  referenced by partial BitmapHeapPaths.
 */
void
add_partial_path(RelOptInfo *parent_rel, Path *new_path)
{
	bool		accept_new = true;	/* unless we find a superior old path */
	int			insert_at = 0;	/* where to insert new item */
	ListCell   *p1;

	/* Check for query cancel. */
	CHECK_FOR_INTERRUPTS();

	/* Path to be added must be parallel safe. */
	Assert(new_path->parallel_safe);

	/* Relation should be OK for parallelism, too. */
	Assert(parent_rel->consider_parallel);

	/*
	 * As in add_path, throw out any paths which are dominated by the new
	 * path, but throw out the new path if some existing path dominates it.
	 */
	foreach(p1, parent_rel->partial_pathlist)
	{
		Path	   *old_path = (Path *) lfirst(p1);
		bool		remove_old = false; /* unless new proves superior */
		PathKeysComparison keyscmp;

		/* Compare pathkeys. */
		keyscmp = compare_pathkeys(new_path->pathkeys, old_path->pathkeys);

		if (IsYugaByteEnabled() && yb_enable_planner_trace && parent_rel->ybRoot != NULL)
		{
			char		msgBuf[30];

			sprintf(msgBuf, "(UID %u) ", ybGetNextUid(parent_rel->ybRoot->glob));

			ereport(DEBUG1,
					(errmsg("\n%s add_partial_path NODE %u add_partial_path NODE %u\n", msgBuf, old_path->ybUniqueId,
							new_path->ybUniqueId)));
			ybTracePath(parent_rel->ybRoot, old_path, "old path");
			ybTracePath(parent_rel->ybRoot, new_path, "new path");
		}

		/*
		 * Unless pathkeys are incompatible, see if one of the paths dominates
		 * the other (both in startup and total cost). It may happen that one
		 * path has lower startup cost, the other has lower total cost.
		 */
		if (keyscmp != PATHKEYS_DIFFERENT)
		{
			PathCostComparison costcmp;

			/*
			 * Do a fuzzy cost comparison with standard fuzziness limit.
			 */
			costcmp = compare_path_costs_fuzzily(new_path, old_path,
												 STD_FUZZ_FACTOR);
			if (costcmp == COSTS_BETTER1)
			{
				if (keyscmp != PATHKEYS_BETTER2)
					remove_old = true;
			}
			else if (costcmp == COSTS_BETTER2)
			{
				if (keyscmp != PATHKEYS_BETTER1)
					accept_new = false;
			}
			else if (costcmp == COSTS_EQUAL)
			{
				if (keyscmp == PATHKEYS_BETTER1)
					remove_old = true;
				else if (keyscmp == PATHKEYS_BETTER2)
					accept_new = false;
				else if (compare_path_costs_fuzzily(new_path, old_path,
													1.0000000001) == COSTS_BETTER1)
					remove_old = true;
				else
					accept_new = false;
			}
		}

		/*
		 * YB: Force-keep Parallel Hash Join partial paths so
		 * generate_gather_paths() can surface a Gather over them.  Protect
		 * them from cost-dominance eviction (remove_old) and from being
		 * rejected on cost (accept_new = false).
		 */
		if (IsYugaByteEnabled() &&
			yb_test_force_parallel != YB_FORCE_PARALLEL_OFF)
		{
			if (IsA(old_path, HashPath) && old_path->parallel_aware)
				remove_old = false;
			if (IsA(new_path, HashPath) && new_path->parallel_aware)
				accept_new = true;
		}

		/*
		 * Remove current element from partial_pathlist if dominated by new.
		 */
		if (remove_old)
		{
			parent_rel->partial_pathlist =
				foreach_delete_current(parent_rel->partial_pathlist, p1);
			pfree(old_path);
		}
		else
		{
			/*
			 * new belongs after this old path if it has more disabled nodes
			 * or if it has the same number of nodes but a greater total cost
			 */
			if (new_path->disabled_nodes > old_path->disabled_nodes ||
				(new_path->disabled_nodes == old_path->disabled_nodes &&
				 new_path->total_cost >= old_path->total_cost))
				insert_at = foreach_current_index(p1) + 1;
		}

		/*
		 * If we found an old path that dominates new_path, we can quit
		 * scanning the partial_pathlist; we will not add new_path, and we
		 * assume new_path cannot dominate any later path.
		 */
		if (!accept_new)
			break;
	}

	if (accept_new)
	{
		/* Accept the new path: insert it at proper place */
		parent_rel->partial_pathlist =
			list_insert_nth(parent_rel->partial_pathlist, insert_at, new_path);
	}
	else
	{
		/* Reject and recycle the new path */
		pfree(new_path);
	}
}

/*
 * add_partial_path_precheck
 *	  Check whether a proposed new partial path could possibly get accepted.
 *
 * Unlike add_path_precheck, we can ignore parameterization, since it doesn't
 * matter for partial paths (see add_partial_path).  But we do want to make
 * sure we don't add a partial path if there's already a complete path that
 * dominates it, since in that case the proposed path is surely a loser.
 */
bool
add_partial_path_precheck(RelOptInfo *parent_rel, int disabled_nodes,
						  Cost startup_cost, Cost total_cost, List *pathkeys)
{
	bool		consider_startup = parent_rel->consider_startup;
	ListCell   *p1;

	/*
	 * Our goal here is twofold.  First, we want to find out whether this path
	 * is clearly inferior to some existing partial path.  If so, we want to
	 * reject it immediately.  Second, we want to find out whether this path
	 * is clearly superior to some existing partial path -- at least, modulo
	 * final cost computations.  If so, we definitely want to consider it.
	 *
	 * Unlike add_path(), we never try to exit this loop early. This is
	 * because we expect partial_pathlist to be very short, and getting a
	 * definitive answer at this stage avoids the need to call
	 * add_path_precheck.
	 */
	foreach(p1, parent_rel->partial_pathlist)
	{
		Path	   *old_path = (Path *) lfirst(p1);
		PathCostComparison costcmp;
		PathKeysComparison keyscmp;

		/*
		 * First, compare costs and disabled nodes. This logic should be
		 * identical to compare_path_costs_fuzzily, except that one of the
		 * paths hasn't been created yet, and the fuzz factor is always
		 * STD_FUZZ_FACTOR.
		 */
		if (unlikely(old_path->disabled_nodes != disabled_nodes))
		{
			if (disabled_nodes < old_path->disabled_nodes)
				costcmp = COSTS_BETTER1;
			else
				costcmp = COSTS_BETTER2;
		}
		else if (total_cost > old_path->total_cost * STD_FUZZ_FACTOR)
		{
			if (consider_startup &&
				old_path->startup_cost > startup_cost * STD_FUZZ_FACTOR)
				costcmp = COSTS_DIFFERENT;
			else
				costcmp = COSTS_BETTER2;
		}
		else if (old_path->total_cost > total_cost * STD_FUZZ_FACTOR)
		{
			if (consider_startup &&
				startup_cost > old_path->startup_cost * STD_FUZZ_FACTOR)
				costcmp = COSTS_DIFFERENT;
			else
				costcmp = COSTS_BETTER1;
		}
		else if (startup_cost > old_path->startup_cost * STD_FUZZ_FACTOR)
			costcmp = COSTS_BETTER2;
		else if (old_path->startup_cost > startup_cost * STD_FUZZ_FACTOR)
			costcmp = COSTS_BETTER1;
		else
			costcmp = COSTS_EQUAL;

		/*
		 * If one path wins on startup cost and the other on total cost, we
		 * can't say for sure which is better.
		 */
		if (costcmp == COSTS_DIFFERENT)
			continue;

		/*
		 * If the two paths have different pathkeys, we can't say for sure
		 * which is better.
		 */
		keyscmp = compare_pathkeys(pathkeys, old_path->pathkeys);
		if (keyscmp == PATHKEYS_DIFFERENT)
			continue;

		/*
		 * If the existing path is cheaper and the pathkeys are equal or
		 * worse, the new path is not interesting.
		 */
		if (costcmp == COSTS_BETTER2 && keyscmp != PATHKEYS_BETTER1)
			return false;

		/*
		 * If the new path is cheaper and the pathkeys are equal or better, it
		 * is definitely interesting.
		 */
		if (costcmp == COSTS_BETTER1 && keyscmp != PATHKEYS_BETTER2)
			return true;
	}

	/*
	 * This path is neither clearly inferior to an existing partial path nor
	 * clearly good enough that it might replace one.  Compare it to
	 * non-parallel plans.  If it loses even before accounting for the cost of
	 * the Gather node, we should definitely reject it.
	 */
	if (!add_path_precheck(parent_rel, disabled_nodes, startup_cost,
						   total_cost, pathkeys, NULL,
						   false /* yb_needs_batched_rels */ ))
		return false;

	return true;
}

/*
 * Propagate YugabyteDB fields between a parent and a single child.
 *
 * Path data generally flows upward, from children to parents. Therefore this
 * function is expected to simply copy information from children to parents for
 * future fields.
 */
static void
yb_propagate_fields(YbPathInfo *parent_fields, YbPathInfo *child_fields)
{
	if (!IsYugaByteEnabled())
		return;

	parent_fields->yb_uniqkeys = list_copy(child_fields->yb_uniqkeys);
}

/*
 * Propagate YugabyteDB fields between a parent and two children.
 * See comment for yb_propagate_fields.
 */
static void
yb_propagate_fields2(YbPathInfo *parent_fields, YbPathInfo *child1_fields,
					 YbPathInfo *child2_fields)
{
	if (!IsYugaByteEnabled())
		return;

	/*
	 * Compute uniqkeys for the parent only when uniqkeys are available on both
	 * the children. We do this because uniqkeys = NIL does not mean that the
	 * path has no uniqkeys. For example, consider a plain sequential scan such
	 * as that from 'SELECT * FROM t'. The path has no uniqkeys, but it is
	 * still distinct on its primary key. In other words, uniqkeys = NIL is a
	 * proxy for uniqkeys being indeterminate and we should avoid setting
	 * uniqkeys in such a case.
	 */
	if (child1_fields->yb_uniqkeys && child2_fields->yb_uniqkeys)
		parent_fields->yb_uniqkeys =
			list_concat(list_copy(child1_fields->yb_uniqkeys),
						list_copy(child2_fields->yb_uniqkeys));
}

/*
 * Propagate YugabyteDB fields between a parent and a list of children.
 * See comment for yb_propagate_fields.
 */
static void
yb_propagate_fields_list(YbPathInfo *parent_fields, List *child_paths)
{
	if (!IsYugaByteEnabled())
		return;

	/*
	 * TODO: Leaving this for a future change since computing uniqkeys optimally
	 * is involved. For example, we can set the parent's uniqkeys to those of
	 * the children. However, we need to ensure that there are no duplicate
	 * values across the child pathnodes before we can do that.
	 */
	parent_fields->yb_uniqkeys = NIL;
}

/*
 * Propagate YugabyteDB fields between a parent and a list of MinMaxAggregate
 * children.
 * See comment for yb_propagate_fields.
 */
static void
yb_propagate_mmagg_fields(YbPathInfo *parent_fields, List *mmaggregates)
{
	if (!IsYugaByteEnabled())
		return;
}

bool
yb_path_contains_gather(Path *path)
{
	if (path == NULL)
		return false;

	switch (nodeTag(path))
	{
		case T_GatherPath:
		case T_GatherMergePath:
			return true;
		case T_AggPath:
			return yb_path_contains_gather(((AggPath *) path)->subpath);
		case T_GroupPath:
			return yb_path_contains_gather(((GroupPath *) path)->subpath);
		case T_IncrementalSortPath:
			return yb_path_contains_gather(((IncrementalSortPath *) path)->spath.subpath);
		case T_HashPath:
		case T_MergePath:
		case T_NestPath:
			return yb_path_contains_gather(((JoinPath *) path)->outerjoinpath) ||
				yb_path_contains_gather(((JoinPath *) path)->innerjoinpath);
		case T_LimitPath:
			return yb_path_contains_gather(((LimitPath *) path)->subpath);
		case T_MaterialPath:
			return yb_path_contains_gather(((MaterialPath *) path)->subpath);
		case T_ProjectSetPath:
			return yb_path_contains_gather(((ProjectSetPath *) path)->subpath);
		case T_ProjectionPath:
			return yb_path_contains_gather(((ProjectionPath *) path)->subpath);
		case T_SortPath:
			return yb_path_contains_gather(((SortPath *) path)->subpath);
		case T_SubqueryScanPath:
			return yb_path_contains_gather(((SubqueryScanPath *) path)->subpath);
		case T_UniquePath:
			return yb_path_contains_gather(((UniquePath *) path)->subpath);
		default:
			return false;
	}
}

/*
 * yb_path_contains_parallel_hash
 *	  Return true if the path tree contains a Parallel Hash Join (a HashPath
 *	  whose join is parallel_aware, i.e. built with parallel_hash = true to
 *	  use a shared hash table).
 */
bool
yb_path_contains_parallel_hash(Path *path)
{
	if (path == NULL)
		return false;

	if (IsA(path, HashPath) && path->parallel_aware)
		return true;

	switch (nodeTag(path))
	{
		case T_GatherPath:
			return yb_path_contains_parallel_hash(((GatherPath *) path)->subpath);
		case T_GatherMergePath:
			return yb_path_contains_parallel_hash(((GatherMergePath *) path)->subpath);
		case T_AggPath:
			return yb_path_contains_parallel_hash(((AggPath *) path)->subpath);
		case T_GroupPath:
			return yb_path_contains_parallel_hash(((GroupPath *) path)->subpath);
		case T_IncrementalSortPath:
			return yb_path_contains_parallel_hash(((IncrementalSortPath *) path)->spath.subpath);
		case T_HashPath:
		case T_MergePath:
		case T_NestPath:
			return yb_path_contains_parallel_hash(((JoinPath *) path)->outerjoinpath) ||
				yb_path_contains_parallel_hash(((JoinPath *) path)->innerjoinpath);
		case T_LimitPath:
			return yb_path_contains_parallel_hash(((LimitPath *) path)->subpath);
		case T_MaterialPath:
			return yb_path_contains_parallel_hash(((MaterialPath *) path)->subpath);
		case T_ProjectSetPath:
			return yb_path_contains_parallel_hash(((ProjectSetPath *) path)->subpath);
		case T_ProjectionPath:
			return yb_path_contains_parallel_hash(((ProjectionPath *) path)->subpath);
		case T_SortPath:
			return yb_path_contains_parallel_hash(((SortPath *) path)->subpath);
		case T_SubqueryScanPath:
			return yb_path_contains_parallel_hash(((SubqueryScanPath *) path)->subpath);
		case T_UniquePath:
			return yb_path_contains_parallel_hash(((UniquePath *) path)->subpath);
		default:
			return false;
	}
}

/*****************************************************************************
 *		PATH NODE CREATION ROUTINES
 *****************************************************************************/

/*
 * create_seqscan_path
 *	  Creates a path corresponding to a sequential scan, returning the
 *	  pathnode.
 */
Path *
create_seqscan_path(PlannerInfo *root, RelOptInfo *rel,
					Relids required_outer, int parallel_workers)
{
	Path	   *pathnode = makeNode(Path);

	pathnode->pathtype = T_SeqScan;
	pathnode->parent = rel;
	yb_assign_unique_path_node_id(root, pathnode);
	pathnode->pathtarget = rel->reltarget;
	pathnode->param_info = get_baserel_parampathinfo(root, rel,
													 required_outer);
	pathnode->parallel_aware = (parallel_workers > 0);
	pathnode->parallel_safe = rel->consider_parallel;
	pathnode->parallel_workers = parallel_workers;
	pathnode->pathkeys = NIL;	/* seqscan has unordered result */

	/*
	 * The ybcCostEstimate is used to cost a ForeignScan node on YB table,
	 * so use it here too, to get consistent results.
	 */
	if (rel->is_yb_relation)
	{
		if (yb_enable_base_scans_cost_model)
		{
			yb_cost_seqscan(pathnode, root, rel, pathnode->param_info);
		}
		else
		{
			ybcCostEstimate(rel, YBC_FULL_SCAN_SELECTIVITY,
							false,	/* is_backward_scan */
							true,	/* is_seq_scan */
							false,	/* is_uncovered_idx_scan */
							&pathnode->startup_cost,
							&pathnode->total_cost,
							rel->reltablespace);
			pathnode->rows = rel->rows;

			uint64		enable_mask = PGS_SEQSCAN |
				(parallel_workers > 0 ? 0 : PGS_CONSIDER_NONPARTIAL);

			pathnode->disabled_nodes =
				(rel->pgs_mask & enable_mask) == enable_mask ? 0 : 1;
		}
	}
	else
		cost_seqscan(pathnode, root, rel, pathnode->param_info);

	return pathnode;
}

/*
 * create_samplescan_path
 *	  Creates a path node for a sampled table scan.
 */
Path *
create_samplescan_path(PlannerInfo *root, RelOptInfo *rel, Relids required_outer)
{
	Path	   *pathnode = makeNode(Path);

	pathnode->pathtype = T_SampleScan;
	pathnode->parent = rel;
	yb_assign_unique_path_node_id(root, pathnode);
	pathnode->pathtarget = rel->reltarget;
	pathnode->param_info = get_baserel_parampathinfo(root, rel,
													 required_outer);
	pathnode->parallel_aware = false;
	pathnode->parallel_safe = rel->consider_parallel;
	pathnode->parallel_workers = 0;
	pathnode->pathkeys = NIL;	/* samplescan has unordered result */

	cost_samplescan(pathnode, root, rel, pathnode->param_info);

	return pathnode;
}

/*
 * create_index_path
 *	  Creates a path node for an index scan.
 *
 * 'index' is a usable index.
 * 'indexclauses' is a list of IndexClause nodes representing clauses
 *			to be enforced as qual conditions in the scan.
 * 'yb_bitmap_idx_pushdowns' is a set of pushable clauses for a bitmap index scan.
 *    These are extracted during bitmap planning and allow pushdowns that are
 *    not possible to determine at a later stage.
 * 'indexorderbys' is a list of bare expressions (no RestrictInfos)
 *			to be used as index ordering operators in the scan.
 * 'indexorderbycols' is an integer list of index column numbers (zero based)
 *			the ordering operators can be used with.
 * 'pathkeys' describes the ordering of the path.
 * 'indexscandir' is either ForwardScanDirection or BackwardScanDirection.
 * 'indexonly' is true if an index-only scan is wanted.
 * 'required_outer' is the set of outer relids for a parameterized path.
 * 'loop_count' is the number of repetitions of the indexscan to factor into
 *		estimates of caching behavior.
 * 'partial_path' is true if constructing a parallel index scan path.
 *
 * Returns the new path node.
 */
IndexPath *
create_index_path(PlannerInfo *root,
				  IndexOptInfo *index,
				  List *indexclauses,
				  List *yb_bitmap_idx_pushdowns,
				  List *indexorderbys,
				  List *indexorderbycols,
				  List *pathkeys,
				  ScanDirection indexscandir,
				  bool indexonly,
				  Relids required_outer,
				  double loop_count,
				  bool partial_path,
				  YbMergeScanInfo *yb_merge_scan_info)
{
	IndexPath  *pathnode = makeNode(IndexPath);
	RelOptInfo *rel = index->rel;

	pathnode->path.pathtype = indexonly ? T_IndexOnlyScan : T_IndexScan;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = rel->reltarget;
	pathnode->path.param_info = get_baserel_parampathinfo(root, rel,
														  required_outer);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = 0;
	pathnode->path.pathkeys = pathkeys;

	pathnode->indexinfo = index;
	pathnode->indexclauses = indexclauses;
	pathnode->yb_bitmap_idx_pushdowns = yb_bitmap_idx_pushdowns;
	pathnode->indexorderbys = indexorderbys;
	pathnode->indexorderbycols = indexorderbycols;

	/*
	 * YB: NoMovementScanDirection means "row order does not matter".  For
	 * it, yb_scan_core.c does not call YBCPgSetForwardScan, and an unset
	 * direction lets pggate read tablets in parallel
	 * (CouldBeExecutedInParallel) and skip preserving ybctid order on
	 * secondary index scans.  Forward and Backward both forfeit those
	 * optimizations.
	 */
	pathnode->indexscandir = rel->is_yb_relation && pathkeys == NIL ?
		NoMovementScanDirection : indexscandir;

	pathnode->yb_index_path_info.merge_scan_info = yb_merge_scan_info;

	if (IsYugaByteEnabled() &&
		yb_enable_base_scans_cost_model &&
		index->relam == LSM_AM_OID)
	{
		yb_cost_index(pathnode, root, loop_count, partial_path);
	}
	else
	{
		cost_index(pathnode, root, loop_count, partial_path);
	}


	/*
	 * cost_index will set disabled_nodes to 1 if this rel is not allowed to
	 * use index scans in general, but it doesn't have the IndexOptInfo to
	 * know whether this specific index has been disabled.
	 */
	if (index->disabled)
		/*
		 * YB: keep any larger count, such as ybgin's for unsupported scans.
		 * TODO(#39775): go back to upstream's assignment once ybgin creates
		 * only paths it can execute and adds nothing to the count.
		 */
		pathnode->path.disabled_nodes = Max(pathnode->path.disabled_nodes, 1);

	return pathnode;
}

/*
 * create_bitmap_heap_path
 *	  Creates a path node for a bitmap scan.
 *
 * 'bitmapqual' is a tree of IndexPath, BitmapAndPath, and BitmapOrPath nodes.
 * 'required_outer' is the set of outer relids for a parameterized path.
 * 'loop_count' is the number of repetitions of the indexscan to factor into
 *		estimates of caching behavior.
 *
 * loop_count should match the value used when creating the component
 * IndexPaths.
 */
BitmapHeapPath *
create_bitmap_heap_path(PlannerInfo *root,
						RelOptInfo *rel,
						Path *bitmapqual,
						Relids required_outer,
						double loop_count,
						int parallel_degree)
{
	BitmapHeapPath *pathnode = makeNode(BitmapHeapPath);

	pathnode->path.pathtype = T_BitmapHeapScan;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = rel->reltarget;
	pathnode->path.param_info = get_baserel_parampathinfo(root, rel,
														  required_outer);
	pathnode->path.parallel_aware = (parallel_degree > 0);
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = parallel_degree;
	pathnode->path.pathkeys = NIL;	/* always unordered */

	yb_propagate_fields(&pathnode->path.yb_path_info,
						&bitmapqual->yb_path_info);

	/*
	 * YB Bitmap Scan does not support distinct pushdown. Propagating yb_uniqkeys
	 * up from the bitmap qual would wrongly mark this path as already DISTINCT,
	 * causing the planner to drop the Unique/Agg node and emit duplicate rows.
	 */
	pathnode->path.yb_path_info.yb_uniqkeys = NIL;

	pathnode->bitmapqual = bitmapqual;

	cost_bitmap_heap_scan(&pathnode->path, root, rel,
						  pathnode->path.param_info,
						  bitmapqual, loop_count);

	return pathnode;
}

/*
 * create_yb_bitmap_table_path
 *	  Creates a path node for a YB bitmap scan.
 *
 * 'bitmapqual' is a tree of IndexPath, BitmapAndPath, and BitmapOrPath nodes.
 * 'required_outer' is the set of outer relids for a parameterized path.
 * 'loop_count' is the number of repetitions of the indexscan to factor into
 *		estimates of caching behavior.
 *
 * loop_count should match the value used when creating the component
 * IndexPaths.
 */
YbBitmapTablePath *
create_yb_bitmap_table_path(PlannerInfo *root,
							RelOptInfo *rel,
							Path *bitmapqual,
							Relids required_outer,
							double loop_count,
							int parallel_degree)
{
	YbBitmapTablePath *pathnode = makeNode(YbBitmapTablePath);

	pathnode->path.pathtype = T_YbBitmapTableScan;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = rel->reltarget;
	pathnode->path.param_info = get_baserel_parampathinfo(root, rel,
														  required_outer);
	pathnode->path.parallel_aware = parallel_degree > 0 ? true : false;
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = parallel_degree;
	pathnode->path.pathkeys = NIL;	/* always unordered */

	yb_propagate_fields(&pathnode->path.yb_path_info,
						&bitmapqual->yb_path_info);

	/*
	 * YB Bitmap Scan does not support distinct pushdown. Propagating yb_uniqkeys
	 * up from the bitmap qual would wrongly mark this path as already DISTINCT,
	 * causing the planner to drop the Unique/Agg node and emit duplicate rows.
	 */
	pathnode->path.yb_path_info.yb_uniqkeys = NIL;

	pathnode->bitmapqual = bitmapqual;

	if (yb_enable_base_scans_cost_model)
		yb_cost_bitmap_table_scan(&pathnode->path, root, rel,
								  pathnode->path.param_info,
								  bitmapqual, loop_count);
	else
		cost_bitmap_heap_scan(&pathnode->path, root, rel,
							  pathnode->path.param_info,
							  bitmapqual, loop_count);

	return pathnode;
}

/*
 * create_bitmap_and_path
 *	  Creates a path node representing a BitmapAnd.
 */
BitmapAndPath *
create_bitmap_and_path(PlannerInfo *root,
					   RelOptInfo *rel,
					   List *bitmapquals)
{
	BitmapAndPath *pathnode = makeNode(BitmapAndPath);
	Relids		required_outer = NULL;
	ListCell   *lc;

	pathnode->path.pathtype = T_BitmapAnd;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = rel->reltarget;

	/*
	 * Identify the required outer rels as the union of what the child paths
	 * depend on.  (Alternatively, we could insist that the caller pass this
	 * in, but it's more convenient and reliable to compute it here.)
	 */
	foreach(lc, bitmapquals)
	{
		Path	   *bitmapqual = (Path *) lfirst(lc);

		required_outer = bms_add_members(required_outer,
										 PATH_REQ_OUTER(bitmapqual));
	}
	pathnode->path.param_info = get_baserel_parampathinfo(root, rel,
														  required_outer);

	/*
	 * Currently, a BitmapHeapPath, BitmapAndPath, or BitmapOrPath will be
	 * parallel-safe if and only if rel->consider_parallel is set.  So, we can
	 * set the flag for this path based only on the relation-level flag,
	 * without actually iterating over the list of children.
	 */
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = 0;

	pathnode->path.pathkeys = NIL;	/* always unordered */

	yb_propagate_fields_list(&pathnode->path.yb_path_info, bitmapquals);

	pathnode->bitmapquals = bitmapquals;

	/* this sets bitmapselectivity as well as the regular cost fields: */
	if (IsYugaByteEnabled() && yb_enable_base_scans_cost_model &&
		pathnode->path.parent->is_yb_relation)
		yb_cost_bitmap_and_node(pathnode, root);
	else
		cost_bitmap_and_node(pathnode, root);

	return pathnode;
}

/*
 * create_bitmap_or_path
 *	  Creates a path node representing a BitmapOr.
 */
BitmapOrPath *
create_bitmap_or_path(PlannerInfo *root,
					  RelOptInfo *rel,
					  List *bitmapquals)
{
	BitmapOrPath *pathnode = makeNode(BitmapOrPath);
	Relids		required_outer = NULL;
	ListCell   *lc;

	pathnode->path.pathtype = T_BitmapOr;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = rel->reltarget;

	/*
	 * Identify the required outer rels as the union of what the child paths
	 * depend on.  (Alternatively, we could insist that the caller pass this
	 * in, but it's more convenient and reliable to compute it here.)
	 */
	foreach(lc, bitmapquals)
	{
		Path	   *bitmapqual = (Path *) lfirst(lc);

		required_outer = bms_add_members(required_outer,
										 PATH_REQ_OUTER(bitmapqual));
	}
	pathnode->path.param_info = get_baserel_parampathinfo(root, rel,
														  required_outer);

	/*
	 * Currently, a BitmapHeapPath, BitmapAndPath, or BitmapOrPath will be
	 * parallel-safe if and only if rel->consider_parallel is set.  So, we can
	 * set the flag for this path based only on the relation-level flag,
	 * without actually iterating over the list of children.
	 */
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = 0;

	pathnode->path.pathkeys = NIL;	/* always unordered */

	yb_propagate_fields_list(&pathnode->path.yb_path_info, bitmapquals);

	pathnode->bitmapquals = bitmapquals;

	/* this sets bitmapselectivity as well as the regular cost fields: */
	if (IsYugaByteEnabled() && yb_enable_base_scans_cost_model &&
		pathnode->path.parent->is_yb_relation)
		yb_cost_bitmap_or_node(pathnode, root);
	else
		cost_bitmap_or_node(pathnode, root);

	return pathnode;
}

/*
 * create_tidscan_path
 *	  Creates a path corresponding to a scan by TID, returning the pathnode.
 */
TidPath *
create_tidscan_path(PlannerInfo *root, RelOptInfo *rel, List *tidquals,
					Relids required_outer)
{
	TidPath    *pathnode = makeNode(TidPath);

	pathnode->path.pathtype = T_TidScan;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = rel->reltarget;
	pathnode->path.param_info = get_baserel_parampathinfo(root, rel,
														  required_outer);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = 0;
	pathnode->path.pathkeys = NIL;	/* always unordered */

	pathnode->tidquals = tidquals;

	cost_tidscan(&pathnode->path, root, rel, tidquals,
				 pathnode->path.param_info);

	return pathnode;
}

/*
 * create_tidrangescan_path
 *	  Creates a path corresponding to a scan by a range of TIDs, returning
 *	  the pathnode.
 */
TidRangePath *
create_tidrangescan_path(PlannerInfo *root, RelOptInfo *rel,
						 List *tidrangequals, Relids required_outer,
						 int parallel_workers)
{
	TidRangePath *pathnode = makeNode(TidRangePath);

	pathnode->path.pathtype = T_TidRangeScan;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = rel->reltarget;
	pathnode->path.param_info = get_baserel_parampathinfo(root, rel,
														  required_outer);
	pathnode->path.parallel_aware = (parallel_workers > 0);
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = parallel_workers;
	pathnode->path.pathkeys = NIL;	/* always unordered */

	pathnode->tidrangequals = tidrangequals;

	cost_tidrangescan(&pathnode->path, root, rel, tidrangequals,
					  pathnode->path.param_info);

	return pathnode;
}

/*
 * create_append_path
 *	  Creates a path corresponding to an Append plan, returning the
 *	  pathnode.
 *
 * Note that we must handle subpaths = NIL, representing a dummy access path.
 * Also, there are callers that pass root = NULL.
 *
 * 'rows', when passed as a non-negative number, will be used to overwrite the
 * returned path's row estimate.  Otherwise, the row estimate is calculated
 * by totalling the row estimates from the 'subpaths' list.
 */
AppendPath *
create_append_path(PlannerInfo *root,
				   RelOptInfo *rel,
				   AppendPathInput input,
				   List *pathkeys, Relids required_outer,
				   int parallel_workers, bool parallel_aware,
				   double rows)
{
	AppendPath *pathnode = makeNode(AppendPath);
	ListCell   *l;

	Assert(!parallel_aware || parallel_workers > 0);

	pathnode->child_append_relid_sets = input.child_append_relid_sets;
	pathnode->path.pathtype = T_Append;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = rel->reltarget;

	/*
	 * If this is for a baserel (not a join or non-leaf partition), we prefer
	 * to apply get_baserel_parampathinfo to construct a full ParamPathInfo
	 * for the path.  This supports building a Memoize path atop this path,
	 * and if this is a partitioned table the info may be useful for run-time
	 * pruning (cf make_partition_pruneinfo()).  Note that its ppi_clauses and
	 * ppi_serials may include clauses that the child paths cannot enforce;
	 * see comments for ParamPathInfo.
	 *
	 * However, if we don't have "root" then that won't work and we fall back
	 * on the simpler get_appendrel_parampathinfo.  There's no point in doing
	 * the more expensive thing for a dummy path, either.
	 */
	if (rel->reloptkind == RELOPT_BASEREL && root && input.subpaths != NIL)
	{
		/* YB */
		if (IS_PARTITIONED_REL(rel))
			pathnode->path.param_info =
				yb_get_partitioned_parampathinfo(root, rel, input.subpaths,
												 required_outer);
		else
			pathnode->path.param_info = get_baserel_parampathinfo(root,
																  rel,
																  required_outer);
	}

	/*
	 * YB: Unlike upstream, an Append over batched paths of a partition that
	 * is itself partitioned gets a full ParamPathInfo, because a join over
	 * that Append needs the batching and the clauses the join must re-apply,
	 * which get_appendrel_parampathinfo does not record.  An Append over
	 * unbatched paths needs neither: the scans below it enforce the join
	 * clauses.
	 */
	else if (yb_enable_base_scans_cost_model && root &&
			 rel->reloptkind == RELOPT_OTHER_MEMBER_REL &&
			 IS_PARTITIONED_REL(rel) && input.subpaths != NIL &&
			 YB_PATH_NEEDS_BATCHED_RELS((Path *) linitial(input.subpaths)))
		pathnode->path.param_info =
			yb_get_partitioned_parampathinfo(root, rel, input.subpaths,
											 required_outer);
	else
		pathnode->path.param_info = get_appendrel_parampathinfo(rel,
																required_outer);

	pathnode->path.parallel_aware = parallel_aware;
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = parallel_workers;
	pathnode->path.pathkeys = pathkeys;

	/*
	 * For parallel append, non-partial paths are sorted by descending total
	 * costs. That way, the total time to finish all non-partial paths is
	 * minimized.  Also, the partial paths are sorted by descending startup
	 * costs.  There may be some paths that require to do startup work by a
	 * single worker.  In such case, it's better for workers to choose the
	 * expensive ones first, whereas the leader should choose the cheapest
	 * startup plan.
	 */
	if (pathnode->path.parallel_aware)
	{
		/*
		 * We mustn't fiddle with the order of subpaths when the Append has
		 * pathkeys.  The order they're listed in is critical to keeping the
		 * pathkeys valid.
		 */
		Assert(pathkeys == NIL);

		list_sort(input.subpaths, append_total_cost_compare);
		list_sort(input.partial_subpaths, append_startup_cost_compare);
	}
	pathnode->first_partial_path = list_length(input.subpaths);
	pathnode->subpaths = list_concat(input.subpaths, input.partial_subpaths);

	/*
	 * Apply query-wide LIMIT if known and path is for sole base relation.
	 * (Handling this at this low level is a bit klugy.)
	 */
	if (root != NULL && bms_equal(rel->relids, root->all_query_rels))
		pathnode->limit_tuples = root->limit_tuples;
	else
		pathnode->limit_tuples = -1.0;

	foreach(l, pathnode->subpaths)
	{
		Path	   *subpath = (Path *) lfirst(l);

		pathnode->path.parallel_safe = pathnode->path.parallel_safe &&
			subpath->parallel_safe;

		/* All child paths must have same parameterization */
		Assert(bms_equal(PATH_REQ_OUTER(subpath), required_outer));
	}

	yb_propagate_fields_list(&pathnode->path.yb_path_info,
							 pathnode->subpaths);

	Assert(!parallel_aware || pathnode->path.parallel_safe);

	/*
	 * If there's exactly one child path then the output of the Append is
	 * necessarily ordered the same as the child's, so we can inherit the
	 * child's pathkeys if any, overriding whatever the caller might've said.
	 * Furthermore, if the child's parallel awareness matches the Append's,
	 * then the Append is a no-op and will be discarded later (in setrefs.c).
	 * Then we can inherit the child's size, cost and disabled-node count too,
	 * effectively charging zero for the Append.  Otherwise, we must do the
	 * normal costsize calculation.
	 */
	if (list_length(pathnode->subpaths) == 1)
	{
		Path	   *child = (Path *) linitial(pathnode->subpaths);

		if (child->parallel_aware == parallel_aware)
		{
			pathnode->path.rows = child->rows;
			pathnode->path.disabled_nodes = child->disabled_nodes;
			pathnode->path.startup_cost = child->startup_cost;
			pathnode->path.total_cost = child->total_cost;
		}
		else
			cost_append(pathnode, root);
		/* Must do this last, else cost_append complains */
		pathnode->path.pathkeys = child->pathkeys;
	}
	else
		cost_append(pathnode, root);

	/*
	 * YB: cost_append() charges every subpath for each rescan.  Where the
	 * parameters of the path select one partition, one subpath runs, and each
	 * of the others would be charged a scan that never happens.
	 */
	if (yb_enable_base_scans_cost_model && root &&
		list_length(pathnode->subpaths) > 1)
		yb_cost_append_for_one_partition(root, pathnode);

	/* If the caller provided a row estimate, override the computed value. */
	if (rows >= 0)
		pathnode->path.rows = rows;

	return pathnode;
}

/*
 * append_total_cost_compare
 *	  list_sort comparator for sorting append child paths
 *	  by total_cost descending
 *
 * For equal total costs, we fall back to comparing startup costs; if those
 * are equal too, break ties using bms_compare on the paths' relids.
 * (This is to avoid getting unpredictable results from list_sort.)
 */
static int
append_total_cost_compare(const ListCell *a, const ListCell *b)
{
	Path	   *path1 = (Path *) lfirst(a);
	Path	   *path2 = (Path *) lfirst(b);
	int			cmp;

	cmp = compare_path_costs(path1, path2, TOTAL_COST);
	if (cmp != 0)
		return -cmp;
	return bms_compare(path1->parent->relids, path2->parent->relids);
}

/*
 * append_startup_cost_compare
 *	  list_sort comparator for sorting append child paths
 *	  by startup_cost descending
 *
 * For equal startup costs, we fall back to comparing total costs; if those
 * are equal too, break ties using bms_compare on the paths' relids.
 * (This is to avoid getting unpredictable results from list_sort.)
 */
static int
append_startup_cost_compare(const ListCell *a, const ListCell *b)
{
	Path	   *path1 = (Path *) lfirst(a);
	Path	   *path2 = (Path *) lfirst(b);
	int			cmp;

	cmp = compare_path_costs(path1, path2, STARTUP_COST);
	if (cmp != 0)
		return -cmp;
	return bms_compare(path1->parent->relids, path2->parent->relids);
}

/*
 * create_merge_append_path
 *	  Creates a path corresponding to a MergeAppend plan, returning the
 *	  pathnode.
 */
MergeAppendPath *
create_merge_append_path(PlannerInfo *root,
						 RelOptInfo *rel,
						 List *subpaths,
						 List *child_append_relid_sets,
						 List *pathkeys,
						 Relids required_outer)
{
	MergeAppendPath *pathnode = makeNode(MergeAppendPath);
	int			input_disabled_nodes;
	Cost		input_startup_cost;
	Cost		input_total_cost;
	ListCell   *l;

	/*
	 * We don't currently support parameterized MergeAppend paths, as
	 * explained in the comments for generate_orderedappend_paths.
	 */
	Assert(bms_is_empty(rel->lateral_relids) && bms_is_empty(required_outer));

	pathnode->child_append_relid_sets = child_append_relid_sets;
	pathnode->path.pathtype = T_MergeAppend;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = rel->reltarget;
	pathnode->path.param_info = NULL;
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = 0;
	pathnode->path.pathkeys = pathkeys;
	yb_propagate_fields_list(&pathnode->path.yb_path_info, subpaths);
	pathnode->subpaths = subpaths;

	/*
	 * Apply query-wide LIMIT if known and path is for sole base relation.
	 * (Handling this at this low level is a bit klugy.)
	 */
	if (bms_equal(rel->relids, root->all_query_rels))
		pathnode->limit_tuples = root->limit_tuples;
	else
		pathnode->limit_tuples = -1.0;

	/*
	 * Add up the sizes and costs of the input paths.
	 */
	pathnode->path.rows = 0;
	input_disabled_nodes = 0;
	input_startup_cost = 0;
	input_total_cost = 0;
	foreach(l, subpaths)
	{
		Path	   *subpath = (Path *) lfirst(l);
		int			presorted_keys;
		Path		sort_path;	/* dummy for result of
								 * cost_sort/cost_incremental_sort */

		/* All child paths should be unparameterized */
		Assert(bms_is_empty(PATH_REQ_OUTER(subpath)));

		pathnode->path.rows += subpath->rows;
		pathnode->path.parallel_safe = pathnode->path.parallel_safe &&
			subpath->parallel_safe;

		if (!pathkeys_count_contained_in(pathkeys, subpath->pathkeys,
										 &presorted_keys))
		{
			/*
			 * We'll need to insert a Sort node, so include costs for that. We
			 * choose to use incremental sort if it is enabled and there are
			 * presorted keys; otherwise we use full sort.
			 *
			 * We can use the parent's LIMIT if any, since we certainly won't
			 * pull more than that many tuples from any child.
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
									  pathnode->limit_tuples);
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
						  pathnode->limit_tuples);
			}

			subpath = &sort_path;
		}

		input_disabled_nodes += subpath->disabled_nodes;
		input_startup_cost += subpath->startup_cost;
		input_total_cost += subpath->total_cost;
	}

	/*
	 * Now we can compute total costs of the MergeAppend.  If there's exactly
	 * one child path and its parallel awareness matches that of the
	 * MergeAppend, then the MergeAppend is a no-op and will be discarded
	 * later (in setrefs.c); otherwise we do the normal cost calculation.
	 */
	if (list_length(subpaths) == 1 &&
		((Path *) linitial(subpaths))->parallel_aware ==
		pathnode->path.parallel_aware)
	{
		pathnode->path.disabled_nodes = input_disabled_nodes;
		pathnode->path.startup_cost = input_startup_cost;
		pathnode->path.total_cost = input_total_cost;
	}
	else
		cost_merge_append(&pathnode->path, root,
						  pathkeys, list_length(subpaths),
						  input_disabled_nodes,
						  input_startup_cost, input_total_cost,
						  pathnode->path.rows);

	return pathnode;
}

/*
 * create_group_result_path
 *	  Creates a path representing a Result-and-nothing-else plan.
 *
 * This is only used for degenerate grouping cases, in which we know we
 * need to produce one result row, possibly filtered by a HAVING qual.
 */
GroupResultPath *
create_group_result_path(PlannerInfo *root, RelOptInfo *rel,
						 PathTarget *target, List *havingqual)
{
	GroupResultPath *pathnode = makeNode(GroupResultPath);

	pathnode->path.pathtype = T_Result;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target;
	pathnode->path.param_info = NULL;	/* there are no other rels... */
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = 0;
	pathnode->path.pathkeys = NIL;
	pathnode->quals = havingqual;

	/*
	 * We can't quite use cost_resultscan() because the quals we want to
	 * account for are not baserestrict quals of the rel.  Might as well just
	 * hack it here.
	 */
	pathnode->path.rows = 1;
	pathnode->path.startup_cost = target->cost.startup;
	pathnode->path.total_cost = target->cost.startup +
		cpu_tuple_cost + target->cost.per_tuple;

	/*
	 * Add cost of qual, if any --- but we ignore its selectivity, since our
	 * rowcount estimate should be 1 no matter what the qual is.
	 */
	if (havingqual)
	{
		QualCost	qual_cost;

		cost_qual_eval(&qual_cost, havingqual, root);
		/* havingqual is evaluated once at startup */
		pathnode->path.startup_cost += qual_cost.startup + qual_cost.per_tuple;
		pathnode->path.total_cost += qual_cost.startup + qual_cost.per_tuple;
	}

	return pathnode;
}

/*
 * create_material_path
 *	  Creates a path corresponding to a Material plan, returning the
 *	  pathnode.
 */
MaterialPath *
create_material_path(RelOptInfo *rel, Path *subpath, bool enabled)
{
	MaterialPath *pathnode = makeNode(MaterialPath);

	Assert(subpath->parent == rel);

	pathnode->path.pathtype = T_Material;
	pathnode->path.parent = rel;
	pathnode->path.pathtarget = rel->reltarget;
	pathnode->path.param_info = get_wrapper_parampathinfo(subpath);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe;
	pathnode->path.parallel_workers = subpath->parallel_workers;
	pathnode->path.pathkeys = subpath->pathkeys;

	yb_propagate_fields(&pathnode->path.yb_path_info,
						&subpath->yb_path_info);

	pathnode->subpath = subpath;

	cost_material(&pathnode->path,
				  enabled,
				  subpath->disabled_nodes,
				  subpath->startup_cost,
				  subpath->total_cost,
				  subpath->rows,
				  subpath->pathtarget->width);

	return pathnode;
}

/*
 * create_memoize_path
 *	  Creates a path corresponding to a Memoize plan, returning the pathnode.
 */
MemoizePath *
create_memoize_path(PlannerInfo *root, RelOptInfo *rel, Path *subpath,
					List *param_exprs, List *hash_operators,
					bool singlerow, bool binary_mode, Cardinality est_calls)
{
	MemoizePath *pathnode = makeNode(MemoizePath);

	Assert(subpath->parent == rel);

	pathnode->path.pathtype = T_Memoize;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = rel->reltarget;
	pathnode->path.param_info = get_wrapper_parampathinfo(subpath);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe;
	pathnode->path.parallel_workers = subpath->parallel_workers;
	pathnode->path.pathkeys = subpath->pathkeys;

	pathnode->subpath = subpath;
	pathnode->hash_operators = hash_operators;
	pathnode->param_exprs = param_exprs;
	pathnode->singlerow = singlerow;
	pathnode->binary_mode = binary_mode;

	/*
	 * For now we set est_entries to 0.  cost_memoize_rescan() does all the
	 * hard work to determine how many cache entries there are likely to be,
	 * so it seems best to leave it up to that function to fill this field in.
	 * If left at 0, the executor will make a guess at a good value.
	 */
	pathnode->est_entries = 0;

	pathnode->est_calls = clamp_row_est(est_calls);

	/* These will also be set later in cost_memoize_rescan() */
	pathnode->est_unique_keys = 0.0;
	pathnode->est_hit_ratio = 0.0;

	/*
	 * We should not be asked to generate this path type when memoization is
	 * disabled, so set our count of disabled nodes equal to the subpath's
	 * count.
	 *
	 * It would be nice to also Assert that memoization is enabled, but the
	 * value of enable_memoize is not controlling: what we would need to check
	 * is that the JoinPathExtraData's pgs_mask included PGS_NESTLOOP_MEMOIZE.
	 */
	pathnode->path.disabled_nodes = subpath->disabled_nodes;

	/*
	 * Add a small additional charge for caching the first entry.  All the
	 * harder calculations for rescans are performed in cost_memoize_rescan().
	 */
	pathnode->path.startup_cost = subpath->startup_cost + cpu_tuple_cost;
	pathnode->path.total_cost = subpath->total_cost + cpu_tuple_cost;
	pathnode->path.rows = subpath->rows;

	return pathnode;
}

/*
 * create_gather_merge_path
 *
 *	  Creates a path corresponding to a gather merge scan, returning
 *	  the pathnode.
 */
GatherMergePath *
create_gather_merge_path(PlannerInfo *root, RelOptInfo *rel, Path *subpath,
						 PathTarget *target, List *pathkeys,
						 Relids required_outer, double *rows)
{
	GatherMergePath *pathnode = makeNode(GatherMergePath);
	int			input_disabled_nodes = 0;
	Cost		input_startup_cost = 0;
	Cost		input_total_cost = 0;

	Assert(subpath->parallel_safe);
	Assert(pathkeys);

	/*
	 * The subpath should guarantee that it is adequately ordered either by
	 * adding an explicit sort node or by using presorted input.  We cannot
	 * add an explicit Sort node for the subpath in createplan.c on additional
	 * pathkeys, because we can't guarantee the sort would be safe.  For
	 * example, expressions may be volatile or otherwise parallel unsafe.
	 */
	if (!pathkeys_contained_in(pathkeys, subpath->pathkeys))
		elog(ERROR, "gather merge input not sufficiently sorted");

	pathnode->path.pathtype = T_GatherMerge;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.param_info = get_baserel_parampathinfo(root, rel,
														  required_outer);
	pathnode->path.parallel_aware = false;

	if (IsYugaByteEnabled() && subpath->ybIsHinted)
	{
		pathnode->path.ybIsHinted = true;
	}
	pathnode->path.ybHasProhibitedJoin = subpath->ybHasProhibitedJoin;

	pathnode->subpath = subpath;
	pathnode->num_workers = subpath->parallel_workers;
	pathnode->path.pathkeys = pathkeys;
	yb_propagate_fields(&pathnode->path.yb_path_info,
						&subpath->yb_path_info);
	/* YB: Sub paths may contain duplicate rows. */
	pathnode->path.yb_path_info.yb_uniqkeys = NIL;
	pathnode->path.pathtarget = target ? target : rel->reltarget;

	input_disabled_nodes += subpath->disabled_nodes;
	input_startup_cost += subpath->startup_cost;
	input_total_cost += subpath->total_cost;

	cost_gather_merge(pathnode, root, rel, pathnode->path.param_info,
					  input_disabled_nodes, input_startup_cost,
					  input_total_cost, rows);

	return pathnode;
}

/*
 * create_gather_path
 *	  Creates a path corresponding to a gather scan, returning the
 *	  pathnode.
 *
 * 'rows' may optionally be set to override row estimates from other sources.
 */
GatherPath *
create_gather_path(PlannerInfo *root, RelOptInfo *rel, Path *subpath,
				   PathTarget *target, Relids required_outer, double *rows)
{
	GatherPath *pathnode = makeNode(GatherPath);

	Assert(subpath->parallel_safe);

	pathnode->path.pathtype = T_Gather;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target;
	pathnode->path.param_info = get_baserel_parampathinfo(root, rel,
														  required_outer);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = false;
	pathnode->path.parallel_workers = 0;
	pathnode->path.pathkeys = NIL;	/* Gather has unordered result */

	if (IsYugaByteEnabled() && subpath->ybIsHinted)
	{
		pathnode->path.ybIsHinted = true;
	}
	pathnode->path.ybHasProhibitedJoin = subpath->ybHasProhibitedJoin;

	yb_propagate_fields(&pathnode->path.yb_path_info,
						&subpath->yb_path_info);
	/* YB: There may be duplicate rows across sub paths. */
	pathnode->path.yb_path_info.yb_uniqkeys = NIL;

	pathnode->subpath = subpath;
	pathnode->num_workers = subpath->parallel_workers;
	pathnode->single_copy = false;

	if (pathnode->num_workers == 0)
	{
		pathnode->path.pathkeys = subpath->pathkeys;
		pathnode->num_workers = 1;
		pathnode->single_copy = true;
	}

	cost_gather(pathnode, root, rel, pathnode->path.param_info, rows);

	return pathnode;
}

/*
 * create_subqueryscan_path
 *	  Creates a path corresponding to a scan of a subquery,
 *	  returning the pathnode.
 *
 * Caller must pass trivial_pathtarget = true if it believes rel->reltarget to
 * be trivial, ie just a fetch of all the subquery output columns in order.
 * While we could determine that here, the caller can usually do it more
 * efficiently (or at least amortize it over multiple calls).
 */
SubqueryScanPath *
create_subqueryscan_path(PlannerInfo *root, RelOptInfo *rel, Path *subpath,
						 bool trivial_pathtarget,
						 List *pathkeys, Relids required_outer)
{
	SubqueryScanPath *pathnode = makeNode(SubqueryScanPath);

	pathnode->path.pathtype = T_SubqueryScan;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = rel->reltarget;
	pathnode->path.param_info = get_baserel_parampathinfo(root, rel,
														  required_outer);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe;
	pathnode->path.parallel_workers = subpath->parallel_workers;
	pathnode->path.pathkeys = pathkeys;
	yb_propagate_subqueryscan_fields(&pathnode->path.yb_path_info, rel,
									 subpath);
	pathnode->subpath = subpath;

	cost_subqueryscan(pathnode, root, rel, pathnode->path.param_info,
					  trivial_pathtarget);

	return pathnode;
}

/*
 * create_functionscan_path
 *	  Creates a path corresponding to a sequential scan of a function,
 *	  returning the pathnode.
 */
Path *
create_functionscan_path(PlannerInfo *root, RelOptInfo *rel,
						 List *pathkeys, Relids required_outer)
{
	Path	   *pathnode = makeNode(Path);

	pathnode->pathtype = T_FunctionScan;
	pathnode->parent = rel;
	yb_assign_unique_path_node_id(root, pathnode);
	pathnode->pathtarget = rel->reltarget;
	pathnode->param_info = get_baserel_parampathinfo(root, rel,
													 required_outer);
	pathnode->parallel_aware = false;
	pathnode->parallel_safe = rel->consider_parallel;
	pathnode->parallel_workers = 0;
	pathnode->pathkeys = pathkeys;

	cost_functionscan(pathnode, root, rel, pathnode->param_info);

	return pathnode;
}

/*
 * create_tablefuncscan_path
 *	  Creates a path corresponding to a sequential scan of a table function,
 *	  returning the pathnode.
 */
Path *
create_tablefuncscan_path(PlannerInfo *root, RelOptInfo *rel,
						  Relids required_outer)
{
	Path	   *pathnode = makeNode(Path);

	pathnode->pathtype = T_TableFuncScan;
	pathnode->parent = rel;
	yb_assign_unique_path_node_id(root, pathnode);
	pathnode->pathtarget = rel->reltarget;
	pathnode->param_info = get_baserel_parampathinfo(root, rel,
													 required_outer);
	pathnode->parallel_aware = false;
	pathnode->parallel_safe = rel->consider_parallel;
	pathnode->parallel_workers = 0;
	pathnode->pathkeys = NIL;	/* result is always unordered */

	cost_tablefuncscan(pathnode, root, rel, pathnode->param_info);

	return pathnode;
}

/*
 * create_valuesscan_path
 *	  Creates a path corresponding to a scan of a VALUES list,
 *	  returning the pathnode.
 */
Path *
create_valuesscan_path(PlannerInfo *root, RelOptInfo *rel,
					   Relids required_outer)
{
	Path	   *pathnode = makeNode(Path);

	pathnode->pathtype = T_ValuesScan;
	pathnode->parent = rel;
	yb_assign_unique_path_node_id(root, pathnode);
	pathnode->pathtarget = rel->reltarget;
	pathnode->param_info = get_baserel_parampathinfo(root, rel,
													 required_outer);
	pathnode->parallel_aware = false;
	pathnode->parallel_safe = rel->consider_parallel;
	pathnode->parallel_workers = 0;
	pathnode->pathkeys = NIL;	/* result is always unordered */

	cost_valuesscan(pathnode, root, rel, pathnode->param_info);

	return pathnode;
}

/*
 * create_ctescan_path
 *	  Creates a path corresponding to a scan of a non-self-reference CTE,
 *	  returning the pathnode.
 */
Path *
create_ctescan_path(PlannerInfo *root, RelOptInfo *rel,
					List *pathkeys, Relids required_outer)
{
	Path	   *pathnode = makeNode(Path);

	pathnode->pathtype = T_CteScan;
	pathnode->parent = rel;
	yb_assign_unique_path_node_id(root, pathnode);
	pathnode->pathtarget = rel->reltarget;
	pathnode->param_info = get_baserel_parampathinfo(root, rel,
													 required_outer);
	pathnode->parallel_aware = false;
	pathnode->parallel_safe = rel->consider_parallel;
	pathnode->parallel_workers = 0;
	pathnode->pathkeys = pathkeys;

	cost_ctescan(pathnode, root, rel, pathnode->param_info);

	return pathnode;
}

/*
 * create_namedtuplestorescan_path
 *	  Creates a path corresponding to a scan of a named tuplestore, returning
 *	  the pathnode.
 */
Path *
create_namedtuplestorescan_path(PlannerInfo *root, RelOptInfo *rel,
								Relids required_outer)
{
	Path	   *pathnode = makeNode(Path);

	pathnode->pathtype = T_NamedTuplestoreScan;
	pathnode->parent = rel;
	yb_assign_unique_path_node_id(root, pathnode);
	pathnode->pathtarget = rel->reltarget;
	pathnode->param_info = get_baserel_parampathinfo(root, rel,
													 required_outer);
	pathnode->parallel_aware = false;
	pathnode->parallel_safe = rel->consider_parallel;
	pathnode->parallel_workers = 0;
	pathnode->pathkeys = NIL;	/* result is always unordered */

	cost_namedtuplestorescan(pathnode, root, rel, pathnode->param_info);

	return pathnode;
}

/*
 * create_resultscan_path
 *	  Creates a path corresponding to a scan of an RTE_RESULT relation,
 *	  returning the pathnode.
 */
Path *
create_resultscan_path(PlannerInfo *root, RelOptInfo *rel,
					   Relids required_outer)
{
	Path	   *pathnode = makeNode(Path);

	pathnode->pathtype = T_Result;
	pathnode->parent = rel;
	yb_assign_unique_path_node_id(root, pathnode);
	pathnode->pathtarget = rel->reltarget;
	pathnode->param_info = get_baserel_parampathinfo(root, rel,
													 required_outer);
	pathnode->parallel_aware = false;
	pathnode->parallel_safe = rel->consider_parallel;
	pathnode->parallel_workers = 0;
	pathnode->pathkeys = NIL;	/* result is always unordered */

	cost_resultscan(pathnode, root, rel, pathnode->param_info);

	return pathnode;
}

/*
 * create_worktablescan_path
 *	  Creates a path corresponding to a scan of a self-reference CTE,
 *	  returning the pathnode.
 */
Path *
create_worktablescan_path(PlannerInfo *root, RelOptInfo *rel,
						  Relids required_outer)
{
	Path	   *pathnode = makeNode(Path);

	pathnode->pathtype = T_WorkTableScan;
	pathnode->parent = rel;
	yb_assign_unique_path_node_id(root, pathnode);
	pathnode->pathtarget = rel->reltarget;
	pathnode->param_info = get_baserel_parampathinfo(root, rel,
													 required_outer);
	pathnode->parallel_aware = false;
	pathnode->parallel_safe = rel->consider_parallel;
	pathnode->parallel_workers = 0;
	pathnode->pathkeys = NIL;	/* result is always unordered */

	/* Cost is the same as for a regular CTE scan */
	cost_ctescan(pathnode, root, rel, pathnode->param_info);

	return pathnode;
}

/*
 * create_foreignscan_path
 *	  Creates a path corresponding to a scan of a foreign base table,
 *	  returning the pathnode.
 *
 * This function is never called from core Postgres; rather, it's expected
 * to be called by the GetForeignPaths function of a foreign data wrapper.
 * We make the FDW supply all fields of the path, since we do not have any way
 * to calculate them in core.  However, there is a usually-sane default for
 * the pathtarget (rel->reltarget), so we let a NULL for "target" select that.
 */
ForeignPath *
create_foreignscan_path(PlannerInfo *root, RelOptInfo *rel,
						PathTarget *target,
						double rows, int disabled_nodes,
						Cost startup_cost, Cost total_cost,
						List *pathkeys,
						Relids required_outer,
						Path *fdw_outerpath,
						List *fdw_restrictinfo,
						List *fdw_private)
{
	ForeignPath *pathnode = makeNode(ForeignPath);

	/* Historically some FDWs were confused about when to use this */
	Assert(IS_SIMPLE_REL(rel));

	pathnode->path.pathtype = T_ForeignScan;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target ? target : rel->reltarget;
	pathnode->path.param_info = get_baserel_parampathinfo(root, rel,
														  required_outer);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = 0;
	pathnode->path.rows = rows;
	pathnode->path.disabled_nodes = disabled_nodes;
	pathnode->path.startup_cost = startup_cost;
	pathnode->path.total_cost = total_cost;
	pathnode->path.pathkeys = pathkeys;

	pathnode->fdw_outerpath = fdw_outerpath;
	pathnode->fdw_restrictinfo = fdw_restrictinfo;
	pathnode->fdw_private = fdw_private;

	return pathnode;
}

/*
 * create_foreign_join_path
 *	  Creates a path corresponding to a scan of a foreign join,
 *	  returning the pathnode.
 *
 * This function is never called from core Postgres; rather, it's expected
 * to be called by the GetForeignJoinPaths function of a foreign data wrapper.
 * We make the FDW supply all fields of the path, since we do not have any way
 * to calculate them in core.  However, there is a usually-sane default for
 * the pathtarget (rel->reltarget), so we let a NULL for "target" select that.
 */
ForeignPath *
create_foreign_join_path(PlannerInfo *root, RelOptInfo *rel,
						 PathTarget *target,
						 double rows, int disabled_nodes,
						 Cost startup_cost, Cost total_cost,
						 List *pathkeys,
						 Relids required_outer,
						 Path *fdw_outerpath,
						 List *fdw_restrictinfo,
						 List *fdw_private)
{
	ForeignPath *pathnode = makeNode(ForeignPath);

	/*
	 * We should use get_joinrel_parampathinfo to handle parameterized paths,
	 * but the API of this function doesn't support it, and existing
	 * extensions aren't yet trying to build such paths anyway.  For the
	 * moment just throw an error if someone tries it; eventually we should
	 * revisit this.
	 */
	if (!bms_is_empty(required_outer) || !bms_is_empty(rel->lateral_relids))
		elog(ERROR, "parameterized foreign joins are not supported yet");

	pathnode->path.pathtype = T_ForeignScan;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target ? target : rel->reltarget;
	pathnode->path.param_info = NULL;	/* XXX see above */
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = 0;
	pathnode->path.rows = rows;
	pathnode->path.disabled_nodes = disabled_nodes;
	pathnode->path.startup_cost = startup_cost;
	pathnode->path.total_cost = total_cost;
	pathnode->path.pathkeys = pathkeys;

	pathnode->fdw_outerpath = fdw_outerpath;
	pathnode->fdw_restrictinfo = fdw_restrictinfo;
	pathnode->fdw_private = fdw_private;

	return pathnode;
}

/*
 * create_foreign_upper_path
 *	  Creates a path corresponding to an upper relation that's computed
 *	  directly by an FDW, returning the pathnode.
 *
 * This function is never called from core Postgres; rather, it's expected to
 * be called by the GetForeignUpperPaths function of a foreign data wrapper.
 * We make the FDW supply all fields of the path, since we do not have any way
 * to calculate them in core.  However, there is a usually-sane default for
 * the pathtarget (rel->reltarget), so we let a NULL for "target" select that.
 */
ForeignPath *
create_foreign_upper_path(PlannerInfo *root, RelOptInfo *rel,
						  PathTarget *target,
						  double rows, int disabled_nodes,
						  Cost startup_cost, Cost total_cost,
						  List *pathkeys,
						  Path *fdw_outerpath,
						  List *fdw_restrictinfo,
						  List *fdw_private)
{
	ForeignPath *pathnode = makeNode(ForeignPath);

	/*
	 * Upper relations should never have any lateral references, since joining
	 * is complete.
	 */
	Assert(bms_is_empty(rel->lateral_relids));

	pathnode->path.pathtype = T_ForeignScan;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target ? target : rel->reltarget;
	pathnode->path.param_info = NULL;
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel;
	pathnode->path.parallel_workers = 0;
	pathnode->path.rows = rows;
	pathnode->path.disabled_nodes = disabled_nodes;
	pathnode->path.startup_cost = startup_cost;
	pathnode->path.total_cost = total_cost;
	pathnode->path.pathkeys = pathkeys;

	pathnode->fdw_outerpath = fdw_outerpath;
	pathnode->fdw_restrictinfo = fdw_restrictinfo;
	pathnode->fdw_private = fdw_private;

	return pathnode;
}

/*
 * calc_nestloop_required_outer
 *	  Compute the required_outer set for a nestloop join path
 *
 * Note: when considering a child join, the inputs nonetheless use top-level
 * parent relids
 *
 * Note: result must not share storage with either input
 */
Relids
calc_nestloop_required_outer(Relids outerrelids,
							 Relids outer_paramrels,
							 Relids innerrelids,
							 Relids inner_paramrels)
{
	Relids		required_outer;

	/* inner_path can require rels from outer path, but not vice versa */
	Assert(!bms_overlap(outer_paramrels, innerrelids));
	/* easy case if inner path is not parameterized */
	if (!inner_paramrels)
		return bms_copy(outer_paramrels);
	/* else, form the union ... */
	required_outer = bms_union(outer_paramrels, inner_paramrels);
	/* ... and remove any mention of now-satisfied outer rels */
	required_outer = bms_del_members(required_outer,
									 outerrelids);
	return required_outer;
}

/*
 * calc_non_nestloop_required_outer
 *	  Compute the required_outer set for a merge or hash join path
 *
 * Note: result must not share storage with either input
 */
Relids
calc_non_nestloop_required_outer(Path *outer_path, Path *inner_path)
{
	Relids		outer_paramrels = PATH_REQ_OUTER(outer_path);
	Relids		inner_paramrels = PATH_REQ_OUTER(inner_path);
	Relids		innerrelids PG_USED_FOR_ASSERTS_ONLY;
	Relids		outerrelids PG_USED_FOR_ASSERTS_ONLY;
	Relids		required_outer;

	/*
	 * Any parameterization of the input paths refers to topmost parents of
	 * the relevant relations, because reparameterize_path_by_child() hasn't
	 * been called yet.  So we must consider topmost parents of the relations
	 * being joined, too, while checking for disallowed parameterization
	 * cases.
	 */
	if (inner_path->parent->top_parent_relids)
		innerrelids = inner_path->parent->top_parent_relids;
	else
		innerrelids = inner_path->parent->relids;

	if (outer_path->parent->top_parent_relids)
		outerrelids = outer_path->parent->top_parent_relids;
	else
		outerrelids = outer_path->parent->relids;

	/* neither path can require rels from the other */
	Assert(!bms_overlap(outer_paramrels, innerrelids));
	Assert(!bms_overlap(inner_paramrels, outerrelids));
	/* form the union ... */
	required_outer = bms_union(outer_paramrels, inner_paramrels);
	/* we do not need an explicit test for empty; bms_union gets it right */
	return required_outer;
}

extern int	yb_bnl_batch_size;

/*
 * create_nestloop_path
 *	  Creates a pathnode corresponding to a nestloop join between two
 *	  relations.
 *
 * 'joinrel' is the join relation.
 * 'jointype' is the type of join required
 * 'workspace' is the result from initial_cost_nestloop
 * 'extra' contains various information about the join
 * 'outer_path' is the outer path
 * 'inner_path' is the inner path
 * 'restrict_clauses' are the RestrictInfo nodes to apply at the join
 * 'pathkeys' are the path keys of the new join path
 * 'required_outer' is the set of required outer rels
 *
 * Returns the resulting path node.
 */
NestPath *
create_nestloop_path(PlannerInfo *root,
					 RelOptInfo *joinrel,
					 JoinType jointype,
					 JoinCostWorkspace *workspace,
					 JoinPathExtraData *extra,
					 Path *outer_path,
					 Path *inner_path,
					 List *restrict_clauses,
					 List *pathkeys,
					 Relids required_outer)
{
	NestPath   *pathnode = makeNode(NestPath);
	Relids		inner_req_outer = PATH_REQ_OUTER(inner_path);
	Relids		outerrelids;

	/*
	 * Paths are parameterized by top-level parents, so run parameterization
	 * tests on the parent relids.
	 */
	if (outer_path->parent->top_parent_relids)
		outerrelids = outer_path->parent->top_parent_relids;
	else
		outerrelids = outer_path->parent->relids;

	if (yb_enable_planner_trace)
	{
		StringInfoData buf;

		initStringInfo(&buf);
		char		msgBuf[30];

		sprintf(msgBuf, "(UID %u)", ybGetNextUid(root->glob));
		appendStringInfo(&buf, "%s %s", msgBuf, "create_nestloop_path");
		ereport(DEBUG1, (errmsg("\n%s", buf.data)));
		ybTracePath(root, outer_path, "outer path");
		ybTracePath(root, inner_path, "inner path");
		pfree(buf.data);
	}

	/*
	 * If the inner path is parameterized by the outer, we must drop any
	 * restrict_clauses that are due to be moved into the inner path.  We have
	 * to do this now, rather than postpone the work till createplan time,
	 * because the restrict_clauses list can affect the size and cost
	 * estimates for this path.  We detect such clauses by checking for serial
	 * number match to clauses already enforced in the inner path.
	 */
	Relids		inner_req_batched = YB_PATH_REQ_OUTER_BATCHED(inner_path);
	Relids		outer_req_unbatched = YB_PATH_REQ_OUTER_UNBATCHED(outer_path);
	bool		is_batched = (bms_overlap(inner_req_batched, outerrelids) &&
							  !bms_overlap(outer_req_unbatched, inner_req_batched));

	if (!is_batched && bms_overlap(inner_req_outer, outerrelids))
	{
		Bitmapset  *enforced_serials = get_param_path_clause_serials(inner_path);
		List	   *jclauses = NIL;
		ListCell   *lc;

		foreach(lc, restrict_clauses)
		{
			RestrictInfo *rinfo = (RestrictInfo *) lfirst(lc);

			if (!bms_is_member(rinfo->rinfo_serial, enforced_serials))
				jclauses = lappend(jclauses, rinfo);
		}
		restrict_clauses = jclauses;
	}

	pathnode->jpath.path.pathtype = T_NestLoop;
	pathnode->jpath.path.parent = joinrel;
	pathnode->jpath.path.pathtarget = joinrel->reltarget;
	pathnode->jpath.path.param_info =
		get_joinrel_parampathinfo(root,
								  joinrel,
								  outer_path,
								  inner_path,
								  extra->sjinfo,
								  required_outer,
								  &restrict_clauses);
	pathnode->jpath.path.parallel_aware = false;
	pathnode->jpath.path.parallel_safe = joinrel->consider_parallel &&
		outer_path->parallel_safe && inner_path->parallel_safe;
	/* This is a foolish way to estimate parallel_workers, but for now... */
	pathnode->jpath.path.parallel_workers = outer_path->parallel_workers;
	pathnode->jpath.path.pathkeys = pathkeys;
	yb_propagate_fields2(&pathnode->jpath.path.yb_path_info,
						 &inner_path->yb_path_info,
						 &outer_path->yb_path_info);
	pathnode->jpath.jointype = jointype;
	pathnode->jpath.inner_unique = extra->inner_unique;
	pathnode->jpath.outerjoinpath = outer_path;
	pathnode->jpath.innerjoinpath = inner_path;
	pathnode->jpath.joinrestrictinfo = restrict_clauses;

	pathnode->yb_first_batch_size = workspace->yb_first_batch_size;
	pathnode->yb_startup_outer_rows = workspace->yb_startup_outer_rows;

	if (IsYugaByteEnabled())
	{
		yb_assign_unique_path_node_id(root, (Path *) pathnode);

		pathnode->jpath.path.ybHasProhibitedJoin =
			outer_path->ybHasProhibitedJoin || inner_path->ybHasProhibitedJoin;

		pathnode->jpath.path.ybIsHinted
			= ybFindHintedJoin(root, outer_path->parent->relids, inner_path->parent->relids,
							   false /* do not swap */ );

		/*
		 * A join method hint names a set of relations, not an order, so a
		 * prohibited method is prohibited in either orientation, whether or
		 * not a Leading hint names this one (e.g. 'Leading((t1 t2))
		 * NoNestLoop(t1 t2)' prohibits the nested loops of t2-t1 too).  Mark
		 * the path as not hinted, so costing code does not prefer it.
		 * NoNestLoop covers the batched form only under yb_prefer_bnl, as in
		 * pg_hint_plan's set_join_config_options().
		 */
		if (yb_is_nestloop_batched(pathnode) ?
			(ybFindProhibitedJoin(root, T_YbBatchedNestLoop, joinrel->relids) ||
			 (yb_prefer_bnl &&
			  ybFindProhibitedJoin(root, T_NestLoop, joinrel->relids))) :
			ybFindProhibitedJoin(root, T_NestLoop, joinrel->relids))
		{
			pathnode->jpath.path.ybIsHinted = false;
			pathnode->jpath.path.ybHasProhibitedJoin = true;
		}
	}

	final_cost_nestloop(root, pathnode, workspace, extra);

	if (yb_enable_planner_trace)
	{
		StringInfoData buf;

		initStringInfo(&buf);
		appendStringInfo(&buf, "allocated join path %u", pathnode->jpath.path.ybUniqueId);
		ybTracePath(root, (Path *) pathnode, "allocated join path");
	}

	return pathnode;
}

/*
 * create_mergejoin_path
 *	  Creates a pathnode corresponding to a mergejoin join between
 *	  two relations
 *
 * 'joinrel' is the join relation
 * 'jointype' is the type of join required
 * 'workspace' is the result from initial_cost_mergejoin
 * 'extra' contains various information about the join
 * 'outer_path' is the outer path
 * 'inner_path' is the inner path
 * 'restrict_clauses' are the RestrictInfo nodes to apply at the join
 * 'pathkeys' are the path keys of the new join path
 * 'required_outer' is the set of required outer rels
 * 'mergeclauses' are the RestrictInfo nodes to use as merge clauses
 *		(this should be a subset of the restrict_clauses list)
 * 'outersortkeys' are the sort varkeys for the outer relation
 * 'innersortkeys' are the sort varkeys for the inner relation
 * 'outer_presorted_keys' is the number of presorted keys of the outer path
 */
MergePath *
create_mergejoin_path(PlannerInfo *root,
					  RelOptInfo *joinrel,
					  JoinType jointype,
					  JoinCostWorkspace *workspace,
					  JoinPathExtraData *extra,
					  Path *outer_path,
					  Path *inner_path,
					  List *restrict_clauses,
					  List *pathkeys,
					  Relids required_outer,
					  List *mergeclauses,
					  List *outersortkeys,
					  List *innersortkeys,
					  int outer_presorted_keys)
{
	MergePath  *pathnode = makeNode(MergePath);

	pathnode->jpath.path.pathtype = T_MergeJoin;
	pathnode->jpath.path.parent = joinrel;

	if (IsYugaByteEnabled())
	{
		if (yb_enable_planner_trace)
		{
			StringInfoData buf;

			initStringInfo(&buf);
			char		msgBuf[30];

			sprintf(msgBuf, "(UID %u)", ybGetNextUid(root->glob));
			appendStringInfo(&buf, "%s %s", msgBuf, "create_mergejoin_path");
			ereport(DEBUG1, (errmsg("\n%s", buf.data)));
			ybTracePath(root, outer_path, "outer path");
			ybTracePath(root, inner_path, "inner path");
			pfree(buf.data);
		}

		yb_assign_unique_path_node_id(root, (Path *) pathnode);

		pathnode->jpath.path.ybHasProhibitedJoin =
			outer_path->ybHasProhibitedJoin || inner_path->ybHasProhibitedJoin;

		pathnode->jpath.path.ybIsHinted
			= ybFindHintedJoin(root, outer_path->parent->relids, inner_path->parent->relids,
							   false /* do not swap */ );

		/* In either orientation, as in create_nestloop_path(). */
		if (ybFindProhibitedJoin(root, T_MergeJoin, joinrel->relids))
		{
			pathnode->jpath.path.ybIsHinted = false;
			pathnode->jpath.path.ybHasProhibitedJoin = true;
		}
	}

	pathnode->jpath.path.pathtarget = joinrel->reltarget;
	pathnode->jpath.path.param_info =
		get_joinrel_parampathinfo(root,
								  joinrel,
								  outer_path,
								  inner_path,
								  extra->sjinfo,
								  required_outer,
								  &restrict_clauses);
	pathnode->jpath.path.parallel_aware = false;
	pathnode->jpath.path.parallel_safe = joinrel->consider_parallel &&
		outer_path->parallel_safe && inner_path->parallel_safe;
	/* This is a foolish way to estimate parallel_workers, but for now... */
	pathnode->jpath.path.parallel_workers = outer_path->parallel_workers;
	pathnode->jpath.path.pathkeys = pathkeys;
	yb_propagate_fields2(&pathnode->jpath.path.yb_path_info,
						 &outer_path->yb_path_info,
						 &inner_path->yb_path_info);
	pathnode->jpath.jointype = jointype;
	pathnode->jpath.inner_unique = extra->inner_unique;
	pathnode->jpath.outerjoinpath = outer_path;
	pathnode->jpath.innerjoinpath = inner_path;
	pathnode->jpath.joinrestrictinfo = restrict_clauses;
	pathnode->path_mergeclauses = mergeclauses;
	pathnode->outersortkeys = outersortkeys;
	pathnode->innersortkeys = innersortkeys;
	pathnode->outer_presorted_keys = outer_presorted_keys;
	/* pathnode->skip_mark_restore will be set by final_cost_mergejoin */
	/* pathnode->materialize_inner will be set by final_cost_mergejoin */

	final_cost_mergejoin(root, pathnode, workspace, extra);

	if (yb_enable_planner_trace)
	{
		StringInfoData buf;

		initStringInfo(&buf);
		appendStringInfo(&buf, "allocated join path %u", pathnode->jpath.path.ybUniqueId);
		ybTracePath(root, (Path *) pathnode, "allocated join path");
	}

	return pathnode;
}

/*
 * create_hashjoin_path
 *	  Creates a pathnode corresponding to a hash join between two relations.
 *
 * 'joinrel' is the join relation
 * 'jointype' is the type of join required
 * 'workspace' is the result from initial_cost_hashjoin
 * 'extra' contains various information about the join
 * 'outer_path' is the cheapest outer path
 * 'inner_path' is the cheapest inner path
 * 'parallel_hash' to select Parallel Hash of inner path (shared hash table)
 * 'restrict_clauses' are the RestrictInfo nodes to apply at the join
 * 'required_outer' is the set of required outer rels
 * 'hashclauses' are the RestrictInfo nodes to use as hash clauses
 *		(this should be a subset of the restrict_clauses list)
 */
HashPath *
create_hashjoin_path(PlannerInfo *root,
					 RelOptInfo *joinrel,
					 JoinType jointype,
					 JoinCostWorkspace *workspace,
					 JoinPathExtraData *extra,
					 Path *outer_path,
					 Path *inner_path,
					 bool parallel_hash,
					 List *restrict_clauses,
					 Relids required_outer,
					 List *hashclauses)
{
	HashPath   *pathnode = makeNode(HashPath);

	pathnode->jpath.path.pathtype = T_HashJoin;
	pathnode->jpath.path.parent = joinrel;

	if (IsYugaByteEnabled())
	{
		if (yb_enable_planner_trace)
		{
			StringInfoData buf;

			initStringInfo(&buf);
			char		msgBuf[30];

			sprintf(msgBuf, "(UID %u)", ybGetNextUid(root->glob));
			appendStringInfo(&buf, "%s %s", msgBuf, "create_hashjoin_path");
			ereport(DEBUG1, (errmsg("\n%s", buf.data)));
			ybTracePath(root, outer_path, "outer path");
			ybTracePath(root, inner_path, "inner path");
			pfree(buf.data);
		}

		yb_assign_unique_path_node_id(root, (Path *) pathnode);

		pathnode->jpath.path.ybHasProhibitedJoin =
			outer_path->ybHasProhibitedJoin || inner_path->ybHasProhibitedJoin;

		pathnode->jpath.path.ybIsHinted
			= ybFindHintedJoin(root, outer_path->parent->relids, inner_path->parent->relids, false /* do not swap */ );
		/* In either orientation, as in create_nestloop_path(). */
		if (ybFindProhibitedJoin(root, T_HashJoin, joinrel->relids))
		{
			pathnode->jpath.path.ybIsHinted = false;
			pathnode->jpath.path.ybHasProhibitedJoin = true;
		}
	}

	pathnode->jpath.path.pathtarget = joinrel->reltarget;
	pathnode->jpath.path.param_info =
		get_joinrel_parampathinfo(root,
								  joinrel,
								  outer_path,
								  inner_path,
								  extra->sjinfo,
								  required_outer,
								  &restrict_clauses);
	pathnode->jpath.path.parallel_aware =
		joinrel->consider_parallel && parallel_hash;
	pathnode->jpath.path.parallel_safe = joinrel->consider_parallel &&
		outer_path->parallel_safe && inner_path->parallel_safe;
	/* This is a foolish way to estimate parallel_workers, but for now... */
	pathnode->jpath.path.parallel_workers = outer_path->parallel_workers;

	/*
	 * A hashjoin never has pathkeys, since its output ordering is
	 * unpredictable due to possible batching.  XXX If the inner relation is
	 * small enough, we could instruct the executor that it must not batch,
	 * and then we could assume that the output inherits the outer relation's
	 * ordering, which might save a sort step.  However there is considerable
	 * downside if our estimate of the inner relation size is badly off. For
	 * the moment we don't risk it.  (Note also that if we wanted to take this
	 * seriously, joinpath.c would have to consider many more paths for the
	 * outer rel than it does now.)
	 */
	pathnode->jpath.path.pathkeys = NIL;
	yb_propagate_fields2(&pathnode->jpath.path.yb_path_info,
						 &outer_path->yb_path_info,
						 &inner_path->yb_path_info);
	pathnode->jpath.jointype = jointype;
	pathnode->jpath.inner_unique = extra->inner_unique;
	pathnode->jpath.outerjoinpath = outer_path;
	pathnode->jpath.innerjoinpath = inner_path;
	pathnode->jpath.joinrestrictinfo = restrict_clauses;
	pathnode->path_hashclauses = hashclauses;
	/* final_cost_hashjoin will fill in pathnode->num_batches */

	final_cost_hashjoin(root, pathnode, workspace, extra);

	if (yb_enable_planner_trace)
	{
		StringInfoData buf;

		initStringInfo(&buf);
		appendStringInfo(&buf, "allocated join path %u", pathnode->jpath.path.ybUniqueId);
		ybTracePath(root, (Path *) pathnode, "allocated join path");
	}

	return pathnode;
}

/*
 * create_projection_path
 *	  Creates a pathnode that represents performing a projection.
 *
 * 'rel' is the parent relation associated with the result
 * 'subpath' is the path representing the source of data
 * 'target' is the PathTarget to be computed
 */
ProjectionPath *
create_projection_path(PlannerInfo *root,
					   RelOptInfo *rel,
					   Path *subpath,
					   PathTarget *target)
{
	ProjectionPath *pathnode = makeNode(ProjectionPath);
	PathTarget *oldtarget;

	/*
	 * We mustn't put a ProjectionPath directly above another; it's useless
	 * and will confuse create_projection_plan.  Rather than making sure all
	 * callers handle that, let's implement it here, by stripping off any
	 * ProjectionPath in what we're given.  Given this rule, there won't be
	 * more than one.
	 */
	if (IsA(subpath, ProjectionPath))
	{
		ProjectionPath *subpp = (ProjectionPath *) subpath;

		Assert(subpp->path.parent == rel);
		subpath = subpp->subpath;
		Assert(!IsA(subpath, ProjectionPath));
	}

	pathnode->path.pathtype = T_Result;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target;
	pathnode->path.param_info = get_wrapper_parampathinfo(subpath);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe &&
		is_parallel_safe(root, (Node *) target->exprs);
	pathnode->path.parallel_workers = subpath->parallel_workers;
	/* Projection does not change the sort order */
	pathnode->path.pathkeys = subpath->pathkeys;

	yb_propagate_fields(&pathnode->path.yb_path_info,
						&subpath->yb_path_info);

	pathnode->subpath = subpath;

	if (IsYugaByteEnabled() && subpath->ybIsHinted)
	{
		pathnode->path.ybIsHinted = true;
	}
	pathnode->path.ybHasProhibitedJoin = subpath->ybHasProhibitedJoin;

	/*
	 * We might not need a separate Result node.  If the input plan node type
	 * can project, we can just tell it to project something else.  Or, if it
	 * can't project but the desired target has the same expression list as
	 * what the input will produce anyway, we can still give it the desired
	 * tlist (possibly changing its ressortgroupref labels, but nothing else).
	 * Note: in the latter case, create_projection_plan has to recheck our
	 * conclusion; see comments therein.
	 */
	oldtarget = subpath->pathtarget;
	if (is_projection_capable_path(subpath) ||
		equal(oldtarget->exprs, target->exprs))
	{
		/* No separate Result node needed */
		pathnode->dummypp = true;

		/*
		 * Set cost of plan as subpath's cost, adjusted for tlist replacement.
		 */
		pathnode->path.rows = subpath->rows;
		pathnode->path.disabled_nodes = subpath->disabled_nodes;
		pathnode->path.startup_cost = subpath->startup_cost +
			(target->cost.startup - oldtarget->cost.startup);
		pathnode->path.total_cost = subpath->total_cost +
			(target->cost.startup - oldtarget->cost.startup) +
			(target->cost.per_tuple - oldtarget->cost.per_tuple) * subpath->rows;
	}
	else
	{
		/* We really do need the Result node */
		pathnode->dummypp = false;

		/*
		 * The Result node's cost is cpu_tuple_cost per row, plus the cost of
		 * evaluating the tlist.  There is no qual to worry about.
		 */
		pathnode->path.rows = subpath->rows;
		pathnode->path.disabled_nodes = subpath->disabled_nodes;
		pathnode->path.startup_cost = subpath->startup_cost +
			target->cost.startup;
		pathnode->path.total_cost = subpath->total_cost +
			target->cost.startup +
			(cpu_tuple_cost + target->cost.per_tuple) * subpath->rows;
	}

	return pathnode;
}

/*
 * apply_projection_to_path
 *	  Add a projection step, or just apply the target directly to given path.
 *
 * This has the same net effect as create_projection_path(), except that if
 * a separate Result plan node isn't needed, we just replace the given path's
 * pathtarget with the desired one.  This must be used only when the caller
 * knows that the given path isn't referenced elsewhere and so can be modified
 * in-place.
 *
 * If the input path is a GatherPath or GatherMergePath, we try to push the
 * new target down to its input as well; this is a yet more invasive
 * modification of the input path, which create_projection_path() can't do.
 *
 * Note that we mustn't change the source path's parent link; so when it is
 * add_path'd to "rel" things will be a bit inconsistent.  So far that has
 * not caused any trouble.
 *
 * 'rel' is the parent relation associated with the result
 * 'path' is the path representing the source of data
 * 'target' is the PathTarget to be computed
 */
Path *
apply_projection_to_path(PlannerInfo *root,
						 RelOptInfo *rel,
						 Path *path,
						 PathTarget *target)
{
	QualCost	oldcost;

	/*
	 * If given path can't project, we might need a Result node, so make a
	 * separate ProjectionPath.
	 */
	if (!is_projection_capable_path(path))
		return (Path *) create_projection_path(root, rel, path, target);

	/*
	 * We can just jam the desired tlist into the existing path, being sure to
	 * update its cost estimates appropriately.
	 */
	oldcost = path->pathtarget->cost;
	path->pathtarget = target;

	path->startup_cost += target->cost.startup - oldcost.startup;
	path->total_cost += target->cost.startup - oldcost.startup +
		(target->cost.per_tuple - oldcost.per_tuple) * path->rows;

	/*
	 * If the path happens to be a Gather or GatherMerge path, we'd like to
	 * arrange for the subpath to return the required target list so that
	 * workers can help project.  But if there is something that is not
	 * parallel-safe in the target expressions, then we can't.
	 */
	if ((IsA(path, GatherPath) || IsA(path, GatherMergePath)) &&
		is_parallel_safe(root, (Node *) target->exprs))
	{
		/*
		 * We always use create_projection_path here, even if the subpath is
		 * projection-capable, so as to avoid modifying the subpath in place.
		 * It seems unlikely at present that there could be any other
		 * references to the subpath, but better safe than sorry.
		 *
		 * Note that we don't change the parallel path's cost estimates; it
		 * might be appropriate to do so, to reflect the fact that the bulk of
		 * the target evaluation will happen in workers.
		 */
		if (IsA(path, GatherPath))
		{
			GatherPath *gpath = (GatherPath *) path;

			gpath->subpath = (Path *)
				create_projection_path(root,
									   gpath->subpath->parent,
									   gpath->subpath,
									   target);
		}
		else
		{
			GatherMergePath *gmpath = (GatherMergePath *) path;

			gmpath->subpath = (Path *)
				create_projection_path(root,
									   gmpath->subpath->parent,
									   gmpath->subpath,
									   target);
		}
	}
	else if (path->parallel_safe &&
			 !is_parallel_safe(root, (Node *) target->exprs))
	{
		/*
		 * We're inserting a parallel-restricted target list into a path
		 * currently marked parallel-safe, so we have to mark it as no longer
		 * safe.
		 */
		path->parallel_safe = false;
	}

	return path;
}

/*
 * create_set_projection_path
 *	  Creates a pathnode that represents performing a projection that
 *	  includes set-returning functions.
 *
 * 'rel' is the parent relation associated with the result
 * 'subpath' is the path representing the source of data
 * 'target' is the PathTarget to be computed
 */
ProjectSetPath *
create_set_projection_path(PlannerInfo *root,
						   RelOptInfo *rel,
						   Path *subpath,
						   PathTarget *target)
{
	ProjectSetPath *pathnode = makeNode(ProjectSetPath);
	double		tlist_rows;
	ListCell   *lc;

	pathnode->path.pathtype = T_ProjectSet;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target;
	/* For now, assume we are above any joins, so no parameterization */
	pathnode->path.param_info = NULL;
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe &&
		is_parallel_safe(root, (Node *) target->exprs);
	pathnode->path.parallel_workers = subpath->parallel_workers;
	/* Projection does not change the sort order XXX? */
	pathnode->path.pathkeys = subpath->pathkeys;

	yb_propagate_fields(&pathnode->path.yb_path_info,
						&subpath->yb_path_info);
	/*
	 * YB: SRFs can produce multiple rows for each row.
	 * Example: col1, GENERATE_SERIES(1, 1000) produces 1000 rows for each col1.
	 */
	pathnode->path.yb_path_info.yb_uniqkeys = NIL;

	pathnode->subpath = subpath;

	/*
	 * Estimate number of rows produced by SRFs for each row of input; if
	 * there's more than one in this node, use the maximum.
	 */
	tlist_rows = 1;
	foreach(lc, target->exprs)
	{
		Node	   *node = (Node *) lfirst(lc);
		double		itemrows;

		itemrows = expression_returns_set_rows(root, node);
		if (tlist_rows < itemrows)
			tlist_rows = itemrows;
	}

	/*
	 * In addition to the cost of evaluating the tlist, charge cpu_tuple_cost
	 * per input row, and half of cpu_tuple_cost for each added output row.
	 * This is slightly bizarre maybe, but it's what 9.6 did; we may revisit
	 * this estimate later.
	 */
	pathnode->path.disabled_nodes = subpath->disabled_nodes;
	pathnode->path.rows = subpath->rows * tlist_rows;
	pathnode->path.startup_cost = subpath->startup_cost +
		target->cost.startup;
	pathnode->path.total_cost = subpath->total_cost +
		target->cost.startup +
		(cpu_tuple_cost + target->cost.per_tuple) * subpath->rows +
		(pathnode->path.rows - subpath->rows) * cpu_tuple_cost / 2;

	return pathnode;
}

/*
 * create_incremental_sort_path
 *	  Creates a pathnode that represents performing an incremental sort.
 *
 * 'rel' is the parent relation associated with the result
 * 'subpath' is the path representing the source of data
 * 'pathkeys' represents the desired sort order
 * 'presorted_keys' is the number of keys by which the input path is
 *		already sorted
 * 'limit_tuples' is the estimated bound on the number of output tuples,
 *		or -1 if no LIMIT or couldn't estimate
 */
IncrementalSortPath *
create_incremental_sort_path(PlannerInfo *root,
							 RelOptInfo *rel,
							 Path *subpath,
							 List *pathkeys,
							 int presorted_keys,
							 double limit_tuples)
{
	IncrementalSortPath *sort = makeNode(IncrementalSortPath);
	SortPath   *pathnode = &sort->spath;

	pathnode->path.pathtype = T_IncrementalSort;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) sort);
	/* Sort doesn't project, so use source path's pathtarget */
	pathnode->path.pathtarget = subpath->pathtarget;
	pathnode->path.param_info = get_wrapper_parampathinfo(subpath);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe;
	pathnode->path.parallel_workers = subpath->parallel_workers;
	pathnode->path.pathkeys = pathkeys;

	pathnode->subpath = subpath;

	cost_incremental_sort(&pathnode->path,
						  root, pathkeys, presorted_keys,
						  subpath->disabled_nodes,
						  subpath->startup_cost,
						  subpath->total_cost,
						  subpath->rows,
						  subpath->pathtarget->width,
						  0.0,	/* XXX comparison_cost shouldn't be 0? */
						  work_mem, limit_tuples);

	sort->nPresortedCols = presorted_keys;

	return sort;
}

/*
 * create_sort_path
 *	  Creates a pathnode that represents performing an explicit sort.
 *
 * 'rel' is the parent relation associated with the result
 * 'subpath' is the path representing the source of data
 * 'pathkeys' represents the desired sort order
 * 'limit_tuples' is the estimated bound on the number of output tuples,
 *		or -1 if no LIMIT or couldn't estimate
 */
SortPath *
create_sort_path(PlannerInfo *root,
				 RelOptInfo *rel,
				 Path *subpath,
				 List *pathkeys,
				 double limit_tuples)
{
	SortPath   *pathnode = makeNode(SortPath);

	pathnode->path.pathtype = T_Sort;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	/* Sort doesn't project, so use source path's pathtarget */
	pathnode->path.pathtarget = subpath->pathtarget;
	pathnode->path.param_info = get_wrapper_parampathinfo(subpath);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe;
	pathnode->path.parallel_workers = subpath->parallel_workers;

	if (IsYugaByteEnabled() && subpath->ybIsHinted)
	{
		pathnode->path.ybIsHinted = true;
	}
	pathnode->path.ybHasProhibitedJoin = subpath->ybHasProhibitedJoin;

	pathnode->path.pathkeys = pathkeys;

	yb_propagate_fields(&pathnode->path.yb_path_info,
						&subpath->yb_path_info);

	pathnode->subpath = subpath;

	cost_sort(&pathnode->path, root, pathkeys,
			  subpath->disabled_nodes,
			  subpath->total_cost,
			  subpath->rows,
			  subpath->pathtarget->width,
			  0.0,				/* XXX comparison_cost shouldn't be 0? */
			  work_mem, limit_tuples);

	return pathnode;
}

/*
 * create_group_path
 *	  Creates a pathnode that represents performing grouping of presorted input
 *
 * 'rel' is the parent relation associated with the result
 * 'subpath' is the path representing the source of data
 * 'target' is the PathTarget to be computed
 * 'groupClause' is a list of SortGroupClause's representing the grouping
 * 'qual' is the HAVING quals if any
 * 'numGroups' is the estimated number of groups
 */
GroupPath *
create_group_path(PlannerInfo *root,
				  RelOptInfo *rel,
				  Path *subpath,
				  List *groupClause,
				  List *qual,
				  double numGroups)
{
	GroupPath  *pathnode = makeNode(GroupPath);
	PathTarget *target = rel->reltarget;

	pathnode->path.pathtype = T_Group;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target;
	/* For now, assume we are above any joins, so no parameterization */
	pathnode->path.param_info = NULL;
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe;
	pathnode->path.parallel_workers = subpath->parallel_workers;

	if (IsYugaByteEnabled() && subpath->ybIsHinted)
	{
		pathnode->path.ybIsHinted = true;
	}
	pathnode->path.ybHasProhibitedJoin = subpath->ybHasProhibitedJoin;

	/* Group doesn't change sort ordering */
	pathnode->path.pathkeys = subpath->pathkeys;

	yb_propagate_fields(&pathnode->path.yb_path_info, &subpath->yb_path_info);

	pathnode->subpath = subpath;

	pathnode->groupClause = groupClause;
	pathnode->qual = qual;

	cost_group(&pathnode->path, root,
			   list_length(groupClause),
			   numGroups,
			   qual,
			   subpath->disabled_nodes,
			   subpath->startup_cost, subpath->total_cost,
			   subpath->rows);

	/* add tlist eval cost for each output row */
	pathnode->path.startup_cost += target->cost.startup;
	pathnode->path.total_cost += target->cost.startup +
		target->cost.per_tuple * pathnode->path.rows;

	return pathnode;
}

/*
 * create_unique_path
 *	  Creates a pathnode that represents performing an explicit Unique step
 *	  on presorted input.
 *
 * 'rel' is the parent relation associated with the result
 * 'subpath' is the path representing the source of data
 * 'numCols' is the number of grouping columns
 * 'numGroups' is the estimated number of groups
 *
 * The input path must be sorted on the grouping columns, plus possibly
 * additional columns; so the first numCols pathkeys are the grouping columns
 */
UniquePath *
create_unique_path(PlannerInfo *root,
				   RelOptInfo *rel,
				   Path *subpath,
				   int numCols,
				   double numGroups)
{
	UniquePath *pathnode = makeNode(UniquePath);

	pathnode->path.pathtype = T_Unique;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	/* Unique doesn't project, so use source path's pathtarget */
	pathnode->path.pathtarget = subpath->pathtarget;
	pathnode->path.param_info = get_wrapper_parampathinfo(subpath);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe;
	pathnode->path.parallel_workers = subpath->parallel_workers;
	/* Unique doesn't change the input ordering */
	pathnode->path.pathkeys = subpath->pathkeys;

	yb_propagate_fields(&pathnode->path.yb_path_info,
						&subpath->yb_path_info);

	pathnode->subpath = subpath;
	pathnode->numkeys = numCols;

	/*
	 * Charge one cpu_operator_cost per comparison per input tuple. We assume
	 * all columns get compared at most of the tuples.  (XXX probably this is
	 * an overestimate.)
	 */
	pathnode->path.disabled_nodes = subpath->disabled_nodes;
	pathnode->path.startup_cost = subpath->startup_cost;
	pathnode->path.total_cost = subpath->total_cost +
		cpu_operator_cost * subpath->rows * numCols;
	pathnode->path.rows = numGroups;

	return pathnode;
}

/*
 * create_agg_path
 *	  Creates a pathnode that represents performing aggregation/grouping
 *
 * 'rel' is the parent relation associated with the result
 * 'subpath' is the path representing the source of data
 * 'target' is the PathTarget to be computed
 * 'aggstrategy' is the Agg node's basic implementation strategy
 * 'aggsplit' is the Agg node's aggregate-splitting mode
 * 'groupClause' is a list of SortGroupClause's representing the grouping
 * 'qual' is the HAVING quals if any
 * 'aggcosts' contains cost info about the aggregate functions to be computed
 * 'numGroups' is the estimated number of groups (1 if not grouping)
 */
AggPath *
create_agg_path(PlannerInfo *root,
				RelOptInfo *rel,
				Path *subpath,
				PathTarget *target,
				AggStrategy aggstrategy,
				AggSplit aggsplit,
				List *groupClause,
				List *qual,
				const AggClauseCosts *aggcosts,
				double numGroups)
{
	AggPath    *pathnode = makeNode(AggPath);

	pathnode->path.pathtype = T_Agg;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target;
	pathnode->path.param_info = get_wrapper_parampathinfo(subpath);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe;
	pathnode->path.parallel_workers = subpath->parallel_workers;

	if (IsYugaByteEnabled() && subpath->ybIsHinted)
	{
		pathnode->path.ybIsHinted = true;
	}
	pathnode->path.ybHasProhibitedJoin = subpath->ybHasProhibitedJoin;

	if (aggstrategy == AGG_SORTED)
	{
		/*
		 * Attempt to preserve the order of the subpath.  Additional pathkeys
		 * may have been added in adjust_group_pathkeys_for_groupagg() to
		 * support ORDER BY / DISTINCT aggregates.  Pathkeys added there
		 * belong to columns within the aggregate function, so we must strip
		 * these additional pathkeys off as those columns are unavailable
		 * above the aggregate node.
		 */
		if (list_length(subpath->pathkeys) > root->num_groupby_pathkeys)
			pathnode->path.pathkeys = list_copy_head(subpath->pathkeys,
													 root->num_groupby_pathkeys);
		else
			pathnode->path.pathkeys = subpath->pathkeys;	/* preserves order */
	}
	else
		pathnode->path.pathkeys = NIL;	/* output is unordered */
	yb_propagate_fields(&pathnode->path.yb_path_info,
						&subpath->yb_path_info);

	pathnode->subpath = subpath;

	pathnode->aggstrategy = aggstrategy;
	pathnode->aggsplit = aggsplit;
	pathnode->numGroups = numGroups;
	pathnode->transitionSpace = aggcosts ? aggcosts->transitionSpace : 0;
	pathnode->groupClause = groupClause;
	pathnode->qual = qual;

	cost_agg(&pathnode->path, root,
			 aggstrategy, aggcosts,
			 list_length(groupClause), numGroups,
			 qual,
			 subpath->disabled_nodes,
			 subpath->startup_cost, subpath->total_cost,
			 subpath->rows, subpath->pathtarget->width);

	/* add tlist eval cost for each output row */
	pathnode->path.startup_cost += target->cost.startup;
	pathnode->path.total_cost += target->cost.startup +
		target->cost.per_tuple * pathnode->path.rows;

	return pathnode;
}

/*
 * create_groupingsets_path
 *	  Creates a pathnode that represents performing GROUPING SETS aggregation
 *
 * GroupingSetsPath represents sorted grouping with one or more grouping sets.
 * The input path's result must be sorted to match the last entry in
 * rollup_groupclauses.
 *
 * 'rel' is the parent relation associated with the result
 * 'subpath' is the path representing the source of data
 * 'target' is the PathTarget to be computed
 * 'having_qual' is the HAVING quals if any
 * 'rollups' is a list of RollupData nodes
 * 'agg_costs' contains cost info about the aggregate functions to be computed
 */
GroupingSetsPath *
create_groupingsets_path(PlannerInfo *root,
						 RelOptInfo *rel,
						 Path *subpath,
						 List *having_qual,
						 AggStrategy aggstrategy,
						 List *rollups,
						 const AggClauseCosts *agg_costs)
{
	GroupingSetsPath *pathnode = makeNode(GroupingSetsPath);
	PathTarget *target = rel->reltarget;
	ListCell   *lc;
	bool		is_first = true;
	bool		is_first_sort = true;

	/* The topmost generated Plan node will be an Agg */
	pathnode->path.pathtype = T_Agg;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target;
	pathnode->path.param_info = get_wrapper_parampathinfo(subpath);
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe;
	pathnode->path.parallel_workers = subpath->parallel_workers;
	pathnode->subpath = subpath;

	/*
	 * Simplify callers by downgrading AGG_SORTED to AGG_PLAIN, and AGG_MIXED
	 * to AGG_HASHED, here if possible.
	 */
	if (aggstrategy == AGG_SORTED &&
		list_length(rollups) == 1 &&
		((RollupData *) linitial(rollups))->groupClause == NIL)
		aggstrategy = AGG_PLAIN;

	if (aggstrategy == AGG_MIXED &&
		list_length(rollups) == 1)
		aggstrategy = AGG_HASHED;

	/*
	 * Output will be in sorted order by group_pathkeys if, and only if, there
	 * is a single rollup operation on a non-empty list of grouping
	 * expressions.
	 */
	if (aggstrategy == AGG_SORTED && list_length(rollups) == 1)
		pathnode->path.pathkeys = root->group_pathkeys;
	else
		pathnode->path.pathkeys = NIL;

	yb_propagate_fields(&pathnode->path.yb_path_info,
						&subpath->yb_path_info);
	/* YB: Set of unique keys is not preserved. */
	pathnode->path.yb_path_info.yb_uniqkeys = NIL;

	pathnode->aggstrategy = aggstrategy;
	pathnode->rollups = rollups;
	pathnode->qual = having_qual;
	pathnode->transitionSpace = agg_costs ? agg_costs->transitionSpace : 0;

	Assert(rollups != NIL);
	Assert(aggstrategy != AGG_PLAIN || list_length(rollups) == 1);
	Assert(aggstrategy != AGG_MIXED || list_length(rollups) > 1);

	foreach(lc, rollups)
	{
		RollupData *rollup = lfirst(lc);
		List	   *gsets = rollup->gsets;
		int			numGroupCols = list_length(linitial(gsets));

		/*
		 * In AGG_SORTED or AGG_PLAIN mode, the first rollup takes the
		 * (already-sorted) input, and following ones do their own sort.
		 *
		 * In AGG_HASHED mode, there is one rollup for each grouping set.
		 *
		 * In AGG_MIXED mode, the first rollups are hashed, the first
		 * non-hashed one takes the (already-sorted) input, and following ones
		 * do their own sort.
		 */
		if (is_first)
		{
			cost_agg(&pathnode->path, root,
					 aggstrategy,
					 agg_costs,
					 numGroupCols,
					 rollup->numGroups,
					 having_qual,
					 subpath->disabled_nodes,
					 subpath->startup_cost,
					 subpath->total_cost,
					 subpath->rows,
					 subpath->pathtarget->width);
			is_first = false;
			if (!rollup->is_hashed)
				is_first_sort = false;
		}
		else
		{
			Path		sort_path;	/* dummy for result of cost_sort */
			Path		agg_path;	/* dummy for result of cost_agg */

			if (rollup->is_hashed || is_first_sort)
			{
				/*
				 * Account for cost of aggregation, but don't charge input
				 * cost again
				 */
				cost_agg(&agg_path, root,
						 rollup->is_hashed ? AGG_HASHED : AGG_SORTED,
						 agg_costs,
						 numGroupCols,
						 rollup->numGroups,
						 having_qual,
						 0, 0.0, 0.0,
						 subpath->rows,
						 subpath->pathtarget->width);
				if (!rollup->is_hashed)
					is_first_sort = false;
			}
			else
			{
				/* Account for cost of sort, but don't charge input cost again */
				cost_sort(&sort_path, root, NIL, 0,
						  0.0,
						  subpath->rows,
						  subpath->pathtarget->width,
						  0.0,
						  work_mem,
						  -1.0);

				/* Account for cost of aggregation */

				cost_agg(&agg_path, root,
						 AGG_SORTED,
						 agg_costs,
						 numGroupCols,
						 rollup->numGroups,
						 having_qual,
						 sort_path.disabled_nodes,
						 sort_path.startup_cost,
						 sort_path.total_cost,
						 sort_path.rows,
						 subpath->pathtarget->width);
			}

			pathnode->path.disabled_nodes += agg_path.disabled_nodes;
			pathnode->path.total_cost += agg_path.total_cost;
			pathnode->path.rows += agg_path.rows;
		}
	}

	/* add tlist eval cost for each output row */
	pathnode->path.startup_cost += target->cost.startup;
	pathnode->path.total_cost += target->cost.startup +
		target->cost.per_tuple * pathnode->path.rows;

	return pathnode;
}

/*
 * create_minmaxagg_path
 *	  Creates a pathnode that represents computation of MIN/MAX aggregates
 *
 * 'rel' is the parent relation associated with the result
 * 'target' is the PathTarget to be computed
 * 'mmaggregates' is a list of MinMaxAggInfo structs
 * 'quals' is the HAVING quals if any
 */
MinMaxAggPath *
create_minmaxagg_path(PlannerInfo *root,
					  RelOptInfo *rel,
					  PathTarget *target,
					  List *mmaggregates,
					  List *quals)
{
	MinMaxAggPath *pathnode = makeNode(MinMaxAggPath);
	Cost		initplan_cost;
	int			initplan_disabled_nodes = 0;
	ListCell   *lc;

	/* The topmost generated Plan node will be a Result */
	pathnode->path.pathtype = T_Result;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target;
	/* For now, assume we are above any joins, so no parameterization */
	pathnode->path.param_info = NULL;
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = true;	/* might change below */
	pathnode->path.parallel_workers = 0;
	/* Result is one unordered row */
	pathnode->path.rows = 1;
	pathnode->path.pathkeys = NIL;

	yb_propagate_mmagg_fields(&pathnode->path.yb_path_info, mmaggregates);

	pathnode->mmaggregates = mmaggregates;
	pathnode->quals = quals;

	/* Calculate cost of all the initplans, and check parallel safety */
	initplan_cost = 0;
	foreach(lc, mmaggregates)
	{
		MinMaxAggInfo *mminfo = (MinMaxAggInfo *) lfirst(lc);

		initplan_disabled_nodes += mminfo->path->disabled_nodes;
		initplan_cost += mminfo->pathcost;
		if (!mminfo->path->parallel_safe)
			pathnode->path.parallel_safe = false;
	}

	/* add tlist eval cost for each output row, plus cpu_tuple_cost */
	pathnode->path.disabled_nodes = initplan_disabled_nodes;
	pathnode->path.startup_cost = initplan_cost + target->cost.startup;
	pathnode->path.total_cost = initplan_cost + target->cost.startup +
		target->cost.per_tuple + cpu_tuple_cost;

	/*
	 * Add cost of qual, if any --- but we ignore its selectivity, since our
	 * rowcount estimate should be 1 no matter what the qual is.
	 */
	if (quals)
	{
		QualCost	qual_cost;

		cost_qual_eval(&qual_cost, quals, root);
		pathnode->path.startup_cost += qual_cost.startup;
		pathnode->path.total_cost += qual_cost.startup + qual_cost.per_tuple;
	}

	/*
	 * If the initplans were all parallel-safe, also check safety of the
	 * target and quals.  (The Result node itself isn't parallelizable, but if
	 * we are in a subquery then it can be useful for the outer query to know
	 * that this one is parallel-safe.)
	 */
	if (pathnode->path.parallel_safe)
		pathnode->path.parallel_safe =
			is_parallel_safe(root, (Node *) target->exprs) &&
			is_parallel_safe(root, (Node *) quals);

	return pathnode;
}

/*
 * create_windowagg_path
 *	  Creates a pathnode that represents computation of window functions
 *
 * 'rel' is the parent relation associated with the result
 * 'subpath' is the path representing the source of data
 * 'target' is the PathTarget to be computed
 * 'windowFuncs' is a list of WindowFunc structs
 * 'runCondition' is a list of OpExprs to short-circuit WindowAgg execution
 * 'winclause' is a WindowClause that is common to all the WindowFuncs
 * 'qual' WindowClause.runconditions from lower-level WindowAggPaths.
 *		Must always be NIL when topwindow == false
 * 'topwindow' pass as true only for the top-level WindowAgg. False for all
 *		intermediate WindowAggs.
 *
 * The input must be sorted according to the WindowClause's PARTITION keys
 * plus ORDER BY keys.
 */
WindowAggPath *
create_windowagg_path(PlannerInfo *root,
					  RelOptInfo *rel,
					  Path *subpath,
					  PathTarget *target,
					  List *windowFuncs,
					  List *runCondition,
					  WindowClause *winclause,
					  List *qual,
					  bool topwindow)
{
	WindowAggPath *pathnode = makeNode(WindowAggPath);

	/* qual can only be set for the topwindow */
	Assert(qual == NIL || topwindow);

	pathnode->path.pathtype = T_WindowAgg;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target;
	/* For now, assume we are above any joins, so no parameterization */
	pathnode->path.param_info = NULL;
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe;
	pathnode->path.parallel_workers = subpath->parallel_workers;
	/* WindowAgg preserves the input sort order */
	pathnode->path.pathkeys = subpath->pathkeys;

	yb_propagate_fields(&pathnode->path.yb_path_info,
						&subpath->yb_path_info);

	pathnode->subpath = subpath;
	pathnode->winclause = winclause;
	pathnode->qual = qual;
	pathnode->runCondition = runCondition;
	pathnode->topwindow = topwindow;

	/*
	 * For costing purposes, assume that there are no redundant partitioning
	 * or ordering columns; it's not worth the trouble to deal with that
	 * corner case here.  So we just pass the unmodified list lengths to
	 * cost_windowagg.
	 */
	cost_windowagg(&pathnode->path, root,
				   windowFuncs,
				   winclause,
				   subpath->disabled_nodes,
				   subpath->startup_cost,
				   subpath->total_cost,
				   subpath->rows);

	/* add tlist eval cost for each output row */
	pathnode->path.startup_cost += target->cost.startup;
	pathnode->path.total_cost += target->cost.startup +
		target->cost.per_tuple * pathnode->path.rows;

	return pathnode;
}

/*
 * create_setop_path
 *	  Creates a pathnode that represents computation of INTERSECT or EXCEPT
 *
 * 'rel' is the parent relation associated with the result
 * 'leftpath' is the path representing the left-hand source of data
 * 'rightpath' is the path representing the right-hand source of data
 * 'cmd' is the specific semantics (INTERSECT or EXCEPT, with/without ALL)
 * 'strategy' is the implementation strategy (sorted or hashed)
 * 'groupList' is a list of SortGroupClause's representing the grouping
 * 'numGroups' is the estimated number of distinct groups in left-hand input
 * 'outputRows' is the estimated number of output rows
 *
 * leftpath and rightpath must produce the same columns.  Moreover, if
 * strategy is SETOP_SORTED, leftpath and rightpath must both be sorted
 * by all the grouping columns.
 */
SetOpPath *
create_setop_path(PlannerInfo *root,
				  RelOptInfo *rel,
				  Path *leftpath,
				  Path *rightpath,
				  SetOpCmd cmd,
				  SetOpStrategy strategy,
				  List *groupList,
				  double numGroups,
				  double outputRows)
{
	SetOpPath  *pathnode = makeNode(SetOpPath);

	pathnode->path.pathtype = T_SetOp;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = rel->reltarget;
	/* For now, assume we are above any joins, so no parameterization */
	pathnode->path.param_info = NULL;
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		leftpath->parallel_safe && rightpath->parallel_safe;
	pathnode->path.parallel_workers =
		leftpath->parallel_workers + rightpath->parallel_workers;
	/* SetOp preserves the input sort order if in sort mode */
	pathnode->path.pathkeys =
		(strategy == SETOP_SORTED) ? leftpath->pathkeys : NIL;

	yb_propagate_fields2(&pathnode->path.yb_path_info,
						 &leftpath->yb_path_info,
						 &rightpath->yb_path_info);

	pathnode->leftpath = leftpath;
	pathnode->rightpath = rightpath;
	pathnode->cmd = cmd;
	pathnode->strategy = strategy;
	pathnode->groupList = groupList;
	pathnode->numGroups = numGroups;

	/*
	 * Compute cost estimates.  As things stand, we end up with the same total
	 * cost in this node for sort and hash methods, but different startup
	 * costs.  This could be refined perhaps, but it'll do for now.
	 */
	pathnode->path.disabled_nodes =
		leftpath->disabled_nodes + rightpath->disabled_nodes;
	if (strategy == SETOP_SORTED)
	{
		/*
		 * In sorted mode, we can emit output incrementally.  Charge one
		 * cpu_operator_cost per comparison per input tuple.  Like cost_group,
		 * we assume all columns get compared at most of the tuples.
		 */
		pathnode->path.startup_cost =
			leftpath->startup_cost + rightpath->startup_cost;
		pathnode->path.total_cost =
			leftpath->total_cost + rightpath->total_cost +
			cpu_operator_cost * (leftpath->rows + rightpath->rows) * list_length(groupList);

		/*
		 * Also charge a small amount per extracted tuple.  Like cost_sort,
		 * charge only operator cost not cpu_tuple_cost, since SetOp does no
		 * qual-checking or projection.
		 */
		pathnode->path.total_cost += cpu_operator_cost * outputRows;
	}
	else
	{
		Size		hashtablesize;

		/*
		 * In hashed mode, we must read all the input before we can emit
		 * anything.  Also charge comparison costs to represent the cost of
		 * hash table lookups.
		 */
		pathnode->path.startup_cost =
			leftpath->total_cost + rightpath->total_cost +
			cpu_operator_cost * (leftpath->rows + rightpath->rows) * list_length(groupList);
		pathnode->path.total_cost = pathnode->path.startup_cost;

		/*
		 * Also charge a small amount per extracted tuple.  Like cost_sort,
		 * charge only operator cost not cpu_tuple_cost, since SetOp does no
		 * qual-checking or projection.
		 */
		pathnode->path.total_cost += cpu_operator_cost * outputRows;

		/*
		 * Mark the path as disabled if enable_hashagg is off.  While this
		 * isn't exactly a HashAgg node, it seems close enough to justify
		 * letting that switch control it.
		 */
		if (!enable_hashagg)
			pathnode->path.disabled_nodes++;

		/*
		 * Also disable if it doesn't look like the hashtable will fit into
		 * hash_mem.  (Note: reject on equality, to ensure that an estimate of
		 * SIZE_MAX disables hashing regardless of the hash_mem limit.)
		 */
		hashtablesize = EstimateSetOpHashTableSpace(numGroups,
													leftpath->pathtarget->width);
		if (hashtablesize >= get_hash_memory_limit())
			pathnode->path.disabled_nodes++;
	}
	pathnode->path.rows = outputRows;

	return pathnode;
}

/*
 * create_recursiveunion_path
 *	  Creates a pathnode that represents a recursive UNION node
 *
 * 'rel' is the parent relation associated with the result
 * 'leftpath' is the source of data for the non-recursive term
 * 'rightpath' is the source of data for the recursive term
 * 'target' is the PathTarget to be computed
 * 'distinctList' is a list of SortGroupClause's representing the grouping
 * 'wtParam' is the ID of Param representing work table
 * 'numGroups' is the estimated number of groups
 *
 * For recursive UNION ALL, distinctList is empty and numGroups is zero
 */
RecursiveUnionPath *
create_recursiveunion_path(PlannerInfo *root,
						   RelOptInfo *rel,
						   Path *leftpath,
						   Path *rightpath,
						   PathTarget *target,
						   List *distinctList,
						   int wtParam,
						   double numGroups)
{
	RecursiveUnionPath *pathnode = makeNode(RecursiveUnionPath);

	pathnode->path.pathtype = T_RecursiveUnion;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	pathnode->path.pathtarget = target;
	/* For now, assume we are above any joins, so no parameterization */
	pathnode->path.param_info = NULL;
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		leftpath->parallel_safe && rightpath->parallel_safe;
	/* Foolish, but we'll do it like joins for now: */
	pathnode->path.parallel_workers = leftpath->parallel_workers;
	/* RecursiveUnion result is always unsorted */
	pathnode->path.pathkeys = NIL;

	yb_propagate_fields2(&pathnode->path.yb_path_info,
						 &leftpath->yb_path_info,
						 &rightpath->yb_path_info);
	/* YB: Union may introduce duplicate rows. */
	pathnode->path.yb_path_info.yb_uniqkeys = NIL;

	pathnode->leftpath = leftpath;
	pathnode->rightpath = rightpath;
	pathnode->distinctList = distinctList;
	pathnode->wtParam = wtParam;
	pathnode->numGroups = numGroups;

	cost_recursive_union(&pathnode->path, leftpath, rightpath);

	return pathnode;
}

/*
 * create_lockrows_path
 *	  Creates a pathnode that represents acquiring row locks
 *
 * 'rel' is the parent relation associated with the result
 * 'subpath' is the path representing the source of data
 * 'rowMarks' is a list of PlanRowMark's
 * 'epqParam' is the ID of Param for EvalPlanQual re-eval
 */
LockRowsPath *
create_lockrows_path(PlannerInfo *root, RelOptInfo *rel,
					 Path *subpath, List *rowMarks, int epqParam)
{
	LockRowsPath *pathnode = makeNode(LockRowsPath);

	pathnode->path.pathtype = T_LockRows;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	/* LockRows doesn't project, so use source path's pathtarget */
	pathnode->path.pathtarget = subpath->pathtarget;
	/* For now, assume we are above any joins, so no parameterization */
	pathnode->path.param_info = NULL;
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = false;
	pathnode->path.parallel_workers = 0;
	pathnode->path.rows = subpath->rows;

	/*
	 * The result cannot be assumed sorted, since locking might cause the sort
	 * key columns to be replaced with new values.
	 */
	pathnode->path.pathkeys = NIL;

	yb_propagate_fields(&pathnode->path.yb_path_info,
						&subpath->yb_path_info);

	pathnode->subpath = subpath;
	pathnode->rowMarks = rowMarks;
	pathnode->epqParam = epqParam;

	/*
	 * We should charge something extra for the costs of row locking and
	 * possible refetches, but it's hard to say how much.  For now, use
	 * cpu_tuple_cost per row.
	 */
	pathnode->path.disabled_nodes = subpath->disabled_nodes;
	pathnode->path.startup_cost = subpath->startup_cost;
	pathnode->path.total_cost = subpath->total_cost +
		cpu_tuple_cost * subpath->rows;

	return pathnode;
}

/*
 * create_modifytable_path
 *	  Creates a pathnode that represents performing INSERT/UPDATE/DELETE/MERGE
 *	  mods
 *
 * 'rel' is the parent relation associated with the result
 * 'subpath' is a Path producing source data
 * 'operation' is the operation type
 * 'canSetTag' is true if we set the command tag/es_processed
 * 'nominalRelation' is the parent RT index for use of EXPLAIN
 * 'rootRelation' is the partitioned/inherited table root RTI, or 0 if none
 * 'resultRelations' is an integer list of actual RT indexes of target rel(s)
 * 'updateColnosLists' is a list of UPDATE target column number lists
 *		(one sublist per rel); or NIL if not an UPDATE
 * 'withCheckOptionLists' is a list of WCO lists (one per rel)
 * 'returningLists' is a list of RETURNING tlists (one per rel)
 * 'rowMarks' is a list of PlanRowMarks (non-locking only)
 * 'onconflict' is the ON CONFLICT clause, or NULL
 * 'epqParam' is the ID of Param for EvalPlanQual re-eval
 * 'mergeActionLists' is a list of lists of MERGE actions (one per rel)
 * 'mergeJoinConditions' is a list of join conditions for MERGE (one per rel)
 */
ModifyTablePath *
create_modifytable_path(PlannerInfo *root, RelOptInfo *rel,
						Path *subpath,
						CmdType operation, bool canSetTag,
						Index nominalRelation, Index rootRelation,
						List *resultRelations,
						List *updateColnosLists,
						List *withCheckOptionLists, List *returningLists,
						List *rowMarks, OnConflictExpr *onconflict,
						List *mergeActionLists, List *mergeJoinConditions,
						int epqParam)
{
	ModifyTablePath *pathnode = makeNode(ModifyTablePath);

	Assert(operation == CMD_MERGE ||
		   (operation == CMD_UPDATE ?
			list_length(resultRelations) == list_length(updateColnosLists) :
			updateColnosLists == NIL));
	Assert(withCheckOptionLists == NIL ||
		   list_length(resultRelations) == list_length(withCheckOptionLists));
	Assert(returningLists == NIL ||
		   list_length(resultRelations) == list_length(returningLists));

	pathnode->path.pathtype = T_ModifyTable;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	/* pathtarget is not interesting, just make it minimally valid */
	pathnode->path.pathtarget = rel->reltarget;
	/* For now, assume we are above any joins, so no parameterization */
	pathnode->path.param_info = NULL;
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = false;
	pathnode->path.parallel_workers = 0;
	pathnode->path.pathkeys = NIL;

	yb_propagate_fields(&pathnode->path.yb_path_info, &subpath->yb_path_info);

	/*
	 * Compute cost & rowcount as subpath cost & rowcount (if RETURNING)
	 *
	 * Currently, we don't charge anything extra for the actual table
	 * modification work, nor for the WITH CHECK OPTIONS or RETURNING
	 * expressions if any.  It would only be window dressing, since
	 * ModifyTable is always a top-level node and there is no way for the
	 * costs to change any higher-level planning choices.  But we might want
	 * to make it look better sometime.
	 */
	pathnode->path.disabled_nodes = subpath->disabled_nodes;
	pathnode->path.startup_cost = subpath->startup_cost;
	pathnode->path.total_cost = subpath->total_cost;
	if (returningLists != NIL)
	{
		pathnode->path.rows = subpath->rows;

		/*
		 * Set width to match the subpath output.  XXX this is totally wrong:
		 * we should return an average of the RETURNING tlist widths.  But
		 * it's what happened historically, and improving it is a task for
		 * another day.  (Again, it's mostly window dressing.)
		 */
		pathnode->path.pathtarget->width = subpath->pathtarget->width;
	}
	else
	{
		pathnode->path.rows = 0;
		pathnode->path.pathtarget->width = 0;
	}

	pathnode->subpath = subpath;
	pathnode->operation = operation;
	pathnode->canSetTag = canSetTag;
	pathnode->nominalRelation = nominalRelation;
	pathnode->rootRelation = rootRelation;
	pathnode->resultRelations = resultRelations;
	pathnode->updateColnosLists = updateColnosLists;
	pathnode->withCheckOptionLists = withCheckOptionLists;
	pathnode->returningLists = returningLists;
	pathnode->rowMarks = rowMarks;
	pathnode->onconflict = onconflict;
	pathnode->epqParam = epqParam;
	pathnode->mergeActionLists = mergeActionLists;
	pathnode->mergeJoinConditions = mergeJoinConditions;

	return pathnode;
}

/*
 * create_limit_path
 *	  Creates a pathnode that represents performing LIMIT/OFFSET
 *
 * In addition to providing the actual OFFSET and LIMIT expressions,
 * the caller must provide estimates of their values for costing purposes.
 * The estimates are as computed by preprocess_limit(), ie, 0 represents
 * the clause not being present, and -1 means it's present but we could
 * not estimate its value.
 *
 * 'rel' is the parent relation associated with the result
 * 'subpath' is the path representing the source of data
 * 'limitOffset' is the actual OFFSET expression, or NULL
 * 'limitCount' is the actual LIMIT expression, or NULL
 * 'offset_est' is the estimated value of the OFFSET expression
 * 'count_est' is the estimated value of the LIMIT expression
 */
LimitPath *
create_limit_path(PlannerInfo *root, RelOptInfo *rel,
				  Path *subpath,
				  Node *limitOffset, Node *limitCount,
				  LimitOption limitOption,
				  int64 offset_est, int64 count_est)
{
	LimitPath  *pathnode = makeNode(LimitPath);

	pathnode->path.pathtype = T_Limit;
	pathnode->path.parent = rel;
	yb_assign_unique_path_node_id(root, (Path *) pathnode);
	/* Limit doesn't project, so use source path's pathtarget */
	pathnode->path.pathtarget = subpath->pathtarget;
	/* For now, assume we are above any joins, so no parameterization */
	pathnode->path.param_info = NULL;
	pathnode->path.parallel_aware = false;
	pathnode->path.parallel_safe = rel->consider_parallel &&
		subpath->parallel_safe;
	pathnode->path.parallel_workers = subpath->parallel_workers;
	pathnode->path.rows = subpath->rows;
	pathnode->path.disabled_nodes = subpath->disabled_nodes;
	pathnode->path.startup_cost = subpath->startup_cost;
	pathnode->path.total_cost = subpath->total_cost;
	pathnode->path.pathkeys = subpath->pathkeys;
	yb_propagate_fields(&pathnode->path.yb_path_info,
						&subpath->yb_path_info);
	pathnode->subpath = subpath;
	pathnode->limitOffset = limitOffset;
	pathnode->limitCount = limitCount;
	pathnode->limitOption = limitOption;

	if (subpath->ybIsHinted)
	{
		pathnode->path.ybIsHinted = true;
	}
	pathnode->path.ybHasProhibitedJoin = subpath->ybHasProhibitedJoin;

	/*
	 * Adjust the output rows count and costs according to the offset/limit.
	 */
	adjust_limit_rows_costs(&pathnode->path.rows,
							&pathnode->path.startup_cost,
							&pathnode->path.total_cost,
							offset_est, count_est);

	/*
	 * YB: the startup cost of the input may pay for a number of its rows, as
	 * the startup cost of a YB scan pays for the rows of the scan's first
	 * response.  The Limit is then charged only for the rows it reads after
	 * those.
	 */
	if (IsYugaByteEnabled())
		yb_adjust_limit_costs_for_startup_rows(subpath, offset_est, count_est,
											   limitOption,
											   &pathnode->path.startup_cost,
											   &pathnode->path.total_cost);

	return pathnode;
}

/*
 * adjust_limit_rows_costs
 *	  Adjust the size and cost estimates for a LimitPath node according to the
 *	  offset/limit.
 *
 * This is only a cosmetic issue if we are at top level, but if we are
 * building a subquery then it's important to report correct info to the outer
 * planner.
 *
 * When the offset or count couldn't be estimated, use 10% of the estimated
 * number of rows emitted from the subpath.
 *
 * XXX we don't bother to add eval costs of the offset/limit expressions
 * themselves to the path costs.  In theory we should, but in most cases those
 * expressions are trivial and it's just not worth the trouble.
 */
void
adjust_limit_rows_costs(double *rows,	/* in/out parameter */
						Cost *startup_cost, /* in/out parameter */
						Cost *total_cost,	/* in/out parameter */
						int64 offset_est,
						int64 count_est)
{
	double		input_rows = *rows;
	Cost		input_startup_cost = *startup_cost;
	Cost		input_total_cost = *total_cost;

	if (offset_est != 0)
	{
		double		offset_rows;

		if (offset_est > 0)
			offset_rows = (double) offset_est;
		else
			offset_rows = clamp_row_est(input_rows * 0.10);
		if (offset_rows > *rows)
			offset_rows = *rows;
		if (input_rows > 0)
			*startup_cost +=
				(input_total_cost - input_startup_cost)
				* offset_rows / input_rows;
		*rows -= offset_rows;
		if (*rows < 1)
			*rows = 1;
	}

	if (count_est != 0)
	{
		double		count_rows;

		if (count_est > 0)
			count_rows = (double) count_est;
		else
			count_rows = clamp_row_est(input_rows * 0.10);
		if (count_rows > *rows)
			count_rows = *rows;
		if (input_rows > 0)
			*total_cost = *startup_cost +
				(input_total_cost - input_startup_cost)
				* count_rows / input_rows;
		*rows = count_rows;
		if (*rows < 1)
			*rows = 1;
	}
}


/*
 * reparameterize_path
 *		Attempt to modify a Path to have greater parameterization
 *
 * We use this to attempt to bring all child paths of an appendrel to the
 * same parameterization level, ensuring that they all enforce the same set
 * of join quals (and thus that that parameterization can be attributed to
 * an append path built from such paths).  Currently, only a few path types
 * are supported here, though more could be added at need.  We return NULL
 * if we can't reparameterize the given path.
 *
 * Note: we intentionally do not pass created paths to add_path(); it would
 * possibly try to delete them on the grounds of being cost-inferior to the
 * paths they were made from, and we don't want that.  Paths made here are
 * not necessarily of general-purpose usefulness, but they can be useful
 * as members of an append path.
 */
Path *
reparameterize_path(PlannerInfo *root, Path *path,
					Relids required_outer,
					double loop_count)
{
	RelOptInfo *rel = path->parent;

	/* Can only increase, not decrease, path's parameterization */
	if (!bms_is_subset(PATH_REQ_OUTER(path), required_outer))
		return NULL;
	switch (path->pathtype)
	{
		case T_SeqScan:
			return create_seqscan_path(root, rel, required_outer, 0);
		case T_SampleScan:
			return create_samplescan_path(root, rel, required_outer);
		case T_IndexScan:
		case T_IndexOnlyScan:
			{
				IndexPath  *ipath = (IndexPath *) path;
				IndexPath  *newpath = makeNode(IndexPath);

				/*
				 * We can't use create_index_path directly, and would not want
				 * to because it would re-compute the indexqual conditions
				 * which is wasted effort.  Instead we hack things a bit:
				 * flat-copy the path node, revise its param_info, and redo
				 * the cost estimate.
				 */
				memcpy(newpath, ipath, sizeof(IndexPath));
				yb_assign_unique_path_node_id(root, (Path *) newpath);
				newpath->path.param_info =
					get_baserel_parampathinfo(root, rel, required_outer);
				cost_index(newpath, root, loop_count, false);
				return (Path *) newpath;
			}
		case T_BitmapHeapScan:
			{
				BitmapHeapPath *bpath = (BitmapHeapPath *) path;

				return (Path *) create_bitmap_heap_path(root,
														rel,
														bpath->bitmapqual,
														required_outer,
														loop_count, 0);
			}
		case T_YbBitmapTableScan:
			{
				YbBitmapTablePath *bpath = (YbBitmapTablePath *) path;

				return (Path *) create_yb_bitmap_table_path(root,
															rel,
															bpath->bitmapqual,
															required_outer,
															loop_count, 0);
			}
		case T_SubqueryScan:
			{
				SubqueryScanPath *spath = (SubqueryScanPath *) path;
				Path	   *subpath = spath->subpath;
				bool		trivial_pathtarget;

				/*
				 * If existing node has zero extra cost, we must have decided
				 * its target is trivial.  (The converse is not true, because
				 * it might have a trivial target but quals to enforce; but in
				 * that case the new node will too, so it doesn't matter
				 * whether we get the right answer here.)
				 */
				trivial_pathtarget =
					(subpath->total_cost == spath->path.total_cost);

				return (Path *) create_subqueryscan_path(root,
														 rel,
														 subpath,
														 trivial_pathtarget,
														 spath->path.pathkeys,
														 required_outer);
			}
		case T_Result:
			/* Supported only for RTE_RESULT scan paths */
			if (IsA(path, Path))
				return create_resultscan_path(root, rel, required_outer);
			break;
		case T_Append:
			{
				AppendPath *apath = (AppendPath *) path;
				AppendPathInput new_append = {0};
				int			i;
				ListCell   *lc;

				new_append.child_append_relid_sets = apath->child_append_relid_sets;

				/* Reparameterize the children */
				i = 0;
				foreach(lc, apath->subpaths)
				{
					Path	   *spath = (Path *) lfirst(lc);

					spath = reparameterize_path(root, spath,
												required_outer,
												loop_count);
					if (spath == NULL)
						return NULL;
					/* We have to re-split the regular and partial paths */
					if (i < apath->first_partial_path)
						new_append.subpaths = lappend(new_append.subpaths, spath);
					else
						new_append.partial_subpaths = lappend(new_append.partial_subpaths, spath);
					i++;
				}
				return (Path *)
					create_append_path(root, rel, new_append,
									   apath->path.pathkeys, required_outer,
									   apath->path.parallel_workers,
									   apath->path.parallel_aware,
									   -1);
			}
		case T_Material:
			{
				MaterialPath *mpath = (MaterialPath *) path;
				Path	   *spath = mpath->subpath;
				bool		enabled;

				spath = reparameterize_path(root, spath,
											required_outer,
											loop_count);
				if (spath == NULL)
					return NULL;
				enabled =
					(mpath->path.disabled_nodes <= spath->disabled_nodes);
				return (Path *) create_material_path(rel, spath, enabled);
			}
		case T_Memoize:
			{
				MemoizePath *mpath = (MemoizePath *) path;
				Path	   *spath = mpath->subpath;

				spath = reparameterize_path(root, spath,
											required_outer,
											loop_count);
				if (spath == NULL)
					return NULL;
				return (Path *) create_memoize_path(root, rel,
													spath,
													mpath->param_exprs,
													mpath->hash_operators,
													mpath->singlerow,
													mpath->binary_mode,
													mpath->est_calls);
			}
		default:
			break;
	}
	return NULL;
}

/*
 * reparameterize_path_by_child
 * 		Given a path parameterized by the parent of the given child relation,
 * 		translate the path to be parameterized by the given child relation.
 *
 * Most fields in the path are not changed, but any expressions must be
 * adjusted to refer to the correct varnos, and any subpaths must be
 * recursively reparameterized.  Other fields that refer to specific relids
 * also need adjustment.
 *
 * The cost, number of rows, width and parallel path properties depend upon
 * path->parent, which does not change during the translation.  So we need
 * not change those.
 *
 * Currently, only a few path types are supported here, though more could be
 * added at need.  We return NULL if we can't reparameterize the given path.
 *
 * Note that this function can change referenced RangeTblEntries, RelOptInfos
 * and IndexOptInfos as well as the Path structures.  Therefore, it's only safe
 * to call during create_plan(), when we have made a final choice of which Path
 * to use for each RangeTblEntry/RelOptInfo/IndexOptInfo.
 *
 * Keep this code in sync with path_is_reparameterizable_by_child()!
 */
Path *
reparameterize_path_by_child(PlannerInfo *root, Path *path,
							 RelOptInfo *child_rel)
{
	Path	   *new_path;
	ParamPathInfo *new_ppi;
	ParamPathInfo *old_ppi;
	Relids		required_outer;

#define ADJUST_CHILD_ATTRS(node) \
	((node) = (void *) adjust_appendrel_attrs_multilevel(root, \
														 (Node *) (node), \
														 child_rel, \
														 child_rel->top_parent))

#define REPARAMETERIZE_CHILD_PATH(path) \
do { \
	(path) = reparameterize_path_by_child(root, (path), child_rel); \
	if ((path) == NULL) \
		return NULL; \
} while(0)

#define REPARAMETERIZE_CHILD_PATH_LIST(pathlist) \
do { \
	if ((pathlist) != NIL) \
	{ \
		(pathlist) = reparameterize_pathlist_by_child(root, (pathlist), \
													  child_rel); \
		if ((pathlist) == NIL) \
			return NULL; \
	} \
} while(0)

	/*
	 * If the path is not parameterized by the parent of the given relation,
	 * it doesn't need reparameterization.
	 */
	if (!path->param_info ||
		!bms_overlap(PATH_REQ_OUTER(path), child_rel->top_parent_relids))
		return path;

	/*
	 * If possible, reparameterize the given path.
	 *
	 * This function is currently only applied to the inner side of a nestloop
	 * join that is being partitioned by the partitionwise-join code.  Hence,
	 * we need only support path types that plausibly arise in that context.
	 * (In particular, supporting sorted path types would be a waste of code
	 * and cycles: even if we translated them here, they'd just lose in
	 * subsequent cost comparisons.)  If we do see an unsupported path type,
	 * that just means we won't be able to generate a partitionwise-join plan
	 * using that path type.
	 */
	switch (nodeTag(path))
	{
		case T_Path:
			new_path = path;
			ADJUST_CHILD_ATTRS(new_path->parent->baserestrictinfo);
			if (path->pathtype == T_SampleScan)
			{
				Index		scan_relid = path->parent->relid;
				RangeTblEntry *rte;

				/* it should be a base rel with a tablesample clause... */
				Assert(scan_relid > 0);
				rte = planner_rt_fetch(scan_relid, root);
				Assert(rte->rtekind == RTE_RELATION);
				Assert(rte->tablesample != NULL);

				ADJUST_CHILD_ATTRS(rte->tablesample);
			}
			break;

		case T_IndexPath:
			{
				IndexPath  *ipath = (IndexPath *) path;

				ADJUST_CHILD_ATTRS(ipath->indexinfo->indrestrictinfo);
				ADJUST_CHILD_ATTRS(ipath->indexclauses);
				new_path = (Path *) ipath;
			}
			break;

		case T_BitmapHeapPath:
			{
				BitmapHeapPath *bhpath = (BitmapHeapPath *) path;

				ADJUST_CHILD_ATTRS(bhpath->path.parent->baserestrictinfo);
				REPARAMETERIZE_CHILD_PATH(bhpath->bitmapqual);
				new_path = (Path *) bhpath;
			}
			break;

		case T_YbBitmapTablePath:
			{
				YbBitmapTablePath *bhpath = (YbBitmapTablePath *) path;

				ADJUST_CHILD_ATTRS(bhpath->path.parent->baserestrictinfo);
				REPARAMETERIZE_CHILD_PATH(bhpath->bitmapqual);
				new_path = (Path *) bhpath;
			}
			break;

		case T_BitmapAndPath:
			{
				BitmapAndPath *bapath = (BitmapAndPath *) path;

				REPARAMETERIZE_CHILD_PATH_LIST(bapath->bitmapquals);
				new_path = (Path *) bapath;
			}
			break;

		case T_BitmapOrPath:
			{
				BitmapOrPath *bopath = (BitmapOrPath *) path;

				REPARAMETERIZE_CHILD_PATH_LIST(bopath->bitmapquals);
				new_path = (Path *) bopath;
			}
			break;

		case T_ForeignPath:
			{
				ForeignPath *fpath = (ForeignPath *) path;
				ReparameterizeForeignPathByChild_function rfpc_func;

				ADJUST_CHILD_ATTRS(fpath->path.parent->baserestrictinfo);
				if (fpath->fdw_outerpath)
					REPARAMETERIZE_CHILD_PATH(fpath->fdw_outerpath);
				if (fpath->fdw_restrictinfo)
					ADJUST_CHILD_ATTRS(fpath->fdw_restrictinfo);

				/* Hand over to FDW if needed. */
				rfpc_func =
					path->parent->fdwroutine->ReparameterizeForeignPathByChild;
				if (rfpc_func)
					fpath->fdw_private = rfpc_func(root, fpath->fdw_private,
												   child_rel);
				new_path = (Path *) fpath;
			}
			break;

		case T_CustomPath:
			{
				CustomPath *cpath = (CustomPath *) path;

				ADJUST_CHILD_ATTRS(cpath->path.parent->baserestrictinfo);
				REPARAMETERIZE_CHILD_PATH_LIST(cpath->custom_paths);
				if (cpath->custom_restrictinfo)
					ADJUST_CHILD_ATTRS(cpath->custom_restrictinfo);
				if (cpath->methods &&
					cpath->methods->ReparameterizeCustomPathByChild)
					cpath->custom_private =
						cpath->methods->ReparameterizeCustomPathByChild(root,
																		cpath->custom_private,
																		child_rel);
				new_path = (Path *) cpath;
			}
			break;

		case T_NestPath:
			{
				NestPath   *npath = (NestPath *) path;
				JoinPath   *jpath = (JoinPath *) npath;

				REPARAMETERIZE_CHILD_PATH(jpath->outerjoinpath);
				REPARAMETERIZE_CHILD_PATH(jpath->innerjoinpath);
				ADJUST_CHILD_ATTRS(jpath->joinrestrictinfo);
				new_path = (Path *) npath;
			}
			break;

		case T_MergePath:
			{
				MergePath  *mpath = (MergePath *) path;
				JoinPath   *jpath = (JoinPath *) mpath;

				REPARAMETERIZE_CHILD_PATH(jpath->outerjoinpath);
				REPARAMETERIZE_CHILD_PATH(jpath->innerjoinpath);
				ADJUST_CHILD_ATTRS(jpath->joinrestrictinfo);
				ADJUST_CHILD_ATTRS(mpath->path_mergeclauses);
				new_path = (Path *) mpath;
			}
			break;

		case T_HashPath:
			{
				HashPath   *hpath = (HashPath *) path;
				JoinPath   *jpath = (JoinPath *) hpath;

				REPARAMETERIZE_CHILD_PATH(jpath->outerjoinpath);
				REPARAMETERIZE_CHILD_PATH(jpath->innerjoinpath);
				ADJUST_CHILD_ATTRS(jpath->joinrestrictinfo);
				ADJUST_CHILD_ATTRS(hpath->path_hashclauses);
				new_path = (Path *) hpath;
			}
			break;

		case T_AppendPath:
			{
				AppendPath *apath = (AppendPath *) path;

				REPARAMETERIZE_CHILD_PATH_LIST(apath->subpaths);
				new_path = (Path *) apath;
			}
			break;

		case T_MaterialPath:
			{
				MaterialPath *mpath = (MaterialPath *) path;

				REPARAMETERIZE_CHILD_PATH(mpath->subpath);
				new_path = (Path *) mpath;
			}
			break;

		case T_MemoizePath:
			{
				MemoizePath *mpath = (MemoizePath *) path;

				REPARAMETERIZE_CHILD_PATH(mpath->subpath);
				ADJUST_CHILD_ATTRS(mpath->param_exprs);
				new_path = (Path *) mpath;
			}
			break;

		case T_GatherPath:
			{
				GatherPath *gpath = (GatherPath *) path;

				REPARAMETERIZE_CHILD_PATH(gpath->subpath);
				new_path = (Path *) gpath;
			}
			break;

		default:
			/* We don't know how to reparameterize this path. */
			return NULL;
	}

	/*
	 * Adjust the parameterization information, which refers to the topmost
	 * parent. The topmost parent can be multiple levels away from the given
	 * child, hence use multi-level expression adjustment routines.
	 */
	old_ppi = new_path->param_info;
	required_outer =
		adjust_child_relids_multilevel(root, old_ppi->ppi_req_outer,
									   child_rel,
									   child_rel->top_parent);

	/* If we already have a PPI for this parameterization, just return it */
	new_ppi = find_param_path_info(new_path->parent, required_outer);

	/*
	 * If not, build a new one and link it to the list of PPIs. For the same
	 * reason as explained in mark_dummy_rel(), allocate new PPI in the same
	 * context the given RelOptInfo is in.
	 */
	if (new_ppi == NULL)
	{
		MemoryContext oldcontext;
		RelOptInfo *rel = path->parent;

		oldcontext = MemoryContextSwitchTo(GetMemoryChunkContext(rel));

		new_ppi = makeNode(ParamPathInfo);
		new_ppi->ppi_req_outer = bms_copy(required_outer);
		new_ppi->ppi_rows = old_ppi->ppi_rows;
		new_ppi->ppi_clauses = old_ppi->ppi_clauses;
		ADJUST_CHILD_ATTRS(new_ppi->ppi_clauses);
		new_ppi->ppi_serials = bms_copy(old_ppi->ppi_serials);
		rel->ppilist = lappend(rel->ppilist, new_ppi);

		MemoryContextSwitchTo(oldcontext);
	}
	bms_free(required_outer);

	new_path->param_info = new_ppi;

	/*
	 * Adjust the path target if the parent of the outer relation is
	 * referenced in the targetlist. This can happen when only the parent of
	 * outer relation is laterally referenced in this relation.
	 */
	if (bms_overlap(path->parent->lateral_relids,
					child_rel->top_parent_relids))
	{
		new_path->pathtarget = copy_pathtarget(new_path->pathtarget);
		ADJUST_CHILD_ATTRS(new_path->pathtarget->exprs);
	}

	yb_assign_unique_path_node_id(root, new_path);
	return new_path;
}

/*
 * path_is_reparameterizable_by_child
 * 		Given a path parameterized by the parent of the given child relation,
 * 		see if it can be translated to be parameterized by the child relation.
 *
 * This must return true if and only if reparameterize_path_by_child()
 * would succeed on this path.  Currently it's sufficient to verify that
 * the path and all of its subpaths (if any) are of the types handled by
 * that function.  However, subpaths that are not parameterized can be
 * disregarded since they won't require translation.
 */
bool
path_is_reparameterizable_by_child(Path *path, RelOptInfo *child_rel)
{
#define REJECT_IF_PATH_NOT_REPARAMETERIZABLE(path) \
do { \
	if (!path_is_reparameterizable_by_child(path, child_rel)) \
		return false; \
} while(0)

#define REJECT_IF_PATH_LIST_NOT_REPARAMETERIZABLE(pathlist) \
do { \
	if (!pathlist_is_reparameterizable_by_child(pathlist, child_rel)) \
		return false; \
} while(0)

	/*
	 * If the path is not parameterized by the parent of the given relation,
	 * it doesn't need reparameterization.
	 */
	if (!path->param_info ||
		!bms_overlap(PATH_REQ_OUTER(path), child_rel->top_parent_relids))
		return true;

	/*
	 * Check that the path type is one that reparameterize_path_by_child() can
	 * handle, and recursively check subpaths.
	 */
	switch (nodeTag(path))
	{
		case T_Path:
		case T_IndexPath:
			break;

		case T_BitmapHeapPath:
			{
				BitmapHeapPath *bhpath = (BitmapHeapPath *) path;

				REJECT_IF_PATH_NOT_REPARAMETERIZABLE(bhpath->bitmapqual);
			}
			break;

		case T_YbBitmapTablePath:
			{
				YbBitmapTablePath *bhpath = (YbBitmapTablePath *) path;

				REJECT_IF_PATH_NOT_REPARAMETERIZABLE(bhpath->bitmapqual);
			}
			break;

		case T_BitmapAndPath:
			{
				BitmapAndPath *bapath = (BitmapAndPath *) path;

				REJECT_IF_PATH_LIST_NOT_REPARAMETERIZABLE(bapath->bitmapquals);
			}
			break;

		case T_BitmapOrPath:
			{
				BitmapOrPath *bopath = (BitmapOrPath *) path;

				REJECT_IF_PATH_LIST_NOT_REPARAMETERIZABLE(bopath->bitmapquals);
			}
			break;

		case T_ForeignPath:
			{
				ForeignPath *fpath = (ForeignPath *) path;

				if (fpath->fdw_outerpath)
					REJECT_IF_PATH_NOT_REPARAMETERIZABLE(fpath->fdw_outerpath);
			}
			break;

		case T_CustomPath:
			{
				CustomPath *cpath = (CustomPath *) path;

				REJECT_IF_PATH_LIST_NOT_REPARAMETERIZABLE(cpath->custom_paths);
			}
			break;

		case T_NestPath:
		case T_MergePath:
		case T_HashPath:
			{
				JoinPath   *jpath = (JoinPath *) path;

				REJECT_IF_PATH_NOT_REPARAMETERIZABLE(jpath->outerjoinpath);
				REJECT_IF_PATH_NOT_REPARAMETERIZABLE(jpath->innerjoinpath);
			}
			break;

		case T_AppendPath:
			{
				AppendPath *apath = (AppendPath *) path;

				REJECT_IF_PATH_LIST_NOT_REPARAMETERIZABLE(apath->subpaths);
			}
			break;

		case T_MaterialPath:
			{
				MaterialPath *mpath = (MaterialPath *) path;

				REJECT_IF_PATH_NOT_REPARAMETERIZABLE(mpath->subpath);
			}
			break;

		case T_MemoizePath:
			{
				MemoizePath *mpath = (MemoizePath *) path;

				REJECT_IF_PATH_NOT_REPARAMETERIZABLE(mpath->subpath);
			}
			break;

		case T_GatherPath:
			{
				GatherPath *gpath = (GatherPath *) path;

				REJECT_IF_PATH_NOT_REPARAMETERIZABLE(gpath->subpath);
			}
			break;

		default:
			/* We don't know how to reparameterize this path. */
			return false;
	}

	return true;
}

/*
 * reparameterize_pathlist_by_child
 * 		Helper function to reparameterize a list of paths by given child rel.
 *
 * Returns NIL to indicate failure, so pathlist had better not be NIL.
 */
static List *
reparameterize_pathlist_by_child(PlannerInfo *root,
								 List *pathlist,
								 RelOptInfo *child_rel)
{
	ListCell   *lc;
	List	   *result = NIL;

	foreach(lc, pathlist)
	{
		Path	   *path = reparameterize_path_by_child(root, lfirst(lc),
														child_rel);

		if (path == NULL)
		{
			list_free(result);
			return NIL;
		}

		result = lappend(result, path);
	}

	return result;
}

/*
 * pathlist_is_reparameterizable_by_child
 *		Helper function to check if a list of paths can be reparameterized.
 */
static bool
pathlist_is_reparameterizable_by_child(List *pathlist, RelOptInfo *child_rel)
{
	ListCell   *lc;

	foreach(lc, pathlist)
	{
		Path	   *path = (Path *) lfirst(lc);

		if (!path_is_reparameterizable_by_child(path, child_rel))
			return false;
	}

	return true;
}

/*
 * YB: yb_create_unique_path
 *
 * Reuses create_unique_path since that path already provides most of
 * the functionality required.
 */
static UniquePath *
yb_create_unique_path(PlannerInfo *root,
					  RelOptInfo *rel,
					  Path *subpath,
					  int numCols,
					  double numGroups)
{
	UniquePath *pathnode;

	pathnode = create_unique_path(root, rel, subpath, numCols, numGroups);
	/* Typically there aren't many duplicate values. */
	pathnode->path.total_cost = subpath->total_cost + cpu_operator_cost;
	return pathnode;
}

/*
 * YB: yb_create_distinct_index_path
 *
 * A distinct index scan fetches distinct values of the index's prefix. A
 * prefix is a list of leading columns of the 'index' that we want to be
 * distinct.
 *
 * Creating a distinct index scan path is similar to creating a regular index
 * scan path. For this reason, we copy the path 'basepath' and modify it as
 * necessary. We make the following modifications:
 *
 * Prefix Length
 * =============
 * 'yb_distinct_prefixlen' represents the minimal number of columns that can
 * cover the necessary distinct key columns for the scan. We choose a minimal
 * prefix since shorter prefixes are more efficient. This also means that we
 * want to exclude trailing columns that are constant from the prefix. Constants
 * have two key properties that make this possible.
 *
 * a. Constants are included in index clauses. For example, if r2 is equal to
 * 1, r2 = 1 is always an index clause. This means that the clause always seeps
 * past the DISTINCT pushdown operation on the DocDB side. Here, r2 is a range
 * column of the index.
 *
 * b. On top of that, there is at most one distinct value of a constant, i.e.
 * there exists at most one distinct tuple that satisfies the constant
 * constraint for each distinct tuple of other columns. This means that the
 * constant column need not be included in the prefix because any tuple
 * returned by the distinct index scan must satisfy the index conditions.
 * Constant hash columns do not make index conditions.
 * On the other hand, this property does not necessarily hold for other index
 * conditions, say IN queries. For example, a constraint such as r2 IN (0, 1)
 * cannot eliminate r2 from the prefix since there can be two distinct values of
 * r2 that satisfy the constraint. And distinct values of r1 cannot pick up
 * both values of r2. Here, r1 and r2 are leading range columns of the index.
 *
 * Furthermore, DocDB requires that the prefix length be at least 1 in
 * range-partitioned tables and at least the number of hash columns in hash
 * partitioned tables. If the prefix length is zero because all the columns
 * are constant, we stick a unique node on top of the path to pick at most
 * one tuple from the scan.
 *
 * Cost
 * ====
 * Under the YB cost model the copy is costed anew by yb_cost_index, which
 * reads the prefix length off the path and models the scan's skip loop: one
 * row read and one skip per prefix group, with seek-forward standing in for
 * the skip's seek when groups are small.  Its row estimate is the number of
 * groups that yield a row.  Under the legacy cost model the regular scan's
 * run cost is scaled down by the ratio of distinct groups to rows.
 *
 * Unique Node
 * ===========
 * We discussed a few scenarios where we add a Unique node on top when all
 * the columns are constant. However, we also require one when the
 * distinct index scan itself may return duplicate values. This can happen when
 * the table is range-partitioned. A distinct index scan only removes duplicate
 * values within a tablet. See the long comment inside the function for
 * examples and further details.
 *
 * Uniqkeys
 * ========
 * Uniqkeys represents the collective set of expressions that is distinct for
 * the distinct index scan. These keys are pivotal to prove whether the
 * distinct index scan is distinct enough for the query. The set of uniqkeys
 * must include all trailing constant columns even though they are not part of
 * the prefix, because all the unique columns are necessary to prove that the
 * keys required by the query are distinct. On the other hand, when all the
 * columns are constant, we do not include the leading column even though it is
 * part of the prefix, since the unique node on top ensures that the constant
 * columns are distinct.
 *
 * Here, we use a separate set of keys instead of using pathkeys directly.
 * DISTINCT possesses some key properties that makes such an approach
 * attractive.
 *
 * First, DISTINCT on a superset of distinct keys requested by the query
 * produces at least all the required data for the final result.
 * Example: SELECT DISTINCT r1, r2 includes all the rows produced by
 * 			SELECT DISTINCT r2
 * On the other hand, only prefixes of sort keys can be assumed sorted.
 * Example: When tuples are sorted by r1, r2, they are also sorted by r1
 * 			but not r2.
 * This difference has an important implication: prefix based distinct index
 * scans are not just useful for DISTINCT operations on prefixes but also
 * arbitrary subsets of index key columns.
 *
 * Second, DISTINCT can permute its columns without changing the result.
 * Example: Tuples ordered by r1, r2 are not equivalent to tuples ordered by
 * r2, r1. However, DISTINCT r1, r2 is equivalent to DISTINCT r2, r1. The
 * columns simply have to be rearranged.
 * Having a separate list of keys lets us avoid being held back by pathkeys
 * machinery that prevents us from making such inferences.
 *
 * Third, DISTINCT can distribute more easily than sort.
 * Example: DISTINCT t1.r, t2.r FROM t1, t2 is, in many cases, same as
 * 			(DISTINCT r FROM t1), (DISTINCT r FROM t2)
 * Unlike pathkeys, uniqkeys can be propagated across joins using a union
 * of the uniqkeys of the constituent relations (bar some exceptions).
 *
 * 'index' is the index on which the distinct index scan is performed.
 * 'basepath' is the index scan path that is being modified to perform a
 * 			distinct index scan. The path is copied before modification.
 * 'yb_distinct_prefixlen' is the prefix length, in columns, of the distinct
 * 			index scan. This value is sent to DocDB as a scan parameter.
 * 'yb_distinct_nkeys' is the number of pathkeys corresponding to the distinct
 * 			prefix.
 * 'loop_count' is the number of repetitions of the scan, as for
 * 			create_index_path.
 *
 * Returns a polymorphic path.
 * - either a bare distinct index scan path
 * - or a UniquePath on top of a distinct index scan path
 */
Path *
yb_create_distinct_index_path(PlannerInfo *root,
							  IndexOptInfo *index,
							  IndexPath *basepath,
							  int yb_distinct_prefixlen,
							  int yb_distinct_nkeys,
							  double loop_count)
{
	IndexPath  *pathnode = makeNode(IndexPath);
	Cardinality	numDistinctRows;
	bool		ignore_prefix_for_uniqkeys;

	/*
	 * XXX: Memcpy'ing the index scan path the same way it is done in the
	 * reparameterize_path function.
	 */
	memcpy(pathnode, basepath, sizeof(IndexPath));
	yb_assign_unique_path_node_id(root, (Path *) pathnode);

	/*
	 * Adjust prefix length appropriately.
	 * Prefix length must be at least max(1, index->nhashcolumns).
	 * Input prefix length is zero => all referenced columns are constant.
	 */
	Assert(yb_distinct_prefixlen >= 0);
	ignore_prefix_for_uniqkeys = false;
	if (yb_distinct_prefixlen == 0)
	{
		Assert(index->nhashcolumns > 0 || yb_distinct_nkeys == 0);
		yb_distinct_prefixlen = 1;
		ignore_prefix_for_uniqkeys = true;
	}
	if (yb_distinct_prefixlen < index->nhashcolumns)
		yb_distinct_prefixlen = index->nhashcolumns;
	pathnode->yb_index_path_info.yb_distinct_prefixlen = yb_distinct_prefixlen;

	/*
	 * Compute the set of uniqkeys.
	 * Ignore prefix when all columns are constant.
	 */
	pathnode->path.yb_path_info.yb_uniqkeys =
		yb_get_uniqkeys(index,
						ignore_prefix_for_uniqkeys ? 0 : yb_distinct_prefixlen);

	/*
	 * A range-partitioned index whose prefix misses some of the pathkeys
	 * gets no Unique node on top (see below), so DocDB may return duplicate
	 * rows from different tablets and the path has no uniqkeys.  Clear them
	 * before the costing, which reads them.
	 */
	if (index->nhashcolumns == 0 && yb_distinct_nkeys < 0)
		pathnode->path.yb_path_info.yb_uniqkeys = NIL;

	/* Estimate cost. */
	if (IsYugaByteEnabled() &&
		yb_enable_base_scans_cost_model &&
		index->relam == LSM_AM_OID)
	{
		yb_cost_index(pathnode, root, loop_count, false /* partial_path */ );
		numDistinctRows = pathnode->path.rows;
	}
	else
	{
		List	   *prefixExprs = NIL;
		ListCell   *lc;
		int			i = 0;
		Selectivity selectivity;
		double		run_cost;

		foreach(lc, index->indextlist)
		{
			TargetEntry *tle;

			if (i >= yb_distinct_prefixlen)
				break;

			tle = (TargetEntry *) lfirst(lc);
			prefixExprs = lappend(prefixExprs, tle->expr);
			i++;
		}
		pathnode->path.rows = clamp_row_est(pathnode->path.rows);
		numDistinctRows = estimate_num_groups(root,
											  prefixExprs,
											  pathnode->path.rows,
											  NULL,
											  NULL);
		selectivity = ((Cost) numDistinctRows) / ((Cost) pathnode->path.rows);

		run_cost = pathnode->path.total_cost - pathnode->path.startup_cost;
		run_cost *= selectivity;
		pathnode->path.total_cost = pathnode->path.startup_cost + run_cost;
		pathnode->path.rows = numDistinctRows;
		pathnode->indextotalcost *= selectivity;
		pathnode->indexselectivity *= selectivity;
	}

	Assert(yb_distinct_prefixlen >= index->nhashcolumns);
	/*
	 * DocDB may return duplicate rows from different tablets.
	 * So, attach an upper unique node in that case.
	 *
	 * The decision to stick a Unique node is subtler than it looks.
	 * Here are a few examples for further understanding.
	 * h = hash column, r = range column.
	 *
	 * 1. SELECT DISTINCT r2
	 * 	  This is an example where a distinct index scan works well but
	 * 	  still insufficient. The planner further DISTINCT'ifies the column
	 * 	  using either sort or agg methods.
	 * 	  As a consequence, a Unique node on top is not very helpful.
	 * 	  More importantly, the pathkey corresponding to r2 is not part of
	 * 	  this pathnode's pathkeys since column r2 is not a prefix.
	 *
	 * 2. SELECT DISTINCT r1, r2, r3 WHERE r1 = r2
	 * 	  This is another tricky example. The prefix length here is 3 since
	 * 	  all the keys r1, r2, r3 must be DISTINCT. However, after filtering
	 * 	  r1 and r2 are the same, requiring the Unique node only DISTINCTify
	 * 	  r1 and r3. This is represented by a prefix of pathnode's pathkeys
	 * 	  corresponding to the DISTINCT prefix requested.
	 * 	  'yb_distinct_nkeys' represents precisely this.
	 *
	 * 3. SELECT DISTINCT h1, h2 WHERE h1 IN (0, 1) AND h2 IN (0, 1)
	 * 	  Easy case. YB's LSM indexes support IN clauses natively,
	 * 	  so the corresponding pathkeys are readily available.
	 * 	  However, do not stick a unique node on top since hash columns
	 * 	  seperate keys across the tablets cleanly unlike range columns.
	 *
	 * 4. SELECT DISTINCT h1, h2, r1
	 * 	  Almost easy. Even though the query selects a range column, a hash
	 * 	  prefix is sufficient to cleanly separate the keys.
	 * 	  Again, a Unique node is not necessary in this case.
	 *
	 * 5. SELECT DISTINCT r2 WHERE r2 = 1
	 * 	  yb_distinct_nkeys == 0. In this case all tuples are equal to 1.
	 * 	  Hence, 0 or 1 tuples are returned with a unique node on top.
	 *
	 * 6. SELECT DISTINCT h1, h2 WHERE h1 = 1 AND h2 = 1
	 * 	  No unique node necessary.
	 *
	 * Informal correctness argument:
	 * - There exists at least one hash column => No unique node necessary.
	 * 	 i.e. Unique Node => nhashcolumns == 0.
	 * - yb_distinct_nkeys < 0 => Keys missing from prefix.
	 * 	 At least one key missing from prefix => No unique node necessary
	 * 	 because the keys are not sufficiently distinct for the query anyway.
	 * 	 i.e. Unique Node => yb_distinct_nkeys >= 0.
	 * Hence, a unique node is unnecessary when there are hash columns or
	 * when some keys are missing from the prefix. For simplicity, the above
	 * argument excluded the degenerate case where all the referenced columns
	 * are constant, in which case we do add a unique node.
	 */
	if (index->nhashcolumns == 0)
	{
		/* Range partitioned */
		if (yb_distinct_nkeys >= 0)
			/* pathkeys available. Can use UniquePath here. */
			return (Path *)
				yb_create_unique_path(root, index->rel, (Path *) pathnode,
									  yb_distinct_nkeys, numDistinctRows);
	}

	return (Path *) pathnode;
}

/*
 * Assign a unique id to the Path.
 */
void
yb_assign_unique_path_node_id(PlannerInfo *root, Path *path)
{
	/*
	 * Need to check if root is NULL. One would think this is never the case.
	 * An example of when it is NULL is when an Append path is created from
	 * set_dummy_rel_pathlist((). mark_dummy_rel() also creates an Append path
	 * without a PlannerInfo instance.
	 */
	if (root == NULL && path->parent != NULL)
	{
		root = path->parent->ybRoot;
	}

	if (root != NULL && root->glob != NULL)
	{
		path->ybUniqueId = ybGetNextNodeUid(root->glob);

		if (root->glob->ybHintedUids != NIL && ybIsHintedUid(root->glob, path->ybUniqueId))
		{
			path->ybHasHintedUid = true;
		}
	}
}

/*
 * Propagate YugabyteDB fields through a SubqueryScanPath.
 *
 * SubqueryScanPath crosses a namespace boundary:
 * fields represented in the subquery's terms must be translated to
 * the outer query.
 */
static void
yb_propagate_subqueryscan_fields(YbPathInfo *parent_fields, RelOptInfo *rel,
								 Path *subpath)
{
	if (!IsYugaByteEnabled())
		return;

	if (subpath->yb_path_info.yb_uniqkeys == NIL)
		return;

	parent_fields->yb_uniqkeys =
		yb_convert_subquery_uniqkeys(rel,
									 subpath->yb_path_info.yb_uniqkeys,
									 make_tlist_from_pathtarget(subpath->pathtarget));
}

/*
 * yb_get_partitioned_parampathinfo
 *		Get the ParamPathInfo of an Append over subpaths of a partitioned rel
 *		from get_baserel_parampathinfo, with the subpaths' batched outer rels
 *		and batch groups.
 */
static ParamPathInfo *
yb_get_partitioned_parampathinfo(PlannerInfo *root, RelOptInfo *rel,
								 List *subpaths, Relids required_outer)
{
	ParamPathInfo *ppi;

	if (subpaths)
	{
		List	   *groups = NIL;
		ListCell   *l;

		Assert(yb_has_same_batching_reqs(subpaths));

		root->yb_cur_batched_relids =
			YB_PATH_REQ_OUTER_BATCHED((Path *) linitial(subpaths));

		/*
		 * The parent's movable clauses can miss a group that a child's index
		 * condition batches on, and children can batch different clauses, so
		 * pass on the union of the children's groups.
		 */
		foreach(l, subpaths)
			groups = list_concat(groups,
								 YB_PATH_BATCHED_GROUPS((Path *) lfirst(l)));
		root->yb_cur_batched_groups = groups;
	}

	ppi = get_baserel_parampathinfo(root, rel, required_outer);
	root->yb_cur_batched_relids = NULL;
	root->yb_cur_batched_groups = NIL;

	return ppi;
}

/*
 * yb_adjust_limit_costs_for_startup_rows
 *	  Redo the costs of adjust_limit_rows_costs() for an input whose startup
 *	  cost pays for some of its rows (yb_path_startup_rows), and add what the
 *	  input's nested loops cost more for the rows that the Limit reads.
 *
 * As in adjust_limit_rows_costs(), the Limit is charged the share of the
 * input's run cost that corresponds to the rows it reads.  Unlike
 * adjust_limit_rows_costs(), only the part of the run cost that is spread
 * evenly over all rows (yb_path_even_run_cost) is shared out in that way.
 * The rest is the cost of the rows after the ones the startup cost pays for,
 * so its share is taken of those later rows (yb_path_run_cost_for_rows).  A
 * Limit whose offset and count the startup cost's rows cover reads none of
 * the later rows and is charged none of that part.  For an input whose
 * startup cost pays for none of its rows, the later rows are all of the
 * rows, so the share is taken as in adjust_limit_rows_costs() unless the
 * input reads its rows in batches (yb_path_storage_rows).  The share stays
 * as adjust_limit_rows_costs() has it for an input whose startup cost pays
 * for all of its rows.
 *
 * Unlike adjust_limit_rows_costs(), the rows that the Limit reads include
 * the row that a Limit WITH TIES reads past its count.
 *
 * Neither share holds what the inner sides of the input's nested loops cost
 * more for the loops' first rows than for all of their rows, so that cost is
 * added for every input (yb_first_rows_extra_cost).
 */
static void
yb_adjust_limit_costs_for_startup_rows(Path *subpath,
									   int64 offset_est, int64 count_est,
									   LimitOption limitOption,
									   Cost *startup_cost, Cost *total_cost)
{
	double		input_rows = subpath->rows;
	Cardinality startup_rows = yb_path_startup_rows(subpath);
	double		offset_rows = 0;
	double		count_rows;

	if (!yb_enable_base_scans_cost_model)
		return;

	if (offset_est != 0)
	{
		if (offset_est > 0)
			offset_rows = (double) offset_est;
		else
			offset_rows = clamp_row_est(input_rows * 0.10);
		if (offset_rows > input_rows)
			offset_rows = input_rows;
	}

	count_rows = input_rows - offset_rows;
	if (count_est != 0)
	{
		double		limit_rows;

		if (count_est > 0)
			limit_rows = (double) count_est;
		else
			limit_rows = clamp_row_est(input_rows * 0.10);
		if (limit_rows < count_rows)
			count_rows = limit_rows;
	}

	/*
	 * A Limit WITH TIES reads at least one row past its count to find where
	 * the ties end, and that row can come from a later response than the
	 * rows of the count.
	 */
	if (limitOption == LIMIT_OPTION_WITH_TIES &&
		offset_rows + count_rows < input_rows)
		count_rows += 1;

	if (startup_rows >= input_rows)
	{
		*startup_cost += yb_first_rows_extra_cost(subpath, offset_rows);
		*total_cost += yb_first_rows_extra_cost(subpath,
												offset_rows + count_rows);
	}
	else
	{
		/*
		 * As in adjust_limit_rows_costs(), the startup cost is charged for
		 * the rows that the Limit skips and not for the first row that the
		 * Limit returns.  A nested loop's startup cost already includes the
		 * startup cost of its first inner scan, and a row's share of the
		 * nested loop's run cost holds a share of the startup costs of the
		 * later inner scans, so charging the first returned row as well
		 * would add the startup cost of an inner scan that the row does not
		 * need.
		 */
		*startup_cost = subpath->startup_cost +
			yb_path_run_cost_for_rows(subpath, offset_rows);
		*total_cost = subpath->startup_cost +
			yb_path_run_cost_for_rows(subpath, offset_rows + count_rows);
	}
}

/*
 * yb_compare_hint_rank
 *		Rank path1 against path2 by the hints, ahead of the disabled-node count
 *		and cost: -1 if path1 ranks first, +1 if path2 does, 0 if the hints do
 *		not decide.
 *
 * A path forced by UID ranks first, a path using a join the hints prohibit
 * ranks last, and between those a hinted path ranks ahead of an unhinted one,
 * however many nodes each has disabled.  The ranking must stay a strict order
 * ahead of the disabled count, not an exception carved out by it: add_path()
 * keeps only the winner of each pairwise comparison, so a ranking with a cycle
 * lets the order in which paths arrive pick the plan.
 * add_path_precheck() cannot see these flags, so hinted join candidates skip
 * it (see yb_skip_join_precheck()) and reach add_path().
 */
static int
yb_compare_hint_rank(Path *path1, Path *path2)
{
	if (!IsYugaByteEnabled() || path1->parent == NULL ||
		path2->parent == NULL ||
		path1->parent->reloptkind != path2->parent->reloptkind)
		return 0;

	if (path1->ybHasHintedUid != path2->ybHasHintedUid)
		return path1->ybHasHintedUid ? -1 : 1;
	if (path1->ybHasProhibitedJoin != path2->ybHasProhibitedJoin)
		return path1->ybHasProhibitedJoin ? 1 : -1;
	if (path1->ybIsHinted != path2->ybIsHinted)
		return path1->ybIsHinted ? -1 : 1;
	return 0;
}
