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
//

#include "yb/common/common_flags.h"
#include "yb/util/debug.h"
#include "yb/util/flags.h"
#include "yb/util/flag_validators.h"
#include "yb/util/size_literals.h"

using namespace yb::size_literals;

// Note that this is used by the client or master only, not by tserver.
DEFINE_RUNTIME_int32(yb_num_shards_per_tserver, kAutoDetectNumShardsPerTServer,
    "The default number of shards per table per tablet server when a table is created. If the "
    "value is -1, the system automatically determines an appropriate value based on the number of "
    "CPU cores; it is determined to 1 if enable_automatic_tablet_splitting is set to true.");

DEFINE_RUNTIME_int32(ysql_num_shards_per_tserver, kAutoDetectNumShardsPerTServer,
    "The default number of shards per YSQL table per tablet server when a table is created. If the "
    "value is -1, the system automatically determines an appropriate value based on the number of "
    "CPU cores; it is determined to 1 if enable_automatic_tablet_splitting is set to true.");

DEFINE_UNKNOWN_bool(ysql_disable_index_backfill, false,
    "A kill switch to disable multi-stage backfill for YSQL indexes.");
TAG_FLAG(ysql_disable_index_backfill, hidden);
TAG_FLAG(ysql_disable_index_backfill, advanced);

DEPRECATE_FLAG(bool, enable_pg_savepoints, "04_2024");
DEPRECATE_FLAG(bool, ysql_yb_disable_ddl_transaction_block_for_read_committed, "09_2026");

// pggate packs inserted rows with this version too.
DEFINE_RUNTIME_AUTO_bool(ysql_use_packed_row_v2, kExternal, false, true,
    "Whether to use packed row V2 when row packing is enabled.");

DEFINE_RUNTIME_AUTO_bool(enable_automatic_tablet_splitting, kExternal, false, true,
    "If false, disables automatic tablet splitting driven from the yb-master side, and in this "
    "case the value of tserver's ysql_num_tablets is recommended to be set to -1.");

DEFINE_UNKNOWN_bool(log_ysql_catalog_versions, false,
    "Log YSQL catalog events. For debugging purposes.");
TAG_FLAG(log_ysql_catalog_versions, hidden);

DEPRECATE_FLAG(bool, disable_hybrid_scan, "11_2022");

DEFINE_NON_RUNTIME_bool(enable_wait_queues, true,
    "If true, enable wait queues that help provide Wait-on-Conflict behavior during conflict "
    "resolution whenever required. Enabling this flag enables deadlock detection as well.");
TAG_FLAG(enable_wait_queues, advanced);

DEPRECATE_FLAG(bool, enable_deadlock_detection, "09_2023");

DEFINE_NON_RUNTIME_bool(disable_deadlock_detection, false,
    "If true, disables deadlock detection. This can be used in conjunction with enable_wait_queues "
    "in case it is desirable to disable deadlock detection with wait queues enabled. This should "
    "only be done if the db operator can guarantee that deadlocks will be fully avoided by the "
    "app layer, and is not recommended for most use cases.");
TAG_FLAG(disable_deadlock_detection, advanced);
TAG_FLAG(disable_deadlock_detection, hidden);

DEFINE_RUNTIME_PG_FLAG(bool, yb_ddl_rollback_enabled, true,
    "If true, upon failure of a YSQL DDL transaction that affects the DocDB syscatalog, the "
    "YB-Master will rollback the changes made to the DocDB syscatalog.");

// Per-database catalog version mode is now mandatory; the legacy shared / global catalog version
// mode is no longer supported. The flag is kept (as deprecated) so that existing deployments and
// tooling that pass it explicitly continue to start.
DEPRECATE_FLAG(bool, ysql_enable_db_catalog_version_mode, "04_2026");

DEFINE_test_flag(bool, ysql_enable_db_logical_client_version_mode, true,
    "Enable the per database logical client version mode, a DDL statement that only "
    "affects the current database will only increment catalog version for "
    "the current database.");

DEFINE_RUNTIME_uint32(wait_for_ysql_backends_catalog_version_client_master_rpc_margin_ms, 5000,
    "For a WaitForYsqlBackendsCatalogVersion client-to-master RPC, the amount of time to reserve"
    " out of the RPC timeout to respond back to client. If margin is zero, client will determine"
    " timeout without receiving response from master. Margin should be set high enough to cover"
    " processing and RPC time for the response. It should be lower than"
    " wait_for_ysql_backends_catalog_version_client_master_rpc_timeout_ms.");
TAG_FLAG(wait_for_ysql_backends_catalog_version_client_master_rpc_margin_ms, advanced);

DEFINE_NON_RUNTIME_uint32(master_ts_ysql_catalog_lease_ms, 10000, // 10s
    "Lease period between master and tserver that guarantees YSQL system catalog is not stale."
    " Must be higher than --heartbeat_interval_ms, preferably many times higher.");
TAG_FLAG(master_ts_ysql_catalog_lease_ms, advanced);
TAG_FLAG(master_ts_ysql_catalog_lease_ms, hidden);

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_colocated_tables_with_tablespaces,
    kExternal, false, true,
    "Place a colocated table or index that is created with a tablespace in an implicit tablegroup "
    "of that tablespace, so that the tablespace decides the placement of its colocation tablet. "
    "If false, a colocated table created with a tablespace stays in the default implicit "
    "tablegroup of the database, where the tablespace does not affect its placement, and a "
    "tablespace on an index of a colocated table is refused.");

// Replaced by the AutoFlag above.
DEPRECATE_FLAG(bool, ysql_enable_colocated_tables_with_tablespaces, "11_2026");

DEFINE_NON_RUNTIME_bool(ysql_enable_pg_per_database_oid_allocator, true,
    "If true, enable per-database PG new object identifier allocator.");
TAG_FLAG(ysql_enable_pg_per_database_oid_allocator, advanced);
TAG_FLAG(ysql_enable_pg_per_database_oid_allocator, hidden);

DEFINE_RUNTIME_int32(ysql_clone_pg_schema_rpc_timeout_ms, 10 * 60 * 1000,  // 10 min.
    "Timeout used by the master when attempting to clone PG Schema objects using an async task to "
    "tserver");
TAG_FLAG(ysql_clone_pg_schema_rpc_timeout_ms, advanced);

DEFINE_RUNTIME_AUTO_bool(yb_enable_cdc_consistent_snapshot_streams, kLocalPersisted, false, true,
    "Enable support for CDC Consistent Snapshot Streams");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_replication_slot_consumption,
    kLocalPersisted, false, true,
    "Enable consumption of changes via replication slots."
    "Requires yb_enable_replication_commands to be true.");

DEFINE_RUNTIME_PG_PREVIEW_FLAG(bool, yb_enable_consistent_replication_from_hash_range, false,
    "Enable consumption of consistent changes via replication slots from "
    "a hash range of a table.");

DEFINE_RUNTIME_PG_PREVIEW_FLAG(bool, yb_enable_replication_slot_exclusive_lock, false,
    "Acquire a cluster-wide exclusive advisory lock while a replication slot is "
    "in use so that only one consumer can use it at a time across the universe.");

DEFINE_test_flag(bool, cdcsdk_enable_publication_scoped_replication_slots, false,
    "When enabled, a replication slot can be bound to a publication, and it then retains "
    "resources only for the tables of that publication instead of all the tables of the "
    "database.");

DEFINE_RUNTIME_PG_FLAG(int32, yb_replication_slot_wait_max_retries, 0,
    "Maximum number of advisory-lock RPC timeout retries for "
    "DROP_REPLICATION_SLOT ... WAIT before giving up with an error. "
    "0 (default) retries indefinitely.");

DEFINE_NON_RUNTIME_bool(ysql_yb_enable_implicit_dynamic_tables_logical_replication, true,
    "When set to true, modifications to publication will be reflected implicitly. "
    "This replaces the previous mechanism of periodic publication refresh with PG "
    "like semantics for dynamic tables");

DEFINE_RUNTIME_bool(enable_table_rewrite_for_cdcsdk_table, true,
    "When set, CDC will not block DDLs causing table rewrites. Also records from the re-written "
    "tablets will be streamed by CDC after finishing the streaming of data from older tablets.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_replication_slot_transactional_ddl,
    kLocalPersisted, false, true,
    "When set, logical replication with transactional DDL support is enabled.");

DEFINE_NON_RUNTIME_bool(TEST_hide_details_for_pg_regress, false,
    "For pg_regress tests, alter error messages that contain unstable items such as ybctid, oids, "
    "and catalog version numbers to hide such details or omit the message entirely.");
TAG_FLAG(TEST_hide_details_for_pg_regress, hidden);

DEFINE_NON_RUNTIME_uint32(max_replication_slots, 10,
     "Controls the maximum number of replication slots that are allowed to exist on a cluster. "
     "Must be set on both tserver and master with the same value.");

// The following flags related to the cloud, region and availability zone that an instance is
// started in. These are passed in from whatever provisioning mechanics start the servers. They
// are used for generic placement policies on table creation and tablet load balancing, to
// either constrain data to a certain location (table A should only live in aws.us-west2.a), or to
// define the required level of fault tolerance expected (table B should have N replicas, across
// two regions of AWS and one of GCE).
//
// These are currently for use in a cloud-based deployment, but could be retrofitted to work for
// an on-premise deployment as well, with datacenter, cluster and rack levels, for example.
DEFINE_NON_RUNTIME_string(placement_cloud, "cloud1",
    "The cloud in which this instance is started.");
DEFINE_NON_RUNTIME_string(placement_region, "datacenter1",
    "The cloud region in which this instance is started.");
DEFINE_NON_RUNTIME_string(placement_zone, "rack1",
    "The cloud availability zone in which this instance is started.");

DEFINE_test_flag(bool, check_catalog_version_overflow, false,
    "Check whether received catalog version is unreasonably too big");

DEFINE_RUNTIME_PG_FLAG(bool, yb_enable_invalidation_messages, true,
    "True to enable invalidation messages");
DEFINE_validator(ysql_yb_enable_invalidation_messages,
    FLAG_REQUIRED_BY_FLAG_VALIDATOR(enable_object_locking_for_table_locks));

// Keep in sync with the same definition in ybc_guc.h
#ifdef NDEBUG
constexpr bool kEnableDdlTransactionBlocks = true;
#else
constexpr bool kEnableDdlTransactionBlocks = false;
#endif
DEFINE_NON_RUNTIME_PG_FLAG(bool, yb_ddl_transaction_block_enabled, kEnableDdlTransactionBlocks,
    "If true, DDL operations in YSQL will execute within the active transaction"
    "block instead of their separate transactions. Ensure DDL atomicity is "
    "enabled via ysql_yb_enable_ddl_atomicity_infra and ysql_yb_ddl_rollback_enabled flags.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_ddl_savepoint_infra, kLocalPersisted, false, true,
    "Auto flag that controls whether DDL savepoint support can be safely enabled "
    "during upgrade. Both this flag and ysql_yb_enable_ddl_savepoint_support "
    "must be true to enable the feature.");
DEFINE_NON_RUNTIME_bool(ysql_yb_enable_ddl_savepoint_support, kEnableDdlTransactionBlocks,
    "If true, support for savepoints for DDL statements within a transaction block will be "
    "enabled. This flag only takes effect if ysql_yb_ddl_transaction_block_enabled is set to "
    "true.");
DEFINE_validator(ysql_yb_enable_ddl_savepoint_support,
    FLAG_REQUIRES_FLAG_VALIDATOR(ysql_yb_ddl_transaction_block_enabled));

// Wait-queues: Enabling FLAGS_refresh_waiter_timeout_ms is necessary for maintaining up-to-date
// blocking transaction(s) information at the transaction coordinator/deadlock detector. Else, with
// the current implementation, it could result in true deadlocks not being detected.
//
// For instance, refer issue https://github.com/yugabyte/yugabyte-db/issues/16286
//
// Additionally, enabling this flag serves as a fallback mechanism for deadlock detection as it
// helps maintain updated blocker(s) info at the deadlock detector. Since the feature of supporting
// transaction promotion for geo-partitioned workloads in use of wait-queues and deadlock detection
// is relatively new, it is advisable that we have the flag enabled for now. The value can be
// increased once the feature hardens and the above referred issue is resolved.
DEFINE_RUNTIME_uint64(refresh_waiter_timeout_ms, 30000,
    "The maximum amount of time a waiter transaction waits in the wait-queue "
    "before its callback is invoked. On invocation, the waiter transaction "
    "re-runs conflicts resolution and might enter the wait-queue again with "
    "updated blocker(s) information. Setting the value to 0 disables "
    "automatically re-running conflict resolution due to timeout. It follows "
    "that the waiter callback would only be invoked when a blocker txn commits/ "
    "aborts/gets promoted.");
TAG_FLAG(refresh_waiter_timeout_ms, advanced);
TAG_FLAG(refresh_waiter_timeout_ms, hidden);

// TODO: Cannot be runtime state due to cdc_client...
DEFINE_NON_RUNTIME_int32(master_ts_rpc_timeout_ms, 30 * 1000,  // 30 sec
    "Timeout used for the Master->TS async rpc calls.");
TAG_FLAG(master_ts_rpc_timeout_ms, advanced);

#ifdef NDEBUG
constexpr bool kEnableObjectLockingForTableLocks = kEnableDdlTransactionBlocks;
#else
constexpr bool kEnableObjectLockingForTableLocks = false;
#endif
DEFINE_NON_RUNTIME_bool(enable_object_locking_for_table_locks,
    kEnableObjectLockingForTableLocks,
    "This flag enables the object lock APIs provided by tservers and masters - "
    "AcquireObject(Global)Lock, ReleaseObject(Global)Lock. These APIs are used to "
    "implement pg table locks. Before turning this off on a running cluster, turn "
    "disable_global_object_locks on with a rolling restart: once no node takes global object "
    "locks, every CREATE INDEX waits for all backends to reach its catalog version instead of "
    "waiting for lock holders.");
DEFINE_NON_RUNTIME_bool(disable_global_object_locks, false,
    "When true, transactions on this node take no global object locks, and each DDL runs in a "
    "separate transaction. Locks up to ROW EXCLUSIVE, which reads and writes take, still go to "
    "the local object lock manager, so a DDL on another node that takes global object locks "
    "waits for them. Stronger locks and session locks take no object lock.");
DEFINE_RUNTIME_AUTO_PG_FLAG(bool, enable_object_locking_infra, kLocalPersisted, false, true,
    "DEPRECATED: no-op. Use ysql_yb_enable_global_object_locking_infra.");
// Gates global object locking and what depends on it: DDL-strength and session object locks,
// transactional DDL, and concurrent DDL. A transaction latches it at start. While it is false, or
// while disable_global_object_locks is true, the transaction runs without global object locking:
// its DDLs run in separate DDL transactions and take no object locks, and its requests keep the
// tablets' catalog version check. With enable_object_locking_for_table_locks true, it still takes
// the object locks of its reads and writes (up to ROW EXCLUSIVE) locally, so that DDLs with global
// object locks wait for it (#36572, #37355).
//
// Replaces enable_object_locking_infra, which 2025.2 and 2026.1 already promote. As an AutoFlag
// that starts unpromoted on upgrade, it keeps every transaction without global object locking
// until finalize, i.e. until all nodes run the new binary. So the mixed-mode handling only has to
// deal with transactions with and without global object locking that both come from new binaries.
// This assumes the pre-upgrade cluster has the features off. If they are on, upgraded tservers run
// without global object locking until finalize, while the not-yet-upgraded ones keep using the
// features.
DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_global_object_locking_infra, kLocalPersisted, false,
    true,
    "Auto flag that gates global object locking during upgrade. With this flag and "
    "enable_object_locking_for_table_locks both true, and disable_global_object_locks false, a "
    "transaction runs with global object locking: DDL-strength object locks, transactional DDL "
    "and concurrent DDL. Otherwise, with enable_object_locking_for_table_locks true, it takes "
    "the object locks of its reads and writes (up to ROW EXCLUSIVE) locally, and with it false it "
    "takes no object locks.");

DEFINE_NON_RUNTIME_bool(ysql_yb_pg_partman_use_native_txn_ddl_and_locks,
    kEnableObjectLockingForTableLocks,
    "When this is true and transactional DDL, table level locks, and DDL savepoint support are "
    "all in effect, pg_partman uses those features and advisory locks, which lets it create "
    "default partitions and run undo_partition. Otherwise pg_partman behaves as if this were "
    "false. If ysql_yb_enable_advisory_locks is false, the pg_partman functions that take "
    "advisory locks fail. If partition sets have default partitions, then before turning this "
    "off, or turning off one of those features, move the rows out of those default partitions "
    "with partition_data_time or partition_data_id and drop them. Otherwise run_maintenance skips "
    "those sets, retention included, and rows collect in their default partitions. Once this is "
    "in effect again, run_maintenance fails with \"updated partition constraint for default "
    "partition ... would be violated by some row\" until partition_data_time or partition_data_id "
    "moves those rows out.");

DEFINE_RUNTIME_bool(pg_client_use_shared_memory, !yb::kIsMac,
                    "Use shared memory for executing read and write pg client queries");

DEFINE_NON_RUNTIME_bool(enable_object_lock_fastpath, !yb::kIsMac,
    "Whether to use shared memory fastpath for shared object locks.");

DEFINE_NON_RUNTIME_bool(ysql_enable_concurrent_ddl, true,
    "Takes effect only when enable_object_locking_for_table_locks is true and "
    "disable_global_object_locks is false. When true, DDLs on unrelated objects run "
    "concurrently, and object locks order DDLs on related objects. When false, the DDLs in a "
    "database that increment the catalog version run one at a time, even on unrelated objects. "
    "These do not wait: DDLs that do not increment the catalog version, ANALYZEs from the "
    "auto-analyze service, CREATE DATABASE, and DDLs replayed from a ysql_dump script "
    "(yb_binary_restore). Any other DDL that increments the catalog version of every database, "
    "such as one that changes a shared catalog, waits only for the DDLs in the database it runs "
    "in. Set the same "
    "value on every tserver: a DDL on a tserver where it is true does not wait.");

DEFINE_validator(enable_object_locking_for_table_locks,
    FLAG_REQUIRES_FLAG_VALIDATOR(ysql_yb_ddl_transaction_block_enabled),
    FLAG_REQUIRES_FLAG_VALIDATOR(ysql_yb_enable_invalidation_messages),
    FLAG_REQUIRES_NONZERO_FLAG_VALIDATOR(refresh_waiter_timeout_ms),
    FLAG_REQUIRED_BY_FLAG_VALIDATOR(ysql_yb_ddl_transaction_block_enabled),
    FLAG_DELAYED_COND_VALIDATOR(
        !_value || ::yb::flags_internal::compare_greater_equal(
            FINAL_FLAG_VALUE(master_ts_rpc_timeout_ms),
            FINAL_FLAG_VALUE(refresh_waiter_timeout_ms)),
        "Requires master_ts_rpc_timeout_ms to be >= refresh_waiter_timeout_ms"),
    FLAG_DELAYED_COND_VALIDATOR(
        !_value || !FINAL_FLAG_VALUE(enable_object_lock_fastpath) ||
            FINAL_FLAG_VALUE(pg_client_use_shared_memory),
      "enable_object_lock_fastpath requires pg_client_use_shared_memory to be true"));

DEFINE_validator(pg_client_use_shared_memory,
    FLAG_DELAYED_COND_VALIDATOR(
      _value || !FINAL_FLAG_VALUE(enable_object_lock_fastpath) ||
          !FINAL_FLAG_VALUE(enable_object_locking_for_table_locks),
      "pg_client_use_shared_memory must be true with enable_object_locking_for_table_locks and "
      "enable_object_lock_fastpath on"));

DEFINE_validator(enable_object_lock_fastpath,
    FLAG_DELAYED_COND_VALIDATOR(
      !_value || FINAL_FLAG_VALUE(pg_client_use_shared_memory) ||
          !FINAL_FLAG_VALUE(enable_object_locking_for_table_locks),
      "enable_object_lock_fastpath requires pg_client_use_shared_memory to be true when "
      "enable_object_locking_for_table_locks is on"));

DEFINE_validator(ysql_yb_ddl_transaction_block_enabled,
    FLAG_DELAYED_COND_VALIDATOR(
        (!_value || FINAL_FLAG_VALUE(ysql_yb_ddl_rollback_enabled)),
        "ysql_yb_ddl_rollback_enabled must be enabled"),
    FLAG_REQUIRES_FLAG_VALIDATOR(enable_object_locking_for_table_locks),
    FLAG_REQUIRED_BY_FLAG_VALIDATOR(enable_object_locking_for_table_locks));
DEFINE_validator(refresh_waiter_timeout_ms,
    FLAG_REQUIRED_NONZERO_BY_FLAG_VALIDATOR(enable_object_locking_for_table_locks),
    FLAG_DELAYED_COND_VALIDATOR(
        !FINAL_FLAG_VALUE(enable_object_locking_for_table_locks) ||
        ::yb::flags_internal::compare_less_equal(
            _value, FINAL_FLAG_VALUE(master_ts_rpc_timeout_ms)),
        "Must be <= master_ts_rpc_timeout_ms when enable_object_locking_for_table_locks is true"));

DEFINE_validator(master_ts_rpc_timeout_ms,
    FLAG_DELAYED_COND_VALIDATOR(
        !FINAL_FLAG_VALUE(enable_object_locking_for_table_locks) ||
            ::yb::flags_internal::compare_greater_equal(
                _value, FINAL_FLAG_VALUE(refresh_waiter_timeout_ms)),
        "Must be >= refresh_waiter_timeout_ms when enable_object_locking_for_table_locks is true"));

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_cdcsdk_stream_tables_without_primary_key,
    kLocalPersisted, false, true,
    "When set to true, allows streaming of tables without primary keys for CDCSDK logical "
    "replication streams.");

DEFINE_RUNTIME_PG_PREVIEW_FLAG(bool, yb_cdcsdk_allow_dml_without_pk, false,
    "When set to true, allows UPDATE/DELETE on tables under a publication with "
    "REPLICA IDENTITY DEFAULT or CHANGE that do not have a primary key.");

DEFINE_RUNTIME_AUTO_bool(enable_xcluster_auto_flag_validation, kLocalPersisted, false, true,
    "Enables validation of AutoFlags between the xcluster universes");

// If the cluster is upgraded to a release where --ysql_yb_ddl_rollback_enabled is true by default,
// we do not want to have DDL transaction metadata to be stored persistently before the finalization
// phase of cluster upgrade completes. This is because bad things can happen if we have stored
// transaction metadata persistently and later rollback the upgrade. This auto flag is used for
// this purpose. We can only start to store DDL transaction metadata persistently when both
// --ysql_enable_ddl_atomicity_infra=true and --ysql_yb_ddl_rollback_enabled=true.
DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_ddl_atomicity_infra, kLocalPersisted, false, true,
    "Enables YSQL DDL atomicity");

DEFINE_NON_RUNTIME_string(certs_for_cdc_dir, "",
    "The parent directory of where all certificates for xCluster source universes will "
    "be stored, for when the source and target universes use different certificates. "
    "Place the certificates for each source universe in "
    "<certs_for_cdc_dir>/<source_cluster_uuid>/*.");

DEFINE_NON_RUNTIME_int32(cdc_read_rpc_timeout_ms, 30 * 1000,
    "Timeout used for CDC read rpc calls.  Reads normally occur cross-cluster.");
TAG_FLAG(cdc_read_rpc_timeout_ms, advanced);

// The flag is used both in DocRowwiseIterator and at PG side (needed for Cost Based Optimizer).
// But it is not tagged with kPg as it would be used both for YSQL and YCQL (refer to GH #22371).
DEFINE_NON_RUNTIME_bool(use_fast_backward_scan, true,
    "Use backward scan optimization to build a row in the reverse order for YSQL.");

DEFINE_RUNTIME_bool(ysql_enable_auto_analyze_service, false,
    "Enable the Auto Analyze service which automatically triggers ANALYZE to "
    "update table statistics for tables which have changed more than a "
    "configurable threshold.");
TAG_FLAG(ysql_enable_auto_analyze_service, experimental);

DEFINE_RUNTIME_AUTO_bool(cdc_enable_dynamic_schema_changes, kLocalPersisted, false, true,
    "When set, enables streaming of dynamic schema changes via CDC. The dynamic schema changes "
    "include any changes made to the publications and all the DDLs including those which cause "
    "table rewrites.");

DEFINE_RUNTIME_AUTO_bool(cdcsdk_enable_dynamic_table_addition_with_table_cleanup,
    kLocalPersisted,
    false,
    true,
    "This flag needs to be true in order to support addition of dynamic tables "
    "along with removal of not of interest/expired tables from a CDCSDK "
    "stream.");
TAG_FLAG(cdcsdk_enable_dynamic_table_addition_with_table_cleanup, advanced);

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_update_optimization_infra, kLocalPersisted, false, true,
    "Enables optimizations of YSQL UPDATE queries. This includes "
    "(but not limited to) skipping redundant secondary index updates "
    "and redundant constraint checks.");

DEFINE_RUNTIME_PG_FLAG(bool, yb_skip_redundant_update_ops, true,
    "Enables the comparison of old and new values of columns specified in the "
    "SET clause of YSQL UPDATE queries to skip redundant secondary index "
    "updates and redundant constraint checks.");
TAG_FLAG(ysql_yb_skip_redundant_update_ops, advanced);

DEFINE_RUNTIME_bool(cdc_disable_sending_composite_values, true,
    "When this flag is set to true, cdc service will send null values for columns "
    "of composite types");

DEFINE_RUNTIME_int32(timestamp_history_retention_interval_sec, 900,
    "The time interval in seconds that DocDB history will always retain for. Any "
    "snapshot that has lived shorter than this will not be compacted even if no read "
    "time pin is protecting it (marked as removable).");

DEFINE_RUNTIME_int32(db_history_retention_pin_max_txn_age_sec, 86400,
    "The time interval in seconds that DocDB history will retain for at most. Any "
    "snapshot that is older than this will be removed on compaction even if the snapshot "
    "is protected by a read time pin.");

DEFINE_RUNTIME_bool(enable_db_history_retention_pins, true,
    "Enables the dynamic per-database history retention pin feature. When disabled, tservers "
    "stop reporting per-database read-time snapshot pins in the heartbeat and stop applying "
    "the cluster-global pin to the history retention cutoff, and history retention falls back "
    "to only using the fixed history retention window.");

DEFINE_RUNTIME_int32(db_history_retention_pin_min_txn_age_sec, 300,
    "The minimal time a transaction is alive for before its read time is reported "
    "as a per-database history retention pin in the tserver heartbeat to master, used to reduce "
    "sending irrelevant pins that are protected by the history retention window. This "
    "value must be less than timestamp_history_retention_interval_sec to prevent "
    "snapshot too old errors.");

DEFINE_RUNTIME_AUTO_PG_FLAG(bool, yb_enable_listen_notify, kLocalPersisted, false, true,
    "Enable YSQL LISTEN/NOTIFY.");
DEFINE_RUNTIME_PG_FLAG(int32, yb_test_notify_queue_max_pages, 0,
    "When positive, artificially limits the NOTIFY queue to this many pages for testing.");
DEFINE_RUNTIME_AUTO_bool(ysql_enable_auto_analyze_infra, kLocalPersisted, false, true,
    "Enable the infra required for Auto Analyze");

DEFINE_RUNTIME_bool(ysql_enable_auto_analyze, false,
    "Enable Auto Analyze to automatically trigger ANALYZE for updating table statistics of tables "
    "which have changed more than a configurable threshold.");

DEFINE_NON_RUNTIME_bool(enable_qos, false, "Enable the QoS feature.");

DEFINE_NON_RUNTIME_bool(is_yb_managed, false,
  "If true instance is running in a YugabyteDB managed environment (YBM)");

DEFINE_RUNTIME_AUTO_bool(enforce_xcluster_guarded_lease, kLocalPersisted, false, true,
    "Should the xCluster-guarded information lease be enforced?  If so, the xCluster role for a "
    "namespace will be reported as UNAVAILABLE if the TServer does not have a current lease.");

DEFINE_RUNTIME_bool(enable_persistence_gate, true,
    "Whether to refuse YSQL writes and commits whose persisting xCluster has stopped.  Also aborts "
    "pending transactions whose commits would likewise be refused.  Takes effect only once "
    "enforce_xcluster_guarded_lease is on.");
TAG_FLAG(enable_persistence_gate, advanced);
TAG_FLAG(enable_persistence_gate, hidden);

DEFINE_RUNTIME_uint64(cdc_intent_retention_ms, 8 * 3600 * 1000,
    "Maximum downtime allowed for a CDC client, in milliseconds, to retain transaction intents "
    "A successful GetChanges poll refreshes a tablet-stream's active time. If no successful "
    "poll occurs within this period, the tablet-stream is considered expired and its CDC "
    "checkpoint no longer prevents garbage collection of unconsumed transaction intents. "
    "Must be no larger than cdc_wal_retention_time_secs * 1000, and at least "
    "update_min_cdc_indices_interval_secs * 1000, "
    "update_min_cdc_indices_master_interval_secs * 1000 and "
    "cdcsdk_retention_barrier_no_revision_interval_secs * 1000.");
TAG_FLAG(cdc_intent_retention_ms, advanced);

DEFINE_RUNTIME_uint32(cdc_wal_retention_time_secs, 8 * 3600,
    "WAL retention time in seconds to be used for tables which have a xCluster, "
    "or CDCSDK outbound stream. NOTE: Must be at least cdc_intent_retention_ms (in seconds).");

DEFINE_RUNTIME_int32(update_min_cdc_indices_interval_secs, 60,
    "How often to read cdc_state table to get the minimum applied index for each tablet "
    "across all streams. This information is used to correctly keep log files that "
    "contain unapplied entries. This is also the rate at which a tablet's minimum "
    "replicated index across all streams is sent to the other peers in the configuration. "
    "If flag enable_log_retention_by_op_idx is disabled, this flag has no effect. "
    "Must be no larger than cdc_intent_retention_ms (in seconds), and smaller than "
    "cdc_min_replicated_index_considered_stale_secs.");

DEFINE_RUNTIME_int32(update_min_cdc_indices_master_interval_secs, 300 /* 5 minutes */,
    "How often to read cdc_state table on master and move the retention barriers for the sys "
    "catalog tablet. Must be no larger than cdc_intent_retention_ms (in seconds), and smaller "
    "than cdc_min_replicated_index_considered_stale_secs_master.");

DEFINE_UNKNOWN_int32(cdc_min_replicated_index_considered_stale_secs, 1800,
    "If cdc_min_replicated_index hasn't been replicated in this amount of time, we reset its"
    "value to max int64 to avoid retaining any logs. Must be larger than "
    "update_min_cdc_indices_interval_secs.");

DEFINE_RUNTIME_int32(cdc_min_replicated_index_considered_stale_secs_master, 14400 /* 4 hours */,
    "Same as cdc_min_replicated_index_considered_stale_secs but applied to the sys catalog tablet "
    "on master. A higher default (4 hours) prevents premature reset of retention barriers on "
    "master followers that receive less frequent barrier updates. Must be larger than "
    "update_min_cdc_indices_master_interval_secs.");

DEFINE_RUNTIME_uint32(cdcsdk_retention_barrier_no_revision_interval_secs, 120,
    "Duration for which CDCSDK retention barriers cannot be revised from the "
    "cdcsdk_block_barrier_revision_start_time. Must be no larger than cdc_intent_retention_ms "
    "(in seconds).");

DEFINE_validator(cdc_intent_retention_ms,
    FLAG_DELAYED_COND_VALIDATOR(
        _value <= static_cast<uint64_t>(FINAL_FLAG_VALUE(cdc_wal_retention_time_secs)) * 1000,
        "Must be no larger than cdc_wal_retention_time_secs * 1000"),
    FLAG_DELAYED_COND_VALIDATOR(
        static_cast<int64_t>(_value) >=
            FINAL_FLAG_VALUE(update_min_cdc_indices_interval_secs) * 1000LL,
        "Must be at least update_min_cdc_indices_interval_secs * 1000"),
    FLAG_DELAYED_COND_VALIDATOR(
        static_cast<int64_t>(_value) >=
            FINAL_FLAG_VALUE(update_min_cdc_indices_master_interval_secs) * 1000LL,
        "Must be at least update_min_cdc_indices_master_interval_secs * 1000"),
    FLAG_DELAYED_COND_VALIDATOR(
        _value >=
            static_cast<uint64_t>(
                FINAL_FLAG_VALUE(cdcsdk_retention_barrier_no_revision_interval_secs)) * 1000,
        "Must be at least cdcsdk_retention_barrier_no_revision_interval_secs * 1000"));

DEFINE_validator(update_min_cdc_indices_interval_secs,
    FLAG_DELAYED_COND_VALIDATOR(
        _value * 1000LL <= static_cast<int64_t>(FINAL_FLAG_VALUE(cdc_intent_retention_ms)),
        "Must be no larger than cdc_intent_retention_ms (in seconds)"),
    FLAG_DELAYED_COND_VALIDATOR(
        _value < FINAL_FLAG_VALUE(cdc_min_replicated_index_considered_stale_secs),
        "Must be smaller than cdc_min_replicated_index_considered_stale_secs"));

DEFINE_validator(update_min_cdc_indices_master_interval_secs,
    FLAG_DELAYED_COND_VALIDATOR(
        _value * 1000LL <= static_cast<int64_t>(FINAL_FLAG_VALUE(cdc_intent_retention_ms)),
        "Must be no larger than cdc_intent_retention_ms (in seconds)"),
    FLAG_DELAYED_COND_VALIDATOR(
        _value < FINAL_FLAG_VALUE(cdc_min_replicated_index_considered_stale_secs_master),
        "Must be smaller than cdc_min_replicated_index_considered_stale_secs_master"));

DEFINE_validator(cdc_min_replicated_index_considered_stale_secs,
    FLAG_DELAYED_COND_VALIDATOR(
        _value > FINAL_FLAG_VALUE(update_min_cdc_indices_interval_secs),
        "Must be larger than update_min_cdc_indices_interval_secs"));

DEFINE_validator(cdc_min_replicated_index_considered_stale_secs_master,
    FLAG_DELAYED_COND_VALIDATOR(
        _value > FINAL_FLAG_VALUE(update_min_cdc_indices_master_interval_secs),
        "Must be larger than update_min_cdc_indices_master_interval_secs"));

DEFINE_validator(cdcsdk_retention_barrier_no_revision_interval_secs,
    FLAG_DELAYED_COND_VALIDATOR(
        static_cast<uint64_t>(_value) * 1000 <= FINAL_FLAG_VALUE(cdc_intent_retention_ms),
        "Must be no larger than cdc_intent_retention_ms (in seconds)"));

DEFINE_validator(cdc_wal_retention_time_secs,
    FLAG_DELAYED_COND_VALIDATOR(
        FINAL_FLAG_VALUE(cdc_intent_retention_ms) <= static_cast<uint64_t>(_value) * 1000,
        "Must be at least cdc_intent_retention_ms (in seconds)"));

namespace yb {

void InitCommonFlags() {
  // Note! Autoflags are in non-promoted state (are set to the initial value) during execution of
  // this function. Be very careful in manipulations with such flags.
}

bool IsPersistenceGateEnforced() {
  return FLAGS_enable_persistence_gate && FLAGS_enforce_xcluster_guarded_lease;
}

} // namespace yb
