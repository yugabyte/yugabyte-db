// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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
//
// ================================================================================================
//
// The catalog manager handles the current list of tables
// and tablets in the cluster, as well as their current locations.
// Since most operations in the master go through these data
// structures, locking is carefully managed here to prevent unnecessary
// contention and deadlocks:
//
// - each structure has an internal spinlock used for operations that
//   are purely in-memory (eg the current status of replicas)
// - data that is persisted on disk is stored in separate PersistentTable(t)Info
//   structs. These are managed using copy-on-write so that writers may block
//   writing them back to disk while not impacting concurrent readers.
//
// Usage rules:
// - You may obtain READ locks in any order. READ locks should never block,
//   since they only conflict with COMMIT which is a purely in-memory operation.
//   Thus they are deadlock-free.
// - If you need a WRITE lock on both a table and one or more of its tablets,
//   acquire the lock on the table first. This strict ordering prevents deadlocks.
//
// ================================================================================================

#include "yb/master/catalog_manager.h"

#include <stdlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <boost/algorithm/string/predicate.hpp>

#include "yb/cdc/cdc_state_table.h"

#include "yb/client/client.h"
#include "yb/client/schema.h"
#include "yb/client/universe_key_client.h"

#include "yb/common/colocated_util.h"
#include "yb/common/common_flags.h"
#include "yb/common/common_net.h"
#include "yb/common/common_types.pb.h"
#include "yb/common/common_util.h"
#include "yb/common/common.pb.h"
#include "yb/common/constants.h"
#include "yb/common/entity_ids.h"
#include "yb/common/key_encoder.h"
#include "yb/common/pg_catversions.h"
#include "yb/common/pg_types.h"
#include "yb/common/pgsql_error.h"
#include "yb/common/ql_type_util.h"
#include "yb/common/ql_type.h"
#include "yb/common/roles_permissions.h"
#include "yb/common/schema_pbutil.h"
#include "yb/common/schema.h"
#include "yb/common/transaction.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus_util.h"
#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus.pb.h"
#include "yb/consensus/metadata.pb.h"
#include "yb/consensus/opid_util.h"
#include "yb/consensus/quorum_util.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/partition.h"

#include "yb/gutil/bind.h"
#include "yb/gutil/casts.h"
#include "yb/gutil/map-util.h"
#include "yb/gutil/stl_util.h"
#include "yb/gutil/strings/escaping.h"
#include "yb/gutil/strings/join.h"
#include "yb/gutil/walltime.h"

#include "yb/master/async_rpc_tasks.h"
#include "yb/master/backfill_index.h"
#include "yb/master/online_schema_change.h"
#include "yb/docdb/object_lock_data.h"
#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_entity_info.pb.h"
#include "yb/master/catalog_entity_parser.h"
#include "yb/master/catalog_loaders.h"
#include "yb/master/catalog_manager_bg_tasks.h"
#include "yb/master/catalog_manager_cdc_bg_tasks.h"
#include "yb/master/catalog_manager_util.h"
#include "yb/master/catalog_manager-internal.h"
#include "yb/master/cdcsdk_manager.h"
#include "yb/master/clone/clone_state_manager.h"
#include "yb/master/cluster_balance.h"
#include "yb/master/encryption_manager.h"
#include "yb/master/leader_epoch.h"
#include "yb/master/master_admin.pb.h"
#include "yb/master/master_client.pb.h"
#include "yb/master/master_cluster.proxy.h"
#include "yb/master/master_dcl.pb.h"
#include "yb/master/master_ddl.pb.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_encryption.pb.h"
#include "yb/master/master_error.h"
#include "yb/master/master_fwd.h"
#include "yb/master/master_heartbeat.pb.h"
#include "yb/master/master_replication.pb.h"
#include "yb/master/master_snapshot_coordinator.h"
#include "yb/master/master_util.h"
#include "yb/master/master.h"
#include "yb/master/object_lock_info_manager.h"
#include "yb/master/permissions_manager.h"
#include "yb/master/post_tablet_create_task_base.h"
#include "yb/master/scoped_leader_shared_lock.h"
#include "yb/master/sys_catalog_constants.h"
#include "yb/master/sys_catalog_initialization.h"
#include "yb/master/sys_catalog_writer.h"
#include "yb/master/sys_catalog.h"
#include "yb/master/system_tablet.h"
#include "yb/master/tablet_creation_limits.h"
#include "yb/master/tablet_split_manager.h"
#include "yb/master/ts_descriptor.h"
#include "yb/master/ts_manager.h"
#include "yb/master/xcluster/xcluster_manager.h"

#include "yb/master/yql_aggregates_vtable.h"
#include "yb/master/yql_auth_resource_role_permissions_index.h"
#include "yb/master/yql_auth_role_permissions_vtable.h"
#include "yb/master/yql_auth_roles_vtable.h"
#include "yb/master/yql_columns_vtable.h"
#include "yb/master/yql_functions_vtable.h"
#include "yb/master/yql_indexes_vtable.h"
#include "yb/master/yql_keyspaces_vtable.h"
#include "yb/master/yql_local_vtable.h"
#include "yb/master/yql_partitions_vtable.h"
#include "yb/master/yql_peers_vtable.h"
#include "yb/master/yql_size_estimates_vtable.h"
#include "yb/master/yql_tables_vtable.h"
#include "yb/master/yql_triggers_vtable.h"
#include "yb/master/yql_types_vtable.h"
#include "yb/master/yql_views_vtable.h"

#include "yb/master/ysql_ddl_verification_task.h"
#include "yb/master/ysql_tablegroup_manager.h"
#include "yb/master/ysql_tablespace_manager.h"
#include "yb/master/ysql/ysql_initdb_major_upgrade_handler.h"
#include "yb/master/ysql/ysql_manager.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/scheduler.h"

#include "yb/tablet/operations/change_metadata_operation.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/tablet_retention_policy.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tserver/remote_bootstrap_client.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver_error.h"
#include "yb/tserver/tserver_shared_mem.h"
#include "yb/tserver/ysql_advisory_lock_table.h"

#include "yb/util/atomic.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/cgroups.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/debug-util.h"
#include "yb/util/flag_validators.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/is_operation_done_result.h"
#include "yb/util/logging.h"
#include "yb/util/metrics.h"
#include "yb/util/monotime.h"
#include "yb/util/net/net_util.h"
#include "yb/util/oid_generator.h"
#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/source_location.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/status.h"
#include "yb/util/stol_utils.h"
#include "yb/util/stopwatch.h"
#include "yb/util/string_case.h"
#include "yb/util/string_util.h"
#include "yb/util/sync_point.h"
#include "yb/util/threadpool.h"
#include "yb/util/to_stream.h"
#include "yb/util/trace.h"
#include "yb/util/tsan_util.h"
#include "yb/util/uuid.h"
#include "yb/util/yb_pg_errcodes.h"

#include "yb/yql/redis/redisserver/redis_constants.h"

using namespace std::literals;
using namespace yb::size_literals;

// The time is temporarly set to 600 sec to avoid hitting the tablet replacement code inherited from
// Kudu. Removing tablet replacement code will be fixed in GH-6006
DEFINE_RUNTIME_int32(tablet_creation_timeout_ms, 600 * 1000,  // 600 sec
    "Timeout used by the master when attempting to create tablet "
    "replicas during table creation.");
TAG_FLAG(tablet_creation_timeout_ms, advanced);

DEFINE_test_flag(bool, disable_tablet_deletion, false,
    "Whether catalog manager should disable tablet deletion.");

DEFINE_test_flag(int32, delay_delete_txn_table_with_missing_tablespace_ms, 0,
    "Delay deleting a transaction status table whose tablespace was dropped.");

DEFINE_test_flag(bool, get_ysql_catalog_version_from_sys_catalog, false,
    "Whether catalog manager should get the ysql catalog version "
    "from the sys_catalog.");

DECLARE_bool(TEST_log_catalog_version_cache_events);

DEFINE_test_flag(uint32, abort_create_table, 0,
    "Fail the creation of a table whose name starts with test_create_abort_. 1 fails it before "
    "the table is written to the sys catalog, and the creation is undone. 2 fails the creation "
    "of an index after the index and its indexed table are written, and the creation is kept.");

// TODO: should this be a test flag?
DEFINE_RUNTIME_int32(catalog_manager_inject_latency_in_delete_table_ms, 0,
    "Number of milliseconds that the master will sleep in DeleteTable.");
TAG_FLAG(catalog_manager_inject_latency_in_delete_table_ms, hidden);

DECLARE_int32(catalog_manager_bg_task_wait_ms);

DECLARE_bool(enable_qos);
DECLARE_bool(enable_tiered_storage);
DEFINE_RUNTIME_int32(qos_max_db_count, 0,
    "Maximum number of YSQL databases allowed per cluster when QoS is enabled "
    "(enable_qos=true). CREATE DATABASE is rejected when the non-template database "
    "count would exceed this limit. Template databases (template0, template1) are "
    "excluded from the count. Set to 0 to disable the limit.");

DEFINE_RUNTIME_int32(replication_factor, 3,
    "Default number of replicas for tables that do not have the num_replicas set. "
    "Note: Changing this at runtime will only affect newly created tables.");
TAG_FLAG(replication_factor, advanced);

DEFINE_RUNTIME_int32(max_create_tablets_per_ts, 50,
    "The number of tablets per TS that can be requested for a new table.");
TAG_FLAG(max_create_tablets_per_ts, advanced);

// TODO: Is this code even useful?
DEFINE_RUNTIME_int32(master_failover_catchup_timeout_ms, 30 * 1000 * yb::kTimeMultiplier,  // 30 sec
    "Amount of time to give a newly-elected leader master to load"
    " the previous master's metadata and become active. If this time"
    " is exceeded, the node crashes.");
TAG_FLAG(master_failover_catchup_timeout_ms, advanced);
TAG_FLAG(master_failover_catchup_timeout_ms, experimental);

DECLARE_bool(master_ignore_deleted_on_load);

// TODO: should this be a test flag?
DEFINE_RUNTIME_bool(catalog_manager_check_ts_count_for_create_table, true,
    "Whether the master should ensure that there are enough live tablet "
    "servers to satisfy the provided replication count before allowing "
    "a table to be created.");
TAG_FLAG(catalog_manager_check_ts_count_for_create_table, hidden);

DEFINE_test_flag(bool, catalog_manager_check_yql_partitions_exist_for_is_create_table_done, true,
    "Whether the master should ensure that all of a table's tablets are "
    "in the YQL system.partitions vtable during the IsCreateTableDone check.");

DEFINE_test_flag(uint64, inject_latency_during_remote_bootstrap_secs, 0,
    "Number of seconds to sleep during a remote bootstrap.");

DEFINE_test_flag(bool, catalog_manager_simulate_system_table_create_failure, false,
    "This is only used in tests to simulate a failure where the table information is "
    "persisted in syscatalog, but the tablet information is not yet persisted and "
    "there is a failure.");

DEFINE_test_flag(bool, fail_table_creation_at_preparing_state, false,
    "This is only used in tests to simulate a failure that occurs when a table in "
    "process of creation is still in PREPARING state.");

DEFINE_test_flag(bool, fail_alter_table_after_commit, false,
    "If true, return an error after in-memory commit of the ALTER TABLE operation."
    "Used to force ALTER to fail at a deterministic spot.");

DEFINE_test_flag(bool, fail_alter_table_sys_catalog_write, false,
    "If true, force the sys-catalog Upsert in UpdateSysCatalogWithNewSchema to fail. Exercises the "
    "ALTER TABLE IO-failure rollback path.");

DEFINE_test_flag(bool, pause_before_send_hinted_election, false,
    "Inside StartElectionIfReady, pause before sending request for hinted election");

DECLARE_string(cluster_uuid);

DEFINE_RUNTIME_int32(transaction_table_num_tablets, 0,
    "Number of tablets to use when creating the transaction status table."
    "0 to use transaction_table_num_tablets_per_tserver.");

DEFINE_RUNTIME_int32(transaction_table_num_tablets_per_tserver, kAutoDetectNumShardsPerTServer,
    "The default number of tablets per tablet server for transaction status table. If the value is "
    "-1, the system automatically determines an appropriate value based on number of CPU cores.");

DEFINE_RUNTIME_bool(auto_create_local_transaction_tables, true,
    "Whether or not to create local transaction status tables automatically on table "
    "creation with a tablespace with placement specified.");

DEFINE_test_flag(bool, name_transaction_tables_with_tablespace_id, false,
    "This is only used in tests to make associating automatically created transaction "
    "tables with their tablespaces easier, and causes transaction tables created "
    "automatically for tablespaces to include the tablespace oid in their names.");

DEFINE_test_flag(bool, consider_all_local_transaction_tables_local, false,
    "This is only used in tests, and forces the catalog manager to return all tablets "
    "of all transaction tables with placements as placement local, regardless of "
    "their placement.");

DEFINE_RUNTIME_bool(master_enable_metrics_snapshotter, false,
    "Should metrics snapshotter be enabled");

DEFINE_NON_RUNTIME_bool(master_enable_deleted_tablet_cleanup, true,
    "Whether the master drops DELETED tablets from its in-memory maps, including when loading "
    "the sys catalog, keeping only a split parent's children so a lookup for it still returns "
    "them. Sys catalog entries are untouched. Set to false to keep DELETED tablets in memory "
    "until their table is dropped.");

DEFINE_RUNTIME_int32(metrics_snapshots_table_num_tablets, 0,
    "Number of tablets to use when creating the metrics snapshots table."
    "0 to use the same default num tablets as for regular tables.");

DEFINE_RUNTIME_bool(disable_index_backfill, false,
    "A kill switch to disable multi-stage backfill for YCQL indexes.");
TAG_FLAG(disable_index_backfill, hidden);

DEFINE_RUNTIME_bool(disable_index_backfill_for_non_txn_tables, true,
    "A kill switch to disable multi-stage backfill for user enforced YCQL indexes. "
    "Note that enabling this feature may cause the create index flow to be slow. "
    "This is needed to ensure the safety of the index backfill process. See also "
    "index_backfill_upperbound_for_user_enforced_txn_duration_ms");
TAG_FLAG(disable_index_backfill_for_non_txn_tables, hidden);

DEFINE_RUNTIME_bool(enable_transactional_ddl_gc, true,
    "A kill switch for transactional DDL GC. Temporary safety measure.");
TAG_FLAG(enable_transactional_ddl_gc, hidden);

// TODO: should this be a test flag?
DEFINE_RUNTIME_bool(hide_pg_catalog_table_creation_logs, false,
    "Whether to hide detailed log messages for PostgreSQL catalog table creation. "
    "This cuts down test logs significantly.");
TAG_FLAG(hide_pg_catalog_table_creation_logs, hidden);

DEFINE_test_flag(int32, simulate_slow_table_create_secs, 0,
    "Simulates a slow table creation by sleeping after the table has been added to memory.");

DEFINE_test_flag(int32, simulate_slow_system_tablet_bootstrap_secs, 0,
    "Simulates a slow tablet bootstrap by adding a sleep before system tablet init.");

DEFINE_test_flag(bool, return_error_if_namespace_not_found, false,
    "Return an error from ListTables if a namespace id is not found in the map");

DEFINE_test_flag(bool, hang_on_namespace_transition, false,
    "Used in tests to simulate a lapse between issuing a namespace op and final processing.");

DEFINE_test_flag(bool, skip_persistence_block_erase_on_drop, false,
    "Skip erasing a YSQL database's persistence block map entry when its drop finishes.");

DEFINE_test_flag(bool, simulate_crash_after_table_marked_deleting, false,
    "Fail DeleteTable after the table and its indexes are written to the sys catalog as DELETING "
    "and before the deletion is applied in memory. This skips tablets deletion.");

DEPRECATE_FLAG(bool, master_drop_table_after_task_response, "11_2022");

DEFINE_test_flag(bool, tablegroup_master_only, false,
    "This is only for MasterTest to be able to test tablegroups without the"
    " transaction status table being created.");

DEFINE_RUNTIME_bool(enable_register_ts_from_raft, true,
    "Whether to register a tserver from the consensus information of a reported tablet.");

DECLARE_int32(tserver_unresponsive_timeout_ms);

DEFINE_test_flag(bool, create_table_leader_hint_min_lexicographic, false,
    "Whether the Master should hint replica with smallest lexicographic rank for each "
    "tablet as leader initially on tablet creation.");

DEFINE_test_flag(int32, num_missing_tablets, 0, "Simulates missing tablets in a table");

DEFINE_RUNTIME_int32(partitions_vtable_cache_refresh_secs, 30,
    "Amount of time to wait before refreshing the system.partitions cached vtable. "
    "If generate_partitions_vtable_on_changes is true and this flag is > 0, then this background "
    "task will update the cached vtable using the internal map. "
    "If generate_partitions_vtable_on_changes is false and this flag is > 0, then this background "
    "task will be responsible for regenerating and updating the entire cached vtable.");

DEFINE_RUNTIME_bool(invalidate_yql_partitions_cache_on_create_table, true,
    "Whether the YCQL system.partitions vtable cache should be invalidated "
    "on a create table. Note that this requires "
    "partitions_vtable_cache_refresh_secs > 0 and "
    "generate_partitions_vtable_on_changes = false in order to take effect. "
    "If set to true, then this will ensure that newly created tables will be seen "
    "immediately in system.partitions.");

DEFINE_RUNTIME_int32(txn_table_wait_min_ts_count, 1,
    "Minimum Number of TS to wait for before creating the transaction status table."
    " Default value is 1. We wait for atleast --replication_factor if this value"
    " is smaller than that");
TAG_FLAG(txn_table_wait_min_ts_count, advanced);

DEFINE_RUNTIME_bool(enable_ysql_tablespaces_for_placement, true,
    "If set, tablespaces will be used for placement of YSQL tables.");

// Change the default value of this flag to false once we declare Colocation GA.
DEFINE_NON_RUNTIME_bool(ysql_legacy_colocated_database_creation, false,
    "Whether to create a legacy colocated database using pre-Colocation GA implementation");
TAG_FLAG(ysql_legacy_colocated_database_creation, advanced);

DEPRECATE_FLAG(int64, tablet_split_size_threshold_bytes, "10_2022");

DEFINE_RUNTIME_int64(tablet_split_low_phase_shard_count_per_node, 1,
    "The per-node tablet leader count until which a table is splitting at the phase 1 threshold, "
    "as defined by tablet_split_low_phase_size_threshold_bytes.");
DEFINE_RUNTIME_int64(tablet_split_high_phase_shard_count_per_node, 24,
    "The per-node tablet leader count until which a table is splitting at the phase 2 threshold, "
    "as defined by tablet_split_high_phase_size_threshold_bytes.");

DEFINE_RUNTIME_int64(tablet_split_low_phase_size_threshold_bytes, 128_MB,
    "The tablet size threshold at which to split tablets in phase 1. "
    "See tablet_split_low_phase_shard_count_per_node.");
DEFINE_RUNTIME_int64(tablet_split_high_phase_size_threshold_bytes, 10_GB,
    "The tablet size threshold at which to split tablets in phase 2. "
    "See tablet_split_high_phase_shard_count_per_node.");
DEFINE_RUNTIME_int64(tablet_force_split_threshold_bytes, 100_GB,
    "The tablet size threshold at which to split tablets regardless of how many tablets "
    "exist in the table already. This should be configured to prevent runaway whale "
    "tablets from forming in your cluster even if both automatic splitting phases have "
    "been finished.");

DEFINE_test_flag(bool, crash_server_on_sys_catalog_leader_affinity_move, false,
    "When set, crash the master process if it performs a sys catalog leader affinity "
    "move.");

DEFINE_test_flag(bool, validate_all_tablet_candidates, false,
    "When set to true, consider any tablet a valid candidate for splitting. "
    "Specifically this flag ensures that ValidateSplitCandidateTable and "
    "ValidateSplitCandidateTablet always return OK and all tablets are considered "
    "valid candidates for splitting.");

DEFINE_test_flag(bool, skip_placement_validation_createtable_api, false,
    "When set, it skips checking that all the tablets of a table have enough tservers"
    " conforming to the table placement policy during CreateTable API call.");

DEFINE_test_flag(int32, slowdown_alter_table_rpcs_ms, 0,
    "Slows down the alter table rpc's send and response handler so that the TServer "
    "has a heartbeat delay and triggers tablet leader change.");

DEFINE_test_flag(bool, reject_delete_not_serving_tablet_rpc, false,
    "Whether to reject DeleteNotServingTablet RPC.");

DEFINE_test_flag(double, crash_after_registering_split_tablets, 0.0,
    "Crash inside CatalogManager::RegisterNewTabletsForSplit after calling Upsert.");

DEFINE_test_flag(bool, error_after_registering_split_tablets, false,
    "Return an error inside CatalogManager::RegisterNewTabletsForSplit "
    "after calling Upsert.");

DEFINE_RUNTIME_bool(enable_delete_truncate_xcluster_replicated_table, false,
    "When set, enables deleting/truncating YCQL tables currently in xCluster replication. "
    "For YSQL tables, deletion is always allowed and TRUNCATE is always disallowed.");

DEFINE_test_flag(bool, sequential_colocation_ids, false,
    "When set, colocation IDs will be assigned sequentially (starting from 20001) "
    "rather than at random. This is especially useful for making pg_regress "
    "tests output consistent and predictable.");

DEFINE_test_flag(string, colocation_ids, "",
    "Comma separated list of colocation ids that should be used for the first created "
    "tables.");

DEFINE_RUNTIME_bool(disable_truncate_table, false,
    "When enabled, truncate table will be disallowed");

DEFINE_RUNTIME_bool(enable_truncate_on_pitr_table, false,
    "When enabled, truncate table will be allowed on PITR tables in YCQL. For PITR tables in YSQL, "
    "truncate is always allowed by default, and it can be turned off by setting the "
    "ysql_yb_enable_alter_table_rewrite autoflag to false.");

DEFINE_test_flag(double, fault_crash_after_registering_split_children, 0.0,
    "Crash after registering the children for a tablet split.");

DEFINE_test_flag(uint64, delay_sys_catalog_reload_secs, 0,
    "Number of seconds to sleep before a sys catalog reload.");

DECLARE_bool(transaction_tables_use_preferred_zones);

DECLARE_string(tmp_dir);

DEFINE_RUNTIME_bool(batch_ysql_system_tables_metadata, true,
    "Whether change metadata operation and SysCatalogTable upserts for ysql system tables during a "
    "create database is performed one by one or batched together");

DEFINE_test_flag(bool, keep_docdb_table_on_ysql_drop_table, false,
    "When enabled does not delete tables from the docdb layer, resulting in YSQL "
    "tables only being dropped in the postgres layer.");

DEFINE_RUNTIME_int32(max_concurrent_delete_replica_rpcs_per_ts, 50,
    "The maximum number of outstanding DeleteReplica RPCs sent to an individual tserver.");

DEFINE_RUNTIME_bool(enable_tablet_split_of_cdcsdk_streamed_tables, true,
    "When set, it enables automatic tablet splitting for tables that are part of a "
    "CDCSDK stream");

DEFINE_RUNTIME_bool(enable_tablet_split_of_replication_slot_streamed_tables, true,
    "When set, it enables automatic tablet splitting for tables that are part of replication "
    "slot's stream metadata");

METRIC_DEFINE_gauge_uint32(cluster, num_tablet_servers_live,
    "Number of live tservers in the cluster", yb::MetricUnit::kUnits,
    "The number of tablet servers that have responded or done a heartbeat "
    "in the time interval defined by the gflag "
    "FLAGS_tserver_unresponsive_timeout_ms.");

METRIC_DEFINE_gauge_uint32(cluster, num_tablet_servers_dead,
    "Number of dead tservers in the cluster", yb::MetricUnit::kUnits,
    "The number of tablet servers that have not responded or done a "
    "heartbeat in the time interval defined by the gflag "
    "FLAGS_tserver_unresponsive_timeout_ms.");

METRIC_DEFINE_gauge_uint64(cluster, max_follower_heartbeat_delay, "The maximum heartbeat delay "
    "among all master followers",
    yb::MetricUnit::kMilliseconds,
    "The number of milliseconds since the master leader has ACK'd a "
    "heartbeat from all peers of the system catalog tablet. The master "
    "leader does not ACK heartbeats from peers that have fallen behind due "
    "to WAL GC so such peers will cause this metric to increase "
    "indefinitely.");

METRIC_DEFINE_counter(cluster, create_table_too_many_tablets,
    "How many CreateTable requests have failed due to too many tablets", yb::MetricUnit::kRequests,
    "The number of CreateTable request errors due to attempting to create too many tablets.");

METRIC_DEFINE_counter(cluster, backfill_aborted,
    "Number of index backfills aborted on the master",
    yb::MetricUnit::kRequests,
    "Counts BackfillTable::Abort invocations on the master.");

DEFINE_test_flag(bool, duplicate_addtabletotablet_request, false,
    "Send a duplicate AddTableToTablet request to the tserver to simulate a retry.");

DEFINE_test_flag(bool, create_table_in_running_state, false,
    "In master-only tests, create tables in the running state without waiting for tablet creation, "
    "as we will not have any tablet servers.");

DEFINE_test_flag(bool, pause_before_upsert_ysql_sys_table, false,
                 "Pause before upserting a table in CreateYsqlSysTable.");

DEFINE_test_flag(bool, create_table_with_empty_pgschema_name, false,
    "Create YSQL tables with an empty pgschema_name field in their schema.");

DEFINE_test_flag(bool, create_table_with_empty_namespace_name, false,
    "Create YSQL tables with an empty namespace_name field in their schema.");

DEFINE_test_flag(int32, delay_split_registration_secs, 0,
    "Delay creating child tablets and upserting them to sys catalog");

DECLARE_bool(ysql_yb_enable_colocated_tables_with_tablespaces);
namespace deprecated_flag_do_not_use {
DECLARE_bool(ysql_enable_colocated_tables_with_tablespaces);
}

DEFINE_test_flag(bool, pause_pg_catalog_versions_cache_refresh, false,
    "When true, RefreshPgCatalogVersionCache() returns without doing anything, for both its "
    "periodic caller and the on-demand caller at DDL commit "
    "(ysql_ddl_handler.cc). TEST_simulate_catalog_version_refresh_failure only stops the "
    "periodic task, which is not enough to make the cache fall behind: every DDL commit "
    "refreshes it on demand. Tests that need a cache genuinely behind pg_yb_catalog_version "
    "must use this flag.");

DEFINE_NON_RUNTIME_bool(enable_heartbeat_pg_catalog_versions_cache, true,
    "Whether to enable the use of heartbeat catalog versions cache for the "
    "pg_yb_catalog_version table which can help to reduce the number of reads "
    "from the table. This is more useful when there are many databases and/or "
    "many tservers in the cluster.");

DEFINE_test_flag(string, block_alter_table, "",
    "If non-empty, the specified alter table step is blocked. Possible values are "
    "\"alter_schema\" (blocks the schema from being altered), \"post_name_reservation\" (blocks "
    "a rename after its new name is reserved and before the table's COW write lock is taken), "
    "\"sys_catalog_write\" (blocks after the COW write lock is taken and before the sys-catalog "
    "write starts), and \"completion\" (blocks the service completion of the alter table "
    "request)");

DECLARE_bool(master_enable_universe_uuid_heartbeat_check);

DECLARE_int32(heartbeat_interval_ms);

DEFINE_RUNTIME_bool(master_join_existing_universe, false,
    "This flag helps prevent the accidental creation of a new universe. If the master_addresses "
    "flag is misconfigured or the on disk state of a master is wiped out the master could create a "
    "fresh universe, causing inconsistency with other masters in the universe and potential data "
    "loss. Setting this flag will prevent a master from creating a fresh universe regardless of "
    "other factors. To create a new universe with a new group of masters, unset this flag. Set "
    "this flag on all new and existing master processes once the universe creation completes.");

DEFINE_RUNTIME_uint32(initial_tserver_registration_duration_secs,
    yb::master::kDelayAfterFailoverSecs,
    "Amount of time to wait between becoming master leader and relying on all live TServers having "
    "registered.");
TAG_FLAG(initial_tserver_registration_duration_secs, advanced);

DEFINE_NON_RUNTIME_bool(emergency_repair_mode, false,
    "Starts yb-master in emergency repair mode where CatalogManager is not started.");
TAG_FLAG(emergency_repair_mode, advanced);
TAG_FLAG(emergency_repair_mode, unsafe);

DEPRECATE_FLAG(bool, vector_index_use_hnswlib, "02_2026");
DEPRECATE_FLAG(bool, vector_index_use_yb_hnsw, "02_2026");

static constexpr char kYbHnswUsearch[] = "yb_hnsw_usearch";
static constexpr char kYbHnswHnswlib[] = "yb_hnsw_hnswlib";

DEFINE_RUNTIME_string(vector_index_backend, kYbHnswHnswlib,
    "Which vector index backend to use. Options are \"yb_hnsw_usearch\" and \"yb_hnsw_hnswlib\".");

DEFINE_validator(vector_index_backend,
    FLAG_IN_SET_VALIDATOR(kYbHnswUsearch, kYbHnswHnswlib));

TAG_FLAG(vector_index_backend, hidden);
TAG_FLAG(vector_index_backend, advanced);

DEFINE_RUNTIME_bool(vector_index_store_payload, false,
    "Whether newly created tables and vector indexes replace the vector reverse mapping "
    "with a payload attached to every vector in the index chunks. The payload carries the ybctid, "
    "so search resolves rows without the reverse mapping, and such a table writes no reverse "
    "mapping entries, only the tombstones of deleted vectors. The value is fixed for a table and "
    "for an index when it is created, and indexes of a table that writes no reverse mapping always "
    "store the payload. Creating an index that stores the payload fails on a table that writes the "
    "reverse mapping without owning it, see enable_table_owned_vector_reverse_mapping. "
    "Experimental and disabled by default: searches still read the rows of deleted vectors, and an "
    "older release fails to open the vector indexes of such a table.");

DEFINE_RUNTIME_uint32(vector_index_tenant_hash_group_and_range_components, 0,
    "Temporary, until the tenant of a vector index can be specified when the index is created, "
    "see #35312. Number of leading primary-key components that identify the vector tenant and are "
    "stored in the payload of newly created vector indexes, see vector_index_store_payload. All "
    "hash columns form a single hash-group component, followed by one component per range column. "
    "0 means vectors have no tenant. Applies only to the yb_hnsw_hnswlib backend. The tenant never "
    "covers the full primary key: values greater than or equal to the number of components use all "
    "components but the last one, so a single-component primary key has no tenant. The value is "
    "fixed when the index is created. Older releases cannot read payloads and vector index chunks "
    "created with a nonzero value and may write vectors without their tenant, so keep it 0 until "
    "the upgrade to this release is finalized.");
TAG_FLAG(vector_index_tenant_hash_group_and_range_components, experimental);

DEFINE_RUNTIME_AUTO_bool(enable_table_owned_vector_reverse_mapping, kExternal, false, true,
    "When true, newly created YSQL tables hold vector reverse mapping ownership. "
    "Such tables write vector reverse mappings on row insert/update regardless of "
    "whether a vector index exists, and vector index backfill skips reverse mapping.");

DEFINE_test_flag(int32, table_owned_vector_reverse_mapping, -1,
    "When > -1, override owns_vector_reverse_mapping during YSQL table creation.");

DEFINE_test_flag(int32, system_table_num_tablets, -1,
    "Number of tablets to use when creating the system tables. "
    "If -1, the number of tablets will follow the value provided in the CreateTable request.");

DEFINE_RUNTIME_AUTO_bool(enable_tablespace_based_transaction_placement, kLocalPersisted,
    false, true,
    "Enable support for tablespace-based transaction locality.");

// AutoFlag so that no index is left pending forever: (1) an old master that becomes leader before
// the CREATE INDEX transaction is verified does not finalize the index, and (2) after a rollback,
// indexes that were still pending stay pending, and nothing finalizes them on re-upgrade.
DEFINE_RUNTIME_AUTO_bool(enable_ysql_index_birth_time_state, kLocalPersisted, false, true,
    "Track state for a YSQL index whether birth_time is set or pending "
    "(IndexInfoPB.birth_time_state). This is required to decide if reads should throw a retryable "
    "error if the birth time is not yet final to avoid inconsistent results.");

DEFINE_test_flag(bool, fail_yugabyte_namespace_creation_on_second_attempt, false,
    "Fail CopyPgsqlSysTables for yugabyte database on the second creation attempt "
    "to simulate failure during pg_restore phase of YSQL major upgrade");

DEFINE_test_flag(bool, enable_multi_way_tablet_split, false,
    "Enable splitting a tablet into more than two child tablets");

DEFINE_test_flag(bool, cdcsdk_disable_stream_drop_during_db_drop, false,
    "When enabled, the DeleteNamespace workflow won't mark associated CDCSDK streams as DELETING.");

DEFINE_test_flag(int32, delay_at_start_of_schedule_post_tablet_create_tasks_ms, 0,
    "Sleep at the start of SchedulePostTabletCreationTasks.");

DECLARE_bool(create_initial_sys_catalog_snapshot);
DECLARE_bool(enable_pg_cron);
DECLARE_bool(enable_truncate_cdcsdk_table);
DECLARE_bool(enable_ysql);
DECLARE_bool(enable_table_rewrite_for_cdcsdk_table);
DECLARE_bool(cdcsdk_use_dropped_table_list_for_cleanup);
DECLARE_bool(ysql_yb_enable_ddl_savepoint_support);
DECLARE_bool(ysql_yb_enable_implicit_dynamic_tables_logical_replication);
DECLARE_bool(ysql_yb_enable_replica_identity);
DECLARE_string(initial_sys_catalog_snapshot_path);
DECLARE_bool(cdc_enable_dynamic_schema_changes);
DECLARE_bool(TEST_cdc_add_dynamic_index_to_state_table);

namespace yb::master {

using std::shared_ptr;
using std::string;
using std::vector;
using std::set;
using std::min;

using namespace std::placeholders;

using consensus::kMinimumTerm;
using consensus::CONSENSUS_CONFIG_COMMITTED;
using consensus::CONSENSUS_CONFIG_ACTIVE;
using consensus::Consensus;
using consensus::ConsensusStatePB;
using consensus::GetConsensusRole;
using consensus::PeerMemberType;
using consensus::RaftPeerPB;
using consensus::StartRemoteBootstrapRequestPB;
using dockv::Partition;
using dockv::PartitionSchema;
using rpc::RpcContext;
using server::MonitoredTask;
using tablet::TABLET_DATA_DELETED;
using tablet::TABLET_DATA_TOMBSTONED;
using tablet::TabletDataState;
using tablet::RaftGroupMetadataPtr;
using tablet::TabletPeer;
using tablet::RaftGroupStatePB;
using yb::server::MasterAddressesToString;

using yb::client::YBSchema;
using yb::client::YBSchemaBuilder;

// Macros to access index information in CATALOG.
//
// NOTES from file master.proto for SysTablesEntryPB.
// - For index table: [to be deprecated and replaced by "index_info"]
//     optional bytes indexed_table_id = 13; // Indexed table id of this index.
//     optional bool is_local_index = 14 [ default = false ];  // Whether this is a local index.
//     optional bool is_unique_index = 15 [ default = false ]; // Whether this is a unique index.
// - During transition period, we have to consider both fields and the following macros help
//   avoiding duplicate protobuf version check thru out our code.

const std::string& GetIndexedTableId(const SysTablesEntryPB& pb) {
  return pb.has_index_info() ? pb.index_info().indexed_table_id() : pb.indexed_table_id();
}

namespace {

#define PROTO_GET_IS_LOCAL(tabpb) \
  (tabpb.has_index_info() ? tabpb.index_info().is_local() \
                          : tabpb.is_local_index())

#define PROTO_GET_IS_UNIQUE(tabpb) \
  (tabpb.has_index_info() ? tabpb.index_info().is_unique() \
                          : tabpb.is_unique_index())


#define PROTO_PTR_IS_INDEX(tabpb) \
  (tabpb->has_index_info() || !tabpb->indexed_table_id().empty())

#define PROTO_PTR_IS_TABLE(tabpb) \
  (!tabpb->has_index_info() && tabpb->indexed_table_id().empty())

#if (0)
// Once the deprecated fields are obsolete, the above macros should be defined as the following.
#define GetIndexedTableId(tabpb) (tabpb.index_info().indexed_table_id())
#define PROTO_GET_IS_LOCAL(tabpb) (tabpb.index_info().is_local())
#define PROTO_GET_IS_UNIQUE(tabpb) (tabpb.index_info().is_unique())
#define PROTO_IS_INDEX(tabpb) (tabpb.has_index_info())
#define PROTO_IS_TABLE(tabpb) (!tabpb.has_index_info())
#define PROTO_PTR_IS_INDEX(tabpb) (tabpb->has_index_info())
#define PROTO_PTR_IS_TABLE(tabpb) (!tabpb->has_index_info())

#endif

class IndexInfoBuilder {
 public:
  explicit IndexInfoBuilder(IndexInfoPB* index_info) : index_info_(*index_info) {
    DVLOG(3) << " After " << __PRETTY_FUNCTION__ << " index_info_ is " << yb::ToString(index_info_);
  }

  void ApplyProperties(const TableId& indexed_table_id, bool is_local, bool is_unique) {
    index_info_.set_indexed_table_id(indexed_table_id);
    index_info_.set_version(0);
    index_info_.set_is_local(is_local);
    index_info_.set_is_unique(is_unique);
    DVLOG(3) << " After " << __PRETTY_FUNCTION__ << " index_info_ is " << yb::ToString(index_info_);
  }

  Status ApplyColumnMapping(const Schema& indexed_schema, const Schema& index_schema) {
    for (size_t i = 0; i < index_schema.num_columns(); i++) {
      const auto& col_name = index_schema.column(i).name();
      const auto indexed_col_idx = indexed_schema.find_column(col_name);
      if (PREDICT_FALSE(indexed_col_idx == Schema::kColumnNotFound)) {
        return STATUS(NotFound, "The indexed table column does not exist", col_name);
      }
      auto* col = index_info_.add_columns();
      col->set_column_id(index_schema.column_id(i));
      col->set_indexed_column_id(indexed_schema.column_id(indexed_col_idx));
    }
    index_info_.set_hash_column_count(narrow_cast<uint32_t>(index_schema.num_hash_key_columns()));
    index_info_.set_range_column_count(narrow_cast<uint32_t>(index_schema.num_range_key_columns()));

    for (size_t i = 0; i < indexed_schema.num_hash_key_columns(); i++) {
      index_info_.add_indexed_hash_column_ids(indexed_schema.column_id(i));
    }
    for (size_t i = indexed_schema.num_hash_key_columns(); i < indexed_schema.num_key_columns();
        i++) {
      index_info_.add_indexed_range_column_ids(indexed_schema.column_id(i));
    }
    DVLOG(3) << " After " << __PRETTY_FUNCTION__ << " index_info_ is " << yb::ToString(index_info_);
    return Status::OK();
  }

 private:
  IndexInfoPB& index_info_;
};

MasterErrorPB_Code NamespaceMasterError(SysNamespaceEntryPB_State state) {
  switch (state) {
    case SysNamespaceEntryPB::PREPARING: FALLTHROUGH_INTENDED;
    case SysNamespaceEntryPB::DELETING:
      return MasterErrorPB::IN_TRANSITION_CAN_RETRY;
    case SysNamespaceEntryPB::DELETED: FALLTHROUGH_INTENDED;
    case SysNamespaceEntryPB::FAILED: FALLTHROUGH_INTENDED;
    case SysNamespaceEntryPB::RUNNING:
      return MasterErrorPB::INTERNAL_ERROR;
    default:
      FATAL_INVALID_ENUM_VALUE(SysNamespaceEntryPB_State, state);
  }
}

size_t GetNameMapperIndex(YQLDatabase db_type) {
  switch (db_type) {
    case YQL_DATABASE_UNKNOWN: break;
    case YQL_DATABASE_CQL: return 1;
    case YQL_DATABASE_PGSQL: return 2;
    case YQL_DATABASE_REDIS: return 3;
  }
  CHECK(false) << "Unexpected db type " << db_type;
  return 0;
}

bool IsIndexBackfillEnabled(TableType table_type, bool is_transactional) {
  // Fetch the runtime flag to prevent any issues from the updates to flag while processing.
  const bool disabled =
      (table_type == PGSQL_TABLE_TYPE
          ? FLAGS_ysql_disable_index_backfill
          : FLAGS_disable_index_backfill ||
      (!is_transactional && FLAGS_disable_index_backfill_for_non_txn_tables));
  return !disabled;
}

constexpr auto kDefaultYQLPartitionsRefreshBgTaskSleep = 10s;

int GetTransactionTableNumShardsPerTServer() {
  // GHI #30087. This logic does not seem to be reliable.
  // 1. This code is exercised during yb-master startup
  //  and looks at CPU cores on yb-master leader node,
  //  and not the CPU cores for tservers that host these tablets.
  // 2. Even with an explicit change to transaction_table_num_tablets_per_tserver
  //  value (and reboot), the number of tablets for the existing
  //  transaction status tables will not be changed.
  //
  // With GHI #29555 code to automatically add tablets
  // when config changes (on reboot) or tservers are added, we can replace
  // this with a simple default irrespective of CPU cores.
  // GHI #30087 tracks that.
  int value = 8;
  if (IsTsan()) {
    value = 2;
  } else if (NumEffectiveCPUs() <= 2) {
    value = 4;
  }
  return value;
}

void InitMasterFlags() {
  yb::InitCommonFlags();
  if (FLAGS_transaction_table_num_tablets_per_tserver ==
      kAutoDetectNumShardsPerTServer) {
    const auto value = GetTransactionTableNumShardsPerTServer();
    VLOG(1) << "Auto setting FLAGS_transaction_table_num_tablets_per_tserver to " << value;
    CHECK_OK(SET_FLAG_DEFAULT_AND_CURRENT(transaction_table_num_tablets_per_tserver, value));
  }
}

Result<bool> DoesTableExist(const Result<TableInfoPtr>& result) {
  if (result.ok()) {
    return true;
  }
  if (result.status().IsNotFound()
      && MasterError(result.status()) == MasterErrorPB::OBJECT_NOT_FOUND) {
    return false;
  }
  return result.status();
}

// Orders all servers in the masters argument by their score in ascending order. Scores are inverse
// priorities, i.e. masters with lower scores have a greater priority to act as the sys catalog
// tablet leader. Scores are computed from the affinitized_zones and the blacklist. All masters with
// a score greater than or equal to the current leader are dropped from the list. Also returns a
// bool which is true if the current leader is a valid choice for the sys catalog tablet leader.
//
// If a master is blacklisted, it has the highest possible score.
// Otherwise if a master is not in any affinitized zone, it has the second highest score.
// Otherwise the score of a master is the index of its placement zone in the affinitized_zones
// input.
const std::pair<std::vector<std::pair<ServerEntryPB, size_t>>, bool>
GetMoreEligibleSysCatalogLeaders(
    const vector<AffinitizedZonesSet>& affinitized_zones, const BlacklistSet& blacklist,
    const std::vector<ServerEntryPB>& masters, const ServerRegistrationPB& current_leader) {
  auto get_score = [&](const ServerRegistrationPB& registration) {
    if (IsBlacklisted(registration, blacklist)) {
      return affinitized_zones.size() + 1;
    }
    const auto& ci = registration.cloud_info();
    for (size_t i = 0; i < affinitized_zones.size(); ++i) {
      if (std::any_of(
              affinitized_zones[i].begin(), affinitized_zones[i].end(),
              [&ci](const CloudInfoPB& zone) {
                return CloudInfoContainsCloudInfo(zone, ci);
              })) {
        return i;
      }
    }
    return affinitized_zones.size();
  };

  auto my_score = get_score(current_leader);
  std::vector<std::pair<ServerEntryPB, size_t>> scored_masters;
  for (const auto& master : masters) {
    auto master_score = get_score(master.registration());
    if (master_score < my_score) {
      scored_masters.emplace_back(master, get_score(master.registration()));
    }
  }

  std::sort(scored_masters.begin(), scored_masters.end(), [](const auto& lhs, const auto& rhs) {
    return lhs.second < rhs.second;
  });
  return {scored_masters, my_score == 0 || my_score < affinitized_zones.size()};
}

// Sets basic fields in the TabletLocationsPB proto that are always filled regardless of the
// PartitionsOnly parameter.
void InitializeTabletLocationsPB(
    const TabletId& tablet_id, const SysTabletsEntryPB& pb, TabletLocationsPB* locs_pb) {
  locs_pb->set_table_id(pb.table_id());
  locs_pb->set_tablet_id(tablet_id);
  locs_pb->mutable_partition()->CopyFrom(pb.partition());
  locs_pb->set_split_depth(pb.split_depth());
  locs_pb->set_split_parent_tablet_id(pb.split_parent_tablet_id());
}

IndexStatusPB::BackfillStatus GetBackfillStatus(IndexPermissions permissions) {
  switch (permissions) {
    case INDEX_PERM_READ_WRITE_AND_DELETE:
      return IndexStatusPB::BACKFILL_SUCCESS;
    case INDEX_PERM_DELETE_ONLY:                     [[fallthrough]];
    case INDEX_PERM_WRITE_AND_DELETE:                [[fallthrough]];
    case INDEX_PERM_DO_BACKFILL:                     [[fallthrough]];
    case INDEX_PERM_WRITE_AND_DELETE_WHILE_REMOVING: [[fallthrough]];
    case INDEX_PERM_DELETE_ONLY_WHILE_REMOVING:      [[fallthrough]];
    case INDEX_PERM_INDEX_UNUSED:                    [[fallthrough]];
    case INDEX_PERM_NOT_USED:
      return IndexStatusPB::BACKFILL_UNKNOWN;
  }
  FATAL_INVALID_ENUM_VALUE(IndexPermissions, permissions);
}

IndexStatusPB::BackfillStatus GetBackfillStatus(const IndexInfoPB& index) {
  // It is expected index permissions are always specified.
  return index.has_index_permissions() ? GetBackfillStatus(index.index_permissions())
                                       : IndexStatusPB::BACKFILL_UNKNOWN;
}

bool IsPgCronJobTable(const CreateTableRequestPB& req) {
  if (req.has_internal_table_type()) {
    return req.internal_table_type() == InternalTableType::PG_CRON_JOB_TABLE;
  }

  // (DEPRECATE_EOL 2.27) In upgrade mode - process request from old TS.
  return req.has_schema() && req.schema().deprecated_pgschema_name() == "cron" &&
         req.name() == "job";
}

bool IsXClusterDDLReplicationTable(const CreateTableRequestPB& req) {
  if (req.has_internal_table_type()) {
    return req.internal_table_type() == InternalTableType::XCLUSTER_DDL_REPLICATION_TABLE;
  }

  // (DEPRECATE_EOL 2.27) In upgrade mode - process request from old TS.
  return req.has_schema() &&
         req.schema().deprecated_pgschema_name() == xcluster::kDDLQueuePgSchemaName &&
         (req.name() == xcluster::kDDLQueueTableName ||
          req.name() == xcluster::kDDLReplicatedTableName);
}

Result<QLWriteRequestPB::QLStmtType> ToQLStmtType(
    WriteSysCatalogEntryRequestPB::WriteOp pb_op_type) {
  switch (pb_op_type) {
    case WriteSysCatalogEntryRequestPB::SYS_CATALOG_INSERT:
      return QLWriteRequestPB::QL_STMT_INSERT;
    case WriteSysCatalogEntryRequestPB::SYS_CATALOG_UPDATE:
      return QLWriteRequestPB::QL_STMT_UPDATE;
    case WriteSysCatalogEntryRequestPB::SYS_CATALOG_DELETE:
      return QLWriteRequestPB::QL_STMT_DELETE;
  }

  return STATUS_FORMAT(
      InvalidArgument, "Unsupported type $0",
      WriteSysCatalogEntryRequestPB::WriteOp_Name(pb_op_type));
}

void RemoveTableIdsFromTabletInfo(
    TabletInfoPtr tablet_info, TabletInfo::WriteLock& tablet_info_l,
    const std::unordered_set<TableId>& tables_to_remove) {
  if (tablet_info_l->pb.hosted_tables_mapped_by_parent_id()) {
    tablet_info->RemoveTableIds(tables_to_remove);
    return;
  }

  google::protobuf::RepeatedPtrField<std::string> new_table_ids;
  for (auto& table_id : *tablet_info_l.mutable_data()->pb.mutable_table_ids()) {
    if (!tables_to_remove.contains(table_id)) {
      *new_table_ids.Add() = std::move(table_id);
    }
  }
  tablet_info_l.mutable_data()->pb.mutable_table_ids()->Swap(&new_table_ids);
}

// Helper function for CleanUpDeletedTables. Not intended for general use.
Status PersistCleanUpOfDeletedTables(
    CatalogManager& cm, const LeaderEpoch& epoch, std::vector<TableInfo*>&& tables,
    std::vector<std::pair<TableInfo::WriteLock, TransactionId>> table_locks,
    const TabletInfoPtr& sys_catalog_tablet_info) {
  if (tables.empty()) {
    return Status::OK();
  }
  std::unordered_set<TableId> sys_table_ids;
  for (const auto& table : tables) {
    if (table->is_system()) {
      sys_table_ids.emplace(table->id());
    }
  }
  std::optional<TabletInfo::WriteLock> sys_tablet_l;
  if (!sys_table_ids.empty()) {
    sys_tablet_l = sys_catalog_tablet_info->LockForWrite();
    master::RemoveTableIdsFromTabletInfo(sys_catalog_tablet_info, *sys_tablet_l, sys_table_ids);

    RETURN_NOT_OK(cm.sys_catalog()->Upsert(epoch, tables, sys_catalog_tablet_info));
  } else {
    RETURN_NOT_OK(cm.sys_catalog()->Upsert(epoch, tables));
  }
  for (auto& [lock, _] : table_locks) {
    lock.Commit();
  }
  if (sys_tablet_l) {
    sys_tablet_l->Commit();
  }
  DCHECK_EQ(tables.size(), table_locks.size());
  for (size_t i = 0; i < tables.size(); ++i) {
    auto table = tables[i];
    auto transaction_id = table_locks[i].second;
    // Clean up any DDL verification state that is waiting for this table to start deleting.
    if (transaction_id.IsNil()) {
      continue;
    }
    VLOG(3) << "Cleanup transactions for deleted table " << table->id();
    cm.RemoveDdlTransactionState(table->id(), {transaction_id});
  }
  return Status::OK();
}

}  // anonymous namespace

////////////////////////////////////////////////////////////
// CatalogManager
////////////////////////////////////////////////////////////

CatalogManager::NamespaceInfoMap& CatalogManager::NamespaceNameMapper::operator[](
    YQLDatabase db_type) {
  return typed_maps_[GetNameMapperIndex(db_type)];
}

const CatalogManager::NamespaceInfoMap& CatalogManager::NamespaceNameMapper::operator[](
    YQLDatabase db_type) const {
  return typed_maps_[GetNameMapperIndex(db_type)];
}

void CatalogManager::NamespaceNameMapper::clear() {
  for (auto& m : typed_maps_) {
    m.clear();
  }
}

std::vector<scoped_refptr<NamespaceInfo>> CatalogManager::NamespaceNameMapper::GetAll() const {
  std::vector<scoped_refptr<NamespaceInfo>> result;
  for (const auto& map : typed_maps_) {
    for (const auto& [_, ns_info] : map) {
      if (ns_info) {
        result.emplace_back(ns_info);
      }
    }
  }

  return result;
}

CatalogManager::CatalogManager(Master* master, SysCatalogTable* sys_catalog)
    : master_(DCHECK_NOTNULL(master)),
      sys_catalog_(DCHECK_NOTNULL(sys_catalog)),
      tablet_exists_(false),
      state_(kConstructed),
      load_balance_policy_(std::make_unique<ClusterLoadBalancer>(this)),
      tablegroup_manager_(std::make_unique<YsqlTablegroupManager>()),
      object_lock_info_manager_(std::make_unique<ObjectLockInfoManager>(*master_, *this)),
      permissions_manager_(std::make_unique<PermissionsManager>(this)),
      tasks_tracker_(new TasksTracker(IsUserInitiated::kFalse)),
      jobs_tracker_(new TasksTracker(IsUserInitiated::kTrue)),
      encryption_manager_(new EncryptionManager()),
      tablespace_manager_(std::make_shared<YsqlTablespaceManager>(nullptr, nullptr)),
      cdc_stream_alter_table_throttler_([this]() -> uint64_t {
        return GetCDCStreamAlterTableRpcLimit();
      }) {
  RWCLock::SetConflictingMutex(&mutex_);
  InitMasterFlags();
  CHECK_OK(ThreadPoolBuilder("leader-initialization")
               .set_max_threads(1)
               .Build(&leader_initialization_pool_));
  CHECK_OK(ThreadPoolBuilder("CatalogManagerBGTasks").Build(&background_tasks_thread_pool_));
  // Warning: limiting the number of threads on this pool can lead to deadlocks.  See, for example,
  // #26617.
  CHECK_OK(ThreadPoolBuilder("async-tasks").unlimited_threads().Build(&async_task_pool_));
  CHECK_OK(sys_catalog_->Start(Bind(&CatalogManager::ElectedAsLeaderCb, Unretained(this))));
  cdcsdk_manager_ = std::make_unique<CdcsdkManager>(*master_, *this, *sys_catalog_);
  xcluster_manager_ = std::make_unique<XClusterManager>(*master_, *this, *sys_catalog_);
  ysql_manager_ = std::make_unique<YsqlManager>(*master_, *this, *sys_catalog_);
  online_schema_change_ = std::make_unique<OnlineSchemaChangeController>(master_, this);
}

CatalogManager::~CatalogManager() {
  if (StartShutdown()) {
    CompleteShutdown();
  }
}

Status CatalogManager::Init() {
  {
    std::lock_guard l(state_lock_);
    CHECK_EQ(kConstructed, state_);
    state_ = kStarting;
  }

  // Initialize the metrics emitted by the catalog manager.
  load_balance_policy_->InitMetrics();

  metric_num_tablet_servers_live_ =
    METRIC_num_tablet_servers_live.Instantiate(master_->metric_entity_cluster(), 0);

  metric_num_tablet_servers_dead_ =
    METRIC_num_tablet_servers_dead.Instantiate(master_->metric_entity_cluster(), 0);

  metric_create_table_too_many_tablets_ =
      METRIC_create_table_too_many_tablets.Instantiate(master_->metric_entity_cluster());

  metric_backfill_aborted_ =
      METRIC_backfill_aborted.Instantiate(master_->metric_entity_cluster());

  metric_max_follower_heartbeat_delay_ =
    METRIC_max_follower_heartbeat_delay.Instantiate(master_->metric_entity_cluster(), 0);

  cdc_state_table_ = std::make_unique<cdc::CDCStateTable>(master_->cdc_state_client_future());

  RETURN_NOT_OK(xcluster_manager_->Init());

  RETURN_NOT_OK_PREPEND(InitSysCatalogAsync(),
                        "Failed to initialize sys tables async");

  object_lock_info_manager_->Start();

  if (PREDICT_FALSE(FLAGS_TEST_simulate_slow_system_tablet_bootstrap_secs > 0)) {
    LOG_WITH_PREFIX(INFO) << "Simulating slow system tablet bootstrap";
    SleepFor(MonoDelta::FromSeconds(FLAGS_TEST_simulate_slow_system_tablet_bootstrap_secs));
  }

  // WaitUntilRunning() must run outside of the lock as to prevent
  // deadlock. This is safe as WaitUntilRunning waits for another
  // thread to finish its work and doesn't itself depend on any state
  // within CatalogManager. Need not start sys catalog or background tasks
  // when we are started in shell mode.
  if (!master_->opts().IsShellMode()) {
    RETURN_NOT_OK(GetUniverseKeyRegistryFromOtherMastersAsync());
    RETURN_NOT_OK(EnableBgTasks());
  }

  // Cache the server registration even for shell mode masters. See
  // https://github.com/yugabyte/yugabyte-db/issues/8065.
  RETURN_NOT_OK(GetRegistration(&server_registration_));

  {
    std::lock_guard l(state_lock_);
    CHECK_EQ(kStarting, state_);
    state_ = kRunning;
  }

  RETURN_NOT_OK(RegisterFlagCallbacks());

  Started();

  return Status::OK();
}

XClusterManagerIf* CatalogManager::GetXClusterManager() {
  return xcluster_manager_.get();
}

YsqlManagerIf& CatalogManager::GetYsqlManager() { return GetYsqlManagerImpl(); }

Status CatalogManager::ElectedAsLeaderCb() {
  if (FLAGS_emergency_repair_mode) {
    // In this mode the sys_catalog leader will not start CatalogManager. The only operations that
    // can be performed in this mode are DumpSysCatalogEntries and WriteSysCatalogEntry.
    return Status::OK();
  }

  time_elected_leader_.store(MonoTime::Now());
  return leader_initialization_pool_->SubmitClosure(
      Bind(&CatalogManager::LoadSysCatalogDataTask, Unretained(this)));
}

Status CatalogManager::WaitUntilCaughtUpAsLeader(const MonoDelta& timeout) {
  string uuid = master_->fs_manager()->uuid();
  auto tablet = VERIFY_RESULT(tablet_peer()->shared_tablet());
  auto consensus = VERIFY_RESULT(tablet_peer()->GetConsensus());
  ConsensusStatePB cstate = consensus->ConsensusState(CONSENSUS_CONFIG_ACTIVE);
  if (!cstate.has_leader_uuid() || cstate.leader_uuid() != uuid) {
    return STATUS_FORMAT(IllegalState,
        "Node $0 not leader. Consensus state: $1", uuid, cstate.ShortDebugString());
  }

  // Wait for all transactions to be committed.
  const CoarseTimePoint deadline = CoarseMonoClock::now() + timeout;
  {
    tablet::HistoryCutoffPropagationDisabler disabler(tablet->RetentionPolicy());
    RETURN_NOT_OK(tablet_peer()->operation_tracker()->WaitForAllToFinish(timeout));
  }

  RETURN_NOT_OK(consensus->WaitForLeaderLeaseImprecise(deadline));
  return Status::OK();
}

void CatalogManager::LoadSysCatalogDataTask() {
  if (FLAGS_TEST_delay_sys_catalog_reload_secs > 0) {
    LOG(INFO) << "Sleeping for " << FLAGS_TEST_delay_sys_catalog_reload_secs
              << " secs due to fault injection by test";
    SleepFor(MonoDelta::FromSeconds(FLAGS_TEST_delay_sys_catalog_reload_secs));
  }
  auto consensus_result = tablet_peer()->GetConsensus();
  if (!consensus_result) {
    // This could happen for e.g. during a shutdown.
    LOG_WITH_PREFIX(WARNING) << "Could not get consensus for sys catalog tablet: "
                             << consensus_result.status();
    return;
  }
  auto& consensus = consensus_result.get();

  const int64_t term = consensus->ConsensusState(CONSENSUS_CONFIG_ACTIVE).current_term();
  Status s = WaitUntilCaughtUpAsLeader(
      MonoDelta::FromMilliseconds(FLAGS_master_failover_catchup_timeout_ms));

  int64_t term_after_wait = consensus->ConsensusState(CONSENSUS_CONFIG_ACTIVE).current_term();
  if (term_after_wait != term) {
    // If we got elected leader again while waiting to catch up then we will get another callback to
    // update state from sys_catalog, so bail now.
    //
    // If we failed when waiting, i.e. could not acquire a leader lease, this could be due to us
    // becoming a follower. If we're not partitioned away, we'll know about a new term soon.
    LOG_WITH_PREFIX(INFO)
        << "Term change from " << term << " to " << term_after_wait
        << " while waiting for master leader catchup. Not loading sys catalog metadata. "
        << "Status of waiting: " << s;
    return;
  }

  if (!s.ok()) {
    // This could happen e.g. if we are a partitioned-away leader that failed to acquire a leader
    // lease.
    //
    // TODO: handle this cleanly by transitioning to a follower without crashing.
    LOG_WITH_PREFIX(WARNING) << "Failed waiting for node to catch up after master election: " << s;

    if (s.IsTimedOut()) {
      LOG_WITH_PREFIX(FATAL) << "Shutting down due to unavailability of other masters after"
                             << " election. TODO: Abdicate instead.";
    }
    return;
  }

  LOG_WITH_PREFIX(INFO) << "Loading table and tablet metadata into memory for term " << term;
  SysCatalogLoadingState state{ LeaderEpoch(term, pitr_count()) };

  LOG_SLOW_EXECUTION(WARNING, 1000, LogPrefix() + "Loading metadata into memory") {
    Status status = VisitSysCatalog(&state);
    if (!status.ok()) {
      {
        std::lock_guard l(state_lock_);
        if (state_ == kClosing) {
          LOG_WITH_PREFIX(INFO)
              << "Error loading sys catalog; because shutdown is in progress. term " << term
              << " status : " << status;
          return;
        }
      }
      auto new_term = consensus->ConsensusState(CONSENSUS_CONFIG_ACTIVE).current_term();
      if (new_term != term) {
        LOG_WITH_PREFIX(INFO)
            << "Error loading sys catalog; but that's OK as term was changed from " << term
            << " to " << new_term << ": " << status;
        return;
      }
      LOG_WITH_PREFIX(FATAL) << "Failed to load sys catalog: " << status;
    }
  }

  LOG_WITH_PREFIX(INFO) << "Completed load of sys catalog in term " << term;

  // Finalize state and do post loading work.
  SysCatalogLoaded(std::move(state));

  // Once we have loaded the SysCatalog, reset and regenerate the yql partitions table in order to
  // regenerate entries for previous tables.
  GetYqlPartitionsVtable().ResetAndRegenerateCache();
}

Status CatalogManager::WaitForWorkerPoolTests(const MonoDelta& timeout) const {
  if (!async_task_pool_->WaitFor(timeout)) {
    return STATUS(TimedOut, "Worker Pool hasn't finished processing tasks");
  }
  return Status::OK();
}

Status CatalogManager::GetTableDiskSize(const GetTableDiskSizeRequestPB* req,
                                        GetTableDiskSizeResponsePB *resp,
                                        rpc::RpcContext* rpc) {
  auto table_id = req->table().table_id();

  const auto table_info = GetTableInfo(table_id);
  if (!table_info) {
    auto s = STATUS_FORMAT(NotFound, "Table with id $0 does not exist", table_id);
    return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, s);
  }

  int64 table_size = 0;
  int32 num_missing_tablets = 0;
  if (!table_info->IsSecondaryTable()) {
    // Colocated user tables do not have size info

    // Set missing tablets if test flag is set
    num_missing_tablets =
        PREDICT_FALSE(FLAGS_TEST_num_missing_tablets > 0) ? FLAGS_TEST_num_missing_tablets : 0;

    const auto tablets = VERIFY_RESULT(table_info->GetTablets());
    for (const auto& tablet : tablets) {
      const auto drive_info_result = tablet->GetLeaderReplicaDriveInfo();
      if (drive_info_result.ok()) {
        const auto& drive_info = drive_info_result.get();
        VLOG(4)
            << "tablet " << tablet->ToString()
            << " WAL file size: " << drive_info.wal_files_size
            << "\ntablet " << tablet->ToString()
            << " SST file size: " << drive_info.sst_files_size;

        table_size += drive_info.wal_files_size;
        table_size += drive_info.sst_files_size;
      } else {
        ++num_missing_tablets;
      }
    }
  }

  resp->set_size(table_size);
  resp->set_num_missing_tablets(num_missing_tablets);

  return Status::OK();
}

Status CatalogManager::MaybeRestoreInitialSysCatalogSnapshotAndReloadSysCatalog(
    SysCatalogLoadingState* state) {
  if (!FLAGS_enable_ysql || FLAGS_initial_sys_catalog_snapshot_path.empty() ||
      FLAGS_create_initial_sys_catalog_snapshot) {
    return Status::OK();
  }
  if (!master_->fs_manager()->initdb_done_set_after_sys_catalog_restore()) {
    // Since this field is not set, this means that is an existing cluster created without
    // D19510. So skip restoring sys catalog.
    LOG_WITH_PREFIX(INFO)
        << "This is an existing cluster, not initializing from a sys catalog snapshot.";
    return Status::OK();
  }
  // This is a cluster created with D19510, so check the value of initdb_done.
  Result<bool> dir_exists = Env::Default()->IsDirectory(FLAGS_initial_sys_catalog_snapshot_path);
  if (!dir_exists.ok() || !dir_exists.get()) {
    LOG_WITH_PREFIX(WARNING) << "Initial sys catalog snapshot directory does not exist: "
                             << FLAGS_initial_sys_catalog_snapshot_path
                             << (dir_exists.ok() ? ", path is not a directory"
                                                 : ", status: " + dir_exists.status().ToString());
    return Status::OK();
  }

  if (ysql_manager_->IsInitDbDone()) {
    LOG_WITH_PREFIX(INFO) << "initdb has been run before, no need to restore sys catalog from "
                          << "the initial snapshot";
    return Status::OK();
  }

  LOG_WITH_PREFIX(INFO) << "Restoring snapshot in sys catalog";
  if (FLAGS_master_join_existing_universe) {
    return STATUS(
        IllegalState,
        "Master is joining an existing universe but wants to restore initial sys catalog snapshot. "
        "This should have been done during initial universe creation.");
  }
  RETURN_NOT_OK_PREPEND(
      RestoreInitialSysCatalogSnapshot(
          FLAGS_initial_sys_catalog_snapshot_path, sys_catalog_->tablet_peer().get(),
          state->epoch.leader_term),
      "Failed restoring snapshot in sys catalog");
  LOG_WITH_PREFIX(INFO) << "Re-initializing cluster config";
  std::atomic_store(&cluster_config_, std::shared_ptr<ClusterConfigInfo>());
  RETURN_NOT_OK(PrepareDefaultClusterConfig(state->epoch.leader_term));

  LOG_WITH_PREFIX(INFO) << "Re-initializing xcluster config";
  RETURN_NOT_OK(xcluster_manager_->PrepareDefaultXClusterConfig(
      state->epoch.leader_term, /* recreate = */ true));
  RETURN_NOT_OK(xcluster_manager_->PrepareDefaultPersistenceBlockMap(
      state->epoch.leader_term, /*recreate=*/true));

  LOG_WITH_PREFIX(INFO) << "Restoring snapshot completed, considering initdb finished";
  RETURN_NOT_OK(ysql_manager_->SetInitDbDone(state->epoch));
  // TODO(asrivastava): Can we get rid of this Reset() by calling RunLoaders just once
  // instead of calling it here and in VisitSysCatalog?
  state->Reset();
  RETURN_NOT_OK(RunLoaders(state));
  return Status::OK();
}

void CatalogManager::ValidateIndexTablesPostLoad(
    std::unordered_map<TableId, TableIdSet>&& indexes_map, TableIdSet* tables_to_persist) {
  for (auto& [table_id, indexes] : indexes_map) {
    VLOG_WITH_PREFIX_AND_FUNC(2) << "indexes to validate: " << yb::ToString(indexes);
    GetBackfillStatus(
        table_id, std::move(indexes),
        [this, tables_to_persist = DCHECK_NOTNULL(tables_to_persist)](
            const Status& status, const TableId& index_id,
            IndexStatusPB::BackfillStatus backfill_status, uint64_t /*birth_time*/,
            IndexInfoPB::BirthTimeState /*birth_time_state*/) {
          DCHECK(status.ok());
          if (!status.ok()) {
            LOG(WARNING) << "ValidateIndexTablesPostLoad: Failed to get backfill status for "
                         << "index table " << index_id << ": " << status;
            return;
          }

          // We are interested only in index with backfilling successfully completed.
          if (backfill_status != IndexStatusPB::BACKFILL_SUCCESS) {
            return;
          }

          // Update in-memory state, persisting to the sys catalog / disk will be done later.
          auto index_table = CHECK_RESULT(GetTableById(index_id));
          auto index_table_wlock = index_table->LockForWrite();
          BackfillTable::UnsetIndexTableRetainsDeleteMarkers(index_table_wlock.mutable_data());
          // Backfill is done, so the birth_time is final too (it is 0 if it was not persisted).
          auto& index_pb = index_table_wlock.mutable_data()->pb;
          if (index_pb.has_index_info() && index_pb.index_info().birth_time_state() ==
                                               IndexInfoPB::BIRTH_TIME_PENDING_BACKFILL) {
            index_pb.mutable_index_info()->clear_birth_time_state();
          }
          index_table_wlock.Commit();
          tables_to_persist->emplace(index_id);
        });
  }
}

Status CatalogManager::VisitSysCatalog(SysCatalogLoadingState* state) {
  // Block new catalog operations, and wait for existing operations to finish.
  int64_t term = state->epoch.leader_term;
  LOG_WITH_PREFIX_AND_FUNC(INFO)
    << "Wait on leader_mutex_ for any existing operations to finish. Term: " << term;
  auto start = std::chrono::steady_clock::now();
  std::lock_guard leader_lock_guard(leader_mutex_);
  auto finish = std::chrono::steady_clock::now();

  static const auto kLongLockAcquisitionLimit = RegularBuildVsSanitizers(100ms, 750ms);
  if (finish > start + kLongLockAcquisitionLimit) {
    LOG_WITH_PREFIX(WARNING) << "Long wait on leader_mutex_: " << yb::ToString(finish - start);
  }

  // Before anything below clears in-memory state.
  state->reload_in_loaded_term = catalog_loaded_term() == term;
  catalog_loaded_term_.store(OpId::kUnknownTerm, std::memory_order_release);
  TEST_SYNC_POINT("CatalogManager::VisitSysCatalog::CatalogLoadedTermReset");

  // Exclusive mutex_ scope.
  {
    LOG_WITH_FUNC(INFO) << "Acquire catalog manager lock_ before loading sys catalog.";
    LockGuard lock(mutex_);
    VLOG_WITH_FUNC(3) << "Acquired the catalog manager lock";

    // Abort any outstanding tasks. All CatalogEntities are orphaned below, so
    // it's important to end their tasks now.
    //
    // N.B. This doesn't actually wait for anything at all.
    // See https://github.com/yugabyte/yugabyte-db/issues/18634
    //
    // The async task framework provides a hook, the Finished method, for subclasses to perform
    // additional actions when the task has finished its main work. This method is also called when
    // a task is aborted. Some tasks ie. tablet snapshot tasks call catalog manager methods that
    // acquire the mutex_. Because we don't use reentrant mutexes this deadlocks the server. So we
    // pass a boolean parameter here to the async task framework to skip calling the Finished
    // method.
    AbortAndWaitForAllTasksUnlocked(/* call_task_finisher */ false);

    if (FLAGS_enable_ysql) {
      // Number of TS to wait for before creating the txn table.
      auto wait_ts_count = std::max(FLAGS_txn_table_wait_min_ts_count, FLAGS_replication_factor);

      LOG_WITH_PREFIX(INFO) << "YSQL is enabled, will create the transaction status table when "
                            << wait_ts_count << " tablet servers are online";
      master_->ts_manager()->SetTSCountCallback(
          wait_ts_count, [this, wait_ts_count, local_epoch = state->epoch] {
            LOG_WITH_PREFIX(INFO)
                << wait_ts_count
                << " tablet servers registered, creating the transaction status table";
            // Retry table creation until it succeedes. It might fail initially because placement
            // UUID of live replicas is set through an RPC from YugaWare, and we won't be able to
            // calculate the number of primary (non-read-replica) tablet servers until that happens.
            while (true) {
              const auto s =
                  CreateGlobalTransactionStatusTableIfNotPresent(/* rpc */ nullptr, local_epoch);
              if (s.ok()) {
                break;
              }
              LOG_WITH_PREFIX(WARNING)
                  << "Failed creating transaction status table, waiting: " << s;
              if (s.IsShutdownInProgress()) {
                return;
              }
              auto role = Role();
              if (role != PeerRole::LEADER) {
                LOG_WITH_PREFIX(WARNING)
                    << "Cancel creating transaction because of role: " << PeerRole_Name(role);
                return;
              }
              SleepFor(MonoDelta::FromSeconds(1));
            }
            LOG_WITH_PREFIX(INFO) << "Finished creating transaction status table asynchronously";
          });
    }

    // Clear internal maps and run data loaders.
    RETURN_NOT_OK(RunLoaders(state));

    // Prepare various default system configurations.
    RETURN_NOT_OK(PrepareDefaultSysConfig(term));

    RETURN_NOT_OK(ysql_manager_->PrepareDefaultSysConfig(state->epoch));

    RETURN_NOT_OK(MaybeRestoreInitialSysCatalogSnapshotAndReloadSysCatalog(state));

    // Create the system namespaces (created only if they don't already exist).
    RETURN_NOT_OK(PrepareDefaultNamespaces(term));

    // Create the system tables (created only if they don't already exist).
    RETURN_NOT_OK(PrepareSystemTables(state->epoch));

    // Create the default cassandra (created only if they don't already exist).
    RETURN_NOT_OK(permissions_manager_->PrepareDefaultRoles(term));

    // If this is the first time we start up, we have no config information as default. We write an
    // empty version 0.
    RETURN_NOT_OK(PrepareDefaultClusterConfig(term));

    RETURN_NOT_OK(xcluster_manager_->PrepareDefaultXClusterConfig(term, /* recreate = */ false));
    RETURN_NOT_OK(xcluster_manager_->PrepareDefaultPersistenceBlockMap(term, /*recreate=*/false));

    permissions_manager_->BuildRecursiveRoles();

    object_lock_info_manager_->BootstrapLocksPostLoad();

    if (!VERIFY_RESULT(ysql_manager_->StartRunningInitDbIfNeeded(state->epoch))) {
      // If we are not running initdb, this is an existing cluster, and we need to check whether we
      // need to do a one-time migration to make YSQL system catalog tables transactional.
      RETURN_NOT_OK(MakeYsqlSysCatalogTablesTransactional(
          tables_->GetAllTables(), sys_catalog_, *ysql_manager_.get(), state->epoch));
    }
  }  // Exclusive mutex_ scope.
  catalog_loaded_term_.store(term, std::memory_order_release);
  leader_ready_term_ = term;
  return Status::OK();
}

template <class Loader>
Status CatalogManager::Load(
    const std::string& title, SysCatalogLoadingState* state) {
  LOG_WITH_PREFIX(INFO) << __func__ << ": Loading " << title << " into memory.";
  std::unique_ptr<Loader> loader = std::make_unique<Loader>(this, state);
  RETURN_NOT_OK_PREPEND(
      sys_catalog_->Visit(loader.get()),
      "Failed while visiting " + title + " in sys catalog");
  return Status::OK();
}

Status CatalogManager::RunLoaders(SysCatalogLoadingState* state) {
  // Clear the table and tablet state.
  table_names_map_.clear();
  transaction_table_ids_set_.clear();
  auto table_map_checkout = tables_.CheckOut();
  table_map_checkout->Clear();

  auto tablet_map_checkout = tablet_map_.CheckOut();
  tablet_map_checkout->clear();

  // Clear the namespace mappings.
  namespace_ids_map_.clear();
  namespace_names_mapper_.clear();

  // Clear the type mappings.
  udtype_ids_map_.clear();
  udtype_names_map_.clear();

  // Clear the current cluster config.
  std::atomic_store(&cluster_config_, std::shared_ptr<ClusterConfigInfo>());

  // Clear redis config mapping.
  redis_config_map_.clear();

  // Clear Object lock mapping.
  object_lock_info_manager_->Clear();

  // Clear transaction tables config.
  transaction_tables_config_.reset();

  // Clear tablegroup mappings.
  tablegroup_manager_.reset(new YsqlTablegroupManager());

  // Clear recent jobs/tasks.
  ResetTasksTrackers();

  ClearXReplState();

  // Clear Ddl transaction state.
  {
    LockGuard l(ddl_txn_verifier_mutex_);
    ysql_ddl_txns_release_all_deferred_.clear();
    // A map loaded in an earlier term may hold stale entries. Collect under the same lock hold as
    // the clear, so that no release-all can be deferred into the map after it was read.
    if (state->reload_in_loaded_term) {
      for (const auto& [txn_id, verifier_state] : ysql_ddl_txn_verfication_state_map_) {
        // The flag means the txn has finished: only a release with no subtxn id and no locks
        // sets it, and tservers send that only at txn end. Mid-txn releases, including the
        // phased-DDL session lock release_all, carry a subtxn id. A still running DDL txn keeps
        // its locks and releases them itself when it finishes.
        if (verifier_state.release_all_deferred) {
          ysql_ddl_txns_release_all_deferred_.insert(txn_id);
        }
      }
    }
    ysql_ddl_txn_verfication_state_map_.clear();
    ysql_ddl_txn_undergoing_subtransaction_rollback_map_.clear();
    cdcsdk_publication_ddl_state_map_.clear();
  }

  ysql_manager_->Clear();
  xcluster_manager_->Clear();

  // This is unnecessary if persist_tserver_registry is set.
  // But persist_tserver_registry is a runtime flag so we keep this here to
  // simplify system behaviour if the flag is changed during runtime.
  auto descs = master_->ts_manager()->GetAllDescriptors();
  for (const auto& ts_desc : descs) {
    ts_desc->set_has_tablet_report(false);
    ts_desc->ResetYsqlDbPins();
  }

  {
    LockGuard lock(permissions_manager()->mutex());

    // Clear the roles mapping.
    permissions_manager()->ClearRolesUnlocked();
    RETURN_NOT_OK(Load<RoleLoader>("roles", state));
    RETURN_NOT_OK(Load<SysConfigLoader>("sys config", state));
  }
  // Clear the hidden tablets vector.
  hidden_tablets_.clear();

  deleted_tablets_.clear();
  deleted_split_parents_.clear();

  RETURN_NOT_OK(Load<NamespaceLoader>("namespaces", state));
  RETURN_NOT_OK(Load<TableLoader>("tables", state));
  RETURN_NOT_OK(Load<TabletLoader>("tablets", state));
  // Must follow the tablet loader, which collects the PREPARING tables.
  AddPostLoadTaskToSendAddTableToTablet(state);
  RETURN_NOT_OK(Load<UDTypeLoader>("user-defined types", state));
  RETURN_NOT_OK(Load<ClusterConfigLoader>("cluster configuration", state));
  RETURN_NOT_OK(Load<RedisConfigLoader>("Redis config", state));
  RETURN_NOT_OK(master_->ts_manager()->RunLoader(
      master_->MakeCloudInfoPB(), &master_->proxy_cache(), *state));
  RETURN_NOT_OK(Load<ObjectLockLoader>("Object locks", state));
  state->AddPostLoadTask(
      std::bind(&CatalogManager::ReleaseObjectLocksOfDeferredTxnsPostLoad, this),
      "Release object locks of DDL txns with deferred release and no verification state");
  RETURN_NOT_OK(RefreshYsqlHistoryRetentionPin());

  if (!transaction_tables_config_) {
    RETURN_NOT_OK(InitializeTransactionTablesConfig(state->epoch.leader_term));
  }

  RETURN_NOT_OK(Load<CdcsdkPublicationDdlStateLoader>("CDCSDK publication DDL state", state));

  RETURN_NOT_OK(LoadXReplStream());

  RETURN_NOT_OK(LoadUniverseReplication());
  RETURN_NOT_OK(LoadUniverseReplicationBootstrap());

  RETURN_NOT_OK(xcluster_manager_->RunLoaders(hidden_tablets_));
  RETURN_NOT_OK(master_->clone_state_manager().ClearAndRunLoaders(state->epoch));

  return Status::OK();
}

void CatalogManager::AddPostLoadTaskToSendAddTableToTablet(SysCatalogLoadingState* state) {
  if (state->preparing_colocated_tables.empty()) {
    return;
  }
  state->AddPostLoadTask(
      [this, preparing_tables = std::move(state->preparing_colocated_tables),
       epoch = state->epoch] {
        for (const auto& [table_id, table] : preparing_tables) {
          // Only the active tablets, as at creation: inactive ones, e.g. hidden or deleted split
          // parents, also list a vector index, but never add it.
          auto tablets = table->GetTablets();
          if (!tablets.ok()) {
            LOG(WARNING) << "Failed to get tablets of " << table->ToString() << ": "
                         << tablets.status();
            continue;
          }
          ScheduleAddTableToTablet(table, *tablets, epoch);
        }
      },
      "Send AddTableToTablet for PREPARING tables");
}

void CatalogManager::ScheduleAddTableToTablet(
    const TableInfoPtr& table, const TabletInfos& tablets, const LeaderEpoch& epoch) {
  // The last task to finish promotes the table to RUNNING, so the counter must cover all of the
  // table's tablets.
  auto counter = std::make_shared<std::atomic<size_t>>(tablets.size());
  std::vector<std::shared_ptr<AsyncAddTableToTablet>> calls;
  calls.reserve(tablets.size());
  for (const auto& tablet : tablets) {
    calls.push_back(std::make_shared<AsyncAddTableToTablet>(
        master_, AsyncTaskPool(), tablet, table, epoch, counter));
  }
  {
    // DeleteTable aborts the tasks of the table after it commits DELETING, which waits for this
    // lock. So the table is either deleting here, or the tasks are added in time to be aborted.
    auto l = table->LockForRead();
    if (l->started_hiding_or_deleting()) {
      LOG(INFO) << "Not sending AddTableToTablet for " << table->ToString()
                << ", which is being deleted";
      for (const auto& call : calls) {
        call->AbortAndReturnPrevState(STATUS(Aborted, "Table is being deleted"));
      }
      return;
    }
    DCHECK(!table->HasTasks(server::MonitoredTaskType::kAddTableToTablet));
    for (const auto& call : calls) {
      table->AddTask(call);
    }
  }
  for (const auto& call : calls) {
    WARN_NOT_OK(ScheduleTask(call), "Failed to send AddTableToTablet request");
  }
}

bool CatalogManager::IsDeletedTabletLoadedFromSysCatalog(const TabletId& tablet_id) const {
  SharedLock lock(mutex_);
  return deleted_tablets_.contains(tablet_id);
}

Status CatalogManager::CheckResource(
    const GrantRevokePermissionRequestPB* req,
    GrantRevokePermissionResponsePB* resp) {
  scoped_refptr<TableInfo> table;

  // Checking if resources exist.
  if (req->resource_type() == ResourceType::TABLE ||
      req->resource_type() == ResourceType::KEYSPACE) {
    // We can't match Apache Cassandra's error because when a namespace is not provided, the error
    // is detected by the semantic analysis in PTQualifiedName::AnalyzeName.
    DCHECK(req->has_namespace_());
    const auto& namespace_info = req->namespace_();
    auto ns = FindNamespace(namespace_info);

    if (req->resource_type() == ResourceType::KEYSPACE) {
      if (!ns.ok()) {
        // Matches Apache Cassandra's error.
        Status s = STATUS_FORMAT(
            NotFound, "Resource <keyspace $0> doesn't exist", namespace_info.name());
        return SetupError(resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND, s);
      }
    } else {
      if (ns.ok()) {
        SharedLock l(mutex_);
        table = FindPtrOrNull(table_names_map_, {(**ns).id(), req->resource_name()});
      }
      if (table == nullptr) {
        // Matches Apache Cassandra's error.
        Status s = STATUS_FORMAT(
            NotFound, "Resource <object '$0.$1'> doesn't exist",
            namespace_info.name(), req->resource_name());
        return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, s);
      }
    }
  }
  return Status::OK();
}

Status CatalogManager::PrepareDefaultClusterConfig(int64_t term) {
  if (cluster_config_) {
    LOG_WITH_PREFIX(INFO)
        << "Cluster configuration has already been set up, skipping re-initialization.";
    return Status::OK();
  }

  // Create default.
  SysClusterConfigEntryPB config;
  config.set_version(0);

  std::string cluster_uuid_source;
  if (!FLAGS_cluster_uuid.empty()) {
    RETURN_NOT_OK(Uuid::FromString(FLAGS_cluster_uuid));
    config.set_cluster_uuid(FLAGS_cluster_uuid);
    cluster_uuid_source = "from the --cluster_uuid flag";
  } else {
    auto uuid = Uuid::Generate();
    config.set_cluster_uuid(uuid.ToString());
    cluster_uuid_source = "(randomly generated)";
  }
  LOG_WITH_PREFIX(INFO)
      << "Setting cluster UUID to " << config.cluster_uuid() << " " << cluster_uuid_source;

  if (FLAGS_master_enable_universe_uuid_heartbeat_check) {
    auto universe_uuid = Uuid::Generate().ToString();
    LOG_WITH_PREFIX(INFO) << Format("Setting universe_uuid to $0 on new universe", universe_uuid);
    config.set_universe_uuid(universe_uuid);
  }

  // Create in memory object.
  std::atomic_store(&cluster_config_, std::make_shared<ClusterConfigInfo>());

  // Prepare write.
  auto l = cluster_config_->LockForWrite();
  l.mutable_data()->pb = std::move(config);

  // Write to sys_catalog and in memory.
  RETURN_NOT_OK(sys_catalog_->Upsert(term, cluster_config_.get()));
  l.Commit();

  return Status::OK();
}

Status CatalogManager::SetUniverseUuidIfNeeded(const LeaderEpoch& epoch) {
  if (!FLAGS_master_enable_universe_uuid_heartbeat_check) {
    return Status::OK();
  }

  auto cluster_config = ClusterConfig();
  SCHECK(cluster_config, IllegalState, "Cluster config is not initialized");

  auto l = cluster_config->LockForWrite();
  if (!l.data().pb.universe_uuid().empty()) {
    return Status::OK();
  }

  auto universe_uuid = Uuid::Generate().ToString();
  LOG_WITH_PREFIX(INFO) << Format("Setting universe_uuid to $0 on existing universe",
                                  universe_uuid);

  l.mutable_data()->pb.set_universe_uuid(universe_uuid);
  l.mutable_data()->pb.set_version(l.mutable_data()->pb.version() + 1);
  RETURN_NOT_OK(sys_catalog_->Upsert(epoch, cluster_config.get()));
  l.Commit();
  return Status::OK();
}

Status CatalogManager::GetUniverseKeyRegistryFromOtherMastersAsync() {
  RETURN_NOT_OK_PREPEND(sys_catalog_->WaitUntilRunning(),
                      "Failed waiting for the catalog tablet to run");
  std::vector<consensus::RaftPeerPB> masters_raft;
  RETURN_NOT_OK(master_->ListRaftConfigMasters(&masters_raft));
  std::vector<HostPort> hps;
  for (const auto& peer : masters_raft) {
    if (NodeInstance().permanent_uuid() == peer.permanent_uuid()) {
      continue;
    }
    HostPort hp = HostPortFromPB(DesiredHostPort(peer, master_->MakeCloudInfoPB()));
    hps.push_back(hp);
  }
  if (!universe_key_client_) {
    universe_key_client_ = std::make_unique<client::UniverseKeyClient>(
        hps, &master_->proxy_cache(), [&] (const encryption::UniverseKeysPB& universe_keys) {
          encryption_manager_->PopulateUniverseKeys(universe_keys);
        });
  }
  universe_key_client_->GetUniverseKeyRegistryAsync();
  return Status::OK();
}

Result<std::vector<HostPort>> CatalogManager::GetMasterAddressHostPorts() {
  std::vector<HostPort> result;
  consensus::ConsensusStatePB state;
  RETURN_NOT_OK(GetCurrentConfig(&state));

  for (const auto& peer : state.config().peers()) {
    HostPortsFromPBs(peer.last_known_private_addr(), &result);
    HostPortsFromPBs(peer.last_known_broadcast_addr(), &result);
  }
  return result;
}

std::vector<std::string> CatalogManager::GetMasterAddresses() {
  std::vector<std::string> result;
  consensus::ConsensusStatePB state;
  auto status = GetCurrentConfig(&state);
  if (!status.ok()) {
    LOG(WARNING) << "Failed to get current config: " << status;
    return result;
  }
  for (const auto& peer : state.config().peers()) {
    std::vector<std::string> peer_addresses;
    for (const auto& list : {peer.last_known_private_addr(), peer.last_known_broadcast_addr()}) {
      for (const auto& entry : list) {
        peer_addresses.push_back(HostPort::FromPB(entry).ToString());
      }
    }
    if (!peer_addresses.empty()) {
      result.push_back(JoinStrings(peer_addresses, ","));
    }
  }
  return result;
}

Status CatalogManager::PrepareDefaultSysConfig(int64_t term) {
  {
    LockGuard lock(permissions_manager()->mutex());
    RETURN_NOT_OK(permissions_manager()->PrepareDefaultSecurityConfigUnlocked(term));
  }

  if (!transaction_tables_config_) {
    RETURN_NOT_OK(InitializeTransactionTablesConfig(term));
  }

  return Status::OK();
}

Status CatalogManager::PrepareDefaultNamespaces(int64_t term) {
  RETURN_NOT_OK(PrepareNamespace(
      YQL_DATABASE_CQL, kSystemNamespaceName, kSystemNamespaceId, term));
  RETURN_NOT_OK(PrepareNamespace(
      YQL_DATABASE_CQL, kSystemSchemaNamespaceName, kSystemSchemaNamespaceId, term));
  RETURN_NOT_OK(PrepareNamespace(
      YQL_DATABASE_CQL, kSystemAuthNamespaceName, kSystemAuthNamespaceId, term));
  return Status::OK();
}

Status CatalogManager::PrepareSystemTables(const LeaderEpoch& epoch) {
  // Prepare sys catalog table.
  RETURN_NOT_OK(PrepareSysCatalogTable(epoch));

  // Create the required system tables here.
  RETURN_NOT_OK((PrepareSystemTableTemplate<PeersVTable>(
      kSystemPeersTableName, kSystemNamespaceName, kSystemNamespaceId, epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<LocalVTable>(
      kSystemLocalTableName, kSystemNamespaceName, kSystemNamespaceId, epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLKeyspacesVTable>(
      kSystemSchemaKeyspacesTableName, kSystemSchemaNamespaceName, kSystemSchemaNamespaceId,
      epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLTablesVTable>(
      kSystemSchemaTablesTableName, kSystemSchemaNamespaceName, kSystemSchemaNamespaceId, epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLColumnsVTable>(
      kSystemSchemaColumnsTableName, kSystemSchemaNamespaceName, kSystemSchemaNamespaceId, epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLSizeEstimatesVTable>(
      kSystemSizeEstimatesTableName, kSystemNamespaceName, kSystemNamespaceId, epoch)));

  // Empty tables.
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLAggregatesVTable>(
      kSystemSchemaAggregatesTableName, kSystemSchemaNamespaceName, kSystemSchemaNamespaceId,
      epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLFunctionsVTable>(
      kSystemSchemaFunctionsTableName, kSystemSchemaNamespaceName, kSystemSchemaNamespaceId,
      epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLIndexesVTable>(
      kSystemSchemaIndexesTableName, kSystemSchemaNamespaceName, kSystemSchemaNamespaceId, epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLTriggersVTable>(
      kSystemSchemaTriggersTableName, kSystemSchemaNamespaceName, kSystemSchemaNamespaceId,
      epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLViewsVTable>(
      kSystemSchemaViewsTableName, kSystemSchemaNamespaceName, kSystemSchemaNamespaceId, epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<QLTypesVTable>(
      kSystemSchemaTypesTableName, kSystemSchemaNamespaceName, kSystemSchemaNamespaceId, epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLPartitionsVTable>(
      kSystemPartitionsTableName, kSystemNamespaceName, kSystemNamespaceId, epoch)));

  // System auth tables.
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLAuthRolesVTable>(
      kSystemAuthRolesTableName, kSystemAuthNamespaceName, kSystemAuthNamespaceId, epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLAuthRolePermissionsVTable>(
      kSystemAuthRolePermissionsTableName, kSystemAuthNamespaceName, kSystemAuthNamespaceId,
      epoch)));
  RETURN_NOT_OK((PrepareSystemTableTemplate<YQLAuthResourceRolePermissionsIndexVTable>(
      kSystemAuthResourceRolePermissionsIndexTableName, kSystemAuthNamespaceName,
      kSystemAuthNamespaceId, epoch)));

  // Ensure kNumSystemTables is in-sync with the system tables created.
  LOG_IF(DFATAL, system_tablets_.size() != kNumSystemTables)
      << "kNumSystemTables is " << kNumSystemTables << " but " << system_tablets_.size()
      << " tables were created";

  // Cache the system.partitions tablet so we can access it in RebuildYQLSystemPartitions.
  RETURN_NOT_OK(GetYQLPartitionsVTable(&system_partitions_tablet_));

  return Status::OK();
}

Status CatalogManager::PrepareSysCatalogTable(const LeaderEpoch& epoch) {
  auto sys_catalog_tablet = VERIFY_RESULT(sys_catalog_->tablet_peer_->shared_tablet());

  // Prepare sys catalog table info.
  auto sys_catalog_table = tables_->FindTableOrNull(kSysCatalogTableId);
  if (sys_catalog_table == nullptr) {
    scoped_refptr<TableInfo> table = NewTableInfo(kSysCatalogTableId, /*colocated=*/false);
    table->mutable_metadata()->StartMutation();
    SysTablesEntryPB& metadata = table->mutable_metadata()->mutable_dirty()->pb;
    metadata.set_state(SysTablesEntryPB::RUNNING);
    metadata.set_namespace_id(kSystemSchemaNamespaceId);
    metadata.set_namespace_name(kSystemSchemaNamespaceName);
    metadata.set_name(kSysCatalogTableName);
    metadata.set_table_type(TableType::YQL_TABLE_TYPE);
    SchemaToPB(sys_catalog_->schema(), metadata.mutable_schema());
    metadata.set_version(0);

    auto table_map_checkout = tables_.CheckOut();
    table_map_checkout->AddOrReplace(table);
    sys_catalog_table = table;
    table_names_map_[{kSystemSchemaNamespaceId, kSysCatalogTableName}] = table;
    table->set_is_system();

    RETURN_NOT_OK(sys_catalog_->Upsert(epoch, table));
    table->mutable_metadata()->CommitMutation();
  }

  // Prepare sys catalog tablet info.
  if (tablet_map_->count(kSysCatalogTabletId) == 0) {
    auto tablet = std::make_shared<TabletInfo>(sys_catalog_table, kSysCatalogTabletId);
    tablet->mutable_metadata()->StartMutation();
    SysTabletsEntryPB& metadata = tablet->mutable_metadata()->mutable_dirty()->pb;
    metadata.set_state(SysTabletsEntryPB::RUNNING);

    auto l = sys_catalog_table->LockForRead();
    PartitionSchema partition_schema;
    RETURN_NOT_OK(PartitionSchema::FromPB(
        l->pb.partition_schema(), sys_catalog_->schema(), &partition_schema));
    vector<Partition> partitions;
    RETURN_NOT_OK(partition_schema.CreatePartitions(1, &partitions));
    partitions[0].ToPB(metadata.mutable_partition());
    metadata.set_table_id(sys_catalog_table->id());
    metadata.add_table_ids(sys_catalog_table->id());

    sys_catalog_table->set_is_system();
    RETURN_NOT_OK(sys_catalog_table->AddTablet(tablet));

    auto tablet_map_checkout = tablet_map_.CheckOut();
    (*tablet_map_checkout)[tablet->tablet_id()] = tablet;

    RETURN_NOT_OK(sys_catalog_->Upsert(epoch, tablet));
    tablet->mutable_metadata()->CommitMutation();
    // todo(zdrudi): to support the new schema for the sys tablet, add the kSysCatalogTableId to the
    // tablet's in memory list of table ids.
  }

  system_tablets_[kSysCatalogTabletId] = sys_catalog_tablet;

  return Status::OK();
}

template <class T>
Status CatalogManager::PrepareSystemTableTemplate(const TableName& table_name,
                                                  const NamespaceName& namespace_name,
                                                  const NamespaceId& namespace_id,
                                                  const LeaderEpoch& epoch) {
  YQLVirtualTable* vtable = new T(table_name, namespace_name, master_);
  return PrepareSystemTable(
      table_name, namespace_name, namespace_id, vtable->schema(), epoch, vtable);
}

Status CatalogManager::PrepareSystemTable(const TableName& table_name,
                                          const NamespaceName& namespace_name,
                                          const NamespaceId& namespace_id,
                                          const Schema& schema,
                                          const LeaderEpoch& epoch,
                                          YQLVirtualTable* vtable) {
  TableCommitLockAssertSuppression no_table_commit_assert;

  std::unique_ptr<YQLVirtualTable> yql_storage(vtable);

  scoped_refptr<TableInfo> table = FindPtrOrNull(table_names_map_,
                                                 std::make_pair(namespace_id, table_name));
  bool create_table = true;
  if (table != nullptr) {
    LOG_WITH_PREFIX(INFO) << "Table " << namespace_name << "." << table_name << " already created";

    // Mark the table as a system table.
    table->set_is_system();

    auto persisted_schema = VERIFY_RESULT(table->GetSchema());
    if (!persisted_schema.Equals(schema)) {
      LOG_WITH_PREFIX(INFO)
          << "Updating schema of " << namespace_name << "." << table_name << " ...";
      auto l = table->LockForWrite();
      SchemaToPB(schema, l.mutable_data()->pb.mutable_schema());
      l.mutable_data()->pb.set_version(l->pb.version() + 1);
      l.mutable_data()->pb.set_updates_only_index_permissions(false);

      // Update sys-catalog with the new table schema.
      RETURN_NOT_OK(sys_catalog_->Upsert(epoch, table));
      l.Commit();
    }

    // There might have been a failure after writing the table but before writing the tablets. As
    // a result, if we don't find any tablets, we try to create the tablets only again.
    auto tablets = VERIFY_RESULT(table->GetTablets());
    if (!tablets.empty()) {
      // Initialize the appropriate system tablet.
      DCHECK_EQ(1, tablets.size());
      auto tablet = tablets[0];
      system_tablets_[tablet->tablet_id()] =
          std::make_shared<SystemTablet>(schema, std::move(yql_storage), tablet->tablet_id());
      return Status::OK();
    } else {
      // Table is already created, only need to create tablets now.
      LOG_WITH_PREFIX(INFO)
          << "Creating tablets for " << namespace_name << "." << table_name << " ...";
      create_table = false;
    }
  }

  // Create partitions.
  vector<Partition> partitions;
  PartitionSchemaPB partition_schema_pb;
  partition_schema_pb.set_hash_schema(PartitionSchemaPB::MULTI_COLUMN_HASH_SCHEMA);
  PartitionSchema partition_schema;
  RETURN_NOT_OK(PartitionSchema::FromPB(partition_schema_pb, schema, &partition_schema));
  RETURN_NOT_OK(partition_schema.CreatePartitions(1, &partitions));

  TabletInfos tablets;

  if (create_table) {
    // Fill in details for the system table.
    CreateTableRequestPB req;
    req.set_name(table_name);
    req.set_table_type(TableType::YQL_TABLE_TYPE);

    RETURN_NOT_OK(CreateTableInMemory(
        req, schema, partition_schema, namespace_id, namespace_name, partitions,
        /* colocated */ false, IsSystemObject::kTrue, nullptr, &tablets, nullptr,
        &table, /* indexed_table*/ nullptr));
    // Mark the table as a system table.
    LOG_WITH_PREFIX(INFO) << "Inserted new " << namespace_name << "." << table_name
                          << " table info into CatalogManager maps";
    // Update the on-disk table state to "running".
    table->mutable_metadata()->mutable_dirty()->pb.set_state(SysTablesEntryPB::RUNNING);
    RETURN_NOT_OK(sys_catalog_->Upsert(epoch, table));
    LOG_WITH_PREFIX(INFO) << Format(
        "Wrote table to system catalog: $0, tablets: $1", table, tablets);
  } else {
    // Still need to create the tablets.
    tablets = VERIFY_RESULT(CreateTabletsFromTable(partitions, table));
  }

  DCHECK_EQ(1, tablets.size());
  // We use LOG_ASSERT here since this is expected to crash in some unit tests.
  LOG_ASSERT(!FLAGS_TEST_catalog_manager_simulate_system_table_create_failure);

  // Write Tablets to sys-tablets (in "running" state since we don't want the loadbalancer to
  // assign these tablets since this table is virtual).
  for (const auto& tablet : tablets) {
    tablet->mutable_metadata()->mutable_dirty()->pb.set_state(SysTabletsEntryPB::RUNNING);
  }
  RETURN_NOT_OK(sys_catalog_->Upsert(epoch, tablets));
  LOG_WITH_PREFIX(INFO) << Format("Wrote tablets to system catalog: $0", tablets);

  // Commit the in-memory state.
  if (create_table) {
    table->mutable_metadata()->CommitMutation();
  }

  for (const auto& tablet : tablets) {
    tablet->mutable_metadata()->CommitMutation();
  }

  // Finally create the appropriate tablet object.
  auto tablet = tablets[0];
  system_tablets_[tablet->tablet_id()] =
      std::make_shared<SystemTablet>(schema, std::move(yql_storage), tablet->tablet_id());
  return Status::OK();
}

bool IsYcqlNamespace(const NamespaceInfo& ns) {
  return ns.database_type() == YQLDatabase::YQL_DATABASE_CQL;
}

bool IsYcqlTable(const TableInfo& table) {
  return table.GetTableType() == TableType::YQL_TABLE_TYPE &&
         table.id() != kSysCatalogTableId &&
         table.name() != tserver::kPgAdvisoryLocksTableName;
}

Status CatalogManager::PrepareNamespace(
    YQLDatabase db_type, const NamespaceName& name, const NamespaceId& id, int64_t term) {

  scoped_refptr<NamespaceInfo> ns = FindPtrOrNull(namespace_ids_map_, id);
  if (ns != nullptr) {
    LOG_WITH_PREFIX(INFO)
        << "Keyspace " << ns->ToString() << " already created, skipping initialization";
    return Status::OK();
  }

  // Create entry.
  SysNamespaceEntryPB ns_entry;
  ns_entry.set_name(name);
  ns_entry.set_database_type(db_type);
  ns_entry.set_state(SysNamespaceEntryPB::RUNNING);

  // Create in memory object.
  ns = new NamespaceInfo(id, tasks_tracker_);

  // Prepare write.
  auto l = ns->LockForWrite();
  l.mutable_data()->pb = std::move(ns_entry);

  namespace_ids_map_[id] = ns;
  namespace_names_mapper_[db_type][l.mutable_data()->pb.name()] = ns;

  // Write to sys_catalog and in memory.
  RETURN_NOT_OK(sys_catalog_->Upsert(term, ns));
  l.Commit();

  LOG_WITH_PREFIX(INFO) << "Created default keyspace: " << ns->ToString();
  return Status::OK();
}

Status CatalogManager::CheckLocalHostInMasterAddresses() {
  auto local_hostport = master_->first_rpc_address();
  std::vector<IpAddress> local_addrs;

  if (local_hostport.address().is_unspecified()) {
    auto status = GetLocalAddresses(&local_addrs, AddressFilter::ANY);
    if (!status.ok() || local_addrs.empty()) {
      LOG(WARNING) << "Could not enumerate network interfaces due to " << status << ", found "
                   << local_addrs.size() << " local addresses.";
      return Status::OK();
    }
  } else {
    for (auto const &addr : master_->rpc_addresses()) {
      local_addrs.push_back(addr.address());
    }
  }

  auto broadcast_addresses = master_->opts().broadcast_addresses;
  if (!broadcast_addresses.empty()) {
    auto resolved_broadcast_addresses = VERIFY_RESULT(server::ResolveMasterAddresses(
        {broadcast_addresses}));
    for (auto const &addr : resolved_broadcast_addresses) {
      local_addrs.push_back(addr.address());
    }
  }

  auto resolved_addresses = VERIFY_RESULT(server::ResolveMasterAddresses(
      *master_->opts().GetMasterAddresses()));

  for (auto const &addr : resolved_addresses) {
    if (addr.address().is_unspecified() ||
        std::find(local_addrs.begin(), local_addrs.end(), addr.address()) !=
            local_addrs.end()) {
      return Status::OK();
    }
  }
  return STATUS_FORMAT(IllegalState,
      "None of the local addresses are present in master_addresses $0.",
      master_->opts().master_addresses_flag);
}

Status CatalogManager::InitSysCatalogAsync() {
  LockGuard lock(mutex_);

  // Optimistically try to load data from disk.
  Status s = sys_catalog_->Load(master_->fs_manager());
  if (s.ok() || !s.IsNotFound()) { return s; }
  LOG(INFO) << "Did not find previous SysCatalogTable data on disk. " << s;

  // Given loading the system catalog failed with NotFound we must decide
  // whether to enter shell mode in order to join an existing universe or to create a fresh, empty
  // system catalog for a new universe.
  if (FLAGS_master_join_existing_universe ||
      !master_->opts().AreMasterAddressesProvided()) {
    // We unconditionally enter shell mode if master_join_existing_universe is true.
    // Otherwise we determine whether or not master_addresses is empty to decide to enter shell
    // mode.
    master_->SetShellMode(true);
    LOG(INFO) << "Starting master in shell mode.";
    return Status::OK();
  } else {
    // master_join_existing_universe is false and master_addresses is set. This is how operators
    // tell a set of master processes with empty on-disk state to create a new universe.

    RETURN_NOT_OK(CheckLocalHostInMasterAddresses());
    RETURN_NOT_OK_PREPEND(
        sys_catalog_->CreateNew(master_->fs_manager()),
        Format(
            "Encountered errors during system catalog initialization:"
            "\n\tError on Load: $0\n\tError on CreateNew: ",
            s.ToString()));

    return Status::OK();
  }
}

bool CatalogManager::IsInitialized() const {
  std::lock_guard l(state_lock_);
  return state_ == kRunning;
}

Status CatalogManager::CheckIsLeaderAndReady() const {
  {
    std::lock_guard l(state_lock_);
    if (PREDICT_FALSE(state_ != kRunning)) {
      return STATUS_FORMAT(ServiceUnavailable,
          "Catalog manager is shutting down. State: $0", state_);
    }
  }

  string uuid = master_->fs_manager()->uuid();
  if (master_->opts().IsShellMode()) {
    // Consensus and other internal fields should not be checked when is shell mode.
    return STATUS_FORMAT(IllegalState,
        "Catalog manager of $0 is in shell mode, not the leader", uuid);
  }
  auto consensus = VERIFY_RESULT(tablet_peer()->GetConsensus());
  ConsensusStatePB cstate = consensus->ConsensusState(CONSENSUS_CONFIG_COMMITTED);
  if (PREDICT_FALSE(!cstate.has_leader_uuid() || cstate.leader_uuid() != uuid)) {
    return STATUS_FORMAT(IllegalState,
        "Not the leader. Local UUID: $0, Consensus state: $1", uuid, cstate.ShortDebugString());
  }

  {
    auto leader_ready_term = leader_ready_term_.load();
    if (PREDICT_FALSE(leader_ready_term != cstate.current_term())) {
      return STATUS_FORMAT(ServiceUnavailable,
          "Leader not yet ready to serve requests: ready term $0 vs cstate term $1",
          leader_ready_term, cstate.current_term());
    }
  }
  return Status::OK();
}

Status CatalogManager::IsEpochValid(const LeaderEpoch& epoch) const {
  SCHECK_EQ(epoch, GetLeaderEpochInternal(), IllegalState, "Master leader epoch has changed");
  RETURN_NOT_OK(CheckIsLeaderAndReady());
  return Status::OK();
}

std::shared_ptr<tablet::TabletPeer> CatalogManager::tablet_peer() const {
  DCHECK(sys_catalog_);
  return sys_catalog_->tablet_peer();
}

PeerRole CatalogManager::Role() const {
  if (!IsInitialized() || master_->opts().IsShellMode()) {
    return PeerRole::NON_PARTICIPANT;
  }

  auto consensus_result = tablet_peer()->GetConsensus();
  if (!consensus_result) {
    return PeerRole::NON_PARTICIPANT;
  }

  return consensus_result.get()->role();
}

bool CatalogManager::StartShutdown() {
  {
    std::lock_guard l(state_lock_);
    if (state_ == kClosing) {
      VLOG(2) << "CatalogManager already shut down";
      return false;
    }
    state_ = kClosing;
  }

  for (auto& callback : flag_callbacks_) {
    callback.Deregister();
  }

  if (refresh_yql_partitions_task_) {
    refresh_yql_partitions_task_->StartShutdown();
  }

  if (xrepl_parent_tablet_deletion_task_) {
    xrepl_parent_tablet_deletion_task_->StartShutdown();
  }

  xcluster_manager_->StartShutdown();

  ysql_manager_->StartShutdown();

  if (sys_catalog_) {
    sys_catalog_->StartShutdown();
  }

  return true;
}

void CatalogManager::CompleteShutdown() {
  if (refresh_yql_partitions_task_) {
    refresh_yql_partitions_task_->CompleteShutdown();
  }
  if (xrepl_parent_tablet_deletion_task_) {
    xrepl_parent_tablet_deletion_task_->CompleteShutdown();
  }

  xcluster_manager_->CompleteShutdown();
  ysql_manager_->CompleteShutdown();

  if (cdc_background_tasks_) {
    cdc_background_tasks_->Shutdown();
  }
  if (background_tasks_) {
    background_tasks_->Shutdown();
  }
  if (background_tasks_thread_pool_) {
    background_tasks_thread_pool_->Shutdown();
  }
  if (leader_initialization_pool_) {
    leader_initialization_pool_->Shutdown();
  }
  if (async_task_pool_) {
    async_task_pool_->Shutdown();
  }
  object_lock_info_manager_->Shutdown();
  // It's OK if the visitor adds more entries even after we finish; it won't start any new tasks for
  // those entries.
  AbortAndWaitForAllTasks();

  cdc_state_table_.reset();

  // Shut down the underlying storage for tables and tablets.
  if (sys_catalog_) {
    sys_catalog_->CompleteShutdown();
  }

  ResetTasksTrackers();
}

Status CatalogManager::AbortTableCreation(TableInfo* table,
                                          const TabletInfos& tablets,
                                          const Status& s,
                                          CreateTableResponsePB* resp,
                                          TableInfoWithWriteLock* indexed_table) {
  LOG(WARNING) << s;

  const TableId table_id = table->id();
  const TableName table_name = table->mutable_metadata()->mutable_dirty()->pb.name();
  const NamespaceId table_namespace_id =
      table->mutable_metadata()->mutable_dirty()->pb.namespace_id();
  vector<string> tablet_ids_to_erase;
  for (const auto& tablet : tablets) {
    tablet_ids_to_erase.push_back(tablet->tablet_id());
  }

  LOG(INFO) << "Aborting creation of table '" << table_name << "', erasing table and tablets (" <<
      JoinStrings(tablet_ids_to_erase, ",") << ") from in-memory state.";

  // Since this is a failed creation attempt, it's safe to just abort
  // all tasks, as (by definition) no tasks may be pending against a
  // table that has failed to successfully create.
  table->CloseAndWaitForAllTasksToAbort();

  // For an index, must release the indexed_table COW lock
  // that was acquired earlier, discarding the uncommitted index info.
  // Note that the two locks are acquired based on the table_id
  // order to avoid deadlocks. But can be released in any order
  // w/o affecting correctness.
  if (indexed_table && *indexed_table) {
    indexed_table->lock.Unlock();
  }

  // Call AbortMutation() manually to release the COW lock.
  // Callers are assumed to have done some changes and
  // called StartMutation() earlier.
  for (const auto& tablet : tablets) {
    tablet->mutable_metadata()->AbortMutation();
  }
  table->mutable_metadata()->AbortMutation();

  // Remove the metadata from the catalog manager
  {
    LockGuard lock(mutex_);
    auto tablet_map_checkout = tablet_map_.CheckOut();
    for (const TabletId& tablet_id_to_erase : tablet_ids_to_erase) {
      CHECK_EQ(tablet_map_checkout->erase(tablet_id_to_erase), 1)
          << "Unable to erase tablet " << tablet_id_to_erase << " from tablet map.";
    }
    auto table_map_checkout = tables_.CheckOut();
    table_names_map_.erase({table_namespace_id, table_name});  // Not present if PGSQL table.
    CHECK_EQ(table_map_checkout->Erase(table_id), 1)
        << "Unable to erase table with id " << table_id << " from table ids map.";
  }
  if (IsYcqlTable(*table)) {
    // Don't process while holding on to mutex_ (#16109).
    GetYqlPartitionsVtable().RemoveFromCache({table->id()});
  }
  return CheckIfNoLongerLeaderAndSetupError(s, resp);
}

namespace {

// Helper for TEST_abort_create_table: if flag matches and name has test prefix, return
// non-OK status. Caller should call AbortTableCreation if result is not OK.
Status TEST_MaybeFakeAbortTableCreation(
    uint32_t test_abort_case, const std::string& table_name) {
  if (FLAGS_TEST_abort_create_table == test_abort_case &&
      table_name.starts_with("test_create_abort_")) {
    return STATUS(InternalError,
        "TEST: Aborting due to FLAGS_TEST_abort_create_table (case" +
            std::to_string(test_abort_case) + ")");
  }
  return Status::OK();
}

}  // namespace

Result<ReplicationInfoPB> CatalogManager::GetTableReplicationInfo(
  const ReplicationInfoPB& table_replication_info,
  const TablespaceId& tablespace_id) {

  if (IsReplicationInfoSet(table_replication_info)) {
    // The table has custom replication info set for it, return it if valid.
    RETURN_NOT_OK(ValidateTableReplicationInfo(table_replication_info));
    return table_replication_info;
  }
  // Table level replication info not set. Check whether the table is
  // associated with a tablespace and if so, return the tablespace
  // replication info.
  if (FLAGS_enable_ysql_tablespaces_for_placement) {
    std::optional<ReplicationInfoPB> tablespace_pb =
        VERIFY_RESULT(GetTablespaceReplicationInfoWithRetry(tablespace_id));
    if (tablespace_pb) {
      // Return the tablespace placement.
      return tablespace_pb.value();
    }
  }

  // Neither table nor tablespace info set. Return cluster level replication info.
  auto l = ClusterConfig()->LockForRead();
  return l->pb.replication_info();
}

ReplicationInfoPB CatalogManager::GetTableReplicationInfoWithDefault(
    const TableInfoPtr& table) const {
  ReplicationInfoPB cluster_replication_info =
      ClusterConfig()->LockForRead()->pb.replication_info();
  return ResultToValue(
      CatalogManagerUtil::GetTableReplicationInfo(
          table, GetTablespaceManager(), cluster_replication_info),
      cluster_replication_info);
}

Result<ReplicationInfoPB> CatalogManager::GetTableReplicationInfoNoDefault(
    const TableInfoPtr& table) const {
  ReplicationInfoPB cluster_replication_info =
      ClusterConfig()->LockForRead()->pb.replication_info();
  return CatalogManagerUtil::GetTableReplicationInfo(
          table, GetTablespaceManager(), cluster_replication_info);
}

std::shared_ptr<YsqlTablespaceManager> CatalogManager::GetTablespaceManager() const {
  yb::SharedLock lock(tablespace_mutex_);
  return tablespace_manager_;
}

Result<std::optional<TablespaceId>> CatalogManager::GetTablespaceForTable(
    const scoped_refptr<TableInfo>& table) const {
  auto tablespace_manager = GetTablespaceManager();
  return tablespace_manager->GetTablespaceForTable(table);
}

Result<std::optional<ReplicationInfoPB>> CatalogManager::GetTablespaceReplicationInfoWithRetry(
    const TablespaceId& tablespace_id) {
  auto tablespace_manager = GetTablespaceManager();
  auto replication_info_result = tablespace_manager->GetTablespaceReplicationInfo(tablespace_id);

  if (replication_info_result) {
    return replication_info_result;
  }

  // We failed to find the tablespace placement policy. Refresh the tablespace info and try again.
  auto tablespace_map = VERIFY_RESULT(GetYsqlTablespaceInfo());

  // We clone the tablespace_manager and update the clone with the new tablespace_map that we
  // fetched above. We do this instead of updating the tablespace_manager object in-place because
  // other clients may have a shared_ptr to it through 'GetTablespaceManager()'.
  tablespace_manager = tablespace_manager->CreateCloneWithTablespaceMap(tablespace_map);
  {
    LockGuard lock(tablespace_mutex_);
    tablespace_manager_ = tablespace_manager;
  }

  return tablespace_manager->GetTablespaceReplicationInfo(tablespace_id);
}

namespace {

// Returns the placement_uuid of the read-replica cluster in `cluster_replication_info`, when
// there is a unique one. Returns:
//   - std::nullopt if there are no read-replica clusters configured.
//   - The placement_uuid (possibly empty) shared by all read-replica clusters if there is one.
//   - InvalidArgument if there are read-replica clusters with distinct placement_uuids; the
//     returned status carries a message that suggests the user disambiguate by specifying
//     placement_uuid explicitly in the tablespace.
Result<std::optional<std::string>> GetUniqueReadReplicaPlacementUuid(
    const ReplicationInfoPB& cluster_replication_info) {
  std::optional<std::string> uuid;
  for (const auto& rr : cluster_replication_info.read_replicas()) {
    if (!uuid) {
      uuid = rr.placement_uuid();
    } else if (*uuid != rr.placement_uuid()) {
      return STATUS(InvalidArgument,
          "Cluster has more than one read-replica cluster; the read_replica_placement option "
          "must specify a placement_uuid to disambiguate which one to use.");
    }
  }
  return uuid;
}

}  // namespace

Status CatalogManager::ValidateTableReplicationInfo(
    const ReplicationInfoPB& replication_info) const {
  if (!IsReplicationInfoSet(replication_info)) {
    return STATUS(InvalidArgument, "No replication info set.");
  }

  // Note: this intentionally does not run the full CatalogManagerUtil::IsPlacementInfoValid
  // checks, which are stricter than what historic table-level placements were held to. Only the
  // constraints on explicit per-block maximums are validated here.
  if (replication_info.has_live_replicas()) {
    RETURN_NOT_OK(
        CatalogManagerUtil::ValidateMaxNumReplicasFields(replication_info.live_replicas()));
  }
  for (const auto& read_replicas : replication_info.read_replicas()) {
    RETURN_NOT_OK(CatalogManagerUtil::ValidateMaxNumReplicasFields(read_replicas));
  }

  auto l = ClusterConfig()->LockForRead();
  const ReplicationInfoPB& cluster_replication_info = l->pb.replication_info();

  // If the replication info has live placement_uuid set, verify that it matches the cluster
  // placement_uuid.
  if (!replication_info.live_replicas().placement_uuid().empty() &&
      replication_info.live_replicas().placement_uuid() !=
          cluster_replication_info.live_replicas().placement_uuid()) {
    return STATUS(InvalidArgument, "Placement uuid for table level replication info "
        "must match that of the cluster's live placement info.");
  }

  if (replication_info.read_replicas_size() == 0) {
    return Status::OK();
  }

  const auto& table_rr_placement_uuid = replication_info.read_replicas(0).placement_uuid();
  const auto& cluster_read_replicas = cluster_replication_info.read_replicas();
  if (table_rr_placement_uuid.empty()) {
    // Validate that the cluster has at most one read-replica placement_uuid; we don't actually
    // need the value here -- GetYsqlTablespaceInfo populates it onto the tablespace instead.
    RETURN_NOT_OK(GetUniqueReadReplicaPlacementUuid(cluster_replication_info));
    return Status::OK();
  }

  if (cluster_read_replicas.empty()) {
    // The tablespace specifies a read-replica placement_uuid but the cluster currently has no
    // read-replica clusters. We allow this to succeed--we just won't place any read-replica
    // tablets for this table.
    return Status::OK();
  }

  for (const auto& rr : cluster_read_replicas) {
    if (rr.placement_uuid() == table_rr_placement_uuid) {
      return Status::OK();
    }
  }
  return STATUS_FORMAT(InvalidArgument,
      "Read-replica placement_uuid '$0' does not match any read-replica cluster's "
      "placement_uuid in the cluster config.",
      table_rr_placement_uuid);
}

Result<shared_ptr<TablespaceIdToReplicationInfoMap>> CatalogManager::GetYsqlTablespaceInfo() {
  auto table_info = GetTableInfo(
      VERIFY_RESULT(ysql_manager_->GetVersionSpecificCatalogTableId(kPgTablespaceTableId)));
  if (table_info == nullptr) {
    return STATUS(InternalError, "pg_tablespace table info not found");
  }

  auto tablespace_map = VERIFY_RESULT(sys_catalog_->ReadPgTablespaceInfo());

  // Snapshot the cluster's live placement_uuid and the unique read-replica placement_uuid (if
  // any) under the cluster-config lock; we'll fill these into tablespaces below.
  string live_placement_uuid;
  std::optional<string> unique_rr_uuid;
  {
    auto cluster_config = ClusterConfig()->LockForRead();
    const auto& replication_info = cluster_config->pb.replication_info();
    live_placement_uuid = replication_info.live_replicas().placement_uuid();
    auto unique_rr_uuid_result = GetUniqueReadReplicaPlacementUuid(replication_info);
    if (unique_rr_uuid_result.ok()) {
      unique_rr_uuid = std::move(*unique_rr_uuid_result);
    }
  }

  for (auto& iter : *tablespace_map) {
    if (!iter.second) {
      continue;
    }
    auto& replication_info = iter.second.value();
    if (!live_placement_uuid.empty()) {
      replication_info.mutable_live_replicas()->set_placement_uuid(live_placement_uuid);
    }
    // Fill in the read-replica placement_uuid from the cluster config when the tablespace omitted
    // it. We can only do this when there is exactly one read-replica cluster in the cluster config.
    if (replication_info.read_replicas_size() == 1 &&
        replication_info.read_replicas(0).placement_uuid().empty() &&
        unique_rr_uuid && !unique_rr_uuid->empty()) {
      replication_info.mutable_read_replicas(0)->set_placement_uuid(*unique_rr_uuid);
    }
  }

  // Before updating the tablespace placement map, validate the
  // placement policies. If validation fails, mark the tablespace as invalid (nullopt). nullopt is
  // indistinguishable from "no placement", so tables in it silently get the cluster placement.
  // TablespaceParser repeats the placement-only checks at CREATE/ALTER TABLESPACE, but checks that
  // depend on the cluster config (placement_uuid, read replicas) can only be done here.
  for (auto& iter : *tablespace_map) {
    if (iter.second) {
      auto status = ValidateTableReplicationInfo(iter.second.value());
      if (!status.ok()) {
        LOG(WARNING) << "Tablespace " << iter.first
                     << " has invalid replication info: " << status
                     << ". Marking it as invalid.";
        iter.second = std::nullopt;
      }
    }
  }

  return tablespace_map;
}

std::optional<TablespaceId> CatalogManager::GetTransactionStatusTableTablespace(
    const scoped_refptr<TableInfo>& table) {
  auto lock = table->LockForRead();
  if (lock->pb.table_type() != TRANSACTION_STATUS_TABLE_TYPE) {
    return std::nullopt;
  }

  if (!lock->pb.has_transaction_table_tablespace_id()) {
    return std::nullopt;
  }

  return lock->pb.transaction_table_tablespace_id();
}

void CatalogManager::ClearTransactionStatusTableTablespace(const scoped_refptr<TableInfo>& table) {
  auto lock = table->LockForWrite();
  if (lock->pb.table_type() != TRANSACTION_STATUS_TABLE_TYPE) {
    return;
  }

  lock.mutable_data()->pb.clear_transaction_table_tablespace_id();
  lock.mutable_data()->pb.set_version(lock.mutable_data()->pb.version() + 1);
  lock.Commit();
}

bool CatalogManager::CheckTransactionStatusTablesWithMissingTablespaces(
    const TablespaceIdToReplicationInfoMap& tablespace_info) {
  SharedLock lock(mutex_);
  for (const auto& table_id : transaction_table_ids_set_) {
    auto table = tables_->FindTableOrNull(table_id);
    if (table == nullptr) {
      LOG(DFATAL) << "Table uuid " << table_id
                  << " in transaction_table_ids_set_ but not in table_ids_map_";
      continue;
    }
    auto tablespace_id = GetTransactionStatusTableTablespace(table);
    if (tablespace_id && !tablespace_info.count(*tablespace_id)) {
      return true;
    }
  }
  return false;
}

Status CatalogManager::UpdateTransactionStatusTableTablespaces(
    const TablespaceIdToReplicationInfoMap& tablespace_info, const LeaderEpoch& epoch) {
  if (CheckTransactionStatusTablesWithMissingTablespaces(tablespace_info)) {
    LockGuard lock(mutex_);
    for (const auto& table_id : transaction_table_ids_set_) {
      auto table = tables_->FindTableOrNull(table_id);
      if (table == nullptr) {
        LOG(DFATAL) << "Table uuid " << table_id
                    << " in transaction_table_ids_set_ but not in table_ids_map_";
        continue;
      }
      auto tablespace_id = GetTransactionStatusTableTablespace(table);
      if (tablespace_id && !tablespace_info.count(*tablespace_id)) {
        LOG(INFO) << "Found transaction status table for tablespace id " << *tablespace_id
                  << " which doesn't exist, clearing tablespace id and deleting";
        // todo(GH29185): acquires a COW write lock while holding mutex_ exclusively.
        ClearTransactionStatusTableTablespace(table);
        RETURN_NOT_OK(ScheduleDeleteTable(table, epoch));
      }
    }
  }
  return Status::OK();
}

Result<shared_ptr<TableToTablespaceIdMap>> CatalogManager::GetYsqlTableToTablespaceMap(
    const TablespaceIdToReplicationInfoMap& tablespace_info) {
  auto table_to_tablespace_map = std::make_shared<TableToTablespaceIdMap>();

  // First fetch all namespaces. This is because the table_to_tablespace information is only
  // found in the pg_class catalog table. There exists a separate pg_class table in each
  // namespace. To build in-memory state for all tables, process pg_class table for each
  // namespace.
  vector<NamespaceId> namespace_id_vec;
  set<NamespaceId> colocated_namespaces;
  {
    SharedLock lock(mutex_);
    for (const auto& ns : namespace_ids_map_) {
      if (ns.second->state() != SysNamespaceEntryPB::RUNNING) {
        continue;
      }

      if (ns.second->database_type() != YQL_DATABASE_PGSQL) {
        continue;
      }

      if (ns.first == kPgSequencesDataNamespaceId) {
        // Skip the database created for sequences system table.
        continue;
      }

      if (ns.second->colocated()) {
        colocated_namespaces.insert(ns.first);
      }

      // TODO (Deepthi): Investigate if safe to skip template0 and template1 as well.
      namespace_id_vec.emplace_back(ns.first);
    }

    // Add local transaction tables corresponding to tablespaces.
    for (const auto& table_id : transaction_table_ids_set_) {
      auto table = tables_->FindTableOrNull(table_id);
      if (table == nullptr) {
        LOG(DFATAL) << "Table uuid " << table_id
                    << " in transaction_table_ids_set_ but not in table_ids_map_";
        continue;
      }
      auto tablespace_id = GetTransactionStatusTableTablespace(table);
      if (tablespace_id) {
        if (tablespace_info.count(*tablespace_id)) {
          (*table_to_tablespace_map)[table->id()] = *tablespace_id;
        } else {
          // It's possible that a new tablespace had its transaction table created then deleted
          // between when we checked tablespace ids and now; we ignore it here, and it will be
          // caught and cleared in the next tablespace update.
          LOG(INFO) << "Found transaction status table for tablespace id " << *tablespace_id
                    << " which doesn't exist, ignoring";
        }
      }
    }
  }

  // For each namespace, fetch the table->tablespace information by reading pg_class
  // table for each namespace.
  for (const NamespaceId& nsid : namespace_id_vec) {
    VLOG(1) << "Refreshing placement information for namespace " << nsid;
    const uint32_t database_oid = CHECK_RESULT(GetPgsqlDatabaseOid(nsid));
    const bool is_colocated_database = colocated_namespaces.count(nsid) > 0;
    Status table_tablespace_status = sys_catalog_->ReadPgClassInfo(database_oid,
                                                                   is_colocated_database,
                                                                   table_to_tablespace_map.get());
    if (!table_tablespace_status.ok()) {
      LOG(WARNING) << "Refreshing table->tablespace info failed for namespace "
                   << nsid << " with error: " << table_tablespace_status.ToString();
    }

    const TableId tablegroup_table_id =
        VERIFY_RESULT(ysql_manager_->GetVersionSpecificCatalogTableId(
            GetPgsqlTableId(database_oid, kPgYbTablegroupTableOid)));
    const bool pg_yb_tablegroup_exists =
        VERIFY_RESULT(DoesTableExist(FindTableById(tablegroup_table_id)));

    // no pg_yb_tablegroup means we only need to check pg_class
    if (table_tablespace_status.ok() && !pg_yb_tablegroup_exists) {
      VLOG(5) << "Successfully refreshed placement information for namespace " << nsid
              << " from pg_class";
      continue;
    }

    Status tablegroup_tablespace_status = sys_catalog_->ReadTablespaceInfoFromPgYbTablegroup(
      database_oid,
      is_colocated_database,
      table_to_tablespace_map.get());
    if (!tablegroup_tablespace_status.ok()) {
      LOG(WARNING) << "Refreshing tablegroup->tablespace info failed for namespace "
                  << nsid << " with error: " << tablegroup_tablespace_status.ToString();
    }
    if (table_tablespace_status.ok() && tablegroup_tablespace_status.ok()) {
      VLOG(5) << "Successfully refreshed placement information for namespace " << nsid
              << " from pg_class and pg_yb_tablegroup";
    }
  }

  return table_to_tablespace_map;
}

Status CatalogManager::CreateTransactionStatusTablesForTablespaces(
    const TablespaceIdToReplicationInfoMap& tablespace_info,
    const TableToTablespaceIdMap& table_to_tablespace_map, const LeaderEpoch& epoch) {
  if (!FLAGS_enable_ysql_tablespaces_for_placement ||
      !FLAGS_auto_create_local_transaction_tables) {
    return Status::OK();
  }

  std::unordered_set<TablespaceId> valid_tablespaces;
  for (const auto& entry : table_to_tablespace_map) {
    if (entry.second) {
      valid_tablespaces.insert(*entry.second);
    }
  }
  for (const auto& entry : tablespace_info) {
    if (!entry.second) {
      valid_tablespaces.erase(entry.first);
    }
  }

  for (const auto& tablespace_id : valid_tablespaces) {
    RETURN_NOT_OK(
        CreateLocalTransactionStatusTableIfNeeded(nullptr /* rpc */, tablespace_id, epoch));
  }

  return Status::OK();
}

namespace {
// Cap on tables persisted per refresh cycle. The first cycle after an upgrade has to backfill
// every table; spreading that over several cycles keeps any single consensus round small.
constexpr size_t kMaxTablespaceIdsPersistedPerCycle = 128;
}  // namespace

Status CatalogManager::PersistTablespaceIds(
    const TableToTablespaceIdMap& table_to_tablespace_map, const LeaderEpoch& epoch) {
  // Two passes. The first resolves TableInfos (which takes mutex_) and filters out tables that
  // are already up to date, while holding no CoW locks. The second takes CoW write locks while
  // holding nothing else. Interleaving the two would hold a CoW write lock across a mutex_
  // acquisition, the reverse of the order used elsewhere (e.g. AddTransactionStatusTablet).
  std::vector<std::pair<TableInfoPtr, std::optional<TablespaceId>>> to_persist;
  for (const auto& [table_id, tablespace_id] : table_to_tablespace_map) {
    if (to_persist.size() >= kMaxTablespaceIdsPersistedPerCycle) {
      break;
    }
    auto table = GetTableInfo(table_id);
    if (!table) {
      continue;
    }
    auto l = table->LockForRead();
    const bool up_to_date = tablespace_id
        ? l->pb.has_tablespace_id() && l->pb.tablespace_id() == *tablespace_id
        : l->pb.has_no_custom_tablespace();
    if (up_to_date) {
      continue;
    }
    to_persist.emplace_back(std::move(table), tablespace_id);
  }
  if (to_persist.empty()) {
    return Status::OK();
  }

  // Lock in table id order, the order used when a single operation locks several tables.
  std::sort(to_persist.begin(), to_persist.end(), [](const auto& lhs, const auto& rhs) {
    return lhs.first->id() < rhs.first->id();
  });
  std::vector<TableInfo*> tables;
  std::vector<TableInfo::WriteLock> locks;
  tables.reserve(to_persist.size());
  locks.reserve(to_persist.size());
  for (auto& [table, observed] : to_persist) {
    auto lock = table->LockForWrite();
    if (lock->started_deleting()) {
      continue;
    }
    if (observed) {
      lock.mutable_data()->pb.set_tablespace_id(*observed);
    } else {
      // Sets the empty marker message; being in a oneof, this also clears tablespace_id.
      lock.mutable_data()->pb.mutable_no_custom_tablespace();
    }
    tables.push_back(table.get());
    locks.push_back(std::move(lock));
  }
  if (tables.empty()) {
    return Status::OK();
  }

  RETURN_NOT_OK(sys_catalog_->Upsert(epoch, tables));
  // Reverse of lock order: Commit() waits for readers, so release higher ids first (see #10304).
  for (auto it = locks.rbegin(); it != locks.rend(); ++it) {
    it->Commit();
  }
  VLOG(2) << "Persisted tablespace id for " << tables.size() << " table(s)";
  return Status::OK();
}

Status CatalogManager::DoRefreshTablespaceInfo(const LeaderEpoch& epoch) {
  VLOG(2) << "Running RefreshTablespaceInfoPeriodically task";

  shared_ptr<TablespaceIdToReplicationInfoMap> tablespace_info;
  {
    SCOPED_LEADER_SHARED_LOCK(l, this);
    RETURN_NOT_OK(l.first_failed_status());
    // First refresh the tablespace info in memory.
    tablespace_info = VERIFY_RESULT(GetYsqlTablespaceInfo());
  }

  // Clear tablespace ids for transaction tables mapped to missing tablespaces.
  RETURN_NOT_OK(UpdateTransactionStatusTableTablespaces(*tablespace_info, epoch));

  shared_ptr<TableToTablespaceIdMap> table_to_tablespace_map = nullptr;

  if (tablespace_info->size() > kYsqlNumDefaultTablespaces) {
    // There exist custom tablespaces in the system. Fetch the table->tablespace
    // map from PG catalog tables.
    table_to_tablespace_map = VERIFY_RESULT(GetYsqlTableToTablespaceMap(*tablespace_info));
  }

  // Update tablespace_manager_.
  {
    LockGuard lock(tablespace_mutex_);
    tablespace_manager_ = std::make_shared<YsqlTablespaceManager>(tablespace_info,
                                                                  table_to_tablespace_map);
  }

  if (table_to_tablespace_map) {
    // Durably record what pg_class just reported, so the mapping outlives the pg_class row.
    // Best effort: a failure here must not stop the in-memory refresh above from taking effect.
    WARN_NOT_OK(PersistTablespaceIds(*table_to_tablespace_map, epoch),
                "Failed to persist table to tablespace mappings");

    // Trigger transaction table creates for tablespaces with tables and no transaction tables.
    RETURN_NOT_OK(CreateTransactionStatusTablesForTablespaces(
        *tablespace_info, *table_to_tablespace_map, epoch));
  }

  VLOG(3) << "Refreshed tablespace information in memory";
  return Status::OK();
}

Status CatalogManager::PrepareAddIndexInfoToTable(TableInfoWithWriteLock& indexed_table,
                                                 const IndexInfoPB& index_info,
                                                 CreateTableResponsePB* resp) {
  LOG(INFO) << "PrepareAddIndexInfoToTable to " << indexed_table->ToString() << "  IndexInfo "
            << AsString(index_info);
  auto& l = indexed_table.lock;
  RETURN_NOT_OK(CatalogManagerUtil::CheckIfTableDeletedOrNotVisibleToClient(l, resp));

  // Make sure that the index appears to not have been added to the table until the tservers apply
  // the alter and respond back.
  // Heed issue #6233.
  if (!l->pb.has_fully_applied_schema()) {
    MultiStageAlterTable::CopySchemaDetailsToFullyApplied(&l.mutable_data()->pb);
  }

  // Add index info to indexed table and increment schema version.
  auto& pb = l.mutable_data()->pb;
  pb.add_indexes()->CopyFrom(index_info);
  pb.set_version(l.mutable_data()->pb.version() + 1);
  pb.set_updates_only_index_permissions(false);
  l.mutable_data()->set_state(
      SysTablesEntryPB::ALTERING,
      Format("Add index info version=$0 ts=$1", pb.version(), LocalTimeAsString()));

  return Status::OK();
}

template <class Req, class Resp, class Action>
Status CatalogManager::PerformOnSysCatalogTablet(const Req& req, Resp* resp, const Action& action) {
  auto tablet_peer = sys_catalog_->tablet_peer();
  auto tablet = tablet_peer ? tablet_peer->shared_tablet_maybe_null() : nullptr;
  if (!tablet) {
    return SetupError(
        resp->mutable_error(),
        MasterErrorPB::TABLET_NOT_RUNNING,
        STATUS(NotFound, "The sys catalog tablet was not found."));
  }

  auto s = action(tablet);
  if (!s.ok()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::INTERNAL_ERROR, s);
  }

  return Status::OK();
}

Status CatalogManager::FlushSysCatalog(
    const FlushSysCatalogRequestPB* req,
    FlushSysCatalogResponsePB* resp,
    rpc::RpcContext* context) {
  LOG(INFO) << "FlushSysCatalog started";
  auto status = PerformOnSysCatalogTablet(req, resp, [](auto shared_tablet) {
    return shared_tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kSysCatalogFlush);
  });
  LOG(INFO) << "FlushSysCatalog completed: " << status;
  return status;
}

Status CatalogManager::CompactSysCatalog(
    const CompactSysCatalogRequestPB* req,
    CompactSysCatalogResponsePB* resp,
    rpc::RpcContext* context) {
  LOG(INFO) << "CompactSysCatalog started";
  auto status = PerformOnSysCatalogTablet(req, resp, [&](auto shared_tablet) {
    return shared_tablet->ForceManualRocksDBCompact();
  });
  LOG(INFO) << "CompactSysCatalog completed: " << status;
  return status;
}

namespace {

std::string AsDebugHexString(const std::string& str) {
  return Slice(str).ToDebugHexString();
}

std::string AsDebugHexString(const PartitionPB& partition) {
  return Format(
      "partition_key_start: $0, partition_key_end: $1",
      Slice(partition.partition_key_start()).PrefixNoLongerThan(64).ToDebugHexString(),
      Slice(partition.partition_key_end()).PrefixNoLongerThan(64).ToDebugHexString());
}

std::string AsDebugHexString(const std::vector<std::string>& strings) {
  if (strings.size() == 0) {
    return "";
  }

  std::string result = Slice(strings.front()).ToDebugHexString();
  for (size_t i = 1; i < strings.size(); ++i) {
    result += ", ";
    result += Slice(strings[i]).ToDebugHexString();
  }

  return result;
}

Result<std::vector<PartitionPB>> CreateNewTabletsPartition(
    const TabletInfo& tablet_info, const std::vector<std::string>& split_partition_keys,
    const PartitionSchema& partition_schema) {
  // Making a copy of PartitionPB to avoid holding a lock.
  const auto source_partition = tablet_info.LockForRead()->pb.partition();
  const auto num_split_tablets = narrow_cast<int>(split_partition_keys.size() + 1);
  std::vector<PartitionPB> new_tablets_partitions(num_split_tablets);
  for (int i = 0; i < num_split_tablets; ++i) {
    const auto& partition_start = GetVectorItemOrDefault(
        split_partition_keys, i - 1, source_partition.partition_key_start());
    const auto& partition_end = GetVectorItemOrDefault(
        split_partition_keys, i, source_partition.partition_key_end());
    // Validate that the partition start key is less than the partition end key. There are two
    // boundary cases:
    // - Leftmost table partition has an empty start key that is considered less than all other
    //   keys. The base condition implicitly handles this scenario since the empty start string
    //   compares less than any other key string.
    // - Rightmost table partition has an empty end key that is considered greater than all other
    //   keys. The start key string will not compare less than the empty end key string and
    //   requires explicit handling.
    if (partition_start < partition_end ||
        (i == num_split_tablets - 1 &&
         source_partition.partition_key_end().empty() && partition_end.empty())) {
      // Make sure partitions are valid.
      RETURN_NOT_OK(partition_schema.CheckPartitionBounds(partition_start, partition_end));

      // TODO(nway-tsplit): How does hash bucket population change with N-way split? For binary
      // splits, we seemed to simply copy from source partition.
      new_tablets_partitions[i].mutable_hash_buckets()->CopyFrom(source_partition.hash_buckets());
      new_tablets_partitions[i].set_partition_key_start(partition_start);
      new_tablets_partitions[i].set_partition_key_end(partition_end);
    } else {
      return STATUS_FORMAT(
          InvalidArgument,
          "Can't split tablet $0 [partition_key_start: $1 partition_key_end: $2) into $3 tablets "
          "due to invalid sub-partition at index $4: "
          "[partition_key_start: $5 partition_key_end: $6)",
          tablet_info.tablet_id(), AsDebugHexString(source_partition.partition_key_start()),
          AsDebugHexString(source_partition.partition_key_end()), num_split_tablets, i,
          AsDebugHexString(partition_start), AsDebugHexString(partition_end));
    }
  }

  return new_tablets_partitions;
}

}  // namespace

Status CatalogManager::TEST_SplitTablet(
    const TabletId& tablet_id, const std::string& split_encoded_key,
    const std::string& split_partition_key) {
  auto source_tablet_info = VERIFY_RESULT(GetTabletInfo(tablet_id));
  return DoSplitTablet(
      source_tablet_info, {split_encoded_key}, {split_partition_key}, ManualSplit::kTrue,
      GetLeaderEpochInternal());
}

Status CatalogManager::TEST_SplitTablet(
    const TabletInfoPtr& source_tablet_info,
    const std::vector<docdb::DocKeyHash>& split_hash_codes) {
  return DoSplitTablet(
      source_tablet_info, split_hash_codes, ManualSplit::kTrue, GetLeaderEpochInternal());
}

Status CatalogManager::TEST_SplitTablet(
    const TabletInfoPtr& source_tablet_info, docdb::DocKeyHash split_hash_code) {
  return TEST_SplitTablet(source_tablet_info, std::vector<docdb::DocKeyHash>{split_hash_code});
}

Status CatalogManager::TEST_IncrementTablePartitionListVersion(const TableId& table_id) {
  auto table_info = GetTableInfo(table_id);
  SCHECK(table_info != nullptr, NotFound, Format("Table $0 not found", table_id));

  LockGuard lock(mutex_);
  auto table_lock = table_info->LockForWrite();
  auto& table_pb = table_lock.mutable_data()->pb;
  table_pb.set_partition_list_version(table_pb.partition_list_version() + 1);
  RETURN_NOT_OK(sys_catalog_->Upsert(GetLeaderEpochInternal(), table_info));
  table_lock.Commit();
  return Status::OK();
}

PitrCount CatalogManager::pitr_count() const {
  return sys_catalog_->pitr_count();
}

Result<SplitPhase> CatalogManager::GetTableSplitPhase(
    const scoped_refptr<const TableInfo>& table) const {
  const auto table_replication_info = VERIFY_RESULT(CatalogManagerUtil::GetTableReplicationInfo(
      table, GetTablespaceManager(), ClusterConfig()->LockForRead()->pb.replication_info()));
  return GetTableSplitPhase(*table, table_replication_info);
}

Result<SplitPhase> CatalogManager::GetTableSplitPhase(
    const TableInfo& table, const ReplicationInfoPB& table_replication_info) const {
  // The phase thresholds are per-node leader counts, so count only tservers in the live placement:
  // read-replica tservers host observers, never leaders, even when they share a zone with it.
  // A table-level placement may omit the uuid; fall back to the cluster's, as the load balancer
  // does. Membership is the same as GetNumLiveTServersForPlacement, which sizes new tables.
  auto live_placement_uuid = table_replication_info.live_replicas().placement_uuid();
  if (live_placement_uuid.empty()) {
    live_placement_uuid = VERIFY_RESULT(placement_uuid());
  }
  TSDescriptorVector ts_descs;
  auto blacklist = BlacklistSetFromPB();
  master_->ts_manager()->GetAllLiveDescriptorsInCluster(
      &ts_descs, live_placement_uuid, blacklist.ok() ? *blacklist : BlacklistSet());
  // No live tserver matches when the cluster config's live uuid disagrees with the tservers' (for
  // example after yb-admin clear_placement_info, or a uuid set only on the tservers). Such a
  // cluster can't place new replicas, but its existing tables should keep splitting, so count
  // every live tserver as before and warn: nothing else surfaces the mismatch on this path.
  if (ts_descs.empty()) {
    ts_descs = GetAllLiveNotBlacklistedTServers();
    if (!ts_descs.empty()) {
      YB_LOG_EVERY_N_SECS(WARNING, 60) << Format(
          "None of the $0 live tservers is in the live placement '$1'; counting all of them, "
          "including any read replicas, for the automatic tablet split phase",
          ts_descs.size(), live_placement_uuid);
    }
  }

  size_t num_servers = 0;
  // If there is custom placement information present then
  // only count the tservers which the table has access to
  // according to the placement policy
  if (table_replication_info.has_live_replicas()) {
    auto valid_tservers_res =
        FindTServersForPlacementInfo(table_replication_info.live_replicas(), ts_descs);
    if (!valid_tservers_res.ok()) {
      num_servers = ts_descs.size();
    } else {
      num_servers = valid_tservers_res.get().size();
    }
  } else {
    num_servers = ts_descs.size();
  }

  if (num_servers == 0) {
    return STATUS_FORMAT(IllegalState,
                         "No live, non-blacklisted tservers for table $0. "
                         "Cannot calculate average number of tablets per tserver.",
                         table.id());
  }
  int64 num_tablets_per_server = table.NumPartitions() / num_servers;

  if (num_tablets_per_server < FLAGS_tablet_split_low_phase_shard_count_per_node) {
    return SplitPhase::kLow;
  }
  if (num_tablets_per_server < FLAGS_tablet_split_high_phase_shard_count_per_node) {
    return SplitPhase::kHigh;
  }
  return SplitPhase::kFinal;
}

Result<SplitPhase> CatalogManager::ShouldSplitValidCandidate(
    const TabletInfo& tablet_info, const TabletReplicaDriveInfo& drive_info) const {
  if (drive_info.may_have_orphaned_post_split_data) {
    return STATUS_FORMAT(IllegalState, "Tablet $0 may have uncompacted post-split data.",
        tablet_info.id());
  }
  if (drive_info.has_active_vector_index_backfill) {
    return STATUS_FORMAT(
        IllegalState, "Tablet $0 has a vector index backfill in progress.", tablet_info.id());
  }
  ssize_t size = drive_info.sst_files_size;
  DCHECK(size >= 0) << "Detected overflow in casting sst_files_size to signed int.";
  if (size < FLAGS_tablet_split_low_phase_size_threshold_bytes) {
    return STATUS_FORMAT(IllegalState, "Tablet $0 SST size ($1) < low phase size threshold ($2).",
        tablet_info.id(), size, FLAGS_tablet_split_low_phase_size_threshold_bytes);
  }

  auto table_replication_info = VERIFY_RESULT(CatalogManagerUtil::GetTableReplicationInfo(
      tablet_info.table(), GetTablespaceManager(),
      ClusterConfig()->LockForRead()->pb.replication_info()));

  // The tablet must have exactly rf running voters and no replica being remote bootstrapped, so
  // that the split does not copy a bootstrapping peer into the children's Raft configs. Since this
  // function runs both when a candidate is picked and again in DoSplitTablet right before the
  // children are registered, a replica add that starts in between is caught as well.
  RETURN_NOT_OK(CheckLiveReplicasForSplit(
      tablet_info.id(), *tablet_info.GetReplicaLocations(),
      CatalogManagerUtil::GetReplicationFactor(table_replication_info)));

  const auto phase = VERIFY_RESULT(
      GetTableSplitPhase(*tablet_info.table(), table_replication_info));
  switch (phase) {
    case SplitPhase::kLow:
      if (size <= FLAGS_tablet_split_low_phase_size_threshold_bytes) {
        return STATUS_FORMAT(IllegalState,
            "Table $0 is in the low split phase. Tablet $1 size ($2) <= "
            "tablet_split_low_phase_size_threshold_bytes ($3).",
            tablet_info.table()->id(), tablet_info.tablet_id(), size,
            FLAGS_tablet_split_low_phase_size_threshold_bytes);
      }
      return phase;
    case SplitPhase::kHigh:
      if (size <= FLAGS_tablet_split_high_phase_size_threshold_bytes) {
        return STATUS_FORMAT(IllegalState,
            "Table $0 is in the high split phase. Tablet $1 size ($2) <= "
            "tablet_split_high_phase_size_threshold_bytes ($3).",
            tablet_info.table()->id(), tablet_info.tablet_id(), size,
            FLAGS_tablet_split_high_phase_size_threshold_bytes);
      }
      return phase;
    case SplitPhase::kFinal:
      if (size <= FLAGS_tablet_force_split_threshold_bytes) {
        return STATUS_FORMAT(IllegalState,
            "Tablet $0 size ($1) <= tablet_force_split_threshold_bytes ($2)",
            tablet_info.tablet_id(), size, FLAGS_tablet_force_split_threshold_bytes);
      }
      return phase;
  }
  FATAL_INVALID_ENUM_VALUE(SplitPhase, phase);
}

namespace {

class SplitScope {
 public:
  SplitScope(CatalogManager& catalog, TabletInfo& source_tablet_info, size_t num_split_parts)
      : catalog_(catalog), source_tablet_info_(source_tablet_info),
        num_split_parts_(num_split_parts) {
    tables_.push_back(TableInfoWithWriteLock(source_tablet_info_.table()));
    MakeTempTablets();
  }

  ~SplitScope() {
    if (temp_tablet_info_locked_) {
      for (auto& temp_tablet : temp_tablet_info_) {
        if (temp_tablet) {
          temp_tablet->mutable_metadata()->AbortMutation();
          temp_tablet = nullptr;
        }
      }
    }
  }

  auto& source_table() const {
    return source_tablet_info_.table();
  }

  auto& source_table_lock() const {
    auto it = std::ranges::lower_bound(
        tables_, source_table()->id(), std::less<>{},
        [](const auto& table_with_lock) -> const TableId& { return table_with_lock->id(); });
    DCHECK(it != tables_.end() && (*it)->id() == source_table()->id());
    DCHECK((*it).lock.locked());
    return (*it).lock;
  }

  auto& source_tablet_meta() {
    return source_tablet_lock_->pb;
  }

  Status Lock() NO_THREAD_SAFETY_ANALYSIS {
    // Collect vector index tables.
    auto vector_index_ids = source_table()->GetVectorIndexIds();
    tables_.reserve(1 + vector_index_ids.size());
    for (const auto& id : vector_index_ids) {
      auto table = catalog_.GetTableInfoUnlocked(id);
      SCHECK_NOTNULL(table);
      tables_.push_back(TableInfoWithWriteLock(table));
    }

    // Sort tables by table_id.
    DCHECK(!tables_.empty());
    std::ranges::sort(
        std::ranges::begin(tables_),
        std::ranges::end(tables_), /* comp = */ {},
        [](const auto& table) -> const TableId& { return table->id(); });

    // Take write locks for all tables in sorted order.
    for (auto& table : tables_) {
      table.Lock();
    }

    // Lock tablets in the correct order.
    for (size_t i = 0; i < num_split_parts_; ++i) {
      if (!source_tablet_lock_.locked() && temp_tablet_info_[i]->id() > source_tablet_info_.id()) {
        source_tablet_lock_ = source_tablet_info_.LockForWrite();
      }
      temp_tablet_info_[i]->mutable_metadata()->StartMutation();
    }
    temp_tablet_info_locked_ = true;
    if (!source_tablet_lock_.locked()) {
      source_tablet_lock_ = source_tablet_info_.LockForWrite();
    }

    return Status::OK();
  }

  int PropagateNextPartitionListVersion() {
    // Take the version from the source table and propagate it to all tables in the split scope.
    auto new_version = source_table_lock().mutable_data()->pb.partition_list_version() + 1;

    for (auto& table : tables_) {
      auto old_version = table.lock.mutable_data()->pb.partition_list_version();
      if (new_version > old_version) {
        LOG_WITH_FUNC(INFO) << "Table " << table.lock->pb.name()
                            << " partition list version changed from " << old_version << " => "
                            << new_version;
        table.lock.mutable_data()->pb.set_partition_list_version(new_version);
      } else {
        DCHECK_GE(new_version, old_version);
      }
    }
    return new_version;
  }

  TabletInfoPtr CreateChildTablet(size_t idx, const PartitionPB& partition) {
    CHECK_LT(idx, temp_tablet_info_.size());
    auto& child = temp_tablet_info_[idx];
    CHECK(child);
    SetupTabletInfo(*child, *source_table(), partition, SysTabletsEntryPB::CREATING);
    return std::move(child);
  }

  Status RegisterNewTabletsForSplit(
      SysCatalogTable& sys_catalog, const TabletInfos& new_tablets, const LeaderEpoch& epoch) {
    const auto& source_tablet_meta = source_tablet_info_.metadata().state().pb;
    const auto new_split_depth = source_tablet_meta.split_depth() + 1;
    for (auto& new_tablet : new_tablets) {
      auto& new_tablet_meta = new_tablet->mutable_metadata()->mutable_dirty()->pb;
      new_tablet_meta.mutable_committed_consensus_state()->CopyFrom(
          source_tablet_meta.committed_consensus_state());
      new_tablet_meta.set_split_depth(new_split_depth);
      new_tablet_meta.set_split_parent_tablet_id(source_tablet_info_.tablet_id());

      source_tablet_lock_.mutable_data()->pb.add_split_tablet_ids(new_tablet->id());
    }

    int new_partition_list_version = PropagateNextPartitionListVersion();

    auto table_infos = GetTableInfos();
    RETURN_NOT_OK(sys_catalog.Upsert(epoch, table_infos, new_tablets, &source_tablet_info_));

    MAYBE_FAULT(FLAGS_TEST_crash_after_registering_split_tablets);
    if (PREDICT_FALSE(FLAGS_TEST_error_after_registering_split_tablets)) {
      return STATUS(IllegalState, "TEST: error happened while registering a new tablet.");
    }

    // This has to be done while the table lock is held since TableInfo::partitions_ must be updated
    // at the same time as the partition list version.
    RETURN_NOT_OK(AddTablets(new_tablets));

    // TODO: We use this pattern in other places, but what if concurrent thread accesses not yet
    // committed TabletInfo from the `table` ?
    for (auto& new_tablet : new_tablets) {
      AddSecondaryTablesTo(*new_tablet);
      new_tablet->mutable_metadata()->CommitMutation();
      LOG(INFO) << "Registered new tablet " << new_tablet->tablet_id() << " ("
                << AsDebugHexString(new_tablet->LockForRead()->pb.partition())
                << ", split_depth: " << new_split_depth << ") to split the tablet "
                << source_tablet_info_.tablet_id() << " ("
                << AsDebugHexString(source_tablet_meta.partition()) << ") for table(s) "
                << AsString(table_infos)
                << ", new partition_list_version: " << new_partition_list_version;
    }
    return Status::OK();
  }

  void Commit() {
    source_tablet_lock_.Commit();
    for (auto& table : tables_ | std::views::reverse) {
      table.Commit();
    }
  }

 private:
  void MakeTempTablets() {
    // To guarantee correct lock order we always generate new tablet infos for potential children.
    // Since we don't register them anywhere, unused infos could be freely dropped.
    std::vector<TabletId> temp_tablet_ids;
    temp_tablet_ids.reserve(num_split_parts_);
    for (size_t i = 0; i < num_split_parts_; ++i) {
      temp_tablet_ids.push_back(GenerateObjectId());
    }
    std::ranges::sort(temp_tablet_ids);

    temp_tablet_info_.clear();
    for (size_t i = 0; i < num_split_parts_; ++i) {
      temp_tablet_info_.push_back(MakeUnlockedTabletInfo(source_table(), temp_tablet_ids[i]));
    }
  }

  Status AddTablets(const TabletInfos& tablets) {
    for (auto& table : tables_ | std::views::reverse) {
      RETURN_NOT_OK(table->AddTablets(tablets));
    }
    return Status::OK();
  }

  std::vector<TableInfoPtr> GetTableInfos() const {
    std::vector<TableInfoPtr> result;
    result.reserve(tables_.size());
    for (const auto& table : tables_) {
      result.push_back(table.info);
    }
    return result;
  }

  auto GetSecondaryTables() const {
    return tables_ | std::views::filter(
                         [this](const auto& table) { return table->id() != source_table()->id(); });
  }

  void AddSecondaryTablesTo(TabletInfo& tablet) {
    // The primary table id was added during CreateChildTablet(); add the remaining tables.
    DCHECK_GE(tables_.size(), 1);
    for (const auto& table : GetSecondaryTables()) {
      if (FLAGS_use_parent_table_id_field) {
        tablet.AddTableId(table->id());
      } else {
        tablet.mutable_metadata()->mutable_dirty()->pb.add_table_ids(table->id());
      }
    }

#ifndef NDEBUG
    // Sanity check for number of tables set for the tablet.
    if (FLAGS_use_parent_table_id_field) {
      DCHECK_EQ(tablet.GetTableIds().size(), tables_.size());
    } else {
      DCHECK_EQ(tablet.mutable_metadata()->mutable_dirty()->pb.table_ids_size(), tables_.size());
    }
#endif
  }

  CatalogManager& catalog_;
  TabletInfo& source_tablet_info_;
  size_t num_split_parts_;
  TabletInfo::WriteLock source_tablet_lock_;
  std::vector<TableInfoWithWriteLock> tables_;
  std::vector<TabletInfoPtr> temp_tablet_info_;
  bool temp_tablet_info_locked_ = false; // To determine if it is safe to abort the mutation.
};

} // namespace

// TODO(tsplit): remove split_encoded_keys, https://github.com/yugabyte/yugabyte-db/issues/30092.
Status CatalogManager::DoSplitTablet(
    const TabletInfoPtr& source_tablet_info, const std::vector<std::string>& split_encoded_keys,
    const std::vector<std::string>& split_partition_keys, const ManualSplit is_manual_split,
    const LeaderEpoch& epoch) {
  if (split_encoded_keys.size() != split_partition_keys.size() || split_encoded_keys.size() == 0) {
    return STATUS_FORMAT(
        InvalidArgument, "Unsupported number of split keys: encoded keys: $0, partition keys: $1",
        split_encoded_keys.size(), split_partition_keys.size());
  }

  auto num_split_parts = narrow_cast<int>(1 + split_encoded_keys.size());
  std::vector<TabletInfoPtr> new_tablets;
  std::vector<TabletId> child_tablet_ids_sorted;
  std::vector<std::string> registered_partition_keys;
  std::vector<std::string> registered_encoded_keys;

  // Note that the tablet map update is deferred to avoid holding the catalog manager mutex during
  // the sys catalog upsert.
  {
    SplitScope scope(*this, *source_tablet_info, num_split_parts);

    // The validation functions below take read locks on the table and tablet. The write lock here
    // prevents the state from changing between the individual read locks. The locking order of
    // mutex_ -> table -> tablet is required to prevent deadlocks.
    // TODO: Pass the table and tablet locks in directly to the validation functions.
    SharedLock lock(mutex_);

    // TODO(GH29185): Acquiring write locks while holding mutex_.
    RETURN_NOT_OK(scope.Lock());

    // We must re-validate the split candidate here *after* grabbing locks on the table and tablet.
    // If this is a manual split, then we should select all potential tablets for the split
    // (i.e. ignore the disabled tablets list and ignore TTL validation).
    auto s = ValidateSplitCandidateUnlocked(source_tablet_info, is_manual_split);
    if (!s.ok()) {
      VLOG_WITH_FUNC(4) << Format(
          "ValidateSplitCandidate for tablet $0 returned: $1.",
          source_tablet_info->tablet_id(), s);
      return s;
    }

    const bool children_already_registered =
        scope.source_tablet_meta().split_tablet_ids().size() > 0;
    // Skip validation for tablets whose children have already been registered in the past, as we
    // might be retrying a previously failed split operation (failed at the tserver), and the table
    // could have entered a different split phase now.
    const bool should_validate_split = !is_manual_split && !children_already_registered;
    if (should_validate_split) {
      auto drive_info = VERIFY_RESULT(source_tablet_info->GetLeaderReplicaDriveInfo());

      // It is possible that we queued up a split candidate in TabletSplitManager which was, at the
      // time, a valid split candidate, but by the time the candidate was actually processed here,
      // the cluster may have changed, putting us in a new split threshold phase, and it may no
      // longer be a valid candidate. This is not an unexpected error, but we should bail out of
      // splitting this tablet regardless.
      auto status_and_phase = ShouldSplitValidCandidate(*source_tablet_info, drive_info);
      if (!status_and_phase.ok()) {
        return STATUS_FORMAT(
            InvalidArgument,
            "Tablet split candidate $0 is no longer a valid split candidate: $1",
            source_tablet_info->tablet_id(),
            status_and_phase.status());
      }
    }
    // After this point, we expect to split the tablet.

    // If child tablets are already registered, use the existing split keys and tablets.
    if (children_already_registered) {
      num_split_parts = scope.source_tablet_meta().split_tablet_ids().size();
      for (auto i = 0; i < num_split_parts; ++i) {
        const auto& split_tablet_id = scope.source_tablet_meta().split_tablet_ids(i);

        // This should only fail if there is a concurrent split on the same tablet that has not yet
        // inserted the child tablets into the tablets map.
        auto existing_child = VERIFY_RESULT(GetTabletInfoUnlocked(split_tablet_id));
        child_tablet_ids_sorted.push_back(existing_child->id());

        // Use partition start keys of child tablets (except the first) as split keys.
        if (i > 0) {
          const auto child_partition = existing_child->LockForRead()->pb.partition();
          registered_partition_keys.push_back(child_partition.partition_key_start());
          registered_encoded_keys.push_back(VERIFY_RESULT(PartitionSchema::GetEncodedPartitionKey(
              registered_partition_keys.back(),
              scope.source_table_lock()->pb.partition_schema())));
        }
      }

      lock.unlock();

      // TODO(nway-tsplit): Introduce validation for ordering for registered keys.
      for (size_t i = 0; i < registered_partition_keys.size(); ++i) {
        SCHECK(
            !registered_encoded_keys[i].empty(), IllegalState,
            "Empty registered encoded key at index $0", i);
        SCHECK(
            !registered_partition_keys[i].empty(), IllegalState,
            "Empty registered partition key at index $1", i);
      }

      LOG(INFO) << "Resuming tablet split: " << source_tablet_info->ToString()
                << " by partition key(s): " << AsDebugHexString(registered_partition_keys);
    } else {
      LOG(INFO) << "Starting tablet split: " << source_tablet_info->ToString()
                << " by partition key(s): " << AsDebugHexString(split_partition_keys);

      // Get partition schema.
      auto schema = VERIFY_RESULT(scope.source_table()->GetSchema());
      PartitionSchema partition_schema;
      RETURN_NOT_OK(PartitionSchema::FromPB(
          scope.source_table_lock()->pb.partition_schema(), schema, &partition_schema));

      // Get partitions for the split children.
      const auto tablet_partitions = VERIFY_RESULT(CreateNewTabletsPartition(
          *source_tablet_info, split_partition_keys, partition_schema));

      // Create in-memory (uncommitted) tablets for new split children.
      for (auto i = 0; i < num_split_parts; ++i) {
        auto new_child = scope.CreateChildTablet(i, tablet_partitions[i]);
        child_tablet_ids_sorted.push_back(new_child->id());
        new_tablets.push_back(std::move(new_child));
      }

      // Release the catalog manager mutex before doing disk IO to register new child tablets.
      lock.unlock();

      if (FLAGS_TEST_delay_split_registration_secs > 0) {
        SleepFor(MonoDelta::FromSeconds(FLAGS_TEST_delay_split_registration_secs));
      }

      // Add new split children to the sys catalog.
      RETURN_NOT_OK(scope.RegisterNewTabletsForSplit(*sys_catalog_, new_tablets, epoch));

      scope.Commit();
    }
  }

  // At this point, if new tablets were registered, they exist in the table but not in the tablet
  // map. Users that need these tablets should retry until the tablets are inserted into the tablet
  // map.

  MAYBE_FAULT(FLAGS_TEST_fault_crash_after_registering_split_children);

  // Add the new tablets to the catalog manager tablet map.
  // TODO(16954): Can this be done atomically with the in-memory modification above by modifying
  // Upsert to add the tablets to the catalog manager map?
  if (!new_tablets.empty()) {
    LockGuard lock(mutex_);
    auto tablet_map_checkout = tablet_map_.CheckOut();
    for (const auto& new_tablet : new_tablets) {
      (*tablet_map_checkout)[new_tablet->id()] = std::move(new_tablet);
    }
  }

  // Handle xCluster metadata updates for local splits. Handle after registration but before
  // sending the split rpcs so that this is retried as part of the tablet split retry logic.
  SplitTabletIds split_tablet_ids {
    .source = source_tablet_info->tablet_id(),
    .children = child_tablet_ids_sorted
  };
  RETURN_NOT_OK(master_->tablet_split_manager().ProcessSplitTabletResult(
      source_tablet_info->table()->id(), split_tablet_ids, epoch));

  // TODO(tsplit): what if source tablet will be deleted before or during TS leader is processing
  // split? Add unit-test.

  // If there are no child tablets registered in the catalog, perform a split with the split keys
  // provided. Otherwise, reissue the split using the partition keys of the registered child
  // tablets.
  if (registered_encoded_keys.empty()) {
    RETURN_NOT_OK(SendSplitTabletRequest(
        source_tablet_info, child_tablet_ids_sorted, split_encoded_keys, split_partition_keys,
        epoch));
  } else {
    RETURN_NOT_OK(SendSplitTabletRequest(
        source_tablet_info, child_tablet_ids_sorted, registered_encoded_keys,
        registered_partition_keys, epoch));
  }

  return Status::OK();
}

Status CatalogManager::DoSplitTablet(
    const TabletInfoPtr& source_tablet_info, const vector<docdb::DocKeyHash>& split_hash_codes,
    const ManualSplit is_manual_split, const LeaderEpoch& epoch) {
  const auto num_keys = split_hash_codes.size();
  std::vector<std::string> split_encoded_keys;
  std::vector<std::string> split_partition_keys;
  split_encoded_keys.reserve(num_keys);
  split_partition_keys.reserve(num_keys);
  for (size_t i = 0; i < num_keys; ++i) {
    dockv::KeyBytes split_encoded_key;
    dockv::DocKeyEncoderAfterTableIdStep(&split_encoded_key).Hash(
        split_hash_codes[i], dockv::KeyEntryValues());
    split_encoded_keys.push_back(split_encoded_key.ToStringBuffer());
    split_partition_keys.push_back(PartitionSchema::EncodeMultiColumnHashValue(
        split_hash_codes[i]));
  }
  return DoSplitTablet(
      source_tablet_info, split_encoded_keys, split_partition_keys, is_manual_split, epoch);
}

Result<TabletInfoPtr> CatalogManager::GetTabletInfo(TabletIdView tablet_id) const EXCLUDES(mutex_) {
  SharedLock lock(mutex_);
  return GetTabletInfoUnlocked(tablet_id);
}

Result<TabletInfoPtr> CatalogManager::GetTabletInfoUnlocked(TabletIdView tablet_id) const
    REQUIRES_SHARED(mutex_) {
  const auto tablet_info = FindPtrOrNull(*tablet_map_, tablet_id);
  if (tablet_info == nullptr) {
    // Carry the split children, as BuildLocationsForTablet does for a DELETED tablet still in
    // tablet_map_, so a client holding a stale parent location can find them.
    auto split_parent_it = deleted_split_parents_.find(tablet_id);
    if (split_parent_it != deleted_split_parents_.end()) {
      return STATUS_EC_FORMAT(
          Deleted, SplitChildTabletIdsData(split_parent_it->second.child_ids),
          "Tablet $0 deleted", tablet_id);
    }
    if (deleted_tablets_.contains(tablet_id)) {
      return STATUS_FORMAT(Deleted, "Tablet $0 deleted", tablet_id);
    }
    return STATUS_FORMAT(NotFound, "Tablet $0 not found", tablet_id);
  }
  return tablet_info;
}

std::vector<std::pair<TabletId, DeletedSplitParent>> CatalogManager::GetDeletedSplitParents(
    const TableId& table_id) const {
  std::vector<std::pair<TabletId, DeletedSplitParent>> result;
  SharedLock lock(mutex_);
  for (const auto& [parent_id, parent] : deleted_split_parents_) {
    if (parent.table_id == table_id) {
      result.emplace_back(parent_id, parent);
    }
  }
  return result;
}

TabletInfos CatalogManager::GetTabletInfos(const std::vector<TabletId>& ids) {
  TabletInfos result;
  result.reserve(ids.size());
  SharedLock lock(mutex_);
  for (const auto& id : ids) {
    result.push_back(FindPtrOrNull(*tablet_map_, id));
  }
  return result;
}

bool CatalogManager::IsColocatedNamespace(const NamespaceId& ns_id) const {
  SharedLock lock(mutex_);
  return colocated_db_tablets_map_.contains(ns_id);
}

void CatalogManager::SplitTabletWithKeys(
    const TabletInfoPtr& tablet, const std::vector<std::string>& split_encoded_keys,
    const std::vector<std::string>& split_partition_keys, const ManualSplit is_manual_split,
    const LeaderEpoch& epoch) {
  // Note that DoSplitTablet() will trigger an async SplitTablet task, and will only return not OK()
  // if it failed to submit that task. In other words, any failures here are not retriable, and
  // success indicates that an async and automatically retrying task was submitted.
  auto s = DoSplitTablet(
      tablet, split_encoded_keys, split_partition_keys, is_manual_split, epoch);
  WARN_NOT_OK(
      s,
      Format("Failed to split tablet with GetSplitKey result for tablet: $0", tablet->tablet_id()));
}

Status CatalogManager::SplitTablet(
    const TabletId& tablet_id, const ManualSplit is_manual_split, int split_factor,
    const LeaderEpoch& epoch) {
  LOG(INFO) << "Got tablet to split: " << tablet_id << ", is manual split: " << is_manual_split;

  const auto tablet = VERIFY_RESULT(GetTabletInfo(tablet_id));
  return SplitTablet(tablet, is_manual_split, split_factor, epoch);
}

Status CatalogManager::SplitTablet(
    const TabletInfoPtr& tablet, const ManualSplit is_manual_split, int split_factor,
    const LeaderEpoch& epoch) {
  VLOG(2) << "Scheduling GetSplitKey request to leader tserver for source tablet ID: "
          << tablet->tablet_id();

  // TODO(nway-tsplit): Consider setting an upper bound to split factor using a gFlag or policy.
  SCHECK_GE(split_factor, 2, InvalidArgument, "Split factor must be at least 2");

  SCHECK_FORMAT(
      split_factor == 2 || FLAGS_TEST_enable_multi_way_tablet_split, InvalidArgument,
      "Split factor must be 2 when --TEST_enable_multi_way_tablet_split is disabled,"
      " requested: $0",
      split_factor);

  auto call = std::make_shared<AsyncGetTabletSplitKey>(
      master_, AsyncTaskPool(), tablet, is_manual_split, split_factor, epoch,
      [this, tablet, is_manual_split, epoch](const Result<AsyncGetTabletSplitKey::Data>& result) {
        if (result.ok()) {
          SplitTabletWithKeys(
              tablet, result->split_encoded_keys, result->split_partition_keys, is_manual_split,
              epoch);
        } else if (
            tserver::TabletServerError(result.status()) ==
            tserver::TabletServerErrorPB::TABLET_SPLIT_DISABLED_TTL_EXPIRY) {
          LOG(INFO) << "AsyncGetTabletSplitKey task failed for tablet " << tablet->tablet_id()
                    << ". Tablet split not supported for tablets with TTL file expiration.";
          master_->tablet_split_manager().DisableSplittingForTtlTable(tablet->table()->id());
        } else if (
            tserver::TabletServerError(result.status()) ==
            tserver::TabletServerErrorPB::TABLET_SPLIT_KEY_RANGE_TOO_SMALL) {
          LOG(INFO) << "Tablet key range is too small to split, disabling splitting temporarily.";
          master_->tablet_split_manager().DisableSplittingForSmallKeyRangeTablet(tablet->id());
        } else {
          LOG(WARNING) << "AsyncGetTabletSplitKey task failed with status: " << result.status();
        }
      });
  tablet->table()->AddTask(call);
  return ScheduleTask(call);
}

Status CatalogManager::SplitTablet(
    const SplitTabletRequestPB* req, SplitTabletResponsePB* resp, rpc::RpcContext* rpc,
    const LeaderEpoch& epoch) {
  const auto is_manual_split = ManualSplit::kTrue;
  const auto tablet = VERIFY_RESULT(GetTabletInfo(req->tablet_id()));

  RETURN_NOT_OK(ValidateSplitCandidate(tablet, is_manual_split));
  int split_factor = req->has_split_factor() ? req->split_factor() : kDefaultNumSplitParts;
  return SplitTablet(tablet, is_manual_split, split_factor, epoch);
}

Status CatalogManager::XReplValidateSplitCandidateTable(const TableId& table_id) const {
  SharedLock lock(mutex_);
  return XReplValidateSplitCandidateTableUnlocked(table_id);
}

Status CatalogManager::XReplValidateSplitCandidateTableUnlocked(const TableId& table_id) const {
  RETURN_NOT_OK(xcluster_manager_->ValidateSplitCandidateTable(table_id));

  // Check if this table is part of a cdcsdk stream.
  if (!FLAGS_enable_tablet_split_of_cdcsdk_streamed_tables && IsTablePartOfCDCSDK(table_id)) {
    return STATUS_FORMAT(
        NotSupported,
        "Tablet splitting is not supported for tables that are a part of"
        " a CDCSDK stream, table_id: $0",
        table_id);
  }

  if (!FLAGS_enable_tablet_split_of_replication_slot_streamed_tables &&
      IsTablePartOfCDCSDK(table_id, /*require_logical_replication=*/true)) {
    return STATUS_FORMAT(
        NotSupported,
        "Tablet splitting is not supported for tables that are a part of a replication slot, "
        "table_id: $0",
        table_id);
  }
  return Status::OK();
}

Status CatalogManager::ValidateSplitCandidate(
    const TabletInfoPtr& tablet, const ManualSplit is_manual_split) {
  SharedLock lock(mutex_);
  return ValidateSplitCandidateUnlocked(tablet, is_manual_split);
}

Status CatalogManager::ValidateSplitCandidateUnlocked(
    const TabletInfoPtr& tablet, const ManualSplit is_manual_split) {
  const IgnoreDisabledList ignore_disabled_list { is_manual_split.get() };
  const IgnoreVectorIndexesValidation ignore_vector_indexes_validation { is_manual_split.get() };
  RETURN_NOT_OK(master_->tablet_split_manager().ValidateSplitCandidateTable(
      tablet->table(), ignore_disabled_list, ignore_vector_indexes_validation,
      // mutex_ is already held.
      [this](const TableId& table_id) NO_THREAD_SAFETY_ANALYSIS {
        return GetTableInfoUnlocked(table_id);
      }));
  RETURN_NOT_OK(XReplValidateSplitCandidateTableUnlocked(tablet->table()->id()));

  const IgnoreTtlValidation ignore_ttl_validation { is_manual_split.get() };

  const TabletId parent_id = tablet->LockForRead()->pb.split_parent_tablet_id();
  auto parent_result = GetTabletInfoUnlocked(parent_id);
  TabletInfoPtr parent = parent_result.ok() ? parent_result.get() : nullptr;
  return master_->tablet_split_manager().ValidateSplitCandidateTablet(
      *tablet, parent, ignore_ttl_validation, ignore_disabled_list);
}

struct CatalogManager::DeletingTableData {
  explicit DeletingTableData(const TableInfoPtr& info) : table_info_with_write_lock(info) {}

  TableInfoWithWriteLock table_info_with_write_lock;
  bool remove_from_name_map = false;
  TabletDeleteRetainerInfo delete_retainer = TabletDeleteRetainerInfo::AlwaysDelete();

  std::string ToString() const;
};

std::string CatalogManager::DeletingTableData::ToString() const {
  return Format("table: $0, $1", *table_info_with_write_lock.info, delete_retainer.ToString());
}

// The changes of one delete table operation: the table being deleted, the indexes deleted along
// with it, and the indexed table an index is removed from. They are written in a single sys
// catalog operation, so that no failure can persist a subset of them. Changes that are not
// committed are discarded when the operation is destroyed.
struct CatalogManager::DeleteTableOperation {
  // All the tables involved, by id. The entry of a deleted table is moved to tables.
  std::map<TableId, DeletingTableData> data_map;

  // The deleted tables, in the order they are deleted.
  std::vector<DeletingTableData> tables;

  std::vector<DdlLogEntry> ddl_log_entries;

  // The indexed table a dropped index is removed from. It points into data_map.
  TableInfoWithWriteLock* altered_indexed_table = nullptr;
};

Status CatalogManager::PersistDeleteTableOperation(
    const LeaderEpoch& epoch, DeleteTableOperation& op, DeleteTableResponsePB* resp) {
  auto ddl_log_entries = op.ddl_log_entries |
      std::views::transform([](const DdlLogEntry& entry) { return &entry; });
  auto deleted_tables = op.tables | std::views::transform([](const DeletingTableData& table) {
    return table.table_info_with_write_lock.info.get();
  });

  TRACE("Updating metadata on disk");
  auto s = op.altered_indexed_table
      ? sys_catalog_->Upsert(
            epoch, ddl_log_entries, deleted_tables, op.altered_indexed_table->info)
      : sys_catalog_->Upsert(epoch, ddl_log_entries, deleted_tables);
  if (!s.ok()) {
    s = s.CloneAndPrepend("An error occurred while updating sys tables");
    LOG(WARNING) << s;
    return CheckIfNoLongerLeaderAndSetupError(s, resp);
  }

  if (PREDICT_FALSE(FLAGS_TEST_simulate_crash_after_table_marked_deleting)) {
    return STATUS(InternalError, "Simulated crash after the table was marked deleting");
  }

  // Unlock the tables that were locked but not changed: an index that is already being deleted, or
  // an indexed table that does not list the dropped index. The deleted tables were moved to
  // op.tables, and altered_indexed_table is committed below.
  for (auto& data : op.data_map | std::views::values) {
    if (&data.table_info_with_write_lock != op.altered_indexed_table) {
      data.table_info_with_write_lock.lock.Unlock();
    }
  }

  // Commit the in-memory state of all the changed tables in descending table id order.
  TRACE("Committing in-memory state");
  std::vector<TableInfoWithWriteLock*> changed_tables;
  changed_tables.reserve(op.tables.size() + 1);
  for (auto& table : op.tables) {
    changed_tables.push_back(&table.table_info_with_write_lock);
  }
  if (op.altered_indexed_table) {
    changed_tables.push_back(op.altered_indexed_table);
  }
  std::ranges::sort(
      changed_tables, std::ranges::greater{},
      [](const auto* table) -> const TableId& { return table->info->id(); });
  TEST_SYNC_POINT("PersistDeleteTableOperation::BeforeCommit");
  for (auto* table : changed_tables) {
    table->Commit();
    TEST_SYNC_POINT_CALLBACK("PersistDeleteTableOperation::TableCommitted", table->info.get());
  }

  for (const auto& table : op.tables) {
    // If table is being hidden we should not abort snapshot related tasks.
    if (table.delete_retainer.IsHideOnly()) {
      continue;
    }
    // Always ignore Table schema verification tasks since it may be the one that is initiating the
    // deletes.
    table.table_info_with_write_lock.info->AbortTasks(
        /*tasks_to_ignore=*/{server::MonitoredTaskType::TableSchemaVerification});
  }

  return Status::OK();
}

Status CatalogManager::DeleteNotServingTablet(
    const DeleteNotServingTabletRequestPB* req, DeleteNotServingTabletResponsePB* resp,
    rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  LOG(INFO) << "Servicing DeleteNotServingTablet request " << req->ShortDebugString();
  const auto& tablet_id = req->tablet_id();
  const auto tablet_info = VERIFY_RESULT(GetTabletInfo(tablet_id));

  if (PREDICT_FALSE(FLAGS_TEST_reject_delete_not_serving_tablet_rpc)) {
    DEBUG_ONLY_TEST_SYNC_POINT("CatalogManager::DeleteNotServingTablet:Reject");
    return STATUS(
        InvalidArgument, "Rejecting due to FLAGS_TEST_reject_delete_not_serving_tablet_rpc");
  }

  const auto& table_info = tablet_info->table();

  RETURN_NOT_OK(CheckIfForbiddenToDeleteTabletOf(*table_info));

  if (VERIFY_RESULT(IsTableUndergoingPitrRestore(*table_info))) {
    LOG(INFO) << "Rejecting delete request for tablet " << tablet_id << " since PITR restore"
              << " is ongoing for it";
    return STATUS(
        InvalidArgument, "Rejecting because the table is still undergoing a PITR restore");
  }

  RETURN_NOT_OK(CatalogManagerUtil::CheckIfCanDeleteSingleTablet(tablet_info));

  const auto delete_retainer = VERIFY_RESULT(GetDeleteRetainerInfoForTabletDrop(*tablet_info));

  return DeleteOrHideTabletsAndSendRequests(
      {tablet_info}, delete_retainer,
      "Not serving tablet deleted upon request at " + LocalTimeAsString(), epoch);
}

Status CatalogManager::DdlLog(
    const DdlLogRequestPB* req, DdlLogResponsePB* resp, rpc::RpcContext* rpc) {
  return sys_catalog_->FetchDdlLog(resp->mutable_entries());
}

namespace {

Status ValidateCreateTableSchema(const Schema& schema, CreateTableResponsePB* resp) {
  if (schema.num_key_columns() <= 0) {
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA,
                      STATUS(InvalidArgument, "Must specify at least one key column"));
  }
  for (size_t i = 0; i < schema.num_key_columns(); i++) {
    if (!IsTypeAllowableInKey(schema.column(i).type_info())) {
      return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA,
                        STATUS(InvalidArgument, "Invalid datatype for primary key column"));
    }
  }
  return Status::OK();
}

// Extract a colocation ID from request if explicitly passed, or generate a new valid one.
// Will error if requested ID is taken or invalid.
template<typename ContainsColocationIdFn>
Result<ColocationId> ConceiveColocationId(
    const CreateTableRequestPB& req, ContainsColocationIdFn contains_colocation_id) {
  if (req.has_colocation_id()) {
    if (req.colocation_id() < kFirstNormalColocationId) {
      return STATUS_FORMAT(
          InvalidArgument, "Colocation ID cannot be less than $0", kFirstNormalColocationId)
          .CloneAndAddErrorCode(MasterError(MasterErrorPB::INVALID_SCHEMA));
    }
    if (contains_colocation_id(req.colocation_id())) {
      return STATUS_FORMAT(
          InvalidArgument, "Colocation group already contains a table with colocation ID $0",
          req.colocation_id())
          .CloneAndAddErrorCode(MasterError(MasterErrorPB::INVALID_SCHEMA));
    }
    return req.colocation_id();
  }

  if (PREDICT_FALSE(!FLAGS_TEST_colocation_ids.empty())) {
    auto ids = VERIFY_RESULT(ParseCommaSeparatedListOfNumbers<ColocationId>(
        FLAGS_TEST_colocation_ids));
    for (auto colocation_id : ids) {
      if (!contains_colocation_id(colocation_id)) {
        return colocation_id;
      }
    }
  }

  // Generate a random colocation ID unique within colocation group.
  ColocationId colocation_id = kColocationIdNotSet;
  if (FLAGS_TEST_sequential_colocation_ids) {
    colocation_id = 20000;
  }
  do {
    if (PREDICT_FALSE(FLAGS_TEST_sequential_colocation_ids)) {
      colocation_id++;
    } else {
      // See comment on kFirstNormalColocationId.
      colocation_id =
          RandomUniformInt<ColocationId>(kFirstNormalColocationId,
                                         std::numeric_limits<ColocationId>::max());
    }
  } while (contains_colocation_id(colocation_id));

  return colocation_id;
}

}  // namespace

struct CatalogManager::CreateYsqlSysTableData {
  CreateTableRequestPB req;
  CreateTableResponsePB resp;
  Schema schema;
  PartitionSchema partition_schema;
  std::vector<Partition> partitions;
  TransactionMetadata txn;
  TableInfoPtr table;

  Status InitRequest(
      uint32_t database_oid, const TableId& table_id, const PersistentTableInfo& info) {
    req.set_name(info.pb.name());
    req.mutable_namespace_()->set_id(info.namespace_id());
    req.set_table_type(PGSQL_TABLE_TYPE);
    req.mutable_schema()->CopyFrom(info.schema());
    req.set_is_pg_catalog_table(true);
    req.set_table_id(table_id);

    if (IsIndex(info.pb)) {
      const uint32_t indexed_table_oid =
        VERIFY_RESULT(GetPgsqlTableOid(GetIndexedTableId(info.pb)));
      const TableId indexed_table_id = GetPgsqlTableId(database_oid, indexed_table_oid);

      // Set index_info.
      // Previously created INDEX wouldn't have the attribute index_info.
      if (info.pb.has_index_info()) {
        req.mutable_index_info()->CopyFrom(info.pb.index_info());
        req.mutable_index_info()->set_indexed_table_id(indexed_table_id);
      }

      // Set deprecated field for index_info.
      req.set_indexed_table_id(indexed_table_id);
      req.set_is_local_index(PROTO_GET_IS_LOCAL(info.pb));
      req.set_is_unique_index(PROTO_GET_IS_UNIQUE(info.pb));
    }

    return CompleteInit();
  }

  Status InitRequest(const CreateTableRequestPB& req_) {
    req = req_;
    return CompleteInit();
  }

  Status CompleteInit() {
    LOG(INFO) << "CreateYsqlSysTable: " << req.name();

    // Verify no hash partition schema is specified.
    if (req.partition_schema().has_hash_schema()) {
      return SetupError(resp.mutable_error(), MasterErrorPB::INVALID_SCHEMA,
                        STATUS(InvalidArgument,
                               "PostgreSQL system catalog tables are non-partitioned"));
    }

    if (req.table_type() != TableType::PGSQL_TABLE_TYPE) {
      return SetupError(resp.mutable_error(), MasterErrorPB::INVALID_SCHEMA,
                        STATUS_FORMAT(
                            InvalidArgument,
                            "Expected table type to be PGSQL_TABLE_TYPE ($0), got $1 ($2)",
                            PGSQL_TABLE_TYPE,
                            TableType_Name(req.table_type())));

    }

    RETURN_NOT_OK(SchemaFromPB(req.schema(), &schema));
    // If the schema contains column ids, we are copying a Postgres table from one namespace to
    // another. Anyway, validate the schema.
    RETURN_NOT_OK(ValidateCreateTableSchema(schema, &resp));
    if (!schema.has_column_ids()) {
      schema.InitColumnIdsByDefault();
    }
    schema.mutable_table_properties()->set_is_ysql_catalog_table(true);

    // Create partition schema and one partition.
    RETURN_NOT_OK(partition_schema.CreatePartitions(1, &partitions));

    // Tables with a transaction should be rolled back if the transaction does not get committed.
    // Store this on the table persistent state until the transaction has been a verified success.
    if (req.has_transaction() && FLAGS_enable_transactional_ddl_gc) {
      txn = VERIFY_RESULT(TransactionMetadata::FromPB(req.transaction()));
      RSTATUS_DCHECK(!txn.status_tablet.empty(), Corruption, "Given incomplete Transaction");
    }

    return Status::OK();
  }
};

Status CatalogManager::CreateYsqlSysTableInMemory(
    const NamespaceInfo& ns, CreateYsqlSysTableData& data) {
  auto& table = data.table;

  // Create table info in memory.
  TRACE("Acquired catalog manager lock");

  // Verify that the table does not exist, or has been deleted.
  table = tables_->FindTableOrNull(data.req.table_id());
  if (table != nullptr && !table->is_deleted()) {
    Status s = STATUS_FORMAT(AlreadyPresent,
        "YSQL table '$0.$1' (ID: $2) already exists", ns.name(), table->name(), table->id());
    LOG(WARNING) << "Found table: " << table->ToStringWithState()
                 << ". Failed creating YSQL system table with error: "
                 << s.ToString() << " Request:\n" << data.req.ShortDebugString();
    // Technically, client already knows table ID, but we set it anyway for unified handling of
    // AlreadyPresent errors. See comment in CreateTable()
    data.resp.set_table_id(table->id());
    return SetupError(data.resp.mutable_error(), MasterErrorPB::OBJECT_ALREADY_PRESENT, s);
  }

  RETURN_NOT_OK(CreateTableInMemory(
      data.req, data.schema, data.partition_schema, ns.id(), ns.name(), data.partitions,
      /* colocated */ false, IsSystemObject::kTrue, /* index_info */ nullptr,
      /* tablets */ nullptr, &data.resp, &table, /* indexed_table */ nullptr));

  if (!data.txn.transaction_id.IsNil()) {
    *table->mutable_metadata()->mutable_dirty()->pb.mutable_transaction() = data.req.transaction();
  }

  return Status::OK();
}

Status CatalogManager::AddYsqlSysTableToSystemTablet(
    const TabletInfoPtr& sys_catalog_tablet, CreateYsqlSysTableData& data,
    TabletInfo::WriteLock& lock) {
  const auto& table_id_to_add = data.table->id();
  auto& pb = lock.mutable_data()->pb;
  for (const auto& table_id : pb.table_ids()) {
    RSTATUS_DCHECK_NE(
        table_id, table_id_to_add, IllegalState,
        Format("Table $0 already exists in sys_catalog tablet", table_id_to_add));
  }

  pb.add_table_ids(table_id_to_add);
  return data.table->AddTablet(sys_catalog_tablet);
}

Status CatalogManager::CompleteCreateYsqlSysTable(
    CreateYsqlSysTableData& data, const LeaderEpoch& epoch,
    tablet::ChangeMetadataRequestPB* change_meta_req, SysCatalogWriter* writer) {
  // Update the on-disk table state to "running".
  data.table->mutable_metadata()->mutable_dirty()->pb.set_state(SysTablesEntryPB::RUNNING);

  TEST_PAUSE_IF_FLAG(TEST_pause_before_upsert_ysql_sys_table);
  Status s;
  if (!writer) {
    s = sys_catalog_->Upsert(epoch, data.table);
  } else {
    // The generation fence around sys catalog writes is bypassed here, but we go through it
    // above. Ideally we'd go through the check here as well but it's checked higher up in the sys
    // catalog API. Skipping the check here is safe because we're creating a new table as
    // opposed to overwriting an existing table.
    s = writer->Mutate<false>(QLWriteRequestPB::QL_STMT_UPDATE, data.table);
  }
  if (PREDICT_FALSE(!s.ok())) {
    return AbortTableCreation(
        data.table.get(), {},
        s.CloneAndPrepend("An error occurred while inserting to sys-tablets: "),
          &data.resp, nullptr /* indexed_table */);
  }
  TRACE("Wrote table to system table");

  // Commit the in-memory state.
  data.table->mutable_metadata()->CommitMutation();

  // Verify Transaction gets committed, which occurs after table create finishes.
  if (data.req.has_transaction() && PREDICT_TRUE(FLAGS_enable_transactional_ddl_gc)) {
    LOG(INFO) << "Enqueuing table for Transaction Verification: " << data.req.name();
    ScheduleVerifyTablePgLayer(data.txn, data.table, epoch);
  }

  tablet::ChangeMetadataRequestPB change_req;
  if (!change_meta_req) {
    change_meta_req = &change_req;
  }
  tablet::TableInfoPB* add_table;

  change_meta_req->set_tablet_id(kSysCatalogTabletId);

  if (writer) {
    add_table = change_meta_req->add_add_multiple_tables();
  } else {
    add_table = change_meta_req->mutable_add_table();
  }
  if (data.req.has_transaction() && data.req.transaction().has_using_table_locks() &&
      data.req.transaction().using_table_locks()) {
    change_meta_req->set_only_abort_txns_not_using_table_locks(true);
  }
  CatalogManagerUtil::FillTableInfoPB(
      data.req.table_id(), data.req.name(), TableType::PGSQL_TABLE_TYPE, data.schema,
      /* schema_version */ 0, data.partition_schema, add_table);

  // If not batched then perform change metadata operation now,
  // otherwise the caller is responsible for doing it.
  if (!writer) {
    RETURN_NOT_OK(tablet::SyncReplicateChangeMetadataOperation(
        change_meta_req, sys_catalog_->tablet_peer().get(), epoch.leader_term));
  }

  // No batching for serializing to initdb.
  if (initial_snapshot_writer_) {
    initial_snapshot_writer_->AddMetadataChange(*change_meta_req);
  }
  return Status::OK();
}

Status CatalogManager::CreateYsqlSysTable(
    const NamespaceInfo& ns, CreateYsqlSysTableData& data, const LeaderEpoch& epoch,
    tablet::ChangeMetadataRequestPB* change_meta_req, SysCatalogWriter* writer) {
  TabletInfoPtr sys_catalog_tablet;
  {
    LockGuard lock(mutex_);
    RETURN_NOT_OK(CreateYsqlSysTableInMemory(ns, data));
    sys_catalog_tablet = tablet_map_->find(kSysCatalogTabletId)->second;
  }
  {
    auto tablet_lock = sys_catalog_tablet->LockForWrite();
    auto s = AddYsqlSysTableToSystemTablet(sys_catalog_tablet, data, tablet_lock);
    if (s.ok()) {
      s = sys_catalog_->Upsert(epoch, sys_catalog_tablet);
    }
    if (PREDICT_FALSE(!s.ok())) {
      return AbortTableCreation(
          data.table.get(), {},
          s.CloneAndPrepend("An error occurred while inserting to sys-tablets: "),
            &data.resp, nullptr /* indexed_table */);
    }
    // TODO(zdrudi): to handle the new format for the sys tablet, set the child table's parent table
    // id and add to the tablet's in-memory list of hosted table ids.
    tablet_lock.Commit();
  }
  TRACE("Inserted new table info into CatalogManager maps");

  return CompleteCreateYsqlSysTable(data, epoch, change_meta_req, writer);
}

Status CatalogManager::ReservePgsqlOids(const ReservePgsqlOidsRequestPB* req,
                                        ReservePgsqlOidsResponsePB* resp,
                                        rpc::RpcContext* rpc) {
  VLOG(1) << "ReservePgsqlOids request: " << req->ShortDebugString();
  bool use_secondary_space = req->use_secondary_space();

  auto cluster_config = VERIFY_RESULT(GetClusterConfig());
  uint32 oid_cache_invalidations_count = cluster_config.oid_cache_invalidations_count();

  // Lookup namespace
  scoped_refptr<NamespaceInfo> ns;
  {
    SharedLock lock(mutex_);
    ns = FindPtrOrNull(namespace_ids_map_, req->namespace_id());
  }
  if (!ns) {
    return SetupError(resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND,
                      STATUS(NotFound, "Namespace not found", req->namespace_id()));
  }

  // Reserve oids.
  auto l = ns->LockForWrite();

  uint32_t begin_oid, oid_upper_limit;
  if (use_secondary_space) {
    // If the field next_secondary_pg_oid is not present, then we use
    // kPgFirstSecondarySpaceObjectId.
    begin_oid = std::max(l->pb.next_secondary_pg_oid(), kPgFirstSecondarySpaceObjectId);
    oid_upper_limit = kPgUpperBoundSecondarySpaceObjectId;
  } else {
    begin_oid = l->pb.next_normal_pg_oid();
    oid_upper_limit = kPgUpperBoundNormalObjectId;
  }
  // Remaining available OIDs in this space are [begin_oid, oid_upper_limit).

  if (begin_oid < req->next_oid()) {
    begin_oid = req->next_oid();
  }
  if (begin_oid >= oid_upper_limit) {
    LOG(WARNING) << Format(
        "No more $0 object identifiers are available for Postgres database $1 ($2)",
        use_secondary_space ? "secondary" : "normal", l->pb.name(), req->namespace_id());
    return SetupError(
        resp->mutable_error(), MasterErrorPB::UNKNOWN_ERROR,
        STATUS(InvalidArgument, "No more object identifiers are available"));
  }

  uint32_t end_oid = begin_oid + req->count();
  if (end_oid < begin_oid) {
    end_oid = std::numeric_limits<uint32_t>::max(); // Handle wraparound.
  }
  end_oid = std::min(end_oid, oid_upper_limit);

  resp->set_begin_oid(begin_oid);
  resp->set_end_oid(end_oid);
  resp->set_oid_cache_invalidations_count(oid_cache_invalidations_count);
  if (use_secondary_space) {
    l.mutable_data()->pb.set_next_secondary_pg_oid(end_oid);
  } else {
    l.mutable_data()->pb.set_next_normal_pg_oid(end_oid);
  }

  // Update the on-disk state.
  const Status s = sys_catalog_->Upsert(leader_ready_term(), ns);
  if (!s.ok()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::UNKNOWN_ERROR, s);
  }

  // Commit the in-memory state.
  l.Commit();

  VLOG(1) << "ReservePgsqlOids response: " << resp->ShortDebugString();

  return Status::OK();
}

Status CatalogManager::GetYsqlCatalogConfig(const GetYsqlCatalogConfigRequestPB* req,
                                            GetYsqlCatalogConfigResponsePB* resp,
                                            rpc::RpcContext* rpc) {
  VLOG(1) << "GetYsqlCatalogConfig request: " << req->ShortDebugString();
  if (PREDICT_FALSE(FLAGS_TEST_get_ysql_catalog_version_from_sys_catalog)) {
    uint64_t catalog_version = 0;
    RETURN_NOT_OK(GetYsqlCatalogVersion(&catalog_version, nullptr /* last_breaking_version */));
    resp->set_version(catalog_version);
    return Status::OK();
  }

  // Per-database catalog version mode is now mandatory; the caller must pass a namespace.
  SCHECK(
      req->has_namespace_(), IllegalState,
      "GetYsqlCatalogConfig requires a namespace in per-database catalog version mode");

  auto ns = VERIFY_RESULT(FindNamespace(req->namespace_()));
  const uint32_t db_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(ns->id()));
  uint64_t catalog_version = 0;
  RETURN_NOT_OK(GetYsqlDBCatalogVersion(
      db_oid, &catalog_version, nullptr /* last_breaking_version */));
  resp->set_version(catalog_version);
  return Status::OK();
}

Status CatalogManager::CopyPgsqlSysTables(const NamespaceInfo& ns,
                                          const std::vector<TableInfoPtr>& tables,
                                          const LeaderEpoch& epoch) {
  if (tables.empty()) {
    return Status::OK();
  }
  if (FLAGS_TEST_fail_yugabyte_namespace_creation_on_second_attempt && ns.name() == "yugabyte") {
    static int32_t attempt = 0;
    attempt++;
    LOG(INFO) << "TEST: yugabyte namespace creation attempt #" << attempt;

    if (attempt == 2) {
      LOG(INFO) << "TEST: Injecting failure on yugabyte creation attempt 2";
      return STATUS(InternalError, "TEST: Injected CopyPgsqlSysTables failure for yugabyte");
    }
  }
  const uint32_t database_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(ns.id()));
  vector<TableId> source_table_ids;
  vector<TableId> target_table_ids;
  tablet::ChangeMetadataRequestPB change_meta_req;
  // No batching for initdb or if flag is not set.
  auto batching = !initial_snapshot_writer_ && FLAGS_batch_ysql_system_tables_metadata;
  std::vector<CreateYsqlSysTableData> table_datas;
  if (batching) {
    table_datas.reserve(tables.size());
  }
  auto writer = batching ? sys_catalog_->NewWriter(epoch.leader_term) : nullptr;

  for (const auto& table : tables) {
    const uint32_t table_oid = VERIFY_RESULT(GetPgsqlTableOid(table->id()));
    const TableId table_id = GetPgsqlTableId(database_oid, table_oid);

    // Hold read lock until rows from the table are copied also.
    auto l = table->LockForRead();

    // Skip shared table.
    if (l->pb.is_pg_shared_table()) {
      continue;
    }

    CreateYsqlSysTableData table_data;
    if (batching) {
      table_datas.emplace_back();
    }
    auto& data = batching ? table_datas.back() : table_data;

    Status status = data.InitRequest(database_oid, table_id, l.data());
    if (status.ok() && !batching) {
      status = CreateYsqlSysTable(ns, data, epoch);
    }
    if (!status.ok()) {
      return status.CloneAndPrepend(Format(
          "Failure when creating PGSQL System Tables: $0",
          data.resp.error().ShortDebugString()));
    }

    source_table_ids.push_back(table->id());
    target_table_ids.push_back(table_id);
  }

  if (!table_datas.empty()) {
    TabletInfoPtr sys_catalog_tablet;
    {
      LockGuard lock(mutex_);
      for (auto& data : table_datas) {
        RETURN_NOT_OK(CreateYsqlSysTableInMemory(ns, data));
      }
      sys_catalog_tablet = tablet_map_->find(kSysCatalogTabletId)->second;
    }
    {
      auto tablet_lock = sys_catalog_tablet->LockForWrite();
      for (auto& data : table_datas) {
        RETURN_NOT_OK(AddYsqlSysTableToSystemTablet(sys_catalog_tablet, data, tablet_lock));
      }
      RETURN_NOT_OK(writer->Mutate<false>(
          QLWriteRequestPB::QL_STMT_UPDATE, sys_catalog_tablet));

      tablet_lock.Commit();
    }

    for (auto& data : table_datas) {
      RETURN_NOT_OK(CompleteCreateYsqlSysTable(data, epoch, &change_meta_req, writer.get()));
    }

    // Sync change metadata requests for the entire batch.
    RETURN_NOT_OK(tablet::SyncReplicateChangeMetadataOperation(
        &change_meta_req, sys_catalog_->tablet_peer().get(), epoch.leader_term));
    // Sync sys catalog table upserts for the entire batch.
    RETURN_NOT_OK(sys_catalog_->SyncWrite(writer.get()));
  }

  RETURN_NOT_OK(
      sys_catalog_->CopyPgsqlTables(source_table_ids, target_table_ids, epoch.leader_term));
  return Status::OK();
}

size_t CatalogManager::GetNumLiveTServersForPlacement(const PlacementId& placement_id) {
  auto blacklist = BlacklistSetFromPB();
  TSDescriptorVector ts_descs;
  master_->ts_manager()->GetAllLiveDescriptorsInCluster(
      &ts_descs, placement_id, (blacklist.ok() ? *blacklist : BlacklistSet()));
  return ts_descs.size();
}

TSDescriptorVector CatalogManager::GetAllLiveNotBlacklistedTServers() const {
  TSDescriptorVector ts_descs;
  auto blacklist = BlacklistSetFromPB();
  master_->ts_manager()->GetAllLiveDescriptors(
      &ts_descs, blacklist.ok() ? *blacklist : BlacklistSet());
  return ts_descs;
}

namespace {

std::string GetStatefulServiceTableName(const StatefulServiceKind& service_kind) {
  return ToLowerCase(StatefulServiceKind_Name(service_kind)) + "_table";
}
}  // namespace

Status CatalogManager::CanAddPartitionsToTable(
    size_t desired_partitions, const PlacementInfoPB& placement_info) {
  TSDescriptorVector ts_descs;
  master_->ts_manager()->GetAllLiveDescriptors(&ts_descs);
  auto max_tablets = FLAGS_max_create_tablets_per_ts * ts_descs.size();
  auto replicas_per_tablet = GetNumReplicasOrGlobalReplicationFactor(placement_info);
  if (replicas_per_tablet > 1 && max_tablets > 0 && desired_partitions > max_tablets) {
    std::string msg = Format("The requested number of tablets ($0) is over the permitted "
                             "maximum ($1)", desired_partitions, max_tablets);
    return STATUS(InvalidArgument, msg);
  }
  return Status::OK();
}

Status CatalogManager::CanSupportAdditionalTabletsForTableCreation(
    int num_tablets, const ReplicationInfoPB& replication_info) const {
  // Don't check for tablet limits if we potentially don't have information from all the live
  // TServers.  To make sure we have the needed information, don't check for
  // FLAGS_initial_tserver_registration_duration_secs after a master leadership change.
  if (TimeSinceElectedLeader() <
      MonoDelta::FromSeconds(FLAGS_initial_tserver_registration_duration_secs)) {
    return Status::OK();
  }
  TSDescriptorVector ts_descs;
  auto blacklist_result = BlacklistSetFromPB();
  master_->ts_manager()->GetAllDescriptors(&ts_descs);
  // todo(zdrudi): We probably don't want to replace the blacklist with a dummy here.
  // If getting the blacklist failed, we were probably called during a sys catalog load.
  // so we should error out.
  return CanCreateTabletReplicas(
      num_tablets, replication_info, ts_descs,
      blacklist_result ? *blacklist_result : BlacklistSet());
}

Status CatalogManager::CanSupportAdditionalTablet(
    const TableInfoPtr& table, const ReplicationInfoPB& replication_info) const {
  return CanSupportAdditionalTabletsForTableCreation(1, replication_info);
}

namespace {

Status PrintTableInfoForYsqlMajorVersionUpgrade(const scoped_refptr<TableInfo>& table,
                                                const SchemaPB& request_schema_pb) {
  if (FLAGS_hide_pg_catalog_table_creation_logs) {
    return Status::OK();
  }
  Schema request_schema;
  RETURN_NOT_OK(SchemaFromPB(request_schema_pb, &request_schema));
  auto existing_schema = VERIFY_RESULT(table->GetSchema());
  if (!request_schema.Equals(existing_schema)) {
    // During a major YSQL upgrade, with columns that have been dropped, the master's Schema
    // object doesn't keep a record. However, PostgreSQL does. To restore ordering properly,
    // pg_restore sends a dummy value for each dropped column in the CreateTable request (see
    // comments about dropped columns in dumpTableSchema in pg_dump.c). We ignore the dummy value
    // here, and later ignore the ALTER TABLE DROP COLUMN statement inside
    // CatalogManager::AlterTable() as well. Note that the ordering will already be compatible
    // because an equivalent set of drop column steps has already happened on the prior ysql major
    // version.
    //
    // Here we log the existing and request schemas for debugging purposes.
    SchemaPB existing_schema_pb;
    SchemaToPB(existing_schema, &existing_schema_pb);
    LOG(INFO) << "During a major YSQL upgrade, CreateTable request schema: "
              << request_schema_pb.DebugString()
              << " does not equal existing schema: " << existing_schema_pb.DebugString();
  }
  LOG(INFO) << "Table already exists with id " << table->id()
            << " during a major YSQL upgrade, returning early from CreateTable";
  return Status::OK();
}

}  // namespace

Result<ColocationId> CatalogManager::ObtainColocationId(
    const CreateTableRequestPB& req, const TablegroupInfo* tablegroup,
    bool is_colocated_via_database, const NamespaceId& namespace_id,
    const NamespaceName& namespace_name, const TableInfoPtr& indexed_table) {
  if (tablegroup) {
    return ConceiveColocationId(req, [tablegroup](auto colocation_id) {
      return tablegroup->HasChildTable(colocation_id);
    });
  }

  std::vector<TableId> table_ids;
  if (is_colocated_via_database) {
    auto it = colocated_db_tablets_map_.find(namespace_id);
    if (it == colocated_db_tablets_map_.end()) {
      return STATUS_FORMAT(
          IllegalState, "Database $0 doesn't have a colocation tablet", namespace_name);
    }
    table_ids = it->second->GetTableIds();
  } else if (req.index_info().has_vector_idx_options()) {
    table_ids = indexed_table->GetIndexIds();
  } else {
    return STATUS(RuntimeError, "Unexpected colocation mode");
  }

  std::unordered_set<ColocationId> colocation_ids;
  colocation_ids.reserve(table_ids.size());
  for (const TableId& table_id : table_ids) {
    DCHECK(!table_id.empty());
    const auto colocated_table_info = GetTableInfoUnlocked(table_id);
    if (!colocated_table_info) {
      // Needed because of #11129, should be replaced with DCHECK after the fix.
      continue;
    }
    colocation_ids.insert(colocated_table_info->GetColocationId());
  }

  return ConceiveColocationId(req, [&colocation_ids](auto colocation_id) {
    return ContainsKey(colocation_ids, colocation_id);
  });
}

namespace {

bool EnableTableOwnedVectorReverseMapping() {
  return FLAGS_TEST_table_owned_vector_reverse_mapping != -1
      ? FLAGS_TEST_table_owned_vector_reverse_mapping != 0
      : FLAGS_enable_table_owned_vector_reverse_mapping;
}

// An index on a table that does not write the reverse mapping must store the payload, it is the
// only way for its search to resolve rows. Compaction drops deleted vectors of an index which
// stores payloads via the reverse mapping when the table writes it, and only a table which owns the
// reverse mapping has entries for the vectors backfilled into such an index.
Result<bool> VectorIndexStoresPayload(
    const TablePropertiesPB& indexed_table_properties, const std::string& index_name,
    const std::string& indexed_table_name) {
  if (indexed_table_properties.skip_vector_reverse_mapping()) {
    return true;
  }
  if (!FLAGS_vector_index_store_payload) {
    return false;
  }
  SCHECK(indexed_table_properties.owns_vector_reverse_mapping(), NotSupported, Format(
      "Vector index $0 cannot store payloads, see vector_index_store_payload: its table $1 "
      "writes the vector reverse mapping without owning it. Turn off vector_index_store_payload, "
      "or recreate the table with it off while enable_table_owned_vector_reverse_mapping is on",
      index_name, indexed_table_name));
  return true;
}

// Sets the initial IndexInfoPB.birth_time_state of a new YSQL index: whether its birth_time is
// not final yet, and which build path finalizes it. Vector indexes are not covered by the read
// guard.
void SetInitialIndexBirthTimeState(
    const CreateTableRequestPB& req, bool index_backfill_enabled, IndexInfoPB* index_info) {
  if (!FLAGS_enable_ysql_index_birth_time_state || index_info->has_vector_idx_options()) {
    return;
  }
  if (index_backfill_enabled && !req.skip_index_backfill()) {
    // Finalized when backfill completes (BackfillTable::AllowCompactionsToGCDeleteMarkers).
    index_info->set_birth_time_state(IndexInfoPB::BIRTH_TIME_PENDING_BACKFILL);
    return;
  }
  if (req.skip_index_backfill() && req.has_transaction() && req.ysql_yb_ddl_rollback_enabled()) {
    // Finalized when the CREATE INDEX transaction commits (HandleSuccessfulYsqlDdlTxn). That only
    // runs for tables with DDL transaction verification, so without it the index stays FINAL.
    index_info->set_birth_time_state(IndexInfoPB::BIRTH_TIME_PENDING_DDL_COMMIT);
    index_info->set_birth_time_pending_txn_id(req.transaction().transaction_id());
  }
}

} // namespace

Status CatalogManager::PersistNewTable(
    const CreateTableRequestPB& req, const TableInfoPtr& table, const TabletInfos& tablets,
    TableInfoWithWriteLock& indexed_table, IndexInfoPB* index_info, bool index_backfill_enabled,
    bool is_pg_table, const LeaderEpoch& epoch, CreateTableResponsePB* resp) {
  // For an index, add the index info to the uncommitted metadata of the indexed table, so that
  // both tables are written to the sys catalog in a single operation.
  if (IsIndex(req)) {
    if (index_backfill_enabled && !req.skip_index_backfill()) {
      if (is_pg_table) {
        // YSQL: start at some permission before backfill.  The real enforcement happens with
        // pg_index system table's indislive and indisready columns.  Choose WRITE_AND_DELETE
        // because it will probably be less confusing.
        index_info->set_index_permissions(INDEX_PERM_WRITE_AND_DELETE);
      } else {
        // YCQL
        index_info->set_index_permissions(INDEX_PERM_DELETE_ONLY);
      }
    }

    RETURN_NOT_OK_PREPEND(
        PrepareAddIndexInfoToTable(indexed_table, *index_info, resp),
        "An error occurred while inserting index info");
  }

  // if test flag to abort create table is set and this is to create
  // test table, fake abort the table creation.
  // case 1: fakes the case where the Upsert failed.
  RETURN_NOT_OK(TEST_MaybeFakeAbortTableCreation(1, req.name()));

  // An index and the indexed table that references it are written in a single operation, so that
  // the index can never be persisted without the reference to it.
  RETURN_NOT_OK_PREPEND(
      IsIndex(req) ? sys_catalog_->Upsert(epoch, table, tablets, indexed_table.info)
                   : sys_catalog_->Upsert(epoch, table, tablets),
      "An error occurred while inserting to sys-tablets");
  VLOG(3) << "SysTablesEntryPB after CreateTable: " << table->metadata().dirty().pb.DebugString();
  TRACE("Wrote table and tablets to system table");

  return Status::OK();
}

// Create a new table.
// See README file in this directory for a description of the design.
Status CatalogManager::CreateTable(const CreateTableRequestPB* orig_req,
                                   CreateTableResponsePB* resp,
                                   rpc::RpcContext* rpc,
                                   const LeaderEpoch& epoch) {
  DVLOG(3) << __PRETTY_FUNCTION__ << " Begin. " << orig_req->DebugString();

  TableCommitLockAssertSuppression no_table_commit_assert;

  const bool is_pg_table = orig_req->table_type() == PGSQL_TABLE_TYPE;
  const bool is_pg_catalog_table = is_pg_table && orig_req->is_pg_catalog_table();
  if (!is_pg_catalog_table || !FLAGS_hide_pg_catalog_table_creation_logs) {
    LOG(INFO) << "CreateTable from " << RequestorString(rpc)
                << ":\n" << orig_req->DebugString();
  } else {
    LOG(INFO) << "CreateTable from " << RequestorString(rpc) << ": " << orig_req->name();
  }

  // Look up the namespace and verify if it exists.
  TRACE("Looking up namespace");
  auto ns = VERIFY_RESULT(FindNamespace(orig_req->namespace_()));

  // If we're doing a major YSQL upgrade, then for a user table, we expect it to already
  // exist. We will wire the current version's catalog to it. For a PG catalog table, we expect it
  // to be creating the new version's PG catalog, and so the table must not already exist.
  if (ysql_manager_->IsMajorUpgradeInProgress()) {
    LockGuard lock(mutex_);
    auto ns_lock = ns->LockForRead();
    TRACE("Acquired catalog manager lock");

    RSTATUS_DCHECK_EQ(
        orig_req->table_type(), PGSQL_TABLE_TYPE, IllegalState,
        "Creating non-PGSQL table during a major YSQL upgrade");
    scoped_refptr<TableInfo> table = tables_->FindTableOrNull(orig_req->table_id());
    if (table != nullptr && !table->is_deleted()) {
      RSTATUS_DCHECK(!is_pg_catalog_table, IllegalState,
                     "Detected a pre-existing catalog table in CreateTable during a ysql major "
                     "version upgrade.");
      RETURN_NOT_OK(PrintTableInfoForYsqlMajorVersionUpgrade(table, orig_req->schema()));
      resp->set_table_id(table->id());
      return Status::OK();
    }
    RSTATUS_DCHECK(
        is_pg_catalog_table, IllegalState,
        "No new tables can be created during a major YSQL upgrade");
  }

  RETURN_NOT_OK(CreateGlobalTransactionStatusTableIfNeededForNewTable(*orig_req, rpc, epoch));
  RETURN_NOT_OK(MaybeCreateLocalTransactionTable(*orig_req, rpc, epoch));

  if (is_pg_catalog_table) {
    // No batching for migration.
    auto ns = VERIFY_RESULT(FindNamespace(orig_req->namespace_()));
    CreateYsqlSysTableData data;
    auto result = data.InitRequest(*orig_req);
    if (result.ok()) {
      result = CreateYsqlSysTable(*ns, data, epoch);
    }
    *resp = data.resp;
    return result;
  }

  RETURN_NOT_OK(xcluster_manager_->ValidateCreateTableRequest(*orig_req));
  RETURN_NOT_OK(CDCSDKValidateCreateTableRequest(*orig_req));

  // Copy the request, so we can fill in some defaults.
  CreateTableRequestPB req = *orig_req;

  // For index table, find the table info
  TableInfoWithWriteLock indexed_table;
  if (IsIndex(req)) {
    TRACE("Looking up indexed table");
    indexed_table.info = GetTableInfo(req.indexed_table_id());
    if (!indexed_table) {
      return STATUS_FORMAT(
            NotFound, "The indexed table $0 does not exist", req.indexed_table_id());
    }

    TRACE("Locking indexed table");
    RETURN_NOT_OK(CatalogManagerUtil::CheckIfTableDeletedOrNotVisibleToClient(
        indexed_table->LockForRead(), resp));
  }

  // Validate schema.
  Schema schema;
  RETURN_NOT_OK(SchemaFromPB(req.schema(), &schema));
  RETURN_NOT_OK(ValidateCreateTableSchema(schema, resp));

  // Pre-colocation GA colocated tables in a legacy colocated database are colocated via database,
  // but after GA, colocated tables are colocated via tablegroups.
  bool is_colocated_via_database;
  NamespaceId namespace_id;
  NamespaceName namespace_name;
  {
    {
      auto ns_lock = ns->LockForRead();
      if (ns->database_type() != GetDatabaseTypeForTable(req.table_type())) {
        Status s = STATUS(NotFound, "Namespace not found");
        return SetupError(resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND, s);
      }
      namespace_id = ns->id();
      namespace_name = ns->name();
    }
    is_colocated_via_database =
        (IsColocatedDbParentTableId(req.table_id()) ||
         IsColocatedNamespace(namespace_id)) &&
        // Opt out of colocation if the request says so.
        (!req.has_is_colocated_via_database() || req.is_colocated_via_database()) &&
        // Opt out of colocation if the indexed table opted out of colocation.
        (!indexed_table || indexed_table->colocated());
  }

  const bool is_vector_index = req.index_info().has_vector_idx_options();
  const bool colocated = is_colocated_via_database || req.has_tablegroup_id() || is_vector_index;
  SCHECK(
      !colocated || req.has_table_id(), InvalidArgument,
      "Colocated table should specify a table ID");

  // If colocated tables with tablespaces are not enabled then tablespaces cannot be specified for
  // indexes on colocated tables. The deprecated flag counts as well, because postgres honors it
  // too (see AppendPgGFlags). Vector indexes are exempt: they are copartitioned with (and stored
  // on) the indexed table's tablets, so a tablespace recorded for them only mirrors the indexed
  // table's tablespace for catalog consistency and is never used for the vector index's (shared)
  // placement.
  SCHECK(
      FLAGS_ysql_yb_enable_colocated_tables_with_tablespaces ||
          deprecated_flag_do_not_use::FLAGS_ysql_enable_colocated_tables_with_tablespaces ||
          !colocated || !IsIndex(req) || is_vector_index || !req.has_tablespace_id(),
      InvalidArgument, "TABLESPACE is not supported for indexes on colocated tables.");

  // TODO: If this is a colocated index table, convert any hash partition columns into
  // range partition columns.
  // This is because postgres does not know that this index table is in a colocated database.
  // When we get to the "tablespaces" step where we store this into PG metadata, then PG will know
  // if db/table is colocated and do the work there.
  if (colocated && IsIndex(req)) {
    for (auto& col_pb : *req.mutable_schema()->mutable_columns()) {
      col_pb.set_is_hash_key(false);
    }
  }

  // checking that referenced user-defined types (if any) exist.
  {
    SharedLock lock(mutex_);
    for (size_t i = 0; i < schema.num_columns(); i++) {
      for (const auto &udt_id : schema.column(i).type()->GetUserDefinedTypeIds()) {
        if (FindPtrOrNull(udtype_ids_map_, udt_id) == nullptr) {
          Status s = STATUS(InvalidArgument, "Referenced user-defined type not found");
          return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
        }
      }
    }
  }
  // TODO (ENG-1860) The referenced namespace and types retrieved/checked above could be deleted
  // some time between this point and table creation below.

  // Usually the column ids are available if it's called on the backup-restoring code path
  // (from CatalogManager::RecreateTable). Else the column ids must be empty in the client schema.
  if (!schema.has_column_ids()) {
    schema.InitColumnIdsByDefault();
  }

  if (colocated) {
    // If the table is colocated, then there should be no hash partition columns.
    // Do the same for tables that are being placed in tablegroups.
    if (schema.num_hash_key_columns() > 0) {
      Status s = STATUS(InvalidArgument, "Cannot colocate hash partitioned table");
      return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
    }
  } else if (
      !req.partition_schema().has_hash_schema() && !req.partition_schema().has_range_schema()) {
    // If neither hash nor range schema have been specified by the protobuf request, we assume the
    // table uses a hash schema, and we use the table_type and hash_key to determine the hashing
    // scheme (redis or multi-column) that should be used.
    if (req.table_type() == REDIS_TABLE_TYPE) {
      req.mutable_partition_schema()->set_hash_schema(PartitionSchemaPB::REDIS_HASH_SCHEMA);
    } else if (schema.num_hash_key_columns() > 0) {
      req.mutable_partition_schema()->set_hash_schema(PartitionSchemaPB::MULTI_COLUMN_HASH_SCHEMA);
    } else {
      Status s = STATUS(InvalidArgument, "Unknown table type or partitioning method");
      return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
    }
  }

  if (IsReplicationInfoSet(req.replication_info()) && req.table_type() == PGSQL_TABLE_TYPE) {
    const Status s = STATUS(InvalidArgument, "Cannot set placement policy for YSQL tables "
        "use Tablespaces instead");
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_REQUEST, s);
  }

  // Get placement info.
  const ReplicationInfoPB& replication_info = VERIFY_RESULT(
    GetTableReplicationInfo(req.replication_info(), req.tablespace_id()));
  // Whether the table is joining an existing colocation group, in other words it is a colocated
  // non-parent table. Such tables will reuse tablets of their respective colocation group.
  bool joining_colocation_group =
      colocated && !IsColocationParentTableId(req.table_id());

  int num_tablets = VERIFY_RESULT(
      CalculateNumTabletsForTableCreation(req, schema, replication_info.live_replicas()));
  auto s = CanAddPartitionsToTable(num_tablets, replication_info.live_replicas());
  if (!s.ok()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::TOO_MANY_TABLETS, s);
  }
  if (!joining_colocation_group) {
    s = CanSupportAdditionalTabletsForTableCreation(num_tablets, replication_info);
    if (!s.ok()) {
      IncrementCounter(metric_create_table_too_many_tablets_);
      return SetupError(resp->mutable_error(), MasterErrorPB::TOO_MANY_TABLETS, s);
    }
  }
  const auto [partition_schema, partitions] =
      VERIFY_RESULT(CreatePartitions(schema, num_tablets, colocated, &req, resp));

  if (!FLAGS_TEST_skip_placement_validation_createtable_api) {
    ValidateReplicationInfoRequestPB validate_req;
    validate_req.mutable_replication_info()->CopyFrom(replication_info);
    ValidateReplicationInfoResponsePB validate_resp;
    RETURN_NOT_OK(ValidateReplicationInfo(&validate_req, &validate_resp));
  }

  // For index table, populate the index info.
  IndexInfoPB index_info;

  const bool index_backfill_enabled = IsIndexBackfillEnabled(
      orig_req->table_type(), orig_req->schema().table_properties().is_transactional());
  if (req.has_index_info()) {
    // Current message format.
    index_info.CopyFrom(req.index_info());

    // Assign column-ids that have just been computed and assigned to "index_info".
    if (is_vector_index) {
      auto& vector_index_options = *index_info.mutable_vector_idx_options();
      vector_index_options.set_id(AsString(VERIFY_RESULT(GetPgsqlTableOid(req.table_id()))));
      auto indexed_table_lock = indexed_table->LockForRead();
      vector_index_options.set_store_payload(VERIFY_RESULT(VectorIndexStoresPayload(
          indexed_table_lock->schema().table_properties(), req.name(),
          indexed_table_lock->name())));
      vector_index_options.mutable_hnsw()->set_backend(
          FLAGS_vector_index_backend == kYbHnswUsearch
              ? HnswBackend::YB_HNSW_USEARCH : HnswBackend::YB_HNSW_HNSWLIB);
      // Tenants are only for the hnswlib backend. A tenant leaves at least the last component of
      // the primary key, otherwise every row would be its own tenant.
      if (vector_index_options.store_payload() &&
          vector_index_options.hnsw().backend() == HnswBackend::YB_HNSW_HNSWLIB) {
        auto num_components = Schema::NumHashGroupAndRangeComponents(indexed_table_lock->schema());
        vector_index_options.set_tenant_hash_group_and_range_components(
            narrow_cast<uint32_t>(std::min<size_t>(
                FLAGS_vector_index_tenant_hash_group_and_range_components,
                num_components ? num_components - 1 : 0)));
      }
    } else if (!is_pg_table) {
      DCHECK_EQ(index_info.columns().size(), schema.num_columns())
        << "Number of columns are not the same between index_info and index_schema";
      for (size_t colidx = 0; colidx < schema.num_columns(); colidx++) {
        index_info.mutable_columns(narrow_cast<int>(colidx))->set_column_id(
            schema.column_id(colidx));
      }
    }
  } else if (req.has_indexed_table_id()) {
    // Old client message format when rolling upgrade (Not having "index_info").
    IndexInfoBuilder index_info_builder(&index_info);
    index_info_builder.ApplyProperties(req.indexed_table_id(),
        req.is_local_index(), req.is_unique_index());
    if (orig_req->table_type() != PGSQL_TABLE_TYPE) {
      auto indexed_schema = VERIFY_RESULT(indexed_table->GetSchema());
      RETURN_NOT_OK(index_info_builder.ApplyColumnMapping(indexed_schema, schema));
    }
  }

  if (req.has_index_info() && is_pg_table) {
    SetInitialIndexBirthTimeState(req, index_backfill_enabled, &index_info);
  }

  if ((req.has_index_info() || req.has_indexed_table_id()) &&
      index_backfill_enabled &&
      !req.skip_index_backfill()) {
    // Start off the index table with major compactions disabled. We need this to retain the delete
    // markers until the backfill process is completed.  No need to set index_permissions in the
    // index table.
    schema.SetRetainDeleteMarkers(true);
  }

  LOG(INFO) << "CreateTable with IndexInfo " << AsString(index_info);

  TableInfoPtr table;
  TabletInfos tablets;
  {
    UniqueLock lock(mutex_);
    auto ns_lock = ns->LockForRead();
    TRACE("Acquired catalog manager lock");

    // Verify that the table does not exist.
    // Use table_names_map_ to check for table existence for all table types except YSQL
    // tables.
    // Use tables_ to check for YSQL table existence because
    // (1) table_names_map_ isn't used for YSQL tables.
    // (2) under certain circumstance, a client can send out duplicate CREATE TABLE
    // requests containing same table id to master.
    // (3) two concurrent CREATE TABLEs using the same fully qualified name cannot both succeed
    // because of the pg_class unique index on the qualified name.
    Status s = Status::OK();
    if (req.table_type() == PGSQL_TABLE_TYPE) {
      table = tables_->FindTableOrNull(req.table_id());
      // We rarely remove deleted entries from tables_, so it is necessary to check if TableInfoPtr
      // retrieved from tables_ corresponds to a deleted table/index or not. If it corresponds to a
      // deleted entry, then the entry in tables_ can be replaced.
      // On the other hand, on master restart or leader change, we do not load deleted
      // tables/indexes in memory.
      if (table != nullptr && !table->is_deleted()) {
        s = STATUS_FORMAT(AlreadyPresent, "Object with id $0 ('$1.$2') already exists",
                          table->id(), ns->name(), table->name());
      }
    } else {
      table = FindPtrOrNull(table_names_map_, {namespace_id, req.name()});
      if (table != nullptr) {
        s = STATUS_FORMAT(AlreadyPresent,
                "Object '$0.$1' already exists", ns->name(), table->name());
      }
    }
    if (!s.ok()) {
      LOG(WARNING) << "Found table: " << table->ToStringWithState()
                   << ". Failed creating table with error: "
                   << s.ToString() << " Request:\n" << orig_req->DebugString();
      // If the table already exists, we set the response table_id field to the id of the table that
      // already exists. This is necessary because before we return the error to the client (or
      // success in case of a "CREATE TABLE IF NOT EXISTS" request) we want to wait for the existing
      // table to be available to receive requests. And we need the table id for that.
      resp->set_table_id(table->id());
      return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_ALREADY_PRESENT, s);
    }

    // Namespace state validity check:
    // 1. Allow Namespaces that are RUNNING
    // 2. Allow Namespaces that are PREPARING under 2 situations
    //    2a. System Namespaces.
    //    2b. The parent table from a legacy Colocated Namespace.
    const auto parent_table_name = GetColocatedDbParentTableName(ns->id());
    bool valid_ns_state = (ns->state() == SysNamespaceEntryPB::RUNNING) ||
      (ns->state() == SysNamespaceEntryPB::PREPARING &&
        (ns->name() == kSystemNamespaceName || req.name() == parent_table_name));
    if (!valid_ns_state) {
      Status s = STATUS_FORMAT(TryAgain, "Invalid Namespace State ($0). Cannot create $1.$2",
          SysNamespaceEntryPB::State_Name(ns->state()), ns->name(), req.name());
      return SetupError(resp->mutable_error(), NamespaceMasterError(ns->state()), s);
    }

    // Check whether this CREATE TABLE request which has a tablegroup_id is for a normal user table
    // or the request to create the parent table for the tablegroup.
    TablegroupInfo* tablegroup = nullptr;
    if (colocated && req.has_tablegroup_id()) {
      tablegroup = tablegroup_manager_->Find(req.tablegroup_id());
      bool is_parent = IsTablegroupParentTableId(req.table_id());
      if (tablegroup == nullptr && !is_parent) {
        Status s = STATUS_FORMAT(InvalidArgument, "Tablegroup with ID $0 does not exist",
                                 req.tablegroup_id());
        return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, s);
      }
      if (tablegroup != nullptr && is_parent) {
        Status s = STATUS_FORMAT(AlreadyPresent, "Tablegroup with ID $0 already exists",
                                 req.tablegroup_id());

        return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_ALREADY_PRESENT, s);
      }
    }

    // Generate colocation ID in advance in order to fail before CreateTableInMemory is called.
    auto colocation_id = kColocationIdNotSet;
    if (joining_colocation_group) {
      auto result = ObtainColocationId(
          req, tablegroup, is_colocated_via_database, namespace_id, namespace_name,
          indexed_table.info);
      if (!result.ok()) {
        return SetupError(resp->mutable_error(), MasterErrorPB::INTERNAL_ERROR, result.status());
      }
      colocation_id = *result;
    }

    RETURN_NOT_OK(CreateTableInMemory(
        req, schema, partition_schema, namespace_id, namespace_name, partitions, colocated,
        IsSystemObject::kFalse, &index_info, joining_colocation_group ? nullptr : &tablets, resp,
        &table, &indexed_table));
    if (IsIndex(req)) {
      TEST_SYNC_POINT_CALLBACK("CreateTable::IndexedTableLocked", indexed_table.info.get());
    }

    // Section is executed when a table is either the parent table or a user table in a colocation
    // group.
    if (colocated) {
      if (!joining_colocation_group) {
        // This is a dummy parent table of a newly created colocation group.
        // It creates a dummy tablet for the colocation group along with updating the
        // catalog manager maps.
        tablets[0]->mutable_metadata()->mutable_dirty()->pb.set_colocated(true);
        if (is_colocated_via_database) {
          RSTATUS_DCHECK(
              table->IsColocatedDbParentTable(), InternalError,
              "Expected colocated database to produce a colocation parent table");
          RSTATUS_DCHECK_EQ(
              tablets.size(), 1U, InternalError,
              "Only one tablet should be created for each colocated database");
          CHECK(table->id() == GetColocatedDbParentTableId(namespace_id))
              << table->id() << ", " << namespace_id;

          colocated_db_tablets_map_[ns->id()] = tablet_map_->find(tablets[0]->id())->second;
        } else {
          RSTATUS_DCHECK(
              table->IsTablegroupParentTable(), InternalError,
              "Expected tablegroup to produce a tablegroup parent table");
          RSTATUS_DCHECK_EQ(
              tablets.size(), 1U, InternalError,
              "Only one tablet should be created for each tablegroup");
          CHECK(table->id() == GetTablegroupParentTableId(req.tablegroup_id()) ||
                table->id() == GetColocationParentTableId(req.tablegroup_id()))
              << table->id() << ", " << req.tablegroup_id() << ", " << namespace_id;

          // Define a new tablegroup
          DCHECK(tablegroup == nullptr);
          tablegroup =
              VERIFY_RESULT(tablegroup_manager_->Add(
                  ns->id(), req.tablegroup_id(),
                  tablet_map_->find(tablets[0]->id())->second));
        }
      } else {
        // Adding a table to an existing colocation tablet.
        std::optional<uint32_t> current_partition_list_version;
        if (is_vector_index) {
          tablets = VERIFY_RESULT(indexed_table->GetTablets(GetTabletsMode::kOrderByTabletId));

          // Since the vector index table shares the same tablets with the indexable table,
          // it is necessary to propagate the actual partition list version. It is safe to read
          // the partition list version here because the indexable table holds the write lock.
          current_partition_list_version = indexed_table.lock->pb.partition_list_version();
        } else {
          auto tablet = tablegroup ?
              tablegroup->tablet() :
              colocated_db_tablets_map_[ns->id()];
          RSTATUS_DCHECK(
              tablet->colocated(), InternalError,
              Format("Colocation group tablet $0 should be marked as colocated",
                     tablet->id()));
          tablets.push_back(tablet);
        }
        if (tablegroup) {
          RETURN_NOT_OK(tablegroup->AddChildTable(table->id(), colocation_id));
        }
        lock.unlock();

        auto& table_pb = table->mutable_metadata()->mutable_dirty()->pb;
        for (const auto& tablet : tablets) {
          auto tablet_lock = tablet->LockForRead();
          if (table_pb.parent_table_id().empty()) {
            table_pb.set_parent_table_id(tablet_lock->pb.table_id());
          } else {
            RSTATUS_DCHECK_EQ(table_pb.parent_table_id(), tablet_lock->pb.table_id(), RuntimeError,
                              "Different table ids in tablets");
          }
          RETURN_NOT_OK(table->AddTablet(tablet, tablet_lock.data()));
        }

        CHECK_NE(colocation_id, kColocationIdNotSet);
        table_pb.mutable_schema()->mutable_colocated_table_id()->set_colocation_id(colocation_id);

        if (current_partition_list_version.has_value()) {
          table_pb.set_partition_list_version(*current_partition_list_version);
          LOG(INFO) << "Partition list version is set to " << table_pb.partition_list_version();
        }

      }
    }
  }

  // For create transaction table requests with tablespace id, save the tablespace id.
  const auto is_transaction_status_table =
      orig_req->table_type() == TableType::TRANSACTION_STATUS_TABLE_TYPE;
  if (is_transaction_status_table && req.has_tablespace_id()) {
    table->mutable_metadata()->mutable_dirty()->pb.set_transaction_table_tablespace_id(
        req.tablespace_id());
  }

  // Tables with a transaction should be rolled back if the transaction does not get committed.
  // Store this on the table persistent state until the transaction has been a verified success.
  TransactionMetadata txn;
  bool schedule_ysql_txn_verifier = false;
  if (req.has_transaction() &&
      (FLAGS_enable_transactional_ddl_gc || req.ysql_yb_ddl_rollback_enabled())) {
    table->mutable_metadata()->mutable_dirty()->pb.mutable_transaction()->
        CopyFrom(req.transaction());
    txn = VERIFY_RESULT(TransactionMetadata::FromPB(req.transaction()));
    RSTATUS_DCHECK(!txn.status_tablet.empty(), Corruption, "Given incomplete Transaction");

    // Set the YsqlTxnVerifierState.
    if (req.ysql_yb_ddl_rollback_enabled()) {
      auto* verifier_state =
          table->mutable_metadata()->mutable_dirty()->pb.add_ysql_ddl_txn_verifier_state();
      verifier_state->set_contains_create_table_op(true);
      if (req.has_sub_transaction_id()) {
        RSTATUS_DCHECK_GE(
            req.sub_transaction_id(), kMinSubTransactionId, InvalidArgument,
            "Given invalid sub_transaction_id");
        verifier_state->set_sub_transaction_id(req.sub_transaction_id());
      }
      schedule_ysql_txn_verifier = true;
    }
  }

  RETURN_NOT_OK(xcluster_manager_->ProcessCreateTableReq(
      req, table->mutable_metadata()->mutable_dirty()->pb, table->id(), namespace_id));

  if (PREDICT_FALSE(FLAGS_TEST_simulate_slow_table_create_secs > 0) &&
      req.table_type() != TableType::TRANSACTION_STATUS_TABLE_TYPE) {
    LOG(INFO) << "Simulating slow table creation";
    SleepFor(MonoDelta::FromSeconds(FLAGS_TEST_simulate_slow_table_create_secs));
  }

  // NOTE: the table and tablets are already locked for write at this point,
  // since the CreateTableInfo/CreateTabletInfo functions leave them in that state.
  // They will get committed at the end of this function.
  // Sanity check: the tables and tablets should all be in "preparing" state.
  CHECK_EQ(SysTablesEntryPB::PREPARING, table->metadata().dirty().pb.state());
  if (FLAGS_TEST_create_table_in_running_state) {
    table->mutable_metadata()->mutable_dirty()->pb.set_state(SysTablesEntryPB::RUNNING);
  }
  TRACE("Inserted new table and tablet info into CatalogManager maps");
  VLOG_WITH_PREFIX(1) << "Inserted new table and tablet info into CatalogManager maps";

  // Clone will create its own tablets as part of repartitioning.
  if (!joining_colocation_group && !req.is_clone()) {
    for (const auto& tablet : tablets) {
      // If new tablets are created, they will be in PREPARING state.
      CHECK_EQ(SysTabletsEntryPB::PREPARING, tablet->metadata().dirty().pb.state());
    }
  }

  const TabletInfos no_tablets;
  const TabletInfos& created_tablets = joining_colocation_group ? no_tablets : tablets;

  s = PersistNewTable(
      req, table, created_tablets, indexed_table, &index_info, index_backfill_enabled, is_pg_table,
      epoch, resp);
  if (PREDICT_FALSE(!s.ok())) {
    return AbortTableCreation(table.get(), created_tablets, s, resp, &indexed_table);
  }

  // Commit the in-memory state of the table and the indexed table in descending table id order.
  TRACE("Committing in-memory state");
  const bool commit_indexed_table_first = IsIndex(req) && indexed_table->id() > table->id();
  if (commit_indexed_table_first) {
    indexed_table.lock.Commit();
  }
  table->mutable_metadata()->CommitMutation();
  if (IsIndex(req) && !commit_indexed_table_first) {
    indexed_table.lock.Commit();
  }

  for (const auto& tablet : tablets) {
    // Add the table id to the in-memory vector of table ids on TabletInfo.
    if (joining_colocation_group) {
      tablet->AddTableId(table->id());
    } else {
      tablet->mutable_metadata()->CommitMutation();
    }
  }

  // The table is persisted and committed, so a failure from here on is not rolled back. A failed
  // alter of the indexed table is returned at the end, so DDL verification is still scheduled.
  Status post_persist_status;
  if (IsIndex(req)) {
    // if test flag to abort create table is set and this is to create
    // test table, fake abort the table creation.
    // case 2: fakes the case where the creation failed after the index and the indexed table were
    // persisted and committed in memory.
    post_persist_status = TEST_MaybeFakeAbortTableCreation(2, req.name());
    if (post_persist_status.ok()) {
      post_persist_status = SendAlterTableRequest(indexed_table.info, epoch);
      if (!post_persist_status.ok()) {
        post_persist_status = post_persist_status.CloneAndPrepend(
            "An error occurred while sending alter table request");
      }
    }
    WARN_NOT_OK(post_persist_status, Format("Failed to complete creation of $0", req.name()));
  }

  if (FLAGS_enable_pg_cron && IsPgCronJobTable(req)) {
    RETURN_NOT_OK(CreatePgCronService(epoch));
  }

  if (joining_colocation_group) {
    ScheduleAddTableToTablet(table, tablets, epoch);
    if (FLAGS_TEST_duplicate_addtabletotablet_request) {
      auto duplicate_counter = std::make_shared<std::atomic<size_t>>(tablets.size());
      for (auto& tablet : tablets) {
        auto duplicate_call = std::make_shared<AsyncAddTableToTablet>(
            master_, AsyncTaskPool(), tablet, table, epoch, duplicate_counter);
        table->AddTask(duplicate_call);
        WARN_NOT_OK(
            ScheduleTask(duplicate_call), "Failed to send duplicate AddTableToTablet request");
      }
    }
  }

  if (req.has_creator_role_name()) {
    const NamespaceName& keyspace_name = req.namespace_().name();
    const TableName& table_name = req.name();
    RETURN_NOT_OK(permissions_manager_->GrantPermissions(
        req.creator_role_name(),
        get_canonical_table(keyspace_name, table_name),
        table_name,
        keyspace_name,
        all_permissions_for_resource(ResourceType::TABLE),
        ResourceType::TABLE,
        resp));
  }

  // Verify Transaction gets committed, which occurs after table create finishes.
  if (req.has_transaction()) {
    if (schedule_ysql_txn_verifier) {
      RETURN_NOT_OK(ScheduleYsqlTxnVerification(table, txn, epoch));
    } else if (PREDICT_TRUE(FLAGS_enable_transactional_ddl_gc)) {
      LOG(INFO) << "Enqueuing table for Transaction Verification: " << req.name();
      ScheduleVerifyTablePgLayer(txn, table, epoch);
    }
  }

  LOG(INFO) << Format("Successfully created $0 $1 in $2 per request from $3",
                      PROTO_PTR_IS_TABLE(orig_req) ? "table" : "index",
                      table->ToString(),
                      ns->ToString(),
                      RequestorString(rpc));
  // Kick the background task to start asynchronously creating tablets and assigning tablet leaders.
  // If the table is joining an existing colocated group there's no work to do.
  if (!joining_colocation_group) {
    background_tasks_->Wake();
  }

  // Add the new table's entry to the in-memory structure cdc_stream_map_.
  // This will be used by the background task to determine if the table needs to associated to an
  // active CDCSDK stream. We do not consider the dummy parent table created for tablegroups.
  if (!colocated || joining_colocation_group) {
    WARN_NOT_OK(
        AddNewTableToCDCDKStreamsMetadata(table->id(), ns->id()),
        "Could not add table: " + table->id() + ", details to required CDCSDK streams");
  }

  if (FLAGS_master_enable_metrics_snapshotter &&
      !(req.table_type() == TableType::YQL_TABLE_TYPE &&
        namespace_id == kSystemNamespaceId &&
        req.name() == kMetricsSnapshotsTableName)) {
    Status s = CreateMetricsSnapshotsTableIfNeeded(epoch, rpc);
    if (!s.ok()) {
      return s.CloneAndPrepend("Error while creating metrics snapshots table");
    }
  }

  // Increment transaction status version if needed.
  if (is_transaction_status_table) {
    RETURN_NOT_OK(IncrementTransactionTablesVersion());
  }

  DVLOG(3) << __PRETTY_FUNCTION__ << " Done.";

  if (FLAGS_TEST_fail_table_creation_at_preparing_state) {
    return STATUS(IllegalState, "Failing table creation at PREPARING state");
  }

  return CheckIfNoLongerLeaderAndSetupError(post_persist_status, resp);
}

Status CatalogManager::CreateTableIfNotFound(
    const std::string& namespace_name, const std::string& table_name,
    std::function<Result<CreateTableRequestPB>()> generate_request, const LeaderEpoch& epoch) {
  // If table exists do nothing, otherwise create it.
  if (VERIFY_RESULT(TableExists(namespace_name, table_name))) {
    return Status::OK();
  }

  auto req = VERIFY_RESULT(generate_request());
  DCHECK_EQ(req.namespace_().name(), namespace_name);
  DCHECK_EQ(req.name(), table_name);

  CreateTableResponsePB resp;
  Status s = CreateTable(&req, &resp, /* RpcContext */ nullptr, epoch);
  // We do not lock here so it is technically possible that the table was already created.
  // If so, there is nothing to do so we just ignore the "AlreadyPresent" error.
  if (s.ok() && resp.has_error()) {
    s = StatusFromPB(resp.error().status());
  }
  if (!s.ok() && !s.IsAlreadyPresent()) {
    return s;
  }
  return Status::OK();
}

void CatalogManager::ScheduleVerifyTablePgLayer(
    TransactionMetadata txn, const TableInfoPtr& table, const LeaderEpoch& epoch) {
  auto when_done = [this, table, epoch](Result<std::optional<bool>> exists) {
    WARN_NOT_OK(VerifyTablePgLayer(table, exists, epoch), "Failed to verify table");
  };
  TableSchemaVerificationTask::CreateAndStartTask(
      *this, table, txn, std::move(when_done), sys_catalog_, master_->client_future(),
      *master_->messenger(), epoch, /*ddl_atomicity_enabled=*/false);
}

Status CatalogManager::VerifyTablePgLayer(
    scoped_refptr<TableInfo> table, Result<std::optional<bool>> exists, const LeaderEpoch& epoch) {
  if (!exists.ok()) {
    return exists.status();
  }
  auto opt_exists = exists.get();
  SCHECK(opt_exists.has_value(), IllegalState,
         Format("Unexpected opt_exists for $0", table->ToString()));
  // Upon Transaction completion, check pg system table using OID to ensure SUCCESS.
  auto l = table->LockForWrite();
  auto* mutable_table_info = table->mutable_metadata()->mutable_dirty();
  auto& metadata = mutable_table_info->pb;

  SCHECK(
      mutable_table_info->is_running(), Aborted,
      Format(
          "Unexpected table state ($0), abandoning transaction GC work for $1",
          SysTablesEntryPB_State_Name(metadata.state()), table->ToString()));

  if (*opt_exists) {
    // Remove the transaction from the entry since we're done processing it.
    metadata.clear_transaction();
    RETURN_NOT_OK(sys_catalog_->Upsert(epoch, table));
    LOG_WITH_PREFIX(INFO) << "Table transaction succeeded: " << table->ToString();

    // Commit the in-memory state.
    l.Commit();
  } else {
    LOG(INFO) << "Table transaction failed, deleting: " << table->ToString();
    // Async enqueue delete.
    DeleteTableRequestPB del_tbl_req;
    del_tbl_req.mutable_table()->set_table_name(table->name());
    del_tbl_req.mutable_table()->set_table_id(table->id());
    del_tbl_req.set_is_index_table(table->is_index());

    RETURN_NOT_OK(background_tasks_thread_pool_->SubmitFunc( [this, del_tbl_req, epoch]() {
      DeleteTableResponsePB del_tbl_resp;
      WARN_NOT_OK(DeleteTable(&del_tbl_req, &del_tbl_resp, nullptr, epoch),
          "Failed to Delete Table with failed transaction");
    }));
  }
  return Status::OK();
}

Result<TabletInfos> CatalogManager::CreateTabletsFromTable(const vector<Partition>& partitions,
                                                           const TableInfoPtr& table,
                                                           SysTabletsEntryPB::State state) {
  TabletInfos tablets;
  std::vector<std::pair<TabletId, const Partition*>> tablet_id_and_partition;
  tablet_id_and_partition.reserve(partitions.size());
  for (const Partition& partition : partitions) {
    tablet_id_and_partition.emplace_back(GenerateIdUnlocked(SysRowEntryType::TABLET), &partition);
  }
  // Order tablets by id to guarantee same lock order in all scenarios.
  std::ranges::sort(tablet_id_and_partition);
  for (const auto& [tablet_id, partition] : tablet_id_and_partition) {
    PartitionPB partition_pb;
    partition->ToPB(&partition_pb);
    tablets.push_back(CreateTabletInfo(table.get(), partition_pb, state, tablet_id));
  }

  // Add the table/tablets to the in-memory map for the assignment.
  RETURN_NOT_OK(table->AddTablets(tablets));
  auto tablet_map_checkout = tablet_map_.CheckOut();
  for (const TabletInfoPtr& tablet : tablets) {
    InsertOrDie(tablet_map_checkout.get_ptr(), tablet->tablet_id(), tablet);
  }

  return tablets;
}

Status CatalogManager::CheckValidPlacementInfo(const PlacementInfoPB& placement_info,
                                               const TSDescriptorVector& ts_descs,
                                               ValidateReplicationInfoResponsePB* resp) {
  size_t num_live_tservers = ts_descs.size();
  size_t num_replicas = GetNumReplicasOrGlobalReplicationFactor(placement_info);
  Status s;
  string msg;

  // Verify that the number of replicas isn't larger than the required number of live tservers.
  // To ensure quorum, we need n/2 + 1 live tservers.
  size_t replica_quorum_needed = num_replicas / 2 + 1;
  if (FLAGS_catalog_manager_check_ts_count_for_create_table &&
      replica_quorum_needed > num_live_tservers) {
    msg = Format("Not enough live tablet servers to create table with replication factor $0. "
                 "Need at least $1 tablet servers whereas $2 are alive.",
                 num_replicas, replica_quorum_needed, num_live_tservers);
    LOG(WARNING) << msg
                 << " Placement info: " << placement_info.ShortDebugString()
                 << ", replication factor flag: " << FLAGS_replication_factor;
    s = STATUS(InvalidArgument, msg);
    return SetupError(resp->mutable_error(), MasterErrorPB::REPLICATION_FACTOR_TOO_HIGH, s);
  }

  // Verify that placement requests are reasonable.
  if (!placement_info.placement_blocks().empty()) {
    size_t minimum_sum = 0;
    for (const auto& pb : placement_info.placement_blocks()) {
      minimum_sum += pb.min_num_replicas();
      if (!pb.has_cloud_info()) {
        msg = Format("Got placement info without cloud info set: $0", pb.ShortDebugString());
        s = STATUS(InvalidArgument, msg);
        LOG(WARNING) << msg;
        return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
      }
    }
    // Total replicas requested should be at least the sum of minimums
    // requested in individual placement blocks.
    if (minimum_sum > num_replicas) {
      msg = Format("Sum of minimum replicas per placement ($0) is greater than num_replicas "
                   " ($1)", minimum_sum, num_replicas);
      s = STATUS(InvalidArgument, msg);
      LOG(WARNING) << msg;
      return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
    }

    // The sum of the effective per-block maximums must cover the total number of replicas,
    // otherwise no valid assignment of replicas to placement blocks exists.
    size_t maximum_sum = 0;
    for (const auto& pb : placement_info.placement_blocks()) {
      maximum_sum += GetEffectiveMaxNumReplicas(pb, narrow_cast<int32_t>(num_replicas));
    }
    if (maximum_sum < num_replicas) {
      msg = Format("Sum of maximum replicas per placement ($0) is less than num_replicas "
                   "($1)", maximum_sum, num_replicas);
      s = STATUS(InvalidArgument, msg);
      LOG(WARNING) << msg;
      return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
    }

    // Verify that there are enough TServers in the requested placements
    // to match the total required replication factor.
    auto allowed_ts = VERIFY_RESULT(FindTServersForPlacementInfo(placement_info, ts_descs));

    // Fail if we don't have enough tablet servers in the areas requested.
    // We need n/2 + 1 for quorum.
    if (allowed_ts.size() < replica_quorum_needed) {
      msg = Format("Not enough tablet servers in the requested placements. "
                    "Need at least $0, have $1",
                    replica_quorum_needed, allowed_ts.size());
      s = STATUS(InvalidArgument, msg);
      LOG(WARNING) << msg;
      return SetupError(resp->mutable_error(), MasterErrorPB::REPLICATION_FACTOR_TOO_HIGH, s);
    }

    // Try allocating tservers for the replicas and see if we can place a quorum
    // number of replicas.
    const size_t total_feasible_replicas =
        VERIFY_RESULT(CountPlaceableReplicas(placement_info, ts_descs));

    // If we place the replicas in accordance with above, we should be able to place
    // at least replica_quorum_needed otherwise we fail.
    if (total_feasible_replicas < replica_quorum_needed) {
      msg = Format("Not enough tablet servers in the requested placements. "
                    "Can only find $0 tablet servers for the replicas but need at least "
                    "$1.", total_feasible_replicas, replica_quorum_needed);
      s = STATUS(InvalidArgument, msg);
      LOG(WARNING) << msg;
      return SetupError(resp->mutable_error(), MasterErrorPB::REPLICATION_FACTOR_TOO_HIGH, s);
    }
  }

  return Status::OK();
}

// Without placement blocks every tserver can take a replica. With them, replica selection
// satisfies each block's minimum from the tservers in that block, then places the slack replicas
// on the tservers left in any block that stays within its effective maximum, so a tserver outside
// every block takes no replica. Blocks can overlap (a zone's block next to its region's; the
// tablespace parser rejects duplicates only). Each block is counted from all of its tservers,
// while selection gives a tserver to the first block that takes it, so the sum is capped at the
// distinct tservers in some block; with overlapping blocks it stays an upper bound, since the
// tservers an earlier block takes can leave a later one short.
Result<size_t> CatalogManager::CountPlaceableReplicas(
    const PlacementInfoPB& placement_info, const TSDescriptorVector& ts_descs) {
  if (placement_info.placement_blocks().empty()) {
    return ts_descs.size();
  }
  const size_t num_replicas = GetNumReplicasOrGlobalReplicationFactor(placement_info);
  size_t minimum_sum = 0;
  for (const auto& pb : placement_info.placement_blocks()) {
    minimum_sum += pb.min_num_replicas();
  }
  // CheckValidPlacementInfo rejects minimums above num_replicas; there is no slack then.
  const size_t total_extra_replicas = num_replicas > minimum_sum ? num_replicas - minimum_sum : 0;
  size_t total_feasible_replicas = 0;
  size_t total_extra_servers = 0;
  for (const auto& pb : placement_info.placement_blocks()) {
    const auto allowed_ts = VERIFY_RESULT(FindTServersForPlacementBlock(pb, ts_descs));
    const size_t allowed_ts_size = allowed_ts.size();
    const size_t min_num_replicas = pb.min_num_replicas();
    const size_t max_num_replicas =
        GetEffectiveMaxNumReplicas(pb, narrow_cast<int32_t>(num_replicas));
    // For every placement block, we can only satisfy upto the number of
    // tservers present in that particular placement block.
    total_feasible_replicas += min(allowed_ts_size, min_num_replicas);
    // Extra tablet servers beyond min_num_replicas will be used to place
    // the extra replicas over and above the minimums.
    const size_t max_feasible_replicas = min(allowed_ts_size, max_num_replicas);
    if (max_feasible_replicas > min_num_replicas) {
      total_extra_servers += max_feasible_replicas - min_num_replicas;
    }
  }
  // The total number of extra replicas that we can put cannot be more than
  // the total tablet servers that are extra.
  const size_t total_placeable_replicas =
      total_feasible_replicas + min(total_extra_replicas, total_extra_servers);
  const auto in_some_block = VERIFY_RESULT(FindTServersForPlacementInfo(placement_info, ts_descs));
  return min(total_placeable_replicas, in_some_block.size());
}

Status CatalogManager::CreateTableInMemory(const CreateTableRequestPB& req,
                                           const Schema& schema,
                                           const PartitionSchema& partition_schema,
                                           const NamespaceId& namespace_id,
                                           const NamespaceName& namespace_name,
                                           const std::vector<Partition>& partitions,
                                           bool colocated,
                                           IsSystemObject system_table,
                                           IndexInfoPB* index_info,
                                           TabletInfos* tablets,
                                           CreateTableResponsePB* resp,
                                           TableInfoPtr* table,
                                           TableInfoWithWriteLock* indexed_table) {
  // Add the new table in "preparing" state.
  *table = CreateTableInfo(
      req, schema, partition_schema, namespace_id, namespace_name, colocated, index_info,
      indexed_table);
  const TableId& table_id = (*table)->id();

  VLOG_WITH_PREFIX_AND_FUNC(2)
      << "Table: " << (**table).ToString() << ", create_tablets: " << (tablets ? "YES" : "NO");

  auto table_map_checkout = tables_.CheckOut();
  table_map_checkout->AddOrReplace(*table);
  // Do not add Postgres tables to the name map as the table name is not unique in a namespace.
  if (req.table_type() != PGSQL_TABLE_TYPE) {
    table_names_map_[{namespace_id, req.name()}] = *table;
  }

  if (req.table_type() == TRANSACTION_STATUS_TABLE_TYPE) {
    transaction_table_ids_set_.insert(table_id);
  }

  if (system_table) {
    (*table)->set_is_system();
  }

  if (tablets) {
    if (req.is_clone()) {
      // If this is a cloned table, the tablets will be created by the source tablets when
      // they apply the clone op.
      *tablets = VERIFY_RESULT(
          CreateTabletsFromTable(partitions, *table, SysTabletsEntryPB::CREATING));
      for (auto& tablet : *tablets) {
        tablet->mutable_metadata()->mutable_dirty()->pb.set_created_by_clone(true);
      }
    } else {
      *tablets = VERIFY_RESULT(
          CreateTabletsFromTable(partitions, *table, SysTabletsEntryPB::PREPARING));
    }
  }

  if (resp != nullptr) {
    resp->set_table_id(table_id);
  }

  HandleNewTableId(table_id);

  return Status::OK();
}

Result<bool> CatalogManager::TableExists(
    const std::string& namespace_name, const std::string& table_name) const {
  TableIdentifierPB table_id_pb;
  table_id_pb.set_table_name(table_name);
  table_id_pb.mutable_namespace_()->set_name(namespace_name);
  return DoesTableExist(FindTable(table_id_pb));
}

Status CatalogManager::CreateTransactionStatusTable(
    const CreateTransactionStatusTableRequestPB* req, CreateTransactionStatusTableResponsePB* resp,
    rpc::RpcContext *rpc, const LeaderEpoch& epoch) {
  const string& table_name = req->table_name();
  Status s = CreateTransactionStatusTableInternal(
      rpc, table_name, /*tablespace_id=*/nullptr, epoch,
      req->has_replication_info() ? &req->replication_info() : nullptr);
  if (s.IsAlreadyPresent()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_ALREADY_PRESENT, s);
  }
  if (!s.ok()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::INTERNAL_ERROR, s);
  }
  return Status::OK();
}

Status CatalogManager::CreateTransactionStatusTableInternal(
    rpc::RpcContext *rpc, const string& table_name, const TablespaceId* tablespace_id,
    const LeaderEpoch& epoch,
    const ReplicationInfoPB* replication_info) {
  if (VERIFY_RESULT(TableExists(kSystemNamespaceName, table_name))) {
    return STATUS_FORMAT(AlreadyPresent, "Table already exists: $0", table_name);
  }

  LOG(INFO) << "Creating transaction status table: " << table_name;
  // Set up a CreateTable request internally.
  CreateTableRequestPB req;
  CreateTableResponsePB resp;
  req.set_name(table_name);
  req.mutable_namespace_()->set_name(kSystemNamespaceName);
  req.set_table_type(TableType::TRANSACTION_STATUS_TABLE_TYPE);
  if (tablespace_id) {
    req.set_tablespace_id(*tablespace_id);
  }
  if (replication_info) {
    *req.mutable_replication_info() = *replication_info;
  }

  // Explicitly set the number tablets if the corresponding flag is set, otherwise CreateTable
  // will use the same defaults as for regular tables.
  int num_tablets;
  if (FLAGS_transaction_table_num_tablets > 0) {
    num_tablets = FLAGS_transaction_table_num_tablets;
  } else {
    // When the local transaction status table is created, the number
    // of tablets should be set based on the number of live tservers
    // that match the placement info.
    if (req.has_tablespace_id() || req.has_replication_info()) {
      const ReplicationInfoPB& table_replication_info =
          VERIFY_RESULT(GetTableReplicationInfo(req.replication_info(), req.tablespace_id()));
      auto live_tservers = VERIFY_RESULT(FindTServersForPlacementInfo(
          table_replication_info.live_replicas(), GetAllLiveNotBlacklistedTServers()));
      num_tablets = narrow_cast<int>(
          live_tservers.size() * FLAGS_transaction_table_num_tablets_per_tserver);
    } else {
      auto placement_uuid =
          ClusterConfig()->LockForRead()->pb.replication_info().live_replicas().placement_uuid();
      num_tablets = narrow_cast<int>(
          GetNumLiveTServersForPlacement(placement_uuid) *
          FLAGS_transaction_table_num_tablets_per_tserver);
    }
  }

  req.mutable_schema()->mutable_table_properties()->set_num_tablets(num_tablets);

  ColumnSchema hash(kRedisKeyColumnName, DataType::BINARY, ColumnKind::HASH);
  ColumnSchemaToPB(hash, req.mutable_schema()->mutable_columns()->Add());

  Status s = CreateTable(&req, &resp, rpc, epoch);
  // We do not lock here so it is technically possible that the table was already created.
  // If so, there is nothing to do so we just ignore the "AlreadyPresent" error.
  if (!s.ok() && !s.IsAlreadyPresent()) {
    return s;
  }

  return Status::OK();
}

Status CatalogManager::AddTransactionStatusTablet(
    const AddTransactionStatusTabletRequestPB* req, AddTransactionStatusTabletResponsePB* resp,
    rpc::RpcContext *rpc, const LeaderEpoch& epoch) {
  TableInfoPtr table;
  TabletInfoPtr old_tablet;
  TabletInfoPtr new_tablet;
  Partition left_partition;
  TableInfo::WriteLock write_lock;
  {
    LockGuard lock(mutex_);
    table = VERIFY_RESULT(FindTableByIdUnlocked(req->table_id()));
    // todo(GH29185): acquires COW write lock while holding mutex_ exclusively.
    write_lock = table->LockForWrite();

    auto schema = VERIFY_RESULT(table->GetSchema());

    auto split = VERIFY_RESULT(table->FindSplittableHashPartitionForStatusTable());
    old_tablet = std::move(split.tablet);
    left_partition = std::move(split.left);

    Partition old_partition;
    Partition::FromPB(old_tablet->LockForRead()->pb.partition(), &old_partition);

    auto tablets =
        VERIFY_RESULT(CreateTabletsFromTable({split.right}, table));
    SCHECK_EQ(1, tablets.size(), IllegalState, "Mismatch in number of tablets created");

    new_tablet = std::move(tablets[0]);
    SCHECK_EQ(SysTabletsEntryPB::PREPARING, new_tablet->metadata().dirty().pb.state(),
              IllegalState, "New tablet not in PREPARING state");
  }

  auto old_tablet_lock = VERIFY_RESULT(
      table->AddStatusTabletViaSplitPartition(old_tablet, left_partition, new_tablet));
  RETURN_NOT_OK(sys_catalog_->Upsert(epoch, table, new_tablet, old_tablet));
  // Release tablet locks before table lock otherwise we may deadlock with heartbeats.
  // Note that in-mem datastructures have already been updated by this point.
  old_tablet_lock.Commit();
  new_tablet->mutable_metadata()->CommitMutation();
  write_lock.Commit();
  TRACE("Wrote table to system table");

  DVLOG(3) << __PRETTY_FUNCTION__ << " Done.";
  return Status::OK();
}

bool CatalogManager::DoesTransactionTableExistForTablespace(const TablespaceId& tablespace_id) {
  SharedLock lock(mutex_);
  for (const auto& table_id : transaction_table_ids_set_) {
    auto table = tables_->FindTableOrNull(table_id);
    if (table == nullptr) {
      LOG(DFATAL) << "Table uuid " << table_id
                  << " in transaction_table_ids_set_ but not in table_ids_map_";
      continue;
    }
    auto this_tablespace_id = GetTransactionStatusTableTablespace(table);
    if (this_tablespace_id && *this_tablespace_id == tablespace_id) {
      return true;
    }
  }
  return false;
}

Status CatalogManager::CreateLocalTransactionStatusTableIfNeeded(
    rpc::RpcContext *rpc, const TablespaceId& tablespace_id, const LeaderEpoch& epoch) {
  std::lock_guard lock(tablespace_transaction_table_creation_mutex_);

  if (DoesTransactionTableExistForTablespace(tablespace_id)) {
    VLOG(1) << "Transaction status table already exists, not creating.";
    return Status::OK();
  }

  std::string table_name;
  if (FLAGS_TEST_name_transaction_tables_with_tablespace_id) {
    uint32_t tablespace_oid = VERIFY_RESULT(GetPgsqlTablespaceOid(tablespace_id));
    table_name = kTransactionTablePrefix + std::to_string(tablespace_oid);
  } else {
    std::string uuid;
    RETURN_NOT_OK(yb::Uuid::Generate().ToString(&uuid));
    table_name = kTransactionTablePrefix + uuid;
  }

  return CreateTransactionStatusTableInternal(
      rpc, table_name, &tablespace_id, epoch, /*replication_info=*/nullptr);
}

Status CatalogManager::CreateGlobalTransactionStatusTableIfNeededForNewTable(
  const CreateTableRequestPB& req, rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  const bool is_pg_catalog_table =
      req.table_type() == PGSQL_TABLE_TYPE && req.is_pg_catalog_table();
  const bool is_transactional = req.schema().table_properties().is_transactional();
  // If this is a transactional table, we need to create the transaction status table (if it does
  // not exist already).
  if (is_transactional && (!is_pg_catalog_table || !FLAGS_create_initial_sys_catalog_snapshot)) {
    RETURN_NOT_OK_PREPEND(CreateGlobalTransactionStatusTableIfNotPresent(rpc, epoch),
        "Error while creating transaction status table");
  } else {
    VLOG(1) << "Not attempting to create a transaction status table:\n"
            << YB_EXPR_TO_STREAM_ONE_PER_LINE(
                kTwoSpaceIndent,
                is_transactional,
                is_pg_catalog_table,
                FLAGS_create_initial_sys_catalog_snapshot);
  }
  return Status::OK();
}

Status CatalogManager::CreateGlobalTransactionStatusTableIfNotPresent(
    rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  Status s = CreateTransactionStatusTableInternal(
      rpc, kGlobalTransactionsTableName, /*tablespace_id=*/nullptr, epoch,
      /*replication_info=*/nullptr);
  if (s.IsAlreadyPresent()) {
    VLOG(1) << "Transaction status table already exists, not creating.";
    return Status::OK();
  }
  return s;
}

Result<TableInfoPtr> CatalogManager::GetGlobalTransactionStatusTable() {
  TableIdentifierPB global_txn_table_identifier;
  global_txn_table_identifier.set_table_name(kGlobalTransactionsTableName);
  global_txn_table_identifier.mutable_namespace_()->set_name(kSystemNamespaceName);
  return FindTable(global_txn_table_identifier);
}

bool CatalogManager::CheckTransactionStatusTabletUsable(const TabletInfoPtr& tablet) {
  TabletLocationsPB locs_pb;
  if (auto status = BuildLocationsForTablet(tablet, &locs_pb); status.ok()) {
    // Only use running tablets.
    return true;
  } else {
    LOG(WARNING) << "Transaction status tablet " << tablet->tablet_id() << " not currently usable: "
                 << status;
    return false;
  }
}

Status CatalogManager::GetGlobalTransactionStatusTablets(
    GetTransactionStatusTabletsResponsePB* resp) {
  auto global_txn_table = VERIFY_RESULT(GetGlobalTransactionStatusTable());

  auto l = global_txn_table->LockForRead();
  RETURN_NOT_OK(CatalogManagerUtil::CheckIfTableDeletedOrNotVisibleToClient(l, resp));

  for (const auto& tablet : VERIFY_RESULT(global_txn_table->GetTablets())) {
    if (CheckTransactionStatusTabletUsable(tablet)) {
      resp->add_global_tablet_id(tablet->tablet_id());
    }
  }

  return Status::OK();
}

struct CatalogManager::PlacementLocalTransactionStatusTables {
  struct TableInfo {
    TableInfoPtr table;
    bool is_region_local;
  };
  struct TablespaceInfo {
    TablespaceInfo() = default;
    explicit TablespaceInfo(const PlacementInfoPB& placement_info_)
        : placement_info(placement_info_) {}
    const PlacementInfoPB placement_info;
    std::vector<TableInfo> tables;
  };
  std::unordered_map<PgOid, TablespaceInfo> tablespaces;
};

Result<CatalogManager::PlacementLocalTransactionStatusTables>
CatalogManager::GetPlacementLocalTransactionStatusTables(const CloudInfoPB& placement) {
  PlacementLocalTransactionStatusTables result;
  auto tablespace_manager = GetTablespaceManager();

  SharedLock lock(mutex_);
  for (const auto& table_id : transaction_table_ids_set_) {
    auto table = tables_->FindTableOrNull(table_id);
    if (table == nullptr) {
      LOG(DFATAL) << "Table uuid " << table_id
                  << " in transaction_table_ids_set_ but not in table_ids_map_";
      continue;
    }
    // system.transaction is filtered out because it cannot have a placement set.
    auto lock = table->LockForRead();
    const auto& cloud_info = lock->pb.replication_info();

    const PlacementInfoPB* txn_table_placement;
    std::vector<PlacementLocalTransactionStatusTables::TableInfo>* out_tables;
    if (IsReplicationInfoSet(cloud_info)) {
      txn_table_placement = &cloud_info.live_replicas();
      out_tables = &result.tablespaces[kInvalidOid].tables;
    } else {
      auto tablespace_id = GetTransactionStatusTableTablespace(table);
      if (!tablespace_id) {
        continue;
      }
      auto tablespace_oid = VERIFY_RESULT(GetPgsqlTablespaceOid(*tablespace_id));
      auto itr = result.tablespaces.find(tablespace_oid);
      if (itr == result.tablespaces.end()) {
        const auto replication_info =
            tablespace_manager->GetTablespaceReplicationInfo(*tablespace_id);
        // !replication_info.ok() is the case where tablespace is not known to tablespace manager.
        // This can happen if this is called before the first scrape of pg_class.
        if (!replication_info.ok() || !*replication_info ||
            !IsReplicationInfoSet(**replication_info)) {
          continue;
        }
        itr = result.tablespaces.try_emplace(
            tablespace_oid, (*replication_info)->live_replicas()).first;
      }
      txn_table_placement = &itr->second.placement_info;
      out_tables = &itr->second.tables;
    }

    if ((FLAGS_TEST_consider_all_local_transaction_tables_local &&
         !txn_table_placement->placement_blocks().empty()) ||
        PlacementInfoContainsCloudInfo(*txn_table_placement, placement)) {
      bool is_region_local = !PlacementInfoSpansMultipleRegions(*txn_table_placement);
      out_tables->push_back({table, is_region_local});
    }
  }

  return result;
}

Status CatalogManager::GetPlacementLocalTransactionStatusTablets(
    const PlacementLocalTransactionStatusTables& local_tables,
    GetTransactionStatusTabletsResponsePB* resp) {
  if (local_tables.tablespaces.empty()) {
    return Status::OK();
  }
  SharedLock lock(mutex_);
  const bool add_tablespace_tablets = FLAGS_enable_tablespace_based_transaction_placement;
  for (const auto& [tablespace_oid, tablespace_info] : local_tables.tablespaces) {
    if (tablespace_info.tables.empty()) {
      continue;
    }
    auto* tablespace_out = add_tablespace_tablets && tablespace_oid != kInvalidOid
        ? resp->add_placement_local_tablespace() : nullptr;
    if (tablespace_out) {
      tablespace_out->set_tablespace_oid(tablespace_oid);
      tablespace_out->mutable_placement()->CopyFrom(tablespace_info.placement_info);
    }
    for (const auto& table_info : tablespace_info.tables) {
      auto lock = table_info.table->LockForRead();
      if (!tablespace_out && !table_info.is_region_local) {
        continue;
      }
      auto tablets = VERIFY_RESULT(table_info.table->GetTablets());
      // Single pass: the usability predicate may change concurrently, so a multi-pass range
      // (size then copy) could overflow the allocated buffer.
      std::vector<TabletId> tablet_ids;
      for (const auto& tablet : tablets) {
        if (CheckTransactionStatusTabletUsable(tablet)) {
          tablet_ids.push_back(tablet->tablet_id());
        }
      }
      if (table_info.is_region_local) {
        resp->mutable_region_local_tablet_id()->Add(tablet_ids.begin(), tablet_ids.end());
      }
      if (tablespace_out) {
        tablespace_out->mutable_tablet_id()->Add(tablet_ids.begin(), tablet_ids.end());
      }
    }
  }
  return Status::OK();
}

Status CatalogManager::GetTransactionStatusTablets(
    const GetTransactionStatusTabletsRequestPB* req,
    GetTransactionStatusTabletsResponsePB* resp,
    rpc::RpcContext *rpc) {
  for (;;) {
    SCOPED_LEADER_SHARED_LOCK(lock, this);
    auto global_txn_table = VERIFY_RESULT(GetGlobalTransactionStatusTable());
    if (!VERIFY_RESULT(IsCreateTableDone(global_txn_table))) {
      lock.Unlock();
      RETURN_NOT_OK(WaitForCreateTableToFinish(global_txn_table->id(), rpc->GetClientDeadline()));
      continue;
    }

    PlacementLocalTransactionStatusTables local_tables;
    if (req->has_placement()) {
      local_tables = VERIFY_RESULT(GetPlacementLocalTransactionStatusTables(req->placement()));
      bool need_restart = false;
      for (const auto& [_, info] : local_tables.tablespaces) {
        for (const auto& table_info : info.tables) {
          if (!VERIFY_RESULT(IsCreateTableDone(table_info.table))) {
            if (!need_restart) {
              need_restart = true;
              lock.Unlock();
            }
            RETURN_NOT_OK(WaitForCreateTableToFinish(
                table_info.table->id(), rpc->GetClientDeadline()));
          }
        }
      }
      if (need_restart) {
        continue;
      }
    }

    RETURN_NOT_OK(GetGlobalTransactionStatusTablets(resp));
    RETURN_NOT_OK(GetPlacementLocalTransactionStatusTablets(local_tables, resp));

    return Status::OK();
  }
}

Status CatalogManager::CreateMetricsSnapshotsTableIfNeeded(
    const LeaderEpoch& epoch, rpc::RpcContext* rpc) {
  if (VERIFY_RESULT(TableExists(kSystemNamespaceName, kMetricsSnapshotsTableName))) {
    return Status::OK();
  }

  // Set up a CreateTable request internally.
  CreateTableRequestPB req;
  CreateTableResponsePB resp;
  req.set_name(kMetricsSnapshotsTableName);
  req.mutable_namespace_()->set_name(kSystemNamespaceName);
  req.set_table_type(TableType::YQL_TABLE_TYPE);

  // Explicitly set the number tablets if the corresponding flag is set, otherwise CreateTable
  // will use the same defaults as for regular tables.
  if (FLAGS_metrics_snapshots_table_num_tablets > 0) {
    req.mutable_schema()->mutable_table_properties()->set_num_tablets(
        FLAGS_metrics_snapshots_table_num_tablets);
  }

  // Schema description: "node" refers to tserver uuid. "entity_type" can be either
  // "tserver" or "table". "entity_id" is uuid of corresponding tserver or table.
  // "metric" is the name of the metric and "value" is its val. "ts" is time at
  // which the snapshot was recorded. "details" is a json column for future extensibility.

  YBSchemaBuilder schema_builder;
  schema_builder.AddColumn("node")->Type(DataType::STRING)->HashPrimaryKey();
  schema_builder.AddColumn("entity_type")->Type(DataType::STRING)->PrimaryKey();
  schema_builder.AddColumn("entity_id")->Type(DataType::STRING)->PrimaryKey();
  schema_builder.AddColumn("metric")->Type(DataType::STRING)->PrimaryKey();
  schema_builder.AddColumn("ts")->Type(DataType::TIMESTAMP)->PrimaryKey(SortingType::kDescending);
  schema_builder.AddColumn("value")->Type(DataType::INT64);
  schema_builder.AddColumn("details")->Type(DataType::JSONB);

  YBSchema ybschema;
  RETURN_NOT_OK(schema_builder.Build(&ybschema));

  auto schema = yb::client::internal::GetSchema(ybschema);
  SchemaToPB(schema, req.mutable_schema());

  Status s = CreateTable(&req, &resp, rpc, epoch);
  // We do not lock here so it is technically possible that the table was already created.
  // If so, there is nothing to do so we just ignore the "AlreadyPresent" error.
  if (s.IsAlreadyPresent()) {
    return Status::OK();
  }
  return s;
}

Status CatalogManager::CreateStatefulService(
    const StatefulServiceKind& service_kind, const client::YBSchema& yb_schema,
    const LeaderEpoch& epoch) {
  const string table_name = GetStatefulServiceTableName(service_kind);
  // If the service table exists do nothing, otherwise create it.
  if (VERIFY_RESULT(TableExists(kSystemNamespaceName, table_name))) {
    return STATUS_FORMAT(AlreadyPresent, "Table $0 already created", table_name);
  }

  LOG(INFO) << "Creating stateful service table " << table_name << " for service "
            << StatefulServiceKind_Name(service_kind);

  // Set up a CreateTable request internally.
  CreateTableRequestPB req;
  CreateTableResponsePB resp;
  req.set_name(table_name);
  req.mutable_namespace_()->set_name(kSystemNamespaceName);
  req.set_table_type(TableType::YQL_TABLE_TYPE);
  req.set_num_tablets(1);
  req.add_hosted_stateful_services(service_kind);

  auto schema = yb::client::internal::GetSchema(yb_schema);

  SchemaToPB(schema, req.mutable_schema());

  req.mutable_schema()->mutable_table_properties()->set_num_tablets(1);

  Status s = CreateTable(&req, &resp, /* RpcContext */ nullptr, epoch);
  return s;
}

Status CatalogManager::CreateTestEchoService(const LeaderEpoch& epoch) {
  static bool service_created = false;
  if (service_created) {
    return Status::OK();
  }

  client::YBSchemaBuilder schema_builder;
  schema_builder.AddColumn(kTestEchoTimestamp)->HashPrimaryKey()->Type(DataType::TIMESTAMP);
  schema_builder.AddColumn(kTestEchoNodeId)->Type(DataType::STRING);
  schema_builder.AddColumn(kTestEchoMessage)->Type(DataType::STRING);

  client::YBSchema yb_schema;
  CHECK_OK(schema_builder.Build(&yb_schema));

  auto s = CreateStatefulService(StatefulServiceKind::TEST_ECHO, yb_schema, epoch);
  // It is possible that the table was already created. If so, there is nothing to do so we just
  // ignore the "AlreadyPresent" error.
  if (!s.ok() && !s.IsAlreadyPresent()) {
    return s;
  }

  service_created = true;
  return Status::OK();
}

Status CatalogManager::CreatePgCronService(const LeaderEpoch& epoch) {
  if (pg_cron_service_created_) {
    return Status::OK();
  }

  // Use a generic schema that can be extended later on.
  client::YBSchemaBuilder schema_builder;
  schema_builder.AddColumn("id")->HashPrimaryKey()->Type(DataType::INT64);
  schema_builder.AddColumn("data")->Type(DataType::JSONB);

  client::YBSchema yb_schema;
  CHECK_OK(schema_builder.Build(&yb_schema));

  auto s = CreateStatefulService(StatefulServiceKind::PG_CRON_LEADER, yb_schema, epoch);
  // It is possible that the table was already created. If so, there is nothing to do so we just
  // ignore the "AlreadyPresent" error.
  if (!s.ok() && !s.IsAlreadyPresent()) {
    return s;
  }

  pg_cron_service_created_ = true;
  return Status::OK();
}

namespace {

TableIdentifierPB GetTransactionStatusTableId() {
  TableIdentifierPB table_id;

  table_id.set_table_name(kGlobalTransactionsTableName);
  table_id.mutable_namespace_()->set_name(kSystemNamespaceName);
  return table_id;
}

TableIdentifierPB GetMetricsSnapshotsTableId() {
  TableIdentifierPB table_id;

  table_id.set_table_name(kMetricsSnapshotsTableName);
  table_id.mutable_namespace_()->set_name(kSystemNamespaceName);
  table_id.mutable_namespace_()->set_database_type(YQLDatabase::YQL_DATABASE_CQL);
  return table_id;
}

}  // namespace

Result<IsOperationDoneResult> CatalogManager::IsCreateTableDone(const TableInfoPtr& table) {
  bool is_transactional;
  TableId indexed_table_id;
  {
    TRACE("Locking table");
    auto l = table->LockForRead();
    RETURN_NOT_OK(CatalogManagerUtil::CheckIfTableDeletedOrNotVisibleToClient(l));
    const auto& pb = l->pb;

    TRACE("Verify if the table creation is in progress for $0", table->ToString());
    VLOG_WITH_FUNC(1)
        << table->ToString() << ", create in progress: " << table->IsCreateInProgress();
    if (table->IsCreateInProgress()) {
      // Set any current errors, if we are experiencing issues creating the table. This will be
      // bubbled up to the MasterService layer. If it is an error, it gets wrapped around in
      // MasterErrorPB::UNKNOWN_ERROR.
      // For master only tests running with TEST_create_table_in_running_state and we expect errors
      // since tablets cannot be assigned, so ignore those.
      if (!FLAGS_TEST_create_table_in_running_state) {
        auto status = table->GetCreateTableErrorStatus();
        if (!status.ok()) {
          return IsOperationDoneResult::Done(std::move(status));
        }
      }
      return IsOperationDoneResult::NotDone();
    }
    // If this is an index, we are not done until the index is in the indexed table's schema. An
    // exception is YSQL system table indexes, which don't get added to their indexed tables'
    // schemas.
    if (IsIndex(pb)) {
      // For user indexes (which add index info to indexed table's schema),
      // - if this index is created without backfill,
      //   - waiting for the index to be in the indexed table's schema is sufficient, and, by that
      //     point, things are fully created.
      // - if this index is created with backfill
      //   - and it's YCQL,
      //     - waiting for the index to be in the indexed table's schema means waiting for the
      //       DELETE_ONLY index permission, and it's fine to return to the client before the index
      //       gets the rest of the permissions because the expectation is that backfill will be
      //       completed asynchronously.
      //   - and it's YSQL,
      //     - waiting for the index to be in the indexed table's schema means just that (DocDB
      //       index permissions don't really matter for YSQL besides being used for backfill
      //       purposes), and it's a signal for postgres to continue the index backfill process,
      //       activating index state flags then later triggering backfill and so on.
      // For YSQL system indexes (which don't add index info to indexed table's schema),
      // - there's nothing additional to wait on.
      // Therefore, the only thing needed here is to check whether the index info is in the indexed
      // table's schema for user indexes.
      if (pb.table_type() == YQL_TABLE_TYPE ||
          (pb.table_type() == PGSQL_TABLE_TYPE && table->IsUserCreated(l))) {
        indexed_table_id = GetIndexedTableId(pb);
      }
    }
    is_transactional = pb.schema().table_properties().is_transactional();
  }

  if (!indexed_table_id.empty()) {
    GetTableSchemaRequestPB get_schema_req;
    GetTableSchemaResponsePB get_schema_resp;
    get_schema_req.mutable_table()->set_table_id(indexed_table_id);
    RETURN_NOT_OK(GetTableSchemaInternal(
        &get_schema_req, &get_schema_resp, /* always_get_fully_applied_indexes= */ true));

    bool done = false;
    for (const auto& index : get_schema_resp.indexes()) {
      if (index.has_table_id() && index.table_id() == table->id()) {
        done = true;
        break;
      }
    }

    if (!done) {
      VLOG_WITH_FUNC(2) << "Indexed table is not yet updated";
      return IsOperationDoneResult::NotDone();
    }
  }

  // Sanity check that this table is present in system.partitions if it is a YCQL table.
  // Only check if we are automatically generating the vtable on changes. If we are creating via
  // the bg task, then see below where we invalidate the cache.
  if (DCHECK_IS_ON() && IsYcqlTable(*table) &&
      YQLPartitionsVTable::ShouldGeneratePartitionsVTableOnChanges() &&
      FLAGS_TEST_catalog_manager_check_yql_partitions_exist_for_is_create_table_done) {
    auto schema = VERIFY_RESULT(table->GetSchema());
    // Ignore master only tests as they cannot fully create tablets.
    if (!FLAGS_TEST_create_table_in_running_state) {
      DCHECK(GetYqlPartitionsVtable().CheckTableIsPresent(table->id(), table->NumPartitions()));
    }
  }

  // On create table, invalidate the yql system.partitions cache - this will cause the next
  // partitions query or the next bg thread rebuild to regenerate the cache and include the new
  // table + tablets.
  if (FLAGS_invalidate_yql_partitions_cache_on_create_table && IsYcqlTable(*table) &&
      YQLPartitionsVTable::ShouldGeneratePartitionsVTableWithBgTask()) {
    GetYqlPartitionsVtable().InvalidateCache();
  }

  // If this is a transactional table we are not done until the transaction status table is created.
  // However, if we are currently initializing the system catalog snapshot, we don't create the
  // transactions table.
  if (!FLAGS_create_initial_sys_catalog_snapshot && is_transactional) {
    auto txn_status_table = VERIFY_RESULT(FindTable(GetTransactionStatusTableId()));
    auto is_create_done = VERIFY_RESULT(IsCreateTableDone(txn_status_table));
    if (!is_create_done) {
      VLOG_WITH_FUNC(2) << "Transaction status table is not yet ready: " << is_create_done;
      return is_create_done;
    }
  }

  // We are not done until the metrics snapshots table is created.
  if (FLAGS_master_enable_metrics_snapshotter &&
      !(table->GetTableType() == TableType::YQL_TABLE_TYPE &&
        table->namespace_id() == kSystemNamespaceId &&
        table->name() == kMetricsSnapshotsTableName)) {
    auto metric_snapshot_table = VERIFY_RESULT(FindTable(GetMetricsSnapshotsTableId()));
    auto is_create_done = VERIFY_RESULT(IsCreateTableDone(metric_snapshot_table));
    if (!is_create_done) {
      VLOG_WITH_FUNC(2) << "Metrics snapshot table is not yet ready: " << is_create_done;
      return is_create_done;
    }
  }

  VLOG_WITH_FUNC(2) << "Done";
  return IsOperationDoneResult::Done();
}

Status CatalogManager::IsCreateTableDone(const IsCreateTableDoneRequestPB* req,
                                         IsCreateTableDoneResponsePB* resp) {
  TRACE("Looking up table");
  scoped_refptr<TableInfo> table = VERIFY_RESULT(FindTable(req->table()));
  auto is_done = VERIFY_RESULT(IsCreateTableDone(table));
  resp->set_done(is_done.done());
  return std::move(is_done.status());
}

Status CatalogManager::IsCreateTableInProgress(const TableId& table_id,
                                               CoarseTimePoint deadline,
                                               bool* create_in_progress) {
  DCHECK_ONLY_NOTNULL(create_in_progress);
  DCHECK(!table_id.empty());
  TableIdentifierPB table_ident;
  table_ident.set_table_id(table_id);

  TRACE("Looking up table");
  scoped_refptr<TableInfo> table = VERIFY_RESULT(FindTable(table_ident));
  auto is_done = VERIFY_RESULT(IsCreateTableDone(table));
  *create_in_progress = !is_done.done();

  return is_done.status();
}

Status CatalogManager::WaitForCreateTableToFinish(
    const TableId& table_id, CoarseTimePoint deadline) {
  return RetryFunc(
      deadline, "Waiting on Create Table to be completed", "Timed out waiting for Table Creation",
      std::bind(&CatalogManager::IsCreateTableInProgress, this, table_id, _1, _2));
}

Status CatalogManager::IsAlterTableInProgress(const TableId& table_id,
                                               CoarseTimePoint deadline,
                                               bool* alter_in_progress) {
  DCHECK_ONLY_NOTNULL(alter_in_progress);
  DCHECK(!table_id.empty());

  IsAlterTableDoneRequestPB req;
  IsAlterTableDoneResponsePB resp;

  req.mutable_table()->set_table_id(table_id);
  RETURN_NOT_OK(IsAlterTableDone(&req, &resp));

  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  *alter_in_progress = !resp.done();
  return Status::OK();
}

Status CatalogManager::WaitForAlterTableToFinish(
    const TableId& table_id, CoarseTimePoint deadline) {
  return WaitFor(
      [&table_id, &deadline, this]() -> Result<bool> {
        bool alter_in_progress = false;

        auto s = IsAlterTableInProgress(table_id, deadline, &alter_in_progress);
        if (!s.ok()) {
          return false;
        }

        return !alter_in_progress;
      },
      deadline - CoarseMonoClock::now(),
      Format("Waiting on Alter Table to be completed for table_id: $0", table_id),
      100ms /* initial_delay */, 1 /* delay_multiplier */);
}

std::string CatalogManager::GenerateId(std::optional<const SysRowEntryType> entity_type) {
  SharedLock lock(mutex_);
  return GenerateIdUnlocked(entity_type);
}

std::string CatalogManager::GenerateIdUnlocked(std::optional<const SysRowEntryType> entity_type) {
  while (true) {
    // Generate id and make sure it is unique within its category.
    std::string id = GenerateObjectId();
    if (!entity_type) {
      return id;
    }
    switch (*entity_type) {
      case SysRowEntryType::NAMESPACE:
        if (FindPtrOrNull(namespace_ids_map_, id) == nullptr) return id;
        break;
      case SysRowEntryType::TABLE:
        if (tables_->FindTableOrNull(id) == nullptr) return id;
        break;
      case SysRowEntryType::TABLET:
        if (FindPtrOrNull(*tablet_map_, id) == nullptr) return id;
        break;
      case SysRowEntryType::UDTYPE:
        if (FindPtrOrNull(udtype_ids_map_, id) == nullptr) return id;
        break;
      case SysRowEntryType::CLONE_STATE: FALLTHROUGH_INTENDED;
      case SysRowEntryType::SNAPSHOT:
        return id;
      case SysRowEntryType::CDC_STREAM: FALLTHROUGH_INTENDED;
      case SysRowEntryType::CLUSTER_CONFIG: FALLTHROUGH_INTENDED;
      case SysRowEntryType::ROLE: FALLTHROUGH_INTENDED;
      case SysRowEntryType::REDIS_CONFIG: FALLTHROUGH_INTENDED;
      case SysRowEntryType::UNIVERSE_REPLICATION: FALLTHROUGH_INTENDED;
      case SysRowEntryType::SYS_CONFIG: FALLTHROUGH_INTENDED;
      case SysRowEntryType::SNAPSHOT_SCHEDULE: FALLTHROUGH_INTENDED;
      case SysRowEntryType::DDL_LOG_ENTRY: FALLTHROUGH_INTENDED;
      case SysRowEntryType::SNAPSHOT_RESTORATION: FALLTHROUGH_INTENDED;
      case SysRowEntryType::XCLUSTER_SAFE_TIME: FALLTHROUGH_INTENDED;
      case SysRowEntryType::XCLUSTER_CONFIG: FALLTHROUGH_INTENDED;
      case SysRowEntryType::UNIVERSE_REPLICATION_BOOTSTRAP: FALLTHROUGH_INTENDED;
      case SysRowEntryType::XCLUSTER_OUTBOUND_REPLICATION_GROUP: FALLTHROUGH_INTENDED;
      case SysRowEntryType::TSERVER_REGISTRATION: FALLTHROUGH_INTENDED;
      case SysRowEntryType::OBJECT_LOCK_ENTRY: FALLTHROUGH_INTENDED;
      case SysRowEntryType::HISTORY_RETENTION_PIN: FALLTHROUGH_INTENDED;
      case SysRowEntryType::PERSISTENCE_BLOCK_MAP: FALLTHROUGH_INTENDED;
      case SysRowEntryType::CDCSDK_PUBLICATION_DDL_STATE: FALLTHROUGH_INTENDED;
      case SysRowEntryType::UNKNOWN:
        LOG(DFATAL) << "Invalid id type: " << *entity_type;
        return id;
    }
  }
}

scoped_refptr<TableInfo> CatalogManager::CreateTableInfo(const CreateTableRequestPB& req,
                                                         const Schema& schema,
                                                         const PartitionSchema& partition_schema,
                                                         const NamespaceId& namespace_id,
                                                         const NamespaceName& namespace_name,
                                                         bool colocated,
                                                         IndexInfoPB* index_info,
                                                         TableInfoWithWriteLock* indexed_table) {
  DCHECK(schema.has_column_ids());
  TableId table_id
      = !req.table_id().empty() ? req.table_id() : GenerateIdUnlocked(SysRowEntryType::TABLE);
  scoped_refptr<TableInfo> table = NewTableInfo(table_id, colocated);
  if (indexed_table && *indexed_table) {
    if ((**indexed_table).id() < table_id) {
      indexed_table->Lock();
      table->mutable_metadata()->StartMutation();
    } else {
      table->mutable_metadata()->StartMutation();
      indexed_table->Lock();
    }
  } else {
    table->mutable_metadata()->StartMutation();
  }
  SysTablesEntryPB *metadata = &table->mutable_metadata()->mutable_dirty()->pb;
  metadata->set_state(SysTablesEntryPB::PREPARING);
  metadata->set_name(req.name());
  metadata->set_table_type(req.table_type());
  metadata->set_namespace_id(namespace_id);
  if (!FLAGS_TEST_create_table_with_empty_namespace_name) {
    metadata->set_namespace_name(namespace_name);
  }
  metadata->set_version(0);
  metadata->set_next_column_id(ColumnId(schema.max_col_id() + 1));
  // No custom tablespace arrives as an absent or an empty id (CreateTablegroup sends "").
  if (req.has_tablespace_id() && !req.tablespace_id().empty()) {
    metadata->set_tablespace_id(req.tablespace_id());
  } else {
    // Sets the empty marker message; being in a oneof, this also clears tablespace_id.
    metadata->mutable_no_custom_tablespace();
  }
  *metadata->mutable_hosted_stateful_services() = req.hosted_stateful_services();

  if (req.has_replication_info()) {
    metadata->mutable_replication_info()->CopyFrom(req.replication_info());
  }
  // Use the Schema object passed in, since it has the column IDs already assigned,
  // whereas the user request PB does not.
  SchemaToPB(schema, metadata->mutable_schema());

  // Skipping the cases where the parameter is not required.
  if (req.table_type() == PGSQL_TABLE_TYPE && !req.is_pg_catalog_table() && !IsIndex(req)) {
    auto& table_properties = *metadata->mutable_schema()->mutable_table_properties();
    if (EnableTableOwnedVectorReverseMapping()) {
      table_properties.set_owns_vector_reverse_mapping(true);
    }
    // Fixed for the lifetime of the table: a table created while payloads are enabled never writes
    // the reverse mapping, so all its vector indexes resolve search results via the payload. This
    // keeps the reverse mapping entries and the chunks that replace them from ever mixing.
    table_properties.set_skip_vector_reverse_mapping(FLAGS_vector_index_store_payload);
  }

  if (FLAGS_TEST_create_table_with_empty_pgschema_name) {
    // Use empty string (default proto val) so that this passes has_pgschema_name() checks.
    metadata->mutable_schema()->set_deprecated_pgschema_name("");
  }

  partition_schema.ToPB(metadata->mutable_partition_schema());

  // For index table, set index details (indexed table id and whether the index is local).
  if (req.has_index_info()) {
    metadata->mutable_index_info()->CopyFrom(req.index_info());

    // Set the deprecated fields also for compatibility reasons.
    metadata->set_indexed_table_id(req.index_info().indexed_table_id());
    metadata->set_is_local_index(req.index_info().is_local());
    metadata->set_is_unique_index(req.index_info().is_unique());

    // Setup index info.
    if (index_info != nullptr) {
      index_info->set_table_id(table->id());
      metadata->mutable_index_info()->CopyFrom(*index_info);
    }
  } else if (req.has_indexed_table_id()) {
    // Read data from the deprecated field and update the new fields.
    metadata->mutable_index_info()->set_indexed_table_id(req.indexed_table_id());
    metadata->mutable_index_info()->set_is_local(req.is_local_index());
    metadata->mutable_index_info()->set_is_unique(req.is_unique_index());

    // Set the deprecated fields also for compatibility reasons.
    metadata->set_indexed_table_id(req.indexed_table_id());
    metadata->set_is_local_index(req.is_local_index());
    metadata->set_is_unique_index(req.is_unique_index());

    // Setup index info.
    if (index_info != nullptr) {
      index_info->set_table_id(table->id());
      metadata->mutable_index_info()->CopyFrom(*index_info);
    }
  }

  if (req.is_pg_shared_table()) {
    metadata->set_is_pg_shared_table(true);
  }

  if (req.is_matview()) {
    metadata->set_is_matview(true);
  }

  if (req.has_pg_table_id()) {
    metadata->set_pg_table_id(req.pg_table_id());
  }

  if (colocated) {
    metadata->set_colocated(true);
  }

  return table;
}

Status CatalogManager::RemoveTableIdsFromTabletInfo(
    TabletInfoPtr tablet_info, const std::unordered_set<TableId>& tables_to_remove,
    const LeaderEpoch& epoch) {
  auto l = tablet_info->LockForWrite();
  master::RemoveTableIdsFromTabletInfo(tablet_info, l, tables_to_remove);

  RETURN_NOT_OK(sys_catalog_->Upsert(epoch, tablet_info));
  l.Commit();

  return Status::OK();
}

Result<scoped_refptr<TableInfo>> CatalogManager::FindTable(
    const TableIdentifierPB& table_identifier, bool include_deleted) const {
  SharedLock lock(mutex_);
  return FindTableUnlocked(table_identifier, include_deleted);
}

Result<scoped_refptr<TableInfo>> CatalogManager::FindTableUnlocked(
    const TableIdentifierPB& table_identifier, bool include_deleted) const {
  if (table_identifier.has_table_id()) {
    return FindTableByIdUnlocked(table_identifier.table_id(), include_deleted);
  }

  if (table_identifier.has_table_name()) {
    auto namespace_info = VERIFY_RESULT(FindNamespaceUnlocked(table_identifier.namespace_()));

    // We can't lookup YSQL table by name because Postgres concept of "schemas"
    // introduces ambiguity.
    if (namespace_info->database_type() == YQL_DATABASE_PGSQL) {
      return STATUS_FORMAT(
          InvalidArgument, "Cannot lookup YSQL table $0 by name", table_identifier);
    }

    auto it = table_names_map_.find({namespace_info->id(), table_identifier.table_name()});
    if (it == table_names_map_.end() || (!include_deleted && it->second->is_deleted())) {
      return STATUS_EC_FORMAT(
          NotFound, MasterError(MasterErrorPB::OBJECT_NOT_FOUND),
          "Table $0.$1 not found", namespace_info->name(), table_identifier.table_name());
    }
    return it->second;
  }

  return STATUS(InvalidArgument, "Neither table id or table name are specified",
                table_identifier.ShortDebugString());
}

Result<scoped_refptr<TableInfo>> CatalogManager::FindTableById(
    const TableId& table_id) const {
  SharedLock lock(mutex_);
  return FindTableByIdUnlocked(table_id);
}

Result<scoped_refptr<TableInfo>> CatalogManager::FindTableByIdUnlocked(
    const TableId& table_id, bool include_deleted) const {
  auto table = tables_->FindTableOrNull(table_id);
  if (table == nullptr || (!include_deleted && table->is_deleted())) {
    // Use the same wording as CheckIfTableDeletedOrNotVisibleToClient uses for the DELETING state,
    // so the error for a concurrently dropped table does not depend on how far the asynchronous
    // deletion progressed.
    return STATUS_EC_FORMAT(
        NotFound, MasterError(MasterErrorPB::OBJECT_NOT_FOUND),
        "Table with id $0 does not exist", table_id);
  }
  return table;
}

Result<bool> CatalogManager::HasTableWithColocationId(
    const TablegroupId& tablegroup_id, ColocationId colocation_id) const {
  SharedLock lock(mutex_);
  const auto* tablegroup = tablegroup_manager_->Find(tablegroup_id);
  SCHECK(tablegroup, NotFound, Format("Tablegroup with ID $0 not found", tablegroup_id));
  return tablegroup->HasChildTable(colocation_id);
}

Result<TableId> CatalogManager::GetColocatedTableId(
    const TablegroupId& tablegroup_id, ColocationId colocation_id) const {
  SharedLock lock(mutex_);
  return GetColocatedTableIdUnlocked(tablegroup_id, colocation_id);
}

Result<TableId> CatalogManager::GetColocatedTableIdUnlocked(
    const TablegroupId& tablegroup_id, ColocationId colocation_id) const {
  const auto* tablegroup = tablegroup_manager_->Find(tablegroup_id);
  SCHECK(tablegroup, NotFound, Format("Tablegroup with ID $0 not found", tablegroup_id));
  return tablegroup->GetChildTableId(colocation_id);
}

Result<scoped_refptr<NamespaceInfo>> CatalogManager::FindNamespaceById(
    const NamespaceId& id) const {
  SharedLock lock(mutex_);
  return FindNamespaceByIdUnlocked(id);
}

Result<scoped_refptr<NamespaceInfo>> CatalogManager::FindNamespaceByIdUnlocked(
    const NamespaceId& id) const {
  auto it = namespace_ids_map_.find(id);
  if (it == namespace_ids_map_.end()) {
    VLOG_WITH_FUNC(4) << "Not found: " << id << "\n" << GetStackTrace();
    return STATUS(NotFound, "Keyspace identifier not found", id,
                  MasterError(MasterErrorPB::NAMESPACE_NOT_FOUND));
  }
  return it->second;
}

Result<scoped_refptr<NamespaceInfo>> CatalogManager::FindNamespaceByName(
    YQLDatabase db_type, const std::string& name) const {
  SharedLock lock(mutex_);
  return FindNamespaceByNameUnlocked(db_type, name);
}

Result<scoped_refptr<NamespaceInfo>> CatalogManager::FindNamespaceByNameUnlocked(
    YQLDatabase db_type, const std::string& name) const {
  auto it = namespace_names_mapper_[db_type].find(name);
  if (it == namespace_names_mapper_[db_type].end()) {
    return STATUS(
        NotFound, Format("$0 keyspace name not found", ShortDatabaseType(db_type)), name,
        MasterError(MasterErrorPB::NAMESPACE_NOT_FOUND));
  }
  return it->second;
}

Result<scoped_refptr<NamespaceInfo>> CatalogManager::FindNamespaceUnlocked(
    const NamespaceIdentifierPB& ns_identifier) const {
  if (ns_identifier.has_id()) {
    return FindNamespaceByIdUnlocked(ns_identifier.id());
  }

  if (ns_identifier.has_name()) {
    return FindNamespaceByNameUnlocked(GetDatabaseType(ns_identifier), ns_identifier.name());
  }

  LOG(DFATAL) << __func__ << ": " << ns_identifier.ShortDebugString() << ", \n" << GetStackTrace();
  return STATUS(NotFound, "Neither keyspace id nor keyspace name is specified",
                ns_identifier.ShortDebugString(), MasterError(MasterErrorPB::NAMESPACE_NOT_FOUND));
}

Result<NamespaceInfoPtr> CatalogManager::FindNamespace(
    const NamespaceIdentifierPB& ns_identifier) const {
  SharedLock lock(mutex_);
  return FindNamespaceUnlocked(ns_identifier);
}

Result<scoped_refptr<UDTypeInfo>> CatalogManager::FindUDTypeById(
    const UDTypeId& udt_id) const {
  SharedLock lock(mutex_);
  return FindUDTypeByIdUnlocked(udt_id);
}

Result<scoped_refptr<UDTypeInfo>> CatalogManager::FindUDTypeByIdUnlocked(
    const UDTypeId& udt_id) const {
  scoped_refptr<UDTypeInfo> tp = FindPtrOrNull(udtype_ids_map_, udt_id);
  if (tp == nullptr) {
    VLOG_WITH_FUNC(4) << "UDType not found: " << udt_id << "\n" << GetStackTrace();
    return STATUS(NotFound, "UDType identifier not found", udt_id,
                  MasterError(MasterErrorPB::TYPE_NOT_FOUND));
  }
  return tp;
}

Result<TableDescription> CatalogManager::DescribeTable(
    const TableIdentifierPB& table_identifier, bool succeed_if_create_in_progress) {
  TRACE("Looking up table");
  return DescribeTable(VERIFY_RESULT(FindTable(table_identifier)), succeed_if_create_in_progress);
}

Result<TableDescription> CatalogManager::DescribeTable(
    const TableInfoPtr& table_info, bool succeed_if_create_in_progress) {
  TableDescription result;
  result.table_info = table_info;
  NamespaceId namespace_id;
  {
    TRACE("Locking table");
    auto l = table_info->LockForRead();

    if (!succeed_if_create_in_progress && table_info->IsCreateInProgress()) {
      return STATUS(IllegalState, "Table creation is in progress", table_info->ToString(),
                    MasterError(MasterErrorPB::TABLE_CREATION_IS_IN_PROGRESS));
    }

    result.tablet_infos = VERIFY_RESULT(table_info->GetTablets());

    namespace_id = table_info->namespace_id();
  }

  TRACE("Looking up namespace");
  result.namespace_info = VERIFY_RESULT(FindNamespaceById(namespace_id));

  return result;
}

Result<std::unordered_map<string, uint32_t>> CatalogManager::GetPgAttNameTypidMap(
    const TableId& table_id, const PersistentTableInfo& table_info) {
  RSTATUS_DCHECK_EQ(
      table_info.pb.table_type(), PGSQL_TABLE_TYPE, InternalError,
      Format("Expected YSQL table, got: $0", table_info.pb.table_type()));
  const uint32_t database_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(table_info.namespace_id()));
  uint32_t pg_table_oid = VERIFY_RESULT(table_info.GetPgTableOid(table_id));
  return sys_catalog_->ReadPgAttNameTypidMap(database_oid, pg_table_oid);
}

Result<std::unordered_map<uint32_t, PgTypeInfo>> CatalogManager::GetPgTypeInfo(
    const scoped_refptr<NamespaceInfo>& namespace_info, vector<uint32_t>* type_oids) {
  namespace_info->LockForRead();
  RSTATUS_DCHECK_EQ(
      namespace_info->database_type(), YQL_DATABASE_PGSQL, InternalError,
      Format("Expected YSQL database, got: $0", namespace_info->database_type()));
  const uint32_t database_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(namespace_info->id()));
  return sys_catalog_->ReadPgTypeInfo(database_oid, type_oids);
}

// Truncate a Table.
Status CatalogManager::TruncateTable(const TruncateTableRequestPB* req,
                                     TruncateTableResponsePB* resp,
                                     rpc::RpcContext* rpc,
                                     const LeaderEpoch& epoch) {
  LOG(INFO) << "Servicing TruncateTable request from " << RequestorString(rpc)
            << ": " << req->ShortDebugString();

  for (int i = 0; i < req->table_ids_size(); i++) {
    RETURN_NOT_OK(TruncateTable(req->table_ids(i), resp, rpc, epoch));
  }

  return Status::OK();
}

Status CatalogManager::RefreshYsqlLease(const RefreshYsqlLeaseRequestPB* req,
                                        RefreshYsqlLeaseResponsePB* resp,
                                        rpc::RpcContext* rpc,
                                        const LeaderEpoch& epoch) {
  return object_lock_info_manager_->RefreshYsqlLease(*req, *resp, *rpc, epoch);
}

Status CatalogManager::RelinquishYsqlLease(const RelinquishYsqlLeaseRequestPB* req,
                                           RelinquishYsqlLeaseResponsePB* resp,
                                           rpc::RpcContext* rpc,
                                           const LeaderEpoch& epoch) {
  return object_lock_info_manager_->RelinquishYsqlLease(*req, *resp, *rpc, epoch);
}

Status CatalogManager::TruncateTable(const TableId& table_id,
                                     TruncateTableResponsePB* resp,
                                     rpc::RpcContext* rpc,
                                     const LeaderEpoch& epoch) {
  // Lookup the table and verify if it exists.
  TRACE(Format("Looking up object by id $0", table_id));
  auto table_result = FindTableById(table_id);
  if (!table_result.ok()) {
    return SetupError(
        resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, table_result.status());
  }
  auto& table = *table_result;

  TRACE(Format("Locking object with id $0", table_id));
  RETURN_NOT_OK(CatalogManagerUtil::CheckIfTableDeletedOrNotVisibleToClient(
      table->LockForRead(), resp));

  // Truncate on a colocated table should not hit master because it should be handled by a write
  // DML that creates a table-level tombstone.
  RSTATUS_DCHECK(!table->IsSecondaryTable(),
                 InternalError,
                 Format("Cannot truncate colocated table $0 on master", table->name()));

  if (FLAGS_disable_truncate_table) {
    return STATUS(
        NotSupported,
        "TRUNCATE table is disallowed",
        table_id,
        MasterError(MasterErrorPB::INVALID_REQUEST));
  }

  if (!FLAGS_enable_truncate_on_pitr_table) {
      // Disallow deleting tables with snapshot schedules.
      auto covering_schedules = VERIFY_RESULT(
          master_->snapshot_coordinator().GetSnapshotSchedules(
              SysRowEntryType::TABLE, table_id));
      if (!covering_schedules.empty()) {
        return STATUS_EC_FORMAT(
            NotSupported,
            MasterError(MasterErrorPB::INVALID_REQUEST),
            "Cannot truncate table $0 which has schedule: $1",
            table->name(),
            AsString(covering_schedules));
      }
  }

  SCHECK_EC_FORMAT(
      FLAGS_enable_delete_truncate_xcluster_replicated_table ||
          !xcluster_manager_->IsTableReplicated(table_id),
      NotSupported, MasterError(MasterErrorPB::INVALID_REQUEST),
      "Cannot truncate table $0 that is in xCluster replication", table_id);

  {
    SharedLock lock(mutex_);
    if (IsTablePartOfCDCSDK(table_id)) {
      RETURN_NOT_OK(CDCSDKAllowTableRewrite(table_id, true /* is_truncate_request */));
    }
  }

  // Send a Truncate() request to each tablet in the table.
  SendTruncateTableRequest(table, epoch);

  LOG(INFO) << "Successfully initiated TRUNCATE for " << table->ToString() << " per request from "
            << RequestorString(rpc);
  background_tasks_->Wake();

  // Truncate indexes also.  For YSQL, truncate for each index is sent separately in
  // YBCTruncateTable, so don't handle it here.  Also, it would be incorrect to handle it here in
  // case the index is part of a tablegroup.
  if (table->GetTableType() != PGSQL_TABLE_TYPE) {
    for (const auto& index_id : table->GetIndexIds()) {
      RETURN_NOT_OK(TruncateTable(index_id, resp, rpc, epoch));
    }
  }

  return Status::OK();
}

void CatalogManager::SendTruncateTableRequest(
    const scoped_refptr<TableInfo>& table, const LeaderEpoch& epoch) {
  auto tablets_result = table->GetTablets();
  if (!tablets_result.ok()) {
    WARN_NOT_OK(tablets_result.status(),
                Format("Failed to sent truncate table request for table $0", table->id()));
    return;
  }
  for (const auto& tablet : *tablets_result) {
    SendTruncateTabletRequest(tablet, epoch);
  }
}

void CatalogManager::SendTruncateTabletRequest(
    const TabletInfoPtr& tablet, const LeaderEpoch& epoch) {
  LOG_WITH_PREFIX(INFO) << "Truncating tablet " << tablet->id();
  auto call = std::make_shared<AsyncTruncate>(master_, AsyncTaskPool(), tablet, epoch);
  tablet->table()->AddTask(call);
  WARN_NOT_OK(
      ScheduleTask(call),
      Format("Failed to send truncate request for tablet $0", tablet->id()));
}

template <class Resp>
Result<TableInfoPtr> CatalogManager::FindTableByIdOrSetupError(const TableId& table_id,
                                                               Resp* resp) {
  // Lookup the truncated table.
  TRACE("Looking up table $0", table_id);
  auto table_result = FindTableById(table_id);
  if (!table_result.ok()) {
    Status s = STATUS(NotFound, "The object does not exist: table with id", table_id);
    return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, s);
  }
  return *table_result;
}

Status CatalogManager::IsTruncateTableDone(const IsTruncateTableDoneRequestPB* req,
                                           IsTruncateTableDoneResponsePB* resp) {
  LOG(INFO) << "Servicing IsTruncateTableDone request for table id " << req->table_id();

  const auto& table = VERIFY_RESULT(FindTableByIdOrSetupError(req->table_id(), resp));
  if (!VERIFY_RESULT(CatalogManagerUtil::GetIsTruncateTableDone(table, resp))) {
    LOG(INFO) << "For table id " << req->table_id() << " IsTruncateTableDone result: false";
    resp->set_done(false);
    return Status::OK();
  }

  // Check truncated YCQL indexes also.
  if (table->GetTableType() != PGSQL_TABLE_TYPE) {
    for (const auto& index_id : table->GetIndexIds()) {
      const auto& index = VERIFY_RESULT(FindTableByIdOrSetupError(index_id, resp));
      if (!VERIFY_RESULT(CatalogManagerUtil::GetIsTruncateTableDone(index, resp))) {
        LOG(INFO) << "For index id " << index_id << " IsTruncateTableDone result: false";
        resp->set_done(false);
        return Status::OK();
      }
    }
  }

  LOG(INFO) << "For table id " << req->table_id() << " IsTruncateTableDone result: true";
  resp->set_done(true);
  return Status::OK();
}

// Note: only used by YSQL as of 2020-10-29.
Status CatalogManager::BackfillIndex(
    const BackfillIndexRequestPB* req,
    BackfillIndexResponsePB* resp,
    rpc::RpcContext* rpc,
    const LeaderEpoch& epoch) {
  // We don't expect to be called for index backfill during a major YSQL upgrade.
  RSTATUS_DCHECK(
      !ysql_manager_->IsMajorUpgradeInProgress(), InternalError,
      "Attempting to backfill index during a major YSQL upgrade");
  const TableIdentifierPB& index_table_identifier = req->index_identifier();
  VLOG(1) << __func__ << " for " << yb::ToString(index_table_identifier);

  scoped_refptr<TableInfo> index_table = VERIFY_RESULT(FindTable(index_table_identifier));

  if (index_table->GetTableType() != PGSQL_TABLE_TYPE) {
    // This request is only supported for YSQL for now.  YCQL has its own mechanism.
    return STATUS(
        InvalidArgument,
        "Unexpected non-YSQL table",
        index_table_identifier.ShortDebugString());
  }

  // Collect indexed_table.
  scoped_refptr<TableInfo> indexed_table;
  {
    TableId indexed_table_id = GetIndexedTableId(index_table->LockForRead()->pb);
    resp->mutable_table_identifier()->set_table_id(indexed_table_id);
    indexed_table = GetTableInfo(indexed_table_id);
  }

  if (indexed_table == nullptr) {
    return STATUS(InvalidArgument, "Empty indexed table",
                  index_table_identifier.ShortDebugString());
  }

  std::optional<TransactionMetadata> requester_txn;
  if (req->has_requester_transaction()) {
    auto result = TransactionMetadata::FromPB(req->requester_transaction());
    if (result.ok()) {
      requester_txn = std::move(*result);
    } else {
      LOG(WARNING) << "BackfillIndex: failed to decode requester transaction: " << result.status();
    }
  }

  // A concurrent DDL can bump the indexed table's schema version between reading it here and
  // updating the index permission, which fails the update with AlreadyPresent. The conflict is
  // transient, so retry, re-reading the permission together with the version: the new version
  // could carry a permission that no longer allows backfill.
  constexpr int kMaxAttempts = 10;
  Status s;
  for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
    uint32_t current_version;
    std::optional<IndexPermissions> index_permissions;
    {
      auto l = indexed_table->LockForRead();
      current_version = l->pb.version();
      for (const auto& index_info_pb : l->pb.indexes()) {
        if (index_info_pb.table_id() == index_table->id()) {
          index_permissions = index_info_pb.index_permissions();
          break;
        }
      }
    }
    // A concurrent DROP INDEX removes the index from the list before its table is gone.
    if (!index_permissions) {
      return SetupError(
          resp->mutable_error(),
          MasterErrorPB::INVALID_SCHEMA,
          STATUS_FORMAT(
              InvalidArgument, "Index $0 is not an index of $1", index_table->id(),
              indexed_table->ToString()));
    }

    // A YSQL index is created at WRITE_AND_DELETE and
    // MultiStageAlterTable::AdvanceYsqlIndexToBackfill below moves it to DO_BACKFILL.  An index
    // already at or past DO_BACKFILL has been moved by an earlier attempt of this same request,
    // resent after a network error or a leader change, so the request has succeeded.  Anything else
    // is unexpected.
    if (*index_permissions >= INDEX_PERM_DO_BACKFILL) {
      LOG(INFO) << "BackfillIndex for " << index_table->id() << " on " << indexed_table->ToString()
                << " finds it at " << IndexPermissions_Name(*index_permissions)
                << ", already requested";
      return Status::OK();
    }
    if (*index_permissions != INDEX_PERM_WRITE_AND_DELETE) {
      return SetupError(
          resp->mutable_error(),
          MasterErrorPB::INVALID_SCHEMA,
          STATUS_FORMAT(
              InvalidArgument,
              "Expected WRITE_AND_DELETE perm, got $0",
              IndexPermissions_Name(*index_permissions)));
    }

    s = MultiStageAlterTable::AdvanceYsqlIndexToBackfill(
        this, indexed_table, current_version, epoch, requester_txn);
    if (!s.IsAlreadyPresent()) {
      break;
    }
    LOG(WARNING) << "BackfillIndex: schema version race on " << indexed_table->ToString()
                 << ", attempt " << attempt << ": " << s;
  }
  return s;
}

Status CatalogManager::GetBackfillJobs(
    const GetBackfillJobsRequestPB* req,
    GetBackfillJobsResponsePB* resp,
    rpc::RpcContext* rpc) {
  TableIdentifierPB table_id = req->table_identifier();

  scoped_refptr<TableInfo> indexed_table = VERIFY_RESULT(FindTable(table_id));
  if (indexed_table == nullptr) {
    Status s = STATUS(NotFound, "Requested table $0 does not exist", table_id.ShortDebugString());
    return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, s);
  }

  {
    auto l = indexed_table->LockForRead();
    resp->mutable_backfill_jobs()->CopyFrom(l->pb.backfill_jobs());
  }
  return Status::OK();
}

void CatalogManager::GetBackfillStatus(
    const TableId& indexed_table_id, TableIdSet&& indexes, auto&& callback) {
  CHECK(!indexed_table_id.empty());

  // Utility functor to respond with the provided error for the remaining indexes.
  auto callback_failure = [&callback, &indexes](const Status& status) {
    for (const auto& index : indexes) {
      callback(status, index, IndexStatusPB::BACKFILL_UNKNOWN, /*birth_time=*/uint64_t{0},
               IndexInfoPB::BIRTH_TIME_FINAL);
    }
  };

  auto indexed_table = GetTableInfo(indexed_table_id);
  if (!indexed_table) {
    callback_failure(STATUS_FORMAT(NotFound, "Indexed table $0 is not found", indexed_table));
    return;
  }

  const bool filter_by_index = !indexes.empty();
  std::vector<std::pair<TableId, IndexStatusPB::BackfillStatus>> indexes_for_callback;
  {
    auto indexed_table_lock = indexed_table->LockForRead();

    // The indexes of an online schema change backfill target carry retain_delete_markers while the
    // pin is held. The tablet validator clears the property on any index reported as backfilled, so
    // report BACKFILL_UNKNOWN until the pin is released.
    const bool osc_pinned = indexed_table_lock->pb.has_table_backfill_pin_job_id();

    for (const auto& index_info_pb : indexed_table_lock->pb.indexes()) {
      if (filter_by_index) {
        if (indexes.empty()) {
          break; // Iterated through all the requested indexes, no need to continue.
        }

        auto index_it = indexes.find(index_info_pb.table_id());
        if (index_it == indexes.cend()) {
          continue; // Not interested in the current index.
        }

        // Need to erase from the map to be able to track not found indexes.
        indexes.erase(index_it);
      }

      VLOG_WITH_PREFIX_AND_FUNC(1) << Format(
          "Index table $0 permissions: [$1]",
          index_info_pb.table_id(),
          index_info_pb.has_index_permissions() ?
              IndexPermissions_Name(index_info_pb.index_permissions()) : "-");

      indexes_for_callback.emplace_back(
          index_info_pb.table_id(),
          osc_pinned ? IndexStatusPB::BACKFILL_UNKNOWN
                        : master::GetBackfillStatus(index_info_pb));
    }
  }

  for (const auto& [index_id, backfill_status] : indexes_for_callback) {
    uint64_t birth_time = 0;
    auto birth_time_state = IndexInfoPB::BIRTH_TIME_FINAL;
    if (auto index_table = GetTableInfo(index_id)) {
      auto l = index_table->LockForRead();
      if (l->pb.has_index_info()) {
        birth_time = l->pb.index_info().birth_time();
        birth_time_state = l->pb.index_info().birth_time_state();
      }
    }
    callback(Status::OK(), index_id, backfill_status, birth_time, birth_time_state);
  }

  // Notify the caller with the remaining indexes. There's a chance some of the indexes
  // have been removed right before locking the indexed table.
  if (!indexes.empty()) {
    callback_failure(STATUS(NotFound, "Index table is not found"));
  }
}

Status CatalogManager::GetBackfillStatus(
    const GetBackfillStatusRequestPB* req,
    GetBackfillStatusResponsePB* resp,
    rpc::RpcContext*) {
  VLOG_WITH_PREFIX_AND_FUNC(1) << "request: " << req->ShortDebugString();

  // The caller expects results for every specified table.
  resp->mutable_index_status()->Reserve(req->index_tables_size());

  // First step is to group all incoming index tables by indexed table id to lock that particular
  // indexed table only once. Also it is required to keep input table identifiers to re-use them
  // in the response as is.
  std::unordered_map<TableId, TableIdSet> indexed_table_to_indexes_map;
  std::unordered_map<TableId, const TableIdentifierPB*> index_to_identifier_map;
  for (const auto& index_table_pb : req->index_tables()) {
    Status status = Status::OK();
    auto result = FindTable(index_table_pb);
    if (!result.ok()) {
      status = result.status();
    } else {
      const auto& table_info = *result;
      const auto indexed_table_id = table_info->indexed_table_id();
      if (table_info->LockForRead()->pb.has_table_backfill_pin_job_id()) {
        // A pinned online schema change backfill target is not an index. The tablet validator asks
        // about it because retain_delete_markers is set, and acts only on BACKFILL_SUCCESS, so
        // BACKFILL_UNKNOWN makes it leave the pin alone. The controller reaps pins of finished
        // jobs.
        auto* index_status = resp->add_index_status();
        index_status->mutable_index_table()->CopyFrom(index_table_pb);
        index_status->set_backfill_status(IndexStatusPB::BACKFILL_UNKNOWN);
        continue;
      }
      if (indexed_table_id.empty()) {
        status = STATUS_FORMAT(InvalidArgument,
            "Table $0 is not an index table", index_table_pb.ShortDebugString());
      } else {
        indexed_table_to_indexes_map[indexed_table_id].emplace(table_info->id());
        index_to_identifier_map.emplace(table_info->id(), &index_table_pb);
      }
    }

    if (!status.ok()) {
      auto* index_status = resp->add_index_status();
      index_status->mutable_index_table()->CopyFrom(index_table_pb);
      StatusToPB(status, index_status->mutable_error());
      LOG_WITH_PREFIX_AND_FUNC(INFO) << "Failed to get index status for table "
          << index_table_pb.ShortDebugString() << ", status: " << status;
    }
  }

  // Second step is to iterate over indexed_table_map and get the statuses for all required indexes.
  for (auto& [table_id, indexes] : indexed_table_to_indexes_map) {
    if (indexes.empty()) {
      LOG_WITH_PREFIX(DFATAL) << "No index tables are specified for table " << table_id;
      continue;
    }

    GetBackfillStatus(
        table_id, std::move(indexes),
        [&index_to_identifier_map, &resp](
            const Status& status, const TableId& index_id,
            IndexStatusPB::BackfillStatus backfill_status, uint64_t birth_time,
            IndexInfoPB::BirthTimeState birth_time_state) {
          auto identifier_it = index_to_identifier_map.find(index_id);
          CHECK(identifier_it != index_to_identifier_map.end());
          auto* index_status = resp->add_index_status();
          index_status->mutable_index_table()->CopyFrom(*identifier_it->second);
          if (status.ok()) {
            index_status->set_backfill_status(backfill_status);
            if (birth_time != 0) {
              index_status->set_birth_time(birth_time);
            }
            index_status->set_birth_time_state(birth_time_state);
          } else {
             StatusToPB(status, index_status->mutable_error());
          }
        });
  }

  return Status::OK();
}

Status CatalogManager::LaunchBackfillIndexForTable(
    const LaunchBackfillIndexForTableRequestPB* req,
    LaunchBackfillIndexForTableResponsePB* resp,
    rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  const TableIdentifierPB& table_id = req->table_identifier();

  scoped_refptr<TableInfo> indexed_table = VERIFY_RESULT(FindTable(table_id));
  if (indexed_table == nullptr) {
    Status s = STATUS(NotFound, "Requested table $0 does not exist", table_id.ShortDebugString());
    return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, s);
  }
  if (indexed_table->GetTableType() != YQL_TABLE_TYPE) {
    // This request is only supported for YCQL for now.  YSQL has its own mechanism.
    return STATUS(InvalidArgument, "Unexpected non-YCQL table $0", table_id.ShortDebugString());
  }

  uint32_t current_version;
  {
    auto l = indexed_table->LockForRead();
    if (l->pb.state() != SysTablesEntryPB::RUNNING) {
      Status s = STATUS(TryAgain,
                        "The table is in state $0. An alter may already be in progress.",
                        SysTablesEntryPB_State_Name(l->pb.state()));
      VLOG(2) << "Table " << indexed_table->ToString() << " is not running returning " << s;
      return SetupError(resp->mutable_error(), MasterErrorPB::INTERNAL_ERROR, s);
    }
    current_version = l->pb.version();
  }

  auto s = MultiStageAlterTable::AdvanceYcqlIndexPermissions(
      this, indexed_table, current_version, epoch);
  if (!s.ok()) {
    VLOG(3) << __func__ << " Done failed " << s;
    return SetupError(resp->mutable_error(), MasterErrorPB::UNKNOWN_ERROR, s);
  }
  return Status::OK();
}

Status CatalogManager::StartTableBackfill(
    const StartTableBackfillRequestPB* req,
    StartTableBackfillResponsePB* resp,
    rpc::RpcContext* rpc,
    const LeaderEpoch& epoch) {
  LOG(INFO) << "StartTableBackfill for " << req->source_table().ShortDebugString();

  HybridTime backfill_ts(req->backfill_timestamp());
  if (!req->has_source_table() || !req->has_target_table() ||
      req->transform_fn_oid() == kPgInvalidOid || req->pg_job_id() == 0 ||
      !req->has_backfill_timestamp() || !backfill_ts.is_valid()) {
    return SetupError(
        resp->mutable_error(), MasterErrorPB::INVALID_REQUEST,
        STATUS_FORMAT(
            InvalidArgument, "Incomplete online schema change backfill request: $0",
            req->ShortDebugString()));
  }

  scoped_refptr<TableInfo> source_table = VERIFY_RESULT(FindTable(req->source_table()));
  if (source_table == nullptr) {
    return SetupError(
        resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND,
        STATUS(NotFound, "Source table not found", req->source_table().ShortDebugString()));
  }

  if (source_table->GetTableType() != PGSQL_TABLE_TYPE) {
    return SetupError(
        resp->mutable_error(), MasterErrorPB::INVALID_REQUEST,
        STATUS(InvalidArgument, "Online schema change backfill only supported for YSQL tables"));
  }

  // The copy opens the target by OID in the source's database, so a target anywhere else would
  // resolve to some other table.
  scoped_refptr<TableInfo> target_table = VERIFY_RESULT(FindTable(req->target_table()));
  if (target_table->namespace_id() != source_table->namespace_id() ||
      target_table->GetTableType() != PGSQL_TABLE_TYPE || target_table == source_table) {
    return SetupError(
        resp->mutable_error(), MasterErrorPB::INVALID_REQUEST,
        STATUS_FORMAT(
            InvalidArgument,
            "Online schema change target $0 must be a YSQL table other than the source, in the "
            "source's database",
            target_table->ToString()));
  }

  auto ns_info = FindNamespaceById(source_table->namespace_id());
  RETURN_NOT_OK_PREPEND(ns_info, "Unable to get namespace info for online schema change backfill");

  OnlineSchemaChangeTableIds table_ids;
  const std::pair<const google::protobuf::RepeatedPtrField<TableIdentifierPB>&,
                  std::vector<TableId>&> lists[] = {
      {req->source_leaf_tables(), table_ids.source_leaves},
      {req->target_leaf_tables(), table_ids.target_leaves},
  };
  for (const auto& [identifiers, ids] : lists) {
    for (const auto& identifier : identifiers) {
      auto table = FindTable(identifier, /* include_deleted */ false);
      if (!table.ok()) {
        return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, table.status());
      }
      if ((*table)->GetTableType() != PGSQL_TABLE_TYPE ||
          (*table)->namespace_id() != source_table->namespace_id()) {
        return SetupError(
            resp->mutable_error(), MasterErrorPB::INVALID_REQUEST,
            STATUS_FORMAT(
                InvalidArgument, "Table $0 is not a YSQL table of the source's database",
                (*table)->ToString()));
      }
      // Colocated leaves share one tablet, and the resume key and drain accounting are per tablet:
      // several leaves on it would overwrite each other's checkpoint.
      if (&ids == &table_ids.source_leaves && (*table)->colocated()) {
        return SetupError(
            resp->mutable_error(), MasterErrorPB::INVALID_REQUEST,
            STATUS_FORMAT(
                NotSupported,
                "Online schema change backfill of colocated source table $0 is not supported",
                (*table)->ToString()));
      }
      ids.push_back((*table)->id());
    }
  }

  OnlineSchemaChangeJobPB job;
  job.set_pg_job_id(req->pg_job_id());
  job.set_state(OnlineSchemaChangeJobPB::COMPUTING_READ_TIME);
  job.set_backfilling_timestamp(backfill_ts.ToUint64());
  job.set_source_table_oid(VERIFY_RESULT(source_table->GetPgTableOid()));
  job.set_target_table_oid(VERIFY_RESULT(target_table->GetPgTableOid()));
  job.set_target_table_id(target_table->id());
  job.set_transform_fn_oid(req->transform_fn_oid());
  job.set_database_name((*ns_info)->name());
  table_ids.ToJob(&job);

  std::optional<TransactionMetadata> begin_txn;
  std::optional<SubTransactionId> begin_sub_txn;
  if (req->has_transaction()) {
    begin_txn = VERIFY_RESULT(TransactionMetadata::FromPB(req->transaction()));
    if (req->has_sub_transaction_id()) {
      begin_sub_txn = req->sub_transaction_id();
    }
  }
  google::protobuf::RepeatedPtrField<docdb::ObjectLockPB> fence_locks;
  const std::pair<const google::protobuf::RepeatedField<uint32_t>&, TableLockType> fenced[] = {
      {req->source_fence_oids(), TableLockType::SHARE_UPDATE_EXCLUSIVE},
      {req->target_fence_oids(), TableLockType::EXCLUSIVE},
  };
  for (const auto& [oids, lock_type] : fenced) {
    for (auto oid : oids) {
      auto* lock = fence_locks.Add();
      lock->set_database_oid(req->database_oid());
      lock->set_relation_oid(oid);
      lock->set_object_oid(0);
      lock->set_object_sub_oid(0);
      lock->set_lock_type(lock_type);
    }
  }
  Status s = online_schema_change_->Start(
      source_table, job, epoch, begin_txn, begin_sub_txn, fence_locks);
  if (!s.ok()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::UNKNOWN_ERROR, s);
  }
  return Status::OK();
}

Status CatalogManager::AbortTableBackfill(
    const AbortTableBackfillRequestPB* req,
    AbortTableBackfillResponsePB* resp,
    rpc::RpcContext* rpc,
    const LeaderEpoch& epoch) {
  LOG(INFO) << "AbortTableBackfill for " << req->source_table().ShortDebugString()
            << " job " << req->pg_job_id();

  scoped_refptr<TableInfo> source_table = VERIFY_RESULT(FindTable(req->source_table()));
  if (source_table == nullptr) {
    return SetupError(
        resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND,
        STATUS(NotFound, "Source table not found", req->source_table().ShortDebugString()));
  }

  const int64_t pg_job_id = req->pg_job_id();

  std::optional<TransactionMetadata> txn;
  if (req->has_transaction()) {
    txn = VERIFY_RESULT(TransactionMetadata::FromPB(req->transaction()));
  }
  std::optional<SubTransactionId> sub_txn;
  if (req->has_sub_transaction_id()) {
    sub_txn = req->sub_transaction_id();
  }

  // Once ABORTED, the job is no longer driven, and a pass already running cannot overwrite the
  // state: the controller only moves an unfinished entry. A job that is already terminal, or gone,
  // is left alone. With a transaction, the job's fence is released when it commits: the source is
  // enrolled in its DDL verification in the same write.
  //
  // The progress is recorded with ABORTED, as WriteTerminal does for the other outcomes, because
  // the release that follows clears the tablets' counts. It is read before the source's write
  // lock, because it takes the tablets' locks.
  std::optional<OnlineSchemaChangeProgress> progress;
  if (!req->cutover()) {
    progress = VERIFY_RESULT(ReadOnlineSchemaChangeProgress({source_table}, pg_job_id));
  }
  bool schedule_verification = false;
  {
    auto l = source_table->LockForWrite();
    if (l->pb.has_online_schema_change_job() &&
        l->pb.online_schema_change_job().pg_job_id() == pg_job_id) {
      auto& pb = l.mutable_data()->pb;
      auto& job = *pb.mutable_online_schema_change_job();
      bool dirty = false;
      if (!req->cutover() && IsOnlineSchemaChangeJobResumable(job.state())) {
        job.set_state(OnlineSchemaChangeJobPB::ABORTED);
        job.set_finished_at(master_->clock()->Now().ToUint64());
        job.set_num_rows_processed(progress->rows_done);
        job.set_num_tablets_done(progress->tablets_done);
        job.set_num_tablets_total(progress->tablets_total);
        dirty = true;
      }
      if (txn) {
        job.set_fence_release_transaction_id(
            txn->transaction_id.data(), txn->transaction_id.size());
        schedule_verification =
            VERIFY_RESULT(EnrollInOnlineSchemaChangeVerification(pb, *txn, sub_txn));
        dirty = true;
      }
      if (dirty) {
        RETURN_NOT_OK_PREPEND(
            sys_catalog_->Upsert(epoch, source_table),
            "Failed to persist online schema change backfill abort.");
        l.Commit();
      }
    }
  }
  if (schedule_verification) {
    RETURN_NOT_OK(ScheduleYsqlTxnVerification(source_table, *txn, epoch));
  }

  // A visit stops resending the job's chunks and releases what the job still holds.
  online_schema_change_->Reconcile(source_table, epoch);

  return Status::OK();
}

void CatalogManager::ReleaseOnlineSchemaChangeFenceAsync(int64_t pg_job_id) {
  WARN_NOT_OK(
      background_tasks_thread_pool_->SubmitFunc([this, pg_job_id] {
        LOG(INFO) << "Releasing the fence of online schema change job " << pg_job_id;
        object_lock_info_manager_->ReleaseLocksForTxn(
            docdb::OnlineSchemaChangeFenceId(pg_job_id));
      }),
      Format("Failed to submit the release of the fence of job $0", pg_job_id));
}

Status CatalogManager::GetTableBackfillStatus(
    const GetTableBackfillStatusRequestPB* req,
    GetTableBackfillStatusResponsePB* resp,
    rpc::RpcContext* rpc,
    const LeaderEpoch& epoch) {
  scoped_refptr<TableInfo> source_table = VERIFY_RESULT(FindTable(req->source_table()));
  if (source_table == nullptr) {
    return SetupError(
        resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND,
        STATUS(NotFound, "Source table not found", req->source_table().ShortDebugString()));
  }
  auto s = FillTableBackfillStatus(source_table, req->pg_job_id(), resp->mutable_job_status());
  if (s.IsNotFound()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, s);
  }
  return s;
}

Status CatalogManager::FillTableBackfillStatus(
    const scoped_refptr<TableInfo>& source_table, int64_t pg_job_id,
    TableBackfillStatusPB* status) {
  OnlineSchemaChangeJobPB job;
  {
    auto l = source_table->LockForRead();
    const bool found = l->pb.has_online_schema_change_job() &&
                       l->pb.online_schema_change_job().pg_job_id() == pg_job_id;
    if (found) {
      job = l->pb.online_schema_change_job();
    }
    if (!found) {
      return STATUS_FORMAT(
          NotFound, "Online schema change job $0 not found on table $1", pg_job_id,
          source_table->ToString());
    }
  }
  status->set_state(job.state());
  status->set_rows_done(job.num_rows_processed());
  if (job.has_error_message()) {
    status->set_error_message(job.error_message());
  }
  if (!IsOnlineSchemaChangeJobResumable(job.state())) {
    status->set_tablets_done(job.num_tablets_done());
    status->set_tablets_total(job.num_tablets_total());
    return Status::OK();
  }

  const auto table_ids = OnlineSchemaChangeTableIdsFromJob(job, source_table->id());
  const auto progress = VERIFY_RESULT(ReadOnlineSchemaChangeProgress(
      VERIFY_RESULT(GetOnlineSchemaChangeTables(
          table_ids.source_leaves, SkipMissingOnlineSchemaChangeTables::kTrue)),
      pg_job_id));
  status->set_rows_done(progress.rows_done);
  status->set_tablets_done(progress.tablets_done);
  status->set_tablets_total(progress.tablets_total);
  return Status::OK();
}

Result<std::vector<scoped_refptr<TableInfo>>> CatalogManager::GetOnlineSchemaChangeTables(
    const std::vector<TableId>& table_ids, SkipMissingOnlineSchemaChangeTables skip_missing) {
  std::vector<scoped_refptr<TableInfo>> tables;
  tables.reserve(table_ids.size());
  SharedLock lock(mutex_);
  for (const auto& table_id : table_ids) {
    auto table = FindTableByIdUnlocked(table_id, /* include_deleted */ false);
    if (table.ok()) {
      tables.push_back(std::move(*table));
    } else if (skip_missing) {
      LOG(INFO) << "Skipping dropped table " << table_id << ": " << table.status();
    } else {
      return table.status().CloneAndPrepend("Online schema change table is missing");
    }
  }
  return tables;
}

std::vector<scoped_refptr<TableInfo>> CatalogManager::GetOnlineSchemaChangePinnedTables(
    const scoped_refptr<TableInfo>& target) {
  std::vector<TableId> index_ids;
  {
    auto l = target->LockForRead();
    for (const auto& index_info : l->pb.indexes()) {
      index_ids.push_back(index_info.table_id());
    }
  }
  // GetTableInfo takes the catalog manager lock, so it must not run under the table lock.
  std::vector<scoped_refptr<TableInfo>> tables{target};
  for (const auto& index_id : index_ids) {
    if (auto index = GetTableInfo(index_id)) {
      tables.push_back(std::move(index));
    }
  }
  return tables;
}

Status CatalogManager::PinOnlineSchemaChangeTargetDeleteMarkers(
    const scoped_refptr<TableInfo>& target, int64_t pg_job_id, const LeaderEpoch& epoch) {
  for (const auto& table : GetOnlineSchemaChangePinnedTables(target)) {
    bool needs_alter = false;
    {
      auto l = table->LockForWrite();
      auto& pb = l.mutable_data()->pb;
      if (pb.has_table_backfill_pin_job_id() && pb.table_backfill_pin_job_id() == pg_job_id) {
        continue;
      }
      if (pb.schema().table_properties().retain_delete_markers()) {
        // In practice an index whose CREATE INDEX backfill has returned to the client but whose
        // AsyncBackfillDone has not cleared the property yet. Taking it over would let that
        // AsyncBackfillDone clear it under this backfill.
        return STATUS_FORMAT(
            TryAgain,
            "Table $0 still has delete-marker retention held by another backfill; retry the "
            "online schema change once that backfill has finished finalizing.",
            table->ToString());
      }
      pb.mutable_schema()->mutable_table_properties()->set_retain_delete_markers(true);
      pb.set_table_backfill_pin_job_id(pg_job_id);
      // TableProperties::operator== ignores retain_delete_markers, so the version bump is what
      // makes the alter reach the tablets.
      pb.set_version(pb.version() + 1);
      pb.set_updates_only_index_permissions(false);
      l.mutable_data()->set_state(
          SysTablesEntryPB::ALTERING,
          Format("Retain delete markers for online schema change job $0", pg_job_id));
      RETURN_NOT_OK_PREPEND(
          sys_catalog_->Upsert(epoch, table),
          "Failed to persist retain_delete_markers on the target.");
      l.Commit();
      needs_alter = true;
    }
    if (needs_alter) {
      RETURN_NOT_OK(SendAlterTableRequest(table, epoch));
      LOG(INFO) << "Pinned delete-marker retention for online schema change job " << pg_job_id
                << " on " << table->ToString();
    }
  }
  return Status::OK();
}

Status CatalogManager::UnpinOnlineSchemaChangeTargetDeleteMarkers(
    const scoped_refptr<TableInfo>& target, int64_t pg_job_id, const LeaderEpoch& epoch) {
  for (const auto& table : GetOnlineSchemaChangePinnedTables(target)) {
    {
      auto l = table->LockForWrite();
      auto& pb = l.mutable_data()->pb;
      if (!pb.has_table_backfill_pin_job_id() ||
          pb.table_backfill_pin_job_id() != pg_job_id) {
        continue;
      }
      pb.clear_table_backfill_pin_job_id();
      pb.mutable_schema()->mutable_table_properties()->set_retain_delete_markers(false);
      // No version bump: the BACKFILL_DONE op below carries the clear to the tablets.
      RETURN_NOT_OK_PREPEND(
          sys_catalog_->Upsert(epoch, table),
          "Failed to persist cleared retain_delete_markers on the target.");
      l.Commit();
    }

    for (const auto& tablet : VERIFY_RESULT(table->GetTablets())) {
      // A zero birth time leaves the one SetOnlineSchemaChangeTargetIndexBirthTime sent in place.
      auto call = std::make_shared<AsyncBackfillDone>(
          master_, AsyncTaskPool(), tablet, table->id(), epoch, /* birth_time = */ 0);
      // The task removes itself from the tablet's table. A vector index has no tablets of its own,
      // so registering the task on the index would leave it there for good.
      tablet->table()->AddTask(call);
      RETURN_NOT_OK_PREPEND(
          ScheduleTask(call), "Failed to send mark-backfill-done to the target.");
    }
    LOG(INFO) << "Released delete-marker retention pin of online schema change job " << pg_job_id
              << " on " << table->ToString();
  }
  return Status::OK();
}

Status CatalogManager::SetOnlineSchemaChangeTargetIndexBirthTime(
    const scoped_refptr<TableInfo>& target, int64_t pg_job_id, const LeaderEpoch& epoch,
    HybridTime birth_time) {
  SCHECK(birth_time.is_valid(), InvalidArgument, "Invalid birth time");
  const uint64_t birth = birth_time.ToUint64();
  for (const auto& table : GetOnlineSchemaChangePinnedTables(target)) {
    {
      auto l = table->LockForWrite();
      auto& pb = l.mutable_data()->pb;
      if (!pb.has_index_info() || !pb.has_table_backfill_pin_job_id() ||
          pb.table_backfill_pin_job_id() != pg_job_id) {
        continue;
      }
      if (pb.index_info().birth_time() != birth) {
        pb.mutable_index_info()->set_birth_time(birth);
        RETURN_NOT_OK_PREPEND(
            sys_catalog_->Upsert(epoch, table),
            "Failed to persist the birth time of an online schema change target index.");
        l.Commit();
      }
    }

    // The op that finalizes a nonconcurrently built index sets the birth time and leaves
    // retain_delete_markers alone, unlike BACKFILL_DONE.
    for (const auto& tablet : VERIFY_RESULT(table->GetTablets())) {
      auto call = std::make_shared<AsyncMarkNonConcurrentIndexDone>(
          master_, AsyncTaskPool(), tablet, table->id(), epoch, birth);
      tablet->table()->AddTask(call);
      RETURN_NOT_OK_PREPEND(
          ScheduleTask(call), "Failed to send the birth time to an online schema change target.");
    }
  }
  return Status::OK();
}

Status CatalogManager::UnpinOnlineSchemaChangeTargetDeleteMarkers(
    const std::vector<TableId>& target_ids, int64_t pg_job_id, const LeaderEpoch& epoch) {
  Status result;
  for (const auto& target : VERIFY_RESULT(
           GetOnlineSchemaChangeTables(target_ids, SkipMissingOnlineSchemaChangeTables::kTrue))) {
    auto s = UnpinOnlineSchemaChangeTargetDeleteMarkers(target, pg_job_id, epoch);
    if (!s.ok()) {
      LOG(WARNING)
          << "Failed to release the delete-marker retention pin of online schema change job "
          << pg_job_id << " on " << target->ToString() << ": " << s;
      if (result.ok()) {
        result = s;
      }
    }
  }
  return result;
}

Status CatalogManager::SetOnlineSchemaChangeSourceRoot(
    const scoped_refptr<TableInfo>& table, const TableId& source_root_id,
    const LeaderEpoch& epoch) {
  auto l = table->LockForWrite();
  auto& pb = l.mutable_data()->pb;
  if (pb.table_backfill_source_root_id() == source_root_id) {
    return Status::OK();
  }
  pb.set_table_backfill_source_root_id(source_root_id);
  RETURN_NOT_OK_PREPEND(
      sys_catalog_->Upsert(epoch, table),
      "Failed to persist the online schema change source root.");
  l.Commit();
  return Status::OK();
}

Status CatalogManager::MarkIndexInfoFromTableForDeletion(
    const TableId& indexed_table_id, const TableId& index_table_id, bool multi_stage,
    const LeaderEpoch& epoch,
    DeleteTableResponsePB* resp,
    DeleteTableOperation* op,
    const NamespaceInfoPtr& ns_info) {
  LOG(INFO) << "MarkIndexInfoFromTableForDeletion table " << indexed_table_id
            << " index " << index_table_id << " multi_stage=" << multi_stage;
  // Lookup the indexed table and verify if it exists.
  TableInfoPtr indexed_table;
  // If op is not null, then this function is called as a part of manipulation over
  // multiple tables. So all those tables should be already collected into op->data_map.
  if (op) {
    // The indexed table is missing from the map when it was deleted and removed from memory before
    // this index. There is no index info left to update then.
    auto it = op->data_map.find(indexed_table_id);
    if (it != op->data_map.end()) {
      indexed_table = it->second.table_info_with_write_lock.info;
    }
  } else {
    indexed_table = GetTableInfo(indexed_table_id);
  }

  if (indexed_table == nullptr) {
    LOG(WARNING) << "Indexed table " << indexed_table_id << " for index "
                 << index_table_id << " not found";
    return Status::OK();
  }

  if (resp) {
    auto* resp_indexed_table = resp->mutable_indexed_table();
    resp_indexed_table->mutable_namespace_()->set_name(ns_info->name());
    resp_indexed_table->mutable_namespace_()->set_id(ns_info->id());
    resp_indexed_table->set_table_name(indexed_table->name());
    resp_indexed_table->set_table_id(indexed_table_id);
  }
  if (multi_stage) {
    RSTATUS_DCHECK(!op, InvalidArgument, "op is set");
    RETURN_NOT_OK(MultiStageAlterTable::UpdateIndexPermission(
        this, indexed_table,
        {{index_table_id, IndexPermissions::INDEX_PERM_WRITE_AND_DELETE_WHILE_REMOVING}}, epoch));

    // Actual Deletion of the index info will happen asynchronously after all the
    // tablets move to the new IndexPermission of DELETE_ONLY_WHILE_REMOVING.
    RETURN_NOT_OK(SendAlterTableRequest(indexed_table, epoch));
    return Status::OK();
  }

  RSTATUS_DCHECK(op, InvalidArgument, "op is not set");
  return DeleteIndexInfoFromTable(indexed_table_id, index_table_id, op);
}

Status CatalogManager::DeleteIndexInfoFromTable(
    const TableId& indexed_table_id, const TableId& index_table_id, DeleteTableOperation* op) {
  LOG(INFO) << "DeleteIndexInfoFromTable table " << indexed_table_id << " index " << index_table_id;
  // This function is called as a part of manipulation over multiple tables. So all those tables
  // should be already collected into op->data_map.
  auto it = op->data_map.find(indexed_table_id);
  if (it == op->data_map.end()) {
    LOG(WARNING) << "Indexed table " << indexed_table_id << " for index " << index_table_id
                 << " not found";
    return Status::OK();
  }
  auto& l = it->second.table_info_with_write_lock.lock;
  if (l->started_deleting()) {
    LOG(INFO) << "Indexed table " << indexed_table_id << " for index " << index_table_id
              << " is already being deleted, not updating its index info";
    return Status::OK();
  }
  auto& indexed_table_data = *l.mutable_data();

  // Heed issue #6233.
  if (!l->pb.has_fully_applied_schema()) {
    MultiStageAlterTable::CopySchemaDetailsToFullyApplied(&indexed_table_data.pb);
    VLOG(1) << "Copied schema details to fully applied for indexed table " << indexed_table_id;
  }
  auto *indexes = indexed_table_data.pb.mutable_indexes();
  for (int i = 0; i < indexes->size(); i++) {
    if (indexes->Get(i).table_id() == index_table_id) {

      indexes->DeleteSubrange(i, 1);

      indexed_table_data.pb.set_version(indexed_table_data.pb.version() + 1);
      // TODO(Amit) : Is this compatible with the previous version?
      indexed_table_data.pb.set_updates_only_index_permissions(false);
      indexed_table_data.set_state(
          SysTablesEntryPB::ALTERING,
          Format("Delete index info version=$0 ts=$1",
                 indexed_table_data.pb.version(), LocalTimeAsString()));

      // The indexed table is written to the sys catalog together with the index being deleted. Its
      // in-memory state is committed and its tablets are told about the new schema version once
      // that write succeeds.
      op->altered_indexed_table = &it->second.table_info_with_write_lock;
      VLOG(1) << "Deleted index info from table " << indexed_table_id << " for index "
              << index_table_id;
      return Status::OK();
    }
  }

  LOG(WARNING) << "Index " << index_table_id << " not found in indexed table " << indexed_table_id;
  return Status::OK();
}

Status CatalogManager::GetObjectLockStatus(
    const GetObjectLockStatusRequestPB* req, GetObjectLockStatusResponsePB* resp) {
  std::shared_ptr<tserver::TSLocalLockManager> local_lock_manager;
  {
    SCOPED_LEADER_SHARED_LOCK(l, this);
    if (!l.IsInitializedAndIsLeader()) {
      return STATUS(IllegalState, "Fail to get object lock status, master is not the leader");
    }
    local_lock_manager = object_lock_info_manager_->ts_local_lock_manager();
  }
  local_lock_manager->PopulateObjectLocks(resp->mutable_object_lock_infos());
  VLOG(3) << "GetObjectLockStatus: " << resp->ShortDebugString();
  return Status::OK();
}

void CatalogManager::AcquireObjectLocksGlobal(
    const AcquireObjectLocksGlobalRequestPB* req, AcquireObjectLocksGlobalResponsePB* resp,
    rpc::RpcContext rpc) {
  object_lock_info_manager_->LockObject(*req, *resp, std::move(rpc));
}

void CatalogManager::ReleaseObjectLocksGlobal(
    const ReleaseObjectLocksGlobalRequestPB* req, ReleaseObjectLocksGlobalResponsePB* resp,
    rpc::RpcContext rpc) {
  object_lock_info_manager_->UnlockObject(*req, *resp, std::move(rpc));
}

void CatalogManager::WaitForLockersMultipleGlobal(
    const WaitForLockersMultipleGlobalRequestPB* req,
    WaitForLockersMultipleGlobalResponsePB* resp,
    rpc::RpcContext rpc) {
  object_lock_info_manager_->WaitForLockersMultipleGlobal(*req, *resp, std::move(rpc));
}

Status CatalogManager::GetIndexBackfillProgress(const GetIndexBackfillProgressRequestPB* req,
                                                GetIndexBackfillProgressResponsePB* resp,
                                                rpc::RpcContext* rpc) {
  VLOG(1) << "Get Index Backfill Progress request " << req->ShortDebugString();

  // Note: the caller expects the ordering of the indexes in the response PB to be the
  // same as that in the request PB.
  for (const auto& index_id : req->index_ids()) {
    // Retrieve the number of rows read from base table and the number of rows inserted in the index
    // by the backfill job. For active jobs, we get these values from the BackfillJobPB. If an
    // active job is not found, we get these values from the IndexInfoPB.
    // We are safe from concurrency issues when reading the backfill state and
    // the index info's num_rows_processed because the updation for these two fields happens
    // within the same LockForWrite in BackfillTable::MarkIndexesAsDesired.
    auto index_table = GetTableInfo(index_id);
    if (index_table == nullptr) {
      LOG_WITH_FUNC(INFO) << "Requested Index " << index_id << " not found";
      resp->add_num_rows_read_from_table_for_backfill(UINT64_MAX);
      resp->add_num_rows_backfilled_in_index(-1.0);
      continue;
    }

    // Get indexed table's TableInfo.
    auto indexed_table = GetTableInfo(index_table->indexed_table_id());
    if (indexed_table == nullptr) {
      LOG_WITH_FUNC(INFO) << "Indexed table for requested index " << index_id << " not found";
      resp->add_num_rows_read_from_table_for_backfill(UINT64_MAX);
      resp->add_num_rows_backfilled_in_index(-1.0);
      continue;
    }

    auto l = indexed_table->LockForRead();
    if (l->pb.backfill_jobs_size() >= 1) {
      // Currently we do not support multiple backfill jobs, so there can only be one outstanding
      // backfill job. So the first (and only) backfill job at the 0th index is the only
      // live job we need to look at.
      DCHECK_EQ(l->pb.backfill_jobs_size(), 1) << "Expected 1 in-progress backfill job. "
          "Found: " << l->pb.backfill_jobs_size();
      // Check if the desired index is being backfilled by the live backfill job.
      const auto& backfill_job = l->pb.backfill_jobs(0);
      if (backfill_job.backfill_state().find(index_id) != backfill_job.backfill_state().end()) {
        resp->add_num_rows_read_from_table_for_backfill(
            backfill_job.num_rows_read_from_table_for_backfill());
        // If the index is part of this backfill job, get the desired information from the
        // backfill job, else get it from the IndexInfoPB.
        if (backfill_job.num_rows_backfilled_in_index().find(index_id) !=
            backfill_job.num_rows_backfilled_in_index().end()) {
          resp->add_num_rows_backfilled_in_index(
            backfill_job.num_rows_backfilled_in_index().at(index_id));
        } else {
          // In case of rolling upgrade, an older tserver may not include
          // num_rows_backfilled_in_index in its response. We report 0 in this case, so index
          // reltuples may be inaccurate.
          resp->add_num_rows_backfilled_in_index(0.0);
        }
        continue;
      }
    }

    // Find the desired index's IndexInfoPB from the indexed table's TableInfo.
    for (const auto& index_info_pb : l->pb.indexes()) {
      if (index_info_pb.table_id() == index_id) {
        resp->add_num_rows_read_from_table_for_backfill(
            index_info_pb.num_rows_read_from_table_for_backfill());
        resp->add_num_rows_backfilled_in_index(index_info_pb.num_rows_backfilled_in_index());
        break;
      }
    }
  }

  return Status::OK();
}

Status CatalogManager::ScheduleDeleteTable(
    const scoped_refptr<TableInfo>& table, const LeaderEpoch& epoch) {
  auto delete_table = [this, table, epoch]() {
    DeleteTableRequestPB del_tbl_req;
    DeleteTableResponsePB del_tbl_resp;
    del_tbl_req.mutable_table()->set_table_name(table->name());
    del_tbl_req.mutable_table()->set_table_id(table->id());

    WARN_NOT_OK(DeleteTable(&del_tbl_req, &del_tbl_resp, nullptr, epoch), "Failed to delete table");
  };
  const auto delay_ms = FLAGS_TEST_delay_delete_txn_table_with_missing_tablespace_ms;
  if (delay_ms <= 0) {
    return background_tasks_thread_pool_->SubmitFunc(std::move(delete_table));
  }
  // Wait on a reactor timer, not on a pool worker: the pool also runs YSQL DDL verification.
  return ResultToStatus(master_->messenger()->ScheduleOnReactor(
      [this, delete_table](const Status& status) {
        if (status.ok()) {
          WARN_NOT_OK(background_tasks_thread_pool_->SubmitFunc(delete_table),
                      "Failed to schedule delete table");
        }
      },
      MonoDelta::FromMilliseconds(delay_ms), SOURCE_LOCATION()));
}

Status CatalogManager::DeleteTable(
    const DeleteTableRequestPB* req, DeleteTableResponsePB* resp, rpc::RpcContext* rpc,
    const LeaderEpoch& epoch) {
  LOG(INFO) << "Servicing DeleteTable request from " << RequestorString(rpc) << ": "
            << req->ShortDebugString();

  scoped_refptr<TableInfo> table = VERIFY_RESULT(FindTable(req->table()));

  if (PREDICT_FALSE(FLAGS_TEST_keep_docdb_table_on_ysql_drop_table) &&
      table->GetTableType() == PGSQL_TABLE_TYPE) {
    return Status::OK();
  }

  if (table->IgnoreHideRequest()) {
    return Status::OK();
  }

  // For now, only disable dropping YCQL tables under xCluster replication.
  bool result =
      table->GetTableType() == YQL_TABLE_TYPE && xcluster_manager_->IsTableReplicated(table->id());
  if (!FLAGS_enable_delete_truncate_xcluster_replicated_table && result) {
    return STATUS(NotSupported,
                  "Cannot delete a table in replication.",
                  req->ShortDebugString(),
                  MasterError(MasterErrorPB::INVALID_REQUEST));
  }

  if (req->ysql_yb_ddl_rollback_enabled()) {
    DCHECK(req->has_transaction());
    DCHECK(req->transaction().has_transaction_id());
  }

  if (req->is_index_table()) {
    TRACE("Looking up index");
    TableId table_id = table->id();
    resp->set_table_id(table_id);
    TableId indexed_table_id;
    bool is_transactional = false;
    TableType index_table_type;
    {
      auto l = table->LockForRead();
      indexed_table_id = GetIndexedTableId(l->pb);
      is_transactional = l->schema().table_properties().is_transactional();
      index_table_type = l->table_type();
    }
    auto indexed_table = GetTableInfo(indexed_table_id);
    bool is_pg_table =
        indexed_table != nullptr && indexed_table->GetTableType() == PGSQL_TABLE_TYPE;
    bool is_non_pg_table =
        indexed_table != nullptr && indexed_table->GetTableType() != PGSQL_TABLE_TYPE;
    if (is_non_pg_table && IsIndexBackfillEnabled(index_table_type, is_transactional)) {
      return MarkIndexInfoFromTableForDeletion(
          indexed_table_id, table_id, /*multi_stage=*/true, epoch, resp, /*op=*/nullptr,
          VERIFY_RESULT(FindNamespaceById(indexed_table->namespace_id())));
    } else if (is_pg_table && req->ysql_yb_ddl_rollback_enabled()) {
      // If DDL Rollback is enabled, we will not delete the index now, but merely mark it for
      // deletion when the transaction commits. Thus set the response fields required by the client
      // right away.
      auto ns_info = VERIFY_RESULT(FindNamespaceById(indexed_table->namespace_id()));
      auto* resp_indexed_table = resp->mutable_indexed_table();
      resp_indexed_table->mutable_namespace_()->set_name(ns_info->name());
      resp_indexed_table->mutable_namespace_()->set_id(ns_info->id());
      resp_indexed_table->set_table_name(indexed_table->name());
      resp_indexed_table->set_table_id(indexed_table_id);
    }
  }

  // Check whether DDL rollback is enabled.
  if (req->ysql_yb_ddl_rollback_enabled() && req->has_transaction() &&
      table->GetTableType() == PGSQL_TABLE_TYPE) {
    bool ysql_txn_verifier_state_present = false;
    auto l = table->LockForWrite();
    if (l->has_ysql_ddl_txn_verifier_state()) {
      DCHECK(!l->pb_transaction_id().empty());

      // If the table is already undergoing DDL transaction verification as part of a different
      // transaction then fail this request.
      if (l->pb_transaction_id() != req->transaction().transaction_id()) {
        auto txn_meta = VERIFY_RESULT(TransactionMetadata::FromPB(l->pb.transaction()));
        auto req_txn_meta = VERIFY_RESULT(TransactionMetadata::FromPB(req->transaction()));
        RETURN_NOT_OK(TriggerDdlVerificationIfNeeded(txn_meta, epoch));
        return STATUS_EC_FORMAT(TryAgain,
            MasterError(MasterErrorPB::TABLE_SCHEMA_CHANGE_IN_PROGRESS),
            "DDL transaction $0 cannot continue as table $1 is undergoing DDL transaction "
            "verification for $2", req_txn_meta.transaction_id, table->name(),
            txn_meta.transaction_id);
      }
      // This DROP operation is part of a DDL transaction that has already made changes
      // to this table.
      ysql_txn_verifier_state_present = true;
    }

    // Setup a background task. It monitors the YSQL transaction. If it commits, the task drops
    // the table. Otherwise it removes the deletion marker in the ysql_ddl_txn_verifier_state.
    // Note that we could ideally drop this table right now if it was created in the same
    // transaction, as we are sure that this table will be dropped whether the transaction commits
    // or aborts. However, in cases where a table could be deleted and re-created multiple times in
    // an alter operation, that would abort the DDL transaction operating on it. Hence we do not
    // perform the actual deletion until commit.
    TransactionMetadata txn;
    auto& pb = l.mutable_data()->pb;
    uint32_t active_sub_transaction_id = req->sub_transaction_id();
    // Add a new ysql_ddl_txn_verifier_state if:
    // 1. None exists
    // 2. The sub_transaction_id of the last state is different from the one given in the
    // request.
    if (!l->has_ysql_ddl_txn_verifier_state() ||
        (req->has_sub_transaction_id() &&
         l->ysql_ddl_txn_verifier_state_last().sub_transaction_id() != active_sub_transaction_id)) {
      pb.mutable_transaction()->CopyFrom(req->transaction());
      txn = VERIFY_RESULT(TransactionMetadata::FromPB(req->transaction()));
      RSTATUS_DCHECK(!txn.status_tablet.empty(), Corruption, "Given incomplete Transaction");
      pb.add_ysql_ddl_txn_verifier_state();
    }

    const int ysql_ddl_txn_verifier_state_size = pb.ysql_ddl_txn_verifier_state_size();
    RSTATUS_DCHECK_GE(
        ysql_ddl_txn_verifier_state_size, 1, Corruption,
        "ysql_ddl_txn_verifier_state_size is unexpectedly empty");
    pb.mutable_ysql_ddl_txn_verifier_state(ysql_ddl_txn_verifier_state_size - 1)
        ->set_contains_drop_table_op(true);
    if (req->has_sub_transaction_id()) {
      pb.mutable_ysql_ddl_txn_verifier_state(ysql_ddl_txn_verifier_state_size - 1)
          ->set_sub_transaction_id(active_sub_transaction_id);
    }
    // Upsert to sys_catalog.
    RETURN_NOT_OK(sys_catalog_->Upsert(epoch, table));
    // Update the in-memory state.
    TRACE("Committing in-memory state as part of DeleteTable operation");
    VLOG_WITH_FUNC(3) << "SysCatalogPB for Table id: " << table->id()
                      << ", name: " << table->name()
                      << " after the DeleteTable operation is: " << pb.DebugString();
    l.Commit();
    if (!ysql_txn_verifier_state_present) {
      RETURN_NOT_OK(ScheduleYsqlTxnVerification(table, txn, epoch));
    }
    return Status::OK();
  }

  return DeleteTableInternal(req, resp, rpc, epoch);
}

// Delete a Table
//  - Update the table state to "DELETING".
//  - Issue DeleteTablet tasks to all said tablets.
//  - Update all the underlying tablet states as "DELETED".
//
// This order of events can help us guarantee that:
//  - If a table is DELETING/DELETED, we do not add further tasks to it.
//  - A DeleteTable is done when a table is either DELETING or DELETED and has no running tasks.
//  - If a table is DELETING and it has no tasks on it, then it is safe to mark DELETED.
//
// We are lazy about deletions.
//
// IMPORTANT: If modifying, consider updating DeleteYsqlDBTables(), the bulk deletion API.
Status CatalogManager::DeleteTableInternal(
    const DeleteTableRequestPB* req, DeleteTableResponsePB* resp, rpc::RpcContext* rpc,
    const LeaderEpoch& epoch) {
  auto table = VERIFY_RESULT(FindTable(req->table()));
  auto ns_info = VERIFY_RESULT(FindNamespaceById(table->namespace_id()));
  if (table->IgnoreHideRequest()) {
    return Status::OK();
  }

  auto schedules_to_tables_map = VERIFY_RESULT(
      master_->snapshot_coordinator().MakeSnapshotSchedulesToObjectIdsMap(SysRowEntryType::TABLE));

  DeleteTableOperation op;
  RETURN_NOT_OK(DeleteTableInMemory(req->table(), req->is_index_table(),
                                    true /* update_indexed_table */, schedules_to_tables_map, epoch,
                                    &op, resp, rpc, ns_info));
  RETURN_NOT_OK(PersistDeleteTableOperation(epoch, op, resp));
  auto& tables = op.tables;

  std::unordered_set<TableId> sys_table_ids;
  std::unordered_set<TableId> deleted_table_ids;
  std::unordered_set<TableId> non_retained_cdcsdk_deleted_table_ids;
  for (auto& deleting_table : tables) {
    deleted_table_ids.insert(deleting_table.table_info_with_write_lock->id());
    if (deleting_table.table_info_with_write_lock->is_system()) {
      sys_table_ids.insert(deleting_table.table_info_with_write_lock->id());
    }
    if (!deleting_table.delete_retainer.active_cdcsdk) {
      non_retained_cdcsdk_deleted_table_ids.insert(
          deleting_table.table_info_with_write_lock->id());
    }
  }

  // The deletion is persisted and committed, so a failure from here on is not rolled back. A
  // failed alter of the indexed table or a failure to delete the tablets of a table is returned
  // at the end, after the steps below have run.
  Status post_persist_status;
  if (op.altered_indexed_table) {
    post_persist_status = SendAlterTableRequest(op.altered_indexed_table->info, epoch);
    if (!post_persist_status.ok()) {
      post_persist_status = post_persist_status.CloneAndPrepend(
          "An error occurred while sending alter table request");
      LOG(WARNING) << post_persist_status;
    }
  }

  bool TEST_fail = false;
  TEST_SYNC_POINT_CALLBACK("DeleteTableInternal::FailAfterTableMarkedInSysCatalog", &TEST_fail);
  SCHECK(!TEST_fail, IllegalState, "Failing for TESTING");

  // table_id for the requested table will be added to the end of the response.
  RSTATUS_DCHECK_GE(resp->deleted_table_ids_size(), 1, IllegalState,
      "DeleteTableInMemory expected to add the index id to resp");

  RETURN_NOT_OK(xcluster_manager_->RemoveDroppedTablesOnConsumer(deleted_table_ids, epoch));

  if (PREDICT_FALSE(FLAGS_catalog_manager_inject_latency_in_delete_table_ms > 0)) {
    LOG(INFO) << "Sleeping in CatalogManager::DeleteTable for " <<
        FLAGS_catalog_manager_inject_latency_in_delete_table_ms << " ms";
    SleepFor(MonoDelta::FromMilliseconds(FLAGS_catalog_manager_inject_latency_in_delete_table_ms));
  }

  // Update the internal table maps. Exclude Postgres tables which are not in the name map.
  // Also exclude hidden tables, that were already removed from this map.
  if (std::any_of(tables.begin(), tables.end(), [](auto& t) { return t.remove_from_name_map; })) {
    TRACE("Removing tables from by-name map");
    vector<TableId> removed_ycql_tables;
    {
      LockGuard lock(mutex_);
      for (const auto& table : tables) {
        if (table.remove_from_name_map) {
          TableInfoByNameMap::key_type key = {
              table.table_info_with_write_lock->namespace_id(),
              table.table_info_with_write_lock->name()};
          if (table_names_map_.erase(key) != 1) {
            LOG(WARNING) << "Could not remove table from map: " << key.first << "." << key.second;
          }

          // Keep track of deleted ycql tables.
          if (IsYcqlTable(*table.table_info_with_write_lock)) {
            removed_ycql_tables.push_back(table.table_info_with_write_lock->id());
          }
        }
      }
      // We commit another map to increment its version and reset cache.
      // Since table_name_map_ does not have version.
      tables_.Commit();
    }
    if (!removed_ycql_tables.empty()) {
      // Also remove from the system.partitions table.
      GetYqlPartitionsVtable().RemoveFromCache(removed_ycql_tables);
    }
  }

  for (const auto& table : tables) {
    LOG(INFO) << "Deleting table: " << table.ToString();

    // Don't stop on a failure as nothing retries the remaining tables -- their tablets
    // would keep running and the DDL verification would never complete (#37744).
    auto status = DeleteOrHideTablets(table, epoch);

    std::pair<const TableInfo*, Status*> sync_point_arg {
        table.table_info_with_write_lock.info.get(), &status };
    TEST_SYNC_POINT_CALLBACK("DeleteTableInternal::AfterDeleteOrHideTablets", &sync_point_arg);

    if (!status.ok()) {
      status = status.CloneAndPrepend(
          Format("Failed to delete or hide tablets of $0", table.ToString()));
      LOG(WARNING) << status;
      if (post_persist_status.ok()) {
        post_persist_status = std::move(status);
      }
    }
  }

  // The catalog manager's background task removes the tables from such streams' metadata. Note that
  // the streams associated with the cdcsdk_cleanup_table_ids are not being dropped.
  //
  // When enable_table_rewrite_for_cdcsdk_table is set, tables retained as hidden for CDCSDK logical
  // replication streams are removed from the stream metadata later by CleanupHiddenTables, once all
  // their tablets are deleted. Tables that are not retained for CDCSDK (e.g. tables that are part
  // of only gRPC streams) are deleted immediately, so they must be removed from the stream metadata
  // here. When the flag is unset, all dropped tables are cleaned up from stream metadata here.
  const auto& cdcsdk_cleanup_table_ids = FLAGS_enable_table_rewrite_for_cdcsdk_table
                                             ? non_retained_cdcsdk_deleted_table_ids
                                             : deleted_table_ids;
  if (!cdcsdk_cleanup_table_ids.empty()) {
    if (FLAGS_cdcsdk_use_dropped_table_list_for_cleanup) {
      RETURN_NOT_OK(HandleDroppedTablesForCDCSDKStreams(cdcsdk_cleanup_table_ids));
    } else {
      RETURN_NOT_OK(DropCDCSDKStreams(cdcsdk_cleanup_table_ids));
    }
  }

  // If there are any permissions granted on this table find them and delete them. This is necessary
  // because we keep track of the permissions based on the canonical resource name which is a
  // combination of the keyspace and table names, so if another table with the same name is created
  // (in the same keyspace where the previous one existed), and the permissions were not deleted at
  // the time of the previous table deletion, then the permissions that existed for the previous
  // table will automatically be granted to the new table even though this wasn't the intention.
  string canonical_resource = get_canonical_table(req->table().namespace_().name(),
                                                  req->table().table_name());
  RETURN_NOT_OK(permissions_manager_->RemoveAllPermissionsForResource(canonical_resource, resp));

  // Remove the system tables from system catalog.
  if (!sys_table_ids.empty()) {
    // We do not expect system tables deletion during initial snapshot forming.
    DCHECK(!initial_snapshot_writer_);

    TRACE("Sending system table delete RPCs");
    for (auto& table_id : sys_table_ids) {
      // "sys_catalog_->DeleteYsqlSystemTable(table_id)" won't work here
      // as it only acts on the leader.
      tablet::ChangeMetadataRequestPB change_req;
      change_req.set_tablet_id(kSysCatalogTabletId);
      change_req.set_remove_table_id(table_id);
      RETURN_NOT_OK(tablet::SyncReplicateChangeMetadataOperation(
          &change_req, sys_catalog_->tablet_peer().get(), leader_ready_term()));
    }
  } else {
    TRACE("No system tables to delete");
  }

  if (post_persist_status.ok()) {
    LOG(INFO) << "Successfully initiated deletion of "
              << (req->is_index_table() ? "index" : "table") << " with "
              << req->table().DebugString() << " per request from " << RequestorString(rpc);
  }

  TEST_SYNC_POINT("DeleteTableInternal::End");

  // Asynchronously cleans up the final memory traces of the deleted database.
  background_tasks_->Wake();
  return CheckIfNoLongerLeaderAndSetupError(post_persist_status, resp);
}

Status CatalogManager::DeleteTableInMemoryAcquireLocks(
    const scoped_refptr<master::TableInfo>& table,
    bool is_index_table,
    bool update_indexed_table,
    const SnapshotSchedulesToObjectIdsMap& schedules_to_tables_map,
    std::map<TableId, DeletingTableData>* data_map) {
  data_map->emplace(table->id(), DeletingTableData(table));
  {
    if (is_index_table) {
      auto indexed_table_id = GetIndexedTableId(table->LockForRead()->pb);
      auto indexed_table = GetTableInfo(indexed_table_id);
      if (indexed_table && update_indexed_table) {
        // We only need to lock indexed_table when we need to update it to
        // indicate that this index is gone.
        data_map->emplace(indexed_table_id, DeletingTableData(indexed_table));
      }
    } else {
      // For regular table, we need to lock all of its indexes.
      TableIdentifierPB index_identifier;
      std::vector<TableId> index_table_ids;
      {
        auto lock = table->LockForRead();
        index_table_ids.reserve(lock->pb.indexes().size());
        for (const auto& index : lock->pb.indexes()) {
          index_table_ids.push_back(index.table_id());
        }
      }
      for (const auto& table_id : index_table_ids) {
        index_identifier.set_table_id(table_id);
        auto index_result = FindTable(index_identifier);
        if (VERIFY_RESULT(DoesTableExist(index_result))) {
          auto index_table = std::move(*index_result);
          data_map->emplace(table_id, DeletingTableData(index_table));
        }
      }
    }
  }

  for (auto& [_, data] : *data_map) {
    data.delete_retainer = VERIFY_RESULT(GetDeleteRetainerInfoForTableDrop(
        *data.table_info_with_write_lock.info, schedules_to_tables_map));
  }

  // Lock the table and indexes in the order of their table_ids.
  for (auto& [_, data] : *data_map) {
    data.table_info_with_write_lock.Lock();
  }
  return Status::OK();
}

Status CatalogManager::DeleteTableInMemory(
    const TableIdentifierPB& table_identifier, const bool is_index_table,
    const bool update_indexed_table, const SnapshotSchedulesToObjectIdsMap& schedules_to_tables_map,
    const LeaderEpoch& epoch, DeleteTableOperation* op, DeleteTableResponsePB* resp,
    rpc::RpcContext* rpc,
    const NamespaceInfoPtr& ns_info) {
  // TODO(NIC): How to handle a DeleteTable request when the namespace is being deleted?
  const char* const object_type = is_index_table ? "index" : "table";
  const bool cascade_delete_index = is_index_table && !update_indexed_table;
  // The call for the requested table takes the write locks of all the tables involved. The calls
  // for the indexes deleted along with it find their tables already locked in op->data_map.
  const bool is_requested_table = op->data_map.empty();

  VLOG_WITH_PREFIX_AND_FUNC(1) << YB_STRUCT_TO_STRING(
      table_identifier, is_index_table, update_indexed_table) << "\n" << GetStackTrace();

  // Lookup the table and verify if it exists.
  TRACE(Format("Looking up $0", object_type));
  TableInfoPtr table;
  if (!is_requested_table && table_identifier.has_table_id()) {
    auto it = op->data_map.find(table_identifier.table_id());
    if (it != op->data_map.end()) {
      table = it->second.table_info_with_write_lock.info;
    }
  } else {
    DCHECK(is_requested_table)
        << "It is expected that table identifier has table id when manipulating over multiple "
           "tables";
    auto table_result = FindTable(table_identifier);
    if (VERIFY_RESULT(DoesTableExist(table_result))) {
      table = std::move(*table_result);
    }
  }
  if (!table) {
    if (cascade_delete_index) {
      LOG(WARNING) << "Index " << AsString(table_identifier) << " not found";
      return Status::OK();
    }
    return STATUS_EC_FORMAT(
        NotFound, MasterError(MasterErrorPB::OBJECT_NOT_FOUND),
        "Table $0 not found", table_identifier);
  }

  if (table->GetTableType() == TRANSACTION_STATUS_TABLE_TYPE) {
    {
      LockGuard lock(mutex_);
      transaction_table_ids_set_.erase(table->id());
    }
    RETURN_NOT_OK(IncrementTransactionTablesVersion());
    RETURN_NOT_OK(WaitForTransactionTableVersionUpdateToPropagate());
  }

  if (is_requested_table) {
    TRACE(Format("Locking $0", object_type));
    RETURN_NOT_OK(DeleteTableInMemoryAcquireLocks(
        table, is_index_table, update_indexed_table, schedules_to_tables_map, &op->data_map));
  }
  auto& data = op->data_map.find(table->id())->second;
  auto& l = data.table_info_with_write_lock.lock;
  // table_id for the requested table will be added to the end of the response.
  *resp->add_deleted_table_ids() = table->id();

  if (is_index_table == IsTable(l->pb)) {
    Status s = STATUS(NotFound, "The object does not exist");
    return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, s);
  }

  bool hide_only = data.delete_retainer.IsHideOnly();

  if (l->started_deleting() || (hide_only && l->started_hiding())) {
    if (cascade_delete_index) {
      LOG(WARNING) << "Index " << table_identifier.ShortDebugString() << " was "
                   << (l->started_deleting() ? "deleted" : "hidden");
      return Status::OK();
    }

    return STATUS_EC_FORMAT(
        NotFound, MasterError(MasterErrorPB::OBJECT_NOT_FOUND), "The object was deleted",
        l->pb.state_msg());
  }

  // Determine if we have to remove from the name map here before we change the table state.
  data.remove_from_name_map = l.data().table_type() != PGSQL_TABLE_TYPE && !l->started_hiding();

  if (!hide_only && FLAGS_ysql_yb_enable_ddl_savepoint_support) {
    TransactionId txn_id_on_table = TransactionId::Nil();
    if (IsTableDeletionDueToRollbackToSubTxnWithLock(table.get(), l, txn_id_on_table)) {
      table->SetExcludeAbortingTransactionId(txn_id_on_table);
    }
  }

  TRACE("Updating metadata on disk");
  // Update the metadata for the on-disk state.
  if (hide_only) {
    l.mutable_data()->pb.set_hide_state(SysTablesEntryPB::HIDING);
  } else {
    l.mutable_data()->set_state(SysTablesEntryPB::DELETING,
                                 Format("Started deleting at $0", LocalTimeAsString()));
  }

  auto now = master_->clock()->Now();
  DdlLogEntry ddl_log_entry(now, table->id(), l->pb, "Drop");
  if (is_index_table) {
    const auto& indexed_table_id = GetIndexedTableId(l->pb);
    auto it = op->data_map.find(indexed_table_id);
    if (it != op->data_map.end()) {
      const auto& lock = it->second.table_info_with_write_lock.lock;
      ddl_log_entry = DdlLogEntry(
          now, indexed_table_id, lock->pb, Format("Drop index $0", l->name()));
    }
  }

  op->ddl_log_entries.push_back(std::move(ddl_log_entry));

  // For regular (indexed) table, delete all its index tables if any. Else for index table, delete
  // index info from the indexed table.
  if (!is_index_table) {
    TableIdentifierPB index_identifier;
    for (const auto& index : l->pb.indexes()) {
      index_identifier.set_table_id(index.table_id());
      RETURN_NOT_OK(DeleteTableInMemory(
          index_identifier, true /* is_index_table */, false /* update_indexed_table */,
          schedules_to_tables_map, epoch, op, resp, rpc, ns_info));
    }
  } else if (update_indexed_table) {
    auto indexed_table_id = GetIndexedTableId(l->pb);
    auto s = MarkIndexInfoFromTableForDeletion(
        indexed_table_id, table->id(), /* multi_stage */ false, epoch, resp, op, ns_info);
    if (!s.ok()) {
      s = s.CloneAndPrepend(Format("An error occurred while deleting index info: $0",
                                   s.ToString()));
      LOG(WARNING) << s.ToString();
      return CheckIfNoLongerLeaderAndSetupError(s, resp);
    }
  }

  // For regular (indexed) table, insert table info and lock in the front of the list. Else for
  // index table, append them to the end. We do so so that we will delete the indexed table first
  // before its indexes.
  op->tables.insert(is_index_table ? op->tables.end() : op->tables.begin(), std::move(data));

  return Status::OK();
}

bool CatalogManager::ShouldDeleteTable(const TableInfoPtr& table) {
  if (!table) {
    LOG_WITH_PREFIX(INFO) << "Finished deleting an Orphaned tablet. "
                          << "Table Information is null. Skipping updating its state to DELETED.";
    return false;
  }
  // Wait for all the replica delete tasks that were sent to all peers to complete.
  if (table->HasTasks(server::MonitoredTaskType::kDeleteReplica)) {
    VLOG_WITH_PREFIX_AND_FUNC(2) << table->ToString() << " has more replica delete tasks";
    return false;
  }
  bool hide_only;
  {
    auto lock = table->LockForRead();

    // For any table in DELETING state, we will want to mark it as DELETED once all its respective
    // tablets have been successfully removed from tservers.
    // For any hiding table we will want to mark it as HIDDEN once all its respective
    // tablets have been successfully hidden on tservers.
    if (lock->is_deleted()) {
      return false;
    }
    hide_only = !lock->is_deleting();
    if (hide_only && !lock->is_hiding()) {
      return false;
    }
  }

  // System and colocated tables do not wait for their tablets, which belong to another table and
  // may already be freed.
  if (table->is_system() || table->IsSecondaryTable()) {
    return true;
  }

  // The current relevant order of operations during a DeleteTable is:
  // 1) Mark the table as DELETING
  // 2) Abort the current table tasks
  // 3) Per tablet, send DeleteTable requests to all TS, then mark that tablet as DELETED
  //
  // This creates a race, wherein, after 2, HasTasks can be false, but we still have not
  // gotten to point 3, which would add further tasks for the deletes.
  //
  // However, HasTasks is cheaper than AreAllTabletsDeletedOrHidden...
  auto all_tablets_done_result =
      hide_only ? table->AreAllTabletsHidden() : table->AreAllTabletsDeleted();
  if (!all_tablets_done_result.ok()) {
    return false;
  }
  auto all_tablets_done = *all_tablets_done_result;
  VLOG_WITH_PREFIX_AND_FUNC(2)
      << table->ToString() << " hide only: " << hide_only << ", all tablets done: "
      << all_tablets_done;
  return all_tablets_done;
}

std::pair<TableInfo::WriteLock, TransactionId> CatalogManager::PrepareTableDeletion(
    const TableInfoPtr& table) {
  TEST_SYNC_POINT_CALLBACK("CatalogManager::PrepareTableDeletion", table.get());
  auto lock = table->LockForWrite();
  if (lock->is_hiding()) {
    LOG(INFO) << "Marking table as HIDDEN: " << table->ToString();
    lock.mutable_data()->pb.set_hide_state(SysTablesEntryPB::HIDDEN);
    lock.mutable_data()->pb.set_hide_hybrid_time(master_->clock()->Now().ToUint64());
    // Don't erase hidden tablets from partitions_ as they are needed for CLONE, PITR, SELECT AS-OF.
  } else if (lock->is_deleting()) {
    // Update the metadata for the on-disk state.
    LOG(INFO) << "Marking table as DELETED: " << table->ToString();
    lock.mutable_data()->set_state(SysTablesEntryPB::DELETED,
        Format("Deleted with tablets at $0", LocalTimeAsString()));
  } else {
    return {TableInfo::WriteLock(), TransactionId::Nil()};
  }

  auto transaction_id_res = lock->GetCurrentDdlTransactionId();
  TransactionId transaction_id;
  if (transaction_id_res.ok()) {
    transaction_id = *transaction_id_res;
  } else {
    LOG(INFO) << "Failed to get current DDL transaction for table " + table->ToString() << ": "
              << transaction_id_res.status();
    transaction_id = TransactionId::Nil();
  }
  if (transaction_id != TransactionId::Nil()) {
    VLOG(3) << "Check table deleted " << table->id();
    lock.mutable_data()->pb.clear_ysql_ddl_txn_verifier_state();
    lock.mutable_data()->pb.clear_transaction();
  }

  return {std::move(lock), transaction_id};
}

void CatalogManager::CleanUpDeletedTables(const LeaderEpoch& epoch) {
  // TODO(bogdan): Cache tables being deleted to make this iterate only over those?
  // Garbage collecting.
  // Going through all tables under the global lock, copying them to not hold lock for too long.
  std::vector<TableInfoPtr> tables;
  TabletInfoPtr sys_catalog_tablet_info;
  {
    SharedLock lock(mutex_);
    auto tables_range = tables_->GetAllTables();
    tables.assign(tables_range.begin(), tables_range.end());
    sys_catalog_tablet_info = tablet_map_->find(kSysCatalogTabletId)->second;
  }
  std::sort(tables.begin(), tables.end(), IdLess());
  // If a table is DELETING / HIDING, check if it can be transitioned to DELETED / HIDDEN and
  // persist if so.
  // If a table is DELETED, remove it and all backing tablets from the maps.
  std::vector<TableInfo*> tables_to_update_on_disk;
  std::vector<std::pair<TableInfo::WriteLock, TransactionId>> table_lock_and_transaction_ids;
  std::vector<TableInfo*> tables_to_remove_from_map;
  std::vector<std::map<TabletId, std::weak_ptr<TabletInfo>>> tablets_to_remove_from_map;
  std::vector<TableInfo*> newly_hidden_tables;
  std::vector<TableInfoPtr> tables_to_prepare;
  for (const auto& table : tables) {
    if (table->is_deleted()) {
      tables_to_remove_from_map.push_back(table.get());
      if (!table->is_system() && !table->IsSecondaryTable()) {
        tablets_to_remove_from_map.push_back(table->TakeTablets());
      }
      continue;
    }
    if (!ShouldDeleteTable(table)) {
      continue;
    }
    // Like CheckTableDeleted, do not mark a DDL-dropped index DELETED while the alter removing it
    // from the indexed table is in flight; else the next statement may hit a schema version
    // mismatch. The alter completes via tablet schema version reports, which keep re-sending it
    // while the indexed table is running, so this deferral ends on its own.
    if (table->is_index() && table->LockForRead()->has_ysql_ddl_txn_verifier_state()) {
      auto indexed_table = GetTableInfo(table->indexed_table_id());
      if (indexed_table) {
        auto indexed_lock = indexed_table->LockForRead();
        if (indexed_lock->is_running() && indexed_lock->pb.has_fully_applied_schema()) {
          VLOG_WITH_PREFIX_AND_FUNC(2)
              << "Deferring " << table->ToString() << " until alter of "
              << indexed_table->ToString() << " completes";
          continue;
        }
      }
    }
    tables_to_prepare.push_back(table);
  }
  // Separate pass: mutex_ (GetTableInfo above, LockGuards below) must not be taken while holding
  // the table write locks from PrepareTableDeletion. PersistCleanUpOfDeletedTables takes them by
  // value, so they are released when it returns, even on failure.
  for (const auto& table : tables_to_prepare) {
    auto lock_and_transaction_id = PrepareTableDeletion(table);
    if (lock_and_transaction_id.first.locked()) {
      if (lock_and_transaction_id.first.data().is_hidden()) {
        newly_hidden_tables.push_back(table.get());
      }
      table_lock_and_transaction_ids.push_back(std::move(lock_and_transaction_id));
      tables_to_update_on_disk.push_back(table.get());
    }
  }
  WARN_NOT_OK(
      PersistCleanUpOfDeletedTables(
          *this, epoch, std::move(tables_to_update_on_disk),
          std::move(table_lock_and_transaction_ids), sys_catalog_tablet_info),
      "Error marking tables as DELETED");

  if (!newly_hidden_tables.empty()) {
    LockGuard mutex_lock(mutex_);
    for (const auto& table : newly_hidden_tables) {
      UpdateHideTimeInHiddenColocatedTableToCDCSDKMap(*table);
    }
  }

  if (!tables_to_remove_from_map.empty()) {
    LockGuard lock(mutex_);
    auto table_map_checkout = tables_.CheckOut();
    for (const auto table : tables_to_remove_from_map) {
      table_map_checkout->Erase(table->id());
    }
    auto tablet_map_checkout = tablet_map_.CheckOut();
    for (const auto& tablet_map : tablets_to_remove_from_map) {
      for (const auto& [tablet_id, _] : tablet_map) {
        tablet_map_checkout->erase(tablet_id);
        deleted_tablets_.insert(tablet_id);
      }
    }
    // With the tables gone, no lookup needs redirecting from their split parents anymore.
    std::unordered_set<TableId> removed_table_ids;
    for (const auto* table : tables_to_remove_from_map) {
      removed_table_ids.insert(table->id());
    }
    std::erase_if(deleted_split_parents_, [&removed_table_ids](const auto& entry) {
      return removed_table_ids.contains(entry.second.table_id);
    });
  }
  // TODO: Check if we want to delete the totally deleted table from the sys_catalog here.
  // TODO: SysCatalog::DeleteItem() if we've DELETED all user tables in a DELETING namespace.
  // TODO: Also properly handle RemoveNamespaceFromMaps
}

void CatalogManager::RemoveDeletedTabletsFromTables(const TabletInfos& candidates) {
  if (!FLAGS_master_enable_deleted_tablet_cleanup || candidates.empty()) {
    return;
  }

  // Handles tablets deleted while their table lives on, which is every split parent, and DELETED
  // tablets the loader put back in tablet_map_ after a restart. CleanUpDeletedTables covers the
  // tablets of a table that goes away.
  std::vector<std::pair<TabletId, DeletedSplitParent>> tablets_to_erase;
  for (const auto& tablet : candidates) {
    auto table = tablet->table();
    // A colocated tablet is listed in every colocated table's tablets_ and is never split, so it is
    // left to CleanUpDeletedTables.
    if (!table || table->IsColocationParentTable()) {
      continue;
    }
    DeletedSplitParent split_parent;
    split_parent.table_id = table->id();
    {
      auto tablet_lock = tablet->LockForRead();
      if (!tablet_lock->is_deleted()) {
        continue;
      }
      split_parent.child_ids.assign(
          tablet_lock->pb.split_tablet_ids().begin(), tablet_lock->pb.split_tablet_ids().end());
      split_parent.state_msg = tablet_lock->pb.state_msg();
    }
    // Tablets of a table that is going away are left alone, in tablets_ and tablet_map_. That keeps
    // AreAllTabletsDeleted / AreAllTabletsHidden meaningful, and snapshot, PITR and clone flows can
    // still look the tablets up; CleanUpDeletedTables removes them with the table. This is checked
    // only for the tablet's own table, see below for its vector indexes.
    if (table->LockForRead()->started_hiding_or_deleting()) {
      continue;
    }
    // Vector indexes share their indexed table's tablets and list them in their own tablets_ too.
    // Every table listing the tablet must drop it before tablet_map_ can: their tablets_ hold only
    // weak pointers, which would otherwise dangle. The tablet's hosted tables are used rather than
    // the indexed table's index list, as they still include a dropped vector index that a snapshot
    // schedule keeps hidden. Such an index is going away too, but unlike the indexed table it
    // drops the tablet here: the tablet is already deleted, so the index has nothing left to
    // retain on it, and AreAllTabletsDeleted on the index is unaffected.
    // A vector index dropped before the split still has the parent as the owner of its partition,
    // as SplitScope adds only live vector indexes to the children. RemoveInactiveTablet then
    // refuses, and the parent stays in tablet_map_ until hidden table cleanup removes it from the
    // index.
    std::vector<TableInfoPtr> tables{table};
    for (const auto& table_id : tablet->GetTableIds()) {
      if (table_id == table->id()) {
        continue;
      }
      if (auto hosted_table = GetTableInfo(table_id)) {
        tables.push_back(std::move(hosted_table));
      }
    }
    if (std::ranges::all_of(tables, [&tablet](const auto& t) {
          return t->RemoveInactiveTablet(tablet);
        })) {
      tablets_to_erase.emplace_back(tablet->tablet_id(), std::move(split_parent));
    }
  }

  if (tablets_to_erase.empty()) {
    return;
  }
  {
    LockGuard lock(mutex_);
    auto tablet_map_checkout = tablet_map_.CheckOut();
    for (auto& [tablet_id, split_parent] : tablets_to_erase) {
      tablet_map_checkout->erase(tablet_id);
      deleted_tablets_.insert(tablet_id);
      // Lets a lookup for a deleted split parent still return its children, see
      // GetTabletInfoUnlocked and ReplaceSplitTabletsAndGetLocations.
      if (!split_parent.child_ids.empty()) {
        deleted_split_parents_.insert_or_assign(tablet_id, std::move(split_parent));
      }
    }
  }
  LOG_WITH_PREFIX(INFO) << "Removed " << tablets_to_erase.size()
                        << " deleted tablet(s) from the catalog manager's maps";
}

Status CatalogManager::IsDeleteTableDone(const IsDeleteTableDoneRequestPB* req,
                                         IsDeleteTableDoneResponsePB* resp) {
  // Lookup the deleted table.
  TRACE("Looking up table $0", req->table_id());
  auto table_result = FindTableById(req->table_id());
  if (!table_result.ok()) {
    LOG(INFO) << "Servicing IsDeleteTableDone request for table id "
              << req->table_id() << ": deleted (not found)";
    resp->set_done(true);
    return Status::OK();
  }
  auto& table = (*table_result);

  TRACE("Locking table");
  bool deleted;
  bool started_deleting;
  bool hidden;
  std::string indexed_table_id;
  {
    auto table_lock = table->LockForRead();
    hidden = table_lock->is_hidden();
    deleted = table_lock->is_deleted() || hidden;
    started_deleting = table_lock->started_deleting() || table_lock->started_hiding();
    auto table_type = table_lock->table_type();
    if (table_lock->is_index() && table_type != PGSQL_TABLE_TYPE &&
        IsIndexBackfillEnabled(
              table_type, table_lock->schema().table_properties().is_transactional())) {
      indexed_table_id = GetIndexedTableId(table_lock->pb);
    }
  }

  if (!indexed_table_id.empty()) {
    auto indexed_table = GetTableInfo(indexed_table_id);
    if (indexed_table != nullptr &&
        indexed_table->AttachedYCQLIndexDeletionInProgress(req->table_id())) {
      LOG(INFO) << "Servicing IsDeleteTableDone request for index id " << req->table_id()
                << " with backfill, deleted: " << deleted;
      resp->set_done(deleted);
      return Status::OK();
    }
  }

  if (!started_deleting) {
    auto table_lock = table->LockForRead();
    LOG(WARNING) << "Servicing IsDeleteTableDone request for table id " << req->table_id()
                 << ": NOT deleted in state " << table_lock->state_name();
    Status s = STATUS(IllegalState, "The object was NOT deleted", table_lock->pb.state_msg());
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_REQUEST, s);
  }

  if (deleted) {
    LOG(INFO) << "Servicing IsDeleteTableDone request for table id "
              << req->table_id() << ": totally " << (hidden ? "hidden" : "deleted");
    resp->set_done(true);
  } else {
    LOG(INFO) << "Servicing IsDeleteTableDone request for table id " << req->table_id()
              << ((!table->IsSecondaryTable()) ? ": deleting tablets" : "");

    auto descs = master_->ts_manager()->GetAllDescriptors();
    for (auto& ts_desc : descs) {
      LOG(INFO) << "Deleting on " << ts_desc->permanent_uuid() << ": "
                << ts_desc->PendingTabletDeleteToString();
    }

    resp->set_done(false);
  }

  return Status::OK();
}

namespace {
// Given the SysTablesEntryPB for a table, the AlterTableRequestPB dropping 'col_name' and the
// column's name, return whether the column can be directly dropped or if it should be marked for
// deletion first and dropped later.
Result<bool> NeedTwoPhaseDeleteForColumn(
    const SysTablesEntryPB& pb, const AlterTableRequestPB& req, const string& col_name) {
  // Applicable only for YSQL tables.
  if (pb.table_type() != PGSQL_TABLE_TYPE) {
    return false;
  }

  // Mark the column for deletion and drop it only after the transaction commits, unless no
  // rollback, of the transaction or to a savepoint, can bring the column back.
  // ROLLBACK TO a sub-transaction undoes the DDL states at or after it, so the column comes back
  // only if it, or its table, was created before a savepoint that is still live. The innermost
  // live savepoint is the latest such target, so the column can be dropped at once only if the
  // table was created, or the column added, in a state at or after that savepoint. Without
  // savepoints, that is the first state.
  // PG does not count the DROP statement's own READ COMMITTED sub-transaction. Rolling it back
  // cannot leave the column restored without its values; see
  // YbGetInnermostSavepointSubTransactionId.
  const auto& states = pb.ysql_ddl_txn_verifier_state();
  if (states.empty()) {
    return true;
  }

  int index = 0;
  if (req.has_sub_transaction_id()) {
    const SubTransactionId savepoint_sub_txn = req.has_innermost_savepoint_sub_transaction_id()
        ? req.innermost_savepoint_sub_transaction_id()
        : req.sub_transaction_id();
    // The same lookup as ROLLBACK TO's, which undoes the states from this index on.
    index = YsqlFirstDdlStateAtOrAfterSubTxn(pb, savepoint_sub_txn);
    if (index == states.size()) {
      return true;
    }
  }
  const auto& state = states[index];
  if (state.contains_create_table_op()) {
    return false;
  }
  if (!state.contains_alter_table_op() || !state.has_previous_schema()) {
    return true;
  }

  // Find whether this column was added in 'state' or later. This should be done by comparing the
  // 'order' field which corresponds to postgres' attnum field. Comparing the name can result in
  // erroneous conditions if the column was renamed in this transaction.
  int order = -1;
  // Find the order of column to be deleted. We can find the column based on the name, as columns
  // are uniquely named.
  for (const auto& col : pb.schema().columns()) {
    if (col.name() == col_name) {
      order = col.order();
      break;
    }
  }

  SCHECK(order != -1, NotFound, "Column for deletion not found", col_name);

  // Find column with same order in previous schema.
  for (const auto& col : state.previous_schema().columns()) {
    if (col.order() == order) {
      // This column existed before 'state': before the transaction, or before a savepoint that a
      // rollback can still target. Either can bring it back, so it needs 2 phase deletion.
      return true;
    }
  }
  // This column was added in 'state' or later, so no rollback to a savepoint or of the transaction
  // can bring it back (for the DROP statement's own sub-transaction, see above), and no other
  // transaction can see it. Drop it right away.
  return false;
}

Status ApplyAlterSteps(server::Clock* clock,
                       const TableId& table_id,
                       const SysTablesEntryPB& current_pb,
                       const AlterTableRequestPB* req,
                       Schema* new_schema,
                       ColumnId* next_col_id,
                       std::vector<DdlLogEntry>* ddl_log_entries) {
  const SchemaPB& current_schema_pb = current_pb.schema();
  Schema cur_schema;
  RETURN_NOT_OK(SchemaFromPB(current_schema_pb, &cur_schema));

  SchemaBuilder builder(cur_schema);
  if (current_pb.has_next_column_id()) {
    builder.set_next_column_id(ColumnId(current_pb.next_column_id()));
  }
  if (current_pb.has_colocated() && current_pb.colocated()) {
    if (current_schema_pb.table_properties().is_ysql_catalog_table()) {
      builder.set_cotable_id(VERIFY_RESULT(Uuid::FromHexString(req->table().table_id())));
    }
    // Colocation ID is set in schema and cannot be altered.
  }

  for (const AlterTableRequestPB::Step& step : req->alter_schema_steps()) {
    auto time = clock->Now();
    switch (step.type()) {
      case AlterTableRequestPB::ADD_COLUMN: {
        if (!step.has_add_column()) {
          return STATUS(InvalidArgument, "ADD_COLUMN missing column info");
        }

        // Verify that encoding is appropriate for the new column's type.
        ColumnSchemaPB new_col_pb = step.add_column().schema();
        if (new_col_pb.has_id()) {
          return STATUS_FORMAT(InvalidArgument,
              "column $0: client should not specify column id", new_col_pb.ShortDebugString());
        }
        ColumnSchema new_col = ColumnSchemaFromPB(new_col_pb);

        RETURN_NOT_OK(builder.AddColumn(new_col));
        ddl_log_entries->emplace_back(time, table_id, current_pb, Format("Add column $0", new_col));
        break;
      }

      case AlterTableRequestPB::DROP_COLUMN: {
        if (!step.has_drop_column()) {
          return STATUS(InvalidArgument, "DROP_COLUMN missing column info");
        }

        const string& col_name = step.drop_column().name();
        if (cur_schema.is_key_column(col_name)) {
          return STATUS(InvalidArgument, "cannot remove a key column");
        }

        if (req->ysql_yb_ddl_rollback_enabled() &&
            VERIFY_RESULT(NeedTwoPhaseDeleteForColumn(current_pb, *req, col_name))) {
          RETURN_NOT_OK(builder.MarkColumnForDeletion(col_name));
          ddl_log_entries->emplace_back(
              time, table_id, current_pb,
              Format("Mark column $0 for deletion", col_name));
        } else {
          RETURN_NOT_OK(builder.RemoveColumn(col_name));
          ddl_log_entries->emplace_back(
              time, table_id, current_pb, Format("Drop column $0", col_name));
        }
        break;
      }

      case AlterTableRequestPB::RENAME_COLUMN: {
        if (!step.has_rename_column()) {
          return STATUS(InvalidArgument, "RENAME_COLUMN missing column info");
        }

        RETURN_NOT_OK(builder.RenameColumn(
            step.rename_column().old_name(),
            step.rename_column().new_name()));
        ddl_log_entries->emplace_back(
            time, table_id, current_pb,
            Format("Rename column $0 => $1", step.rename_column().old_name(),
                   step.rename_column().new_name()));
        break;
      }

      case AlterTableRequestPB::SET_COLUMN_PG_TYPE: {
        if (!step.has_set_column_pg_type()) {
          return STATUS(InvalidArgument, "SET_COLUMN_PG_TYPE missing column info");
        }

        RETURN_NOT_OK(builder.SetColumnPGType(
            step.set_column_pg_type().name(), step.set_column_pg_type().pg_type_oid()));
        ddl_log_entries->emplace_back(
            time, table_id, current_pb,
            Format(
                "Set pg_type_oid for column $0 => $1", step.set_column_pg_type().name(),
                step.set_column_pg_type().pg_type_oid()));
        break;
      }

        // TODO: EDIT_COLUMN.

      default: {
        return STATUS_FORMAT(InvalidArgument, "Invalid alter step type: $0", step.type());
      }
    }
  }

  if (req->has_alter_properties()) {
    RETURN_NOT_OK(builder.AlterProperties(req->alter_properties()));
  }

  *new_schema = builder.Build();
  *next_col_id = builder.next_column_id();
  return Status::OK();
}

} // namespace

Status CatalogManager::AlterTable(const AlterTableRequestPB* req,
                                  AlterTableResponsePB* resp,
                                  rpc::RpcContext* rpc,
                                  const LeaderEpoch& epoch) {
  return AlterTableWithBatchTracker(req, resp, rpc, epoch, /*cdc_alter_batch_tracker=*/nullptr);
}

Status CatalogManager::AlterTableWithBatchTracker(
    const AlterTableRequestPB* req,
    AlterTableResponsePB* resp,
    rpc::RpcContext* rpc,
    const LeaderEpoch& epoch,
    std::shared_ptr<AlterTableBatchTracker> cdc_alter_batch_tracker) {
  LOG_WITH_PREFIX(INFO) << "Servicing " << __func__ << " request from " << RequestorString(rpc)
                        << ": " << req->ShortDebugString();

  if (ysql_manager_->IsMajorUpgradeInProgress()) {
    // User attempts to alter the table come from a user facing pg backend which is blocked from
    // updating the catalog, so they can never reach here.
    // Only the pg running the restore phase of pg_upgrade will be allowed to reach this point, and
    // those can be ignored since they are metadata only modifications.
    LOG(INFO) << "Ignoring alter table request during a major YSQL upgrade";
    return Status::OK();
  }

  std::vector<DdlLogEntry> ddl_log_entries;

  // Lookup the table and verify if it exists.
  TRACE("Looking up table");
  scoped_refptr<TableInfo> table = VERIFY_RESULT(FindTable(req->table()));

  if (table->GetTableType() == PGSQL_TABLE_TYPE) {
    LOG_WITH_PREFIX(INFO) << "PG table OID for AlterTable request: " << table->GetPgTableOid();
  }

  // Lookup the namespace and verify if it exists.
  TRACE("Looking up namespace");
  auto namespace_identifier = req->table().namespace_();
  // Use original namespace_id if it's not provided in the request.
  if (!namespace_identifier.has_id()) {
    namespace_identifier.set_id(table->namespace_id());
  }

  const auto ns = VERIFY_NAMESPACE_FOUND(FindNamespace(namespace_identifier), resp);
  NamespaceId namespace_id;
  {
    auto ns_lock = ns->LockForRead();
    namespace_id = ns->id();
    // Don't use Namespaces that aren't running.
    if (ns->state() != SysNamespaceEntryPB::RUNNING) {
      Status s = STATUS_FORMAT(TryAgain,
          "Namespace not running (State=$0). Cannot alter table $1.$2",
          SysNamespaceEntryPB::State_Name(ns->state()), ns->name(), table->name());
      return SetupError(resp->mutable_error(), NamespaceMasterError(ns->state()), s);
    }
  }

  if (namespace_id.empty()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::NO_NAMESPACE_USED,
        STATUS(InvalidArgument, "No namespace used"));
  }

  if (!FLAGS_ysql_yb_enable_replica_identity &&
      req->alter_properties().has_ysql_replica_identity()) {
    const Status s = STATUS(
        InvalidArgument,
        "Cannot use Replica Identity with Alter Table as the flag ysql_yb_enable_replica_identity "
        "is not set");
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_REQUEST, s);
  }

  if (req->ysql_yb_ddl_rollback_enabled()) {
    DCHECK(req->has_transaction());
    DCHECK(req->transaction().has_transaction_id());
  }

  while (FLAGS_TEST_block_alter_table == "alter_schema") {
    constexpr auto kSleepFor = 100ms;
    LOG(INFO) << Format("Blocking $0 at alter_schema for $1ms", __func__, kSleepFor);
    SleepFor(kSleepFor);
  }

  // IsNamespaceInAutomaticDDLMode can't be called once we have the
  // catalog manager lock in exclusive mode, so check for automatic mode now.
  bool is_automatic_mode = false;
  if (table->GetTableType() == PGSQL_TABLE_TYPE) {
    is_automatic_mode =
        xcluster_manager_.get()->IsNamespaceInAutomaticDDLMode(table->namespace_id());
  }

  // A rename acquires the new name in the by-name map here, before the table's COW write lock
  // is taken, so mutex_ is never held together with that lock and never across IO. The entry
  // points at this table, so a concurrent create or rename that targets the name fails against
  // it, and lookups resolve through it. The table is visible under both names until the alter
  // commits or rolls back. CreateTable has the same uncommitted-name window. A follow-up is to
  // revalidate the resolved name against the committed pb at the delete and lookup choke points.
  bool reserved_new_name = false;
  // Postgres handles name uniqueness constraints in its own layer.
  if (req->has_new_table_name() && table->GetTableType() != PGSQL_TABLE_TYPE) {
    LockGuard map_lock(mutex_);
    TRACE("Acquired catalog manager lock");
    // Verify that the table does not exist.
    scoped_refptr<TableInfo> other_table = FindPtrOrNull(
        table_names_map_, {namespace_id, req->new_table_name()});
    if (other_table != nullptr) {
      Status s = STATUS_FORMAT(AlreadyPresent,
          "Object '$0.$1' already exists",
          GetNamespaceNameUnlocked(namespace_id), other_table->name());
      LOG(WARNING) << "Found table: " << other_table->ToStringWithState()
                   << ". Failed alterring table with error: "
                   << s.ToString() << " Request:\n" << req->DebugString();
      return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_ALREADY_PRESENT, s);
    }

    // Acquire the new table name (now we have 2 names for the same table).
    table_names_map_[{namespace_id, req->new_table_name()}] = table;
    reserved_new_name = true;
  }

  // Erase the reservation if the alter fails before its sys-catalog write commits the rename.
  // The guard is declared before the COW write lock below is taken, so on any failure return it
  // runs after that lock is released, which keeps mutex_ from being acquired while the COW lock
  // is held.
  auto name_reservation_guard = CancelableScopeExit(
      [this, &namespace_id, req, reserved_new_name] {
        if (!reserved_new_name) {
          return;
        }
        LockGuard map_lock(mutex_);
        // Tolerate an entry that is already absent. Neither mutex_ nor the COW lock is held for
        // the whole span since the reservation, so a concurrent mutation could have removed it.
        if (table_names_map_.erase({namespace_id, req->new_table_name()}) != 1) {
          LOG(WARNING) << "ALTER TABLE rollback: reserved new name " << namespace_id << "."
                       << req->new_table_name() << " was already absent from the by-name map";
        }
      });

  while (FLAGS_TEST_block_alter_table == "post_name_reservation") {
    constexpr auto kSleepFor = 100ms;
    LOG(INFO) << Format("Blocking $0 at post_name_reservation for $1ms", __func__, kSleepFor);
    SleepFor(kSleepFor);
  }

  TRACE("Locking table");
  auto l = table->LockForWrite();
  RETURN_NOT_OK(CatalogManagerUtil::CheckIfTableDeletedOrNotVisibleToClient(l, resp));

  if (l->pb.state() == SysTablesEntryPB::PREPARING) {
    return STATUS_EC_FORMAT(
        TryAgain, MasterError(MasterErrorPB::TABLE_NOT_RUNNING), "Table $0 is not ready yet",
        table->name());
  }

  // If the table is already undergoing an alter operation, return failure.
  if (req->ysql_yb_ddl_rollback_enabled() && l->has_ysql_ddl_txn_verifier_state()) {
    if (l->pb_transaction_id() != req->transaction().transaction_id()) {
      auto txn_meta = VERIFY_RESULT(TransactionMetadata::FromPB(l->pb.transaction()));
      auto req_txn_meta = VERIFY_RESULT(TransactionMetadata::FromPB(req->transaction()));
      RETURN_NOT_OK(TriggerDdlVerificationIfNeeded(txn_meta, epoch));
      return STATUS_EC_FORMAT(TryAgain,
            MasterError(MasterErrorPB::TABLE_SCHEMA_CHANGE_IN_PROGRESS),
            "DDL transaction $0 cannot continue as table $1 is undergoing DDL transaction "
            "verification for $2", req_txn_meta.transaction_id, table->name(),
            txn_meta.transaction_id);
    }
  }

  DCHECK_EQ(namespace_id, l->namespace_id());

  bool has_changes = false;
  auto& table_pb = l.mutable_data()->pb;
  const TableName table_name = l->name();
  const TableName new_table_name = req->has_new_table_name() ? req->new_table_name() : table_name;

  // Calculate new schema for the on-disk state, not persisted yet.
  Schema new_schema;
  Schema previous_schema;
  RETURN_NOT_OK(SchemaFromPB(l->pb.schema(), &previous_schema));
  string previous_table_name = l->pb.name();
  auto next_col_id = ColumnId(l->pb.next_column_id());
  ColumnId initial_next_col_id = next_col_id;
  if (req->alter_schema_steps_size() || req->has_alter_properties() || req->has_pgschema_name()) {
    TRACE("Apply alter schema");
    Status s = ApplyAlterSteps(
        master_->clock(), table->id(), l->pb, req, &new_schema, &next_col_id, &ddl_log_entries);
    if (!s.ok()) {
      return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
    }
    DCHECK_NE(next_col_id, 0);
    DCHECK_EQ(new_schema.find_column_by_id(next_col_id), static_cast<int>(Schema::kColumnNotFound));
    has_changes = true;
  }

  if (req->has_pgschema_name()) {
    new_schema.SetSchemaName(req->pgschema_name());
    // TODO (Oleg): It can be optimized: we don't need to call SendAlterTableRequest()
    //              if only the 'pgschema_name' is changed in the schema, because it's only
    //              the master-level change - no need to notify TServers in this case.
    //              Exception: TabletStatusPB::pgschema_name.
    has_changes = true;
  }

  if (req->has_new_table_name()) {
    table_pb.set_name(new_table_name);
    has_changes = true;
  }

  // Metadata-only, like the rename above. See AlterTableRequestPB.pg_table_id.
  if (req->has_pg_table_id()) {
    table_pb.set_pg_table_id(req->pg_table_id());
    has_changes = true;
  }

  // Check if there has been any changes to the placement policies for this table.
  if (req->has_replication_info()) {
    if (table->GetTableType() == PGSQL_TABLE_TYPE) {
      const Status s = STATUS(InvalidArgument,
            "Placement policy cannot be altered for YSQL tables, use Tablespaces");
      return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_REQUEST, s);
    }
    // Validate table replication info.
    RETURN_NOT_OK(ValidateTableReplicationInfo(req->replication_info()));
    table_pb.mutable_replication_info()->CopyFrom(req->replication_info());
    has_changes = true;
  }

  if (req->increment_schema_version()) {
    has_changes = true;
  }

  // TODO(hector): Simplify the AlterSchema workflow to avoid doing the same checks on every layer
  // this request goes through: https://github.com/YugaByte/yugabyte-db/issues/1882.
  if (req->has_wal_retention_secs()) {
    if (has_changes) {
      const Status s = STATUS(InvalidArgument,
          "wal_retention_secs cannot be altered concurrently with other properties");
      return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_REQUEST, s);
    }
    table_pb.set_wal_retention_secs(req->wal_retention_secs());
    has_changes = true;
  }

  if (!has_changes) {
    if (req->has_force_send_alter_request() && req->force_send_alter_request()) {
      RETURN_NOT_OK(SendAlterTableRequest(table, epoch, req, cdc_alter_batch_tracker));
    }
    // Skip empty requests...
    return Status::OK();
  }

  // Serialize the schema Increment the version number.
  if (new_schema.initialized()) {
    if (!l->pb.has_fully_applied_schema()) {
      // The idea here is that if we are in the middle of updating the schema
      // from one state to another, then YBClients will be given the older
      // version until the schema is updated on all the tablets.
      // As of Dec 2019, this may lead to some rejected operations/retries during
      // the index backfill. See #3284 for possible optimizations.
      MultiStageAlterTable::CopySchemaDetailsToFullyApplied(&table_pb);
    }
    SchemaToPB(new_schema, table_pb.mutable_schema());
  }

  // Only increment the version number if it is a schema change (AddTable change goes through a
  // different path and it's not processed here).
  if (!req->has_wal_retention_secs()) {
    table_pb.set_version(table_pb.version() + 1);
    table_pb.set_updates_only_index_permissions(false);
  }
  table_pb.set_next_column_id(next_col_id);

  // Do not set the state to ALTERING when setting retention barriers on sys catalog tablet in
  // create CDC stream context.
  auto tablets = VERIFY_RESULT(table->GetTablets());
  if (!req->has_cdc_sdk_stream_id() || tablets.size() != 1 ||
      tablets[0]->tablet_id() != master::kSysCatalogTabletId) {
    l.mutable_data()->set_state(
        SysTablesEntryPB::ALTERING,
        Format("Alter table version=$0 ts=$1", table_pb.version(), LocalTimeAsString()));
  }

  // Update a task to rollback alter if the corresponding YSQL transaction
  // rolls back.
  TransactionMetadata txn;
  TransactionId txn_id = TransactionId::Nil();
  bool schedule_ysql_txn_verifier = false;
  bool need_remove_ddl_state = false;
  // DDL rollback is not applicable for the alter change that sets wal_retention_secs.
  if (!req->has_wal_retention_secs()) {
    if (!req->ysql_yb_ddl_rollback_enabled()) {
      // If DDL rollback is no longer enabled, make sure that there is no transaction
      // verification state present.
      if (l->has_ysql_ddl_txn_verifier_state()) {
        txn_id = VERIFY_RESULT(TransactionMetadata::FromPB(l->pb.transaction())).transaction_id;
        LOG(INFO) << "Clearing ysql_ddl_txn_verifier state for table " << table->ToString();
        table_pb.clear_ysql_ddl_txn_verifier_state();
        need_remove_ddl_state = true;
      }
    } else if (req->has_transaction() && table->GetTableType() == PGSQL_TABLE_TYPE &&
               !req->yb_online_schema_change_internal_ddl()) {
      // The job's own alters do not enroll in DDL-txn verification. At a swap cutover they reach
      // DocDB tables that may still carry the shadow's pg_table_id, and the verifier would look up
      // the shadow's dropped OID in pg_class (PgSchemaChecker -> TableInfo::GetPgTableOid) and
      // hit a LOG(FATAL) on the master leader. These alters are metadata-only, and the cutover's
      // atomicity comes from the transactional relfilenode swap in the PG catalog.
      uint32_t active_sub_txn_id = req->sub_transaction_id();
      // Add a new ysql_ddl_txn_verifier_state if:
      // 1. None exists
      // 2. The sub_transaction_id of the last state is different from the one given in the
      // request.
      if (!l->has_ysql_ddl_txn_verifier_state() ||
          (req->has_sub_transaction_id() &&
           l->ysql_ddl_txn_verifier_state_last().sub_transaction_id() != active_sub_txn_id)) {
        LOG_WITH_FUNC(INFO) << "Add ysql_ddl_txn_verifier_state to " << table->id();
        // Only schedule the verifier for the first time.
        schedule_ysql_txn_verifier = !l->has_ysql_ddl_txn_verifier_state();
        table_pb.mutable_transaction()->CopyFrom(req->transaction());
        auto *ddl_state = table_pb.add_ysql_ddl_txn_verifier_state();
        SchemaToPB(previous_schema, ddl_state->mutable_previous_schema());
        ddl_state->set_previous_table_name(previous_table_name);
        if (is_automatic_mode) {
          ddl_state->set_previous_next_column_id(initial_next_col_id);
        }
        if (req->has_sub_transaction_id()) {
          ddl_state->set_sub_transaction_id(active_sub_txn_id);
        }
      }
      txn = VERIFY_RESULT(TransactionMetadata::FromPB(req->transaction()));
      RSTATUS_DCHECK(!txn.status_tablet.empty(), Corruption, "Given incomplete Transaction");
      RSTATUS_DCHECK_GE(
          table_pb.ysql_ddl_txn_verifier_state_size(), 1, Corruption,
          "ysql_ddl_txn_verifier_state_size is unexpectedly empty");
      table_pb.mutable_ysql_ddl_txn_verifier_state(table_pb.ysql_ddl_txn_verifier_state_size() - 1)
          ->set_contains_alter_table_op(true);
    }
  }

  while (FLAGS_TEST_block_alter_table == "sys_catalog_write") {
    constexpr auto kSleepFor = 100ms;
    LOG(INFO) << Format("Blocking $0 at sys_catalog_write for $1ms", __func__, kSleepFor);
    SleepFor(kSleepFor);
  }

  // If the write fails, the WriteLock destructor will discard the staged COW changes and the
  // CancelableScopeExit will remove the name reservation in table_names_map_ if necessary.
  RETURN_NOT_OK(UpdateSysCatalogWithNewSchema(table, ddl_log_entries, epoch, resp));

  // Update the in-memory state.
  TRACE("Committing in-memory state");
  VLOG_WITH_FUNC(3) << "SysTablesEntryPB for " << table->id()
                    << " after the after table operation is: " << table_pb.DebugString();
  l.Commit();

  // The alter is committed. If a rename reserved a new name, that name is the table's live name
  // now, so dismiss the guard that would erase it. The dismissal must stay directly after the
  // commit. A failure return between the two would run the guard and erase the live name.
  name_reservation_guard.Cancel();

  // A committed rename erases its old name here rather than before the write, so that a failed
  // write leaves the table reachable by the old name. Tolerate an entry that is already absent.
  // Both mutex_ and the COW lock were released above, so a concurrent mutation could have
  // removed it.
  if (reserved_new_name) {
    LockGuard map_lock(mutex_);
    if (table_names_map_.erase({namespace_id, table_name}) != 1) {
      LOG(WARNING) << "ALTER TABLE: old name " << namespace_id << "." << table_name
                   << " was already absent from the by-name map when clearing it after a rename";
    }
  }

  TEST_SYNC_POINT("YBBackupTestWithColocationParam::AlterTableDocDBTableCommitted");
  TEST_SYNC_POINT("YBBackupTestWithColocationParam::ContinueAlterTable");
  if (PREDICT_FALSE(FLAGS_TEST_fail_alter_table_after_commit)) {
    return STATUS(IllegalState, "Injected failure after in-memory commit");
  }

  if (need_remove_ddl_state) {
    RemoveDdlTransactionState(table->id(), {txn_id});
  }

  // Verify Transaction gets committed, which occurs after table alter finishes.
  if (schedule_ysql_txn_verifier) {
    RETURN_NOT_OK(ScheduleYsqlTxnVerification(table, txn, epoch));
  }
  RETURN_NOT_OK(SendAlterTableRequest(table, epoch, req, cdc_alter_batch_tracker));

  // Increment transaction status version if needed.
  if (table->GetTableType() == TableType::TRANSACTION_STATUS_TABLE_TYPE) {
    RETURN_NOT_OK(IncrementTransactionTablesVersion());
  }

  LOG(INFO) << "Successfully initiated ALTER TABLE (pending tablet schema updates) for "
            << table->ToString() << " per request from " << RequestorString(rpc);


  while (FLAGS_TEST_block_alter_table == "completion") {
    constexpr auto kSleepFor = 100ms;
    LOG(INFO) << Format("Blocking $0 at completion for $1ms", __func__, kSleepFor);
    SleepFor(kSleepFor);
  }

  return Status::OK();
}

Status CatalogManager::UpdateSysCatalogWithNewSchema(
    const scoped_refptr<TableInfo>& table,
    const std::vector<DdlLogEntry>& ddl_log_entries,
    const LeaderEpoch& epoch,
    AlterTableResponsePB* resp) {
  TRACE("Updating metadata on disk");
  std::vector<const DdlLogEntry*> ddl_log_entry_pointers;
  ddl_log_entry_pointers.reserve(ddl_log_entries.size());
  for (const auto& entry : ddl_log_entries) {
    ddl_log_entry_pointers.push_back(&entry);
  }
  Status s;
  if (PREDICT_FALSE(FLAGS_TEST_fail_alter_table_sys_catalog_write)) {
    s = STATUS(IOError, "Injected sys-catalog write failure for ALTER TABLE");
  } else {
    s = sys_catalog_->Upsert(epoch, ddl_log_entry_pointers, table);
  }
  if (!s.ok()) {
    s = s.CloneAndPrepend(
        Format("An error occurred while updating sys-catalog tables entry: $0",
               s.ToString()));
    LOG(WARNING) << s.ToString();
    if (resp)
      return CheckIfNoLongerLeaderAndSetupError(s, resp);

    return CheckIfNoLongerLeader(s);
  }
  return Status::OK();
}

Status CatalogManager::IsAlterTableDone(const IsAlterTableDoneRequestPB* req,
                                        IsAlterTableDoneResponsePB* resp) {
  // 1. Lookup the table and verify if it exists.
  TRACE("Looking up table");
  scoped_refptr<TableInfo> table = VERIFY_RESULT(FindTable(req->table()));

  TRACE("Locking table");
  auto l = table->LockForRead();
  RETURN_NOT_OK(CatalogManagerUtil::CheckIfTableDeletedOrNotVisibleToClient(l, resp));

  // 2. Verify if the alter is in-progress.
  TRACE("Verify if there is an alter operation in progress for $0", table->ToString());
  resp->set_schema_version(l->pb.version());
  resp->set_done(l->pb.state() != SysTablesEntryPB::ALTERING);

  return Status::OK();
}


Result<NamespaceId> CatalogManager::GetTableNamespaceId(TableId table_id) {
  SharedLock lock(mutex_);
  auto table = tables_->FindTableOrNull(table_id);
  if (!table || table->is_deleted()) {
    return STATUS(NotFound, Format("Table $0 is not found", table_id));
  }
  return table->namespace_id();
}

std::optional<std::string> CatalogManager::LookupPgSchemaNameForTable(
    const TableInfo& table, const ReadHybridTime& read_time) const {
  if (!table.ShouldLookupPgSchemaName()) {
    return std::nullopt;
  }

  const auto pg_tbl_oids = table.GetPgTableAllOids();
  if (!pg_tbl_oids.ok()) {
    // Usually it happens for test cases when YSQL IDs are randomly generated UUIDs.
    LOG(WARNING) << "Unable to get PG Oids from UUIDs for table " << table.id() << ": "
                 << pg_tbl_oids.status();
    return std::nullopt;
  }

  auto pgschema_name = ysql_manager_->GetPgSchemaName(*pg_tbl_oids, read_time);
  if (!pgschema_name.ok() || pgschema_name->empty()) {
    // DOCDB_TABLE_NOT_COMMITTED is expected for orphaned / mid-DDL DocDB tables.
    const bool expected_not_committed = !pgschema_name.ok()
        && MasterError(pgschema_name.status()) == MasterErrorPB::DOCDB_TABLE_NOT_COMMITTED;
    (expected_not_committed ? LOG(INFO) : LOG(WARNING))
        << "Unable to find schema name for "
        << (expected_not_committed ? "not committed " : "")
        << "YSQL table " << table.namespace_name()
        << "." << table.name() << " id " << table.id()
        << " due to error: " << pgschema_name;
    return std::nullopt;
  }

  return std::move(*pgschema_name);
}

Status CatalogManager::GetTableSchema(const GetTableSchemaRequestPB* req,
                                      GetTableSchemaResponsePB* resp) {
  return GetTableSchemaInternal(req, resp, /* always_get_fully_applied_indexes= */ false);
}

Status CatalogManager::GetTableSchemaInternal(const GetTableSchemaRequestPB* req,
                                              GetTableSchemaResponsePB* resp,
                                              bool always_get_fully_applied_indexes) {
  VLOG(1) << "Servicing GetTableSchema request for " << req->ShortDebugString();

  // Lookup the table and verify if it exists.
  TRACE("Looking up table");
  auto table = VERIFY_RESULT(FindTable(req->table(), !req->check_exists_only()));
  if (req->check_exists_only()) {
    return Status::OK();
  }

  // Due to differences in the way proxies handle version mismatch (pull for yql vs push for sql).
  // For YQL tables, we will return the "set of indexes" being applied instead of the ones
  // that are fully completed.
  // For PGSQL (and other) tables we want to return the fully applied schema.
  auto get_fully_applied_indexes =
      always_get_fully_applied_indexes || table->GetTableType() != TableType::YQL_TABLE_TYPE;

  {
    TRACE("Locking table");
    auto l = table->LockForRead();
    if (req->include_hidden()) {
      // Do not return the schema of a deleted table even if include_hidden is set to true
      SCHECK_EC_FORMAT(
          l->is_running(), NotFound, MasterError(MasterErrorPB::OBJECT_NOT_FOUND),
          "The object '$0.$1' is not running", l->namespace_id(), l->name());
    } else {
      RETURN_NOT_OK(CatalogManagerUtil::CheckIfTableDeletedOrNotVisibleToClient(l, resp));
    }
    if (get_fully_applied_indexes && l->pb.has_fully_applied_schema()) {
      // An AlterTable is in progress; fully_applied_schema is the last
      // schema that has reached every TS.
      DCHECK_EQ(l->pb.state(), SysTablesEntryPB::ALTERING);
      resp->mutable_schema()->CopyFrom(l->pb.fully_applied_schema());
    } else {
      // Case 1: There's no AlterTable, the regular schema is "fully applied".
      // Case 2: get_fully_applied_indexes == false (for YCQL). Always return the latest schema.
      resp->mutable_schema()->CopyFrom(l->pb.schema());
    }

    if (get_fully_applied_indexes && l->pb.has_fully_applied_schema()) {
      resp->set_version(l->pb.fully_applied_schema_version());
      resp->mutable_indexes()->CopyFrom(l->pb.fully_applied_indexes());
      if (l->pb.has_fully_applied_index_info()) {
        resp->set_obsolete_indexed_table_id(GetIndexedTableId(l->pb));
        *resp->mutable_index_info() = l->pb.fully_applied_index_info();
      }
      VLOG(1) << "Returning"
              << "\nfully_applied_schema with version "
              << l->pb.fully_applied_schema_version()
              << ":\n"
              << AsString(l->pb.fully_applied_indexes())
              << "\ninstead of schema with version "
              << l->pb.version()
              << ":\n"
              << AsString(l->pb.indexes());
    } else {
      resp->set_version(l->pb.version());
      resp->mutable_indexes()->CopyFrom(l->pb.indexes());
      if (l->pb.has_index_info()) {
        resp->set_obsolete_indexed_table_id(GetIndexedTableId(l->pb));
        *resp->mutable_index_info() = l->pb.index_info();
      }
      VLOG(3) << "Returning"
              << "\nschema with version "
              << l->pb.version()
              << ":\n"
              << AsString(l->pb.indexes());
    }

    resp->set_is_backfilling(table->IsBackfilling());

    resp->set_is_compatible_with_previous_version(l->pb.updates_only_index_permissions());
    resp->mutable_partition_schema()->CopyFrom(l->pb.partition_schema());
    if (IsReplicationInfoSet(l->pb.replication_info())) {
      resp->mutable_replication_info()->CopyFrom(l->pb.replication_info());
    }
    resp->set_create_table_done(!table->IsCreateInProgress());
    resp->set_table_type(table->metadata().state().pb.table_type());
    resp->mutable_identifier()->set_table_name(l->pb.name());
    resp->mutable_identifier()->set_table_id(table->id());
    resp->mutable_identifier()->mutable_namespace_()->set_id(table->namespace_id());

    if (l->pb.has_wal_retention_secs()) {
      resp->set_wal_retention_secs(l->pb.wal_retention_secs());
    }
    if (l->has_ysql_ddl_txn_verifier_state()) {
      for (const auto& state : l->pb.ysql_ddl_txn_verifier_state()) {
        auto* new_state = resp->add_ysql_ddl_txn_verifier_state();
        new_state->CopyFrom(state);
      }
    }
  }

  auto pgschema_name = LookupPgSchemaNameForTable(*table, ReadHybridTime());
  if (pgschema_name) {
    resp->mutable_schema()->set_deprecated_pgschema_name(std::move(*pgschema_name));
  }

  auto ns_result = FindNamespaceById(table->namespace_id());
  if (!ns_result.ok()) {
    return SetupError(
        resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND, ns_result.status());
  }
  auto& ns = *ns_result;

  resp->mutable_identifier()->mutable_namespace_()->set_name(ns->name());

  resp->set_colocated(table->colocated());

  if (table->IsSecondaryTable()) {
    // Set the tablegroup_id for colocated user tables only after Colocation is GA.
    if (IsTablegroupParentTableId(table->LockForRead()->pb.parent_table_id())) {
      resp->set_tablegroup_id(
          GetTablegroupIdFromParentTableId(table->LockForRead()->pb.parent_table_id()));
    }
  }

  if (!table->pg_table_id().empty()) {
    resp->set_pg_table_id(table->pg_table_id());
  }

  VLOG(1) << "Serviced GetTableSchema request for " << req->ShortDebugString() << " with "
          << yb::ToString(*resp);
  return Status::OK();
}

Status CatalogManager::GetTablegroupSchema(const GetTablegroupSchemaRequestPB* req,
                                           GetTablegroupSchemaResponsePB* resp) {
  VLOG(1) << "Servicing GetTablegroupSchema request for " << req->ShortDebugString();
  if (!req->tablegroup().has_id()) {
    Status s = STATUS(InvalidArgument, "Invalid GetTablegroupSchema request (missing ID)");
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
  }

  const std::string& tablegroup_id = req->tablegroup().id();
  if (!IsIdLikeUuid(tablegroup_id)) {
    Status s = STATUS_FORMAT(InvalidArgument, "Malformed tablegroup ID: $0", tablegroup_id);
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
  }

  // Lookup the tablegroup.
  std::unordered_set<TableId> table_ids;
  {
    SharedLock lock(mutex_);
    const auto* tablegroup = tablegroup_manager_->Find(tablegroup_id);
    SCHECK(tablegroup, NotFound, Format("Tablegroup with ID $0 not found", tablegroup_id));
    table_ids = tablegroup->ChildTableIds();
  }

  for (const auto& table_id : table_ids) {
    TRACE("Looking up table");
    GetTableSchemaRequestPB schema_req;
    GetTableSchemaResponsePB schema_resp;
    schema_req.mutable_table()->set_table_id(table_id);
    Status s = GetTableSchema(&schema_req, &schema_resp);
    if (!s.ok() || schema_resp.has_error()) {
      LOG(WARNING) << "Error while getting table schema: " << s;
      return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, s);
    }
    resp->add_get_table_schema_response_pbs()->Swap(&schema_resp);
  }

  return Status::OK();
}

Status CatalogManager::GetColocatedTabletSchema(const GetColocatedTabletSchemaRequestPB* req,
                                                GetColocatedTabletSchemaResponsePB* resp) {
  VLOG(1) << "Servicing GetColocatedTabletSchema request for " << req->ShortDebugString();

  // Lookup the given parent colocated table and verify if it exists.
  TRACE("Looking up table");
  auto parent_colocated_table = VERIFY_RESULT(FindTable(req->parent_colocated_table()));
  {
    TRACE("Locking table");
    auto l = parent_colocated_table->LockForRead();
    RETURN_NOT_OK(CatalogManagerUtil::CheckIfTableDeletedOrNotVisibleToClient(l, resp));
  }

  if (!parent_colocated_table->colocated() || !parent_colocated_table->IsColocatedDbParentTable()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_TABLE_TYPE,
                      STATUS(InvalidArgument, "Table provided is not a parent colocated table"));
  }

  // Next get all the user tables that are in the database.
  ListTablesRequestPB listTablesReq;
  ListTablesResponsePB ListTablesResp;

  listTablesReq.mutable_namespace_()->set_id(parent_colocated_table->namespace_id());
  listTablesReq.mutable_namespace_()->set_database_type(YQL_DATABASE_PGSQL);
  listTablesReq.set_exclude_system_tables(true);
  Status status = ListTables(&listTablesReq, &ListTablesResp);
  if (!status.ok() || ListTablesResp.has_error()) {
    LOG(WARNING) << "Error while listing tables: " << status;
    return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, status);
  }

  // Get the table schema for each colocated table.
  for (const auto& t : ListTablesResp.tables()) {
    // Need to check if this table is colocated first.
    TRACE("Looking up table");
    scoped_refptr<TableInfo> table = VERIFY_RESULT(FindTableById(t.id()));

    if (table->colocated()) {
      // Now we can get the schema for this table.
      GetTableSchemaRequestPB schemaReq;
      GetTableSchemaResponsePB schemaResp;
      schemaReq.mutable_table()->set_table_id(t.id());
      status = GetTableSchema(&schemaReq, &schemaResp);
      if (!status.ok() || schemaResp.has_error()) {
        LOG(WARNING) << "Error while getting table schema: " << status;
        return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, status);
      }
      resp->add_get_table_schema_response_pbs()->Swap(&schemaResp);
    }
  }

  return Status::OK();
}

Status CatalogManager::ListTables(const ListTablesRequestPB* req,
                                  ListTablesResponsePB* resp) {
  NamespaceIdentifierPB req_namespace;
  NamespaceIdentifierPB* namespace_info = nullptr;

  // Validate namespace.
  if (req->has_namespace_()) {
    // Lookup the namespace and verify if it exists.
    auto ns = VERIFY_NAMESPACE_FOUND(FindNamespace(req->namespace_()), resp);

    auto ns_lock = ns->LockForRead();

    // Don't list tables with a namespace that isn't running.
    if (ns->state() != SysNamespaceEntryPB::RUNNING) {
      LOG(INFO) << "ListTables request for a Namespace not running (State="
                << SysNamespaceEntryPB::State_Name(ns->state()) << ")";
      return Status::OK();
    }

    req_namespace.set_id(ns->id());
    req_namespace.set_name(ns_lock->name());
    req_namespace.set_database_type(ns_lock->pb.database_type());
    namespace_info = &req_namespace;
  }

  bool has_rel_filter = req->relation_type_filter_size() > 0;
  std::array<bool, RelationType_ARRAYSIZE> include_type;
  include_type.fill(!has_rel_filter);
  include_type[SYSTEM_TABLE_RELATION] =
      include_type[SYSTEM_TABLE_RELATION] && !req->exclude_system_tables();

  for (auto relation : req->relation_type_filter()) {
    include_type[relation] = true;
  }

  std::vector<std::pair<int, TableInfoPtr>> pg_tables;
  {
    SharedLock lock(mutex_);
    for (const auto& table_info : tables_->GetAllTables()) {
      auto ltm = table_info->LockForRead();

      if (!ltm->visible_to_client() && !req->include_not_running()) {
        continue;
      }

      const auto& table_namespace_id = ltm->namespace_id();
      if (table_namespace_id.empty() ||
          (!req_namespace.id().empty() && req_namespace.id() != table_namespace_id)) {
        continue; // Skip tables from other namespaces.
      }

      if (req->has_name_filter()) {
        size_t found = ltm->name().find(req->name_filter());
        if (found == string::npos) {
          continue;
        }
      }

      RelationType relation_type;
      if (table_info->IsUserIndex(ltm)) {
        relation_type = INDEX_TABLE_RELATION;
      } else if (ltm->pb.is_matview()) {
        relation_type = MATVIEW_TABLE_RELATION;
      } else if (table_info->IsUserTable(ltm)) {
        relation_type = USER_TABLE_RELATION;
      } else if (table_info->IsColocationParentTable()) {
        if (!include_type[SYSTEM_TABLE_RELATION]) {
          continue;
        }
        relation_type = COLOCATED_PARENT_TABLE_RELATION;
      } else {
        relation_type = SYSTEM_TABLE_RELATION;
      }
      if (!include_type[relation_type]) {
        continue;
      }

      ListTablesResponsePB::TableInfo* table;

      if (!namespace_info || namespace_info->id() != table_namespace_id) {
        auto ns = FindNamespaceByIdUnlocked(table_namespace_id);
        if (!ns.ok()) {
          if (PREDICT_FALSE(FLAGS_TEST_return_error_if_namespace_not_found)) {
            VERIFY_NAMESPACE_FOUND(std::move(ns), resp);
          }
          LOG(WARNING) << "Unable to find namespace with id " << table_namespace_id
                       << " for table " << table_info->ToStringWithState();
          continue;
        }
        auto namespace_lock = (**ns).LockForRead();
        if (namespace_lock->pb.state() != SysNamespaceEntryPB::RUNNING) {
          LOG(WARNING) << "Namespace with id " << table_namespace_id << " for table "
                       << table_info->ToStringWithState() << " is in wrong state: "
                       << SysNamespaceEntryPB::State_Name(namespace_lock->pb.state());
          continue;
        }
        table = resp->add_tables();
        namespace_info = table->mutable_namespace_();
        namespace_info->set_id((**ns).id());
        namespace_info->set_name(namespace_lock->name());
        namespace_info->set_database_type(namespace_lock->pb.database_type());
      } else {
        table = resp->add_tables();
        *table->mutable_namespace_() = *namespace_info;
      }

      table->set_id(table_info->id());
      table->set_name(ltm->name());
      table->set_table_type(ltm->table_type());
      table->set_relation_type(relation_type);
      if (relation_type == INDEX_TABLE_RELATION) {
        table->set_indexed_table_id(table_info->indexed_table_id());
      }
      table->set_state(ltm->pb.state());

      if (table_info->ShouldLookupPgSchemaName(ltm)) {
        pg_tables.emplace_back(resp->tables().size() - 1, table_info);
      }

      if (table_info->colocated()) {
        table->mutable_colocated_info()->set_colocated(true);
        if (!table_info->IsColocationParentTable() && ltm->pb.has_parent_table_id()) {
          table->mutable_colocated_info()->set_parent_table_id(ltm->pb.parent_table_id());
        }
      }
      table->set_hidden(ltm->is_hidden());
    }
  }

  PgDbRelNamespaceMap pg_rel_nsp_cache;
  for (auto [index, table_info] : pg_tables) {
    const auto pg_tbl_oids_res = table_info->GetPgTableAllOids();
    if (pg_tbl_oids_res.ok()) {
      auto& table = (*resp->mutable_tables())[index];
      const auto pgschema_name_res =
          ysql_manager_->GetCachedPgSchemaName(*pg_tbl_oids_res, pg_rel_nsp_cache);
      if (!pgschema_name_res.ok() || pgschema_name_res->empty()) {
        // DOCDB_TABLE_NOT_COMMITTED is expected for orphaned / mid-DDL DocDB tables.
        const bool expected_not_committed = !pgschema_name_res.ok()
            && MasterError(pgschema_name_res.status()) == MasterErrorPB::DOCDB_TABLE_NOT_COMMITTED;
        (expected_not_committed ? LOG(INFO) : LOG(WARNING))
            << "Unable to find schema name for "
            << (expected_not_committed ? "not committed " : "")
            << "YSQL table " << table.namespace_().name()
            << "." << table.name() << " due to error: " << pgschema_name_res;
      } else {
        table.set_pgschema_name(*pgschema_name_res);
      }
    } else {
      // Usually it happens for test cases when YSQL IDs are randomly generated UUIDs.
      LOG(WARNING) << "Unable to get PG Oids from UUIDs for table "
                   << table_info->id() << ": " << pg_tbl_oids_res.status();
    }
  }

  return Status::OK();
}

scoped_refptr<TableInfo> CatalogManager::GetTableInfoUnlocked(const TableId& table_id) const {
  return tables_->FindTableOrNull(table_id);
}

scoped_refptr<TableInfo> CatalogManager::GetTableInfo(const TableId& table_id) const {
  SharedLock lock(mutex_);
  return GetTableInfoUnlocked(table_id);
}

std::unordered_map<TableId, TableInfoPtr> CatalogManager::GetTableInfos(
    const std::vector<TableId>& table_ids) {
  SharedLock lock(mutex_);
  std::unordered_map<TableId, TableInfoPtr> id_to_table;
  for (const auto& id : table_ids) {
    id_to_table[id] = GetTableInfoUnlocked(id);
  }
  return id_to_table;
}

scoped_refptr<TableInfo> CatalogManager::GetTableInfoFromNamespaceNameAndTableName(
    YQLDatabase db_type, const NamespaceName& namespace_name, const TableName& table_name,
    const PgSchemaName pg_schema_name) {
  SharedLock lock(mutex_);
  const auto ns = FindPtrOrNull(namespace_names_mapper_[db_type], namespace_name);
  if (!ns) {
    return nullptr;
  }

  if (db_type != YQL_DATABASE_PGSQL) {
    return FindPtrOrNull(table_names_map_, {ns->id(), table_name});
  }

  // db_type == YQL_DATABASE_PGSQL
  if (pg_schema_name.empty()) {
    return nullptr;
  }

  for (const auto& table : tables_->GetAllTables()) {
    auto ltm = table->LockForRead();

    if (!ltm->started_deleting() && ltm->namespace_id() == ns->id() &&
        boost::iequals(ltm->name(), table_name)) {
      auto tbl_pg_schema_name = LookupPgSchemaNameForTable(*table, ReadHybridTime());
      if (tbl_pg_schema_name && boost::iequals(*tbl_pg_schema_name, pg_schema_name)) {
        return table;
      }
    }
  }
  return nullptr;
}

Result<std::vector<scoped_refptr<TableInfo>>> CatalogManager::GetTableInfosForNamespace(
    const NamespaceId& namespace_id) const {
  std::vector<scoped_refptr<TableInfo>> table_infos;
  SharedLock lock(mutex_);
  for (const auto& table : tables_->GetAllTables()) {
    auto l = table->LockForRead();
    auto& table_pb = l->pb;

    if (!l->started_deleting() && table_pb.namespace_id() == namespace_id) {
      table_infos.push_back(table);
    }
  }

  return table_infos;
}

Status CatalogManager::CheckNoYsqlDdlVerificationInProgress(
    const NamespaceId& namespace_id) const {
  SharedLock lock(mutex_);
  for (const auto& table : tables_->GetAllTables()) {
    auto l = table->LockForRead();
    if (l->namespace_id() == namespace_id && l->has_ysql_ddl_txn_verifier_state()) {
      return STATUS_FORMAT(
          IllegalState, "Table $0 is undergoing DDL verification, retry later", table->id());
    }
  }
  return Status::OK();
}

std::vector<TableInfoPtr> CatalogManager::GetTables(
    GetTablesMode mode, PrimaryTablesOnly primary_tables_only) {
  std::vector<TableInfoPtr> result;
  // Note: TableInfoPtr has a namespace_name field which was introduced in version 2.3.0. The data
  // for this field is not backfilled (see GH17713/GH17712 for more details).
  {
    SharedLock lock(mutex_);
    if (primary_tables_only) {
      auto range = tables_->GetPrimaryTables();
      result.assign(range.begin(), range.end());
    } else {
      auto range = tables_->GetAllTables();
      result.assign(range.begin(), range.end());
    }
  }
  switch (mode) {
    case GetTablesMode::kAll:
      return result;
    case GetTablesMode::kRunning: {
      auto filter = [](const TableInfoPtr& table_info) { return !table_info->is_running(); };
      EraseIf(filter, &result);
      return result;
    }
    case GetTablesMode::kVisibleToClient: {
      auto filter = [](const TableInfoPtr& table_info) {
        return !table_info->LockForRead()->visible_to_client();
      };
      EraseIf(filter, &result);
      return result;
    }
  }
  FATAL_INVALID_ENUM_VALUE(GetTablesMode, mode);
}

TabletInfos CatalogManager::GetTablets() {
  TabletInfos result;
  {
    SharedLock lock(mutex_);
    result.reserve(tablet_map_->size());
    for (const auto& [_, tablet] : *tablet_map_) {
      result.push_back(tablet);
    }
  }
  return result;
}

void CatalogManager::GetAllNamespaces(
    std::vector<scoped_refptr<NamespaceInfo>>* namespaces, bool include_only_running_namespaces) {
  namespaces->clear();
  SharedLock lock(mutex_);
  for (const NamespaceInfoMap::value_type& e : namespace_ids_map_) {
    if (include_only_running_namespaces && e.second->state() != SysNamespaceEntryPB::RUNNING) {
      continue;
    }
    namespaces->push_back(e.second);
  }
}

void CatalogManager::GetAllUDTypes(std::vector<scoped_refptr<UDTypeInfo>>* types) {
  types->clear();
  SharedLock lock(mutex_);
  for (const UDTypeInfoMap::value_type& e : udtype_ids_map_) {
    types->push_back(e.second);
  }
}

std::vector<std::shared_ptr<MonitoredTask>> CatalogManager::GetRecentTasks() {
  return tasks_tracker_->GetTasks();
}

std::vector<std::shared_ptr<MonitoredTask>> CatalogManager::GetRecentJobs() {
  return jobs_tracker_->GetTasks();
}

Result<NamespaceId> CatalogManager::GetNamespaceId(
    YQLDatabase db_type, const NamespaceName& namespace_name) {
  SharedLock lock(mutex_);
  const auto ns = FindPtrOrNull(namespace_names_mapper_[db_type], namespace_name);
  SCHECK(ns, NotFound, Format("Namespace $0 of type $1 not found", namespace_name, db_type));
  return ns->id();
}

NamespaceName CatalogManager::GetNamespaceNameUnlocked(const NamespaceId& id) const  {
  const scoped_refptr<NamespaceInfo> ns = FindPtrOrNull(namespace_ids_map_, id);
  return ns == nullptr ? NamespaceName() : ns->name();
}

NamespaceName CatalogManager::GetNamespaceName(const NamespaceId& id) const {
  TRACE("Acquired catalog manager lock");
  SharedLock lock(mutex_);
  return GetNamespaceNameUnlocked(id);
}

NamespaceName CatalogManager::GetNamespaceNameUnlocked(
    const scoped_refptr<TableInfo>& table) const  {
  return GetNamespaceNameUnlocked(table->namespace_id());
}

NamespaceName CatalogManager::GetNamespaceName(const scoped_refptr<TableInfo>& table) const {
  return GetNamespaceName(table->namespace_id());
}

void CatalogManager::NotifyPrepareDeleteTransactionTabletFinished(
    const TabletInfoPtr& tablet, const std::string& msg, HideOnly hide_only,
    const LeaderEpoch& epoch) {
  if (!hide_only) {
    auto lock = tablet->LockForWrite();
    lock.mutable_data()->set_state(SysTabletsEntryPB::DELETED, msg);
    WARN_NOT_OK(sys_catalog_->Upsert(epoch, tablet.get()),
                "Failed to set tablet state to DELETED");
    lock.Commit();
  }

  // Transaction tablets have no data, so don't try to delete data.
  DeleteTabletReplicas(
      tablet, msg, hide_only, KeepData::kTrue,
      TransactionId::Nil() /* exclude_aborting_transaction_id */, epoch);
}

void CatalogManager::NotifyTabletDeleteFinished(
    const TabletServerId& tserver_uuid, const TabletId& tablet_id, const TableInfoPtr& table,
    const LeaderEpoch& epoch, server::MonitoredTaskState task_state) {
  auto ts_desc_result = master_->ts_manager()->LookupTSByUUID(tserver_uuid);
  if (!ts_desc_result.ok()) {
    LOG(WARNING) << "Unable to find tablet server " << tserver_uuid;
  } else {
    auto num_removed = ts_desc_result.get()->ClearPendingTabletDelete(tablet_id);
    if (num_removed == 0) {
      LOG(WARNING) << "Pending delete for tablet " << tablet_id << " in ts " << tserver_uuid
                   << " doesn't exist";
    }
  }
  if (task_state == server::MonitoredTaskState::kComplete) {
    CheckTableDeleted(table, epoch);
  }
}

Status CatalogManager::CreateTablegroup(
    const CreateTablegroupRequestPB* req, CreateTablegroupResponsePB* resp, rpc::RpcContext* rpc,
    const LeaderEpoch& epoch) {
  CreateTableRequestPB ctreq;
  CreateTableResponsePB ctresp;

  // Sanity check for PB fields.
  if (!req->has_id() || !req->has_namespace_id() || !req->has_namespace_name()) {
    Status s = STATUS(InvalidArgument, "Improper CREATE TABLEGROUP request (missing fields).");
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
  }

  // Use the tablegroup id as the prefix for the parent table id.
  TableId parent_table_id;
  TableName parent_table_name;
  auto ns_result = FindNamespaceById(req->namespace_id());
  if (!ns_result.ok()) {
    return SetupError(
        resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND, ns_result.status());
  }
  auto& ns = *ns_result;
  if (ns->colocated()) {
    parent_table_id = GetColocationParentTableId(req->id());
    parent_table_name = GetColocationParentTableName(req->id());
  } else {
    parent_table_id = GetTablegroupParentTableId(req->id());
    parent_table_name = GetTablegroupParentTableName(req->id());
  }
  if (req->has_transaction()) {
    ctreq.mutable_transaction()->CopyFrom(req->transaction());
    ctreq.set_ysql_yb_ddl_rollback_enabled(req->ysql_yb_ddl_rollback_enabled());

    if (req->has_sub_transaction_id()) {
      ctreq.set_sub_transaction_id(req->sub_transaction_id());
    }
  }
  ctreq.set_name(parent_table_name);
  ctreq.set_table_id(parent_table_id);
  ctreq.mutable_namespace_()->set_name(req->namespace_name());
  ctreq.mutable_namespace_()->set_id(req->namespace_id());
  ctreq.set_table_type(PGSQL_TABLE_TYPE);
  ctreq.set_tablegroup_id(req->id());
  ctreq.set_tablespace_id(req->tablespace_id());

  YBSchemaBuilder schema_builder;
  schema_builder.AddColumn("parent_column")->Type(DataType::BINARY)->PrimaryKey();
  YBSchema ybschema;
  CHECK_OK(schema_builder.Build(&ybschema));
  auto schema = yb::client::internal::GetSchema(ybschema);
  SchemaToPB(schema, ctreq.mutable_schema());
  if (!FLAGS_TEST_tablegroup_master_only) {
    ctreq.mutable_schema()->mutable_table_properties()->set_is_transactional(true);
  }

  // Create a parent table, which will create the tablet and the tablegroup in-memory entity.
  Status s = CreateTable(&ctreq, &ctresp, rpc, epoch);
  resp->set_parent_table_id(ctresp.table_id());
  resp->set_parent_table_name(parent_table_name);

  // Carry over error.
  if (ctresp.has_error()) {
    resp->mutable_error()->Swap(ctresp.mutable_error());
  }

  // We do not lock here so it is technically possible that the table was already created.
  // If so, there is nothing to do so we just ignore the "AlreadyPresent" error.
  if (!s.ok() && !s.IsAlreadyPresent()) {
    LOG(WARNING) << "Tablegroup creation failed: " << s.ToString();
  }
  return s;
}

Status CatalogManager::DeleteTablegroup(const DeleteTablegroupRequestPB* req,
                                        DeleteTablegroupResponsePB* resp,
                                        rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  LOG(INFO) << "Servicing DeleteTablegroup request from " << RequestorString(rpc) << ": "
            << req->ShortDebugString();

  DeleteTableRequestPB dtreq;
  DeleteTableResponsePB dtresp;

  // Sanity check for PB fields
  if (!req->has_id()) {
    Status s = STATUS(InvalidArgument, "Improper DELETE TABLEGROUP request (missing fields).");
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
  }

  // Use the tablegroup id as the prefix for the parent table id.
  TableId parent_table_id;
  TableName parent_table_name;
  {
    SharedLock lock(mutex_);
    const auto* tablegroup = tablegroup_manager_->Find(req->id());

    if (!tablegroup) {
      return SetupError(
          resp->mutable_error(),
          MasterErrorPB::OBJECT_NOT_FOUND,
          STATUS_FORMAT(InvalidArgument, "Tablegroup with ID $0 does not exist", req->id()));
    }

    if (!tablegroup->IsEmpty()) {
      if (!req->has_ysql_yb_ddl_rollback_enabled()) {
        return SetupError(
            resp->mutable_error(),
            MasterErrorPB::INVALID_REQUEST,
            STATUS(InvalidArgument, "Cannot delete tablegroup, it still has tables in it"));
      }

      // Check whether the tables in this tablegroup are marked for deletion.
      const auto tables = tablegroup->ChildTableIds();
      for (const auto& tableid : tables) {
        const auto table = tables_->FindTableOrNull(tableid);
        if (!table) {
          return SetupError(
              resp->mutable_error(),
              MasterErrorPB::OBJECT_NOT_FOUND,
              STATUS_FORMAT(NotFound, "Table with ID $0 in tablegroup $1 does not exist",
                  tableid, req->id()));
        }

        if (!table->IsBeingDroppedDueToDdlTxn(req->transaction().transaction_id(),
                                              /*txn_success=*/true)) {
          return SetupError(
              resp->mutable_error(),
              MasterErrorPB::INVALID_REQUEST,
              STATUS_FORMAT(
                  InvalidArgument, "Cannot delete non-empty tablegroup, table $0 is not deleted",
                  tableid));
        }
      }
    }

    scoped_refptr<NamespaceInfo> ns = FindPtrOrNull(namespace_ids_map_, tablegroup->database_id());
    if (ns == nullptr) {
      Status s = STATUS_FORMAT(
          NotFound, "Could not find namespace by namespace id $0.",
          tablegroup->database_id());
      return SetupError(resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND, s);
    }
    if (ns->colocated()) {
      parent_table_id = GetColocationParentTableId(req->id());
      parent_table_name = GetColocationParentTableName(req->id());
    } else {
      parent_table_id = GetTablegroupParentTableId(req->id());
      parent_table_name = GetTablegroupParentTableName(req->id());
    }
  }

  dtreq.mutable_table()->set_table_name(parent_table_name);
  dtreq.mutable_table()->set_table_id(parent_table_id);
  dtreq.set_is_index_table(false);
  dtreq.mutable_transaction()->CopyFrom(req->transaction());
  dtreq.set_ysql_yb_ddl_rollback_enabled(req->ysql_yb_ddl_rollback_enabled());
  if (req->has_sub_transaction_id()) {
    dtreq.set_sub_transaction_id(req->sub_transaction_id());
  }

  // Delete the parent table.
  // This will also delete the tablegroup tablet, as well as the tablegroup entity.
  Status s = DeleteTable(&dtreq, &dtresp, rpc, epoch);
  resp->set_parent_table_id(dtresp.table_id());

  // Carry over error.
  if (dtresp.has_error()) {
    resp->mutable_error()->Swap(dtresp.mutable_error());
    return s;
  }

  LOG(INFO) << "Deleted tablegroup " << req->id();
  return s;
}

Status CatalogManager::ListTablegroups(const ListTablegroupsRequestPB* req,
                                       ListTablegroupsResponsePB* resp,
                                       rpc::RpcContext* rpc) {
  SharedLock lock(mutex_);

  if (!req->has_namespace_id()) {
    Status s = STATUS(InvalidArgument, "Improper ListTablegroups request (missing fields).");
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
  }

  const auto tablegroups =
      VERIFY_RESULT(tablegroup_manager_->ListForDatabase(req->namespace_id()));

  for (const auto& tablegroup : tablegroups) {
    TablegroupIdentifierPB *tg = resp->add_tablegroups();
    tg->set_id(tablegroup->id());
    tg->set_namespace_id(tablegroup->database_id());
  }
  return Status::OK();
}

Status CatalogManager::CreateNamespace(const CreateNamespaceRequestPB* req,
                                       CreateNamespaceResponsePB* resp,
                                       rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  Status return_status;

  // Copy the request, so we can fill in some defaults.
  LOG(INFO) << "CreateNamespace from " << RequestorString(rpc)
            << ": " << req->DebugString();

  scoped_refptr<NamespaceInfo> ns;
  std::vector<TableInfoPtr> pgsql_tables;
  TransactionMetadata txn;
  const auto db_type = GetDatabaseType(*req);
  NamespaceInfo::WriteLock ns_l;
  const bool is_ysql_major_upgrade_in_progress = ysql_manager_->IsMajorUpgradeInProgress();

  {
    LockGuard lock(mutex_);
    TRACE("Acquired catalog manager lock");

    // Validate the user request.
    auto check_ns_errors = [req, resp, db_type, is_ysql_major_upgrade_in_progress](
                               const scoped_refptr<NamespaceInfo>& ns, bool by_id) -> Status {
      Status return_status;
      if (is_ysql_major_upgrade_in_progress) {
        // During a major YSQL upgrade, each *system* namespace (template1, template0,
        // postgres, yugabyte, and system_platform) is "created" twice: once by initdb, and then
        // once again after a DROP DATABASE that's part of upstream Postgres's dump and restore
        // process. In both cases, the namespace must already exist in DocDB for the prior version,
        // and we reuse it. Therefore, it's an error if ns is nullptr.
        //
        // The first time through this process, ysql_next_major_version_state is NEXT_VER_RUNNING.
        // The second time, it's NEXT_VER_DELETED, as a means to work around the fact we're only
        // effectively "dropping" and "recreating" the not-yet-in-use current-version namespace.
        //
        // User-created namespaces are expected to be "created" once by pg_restore. In this case,
        // again, the DocDB namespace already exists for the prior version, and we will re-use it.
        if (ns == nullptr) {
          std::string context;
          if (by_id) {
            context = "No new namespaces can be created";
          } else {
            context = "Namespace is unexpectedly missing from the namespace names mapper";
          }
          return_status =
              STATUS(IllegalState, StrCat(context, " during a major YSQL upgrade"));
          return SetupError(
              resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND, return_status);
        }
        RSTATUS_DCHECK_EQ(
            ns->name(), req->name(), InternalError,
            Format(
                "Namespace created during a major YSQL upgrade had $0 "
                "that matched a different namespace $1",
                by_id ? "an ID" : "a name", by_id ? "name" : "ID"));
      } else if (ns != nullptr) {
        // If this is the by-id case, and PG OID collision happens, use the PG error code:
        // YB_PG_DUPLICATE_DATABASE to signal PG backend to retry CREATE DATABASE using the next
        // available OID. Otherwise, don't set a customized error code in the return status.
        // This is the default behavior of STATUS().
        resp->set_id(ns->id());
        auto pg_createdb_oid_collision_errcode =
            PgsqlError(YBPgErrorCode::YB_PG_DUPLICATE_DATABASE);
        if (by_id) {
          return_status = STATUS(
              AlreadyPresent, Format("Keyspace with id '$0' already exists", req->namespace_id()),
              Slice(),
              db_type == YQL_DATABASE_PGSQL ? &pg_createdb_oid_collision_errcode : nullptr);
        } else {
          return_status =
              STATUS_FORMAT(AlreadyPresent, "Keyspace '$0' already exists", req->name());
        }
        LOG(WARNING) << "Found keyspace: " << ns->id()
                     << ". Failed creating keyspace with error: " << return_status.ToString()
                     << " Request:\n"
                     << req->DebugString();
        return SetupError(
            resp->mutable_error(), MasterErrorPB::NAMESPACE_ALREADY_PRESENT, return_status);
      }
      return Status::OK();
    };

    // Verify that the namespace with same id does not already exist, except in the case of ysql
    // major catalog upgrade, in which case it will be reused.
    ns = FindPtrOrNull(namespace_ids_map_, req->namespace_id());
    RETURN_NOT_OK(check_ns_errors(ns, true /* by_id */));

    // Use the by name namespace map to enforce global uniqueness for both YCQL keyspaces and YSQL
    // databases.  Although postgres metadata normally enforces db name uniqueness, it fails in
    // case of concurrent CREATE DATABASE requests in different sessions.
    ns = FindPtrOrNull(namespace_names_mapper_[db_type], req->name());
    RETURN_NOT_OK(check_ns_errors(ns, false /* by_id */));

    // Enforce the QoS database count limit for YSQL databases.
    if (FLAGS_enable_qos && FLAGS_qos_max_db_count > 0 &&
        db_type == YQL_DATABASE_PGSQL && !is_ysql_major_upgrade_in_progress) {
      int non_template_count = 0;
      for (const auto& [name, ns_info] : namespace_names_mapper_[YQL_DATABASE_PGSQL]) {
        if (name == "template0" || name == "template1") {
          continue;
        }
        if (ns_info->id() == kPgSequencesDataNamespaceId) {
          continue;
        }
        auto state = ns_info->state();
        if (state != SysNamespaceEntryPB::DELETED &&
            state != SysNamespaceEntryPB::FAILED) {
          ++non_template_count;
        }
      }
      if (non_template_count >= FLAGS_qos_max_db_count) {
        Status s = STATUS_FORMAT(
            InvalidArgument,
            "Too many databases: $0 non-template databases already exist, "
            "limit is $1 (qos_max_db_count). Drop unused databases or "
            "increase the limit.",
            non_template_count, FLAGS_qos_max_db_count);
        return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_REQUEST, s);
      }
    }

    // Add the new namespace.

    // Create unique id for this new namespace, unless it already exists in the online ysql major
    // version catalog upgrade case.
    if (!ysql_manager_->IsMajorUpgradeInProgress()) {
      NamespaceId new_id = !req->namespace_id().empty()
                               ? req->namespace_id()
                               : GenerateIdUnlocked(SysRowEntryType::NAMESPACE);
      ns = new NamespaceInfo(new_id, tasks_tracker_);
    }
    ns_l = ns->LockForWrite();
    SysNamespaceEntryPB *metadata = &ns_l.mutable_data()->pb;
    // Non-zero only when reusing the namespace during ysql major upgrade.
    const auto prev_next_normal_pg_oid = metadata->next_normal_pg_oid();
    metadata->set_name(req->name());
    metadata->set_database_type(db_type);
    metadata->set_colocated(req->colocated());
    // Note that during online ysql major version catalog upgrade, a namespace whose current-version
    // catalogs are being prepared will switch into state PREPARING. This is safe because DDLs are
    // not allowed during the upgrade.
    metadata->set_state(SysNamespaceEntryPB::PREPARING);
    if (is_ysql_major_upgrade_in_progress && db_type == YQL_DATABASE_PGSQL) {
      // Distinguishes this PREPARING from an abandoned creation's, which the loader must reap.
      metadata->set_ysql_next_major_version_state(SysNamespaceEntryPB::NEXT_VER_PREPARING);
    }

    // For namespace created for a Postgres database, save the list of tables and indexes for
    // for the database that need to be copied.
    if (db_type == YQL_DATABASE_PGSQL) {
      if (req->source_namespace_id().empty()) {
        metadata->set_next_normal_pg_oid(req->next_pg_oid());
      } else {
        const auto source_oid = GetPgsqlDatabaseOid(req->source_namespace_id());
        if (!source_oid.ok()) {
          return SetupError(resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND,
                            source_oid.status());
        }
        for (const auto& table : tables_->GetAllTables()) {
          // The expectation is that we're copying "all" of the PG tables from the source namespace
          // to the target namespace. There are 3 situations in which we copy a namespace:
          //  1) initdb, during a clean install
          //  2) initdb, running as part of a major YSQL upgrade
          //  3) steady state in either case (post-universe-creation, or post-upgrade)
          //
          // What does "all" mean in these cases?
          //  * In case #1, it means all PG tables, though they will all be current-version catalog
          //    tables.
          //  * In case #2, it means only current-version system catalog tables, because prior-
          //    version catalog tables and user tables (which do not have a version) have already
          //    been added to the namespace previously.
          //  * In case #3, it means all PG tables. Valid tables are either current-version catalog
          //    tables, or user tables (which do not have a version). Any prior-version catalog
          //    tables are around just because they haven't been cleaned up yet.
          //
          // So in case #2, we must accept only current-version catalog tables.
          const auto& table_id = table->id();
          if (IsPgsqlId(table_id) && VERIFY_RESULT(GetPgsqlDatabaseOid(table_id)) == *source_oid) {
            if (IsPriorVersionYsqlCatalogTable(table_id)) {
              continue;
            }
            pgsql_tables.push_back(table);
          }
        }

        scoped_refptr<NamespaceInfo> source_ns = FindPtrOrNull(namespace_ids_map_,
                                                               req->source_namespace_id());
        if (!source_ns) {
          return SetupError(resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND,
                            STATUS(NotFound, "Source keyspace not found",
                                   req->source_namespace_id()));
        }
        if (FLAGS_ysql_enable_pg_per_database_oid_allocator) {
          metadata->set_next_normal_pg_oid(kPgFirstNormalObjectId);
        } else {
          auto source_ns_lock = source_ns->LockForRead();
          metadata->set_next_normal_pg_oid(source_ns_lock->pb.next_normal_pg_oid());
        }
      }
      // Never move the OID counter back: reusing OIDs of dropped relations reuses their DocDB
      // table ids, which tservers may still map to deleted tablets.
      metadata->set_next_normal_pg_oid(
          std::max(metadata->next_normal_pg_oid(), prev_next_normal_pg_oid));
    }

    // NS with a Transaction should be rolled back if the transaction does not get Committed.
    // Store this on the NS for now and use it later.
    if (req->has_transaction() && PREDICT_TRUE(FLAGS_enable_transactional_ddl_gc)) {
      metadata->mutable_transaction()->CopyFrom(req->transaction());
      txn = VERIFY_RESULT(TransactionMetadata::FromPB(req->transaction()));
      RSTATUS_DCHECK(!txn.status_tablet.empty(), Corruption, "Given incomplete Transaction");
    }

    // Add the namespace to the in-memory map for the assignment.
    namespace_ids_map_[ns->id()] = ns;
    namespace_names_mapper_[db_type][req->name()] = ns;

    resp->set_id(ns->id());
  }
  TRACE("Inserted new keyspace info into CatalogManager maps");

  // Update the on-disk system catalog.
  return_status = sys_catalog_->Upsert(leader_ready_term(), ns);
  if (!return_status.ok()) {
    ns_l.Unlock();
    LOG(WARNING) << "Keyspace creation failed:" << return_status.ToString();
    if (!is_ysql_major_upgrade_in_progress) {
      RemoveNamespaceFromMaps(db_type, ns->id(), req->name());
    }
    return CheckIfNoLongerLeaderAndSetupError(return_status, resp);
  }
  TRACE("Wrote keyspace to sys-catalog");
  // Commit the namespace in-memory state.
  ns_l.Commit();

  LOG(INFO) << "Created keyspace " << ns->ToString();

  if (req->has_creator_role_name()) {
    RETURN_NOT_OK(permissions_manager_->GrantPermissions(
        req->creator_role_name(),
        get_canonical_keyspace(req->name()),
        req->name() /* resource name */,
        req->name() /* keyspace name */,
        all_permissions_for_resource(ResourceType::KEYSPACE),
        ResourceType::KEYSPACE,
        resp));
  }

  // Pre-Colocation GA colocated databases need to create a parent tablet to serve as the base
  // storage location along with creation of the colocated database.
  if (PREDICT_TRUE(FLAGS_ysql_legacy_colocated_database_creation) && req->colocated()) {
    CreateTableRequestPB req;
    CreateTableResponsePB resp;
    const auto parent_table_id = GetColocatedDbParentTableId(ns->id());
    const auto parent_table_name = GetColocatedDbParentTableName(ns->id());
    req.set_name(parent_table_name);
    req.set_table_id(parent_table_id);
    req.mutable_namespace_()->set_name(ns->name());
    req.mutable_namespace_()->set_id(ns->id());
    req.set_table_type(GetTableTypeForDatabase(ns->database_type()));
    req.set_is_colocated_via_database(true);

    YBSchemaBuilder schema_builder;
    schema_builder.AddColumn("parent_column")->Type(DataType::BINARY)->PrimaryKey();
    YBSchema ybschema;
    CHECK_OK(schema_builder.Build(&ybschema));
    auto schema = yb::client::internal::GetSchema(ybschema);
    SchemaToPB(schema, req.mutable_schema());
    req.mutable_schema()->mutable_table_properties()->set_is_transactional(true);

    // create a parent table, which will create the tablet.
    Status s = CreateTable(&req, &resp, rpc, epoch);
    // We do not lock here so it is technically possible that the table was already created.
    // If so, there is nothing to do so we just ignore the "AlreadyPresent" error.
    if (!s.ok() && !s.IsAlreadyPresent()) {
      LOG(WARNING) << "Keyspace creation failed:" << s.ToString();
      // TODO: We should verify this behavior works end-to-end.
      // Diverging in-memory state from disk so the user can issue a delete if no new leader.
      auto l = ns->LockForWrite();
      SysNamespaceEntryPB& metadata = ns->mutable_metadata()->mutable_dirty()->pb;
      metadata.set_state(SysNamespaceEntryPB::FAILED);
      l.Commit();
      return s;
    }
  }

  std::sort(pgsql_tables.begin(), pgsql_tables.end(), [](const auto& lhs, const auto& rhs) {
    return lhs->id() < rhs->id();
  });

  if (db_type == YQL_DATABASE_PGSQL) {
    LOG(INFO) << "Keyspace create enqueued for later processing: " << ns->ToString();
    RETURN_NOT_OK(background_tasks_thread_pool_->SubmitFunc(std::bind(
        &CatalogManager::ProcessPendingNamespace, this, ns->id(), pgsql_tables, txn, epoch)));
    return Status::OK();
  } else {
    auto l = ns->LockForWrite();
    SysNamespaceEntryPB& metadata = ns->mutable_metadata()->mutable_dirty()->pb;
    if (metadata.state() == SysNamespaceEntryPB::PREPARING) {
      metadata.set_state(SysNamespaceEntryPB::RUNNING);
      return_status = sys_catalog_->Upsert(leader_ready_term(), ns);
      if (!return_status.ok()) {
        // Diverging in-memory state from disk so the user can issue a delete if no new leader.
        LOG(WARNING) << "Keyspace creation failed:" << return_status.ToString();
        metadata.set_state(SysNamespaceEntryPB::FAILED);
        return_status = CheckIfNoLongerLeaderAndSetupError(return_status, resp);
      } else {
        TRACE("Activated keyspace in sys-catalog");
        LOG(INFO) << "Activated keyspace: " << ns->ToString();
      }
      // Commit the namespace in-memory state.
      l.Commit();
    } else {
      LOG(WARNING) << "Keyspace has invalid state (" << metadata.state() << "), aborting create";
    }
  }
  return return_status;
}

void CatalogManager::ProcessPendingNamespace(
    const NamespaceId& id,
    const std::vector<TableInfoPtr>& template_tables,
    const TransactionMetadata& txn,
    const LeaderEpoch& epoch) {
  LOG(INFO) << "ProcessPendingNamespace started for " << id;

  // Ensure that we are the leader and our view of the term does not change while handling DDL
  // operations (to avoid losing and regaining leadership, and having the catalog loaders run).
  SCOPED_LEADER_SHARED_LOCK(l, this);
  if (!l.IsInitializedAndIsLeader()) {
    LOG(WARNING) << l.failed_status_string();
    // Don't try again, we have to reset in-memory state after losing leader election.
    return;
  }
  auto term = leader_ready_term();

  if (PREDICT_FALSE(FLAGS_TEST_hang_on_namespace_transition)) {
    TEST_SYNC_POINT("CatalogManager::ProcessPendingNamespace:Fail");
    LOG(INFO) << "Artificially waiting (" << FLAGS_catalog_manager_bg_task_wait_ms
              << "ms) on namespace creation for " << id;
    SleepFor(MonoDelta::FromMilliseconds(FLAGS_catalog_manager_bg_task_wait_ms));
    WARN_NOT_OK(
        background_tasks_thread_pool_->SubmitFunc(std::bind(
            &CatalogManager::ProcessPendingNamespace, this, id, template_tables, txn, epoch)),
        "Could not submit ProcessPendingNamespaces to thread pool");
    return;
  }

  auto ns_res = FindNamespaceById(id);
  if (!ns_res.ok()) {
    LOG(WARNING) << Format(
        "Pending namespace with id $0 not found in ids map, cannot finish namespace creation",
        id);
    return;
  }
  auto& ns = **ns_res;

  // Copy the system tables necessary to create this namespace.  This can be time-intensive.
  Status status = CopyPgsqlSysTables(ns, template_tables, epoch);
  // All work is done, change the namespace state regardless of success or failure.
  auto ns_write_lock = ns.LockForWrite();
  SysNamespaceEntryPB& metadata = ns_write_lock.mutable_data()->pb;
  if (metadata.state() != SysNamespaceEntryPB::PREPARING) {
    LOG(DFATAL) << "Bad keyspace state (" << metadata.state() << "), abandoning creation work for "
                << ns.ToString();
    return;
  }
  auto cleanup = ScopeExit([this, &status, &ns_write_lock, &ns, &metadata] {
    if (status.ok()) return;
    TRACE("Handling failed keyspace creation");
    // Do not set on-disk state here. The loader treats the PREPARING state as FAILED.
    if (ysql_manager_->IsMajorUpgradeInProgress()) {
      metadata.set_ysql_next_major_version_state(SysNamespaceEntryPB::NEXT_VER_FAILED);
      ns_write_lock.Commit();
      // During a major version upgrade, we must not remove the namespace from the in-memory maps,
      // so return early.
      return;
    }
    metadata.set_state(SysNamespaceEntryPB::FAILED);
    ns_write_lock.Commit();
    LOG(WARNING) << status.ToString();
    LockGuard lock(mutex_);
    // Remove entry from the by-name map. For YSQL postgres clients cannot issue a DROP
    // DATABASE command at this point because postgres will not commit the metadata for this
    // database to its catalogs. So allow users to create a database with the same name.
    namespace_names_mapper_[ns.database_type()].erase(ns.name());
  });

  if (!status.ok()) {
    status = status.CloneAndPrepend("Error copying PGSQL system tables for pending namespace");
    return;
  }

  metadata.set_state(SysNamespaceEntryPB::RUNNING);
  metadata.set_ysql_next_major_version_state(SysNamespaceEntryPB::NEXT_VER_RUNNING);
  status = sys_catalog_->Upsert(term, &ns);
  if (!status.ok()) {
    status = status.CloneAndPrepend(Format(
        "An error occurred while modifying keyspace to $0 in sys-catalog", metadata.state()));
    return;
  }
  TRACE("Done processing keyspace");
  LOG(INFO) << "Processed keyspace: " << ns.ToString();
  auto has_transaction = metadata.has_transaction();
  ns_write_lock.Commit();
  if (has_transaction) {
    LOG(INFO) << "Enqueuing keyspace for Transaction Verification: " << ns.ToString()
              << ", txn_id: " << txn.transaction_id;
    ScheduleVerifyNamespacePgLayer(txn, *ns_res, epoch);
  }
}

void CatalogManager::ScheduleVerifyNamespacePgLayer(
    TransactionMetadata txn, NamespaceInfoPtr ns, const LeaderEpoch& epoch) {
  auto when_done = [this, ns, txn_id = txn.transaction_id, epoch](Result<bool> result) {
    WARN_NOT_OK(VerifyNamespacePgLayer(ns, txn_id, result, epoch), "VerifyNamespacePgLayer");
  };
  NamespaceVerificationTask::CreateAndStartTask(
      *this, ns, txn, std::move(when_done), sys_catalog_, master_->client_future(),
      *master_->messenger(), epoch);
}

Status CatalogManager::VerifyNamespacePgLayer(scoped_refptr<NamespaceInfo> ns,
                                              TransactionId txn_id,
                                              Result<bool> exists,
                                              const LeaderEpoch& epoch) {
  if (!exists.ok()) {
    return exists.status();
  }
  auto l = ns->LockForWrite();
  SysNamespaceEntryPB& metadata = ns->mutable_metadata()->mutable_dirty()->pb;

  if (exists.get()) {
    // Passed checks.  Remove the transaction from the entry since we're done processing it.
    SCHECK_EQ(metadata.state(), SysNamespaceEntryPB::RUNNING, Aborted,
              Format("Invalid Namespace state ($0), abandoning transaction GC work for $1",
                 SysNamespaceEntryPB_State_Name(metadata.state()), ns->ToString()));
    metadata.clear_transaction();
    RETURN_NOT_OK(sys_catalog_->Upsert(leader_ready_term(), ns));
    LOG(INFO) << "Namespace transaction succeeded: " << ns->ToString() << ", txn_id: " << txn_id;
    // Commit the namespace in-memory state.
    l.Commit();
  } else {
    // Transaction failed.  We need to delete this Database now.
    SCHECK(metadata.state() == SysNamespaceEntryPB::RUNNING ||
           metadata.state() == SysNamespaceEntryPB::FAILED, Aborted,
           Format("Invalid Namespace state ($0), aborting delete.",
                      SysNamespaceEntryPB_State_Name(metadata.state()), ns->ToString()));
    LOG(INFO) << "Namespace transaction failed, deleting: " << ns->ToString()
              << ", txn_id: " << txn_id;
    metadata.set_state(SysNamespaceEntryPB::DELETING);
    metadata.clear_transaction();
    // Persist DELETING first. A failed write rolls back the COW state and leaves the maps
    // unchanged; restart re-enqueues verification from the still-RUNNING catalog entry.
    RETURN_NOT_OK(sys_catalog_->Upsert(leader_ready_term(), ns));
    l.Commit();
    // PG cannot DROP a database whose CREATE never committed, so a same-name retry must not
    // wait for async cleanup. Keep the by-id tombstone: copied catalog tables still use this
    // OID, and PG already retries with the next OID on YB_PG_DUPLICATE_DATABASE.
    ReleaseNamespaceNameIfOwned(ns);
    RETURN_NOT_OK(background_tasks_thread_pool_->SubmitFunc(
        std::bind(&CatalogManager::DeleteYsqlDatabaseAsync, this, ns, epoch)));
  }
  return Status::OK();
}

Status CatalogManager::TEST_FailNamespacePgVerification(const NamespaceId& ns_id) {
  auto ns = VERIFY_RESULT(FindNamespaceById(ns_id));
  return VerifyNamespacePgLayer(
      ns, TransactionId::Nil(), false /* exists */, GetLeaderEpochInternal());
}

// Get the information about an in-progress create operation.
Status CatalogManager::IsCreateNamespaceDone(const IsCreateNamespaceDoneRequestPB* req,
                                             IsCreateNamespaceDoneResponsePB* resp) {
  auto ns_pb = req->namespace_();

  // 1. Lookup the namespace and verify it exists.
  TRACE("Looking up keyspace");
  auto ns = VERIFY_NAMESPACE_FOUND(FindNamespace(ns_pb), resp);

  TRACE("Locking keyspace");
  auto l = ns->LockForRead();
  auto metadata = l->pb;

  switch (metadata.state()) {
    // Success cases. Done and working.
    case SysNamespaceEntryPB::RUNNING:
      if (PREDICT_FALSE(!FLAGS_ysql_legacy_colocated_database_creation) || !ns->colocated()) {
        resp->set_done(true);
      } else {
        // Verify system table created as well, if colocated.
        IsCreateTableDoneRequestPB table_req;
        IsCreateTableDoneResponsePB table_resp;
        const auto parent_table_id = GetColocatedDbParentTableId(ns->id());
        table_req.mutable_table()->set_table_id(parent_table_id);
        l.Unlock();
        auto s = IsCreateTableDone(&table_req, &table_resp);
        resp->set_done(table_resp.done());
        if (!s.ok()) {
          if (table_resp.has_error()) {
            resp->mutable_error()->Swap(table_resp.mutable_error());
          }
          return s;
        }
      }
      break;
    // These states indicate that a create completed but a subsequent remove was requested.
    case SysNamespaceEntryPB::DELETING:
    case SysNamespaceEntryPB::DELETED:
      resp->set_done(true);
      if (ns->database_type() == YQL_DATABASE_PGSQL) {
        return SetupError(resp->mutable_error(), MasterErrorPB::INTERNAL_ERROR,
            STATUS(InternalError,
                "Namespace Create Failed: The namespace is in process "
                "of deletion due to internal error."));
      }
      break;
    // Pending cases.  NOT DONE
    case SysNamespaceEntryPB::PREPARING:
      // A failed new-version catalog copy leaves the namespace PREPARING with NEXT_VER_FAILED, set
      // by ProcessPendingNamespace on error or by NamespaceLoader::Visit after a master failover.
      if (metadata.ysql_next_major_version_state() == SysNamespaceEntryPB::NEXT_VER_FAILED) {
        resp->set_done(true);
        return SetupError(resp->mutable_error(), MasterErrorPB::UNKNOWN_ERROR,
            STATUS(InternalError,
                "Namespace Create Failed: YSQL major upgrade catalog copy failed"));
      }
      resp->set_done(false);
      break;
    // Failure cases.  Done, but we need to give the user an error message.
    case SysNamespaceEntryPB::FAILED:
      resp->set_done(true);
      return SetupError(resp->mutable_error(), MasterErrorPB::UNKNOWN_ERROR, STATUS(InternalError,
              "Namespace Create Failed: not onlined."));
    default:
      Status s = STATUS_FORMAT(IllegalState, "IsCreateNamespaceDone failure: state=$0",
                               SysNamespaceEntryPB_State_Name(metadata.state()));
      LOG(WARNING) << s.ToString();
      resp->set_done(true);
      return SetupError(resp->mutable_error(), MasterErrorPB::UNKNOWN_ERROR, s);
  }

  return Status::OK();
}

Status CatalogManager::DeleteNamespace(const DeleteNamespaceRequestPB* req,
                                       DeleteNamespaceResponsePB* resp,
                                       rpc::RpcContext* rpc,
                                       const LeaderEpoch& epoch) {
  auto status = DoDeleteNamespace(req, resp, rpc, epoch);
  if (!status.ok()) {
    return SetupError(resp->mutable_error(), status);
  }
  return status;
}

Status CatalogManager::CheckIfDatabaseHasReplication(const scoped_refptr<NamespaceInfo>& database) {
  SharedLock lock(mutex_);
  for (const auto& table : tables_->GetAllTables()) {
    auto ltm = table->LockForRead();
    if (ltm->namespace_id() != database->id() || ltm->started_deleting()) {
      continue;
    }
    if (xcluster_manager_->IsTableReplicated(table->id())) {
      LOG(WARNING) << "Error deleting database: " << database->id() << ", table: " << table->id()
                   << " is under replication"
                   << ". Cannot delete a database that contains tables under replication.";
      return STATUS_FORMAT(
          InvalidCommand, Format(
                              "Table: $0 is under replication. Cannot delete a database that "
                              "contains tables under replication.",
                              table->id()));
    }
  }
  return Status::OK();
}

Status CatalogManager::DoDeleteNamespace(const DeleteNamespaceRequestPB* req,
                                         DeleteNamespaceResponsePB* resp,
                                         rpc::RpcContext* rpc,
                                         const LeaderEpoch& epoch) {
  LOG(INFO) << "Servicing DeleteNamespace request from " << RequestorString(rpc)
            << ": " << req->ShortDebugString();

  // Lookup the namespace and verify if it exists.
  TRACE("Looking up keyspace");
  auto ns = VERIFY_RESULT(FindNamespace(req->namespace_()));

  if (req->has_database_type() && req->database_type() != ns->database_type()) {
    // Could not find the right database to delete.
    return STATUS(NotFound, "Keyspace not found", ns->name(),
                  MasterError(MasterErrorPB::NAMESPACE_NOT_FOUND));
  }
  {
    // Don't allow deletion if the namespace is in a transient state.
    auto cur_state = ns->state();
    if (ysql_manager_->IsMajorUpgradeInProgress()) {
      // User attempts to delete the namespace come from a user facing pg backend which is blocked
      // from updating the catalog, so they can never reach here.
      //
      // Only the upgrade process can reach here, and it only "deletes" the new major version's
      // namespace. In Yugabyte, we track the deleted state, and delete the new major version's
      // catalog tables, without deleting the namespace itself, or touching the old major version's
      // catalog tables or any user tables.
      SCHECK_FORMAT(cur_state == SysNamespaceEntryPB::RUNNING, IllegalState,
                    "Deleting the namespace for the new YSQL version isn't allowed if the primary "
                    "state of the namespace isn't RUNNING. Current state is $0",
                    SysNamespaceEntryPB::State_Name(cur_state));
      // Note that if the ysql next major version state enters state FAILED, we would expect the
      // user to roll back (deleting all signs of the new ysql major catalog) before trying
      // another major YSQL upgrade.
      auto cur_ysql_next_major_version_state = ns->ysql_next_major_version_state();
      SCHECK_FORMAT(cur_ysql_next_major_version_state == SysNamespaceEntryPB::NEXT_VER_RUNNING,
                    IllegalState,
                    "Deleting the namespace for the new YSQL version isn't allowed if the upgrade "
                    "state isn't RUNNING. Current upgrade state is $0",
                    SysNamespaceEntryPB::YsqlNextMajorVersionState_Name(
                        cur_ysql_next_major_version_state));

      SCHECK_EQ(
          ns->database_type(), YQL_DATABASE_PGSQL, IllegalState,
          "keyspace deletion during a major YSQL upgrade is not allowed");
    } else if (
        cur_state != SysNamespaceEntryPB::RUNNING && cur_state != SysNamespaceEntryPB::FAILED) {
      if (cur_state == SysNamespaceEntryPB::DELETED) {
        return STATUS(NotFound, "Keyspace already deleted", ns->name(),
                      MasterError(MasterErrorPB::NAMESPACE_NOT_FOUND));
      } else {
        return STATUS_EC_FORMAT(
            TryAgain, MasterError(MasterErrorPB::IN_TRANSITION_CAN_RETRY),
            "Namespace deletion not allowed when State = $0",
            SysNamespaceEntryPB::State_Name(cur_state));
      }
    }
  }

  // PGSQL has a completely forked implementation because it allows non-empty namespaces on delete.
  if (ns->database_type() == YQL_DATABASE_PGSQL) {
    return DeleteYsqlDatabase(req, resp, rpc, epoch);
  }

  // Only empty namespace can be deleted.
  TRACE("Looking for tables in the keyspace");
  {
    SharedLock lock(mutex_);
    VLOG_WITH_FUNC(3) << "Acquired the catalog manager lock";

    for (const auto& table : tables_->GetAllTables()) {
      auto ltm = table->LockForRead();

      if (!ltm->started_deleting() && ltm->namespace_id() == ns->id()) {
        return STATUS_EC_FORMAT(
            InvalidArgument, MasterError(MasterErrorPB::NAMESPACE_IS_NOT_EMPTY),
            "Cannot delete keyspace which has $0: $1 [id=$2], request: $3",
            IsTable(ltm->pb) ? "table" : "index", ltm->name(), table->id(),
            req->ShortDebugString());
      }
    }

    // Only empty namespace can be deleted.
    TRACE("Looking for types in the keyspace");

    for (const UDTypeInfoMap::value_type& entry : udtype_ids_map_) {
      auto ltm = entry.second->LockForRead();

      if (ltm->namespace_id() == ns->id()) {
        return STATUS_EC_FORMAT(
            InvalidArgument, MasterError(MasterErrorPB::NAMESPACE_IS_NOT_EMPTY),
            "Cannot delete keyspace which has type: $0 [id=$1], request: $2",
            ltm->name(), entry.second->id(), req->ShortDebugString());
      }
    }
  }

  TRACE("Locking keyspace");
  auto l = ns->LockForWrite();

  // Disallow deleting namespaces with snapshot schedules.
  auto covering_schedules = VERIFY_RESULT(
      master_->snapshot_coordinator().GetSnapshotSchedules(
          SysRowEntryType::NAMESPACE, ns->id()));
  if (!covering_schedules.empty()) {
    return STATUS_EC_FORMAT(
        InvalidArgument, MasterError(MasterErrorPB::NAMESPACE_IS_NOT_EMPTY),
        "Cannot delete keyspace which has schedule: $0, request: $1",
        AsString(covering_schedules), req->ShortDebugString());
  }

  // [Delete]. Skip the DELETING->DELETED state, since no tables are present in this namespace.
  TRACE("Updating metadata on disk");
  // Update sys-catalog.
  Status s = sys_catalog_->Delete(leader_ready_term(), ns);
  if (!s.ok()) {
    // The mutation will be aborted when 'l' exits the scope on early return.
    s = s.CloneAndPrepend("An error occurred while updating sys-catalog");
    LOG(WARNING) << s;
    return CheckIfNoLongerLeader(s);
  }

  // Update the in-memory state.
  TRACE("Committing in-memory state");
  l.Commit();

  // todo: Could something with a cached id or name of this namespace try a lookup here and get a
  // RUNNING namespace that we've removed from the sys catalog?

  // Remove the namespace from all CatalogManager mappings.
  RemoveNamespaceFromMaps(ns->database_type(), ns->id(), ns->name());

  // Delete any permissions granted on this keyspace to any role. See comment in DeleteTable() for
  // more details.
  string canonical_resource = get_canonical_keyspace(req->namespace_().name());
  RETURN_NOT_OK(permissions_manager_->RemoveAllPermissionsForResource(canonical_resource, resp));

  LOG(INFO) << "Successfully deleted keyspace " << ns->ToString()
            << " per request from " << RequestorString(rpc);
  return Status::OK();
}

// N.B. This function is not called by the catalog loader. If there are mutations or checks
// that should be performed before the loaders delete a ysql database they should be put into
// DeleteYsqlDatabaseAsync instead of here.
Status CatalogManager::DeleteYsqlDatabase(const DeleteNamespaceRequestPB* req,
                                          DeleteNamespaceResponsePB* resp,
                                          rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  // Lookup database.
  auto database = VERIFY_NAMESPACE_FOUND(FindNamespace(req->namespace_()), resp);

  // Make sure this is a YSQL database.
  if (database->database_type() != YQL_DATABASE_PGSQL) {
    // A non-YSQL namespace is found, but the rpc requests to drop a YSQL database.
    Status s = STATUS(NotFound, "YSQL database not found", database->name());
    return SetupError(resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND, s);
  }

  // Disallow deleting namespaces with snapshot schedules.
  auto covering_schedules = VERIFY_RESULT(
      master_->snapshot_coordinator().GetSnapshotSchedules(
          SysRowEntryType::NAMESPACE, database->id()));
  if (!covering_schedules.empty()) {
    return STATUS_EC_FORMAT(
        InvalidArgument, MasterError(MasterErrorPB::NAMESPACE_IS_NOT_EMPTY),
        "Cannot delete database which has schedule: $0, request: $1",
        AsString(covering_schedules), req->ShortDebugString());
  }

  // Only allow YSQL database deletion if it does not contain any replicated tables. No need to
  // check this for YCQL keyspaces, as YCQL does not allow drops of non-empty keyspaces, regardless
  // of their replication status.
  // Skip this check during major YSQL upgrade since we are not actually dropping the database.
  if (!ysql_manager_->IsMajorUpgradeInProgress()) {
    RETURN_NOT_OK(CheckIfDatabaseHasReplication(database));
  }

  // Set the Namespace to DELETING.
  TRACE("Locking database");
  auto l = database->LockForWrite();
  SysNamespaceEntryPB& metadata = database->mutable_metadata()->mutable_dirty()->pb;

  if (ysql_manager_->IsMajorUpgradeInProgress()) {
    // During a major YSQL upgrade, the upstream Postgres mechanism drops and re-creates
    // system namespaces. Therefore, we keep a separate state machine for the status of the new
    // major version's namespace. It starts at RUNNING when called from initdb, and then is later
    // "deleted" and then "re-created" by the upgrade process.
    metadata.set_ysql_next_major_version_state(SysNamespaceEntryPB::NEXT_VER_DELETING);
  } else {
    metadata.set_state(SysNamespaceEntryPB::DELETING);
  }
  RETURN_NOT_OK(sys_catalog_->Upsert(leader_ready_term(), database));
  TRACE("Marked keyspace for deletion in sys-catalog");
  l.Commit();
  return background_tasks_thread_pool_->SubmitFunc(
      std::bind(&CatalogManager::DeleteYsqlDatabaseAsync, this, database, epoch));
}

void CatalogManager::DeleteYsqlDatabaseAsync(
    scoped_refptr<NamespaceInfo> database, const LeaderEpoch& epoch) {
  TEST_PAUSE_IF_FLAG(TEST_hang_on_namespace_transition);

  const auto is_ysql_major_upgrade = ysql_manager_->IsMajorUpgradeInProgress();

  // Lock database before removing content.
  TRACE("Locking database");
  {
    auto l = database->LockForWrite();
    SysNamespaceEntryPB& metadata = database->mutable_metadata()->mutable_dirty()->pb;

    // A DELETED Namespace has finished but was tombstoned to avoid immediately reusing the same ID.
    // We consider a restart enough time, so we just need to remove it from the SysCatalog.
    if (metadata.state() == SysNamespaceEntryPB::DELETED) {
      // Backstop for the erase when the drop finished, which may have been lost or failed.  Must
      // precede deleting the tombstone, which keeps the database's OID from being reused.
      if (auto erase_status = xcluster_manager_->ErasePersistenceBlock(epoch, database->id());
          !erase_status.ok()) {
        LOG(WARNING) << "Failed to erase the persistence block map entry of "
                     << database->ToString() << "; keeping its tombstone to retry: "
                     << erase_status;
        return;
      }
      Status s = sys_catalog_->Delete(leader_ready_term(), database);
      WARN_NOT_OK(s, "SysCatalog DeleteItem for Namespace");
      return;
    }

    if (is_ysql_major_upgrade) {
      if (metadata.state() != SysNamespaceEntryPB::RUNNING) {
        LOG(DFATAL) << "Namespace (" << database->name() << ") has invalid state "
                    << SysNamespaceEntryPB::State_Name(metadata.state());
        return;
      }
      if (metadata.ysql_next_major_version_state() != SysNamespaceEntryPB::NEXT_VER_DELETING) {
        LOG(DFATAL) << "Namespace (" << database->name()
                    << ") has invalid ysql next major version state "
                    << SysNamespaceEntryPB::YsqlNextMajorVersionState_Name(
                           metadata.ysql_next_major_version_state());
        return;
      }
    } else if (metadata.state() != SysNamespaceEntryPB::DELETING) {
      LOG(WARNING)
          << "Keyspace (" << database->name() << ") has invalid state (" << metadata.state()
          << "), aborting delete";
      return;
    }
  }

  if (!is_ysql_major_upgrade &&
      PREDICT_TRUE(!FLAGS_TEST_cdcsdk_disable_stream_drop_during_db_drop)) {
    // Dropping all CDCSDK streams for the database.
    TRACE("Dropping all CDCSDK streams for the YSQL database");
    auto s = DropAllCDCSDKStreams(database->id());
    WARN_NOT_OK(s, "DropAllCDCSDKStreams failed");

    if (!s.ok()) {
      if (s.IsIllegalState() && s.message().ToBuffer() == "Failing for TESTING") {
        // Simulated failure injected by test. Return immediately.
        return;
      }
      // Move to FAILED so DeleteNamespace can be reissued by the user.
      auto l = database->LockForWrite();
      SysNamespaceEntryPB& metadata = database->mutable_metadata()->mutable_dirty()->pb;
      metadata.set_state(SysNamespaceEntryPB::FAILED);
      l.Commit();
      return;
    }
  }

  // Delete all tables in the database. If we're in a major YSQL upgrade, this will delete
  // only the new version's tables.
  TRACE("Delete all tables in YSQL database");
  auto s = DeleteYsqlDBTables(database->id(), DeleteYsqlDBTablesType::kNormal, epoch);
  WARN_NOT_OK(s, "DeleteYsqlDBTables failed");

  auto l = database->LockForWrite();
  SysNamespaceEntryPB& metadata = database->mutable_metadata()->mutable_dirty()->pb;
  if (!s.ok()) {
    if (is_ysql_major_upgrade) {
      metadata.set_ysql_next_major_version_state(SysNamespaceEntryPB::NEXT_VER_FAILED);
    } else {
      // Move to FAILED so DeleteNamespace can be reissued by the user.
      metadata.set_state(SysNamespaceEntryPB::FAILED);
    }
    l.Commit();
    return;
  }

  // Once all user-facing data has been offlined, move the Namespace to DELETED state.
  if (is_ysql_major_upgrade) {
    metadata.set_ysql_next_major_version_state(SysNamespaceEntryPB::NEXT_VER_DELETED);
  } else {
    metadata.set_state(SysNamespaceEntryPB::DELETED);
  }
  s = sys_catalog_->Upsert(leader_ready_term(), database);
  WARN_NOT_OK(s, "SysCatalog Update for Namespace");
  if (!s.ok()) {
    // Move to FAILED so DeleteNamespace can be reissued by the user.
    if (is_ysql_major_upgrade) {
      metadata.set_ysql_next_major_version_state(SysNamespaceEntryPB::NEXT_VER_FAILED);
    } else {
      metadata.set_state(SysNamespaceEntryPB::FAILED);
    }
    l.Commit();
    return;
  }
  TRACE("Marked keyspace as deleted in sys-catalog");

  // During an upgrade, we skip the actual namespace deletion.
  if (is_ysql_major_upgrade) {
    LOG(INFO) << "We're in a major YSQL upgrade, skipping actual namespace deletion";
    l.Commit();
    return;
  }

  TRACE("Committing in-memory state");
  l.Commit();

  // No need to propagate: the dropped database has no more writes to block.  If this erase is
  // lost or fails, the tombstone pass at the top of this function retries it on the next leader
  // load.
  if (!FLAGS_TEST_skip_persistence_block_erase_on_drop) {
    WARN_NOT_OK(
        xcluster_manager_->ErasePersistenceBlock(epoch, database->id()),
        Format("Failed to erase the persistence block map entry of $0", database->ToString()));
  }

  // The verification-failure path may already have released this name so a CREATE retry could
  // proceed. Tolerate that, and do not steal a name now owned by a different namespace.
  ReleaseNamespaceNameIfOwned(database);

  // DROP completed. Return status.
  LOG(INFO) << "Successfully deleted YSQL database " << database->ToString();
}

namespace {
// Should we delete this table during a YSQL database drop?
// Handles all ysql major upgrade cases.
Result<bool> ShouldDeleteTableForYsqlDbDrop(
    const TableId& table_id, bool is_pg_shared_table, bool is_ysql_major_upgrade,
    DeleteYsqlDBTablesType delete_type) {
  switch (delete_type) {
    case DeleteYsqlDBTablesType::kNormal:
      if (is_ysql_major_upgrade) {
        // Initdb pre-creates certain databases like template1 and yugabyte. pg_upgrade needs to
        // drop and recreate these in order to ensure they have proper properties like collation. We
        // only need to delete the current version catalog tables during these drops. Previous
        // version catalog and user tables should be left untouched.
        // Shared tables are linked to the template1 database. Don't drop these when template1 is
        // recreated, since such tables are technically global tables and not intended to be
        // dropped.
        return !is_pg_shared_table && IsCurrentVersionYsqlCatalogTable(table_id);
      }

      // In the normal database drop case, delete all tables. We dont ever expect delelte of the
      // shared tables.
      RSTATUS_DCHECK(
          !is_pg_shared_table, IllegalState,
          "Cannot delete a database that contains shared YSQL tables");

      return true;

    case DeleteYsqlDBTablesType::kMajorUpgradeRollback:
      // The rollback of a YSQL major upgrade deletes all current version catalog tables in order to
      // prepare for the next upgrade attempt or rollback to the previous version.
      return IsCurrentVersionYsqlCatalogTable(table_id);

    case DeleteYsqlDBTablesType::kMajorUpgradeCleanup:
      // The cleanup after a YSQL major upgrade deletes only the previous version's catalog tables.
      return IsPriorVersionYsqlCatalogTable(table_id);
  }

  FATAL_INVALID_ENUM_VALUE(DeleteYsqlDBTablesType, delete_type);
}

}  // namespace

// IMPORTANT: If modifying, consider updating DeleteTable(), the singular deletion API.
Status CatalogManager::DeleteYsqlDBTables(
    const NamespaceId& database_id, DeleteYsqlDBTablesType delete_type, const LeaderEpoch& epoch) {
  const auto is_ysql_major_upgrade = ysql_manager_->IsMajorUpgradeInProgress();
  if (delete_type == DeleteYsqlDBTablesType::kMajorUpgradeRollback) {
    // User attempts to delete the table come from a user facing pg backend which is blocked from
    // updating the catalog, so they can never reach here.
    RSTATUS_DCHECK(
        is_ysql_major_upgrade, IllegalState,
        "Cannot rollback the current version of the YSQL catalog when we are not in a YSQL major "
        "upgrade");
  } else if (delete_type == DeleteYsqlDBTablesType::kMajorUpgradeCleanup) {
    RSTATUS_DCHECK(
        !is_ysql_major_upgrade, IllegalState,
        "Cannot delete the previous version of the YSQL catalog before the YSQL major upgrade "
        "completes");
  }

  TabletInfoPtr sys_tablet_info;
  // Deque, not vector: base tables are pushed to the front while holding mutex_, which on a vector
  // is O(n) per insert and quadratic over a large database.
  std::deque<std::pair<scoped_refptr<TableInfo>, TableInfo::WriteLock>> tables_and_locks;
  std::unordered_set<TableId> sys_table_ids;
  {
    // Lock the catalog to iterate over table_ids_map_.
    SharedLock lock(mutex_);

    sys_tablet_info = tablet_map_->find(kSysCatalogTabletId)->second;

    std::vector<std::pair<scoped_refptr<TableInfo>, TableInfo::WriteLock>> colocation_parents;

    // Populate tables and sys_table_ids.
    for (const auto& table : tables_->GetAllTables()) {
      if (table->namespace_id() != database_id) {
        continue;
      }

      // todo(zdrudi): we're acquiring table locks out of order here.
      auto l = table->LockForWrite();
      if (l->started_deleting()) {
        continue;
      }

      if (!VERIFY_RESULT(ShouldDeleteTableForYsqlDbDrop(
              table->id(), l->pb.is_pg_shared_table(), is_ysql_major_upgrade, delete_type))) {
        continue;
      }

      if (table->is_system()) {
        sys_table_ids.insert(table->id());
      }

      // For regular (indexed) table, insert table info and lock in the front of the list. Else for
      // index table, append them to the end. We do so so that we will commit and delete the indexed
      // table first before its indexes.
      //
      // Colocation parent tables should be deleted last, so we store them separately and append to
      // the end of the list later.
      if (table->IsColocationParentTable()) {
        colocation_parents.emplace_back(table, std::move(l));
      } else if (IsTable(l->pb)) {
        tables_and_locks.emplace_front(table, std::move(l));
      } else {
        tables_and_locks.emplace_back(table, std::move(l));
      }
    }

    if (is_ysql_major_upgrade || delete_type == DeleteYsqlDBTablesType::kMajorUpgradeCleanup) {
      RSTATUS_DCHECK(
          colocation_parents.empty(), IllegalState,
          "Unexpected colocation parents found during ysql major upgrade or cleanup");
    }

    tables_and_locks.insert(
        tables_and_locks.end(), std::make_move_iterator(colocation_parents.begin()),
        std::make_move_iterator(colocation_parents.end()));
  }

  if (is_ysql_major_upgrade || delete_type == DeleteYsqlDBTablesType::kMajorUpgradeCleanup) {
    RSTATUS_DCHECK(
        tables_and_locks.size() == sys_table_ids.size(), IllegalState,
        "Unexpected non sytem tables found during ysql major upgrade or cleanup");
  }

  if (is_ysql_major_upgrade) {
    // We explicitly delete all rows from the sys_catalog tablet instead of lazy cleanup, since
    // we expect new identical rows to get inserted again soon. If we skip this step, it would
    // cause conflict errors on those inserts.
    // For previous version cleanup, this is not needed since these rows will never be accessed and
    // can be lazily cleaned up by compactions.
    TRACE("Deleting system table rows");
    std::vector<TableId> sys_table_ids_vec(sys_table_ids.begin(), sys_table_ids.end());
    RETURN_NOT_OK(
        sys_catalog_->DeleteAllYsqlCatalogTableRows(sys_table_ids_vec, epoch.leader_term));
  }
  // Remove the system tables from RAFT.
  TRACE("Sending system table delete RPCs");
  for (auto &table_id : sys_table_ids) {
    RETURN_NOT_OK(sys_catalog_->DeleteYsqlSystemTable(table_id, leader_ready_term()));
  }
  // Remove the system tables from the system catalog TabletInfo.
  RETURN_NOT_OK(RemoveTableIdsFromTabletInfo(sys_tablet_info, sys_table_ids, epoch));

  // Set all table states to DELETING as one batch RPC call.
  TRACE("Sending delete table batch RPC to sys catalog");
  std::vector<TableInfo*> table_infos;
  table_infos.reserve(tables_and_locks.size());
  for (auto& [table, l] : tables_and_locks) {
    table_infos.push_back(table.get());
    // Mark the table state as DELETING tablets.
    l.mutable_data()->set_state(SysTablesEntryPB::DELETING,
        Format("Started deleting at $0", LocalTimeAsString()));
  }
  // Update all the table states in raft in bulk.
  Status s = sys_catalog_->Upsert(epoch, table_infos);
  if (!s.ok()) {
    // The mutation will be aborted when 'l' exits the scope on early return.
    s = s.CloneAndPrepend(Format("An error occurred while updating sys tables: $0",
                                 s.ToString()));
    LOG(WARNING) << s.ToString();
    return CheckIfNoLongerLeader(s);
  }
  std::vector<TableId> remove_from_tablegroup;
  for (auto& [table, l] : tables_and_locks) {
    if (l->pb.colocated() && !IsColocationParentTableId(table->id())) {
      remove_from_tablegroup.push_back(table->id());
    }
    // Cancel all table busywork and commit the DELETING change.
    l.Commit();

    table->AbortTasks();
  }

  for (const auto& table_id : remove_from_tablegroup) {
    RETURN_NOT_OK(TryRemoveFromTablegroup(table_id));
  }

  // Batch remove all relevant CDC streams, handle after releasing Table locks.
  TRACE("Deleting CDC streams on table");
  std::unordered_set<TableId> table_ids;
  for (auto& [table, _] : tables_and_locks) {
    table_ids.insert(table->id());
  }
  if (FLAGS_cdcsdk_use_dropped_table_list_for_cleanup) {
    RETURN_NOT_OK(HandleDroppedTablesForCDCSDKStreams(table_ids));
  } else {
    RETURN_NOT_OK(DropCDCSDKStreams(table_ids));
  }

  // Send a DeleteTablet() RPC request to each tablet replica in the table.
  for (auto& [table, _] : tables_and_locks) {
    // TODO(pitr) undelete for YSQL tables
    // We don't retain tables dropped due to a drop database even if there are
    // active snapshots or snapshot schedules covering it.
    RETURN_NOT_OK(
        DeleteOrHideTabletsOfTable(*table, TabletDeleteRetainerInfo::AlwaysDelete(), epoch));
  }

  // Invoke any background tasks and return (notably, table cleanup).
  background_tasks_->Wake();
  return Status::OK();
}

// Get the information about an in-progress delete operation.
Status CatalogManager::IsDeleteNamespaceDone(const IsDeleteNamespaceDoneRequestPB* req,
                                             IsDeleteNamespaceDoneResponsePB* resp) {
  auto ns_pb = req->namespace_();

  // Lookup the namespace and verify it exists.
  TRACE("Looking up keyspace");
  auto ns = FindNamespace(ns_pb);
  if (!ns.ok()) {
    // Namespace no longer exists means success.
    LOG(INFO) << "Servicing IsDeleteNamespaceDone request for "
              << ns_pb.DebugString() << ": deleted (not found)";
    resp->set_done(true);
    return Status::OK();
  }

  TRACE("Locking keyspace");
  auto l = (**ns).LockForRead();
  auto& metadata = l->pb;

  // First, check if this is a major ysql version upgrade.
  if (ysql_manager_->IsMajorUpgradeInProgress()) {
    if (metadata.ysql_next_major_version_state() == SysNamespaceEntryPB::NEXT_VER_DELETED) {
      resp->set_done(true);
      return Status::OK();
    } else if (metadata.ysql_next_major_version_state() == SysNamespaceEntryPB::NEXT_VER_DELETING) {
      resp->set_done(false);
      return Status::OK();
    }
  }

  if (metadata.state() == SysNamespaceEntryPB::DELETED) {
    resp->set_done(true);
  } else if (metadata.state() == SysNamespaceEntryPB::DELETING) {
    resp->set_done(false);
  } else {
    Status s = STATUS_FORMAT(IllegalState,
        "Servicing IsDeleteNamespaceDone request for $0: NOT deleted (state=$1)",
        ns_pb.DebugString(), metadata.state());
    LOG(WARNING) << s.ToString();
    // Done != Successful.  We just want to let the user know the delete has finished processing.
    resp->set_done(true);
    return SetupError(resp->mutable_error(), MasterErrorPB::INTERNAL_ERROR, s);
  }
  return Status::OK();
}

Status CatalogManager::AlterNamespace(const AlterNamespaceRequestPB* req,
                                      AlterNamespaceResponsePB* resp,
                                      rpc::RpcContext* rpc) {
  LOG(INFO) << "Servicing AlterNamespace request from " << RequestorString(rpc)
            << ": " << req->ShortDebugString();

  auto database = VERIFY_NAMESPACE_FOUND(FindNamespace(req->namespace_()), resp);

  if (req->namespace_().has_database_type() &&
      database->database_type() != req->namespace_().database_type()) {
    Status s = STATUS(NotFound, "Database not found", database->name());
    return SetupError(resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND, s);
  }

  NamespaceInfo::WriteLock database_lock;
  {
    LockGuard lock(mutex_);
    TRACE("Acquired catalog manager lock");

    TRACE("Locking database");
    database_lock = database->LockForWrite();
    const auto& pb = database_lock->pb;

    // Don't allow an alter if the namespace isn't running.
    if (pb.state() != SysNamespaceEntryPB::RUNNING) {
      Status s = STATUS_FORMAT(TryAgain, "Namespace not running.  State = $0",
                               SysNamespaceEntryPB::State_Name(pb.state()));
      return SetupError(resp->mutable_error(), NamespaceMasterError(pb.state()), s);
    }

    const string old_name = pb.name();

    if (req->has_new_name() && req->new_name() != old_name) {
      const string new_name = req->new_name();

      // Verify that the new name does not exist.
      NamespaceIdentifierPB ns_identifier;
      ns_identifier.set_name(new_name);
      if (req->namespace_().has_database_type()) {
        ns_identifier.set_database_type(req->namespace_().database_type());
      }
      auto ns = FindNamespaceUnlocked(ns_identifier);
      if (ns.ok() && req->namespace_().has_database_type() &&
          (**ns).database_type() == req->namespace_().database_type()) {
        Status s = STATUS_FORMAT(AlreadyPresent, "Keyspace '$0' already exists", (**ns).name());
        LOG(WARNING)
            << "Found keyspace: " << (**ns).id() << ". Failed altering keyspace with error: " << s
            << " Request:\n" << req->DebugString();
        return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_ALREADY_PRESENT, s);
      }

      namespace_names_mapper_[req->namespace_().database_type()][new_name] = database;
      namespace_names_mapper_[req->namespace_().database_type()].erase(old_name);

      database_lock.mutable_data()->pb.set_name(new_name);
    }
  }

  RETURN_NOT_OK(sys_catalog_->Upsert(leader_ready_term(), database));

  TRACE("Committing in-memory state");
  database_lock.Commit();

  LOG(INFO) << "Successfully altered keyspace " << req->namespace_().name()
            << " per request from " << RequestorString(rpc);
  return Status::OK();
}

Status CatalogManager::ListNamespaces(const ListNamespacesRequestPB* req,
                                      ListNamespacesResponsePB* resp) {
  NamespaceInfoMap namespace_ids_copy;
  {
    SharedLock lock(mutex_);
    namespace_ids_copy = namespace_ids_map_;
  }

  for (const auto& entry : namespace_ids_copy) {
    const auto& namespace_info = *entry.second;
    // If the request asks for namespaces for a specific database type, filter by the type.
    if (req->has_database_type() && namespace_info.database_type() != req->database_type()) {
      continue;
    }
    // Only return namespaces in state RUNNING unless list_all is true.
    if (namespace_info.state() != SysNamespaceEntryPB::RUNNING) {
      if (!req->include_nonrunning()) {
        continue;
      }
    }

    NamespaceIdentifierPB *ns = resp->add_namespaces();
    ns->set_id(namespace_info.id());
    ns->set_name(namespace_info.name());
    ns->set_database_type(namespace_info.database_type());

    resp->add_states(namespace_info.state());
    resp->add_colocated(namespace_info.colocated());
  }
  return Status::OK();
}

Status CatalogManager::GetNamespaceInfo(const GetNamespaceInfoRequestPB* req,
                                        GetNamespaceInfoResponsePB* resp,
                                        rpc::RpcContext* rpc) {
  VLOG(1) << __func__ << " from " << RequestorString(rpc) << ": " << req->ShortDebugString();

  // Look up the namespace and verify if it exists.
  TRACE("Looking up namespace");
  scoped_refptr<NamespaceInfo> ns;
  if (req->has_namespace_()) {
    ns = VERIFY_NAMESPACE_FOUND(FindNamespace(req->namespace_()), resp);
  } else if (req->has_table_id()) {
    auto table = VERIFY_NAMESPACE_FOUND(FindTableById(req->table_id()), resp);
    ns = VERIFY_NAMESPACE_FOUND(FindNamespaceById(table->namespace_id()), resp);
  } else {
    return SetupError(
        resp->mutable_error(),
        STATUS(
            InvalidArgument,
            "Need either namespace identifier or table id set in GetNamespaceInfoRequest"));
  }

  resp->mutable_namespace_()->set_id(ns->id());
  resp->mutable_namespace_()->set_name(ns->name());
  resp->mutable_namespace_()->set_database_type(ns->database_type());
  resp->set_colocated(ns->colocated());
  if (ns->colocated()) {
    resp->set_legacy_colocated_database(IsColocatedNamespace(ns->id()));
  }
  {
    auto l = ns->LockForRead();
    resp->set_state(l->pb.state());
    resp->set_ysql_next_major_version_state(l->pb.ysql_next_major_version_state());
  }
  return Status::OK();
}

Status CatalogManager::RedisConfigSet(
    const RedisConfigSetRequestPB* req, RedisConfigSetResponsePB* resp, rpc::RpcContext* rpc) {
  DCHECK(req->has_keyword());
  const auto& key = req->keyword();
  SysRedisConfigEntryPB config_entry;
  config_entry.set_key(key);
  *config_entry.mutable_args() = req->args();
  bool created = false;

  TRACE("Acquired catalog manager lock");
  LockGuard lock(mutex_);
  scoped_refptr<RedisConfigInfo> cfg = FindPtrOrNull(redis_config_map_, req->keyword());
  if (cfg == nullptr) {
    created = true;
    cfg = new RedisConfigInfo(key);
    redis_config_map_[key] = cfg;
  }

  auto wl = cfg->LockForWrite();
  wl.mutable_data()->pb = std::move(config_entry);
  if (created) {
    CHECK_OK(sys_catalog_->Upsert(leader_ready_term(), cfg));
  } else {
    CHECK_OK(sys_catalog_->Upsert(leader_ready_term(), cfg));
  }
  wl.Commit();
  return Status::OK();
}

Status CatalogManager::RedisConfigGet(
    const RedisConfigGetRequestPB* req, RedisConfigGetResponsePB* resp, rpc::RpcContext* rpc) {
  DCHECK(req->has_keyword());
  resp->set_keyword(req->keyword());
  TRACE("Acquired catalog manager lock");
  SharedLock lock(mutex_);
  scoped_refptr<RedisConfigInfo> cfg = FindPtrOrNull(redis_config_map_, req->keyword());
  if (cfg == nullptr) {
    Status s = STATUS_FORMAT(NotFound, "Redis config for $0 does not exists", req->keyword());
    return SetupError(resp->mutable_error(), MasterErrorPB::REDIS_CONFIG_NOT_FOUND, s);
  }
  auto rci = cfg->LockForRead();
  resp->mutable_args()->CopyFrom(rci->pb.args());
  return Status::OK();
}

Status CatalogManager::CreateUDType(const CreateUDTypeRequestPB* req,
                                    CreateUDTypeResponsePB* resp,
                                    rpc::RpcContext* rpc) {
  LOG(INFO) << "CreateUDType from " << RequestorString(rpc)
            << ": " << req->DebugString();

  Status s;
  scoped_refptr<UDTypeInfo> tp;
  scoped_refptr<NamespaceInfo> ns;

  // Lookup the namespace and verify if it exists.
  if (req->has_namespace_()) {
    TRACE("Looking up namespace");
    ns = VERIFY_NAMESPACE_FOUND(FindNamespace(req->namespace_()), resp);
    if (ns->database_type() != YQLDatabase::YQL_DATABASE_CQL) {
      Status s = STATUS(NotFound, "Namespace not found");
      return SetupError(resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND, s);
    }
  }

  // Get all the referenced types (if any).
  std::vector<std::string> referenced_udts;
  for (const QLTypePB& field_type : req->field_types()) {
    QLType::GetUserDefinedTypeIds(field_type, /* transitive = */ true, &referenced_udts);
  }

  {
    TRACE("Acquired catalog manager lock");
    LockGuard lock(mutex_);

    // Verify that the type does not exist.
    tp = FindPtrOrNull(udtype_names_map_, std::make_pair(ns->id(), req->name()));

    if (tp != nullptr) {
      resp->set_id(tp->id());
      s = STATUS_FORMAT(AlreadyPresent,
          "Type '$0.$1' already exists", ns->name(), req->name());
      LOG(WARNING) << "Found type: " << tp->id() << ". Failed creating type with error: "
                   << s.ToString() << " Request:\n" << req->DebugString();
      return SetupError(resp->mutable_error(), MasterErrorPB::TYPE_ALREADY_PRESENT, s);
    }

    // Verify that all referenced types actually exist.
    for (const auto& udt_id : referenced_udts) {
      if (FindPtrOrNull(udtype_ids_map_, udt_id) == nullptr) {
          // This may be caused by a stale cache (e.g. referenced type name resolves to an old,
          // deleted type). Return InvalidArgument so query layer will clear cache and retry.
          s = STATUS_FORMAT(InvalidArgument,
          "Type id '$0' referenced by type '$1' does not exist", udt_id, req->name());
        return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_REQUEST, s);
      }
    }

    // Construct the new type (generate fresh name and set fields).
    UDTypeId new_id = GenerateIdUnlocked(SysRowEntryType::UDTYPE);
    tp = new UDTypeInfo(new_id);
    tp->mutable_metadata()->StartMutation();
    SysUDTypeEntryPB *metadata = &tp->mutable_metadata()->mutable_dirty()->pb;
    metadata->set_name(req->name());
    metadata->set_namespace_id(ns->id());
    for (const string& field_name : req->field_names()) {
      metadata->add_field_names(field_name);
    }

    for (const QLTypePB& field_type : req->field_types()) {
      metadata->add_field_types()->CopyFrom(field_type);
    }

    // Add the type to the in-memory maps.
    udtype_ids_map_[tp->id()] = tp;
    udtype_names_map_[std::make_pair(ns->id(), req->name())] = tp;
    resp->set_id(tp->id());
  }
  TRACE("Inserted new user-defined type info into CatalogManager maps");

  // Update the on-disk system catalog.
  s = sys_catalog_->Upsert(leader_ready_term(), tp);
  if (!s.ok()) {
    s = s.CloneAndPrepend(Format(
        "An error occurred while inserting user-defined type to sys-catalog: $0", s.ToString()));
    LOG(WARNING) << s.ToString();
    return CheckIfNoLongerLeaderAndSetupError(s, resp);
  }
  TRACE("Wrote user-defined type to sys-catalog");

  // Commit the in-memory state.
  tp->mutable_metadata()->CommitMutation();
  LOG(INFO) << "Created user-defined type " << tp->ToString();
  return Status::OK();
}

Status CatalogManager::DeleteUDType(const DeleteUDTypeRequestPB* req,
                                    DeleteUDTypeResponsePB* resp,
                                    rpc::RpcContext* rpc) {
  LOG(INFO) << "Servicing DeleteUDType request from " << RequestorString(rpc)
            << ": " << req->ShortDebugString();

  scoped_refptr<UDTypeInfo> tp;
  scoped_refptr<NamespaceInfo> ns;

  if (!req->has_type()) {
    Status s = STATUS(InvalidArgument, "No type given", req->DebugString());
    return SetupError(resp->mutable_error(), MasterErrorPB::NAMESPACE_NOT_FOUND, s);
  }

  // Validate namespace.
  if (req->type().has_namespace_()) {
    // Lookup the namespace and verify if it exists.
    TRACE("Looking up namespace");
    ns = VERIFY_NAMESPACE_FOUND(FindNamespace(req->type().namespace_()), resp);
  }

  {
    LockGuard lock(mutex_);
    TRACE("Acquired catalog manager lock");

    if (req->type().has_type_id()) {
      tp = FindPtrOrNull(udtype_ids_map_, req->type().type_id());
    } else if (req->type().has_type_name()) {
      tp = FindPtrOrNull(udtype_names_map_, {ns->id(), req->type().type_name()});
    }

    if (tp == nullptr) {
      Status s = STATUS(NotFound, "The type does not exist", req->DebugString());
      return SetupError(resp->mutable_error(), MasterErrorPB::TYPE_NOT_FOUND, s);
    }

    // Checking if any table uses this type.
    // TODO: this could be more efficient.
    for (const auto& table : tables_->GetAllTables()) {
      auto ltm = table->LockForRead();
      if (!ltm->started_deleting()) {
        for (const auto &col : ltm->schema().columns()) {
          const Status tp_is_not_used = IterateAndDoForUDT(
              col.type(),
              [&tp](const QLTypePB::UDTypeInfo& udtype_info) -> Status {
                return udtype_info.id() == tp->id()
                    ? STATUS(QLError, Format("Used type $0 id $1", tp->name(), tp->id()))
                    : Status::OK();
              });

          if (!tp_is_not_used.ok()) {
            Status s = STATUS(QLError,
                Format("Cannot delete type '$0.$1'. It is used in column $2 of table $3",
                    ns->name(), tp->name(), col.name(), ltm->name()));
            LOG_WITH_FUNC(WARNING) << s << ": " << tp_is_not_used;
            return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_REQUEST, s);
          }
        }
      }
    }

    // Checking if any other type uses this type (i.e. in the case of nested types).
    // TODO: this could be more efficient.
    for (const UDTypeInfoMap::value_type& entry : udtype_ids_map_) {
      auto ltm = entry.second->LockForRead();

      for (int i = 0; i < ltm->field_types_size(); i++) {
        // Only need to check direct (non-transitive) type dependencies here.
        // This also means we report more precise errors for in-use types.
        if (QLType::DoesUserDefinedTypeIdExist(
                ltm->field_types(i),
                /*transitive=*/false, tp->id())) {
          Status s = STATUS(
              QLError, Format(
                           "Cannot delete type '$0.$1'. It is used in field $2 of type '$3'",
                           ns->name(), tp->name(), ltm->field_names(i), ltm->name()));
          return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_REQUEST, s);
        }
      }
    }
  }

  Status s;
  std::string type_name;
  {
    auto type_lock = tp->LockForWrite();
    type_name = type_lock->name();
    s = sys_catalog_->Delete(leader_ready_term(), tp);
    if (s.ok()) {
      // Update the in-memory state.
      TRACE("Committing in-memory state");
      type_lock.Commit();
    }
  }

  if (!s.ok()) {
    s = s.CloneAndPrepend("An error occurred while updating sys-catalog");
    LOG(WARNING) << s;
    return CheckIfNoLongerLeaderAndSetupError(s, resp);
  }

  {
    LockGuard lock(mutex_);
    // Remove it from the maps.
    TRACE("Removing from maps");
    if (udtype_ids_map_.erase(tp->id()) < 1) {
      PANIC_RPC(rpc, "Could not remove user defined type from map, name=" + type_name);
    }
    if (udtype_names_map_.erase({ns->id(), type_name}) < 1) {
      PANIC_RPC(rpc, "Could not remove user defined type from map, name=" + type_name);
    }
  }

  LOG(INFO) << "Successfully deleted user-defined type " << tp->ToString()
            << " per request from " << RequestorString(rpc);

  return Status::OK();
}

Status CatalogManager::GetUDTypeInfo(const GetUDTypeInfoRequestPB* req,
                                     GetUDTypeInfoResponsePB* resp,
                                     rpc::RpcContext* rpc) {
  LOG(INFO) << "GetUDTypeInfo from " << RequestorString(rpc)
            << ": " << req->DebugString();
  Status s;
  scoped_refptr<UDTypeInfo> tp;
  scoped_refptr<NamespaceInfo> ns;

  if (!req->has_type()) {
    s = STATUS(InvalidArgument, "Cannot get type, no type identifier given", req->DebugString());
    return SetupError(resp->mutable_error(), MasterErrorPB::TYPE_NOT_FOUND, s);
  }

  if (req->type().has_type_id()) {
    SharedLock lock(mutex_);
    tp = FindPtrOrNull(udtype_ids_map_, req->type().type_id());
  } else if (req->type().has_type_name() && req->type().has_namespace_()) {
    // Lookup the type and verify if it exists.
    TRACE("Looking up namespace");
    ns = VERIFY_NAMESPACE_FOUND(FindNamespace(req->type().namespace_()), resp);
    SharedLock lock(mutex_);
    tp = FindPtrOrNull(udtype_names_map_, std::make_pair(ns->id(), req->type().type_name()));
  }

  if (tp == nullptr) {
    s = STATUS(InvalidArgument, "Couldn't find type", req->DebugString());
    return SetupError(resp->mutable_error(), MasterErrorPB::TYPE_NOT_FOUND, s);
  }

  {
    auto type_lock = tp->LockForRead();

    UDTypeInfoPB* type_info = resp->mutable_udtype();

    type_info->set_name(tp->name());
    type_info->set_id(tp->id());
    type_info->mutable_namespace_()->set_id(type_lock->namespace_id());

    for (int i = 0; i < type_lock->field_names_size(); i++) {
      type_info->add_field_names(type_lock->field_names(i));
    }
    for (int i = 0; i < type_lock->field_types_size(); i++) {
      type_info->add_field_types()->CopyFrom(type_lock->field_types(i));
    }

    LOG(INFO) << "Retrieved user-defined type " << tp->ToString();
  }
  return Status::OK();
}

Status CatalogManager::ListUDTypes(const ListUDTypesRequestPB* req,
                                   ListUDTypesResponsePB* resp) {
  SharedLock lock(mutex_);

  // Lookup the namespace and verify that it exists.
  auto ns = VERIFY_NAMESPACE_FOUND(FindNamespaceUnlocked(req->namespace_()), resp);

  for (const UDTypeInfoByNameMap::value_type& entry : udtype_names_map_) {
    auto ltm = entry.second->LockForRead();

    // key is a pair <namespace_id, type_name>.
    if (!ns->id().empty() && ns->id() != entry.first.first) {
      continue; // Skip types from other namespaces.
    }

    UDTypeInfoPB* udtype = resp->add_udtypes();
    udtype->set_id(entry.second->id());
    udtype->set_name(ltm->name());
    for (int i = 0; i <= ltm->field_names_size(); i++) {
      udtype->add_field_names(ltm->field_names(i));
    }
    for (int i = 0; i <= ltm->field_types_size(); i++) {
      udtype->add_field_types()->CopyFrom(ltm->field_types(i));
    }

    if (CHECK_NOTNULL(ns.get())) {
      auto l = ns->LockForRead();
      udtype->mutable_namespace_()->set_id(ns->id());
      udtype->mutable_namespace_()->set_name(ns->name());
    }
  }
  return Status::OK();
}

Status CatalogManager::AdvanceOidCounters(const NamespaceId& namespace_id) {
  auto database_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(namespace_id));
  VLOG(1) << "Calling AdvanceOidCounters on database ID " << namespace_id << ", which has OID "
          << database_oid;
  auto highest_oids = VERIFY_RESULT(sys_catalog_->ReadHighestPreservableOids(database_oid));

  // The above does not see hidden DocDB tables (they have no record in the PG catalogs) so we need
  // to walk the list of DocDB tables separately to find those.
  auto table_infos = VERIFY_RESULT(GetTableInfosForNamespace(namespace_id));
  for (const auto& table_info : table_infos) {
    TableId table_id = table_info->id();
    auto table_oid = GetPgsqlTableOid(table_id);
    if (table_oid) {
      highest_oids.UpdateWithOid(*table_oid);
    }
  }

  VLOG(1) << "Bumping normal space OID for database OID " << database_oid << " above "
          << highest_oids.for_normal_space_;
  auto* yb_client = master_->client_future().get();
  SCHECK(yb_client, IllegalState, "Client not initialized or shutting down");
  uint32_t begin_oid, end_oid;
  RETURN_NOT_OK(yb_client->ReservePgsqlOids(
      namespace_id, /*next_oid=*/highest_oids.for_normal_space_, /*count=*/1,
      /*use_secondary_space=*/false, &begin_oid, &end_oid));

  VLOG(1) << "Bumping secondary space OID for database OID " << database_oid << " above "
          << highest_oids.for_secondary_space_;
  RETURN_NOT_OK(yb_client->ReservePgsqlOids(
      namespace_id, /*next_oid=*/highest_oids.for_secondary_space_, /*count=*/1,
      /*use_secondary_space=*/true, &begin_oid, &end_oid));
  return Status::OK();
}

Status CatalogManager::InvalidateTserverOidCaches() {
  auto cluster_config = ClusterConfig();
  SCHECK_NOTNULL(cluster_config);
  auto l = cluster_config->LockForWrite();
  uint32 oid_cache_invalidations_count = l.data().pb.oid_cache_invalidations_count() + 1;
  LOG_WITH_PREFIX(INFO) << "Invalidating OID caches; oid_cache_invalidations_count is now "
                        << oid_cache_invalidations_count;
  l.mutable_data()->pb.set_oid_cache_invalidations_count(oid_cache_invalidations_count);
  l.mutable_data()->pb.set_version(l.mutable_data()->pb.version() + 1);
  RETURN_NOT_OK(sys_catalog_->Upsert(leader_ready_term(), cluster_config.get()));
  l.Commit();
  return Status::OK();
}

Result<uint64_t> CatalogManager::IncrementYsqlCatalogVersion() {
  return ysql_manager_->IncrementYsqlCatalogVersion(GetLeaderEpochInternal());
}

Status CatalogManager::IsInitDbDone(
    const IsInitDbDoneRequestPB* req, IsInitDbDoneResponsePB* resp) {
  auto is_operation_done = ysql_manager_->IsInitDbDone();

  if (is_operation_done.done()) {
    resp->set_done(true);
    if (!is_operation_done.status().ok()) {
      resp->set_initdb_error(is_operation_done.status().message().ToBuffer());
    }
  } else {
    resp->set_done(false);
  }

  return Status::OK();
}

Status CatalogManager::GetYsqlCatalogVersion(
    uint64_t* catalog_version, uint64_t* last_breaking_version, bool use_cache) {
  return GetYsqlDBCatalogVersion(kTemplate1Oid, catalog_version, last_breaking_version, use_cache);
}

Status CatalogManager::GetYsqlDBCatalogVersion(
    uint32_t db_oid, uint64_t* catalog_version, uint64_t* last_breaking_version, bool use_cache) {
  if (use_cache && FLAGS_enable_heartbeat_pg_catalog_versions_cache &&
      pg_catalog_versions_cache_.GetForDb(db_oid, catalog_version, last_breaking_version)) {
    LOG_IF(INFO, PREDICT_FALSE(FLAGS_TEST_log_catalog_version_cache_events))
        << "GetYsqlDBCatalogVersion: cache hit for db_oid " << db_oid;
    return Status::OK();
  }
  LOG_IF(INFO, PREDICT_FALSE(use_cache && FLAGS_TEST_log_catalog_version_cache_events))
      << "GetYsqlDBCatalogVersion: cache miss for db_oid " << db_oid;
  if (VERIFY_RESULT(IsYsqlCatalogVersionTableCreated())) {
    RETURN_NOT_OK(sys_catalog_->ReadYsqlDBCatalogVersion(
        kPgYbCatalogVersionTableId, db_oid, catalog_version, last_breaking_version));
    // If the version is properly initialized, we're done.
    if ((!catalog_version || *catalog_version > 0) &&
        (!last_breaking_version || *last_breaking_version > 0)) {
      return Status::OK();
    }
    // However, it's possible for a table to have no entries mid-migration or if migration fails.
    // In this case we'd like to fall back to the legacy approach.
  }

  const auto version = ysql_manager_->GetYsqlCatalogVersion();
  // last_breaking_version is the last version (change) that invalidated ongoing transactions.
  // If using the old (protobuf-based) version method, we do not have any information about
  // breaking changes so assuming every change is a breaking change.
  if (catalog_version) {
    *catalog_version = version;
  }
  if (last_breaking_version) {
    *last_breaking_version = version;
  }
  return Status::OK();
}

Result<bool> CatalogManager::IsYsqlCatalogVersionTableCreated() const {
  auto table_id =
      VERIFY_RESULT(ysql_manager_->GetVersionSpecificCatalogTableId(kPgYbCatalogVersionTableId));
  return GetTableInfo(table_id) != nullptr;
}

Status CatalogManager::GetYsqlAllDBCatalogVersionsImpl(
    DbOidToCatalogVersionMap* versions, HybridTime* out_read_ht) {
  // pg_yb_catalog_version exists in every steady-state YSQL-enabled cluster (created during
  // initdb). Callers that may run before the table exists (the initdb path in
  // Master::get_ysql_db_oid_to_cat_version_info_map, and object lock releases) check
  // IsYsqlCatalogVersionTableCreated first. Reading directly here avoids a SharedLock on the
  // catalog manager's main mutex_ on every heartbeat-rate refresh.
  return sys_catalog_->ReadYsqlAllDBCatalogVersions(
      kPgYbCatalogVersionTableId, versions, out_read_ht);
}

// Note: versions and fingerprint are outputs.
Status CatalogManager::GetYsqlAllDBCatalogVersions(
    bool use_cache, DbOidToCatalogVersionMap* versions, uint64_t* fingerprint,
    HybridTime* out_read_ht) {
  // Callers that opt into the cache accept stale (but bounded) versions. Today this includes
  // the heartbeat service (master.cc, master_heartbeat_service.cc) and the master-side Read
  // RPC path (via MasterTabletServer::get_ysql_db_catalog_version). Authoritative callers
  // (e.g. WaitForYsqlBackendsCatalogVersion, ReportYsqlDdlTxnStatus) must pass false.
  //
  // It is ok for the cache to be empty: the heartbeat service will simply not
  // populate catalog versions in its response message, and the tserver will not
  // change its private catalog version map. Some unit tests check the tserver private
  // map before the background task has a chance to populate the cache, so we fall through
  // to read from pg_yb_catalog_version below to make such unit tests happy.
  if (use_cache && pg_catalog_versions_cache_.GetAll(versions, fingerprint, out_read_ht)) {
    return Status::OK();
  }
  // Cannot use cached data, or the cache has never been initialized yet, read
  // from pg_yb_catalog_version table.
  RETURN_NOT_OK(GetYsqlAllDBCatalogVersionsImpl(versions, out_read_ht));
  if (fingerprint) {
    *fingerprint = FingerprintCatalogVersions<DbOidToCatalogVersionMap>(*versions);
    VLOG_WITH_FUNC(3) << "databases: " << versions->size() << ", fingerprint: " << *fingerprint;
  }
  return Status::OK();
}

Result<DbOidVersionToMessageListMap>
CatalogManager::GetYsqlCatalogInvalationMessagesImpl() {
  return sys_catalog_->ReadYsqlCatalogInvalationMessages();
}

Result<DbOidVersionToMessageListMap> CatalogManager::GetYsqlCatalogInvalationMessages(
    bool use_cache) {
  if (!FLAGS_ysql_yb_enable_invalidation_messages) {
    return DbOidVersionToMessageListMap();
  }
  if (use_cache) {
    // We expect that the only caller uses this cache is the heartbeat service.
    // Note that if the periodic background refresh task has not populated
    // the invalidation messages cache yet after the master leader starts, or
    // when the last periodic reading of pg_yb_invalidation_messages has failed, it will
    // be std::nullopt. Returning empty map is fine, as invalidation messages are only
    // used as an optimization and if not there PG simply falls back to full catalog
    // refresh.
    return pg_catalog_versions_cache_.GetInvalMessages();
  }
  return GetYsqlCatalogInvalationMessagesImpl();
}

Status CatalogManager::InitializeTransactionTablesConfig(int64_t term) {
  SysTransactionTablesConfigEntryPB transaction_tables_config;
  transaction_tables_config.set_version(0);

  // Create in memory objects.
  transaction_tables_config_ = new SysConfigInfo(kTransactionTablesConfigType);

  // Prepare write.
  auto l = transaction_tables_config_->LockForWrite();
  *l.mutable_data()->pb.mutable_transaction_tables_config() = std::move(transaction_tables_config);

  // Write to sys_catalog and in memory.
  RETURN_NOT_OK(sys_catalog_->Upsert(term, transaction_tables_config_));
  l.Commit();

  return Status::OK();
}

Status CatalogManager::IncrementTransactionTablesVersion() {
  auto l = CHECK_NOTNULL(transaction_tables_config_.get())->LockForWrite();
  uint64_t new_version = l->pb.transaction_tables_config().version() + 1;
  l.mutable_data()->pb.mutable_transaction_tables_config()->set_version(new_version);

  // Write to sys_catalog and in memory.
  RETURN_NOT_OK(sys_catalog_->Upsert(leader_ready_term(), transaction_tables_config_));
  l.Commit();

  LOG(INFO) << "Set transaction tables version: " << new_version;

  return Status::OK();
}

uint64_t CatalogManager::GetTransactionTablesVersion() {
  auto l = CHECK_NOTNULL(transaction_tables_config_.get())->LockForRead();
  return l->pb.transaction_tables_config().version();
}

Status CatalogManager::WaitForTransactionTableVersionUpdateToPropagate() {
  TSDescriptorVector ts_descriptors;
  master_->ts_manager()->GetAllLiveDescriptors(&ts_descriptors);
  size_t num_descriptors = ts_descriptors.size();

  CountDownLatch latch(num_descriptors);
  std::vector<Status> statuses(num_descriptors, Status::OK());

  for (size_t i = 0; i < num_descriptors; ++i) {
    auto ts_uuid = ts_descriptors[i]->permanent_uuid();
    auto callback = [&latch, &statuses, i](const Status& s) {
      statuses[i] = s;
      latch.CountDown();
    };
    auto task = std::make_shared<AsyncUpdateTransactionTablesVersion>(
        master_, AsyncTaskPool(), ts_uuid, GetTransactionTablesVersion(), callback);
    auto s = ScheduleTask(task);
    if (!s.ok()) {
      statuses[i] = s;
    }
  }

  latch.Wait();

  for (const auto& status : statuses) {
    RETURN_NOT_OK(status);
  }
  return Status::OK();
}

Status CatalogManager::RegisterTsFromRaftConfig(
    const consensus::RaftPeerPB& peer, const LeaderEpoch& epoch) {
  NodeInstancePB instance_pb;
  instance_pb.set_permanent_uuid(peer.permanent_uuid());
  instance_pb.set_instance_seqno(0);

  TSRegistrationPB registration_pb;
  auto* common = registration_pb.mutable_common();
  *common->mutable_private_rpc_addresses() = peer.last_known_private_addr();
  *common->mutable_broadcast_addresses() = peer.last_known_broadcast_addr();
  *common->mutable_cloud_info() = peer.cloud_info();

  // Todo(Rahul) : May need to be changed when we implement table level overrides.
  {
    auto l = ClusterConfig()->LockForRead();
    // If the config has no replication info, use empty string for the placement uuid, otherwise
    // calculate it from the reported peer.
    auto placement_uuid = l->pb.has_replication_info()
        ? VERIFY_RESULT(CatalogManagerUtil::GetPlacementUuidFromRaftPeer(
                            l->pb.replication_info(), peer))
        : "";
    common->set_placement_uuid(placement_uuid);
  }
  return master_->ts_manager()->RegisterFromRaftConfig(
      instance_pb, registration_pb, master_->MakeCloudInfoPB(), epoch, &master_->proxy_cache());
}

Result<tablet::TabletPeerPtr> CatalogManager::GetServingTablet(const TabletId& tablet_id) const {
  return GetServingTablet(Slice(tablet_id));
}

Result<tablet::TabletPeerPtr> CatalogManager::GetServingTablet(const Slice& tablet_id) const {
  // Note: CatalogManager has only one table, 'sys_catalog', with only
  // one tablet.

  if (PREDICT_FALSE(!IsInitialized())) {
    // Master puts up the consensus service first and then initiates catalog manager's creation
    // asynchronously. So this case is possible, but harmless. The RPC will simply be retried.
    // Previously, because we weren't checking for this condition, we would fatal down stream.
    const string& reason = "CatalogManager is not yet initialized";
    YB_LOG_EVERY_N(WARNING, 1000) << reason;
    return STATUS(ServiceUnavailable, reason);
  }

  CHECK(sys_catalog_) << "sys_catalog_ must be initialized!";

  if (master_->opts().IsShellMode()) {
    return STATUS_FORMAT(NotFound,
        "In shell mode: no tablet_id $0 exists in CatalogManager", tablet_id);
  }

  if (sys_catalog_->tablet_id() == tablet_id && sys_catalog_->tablet_peer().get() != nullptr &&
      sys_catalog_->tablet_peer()->CheckRunning().ok()) {
    return tablet_peer();
  }

  return STATUS_FORMAT(NotFound,
      "no SysTable in the RUNNING state exists with tablet_id $0 in CatalogManager", tablet_id);
}

const NodeInstancePB& CatalogManager::NodeInstance() const {
  return master_->instance_pb();
}

Status CatalogManager::GetRegistration(ServerRegistrationPB* reg) const {
  return master_->GetRegistration(reg, server::RpcOnly::kTrue);
}

Status CatalogManager::UpdateMastersListInMemoryAndDisk() {
  DCHECK(master_->opts().IsShellMode());

  if (!master_->opts().IsShellMode()) {
    return STATUS(IllegalState, "Cannot update master's info when process is not in shell mode");
  }

  consensus::ConsensusStatePB consensus_state;
  RETURN_NOT_OK(GetCurrentConfig(&consensus_state));

  if (!consensus_state.has_config()) {
    return STATUS(NotFound, "No Raft config found");
  }

  RETURN_NOT_OK(sys_catalog_->ConvertConfigToMasterAddresses(consensus_state.config()));
  RETURN_NOT_OK(sys_catalog_->CreateAndFlushConsensusMeta(master_->fs_manager(),
                                                          consensus_state.config(),
                                                          consensus_state.current_term()));

  return Status::OK();
}

void CatalogManager::IncrementBackfillAborted() {
  IncrementCounter(metric_backfill_aborted_);
}

Status CatalogManager::EnableBgTasks() {
  LockGuard lock(mutex_);
  background_tasks_.reset(new CatalogManagerBgTasks(master_));
  RETURN_NOT_OK_PREPEND(background_tasks_->Init(),
                        "Failed to initialize catalog manager background tasks");

  cdc_background_tasks_.reset(new CatalogManagerCdcBgTasks(master_));
  RETURN_NOT_OK_PREPEND(cdc_background_tasks_->Init(),
                        "Failed to initialize CDC cleanup background tasks");

  // Add bg thread to rebuild yql system partitions.
  refresh_yql_partitions_task_ = std::make_unique<rpc::ScheduledTaskTracker>();
  refresh_yql_partitions_task_->Bind(&master_->messenger()->scheduler());

  RETURN_NOT_OK(background_tasks_thread_pool_->SubmitFunc(
      [this]() { RebuildYQLSystemPartitions(); }));

  xrepl_parent_tablet_deletion_task_ = std::make_unique<rpc::ScheduledTaskTracker>();
  xrepl_parent_tablet_deletion_task_->Bind(&master_->messenger()->scheduler());

  return Status::OK();
}

void CatalogManager::WakeBgTaskIfPendingUpdates() {
  SharedLock lock(mutex_);
  if (background_tasks_) {
    background_tasks_->WakeIfHasPendingUpdates();
  }
}

Status CatalogManager::StartRemoteBootstrap(const StartRemoteBootstrapRequestPB& req) {
  const TabletId& tablet_id = req.tablet_id();
  std::unique_lock<std::mutex> l(remote_bootstrap_mtx_, std::try_to_lock);
  if (!l.owns_lock()) {
    return STATUS_FORMAT(AlreadyPresent,
        "Remote bootstrap of tablet $0 already in progress", tablet_id);
  }

  if (!master_->opts().IsShellMode()) {
    return STATUS(IllegalState, "Cannot bootstrap a master which is not in shell mode.");
  }

  LOG(INFO) << "Starting remote bootstrap: " << req.ShortDebugString();

  ServerRegistrationPB tablet_leader_peer_conn_info;
  if (!req.is_served_by_tablet_leader()) {
    *tablet_leader_peer_conn_info.mutable_broadcast_addresses() =
        req.tablet_leader_broadcast_addr();
    *tablet_leader_peer_conn_info.mutable_private_rpc_addresses() =
        req.tablet_leader_private_addr();
    *tablet_leader_peer_conn_info.mutable_cloud_info() = req.tablet_leader_cloud_info();
  }

  HostPort bootstrap_peer_addr = HostPortFromPB(DesiredHostPort(
      req.bootstrap_source_broadcast_addr(),
      req.bootstrap_source_private_addr(),
      req.bootstrap_source_cloud_info(),
      master_->MakeCloudInfoPB()));

  RETURN_NOT_OK(master_->InitAutoFlagsFromMasterLeader(bootstrap_peer_addr));

  const string& bootstrap_peer_uuid = req.bootstrap_source_peer_uuid();
  int64_t leader_term = req.caller_term();

  std::shared_ptr<TabletPeer> old_tablet_peer;
  RaftGroupMetadataPtr meta;
  bool replacing_tablet = false;

  if (tablet_exists_) {
    old_tablet_peer = tablet_peer();
    // Nothing to recover if the remote bootstrap client start failed the last time.
    if (old_tablet_peer) {
      meta = old_tablet_peer->tablet_metadata();
      replacing_tablet = true;
    }
  }

  if (replacing_tablet) {
    // Make sure the existing tablet peer is shut down and tombstoned.
    RETURN_NOT_OK(tserver::HandleReplacingStaleTablet(meta,
                                                      old_tablet_peer,
                                                      tablet_id,
                                                      master_->fs_manager()->uuid(),
                                                      leader_term));
  }

  LOG_WITH_PREFIX(INFO) << " Initiating remote bootstrap from peer " << bootstrap_peer_uuid
            << " (" << bootstrap_peer_addr.ToString() << ").";

  auto rb_client = std::make_unique<tserver::RemoteBootstrapClient>(
      tablet_id, master_->fs_manager());

  // Download and persist the remote superblock in TABLET_DATA_COPYING state.
  if (replacing_tablet) {
    RETURN_NOT_OK(rb_client->SetTabletToReplace(meta, leader_term));
  }
  RETURN_NOT_OK(rb_client->Start(
      bootstrap_peer_uuid,
      &master_->proxy_cache(),
      bootstrap_peer_addr,
      tablet_leader_peer_conn_info,
      req.has_pending_config_op_id() ? OpId::FromPB(req.pending_config_op_id()) : OpId(),
      &meta));
  // This SetupTabletPeer is needed by rb_client to perform the remote bootstrap/fetch.
  // And the SetupTablet below to perform "local bootstrap" cannot be done until the remote fetch
  // has succeeded. So keeping them seperate for now.
  sys_catalog_->SetupTabletPeer(meta);
  if (PREDICT_FALSE(FLAGS_TEST_inject_latency_during_remote_bootstrap_secs)) {
    LOG(INFO) << "Injecting " << FLAGS_TEST_inject_latency_during_remote_bootstrap_secs
              << " seconds of latency for test";
    SleepFor(MonoDelta::FromSeconds(FLAGS_TEST_inject_latency_during_remote_bootstrap_secs));
  }

  // From this point onward, the superblock is persisted in TABLET_DATA_COPYING
  // state, and we need to tombstone the tablet if additional steps prior to
  // getting to a TABLET_DATA_READY state fail.
  tablet_exists_ = true;

  // Download all of the remote files.
  TOMBSTONE_NOT_OK(rb_client->FetchAll(tablet_peer()->status_listener()),
                   meta,
                   master_->fs_manager()->uuid(),
                   Format("Remote bootstrap: Unable to fetch data from remote peer $0 ($1)",
                          bootstrap_peer_uuid, bootstrap_peer_addr.ToString()),
                   nullptr);

  // Write out the last files to make the new replica visible and update the
  // TabletDataState in the superblock to TABLET_DATA_READY.
  // Finish() will call EndRemoteSession() and wait for the leader to successfully submit a
  // ChangeConfig request (to change this master's role from PRE_VOTER or PRE_OBSERVER to VOTER or
  // OBSERVER respectively). If the RPC times out, we will ignore the error (since the leader could
  // have successfully submitted the ChangeConfig request and failed to respond before in time)
  // and check the committed config until we find that this master's role has changed, or until we
  // time out which will cause us to tombstone the tablet.
  TOMBSTONE_NOT_OK(rb_client->Finish(),
                   meta,
                   master_->fs_manager()->uuid(),
                   "Remote bootstrap: Failed calling Finish()",
                   nullptr);

  // Synchronous tablet open for "local bootstrap".
  RETURN_NOT_OK(tserver::ShutdownAndTombstoneTabletPeerNotOk(
      sys_catalog_->OpenTablet(meta), sys_catalog_->tablet_peer(), meta,
      master_->fs_manager()->uuid(), "Remote bootstrap: Failed opening sys catalog"));

  // Set up the in-memory master list and also flush the cmeta.
  RETURN_NOT_OK(UpdateMastersListInMemoryAndDisk());

  master_->SetShellMode(false);

  // Call VerifyChangeRoleSucceeded only after we have set shell mode to false. Otherwise,
  // CatalogManager::GetTabletPeer will always return an error, and the consensus will never get
  // updated.
  auto consensus = VERIFY_RESULT(sys_catalog_->tablet_peer()->GetConsensus());
  auto status = rb_client->VerifyChangeRoleSucceeded(consensus);

  if (!status.ok()) {
    LOG_WITH_PREFIX(WARNING) << "Remote bootstrap finished. "
                             << "Failed calling VerifyChangeRoleSucceeded: "
                             << status.ToString();
  } else {
    LOG_WITH_PREFIX(INFO) << "Remote bootstrap finished successfully";
  }

  LOG(INFO) << "Master completed remote bootstrap and is out of shell mode.";

  // Now that we're no longer in shell mode, make call to fetch encryption keys from other masters.
  RETURN_NOT_OK(GetUniverseKeyRegistryFromOtherMastersAsync());
  RETURN_NOT_OK(EnableBgTasks());

  return Status::OK();
}

Status CatalogManager::SendAlterTableRequest(
    const scoped_refptr<TableInfo>& table, const LeaderEpoch& epoch,
    const AlterTableRequestPB* req,
    std::shared_ptr<AlterTableBatchTracker> cdc_alter_batch_tracker) {
  bool is_ysql_table_with_transaction_metadata =
      table->GetTableType() == TableType::PGSQL_TABLE_TYPE &&
      req != nullptr &&
      req->has_transaction() &&
      req->transaction().has_transaction_id();

  TransactionId txn_id = TransactionId::Nil();
  if (is_ysql_table_with_transaction_metadata) {
    {
      LOG(INFO) << "Persist transaction metadata into SysTableEntryPB for table ID " << table->id();
      TRACE("Locking table");
      auto l = table->LockForWrite();
      auto& tablet_data = *l.mutable_data();
      auto& table_pb = tablet_data.pb;
      table_pb.mutable_transaction()->CopyFrom(req->transaction());

      // Update sys-catalog with the transaction ID.
      TRACE("Updating table metadata on disk");
      RETURN_NOT_OK(sys_catalog_->Upsert(epoch, table.get()));

      // Update the in-memory state.
      TRACE("Committing in-memory state");
      l.Commit();
    }
    txn_id = VERIFY_RESULT(FullyDecodeTransactionId(req->transaction().transaction_id()));
  }

  return SendAlterTableRequestInternal(
      table, txn_id, epoch, req, std::move(cdc_alter_batch_tracker));
}

Status CatalogManager::SendAlterTableRequestInternal(
    const scoped_refptr<TableInfo>& table, const TransactionId& txn_id, const LeaderEpoch& epoch,
    const AlterTableRequestPB* req,
    std::shared_ptr<AlterTableBatchTracker> cdc_alter_batch_tracker) {
  for (const auto& tablet : VERIFY_RESULT(table->GetTablets())) {
    std::shared_ptr<AsyncAlterTable> call;

    // CDC SDK Create Stream context
    if (req && req->has_cdc_sdk_stream_id()) {
      LOG(INFO) << " CDC stream id context : " << req->cdc_sdk_stream_id();
      xrepl::StreamId stream_id =
        VERIFY_RESULT(xrepl::StreamId::FromString(req->cdc_sdk_stream_id()));
      auto tablets = VERIFY_RESULT(table->GetTablets());
      if (tablets.size() == 1 && tablets[0]->tablet_id() == master::kSysCatalogTabletId &&
          FLAGS_ysql_yb_enable_implicit_dynamic_tables_logical_replication &&
          FLAGS_cdc_enable_dynamic_schema_changes) {
        RETURN_NOT_OK(SetAllInitialCDCSDKRetentionBarriersOnCatalogTable(table, stream_id));
        return Status::OK();
      }
      AsyncTaskThrottlerBase* throttler = nullptr;
      if (!cdc_alter_batch_tracker || cdc_alter_batch_tracker->use_throttler()) {
        throttler = GetCDCStreamAlterTableThrottler();
      }
      call = std::make_shared<AsyncAlterTable>(
          master_, AsyncTaskPool(), tablet, table, txn_id, epoch, stream_id,
          req->cdc_sdk_require_history_cutoff(), throttler, cdc_alter_batch_tracker);
    } else {
      call = std::make_shared<AsyncAlterTable>(
          master_, AsyncTaskPool(), tablet, table, txn_id, epoch, cdc_alter_batch_tracker);
    }
    table->AddTask(call);
    if (PREDICT_FALSE(FLAGS_TEST_slowdown_alter_table_rpcs_ms > 0)) {
      LOG(INFO) << "Sleeping for " << tablet->id() << " " << FLAGS_TEST_slowdown_alter_table_rpcs_ms
                << "ms before sending async alter table request";
      SleepFor(MonoDelta::FromMilliseconds(FLAGS_TEST_slowdown_alter_table_rpcs_ms));
    }
    RETURN_NOT_OK(ScheduleTask(call));
  }
  return Status::OK();
}

Status CatalogManager::SendSplitTabletRequest(
    const TabletInfoPtr& tablet, std::vector<TabletId>& new_tablet_ids,
    const std::vector<std::string>& split_encoded_keys,
    const std::vector<std::string>& split_partition_keys, const LeaderEpoch& epoch) {
  VLOG(2) << "Scheduling SplitTablet request to leader tserver for source tablet ID: "
          << tablet->tablet_id() << ", after-split tablet IDs: " << AsString(new_tablet_ids);
  auto call = std::make_shared<AsyncSplitTablet>(
      master_, AsyncTaskPool(), tablet, new_tablet_ids, split_encoded_keys, split_partition_keys,
      epoch);
  tablet->table()->AddTask(call);
  return ScheduleTask(call);
}

void CatalogManager::DeleteTabletReplicas(
    const TabletInfoPtr& tablet, const std::string& msg, HideOnly hide_only, KeepData keep_data,
    const TransactionId& exclude_aborting_transaction_id,
    const LeaderEpoch& epoch) {
  auto locations = tablet->GetReplicaLocations();
  LOG(INFO) << "Sending DeleteTablet for " << locations->size()
            << " replicas of tablet " << tablet->tablet_id();
  for (const auto& [ts_uuid, _] : *locations) {
    SendDeleteTabletRequest(
        tablet->tablet_id(), TABLET_DATA_DELETED, std::nullopt, tablet->table(), ts_uuid, msg,
        epoch, hide_only, keep_data, exclude_aborting_transaction_id);
  }
}

Status CatalogManager::CheckIfForbiddenToDeleteTabletOf(const TableInfo& table) {
  // Do not delete the system catalog tablet.
  if (table.is_system()) {
    return STATUS(InvalidArgument, "It is not allowed to delete the system table tablet");
  }
  // Do not delete the tablet of a colocated table.
  if (table.IsSecondaryTable()) {
    return STATUS(InvalidArgument, "It is not allowed to delete tablets of the colocated tables.");
  }
  return Status::OK();
}

Status CatalogManager::DeleteOrHideTablets(
    const DeletingTableData& table, const LeaderEpoch& epoch) {
  // Send a DeleteTablet() request to each tablet replica in the table.
  RETURN_NOT_OK(DeleteOrHideTabletsOfTable(
      *table.table_info_with_write_lock, table.delete_retainer, epoch));
  if (!table.table_info_with_write_lock->IsSecondaryTable()) {
    return Status::OK();
  }

  // TryRemoveFromTablegroup only affects tables that are part of some tablegroup.
  // We directly remove it from tablegroup no matter if it is retained by snapshot schedules.
  // Note that we call TryRemoveFromTablegroup irrespective of colocated_tablet because
  // it is possible that the tablet is already removed from table by a racing thread and
  // in that case colocated_tablet will be nullptr.
  RETURN_NOT_OK(TryRemoveFromTablegroup(table.table_info_with_write_lock->id()));

  // A vector index lives on the tablets of its indexed table. When both are dropped, the tablets
  // may be freed by the background cleanup before the index gets here. It is ok to skip them as
  // a freed tablet is already deleted -- there is nothing to remove the index from.
  auto colocated_tablets = VERIFY_RESULT(
      table.table_info_with_write_lock->GetTabletsIncludeInactive(SkipFreedTablets::kTrue));
  for (const auto& colocated_tablet : colocated_tablets) {
    // Send a RemoveTableFromTablet() request to each
    // colocated parent tablet replica in the table.
    if (table.delete_retainer.IsHideOnly()) {
      // Set the snapshot schedules that prevented the table from getting deleted.
      const auto retained_by_snapshot_schedules =
          table.delete_retainer.RetainedBySnapshotSchedules();
      if (!retained_by_snapshot_schedules.empty()) {
        auto tablet_lock = colocated_tablet->LockForWrite();

        *tablet_lock.mutable_data()->pb.mutable_retained_by_snapshot_schedules() =
            retained_by_snapshot_schedules;

        // Upsert to sys catalog and commit to memory.
        RETURN_NOT_OK(sys_catalog_->Upsert(epoch, colocated_tablet));
        tablet_lock.Commit();
      }
      CheckTableDeleted(table.table_info_with_write_lock.info, epoch);
    } else {
      LOG(INFO)
          << "Notifying tablet with id " << colocated_tablet->tablet_id()
          << " to remove this colocated table " << table.table_info_with_write_lock->name()
          << " from its metadata.";
      auto call = std::make_shared<AsyncRemoveTableFromTablet>(
          master_, AsyncTaskPool(), colocated_tablet, table.table_info_with_write_lock.info,
          epoch);
      table.table_info_with_write_lock->AddTask(call);
      WARN_NOT_OK(ScheduleTask(call), "Failed to send RemoveTableFromTablet request");
    }
  }
  return Status::OK();
}

Status CatalogManager::DeleteOrHideTabletsOfTable(
    const TableInfo& table_info, const TabletDeleteRetainerInfo& delete_retainer,
    const LeaderEpoch& epoch) {
  // System and colocated tables do not own their tablets, so the tablets are not deleted with them.
  // GetTabletsIncludeInactive() must not be called before this check: a colocated table, e.g.
  // a vector index, holds only weak pointers to tablets owned by another table. DROP DATABASE
  // deletes that table first, and the background cleanup may free its tablets before this table
  // is processed, so GetTabletsIncludeInactive() would fail and leave the database FAILED.
  if (table_info.is_system() || table_info.IsSecondaryTable()) {
    if (FLAGS_enable_table_rewrite_for_cdcsdk_table && delete_retainer.active_cdcsdk &&
        table_info.IsSecondaryTable()) {
      // Indexes, including vector indexes, are never part of a CDCSDK stream, so only a regular
      // colocated table gets here, and it lives on exactly one tablet. The entry records only the
      // tablet id and does not keep the tablet alive.
      DCHECK(!table_info.is_vector_index())
          << "Vector index in a CDCSDK stream: " << table_info.ToString();
      auto tablets = VERIFY_RESULT(table_info.GetTabletsIncludeInactive());
      LockGuard lock(mutex_);
      RSTATUS_DCHECK(
          tablets.size() == 1, InternalError, "Colocated table has more than one tablet");
      // An entry is added to colocated_tables_retained_by_cdcsdk_ here so that the colocated table
      // is not deleted by the bg thread. The hide time will get overwritten when the table is
      // marked as hidden.
      colocated_tables_retained_by_cdcsdk_.emplace(
          table_info.id(), std::make_pair(tablets[0]->tablet_id(), HybridTime::kMax));
    }
    return Status::OK();
  }

  auto tablets = VERIFY_RESULT(table_info.GetTabletsIncludeInactive());
  std::sort(tablets.begin(), tablets.end(), [](const auto& lhs, const auto& rhs) {
    return lhs->tablet_id() < rhs->tablet_id();
  });

  string deletion_msg = "Table deleted at " + LocalTimeAsString();

  // If the table was marked for deletion due to a subtransaction rollback, the DDL transaction ID
  // is already stored in TableInfo. If we successfully retrieved it, we can skip the redundant
  // check. Otherwise, we fall back to checking IsTableDeletionDueToRollbackToSubTxn.
  TransactionId exclude_abort_txn_id = table_info.GetExcludeAbortingTransactionId();
  if (exclude_abort_txn_id.IsNil() && FLAGS_ysql_yb_enable_ddl_savepoint_support) {
    TransactionId txn_id_on_table = TransactionId::Nil();
    if (IsTableDeletionDueToRollbackToSubTxn(&table_info, txn_id_on_table)) {
      exclude_abort_txn_id = txn_id_on_table;
    }
  }

  RETURN_NOT_OK(DeleteOrHideTabletsAndSendRequests(
      tablets, delete_retainer, deletion_msg, epoch, exclude_abort_txn_id));

  if (table_info.IsColocatedDbParentTable()) {
    LockGuard lock(mutex_);
    colocated_db_tablets_map_.erase(table_info.namespace_id());
  } else if (table_info.IsTablegroupParentTable()) {
    // In the case of dropped tablegroup parent table, need to delete tablegroup info.
    LockGuard lock(mutex_);
    TablegroupId tablegroup_id = GetTablegroupIdFromParentTableId(table_info.id());
    RETURN_NOT_OK(tablegroup_manager_->Remove(tablegroup_id));
  }
  return Status::OK();
}

Status CatalogManager::DeleteOrHideTabletsAndSendRequests(
    const TabletInfos& tablets, const TabletDeleteRetainerInfo& delete_retainer,
    const std::string& reason, const LeaderEpoch& epoch,
    TransactionId exclude_abort_txn_id) {
  const auto hide_only = HideOnly(delete_retainer.IsHideOnly());

  struct TabletData {
    TabletInfoPtr tablet;
    TabletInfo::WriteLock lock;
    bool transaction_status_tablet;
  };

  TEST_SYNC_POINT("CatalogManager::DeleteOrHideTabletsAndSendRequests::Start");

  std::vector<TabletInfoPtr> marked_as_hidden;

  std::vector<TabletData> tablets_data;
  tablets_data.reserve(tablets.size());
  std::vector<TabletInfo*> tablet_infos;
  tablet_infos.reserve(tablets_data.size());

  // Grab tablets and tablet write locks. The list should already be in tablet_id sorted order.
  for (const auto& tablet : tablets) {
    if (!tablets_data.empty()) {
      // Aborts in debug builds and returns IllegalState in release builds.
      RSTATUS_DCHECK_LT(
          tablets_data.back().tablet->tablet_id(), tablet->tablet_id(), IllegalState,
          "Tablets must be sorted by tablet id");
    }
    auto tablet_data = TabletData{
        .tablet = tablet,
        .lock = tablet->LockForWrite(),
        .transaction_status_tablet =
            (tablet->table()->GetTableType() == TRANSACTION_STATUS_TABLE_TYPE),
    };

    tablets_data.emplace_back(std::move(tablet_data));
    tablet_infos.emplace_back(tablet.get());
  }

  // Use the same hybrid time for all hidden tablets.
  HybridTime hide_hybrid_time = master_->clock()->Now();

  // Mark the tablets as deleted.
  for (auto& tablet_data : tablets_data) {
    auto& tablet = tablet_data.tablet;
    auto& tablet_lock = tablet_data.lock;
    if (hide_only) {
      // Don't call table()->RemoveTablet for hidden tablets as they are needed to support
      // CLONE, PITR, SELECT AS-OF.
      LOG(INFO) << Format("Hiding tablet $0 with hide time: $1",
          tablet->tablet_id(), hide_hybrid_time);
      if (!tablet_lock->ListedAsHidden()) {
        marked_as_hidden.push_back(tablet);
      }

      MarkTabletAsHidden(tablet_lock.mutable_data()->pb, hide_hybrid_time, delete_retainer);
    } else {
      LOG(INFO) << "Deleting tablet " << tablet->tablet_id();
      VERIFY_RESULT(tablet->table()->RemoveTablet(tablet->id(), DeactivateOnly::kTrue));
      if (!tablet_data.transaction_status_tablet) {
        tablet_lock.mutable_data()->set_state(SysTabletsEntryPB::DELETED, reason);
      }
    }
  }

  // Update all the tablet states in raft in bulk.
  RETURN_NOT_OK(sys_catalog_->Upsert(epoch, tablet_infos));

  for (auto& tablet_data : tablets_data) {
    LOG(INFO) << (hide_only ? "Hid" : "Deleted") << " tablet " << tablet_data.tablet->tablet_id();
    tablet_data.lock.Commit();
    if (!hide_only) {
      tablet_data.tablet->StopCountingReplicaLoad();
    }
  }

  TEST_SYNC_POINT("CatalogManager::DeleteOrHideTabletsAndSendRequests::AddToMaps");
  RecordHiddenTablets(marked_as_hidden, delete_retainer);

  for (auto& tablet_data : tablets_data) {
    auto& tablet = tablet_data.tablet;
    if (tablet_data.transaction_status_tablet) {
      // Transaction status table tablets need to be prepared before deletion.
      auto leader = VERIFY_RESULT(tablet->GetLeader());
      RETURN_NOT_OK(SendPrepareDeleteTransactionTabletRequest(
          tablet, leader->permanent_uuid(), reason, hide_only, epoch));
    } else {
      DeleteTabletReplicas(
          tablet, reason, hide_only, KeepData::kFalse, exclude_abort_txn_id, epoch);
    }
  }

  return Status::OK();
}

Status CatalogManager::SendPrepareDeleteTransactionTabletRequest(
    const TabletInfoPtr& tablet, const std::string& leader_uuid,
    const std::string& reason, HideOnly hide_only, const LeaderEpoch& epoch) {
  if (PREDICT_FALSE(FLAGS_TEST_disable_tablet_deletion)) {
    return Status::OK();
  }
  auto table = tablet->table();
  LOG_WITH_PREFIX(INFO) << "Preparing tablet " << tablet->tablet_id() << " for deletion on leader "
                        << leader_uuid << " (" << reason << ")";
  auto call = std::make_shared<AsyncPrepareDeleteTransactionTablet>(
      master_, AsyncTaskPool(), leader_uuid, table, tablet, reason, hide_only, epoch);
  if (table) {
    table->AddTask(call);
  }

  return ScheduleTask(call);
}

void CatalogManager::SendDeleteTabletRequest(
    const TabletId& tablet_id, TabletDataState delete_type,
    const std::optional<int64_t>& cas_config_opid_index_less_or_equal,
    const scoped_refptr<TableInfo>& table, const std::string& ts_uuid, const string& reason,
    const LeaderEpoch& epoch, HideOnly hide_only, KeepData keep_data,
    const TransactionId& exclude_aborting_transaction_id) {
  if (PREDICT_FALSE(FLAGS_TEST_disable_tablet_deletion)) {
    return;
  }
  LOG_WITH_PREFIX(INFO)
      << (hide_only ? "Hiding" : "Deleting") << " tablet " << tablet_id << " on peer "
      << ts_uuid << " with delete type "
      << TabletDataState_Name(delete_type) << " (" << reason << ")";
  auto call = std::make_shared<AsyncDeleteReplica>(
      master_, AsyncTaskPool(), ts_uuid, table, tablet_id, delete_type,
      cas_config_opid_index_less_or_equal, epoch,
      GetDeleteReplicaTaskThrottler(ts_uuid), reason);
  if (hide_only) {
    call->set_hide_only(hide_only);
  }
  if (keep_data) {
    call->set_keep_data(keep_data);
  }
  if (!exclude_aborting_transaction_id.IsNil()) {
    call->set_exclude_aborting_transaction_id(exclude_aborting_transaction_id);
  }
  if (table != nullptr) {
    table->AddTask(call);
    if (table->is_index()) {
      TEST_SYNC_POINT("CatalogManager::SendDeleteTabletRequest:IndexTable");
    }
  }

  auto status = ScheduleTask(call);
  WARN_NOT_OK(status, Format("Failed to send delete request for tablet $0", tablet_id));
}

std::shared_ptr<AsyncDeleteReplica> CatalogManager::MakeDeleteReplicaTask(
    const TabletServerId& peer_uuid, const TableInfoPtr& table, const TabletId& tablet_id,
    tablet::TabletDataState delete_type,
    std::optional<int64_t> cas_config_opid_index_less_or_equal, LeaderEpoch epoch,
    const std::string& reason) {
  auto task = std::make_shared<AsyncDeleteReplica>(
      master_, AsyncTaskPool(), peer_uuid, table, tablet_id, delete_type,
      cas_config_opid_index_less_or_equal, epoch, GetDeleteReplicaTaskThrottler(peer_uuid), reason);
  if (table) {
    auto exclude_txn_id = table->GetExcludeAbortingTransactionId();
    if (!exclude_txn_id.IsNil()) {
      task->set_exclude_aborting_transaction_id(exclude_txn_id);
    }
  }
  return task;
}

void CatalogManager::SetTabletReplicaLocations(
    const TabletInfoPtr& tablet, const std::shared_ptr<TabletReplicaMap>& replica_locations) {
  tablet->SetReplicaLocations(replica_locations);
  tablet_locations_version_.fetch_add(1, std::memory_order_acq_rel);
}

void CatalogManager::UpdateTabletReplicaLocations(
    const TabletInfoPtr& tablet, const std::string& ts_uuid, const TabletReplica& replica) {
  tablet->UpdateReplicaLocations(ts_uuid, replica);
  tablet_locations_version_.fetch_add(1, std::memory_order_acq_rel);
}

Result<std::shared_ptr<AsyncTryStepDown>> CatalogManager::ScheduleTryStepDownTask(
    const TabletInfoPtr& tablet, const ConsensusStatePB& cstate,
    const string& change_config_ts_uuid, bool also_remove_replica, const LeaderEpoch& epoch,
    const string& reason, const string& new_leader_uuid) {
  auto task = std::make_shared<AsyncTryStepDown>(
      master_, AsyncTaskPool(), tablet, cstate, change_config_ts_uuid, also_remove_replica, epoch,
      reason, new_leader_uuid);
  tablet->table()->AddTask(task);
  RETURN_NOT_OK(ScheduleTask(task));
  return task;
}

Result<std::shared_ptr<AsyncRemoveServerTask>> CatalogManager::ScheduleRemoveServerTask(
    const TabletInfoPtr& tablet, const ConsensusStatePB& cstate,
    const string& change_config_ts_uuid, const LeaderEpoch& epoch, const std::string& reason) {
  // Check if the user wants the leader to be stepped down.
  auto task = std::make_shared<AsyncRemoveServerTask>(
      master_, AsyncTaskPool(), tablet, cstate, change_config_ts_uuid, epoch, reason);
  tablet->table()->AddTask(task);
  RETURN_NOT_OK(ScheduleTask(task));
  return task;
}

Result<std::shared_ptr<AsyncAddServerTask>> CatalogManager::ScheduleAddServerTask(
    const TabletInfoPtr& tablet, PeerMemberType member_type,
    const ConsensusStatePB& cstate, const string& change_config_ts_uuid, const LeaderEpoch& epoch,
    const std::string& reason) {
  auto task = std::make_shared<AsyncAddServerTask>(
      master_, AsyncTaskPool(), tablet, member_type, cstate, change_config_ts_uuid, epoch, reason);
  tablet->table()->AddTask(task);
  RETURN_NOT_OK(ScheduleTask(task));
  return task;
}

Result<std::shared_ptr<RetryingRpcTask>> CatalogManager::ScheduleAlterTabletTierTask(
    const TabletInfoPtr& tablet, const TabletServerId& ts_uuid, const std::string& target_tier,
    const LeaderEpoch& epoch, const std::string& reason) {
  auto task = std::make_shared<AsyncAlterTabletTier>(
      master_, AsyncTaskPool(), tablet, ts_uuid, target_tier, epoch, reason);
  tablet->table()->AddTask(task);
  RETURN_NOT_OK(ScheduleTask(task));
  return task;
}

void CatalogManager::ExtractTabletsToProcess(
    TabletInfos *tablets_to_delete,
    TableToTabletInfos *tablets_to_process) {
  SharedLock lock(mutex_);

  // TODO: At the moment we loop through all the tablets
  //       we can keep a set of tablets waiting for "assignment"
  //       or just a counter to avoid to take the lock and loop through the tablets
  //       if everything is "stable".

  for (const auto& [_, tablet] : *tablet_map_) {
    auto table = tablet->table();
    if (!table) {
      // Tablet is orphaned or in preparing state, continue.
      continue;
    }

    // acquire table lock before tablets.
    auto table_lock = table->LockForRead();
    auto tablet_lock = tablet->LockForRead();

    // If the table is deleted or the tablet was replaced at table creation time.
    if (tablet_lock->is_deleted() || table_lock->started_deleting()) {
      // Process this table deletion only once (tombstones for table may remain longer).
      if (tables_->FindTableOrNull(tablet->table()->id()) != nullptr) {
        tablets_to_delete->push_back(tablet);
      }
      // Don't process deleted tables regardless.
      continue;
    }

    // Running tablets.
    if (tablet_lock->is_running()) {
      // TODO: handle last update > not responding timeout?
      continue;
    }

    // Tablets not yet assigned or with a report just received.
    (*tablets_to_process)[tablet->table()->id()].push_back(tablet);
  }
}

bool CatalogManager::AreTablesDeletingOrHiding() {
  SharedLock lock(mutex_);

  for (const auto& table : tables_->GetAllTables()) {
    auto table_lock = table->LockForRead();
    // TODO(jason): possibly change this to started_deleting when we begin removing DELETED tables
    // from tables_ (see CleanUpDeletedTables).
    if (table_lock->is_deleting() || table_lock->is_hiding()) {
      return true;
    }
  }
  return false;
}

struct DeferredAssignmentActions {
  std::vector<TabletInfoPtr> modified_tablets;
  std::vector<TabletInfoPtr> needs_create_rpc;
};

void CatalogManager::HandleAssignPreparingTablet(const TabletInfoPtr& tablet,
                                                 DeferredAssignmentActions* deferred) {
  // The tablet was just created (probably by a CreateTable RPC).
  // Update the state to "creating" to be ready for the creation request.
  tablet->mutable_metadata()->mutable_dirty()->set_state(
    SysTabletsEntryPB::CREATING, "Sending initial creation of tablet");
  deferred->modified_tablets.push_back(tablet);
  deferred->needs_create_rpc.push_back(tablet);
  VLOG(1) << "Assign new tablet " << tablet->ToString();
}

bool CatalogManager::ShouldReplaceCreatingTablet(const TabletInfo& tablet) {
  MonoDelta time_since_updated =
      MonoTime::Now().GetDeltaSince(tablet.last_update_time());
  int64_t remaining_timeout_ms =
      FLAGS_tablet_creation_timeout_ms - time_since_updated.ToMilliseconds();

  auto lock = tablet.LockForRead();
  if (lock->pb.state() != SysTabletsEntryPB::CREATING) {
    return false;
  }

  if (lock->pb.has_split_parent_tablet_id()) {
    // No need to recreate post-split tablets, since this is always done on source tablet replicas.
    VLOG_WITH_FUNC(2) << "Post-split tablet " << tablet.ToString() << " still being created.";
    return false;
  }

  if (lock->pb.created_by_clone()) {
    // No need to recreate cloned tablets, since this is always done on source tablet replicas.
    VLOG_WITH_FUNC(2) << "Cloned tablet " << tablet.ToString() << " still being created.";
    return false;
  }

  // Skip the tablet if the assignment timeout is not yet expired.
  if (remaining_timeout_ms > 0) {
    VLOG_WITH_FUNC(2) << "Tablet " << tablet.ToString() << " still being created. "
            << remaining_timeout_ms << "ms remain until timeout.";
    return false;
  }

  return true;
}

Status CatalogManager::HandleAssignCreatingTablet(
    const TabletInfoPtr& tablet, const TabletInfoPtr& replacement,
    DeferredAssignmentActions* deferred, TabletInfos* new_tablets) {
  const PersistentTabletInfo& old_info = tablet->metadata().state();

  // The "tablet creation" was already sent, but we didn't receive an answer
  // within the timeout. So the tablet will be replaced by a new one.
  SetupTabletInfo(
      *replacement, *tablet->table(), old_info.pb.partition(), SysTabletsEntryPB::PREPARING);
  LOG(WARNING) << "Tablet " << tablet->ToString() << " was not created within "
               << "the allowed timeout. Replacing with a new tablet "
               << replacement->tablet_id();

  RETURN_NOT_OK(tablet->table()->ReplaceTablet(tablet, replacement));

  // Mark old tablet as replaced.
  tablet->mutable_metadata()->mutable_dirty()->set_state(
    SysTabletsEntryPB::REPLACED,
    Format("Replaced by $0 at $1",
           replacement->tablet_id(), LocalTimeAsString()));

  // Mark new tablet as being created.
  replacement->mutable_metadata()->mutable_dirty()->set_state(
    SysTabletsEntryPB::CREATING,
    Format("Replacement for $0", tablet->tablet_id()));

  deferred->modified_tablets.push_back(tablet);
  deferred->modified_tablets.push_back(replacement);
  deferred->needs_create_rpc.push_back(replacement);
  VLOG_WITH_FUNC(1) << "Replaced tablet " << tablet->tablet_id()
          << " with " << replacement->tablet_id()
          << " (table " << tablet->table()->ToString() << ")";

  new_tablets->push_back(replacement);
  return Status::OK();
}

// TODO: we could batch the IO onto a background thread.
Status CatalogManager::HandleTabletSchemaVersionReport(
    TabletInfo* tablet, uint32_t version, const LeaderEpoch& epoch,
    const scoped_refptr<TableInfo>& table_info) {
  scoped_refptr<TableInfo> table;
  if (table_info) {
    table = table_info;
  } else {
    table = tablet->table();
  }

  // Update the schema version if it's the latest.
  tablet->set_reported_schema_version(table->id(), version);
  VLOG_WITH_PREFIX_AND_FUNC(1)
      << "Tablet " << tablet->tablet_id() << " reported version " << version;

  // Verify if it's the last tablet report, and the alter completed.
  {
    auto l = table->LockForRead();
    // A recorded backfill job with no backfill running means the backfill was lost.
    const bool resume_backfill = l->pb.backfill_jobs_size() > 0 && !table->IsBackfilling();
    if (l->pb.state() != SysTablesEntryPB::ALTERING && !resume_backfill) {
      VLOG_WITH_PREFIX_AND_FUNC(2) << "Table " << table->ToString() << " is not altering";
      return Status::OK();
    }

    uint32_t current_version = l->pb.version();
    if (VERIFY_RESULT(table->IsAlterInProgress(current_version))) {
      VLOG_WITH_PREFIX_AND_FUNC(2) << "Table " << table->ToString() << " has IsAlterInProgress ("
                                   << current_version << ")";
      return Status::OK();
    }

    // If it's undergoing a PITR restore, no need to launch next version.
    if (VERIFY_RESULT(IsTableUndergoingPitrRestore(*table))) {
      LOG(INFO) << "Table " << table->ToString() << " is undergoing a PITR restore currently";
      return Status::OK();
    }
  }

  // Clean up any DDL verification state that is waiting for this Alter to complete.
  RemoveDdlTransactionState(table->id(), table->EraseDdlTxnsWaitingForSchemaVersion(version));

  if (FLAGS_ysql_yb_enable_ddl_savepoint_support) {
    RemoveDdlRollbackToSubTxnState(
        table->id(), table->EraseDdlTxnForRollbackToSubTxnWaitingForSchemaVersion(version));
  }

  return MultiStageAlterTable::HandleSchemaVersionReported(this, table, version, epoch);
}

Status CatalogManager::ProcessPendingAssignmentsPerTable(
    const TableId& table_id, const TabletInfos& tablets, const LeaderEpoch& epoch,
    CMGlobalLoadState* global_load_state) {
  VLOG_WITH_FUNC(1) << "table_id: " << table_id;

  TSDescriptorVector ts_descs = GetAllLiveNotBlacklistedTServers();

  // Initialize this table load state.
  CMPerTableLoadState table_load_state(global_load_state);
  RETURN_NOT_OK(InitializeTableLoadState(table_id, ts_descs, &table_load_state));

  // Replacements for tablets that timed out in CREATING state are created before any write lock
  // is taken, so old and new tablets can all be locked in tablet id order, the order
  // DeleteOrHideTabletsAndSendRequests uses.
  std::unordered_map<TabletInfo*, TabletInfoPtr> replacements;
  auto locked_tablets = tablets;
  for (const TabletInfoPtr& tablet : tablets) {
    if (ShouldReplaceCreatingTablet(*tablet)) {
      auto replacement = MakeUnlockedTabletInfo(tablet->table());
      locked_tablets.push_back(replacement);
      replacements.emplace(tablet.get(), std::move(replacement));
    }
  }
  std::ranges::sort(locked_tablets, std::less<>(), &TabletInfo::tablet_id);
  for (const TabletInfoPtr& tablet : locked_tablets) {
    tablet->mutable_metadata()->StartMutation();
  }
  // Unlocks all tablets, including unused replacements, at the end of this scope.
  ScopedInfoCommitter<TabletInfo> unlocker(&locked_tablets);

  // Replacements added to the table, removed again if the round fails.
  TabletInfos new_tablets;

  DeferredAssignmentActions deferred;

  // Iterate over each of the tablets and handle it, whatever state
  // it may be in. The actions required for the tablet are collected
  // into 'deferred'.
  for (const TabletInfoPtr& tablet : tablets) {
    SysTabletsEntryPB::State t_state = tablet->metadata().state().pb.state();

    switch (t_state) {
      case SysTabletsEntryPB::PREPARING:
        HandleAssignPreparingTablet(tablet, &deferred);
        break;

      case SysTabletsEntryPB::CREATING: {
        auto it = replacements.find(tablet.get());
        if (it != replacements.end()) {
          auto replacement = std::move(it->second);
          replacements.erase(it);
          RETURN_NOT_OK(HandleAssignCreatingTablet(tablet, replacement, &deferred, &new_tablets));
        }
        break;
      }

      default:
        VLOG_WITH_FUNC(2)
            << "Nothing to do for tablet " << tablet->tablet_id() << ": state = "
            << SysTabletsEntryPB_State_Name(t_state);
        break;
    }
  }

  // A tablet may have left CREATING state between the check and the write lock.
  for (const auto& [_, replacement] : replacements) {
    replacement->mutable_metadata()->AbortMutation();
    std::erase(locked_tablets, replacement);
  }

  // Nothing to do.
  if (deferred.modified_tablets.empty() &&
      deferred.needs_create_rpc.empty()) {
    return Status::OK();
  }

  // For those tablets which need to be created in this round, assign replicas.
  Status s;
  std::unordered_set<TableInfo*> ok_status_tables;
  Result<std::vector<PlacementCandidates>> candidates = std::vector<PlacementCandidates>();
  TableInfoPtr table;
  if (!deferred.needs_create_rpc.empty()) {
    table = deferred.needs_create_rpc.front()->table();
    candidates = BuildPlacementCandidates(table, ts_descs);
  }
  for (const TabletInfoPtr& tablet : deferred.needs_create_rpc) {
    DCHECK_EQ(tablet->table(), table);
    // NOTE: if we fail to select replicas on the first pass (due to
    // insufficient Tablet Servers being online), we will still try
    // again unless the tablet/table creation is cancelled.
    s = candidates.ok()
        ? SelectReplicasForTablet(ts_descs, *candidates, tablet, &table_load_state,
                                  global_load_state)
        : candidates.status();
    if (!s.ok()) {
      LOG_WITH_FUNC(INFO) << "Select replicas for tablet " << tablet->id() << " failed: " << s;
      s = s.CloneAndPrepend(Format(
          "An error occurred while selecting replicas for tablet $0: $1",
          tablet->tablet_id(), s.ToString()));
      tablet->table()->SetCreateTableErrorStatus(s);
      break;
    } else {
      VLOG_WITH_FUNC(1)
          << "Selected replicas for tablet " << tablet->id() << ": "
          << AsString(tablet->mutable_metadata()->mutable_dirty()->pb.committed_consensus_state());
      ok_status_tables.emplace(tablet->table().get());
    }
  }

  // Update the sys catalog with the new set of tablets/metadata.
  if (s.ok()) {
    // If any of the ok_status_tables had an error in the previous iterations, we
    // need to clear up the error status to reflect that all the create tablets have now
    // succeded.
    for (TableInfo* table : ok_status_tables) {
      table->SetCreateTableErrorStatus(Status::OK());
    }

    s = sys_catalog_->Upsert(epoch, deferred.modified_tablets);
    if (!s.ok()) {
      s = s.CloneAndPrepend("An error occurred while persisting the updated tablet metadata");
    }
  }

  if (!s.ok()) {
    LOG_WITH_FUNC(WARNING) << "Aborting the current task due to error: " << s;
    // If there was an error, abort any mutations started by the current task.
    // NOTE: Lock order should be lock_ -> table -> tablet.
    // We currently have a bunch of tablets locked and need to unlock first to ensure this holds.

    std::sort(new_tablets.begin(), new_tablets.end(), [](const auto& lhs, const auto& rhs) {
      return lhs->table().get() < rhs->table().get();
    });
    {
      std::string current_table_name;
      TableInfoPtr current_table;
      for (auto& tablet_to_remove : new_tablets) {
        if (VERIFY_RESULT(tablet_to_remove->table()->RemoveTablet(tablet_to_remove->tablet_id()))) {
          if (VLOG_IS_ON(1)) {
            if (current_table != tablet_to_remove->table()) {
              current_table = tablet_to_remove->table();
              current_table_name = current_table->name();
            }
            LOG_WITH_FUNC(INFO)
                << "Removed tablet " << tablet_to_remove->tablet_id() << " from table "
                << current_table_name;
          }
        }
      }
    }

    unlocker.Abort();

    return s;
  }

  // Send DeleteTablet requests to tablet servers serving deleted tablets.
  // This is asynchronous / non-blocking.
  std::vector<TabletInfoPtr> deleted_tablets;
  for (const TabletInfoPtr& tablet : deferred.modified_tablets) {
    if (tablet->metadata().dirty().is_deleted()) {
      // Actual delete, because we delete tablet replica.
      // The table isn't getting deleted, so we don't need to exclude any transactions from
      // aborting. Hence, we pass TransactionId::Nil() here.
      DeleteTabletReplicas(tablet, tablet->metadata().dirty().pb.state_msg(), HideOnly::kFalse,
                           KeepData::kFalse,
                           TransactionId::Nil() /* exclude_aborting_transaction_id */, epoch);
      deleted_tablets.push_back(tablet);
    }
  }
  // Send the CreateTablet() requests to the servers. This is asynchronous / non-blocking.
  unlocker.Commit();

  // A replaced tablet is only dropped from the maps by the next background pass; its replicas
  // leave the load count now rather than then.
  for (const TabletInfoPtr& tablet : deleted_tablets) {
    tablet->StopCountingReplicaLoad();
  }

  {
    LockGuard lock(mutex_);
    auto tablet_map_checkout = tablet_map_.CheckOut();
    for (const auto& replacement : new_tablets) {
      (*tablet_map_checkout)[replacement->tablet_id()] = replacement;
    }
  }

  return SendCreateTabletRequests(deferred.needs_create_rpc, epoch);
}

Status CatalogManager::SelectProtegeForTablet(
    const TabletInfoPtr& tablet, consensus::RaftConfigPB* config, CMGlobalLoadState* global_state) {
  // Find the tserver with the lowest pending protege load.
  const std::string* ts_uuid = nullptr;
  uint32_t min_protege_load = std::numeric_limits<uint32_t>::max();
  for (const RaftPeerPB& peer : config->peers()) {
    const uint32_t protege_load =
        VERIFY_RESULT(global_state->GetGlobalProtegeLoad(peer.permanent_uuid()));
    if (protege_load < min_protege_load) {
      ts_uuid = &peer.permanent_uuid();
      min_protege_load = protege_load;
    }
  }

  if (ts_uuid == nullptr) {
    DCHECK_EQ(config->peers_size(), 0);
    DCHECK_EQ(min_protege_load, std::numeric_limits<uint32_t>::max());
    return STATUS(NotFound, "Unable to locate protege for tablet", tablet->tablet_id());
  }

  tablet->SetInitiaLeaderElectionProtege(*ts_uuid);

  ++global_state->per_ts_protege_load_[*ts_uuid];

  return Status::OK();
}

namespace {

// A tserver belongs to the placement that names its placement uuid; a placement without one is
// the live placement, whose tservers have an empty placement uuid.
bool TsInPlacement(const PlacementInfoPB& placement_info, const TSDescriptor& ts_desc) {
  // A placement that names a storage tier needs a tserver with a disk on it. With tiered storage
  // off the tier is not acted on: the tablespace refresh already drops it, and a placement that
  // still carries one (built by a client directly) is placed as untiered.
  if (FLAGS_enable_tiered_storage && !placement_info.storage_tier().empty() &&
      !ts_desc.HasStorageTier(placement_info.storage_tier())) {
    return false;
  }
  if (placement_info.has_placement_uuid()) {
    return ts_desc.placement_uuid() == placement_info.placement_uuid();
  }
  return ts_desc.placement_uuid().empty();
}

}  // namespace

Result<std::vector<CatalogManager::PlacementCandidates>> CatalogManager::BuildPlacementCandidates(
    const TableInfoPtr& table, const TSDescriptorVector& ts_descs) {
  ReplicationInfoPB replication_info;
  {
    auto table_guard = table->LockForRead();
    if (!table_guard->pb.IsInitialized()) {
      return STATUS_FORMAT(InvalidArgument,
          "TableInfo for table $0 is not initialized (aborted CreateTable attempt?)", table->id());
    }
    // Neither tablespace case is set only for a table an older master created; place it by the
    // cluster default, as a custom tablespace is not known yet. The load balancer moves it later.
    const auto tablespace_id =
        table_guard->pb.has_tablespace_id() ? table_guard->pb.tablespace_id() : TablespaceId();
    replication_info = VERIFY_RESULT(GetTableReplicationInfo(
        table_guard->pb.replication_info(), tablespace_id));
  }

  // Validate if we have enough tservers to put the replicas.
  ValidateReplicationInfoRequestPB req;
  *req.mutable_replication_info() = replication_info;
  ValidateReplicationInfoResponsePB resp;
  RETURN_NOT_OK(ValidateReplicationInfo(&req, &resp));

  std::vector<PlacementCandidates> candidates;
  candidates.push_back(VERIFY_RESULT(BuildPlacementCandidates(
      replication_info.live_replicas(), ts_descs, PeerMemberType::VOTER)));
  for (const auto& read_replicas : replication_info.read_replicas()) {
    candidates.push_back(VERIFY_RESULT(BuildPlacementCandidates(
        read_replicas, ts_descs, PeerMemberType::OBSERVER)));
  }
  return candidates;
}

Result<CatalogManager::PlacementCandidates> CatalogManager::BuildPlacementCandidates(
    const PlacementInfoPB& placement_info, const TSDescriptorVector& ts_descs,
    PeerMemberType member_type) {
  PlacementCandidates result;
  result.member_type = member_type;
  result.nreplicas = GetNumReplicasOrGlobalReplicationFactor(placement_info);
  result.num_allowed = 0;
  result.all_allowed.assign(ts_descs.size(), false);
  for (const auto& block : placement_info.placement_blocks()) {
    result.blocks.push_back(PlacementCandidates::Block{
        .min_num_replicas = static_cast<size_t>(block.min_num_replicas()),
        .max_num_replicas = static_cast<size_t>(
            GetEffectiveMaxNumReplicas(block, narrow_cast<int32_t>(result.nreplicas))),
        .num_allowed = 0,
        .allowed = std::vector<bool>(ts_descs.size(), false)});
  }

  for (size_t i = 0; i < ts_descs.size(); ++i) {
    const auto& ts = *ts_descs[i];
    if (!TsInPlacement(placement_info, ts)) {
      continue;
    }
    if (result.blocks.empty()) {
      result.all_allowed[i] = true;
      ++result.num_allowed;
      continue;
    }
    for (int b = 0; b < placement_info.placement_blocks_size(); ++b) {
      if (!ts.MatchesCloudInfo(placement_info.placement_blocks(b).cloud_info())) {
        continue;
      }
      result.blocks[b].allowed[i] = true;
      ++result.blocks[b].num_allowed;
      if (!result.all_allowed[i]) {
        result.all_allowed[i] = true;
        ++result.num_allowed;
      }
    }
  }
  return result;
}

Status CatalogManager::SelectReplicasForTablet(
    const TSDescriptorVector& ts_descs, const std::vector<PlacementCandidates>& candidates,
    const TabletInfoPtr& tablet, CMPerTableLoadState* per_table_state,
    CMGlobalLoadState* global_state) {
  ConsensusStatePB* cstate = tablet->mutable_metadata()->mutable_dirty()
          ->pb.mutable_committed_consensus_state();
  VLOG_WITH_FUNC(3) << "Committed consensus state: " << AsString(cstate);
  consensus::RaftConfigPB* config = cstate->mutable_config();

  for (const auto& placement : candidates) {
    RETURN_NOT_OK(SelectReplicasForPlacement(ts_descs, placement, config, per_table_state));
  }

  VLOG_WITH_FUNC(1)
      << "Initial tserver uuids for tablet " << tablet->tablet_id() << " [table_id="
      << tablet->table()->id() << "]: "
      << CollectionToString(config->peers(), [](const auto& p) { return p.permanent_uuid(); });

  // Select a protege for the initial leader election. The selected protege is stored in 'tablet'
  // but is not used until the master starts the initial leader election. The master will start the
  // initial leader after it receives a quorum of reports from bootstrapped replicas.
  RETURN_NOT_OK(SelectProtegeForTablet(tablet, config, global_state));

  VLOG(1) << "Initial tserver protege for tablet " << tablet->tablet_id() << ": "
          << tablet->InitiaLeaderElectionProtege();

  VLOG_WITH_FUNC(3) << "Committed consensus state has been updated to: " << AsString(cstate);

  return Status::OK();
}

Status CatalogManager::SelectReplicasForPlacement(
    const TSDescriptorVector& ts_descs, const PlacementCandidates& placement,
    consensus::RaftConfigPB* config, CMPerTableLoadState* per_table_state) {
  DCHECK_EQ(placement.all_allowed.size(), ts_descs.size());
  DCHECK_EQ(per_table_state->sorted_by_load().size(), ts_descs.size());
  // Keep track of servers we've already selected, so that we don't attempt to
  // put two replicas on the same host.
  std::vector<bool> already_selected(ts_descs.size(), false);
  if (placement.blocks.empty()) {
    // No placement blocks: spread the replicas across the whole placement.
    return SelectReplicas(
        ts_descs, placement.all_allowed, min(placement.nreplicas, placement.num_allowed), config,
        &already_selected, placement.member_type, per_table_state);
  }

  // Assign the minimum requested replicas in each placement block, then the leftover replicas
  // anywhere in the allowed blocks, up to each block's effective maximum.
  size_t min_replica_count_sum = 0;
  // Replicas each block can still take after its minimums before reaching its maximum.
  std::vector<size_t> remaining_block_capacity;
  for (const auto& block : placement.blocks) {
    // Cluster-level placements are validated not to overlap. Table-level ones may (duplicates or
    // prefixes); a tserver taken by an earlier block is then unavailable to a later one.
    size_t num_replicas = min(block.min_num_replicas, block.num_allowed);
    min_replica_count_sum += block.min_num_replicas;
    RETURN_NOT_OK(SelectReplicas(
        ts_descs, block.allowed, num_replicas, config, &already_selected, placement.member_type,
        per_table_state));
    remaining_block_capacity.push_back(block.max_num_replicas - num_replicas);
  }

  // Distribute the remaining replicas across the least loaded tservers left, skipping any
  // tserver whose placement block has already reached its effective maximum. The maximums are
  // hard caps: if they prevent placing every remaining replica, the tablet starts
  // under-replicated rather than violating a maximum.
  size_t replicas_left = placement.nreplicas - min_replica_count_sum;
  std::vector<size_t> chosen;
  for (size_t idx : per_table_state->sorted_by_load()) {
    if (chosen.size() == replicas_left) {
      break;
    }
    if (already_selected[idx]) {
      continue;
    }
    // The first block allowing the tserver is charged; blocks overlap only in table-level
    // placements, see above.
    size_t b = 0;
    while (b < placement.blocks.size() && !placement.blocks[b].allowed[idx]) {
      ++b;
    }
    if (b == placement.blocks.size() || remaining_block_capacity[b] == 0) {
      continue;
    }
    --remaining_block_capacity[b];
    chosen.push_back(idx);
  }
  // AddReplicaToConfig reorders sorted_by_load(), so add only after the walk.
  for (size_t idx : chosen) {
    AddReplicaToConfig(
        ts_descs, idx, config, &already_selected, placement.member_type, per_table_state);
  }
  return Status::OK();
}

void CatalogManager::GetTsDescsFromPlacementInfo(const PlacementInfoPB& placement_info,
                                                 const TSDescriptorVector& all_ts_descs,
                                                 TSDescriptorVector* ts_descs) {
  ts_descs->clear();
  for (const auto& ts_desc : all_ts_descs) {
    if (TsInPlacement(placement_info, *ts_desc)) {
      ts_descs->push_back(ts_desc);
    }
  }
}

Result<vector<shared_ptr<TSDescriptor>>> CatalogManager::FindTServersForPlacementInfo(
    const PlacementInfoPB& placement_info,
    const TSDescriptorVector& ts_descs) const {

  vector<shared_ptr<TSDescriptor>> all_allowed_ts;
  for (const auto& ts : ts_descs) {
    for (const auto& pb : placement_info.placement_blocks()) {
      if (ts->MatchesCloudInfo(pb.cloud_info())) {
        all_allowed_ts.push_back(ts);
        break;
      }
    }
  }

  return all_allowed_ts;
}

Result<vector<shared_ptr<TSDescriptor>>> CatalogManager::FindTServersForPlacementBlock(
    const PlacementBlockPB& placement_block,
    const TSDescriptorVector& ts_descs) {

  vector<shared_ptr<TSDescriptor>> allowed_ts;
  const auto& cloud_info = placement_block.cloud_info();
  for (const auto& ts : ts_descs) {
    if (ts->MatchesCloudInfo(cloud_info)) {
      allowed_ts.push_back(ts);
    }
  }

  return allowed_ts;
}

Status CatalogManager::SendCreateTabletRequests(
    const std::vector<TabletInfoPtr>& tablets,
    const LeaderEpoch& epoch) {
  auto schedules_to_tablets_map = VERIFY_RESULT(
      master_->snapshot_coordinator().MakeSnapshotSchedulesToObjectIdsMap(
          SysRowEntryType::TABLET));
  for (const TabletInfoPtr& tablet : tablets) {
    tablet->set_last_update_time(MonoTime::Now());
    std::vector<SnapshotScheduleId> schedules;
    for (const auto& pair : schedules_to_tablets_map) {
      if (std::binary_search(pair.second.begin(), pair.second.end(), tablet->id())) {
        schedules.push_back(pair.first);
      }
    }

    bool can_set_cdc_sdk_retention_barriers = false;
    auto namespace_id = tablet->table()->namespace_id();
    {
      SharedLock lock(mutex_);
      for (const auto& entry : cdc_stream_map_) {
        const auto stream = entry.second;
        // Set the CDCSDK retention barriers on the tablets at the time of creation only if atleast
        // one stream with replication slot consumption on the namespace takes the table.
        if (PREDICT_FALSE(FLAGS_TEST_cdc_add_dynamic_index_to_state_table) ||
            (stream->IsCDCSDKStream() && stream->namespace_id() == namespace_id &&
             IsCdcLogicalReplicationStream(*stream) &&
             IsTableEligibleForCDCSDKStream(
                 tablet->table(), tablet->table()->LockForRead(), /*check_schema=*/true,
                 stream->IsTablesWithoutPrimaryKeyAllowed(),
                 stream->DetectPublicationChangesImplicitly()) &&
             CDCSDKStreamTakesNewTable(*stream, *tablet->table()))) {
          can_set_cdc_sdk_retention_barriers = true;
          break;
        }
      }
    }

    auto tablet_lock = tablet->LockForRead();
    for (const auto& peer : tablet_lock->pb.committed_consensus_state().config().peers()) {
      CDCSDKSetRetentionBarriers cdc_sdk_set_retention_barriers(
          can_set_cdc_sdk_retention_barriers && FLAGS_ysql_yb_enable_replication_slot_consumption);
      auto task = std::make_shared<AsyncCreateReplica>(
          master_, AsyncTaskPool(), peer.permanent_uuid(), tablet, tablet_lock, schedules, epoch,
          cdc_sdk_set_retention_barriers);
      tablet->table()->AddTask(task);
      WARN_NOT_OK(ScheduleTask(task), "Failed to send new tablet request");
    }
  }
  return Status::OK();
}

// If a majority of the voters have reported a running replica, pick proposed leader and start
// election. For an initial election the proposed leader need not have reported yet.
void CatalogManager::StartElectionIfReady(
    const consensus::ConsensusStatePB& cstate, const LeaderEpoch& epoch,
    const TabletInfoPtr& tablet) {
  auto replicas = tablet->GetReplicaLocations();
  bool initial_election = cstate.current_term() == kMinimumTerm;
  int num_voters = 0;
  for (const auto& peer : cstate.config().peers()) {
    if (peer.member_type() == PeerMemberType::VOTER) {
      ++num_voters;
    }
  }
  int majority_size = num_voters / 2 + 1;
  int running_voters = 0;
  for (const auto& replica : *replicas) {
    if (replica.second.member_type == PeerMemberType::VOTER &&
        replica.second.state == RaftGroupStatePB::RUNNING) {
      ++running_voters;
    }
  }

  VLOG_WITH_PREFIX(4)
      << __func__ << ": T " << tablet->tablet_id() << ": " << AsString(*replicas) << ", voters: "
      << running_voters << "/" << majority_size;

  if (running_voters < majority_size) {
    VLOG_WITH_PREFIX(4) << __func__ << ": Not enough voters";
    return;
  }

  BlacklistSet leader_blacklist;
  {
    auto l = ClusterConfig()->LockForRead();
    leader_blacklist = ToBlacklistSet(GetBlacklist(l->pb, /* blacklist_leader */ true));
  }

  // The preferred zones are the table's own, as for the load balancer: a tablespace's
  // leader_preference replaces the cluster's preferred zones, and a transaction status table has
  // no preferred zones unless transaction_tables_use_preferred_zones is set.
  const auto& table = tablet->table();
  std::vector<AffinitizedZonesSet> affinitized_zones;
  if (table->GetTableType() != TRANSACTION_STATUS_TABLE_TYPE ||
      FLAGS_transaction_tables_use_preferred_zones) {
    CatalogManagerUtil::GetAllAffinitizedZones(
        GetTableReplicationInfoWithDefault(table), &affinitized_zones);
  }

  // Get the leader priority of every voter of the Raft config that can get the hint. A lower value
  // is a higher priority.
  // - Initial election (a tablet of a new table): every voter that can be a leader, whether or not
  //   its replica has reported yet.
  // - Non-initial election (mostly a split child tablet): only the voters whose replica is RUNNING.
  //   The tablet has no leader yet, so a running voter of a lower priority gets the hint now
  //   instead of waiting for a higher priority one. The load balancer can move the leader
  //   afterwards.
  TSDescriptorVector ts_descs = GetAllLiveNotBlacklistedTServers();
  std::unordered_map<TabletServerId, size_t> voter_priorities;
  size_t best_priority = std::numeric_limits<size_t>::max();
  for (const auto& peer : cstate.config().peers()) {
    if (peer.member_type() != PeerMemberType::VOTER) {
      continue;
    }
    if (!initial_election) {
      // Start hinted election only on running replicas if it's not initial election (create table).
      auto it = replicas->find(peer.permanent_uuid());
      if (it == replicas->end() || it->second.member_type != PeerMemberType::VOTER ||
          it->second.state != RaftGroupStatePB::RUNNING) {
        continue;
      }
    }
    for (const auto& ts_desc : ts_descs) {
      if (ts_desc->permanent_uuid() == peer.permanent_uuid()) {
        if (!ts_desc->IsBlacklisted(leader_blacklist)) {
          const size_t priority =
              CatalogManagerUtil::GetLeaderAffinityPriority(*ts_desc, affinitized_zones);
          voter_priorities.emplace(peer.permanent_uuid(), priority);
          best_priority = std::min(best_priority, priority);
        }
        break;
      }
    }
  }

  // Candidates are the voters of the best priority. When no voter is in a preferred zone, all
  // voters tie and any of them is a candidate.
  std::vector<std::string> possible_leaders;
  for (const auto& [ts_uuid, priority] : voter_priorities) {
    if (priority == best_priority) {
      possible_leaders.push_back(ts_uuid);
    }
  }

  if (FLAGS_TEST_create_table_leader_hint_min_lexicographic) {
    std::string min_lexicographic;
    for (const auto& peer : cstate.config().peers()) {
      if (peer.member_type() == PeerMemberType::VOTER) {
        if (min_lexicographic.empty() || peer.permanent_uuid() < min_lexicographic) {
          min_lexicographic = peer.permanent_uuid();
        }
      }
    }
    if (min_lexicographic.empty() || !replicas->count(min_lexicographic)) {
      LOG_WITH_PREFIX(INFO)
          << __func__ << ": Min lexicographic is not yet ready: " << min_lexicographic;
      return;
    }
    possible_leaders = { min_lexicographic };
  }

  if (possible_leaders.empty()) {
    VLOG_WITH_PREFIX(4) << __func__ << ": Cannot pick candidate";
    return;
  }

  TEST_PAUSE_IF_FLAG(TEST_pause_before_send_hinted_election);

  if (!tablet->InitiateElection()) {
    VLOG_WITH_PREFIX(4) << __func__ << ": Already initiated";
    return;
  }

  // The table creation path may store a protege hint in the tablet info.
  std::string protege = tablet->InitiaLeaderElectionProtege();

  // The 'protege' may not exist in 'possible_leaders'. In this scenario, select a random protege
  // from the list of possible leaders. This can happen when:
  //   1) The 'protege' is unconfigured (e.g. unset/empty).
  //   2) The 'protege' corresponds to a tserver that is no longer serving a replica.
  //   3) The 'protege' corresponds to a tserver that is leader blacklisted, or that is in a less
  //      preferred zone than another voter of the tablet.
  if (std::count(possible_leaders.begin(), possible_leaders.end(), protege) == 0) {
    protege = RandomElement(possible_leaders);
  }

  LOG_WITH_PREFIX(INFO)
      << "Starting election at " << tablet->tablet_id() << " in favor of " << protege;

  auto task = std::make_shared<AsyncStartElection>(
      master_, AsyncTaskPool(), protege, tablet, initial_election, epoch);
  tablet->table()->AddTask(task);
  WARN_NOT_OK(task->Run(), "Failed to send new tablet start election request");
}

std::optional<size_t> CatalogManager::SelectReplica(
    const std::vector<bool>& allowed, const std::vector<bool>& excluded,
    const CMPerTableLoadState& per_table_state) {
  for (size_t idx : per_table_state.sorted_by_load()) {
    if (allowed[idx] && !excluded[idx]) {
      return idx;
    }
  }
  return std::nullopt;
}

Status CatalogManager::SelectReplicas(
    const TSDescriptorVector& ts_descs, const std::vector<bool>& allowed, size_t nreplicas,
    consensus::RaftConfigPB* config, std::vector<bool>* already_selected,
    PeerMemberType member_type, CMPerTableLoadState* per_table_state) {
  for (size_t i = 0; i < nreplicas; ++i) {
    auto idx = SelectReplica(allowed, *already_selected, *per_table_state);
    SCHECK_FORMAT(idx, IllegalState, "Not enough tablet servers to place $0 replicas", nreplicas);
    AddReplicaToConfig(ts_descs, *idx, config, already_selected, member_type, per_table_state);
  }
  return Status::OK();
}

void CatalogManager::AddReplicaToConfig(
    const TSDescriptorVector& ts_descs, size_t idx, consensus::RaftConfigPB* config,
    std::vector<bool>* already_selected, PeerMemberType member_type,
    CMPerTableLoadState* per_table_state) {
  DCHECK(!(*already_selected)[idx]);
  (*already_selected)[idx] = true;
  // Update the load state at global and table level.
  per_table_state->AddReplica(idx);

  const auto& ts = ts_descs[idx];
  // Increment the number of pending replicas so that we take this selection into
  // account when assigning replicas for other tablets of the same table. This
  // value decays back to 0 over time.
  ts->IncrementRecentReplicaCreations();

  auto reg = ts->GetRegistration();

  RaftPeerPB *peer = config->add_peers();
  peer->set_permanent_uuid(ts->permanent_uuid());

  // TODO: This is temporary, we will use only UUIDs.
  TakeRegistration(&reg, peer);
  peer->set_member_type(member_type);
}

Status CatalogManager::ConsensusStateToTabletLocations(const consensus::ConsensusStatePB& cstate,
                                                       TabletLocationsPB* locs_pb) {
  for (const consensus::RaftPeerPB& peer : cstate.config().peers()) {
    TabletLocationsPB_ReplicaPB* replica_pb = locs_pb->add_replicas();
    if (!peer.has_permanent_uuid()) {
      return STATUS_FORMAT(IllegalState, "Missing UUID $0", peer.ShortDebugString());
    }
    replica_pb->set_role(GetConsensusRole(peer.permanent_uuid(), cstate));
    if (peer.has_member_type()) {
      replica_pb->set_member_type(peer.member_type());
    } else {
      replica_pb->set_member_type(PeerMemberType::UNKNOWN_MEMBER_TYPE);
    }
    TSInfoPB* tsinfo_pb = replica_pb->mutable_ts_info();
    tsinfo_pb->set_permanent_uuid(peer.permanent_uuid());
    CopyRegistration(peer, tsinfo_pb);
  }
  locs_pb->set_raft_config_opid_index(cstate.config().committed_op_index());
  return Status::OK();
}

Status CatalogManager::BuildLocationsForSystemTablet(
    const TabletInfoPtr& tablet,
    TabletLocationsPB* locs_pb,
    PartitionsOnly partitions_only) {
  DCHECK(system_tablets_.find(tablet->id()) != system_tablets_.end())
      << Format("Non-system tablet $0 passed to BuildLocationsForSystemTablet", tablet->id());
  auto l_tablet = tablet->LockForRead();
  InitializeTabletLocationsPB(tablet->tablet_id(), l_tablet->pb, locs_pb);
  locs_pb->set_stale(false);
  if (partitions_only) {
    return Status::OK();
  }
  // TODO(zdrudi): support new table_ids schema for system tablets.
  *locs_pb->mutable_table_ids() = l_tablet->pb.table_ids();
  // For system tables, the set of replicas is always the set of masters.
  consensus::ConsensusStatePB master_consensus;
  RETURN_NOT_OK(GetCurrentConfig(&master_consensus));
  RETURN_NOT_OK(ConsensusStateToTabletLocations(master_consensus, locs_pb));
  return Status::OK();
}

Status CatalogManager::MaybeCreateLocalTransactionTable(
    const CreateTableRequestPB& request, rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  // If this is a transactional table and there is a associated tablespace, try to create a
  // local transaction status table for the tablespace if there is a placement attached to it
  // (and if it does not exist already).
  const bool is_transactional = request.schema().table_properties().is_transactional();
  if (FLAGS_auto_create_local_transaction_tables) {
    if (is_transactional && request.has_tablespace_id()) {
      const auto& tablespace_id = request.tablespace_id();
      auto tablespace_pb = VERIFY_RESULT(GetTablespaceReplicationInfoWithRetry(tablespace_id));
      if (tablespace_pb) {
        RETURN_NOT_OK(CreateLocalTransactionStatusTableIfNeeded(rpc, tablespace_id, epoch));
      } else {
        VLOG(1) << "Not attempting to create a local transaction status table: "
                << "tablespace " << YB_EXPR_TO_STREAM(tablespace_id) << " has no placement";
      }
    } else {
      VLOG(1) << "Not attempting to create a local transaction status table:\n"
              << YB_EXPR_TO_STREAM_ONE_PER_LINE(
                  kTwoSpaceIndent, is_transactional, request.has_tablespace_id());
    }
  }
  return Status::OK();
}

Result<int> CatalogManager::CalculateNumTabletsForTableCreation(
    const CreateTableRequestPB& request, const Schema& schema,
    const PlacementInfoPB& placement_info) {
  // Stateful service should only have one tablet.
  if (PREDICT_FALSE(FLAGS_TEST_system_table_num_tablets >= 0 &&
                    request.namespace_().name() == kSystemNamespaceName &&
                    request.name() !=
                        GetStatefulServiceTableName(StatefulServiceKind::PG_AUTO_ANALYZE))) {
    return FLAGS_TEST_system_table_num_tablets;
  }
  // Calculate number of tablets to be used. Priorities:
  //   1. Use Internally specified value from 'CreateTableRequestPB::num_tablets'.
  //   2. Use User specified value from
  //      'CreateTableRequestPB::SchemaPB::TablePropertiesPB::num_tablets'.
  //      Note, that the number will be saved in schema stored in the master persistent
  //      SysCatalog irrespective of which way we choose the number of tablets to create.
  //      If nothing is specified in this field, nothing will be stored in the table
  //      TablePropertiesPB for number of tablets
  //   3. Calculate own value.
  int num_tablets = 0;
  if (request.has_num_tablets()) {
    num_tablets = request.num_tablets();  // Internal request.
  }

  if (num_tablets <= 0 && schema.table_properties().HasNumTablets()) {
    num_tablets = schema.table_properties().num_tablets();  // User request.
  }

  if (num_tablets <= 0) {
    // Use default as client could have gotten the value before any tserver had heartbeated
    // to (a new) master leader.
    // TODO: should we check num_live_tservers is greater than 0 and return IllegalState if not?
    const auto num_live_tservers = GetNumLiveTServersForPlacement(placement_info.placement_uuid());
    num_tablets = GetInitialNumTabletsPerTable(request.table_type(), num_live_tservers);
    LOG(INFO) << "Setting default tablets to " << num_tablets << " with " << num_live_tservers
              << " primary servers";
  }

  if (IsXClusterDDLReplicationTable(request)) {
    // xCluster DDL queue tables need to be single tablet tables - This ensures that we have a
    // singular stream of DDLs which simplifies ordering guarantees.
    num_tablets = 1;
  }
  return num_tablets;
}

Result<std::pair<PartitionSchema, std::vector<Partition>>> CatalogManager::CreatePartitions(
    const Schema& schema,
    int num_tablets,
    bool colocated,
    CreateTableRequestPB* request,
    CreateTableResponsePB* resp) {
  PartitionSchema partition_schema;
  vector<Partition> partitions;
  if (colocated) {
    RETURN_NOT_OK(partition_schema.CreatePartitions(1, &partitions));
    request->clear_partition_schema();
    num_tablets = 1;
  } else {
    RETURN_NOT_OK(PartitionSchema::FromPB(request->partition_schema(), schema, &partition_schema));
    if (request->partitions_size() > 0) {
      if (request->partitions_size() != num_tablets) {
        Status s = STATUS(InvalidArgument, "Partitions are not defined for all tablets");
        return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
      }
      string last;
      for (const auto& p : request->partitions()) {
        Partition np;
        Partition::FromPB(p, &np);
        if (np.partition_key_start() != last) {
          Status s =
              STATUS(InvalidArgument, "Partitions does not cover the full partition keyspace");
          return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_SCHEMA, s);
        }
        last = np.partition_key_end();
        partitions.push_back(std::move(np));
      }
    } else {
      // Supplied number of partitions is merely a suggestion, actual number of
      // created partitions might differ.
      RETURN_NOT_OK(partition_schema.CreatePartitions(num_tablets, &partitions));
    }
    // The vector 'partitions' contains real setup partitions, so the variable
    // should be updated.
    num_tablets = narrow_cast<int>(partitions.size());
  }
  LOG(INFO) << "Set number of tablets: " << num_tablets;
  request->set_num_tablets(num_tablets);
  return std::pair{partition_schema, partitions};
}

Status CatalogManager::BuildLocationsForTablet(
    const TabletInfoPtr& tablet,
    TabletLocationsPB* locs_pb,
    IncludeHidden include_hidden_tablets,
    PartitionsOnly partitions_only) {

  if (system_tablets_.find(tablet->id()) != system_tablets_.end()) {
    return BuildLocationsForSystemTablet(tablet, locs_pb, partitions_only);
  }
  std::shared_ptr<const TabletReplicaMap> locs;
  consensus::ConsensusStatePB cstate;
  {
    auto l_tablet = tablet->LockForRead();

    // Hidden tablet locations are needed to support xCluster, CDC, CLONE, SELECT AS-OF.
    if (l_tablet->is_hidden() && !include_hidden_tablets) {
      std::vector<TabletId> split_tablet_ids(
          l_tablet->pb.split_tablet_ids().begin(), l_tablet->pb.split_tablet_ids().end());
      return STATUS(
          NotFound, Format("Tablet $0 hidden", tablet->id()),
          SplitChildTabletIdsData(split_tablet_ids));
    }

    if (PREDICT_FALSE(l_tablet->is_deleted())) {
      std::vector<TabletId> split_tablet_ids(
          l_tablet->pb.split_tablet_ids().begin(), l_tablet->pb.split_tablet_ids().end());
      return STATUS(
          Deleted, "Tablet deleted", l_tablet->pb.state_msg(),
          SplitChildTabletIdsData(split_tablet_ids));
    }
    if (PREDICT_FALSE(!l_tablet->is_running())) {
      return STATUS_FORMAT(
          ServiceUnavailable, "Tablet $0 not running ($1/$2)",
          tablet->id(), SysTabletsEntryPB_State_Name(l_tablet->pb.state()),
          l_tablet->pb.state_msg());
    }
    InitializeTabletLocationsPB(tablet->tablet_id(), l_tablet->pb, locs_pb);
    locs = tablet->GetReplicaLocations();
    locs_pb->set_stale(locs->empty());
    locs_pb->set_raft_config_opid_index(
        l_tablet->pb.committed_consensus_state().config().committed_op_index());
    if (partitions_only) {
      return Status::OK();
    }
    if (l_tablet->pb.hosted_tables_mapped_by_parent_id()) {
      for (auto& table_id : tablet->GetTableIds()) {
        locs_pb->add_table_ids(std::move(table_id));
      }
    } else {
      *locs_pb->mutable_table_ids() = l_tablet->pb.table_ids();
    }
    if (locs->empty() && l_tablet->pb.has_committed_consensus_state()) {
      cstate = l_tablet->pb.committed_consensus_state();
    }
    locs_pb->mutable_split_tablet_ids()->Reserve(l_tablet->pb.split_tablet_ids().size());
    for (const auto& split_tablet_id : l_tablet->pb.split_tablet_ids()) {
      *locs_pb->add_split_tablet_ids() = split_tablet_id;
    }
  }

  // If the locations are cached.
  if (!locs->empty()) {
    if (cstate.IsInitialized() &&
        locs->size() != implicit_cast<size_t>(cstate.config().peers_size())) {
      LOG(WARNING) << "Cached tablet replicas " << locs->size() << " does not match consensus "
                   << cstate.config().peers_size();
    }

    locs_pb->mutable_replicas()->Reserve(narrow_cast<int32_t>(locs->size()));
    for (const auto& [ts_uuid, tablet_replica] : *locs) {
      TabletLocationsPB_ReplicaPB* replica_pb = locs_pb->add_replicas();
      replica_pb->set_role(tablet_replica.role);
      replica_pb->set_member_type(tablet_replica.member_type);
      replica_pb->set_state(tablet_replica.state);
      if (!tablet_replica.current_storage_tier.empty()) {
        replica_pb->set_current_storage_tier(tablet_replica.current_storage_tier);
      }
      if (!tablet_replica.target_storage_tier.empty()) {
        replica_pb->set_target_storage_tier(tablet_replica.target_storage_tier);
        replica_pb->set_tier_migration_state(tablet_replica.tier_migration_state);
      }
      TSInfoPB* out_ts_info = replica_pb->mutable_ts_info();
      out_ts_info->set_permanent_uuid(ts_uuid);
      auto strong_ts_desc_ptr = tablet_replica.ts_desc.lock();
      if (strong_ts_desc_ptr) {
        CopyRegistration(strong_ts_desc_ptr->GetRegistration(), out_ts_info);
        out_ts_info->set_placement_uuid(strong_ts_desc_ptr->placement_uuid());
      }
    }
  } else if (cstate.IsInitialized()) {
    // If the locations were not cached.
    // TODO: Why would this ever happen? See KUDU-759.
    RETURN_NOT_OK(ConsensusStateToTabletLocations(cstate, locs_pb));
  }
  return Status::OK();
}

Result<shared_ptr<tablet::AbstractTablet>> CatalogManager::GetSystemTablet(TabletIdView id) {
  const auto iter = system_tablets_.find(id);
  if (iter == system_tablets_.end()) {
    return STATUS_FORMAT(InvalidArgument, "$0 is not a valid system tablet id", id);
  }
  return iter->second;
}

Status CatalogManager::GetTabletLocations(
    TabletIdView tablet_id, TabletLocationsPB* locs_pb, IncludeHidden include_hidden) {
  auto tablet_info = VERIFY_RESULT(GetTabletInfo(tablet_id));
  Status s = GetTabletLocations(tablet_info, locs_pb, include_hidden);
  auto num_replicas = GetNumTabletReplicas(tablet_info);
  if (num_replicas.ok() && *num_replicas > 0 &&
      implicit_cast<size_t>(locs_pb->replicas().size()) != *num_replicas) {
    YB_LOG_EVERY_N_SECS(WARNING, 1)
        << "Expected replicas " << num_replicas << " but found "
        << locs_pb->replicas().size() << " for tablet " << tablet_info->id() << ": "
        << locs_pb->ShortDebugString();
  }
  return s;
}

Status CatalogManager::GetTabletLocations(
    const TabletInfoPtr& tablet_info,
    TabletLocationsPB* locs_pb,
    IncludeHidden include_hidden_tablets) {
  DCHECK_EQ(locs_pb->replicas().size(), 0);
  locs_pb->mutable_replicas()->Clear();
  return BuildLocationsForTablet(tablet_info, locs_pb, include_hidden_tablets);
}

Status CatalogManager::GetTableLocations(
    const GetTableLocationsRequestPB* req,
    GetTableLocationsResponsePB* resp) {
  VLOG(4) << "GetTableLocations: " << req->ShortDebugString();

  // If start-key is > end-key report an error instead of swap the two
  // since probably there is something wrong app-side.
  if (req->has_partition_key_start() && req->has_partition_key_end()
      && req->partition_key_start() > req->partition_key_end()) {
    return STATUS(InvalidArgument, "start partition key is greater than the end partition key");
  }

  if (req->max_returned_locations() <= 0) {
    return STATUS(InvalidArgument, "max_returned_locations must be greater than 0");
  }

  scoped_refptr<TableInfo> table = VERIFY_RESULT(FindTable(req->table()));

  if (table->IsCreateInProgress()) {
    resp->set_creating(true);
  }

  // Don't return TabletLocations for deleted tables as they may not exist.
  // However, do return the TabletLocations for hidden tables as those are
  // needed for supporting SELECT AS-OF, DB-Clone, XCluster, PITR.
  {
    auto table_lock = table->LockForRead();
    if (table_lock->started_deleting()) {
        return STATUS_EC_FORMAT(
            NotFound, MasterError(MasterErrorPB::OBJECT_NOT_FOUND),
            "The object '$0.$1' does not exist", table_lock->namespace_id(), table_lock->name());
    }
    resp->set_table_type(table_lock->pb.table_type());
    resp->set_partition_list_version(table_lock->pb.partition_list_version());
  }

  std::vector<TabletInfoPtr> tablets = VERIFY_RESULT(table->GetTabletsInRange(req));
  PartitionsOnly partitions_only(req->partitions_only());
  bool require_tablets_running = req->require_tablets_running();

  int expected_live_replicas = 0;
  int expected_read_replicas = 0;
  RETURN_NOT_OK(
      GetExpectedNumberOfReplicasForTable(table, &expected_live_replicas, &expected_read_replicas));

  resp->mutable_tablet_locations()->Reserve(narrow_cast<int32_t>(tablets.size()));
  for (const TabletInfoPtr& tablet : tablets) {
    TabletLocationsPB* locs_pb = resp->add_tablet_locations();
    locs_pb->set_expected_live_replicas(expected_live_replicas);
    locs_pb->set_expected_read_replicas(expected_read_replicas);
    auto status = BuildLocationsForTablet(
        tablet, locs_pb, IncludeHidden::kTrue, partitions_only);
    if (!status.ok()) {
      // Not running.
      if (require_tablets_running) {
        resp->mutable_tablet_locations()->Clear();
        return SetupError(resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND, status);
      }
      resp->mutable_tablet_locations()->RemoveLast();
    }
  }

  return Status::OK();
}

Status CatalogManager::GetCurrentConfig(consensus::ConsensusStatePB* cpb) const {
  auto tablet_peer = sys_catalog_->tablet_peer();
  SCHECK(tablet_peer, IllegalState, "Node $0 peer not initialized.", master_->fs_manager()->uuid());
  auto consensus = VERIFY_RESULT(tablet_peer->GetConsensus());

  *cpb = consensus->ConsensusState(CONSENSUS_CONFIG_COMMITTED);

  return Status::OK();
}

Status CatalogManager::DumpState(std::ostream* out, bool on_disk_dump) const {
  NamespaceInfoMap namespace_ids_copy;
  TableInfoByNameMap names_copy;
  std::vector<TableInfoPtr> tables;
  TabletInfoMap tablets_copy;

  // Copy the internal state so that, if the output stream blocks,
  // we don't end up holding the lock for a long time.
  {
    SharedLock lock(mutex_);
    namespace_ids_copy = namespace_ids_map_;
    auto tables_range = tables_->GetAllTables();
    tables.assign(tables_range.begin(), tables_range.end());
    names_copy = table_names_map_;
    tablets_copy = *tablet_map_;
  }

  *out << "Dumping current state of master.\nNamespaces:\n";
  for (const NamespaceInfoMap::value_type& e : namespace_ids_copy) {
    NamespaceInfo* t = e.second.get();
    auto l = t->LockForRead();
    const NamespaceName& name = l->name();

    *out << t->id() << ":\n";
    *out << "  name: \"" << strings::CHexEscape(name) << "\"\n";
    *out << "  metadata: " << l->pb.ShortDebugString() << "\n";
  }

  *out << "Tables:\n";
  for (const auto& e : tables) {
    TableInfo* t = e.get();
    TabletInfos table_tablets;
    {
      auto l = t->LockForRead();
      const TableName& name = l->name();
      const NamespaceId& namespace_id = l->namespace_id();
      // Find namespace by its ID.
      scoped_refptr<NamespaceInfo> ns = FindPtrOrNull(namespace_ids_copy, namespace_id);

      *out << t->id() << ":\n";
      *out << "  namespace id: \"" << strings::CHexEscape(namespace_id) << "\"\n";

      if (ns != nullptr) {
        *out << "  namespace name: \"" << strings::CHexEscape(ns->name()) << "\"\n";
      }

      *out << "  name: \"" << strings::CHexEscape(name) << "\"\n";
      // Erase from the map, so later we can check that we don't have
      // any orphaned tables in the by-name map that aren't in the
      // by-id map.
      if (names_copy.erase({namespace_id, name}) != 1) {
        *out << "  [not present in by-name map]\n";
      }
      *out << "  metadata: " << l->pb.ShortDebugString() << "\n";

      *out << "  tablets:\n";
      table_tablets = VERIFY_RESULT(t->GetTablets());
    }
    for (const TabletInfoPtr& tablet : table_tablets) {
      auto l_tablet = tablet->LockForRead();
      *out << "    " << tablet->tablet_id() << ": "
           << l_tablet->pb.ShortDebugString() << "\n";

      if (tablets_copy.erase(tablet->tablet_id()) != 1) {
        *out << "  [ERROR: not present in CM tablet map!]\n";
      }
    }
  }

  if (!tablets_copy.empty()) {
    *out << "Orphaned tablets (not referenced by any table):\n";
    for (const TabletInfoMap::value_type& entry : tablets_copy) {
      const TabletInfoPtr& tablet = entry.second;
      auto l_tablet = tablet->LockForRead();
      *out << "    " << tablet->tablet_id() << ": "
           << l_tablet->pb.ShortDebugString() << "\n";
    }
  }

  if (!names_copy.empty()) {
    *out << "Orphaned tables (in by-name map, but not id map):\n";
    for (const TableInfoByNameMap::value_type& e : names_copy) {
      *out << e.second->id() << ":\n";
      *out << "  namespace id: \"" << strings::CHexEscape(e.first.first) << "\"\n";
      *out << "  name: \"" << CHexEscape(e.first.second) << "\"\n";
    }
  }

  master_->DumpMasterOptionsInfo(out);

  if (on_disk_dump) {
    consensus::ConsensusStatePB cur_consensus_state;
    // TODO: proper error handling below.
    CHECK_OK(GetCurrentConfig(&cur_consensus_state));
    *out << "Current raft config: " << cur_consensus_state.ShortDebugString() << "\n";

    auto cluster_config = ClusterConfig();
    if (cluster_config) {
      auto l = cluster_config->LockForRead();
      *out << "Cluster config: " << l->pb.ShortDebugString() << "\n";
    }
  }

  xcluster_manager_->DumpState(out, on_disk_dump);
  return Status::OK();
}

Status CatalogManager::PeerStateDump(const vector<RaftPeerPB>& peers,
                                     const DumpMasterStateRequestPB* req,
                                     DumpMasterStateResponsePB* resp) {
  std::unique_ptr<MasterClusterProxy> peer_proxy;
  Endpoint sockaddr;
  MonoTime timeout = MonoTime::Now();
  DumpMasterStateRequestPB peer_req;
  rpc::RpcController rpc;

  timeout.AddDelta(MonoDelta::FromMilliseconds(FLAGS_master_ts_rpc_timeout_ms));
  rpc.set_deadline(timeout);
  peer_req.set_on_disk(req->on_disk());
  peer_req.set_return_dump_as_string(req->return_dump_as_string());
  string dump;

  for (const RaftPeerPB& peer : peers) {
    HostPort hostport = HostPortFromPB(DesiredHostPort(peer, master_->MakeCloudInfoPB()));
    peer_proxy = std::make_unique<MasterClusterProxy>(&master_->proxy_cache(), hostport);

    DumpMasterStateResponsePB peer_resp;
    rpc.Reset();

    RETURN_NOT_OK(peer_proxy->DumpState(peer_req, &peer_resp, &rpc));

    if (peer_resp.has_error()) {
      LOG(WARNING) << "Hit err " << peer_resp.ShortDebugString() << " during peer "
        << peer.ShortDebugString() << " state dump.";
      return StatusFromPB(peer_resp.error().status());
    } else if (req->return_dump_as_string()) {
      dump += peer_resp.dump();
    }
  }

  if (req->return_dump_as_string()) {
    resp->set_dump(resp->dump() + dump);
  }
  return Status::OK();
}

void CatalogManager::ReportMetrics() {
  // Report metrics on cluster balancer state.
  load_balance_policy_->ReportMetrics();

  // Report metrics on how many tservers are alive.
  auto num_live_servers = master_->ts_manager()->NumLiveDescriptors();
  metric_num_tablet_servers_live_->set_value(narrow_cast<uint32_t>(num_live_servers));
  auto num_servers = master_->ts_manager()->NumDescriptors();
  metric_num_tablet_servers_dead_->set_value(
      narrow_cast<uint32_t>(num_servers - num_live_servers));

  // Report the max master follower heartbeat delay.
  auto consensus_result = tablet_peer()->GetConsensus();
  if (consensus_result) {
    MonoTime earliest_time = MonoTime::kUninitialized;
    for (const auto& last_communication_time :
         (*consensus_result)->GetFollowerCommunicationTimes()) {
      earliest_time.MakeAtMost(last_communication_time.last_successful_communication);
    }
    int64_t time_in_ms =
        earliest_time ? MonoTime::Now().GetDeltaSince(earliest_time).ToMilliseconds() : 0;
    if (time_in_ms < 0) {
      time_in_ms = 0;
    }
    metric_max_follower_heartbeat_delay_->set_value(static_cast<uint64_t>(time_in_ms));
  }
}

void CatalogManager::ResetMetrics() {
  metric_num_tablet_servers_live_->set_value(0);
  metric_num_tablet_servers_dead_->set_value(0);
}

// Returns { peer_uuid -> ms since the sys catalog Raft leader last had a successful
// exchange with that follower }. Only the leader tracks its followers, so this returns
// an empty map on any other role. The local peer is never included, so the leader has
// no entry for itself.
std::unordered_map<std::string, int64_t> CatalogManager::GetMasterFollowerHeartbeatDelaysMs()
    const {
  std::unordered_map<std::string, int64_t> result;
  // Only the leader tracks its followers.
  if (Role() != PeerRole::LEADER) {
    return result;
  }
  auto tp = tablet_peer();
  if (!tp) {
    return result;
  }
  auto consensus_result = tp->GetConsensus();
  if (!consensus_result) {
    return result;
  }
  const auto now = MonoTime::Now();
  for (const auto& comm_time : (*consensus_result)->GetFollowerCommunicationTimes()) {
    // last_successful_communication is initialized when the peer starts being tracked,
    // so a never-reached follower still reports a small (and then growing) delay.
    // For negative values, set to 0.
    int64_t delay_ms = comm_time.last_successful_communication
        ? now.GetDeltaSince(comm_time.last_successful_communication).ToMilliseconds()
        : 0;
    if (delay_ms < 0) {
      delay_ms = 0;
    }
    result[comm_time.peer_uuid] = delay_ms;
  }
  return result;
}

std::string CatalogManager::LogPrefix() const {
  if (tablet_peer()) {
    return consensus::MakeTabletLogPrefix(
        tablet_peer()->tablet_id(), tablet_peer()->permanent_uuid());
  } else {
    return consensus::MakeTabletLogPrefix(
        kSysCatalogTabletId, master_->fs_manager()->uuid());
  }
}

void CatalogManager::SetLoadBalancerEnabled(bool is_enabled) {
  load_balance_policy_->SetLoadBalancerEnabled(is_enabled);
}

bool CatalogManager::IsLoadBalancerEnabled() {
  return load_balance_policy_->IsLoadBalancerEnabled();
}

MonoDelta CatalogManager::TimeSinceElectedLeader() const {
  return MonoTime::Now() - time_elected_leader_.load();
}

Status CatalogManager::GoIntoShellMode() {
  if (master_->IsShellMode()) {
    return STATUS(IllegalState, "Master is already in shell mode.");
  }

  LOG(INFO) << "Starting going into shell mode.";
  master_->SetShellMode(true);

  std::unique_ptr<CatalogManagerCdcBgTasks> cdc_background_tasks;
  std::unique_ptr<CatalogManagerBgTasks> background_tasks;
  {
    LockGuard lock(mutex_);
    RETURN_NOT_OK(sys_catalog_->GoIntoShellMode());
    cdc_background_tasks = std::move(cdc_background_tasks_);
    background_tasks = std::move(background_tasks_);
  }
  if (cdc_background_tasks) {
    cdc_background_tasks->Shutdown();
  }
  if (background_tasks) {
    background_tasks->Shutdown();
  }
  {
    std::lock_guard l(remote_bootstrap_mtx_);
    tablet_exists_ = false;
  }

  LOG(INFO) << "Done going into shell mode.";

  return Status::OK();
}

Result<SysClusterConfigEntryPB> CatalogManager::GetClusterConfig() {
  auto cluster_config = ClusterConfig();
  SCHECK_NOTNULL(cluster_config);
  return cluster_config->LockForRead()->pb;
}

Result<CatalogManager::ClusterConfigUuids> CatalogManager::GetClusterConfigUuids() {
  auto cluster_config = ClusterConfig();
  SCHECK_NOTNULL(cluster_config);
  auto l = cluster_config->LockForRead();
  return ClusterConfigUuids{
      .cluster_uuid = l->pb.cluster_uuid(), .universe_uuid = l->pb.universe_uuid()};
}

Result<int32_t> CatalogManager::GetClusterConfigVersion() {
  auto cluster_config = ClusterConfig();
  SCHECK_NOTNULL(cluster_config);
  auto l = cluster_config->LockForRead();
  return l->pb.version();
}

Result<uint32_t> CatalogManager::GetOidCacheInvalidationsCount() {
  auto cluster_config = ClusterConfig();
  SCHECK_NOTNULL(cluster_config);
  return cluster_config->LockForRead()->pb.oid_cache_invalidations_count();
}

Status CatalogManager::ValidateReplicationInfo(
    const ValidateReplicationInfoRequestPB* req, ValidateReplicationInfoResponsePB* resp) {
  const auto& replication_info = req->replication_info();
  // Note: this intentionally does not run the full CatalogManagerUtil::IsPlacementInfoValid
  // checks, which are stricter than what historic table-level placements were held to. Only the
  // constraints on explicit per-block maximums are validated here.
  RETURN_NOT_OK(
      CatalogManagerUtil::ValidateMaxNumReplicasFields(replication_info.live_replicas()));
  for (const auto& read_replicas : replication_info.read_replicas()) {
    RETURN_NOT_OK(CatalogManagerUtil::ValidateMaxNumReplicasFields(read_replicas));
  }

  TSDescriptorVector all_ts_descs;
  {
    BlacklistSet blacklist = VERIFY_RESULT(BlacklistSetFromPB());
    master_->ts_manager()->GetAllLiveDescriptors(&all_ts_descs, blacklist);
  }
  // We don't need any validation checks for read replica placements
  // because they aren't a part of any raft quorum underneath.
  // Technically, it is ok to have even 0 read replica nodes for them upfront.
  // We only need it for the primary cluster replicas.
  auto placement_info = replication_info.live_replicas();
  TSDescriptorVector ts_descs;
  // If the placement_info's uuid is empty, set it to be the current cluster's live replica uuid.
  if (placement_info.placement_uuid().empty()) {
    placement_info.set_placement_uuid(VERIFY_RESULT(placement_uuid()));
  }
  // Validate the placement without its tier first, so a placement that is short of tservers
  // whatever their tiers keeps the count messages below and the tier is blamed only when it is
  // the reason.
  {
    PlacementInfoPB untiered_placement_info = placement_info;
    untiered_placement_info.clear_storage_tier();
    GetTsDescsFromPlacementInfo(untiered_placement_info, all_ts_descs, &ts_descs);
  }
  Status s = CheckValidPlacementInfo(placement_info, ts_descs, resp);
  if (!s.ok()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_TABLE_REPLICATION_INFO, s);
  }

  // A tier is a hard constraint at creation. CheckValidPlacementInfo accepts a quorum of tservers,
  // but a tablet created on fewer tservers than its replication factor starts under-replicated,
  // and the load balancer may complete it on a tserver without the tier: CanAddTabletToTabletServer
  // accepts one whose tiers are unknown, and any one while no eligible tserver in its placement
  // block has the tier. So every replica needs a live tserver that registered a data
  // directory on the tier, within the placement blocks and under their maximums as
  // CountPlaceableReplicas bounds it, exactly unless the blocks overlap. Gated on
  // catalog_manager_check_ts_count_for_create_table like the live tablet server count.
  // "Registered" also covers tservers whose tiers are unknown, which create-time placement does
  // not use.
  const auto& storage_tier = placement_info.storage_tier();
  if (FLAGS_enable_tiered_storage && FLAGS_catalog_manager_check_ts_count_for_create_table &&
      !storage_tier.empty()) {
    GetTsDescsFromPlacementInfo(placement_info, all_ts_descs, &ts_descs);
    if (ts_descs.empty()) {
      return SetupError(
          resp->mutable_error(), MasterErrorPB::INVALID_TABLE_REPLICATION_INFO,
          STATUS_FORMAT(
              InvalidArgument,
              "No live tablet server has registered a data directory on storage tier $0",
              storage_tier));
    }
    const size_t num_replicas = GetNumReplicasOrGlobalReplicationFactor(placement_info);
    const size_t placeable_replicas =
        VERIFY_RESULT(CountPlaceableReplicas(placement_info, ts_descs));
    if (placeable_replicas < num_replicas) {
      return SetupError(
          resp->mutable_error(), MasterErrorPB::INVALID_TABLE_REPLICATION_INFO,
          STATUS_FORMAT(
              InvalidArgument,
              "The placement needs $0 replicas on storage tier $1, but only $2 can be placed on "
              "live tablet servers that have registered a data directory on it",
              num_replicas, storage_tier, placeable_replicas));
    }
  }

  s = CatalogManagerUtil::CheckValidLeaderAffinity(replication_info);
  if (!s.ok()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_TABLE_REPLICATION_INFO, s);
  }

  return Status::OK();
}

Result<size_t> CatalogManager::GetReplicationFactor() {
  auto cluster_config = ClusterConfig();
  DCHECK(cluster_config) << "Missing cluster config for master!";
  auto l = cluster_config->LockForRead();
  const ReplicationInfoPB& replication_info = l->pb.replication_info();
  return GetNumReplicasOrGlobalReplicationFactor(replication_info.live_replicas());
}

Result<size_t> CatalogManager::GetNumTabletReplicas(const TabletInfoPtr& tablet) {
  // For system tables, the set of replicas is always the set of masters.
  if (system_tablets_.find(tablet->id()) != system_tablets_.end()) {
    consensus::ConsensusStatePB master_consensus;
    RETURN_NOT_OK(GetCurrentConfig(&master_consensus));
    return master_consensus.config().peers().size();
  }
  int num_live_replicas = 0, num_read_replicas = 0;
  RETURN_NOT_OK(
      GetExpectedNumberOfReplicasForTablet(tablet->id(), &num_live_replicas, &num_read_replicas));
  return num_live_replicas + num_read_replicas;
}

Status CatalogManager::GetExpectedNumberOfReplicasForTablet(
    const TabletId& tablet_id, int* num_live_replicas, int* num_read_replicas) {
  auto tablet_info = VERIFY_RESULT(GetTabletInfo(tablet_id));
  return GetExpectedNumberOfReplicasForTable(
      tablet_info->table(), num_live_replicas, num_read_replicas);
}

Status CatalogManager::GetExpectedNumberOfReplicasForTable(
    const scoped_refptr<TableInfo>& table, int* num_live_replicas, int* num_read_replicas) {
  auto replication_info = GetTableReplicationInfoWithDefault(table);
  *num_live_replicas = GetNumReplicasOrGlobalReplicationFactor(replication_info.live_replicas());
  for (const auto& read_replica_placement_info : replication_info.read_replicas()) {
    *num_read_replicas += read_replica_placement_info.num_replicas();
  }
  return Status::OK();
}

Result<string> CatalogManager::placement_uuid() const {
  auto cluster_config = ClusterConfig();
  if (!cluster_config) {
    return STATUS(IllegalState, "Missing cluster config for master!");
  }
  auto l = cluster_config->LockForRead();
  const ReplicationInfoPB& replication_info = l->pb.replication_info();
  return replication_info.live_replicas().placement_uuid();
}

Status CatalogManager::IsLoadBalanced(const IsLoadBalancedRequestPB* req,
                                      IsLoadBalancedResponsePB* resp) {
  if (req->has_expected_num_servers()) {
    TSDescriptorVector ts_descs;
    master_->ts_manager()->GetAllLiveDescriptors(&ts_descs);

    if (implicit_cast<size_t>(req->expected_num_servers()) > ts_descs.size()) {
      Status s = STATUS_FORMAT(IllegalState,
          "Found $0, which is below the expected number of servers $1.",
          ts_descs.size(), req->expected_num_servers());
      return SetupError(resp->mutable_error(), MasterErrorPB::CAN_RETRY_LOAD_BALANCE_CHECK, s);
    }
  }

  Status s = load_balance_policy_->IsIdle();
  if (!s.ok()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::CAN_RETRY_LOAD_BALANCE_CHECK, s);
  }

  return Status::OK();
}

MonoTime CatalogManager::LastLoadBalancerRunTime() const {
  return load_balance_policy_->LastRunTime();
}

Status CatalogManager::IsLoadBalancerIdle(
    const IsLoadBalancerIdleRequestPB* req, IsLoadBalancerIdleResponsePB* resp) {
  Status s = load_balance_policy_->IsIdle();
  if (!s.ok()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::LOAD_BALANCER_RECENTLY_ACTIVE, s);
  }

  return Status::OK();
}

int64_t CatalogManager::GetNumRelevantReplicas(const BlacklistPB& blacklist, bool leaders_only) {
  int64_t res = 0;
  SharedLock lock(mutex_);
  for (const auto& [_, tablet] : *tablet_map_) {
    auto l = tablet->LockForRead();
    // Not checking being created on purpose as we do not want initial load to be under accounted.
    if (!tablet->table() ||
        PREDICT_FALSE(l->is_deleted())) {
      continue;
    }

    auto locs = tablet->GetReplicaLocations();
    for (const auto& replica : *locs) {
      if (leaders_only && replica.second.role != PeerRole::LEADER) {
        continue;
      }
      for (const auto& host : blacklist.hosts()) {
        auto ts_desc_ptr = replica.second.ts_desc.lock();
        if (ts_desc_ptr && ts_desc_ptr->IsRunningOn(host)) {
          ++res;
          break;
        }
      }
    }
  }

  return res;
}

void CatalogManager::ResetTasksTrackers() {
  VLOG_WITH_FUNC(1) << "Begin";

  // Reset the jobs/tasks tracker.
  tasks_tracker_->Reset();
  jobs_tracker_->Reset();

  VLOG_WITH_FUNC(1) << "End";
}

void CatalogManager::AbortAndWaitForAllTasks() {
  std::vector<scoped_refptr<TableInfo>> tables;
  std::vector<scoped_refptr<NamespaceInfo>> namespaces;
  std::vector<std::shared_ptr<CdcsdkPublicationDdlStateInfo>> publication_ddl_states;
  {
    SharedLock lock(mutex_);
    auto tables_it = tables_->GetAllTables();
    tables = std::vector(std::begin(tables_it), std::end(tables_it));
    namespaces = namespace_names_mapper_.GetAll();
    publication_ddl_states = GetAllPublicationDdlStates();
  }
  CatalogEntityWithTasks::CloseAbortAndWaitForAllTasks(tables, /* call_task_finisher */ true);
  CatalogEntityWithTasks::CloseAbortAndWaitForAllTasks(namespaces, /* call_task_finisher*/ true);
  CatalogEntityWithTasks::CloseAbortAndWaitForAllTasks(
      publication_ddl_states, /* call_task_finisher */ true);
}

void CatalogManager::AbortAndWaitForAllTasksUnlocked(bool call_task_finisher) {
  CatalogEntityWithTasks::CloseAbortAndWaitForAllTasks(tables_->GetAllTables(), call_task_finisher);
  CatalogEntityWithTasks::CloseAbortAndWaitForAllTasks(
      namespace_names_mapper_.GetAll(), call_task_finisher);
  CatalogEntityWithTasks::CloseAbortAndWaitForAllTasks(
      GetAllPublicationDdlStates(), call_task_finisher);
}

std::vector<std::shared_ptr<CdcsdkPublicationDdlStateInfo>>
CatalogManager::GetAllPublicationDdlStates() const {
  std::vector<std::shared_ptr<CdcsdkPublicationDdlStateInfo>> states;
  LockGuard lock(ddl_txn_verifier_mutex_);
  states.reserve(cdcsdk_publication_ddl_state_map_.size());
  for (const auto& [_, state] : cdcsdk_publication_ddl_state_map_) {
    states.push_back(state);
  }
  return states;
}

void CatalogManager::HandleNewTableId(const TableId& table_id) {
  ysql_manager_->HandleNewTableId(table_id);
}

scoped_refptr<TableInfo> CatalogManager::NewTableInfo(TableId id, bool colocated) {
  return make_scoped_refptr<TableInfo>(id, colocated, tasks_tracker_);
}

Status CatalogManager::ScheduleTask(std::shared_ptr<server::RunnableMonitoredTask> task) {
  RETURN_NOT_OK(task->BeforeSubmitToTaskPool());
  Status s = async_task_pool_->SubmitFunc([task]() {
      WARN_NOT_OK(task->Run(), "Failed task");
  });
  // If we are not able to enqueue, abort the task.
  if (!s.ok()) {
    RETURN_NOT_OK(task->OnSubmitFailure());
    task->AbortAndReturnPrevState(s, /* call_task_finisher */ true);
  }
  return s;
}

Status CatalogManager::CollectTable(
    const TableDescription& table_description,
    CollectFlags flags,
    std::vector<TableDescription>* all_tables,
    std::unordered_set<TableId>* parent_colocated_table_ids) {
  bool colocated;
  bool is_vector_index;
  bool is_ysql_table;
  std::string indexed_table_id;
  std::vector<std::string> indexes;
  {
    auto lock = table_description.table_info->LockForRead();
    if (!flags.Test(CollectFlag::kIncludeHiddenTables) && lock->started_hiding()) {
      VLOG_WITH_PREFIX_AND_FUNC(4)
          << "Rejected hidden table: " << AsString(table_description.table_info);
      return Status::OK();
    }
    if (lock->started_deleting()) {
      VLOG_WITH_PREFIX_AND_FUNC(4)
          << "Rejected deleted table: " << AsString(table_description.table_info);
      return Status::OK();
    }
    colocated = lock->pb.colocated();
    indexed_table_id = lock->indexed_table_id();
    is_vector_index = lock->is_vector_index();
    is_ysql_table = lock->table_type() == PGSQL_TABLE_TYPE;
    if (flags.Test(CollectFlag::kAddIndexes)) {
      indexes.reserve(lock->pb.indexes().size());
      for (const auto& index_info : lock->pb.indexes()) {
        LOG_IF(DFATAL, table_description.table_info->id() != index_info.indexed_table_id())
                << "Wrong indexed table id in index descriptor";
        indexes.push_back(index_info.table_id());
      }
    }
  }
  if (flags.Test(CollectFlag::kIncludeParentColocatedTable) && colocated) {
    bool add_parent = !IsColocationParentTableId(table_description.table_info->id());
    if (add_parent && is_vector_index) {
      auto indexed_table = VERIFY_RESULT(FindTableById(indexed_table_id));
      add_parent = indexed_table->LockForRead()->pb.colocated();
    }
    if (add_parent) {
      // If a table is colocated, add its parent colocated table as well.
      TableId parent_table_id = VERIFY_RESULT(
          GetParentTableIdForColocatedTable(table_description.table_info));

      auto result = parent_colocated_table_ids->insert(parent_table_id);
      if (result.second) {
        // We have not processed this parent table id yet, so do that now.
        TableIdentifierPB parent_table_pb;
        parent_table_pb.set_table_id(parent_table_id);
        parent_table_pb.mutable_namespace_()->set_id(table_description.namespace_info->id());
        all_tables->push_back(VERIFY_RESULT(DescribeTable(
            parent_table_pb, flags.Test(CollectFlag::kSucceedIfCreateInProgress))));
      }
    }
  }
  // Avoid adding colocation parent tables (tablegroups and colocated database) twice.
  if (!IsColocationParentTableId(table_description.table_info->id()) ||
      parent_colocated_table_ids->insert(table_description.table_info->id()).second) {
    all_tables->push_back(table_description);
  }
  if (flags.Test(CollectFlag::kAddIndexes)) {
    TRACE(Format("Locking object with id $0", table_description.table_info->id()));

    if (!indexed_table_id.empty()) {
      return STATUS(InvalidArgument, "Expected table, but found index",
                    table_description.table_info->id(),
                    MasterError(MasterErrorPB::INVALID_TABLE_TYPE));
    }

    if (is_ysql_table) {
      return STATUS(InvalidArgument, "Getting indexes for YSQL table is not supported",
                    table_description.table_info->id(),
                    MasterError(MasterErrorPB::INVALID_TABLE_TYPE));
    }

    auto collect_index_flags = flags;
    // Don't need to collect indexes for index.
    collect_index_flags.Reset(CollectFlag::kAddIndexes);
    for (const auto& index_table_id : indexes) {
      TableIdentifierPB index_id_pb;
      index_id_pb.set_table_id(index_table_id);
      index_id_pb.mutable_namespace_()->set_id(table_description.namespace_info->id());
      auto index_description = VERIFY_RESULT(DescribeTable(
          index_id_pb, flags.Test(CollectFlag::kSucceedIfCreateInProgress)));
      RETURN_NOT_OK(CollectTable(
          index_description, collect_index_flags, all_tables, parent_colocated_table_ids));
    }
  }

  return Status::OK();
}

Result<vector<TableDescription>> CatalogManager::CollectTables(
    const google::protobuf::RepeatedPtrField<TableIdentifierPB>& table_identifiers,
    CollectFlags flags,
    std::unordered_set<NamespaceId>* namespaces) {
  std::vector<std::pair<TableInfoPtr, CollectFlags>> table_with_flags;

  {
    SharedLock lock(mutex_);
    for (const auto& table_id_pb : table_identifiers) {
      if (table_id_pb.table_name().empty() && table_id_pb.table_id().empty() &&
          table_id_pb.has_namespace_()) {
        // Collect all tables belonging to a namespace. Happens when only the namespace is specified
        auto namespace_info = FindNamespaceUnlocked(table_id_pb.namespace_());
        if (!namespace_info.ok()) {
          VLOG_WITH_PREFIX_AND_FUNC(1)
              << "Namespace not found: " << table_id_pb.namespace_().ShortDebugString()
              << ", status: "<< namespace_info.status().ToString();
          if (namespace_info.status().IsNotFound()) {
            continue;
          }
          return namespace_info.status();
        }
        if (namespaces) {
          namespaces->insert((**namespace_info).id());
        }


        auto ns_collect_flags = flags;
        // Don't collect indexes, since they should be in the same namespace and will be collected
        // as regular tables.
        // It is necessary because we don't support kAddIndexes for YSQL tables.
        ns_collect_flags.Reset(CollectFlag::kAddIndexes);
        VLOG_WITH_PREFIX_AND_FUNC(1)
            << "Collecting all tables from: " << (**namespace_info).ToString() << ", specified as: "
            << table_id_pb.namespace_().ShortDebugString();
        for (const auto& table : tables_->GetAllTables()) {
          if (table->is_system()) {
            VLOG_WITH_PREFIX_AND_FUNC(4) << "Rejected system table: " << AsString(table);
            continue;
          }
          auto lock = table->LockForRead();
          if (lock->namespace_id() != (**namespace_info).id()) {
            VLOG_WITH_PREFIX_AND_FUNC(4)
                << "Rejected table from other namespace: " << AsString(table);
            continue;
          }
          VLOG_WITH_PREFIX_AND_FUNC(4) << "Accepted: " << AsString(table);
          table_with_flags.emplace_back(table, ns_collect_flags);
        }
      } else {
        auto table = VERIFY_RESULT(FindTableUnlocked(table_id_pb));
        VLOG_WITH_PREFIX_AND_FUNC(1) << "Collecting table: " << table->ToString();
        table_with_flags.emplace_back(table, flags);
      }
    }
  }

  std::sort(table_with_flags.begin(), table_with_flags.end(), [](const auto& p1, const auto& p2) {
    return p1.first->id() < p2.first->id();
  });
  std::vector<TableDescription> all_tables;
  std::unordered_set<TableId> parent_colocated_table_ids;
  const TableId* table_id = nullptr;
  for (auto& table_and_flags : table_with_flags) {
    if (table_id && *table_id == table_and_flags.first->id()) {
      return STATUS_FORMAT(InternalError, "Table collected twice $0", *table_id);
    }
    auto description = VERIFY_RESULT(DescribeTable(
        table_and_flags.first,
        table_and_flags.second.Test(CollectFlag::kSucceedIfCreateInProgress)));
    RETURN_NOT_OK(CollectTable(
        description, table_and_flags.second, &all_tables, &parent_colocated_table_ids));
    table_id = &table_and_flags.first->id();
  }

  return all_tables;
}

Result<std::vector<TableDescription>> CatalogManager::CollectTables(
    const google::protobuf::RepeatedPtrField<TableIdentifierPB>& table_identifiers,
    bool add_indexes,
    bool include_parent_colocated_table) {
  CollectFlags flags;
  flags.SetIf(CollectFlag::kAddIndexes, add_indexes);
  flags.SetIf(CollectFlag::kIncludeParentColocatedTable, include_parent_colocated_table);
  return CollectTables(table_identifiers, flags);
}

Status CatalogManager::GetYQLPartitionsVTable(std::shared_ptr<SystemTablet>* tablet) {
  scoped_refptr<TableInfo> table = FindPtrOrNull(table_names_map_,
      std::make_pair(kSystemNamespaceId, kSystemPartitionsTableName));
  SCHECK(table != nullptr, NotFound, "YQL system.partitions table not found");

  auto tablets = VERIFY_RESULT(table->GetTablets());
  SCHECK(tablets.size() == 1, NotFound, "YQL system.partitions tablet not found");
  *tablet = std::dynamic_pointer_cast<SystemTablet>(
      VERIFY_RESULT(GetSystemTablet(tablets[0]->tablet_id())));
  return Status::OK();
}

void CatalogManager::RebuildYQLSystemPartitions() {
  // This task will keep running, but only want it to do anything if
  // FLAGS_partitions_vtable_cache_refresh_secs is explicitly set to some value >0.
  const bool use_bg_thread_to_update_cache =
      YQLPartitionsVTable::ShouldGeneratePartitionsVTableOnChanges() &&
      FLAGS_partitions_vtable_cache_refresh_secs > 0;

  if (YQLPartitionsVTable::ShouldGeneratePartitionsVTableWithBgTask() ||
      use_bg_thread_to_update_cache) {
    SCOPED_LEADER_SHARED_LOCK(l, this);
    if (l.IsInitializedAndIsLeader()) {
      if (system_partitions_tablet_ != nullptr) {
        Status s = ResultToStatus(GetYqlPartitionsVtable().GenerateAndCacheData());
        if (!s.ok()) {
          LOG(WARNING) << "Error rebuilding system.partitions: " << s.ToString();
        }
      } else {
        LOG(WARNING) << "Error finding system.partitions vtable.";
      }
    }
  }

  auto wait_time = FLAGS_partitions_vtable_cache_refresh_secs * 1s;
  if (wait_time <= 0s) {
    wait_time = kDefaultYQLPartitionsRefreshBgTaskSleep;
  }
  refresh_yql_partitions_task_->Schedule([this](const Status& status) {
    WARN_NOT_OK(
        background_tasks_thread_pool_->SubmitFunc([this]() { RebuildYQLSystemPartitions(); }),
        "Failed to schedule: RebuildYQLSystemPartitions");
  }, wait_time);
}

Status CatalogManager::SysCatalogRespectLeaderAffinity() {
  auto l = ClusterConfig()->LockForRead();

  auto blacklist = ToBlacklistSet(GetBlacklist(l->pb, /*blacklist_leader=*/true));
  bool i_am_blacklisted = IsBlacklisted(server_registration_, blacklist);

  vector<AffinitizedZonesSet> affinitized_zones;
  RETURN_NOT_OK(GetAllAffinitizedZones(&affinitized_zones));

  if (affinitized_zones.empty() && !i_am_blacklisted) {
    return Status::OK();
  }

  std::vector<ServerEntryPB> masters;
  RETURN_NOT_OK(master_->ListMasters(&masters));

  auto[sorted_scored_masters, i_am_eligible] = GetMoreEligibleSysCatalogLeaders(
      affinitized_zones, blacklist, masters, server_registration_);
  for (const auto& scored_master : sorted_scored_masters) {
    YB_LOG_WITH_PREFIX_EVERY_N_SECS(INFO, 10) << Format(
        "Sys catalog tablet leader is $0. Stepping down to master uuid $1 in zone $2.",
        (i_am_blacklisted ? "blacklisted" : "not in an affinitized zone"),
        scored_master.first.instance_id().permanent_uuid(),
        TSDescriptor::generate_placement_id(scored_master.first.registration().cloud_info()));
    if (VERIFY_RESULT(SysCatalogLeaderStepDown(scored_master.first))) {
      return Status::OK();
    }
  }
  if (!i_am_eligible)
    return STATUS(NotFound, "Couldn't step down to an unblacklisted master in an affinitized zone");
  else
    return Status::OK();
}

Status CatalogManager::GetAllAffinitizedZones(vector<AffinitizedZonesSet>* affinitized_zones) {
  SysClusterConfigEntryPB config = VERIFY_RESULT(GetClusterConfig());
  auto& replication_info = config.replication_info();

  CatalogManagerUtil::GetAllAffinitizedZones(replication_info, affinitized_zones);

  return Status::OK();
}

Result<BlacklistSet> CatalogManager::BlacklistSetFromPB(bool leader_blacklist) const {
  auto cluster_config = ClusterConfig();
  if (!cluster_config) {
    return STATUS(IllegalState, "Cluster config not found.");
  }
  auto l = cluster_config->LockForRead();

  return ToBlacklistSet(GetBlacklist(l->pb, leader_blacklist));
}

void CatalogManager::CheckTableDeleted(const TableInfoPtr& table, const LeaderEpoch& epoch) {
  // Since this is called after every successful async DeleteTablet, it's possible if all tasks
  // complete, for us to mark the table as DELETED/HIDDEN asap. This is desirable as clients will
  // wait for this before returning success to the user.
  //
  // However, if tasks fail, timeout, or are aborted, we still have the background thread as a
  // catch all.
  if (!ShouldDeleteTable(table)) {
    return;
  }

  WARN_NOT_OK(async_task_pool_->SubmitFunc([this, table, epoch]() {
    TableInfoPtr indexed_table;
    if (table->is_index()) {
      indexed_table = GetTableInfo(table->indexed_table_id());
    }
    auto [lock, transaction_id] = PrepareTableDeletion(table);
    if (!lock.locked()) {
      return;
    }

    VLOG(1) << Format(
        "Done preparing table deletion for $0, transaction id: $1, indexed table: $2", table->id(),
        transaction_id, indexed_table ? indexed_table->id() : "null");

    // Clean up any DDL verification state that is waiting for this table to be deleted.
    if (!transaction_id.IsNil() && indexed_table) {
      // When deleting an index, we also need to update the indexed table
      // to remove this index from it. Updating the indexed table involves
      // setting up a fully_applied_schema and incrementing its schema version.
      // Then the indexed table is altered with the new schema asynchronously.
      // It is possible that the next statement after this drop index statement
      // starts too soon and reads the fully_applied_schema_version which is
      // the old schema version of the indexed table and later fails with
      // "schema version mismatch" error. To mitigate this error, we wait
      // for the indexed table's fully_applied_schema to be cleared or until
      // a maximum number of iterations.
      // Note that if res.get() == TransactionId::Nil() it means DDL atomicity
      // is disabled, in this case PgClientSession::DropTable will call
      // WaitUntilIndexPermissionsAtLeast which takes care of the purpose of
      // doing this wait. Therefore this wait only applies when DDL atomicity
      // is enabled.
      WARN_NOT_OK(
        WaitFor(
            [indexed_table]() -> Result<bool> {
              return !indexed_table->LockForRead()->pb.has_fully_applied_schema();
            },
            20s,
            "wait",
            500ms /* initial_delay */,
            1.0 /* delay_multiplier */),
        Format("Fully_applied_schema of $0 fail to clear", *indexed_table));
      VLOG(1) << Format("Done waiting for fully_applied_schema of $0 to clear", *indexed_table);
    }
    Status s = sys_catalog_->Upsert(epoch, table);
    if (!s.ok()) {
      LOG_WITH_PREFIX(WARNING)
          << "Error marking table as "
          << (lock.data().started_deleting() ? "DELETED" : "HIDDEN") << ": " << s;
      return;
    }
    lock.Commit();

    {
      LockGuard mutex_lock(mutex_);
      if (table->is_hidden()) {
        UpdateHideTimeInHiddenColocatedTableToCDCSDKMap(*table);
      }
    }

    if (!transaction_id.IsNil()) {
      TEST_SYNC_POINT("CatalogManager::CheckTableDeleted:BeforeRemoveDdlTransactionState");
      RemoveDdlTransactionState(table->id(), {transaction_id});
      TEST_SYNC_POINT("CatalogManager::CheckTableDeleted:AfterRemoveDdlTransactionState");
    }
  }), "Failed to submit update table task");
}

const YQLPartitionsVTable& CatalogManager::GetYqlPartitionsVtable() const {
  return down_cast<const YQLPartitionsVTable&>(system_partitions_tablet_->YQLTable());
}

Status CatalogManager::InitializeTableLoadState(
    const TableId& table_id, TSDescriptorVector ts_descs, CMPerTableLoadState* state) {
  std::unordered_map<TabletServerId, uint32_t> table_load;
  for (const auto& ts : ts_descs) {
    // Touch every tserver with 0 load.
    table_load[ts->permanent_uuid()];
  }

  auto table_info = GetTableInfo(table_id);

  if (table_info) {
    RETURN_NOT_OK(CatalogManagerUtil::FillTableLoadState(table_info, &table_load));
  }
  return state->Init(ts_descs, table_load);
}

// TODO: consider unifying this code with the cluster balancer.
Result<CMGlobalLoadState> CatalogManager::InitializeGlobalLoadState(
    const TSDescriptorVector& ts_descs) {
  CMGlobalLoadState state;
  for (const auto& ts : ts_descs) {
    state.per_ts_replica_load_[ts->permanent_uuid()] =
        narrow_cast<uint32_t>(std::max<int64_t>(ts->replica_load(), 0));
    state.per_ts_protege_load_[ts->permanent_uuid()];
  }
  return state;
}

Result<bool> CatalogManager::SysCatalogLeaderStepDown(const ServerEntryPB& master) {
    if (PREDICT_FALSE(
            FLAGS_TEST_crash_server_on_sys_catalog_leader_affinity_move)) {
      LOG_WITH_PREFIX(FATAL) << "For test: Crashing the server instead of performing sys "
                                "catalog leader affinity move.";
    }
  auto tablet_peer = VERIFY_RESULT(GetServingTablet(sys_catalog_->tablet_id()));

  consensus::LeaderStepDownRequestPB req;
  req.set_tablet_id(sys_catalog_->tablet_id());
  req.set_dest_uuid(sys_catalog_->tablet_peer()->permanent_uuid());
  req.set_new_leader_uuid(master.instance_id().permanent_uuid());

  consensus::LeaderStepDownResponsePB resp;
  RETURN_NOT_OK(VERIFY_RESULT(tablet_peer->GetConsensus())->StepDown(&req, &resp));
  if (resp.has_error()) {
    YB_LOG_WITH_PREFIX_EVERY_N_SECS(INFO, 10)
        << "Step down failed: " << resp.error().status().message();
    return false;
  }
  LOG_WITH_PREFIX(INFO) << "Successfully stepped down to new master";
  return true;
}

std::shared_ptr<ClusterConfigInfo> CatalogManager::ClusterConfig() const {
  return std::atomic_load(&cluster_config_);
}

Status CatalogManager::TryRemoveFromTablegroup(const TableId& table_id) {
  LockGuard lock(mutex_);
  auto tablegroup = tablegroup_manager_->FindByTable(table_id);
  if (tablegroup) {
    RETURN_NOT_OK(tablegroup->RemoveChildTable(table_id));
  }
  return Status::OK();
}

Status CatalogManager::CheckIfPitrActive(
    const CheckIfPitrActiveRequestPB* req, CheckIfPitrActiveResponsePB* resp) {
  LOG(INFO) << "Servicing CheckIfPitrActive request";
  resp->set_is_pitr_active(IsPitrActive());
  return Status::OK();
}

Result<TableId> CatalogManager::GetParentTableIdForColocatedTable(
    const scoped_refptr<TableInfo>& table) {
  SharedLock lock(mutex_);
  return GetParentTableIdForColocatedTableUnlocked(table);
}

Result<TableId> CatalogManager::GetParentTableIdForColocatedTableUnlocked(
    const TableInfoPtr& table) {
  DCHECK(table->colocated());
  DCHECK(!IsColocationParentTableId(table->id()));

  auto table_lock = table->LockForRead();
  auto ns_info = VERIFY_RESULT(FindNamespaceByIdUnlocked(table_lock->namespace_id()));

  auto tablegroup = tablegroup_manager_->FindByTable(table->id());
  if (ns_info->colocated()) {
    // Two types of colocated database: (1) pre-Colocation GA (2) Colocation GA
    // Colocated databases created before Colocation GA don't use tablegroup
    // to manage its colocated tables.
    if (tablegroup) {
      return GetColocationParentTableId(tablegroup->id());
    }
    return GetColocatedDbParentTableId(table_lock->namespace_id());
  }
  RSTATUS_DCHECK(tablegroup != nullptr,
                 Corruption,
                 Format("Not able to find the tablegroup for a colocated table $0 whose database "
                        "is not colocated.", table->id()));
  return GetTablegroupParentTableId(tablegroup->id());
}

Result<std::optional<cdc::ConsumerRegistryPB>> CatalogManager::GetConsumerRegistry() {
  auto cluster_config = ClusterConfig();
  if (!cluster_config) {
    return STATUS(IllegalState, "Cluster config is not initialized");
  }
  auto l = cluster_config->LockForRead();
  if (l->pb.has_consumer_registry()) {
    return l->pb.consumer_registry();
  }

  return std::nullopt;
}

AsyncTaskThrottlerBase* CatalogManager::GetDeleteReplicaTaskThrottler(
    const string& ts_uuid) {

  // The task throttlers are owned by the CatalogManager. First, check if it exists while holding a
  // read lock.
  {
    SharedLock l(delete_replica_task_throttler_per_ts_mutex_);
    if (delete_replica_task_throttler_per_ts_.count(ts_uuid) == 1) {
      return delete_replica_task_throttler_per_ts_.at(ts_uuid).get();
    }
  }

  // A task throttler does not exist for the given tserver uuid. Create one while holding a write
  // lock.
  LockGuard lock(delete_replica_task_throttler_per_ts_mutex_);
  if (delete_replica_task_throttler_per_ts_.count(ts_uuid) == 0) {
    delete_replica_task_throttler_per_ts_.emplace(
      ts_uuid,
      std::make_unique<DynamicAsyncTaskThrottler>([]() {
        return FLAGS_max_concurrent_delete_replica_rpcs_per_ts;
      }));
  }

  return delete_replica_task_throttler_per_ts_.at(ts_uuid).get();
}

Status CatalogManager::SubmitToSysCatalog(std::unique_ptr<tablet::Operation> operation) {
  auto tablet = VERIFY_RESULT(tablet_peer()->shared_tablet());
  operation->SetTablet(tablet);
  tablet_peer()->Submit(std::move(operation), tablet_peer()->LeaderTerm());
  return Status::OK();
}

Status CatalogManager::GetStatefulServiceLocation(
    const GetStatefulServiceLocationRequestPB* req, GetStatefulServiceLocationResponsePB* resp) {
  VLOG(4) << "GetStatefulServiceLocation: " << req->ShortDebugString();

  SCHECK(req->has_service_kind(), InvalidArgument, "Service kind is not specified");

  const auto service_table_name = GetStatefulServiceTableName(req->service_kind());

  TableIdentifierPB table_identifier;
  table_identifier.set_table_name(service_table_name);
  table_identifier.mutable_namespace_()->set_name(kSystemNamespaceName);

  auto table_result = FindTable(table_identifier);
  if (!VERIFY_RESULT(DoesTableExist(table_result)) || table_result.get()->IsCreateInProgress()) {
    return SetupError(
        resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND,
        STATUS_FORMAT(NotFound, "Stateful Service of kind $0 does not exist", req->service_kind()));
  }

  auto& table = table_result.get();

  auto tablets = VERIFY_RESULT(table->GetTablets());
  if (tablets.size() != 1) {
    DCHECK(false) << "Stateful Service of kind " << req->service_kind()
                  << " has more than one tablet: " << tablets.size();
    return SetupError(
        resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND,
        STATUS_FORMAT(
            NotFound, "Stateful Service of kind $0 expected to have one tablet, but $1 were found",
            req->service_kind(), tablets.size()));
  }

  auto ts_result = tablets[0]->GetLeader();
  if (!ts_result.ok()) {
    return SetupError(
        resp->mutable_error(), MasterErrorPB::OBJECT_NOT_FOUND,
        STATUS_FORMAT(
            TryAgain, "Leader not found for Stateful Service of kind $0: ", req->service_kind(),
            ts_result.status().ToString()));
  }
  auto ts = *ts_result;

  auto* service_info = resp->mutable_service_info();
  service_info->set_permanent_uuid(ts->permanent_uuid());
  auto registration = ts->GetRegistration();
  service_info->mutable_private_rpc_addresses()->CopyFrom(registration.private_rpc_addresses());
  service_info->mutable_broadcast_addresses()->CopyFrom(registration.broadcast_addresses());
  service_info->mutable_cloud_info()->CopyFrom(registration.cloud_info());

  return Status::OK();
}

void CatalogManager::Started() {
  master_->snapshot_coordinator().Start();
}

void CatalogManager::SysCatalogLoaded(SysCatalogLoadingState&& state) {
  ValidateIndexTablesPostLoad(std::move(state.validate_backfill_status_index_tables),
                              &state.write_to_disk_tables);

  StartPostLoadTasks(std::move(state.post_load_tasks));
  StartWriteTableToSysCatalogTasks(std::move(state.write_to_disk_tables));

  ysql_manager_->SysCatalogLoaded(state.epoch);

  master_->snapshot_coordinator().SysCatalogLoaded(state.epoch.leader_term);

  xcluster_manager_->SysCatalogLoaded(state.epoch);

  WARN_NOT_OK(
      BackfillNotificationsStreamsPluginName(state.epoch),
      "Failed to backfill plugin name for notifications CDC streams");

  SchedulePostTabletCreationTasksForPendingTables(state.epoch);
  EnqueuePendingBackfillsAfterLoad();
  ClearRestoringSysCatalogIfNotFenced();

  // Skip BackfillLegacyGrpcStreams while restoring_sys_catalog_ is set. It writes to cdc_state,
  // which sends an RPC to this master, and the master rejects RPCs while that flag is set. If it
  // is skipped, or fails because the flag is set while it runs, the next sys catalog load runs it
  // again.
  if (!restoring_sys_catalog_) {
    WARN_NOT_OK(
        BackfillLegacyGrpcStreams(state.epoch), "Failed to backfill legacy gRPC CDC streams");
  } else {
    LOG_WITH_PREFIX(INFO) << "Deferring BackfillLegacyGrpcStreams to a later sys catalog load: "
                          << "a restore is in progress";
  }

  if (FLAGS_enable_ysql) {
    // Initialize the catalog version cache.
    // This is needed for cases like major YSQL upgrade where master runs a postgres process.
    DbOidToCatalogVersionMap versions;
    WARN_NOT_OK(
        GetYsqlAllDBCatalogVersions(false /* use_cache */, &versions, nullptr /* fingerprint */),
        "Failed to read all DB catalog versions");
  }
}

Status CatalogManager::UpdateLastFullCompactionRequestTime(
    const TableId& table_id, const LeaderEpoch& epoch) {
  auto table_info = VERIFY_RESULT(FindTableById(table_id));
  const auto request_time = master_->clock()->Now().ToUint64();
  auto lock = table_info->LockForWrite();
  lock.mutable_data()->pb.set_last_full_compaction_request_time(request_time);
  RETURN_NOT_OK(sys_catalog_->Upsert(epoch, table_info));
  lock.Commit();
  return Status::OK();
}

Status CatalogManager::GetCompactionStatus(
    const GetCompactionStatusRequestPB* req, GetCompactionStatusResponsePB* resp) {
  auto table_info = VERIFY_RESULT(FindTableById(req->table().table_id()));
  HybridTime last_request_time;
  HybridTime table_last_full_compaction_time;
  tablet::FullCompactionState table_compaction_state = tablet::IDLE;

  {
    auto lock = table_info->LockForRead();
    last_request_time = HybridTime(lock->pb.last_full_compaction_request_time());
  }

  const auto tablets = VERIFY_RESULT(table_info->GetTablets());
  // Find the compaction state of the table. If any one tablet is UNKNOWN, then the table is
  // UNKNOWN. Else if any one tablet is COMPACTING, then the table is COMPACTING.
  if (tablets.empty()) {
    table_compaction_state = tablet::FULL_COMPACTION_STATE_UNKNOWN;
  }

  for (const auto& tablet_info : tablets) {
    const auto replica_locations = tablet_info->GetReplicaLocations();
    if (table_compaction_state == tablet::FULL_COMPACTION_STATE_UNKNOWN) {
      break;
    }

    for (const auto& [_, replica] : *replica_locations) {
      const auto state = replica.full_compaction_status.full_compaction_state;
      const auto last_compact_time = replica.full_compaction_status.last_full_compaction_time;

      if (state == tablet::FULL_COMPACTION_STATE_UNKNOWN) {
        table_compaction_state = tablet::FULL_COMPACTION_STATE_UNKNOWN;
        break;
      }

      if (state == tablet::COMPACTING) {
        table_compaction_state = tablet::COMPACTING;
      }

      if (table_last_full_compaction_time.ToUint64() == 0) {
        table_last_full_compaction_time = last_compact_time;
      } else {
        // The table's last full compaction time is the time of the earliest replica to finish.
        table_last_full_compaction_time =
            std::min(table_last_full_compaction_time, last_compact_time);
      }
    }
  }

  resp->set_last_request_time(last_request_time.ToUint64());
  resp->set_last_full_compaction_time(table_last_full_compaction_time.ToUint64());
  resp->set_full_compaction_state(table_compaction_state);

  if (req->show_tablets()) {
    for (const auto& tablet_info : tablets) {
      const auto replica_locations = tablet_info->GetReplicaLocations();
      for (const auto& [ts_id, replica] : *replica_locations) {
        const auto state = replica.full_compaction_status.full_compaction_state;
        const auto last_compact_time = replica.full_compaction_status.last_full_compaction_time;

        auto* replica_status = resp->add_replica_statuses();
        replica_status->set_ts_id(ts_id);
        replica_status->set_tablet_id(tablet_info->id());
        replica_status->set_full_compaction_state(state);
        replica_status->set_last_full_compaction_time(last_compact_time.ToUint64());
      }
    }
  }

  return Status::OK();
}

void CatalogManager::StartPostLoadTasks(SysCatalogPostLoadTasks&& post_load_tasks) {
  for (auto& [task, msg] : post_load_tasks) {
    auto status = background_tasks_thread_pool_->SubmitFunc(std::move(task));
    if (status.ok()) {
      LOG(INFO) << "Successfully submitted post load task: " << msg;
    } else {
      LOG(WARNING) << Format("Failed to submit post load task: $0. Reason: $1", msg, status);
    }
  }
}

void CatalogManager::StartWriteTableToSysCatalogTasks(TableIdSet&& tables_to_persist) {
  // Check if some tables metadata requires writing to disk. Currently we are submitting one task
  // per table, alternatively we may submit one task to iterate through all the tables.
  for (auto& table_id : tables_to_persist) {
    auto status = background_tasks_thread_pool_->SubmitFunc(
        [this, table_id = std::move(table_id)]() { WriteTableToSysCatalog(table_id); });
    if (status.ok()) {
      LOG(INFO) << "Successfully submitted post load task: WriteTableToSysCatalog";
    } else {
      LOG(WARNING) << "Failed to submit post load task: WriteTableToSysCatalog. Reason: " << status;
    }
  }
}

void CatalogManager::WriteTableToSysCatalog(const TableId& table_id) {
  auto table_ptr = GetTableInfo(table_id);
  if (!table_ptr) {
    LOG_WITH_FUNC(WARNING) << Format("Could not find table $0 in table map.", table_id);
    return;
  }

  LOG_WITH_FUNC(INFO) << Format(
      "Writing table $0 to sys catalog as part of a migration.", table_id);
  auto l = table_ptr->LockForWrite();
  WARN_NOT_OK(sys_catalog_->ForceUpsert(leader_ready_term(), table_ptr),
      "Failed to upsert migrated table into sys catalog.");
}

void CatalogManager::WriteTabletToSysCatalog(const TabletId& tablet_id) {
  auto tablet_res = GetTabletInfo(tablet_id);
  if (!tablet_res.ok()) {
    LOG_WITH_FUNC(WARNING) << Format("Could not find tablet $1 in tablet map.", tablet_id);
    return;
  }

  LOG_WITH_FUNC(INFO) << Format(
      "Writing tablet $0 to sys catalog as part of a migration.", tablet_id);
  auto l = (*tablet_res)->LockForWrite();
  WARN_NOT_OK(sys_catalog_->ForceUpsert(leader_ready_term(), *tablet_res),
      "Failed to upsert migrated colocated tablet into sys catalog.");
}

void CatalogManager::SchedulePostTabletCreationTasks(
    const TableInfoPtr& table_info, const LeaderEpoch& epoch,
    const std::set<TabletId>& new_running_tablets) {
  if (PREDICT_FALSE(FLAGS_TEST_delay_at_start_of_schedule_post_tablet_create_tasks_ms > 0)) {
    SleepFor(MonoDelta::FromMilliseconds(
        FLAGS_TEST_delay_at_start_of_schedule_post_tablet_create_tasks_ms));
  }

  if (!table_info->LockForRead()->IsPreparing()) {
    return;
  }
  // A secondary table, e.g. a colocated table or a vector index, joins tablets which are usually
  // RUNNING before it is added to them. AsyncAddTableToTablet promotes it once all of its tablets
  // have added it.
  if (table_info->IsSecondaryTable()) {
    return;
  }
  auto tablets_running_result = table_info->AreAllTabletsRunning(new_running_tablets);
  if (!tablets_running_result.ok() || !*tablets_running_result) {
    return;
  }

  if (!table_info->TrySetPostTabletCreateTasksScheduled()) {
    VLOG(1) << "PostTabletCreateTasks already scheduled for table: " << table_info->ToString()
            << " skipping scheduling";
    return;
  }

  // Collect all PostTabletCreateTasks for this table.
  auto table_creation_tasks = xcluster_manager_->GetPostTabletCreateTasks(table_info, epoch);
  // TODO: Get cdcsdk tasks

  if (table_creation_tasks.empty()) {
    // Schedule a simple task that will mark this table as RUNNING when it completes.
    table_creation_tasks.emplace_back(std::make_shared<MarkTableAsRunningTask>(
        *this, *AsyncTaskPool(), *master_->messenger(), table_info, epoch));
  }

  auto status = PostTabletCreateTaskBase::StartTasks(table_creation_tasks, this, table_info, epoch);
  if (!status.ok()) {
    table_info->SetCreateTableErrorStatus(status);
    LOG_WITH_FUNC(WARNING) << Format(
        "Failed to schedule PostTabletCreateTasks for table: $0. Reason: $1",
        table_info->ToString(), status.ToString());
  }
}

Status CatalogManager::PromoteTableToRunningState(
    TableInfoPtr table_info, const LeaderEpoch& epoch) {
  auto l = table_info->LockForWrite();
  if (l->pb.state() == SysTablesEntryPB::RUNNING) {
    // Another AddTableToTablet task generation already promoted the table: the catalog loader
    // re-sends the RPCs on every sys catalog reload (master failover, PITR restore) while the
    // table is PREPARING, so multiple generations can complete.
    return Status::OK();
  }
  SCHECK(
      l.mutable_data()->IsPreparing(), IllegalState,
      "Table $0 should be in PREPARING state. Current state: $1", table_info->ToString(),
      SysTablesEntryPB_State_Name(l.mutable_data()->pb.state()));
  l.mutable_data()->pb.set_state(SysTablesEntryPB::RUNNING);
  RETURN_NOT_OK_PREPEND(
      sys_catalog_->Upsert(epoch, table_info.get()), "Promote table to RUNNING state");
  l.Commit();

  // A RUNNING table can be moved back to PREPARING later (e.g. repartitions table),
  // and then needs to be able to schedule the post tablet create tasks again.
  table_info->ClearPostTabletCreateTasksScheduled();
  return Status::OK();
}

void CatalogManager::SchedulePostTabletCreationTasksForPendingTables(const LeaderEpoch& epoch) {
  std::vector<TableId> table_ids;
  {
    SharedLock lock(mutex_);
    table_ids.reserve(tables_->Size());
    for (const auto& table_info : tables_->GetAllTables()) {
      table_ids.push_back(table_info->id());
    }
  }

  for (auto& table_id : table_ids) {
    auto table_info_result = FindTableById(table_id);
    if (!table_info_result) {
      LOG(WARNING) << "Failed to find table " << table_id << " to schedule PostTabletCreationTasks";
      continue;
    }
    SchedulePostTabletCreationTasks(*table_info_result, epoch);
  }
}

void CatalogManager::EnqueuePendingBackfillsAfterLoad() {
  std::vector<TableInfoPtr> tables;
  {
    SharedLock lock(mutex_);
    tables.reserve(tables_->Size());
    for (const auto& table_info : tables_->GetAllTables()) {
      tables.push_back(table_info);
    }
  }

  for (const auto& table_info : tables) {
    if (table_info->LockForRead()->pb.backfill_jobs_size() == 0 || table_info->IsBackfilling()) {
      continue;
    }
    LOG(INFO) << "Queueing " << table_info->ToString() << " for backfill resumption";
    AddPendingBackFill(table_info->id());
  }
}

bool CatalogManager::RefreshPgCatalogVersionCache() {
  if (PREDICT_FALSE(FLAGS_TEST_pause_pg_catalog_versions_cache_refresh)) {
    return false;
  }
  if (!ysql_manager_->IsPgCatalogVersionsBgTaskRunning()) {
    // This can happen when an on-demand call from ysql_ddl_handler runs
    // while leader stepdown stops the periodic run.
    VLOG_WITH_FUNC(2) << "Skipping refresh: catalog versions bg task not running";
    return false;
  }
  // Must be captured before the read: nothing serializes this function against a concurrent reset,
  // so the generation is what lets the install below notice that one happened in between and drop
  // this snapshot rather than resurrecting a cache that a stepdown deliberately cleared.
  const auto generation = pg_catalog_versions_cache_.Generation();
  DbOidToCatalogVersionMap versions;
  HybridTime read_ht;
  Status s = GetYsqlAllDBCatalogVersionsImpl(&versions, &read_ht);
  if (!s.ok()) {
    YB_LOG_EVERY_N_SECS(WARNING, 20) << "Catalog versions refresh failed: " << s.ToString();
    // Keep the existing cache intact; stale data is preferable to forcing every
    // Read RPC to hit disk. The background task will retry with a shorter delay.
    return false;
  }
  VLOG_WITH_FUNC(2) << "Refreshed " << versions.size() << " catalog versions in memory";
  const auto fingerprint = yb::FingerprintCatalogVersions<DbOidToCatalogVersionMap>(versions);
  VLOG_WITH_FUNC(2) << "fingerprint: " << fingerprint;

  const bool needs_messages_refresh = pg_catalog_versions_cache_.NeedsMessagesRefresh(fingerprint);

  bool messages_refresh_failed = false;
  std::optional<DbOidVersionToMessageListMap> messages;
  if (FLAGS_ysql_yb_enable_invalidation_messages && needs_messages_refresh) {
    // Cache invalidation messages are considered as an optimization extension of
    // the catalog versions. If we cannot read the messages successfully, it means
    // we will skip the optimization this time but it will not affect correctness
    // because PG backends will fall back to do catalog cache refreshes.
    auto msg_res = GetYsqlCatalogInvalationMessagesImpl();
    if (!msg_res.ok()) {
      YB_LOG_EVERY_N_SECS(WARNING, 20)
          << "Catalog invalidation messages refresh failed: " << msg_res.status();
      messages_refresh_failed = true;
    } else {
      messages = std::move(*msg_res);
    }
  }

  const bool update_messages = FLAGS_ysql_yb_enable_invalidation_messages && needs_messages_refresh;
  // Left as nullopt when the messages read failed, which marks them unavailable so the next
  // refresh retries; the catalog versions are installed either way, since messages are only an
  // optimization on top of them.
  std::optional<DbOidVersionToMessageListMap> messages_to_install;
  if (update_messages && !messages_refresh_failed) {
    VLOG_WITH_FUNC(2) << "Refreshed " << messages->size() << " catalog inval messages in memory";
    messages_to_install = std::move(messages);
  }
  const bool installed = pg_catalog_versions_cache_.Install(
      generation, read_ht, std::move(versions), fingerprint, update_messages,
      std::move(messages_to_install));
  LOG_IF(INFO, PREDICT_FALSE(FLAGS_TEST_log_catalog_version_cache_events))
      << "RefreshPgCatalogVersionCache: cache refreshed, installed: " << installed;

  return !messages_refresh_failed;
}

Result<TabletDeleteRetainerInfo> CatalogManager::GetDeleteRetainerInfoForTabletDrop(
    const TabletInfo& tablet_info) {
  TabletDeleteRetainerInfo retainer;
  RETURN_NOT_OK(master_->snapshot_coordinator().PopulateDeleteRetainerInfoForTabletDrop(
      tablet_info, retainer));

  xcluster_manager_->PopulateTabletDeleteRetainerInfoForTabletDrop(tablet_info, retainer);

  {
    SharedLock lock(mutex_);
    CDCSDKPopulateDeleteRetainerInfoForTabletDrop(tablet_info, retainer);
  }

  return retainer;
}

Result<TabletDeleteRetainerInfo> CatalogManager::GetDeleteRetainerInfoForTableDrop(
    const TableInfo& table_info, const SnapshotSchedulesToObjectIdsMap& schedules_to_tables_map) {
  TabletDeleteRetainerInfo retainer;
  auto tablets_to_check = VERIFY_RESULT(table_info.GetTablets(GetTabletsMode::kOrderByPartitions));
  RETURN_NOT_OK(master_->snapshot_coordinator().PopulateDeleteRetainerInfoForTableDrop(
      table_info, tablets_to_check, schedules_to_tables_map, retainer));

  xcluster_manager_->PopulateTabletDeleteRetainerInfoForTableDrop(table_info, retainer);

  if (FLAGS_enable_table_rewrite_for_cdcsdk_table) {
    SharedLock lock(mutex_);
    CDCSDKPopulateDeleteRetainerInfoForTableDrop(table_info, retainer);
  }

  return retainer;
}

void CatalogManager::MarkTabletAsHiddenPostReload(TabletId tablet_id, const LeaderEpoch& epoch) {
  auto tablet = GetTabletInfo(tablet_id);
  if (!tablet.ok()) {
    WARN_NOT_OK(tablet.status(), Format("Tablet: $0 not found", tablet_id));
    return;
  }
  auto table = GetTableInfo((*tablet)->table()->id());
  if (!table) {
    LOG(WARNING) << Format("Table: $0 not found", (*tablet)->table()->id());
    return;
  }
  auto schedules_to_tables_map =
      master_->snapshot_coordinator().MakeSnapshotSchedulesToObjectIdsMap(
          SysRowEntryType::TABLE, IncludeHiddenTables::kTrue);
  if (!schedules_to_tables_map.ok()) {
    WARN_NOT_OK(
        schedules_to_tables_map.status(), Format(
                                              "Error creating Snapshot Schedules To ObjectIds Map "
                                              "for post reload Hide task of tablet: $0",
                                              tablet_id));
    return;
  }
  const auto delete_retainer = GetDeleteRetainerInfoForTableDrop(*table, *schedules_to_tables_map);
  if (!delete_retainer.ok()) {
    WARN_NOT_OK(
        delete_retainer.status(),
        Format("Unable to get the delete retainer for tablet: $0", tablet_id));
    return;
  }
  auto l = (*tablet)->LockForWrite();
  // Each tablet will have a different hide_hybrid_time. However, all of them will be earlier
  // than the time we set the hide_hybrid_time of the table.
  MarkTabletAsHidden(l.mutable_data()->pb, Clock()->Now(), *delete_retainer);
  WARN_NOT_OK(
      sys_catalog_->Upsert(epoch, *tablet),
      Format("Failed to upsert tablet info with id: $0 into sys catalog.", tablet_id));
  l.Commit();
  LockGuard lock(mutex_);
  hidden_tablets_.push_back(*tablet);
}

void CatalogManager::MarkTabletAsHidden(
    SysTabletsEntryPB& tablet_pb, const HybridTime& hide_ht,
    const TabletDeleteRetainerInfo& delete_retainer) const {
  // Update the hide time only if there isn't already a hide time.
  // During a tablet split, a parent tablet may already have been marked hidden as a result of
  // deactivating the parent tablet. In such cases the tablet may already have a hide time which
  // should not be updated on any subsequent operation such as Drop table.
  // Note that, PITR may bring back a parent tablet, but it does that by rewriting the
  // SysTabletsEntryPB from the past which will have the hide_hybrid_time not set.
  if (!tablet_pb.has_hide_hybrid_time()) {
    tablet_pb.set_hide_hybrid_time(hide_ht.ToUint64());
  }
  const auto retained_by_snapshot_schedules = delete_retainer.RetainedBySnapshotSchedules();
  if (!retained_by_snapshot_schedules.empty()) {
    *tablet_pb.mutable_retained_by_snapshot_schedules() = retained_by_snapshot_schedules;
  }
}

void CatalogManager::RecordHiddenTablets(
    const TabletInfos& new_hidden_tablets, const TabletDeleteRetainerInfo& delete_retainer) {
  if (new_hidden_tablets.empty()) {
    return;
  }

  // Update hidden_tablets_ first.
  {
    LockGuard lock(mutex_);
    hidden_tablets_.insert(
        hidden_tablets_.end(), new_hidden_tablets.begin(), new_hidden_tablets.end());

    RecordCDCSDKHiddenTablets(new_hidden_tablets, delete_retainer);
    xcluster_manager_->RecordHiddenTablets(new_hidden_tablets, delete_retainer);
  }

}

bool CatalogManager::ShouldRetainHiddenTablet(
    const TabletInfo& tablet, const ScheduleMinRestoreTime& schedule_to_min_restore_time) {
  const auto& tablet_id = tablet.tablet_id();
  if (master_->snapshot_coordinator().ShouldRetainHiddenTablet(
        tablet, schedule_to_min_restore_time)) {
    VLOG(1) << Format("Tablet $0 retained by snapshots", tablet_id);
    return true;
  }
  if (xcluster_manager_->ShouldRetainHiddenTablet(tablet)) {
    VLOG(1) << Format("Tablet $0 retained by xcluster", tablet_id);
    return true;
  }
  if (CDCSDKShouldRetainHiddenTablet(tablet_id)) {
    VLOG(1) << Format("Tablet $0 retained by CDCSDK", tablet_id);
    return true;
  }

  return false;
}

std::optional<UniverseUuid> CatalogManager::GetUniverseUuidIfExists() const {
  auto l = ClusterConfig()->LockForRead();
  if (!l->pb.has_universe_uuid()) {
    return std::nullopt;
  }
  auto universe_uuid_res = UniverseUuid::FromString(l->pb.universe_uuid());
  if (!universe_uuid_res.ok()) {
    LOG(WARNING) << "Failed to parse universe UUID: " << universe_uuid_res.status();
    return std::nullopt;
  }

  return *universe_uuid_res;
}

Result<std::vector<CatalogManager::StatefulServiceStatus>>
CatalogManager::GetStatefulServicesStatus() const {
  std::vector<CatalogManager::StatefulServiceStatus> result;
  std::vector<TableInfoPtr> tables_hosting_services;

  {
    SharedLock lock(mutex_);
    for (const auto& table_info : tables_->GetAllTables()) {
      if (!table_info->GetHostedStatefulServices().empty()) {
        tables_hosting_services.emplace_back(table_info);
      }
    }
  }

  for (const auto& table_info : tables_hosting_services) {
    const auto services = table_info->GetHostedStatefulServices();
    if (services.empty()) {
      continue;
    }
    for (const auto& service_kind : services) {
      CatalogManager::StatefulServiceStatus service_status;
      RSTATUS_DCHECK(
          StatefulServiceKind_IsValid(service_kind), IllegalState,
          Format("Unknown service kind $0", service_kind));
      service_status.service_name = StatefulServiceKind_Name((StatefulServiceKind)service_kind);

      service_status.service_table_id = table_info->id();
      auto tablets = VERIFY_RESULT(table_info->GetTablets());
      if (!tablets.empty()) {
        const auto tablet = tablets.front();
        service_status.service_tablet_id = tablet->tablet_id();
        auto leader_result = tablet->GetLeader();
        if (leader_result.ok()) {
          service_status.hosting_node = leader_result.get();
        } else {
          VLOG(1) << Format(
              "Failed to get leader for Stateful Service $0: $1", service_status.service_name,
              leader_result.status());
        }
      }

      result.emplace_back(std::move(service_status));
    }
  }

  return result;
}

InitialSysCatalogSnapshotWriter& CatalogManager::AllocateAndGetInitialSysCatalogSnapshotWriter() {
  initial_snapshot_writer_ = std::make_unique<InitialSysCatalogSnapshotWriter>();
  return *initial_snapshot_writer_;
}

Result<std::vector<SysCatalogEntryDumpPB>> CatalogManager::FetchFromSysCatalog(
    SysRowEntryType type, const std::string& item_id_filter) {
  SCHECK_NOTNULL(sys_catalog_);
  SCHECK_NOTNULL(tablet_peer());
  auto tablet = VERIFY_RESULT(tablet_peer()->shared_tablet());

  std::vector<SysCatalogEntryDumpPB> result;

  RETURN_NOT_OK(EnumerateSysCatalog(
      tablet.get(), schema(), type,
      [&item_id_filter, &result, &type](const Slice& id, const Slice& data) -> Status {
        if (!item_id_filter.empty() && item_id_filter != id.ToString()) {
          return Status::OK();
        }

        auto entry_pb = VERIFY_RESULT(SliceToCatalogEntityPB(type, data));
        auto& entry = result.emplace_back();
        entry.set_entry_type(type);
        entry.set_entity_id(id.ToString());
        entry.set_pb_debug_string(entry_pb->DebugString());

        return Status::OK();
      }));

  return result;
}

Status CatalogManager::WriteToSysCatalog(
    SysRowEntryType type, const std::string& item_id, const std::string& debug_string,
    QLWriteRequestPB::QLStmtType op_type) {
  auto pb = VERIFY_RESULT(DebugStringToCatalogEntityPB(type, debug_string));
  LOG_WITH_FUNC(WARNING) << "Updating Sys Catalog. OpType: "
                         << QLWriteRequestPB::QLStmtType_Name(op_type)
                         << ", EntryType: " << SysRowEntryType_Name(type)
                         << ", EntryId: " << item_id << ", EntryData: " << pb->DebugString();

  SCHECK_NOTNULL(sys_catalog_);

  // We need to lookup the consensus object for the current term because the leader_ready_term_
  // field is only set upon sys catalog load. We cannot use LeaderEpoch either as that is set
  // through the scoped leader shared lock which we cannot when in emergency_repair_mode.
  auto consensus = VERIFY_RESULT(tablet_peer()->GetConsensus());
  consensus::ConsensusStatePB consensus_state;
  RETURN_NOT_OK(GetCurrentConfig(&consensus_state));

  return sys_catalog_->ForceWrite(
      type, item_id, *pb.get(), op_type, consensus_state.current_term());
}

Status CatalogManager::DumpSysCatalogEntries(
    const DumpSysCatalogEntriesRequestPB* req, DumpSysCatalogEntriesResponsePB* resp,
    rpc::RpcContext* rpc) {
  LOG_WITH_FUNC(INFO) << req->ShortDebugString() << ", from: " << RequestorString(rpc);
  SCHECK_PB_FIELDS_NOT_EMPTY(*req, entry_type);

  auto entries = VERIFY_RESULT(FetchFromSysCatalog(req->entry_type(), req->entity_id_filter()));
  for (auto& entry : entries) {
    *resp->add_entries() = std::move(entry);
  }

  return Status::OK();
}

Status CatalogManager::WriteSysCatalogEntry(
    const WriteSysCatalogEntryRequestPB* req, WriteSysCatalogEntryResponsePB* resp,
    rpc::RpcContext* rpc) {
  LOG_WITH_FUNC(INFO) << req->ShortDebugString() << ", from: " << RequestorString(rpc);
  SCHECK_PB_FIELDS_NOT_EMPTY(*req, entry_type);
  SCHECK_PB_FIELDS_SET(*req, op_type);
  SCHECK(
      FLAGS_emergency_repair_mode, IllegalState,
      "Updating sys_catalog is only allowed in emergency repair mode");

  auto statement_type = VERIFY_RESULT(ToQLStmtType(req->op_type()));
  return WriteToSysCatalog(
      req->entry_type(), req->entity_id(), req->pb_debug_string(), statement_type);
}

Result<TablegroupId> CatalogManager::GetTablegroupId(const TableId& table_id) {
  SharedLock lock(mutex_);
  const auto* tablegroup = tablegroup_manager_->FindByTable(table_id);
  SCHECK_FORMAT(tablegroup, NotFound, "No tablegroup found for table: $0", table_id);
  return tablegroup->id();
}

Result<TSDescriptorPtr> CatalogManager::GetClosestLiveTserver(bool* local_ts) const {
  if (local_ts) {
    *local_ts = false;
  }

  ServerRegistrationPB local_registration;
  RETURN_NOT_OK(master_->GetMasterRegistration(&local_registration));

  std::unordered_set<std::string> local_hosts;
  for (const auto& addr : local_registration.private_rpc_addresses()) {
    local_hosts.insert(addr.host());
  }

  const auto& local_cloud_info = local_registration.cloud_info();

  TSDescriptorVector descs;
  master_->ts_manager()->GetAllLiveDescriptorsInCluster(&descs, VERIFY_RESULT(placement_uuid()));

  auto best_score = CatalogManagerUtil::CloudInfoSimilarity::NO_MATCH;
  TSDescriptorPtr best_tserver;
  for (const auto& desc : descs) {
    const auto& ts_info = desc->GetTSInformationPB();
    DCHECK(ts_info.has_registration());
    if (!ts_info.has_registration()) {
      continue;
    }

    const auto& ts_cloud_info = ts_info.registration().common().cloud_info();
    auto ts_score = CatalogManagerUtil::ComputeCloudInfoSimilarity(ts_cloud_info, local_cloud_info);
    if (ts_score < best_score) {
      continue;
    }

    if (ts_score == CatalogManagerUtil::CloudInfoSimilarity::ZONE_MATCH) {
      // If this tserver is on the same node as master pick it.
      for (const auto& addr : ts_info.registration().common().private_rpc_addresses()) {
        if (local_hosts.contains(addr.host())) {
          if (local_ts) {
            *local_ts = true;
          }
          return desc;
        }
      }
    }

    best_score = ts_score;
    best_tserver = desc;
  }

  SCHECK(best_tserver, NotFound, "Couldn't find a live tablet server to connect to");

  return best_tserver;
}

Result<TSDescriptorPtr> CatalogManager::LookupTSByUUID(const TabletServerId& tserver_uuid) {
  return master_->ts_manager()->LookupTSByUUID(tserver_uuid);
}

bool CatalogManager::SkipCatalogVersionChecks() {
  auto skip = ysql_manager_->IsMajorUpgradeInProgress() || !ysql_manager_->IsInitDbDone();
  if (skip) {
    VLOG(1) << "Skipping catalog version checks. Major upgrade in progress: "
        << ysql_manager_->IsMajorUpgradeInProgress() << ", Init db done: "
        << ysql_manager_->IsInitDbDone();
  }

  return skip;
}

void CatalogManager::RemoveNamespaceFromMaps(
    YQLDatabase db_type, const NamespaceId& ns_id, const NamespaceName& ns_name) {
  if (db_type == YQL_DATABASE_PGSQL && ysql_manager_->IsMajorUpgradeInProgress()) {
    LOG(DFATAL)
        << "Removing YSQL namespace from maps while major upgrade is in progress is not allowed: "
        << ns_id;
    return;
  }

  LockGuard lock(mutex_);
  if (namespace_names_mapper_[db_type].erase(ns_name) < 1) {
    LOG(DFATAL) << Format("Could not remove namespace from names map, id=$1", ns_id);
  }
  if (namespace_ids_map_.erase(ns_id) < 1) {
    LOG(DFATAL) << Format("Could not remove namespace from ids map, id=$1", ns_id);
  }
}

void CatalogManager::ReleaseNamespaceNameIfOwned(const scoped_refptr<NamespaceInfo>& ns) {
  LockGuard lock(mutex_);
  auto& names = namespace_names_mapper_[ns->database_type()];
  auto it = names.find(ns->name());
  if (it == names.end()) {
    LOG(WARNING) << "Namespace name " << ns->name() << " (id " << ns->id()
                 << ") was already absent from the by-name map";
    return;
  }
  if (it->second->id() != ns->id()) {
    LOG(WARNING) << Format(
        "While removing namespace of type $0 with id $1 and name $2 found a different namespace "
        "in the names map under the same name, with id $3",
        YQLDatabase_Name(ns->database_type()), ns->id(), ns->name(), it->second->id());
    return;
  }
  names.erase(it);
}

Status CatalogManager::RegisterFlagCallbacks() {
  if (!flag_callbacks_.empty()) {
    return Status::OK();
  }
  flag_callbacks_.emplace_back(VERIFY_RESULT(RegisterFlagUpdateCallback(
      &FLAGS_enable_tablespace_based_transaction_placement,
      Format(
          "CatalogManager($0): Increment transaction tables version when "
          "enable_tablespace_based_transaction_placement enabled.",
          static_cast<void*>(this)),
      [this] {
        if (!transaction_tables_config_.get()) {
          // This happens if callback is called during startup. Safe to just skip since in this
          // case the autoflag wasn't promoted -- it was already set from the start.
          return;
        }
        Status status = background_tasks_thread_pool_->SubmitFunc(
            [this] {
              auto status = IncrementTransactionTablesVersion();
              if (!status.ok()) {
                LOG(DFATAL)
                    << "Failed to increment transaction tables version, tablespace-based "
                       "transaction placement may not be available until next increment or "
                       "restart: " << status;
              }
            });
        if (!status.ok()) {
          LOG(DFATAL)
              << "Failed to schedule task to increment transaction tables version, "
                 "tablespace-based transaction placement may not be available until next increment "
                 "or restart: " << status;
        }
      })));
  return Status::OK();
}

namespace {

void PopulateTabletMetadata(
    const std::string& namespace_name, TSManager* ts_manager,
    const scoped_refptr<TableInfo>& table, const TabletInfoPtr& tablet,
    tablet::TabletStatusPB* tablet_metadata, bool tablet_id_only) {
  // Set required TabletStatusPB fields first so that when tablet_id_only is true we can return.
  tablet_metadata->set_tablet_id(tablet->tablet_id());
  tablet_metadata->set_table_name(table->name());
  tablet_metadata->set_table_id(table->id());
  tablet_metadata->set_last_status("");
  if (tablet_id_only) {
    return;
  }
  tablet_metadata->set_namespace_name(namespace_name);

  {
    auto table_lock = table->LockForRead();
    tablet_metadata->set_table_type(table_lock->pb.table_type());

    // Set table distribution info (hash vs range partitioning)
    tablet_metadata->set_is_hash_partitioned(dockv::PartitionSchema::IsHashPartitioning(
        table_lock->pb.partition_schema()));

    if (auto pg_table_oid = table_lock->GetPgTableOid(table->id()); pg_table_oid.ok()) {
      tablet_metadata->set_pg_table_oid(*pg_table_oid);
    }
  }

  std::string leader_address;
  auto replica_locations = tablet->GetReplicaLocations();
  for (const auto& [ts_uuid, replica] : *replica_locations) {
    auto ts_desc_result = ts_manager->LookupTSByUUID(ts_uuid);

    if (!ts_desc_result.ok()) {
      continue;
    }

    auto ts_desc = *ts_desc_result;
    const auto& registration = ts_desc->GetRegistration();
    std::string host;

    // Use private RPC address if available, otherwise use broadcast address.
    // Keeping the same logic as yb_servers().
    if (registration.private_rpc_addresses_size() > 0) {
      host = registration.private_rpc_addresses(0).host();
    } else if (registration.broadcast_addresses_size() > 0) {
      host = registration.broadcast_addresses(0).host();
    }

    if (!host.empty()) {
      const auto server_address = Format("$0:$1", host, registration.pg_port());

      if (replica.role == PeerRole::LEADER) {
        leader_address = server_address;
      } else {
        tablet_metadata->add_replicas(server_address);
      }
    }
  }

  // Add leader as the last replica
  if (!leader_address.empty()) {
    tablet_metadata->add_replicas(leader_address);
  }

  auto tablet_lock = tablet->LockForRead();
  tablet_metadata->set_tablet_state(SysTabletsEntryPB::State_Name(tablet_lock->pb.state()));
  if (tablet_lock->pb.has_partition()) {
    const auto& partition = tablet_lock->pb.partition();
    tablet_metadata->mutable_partition()->set_partition_key_start(
        partition.partition_key_start());
    tablet_metadata->mutable_partition()->set_partition_key_end(
        partition.partition_key_end());
  }

  // Leader SST/WAL sizes from heartbeat-cached drive info (same source as GetTableDiskSize).
  // Missing leader drive info leaves size fields unset so YSQL can omit tablet_attrs keys.
  auto drive_info_result = tablet->GetLeaderReplicaDriveInfo();
  if (drive_info_result.ok()) {
    const auto& drive_info = *drive_info_result;
    tablet_metadata->set_sst_files_disk_size(drive_info.sst_files_size);
    tablet_metadata->set_wal_files_disk_size(drive_info.wal_files_size);
    tablet_metadata->set_uncompressed_sst_files_disk_size(drive_info.uncompressed_sst_file_size);
    tablet_metadata->set_total_on_disk_size(drive_info.total_size);
    if (drive_info.vector_index_size > 0) {
      tablet_metadata->set_vector_index_disk_size(drive_info.vector_index_size);
    }
  }
}

}  // namespace

Status CatalogManager::GetTabletsMetadata(
    const GetTabletsMetadataRequestPB* req, GetTabletsMetadataResponsePB* resp) {

  // table_id and partition_key must both be present or both absent.
  DCHECK_EQ(req->has_table_id(), req->has_partition_key());

  // If table_id and partition_key are specified, use binary search to find the single tablet
  if (req->has_table_id() && req->has_partition_key()) {
    auto table = VERIFY_RESULT(FindTableById(req->table_id()));
    const std::string& partition_key = req->partition_key();

    // Get tablet containing this partition key using existing binary search
    auto tablets = VERIFY_RESULT(table->GetTabletsInRange(
        partition_key, partition_key, /* max_returned_locations */ 1));

    RSTATUS_DCHECK(!tablets.empty(), NotFound, "No tablet found for partition key");

    // Verify the tablet actually contains the partition key
    const auto& tablet = tablets[0];
    {
      auto lock = tablet->LockForRead();
      const auto& partition = lock->pb.partition();
      RSTATUS_DCHECK(
          partition.partition_key_end().empty() || partition_key < partition.partition_key_end(),
          NotFound, "No tablet found for partition key");
    }

    PopulateTabletMetadata(
        GetNamespaceName(table->namespace_id()), master_->ts_manager(),
        table, tablet, resp->add_tablet_metadatas(), /* tablet_id_only= */ true);
    return Status::OK();
  }

  // Return one row per physical tablet.
  auto tablets = GetTablets();

  for (const auto& tablet : tablets) {
    auto table = tablet->table();
    if (!table) {
      VLOG(1) << "Skipping tablet " << tablet->id() << " with no associated table";
      continue;
    }
    PopulateTabletMetadata(
        GetNamespaceName(table->namespace_id()), master_->ts_manager(),
        table, tablet, resp->add_tablet_metadatas(), /* tablet_id_only= */ false);
  }

  return Status::OK();
}

Status CatalogManager::SubmitBackgroundTask(const std::function<void()>& func) {
  return background_tasks_thread_pool_->SubmitFunc(func);
}

} // namespace yb::master
