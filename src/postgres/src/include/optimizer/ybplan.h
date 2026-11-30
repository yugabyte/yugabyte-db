/*--------------------------------------------------------------------------------------------------
 *
 * ybplan.h
 *	  prototypes for ybcScan.c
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
 * src/include/executor/ybplan.h
 *
 *--------------------------------------------------------------------------------------------------
 */

#pragma once

#include "postgres.h"

#include "access/relation.h"
#include "access/sysattr.h"
#include "commands/explain.h"
#include "nodes/plannodes.h"
#include "utils/rel.h"

bool		YBCIsSingleRowModify(PlannedStmt *pstmt);

bool		YBCAllPrimaryKeysProvided(Relation rel, Bitmapset *attrs);

bool		is_index_only_attribute_nums(List *colrefs, IndexOptInfo *indexinfo,
										 bool bitmapindex);

extern void yb_extract_pushdown_clauses(List *restrictinfo_list,
										IndexOptInfo *indexinfo, bool bitmapindex,
										List **local_quals, List **rel_remote_quals,
										List **rel_colrefs, List **idx_remote_quals,
										List **idx_colrefs, Oid relid,
										Bitmapset *non_pushable_attnums);
extern void yb_extract_pushdown_restrictinfos(List *restrictinfo_list,
											  IndexOptInfo *indexinfo,
											  bool bitmapindex,
											  List **local_quals,
											  List **rel_remote_quals,
											  List **rel_colrefs,
											  List **idx_remote_quals,
											  List **idx_colrefs, Oid relid,
											  Bitmapset *non_pushable_attnums);

extern void yb_extract_pushdown_clauses_from_index_predicate(List *expr_list, List **local_quals,
													   List **rel_remote_quals, List **rel_colrefs,
													   Oid relid);

/* YbSkippableEntities helper functions */
extern YbSkippableEntities *YbInitSkippableEntities(List *no_update_index_list);
extern void YbCopySkippableEntities(YbSkippableEntities *dst,
									const YbSkippableEntities *src);
extern void YbAddEntityToSkipList(YbSkippableEntityType etype, Oid oid,
								  YbSkippableEntities *skip_entities);
extern void YbClearSkippableEntities(YbSkippableEntities *skip_entities);


extern struct YbUpdateAffectedEntities *YbComputeAffectedEntitiesForRelation(ModifyTable *modifyTable,
																			 const Relation rel,
																			 Bitmapset *update_attrs);

extern AttrNumber yb_get_federated_tserver_uuid_attno(Oid relid);

/*
 * The expressions that determine which columns a scan of a YB relation fetches
 * from DocDB: the input of yb_scan_required_attrs().  Cost estimation fills it
 * from a path, and yb_plan_scan_required_attrs() fills it from a plan node.
 */
typedef struct YbScanColumnSources
{
	Index		varno;			/* range table index of the Vars to collect */
	Oid			relid;			/* relation whose columns the Vars number, or
								 * InvalidOid when they number index columns */
	List	   *targets;		/* target list, or a path target's expressions */
	List	   *local_quals;	/* conditions that DocDB does not evaluate */
	List	   *recheck_quals;	/* conditions that the scan may recheck */

	/*
	 * For an Index Only Scan of an index with decoded primary key columns:
	 * the number of those columns and the number of columns stored in the
	 * index.  indexkeys is IndexOptInfo.indexkeys when the Vars number table
	 * columns, and NULL when they number index columns.
	 */
	int			num_decoded_pk_cols;
	int			num_stored_index_cols;
	const int  *indexkeys;
} YbScanColumnSources;

/* Offset of the attribute numbers in yb_scan_required_attrs()'s result. */
#define YB_SCAN_REQUIRED_ATTRS_MIN_ATTR YBSystemFirstLowInvalidAttributeNumber

extern Bitmapset *yb_scan_required_attrs(const YbScanColumnSources *sources,
										 bool *ybctid_is_placeholder);
extern Bitmapset *yb_plan_scan_required_attrs(const Scan *scan, Oid relid,
											  bool bitmap_fallback);

struct PlannerInfo;

extern bool YbIocPushdownPossible(struct PlannerInfo *root,
								  ModifyTable *node);
