/*--------------------------------------------------------------------------------------------------
 *
 * ybplan.c
 *	  Utilities for YugaByte scan.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
 * in compliance with the License.  You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software distributed under the License
 * is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
 * or implied.  See the License for the specific language governing permissions and limitations
 * under the License.
 *
 * src/backend/optimizer/util/ybplan.c
 *
 *--------------------------------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "access/relation.h"
#include "access/sysattr.h"
#include "access/tupdesc.h"
#include "catalog/partition.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "catalog/pg_yb_catalog_version.h"
#include "catalog/yb_catalog_version.h"
#include "executor/ybExpr.h"
#include "nodes/bitmapset.h"
#include "nodes/execnodes.h"
#include "nodes/makefuncs.h"
#include "nodes/nodes.h"
#include "nodes/parsenodes.h"
#include "nodes/pathnodes.h"
#include "nodes/plannodes.h"
#include "nodes/primnodes.h"
#include "nodes/print.h"
#include "optimizer/clauses.h"
#include "optimizer/optimizer.h"
#include "optimizer/plancat.h"
#include "optimizer/ybplan.h"
#include "parser/parsetree.h"
#include "pg_yb_utils.h"
#include "utils/array.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "utils/typcache.h"
#include "utils/uuid.h"
#include "yb/yql/pggate/ybc_pggate.h"

/*
 * A mapping between columns and their position/index on the col_info_list.
 * The keys in the map are a zero-indexed version of the column's attr number.
 * The values are the position/index of the columns in the col_info_list of the
 * update metadata.
 * This structure allows us to sort the columns arbitrarily, while retaining the
 * ability to access them in constant time, given an attribute number.
 *
 * The number of elements in the map is equal to the number of columns that may
 * be potentially modified by the update query.
 */
typedef size_t *YbAttrToColIdxMap;

static void YbUpdateComputeIndexColumnReferences(const Relation rel,
												 const Bitmapset *maybe_modified_cols,
												 const YbAttrToColIdxMap map,
												 YbUpdateAffectedEntities *affected_entities,
												 YbSkippableEntities *skip_entities,
												 int *nentities);

static void YbUpdateComputeForeignKeyColumnReferences(const Relation rel,
													  const List *fkeylist,
													  const Bitmapset *maybe_modified_cols,
													  const YbAttrToColIdxMap map,
													  YbUpdateAffectedEntities *affected_entities,
													  YbSkippableEntities *skip_entities,
													  bool is_referencing_rel,
													  int *nentities);

/*
 * Check if statement can be implemented by a single request to the DocDB.
 *
 * An insert, update, or delete command makes one or more write requests to
 * the DocDB to apply the changes, and may also make read requests to find
 * the target row, its id, current values, etc. Complex expressions (e.g.
 * subqueries, stored functions) may also make requests to DocDB.
 *
 * Typically multiple requests require a transaction to maintain consistency.
 * However, if the command is about to make single write request, it is OK to
 * skip the transaction. The ModifyTable plan node makes one write request per
 * row it fetches from its subplans, therefore the key criteria of single row
 * modify is a single Result plan node in the ModifyTable's plans list.
 * Plain Result plan node produces exactly one row without making requests to
 * the DocDB, unless it has a subplan or complex expressions to evaluate.
 *
 * Full list of the conditions we check here:
 *  - there is only one target table;
 *  - ON CONFLICT is not used, except for DO NOTHING when IOC pushdown is
 *    possible;
 *  - there is no init plan;
 *  - there is only one source plan, which is a simple form of Result;
 *  - all expressions in the Result's target list and in the returning list are
 *    simple, that means they do not need to access the DocDB.
 *
 * Additionally, during execution we will also check:
 *  - not in transaction block;
 *  - is a single-plan execution;
 *  - target table has no triggers to fire;
 *  - target table has no indexes to update;
 *  - ON CONFLICT DO NOTHING uses IOC pushdown.
 * And if all are true we will execute this op as a single-row transaction
 * rather than a distributed transaction.
 */
static bool
ModifyTableIsSingleRowWrite(ModifyTable *modifyTable)
{
	/* Support INSERT, UPDATE, and DELETE. */
	if (modifyTable->operation != CMD_INSERT &&
		modifyTable->operation != CMD_UPDATE &&
		modifyTable->operation != CMD_DELETE)
		return false;

	/* Multi-relation implies multi-shard. */
	if (list_length(modifyTable->resultRelations) != 1)
		return false;

	/* ON CONFLICT clause may require another write request */
	if (modifyTable->onConflictAction != ONCONFLICT_NONE &&
		!(modifyTable->onConflictAction == ONCONFLICT_NOTHING &&
		  modifyTable->ybInsertOnConflictPushdownPossible))
		return false;

	/* Init plan execution would require request(s) to DocDB */
	if (modifyTable->plan.initPlan != NIL)
		return false;

	Plan	   *plan = outerPlan(&modifyTable->plan);

	/*
	 * Only Result plan without a subplan produces single tuple without making
	 * DocDB requests
	 */
	if (!IsA(plan, Result) || outerPlan(plan))
		return false;

	/* Complex expressions in the target list may require DocDB requests */
	if (YbIsTransactionalExpr((Node *) plan->targetlist))
		return false;

	/* Same for the returning expressions */
	if (YbIsTransactionalExpr((Node *) modifyTable->returningLists))
		return false;

	/* If all our checks passed return true */
	return true;
}

bool
YBCIsSingleRowModify(PlannedStmt *pstmt)
{
	if (pstmt->planTree && IsA(pstmt->planTree, ModifyTable))
	{
		ModifyTable *node = castNode(ModifyTable, pstmt->planTree);

		return ModifyTableIsSingleRowWrite(node);
	}

	return false;
}

/*
 * The plan carries one statement-level IOC pushdown hint, so plans with
 * multiple target relations are excluded.  The executor makes the final
 * eligibility decision for the sole target relation.
 */
static RangeTblEntry *
YbGetSingleModifytableTargetRte(PlannerInfo *root, ModifyTable *node)
{
	Index		rti;
	RangeTblEntry *rte;

	if (list_length(node->resultRelations) != 1)
		return NULL;

	rti = linitial_int(node->resultRelations);
	rte = planner_rt_fetch(rti, root);
	Assert(rte != NULL && rte->rtekind == RTE_RELATION);

	return rte;
}

/*
 * A Result without an outer plan produces at most one row without reading from
 * DocDB.  At plan time, only validate the shape of the arbiter list; the
 * executor verifies that an explicitly specified arbiter is the target
 * relation's primary key.
 */
static bool
YbIocDoNothingPushdownPossible(ModifyTable *node)
{
	Plan	   *source = outerPlan(&node->plan);

	if (!IsA(source, Result) || outerPlan(source))
		return false;

	return (node->arbiterIndexes == NIL ||
			list_length(node->arbiterIndexes) == 1);
}

/*
 * Check the requirements specific to DO UPDATE pushdown.  This action is not
 * supported yet.
 */
static bool
YbIocDoUpdatePushdownPossible(ModifyTable *node)
{
	return false;
}

/*
 * Produce a plan-time hint based on the action's pushdown setting and the
 * statement and plan shape.  The executor combines this hint with checks that
 * require the opened target relation, such as its primary key, secondary
 * indexes, and triggers, before selecting pushdown.
 *
 * Partitioned targets are excluded for now because their relation-specific
 * eligibility can only be decided after tuple routing identifies the leaf
 * partition.
 *
 * The executor also rechecks YbIsIocPushdownEnabled() so that execution
 * honors the current setting even when reusing a cached plan.
 */
bool
YbIocPushdownPossible(PlannerInfo *root, ModifyTable *node)
{
	if (node->operation != CMD_INSERT ||
		!YbIsIocPushdownEnabled(node->onConflictAction))
		return false;

	RangeTblEntry *rte = YbGetSingleModifytableTargetRte(root, node);

	if (rte == NULL)
		return false;

	if (rte->relkind != RELKIND_RELATION)
		return false;

	switch (node->onConflictAction)
	{
		case ONCONFLICT_NOTHING:
			return YbIocDoNothingPushdownPossible(node);
		case ONCONFLICT_UPDATE:
			return YbIocDoUpdatePushdownPossible(node);
		default:
			return false;
	}

	return false;
}

/*
 * Returns true if provided Bitmapset of attribute numbers
 * matches the primary key attribute numbers of the relation.
 * Expects YBGetFirstLowInvalidAttributeNumber to be subtracted from attribute numbers.
 */
bool
YBCAllPrimaryKeysProvided(Relation rel, Bitmapset *attrs)
{
	if (bms_is_empty(attrs))
	{
		/*
		 * If we don't explicitly check for empty attributes it is possible
		 * for this function to improperly return true. This is because in the
		 * case where a table does not have any primary key attributes we will
		 * use a hidden RowId column which is not exposed to the PG side, so
		 * both the YB primary key attributes and the input attributes would
		 * appear empty and would be equal, even though this is incorrect as
		 * the YB table has the hidden RowId primary key column.
		 */
		return false;
	}

	Bitmapset  *primary_key_attrs = YBGetTablePrimaryKeyBms(rel);

	/* Verify the sets are the same. */
	return bms_equal(attrs, primary_key_attrs);
}

/*
 * is_index_only_attribute_nums
 *		Check if all column attribute numbers from the list are available from
 *		the index described by the indexinfo.
 *
 * 		It is necessary for the caller to validate that the colrefs are
 *		referring to the same index as the indexinfo.
 */
bool
is_index_only_attribute_nums(List *colrefs, IndexOptInfo *indexinfo,
							 bool bitmapindex)
{
	ListCell   *lc;
	int			ncols = indexinfo->ncolumns - indexinfo->yb_num_decoded_pk_cols;

	foreach(lc, colrefs)
	{
		bool		found = false;
		YbExprColrefDesc *colref = castNode(YbExprColrefDesc, lfirst(lc));

		for (int i = 0; i < ncols; i++)
		{
			if (colref->attno == indexinfo->indexkeys[i])
			{
				/*
				 * If index key can not return, it does not have actual value
				 * to evaluate the expression.
				 */
				if (indexinfo->canreturn[i])
				{
					found = true;
					break;
				}
				/*
				 * Special case for LSM bitmap index scans: in Yugabyte, these
				 * indexes claim they cannot return if they are a primary index.
				 * Generally it is simpler for primary indexes to pushdown their
				 * conditions at the table level, rather than the index level.
				 * Primary indexes don't need to first request ybctids, and then
				 * request rows matching the ybctids.
				 *
				 * However, bitmap index scans benefit from pushing down
				 * conditions to the index (whether its primary or secondary),
				 * because they collect ybctids from both. If we can filter
				 * out more ybctids earlier, it reduces network costs and the
				 * size of the ybctid bitmap.
				 */
				else if (IsYugaByteEnabled() && bitmapindex &&
						 indexinfo->relam == LSM_AM_OID)
				{
					Relation	index;

					index = RelationIdGetRelation(indexinfo->indexoid);
					bool		is_primary = index->rd_index->indisprimary;

					RelationClose(index);

					if (is_primary)
					{
						found = true;
						break;
					}
				}

				return false;
			}
		}
		if (!found)
			return false;
	}
	return true;
}

/*
 * yb_extract_pushdown_quals
 *	  Distribute the clauses of a RestrictInfo list, as the actual clauses or
 *	  as the RestrictInfos ('actual_clauses'),
 * 	  between three groups:
 *	  - local_quals - conditions not eligible for pushdown. They are evaluated
 *	  on the Postgres side on the rows fetched from DocDB;
 *	  - rel_remote_quals - conditions to pushdown with the request to the main
 *	  scanned relation. In the case of sequential scan or index only scan
 *	  the DocDB table or DocDB index respectively is the main (and only)
 *	  scanned relation, so the function returns only two groups;
 *	  - idx_remote_quals - conditions to pushdown with the request to the
 *	  secondary (index) relation. Used with the index scan on a secondary
 *	  index, and caller must provide IndexOptInfo record for the index.
 *	  - rel_colrefs, idx_colrefs are columns referenced by respective
 *	  rel_remote_quals or idx_remote_quals.
 *	  The output parameters local_quals, rel_remote_quals, rel_colrefs must
 *	  point to valid lists. The output parameters idx_remote_quals and
 *	  idx_colrefs may be NULL if the indexinfo is NULL.
 *    - relid is the OID of the relation being scanned.
 *
 * Note - If you are modifying this function, consider changing
 * function yb_extract_pushdown_clauses_from_index_predicate as well.
 */
static void
yb_extract_pushdown_quals(List *restrictinfo_list,
						  IndexOptInfo *indexinfo, bool bitmapindex,
						  bool actual_clauses,
						  List **local_quals, List **rel_remote_quals,
						  List **rel_colrefs, List **idx_remote_quals,
						  List **idx_colrefs, Oid relid,
						  Bitmapset *non_pushable_attnums)
{
	ListCell   *lc;

	foreach(lc, restrictinfo_list)
	{
		RestrictInfo *ri = lfirst_node(RestrictInfo, lc);
		Node	   *qual = actual_clauses ? (Node *) ri->clause : (Node *) ri;
		List	   *colrefs = NIL;

		/* ignore pseudoconstants */
		if (ri->pseudoconstant)
			continue;

		bool		pushable = YbCanPushdownExpr(ri->clause, &colrefs, relid);

		/*
		 * If clause was found pushable before, that shouldn't change.
		 * Opposite is possible, join condition may be moved to inner and have
		 * outer references replaced with Params.
		 */
		Assert(!ri->yb_pushable || pushable);

		/*
		 * If the filter clause involves a decoded PK
		 * column, disable pushdown.
		 */
		if (pushable && non_pushable_attnums)
		{
			ListCell   *lc2;

			foreach(lc2, colrefs)
			{
				YbExprColrefDesc *colref =
					castNode(YbExprColrefDesc, lfirst(lc2));

				if (bms_is_member(colref->attno, non_pushable_attnums))
				{
					pushable = false;
					break;
				}
			}
		}

		if (!pushable)
			*local_quals = lappend(*local_quals, qual);
		/*
		 * If there are both main and secondary (index) relations,
		 * determine one to pushdown the condition. It is more efficient
		 * to apply filter earlier, so prefer index, if it has all the
		 * necessary columns.
		 */
		else if (indexinfo == NULL ||
				 !is_index_only_attribute_nums(colrefs, indexinfo, bitmapindex))
		{
			*rel_colrefs = list_concat(*rel_colrefs, colrefs);
			*rel_remote_quals = lappend(*rel_remote_quals, qual);
		}
		else
		{
			*idx_colrefs = list_concat(*idx_colrefs, colrefs);
			*idx_remote_quals = lappend(*idx_remote_quals, qual);
		}
	}
}

/*
 * yb_extract_pushdown_clauses
 *	  The groups of yb_extract_pushdown_quals() as actual clauses, for
 *	  building the quals of a plan node.
 */
void
yb_extract_pushdown_clauses(List *restrictinfo_list,
							IndexOptInfo *indexinfo, bool bitmapindex,
							List **local_quals, List **rel_remote_quals,
							List **rel_colrefs, List **idx_remote_quals,
							List **idx_colrefs, Oid relid,
							Bitmapset *non_pushable_attnums)
{
	yb_extract_pushdown_quals(restrictinfo_list, indexinfo, bitmapindex,
							  true,	/* actual_clauses */
							  local_quals, rel_remote_quals, rel_colrefs,
							  idx_remote_quals, idx_colrefs, relid,
							  non_pushable_attnums);
}

/*
 * yb_extract_pushdown_restrictinfos
 *	  The groups of yb_extract_pushdown_quals() as RestrictInfos, for
 *	  estimating their selectivity: clauselist_selectivity() applies extended
 *	  statistics to RestrictInfos only.
 */
void
yb_extract_pushdown_restrictinfos(List *restrictinfo_list,
								  IndexOptInfo *indexinfo, bool bitmapindex,
								  List **local_quals, List **rel_remote_quals,
								  List **rel_colrefs, List **idx_remote_quals,
								  List **idx_colrefs, Oid relid,
								  Bitmapset *non_pushable_attnums)
{
	yb_extract_pushdown_quals(restrictinfo_list, indexinfo, bitmapindex,
							  false, /* actual_clauses */
							  local_quals, rel_remote_quals, rel_colrefs,
							  idx_remote_quals, idx_colrefs, relid,
							  non_pushable_attnums);
}

/*
 * yb_extract_pushdown_clauses_from_index_predicate
 *	  This functions extracts pushdown clauses from an index's predicate or
 *	  expression list. This function is intended to be used in the context of
 *	  index backfills where the pushable quals are pushed down to the main table
 *	  (and not the index). Therefore this function does not populate index
 *	  quals.
 *
 * Note - If you are modifying this function, consider changing
 * function yb_extract_pushdown_quals as well.
 */
void
yb_extract_pushdown_clauses_from_index_predicate(List *expr_list, List **local_quals,
												 List **rel_remote_quals, List **rel_colrefs,
												 Oid relid)
{
	ListCell   *lc;

	foreach(lc, expr_list)
	{
		Expr	   *expr = (Expr *) lfirst(lc);
		List	   *colrefs = NIL;
		bool		pushable = YbCanPushdownExpr(expr, &colrefs, relid);

		if (!pushable)
			*local_quals = lappend(*local_quals, expr);
		else
		{
			*rel_colrefs = list_concat(*rel_colrefs, colrefs);
			*rel_remote_quals = lappend(*rel_remote_quals, expr);
		}
	}
}

static YbUpdateAffectedEntities *
YbInitUpdateAffectedEntities(Relation rel, int nfields, int maxentities)
{
	YbUpdateAffectedEntities *affected_entities = makeNode(YbUpdateAffectedEntities);

	affected_entities->col_info_list =
		palloc0(nfields * (sizeof(struct YbUpdateColInfo)));

	/*
	 * There is a possibility that not all the entities in maxentities will be
	 * affected by the update. However, we allocate the extra space here to
	 * avoid doing multiple allocations. We can also realloc to shrink the
	 * space later, but that probably isn't worth the hassle.
	 */
	affected_entities->entity_list =
		palloc0(maxentities * sizeof(struct YbUpdateEntity));

	return affected_entities;
}

YbSkippableEntities *
YbInitSkippableEntities(List *no_update_index_list)
{
	YbSkippableEntities *skip_entities = makeNode(YbSkippableEntities);

	skip_entities->index_list = no_update_index_list;
	return skip_entities;
}

void
YbCopySkippableEntities(YbSkippableEntities *dst,
						const YbSkippableEntities *src)
{
	YbClearSkippableEntities(dst);
	if (src == NULL)
		return;

	dst->index_list = list_copy(src->index_list);
	dst->referencing_fkey_list = list_copy(src->referencing_fkey_list);
	dst->referenced_fkey_list = list_copy(src->referenced_fkey_list);
}

/* ----------------------------------------------------------------
 * YbAddEntityToSkipList
 *
 * Function to add the given entity to the appropriate skip list based on its
 * type.
 * ----------------------------------------------------------------
 */
void
YbAddEntityToSkipList(YbSkippableEntityType etype, Oid oid,
					  YbSkippableEntities *skip_entities)
{
	List	  **skip_list;

	switch (etype)
	{
		case SKIP_PRIMARY_KEY:
			/* Nothing to be done here */
			return;
		case SKIP_SECONDARY_INDEX:
			skip_list = &(skip_entities->index_list);
			break;
		case SKIP_REFERENCING_FKEY:
			skip_list = &(skip_entities->referencing_fkey_list);
			break;
		case SKIP_REFERENCED_FKEY:
			skip_list = &(skip_entities->referenced_fkey_list);
			break;
		default:
			elog(ERROR, "Unsupported update entity type: %d", etype);
			return;
	}

	*skip_list = lappend_oid(*skip_list, oid);
}

/* ----------------------------------------------------------------
 * YbClearSkippableEntities
 *
 * Function to clear the contents of YbSkippableEntities.
 * Note - This does not free the memory associated with YbSkippableEntities
 * struct itself.
 * ----------------------------------------------------------------
 */
void
YbClearSkippableEntities(YbSkippableEntities *skip_entities)
{
	if (!skip_entities)
		return;

	list_free(skip_entities->index_list);
	skip_entities->index_list = NIL;
	list_free(skip_entities->referencing_fkey_list);
	skip_entities->referencing_fkey_list = NIL;
	list_free(skip_entities->referenced_fkey_list);
	skip_entities->referenced_fkey_list = NIL;
}

static YbAttrToColIdxMap
YbInitAttrToIdxMap(const Relation rel, const Bitmapset *maybe_modified_cols,
				   size_t maxcols)
{
	/*
	 * Construct a map between the attnum of a column to its position in a list
	 * of potentially modified columns. Account for the fact that attnums are
	 * 1-indexed and are offset by 'YBFirstLowInvalidAttributeNumber' or
	 * 'FirstLowInvalidHeapAttributeNumber' in the bitmapset.
	 */
	YbAttrToColIdxMap attr_to_idx_map = palloc0(maxcols * (sizeof(size_t)));
	size_t		idx = 0;
	int			bms_idx = -1;

	while ((bms_idx = bms_next_member(maybe_modified_cols, bms_idx)) >= 0)
	{
		attr_to_idx_map[YBBmsIndexToAttnum(rel, bms_idx)] = idx;
		++idx;
	}

	return attr_to_idx_map;
}

static void
YbInitUpdateEntity(YbUpdateAffectedEntities *affected_entities, size_t idx,
				   Oid oid, YbSkippableEntityType etype)
{
	affected_entities->entity_list[idx].oid = oid;
	affected_entities->entity_list[idx].etype = etype;
}

/* ----------------------------------------------------------------
 * YbAddColumnReference
 *
 * Function to record the fact the given entity references the given column.
 * The bitmapset index of the column is converted into a zero-indexed number
 * (colattr - 1) so that the relationship can be recorded in a zero-indexed
 * array of columns.
 *
 * ----------------------------------------------------------------
 */
static void
YbAddColumnReference(const Relation rel,
					 YbUpdateAffectedEntities *affected_entities,
					 YbAttrToColIdxMap map, int bms_idx, size_t ref_entity_idx)
{
	size_t		idx = map[YBBmsIndexToAttnum(rel, bms_idx)];
	struct YbUpdateColInfo *col_info = &affected_entities->col_info_list[idx];

	col_info->attnum = bms_idx;
	col_info->entity_refs =
		lappend_int(col_info->entity_refs, (int) ref_entity_idx);
}

/* ----------------------------------------------------------------
 * YbConsiderColumnAndEntityForUpdate
 *
 * Function to record the relationship between unique pairs of (entity, column)
 * in the context of an UPDATE query.
 *
 * ----------------------------------------------------------------
 */
static void
YbConsiderColumnAndEntityForUpdate(const Relation rel,
								   YbUpdateAffectedEntities *affected_entities,
								   YbAttrToColIdxMap map, AttrNumber colattr,
								   Oid oid, YbSkippableEntityType etype,
								   int *nentities)
{
	/*
	 * Check if the entity has already been inserted by a previous column
	 * that references the entity. If not, add the entity to the list.
	 */
	if (!(*nentities) || affected_entities->entity_list[*nentities - 1].oid != oid)
	{
		YbInitUpdateEntity(affected_entities, *nentities, oid, etype);
		++(*nentities);
	}

	YbAddColumnReference(rel, affected_entities, map, colattr, *nentities - 1);
}

static void
YbLogUpdateMatrix(const YbUpdateAffectedEntities *affected_entities)
{
	if (log_min_messages[MyBackendType] >= DEBUG1)
		return;

	const int	nfields = YB_UPDATE_AFFECTED_ENTITIES_NUM_FIELDS(affected_entities);

	if (!nfields)
	{
		elog(DEBUG2, "No columns benefit from update optimization");
		return;
	}

	const int	nentities = YB_UPDATE_AFFECTED_ENTITIES_NUM_ENTITIES(affected_entities);

	if (!nentities)
	{
		elog(DEBUG2, "No entities benefit from update optimization");
		return;
	}

	int			length,
				prev_len,
				val_len,
				header_len;

	val_len = Max(nfields * 2, 10);
	header_len = Max(nfields * 3, 10);

	char	   *vals = (char *) palloc0(val_len * sizeof(char));
	char	   *headers = (char *) palloc0(header_len * sizeof(char));

	/* Print headers */
	headers[0] = '-';
	headers[1] = '\t';
	prev_len = 2;				/* for '-\t' chars */
	for (int j = 0; j < nfields; j++)
	{
		AttrNumber	attnum = affected_entities->col_info_list[j].attnum;

		/* Check if the column is populated */
		if (!attnum)
			break;
		length = snprintf(NULL, 0, "\t%d", attnum);
		snprintf(&headers[prev_len], length + 1, "\t%d", attnum);
		prev_len += length;
	}

	elog(DEBUG2, "Update matrix: rows represent OID of entities, columns represent attnum of cols");
	elog(DEBUG2, "%s", headers);

	/* Print body */
	for (int i = 0; i < nentities; i++)
	{
		for (int j = 0; j < nfields; j++)
		{
			/* Check if the column is populated */
			if (!affected_entities->col_info_list[j].attnum)
				break;
			vals[j * 2] =
				YbBitMatrixGetValue(&affected_entities->matrix, j, i) ? 'Y' : '-';
			vals[j * 2 + 1] = '\t';
		}

		elog(DEBUG2, "%d\t%s", affected_entities->entity_list[i].oid, vals);
	}

	pfree(headers);
	pfree(vals);
}

/* ----------------------------------------------------------------
 * YbGetMaybeModifiedCols - Pessimistically computes a bitmapset of columns
 * that the given query has the potential to modify.
 *
 * This function is invoked at planning time, so the only information used to
 * construct this list is a bitmapset of columns that we have permission to
 * update for the given query, and whether the relation has any before row
 * triggers.
 * ----------------------------------------------------------------
 */
static Bitmapset *
YbGetMaybeModifiedCols(Relation rel, Bitmapset *update_attrs)
{
	TupleDesc	desc = RelationGetDescr(rel);

	/*
	 * A BEFORE ROW UPDATE trigger could have modified any of the columns in the
	 * tuple. In such a case, we do not eliminate any column from consideration
	 * in this stage.
	 * TODO(kramanathan) - Account for disabled triggers. This is not very hard
	 * to do, but it involves refactoring code in trigger.c so that it can be
	 * imported at planning time. Vanilla postgres does most of its trigger
	 * checks at execution time.
	 */
	if (rel->trigdesc && rel->trigdesc->trig_update_before_row)
	{
		Bitmapset  *maybe_modified_cols = NULL;
		const AttrNumber offset = YBGetFirstLowInvalidAttributeNumber(rel);

		for (int idx = 0; idx < desc->natts; ++idx)
		{
			const FormData_pg_attribute *attdesc = TupleDescAttr(desc, idx);
			const AttrNumber bms_idx = attdesc->attnum - offset;

			maybe_modified_cols = bms_add_member(maybe_modified_cols, bms_idx);
		}

		return maybe_modified_cols;
	}

	/*
	 * Fetch a list of columns on which we have permission to do updates
	 * as the targetlist in the plan is not accurate.
	 */
	return bms_copy(update_attrs);
}

/*
 * YbQsortCompareColRefsList -- Comparator function to sort columns in
 * decreasing order of the number of entities referencing the column.
 */
static int
YbQsortCompareColRefsList(const void *a, const void *b)
{
	const struct YbUpdateColInfo *acol_info = (const struct YbUpdateColInfo *) a;
	const struct YbUpdateColInfo *bcol_info = (const struct YbUpdateColInfo *) b;

	if (acol_info == NULL || acol_info->entity_refs == NULL)
		return 1;

	if (bcol_info == NULL || bcol_info->entity_refs == NULL)
		return -1;

	return acol_info->entity_refs->length > bcol_info->entity_refs->length ? -1 : 1;
}

static void
YbPopulateUpdateMatrix(YbUpdateAffectedEntities *affected_entities,
					   int nentities,
					   int nfields)
{
	YbInitBitMatrix(&affected_entities->matrix, nfields, nentities);

	ListCell   *refCell;

	for (int field_idx = 0; field_idx < nfields; field_idx++)
	{
		foreach(refCell, affected_entities->col_info_list[field_idx].entity_refs)
		{
			YbBitMatrixSetValue(&affected_entities->matrix, field_idx,
								lfirst_int(refCell), true /* value */ );
		}
	}

	YbLogUpdateMatrix(affected_entities);
}

/* ----------------------------------------------------------------
 * YbComputeAffectedEntitiesForRelation
 *
 * Computes a list of entities (indexes, foreign keys, etc.) that may be
 * affected by the given ModifyTable (update) plan. This information is used
 * during the execution of the statement to determine if bookkeeping operations
 * on a subset of these entities can be skipped, thus reducing the amount of
 * work done by the system. This function is invoked at planning time so that
 * the results can be cached and reused in prepared statements.
 *
 * The list of entities examined are those that can trigger a request to the
 * storage layer. Scenarios where this may have happen include the following:
 * - Primary Key updates
 * - Secondary Index updates
 * - Foreign Key Constraints (both as a 'referencing' relation and as a
 *   'referenced' relation)
 * - Uniqueness Constraints (implemented as secondary indexes)
 *
 * Other types of constraints do not benefit from this optimization because
 * they are either:
 * - Not pushed down and thus do not need this optimization, such as
 *   CHECK constraints (OR)
 * - Not supported, such as exclusion contraints (#3944) and constraint
 *   triggers (#1709). Re-evaluate when implemented.
 *
 * ----------------------------------------------------------------
 */
YbUpdateAffectedEntities *
YbComputeAffectedEntitiesForRelation(ModifyTable *modifyTable,
									 const Relation rel,
									 Bitmapset *update_attrs)
{
	/* Fetch a list of candidate entities that may be impacted by the update. */
	List	   *fkeylist = copyObject(RelationGetFKeyList(rel));
	List	   *fkeyreflist = YbRelationGetFKeyReferencedByList(rel);

	const int	maxentities = (list_length(rel->rd_indexlist) +
							   (rel->rd_pkindex != InvalidOid ? 1 : 0) +
							   (fkeylist ? fkeylist->length : 0) +
							   (fkeyreflist ? fkeyreflist->length : 0));

	/* If there are no entities that benefit from the optimization, skip it */
	if (!maxentities)
		return NULL;

	Bitmapset  *maybe_modified_cols = YbGetMaybeModifiedCols(rel, update_attrs);
	const int	nfields = bms_num_members(maybe_modified_cols);
	YbUpdateAffectedEntities *affected_entities = YbInitUpdateAffectedEntities(rel,
																			   nfields,
																			   maxentities);

	TupleDesc	desc = RelationGetDescr(rel);
	YbAttrToColIdxMap map = YbInitAttrToIdxMap(rel, maybe_modified_cols,
											   desc->natts + 1);

	int			nentities = 0;

	/*
	 * Compute a list of indexes (primary or secondary) that potentially need to
	 * be updated.
	 */
	YbUpdateComputeIndexColumnReferences(rel, maybe_modified_cols, map,
										 affected_entities,
										 modifyTable->yb_skip_entities,
										 &nentities);

	/* Compute a list of affected 'referencing' foreign key constraints */
	YbUpdateComputeForeignKeyColumnReferences(rel, fkeylist,
											  maybe_modified_cols, map,
											  affected_entities,
											  modifyTable->yb_skip_entities,
											  true /* is_referencing_rel */ ,
											  &nentities);

	/* Compute a list of affected 'referenced' foreign key constraints */
	YbUpdateComputeForeignKeyColumnReferences(rel, fkeyreflist,
											  maybe_modified_cols, map,
											  affected_entities,
											  modifyTable->yb_skip_entities,
											  false /* is_referencing_rel */ ,
											  &nentities);

	Assert(nentities <= maxentities);

	/*
	 * Sort the columns in descending order of the number of entities that
	 * reference them.
	 */
	qsort(affected_entities->col_info_list /* what to sort? */ ,
		  nfields /* how many? */ ,
		  sizeof(struct YbUpdateColInfo) /* how is it stored? */ ,
		  YbQsortCompareColRefsList) /* how to sort? */ ;

	/* Finally create the update matrix */
	YbPopulateUpdateMatrix(affected_entities, nentities, nfields);

	pfree(map);
	bms_free(maybe_modified_cols);
	list_free(fkeyreflist);
	list_free(fkeylist);

	return affected_entities;
}

/* ----------------------------------------------------------------
 * YbUpdateComputeIndexColumnReferences
 *
 * Note - At first glance, this function may seem rather similar to
 * 'has_applicable_indices' in createplan.c. However, the two functions serve
 * orthogonal purposes:
 * has_applicable_indices - Primary purpose is to determine if the given update
 * query can be executed as a non-distributed transaction. When the columns
 * being updated are not part of any index, then the index need not be updated.
 * If no index needs to be updated, and all updated rows in the main table are
 * part of the same shard/tablet, then the query can be executed as a
 * non-distributed transaction (assuming all other conditions are satisfied).
 * A side effect of this computation is that we now know which indexes are not
 * updated as a part of the query. This is the 'no_update_index_list' which is
 * now a part of YbSkippableEntities.
 *
 * YbUpdateComputeIndexColumnReferences - This function is executed only when
 * we know that the query will be executed as a distributed transaction. For
 * each index that is NOT a part of the 'no_update_index_list', this function
 * computes which columns of the index maybe potentially updated.
 * If all the columns of an index are identical in the old and new tuples, the
 * update of the index can be skipped. This function does not distinguish
 * between the key and non-key columns of an index.
 * ----------------------------------------------------------------
 */
static void
YbUpdateComputeIndexColumnReferences(const Relation rel,
									 const Bitmapset *maybe_modified_cols,
									 const YbAttrToColIdxMap map,
									 YbUpdateAffectedEntities *affected_entities,
									 YbSkippableEntities *skip_entities,
									 int *nentities)
{
	bool		pk_maybe_modified = false;

	/*
	 * Add the primary key to the head of the entity list so that it gets
	 * evaluated first.
	 */
	if (RelationGetPrimaryKeyIndex(rel, false) != InvalidOid)
	{
		Bitmapset  *pkbms = RelationGetIndexAttrBitmap(rel,
													   INDEX_ATTR_BITMAP_PRIMARY_KEY);
		int			attnum = -1;

		while ((attnum = bms_next_member(pkbms, attnum)) >= 0)
		{
			if (bms_is_member(attnum, maybe_modified_cols))
			{
				YbConsiderColumnAndEntityForUpdate(rel, affected_entities, map,
												   attnum, rel->rd_pkindex,
												   SKIP_PRIMARY_KEY, nentities);
				pk_maybe_modified = true;
			}
		}

		if (!pk_maybe_modified)
			YbAddEntityToSkipList(SKIP_PRIMARY_KEY, rel->rd_pkindex,
								  skip_entities);
	}

	List *index_list = RelationGetIndexList(rel);
	ListCell   *lc = NULL;

	foreach(lc, index_list)
	{
		Oid			index_oid = lfirst_oid(lc);

		/* Avoid checking indexes that we already know to be not updated. */
		if (list_member_oid(skip_entities->index_list, index_oid))
			continue;

		/* Avoid adding the primary key again. */
		if (index_oid == rel->rd_pkindex)
			continue;

		Relation	indexDesc = RelationIdGetRelation(index_oid);
		YbSkippableEntityType etype = SKIP_SECONDARY_INDEX;
		bool		index_maybe_modified = false;

		const AttrNumber offset = YBGetFirstLowInvalidAttributeNumber(rel);

		for (int j = 0; j < indexDesc->rd_index->indnatts; j++)
		{
			const AttrNumber bms_idx = (indexDesc->rd_index->indkey.values[j] -
										offset);

			if (bms_is_member(bms_idx, maybe_modified_cols))
			{
				YbConsiderColumnAndEntityForUpdate(rel, affected_entities, map,
												   bms_idx, index_oid, etype,
												   nentities);
				index_maybe_modified = true;
			}
		}

		/*
		 * If the index contains a predicate or an expression, we need to walk
		 * over the respective expression trees. It is possible that the
		 * expression or predicate isn't applicable to this update, but the cost
		 * of validating that will be prohibitively expensive.
		 * Note: It is not guaranteed that indexDesc will contain the expression
		 * trees at this point. Therefore, the NULL values of rd_indpred or
		 * rd_indexprs cannot be relied upon. Instead, directly lookup the
		 * pg_index entry of the index which should have been cached by now.
		 * This is done in YbComputeIndexExprOrPredicateAttrs().
		 */
		Bitmapset  *extraattrs = NULL;

		YbComputeIndexExprOrPredicateAttrs(&extraattrs, indexDesc,
										   Anum_pg_index_indpred, offset);

		YbComputeIndexExprOrPredicateAttrs(&extraattrs, indexDesc,
										   Anum_pg_index_indexprs, offset);

		if (extraattrs)
		{
			int			attnum = -1;

			while ((attnum = bms_next_member(extraattrs, attnum)) >= 0)
			{
				if (bms_is_member(attnum, maybe_modified_cols))
				{
					YbConsiderColumnAndEntityForUpdate(rel, affected_entities,
													   map, attnum, index_oid,
													   etype, nentities);
					index_maybe_modified = true;
				}
			}
		}

		if (!pk_maybe_modified && !index_maybe_modified)
			YbAddEntityToSkipList(etype, index_oid, skip_entities);

		RelationClose(indexDesc);
	}
}

static void
YbUpdateComputeForeignKeyColumnReferences(const Relation rel,
										  const List *fkeylist,
										  const Bitmapset *maybe_modified_cols,
										  const YbAttrToColIdxMap map,
										  YbUpdateAffectedEntities *affected_entities,
										  YbSkippableEntities *skip_entities,
										  bool is_referencing_rel,
										  int *nentities)
{
	YbSkippableEntityType etype = (is_referencing_rel ?
								   SKIP_REFERENCING_FKEY :
								   SKIP_REFERENCED_FKEY);
	const AttrNumber offset = YBGetFirstLowInvalidAttributeNumber(rel);
	Oid			pk_oid = RelationGetPrimaryKeyIndex(rel, false);
	bool		pk_maybe_modified = !(OidIsValid(pk_oid) &&
									  list_member_oid(skip_entities->index_list,
													  pk_oid));
	ListCell   *cell;

	foreach(cell, fkeylist)
	{
		ForeignKeyCacheInfo *fkey = (ForeignKeyCacheInfo *) lfirst(cell);
		bool		fkey_maybe_modified = false;

		for (int idx = 0; idx < fkey->nkeys; idx++)
		{
			const int	bms_idx = ((is_referencing_rel ?
									fkey->conkey[idx] :
									fkey->confkey[idx]) -
								   offset);

			if (bms_is_member(bms_idx, maybe_modified_cols))
			{
				YbConsiderColumnAndEntityForUpdate(rel, affected_entities, map,
												   bms_idx, fkey->conoid, etype,
												   nentities);
				fkey_maybe_modified = true;
			}
		}

		if (!pk_maybe_modified && !fkey_maybe_modified)
			YbAddEntityToSkipList(etype, fkey->conoid, skip_entities);
	}
}

/*
 * Look up the hardcoded "server_uuid" column on 'relid' and return its
 * AttrNumber. Errors if no such column exists or if it exists but is not of
 * UUID type - a federated foreign table must expose it.
 */
AttrNumber
yb_get_federated_tserver_uuid_attno(Oid relid)
{
	AttrNumber	attno = get_attnum(relid, "server_uuid");

	if (attno == InvalidAttrNumber || get_atttype(relid, attno) != UUIDOID)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("federated foreign table \"%s\" must have a "
						"\"server_uuid\" column of type UUID",
						get_rel_name(relid))));

	return attno;
}

/*
 * What one row check of a write that doesn't read the stored row needs.
 */
typedef enum YbRowCheckResult
{
	YB_ROW_CHECK_SKIP,			/* still holds: reads only unchanged columns */
	YB_ROW_CHECK_IN_PG,			/* reads only values PG holds: test it in PG
								 * before the write */
	YB_ROW_CHECK_READ_FIRST,	/* needs the stored row */
} YbRowCheckResult;

/*
 * Function to classify whether a NOT NULL constraint on the given table
 * column can be skipped entirely, or can skip reading the original row.
 */
static YbRowCheckResult
yb_classify_not_null(Relation rel, AttrNumber attnum,
					 const Bitmapset *changed_attrs,
					 const Bitmapset *new_value_attrs)
{
	TupleDesc	tupdesc = RelationGetDescr(rel);
	Form_pg_attribute att PG_USED_FOR_ASSERTS_ONLY = TupleDescAttr(tupdesc, attnum - 1);
	CompactAttribute *compact_att = TupleDescCompactAttr(tupdesc, attnum - 1);
	int			attr = attnum - YBGetFirstLowInvalidAttributeNumber(rel);

	Assert(att->attnotnull && !att->attisdropped);

	/*
	 * The UPDATE that increments the catalog version on a DDL must not read the
	 * row, or concurrent DDLs in different databases conflict.  The planner
	 * pushes down its expressions for the same reason, and they can't be NULL.
	 */
	if (RelationGetRelid(rel) == YBCatalogVersionRelationId &&
		yb_is_calling_internal_sql_for_ddl)
		return YB_ROW_CHECK_SKIP;

	/*
	 * PG can test an updated column only if it holds the new value.
	 * If the value is computed in DocDB or the column is a virtual generated
	 * column (which always counts as changed), the check requires the original
	 * row to be scanned first.
	 */
	if (bms_is_member(attr, changed_attrs))
		return bms_is_member(attr, new_value_attrs) ? YB_ROW_CHECK_IN_PG : YB_ROW_CHECK_READ_FIRST;

	/*
	 * An unchanged column keeps its stored value. If the constraint is valid,
	 * it is guaranteed that the stored value isn't NULL, so there is nothing to
	 * test.
	 *
	 * ALTER TABLE ... ADD CONSTRAINT ... NOT NULL ... NOT VALID doesn't check
	 * the rows already in the table, so the stored value may be NULL.
	 * PostgreSQL still enforces the constraint on every row written from then
	 * on, and rejects an UPDATE of such a row even if it SETs only other
	 * columns.
	 */
	return (compact_att->attnullability == ATTNULLABLE_VALID ?
			YB_ROW_CHECK_SKIP : YB_ROW_CHECK_READ_FIRST);
}

/*
 * Function to classify whether the given CHECK constraint can skip reading the
 * original row in UPDATE or INSERT ... ON CONFLICT ... DO UPDATE query.
 */
static YbRowCheckResult
yb_classify_check(ConstrCheck *check, Relation rel, bool is_upsert,
				  const Bitmapset *known_attrs,
				  const Bitmapset *changed_attrs)
{
	Node	   *expr = stringToNode(check->ccbin);
	AttrNumber	attr_offset = YBGetFirstLowInvalidAttributeNumber(rel);
	Bitmapset  *attrs = NULL;
	bool		reads_changed;

	pull_varattnos_min_attr(expr, 1 /* varno */ , &attrs, attr_offset + 1);

	/* CHECK (t IS NOT NULL) reads the whole row, so also what changes. */
	reads_changed = (bms_overlap(attrs, changed_attrs) ||
					 bms_is_member(InvalidAttrNumber - attr_offset, attrs));

	/*
	 * PostgreSQL runs every enforced CHECK on each updated row, whichever
	 * columns changed.  As a YB optimization, an upsert skips one that must
	 * give the same answer as it did for the stored row:
	 * - it reads only unchanged columns;
	 * - it is validated, so the stored row passed it;
	 * - it is immutable, so the same values give the same answer.
	 * A single-row UPDATE doesn't have this optimization yet, and reads the row
	 * first instead.
	 */
	if (is_upsert && !reads_changed && check->ccvalid &&
		!contain_mutable_functions(expr))
		return YB_ROW_CHECK_SKIP;

	/*
	 * Testing it before the write also tests it for a row that may not exist,
	 * for which PostgreSQL never would.  So it must have no side effects, and
	 * must not raise an error that depends on the values, such as a division
	 * by zero.  Leakproof functions promise the latter.
	 */
	if (bms_is_subset(attrs, known_attrs) &&
		!contain_volatile_functions(expr) && !contain_leaked_vars(expr))
		return YB_ROW_CHECK_IN_PG;

	return YB_ROW_CHECK_READ_FIRST;
}

/*
 * yb_update_modifies_partition_key
 *
 * Returns true if any column in the input bitmapset is a partition key column
 * of any ancestor partitioned table.
 * Note that ancestor partitioned tables may have non-overlapping partition keys
 * as well as different column orderings. An update that modifies the partition
 * key at any level counts as a cross-partition update and must be handled as a
 * distributed transaction.
 * For example:
 * Root table: (k1 INT, k2 INT, v INT) PARTITION BY RANGE (k1)
 * Mid-level table: (k2 INT, k1 INT, v INT) PARTITION BY RANGE (k2)
 * Leaf table: (v INT, k1 INT, k2 INT)
 * UPDATE leaf SET k1 = 10 WHERE k2 = 1;
 */
static bool
yb_update_modifies_partition_key(Relation leaf_rel, Bitmapset *update_attrs)
{
	List	   *ancestors = get_partition_ancestors(RelationGetRelid(leaf_rel));
	ListCell   *lc;
	bool		result = false;

	foreach(lc, ancestors)
	{
		Oid			ancestor_relid = lfirst_oid(lc);
		Relation	ancestor_rel = RelationIdGetRelation(ancestor_relid);

		result = yb_has_ancestor_partition_attrs(leaf_rel, ancestor_rel,
												 update_attrs);

		RelationClose(ancestor_rel);

		if (result)
			break;
	}

	list_free(ancestors);
	return result;
}

/*
 * Function to classify whether the partition constraint of the given leaf can
 * be skipped.
 */
static YbRowCheckResult
yb_classify_partition(Relation rel, Bitmapset *changed_attrs)
{
	/*
	 * In most cases, the primary key of a leaf partition is a superset of the
	 * partition key. However, it is possible that the two are non-overlapping
	 * and in such cases, the primary key functions purely as a clustering key.
	 * An example of this is when the root partition has no primary key while
	 * leaf partition declare a partition level primary key:
	 * CREATE TABLE root (part_key INT, cluster_key INT, v INT) PARTITION BY RANGE (part_key);
	 * CREATE TABLE leaf PARTITION OF root (PRIMARY KEY (cluster_key)) FOR VALUES ...;
	 *
	 * In such cases, an update that modifies a partitioning key column could
	 * result in the row being moved to a different partition. Disallow single
	 * shard updates in such scenarios.
	 */
	if (yb_update_modifies_partition_key(rel, changed_attrs))
		return YB_ROW_CHECK_READ_FIRST;

	/*
	 * The stored row satisfies the constraint, which has no NOT VALID form, so
	 * it still holds.
	 */
	return YB_ROW_CHECK_SKIP;
}

static YbRowCheckResult
yb_classify_wco(WithCheckOption *wco, Relation rel, Index varno,
				bool is_upsert, const Bitmapset *key_attrs,
				const Bitmapset *changed_attrs)
{
	Bitmapset  *attrs = NULL;

	/*
	 * TODO(kramanathan): Default to a scan for all checks that are not view
	 * checks. Optimize this in the future.
	 */
	if (wco->kind != WCO_VIEW_CHECK)
		return YB_ROW_CHECK_READ_FIRST;

	/*
	 * INSERT ... ON CONFLICT ... DO UPDATE works by pushing down the conflict
	 * check. Since we can't push down the view check, default to scanning the
	 * row first.
	 */
	if (is_upsert)
		return YB_ROW_CHECK_READ_FIRST;

	if (contain_volatile_functions(wco->qual))
		return YB_ROW_CHECK_READ_FIRST;

	/*
	 * Skip the view check if the check only reads key columns. Single shard
	 * updates guarantee that key columns are not modified.
	 */
	pull_varattnos_min_attr(wco->qual, varno, &attrs, YBGetFirstLowInvalidAttributeNumber(rel) + 1);
	if (bms_is_subset(attrs, key_attrs) && !bms_overlap(attrs, changed_attrs))
		return YB_ROW_CHECK_SKIP;

	/* In all other cases, scan the row first. There are multiple optimization opportunities here */
	return YB_ROW_CHECK_READ_FIRST;
}

/*
 * YbClassifyRowChecks
 *
 * A row check is one that can be evaluated by looking at just one row. Row
 * checks in PostgreSQL come in many flavors: NOT NULL constraints,
 * CHECK constraints, partition constraints, row-level security policy, views
 * with CHECK OPTION.
 *
 * Given a relation, this function determines if an UPDATE (or INSERT ... ON
 * CONFLICT ... DO UPDATE) query can be executed without scanning the existing
 * row(s) first, while preserving the guarantees provided by the row-level
 * checks.
 *
 * Decide, for each row check of a write that doesn't read the stored row,
 * whether it still holds, can be tested in PG before the write, or needs the
 * stored row.  One check that needs the stored row makes the whole write read
 * it first.  Only a check proven to hold goes on a skip list: see YbRowChecks.
 *
 * rel: the relation written: an ordinary table or a leaf partition, with a
 * primary key.
 * operation, on_conflict_action: the statement, either an UPDATE or an INSERT
 * ... ON CONFLICT DO UPDATE.  For the latter, this is about the row DO UPDATE
 * produces.  The proposed row is whole, so none of its checks may be skipped.
 * update_attrs: the columns the write SETs.
 * pushdown_attrs: the subset of update_attrs whose new value PG doesn't know,
 * because DocDB computes it from the stored row.
 * wcos: rel's WithCheckOptions, whose Vars use wco_varno.
 *
 * Assumptions about update_attrs and pushdown_attrs:
 * - They hold user columns only, in rel's own numbering and not that of a
 *   partition root (not checked).
 * - They are complete: nothing else changes a column.  In particular, no BEFORE
 *   ROW trigger fires, as it could change any column (not checked).
 * - PG has the final value of each column in update_attrs but not in
 *   pushdown_attrs before the write, converted to the column's type (not
 *   checked).
 * - No primary key column changes, either because it is SET or because it is
 *   generated from a SET column (an error if one does).
 *
 * Assumptions about generated columns:
 * - It doesn't matter which of them update_attrs has.  Those that change are
 *   worked out here from the columns they read.  One that only appears in
 *   SET g = DEFAULT doesn't change.
 * - If a stored one changes, PG knows every column it reads, and the caller
 *   computes it and puts it in the new row (an error if PG doesn't know them, or
 *   for an upsert, whose request has no place for the value).  Its NOT NULL is
 *   tested there, but a CHECK that reads it needs the stored row.
 * - A virtual one always counts as changed, with an unknown value.
 *
 * Every column set here and in the result is offset by
 * YBGetFirstLowInvalidAttributeNumber, as in ExecGetUpdatedCols.  So find the
 * columns an expression reads with pull_varattnos_min_attr: pull_varattnos uses
 * another offset.
 *
 * An UPDATE's caller must also make sure that the WHERE clause fixes the whole
 * primary key.
 *
 * The planner calls this for a single-row UPDATE.  An upsert decides at
 * executor startup, for the leaf relation it writes.
 */
YbRowChecks *
YbClassifyRowChecks(Relation rel,
					CmdType operation, OnConflictAction on_conflict_action,
					Bitmapset *update_attrs, const Bitmapset *pushdown_attrs,
					List *wcos, Index wco_varno)
{
	TupleDesc	tupdesc = RelationGetDescr(rel);
	TupleConstr *constr = tupdesc->constr;
	bool		is_upsert = (operation == CMD_INSERT && on_conflict_action == ONCONFLICT_UPDATE);
	YbRowChecks *result = makeNode(YbRowChecks);
	AttrNumber	attr_offset = YBGetFirstLowInvalidAttributeNumber(rel);
	Bitmapset  *key_attrs = YBGetTablePrimaryKeyBms(rel);

	/* SET clause attributes */
	Bitmapset  *set_attrs;		/* all columns in the SET clause */
	Bitmapset  *pg_set_attrs;	/* columns whose values are computed in PG (ie. not pushed down) */
	Bitmapset  *known_attrs;	/* columns whose values are read by a check before the write */
	Bitmapset  *changed_attrs;	/* columns whose value may be changed */

	/* Generated column handling */
	Bitmapset  *generated_attrs = NULL; 	/* All generated columns in the relation */
	Bitmapset  *virtual_attrs = NULL;		/* Just the virtual ones */
	Bitmapset  *dependent_attrs;			/* Generated columns whose value may be changed */
	Bitmapset  *dependent_sources = NULL;	/* Columns that dependent_attrs depend upon */

	ListCell   *lc;

	/* Skipping a check is right only for a row that replaces a stored one. */
	Assert(operation == CMD_UPDATE || is_upsert);

	/*
	 * The supplied relation must be a YB backed table with a primary key.
	 * It cannot be a non-leaf partition, a temp table or a foreign table.
	 */
	Assert(IsYBRelation(rel) && rel->rd_rel->relkind == RELKIND_RELATION &&
		   !bms_is_empty(key_attrs));

	Assert(bms_is_subset(pushdown_attrs, update_attrs));


	/* Compute all generated columns (stored and virtual) */
	for (AttrNumber attnum = 1; attnum <= tupdesc->natts; attnum++)
	{
		char		kind = TupleDescAttr(tupdesc, attnum - 1)->attgenerated;

		if (kind)
			generated_attrs = bms_add_member(generated_attrs, attnum - attr_offset);
		if (kind == ATTRIBUTE_GENERATED_VIRTUAL)
			virtual_attrs = bms_add_member(virtual_attrs, attnum - attr_offset);
	}

	set_attrs = bms_difference(update_attrs, generated_attrs);
	pg_set_attrs = bms_difference(set_attrs, pushdown_attrs);
	dependent_attrs = get_dependent_generated_columns(NULL /* root */ ,
													  0 /* rti */ ,
													  update_attrs,
													  &dependent_sources, rel);

	/*
	 * TODO(kramanathan): Treat every virtual column in the relation as changed
	 * and with unknown value, so that a CHECK that reads one always needs the
	 * stored row. This can be optimized in the future.
	 */
	changed_attrs = bms_union(set_attrs, dependent_attrs);
	changed_attrs = bms_add_members(changed_attrs, virtual_attrs);

	result->relid = RelationGetRelid(rel);
	result->new_value_attrs = bms_union(pg_set_attrs,
										bms_difference(dependent_attrs,
													   virtual_attrs));

	/* The caller's part, see above. */
	if (bms_overlap(changed_attrs, key_attrs))
		elog(ERROR, "can't skip row checks for an update of the primary key of relation \"%s\"",
			 RelationGetRelationName(rel));
	if (!bms_is_subset(dependent_attrs, virtual_attrs) &&
		(is_upsert || !bms_is_subset(dependent_sources, pg_set_attrs)))
		elog(ERROR, "can't compute the stored generated columns of relation \"%s\" without the stored row",
			 RelationGetRelationName(rel));

	/*
	 * Computing "known" columns: This is a list of columns whose value is known
	 * at the time of the check:
	 *  - A stored generated column's value isn't known, although PG computes
	 *    it. The slot of a single-row UPDATE holds a placeholder's type, so a
	 *    check can't read it there.
	 *  - An UPDATE's key columns are treated as unknown for the same reason:
	 *    its value comes from the WHERE clause and may keep the literal's type.
	 *  - An upsert's key comes from the proposed row and so is known.
	 *  - tableoid is always known, and is the only system column a constraint
	 *    may read.
	 */
	known_attrs = bms_copy(pg_set_attrs);
	known_attrs = bms_add_member(known_attrs, TableOidAttributeNumber - attr_offset);
	if (is_upsert)
		known_attrs = bms_add_members(known_attrs, key_attrs);

	/* Handle WITH CHECK OPTION (WCO) */
	foreach(lc, wcos)
	{
		WithCheckOption *wco = lfirst_node(WithCheckOption, lc);
		if (yb_classify_wco(wco, rel, wco_varno, is_upsert, key_attrs, changed_attrs) ==
			YB_ROW_CHECK_READ_FIRST)
		{
			result->needs_stored_row = true;
			return result;
		}

		/* Only view checks are ever skipped, and only if all of them are. */
		result->skip_view_checks = true;
	}

	/* Handle the partition constraint */
	if (rel->rd_rel->relispartition)
	{
		if (yb_classify_partition(rel, changed_attrs) == YB_ROW_CHECK_READ_FIRST)
		{
			result->needs_stored_row = true;
			return result;
		}
		result->skip_partition_check = true;
	}

	/* The table has no constraints. We're done here. */
	if (constr == NULL)
		return result;

	/* Handle NOT NULL constraints */
	if (constr->has_not_null)
	{
		for (AttrNumber attnum = 1; attnum <= tupdesc->natts; attnum++)
		{
			Form_pg_attribute att = TupleDescAttr(tupdesc, attnum - 1);

			if (!att->attnotnull || att->attisdropped)
				continue;

			switch (yb_classify_not_null(rel, attnum, changed_attrs, result->new_value_attrs))
			{
				case YB_ROW_CHECK_READ_FIRST:
					result->needs_stored_row = true;
					return result;

				case YB_ROW_CHECK_SKIP:
					result->skip_notnull_attrs =
						bms_add_member(result->skip_notnull_attrs, attnum - attr_offset);
					break;

				case YB_ROW_CHECK_IN_PG:
					break;
			}
		}
	}

	/* Handle CHECK constraints */
	for (int i = 0; i < constr->num_check; i++)
	{
		/* Skip the constraints that aren't enforced. */
		if (!constr->check[i].ccenforced)
			continue;

		switch (yb_classify_check(&constr->check[i], rel, is_upsert, known_attrs, changed_attrs))
		{
			case YB_ROW_CHECK_READ_FIRST:
				result->needs_stored_row = true;
				return result;

			case YB_ROW_CHECK_SKIP:
				result->skip_check_oids = lappend_oid(result->skip_check_oids,
													  constr->check[i].yb_ccoid);
				break;

			case YB_ROW_CHECK_IN_PG:
				break;
		}
	}

	return result;
}
