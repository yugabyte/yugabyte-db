/*-------------------------------------------------------------------------
 *
 * yb_scan_plan.h
 *	  YB scan logic shared with the planner.
 *
 *	  Logic and types that YB scan execution uses and that the
 *	  planner needs too, kept here so that both share them instead
 *	  of the planner copying them.  One example is whether YB can
 *	  bind a given value to a key column of a given type
 *	  (YbIsScanCompatible()): scan-key setup (yb_scan_core.c) binds
 *	  by it, and cost estimation in costsize.c calls it to predict
 *	  that binding without seeing execution state.  Most of the
 *	  other rules for which conditions bind to key columns are in
 *	  yb_scan_core.c, and yb_cost.c and parts of costsize.c predict
 *	  bound key columns by their own rules instead.  #37431 tracks
 *	  how the planner should learn what a scan binds.  Nothing that
 *	  depends on execution state belongs here: no YbOpaque, ScanKey,
 *	  or pggate calls.
 *
 * Copyright (c) YugabyteDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
 * implied. See the License for the specific language governing
 * permissions and limitations under the License.
 *
 * src/include/access/yb_scan_plan.h
 *
 *-------------------------------------------------------------------------
 */

#pragma once

#include "postgres.h"

#include "access/stratnum.h"
#include "access/sysattr.h"
#include "access/tupdesc.h"
#include "nodes/bitmapset.h"
#include "nodes/plannodes.h"
#include "utils/relcache.h"

#define YB_MAX_SCAN_KEYS (INDEX_MAX_KEYS * 2)	/* A pair of lower/upper
												 * bounds per column max */

/*
 * Scan plan used during cost estimation and scan key setup.
 * Tracks which primary/hash key columns have search conditions.
 */
typedef struct YbScanPlanData
{
	/* The relation where to read data from */
	Relation	target_relation;

	/*
	 * Key columns of the bind relation (i.e. the relation where cols are
	 * bound).  For a sequential scan or primary index scan, this is the base
	 * table's primary key columns.  For a secondary index [only] scan, this is
	 * the secondary index's key columns.
	 * - key_cols: all of them
	 * - hash_key_cols: the subset that are HASH columns
	 * - qualified_scan_key_cols: the subset qualified from scan keys
	 */
	Bitmapset  *key_cols;
	Bitmapset  *hash_key_cols;
	Bitmapset  *qualified_scan_key_cols;

	/* Description and attnums of the columns to bind */
	TupleDesc	bind_desc;
	AttrNumber	bind_key_attnums[YB_MAX_SCAN_KEYS];
} YbScanPlanData;

typedef YbScanPlanData *YbScanPlan;

extern int64 YbDatumGetInt64(Datum value, Oid value_typid);
extern bool YbShouldRecheckEquality(Oid column_typid, Oid value_typid);
extern bool YbIsValueOutOfRange(Oid col_typid, Oid val_typid, Datum val);
extern bool YbIsScanCompatible(Oid column_typid, Oid value_typid,
							   bool is_value_scalar, Datum value);
extern bool YbCanBindSearchArray(StrategyNumber strategy);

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
