/*-------------------------------------------------------------------------
 *
 * yb_scan_plan.c
 *	  YB scan logic shared with the planner.
 *
 *	  Implements the functions declared in yb_scan_plan.h.  See that
 *	  header for what belongs here.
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
 * src/backend/access/yb_scan/yb_scan_plan.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <limits.h>

#include "access/table.h"
#include "access/yb_scan_plan.h"
#include "catalog/pg_type.h"
#include "nodes/pathnodes.h"
#include "optimizer/optimizer.h"
#include "pg_yb_utils.h"
#include "utils/rel.h"

/* Return true if typid is one of the Object Identifier Types */
static bool
YbIsOidType(Oid typid)
{
	switch (typid)
	{
		case OIDOID:
		case REGPROCOID:
		case REGPROCEDUREOID:
		case REGOPEROID:
		case REGOPERATOROID:
		case REGCLASSOID:
		case REGTYPEOID:
		case REGROLEOID:
		case REGNAMESPACEOID:
		case REGCONFIGOID:
		case REGDICTIONARYOID:
			return true;
		default:
			return false;
	}
}

int64
YbDatumGetInt64(Datum value, Oid value_typid)
{
	switch (value_typid)
	{
		case INT2OID:
			return DatumGetInt16(value);
		case INT4OID:
			return DatumGetInt32(value);
		case INT8OID:
			return DatumGetInt64(value);
		default:
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("not an integer type")));
	}
}

static bool
YbIsIntegerInRange(Datum value, Oid value_typid, int min, int max)
{
	int64		val = YbDatumGetInt64(value, value_typid);

	return val >= min && val <= max;
}

/*
 * Determine whether an equality between two types needs further recheck.  For
 * now, this only flags cases where the storage column type is smaller than the
 * value type.  Through YbIsValueOutOfRange, the same pairs also decide whether
 * YbIsScanCompatible binds a scalar key of any strategy, whether an IN list
 * element or tuple is dropped, and whether an equality makes the scan
 * unsatisfiable.
 *
 * TODO(jason): check if any other type combos need checking.  float4 and
 * float8 look suspicious.
 *
 * SELECT a.typname, b.typname
 *   FROM pg_operator
 *   JOIN pg_type a ON oprleft = a.oid
 *   JOIN pg_type b ON oprright = b.oid
 *  WHERE oprname = '=' AND oprleft != oprright;
 *    typname   |   typname
 * -------------+-------------
 *  name        | text
 *  int8        | int2
 *  int8        | int4
 *  int2        | int8
 *  int2        | int4
 *  int4        | int8
 *  int4        | int2
 *  text        | name
 *  xid         | int4
 *  float4      | float8
 *  float8      | float4
 *  date        | timestamp
 *  date        | timestamptz
 *  timestamp   | date
 *  timestamp   | timestamptz
 *  timestamptz | date
 *  timestamptz | timestamp
 * (17 rows)
 */
bool
YbShouldRecheckEquality(Oid column_typid, Oid value_typid)
{
	switch (column_typid)
	{
		case INT2OID:
			if (value_typid == INT4OID)
				return true;
			yb_switch_fallthrough();
		case INT4OID:
			if (value_typid == INT8OID)
				return true;
			break;
		default:
			break;
	}

	return false;
}

bool
YbIsValueOutOfRange(Oid col_typid, Oid val_typid, Datum val)
{
	return (YbShouldRecheckEquality(col_typid, val_typid) &&
			!YbIsIntegerInRange(val, val_typid,
								col_typid == INT2OID ? SHRT_MIN : INT_MIN,
								col_typid == INT2OID ? SHRT_MAX : INT_MAX));
}

/*
 * Return true if a scan key column type is compatible with value type.
 *
 * Single row UPDATE and DELETE also use this (yb_single_row_key_value): a pair
 * marked compatible by mistake makes them change or delete the wrong row.
 */
bool
YbIsScanCompatible(Oid column_typid,
				   Oid value_typid,
				   bool is_value_scalar,
				   Datum value)
{
	if (column_typid == value_typid)
		return true;

	switch (column_typid)
	{
		case INT2OID:
		case INT4OID:
		case INT8OID:

			/*
			 * A narrower integer column cannot hold every value of a wider
			 * type, and binding an out-of-range value would truncate it, so
			 * that "c0 < 65539" on an int2 column would bind as "c0 < 3".  So
			 * bind a scalar value only when the column type can hold it, and
			 * leave an out-of-range one unbound for recheck.  A plain equality
			 * to such a value makes the scan unsatisfiable before binding
			 * (ybHasOutOfRangeEquality).  A non-scalar value, an IN list,
			 * binds, and YbCullArray drops its out-of-range elements.
			 */
			if (value_typid != INT2OID && value_typid != INT4OID &&
				value_typid != INT8OID)
				return false;
			return (!is_value_scalar ||
					!YbIsValueOutOfRange(column_typid, value_typid, value));

		case TEXTOID:
		case BPCHAROID:
		case VARCHAROID:
			return (value_typid == TEXTOID || value_typid == BPCHAROID ||
					value_typid == VARCHAROID);

		default:
			if (YbIsOidType(column_typid) && YbIsOidType(value_typid))
				return true;
			/* Conservatively return false. */
			return false;
	}
}

/*
 * Whether a YB index scan binds a search array condition, indexkey op ANY
 * (array), of the given strategy.  DocDB binds an array only as an IN list,
 * so only the equality strategy qualifies.
 * TODO(#37239): bind an inequality on a range column as a range bound.
 */
bool
YbCanBindSearchArray(StrategyNumber strategy)
{
	return strategy == BTEqualStrategyNumber;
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
