// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.

#include "yb/yql/pgwrapper/pg_wrapper.h"

#include <signal.h>
#include <sys/ipc.h>
#include <sys/shm.h>

#include <cstdio>
#include <fstream>
#include <random>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <variant>
#include <vector>
#include "yb/server/server_base_options.h"

#ifndef __linux__
#include <libproc.h>
#endif

#include <boost/algorithm/string.hpp>

#include "yb/common/common_flags.h"
#include "yb/common/version_info.h"
#include "yb/common/ysql_operation_lease.h"

#include "yb/gutil/strings/split.h"
#include "yb/gutil/strings/strip.h"

#include "yb/rpc/secure_stream.h"

#include "yb/tserver/tserver_cgroup_manager.h"

#include "yb/util/debug/sanitizer_scopes.h"
#include "yb/util/cgroups.h"
#include "yb/util/csv_util.h"
#include "yb/util/env.h"
#include "yb/util/env_util.h"
#include "yb/util/monotime.h"
#include "yb/util/errno.h"
#include "yb/util/flags.h"
#include "yb/util/flags/flags_callback.h"
#include "yb/util/flag_validators.h"
#include "yb/util/logging.h"
#include "yb/util/net/net_util.h"
#include "yb/util/path_util.h"
#include "yb/util/pg_util.h"
#include "yb/util/result.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/stol_utils.h"
#include "yb/util/string_util.h"
#include "yb/util/subprocess.h"
#include "yb/util/thread.h"
#include "yb/util/thread_restrictions.h"
#include "yb/util/to_stream.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/ysql_conn_mgr_wrapper/ysql_conn_mgr_stats.h"

DECLARE_bool(enable_ysql_conn_mgr);
DECLARE_int32(ysql_conn_mgr_max_pools);
DECLARE_bool(openssl_require_fips);
DECLARE_bool(enable_qos);

DEPRECATE_FLAG(string, pg_proxy_bind_address, "02_2024");

DEFINE_NON_RUNTIME_string(postmaster_cgroup, "", "cgroup to add postmaster process to");
DEFINE_validator(postmaster_cgroup,
    FLAG_DELAYED_COND_VALIDATOR(
        _value.empty() ||
            !yb::tserver::TServerCgroupManagementEnabled(FINAL_FLAG_VALUE(enable_qos)),
        "postmaster_cgroup cannot be set when tserver cgroup management is enabled "
        "(enable_qos)"));

DEFINE_NON_RUNTIME_bool(pg_transactions_enabled, true,
            "True to enable transactions in YugaByte PostgreSQL API.");
DEFINE_NON_RUNTIME_string(yb_backend_oom_score_adj, "900",
              "oom_score_adj of postgres backends in linux environments");
DEFINE_NON_RUNTIME_string(yb_webserver_oom_score_adj, "900",
              "oom_score_adj of YSQL webserver in linux environments");
DEFINE_NON_RUNTIME_bool(yb_pg_terminate_child_backend, false,
            "Terminate other active server processes when a backend is killed");
DEFINE_NON_RUNTIME_bool(pg_verbose_error_log, false,
            "True to enable verbose logging of errors in PostgreSQL server");
DEFINE_NON_RUNTIME_int32(pgsql_proxy_webserver_port, 13000, "Webserver port for PGSQL");
DEFINE_NON_RUNTIME_bool(yb_enable_valgrind, false,
            "True to run postgres under Valgrind. Must compile with --no-tcmalloc");

DEFINE_test_flag(bool, pg_collation_enabled, true,
                 "True to enable collation support in YugaByte PostgreSQL.");

DEFINE_test_flag(bool, ysql_yb_query_diagnostics_race_condition, false,
                 "If true, enables race condition testing for query diagnostics.");

DEFINE_test_flag(string, ysql_pg_upgrade_dump_pid_dir, "",
                 "If set, each ysql_dump that pg_upgrade runs creates a file named after its pid "
                 "in this directory, then waits for a signal instead of dumping.");

// Default to 5MB
DEFINE_NON_RUNTIME_string(pg_mem_tracker_tcmalloc_gc_release_bytes, std::to_string(5 * 1024 * 1024),
    "Overriding the gflag mem_tracker_tcmalloc_gc_release_bytes "
    "defined in mem_tracker.cc. The overriding value is specifically "
    "set for Postgres backends");

DEFINE_RUNTIME_string(pg_mem_tracker_update_consumption_interval_us, std::to_string(50 * 1000),
    "Interval that is used to update memory consumption from external source. "
    "For instance from tcmalloc statistics. This interval is for Postgres backends only");

DECLARE_string(metric_node_name);
TAG_FLAG(pg_transactions_enabled, advanced);
TAG_FLAG(pg_transactions_enabled, hidden);

DEFINE_NON_RUNTIME_bool(pg_stat_statements_enabled, true,
            "True to enable statement stats in PostgreSQL server");
TAG_FLAG(pg_stat_statements_enabled, advanced);
TAG_FLAG(pg_stat_statements_enabled, hidden);

// Top-level postgres configuration flags.
DEFINE_NON_RUNTIME_bool(ysql_enable_auth, false,
    "True to enforce password authentication for all connections");

// Catch-all postgres configuration flags.
DEFINE_RUNTIME_string(ysql_pg_conf_csv, "",
    "List of postgres configuration parameters separated with comma (,). "
    "Parameters should be of format: <name> [=] <value>. The equal sign between name and value is "
    "optional. "
    "Whitespace is insignificant (except within a single-quoted (') parameter value) and blank "
    "parameters are ignored. "
    "Hash marks (#) designate the remainder of the parameter as a comment. "
    "Parameter values that are not simple identifiers or numbers must be single-quoted ('). "
    "To embed a single quote (') in a parameter value, write either two quotes('') (preferred) or "
    "backslash-quote (\\'). "
    "If the parameter contains a comma (,) or double-quote (\") then the entire parameter must be "
    "quoted with double-quote (\"): \"<name> [=] <value>\". "
    "Two double-quotes (\"\") in a double-quoted (\") parameter represents a single double-quote "
    "(\"). "
    "If the list contains multiple entries for the same parameter, all but the last one are "
    "ignored. "
    "NOTE: Not all parameters take effect at runtime. When changed at runtime, the postgresql.conf "
    "file is updated and a SIGHUP signal is used to notify the postmaster. "
    "Check https://www.postgresql.org/docs/current/view-pg-settings.html for information about "
    "which parameters take effect at runtime.");

DEFINE_RUNTIME_string(ysql_hba_conf_csv, "",
              "CSV formatted line represented list of postgres hba rules (in order)");
TAG_FLAG(ysql_hba_conf_csv, sensitive_info);
DEFINE_RUNTIME_string(ysql_ident_conf_csv, "",
              "CSV formatted line represented list of postgres ident map rules (in order)");

DEFINE_NON_RUNTIME_string(ysql_pg_conf, "",
    "Deprecated, use the `ysql_pg_conf_csv` flag instead. "
    "Comma separated list of postgres setting assignments");
DEFINE_NON_RUNTIME_string(ysql_hba_conf, "",
              "Deprecated, use `ysql_hba_conf_csv` flag instead. " \
              "Comma separated list of postgres hba rules (in order)");
TAG_FLAG(ysql_hba_conf, sensitive_info);
DECLARE_string(tmp_dir);

DEFINE_RUNTIME_PG_FLAG(string, timezone, "",
    "Overrides the default ysql timezone for displaying and interpreting timestamps. If no value "
    "is provided, Postgres will determine one based on the environment");

DEFINE_RUNTIME_PG_FLAG(string, datestyle,
    "ISO, MDY", "The ysql display format for date and time values");

DEFINE_NON_RUNTIME_PG_FLAG(int32, max_connections, 0,
    "Overrides the maximum number of concurrent ysql connections. If set to 0, Postgres will "
    "dynamically determine a platform-specific value");

DEFINE_RUNTIME_PG_FLAG(string, default_transaction_isolation,
    "read committed", "The ysql transaction isolation level");

DEFINE_RUNTIME_PG_FLAG(string, log_statement,
    "none", "Sets which types of ysql statements should be logged");

DEFINE_RUNTIME_PG_FLAG(string, log_min_messages,
    "warning", "Sets the lowest ysql message level to log");

DEFINE_RUNTIME_PG_FLAG(int32, log_min_duration_statement, -1,
    "Sets the duration of each completed ysql statement to be logged if the statement ran for at "
    "least the specified number of milliseconds. Zero prints all queries. -1 turns this feature "
    "off.");

DEFINE_RUNTIME_PG_FLAG(bool, yb_enable_memory_tracking, true,
    "Enables tracking of memory consumption of the PostgreSQL process. This enhances garbage "
    "collection behaviour and memory usage observability.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_expression_pushdown, kLocalVolatile, false, true,
    "Push supported expressions from ysql down to DocDB for evaluation.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_index_aggregate_pushdown, kLocalVolatile, false, true,
    "Push supported aggregates from ysql down to DocDB for evaluation. Affects IndexScan only.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_pushdown_strict_inequality, kLocalVolatile, false, true,
    "DEPRECATED: no-op.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_pushdown_is_not_null, kLocalVolatile, false, true,
    "DEPRECATED: no-op.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_hash_batch_in, kLocalVolatile, false, true,
    "Enable batching of hash in queries.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_push_hash_column_lists_to_docdb, kLocalVolatile, false, true,
    "Push hash column lists to DocDB.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_bypass_cond_recheck, kLocalVolatile, false, true,
    "DEPRECATED: no-op.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_pg_locks, kLocalVolatile, false, true,
    "Enable the pg_locks view. This view provides information about the locks held by "
    "active postgres sessions.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_pg_locks_integrate_advisory_locks, kLocalPersisted,
    false, true,
    "Enables pg_locks to integrate and display advisory locks details correctly.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_docdb_vector_type, kExternal, false, true,
    "Enable using the DocDB Vector type from YSQL.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_xcluster_analyze_replication, kExternal, false, true,
    "If true, an xCluster automatic mode source records each relation it analyzes in ddl_queue so "
    "that the target refreshes that relation's statistics.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_locks_min_txn_age, 1000,
    "Sets the minimum transaction age for results from pg_locks.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_locks_max_transactions, 16,
    "Sets the maximum number of transactions for which to return rows in pg_locks.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_locks_txn_locks_per_tablet, 200,
    "Sets the maximum number of rows to return per transaction per tablet in pg_locks.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_index_state_flags_update_delay, 0,
    "Delay in milliseconds between stages of online index build. For testing purposes.");

// 15 min
DEFINE_RUNTIME_PG_FLAG(int32, yb_wait_for_backends_catalog_version_timeout, 15 * 60 * 1000,
    "Timeout in milliseconds to wait for backends to reach desired catalog versions. The actual"
    " time spent may be longer than that by as much as master flag"
    " wait_for_ysql_backends_catalog_version_client_master_rpc_timeout_ms. Setting to zero or less"
    " results in no timeout. Currently used by concurrent CREATE INDEX.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_bnl_batch_size, 1024,
    "Batch size of nested loop joins.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_explicit_row_locking_batch_size, 1024,
    "Batch size of explicit row locking.");

DEFINE_RUNTIME_PG_FLAG(string, yb_xcluster_consistency_level, "database",
    "Controls the consistency level of xCluster replicated databases. Valid values are "
    "\"database\" and \"tablet\".");

DEFINE_RUNTIME_PG_FLAG(bool, yb_xcluster_invalid_index_ddl_check, true,
    "On an xCluster automatic mode source, reject DDLs whose outcome depends on an invalid "
    "index that the target does not have.");

DEFINE_RUNTIME_PG_FLAG(string, yb_test_block_index_phase, "",
    "Block the given index phase from proceeding. Valid names are indisready, build,"
    " indisvalid and finish. For testing purposes.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_sequence_pushdown, kLocalVolatile, false, true,
    "Allow nextval() to fetch the value range and advance the sequence value "
    "in a single operation");

DEFINE_RUNTIME_PG_FLAG(bool, yb_disable_wait_for_backends_catalog_version, false,
    "Disable waiting for backends to have up-to-date pg_catalog. This could cause correctness"
    " issues, which could be mitigated by setting high ysql_yb_index_state_flags_update_delay."
    " Although it is runtime-settable, the effects won't take place for any in-progress"
    " queries.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_add_column_missing_default, kExternal, false, true,
                            "Enable using the default value for existing rows after an ADD COLUMN"
                            " ... DEFAULT operation");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_alter_table_rewrite, kLocalPersisted, false, true,
                            "Enable ALTER TABLE rewrite operations");

DEFINE_RUNTIME_PG_PREVIEW_FLAG(bool, yb_enable_optimizer_statistics, false,
    "Enables use of the PostgreSQL selectivity estimation which utilizes table statistics "
    "collected with ANALYZE. When disabled, a simpler heuristics based selectivity estimation is "
    "used.");

DEFINE_RUNTIME_PG_PREVIEW_FLAG(bool, yb_enable_base_scans_cost_model, false,
    "Enable cost model enhancements");

DEFINE_RUNTIME_PG_PREVIEW_FLAG(bool, yb_enable_ioc_do_nothing_pushdown, false,
    "Push INSERT ... ON CONFLICT DO NOTHING conflict resolution down to DocDB.");

DEFINE_RUNTIME_PG_FLAG(string, yb_enable_cbo, "legacy_mode",
    "YSQL cost-based optimizer mode. Allowed values are 'legacy_mode', 'legacy_stats_mode', "
    "'legacy_bnl_mode', 'legacy_stats_bnl_mode', 'legacy_ignore_stats_bnl_mode', "
    "'off', and 'on'");

DEFINE_RUNTIME_PG_FLAG(bool, yb_enable_update_reltuples_after_create_index, false,
    "Enables update of reltuples in pg_class for the base table and index after creating the "
    "index. When disabled, reltuples of the base table will remain unchanged and index reltuples "
    "will be set to 0 after the index is created.");

DEFINE_RUNTIME_PG_FLAG(uint64, yb_fetch_row_limit, 1024,
    "Maximum number of rows to fetch per scan.");

DEFINE_RUNTIME_PG_FLAG(uint64, yb_fetch_size_limit, 0,
    "Maximum size of a fetch response.");

DEFINE_NON_RUNTIME_bool(enable_ysql_conn_mgr_stats, true,
  "Enable stats collection from Ysql Connection Manager. These stats will be "
  "displayed at the endpoint '<ip_address_of_cluster>:13000/connections'");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_saop_pushdown, kLocalVolatile, false, true,
    "Push supported scalar array operations from ysql down to DocDB for evaluation.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_replication_commands, kLocalPersisted, false, true,
    "Enable logical replication commands for Publication and Replication Slots");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_pg_export_snapshot, kLocalPersisted, false, true,
    "Enables the support for synchronizing snapshots across transactions, using pg_export_snapshot "
    "and SET TRANSACTION SNAPSHOT");

/* Deprecated flags */
namespace deprecated_flag_do_not_use {
  DECLARE_bool(ysql_enable_colocated_tables_with_tablespaces);
  DECLARE_bool(ysql_enable_pg_export_snapshot);
}

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_replica_identity, kLocalPersisted, false, true,
    "Enable replica identity command for Alter Table query");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_allow_block_based_sampling_algorithm,
    kLocalVolatile, false, true, "Allow YsqlSamplingAlgorithm::BLOCK_BASED_SAMPLING");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_allow_separate_requests_for_sampling_stages,
    kLocalVolatile, false, true,
    "Allow using separate requests for block-based sampling stages");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_allow_dockey_bounds, kLocalVolatile, false, true,
    "If true, allow lower_bound/upper_bound fields of PgsqlReadRequestPB to be DocKeys. Only "
    "applicable for hash-sharded tables.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_dump_presplit_in_create, kExternal, false, true,
    "If true, ysql_dump --include-yb-metadata folds a relation's yb_presplit reloption into the "
    "CREATE statement's WITH clause alongside the emitted SPLIT clause (injecting an empty-string "
    "suppress-auto-derive sentinel for relations whose source had no yb_presplit). If false, "
    "yb_presplit is omitted from the WITH clause and re-emitted as a separate "
    "ALTER TABLE/INDEX ... SET (yb_presplit=...). The folded form requires the restore target to "
    "accept yb_presplit alongside a SPLIT clause, which older versions reject, so this AutoFlag is "
    "promoted only after upgrade finalize once rollback to such a version is no longer possible.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_test_make_all_ddl_statements_incrementing,
    kLocalVolatile, false, true,
    "When set, all DDL statements will cause the catalog version to increment. This mainly "
    "affects CREATE commands such as CREATE TABLE, CREATE VIEW, and CREATE SEQUENCE.");

DEFINE_RUNTIME_PG_FLAG(string, yb_default_replica_identity, "CHANGE",
    "The default replica identity to be assigned to user defined tables at the time of creation. "
    "The flag is case sensitive and can take four possible values, 'FULL', 'DEFAULT', 'NOTHING' "
    "and 'CHANGE'. If any value other than these is assigned to the flag, the replica identity "
    "CHANGE will be used as default at the time of table creation.");

DEFINE_RUNTIME_PG_PREVIEW_FLAG(int32, yb_parallel_range_rows, 0,
    "The number of rows to plan per parallel worker, zero disables the feature");

DEFINE_RUNTIME_PG_FLAG(uint32, yb_walsender_poll_sleep_duration_nonempty_ms, 1,  // 1 msec
    "Time in milliseconds for which Walsender waits before fetching the next batch of changes from "
    "the CDC service in case the last received response was non-empty.");

DEFINE_RUNTIME_PG_FLAG(uint32, yb_walsender_poll_sleep_duration_empty_ms, 10,  // 10 ms
    "Time in milliseconds for which Walsender waits before fetching the next batch of changes from "
    "the CDC service in case the last received response was empty. The response can be empty in "
    "case there are no DMLs happening in the system.");

DEFINE_RUNTIME_PG_FLAG(uint32, yb_reorderbuffer_max_memory_kb, 4096,
    "Maximum reorder buffer memory in kilobytes before logical replication changes are streamed "
    "or spilled to disk.");
DEFINE_validator(ysql_yb_reorderbuffer_max_memory_kb, FLAG_GE_VALUE_VALIDATOR(64));
DEPRECATE_FLAG(uint32, ysql_yb_reorderbuffer_max_changes_in_memory, "08_2026");

DEFINE_RUNTIME_PG_FLAG(int32, yb_toast_catcache_threshold, 2048, // 2 KB
    "Size threshold in bytes for a catcache tuple to be compressed.");

DEFINE_RUNTIME_PG_FLAG(string, yb_read_after_commit_visibility, "strict",
  "Determines the behavior of read-after-commit-visibility guarantee.");

DEFINE_RUNTIME_PG_FLAG(bool, yb_enable_fkey_catcache, true,
    "Enable preloading of foreign key information into the relation cache.");

DEFINE_RUNTIME_PG_FLAG(string, yb_test_catalog_preload_cache_list, "",
    "If set, a comma separated list of the catalog caches YSQL fills whenever it preloads the "
    "catalog. An item is a catalog (pg_proc, for all its caches), a catalog cache (ATTNAME), or "
    "the index of a catalog cache as the CatalogCacheMisses metric labels it "
    "(pg_attribute_relid_attnam_index). Setting it turns on catalog preloading, at connection "
    "start-up and on every full catalog cache refresh, as ysql_catalog_preload_additional_tables "
    "does. If set, ysql_catalog_preload_additional_tables and "
    "ysql_catalog_preload_additional_table_list are ignored for prefetch and prefill. The core "
    "catalogs and the catalogs of the listed caches are prefetched; only the listed caches are "
    "filled, plus the caches the catalog preload looks up itself, which are always filled. Items "
    "that name no preloadable catalog cache are ignored with a warning in the postgres log. A "
    "change applies to new connections and to the next full catalog cache refresh of existing "
    "ones. For testing only.");
TAG_FLAG(ysql_yb_test_catalog_preload_cache_list, hidden);
TAG_FLAG(ysql_yb_test_catalog_preload_cache_list, unsafe);

// Accepts only names made of letters, digits and underscores, separated by commas. Postgres always
// parses such a list, so a value that passes cannot keep postgres from starting; postgres ignores
// the names it does not know.
static bool ValidateCatalogPreloadCacheList(const char* flag_name, const std::string& value) {
  if (std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isspace(c); })) {
    return true;
  }
  std::vector<std::string> items;
  boost::split(items, value, boost::is_any_of(","));
  for (auto& item : items) {
    boost::trim(item);
    if (item.empty() || !std::all_of(item.begin(), item.end(), [](unsigned char c) {
          return std::isalnum(c) || c == '_';
        })) {
      LOG_FLAG_VALIDATION_ERROR(flag_name, value)
          << "Expected a comma separated list of catalog, catalog cache or index names";
      return false;
    }
  }
  return true;
}
DEFINE_validator(ysql_yb_test_catalog_preload_cache_list, &ValidateCatalogPreloadCacheList);

DEFINE_RUNTIME_PG_FLAG(int32, yb_tcmalloc_sample_period, 1024 * 1024, // 1MB
    "Sets the interval at which TCMalloc should sample allocations. "
    "Sampling is disabled if this is set to 0.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_tcmalloc_skip_subrelease_short_interval, 0,
    "How far back, in milliseconds, the release after each YSQL statement looks for short-term "
    "peaks in demand when deciding which free pages in partially used hugepages to keep instead "
    "of returning them to the OS. 0 disables this lookback. Other TCMalloc releases in YSQL "
    "processes keep TCMalloc's own lookback.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_tcmalloc_skip_subrelease_long_interval, 0,
    "How far back, in milliseconds, the release after each YSQL statement looks for the "
    "long-term demand trend when deciding which free pages in partially used hugepages to keep "
    "instead of returning them to the OS. 0 disables this lookback. Other TCMalloc releases in "
    "YSQL processes keep TCMalloc's own lookback.");

DEFINE_RUNTIME_PG_FLAG(bool, yb_tcmalloc_release_after_statement, false,
    "After each statement, return the free TCMalloc page heap memory of the YSQL backend to the "
    "OS. Free pages in partially used hugepages are returned unless "
    "ysql_yb_tcmalloc_skip_subrelease_short_interval or "
    "ysql_yb_tcmalloc_skip_subrelease_long_interval keep them for recent demand.");

DEFINE_RUNTIME_PG_FLAG(bool, yb_tcmalloc_drain_cpu_caches_after_statement, false,
    "After each statement, return the objects cached in the TCMalloc per-CPU caches of the YSQL "
    "backend to the central free lists.");

DEFINE_RUNTIME_PG_FLAG(bool, yb_enable_nop_alter_role_optimization, true,
    "Enable nop alter role statement optimization.");

DEFINE_RUNTIME_PG_FLAG(string, yb_sampling_algorithm,
    "block_based_sampling",
    "Which sampling algorithm to use for YSQL. full_table_scan - scan the whole table and pick "
    "random rows, block_based_sampling - sample the table for a set of blocks, then scan selected "
    "blocks to form a final rows sample.");

DEFINE_validator(ysql_yb_xcluster_consistency_level, FLAG_IN_SET_VALIDATOR("database", "tablet"));

DEFINE_NON_RUNTIME_string(ysql_conn_mgr_warmup_db, "yugabyte",
    "Database for which warmup needs to be done.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_tcp_keepalive, 15,
    "TCP keepalive time in Ysql Connection Manager. Set to zero, to disable keepalive. When "
    "nonzero, the ysql_conn_mgr_tcp_keepalive* flags are the defaults of the tcp_keepalives_* and "
    "tcp_user_timeout YSQL parameters, which override them. While Connection Manager is enabled, "
    "these defaults also apply to direct connections to Postgres. Deprecated: set the "
    "tcp_keepalives_idle YSQL parameter instead.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_tcp_keepalive_keep_interval, 20,
    "TCP keepalive interval in Ysql Connection Manager. This is applicable if "
    "'ysql_conn_mgr_tcp_keepalive' is enabled. Deprecated: set the tcp_keepalives_interval "
    "YSQL parameter instead.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_tcp_keepalive_probes, 4,
    "TCP keepalive probes in Ysql Connection Manager. This is applicable if "
    "'ysql_conn_mgr_tcp_keepalive' is enabled. Deprecated: set the tcp_keepalives_count "
    "YSQL parameter instead.");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_tcp_keepalive_usr_timeout, 0,
    "TCP user timeout in Ysql Connection Manager. This is applicable if "
    "'ysql_conn_mgr_tcp_keepalive' is enabled. Deprecated: set the tcp_user_timeout "
    "YSQL parameter instead.");

DEFINE_NON_RUNTIME_string(ysql_cron_database_name, "yugabyte",
    "Database in which pg_cron metadata is kept.");

DEFINE_NON_RUNTIME_bool(ysql_trust_local_yugabyte_connections, true,
            "Trust YSQL connections via the local socket from the yugabyte user.");

DEFINE_NON_RUNTIME_PG_FLAG(bool, yb_enable_query_diagnostics, false,
    "Enables the collection of query diagnostics data for YSQL queries, "
    "facilitating the creation of diagnostic bundles.");

DEFINE_RUNTIME_PG_FLAG(bool, yb_mixed_mode_expression_pushdown, true,
    "Enables expression pushdown for queries in mixed mode of a YSQL Major version upgrade.");

DEFINE_NON_RUNTIME_bool(enable_pg_anonymizer, false,
    "Enables creation of the the PostgreSQL Anonymizer extension.");

DEFINE_RUNTIME_PG_FLAG(bool, yb_mixed_mode_saop_pushdown, false,
    "Enable pushdown of scalar array operation expressions in mixed mode of a YSQL Major version "
    "upgrade. For example, IN, ANY, ALL.");

DEPRECATE_FLAG(bool, ysql_yb_conn_mgr_selective_deallocate, "07_2026");

DEFINE_RUNTIME_string(ysql_yb_conn_mgr_reversible_stickiness_exclusions, "",
    "Comma-separated list of sticky sources that keep a Ysql Connection Manager connection "
    "sticky until disconnect instead of unsticking it once released. Valid values are "
    "combinations of replication_origin, prepare, listen, cursor and advisory_lock.");

static const std::vector<std::string> kConnMgrReversibleStickinessSources = {
    "replication_origin", "prepare", "listen", "cursor", "advisory_lock"};

static yb::Result<std::set<std::string>> ParseConnMgrReversibleStickinessExclusions(
    const std::string& value) {
  std::set<std::string> sources;
  std::vector<std::string> items = strings::Split(value, ",", strings::SkipWhitespace());
  for (auto& item : items) {
    StripWhiteSpace(&item);
    boost::to_lower(item);
    if (std::ranges::find(kConnMgrReversibleStickinessSources, item) ==
        kConnMgrReversibleStickinessSources.end()) {
      return STATUS_FORMAT(InvalidArgument, "Unrecognized sticky source: \"$0\"", item);
    }
    sources.insert(item);
  }
  return sources;
}

DEFINE_validator(ysql_yb_conn_mgr_reversible_stickiness_exclusions,
    FLAG_OK_VALIDATOR(ParseConnMgrReversibleStickinessExclusions(_value)));

DEFINE_NON_RUNTIME_PREVIEW_bool(ysql_enable_documentdb, false, "Enable DocumentDB YSQL extension");

DEFINE_NON_RUNTIME_uint32(documentdb_port, 27017,
    "Port for the DocumentDB Gateway to listen on.");

DEFINE_NON_RUNTIME_string(documentdb_database, "yugabyte",
    "Database for the DocumentDB Gateway background worker to connect to.");

DEFINE_NON_RUNTIME_string(documentdb_user, "yugabyte",
    "PostgreSQL system user for the DocumentDB Gateway to use.");

DEFINE_RUNTIME_PG_FLAG(bool, yb_enable_invalidate_table_cache_entry, true,
    "Enables invalidation of individual table cache entry on catalog cache refresh, "
    "only applicable when invalidation messages are enabled.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_test_reset_retry_counts, -1,
    "Restricts the number of retries for transaction conflicts. For testing purposes.");

DEFINE_RUNTIME_PG_FLAG(bool, yb_test_fatal_after_notifs_queue_write, false,
    "When true, the notifications poller exits with FATAL after writing NOTIFY entries to the "
    "async queue but before persisting the CDC virtual-WAL ack. For testing purposes.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_test_notifs_poller_init_delay_ms, 0,
    "Time in milliseconds for which the notifications poller waits before it initializes. "
    "For testing purposes.");
DEFINE_validator(ysql_yb_test_notifs_poller_init_delay_ms, FLAG_GE_VALUE_VALIDATOR(0));

DECLARE_bool(enable_pg_cron);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_uint32(max_replication_slots);

DEFINE_RUNTIME_PG_FLAG(bool, yb_query_diagnostics_disable_database_connection_bgworker, false,
    "Disables the background worker that establishes a database connection for query diagnostics. "
    "If set to true, any diagnostics data requiring SPI or query execution will not be available.");

TAG_FLAG(ysql_yb_query_diagnostics_disable_database_connection_bgworker, advanced);
TAG_FLAG(ysql_yb_query_diagnostics_disable_database_connection_bgworker, hidden);

DEFINE_RUNTIME_PG_FLAG(int32, yb_log_heap_snapshot_on_exit_threshold, -1,
    "When a process exits, log a peak heap snapshot showing the "
    "approximate memory usage of each malloc call stack if its peak RSS "
    "is greater than or equal to this threshold in KB. Set to -1 to disable.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_startup_free_memory_release_threshold, 0,
    "When a backend finishes connection startup, if the TCMalloc page heap holds at least this "
    "much free memory in KB, return that memory to the operating system. Connection startup "
    "frees most of the memory it allocates (fetched catalog data, relation cache build scratch), "
    "and without this the freed pages stay resident for the life of the connection. "
    "Set to 0 (the default) to always release, or -1 to disable the release. Has no effect while "
    "ysql_yb_tcmalloc_release_after_statement is on, which releases when the backend first "
    "becomes ready for queries.");

const char* const AUTH_METHOD_MD5 = "md5";
const char* const AUTH_METHOD_SCRAM = "scram-sha-256";
const char* const AUTH_METHOD_TRUST = "trust";

DEFINE_NON_RUNTIME_string(ysql_auth_method, AUTH_METHOD_MD5,
    "Authentication method for YSQL connections. Valid values: 'md5', 'scram-sha-256'. "
    "scram-sha-256 is preferred for better security. "
    "If openssl_require_fips is true then by default authentication method will be set to "
    "scram-sha-256 and the value of ysql_auth_method will be ignored. "
    "Note: Explicit auth methods in ysql_hba_conf_csv take precedence over this flag.");
DEFINE_validator(ysql_auth_method, FLAG_IN_SET_VALIDATOR("scram-sha-256", "md5"));
DEFINE_NEW_INSTALL_STRING_VALUE(ysql_auth_method, "scram-sha-256");

DEFINE_RUNTIME_PG_FLAG(bool, yb_ignore_bool_cond_for_legacy_estimate, false,
    "Ignore boolean condition for row count estimate in legacy cost model.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_notifications_poll_sleep_duration_nonempty_ms, 1,  // 1 ms
    "Time in milliseconds for which the notifications poller process waits before polling again "
    "in case the last poll returned notifications.");
DEFINE_validator(ysql_yb_notifications_poll_sleep_duration_nonempty_ms, FLAG_GE_VALUE_VALIDATOR(0));

DEFINE_RUNTIME_PG_FLAG(int32, yb_notifications_poll_sleep_duration_empty_ms, 100,  // 100 ms
    "Time in milliseconds for which the notifications poller process waits before polling again "
    "in case the last poll returned no notifications.");
DEFINE_validator(ysql_yb_notifications_poll_sleep_duration_empty_ms, FLAG_GE_VALUE_VALIDATOR(0));

DEFINE_RUNTIME_PG_FLAG(double, yb_dist_trace_sample_rate, 0.0,
    "Fraction (0 to 1) of YSQL protocol cycles (simple query, Parse, Bind, Execute) that arrive "
    "without a traceparent and are distributed-traced. Each cycle is drawn independently and "
    "starts its own trace. 0 disables sampling. A traceparent with the sampled flag clear (-00) "
    "is honoured: the query is not traced. Connections the tserver opens internally are not "
    "sampled. Requires otel_collector_traces_endpoint.");
DEFINE_validator(ysql_yb_dist_trace_sample_rate, FLAG_RANGE_VALIDATOR(0.0, 1.0));

DEFINE_NON_RUNTIME_string(pg_upgrade_working_dir, "",
    "Working directory for pg_upgrade. If empty, defaults to the pg_upgrade data directory.");

DEFINE_NON_RUNTIME_PG_FLAG(bool, yb_enable_mage, false,
                           "Enable the use of mage extension. "
                           "NOTE: This is for internal use only.");
TAG_FLAG(ysql_yb_enable_mage, hidden);

DEFINE_NON_RUNTIME_PREVIEW_bool(ysql_yb_enable_pg_duckdb, false,
    "Enable the use of pg_duckdb YSQL extension.");

using gflags::CommandLineFlagInfo;
using std::string;
using std::vector;

using namespace std::literals;  // NOLINT

namespace yb {
namespace pgwrapper {

constexpr auto kDefaultPgConfFileName = "postgresql.conf";
constexpr auto kYsqlPgConfFileName = "ysql_pg.conf";
constexpr auto kYsqlHbaConfFileName = "ysql_hba.conf";
constexpr auto kYsqlIdentConfFileName = "ysql_ident.conf";

string FormatPgGFlagValue(const string& value, const string& type) {
  if (type == "string") {
    auto trimmed = boost::algorithm::trim_copy(value);
    if (trimmed.size() >= 2 && trimmed.front() == '\'' && trimmed.back() == '\'') {
      // Already single-quoted: pass through unchanged.
      return value;
    }
    // Add single quotes and escape internal single quotes.
    string escaped_value = boost::replace_all_copy(value, "'", "''");
    return Format("'$0'", escaped_value);
  }
  return value;
}

namespace {

Result<std::string> WriteDocumentDBGatewayConfig(const PgProcessConf& conf) {
  auto gateway_config_path =
      JoinPathSegments(conf.data_dir, "documentdb_gateway_config.json");
  auto content = Format(
      "{\n"
      "  \"NodeHostName\": \"localhost\",\n"
      "  \"PostgresHostName\": \"$0\",\n"
      "  \"PostgresSystemUser\": \"$1\",\n"
      "  \"PostgresDatabase\": \"$2\",\n"
      "  \"BlockedRolePrefixes\": "
      "[ \"documentdb\", \"citus\", \"pg\", \"internal_role\" ],\n"
      "  \"PostgresPort\": $3,\n"
      "  \"GatewayListenPort\": $4,\n"
      "  \"CertificateOptions\": {\n"
      "    \"CertType\": \"PemAutoGenerated\"\n"
      "  },\n"
      "  \"UseLocalHost\": false\n"
      "}\n",
      PgDeriveSocketDir(HostPort(conf.listen_addresses, conf.pg_port)),
      FLAGS_documentdb_user, FLAGS_documentdb_database,
      conf.pg_port, FLAGS_documentdb_port);
  RETURN_NOT_OK(WriteStringToFile(Env::Default(), content, gateway_config_path));
  return gateway_config_path;
}

Status WriteConfigFile(const string& path, const vector<string>& lines) {
  // Runtime flag callbacks reach this from a reactor thread, which disallows IO.
  ThreadRestrictions::ScopedAllowIO allow_io;

  // Build in a temporary file and publish with an atomic rename. A runtime PG flag change rewrites
  // these files while the postmaster may be concurrently parsing them (at startup or on SIGHUP);
  // an in-place truncate+rewrite lets it observe a partial file and silently drop settings such as
  // shared_preload_libraries.
  const string tmp_path = path + ".tmp";
  std::ofstream conf_file;
  conf_file.open(tmp_path, std::ios_base::out | std::ios_base::trunc);
  if (!conf_file) {
    return STATUS_FORMAT(
        IOError,
        "Failed to write ysql config file '$0': errno=$1: $2",
        tmp_path,
        errno,
        ErrnoToString(errno));
  }

  conf_file << "# This is an autogenerated file, do not edit manually!" << std::endl;
  for (const auto& line : lines) {
    conf_file << line << std::endl;
  }

  conf_file.close();

  return Env::Default()->RenameFile(tmp_path, path);
}

void ReadCommaSeparatedValues(const string& src, vector<string>* lines) {
  vector<string> new_lines;
  boost::split(new_lines, src, boost::is_any_of(","));
  lines->insert(lines->end(), new_lines.begin(), new_lines.end());
}

void MergeSharedPreloadLibraries(const string& src, vector<string>* defaults) {
  string copy = boost::replace_all_copy(src, " ", "");
  copy = boost::erase_first_copy(copy, "shared_preload_libraries");
  // According to the documentation in postgresql.conf file,
  // the '=' is optional hence it needs to be handled separately.
  copy = boost::erase_first_copy(copy, "=");
  copy = boost::trim_copy_if(copy, boost::is_any_of("'\""));
  vector<string> new_items;
  boost::split(new_items, copy, boost::is_any_of(","));
  // Remove empty elements, makes it safe to use with empty user
  // provided shared_preload_libraries, for example,
  // if the value was provided via environment variable, example:
  //
  //   --ysql_pg_conf="shared_preload_libraries='$UNSET_VALUE'"
  //
  // Alternative example:
  //
  //   --ysql_pg_conf="shared_preload_libraries='$LIB1,$LIB2,$LIB3'"
  // where any of the libs could be undefined.
  new_items.erase(
    std::remove_if(new_items.begin(),
      new_items.end(),
      [](const std::string& s){return s.empty();}),
      new_items.end());
  defaults->insert(defaults->end(), new_items.begin(), new_items.end());
}

// Make sure that the parameter values do not contain '\n' since each line is a separate parameter.
Status ValidateConfValuesBasic(const vector<string>& lines) {
  for (const string& parameter : lines) {
    SCHECK_EQ(
        parameter.find('\n'), string::npos, InvalidArgument,
        Format("Parameter should not contain newline: '$0'", parameter));
  }
  return Status::OK();
}

bool ValidateConfCsv(const char* flag_name, const std::string& value) {
  if (value.empty()) {
    return true;
  }

  vector<string> user_configs;
  auto status = ReadCSVValues(value, &user_configs);
  if (status.ok()) {
    status = ValidateConfValuesBasic(user_configs);
  }

  if (!status.ok()) {
    LOG_FLAG_VALIDATION_ERROR(flag_name, value) << status;
    return false;
  }
  return true;
}

static bool ValidateDocumentDB(const char* flag_name, bool value) {
#ifndef YB_ENABLE_YSQL_DOCUMENTDB_EXT
  if (value) {
    LOG_FLAG_VALIDATION_ERROR(flag_name, value)
        << "DocumentDB YSQL extension is not available in this build type";
    return false;
  }
#endif

  return true;
}

DEFINE_validator(ysql_enable_documentdb, &ValidateDocumentDB);

static bool ValidatePgDuckDB(const char* flag_name, bool value) {
#ifndef YB_ENABLE_YSQL_PG_DUCKDB_EXT
  if (value) {
    LOG_FLAG_VALIDATION_ERROR(flag_name, value)
        << "pg_duckdb YSQL extension is not available in this build type "
           "(not supported on sanitizer builds).";
    return false;
  }
#endif

  return true;
}

DEFINE_validator(ysql_yb_enable_pg_duckdb, &ValidatePgDuckDB);

// Keep the value list in sync with `yb_cost_model_options` in `guc.c`.
DEFINE_validator(ysql_yb_enable_cbo,
    FLAG_IN_SET_VALIDATOR("off", "on", "legacy_mode", "legacy_stats_mode",
                          "legacy_bnl_mode", "legacy_stats_bnl_mode",
                          "legacy_ignore_stats_bnl_mode"));

namespace {
// With Connection Manager, a client's TCP connection ends at Connection Manager, which applies the
// values Postgres reports for these settings. Make its own flags their defaults.
void AppendConnMgrTcpSettings(vector<string>* lines) {
  if (!FLAGS_enable_ysql_conn_mgr || FLAGS_ysql_conn_mgr_tcp_keepalive == 0) {
    return;
  }
  const std::pair<const char*, uint32_t> settings[] = {
    {"tcp_keepalives_idle", FLAGS_ysql_conn_mgr_tcp_keepalive},
    {"tcp_keepalives_interval", FLAGS_ysql_conn_mgr_tcp_keepalive_keep_interval},
    {"tcp_keepalives_count", FLAGS_ysql_conn_mgr_tcp_keepalive_probes},
    {"tcp_user_timeout", FLAGS_ysql_conn_mgr_tcp_keepalive_usr_timeout},
  };
  for (const auto& [name, value] : settings) {
    // Postgres doesn't start if a value exceeds its maximum, INT_MAX.
    lines->push_back(Format(
        "$0=$1", name, std::min<uint32_t>(value, std::numeric_limits<int32_t>::max())));
  }
}

// Append any Pg gFlag with non default value, or non-promoted AutoFlag
void AppendPgGFlags(vector<string>* lines) {
  vector<CommandLineFlagInfo> flags;
  GetAllFlags(&flags);

  for (const CommandLineFlagInfo& flag : flags) {
    std::unordered_set<FlagTag> tags;
    GetFlagTags(flag.name, &tags);
    if (!tags.contains(FlagTag::kPg)) {
      continue;
    }

    // Skip flags that do not have a custom override
    if (flag.is_default) {
      if (!tags.contains(FlagTag::kAuto)) {
        continue;
      }

      // AutoFlags in not-promoted state will be set to their initial value.
      // In the promoted state they will be set to their target value. (guc default)
      // We only need to override when AutoFlags is non-promoted.
      auto* desc = GetAutoFlagDescription(flag.name);
      CHECK_NOTNULL(desc);
      if (IsFlagPromoted(flag, *desc)) {
        continue;
      }
    }

    const string pg_flag_prefix = "ysql_";
    if (!flag.name.starts_with(pg_flag_prefix)) {
      LOG(DFATAL) << "Flags with Pg Flag tag should have 'ysql_' prefix. Flag_name: " << flag.name;
      continue;
    }

    string pg_variable_name = flag.name.substr(pg_flag_prefix.length());
    lines->push_back(
        Format("$0=$1", pg_variable_name, FormatPgGFlagValue(flag.current_value, flag.type)));
  }

  // Special handling for deprecated ysql_enable_pg_export_snapshot flag.
  if (deprecated_flag_do_not_use::FLAGS_ysql_enable_pg_export_snapshot) {
    lines->push_back("yb_enable_pg_export_snapshot=true");
  }

  // Special handling for deprecated ysql_enable_colocated_tables_with_tablespaces flag. This line
  // comes after the AutoFlag's own, so it also wins while the AutoFlag is not promoted yet.
  if (deprecated_flag_do_not_use::FLAGS_ysql_enable_colocated_tables_with_tablespaces) {
    lines->push_back("yb_enable_colocated_tables_with_tablespaces=true");
  }

  // The max_replication_slots GUC sizes the local slot array. Derive it from the gflag.
  lines->push_back(Format("max_replication_slots=$0", FLAGS_max_replication_slots));
}

HostPort GetPgHostPort(const PgProcessConf& conf) {
  return HostPort(conf.listen_addresses, conf.pg_port);
}

}  // namespace

Result<string> WritePostgresConfig(const PgProcessConf& conf, const string& ysql_pg_conf_csv) {
  // First add default configuration created by local initdb.
  string default_conf_path = JoinPathSegments(conf.data_dir, kDefaultPgConfFileName);
  std::ifstream conf_file;
  conf_file.open(default_conf_path, std::ios_base::in);
  if (!conf_file) {
    return STATUS_FORMAT(
        IOError,
        "Failed to read default postgres configuration '$0': errno=$1: $2",
        default_conf_path,
        errno,
        ErrnoToString(errno));
  }

  // Gather the default extensions:
  vector<string> metricsLibs;
  if (FLAGS_pg_stat_statements_enabled) {
    metricsLibs.push_back("pg_stat_statements");
  }
  metricsLibs.push_back("yb_pg_metrics");
  metricsLibs.push_back("pgaudit");
  metricsLibs.push_back("pg_hint_plan");
  metricsLibs.push_back("yb_xcluster_ddl_replication");

  if (FLAGS_enable_pg_cron) {
    metricsLibs.push_back("pg_cron");
  }

  if (FLAGS_enable_pg_anonymizer) {
    metricsLibs.push_back("anon");
  }

  if (FLAGS_ysql_enable_documentdb) {
    metricsLibs.push_back("pg_documentdb_core");
    metricsLibs.push_back("pg_documentdb");
    metricsLibs.push_back("pg_documentdb_gw_host");
  }

  // TODO(#35023): mage is not currently built in the YB PG19 tree
  // (not in build_postgres.py external_extension_subdirs). Preloading it
  // makes every backend fail to start when ysql_yb_enable_mage is set,
  // which TestYbBackup does clusterwide. Re-add with the mage port.
  // if (FLAGS_ysql_yb_enable_mage) {
  //   metricsLibs.push_back("mage");
  // }

  if (FLAGS_ysql_yb_enable_pg_duckdb) {
    metricsLibs.push_back("pg_duckdb");
  }

  vector<string> lines;
  string line;
  while (std::getline(conf_file, line)) {
    lines.push_back(line);
  }
  conf_file.close();

  // The last entry for a parameter wins, so add these before the user's settings.
  AppendConnMgrTcpSettings(&lines);

  vector<string> user_configs;
  if (!ysql_pg_conf_csv.empty()) {
    RETURN_NOT_OK(ReadCSVValues(ysql_pg_conf_csv, &user_configs));
  } else if (!FLAGS_ysql_pg_conf.empty()) {
    ReadCommaSeparatedValues(FLAGS_ysql_pg_conf, &user_configs);
  }

  // If the user has given any shared_preload_libraries, merge them in.
  for (string &value : user_configs) {
    if (boost::starts_with(value, "shared_preload_libraries")) {
      MergeSharedPreloadLibraries(value, &metricsLibs);
    } else {
      lines.push_back(value);
    }
  }

  // YB: pg_duckdb is a preview feature; enforce its opt-in here. If ysql_yb_enable_pg_duckdb is
  // off, strip pg_duckdb from shared_preload_libraries (even if injected via ysql_pg_conf_csv).
  if (!FLAGS_ysql_yb_enable_pg_duckdb) {
    auto new_end = std::remove(metricsLibs.begin(), metricsLibs.end(), "pg_duckdb");
    if (new_end != metricsLibs.end()) {
      LOG(WARNING) << "Ignoring pg_duckdb in shared_preload_libraries: pg_duckdb is a preview "
                   << "feature and requires the ysql_yb_enable_pg_duckdb preview flag (listed in "
                   << "--allowed_preview_flags_csv) to be enabled.";
      metricsLibs.erase(new_end, metricsLibs.end());
    }
  }

  // Add shared_preload_libraries to the ysql_pg.conf.
  lines.push_back(Format("shared_preload_libraries='$0'", boost::join(metricsLibs, ",")));

  if (conf.enable_tls) {
    lines.push_back("ssl=on");
    lines.push_back(Format("ssl_cert_file='$0/node.$1.crt'",
                           conf.certs_for_client_dir,
                           conf.cert_base_name));
    lines.push_back(Format("ssl_key_file='$0/node.$1.key'",
                           conf.certs_for_client_dir,
                           conf.cert_base_name));
    lines.push_back(Format("ssl_ca_file='$0/ca.crt'", conf.certs_for_client_dir));
  }

  // Add cron.database_name
  lines.push_back(Format("cron.database_name='$0'", FLAGS_ysql_cron_database_name));

  if (FLAGS_openssl_require_fips) {
    lines.push_back("pgcrypto.builtin_crypto_enabled=fips");
  }

  if (FLAGS_ysql_enable_documentdb) {
    auto gateway_config_path = VERIFY_RESULT(WriteDocumentDBGatewayConfig(conf));
    lines.push_back(Format("documentdb_gateway.database='$0'",
                           FLAGS_documentdb_database));
    lines.push_back(Format("documentdb_gateway.setup_configuration_file='$0'",
                           gateway_config_path));
  }

  // Finally add gFlags.
  // If the file contains multiple entries for the same parameter, all but the last one are
  // ignored. If there are duplicates in FLAGS_ysql_pg_conf_csv then we want the values specified
  // via the gFlag to take precedence.
  AppendPgGFlags(&lines);

  for (const auto& source : VERIFY_RESULT(ParseConnMgrReversibleStickinessExclusions(
           FLAGS_ysql_yb_conn_mgr_reversible_stickiness_exclusions))) {
    lines.push_back(Format("yb_conn_mgr_$0_permanent_sticky=true", source));
  }

  string conf_path = JoinPathSegments(conf.data_dir, kYsqlPgConfFileName);
  RETURN_NOT_OK(WriteConfigFile(conf_path, lines));
  return "config_file=" + conf_path;
}

Result<string> WritePgHbaConfig(const PgProcessConf& conf, const string& hba_conf_csv) {
  vector<string> lines;

  // Add the user-defined custom configuration lines if any.
  // Put this first so that it can be used to override the auto-generated config below.
  if (!hba_conf_csv.empty()) {
    RETURN_NOT_OK(ReadCSVValues(hba_conf_csv, &lines));
  } else if (!FLAGS_ysql_hba_conf.empty()) {
    ReadCommaSeparatedValues(FLAGS_ysql_hba_conf, &lines);
  }
  // Add auto-generated config for the enable auth and enable_tls flags.
  if (FLAGS_ysql_enable_auth || conf.enable_tls) {
    const auto host_type =  conf.enable_tls ? "hostssl" : "host";
    const auto auth_method = FLAGS_ysql_enable_auth
        ? (FLAGS_openssl_require_fips ? AUTH_METHOD_SCRAM : FLAGS_ysql_auth_method)
        : AUTH_METHOD_TRUST;
    lines.push_back(Format("$0 all all all $1", host_type, auth_method));
  }

  // Enforce a default hba configuration so users don't lock themselves out.
  if (lines.empty()) {
    LOG(WARNING) << "No hba configuration lines found, defaulting to trust all configuration.";
    lines.push_back("host all all all trust");
  }

  // Always allow local socket connections from the yugabyte user.
  // This is used by ybc for backup and restores, and pg_upgrade for ysql major upgrades.
  if (FLAGS_ysql_trust_local_yugabyte_connections) {
    const auto trust_local_yugabyte = "local all yugabyte trust";
    if (std::find(lines.begin(), lines.end(), trust_local_yugabyte) == lines.end()) {
      lines.push_back("local all yugabyte trust");
    }
  }

  // Add comments to the hba config file noting the internally hardcoded config line.
  lines.insert(lines.begin(), {
      "# Internal configuration:",
      "# local all postgres yb-tserver-key",
      "# local all yb_global_views_user yb-tserver-key",
  });

  const auto conf_path = JoinPathSegments(conf.data_dir, kYsqlHbaConfFileName);
  RETURN_NOT_OK(WriteConfigFile(conf_path, lines));
  return "hba_file=" + conf_path;
}

Result<string> WritePgIdentConfig(const PgProcessConf& conf, const string& ident_conf_csv) {
  vector<string> lines;

  // Add the user-defined custom configuration lines if any.
  if (!ident_conf_csv.empty()) {
    RETURN_NOT_OK(ReadCSVValues(ident_conf_csv, &lines));
  }

  if (lines.empty()) {
    LOG(INFO) << "No user name mapping configuration lines found.";
  }

  // Add comments to the ident config file noting the record structure.
  lines.insert(lines.begin(), {
      "# MAPNAME IDP-USERNAME YB-USERNAME"
  });

  const auto conf_path = JoinPathSegments(conf.data_dir, kYsqlIdentConfFileName);
  RETURN_NOT_OK(WriteConfigFile(conf_path, lines));
  return "ident_file=" + conf_path;
}

Result<vector<string>> WritePgConfigFiles(const PgProcessConf& conf) {
  vector<string> args;
  args.push_back("-c");
  args.push_back(VERIFY_RESULT_PREPEND(
      WritePostgresConfig(conf, FLAGS_ysql_pg_conf_csv),
      "Failed to write ysql pg configuration: "));
  args.push_back("-c");
  args.push_back(VERIFY_RESULT_PREPEND(
      WritePgHbaConfig(conf, FLAGS_ysql_hba_conf_csv), "Failed to write ysql hba configuration: "));
  args.push_back("-c");
  args.push_back(VERIFY_RESULT_PREPEND(
      WritePgIdentConfig(conf, FLAGS_ysql_ident_conf_csv),
      "Failed to write ysql ident configuration: "));
  return args;
}

}  // namespace

// Basic gflag validators -- only CSV/newline validation.
// Extended PG-connection-based validation is done via TabletServer::ExtendedFlagValidation,
// called from GenericServiceImpl::ValidateFlagValue.
DEFINE_validator(ysql_pg_conf_csv, &ValidateConfCsv);
DEFINE_validator(ysql_hba_conf_csv, &ValidateConfCsv);
DEFINE_validator(ysql_ident_conf_csv, &ValidateConfCsv);

string GetPostgresInstallRoot() {
  return JoinPathSegments(yb::env_util::GetRootDir("postgres"), "postgres");
}

Result<PgProcessConf> PgProcessConf::CreateValidateAndRunInitDb(
    const std::string& bind_addresses,
    const std::string& data_dir) {
  PgProcessConf conf;
  if (!bind_addresses.empty()) {
    auto pg_host_port = VERIFY_RESULT(HostPort::FromString(
        bind_addresses, PgProcessConf::kDefaultPort));
    conf.listen_addresses = pg_host_port.host();
    conf.pg_port = pg_host_port.port();
  }
  conf.data_dir = data_dir;
  PgWrapper pg_wrapper(conf);
  RETURN_NOT_OK(pg_wrapper.PreflightCheck());
  RETURN_NOT_OK(pg_wrapper.InitDbLocalOnlyIfNeeded());
  return conf;
}

// ------------------------------------------------------------------------------------------------
// PgWrapper: managing one instance of a PostgreSQL child process
// ------------------------------------------------------------------------------------------------

PgWrapper::PgWrapper(PgProcessConf conf)
    : conf_(std::move(conf)) {
}

Status PgWrapper::PreflightCheck() {
  RETURN_NOT_OK(CheckExecutableValid(PgWrapper::GetPostgresExecutablePath()));
  RETURN_NOT_OK(CheckExecutableValid(GetInitDbExecutablePath()));
  return Status::OK();
}

Status PgWrapper::Start() {
  RETURN_NOT_OK(CleanupPreviousPostgres());

  auto postgres_executable = PgWrapper::GetPostgresExecutablePath();
  RETURN_NOT_OK(CheckExecutableValid(postgres_executable));

  bool log_to_file = !FLAGS_logtostderr && !FLAGS_log_dir.empty() && !conf_.force_disable_log_file;
  VLOG(1) << "Deciding whether the child postgres process should to file: "
          << YB_EXPR_TO_STREAM_COMMA_SEPARATED(
              FLAGS_logtostderr,
              FLAGS_log_dir.empty(),
              conf_.force_disable_log_file,
              log_to_file);

  vector<string> argv {};

#ifdef YB_VALGRIND_PATH
  if (FLAGS_yb_enable_valgrind) {
    vector<string> valgrind_argv {
      AS_STRING(YB_VALGRIND_PATH),
      "--leak-check=no",
      "--gen-suppressions=all",
      "--suppressions=" + GetPostgresSuppressionsPath(),
      "--time-stamp=yes",
      "--track-origins=yes",
      "--error-markers=VALGRINDERROR_BEGIN,VALGRINDERROR_END",
      "--trace-children=yes",
    };

    argv.insert(argv.end(), valgrind_argv.begin(), valgrind_argv.end());

    if (log_to_file) {
      argv.push_back("--log-file=" + FLAGS_log_dir + "/valgrind_postgres_check_%p.log");
    }
  }
#else
  LOG_IF(DFATAL, FLAGS_yb_enable_valgrind)
      << "yb_enable_valgrind is ON, but Yugabyte was not compiled with Valgrind support.";
#endif

  vector<string> postgres_argv {
    postgres_executable,
    "-D", conf_.data_dir,
    "-p", std::to_string(conf_.pg_port),
    "-h", conf_.listen_addresses,
  };

  argv.insert(argv.end(), postgres_argv.begin(), postgres_argv.end());

  // Configure UNIX domain socket for index backfill tserver-postgres communication and for
  // Yugabyte Platform backups.
  argv.push_back("-k");
  const std::string& socket_dir = PgDeriveSocketDir(GetPgHostPort(conf_));
  RETURN_NOT_OK(Env::Default()->CreateDirs(socket_dir));
  argv.push_back(socket_dir);

  // Also tighten permissions on the socket.
  argv.push_back("-c");
  argv.push_back("unix_socket_permissions=0700");

  if (log_to_file) {
    argv.push_back("-c");
    argv.push_back("logging_collector=on");
    // FLAGS_log_dir should already be set by tserver during startup.
    argv.push_back("-c");
    argv.push_back("log_directory=" + FLAGS_log_dir);
  }

  argv.push_back("-c");
  argv.push_back("yb_pg_metrics.node_name=" + FLAGS_metric_node_name);
  argv.push_back("-c");
  argv.push_back("yb_pg_metrics.port=" + std::to_string(FLAGS_pgsql_proxy_webserver_port));

  auto config_file_args = CHECK_RESULT(WritePgConfigFiles(conf_));
  argv.insert(argv.end(), config_file_args.begin(), config_file_args.end());

  if (FLAGS_pg_verbose_error_log) {
    argv.push_back("-c");
    argv.push_back("log_error_verbosity=VERBOSE");
  }

  if (conf_.run_in_binary_upgrade) {
    argv.push_back("-b");
  }

  proc_.emplace(argv[0], argv);

  vector<string> ld_library_path {
    GetPostgresLibPath(),
    GetPostgresThirdPartyLibPath()
  };
  proc_->SetEnv("LD_LIBRARY_PATH", boost::join(ld_library_path, ":"));
  std::string stats_key = std::to_string(ysql_conn_mgr_stats_shmem_key_);

  unsetenv(YSQL_CONN_MGR_SHMEM_KEY_ENV_NAME);
  if (FLAGS_enable_ysql_conn_mgr_stats) {
     proc_->SetEnv(YSQL_CONN_MGR_SHMEM_KEY_ENV_NAME, stats_key);
     proc_->SetEnv("FLAGS_ysql_conn_mgr_max_pools",
                   std::to_string(FLAGS_ysql_conn_mgr_max_pools));
  }

  proc_->ShareParentStderr();
  proc_->ShareParentStdout();
  proc_->SetEnv("FLAGS_yb_pg_terminate_child_backend",
                FLAGS_yb_pg_terminate_child_backend ? "true" : "false");
  proc_->SetEnv("FLAGS_yb_backend_oom_score_adj", FLAGS_yb_backend_oom_score_adj);
  // A promoted AutoFlag is still at its default, so SetCommonEnv does not pass it.
  proc_->SetEnv("FLAGS_ysql_use_packed_row_v2", FLAGS_ysql_use_packed_row_v2 ? "true" : "false");
  proc_->SetEnv("FLAGS_yb_webserver_oom_score_adj", FLAGS_yb_webserver_oom_score_adj);

  // Pass down custom temp path through environment variable.
  if (!VERIFY_RESULT(Env::Default()->DoesDirectoryExist(FLAGS_tmp_dir))) {
    return STATUS_FORMAT(IOError, "Directory $0 does not exist", FLAGS_tmp_dir);
  }
  proc_->SetEnv("FLAGS_tmp_dir", FLAGS_tmp_dir);

  // See YBSetParentDeathSignal in pg_yb_common.c for how this is used.
  // macOS has no PR_SET_PDEATHSIG: the postmaster manually detects tserver exit
  // and sends itself a hard-coded SIGINT. Update that path (postmaster.c) too
  // if changing this signal.
  proc_->SetEnv("YB_PG_PDEATHSIG", Format("$0", SIGINT));
  proc_->InheritNonstandardFd(address_negotiator_fd_);
  SetCommonEnv(&*proc_, /* yb_enabled */ true);

  proc_->SetEnv("FLAGS_mem_tracker_tcmalloc_gc_release_bytes",
                FLAGS_pg_mem_tracker_tcmalloc_gc_release_bytes);
  proc_->SetEnv("FLAGS_mem_tracker_update_consumption_interval_us",
                FLAGS_pg_mem_tracker_update_consumption_interval_us);

  proc_->SetEnv("YB_ALLOW_CLIENT_SET_TSERVER_KEY_AUTH",
      FLAGS_enable_ysql_conn_mgr ? "1" : "0");

  rpc::SetOpenSSLEnv(&*proc_);

#ifdef __linux__
  if (!FLAGS_postmaster_cgroup.empty()) {
    proc_->SetEnv("YB_PG_INITIAL_CGROUP", FLAGS_postmaster_cgroup);
    proc_->SetEnv("YB_PG_CGROUP_MANAGEMENT", "0");
  } else if (yb::tserver::TServerCgroupManagementEnabled()) {
    // We are not in the root cgroup, but postgres should be started in the root cgroup so that
    // it can find the per-database cgroup.
    proc_->SetEnv("YB_PG_INITIAL_CGROUP", RootCgroup()->path());
    proc_->SetEnv("YB_PG_CGROUP_MANAGEMENT", "1");
  }
#endif
  RETURN_NOT_OK(proc_->Start());
  LOG(INFO) << "PostgreSQL server running as pid " << proc_->pid();
  return Status::OK();
}

Status PgWrapper::SetYsqlConnManagerStatsShmKey(key_t key) {
  ysql_conn_mgr_stats_shmem_key_ = key;
  if (key == -1)
    return STATUS(
        InternalError,
        "Unable to create shared memory segment for sharing the stats for Ysql Connection "
        "Manager.");

  return Status::OK();
}

Status PgWrapper::ReloadConfig() {
  return proc_->KillNoCheckIfRunning(SIGHUP);
}

Status PgWrapper::UpdateAndReloadConfig() {
  RETURN_NOT_OK(WritePostgresConfig(conf_, FLAGS_ysql_pg_conf_csv));
  RETURN_NOT_OK(WritePgHbaConfig(conf_, FLAGS_ysql_hba_conf_csv));
  RETURN_NOT_OK(WritePgIdentConfig(conf_, FLAGS_ysql_ident_conf_csv));
  return ReloadConfig();
}

void PgWrapper::Shutdown() {
  // We use PG's fast shutdown mode for stopping PG when the tserver shuts down.
  // See https://www.postgresql.org/docs/current/server-shutdown.html
  Kill(SIGINT);
}

Status PgWrapper::InitDb(InitdbParams initdb_params) {
  const string initdb_program_path = GetInitDbExecutablePath();
  RETURN_NOT_OK(CheckExecutableValid(initdb_program_path));
  if (!Env::Default()->FileExists(initdb_program_path)) {
    return STATUS_FORMAT(IOError, "initdb not found at: $0", initdb_program_path);
  }

  // If InitdbParams is LocalInitdbParams, then it's local initdb, and we need to initialize in the
  // actual directory. Otherwise, we can use the symlink.
  const string& data_dir =
      std::holds_alternative<LocalInitdbParams>(initdb_params)
          ? std::get<LocalInitdbParams>(initdb_params).versioned_data_dir
          : conf_.data_dir;
  vector<string> initdb_args { initdb_program_path, "-D", data_dir, "-U", "postgres" };
  LOG(INFO) << "Launching initdb: " << AsString(initdb_args);

  Subprocess initdb_subprocess(initdb_program_path, initdb_args);
  initdb_subprocess.InheritNonstandardFd(address_negotiator_fd_);
  // See YBSetParentDeathSignal in pg_yb_common.c for how this is used.
  initdb_subprocess.SetEnv("YB_PG_PDEATHSIG", Format("$0", SIGTERM));
  bool global_initdb = std::holds_alternative<GlobalInitdbParams>(initdb_params);
  SetCommonEnv(&initdb_subprocess, global_initdb);

  std::string initdb_log_path;
  const auto& log_dir = FLAGS_log_dir;
  if (!log_dir.empty()) {
    initdb_log_path = Format("$0/$1", log_dir, "initdb.log");
    initdb_subprocess.SetEnv("YB_INITDB_LOG_FILE_PATH", initdb_log_path);
  }

  if (global_initdb) {
    const auto& global_initdb_params = std::get<GlobalInitdbParams>(initdb_params);

    if (global_initdb_params.is_major_upgrade) {
      initdb_subprocess.SetEnv("YB_PG_MAJOR_UPGRADE_INITDB", "true");
    }

    for (const auto& [db_name, db_oid] : global_initdb_params.db_to_oid) {
      initdb_subprocess.SetEnv("YB_DATABASE_OID_" + db_name, std::to_string(db_oid));
    }
  }

  auto status = initdb_subprocess.Run();
  if (!status.ok()) {
    LOG(ERROR) << Format("initdb failed. initdb log path: $0", initdb_log_path);
    return status;
  }
  LOG(INFO) << "initdb completed successfully. Database initialized at " << conf_.data_dir;
  return status;
}

Status PgWrapper::RunPgUpgrade(const PgUpgradeParams& param) {
  const auto program_path = JoinPathSegments(GetPostgresInstallRoot(), "bin", "pg_upgrade");
  RETURN_NOT_OK(CheckExecutableValid(program_path));
  if (!Env::Default()->FileExists(program_path)) {
    return STATUS_FORMAT(IOError, "pg_upgrade not found at: $0", program_path);
  }

  std::vector<std::string> args{
      program_path,
      "--new-datadir",
      param.data_dir,
      "--username",
      param.ysql_user_name,
      "--new-socketdir",
      param.new_version_socket_dir,
      "--new-port",
      ::yb::ToString(param.new_version_pg_port),
      "--old-port",
      ::yb::ToString(param.old_version_pg_port)};

  if (!param.old_version_socket_dir.empty()) {
    args.push_back("--old-socketdir");
    args.push_back(param.old_version_socket_dir);
  } else {
    args.push_back("--old-host");
    args.push_back(param.old_version_pg_address);
  }

  if (param.no_statistics) {
    args.push_back("--no-statistics");
  }

  // pg_upgrade checks for write access to its current working directory. We explicitly set
  // the working directory rather than inheriting from the parent process (yb-master), because
  // yb-master may be running in a directory without write permissions. The default is the
  // pg_upgrade data directory. This can be overridden via the --pg_upgrade_working_dir flag.
  const auto& working_dir =
      FLAGS_pg_upgrade_working_dir.empty() ? param.data_dir : FLAGS_pg_upgrade_working_dir;
  args.push_back("--yb-working-dir");
  args.push_back(working_dir);

  LOG(INFO) << "Launching pg_upgrade: " << AsString(args);

  Subprocess pg_upgrade(program_path, args);
  // See YBSetParentDeathSignal in pg_yb_common.c for how this is used.
  // Keep SIGTERM: system() ignores SIGINT, so pg_upgrade's forwarding handler would miss it.
  pg_upgrade.SetEnv("YB_PG_PDEATHSIG", Format("$0", SIGTERM));
  if (!FLAGS_TEST_ysql_pg_upgrade_dump_pid_dir.empty()) {
    pg_upgrade.SetEnv(
        "FLAGS_TEST_ysql_pg_upgrade_dump_pid_dir", FLAGS_TEST_ysql_pg_upgrade_dump_pid_dir);
  }
  RETURN_NOT_OK_PREPEND(
      pg_upgrade.Run(/*log_stdout_and_stderr=*/true),
      "pg_upgrade failed. Check previous errors for more details.");

  LOG(INFO) << "pg_upgrade completed successfully";
  return Status::OK();
}

namespace {

constexpr auto kVersionChars = 2;

Result<int32_t> GetPgDirectoryVersion(const string& data_dir) {
  std::unique_ptr<SequentialFile> result;
  std::string full_path = JoinPathSegments(data_dir, "PG_VERSION");
  RETURN_NOT_OK(Env::Default()->NewSequentialFile(full_path, &result));
  Slice slc;
  uint8_t buf[64];
  RETURN_NOT_OK(result->Read(ARRAYSIZE(buf), &slc, buf));
  // There's a trailing newline in the PG_VERSION file ("##\n").
  return CheckedStoi(slc.Prefix(kVersionChars));
}

std::string MakeVersionedDataDir(const std::string& data_dir, int32_t version) {
  return data_dir + "_" + std::to_string(version);
}
}  // namespace

string PgWrapper::MakeVersionedDataDir(int32_t version) {
  return pgwrapper::MakeVersionedDataDir(conf_.data_dir, version);
}

// The data directory contains PG files for a particular PG version.
// Across upgrades and rollbacks, other than briefly during initialization time, we always want a
// valid data directory that matches the current major PG version. Also, we would like to restore
// PG11's data in case of rollback. We do this by using a symlink to a version-specific data
// directory.
// This code is written to be identical for a tablet server hosting any major PG version.
Status PgWrapper::InitDbLocalOnlyIfNeeded() {
  int32_t current_pg_version = static_cast<int32_t>(VersionInfo::YsqlMajorVersion());

  // One-time migration in case this installation is not yet using a symlink
  if (VERIFY_RESULT(Env::Default()->DoesDirectoryExist(conf_.data_dir)) &&
      !VERIFY_RESULT(Env::Default()->IsSymlink(conf_.data_dir))) {
    int32_t directory_version = VERIFY_RESULT(GetPgDirectoryVersion(conf_.data_dir));
    string migrated_versioned_dir = MakeVersionedDataDir(directory_version);
    LOG(INFO) << "Data directory " << conf_.data_dir << " already exists for version "
              << directory_version << ", performing one-time migration to "
              << migrated_versioned_dir << ".";
    RETURN_NOT_OK(Env::Default()->RenameFile(conf_.data_dir, migrated_versioned_dir));
    if (current_pg_version == directory_version) {
      LOG(INFO) << "Linking " << conf_.data_dir << " to " << migrated_versioned_dir
                << " and skipping initdb.";
      return Env::Default()->SymlinkPath(migrated_versioned_dir, conf_.data_dir);
    }
  }

  string versioned_data_dir = MakeVersionedDataDir(current_pg_version);
  if (Env::Default()->FileExists(conf_.data_dir)) {
    // Get version from symlink
    string link = VERIFY_RESULT(Env::Default()->ReadLink(conf_.data_dir));
    SCHECK_GE(link.size(), kVersionChars, InternalError,
              Format("conf_.data_dir too short: $0 bytes", link.size()));
    int32_t symlink_version = VERIFY_RESULT(CheckedStoi(link.substr(link.size() - kVersionChars)));
    if (current_pg_version == symlink_version) {
      LOG(INFO) << "Data directory " << versioned_data_dir
                << " already exists, skipping initdb";
      return Status::OK();
    }
    if (current_pg_version < symlink_version) {
      // Looks like a rollback. If the directory exists, use it.
      if (Env::Default()->DirExists(versioned_data_dir)) {
        LOG(INFO) << "Data directory " << versioned_data_dir
                  << " already exists for rollback. Linking " << conf_.data_dir
                  << " and skipping initdb.";
        return Env::Default()->SymlinkPath(versioned_data_dir, conf_.data_dir);
      }
    }
  }

  // At this point it's either an upgrade, or no symlink exists. In the upgrade case, there may
  // have been a prior rollback, and we're trying again. In this case, we want a clean installation.
  // If no symlink exists, the common case is that this is the first installation, but it's
  // possible a prior installation failed before creating the symlink, so we want a clean
  // installation here also.
  RETURN_NOT_OK(DeleteIfExists(versioned_data_dir, Env::Default()));

  // Run local initdb. Do not communicate with the YugaByte cluster at all. This function is only
  // concerned with setting up the local PostgreSQL data directory on this tablet server. We skip
  // local initdb if versioned_data_dir already exists.
  RETURN_NOT_OK(InitDb(LocalInitdbParams{versioned_data_dir}));
  return Env::Default()->SymlinkPath(versioned_data_dir, conf_.data_dir);
}

Status PgWrapper::CleanupPgData(const std::string& data_dir) {
  const auto current_pg_version = static_cast<int32_t>(VersionInfo::YsqlMajorVersion());
  const std::string versioned_data_dir =
      pgwrapper::MakeVersionedDataDir(data_dir, current_pg_version);
  auto env = Env::Default();
  RETURN_NOT_OK(DeleteIfExists(versioned_data_dir, env));
  RETURN_NOT_OK(DeleteIfExists(data_dir, env));

  return Status::OK();
}

Status PgWrapper::InitDbForYSQL(
    PgWrapperContext* server, const server::ServerBaseOptions& options, FsManager& fs_manager,
    const string& tmp_dir_base, std::vector<std::pair<string, YbcPgOid>> db_to_oid,
    bool is_major_upgrade) {
  const auto master_addresses = server::MasterAddressesToString(*options.GetMasterAddresses());

  LOG(INFO) << "Running initdb to initialize YSQL cluster with master addresses "
            << master_addresses;
  PgProcessConf conf;
  conf.master_addresses = master_addresses;
  conf.pg_port = 0;  // We should not use this port.
  std::mt19937 rng{std::random_device()()};
  conf.data_dir = Format("$0/tmp_pg_data_$1", tmp_dir_base, rng());
  auto se = ScopeExit([&conf] {
    auto is_dir = Env::Default()->IsDirectory(conf.data_dir);
    if (is_dir.ok()) {
      if (is_dir.get()) {
        Status del_status = Env::Default()->DeleteRecursively(conf.data_dir);
        if (!del_status.ok()) {
          LOG(WARNING) << "Failed to delete directory " << conf.data_dir;
        }
      }
    } else if (!is_dir.status().IsNotFound()) {
      LOG(WARNING) << "Failed to check directory existence for " << conf.data_dir << ": "
                   << is_dir.status();
    }
  });

  RETURN_NOT_OK(conf.SetSslConf(options, fs_manager));

  PgWrapper pg_wrapper(conf);
  pg_wrapper.PrepareSharedMemoryNegotiation(server);
  auto start_time = std::chrono::steady_clock::now();
  Status initdb_status = pg_wrapper.InitDb(GlobalInitdbParams{db_to_oid, is_major_upgrade});
  auto elapsed_time = std::chrono::steady_clock::now() - start_time;
  LOG(INFO)
      << "initdb took "
      << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed_time).count() << " ms";
  ERROR_NOT_OK(initdb_status, "initdb failed");
  return initdb_status;
}

void PgWrapper::PrepareSharedMemoryNegotiation(PgWrapperContext* server) {
  CHECK_OK(server->StartSharedMemoryNegotiation());
  address_negotiator_fd_ = server->SharedMemoryNegotiationFd();
  shared_mem_uuid_ = server->permanent_uuid();
}

string PgWrapper::GetPostgresExecutablePath() {
  return JoinPathSegments(GetPostgresInstallRoot(), "bin", "postgres");
}

string PgWrapper::GetPostgresSuppressionsPath() {
  return JoinPathSegments(yb::env_util::GetRootDir("postgres_build"),
    "postgres_build", "src", "tools", "valgrind.supp");
}

string PgWrapper::GetPostgresLibPath() {
  return JoinPathSegments(GetPostgresInstallRoot(), "lib");
}

string PgWrapper::GetPostgresThirdPartyLibPath() {
  return JoinPathSegments(GetPostgresInstallRoot(), "..", "lib", "yb-thirdparty");
}

string PgWrapper::GetInitDbExecutablePath() {
  return JoinPathSegments(GetPostgresInstallRoot(), "bin", "initdb");
}

void PgWrapper::SetCommonEnv(Subprocess* proc, bool yb_enabled) {
  // Used to resolve relative paths during YB init within PG code.
  // Needed because PG changes its current working dir to a data dir.
  char cwd[PATH_MAX];
  CHECK(getcwd(cwd, sizeof(cwd)) != nullptr);
  proc->SetEnv("YB_WORKING_DIR", cwd);
  // A temporary workaround for a failure to look up a user name by uid in an LDAP environment.
  proc->SetEnv("YB_PG_FALLBACK_SYSTEM_USER_NAME", "postgres");
  proc->SetEnv("YB_PG_ALLOW_RUNNING_AS_ANY_USER", "1");
  proc->SetEnv("YB_PG_ADDRESS_NEGOTIATOR_FD", Format("$0", address_negotiator_fd_));
  proc->SetEnv("FLAGS_pggate_tserver_shared_memory_uuid", shared_mem_uuid_);
#ifdef OS_MACOSX
  // Postmaster with NLS support fails to start on Mac unless LC_ALL is properly set
  if (getenv("LC_ALL") == nullptr) {
    proc->SetEnv("LC_ALL", "en_US.UTF-8");
  }
#endif
  if (yb_enabled) {
    proc->SetEnv("YB_ENABLED_IN_POSTGRES", "1");
    proc->SetEnv("FLAGS_pggate_master_addresses", conf_.master_addresses);
    // Postgres process can't compute default certs dir by itself
    // as it knows nothing about t-server's root data directory.
    // Solution is to specify it explicitly.
    proc->SetEnv("FLAGS_certs_dir", conf_.certs_dir);
    proc->SetEnv("FLAGS_certs_for_client_dir", conf_.certs_for_client_dir);
    proc->SetEnv("FLAGS_pggate_cert_base_name", conf_.cert_base_name);

    proc->SetEnv("YB_PG_TRANSACTIONS_ENABLED", FLAGS_pg_transactions_enabled ? "1" : "0");

#ifdef THREAD_SANITIZER
    // Disable reporting signal-unsafe behavior for PostgreSQL because it does a lot of work in
    // signal handlers on shutdown.
    // Disable thread leak detection since we use SIGINT to terminate the postmaster,
    // which may send SIGKILL to its backends. This causes TSAN to report false positives.
    static const std::string kTSANOptionsEnvName = "TSAN_OPTIONS";
    const char* tsan_options = getenv(kTSANOptionsEnvName.c_str());
    proc->SetEnv(
        kTSANOptionsEnvName, std::string(tsan_options ? tsan_options : "") +
                                 " report_signal_unsafe=0 report_thread_leaks=0");
#endif

    // Pass non-default flags to the child process using FLAGS_... environment variables.
    static const std::vector<string> explicit_flags{"pggate_master_addresses",
                                                    "certs_dir",
                                                    "certs_for_client_dir",
                                                    "pggate_cert_base_name",
                                                    "mem_tracker_tcmalloc_gc_release_bytes",
                                                    "mem_tracker_update_consumption_interval_us"};
    std::vector<google::CommandLineFlagInfo> flag_infos;
    google::GetAllFlags(&flag_infos);
    for (const auto& flag_info : flag_infos) {
      // Skip the flags that we set explicitly using conf_ above.
      if (!flag_info.is_default &&
          std::find(explicit_flags.begin(),
                    explicit_flags.end(),
                    flag_info.name) == explicit_flags.end()) {
        proc->SetEnv("FLAGS_" + flag_info.name, flag_info.current_value);
      }
    }
  } else {
    proc->SetEnv("YB_PG_LOCAL_NODE_INITDB", "1");
  }
}

Status PgWrapper::CleanupPreviousPostgres() {
  RETURN_NOT_OK(CleanupLockFileAndKillHungPg(JoinPathSegments(conf_.data_dir, "postmaster.pid")));
  RETURN_NOT_OK(CleanupLockFileAndKillHungPg(PgDeriveSocketLockFile(GetPgHostPort(conf_))));

  return Status::OK();
}

bool is_postgres_process_found(pid_t postgres_pid) {
  bool postgres_process_found = false;
  #ifdef __linux__
      const auto cmd_filename = "/proc/" + std::to_string(postgres_pid) + "/cmdline";
      std::ifstream postmaster_cmd_file;
      postmaster_cmd_file.open(cmd_filename, std::ios_base::in);
      if (postmaster_cmd_file.good()) {
        std::string cmdline = "";
        postmaster_cmd_file >> cmdline;
        postgres_process_found = (cmdline.find("/postgres") != std::string::npos);
        postmaster_cmd_file.close();
      }
  #else
      struct proc_bsdshortinfo info;
      auto result = proc_pidinfo(
          postgres_pid, PROC_PIDT_SHORTBSDINFO, 0 /*SHOW_ZOMBIES*/, &info,
          PROC_PIDT_SHORTBSDINFO_SIZE);

      if (result == PROC_PIDT_SHORTBSDINFO_SIZE) {
        postgres_process_found = (strcmp(info.pbsi_comm, "postgres") == 0);
      } else if (errno != ESRCH && errno != EPERM) {
        LOG(WARNING) << "proc_pidinfo failed for pid " << postgres_pid << ". result: " << result
                     << ", error: " << ErrnoToString(errno) << "," << errno;
      }
  #endif
  return postgres_process_found;
}

Status PgWrapper::CleanupLockFileAndKillHungPg(const std::string& lock_file) {
  auto env = Env::Default();
  if (!env->FileExists(lock_file)) {
    return Status::OK();
  }

  pid_t postgres_pid = 0;

  {
    std::ifstream file_stream;
    file_stream.open(lock_file, std::ios_base::in);

    if (!file_stream.eof()) {
      file_stream >> postgres_pid;
    }
    if (file_stream.good()) {
      file_stream.close();
    } else {
      postgres_pid = 0;
    }
  }

  if (postgres_pid == 0) {
    LOG(WARNING) << Format(
        "Error reading postgres process ID from lock file $0. $1 $2", lock_file,
        ErrnoToString(errno), errno);
  } else if (!is_postgres_process_found(postgres_pid)) {
    // A process with this PID may not be a postgres process.
    LOG(WARNING) << "Found older postgres process: " << postgres_pid
                 << ". It is not currently a PG process, so it will not be killed.";
  } else {
    // It is a PG process, but it may be in the process of gracefully shutting down and allowing
    // its children to exit. The postmaster will wait SIGKILL_CHILDREN_AFTER_SECS before forcibly
    // killing its children, so lets give it a bit of time to do that.
    LOG(WARNING) << "Found older postgres process: " << postgres_pid << ". "
                 << "Waiting SIGKILL_CHILDREN_AFTER_SECS + 1 seconds before killing postgres, to "
                 << "allow children a chance to gracefully exit.";
    SleepFor(5s + 1s); // SIGKILL_CHILDREN_AFTER_SECS + 1s

    if (!is_postgres_process_found(postgres_pid)) {
      LOG(WARNING) << "Postgres process " << postgres_pid
                   << " exited on its own within the timeout.";
    } else {
      // If the process is still running and still a PG process, kill it.
      LOG(WARNING) << "Killing older postgres process: " << postgres_pid;
      // If process does not exist, system may return "process does not exist" or
      // "operation not permitted" error. Ignore those errors.
      if (kill(postgres_pid, SIGKILL) != 0 && errno != ESRCH && errno != EPERM) {
        return STATUS_FORMAT(
            RuntimeError, "Unable to kill older postgres process $0: $1 $2", postgres_pid,
            ErrnoToString(errno), errno);
      }
      LOG(WARNING) << "Killed older postgres process: " << postgres_pid << ErrnoToString(errno)
                   << "," << errno;
    }
  }

  LOG(INFO) << "Removing stale postgres lock file " << lock_file;
  WARN_NOT_OK(env->DeleteFile(lock_file), Format("Failed to remove lock file $0", lock_file));

  return Status::OK();
}

// ------------------------------------------------------------------------------------------------
// PgSupervisor: monitoring a PostgreSQL child process and restarting if needed
// ------------------------------------------------------------------------------------------------

PgSupervisor::PgSupervisor(PgProcessConf conf, PgWrapperContext* server)
    : ProcessSupervisor(conf.cgroup),
      conf_(std::move(conf)),
      server_(server),
      starts_paused_(IsYsqlLeaseEnabled() || (server && IsPersistenceGateEnforced())) {
  if (server_) {
    server_->RegisterCertificateReloader(std::bind(&PgSupervisor::ReloadConfig, this));
    server_->RegisterPgProcessRestarter(std::bind(&PgSupervisor::Restart, this));
    server_->RegisterPgProcessKiller(std::bind(&PgSupervisor::Pause, this));
    server_->RegisterPgConfigGenerator(
        [this](
            const std::string& tmp_dir, const std::string& ysql_pg_conf_csv,
            const std::string& hba_conf_csv,
            const std::string& ident_conf_csv) -> Result<PgConfigPaths> {
          return WritePgConfigFiles(tmp_dir, ysql_pg_conf_csv, hba_conf_csv, ident_conf_csv);
        });
  }
}

PgSupervisor::~PgSupervisor() {
  Stop();

  std::lock_guard lock(mtx_);
  DeregisterPgFlagChangeNotifications();
}

void PgSupervisor::Stop() {
  if (server_) {
    // The server may outlive this supervisor (e.g., a test harness recreating it), and its
    // heartbeater and YSQL lease threads call these asynchronously.
    server_->RegisterPgProcessRestarter(nullptr);
    server_->RegisterPgProcessKiller(nullptr);
  }
  ProcessSupervisor::Stop();
  if (server_) {
    CHECK_OK(server_->StopSharedMemoryNegotiation());
    server_ = nullptr;
  }
}

Status PgSupervisor::StartAndMaybePause() {
  if (!starts_paused_) {
    return Start();
  }
  RETURN_NOT_OK(InitPaused());
  if (IsYsqlLeaseEnabled()) {
    // The first YSQL lease epoch starts PG.
    return Status::OK();
  }
  // The server's RestartPG starts PG only once the xCluster-guarded information lease is held.
  return server_->RestartPG();
}

Status PgSupervisor::ReloadConfig() {
  std::lock_guard lock(mtx_);
  if (process_wrapper_) {
    return process_wrapper_->ReloadConfig();
  }
  return Status::OK();
}

Status PgSupervisor::UpdateAndReloadConfig() {
  // See GHI #16055. TSAN detects that Start() and UpdateAndReloadConfig each acquire M0 and M1 in
  // inverse order which may run into a deadlock. However, Start() is always called first and will
  // acquire M0 and M1 before it registers the callback UpdateAndReloadConfig() and will never
  // be called again. Thus the deadlock called out by TSAN is not possible. Silence TSAN warnings
  // from this function to prevent spurious failures.
  debug::ScopedTSANIgnoreSync ignore_sync;
  debug::ScopedTSANIgnoreReadsAndWrites ignore_reads_and_writes;
  std::lock_guard lock(mtx_);
  if (process_wrapper_) {
    return process_wrapper_->UpdateAndReloadConfig();
  }
  return Status::OK();
}

Status PgSupervisor::RegisterReloadConfigCallback(const void* flag_ptr) {
  // DeRegisterForPgFlagChangeNotifications is called before flag_callbacks_ is destroyed, so its
  // safe to bind to this.
  flag_callbacks_.emplace_back(VERIFY_RESULT(RegisterFlagUpdateCallback(
      flag_ptr, "ReloadPgConfig", std::bind(&PgSupervisor::UpdateAndReloadConfig, this))));

  return Status::OK();
}

Status PgSupervisor::RegisterPgFlagChangeNotifications() {
  DeregisterPgFlagChangeNotifications();

  vector<CommandLineFlagInfo> flags;
  GetAllFlags(&flags);
  for (const CommandLineFlagInfo& flag : flags) {
    std::unordered_set<FlagTag> tags;
    GetFlagTags(flag.name, &tags);
    if (tags.contains(FlagTag::kPg)) {
      RETURN_NOT_OK(RegisterReloadConfigCallback(flag.flag_ptr));
    }
  }

  RETURN_NOT_OK(RegisterReloadConfigCallback(&FLAGS_ysql_pg_conf_csv));
  RETURN_NOT_OK(RegisterReloadConfigCallback(&FLAGS_ysql_hba_conf_csv));
  RETURN_NOT_OK(RegisterReloadConfigCallback(&FLAGS_ysql_ident_conf_csv));
  RETURN_NOT_OK(
      RegisterReloadConfigCallback(&FLAGS_ysql_yb_conn_mgr_reversible_stickiness_exclusions));

  return Status::OK();
}

void PgSupervisor::DeregisterPgFlagChangeNotifications() {
  for (auto& callback : flag_callbacks_) {
    callback.Deregister();
  }
  flag_callbacks_.clear();
}

std::shared_ptr<ProcessWrapper> PgSupervisor::CreateProcessWrapper() {
  auto pgwrapper = std::make_shared<PgWrapper>(conf_);

  if (FLAGS_enable_ysql_conn_mgr) {
    if (FLAGS_enable_ysql_conn_mgr_stats)
      CHECK_OK(pgwrapper->SetYsqlConnManagerStatsShmKey(GetYsqlConnManagerStatsShmkey()));
  } else {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql_conn_mgr_stats) = false;
  }

  if (server_) {
    pgwrapper->PrepareSharedMemoryNegotiation(server_);
  }
  return pgwrapper;
}

Result<PgConfigPaths> PgSupervisor::WritePgConfigFiles(
    const std::string& tmp_dir, const std::string& ysql_pg_conf_csv,
    const std::string& hba_conf_csv, const std::string& ident_conf_csv) {
  // Copy postgresql.conf from the real data_dir so WritePostgresConfig can read it.
  RETURN_NOT_OK(env_util::CopyFile(
      Env::Default(), JoinPathSegments(conf_.data_dir, kDefaultPgConfFileName),
      JoinPathSegments(tmp_dir, kDefaultPgConfFileName), WritableFileOptions()));

  PgProcessConf tmp_conf;
  tmp_conf.data_dir = tmp_dir;

  RETURN_NOT_OK_PREPEND(
      ResultToStatus(WritePostgresConfig(tmp_conf, ysql_pg_conf_csv)),
      "Failed to write temp GUC config for validation");

  RETURN_NOT_OK_PREPEND(
      ResultToStatus(WritePgHbaConfig(tmp_conf, hba_conf_csv)),
      "Failed to write temp HBA config for validation");

  RETURN_NOT_OK_PREPEND(
      ResultToStatus(WritePgIdentConfig(tmp_conf, ident_conf_csv)),
      "Failed to write temp ident config for validation");

  return PgConfigPaths{
      .hba_conf_path = JoinPathSegments(tmp_dir, kYsqlHbaConfFileName),
      .guc_conf_path = JoinPathSegments(tmp_dir, kYsqlPgConfFileName),
      .ident_conf_path = JoinPathSegments(tmp_dir, kYsqlIdentConfFileName),
  };
}

void PgSupervisor::PrepareForStop() {
  PgSupervisor::DeregisterPgFlagChangeNotifications();
}

Status PgSupervisor::PrepareForStart() {
  RETURN_NOT_OK(RegisterPgFlagChangeNotifications());
  return Status::OK();
}

key_t PgSupervisor::GetYsqlConnManagerStatsShmkey() {
  // Create the shared memory if not yet created.
  if (ysql_conn_mgr_stats_shmem_key_ > 0) {
    return ysql_conn_mgr_stats_shmem_key_;
  }

  // This will be called only when ysql connection manager is enabled and that
  // too just by the PgAdvisor and ysql_conn_manager_advisor so that they can send the
  // shared memory key to ysql_conn_manager for publishing stats and to
  // postmaster to pass it on to yb_pg_metrics to pull ysql_conn_manager stats
  // from memory.
  // Let's use a key start at 13000 + 997 (largest 3 digit prime number). Just decreasing
  // the chances of collision with the pg shared memory key space logic.
  key_t shmem_key = 13000 + 997;
  size_t size_of_shmem = FLAGS_ysql_conn_mgr_max_pools * sizeof(struct ConnectionStats);
  key_t shmid = -1;

  while (true) {
    shmid = shmget(shmem_key, size_of_shmem, IPC_CREAT | IPC_EXCL | 0666);

    if (shmid < 0) {
      switch (errno) {
        case EACCES:
          LOG(DFATAL) << "Unable to create shared memory segment, not authorised to create shared "
                         "memory segment";
          return -1;
        case ENOSPC:
          LOG(DFATAL)
              << "Unable to create shared memory segment, no space left.";
          return -1;
        case ENOMEM:
          LOG(DFATAL)
              << "Unable to create shared memory segment, no memory left";
          return -1;
        default:
          shmem_key++;
          continue;
      }
    }

    ysql_conn_mgr_stats_shmem_key_ = shmem_key;
    return ysql_conn_mgr_stats_shmem_key_;
  }
}

}  // namespace pgwrapper
}  // namespace yb
