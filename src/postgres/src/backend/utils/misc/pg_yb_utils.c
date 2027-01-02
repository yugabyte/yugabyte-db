/*-------------------------------------------------------------------------
 *
 * pg_yb_utils.c
 *	  Utilities for YugaByte/PostgreSQL integration that have to be defined on
 *	  the PostgreSQL side.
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
 *	  src/backend/utils/misc/pg_yb_utils.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <arpa/inet.h>
#include <assert.h>
#include <inttypes.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#ifdef USE_ICU
#include <unicode/ucol.h>
#endif
#include <unistd.h>

#include "access/attmap.h"
#include "access/genam.h"
#include "access/heaptoast.h"
#include "access/htup.h"
#include "access/htup_details.h"
#include "access/parallel.h"
#include "access/relation.h"
#include "access/sysattr.h"
#include "access/table.h"
#include "access/tupdesc.h"
#include "access/xact.h"
#include "catalog/catalog.h"
#include "catalog/index.h"
#include "catalog/indexing.h"
#include "catalog/namespace.h"
#include "catalog/objectaddress.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_am.h"
#include "catalog/pg_amop.h"
#include "catalog/pg_amproc.h"
#include "catalog/pg_attrdef.h"
#include "catalog/pg_auth_members.h"
#include "catalog/pg_authid.h"
#include "catalog/pg_cast.h"
#include "catalog/pg_collation.h"
#include "catalog/pg_constraint.h"
#include "catalog/pg_database.h"
#include "catalog/pg_db_role_setting.h"
#include "catalog/pg_enum.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_opclass.h"
#include "catalog/pg_operator.h"
#include "catalog/pg_opfamily.h"
#include "catalog/pg_partitioned_table.h"
#include "catalog/pg_policy.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_publication.h"
#include "catalog/pg_range_d.h"
#include "catalog/pg_rewrite.h"
#include "catalog/pg_statistic_d.h"
#include "catalog/pg_statistic_ext_d.h"
#include "catalog/pg_statistic_ext_data_d.h"
#include "catalog/pg_tablespace.h"
#include "catalog/pg_trigger.h"
#include "catalog/pg_ts_config.h"
#include "catalog/pg_ts_dict.h"
#include "catalog/pg_ts_parser.h"
#include "catalog/pg_ts_template.h"
#include "catalog/pg_type.h"
#include "catalog/pg_yb_catalog_version.h"
#include "catalog/pg_yb_invalidation_messages.h"
#include "catalog/pg_yb_logical_client_version.h"
#include "catalog/pg_yb_profile.h"
#include "catalog/pg_yb_role_profile.h"
#include "catalog/yb_catalog_version.h"
#include "catalog/yb_logical_client_version.h"
#include "catalog/yb_type.h"
#include "commands/async.h"
#include "commands/dbcommands.h"
#include "commands/defrem.h"
#include "commands/prepare.h"
#include "commands/trigger.h"
#include "commands/yb_cmds.h"
#include "commands/yb_tablegroup.h"
#include "common/hashfn.h"
#include "common/ip.h"
#include "common/pg_yb_common.h"
#include "common/pg_yb_conn_mgr_protocol.h"
#include "executor/execdesc.h"
#include "executor/spi.h"
#include "executor/ybExpr.h"
#include "fmgr.h"
#include "foreign/foreign.h"
#include "funcapi.h"
#include "lib/stringinfo.h"
#include "libpq/hba.h"
#include "libpq/libpq-be.h"
#include "libpq/libpq.h"
#include "libpq/pqformat.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/pathnodes.h"
#include "nodes/plannodes.h"
#include "nodes/readfuncs.h"
#include "optimizer/cost.h"
#include "optimizer/plancat.h"
#include "parser/parse_utilcmd.h"
#include "parser/parser.h"
#include "pg_yb_utils.h"
#include "pgstat.h"
#include "postmaster/interrupt.h"
#include "replication/origin.h"
#include "replication/slot.h"
#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/lmgr.h"
#include "storage/procarray.h"
#include "tcop/pquery.h"
#include "tcop/utility.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/fmgroids.h"
#include "utils/guc_hooks.h"
#include "utils/hsearch.h"
#include "utils/inval.h"
#include "utils/jsonb.h"
#include "utils/lsyscache.h"
#include "utils/pg_locale.h"
#include "utils/portal.h"
#include "utils/rel.h"
#include "utils/relcache.h"
#include "utils/snapmgr.h"
#include "utils/snapshot.h"
#include "utils/spccache.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"
#include "utils/typcache.h"
#include "utils/uuid.h"
#include "utils/wait_event.h"
#include "yb/yql/pggate/util/ybc_util.h"
#include "yb/yql/pggate/ybc_dist_trace.h"
#include "yb/yql/pggate/ybc_gflags.h"
#include "yb/yql/pggate/ybc_pggate.h"
#include "yb_ash.h"
#include "yb_dist_trace.h"
#include "yb_internal_conn.h"
#include "yb_qpm.h"
#include "yb_query_diagnostics.h"

static uint64_t yb_catalog_cache_version = YB_CATCACHE_VERSION_UNINITIALIZED;
static uint64_t yb_last_known_catalog_cache_version = YB_CATCACHE_VERSION_UNINITIALIZED;
static uint64_t yb_new_catalog_version = YB_CATCACHE_VERSION_UNINITIALIZED;

/*
 * Set when this session commits a transaction that bumped the catalog version. The next DDL that
 * is going to bump it again clears the flag and calls
 * YbWaitForMasterCatalogPrefetchDrain() before executing, so that DDL does not start until the
 * master has worked through the prefetches the earlier bump caused.
 *
 * The flag records that this session bumped the version. It does not record whether the master is
 * still serving the prefetches that bump caused -- by the time the next DDL arrives the master may
 * have finished them. That is what the wait itself checks: it reads the load level the master
 * reports and returns immediately if it is below busy.
 *
 * A session that bumps and then issues no further DDL never waits, and load caused by other
 * sessions never delays this one -- that is bounded on the master side, by admission control.
 *
 * Nothing resets this between logical connections, so under the connection manager a bump made by
 * one of them arms the next to share a backend. That is the behaviour we want: the wave is the
 * node's either way, and whoever runs the next DDL is the one about to add to it.
 */
static bool yb_catalog_prefetch_wave_pending = false;

static uint64_t yb_logical_client_cache_version = YB_CATCACHE_VERSION_UNINITIALIZED;
static bool yb_need_invalidate_all_table_cache = false;

static Oid	yb_system_db_oid_cache = InvalidOid;

/*
 * gucs_fixed, enabled and in_txn_blocks: the transaction copies
 * yb_enable_new_relation_fastpath_write and
 * yb_enable_new_relation_fastpath_write_in_txn_blocks the first time it may use
 * the optimization: when it creates a table, or first touches a relation it
 * created or rewrote, and it uses the copies from then on rather than the GUCs.
 * A change to either GUC after that point could otherwise turn the optimization
 * on after writes have gone to the intents db, so that those writes, applied at
 * commit, overtake later writes to the same rows that went straight to the
 * regular db, or turn it off after writes have skipped the intents db, so that
 * later reads are no longer pointed at in_txn_limit.  The check hooks of the
 * GUCs refuse SET once the transaction has taken a snapshot, which it always
 * has by that point, but RESET, SET ... TO DEFAULT, RESET ALL and DISCARD ALL
 * assign the reset value without calling a check hook, and a configuration
 * file reload is accepted at any time.  The copy is not taken when the
 * transaction starts, so that a SET that the check hooks accept before the
 * first use, for example earlier in an extended-protocol pipeline that shares
 * the transaction, still applies to it.
 */
typedef struct YbSkipIntentsTxnState
{
	bool		gucs_fixed;
	bool		enabled;
	bool		in_txn_blocks;
	bool		disabled;
	bool		has_skipped_write;
	bool		has_seen_non_top_level;
} YbSkipIntentsTxnState;

static YbSkipIntentsTxnState skip_intents_txn_state = {0};

static bool YbHasDdlMadeChanges();
static bool YBIsCurrentStmtCreateFunction();

/*
 * Added to the catalog version in YBGetActiveCatalogCacheVersion to
 * invalidate cached functions (plpgsql_HashTable and the like) when a DDL
 * transaction block changes a function definition that the catalog version
 * does not yet reflect: each CREATE (OR REPLACE) FUNCTION/PROCEDURE in the
 * block, and each rollback of a subtransaction or transaction that may undo
 * one.  It is not reset at transaction end; the only decrement offsets this
 * backend's own catalog version increment at commit.  So the active version
 * never goes back, and a version a function was compiled at cannot recur
 * after one of these events.
 */
static uint64_t function_cache_generation = 0;

/*
 * Set while YBCommitTransactionContainingDDL commits a transaction with DDL
 * transaction state (use_regular_txn_block). A DDL statement sets that state,
 * and so does YBAddDdlTxnState for a catalog change made without one, such as
 * by the statistics restore functions or the pg_hint_plan hint table trigger.
 * The DDL transaction state is cleared before the commit RPC, so this is what
 * tells YBCAbortTransaction that a failed commit rolled back DDL.
 */
static bool ddl_txn_block_commit_in_progress = false;

static void yb_maybe_test_fail_ddl(bool before_commit_rpc);
static YbcPgSkipIntentsOptimizationInfo YbGetSkipIntentsOptimizationInfoRead(Relation rel);

uint64_t
YBGetActiveCatalogCacheVersion()
{
	if (yb_catalog_version_type == CATALOG_VERSION_CATALOG_TABLE)
	{
		/*
		 * Note that YBIsCurrentStmtCreateFunction is for both CREATE (OR REPLACE)
		 * FUNCTION and CREATE (OR REPLACE) PROCEDURE.
		 */
		if (YBGetDdlNestingLevel() > 0 && YBIsCurrentStmtCreateFunction())
			return yb_catalog_cache_version + function_cache_generation + 1;
		return yb_catalog_cache_version + function_cache_generation;
	}
	return yb_catalog_cache_version;
}

uint64_t
YbGetCatalogCacheVersion()
{
	return yb_catalog_cache_version;
}

uint64_t
YbGetNewCatalogVersion()
{
	return yb_new_catalog_version;
}

void
YbSetNeedInvalidateAllTableCache()
{
	yb_need_invalidate_all_table_cache = true;
}

void
YbResetNeedInvalidateAllTableCache()
{
	yb_need_invalidate_all_table_cache = false;
}

bool
YbGetNeedInvalidateAllTableCache()
{
	return yb_need_invalidate_all_table_cache;
}

bool
YbCanTryInvalidateTableCacheEntry()
{
	return IsYugaByteEnabled() &&
		yb_enable_invalidate_table_cache_entry &&
		!yb_need_invalidate_all_table_cache;
}

YbcPgLastKnownCatalogVersionInfo
YbGetCatalogCacheVersionForTablePrefetching()
{
	/*
	 * TODO: In future YBGetLastKnownCatalogCacheVersion must be used instead of
	 * YbGetMasterCatalogVersion to reduce numer of RPCs to a master.
	 * But this requires some additional changes. This optimization will
	 * be done separately.
	 */
	uint64_t	version = YB_CATCACHE_VERSION_UNINITIALIZED;
	YbcReadHybridTime read_time = {};
	bool		is_db_catalog_version_mode = YBIsDBCatalogVersionMode();

	if (*YBCGetGFlags()->ysql_enable_read_request_caching)
	{
		YbInvalidateCatalogSnapshot();
		version = YbGetMasterCatalogVersion();
		read_time = YBCGetPgCatalogReadTime();
	}
	return (YbcPgLastKnownCatalogVersionInfo)
	{
		.version = version,
			.version_read_time = read_time,
			.is_db_catalog_version_mode = is_db_catalog_version_mode,
	};
}

void
YbUpdateCatalogCacheVersionNoPgStat(uint64_t catalog_cache_version)
{
	yb_catalog_cache_version = catalog_cache_version;
	YbUpdateLastKnownCatalogCacheVersion(yb_catalog_cache_version);
	if (*YBCGetGFlags()->log_ysql_catalog_versions)
		ereport(LOG,
				(errmsg("set db %u local catalog version: %" PRIu64,
						MyDatabaseId, yb_catalog_cache_version)));
}

void
YbUpdateCatalogCacheVersion(uint64_t catalog_cache_version)
{
	YbUpdateCatalogCacheVersionNoPgStat(catalog_cache_version);
	yb_pgstat_set_catalog_version(yb_catalog_cache_version);
}

static void
yb_send_logical_client_version_to_frontend(int64_t logical_client_version)
{
	StringInfoData buf;

	/* Initialize buffer to store the outgoing message */
	initStringInfo(&buf);

	/* Use 'r' for a YB_PARAMETER_STATUS message */
	pq_beginmessage(&buf, 'r');
	pq_sendstring(&buf, YB_LOGICAL_CLIENT_VERSION_STR); /* Key */
	char yb_logical_client_cache_version_str[16];

	snprintf(yb_logical_client_cache_version_str, 16, "%" PRIu64,
			 logical_client_version);
	pq_sendstring(&buf, yb_logical_client_cache_version_str); /* Value */
	/* No flags are needed for this variable */
	pq_sendbyte(&buf, 0); /* flags */

	pq_endmessage(&buf);

	/* Ensure the message is sent to the frontend */
	pq_flush();
}

void
YbSendLogicalClientCacheVersionToFrontend()
{
	yb_send_logical_client_version_to_frontend(yb_logical_client_cache_version);
}

void
YbSendMasterLogicalClientVersionToFrontend()
{
	yb_send_logical_client_version_to_frontend(YbGetMasterLogicalClientVersion());
}

void
YbResetNewCatalogVersion()
{
	yb_new_catalog_version = YB_CATCACHE_VERSION_UNINITIALIZED;
}

void
YbSetNewCatalogVersion(uint64_t new_version)
{
	Assert(yb_new_catalog_version == YB_CATCACHE_VERSION_UNINITIALIZED);
	yb_new_catalog_version = new_version;
	if (*YBCGetGFlags()->log_ysql_catalog_versions)
		ereport(LOG,
				(errmsg("set db %u new catalog version: %" PRIu64,
						MyDatabaseId, yb_new_catalog_version)));
}

void
YbSetLogicalClientCacheVersion(uint64_t logical_client_cache_version)
{
	if (yb_logical_client_cache_version == YB_CATCACHE_VERSION_UNINITIALIZED)
		yb_logical_client_cache_version = logical_client_cache_version;
}

void
YbResetLogicalClientCacheVersion()
{
	yb_logical_client_cache_version = YB_CATCACHE_VERSION_UNINITIALIZED;
}

void
YbUpdateLastKnownCatalogCacheVersion(uint64_t catalog_cache_version)
{
	if (yb_last_known_catalog_cache_version < catalog_cache_version)
		yb_last_known_catalog_cache_version = catalog_cache_version;
}

void
YbResetCatalogCacheVersion()
{
	yb_catalog_cache_version = YB_CATCACHE_VERSION_UNINITIALIZED;
	yb_pgstat_set_catalog_version(yb_catalog_cache_version);
}

static bool yb_is_historical_catalog_read = false;

/*
 * A transaction that starts with yb_read_time set runs without object locks:
 * it reads the catalog and the data as of yb_read_time, so locks taken as of
 * now protect nothing and only make it wait on, and block, concurrent DDLs.
 * Since it skips object locking, it uses the legacy catalog read path, and
 * the tserver keeps the catalog version check for its requests, which is what
 * rejects reads across a breaking catalog change made after yb_read_time.
 *
 * yb_read_time_skip_catalog sessions read the current catalog, so they keep
 * object locks.
 */
void
YbSetObjectLockingForCurrTxn()
{
	yb_is_historical_catalog_read = (yb_read_time != 0 &&
									 !yb_read_time_skip_catalog);
	YBCSetGlobalObjectLockingForCurrTxn(yb_enable_global_object_locking_infra &&
										!yb_is_historical_catalog_read);
	YBCSetHistoricalCatalogReadForCurrTxn(yb_is_historical_catalog_read);
}

bool
YbIsHistoricalCatalogRead()
{
	return yb_is_historical_catalog_read;
}

/*
 * Whether the catalog caches and the local catalog version were loaded as of
 * yb_read_time and must stay that way: until yb_read_time is reset, catalog
 * changes are neither refreshed nor applied from invalidation messages. Keeping
 * the version as of yb_read_time is what lets the tserver catalog version check
 * reject reads across a breaking catalog change made after yb_read_time.
 *
 * Changing yb_read_time resets the local catalog version, so the first refresh
 * after it loads the catalog as of the new value.
 */
bool
YbIsCatalogPinnedToReadTime()
{
	return (yb_read_time != 0 &&
			!yb_read_time_skip_catalog &&
			yb_catalog_cache_version != YB_CATCACHE_VERSION_UNINITIALIZED);
}

/* These values are lazily initialized based on corresponding environment variables. */
int			ybc_pg_double_write = -1;
int			ybc_disable_pg_locking = -1;

/* Forward declarations */
static void YBCInstallTxnDdlHook();

bool		yb_enable_docdb_tracing = false;
bool		yb_enable_spi_dist_tracing = true;
bool		yb_read_from_followers = false;
bool		yb_follower_reads_behavior_before_fixing_20482 = false;
int32_t		yb_follower_read_staleness_ms = 0;
bool		yb_default_collation_resolved = false;

uint64_t	yb_backfill_timestamp = 0;
char	   *yb_osc_backfill_partition_key = NULL;
char	   *yb_osc_backfill_bfinstr = NULL;
struct YbPgExecOutParam *yb_osc_backfill_out_param = NULL;
bool		yb_osc_backfill_outer_started = false;

bool
IsYugaByteEnabled()
{
	/* We do not support Init/Bootstrap processing modes yet. */
	return YBCPgIsYugaByteEnabled();
}

void
CheckIsYBSupportedRelationByKind(char relkind)
{
	if (!(relkind == RELKIND_RELATION || relkind == RELKIND_INDEX ||
		  relkind == RELKIND_VIEW || relkind == RELKIND_SEQUENCE ||
		  relkind == RELKIND_COMPOSITE_TYPE || relkind == RELKIND_PARTITIONED_TABLE ||
		  relkind == RELKIND_PARTITIONED_INDEX || relkind == RELKIND_FOREIGN_TABLE ||
		  relkind == RELKIND_MATVIEW || relkind == RELKIND_TOASTVALUE))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("this feature is not supported in Yugabyte")));
}

bool
IsYBRelation(Relation relation)
{
	/*
	 * NULL relation is possible if regular ForeignScan is confused for
	 * Yugabyte sequential scan, which is backed by ForeignScan, too.
	 * Rather than performing probably not trivial and unreliable checks by
	 * the caller to distinguish them, we allow NULL argument here.
	 */
	if (!IsYugaByteEnabled() || !relation)
		return false;

	const char	relkind = relation->rd_rel->relkind;

	CheckIsYBSupportedRelationByKind(relkind);

	/*
	 * Currently only support regular tables and indexes. Temp tables and
	 * views are supported, but they are not YB relations.
	 */
	return ((relkind == RELKIND_RELATION ||
			 relkind == RELKIND_INDEX ||
			 relkind == RELKIND_PARTITIONED_TABLE ||
			 relkind == RELKIND_PARTITIONED_INDEX ||
			 relkind == RELKIND_MATVIEW) &&
			relation->rd_rel->relpersistence != RELPERSISTENCE_TEMP);
}

bool
IsYBRelationById(Oid relid)
{
	Relation	relation = RelationIdGetRelation(relid);
	bool		is_supported = IsYBRelation(relation);

	RelationClose(relation);
	return is_supported;
}

bool
IsYBBackedRelation(Relation relation)
{
	return (IsYBRelation(relation) ||
			(relation->rd_rel->relkind == RELKIND_VIEW &&
			 relation->rd_rel->relpersistence != RELPERSISTENCE_TEMP));
}

/*
 * Raise an error if the relation is a YB relation.  Called by code that reads
 * PostgreSQL pages or heap scan state, which YB relations do not have.
 */
void
YbRejectPageAccess(Relation relation)
{
	if (IsYBRelation(relation))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot access pages of YugabyteDB relation \"%s\"",
						RelationGetRelationName(relation)),
				 errdetail("YugabyteDB relations are stored in DocDB, "
						   "not in PostgreSQL pages.")));
}

bool
YbIsTempRelation(Relation relation)
{
	return relation->rd_rel->relpersistence == RELPERSISTENCE_TEMP;
}

bool
YbIsRangeVarTempRelation(const RangeVar *relation)
{
	/*
	 * With NoLock, RVR_NOWAIT only skips the name lock. The statement locks
	 * the name itself, possibly exclusively, so a shared lock taken here
	 * would have to be upgraded.
	 */
	Oid			relid = RangeVarGetRelidExtended(relation, NoLock,
												 RVR_MISSING_OK | RVR_NOWAIT,
												 /* callback */ NULL,
												 /* callback_arg */ NULL);

	return OidIsValid(relid) && get_rel_persistence(relid) == RELPERSISTENCE_TEMP;
}

bool
IsRealYBColumn(Relation rel, int attrNum)
{
	return (attrNum > 0 &&
			!TupleDescAttr(rel->rd_att, attrNum - 1)->attisdropped);
}

bool
IsYBSystemColumn(int attrNum)
{
	return (attrNum == YBRowIdAttributeNumber ||
			attrNum == YBIdxBaseTupleIdAttributeNumber ||
			attrNum == YBUniqueIdxKeySuffixAttributeNumber);
}

AttrNumber
YBGetFirstLowInvalidAttributeNumber(Relation relation)
{
	/*
	 * Foreign tables contain a superset of columns that a foreign server is
	 * allowed to populate. These are usually user defined columns. With
	 * postgres_fdw (a foreign data wrapper that points to a server that speaks
	 * the postgres wire protocol), a foreign server may be yet another
	 * YugabyteDB instance. In this case, the foreign table (param: relation)
	 * is simply a pointer to a YugabyteDB table on the foreign cluster, which
	 * of course has a ybctid system column. The ybctid column is used
	 * extensively by postgres_fdw implicitly to perform updates and deletes.
	 * It is not very convenient to check what FDW a foreign table belongs to.
	 * Furthermore, all foreign tables (irrespective of FDW) are currently
	 * created with a ybctid column. Therefore, assume that that all foreign
	 * tables have a ybctid column and return the YB-specific offset.
	 */
	return (IsYBRelation(relation) ||
			relation->rd_rel->relkind == RELKIND_FOREIGN_TABLE ?
			YBFirstLowInvalidAttributeNumber :
			FirstLowInvalidHeapAttributeNumber);
}

AttrNumber
YBGetFirstLowInvalidAttributeNumberFromOid(Oid relid)
{
	Relation	relation = RelationIdGetRelation(relid);
	AttrNumber	attr_num = YBGetFirstLowInvalidAttributeNumber(relation);

	RelationClose(relation);
	return attr_num;
}

int
YBAttnumToBmsIndex(Relation rel, AttrNumber attnum)
{
	return YBAttnumToBmsIndexWithMinAttr(YBGetFirstLowInvalidAttributeNumber(rel),
										 attnum);
}

AttrNumber
YBBmsIndexToAttnum(Relation rel, int idx)
{
	return YBBmsIndexToAttnumWithMinAttr(YBGetFirstLowInvalidAttributeNumber(rel),
										 idx);
}

int
YBAttnumToBmsIndexWithMinAttr(AttrNumber minattr, AttrNumber attnum)
{
	return attnum - minattr + 1;
}

AttrNumber
YBBmsIndexToAttnumWithMinAttr(AttrNumber minattr, int idx)
{
	return idx + minattr - 1;
}

/*
 * yb_expand_whole_row_attrs
 *		Replaces the whole-row entry of attrs, a bitmap offset by minattr as in
 *		pull_varattnos_min_attr(), with every non-dropped column of the
 *		relation.
 */
Bitmapset *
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
 * Get primary key columns as bitmap of a table,
 * subtracting minattr from attributes.
 */
static Bitmapset *
GetTablePrimaryKeyBms(Relation rel,
					  AttrNumber minattr,
					  bool includeYBSystemColumns)
{
	Oid			dboid = YBCGetDatabaseOid(rel);
	int			natts = RelationGetNumberOfAttributes(rel);
	Bitmapset  *pkey = NULL;
	YbcPgTableDesc ybc_tabledesc = NULL;
	MemoryContext oldctx;

	/* Get the primary key columns 'pkey' from YugaByte. */
	HandleYBStatus(YBCPgGetTableDesc(dboid, YbGetRelfileNodeId(rel),
									 &ybc_tabledesc));
	oldctx = MemoryContextSwitchTo(CacheMemoryContext);
	for (AttrNumber attnum = minattr; attnum <= natts; attnum++)
	{
		if ((!includeYBSystemColumns && !IsRealYBColumn(rel, attnum)) ||
			(!IsRealYBColumn(rel, attnum) && !IsYBSystemColumn(attnum)))
		{
			continue;
		}

		YbcPgColumnInfo column_info = {0};

		HandleYBTableDescStatus(YBCPgGetColumnInfo(ybc_tabledesc,
												   attnum,
												   &column_info),
								ybc_tabledesc);

		if (column_info.is_hash || column_info.is_key)
		{
			pkey = bms_add_member(pkey, attnum - minattr);
		}
	}

	MemoryContextSwitchTo(oldctx);
	return pkey;
}

Bitmapset *
YBGetTablePrimaryKeyBms(Relation rel)
{
	if (!rel->primary_key_bms)
	{
		rel->primary_key_bms =
			GetTablePrimaryKeyBms(rel,
								  YBGetFirstLowInvalidAttributeNumber(rel) /* minattr */ ,
								  false /* includeYBSystemColumns */ );
	}
	return rel->primary_key_bms;
}

Bitmapset *
YBGetTableFullPrimaryKeyBms(Relation rel)
{
	if (!rel->full_primary_key_bms)
	{
		rel->full_primary_key_bms =
			GetTablePrimaryKeyBms(rel,
								  YBSystemFirstLowInvalidAttributeNumber + 1 /* minattr */ ,
								  true /* includeYBSystemColumns */ );
	}
	return rel->full_primary_key_bms;
}

/*
 * Returns true if the relation has triggers whose firing depends on the
 * pre-modification (old) tuple of each affected row.
 *
 * Despite the name, this also reports true for AFTER-ROW / NEW-table triggers
 * on UPDATE.  Reason: an UPDATE may not touch every column, and the executor
 * reconstructs the unmodified columns from the old tuple before passing the
 * "new" row to the trigger.  For partitioned-table UPDATEs we also consider
 * DELETE triggers, since cross-partition UPDATEs are executed as
 * DELETE+INSERT on the underlying leaves.
 */
extern bool
YBRelHasOldRowTriggers(Relation rel, CmdType operation)
{
	TriggerDesc *trigdesc = rel->trigdesc;

	if (!trigdesc)
	{
		return false;
	}
	if (operation == CMD_DELETE)
	{
		return trigdesc->trig_delete_after_row ||
			trigdesc->trig_delete_before_row ||
			trigdesc->trig_delete_old_table;
	}
	if (operation != CMD_UPDATE)
	{
		return false;
	}
	if (rel->rd_rel->relkind != RELKIND_PARTITIONED_TABLE &&
		!rel->rd_rel->relispartition)
	{
		return (trigdesc->trig_update_after_row ||
				trigdesc->trig_update_before_row ||
				trigdesc->trig_update_old_table ||
				trigdesc->trig_update_new_table);
	}
	/*
	 * This is an update operation. We look for both update and delete triggers
	 * as update on partitioned tables can result in deletes as well.
	 */
	return (trigdesc->trig_update_after_row ||
			trigdesc->trig_update_before_row ||
			trigdesc->trig_delete_after_row ||
			trigdesc->trig_delete_before_row ||
			trigdesc->trig_update_old_table ||
			trigdesc->trig_update_new_table ||
			trigdesc->trig_delete_old_table);
}

bool
YbIsDatabaseColocated(Oid dbid, bool *legacy_colocated_database)
{
	bool		colocated;

	HandleYBStatus(YBCPgIsDatabaseColocated(dbid, &colocated,
											legacy_colocated_database));
	return colocated;
}

bool
YBRelHasSecondaryIndices(Relation relation)
{
	if (!relation->rd_rel->relhasindex)
		return false;

	bool		has_indices = false;
	List	   *indexlist = RelationGetIndexList(relation);
	ListCell   *lc;

	foreach(lc, indexlist)
	{
		if (lfirst_oid(lc) == relation->rd_pkindex)
			continue;
		has_indices = true;
		break;
	}

	list_free(indexlist);

	return has_indices;
}

bool
YBIsUpsertUnsafeOnRel(Relation relation)
{
	/*
	 * Check if upsert (blind write) is unsafe on the given relation.
	 * Blind writes skip reading the old row, which means secondary index
	 * entries are updated incorrectly, triggers fire incorrectly, and
	 * foreign key cascades are skipped.
	 *
	 * Upsert mode only applies to YB relations (DocDB-backed tables). For
	 * non-YB relations it is a no-op, so treat them as trivially safe.
	 */
	if (!IsYBRelation(relation))
		return false;
	return YBRelHasSecondaryIndices(relation) ||
		   relation->rd_rel->relhastriggers ||
		   relation->rd_rel->relhasrules;
}

bool
YBTransactionsEnabled()
{
	static int	cached_value = -1;

	if (cached_value == -1)
	{
		cached_value = YBCIsEnvVarTrueWithDefault("YB_PG_TRANSACTIONS_ENABLED", true);
	}
	return IsYugaByteEnabled() && cached_value;
}

bool
YBIsReadCommittedSupported()
{
	static int	cached_value = -1;

	if (cached_value == -1)
	{

#ifdef NDEBUG
		cached_value = YBCIsEnvVarTrueWithDefault("FLAGS_yb_enable_read_committed_isolation", false);
#else
		cached_value = YBCIsEnvVarTrueWithDefault("FLAGS_yb_enable_read_committed_isolation", true);
#endif
	}
	return cached_value;
}

bool
IsYBReadCommitted()
{
	return (IsYugaByteEnabled() && YBIsReadCommittedSupported() &&
			(XactIsoLevel == XACT_READ_COMMITTED ||
			 XactIsoLevel == XACT_READ_UNCOMMITTED));
}

bool
YBIsWaitQueueEnabled()
{
	static int	cached_value = -1;

	if (cached_value == -1)
	{
		cached_value = YBCIsEnvVarTrueWithDefault("FLAGS_enable_wait_queues", true);
	}
	return IsYugaByteEnabled() && cached_value;
}

/*
 * Return true if we are in per-database catalog version mode.
 *
 * Per-database catalog version mode is now mandatory; this function only
 * returns false during initdb bootstrap (when the pg_yb_catalog_version
 * table does not yet exist) and when YugabyteDB is not enabled.
 */
bool
YBIsDBCatalogVersionMode()
{
	/*
	 * During bootstrap phase in initdb, CATALOG_VERSION_PROTOBUF_ENTRY is used
	 * for catalog version type and the pg_yb_catalog_version table is not yet
	 * available.
	 */
	return IsYugaByteEnabled() &&
		YbGetCatalogVersionType() == CATALOG_VERSION_CATALOG_TABLE;
}

bool
YBIsDBLogicalClientVersionMode()
{
	static bool cached_is_db_logical_client_version_mode = false;

	if (cached_is_db_logical_client_version_mode)
		return true;

	if (!IsYugaByteEnabled() ||
		YbGetLogicalClientVersionType() != LOGICAL_CLIENT_VERSION_CATALOG_TABLE ||
		!*YBCGetGFlags()->TEST_ysql_enable_db_logical_client_version_mode)
		return false;

	/*
	 * During second phase of initdb, logical client version mode is supported.
	 */
	if (YBCIsInitDbModeEnvVarSet())
	{
		cached_is_db_logical_client_version_mode = true;
		return true;
	}

	return true;
}

YbObjectLockMode
YBGetObjectLockMode()
{
	if (!YBTransactionsEnabled())
		return PG_OBJECT_LOCK_MODE;

	static int	cached_value = -1;
	if (cached_value == -1)
	{
		cached_value = *YBCGetGFlags()->enable_object_locking_for_table_locks;
	}
	return cached_value ? YB_OBJECT_LOCK_ENABLED : YB_OBJECT_LOCK_DISABLED;
}

/*
 * Used to determine whether we should preload certain catalog tables.
 */
bool
YbNeedAdditionalCatalogTables()
{
	return (*YBCGetGFlags()->ysql_catalog_preload_additional_tables ||
			IS_NON_EMPTY_STR_FLAG(YBCGetGFlags()->ysql_catalog_preload_additional_table_list) ||
			YbCatalogPreloadCacheListIsSet());
}

static const char *
FetchUniqueConstraintName(Oid relation_id)
{
	const char *name = NULL;
	Relation	rel = RelationIdGetRelation(relation_id);
	Oid			pkindex = OidIsValid(rel->rd_pkindex) ? rel->rd_pkindex :
		RelationGetPrimaryKeyIndex(rel, false /* deferrable_ok */ );

	if (!rel->rd_index && OidIsValid(pkindex))
	{
		Relation	pkey = RelationIdGetRelation(pkindex);

		name = pstrdup(RelationGetRelationName(pkey));

		RelationClose(pkey);
	}
	else
		name = pstrdup(RelationGetRelationName(rel));

	RelationClose(rel);
	return name;
}

void
HandleYBStatusIgnoreNotFound(YbcStatus status, bool *not_found)
{
	if (!status)
		return;

	if (YBCStatusIsNotFound(status))
	{
		*not_found = true;
		YBCFreeStatus(status);
		return;
	}
	*not_found = false;
	HandleYBStatus(status);
}

void
HandleYBStatusWithCustomErrorForNotFound(YbcStatus status,
										 const char *message_for_not_found)
{
	bool		not_found = false;

	HandleYBStatusIgnoreNotFound(status, &not_found);

	if (not_found)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("%s", message_for_not_found)));
}

void
HandleYBTableDescStatus(YbcStatus status, YbcPgTableDesc table)
{
	if (!status)
		return;

	HandleYBStatus(status);
}

static const char *
GetDebugQueryString()
{
	return debug_query_string;
}

/*
 * Ensure we've defined the correct postgres Oid values. This function only
 * contains compile-time assertions. It would have been made 'static' but it is
 * not called anywhere and making it 'static' caused compiler warning which
 * broke the build.
 */
void
YBCheckDefinedOids()
{
	static_assert(kInvalidOid == InvalidOid, "Oid mismatch");
	static_assert(kByteArrayOid == BYTEAOID, "Oid mismatch");
}

/*
 * Holds the RPC/Storage execution stats for the session. A handle to this
 * struct is passed down to pggate which record updates to the stats as they
 * happen. This model helps avoid making copies of the stats and passing it
 * back/forth.
 */
typedef struct YbSessionStats
{
	YbcPgExecStatsState current_state;
	YbcPgExecStats latest_snapshot;
} YbSessionStats;

static YbSessionStats yb_session_stats = {0};

static uint64_t yb_retry_counts[YB_TXN_CONFLICT_KIND_COUNT] = {0};

void
YbResetRetryCounts()
{
	memset(yb_retry_counts, 0, sizeof(yb_retry_counts));
}

void
YbIncrementRetryCount(YbTxnError kind)
{
	Assert(kind >= 0 && kind < YB_TXN_CONFLICT_KIND_COUNT);
	yb_retry_counts[kind]++;

	if (yb_test_reset_retry_counts > 0 && YbGetTotalRetryCount() >= yb_test_reset_retry_counts)
		YbTestGucBlockWhileIntNotEqual(&yb_test_reset_retry_counts, -1, "yb_test_reset_retry_counts");
}

uint64_t
YbGetRetryCount(YbTxnError kind)
{
	Assert(kind >= 0 && kind < YB_TXN_CONFLICT_KIND_COUNT);
	return yb_retry_counts[kind];
}

uint64_t
YbGetTotalRetryCount()
{
	return yb_retry_counts[YB_TXN_CONFLICT] + yb_retry_counts[YB_TXN_RESTART_READ] +
		   yb_retry_counts[YB_TXN_DEADLOCK] + yb_retry_counts[YB_TXN_ABORTED];
}

YbTxnError
YbSqlErrorCodeToTransactionError(int sqlerrcode)
{
	switch (sqlerrcode)
	{
		case ERRCODE_YB_TXN_CONFLICT:
			return YB_TXN_CONFLICT;
		case ERRCODE_YB_RESTART_READ:
			return YB_TXN_RESTART_READ;
		case ERRCODE_YB_DEADLOCK:
			return YB_TXN_DEADLOCK;
		case ERRCODE_YB_TXN_ABORTED:
			return YB_TXN_ABORTED;
		case ERRCODE_YB_TXN_SKIP_LOCKING:
			return YB_TXN_SKIP_LOCKING;
		case ERRCODE_YB_TXN_LOCK_NOT_FOUND:
			return YB_TXN_LOCK_NOT_FOUND;
		default:
			ereport(ERROR,
					(errmsg("unknown sql error code: %d", sqlerrcode)));
	}
}

static YbcPgAshConfig ash_config;

static void
IpAddressToBytes(YbcPgAshConfig *ash_config)
{
	if (!YbAshIsClientAddrSet())
		return;

	uint8_t		addr_family = ash_config->metadata->addr_family;

	switch (addr_family)
	{
		case AF_UNIX:
			yb_switch_fallthrough();
		case AF_UNSPEC:
			break;
		case AF_INET:
			yb_switch_fallthrough();
		case AF_INET6:
			if (inet_ntop(addr_family, ash_config->metadata->client_addr,
						  ash_config->host, INET6_ADDRSTRLEN) == NULL)
				ereport(LOG,
						(errmsg("failed converting IP address from binary to string")));
			break;
		default:
			ereport(LOG,
					(errmsg("unknown address family found: %u", addr_family)));
	}
}

static uint16_t
YbGetSessionReplicationOriginId(void)
{
	return replorigin_xact_state.origin;
}

/*
 * Whether pg_partman uses transactional DDL and table level locks.  This
 * requires all of:
 * - ysql_yb_pg_partman_use_native_txn_ddl_and_locks.
 * - YBIsDdlTransactionBlockEnabled(), which is true only when transactional
 *   DDL is on and table level locks are enabled.
 * - DDL savepoint support (ysql_yb_enable_ddl_savepoint_support and its infra
 *   auto flag), because several pg_partman functions run DDL inside plpgsql
 *   EXCEPTION blocks, which are savepoints.
 * Advisory locks are not checked: ysql_yb_enable_advisory_locks is a tserver
 * runtime flag whose current value postgres can't see, and with it off, the
 * pg_partman functions that take advisory locks fail instead of falling back.
 * A missing prerequisite returns false rather than raising, so pg_partman
 * keeps working, without these features, where one of them is off.
 */
Datum
yb_pg_partman_check_native_txn_ddl_and_locks(PG_FUNCTION_ARGS)
{
	const YbcPgGFlagsAccessor *gflags = YBCGetGFlags();

	PG_RETURN_BOOL(*gflags->ysql_yb_pg_partman_use_native_txn_ddl_and_locks &&
				   YBIsDdlTransactionBlockEnabled() &&
				   *gflags->ysql_yb_enable_ddl_savepoint_support &&
				   yb_enable_ddl_savepoint_infra);
}

/*
 * Returns the commit timestamp on the source of the transaction currently being
 * applied, set by the apply worker or directly by an application through
 * pg_replication_origin_xact_setup().
 *
 * Returned in microseconds since the Unix epoch, the domain HybridTime uses,
 * rather than as a TimestampTz. Zero means there is nothing usable to send,
 * which the caller treats the same as a local write. Whether the value fits in
 * a HybridTime is checked by pggate.
 */
static int64_t
YbGetSessionReplicationOriginTimestamp(void)
{
	TimestampTz ts = replorigin_xact_state.origin_timestamp;

	const int64_t unix_epoch_offset = ((POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) *
									   USECS_PER_DAY);

	Assert(ts == 0 || IsTransactionOrTransactionBlock());

	if (ts == 0 || TIMESTAMP_NOT_FINITE(ts) || ts > PG_INT64_MAX - unix_epoch_offset)
		return 0;

	return (int64_t) yb_timestamptz_to_micros_time_t(ts);
}

bool
YbHasReplicationOriginSetup(void)
{
	return replorigin_xact_state.origin != InvalidReplOriginId;
}

void
YBInitPostgresBackend(const char *program_name, const YbcPgInitPostgresInfo *init_info)
{
	HandleYBStatus(YBCInit(program_name, palloc, cstring_to_text_with_len,
						   YbSwitchPgGateMemoryContext, YbCreatePgGateMemoryContext,
						   YbDeletePgGateMemoryContext));

	YbRefreshOriginationTime();

	/*
	 * Enable "YB mode" for PostgreSQL so that we will initiate a connection
	 * to the YugaByte cluster right away from every backend process. We only

	 * do this if this env variable is set, so we can still run the regular
	 * PostgreSQL "make check".
	 */
	if (YBIsEnabledInPostgresEnvVar())
	{
		const YbcPgCallbacks callbacks = {
			.GetCurrentYbMemctx = &GetCurrentYbMemctx,
			.GetDebugQueryString = &GetDebugQueryString,
			.WriteExecOutParam = &YbWriteExecOutParam,
			.UnixEpochToPostgresEpoch = &YbUnixEpochToPostgresEpoch,
			.ConstructArrayDatum = &YbConstructArrayDatum,
			.CheckUserMap = &check_usermap,
			.PgstatReportWaitStart = &yb_pgstat_report_wait_start,
			.GetCatalogSnapshotReadPoint = &YbGetCatalogSnapshotReadPoint,
			.GetSessionReplicationOriginId = &YbGetSessionReplicationOriginId,
			.GetSessionReplicationOriginTimestamp = &YbGetSessionReplicationOriginTimestamp,
			.HasProcessableAbortInterrupt = &YBHasProcessableAbortInterrupt,
			.IsInParallelMode = &IsInParallelMode,
			.GetInnermostSavepointSubTransactionId = &YbGetInnermostSavepointSubTransactionId,
		};

		ash_config.metadata = &MyProc->yb_ash_metadata;
		ash_config.is_conn_mgr_client = &yb_is_client_ysqlconnmgr;

		IpAddressToBytes(&ash_config);
		const YbcPgInitPostgresInfo default_init_info = {
			.parallel_leader_session_id = NULL,
			.shared_data = &MyProc->yb_shared_data
		};

		HandleYBStatusAtErrorLevel(YBCInitPgGate(YbGetTypeTable(),
												 &callbacks,
												 init_info ? init_info : &default_init_info,
												 &ash_config,
												 &yb_session_stats.current_state,
												 IsBinaryUpgrade), FATAL);
		YBCInstallTxnDdlHook();

		/*
		 * The auth-backend doesn't execute user queries. So we don't need ASH
		 * and query diagnostics.
		 */
		if (!YbIsAuthBackend())
		{
			if (yb_enable_ash)
				YbAshInit();

			if (yb_enable_query_diagnostics)
				YbQueryDiagnosticsInstallHook();

			YbQpmInit();
		}

		/*
		 * Upon completion of the first heartbeat to the local tserver, retrieve
		 * and store the session ID in shared memory, so that entities
		 * associated with a session ID (like txn IDs) can be transitively
		 * mapped to PG backends.
		 */
		yb_pgstat_add_session_info(YBCPgGetSessionID());

		/*
		 * Initialize OpenTelemetry batch span processor for distributed
		 * tracing.
		 * TODO(Ishan): Since this creates a thread, this can be
		 * initialized and cleanedup based on a GUC.
		 */
		if (YBCIsDistTraceEnabled())
		{
			char		hex_uuid[2 * UUID_LEN + 1];

			hex_encode((const char *) YbGetLocalTServerUuid(), UUID_LEN, hex_uuid);
			hex_uuid[2 * UUID_LEN] = '\0';

			YBCInitDistTrace(hex_uuid);

			/* Hooks that close node spans left open by a query abort. */
			YbDistTraceInstallExecutorHooks();
		}
	}
}

void
YBOnPostgresBackendShutdown()
{
	if (YBCIsDistTraceEnabled())
		YBCShutdownDistTrace();

	YBCDestroyPgGate();
}

void
YbWaitForSharedCatalogVersionToCatchup(uint64_t version)
{
	/*
	 * We want to wait for 'version' to propagate to shared memory of this
	 * node. One reason is to allow proper ordering of the following
	 * scenario when incremental catalog cache refresh is enabled:
	 * SELECT * FROM foo;
	 * \! ysqlsh -f ddl_script.sql
	 * SELECT * FROM foo;
	 * where ddl_script.sql may contain DDL statement(s) that caused
	 * breaking catalog version to increment. Assume there are no other
	 * conconcurrent DDLs. Due to heartbeat delay, we may see this
	 * session's local catalog version as 1, shared memory catalog version
	 * as 3, but latest breaking catalog version as 5 after ddl_script.sql
	 * completes. With incremental cache refresh we only ask for inval
	 * messages of version 2 and 3 and then we will start executing the
	 * second SELECT. It is possible by the time the read RPC reaches the
	 * target tablet server (which could be this node itself), a new
	 * heartbeat has already updated breaking version to 5, causing the
	 * SELECT to fail because it has only version 3. But from user's
	 * pespective, ddl_script.sql has synchronously completed and the
	 * second SELECT had better to see its effect as if ddl_script.sql were
	 * executed inline from this session without an ERROR.
	 * By waiting for yb_new_catalog_version showing up in shared memory,
	 * we avoid the above ERROR because now we ask for inval messages
	 * of version 2, 3, 4, 5 and the read RPC of the second SELECT will
	 * not see the ERROR as described above.
	 *
	 * Another reason is YSQL connection manager: a logical connection can
	 * run its next statement on a different physical backend of this node,
	 * and that backend learns about catalog changes from shared memory. See
	 * the caller in YBCommitTransactionContainingDDL.
	 */
	uint64_t	shared_catalog_version = YbGetSharedCatalogVersion();

	/*
	 * Wait with a 0.1-second polling interval. The maximum total wait time is
	 * the larger of:
	 *   - kBaseWaitMs (60 seconds), the historical timeout that has proved
	 *     sufficient under the default heartbeat interval; and
	 *   - kHeartbeatMultiplier heartbeat intervals, so that we always allow
	 *     enough time for several TServer->Master heartbeats to deliver the
	 *     new shared catalog version even when --heartbeat_interval_ms has
	 *     been increased (for example for multi-region deployments).
	 */
	const int	kBaseWaitMs = 60 * 1000;
	const int	kHeartbeatMultiplier = 10;
	const int	kPollIntervalUs = 100000;
	int			max_wait_ms =
		Max(kBaseWaitMs, kHeartbeatMultiplier * YBGetHeartbeatIntervalMs());
	int			max_count = max_wait_ms / (kPollIntervalUs / 1000);
	int			count = 0;

	while (shared_catalog_version < version && count++ < max_count)
	{
		/*
		 * This can happen if database MyDatabaseId is dropped by another session.
		 */
		if (shared_catalog_version == YB_CATCACHE_VERSION_UNINITIALIZED)
			return;
		/* Avoid flooding the log file, but always print for the first time. */
		if (count % 20 == 1)
			ereport(LOG,
					(errmsg("waiting for shared catalog version to reach %" PRIu64,
							version),
					 errhidestmt(true),
					 errhidecontext(true)));
		pg_usleep(kPollIntervalUs);
		shared_catalog_version = YbGetSharedCatalogVersion();
	}
	if (shared_catalog_version >= version)
	{
		if (count > 0)
			ereport(LOG,
					(errmsg("shared catalog version has reached %" PRIu64,
							shared_catalog_version),
					 errhidestmt(true),
					 errhidecontext(true)));
	}
	else
		ereport(WARNING,
				(errmsg("shared catalog version %" PRIu64 " has not reached %" PRIu64,
						shared_catalog_version, version),
				 errhidestmt(true),
				 errhidecontext(true)));
}

/*---------------------------------------------------------------------------*/
/* Transactional DDL support - Common Definitions                            */
/*---------------------------------------------------------------------------*/

static ProcessUtility_hook_type prev_ProcessUtility = NULL;
typedef struct
{
	uint64_t	applied;
	uint64_t	pending;
} YbCatalogModificationAspects;

typedef struct YbCatalogMessageList
{
	SharedInvalidationMessage *msgs;
	size_t		nmsgs;
	struct YbCatalogMessageList *next;
} YbCatalogMessageList;

/*
 * ANALYZE analyzes each table as its owner under
 * SECURITY_RESTRICTED_OPERATION, and an error leaves that context in place
 * until AbortTransaction restores the caller's. The query layer never retries
 * an ANALYZE, but it does retry an enclosing statement, e.g. SELECT f() where
 * f runs ANALYZE, and yb_restart_transaction does not abort the PG
 * transaction. In legacy DDL mode (!YBIsDdlTransactionBlockEnabled()), the
 * PG_CATCH in YBTxnDdlProcessUtility calls YBResetDdlState before the error
 * reaches that retry, and restores the context recorded here.
 * TODO(#32073): Handle such retries with transactional DDL.
 */
typedef struct YbUserIdAndSecContext
{
	bool		is_set;
	Oid			userid;
	int			sec_context;
} YbUserIdAndSecContext;

typedef struct YbDatabaseAndRelfileNodeId
{
	Oid			database_oid;
	Oid			relfilenode_id;
} YbDatabaseAndRelfileNodeOid;

typedef struct
{
	int			nesting_level;
	MemoryContext mem_context;
	YbCatalogModificationAspects catalog_modification_aspects;
	bool		is_global_ddl;
	/* set to true if the current statement being executed is a DDL */
	bool		is_top_level_ddl_active;
	NodeTag		current_stmt_node_tag;
	/*
	 * Whether the statement named by current_stmt_node_tag provably cannot
	 * increment the catalog version. See YbDdlCannotIncrementCatalogVersion.
	 */
	bool		stmt_cannot_increment_version;
	/*
	 * Whether the statement named by current_stmt_node_tag is an ANALYZE.
	 * Kept apart from current_stmt_ddl_command_tag because YbGetDdlMode
	 * clears that tag for a DDL that does not increment the catalog version,
	 * such as an ANALYZE of only temporary tables.
	 */
	bool		current_stmt_is_analyze;
	CommandTag	current_stmt_ddl_command_tag;
	CommandTag	last_stmt_ddl_command_tag;
	/*
	 * Command tag of the last top-level DDL statement of this DDL transaction.
	 * Unlike current_stmt_ddl_command_tag, this is only set for DDL statements
	 * arriving with context PROCESS_UTILITY_TOPLEVEL, so subcommands that the
	 * statement executes through SPI (for example the DDLs issued by an event
	 * trigger function) do not overwrite it. Used for reporting only.
	 */
	CommandTag	top_level_stmt_ddl_command_tag;
	/*
	 * Command tags of the statements that first made this DDL transaction a
	 * global-impact DDL and a breaking change. A top-level statement can
	 * acquire either aspect from a subcommand it executes, so these record
	 * which statement is responsible. Used for reporting only.
	 */
	CommandTag	global_ddl_command_tag;
	CommandTag	breaking_ddl_command_tag;
	Oid			database_oid;
	int			num_committed_pg_txns;
	/* Whether this transaction incremented function_cache_generation. */
	bool		function_cache_generation_bumped;

	/*
	 * This indicates whether we need to increment logical client version at
	 * commit. This is needed by Connection Manager to handle `ALTER ... SET`
	 * commands and is irrelevant when it is disabled.
	 * Note that we don't handle savepoint rollbacks here i.e. we don't unset
	 * it when we rollback to a savepoint. This is fine since an additional
	 * logical client version bump will only cause a recycling of backends used
	 * by Connection Manager, and that is harmless.
	 */
	bool increment_logical_client_version;
	/*
	 * This indicates whether the current DDL transaction is running as part of
	 * the regular transaction block.
	 *
	 * Set to false if yb_ddl_transaction_block_enabled is false.
	 *
	 * This is also false for online schema changes as they are a class of DDLs
	 * that split a single DDL into several steps. Each of these steps is a
	 * separate transaction that commits independently of the top level
	 * transaction. We need these steps to commit so that these intermediate
	 * changes are visible to all other backends. Note that an online schema
	 * change can never happen in a transaction block.
	 */
	bool		use_regular_txn_block;

	/*
	 * List of YbDatabaseAndRelfileNodeId representing tables that have been
	 * altered in the current transaction block. This is used to invalidate the
	 * cache of the altered tables upon rollback of the transaction.
	 *
	 * When yb_ddl_transaction_block_enabled is false, this list just
	 * contains the tables that have been altered as part of the current ALTER
	 * TABLE statement. Otherwise, it includes all the tables that have been
	 * altered in the transaction block i.e. could be from multiple alter table
	 * statements.
	 *
	 * Allocated inside the TopTransactionContext since it needs to be
	 * maintained for the complete transaction block. Cleared whenever
	 * ddl_transaction_state is reset.
	 */
	List	   *altered_table_ids;

	YbCatalogMessageList *committed_pg_txn_messages;
	bool		force_send_inval_messages;
	YbUserIdAndSecContext userid_and_sec_context;
} YbDdlTransactionState;

static YbDdlTransactionState ddl_transaction_state = {0};

static void YBResetEnableSpecialDDLMode();
static void YBClearDdlTransactionState();
static void YBResetDdlState();

void
YBCRecreateTransaction()
{
	if (!IsYugaByteEnabled())
		return;
	HandleYBStatus(YBCPgRecreateTransaction());
}

void
YBCRestartTransaction()
{
	if (!IsYugaByteEnabled())
		return;
	HandleYBStatus(YBCPgRestartTransaction());
}

void
YBCCommitTransaction()
{
	if (!IsYugaByteEnabled())
		return;

	/*
	 * use_regular_txn_block is only true if
	 * yb_ddl_transaction_block_enabled is true. So no need to check the
	 * flag separately.
	 */
	if (ddl_transaction_state.use_regular_txn_block)
	{
		/*
		 * The transaction contains DDL statements and uses regular transaction
		 * block.
		 */
		YBCommitTransactionContainingDDL();
		return;
	}

	HandleYBStatus(YBCPgCommitPlainTransaction());
}

void
YBCAbortTransaction()
{
	if (!IsYugaByteEnabled() || !YBTransactionsEnabled())
		return;

	/* The abort may undo a function definition change. */
	if (ddl_transaction_state.use_regular_txn_block ||
		ddl_txn_block_commit_in_progress)
		++function_cache_generation;
	ddl_txn_block_commit_in_progress = false;

	if (ddl_transaction_state.use_regular_txn_block)
		YBResetDdlState();
	/*
	 * An error after YBIncrementDdlNestingLevel outside YBTxnDdlProcessUtility,
	 * including one in the DDL commit (at nesting level 0), leaves the state
	 * set.  Its mem_context may already be freed, so do not use
	 * YBResetDdlState.
	 */
	else if (ddl_transaction_state.mem_context)
	{
		YBClearDdlTransactionState();
		YBResetEnableSpecialDDLMode();
	}

	/*
	 * If a DDL operation during a DDL txn fails, the txn will be aborted before
	 * we get here. However if there are failures afterwards (i.e. during
	 * COMMIT or catalog version increment), then we might get here as part of
	 * top level error recovery in PostgresMain() with the DDL txn state still
	 * set in pggate. Clean it up in that case.
	 */
	YbcStatus	status = YBCPgClearSeparateDdlTxnMode();

	/*
	 * RPC failures here are most likely caused by a loss of communication with
	 * the tserver.  The appropriate response depends on whether proc_exit is
	 * already in progress:
	 *
	 * - When proc_exit is in progress (e.g. backend killed via
	 *   pg_terminate_backend), PostgresMain() is no longer running and the
	 *   tserver connection may already be tearing down.  Escalating to FATAL
	 *   would trigger a second proc_exit before AbortTransaction finishes
	 *   resetting PG transaction state, causing downstream assertions.  Log a
	 *   message instead so that AbortTransaction can complete normally.
	 *   Important: use LOG not WARNING.
	 *   WARNING-level messages (elog.c) travel through shm_mq and confuse
	 *   the pg_cron's ProcessBgwTaskFeedback into overwriting a prior
	 *   'failed' job status. Some of the pg-cron tests rely on the 'failed'
	 *   status to verify that a job failure is correctly reported.
	 *
	 * - Otherwise, FATAL to close the backend immediately.  This avoids a
	 *   recursive loop where PostgresMain()'s error handler calls
	 *   AbortCurrentTransaction(), which calls back here and fails again.
	 */
	if (unlikely(status))
	{
		if (!proc_exit_inprogress)
			elog(FATAL, "Failed to abort DDL transaction: %s",
				 YBCMessageAsCString(status));
		/* Only reached when proc_exit_inprogress: elog(FATAL) does not return. */
		ereport(LOG,
				(errmsg("failed to abort DDL transaction during shutdown: %s",
						YBCMessageAsCString(status))));
		YBCFreeStatus(status);
	}

	status = YBCPgAbortPlainTransaction();
	if (unlikely(status))
	{
		if (!proc_exit_inprogress)
			elog(FATAL, "Failed to abort DML transaction: %s",
				 YBCMessageAsCString(status));
		/* Only reached when proc_exit_inprogress: elog(FATAL) does not return. */
		ereport(LOG,
				(errmsg("failed to abort DML transaction during shutdown: %s",
						YBCMessageAsCString(status))));
		YBCFreeStatus(status);
	}
}

void
YBCSetActiveSubTransaction(SubTransactionId id)
{
	HandleYBStatus(YBCPgSetActiveSubTransaction(id));
}

void
YBCRollbackToSubTransaction(SubTransactionId id)
{
	/*
	 * This function is invoked:
	 * - explicitly by user flows ("ROLLBACK TO <savepoint>" commands)
	 * - implicitly as a result of abort/commit flows
	 * - implicitly to implement exception handling in procedures and statement
	 *   retries for YugabyteDB's read committed isolation level
	 * An error in rolling back to a subtransaction is likely due to issues in
	 * communicating with the tserver. Closing the backend connection
	 * here prevents Postgres from attempting transaction error recovery, which
	 * invokes the AbortCurrentTransaction flow (via the top level error handler
	 * in PostgresMain()), and likely ending up in a PANIC'ed state due to
	 * repeated failures caused by AbortSubTransaction not being reentrant.
	 * Closing the backend here is acceptable because alternate ways of
	 * handling this failure end up trying to abort the transaction which
	 * would anyway terminate the backend on failure. Revisit this approach in
	 * case the behavior of YBCAbortTransaction changes.
	 *
	 * During proc_exit, log the error instead, as YBCAbortTransaction does:
	 * a FATAL here would skip the rest of the transaction abort.
	 */
	YbcStatus	status = YBCPgRollbackToSubTransaction(id);

	if (unlikely(status))
	{
		if (!proc_exit_inprogress)
			elog(FATAL, "Failed to rollback to subtransaction %" PRId32 ": %s",
				 id, YBCMessageAsCString(status));
		/* Only reached when proc_exit_inprogress: elog(FATAL) does not return. */
		ereport(LOG,
				(errmsg("failed to rollback to subtransaction %" PRId32
						" during shutdown: %s",
						id, YBCMessageAsCString(status))));
		YBCFreeStatus(status);
	}

	YbInvalidateTableCacheForAlteredTables();

	/* The rollback may undo a function definition change. */
	if (ddl_transaction_state.use_regular_txn_block)
	{
		++function_cache_generation;
		ddl_transaction_state.function_cache_generation_bumped = true;
	}
}

static bool yb_connected_to_template_db = false;

void
YbSetConnectedToTemplateDb()
{
	yb_connected_to_template_db = true;
}

bool
YbIsConnectedToTemplateDb()
{
	return yb_connected_to_template_db;
}

int
YbErrhintForNotSupported(int issue, const char *extra_hint)
{
	if (issue > 0)
	{
		errhint("See https://github.com/yugabyte/yugabyte-db/issues/%d. "
				"React with thumbs up to raise its priority",
				issue);
	}
	else if (issue == -2)
	{
		if (extra_hint)
		{
			errhint("%s", extra_hint);
		}
	}
	else
	{
		errhint("Please report the issue on "
				"https://github.com/YugaByte/yugabyte-db/issues");
	}
	return 0;					/* return value does not matter */
}

Oid
GetTypeId(int attrNum, TupleDesc tupleDesc)
{
	switch (attrNum)
	{
		case SelfItemPointerAttributeNumber:
			return TIDOID;
		case MinTransactionIdAttributeNumber:
			return XIDOID;
		case MinCommandIdAttributeNumber:
			return CIDOID;
		case MaxTransactionIdAttributeNumber:
			return XIDOID;
		case MaxCommandIdAttributeNumber:
			return CIDOID;
		case TableOidAttributeNumber:
			return OIDOID;
		default:
			if (attrNum > 0 && attrNum <= tupleDesc->natts)
				return TupleDescAttr(tupleDesc, attrNum - 1)->atttypid;
			else
				return InvalidOid;
	}
}

const char *
YBPgTypeOidToStr(Oid type_id)
{
	switch (type_id)
	{
		case BOOLOID:
			return "BOOL";
		case BYTEAOID:
			return "BYTEA";
		case CHAROID:
			return "CHAR";
		case NAMEOID:
			return "NAME";
		case INT8OID:
			return "INT8";
		case INT2OID:
			return "INT2";
		case INT2VECTOROID:
			return "INT2VECTOR";
		case INT4OID:
			return "INT4";
		case REGPROCOID:
			return "REGPROC";
		case TEXTOID:
			return "TEXT";
		case OIDOID:
			return "OID";
		case TIDOID:
			return "TID";
		case XIDOID:
			return "XID";
		case CIDOID:
			return "CID";
		case OIDVECTOROID:
			return "OIDVECTOR";
		case JSONOID:
			return "JSON";
		case XMLOID:
			return "XML";
		case PG_NODE_TREEOID:
			return "PG_NODE_TREE";
		case PG_NDISTINCTOID:
			return "PG_NDISTINCT";
		case PG_DEPENDENCIESOID:
			return "PG_DEPENDENCIES";
		case PG_MCV_LISTOID:
			return "PG_MCV_LIST";
		case PG_DDL_COMMANDOID:
			return "PG_DDL_COMMAND";
		case XID8OID:
			return "XID8OID";
		case POINTOID:
			return "POINT";
		case LSEGOID:
			return "LSEG";
		case PATHOID:
			return "PATH";
		case BOXOID:
			return "BOX";
		case POLYGONOID:
			return "POLYGON";
		case LINEOID:
			return "LINE";
		case FLOAT4OID:
			return "FLOAT4";
		case FLOAT8OID:
			return "FLOAT8";
		case UNKNOWNOID:
			return "UNKNOWN";
		case CIRCLEOID:
			return "CIRCLE";
		case MONEYOID:
			return "MONEY";
		case MACADDROID:
			return "MACADDR";
		case INETOID:
			return "INET";
		case CIDROID:
			return "CIDR";
		case MACADDR8OID:
			return "MACADDR8";
		case ACLITEMOID:
			return "ACLITEM";
		case BPCHAROID:
			return "BPCHAR";
		case VARCHAROID:
			return "VARCHAR";
		case DATEOID:
			return "DATE";
		case TIMEOID:
			return "TIME";
		case TIMESTAMPOID:
			return "TIMESTAMP";
		case TIMESTAMPTZOID:
			return "TIMESTAMPTZ";
		case INTERVALOID:
			return "INTERVAL";
		case TIMETZOID:
			return "TIMETZ";
		case BITOID:
			return "BIT";
		case VARBITOID:
			return "VARBIT";
		case NUMERICOID:
			return "NUMERIC";
		case REFCURSOROID:
			return "REFCURSOR";
		case REGPROCEDUREOID:
			return "REGPROCEDURE";
		case REGOPEROID:
			return "REGOPER";
		case REGOPERATOROID:
			return "REGOPERATOR";
		case REGCLASSOID:
			return "REGCLASS";
		case REGCOLLATIONOID:
			return "REGCOLLATION";
		case REGTYPEOID:
			return "REGTYPE";
		case REGROLEOID:
			return "REGROLE";
		case REGNAMESPACEOID:
			return "REGNAMESPACE";
		case UUIDOID:
			return "UUID";
		case PG_LSNOID:
			return "LSN";
		case TSVECTOROID:
			return "TSVECTOR";
		case GTSVECTOROID:
			return "GTSVECTOR";
		case TSQUERYOID:
			return "TSQUERY";
		case REGCONFIGOID:
			return "REGCONFIG";
		case REGDICTIONARYOID:
			return "REGDICTIONARY";
		case JSONBOID:
			return "JSONB";
		case JSONPATHOID:
			return "JSONPATH";
		case TXID_SNAPSHOTOID:
			return "TXID_SNAPSHOT";
		case PG_SNAPSHOTOID:
			return "PG_SNAPSHOT";
		case INT4RANGEOID:
			return "INT4RANGE";
		case NUMRANGEOID:
			return "NUMRANGE";
		case TSRANGEOID:
			return "TSRANGE";
		case TSTZRANGEOID:
			return "TSTZRANGE";
		case DATERANGEOID:
			return "DATERANGE";
		case INT8RANGEOID:
			return "INT8RANGE";
		case INT4MULTIRANGEOID:
			return "INT4MULTIRANGE";
		case NUMMULTIRANGEOID:
			return "NUMMULTIRANGE";
		case TSMULTIRANGEOID:
			return "TSMULTIRANGE";
		case TSTZMULTIRANGEOID:
			return "TSTZMULTIRANGE";
		case DATEMULTIRANGEOID:
			return "DATEMULTIRANGE";
		case INT8MULTIRANGEOID:
			return "INT8MULTIRANGE";
		case RECORDOID:
			return "RECORD";
		case RECORDARRAYOID:
			return "RECORDARRAY";
		case CSTRINGOID:
			return "CSTRING";
		case ANYOID:
			return "ANY";
		case ANYARRAYOID:
			return "ANYARRAY";
		case VOIDOID:
			return "VOID";
		case TRIGGEROID:
			return "TRIGGER";
		case EVENT_TRIGGEROID:
			return "EVENT_TRIGGER";
		case LANGUAGE_HANDLEROID:
			return "LANGUAGE_HANDLER";
		case INTERNALOID:
			return "INTERNAL";
		case ANYELEMENTOID:
			return "ANYELEMENT";
		case ANYNONARRAYOID:
			return "ANYNONARRAY";
		case ANYENUMOID:
			return "ANYENUM";
		case FDW_HANDLEROID:
			return "FDW_HANDLER";
		case INDEX_AM_HANDLEROID:
			return "INDEX_AM_HANDLER";
		case TSM_HANDLEROID:
			return "TSM_HANDLER";
		case TABLE_AM_HANDLEROID:
			return "TABLE_AM_HANDLER";
		case ANYRANGEOID:
			return "ANYRANGE";
		case ANYCOMPATIBLEOID:
			return "ANYCOMPATIBLE";
		case ANYCOMPATIBLEARRAYOID:
			return "ANYCOMPATIBLEARRAY";
		case ANYCOMPATIBLENONARRAYOID:
			return "ANYCOMPATIBLENONARRAY";
		case ANYCOMPATIBLERANGEOID:
			return "ANYCOMPATIBLERANGE";
		case ANYMULTIRANGEOID:
			return "ANYMULTIRANGE";
		case ANYCOMPATIBLEMULTIRANGEOID:
			return "ANYCOMPATIBLEMULTIRANGE";
		case PG_BRIN_BLOOM_SUMMARYOID:
			return "PG_BRIN_BLOOM_SUMMARY";
		case PG_BRIN_MINMAX_MULTI_SUMMARYOID:
			return "PG_BRIN_MINMAX_MULTI_SUMMARY";
		case BOOLARRAYOID:
			return "BOOLARRAY";
		case BYTEAARRAYOID:
			return "BYTEAARRAY";
		case CHARARRAYOID:
			return "CHARARRAY";
		case NAMEARRAYOID:
			return "NAMEARRAY";
		case INT8ARRAYOID:
			return "INT8ARRAY";
		case INT2ARRAYOID:
			return "INT2ARRAY";
		case INT2VECTORARRAYOID:
			return "INT2VECTORARRAY";
		case INT4ARRAYOID:
			return "INT4ARRAY";
		case REGPROCARRAYOID:
			return "REGPROCARRAY";
		case TEXTARRAYOID:
			return "TEXTARRAY";
		case OIDARRAYOID:
			return "OIDARRAY";
		case TIDARRAYOID:
			return "TIDARRAY";
		case XIDARRAYOID:
			return "XIDARRAY";
		case CIDARRAYOID:
			return "CIDARRAY";
		case OIDVECTORARRAYOID:
			return "OIDVECTORARRAY";
		case PG_TYPEARRAYOID:
			return "PG_TYPEARRAY";
		case PG_ATTRIBUTEARRAYOID:
			return "PG_ATTRIBUTEARRAY";
		case PG_PROCARRAYOID:
			return "PG_PROCARRAY";
		case PG_CLASSARRAYOID:
			return "PG_CLASSARRAY";
		case JSONARRAYOID:
			return "JSONARRAY";
		case XMLARRAYOID:
			return "XMLARRAY";
		case XID8ARRAYOID:
			return "XID8ARRAY";
		case POINTARRAYOID:
			return "POINTARRAY";
		case LSEGARRAYOID:
			return "LSEGARRAY";
		case PATHARRAYOID:
			return "PATHARRAY";
		case BOXARRAYOID:
			return "BOXARRAY";
		case POLYGONARRAYOID:
			return "POLYGONARRAY";
		case LINEARRAYOID:
			return "LINEARRAY";
		case FLOAT4ARRAYOID:
			return "FLOAT4ARRAY";
		case FLOAT8ARRAYOID:
			return "FLOAT8ARRAY";
		case CIRCLEARRAYOID:
			return "CIRCLEARRAY";
		case MONEYARRAYOID:
			return "MONEYARRAY";
		case MACADDRARRAYOID:
			return "MACADDRARRAY";
		case INETARRAYOID:
			return "INETARRAY";
		case CIDRARRAYOID:
			return "CIDRARRAY";
		case MACADDR8ARRAYOID:
			return "MACADDR8ARRAY";
		case ACLITEMARRAYOID:
			return "ACLITEMARRAY";
		case BPCHARARRAYOID:
			return "BPCHARARRAY";
		case VARCHARARRAYOID:
			return "VARCHARARRAY";
		case DATEARRAYOID:
			return "DATEARRAY";
		case TIMEARRAYOID:
			return "TIMEARRAY";
		case TIMESTAMPARRAYOID:
			return "TIMESTAMPARRAY";
		case TIMESTAMPTZARRAYOID:
			return "TIMESTAMPTZARRAY";
		case INTERVALARRAYOID:
			return "INTERVALARRAY";
		case TIMETZARRAYOID:
			return "TIMETZARRAY";
		case BITARRAYOID:
			return "BITARRAY";
		case VARBITARRAYOID:
			return "VARBITARRAY";
		case NUMERICARRAYOID:
			return "NUMERICARRAY";
		case REFCURSORARRAYOID:
			return "REFCURSORARRAY";
		case REGPROCEDUREARRAYOID:
			return "REGPROCEDUREARRAY";
		case REGOPERARRAYOID:
			return "REGOPERARRAY";
		case REGOPERATORARRAYOID:
			return "REGOPERATORARRAY";
		case REGCLASSARRAYOID:
			return "REGCLASSARRAY";
		case REGCOLLATIONARRAYOID:
			return "REGCOLLATIONARRAY";
		case REGTYPEARRAYOID:
			return "REGTYPEARRAY";
		case REGROLEARRAYOID:
			return "REGROLEARRAYOID";
		case REGNAMESPACEARRAYOID:
			return "REGNAMESPACEARRAYOID";
		case UUIDARRAYOID:
			return "UUIDARRAY";
		case PG_LSNARRAYOID:
			return "PG_LSNARRAY";
		case TSVECTORARRAYOID:
			return "TSVECTORARRAY";
		case GTSVECTORARRAYOID:
			return "GTSVECTORARRAY";
		case TSQUERYARRAYOID:
			return "TSQUERYARRAY";
		case REGCONFIGARRAYOID:
			return "REGCONFIGARRAY";
		case REGDICTIONARYARRAYOID:
			return "REGDICTIONARYARRAY";
		case JSONBARRAYOID:
			return "JSONBARRAY";
		case JSONPATHARRAYOID:
			return "JSONPATHARRAY";
		case TXID_SNAPSHOTARRAYOID:
			return "TXID_SNAPSHOTARRAY";
		case PG_SNAPSHOTARRAYOID:
			return "PG_SNAPSHOTARRAY";
		case INT4RANGEARRAYOID:
			return "INT4RANGEARRAY";
		case NUMRANGEARRAYOID:
			return "NUMRANGEARRAY";
		case TSRANGEARRAYOID:
			return "TSRANGEARRAY";
		case TSTZRANGEARRAYOID:
			return "TSTZRANGEARRAY";
		case DATERANGEARRAYOID:
			return "DATERANGEARRAY";
		case INT8RANGEARRAYOID:
			return "INT8RANGEARRAY";
		case INT4MULTIRANGEARRAYOID:
			return "INT4MULTIRANGEARRAY";
		case NUMMULTIRANGEARRAYOID:
			return "NUMMULTIRANGEARRAY";
		case TSMULTIRANGEARRAYOID:
			return "TSMULTIRANGEARRAY";
		case TSTZMULTIRANGEARRAYOID:
			return "TSTZMULTIRANGEARRAY";
		case DATEMULTIRANGEARRAYOID:
			return "DATEMULTIRANGEARRAY";
		case INT8MULTIRANGEARRAYOID:
			return "INT8MULTIRANGEARRAY";
		case CSTRINGARRAYOID:
			return "CSTRINGARRAY";
		case BSONOID:
			return "BSON";
		case GRAPHIDOID:
			return "GRAPHID";
		default:
			return "user_defined_type";
	}
}

const char *
YBCPgDataTypeToStr(YbcPgDataType yb_type)
{
	switch (yb_type)
	{
		case YB_YQL_DATA_TYPE_NOT_SUPPORTED:
			return "NOT_SUPPORTED";
		case YB_YQL_DATA_TYPE_UNKNOWN_DATA:
			return "UNKNOWN_DATA";
		case YB_YQL_DATA_TYPE_NULL_VALUE_TYPE:
			return "NULL_VALUE_TYPE";
		case YB_YQL_DATA_TYPE_INT8:
			return "INT8";
		case YB_YQL_DATA_TYPE_INT16:
			return "INT16";
		case YB_YQL_DATA_TYPE_INT32:
			return "INT32";
		case YB_YQL_DATA_TYPE_INT64:
			return "INT64";
		case YB_YQL_DATA_TYPE_STRING:
			return "STRING";
		case YB_YQL_DATA_TYPE_BOOL:
			return "BOOL";
		case YB_YQL_DATA_TYPE_FLOAT:
			return "FLOAT";
		case YB_YQL_DATA_TYPE_DOUBLE:
			return "DOUBLE";
		case YB_YQL_DATA_TYPE_BINARY:
			return "BINARY";
		case YB_YQL_DATA_TYPE_TIMESTAMP:
			return "TIMESTAMP";
		case YB_YQL_DATA_TYPE_DECIMAL:
			return "DECIMAL";
		case YB_YQL_DATA_TYPE_VARINT:
			return "VARINT";
		case YB_YQL_DATA_TYPE_INET:
			return "INET";
		case YB_YQL_DATA_TYPE_LIST:
			return "LIST";
		case YB_YQL_DATA_TYPE_MAP:
			return "MAP";
		case YB_YQL_DATA_TYPE_SET:
			return "SET";
		case YB_YQL_DATA_TYPE_UUID:
			return "UUID";
		case YB_YQL_DATA_TYPE_TIMEUUID:
			return "TIMEUUID";
		case YB_YQL_DATA_TYPE_TUPLE:
			return "TUPLE";
		case YB_YQL_DATA_TYPE_TYPEARGS:
			return "TYPEARGS";
		case YB_YQL_DATA_TYPE_USER_DEFINED_TYPE:
			return "USER_DEFINED_TYPE";
		case YB_YQL_DATA_TYPE_FROZEN:
			return "FROZEN";
		case YB_YQL_DATA_TYPE_DATE:
			return "DATE";
		case YB_YQL_DATA_TYPE_TIME:
			return "TIME";
		case YB_YQL_DATA_TYPE_JSONB:
			return "JSONB";
		case YB_YQL_DATA_TYPE_UINT8:
			return "UINT8";
		case YB_YQL_DATA_TYPE_UINT16:
			return "UINT16";
		case YB_YQL_DATA_TYPE_UINT32:
			return "UINT32";
		case YB_YQL_DATA_TYPE_UINT64:
			return "UINT64";
		case YB_YQL_DATA_TYPE_BSON:
			return "BSON";
		default:
			return "unknown";
	}
}

void
YBReportIfYugaByteEnabled()
{
	if (YBIsEnabledInPostgresEnvVar())
	{
		ereport(LOG,
				(errmsg("YugaByte is ENABLED in PostgreSQL. Transactions are %s.",
						(YBCIsEnvVarTrue("YB_PG_TRANSACTIONS_ENABLED") ?
						 "enabled" :
						 "disabled"))));
	}
	else
	{
		ereport(LOG,
				(errmsg("YugaByte is NOT ENABLED -- "
						"this is a vanilla PostgreSQL server!")));
	}
}

bool
YBShouldRestartAllChildrenIfOneCrashes()
{
	if (!YBIsEnabledInPostgresEnvVar())
	{
		ereport(LOG, (errmsg("YBShouldRestartAllChildrenIfOneCrashes returning 0, YBIsEnabledInPostgresEnvVar is false")));
		return true;
	}
	/*
	 * We will use PostgreSQL's default behavior (restarting all children if one of them crashes)
	 * if the flag env variable is not specified or the file pointed by it does not exist.
	 */
	return YBCIsEnvVarTrueWithDefault("FLAGS_yb_pg_terminate_child_backend", true);
}

const char *
YBCGetDatabaseName(Oid relid)
{
	/*
	 * Hardcode the names for system db since the cache might not
	 * be initialized during initdb (bootstrap mode).
	 * For shared rels (e.g. pg_database) we may not have a database id yet,
	 * so assuming template1 in that case since that's where shared tables are
	 * stored in YB.
	 * TODO Eventually YB should switch to using oid's everywhere so
	 * that dbname and schemaname should not be needed at all.
	 */
	if (MyDatabaseId == Template1DbOid || IsSharedRelation(relid))
		return "template1";
	else
		return get_database_name(MyDatabaseId);
}

const char *
YBCGetSchemaName(Oid schemaoid)
{
	/*
	 * Hardcode the names for system namespaces since the cache might not
	 * be initialized during initdb (bootstrap mode).
	 * TODO Eventually YB should switch to using oid's everywhere so
	 * that dbname and schemaname should not be needed at all.
	 */
	if (IsCatalogNamespace(schemaoid))
		return "pg_catalog";
	else if (IsToastNamespace(schemaoid))
		return "pg_toast";
	else
		return get_namespace_name(schemaoid);
}

Oid
YBCGetDatabaseOid(Relation rel)
{
	return YBCGetDatabaseOidFromShared(rel->rd_rel->relisshared,
									   rel->belongs_to_yb_system_db);
}

Oid
YBCGetDatabaseOidByRelid(Oid relid)
{
	Relation	relation = RelationIdGetRelation(relid);
	bool		relisshared = relation->rd_rel->relisshared;
	bool		belongs_to_yb_system_db = relation->belongs_to_yb_system_db;

	RelationClose(relation);
	return YBCGetDatabaseOidFromShared(relisshared,
									   belongs_to_yb_system_db);
}

Oid
YbSystemDbOid()
{
	if (yb_system_db_oid_cache == InvalidOid)
		yb_system_db_oid_cache = get_database_oid(YbSystemDbName, true);
	return yb_system_db_oid_cache;
}

Oid
YBCGetDatabaseOidFromShared(bool relisshared, bool belongs_to_yb_system_db)
{
	Assert(!relisshared || !belongs_to_yb_system_db);
	return relisshared ? Template1DbOid :
		(belongs_to_yb_system_db ? YbSystemDbOid() : MyDatabaseId);
}

void
YBRaiseNotSupportedSignal(const char *msg, int issue_no, int signal_level)
{
	if (issue_no > 0)
	{
		ereport(signal_level,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("%s", msg),
				 errhint("See https://github.com/yugabyte/yugabyte-db/issues/%d. "
						 "React with thumbs up to raise its priority", issue_no)));
	}
	else
	{
		ereport(signal_level,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("%s", msg),
				 errhint("Please report the issue on "
						 "https://github.com/YugaByte/yugabyte-db/issues")));
	}
}

double
PowerWithUpperLimit(double base, int exp, double upper_limit)
{
	assert(base >= 1);
	assert(exp >= 0);

	double		res = 1.0;

	while (exp)
	{
		if (exp & 1)
			res *= base;
		if (res >= upper_limit)
			return upper_limit;

		exp = exp >> 1;
		base *= base;
	}
	return res;
}

bool
YbWholeRowAttrRequired(Relation relation, Relation root_relation,
					   CmdType operation)
{
	Assert(IsYBRelation(relation));

	/*
	 * For UPDATE, wholerow attribute is required to get the values of unchanged
	 * columns.
	 */
	if (operation == CMD_UPDATE)
		return true;

	if (operation != CMD_DELETE)
		return false;

	/*
	 * For DELETE, wholerow is required for tables with:
	 * 1. secondary indexes to remove index entries.
	 * 2. row triggers to pass the old row for trigger execution.
	 */
	if (YBRelHasSecondaryIndices(relation) ||
		YBRelHasOldRowTriggers(relation, operation))
		return true;

	/*
	 * For a leaf in an inheritance/partition hierarchy, the wholerow attribute
	 * is also needed when the relation explicitly named in the query (PG's
	 * "root" result relation, mtstate->rootResultRelInfo) has an AFTER DELETE
	 * transition table.  "Root" here is the query's named target, not the
	 * topmost ancestor in the hierarchy -- statement-level triggers fire only
	 * on the relation named in the SQL, so no intermediate parent matters.
	 * Unlike heap tables (where GetTupleForTrigger can re-fetch the old tuple
	 * via ctid), YB needs the wholerow junk attribute to supply old tuples
	 * for that transition-table capture.
	 *
	 * The caller passes root_relation only when it is already open; this
	 * function does not open any relation itself, so callers without it in
	 * hand should pass NULL (and open the query's target themselves only if
	 * this function returns false on the basic check).
	 */
	if (root_relation != NULL && root_relation != relation)
	{
		TriggerDesc *root_trigdesc = root_relation->trigdesc;

		if (root_trigdesc && root_trigdesc->trig_delete_old_table)
			return true;
	}

	return false;
}

/*------------------------------------------------------------------------------
 * YB GUC variables.
 *------------------------------------------------------------------------------
 */

bool		yb_enable_create_with_table_oid = false;
int			yb_index_state_flags_update_delay = 0;
bool		yb_enable_expression_pushdown = true;
bool		yb_enable_ioc_do_nothing_pushdown = false;
bool		yb_enable_distinct_pushdown = true;
bool		yb_enable_index_aggregate_pushdown = true;
bool		yb_enable_primary_key_decode_from_index = false;
bool		yb_enable_optimizer_statistics = false;
bool		yb_make_next_ddl_statement_nonbreaking = false;
bool		yb_make_next_ddl_statement_nonincrementing = false;
bool		yb_plpgsql_disable_prefetch_in_for_query = false;
bool		yb_enable_sequence_pushdown = true;
bool		yb_disable_wait_for_backends_catalog_version = false;
bool		yb_enable_base_scans_cost_model = false;
bool		yb_prefetch_column_statistics = true;
bool		yb_enable_update_reltuples_after_create_index = false;
bool		yb_enable_index_backfill_scan_optimization = false;
int			yb_wait_for_backends_catalog_version_timeout = 15 * 60 * 1000;	/* 15 min */
bool		yb_prefer_bnl = false;
bool		yb_explain_hide_non_deterministic_fields = false;
bool		yb_enable_saop_pushdown = true;
int			yb_toast_catcache_threshold = 2048; /* 2 KB */
bool		yb_allow_prehashed_passwords = true;
int			yb_password_reuse_history = 0;
int			yb_password_reuse_interval = 0;
int			yb_catcache_list_from_preloaded_limit = 100000;
int			yb_parallel_range_size = 16 * 1024 * 1024;
bool		yb_disable_parallel_query_in_ddl = true;
bool		yb_enable_advanced_index_cond_fold = true;
bool		yb_enable_pg_subscription = false;
int			yb_insert_on_conflict_read_batch_size = 1024;
bool		yb_enable_fkey_catcache = true;
bool		yb_enable_fkey_batched_docdb_lookup_when_types_mismatch = true;
bool		yb_enable_nop_alter_role_optimization = true;
bool		yb_alter_type_reuse_expr_and_partial_indexes = true;
bool		yb_enable_inplace_index_update = true;
bool		yb_ignore_freeze_with_copy = true;
bool		yb_enable_docdb_vector_type = false;
bool		yb_enable_xcluster_analyze_replication = false;
bool		yb_enable_colocated_tables_with_tablespaces = true;

/* Deprecated; see pg_yb_utils.h. Value is not read for lock behavior. */
bool		yb_silence_advisory_locks_not_supported_error = false;
bool		yb_enable_invalidation_messages = true;
bool		yb_enable_invalidate_table_cache_entry = true;
int			yb_invalidation_message_expiration_secs = 10;
int			yb_max_num_invalidation_messages = 8192;
int			yb_ddl_wait_for_master_prefetch_drain_ms = 30000;
bool		yb_enable_parallel_scan_colocated = true;
bool		yb_enable_parallel_scan_hash_sharded = false;
bool		yb_enable_parallel_scan_range_sharded = false;
bool		yb_enable_parallel_scan_system = false;
bool        yb_test_make_all_ddl_statements_incrementing = false;
bool		yb_always_increment_catalog_version_on_ddl = true;
bool		yb_enable_negative_catcache_entries = true;
bool		yb_enable_new_relation_fastpath_write = true;
bool		yb_enable_new_relation_fastpath_write_in_txn_blocks = kEnableDdlTransactionBlocks;

/* DEPRECATED */
bool		yb_enable_advisory_locks = true;


YBUpdateOptimizationOptions yb_update_optimization_options = {
	.has_infra = true,
	.is_enabled = true,
	.num_cols_to_compare = 50,
	.max_cols_size_to_compare = 10 * 1024
};

YbQpmConfiguration yb_qpm_configuration = {
	.track = YB_QPM_TRACK_ALL,
	.cache_replacement_algorithm = YB_QPM_SIMPLE_CLOCK_LRU,
	.max_cache_size = 5000,
	.track_catalog_queries = true,
	.plan_format = EXPLAIN_FORMAT_JSON,
	.verbose_plans = false,
	.compress_text = true,
	.show_max_exec_params = true
};

bool		yb_speculatively_execute_pl_statements = false;
bool		yb_whitelist_extra_stmts_for_pl_speculative_execution = false;

/*------------------------------------------------------------------------------
 * YB Debug utils.
 *------------------------------------------------------------------------------
 */

bool		yb_debug_log_docdb_error_backtrace = false;

bool		yb_debug_original_backtrace_format = false;

bool		yb_debug_log_internal_restarts = false;

bool		yb_is_non_atomic_commit_done = false;

bool		yb_enable_retry_after_non_atomic_commit = false;

char	   *yb_extra_commands_to_retry_string = NULL;
bool	   *yb_extra_commands_to_retry = NULL;

char	   *yb_extra_commands_to_retry_in_proc_string = NULL;
bool	   *yb_extra_commands_to_retry_in_proc = NULL;

bool		yb_test_system_catalogs_creation = false;

int			yb_test_sleep_before_executor_start_ms = 0;

int			yb_test_fail_next_ddl = 0;
bool		yb_test_fail_stale_catalog_message_check = false;
bool		yb_enable_stale_catalog_prefetch = true;

bool		yb_test_fail_drop_after_heap_drop = false;

bool		yb_force_catalog_update_on_next_ddl = false;

bool		yb_test_fail_all_drops = false;

bool		yb_test_analyze_dont_reset_mutations = false;

bool		yb_test_invalidate_relcache_in_planner = false;

bool		yb_test_fail_next_inc_catalog_version = false;

int			yb_test_ybgin_unsupported_disabled_nodes = 2;

char	   *yb_test_block_index_phase = "";

char	   *yb_test_fail_index_state_change = "";

char	   *yb_default_replica_identity = "CHANGE";

char	   *yb_dist_tracecontext = NULL;
double		yb_dist_trace_sample_rate = 0.0;

YbcOtelSpanContext yb_guc_remote_span_ctx = NULL;

bool		yb_test_fail_table_rewrite_after_creation = false;
bool		yb_test_preload_catalog_tables = false;

bool		yb_test_table_rewrite_keep_old_table = false;
bool		yb_test_collation = false;
bool		yb_test_inval_message_portability = false;
int			yb_test_delay_after_applying_inval_message_ms = 0;
int			yb_test_delay_set_local_tserver_inval_message_ms = 0;
int			yb_test_delay_relation_grant_update_ms = 0;
double		yb_test_delay_next_ddl = 0;
int			yb_test_reset_retry_counts = -1;
int			yb_test_force_parallel = YB_FORCE_PARALLEL_OFF;
bool		yb_test_walsender_keepalive_after_each_record = false;

/*
 * These two GUC variables are used together to control whether DDL atomicity
 * is enabled. See comments for the gflag --ysql_yb_enable_ddl_atomicity_infra
 * in common_flags.cc.
 */
bool		yb_enable_ddl_atomicity_infra = true;
bool		yb_ddl_rollback_enabled = false;

bool		yb_enable_replication_origin_shared = true;

bool		yb_use_hash_splitting_by_default = true;

bool		yb_xcluster_automatic_mode_target_ddl = false;

bool		yb_xcluster_invalid_index_ddl_check = true;

bool		yb_enable_ddl_name_locks = false;

/* Nesting depth of the DDL statements being run, see "Name locks" below. */
int			yb_ddl_stmt_depth = 0;

bool		yb_enable_extended_sql_codes = false;

bool		yb_user_ddls_preempt_auto_analyze = true;

bool		yb_enable_pg_stat_statements_rpc_stats = true;

bool		yb_enable_pg_stat_statements_docdb_metrics = true;

bool		yb_enable_global_views = false;

int			yb_parallel_fetch_row_limit = 1024;
int			yb_parallel_fetch_size_limit = 0;

bool
yb_is_federated_yb_foreign_table(Oid relid)
{
	ForeignTable *table;
	ForeignServer *server;
	ListCell   *lc;

	table = GetForeignTable(relid);
	server = GetForeignServer(table->serverid);

	foreach(lc, server->options)
	{
		DefElem    *def = (DefElem *) lfirst(lc);

		if (strcmp(def->defname, "server_type") == 0)
			return pg_strcasecmp(defGetString(def),
								 "federatedYugabyteDB") == 0;
	}

	return false;
}

const char *
YBDatumToString(Datum datum, Oid typid)
{
	Oid			typoutput = InvalidOid;
	bool		typisvarlena = false;

	getTypeOutputInfo(typid, &typoutput, &typisvarlena);
	return OidOutputFunctionCall(typoutput, datum);
}

const char *
YbHeapTupleToStringWithIsOmitted(HeapTuple tuple, TupleDesc tupleDesc,
								 bool *is_omitted)
{
	/*
	 * sanity checks
	 */
	Assert(tuple != NULL);

	const char *result;
	TupleTableSlot *slot = MakeTupleTableSlot(tupleDesc, &TTSOpsHeapTuple, 0);

	ExecStoreHeapTuple(tuple, slot, false);
	result = YbSlotToStringWithIsOmitted(slot, is_omitted);
	ExecDropSingleTupleTableSlot(slot);
	return result;
}

const char *
YbSlotToString(TupleTableSlot *slot)
{
	return YbSlotToStringWithIsOmitted(slot, NULL);
}

const char *
YbSlotToStringWithIsOmitted(TupleTableSlot *slot, bool *is_omitted)
{
	/*
	 * sanity checks
	 */
	Assert(slot != NULL);
	Assert(slot->tts_tupleDescriptor != NULL);

	Datum		attr = (Datum) 0;
	int			natts = slot->tts_tupleDescriptor->natts;
	bool		isnull = false;
	StringInfoData buf;

	initStringInfo(&buf);

	appendStringInfoChar(&buf, '(');
	if (!TTS_EMPTY(slot))
	{
		for (int attnum = 1; attnum <= natts; ++attnum)
		{
			attr = slot_getattr(slot, attnum, &isnull);
			if (is_omitted && is_omitted[attnum - 1])
			{
				appendStringInfoString(&buf, "omitted");
			}
			else if (isnull)
			{
				appendStringInfoString(&buf, "null");
			}
			else
			{
				Oid			typid = TupleDescAttr(slot->tts_tupleDescriptor, attnum - 1)->atttypid;

				appendStringInfoString(&buf, YBDatumToString(attr, typid));
			}

			if (attnum != natts)
			{
				appendStringInfoString(&buf, ", ");
			}
		}
	}
	appendStringInfoChar(&buf, ')');
	return buf.data;
}

bool
YBIsInitDbAlreadyDone()
{
	bool		done = false;

	HandleYBStatus(YBCPgIsInitDbDone(&done));
	return done;
}

/*---------------------------------------------------------------------------*/
/* Transactional DDL support - Functioning                                   */
/*---------------------------------------------------------------------------*/

static void
MergeCatalogModificationAspects(YbCatalogModificationAspects *aspects,
								bool apply)
{
	if (apply)
		aspects->applied |= aspects->pending;
	aspects->pending = 0;
}

static void
YBResetEnableSpecialDDLMode()
{
	/*
	 * Reset yb_make_next_ddl_statement_nonbreaking to avoid its further side
	 * effect that may not be intended.
	 *
	 * Also, reset Connection Manager cache if the value was cached to begin
	 * with.
	 */
	if (YbIsClientYsqlConnMgr() && yb_make_next_ddl_statement_nonbreaking)
		YbSendParameterStatusForConnectionManager("yb_make_next_ddl_statement_nonbreaking", "false");
	yb_make_next_ddl_statement_nonbreaking = false;

	/*
	 * Reset yb_make_next_ddl_statement_nonincrementing to avoid its further side
	 * effect that may not be intended.
	 *
	 * Also, reset Connection Manager cache if the value was cached to begin
	 * with.
	 */
	if (YbIsClientYsqlConnMgr() && yb_make_next_ddl_statement_nonincrementing)
		YbSendParameterStatusForConnectionManager("yb_make_next_ddl_statement_nonincrementing", "false");
	yb_make_next_ddl_statement_nonincrementing = false;
}

/*
 * Release all space allocated in the yb_memctx of a context and all of
 * its descendants, but don't delete the yb_memctx themselves.
 */
static YbcStatus
YbMemCtxReset(MemoryContext context)
{
	Assert(MemoryContextIsValid(context));
	for (MemoryContext child = context->firstchild;
		 child != NULL;
		 child = child->nextchild)
	{
		YbcStatus	status = YbMemCtxReset(child);

		if (status)
			return status;
	}
	return context->yb_memctx ? YBCPgResetMemctx(context->yb_memctx) : NULL;
}

static void
YBClearDdlTransactionState()
{
	if (ddl_transaction_state.altered_table_ids != NIL)
	{
		list_free(ddl_transaction_state.altered_table_ids);
		ddl_transaction_state.altered_table_ids = NIL;
	}

	ddl_transaction_state = (YbDdlTransactionState)
	{
	};
}

static void
YBResetDdlState()
{
	YbcStatus	status = NULL;

	if (ddl_transaction_state.mem_context)
	{
		if (CurrentMemoryContext == ddl_transaction_state.mem_context)
			MemoryContextSwitchTo(ddl_transaction_state.mem_context->parent);

		/*
		 * Reset the yb_memctx of the ddl memory context including its
		 * descendants. This is to ensure that all the operations in this ddl
		 * transaction are completed before we abort the ddl transaction. For
		 * example, when a ddl transaction aborts there may be a PgDocOp in
		 * this ddl transaction which still has a pending Perform operation to
		 * pre-fetch the next batch of rows and the Perform's RPC call has not
		 * completed yet. Releasing the ddl memory context will trigger the
		 * call to ~PgDocOp where we'll wait for the pending operation to
		 * complete. Because all the objects allocated during this ddl
		 * transaction are released, we assume they are no longer needed after
		 * the ddl transaction aborts.
		 */
		status = YbMemCtxReset(ddl_transaction_state.mem_context);
	}

	bool		use_regular_txn_block = ddl_transaction_state.use_regular_txn_block;

	if (ddl_transaction_state.userid_and_sec_context.is_set)
	{
		SetUserIdAndSecContext(ddl_transaction_state.userid_and_sec_context.userid,
							   ddl_transaction_state.userid_and_sec_context.sec_context);
	}

	YBClearDdlTransactionState();
	YBResetEnableSpecialDDLMode();
	/*
	 * If the DDL uses the regular transaction block, then we are not in a
	 * separate DDL transaction mode. The ddl_state stored in PGGate will be
	 * cleared up as part of the abort of the regular transaction.
	 */
	if (!use_regular_txn_block)
		HandleYBStatus(YBCPgClearSeparateDdlTxnMode());
	HandleYBStatus(status);
}

/*
 * A query layer retry does not abort the transaction, so it must drop the DDL
 * state left by an error after YBIncrementDdlNestingLevel outside
 * YBTxnDdlProcessUtility.  As in YBCAbortTransaction, mem_context may already
 * be freed.  A failed commit RPC leaves only the pggate state.
 */
void
YbClearDdlStateBeforeRetry()
{
	if (YBIsDdlTransactionBlockEnabled())
		return;

	if (ddl_transaction_state.mem_context)
	{
		YBClearDdlTransactionState();
		YBResetEnableSpecialDDLMode();
	}
	HandleYBStatus(YBCPgClearSeparateDdlTxnMode());
}

bool
YBIsDdlTransactionBlockEnabled()
{
	return YBCIsDdlTransactionBlockEnabled();
}

int
YBGetDdlNestingLevel()
{
	return ddl_transaction_state.nesting_level;
}

NodeTag
YBGetCurrentStmtDdlNodeTag()
{
	return ddl_transaction_state.current_stmt_node_tag;
}

CommandTag
YBGetCurrentStmtDdlCommandTag()
{
	return ddl_transaction_state.current_stmt_ddl_command_tag;
}

CommandTag
YBGetTopLevelStmtDdlCommandTag()
{
	return ddl_transaction_state.top_level_stmt_ddl_command_tag;
}

CommandTag
YBGetGlobalDdlCommandTag()
{
	return ddl_transaction_state.global_ddl_command_tag;
}

CommandTag
YBGetBreakingDdlCommandTag()
{
	return ddl_transaction_state.breaking_ddl_command_tag;
}

bool
YBIsCurrentStmtDdl()
{
	return ddl_transaction_state.is_top_level_ddl_active;
}

bool
YBCurrentStmtCannotIncrementCatalogVersion()
{
	return ddl_transaction_state.stmt_cannot_increment_version;
}

static bool
YBIsCurrentStmtCreateFunction()
{
	return ddl_transaction_state.current_stmt_node_tag == T_CreateFunctionStmt;
}

bool
YBGetDdlUseRegularTransactionBlock()
{
	return ddl_transaction_state.use_regular_txn_block;
}

/*
 * True while YBCommitTransactionContainingDDL commits a transaction with DDL
 * transaction state (use_regular_txn_block), which a DDL statement or a
 * catalog change registered through YBAddDdlTxnState sets: from just before it
 * clears that state and sends the commit RPC, until that RPC succeeds or the
 * transaction is aborted.
 */
bool
YBIsDdlTxnBlockCommitInProgress()
{
	return ddl_txn_block_commit_in_progress;
}

/*
 * Whether the current transaction takes object locks. pggate decides it, for
 * the locks it sends and for this. A transaction without locks does not refresh
 * its catalog cache when PG acquires a lock. An autonomous DDL transaction, for
 * one, reads the catalog at its own read time, so a refresh would record the
 * new catalog version with entries from before it.
 */
bool
YbUsingObjectLocksLocally(void)
{
	return YBCPgUsingObjectLocksLocally();
}

void
YBGetDdlOriginalStmtState(YbDdlOriginalStmtState *state)
{
	state->node_tag = ddl_transaction_state.current_stmt_node_tag;
	state->command_tag = ddl_transaction_state.current_stmt_ddl_command_tag;
	state->is_analyze = ddl_transaction_state.current_stmt_is_analyze;
	state->is_top_level_ddl_active = ddl_transaction_state.is_top_level_ddl_active;
}

void
YBSetDdlOriginalStmtState(const YbDdlOriginalStmtState *state)
{
	ddl_transaction_state.current_stmt_node_tag = state->node_tag;
	ddl_transaction_state.current_stmt_ddl_command_tag = state->command_tag;
	ddl_transaction_state.current_stmt_is_analyze = state->is_analyze;
	ddl_transaction_state.is_top_level_ddl_active = state->is_top_level_ddl_active;
}

void
YbSetIsGlobalDDL()
{
	ddl_transaction_state.is_global_ddl = true;
	/*
	 * Remember which statement made this DDL global-impact. Only the first one
	 * is recorded: that is the statement that introduced the global impact,
	 * the ones after it merely inherit it.
	 */
	if (ddl_transaction_state.global_ddl_command_tag == CMDTAG_UNKNOWN)
		ddl_transaction_state.global_ddl_command_tag =
			ddl_transaction_state.current_stmt_ddl_command_tag;
}

static bool
CheckIsAnalyzeDDL()
{
	return ddl_transaction_state.current_stmt_is_analyze;
}

void
YbTrackAlteredTableId(Oid relid)
{
	MemoryContext oldcontext;

	Assert(TopTransactionContext != NULL);
	oldcontext = MemoryContextSwitchTo(TopTransactionContext);

	YbDatabaseAndRelfileNodeOid *entry;

	entry = (YbDatabaseAndRelfileNodeOid *) palloc0(sizeof(YbDatabaseAndRelfileNodeOid));
	entry->database_oid = YBCGetDatabaseOidByRelid(relid);
	entry->relfilenode_id = YbGetRelfileNodeIdFromRelId(relid);

	ddl_transaction_state.altered_table_ids =
		lappend(ddl_transaction_state.altered_table_ids, entry);
	MemoryContextSwitchTo(oldcontext);
}

/*
 * YbLockDatabaseToBlockDdlConcurrency
 *
 * ysql_enable_concurrent_ddl takes effect only in a transaction with global
 * object locks. Turning it off is a guardrail that reduces DDL concurrency:
 * the DDL transactions in one database that increment the catalog version
 * then run one at a time, even on unrelated objects. Each takes this lock in
 * EXCLUSIVE mode on its own database and holds it until it ends. With the
 * flag on, no DDL takes the lock, and object locks alone order DDLs.
 *
 * With the flag off, these still run concurrently with other DDLs:
 * - A DDL whose mode does not increment the catalog version, such as CREATE
 *   TEMP TABLE. A later DDL of its transaction that does takes the lock then.
 * - An ANALYZE from the auto-analyze service, so that background statistics
 *   collection never holds up the DDLs in its database.
 * - A DDL in another database. A global DDL, one that changes a shared
 *   catalog and increments the catalog version of every database, takes the
 *   lock only in the database it runs in, so it does not wait for the DDLs in
 *   other databases.
 * - CREATE DATABASE. It changes no object in the database it runs in.
 *   CREATE DATABASE ... TEMPLATE <db> waits for the master to clone, and the
 *   clone replays the source schema, then allows connections to the new
 *   database, through ysqlsh sessions connected to the default database
 *   (yugabyte), each running a DDL there. Had the outer statement held the
 *   lock, a clone issued from that database would wait for itself until it
 *   timed out.
 * - A DDL in a yb_binary_restore session, which replays a ysql_dump or
 *   ysql_dumpall script, as a clone or a backup restore does.
 */
void
YbLockDatabaseToBlockDdlConcurrency(YbDdlMode mode)
{
	if (!*YBCGetGFlags()->ysql_enable_concurrent_ddl &&
		YBCUsingObjectLocksGloballyForCurrentTxn() &&
		(mode & YB_SYS_CAT_MOD_ASPECT_VERSION_INCREMENT) &&
		!(yb_use_internal_auto_analyze_service_conn && CheckIsAnalyzeDDL()) &&
		ddl_transaction_state.current_stmt_node_tag != T_CreatedbStmt &&
		!yb_binary_restore)
		LockDatabaseObject(YbDdlConcurrencyLockOid, InvalidOid, 0,
						   ExclusiveLock);
}

void
YBIncrementDdlNestingLevel(YbDdlMode mode)
{
	if (YBIsDdlTransactionBlockEnabled() && IsTransactionBlock())
	{
		elog(ERROR,
				"YBIncrementDdlNestingLevel: autonomous DDL not exepcted inside a transaction block");
	}

	if (ddl_transaction_state.nesting_level == 0)
	{
		/*
		 * Restart couting the number of committed PG transactions during
		 * this YB DDL transaction.
		 */
		ddl_transaction_state.num_committed_pg_txns = 0;
		ddl_transaction_state.mem_context =
			AllocSetContextCreate(CurrentMemoryContext,
								  "aux ddl memory context",
								  ALLOCSET_DEFAULT_SIZES);

		MemoryContextSwitchTo(ddl_transaction_state.mem_context);
		ddl_transaction_state.use_regular_txn_block = false;
		HandleYBStatus(YBCPgEnterSeparateDdlTxnMode());

		if (yb_force_catalog_update_on_next_ddl)
		{
			YBCDdlEnableForceCatalogModification();
			yb_force_catalog_update_on_next_ddl = false;
			if (YbIsClientYsqlConnMgr())
				YbSendParameterStatusForConnectionManager("yb_force_catalog_update_on_next_ddl",
														  "false");
		}
		YbMaybeLockMasterCatalogVersion();
	}

	++ddl_transaction_state.nesting_level;
	ddl_transaction_state.catalog_modification_aspects.pending |= mode;
}

/*
 * YBAddDdlTxnState
 *
 * Makes the current transaction a DDL transaction of the given mode. Call it
 * before a statement, or a step of one, writes the catalog: the mode decides
 * what the transaction does at commit, such as incrementing the catalog
 * version. With ysql_enable_concurrent_ddl off, a mode that increments the
 * catalog version also takes the database DDL lock here. A caller that waits
 * for lockers right after this uses YBAddDdlTxnStateExtended instead.
 */
void
YBAddDdlTxnState(YbDdlMode mode)
{
	YBAddDdlTxnStateExtended(mode, true /* block_ddl_concurrency_in_db */ );
}

/*
 * YBAddDdlTxnStateExtended
 *
 * block_ddl_concurrency_in_db is false for a DDL transaction that waits for
 * lockers right after it enters DDL state: the second transaction of DETACH
 * PARTITION CONCURRENTLY. The wait is registered under the session's
 * transaction, while the lock belongs to the DDL's transaction, so a writer
 * the wait waits for, running a DDL that queues on a lock the DDL already
 * held, would block with it until a timeout, with no deadlock reported. Such
 * a caller takes the lock with YbLockDatabaseToBlockDdlConcurrency after its wait.
 */
void
YBAddDdlTxnStateExtended(YbDdlMode mode, bool block_ddl_concurrency_in_db)
{
	Assert(YBIsDdlTransactionBlockEnabled());

	if (block_ddl_concurrency_in_db)
		YbLockDatabaseToBlockDdlConcurrency(mode);

	/*
	 * If we have already executed a DDL in the current transaction block, then
	 * just add the new mode to the existing transaction state.
	 */
	if (ddl_transaction_state.use_regular_txn_block)
	{
		elog(DEBUG3, "YBAddDdlTxnState: adding mode = %d", mode);

		/*
		 * We can arrive here in two cases:
		 * 1. When there has been a DDL statement before in the transaction
		 *    block. Example: BEGIN; DDL1; DDL2; COMMIT; In this case, when
		 *    executing DDL2, we will arrive at this function with
		 *    ddl_transaction_state.use_regular_txn_block already true.
		 *
		 * 2. When a DDL statement executes another statement internally.
		 *    Example: CREATE TABLE test (a int primary key, b int);
		 *    In this case, the statement also executes a CREATE INDEX
		 *    internally. So we will arrive at this point with
		 *    ddl_transaction_state.use_regular_txn_block as true.
		 */
		ddl_transaction_state.catalog_modification_aspects.pending |= mode;

		/*
		 * On a transaction restart, we need call YBCPgSetDdlStateInPlainTransaction()
		 * again because it has been reset.
		 */
		if (!YBCPgIsDdlMode())
			HandleYBStatus(YBCPgSetDdlStateInPlainTransaction());
		return;
	}

	/*
	 * This is the first DDL statement in the transaction block. We need to set
	 * the DDL state in the PGGate and also initialize ddl_transaction_state.
	 *
	 * Set the PGGate state first: it flushes the writes still buffered or in
	 * flight, and a conflict of one of them must surface before any DDL
	 * state is set here, so that nothing is left half set and
	 * yb_is_retry_possible can still retry the statement. After, it refuses
	 * the retry unless the statement runs in a READ COMMITTED transaction
	 * block (#39047).
	 *
	 * Restart counting the number of committed PG transactions during
	 * this YB DDL transaction.
	 */
	HandleYBStatus(YBCPgSetDdlStateInPlainTransaction());
	ddl_transaction_state.num_committed_pg_txns = 0;
	Assert(TopTransactionContext != NULL);
	ddl_transaction_state.mem_context =
		AllocSetContextCreate(TopTransactionContext,
							  "aux ddl memory context",
							  ALLOCSET_DEFAULT_SIZES);
	ddl_transaction_state.use_regular_txn_block = true;
	ddl_transaction_state.catalog_modification_aspects.pending |= mode;
	elog(DEBUG3, "YBAddDdlTxnState: new DDL in txn block, mode = %d", mode);
}

void
YBMergeDdlTxnState()
{
	Assert(YBIsDdlTransactionBlockEnabled());

	const bool	has_change = YbHasDdlMadeChanges();
	MergeCatalogModificationAspects(&ddl_transaction_state.catalog_modification_aspects,
									has_change);
}

/*
 * YBAddModificationAspects
 *
 * Adds aspects to the mode of a DDL transaction that already entered DDL
 * state. If they include a catalog version increment, the transaction takes
 * the database DDL lock here, as it would have on entering DDL state with
 * them (see YbLockDatabaseToBlockDdlConcurrency).
 */
void
YBAddModificationAspects(YbDdlMode mode)
{
	YbLockDatabaseToBlockDdlConcurrency(mode);
	ddl_transaction_state.catalog_modification_aspects.pending |= mode;
}

static YbDdlMode
YbCatalogModificationAspectsToDdlMode(uint64_t catalog_modification_aspects)
{
	YbDdlMode	mode = catalog_modification_aspects;

	switch (mode)
	{
		case YB_DDL_MODE_NO_ALTERING:
			yb_switch_fallthrough();
		case YB_DDL_MODE_SILENT_ALTERING:
			yb_switch_fallthrough();
		case YB_DDL_MODE_VERSION_INCREMENT:
			yb_switch_fallthrough();
		case YB_DDL_MODE_BREAKING_CHANGE:
			return mode;
	}
	Assert(false);
	return YB_DDL_MODE_BREAKING_CHANGE;
}

YbDdlMode
YBGetCurrentDdlMode()
{
	uint64_t	combined_aspects =
		ddl_transaction_state.catalog_modification_aspects.applied |
		ddl_transaction_state.catalog_modification_aspects.pending;

	return YbCatalogModificationAspectsToDdlMode(combined_aspects);
}

bool
YbIsPerformingConnMgrAuth()
{
	/*
	 * The two backends that authenticate on connection manager's behalf: one spawned for the
	 * purpose, and a control backend handling an auth passthrough request.
	 */
	return YbIsAuthBackend() || YbIsAuthPassthroughInProgress(MyProcPort);
}

YbcPgSysTablePrefetchKind
YbAuthPrefetchKind()
{
	/*
	 * Nothing in a connection proceeds until the pre-auth read lands, so the master admits it
	 * ahead of prefetches that are merely waiting to begin. The grant pays for itself only when
	 * the large prefetch behind it is served from this node rather than queueing at the leader
	 * in turn, and this cannot tell: the kind is chosen before MyDatabaseId is known, so neither
	 * the per-database cached version nor preload_rel_cache can be consulted. The GUC is the
	 * whole of the test, which means a cluster that never opens the stale path -- the default
	 * one, where preload_rel_cache is false -- still asks for the priority and gets no benefit
	 * from it. The cost is bounded: the read carries a handful of small tables, and it is one
	 * slot per connection start.
	 */
	return (yb_enable_stale_catalog_prefetch ?
			YB_YQL_PREFETCH_KIND_HIGH_PRIORITY :
			YB_YQL_PREFETCH_KIND_CONNECTION_START);
}

bool
YbIsInvalidationMessageEnabled()
{
	/*
	 * If one or more PG transactions have already been committed, then
	 * we may have missed some invalidation messages associated with them.
	 * For now we only support invalidation messages for per-database
	 * catalog version mode for simplicity because that mode is the default
	 * and there is no reported case where per-database catalog version
	 * mode is disabled to convert the cluster to global catalog version
	 * mode. If there is a demand arise in the future to also support
	 * invalidation messages in global catalog version mode, we can come
	 * back and reconsider that.
	 */
	return yb_enable_invalidation_messages &&
		ddl_transaction_state.num_committed_pg_txns == 0 &&
		YBIsDBCatalogVersionMode();
}

bool
YbTrackPgTxnInvalMessagesForAnalyze()
{
	/*
	 * In some cases, PG can commit when the outer DDL statement isn't complete yet.
	 * PG commits implies the invalidation messages are disposed of and at the end
	 * of the DDL statement when YB tries to fetch the invalidation messages that
	 * are regarded as associated with this DDL statement, we will not get the full
	 * list of messages because those that are already disposed off due to embedded
	 * PG commits.
	 */

	/* We only need to count PG commits within DDL statement. */
	if (ddl_transaction_state.nesting_level == 0)
		return false;

	/* For any other case except for ANALYZE, we need to count PG commits. */
	if (!CheckIsAnalyzeDDL())
		return true;

	/* We only need to count PG commits when using inval messages. */
	if (!YbIsInvalidationMessageEnabled())
		return false;

	/*
	 * If there is no write, then there are no inval messages so this commit is
	 * equivalent to a no-op.
	 */
	if (!YBCPgHasWriteOperationsInDdlTxnMode())
		return false;

	int			numCatCacheMsgs = 0;
	int			numRelCacheMsgs = 0;

	numCatCacheMsgs = YbGetSubGroupInvalMessages(NULL, YB_CATCACHE_MSGS);
	numRelCacheMsgs = YbGetSubGroupInvalMessages(NULL, YB_RELCACHE_MSGS);
	int			nmsgs = numCatCacheMsgs + numRelCacheMsgs;

	/*
	 * If this PG commit does not involve any invalidation messages, we do not
	 * need to count this commit.
	 */
	if (nmsgs == 0)
		return false;

	SharedInvalidationMessage *catCacheInvalMessages = NULL;
	SharedInvalidationMessage *relCacheInvalMessages = NULL;
	SharedInvalidationMessage *currentInvalMessages = NULL;

	numCatCacheMsgs = YbGetSubGroupInvalMessages(&catCacheInvalMessages,
												 YB_CATCACHE_MSGS);
	numRelCacheMsgs = YbGetSubGroupInvalMessages(&relCacheInvalMessages,
												 YB_RELCACHE_MSGS);
	Assert(ddl_transaction_state.mem_context);
	currentInvalMessages = (SharedInvalidationMessage *)
		MemoryContextAlloc(ddl_transaction_state.mem_context,
						   nmsgs * sizeof(SharedInvalidationMessage));
	if (numCatCacheMsgs > 0)
		memcpy(currentInvalMessages,
			   catCacheInvalMessages,
			   numCatCacheMsgs * sizeof(SharedInvalidationMessage));
	if (numRelCacheMsgs > 0)
		memcpy(currentInvalMessages + numCatCacheMsgs,
			   relCacheInvalMessages,
			   numRelCacheMsgs * sizeof(SharedInvalidationMessage));
	if (log_min_messages[MyBackendType] <= DEBUG1 || yb_debug_log_catcache_events)
		YbLogInvalidationMessages(currentInvalMessages, nmsgs);
	YbCatalogMessageList *current = (YbCatalogMessageList *)
		MemoryContextAlloc(ddl_transaction_state.mem_context,
						   sizeof(YbCatalogMessageList));

	current->msgs = currentInvalMessages;
	current->nmsgs = nmsgs;
	/*
	 * Here we track committed pg txn messages in reverse order. Later
	 * we reverse it again when copying.
	 */
	current->next = ddl_transaction_state.committed_pg_txn_messages;
	ddl_transaction_state.committed_pg_txn_messages = current;
	elog(DEBUG1, "tracking catalog version in nested PG commit");
	return false;
}

void
YbIncrementPgTxnsCommitted()
{
	++ddl_transaction_state.num_committed_pg_txns;
}

/*
 * If local version is x and this DDL incremented catalog version to x + 1,
 * then we can do this optimization because the invalidation messages
 * of x + 1 have been applied by this DDL and incrementing local version to
 * x + 1 will not miss any messages that should be applied. However, if this
 * DDL incremented catalog version to x + 2, it means there is one concurrent
 * DDL that has incremented catalog version to x + 1. In this case if we do
 * this optimization we will miss the messages of x + 1 and then reapply the
 * messages of x + 2. Missing messages of x + 1 will affect correctness. We
 * will leave local version as x which will allow us to apply messages of
 * x + 1, and then reapply messages of x + 2. We assume reapplying messages
 * of x + 2 is fine because it only causes some redundant on-demand loading
 * of cache entries that are removed again by reapplying messages of x + 2.
 */
void
YbCheckNewLocalCatalogVersionOptimization()
{
	Assert(OidIsValid(MyDatabaseId));

	const uint64_t new_version = YbGetNewCatalogVersion();

	if (new_version == YB_CATCACHE_VERSION_UNINITIALIZED)
		/*
		 * If we do not get a new_version as expected, fall back to the old way
		 * where we bump up the local catalog version.
		 * There are two known cases where this can happen:
		 * (1) if we upgrade from an old release that pg_yb_invalidation_messages
		 * does not exist, we could not do incremental catalog cache refresh,
		 * in this case we fall back to old behavior.
		 * (2) if pg_yb_catalog_version is out of sync with pg_database due to
		 * corruption, MyDatabaseId is missing from pg_yb_catalog_version, we will
		 * not be able to return current_version + 1 for MyDatabaseId. In this
		 * case yb_increment_db_catalog_version_with_inval_messages or
		 * yb_increment_all_db_catalog_versions_with_inval_messages returns a PG
		 * null and we detect that and return 0 for new_version. MyDatabaseId
		 * missing from pg_yb_catalog_version is a more critical problem, the system
		 * cannot function properly and needs to be manually fixed. We don't
		 * consider how to properly deal with that case here so also fall back to
		 * old behavior.
		 */
		YbUpdateCatalogCacheVersion(YbGetCatalogCacheVersion() + 1);
	else if (YbGetCatalogCacheVersion() + 1 == new_version)
		YbUpdateCatalogCacheVersion(new_version);
	else
	{
		elog(LOG,
			 "skipped optimization, "
			 "local catalog version of db %u "
			 "kept at %" PRIu64 ", new catalog version %" PRIu64,
			 MyDatabaseId, YbGetCatalogCacheVersion(), new_version);
		/*
		 * If we remain at x when the new_version of this DDL is x + 2, we need
		 * to wait for x + 1's invalidation messages, since we already know the
		 * latest version is >= x + 2, let's wait for shared memory to catch up
		 * to x + 2.
		 */
		if (YbIsInvalidationMessageEnabled())
			YbWaitForSharedCatalogVersionToCatchup(new_version);
	}
}

#define YB_PREFETCH_DRAIN_POLL_MS 100

static const char *
YbCatalogPrefetchLoadName(YbCatalogPrefetchLoad load)
{
	switch (load)
	{
		case YB_CATALOG_PREFETCH_LOAD_UNKNOWN:
			return "unknown";
		case YB_CATALOG_PREFETCH_LOAD_LOW:
			return "low";
		case YB_CATALOG_PREFETCH_LOAD_BUSY:
			return "busy";
		case YB_CATALOG_PREFETCH_LOAD_SUPER_BUSY:
			return "super busy";
	}
	return "invalid";
}

/*
 * Wait for the master leader to work through the catalog prefetches the previous catalog version
 * bump caused, before letting this session cause another one.
 *
 * Every bump invalidates the cached prefetch on every tserver, so the next connection on each of
 * them goes to the leader for a fresh copy of the catalog. The version is part of that cache's
 * key, so a second bump before the first wave drains does not replace that work, it adds to it:
 * each node ends up fetching a separate snapshot per version, of which only the newest is of any
 * use. A run of DDLs issued back to back multiplies the load on the leader accordingly.
 *
 * Called at the start of a DDL that is going to bump the version, rather than after the previous
 * one committed. Waiting at the end would run inside the HOLD_INTERRUPTS window around commit,
 * where neither a cancel nor statement_timeout can be serviced, and would hold the committing
 * transaction's heavyweight locks and its pending invalidations for the length of the wait. Here
 * the wait is interruptible and statement_timeout bounds it, and the DDL that ends a script does
 * not make any later statement wait.
 *
 * The caller only calls this when this session is the one that bumped, so a session is never
 * delayed for load another session caused -- that is bounded on the master side instead, by
 * admission control. What this paces is a migration running DDLs in a row, whether as separate
 * statements or as a run of transaction blocks.
 *
 * The wait is capped, and is never fatal: if the leader is still busy when the cap is reached the
 * session simply carries on.
 *
 * The level this reads is only as fresh as the last heartbeat. Reading it from the master directly
 * instead would cost an RPC on every DDL.
 */
void
YbWaitForMasterCatalogPrefetchDrain(void)
{
	int			max_count;
	int			count = 0;
	YbCatalogPrefetchLoad load;

	if (yb_ddl_wait_for_master_prefetch_drain_ms <= 0)
		return;

	/* Round up, so that a setting below one poll interval still waits once. */
	max_count = (yb_ddl_wait_for_master_prefetch_drain_ms / YB_PREFETCH_DRAIN_POLL_MS +
				 (yb_ddl_wait_for_master_prefetch_drain_ms % YB_PREFETCH_DRAIN_POLL_MS != 0));
	load = (YbCatalogPrefetchLoad) YBCGetSharedYsqlCatalogPrefetchLoad();

	while (load >= YB_CATALOG_PREFETCH_LOAD_BUSY)
	{
		/*
		 * Super busy means the leader is refusing even the reads that continue a prefetch it has
		 * already begun, so it is discarding work it has done rather than merely refusing new
		 * work. Adding a wave to that is worse than adding one to a leader that is only past the
		 * new-prefetch watermark, so allow twice as long to get out of its way. The budget
		 * follows the level as it changes, rather than the level this wait happened to start at.
		 */
		int			budget = (load >= YB_CATALOG_PREFETCH_LOAD_SUPER_BUSY ?
							  2 * max_count : max_count);

		if (count >= budget)
			break;
		count++;

		/* Avoid flooding the log file, but always print for the first time. */
		if (count % 20 == 1)
			ereport(LOG,
					(errmsg("waiting for master catalog prefetch load to drain "
							"before incrementing catalog version (load is %s)",
							YbCatalogPrefetchLoadName(load)),
					 errhidestmt(true),
					 errhidecontext(true)));
		CHECK_FOR_INTERRUPTS();
		pg_usleep(YB_PREFETCH_DRAIN_POLL_MS * 1000);
		load = (YbCatalogPrefetchLoad) YBCGetSharedYsqlCatalogPrefetchLoad();
	}

	if (count > 0)
	{
		if (load >= YB_CATALOG_PREFETCH_LOAD_BUSY)
			ereport(WARNING,
					(errmsg("proceeding with catalog version increment while master catalog "
							"prefetch load is still %s after waiting %d ms",
							YbCatalogPrefetchLoadName(load),
							count * YB_PREFETCH_DRAIN_POLL_MS),
					 errhidestmt(true),
					 errhidecontext(true)));
		else
			ereport(LOG,
					(errmsg("master catalog prefetch load has drained after waiting %d ms",
							count * YB_PREFETCH_DRAIN_POLL_MS),
					 errhidestmt(true),
					 errhidecontext(true)));
	}
}

static void
YbCheckNewSharedCatalogVersionOptimization(bool is_breaking_change,
										   SharedInvalidationMessage *msgs,
										   int nmsgs)
{
	Assert(OidIsValid(MyDatabaseId));

	const uint64_t new_version = YbGetNewCatalogVersion();

	if (new_version == YB_CATCACHE_VERSION_UNINITIALIZED)
		return;

	/*
	 * Do not perform the optimization if there is a gap between the local
	 * catalog version and the new version. Otherwise, PG backends on this
	 * node that have the same local catalog version will not be able to
	 * perform incremental catalog cache refresh because of this gap: it
	 * takes a heartbeat delay for the gap to be filled. Normally the next
	 * tserver to master heartbeat response will bring back the missing
	 * catalog versions and their invalidation messages.
	 */
	if (YbGetCatalogCacheVersion() + 1 != new_version)
		return;

	YbcCatalogMessageList message_list;

	if (msgs)
	{
		message_list.message_list = (char *) msgs;
		message_list.num_bytes = sizeof(SharedInvalidationMessage) * nmsgs;
	}
	else
	{
		/* This is a PG null and will force full catalog cache refresh. */
		message_list.message_list = NULL;
		message_list.num_bytes = 0;
	}

	elog(DEBUG2,
		 "YbCheckNewSharedCatalogVersionOptimization: "
		 "updating tserver shared catalog version to %" PRIu64, new_version);
	if (yb_test_delay_set_local_tserver_inval_message_ms > 0)
		pg_usleep(yb_test_delay_set_local_tserver_inval_message_ms * 1000L);
	YbcStatus	status = YBCPgSetTserverCatalogMessageList(MyDatabaseId,
														   is_breaking_change,
														   new_version,
														   &message_list);

	if (YBCStatusIsTryAgain(status))
	{
		const char *reason = YBCStatusMessageBegin(status);

		elog(LOG, "failed to set local tserver catalog message list, "
			 "waiting for heartbeats instead: %s", reason);
		YBCFreeStatus(status);
		YbWaitForSharedCatalogVersionToCatchup(new_version);
	}
	else
		HandleYBStatus(status);
}

static int
YbTotalCommittedPgTxnMessages()
{
	if (!CheckIsAnalyzeDDL())
	{
		/* For now we only track committed pg txn for ANALYZE */
		Assert(ddl_transaction_state.committed_pg_txn_messages == NULL);
		return 0;
	}
	int			total = 0;

	for (YbCatalogMessageList *current = ddl_transaction_state.committed_pg_txn_messages;
		 current != NULL; current = current->next)
		total += current->nmsgs;
	return total;
}

static void
YbCopyCommittedPgTxnMessages(SharedInvalidationMessage *currentInvalMessages)
{
	YbCatalogMessageList *current;
	int			num_pg_txn_commits = 0;

	for (current = ddl_transaction_state.committed_pg_txn_messages;
		 current != NULL; current = current->next)
		++num_pg_txn_commits;
	YbCatalogMessageList *temp = (YbCatalogMessageList *)
		MemoryContextAlloc(ddl_transaction_state.mem_context,
						   sizeof(YbCatalogMessageList) * num_pg_txn_commits);

	/*
	 * Copy the list in reverse order to get back the original order of committed
	 * pg txns.
	 */
	int			count = num_pg_txn_commits;

	for (current = ddl_transaction_state.committed_pg_txn_messages;
		 current != NULL; current = current->next)
		temp[--count] = *current;
	Assert(count == 0);
	int			total = 0;

	/* Copy the messages of committed pg txns into currentInvalMessages. */
	for (count = 0; count < num_pg_txn_commits; ++count)
	{
		current = &temp[count];
		memcpy(currentInvalMessages + total, current->msgs,
			   current->nmsgs * sizeof(SharedInvalidationMessage));
		total += current->nmsgs;
	}
}

/*
 * Whether connection manager authenticates against copies of the shared auth
 * catalogs (pg_authid, ...) that only a catalog version increment refreshes:
 * the catalog caches of the long-lived auth passthrough control backends, or
 * the tserver response cache, whose entries are keyed by catalog version.
 */
static bool
YbConnMgrAuthMayBeStale()
{
	return YbIsYsqlConnMgrEnabled() &&
		(!*YBCGetGFlags()->ysql_conn_mgr_use_auth_backend ||
		 YbCheckTserverResponseCacheForAuthGflags());
}

/*
 * Gives every tserver two heartbeats to hear of the new catalog version.
 *
 * TODO(#33073): replace this sleep with an equivalent of
 * WaitForYsqlBackendsCatalogVersions.
 */
static void
YbSleepForCatalogVersionPropagation()
{
	int32_t		sleep = 1000 * 2 * YBGetHeartbeatIntervalMs();

	elog(LOG_SERVER_ONLY,
		 "connection manager: adding sleep of %d microseconds "
		 "after global impact DDL commit",
		 sleep);
	pg_usleep(sleep);
}

void
YBCommitTransactionContainingDDL()
{
	const bool	has_change = YbHasDdlMadeChanges();

	MergeCatalogModificationAspects(&ddl_transaction_state.catalog_modification_aspects,
									has_change);

	Assert(ddl_transaction_state.nesting_level == 0);
	yb_maybe_test_fail_ddl(false /* before_commit_rpc */ );

	if (yb_test_delay_next_ddl > 0)
	{
		elog(LOG, "sleeping for %d us before next ddl",
			 (int) (yb_test_delay_next_ddl * 1000));
		pg_usleep((int) (yb_test_delay_next_ddl * 1000));
	}

	/*
	 * We cannot reset the ddl memory context as we do in the abort case
	 * (see YBResetDdlState) because there are cases where objects
	 * allocated during the ddl transaction are still needed after this
	 * ddl transaction commits successfully.
	 */

	if (CurrentMemoryContext == ddl_transaction_state.mem_context)
		MemoryContextSwitchTo(ddl_transaction_state.mem_context->parent);

	YBResetEnableSpecialDDLMode();
	bool		increment_done = false;
	bool		is_silent_altering = false;
	int			nmsgs = 0;
	int			numCatCacheMsgs = 0;
	int			numRelCacheMsgs = 0;
	bool		enable_inval_msgs = YbIsInvalidationMessageEnabled();
	bool		is_breaking_change = false;
	SharedInvalidationMessage *currentInvalMessages = NULL;

	if (has_change)
	{
		const YbDdlMode mode = YbCatalogModificationAspectsToDdlMode(ddl_transaction_state.catalog_modification_aspects.applied);

		/* accumulated invalidation messages in the transaction block */
		SharedInvalidationMessage *catCacheInvalMessages = NULL;
		SharedInvalidationMessage *relCacheInvalMessages = NULL;

		/* messages from the current DDL */
		SharedInvalidationMessage *currentCatCacheInvalMessages = NULL;
		SharedInvalidationMessage *currentRelCacheInvalMessages = NULL;

		if (enable_inval_msgs)
		{
			/*
			 * TODO (myang) pg_yb_catalog_version itself has a catalog cache, do
			 * we need to invalidate all of its entries via a call such as
			 * CacheInvalidateCatalog(YBCatalogVersionRelationId)?
			 */
			numCatCacheMsgs = YbGetSubGroupInvalMessages(&catCacheInvalMessages,
														 YB_CATCACHE_MSGS);
			numRelCacheMsgs = YbGetSubGroupInvalMessages(&relCacheInvalMessages,
														 YB_RELCACHE_MSGS);

			currentCatCacheInvalMessages = catCacheInvalMessages;
			if (numCatCacheMsgs > 0)
				Assert(catCacheInvalMessages);
			currentRelCacheInvalMessages = relCacheInvalMessages;
			if (numRelCacheMsgs > 0)
				Assert(relCacheInvalMessages);

			int			numExistingCatCacheMsgs = YbGetNumInvalMessagesInTxn(YB_CATCACHE_MSGS);
			int			numExistingRelCacheMsgs = YbGetNumInvalMessagesInTxn(YB_RELCACHE_MSGS);

			Assert(numCatCacheMsgs >= numExistingCatCacheMsgs);
			Assert(numRelCacheMsgs >= numExistingRelCacheMsgs);

			int			total = YbTotalCommittedPgTxnMessages();

			/*
			 * We can not have committed pg txns in ANALYZE within a
			 * transaction block.
			 */
			Assert(total == 0 || (numExistingCatCacheMsgs == 0 && numExistingRelCacheMsgs == 0));
			/*
			 * Adjust currentCatCacheInvalMessages pointers to the catcache messages
			 * generated by the current DDL. E.g., if numExistingCatCacheMsgs == 20,
			 * it means that we have accumulated 20 catcache messages before the
			 * current DDL. If numCatCacheMsgs == 25, it means the current DDL has
			 * generated 5 messages not 25. We want to skip the first 20 messages to
			 * avoid re-applying them. After that we also need to adjust numCatCacheMsgs
			 * to 5 and numExistingCatCacheMsgs to 25 for the next possible DDL in the
			 * current PG transaction (represented by transInvalInfo).
			 */
			if (currentCatCacheInvalMessages)
				currentCatCacheInvalMessages += numExistingCatCacheMsgs;
			numCatCacheMsgs -= numExistingCatCacheMsgs;
			YbAddNumInvalMessagesInTxn(YB_CATCACHE_MSGS, numCatCacheMsgs);

			/* Same adjustment for relcache messages. */
			if (currentRelCacheInvalMessages)
				currentRelCacheInvalMessages += numExistingRelCacheMsgs;
			numRelCacheMsgs -= numExistingRelCacheMsgs;
			YbAddNumInvalMessagesInTxn(YB_RELCACHE_MSGS, numRelCacheMsgs);

			nmsgs = numCatCacheMsgs + numRelCacheMsgs + total;
			if (nmsgs > 0)
			{
				int			max_allowed = yb_max_num_invalidation_messages;

				if (nmsgs > max_allowed)
				{
					elog(LOG, "too many invalidation messages: %d, max allowed %d",
						 nmsgs, max_allowed);
					/*
					 * If we have too many invalidation messages, write PG null into
					 * messages so that we fall back to do catalog cache refresh.
					 */
					currentInvalMessages = NULL;
				}
				else
				{
					currentInvalMessages = (SharedInvalidationMessage *)
						MemoryContextAlloc(CurTransactionContext,
										   nmsgs * sizeof(SharedInvalidationMessage));
					if (total > 0)
						YbCopyCommittedPgTxnMessages(currentInvalMessages);

					if (numCatCacheMsgs > 0)
						memcpy(currentInvalMessages + total,
							   currentCatCacheInvalMessages,
							   numCatCacheMsgs * sizeof(SharedInvalidationMessage));
					if (numRelCacheMsgs > 0)
						memcpy(currentInvalMessages + total + numCatCacheMsgs,
							   currentRelCacheInvalMessages,
							   numRelCacheMsgs * sizeof(SharedInvalidationMessage));
				}
			}
			else
				Assert(nmsgs == 0);
			YBC_LOG_INFO("DEBUG: pg null=%d, nmsgs=%d", !currentInvalMessages, nmsgs);
		}
		else if (ddl_transaction_state.num_committed_pg_txns > 0)
			YBC_LOG_INFO("DEBUG: num_committed_pg_txns: %d",
						 ddl_transaction_state.num_committed_pg_txns);

		/* Clear yb_sender_pid for unit test to have a stable result. */
		if (yb_test_inval_message_portability && currentInvalMessages)
			for (int i = 0; i < nmsgs; ++i)
			{
				SharedInvalidationMessage *msg = &currentInvalMessages[i];

				msg->yb_header.yb_sender_pid = 0;
			}
		if (currentInvalMessages && log_min_messages[MyBackendType] <= DEBUG1)
			YbLogInvalidationMessages(currentInvalMessages, nmsgs);

		/*
		 * Report the tag of the statement that caused this increment, which may
		 * be a subcommand executed through SPI, for example by an event trigger
		 * function. When that tag is not available -- YbGetDdlMode clears it for
		 * statements that do not increment the catalog version -- prefer the
		 * top-level statement the user ran over last_stmt_ddl_command_tag, which
		 * may hold the tag of an unrelated sibling subcommand.
		 */
		CommandTag ddl_cmdtag = ddl_transaction_state.current_stmt_ddl_command_tag;
		if (ddl_cmdtag == CMDTAG_UNKNOWN)
			ddl_cmdtag = ddl_transaction_state.top_level_stmt_ddl_command_tag;
		if (ddl_cmdtag == CMDTAG_UNKNOWN)
			ddl_cmdtag = ddl_transaction_state.last_stmt_ddl_command_tag;
		const char *command_tag_name = GetCommandTagName(ddl_cmdtag);

		is_breaking_change = mode & YB_SYS_CAT_MOD_ASPECT_BREAKING_CHANGE;
		bool		increment_for_conn_mgr_needed = false;

		if (YbIsYsqlConnMgrEnabled())
		{
			/* We should not come here on auth backend. */
			Assert(!yb_is_auth_backend);
			/*
			 * Auth backends only read shared relations. If tserver cache is used by
			 * auth backends, we need to make sure stale tserver cache entries are
			 * detected by incrementing the catalog version.
			 */
			if (ddl_transaction_state.is_global_ddl &&
				YbCheckTserverResponseCacheForAuthGflags())
				increment_for_conn_mgr_needed = true;
		}

		/*
		 * We can skip incrementing catalog version if nmsgs is 0.
		 */
		increment_done =
			((mode & YB_SYS_CAT_MOD_ASPECT_VERSION_INCREMENT) ||
			 increment_for_conn_mgr_needed) &&
			(!enable_inval_msgs || nmsgs > 0) &&
			YbIncrementMasterCatalogVersionTableEntry(is_breaking_change,
													  ddl_transaction_state.is_global_ddl,
													  command_tag_name,
													  currentInvalMessages, nmsgs);

		is_silent_altering = (mode == YB_DDL_MODE_SILENT_ALTERING);
	}

	Oid			database_oid = YbGetDatabaseOidToIncrementCatalogVersion();
	bool		use_regular_txn_block = ddl_transaction_state.use_regular_txn_block;
	bool		is_global_ddl = ddl_transaction_state.is_global_ddl;
	bool increment_logical_client_version =
		ddl_transaction_state.increment_logical_client_version;
	bool		function_cache_generation_bumped =
		ddl_transaction_state.function_cache_generation_bumped;
	const uint64_t prev_local_catalog_version = YbGetCatalogCacheVersion();

	if (increment_logical_client_version)
		YbIncrementMasterLogicalClientVersionTableEntry();

	ddl_txn_block_commit_in_progress = use_regular_txn_block;
	YBClearDdlTransactionState();
	yb_maybe_test_fail_ddl(true /* before_commit_rpc */ );

	if (use_regular_txn_block)
	{
		HandleYBStatus(YBCPgCommitPlainTransactionContainingDDL(MyDatabaseId, is_silent_altering));
		ddl_txn_block_commit_in_progress = false;
		/*
		 * Next reads from catalog tables have to see changes made by the plain
		 * transaction that contains DDL.
		 */
		if (YBCIsLegacyModeForCatalogOps())
			YBCPgResetCatalogReadTime();
	}
	else
	{
		HandleYBStatus(YBCPgExitSeparateDdlTxnMode(MyDatabaseId,
												   is_silent_altering));
		/*
		 * Next reads from catalog tables have to see changes made by the DDL transaction.
		 */
		YBCPgResetCatalogReadTime();
	}

	/*
	 * Optimization to avoid redundant cache refresh on the current session
	 * since we should have already updated the cache locally while
	 * applying the DDL changes.
	 * (Doing this after YBCPgExitSeparateDdlTxnMode so it only executes
	 * if DDL txn commit succeeds.)
	 */
	if (increment_done)
	{
		if (enable_inval_msgs && database_oid == MyDatabaseId)
		{
			/*
			 * We only do shared catalog version optimization for MyDatabaseId.
			 * That is even if the DDL has global impact, we only set the new
			 * catalog version of MyDatabaseId in shared memory because we do
			 * not know the new catalog version of any other databases for a
			 * global impact DDL. For a breaking global impact DDL that is not
			 * enough: a session on another database of this node would still
			 * see its own database's stale shared catalog version, would not
			 * refresh, and its next statement would fail with an invalidated
			 * catalog snapshot. Wait for the heartbeat instead, it brings the
			 * new catalog versions of all the databases.
			 */
			if (is_global_ddl && is_breaking_change)
				YbWaitForSharedCatalogVersionToCatchup(YbGetNewCatalogVersion());
			else
				YbCheckNewSharedCatalogVersionOptimization(is_breaking_change,
														   currentInvalMessages,
														   nmsgs);
			YbCheckNewLocalCatalogVersionOptimization();
		}
		else if (database_oid == MyDatabaseId || !YBIsDBCatalogVersionMode())
			YbUpdateCatalogCacheVersion(YbGetCatalogCacheVersion() + 1);
		else
			elog(LOG,
				 "skipped optimization, "
				 "database_oid: %u, "
				 "local catalog version of db %u "
				 "kept at %" PRIu64, database_oid, MyDatabaseId, YbGetCatalogCacheVersion());

		/*
		 * Functions compiled since this transaction last incremented
		 * function_cache_generation saw the definitions it has just committed.
		 * When the local version advanced by just this DDL's increment, keep
		 * YBGetActiveCatalogCacheVersion unchanged so that they stay valid to
		 * avoid unnecessary recompile.
		 */
		if (function_cache_generation_bumped &&
			YbGetCatalogCacheVersion() == prev_local_catalog_version + 1)
			--function_cache_generation;

		/*
		 * These waits are for conn mgr only: #32063 left regular backends that
		 * use the tserver response cache for auth without one.
		 */
		if (YbIsYsqlConnMgrEnabled())
		{
			if (is_global_ddl && YbConnMgrAuthMayBeStale())
			{
				/*
				 * This wait is only done in auth passthrough mode, or in auth
				 * backend mode with the tserver response cache for auth:
				 * there conn mgr authenticates against cached copies of the
				 * auth catalogs (see YbConnMgrAuthMayBeStale). A global DDL,
				 * such as a role DDL, must then reach the other nodes before
				 * it returns, whether or not it ran through conn mgr, or a
				 * login there could still pass with a dropped role or an old
				 * password.
				 */
				YbSleepForCatalogVersionPropagation();
			}
			else if (YbIsClientYsqlConnMgr() ||
					 YbCheckTserverResponseCacheForAuthGflags())
			{
				/*
				 * A conn mgr logical connection may run its next statement on
				 * another physical backend, and conn mgr logins on this node
				 * may read auth from the tserver response cache, which is
				 * keyed by catalog version: this node's shared memory must
				 * have the new version before the DDL returns.
				 */
				uint64_t	target_version = YbGetNewCatalogVersion();

				if (target_version != YB_CATCACHE_VERSION_UNINITIALIZED)
					YbWaitForSharedCatalogVersionToCatchup(target_version);
				else
					YbSleepForCatalogVersionPropagation();
			}
		}
	}

	if (increment_logical_client_version)
	{
		elog(LOG, "Logical client version incremented");
		YbSendMasterLogicalClientVersionToFrontend();
	}

	List	   *handles = YBGetDdlHandles();
	ListCell   *lc = NULL;

	foreach(lc, handles)
	{
		YbcPgStatement handle = (YbcPgStatement) lfirst(lc);

		/*
		 * At this point we have already applied the DDL in the YSQL layer and
		 * executing the postponed DocDB statement is not strictly required.
		 * Ignore 'NotFound' because DocDB might already notice applied DDL.
		 * See comment for YBGetDdlHandles in xact.h for more details.
		 */
		YbcStatus	status = YBCPgExecPostponedDdlStmt(handle);

		if (YBCStatusIsNotFound(status))
		{
			YBCFreeStatus(status);
		}
		else
		{
			HandleYBStatusAtErrorLevel(status, WARNING);
		}
	}
	YBClearDdlHandles();
	if (increment_done)
	{
		YBC_LOG_INFO("%s: got %d invalidation messages, local catalog version %" PRIu64,
			 __func__, nmsgs, yb_catalog_cache_version);
		yb_catalog_prefetch_wave_pending = true;
	}
}

void
YBDecrementDdlNestingLevel()
{
	Assert(!ddl_transaction_state.use_regular_txn_block);

	--ddl_transaction_state.nesting_level;
	/*
	 * Merge catalog modification aspects if the nesting level > 0. For
	 * nesting_level = 0, it is done inside the YBCommitTransactionContainingDDL
	 * function.
	 */
	if (ddl_transaction_state.nesting_level > 0)
	{
		const bool	has_change = YbHasDdlMadeChanges();

		MergeCatalogModificationAspects(&ddl_transaction_state.catalog_modification_aspects,
										has_change);
	}
	/*
	 * The transaction contains DDL statements and uses a separate DDL
	 * transaction.
	 */
	else
		YBCommitTransactionContainingDDL();
}

static Node *
GetActualStmtNode(PlannedStmt *pstmt)
{
	if (nodeTag(pstmt->utilityStmt) == T_ExplainStmt)
	{
		ExplainStmt *stmt = castNode(ExplainStmt, pstmt->utilityStmt);
		Node	   *actual_stmt = castNode(Query, stmt->query)->utilityStmt;

		if (actual_stmt)
		{
			/*
			 * EXPLAIN statement may have multiple ANALYZE options.
			 * The value of the last one will take effect.
			 */
			bool		analyze = false;
			ListCell   *lc;

			foreach(lc, stmt->options)
			{
				DefElem    *opt = (DefElem *) lfirst(lc);

				if (strcmp(opt->defname, "analyze") == 0)
					analyze = defGetBoolean(opt);
			}
			if (analyze)
				return actual_stmt;
		}
	}
	return pstmt->utilityStmt;
}

static bool
YbShouldIncrementLogicalClientVersion(PlannedStmt *pstmt)
{
	Node	   *parsetree = GetActualStmtNode(pstmt);
	NodeTag		node_tag = nodeTag(parsetree);

	switch (node_tag)
	{
		case T_AlterDatabaseSetStmt:
		case T_AlterRoleSetStmt:
			return true;
		case T_AlterRoleStmt:
			{
				AlterRoleStmt *stmt = castNode(AlterRoleStmt, parsetree);

				if (list_length(stmt->options) == 1)
				{
					DefElem    *def = (DefElem *) linitial(stmt->options);

					/*
					 * In case of ALTER ROLE <role> superuser, increment the
					 * logical client as for the new backends, the role will have
					 * superuser priviledges.
					 */
					if (strcmp(def->defname, "superuser") == 0)
						return true;
				}
				break;
			}
		default:
			return false;
	}
	return false;
}

static bool
YbIsTopLevelOrAtomicStatement(ProcessUtilityContext context)
{
	return context == PROCESS_UTILITY_TOPLEVEL ||
		context == PROCESS_UTILITY_QUERY;
}

/*
 * Undo YbGetDdlMode's write of is_top_level_ddl_active once the statement is
 * done. A top-level statement clears it: not all statements (for eg. DMLs)
 * call YBTxnDdlProcessUtility and hence YbGetDdlMode, so it cannot wait to be
 * unset upon receiving the next statement. An atomic statement runs inside
 * an enclosing one and restores the value that statement had.
 */
static void
YbRestoreIsTopLevelDdlActive(ProcessUtilityContext context, bool prev_value)
{
	if (context == PROCESS_UTILITY_TOPLEVEL)
		ddl_transaction_state.is_top_level_ddl_active = false;
	else if (YbIsTopLevelOrAtomicStatement(context))
		ddl_transaction_state.is_top_level_ddl_active = prev_value;
}

/*
 * This function tells if a statement can never increment the catalog version.
 *
 * This function examines the statement. It does not examine the DDL mode,
 * because the DDL mode is not enough. A statement can start without the
 * YB_SYS_CAT_MOD_ASPECT_VERSION_INCREMENT aspect and increment the catalog
 * version later. There are three ways for this to occur:
 *
 * - A subcommand increments the catalog version. For example, CREATE TABLE ...
 *	 REFERENCES executes an ALTER TABLE subcommand for the foreign key. The
 *	 subcommand has the aspect, but the CREATE TABLE statement does not have it.
 * - An event trigger executes a DDL. YbGetDdlMode calculates the mode of that
 *	 DDL separately from the mode of the statement that fires the trigger.
 * - A later statement in the same transaction block increments the catalog
 *	 version.
 *
 * The statements for which this function returns true prevent all three of
 * these conditions.
 *
 * DISCARD ALL is the only such statement. It changes the state of the
 * session only. It drops the temporary objects of the session, but no other
 * session can see those objects, and the catalog version does not change.
 * PostgreSQL also makes DISCARD ALL a standalone statement.
 * PreventInTransactionBlock() rejects it in a transaction block, in a
 * subtransaction, in a pipeline, and in a function body. But this function is
 * called before that check, and the lock decision persists if a savepoint
 * rollback catches the error. Thus this function does the same check with
 * IsInTransactionBlock(). A DISCARD ALL that passes it is the only DDL of its
 * transaction.
 *
 * DROP TABLE of a temporary table is not such a statement. It also does not
 * increment the catalog version, but it does not prevent the three conditions
 * above. DISCARD ALL deletes its temporary objects with performDeletion(), and
 * the DISCARD statement does not fire an event trigger. DROP TABLE does fire
 * event triggers, and an event trigger can execute a DDL that increments the
 * catalog version. A transaction block can also contain DROP TABLE and a later
 * statement that increments the catalog version.
 */
static bool
YbDdlCannotIncrementCatalogVersion(Node *parsetree,
								   ProcessUtilityContext context)
{
	return IsA(parsetree, DiscardStmt) &&
		castNode(DiscardStmt, parsetree)->target == DISCARD_ALL &&
		!IsInTransactionBlock(context == PROCESS_UTILITY_TOPLEVEL);
}

YbDdlModeOptional
YbGetDdlMode(PlannedStmt *pstmt, ProcessUtilityContext context,
			 bool *requires_autonomous_transaction)
{
	bool		is_ddl = true;
	bool		should_increment_version_by_default =
		yb_test_make_all_ddl_statements_incrementing ||
		yb_always_increment_catalog_version_on_ddl;
	bool		is_version_increment = should_increment_version_by_default;
	bool		is_breaking_change = true;
	bool		is_altering_existing_data = false;
	bool		should_run_in_autonomous_transaction = false;
	bool		is_top_level = (context == PROCESS_UTILITY_TOPLEVEL);

	if (!is_top_level)
		skip_intents_txn_state.has_seen_non_top_level = true;

	Assert(requires_autonomous_transaction);
	*requires_autonomous_transaction = false;

	Node	   *parsetree = GetActualStmtNode(pstmt);
	NodeTag		node_tag = nodeTag(parsetree);

	/*
	 * During a major PG version upgrade, the logical state of the catalog is
	 * kept constant, and we're merely creating a new-major-version catalog
	 * that's semantically equivalent to the old-major version catalog. During
	 * this process we need to keep the catalog version constant, to avoid
	 * needing to refresh the catalog. This is safe because the only DDLs
	 * allowed are being performed by the new-major-version pg_restore process.
	 */
	if (IsBinaryUpgrade)
	{
		return (YbDdlModeOptional)
		{
			.has_value = true,
				.value = YbCatalogModificationAspectsToDdlMode(YB_DDL_MODE_NO_ALTERING),
		};
	}

	if (YbIsTopLevelOrAtomicStatement(context))
	{
		/*
		 * The node tag from the top-level or atomic process utility must
		 * be persisted so that DDL commands with multiple nested
		 * subcommands can determine whether catalog version should
		 * be incremented.
		 */
		ddl_transaction_state.current_stmt_node_tag = node_tag;
		ddl_transaction_state.stmt_cannot_increment_version =
			YbDdlCannotIncrementCatalogVersion(parsetree, context);
		if (ddl_transaction_state.current_stmt_ddl_command_tag != CMDTAG_UNKNOWN)
			ddl_transaction_state.last_stmt_ddl_command_tag =
				ddl_transaction_state.current_stmt_ddl_command_tag;
		ddl_transaction_state.current_stmt_ddl_command_tag =
			CreateCommandTag(parsetree);
		ddl_transaction_state.current_stmt_is_analyze =
			(node_tag == T_VacuumStmt &&
			 ddl_transaction_state.current_stmt_ddl_command_tag == CMDTAG_ANALYZE);
		/*
		 * See YbUserIdAndSecContext. With transactional DDL, YBResetDdlState
		 * runs from YBCAbortTransaction, after AbortTransaction has restored
		 * the session's own context, so a saved context would replace it:
		 * a rolled-back SET ROLE, or the matview owner and
		 * SECURITY_RESTRICTED_OPERATION of the ANALYZE that REFRESH
		 * MATERIALIZED VIEW CONCURRENTLY runs through SPI.
		 */
		if (!YBIsDdlTransactionBlockEnabled() && CheckIsAnalyzeDDL() &&
			!ddl_transaction_state.userid_and_sec_context.is_set)
		{
			Oid			save_userid;
			int			save_sec_context;

			GetUserIdAndSecContext(&save_userid, &save_sec_context);
			ddl_transaction_state.userid_and_sec_context.is_set = true;
			ddl_transaction_state.userid_and_sec_context.userid = save_userid;
			ddl_transaction_state.userid_and_sec_context.sec_context = save_sec_context;
		}
	}
	else
	{
		Assert(context == PROCESS_UTILITY_SUBCOMMAND ||
			   context == PROCESS_UTILITY_QUERY_NONATOMIC);

		is_version_increment = false;
		is_breaking_change = false;
	}

	switch (node_tag)
	{
			/*
			 * The lists of tags here have been generated using e.g.:
			 * cat $( find src/postgres -name "nodes.h" ) | grep "T_Create" | sort | uniq |
			 *   sed 's/,//g' | while read s; do echo -e "\t\tcase $s:"; done
			 * All T_Create... tags from nodes.h:
			 */

		case T_YbCreateTableGroupStmt:
		case T_CreateTableSpaceStmt:
		case T_CreatedbStmt:
		case T_DefineStmt:		/* CREATE OPERATOR/AGGREGATE/COLLATION/etc */
		case T_CommentStmt:		/* COMMENT (create new comment) */
		case T_YbCreateProfileStmt:
			/*
			 * Simple add objects are not breaking changes, and they do not even require
			 * a version increment because we do not do any negative caching for them.
			 */
			is_version_increment = should_increment_version_by_default;
			is_breaking_change = false;
			break;

		case T_RuleStmt:		/* CREATE RULE */
			/*
			 * CREATE RULE sets relhasrules to true in the table's pg_class entry.
			 * We need to increment the catalog version to ensure this change is
			 * picked up by other backends.
			 */
			is_version_increment = true;
			is_breaking_change = false;
			break;

		case T_TruncateStmt:
			/*
			 * TRUNCATE (on YB relations) using the old approach does not
			 * make any system catalog changes, so it doesn't require a
			 * version increment.
			 * TRUNCATE using the new rewrite approach changes the
			 * relfilenode field in pg_class, so it requires a version
			 * increment.
			 */
			if (!yb_enable_alter_table_rewrite)
				is_version_increment = should_increment_version_by_default;
			is_breaking_change = false;
			break;

		case T_ViewStmt:		/* CREATE VIEW */
			is_breaking_change = false;

			/*
			 * For system catalog additions we need to force cache refresh
			 * because of negative caching of pg_class and pg_type
			 * (see SearchCatCacheMiss).
			 * Concurrent transaction needs not to be aborted though.
			 */
			if (IsYsqlUpgrade &&
				YbIsCatalogNamespaceByName(castNode(ViewStmt, parsetree)->view->schemaname))
				break;

			/* Create or replace view needs to increment catalog version. */
			if (!castNode(ViewStmt, parsetree)->replace)
				is_version_increment = should_increment_version_by_default;
			break;

		case T_CompositeTypeStmt:	/* Create (composite) type */
		case T_CreateAmStmt:
		case T_CreateCastStmt:
		case T_CreateConversionStmt:
		case T_CreateDomainStmt:	/* Create (domain) type */
		case T_CreateEnumStmt:	/* Create (enum) type */
		case T_CreateEventTrigStmt:
		case T_CreateExtensionStmt:
		case T_CreateFdwStmt:
		case T_CreateForeignServerStmt:
		case T_CreateForeignTableStmt:
		case T_CreateOpClassItem:
		case T_CreateOpClassStmt:
		case T_CreateOpFamilyStmt:
		case T_CreatePLangStmt:
		case T_CreatePolicyStmt:
		case T_CreatePublicationStmt:
		case T_CreateRangeStmt: /* Create (range) type */
		case T_CreateReplicationSlotCmd:
		case T_CreateSchemaStmt:
		case T_CreateStatsStmt:
		case T_CreateSubscriptionStmt:
		case T_CreateTransformStmt:
		case T_CreateTrigStmt:
		case T_CreateUserMappingStmt:
			/*
			 * Add objects that may reference/alter other objects so we need to increment the
			 * catalog version to ensure the other objects' metadata is refreshed.
			 * This is either for:
			 * 		- objects that may refresh/alter other objects, to maintain
			 *		  such other objects' consistency and keep their metadata
			 *		  fresh
			 *		- objects where we have negative caching enabled in
			 *		  order to correctly invalidate negative cache entries
			 */
			is_breaking_change = false;
			break;

		case T_CreateRoleStmt:
			{
				is_breaking_change = false;
				/*
				 * If a create role statement does not reference another existing
				 * role there is no need to increment catalog version.
				 */
				CreateRoleStmt *stmt = castNode(CreateRoleStmt, parsetree);
				int			nopts = list_length(stmt->options);

				if (nopts == 0)
					is_version_increment = should_increment_version_by_default;
				else
				{
					bool		reference_other_role = false;
					ListCell   *lc;

					foreach(lc, stmt->options)
					{
						DefElem    *def = (DefElem *) lfirst(lc);

						if (strcmp(def->defname, "rolemembers") == 0 ||
							strcmp(def->defname, "adminmembers") == 0 ||
							strcmp(def->defname, "addroleto") == 0)
						{
							reference_other_role = true;
							break;
						}
					}
					if (!reference_other_role)
						is_version_increment = should_increment_version_by_default;
				}
				break;
			}

		case T_CreateStmt:
			{
				CreateStmt *stmt = castNode(CreateStmt, parsetree);

				is_breaking_change = false;
				/*
				 * If a partition table is being created, this means pg_inherits
				 * table that is being cached should be invalidated. If the cache
				 * is not invalidated here, it is possible that one connection
				 * could create a new partition and insert data into it without
				 * the other connections knowing about this. However, due to
				 * snapshot isolation guarantees, transactions that are already
				 * underway need not abort.
				 */
				if (stmt->partbound)
					break;

				/*
				 * Increment the catalog version for create inherited tables
				 * so that the corresponding cache can be invalidated
				 */
				if (stmt->inhRelations)
					break;

				/*
				 * For system catalog additions we need to force cache refresh
				 * because of negative caching of pg_class and pg_type
				 * (see SearchCatCacheMiss).
				 * Concurrent transaction needs not to be aborted though.
				 */
				if (IsYsqlUpgrade &&
					YbIsCatalogNamespaceByName(stmt->relation->schemaname))
				{
					/*
					 * Adding a shared relation is considered as having global
					 * impact. However when upgrading an old release, the function
					 * pg_catalog.yb_increment_all_db_catalog_versions may not
					 * exist yet, in this case YbSetIsGlobalDDL is not applicable.
					 */
					if (stmt->tablespacename &&
						strcmp(stmt->tablespacename, "pg_global") == 0 &&
						YBIsDBCatalogVersionMode())
					{
						Oid			func_oid = YbGetSQLIncrementCatalogVersionsFunctionOid();

						if (OidIsValid(func_oid))
							YbSetIsGlobalDDL();
					}
					break;
				}

				if (stmt->relation->relpersistence == RELPERSISTENCE_TEMP)
				{
					is_version_increment = false;
					is_altering_existing_data = true;
				}
				else
				{
					is_version_increment = should_increment_version_by_default;
				}
				break;
			}

			/*
			 * Create Table As Select need not include the same checks as Create Table as complex tables
			 * (eg: partitions) cannot be created using this statement.
			 */
		case T_CreateTableAsStmt:
			{
				CreateTableAsStmt *stmt = castNode(CreateTableAsStmt, parsetree);

				/*
				 * Simple add objects are not breaking changes, and they do not even require
				 * a version increment because we do not do any negative caching for them.
				 *
				 * Temp tables are session-local, so they do not need catalog version
				 * increments. They also alter existing data since they create relations
				 * visible only to this transaction/session.
				 */
				if (stmt->into && stmt->into->rel &&
					stmt->into->rel->relpersistence == RELPERSISTENCE_TEMP)
				{
					is_version_increment = false;
					is_altering_existing_data = true;
				}
				else
				{
					is_version_increment = should_increment_version_by_default;
				}
				is_breaking_change = false;
				break;
			}

		case T_CreateSeqStmt:
			is_breaking_change = false;

			/*
			 * Need to increment if owner is set to ensure its dependency
			 * cache is updated.
			 */
			if (!OidIsValid(castNode(CreateSeqStmt, parsetree)->ownerId))
				is_version_increment = should_increment_version_by_default;
			break;

		case T_CreateFunctionStmt:
			is_breaking_change = false;
			break;

		case T_DiscardStmt:		/* DISCARD ALL/SEQUENCES/TEMP */
			/*
			 * This command alters existing data. But this update affects only
			 * objects of current connection. No version increment is required.
			 */
			is_breaking_change = false;
			is_version_increment = false;
			is_altering_existing_data = true;
			break;

			/* All T_Drop... tags from nodes.h: */
		case T_DropOwnedStmt:
		case T_DropReplicationSlotCmd:
		case T_DropRoleStmt:
		case T_DropSubscriptionStmt:
		case T_DropTableSpaceStmt:
		case T_DropUserMappingStmt:
			break;

		case T_DropStmt:
			{
				/*
				 * If all dropped objects are temporary, we do not need to
				 * bump the catalog version.
				 */
				DropStmt   *stmt = castNode(DropStmt, parsetree);

				if (stmt->removeType == OBJECT_INDEX ||
					stmt->removeType == OBJECT_TABLE ||
					stmt->removeType == OBJECT_VIEW)
				{
					ListCell   *cell;

					is_version_increment = false;
					bool		marked_temp = false;

					foreach(cell, stmt->objects)
					{
						RangeVar   *rel = makeRangeVarFromNameList((List *) lfirst(cell));

						if (!YbIsRangeVarTempRelation(rel))
							is_version_increment = true;
						else
							marked_temp = true;
						if (is_version_increment && marked_temp)
							break;
					}

					if (!is_version_increment)
						is_altering_existing_data = true;
				}
				is_breaking_change = false;
				break;
			}
		case T_YbDropProfileStmt:
			is_breaking_change = false;
			break;

		case T_DropdbStmt:
			/*
			 * We already invalidate all connections to that DB by dropping it
			 * so nothing to do on the cache side.
			 */
			is_breaking_change = false;
			/*
			 * In per-database catalog version mode, we do not need to rely on
			 * catalog cache refresh to check that the database exists. We
			 * detect that the database is dropped as we can no longer find
			 * the row for MyDatabaseId when the table pg_yb_catalog_version
			 * is prefetched from the master. We do need to rely on catalog
			 * cache refresh to check that the database exists in global
			 * catalog version mode.
			 */
			if (YBIsDBCatalogVersionMode())
				is_version_increment = should_increment_version_by_default;
			break;

			/* All T_Alter... tags from nodes.h: */
		case T_AlterCollationStmt:
		case T_AlterDatabaseRefreshCollStmt:
		case T_AlterDatabaseSetStmt:
		case T_AlterDatabaseStmt:
		case T_AlterDefaultPrivilegesStmt:
		case T_AlterDomainStmt:
		case T_AlterEnumStmt:
		case T_AlterEventTrigStmt:
		case T_AlterExtensionContentsStmt:
		case T_AlterExtensionStmt:
		case T_AlterFdwStmt:
		case T_AlterForeignServerStmt:
		case T_AlterFunctionStmt:
		case T_AlterObjectDependsStmt:
		case T_AlterObjectSchemaStmt:
		case T_AlterOpFamilyStmt:
		case T_AlterOperatorStmt:
		case T_AlterOwnerStmt:
		case T_AlterPolicyStmt:
		case T_AlterPublicationStmt:
		case T_AlterRoleSetStmt:
		case T_AlterSeqStmt:
		case T_AlterStatsStmt:
		case T_AlterSubscriptionStmt:
		case T_AlterSystemStmt:
		case T_AlterTSConfigurationStmt:
		case T_AlterTSDictionaryStmt:
		case T_AlterTableCmd:
		case T_AlterTableMoveAllStmt:
		case T_AlterTableSpaceOptionsStmt:
		case T_AlterUserMappingStmt:
		case T_AlternativeSubPlan:
		case T_ReassignOwnedStmt:
		case T_AlterTypeStmt:
			break;

		case T_AlterRoleStmt:
			{
				/*
				 * If this is a simple alter role change password statement,
				 * there is no need to increment catalog version. Password
				 * is only used for authentication at connection setup time.
				 * A new password does not affect existing connections that
				 * were authenticated using the old password.
				 *
				 * Unless connection manager may authenticate against a cached
				 * pg_authid row: the long-lived auth passthrough control
				 * backends drop theirs only on a catalog version increment.
				 * The other exempt auth DDLs need no such exception: CREATE
				 * ROLE only adds rows, which a control backend reads afresh,
				 * and the control backends look pg_database up afresh for
				 * every login.
				 */
				AlterRoleStmt *stmt = castNode(AlterRoleStmt, parsetree);

				if (list_length(stmt->options) == 1)
				{
					DefElem    *def = (DefElem *) linitial(stmt->options);

					if (strcmp(def->defname, "password") == 0)
					{
						is_breaking_change = false;
						is_version_increment = should_increment_version_by_default ||
							YbConnMgrAuthMayBeStale();
					}
				}
				break;
			}

		case T_AlterTableStmt:
			{
				/*
				 * We rely on table schema version mismatch to abort
				 * transactions that touch the table.
				 */
				is_breaking_change = false;

				AlterTableStmt *stmt = castNode(AlterTableStmt, parsetree);

				if (YbIsRangeVarTempRelation(stmt->relation))
				{
					is_version_increment = false;
					is_altering_existing_data = true;
					break;
				}

				/*
				 * Must increment catalog version when creating table with foreign
				 * key reference and refresh PG cache on ongoing transactions.
				 */
				if ((context == PROCESS_UTILITY_SUBCOMMAND ||
					 context == PROCESS_UTILITY_QUERY_NONATOMIC) &&
					ddl_transaction_state.current_stmt_node_tag == T_CreateStmt &&
					node_tag == T_AlterTableStmt)
				{
					ListCell   *lcmd;

					foreach(lcmd, stmt->cmds)
					{
						AlterTableCmd *cmd = (AlterTableCmd *) lfirst(lcmd);

						if (cmd->def != NULL &&
							IsA(cmd->def, Constraint) &&
							((Constraint *) cmd->def)->contype == CONSTR_FOREIGN)
						{
							is_version_increment = true;
							break;
						}
					}
				}
				break;
			}

			/* ALTER .. RENAME TO syntax gets parsed into a T_RenameStmt node. */
		case T_RenameStmt:
			{
				const RenameStmt *const stmt = castNode(RenameStmt, parsetree);

				/*
				 * We don't have to increment the catalog version for renames
				 * on temp objects as they are only visible to the current
				 * session.
				 */
				if (stmt->relation && YbIsRangeVarTempRelation(stmt->relation))
				{
					is_breaking_change = false;
					is_version_increment = false;
					is_altering_existing_data = true;
				}
				break;
			}

			/* T_Grant... */
		case T_GrantStmt:
			/* Grant (add permission) is not a breaking change, but revoke is. */
			is_breaking_change = !castNode(GrantStmt, parsetree)->is_grant;
			break;

		case T_GrantRoleStmt:
			/* Grant (add permission) is not a breaking change, but revoke is. */
			is_breaking_change = !castNode(GrantRoleStmt, parsetree)->is_grant;
			break;

			/* T_Index... */
		case T_IndexStmt:
			{
				IndexStmt  *stmt = castNode(IndexStmt, parsetree);

				/*
				 * For nonconcurrent index backfill we do not guarantee global consistency anyway.
				 * For (new) concurrent backfill the backfill process should wait for ongoing
				 * transactions so we don't have to force a transaction abort on PG side.
				 */
				if (YbIsRangeVarTempRelation(stmt->relation))
				{
					is_version_increment = false;
					is_altering_existing_data = true;
				}
				is_breaking_change = false;
				should_run_in_autonomous_transaction = !IsInTransactionBlock(is_top_level) &&
						!YBCUsingObjectLocksGloballyForCurrentTxn();
				break;
			}

		case T_VacuumStmt:
			{
				/*
				 * Four cases:
				 * 1. VACUUM: No-op in YugabyteDB, no catalog version increment.
				 * 2. ANALYZE: Increment catalog version.
				 * 3. VACUUM ANALYZE: Same as ANALYZE, increment catalog version.
				 * 4. ANALYZE of only temporary tables (e.g. the ones REFRESH
				 *    MATERIALIZED VIEW CONCURRENTLY creates): No catalog version
				 *    increment.
				 */
				VacuumStmt *vacuum_stmt = castNode(VacuumStmt, parsetree);
				bool		is_analyze = false;
				bool		all_temp = vacuum_stmt->rels != NIL;
				ListCell   *rel_cell;

				foreach(rel_cell, vacuum_stmt->rels)
				{
					VacuumRelation *vrel = lfirst_node(VacuumRelation, rel_cell);

					if (!vrel->relation ||
						!YbIsRangeVarTempRelation(vrel->relation))
					{
						all_temp = false;
						break;
					}
				}

				is_breaking_change = false;
				is_version_increment = false;

				/* Case 2: ANALYZE */
				if (!vacuum_stmt->is_vacuumcmd)
					is_analyze = true;
				else
				{
					ListCell   *lc;
					foreach(lc, vacuum_stmt->options)
					{
						DefElem    *def_elem = lfirst_node(DefElem, lc);
						if (strcmp(def_elem->defname, "analyze") == 0)
						{
							/* Case 3: VACUUM ANALYZE */
							is_analyze = true;
							break;
						}
					}
				}

				is_ddl = is_analyze;

				/*
				 * Cases 2 & 3: Increment catalog version for ANALYZE to force
				 * catalog cache refresh for updated table statistics.
				 * Case 4: Temporary tables are session-local, so only the local
				 * tserver response cache needs to be cleared.
				 */
				if (is_analyze)
				{
					if (all_temp)
						is_altering_existing_data = true;
					else
						is_version_increment = true;
				}

				break;
			}

		case T_RefreshMatViewStmt:
			{
				RefreshMatViewStmt *stmt = castNode(RefreshMatViewStmt, parsetree);

				is_breaking_change = false;
				if (stmt->concurrent || YbRefreshMatviewInPlace())
				{
					/*
					 * REFRESH MATERIALIZED VIEW CONCURRENTLY does not need
					 * a catalog version increment as it does not alter any
					 * metadata. The command only performs data changes.
					 *
					 * In-place refresh forces the refresh to happen in a
					 * similar way.
					 */
					is_version_increment = false;
				}
				else
					/*
					 * REFRESH MATERIALIZED VIEW NONCONCURRENTLY needs a catalog
					 * version increment as it alters the metadata of the
					 * materialized view (pg_class.relfilenode). It does not need
					 * to be a breaking change as materialized views are read-only,
					 * so there is no risk of lost writes. Concurrent SELECTs may
					 * read stale data from the old matview, or fail if the old
					 * matview is dropped.
					 */
					is_version_increment = true;
				break;
			}
		case T_ReindexStmt:
			/*
			 * Does not need catalog version increment since only data changes,
			 * not metadata--unless the data itself is metadata (system index).
			 * It could be nice to force a cache refresh when fixing a system
			 * index corruption, but just because a system index is REINDEXed
			 * doesn't mean it had a corruption. If there's a system index
			 * corruption, manual intervention is already needed, so might as
			 * well let the user deal with refreshing clients.
			 */
			is_version_increment = should_increment_version_by_default;
			is_breaking_change = false;
			break;

		case T_SecLabelStmt:
			/*
			 * This is related to defining or updating a security label on a
			 * database object, so this is a breaking change.
			 */
			break;

		case T_TransactionStmt:
			{
				TransactionStmt *stmt = castNode(TransactionStmt, parsetree);

				/*
				 * We make a special case for YSQL upgrade, where we often use
				 * DML statements writing to catalog tables directly under the GUC
				 * yb_non_ddl_txn_for_sys_tables_allowed=1. These DML statements
				 * generate invalidation messages that if ignored can cause stale
				 * cache problem. We mark a COMMIT statement as ddl so that we
				 * can capture these DML-generated invalidation messages and send
				 * them to all PG backends on all the nodes.
				 */
				if (IsYsqlUpgrade &&
					stmt->kind == TRANS_STMT_COMMIT &&
				/*
				 * A COMMIT statement itself does not ensure a successful
				 * commit. If the current transaction is already aborted,
				 * it is equivalent to a ROLLBACK statement.
				 */
					IsTransactionState() &&
					YbIsInvalidationMessageEnabled())
				{
					/*
					 * We assume YSQL upgrade only makes simple use of COMMIT
					 * so that we can handle invalidation messages correctly.
					 */
					if (is_top_level)
						is_breaking_change = false;
					else
						elog(ERROR, "improper nesting level of COMMIT in YSQL upgrade");
				}
				else
					is_ddl = false;
				break;
			}

		default:
			/* Not a DDL operation. */
			is_ddl = false;
			break;
	}

	if (YbIsTopLevelOrAtomicStatement(context))
		ddl_transaction_state.is_top_level_ddl_active = is_ddl;

	/*
	 * Remember the command tag of the top-level DDL statement. Subcommands
	 * executed through SPI (for example the DDLs issued by an event trigger
	 * function) arrive with context PROCESS_UTILITY_QUERY, which
	 * YbIsTopLevelOrAtomicStatement treats as top-level, so they overwrite
	 * current_stmt_ddl_command_tag above. Keeping the top-level tag separately
	 * lets catalog version increments report the statement the user ran. This
	 * is only used for reporting, and is cleared with the rest of the DDL
	 * transaction state.
	 */
	if (is_top_level && is_ddl)
		ddl_transaction_state.top_level_stmt_ddl_command_tag =
			ddl_transaction_state.current_stmt_ddl_command_tag;

	if (!is_ddl)
	{
		/*
		 * Only clear up the DDL state if the previous statement used a separate
		 * DDL transaction.
		 */
		if (ddl_transaction_state.nesting_level == 0 &&
			!ddl_transaction_state.use_regular_txn_block)
			YBClearDdlTransactionState();
		else
			ddl_transaction_state.current_stmt_ddl_command_tag = CMDTAG_UNKNOWN;
		return (YbDdlModeOptional)
		{
		};
	}

	/*
	 * If yb_make_next_ddl_statement_nonbreaking is true, then no DDL statement
	 * will cause a breaking catalog change.
	 */
	if (yb_make_next_ddl_statement_nonbreaking)
		is_breaking_change = false;

	/*
	 * If yb_make_next_ddl_statement_nonincrementing is true, then no DDL statement
	 * will cause a catalog version to increment. Note that we also disable breaking
	 * catalog change as well because it does not make sense to only increment
	 * breaking breaking catalog version.
	 * If incremental catalog cache refresh is enabled, we ignore
	 * yb_make_next_ddl_statement_nonincrementing. Consider this example where
	 * each ddl statement increments the catalog version.
	 * BEGIN;
	 *   SET yb_make_next_ddl_statement_nonincrementing = true;
	 *   ddl_statement_1;
	 *   SET yb_make_next_ddl_statement_nonincrementing = true;
	 *   ddl_statement_2;
	 *   ddl_statement_3;
	 * END;
	 * In full refresh mode, ddl_statement_3 would have caused a full catalog cache
	 * refresh which will allow a PG backend to see the effect of ddl_statement_1
	 * and ddl_statement_2. In incremental refresh mode, ddl_statement_3 only causes
	 * an incremental catalog cache refresh and the effect of ddl_statement_1 and
	 * ddl_statement_2 are lost.
	 */
	if (yb_make_next_ddl_statement_nonincrementing &&
		!YbIsInvalidationMessageEnabled())
	{
		is_version_increment = false;
		is_breaking_change = false;
	}


	is_altering_existing_data |= is_version_increment;

	uint64_t	aspects = 0;

	if (is_altering_existing_data)
		aspects |= YB_SYS_CAT_MOD_ASPECT_ALTERING_EXISTING_DATA;

	if (is_version_increment)
		aspects |= YB_SYS_CAT_MOD_ASPECT_VERSION_INCREMENT;

	if (is_breaking_change)
	{
		aspects |= YB_SYS_CAT_MOD_ASPECT_BREAKING_CHANGE;
		/*
		 * Remember which statement made this DDL a breaking change, for the
		 * same reason as global_ddl_command_tag above. This is past the
		 * yb_make_next_ddl_statement_nonbreaking handling, so it reflects the
		 * final decision.
		 */
		if (ddl_transaction_state.breaking_ddl_command_tag == CMDTAG_UNKNOWN)
			ddl_transaction_state.breaking_ddl_command_tag =
				ddl_transaction_state.current_stmt_ddl_command_tag;
	}

	*requires_autonomous_transaction = YBIsDdlTransactionBlockEnabled() &&
		should_run_in_autonomous_transaction;

	Assert(!(ddl_transaction_state.stmt_cannot_increment_version &&
			 is_version_increment));

	if (!is_version_increment)
		ddl_transaction_state.current_stmt_ddl_command_tag = CMDTAG_UNKNOWN;

	return (YbDdlModeOptional)
	{
		.has_value = true,
			.value = YbCatalogModificationAspectsToDdlMode(aspects),
	};
}

static void
CheckAlterDatabaseDdl(PlannedStmt *pstmt)
{
	Node	   *const parsetree = GetActualStmtNode(pstmt);
	char	   *dbname = NULL;

	switch (nodeTag(parsetree))
	{
		case T_AlterDatabaseSetStmt:
			dbname = castNode(AlterDatabaseSetStmt, parsetree)->dbname;
			break;
		case T_AlterDatabaseStmt:
			dbname = castNode(AlterDatabaseStmt, parsetree)->dbname;
			break;
		case T_AlterDatabaseRefreshCollStmt:
			dbname = castNode(AlterDatabaseRefreshCollStmt, parsetree)->dbname;
			break;
		case T_RenameStmt:
			{
				const RenameStmt *const stmt = castNode(RenameStmt, parsetree);

				/*
				 * ALTER DATABASE RENAME needs to have global impact. In global
				 * catalog version mode is_global_ddl does not apply so it is
				 * not turned on.
				 */
				if (stmt->renameType == OBJECT_DATABASE)
					Assert(ddl_transaction_state.is_global_ddl ||
						   !YBIsDBCatalogVersionMode());
				break;
			}
		case T_AlterOwnerStmt:
			{
				const AlterOwnerStmt *const stmt = castNode(AlterOwnerStmt, parsetree);

				/*
				 * ALTER DATABASE OWNER needs to have global impact, however we
				 * may have a no-op ALTER DATABASE OWNER when the new owner is the
				 * same as the old owner and there is no write made to pg_database
				 * to turn on is_global_ddl. Also in global catalog version mode
				 * is_global_ddl does not apply so it is not turned on either.
				 */
				if (stmt->objectType == OBJECT_DATABASE)
					Assert(ddl_transaction_state.is_global_ddl ||
						   !YBCPgHasWriteOperationsInDdlTxnMode() ||
						   !YBIsDBCatalogVersionMode());
				break;
			}
		default:
			break;
	}
	if (dbname)
	{
		/*
		 * Some ALTER DATABASE statements do not need to be a global impact DDL,
		 * they only need to increment the catalog version of the database that
		 * is altered, which may not be the same as MyDatabaseId.
		 */
		ddl_transaction_state.database_oid = get_database_oid(dbname, false);
		ddl_transaction_state.is_global_ddl = false;
		/* The global impact is cleared, so is its attribution. */
		ddl_transaction_state.global_ddl_command_tag = CMDTAG_UNKNOWN;
	}
	else
		ddl_transaction_state.database_oid = InvalidOid;
}

static void
YBTxnDdlProcessUtility(PlannedStmt *pstmt,
					   const char *queryString,
					   bool readOnlyTree,
					   ProcessUtilityContext context,
					   ParamListInfo params,
					   QueryEnvironment *queryEnv,
					   DestReceiver *dest,
					   QueryCompletion *qc)
{

	bool		should_run_in_autonomous_transaction = false;

	/*
	 * Taken before YbGetDdlMode, which may set any of them. Unlike the rest of the state it
	 * records, these are assigned only while still unset, so a statement that throws before it
	 * finishes would leave them to be reported against someone else's catalog version bump.
	 */
	const bool	prev_is_global_ddl = ddl_transaction_state.is_global_ddl;
	const CommandTag prev_global_ddl_command_tag =
		ddl_transaction_state.global_ddl_command_tag;
	const CommandTag prev_breaking_ddl_command_tag =
		ddl_transaction_state.breaking_ddl_command_tag;
	/*
	 * A statement run through SPI, e.g. by REFRESH MATERIALIZED VIEW
	 * CONCURRENTLY or an event trigger, must hand back the enclosing
	 * statement's value when it finishes. Clearing it would let the query
	 * layer retry the enclosing DDL in READ COMMITTED, see postgres.c. It is
	 * not restored on error: postgres.c reads it to decide whether the failed
	 * statement can be retried.
	 */
	const bool	prev_is_top_level_ddl_active =
		ddl_transaction_state.is_top_level_ddl_active;
	const YbDdlModeOptional ddl_mode =
		YbGetDdlMode(pstmt, context, &should_run_in_autonomous_transaction);

	const bool	is_ddl = ddl_mode.has_value;
	const int	saved_ddl_stmt_depth = yb_ddl_stmt_depth;

	/*
	 * Start a separate DDL transaction if
	 * - yb_ddl_transaction_block_enabled is false or
	 * - If we were asked to by YbGetDdlMode. Currently, only done for
	 * CREATE INDEX outside of explicit transaction block.
	 */
	const bool	use_separate_ddl_transaction =
		is_ddl && (should_run_in_autonomous_transaction ||
				   !YBIsDdlTransactionBlockEnabled());

	/*
	 * A bump this session made may still have the master leader fetching catalog snapshots for the
	 * whole cluster. Wait for that to drain before this transaction adds another wave.
	 *
	 * A transaction bumps the version once however many DDLs it contains, so this fires on the
	 * first version-bumping DDL of each one: the session waits once per transaction, not once per
	 * DDL. In an explicit block that DDL need not be the first statement, so the wait can extend a
	 * lock hold that was going to last until commit anyway. Running at statement start rather than
	 * in the commit path keeps it interruptible and bounded by statement_timeout.
	 *
	 * The condition is the version-increment aspect YbGetDdlMode has already computed, so a
	 * statement waits exactly when it is the one that will bump: a DDL the client sent, on its own
	 * or inside a transaction block, one run from a function body, and one run from a procedure
	 * that commits between its DDLs.
	 */
	if (yb_catalog_prefetch_wave_pending &&
		is_ddl &&
		(ddl_mode.value & YB_SYS_CAT_MOD_ASPECT_VERSION_INCREMENT))
	{
		PG_TRY();
		{
			YbWaitForMasterCatalogPrefetchDrain();
		}
		PG_CATCH();
		{
			YbRestoreIsTopLevelDdlActive(context, prev_is_top_level_ddl_active);
			ddl_transaction_state.is_global_ddl = prev_is_global_ddl;
			ddl_transaction_state.global_ddl_command_tag = prev_global_ddl_command_tag;
			ddl_transaction_state.breaking_ddl_command_tag = prev_breaking_ddl_command_tag;
			PG_RE_THROW();
		}
		PG_END_TRY();
		/* Cleared after the wait, so that a cancelled one leaves the next DDL to pay for it. */
		yb_catalog_prefetch_wave_pending = false;
	}

	elog(DEBUG3, "is_ddl %d", is_ddl);
	PG_TRY();
	{
		if (is_ddl)
		{
#ifdef YB_TODO					/* utils/syscache.h has
								 * YbInitPinnedCacheIfNeeded removed. */
			if (YBIsDBCatalogVersionMode())
				/*
				 * In order to support concurrent non-global-impact DDLs
				 * across different databases, call YbInitPinnedCacheIfNeeded
				 * now which triggers a scan of pg_shdepend. This ensure that
				 * the scan is done without using a read time of the DDL
				 * transaction so that yb-master can retry read restarts
				 * automatically. Otherwise, a read restart error is
				 * returned to the PG backend the DDL statement will fail
				 * because DDLs cannot be restarted.
				 *
				 * YB NOTE: this implies a performance hit for DDL statements
				 * that do not need to call YbInitPinnedCacheIfNeeded.
				 */
				YbInitPinnedCacheIfNeeded(true /* shared_only */ );
#endif

			if (use_separate_ddl_transaction)
				YBIncrementDdlNestingLevel(ddl_mode.value);
			else
			{
				/*
				 * Disallow DDL if savepoint for DDL support is disabled and
				 * there is an active savepoint except the implicit ones created
				 * for READ COMMITTED isolation.
				 */
				if (!(yb_enable_ddl_savepoint_infra &&
					  *YBCGetGFlags()->ysql_yb_enable_ddl_savepoint_support) &&
					YBTransactionContainsNonReadCommittedSavepoint(false /* skip_backward_compat_escape_hatch */ ))
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("interleaving SAVEPOINT & DDL in transaction"
									" disallowed without DDL savepoint support"),
							 errhint("Consider enabling ysql_yb_enable_ddl_savepoint_support.")));

				YBAddDdlTxnState(ddl_mode.value);

				/*
				 * Bump before the statement runs so that its validator
				 * recompiles the function instead of reusing the cached old
				 * definition. This is done here rather than in YbGetDdlMode,
				 * which yb_pg_metrics also calls, and after YBAddDdlTxnState so
				 * that an abort from here on clears
				 * function_cache_generation_bumped.
				 */
				if (IsA(GetActualStmtNode(pstmt), CreateFunctionStmt))
				{
					++function_cache_generation;
					ddl_transaction_state.function_cache_generation_bumped = true;
				}
			}
		}

		/*
		 * ANALYZE is a DDL here, but xCluster does not replay it, so it needs
		 * no name locks. They would keep its SKIP_LOCKED option from working.
		 */
		if (is_ddl && !IsA(GetActualStmtNode(pstmt), VacuumStmt))
			yb_ddl_stmt_depth++;

		if (prev_ProcessUtility)
			prev_ProcessUtility(pstmt, queryString, readOnlyTree,
								context, params, queryEnv,
								dest, qc);
		else
			standard_ProcessUtility(pstmt, queryString, readOnlyTree,
									context, params, queryEnv,
									dest, qc);

		yb_ddl_stmt_depth = saved_ddl_stmt_depth;

		if (is_ddl)
		{
			CheckAlterDatabaseDdl(pstmt);

			if (YbShouldIncrementLogicalClientVersion(pstmt) &&
				YbIsClientYsqlConnMgr())
				ddl_transaction_state.increment_logical_client_version = true;

			if (use_separate_ddl_transaction)
				YBDecrementDdlNestingLevel();
			else
				YBMergeDdlTxnState();
		}

		YbRestoreIsTopLevelDdlActive(context, prev_is_top_level_ddl_active);
	}
	PG_CATCH();
	{
		yb_ddl_stmt_depth = saved_ddl_stmt_depth;

		if (use_separate_ddl_transaction)
		{
			/*
			 * It is possible that nesting_level has wrong value due to error.
			 * Ddl transaction state should be reset.
			 */
			YBResetDdlState();
		}
		PG_RE_THROW();
	}
	PG_END_TRY();
}

static void
YBCInstallTxnDdlHook()
{
	if (!YBCIsInitDbModeEnvVarSet())
	{
		prev_ProcessUtility = ProcessUtility_hook;
		ProcessUtility_hook = YBTxnDdlProcessUtility;
	}
};

/*
 * Used in YB to re-invalidate table cache entries either at the end of:
 * a) Transaction if DDL + DML transaction support is enabled and the
 *    transaction included an ALTER TABLE operation.
 * b) ALTER TABLE operation:
 *    1. Phase 3 scan/rewrite tables.
 *    2. Any failures during the ALTER TABLE operation, if DDL + DML transaction
 *       support is disabled.
 * c) ROLLBACK TO SAVEPOINT operation if DDL savepoint support is enabled and
 *    transaction block included an ALTER TABLE operation.
 */
void
YbInvalidateTableCacheForAlteredTables()
{
	if ((YbDdlRollbackEnabled() ||
		 YBIsDdlTransactionBlockEnabled()) &&
		ddl_transaction_state.altered_table_ids)
	{
		/*
		 * As part of DDL transaction verification, we may have incremented
		 * the schema version for the affected tables. So, re-invalidate
		 * the table cache entries of the affected tables.
		 */
		ListCell   *lc = NULL;

		foreach(lc, ddl_transaction_state.altered_table_ids)
		{
			YbDatabaseAndRelfileNodeOid *object_id =
				(YbDatabaseAndRelfileNodeOid *) lfirst(lc);

			YBC_LOG_INFO("Invalidating table cache entry for table %u:%u",
						 object_id->database_oid, object_id->relfilenode_id);

			/*
			 * This is safe to do even for tables which don't exist or have
			 * already been invalidated because this is just a deletion/marking
			 * in an in-memory map.
			 */
			YBCPgAlterTableInvalidateTableByOid(object_id->database_oid,
												object_id->relfilenode_id);
		}
	}
}

static unsigned int buffering_nesting_level = 0;

void
YBBeginOperationsBuffering()
{
	if (++buffering_nesting_level == 1)
	{
		HandleYBStatus(YBCPgStartOperationsBuffering());
	}
}

void
YBEndOperationsBuffering()
{
	/*
	 * buffering_nesting_level could be 0 because YBResetOperationsBuffering was
	 * called on starting new query and postgres calls standard_ExecutorFinish
	 * on non finished executor from previous failed query.
	 */
	if (buffering_nesting_level && !--buffering_nesting_level)
	{
		HandleYBStatus(YBCPgStopOperationsBuffering());
	}
}

void
YBResetOperationsBuffering()
{
	buffering_nesting_level = 0;
	YBCPgResetOperationsBuffering();
}

void
YBFlushBufferedOperations(YbcFlushDebugContext debug_context)
{
	HandleYBStatus(YBCPgFlushBufferedOperations(&debug_context));
}

typedef struct YbQueryState
{
	unsigned int executor_operation_nesting_level;
	unsigned int utility_operation_nesting_level;
} YbQueryState;

static YbQueryState query_state = {0};
static YbInstrumentation last_utility_yb_instr = {0};

static void
YBClearLastUtilityStats(void)
{
	memset(&last_utility_yb_instr, 0, sizeof(last_utility_yb_instr));
}

void
YBOnExecutorOperationBegin()
{
	if (query_state.executor_operation_nesting_level == 0 &&
		query_state.utility_operation_nesting_level == 0)
		YBClearLastUtilityStats();
	query_state.executor_operation_nesting_level++;
}

void
YBOnExecutorOperationEnd(struct QueryDesc *queryDesc)
{
	Assert(query_state.executor_operation_nesting_level > 0);
	if (IsYugaByteEnabled() &&
		YBIsTopLevelExecutorOperation() &&
		!queryDesc->yb_skip_finish_capture)
		YbUpdateSessionStats(&queryDesc->yb_query_stats->yb_instr);

	query_state.executor_operation_nesting_level--;
}

bool
YBIsTopLevelExecutorOperation()
{
	return query_state.executor_operation_nesting_level == 1 &&
		query_state.utility_operation_nesting_level == 0;
}

void
YBOnUtilityOperationBegin()
{
	if (query_state.utility_operation_nesting_level == 0)
		YBClearLastUtilityStats();
	query_state.utility_operation_nesting_level++;
}

void
YBOnUtilityOperationEnd()
{
	Assert(query_state.utility_operation_nesting_level > 0);

	if (query_state.utility_operation_nesting_level == 1 &&
		query_state.executor_operation_nesting_level == 0)
		YbUpdateSessionStats(&last_utility_yb_instr);

	query_state.utility_operation_nesting_level--;
}

void
YBResetOperationTracking()
{
	memset(&query_state, 0, sizeof(query_state));
	YBClearLastUtilityStats();
}

YbInstrumentation *
YBGetUtilityOperationStats()
{
	if (!IsYugaByteEnabled())
		return NULL;
	return &last_utility_yb_instr;
}

bool
YBEnableTracing()
{
	return yb_enable_docdb_tracing;
}

void
YBAdjustOperationsBuffering(int multiple)
{
	HandleYBStatus(YBCPgAdjustOperationsBuffering(multiple));
}

bool
YBReadFromFollowersEnabled()
{
	return yb_read_from_followers;
}

bool
YBFollowerReadsBehaviorBefore20482()
{
	return yb_follower_reads_behavior_before_fixing_20482;
}

int32_t
YBFollowerReadStalenessMs()
{
	return yb_follower_read_staleness_ms;
}

YbcPgYBTupleIdDescriptor *
YBCCreateYBTupleIdDescriptor(Oid db_oid, Oid table_relfilenode_oid, int nattrs)
{
	void	   *mem = palloc(sizeof(YbcPgYBTupleIdDescriptor) + nattrs * sizeof(YbcPgAttrValueDescriptor));
	YbcPgYBTupleIdDescriptor *result = mem;

	result->nattrs = nattrs;
	result->attrs = mem + sizeof(YbcPgYBTupleIdDescriptor);
	result->database_oid = db_oid;
	result->table_relfilenode_oid = table_relfilenode_oid;
	return result;
}

void
YBCFillUniqueIndexNullAttribute(YbcPgYBTupleIdDescriptor *descr)
{
	YbcPgAttrValueDescriptor *last_attr = descr->attrs + descr->nattrs - 1;

	last_attr->attr_num = YBUniqueIdxKeySuffixAttributeNumber;
	last_attr->type_entity = YbDataTypeFromOidMod(YBUniqueIdxKeySuffixAttributeNumber, BYTEAOID);
	last_attr->collation_id = InvalidOid;
	last_attr->is_null = true;
}

void
YbTestGucBlockWhileStrEqual(char **actual, const char *expected,
							const char *msg)
{
	static const int kSpinWaitMs = 100;

	while (strcmp(*actual, expected) == 0)
	{
		ereport(LOG,
				(errmsg("blocking %s for %dms", msg, kSpinWaitMs),
				 errhidestmt(true),
				 errhidecontext(true)));
		pg_usleep(kSpinWaitMs * 1000);

		/* Reload config in hopes that guc var actual changed. */
		if (ConfigReloadPending)
		{
			ConfigReloadPending = false;
			ProcessConfigFile(PGC_SIGHUP);
		}
	}
}

void
YbTestGucBlockWhileIntNotEqual(int *actual, int expected,
							const char *msg)
{
	static const int kSpinWaitMs = 100;

	while (*actual != expected)
	{
		ereport(LOG,
				(errmsg("blocking %s for %dms", msg, kSpinWaitMs),
				 errhidestmt(true),
				 errhidecontext(true)));
		pg_usleep(kSpinWaitMs * 1000);

		/* Reload config in hopes that guc var actual changed. */
		if (ConfigReloadPending)
		{
			ConfigReloadPending = false;
			ProcessConfigFile(PGC_SIGHUP);
		}
	}
}

void
YbTestGucFailIfStrEqual(char *actual, const char *expected)
{
	if (strcmp(actual, expected) == 0)
	{
		ereport(ERROR,
				(errmsg("TEST injected failure at stage %s", expected),
				 errhidestmt(true),
				 errhidecontext(true)));

	}
}

int
YbGetNumberOfFunctionOutputColumns(Oid func_oid)
{
	int			ncols = 0;		/* Equals to the number of OUT arguments. */

	HeapTuple	proctup = SearchSysCache1(PROCOID, ObjectIdGetDatum(func_oid));

	if (!HeapTupleIsValid(proctup))
		elog(ERROR, "cache lookup failed for function %u", func_oid);

	bool		is_null = false;
	Datum		proargmodes = SysCacheGetAttr(PROCOID, proctup,
											  Anum_pg_proc_proargmodes,
											  &is_null);

	Assert(!is_null);
	ArrayType  *proargmodes_arr = DatumGetArrayTypeP(proargmodes);

	ncols = 0;
	for (int i = 0; i < ARR_DIMS(proargmodes_arr)[0]; ++i)
		if (ARR_DATA_PTR(proargmodes_arr)[i] == PROARGMODE_OUT)
			++ncols;

	ReleaseSysCache(proctup);

	return ncols;
}

int
YbGetNumberOfFunctionInputParameters(Oid func_oid)
{
	int			nargs = 0;		/* Equals to the number of IN parameters. */

	HeapTuple	proctup = SearchSysCache1(PROCOID, ObjectIdGetDatum(func_oid));

	if (!HeapTupleIsValid(proctup))
		elog(ERROR, "cache lookup failed for function %u", func_oid);

	bool		is_null = false;
	Datum		pronargs = SysCacheGetAttr(PROCOID, proctup,
											  Anum_pg_proc_pronargs,
											  &is_null);

	Assert(!is_null);
	nargs = DatumGetInt16(pronargs);

	ReleaseSysCache(proctup);

	return nargs;
}

/*
 * For backward compatibility, this function dynamically adapts to the number
 * of output columns defined in pg_proc.
 */
Datum
yb_servers(PG_FUNCTION_ARGS)
{
	FuncCallContext *funcctx;

	static int	ncols = 0;

#define YB_SERVERS_COLS_V1 8
#define YB_SERVERS_COLS_V2 9
#define YB_SERVERS_COLS_V3 10

	if (ncols < YB_SERVERS_COLS_V3)
		ncols = YbGetNumberOfFunctionOutputColumns(F_YB_SERVERS);

	if (SRF_IS_FIRSTCALL())
	{
		MemoryContext oldcontext;
		TupleDesc	tupdesc;

		funcctx = SRF_FIRSTCALL_INIT();
		oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
		tupdesc = CreateTemplateTupleDesc(ncols);

		TupleDescInitEntry(tupdesc, (AttrNumber) 1,
						   "host", TEXTOID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 2,
						   "port", INT8OID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 3,
						   "num_connections", INT8OID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 4,
						   "node_type", TEXTOID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 5,
						   "cloud", TEXTOID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 6,
						   "region", TEXTOID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 7,
						   "zone", TEXTOID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 8,
						   "public_ip", TEXTOID, -1, 0);

		if (ncols >= YB_SERVERS_COLS_V2)
			TupleDescInitEntry(tupdesc, (AttrNumber) 9,
							   "uuid", TEXTOID, -1, 0);

		if (ncols >= YB_SERVERS_COLS_V3)
			TupleDescInitEntry(tupdesc, (AttrNumber) 10,
							   "universe_uuid", TEXTOID, -1, 0);
		TupleDescFinalize(tupdesc);
		funcctx->tuple_desc = BlessTupleDesc(tupdesc);

		YbcServerDescriptor *servers = NULL;
		size_t		numservers = 0;

		HandleYBStatus(YBCGetTabletServerHosts(&servers, &numservers));
		funcctx->max_calls = numservers;
		funcctx->user_fctx = servers;
		MemoryContextSwitchTo(oldcontext);
	}
	funcctx = SRF_PERCALL_SETUP();
	if (funcctx->call_cntr < funcctx->max_calls)
	{
		Datum		values[ncols];
		bool		nulls[ncols];
		HeapTuple	tuple;

		int			cntr = funcctx->call_cntr;
		YbcServerDescriptor *server = (YbcServerDescriptor *) funcctx->user_fctx + cntr;
		bool		is_primary = server->is_primary;
		const char *node_type = is_primary ? "primary" : "read_replica";

		/* TODO: Remove hard coding of port and num_connections */
		values[0] = CStringGetTextDatum(server->host);
		values[1] = Int64GetDatum(server->pg_port);
		values[2] = Int64GetDatum(0);
		values[3] = CStringGetTextDatum(node_type);
		values[4] = CStringGetTextDatum(server->cloud);
		values[5] = CStringGetTextDatum(server->region);
		values[6] = CStringGetTextDatum(server->zone);
		values[7] = CStringGetTextDatum(server->public_ip);

		if (ncols >= YB_SERVERS_COLS_V2)
			values[8] = CStringGetTextDatum(server->uuid);

		if (ncols >= YB_SERVERS_COLS_V3)
			values[9] = CStringGetTextDatum(server->universe_uuid);
		memset(nulls, 0, sizeof(nulls));
		tuple = heap_form_tuple(funcctx->tuple_desc, values, nulls);
		SRF_RETURN_NEXT(funcctx, HeapTupleGetDatum(tuple));
	}
	else
		SRF_RETURN_DONE(funcctx);

#undef YB_SERVERS_COLS_V1
#undef YB_SERVERS_COLS_V2
#undef YB_SERVERS_COLS_V3

}

bool
YbIsUtf8Locale(const char *localebuf)
{
	return strcasecmp(localebuf, "en_US.utf8") == 0 ||
		strcasecmp(localebuf, "en_US.UTF-8") == 0;
}

bool
YbIsCLocale(const char *localebuf)
{
	return strcasecmp(localebuf, "C") == 0 ||
		strcasecmp(localebuf, "POSIX") == 0;
}

bool
YBIsSupportedLibcLocale(const char *localebuf)
{
	/*
	 * For libc mode, Yugabyte only supports the basic locales.
	 */
	return YbIsCLocale(localebuf) || YbIsUtf8Locale(localebuf);
}

void
YbCheckUnsupportedLibcLocale(const char *localebuf)
{
	if (IsYugaByteEnabled() && !YBIsSupportedLibcLocale(localebuf))
	{
		char	   *locale = pstrdup(localebuf);

		if (yb_test_collation)
		{
			/*
			 * For testing to be stable across linux and mac, normalize
			 * the locale name.
			 */
			char	   *utf8 = strstr(locale, "UTF-8");

			if (utf8)
				strcpy(utf8, "utf8");
		}
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("unsupprted locale name: \"%s\"", locale)));
	}
}

static YbcStatus
YbGetTablePropertiesCommon(Relation rel)
{
	if (rel->yb_table_properties)
	{
		/* Already loaded, nothing to do */
		return NULL;
	}

	Oid			dbid = YBCGetDatabaseOid(rel);
	Oid			relfileNodeId = YbGetRelfileNodeId(rel);

	YbcPgTableDesc desc = NULL;
	YbcStatus	status = YBCPgGetTableDesc(dbid, relfileNodeId, &desc);

	if (status)
		return status;

	/* Relcache entry data must live in CacheMemoryContext */
	rel->yb_table_properties =
		MemoryContextAllocZero(CacheMemoryContext, sizeof(YbcTablePropertiesData));

	return YBCPgGetTableProperties(desc, rel->yb_table_properties);
}

YbcTableProperties
YbGetTableProperties(Relation rel)
{
	HandleYBStatus(YbGetTablePropertiesCommon(rel));
	return rel->yb_table_properties;
}

YbcTableProperties
YbGetTablePropertiesById(Oid relid)
{
	Relation	relation = RelationIdGetRelation(relid);

	HandleYBStatus(YbGetTablePropertiesCommon(relation));
	RelationClose(relation);
	return relation->yb_table_properties;
}

YbcTableProperties
YbTryGetTableProperties(Relation rel)
{
	bool		not_found = false;

	HandleYBStatusIgnoreNotFound(YbGetTablePropertiesCommon(rel), &not_found);
	return not_found ? NULL : rel->yb_table_properties;
}

YbTableDistribution
YbGetTableDistribution(Relation relation)
{
	YbTableDistribution result;
	if (IsSystemRelation(relation))
		result = YB_SYSTEM;
	else
	{
		HandleYBStatus(YbGetTablePropertiesCommon(relation));
		if (relation->yb_table_properties->is_colocated)
			result = YB_COLOCATED;
		else if (relation->yb_table_properties->num_hash_key_columns > 0)
			result = YB_HASH_SHARDED;
		else
			result = YB_RANGE_SHARDED;
	}
	return result;
}

YbTableDistribution
YbGetTableDistributionById(Oid relid)
{
	Relation	relation = RelationIdGetRelation(relid);
	YbTableDistribution result = YbGetTableDistribution(relation);
	RelationClose(relation);
	return result;
}

Datum
yb_hash_code(PG_FUNCTION_ARGS)
{
	/* Create buffer for hashing */
	char	   *arg_buf;

	size_t		size = 0;

	for (int i = 0; i < PG_NARGS(); i++)
	{
		Oid			argtype = get_fn_expr_argtype(fcinfo->flinfo, i);

		if (unlikely(argtype == UNKNOWNOID))
		{
			ereport(ERROR,
					(errcode(ERRCODE_INDETERMINATE_DATATYPE),
					 errmsg("undefined datatype given to yb_hash_code")));
			PG_RETURN_NULL();
		}

		size_t		typesize;
		const YbcPgTypeEntity *typeentity = YbDataTypeFromOidMod(InvalidAttrNumber,
																 argtype);
		YbcStatus	status = YBCGetDocDBKeySize(PG_GETARG_DATUM(i), typeentity,
												PG_ARGISNULL(i), &typesize);

		if (unlikely(status))
		{
			YBCFreeStatus(status);
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("unsupported datatype given to yb_hash_code"),
					 errdetail("Only types supported by HASH key columns are allowed."),
					 errhint("Use explicit casts to ensure input types are as desired.")));
			PG_RETURN_NULL();
		}
		size += typesize;
	}

	arg_buf = palloc(size);

	/* TODO(Tanuj): Look into caching the above buffer */

	char	   *arg_buf_pos = arg_buf;

	size_t		total_bytes = 0;

	for (int i = 0; i < PG_NARGS(); i++)
	{
		Oid			argtype = get_fn_expr_argtype(fcinfo->flinfo, i);
		const YbcPgTypeEntity *typeentity = YbDataTypeFromOidMod(InvalidAttrNumber,
																 argtype);
		size_t		written;
		YbcStatus	status = YBCAppendDatumToKey(PG_GETARG_DATUM(i),
												 typeentity,
												 PG_ARGISNULL(i), arg_buf_pos,
												 &written);

		if (unlikely(status))
		{
			YBCFreeStatus(status);
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("unsupported datatype given to yb_hash_code"),
					 errdetail("Only types supported by HASH key columns are allowed."),
					 errhint("Use explicit casts to ensure input types are as desired.")));
			PG_RETURN_NULL();
		}
		arg_buf_pos += written;

		total_bytes += written;
	}

	/* hash the contents of the buffer and return */
	uint16_t	hashed_val = YBCCompoundHash(arg_buf, total_bytes);

	pfree(arg_buf);

	PG_RETURN_UINT16(hashed_val);
}

/*
 * For backward compatibility, this function dynamically adapts to the number
 * of output columns defined in pg_proc.
 */
Datum
yb_table_properties(PG_FUNCTION_ARGS)
{
	Oid			relid = PG_GETARG_OID(0);
	TupleDesc	tupdesc;

	int			expected_ncols = 5;

	static int	ncols = 0;

	if (ncols < expected_ncols)
		ncols = YbGetNumberOfFunctionOutputColumns(8033);	/* yb_table_properties
															 * function oid
															 * hardcoded in
															 * pg_proc.dat */

	Datum		values[ncols];
	bool		nulls[ncols];

	Relation	rel = relation_open(relid, AccessShareLock);
	Oid			dbid = YBCGetDatabaseOid(rel);
	Oid			relfileNodeId = YbGetRelfileNodeId(rel);

	YbcPgTableDesc yb_tabledesc = NULL;
	YbcTablePropertiesData yb_table_properties;
	bool		not_found = false;

	HandleYBStatusIgnoreNotFound(YBCPgGetTableDesc(dbid, relfileNodeId,
												   &yb_tabledesc),
								 &not_found);
	if (!not_found)
		HandleYBStatusIgnoreNotFound(YBCPgGetTableProperties(yb_tabledesc,
															 &yb_table_properties),
									 &not_found);

	tupdesc = CreateTemplateTupleDesc(ncols);
	TupleDescInitEntry(tupdesc, (AttrNumber) 1,
					   "num_tablets", INT8OID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 2,
					   "num_hash_key_columns", INT8OID, -1, 0);
	TupleDescInitEntry(tupdesc, (AttrNumber) 3,
					   "is_colocated", BOOLOID, -1, 0);
	if (ncols >= expected_ncols)
	{
		TupleDescInitEntry(tupdesc, (AttrNumber) 4,
						   "tablegroup_oid", OIDOID, -1, 0);
		TupleDescInitEntry(tupdesc, (AttrNumber) 5,
						   "colocation_id", OIDOID, -1, 0);
	}
	TupleDescFinalize(tupdesc);
	BlessTupleDesc(tupdesc);

	if (!not_found)
	{
		YbcTableProperties yb_props = &yb_table_properties;

		values[0] = Int64GetDatum(yb_props->num_tablets);
		values[1] = Int64GetDatum(yb_props->num_hash_key_columns);
		values[2] = BoolGetDatum(yb_props->is_colocated);
		if (ncols >= expected_ncols)
		{
			values[3] = (OidIsValid(yb_props->tablegroup_oid) ?
						 ObjectIdGetDatum(yb_props->tablegroup_oid) :
						 (Datum) 0);
			values[4] = (OidIsValid(yb_props->colocation_id) ?
						 ObjectIdGetDatum(yb_props->colocation_id) :
						 (Datum) 0);
		}

		memset(nulls, 0, sizeof(nulls));
		if (ncols >= expected_ncols)
		{
			nulls[3] = !OidIsValid(yb_props->tablegroup_oid);
			nulls[4] = !OidIsValid(yb_props->colocation_id);
		}
	}
	else
	{
		/* Table does not exist in YB, set nulls for all columns. */
		memset(nulls, 1, sizeof(nulls));
	}

	relation_close(rel, AccessShareLock);

	return HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls));
}

Datum
yb_database_clones(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	TupleDesc	tupdesc;
	Tuplestorestate *tupstore;
	MemoryContext per_query_ctx;
	MemoryContext oldcontext;
	int			i;
#define YB_DATABASE_CLONES_COLS 7

	/* check to see if caller supports us returning a tuplestore */
	if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("set-valued function called in context that cannot accept a set")));

	if (!(rsinfo->allowedModes & SFRM_Materialize))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("materialize mode required, but it is not " \
						"allowed in this context")));

	/*
	 * Switch context to construct returned data structures and store
	 * returned values from tserver.
	 */
	per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
	oldcontext = MemoryContextSwitchTo(per_query_ctx);

	/* Build a tuple descriptor */
	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		ereport(ERROR,
				(errmsg_internal("return type must be a row type")));

	tupstore = tuplestore_begin_heap(true, false, work_mem);
	rsinfo->returnMode = SFRM_Materialize;
	rsinfo->setResult = tupstore;
	rsinfo->setDesc = tupdesc;

	YbcPgDatabaseCloneInfo *database_clones_info = NULL;
	size_t		num_clones = 0;

	HandleYBStatus(YBCDatabaseClones(&database_clones_info, &num_clones));

	for (i = 0; i < num_clones; ++i)
	{
		YbcPgDatabaseCloneInfo *clone_info = (YbcPgDatabaseCloneInfo *) database_clones_info + i;
		Datum		values[YB_DATABASE_CLONES_COLS];
		bool		nulls[YB_DATABASE_CLONES_COLS];

		memset(values, 0, sizeof(values));
		memset(nulls, 0, sizeof(nulls));


		values[1] = CStringGetTextDatum(clone_info->db_name);
		values[2] = ObjectIdGetDatum(clone_info->parent_db_id);
		values[3] = CStringGetTextDatum(clone_info->parent_db_name);
		values[4] = CStringGetTextDatum(clone_info->state);
		values[5] = TimestampTzGetDatum(clone_info->as_of_time);

		/* Optional values that are not set all the time */
		if (OidIsValid(clone_info->db_id))
		{
			values[0] = ObjectIdGetDatum(clone_info->db_id);
		}
		else
			nulls[0] = true;

		if (strlen(clone_info->failure_reason))
		{
			values[6] = CStringGetTextDatum(clone_info->failure_reason);
		}
		else
			nulls[6] = true;

		tuplestore_putvalues(tupstore, tupdesc, values, nulls);
	}

#undef YB_DATABASE_CLONES_COLS

	MemoryContextSwitchTo(oldcontext);

	return (Datum) 0;
}

/* This function caches the local tserver's uuid locally */
const unsigned char *
YbGetLocalTServerUuid()
{
	static const unsigned char *local_tserver_uuid = NULL;

	if (!local_tserver_uuid && IsYugaByteEnabled())
		local_tserver_uuid = YBCGetLocalTserverUuid();

	return local_tserver_uuid;
}

Datum
yb_get_local_tserver_uuid(PG_FUNCTION_ARGS)
{
	pg_uuid_t *uuid = (pg_uuid_t *) palloc(UUID_LEN);
	memcpy(uuid->data, YbGetLocalTServerUuid(), UUID_LEN);
	return UUIDPGetDatum(uuid);
}

/*
 * This function is adapted from code of PQescapeLiteral() in fe-exec.c.
 * If use_quote_strategy_token is false, the string value will be converted
 * to an SQL string literal and appended to the given StringInfo.
 * If use_quote_strategy_token is true, the string value will be enclosed in
 * double quotes, backslashes will be escaped and the value will be appended
 * to the given StringInfo.
 */
static void
appendStringToString(StringInfo buf, const char *str, int encoding,
					 bool use_quote_strategy_token)
{
	const char *s;
	int			num_quotes = 0;
	int			num_backslashes = 0;
	int			len = strlen(str);
	int			input_len;

	/* Scan the string for characters that must be escaped. */
	for (s = str; (s - str) < strlen(str) && *s != '\0'; ++s)
	{
		if ((*s == '\'' && !use_quote_strategy_token))
			++num_quotes;
		else if (*s == '\\')
			++num_backslashes;
		else if (IS_HIGHBIT_SET(*s))
		{
			int			charlen;

			/* Slow path for possible multibyte characters */
			charlen = pg_encoding_mblen(encoding, s);

			/* Multibyte character overruns allowable length. */
			if ((s - str) + charlen > len || memchr(s, 0, charlen) != NULL)
			{
				ereport(ERROR,
						(errcode(ERRCODE_DATA_EXCEPTION),
						 errmsg("incomplete multibyte character")));
			}

			/* Adjust s, bearing in mind that for loop will increment it. */
			s += charlen - 1;
		}
	}

	input_len = s - str;

	/*
	 * If we are escaping a literal that contains backslashes, we use the
	 * escape string syntax so that the result is correct under either value
	 * of standard_conforming_strings.
	 * Note: if we are using double quotes, the string should not have escape
	 * string syntax.
	 */
	if (num_backslashes > 0 && !use_quote_strategy_token)
	{
		appendStringInfoChar(buf, 'E');
	}

	/* Opening quote. */
	use_quote_strategy_token ? appendStringInfoChar(buf, '\"') :
		appendStringInfoChar(buf, '\'');

	/*
	 * Use fast path if possible.
	 *
	 * We've already verified that the input string is well-formed in the
	 * current encoding. If it contains no quotes and, in the case of
	 * literal-escaping, no backslashes, then we can just copy it directly to
	 * the output buffer, adding the necessary quotes.
	 *
	 * If not, we must rescan the input and process each character
	 * individually.
	 */
	if (num_quotes == 0 && num_backslashes == 0)
	{
		appendStringInfoString(buf, str);
	}
	else
	{
		for (s = str; s - str < input_len; ++s)
		{
			/*
			 * Note: if we are using double quotes, we do not need to escape
			 * single quotes.
			 */
			if ((*s == '\'' && !use_quote_strategy_token) || *s == '\\')
			{
				appendStringInfoChar(buf, *s);
				appendStringInfoChar(buf, *s);
			}
			else if (!IS_HIGHBIT_SET(*s))
				appendStringInfoChar(buf, *s);
			else
			{
				int			charlen = pg_encoding_mblen(encoding, s);

				while (1)
				{
					appendStringInfoChar(buf, *s);
					if (--charlen == 0)
						break;
					++s;		/* for loop will provide the final increment */
				}
			}
		}
	}

	/* Closing quote. */
	use_quote_strategy_token ? appendStringInfoChar(buf, '\"') :
		appendStringInfoChar(buf, '\'');
}

/*
 * This function is adapted from code in pg_dump.c.
 * It converts an internal raw datum value to a output string based on
 * column type, and append the string to the StringInfo input parameter.
 * Datum of all types can be generated in a quoted string format
 * (e.g., '100' for integer 100), and rely on PG's type cast to function
 * correctly. Here, we specifically handle some cases to ignore quotes to
 * make the generated string look better.
 */
static void
appendDatumToString(StringInfo str, uint64_t datum, Oid typid, int encoding,
					bool use_double_quotes)
{
	const char *datum_str = YBDatumToString(datum, typid);

	switch (typid)
	{
		case INT2OID:
		case INT4OID:
		case INT8OID:
		case OIDOID:
		case FLOAT4OID:
		case FLOAT8OID:
		case NUMERICOID:
			/*
			 * These types are converted to string without quotes unless
			 * they contain values: Infinity and NaN.
			 */
			if (strspn(datum_str, "0123456789 +-eE.") == strlen(datum_str))
				appendStringInfoString(str, datum_str);
			else
				use_double_quotes ?
					appendStringInfo(str, "\"%s\"", datum_str) :
					appendStringInfo(str, "'%s'", datum_str);
			break;
			/*
			 * Currently, cannot create tables/indexes with a key containing
			 * type 'BIT' or 'VARBIT'.
			 */
		case BITOID:
		case VARBITOID:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("type: %s not yet supported",
							YBPgTypeOidToStr(typid))));
			break;
		default:
			/* All other types are appended as string literals. */
			appendStringToString(str, datum_str, encoding,
								 use_double_quotes);
			break;
	}
}

/*
 * This function gets range relations' split point values as PG datums.
 * It also stores key columns' data types in input parameters: pkeys_atttypid.
 */
static void
getSplitPointsInfo(Oid relid, YbcPgTableDesc yb_tabledesc,
				   YbcTableProperties yb_table_properties,
				   Oid *pkeys_atttypid,
				   YbcPgSplitDatum *split_datums,
				   bool *has_null, bool *has_gin_null)
{
	Assert(yb_table_properties->num_tablets > 1);

	size_t		num_range_key_columns = yb_table_properties->num_range_key_columns;
	const YbcPgTypeEntity *type_entities[num_range_key_columns];
	YbcPgTypeAttrs type_attrs_arr[num_range_key_columns];

	/*
	 * Get key columns' YbcPgTypeEntity and YbcPgTypeAttrs.
	 * For range-partitioned tables, use primary key to get key columns' type
	 * info. For range-partitioned indexes, get key columns' type info from
	 * indexes themselves.
	 */
	Relation	rel = relation_open(relid, AccessShareLock);
	bool		is_table = rel->rd_rel->relkind == RELKIND_RELATION ||
		rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE;
	Relation	index_rel = (is_table ?
							 relation_open(RelationGetPrimaryKeyIndex(rel, false),
										   AccessShareLock) :
							 rel);
	Form_pg_index rd_index = index_rel->rd_index;
	TupleDesc	tupledesc = rel->rd_att;

	for (int i = 0; i < rd_index->indnkeyatts; ++i)
	{
		Form_pg_attribute attr = TupleDescAttr(tupledesc,
											   (is_table ?
												rd_index->indkey.values[i] - 1 :
												i));

		type_entities[i] = YbDataTypeFromOidMod(InvalidAttrNumber,
												attr->atttypid);
		YbcPgTypeAttrs type_attrs;

		type_attrs.typmod = attr->atttypmod;
		type_attrs_arr[i] = type_attrs;
		pkeys_atttypid[i] = attr->atttypid;
	}
	if (is_table)
		relation_close(index_rel, AccessShareLock);
	relation_close(rel, AccessShareLock);

	/* Get Split point values as Postgres datums */
	HandleYBStatus(YBCGetSplitPoints(yb_tabledesc, type_entities,
									 type_attrs_arr, split_datums, has_null,
									 has_gin_null));
}

/*
 * This function constructs SPLIT AT VALUES clause for range-partitioned tables
 * with more than one tablet.
 */
static void
rangeSplitClause(Oid relid, YbcPgTableDesc yb_tabledesc,
				 YbcTableProperties yb_table_properties, StringInfo str)
{
	Assert(!str->len);
	Assert(yb_table_properties->num_tablets > 1);
	size_t		num_range_key_columns = yb_table_properties->num_range_key_columns;
	size_t		num_splits = yb_table_properties->num_tablets - 1;
	Oid			pkeys_atttypid[num_range_key_columns];
	YbcPgSplitDatum split_datums[num_splits * num_range_key_columns];
	StringInfo	prev_split_point = makeStringInfo();
	StringInfo	cur_split_point = makeStringInfo();
	bool		has_null = false;
	bool		has_gin_null = false;

	/* Get Split point values as Postgres datum */
	getSplitPointsInfo(relid, yb_tabledesc, yb_table_properties, pkeys_atttypid,
					   split_datums, &has_null, &has_gin_null);

	/*
	 * Check for existence of NULL in split points.
	 * We don't support specify NULL in SPLIT AT VALUES clause for both
	 * CREATE TABLE and CREATE INDEX.
	 * However, split points of indexes generated by tablet splitting can have
	 * NULLs in its split points.
	 */
	if (has_null)
	{
		ereport(WARNING,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("NULL value present in split points"),
				 errdetail("Specifying NULL value in SPLIT AT VALUES clause is "
						   "not supported.")));
		return;
	}

	/*
	 * Check for existence of GinNull in split points.
	 * We don't support (1) decoding GinNull into Postgres datum and
	 * (2) specify GinNull in SPLIT AT VALUES clause for both
	 * CREATE TABLE and CREATE INDEX.
	 * However, split points of GIN indexes generated by tablet splitting can have
	 * GinNull in its split points.
	 */
	if (has_gin_null)
	{
		ereport(WARNING,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("GinNull value present in split points"),
				 errdetail("Specifying GinNull value in SPLIT AT VALUES clause is "
						   "not supported.")));
		return;
	}

	/* Process Datum and use StringInfo to accumulate c-string data */
	appendStringInfoString(str, "SPLIT AT VALUES (");
	for (int split_idx = 0; split_idx < num_splits; ++split_idx)
	{
		if (split_idx)
		{
			appendStringInfoString(str, ", ");
		}
		appendStringInfoChar(cur_split_point, '(');
		for (int col_idx = 0; col_idx < num_range_key_columns; ++col_idx)
		{
			if (col_idx)
			{
				appendStringInfoString(cur_split_point, ", ");
			}
			int			split_datum_idx = split_idx * num_range_key_columns + col_idx;

			if (split_datums[split_datum_idx].datum_kind ==
				YB_YQL_DATUM_LIMIT_MIN)
			{
				/* Min boundary */
				appendStringInfoString(cur_split_point, "MINVALUE");
			}
			else if (split_datums[split_datum_idx].datum_kind ==
					 YB_YQL_DATUM_LIMIT_MAX)
			{
				/* Max boundary */
				appendStringInfoString(cur_split_point, "MAXVALUE");
			}
			else
			{
				/* Actual datum value */
				appendDatumToString(cur_split_point,
									split_datums[split_datum_idx].datum,
									pkeys_atttypid[col_idx],
									pg_get_client_encoding(),
									false /* use_double_quotes */ );
			}
		}
		appendStringInfoChar(cur_split_point, ')');

		/*
		 * Check for duplicate split points.
		 * Given current syntax of SPLIT AT VALUES doesn't allow specifying
		 * hidden column values for indexes, and tablet splitting can
		 * happen on hidden columns of indexes,
		 * duplicate split points (excluding the hidden column)
		 * can happen for indexes.
		 */
		if (strcmp(cur_split_point->data, prev_split_point->data) == 0)
		{
			ereport(WARNING,
					(errcode(ERRCODE_WARNING),
					 errmsg("duplicate split points in SPLIT AT VALUES clause "
							"of relation with oid %u", relid)));
			/* Empty string if duplicate split points exist. */
			resetStringInfo(str);
			return;
		}
		appendStringInfoString(str, cur_split_point->data);
		resetStringInfo(prev_split_point);
		appendStringInfoString(prev_split_point, cur_split_point->data);
		resetStringInfo(cur_split_point);
	}
	appendStringInfoChar(str, ')');
}

/*
 * This function is used to retrieve a range partitioned table's split points
 * as a list of list of Exprs.
 */
static void
getRangeSplitPointsList(Oid relid, YbcPgTableDesc yb_tabledesc,
						YbcTableProperties yb_table_properties,
						List **split_points)
{
	Assert(yb_table_properties->num_tablets > 1);
	size_t		num_range_key_columns = yb_table_properties->num_range_key_columns;
	size_t		num_splits = yb_table_properties->num_tablets - 1;
	Oid			pkeys_atttypid[num_range_key_columns];
	YbcPgSplitDatum split_datums[num_splits * num_range_key_columns];
	bool		has_null;
	bool		has_gin_null;

	/* Get Split point values as YbcPgSplitDatum. */
	getSplitPointsInfo(relid, yb_tabledesc, yb_table_properties,
					   pkeys_atttypid, split_datums, &has_null, &has_gin_null);

	/* Construct split points list. */
	for (int split_idx = 0; split_idx < num_splits; ++split_idx)
	{
		List	   *split_point = NIL;

		for (int col_idx = 0; col_idx < num_range_key_columns; ++col_idx)
		{
			int			split_datum_idx = split_idx * num_range_key_columns + col_idx;

			switch (split_datums[split_datum_idx].datum_kind)
			{
					ColumnRef  *c;
					StringInfo	str;

				case YB_YQL_DATUM_LIMIT_MIN:
					c = makeNode(ColumnRef);
					c->fields = list_make1(makeString("minvalue"));
					split_point = lappend(split_point, c);
					break;
				case YB_YQL_DATUM_LIMIT_MAX:
					c = makeNode(ColumnRef);
					c->fields = list_make1(makeString("maxvalue"));
					split_point = lappend(split_point, c);
					break;
				default:
					str = makeStringInfo();
					appendDatumToString(str,
										split_datums[split_datum_idx].datum,
										pkeys_atttypid[col_idx],
										pg_get_client_encoding(),
										true /* use_double_quotes */ );
					Node	   *value = nodeRead(str->data, str->len);
					A_Const    *n = makeNode(A_Const);

					switch (value->type)
					{
						case T_Integer:
							n->val.ival = *((Integer *) value);
							break;
						case T_Float:
							n->val.fval = *((Float *) value);
							break;
						case T_Boolean:
							n->val.boolval = *((Boolean *) value);
							break;
						case T_String:
							n->val.sval = *((String *) value);
							break;
						case T_BitString:
							n->val.bsval = *((BitString *) value);
							break;
						default:
							ereport(ERROR,
									(errmsg("unexpected node type %d",
											value->type)));
					}
					split_point = lappend(split_point, n);
			}
		}
		*split_points = lappend(*split_points, split_point);
	}
}

Datum
yb_get_range_split_clause(PG_FUNCTION_ARGS)
{
	Oid			relid = PG_GETARG_OID(0);
	bool		exists_in_yb = false;
	YbcPgTableDesc yb_tabledesc = NULL;
	YbcTablePropertiesData yb_table_properties;
	StringInfoData str;
	char	   *range_split_clause = NULL;
	Relation	relation = RelationIdGetRelation(relid);
	Oid			relfileNodeId;

	if (relation)
	{
		relfileNodeId = YbGetRelfileNodeId(relation);
		RelationClose(relation);
		HandleYBStatus(YBCPgTableExists(MyDatabaseId, relfileNodeId,
										&exists_in_yb));
	}

	if (!exists_in_yb)
	{
		elog(NOTICE, "relation with oid %u is not backed by YB", relid);
		PG_RETURN_NULL();
	}

	HandleYBStatus(YBCPgGetTableDesc(MyDatabaseId, relfileNodeId,
									 &yb_tabledesc));
	HandleYBStatus(YBCPgGetTableProperties(yb_tabledesc, &yb_table_properties));

	if (yb_table_properties.num_hash_key_columns > 0)
	{
		elog(NOTICE, "relation with oid %u is not range-partitioned", relid);
		PG_RETURN_NULL();
	}

	/*
	 * Get SPLIT AT VALUES clause for range relations with more than one tablet.
	 * Skip one-tablet range-partition relations such that this function
	 * return an empty string for them.
	 *
	 * For YB backup, if an error is thrown from a PG backend, ysql_dump will
	 * exit, generate an empty YSQLDUMP file, and block YB backup workflow.
	 * Currently, we don't have the functionality to adjust options used for
	 * ysql_dump on YBA and YBM, so we don't have a way to to turn on/off
	 * a backup-related feature used in ysql_dump.
	 * There are known cases which caused decoding of split points to fail in
	 * the past and are handled specifically now.
	 * (1) null values appear in split points after tablet splitting
	 * (2) GinNull values appear in split points after tablet splitting
	 * (3) duplicate split points appear after tablet splitting on an
	 *     index's hidden column
	 * Thus, for the sake of YB backup, protect the split point decoding with
	 * TRY CATCH block in case decoding fails due to other unknown cases.
	 * Return an empty string if decoding fails.
	 */
	initStringInfo(&str);
	PG_TRY();
	{
		if (yb_table_properties.num_tablets > 1)
			rangeSplitClause(relid, yb_tabledesc, &yb_table_properties, &str);
	}
	PG_CATCH();
	{
		ereport(WARNING,
				(errcode(ERRCODE_WARNING),
				 errmsg("cannot decode split point in SPLIT AT VALUES clause "
						"of relation with oid %u", relid),
				 errdetail("Returning an empty string instead.")));
		/* Empty string if split point decoding fails. */
		resetStringInfo(&str);
	}
	PG_END_TRY();
	range_split_clause = str.data;

	PG_RETURN_CSTRING(range_split_clause);
}

const char *
yb_fetch_current_transaction_priority(void)
{
	YbcTxnPriorityRequirement txn_priority_type;
	double		txn_priority;
	static char buf[50];

	txn_priority_type = YBCGetTransactionPriorityType();
	txn_priority = YBCGetTransactionPriority();

	if (txn_priority_type == kHighestPriority)
		snprintf(buf, sizeof(buf), "Highest priority transaction");
	else if (txn_priority_type == kHigherPriorityRange)
		snprintf(buf, sizeof(buf),
				 "%.9lf (High priority transaction)", txn_priority);
	else
		snprintf(buf, sizeof(buf),
				 "%.9lf (Normal priority transaction)", txn_priority);

	return buf;
}

Datum
yb_get_current_transaction_priority(PG_FUNCTION_ARGS)
{
	PG_RETURN_CSTRING(yb_fetch_current_transaction_priority());
}

Datum
yb_get_effective_transaction_isolation_level(PG_FUNCTION_ARGS)
{
	PG_RETURN_CSTRING(yb_fetch_effective_transaction_isolation_level());
}

Datum
yb_get_current_transaction(PG_FUNCTION_ARGS)
{
	pg_uuid_t  *txn_id = NULL;
	bool		is_null = false;

	if (!yb_enable_pg_locks)
	{
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("get_current_transaction is unavailable"),
						errdetail("yb_enable_pg_locks is false or a system "
								  "upgrade is in progress")));
	}

	txn_id = (pg_uuid_t *) palloc(sizeof(pg_uuid_t));
	HandleYBStatus(YBCPgGetSelfActiveTransaction((YbcPgUuid *) txn_id,
												 &is_null));

	if (is_null)
		PG_RETURN_NULL();

	PG_RETURN_UUID_P(txn_id);
}

Datum
yb_cancel_transaction(PG_FUNCTION_ARGS)
{
	if (!IsYbDbAdminUser(GetUserId()))
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("permission denied to cancel transaction")));

	pg_uuid_t  *id = PG_GETARG_UUID_P(0);
	YbcStatus	status = YBCPgCancelTransaction(id->data);

	if (status)
	{
		ereport(NOTICE,
				(errmsg("failed to cancel transaction"),
				 errdetail("%s", YBCMessageAsCString(status))));
		YBCFreeStatus(status);
		PG_RETURN_BOOL(false);
	}
	YBCFreeStatus(status);
	PG_RETURN_BOOL(true);
}

/*
 * This PG function takes one optional bool input argument (legacy).
 * If the input argument is not specified or its value is false, this function
 * returns whether the current database is a colocated database.
 * If the value of the input argument is true, this function returns whether the
 * current database is a legacy colocated database.
 */
Datum
yb_is_database_colocated(PG_FUNCTION_ARGS)
{
	if (!PG_GETARG_BOOL(0))
		PG_RETURN_BOOL(MyDatabaseColocated);
	PG_RETURN_BOOL(MyDatabaseColocated && MyColocatedDatabaseLegacy);
}

/*
 * Return leader SST+WAL disk size in bytes for a tablegroup's colocation
 * parent tablet. Matches GetTableDiskSize / pg_table_size semantics (RF=1
 * leader footprint). Errors if the oid is not a pg_yb_tablegroup entry.
 */
Datum
yb_tablegroup_size(PG_FUNCTION_ARGS)
{
	Oid			tablegroup_oid = PG_GETARG_OID(0);
	int64_t		size = 0;
	int32_t		num_missing_tablets = 0;
	char	   *grpname;

	grpname = get_tablegroup_name(tablegroup_oid);
	if (grpname == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_OBJECT),
				 errmsg("tablegroup with OID %u does not exist", tablegroup_oid)));

	HandleYBStatus(YBCPgGetTablegroupDiskSize(tablegroup_oid,
											  MyDatabaseId,
											  MyDatabaseColocated,
											  &size,
											  &num_missing_tablets));
	if (num_missing_tablets > 0)
	{
		elog(NOTICE,
			 "%d tablets of tablegroup %s did not provide disk size "
			 "estimates, and were not added to the displayed totals.",
			 num_missing_tablets,
			 grpname);
	}

	PG_RETURN_INT64(size);
}

/*
 * This function serves mostly as a helper for YSQL migration to introduce
 * pg_yb_catalog_version table without breaking version continuity.
 */
Datum
yb_catalog_version(PG_FUNCTION_ARGS)
{
	PG_RETURN_UINT64(YbGetMasterCatalogVersion());
}

Datum
yb_is_local_table(PG_FUNCTION_ARGS)
{
	Oid			tableOid = PG_GETARG_OID(0);

	/* Fetch required info about the relation */
	Relation	relation = relation_open(tableOid, NoLock);
	Oid			tablespaceId = relation->rd_rel->reltablespace;
	bool		isTempTable = (relation->rd_rel->relpersistence ==
							   RELPERSISTENCE_TEMP);

	RelationClose(relation);

	/* Temp tables are local. */
	if (isTempTable)
	{
		PG_RETURN_BOOL(true);
	}
	YbGeolocationDistance distance = get_geolocation_distance(tablespaceId);

	PG_RETURN_BOOL(distance == REGION_LOCAL || distance == ZONE_LOCAL);
}

const char *
YBGetCurrentCloud()
{
	return YBCGetGFlags()->placement_cloud;
}

const char *
YBGetCurrentRegion()
{
	return YBCGetGFlags()->placement_region;
}

const char *
YBGetCurrentZone()
{
	return YBCGetGFlags()->placement_zone;
}

Datum
yb_server_region(PG_FUNCTION_ARGS)
{
	const char *current_region = YBGetCurrentRegion();

	if (current_region == NULL)
		PG_RETURN_NULL();

	return CStringGetTextDatum(current_region);
}

Datum
yb_server_cloud(PG_FUNCTION_ARGS)
{
	const char *current_cloud = YBGetCurrentCloud();

	if (current_cloud == NULL)
		PG_RETURN_NULL();

	return CStringGetTextDatum(current_cloud);
}

Datum
yb_server_zone(PG_FUNCTION_ARGS)
{
	const char *current_zone = YBGetCurrentZone();

	if (current_zone == NULL)
		PG_RETURN_NULL();

	return CStringGetTextDatum(current_zone);
}

static bytea *
bytesToBytea(const char *in, int len)
{
	bytea	   *out;

	out = (bytea *) palloc(len + VARHDRSZ);
	SET_VARSIZE(out, len + VARHDRSZ);
	memcpy(VARDATA(out), in, len);

	return out;
}

Datum
yb_local_tablets(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	TupleDesc	tupdesc;
	Tuplestorestate *tupstore;
	MemoryContext per_query_ctx;
	MemoryContext oldcontext;
	int			i;
	static int	ncols = 0;

#define YB_TABLET_INFO_COLS_V1 8
#define YB_TABLET_INFO_COLS_V2 9

	if (ncols < YB_TABLET_INFO_COLS_V2)
		ncols = YbGetNumberOfFunctionOutputColumns(F_YB_LOCAL_TABLETS);

	/* only superuser and yb_db_admin can query this function */
	if (!superuser() && !IsYbDbAdminUser(GetUserId()))
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 (errmsg("only superusers and yb_db_admin can query yb_local_tablets"))));

	/* check to see if caller supports us returning a tuplestore */
	if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("set-valued function called in context that cannot accept a set")));

	if (!(rsinfo->allowedModes & SFRM_Materialize))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("materialize mode required, but it is not " \
						"allowed in this context")));

	/*
	 * Switch context to construct returned data structures and store
	 * returned values from tserver.
	 */
	per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
	oldcontext = MemoryContextSwitchTo(per_query_ctx);

	/* Build a tuple descriptor */
	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		ereport(ERROR,
				(errmsg_internal("return type must be a row type")));

	tupstore = tuplestore_begin_heap(true, false, work_mem);
	rsinfo->returnMode = SFRM_Materialize;
	rsinfo->setResult = tupstore;
	rsinfo->setDesc = tupdesc;

	YbcPgLocalTabletsDescriptor *tablets = NULL;
	size_t		num_tablets = 0;

	HandleYBStatus(YBCLocalTablets(&tablets, &num_tablets));

	for (i = 0; i < num_tablets; ++i)
	{
		YbcPgLocalTabletsDescriptor *tablet = (YbcPgLocalTabletsDescriptor *) tablets + i;
		YbcPgTabletsDescriptor *tablet_descriptor = &tablet->tablet_descriptor;
		Datum		values[ncols];
		bool		nulls[ncols];
		bytea	   *partition_key_start;
		bytea	   *partition_key_end;

		memset(values, 0, sizeof(values));
		memset(nulls, 0, sizeof(nulls));

		values[0] = CStringGetTextDatum(tablet_descriptor->tablet_id);
		values[1] = CStringGetTextDatum(tablet_descriptor->table_id);
		values[2] = CStringGetTextDatum(tablet_descriptor->table_type);
		values[3] = CStringGetTextDatum(tablet_descriptor->namespace_name);
		values[4] = CStringGetTextDatum(tablet->pgschema_name);
		values[5] = CStringGetTextDatum(tablet_descriptor->table_name);

		if (tablet_descriptor->partition_key_start_len)
		{
			partition_key_start = bytesToBytea(tablet_descriptor->partition_key_start,
											   tablet_descriptor->partition_key_start_len);
			values[6] = PointerGetDatum(partition_key_start);
		}
		else
			nulls[6] = true;

		if (tablet_descriptor->partition_key_end_len)
		{
			partition_key_end = bytesToBytea(tablet_descriptor->partition_key_end,
											 tablet_descriptor->partition_key_end_len);
			values[7] = PointerGetDatum(partition_key_end);
		}
		else
			nulls[7] = true;

		if (ncols >= YB_TABLET_INFO_COLS_V2)
			values[8] = CStringGetTextDatum(tablet->tablet_data_state);

		tuplestore_putvalues(tupstore, tupdesc, values, nulls);
	}

#undef YB_TABLET_INFO_COLS_V1
#undef YB_TABLET_INFO_COLS_V2

	MemoryContextSwitchTo(oldcontext);

	return (Datum) 0;
}

static Datum
GetMetricsAsJsonbDatum(YbcMetricsInfo *metrics, size_t metricsCount)
{
	JsonbInState state = {0};
	JsonbValue	key;
	JsonbValue	value;

	pushJsonbValue(&state, WJB_BEGIN_OBJECT, NULL);
	for (int j = 0; j < metricsCount; j++)
	{
		key.type = jbvString;
		key.val.string.val = (char *) metrics[j].name;
		key.val.string.len = strlen(metrics[j].name);
		pushJsonbValue(&state, WJB_KEY, &key);

		value.type = jbvString;
		value.val.string.val = (char *) metrics[j].value;
		value.val.string.len = strlen(metrics[j].value);
		pushJsonbValue(&state, WJB_VALUE, &value);
	}
	pushJsonbValue(&state, WJB_END_OBJECT, NULL);
	Jsonb	   *jsonb = JsonbValueToJsonb(state.result);

	return JsonbPGetDatum(jsonb);
}

Datum
yb_servers_metrics(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	TupleDesc	tupdesc;
	Tuplestorestate *tupstore;
	MemoryContext per_query_ctx;
	MemoryContext oldcontext;
	int			i;
#define YB_SERVERS_METRICS_COLS 4

	/* only superuser and yb_db_admin can query this function */
	if (!superuser() && !IsYbDbAdminUser(GetUserId()))
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 (errmsg("only superusers and yb_db_admin can query yb_servers_metrics"))));

	/* check to see if caller supports us returning a tuplestore */
	if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("set-valued function called in context that cannot accept a set")));

	if (!(rsinfo->allowedModes & SFRM_Materialize))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("materialize mode required, but it is not " \
						"allowed in this context")));

	/*
	 * Switch context to construct returned data structures and store
	 * returned values from tserver.
	 */
	per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
	oldcontext = MemoryContextSwitchTo(per_query_ctx);

	/* Build a tuple descriptor */
	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		ereport(ERROR,
				(errmsg_internal("return type must be a row type")));

	tupstore = tuplestore_begin_heap(true, false, work_mem);
	rsinfo->returnMode = SFRM_Materialize;
	rsinfo->setResult = tupstore;
	rsinfo->setDesc = tupdesc;

	YbcPgServerMetricsInfo *servers_metrics_info = NULL;
	size_t		num_servers = 0;

	HandleYBStatus(YBCServersMetrics(&servers_metrics_info, &num_servers));

	for (i = 0; i < num_servers; ++i)
	{
		YbcPgServerMetricsInfo *metricsInfo = (YbcPgServerMetricsInfo *) servers_metrics_info + i;
		Datum		values[YB_SERVERS_METRICS_COLS];
		bool		nulls[YB_SERVERS_METRICS_COLS];

		memset(values, 0, sizeof(values));
		memset(nulls, 0, sizeof(nulls));

		values[0] = CStringGetTextDatum(metricsInfo->uuid);
		values[1] = GetMetricsAsJsonbDatum(metricsInfo->metrics, metricsInfo->metrics_count);
		values[2] = CStringGetTextDatum(metricsInfo->status);
		values[3] = CStringGetTextDatum(metricsInfo->error);

		tuplestore_putvalues(tupstore, tupdesc, values, nulls);
	}

#undef YB_SERVERS_METRICS_COLS

	MemoryContextSwitchTo(oldcontext);

	return (Datum) 0;
}

/*---------------------------------------------------------------------------*/
/* Deterministic DETAIL order                                                */
/*---------------------------------------------------------------------------*/

static int
yb_detail_sort_comparator(const void *a, const void *b)
{
	return strcmp(*(const char **) a, *(const char **) b);
}

typedef struct
{
	char	  **lines;
	int			length;
} YbDetailSorter;

void
detail_sorter_from_list(YbDetailSorter *v, List *litems, int capacity)
{
	v->lines = (char **) palloc(sizeof(char *) * capacity);
	v->length = 0;
	ListCell   *lc;

	foreach(lc, litems)
	{
		if (v->length < capacity)
		{
			v->lines[v->length++] = (char *) lfirst(lc);
		}
	}
}

char	  **
detail_sorter_lines_sorted(YbDetailSorter *v)
{
	qsort(v->lines, v->length,
		  sizeof(const char *), yb_detail_sort_comparator);
	return v->lines;
}

void
detail_sorter_free(YbDetailSorter *v)
{
	pfree(v->lines);
}

char *
YBDetailSorted(char *input)
{
	if (input == NULL)
		return input;

	/*
	 * this delimiter is hard coded in backend/catalog/pg_shdepend.c, inside of
	 * the storeObjectDescription function:
	 */
	char		delimiter[2] = "\n";

	/* init stringinfo used for concatenation of the output: */
	StringInfoData s;

	initStringInfo(&s);

	/* this list stores the non-empty tokens, extra counter to know how many: */
	List	   *line_store = NIL;
	int			line_count = 0;

	char	   *token;

	token = strtok(input, delimiter);
	while (token != NULL)
	{
		if (strcmp(token, "") != 0)
		{
			line_store = lappend(line_store, token);
			line_count++;
		}
		token = strtok(NULL, delimiter);
	}

	YbDetailSorter sorter;

	detail_sorter_from_list(&sorter, line_store, line_count);

	if (line_count == 0)
	{
		/* put the original input in: */
		appendStringInfoString(&s, input);
	}
	else
	{
		char	  **sortedLines = detail_sorter_lines_sorted(&sorter);

		for (int i = 0; i < line_count; i++)
		{
			if (sortedLines[i] != NULL)
			{
				if (i > 0)
					appendStringInfoString(&s, delimiter);
				appendStringInfoString(&s, sortedLines[i]);
			}
		}
	}

	detail_sorter_free(&sorter);
	list_free(line_store);

	return s.data;
}

/*
 * This function is adapted from code in varlena.c.
 */
static const char *
YBComputeNonCSortKey(Oid collation_id, const char *value, int64_t bytes)
{
	/*
	 * We expect collation_id is a valid non-C collation.
	 */
	pg_locale_t locale = pg_newlocale_from_collation(collation_id);

	Assert(locale);
	Assert(!locale->collate_is_c);

	Size		bsize = -1;
	Size		rsize = -1;
	char	   *buf = NULL;

	/*
	 * Call pg_strnxfrm to get the required buffer size.
	 */
	bsize = pg_strnxfrm(NULL, 0, value, bytes, locale);
	buf = palloc(bsize + 1);

	rsize = pg_strnxfrm(buf, bsize + 1, value, bytes, locale);

	if (rsize > bsize)
		elog(ERROR, "pg_strnxfrm() returned unexpected result");

	Assert((ptrdiff_t) bsize >= 0);
	Assert(buf[rsize] == '\0');
	return buf;
}

void
YBGetCollationInfo(Oid collation_id,
				   const YbcPgTypeEntity *type_entity,
				   Datum datum,
				   bool is_null,
				   YbcPgCollationInfo *collation_info)
{
	if (!type_entity)
	{
		Assert(collation_id == InvalidOid);
		collation_info->collate_is_valid_non_c = false;
		collation_info->sortkey = NULL;
		return;
	}

	if (type_entity->yb_type != YB_YQL_DATA_TYPE_STRING)
	{
		/*
		 * A character array type is processed as YB_YQL_DATA_TYPE_BINARY but it
		 * can have a collation. For example:
		 *   CREATE TABLE t (id text[] COLLATE "en_US.utf8");
		 *
		 * GIN indexes have null categories, so ybgin indexes pass the category
		 * number down using GIN_NULL type. Even if the column is collatable,
		 * nulls should be unaffected by collation.
		 *
		 * pg_trgm GIN indexes have key type int32 but also valid collation for
		 * regex purposes on the indexed type text. Add an exception here for
		 * int32. Since this relaxes the assert for other situations involving
		 * int32, a proper fix should be done in the future.
		 */
		Assert(collation_id == InvalidOid ||
			   type_entity->yb_type == YB_YQL_DATA_TYPE_BINARY ||
			   type_entity->yb_type == YB_YQL_DATA_TYPE_GIN_NULL ||
			   type_entity->yb_type == YB_YQL_DATA_TYPE_INT32);
		collation_info->collate_is_valid_non_c = false;
		collation_info->sortkey = NULL;
		return;
	}
	switch (type_entity->type_oid)
	{
		case NAMEOID:
		case TEXTOID:
		case BPCHAROID:
		case VARCHAROID:
			if (collation_id == InvalidOid)
			{
				/*
				 * In postgres, an index can include columns. Included columns
				 * have no collation. Included character column value will be
				 * stored as C collation. It can only be stored and retrieved
				 * as a value in DocDB. Any comparison must be done by the
				 * postgres layer.
				 */
				collation_id = C_COLLATION_OID;
			}
			break;
		case CSTRINGOID:
			Assert(collation_id == C_COLLATION_OID);
			break;
		default:
			/* Not supported text type. */
			Assert(false);
	}
	collation_info->collate_is_valid_non_c = YBIsCollationValidNonC(collation_id);
	if (!is_null && collation_info->collate_is_valid_non_c)
	{
		char	   *value;
		int64_t		bytes = type_entity->datum_fixed_size;

		type_entity->datum_to_yb(datum, &value, &bytes);
		/*
		 * Collation sort keys are compared using strcmp so they are null
		 * terminated and cannot have embedded \0 byte.
		 */
		collation_info->sortkey = YBComputeNonCSortKey(collation_id, value, bytes);
	}
	else
	{
		collation_info->sortkey = NULL;
	}
}

static bool
YBNeedCollationEncoding(const YbcPgColumnInfo *column_info)
{
	/* We only need collation encoding for range keys. */
	return (column_info->is_key && !column_info->is_hash);
}

void
YBSetupAttrCollationInfo(YbcPgAttrValueDescriptor *attr, const YbcPgColumnInfo *column_info)
{
	if (attr->collation_id != InvalidOid && !YBNeedCollationEncoding(column_info))
	{
		attr->collation_id = InvalidOid;
	}
	YBGetCollationInfo(attr->collation_id, attr->type_entity, attr->datum,
					   attr->is_null, &attr->collation_info);
}

bool
YBIsCollationValidNonC(Oid collation_id)
{
	/*
	 * Before Postgres has properly setup the default collation as the database
	 * connection during connection time, we can only be doing catalog table
	 * accesses and PG15 has made collation aware columns to have explicit C
	 * collation.
	 */
	Assert(yb_default_collation_resolved ||
		   !OidIsValid(collation_id) ||
		   collation_id == C_COLLATION_OID);

	bool		is_valid_non_c = (YBIsCollationEnabled() &&
								  OidIsValid(collation_id) &&
								  !pg_newlocale_from_collation(collation_id)->collate_is_c);
	return is_valid_non_c;
}

bool
YBRequiresCacheToCheckLocale(Oid collation)
{
	/*
	 * pg_newlocale_from_collation has fast-paths for C_COLLATION_OID and
	 * DEFAULT_COLLATION_OID, and in DocDB also for YB_POSIX_COLLATION_OID, but
	 * for any other valid collation OID, it checks the catalog cache. In
	 * DocDB, we cannot use the catalog cache - so we should not push down
	 * collations where DocDB would need to access the cache to get
	 * information about the locale.
	 */
	return OidIsValid(collation) && collation != DEFAULT_COLLATION_OID
		&& collation != C_COLLATION_OID
		&& collation != YB_POSIX_COLLATION_OID;
}

bool
YBIsDbLocaleDefault()
{
	/*
	 * YB's initdb sets the default locale to UTF-8 for LC_CTYPE and C for
	 * LC_COLLATE. If a database changes its locale to a non-UTF-8 locale, then
	 * DocDB may have different semantics and return different results.
	 * (See CheckMyDatabase in postinit.c and setlocales in initdb.c)
	 *
	 * DocDB evaluates ctype-dependent functions with a libc UTF-8 ctype (see
	 * YbgInitDefaultLocale), so also require the libc provider. A database
	 * using the builtin provider can have C collate and a non-C ctype too,
	 * but its case mapping differs from libc.
	 */
	pg_locale_t locale = pg_database_locale();
	HeapTuple	tup;
	char		datlocprovider;

	Assert(locale != NULL);
	if (!(locale->collate_is_c && !locale->ctype_is_c &&
		  GetDatabaseEncoding() == PG_UTF8))
		return false;

	tup = SearchSysCache1(DATABASEOID, ObjectIdGetDatum(MyDatabaseId));
	if (!HeapTupleIsValid(tup))
		elog(ERROR, "cache lookup failed for database %u", MyDatabaseId);
	datlocprovider = ((Form_pg_database) GETSTRUCT(tup))->datlocprovider;
	ReleaseSysCache(tup);

	return datlocprovider == COLLPROVIDER_LIBC;
}

Oid
YBEncodingCollation(YbcPgStatement handle, int attr_num, Oid attcollation)
{
	if (attcollation == InvalidOid)
		return InvalidOid;
	YbcPgColumnInfo column_info = {0};

	HandleYBStatus(YBCPgDmlGetColumnInfo(handle, attr_num, &column_info));
	return YBNeedCollationEncoding(&column_info) ? attcollation : InvalidOid;
}

bool
IsYbExtensionUser(Oid member)
{
	return IsYugaByteEnabled() && has_privs_of_role(member, DEFAULT_ROLE_YB_EXTENSION);
}

bool
IsYbFdwUser(Oid member)
{
	return IsYugaByteEnabled() && has_privs_of_role(member, DEFAULT_ROLE_YB_FDW);
}

Oid
YbGetRelfileNodeId(Relation relation)
{
	if (relation->rd_rel->relfilenode != InvalidOid)
	{
		return relation->rd_rel->relfilenode;
	}
	return RelationGetRelid(relation);
}

Oid
YbGetRelfileNodeIdFromRelId(Oid relationId)
{
	Relation	rel = RelationIdGetRelation(relationId);
	Oid			relfileNodeId = YbGetRelfileNodeId(rel);

	RelationClose(rel);
	return relfileNodeId;
}

bool
IsYbDbAdminUser(Oid member)
{
	return IsYugaByteEnabled() && has_privs_of_role(member, DEFAULT_ROLE_YB_DB_ADMIN);
}

bool
IsYbDbAdminUserNosuper(Oid member)
{
	return IsYugaByteEnabled() && is_member_of_role_nosuper(member, DEFAULT_ROLE_YB_DB_ADMIN);
}

void
YbCheckUnsupportedSystemColumns(int attnum, const char *colname, RangeTblEntry *rte)
{
	if (rte->relkind == RELKIND_FOREIGN_TABLE)
		return;
	switch (attnum)
	{
		case SelfItemPointerAttributeNumber:
		case MinTransactionIdAttributeNumber:
		case MinCommandIdAttributeNumber:
		case MaxTransactionIdAttributeNumber:
		case MaxCommandIdAttributeNumber:
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("system column \"%s\" is not supported yet", colname)));
		default:
			break;
	}
}

void
YbRegisterSysTableForPrefetching(int sys_table_id)
{
	/*
	 * sys_only_filter_attr stores attr which will be used to filter table rows
	 * related to system cache entries. In case particular table must always
	 * load all the rows or system cache filtering is disabled the
	 * sys_only_filter_attr must be set to InvalidAttrNumber.
	 */
	int			sys_only_filter_attr = InvalidAttrNumber;
	int			db_id = MyDatabaseId;
	int			mandatory_index_id = InvalidOid;
	int			index_id = InvalidOid;
	bool		fetch_ybctid = true;

	switch (sys_table_id)
	{
			/* TemplateDb tables */
		case AuthMemRelationId: /* pg_auth_members */
			db_id = Template1DbOid;
			mandatory_index_id = AuthMemMemRoleIndexId;
			sys_only_filter_attr = InvalidAttrNumber;
			break;
		case AuthIdRelationId:	/* pg_authid */
			db_id = Template1DbOid;
			/*
			 * Mandatory: a conn mgr auth passthrough control backend looks up
			 * roles by name while prefetching is active, and with its relcache
			 * built, an AUTHNAME catcache miss (e.g. a dropped role) is an
			 * index-ordered scan of pg_authid_rolname_index.
			 */
			mandatory_index_id = AuthIdRolnameIndexId;
			sys_only_filter_attr = InvalidAttrNumber;
			break;
		case DatabaseRelationId:	/* pg_database */
			db_id = Template1DbOid;
			mandatory_index_id = DatabaseNameIndexId;
			sys_only_filter_attr = InvalidAttrNumber;
			break;

		case YBCatalogVersionRelationId:	/* pg_yb_catalog_version */
		case YBLogicalClientVersionRelationId:	/* pg_yb_logical_client_version */
			fetch_ybctid = false;
			yb_switch_fallthrough();

		case DbRoleSettingRelationId:	/* pg_db_role_setting */
			yb_switch_fallthrough();
		case TableSpaceRelationId:	/* pg_tablespace */
			yb_switch_fallthrough();
		case YbProfileRelationId:	/* pg_yb_profile */
			yb_switch_fallthrough();
		case YbRoleProfileRelationId:	/* pg_yb_role_profile */
			db_id = Template1DbOid;
			sys_only_filter_attr = InvalidAttrNumber;
			break;

			/* MyDb tables */
		case AggregateRelationId:	/* pg_aggregate */
			sys_only_filter_attr = Anum_pg_aggregate_aggfnoid;
			break;
		case AccessMethodProcedureRelationId:	/* pg_amproc */
			mandatory_index_id = AccessMethodProcedureIndexId;
			sys_only_filter_attr = Anum_pg_amproc_oid;
			break;
		case AccessMethodRelationId:	/* pg_am */
			index_id = AmNameIndexId;
			sys_only_filter_attr = Anum_pg_am_oid;
			break;
		case AttrDefaultRelationId: /* pg_attrdef */
			index_id = AttrDefaultIndexId;
			sys_only_filter_attr = Anum_pg_attrdef_oid;
			break;
		case AttributeRelationId:	/* pg_attribute */
			index_id = AttributeRelidNameIndexId;
			sys_only_filter_attr = Anum_pg_attribute_attrelid;
			break;
		case CastRelationId:	/* pg_cast */
			mandatory_index_id = CastSourceTargetIndexId;
			sys_only_filter_attr = Anum_pg_cast_oid;
			break;
		case ConstraintRelationId:	/* pg_constraint */
			mandatory_index_id = ConstraintRelidTypidNameIndexId;
			sys_only_filter_attr = Anum_pg_constraint_oid;
			break;
		case EnumRelationId:	/* pg_enum */
			mandatory_index_id = EnumTypIdLabelIndexId;
			sys_only_filter_attr = Anum_pg_enum_oid;
			break;
		case IndexRelationId:	/* pg_index */
			index_id = IndexIndrelidIndexId;
			sys_only_filter_attr = Anum_pg_index_indexrelid;
			break;
		case InheritsRelationId:	/* pg_inherits */
			mandatory_index_id = InheritsParentIndexId;
			sys_only_filter_attr = Anum_pg_inherits_inhrelid;
			break;
		case NamespaceRelationId:	/* pg_namespace */
			mandatory_index_id = NamespaceNameIndexId;
			sys_only_filter_attr = Anum_pg_namespace_oid;
			break;
		case OperatorClassRelationId:	/* pg_opclass */
			index_id = OpclassAmNameNspIndexId;
			sys_only_filter_attr = Anum_pg_opclass_oid;
			break;
		case OperatorRelationId:	/* pg_operator */
			mandatory_index_id = OperatorNameNspIndexId;
			sys_only_filter_attr = Anum_pg_operator_oid;
			break;
		case PolicyRelationId:	/* pg_policy */
			mandatory_index_id = PolicyPolrelidPolnameIndexId;
			sys_only_filter_attr = Anum_pg_policy_oid;
			break;
		case ProcedureRelationId:	/* pg_proc */
			mandatory_index_id = ProcedureNameArgsNspIndexId;
			sys_only_filter_attr = Anum_pg_proc_oid;
			break;
		case RelationRelationId:	/* pg_class */
			index_id = ClassNameNspIndexId;
			sys_only_filter_attr = Anum_pg_class_oid;
			break;
		case CollationRelationId:	/* pg_collation */
			index_id = CollationNameEncNspIndexId;
			break;
		case RangeRelationId:	/* pg_range */
			sys_only_filter_attr = Anum_pg_range_rngtypid;
			break;
		case RewriteRelationId: /* pg_rewrite */
			mandatory_index_id = RewriteRelRulenameIndexId;
			sys_only_filter_attr = Anum_pg_rewrite_oid;
			break;
		case StatisticRelationId:	/* pg_statistic */
			sys_only_filter_attr = Anum_pg_statistic_starelid;
			break;
		case StatisticExtRelationId:	/* pg_statistic_ext */
			mandatory_index_id = StatisticExtNameIndexId;
			sys_only_filter_attr = Anum_pg_statistic_ext_oid;
			break;
		case StatisticExtDataRelationId:	/* pg_statistic_ext_data */
			sys_only_filter_attr = Anum_pg_statistic_ext_data_stxoid;
			break;
		case TriggerRelationId: /* pg_trigger */
			/*
			 * pg_trigger needs an index scan to answer relcache build queries
			 * if ysql_use_optimized_relcache_update is false, see #34172.
			 */
			if (*YBCGetGFlags()->ysql_use_optimized_relcache_update)
				index_id = TriggerRelidNameIndexId;
			else
				mandatory_index_id = TriggerRelidNameIndexId;
			sys_only_filter_attr = Anum_pg_trigger_oid;
			break;
		case TypeRelationId:	/* pg_type */
			index_id = TypeNameNspIndexId;
			sys_only_filter_attr = Anum_pg_type_oid;
			break;
		case AccessMethodOperatorRelationId:	/* pg_amop */
			mandatory_index_id = AccessMethodOperatorIndexId;
			sys_only_filter_attr = Anum_pg_amop_oid;
			break;
		case PartitionedRelationId: /* pg_partitioned_table */
			sys_only_filter_attr = Anum_pg_partitioned_table_partrelid;
			break;

		default:
			{
				ereport(FATAL,
						(errcode(ERRCODE_INTERNAL_ERROR),
						 errmsg("sys table '%d' is not yet intended for preloading",
								sys_table_id)));

			}
	}

	if (!YbUseMinimalCatalogCachesPreload())
		sys_only_filter_attr = InvalidAttrNumber;

	Assert(mandatory_index_id == InvalidOid || index_id == InvalidOid);
	if (*YBCGetGFlags()->ysql_catalog_prefetch_minimize_index_scans)
		index_id = InvalidOid;
	const int actual_index_id = mandatory_index_id == InvalidOid ? index_id : mandatory_index_id;
	YBCRegisterSysTableForPrefetching(db_id, sys_table_id, actual_index_id,
									  sys_only_filter_attr, fetch_ybctid);
}

void
YbTryRegisterCatalogVersionTableForPrefetching()
{
	if (YbGetCatalogVersionType() == CATALOG_VERSION_CATALOG_TABLE)
		YbRegisterSysTableForPrefetching(YBCatalogVersionRelationId);
}

void
YbTryRegisterLogicalClientVersionTableForPrefetching()
{
	/* Only check existence as checking LCV type may require an RPC to the master. */
	if (YbLogicalClientVersionTableExists())
		YbRegisterSysTableForPrefetching(YBLogicalClientVersionRelationId);
}

static bool
YBCIsRegionLocal(Relation rel)
{
	double		cost = 0.0;

	return (IsNormalProcessingMode() &&
			!IsSystemRelation(rel) &&
			get_yb_tablespace_cost(rel->rd_rel->reltablespace, &cost) &&
			cost <= yb_interzone_cost);
}

bool
check_yb_xcluster_consistency_level(char **newval, void **extra, GucSource source)
{
	int			newConsistency = XCLUSTER_CONSISTENCY_TABLET;

	if (strcmp(*newval, "tablet") == 0)
		newConsistency = XCLUSTER_CONSISTENCY_TABLET;
	else if (strcmp(*newval, "database") == 0)
		newConsistency = XCLUSTER_CONSISTENCY_DATABASE;
	else
		return false;

	*extra = guc_malloc(LOG, sizeof(int));
	if (!*extra)
		return false;
	*((int *) *extra) = newConsistency;

	return true;
}

void
assign_yb_xcluster_consistency_level(const char *newval, void *extra)
{
	yb_xcluster_consistency_level = *((int *) extra);
}

bool
parse_yb_read_time(const char *value, unsigned long long *result, bool *is_ht_unit)
{
	unsigned long long val;
	char	   *endptr;

	if (is_ht_unit)
	{
		*is_ht_unit = false;
	}

	/* To suppress compiler warnings, always set output params */
	if (result)
		*result = 0;

	errno = 0;
	val = strtoull(value, &endptr, 0);

	if (endptr == value || errno == ERANGE)
		return false;

	/* allow whitespace between integer and unit */
	while (isspace((unsigned char) *endptr))
		endptr++;

	/* Handle possible unit */
	if (*endptr != '\0')
	{
		char		unit[2 + 1];
		int			unitlen;
		bool		converted = false;

		unitlen = 0;
		while (*endptr != '\0' && !isspace((unsigned char) *endptr) &&
			   unitlen < 2)
			unit[unitlen++] = *(endptr++);
		unit[unitlen] = '\0';
		/* allow whitespace after unit */
		while (isspace((unsigned char) *endptr))
			endptr++;

		if (*endptr == '\0')
			converted = (strcmp(unit, "ht") == 0);
		if (!converted)
			return false;
		else if (is_ht_unit)
			*is_ht_unit = true;
	}

	if (result)
		*result = val;
	return true;
}

/*
 * Whether the local catalog version can be reset right now.  Inside a
 * transaction block it does not get refreshed (see check_yb_read_time).
 */
static bool
YbCanResetCatalogVersion(void)
{
	return (yb_disable_catalog_version_check ||
			am_walsender ||
			!IsTransactionBlock());
}

#define YB_READ_TIME_FIXED_IN_TXN_ERRMSG \
	"yb_read_time cannot be changed inside a transaction block that started " \
	"with it set"

/*
 * A transaction that started with yb_read_time set took no object locks
 * (YbSetObjectLockingForCurrTxn); the rest of it must not run as of now
 * without them.
 */
static bool
YbCanChangeYbReadTimeInTxn(unsigned long long value_ull, bool is_ht_unit)
{
	return !(YbIsHistoricalCatalogRead() && IsTransactionBlock() &&
			 (value_ull != yb_read_time || is_ht_unit != yb_is_read_time_ht));
}

/*
 * guc.c restores a GUC's reset value without calling its check hook (RESET,
 * SET ... TO DEFAULT, set_config() with a NULL value, RESET ALL), so those
 * paths call this for yb_read_time instead.
 */
bool
YbCanResetYbReadTime(const char *reset_val, int elevel)
{
	unsigned long long value_ull;
	bool		is_ht_unit;

	if (reset_val == NULL ||
		!parse_yb_read_time(reset_val, &value_ull, &is_ht_unit) ||
		YbCanChangeYbReadTimeInTxn(value_ull, is_ht_unit))
		return true;

	ereport(elevel,
			(errcode(ERRCODE_ACTIVE_SQL_TRANSACTION),
			 errmsg(YB_READ_TIME_FIXED_IN_TXN_ERRMSG)));
	return false;
}

bool
check_yb_read_time(char **newval, void **extra, GucSource source)
{
	/* Just accept the value when restoring state in a parallel worker */
	if (InitializingParallelWorker)
		return true;

	/*
	 * Disallow setting yb_read_time as a persistent default via
	 * ALTER DATABASE SET, ALTER ROLE SET, or CREATE FUNCTION SET.
	 * This GUC is inherently a per-session setting; persisting it at the
	 * database or role level causes MISMATCHED_SCHEMA errors for all
	 * subsequent connections.
	 */
	if (source == PGC_S_TEST)
	{
		GUC_check_errmsg("yb_read_time can only be set at the session "
						 "level using SET, not as a persistent default "
						 "via ALTER DATABASE, ALTER ROLE, or "
						 "CREATE FUNCTION");
		return false;
	}

	/*
	 * Disallow setting yb_read_time inside an explicit transaction block.
	 * Setting it resets the backend's local catalog version, which is not
	 * refreshed while a transaction is already open, and can surface as a
	 * confusing "Catalog Version Mismatch" error on a subsequent statement.
	 * yb_read_time is meant to be set at the session level, before any
	 * transaction is started.
	 *
	 * Carve-outs:
	 *  - yb_disable_catalog_version_check: the caller has explicitly opted out
	 *    of the catalog version check (e.g. xCluster, non-superuser CDC
	 *    connector), so resetting the local catalog version is
	 *    harmless.
	 *  - walsender: logical replication snapshot consumers legitimately use
	 *    SET LOCAL yb_read_time inside the snapshot transaction, and their
	 *    reads do not send a catalog version anyway.
	 */
	if (!YbCanResetCatalogVersion())
	{
		GUC_check_errcode(ERRCODE_ACTIVE_SQL_TRANSACTION);
		GUC_check_errmsg("yb_read_time cannot be set inside a transaction block");
		GUC_check_errdetail("Set yb_read_time at the session level, outside an "
							"explicit transaction block (BEGIN/COMMIT), or set "
							"yb_disable_catalog_version_check first.");
		return false;
	}

	/* Read time should be convertable to unsigned long long */
	unsigned long long read_time_ull;
	unsigned long long value_ull;
	bool		is_ht_unit;

	if (!parse_yb_read_time(*newval, &value_ull, &is_ht_unit))
	{
		return false;
	}

	if (!YbCanChangeYbReadTimeInTxn(value_ull, is_ht_unit))
	{
		GUC_check_errcode(ERRCODE_ACTIVE_SQL_TRANSACTION);
		GUC_check_errmsg(YB_READ_TIME_FIXED_IN_TXN_ERRMSG);
		return false;
	}

	if (is_ht_unit)
	{
		/*
		 * Right shift by 12 bits to get physical time in micros from HybridTime
		 * See src/yb/common/hybrid_time.h (GetPhysicalValueMicros)
		 */
		read_time_ull = value_ull >> 12;
	}
	else
	{
		read_time_ull = value_ull;
		char		read_time_string[23];

		sprintf(read_time_string, "%llu", read_time_ull);
		if (strcmp(*newval, read_time_string))
		{
			GUC_check_errdetail("Accepted value is Unix timestamp in microseconds."
								" i.e. 1694673026673528");
			return false;
		}
	}

	/* Read time should not be set to a timestamp in the future */
	struct timeval now_tv;

	gettimeofday(&now_tv, NULL);
	unsigned long long now_micro_sec = ((unsigned long long) now_tv.tv_sec * USECS_PER_SEC) + now_tv.tv_usec;

	if (read_time_ull > now_micro_sec)
	{
		GUC_check_errdetail("Provided timestamp is in the future.");
		return false;
	}

	if (value_ull != 0 && YbHasActiveOrPendingListen())
	{
		GUC_check_errmsg("yb_read_time cannot be set while LISTEN is active");
		return false;
	}
	return true;
}

/*
 * Origination time, in Unix microseconds, stamped on the DocDB writes and
 * commits this backend issues, so that StopPersisting/StartPersisting can
 * block work by when it originated.  It must precede every write of the
 * transaction (so writes cannot predate the stamp) and precede the shared
 * catalog version check that the transaction's catalog cache rests on.
 * Hence it is refreshed only at backend start, in the PostgresMain preamble
 * for messages received outside a transaction (before
 * YBCheckSharedCatalogCacheVersion), and before exit cleanup; parallel
 * workers take their leader's value.  It is handed to pggate once per
 * transaction, at transaction start.
 */
uint64_t	yb_origination_time = 0;

/* Value of yb_origination_time_override; 0 means unset. */
static uint64_t yb_origination_time_override = 0;

void
YbRefreshOriginationTime(void)
{
	if (yb_origination_time_override != 0)
		yb_origination_time = yb_origination_time_override;
	else
		yb_origination_time = GetCurrentTimestamp() +
			((POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE) *
			 SECS_PER_DAY * USECS_PER_SEC);
}

bool
yb_check_origination_time_override(char **newval, void **extra,
								   GucSource source)
{
	unsigned long long value;
	char	   *endptr;
	uint64_t   *myextra;

	errno = 0;
	value = strtoull(*newval, &endptr, 10);
	if (endptr == *newval || *endptr != '\0' || errno == ERANGE ||
		**newval == '-')
	{
		GUC_check_errdetail("Accepted value is a Unix timestamp in "
							"microseconds, e.g., 1694673026673528, or 0 "
							"for none.");
		return false;
	}

	myextra = (uint64_t *) guc_malloc(LOG, sizeof(uint64_t));
	if (!myextra)
		return false;
	*myextra = value;
	*extra = myextra;
	return true;
}

void
yb_assign_origination_time_override(const char *newval, void *extra)
{
	yb_origination_time_override = *((uint64_t *) extra);
}

/*
 * Non-NULL while the system catalog cannot be read as of yb_read_time because
 * that time is older than the sys catalog's history cutoff; holds the
 * "Snapshot too old" message of the failed read (in TopMemoryContext, as it
 * must survive the error recovery of every rejected statement).
 *
 * Setting yb_read_time resets the local catalog version, so the check before
 * the next message (YBCheckSharedCatalogCacheVersion) runs a full catalog
 * cache refresh as of that time, and the refresh sets the local version only
 * once it has succeeded.  When it fails with "Snapshot too old" because the
 * time is older than the sys catalog's history cutoff, the version stays
 * reset, and the check before every later message runs the same refresh and
 * fails the same way before the statement is even parsed, RESET yb_read_time
 * included: the session is stuck.  History only moves forward, so running
 * the refresh again cannot help.  Instead, while in this state:
 *  - the yb_read_time global is forced to 0 while the GUC keeps the requested
 *    value, so the refresh and the statements which get the user out of it
 *    (SET/RESET yb_read_time, whose PGC_SUSET check calls superuser()) read
 *    the catalog at the current time; SHOW still reports the requested time
 *    and assign_yb_read_time still sees a change when the user sets the same
 *    time again.  The global is also what pggate, the nextval/setval and
 *    LISTEN checks and the relcache response-cache check consult, but none
 *    of them can run here: every statement that could reach them is rejected.
 *  - every other message that would look at the catalog (a simple query,
 *    Parse, Bind, Describe of a statement, a fastpath call) is rejected by
 *    YbCheckReadTimeTooOld() first, since it would otherwise see current
 *    data while yb_read_time says otherwise.  This mirrors the
 *    aborted-transaction check done at the same points.
 * assign_yb_read_time() leaves the state.
 */
static char *yb_read_time_too_old_detail = NULL;

void
assign_yb_read_time(const char *newval, void *extra)
{
	unsigned long long value_ull;
	bool		is_ht_unit;

	elog(DEBUG1, "Setting yb_read_time to %s", newval);
	parse_yb_read_time(newval, &value_ull, &is_ht_unit);

	/*
	 * Don't refresh the sys caches in case the read time value didn't change.
	 */
	bool		needs_syscaches_refresh = (yb_read_time != value_ull);

	yb_read_time = value_ull;
	yb_is_read_time_ht = is_ht_unit;

	if (yb_read_time_too_old_detail)
	{
		pfree(yb_read_time_too_old_detail);
		yb_read_time_too_old_detail = NULL;
	}

	/* Clear and reload system catalog caches, including all callbacks. */
	if (needs_syscaches_refresh)
		YbResetCatalogCacheVersion();

	/* Skip logging the warning for internal calls. */
	if (yb_read_time && !yb_disable_catalog_version_check && !am_walsender)
	{
		ereport(NOTICE,
				(errmsg("yb_read_time should only be set for read-only queries. "
						"Write-DML or DDL queries are not allowed when yb_read_time is "
						"set.")));
	}
}

bool
check_yb_read_time_skip_catalog(bool *newval, void **extra, GucSource source)
{
	/*
	 * Changing this while yb_read_time is set resets the local catalog
	 * version, which check_yb_read_time does not allow inside a transaction
	 * block either.
	 */
	if (yb_read_time != 0 &&
		*newval != yb_read_time_skip_catalog &&
		!YbCanResetCatalogVersion())
	{
		GUC_check_errcode(ERRCODE_ACTIVE_SQL_TRANSACTION);
		GUC_check_errmsg("yb_read_time_skip_catalog cannot be changed inside a "
						 "transaction block while yb_read_time is set");
		return false;
	}
	return true;
}

void
assign_yb_read_time_skip_catalog(bool newval, void *extra)
{
	/* Whatever catalog we have cached was read as of some other time. */
	if (yb_read_time != 0 && newval != yb_read_time_skip_catalog)
		YbResetCatalogCacheVersion();
}

/* SQLSTATE 72000, which DocDB returns for a "Snapshot too old" read */
#define YB_ERRCODE_SNAPSHOT_TOO_OLD MAKE_SQLSTATE('7','2','0','0','0')

static void
YbRaiseReadTimeTooOldError(void)
{
	ereport(ERROR,
			(errcode(YB_ERRCODE_SNAPSHOT_TOO_OLD),
			 errmsg("cannot read the system catalog as of yb_read_time %s",
					GetConfigOption("yb_read_time", false, false)),
			 errdetail("%s", yb_read_time_too_old_detail),
			 errhint("Set yb_read_time to 0 or to a more recent time. Until "
					 "then, only SET/RESET yb_read_time and SHOW are accepted.")));
}

/*
 * To be called from the PG_CATCH block around a catalog cache refresh between
 * statements, once the caller has switched out of ErrorContext.  Does not return
 * if the caught error is a "Snapshot too old" read as of a non-zero
 * yb_read_time (see yb_read_time_too_old_detail); otherwise leaves the error
 * state untouched for the caller to re-throw.
 */
void
YbHandleReadTimeSnapshotTooOld(void)
{
	ErrorData  *edata;

	/*
	 * The walsender pins its catalog reads through assign_yb_read_time()
	 * directly (YbSetVirtualWalCatalogSnapshot), so the GUC does not hold its
	 * time and nothing it runs later would clear the state; it re-pins on
	 * error instead.
	 */
	if (yb_read_time == 0 || am_walsender)
		return;

	edata = CopyErrorData();
	if (edata->sqlerrcode != YB_ERRCODE_SNAPSHOT_TOO_OLD)
	{
		FreeErrorData(edata);
		return;
	}
	FlushErrorState();

	if (yb_read_time_too_old_detail)
		pfree(yb_read_time_too_old_detail);
	yb_read_time_too_old_detail = MemoryContextStrdup(TopMemoryContext,
													  edata->message);
	FreeErrorData(edata);
	yb_read_time = 0;
	yb_is_read_time_ht = false;

	YbRaiseReadTimeTooOldError();
}

/*
 * The statements still accepted while yb_read_time_too_old_detail is set:
 * those that may change yb_read_time (RESET and RESET ALL do not when the
 * value came from the client's startup options, hence the hint's SET TO 0),
 * and SHOW, which does not touch the catalog.
 * NULL stands for a request that carries no statement at all (a fastpath
 * function call), which therefore cannot be one of them.
 */
static bool
YbIsReadTimeControlStmt(Node *parsetree)
{
	if (parsetree == NULL)
		return false;

	if (IsA(parsetree, VariableShowStmt))
		return true;

	if (IsA(parsetree, VariableSetStmt))
	{
		VariableSetStmt *stmt = (VariableSetStmt *) parsetree;

		switch (stmt->kind)
		{
			case VAR_SET_VALUE:
			case VAR_SET_DEFAULT:
			case VAR_RESET:
				return pg_strcasecmp(stmt->name, "yb_read_time") == 0;
			case VAR_RESET_ALL:
				return true;
			default:
				break;
		}
	}
	return false;
}

/*
 * Reject a raw parse tree that cannot run while the catalog is unreadable as
 * of yb_read_time.  Must run after raw parsing, which needs no catalog, and
 * before parse analysis, which does.
 */
void
YbCheckReadTimeTooOld(Node *parsetree)
{
	if (yb_read_time_too_old_detail && !YbIsReadTimeControlStmt(parsetree))
		YbRaiseReadTimeTooOldError();
}

void
yb_assign_max_replication_slots(int newval, void *extra)
{
	ereport(NOTICE,
			(errmsg("max_replication_slots should be controlled using the Gflag"
					" \"max_replication_slots\" on the YB-Master and YB-TServer"
					" processes"),
			 errdetail("In Yugabyte clusters, the replication slots are managed by"
					   " the YB-Master globally. Hence limits on the number of"
					   " replication slots should be controlled using Gflags and"
					   " not session-level GUC variables.")));
}

void
YBCheckServerAccessIsAllowed()
{
	if (*YBCGetGFlags()->ysql_disable_server_file_access)
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("server file access disabled"),
				 errdetail("tserver flag ysql_disable_server_file_access is "
						   "set to true.")));
}

static void
aggregateRpcMetrics(YbcPgExecStorageMetrics *instr_metrics,
					const YbcPgExecStorageMetrics *exec_stats_metrics)
{
	if (exec_stats_metrics->version == 0)
		return;

	instr_metrics->version += exec_stats_metrics->version;

	for (int i = 0; i < YB_STORAGE_GAUGE_COUNT; ++i)
		instr_metrics->gauges[i] += exec_stats_metrics->gauges[i];

	for (int i = 0; i < YB_STORAGE_COUNTER_COUNT; ++i)
		instr_metrics->counters[i] += exec_stats_metrics->counters[i];
	for (int i = 0; i < YB_STORAGE_EVENT_COUNT; ++i)
	{
		const YbcPgExecEventMetric *val = &exec_stats_metrics->events[i];
		YbcPgExecEventMetric *agg = &instr_metrics->events[i];

		agg->sum += val->sum;
		agg->count += val->count;
	}
}

static void
aggregateStats(YbInstrumentation *instr, const YbcPgExecStats *exec_stats)
{
	/* User Table stats */
	instr->tbl_reads.count += exec_stats->tables.reads;
	instr->tbl_reads.ops_count += exec_stats->tables.read_ops;
	instr->tbl_reads.rows_scanned += exec_stats->tables.rows_scanned;
	instr->tbl_reads.rows_received += exec_stats->tables.rows_received;
	instr->tbl_reads.wait_time += exec_stats->tables.read_wait;
	instr->tbl_writes += exec_stats->tables.writes;

	/* Secondary Index stats */
	instr->index_reads.count += exec_stats->indices.reads;
	instr->index_reads.ops_count += exec_stats->indices.read_ops;
	instr->index_reads.rows_scanned += exec_stats->indices.rows_scanned;
	instr->index_reads.rows_received += exec_stats->indices.rows_received;
	instr->index_reads.wait_time += exec_stats->indices.read_wait;
	instr->index_writes += exec_stats->indices.writes;

	/* System Catalog stats */
	instr->catalog_reads.count += exec_stats->catalog.reads;
	instr->catalog_reads.ops_count += exec_stats->catalog.read_ops;
	instr->catalog_reads.rows_scanned += exec_stats->catalog.rows_scanned;
	instr->catalog_reads.rows_received += exec_stats->catalog.rows_received;
	instr->catalog_reads.wait_time += exec_stats->catalog.read_wait;
	instr->catalog_writes += exec_stats->catalog.writes;

	/* Flush stats */
	instr->write_flushes.count += exec_stats->num_flushes;
	instr->write_flushes.wait_time += exec_stats->flush_wait;

	aggregateRpcMetrics(&instr->read_metrics, &exec_stats->read_metrics);
	aggregateRpcMetrics(&instr->write_metrics, &exec_stats->write_metrics);

	instr->rows_removed_by_recheck += exec_stats->rows_removed_by_recheck;
	instr->commit_wait += exec_stats->commit_wait;
}

static YbcPgExecReadWriteStats
getDiffReadWriteStats(const YbcPgExecReadWriteStats *current,
					  const YbcPgExecReadWriteStats *old)
{
	return (YbcPgExecReadWriteStats)
	{
		current->reads - old->reads,
			current->read_ops - old->read_ops,
			current->writes - old->writes,
			current->read_wait - old->read_wait,
			current->rows_scanned - old->rows_scanned,
			current->rows_received - old->rows_received
	};
}

static void
calculateStorageMetricsDiff(YbcPgExecStorageMetrics *result,
							const YbcPgExecStorageMetrics *current,
							const YbcPgExecStorageMetrics *old)
{
	if (old->version == current->version)
		return;

	result->version = current->version;

	for (int i = 0; i < YB_STORAGE_GAUGE_COUNT; ++i)
		result->gauges[i] =
			current->gauges[i] - old->gauges[i];

	for (int i = 0; i < YB_STORAGE_COUNTER_COUNT; ++i)
		result->counters[i] =
			current->counters[i] - old->counters[i];

	for (int i = 0; i < YB_STORAGE_EVENT_COUNT; ++i)
	{
		YbcPgExecEventMetric *result_metric = &result->events[i];
		const YbcPgExecEventMetric *current_metric = &current->events[i];
		const YbcPgExecEventMetric *old_metric = &old->events[i];

		result_metric->sum = current_metric->sum - old_metric->sum;
		result_metric->count = current_metric->count - old_metric->count;
	}
}

static void
calculateExecStatsDiff(const YbSessionStats *stats, YbcPgExecStats *result)
{
	const YbcPgExecStats *current = &stats->current_state.stats;
	const YbcPgExecStats *old = &stats->latest_snapshot;

	result->tables = getDiffReadWriteStats(&current->tables, &old->tables);
	result->indices = getDiffReadWriteStats(&current->indices, &old->indices);
	result->catalog = getDiffReadWriteStats(&current->catalog, &old->catalog);

	result->num_flushes = current->num_flushes - old->num_flushes;
	result->flush_wait = current->flush_wait - old->flush_wait;

	calculateStorageMetricsDiff(&result->read_metrics, &current->read_metrics, &old->read_metrics);
	calculateStorageMetricsDiff(&result->write_metrics, &current->write_metrics, &old->write_metrics);

	result->rows_removed_by_recheck = current->rows_removed_by_recheck - old->rows_removed_by_recheck;
	result->commit_wait = current->commit_wait - old->commit_wait;
}

static void
refreshExecStats(YbSessionStats *stats, bool include_catalog_stats)
{
	const YbcPgExecStats *current = &stats->current_state.stats;
	YbcPgExecStats *old = &stats->latest_snapshot;

	old->tables = current->tables;
	old->indices = current->indices;

	old->num_flushes = current->num_flushes;
	old->flush_wait = current->flush_wait;

	if (include_catalog_stats)
		old->catalog = current->catalog;

	if (yb_session_stats.current_state.metrics_capture)
	{
		memcpy(&old->read_metrics, &current->read_metrics, sizeof(old->read_metrics));
		memcpy(&old->write_metrics, &current->write_metrics, sizeof(old->write_metrics));
	}

	old->rows_removed_by_recheck = current->rows_removed_by_recheck;
	old->commit_wait = current->commit_wait;
}

void
YbUpdateSessionStats(YbInstrumentation *yb_instr)
{
	YbcPgExecStats exec_stats = {0};

	/* Find the diff between the current stats and the last stats snapshot */
	calculateExecStatsDiff(&yb_session_stats, &exec_stats);

	/*
	 * Refresh the snapshot to reflect the current state of query execution.
	 * This function is always invoked during the query execution phase.
	 */
	YbRefreshSessionStatsDuringExecution();

	/*
	 * Update the supplied instrumentation handle with the delta calculated
	 * above.
	 */
	aggregateStats(yb_instr, &exec_stats);
}

void
YbRefreshSessionStatsBeforeExecution()
{
	/*
	 * Catalog related stats must not be reset here because most
	 * catalog lookups for a given query happen between
	 * (AFTER_EXECUTOR_END(N-1) to BEFORE_EXECUTOR_START(N)] where 'N'
	 * is the currently executing query in the session that we are
	 * interested in collecting stats for. The catalog read related can be
	 * refreshed during/after query execution.
	 */
	refreshExecStats(&yb_session_stats, false);
}

void
YbRefreshSessionStatsDuringExecution()
{
	/*
	 * Updates the stats snapshot with all stats. Stats that are
	 * incremented async to the Postgres execution framework (for
	 * example: reads caused by triggers and flushes), need special
	 * handling. This is because Postgres invokes the end of execution
	 * context (EndPlan() and EndExecutor()) before we have a chance to
	 * account for the flushes and trigger reads. We get around this by
	 * maintaining a query level instrumentation object in
	 * executor/execdesc.h which is updated with the async stats right
	 * before the execution context is garbage collected.
	 */
	refreshExecStats(&yb_session_stats, true);
}

void
YbToggleSessionStatsTimer(bool timing_on)
{
	yb_session_stats.current_state.is_timing_required = timing_on;
}

bool
YbIsSessionStatsTimerEnabled()
{
	return yb_session_stats.current_state.is_timing_required;
}

void
YbToggleCommitStatsCollection(bool enable)
{
	yb_session_stats.current_state.is_commit_stats_required = enable;
}

bool
YbIsCommitStatsCollectionEnabled()
{
	return yb_session_stats.current_state.is_commit_stats_required;
}

void
YbRecordCommitLatency(uint64_t latency_us)
{
	yb_session_stats.current_state.stats.commit_wait += latency_us;
}

uint64_t
YbGetTableRowsScanned()
{
	return yb_session_stats.current_state.stats.tables.rows_scanned;
}

void
YbSetMetricsCaptureType(YbcPgMetricsCaptureType metrics_capture)
{
	yb_session_stats.current_state.metrics_capture = metrics_capture;
}

void
YbSetMetricsCaptureTypeIfUnset(YbcPgMetricsCaptureType metrics_capture)
{
	if (yb_session_stats.current_state.metrics_capture == YB_YQL_METRICS_CAPTURE_NONE)
		yb_session_stats.current_state.metrics_capture = metrics_capture;
}

void
YbSetCatalogCacheVersion(YbcPgStatement handle, uint64_t version)
{
	/*
	 * Skip setting catalog version which skips catalog version check at
	 * tserver. Used in time-traveling queries as they might read old data
	 * with old catalog version.
	 */
	if (yb_disable_catalog_version_check || yb_is_calling_internal_sql_for_ddl)
		return;
	HandleYBStatus(YBIsDBCatalogVersionMode()
				   ? YBCPgSetDBCatalogCacheVersion(handle, MyDatabaseId, version)
				   : YBCPgSetCatalogCacheVersion(handle, version));
}

static Oid
YbGetNonSystemTablespaceOid(Relation rel)
{
	if (rel->rd_rel->reltablespace < FirstNormalObjectId)
	{
		Assert(OidIsValid(rel->rd_id));
		Assert(rel->rd_rel->reltablespace == InvalidOid ||
			   rel->rd_rel->reltablespace == GLOBALTABLESPACE_OID);
		return InvalidOid;
	}
	return rel->rd_rel->reltablespace;
}

YbcPgTableLocalityInfo
YbBuildTableLocalityInfo(Relation rel)
{
	return (YbcPgTableLocalityInfo)
	{
		.is_region_local = YBCIsRegionLocal(rel), .tablespace_oid = YbGetNonSystemTablespaceOid(rel)
	};
}

YbcPgTableLocalityInfo
YbBuildSystemTableLocalityInfo(Oid sys_rel_oid)
{
	Assert(IsCatalogRelationOid(sys_rel_oid));
	return (YbcPgTableLocalityInfo){};
}

uint64_t
YbGetSharedCatalogVersion()
{
	uint64_t	version = 0;

	HandleYBStatus(YBIsDBCatalogVersionMode()
				   ? YBCGetSharedDBCatalogVersion(MyDatabaseId, &version)
				   : YBCGetSharedCatalogVersion(&version));
	return version;
}

LockWaitPolicy
YBGetDocDBWaitPolicy(LockWaitPolicy pg_wait_policy)
{
	LockWaitPolicy result = pg_wait_policy;

	if (!YBIsCurrentStmtDdl() && IsolationIsSerializable())
	{
		/*
		 * TODO(concurrency-control): We don't honour SKIP LOCKED/ NO WAIT yet in serializable
		 * isolation level.
		 *
		 * The !YBIsCurrentStmtDdl() check is to avoid the warning for DDLs because they try to
		 * acquire a row lock on the catalog version with LockWaitError for Fail-on-Conflict
		 * semantics.
		 */
		if (pg_wait_policy == LockWaitSkip || pg_wait_policy == LockWaitError)
			elog(WARNING,
				 "%s clause is not supported yet for SERIALIZABLE isolation "
				 "(GH issue #11761)",
				 pg_wait_policy == LockWaitSkip ? "SKIP LOCKED" : "NO WAIT");

		result = LockWaitBlock;
	}

	if (result == LockWaitBlock && !YBIsWaitQueueEnabled())
	{
		/*
		 * If wait-queues are not enabled, we default to the "Fail-on-Conflict" policy which is
		 * mapped to LockWaitError right now (see WaitPolicy proto for meaning of
		 * "Fail-on-Conflict" and the reason why LockWaitError is not mapped to no-wait
		 * semantics but to Fail-on-Conflict semantics).
		 */
		elog(DEBUG1, "Falling back to LockWaitError since wait-queues are not enabled");
		result = LockWaitError;
	}
	elog(DEBUG2, "docdb_wait_policy=%d pg_wait_policy=%d", result, pg_wait_policy);
	return result;
}

uint32_t
YbGetNumberOfDatabases()
{
	uint32_t	num_databases = 0;

	HandleYBStatus(YBCGetNumberOfDatabases(&num_databases));
	/*
	 * It is possible that at the beginning master has not passed back the
	 * contents of pg_yb_catalog_versions back to tserver yet so that tserver's
	 * ysql_db_catalog_version_map_ is still empty. In this case we get 0
	 * databases back.
	 */
	return num_databases;
}

static bool yb_is_batched_execution = false;

bool
YbIsBatchedExecution()
{
	return yb_is_batched_execution;
}

void
YbSetIsBatchedExecution(bool value)
{
	yb_is_batched_execution = value;
}

YbOptSplit *
YbGetSplitOptions(Relation rel)
{
	if (rel->yb_table_properties->is_colocated)
		return NULL;

	YbOptSplit *split_options = makeNode(YbOptSplit);

	/*
	 * The split type is NUM_TABLETS when the relation has hash key columns
	 * OR if the relation's range key is currently being dropped. Otherwise,
	 * the split type is SPLIT_POINTS.
	 */
	split_options->split_type =
		rel->yb_table_properties->num_hash_key_columns > 0 ||
		((rel->rd_rel->relkind == RELKIND_RELATION ||
		  rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE) &&
		 RelationGetPrimaryKeyIndex(rel, false) == InvalidOid) ? NUM_TABLETS :
		SPLIT_POINTS;
	split_options->num_tablets = rel->yb_table_properties->num_tablets;

	/*
	 * Copy split points for range keys with more than one tablet.
	 */
	if (split_options->split_type == SPLIT_POINTS
		&& rel->yb_table_properties->num_tablets > 1)
	{
		YbcPgTableDesc yb_desc = NULL;

		HandleYBStatus(YBCPgGetTableDesc(MyDatabaseId,
										 YbGetRelfileNodeId(rel), &yb_desc));
		getRangeSplitPointsList(RelationGetRelid(rel), yb_desc,
								rel->yb_table_properties,
								&split_options->split_points);
	}
	return split_options;
}

bool
YbIsColumnPartOfKey(Relation rel, const char *column_name)
{
	if (column_name)
	{
		Bitmapset  *pkey = YBGetTablePrimaryKeyBms(rel);
		HeapTuple	attTup = SearchSysCacheCopyAttName(RelationGetRelid(rel),
													   column_name);

		if (HeapTupleIsValid(attTup))
		{
			Form_pg_attribute attform = (Form_pg_attribute) GETSTRUCT(attTup);
			AttrNumber	attnum = attform->attnum;

			if (bms_is_member(attnum -
							  YBGetFirstLowInvalidAttributeNumber(rel), pkey))
				return true;
		}
	}
	return false;
}

/*
 * Helper function to convert an A_Const node to its string representation.
 * Returns true on success, false if the value type is not one we know how to
 * serialize.
 */
static bool
YbAppendAConstToString(StringInfo str, A_Const *aconst)
{
	if (aconst->isnull)
	{
		appendStringInfoString(str, "NULL");
		return true;
	}

	switch (nodeTag(&aconst->val))
	{
		case T_Integer:
			appendStringInfo(str, "%ld", (long) aconst->val.ival.ival);
			return true;
		case T_Float:
			appendStringInfoString(str, aconst->val.fval.fval);
			return true;
		case T_Boolean:
			appendStringInfoString(str, aconst->val.boolval.boolval ? "true" : "false");
			return true;
		case T_String:
			{
				/*
				 * String values need to be properly quoted and escaped.
				 * Use single quotes and escape any internal single quotes.
				 * If the string contains backslashes, use E-string syntax
				 * to ensure correct parsing regardless of
				 * standard_conforming_strings setting.
				 */
				const char *s = aconst->val.sval.sval;
				bool		has_backslash = (strchr(s, '\\') != NULL);

				if (has_backslash)
					appendStringInfoChar(str, 'E');
				appendStringInfoChar(str, '\'');
				for (; *s; s++)
				{
					if (*s == '\'')
						appendStringInfoString(str, "''");
					else if (*s == '\\')
						appendStringInfoString(str, "\\\\");
					else
						appendStringInfoChar(str, *s);
				}
				appendStringInfoChar(str, '\'');
				return true;
			}
		case T_BitString:
			{
				/*
				 * The scanner stores bit-string literals with a leading 'b'
				 * (binary) or 'x' (hex) marker so that bit_in() can dispatch
				 * on it (see scan.l).  Strip the marker and emit the matching
				 * SQL literal form so the value round-trips correctly.
				 */
				const char *bsval = aconst->val.bsval.bsval;

				if (bsval[0] == 'x' || bsval[0] == 'X')
					appendStringInfo(str, "X'%s'", bsval + 1);
				else
					appendStringInfo(str, "B'%s'", bsval + 1);
				return true;
			}
		default:
			return false;
	}
}

/*
 * Helper function to convert a single expression node to string.
 * Handles A_Const, ColumnRef (for MINVALUE/MAXVALUE), TypeCast, and A_Expr
 * (unary minus only).  Returns true on success, or false if the expression
 * is of a kind we don't know how to serialize (e.g. a function call).  The
 * grammar for SPLIT AT VALUES accepts an arbitrary expr_list, so any
 * expression type is reachable here even though only constant-valued
 * expressions actually make sense as split points.
 */
static bool
YbAppendExprToString(StringInfo str, Node *expr)
{
	if (expr == NULL)
	{
		appendStringInfoString(str, "NULL");
		return true;
	}

	switch (nodeTag(expr))
	{
		case T_A_Const:
			return YbAppendAConstToString(str, (A_Const *) expr);

		case T_ColumnRef:
			{
				/*
				 * ColumnRef is used for MINVALUE and MAXVALUE keywords.
				 */
				ColumnRef  *cref = (ColumnRef *) expr;

				if (list_length(cref->fields) == 1)
				{
					Node	   *field = linitial(cref->fields);

					if (IsA(field, String))
					{
						const char *name = strVal(field);

						if (pg_strcasecmp(name, "MINVALUE") == 0 ||
							pg_strcasecmp(name, "MAXVALUE") == 0)
						{
							appendStringInfoString(str, name);
							return true;
						}
					}
				}
				return false;
			}

		case T_TypeCast:
			{
				/*
				 * TypeCast wraps a value with a type cast.  We just emit the
				 * inner value; the surrounding CREATE TABLE statement (and
				 * the column type) determine the resulting type.
				 */
				TypeCast   *tc = (TypeCast *) expr;

				return YbAppendExprToString(str, tc->arg);
			}

		case T_A_Expr:
			{
				/*
				 * Handle unary minus for negative numbers.  Anything else
				 * (arbitrary arithmetic, etc.) is not serializable here.
				 */
				A_Expr	   *aexpr = (A_Expr *) expr;

				if (aexpr->kind == AEXPR_OP &&
					aexpr->lexpr == NULL &&
					list_length(aexpr->name) == 1 &&
					strcmp(strVal(linitial(aexpr->name)), "-") == 0)
				{
					appendStringInfoChar(str, '-');
					return YbAppendExprToString(str, aexpr->rexpr);
				}
				return false;
			}

		default:
			return false;
	}
}

char *
YbSplitPointsToString(List *split_points)
{
	StringInfoData str;
	ListCell   *lc_point;
	bool		first_point = true;

	if (split_points == NIL)
		return NULL;

	initStringInfo(&str);
	appendStringInfoChar(&str, '(');

	foreach(lc_point, split_points)
	{
		List	   *point = (List *) lfirst(lc_point);
		ListCell   *lc_val;
		bool		first_val = true;

		if (!first_point)
			appendStringInfoString(&str, ", ");
		first_point = false;

		appendStringInfoChar(&str, '(');

		foreach(lc_val, point)
		{
			Node	   *val = (Node *) lfirst(lc_val);

			if (!first_val)
				appendStringInfoString(&str, ", ");
			first_val = false;

			if (!YbAppendExprToString(&str, val))
			{
				pfree(str.data);
				return NULL;
			}
		}

		appendStringInfoChar(&str, ')');
	}

	appendStringInfoChar(&str, ')');

	return str.data;
}

/*
 * Reloption validate_cb for yb_presplit.  Invoked by the relopt machinery
 * when an explicit value is supplied (e.g. WITH (yb_presplit=...) or
 * SET (yb_presplit=...)).  Runs the value through the parser; syntactic
 * problems are reported via ereport from raw_parser/grammar actions.
 * Also rejects out-of-range tablet counts (the grammar accepts any Iconst,
 * but a tablet count must be at least 1).  Relation-aware checks (hash vs
 * range compatibility) live in YbValidatePresplitForRelation and run at
 * CREATE/ALTER time.
 */
void
YbValidatePresplitReloption(const char *value)
{
	YbOptSplit *split;

	if (value == NULL || value[0] == '\0')
		return;

	split = YbParsePresplitString(value);
	if (split && split->split_type == NUM_TABLETS && split->num_tablets <= 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("yb_presplit tablet count must be positive")));
}

/*
 * Returns true if the relation is hash-partitioned at the storage level.
 *
 * For tables/matviews/partitioned tables the partitioning kind is determined
 * by the primary key index's first column (ASC/DESC vs HASH); a heap with no
 * primary key uses an implicit ybrowid hash column, so it is hash.
 *
 * For (partitioned) indexes the first column's INDOPTION_HASH bit on the
 * relation itself answers directly.
 */
static bool
YbRelationIsHashPartitioned(Relation rel)
{
	switch (rel->rd_rel->relkind)
	{
		case RELKIND_RELATION:
		case RELKIND_MATVIEW:
		case RELKIND_PARTITIONED_TABLE:
		{
			Oid			pkidx = RelationGetPrimaryKeyIndex(rel, false /* deferrable_ok */ );
			bool		hash;

			if (!OidIsValid(pkidx))
				return true;	/* no PK ⇒ implicit ybrowid hash */

			Relation	pkrel = index_open(pkidx, AccessShareLock);

			hash = (pkrel->rd_indoption != NULL &&
					(pkrel->rd_indoption[0] & INDOPTION_HASH) != 0);
			index_close(pkrel, AccessShareLock);
			return hash;
		}
		case RELKIND_INDEX:
		case RELKIND_PARTITIONED_INDEX:
			return (rel->rd_indoption != NULL &&
					(rel->rd_indoption[0] & INDOPTION_HASH) != 0);
		default:
			return false;
	}
}

/*
 * Validate that a yb_presplit string is compatible with `rel`'s partitioning
 * kind.  Syntax is expected to have been validated already (e.g. via the
 * reloption validate_cb); we ereport here only on hash/range mismatches.
 *
 * - SPLIT INTO N TABLETS  requires a hash-partitioned relation
 * - SPLIT AT VALUES (...) requires a range-partitioned relation
 */
void
YbValidatePresplitForRelation(Relation rel, const char *presplit_str)
{
	YbOptSplit *split = YbParsePresplitString(presplit_str);

	if (split == NULL)
		return;

	bool		is_hash = YbRelationIsHashPartitioned(rel);

	if (split->split_type == NUM_TABLETS && !is_hash)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
				 errmsg("HASH columns must be present to use yb_presplit with tablet count")));

	if (split->split_type == SPLIT_POINTS && is_hash)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("yb_presplit with split points is not yet supported for hash partitioned tables")));
}

/*
 * Parse a yb_presplit reloption value into a YbOptSplit node.
 *
 * The persisted value comes in three flavors, all of which are accepted:
 *   - A bare positive integer: "5"               (SPLIT INTO N TABLETS)
 *   - A bare split-point list: "((100),(200))"   (SPLIT AT VALUES (...))
 *   - A full clause:           "SPLIT INTO 5 TABLETS" or
 *                              "SPLIT AT VALUES ((100),(200))"
 *
 * Bare forms are normalized by prepending "INTO ... TABLETS" or
 * "AT VALUES ..." so that a single grammar production
 * (yb_presplit_value, see gram.y) handles all flavors via
 * RAW_PARSE_YB_SPLIT_CLAUSE.  This keeps gram.y as the single source of
 * truth for SPLIT syntax and avoids a round-trip through a synthesized
 * CREATE TABLE statement.
 *
 * Returns NULL for an empty input.  Syntax errors are reported via
 * ereport by the parser, which is the desired behavior for the
 * CREATE/ALTER call sites (validate_cb and YbSyncSplitOptionsAndPresplit).
 */
YbOptSplit *
YbParsePresplitString(const char *presplit_str)
{
	const char *query;
	char	   *prefixed = NULL;
	List	   *parsetree;

	if (presplit_str == NULL || presplit_str[0] == '\0')
		return NULL;

	if (presplit_str[0] == '(')
		query = prefixed = psprintf("AT VALUES %s", presplit_str);
	else if (pg_strncasecmp(presplit_str, "SPLIT", 5) == 0 ||
			 pg_strncasecmp(presplit_str, "INTO", 4) == 0 ||
			 pg_strncasecmp(presplit_str, "AT", 2) == 0)
		query = presplit_str;
	else
		/* Treat anything else as the operand of SPLIT INTO N TABLETS. */
		query = prefixed = psprintf("INTO %s TABLETS", presplit_str);

	parsetree = raw_parser(query, RAW_PARSE_YB_SPLIT_CLAUSE);

	if (prefixed)
		pfree(prefixed);

	if (list_length(parsetree) != 1)
		return NULL;
	return castNode(YbOptSplit, linitial(parsetree));
}

char *
YbSplitOptionsToPresplitString(YbOptSplit *split_options)
{
	if (split_options == NULL)
		return NULL;

	if (split_options->split_type == NUM_TABLETS)
	{
		/* Format: just the number */
		return psprintf("%d", split_options->num_tablets);
	}
	else if (split_options->split_type == SPLIT_POINTS &&
			 split_options->split_points != NIL)
	{
		/* Format: ((val1), (val2), ...) */
		return YbSplitPointsToString(split_options->split_points);
	}

	return NULL;
}

/*
 * Reconcile a statement's SPLIT clause and its yb_presplit reloption prior
 * to relation creation.
 *
 *   - If *split_options is set and yb_presplit is also in *options, the
 *     user has specified both: the SPLIT clause governs the relation's
 *     initial tablet layout, and the yb_presplit entry is persisted as-is
 *     into pg_class.reloptions to serve as the user-recorded intent for
 *     future operations (TRUNCATE/REFRESH/dump/restore).  The two are
 *     allowed to disagree; the SPLIT clause "wins" for the immediate
 *     layout, and the reloption "wins" for everything that later asks
 *     "what did the user want?".  As a special case, an empty-string
 *     yb_presplit is a "suppress auto-derive" sentinel: drop the entry so
 *     it does not persist (ysql_dump --include-yb-metadata uses this on
 *     CREATE statements for relations whose source had no yb_presplit but
 *     for which the dump still emits a SPLIT clause to preserve the
 *     current tablet count; without the sentinel, the auto-derive would
 *     add yb_presplit=N to the restored relation and diverge from the
 *     source).
 *
 *   - If *split_options is set and yb_presplit is not in *options, serialize
 *     the SPLIT clause into a yb_presplit entry and append it to *options
 *     so that the reloption tracks what the user just asked for.  If the
 *     SPLIT clause contains expressions that cannot be serialized,
 *     *split_options is left intact (so the relation is still created with
 *     the original clause) and no yb_presplit entry is added.
 *
 *   - Otherwise, if a yb_presplit entry is present in *options, parse it
 *     back into *split_options so the relation is created with the
 *     persisted pre-split values (e.g., on pg_dump restore).
 *
 * Used by both CREATE TABLE and CREATE INDEX paths.
 */
void
YbSyncSplitOptionsAndPresplit(YbOptSplit **split_options, List **options)
{
	ListCell   *lc;

	if (*split_options)
	{
		char	   *presplit_str;
		ListCell   *presplit_cell = NULL;
		bool		presplit_is_sentinel = false;

		foreach(lc, *options)
		{
			DefElem    *def = (DefElem *) lfirst(lc);

			if (strcmp(def->defname, "yb_presplit") == 0)
			{
				char	   *val = defGetString(def);

				presplit_cell = lc;
				presplit_is_sentinel = (val != NULL && val[0] == '\0');
				break;
			}
		}

		if (presplit_cell != NULL)
		{
			if (presplit_is_sentinel)
			{
				/*
				 * Drop the empty sentinel so it does not persist; the
				 * SPLIT clause alone governs the relation's layout and no
				 * yb_presplit reloption is recorded.
				 */
				*options = list_delete_cell(*options, presplit_cell);
			}
			/*
			 * Otherwise keep both: the SPLIT clause governs the immediate
			 * layout and the user-supplied yb_presplit is recorded as-is.
			 */
			return;
		}

		/*
		 * No yb_presplit in *options: auto-derive it from the SPLIT clause
		 * so the reloption tracks what the user just asked for.  If the
		 * split options contain expressions we can't serialize (e.g.
		 * function calls), YbSplitOptionsToPresplitString returns NULL and
		 * we skip storing yb_presplit.  *split_options is left intact so
		 * the relation is still created with the original SPLIT clause;
		 * those expressions are evaluated at creation time by
		 * YBTransformPartitionSplitValue.
		 */
		presplit_str = YbSplitOptionsToPresplitString(*split_options);
		if (presplit_str != NULL)
			*options = lappend(*options,
							   makeDefElem("yb_presplit",
										   (Node *) makeString(presplit_str),
										   -1));
		return;
	}

	/*
	 * Derive split_options from yb_presplit if not already set.  An empty
	 * sentinel here (no SPLIT clause given) is meaningless -- nothing to
	 * suppress -- so strip it to avoid persisting an empty value into
	 * pg_class.reloptions.
	 */
	foreach(lc, *options)
	{
		DefElem    *def = (DefElem *) lfirst(lc);

		if (strcmp(def->defname, "yb_presplit") == 0)
		{
			char	   *val = defGetString(def);

			if (val != NULL && val[0] == '\0')
			{
				*options = list_delete_cell(*options, lc);
				return;
			}
			*split_options = YbParsePresplitString(val);
			break;
		}
	}
}

/*
 * ```ysql_conn_mgr_sticky_object_count``` is the count of TEMP TABLEs, the only
 * database objects counted towards a sticky connection.
 */
int			ysql_conn_mgr_sticky_object_count = 0;

/*
 * `yb_ysql_conn_mgr_sticky_guc` is used to denote stickiness of a connection
 * due to the setting of GUC variables that cannot be directly supported
 * by Connection Manager.
 */
bool		yb_ysql_conn_mgr_sticky_guc = false;

/*
 * `yb_ysql_conn_mgr_superuser_existed` denotes whether the session user was
 * ever a superuser.
 */
bool		yb_ysql_conn_mgr_superuser_existed = false;

/*
 * `yb_ysql_conn_mgr_sticky_locks` permanently latches the session as sticky.
 * See yb_ysql_conn_mgr_helper.h for its setters.
 */
bool		yb_ysql_conn_mgr_sticky_locks = false;

/*
 * `yb_ysql_conn_mgr_sticky_nontxn_object` denotes whether the session created
 * state that a rollback does not undo. It is never cleared once set.
 */
bool		yb_ysql_conn_mgr_sticky_nontxn_object = false;

bool		yb_ysql_conn_mgr_sticky_prepare = false;

bool		yb_ysql_conn_mgr_sticky_listen = false;

bool		yb_ysql_conn_mgr_sticky_replication_origin = false;

bool		yb_ysql_conn_mgr_sticky_cursor = false;

int			yb_ysql_conn_mgr_sticky_lock_count = 0;

bool		yb_conn_mgr_replication_origin_permanent_sticky = false;

bool		yb_conn_mgr_prepare_permanent_sticky = false;

bool		yb_conn_mgr_listen_permanent_sticky = false;

bool		yb_conn_mgr_cursor_permanent_sticky = false;

bool		yb_conn_mgr_advisory_lock_permanent_sticky = false;

bool		yb_enable_mage = false;

bool
YbIsSuperuserConnSticky()
{
	return *(YBCGetGFlags()->ysql_conn_mgr_superuser_sticky);
}

/*
 * ```YbIsConnectionMadeStickyUsingGUC()``` returns whether or not a
 * connection is made sticky using specific GUC variables. This also includes
 * making the connection sticky if the "session user" was ever a superuser,
 * provided that the flag ysql_conn_mgr_superuser_sticky is enabled.
 */
static bool
YbIsConnectionMadeStickyUsingGUC()
{
	/*
	 * If the user on this backend was ever a superuser, let the connection
	 * remain sticky to avoid potential errors during deploy phase for
	 * superuser-only GUC variables. Deliberately leave superuser() as the last
	 * condition to avoid unnecessary calls to superuser(), while also allowing
	 * the history stored in yb_ysql_conn_mgr_superuser_existed to be used on
	 * priority.
	 */
	yb_ysql_conn_mgr_superuser_existed = yb_ysql_conn_mgr_superuser_existed ||
		current_role_is_superuser;
	return yb_ysql_conn_mgr_sticky_guc = yb_ysql_conn_mgr_sticky_guc ||
		(YbIsSuperuserConnSticky() && yb_ysql_conn_mgr_superuser_existed);
}

/*
 * ```YbIsStickyConnection(int *change)``` updates the number of objects that requires a sticky
 * connection and returns whether or not the client connection
 * requires stickiness. i.e. if there is any `WITH HOLD CURSOR` or `TEMP TABLE`
 * at the end of the transaction.
 *
 * Also check if any GUC variable is set that requires a sticky connection.
 */
bool
YbIsStickyConnection(int *change)
{
	ysql_conn_mgr_sticky_object_count += *change;
	*change = 0;				/* Since it is updated it will be set to 0 */
	elog(DEBUG5, "Number of sticky objects: %d", ysql_conn_mgr_sticky_object_count);
	return (ysql_conn_mgr_sticky_object_count > 0) ||
		YbIsConnectionMadeStickyUsingGUC() ||
		yb_ysql_conn_mgr_sticky_locks ||
		yb_ysql_conn_mgr_sticky_nontxn_object ||
		yb_ysql_conn_mgr_sticky_replication_origin ||
		YbHasReplicationOriginSetup() ||
		yb_ysql_conn_mgr_sticky_prepare ||
		YbHasSqlPreparedStatement() ||
		yb_ysql_conn_mgr_sticky_listen ||
		/*
		 * Unsticking a listener makes it miss its notifications, and the next
		 * client on this backend receives them.
		 */
		YbIsListening() ||
		yb_ysql_conn_mgr_sticky_cursor ||
		YbHasHoldablePortal() ||
		yb_ysql_conn_mgr_sticky_lock_count > 0;
}

void	  **
YbPtrListToArray(const List *str_list, size_t *length)
{
	void	  **buf;
	ListCell   *lc;

	/* Assumes that the pointer sizes are equal for every type */
	buf = (void **) palloc(sizeof(void *) * list_length(str_list));
	*length = 0;
	foreach(lc, str_list)
	{
		buf[(*length)++] = (void *) lfirst(lc);
	}

	return buf;
}

/*
 * This function is almost equivalent to the `read_whole_file` function of
 * src/postgres/src/backend/commands/extension.c. It differs only in its error
 * handling. The original read_whole_file function logs errors elevel ERROR
 * while this function accepts the elevel as the argument for better control
 * over error handling.
 */
char *
YbReadWholeFile(const char *filename, int *length, int elevel)
{
	char	   *buf;
	FILE	   *file;
	size_t		bytes_to_read;
	struct stat fst;

	if (stat(filename, &fst) < 0)
	{
		ereport(elevel,
				(errcode_for_file_access(),
				 errmsg("could not stat file \"%s\": %m", filename)));
		return NULL;
	}

	if (fst.st_size > (MaxAllocSize - 1))
	{
		ereport(elevel,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("file \"%s\" is too large", filename)));
		return NULL;
	}
	bytes_to_read = (size_t) fst.st_size;

	if ((file = AllocateFile(filename, PG_BINARY_R)) == NULL)
	{
		ereport(elevel,
				(errcode_for_file_access(),
				 errmsg("could not open file \"%s\" for reading: %m",
						filename)));
		return NULL;
	}

	buf = (char *) palloc(bytes_to_read + 1);

	*length = fread(buf, 1, bytes_to_read, file);

	if (ferror(file))
	{
		ereport(elevel,
				(errcode_for_file_access(),
				 errmsg("could not read file \"%s\": %m", filename)));
		return NULL;
	}

	FreeFile(file);

	buf[*length] = '\0';
	return buf;
}

/*
 * Needed to support the guc variable yb_use_tserver_key_auth, which is
 * processed before authentication i.e. before setting this variable.
 */
bool		yb_use_tserver_key_auth;

bool
yb_use_tserver_key_auth_check_hook(bool *newval, void **extra, GucSource source)
{
	/* Allow setting yb_use_tserver_key_auth to false */
	/*
	 * Parallel workers are created and maintained by postmaster. So physical connections
	 * can never be of parallel worker type, therefore it makes no sense to restore
	 * or even do check/assign hooks for ysql connection manager specific guc variables
	 * on parallel worker process.
	 */
	if (!(*newval) || yb_is_parallel_worker == true)
		return true;

	/*
	 * yb_use_tserver_key_auth can only be set for client connections made on
	 * unix socket.
	 */
	if (MyProcPort->raddr.addr.ss_family != AF_UNIX)
		ereport(FATAL,
				(errcode(ERRCODE_PROTOCOL_VIOLATION),
				 errmsg("%s can only be set if the connection is made over "
						"unix domain socket",
						YB_YCM_USE_TSERVER_KEY_AUTH)));

	/*
	 * If yb_use_tserver_key_auth is set, authentication method used
	 * is yb_tserver_key. The auth method is decided even before setting the
	 * yb_use_tserver_key GUC variable in hba_getauthmethod (present in hba.c).
	 */
	Assert(MyProcPort->yb_is_tserver_auth_method);

	return true;
}

/*
 * Copies the primary key of a relation to a create stmt intended to clone that
 * relation.
 */
void
YbATCopyPrimaryKeyToCreateStmt(Relation rel, Relation pg_constraint,
							   CreateStmt *create_stmt)
{
	ScanKeyData key;
	SysScanDesc scan;
	HeapTuple	tuple;

	ScanKeyInit(&key, Anum_pg_constraint_conrelid, BTEqualStrategyNumber,
				F_OIDEQ, ObjectIdGetDatum(RelationGetRelid(rel)));
	scan = systable_beginscan(pg_constraint, ConstraintRelidTypidNameIndexId,
							  true /* indexOK */ , NULL /* snapshot */ ,
							  1 /* nkeys */ , &key);

	bool		pk_copied = false;

	while (!pk_copied && HeapTupleIsValid(tuple = systable_getnext(scan)))
	{
		Form_pg_constraint con_form = (Form_pg_constraint) GETSTRUCT(tuple);

		switch (con_form->contype)
		{
			case CONSTRAINT_PRIMARY:
				{
					/*
					 * We don't actually need to map attributes here since there
					 * isn't a new relation yet, but we still need a map to
					 * generate an index stmt.
					 */
					AttrMap    *att_map = build_attrmap_by_name(RelationGetDescr(rel),
																RelationGetDescr(rel),
																false,
																false /* yb_ignore_type_mismatch */ );

					Relation	idx_rel =
						index_open(con_form->conindid, AccessShareLock);
					IndexStmt  *index_stmt = generateClonedIndexStmt(NULL, idx_rel,
																	 att_map, NULL);

					Constraint *pk_constr = makeNode(Constraint);

					pk_constr->contype = CONSTR_PRIMARY;
					pk_constr->conname = index_stmt->idxname;
					pk_constr->options = index_stmt->options;
					pk_constr->indexspace = index_stmt->tableSpace;

					ListCell   *cell;

					foreach(cell, index_stmt->indexParams)
					{
						IndexElem  *ielem = lfirst(cell);

						pk_constr->keys =
							lappend(pk_constr->keys, makeString(ielem->name));
						pk_constr->yb_index_params =
							lappend(pk_constr->yb_index_params, ielem);
					}
					create_stmt->constraints =
						lappend(create_stmt->constraints, pk_constr);

					index_close(idx_rel, AccessShareLock);
					pk_copied = true;
					break;
				}
			case CONSTRAINT_CHECK:
			case CONSTRAINT_FOREIGN:
			case CONSTRAINT_UNIQUE:
			case CONSTRAINT_TRIGGER:
			case CONSTRAINT_EXCLUSION:
			case CONSTRAINT_NOTNULL:
				break;
			default:
				elog(ERROR, "invalid constraint type \"%c\"",
					 con_form->contype);
				break;
		}
	}
	systable_endscan(scan);
}

/*
 * In YB, a "relfilenode" corresponds to a DocDB table.
 * This function creates a new DocDB table for the given index,
 * with UUID corresponding to the given newRelfileNumber. It is used when a
 * user index is re-indexed.
 */
void
YbIndexSetNewRelfileNumber(Relation indexRel, Oid newRelfileNumber,
						   bool yb_copy_split_options,
						   YbOptSplit *preserved_index_split_options)
{
	bool		isNull;
	HeapTuple	indexTuple;
	HeapTuple	tuple;
	Datum		reloptions = (Datum) 0;
	Relation	indexedRel;
	IndexInfo  *indexInfo;
	oidvector  *indclass = NULL;
	Datum		indclassDatum;
	YbOptSplit *splitOpt = NULL;

	tuple = SearchSysCache1(RELOID,
							ObjectIdGetDatum(RelationGetRelid(indexRel)));
	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "cache lookup failed for index %u",
			 RelationGetRelid(indexRel));

	reloptions = SysCacheGetAttr(RELOID, tuple, Anum_pg_class_reloptions,
								 &isNull);
	ReleaseSysCache(tuple);
	reloptions = ybExcludeNonPersistentReloptions(reloptions);
	indexedRel = table_open(IndexGetRelation(RelationGetRelid(indexRel), false),
							ShareLock);
	indexInfo = BuildIndexInfo(indexRel);

	YbTryGetTableProperties(indexRel);
	YbGetTableProperties(indexedRel);

	indexTuple = SearchSysCache1(INDEXRELID,
								 ObjectIdGetDatum(RelationGetRelid(indexRel)));
	if (!HeapTupleIsValid(indexTuple))
		elog(ERROR, "cache lookup failed for index %u",
			 RelationGetRelid(indexRel));

	indclassDatum = SysCacheGetAttr(INDEXRELID, indexTuple,
									Anum_pg_index_indclass, &isNull);
	if (!isNull)
		indclass = (oidvector *) DatumGetPointer(indclassDatum);
	ReleaseSysCache(indexTuple);

	/*
	 * If yb_copy_split_options is true, preserve the current table's split
	 * state (including any automatic tablet splitting). Otherwise, use
	 * default split options.
	 *
	 * Future work: When yb_copy_split_options is false, we could read from
	 * the yb_presplit reloption to restore the original split configuration.
	 */
	if (yb_copy_split_options)
	{
		splitOpt = indexRel->yb_table_properties
					? YbGetSplitOptions(indexRel)
					: preserved_index_split_options;
	}

	YBCCreateIndex(RelationGetRelationName(indexRel),
				   indexInfo,
				   RelationGetDescr(indexRel),
				   indexRel->rd_indoption,
				   reloptions,
				   RelationGetRelid(indexRel),
				   indexedRel,
				   splitOpt,
				   true /* skip_index_backfill */ ,
				   indexedRel->yb_table_properties->is_colocated,
				   indexedRel->yb_table_properties->tablegroup_oid,
				   InvalidOid /* colocation ID */ ,
				   indexRel->rd_rel->reltablespace,
				   newRelfileNumber,
				   !indexRel->yb_table_properties ?
					   InvalidOid : YbGetRelfileNodeId(indexRel) /* oldRelfileNodeId */ ,
				   indclass ? indclass->values : NULL);

	table_close(indexedRel, ShareLock);

	if (yb_test_fail_table_rewrite_after_creation)
		elog(ERROR, "Injecting error.");
}

SortByDir
YbSortOrdering(SortByDir ordering, bool is_colocated, bool is_tablegroup,
			   bool is_first_key)
{
	switch (ordering)
	{
		case SORTBY_DEFAULT:
			/*
				 * In Yugabyte, use HASH as the default for the first column of
				 * non-colocated tables
			 */
			if (IsYugaByteEnabled() && yb_use_hash_splitting_by_default &&
				is_first_key && !is_colocated && !is_tablegroup)
				return SORTBY_HASH;

			return SORTBY_ASC;

		case SORTBY_ASC:
		case SORTBY_DESC:
			break;

		case SORTBY_USING:
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_TABLE_DEFINITION),
					 errmsg("USING is not allowed in an index")));
			break;

		case SORTBY_HASH:
			if (is_tablegroup && !MyDatabaseColocated)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
						 errmsg("cannot create a hash partitioned index in a TABLEGROUP")));
			else if (is_colocated)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
						 errmsg("cannot colocate hash partitioned index")));
			break;

		default:
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_TABLE_DEFINITION),
					 errmsg("unsupported column sort order: %d", ordering)));
			break;
	}

	return ordering;
}

/*
 * Given a query string, this functions redacts any password tokens in the string.
 * The input query string is preserved.
 * redacted_query_len is an optional parameter.
 */
const char *
YbGetRedactedQueryString(const char *query, int *redacted_query_len)
{
	const char *redacted_query = YbRedactPasswordIfExists(query, CMDTAG_UNKNOWN);

	if (redacted_query_len)
		*redacted_query_len = strlen(redacted_query);

	return redacted_query;
}

bool
YbIsUpdateOptimizationEnabled()
{
	return (yb_update_optimization_options.has_infra &&
			yb_update_optimization_options.is_enabled &&
			yb_update_optimization_options.num_cols_to_compare > 0 &&
			yb_update_optimization_options.max_cols_size_to_compare > 0);
}

/*
 * DO NOTHING and DO UPDATE use separate settings so that each pushdown path
 * can be enabled independently.
 */
bool
YbIsIocPushdownEnabled(OnConflictAction action)
{
	switch (action)
	{
		case ONCONFLICT_NOTHING:
			return yb_enable_ioc_do_nothing_pushdown;
		case ONCONFLICT_UPDATE:
			return false;
		default:
			return false;
	}
}

/*
 * In YB, a "relfilenode" corresponds to a DocDB table.
 * This function creates a new DocDB table for the given table,
 * with UUID corresponding to the given newRelfileNumber.
 */
void
YbRelationSetNewRelfileNumber(Relation rel, Oid newRelfileNumber,
							  bool yb_copy_split_options, bool is_truncate)
{
	CreateStmt *dummyStmt = makeNode(CreateStmt);

	dummyStmt->relation =
		makeRangeVar(NULL, RelationGetRelationName(rel), -1);
	Relation	pg_constraint = table_open(ConstraintRelationId,
										   RowExclusiveLock);

	YbATCopyPrimaryKeyToCreateStmt(rel, pg_constraint, dummyStmt);
	table_close(pg_constraint, RowExclusiveLock);

	/*
	 * Read reloptions from pg_class into dummyStmt->options.
	 * This includes yb_presplit if it was set at table creation time.
	 */
	bool		is_null;
	HeapTuple	tuple = SearchSysCache1(RELOID,
										ObjectIdGetDatum(RelationGetRelid(rel)));
	Datum		datum = SysCacheGetAttr(RELOID,
										tuple, Anum_pg_class_reloptions, &is_null);

	if (!is_null)
		dummyStmt->options = untransformRelOptions(datum);
	ReleaseSysCache(tuple);

	/*
	 * If yb_copy_split_options is true, we want to preserve the current
	 * table's split state (including any automatic tablet splitting that
	 * may have occurred). Otherwise, use default split options.
	 *
	 * Future work: When yb_copy_split_options is false, we could read from
	 * the yb_presplit reloption to restore the original split configuration.
	 */
	if (yb_copy_split_options)
	{
		YbGetTableProperties(rel);
		dummyStmt->split_options = YbGetSplitOptions(rel);
	}
	YBCCreateTable(dummyStmt, RelationGetRelationName(rel),
				   rel->rd_rel->relkind, RelationGetDescr(rel),
				   RelationGetRelid(rel),
				   RelationGetNamespace(rel),
				   YbGetTableProperties(rel)->tablegroup_oid,
				   InvalidOid, rel->rd_rel->reltablespace,
				   newRelfileNumber,
				   rel->rd_rel->relfilenode,
				   is_truncate);

	if (yb_test_fail_table_rewrite_after_creation)
		elog(ERROR, "Injecting error.");
}

Relation
YbGetRelationWithOverwrittenReplicaIdentity(Oid relid, char replident)
{
	Relation	relation;

	relation = RelationIdGetRelation(relid);
	if (!RelationIsValid(relation))
		elog(ERROR, "could not open relation with OID %u", relid);

	/* Overwrite the replica identity of the relation. */
	relation->rd_rel->relreplident = replident;
	return relation;
}

void
YBCUpdateYbReadTimeAndInvalidateRelcache(uint64_t read_time_ht)
{
	/* Shouldn't go backwards on yb_read_time */
	Assert(yb_read_time <= read_time_ht);
	char		read_time[50];

	sprintf(read_time, "%llu ht", (unsigned long long) read_time_ht);
	assign_yb_read_time(read_time, NULL);
	YBCPgResetHistoricalReadContext();
	YbRelationCacheInvalidate();
}

void
YBCSetHistoricalReadContext(uint64_t read_time_ht,
							uint64_t in_txn_limit_ht,
							const char *docdb_txn_id,
							const uint32_t *aborted_subtxn_set,
							int aborted_subtxn_set_size)
{
	elog(DEBUG1,
		 "Setting historical read context to read_time_ht: %" PRIu64
		 ", in_txn_limit_ht: %" PRIu64 ", docdb_txn_id: %s"
		 ", aborted_subtxn_set_size: %d",
		 read_time_ht, in_txn_limit_ht, docdb_txn_id, aborted_subtxn_set_size);

	YbcReadHybridTime read_time = {
		.read = read_time_ht,
		.local_limit = read_time_ht,
		.global_limit = read_time_ht,
		.in_txn_limit = in_txn_limit_ht,
		.serial_no = 0
	};

	YBCPgSetHistoricalReadContext(read_time, docdb_txn_id, aborted_subtxn_set,
								  aborted_subtxn_set_size);
}

void
YBCInvalidateCachesForHistoricalReadContext(void)
{
	YbRelationCacheInvalidate();
}

void
YBCSetHistoricalReadContextAndInvalidateCaches(uint64_t read_time_ht,
											   uint64_t in_txn_limit_ht,
											   const char *docdb_txn_id,
											   const uint32_t *aborted_subtxn_set,
											   int aborted_subtxn_set_size)
{
	YBCSetHistoricalReadContext(read_time_ht, in_txn_limit_ht, docdb_txn_id,
								aborted_subtxn_set, aborted_subtxn_set_size);
	YBCInvalidateCachesForHistoricalReadContext();
}

void
YBCResetHistoricalReadContextAndInvalidateRelcache(void)
{
	YBCPgResetHistoricalReadContext();
	YBCInvalidateCachesForHistoricalReadContext();
}

void
YBCResetYbReadTimeAndInvalidateRelcache()
{
	assign_yb_read_time("0", NULL);
	YbRelationCacheInvalidate();
}

uint64_t
YbCalculateTimeDifferenceInMicros(TimestampTz yb_start_time)
{
	long		secs;
	int			microsecs;

	TimestampDifference(yb_start_time, GetCurrentTimestamp(), &secs,
						&microsecs);
	return secs * USECS_PER_SEC + microsecs;
}

static bool
YbIsSeparateDDLOrInitDBMode()
{
	return (YBCPgIsDdlMode() && !YBCPgIsDdlModeWithRegularTransactionBlock()) || YBCIsInitDbModeEnvVarSet();
}

bool
YbIsReadCommittedTxn()
{
	return IsYBReadCommitted() && !YbIsSeparateDDLOrInitDBMode();
}

bool
YbSkipPgSnapshotManagement()
{
	if (!YBCIsLegacyModeForCatalogOps())
		return false;

	/*
	 * In legacy pre-object locking mode, YSQL was skipping Pg's snapshot management for:
	 *
	 * (1) Separate DDL transactions (i.e., DDLs that are not part of a regular transaction block):
	 *     This is because changing snapshots would affect the ongoing active DML transaction.
	 * (2) Initdb mode. Actually, even if we didn't skip for initdb mode, it would be okay because the
	 *     snapshot's read time serial number wouldn't be used anyway. This is because initdb uses
	 *     the kRegular session type in PgSession.
	 * (3) Serializable isolation level: since YSQL doesn't use SSI (and instead uses
	 *     2 phase locking), it reads the latest data on DocDB always for this isolation level. So,
	 *     we just skipped the snapshot management. However, allowing snapshot management wouldn't
	 *     result in any issues because for serializable isolation, we anyway don't set a read time
	 *     for a read time serial number in PgClientSession.
	 *
	 * For the new object locking mode, we can ignore (1) because separate DDL transactions can't
	 * run in parallel with active DML transactions. This is because transactional DDL is enabled if
	 * object locking is enabled. We can ignore (2) because that check isn't required anyway. For
	 * (3), we need to enable snapshot management for catalog snapshots in serializable isolation.
	 * So, the handling of still using the latest read time instead of using snapshots for DMLs is
	 * done elsewhere.
	 */
	return YbIsSeparateDDLOrInitDBMode() || IsolationIsSerializable();
}

static YbOptionalReadPointHandle
YbMakeReadPointHandle(YbcReadPointHandle read_point)
{
	return (YbOptionalReadPointHandle)
	{
		.has_value = true,.value = read_point
	};
}

YbOptionalReadPointHandle
YbBuildCurrentReadPointHandle()
{
	return !YbSkipPgSnapshotManagement()
		? YbMakeReadPointHandle(YBCPgGetCurrentReadPoint())
		: (YbOptionalReadPointHandle)
	{
	};
}

void
YbUseSnapshotReadTime(uint64_t read_time)
{
	HandleYBStatus(YBCPgRegisterSnapshotReadTime(read_time,
												 true /* use_read_time */ ,
												 NULL /* handle */ ));
}

YbOptionalReadPointHandle
YbRegisterSnapshotReadTime(uint64_t read_time)
{
	YbcReadPointHandle handle = 0;

	HandleYBStatus(YBCPgRegisterSnapshotReadTime(read_time,
												 false /* use_read_time */ ,
												 &handle));
	return YbMakeReadPointHandle(handle);
}

YbOptionalReadPointHandle
YbResetTransactionReadPoint(bool is_catalog_snapshot)
{
	if (YbSkipPgSnapshotManagement())
		return (YbOptionalReadPointHandle)
	{
	};

	/*
	 * Flush all earlier operations so that they complete on the previous snapshot.
	 */
	YBFlushBufferedOperations(YBCMakeFlushDebugContextGetTxnSnapshot());
	HandleYBStatus(YBCPgResetTransactionReadPoint(is_catalog_snapshot));

	if (!YBCIsLegacyModeForCatalogOps() && is_catalog_snapshot)
		return YbMakeReadPointHandle(YBCPgGetMaxReadPoint());
	else
		return YbMakeReadPointHandle(YBCPgGetCurrentReadPoint());
}

/*
 * TODO(#22370): the method will be used to make Const Based Optimizer to be
 * aware of fast backward scan capability.
 */
bool
YbUseFastBackwardScan()
{
	return *(YBCGetGFlags()->ysql_use_fast_backward_scan);
}

bool
YbIsYsqlConnMgrWarmupModeEnabled()
{
	return strcmp(YBCGetGFlags()->TEST_ysql_conn_mgr_dowarmup_all_pools_mode, "none") != 0;
}

bool
YbIsYsqlConnMgrEnabled()
{
	static int	cached_value = -1;

	if (cached_value == -1)
		cached_value = YBCIsEnvVarTrueWithDefault("FLAGS_enable_ysql_conn_mgr", false);
	return cached_value;
}

bool
YbIsAuthBackend()
{
	return yb_is_auth_backend;
}

bool
YbIsAuthPassthroughControlBackend()
{
	return yb_conn_mgr_is_auth_passthrough_backend;
}

/* Used in YB to check if an attribute is a key column. */
bool
YbIsAttrPrimaryKeyColumn(Relation rel, AttrNumber attnum)
{
	Bitmapset  *pkey = YBGetTablePrimaryKeyBms(rel);

	return bms_is_member(attnum -
						 YBGetFirstLowInvalidAttributeNumber(rel), pkey);
}

/* Retrieve the sort ordering of the first key element of an index. */
SortByDir
YbGetIndexKeySortOrdering(Relation indexRel)
{
	if (IndexRelationGetNumberOfKeyAttributes(indexRel) == 0)
		return SORTBY_DEFAULT;
	/*
	 * If there are key columns, check the indoption of the first
	 * key attribute.
	 */
	if (indexRel->rd_indoption[0] & INDOPTION_HASH)
		return SORTBY_HASH;
	if (indexRel->rd_indoption[0] & INDOPTION_DESC)
		return SORTBY_DESC;
	return SORTBY_ASC;
}

/*
 * Determine if the unsafe truncate (i.e., without table rewrite) should
 * be used for a given relation and its indexes.
 * Also provide the reason why unsafe truncate is used. The reason is used to
 * provide appropriate error messages to the users in case unsafe truncate
 * cannot be used.
 */
YbTruncateType
YbUseUnsafeTruncate(Relation rel)
{
	if (!IsYBRelation(rel))
		return YB_SAFE_TRUNCATE;

	if (IsSystemRelation(rel))
		return YB_UNSAFE_TRUNCATE_SYSTEM_RELATION;

	if (!yb_enable_alter_table_rewrite)
		return YB_UNSAFE_TRUNCATE_TABLE_REWRITE_DISABLED;

	return YB_SAFE_TRUNCATE;
}


/*
 * Given a table attribute number, get a corresponding index attribute number.
 * Throw an error if it is not found.
 */
AttrNumber
YbGetIndexAttnum(Relation index, AttrNumber table_attno)
{
	for (int i = 0; i < IndexRelationGetNumberOfAttributes(index); ++i)
	{
		if (table_attno == index->rd_index->indkey.values[i])
			return i + 1;
	}
	elog(ERROR, "column is not in index");
}

Oid
YbGetDatabaseOidToIncrementCatalogVersion()
{
	if (!YBIsDBCatalogVersionMode())
		return Template1DbOid;
	if (OidIsValid(ddl_transaction_state.database_oid))
		return ddl_transaction_state.database_oid;
	return MyDatabaseId;
}

bool
YbCanApplyInvalidationMessages(YbcCatalogMessageLists *message_lists)
{
	/*
	 * Run through all the lists to ensure that every message can be applied.
	 * Note that each list of messages are generated by a DDL transaction and
	 * therefore must be applied all together. If any one of the messages
	 * cannot be applied, there is no point to apply any of the others because
	 * a catalog cache refresh is needed anyway.
	 */
	for (YbcCatalogMessageList *msglist = message_lists->message_lists;
		 msglist < message_lists->message_lists + message_lists->num_lists;
		 ++msglist)
	{
		/* Check the current message list at invalMessages. */
		const SharedInvalidationMessage *invalMessages =
			(const SharedInvalidationMessage *) msglist->message_list;

		elog(yb_debug_log_catcache_events ? LOG : DEBUG1, "invalMessages=%p, msglist->num_bytes=%zu",
			 invalMessages, msglist->num_bytes);
		if (!invalMessages)
		{
			elog(LOG, "pg null message");
			/*
			 * This is a PG null value for the messages column in the
			 * pg_yb_invalidation_message table. We will need catalog
			 * cache refresh in this case because we failed to generate
			 * or get the invalidation messages. For example, in PITR
			 * restore, we only increment the catalog version without
			 * generating a list of invalidation messages.
			 */
			return false;
		}

		/*
		 * If msglist->num_bytes is 0, this is a PG empty string '' which
		 * is a special case where we only update pg_yb_catalog_version
		 * table to just bump up the catalog version without executing any
		 * DDL to change any of the PG catalog state. Because in this case
		 * there is no catalog change at all and we consider this case as
		 * successfully applied.
		 */
		if (msglist->num_bytes == 0)
		{
			elog(LOG, "empty string message");
			continue;
		}

		/*
		 * Sanity check if the list of messages were generated by a PG backend
		 * from a different release where the sizeof SharedInvalidationMessage
		 * has changed, we need catalog cache refresh.
		 */
		if (msglist->num_bytes % sizeof(SharedInvalidationMessage) != 0)
		{
			elog(WARNING, "size of SharedInvalidationMessage mismatch");
			return false;
		}

		size_t		nmsgs = msglist->num_bytes / sizeof(SharedInvalidationMessage);

		if (log_min_messages[MyBackendType] <= DEBUG1 || yb_debug_log_catcache_events)
			YbLogInvalidationMessages(invalMessages, nmsgs);
		for (size_t i = 0; i < nmsgs; ++i)
			/*
			 * If the message cannot be applied, we need catalog cache refresh.
			 */
			if (!YbCanApplyMessage(invalMessages + i))
				return false;
	}
	return true;
}

/*
 * Hand the result of applying invalidation messages to pggate. The messages set
 * NeedInvalidateAllTableCache when one of them could not be narrowed to a relation, so a caller
 * must clear that flag with YbResetNeedInvalidateAllTableCache() before it applies them and call
 * this after -- the pairing spans the apply, and both callers are in other files.
 */
void
YbUpdatePggateTableCacheAfterApply(void)
{
	if (!yb_enable_invalidate_table_cache_entry || YbGetNeedInvalidateAllTableCache())
	{
		elog(LOG, "calling YBCPgInvalidateCache");
		HandleYBStatus(YBCPgInvalidateCache(YbGetCatalogCacheVersion()));
	}
	else
		HandleYBStatus(YBCPgUpdateTableCacheMinVersion(YbGetCatalogCacheVersion()));
}

bool
YbApplyInvalidationMessages(YbcCatalogMessageLists *message_lists)
{
	if (!YbCanApplyInvalidationMessages(message_lists))
		return false;

	pid_t		mypid = getpid();

	for (YbcCatalogMessageList *msglist = message_lists->message_lists;
		 msglist < message_lists->message_lists + message_lists->num_lists;
		 ++msglist)
	{
		SharedInvalidationMessage *invalMessages =
			(SharedInvalidationMessage *) msglist->message_list;
		size_t		nmsgs = msglist->num_bytes / sizeof(SharedInvalidationMessage);

		for (SharedInvalidationMessage *msg = invalMessages;
			 msg < invalMessages + nmsgs; ++msg)
		{
			if (msg->id >= SysCacheSize)
			{
				/*
				 * This represents a message to invalidate a new catcache from
				 * a newer release that does not exist in this backend.
				 */
				elog(WARNING, "skip non-existent catcache %d", msg->id);
				continue;
			}

			/*
			 * Set yb_sender_pid to mypid because LocalExecuteInvalidationMessage
			 * can only apply a message when its yb_sender_pid indicates that it
			 * is sent by this process.
			 */
			msg->yb_header.yb_sender_pid = mypid;
			LocalExecuteInvalidationMessage(msg);
		}
	}
	return true;
}

bool
YbInvalidationMessagesTableExists()
{
	static bool cached_invalidation_messages_table_exists = false;

	if (cached_invalidation_messages_table_exists)
		return true;
	HandleYBStatus(YBCPgTableExists(Template1DbOid,
									YbInvalidationMessagesRelationId,
									&cached_invalidation_messages_table_exists));
	return cached_invalidation_messages_table_exists;
}

bool		yb_is_calling_internal_sql_for_ddl = false;
char *
YbGetPotentiallyHiddenOidText(Oid oid)
{
	if (*YBCGetGFlags()->TEST_hide_details_for_pg_regress)
		return "<oid_hidden_for_pg_regress>";
	else
	{
		char	   *oid_text = palloc(11 * sizeof(char));

		sprintf(oid_text, "%u", oid);
		/*
		 * It is expected the caller uses this string in an error message, so
		 * the palloc'd memory will get freed via memory context free.
		 */
		return oid_text;
	}
}

bool
YbRefreshMatviewInPlace()
{
	return yb_refresh_matview_in_place ||
		YBCPgYsqlMajorVersionUpgradeInProgress();
}

static bool
YbHasDdlMadeChanges()
{
	return YBCPgHasWriteOperationsInDdlTxnMode() ||
		ddl_transaction_state.current_stmt_node_tag == T_TransactionStmt ||
		ddl_transaction_state.force_send_inval_messages;
}

void
YbForceSendInvalMessages()
{
	ddl_transaction_state.force_send_inval_messages = true;
}

/*
 * Scale the ru_maxrss value according to the platform.
 * On Linux, the maxrss is in kilobytes.
 * On OSX, the maxrss is in bytes and scale it to kilobytes.
 * https://www.manpagez.com/man/2/getrusage/osx-10.12.3.php
 */
static long
scale_rss_to_kb(long maxrss)
{
#ifdef __APPLE__
	maxrss = maxrss / 1024;
#endif
	return maxrss;
}

long
YbGetPeakRssKb()
{
	struct rusage r;

	getrusage(RUSAGE_SELF, &r);
	return scale_rss_to_kb(r.ru_maxrss);
}

bool
YbIsAnyDependentGeneratedColPK(Relation rel, AttrNumber attnum)
{
	AttrNumber	offset = YBGetFirstLowInvalidAttributeNumber(rel);
	Bitmapset  *target_cols = bms_make_singleton(attnum - offset);
	Bitmapset  *dependent_generated_cols =
		get_dependent_generated_columns(NULL /* root */ , 0 /* rti */ ,
										target_cols,
										NULL /* yb_generated_cols_source */ ,
										rel);
	int			bms_index = -1;

	while ((bms_index = bms_next_member(dependent_generated_cols, bms_index)) >= 0)
	{
		AttrNumber	dependent_attnum = bms_index + offset;

		if (YbIsAttrPrimaryKeyColumn(rel, dependent_attnum))
			return true;
	}
	bms_free(dependent_generated_cols);
	bms_free(target_cols);

	return false;
}

bool
YbCheckTserverResponseCacheForAuthGflags()
{
	/*
	 * Do not use tserver cache if we do not have incremental catalog cache
	 * refresh because the cost of global-impact DDLs (which is needed to
	 * use tserver cache for auth processing) is too high.
	 */
	return
		*YBCGetGFlags()->ysql_enable_read_request_caching &&
		*YBCGetGFlags()->ysql_enable_read_request_cache_for_connection_auth &&
		yb_enable_invalidation_messages;
}

/*
 * Decide whether the current backend should serve its connection-auth catalog
 * prefetch (pg_authid, pg_database, ...) from the tserver response cache.
 *
 * Treats connection manager auth backends and regular backends uniformly:
 * when ysql_enable_read_request_cache_for_connection_auth is set (and the
 * response cache + invalidation messages are available), both serve the
 * prefetch from cache. Login profiles disable the cache because
 * pg_yb_role_profile is written during login without bumping the catalog
 * version (the cache would go stale); such backends fall back to the
 * no-cache prefetch.
 *
 * Note this only governs the connection-auth prefetch. After authentication
 * the backend still resolves the latest master catalog version and rebuilds
 * its full catalog cache (and the shared relcache init file) from fresh data
 * in RelationCacheInitializePhase3, so only the per-connection authentication
 * lookup is served from the (version-keyed) cache.
 */
bool
YbUseTserverResponseCacheForAuth(uint64_t shared_catalog_version)
{
	if (!YbCheckTserverResponseCacheForAuthGflags())
		return false;

	/*
	 * initdb and major-version-upgrade catalog restore run DDLs that do not
	 * increment the catalog version, so cached responses could go stale -- the
	 * same reason YbRunWithPrefetcher does not use the response cache for them.
	 */
	if (YBCIsInitDbModeEnvVarSet() || IsBinaryUpgrade)
		return false;

	if (*YBCGetGFlags()->ysql_enable_profile && YbLoginProfileCatalogsExist)
		return false;

	if (shared_catalog_version == YB_CATCACHE_VERSION_UNINITIALIZED)
		return false;

	return true;
}

bool
YbCatalogPreloadRequired()
{
	return YbNeedAdditionalCatalogTables() || !*YBCGetGFlags()->ysql_use_relcache_file;
}

bool
YbUseMinimalCatalogCachesPreload()
{
	YbInternalConnKind kind;

	if (*YBCGetGFlags()->ysql_minimal_catalog_caches_preload)
		return true;
	if (YbNeedAdditionalCatalogTables())
		return false;
	/*
	 * Per-kind preload behavior comes from the registry (yb_internal_conn.h).
	 * Only kinds whose descriptor sets use_minimal_preload = true (e.g. the
	 * relcache-init builder) run with minimal preload; the rest preload
	 * normally even though they are tserver-owned internal connections.
	 */
	kind = YbLookupInternalConnKindByBackendType(MyBackendType);
	return kind != YB_INTERNAL_CONN_KIND_NONE &&
		YbInternalConnKindDescriptors[kind].use_minimal_preload;
}

/* Comparison function for sorting strings in a List */
static int
string_list_compare(const ListCell *a, const ListCell *b)
{
	return strcmp((char *) lfirst(a), (char *) lfirst(b));
}

/*
 * Returns the metadata for all tablets in the cluster.
 * The returned data structure is a row type with the following columns:
 * - tablet_id: text
 * - object_uuid: text
 * - oid: oid (stable pg_class.oid for YSQL tables, NULL otherwise)
 * - namespace: text
 * - object_name: text
 * - type: text
 * - start_hash_code: int32
 * - end_hash_code: int32
 * - leader: text
 * - replicas: text[]
 * - start_range: text
 * - end_range: text
 * - tablet_attrs: json
 * - tablet_state: text
 *
 * For hash-partitioned tables (primary key contains at least one HASH column),
 * start_hash_code (inclusive) and end_hash_code (exclusive) contain the
 * partition bounds, while start_range and end_range are NULL. This includes
 * tables with composite (HASH, ASC) primary keys -- only the hash boundaries
 * are reported; the range component is not currently surfaced.
 * For purely range-partitioned tables, start_hash_code and end_hash_code are
 * NULL, and start_range/end_range contain the decoded range partition key
 * boundaries.
 * Leader is provided as a separate column for simpler querying.
 * tablet_attrs is a json object with tablet leader disk size fields when
 * available: sst_bytes, wal_bytes, uncompressed_sst_bytes, total_bytes
 * (sst+wal), and optionally vector_index_bytes. NULL when sizes are
 * unavailable or the row is privilege-masked.
 */
Datum
yb_get_tablet_metadata(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	TupleDesc	tupdesc;
	Tuplestorestate *tupstore;
	MemoryContext per_query_ctx;
	MemoryContext oldcontext;
	int ncols = YbGetNumberOfFunctionOutputColumns(F_YB_GET_TABLET_METADATA);

	/* check to see if caller supports us returning a tuplestore */
	if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("set-valued function called in context that "
						"cannot accept a set")));

	if (!(rsinfo->allowedModes & SFRM_Materialize))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("materialize mode required, but it is not "
						"allowed in this context")));

	/*
	 * Switch context to construct returned data structures and store
	 * returned values from tserver.
	 */
	per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
	oldcontext = MemoryContextSwitchTo(per_query_ctx);

	/* Build a tuple descriptor */
	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		ereport(ERROR,
				(errmsg("return type must be a row type")));

	tupstore = tuplestore_begin_heap(true, false, work_mem);
	rsinfo->returnMode = SFRM_Materialize;
	rsinfo->setResult = tupstore;
	rsinfo->setDesc = tupdesc;

	/*
	 * Privilege gating: superusers and yb_db_admin members see real values
	 * for every row. Other roles see real values only for rows whose table
	 * lives in the current database and on which they hold SELECT (checked
	 * per row below). The system 'transactions' tablet is always shown.
	 */
	const Oid	caller_uid = GetUserId();
	const bool	is_privileged = superuser() || IsYbDbAdminUser(caller_uid);
	const char *current_db = is_privileged ? NULL : get_database_name(MyDatabaseId);
	static const char *const masked_placeholder = "<insufficient privilege>";

	YbcPgGlobalTabletsDescriptor *tablets = NULL;
	size_t		num_tablets = 0;

	HandleYBStatus(YBCTabletsMetadata(&tablets, &num_tablets));

	for (int i = 0; i < num_tablets; ++i)
	{
		YbcPgGlobalTabletsDescriptor *tablet = (YbcPgGlobalTabletsDescriptor *) tablets + i;
		YbcPgTabletsDescriptor *tablet_descriptor = &tablet->tablet_descriptor;
		Datum		values[ncols];
		bool		nulls[ncols];

		memset(values, 0, sizeof(values));
		memset(nulls, 0, sizeof(nulls));

		/*
		 * Decide whether this row's sensitive columns (relname and the range
		 * bounds) should show real values or the masked placeholder. Always
		 * unmasked for superusers and yb_db_admin members; for other users,
		 * only when the row belongs to the current database and the user
		 * holds SELECT on the underlying relation. The system 'transactions'
		 * tablet is exempt -- its name is fixed and non-sensitive.
		 *
		 * YCQL and system tablets (other than 'transactions') are always
		 * masked for unprivileged users: the type gate (table_type == "YSQL")
		 * ensures they never enter the OID/ACL check branch, so show_real
		 * stays false.
		 */
		Oid			pg_table_oid = tablet->pg_table_oid;
		bool		show_real = is_privileged;

		if (!is_privileged)
		{
			/*
			 * Pass a non-NULL is_missing so a rewritten or orphaned relation (a
			 * valid-looking OID with no live pg_class row) returns ACLCHECK_NO_PRIV
			 * and gets masked, instead of erroring out the whole view query.
			 */
			bool		acl_is_missing = false;

			if (strcmp(tablet_descriptor->namespace_name, "system") == 0 &&
				strcmp(tablet_descriptor->table_name, "transactions") == 0)
			{
				show_real = true;
			}
			else if (current_db != NULL &&
					 strcmp(tablet_descriptor->table_type, "YSQL") == 0 &&
					 strcmp(tablet_descriptor->namespace_name, current_db) == 0 &&
					 OidIsValid(pg_table_oid) &&
					 pg_class_aclcheck_ext(pg_table_oid, caller_uid, ACL_SELECT,
										   &acl_is_missing) == ACLCHECK_OK)
			{
				show_real = true;
			}
		}

		values[0] = CStringGetTextDatum(tablet_descriptor->tablet_id);
		values[1] = CStringGetTextDatum(tablet_descriptor->table_id);

		/*
		 * The stable PG table oid is computed by the master, which handles
		 * table rewrites (where relfilenode diverges from the oid). It is
		 * InvalidOid for non-YSQL tables and colocation parents, which surface
		 * as NULL.
		 */
		if (OidIsValid(tablet->pg_table_oid))
			values[2] = ObjectIdGetDatum(tablet->pg_table_oid);
		else
			nulls[2] = true;

		values[3] = CStringGetTextDatum(tablet_descriptor->namespace_name);
		values[4] = CStringGetTextDatum(show_real
										? tablet_descriptor->table_name
										: masked_placeholder);
		values[5] = CStringGetTextDatum(tablet_descriptor->table_type);

		if (tablet->is_hash_partitioned)
		{
			values[6] =
				Int32GetDatum(YBCDecodeMultiColumnHashLeftBound(tablet_descriptor->partition_key_start,
																tablet_descriptor->partition_key_start_len));	/* start_hash is
																												 * inclusive */
			values[7] =
				Int32GetDatum(YBCDecodeMultiColumnHashRightBound(tablet_descriptor->partition_key_end,
																 tablet_descriptor->partition_key_end_len) + 1);	/* end_hash is exclusive */
			nulls[10] = true;
			nulls[11] = true;
		}
		else
		{
			nulls[6] = true;
			nulls[7] = true;

			if (!show_real && OidIsValid(pg_table_oid))
			{
				/*
				 * Valid table but the caller lacks privilege: mask both
				 * range bounds uniformly -- including edge tablets whose
				 * value would have been NULL -- to prevent leaking the
				 * table's tablet count and edge positions.
				 */
				values[10] = CStringGetTextDatum(masked_placeholder);
				nulls[10] = false;
				values[11] = CStringGetTextDatum(masked_placeholder);
				nulls[11] = false;
			}
			else if (show_real)
			{
				char	   *start_range =
					YBCDecodeRangePartitionKey(tablet_descriptor->partition_key_start,
											   tablet_descriptor->partition_key_start_len);
				if (start_range != NULL)
				{
					values[10] = CStringGetTextDatum(start_range);
					pfree(start_range);
				}
				else
					nulls[10] = true;

				char	   *end_range =
					YBCDecodeRangePartitionKey(tablet_descriptor->partition_key_end,
											   tablet_descriptor->partition_key_end_len);
				if (end_range != NULL)
				{
					values[11] = CStringGetTextDatum(end_range);
					pfree(end_range);
				}
				else
					nulls[11] = true;
			}
			else
			{
				/*
				 * InvalidOid (e.g. colocation parent): no meaningful
				 * partition bounds exist to mask, so leave ranges NULL.
				 */
				nulls[10] = true;
				nulls[11] = true;
			}
		}

		/* Convert replicas array to PostgreSQL text array */
		if (tablet->replicas_count > 0)
		{
			Assert(tablet->replicas != NULL);

			/* The last replica is the leader. */
			values[8] = CStringGetTextDatum(tablet->replicas[tablet->replicas_count - 1]);

			/* Convert char ** to List * */
			List	   *replicas_list = NIL;

			for (size_t idx = 0; idx < tablet->replicas_count; idx++)
				replicas_list = lappend(replicas_list, (char *) tablet->replicas[idx]);

			/*
			 * Sort the list lexicographically for consistency, so that all rows
			 * with same replicas have same entries.
			 */
			list_sort(replicas_list, string_list_compare);
			values[9] = PointerGetDatum(strlist_to_textarray(replicas_list));
		}
		else
		{
			nulls[8] = true;
			nulls[9] = true;
		}

		/*
		 * tablet_attrs: leader SST/WAL sizes. Omit when privilege-masked or
		 * when master did not report drive info for the leader.
		 */
		if (show_real && tablet->has_disk_size)
		{
			char		attrs_buf[256];
			int64		total_bytes =
				tablet->sst_files_disk_size + tablet->wal_files_disk_size;

			if (tablet->vector_index_disk_size > 0)
			{
				snprintf(attrs_buf, sizeof(attrs_buf),
						 "{\"sst_bytes\":%lld,\"wal_bytes\":%lld,"
						 "\"uncompressed_sst_bytes\":%lld,\"total_bytes\":%lld,"
						 "\"vector_index_bytes\":%lld}",
						 (long long) tablet->sst_files_disk_size,
						 (long long) tablet->wal_files_disk_size,
						 (long long) tablet->uncompressed_sst_files_disk_size,
						 (long long) total_bytes,
						 (long long) tablet->vector_index_disk_size);
			}
			else
			{
				snprintf(attrs_buf, sizeof(attrs_buf),
						 "{\"sst_bytes\":%lld,\"wal_bytes\":%lld,"
						 "\"uncompressed_sst_bytes\":%lld,\"total_bytes\":%lld}",
						 (long long) tablet->sst_files_disk_size,
						 (long long) tablet->wal_files_disk_size,
						 (long long) tablet->uncompressed_sst_files_disk_size,
						 (long long) total_bytes);
			}
			values[12] = DirectFunctionCall1(json_in, CStringGetDatum(attrs_buf));
		}
		else
			nulls[12] = true;

		if (tablet->tablet_state)
			values[13] = CStringGetTextDatum(tablet->tablet_state);
		else
			nulls[13] = true;

		tuplestore_putvalues(tupstore, tupdesc, values, nulls);
	}

	MemoryContextSwitchTo(oldcontext);
	return (Datum) 0;
}

typedef struct
{
	Oid			docdb_oid;		/* hash key; must be first */
	Oid			relid;
} YbDocdbOidToRelidEntry;

/*
 * Map from docdb oid (relfilenode, or original oid for mapped catalogs) to
 * pg_class.oid. Caller must hash_destroy the result.
 */
static HTAB *
yb_build_docdb_oid_to_relid_map(void)
{
	HASHCTL		hash_ctl;
	HTAB	   *map;
	Relation	pg_class;
	SysScanDesc scan;
	HeapTuple	tuple;

	MemSet(&hash_ctl, 0, sizeof(hash_ctl));
	hash_ctl.keysize = sizeof(Oid);
	hash_ctl.entrysize = sizeof(YbDocdbOidToRelidEntry);
	hash_ctl.hcxt = CurrentMemoryContext;
	map = hash_create("yb_stat_auto_analyze docdb oid map",
					  1024,
					  &hash_ctl,
					  HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

	pg_class = table_open(RelationRelationId, AccessShareLock);
	scan = systable_beginscan(pg_class, InvalidOid, false, NULL, 0, NULL);
	while (HeapTupleIsValid(tuple = systable_getnext(scan)))
	{
		Form_pg_class classform = (Form_pg_class) GETSTRUCT(tuple);
		YbDocdbOidToRelidEntry *entry;
		Oid			docdb_oid = OidIsValid(classform->relfilenode)
			? classform->relfilenode
			: classform->oid;

		entry = hash_search(map, &docdb_oid, HASH_ENTER, NULL);
		entry->relid = classform->oid;
	}
	systable_endscan(scan);
	table_close(pg_class, AccessShareLock);

	return map;
}

Datum
yb_stat_auto_analyze(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	int			i;
	HTAB	   *docdb_oid_map;

#define YB_AUTO_ANALYZE_TABLE_COLS 5

	InitMaterializedSRF(fcinfo, 0);
	YbcAutoAnalyzeInfo *auto_analyze_info = NULL;
	size_t		num_rows = 0;

	HandleYBStatus(YBCQueryAutoAnalyze(MyDatabaseId, &auto_analyze_info, &num_rows));

	docdb_oid_map = yb_build_docdb_oid_to_relid_map();

	for (i = 0; i < num_rows; ++i)
	{
		YbcAutoAnalyzeInfo *row_info = (YbcAutoAnalyzeInfo *) auto_analyze_info + i;
		YbDocdbOidToRelidEntry *entry;
		Relation	rel;
		Datum		values[YB_AUTO_ANALYZE_TABLE_COLS];
		bool		nulls[YB_AUTO_ANALYZE_TABLE_COLS];

		memset(values, 0, sizeof(values));
		memset(nulls, 0, sizeof(nulls));

		/*
		 * We may temporarily have stale YCQL rows corresponding to older
		 * DocDB oids for this table; skip them.
		 */
		entry = hash_search(docdb_oid_map, &row_info->table_oid, HASH_FIND,
							NULL);
		if (!entry)
			continue;

		rel = RelationIdGetRelation(entry->relid);
		if (!RelationIsValid(rel))
			continue;
		values[0] = ObjectIdGetDatum(entry->relid);
		values[1] = CStringGetTextDatum(get_namespace_name(RelationGetNamespace(rel)));
		values[2] = CStringGetTextDatum(RelationGetRelationName(rel));
		values[3] = UInt64GetDatum(row_info->mutations);
		if (strlen(row_info->last_analyze_info))
		{
			values[4] = DirectFunctionCall1(jsonb_in, CStringGetDatum(row_info->last_analyze_info));
		}
		else
		{
			nulls[4] = true;
		}

		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
		RelationClose(rel);
	}

	hash_destroy(docdb_oid_map);

#undef YB_AUTO_ANALYZE_TABLE_COLS

	return (Datum) 0;
}

/*
 * Return the tablet ID that would contain the row identified by the given
 * key values. Supports both same-database and cross-database lookups.
 *
 * Table and database are identified by OID and name; key/row values are
 * validated and encoded into a partition key in the pggate layer, then the
 * tserver looks up the tablet containing that partition key.
 *
 * Arguments:
 *   db_name   - name of the database containing the table
 *   table_oid - OID of the table (in the target database)
 *   row_values - record of key column values (PK columns only, or full row)
 *
 * Returns: tablet ID as text (hex string).
 */
Datum
yb_get_tablet_for_key(PG_FUNCTION_ARGS)
{
	char	   *db_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
	Oid			table_oid = PG_GETARG_OID(1);
	Oid			db_oid = get_database_oid(db_name, false);

	HeapTupleHeader rec = PG_GETARG_HEAPTUPLEHEADER(2);
	Oid			tupType = HeapTupleHeaderGetTypeId(rec);
	int32		tupTypmod = HeapTupleHeaderGetTypMod(rec);
	TupleDesc	rec_tupdesc = lookup_rowtype_tupdesc(tupType, tupTypmod);
	int			num_rec_cols = rec_tupdesc->natts;

	if (num_rec_cols == 0)
	{
		ReleaseTupleDesc(rec_tupdesc);
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("at least one key column value is required for yb_get_tablet_for_key")));
	}

	/* Deform the tuple to get values and nulls. */
	HeapTupleData tuple;
	tuple.t_len = HeapTupleHeaderGetDatumLength(rec);
	ItemPointerSetInvalid(&tuple.t_self);
	tuple.t_tableOid = InvalidOid;
	tuple.t_data = rec;

	Datum	   *values = (Datum *) palloc(num_rec_cols * sizeof(Datum));
	bool	   *nulls = (bool *) palloc(num_rec_cols * sizeof(bool));
	heap_deform_tuple(&tuple, rec_tupdesc, values, nulls);

	/* Build key values array to pass to pggate (validates, encodes). */
	YbcPgKeyValue *key_values = (YbcPgKeyValue *) palloc(num_rec_cols * sizeof(YbcPgKeyValue));

	for (int i = 0; i < num_rec_cols; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(rec_tupdesc, i);
		Oid			type_oid = attr->atttypid;

		/* UNKNOWNOID values are stored as cstrings; convert to text datum. */
		if (type_oid == UNKNOWNOID && !nulls[i])
		{
			values[i] = CStringGetTextDatum(DatumGetCString(values[i]));
			type_oid = TEXTOID;
		}

		key_values[i].type_entity = YBCPgFindTypeEntity(type_oid);
		key_values[i].datum = values[i];
		key_values[i].is_null = nulls[i];
	}

	pfree(values);
	pfree(nulls);
	ReleaseTupleDesc(rec_tupdesc);

	/* Pggate validates key values, encodes the partition key. */
	const char *tablet_id = NULL;
	HandleYBStatus(YBCGetTabletForKey(db_oid, table_oid, key_values, num_rec_cols, &tablet_id));

	pfree(key_values);
	Assert(tablet_id != NULL);

	PG_RETURN_TEXT_P(cstring_to_text(tablet_id));
}

YbcPgStatement
YbNewSample(Relation rel,
			int targrows,
			double rstate_w,
			uint64_t rand_state_s0,
			uint64_t rand_state_s1)
{
	YbcPgStatement result = NULL;
	HandleYBStatus(YBCPgNewSample(YBCGetDatabaseOid(rel), YbGetRelfileNodeId(rel),
								  YbBuildTableLocalityInfo(rel), YbGetSkipIntentsOptimizationInfoRead(rel),
								  targrows, rstate_w, rand_state_s0,
								  rand_state_s1, &result));
	return result;
}

YbcPgStatement
YbNewSelect(Relation rel, const YbcPgPrepareParameters *prepare_params)
{
	YbcPgStatement result = NULL;
	HandleYBStatus(YBCPgNewSelect(YBCGetDatabaseOid(rel), YbGetRelfileNodeId(rel), prepare_params,
								  YbBuildTableLocalityInfo(rel),
								  YbGetSkipIntentsOptimizationInfoRead(rel), &result));
	return result;
}

YbcPgStatement
YbNewUpdateForDb(Oid db_oid, Relation rel, YbcPgTransactionSetting transaction_setting)
{
	YbcPgStatement result = NULL;
	HandleYBStatus(YBCPgNewUpdate(db_oid, YbGetRelfileNodeId(rel),
								  YbBuildTableLocalityInfo(rel), transaction_setting,
								  YbGetSkipIntentsOptimizationInfoWrite(rel), &result));
	return result;
}

YbcPgStatement
YbNewUpdate(Relation rel, YbcPgTransactionSetting transaction_setting)
{
	return YbNewUpdateForDb(YBCGetDatabaseOid(rel), rel, transaction_setting);
}

YbcPgStatement
YbNewDelete(Relation rel, YbcPgTransactionSetting transaction_setting)
{
	YbcPgStatement result = NULL;
	HandleYBStatus(YBCPgNewDelete(YBCGetDatabaseOid(rel), YbGetRelfileNodeId(rel),
								  YbBuildTableLocalityInfo(rel), transaction_setting,
								  YbGetSkipIntentsOptimizationInfoWrite(rel), &result));
	return result;
}

YbcPgStatement
YbNewInsertForDb(Oid db_oid, Relation rel, YbcPgTransactionSetting transaction_setting)
{
	YbcPgStatement result = NULL;
	HandleYBStatus(YBCPgNewInsert(db_oid, YbGetRelfileNodeId(rel),
								  YbBuildTableLocalityInfo(rel), transaction_setting,
								  YbGetSkipIntentsOptimizationInfoWrite(rel), &result));
	return result;
}

YbcPgStatement
YbNewInsert(Relation rel, YbcPgTransactionSetting transaction_setting)
{
	return YbNewInsertForDb(YBCGetDatabaseOid(rel), rel, transaction_setting);
}

extern YbcPgStatement
YbNewInsertBlock(Relation rel, YbcPgTransactionSetting transaction_setting)
{
	YbcPgStatement result = NULL;
	HandleYBStatus(YBCPgNewInsertBlock(YBCGetDatabaseOid(rel), YbGetRelfileNodeId(rel),
									   YbBuildTableLocalityInfo(rel), transaction_setting,
									   YbGetSkipIntentsOptimizationInfoWrite(rel), &result));
	return result;
}

static YbcStatus
YbNewTruncateColocatedImpl(Relation rel, YbcPgTransactionSetting transaction_setting,
						   YbcPgStatement *result)
{
	return YBCPgNewTruncateColocated(YBCGetDatabaseOid(rel), YbGetRelfileNodeId(rel),
									 YbBuildTableLocalityInfo(rel), transaction_setting, result);
}

YbcPgStatement
YbNewTruncateColocated(Relation rel, YbcPgTransactionSetting transaction_setting)
{
	YbcPgStatement result = NULL;
	HandleYBStatus(YbNewTruncateColocatedImpl(rel, transaction_setting, &result));
	return result;
}

YbcPgStatement
YbNewTruncateColocatedIgnoreNotFound(Relation rel, YbcPgTransactionSetting transaction_setting)
{
	bool not_found = false;
	YbcPgStatement result = NULL;
	HandleYBStatusIgnoreNotFound(YbNewTruncateColocatedImpl(rel, transaction_setting, &result),
								 &not_found);
	return not_found ? NULL : result;
}

/*
 * Check yb_test_fail_next_ddl and trigger the appropriate error if set.
 * 0 = disabled, 1 = ERROR, 2 = FATAL, 3 = PANIC, 4 = crash, 5 = conflict,
 * 6 = deadlock, all raised at the start of YBCommitTransactionContainingDDL.
 * 7 = conflict and 8 = deadlock are raised just before the commit RPC
 * (before_commit_rpc), standing in for an error from that RPC.
 * Resets to 0 after triggering.
 */
static void
yb_maybe_test_fail_ddl(bool before_commit_rpc)
{
	int fail_mode = yb_test_fail_next_ddl;
	bool		commit_rpc_mode = (fail_mode == 7 || fail_mode == 8);

	if (fail_mode == 0 || commit_rpc_mode != before_commit_rpc)
		return;
	yb_test_fail_next_ddl = 0;
	if (YbIsClientYsqlConnMgr())
		YbSendParameterStatusForConnectionManager("yb_test_fail_next_ddl", "0");

	switch (fail_mode)
	{
		case 1:
			elog(ERROR, "Failed DDL operation as requested");
			break;
		case 2:
			elog(FATAL, "FATAL on DDL as requested");
			break;
		case 3:
			elog(PANIC, "PANIC on DDL as requested");
			break;
		case 4:
			{
				/* Intentional null pointer dereference for crash testing */
				volatile int *null_ptr = NULL;
				*null_ptr = 0;
				break;
			}
		case 5:
			ereport(ERROR,
					(errcode(ERRCODE_YB_TXN_CONFLICT),
					 errmsg("failed DDL operation with conflict as requested")));
			break;
		case 6:
			ereport(ERROR,
					(errcode(ERRCODE_YB_DEADLOCK),
					 errmsg("failed DDL operation with deadlock as requested")));
			break;
		case 7:
			ereport(ERROR,
					(errcode(ERRCODE_YB_TXN_CONFLICT),
					 errmsg("failed DDL commit with conflict as requested")));
			break;
		case 8:
			ereport(ERROR,
					(errcode(ERRCODE_YB_DEADLOCK),
					 errmsg("failed DDL commit with deadlock as requested")));
			break;
		default:
			break;
	}
}

const char *
YbGetTraceparentResultErrmsg(YbTraceparentResult result)
{
	switch (result)
	{
		case YB_TRACEPARENT_OK:
			return NULL;
		case YB_TRACEPARENT_NO_COMMENT:
			return "no traceparent comment found";
		case YB_TRACEPARENT_NO_FIELD:
			return "no traceparent field found";
		case YB_TRACEPARENT_WRONG_SIZE:
			return "traceparent field doesn't have the correct size";
		case YB_TRACEPARENT_MISSING_OPEN_QUOTE:
			return "traceparent value missing opening quote";
		case YB_TRACEPARENT_MISSING_CLOSE_QUOTE:
			return "traceparent value missing closing quote";
	}

	Assert(false);
	return "unknown traceparent error";
}

/*
 * Extract the traceparent value from a W3C trace context string of the form
 * "traceparent='<55char>'".  On success, copies the 55-char traceparent into
 * traceparent_out and returns YB_TRACEPARENT_OK.
 */
YbTraceparentResult
YbGetTraceparentFromTraceContext(const char *trace_context, size_t trace_context_len,
								 char *traceparent_out)
{
	StaticAssertStmt(sizeof(YB_TRACEPARENT_KEY_PREFIX) - 1 == YB_TRACEPARENT_KEY_PREFIX_LEN,
					 "YB_TRACEPARENT_KEY_PREFIX_LEN must match YB_TRACEPARENT_KEY_PREFIX");

	const char *trace_context_end;
	const char *tp_start;
	const char *tp_end;

	trace_context_end = trace_context + trace_context_len;

	tp_start = memmem(trace_context, trace_context_len,
					  YB_TRACEPARENT_KEY_PREFIX, YB_TRACEPARENT_KEY_PREFIX_LEN);
	if (!tp_start)
		return YB_TRACEPARENT_NO_FIELD;

	tp_start += YB_TRACEPARENT_KEY_PREFIX_LEN;

	if (tp_start >= trace_context_end ||
		trace_context_end - tp_start < (2 * YB_TRACEPARENT_QUOTE_LEN) +
										YB_TRACEPARENT_VALUE_LEN)
		return YB_TRACEPARENT_WRONG_SIZE;

	if (*tp_start != '\'')
		return YB_TRACEPARENT_MISSING_OPEN_QUOTE;
	tp_start += YB_TRACEPARENT_QUOTE_LEN;

	tp_end = memchr(tp_start, '\'', trace_context_end - tp_start);
	if (!tp_end)
		return YB_TRACEPARENT_MISSING_CLOSE_QUOTE;

	if (tp_end - tp_start != YB_TRACEPARENT_VALUE_LEN)
		return YB_TRACEPARENT_WRONG_SIZE;

	memcpy(traceparent_out, tp_start, YB_TRACEPARENT_VALUE_LEN);
	traceparent_out[YB_TRACEPARENT_VALUE_LEN] = '\0';

	return YB_TRACEPARENT_OK;
}

/*
 * YbAddFederatedPartitionTserverUuid
 *		Record that the per-tserver child at 'rti' targets the tablet server
 *		identified by 'tserver_uuid'.
 *
 * The 'tserver_uuid' string is borrowed; the caller should ensure that it is
 * allocated in a memory context that lives at least as long as the planner state.
 *
 * The backing yb_tserver_uuids array on PlannerInfo is lazily allocated here,
 * so non-federated queries do not pay for it.  expand_planner_arrays() takes
 * care of growing it in lockstep with simple_rte_array.
 */
void
YbAddFederatedPartitionTserverUuid(PlannerInfo *root, Index rti,
								   const char *tserver_uuid)
{
	Assert(rti < root->simple_rel_array_size);

	if (root->yb_tserver_uuids == NULL)
		root->yb_tserver_uuids = (const char **)
			palloc0(sizeof(const char *) * root->simple_rel_array_size);

	root->yb_tserver_uuids[rti] = tserver_uuid;
}

/*
 * YbGetFederatedPartitionTserverUuid
 *		Look up the tablet server UUID previously recorded for 'rti', or
 *		return NULL if 'rti' is not a per-tserver federated child.
 */
const char *
YbGetFederatedPartitionTserverUuid(const PlannerInfo *root, Index rti)
{
	if (root->yb_tserver_uuids == NULL)
		return NULL;

	Assert(rti < root->simple_rel_array_size);
	return root->yb_tserver_uuids[rti];
}

/*
 * YbInvalidatePlannerRelcache -- test hook implementation for
 * yb_test_invalidate_relcache_in_planner.  Invalidates every base relation
 * and its index relcache entries on the given PlannerInfo so that
 * subsequent relation_open() calls rebuild fresh entries.
 */
void
YbInvalidatePlannerRelcache(PlannerInfo *root)
{
	Index		rti;

	for (rti = 1; rti < root->simple_rel_array_size; rti++)
	{
		RelOptInfo *brel = root->simple_rel_array[rti];
		RangeTblEntry *brte = root->simple_rte_array[rti];
		ListCell   *lc;

		if (brel == NULL)
			continue;

		/* Invalidate the base relation itself (if it's a real table). */
		if (brte != NULL && brte->rtekind == RTE_RELATION &&
			OidIsValid(brte->relid))
			RelationCacheInvalidateEntry(brte->relid);

		/* Invalidate each of its indexes. */
		foreach(lc, brel->indexlist)
		{
			IndexOptInfo *idx = (IndexOptInfo *) lfirst(lc);

			RelationCacheInvalidateEntry(idx->indexoid);
		}
	}
}

void
YbEnableSkipIntentsForNewTransaction()
{
	skip_intents_txn_state = (YbSkipIntentsTxnState){};
}

/* Copies the skip intents GUCs on first use; see YbSkipIntentsTxnState. */
static void
YbFixSkipIntentsGucs()
{
	if (skip_intents_txn_state.gucs_fixed)
		return;
	skip_intents_txn_state.gucs_fixed = true;
	skip_intents_txn_state.enabled = yb_enable_new_relation_fastpath_write;
	skip_intents_txn_state.in_txn_blocks =
		yb_enable_new_relation_fastpath_write_in_txn_blocks;
}

bool
YBHasSkippedIntentsWrite()
{
	return skip_intents_txn_state.has_skipped_write;
}

/*
 * Whether the relation is new in this transaction:
 * 1. rd_createSubid: The logical table was created in this txn.
 * 2. rd_firstRelfilelocatorSubid: The physical storage was swapped/created
 * in this txn (typical for ALTER TABLE / REINDEX). Do not use
 * rd_newRelfilelocatorSubid: rolling back a later swap in a savepoint resets it
 * even though the storage from the earlier swap is still in use.
 */
static bool
YbIsRelationNewInTxn(Relation rel)
{
	return rel->rd_createSubid != InvalidSubTransactionId ||
		rel->rd_firstRelfilelocatorSubid != InvalidSubTransactionId;
}

static bool
YbIsIndexedTableNewInTxn(Relation index)
{
	Relation	table = RelationIdGetRelation(index->rd_index->indrelid);
	bool		result;

	if (!RelationIsValid(table))
		return false;
	result = YbIsRelationNewInTxn(table);
	RelationClose(table);
	return result;
}

/*
 * Decides both halves of the skip intents optimization for one operation on rel. See
 * YbcPgSkipIntentsOptimizationInfo: the relation-static checks below decide
 * read_at_in_txn_limit and hold for the whole transaction, while the transaction-state checks
 * after them gate skip_intents alone and may disable the optimization for the rest of the
 * transaction.
 */
static YbcPgSkipIntentsOptimizationInfo
YbGetSkipIntentsOptimizationInfo(Relation rel, bool is_write)
{
	YbcPgSkipIntentsOptimizationInfo info = {0};

	if (!YbIsRelationNewInTxn(rel))
	{
		elog(DEBUG3, "Skip intents not applicable: relation %u was neither created nor swapped in this txn", rel->rd_id);
		return info;
	}

	if (rel->rd_id < FirstNormalObjectId)
	{
		elog(DEBUG3, "Skip intents not applicable: relation %u is a system catalog", rel->rd_id);
		return info;
	}

	/*
	 * Only now, so that catalog reads and other relations earlier in the
	 * transaction do not fix the GUC values before a SET that may still apply.
	 */
	YbFixSkipIntentsGucs();
	if (!skip_intents_txn_state.enabled)
		return info;

	if (YbIsTempRelation(rel))
	{
		elog(DEBUG2, "Skip intents not applicable: relation %u is a temporary relation", rel->rd_id);
		return info;
	}

	if (YbGetTableDistribution(rel) == YB_COLOCATED)
	{
		elog(DEBUG2, "Skip intents not applicable: relation %u is colocated", rel->rd_id);
		return info;
	}

	/*
	 * A read through an index takes its decision from the table (see YbNewSelect), so an index
	 * must not be written past the intents db unless its table is read at in_txn_limit too.
	 * Otherwise the rows of an index built on a table that existed before the transaction
	 * would be above the read time of the transaction's later statements.
	 *
	 * TODO(#38494): decide every read of an index from the index relation too, and drop this.
	 */
	if (rel->rd_rel->relkind == RELKIND_INDEX && !YbIsIndexedTableNewInTxn(rel))
	{
		elog(DEBUG2, "Skip intents not applicable: the table of index %u was neither created nor swapped in this txn", rel->rd_id);
		return info;
	}

	/*
	 * Only this transaction can write to the relation, and it may already have put rows in the
	 * regular db, so the read time has to account for them regardless of what the checks below
	 * decide about this particular operation.
	 */
	info.read_at_in_txn_limit = true;

	if (skip_intents_txn_state.disabled)
		return info;

	/*
	 * Serializable is the one isolation level restricted to top-level DDL. Its operations
	 * carry no read time and read at the latest time, so there is no read time to point at
	 * in_txn_limit. Nor is there an in_txn_limit to point it at, which
	 * leaves the Halloween problem open even without this optimization (#33802). Every
	 * other isolation level carries a read time that read_at_in_txn_limit moves, so it may
	 * run inside a transaction block.
	 */
	bool is_serializable = XactIsoLevel == XACT_SERIALIZABLE;
	bool top_level_only = !skip_intents_txn_state.in_txn_blocks || is_serializable;
	bool is_top_level = !IsTransactionBlock() &&
						GetCurrentTransactionNestLevel() == 1 &&
						YbGetTriggerDepth() == 0 &&
						!skip_intents_txn_state.has_seen_non_top_level;
	if (top_level_only)
	{
		if (!is_top_level)
		{
			elog(DEBUG1, "Disable skip intents due to non-toplevel ddl, "
						 "relation %u", rel->rd_id);
			skip_intents_txn_state.disabled = true;
			return info;
		}
		/*
		 * A top-level statement is the whole transaction, so nothing reads the relation
		 * after it. Here we assume that a top-level DDL (e.g. CREATE TABLE AS SELECT)
		 * never needs to read its own newly created table. Otherwise this optimization
		 * will not be valid in Serializable, which cannot read at the in_txn_limit.
		 */
	}

	/*
	 * Non-top-level work requires transactional DDL support. Only a transaction block can
	 * reach here with is_top_level false, so the GUC that allows it is known to be on.
	 */
	if (!is_top_level && !YBIsDdlTransactionBlockEnabled())
	{
		elog(DEBUG2, "Skip intents not applicable: relation %u requires transactional DDL support", rel->rd_id);
		return info;
	}

	/*
	 * Savepoints (internal/ external) requires the use of intents db: on ROLLBACK
	 * TO SAVEPOINT sp, all intents in the current transaction that have a
	 * SubTransactionId >= sp will be marked as aborted.
	 *
	 * Since writes to regular db can't be rolled back, so block the optimization if
	 * we have a sub-transaction.
	 *
	 * Note that we can still do the optimization if the only sub-transactions are
	 * those generated by internal read committed savepoints because statement-level
	 * retries are blocked if this optimization is active.
	 */
	if (GetCurrentSubTransactionId() > TopSubTransactionId &&
		YBTransactionContainsNonReadCommittedSavepoint(true /* skip_backward_compat_escape_hatch */ ))
	{
		elog(DEBUG1, "Disable skip intents due to savepoint on relation %u write", rel->rd_id);
		skip_intents_txn_state.disabled = true;
		return info;
	}

	if (is_write)
		skip_intents_txn_state.has_skipped_write = true;
	elog(DEBUG2, "Skipping intents db %s for relation %u",
		 is_write ? "write" : "read", rel->rd_id);
	info.skip_intents = true;
	return info;
}

YbcPgSkipIntentsOptimizationInfo
YbGetSkipIntentsOptimizationInfoWrite(Relation rel)
{
	return YbGetSkipIntentsOptimizationInfo(rel, true /* is_write */ );
}

/*
 * Rejects a function SET clause for the skip intents GUCs. The clause is
 * applied with PGC_S_SESSION each time the function is called, inside the
 * calling statement, where their check hooks refuse any change, so the function
 * could never be called. CREATE/ALTER FUNCTION ... SET validates each value
 * with PGC_S_TEST (GUCArrayAdd), which the hooks accept because ALTER
 * ROLE/DATABASE ... SET shares it. CREATE FUNCTION with check_function_bodies
 * on also applies the clause with PGC_S_SESSION while validating the body, but
 * not with it off, and ALTER FUNCTION never does, so the clause has to be
 * refused here instead.
 */
void
YbValidateFunctionSetItem(const VariableSetStmt *sstmt)
{
	if (sstmt->kind == VAR_SET_DEFAULT || sstmt->kind == VAR_RESET ||
		sstmt->kind == VAR_RESET_ALL)
		return;

	if (pg_strcasecmp(sstmt->name, "yb_enable_new_relation_fastpath_write") == 0 ||
		pg_strcasecmp(sstmt->name,
					  "yb_enable_new_relation_fastpath_write_in_txn_blocks") == 0)
		ereport(ERROR,
				(errcode(ERRCODE_CANT_CHANGE_RUNTIME_PARAM),
				 errmsg("parameter \"%s\" cannot be set in a function's SET clause",
						sstmt->name),
				 errdetail("The SET clause is applied inside the calling statement, "
						   "where %s cannot be changed.", sstmt->name)));
}

static YbcPgSkipIntentsOptimizationInfo
YbGetSkipIntentsOptimizationInfoRead(Relation rel)
{
	return YbGetSkipIntentsOptimizationInfo(rel, false /* is_write */ );
}

/* Session-level cache for YbDatabaseHasPublications(). */
static bool yb_publications_cache_valid = false;
static bool yb_database_has_publications = false;
static bool yb_publication_callback_registered = false;

static void
YbPublicationCacheCallback(Datum arg, int cacheid, uint32 hashvalue)
{
	yb_publications_cache_valid = false;
}

/*
 * Check whether pg_publication has any rows, indicating that publication-based
 * CDCSDK may be active in this database.  The result is cached at the session
 * level and invalidated via a syscache callback when publications change.
 */
static bool
YbDatabaseHasPublications(void)
{
	if (!yb_publication_callback_registered)
	{
		CacheRegisterSyscacheCallback(PUBLICATIONOID,
									  YbPublicationCacheCallback,
									  (Datum) 0);
		yb_publication_callback_registered = true;
	}

	if (!yb_publications_cache_valid)
	{
		Relation	rel;
		SysScanDesc scan;

		rel = table_open(PublicationRelationId, AccessShareLock);
		scan = systable_beginscan(rel, InvalidOid, false, NULL, 0, NULL);
		yb_database_has_publications =
			HeapTupleIsValid(systable_getnext(scan));
		systable_endscan(scan);
		table_close(rel, AccessShareLock);

		yb_publications_cache_valid = true;
	}

	return yb_database_has_publications;
}

void
YbMaybeDisableSkipIntentsForCDCSDK(Oid database_oid)
{
	YbFixSkipIntentsGucs();
	if (!skip_intents_txn_state.enabled)
		return;

	if (skip_intents_txn_state.disabled)
		return;

	/*
	 * Fast path: check if any publication exists in this database.  The result
	 * is session-cached and invalidated via syscache callback, so only the
	 * first call (or the first after a publication change) pays the scan cost.
	 *
	 * TODO(myang): Only disable skip intents if the database has a publication
	 * that replicates all tables (e.g. FOR ALL TABLES). Currently we disable it
	 * if *any* publication exists.
	 *
	 * TODO(#31768): Re-evaluate this with object locking enabled. We may need
	 * to take a conflicting object lock in CREATE TABLE and CREATE PUBLICATION
	 * to prevent race conditions. If object locking is off, we might miss disabling
	 * the optimization due to cache invalidation delays. We should also add validation
	 * in the stress test to ensure that no table has missing intents if a publication
	 * exists concurrently.
	 *
	 * The best scenario for both TODOs above is that we enhance CDC to work with
	 * skip intents optimization.
	 */
	if (YbDatabaseHasPublications())
	{
		elog(DEBUG1, "Disable skip intents: database %u has publications",
			 database_oid);
		skip_intents_txn_state.disabled = true;
		return;
	}

	/*
	 * No publications found.  If old-style namespace-level CDCSDK streams
	 * (without replication slots) may still exist, fall back to a master RPC.
	 */
	if (!*YBCGetGFlags()->ysql_cdcsdk_enable_old_namespace_streams)
		return;

	bool		is_namespace_part_of_xrepl = false;
	YbcStatus	status = YBCIsNamespacePartOfCDCSDK(database_oid,
												   &is_namespace_part_of_xrepl);
	if (status)
	{
		YBC_LOG_WARNING("YBCIsNamespacePartOfCDCSDK failed for database %u: %s. Conservatively disabling skip-intents.",
						database_oid, YBCMessageAsCString(status));
		skip_intents_txn_state.disabled = true;
		YBCFreeStatus(status);
		return;
	}

	if (is_namespace_part_of_xrepl)
	{
		elog(DEBUG1, "Disable skip intents: database %u has old-style "
			 "CDCSDK stream", database_oid);
		skip_intents_txn_state.disabled = true;
	}
}

void
YbHandleConflictError(Relation rel, LockWaitPolicy wait_policy)
{
	if (wait_policy == LockWaitError)
	{
		/*
		 * In case the user has specified NOWAIT, the intention is to error out
		 * immediately. If we raise ERRCODE_YB_TXN_CONFLICT, the statement might
		 * be retried by our retry logic in yb_attempt_to_restart_on_error().
		 */

		if (rel)
			ereport(ERROR,
					(errcode(ERRCODE_LOCK_NOT_AVAILABLE),
					 errmsg("could not obtain lock on row in relation \"%s\"",
							RelationGetRelationName(rel))));
		else
		{
			/*
			 * It is not expected that relation is null. Raise an error wihout
			 * relation name in release mode.
			 */
			Assert(false);
			ereport(ERROR,
					(errcode(ERRCODE_LOCK_NOT_AVAILABLE),
					 errmsg("could not obtain lock on row")));
		}
	}

	ereport(ERROR,
			(errcode(ERRCODE_YB_TXN_CONFLICT),
			 errmsg("could not serialize access due to concurrent update")));
}

static bool
YbIsExplicitRowLockConflict(YbcStatus status)
{
	Assert(status);
	const uint32_t err_code = YBCStatusPgsqlError(status);

	return err_code == ERRCODE_YB_TXN_CONFLICT || err_code == ERRCODE_YB_TXN_ABORTED;
}

void
HandleExplicitRowLockStatus(YbcPgExplicitRowLockStatus status)
{
	if (!(status.error_info.is_initialized && YbIsExplicitRowLockConflict(status.ybc_status)))
	{
		HandleYBStatus(status.ybc_status);
		return;
	}
	YBCFreeStatus(status.ybc_status);
	YbHandleConflictError((OidIsValid(status.error_info.conflicting_table_id) ?
						   RelationIdGetRelation(status.error_info.conflicting_table_id) :
						   NULL),
						   status.error_info.pg_wait_policy);
}

static int
YBCAdjustElevel(int elevel, YbcStatus status)
{
	return (elevel < FATAL && YBCStatusIsUnknownSession(status)) ? FATAL : elevel;
}

static YbStatusErrorData
YBCMakeStatusErrorData(YbcStatus status)
{
	const uint32_t pg_err_code = YBCStatusPgsqlError(status);
	YbStatusErrorData result = {};
	YbStatusErrorDataFormatText *msg = &result.msg;
	YbStatusErrorDataFormatText *detail = &result.detail;
	YbStatusErrorDataFormatText *detail_log = &result.detail_log;

	msg->fmt = YBCMessageAsCString(status);
	msg->args = YBCStatusArguments(status, &msg->nargs);

	elog(DEBUG2, "status_msg=%s pg_err_code=%d", msg->fmt, pg_err_code);

	switch (pg_err_code)
	{
		case ERRCODE_UNIQUE_VIOLATION:
			{
				const Oid	relation_oid = YBCStatusRelationOid(status);

				/*
				 * A status without a relation OID (e.g. an index backfill
				 * failure) already carries a full PG error message.
				 */
				if (!OidIsValid(relation_oid))
					break;
				*msg = (YbStatusErrorDataFormatText) {"duplicate key value violates unique constraint \"%s\"",
													   1, (const char **) palloc(sizeof(const char *))};
				(msg->args)[0] = FetchUniqueConstraintName(relation_oid);
				break;
			}
		case ERRCODE_YB_TXN_ABORTED:
			*detail = *msg;
			*msg = (YbStatusErrorDataFormatText) {"current transaction is expired or aborted"};
			break;
		case ERRCODE_YB_TXN_CONFLICT:
			*detail = *msg;
			*msg = (YbStatusErrorDataFormatText) {"could not serialize access due to concurrent update"};
			break;
		case ERRCODE_YB_RESTART_READ:
			/*
			 * Read restart errors occur when writes fall within the uncertianty
			 * interval [read_time, global_limit).
			 *
			 * Moreover, read_time can be less than the current time since it
			 * is picked as the docdb tablet's safe time as an optimization in
			 * some cases.
			 *
			 * As a consequence, read_time may be lower than the commit time of the
			 * previous transaction from the same session.
			 *
			 * In this case, a read restart error may be issued to move the read
			 * time past the commit time.
			 *
			 * To capture such cases, print the start time of the statement. This
			 * allows comparison between the start time and the original read time.
			 */
			*detail_log = *msg;
			detail_log->fmt = psprintf("%s, stmt_start_time: %s, txn_start_time: %s, iso:%d",
									   detail_log->fmt,
									   timestamptz_to_str(GetCurrentStatementStartTimestamp()),
									   timestamptz_to_str(GetCurrentTransactionStartTimestamp()),
									   XactIsoLevel);
			*msg = (YbStatusErrorDataFormatText) {"Restart read required"};
			break;
		case ERRCODE_YB_DEADLOCK:
			*detail = *msg;
			*msg = (YbStatusErrorDataFormatText) {"deadlock detected"};
			break;
		default:
			break;
	}
	YbcStatusErrorLocationInfo loc = YBCStatusErrorLocation(status);
	result.location = (YbStatusErrorDataErrorLocation) {loc.filename, loc.lineno, loc.funcname};
	return result;
}

void
HandleYBStatusAtErrorLevelImpl(YbcStatus status, int elevel, const char *text_domain,
							   const char *filename, int lineno, const char *funcname)
{
	Assert(status);
	const int adjusted_elevel = YBCAdjustElevel(elevel, status);
	if (adjusted_elevel >= ERROR)
	{
		/*
		 * Execution is going to be interrupted (adjusted_elevel >= ERROR) because of
		 * the error status, check for postgres interruptions first to prefer native postgres error
		 * over the error status.
		 */
		PG_TRY();
		{
			CHECK_FOR_INTERRUPTS();
		}
		PG_CATCH();
		{
			YBCFreeStatus(status);
			PG_RE_THROW();
		}
		PG_END_TRY();
	}
	if (errstart(adjusted_elevel, text_domain))
	{
		const uint32_t pg_err_code = YBCStatusPgsqlError(status);
		const YbStatusErrorData status_data = YBCMakeStatusErrorData(status);
		YBCFreeStatus(status);
		yb_errapply_yb_status(&status_data, 1);
		errcode(pg_err_code);
		errhidecontext(true);
		if (yb_debug_log_docdb_error_backtrace)
			errbacktrace();
		errfinish(filename, lineno, funcname);
		if (adjusted_elevel >= ERROR)
			pg_unreachable();
	}
	else
		YBCFreeStatus(status);
}

Oid
YbGetFederatedForeignTableBackingRelid(Oid ft_relid)
{
	ListCell   *lc;
	char	   *schema_name = NULL;
	char	   *table_name = NULL;

	if (!yb_is_federated_yb_foreign_table(ft_relid))
		return InvalidOid;

	/*
	 * The backing schema is read from the foreign table options rather than
	 * hardcoded to pg_catalog: yb_create_global_view can create the foreign
	 * table and its aux view in any schema (only the base view must live in
	 * pg_catalog), ad-hoc global views can't be created in pg_catalog.
	 */
	foreach(lc, GetForeignTable(ft_relid)->options)
	{
		DefElem    *def = (DefElem *) lfirst(lc);

		if (strcmp(def->defname, "schema_name") == 0)
			schema_name = defGetString(def);
		else if (strcmp(def->defname, "table_name") == 0)
			table_name = defGetString(def);
	}

	if (!schema_name || !table_name)
		return InvalidOid;

	Oid			namespace_oid = get_namespace_oid(schema_name, true /* missing_ok */ );

	if (!OidIsValid(namespace_oid))
		return InvalidOid;

	return get_relname_relid(table_name, namespace_oid);
}

/*
 * Name locks.
 *
 * In xCluster automatic mode the target replays the text of each DDL in source
 * commit order. The outcome is the same as on the source only if every name
 * in the text resolves on the target the way it did on the source. Object
 * locks cannot guarantee that: a concurrent DDL can rename the object, or
 * create another object that shadows it, without touching the object itself.
 *
 * A name lock is an object lock whose key is a name instead of an OID:
 *   (database, YbNameLockClassId, hash of (name, scope), class).
 * The class is the OID of the catalog of the named object, such as
 * RelationRelationId; types use that of relations, as a relation and its row
 * type have the same name. The scope is the OID of the object within which
 * the name is unique: the schema for most classes, the table for constraints,
 * the enum type for enum labels, nothing for schemas.
 *
 * - A DDL that resolves a name takes AccessShareLock on it before the lookup.
 *   An unqualified name is locked in each schema of the search path, as a new
 *   object in any of them can change what the name resolves to. Most lookups
 *   stop at the first schema that has the name; a function can have a better
 *   match in any later schema.
 * - A DDL that creates, drops, renames or moves an object takes
 *   AccessExclusiveLock on every (scope, name) it adds or removes. Not on a
 *   new constraint or enum label, which cannot shadow another object.
 *
 * Both are held until the end of the transaction. Whoever locks a name first
 * therefore also commits first, and the other DDL resolves the name only after
 * that commit. So the commit order is a valid replay order for the name.
 *
 * Schema names are locked too. A statement that names a schema, or that uses
 * the search path, takes AccessShareLock on every schema name involved, also
 * on names that do not belong to any schema yet. CREATE, DROP and RENAME of a
 * schema take AccessExclusiveLock. This also keeps the schema OIDs used as
 * scopes meaningful.
 *
 * A DDL that waited for a lock reads the catalog as the DDL that it waited
 * for left it. But what it read before the wait can be out of date, see below.
 *
 * As with object locks, a DDL that waited for a shared lock held on another
 * tserver can get the lock before its own tserver learns the new catalog
 * version, and then read the old catalog.
 *
 * Lock order: schema names, then the names of objects in them, then the
 * objects themselves. A statement that drops, renames or moves an object that
 * it finds by name therefore locks the name exclusively before the lookup,
 * if it can guess the schema of an unqualified name (YbGuessNamespace), and
 * else once it has found the object.
 *
 * Not locked, so a DDL that changes one of these and commits first can still
 * change what a concurrent DDL resolves or reads on the target:
 * - names unique in the database or the cluster, such as those of roles and
 *   extensions, but not of schemas;
 * - names qualified with pg_catalog, as the grammar writes many built-in
 *   ones (pg_catalog.int4): only a superuser can change names there;
 * - conversions and domain constraints, which YugabyteDB cannot change;
 * - lookups by property, such as of a cast or of a default operator class;
 * - the objects that GRANT ... ON ALL ... IN SCHEMA and ALTER ... ALL IN
 *   TABLESPACE find by schema or tablespace: one that a DDL creates or moves
 *   there and commits first is included on the target only;
 * - the mappings that CREATE TEXT SEARCH CONFIGURATION ... (COPY = src)
 *   copies: ALTER TEXT SEARCH CONFIGURATION src ... MAPPING only resolves
 *   the name src;
 * - operators: almost every expression resolves = or <, which extensions
 *   create too, so DDLs would often wait for, and deadlock with, each other;
 * - schema privileges, which decide which schemas of the search path a role
 *   can use: GRANT, REVOKE and ALTER SCHEMA ... OWNER only resolve the name;
 * - default privileges, which a DDL that creates an object reads;
 * - the attributes of composite types, such as a in (c).a, which a DDL can
 *   find in its type cache;
 * - the column of a %TYPE, such as t.a in CREATE FUNCTION f(x t.a%TYPE) or in
 *   PL/pgSQL, which a DDL reads without a lock on t;
 * - the operator classes and collations of the indexes that a new or
 *   attached partition copies from its parent, which it reads by OID and
 *   then resolves again by name;
 * - with yb_enable_alter_table_rewrite off, the same for the indexes that
 *   ADD or DROP PRIMARY KEY and ALTER COLUMN TYPE copy to the new table, and
 *   the names in the views on the table, which they deparse and parse again;
 * - the names in the query of a CREATE TABLE AS that was analyzed in an
 *   earlier transaction (prepared statement, PL/pgSQL function);
 * - the names in an online CREATE INDEX, in ALTER TABLE ... DETACH
 *   PARTITION ... CONCURRENTLY or, with ysql_suppress_unsupported_error, in
 *   DROP INDEX CONCURRENTLY, which run in several transactions: they are
 *   locked only until the first one commits, but xCluster records the
 *   statement when the last one does;
 * - the names that a DDL tries while it generates one: as t_a_idx is taken,
 *   CREATE INDEX ON t (a) picks t_a_idx1, and if a DDL that frees t_a_idx
 *   commits first, the target picks t_a_idx and fails. CREATE TABLE t locks t
 *   first, which covers the names derived from t, such as t_id_seq, only when
 *   a DROP, RENAME or SET SCHEMA of another t frees them;
 * - with ysql_suppress_unsupported_error, the index that ALTER TABLE ...
 *   CLUSTER ON or REPLICA IDENTITY USING INDEX finds under the table lock
 *   only, which a rename of the index does not take;
 * - the constraint that ALTER TABLE ... ALTER CONSTRAINT with no attributes,
 *   a no-op, finds under the table lock only: renaming an index renames its
 *   constraint without that lock;
 * - the members of an extension, which ALTER EXTENSION ... SET SCHEMA reads
 *   without locking the extension and, if they are relations, locks them
 *   before their names. The target cannot replay ALTER EXTENSION yet.
 *
 * Read before a lock wait, or under a lock that the change does not conflict
 * with, so the source can miss a change that the target replays first:
 * - what a deletion (DROP ... CASCADE, ALTER TABLE ... DROP COLUMN, ...)
 *   finds to delete, before it waits for a DDL that detaches an object from
 *   what is deleted (CREATE OR REPLACE VIEW or TRIGGER, ALTER DOMAIN ... SET
 *   DEFAULT): the source still deletes the object, and what depends on it;
 * - what DROP OWNED finds to drop or revoke for its roles, before it waits
 *   for a DDL that changes that (ALTER ... OWNER TO, GRANT, ALTER POLICY);
 * - the identity sequence that ALTER COLUMN changes, found by name: if it is
 *   renamed and its name reused in one transaction, the new one changes;
 * - the sequences that ALTER TABLE ... OWNER TO and SET SCHEMA find the
 *   table to own: one that ALTER SEQUENCE ... OWNED BY detaches meanwhile
 *   changes too;
 * - the names in what ALTER COLUMN TYPE deparses and parses again, such as of
 *   a function or of a column of another table that a foreign key references,
 *   which, if renamed meanwhile, make it fail or resolve to a new object;
 * - the indexes and statistics objects that ALTER COLUMN TYPE creates again,
 *   which it reads before it locks them: a rename, move or comment that
 *   commits meanwhile is lost;
 * - the foreign keys of other tables that ALTER COLUMN TYPE creates again,
 *   which it reads before it locks those tables: a RENAME CONSTRAINT or
 *   ALTER CONSTRAINT that commits meanwhile is lost;
 * - what CREATE TABLE ... LIKE copies from the indexes, statistics, comments
 *   and identity sequence of a table.
 *
 * Names with the same hash share a lock, and so do a type and an index or
 * sequence of the same name, such as the array type _foo of a new table foo
 * and an index _foo. That can cause needless waits and deadlocks. Deadlocks
 * are left to the deadlock detector, which fails one of the DDLs. DDLs can
 * lock the same names in opposite order, or both upgrade a shared lock, for
 * example after a wrong guess. A DDL that holds a name while it waits for the
 * object (DROP, RENAME, SET SCHEMA), or for the table or parent (DROP INDEX,
 * REINDEX INDEX, DROP of a partition), deadlocks with a transaction that holds
 * what it waits for and then locks the name, such as DML followed by a DDL, a
 * DROP of the table or parent, which locks the names of its indexes and
 * partitions after it, or a DETACH PARTITION, which locks the parent before it
 * resolves the partition. Also, a DDL locks each object that it records a
 * dependency on (dependencyLockAndCheckObject) while it holds the names that
 * it resolved, and a DROP locks the names of what depends on the object after
 * the object: if f returns t, CREATE VIEW v AS SELECT f() can deadlock with
 * DROP TYPE t, even with RESTRICT. With ysql_enable_concurrent_ddl off, a
 * CREATE TABLE AS locks the names in its query, as it does the relations,
 * before it waits for the database DDL lock, so it deadlocks with the DDL that
 * holds that lock if that DDL then locks one of them. CREATE COLLATION locks
 * pg_collation after the name, so it deadlocks with a transaction that
 * created or altered a collation and then resolves that name.
 *
 * As exclusive locks are taken at the master first, unlike in PG an upgrade
 * also deadlocks with a transaction that already waits for the exclusive lock:
 * a DDL that resolves t, then drops t, against DROP TABLE t.
 */

/* Only has to differ from the OID of every catalog relation. */
#define YbNameLockClassId	((Oid) 8999)

/*
 * Only DDLs are replayed by name. yb_ddl_stmt_depth is used instead of
 * YBIsCurrentStmtDdl(), which a utility statement nested in the DDL resets.
 * The xCluster target replays the DDLs of a database one at a time, so there
 * is nothing to order there, and replay must not wait for a name lock that a
 * session on the target holds.
 */
bool
YbNameLocksEnabled(void)
{
	return yb_enable_ddl_name_locks && yb_ddl_stmt_depth > 0 &&
		!yb_xcluster_automatic_mode_target_ddl &&
		YBGetObjectLockMode() == YB_OBJECT_LOCK_ENABLED;
}

/*
 * Lock a name until the end of the transaction. On return the catalog caches
 * reflect every transaction we waited for, so the caller must resolve the
 * name after this call, not before.
 *
 * Users cannot create, drop or rename a schema with a reserved name (pg_...),
 * so those need no lock.
 */
void
YbLockName(Oid classId, Oid scope, const char *name, LOCKMODE lockmode)
{
	LOCKTAG		tag;
	LOCALLOCK  *locallock;
	uint32		hash;

	if (!YbNameLocksEnabled() ||
		(classId == NamespaceRelationId && IsReservedName(name)))
		return;

	hash = hash_bytes((const unsigned char *) name, strlen(name));
	/* one lock for the name of a relation and of its row type */
	if (classId == TypeRelationId)
		classId = RelationRelationId;
	/* catalog OIDs are below FirstGenbkiObjectId, so classId fits */
	SET_LOCKTAG_OBJECT(tag, MyDatabaseId, YbNameLockClassId,
					   hash_combine(hash, murmurhash32(scope)),
					   (uint16) classId);
	/* As in LockRelationOid: a lock we already had involved no wait. */
	if (LockAcquireExtended(&tag, lockmode, false, false, true, &locallock,
							false) != LOCKACQUIRE_ALREADY_CLEAR)
	{
		AcceptInvalidationMessages();
		MarkLockClear(locallock);
	}
}

/* Other sessions cannot see into a temp schema: its names need no lock. */
static bool
YbSchemaNeedsNameLocks(Oid namespaceId)
{
	return OidIsValid(namespaceId) && !isAnyTempNamespace(namespaceId);
}

/*
 * Whether a schema has an object of the given class and name, as a lookup
 * would find it. False if a lookup needs more than the name, as for operator
 * classes and families, which need the access method too.
 */
static bool
YbNameExists(Oid classId, Oid namespaceId, const char *name)
{
	CatCList   *list;
	bool		found = false;
	SysCacheIdentifier cacheId;

	switch (classId)
	{
		case ProcedureRelationId:
			list = SearchSysCacheList1(PROCNAMEARGSNSP, CStringGetDatum(name));
			for (int i = 0; i < list->n_members && !found; i++)
				found = ((Form_pg_proc)
						 GETSTRUCT(&list->members[i]->tuple))->pronamespace ==
					namespaceId;
			ReleaseSysCacheList(list);
			return found;
		case CollationRelationId:
			/* as in lookup_collation */
			return SearchSysCacheExists3(COLLNAMEENCNSP, CStringGetDatum(name),
										 Int32GetDatum(GetDatabaseEncoding()),
										 ObjectIdGetDatum(namespaceId)) ||
				SearchSysCacheExists3(COLLNAMEENCNSP, CStringGetDatum(name),
									  Int32GetDatum(-1),
									  ObjectIdGetDatum(namespaceId));
		default:
			cacheId = get_object_catcache_name(classId);
			return cacheId != SYSCACHEID_INVALID &&
				SearchSysCacheExists2(cacheId, CStringGetDatum(name),
									  ObjectIdGetDatum(namespaceId));
	}
}

/*
 * Lock a name that is about to be resolved: in the given schema, or else in
 * the schemas of the search path, as described above. Looking up the schemas
 * locks their names first (see get_namespace_oid). The temp schema counts as
 * part of the path for relations only: types can be found there too, but
 * leaving it out only takes more locks than needed.
 */
void
YbLockNameForLookup(Oid classId, const char *schemaname, const char *name)
{
	List	   *path;

	/*
	 * The grammar qualifies many built-in names, such as int4, with
	 * pg_catalog. Users hardly ever change names in pg_catalog.
	 */
	if (!YbNameLocksEnabled() ||
		(schemaname != NULL && strcmp(schemaname, "pg_catalog") == 0))
		return;

	path = schemaname != NULL ?
		list_make1_oid(LookupNamespaceNoError(schemaname)) :
		YbFetchSearchPath(classId == RelationRelationId);
	foreach_oid(namespaceId, path)
	{
		if (YbSchemaNeedsNameLocks(namespaceId))
			YbLockName(classId, namespaceId, name, AccessShareLock);
		if (classId != ProcedureRelationId &&
			YbNameExists(classId, namespaceId, name))
			break;
	}
	list_free(path);
}

/* Lock a name that an object is about to get, or to lose, in a schema. */
void
YbLockNewName(Oid classId, Oid namespaceId, const char *name)
{
	if (YbNameLocksEnabled() &&
		(classId == NamespaceRelationId ||
		 YbSchemaNeedsNameLocks(namespaceId)))
		YbLockName(classId, namespaceId, name, AccessExclusiveLock);
}

/*
 * The attribute with the schema of objects of the given class, if their names
 * are locked within a schema, else InvalidAttrNumber. A constraint has
 * connamespace, but its name is unique only within its table or domain.
 * Operators are not locked, see above.
 */
static AttrNumber
YbNamespaceAttnum(Oid classId)
{
	if (classId == ConstraintRelationId || classId == OperatorRelationId ||
		!is_objectclass_supported(classId))
		return InvalidAttrNumber;
	return get_object_attnum_namespace(classId);
}

/*
 * Lock the name of a new object, given the catalog row that is about to be
 * inserted for it: every class of objects named within a schema but operators
 * (see YbNamespaceAttnum). Some creators lock the name earlier as well: those
 * of relations, types and functions before they check whether it is taken,
 * CollationCreate before it locks pg_collation, and DefineOpClass, for the
 * operator family of the same name, before it looks the family up.
 */
void
YbLockNameOfNewRow(Relation catalog, HeapTuple tuple)
{
	Oid			classId = RelationGetRelid(catalog);
	AttrNumber	nspAttnum;
	Datum		namespaceId;
	Datum		name;
	bool		isnull;

	if (!YbNameLocksEnabled() ||
		(nspAttnum = YbNamespaceAttnum(classId)) == InvalidAttrNumber)
		return;
	namespaceId = heap_getattr(tuple, nspAttnum, RelationGetDescr(catalog),
							   &isnull);
	name = heap_getattr(tuple, get_object_attnum_name(classId),
						RelationGetDescr(catalog), &isnull);
	YbLockNewName(classId, DatumGetObjectId(namespaceId),
				  NameStr(*DatumGetName(name)));
}

/*
 * Lock the name of an object that is about to be dropped, renamed or moved:
 * an object named within a schema, or a schema. Only the OID is known, so the
 * name is read before it is locked: if the object was renamed or moved while
 * we waited, lock what it is called now too.
 *
 * Then lock what the object will be called: newName if not NULL, in
 * newNamespaceId if valid.
 */
void
YbLockNameOfObject(Oid classId, Oid objectId, Oid newNamespaceId,
				   const char *newName)
{
	AttrNumber	nspAttnum = InvalidAttrNumber;
	AttrNumber	nameAttnum;
	SysCacheIdentifier cache;
	char		name[NAMEDATALEN] = "";
	Oid			namespaceId = InvalidOid;

	if (!YbNameLocksEnabled())
		return;
	if (classId != NamespaceRelationId &&
		(nspAttnum = YbNamespaceAttnum(classId)) == InvalidAttrNumber)
		return;

	cache = get_object_catcache_oid(classId);
	nameAttnum = get_object_attnum_name(classId);
	for (;;)
	{
		HeapTuple	tup = SearchSysCache1(cache, ObjectIdGetDatum(objectId));
		char	   *curName;
		Oid			curNamespaceId = InvalidOid;
		bool		locked;

		if (!HeapTupleIsValid(tup))
			return;				/* the caller reports it */
		curName = NameStr(*DatumGetName(SysCacheGetAttrNotNull(cache, tup,
															   nameAttnum)));
		if (nspAttnum != InvalidAttrNumber)
			curNamespaceId =
				DatumGetObjectId(SysCacheGetAttrNotNull(cache, tup,
														nspAttnum));
		locked = strcmp(curName, name) == 0 && curNamespaceId == namespaceId;
		strlcpy(name, curName, NAMEDATALEN);
		namespaceId = curNamespaceId;
		ReleaseSysCache(tup);

		if (locked)
			break;
		YbLockNewName(classId, namespaceId, name);
	}

	if (newName != NULL || OidIsValid(newNamespaceId))
		YbLockNewName(classId, OidIsValid(newNamespaceId) ? newNamespaceId :
					  namespaceId, newName != NULL ? newName : name);
}

/*
 * Without locking anything but schema names, guess the schema of an
 * unqualified name that a statement is about to drop, rename or move: the
 * first schema of the search path that has the name.
 *
 * InvalidOid if none has it, or if a lookup needs more than the name: no
 * exclusive lock up front. Otherwise DROP TABLE IF EXISTS of a temp table that
 * is gone would lock the name in a persistent schema until commit, and all
 * sessions that run it would wait for each other. The cost: the shared lock
 * of the lookup stays. The statement upgrades it if it finds an object after
 * all, and so does a later CREATE of the name in the same transaction, as in
 * DROP TABLE IF EXISTS t; CREATE TABLE t. Either deadlocks with any other
 * transaction that locks the name exclusively meanwhile, such as the same
 * script in another session.
 */
static Oid
YbGuessNamespace(Oid classId, const char *name)
{
	List	   *path = YbFetchSearchPath(classId == RelationRelationId);
	Oid			result = InvalidOid;

	foreach_oid(namespaceId, path)
	{
		if (YbNameExists(classId, namespaceId, name))
		{
			result = namespaceId;
			break;
		}
	}
	list_free(path);
	return result;
}

/*
 * Lock the name that a DROP, RENAME or SET SCHEMA statement is about to look
 * up, and what the object will be called: newname in the same schema, or the
 * same name in newschema. YbLockNameOfObject locks these again once the
 * object is found, which costs nothing if the schema was guessed right.
 */
void
YbLockNamesOfStmt(ObjectType objtype, RangeVar *relation, Node *object,
				  const char *newname, const char *newschema)
{
	/* The catalog of each kind of object whose names are locked here. */
	static const Oid classes[] = {
		[OBJECT_TABLE] = RelationRelationId,
		[OBJECT_SEQUENCE] = RelationRelationId,
		[OBJECT_VIEW] = RelationRelationId,
		[OBJECT_MATVIEW] = RelationRelationId,
		[OBJECT_INDEX] = RelationRelationId,
		[OBJECT_FOREIGN_TABLE] = RelationRelationId,
		[OBJECT_TYPE] = TypeRelationId,
		[OBJECT_DOMAIN] = TypeRelationId,
		[OBJECT_FUNCTION] = ProcedureRelationId,
		[OBJECT_PROCEDURE] = ProcedureRelationId,
		[OBJECT_ROUTINE] = ProcedureRelationId,
		[OBJECT_AGGREGATE] = ProcedureRelationId,
		[OBJECT_OPCLASS] = OperatorClassRelationId,
		[OBJECT_OPFAMILY] = OperatorFamilyRelationId,
		[OBJECT_COLLATION] = CollationRelationId,
		[OBJECT_STATISTIC_EXT] = StatisticExtRelationId,
		[OBJECT_TSPARSER] = TSParserRelationId,
		[OBJECT_TSDICTIONARY] = TSDictionaryRelationId,
		[OBJECT_TSTEMPLATE] = TSTemplateRelationId,
		[OBJECT_TSCONFIGURATION] = TSConfigRelationId,
		[OBJECT_SCHEMA] = NamespaceRelationId,
	};
	Oid			classId = objtype < lengthof(classes) ? classes[objtype] :
		InvalidOid;
	List	   *names = (List *) object;
	char	   *schemaname = NULL;
	char	   *name = NULL;
	Oid			namespaceId;
	bool		new_first;

	if (!YbNameLocksEnabled() || !OidIsValid(classId) ||
		(classId == RelationRelationId ? relation == NULL : object == NULL))
		return;

	if (classId == RelationRelationId)
	{
		schemaname = relation->schemaname;
		name = relation->relname;
	}
	else if (classId == NamespaceRelationId)
	{
		/* only DROP gets here with a name; RenameSchema locks its own */
		YbLockNewName(NamespaceRelationId, InvalidOid, strVal(object));
		return;
	}
	else if (IsA(object, TypeName))	/* DROP TYPE or DROP DOMAIN */
		names = ((TypeName *) object)->names;
	else if (IsA(object, ObjectWithArgs))
		names = ((ObjectWithArgs *) object)->objname;
	else if (objtype == OBJECT_OPCLASS || objtype == OBJECT_OPFAMILY)
		names = list_copy_tail(names, 1);	/* skip the access method */

	if (name == NULL)
		DeconstructQualifiedName(names, &schemaname, &name);
	namespaceId = schemaname != NULL ? LookupNamespaceNoError(schemaname) :
		YbGuessNamespace(classId, name);
	/* schema names first: looking up the new schema locks its name */
	if (newschema != NULL)
		YbLockNewName(classId, LookupNamespaceNoError(newschema), name);
	/* in a fixed order, so that two renames cannot deadlock */
	new_first = newname != NULL && strcmp(newname, name) < 0;
	YbLockNewName(classId, namespaceId, new_first ? newname : name);
	if (newname != NULL)
		YbLockNewName(classId, namespaceId, new_first ? name : newname);
}
