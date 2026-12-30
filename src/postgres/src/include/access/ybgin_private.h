/*--------------------------------------------------------------------------
 *
 * ybgin_private.h
 *	  header file for Yugabyte Generalized Inverted Index access method
 *	  implementation.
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
 *			src/include/access/ybgin_private.h
 *--------------------------------------------------------------------------
 */

#pragma once

#include "access/gin_private.h"
#include "utils/palloc.h"
#include "yb/yql/pggate/ybc_pg_typedefs.h"

typedef struct YbginScanOpaqueData
{
	/*
	 * The scan opaque for the gin access method.  Therefore, this can be cast
	 * as GinScanOpaqueData to make use of gin access method functions.
	 */
	GinScanOpaqueData gin_scan_opaque;
	/* The handle for the internal YB Select statement. */
	YbcPgStatement handle;
	/*
	 * Whether the scan was executed so that later gettuple calls just fetch the
	 * cached rows.
	 */
	bool		is_exec_done;
} YbginScanOpaqueData;

typedef YbginScanOpaqueData *YbginScanOpaque;

/*
 * The entries whose index rows a scan reads: 'key' alone or, for a partial
 * match, every entry from 'key' up to 'upper_bound'.
 */
typedef struct YbginEntryRange
{
	Datum		key;
	bool		is_partial_match;
	bool		has_upper_bound;	/* else up to the last entry of the index */
	Datum		upper_bound;	/* not in the range */
} YbginEntryRange;

extern bool ybginGetQueryEntryRange(GinState *ginstate,
									StrategyNumber strategy, Datum query,
									YbginEntryRange *range);
extern char *ybginNullCategoryToString(GinNullCategory category);
extern char *ybginSearchModeToString(int32 searchMode);
