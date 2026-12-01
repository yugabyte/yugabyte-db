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
#include "access/table.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "catalog/yb_catalog_version.h"
#include "executor/ybExpr.h"
#include "nodes/execnodes.h"
#include "nodes/makefuncs.h"
#include "nodes/nodes.h"
#include "nodes/pathnodes.h"
#include "nodes/plannodes.h"
#include "nodes/primnodes.h"
#include "nodes/print.h"
#include "optimizer/optimizer.h"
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
	if (log_min_messages >= DEBUG1)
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
	if (RelationGetPrimaryKeyIndex(rel) != InvalidOid)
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
	Oid			pk_oid = RelationGetPrimaryKeyIndex(rel);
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
 * yb_pull_scan_attrs
 *		Adds to attrs the columns of the relation varno that exprs reference.
 *		An element of exprs is an expression, a TargetEntry or a RestrictInfo.
 */
static void
yb_pull_scan_attrs(List *exprs, Index varno, Bitmapset **attrs)
{
	ListCell   *lc;

	foreach(lc, exprs)
	{
		Node	   *node = (Node *) lfirst(lc);

		if (IsA(node, RestrictInfo))
			node = (Node *) ((RestrictInfo *) node)->clause;

		pull_varattnos_min_attr(node, varno, attrs,
								YB_SCAN_REQUIRED_ATTRS_MIN_ATTR);
	}
}

/*
 * yb_expand_whole_row_attrs
 *		Replaces the whole-row entry of attrs with every non-dropped column of
 *		the relation.  DocDB has no whole-row result.  A column that is also
 *		referenced on its own is already in attrs, so it is counted once.
 */
static Bitmapset *
yb_expand_whole_row_attrs(Bitmapset *attrs, Oid relid)
{
	const AttrNumber min_attr = YB_SCAN_REQUIRED_ATTRS_MIN_ATTR;
	int			wholerow_index;
	Relation	rel;
	TupleDesc	tupdesc;

	wholerow_index = YBAttnumToBmsIndexWithMinAttr(min_attr, InvalidAttrNumber);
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
							   YBAttnumToBmsIndexWithMinAttr(min_attr, attnum));
	}
	table_close(rel, NoLock);

	return attrs;
}

/*
 * yb_replace_decoded_pk_attrs
 *		Replaces the decoded primary key columns in attrs with ybidxbasectid.
 *		An Index Only Scan does not fetch such a column: the index does not
 *		store it, and the scan decodes it from ybidxbasectid.
 */
static Bitmapset *
yb_replace_decoded_pk_attrs(Bitmapset *attrs,
							const YbScanColumnSources *sources)
{
	const AttrNumber min_attr = YB_SCAN_REQUIRED_ATTRS_MIN_ATTR;
	bool		replaced = false;
	int			bms_idx = YBAttnumToBmsIndexWithMinAttr(min_attr,
														InvalidAttrNumber);

	while ((bms_idx = bms_next_member(attrs, bms_idx)) >= 0)
	{
		AttrNumber	attnum = YBBmsIndexToAttnumWithMinAttr(min_attr, bms_idx);
		bool		stored = false;

		if (sources->indexkeys == NULL)
			stored = (attnum <= sources->num_stored_index_cols);
		else
		{
			for (int i = 0; i < sources->num_stored_index_cols; i++)
			{
				if (sources->indexkeys[i] == attnum)
				{
					stored = true;
					break;
				}
			}
		}

		if (!stored)
		{
			attrs = bms_del_member(attrs, bms_idx);
			replaced = true;
		}
	}

	if (replaced)
		attrs = bms_add_member(attrs,
							   YBAttnumToBmsIndexWithMinAttr(min_attr,
															 YBIdxBaseTupleIdAttributeNumber));

	return attrs;
}

/*
 * yb_scan_required_attrs
 *		Returns the columns that a scan of a YB relation fetches from DocDB,
 *		as a bitmap of attribute numbers offset by
 *		YB_SCAN_REQUIRED_ATTRS_MIN_ATTR.
 *
 * A column is required when the target list, a local filter or a recheck
 * reads it from a fetched row.  That rule is kept here only.  Cost estimation
 * calls this function for a path to estimate the width of the rows that DocDB
 * returns, and yb_plan_scan_required_attrs() calls it for a plan node.
 *
 * The scan determines what the planner has no input for
 * (ybcBuildRequiredAttrs(), ybcSetupTargets()): the request that fetches only
 * ybctids, the columns of a scan with no plan node, the columns of a
 * whole-row reference whose Vars number index columns, and the merge sort
 * columns of a merge scan.
 *
 * *ybctid_is_placeholder, when not NULL, is set to whether the result holds
 * the ybctid only because no column is required.
 */
Bitmapset *
yb_scan_required_attrs(const YbScanColumnSources *sources,
					   bool *ybctid_is_placeholder)
{
	const AttrNumber min_attr = YB_SCAN_REQUIRED_ATTRS_MIN_ATTR;
	const int	tableoid_index =
		YBAttnumToBmsIndexWithMinAttr(min_attr, TableOidAttributeNumber);
	const int	ybctid_index =
		YBAttnumToBmsIndexWithMinAttr(min_attr, YBTupleIdAttributeNumber);
	Bitmapset  *attrs = NULL;

	if (ybctid_is_placeholder)
		*ybctid_is_placeholder = false;

	yb_pull_scan_attrs(sources->targets, sources->varno, &attrs);
	yb_pull_scan_attrs(sources->local_quals, sources->varno, &attrs);

	/*
	 * TODO(#30098): fetch the columns of a condition only if the scan
	 * rechecks the condition.
	 */
	yb_pull_scan_attrs(sources->recheck_quals, sources->varno, &attrs);

	/*
	 * tableoid is a virtual column that DocDB does not store.
	 *
	 * TODO(#18870): A HeapTuple is required to store tableoid.  Force its
	 * creation by fetching the ybctid.
	 */
	if (bms_is_member(tableoid_index, attrs))
	{
		attrs = bms_del_member(attrs, tableoid_index);
		attrs = bms_add_member(attrs, ybctid_index);
	}

	/*
	 * TODO(#16717): Such a placeholder can be removed once the pg_dml fetcher
	 * can recognize empty rows in a response with no explicit targets.
	 *
	 * TODO(#18870): ybctid can be large.  Can we use a smaller placeholder
	 * than this? (e.g. NULL)
	 */
	if (bms_is_empty(attrs))
	{
		attrs = bms_add_member(attrs, ybctid_index);
		if (ybctid_is_placeholder)
			*ybctid_is_placeholder = true;
	}

	/* A whole-row reference to index columns stays, for the scan to expand. */
	if (OidIsValid(sources->relid))
		attrs = yb_expand_whole_row_attrs(attrs, sources->relid);

	if (sources->num_decoded_pk_cols > 0)
		attrs = yb_replace_decoded_pk_attrs(attrs, sources);

	return attrs;
}

/*
 * yb_plan_scan_required_attrs
 *		Returns the columns that the scan of a plan node fetches from DocDB.
 *		relid is the scanned relation.
 *
 * set_plan_references() stores the result in the plan node, from where the
 * scan takes it.  The node's target list is not final before that: a plan
 * node above the scan can replace it.  For a plan node that was not made by
 * the planner, the scan calls this function itself.
 *
 * A YB Bitmap Table Scan evaluates fallback_local_quals only after its bitmap
 * has exceeded work_mem, and bitmap_fallback tells whether to count their
 * columns.
 */
Bitmapset *
yb_plan_scan_required_attrs(const Scan *scan, Oid relid, bool bitmap_fallback)
{
	YbScanColumnSources sources = {0};

	sources.varno = scan->scanrelid;
	sources.relid = relid;
	sources.targets = scan->plan.targetlist;
	sources.local_quals = scan->plan.qual;

	switch (nodeTag(scan))
	{
		case T_IndexScan:
			sources.recheck_quals = ((const IndexScan *) scan)->indexqualorig;
			break;
		case T_IndexOnlyScan:
			{
				const IndexOnlyScan *ios = (const IndexOnlyScan *) scan;

				/* The scan fetches index columns, and the Vars number them. */
				sources.varno = INDEX_VAR;
				sources.relid = InvalidOid;
				sources.recheck_quals = ios->recheckqual;
				sources.num_decoded_pk_cols = ios->yb_num_decoded_pk_cols;
				sources.num_stored_index_cols =
					list_length(ios->indextlist) - ios->yb_num_decoded_pk_cols;
			}
			break;
		case T_YbBitmapTableScan:
			{
				const YbBitmapTableScan *bts = (const YbBitmapTableScan *) scan;

				sources.recheck_quals = bts->recheck_local_quals;
				if (bitmap_fallback)
					sources.recheck_quals =
						list_concat_copy(sources.recheck_quals,
										 bts->fallback_local_quals);
			}
			break;
		default:
			break;
	}

	return yb_scan_required_attrs(&sources, NULL);
}
