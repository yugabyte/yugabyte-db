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

#include "access/transam.h"
#include "access/yb_scan_plan.h"
#include "catalog/pg_type.h"
#include "utils/lsyscache.h"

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
 * Resolve a type to the type actually used for storage, i.e. peel off any
 * user-defined domain. getBaseType() is a syscache lookup, so skip it below
 * FirstNormalObjectId -- the normal OID generator never assigns below it.
 * Domains created by initdb are therefore out of scope and do not push down.
 *
 * Scan keys carry declared types, so the helpers below resolve both operands
 * on entry and compare base types only.
 */
static Oid
YbGetBaseType(Oid typid)
{
	return typid < FirstNormalObjectId ? typid : getBaseType(typid);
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
	/*
	 * Treat a domain column as its base type: a domain over int2 is narrower
	 * than int4 just as int2 is.  Without this, row IN would keep a tuple
	 * whose value does not fit the column.
	 */
	column_typid = YbGetBaseType(column_typid);
	value_typid = YbGetBaseType(value_typid);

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
	/* Resolved for YbIsIntegerInRange below, not just for the callee. */
	col_typid = YbGetBaseType(col_typid);
	val_typid = YbGetBaseType(val_typid);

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
	/* So that a domain takes its base type's case in the switch below. */
	column_typid = YbGetBaseType(column_typid);
	value_typid = YbGetBaseType(value_typid);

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
