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

#include "yb/yql/pggate/ybc_gflags.h"

#include <string>

#include "yb/common/common_flags.h"
#include "yb/util/flags.h"

#include "yb/util/flag_validators.h"
#include "yb/yql/pggate/pggate_flags.h"
#include "yb/yql/pggate/ybc_pg_typedefs.h"

DEFINE_UNKNOWN_bool(ysql_enable_reindex, false,
    "Enable REINDEX INDEX statement.");
TAG_FLAG(ysql_enable_reindex, advanced);
TAG_FLAG(ysql_enable_reindex, hidden);

DEFINE_RUNTIME_bool(ysql_bypass_anonymous_savepoint_ddl_check, true,
    "If true, bypass the check for interleaving SAVEPOINT & DDL in anonymous subtransactions "
    "(such as those created by PL/pgSQL EXCEPTION blocks) when DDL savepoint support is disabled. "
    "Setting to false enables strict detection and prevents potential orphaned tables. "
    "This flag should be deprecated when ysql_yb_enable_ddl_savepoint_support is moved out "
    "of preview and turned on by default.");
TAG_FLAG(ysql_bypass_anonymous_savepoint_ddl_check, advanced);
DEFINE_NEW_INSTALL_VALUE(ysql_bypass_anonymous_savepoint_ddl_check, false);

DEFINE_UNKNOWN_bool(ysql_disable_server_file_access, false,
    "If true, disables read, write, and execute of local server files. "
    "File access can be re-enabled if set to false.");

DEFINE_NON_RUNTIME_bool(ysql_enable_profile, false, "Enable PROFILE feature.");

DEFINE_test_flag(string, ysql_conn_mgr_dowarmup_all_pools_mode, "none",
    "Enable precreation of server connections in every pool in Ysql Connection Manager and "
    "choose the mode of attachment of idle server connections to clients to serve their queries. "
    "ysql_conn_mgr_dowarmup is responsible for creating server connections only in "
    "yugabyte (user), yugabyte (database) pool during the initialization of connection "
    "manager process. This flag will create max(ysql_conn_mgr_min_conns_per_db, "
    "3) number of server connections in any pool whenever there is a requirement to create the "
    "first backend process in that particular pool.");

DEFINE_test_flag(uint32, ysql_conn_mgr_auth_delay_ms, 0,
    "Add a delay in od_auth_backend to simulate stalls during authentication with connection "
    " manager .");

DEFINE_NON_RUNTIME_bool(ysql_conn_mgr_superuser_sticky, true,
    "If enabled, make superuser connections sticky in Ysql Connection Manager.");

DEFINE_NON_RUNTIME_bool(ysql_conn_mgr_use_auth_backend, false,
    "Enable the use of the auth-backend for authentication of logical connections. "
    "When false, the auth-passthrough implementation is used. Auth Backend mode involves "
    "spawning a fresh PG backend to perform authentication for each incoming auth request."
    "Auth Passthrough mode allows reusing spawned 'control backends' to authenticate clients "
    "and thus is faster as it skips needing to spawn a new backend process each time."
    );

DEFINE_NON_RUNTIME_int32(ysql_conn_mgr_max_query_size, 4096,
    "Maximum size of the query which connection manager can process in the deploy phase or while"
    "forwarding the client query");

DEFINE_NON_RUNTIME_int32(ysql_conn_mgr_wait_timeout_ms, 10000,
    "ysql_conn_mgr_wait_timeout_ms denotes the waiting time in ms, before getting timeout while "
    "sending/receiving the packets at the socket in ysql connection manager. It is seen"
    " asan builds requires large wait timeout than other builds");

DEFINE_NON_RUNTIME_uint32(ysql_conn_mgr_stats_interval, 1,
    "Interval (in secs) at which the stats for Ysql Connection Manager will be updated.");

// This gflag should be deprecated but kept to avoid breaking some customer
// clusters using it. Use ysql_catalog_preload_additional_table_list if possible.
DEFINE_NON_RUNTIME_bool(ysql_catalog_preload_additional_tables, false,
    "If true, YB catalog preloads a default set of tables upon connection "
    "creation and cache refresh: pg_am,pg_amproc,pg_cast,pg_cast,pg_inherits,"
    "pg_policy,pg_proc,pg_tablespace,pg_trigger.");

DEFINE_NON_RUNTIME_string(ysql_catalog_preload_additional_table_list, "",
    "A list of catalog tables that YSQL preloads additionally upon "
    "connection start-up and cache refreshes. Catalog table names must start with pg_."
    "Invalid catalog names are ignored. Comma separated. Example: pg_range,pg_proc."
    "If both ysql_catalog_preload_additional_tables and "
    "ysql_catalog_preload_additional_table_list are set, we take a union of "
    "both the default list and the user-specified list.");

DEFINE_NON_RUNTIME_uint64(ysql_catalog_prefetch_row_limit, 0,
    "Maximum number of rows returned by each catalog prefetch request. 0 means no limit.");

DEFINE_NON_RUNTIME_uint64(ysql_catalog_prefetch_size_limit, 5 * 1024 * 1024,
    "Maximum combined response size in bytes of each catalog prefetch round. Capped at the safe "
    "maximum RPC response size. 0 uses that safe maximum.");

// Backs the yb_enable_stale_catalog_prefetch GUC: pg_wrapper writes this into postgresql.conf
// under the name without the ysql_ prefix, and a runtime change reloads it.
DEFINE_RUNTIME_PG_FLAG(bool, yb_enable_stale_catalog_prefetch, true,
    "Whether a connection starting may read the catalog at a version this node already has "
    "cached, instead of fetching the whole catalog from the leader. It does so while the master "
    "leader reports that it is shedding catalog prefetches, and when another connection is "
    "already filling the catalog for its database. Also decides the admission priority of the "
    "read a backend makes ahead of authentication: on, that read is admitted ahead of prefetches "
    "waiting to begin; off, it takes the ordinary priority.");

DEFINE_RUNTIME_bool(ysql_preload_pg_authid_for_auth, true,
    "If true, YSQL preloads the pg_authid catalog caches (by-name and by-OID) "
    "before client authentication. Authentication reads pg_authid by role name "
    "to fetch the stored password, and backend startup then reads it again by "
    "role OID for session-user setup and the superuser check; both happen "
    "before the regular catalog cache preload, so without this they incur a "
    "catalog cache miss on every new connection. pg_authid is a shared catalog "
    "that is already prefetched at backend startup, so this only builds the "
    "cache entries from already-fetched data and adds no master read.");

DEFINE_NON_RUNTIME_bool(ysql_disable_global_impact_ddl_statements, false,
    "If true, disable global impact ddl statements in per database catalog "
    "version mode.");

DEFINE_NON_RUNTIME_bool(ysql_minimal_catalog_caches_preload, false,
    "Fill postgres' caches with system items only");

DEFINE_NON_RUNTIME_bool(ysql_catalog_prefetch_minimize_index_scans, true,
    "Read system table during catalog prefetching without index scan (if possible)");

DEPRECATE_FLAG(bool, ysql_conn_mgr_version_matching, "2026_02");

DEPRECATE_FLAG(bool, ysql_conn_mgr_version_matching_connect_higher_version, "2026_02");

DEFINE_NON_RUNTIME_CONN_MGR_FLAG(string, alter_guc_adoption_strategy, "gradual",
    "Defines strategy used by connection manager to adopt settings of ALTER statements modifying "
    "GUCs. The possible values are 'fluctuating', 'gradual' and 'connection_static'. 'fluctuating'"
    "means no handling is done, 'gradual' means existing sessions are gradually shifted to newer "
    "backends i.e. they'll see new GUC settings done by ALTERS and 'connection_static' means "
    "existing sessions will never see new GUC settings. In 'gradual' and 'connection_static' "
    "modes, new sessions will always see effects of ALTERs executed before they were created");

DEFINE_RUNTIME_CONN_MGR_FLAG(int32, alter_guc_stale_backend_ttl_ms, 60000,
    "TTL of backends which don't have latest settings of ALTER GUC commands. When set to a "
    "positive value, stale backends will be terminated uniformly till the TTL period after "
    "execution of ALTER. -1 means that no action is taken on stale backends. 0 means that stale "
    "idle backends are destroyed immediately after execution of ALTER and stale active backends "
    "are destroyed when they get idle. A runtime change applies to ALTERs executed after it; "
    "backends already scheduled for termination by an earlier ALTER keep their termination time, "
    "unless the new value is 0, which destroys them once idle as above.");

DEFINE_NON_RUNTIME_bool(ysql_block_dangerous_roles, false,
    "Block roles that can potentially be used to escalate to superuser privileges. Intended to be "
    "used with superuser login disabled, such as in YBM. When true, this assumes those blocked "
    "roles are not already in use.");

DEPRECATE_FLAG(bool, ysql_enable_pg_export_snapshot, "01_2026");

DEFINE_NON_RUNTIME_bool(ysql_enable_neghit_full_inheritscache, true,
    "When set to true, a (fully) preloaded inherits cache returns negative cache hits"
    " right away without incurring a master lookup");

DEFINE_NON_RUNTIME_bool(ysql_enable_startup_client_connection_check, true,
    "When enabled, a non-zero client_connection_check_interval in ysql_pg_conf_csv will also "
    "check for client disconnects during backend initialization.");
TAG_FLAG(ysql_enable_startup_client_connection_check, advanced);

DEFINE_NON_RUNTIME_bool(ysql_enable_read_request_cache_for_connection_auth, false,
    "If true, the connection-auth catalog prefetch (pg_authid, pg_database, "
    "...) is served from the tserver response cache, turning per-connection "
    "master reads for the auth catalogs into shared-cache hits under connection "
    "churn. Applies to both connection manager auth backends and regular (non "
    "connection manager) backends. Cached responses are keyed by catalog "
    "version. Not used when login profiles are active, because "
    "pg_yb_role_profile is written outside a DDL context and would go stale. "
    "The connection-auth cache only affects the per-connection authentication "
    "lookup; the backend still rebuilds its full catalog cache and the shared "
    "relcache init file from fresh master data after authentication. "
    "Connections opened immediately after a role DDL (e.g. CREATE ROLE r then "
    "connect as r) may briefly observe the pre-DDL state until the new catalog "
    "version propagates via heartbeat.");

DEFINE_NON_RUNTIME_bool(ysql_enable_scram_channel_binding, false,
    "Offer the option of SCRAM-SHA-256-PLUS (i.e. SCRAM with channel binding) as an SASL method if "
    "the server supports it in the SASL-Authentication message. This flag is disabled by default "
    "as connection manager does not support SCRAM with channel binding and enabling it would "
    "cause different behaviour vis-a-vis direct connections to postgres.");

DEFINE_NON_RUNTIME_bool(ysql_enable_relcache_init_optimization, true,
    "If applicable, new connections that need to rebuild relcache init file will not "
    "do it directly which can cause memory spike on such a new connection until it is "
    "disconnected. Instead an internal super user connection is made to perform the "
    "relcache init file rebuild.");

DEFINE_test_flag(int64, delay_after_table_analyze_ms, 0,
    "Add this delay after each table is analyzed.");

DEFINE_test_flag(uint32, ysql_delay_before_relcache_init_phase3_ms, 0,
    "Delay a starting YSQL backend after it has checked that its database exists and before "
    "RelationCacheInitializePhase3.");

DEFINE_test_flag(bool, enable_obj_tuple_locks, false,
    "Enable object tuple locks in the lock manager.");

DEFINE_test_flag(bool, force_use_explicit_row_lock_skip_locked_read_ahead_optimization, false,
    "Force use read ahead optimization for explicit row lock SKIP LOCKED queries");

DEFINE_RUNTIME_PG_PREVIEW_FLAG(bool, yb_enable_replication_slot_query_api, false,
    "When set to true, enables the query API for logical replication in YSQL via the "
    "pg_logical_slot_get/peek_changes functions.");

DECLARE_bool(TEST_ysql_enable_db_logical_client_version_mode);
DECLARE_bool(ysql_yb_enable_ddl_savepoint_support);
DECLARE_bool(ysql_yb_pg_partman_use_native_txn_ddl_and_locks);

DECLARE_bool(TEST_cdcsdk_enable_publication_scoped_replication_slots);
DECLARE_bool(TEST_generate_ybrowid_sequentially);
DECLARE_bool(TEST_ysql_log_perdb_allocated_new_objectid);

DECLARE_bool(use_fast_backward_scan);
DECLARE_bool(pg_client_explicit_session_commands);
DECLARE_bool(ysql_rc_force_pick_read_time_on_pg_client);
DECLARE_uint32(ysql_max_invalidation_message_queue_size);
DECLARE_uint32(max_replication_slots);
DECLARE_uint32(wait_for_ysql_backends_catalog_version_client_master_rpc_timeout_ms);
DECLARE_uint32(pg_cache_response_trust_auth_lifetime_limit_ms);
DECLARE_int32(timestamp_history_retention_interval_sec);
DECLARE_string(placement_cloud);
DECLARE_string(placement_region);
DECLARE_string(placement_zone);

namespace {

bool PreloadAdditionalCatalogListValidator(const char* flag_name, const std::string& flag_val) {
  for (const char& c : flag_val) {
    if (c != '_' && c != ',' && !islower(c)) {
      LOG_FLAG_VALIDATION_ERROR(flag_name, flag_val) << "Found invalid character '" << c << "'";
      return false;
    }
  }

  return true;
}

// Postgres compares this value with strcmp, so the synonym is mapped to the documented value here.
const char* SequenceSupportMode() {
  if (FLAGS_ysql_conn_mgr_sequence_support_mode == "pooled_with_currval_lastval") {
    return "pooled_with_curval_lastval";
  }
  return FLAGS_ysql_conn_mgr_sequence_support_mode.c_str();
}

}  // namespace

DEFINE_validator(ysql_catalog_preload_additional_table_list, PreloadAdditionalCatalogListValidator);
DEFINE_validator(ysql_conn_mgr_alter_guc_adoption_strategy,
    FLAG_IN_SET_VALIDATOR("fluctuating", "gradual", "connection_static"));

namespace yb::pggate {

extern "C" {

const YbcPgGFlagsAccessor* YBCGetGFlags() {
  // clang-format off
  static YbcPgGFlagsAccessor accessor = {
      .log_ysql_catalog_versions                = &FLAGS_log_ysql_catalog_versions,
      .ysql_catalog_preload_additional_tables   = &FLAGS_ysql_catalog_preload_additional_tables,
      .ysql_preload_pg_authid_for_auth          = &FLAGS_ysql_preload_pg_authid_for_auth,
      .ysql_disable_index_backfill              = &FLAGS_ysql_disable_index_backfill,
      .ysql_rc_force_pick_read_time_on_pg_client =
          &FLAGS_ysql_rc_force_pick_read_time_on_pg_client,
      .pg_client_explicit_session_commands      = &FLAGS_pg_client_explicit_session_commands,
      .ysql_disable_server_file_access          = &FLAGS_ysql_disable_server_file_access,
      .ysql_enable_reindex                      = &FLAGS_ysql_enable_reindex,
      .ysql_num_databases_reserved_in_db_catalog_version_mode =
          &FLAGS_ysql_num_databases_reserved_in_db_catalog_version_mode,
      .ysql_output_buffer_size                  = &FLAGS_ysql_output_buffer_size,
      .ysql_output_flush_size                   = &FLAGS_ysql_output_flush_size,
      .ysql_sequence_cache_minval               = &FLAGS_ysql_sequence_cache_minval,
      .ysql_session_max_batch_size              = &FLAGS_ysql_session_max_batch_size,
      .ysql_sleep_before_retry_on_txn_conflict  = &FLAGS_ysql_sleep_before_retry_on_txn_conflict,
      .ysql_colocate_database_by_default        = &FLAGS_ysql_colocate_database_by_default,
      .ysql_enable_read_request_caching         = &FLAGS_ysql_enable_read_request_caching,
      .ysql_enable_profile                      = &FLAGS_ysql_enable_profile,
      .ysql_disable_global_impact_ddl_statements =
          &FLAGS_ysql_disable_global_impact_ddl_statements,
      .ysql_minimal_catalog_caches_preload      = &FLAGS_ysql_minimal_catalog_caches_preload,
      .ysql_enable_create_database_oid_collision_retry =
          &FLAGS_ysql_enable_create_database_oid_collision_retry,
      .ysql_catalog_preload_additional_table_list =
          FLAGS_ysql_catalog_preload_additional_table_list.c_str(),
      .ysql_use_relcache_file                   = &FLAGS_ysql_use_relcache_file,
      .ysql_use_optimized_relcache_update       = &FLAGS_ysql_use_optimized_relcache_update,
      .ysql_cdcsdk_enable_old_namespace_streams  = &FLAGS_ysql_cdcsdk_enable_old_namespace_streams,
      .ysql_enable_pg_per_database_oid_allocator =
          &FLAGS_ysql_enable_pg_per_database_oid_allocator,
      .TEST_hide_details_for_pg_regress =
          &FLAGS_TEST_hide_details_for_pg_regress,
      .TEST_generate_ybrowid_sequentially =
          &FLAGS_TEST_generate_ybrowid_sequentially,
      .ysql_use_fast_backward_scan = &FLAGS_use_fast_backward_scan,
      .TEST_ysql_conn_mgr_dowarmup_all_pools_mode =
          FLAGS_TEST_ysql_conn_mgr_dowarmup_all_pools_mode.c_str(),
      .TEST_ysql_enable_db_logical_client_version_mode =
          &FLAGS_TEST_ysql_enable_db_logical_client_version_mode,
      .ysql_conn_mgr_superuser_sticky = &FLAGS_ysql_conn_mgr_superuser_sticky,
      .ysql_conn_mgr_use_auth_backend = &FLAGS_ysql_conn_mgr_use_auth_backend,
      .TEST_ysql_log_perdb_allocated_new_objectid =
          &FLAGS_TEST_ysql_log_perdb_allocated_new_objectid,
      .ysql_block_dangerous_roles = &FLAGS_ysql_block_dangerous_roles,
      .ysql_sequence_cache_method = FLAGS_ysql_sequence_cache_method.c_str(),
      .ysql_conn_mgr_sequence_support_mode = SequenceSupportMode(),
      .ysql_conn_mgr_max_query_size = &FLAGS_ysql_conn_mgr_max_query_size,
      .ysql_conn_mgr_wait_timeout_ms = &FLAGS_ysql_conn_mgr_wait_timeout_ms,
      .ysql_enable_neghit_full_inheritscache =
        &FLAGS_ysql_enable_neghit_full_inheritscache,
      .enable_object_locking_for_table_locks =
          &FLAGS_enable_object_locking_for_table_locks,
      .ysql_enable_concurrent_ddl = &FLAGS_ysql_enable_concurrent_ddl,
      .ysql_yb_enable_ddl_savepoint_support =
          &FLAGS_ysql_yb_enable_ddl_savepoint_support,
      .ysql_bypass_anonymous_savepoint_ddl_check =
          &FLAGS_ysql_bypass_anonymous_savepoint_ddl_check,
      .ysql_max_invalidation_message_queue_size =
          &FLAGS_ysql_max_invalidation_message_queue_size,
      .ysql_max_replication_slots = &FLAGS_max_replication_slots,
      .yb_max_recursion_depth = &FLAGS_yb_max_recursion_depth,
      .ysql_conn_mgr_stats_interval =
          &FLAGS_ysql_conn_mgr_stats_interval,
      .ysql_enable_read_request_cache_for_connection_auth =
          &FLAGS_ysql_enable_read_request_cache_for_connection_auth,
      .timestamp_history_retention_interval_sec =
          &FLAGS_timestamp_history_retention_interval_sec,
      .ysql_enable_scram_channel_binding = &FLAGS_ysql_enable_scram_channel_binding,
      .TEST_ysql_conn_mgr_auth_delay_ms = &FLAGS_TEST_ysql_conn_mgr_auth_delay_ms,
      .ysql_enable_relcache_init_optimization = &FLAGS_ysql_enable_relcache_init_optimization,
      .placement_cloud = FLAGS_placement_cloud.c_str(),
      .placement_region = FLAGS_placement_region.c_str(),
      .placement_zone = FLAGS_placement_zone.c_str(),
      .TEST_delay_after_table_analyze_ms = &FLAGS_TEST_delay_after_table_analyze_ms,
      .TEST_ysql_delay_before_relcache_init_phase3_ms =
          &FLAGS_TEST_ysql_delay_before_relcache_init_phase3_ms,
      .TEST_enable_obj_tuple_locks = &FLAGS_TEST_enable_obj_tuple_locks,
      .TEST_force_use_explicit_row_lock_skip_locked_read_ahead_optimization =
          &FLAGS_TEST_force_use_explicit_row_lock_skip_locked_read_ahead_optimization,
      .TEST_cdcsdk_enable_publication_scoped_replication_slots =
          &FLAGS_TEST_cdcsdk_enable_publication_scoped_replication_slots,
      .wait_for_ysql_backends_catalog_version_client_master_rpc_timeout_ms =
          &FLAGS_wait_for_ysql_backends_catalog_version_client_master_rpc_timeout_ms,
      .ysql_catalog_prefetch_row_limit = &FLAGS_ysql_catalog_prefetch_row_limit,
      .ysql_catalog_prefetch_size_limit = &FLAGS_ysql_catalog_prefetch_size_limit,
      .ysql_catalog_prefetch_minimize_index_scans =
          &FLAGS_ysql_catalog_prefetch_minimize_index_scans,
      .ysql_enable_startup_client_connection_check =
          &FLAGS_ysql_enable_startup_client_connection_check,
      .ysql_yb_pg_partman_use_native_txn_ddl_and_locks =
          &FLAGS_ysql_yb_pg_partman_use_native_txn_ddl_and_locks,
      .pg_cache_response_trust_auth_lifetime_limit_ms =
          &FLAGS_pg_cache_response_trust_auth_lifetime_limit_ms,
  };
  // clang-format on
  return &accessor;
}

}  // extern "C"

}  // namespace yb::pggate
