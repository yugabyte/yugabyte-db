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

#include "yb/tserver/ts_tablet_manager.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <boost/container/static_vector.hpp>
#include <boost/none.hpp>

#include "yb/ash/wait_state.h"

#include "yb/cdc/cdc_service.h"

#include "yb/client/client.h"
#include "yb/client/meta_data_cache.h"
#include "yb/client/transaction_manager.h"

#include "yb/common/common_flags.h"
#include "yb/common/common_util.h"
#include "yb/common/constants.h"
#include "yb/common/entity_ids.h"
#include "yb/common/snapshot.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus_meta.h"
#include "yb/consensus/consensus_util.h"
#include "yb/consensus/log.h"
#include "yb/consensus/metadata.pb.h"
#include "yb/consensus/multi_raft_batcher.h"
#include "yb/consensus/opid_util.h"
#include "yb/consensus/quorum_util.h"
#include "yb/consensus/raft_consensus.h"
#include "yb/consensus/retryable_requests.h"
#include "yb/consensus/state_change_context.h"

#include "yb/docdb/docdb_rocksdb_util.h"
#include "yb/docdb/docdb_util.h"

#include "yb/fs/fs_manager.h"

#include "yb/gutil/bind.h"

#include "yb/hnsw/hnsw_block_cache.h"

#include "yb/master/master_defaults.h"
#include "yb/master/master_heartbeat.pb.h"
#include "yb/master/sys_catalog.h"

#include "yb/qlexpr/index.h"

#include "yb/rocksdb/util/task_metrics.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/poller.h"

#include "yb/tablet/metadata.pb.h"
#include "yb/tablet/operations/clone_operation.h"
#include "yb/tablet/operations/split_operation.h"
#include "yb/tablet/persistence_gate.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_bootstrap_if.h"
#include "yb/tablet/tablet_fwd.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_options.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/tablet_snapshots.h"
#include "yb/tablet/tablet_vector_indexes.h"

#include "yb/tablet/tablet_types.pb.h"

#include "yb/tserver/full_compaction_manager.h"
#include "yb/tserver/heartbeater.h"
#include "yb/tserver/remote_bootstrap_client.h"
#include "yb/tserver/remote_bootstrap_session.h"
#include "yb/tserver/remote_snapshot_transfer_client.h"
#include "yb/tserver/tablet_flusher.h"
#include "yb/tserver/tablet_limits.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/tier_migration_reconciler.h"
#include "yb/tserver/tserver_cgroup_manager.h"
#include "yb/tserver/tablet_validator.h"
#include "yb/tserver/tserver.pb.h"
#include "yb/tserver/tserver_admin.pb.h"
#include "yb/tserver/tserver_error.h"
#include "yb/tserver/tserver_xcluster_context_if.h"

#include "yb/util/atomic.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/cgroups.h"
#include "yb/util/debug-util.h"
#include "yb/util/debug/long_operation_tracker.h"
#include "yb/util/debug/trace_event.h"
#include "yb/util/env.h"
#include "yb/util/fault_injection.h"
#include "yb/util/file_util.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/metrics.h"
#include "yb/util/monotime.h"
#include "yb/util/path_util.h"
#include "yb/util/pb_util.h"
#include "yb/util/priority_thread_pool.h"
#include "yb/util/scope_exit.h"
#include "yb/util/shared_lock.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/stopwatch.h"
#include "yb/util/storage_tier.h"
#include "yb/util/sync_point.h"
#include "yb/util/trace.h"
#include "yb/util/tsan_util.h"

using namespace std::literals;
using namespace std::placeholders;

DEFINE_NON_RUNTIME_int32(num_tablets_to_open_simultaneously, 0,
             "Number of threads available to open tablets during startup. If this "
             "is set to 0 (the default), then the number of bootstrap threads will "
             "be set based on the number of data directories. If the data directories "
             "are on some very fast storage device such as SSD or a RAID array, it "
             "may make sense to manually tune this.");
TAG_FLAG(num_tablets_to_open_simultaneously, advanced);

DEFINE_NON_RUNTIME_int32(num_open_tablets_metadata_simultaneously, 0,
             "Number of threads available to open tablets' metadata during startup. If this "
             "is set to 0 (the default), then the number of open metadata threads will "
             "be set based on the number of CPUs");
TAG_FLAG(num_open_tablets_metadata_simultaneously, advanced);

DEFINE_UNKNOWN_int32(tablet_start_warn_threshold_ms, 500,
             "If a tablet takes more than this number of millis to start, issue "
             "a warning with a trace.");
TAG_FLAG(tablet_start_warn_threshold_ms, hidden);

DEFINE_NON_RUNTIME_int32(cleanup_split_tablets_interval_sec, 60,
             "Interval at which tablet manager tries to cleanup split tablets which are no longer "
             "needed. Setting this to 0 disables cleanup of split tablets.");

DEFINE_test_flag(double, fault_crash_after_blocks_deleted, 0.0,
                 "Fraction of the time when the tablet will crash immediately "
                 "after deleting the data blocks during tablet deletion.");

DEFINE_test_flag(double, fault_crash_after_wal_deleted, 0.0,
                 "Fraction of the time when the tablet will crash immediately "
                 "after deleting the WAL segments during tablet deletion.");

DEFINE_test_flag(double, fault_crash_after_cmeta_deleted, 0.0,
                 "Fraction of the time when the tablet will crash immediately "
                 "after deleting the consensus metadata during tablet deletion.");

DEFINE_test_flag(double, fault_crash_after_rb_files_fetched, 0.0,
                 "Fraction of the time when the tablet will crash immediately "
                 "after fetching the files during a remote bootstrap but before "
                 "marking the superblock as TABLET_DATA_READY.");

DEFINE_test_flag(double, fault_crash_after_rb_finish_before_open, 0.0,
                 "Fraction of the time when the tablet will crash immediately "
                 "after RemoteBootstrapClient::Finish() has marked the superblock "
                 "as TABLET_DATA_READY but before OpenTablet() has been called.");

DEFINE_test_flag(int32, sleep_before_open_remote_bootstrapped_tablet_ms, 0,
                 "Sleep between remote bootstrap download and OpenTablet().");

DEFINE_test_flag(double, fault_crash_in_split_after_log_copied, 0.0,
                 "Fraction of the time when the tablet will crash immediately after initiating a "
                 "Log::CopyTo from parent to child tablet, but before marking the child tablet as "
                 "TABLET_DATA_READY.");

DEFINE_test_flag(bool, simulate_already_present_in_remote_bootstrap, false,
                 "If true, return an AlreadyPresent error in remote bootstrap after starting the "
                 "remote bootstrap client.");

DEFINE_test_flag(bool, pause_before_remote_bootstrap, false,
                 "If true, pause after copying the superblock but before "
                 "RemoteBootstrapClient::Start.");

DEFINE_test_flag(bool, pause_after_set_bootstrapping, false,
                 "If true, pause after changing a tablet's state to BOOTSTRAPPING.");

DEFINE_test_flag(double, fault_crash_in_split_before_log_flushed, 0.0,
                 "Fraction of the time when the tablet will crash immediately before flushing a "
                 "parent tablet's kSplit operation.");

DEFINE_test_flag(uint64, crash_if_remote_bootstrap_sessions_greater_than, 0,
                 "If greater than zero, this process will crash if we detect more than the "
                 "specified number of remote bootstrap sessions.");

DEFINE_test_flag(uint64, crash_if_remote_bootstrap_sessions_per_table_greater_than, 0,
                 "If greater than zero, this process will crash if for any table we exceed the "
                 "specified number of remote bootstrap sessions");

DEFINE_test_flag(bool, crash_after_tablet_split_completed, false,
                 "Crash inside TSTabletManager::ApplyTabletSplit after tablet "
                 "being marked as TABLET_DATA_SPLIT_COMPLETED.");

DEFINE_test_flag(bool, crash_before_apply_tablet_split_op, false,
                 "Crash inside TSTabletManager::ApplyTabletSplit before doing anything.");

DEFINE_test_flag(bool, crash_before_source_tablet_mark_split_done, false,
                 "Crash inside TSTabletManager::ApplyTabletSplit before tablet "
                 "being marked TABLET_DATA_SPLIT_COMPLETED.");

DEFINE_test_flag(bool, force_single_tablet_failure, false,
                 "Force exactly one tablet to a failed state.");

DEFINE_test_flag(bool, fail_apply_clone_op, false,
                 "Whether to fail the RAFT apply of the clone op.");

DEFINE_test_flag(bool, expect_clone_apply_failure, false,
                 "Whether to simply log (instead of DFATAL) if the clone RAFT apply fails.");

DEFINE_test_flag(int32, apply_tablet_split_inject_delay_ms, 0,
                 "Inject delay into TSTabletManager::ApplyTabletSplit.");

DEFINE_test_flag(bool, pause_apply_tablet_split, false,
                 "Pause TSTabletManager::ApplyTabletSplit.");

DEFINE_test_flag(bool, pause_after_ts_manager_started_quiescing, false,
    "Pause TSTabletManager::StartShutdown after the tablet manager state is set.");

DEFINE_test_flag(bool, skip_deleting_split_tablets, false,
                 "Skip deleting tablets which have been split.");

DEFINE_NON_RUNTIME_int32(verify_tablet_data_interval_sec, 0,
             "The tick interval time for the tablet data integrity verification background task. "
             "This defaults to 0, which means disable the background task.");

DEFINE_NON_RUNTIME_int32(cleanup_metrics_interval_sec, 60,
             "The tick interval time for the metrics cleanup background task. "
             "If set to 0, it disables the background task.");

DEFINE_NON_RUNTIME_int32(data_size_metric_updater_interval_sec, 60,
             "The interval time for the data size metric updater background task. "
             "If set to 0, it disables the background task.");

DEFINE_NON_RUNTIME_int32(index_backfill_generation_registry_reconcile_interval_sec, 600,
    "Interval of the backstop pass that rebuilds the tserver's registry of active "
    "index-backfill ordering generations from tablet metadata and reports any drift. The "
    "registry is maintained event-driven; this pass only repairs it if an update was missed. "
    "0 disables the pass.");

DEFINE_NON_RUNTIME_int32(docdb_sst_stats_resync_interval_sec, 300,
             "The interval at which each tablet's DocDB SST statistics aggregate is recomputed "
             "from its whole live file set, correcting for file-set changes that produce no "
             "RocksDB flush or compaction event (tablet open, remote bootstrap, snapshot restore, "
             "files inherited by a split). The first pass runs one interval after tserver start; "
             "a tablet opened later waits until the next pass. Until then, its aggregate covers "
             "only files written since it opened and no consumer reads it. If set to 0, it "
             "disables the background task, which leaves the aggregate unusable. Only has an "
             "effect when --docdb_enable_sst_stats_collector is set.");

DEFINE_UNKNOWN_int32(send_wait_for_report_interval_ms, 60000,
             "The tick interval time to trigger updating all transaction coordinators with wait-for"
             " relationships.");

DEFINE_UNKNOWN_bool(skip_tablet_data_verification, false,
            "Skip checking tablet data for corruption.");

DEFINE_UNKNOWN_int32(read_pool_max_threads, 128,
             "The maximum number of threads allowed for read_pool_. This pool is used "
             "to run multiple read operations, that are part of the same tablet rpc, "
             "in parallel.");

DEPRECATE_FLAG(int32, read_pool_max_queue_size, "05_2026");

DEPRECATE_FLAG(int32, post_split_trigger_compaction_pool_max_threads, "02_2024");
DEPRECATE_FLAG(int32, post_split_trigger_compaction_pool_max_queue_size, "02_2024");

DEFINE_NON_RUNTIME_int32(full_compaction_pool_max_threads, -1,
             "The maximum number of threads allowed for full_compaction_pool_. This "
             "pool is used to run full compactions on tablets, either on a scheduled basis "
              "or after they have been split and still contain irrelevant data from the tablet "
              "they were sourced from. If the value is zero or negative (-1 by default), it is "
              "derived from the CPU count: 1 for nodes with up to 4 cores, 2 otherwise.");

DEPRECATE_FLAG(int32, full_compaction_pool_max_queue_size, "05_2026");

DEPRECATE_FLAG(int32, scheduled_full_compaction_check_interval_min, "02_2024");

DEFINE_test_flag(int32, sleep_after_tombstoning_tablet_secs, 0,
                 "Whether we sleep in LogAndTombstone after calling DeleteTabletData.");

DEFINE_UNKNOWN_bool(enable_restart_transaction_status_tablets_first, true,
            "Set to true to prioritize bootstrapping transaction status tablets first.");

DEFINE_RUNTIME_int32(bg_superblock_flush_interval_secs, 60,
    "The interval at which tablet superblocks are flushed to disk (if dirty) by a background "
    "thread. Applicable only when lazily_flush_superblock is enabled. 0 indicates that the "
    "background task is fully disabled.");

DEFINE_RUNTIME_bool(enable_copy_retryable_requests_from_parent, true,
                    "Whether to copy retryable requests from parent tablet when opening"
                    "the child tablet");

DEFINE_RUNTIME_string(allow_compaction_failures_for_tablet_ids, "",
    "List of tablet IDs for which compaction failures are allowed and will not cause write "
    "failures and FATALs.");
TAG_FLAG(allow_compaction_failures_for_tablet_ids, hidden);
TAG_FLAG(allow_compaction_failures_for_tablet_ids, advanced);

DEFINE_NON_RUNTIME_uint32(deleted_tablet_cache_max_size, 10000,
    "Maximum size for the cache of recently deleted tablet ids. Used to "
    "reject remote bootstrap requests for recently deleted tablets.");

DEFINE_RUNTIME_bool(xcluster_lease_relinquish_leadership, true,
    "Whether tablets on a TServer without an xCluster-guarded information lease give up "
    "leadership and do not seek it.  Applies only while the persistence gate is enforced and "
    "YSQL is enabled.  Set to false as an escape hatch, at the cost of leaders "
    "refusing YSQL writes until their TServer regains the lease.");
TAG_FLAG(xcluster_lease_relinquish_leadership, advanced);

DEFINE_NON_RUNTIME_int32(xcluster_lease_relinquish_leadership_check_interval_ms, 200,
    "How often a TServer checks whether its tablet leaders must step down because it holds no "
    "xCluster-guarded information lease (see xcluster_lease_relinquish_leadership).  <= 0 disables "
    "the check.");
TAG_FLAG(xcluster_lease_relinquish_leadership_check_interval_ms, advanced);

DEFINE_RUNTIME_bool(reject_rbs_for_deleted_tablet, true,
    "Whether to reject a request to RBS a tablet that the receiving tserver has recently deleted.");

DEFINE_UNKNOWN_int32(flush_bootstrap_state_pool_max_threads, -1,
    "The maximum number of threads used to flush retryable requests");

DEFINE_test_flag(bool, disable_flush_on_shutdown, false,
    "Whether to disable flushing memtable on shutdown.");

DEFINE_test_flag(bool, pause_delete_tablet, false,
    "Make DeleteTablet stuck.");

DEFINE_test_flag(bool, crash_before_clone_target_marked_ready, false,
    "Whether to crash before marking the target tablet of a clone op as TABLET_DATA_READY.");

DEFINE_test_flag(bool, crash_before_mark_clone_attempted, false,
    "Whether to crash before marking a clone op as completed on the source tablet.");

DEFINE_test_flag(bool, wait_for_split_parent_running_on_open, false,
    "Split children wait in OpenTablet until the split parent's retryable requests are "
    "available.");

DEFINE_NON_RUNTIME_uint32(vector_index_concurrent_writes, 0,
    "Number of threads used by vector index thread pool. 0 - use number of CPUs for it.");

DECLARE_bool(docdb_enable_sst_stats_collector);
DECLARE_bool(enable_tiered_storage);
DECLARE_bool(enable_wait_queues);
DECLARE_bool(enable_ysql);
DECLARE_int64(protege_synchronization_timeout_ms);
DECLARE_bool(disable_deadlock_detection);
DECLARE_bool(lazily_flush_superblock);
DECLARE_int32(retryable_request_timeout_secs);
DECLARE_int32(snapshot_cleanup_pool_size);
DECLARE_int64(rocksdb_compact_flush_rate_limit_bytes_per_sec);
DECLARE_string(rocksdb_compact_flush_rate_limit_sharing_mode);
DECLARE_bool(qos_compaction_per_db_cgroups);
DECLARE_bool(qos_consensus_per_db_cgroups);
DECLARE_bool(qos_system_dbs_use_shared_pool);
DECLARE_int32(timestamp_history_retention_interval_sec);
DECLARE_int32(db_history_retention_pin_max_txn_age_sec);
DECLARE_bool(enable_db_history_retention_pins);
DECLARE_uint32(vector_index_num_compactions_limit);
DECLARE_int32(quiescent_tablet_idle_sec);

namespace yb::tserver {

METRIC_DEFINE_event_stats(server, op_apply_queue_length, "Operation Apply Queue Length",
                        MetricUnit::kTasks,
                        "Number of operations waiting to be applied to the tablet. "
                        "High queue lengths indicate that the server is unable to process "
                        "operations as fast as they are being written to the WAL.");

METRIC_DEFINE_event_stats(server, op_apply_queue_time,
    "Operation Apply Queue Time", MetricUnit::kMicroseconds,
    "Time (microseconds) that operations spent waiting in the apply queue before being "
    "processed. High queue times indicate that the server is unable to "
    "process operations as fast as they are being written to the WAL.");

METRIC_DEFINE_event_stats(server, op_apply_run_time, "Operation Apply Run Time",
                        MetricUnit::kMicroseconds,
                        "Time (microseconds) that operations spent being applied to the tablet. "
                        "High values may indicate that the server is under-provisioned or "
                        "that operations consist of very large batches.");

METRIC_DEFINE_event_stats(server, op_read_queue_length, "Operation Read op Queue Length",
                        MetricUnit::kTasks,
                        "Number of operations waiting to be applied to the tablet. "
                            "High queue lengths indicate that the server is unable to process "
                            "operations as fast as they are being written to the WAL.");

METRIC_DEFINE_event_stats(server, op_read_queue_time,
    "Operation Read op Queue Time", MetricUnit::kMicroseconds,
    "Time (microseconds) that operations spent waiting in the read queue before being "
    "processed. High queue times indicate that the server is unable to "
    "process operations as fast as they are being written to the WAL.");

METRIC_DEFINE_event_stats(server, op_read_run_time,
    "Operation Read op Run Time", MetricUnit::kMicroseconds,
    "Time (microseconds) that operations spent being applied to the tablet. "
    "High values may indicate that the server is under-provisioned or "
    "that operations consist of very large batches.");

METRIC_DEFINE_event_stats(server, ts_bootstrap_time,
    "TServer Bootstrap Time", MetricUnit::kMicroseconds,
    "Time (microseconds) spent running individual tablet bootstrap tasks.");

METRIC_DEFINE_gauge_uint64(
    server, ts_bootstrap_wall_clock_time_us, "TServer Bootstrap Wall Clock Time",
    MetricUnit::kMicroseconds,
    "Wall-clock time (microseconds) that the tablet server takes to bootstrap all of its tablets "
    "during startup. Stays 0 while startup bootstrap is running and when there were no tablets "
    "to bootstrap; see ts_startup_tablets_pending_bootstrap.");

METRIC_DEFINE_gauge_uint64(
    server, ts_startup_tablets_pending_bootstrap, "TServer Startup Tablets Pending Bootstrap",
    MetricUnit::kUnits,
    "Number of tablets found at tablet server startup that have not finished bootstrapping yet. "
    "0 once startup bootstrap is done, including when there were no tablets to bootstrap.");

METRIC_DEFINE_gauge_uint64(server, ts_open_metadata_time_us, "TServer Open Meta Time",
    MetricUnit::kMicroseconds,
    "Time (microseconds) that the tablet server takes to open all of its tablets' metadata.");

METRIC_DEFINE_gauge_uint64(server, ts_split_op_apply, "Split Apply",
                        MetricUnit::kOperations,
                        "Number of split operations successfully applied in Raft.");

METRIC_DEFINE_gauge_uint64(server, ts_post_split_compaction_added,
                        "Post-Split Compaction Submitted",
                        MetricUnit::kRequests,
                        "Number of post-split compaction requests submitted.");

METRIC_DEFINE_gauge_uint32(server, ts_live_tablet_peers,
    "Number of Live Tablet Peers", MetricUnit::kUnits,
    "Number of live tablet peers running on this TServer. Tablet peers are live if they are "
    "bootstrapping or running.");

METRIC_DEFINE_gauge_int64(server, ts_supportable_tablet_peers,
    "Number of Tablet Peers this TServer can support", MetricUnit::kUnits,
    "Number of tablet peers that this TServer can support based on available RAM and cores or -1 "
    "if no tablet limit in effect.");

METRIC_DEFINE_gauge_uint64(server, num_tablet_peers_undergoing_rbs,
    "Number of Tablet Peers on the TServer undergoing remote bootstrap", MetricUnit::kUnits,
    "Number of Tablet Peers on the TServer undergoing remote bootstrap i.e actively RBSing peers.");

METRIC_DEFINE_gauge_uint32(server, ts_index_backfill_retention_barrier_tablets,
    "Tablets Held by an Index-Backfill Retention Barrier", MetricUnit::kUnits,
    "Number of tablet peers on this TServer whose history GC is held by an active "
    "index-backfill ordering generation (deferred unique-index verification). Nonzero only "
    "while a SKIP_ALL unique-index build or its verification is in flight; a value that "
    "persists after backfills finish indicates a stuck retention barrier.");

METRIC_DEFINE_gauge_uint64(server, ts_index_backfill_oldest_retention_barrier_age_ms,
    "Oldest Index-Backfill Retention Barrier Age", MetricUnit::kMilliseconds,
    "Age of the oldest active index-backfill retention barrier on this TServer -- an upper "
    "bound on how much extra history the most-held-back tablet is retaining. 0 when no "
    "generation is active or no active generation carries a barrier hybrid time (the "
    "missing-barrier state blocks all history GC on its tablet and logs a warning).");

THREAD_POOL_METRICS_DEFINE(server, admin_triggered_compaction_pool,
    "Thread pool for admin-triggered tablet compaction jobs.");

THREAD_POOL_METRICS_DEFINE(server, full_compaction_pool,
    "Thread pool for tserver-triggered full compaction jobs.");

THREAD_POOL_METRICS_DEFINE(
    server, waiting_txn_pool,
    "Thread pool for wait queue to resume waiting transactions and also for forwarding wait-for "
        "edges to the transaction coordinator/deadlock detector.");

ROCKSDB_PRIORITY_THREAD_POOL_METRICS_DEFINE(server);

using consensus::ConsensusMetadata;
using consensus::RaftConfigPB;
using consensus::StartRemoteBootstrapRequestPB;
using log::Log;
using master::ReportedTabletPB;
using master::TabletReportPB;
using master::TabletReportUpdatesPB;
using std::shared_ptr;
using std::string;
using std::unordered_set;
using std::vector;
using std::min;
using std::deque;
using tablet::BOOTSTRAPPING;
using tablet::NOT_STARTED;
using tablet::RaftGroupMetadata;
using tablet::RaftGroupMetadataPtr;
using tablet::RaftGroupStatePB;
using tablet::RUNNING;
using tablet::TABLET_DATA_COPYING;
using tablet::TABLET_DATA_DELETED;
using tablet::TABLET_DATA_INIT_STARTED;
using tablet::TABLET_DATA_READY;
using tablet::TABLET_DATA_SPLIT_COMPLETED;
using tablet::TABLET_DATA_TOMBSTONED;
using tablet::TabletDataState;
using tablet::TabletPeer;
using tablet::TabletPeerPtr;
using tablet::TabletPeerWeakPtr;
using yb::MonoDelta;
using yb::MonoTime;

constexpr int32_t kDefaultTserverBlockCacheSizePercentage = 50;
const std::string kDebugBootstrapString = "RemoteBootstrap";
const std::string kDebugSnapshotTransferString = "RemoteSnapshotTransfer";

// Jenkins builds complain if we use tools::SnapshotIdToString with `undefined reference`.
namespace {

std::string SnapshotIdToString(const std::string& snapshot_id) {
  auto uuid = TryFullyDecodeTxnSnapshotId(snapshot_id);
  return uuid.IsNil() ? snapshot_id : uuid.ToString();
}

// The longest wait between quiescent checks while quiescent_tablet_idle_sec is set, so that new
// tablets are picked up. While it is 0, checks run hourly, so a raise from 0 is picked up within
// an hour. Other flag changes reach a tablet at its next queued check. A shorter idle period
// shortens the wait, so a new tablet is checked within two idle periods.
constexpr auto kQuiescentTabletsMaxCheckInterval = 60s;

} // namespace

void TSTabletManager::VerifyTabletData() {
  LOG_WITH_PREFIX(INFO) << "Beginning tablet data verification checks";
  for (const TabletPeerPtr& peer : GetTabletPeers()) {
    if (peer->state() == RUNNING) {
      if (PREDICT_FALSE(FLAGS_skip_tablet_data_verification)) {
        LOG_WITH_PREFIX(INFO)
            << Format("Skipped tablet data verification check on $0", peer->tablet_id());
      } else {
        auto tablet_result = peer->shared_tablet();
        Status s;
        if (tablet_result.ok()) {
          s = (*tablet_result)->VerifyDataIntegrity();
        } else {
          s = tablet_result.status();
        }
        if (!s.ok()) {
          LOG(WARNING) << "Tablet data integrity verification failed on " << peer->tablet_id()
                       << ": " << s;
        }
      }
    }
  }
}

void TSTabletManager::ResyncSstStats() {
  if (!sst_stats_resync_pool_) {
    return;
  }
  if (sst_stats_resync_active_.exchange(true)) {
    YB_LOG_EVERY_N_SECS(WARNING, 300)
        << "Skipping SST statistics resync: the previous pass is still running";
    return;
  }
  const auto status = sst_stats_resync_pool_->SubmitFunc([this]() {
    ResyncSstStatsForAllTablets();
    sst_stats_resync_active_.store(false);
  });
  if (!status.ok()) {
    sst_stats_resync_active_.store(false);
    YB_LOG_EVERY_N_SECS(WARNING, 60) << "Failed to schedule SST statistics resync: " << status;
  }
}

void TSTabletManager::ResyncSstStatsForAllTablets() {
  for (const TabletPeerPtr& peer : GetTabletPeers()) {
    auto tablet = peer->shared_tablet_maybe_null();
    if (!tablet) {
      continue;
    }
    // Expected to fail on a tablet that starts shutting down mid-pass; the next pass covers it.
    const auto status = tablet->ResyncSstStats();
    if (!status.ok()) {
      YB_LOG_EVERY_N_SECS(WARNING, 60)
          << "Failed to resync SST statistics of " << peer->tablet_id() << ": " << status;
    }
  }
}

void TSTabletManager::EmitMetrics() {
  ts_live_tablet_peers_metric_->set_value(GetNumLiveTablets());
  ts_supportable_tablet_peers_metric_->set_value(GetNumSupportableTabletPeers());
}

// Retention-barrier observability (#33444): with the verification barrier enforced in
// AllowedHistoryCutoff, an orphaned active generation pins all history GC on its tablet, so a
// stuck barrier must be findable without reading superblocks. The gauges read the registry;
// the registry is fed by each tablet's metadata listener.
void TSTabletManager::OnIndexBackfillOrderingGenerationChanged(
    const TabletId& tablet_id, const tablet::IndexBackfillOrderingGeneration& generation) {
  std::lock_guard lock(index_backfill_generations_mutex_);
  if (generation.active) {
    active_index_backfill_generations_[tablet_id] = {
        .table_id = generation.table_id,
        .retention_barrier_ht = generation.retention_barrier_ht,
    };
  } else {
    active_index_backfill_generations_.erase(tablet_id);
  }
}

void TSTabletManager::InstallIndexBackfillGenerationListener(
    const tablet::RaftGroupMetadataPtr& metadata) {
  // Seeds the entry from the metadata's current state under the metadata lock, so a tablet
  // registered while bootstrap is still replaying generation ops ends up with the replayed
  // state either way.
  metadata->SetIndexBackfillOrderingGenerationListener(
      [this](const TabletId& tablet_id,
             const tablet::IndexBackfillOrderingGeneration& generation) {
        OnIndexBackfillOrderingGenerationChanged(tablet_id, generation);
      });
}

void TSTabletManager::ForgetIndexBackfillGeneration(
    const TabletId& tablet_id, const tablet::RaftGroupMetadataPtr& metadata) {
  if (metadata) {
    metadata->SetIndexBackfillOrderingGenerationListener(nullptr);
  }
  std::lock_guard lock(index_backfill_generations_mutex_);
  active_index_backfill_generations_.erase(tablet_id);
}

uint32_t TSTabletManager::IndexBackfillRetentionBarrierTablets() const {
  std::lock_guard lock(index_backfill_generations_mutex_);
  return narrow_cast<uint32_t>(active_index_backfill_generations_.size());
}

uint64_t TSTabletManager::OldestIndexBackfillRetentionBarrierAgeMs() const {
  // 0 when nothing is held or no held generation carries a barrier (that state blocks all
  // history GC on its tablet and already logs a warning every 30s).
  HybridTime oldest;
  {
    std::lock_guard lock(index_backfill_generations_mutex_);
    for (const auto& [_, entry] : active_index_backfill_generations_) {
      if (entry.retention_barrier_ht && (!oldest || entry.retention_barrier_ht < oldest)) {
        oldest = entry.retention_barrier_ht;
      }
    }
  }
  return oldest ? static_cast<uint64_t>(tablet::IndexBackfillOrderingGeneration::BarrierAgeMs(
                      oldest, server_->Clock()->Now()))
                : 0;
}

void TSTabletManager::ForEachActiveIndexBackfillGeneration(
    const std::function<void(
        const tablet::RaftGroupMetadata&, const tablet::IndexBackfillOrderingGeneration&)>& fn) {
  std::vector<TabletId> tablet_ids;
  {
    std::lock_guard lock(index_backfill_generations_mutex_);
    tablet_ids.reserve(active_index_backfill_generations_.size());
    for (const auto& [tablet_id, _] : active_index_backfill_generations_) {
      tablet_ids.push_back(tablet_id);
    }
  }
  for (const auto& tablet_id : tablet_ids) {
    const auto peer = LookupTablet(tablet_id);
    if (!peer) {
      continue;
    }
    // The metadata stays authoritative; the registry only says where to look.
    const auto metadata = peer->tablet_metadata();
    const auto generation = metadata->index_backfill_ordering_generation();
    if (generation.active) {
      fn(*metadata, generation);
    }
  }
}

size_t TSTabletManager::ReconcileIndexBackfillGenerationRegistry() {
  size_t drift = 0;
  const auto report = [&drift](const TabletId& tablet_id, const char* what) {
    ++drift;
    LOG(DFATAL) << "Index-backfill generation registry drift for tablet " << tablet_id << ": "
                << what;
  };
  // Compares one tablet's metadata with its entry, under the metadata lock (so no listener
  // call can interleave), and repairs the entry. Returns false if they disagreed.
  const auto check = [&](const TabletId& tablet_id, const tablet::RaftGroupMetadata& metadata,
                         bool repair) {
    bool agree = true;
    metadata.WithIndexBackfillOrderingGeneration(
        [&](const tablet::IndexBackfillOrderingGeneration& generation) {
          std::lock_guard lock(index_backfill_generations_mutex_);
          auto it = active_index_backfill_generations_.find(tablet_id);
          const bool registered = it != active_index_backfill_generations_.end();
          if (generation.active) {
            agree = registered && it->second.table_id == generation.table_id &&
                    it->second.retention_barrier_ht == generation.retention_barrier_ht;
            if (!agree && repair) {
              active_index_backfill_generations_[tablet_id] = {
                  .table_id = generation.table_id,
                  .retention_barrier_ht = generation.retention_barrier_ht,
              };
            }
          } else {
            agree = !registered;
            if (!agree && repair) {
              active_index_backfill_generations_.erase(it);
            }
          }
        });
    return agree;
  };

  // Tablets registered with the manager must have matching entries. Peers whose data is not
  // READY (tombstoned, mid-deletion, or a remote bootstrap still copying) are skipped: their
  // metadata is in transition and DeleteTabletData clears the generation itself.
  std::unordered_set<TabletId> seen;
  for (const auto& peer : GetTabletPeers()) {
    const auto& tablet_id = peer->tablet_id();
    seen.insert(tablet_id);
    if (peer->tablet_metadata()->tablet_data_state() != tablet::TABLET_DATA_READY) {
      continue;
    }
    if (check(tablet_id, *peer->tablet_metadata(), /* repair= */ false)) {
      continue;
    }
    // A peer deleted (and its entry dropped) after the snapshot above still reads as active
    // through the reference we hold; only a disagreement for a still-registered peer is drift.
    SharedLock<RWMutex> shared_lock(mutex_);
    if (LookupTabletUnlocked(tablet_id) != peer) {
      continue;
    }
    if (!check(tablet_id, *peer->tablet_metadata(), /* repair= */ true)) {
      report(tablet_id, "metadata and registry entry disagree");
    }
  }

  // Entries must belong to tablets the manager still knows. A tablet registered after the
  // snapshot (a split child, a remote bootstrap) legitimately has an entry and no snapshot peer.
  std::vector<TabletId> unseen;
  {
    std::lock_guard lock(index_backfill_generations_mutex_);
    for (const auto& [tablet_id, _] : active_index_backfill_generations_) {
      if (!seen.contains(tablet_id)) {
        unseen.push_back(tablet_id);
      }
    }
  }
  for (const auto& tablet_id : unseen) {
    SharedLock<RWMutex> shared_lock(mutex_);
    if (LookupTabletUnlocked(tablet_id)) {
      continue;
    }
    std::lock_guard lock(index_backfill_generations_mutex_);
    if (active_index_backfill_generations_.erase(tablet_id) > 0) {
      report(tablet_id, "entry for a tablet this server no longer hosts");
    }
  }
  return drift;
}

void TSTabletManager::CleanupOldMetrics() {
  VLOG(2) << "Cleaning up old metrics";
  metric_registry_->RetireOldMetrics();
}

TSTabletManager::ClearRocksDBCacheResult TSTabletManager::ClearRocksDBCache() {
  ClearRocksDBCacheResult result;

  // The order is not significant for correctness: a table reader holds no block cache handles,
  // only iterators do, so each cache can be cleared independently.
  TabletPtrs tablets;
  GetTabletPeers(&tablets);
  for (const auto& tablet : tablets) {
    auto evicted = tablet->EvictTableReaders();
    if (!evicted.ok()) {
      // A tablet that is shutting down has nothing left worth evicting.
      LOG(INFO) << "Skipped evicting table readers of tablet " << tablet->tablet_id() << ": "
                << evicted.status();
      continue;
    }
    result.table_readers_evicted += *evicted;
  }

  const auto& cache = tablet_options_.block_cache;
  if (cache) {
    result.block_cache_evicted_bytes = cache->EvictAll();
  }

  LOG(INFO) << "Cleared RocksDB cache on admin request: closed " << result.table_readers_evicted
            << " table readers, "
            << (result.block_cache_evicted_bytes
                    ? Format("evicted $0 bytes from block cache", *result.block_cache_evicted_bytes)
                    : "block cache disabled");
  return result;
}

void TSTabletManager::PollWaitingTxnRegistry() {
  DCHECK_NOTNULL(waiting_txn_registry_)->SendWaitForGraph();
}

namespace {

// Resolves FLAGS_full_compaction_pool_max_threads: a positive value is used as-is; zero or
// a negative value means the pool size is derived from the CPU count.
int32_t GetFullCompactionPoolMaxThreads() {
  const auto flag_value = FLAGS_full_compaction_pool_max_threads;
  if (flag_value > 0) {
    return flag_value;
  }
  static const int32_t cpu_based_value = []() -> int32_t {
    const int32_t value = NumEffectiveCPUs() <= 4 ? 1 : 2;
    LOG(INFO) << "FLAGS_full_compaction_pool_max_threads was not set, automatically configuring "
              << "to " << value << " based on the CPU count.";
    return value;
  }();
  return cpu_based_value;
}

}  // namespace

TSTabletManager::TSTabletManager(FsManager* fs_manager,
                                 TabletServer* server,
                                 MetricRegistry* metric_registry)
  : fs_manager_(fs_manager),
    server_(server),
    deleted_tablet_ids_(FLAGS_deleted_tablet_cache_max_size),
    metric_registry_(metric_registry),
    state_(MANAGER_INITIALIZING) {
  ThreadPoolMetrics metrics = {
      .queue_length_stats = METRIC_op_apply_queue_length.Instantiate(server_->metric_entity()),
      .queue_time_us_stats = METRIC_op_apply_queue_time.Instantiate(server_->metric_entity()),
      .run_time_us_stats = METRIC_op_apply_run_time.Instantiate(server_->metric_entity())};
  CHECK_OK(ThreadPoolBuilder("apply").set_metrics(std::move(metrics)).Build(&apply_pool_));

  // This pool is shared by all replicas hosted by this server.
  //
  // Some submitted tasks use blocking IO, so we configure no upper bound on
  // the maximum number of threads in each pool (otherwise the default value of
  // "number of CPUs" may cause blocking tasks to starve other "fast" tasks).
  // However, the effective upper bound is the number of replicas as each will
  // submit its own tasks via a dedicated token.
  CHECK_OK(ThreadPoolBuilder("consensus")
               .set_min_threads(1)
               .unlimited_threads()
               .Build(&raft_pool_));

  raft_notifications_pool_ = std::make_unique<rpc::ThreadPool>(rpc::ThreadPoolOptions {
    .name = "raft_notifications",
    .max_workers = rpc::ThreadPoolOptions::kUnlimitedWorkers
  });

  tablet_flusher_ = std::make_unique<TabletFlusher>(server_->metric_entity());
  CHECK_GT(FLAGS_snapshot_cleanup_pool_size, 0);
  CHECK_OK(ThreadPoolBuilder("snapshot-cleanup")
               .set_min_threads(1)
               .set_max_threads(FLAGS_snapshot_cleanup_pool_size)
               .Build(&snapshot_cleanup_pool_));

  CHECK_OK(ThreadPoolBuilder("log-sync")
               .set_min_threads(1)
               .unlimited_threads()
               .Build(&log_sync_pool_));
  auto num_flush_threads = FLAGS_flush_bootstrap_state_pool_max_threads;
  if (num_flush_threads < 0) {
    num_flush_threads = NumEffectiveCPUs();
    if (num_flush_threads < 2) {
      num_flush_threads = 2;
    }
  }
  CHECK_OK(ThreadPoolBuilder("flush-retryable-requests")
               .set_min_threads(1)
               .set_max_threads(num_flush_threads)
               .Build(&flush_bootstrap_state_pool_));
  CHECK_OK(ThreadPoolBuilder("prepare")
               .set_min_threads(1)
               .unlimited_threads()
               .Build(&tablet_prepare_pool_));
  CHECK_OK(ThreadPoolBuilder("append")
               .set_min_threads(1)
               .unlimited_threads()
               .Build(&append_pool_));
  CHECK_OK(ThreadPoolBuilder("log-alloc")
               .set_min_threads(1)
               .unlimited_threads()
               .Build(&allocation_pool_));
  ThreadPoolMetrics read_metrics = {
      .queue_length_stats = METRIC_op_read_queue_length.Instantiate(server_->metric_entity()),
      .queue_time_us_stats = METRIC_op_read_queue_time.Instantiate(server_->metric_entity()),
      .run_time_us_stats = METRIC_op_read_run_time.Instantiate(server_->metric_entity())};
  CHECK_OK(ThreadPoolBuilder("read-parallel")
               .set_max_threads(FLAGS_read_pool_max_threads)
               .set_metrics(std::move(read_metrics))
               .Build(&read_pool_));
  CHECK_OK(ThreadPoolBuilder("admin-compaction")
               .set_max_threads(std::max(docdb::GetGlobalRocksDBPriorityThreadPoolSize(), 0))
               .set_metrics(THREAD_POOL_METRICS_INSTANCE(
                   server_->metric_entity(), admin_triggered_compaction_pool))
               .Build(&admin_triggered_compaction_pool_));
  CHECK_OK(ThreadPoolBuilder("full-compaction")
              .set_max_threads(GetFullCompactionPoolMaxThreads())
              .set_metrics(THREAD_POOL_METRICS_INSTANCE(
                  server_->metric_entity(), full_compaction_pool))
              .Build(&full_compaction_pool_));
  CHECK_OK(ThreadPoolBuilder("wait-queue")
              .set_min_threads(1)
              .unlimited_threads()
              .set_metrics(THREAD_POOL_METRICS_INSTANCE(
                  server_->metric_entity(), waiting_txn_pool))
              .Build(&waiting_txn_pool_));
  ts_split_op_apply_ = METRIC_ts_split_op_apply.Instantiate(server_->metric_entity(), 0);
  ts_post_split_compaction_added_ =
      METRIC_ts_post_split_compaction_added.Instantiate(server_->metric_entity(), 0);
  ts_live_tablet_peers_metric_ =
      METRIC_ts_live_tablet_peers.Instantiate(server_->metric_entity(), 0);
  ts_supportable_tablet_peers_metric_ = METRIC_ts_supportable_tablet_peers.Instantiate(
      server_->metric_entity(), GetNumSupportableTabletPeers());
  ts_open_metadata_time_us_ =
      METRIC_ts_open_metadata_time_us.Instantiate(server_->metric_entity(), 0);
  ts_bootstrap_wall_clock_time_us_ =
      METRIC_ts_bootstrap_wall_clock_time_us.Instantiate(server_->metric_entity(), 0);
  ts_startup_tablets_pending_bootstrap_ =
      METRIC_ts_startup_tablets_pending_bootstrap.Instantiate(server_->metric_entity(), 0);
  ts_data_size_metrics_ = std::make_unique<TsDataSizeMetrics>(this);
  num_tablet_peers_undergoing_rbs_ = METRIC_num_tablet_peers_undergoing_rbs.Instantiate(
      server->metric_entity(), 0);
  METRIC_ts_index_backfill_retention_barrier_tablets
      .InstantiateFunctionGauge(
          server_->metric_entity(),
          Bind(&TSTabletManager::IndexBackfillRetentionBarrierTablets, Unretained(this)))
      ->AutoDetach(&index_backfill_metrics_detacher_);
  METRIC_ts_index_backfill_oldest_retention_barrier_age_ms
      .InstantiateFunctionGauge(
          server_->metric_entity(),
          Bind(&TSTabletManager::OldestIndexBackfillRetentionBarrierAgeMs, Unretained(this)))
      ->AutoDetach(&index_backfill_metrics_detacher_);

  mem_manager_ = std::make_shared<TabletMemoryManager>(
      &tablet_options_,
      server_->mem_tracker(),
      kDefaultTserverBlockCacheSizePercentage,
      server_->metric_entity(),
      [this](){ return GetTabletPeers(); });

  full_compaction_manager_ = std::make_unique<FullCompactionManager>(
      [this] { return GetTabletPeers(); }, server::ClockPtr(server_->clock()));

  tier_migration_reconciler_ = std::make_unique<TierMigrationReconciler>(this);

  tablet_options_.priority_thread_pool_metrics =
      std::make_shared<rocksdb::RocksDBPriorityThreadPoolMetrics>(
          ROCKSDB_PRIORITY_THREAD_POOL_METRICS_INSTANCE(server_->metric_entity()));
}

TSTabletManager::~TSTabletManager() {
}

Status TSTabletManager::Init() {
  CHECK_EQ(state(), MANAGER_INITIALIZING);

  // The term is unused: a TServer's map does not depend on the term its tablet leaders are in.
  // Without a lease the TServer cannot know whether StopPersisting has blocked a database, so it
  // fails closed.
  persistence_gate_ = std::make_unique<tablet::PersistenceGate>(
      [&xcluster_context = server_->GetXClusterContext(),
       tserver_uuid = server_->permanent_uuid()](
          int64_t /*op_term*/, uint32_t database_oid) -> Result<std::optional<HybridTime>> {
        auto blocked_through = xcluster_context.GetPersistenceBlockedThrough(database_oid);
        if (!blocked_through.ok()) {
          // Retryable: the client retries ServiceUnavailable as if this TServer were no longer the
          // leader, so the op succeeds once this TServer regains its lease or the tablet's
          // leadership moves to one that has one.
          return STATUS_FORMAT(
              ServiceUnavailable,
              "Tablet server $0 cannot accept YSQL writes: it holds no xCluster lease (cannot "
              "reach master)",
              tserver_uuid);
        }
        return blocked_through;
      },
      server_->metric_entity(),
      [server = server_] {
        return FLAGS_enable_ysql && FLAGS_xcluster_lease_relinquish_leadership &&
               !server->IsXClusterLeaseRequirementMet();
      });

  tablet_options_.env = server_->GetEnv();
  tablet_options_.rocksdb_env = server_->GetRocksDBEnv();
  tablet_options_.listeners = server_->options().listeners;
  if (docdb::GetRocksDBRateLimiterSharingMode() == docdb::RateLimiterSharingMode::TSERVER) {
    tablet_options_.rate_limiter = docdb::CreateRocksDBRateLimiter();
  }

  flag_callbacks_.emplace_back(VERIFY_RESULT(RegisterFlagUpdateCallback(
      &FLAGS_allow_compaction_failures_for_tablet_ids,
      "allow_compaction_failures_for_tablet_ids",
      [this] { UpdateAllowCompactionFailures(); })));
  flag_callbacks_.emplace_back(VERIFY_RESULT(RegisterFlagUpdateCallback(
      &FLAGS_rocksdb_compact_flush_rate_limit_bytes_per_sec,
      "rocksdb_compact_flush_rate_limit_bytes_per_sec",
      [this] { UpdateCompactFlushRateLimitBytesPerSec(); })));
  flag_callbacks_.emplace_back(VERIFY_RESULT(RegisterFlagUpdateCallback(
      &FLAGS_vector_index_num_compactions_limit,
      "vector_index_compactions_limit",
      [this] { UpdateVectorIndexCompactionLimit(); })));

  // Start the threadpool we'll use to open tablets.
  // This has to be done in Init() instead of the constructor, since the
  // FsManager isn't initialized until this point.
  int max_bootstrap_threads = FLAGS_num_tablets_to_open_simultaneously;
  int num_cpus = NumEffectiveCPUs();
  if (max_bootstrap_threads == 0) {
    if (num_cpus <= 2) {
      max_bootstrap_threads = 2;
    } else {
      max_bootstrap_threads = min(
          num_cpus - 1, narrow_cast<int>(fs_manager_->GetDataRootDirs().size()) * 8);
    }
    LOG_WITH_PREFIX(INFO) <<  "max_bootstrap_threads=" << max_bootstrap_threads;
  }
  ThreadPoolMetrics bootstrap_metrics = {
      .queue_length_stats = nullptr,
      .queue_time_us_stats = nullptr,
      .run_time_us_stats = METRIC_ts_bootstrap_time.Instantiate(server_->metric_entity())};
  RETURN_NOT_OK(ThreadPoolBuilder("tablet-bootstrap")
                    .set_max_threads(max_bootstrap_threads)
                    .set_metrics(std::move(bootstrap_metrics))
                    .Build(&open_tablet_pool_));

#ifdef __linux__
  if (auto* cm = server_->cgroup_manager()) {
    auto* sys_high = cm->SystemHighCgroup();
    auto* sys_med = cm->SystemMedCgroup();

    const bool consensus_system_mode = !FLAGS_qos_consensus_per_db_cgroups;
    const bool compaction_system_mode = !FLAGS_qos_compaction_per_db_cgroups;

    if (consensus_system_mode) {
      // system-high: consensus, WAL, Raft coordination.
      raft_pool_->SetCgroup(sys_high);
      raft_notifications_pool_->SetCgroup(sys_high);
      log_sync_pool_->SetCgroup(sys_high);
      append_pool_->SetCgroup(sys_high);
      allocation_pool_->SetCgroup(sys_high);
      tablet_prepare_pool_->SetCgroup(sys_high);
      apply_pool_->SetCgroup(sys_high);
    }
    // In per_db mode, pool-level cgroups are not set; per-task cgroup switching
    // is configured per-tablet when tablets are opened (see SetTabletPerDbCgroup).

    if (compaction_system_mode) {
      // system-med: background work (compaction, flush, maintenance).
      docdb::GetGlobalPriorityThreadPool()->SetCgroup(sys_med);
      full_compaction_pool_->SetCgroup(sys_med);
      admin_triggered_compaction_pool_->SetCgroup(sys_med);
    }

    // Pool-level fallback: workers land in @system-med when no per-task cgroup is set.
    // waiting_txn_pool tokens get per-task cgroup wired up per-tablet in MaybeAssignPerDbCgroups.
    open_tablet_pool_->SetCgroup(sys_med);
    flush_bootstrap_state_pool_->SetCgroup(sys_med);
    snapshot_cleanup_pool_->SetCgroup(sys_med);
    waiting_txn_pool_->SetCgroup(sys_med);
    read_pool_->SetCgroup(sys_med);
  }
#endif

  ScanTabletDataDirsOnStartup();

  // Search for tablets in the metadata dir.
  auto tablet_ids = VERIFY_RESULT(fs_manager_->ListTabletIds(CleanupTemporaryFiles::kTrue));

  InitLocalRaftPeerPB();

  multi_raft_manager_ = std::make_unique<consensus::MultiRaftManager>(server_->messenger(),
                                                                      &server_->proxy_cache(),
                                                                      local_peer_pb_.cloud_info());

  if (FLAGS_enable_wait_queues && !PREDICT_FALSE(FLAGS_disable_deadlock_detection)) {
    waiting_txn_registry_ = std::make_unique<docdb::LocalWaitingTxnRegistry>(
        client_future(), scoped_refptr<server::Clock>(server_->clock()), fs_manager_->uuid(),
        waiting_txn_pool());
  }

  struct Metas {
    std::mutex ready_metas_mutex;
    std::mutex non_ready_metas_mutex;
    std::deque<RaftGroupMetadataPtr> ready_metas GUARDED_BY(ready_metas_mutex);
    std::vector<RaftGroupMetadataPtr> non_ready_metas GUARDED_BY(non_ready_metas_mutex);
  };

  Metas metas;
  // Since at this time in the server, we shouldn't be doing any work. Thus, we can
  // use num_cpus - 1 threads to minimize time to open all metadatas.
  int max_open_meta_threads = FLAGS_num_open_tablets_metadata_simultaneously;
  if (max_open_meta_threads == 0) {
    max_open_meta_threads = num_cpus - 1;
  }
  TaskRunner open_metadata_runner;
  RETURN_NOT_OK(open_metadata_runner.Init(max_open_meta_threads));

  // First, load all of the tablet metadata. We do this before we start
  // submitting the actual OpenTablet() tasks so that we don't have to compete
  // for disk resources, etc, with bootstrap processes and running tablets.
  MonoTime start(MonoTime::Now());
  for (const string& tablet_id : tablet_ids) {
    RETURN_NOT_OK(open_metadata_runner.status());
    open_metadata_runner.Submit([this, tablet_id, &metas]() -> Status {
      RaftGroupMetadataPtr meta;
      RETURN_NOT_OK_PREPEND(OpenTabletMeta(tablet_id, &meta),
                            "Failed to open tablet metadata for tablet: " + tablet_id);
      if (PREDICT_FALSE(!CanServeTabletData(meta->tablet_data_state()))) {
        std::lock_guard lock(metas.non_ready_metas_mutex);
        metas.non_ready_metas.push_back(meta);
      } else if (FLAGS_enable_restart_transaction_status_tablets_first &&
                 meta->table_type() == TRANSACTION_STATUS_TABLE_TYPE) {
        // Prioritize bootstrapping transaction status tablets first.
        std::lock_guard lock(metas.ready_metas_mutex);
        metas.ready_metas.push_front(meta);
      } else {
        std::lock_guard lock(metas.ready_metas_mutex);
        metas.ready_metas.push_back(meta);
      }
      return Status::OK();
    });
  }
  // If any open metadata task failed, the TaskRunner will stop waiting for other
  // pending tasks to complete and immediately return the failure.
  RETURN_NOT_OK(open_metadata_runner.Wait(StopWaitIfFailed::kTrue));

  MonoDelta elapsed = MonoTime::Now().GetDeltaSince(start);
  LOG(INFO) << "Loaded metadata for " << tablet_ids.size() << " tablet in "
            << elapsed.ToMilliseconds() << " ms";
  ts_open_metadata_time_us_->IncrementBy(elapsed.ToMicroseconds());

  // Certify the data roots before any tablet is opened or registered, and in particular before
  // RegisterDataAndWalDir() below, which registers the root derived from the superblock rather than
  // the root the superblock was found under -- on a swapped node that populates the drive
  // assignment maps with the wrong disk, and new replicas then land wherever looks emptier.
  //
  // The evidence is already in memory: FsManager remembers where it found each superblock, and the
  // superblock records its own data directory as an absolute path written when the layout was
  // correct. If the device now at root R carries a superblock naming R, that device has not moved.
  {
    std::vector<TabletSuperblockEvidence> evidence;
    evidence.reserve(tablet_ids.size());
    const auto collect = [this, &evidence](const RaftGroupMetadataPtr& meta) {
      TabletSuperblockEvidence e;
      e.tablet_id = meta->raft_group_id();
      // Both sides are normalized to the data root, since data_root_dir() ends in ".../data",
      // wal_root_dir() in ".../wals", and GetTabletPath() in ".../<server_type>".
      auto tablet_path = fs_manager_->GetTabletPath(e.tablet_id);
      if (!tablet_path.ok()) {
        // Should not happen: ListTabletIds() populated this map for every id we opened.
        LOG(DFATAL) << "No metadata path recorded for tablet " << e.tablet_id << ": "
                    << tablet_path.status();
        return;
      }
      e.containing_root = FsRootOfYbDataPath(*tablet_path);
      // A tombstoned tablet carries no RocksDB directory; it stays in the list (so the root's
      // tablet count is right) but proves nothing, and EvaluateFsRootPins ignores it.
      e.recorded_data_root = FsRootOfYbDataPath(meta->data_root_dir());
      e.recorded_wal_root = FsRootOfYbDataPath(meta->wal_root_dir());
      evidence.push_back(std::move(e));
    };
    {
      std::lock_guard lock(metas.ready_metas_mutex);
      for (const auto& meta : metas.ready_metas) {
        collect(meta);
      }
    }
    {
      std::lock_guard lock(metas.non_ready_metas_mutex);
      for (const auto& meta : metas.non_ready_metas) {
        collect(meta);
      }
    }
    // On refusal this carries one aggregated message naming every affected root and the tablets
    // whose metadata disagrees. LOG_AND_RETURN_FROM_MAIN_NOT_OK in the TServer main turns it into
    // one FATAL per start attempt, rather than a FATAL per tablet. A supervisor such as systemd
    // may keep restarting the process, but every attempt refuses here, before anything is created
    // or registered, so the retries change nothing on disk. It fires one boot earlier than the
    // duplicate-superblock FATAL, before any replacement replica exists, so nothing has been lost
    // and the fix is to remount and restart.
    RETURN_NOT_OK(fs_manager_->CertifyDataRoots(evidence));
  }

  {
    std::unordered_set<std::string> tablet_dir_names;
    {
      std::lock_guard lock(metas.ready_metas_mutex);
      for (const auto& meta : metas.ready_metas) {
        tablet_dir_names.insert(BaseName(meta->rocksdb_dir()));
      }
    }
    {
      std::lock_guard lock(metas.non_ready_metas_mutex);
      for (const auto& meta : metas.non_ready_metas) {
        tablet_dir_names.insert(BaseName(meta->rocksdb_dir()));
      }
    }
    DeleteStartupVectorIndexStoragesOfDeletedTablets(tablet_dir_names);
  }

  // Validator should be created before tablets are open.
  tablet_metadata_validator_ = std::make_unique<TabletMetadataValidator>(LogPrefix(), this);

  // Switch state to MANAGER_RUNNING before opening tablets as apply of few ops might need the
  // manager to be in running state.
  {
    std::lock_guard lock(mutex_);
    allow_compaction_failures_for_tablet_ids_ = FLAGS_allow_compaction_failures_for_tablet_ids;
    if (!allow_compaction_failures_for_tablet_ids_.empty()) {
      LOG_WITH_PREFIX(INFO) << "Flag allow_compaction_failures_for_tablet_ids is set to: "
                            << allow_compaction_failures_for_tablet_ids_;
    }
    state_ = MANAGER_RUNNING;
  }

  // Before any OpenTablet runs: each one wakes the reconciler when its tablet is up.
  RETURN_NOT_OK(tier_migration_reconciler_->Init());

  // Now submit the "Open" task for each.
  {
    std::lock_guard lock(metas.ready_metas_mutex);

    // Only ready tablets are bootstrapped. Non-ready tablets below just roll forward a deletion or
    // register a tombstone, so they are excluded from the bootstrap wall-clock time.
    const auto num_startup_tablets = metas.ready_metas.size();
    const auto startup_tablets_pending =
        std::make_shared<std::atomic<size_t>>(num_startup_tablets);
    // Set before the web server starts, so a scrape never sees 0 while tablets are still pending.
    ts_startup_tablets_pending_bootstrap_->set_value(num_startup_tablets);
    const auto bootstrap_start = MonoTime::Now();
    // Also runs for a tablet whose bootstrap failed, so that both gauges still settle.
    const auto mark_startup_tablet_finished =
        [this, num_startup_tablets, startup_tablets_pending, bootstrap_start] {
          if (startup_tablets_pending->fetch_sub(1) == 1) {
            const auto elapsed = MonoTime::Now() - bootstrap_start;
            ts_bootstrap_wall_clock_time_us_->set_value(elapsed.ToMicroseconds());
            LOG_WITH_PREFIX(INFO) << "Finished bootstrap of " << num_startup_tablets
                                  << " startup tablets in " << elapsed.ToMilliseconds() << " ms";
          }
          // Decrement after the wall-clock time is set, so the pending gauge reaching 0 means the
          // wall-clock gauge is final.
          ts_startup_tablets_pending_bootstrap_->Decrement();
        };

    for (const RaftGroupMetadataPtr& meta : metas.ready_metas) {
      RegisterDataAndWalDir(
          fs_manager_, meta->table_id(), meta->raft_group_id(), meta->data_root_dir(),
          meta->wal_root_dir());
      scoped_refptr<TransitionInProgressDeleter> deleter;
      RETURN_NOT_OK(StartTabletStateTransition(
          meta->raft_group_id(), "opening tablet", &deleter));

      TabletPeerPtr tablet_peer = VERIFY_RESULT(CreateAndRegisterTabletPeer(meta, NEW_PEER));
      RETURN_NOT_OK(open_tablet_pool_->SubmitFunc(
          [this, meta, deleter, mark_startup_tablet_finished] {
            OpenTablet(meta, deleter, std::nullopt);
            mark_startup_tablet_finished();
          }));
    }
  }

  // After the OpenTablet tasks, we then handle the non ready tablets async.
  {
    std::lock_guard lock(metas.non_ready_metas_mutex);
    for (const RaftGroupMetadataPtr& meta : metas.non_ready_metas) {
      scoped_refptr<TransitionInProgressDeleter> deleter;
      RETURN_NOT_OK(StartTabletStateTransition(
          meta->raft_group_id(), "handle non ready tablet", &deleter));

      RETURN_NOT_OK(open_tablet_pool_->SubmitFunc(
          std::bind(&TSTabletManager::HandleNonReadyTabletOnStartup, this, meta, deleter)));
    }
  }

  // Background task initiation.
  const int32_t bg_superblock_flush_interval_secs = FLAGS_bg_superblock_flush_interval_secs;
  if (FLAGS_lazily_flush_superblock && bg_superblock_flush_interval_secs > 0) {
    superblock_flush_bg_task_.reset(new BackgroundTask(
        std::function<void()>([this]() { FlushDirtySuperblocks(); }), "tablet manager",
        "bg superblock flush",
        MonoDelta::FromSeconds(bg_superblock_flush_interval_secs).ToChronoMilliseconds()));
    RETURN_NOT_OK(superblock_flush_bg_task_->Init());
  }

  // The first run sets the interval to the earliest due check.
  quiescent_tablets_bg_task_ = std::make_unique<BackgroundTask>(
      [this] { EnterQuiescentModeForIdleTablets(); }, "tablet manager", "quiescent tablets", 1s);
  RETURN_NOT_OK(quiescent_tablets_bg_task_->Init());

  RETURN_NOT_OK(mem_manager_->Init());

  RETURN_NOT_OK(full_compaction_manager_->Init());

  RETURN_NOT_OK(tablet_metadata_validator_->Init());

  tablets_cleaner_ = std::make_unique<rpc::Poller>(
      LogPrefix(), std::bind(&TSTabletManager::CleanupSplitTablets, this));

  verify_tablet_data_poller_ = std::make_unique<rpc::Poller>(
      LogPrefix(), std::bind(&TSTabletManager::VerifyTabletData, this));

  data_size_metric_updater_ = std::make_unique<rpc::Poller>(
      LogPrefix(), [this]() { return ts_data_size_metrics_->Update(); });

  if (FLAGS_docdb_enable_sst_stats_collector) {
    RETURN_NOT_OK(ThreadPoolBuilder("sst-stats-resync")
                      .set_min_threads(1)
                      .set_max_threads(1)
                      .Build(&sst_stats_resync_pool_));
    sst_stats_resync_poller_ = std::make_unique<rpc::Poller>(
        LogPrefix(), std::bind(&TSTabletManager::ResyncSstStats, this));
  }

  metrics_emitter_ = std::make_unique<rpc::Poller>(
      LogPrefix(), std::bind(&TSTabletManager::EmitMetrics, this));

  index_backfill_generation_registry_reconciler_ = std::make_unique<rpc::Poller>(
      LogPrefix(), [this]() { ReconcileIndexBackfillGenerationRegistry(); });

  metrics_cleaner_ = std::make_unique<rpc::Poller>(
      LogPrefix(), std::bind(&TSTabletManager::CleanupOldMetrics, this));

  relinquish_leadership_poller_ = std::make_unique<rpc::Poller>(
      LogPrefix(), std::bind(&TSTabletManager::RelinquishLeadershipIfNeeded, this));

  waiting_txn_registry_poller_ = std::make_unique<rpc::Poller>(
      LogPrefix(), std::bind(&TSTabletManager::PollWaitingTxnRegistry, this));

  if (tablet_options_.block_cache) {
    vector_index_block_cache_ = std::make_shared<hnsw::BlockCache>(
        *tablet_options_.env,
        server_->mem_tracker(),
        server_->metric_entity(),
        *tablet_options_.block_cache
    );
  }

  return Status::OK();
}

Status TSTabletManager::RegisterServiceCallback(
    StatefulServiceKind service_kind, ConsensusChangeCallback callback) {
  std::lock_guard lock(service_registration_mutex_);
  SCHECK(
      !service_consensus_change_cb_.contains(service_kind), AlreadyPresent,
      "Service of kind $0 is already registered", StatefulServiceKind_Name(service_kind));

  service_consensus_change_cb_[service_kind] = callback;

  return Status::OK();
}

void TSTabletManager::ScanTabletDataDirsOnStartup() {
  const auto vector_index_infix = "." + docdb::kVectorIndexDirPrefix;
  decltype(startup_vector_index_storages_) vector_index_storages;
  for (const auto& data_root : fs_manager_->GetDataRootDirs()) {
    auto tables_dir = JoinPathSegments(data_root, FsManager::kRocksDBDirName);
    auto tables = fs_manager_->env()->GetChildren(tables_dir, ExcludeDots::kTrue);
    if (!tables.ok()) {
      LOG_WITH_PREFIX(WARNING)
          << "Failed to get tables in " << tables_dir << ": " << tables.status();
      continue;
    }
    for (const auto& table : *tables) {
      auto table_dir = JoinPathSegments(tables_dir, table);
      // A tablet's RocksDB dir and its sibling storage dirs: <tablet dir>.intents, .snapshots and
      // .vi-*.
      auto children = fs_manager_->env()->GetChildren(table_dir, ExcludeDots::kTrue);
      if (!children.ok()) {
        LOG_WITH_PREFIX(WARNING)
            << "Failed to list " << table_dir << ": " << children.status();
        continue;
      }
      for (const auto& child : *children) {
        auto vector_index_pos = child.find(vector_index_infix);
        if (vector_index_pos != std::string::npos) {
          vector_index_storages[child.substr(0, vector_index_pos)].push_back(
              JoinPathSegments(table_dir, child));
        }
        auto checkpoints_dir = JoinPathSegments(
            table_dir, child, RemoteBootstrapSession::kCheckpointsDir);
        if (fs_manager_->env()->FileExists(checkpoints_dir)) {
          LOG_WITH_PREFIX(INFO) << "Cleaning up checkpoints dir: " << yb::ToString(checkpoints_dir);
          auto status = fs_manager_->env()->DeleteRecursively(checkpoints_dir);
          WARN_NOT_OK(status, Format("Cleanup of checkpoints dir $0 failed", checkpoints_dir));
        }
      }
    }
  }
  std::lock_guard lock(startup_vector_index_storages_mutex_);
  startup_vector_index_storages_ = std::move(vector_index_storages);
}

void TSTabletManager::DeleteStartupVectorIndexStoragesOfDeletedTablets(
    const std::unordered_set<std::string>& tablet_dir_names) {
  auto* env = fs_manager_->env();
  std::lock_guard lock(startup_vector_index_storages_mutex_);
  for (auto it = startup_vector_index_storages_.begin();
       it != startup_vector_index_storages_.end();) {
    const auto& [tablet_dir_name, paths] = *it;
    if (tablet_dir_names.contains(tablet_dir_name)) {
      ++it;
      continue;
    }
    for (const auto& path : paths) {
      // A tablet whose superblock is missing but whose RocksDB dir is still there was not deleted,
      // e.g. its superblock is on a data root that is not mounted.
      if (env->DirExists(JoinPathSegments(DirName(path), tablet_dir_name))) {
        continue;
      }
      LOG_WITH_PREFIX(INFO) << "Deleting vector index storage of a deleted tablet: " << path;
      WARN_NOT_OK(
          env->DeleteRecursively(path), Format("Failed to delete vector index storage $0", path));
    }
    it = startup_vector_index_storages_.erase(it);
  }
}

void TSTabletManager::DeleteStartupUnlistedVectorIndexStorages(
    const tablet::RaftGroupMetadata& meta) {
  const auto tablet_dir_name = BaseName(meta.rocksdb_dir());
  std::vector<std::string> paths;
  {
    std::lock_guard lock(startup_vector_index_storages_mutex_);
    auto it = startup_vector_index_storages_.find(tablet_dir_name);
    if (it == startup_vector_index_storages_.end()) {
      return;
    }
    paths = std::move(it->second);
    startup_vector_index_storages_.erase(it);
  }
  // Only the storage names: the paths are checked against meta's rocksdb_dir, so a leftover on
  // another data root is skipped.
  std::vector<std::string> storage_names;
  storage_names.reserve(paths.size());
  for (const auto& path : paths) {
    storage_names.push_back(BaseName(path).substr(tablet_dir_name.size() + 1));
  }
  meta.DeleteUnlistedVectorIndexStorages(storage_names);
}

// Schedules a background task if the interval is > 0.
void TSTabletManager::StartScheduledTask(
    rpc::Poller* task, const std::string& name, MonoDelta interval) {
  if (interval > 0s) {
    task->Start(&server_->messenger()->scheduler(), interval);
    LOG(INFO) << Format("$0 task started with interval $1", name, interval);
  } else {
    LOG(INFO) << Format("$0 task is disabled because interval is <= 0", name);
  }
}

Status TSTabletManager::Start() {
  StartScheduledTask(
      tablets_cleaner_.get(), "Split tablets cleanup",
      FLAGS_cleanup_split_tablets_interval_sec * 1s);
  StartScheduledTask(
      verify_tablet_data_poller_.get(), "Tablet data verification",
      FLAGS_verify_tablet_data_interval_sec * 1s);
  StartScheduledTask(metrics_emitter_.get(), "Metrics emitter", 1s);
  StartScheduledTask(
      metrics_cleaner_.get(), "Old metrics cleanup",
      FLAGS_cleanup_metrics_interval_sec * 1s);
  StartScheduledTask(
      relinquish_leadership_poller_.get(), "Relinquish leadership when needed",
      FLAGS_xcluster_lease_relinquish_leadership_check_interval_ms * 1ms);
  StartScheduledTask(
      data_size_metric_updater_.get(), "Data size metric updater",
      FLAGS_data_size_metric_updater_interval_sec * 1s);
  StartScheduledTask(
      index_backfill_generation_registry_reconciler_.get(),
      "Index-backfill generation registry reconcile",
      FLAGS_index_backfill_generation_registry_reconcile_interval_sec * 1s);
  if (sst_stats_resync_poller_) {
    StartScheduledTask(
        sst_stats_resync_poller_.get(), "SST statistics resync",
        FLAGS_docdb_sst_stats_resync_interval_sec * 1s);
  }

  if (waiting_txn_registry_) {
    waiting_txn_registry_poller_->Start(
        &server_->messenger()->scheduler(), FLAGS_send_wait_for_report_interval_ms * 1ms);
  }

  return Status::OK();
}

void TSTabletManager::RelinquishLeadershipIfNeeded() {
  if (!persistence_gate_->ShouldRelinquishLeadership()) {
    return;
  }
  // Stepping down takes each leader's Raft lock, so it runs on the Raft pool rather than on the
  // scheduler's thread, one sweep at a time.
  if (relinquish_leadership_running_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  auto status = raft_pool_->SubmitFunc([this] {
    StepDownLocalLeaders();
    relinquish_leadership_running_.store(false, std::memory_order_release);
  });
  if (!status.ok()) {
    relinquish_leadership_running_.store(false, std::memory_order_release);
    YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 10)
        << "Failed to submit leadership relinquishment: " << status;
  }
}

void TSTabletManager::StepDownLocalLeaders() {
  // A graceful step-down whose protege lags waits protege_synchronization_timeout_ms before
  // handing over anyway, and asking again restarts that wait, so each leader is asked once, and
  // again only after well past that wait, in case that step-down did not happen.
  const auto retry_interval = std::max<CoarseDuration>(
      5s, 2ms * FLAGS_protege_synchronization_timeout_ms);
  const auto now = CoarseMonoClock::Now();
  for (const auto& peer : GetTabletPeers()) {
    // The lease can return, or shutdown start, while a sweep over many tablets runs.
    if (IsShutdownStarted() || !persistence_gate_->ShouldRelinquishLeadership()) {
      return;
    }

    // GetTabletPeers() includes leaders that are not ready, e.g., without a leader lease because
    // their followers are not acknowledging in time.  A peer that is shutting down is left alone.
    if (peer->state() != tablet::RaftGroupStatePB::RUNNING ||
        peer->LeaderStatus() == consensus::LeaderStatus::NOT_LEADER) {
      continue;
    }

    const auto& tablet_id = peer->tablet_id();
    // A new entry holds the clock's epoch, i.e., never asked.
    auto& last_asked = relinquish_step_down_requests_[tablet_id];
    if (now < last_asked + retry_interval) {
      continue;
    }
    last_asked = now;

    auto consensus = peer->GetRaftConsensus();
    if (!consensus.ok()) {
      continue;
    }
    // No new leader is named, so StepDown hands leadership to the best caught-up follower.  If that
    // follower cannot lead either, it refuses the election, and this replica's own veto keeps it
    // from taking leadership back.
    //
    // A leader that refuses YSQL writes is worth replacing even mid remote bootstrap, at the risk
    // of that remote bootstrap having to be redone.
    consensus::LeaderStepDownRequestPB req;
    req.set_tablet_id(tablet_id);
    req.set_dest_uuid(server_->permanent_uuid());
    consensus::LeaderStepDownResponsePB resp;
    LOG_WITH_PREFIX(DETAIL) << "Stepping down as leader of tablet " << tablet_id
                            << ": this TServer holds no xCluster-guarded information lease";
    auto status = (*consensus)->StepDown(
        &req, &resp, consensus::IgnorePeersInTransition::kTrue);
    if (status.ok() && resp.has_error()) {
      if (resp.error().code() == TabletServerErrorPB::NOT_THE_LEADER) {
        // Lost leadership since LeaderStatus() above.
        continue;
      }
      status = StatusFromPB(resp.error().status());
    }
    WARN_NOT_OK(status, Format("Failed to step down as leader of tablet $0", tablet_id));
  }
}

void TSTabletManager::CleanupSplitTablets() {
  VLOG_WITH_PREFIX_AND_FUNC(3) << "looking for tablets to cleanup...";
  auto tablet_peers = GetTabletPeers();
  for (const auto& tablet_peer : tablet_peers) {
    if (tablet_peer->CanBeDeleted()) {
      const auto& tablet_id = tablet_peer->tablet_id();
      if (PREDICT_FALSE(FLAGS_TEST_skip_deleting_split_tablets)) {
        LOG_WITH_PREFIX(INFO) << Format("Skipped triggering delete of tablet $0", tablet_id);
      } else {
        LOG_WITH_PREFIX(INFO) << Format("Triggering delete of tablet $0", tablet_id);
        client().DeleteNotServingTablet(
            tablet_peer->tablet_id(), [tablet_id](const Status& status) {
              LOG(INFO) << Format("Tablet $0 deletion result: $1", tablet_id, status);
            });
      }
    }
  }
}

Status TSTabletManager::WaitForAllBootstrapsToFinish(MonoDelta timeout) {
  CHECK_EQ(state(), MANAGER_RUNNING);

  if (!open_tablet_pool_->WaitFor(timeout)) {
    return STATUS(TimedOut, "Timeout waiting for all bootstraps to finish");
  }

  Status s = Status::OK();

  SharedLock<RWMutex> shared_lock(mutex_);
  for (const TabletMap::value_type& entry : tablet_map_) {
    if (entry.second->state() == tablet::FAILED) {
      if (s.ok()) {
        s = entry.second->error();
      }
    }
  }

  return s;
}

Result<scoped_refptr<TransitionInProgressDeleter>>
TSTabletManager::StartTabletStateTransitionForCreation(const TabletId& tablet_id) {
  scoped_refptr<TransitionInProgressDeleter> deleter;
  SharedLock<RWMutex> lock(mutex_);
  TRACE("Acquired tablet manager lock");

  // Sanity check that the tablet isn't already registered.
  if (LookupTabletUnlocked(tablet_id) != nullptr) {
    return STATUS(AlreadyPresent, "Tablet already registered", tablet_id);
  }

  RETURN_NOT_OK(StartTabletStateTransition(tablet_id, "creating tablet", &deleter));

  return deleter;
}

Result<TabletPeerPtr> TSTabletManager::CreateNewTablet(
    const tablet::TableInfoPtr& table_info,
    const string& tablet_id,
    const dockv::Partition& partition,
    RaftConfigPB config,
    const bool colocated,
    const std::vector<SnapshotScheduleId>& snapshot_schedules,
    const std::unordered_set<StatefulServiceKind>& hosted_services,
    const std::string& target_storage_tier) {
  LOG_WITH_FUNC(INFO) << "Table: " << table_info->ToString();

  SCOPED_WAIT_STATUS(CreatingNewTablet);
  if (state() != MANAGER_RUNNING) {
    return STATUS_FORMAT(IllegalState, "Manager is not running: $0", state());
  }
  CHECK(IsRaftConfigMember(server_->instance_pb().permanent_uuid(), config));

  for (int i = 0; i < config.peers_size(); ++i) {
    const auto& config_peer = config.peers(i);
    CHECK(config_peer.has_member_type());
  }

  // Set the initial opid_index for a RaftConfigPB to -1.
  config.set_committed_op_index(consensus::kInvalidOpIdIndex);

  scoped_refptr<TransitionInProgressDeleter> deleter =
      VERIFY_RESULT(StartTabletStateTransitionForCreation(tablet_id));

  // Create the metadata.
  TRACE("Creating new metadata...");
  string data_root_dir;
  string wal_root_dir;
  GetAndRegisterDataAndWalDir(
      fs_manager_, table_info->table_id, tablet_id, &data_root_dir, &wal_root_dir,
      target_storage_tier);
  fs_manager_->SetTabletPathByDataPath(tablet_id, data_root_dir);
  auto create_result = RaftGroupMetadata::CreateNew(tablet::RaftGroupMetadataData {
    .fs_manager = fs_manager_,
    .table_info = table_info,
    .raft_group_id = tablet_id,
    .partition = partition,
    .tablet_data_state = TABLET_DATA_READY,
    .colocated = colocated,
    .snapshot_schedules = snapshot_schedules,
    .hosted_services = hosted_services,
    .target_storage_tier = target_storage_tier,
  }, data_root_dir, wal_root_dir);
  if (!create_result.ok()) {
    UnregisterDataWalDir(table_info->table_id, tablet_id, data_root_dir, wal_root_dir);
  }
  RETURN_NOT_OK_PREPEND(create_result, "Couldn't create tablet metadata")
  RaftGroupMetadataPtr meta = std::move(*create_result);
  LOG(INFO) << TabletLogPrefix(tablet_id)
            << "Created tablet metadata for table: " << table_info->table_id << ", key bounds: " <<
            meta->MakeKeyBounds().ToString();

  // We must persist the consensus metadata to disk before starting a new
  // tablet's TabletPeer and Consensus implementation.
  std::unique_ptr<ConsensusMetadata> cmeta = VERIFY_RESULT_PREPEND(
      ConsensusMetadata::Create(
          fs_manager_, tablet_id, fs_manager_->uuid(), config, consensus::kMinimumTerm),
      "Unable to create new ConsensusMeta for tablet " + tablet_id);
  TabletPeerPtr new_peer = VERIFY_RESULT(CreateAndRegisterTabletPeer(meta, NEW_PEER));

  // We can run this synchronously since there is nothing to bootstrap.
  RETURN_NOT_OK(open_tablet_pool_->SubmitFunc(std::bind(
      &TSTabletManager::OpenTablet, this, meta, deleter, std::nullopt)));

  return new_peer;
}

struct TabletCreationMetadata {
  TabletId tablet_id;
  scoped_refptr<TransitionInProgressDeleter> transition_deleter;
  dockv::Partition partition;
  docdb::KeyBounds key_bounds;
  RaftGroupMetadataPtr raft_group_metadata;
  OpId retryable_requests_flushed_op_id;
};

namespace {

// Creates SplitTabletsCreationMetadata for N new tablets for `tablet` splitting based on request.
SplitTabletsCreationMetadata PrepareTabletCreationMetadataForSplit(
    const tablet::SplitTabletRequestPB& request, const tablet::Tablet& tablet) {
  const auto new_tablet_ids = GetSplitChildTabletIds(request);
  const auto split_partition_keys = GetSplitPartitionKeys(request);
  const auto split_encoded_keys = GetSplitEncodedKeys(request);
  const int num_split_tablets = narrow_cast<int>(new_tablet_ids.size());
  CHECK_EQ(num_split_tablets - 1, split_partition_keys.size());
  CHECK_EQ(num_split_tablets - 1, split_encoded_keys.size());

  const auto source_partition = tablet.metadata()->partition();
  const auto& source_key_bounds = tablet.key_bounds();
  SplitTabletsCreationMetadata metas;
  metas.reserve(num_split_tablets);
  for (int i = 0; i < num_split_tablets; ++i) {
    TabletCreationMetadata meta;
    meta.tablet_id = new_tablet_ids[i];
    // TODO(nway-tsplit): How does hash bucket population change with N-way split? For binary
    // splits, we seemed to simply copy from source partition.
    meta.partition = *source_partition;
    meta.partition.set_partition_key_start(GetVectorItemOrDefault(
        split_partition_keys, i - 1, source_partition->partition_key_start()));
    meta.partition.set_partition_key_end(GetVectorItemOrDefault(
        split_partition_keys, i, source_partition->partition_key_end()));
    meta.key_bounds.lower.Reset(GetVectorItemOrDefault(
        split_encoded_keys, i - 1, source_key_bounds.lower.AsSlice()));
    meta.key_bounds.upper.Reset(GetVectorItemOrDefault(
        split_encoded_keys, i, source_key_bounds.upper.AsSlice()));
    metas.push_back(std::move(meta));
  }

  return metas;
}

}  // namespace

Status TSTabletManager::CleanUpSubtabletIfExistsOnDisk(
    const RaftGroupMetadata& source_tablet_meta, const TabletId& tablet_id, Env* env) {
  // Delete on-disk data for a tablet that was partially created as part of a split / clone op.
  // TODO(tsplit): add test for this.
  const auto data_dir = source_tablet_meta.GetSubRaftGroupDataDir(tablet_id);
  if (env->FileExists(data_dir)) {
    LOG(INFO) << Format("Cleaning up data dir ($0) for subtablet ($1)", data_dir, tablet_id);
    RETURN_NOT_OK_PREPEND(
        env->DeleteRecursively(data_dir),
        Format("Unable to recursively delete data dir for tablet $0", tablet_id));
  }
  RETURN_NOT_OK(Log::DeleteOnDiskData(
      env, tablet_id, source_tablet_meta.GetSubRaftGroupWalDir(tablet_id),
      fs_manager_->uuid()));
  RETURN_NOT_OK(ConsensusMetadata::DeleteOnDiskData(fs_manager_, tablet_id));
  return Status::OK();
}

Status TSTabletManager::StartSubtabletsSplit(
    const RaftGroupMetadata& source_tablet_meta, SplitTabletsCreationMetadata* tcmetas) {
  auto* const env = fs_manager_->env();

  auto iter = tcmetas->begin();
  while (iter != tcmetas->end()) {
    const auto& subtablet_id = iter->tablet_id;

    auto transition_deleter_result = StartTabletStateTransitionForCreation(subtablet_id);
    if (transition_deleter_result.ok()) {
      iter->transition_deleter = *transition_deleter_result;
    } else if (transition_deleter_result.status().IsAlreadyPresent()) {
      // State transition for sub tablet with subtablet_id could be already registered because its
      // remote bootstrap (from already split parent tablet leader) is in progress.
      // TODO(asrivastava): We can also get this error as a result of a slow delete of a partially
      // created tablet. We would fail the subsequent restore so it's not a huge issue for clone,
      // but we should eventually fix this for tablet splitting.
      iter = tcmetas->erase(iter);
      continue;
    } else {
      return transition_deleter_result.status();
    }

    // Try to load metadata from previous not completed split.
    if (fs_manager_->LookupTablet(subtablet_id)) {
      auto load_result = RaftGroupMetadata::Load(fs_manager_, subtablet_id);
      if (load_result.ok() && CanServeTabletData((*load_result)->tablet_data_state())) {
        // Sub tablet has been already created and ready during previous split attempt at this node
        // or as a result of remote bootstrap from another node, no need to re-create.
        iter = tcmetas->erase(iter);
        continue;
      }
    }

    RETURN_NOT_OK(CleanUpSubtabletIfExistsOnDisk(source_tablet_meta, subtablet_id, env));
    ++iter;
  }
  return Status::OK();
}

void TSTabletManager::CreatePeerAndOpenTablet(
    const tablet::RaftGroupMetadataPtr& meta,
    const scoped_refptr<TransitionInProgressDeleter>& deleter,
    std::optional<OpId> split_child_flushed_op_id) {
  Status s = ResultToStatus(CreateAndRegisterTabletPeer(meta, NEW_PEER));
  if (!s.ok()) {
    s = s.CloneAndPrepend("Failed to create and register tablet peer");
    if (s.IsShutdownInProgress()) {
      // If shutdown is in progress, it is not a failure to not being able to create and register
      // tablet peer.
      LOG_WITH_PREFIX(WARNING) << s;
    } else {
      LOG_WITH_PREFIX(DFATAL) << s;
    }
    return;
  }
  s = open_tablet_pool_->SubmitFunc(std::bind(
      &TSTabletManager::OpenTablet, this, meta, deleter, split_child_flushed_op_id));
  if (!s.ok()) {
    s = s.CloneAndPrepend(Format("Failed to schedule opening tablet $0", meta->raft_group_id()));
    if (s.IsShutdownInProgress()) {
      // open_tablet_pool_ is shut down by StartShutdown() before the manager state transitions
      // from MANAGER_STARTED_QUIESCING to MANAGER_QUIESCING, so the deferred apply task that
      // brought us here (submitted by ApplyTabletSplit / DoApplyCloneTablet onto apply_pool_)
      // can legitimately land in this branch during tserver shutdown.
      //
      // This is safe and not a data-loss path: the new tablet's RaftGroupMetadata was already
      // flushed in TABLET_DATA_READY state, the parent was flushed in TABLET_DATA_SPLIT_COMPLETED
      // (for SPLIT_OP), and the SPLIT_OP / CLONE_OP itself was committed via Raft before we got
      // here. On the next tserver start, the bootstrap path will discover the on-disk metadata
      // and open the new tablet normally.
      LOG_WITH_PREFIX(WARNING)
          << s << "; this can happen during tserver shutdown and is not a data-loss path: "
                  "the new tablet's metadata is persisted and will be opened on restart.";
    } else {
      LOG_WITH_PREFIX(DFATAL) << s;
    }
    return;
  }
}

Status TSTabletManager::ApplyTabletSplit(
    tablet::SplitOperation* operation, log::Log* raft_log,
    std::optional<RaftConfigPB> committed_raft_config) {
  if (PREDICT_FALSE(FLAGS_TEST_crash_before_apply_tablet_split_op)) {
    LOG(FATAL) << "Crashing due to FLAGS_TEST_crash_before_apply_tablet_split_op";
  }

  if (!IsOperational()) {
    return STATUS_FORMAT(IllegalState, "Manager is not running: $0", state());
  }

  const auto& split_op_id = operation->op_id();
  SCHECK_FORMAT(
      split_op_id.valid() && !split_op_id.empty(), InvalidArgument,
      "Incorrect ID for SPLIT_OP: $0", operation->ToString());
  auto tablet = VERIFY_RESULT(operation->tablet_safe());
  const auto tablet_id = tablet->tablet_id();
  const auto* request = operation->request();
  const auto request_pb = request->ToGoogleProtobuf();
  const auto new_tablet_ids = GetSplitChildTabletIds(*request);

  SCHECK_EQ(
      request->tablet_id(), tablet_id, IllegalState,
      Format(
          "Unexpected SPLIT_OP $0 designated for tablet $1 to be applied to tablet $2",
          split_op_id, request->tablet_id(), tablet_id));

  for (size_t i = 0; i < new_tablet_ids.size(); ++i) {
    SCHECK_NE(
      tablet_id, new_tablet_ids[i], IllegalState,
      Format(
          "The SPLIT_OP $0 destination tablet ID $1 (index $2) is the same as source tablet ID $3",
          split_op_id, new_tablet_ids[i], i, tablet_id));
  }

  LOG_WITH_PREFIX(INFO) << "Tablet " << tablet_id << " split operation " << split_op_id
                        << " apply started";

  auto tablet_peer = VERIFY_RESULT(GetTablet(tablet_id));
  if (raft_log == nullptr) {
    raft_log = VERIFY_RESULT(tablet_peer->GetRaftConsensus())->log().get();
  }
  if (!committed_raft_config) {
    committed_raft_config =
        VERIFY_RESULT(tablet_peer->GetRaftConsensus())->CommittedConfigUnlocked();
  }

  MAYBE_FAULT(FLAGS_TEST_fault_crash_in_split_before_log_flushed);
  TEST_PAUSE_IF_FLAG(TEST_pause_apply_tablet_split);

  auto& meta = *CHECK_NOTNULL(tablet->metadata());

  if (meta.tablet_data_state() == TABLET_DATA_SPLIT_COMPLETED) {
    LOG_WITH_PREFIX(INFO) << "Tablet " << tablet_id
                          << " split operation has been trivially applied, "
                          << "because tablet is already in TABLET_DATA_SPLIT_COMPLETED state";
    return Status::OK();
  }

  // TODO(tsplit): We can later implement better per-disk distribution during compaction of split
  // tablets.
  const auto table_id = meta.table_id();
  const auto data_root_dir =
      VERIFY_RESULT(GetAssignedRootDirForTablet(TabletDirType::kData, table_id, tablet_id));
  const auto wal_root_dir =
      VERIFY_RESULT(GetAssignedRootDirForTablet(TabletDirType::kWal, table_id, tablet_id));

  if (FLAGS_TEST_apply_tablet_split_inject_delay_ms > 0) {
    LOG(INFO) << "TEST: ApplyTabletSplit: injecting delay of "
              << FLAGS_TEST_apply_tablet_split_inject_delay_ms << " ms for "
              << AsString(*operation);
    std::this_thread::sleep_for(FLAGS_TEST_apply_tablet_split_inject_delay_ms * 1ms);
    LOG(INFO) << "TEST: ApplyTabletSplit: delay finished";
  }

  auto tcmetas = PrepareTabletCreationMetadataForSplit(request_pb, *tablet);

  RETURN_NOT_OK(StartSubtabletsSplit(meta, &tcmetas));

  for (const auto& tcmeta : tcmetas) {
    RegisterDataAndWalDir(fs_manager_, table_id, tcmeta.tablet_id, data_root_dir, wal_root_dir);
    fs_manager_->SetTabletPathByDataPath(tcmeta.tablet_id, data_root_dir);
  }

  CancelableScopeExit unregister_wal_se{[&] {
      for (const auto& tcmeta : tcmetas) {
        UnregisterDataWalDir(table_id, tcmeta.tablet_id, data_root_dir, wal_root_dir);
      }
  }};

  LOG_WITH_PREFIX(INFO) << "Using Raft config: " << committed_raft_config->ShortDebugString();

  for (auto& tcmeta : tcmetas) {
    const auto& new_tablet_id = tcmeta.tablet_id;

    // Copy raft group metadata.
    tcmeta.raft_group_metadata = VERIFY_RESULT(tablet->CreateSplitChildTablet(
        new_tablet_id, tcmeta.partition, tcmeta.key_bounds, split_op_id,
        operation->hybrid_time()));
    LOG(INFO) << TabletLogPrefix(new_tablet_id) << "Created raft group metadata for table: "
              << table_id << ", key bounds: " << tcmeta.key_bounds.ToString()
              << ", split_generation: " << tcmeta.raft_group_metadata->split_generation();

    // Store consensus metadata.
    auto cmeta = ConsensusMetadata::CreateUnflushed(
        fs_manager_, new_tablet_id, fs_manager_->uuid(), committed_raft_config.value(),
        split_op_id.term);
    if (request->has_split_parent_leader_uuid()) {
      cmeta->set_leader_uuid(request->split_parent_leader_uuid().ToBuffer());
    }
    cmeta->set_split_parent_tablet_id(tablet_id);
    RETURN_NOT_OK(cmeta->Flush());

    const auto& dest_wal_dir = tcmeta.raft_group_metadata->wal_dir();
    // CopyTo requires a committed op; split_op_id is, because we only get here when applying it.
    RETURN_NOT_OK(raft_log->CopyTo(dest_wal_dir, split_op_id, new_tablet_id));

    MAYBE_FAULT(FLAGS_TEST_fault_crash_in_split_after_log_copied);

    tcmeta.raft_group_metadata->set_tablet_data_state(TABLET_DATA_READY);
    RETURN_NOT_OK(tcmeta.raft_group_metadata->Flush());

    auto flushed_op_id = tablet_peer->CopyBootstrapStateForTabletSplit(dest_wal_dir);
    if (flushed_op_id.ok()) {
      tcmeta.retryable_requests_flushed_op_id = *flushed_op_id;
    } else {
      // This can happen if e.g., enable_flush_retryable_requests is off, or the parent does not
      // have a flushed bootstrap state.
      LOG(WARNING) << TabletLogPrefix(new_tablet_id)
                   << "Failed to copy bootstrap state for tablet split: "
                   << flushed_op_id.status();
    }
  }

  if (PREDICT_FALSE(FLAGS_TEST_crash_before_source_tablet_mark_split_done)) {
    LOG(FATAL) << "Crashing due to FLAGS_TEST_crash_before_source_tablet_mark_split_done";
  }

  meta.SetSplitDone(split_op_id, new_tablet_ids);
  RETURN_NOT_OK(meta.Flush());

  tablet->SplitDone();

  if (PREDICT_FALSE(FLAGS_TEST_crash_after_tablet_split_completed)) {
    LOG(FATAL) << "Crashing due to FLAGS_TEST_crash_after_tablet_split_completed";
  }

  for (auto& tcmeta : tcmetas) {
    // Call CreatePeerAndOpenTablet asynchronously to avoid write-locking TSTabletManager::mutex_
    // here since apply of SPLIT_OP is done under ReplicaState lock and this could lead to deadlock
    // in case of reverse lock order in some other thread.
    // See https://github.com/yugabyte/yugabyte-db/issues/4312 for more details.
    RETURN_NOT_OK(apply_pool_->SubmitFunc(std::bind(
        &TSTabletManager::CreatePeerAndOpenTablet, this, tcmeta.raft_group_metadata,
        tcmeta.transition_deleter, tcmeta.retryable_requests_flushed_op_id)));
  }

  unregister_wal_se.Cancel();
  LOG_WITH_PREFIX(INFO) << "Tablet " << tablet_id << " split operation has been applied";
  ts_split_op_apply_->Increment();
  return Status::OK();
}

Status TSTabletManager::DoApplyCloneTablet(
    tablet::CloneOperation* operation, log::Log* raft_log,
    std::optional<RaftConfigPB> committed_raft_config) {
  if (FLAGS_TEST_fail_apply_clone_op) {
    return STATUS(
        RuntimeError, "Failing DoApplyCloneTablet due to FLAGS_TEST_fail_apply_clone_op");
  }

  auto clone_op_id = operation->op_id();
  const auto source_tablet = VERIFY_RESULT(operation->tablet_safe());
  const auto source_table = VERIFY_RESULT(source_tablet->GetTableInfo(kColocationIdNotSet));
  const auto source_tablet_id = source_tablet->tablet_id();
  const auto* request = operation->request();
  const auto source_snapshot_id = VERIFY_RESULT(
      FullyDecodeTxnSnapshotId(request->source_snapshot_id()));
  const auto target_snapshot_id = VERIFY_RESULT(
      FullyDecodeTxnSnapshotId(request->target_snapshot_id()));
  const auto target_table_id = request->target_table_id().ToBuffer();
  const auto target_tablet_id = request->target_tablet_id().ToBuffer();
  const auto target_namespace_name = request->target_namespace_name().ToBuffer();
  const auto target_namespace_id = request->target_namespace_id().ToBuffer();
  const auto target_pg_table_id = request->target_pg_table_id().ToBuffer();
  const auto target_skip_table_tombstone_check =
      request->target_skip_table_tombstone_check();
  const std::optional<qlexpr::IndexInfo> target_table_index_info =
      request->has_target_index_info() ?
      std::make_optional<qlexpr::IndexInfo>(
          request->target_index_info().ToGoogleProtobuf(), operation->hybrid_time()) :
      std::nullopt;
  Schema target_schema;
  dockv::PartitionSchema target_partition_schema;
  RETURN_NOT_OK(SchemaFromPB(request->target_schema().ToGoogleProtobuf(), &target_schema));
  RETURN_NOT_OK(dockv::PartitionSchema::FromPB(
      request->target_partition_schema().ToGoogleProtobuf(),
      target_schema, &target_partition_schema));

  auto tablet_peer = VERIFY_RESULT(GetTablet(source_tablet_id));
  if (raft_log == nullptr) {
    raft_log = VERIFY_RESULT(tablet_peer->GetRaftConsensus())->log().get();
  }
  if (!committed_raft_config) {
    committed_raft_config =
        VERIFY_RESULT(tablet_peer->GetRaftConsensus())->CommittedConfigUnlocked();
  }
  // Set op_id of the raft config to the same as we would for a fresh tablet. This is required
  // because a change config will use the current op id of 0 (since the tablet has no data). If the
  // committed config has a higher op id, the change config fails.
  committed_raft_config->set_committed_op_index(consensus::kInvalidOpIdIndex);

  // State transition for clone target could be already registered because it is remote
  // bootstrapping from an existing quorum. We would ideally avoid this by passing
  // clone_request_seq_no everywhere we call StartRemoteBootstrap (which would cause the RBS to be
  // rejected instead), but it is worth having this check to be safe.
  // TODO(anubhav): go through StartRemoteBootstrap calls and add clone_request_seq_no wherever
  //                possible.
  auto transition_deleter_result = StartTabletStateTransitionForCreation(target_tablet_id);
  if (!transition_deleter_result.ok()) {
    auto status = transition_deleter_result.status();
    if (!status.IsAlreadyPresent()) {
      return status;
    }
    // TODO(asrivastava): We can also get this error as a result of a slow delete of a partially
    // created tablet. We would fail the subsequent restore so it's not a huge issue for clone, but
    // we should fix this for tablet splitting.
    LOG_WITH_PREFIX(INFO) << "Clone target tablet is already present or in transition: " << status;
    return Status::OK();
  }

  // Data and WAL dirs should be the same as the source tablet so we can hard link SSTs.
  const auto& source_meta = *CHECK_NOTNULL(source_tablet->metadata());
  RETURN_NOT_OK(CleanUpSubtabletIfExistsOnDisk(
      source_meta, target_tablet_id, fs_manager_->env()));
  string data_root_dir = source_meta.data_root_dir();
  string wal_root_dir = source_meta.wal_root_dir();
  RegisterDataAndWalDir(
      fs_manager_, target_table_id, target_tablet_id, data_root_dir, wal_root_dir);
  fs_manager_->SetTabletPathByDataPath(target_tablet_id, data_root_dir);

  CancelableScopeExit unregister_wal_se{[&] {
    UnregisterDataWalDir(target_table_id, target_tablet_id, data_root_dir, wal_root_dir);
  }};

  std::unique_ptr<ConsensusMetadata> cmeta = VERIFY_RESULT(ConsensusMetadata::Create(
      fs_manager_, target_tablet_id, fs_manager_->uuid(), *committed_raft_config,
      consensus::kMinimumTerm /* current_term */));
  cmeta->set_clone_source_info(request->clone_request_seq_no(), source_tablet_id);
  RETURN_NOT_OK(cmeta->Flush());

  auto log_prefix = consensus::MakeTabletLogPrefix(target_tablet_id, server_->permanent_uuid());
  auto target_table = std::make_shared<tablet::TableInfo>(
      log_prefix,
      tablet::Primary(source_table->primary()),
      target_table_id,
      target_namespace_name,
      target_namespace_id,
      source_table->table_name,
      source_table->table_type,
      /* Fixed by restore, but we need it to get partition_schema so might as well set it. */
      target_schema,
      // Cloned index IDs from the master. The source index_map still names the clone source.
      qlexpr::IndexMap(request->target_indexes()),
      std::move(target_table_index_info),
      source_table->schema_version, /* fixed by restore */
      target_partition_schema,
      operation->op_id(),
      operation->hybrid_time(),
      target_pg_table_id,
      tablet::SkipTableTombstoneCheck(target_skip_table_tombstone_check));
  std::vector<tablet::TableInfoPtr> colocated_tables_infos;

  for (auto& colocated_table : ToRepeatedPtrField(request->colocated_tables())) {
    LOG(INFO) << Format(
        "Adding table $0 to the tablet: $1", colocated_table.table_id(), target_tablet_id);
    // The master leaves the hybrid time of colocated_tables entries unset. A vector index only
    // takes intent applies committed after it, so an invalid one keeps every transactional write to
    // the clone out of the index. Set before loading: it is also the vector index birth time.
    if (!colocated_table.hybrid_time()) {
      colocated_table.set_hybrid_time(operation->hybrid_time().ToPB());
    }
    colocated_tables_infos.push_back(VERIFY_RESULT(
        tablet::TableInfo::LoadFromPB(log_prefix, target_table_id, colocated_table)));
  }
  // Setup raft group metadata. If we crash between here and when we set the tablet data state to
  // TABLET_DATA_READY, the tablet will be deleted on the next bootstrap.
  tablet::RaftGroupMetadataData target_meta_data{
      .fs_manager = fs_manager_,
      .table_info = target_table,
      .raft_group_id = target_tablet_id,
      .partition = *source_meta.partition(),
      .tablet_data_state = TABLET_DATA_INIT_STARTED,
      .colocated = source_meta.colocated(),
      .snapshot_schedules = {},
      .hosted_services = {},
      .colocated_tables_infos = colocated_tables_infos,
      .target_storage_tier = source_meta.target_storage_tier(),
  };
  auto target_meta =
      VERIFY_RESULT(RaftGroupMetadata::CreateNew(target_meta_data, data_root_dir, wal_root_dir));
  // Create target parent table directory if required.
  auto target_parent_table_dir = DirName(target_meta->snapshots_dir());
  RETURN_NOT_OK_PREPEND(
      fs_manager_->CreateDirIfMissingAndSync(target_parent_table_dir),
      Format("Failed to create RocksDB table directory $0", target_parent_table_dir));
  auto target_snapshot_dir = JoinPathSegments(
      VERIFY_RESULT(target_meta->TopSnapshotsDir()), target_snapshot_id.ToString());

  // Copy or create the snapshot into the target snapshot directory.
  if (request->clone_from_active_rocksdb()) {
    RETURN_NOT_OK_PREPEND(source_tablet->snapshots().Create(tablet::CreateSnapshotData {
        .snapshot_hybrid_time = operation->hybrid_time(),
        .hybrid_time = operation->hybrid_time(),
        .op_id = clone_op_id,
        .snapshot_dir = target_snapshot_dir,
        .schedule_id = SnapshotScheduleId::Nil(),
    }), Format("Could not create from active rocksdb of tablet $0", source_tablet_id));
  } else {
    auto source_snapshot_dir = JoinPathSegments(VERIFY_RESULT(
        source_tablet->metadata()->TopSnapshotsDir()), source_snapshot_id.ToString());
    LOG(INFO) << Format("Hard-linking from $0 to $1", source_snapshot_dir, target_snapshot_dir);
    RETURN_NOT_OK(CopyDirectory(
        fs_manager_->env(), source_snapshot_dir, target_snapshot_dir,
        CopyOption::kUseHardLinks, CopyOption::kCreateIfMissing, CopyOption::kRecursive));
  }

  if (PREDICT_FALSE(FLAGS_TEST_crash_before_clone_target_marked_ready)) {
    LOG(FATAL) << "Crashing due to FLAGS_TEST_crash_before_clone_target_marked_ready";
  }
  // Mark this tablet as ready now that we have copied the snapshot files.
  target_meta->set_tablet_data_state(TABLET_DATA_READY);
  RETURN_NOT_OK(target_meta->Flush());

  // Call CreatePeerAndOpenTablet asynchronously to avoid write-locking TSTabletManager::mutex_
  // here since apply of CLONE_OP is done under ReplicaState lock and this could lead to deadlock
  // in case of reverse lock order in some other thread.
  // See https://github.com/yugabyte/yugabyte-db/issues/4312 for more details.
  RETURN_NOT_OK(apply_pool_->SubmitFunc(std::bind(
      &TSTabletManager::CreatePeerAndOpenTablet, this, target_meta, *transition_deleter_result,
      std::nullopt)));
  unregister_wal_se.Cancel();

  return Status::OK();
}

Status TSTabletManager::ApplyCloneTablet(
    tablet::CloneOperation* operation, log::Log* raft_log,
    std::optional<RaftConfigPB> committed_raft_config) {
  // The semantics of clone op are different from most operations. During apply, a clone op will:
  // 1. ATTEMPT to create a clone of source tablet AND
  // 2. Set last_attempted_clone_seq_no_ to clone_request_seq_no
  // Thus, a clone op that has failed to create a target tablet will still apply successfully.
  // As long as applying the clone op affects each replica of the source tablet in the same way,
  // the invariant that applying the same op to identical replicas A and B will yield identical
  // replicas A' and B' is maintained. Since the only way the clone op modifies the source tablet
  // is to set last_attempted_clone_seq_no_, this assumption is met.

  if (!IsOperational()) {
    return STATUS_FORMAT(IllegalState, "Manager is not running: $0", state());
  }

  auto source_tablet = VERIFY_RESULT(operation->tablet_safe());
  const auto source_tablet_id = source_tablet->tablet_id();
  const auto clone_request_seq_no = operation->request()->clone_request_seq_no();

  auto& source_meta = *CHECK_NOTNULL(source_tablet->metadata());
  if (source_meta.HasAttemptedClone(clone_request_seq_no)) {
    LOG_WITH_PREFIX(INFO) << Format(
        "Clone operation for tablet $0 has been trivially applied because clone was already "
        "attempted with the same seq no ($1)", source_tablet_id, clone_request_seq_no);
    return Status::OK();
  }

  LOG(INFO) << Format(
      "Starting apply of clone op with seq_no $0 on source T $1 P $3 to target T $2 P $3",
      clone_request_seq_no, source_tablet_id, operation->request()->target_tablet_id(),
      fs_manager_->uuid());
  auto status = DoApplyCloneTablet(operation, raft_log, committed_raft_config);
  if (!status.ok()) {
    if (FLAGS_TEST_expect_clone_apply_failure) {
      LOG(INFO) << "Failed to apply clone tablet: " << status;
    } else {
      LOG(DFATAL) << "Failed to apply clone tablet: " << status;
    }
  }

  if (PREDICT_FALSE(FLAGS_TEST_crash_before_mark_clone_attempted)) {
    LOG(FATAL) << "Crashing due to FLAGS_TEST_crash_before_mark_clone_attempted";
  }
  source_meta.MarkClonesAttemptedUpTo(clone_request_seq_no);
  RETURN_NOT_OK(source_meta.Flush());
  LOG_WITH_PREFIX(INFO) << Format(
      "Clone operation for tablet $0 with seq_no $1 has been marked as attempted", source_tablet_id,
      clone_request_seq_no);
  return Status::OK();
}

string LogPrefix(const string& tablet_id, const string& uuid) {
  return "T " + tablet_id + " P " + uuid + ": ";
}

Status CheckLeaderTermNotLower(
    const string& tablet_id,
    const string& uuid,
    int64_t leader_term,
    int64_t last_logged_term) {
  if (PREDICT_FALSE(leader_term < last_logged_term)) {
    Status s = STATUS(InvalidArgument,
        Format("Leader has replica of tablet $0 with term $1 lower than last "
               "logged term $2 on local replica. Rejecting remote bootstrap request",
               tablet_id, leader_term, last_logged_term));
    LOG(WARNING) << LogPrefix(tablet_id, uuid) << "Remote bootstrap: " << s;
    return s;
  }
  return Status::OK();
}

Status HandleReplacingStaleTablet(
    RaftGroupMetadataPtr meta,
    TabletPeerPtr old_tablet_peer,
    const string& tablet_id,
    const string& uuid,
    const int64_t& leader_term) {
  TabletDataState data_state = meta->tablet_data_state();
  switch (data_state) {
    case TABLET_DATA_COPYING: {
      // This should not be possible due to the transition_in_progress_ "lock".
      LOG(FATAL) << LogPrefix(tablet_id, uuid) << " Remote bootstrap: "
                 << "Found tablet in TABLET_DATA_COPYING state during StartRemoteBootstrap()";
    }
    case TABLET_DATA_TOMBSTONED: {
      RETURN_NOT_OK(old_tablet_peer->CheckShutdownOrNotStarted());
      int64_t last_logged_term = meta->tombstone_last_logged_opid().term;
      RETURN_NOT_OK(CheckLeaderTermNotLower(tablet_id,
                                            uuid,
                                            leader_term,
                                            last_logged_term));
      break;
    }
    case TABLET_DATA_SPLIT_COMPLETED:
    case TABLET_DATA_READY: {
      if (tablet_id == master::kSysCatalogTabletId) {
        LOG(FATAL) << LogPrefix(tablet_id, uuid) << " Remote bootstrap: "
                   << "Found tablet in " << TabletDataState_Name(data_state)
                   << " state during StartRemoteBootstrap()";
      }
      // There's a valid race here that can lead us to come here:
      // 1. Leader sends a second remote bootstrap request as a result of receiving a
      // TABLET_NOT_FOUND from this tserver while it was in the middle of a remote bootstrap.
      // 2. The remote bootstrap request arrives after the first one is finished, and it is able to
      // grab the mutex.
      // 3. This tserver finds that it already has the metadata for the tablet, and determines that
      // it needs to replace the tablet setting replacing_tablet to true.
      // In this case, the master can simply ignore this error.
      return STATUS_FORMAT(
          IllegalState, "Tablet $0 in $1 state", tablet_id, TabletDataState_Name(data_state));
    }
    default: {
      return STATUS(IllegalState,
          Format("Found tablet $0 in unexpected state $1 for remote bootstrap.",
                 tablet_id, TabletDataState_Name(data_state)));
    }
  }

  return Status::OK();
}

Status TSTabletManager::StartRemoteBootstrap(const StartRemoteBootstrapRequestPB& req) {
  const TabletId& tablet_id = req.tablet_id();
  TEST_SYNC_POINT_CALLBACK(
      "TSTabletManager::StartRemoteBootstrap", const_cast<TabletId*>(&tablet_id));
  if (FLAGS_reject_rbs_for_deleted_tablet) {
    SharedLock<RWMutex> shared_lock(mutex_);
    SCHECK(
        !deleted_tablet_ids_.contains(tablet_id), IllegalState,
        "Cannot bootstrap a new tablet replica for a previously deleted tablet replica.");
  }
  const PeerId& bootstrap_peer_uuid = req.bootstrap_source_peer_uuid();
  const auto& kLogPrefix = TabletLogPrefix(tablet_id);
  const auto& private_addr = req.bootstrap_source_private_addr()[0].host();
  scoped_refptr<TransitionInProgressDeleter> deleter;

  LongOperationTracker tracker("StartRemoteBootstrap", 5s);

  // RegisterRemoteClientAndLookupTablet increments num_tablets_being_remote_bootstrapped_ and
  // populates bootstrap_source_addresses_ before looking up the tablet. Define this
  // ScopeExit before calling RegisterRemoteClientAndLookupTablet so that if it fails,
  // we cleanup as expected.
  num_tablet_peers_undergoing_rbs_->Increment();
  auto decrement_num_session = ScopeExit([this, &private_addr]() {
    DecrementRemoteSessionCount(private_addr, &remote_bootstrap_clients_);
    num_tablet_peers_undergoing_rbs_->Decrement();
  });
  TabletPeerPtr old_tablet_peer = VERIFY_RESULT(RegisterRemoteClientAndLookupTablet(
      tablet_id, private_addr, kLogPrefix, &remote_bootstrap_clients_,
      std::bind(
          &TSTabletManager::StartTabletStateTransition, this, tablet_id,
          Format("remote bootstrapping tablet from peer $0", bootstrap_peer_uuid), &deleter)));

  bool replacing_tablet = old_tablet_peer != nullptr;
  bool has_faulty_drive = fs_manager_->has_faulty_drive();
  if (has_faulty_drive && !replacing_tablet) {
    return STATUS(ServiceUnavailable,
                  "Reject RBS because tserver cannot create new tablet if there is faulty drive. "
                  "If the faulty drive has been fixed, the tserver needs to be restarted for "
                  "the FSManager state to be refreshed");
  }

  RaftGroupMetadataPtr meta = replacing_tablet ? old_tablet_peer->tablet_metadata() : nullptr;

  HostPort bootstrap_peer_addr = HostPortFromPB(DesiredHostPort(
      req.bootstrap_source_broadcast_addr(), req.bootstrap_source_private_addr(),
      req.bootstrap_source_cloud_info(), server_->MakeCloudInfoPB()));

  auto rbs_source_role = "LEADER";
  ServerRegistrationPB tablet_leader_peer_conn_info;
  if (!req.is_served_by_tablet_leader()) {
    *tablet_leader_peer_conn_info.mutable_broadcast_addresses() =
        req.tablet_leader_broadcast_addr();
    *tablet_leader_peer_conn_info.mutable_private_rpc_addresses() =
        req.tablet_leader_private_addr();
    *tablet_leader_peer_conn_info.mutable_cloud_info() = req.tablet_leader_cloud_info();
    rbs_source_role = "FOLLOWER";
  }

  int64_t leader_term = req.caller_term();

  if (replacing_tablet) {
    // Make sure the existing tablet peer is shut down and tombstoned.
    RETURN_NOT_OK(HandleReplacingStaleTablet(meta,
                                             old_tablet_peer,
                                             tablet_id,
                                             fs_manager_->uuid(),
                                             leader_term));
  }

  auto rb_client = InitRemoteClient<RemoteBootstrapClient>(
      kLogPrefix, tablet_id, bootstrap_peer_uuid, bootstrap_peer_addr.ToString(),
      kDebugBootstrapString, [this] { return IsShutdownStarted(); });

  if (replacing_tablet) {
    RETURN_NOT_OK(rb_client->SetTabletToReplace(meta, leader_term));
  }

  TEST_PAUSE_IF_FLAG(TEST_pause_before_remote_bootstrap);

  // Download and persist the remote superblock in TABLET_DATA_COPYING state.
  RETURN_NOT_OK(rb_client->Start(
      bootstrap_peer_uuid,
      &server_->proxy_cache(),
      bootstrap_peer_addr,
      tablet_leader_peer_conn_info,
      req.has_pending_config_op_id() ? OpId::FromPB(req.pending_config_op_id()) : OpId(),
      &meta,
      this));

  // From this point onward, the superblock is persisted in TABLET_DATA_COPYING
  // state, and we need to tombstone the tablet if additional steps prior to
  // getting to a TABLET_DATA_READY state fail.

  if (PREDICT_FALSE(FLAGS_TEST_simulate_already_present_in_remote_bootstrap)) {
    LOG_WITH_PREFIX(INFO)
        << "Simulating AlreadyPresent error in TSTabletManager::StartRemoteBootstrap.";
    return STATUS(AlreadyPresent, "failed");
  }

  // Registering a non-initialized TabletPeer offers visibility through the Web UI.
  TabletPeerPtr tablet_peer = VERIFY_RESULT(
        CreateAndRegisterTabletPeer(meta, replacing_tablet ? REPLACEMENT_PEER : NEW_PEER));
  MarkTabletBeingRemoteBootstrapped(tablet_peer->tablet_id(),
      tablet_peer->tablet_metadata()->table_id());
  // Set the bootstrap source info for the peer's status listener for external visibility.
  tablet_peer->status_listener()->SetStatusPrefix(
      Format("Bootstrap Source: $0 ($1) [$2]",
             bootstrap_peer_uuid, bootstrap_peer_addr, rbs_source_role));

  // TODO: If we ever make this method asynchronous, we need to move this code somewhere else.
  auto se = ScopeExit([this, tablet_peer] {
    UnmarkTabletBeingRemoteBootstrapped(tablet_peer->tablet_id(),
        tablet_peer->tablet_metadata()->table_id());
  });

  // Download all of the remote files.
  TOMBSTONE_NOT_OK(rb_client->FetchAll(tablet_peer->status_listener()),
                   meta,
                   fs_manager_->uuid(),
                   "Remote bootstrap: Unable to fetch data from remote peer " +
                       bootstrap_peer_uuid + " (" + bootstrap_peer_addr.ToString() + ")",
                   this);

  MAYBE_FAULT(FLAGS_TEST_fault_crash_after_rb_files_fetched);

  // Write out the last files to make the new replica visible and update the
  // TabletDataState in the superblock to TABLET_DATA_READY.
  TOMBSTONE_NOT_OK(rb_client->Finish(),
                   meta,
                   fs_manager_->uuid(),
                   "Remote bootstrap: Failed calling Finish()",
                   this);

  MAYBE_FAULT(FLAGS_TEST_fault_crash_after_rb_finish_before_open);

  AtomicFlagSleepMs(&FLAGS_TEST_sleep_before_open_remote_bootstrapped_tablet_ms);

  LOG(INFO) << kLogPrefix << "Remote bootstrap: Opening tablet";
  OpenTablet(meta, nullptr, std::nullopt);
  // If OpenTablet fails, tablet_peer->error() will be set.
  RETURN_NOT_OK(ShutdownAndTombstoneTabletPeerNotOk(
      tablet_peer->error(), tablet_peer, meta, fs_manager_->uuid(),
      "Remote bootstrap: OpenTablet() failed", this));

  LOG(INFO) << kLogPrefix << "Remote bootstrap for tablet ended successfully";

  // Since the above call to OpenTablet succeeded, the peer's consensus would have been started.
  // On receiving the consensus requests from this PRE_VOTER peer, the leader tries to catch the
  // peer up by sending required ops and then promotes it to VOTER state. If the tserver is
  // shutting down we never want to burn the full 30s config-change-role timeout: the peer's
  // consensus is also shutting down and will not accept the leader's UpdateConsensus promoting
  // it to VOTER, so the wait is guaranteed to time out, exceeding the 30s budget that
  // WaitForRemoteSessionsToEnd (called from StartShutdown) allows the RBS to finish in.
  auto status = rb_client->VerifyChangeRoleSucceeded(
      VERIFY_RESULT(tablet_peer->GetConsensus()));
  if (status.IsShutdownInProgress()) {
    LOG_WITH_PREFIX(INFO) << status;
  } else if (!status.ok()) {
    YB_LOG_EVERY_N_SECS(WARNING, 60)
        << "Peer not promoted from PRE_[VOTER/OBSERVER] after successful remote bootstrap, "
        << "could be indicative of either a lagging peer which the leader is unable to bring "
        << "back to speed as it could have GC'ed the required logs, or could be a consensus/quorum "
        << "related issue.";
  }

  WARN_NOT_OK(rb_client->Remove(), "Remove remote bootstrap sessions failed");

  return Status::OK();
}

Status TSTabletManager::StartRemoteSnapshotTransfer(
    const StartRemoteSnapshotTransferRequestPB& req) {
  const TabletId& tablet_id = req.tablet_id();
  const PeerId& source_uuid = req.source_peer_uuid();
  const auto& kLogPrefix = TabletLogPrefix(tablet_id);
  const auto& private_addr = req.source_private_addr()[0].host();
  const auto& source_addr = HostPortFromPB(DesiredHostPort(
      req.source_broadcast_addr(), req.source_private_addr(), req.source_cloud_info(),
      server_->MakeCloudInfoPB()));

  LongOperationTracker tracker("StartRemoteSnapshotTransfer", 5s);

  // RegisterRemoteClientAndLookupTablet increments num_remote_snapshot_transfer_clients_ and
  // populates snapshot_transfer_source_addresses_ before looking up the tablet. Define this
  // ScopeExit before calling RegisterRemoteClientAndLookupTablet so that if it fails,
  // we cleanup as expected.
  auto decrement_num_session = ScopeExit([this, &private_addr]() {
    DecrementRemoteSessionCount(private_addr, &snapshot_transfer_clients_);
  });
  TabletPeerPtr tablet = VERIFY_RESULT(RegisterRemoteClientAndLookupTablet(
      tablet_id, private_addr, kLogPrefix, &snapshot_transfer_clients_));

  SCHECK(tablet, InvalidArgument, Format("Could not find tablet $0", tablet_id));
  const auto& rocksdb_dir = tablet->tablet_metadata()->rocksdb_dir();

  auto remote_snapshot_client = InitRemoteClient<RemoteSnapshotTransferClient>(
      kLogPrefix, tablet_id, source_uuid, source_addr.ToString(), kDebugSnapshotTransferString,
      [this] { return IsShutdownStarted(); });

  // Download and persist the remote superblock.
  RETURN_NOT_OK(remote_snapshot_client->Start(
      &server_->proxy_cache(), source_uuid, source_addr, rocksdb_dir));

  // Download the remote file specified in the request.
  auto snapshot_id = SnapshotIdToString(req.snapshot_id());
  auto new_snapshot_id =
      req.has_new_snapshot_id() ? SnapshotIdToString(req.new_snapshot_id()) : snapshot_id;
  RETURN_NOT_OK_PREPEND(
      remote_snapshot_client->FetchSnapshot(snapshot_id, new_snapshot_id),
      "remote snapshot transfer: Unable to fetch data from remote tablet " + source_uuid + " (" +
          source_addr.ToString() + ")");

  RETURN_NOT_OK(remote_snapshot_client->Finish());

  WARN_NOT_OK(remote_snapshot_client->Remove(), "Remove remote snapshot transfer session failed");

  return Status::OK();
}

// Create and register a new TabletPeer, given tablet metadata.
Result<TabletPeerPtr> TSTabletManager::CreateAndRegisterTabletPeer(
    const RaftGroupMetadataPtr& meta,
    RegisterTabletPeerMode mode,
    MarkDirtyAfterRegister mark_dirty_after_register) {
  const string& tablet_id = meta->raft_group_id();
  TabletPeerPtr tablet_peer(new tablet::TabletPeer(
      meta,
      local_peer_pb_,
      scoped_refptr<server::Clock>(server_->clock()),
      fs_manager_->uuid(),
      Bind(&TSTabletManager::ApplyChange, Unretained(this), tablet_id),
      metric_registry_,
      this,
      persistence_gate_.get(),
      server_->client_future()));
  std::lock_guard lock(mutex_);
  RETURN_NOT_OK(RegisterTabletUnlocked(tablet_id, tablet_peer, mode));
  if (mark_dirty_after_register) {
    InsertOrDie(&dirty_tablets_, tablet_id, TabletReportState{next_report_seq_});
  }
  return tablet_peer;
}

Status TSTabletManager::DeleteTablet(
    const string& tablet_id, TabletDataState delete_type,
    tablet::ShouldAbortActiveTransactions should_abort_active_txns,
    const std::optional<int64_t>& cas_config_opid_index_less_or_equal, bool hide_only,
    bool keep_data, std::optional<TabletServerErrorPB::Code>* error_code,
    std::optional<TransactionId>&& exclude_aborting_txn_id,
    DeleteTabletResponsePB* resp) {
  TEST_PAUSE_IF_FLAG(TEST_pause_delete_tablet);

  if (delete_type != TABLET_DATA_DELETED && delete_type != TABLET_DATA_TOMBSTONED) {
    return STATUS(
        InvalidArgument,
        "DeleteTablet() requires an argument that is one of "
        "TABLET_DATA_DELETED or TABLET_DATA_TOMBSTONED",
        Format("Given: $0 ($1)", TabletDataState_Name(delete_type), delete_type));
  }

  TRACE("Deleting tablet $0", tablet_id);

  TabletPeerPtr tablet_peer;
  scoped_refptr<TransitionInProgressDeleter> deleter;
  {
    // Acquire the lock in exclusive mode as we'll add a entry to the
    // transition_in_progress_ map.
    std::lock_guard lock(mutex_);
    TRACE("Acquired tablet manager lock");
    RETURN_NOT_OK(CheckRunningUnlocked(error_code));

    tablet_peer = LookupTabletUnlocked(tablet_id);
    if (!tablet_peer) {
      *error_code = TabletServerErrorPB::TABLET_NOT_FOUND;
      return STATUS(NotFound, "Tablet not found", tablet_id);
    }
    // Sanity check that the tablet's deletion isn't already in progress
    Status s = StartTabletStateTransition(tablet_id, "deleting tablet", &deleter);
    if (PREDICT_FALSE(!s.ok())) {
      *error_code = TabletServerErrorPB::TABLET_NOT_RUNNING;
      return s;
    }
  }

  // If the tablet is already deleted, the CAS check isn't possible because
  // consensus and therefore the log is not available.
  TabletDataState data_state = tablet_peer->tablet_metadata()->tablet_data_state();
  bool tablet_deleted = (data_state == TABLET_DATA_DELETED || data_state == TABLET_DATA_TOMBSTONED);

  // If a tablet peer is in the FAILED state, then we need to be able to tombstone or delete this
  // tablet. If the tablet is tombstoned, then this TS can be remote bootstrapped with the same
  // tablet.
  bool tablet_failed = tablet_peer->state() == RaftGroupStatePB::FAILED;

  // They specified an "atomic" delete. Check the committed config's opid_index.
  // TODO: There's actually a race here between the check and shutdown, but
  // it's tricky to fix. We could try checking again after the shutdown and
  // restarting the tablet if the local replica committed a higher config
  // change op during that time, or potentially something else more invasive.
  if (cas_config_opid_index_less_or_equal && !tablet_deleted && !tablet_failed) {
    auto consensus_result = tablet_peer->GetConsensus();
    if (!consensus_result) {
      *error_code = TabletServerErrorPB::TABLET_NOT_RUNNING;
      return consensus_result.status();
    }
    RaftConfigPB committed_config = consensus_result.get()->CommittedConfig();
    if (committed_config.committed_op_index() > *cas_config_opid_index_less_or_equal) {
      *error_code = TabletServerErrorPB::CAS_FAILED;
      // The master sent DeleteTablet with a stale cas_config_opid_index_less_or_equal: its
      // in-memory view of this tablet's committed config was behind ours. This happens, for
      // example, when the master computed the CAS from prev_cstate in its eviction loop but
      // the target replica had already applied a newer config via WAL replay during remote
      // bootstrap. Re-mark the tablet dirty so the next heartbeat re-reports our current
      // consensus state; the master will then re-evaluate eviction with up-to-date data and
      // (if still warranted) re-issue DeleteTablet with a fresh CAS. Without this, the
      // master gives up on a single-shot CAS_FAILED and the replica wedges until something
      // else dirties the tablet.
      MarkTabletDirty(
          tablet_id,
          std::make_shared<consensus::StateChangeContext>(
              consensus::StateChangeReason::DELETE_TABLET_CAS_FAILED));
      return STATUS(IllegalState, Format("Request specified cas_config_opid_index_less_or_equal"
                                         " of $0 but the committed config has opid_index of $1",
                                         *cas_config_opid_index_less_or_equal,
                                         committed_config.committed_op_index()));
    }
  }

  RaftGroupMetadataPtr meta = tablet_peer->tablet_metadata();

  // Add tablet metadata that is common to all delete paths.
  if (resp != nullptr) {
    resp->set_table_name(meta->table_name());
    resp->set_prev_data_state(data_state);
  }

  if (hide_only) {
    meta->SetHidden(true);
    if (resp != nullptr) {
      resp->set_final_data_state(meta->tablet_data_state());
    }
    return meta->Flush();
  }
  // Shut the peer down. We cannot use TabletPeer::TEST_Shutdown here: this runs on an RPC handler
  // thread, and if another thread (e.g. the tserver shutdown sequence) already initiated the peer's
  // shutdown, blocking in TabletPeer::WaitUntilShutdown until it reaches SHUTDOWN would deadlock --
  // that other thread may be joining this RPC threadpool before it drives CompleteShutdown. So we
  // drive CompleteShutdown ourselves when we initiate the shutdown, and otherwise poll while
  // bailing out if the tablet manager itself starts shutting down. See issue #32211.
  auto shutdown_initiated = tablet_peer->StartShutdown(
      tablet::DisableFlushOnShutdown::kTrue, tablet::AbortOps(should_abort_active_txns));
  if (should_abort_active_txns) {
    tablet_peer->AbortActiveTransactions(std::move(exclude_aborting_txn_id));
  }
  if (shutdown_initiated) {
    tablet_peer->CompleteShutdown();
  } else {
    const auto kPollInterval = MonoDelta::FromMilliseconds(10);
    while (tablet_peer->state() != tablet::RaftGroupStatePB::SHUTDOWN) {
      if (IsShutdownStarted()) {
        return STATUS(
            ShutdownInProgress,
            "Tablet manager is shutting down while waiting for concurrent tablet shutdown");
      }
      SleepFor(kPollInterval);
    }
  }

  auto last_logged_opid = tablet_peer->GetLatestLogEntryOpId();

  // Record the directories this delete is about to touch (before any removal)
  // The set mirrors the directories handled by RaftGroupMetadata::DeleteTabletData
  // and Log::DeleteOnDiskData (wal).

  if (resp != nullptr) {
    std::vector<std::string> tracked_dirs;
    tracked_dirs.push_back(meta->rocksdb_dir());
    tracked_dirs.push_back(meta->intents_rocksdb_dir());
    tracked_dirs.push_back(meta->wal_dir());
    tracked_dirs.push_back(meta->snapshots_dir());
    // Tiered storage: include each non-home tier disk's per-tablet dir (slot 0 == rocksdb_dir).
    for (const auto& tp : meta->tier_paths()) {
      if (tp.path != meta->rocksdb_dir()) {
        tracked_dirs.push_back(tp.path);
      }
    }
    for (auto& dir : meta->vector_index_dirs()) {
      tracked_dirs.push_back(std::move(dir));
    }
    for (const auto& path : tracked_dirs) {
      resp->add_directories()->set_path(path);
    }
  }

  if (!keep_data) {
    Status s = DeleteTabletData(meta,
                                delete_type,
                                fs_manager_->uuid(),
                                last_logged_opid,
                                this,
                                fs_manager_);
    if (PREDICT_FALSE(!s.ok())) {
      s = s.CloneAndPrepend(Format("Unable to delete on-disk data from tablet $0",
                                   tablet_id));
      LOG(WARNING) << s.ToString();
      tablet_peer->SetFailed(s);
      return s;
    }

    tablet_peer->status_listener()->StatusMessage("Deleted tablet blocks from disk");
  }

  // Check that the directories were actually deleted.
  if (resp != nullptr) {
    auto* env = fs_manager_->env();
    for (auto& dir : *resp->mutable_directories()) {
      dir.set_still_present_after(!dir.path().empty() && env->FileExists(dir.path()));
    }
    resp->set_final_data_state(meta->tablet_data_state());
  }

  // We only remove DELETED tablets from the tablet map.
  if (delete_type == TABLET_DATA_DELETED) {
    std::lock_guard lock(mutex_);
    RETURN_NOT_OK(CheckRunningUnlocked(error_code));
    CHECK_EQ(1, tablet_map_.erase(tablet_id)) << tablet_id;
    dirty_tablets_.erase(tablet_id);
    deleted_tablet_ids_.insert(tablet_id);
    ForgetIndexBackfillGeneration(tablet_id, meta);
  }

  // We unregister TOMBSTONED tablets in addition to DELETED tablets because they do not have
  // any more data on disk, so we shouldn't count these tablets when load balancing the disks.
  UnregisterDataWalDir(meta->table_id(),
                       tablet_id,
                       meta->data_root_dir(),
                       meta->wal_root_dir());

  return Status::OK();
}

Status TSTabletManager::CheckRunningUnlocked(
    std::optional<TabletServerErrorPB::Code>* error_code) const {
  if (state_ == MANAGER_RUNNING) {
    return Status::OK();
  }
  *error_code = TabletServerErrorPB::TABLET_NOT_RUNNING;
  return STATUS(
      ServiceUnavailable,
      Format("Tablet Manager is not running: $0", TSTabletManagerStatePB_Name(state_)));
}

// NO_THREAD_SAFETY_ANALYSIS because this analysis does not work with unique_lock.
Status TSTabletManager::StartTabletStateTransition(
    const string& tablet_id,
    const string& reason,
    scoped_refptr<TransitionInProgressDeleter>* deleter) NO_THREAD_SAFETY_ANALYSIS {
  std::unique_lock<std::mutex> lock(transition_in_progress_mutex_);
  const auto emplace_result = transition_in_progress_.emplace(tablet_id, reason);
  if (!emplace_result.second) {
    return STATUS_FORMAT(
        AlreadyPresent, "State transition of tablet $0 already in progress: $1", tablet_id,
        *emplace_result.first);
  }
  deleter->reset(new TransitionInProgressDeleter(
      &transition_in_progress_, &transition_in_progress_mutex_, tablet_id));
  return Status::OK();
}

bool TSTabletManager::IsTabletInTransition(const TabletId& tablet_id) const {
  std::lock_guard lock(transition_in_progress_mutex_);
  return transition_in_progress_.contains(tablet_id);
}

Status TSTabletManager::OpenTabletMeta(const string& tablet_id,
                                       RaftGroupMetadataPtr* metadata) {
  LOG(INFO) << "Loading metadata for tablet " << tablet_id;
  TRACE("Loading metadata...");
  auto load_result = RaftGroupMetadata::Load(fs_manager_, tablet_id);
  RETURN_NOT_OK_PREPEND(load_result,
                        Format("Failed to load tablet metadata for tablet id $0", tablet_id));
  TRACE("Metadata loaded");
  metadata->swap(*load_result);
  return Status::OK();
}

#ifdef __linux__
namespace {

// Returns the per-DB Cgroup* for |meta|, or nullptr if QoS is off / not applicable.
// Also registers the DB name for metrics on first call. Does NOT set any cgroup on tablet
// components -- callers are responsible for that.
Result<Cgroup*> GetPerDbCgroup(const RaftGroupMetadata& meta, TServerCgroupManager* cm) {
  if (!cm) return nullptr;
  if (meta.table_type() != PGSQL_TABLE_TYPE) return nullptr;
  auto namespace_id = meta.namespace_id();
  if (namespace_id.empty()) return nullptr;
  auto db_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(namespace_id));
  if (FLAGS_qos_system_dbs_use_shared_pool && IsQosSystemDatabaseOid(db_oid)) {
    return nullptr;
  }
  cm->RegisterDbName(db_oid, meta.namespace_name());
  return &VERIFY_RESULT_REF(cm->CgroupForDb(db_oid));
}

Status MaybeAssignPerDbCgroups(
    TabletPeer* tablet_peer, tablet::Tablet* tablet,
    const RaftGroupMetadata& meta, TServerCgroupManager* cm) {
  auto* cgroup = VERIFY_RESULT(GetPerDbCgroup(meta, cm));
  if (!cgroup) return Status::OK();

  if (FLAGS_qos_consensus_per_db_cgroups) {
    tablet_peer->SetPerDbCgroup(cgroup);
  }
  if (FLAGS_qos_compaction_per_db_cgroups) {
    tablet->SetRocksDbTaskCgroup(cgroup);
  }
  return Status::OK();
}

} // namespace
#endif

void TSTabletManager::OpenTablet(
    const RaftGroupMetadataPtr& meta,
    const scoped_refptr<TransitionInProgressDeleter>& deleter,
    std::optional<OpId> split_child_flushed_op_id) {
  string tablet_id = meta->raft_group_id();
  TRACE_EVENT1("tserver", "TSTabletManager::OpenTablet",
               "tablet_id", tablet_id);

  TabletPeerPtr tablet_peer = CHECK_RESULT(GetTablet(tablet_id));
  TabletPeerWeakPtr peer_weak_ptr(tablet_peer);

  tablet::TabletPtr tablet;
  scoped_refptr<Log> log;
  const string kLogPrefix = TabletLogPrefix(tablet_id);

  // Tiered storage: repair (if needed) and persist the path_id this tablet's regular DB should
  // target for new flushes/compactions, before the DB is actually opened below. OpenTablet is
  // the point every path that can make meta's cached target_tier_path_id stale passes
  // through before opening RocksDB, so repairing it here means every other tiered-storage code
  // path (flush, compaction, AlterTabletTier) can trust what's persisted in meta, with one
  // exception: a target tier with no disks on this node cannot be repaired, and its stale path_id
  // stays in use. Only the AlterTabletTier handler re-checks it (IsTargetTierPathIdValid); the
  // DB open, compactions and reconciler passes do not (follow-up work).
  auto resolved_target_path_id = ResolveTargetTierPathId(meta);
  if (!resolved_target_path_id.ok()) {
    LOG(DFATAL) << kLogPrefix << "Failed to resolve tiered-storage target path_id: "
                << resolved_target_path_id.status();
    tablet_peer->SetFailed(resolved_target_path_id.status());
    return;
  }

  LOG(INFO) << kLogPrefix << "Bootstrapping tablet";
  TRACE("Bootstrapping tablet");

  std::unique_ptr<ConsensusMetadata> cmeta;
  auto s = ConsensusMetadata::Load(
      meta->fs_manager(), tablet_id, meta->fs_manager()->uuid(), &cmeta);
  if (!s.ok()) {
    LOG(DFATAL) << kLogPrefix << "Tablet failed to load consensus meta data: " << s;
    tablet_peer->SetFailed(s);
    return;
  }

  consensus::ConsensusBootstrapInfo bootstrap_info;
  bool bootstrap_retryable_requests = true;

  auto bootstrap_state_manager = std::make_shared<tablet::TabletBootstrapStateManager>(
      tablet_id, fs_manager_, meta->wal_dir());
  s = bootstrap_state_manager->Init();
  if(!s.ok()) {
    LOG(DFATAL) << kLogPrefix << "Tablet failed to init bootstrap state manager: " << s;
    tablet_peer->SetFailed(s);
    return;
  }

  consensus::RetryableRequests retryable_requests(
      mem_manager_->FindOrCreateOverheadMemTrackerForTablet(cmeta->tablet_id()), kLogPrefix);
  retryable_requests.SetServerClock(server_->Clock());
  retryable_requests.SetRequestTimeout(FLAGS_retryable_request_timeout_secs);

  if (FLAGS_TEST_wait_for_split_parent_running_on_open && cmeta->has_split_parent_tablet_id()) {
    s = WaitFor(
        [this, &cmeta] { return GetTabletRetryableRequests(cmeta->split_parent_tablet_id()).ok(); },
        30s * kTimeMultiplier, "split parent running");
    if (!s.ok()) {
      tablet_peer->SetFailed(s);
      return;
    }
  }

  // Copying is only valid before the child has replicated writes of its own. Every other open
  // rebuilds retryable requests from the child's bootstrap state and WAL, which includes the
  // parent's WAL up to the split op.
  if (split_child_flushed_op_id && FLAGS_enable_copy_retryable_requests_from_parent &&
      cmeta->has_split_parent_tablet_id()) {
    TEST_SYNC_POINT("TSTabletManager::OpenTablet:CopyRetryableRequestsFromParent");
    auto parent_tablet_requests = GetTabletRetryableRequests(cmeta->split_parent_tablet_id());
    if (parent_tablet_requests.ok()) {
      retryable_requests.CopyFrom(*parent_tablet_requests, *split_child_flushed_op_id);
      bootstrap_retryable_requests = false;
    } else {
      LOG(INFO) << kLogPrefix << "Failed to get tablet retryable requests: "
                << ResultToStatus(parent_tablet_requests);
    }
  }
  // Create metadata cache if its not created yet.
  auto metadata_cache = YBMetaDataCache();
  if (!metadata_cache) {
    metadata_cache = CreateYBMetaDataCache();
  }

  LOG_TIMING_PREFIX(INFO, kLogPrefix, "bootstrapping tablet") {
    // Read flag before CAS to avoid TSAN race conflict with GetAllFlags.
    if (FLAGS_TEST_force_single_tablet_failure &&
        CompareAndSetFlag(&FLAGS_TEST_force_single_tablet_failure,
                          true /* expected */, false /* val */)) {
      LOG(WARNING) << "Setting the state of a tablet to FAILED";
      tablet_peer->SetFailed(STATUS(InternalError, "Setting tablet to failed state for test",
                                    tablet_id));
      return;
    }

    // TODO: handle crash mid-creation of tablet? do we ever end up with a
    // partially created tablet here?
    s = tablet_peer->SetBootstrapping();
    if (!s.ok()) {
      LOG(DFATAL) << kLogPrefix << "Tablet failed to set bootstrapping: " << s;
      tablet_peer->SetFailed(s);
      return;
    }
    TEST_PAUSE_IF_FLAG(TEST_pause_after_set_bootstrapping);

    rocksdb::AllowCompactionFailures allow_compaction_failures =
        rocksdb::AllowCompactionFailures::kFalse;
    {
      SharedLock lock(mutex_);
      allow_compaction_failures = rocksdb::AllowCompactionFailures(
          allow_compaction_failures_for_tablet_ids_.contains(tablet_id));
    }

    // Compute the per-DB cgroup before constructing the Tablet so the WaitQueue token can be
    // assigned its cgroup at construction time rather than via a post-construction setter.
    Cgroup* wait_queue_cgroup = nullptr;
#ifdef __linux__
    {
      auto result = GetPerDbCgroup(*meta, server_->cgroup_manager());
      if (result.ok()) {
        wait_queue_cgroup = *result;
      } else {
        LOG(WARNING) << kLogPrefix << "Failed to get per-db cgroup for wait-queue: "
                     << result.status();
      }
    }
#endif

    tablet::TabletInitData tablet_init_data = {
        .metadata = meta,
        .client_future = server_->client_future(),
        .clock = scoped_refptr<server::Clock>(server_->clock()),
        .parent_mem_tracker = mem_manager_->tablets_overhead_mem_tracker(),
        .parent_block_based_table_mem_tracker = mem_manager_->block_based_table_mem_tracker(),
        .parent_block_based_table_builder_mem_tracker =
            mem_manager_->block_based_table_builder_mem_tracker(),
        .read_wal_mem_tracker = mem_manager_->read_wal_mem_tracker(),
        .metric_registry = metric_registry_,
        .log_anchor_registry = tablet_peer->log_anchor_registry(),
        .tablet_options = tablet_options_,
        .mutable_tablet_options = {
            .allow_compaction_failures = allow_compaction_failures,
        },
        .log_prefix_suffix = " P " + tablet_peer->permanent_uuid(),
        .tablet_context = tablet_peer.get(),
        .transaction_participant_context = tablet_peer.get(),
        .local_tablet_filter = std::bind(&TSTabletManager::PreserveLocalLeadersOnly, this, _1),
        .transaction_coordinator_context = tablet_peer.get(),
        .txns_enabled = tablet::TransactionsEnabled::kTrue,
        // We are assuming we're never dealing with the system catalog tablet in TSTabletManager.
        .is_sys_catalog = tablet::IsSysCatalogTablet::kFalse,
        .snapshot_coordinator = nullptr,
        .tablet_splitter = this,
        .allowed_history_cutoff_provider =
            std::bind(&TSTabletManager::AllowedHistoryCutoff, this, _1),
        // Only transactional xCluster targets have a safe time. Before the first heartbeat it is
        // unknown, so assume a target.
        .is_transactional_xcluster_target_provider =
            [server = server_](const NamespaceId& namespace_id) {
              auto safe_time = server->GetXClusterContext().GetSafeTime(namespace_id);
              return !safe_time.ok() || safe_time->has_value();
            },
        .transaction_manager_provider = [server = server_]() -> client::TransactionManager& {
          return server->TransactionManager();
        },
        .waiting_txn_registry = waiting_txn_registry_.get(),
        .wait_queue_pool = waiting_txn_pool_.get(),
        .wait_queue_cgroup = wait_queue_cgroup,
        .full_compaction_pool = full_compaction_pool(),
        .admin_triggered_compaction_pool = admin_triggered_compaction_pool(),
        .intent_cleanup_pool = raft_pool(),
        .post_split_compaction_added = ts_post_split_compaction_added_,
        .tier_migration_hooks = tier_migration_reconciler_->tablet_hooks(),
        .metadata_cache = metadata_cache,
        .get_min_xcluster_schema_version =
            std::bind(&TabletServer::GetMinXClusterSchemaVersion, server_, _1, _2),
        .messenger = server_->messenger(),
        .vector_index_thread_pool_provider = [this](auto type) {
          return VectorIndexThreadPool(type);
        },
        .vector_index_compaction_token_provider = [this]() {
          return VectorIndexCompactionToken();
        },
        .vector_index_block_cache = vector_index_block_cache_,
        .schedule_tablet_metadata_validation =
            [this](const tablet::RaftGroupMetadata& metadata) {
              tablet_metadata_validator_->ScheduleValidation(metadata);
            },
    };
    tablet::BootstrapTabletData data = {
      .tablet_init_data = tablet_init_data,
      .listener = tablet_peer->status_listener(),
      .append_pool = append_pool(),
      .allocation_pool = allocation_pool_.get(),
      .log_sync_pool = log_sync_pool(),
      .retryable_requests = &retryable_requests,
      .bootstrap_state_manager = bootstrap_state_manager.get(),
      .bootstrap_retryable_requests = bootstrap_retryable_requests,
      .consensus_meta = cmeta.get(),
      .pre_log_rollover_callback = [peer_weak_ptr, kLogPrefix]() {
        auto peer = peer_weak_ptr.lock();
        if (peer) {
          Status s = peer->SubmitFlushBootstrapStateTask();
          LOG_IF(WARNING, !s.ok() && !s.IsNotSupported()) << kLogPrefix
              <<  "Failed to submit retryable requests task: " << s.ToString();
        }
      },
      .min_start_ht_running_txns_callback = [peer_weak_ptr, kLogPrefix]() -> HybridTime {
        auto peer = peer_weak_ptr.lock();
        if (peer) {
          return peer->GetMinStartHTRunningTxnsOrLeaderSafeTime();
        }

        LOG(WARNING) << kLogPrefix
                      << "Tablet peer not found, so setting minimum start time of running txns to "
                        "kInitial.";
        return HybridTime::kInitial;
      }
    };
    s = BootstrapTablet(data, &tablet, &log, &bootstrap_info);
    if (!s.ok()) {
      LOG(ERROR) << kLogPrefix << "Tablet failed to bootstrap: " << s;
      tablet_peer->SetFailed(s);
      return;
    }
  }

  // A removal replayed by the bootstrap destroys the storage of its index in the background, and
  // the sweep would delete that storage under the destroy.
  tablet->vector_indexes().WaitPendingDestroys();
  DeleteStartupUnlistedVectorIndexStorages(*meta);

  auto pool_tag = PoolTagForTablet(tablet);
  auto service_thread_pool = server_->messenger()->TaggedThreadPool(pool_tag);
  if (!service_thread_pool.ok()) {
    LOG(ERROR) << kLogPrefix << "Failed to get service thread pool for tag " << pool_tag
               << ": " << service_thread_pool.status();
    tablet_peer->SetFailed(service_thread_pool.status());
    return;
  }
  MonoTime start(MonoTime::Now());
  LOG_TIMING_PREFIX(INFO, kLogPrefix, "starting tablet") {
    TRACE("Initializing tablet peer");
    auto s = tablet_peer->InitTabletPeer(
        tablet,
        server_->mem_tracker(),
        server_->messenger(),
        std::move(*service_thread_pool),
        &server_->proxy_cache(),
        log,
        tablet->GetTableMetricsEntity(),
        tablet->GetTabletMetricsEntity(),
        raft_pool(),
        snapshot_cleanup_pool(),
        raft_notifications_pool(),
        tablet_prepare_pool(),
        &retryable_requests,
        bootstrap_state_manager,
        std::move(cmeta),
        multi_raft_manager_.get(),
        flush_bootstrap_state_pool());

    if (!s.ok()) {
      LOG(DFATAL) << kLogPrefix << "Tablet failed to init: " << s.ToString();
      tablet_peer->SetFailed(s);
      return;
    }

#ifdef __linux__
    WARN_NOT_OK(
        MaybeAssignPerDbCgroups(
            tablet_peer.get(), tablet.get(), *meta, server_->cgroup_manager()),
        kLogPrefix + "Failed to assign per-db cgroups");
#endif

    // Enable flush retryable requests after the peer is fully initialized.
    tablet_peer->EnableFlushBootstrapState();

    TRACE("Starting tablet peer");
    s = tablet_peer->Start(bootstrap_info);
    if (!s.ok()) {
      LOG(DFATAL) << kLogPrefix << "Tablet failed to start: " << s;
      tablet_peer->SetFailed(s);
      return;
    }

    if (server_->GetCDCService()) {
      tablet_peer->log()->SetGetXClusterMinIndexToRetainFunc(
          server_->GetCDCService()->GetXClusterMinRequiredIndexFunc());
    }

    tablet_peer->RegisterMaintenanceOps(server_->maintenance_manager());
  }

  auto elapsed_ms = MonoTime::Now().GetDeltaSince(start).ToMilliseconds();
  if (elapsed_ms > FLAGS_tablet_start_warn_threshold_ms) {
    LOG(WARNING) << kLogPrefix << "Tablet startup took " << elapsed_ms << "ms";
    if (Trace::CurrentTrace()) {
      LOG(INFO) << kLogPrefix << "Trace:";
      Trace::CurrentTrace()->DumpToLogInfo(true);
    }
  }

  // The tablet peer is already started, so an applied snapshot restore could be replacing the
  // storages and resetting the key bounds that TriggerPostSplitCompactionIfNeeded reads (see
  // Tablet::CompleteShutdownStorages). Only that synchronous check needs the guard, the compaction
  // it schedules takes its own scoped operation. TabletSnapshots::RestoreCheckpoint calls it
  // unguarded after releasing its pause: it runs on the apply thread, the only one that replaces
  // the storages, and TabletPeer shutdown waits for applies before resetting the key bounds.
  {
    auto scoped_op = tablet->CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
    if (scoped_op.ok()) {
      tablet->TriggerPostSplitCompactionIfNeeded();
    } else {
      // The storages are being shut down or replaced, so there's nothing to compact.
      LOG(INFO) << kLogPrefix << "Skipped post split compaction trigger: "
                << scoped_op.CreateStatus();
    }
  }

  if (tablet->ShouldDisableLbMove()) {
    std::lock_guard lock(mutex_);
    tablets_blocked_from_lb_.insert(tablet->tablet_id());
    VLOG(2) << TabletLogPrefix(tablet->tablet_id())
            << " marking as maybe being compacted after split.";
  }

  tablet_metadata_validator_->ScheduleValidation(*tablet->metadata());

  // A tablet that arrives with a target tier (restart, remote bootstrap, split child, creation
  // from a tablespace) may have SSTs on the wrong disk; converge it now rather than after the
  // reconciler's next interval.
  tier_migration_reconciler_->Wake();
}

Status TSTabletManager::TriggerAdminCompaction(
  const TabletPtrs& tablets, const AdminCompactionOptions& options) {
  CountDownLatch latch(tablets.size());
  Status first_compaction_error;
  std::mutex first_compaction_error_mutex;
  std::vector<TabletId> tablet_ids;
  auto start_time = CoarseMonoClock::Now();
  uint64_t total_size = 0U;

  tablet::ManualCompactionOptions tablet_compaction_options {
      .compaction_reason = rocksdb::CompactionReason::kAdminCompaction,
      .compaction_completion_callback =
          options.should_wait ? [&latch, &first_compaction_error,
                                 &first_compaction_error_mutex](const Status& status) {
            {
              std::lock_guard lock(first_compaction_error_mutex);
              if (first_compaction_error.ok()) {
                first_compaction_error = status;
              }
            }
            latch.CountDown();
          } : StdStatusCallback{},
      .vector_index_ids = options.vector_index_ids,
      .vector_index_only = options.vector_index_only,
      .skip_corrupt_data_blocks_unsafe = options.skip_corrupt_data_blocks_unsafe
  };

  for (auto tablet : tablets) {
    // Do not return here: callbacks of already submitted compactions reference this frame.
    // The wait is short: a tablet object exists once bootstrap is done, so it is for the rest of
    // TabletPeer::Start, or for a truncate or restore that reopened the DB to complete.
    auto status = tablet->WaitCompactionsEnabled(options.deadline);
    if (status.ok()) {
      status = tablet->TriggerAdminFullCompactionIfNeeded(tablet_compaction_options);
    }
    if (!status.ok()) {
      LOG_WITH_PREFIX(WARNING) << "Failed to trigger admin compaction of tablet "
                               << tablet->tablet_id() << ": " << status;
      {
        std::lock_guard lock(first_compaction_error_mutex);
        if (first_compaction_error.ok()) {
          first_compaction_error = std::move(status);
        }
      }
      latch.CountDown();
      continue;
    }
    tablet_ids.push_back(tablet->tablet_id());
    total_size += tablet->GetCurrentVersionSstFilesSize();
  }

  VLOG(1) << Format(
      "Beginning batch admin compaction for tablets $0, $1 bytes", tablet_ids, total_size);

  if (options.should_wait) {
    latch.Wait();
    std::lock_guard lock(first_compaction_error_mutex);
    const auto log_message = Format(
        "Admin compaction $0 for tablets $1, $2 bytes took $3 seconds",
        first_compaction_error.ok() ? "finished" : "failed", tablet_ids, total_size,
        ToSeconds(CoarseMonoClock::Now() - start_time));
    if (first_compaction_error.ok()) {
      LOG_WITH_PREFIX(INFO) << log_message;
    } else {
      LOG_WITH_PREFIX(WARNING) << log_message << ": " << first_compaction_error;
      return first_compaction_error;
    }
  }

  // Without should_wait, only a submission failure sets it.
  return first_compaction_error;
}

void TSTabletManager::StartShutdown() {
  // Signal in-flight remote bootstrap sessions to bail out of any long waits (notably
  // VerifyChangeRoleSucceeded). Set before taking the lock so an RBS thread spinning in a
  // lock-free loop sees the signal even if StartShutdown is racing with it.
  shutdown_started_.store(true, std::memory_order_release);
  {
    std::lock_guard lock(mutex_);
    switch (state_) {
      case MANAGER_STARTED_QUIESCING: [[fallthrough]];
      case MANAGER_QUIESCING: {
        VLOG(1) << "Tablet manager shut down already in progress..";
        return;
      }
      case MANAGER_SHUTDOWN: {
        VLOG(1) << "Tablet manager has already been shut down.";
        return;
      }
      case MANAGER_INITIALIZING:
      case MANAGER_RUNNING: {
        LOG_WITH_PREFIX(INFO) << "Starting to shut down tablet manager...";
        state_ = MANAGER_STARTED_QUIESCING;
        break;
      }
      default: {
        LOG(FATAL) << "Invalid state: " << TSTabletManagerStatePB_Name(state_);
      }
    }
  }

  tablet_flusher_->StartShutdown();

  TEST_PAUSE_IF_FLAG(TEST_pause_after_ts_manager_started_quiescing);

  for (auto& callback : flag_callbacks_) {
    callback.Deregister();
  }
  flag_callbacks_.clear();

  {
    std::lock_guard lock(service_registration_mutex_);
    service_consensus_change_cb_.clear();
  }

  tablets_cleaner_->Shutdown();

  verify_tablet_data_poller_->Shutdown();

  tablet_metadata_validator_->StartShutdown();

  data_size_metric_updater_->Shutdown();

  index_backfill_generation_registry_reconciler_->Shutdown();

  if (sst_stats_resync_poller_) {
    sst_stats_resync_poller_->Shutdown();
  }

  metrics_emitter_->Shutdown();

  metrics_cleaner_->Shutdown();

  relinquish_leadership_poller_->Shutdown();

  waiting_txn_registry_poller_->Shutdown();

  mem_manager_->Shutdown();

  full_compaction_manager_->Shutdown();

  tier_migration_reconciler_->Shutdown();

  if (quiescent_tablets_bg_task_) {
    quiescent_tablets_bg_task_->Shutdown();
  }

  // Wait for all remote operations to finish.
  WaitForRemoteSessionsToEnd(TabletRemoteSessionType::kBootstrap, kDebugBootstrapString);
  WaitForRemoteSessionsToEnd(
      TabletRemoteSessionType::kSnapshotTransfer, kDebugSnapshotTransferString);

  // Shut down the bootstrap pool, so new tablets are registered after this point.
  open_tablet_pool_->Shutdown();

  // Take a snapshot of the peers list -- that way we don't have to hold
  // on to the lock while shutting them down, which might cause a lock
  // inversion. (see KUDU-308 for example).
  for (const TabletPeerPtr& peer : GetTabletPeers()) {
    // StartShutdown carries the flush-on-shutdown / abort options (CompleteShutdown takes none).
    if (peer->StartShutdown(
            tablet::DisableFlushOnShutdown(FLAGS_TEST_disable_flush_on_shutdown),
            tablet::AbortOps::kFalse)) {
      shutting_down_peers_.push_back(peer);
    }
  }

  multi_raft_manager_->StartShutdown();

  if (waiting_txn_registry_) {
    waiting_txn_registry_->StartShutdown();
  }

  if (superblock_flush_bg_task_) {
    superblock_flush_bg_task_->StartShutdown();
  }
  if (metadata_cache_holder_) {
    metadata_cache_holder_->Shutdown();
  }
  {
    std::lock_guard lock(mutex_);
    LOG_WITH_PREFIX(INFO) << "Shutting down tablet manager...";
    state_ = MANAGER_QUIESCING;
  }
}

void TSTabletManager::CompleteShutdown() {
  tablet_flusher_->CompleteShutdown();
  tablet_metadata_validator_->CompleteShutdown();

  for (const TabletPeerPtr& peer : shutting_down_peers_) {
    peer->CompleteShutdown();
  }

  for (auto& vector_index_thread_pool_ref : vector_index_thread_pools_) {
    auto vector_index_thread_pool = vector_index_thread_pool_ref.get();
    if (vector_index_thread_pool) {
      std::lock_guard mutex(vector_index_thread_pool_mutex_);
      vector_index_thread_pool->Shutdown();
      vector_index_thread_pool_ref.reset();
    }
  }

  // Shut down the apply pool.
  apply_pool_->Shutdown();

  if (snapshot_cleanup_pool_) {
    snapshot_cleanup_pool_->Shutdown();
  }

  // After the poller shut down in StartShutdown, so nothing is submitted behind this; waits for a
  // sweep already walking the tablet peers.
  if (sst_stats_resync_pool_) {
    sst_stats_resync_pool_->Shutdown();
  }
  if (raft_pool_) {
    raft_pool_->Shutdown();
  }
  if (log_sync_pool_) {
    log_sync_pool_->Shutdown();
  }
  if (flush_bootstrap_state_pool_) {
    flush_bootstrap_state_pool_->Shutdown();
  }
  if (tablet_prepare_pool_) {
    tablet_prepare_pool_->Shutdown();
  }
  if (append_pool_) {
    append_pool_->Shutdown();
  }
  if (admin_triggered_compaction_pool_) {
    admin_triggered_compaction_pool_->Shutdown();
  }
  if (superblock_flush_bg_task_) {
    superblock_flush_bg_task_->CompleteShutdown();
  }
  if (full_compaction_pool_) {
    full_compaction_pool_->Shutdown();
  }
  if (waiting_txn_pool_) {
    waiting_txn_pool_->Shutdown();
  }

  {
    std::lock_guard l(mutex_);
    // The generation listeners capture this manager; metadata objects can outlive it through
    // references held elsewhere (tests, late callbacks).
    for (const auto& [tablet_id, peer] : tablet_map_) {
      ForgetIndexBackfillGeneration(tablet_id, peer->tablet_metadata());
    }
    tablet_map_.clear();
    dirty_tablets_.clear();

    std::lock_guard dir_assignment_lock(dir_assignment_mutex_);
    table_data_assignment_map_.clear();
    table_wal_assignment_map_.clear();
    data_dirs_per_drive_.clear();
    wal_dirs_per_drive_.clear();

    state_ = MANAGER_SHUTDOWN;
  }

  multi_raft_manager_->CompleteShutdown();

  if (waiting_txn_registry_) {
    waiting_txn_registry_->CompleteShutdown();
  }
}

rpc::ThreadPoolTag TSTabletManager::PoolTagForTablet(const tablet::TabletPtr& tablet) {
  if (FLAGS_enable_qos && tablet->table_type() == TableType::PGSQL_TABLE_TYPE) {
    auto db_oid = GetPgsqlDatabaseOid(tablet->metadata()->primary_table_info()->table_id);
    if (db_oid.ok()) {
      return *db_oid;
    }
    LOG(WARNING) << "Failed to determine database oid for pool tag: " << db_oid.status();
  }
  return 0;
}

std::string TSTabletManager::LogPrefix() const {
  return "P " + fs_manager_->uuid() + ": ";
}

std::string TSTabletManager::TabletLogPrefix(const TabletId& tablet_id) const {
  return tserver::LogPrefix(tablet_id, fs_manager_->uuid());
}

bool TSTabletManager::ClosingUnlocked() const {
  // Don't check for MANAGER_STARTED_QUIESCING so as to allow apply of operations like SPLIT_OP &
  // CLONE_OP that could race with the shutdown process, and could fatal if TSTabletManager is
  // unable to apply them.
  return state_ == MANAGER_QUIESCING || state_ == MANAGER_SHUTDOWN;
}

bool TSTabletManager::IsOperational() const {
  SharedLock<RWMutex> shared_lock(mutex_);
  return state_ == MANAGER_STARTED_QUIESCING || state_ == MANAGER_RUNNING;
}

Status TSTabletManager::RegisterTablet(const TabletId& tablet_id,
                                       const TabletPeerPtr& tablet_peer,
                                       RegisterTabletPeerMode mode) {
  std::lock_guard lock(mutex_);
  return RegisterTabletUnlocked(tablet_id, tablet_peer, mode);
}

Status TSTabletManager::RegisterTabletUnlocked(const TabletId& tablet_id,
                                               const TabletPeerPtr& tablet_peer,
                                               RegisterTabletPeerMode mode) {
  if (ClosingUnlocked()) {
    auto result = STATUS_FORMAT(
        ShutdownInProgress, "Unable to register tablet peer: $0: closing", tablet_id);
    LOG(WARNING) << result;
    return result;
  }

  // If we are replacing a tablet peer, we delete the existing one first.
  if (mode == REPLACEMENT_PEER) {
    auto it = tablet_map_.find(tablet_id);
    if (it == tablet_map_.end()) {
      auto result = STATUS_FORMAT(
          NotFound, "Unable to remove previous tablet peer $0: not registered", tablet_id);
      LOG(WARNING) << result;
      return result;
    }
    ForgetIndexBackfillGeneration(tablet_id, it->second->tablet_metadata());
    tablet_map_.erase(it);
  }
  if (!InsertIfNotPresent(&tablet_map_, tablet_id, tablet_peer)) {
    auto result = STATUS_FORMAT(
        AlreadyPresent, "Unable to register tablet peer $0: already registered", tablet_id);
    LOG(WARNING) << result;
    return result;
  }
  InstallIndexBackfillGenerationListener(tablet_peer->tablet_metadata());

  LOG_WITH_PREFIX(INFO) << "Registered tablet " << tablet_id;

  {
    // The log is opened after registration, so its last append time is later than this.
    std::lock_guard lock(quiescent_checks_mutex_);
    quiescent_checks_.push(
        {CoarseMonoClock::Now() + tablet::QuiescentTabletIdleTime(), tablet_peer});
  }

  return Status::OK();
}

template <class Key>
TabletPeerPtr TSTabletManager::DoLookupTablet(const Key& tablet_id) const {
  SharedLock<RWMutex> shared_lock(mutex_);
  return LookupTabletUnlocked(tablet_id);
}

TabletPeerPtr TSTabletManager::LookupTablet(const TabletId& tablet_id) const {
  return DoLookupTablet(tablet_id);
}

TabletPeerPtr TSTabletManager::LookupTablet(const Slice& tablet_id) const {
  return DoLookupTablet(tablet_id);
}

template <class Key>
Result<tablet::TabletPeerPtr> TSTabletManager::DoGetTablet(const Key& tablet_id) const {
  auto tablet = LookupTablet(tablet_id);
  SCHECK(tablet != nullptr, NotFound, Format("Tablet $0 not found", tablet_id));
  return tablet;
}

Result<tablet::TabletPeerPtr> TSTabletManager::GetTablet(const TabletId& tablet_id) const {
  return DoGetTablet(tablet_id);
}

Result<tablet::TabletPeerPtr> TSTabletManager::GetTablet(const Slice& tablet_id) const {
  return DoGetTablet(tablet_id);
}

Result<consensus::RetryableRequests> TSTabletManager::GetTabletRetryableRequests(
    const TabletId& tablet_id) const {
  return VERIFY_RESULT(GetTablet(tablet_id))->GetRetryableRequests();
}

template <class Key>
TabletPeerPtr TSTabletManager::LookupTabletUnlocked(const Key& tablet_id) const {
  auto it = tablet_map_.find(std::string_view(tablet_id));
  return it != tablet_map_.end() ? it->second : nullptr;
}

template <class Key>
Result<TabletPeerPtr> TSTabletManager::DoGetServingTablet(const Key& tablet_id) const {
  auto tablet = VERIFY_RESULT(GetTablet(tablet_id));
  RETURN_NOT_OK(CheckCanServeTabletData(*tablet->tablet_metadata()));
  return tablet;
}

Result<TabletPeerPtr> TSTabletManager::GetServingTablet(const TabletId& tablet_id) const {
  return DoGetServingTablet(tablet_id);
}

Result<TabletPeerPtr> TSTabletManager::GetServingTablet(const Slice& tablet_id) const {
  return DoGetServingTablet(tablet_id);
}

const NodeInstancePB& TSTabletManager::NodeInstance() const {
  return server_->instance_pb();
}

Status TSTabletManager::GetRegistration(ServerRegistrationPB* reg) const {
  return server_->GetRegistration(reg, server::RpcOnly::kTrue);
}

TSTabletManager::TabletPeers TSTabletManager::GetTabletPeers(
    TabletPtrs* tablet_ptrs, UserTabletsOnly user_tablets_only) const {
  SharedLock<RWMutex> shared_lock(mutex_);
  TabletPeers peers;
  GetTabletPeersUnlocked(&peers, user_tablets_only);
  if (tablet_ptrs) {
    for (const auto& peer : peers) {
      if (!peer) continue;
      auto tablet_ptr = peer->shared_tablet_maybe_null();
      if (tablet_ptr) {
        tablet_ptrs->push_back(tablet_ptr);
      }
    }
  }
  return peers;
}

TSTabletManager::TabletPeers TSTabletManager::GetTabletPeersWithTableId(
    const TableId& table_id) const {
  const auto peers = GetTabletPeers();
  TabletPeers filtered_peers;
  for (const auto& peer : peers) {
    if (peer && peer->tablet_metadata()->table_id() == table_id) {
      filtered_peers.push_back(peer);
    }
  }
  return filtered_peers;
}

void TSTabletManager::GetTabletPeersUnlocked(
    TabletPeers* tablet_peers,  UserTabletsOnly user_tablets_only) const {
  DCHECK(tablet_peers != nullptr);
  // See AppendKeysFromMap for why this is done.
  if (tablet_peers->empty()) {
    tablet_peers->reserve(tablet_map_.size());
  }
  for (const auto& [_, peer] : tablet_map_) {
    if (peer == nullptr) {
      continue;
    }
    if (user_tablets_only) {
      // Use the peer's metadata, not its tablet: a remote bootstrapping peer has no tablet yet.
      const auto& meta = peer->tablet_metadata();
      if (meta && (meta->namespace_name() == master::kSystemNamespaceName ||
                   meta->namespace_name() == master::kYbSystemDbName)) {
        continue;
      }
    }
    tablet_peers->push_back(peer);
  }
}

TSTabletManager::TabletPeers TSTabletManager::GetStatusTabletPeers() {
  // Currently, there is no better way to get all the status tablets hosted at a TabletServer.
  // Hence we iterate though all the tablets and consider only the ones that have a non-null
  // transaction coordinator.
  TabletPeers status_tablet_peers;
  SharedLock<RWMutex> shared_lock(mutex_);

  for (const auto& entry : tablet_map_) {
    // shared_tablet_maybe_null() might return nullptr during initialization of the tablet_peer.
    const auto& tablet_ptr =
        entry.second == nullptr ? nullptr : entry.second->shared_tablet_maybe_null();
    if (tablet_ptr && tablet_ptr->transaction_coordinator()) {
      status_tablet_peers.push_back(entry.second);
    }
  }
  return status_tablet_peers;
}

void TSTabletManager::PreserveLocalLeadersOnly(std::vector<const TabletId*>* tablet_ids) const {
  SharedLock<decltype(mutex_)> shared_lock(mutex_);
  auto filter = [this](const TabletId* id) REQUIRES_SHARED(mutex_) {
    auto it = tablet_map_.find(*id);
    if (it == tablet_map_.end()) {
      return true;
    }
    auto leader_status = it->second->LeaderStatus();
    return leader_status != consensus::LeaderStatus::LEADER_AND_READY;
  };
  tablet_ids->erase(std::remove_if(tablet_ids->begin(), tablet_ids->end(), filter),
                    tablet_ids->end());
}

void TSTabletManager::ApplyChange(const string& tablet_id,
                                  shared_ptr<consensus::StateChangeContext> context) {
  WARN_NOT_OK(
      apply_pool_->SubmitFunc(
          std::bind(&TSTabletManager::MarkTabletDirty, this, tablet_id, context)),
      "Unable to run MarkDirty callback")
}

void TSTabletManager::MarkTabletDirty(const TabletId& tablet_id,
                                      std::shared_ptr<consensus::StateChangeContext> context) {
  {
    std::lock_guard lock(mutex_);
    MarkDirtyUnlocked(tablet_id, context);
  }
  NotifyConfigChangeToStatefulServices(tablet_id);
}

void TSTabletManager::MarkTabletReportDirty(
    const TabletId& tablet_id, std::shared_ptr<consensus::StateChangeContext> context) {
  std::lock_guard lock(mutex_);
  MarkDirtyUnlocked(tablet_id, context);
}

void TSTabletManager::NotifyConfigChangeToStatefulServices(const TabletId& tablet_id) {
  auto tablet_peer = GetServingTablet(tablet_id);
  if (!tablet_peer.ok()) {
    VLOG_WITH_FUNC(1) << "Received notification of tablet config change "
                      << "but tablet peer is not ready. Tablet ID: " << tablet_id
                      << " Error: " << tablet_peer.status();
    return;
  }

  const auto service_list = tablet_peer.get()->tablet_metadata()->GetHostedServiceList();
  for (auto& service_kind : service_list) {
    SharedLock lock(service_registration_mutex_);
    if (service_consensus_change_cb_.contains(service_kind)) {
      service_consensus_change_cb_[service_kind].Run(tablet_peer.get());
    }
  }
}

void TSTabletManager::MarkTabletBeingRemoteBootstrapped(
    const TabletId& tablet_id, const TableId& table_id) {
  std::lock_guard lock(mutex_);
  tablets_being_remote_bootstrapped_.insert(tablet_id);
  tablets_being_remote_bootstrapped_per_table_[table_id].insert(tablet_id);
  MaybeDoChecksForTests(table_id);
  LOG(INFO) << "Concurrent remote bootstrap sessions: "
            << tablets_being_remote_bootstrapped_.size()
            << ", Concurrent remote bootstrap sessions for table " << table_id
            << ": " << tablets_being_remote_bootstrapped_per_table_[table_id].size();
}

void TSTabletManager::UnmarkTabletBeingRemoteBootstrapped(
    const TabletId& tablet_id, const TableId& table_id) {
  std::lock_guard lock(mutex_);
  tablets_being_remote_bootstrapped_.erase(tablet_id);
  tablets_being_remote_bootstrapped_per_table_[table_id].erase(tablet_id);
}

size_t TSTabletManager::TEST_GetNumDirtyTablets() const {
  SharedLock<RWMutex> lock(mutex_);
  return dirty_tablets_.size();
}

Status TSTabletManager::GetNumTabletsPendingBootstrap(
    IsTabletServerReadyResponsePB* resp) const {
  if (state() != MANAGER_RUNNING) {
    resp->set_num_tablets_not_running(INT_MAX);
    resp->set_total_tablets(INT_MAX);
    return Status::OK();
  }

  SharedLock<RWMutex> shared_lock(mutex_);
  int num_pending = 0;
  int total_tablets = 0;
  for (const auto& entry : tablet_map_) {
    RaftGroupStatePB state = entry.second->state();
    TabletDataState data_state = entry.second->data_state();
    // Do not count tablets that will never get to RUNNING state.
    if (!CanServeTabletData(data_state)) {
      continue;
    }
    bool not_started_or_bootstrap = state == NOT_STARTED || state == BOOTSTRAPPING;
    if (not_started_or_bootstrap || state == RUNNING) {
      total_tablets++;
    }
    if (not_started_or_bootstrap) {
      num_pending++;
    }
  }

  LOG(INFO) << num_pending << " tablets pending bootstrap out of " << total_tablets;
  resp->set_num_tablets_not_running(num_pending);
  resp->set_total_tablets(total_tablets);

  return Status::OK();
}

int TSTabletManager::GetNumLiveTablets() const {
  int count = 0;
  SharedLock<RWMutex> lock(mutex_);
  for (const auto& entry : tablet_map_) {
    RaftGroupStatePB state = entry.second->state();
    if (state == BOOTSTRAPPING ||
        state == RUNNING) {
      count++;
    }
  }
  return count;
}

int TSTabletManager::GetLeaderCount() const {
  int count = 0;
  SharedLock<RWMutex> lock(mutex_);
  for (const auto& entry : tablet_map_) {
    consensus::LeaderStatus leader_status = entry.second->LeaderStatus(/* allow_stale =*/ true);
    if (leader_status != consensus::LeaderStatus::NOT_LEADER) {
      count++;
    }
  }
  return count;
}

void TSTabletManager::MarkDirtyUnlocked(const TabletId& tablet_id,
                                        std::shared_ptr<consensus::StateChangeContext> context) {
  TabletReportState* state = FindOrNull(dirty_tablets_, tablet_id);
  if (state != nullptr) {
    CHECK_GE(next_report_seq_, state->change_seq);
    state->change_seq = next_report_seq_;
  } else {
    TabletReportState state;
    state.change_seq = next_report_seq_;
    InsertOrDie(&dirty_tablets_, tablet_id, state);
  }
  VLOG(2) << TabletLogPrefix(tablet_id)
          << "Marking dirty. Reason: " << AsString(context)
          << ". Will report this tablet to the Master in the next heartbeat "
          << "as part of report #" << next_report_seq_;
  server_->heartbeater()->TriggerASAP();
}

void TSTabletManager::InitLocalRaftPeerPB() {
  DCHECK_EQ(state(), MANAGER_INITIALIZING);
  local_peer_pb_.set_permanent_uuid(fs_manager_->uuid());
  ServerRegistrationPB reg;
  CHECK_OK(server_->GetRegistration(&reg, server::RpcOnly::kTrue));
  TakeRegistration(&reg, &local_peer_pb_);
}

namespace {

// Tiered storage: the three fields the master's placement logic reads back. A replica with no
// target tier has every SST on its home disk, so its tier comes from the superblock alone; one
// with a target asks the tablet (Tablet::CurrentStorageTier), which scans per SST only while
// some are still off the target's disk. Runs outside the tablet manager's lock, like the rest of
// the report.
void FillReportedStorageTier(
    const tablet::RaftGroupMetadata& meta, const tablet::TabletPtr& tablet,
    ReportedTabletPB* reported_tablet) {
  const auto target_tier = meta.target_storage_tier();
  if (target_tier.empty()) {
    for (const auto& tier_path : meta.tier_paths()) {
      if (tier_path.path_id == 0) {
        reported_tablet->set_current_storage_tier(tier_path.tier);
        break;
      }
    }
    return;
  }
  reported_tablet->set_target_storage_tier(target_tier);
  if (!tablet) {
    // Not open yet. Opening marks the tablet dirty, so that report carries the rest.
    return;
  }
  auto current_tier = tablet->CurrentStorageTier();
  if (!current_tier.ok()) {
    return;  // Shutting down.
  }
  if (!current_tier->empty()) {
    reported_tablet->set_current_storage_tier(*current_tier);
  }
  reported_tablet->set_tier_migration_state(
      ToTierMigrationStatePB(tablet->tier_migration_status()));
}

}  // namespace

void TSTabletManager::CreateReportedTabletPB(const TabletPeerPtr& tablet_peer,
                                             ReportedTabletPB* reported_tablet) {
  reported_tablet->set_tablet_id(tablet_peer->tablet_id());
  reported_tablet->set_state(tablet_peer->state());
  reported_tablet->set_tablet_data_state(tablet_peer->tablet_metadata()->tablet_data_state());
  if (tablet_peer->state() == tablet::FAILED) {
    AppStatusPB* error_status = reported_tablet->mutable_error();
    StatusToPB(tablet_peer->error(), error_status);
  }
  reported_tablet->set_schema_version(
      tablet_peer->tablet_metadata()->primary_table_schema_version());

  tablet_peer->tablet_metadata()->GetTableIdToSchemaVersionMap(
      reported_tablet->mutable_table_to_version());

  auto tablet_ptr = tablet_peer->shared_tablet_maybe_null();
  if (tablet_ptr != nullptr) {
    reported_tablet->set_should_disable_lb_move(tablet_ptr->ShouldDisableLbMove());
  }
  reported_tablet->set_fs_data_dir(tablet_peer->tablet_metadata()->data_root_dir());
  if (FLAGS_enable_tiered_storage) {
    FillReportedStorageTier(*tablet_peer->tablet_metadata(), tablet_ptr, reported_tablet);
  }

  // We cannot get consensus state information unless the TabletPeer is running.
  auto consensus_result = tablet_peer->GetConsensus();
  if (consensus_result) {
    auto consensus = *consensus_result;
    *reported_tablet->mutable_committed_consensus_state() =
        consensus->ConsensusState(consensus::CONSENSUS_CONFIG_COMMITTED);
    OpId pending_config_op_id = consensus->GetPendingConfigOpId();
    if (pending_config_op_id.is_valid_not_empty()) {
      pending_config_op_id.ToPB(reported_tablet->mutable_pending_config_op_id());
    }
  }

  // Set the hide status of the tablet.
  reported_tablet->set_is_hidden(tablet_peer->tablet_metadata()->hidden());
}

void TSTabletManager::GenerateTabletReport(TabletReportPB* report, bool include_bootstrap) {
  report->Clear();
  // Creating the tablet report can be slow in the case that it is in the
  // middle of flushing its consensus metadata. We don't want to hold
  // lock_ for too long, even in read mode, since it can cause other readers
  // to block if there is a waiting writer (see KUDU-2193). So, we just make
  // a local copy of the set of replicas.
  vector<std::shared_ptr<TabletPeer>> to_report;
  TabletIdSet tablet_ids;
  size_t dirty_count, report_limit;
  {
    std::lock_guard write_lock(mutex_);
    uint32_t cur_report_seq = next_report_seq_++;
    report->set_sequence_number(cur_report_seq);

    TabletIdSet::iterator i = tablets_blocked_from_lb_.begin();
    while (i != tablets_blocked_from_lb_.end()) {
      TabletPeerPtr* tablet_peer = FindOrNull(tablet_map_, *i);
      if (tablet_peer) {
        const auto tablet = (*tablet_peer)->shared_tablet_maybe_null();
        // If tablet is null, one of two things may be true:
        // 1. TabletPeer::InitTabletPeer was not called yet
        //
        // Skip and keep tablet in tablets_blocked_from_lb_ till call InitTabletPeer.
        //
        // 2. TabletPeer::CompleteShutdown was called
        //
        // Tablet will be removed from tablets_blocked_from_lb_ with next GenerateTabletReport
        // since tablet_peer will be removed from tablet_map_
        if (tablet == nullptr) {
          ++i;
          continue;
        }
          const std::string& tablet_id = tablet->tablet_id();
          if (!tablet->ShouldDisableLbMove()) {
            i = tablets_blocked_from_lb_.erase(i);
            VLOG(1) << "Tablet " << tablet_id << " is no longer blocked from load-balancing.";
            InsertOrUpdate(&dirty_tablets_, tablet_id, TabletReportState{cur_report_seq});
          } else {
            ++i;
          }
      } else {
          VLOG(1) << "Tablet " << *i
                  << " was marked as blocked from load balancing but was not found";
          i = tablets_blocked_from_lb_.erase(i);
      }
    }

    if (include_bootstrap) {
      for (auto const& tablet_id : tablets_being_remote_bootstrapped_) {
        VLOG(1) << "Tablet " << tablet_id << " being remote bootstrapped and marked for report";
        InsertOrUpdate(&dirty_tablets_, tablet_id, TabletReportState{cur_report_seq});
      }
    }
    for (const DirtyMap::value_type& dirty_entry : dirty_tablets_) {
      const TabletId& tablet_id = dirty_entry.first;
      tablet_ids.insert(tablet_id);
    }

    for (auto const& tablet_id : tablet_ids) {
      TabletPeerPtr* tablet_peer = FindOrNull(tablet_map_, tablet_id);
      if (tablet_peer) {
        // Dirty entry, report on it.
        to_report.push_back(*tablet_peer);
      } else {
        // Tell the Master that this tablet was removed from the TServer side.
        report->add_removed_tablet_ids(tablet_id);
        // Don't count this as a 'dirty_tablet_' because the Master may not have it either.
        dirty_tablets_.erase(tablet_id);
      }
    }
    dirty_count = dirty_tablets_.size();
    report_limit = report_limit_;
  }
  for (const auto& replica : to_report) {
    CreateReportedTabletPB(replica, report->add_updated_tablets());
    // Enforce a max tablet limit on reported tablets.
    if (implicit_cast<size_t>(report->updated_tablets_size()) >= report_limit) break;
  }
  report->set_remaining_tablet_count(
      narrow_cast<int>(dirty_count - report->updated_tablets_size()));
}

void TSTabletManager::StartFullTabletReport(TabletReportPB* report) {
  report->Clear();
  // Creating the tablet report can be slow in the case that it is in the
  // middle of flushing its consensus metadata. We don't want to hold
  // lock_ for too long, even in read mode, since it can cause other readers
  // to block if there is a waiting writer (see KUDU-2193). So, we just make
  // a local copy of the set of replicas.
  vector<std::shared_ptr<TabletPeer>> to_report;
  size_t dirty_count, report_limit;
  {
    std::lock_guard write_lock(mutex_);
    uint32_t cur_report_seq = next_report_seq_++;
    report->set_sequence_number(cur_report_seq);
    GetTabletPeersUnlocked(&to_report);
    // Mark all tablets as dirty, to be cleaned when reading the heartbeat response.
    for (const auto& peer : to_report) {
      InsertOrUpdate(&dirty_tablets_, peer->tablet_id(), TabletReportState{cur_report_seq});
    }
    dirty_count = dirty_tablets_.size();
    report_limit = report_limit_;
  }
  for (const auto& replica : to_report) {
    CreateReportedTabletPB(replica, report->add_updated_tablets());
    // Enforce a max tablet limit on reported tablets.
    if (implicit_cast<size_t>(report->updated_tablets_size()) >= report_limit) break;
  }
  report->set_remaining_tablet_count(
      narrow_cast<int32_t>(dirty_count - report->updated_tablets_size()));
}

void TSTabletManager::MarkTabletReportAcknowledged(uint32_t acked_seq,
                                                   const TabletReportUpdatesPB& updates,
                                                   bool dirty_check) {
  std::lock_guard l(mutex_);

  CHECK_LT(acked_seq, next_report_seq_);

  // Clear the "dirty" state for any tablets processed in this report.
  for (auto const & tablet : updates.tablets()) {
    auto it = dirty_tablets_.find(tablet.tablet_id());
    if (it != dirty_tablets_.end()) {
      const TabletReportState& state = it->second;
      if (state.change_seq <= acked_seq) {
        // This entry has not changed since this tablet report, we no longer need to track it
        // as dirty. Next modification will be re-added with a higher sequence number.
        dirty_tablets_.erase(it);
      }
    }
  }
#ifndef NDEBUG
  // Verify dirty_tablets_ always processes all tablet changes.
  if (dirty_check) {
    for (auto const & d : dirty_tablets_) {
      if (d.second.change_seq <= acked_seq) {
        LOG(DFATAL) << "Dirty Tablet should have been reported but wasn't: "
                    << d.first << "@" << d.second.change_seq << " <= " << acked_seq;
      }
    }
  }
#endif
}

void TSTabletManager::HandleNonReadyTabletOnStartup(
    const RaftGroupMetadataPtr& meta,
    const scoped_refptr<TransitionInProgressDeleter>& deleter) {
  Status s = DoHandleNonReadyTabletOnStartup(meta.get(), deleter);
  if (s.IsShutdownInProgress()) {
    LOG_WITH_PREFIX(WARNING) << s;
  } else if (!s.ok()) {
    LOG(FATAL) << TabletLogPrefix(meta->raft_group_id())
               << " Failed to handle non ready tablet on tserver startup: " << s;
  }
}

Status TSTabletManager::DoHandleNonReadyTabletOnStartup(
    const RaftGroupMetadataPtr& meta,
    const scoped_refptr<TransitionInProgressDeleter>& deleter) {
  const string& tablet_id = meta->raft_group_id();
  TabletDataState data_state = meta->tablet_data_state();
  CHECK(data_state == TABLET_DATA_DELETED ||
        data_state == TABLET_DATA_TOMBSTONED ||
        data_state == TABLET_DATA_COPYING ||
        data_state == TABLET_DATA_INIT_STARTED)
      << "Unexpected TabletDataState in tablet " << tablet_id << ": "
      << TabletDataState_Name(data_state) << " (" << data_state << ")";

  if (data_state == TABLET_DATA_COPYING) {
    // We tombstone tablets that failed to remotely bootstrap.
    data_state = TABLET_DATA_TOMBSTONED;
  }

  if (data_state == TABLET_DATA_INIT_STARTED) {
    // We delete tablets that failed to completely initialize after a split.
    // TODO(tsplit): https://github.com/yugabyte/yugabyte-db/issues/8013
    data_state = TABLET_DATA_DELETED;
  }

  const string kLogPrefix = TabletLogPrefix(tablet_id);

  // If the tablet is already fully tombstoned with no remaining data or WAL,
  // then no need to roll anything forward.
  bool skip_deletion = meta->IsTombstonedWithNoRocksDBData() &&
                       !Log::HasOnDiskData(meta->fs_manager(), meta->wal_dir());

  LOG_IF(WARNING, !skip_deletion)
      << kLogPrefix << "Tablet Manager startup: Rolling forward tablet deletion "
      << "of type " << TabletDataState_Name(data_state);

  if (!skip_deletion) {
    // Passing no OpId will retain the last_logged_opid that was previously in the metadata.
    RETURN_NOT_OK(DeleteTabletData(meta, data_state, fs_manager_->uuid(), yb::OpId()));
  }
  DeleteStartupUnlistedVectorIndexStorages(*meta);

  // Register TOMBSTONED tablets and mark dirty so that they get reported to the Master,
  // which allows us to permanently delete replica tombstones when a table gets deleted.
  if (data_state == TABLET_DATA_TOMBSTONED) {
    RETURN_NOT_OK(CreateAndRegisterTabletPeer(meta, NEW_PEER,
        MarkDirtyAfterRegister::kTrue));
  }

  return Status::OK();
}

void TSTabletManager::GetAndRegisterDataAndWalDir(FsManager* fs_manager,
                                                  const string& table_id,
                                                  const string& tablet_id,
                                                  string* data_root_dir,
                                                  string* wal_root_dir,
                                                  const string& target_tier) {
  // Skip sys catalog table and kudu table from modifying the map.
  if (table_id == master::kSysCatalogTableId) {
    return;
  }
  LOG(INFO) << "Get and update data/wal directory assignment map for table: " \
            << table_id << " and tablet " << tablet_id;
  std::lock_guard dir_assignment_lock(dir_assignment_mutex_);
  // Initialize the map if the directory mapping does not exist.
  auto data_root_dirs = fs_manager->GetDataRootDirs();
  CHECK(!data_root_dirs.empty()) << "No data root directories found";
  auto table_data_assignment_iter = table_data_assignment_map_.find(table_id);
  if (table_data_assignment_iter == table_data_assignment_map_.end()) {
    for (string data_root_iter : data_root_dirs) {
      unordered_set<string> tablet_id_set;
      table_data_assignment_map_[table_id][data_root_iter] = tablet_id_set;
    }
  }

  // Tiered storage: if a target tier was requested (e.g. from the tablespace's storage_tier),
  // restrict the candidate disks to that tier so the new tablet's home dir (path_id 0) lands
  // on the right tier. Tables with no tablespace preference default to kDefaultStorageTier
  // ("ssd") rather than load-balancing across every configured disk regardless of tier, so an
  // hdd disk with fewer tablets doesn't silently steal placement from ssd. If the resolved tier
  // isn't configured on this node, fall back to all disks rather than failing tablet creation
  // outright.
  // TODO(TieredStorage): wire up LB detection/reconciliation for tier-violating replicas.
  // For this fallback to be safe long-term, the master's load balancer needs to detect a
  // replica that isn't respecting its tablespace's tier placement and reconcile it
  // (locally via AlterTabletTier, or RBS).
  std::vector<string> candidate_dirs = data_root_dirs;
  if (FLAGS_enable_tiered_storage) {
    const std::string effective_target_tier =
        target_tier.empty() ? kDefaultStorageTier : target_tier;
    auto tier_dirs = fs_manager->GetDataRootDirsForTier(effective_target_tier);
    if (tier_dirs.empty()) {
      LOG(WARNING) << Format(
          "No data roots configured for target storage tier '$0' on this node; falling back to "
          "default disk selection for tablet $1", effective_target_tier, tablet_id);
    } else {
      candidate_dirs = std::move(tier_dirs);
    }
  }

  // Find the data directory with the least count of tablets for this table.
  // Break ties by choosing the data directory with the least number of tablets overall.
  string min_dir = PickMinLoadDataRootUnlocked(table_id, candidate_dirs);
  *data_root_dir = min_dir;
  // Increment the count for min_dir.
  table_data_assignment_map_[table_id][min_dir].insert(tablet_id);
  data_dirs_per_drive_[min_dir] += 1;

  // Find the wal directory with the least count of tablets for this table.
  // Break ties by choosing the wal directory with the least number of tablets overall.
  min_dir = "";
  uint64_t min_dir_count = kuint64max;
  uint64_t min_tablet_counts_across_tables = kuint64max;
  auto wal_root_dirs = fs_manager->GetWalRootDirs();
  CHECK(!wal_root_dirs.empty()) << "No wal root directories found";
  auto table_wal_assignment_iter = table_wal_assignment_map_.find(table_id);
  if (table_wal_assignment_iter == table_wal_assignment_map_.end()) {
    for (string wal_root_iter : wal_root_dirs) {
      unordered_set<string> tablet_id_set;
      table_wal_assignment_map_[table_id][wal_root_iter] = tablet_id_set;
    }
  }
  table_wal_assignment_iter = table_wal_assignment_map_.find(table_id);
  auto wal_assignment_value_map = table_wal_assignment_iter->second;
  for (auto& [dir, tablets_in_dir] : wal_assignment_value_map) {
    if (min_dir_count > tablets_in_dir.size() ||
        (min_dir_count == tablets_in_dir.size() &&
         min_tablet_counts_across_tables > wal_dirs_per_drive_[dir])) {
      min_dir = dir;
      min_dir_count = tablets_in_dir.size();
      min_tablet_counts_across_tables = wal_dirs_per_drive_[min_dir];
    }
  }
  *wal_root_dir = min_dir;
  auto wal_assignment_value_iter = table_wal_assignment_map_[table_id].find(min_dir);
  wal_assignment_value_iter->second.insert(tablet_id);
  wal_dirs_per_drive_[min_dir] += 1;
}

std::unordered_map<std::string, size_t> TSTabletManager::CountMigrationTargets(
    const std::string& table_id, const std::vector<std::string>& candidate_dirs) const {
  const std::unordered_set<std::string> candidate_set(candidate_dirs.begin(), candidate_dirs.end());
  std::unordered_map<std::string, size_t> counts;
  for (const auto& peer : GetTabletPeersWithTableId(table_id)) {
    const auto& meta = peer->tablet_metadata();
    if (!meta || meta->target_storage_tier().empty()) {
      continue;
    }
    const auto target_path_id = meta->target_tier_path_id();
    if (target_path_id == 0) {
      // Home disk: table_data_assignment_map_ already counts this tablet there.
      continue;
    }
    bool matched_candidate = false;
    for (const auto& tp : meta->tier_paths()) {
      if (tp.path_id != target_path_id) {
        continue;
      }
      const auto dir = tablet::GetDataRootFromTabletDir(tp.path);
      if (candidate_set.contains(dir)) {
        ++counts[dir];
        matched_candidate = true;
      }
      break;
    }
    VLOG(5) << "TieredStorage CountMigrationTargets: table=" << table_id
            << " tablet=" << meta->raft_group_id() << " target_tier="
            << meta->target_storage_tier() << " target_tier_path_id=" << target_path_id
            << (matched_candidate ? " -> counted towards a candidate dir"
                                   : " -> target dir is not one of the candidates, not counted");
  }
  VLOG(5) << "TieredStorage CountMigrationTargets: table=" << table_id
          << " candidates=[" << AsString(candidate_dirs) << "] migration_counts="
          << AsString(counts);
  return counts;
}

Result<uint32_t> TSTabletManager::SelectPathIdForTier(
    const tablet::RaftGroupMetadata& meta,
    const std::string& table_id,
    const std::string& target_tier) {
  // Get candidate data roots directly from FsManager's tier map (built from --fs_data_dirs).
  // These are the same directory strings used as keys in table_data_assignment_map_.
  const auto candidate_dirs = fs_manager_->GetDataRootDirsForTier(target_tier);
  if (candidate_dirs.empty()) {
    return STATUS_EC_FORMAT(
        NotFound, TabletServerError(TabletServerErrorPB::STORAGE_TIER_NOT_AVAILABLE),
        "No data roots configured for tier '$0' on this node (tablet $1)",
        target_tier, meta.raft_group_id());
  }

  // Must run before taking dir_assignment_mutex_ -- walks tablet_map_ via the separate mutex_.
  const auto migration_counts = CountMigrationTargets(table_id, candidate_dirs);

  std::lock_guard dir_assignment_lock(dir_assignment_mutex_);
  const std::string chosen_dir =
      PickMinLoadDataRootUnlocked(table_id, candidate_dirs, migration_counts);

  // Map chosen data root back to path_id via the tablet's tier_paths.
  for (const auto& tp : meta.tier_paths()) {
    if (tp.tier == target_tier && tablet::GetDataRootFromTabletDir(tp.path) == chosen_dir) {
      VLOG(3) << "TieredStorage SelectPathIdForTier: tablet=" << meta.raft_group_id()
              << " table=" << table_id << " target_tier=" << target_tier
              << " candidates=[" << AsString(candidate_dirs) << "] chosen_dir='" << chosen_dir
              << "' -> path_id=" << tp.path_id;
      return tp.path_id;
    }
  }
  return STATUS_FORMAT(
      InternalError,
      "Data root '$0' selected for tier '$1' has no matching tier_paths entry in tablet $2",
      chosen_dir, target_tier, meta.raft_group_id());
}

std::string TSTabletManager::PickMinLoadDataRootUnlocked(
    const std::string& table_id,
    const std::vector<std::string>& candidate_dirs,
    const std::unordered_map<std::string, size_t>& extra_counts) {
  std::string min_dir;
  // Number of tablets belonging to table_id already on the candidate dir (per-table count).
  uint64_t min_tablet_count = kuint64max;
  // Number of tablets from any table already on the candidate dir (global tie-break count).
  uint64_t min_global_count = kuint64max;

  auto table_it = table_data_assignment_map_.find(table_id);
  for (const auto& dir : candidate_dirs) {
    uint64_t home_count = 0;
    if (table_it != table_data_assignment_map_.end()) {
      auto dir_it = table_it->second.find(dir);
      if (dir_it != table_it->second.end()) {
        home_count = dir_it->second.size();
      }
    }
    uint64_t extra_count = 0;
    auto extra_it = extra_counts.find(dir);
    if (extra_it != extra_counts.end()) {
      extra_count = extra_it->second;
    }
    uint64_t tablet_count = home_count + extra_count;
    uint64_t global_count = 0;
    auto gc_it = data_dirs_per_drive_.find(dir);
    if (gc_it != data_dirs_per_drive_.end()) {
      global_count = gc_it->second;
    }
    // TieredStorage: per-candidate scoring detail; noisy (one line per candidate disk per
    // call), so this sits below the picked-winner summary at VLOG(4). home_count/extra_count
    // broken out separately (not just their sum, per_table_tablet_count) so it's possible to
    // tell from logs alone whether extra_count (from CountMigrationTargets) is contributing
    // what's expected.
    VLOG(5) << "TieredStorage PickMinLoadDataRootUnlocked: table=" << table_id << " dir=" << dir
            << " home_count=" << home_count << " extra_migration_count=" << extra_count
            << " per_table_tablet_count=" << tablet_count
            << " global_tablet_count=" << global_count;

    if (tablet_count < min_tablet_count ||
        (tablet_count == min_tablet_count && global_count < min_global_count)) {
      min_dir = dir;
      min_tablet_count = tablet_count;
      min_global_count = global_count;
    }
  }
  // TieredStorage: which disk won the min-load pick and why.
  VLOG(4) << "TieredStorage PickMinLoadDataRootUnlocked: table=" << table_id
          << " => picked min_dir=" << min_dir << " (tablet_count=" << min_tablet_count
          << ", global_count=" << min_global_count << ")";
  return min_dir;
}

bool TSTabletManager::IsTargetTierPathIdValid(const tablet::RaftGroupMetadata& meta) const {
  return IsTargetTierPathIdValid(meta, meta.target_storage_tier(), meta.target_tier_path_id());
}

bool TSTabletManager::IsTargetTierPathIdValid(
    const tablet::RaftGroupMetadata& meta, const std::string& target_tier,
    uint32_t path_id) const {
  for (const auto& tp : meta.tier_paths()) {
    if (tp.path_id != path_id) {
      continue;
    }
    if (tp.tier != target_tier) {
      return false;
    }
    const auto configured_roots = fs_manager_->GetDataRootDirsForTier(target_tier);
    const auto data_root = tablet::GetDataRootFromTabletDir(tp.path);
    return std::find(configured_roots.begin(), configured_roots.end(), data_root) !=
           configured_roots.end();
  }
  return false;
}

Result<uint32_t> TSTabletManager::ResolveTargetTierPathId(
    const tablet::RaftGroupMetadataPtr& meta) {
  if (!FLAGS_enable_tiered_storage) {
    // Preview feature off: no tier preference is acted on. The intent (target_storage_tier) is
    // kept so it is honored again once the feature is enabled; only the cached disk is dropped,
    // since OpenRegularDB and compactions trust it as the target for new files.
    if (meta->target_tier_path_id() != 0) {
      LOG(INFO) << "TieredStorage ResolveTargetTierPathId: tablet=" << meta->raft_group_id()
                << " target_tier=" << meta->target_storage_tier()
                << " is kept but not acted on while tiered storage is disabled; new files land "
                << "on home (path_id 0)";
      RETURN_NOT_OK(meta->ClearTargetTierPathId());
    }
    return 0;
  }

  const auto target_tier = meta->target_storage_tier();
  if (target_tier.empty()) {
    // No tier preference persisted for this tablet (e.g. pre-tiered-storage tablet, or the
    // master never set target_storage_tier at creation) -- target path_id 0 (home), matching
    // the pre-tiered-storage default of everything going to db_paths[0].
    return 0;
  }

  const auto cached_path_id = meta->target_tier_path_id();
  if (IsTargetTierPathIdValid(*meta, target_tier, cached_path_id)) {
    VLOG(3) << "TieredStorage ResolveTargetTierPathId: tablet=" << meta->raft_group_id()
            << " target_tier=" << target_tier << " cached path_id=" << cached_path_id
            << " is still valid, reusing it";
    return cached_path_id;
  }

  auto resolved = SelectPathIdForTier(*meta, meta->table_id(), target_tier);
  if (!resolved.ok()) {
    if (resolved.status().IsNotFound()) {
      // Tier has no disks on this node at all. Deliberately do NOT overwrite the persisted
      // target_tier_path_id: if the tier's disks come back (e.g. --fs_data_dirs is fixed on
      // restart), the original intent should still be honored. OpenTablet uses only the status of
      // this result, so the regular DB still opens with the stale path_id, and flushes, compaction
      // output and reconciler passes keep targeting its directory until then (follow-up work).
      LOG(WARNING) << "TieredStorage ResolveTargetTierPathId: tablet=" << meta->raft_group_id()
                   << " target_tier=" << target_tier << " has no disks on this node; keeping "
                   << "the persisted path_id " << cached_path_id << " until the tier becomes "
                   << "available: " << resolved.status();
      return 0;
    }
    return resolved.status();
  }

  LOG(INFO) << "TieredStorage ResolveTargetTierPathId: tablet=" << meta->raft_group_id()
            << " target_tier=" << target_tier << " cached path_id=" << cached_path_id
            << " is stale; re-resolved and persisting path_id=" << *resolved;
  RETURN_NOT_OK(meta->SetTargetTier(target_tier, *resolved));
  return *resolved;
}

void TSTabletManager::RegisterDataAndWalDir(FsManager* fs_manager,
                                            const string& table_id,
                                            const string& tablet_id,
                                            const string& data_root_dir,
                                            const string& wal_root_dir) {
  // Skip sys catalog table from modifying the map.
  if (table_id == master::kSysCatalogTableId) {
    return;
  }
  LOG(INFO) << "Update data/wal directory assignment map for table: "
            << table_id << " and tablet " << tablet_id;
  std::lock_guard dir_assignment_lock(dir_assignment_mutex_);
  // Initialize the map if the directory mapping does not exist.
  auto data_root_dirs = fs_manager->GetDataRootDirs();
  CHECK(!data_root_dirs.empty()) << "No data root directories found";
  auto table_data_assignment_iter = table_data_assignment_map_.find(table_id);
  if (table_data_assignment_iter == table_data_assignment_map_.end()) {
    for (const string& data_root : data_root_dirs) {
      unordered_set<string> tablet_id_set;
      table_data_assignment_map_[table_id][data_root] = tablet_id_set;
    }
  }
  // Increment the count for data_root_dir.
  table_data_assignment_iter = table_data_assignment_map_.find(table_id);
  auto data_assignment_value_map = table_data_assignment_iter->second;
  auto data_assignment_value_iter = table_data_assignment_map_[table_id].find(data_root_dir);
  if (data_assignment_value_iter == table_data_assignment_map_[table_id].end()) {
    LOG(DFATAL) << "Unexpected data dir: " << data_root_dir;
    unordered_set<string> tablet_id_set;
    tablet_id_set.insert(tablet_id);
    table_data_assignment_map_[table_id][data_root_dir] = tablet_id_set;
  } else {
    data_assignment_value_iter->second.insert(tablet_id);
  }
  // Increment the total tablet assignments for the drive
  data_dirs_per_drive_[data_root_dir] += 1;

  auto wal_root_dirs = fs_manager->GetWalRootDirs();
  CHECK(!wal_root_dirs.empty()) << "No wal root directories found";
  auto table_wal_assignment_iter = table_wal_assignment_map_.find(table_id);
  if (table_wal_assignment_iter == table_wal_assignment_map_.end()) {
    for (const string& wal_root : wal_root_dirs) {
      unordered_set<string> tablet_id_set;
      table_wal_assignment_map_[table_id][wal_root] = tablet_id_set;
    }
  }
  // Increment the count for wal_root_dir.
  table_wal_assignment_map_[table_id][wal_root_dir].insert(tablet_id);
  table_wal_assignment_iter = table_wal_assignment_map_.find(table_id);
  auto wal_assignment_value_map = table_wal_assignment_iter->second;
  auto wal_assignment_value_iter = table_wal_assignment_map_[table_id].find(wal_root_dir);
  if (wal_assignment_value_iter == table_wal_assignment_map_[table_id].end()) {
    LOG(DFATAL) << "Unexpected wal dir: " << wal_root_dir;
    unordered_set<string> tablet_id_set;
    tablet_id_set.insert(tablet_id);
    table_wal_assignment_map_[table_id][wal_root_dir] = tablet_id_set;
  } else {
    wal_assignment_value_iter->second.insert(tablet_id);
  }
  // Increment the total tablet assignments for the drive
  wal_dirs_per_drive_[wal_root_dir] += 1;
}

TSTabletManager::TableDiskAssignmentMap* TSTabletManager::GetTableDiskAssignmentMapUnlocked(
    TabletDirType dir_type) {
  switch (dir_type) {
    case TabletDirType::kData:
      return &table_data_assignment_map_;
    case TabletDirType::kWal:
      return &table_wal_assignment_map_;
  }
  FATAL_INVALID_ENUM_VALUE(TabletDirType, dir_type);
}

Result<const std::string&> TSTabletManager::GetAssignedRootDirForTablet(
    TabletDirType dir_type, const TableId& table_id, const TabletId& tablet_id) {
  std::lock_guard dir_assignment_lock(dir_assignment_mutex_);

  TableDiskAssignmentMap* table_assignment_map = GetTableDiskAssignmentMapUnlocked(dir_type);
  auto tablets_by_root_dir = table_assignment_map->find(table_id);
  if (tablets_by_root_dir == table_assignment_map->end()) {
    return STATUS_FORMAT(
        IllegalState, "Table ID $0 is not in $1 table assignment map", table_id, dir_type);
  }
  for (auto& data_dir_and_tablets : tablets_by_root_dir->second) {
    if (data_dir_and_tablets.second.count(tablet_id) > 0) {
      return data_dir_and_tablets.first;
    }
  }
  return STATUS_FORMAT(
      IllegalState, "Tablet ID $0 is not found in $1 assignment map for table $2", tablet_id,
      dir_type, table_id);
}

void TSTabletManager::UnregisterDataWalDir(const string& table_id,
                                           const string& tablet_id,
                                           const string& data_root_dir,
                                           const string& wal_root_dir) {
  // Skip sys catalog table from modifying the map.
  if (table_id == master::kSysCatalogTableId) {
    return;
  }
  LOG(INFO) << "Unregister data/wal directory assignment map for table: "
            << table_id << " and tablet " << tablet_id;
  std::lock_guard lock(dir_assignment_mutex_);
  auto table_data_assignment_iter = table_data_assignment_map_.find(table_id);
  if (table_data_assignment_iter == table_data_assignment_map_.end()) {
    // It is possible that we can't find an assignment for the table if the operations followed in
    // this order:
    // 1. The only tablet for a table gets tombstoned, and UnregisterDataWalDir removes it from
    //    the maps.
    // 2. TSTabletManager gets restarted (so the maps are cleared).
    // 3. During TsTabletManager initialization, the tombstoned TABLET won't get registered,
    //    so if a DeleteTablet request with type DELETED gets sent, UnregisterDataWalDir won't
    //    find the table.

    // Check that both maps should be consistent.
    DCHECK(table_wal_assignment_map_.find(table_id) == table_wal_assignment_map_.end());
  }
  if (table_data_assignment_iter != table_data_assignment_map_.end()) {
    auto data_assignment_value_iter = table_data_assignment_map_[table_id].find(data_root_dir);
    DCHECK(data_assignment_value_iter != table_data_assignment_map_[table_id].end())
      << "No data directory index found for table: " << table_id;
    if (data_assignment_value_iter != table_data_assignment_map_[table_id].end()) {
      data_assignment_value_iter->second.erase(tablet_id);
      data_dirs_per_drive_[data_root_dir] -= 1;
    } else {
      LOG(WARNING) << "Tablet " << tablet_id << " not in the set for data directory "
                   << data_root_dir << "for table " << table_id;
    }
  }
  auto table_wal_assignment_iter = table_wal_assignment_map_.find(table_id);
  if (table_wal_assignment_iter != table_wal_assignment_map_.end()) {
    auto wal_assignment_value_iter = table_wal_assignment_map_[table_id].find(wal_root_dir);
    DCHECK(wal_assignment_value_iter != table_wal_assignment_map_[table_id].end())
      << "No wal directory index found for table: " << table_id;
    if (wal_assignment_value_iter != table_wal_assignment_map_[table_id].end()) {
      wal_assignment_value_iter->second.erase(tablet_id);
      wal_dirs_per_drive_[data_root_dir] -= 1;
    } else {
      LOG(WARNING) << "Tablet " << tablet_id << " not in the set for wal directory "
                   << wal_root_dir << "for table " << table_id;
    }
  }
}

client::YBClient& TSTabletManager::client() {
  return *client_future().get();
}

const std::shared_future<client::YBClient*>& TSTabletManager::client_future() {
  return server_->client_future();
}

void TSTabletManager::MaybeDoChecksForTests(const TableId& table_id) {
  // First check that the global RBS limits are respected if the flag is non-zero.
  if (PREDICT_FALSE(FLAGS_TEST_crash_if_remote_bootstrap_sessions_greater_than > 0) &&
      tablets_being_remote_bootstrapped_.size() >
          FLAGS_TEST_crash_if_remote_bootstrap_sessions_greater_than) {
    string tablets;
    // The purpose of limiting the number of remote bootstraps is to cap how much
    // network bandwidth all the RBS sessions use.
    // When we finish transferring the files, we wait until the role of the new peer
    // has been changed from PRE_VOTER to VOTER before we remove the tablet_id
    // from tablets_being_remote_bootstrapped_. Since it's possible to be here
    // because a few tablets are already open, and in the RUNNING state, but still
    // in the tablets_being_remote_bootstrapped_ list, we check the state of each
    // tablet before deciding if the load balancer has violated the concurrent RBS limit.
    size_t count = 0;
    for (const auto& tablet_id : tablets_being_remote_bootstrapped_) {
      TabletPeerPtr* tablet_peer = FindOrNull(tablet_map_, tablet_id);
      if (tablet_peer && (*tablet_peer)->state() == RaftGroupStatePB::RUNNING) {
        continue;
      }
      if (!tablets.empty()) {
        tablets += ", ";
      }
      tablets += tablet_id;
      count++;
    }
    if (count > FLAGS_TEST_crash_if_remote_bootstrap_sessions_greater_than) {
      LOG(FATAL) << "Exceeded the specified maximum number of concurrent remote bootstrap sessions."
                 << " Specified: " << FLAGS_TEST_crash_if_remote_bootstrap_sessions_greater_than
                 << ", number concurrent remote bootstrap sessions: "
                 << tablets_being_remote_bootstrapped_.size() << ", for tablets: " << tablets;
    }
  }

  // Check that the per-table RBS limits are respected if the flag is non-zero.
  if (PREDICT_FALSE(FLAGS_TEST_crash_if_remote_bootstrap_sessions_per_table_greater_than > 0) &&
      tablets_being_remote_bootstrapped_per_table_[table_id].size() >
          FLAGS_TEST_crash_if_remote_bootstrap_sessions_per_table_greater_than) {
    string tablets;
    size_t count = 0;
    for (const auto& tablet_id : tablets_being_remote_bootstrapped_per_table_[table_id]) {
      TabletPeerPtr* tablet_peer = FindOrNull(tablet_map_, tablet_id);
      if (tablet_peer && (*tablet_peer)->state() == RaftGroupStatePB::RUNNING) {
        continue;
      }
      if (!tablets.empty()) {
        tablets += ", ";
      }
      tablets += tablet_id;
      count++;
    }
    if (count > FLAGS_TEST_crash_if_remote_bootstrap_sessions_per_table_greater_than) {
      LOG(FATAL) << "Exceeded the specified maximum number of concurrent remote bootstrap "
                 << "sessions per table. Specified: "
                 << FLAGS_TEST_crash_if_remote_bootstrap_sessions_per_table_greater_than
                 << ", number of concurrent remote bootstrap sessions for table " << table_id
                 << ": " << tablets_being_remote_bootstrapped_per_table_[table_id].size()
                 << ", for tablets: " << tablets;
    }
  }
}

Status TSTabletManager::UpdateSnapshotsInfo(const master::TSSnapshotsInfoPB& info) {
  bool restorations_updated;
  RestorationCompleteTimeMap restoration_complete_time;
  {
    std::lock_guard lock(snapshot_schedule_info_mutex_);
    ++snapshot_schedules_version_;
    snapshot_schedule_info_.clear();
    for (const auto& schedule : info.schedules()) {
      auto schedule_id = VERIFY_RESULT(FullyDecodeSnapshotScheduleId(schedule.id()));
      snapshot_schedule_info_.emplace(schedule_id, SnapshotScheduleInfo{
          .last_snapshot_ht = HybridTime::FromPB(schedule.last_snapshot_hybrid_time()),
          .retention_duration_sec = schedule.has_retention_duration_sec()
              ? schedule.retention_duration_sec() : 0,
      });
      missing_snapshot_schedules_.erase(schedule_id);
    }
    HybridTime restorations_update_ht(info.last_restorations_update_ht());
    restorations_updated = restorations_update_ht != last_restorations_update_ht_;
    if (restorations_updated) {
      last_restorations_update_ht_ = restorations_update_ht;
      for (const auto& entry : info.restorations()) {
        auto id = VERIFY_RESULT(FullyDecodeTxnSnapshotRestorationId(entry.id()));
        auto complete_time = HybridTime::FromPB(entry.complete_time_ht());
        restoration_complete_time.emplace(id, complete_time);
      }
    }
  }
  if (!restorations_updated) {
    return Status::OK();
  }
  std::vector<tablet::TabletPtr> tablets;
  {
    SharedLock<RWMutex> shared_lock(mutex_);
    tablets.reserve(tablet_map_.size());
    for (const auto& entry : tablet_map_) {
      auto tablet = entry.second->shared_tablet_maybe_null();
      if (tablet) {
        tablets.push_back(tablet);
      }
    }
  }
  for (const auto& tablet : tablets) {
    RETURN_NOT_OK(tablet->CheckRestorations(restoration_complete_time));
  }
  return Status::OK();
}

HybridTime TSTabletManager::TEST_LastSnapshotHybridTime(
    const SnapshotScheduleId& schedule_id) const {
  std::lock_guard lock(snapshot_schedule_info_mutex_);
  auto it = snapshot_schedule_info_.find(schedule_id);
  return it != snapshot_schedule_info_.end() ? it->second.last_snapshot_ht : HybridTime::kMin;
}

HybridTime TSTabletManager::ComputeDbHistoryRetentionPinCutoff(
    HybridTime now, uint32_t db_oid, tablet::RaftGroupMetadata* metadata) const {

  const auto safety_window_cutoff =
      now.AddSeconds(-FLAGS_timestamp_history_retention_interval_sec);
  const auto hard_cap_cutoff = now.AddSeconds(-FLAGS_db_history_retention_pin_max_txn_age_sec);
  const auto pin = server_->GetClusterYsqlDbOldestPinnedReadTime(db_oid);
  // Without a pin, only the default safety window governs this database.
  HybridTime db_cutoff = pin.is_valid() ? pin : safety_window_cutoff;
  // Minimum safety window (retain at least timestamp_history_retention_interval_sec).
  db_cutoff.MakeAtMost(safety_window_cutoff);
  // Hard cap (retain at most db_history_retention_pin_max_txn_age_sec).
  const auto uncapped_cutoff = db_cutoff;
  db_cutoff.MakeAtLeast(hard_cap_cutoff);

  if (db_cutoff != uncapped_cutoff) {
    LOG(WARNING) << "Compacting past the history retention pin of database "
                 << metadata->namespace_name() << " (oid " << db_oid << "): pin " << pin
                 << ", held for " << now.PhysicalDiff(pin).ToPrettyString()
                 << ", is older than db_history_retention_pin_max_txn_age_sec ("
                 << FLAGS_db_history_retention_pin_max_txn_age_sec
                 << "s). Transactions reading at this time will fail with snapshot too old on "
                    "their next read. Tablet: "
                 << metadata->raft_group_id();
  }

  VLOG(1) << "DB history retention pin cutoff: " << db_cutoff << " (pin: " << pin
          << ", safety window: " << safety_window_cutoff
          << ", hard cap: " << hard_cap_cutoff << ") for tablet: "
          << metadata->raft_group_id();

  return db_cutoff;
}

docdb::HistoryCutoff TSTabletManager::AllowedHistoryCutoff(tablet::RaftGroupMetadata* metadata) {
  HybridTime result = HybridTime::kMax;
  // CDC SDK safe time
  if (metadata->cdc_sdk_safe_time() != HybridTime::kInvalid) {
    VLOG(1) << "CDC SDK historycutoff: " << metadata->cdc_sdk_safe_time()
            << " for tablet: " << metadata->raft_group_id();
    result = metadata->cdc_sdk_safe_time();
  }

  // Deferred uniqueness verification (#33444): while an index-backfill ordering generation
  // is active, every physical version in the verification window [backfill_read_ht,
  // verify_upper_ht] must survive compaction. Holding the cutoff at the persisted barrier
  // (backfill_read_ht.Decremented(); strictly below the window per the equality-insufficiency
  // analysis) preserves them: compaction's overwrite-based skip only drops records strictly
  // below the cutoff -- and, by the same property, never repacks in-window records into new
  // packed rows the verifier would misattribute. Fail closed like the xCluster path below: an
  // active generation whose barrier is missing blocks all GC rather than silently letting the
  // window be compacted away.
  const auto generation = metadata->index_backfill_ordering_generation();
  if (generation.active) {
    if (!generation.retention_barrier_ht) {
      YB_LOG_EVERY_N_SECS(WARNING, 30)
          << "Active index-backfill ordering generation without a retention barrier on tablet "
          << metadata->raft_group_id() << "; blocking history GC";
      return {.cotables_cutoff_ht = HybridTime::kInvalid, .primary_cutoff_ht = HybridTime::kMin};
    }
    VLOG(1) << "Index-backfill retention barrier: " << generation.retention_barrier_ht
            << " for tablet: " << metadata->raft_group_id();
    result.MakeAtMost(generation.retention_barrier_ht);
  }

  Status s = BackfillNamespaceIdIfNeeded(metadata->table_id(), *metadata, client());
  if (!s.ok()) {
    YB_LOG_EVERY_N_SECS(ERROR, 30) << "Unable to backfill tablet metadata namespace_id for tablet: "
                                   << metadata->raft_group_id() << ": " << s;
    // Only safe action is to block compaction from deleting any document versions.
    return {.cotables_cutoff_ht = HybridTime::kInvalid, .primary_cutoff_ht = HybridTime::kMin};
  }
  auto xcluster_safe_time_result =
      server_->GetXClusterContext().GetSafeTime(metadata->namespace_id());
  if (!xcluster_safe_time_result) {
    VLOG(1) << "XCluster GetSafeTime call failed with " << xcluster_safe_time_result.status()
            << " for namespace: " << metadata->namespace_id();
    // GetSafeTime call fails when special safetime value is set for a namespace -- this can happen
    // when we have new replication setup and safe time is not yet computed. In this case, we return
    // HybridTime::kMin to stop compaction from deleting any of the existing versions of documents.
    return {.cotables_cutoff_ht = HybridTime::kInvalid, .primary_cutoff_ht = HybridTime::kMin};
  }
  auto opt_xcluster_safe_time = *xcluster_safe_time_result;
  if (opt_xcluster_safe_time) {
    VLOG(1) << "XCluster historycutoff: " << *opt_xcluster_safe_time
            << " for tablet: " << metadata->raft_group_id();
    result.MakeAtMost(*opt_xcluster_safe_time);
  }

  // This logic in required to cleanup snapshot schedules that were removed at master.
  auto schedules = metadata->SnapshotSchedules();
  if (!schedules.empty()) {
    std::vector<SnapshotScheduleId> schedules_to_remove;
    bool is_sequences_data = metadata->table_id() == kPgSequencesDataTableId;
    {
      std::lock_guard lock(snapshot_schedule_info_mutex_);
      // The sequences_data table is shared across all YSQL databases but its tablets only track
      // last_snapshot_ht_ (which advances with each new snapshot). For clone/restore at an older
      // timestamp, we need to retain history back to now - retention_duration_sec.
      uint64_t max_retention_sec = 0;
      for (const auto& schedule_id : schedules) {
        auto it = snapshot_schedule_info_.find(schedule_id);
        if (it != snapshot_schedule_info_.end()) {
          if (is_sequences_data) {
            max_retention_sec = std::max(max_retention_sec, it->second.retention_duration_sec);
          }
          continue;
        }
        // We don't know this schedule.
        auto emplace_result =
            missing_snapshot_schedules_.emplace(schedule_id, snapshot_schedules_version_);
        if (!emplace_result.second &&
            emplace_result.first->second + 2 <= snapshot_schedules_version_) {
          // We don't know this schedule, and there are already 2 rounds of heartbeat passed
          // after we first time found that we don't know this schedule.
          // So it means that schedule was deleted.
          // One round is not enough, because schedule could be added after heartbeat processed on
          // master, but response not yet received on TServer.
          schedules_to_remove.push_back(schedule_id);
        }
      }
      if (max_retention_sec > 0) {
        auto retention_cutoff = server_->Clock()->Now().AddSeconds(-max_retention_sec);
        result.MakeAtMost(retention_cutoff);
      }
    }
    bool any_removed = false;
    for (const auto& schedule_id : schedules_to_remove) {
      any_removed = metadata->RemoveSnapshotSchedule(schedule_id) || any_removed;
    }
    if (any_removed) {
      WARN_NOT_OK(metadata->Flush(), "Failed to flush metadata");
    }
  }
  // Apply the cluster-wide per-database history retention pin (aggregated by the master across
  // all live tservers) on YSQL tables. The pin is bounded by:
  //  * minimum safety window: never collapse history newer than now -
  //    timestamp_history_retention_interval_sec, even if the pin would allow it.
  //  * hard cap: always allow compaction of history older than now -
  //    db_history_retention_pin_max_txn_age_sec, even if a pin is still protecting it
  //    (so a single long-running transaction cannot block compaction forever).
  // When neither bound binds, compact based on the pin: history older than the pin is compactable,
  // history at or after the pin is retained.
  //
  // In the event where a transaction runs longer than the hard cap and gets forcefully compacted,
  // the session's published pin is not cleared until the transaction ends. However, with the
  // snapshot gone, the transaction should fail with snapshot too old error, which aborts and calls
  // FinishTransaction, where the pin will be cleared.
  if (FLAGS_enable_db_history_retention_pins && metadata->table_type() == PGSQL_TABLE_TYPE &&
      !metadata->namespace_id().empty()) {
    auto db_oid_result = GetPgsqlDatabaseOid(metadata->namespace_id());
    if (db_oid_result.ok()) {
      const auto now = server_->Clock()->Now();

      const auto db_cutoff = ComputeDbHistoryRetentionPinCutoff(now, *db_oid_result, metadata);
      result.MakeAtMost(db_cutoff);
    } else {
      YB_LOG_EVERY_N_SECS(WARNING, 30)
          << "Unable to resolve db_oid for namespace " << metadata->namespace_id()
          << " on tablet " << metadata->raft_group_id() << ": " << db_oid_result.status();
    }
  }

  VLOG(1) << "Setting the allowed history cutoff: " << result
          << " for tablet: " << metadata->raft_group_id();
  return {.cotables_cutoff_ht = HybridTime::kInvalid, .primary_cutoff_ht = result};
}

void TSTabletManager::FlushDirtySuperblocks() {
  for (const auto& peer : GetTabletPeers()) {
    if (peer->state() == RUNNING && peer->tablet_metadata()->IsLazySuperblockFlushEnabled()) {
      auto s = peer->tablet_metadata()->Flush(tablet::OnlyIfDirty::kTrue);
      if (!s.ok()) {
        LOG(WARNING) << "Failed flushing superblock for tablet " << peer->tablet_id()
                     << " from background thread: " << s;
      }
    }
  }
}

void TSTabletManager::EnterQuiescentModeForIdleTablets() {
  // Before the first master heartbeat xCluster reports no WAL retention, so a tablet of an
  // xCluster producer could delete WAL that a consumer still needs.
  if (!server_->XClusterProducerStateKnown()) {
    quiescent_tablets_bg_task_->SetInterval(1s);
    return;
  }
  // Tablets registered while disabled are queued 1s out, so after the flag is raised they are
  // due at the next run.
  if (FLAGS_quiescent_tablet_idle_sec <= 0) {
    quiescent_tablets_bg_task_->SetInterval(1h);
    return;
  }
  const auto now = CoarseMonoClock::Now();
  auto next_run = now + std::min<CoarseDuration>(
      kQuiescentTabletsMaxCheckInterval, tablet::QuiescentTabletIdleTime());
  while (FLAGS_quiescent_tablet_idle_sec > 0) {
    QuiescentCheck check;
    {
      std::lock_guard lock(quiescent_checks_mutex_);
      if (quiescent_checks_.empty()) {
        break;
      }
      if (quiescent_checks_.top().time > now) {
        next_run = std::min(next_run, quiescent_checks_.top().time);
        break;
      }
      check = quiescent_checks_.top();
      quiescent_checks_.pop();
    }
    if (shutdown_started_.load(std::memory_order_acquire)) {
      return;
    }
    auto peer = check.peer.lock();
    if (!peer) {
      continue;
    }
    check.time = peer->MaybeEnterQuiescentMode(now);
    std::lock_guard lock(quiescent_checks_mutex_);
    quiescent_checks_.push(std::move(check));
  }
  quiescent_tablets_bg_task_->SetInterval(std::max(
      std::chrono::duration_cast<std::chrono::milliseconds>(next_run - now), 1ms));
}

void TSTabletManager::WaitForRemoteSessionsToEnd(
    TabletRemoteSessionType session_type, const std::string& debug_session_string) const {
  const MonoDelta kSingleWait = 10ms;
  const MonoDelta kReportInterval = 5s;
  const MonoDelta kMaxWait = 30s;
  MonoDelta waited = MonoDelta::kZero;
  MonoDelta next_report_time = kReportInterval;
  while (true) {
    {
      std::lock_guard lock(mutex_);
      auto& remote_clients = session_type == TabletRemoteSessionType::kBootstrap
                                 ? remote_bootstrap_clients_
                                 : snapshot_transfer_clients_;
      const auto& remaining_sessions = remote_clients.num_clients_;
      const auto& source_addresses = remote_clients.source_addresses_;
      if (remaining_sessions == 0) return;

      if (waited >= next_report_time) {
        if (waited >= kMaxWait) {
          std::string addr = "";
          for (auto iter = source_addresses.begin(); iter != source_addresses.end(); iter++) {
            if (iter == source_addresses.begin()) {
              addr += iter->first;
            } else {
              addr += "," + iter->first;
            }
          }
          LOG_WITH_PREFIX(DFATAL) << Format(
              "Waited for $0ms. Still had $1 pending $2: $3", waited.ToMilliseconds(),
              remaining_sessions, debug_session_string, addr);
        } else {
          LOG_WITH_PREFIX(WARNING) << Format(
              "Still waiting for $0 ongoing $1 to finish after $2", remaining_sessions,
              debug_session_string, waited);
        }
        next_report_time = std::min(kMaxWait, waited + kReportInterval);
      }
    }

    SleepFor(kSingleWait);
    waited += kSingleWait;
  }
}

Result<tablet::TabletPeerPtr> TSTabletManager::RegisterRemoteClientAndLookupTablet(
    const TabletId& tablet_id, const std::string& private_addr, const std::string& log_prefix,
    RemoteClients* remote_clients, std::function<Status()> callback) {
  SCHECK_NOTNULL(remote_clients);

  std::lock_guard lock(mutex_);
  // To prevent racing against Shutdown, we increment this as soon as we start. This should be
  // done before checking for ClosingUnlocked, as on shutdown, we proceed in reverse:
  // - first mark as closing
  // - then wait for num_tablets_being_remote_bootstrapped_ == 0
  remote_clients->num_clients_++;
  remote_clients->source_addresses_[private_addr]++;

  auto tablet = VERIFY_RESULT(CheckStateAndLookupTabletUnlocked(tablet_id, log_prefix));
  RETURN_NOT_OK(callback());
  return tablet;
}

void TSTabletManager::DecrementRemoteSessionCount(
    const std::string& private_addr, RemoteClients* remote_clients) {
  std::lock_guard lock(mutex_);
  auto& source_addresses = remote_clients->source_addresses_;
  auto iter = source_addresses.find(private_addr);
  if (iter != source_addresses.end()) {
    if (--(iter->second) == 0) {
      source_addresses.erase(iter);
    }
  }
  remote_clients->num_clients_--;
}

template <class Key>
Result<tablet::TabletPeerPtr> TSTabletManager::CheckStateAndLookupTabletUnlocked(
    const Key& tablet_id, const std::string& log_prefix) const {
  if (ClosingUnlocked()) {
    auto result = STATUS_FORMAT(
        IllegalState, "Starting remote session in wrong state: $0",
        TSTabletManagerStatePB_Name(state_));
    LOG(WARNING) << log_prefix << result;
    return result;
  }

  return LookupTabletUnlocked(tablet_id);
}

template <class RemoteClient>
std::unique_ptr<RemoteClient> TSTabletManager::InitRemoteClient(
    const std::string& log_prefix, const TabletId& tablet_id, const PeerId& source_uuid,
    const std::string& source_addr, const std::string& debug_session_string,
    std::function<bool()> is_cancelled) {
  const auto& init_msg = Format(
      "$0 Initiating $1 from Peer $2 ($3)", log_prefix, debug_session_string, source_uuid,
      source_addr);
  LOG(INFO) << init_msg;
  TRACE(init_msg);
  return std::make_unique<RemoteClient>(tablet_id, fs_manager_, std::move(is_cancelled));
}

client::YBMetaDataCache* TSTabletManager::CreateYBMetaDataCache() {
  // Acquire lock for creating new instances, and make sure that some other thread has not already
  // initialized the cache.
  std::lock_guard<simple_spinlock> lock(metadata_cache_spinlock_);
  if (!metadata_cache_) {
    auto meta_data_cache_mem_tracker =
        MemTracker::FindOrCreateTracker(0, "Metadata cache", server_->mem_tracker());
    metadata_cache_holder_ = std::make_shared<client::YBMetaDataCache>(
        server_->client_future().get(), false /* Update permissions cache */,
        meta_data_cache_mem_tracker);
    metadata_cache_.store(metadata_cache_holder_.get(), std::memory_order_release);
  }
  return metadata_cache_holder_.get();
}

// Reader doesn't acquire any lock, writer ensures that only one writer creates the object under
// lock.
client::YBMetaDataCache* TSTabletManager::YBMetaDataCache() const {
  return metadata_cache_.load(std::memory_order_acquire);
}

void TSTabletManager::UpdateCompactFlushRateLimitBytesPerSec() {
  const auto sharing_mode = docdb::GetRocksDBRateLimiterSharingMode();
  const auto rate_limit_bps = FLAGS_rocksdb_compact_flush_rate_limit_bytes_per_sec;
  LOG_WITH_PREFIX_AND_FUNC(INFO) << "Compact flush rate limiter: "
      "sharing mode = " << sharing_mode << ", rate limit bytes per second = " << rate_limit_bps;

  if (tablet_options_.rate_limiter) {
    // Sanity check to make sure sharing_mode has expected value. That should not happen, but
    // even if that happens, it has no effect on the system and the system is in the stable state
    // as the sharing mode is used only during startup.
    LOG_IF_WITH_PREFIX(WARNING, (sharing_mode != docdb::RateLimiterSharingMode::TSERVER))
        << "Shared compact flush rate limiter should not exist in non-sharing mode";

    auto ret = tablet_options_.rate_limiter->SetBytesPerSecond(rate_limit_bps);
    if (!ret.ok()) {
      LOG_WITH_PREFIX(WARNING)
          << "Shared rate compact flush limiter: set bytes_per_second failed: " << ret.status();
    } else if (*ret) {
      LOG_WITH_PREFIX(INFO) << "Shared compact flush rate limiter: "
                            << "set bytes_per_second to " << rate_limit_bps;
    }
  } else {
    // Sanity check to make sure sharing_mode has expected value. That should not happen, but
    // even if that happens, it has no effect on the system and the system is in the stable state
    // as the sharing mode is used only during startup.
    LOG_IF_WITH_PREFIX(WARNING, (sharing_mode != docdb::RateLimiterSharingMode::NONE))
        << "Shared compact flush rate limiter should exist in sharing mode";

    for (const TabletPeerPtr& peer : GetTabletPeers()) {
      if (peer->state() != RUNNING) {
        // It is not safe to access tablet's rocksdb while the tablet is not yet running.
        // In this case we skip rate limiter update here, but it is covered by the tablet
        // startup, when the one is being changed into running state.
        continue;
      }

      auto tablet_result = peer->shared_tablet();
      if (!tablet_result.ok()) {
        LOG(WARNING) << peer->LogPrefix()
                     << "Compact flush rate limiter update failed: " << tablet_result.status();
        continue;
      }

      (*tablet_result)->SetCompactFlushRateLimitBytesPerSec(rate_limit_bps);
    }
  }
}

void TSTabletManager::UpdateAllowCompactionFailures() {
  std::string allow_compaction_failures_for_tablet_ids;
  {
    std::lock_guard lock(mutex_);
    allow_compaction_failures_for_tablet_ids_ = FLAGS_allow_compaction_failures_for_tablet_ids;
    allow_compaction_failures_for_tablet_ids = allow_compaction_failures_for_tablet_ids_;
  }
  for (const auto& tablet_peer : GetTabletPeers()) {
    const auto shared_tablet = tablet_peer->shared_tablet_maybe_null();
    if (!shared_tablet) {
      continue;
    }

    const auto allow_compaction_failures = rocksdb::AllowCompactionFailures(
        allow_compaction_failures_for_tablet_ids.contains(shared_tablet->tablet_id()));

    shared_tablet->SetAllowCompactionFailures(allow_compaction_failures);
  }
}

void TSTabletManager::UpdateVectorIndexCompactionLimit() {
  PriorityThreadPoolToken* token = nullptr;
  {
    std::lock_guard lock(vector_index_thread_pool_mutex_);
    token = vector_index_compaction_token_.get();
  }

  if (!token) {
    LOG_WITH_PREFIX(WARNING) <<
        "Vector index priority thread pool does not configured, "
        "ignoring 'vector_index_compactions_limit' gflag update";
    return;
  }

  const auto compactions_limit = FLAGS_vector_index_num_compactions_limit;
  token->SetMaxConcurrency(compactions_limit);
  LOG_WITH_PREFIX(INFO) <<
      "Vector index priority thread pool max concurency is set to " << compactions_limit;
}

rpc::ThreadPool* TSTabletManager::VectorIndexThreadPool(tablet::VectorIndexThreadPoolType type) {
  auto& thread_pool_ptr = vector_index_thread_pools_[std::to_underlying(type)];
  auto result = thread_pool_ptr.get();
  if (result) {
    return result;
  }
  std::lock_guard lock(vector_index_thread_pool_mutex_);
  result = thread_pool_ptr.get();
  if (result) {
    return result;
  }
  rpc::ThreadPoolOptions options = {
    .name = Format("vi_$0_tp", type),
    .max_workers = type == tablet::VectorIndexThreadPoolType::kInsert
        ? FLAGS_vector_index_concurrent_writes : 0,
  };
  if (options.max_workers == 0) {
    // Auto: use all CPUs, but cap under sanitizers (see SanitizerCappedConcurrency) so the vector
    // index thread pools do not saturate an instrumented machine.
    options.max_workers = SanitizerCappedConcurrency();
  }
  LOG(INFO) << "Use " << options.max_workers << " for vector index " << type << " thread pool";
  thread_pool_ptr.reset(result = new rpc::ThreadPool(std::move(options)));
  return result;
}

PriorityThreadPoolTokenPtr TSTabletManager::VectorIndexCompactionToken() {
  std::lock_guard lock(vector_index_thread_pool_mutex_);
  if (!vector_index_compaction_token_) {
    vector_index_compaction_token_ = std::make_shared<PriorityThreadPoolToken>(
        *docdb::GetGlobalPriorityThreadPool(), FLAGS_vector_index_num_compactions_limit);
  }
  return vector_index_compaction_token_;
}

Status DeleteTabletData(const RaftGroupMetadataPtr& meta,
                        TabletDataState data_state,
                        const string& uuid,
                        const yb::OpId& last_logged_opid,
                        TSTabletManager* ts_manager,
                        FsManager* fs_manager) {
  const string& tablet_id = meta->raft_group_id();
  const string kLogPrefix = LogPrefix(tablet_id, uuid);
  LOG(INFO) << kLogPrefix << "Deleting tablet data with delete state "
            << TabletDataState_Name(data_state);
  CHECK(data_state == TABLET_DATA_DELETED ||
        data_state == TABLET_DATA_TOMBSTONED)
      << "Unexpected data_state to delete tablet " << meta->raft_group_id() << ": "
      << TabletDataState_Name(data_state) << " (" << data_state << ")";

  // Note: Passing an unset 'last_logged_opid' will retain the last_logged_opid
  // that was previously in the metadata.
  RETURN_NOT_OK(meta->DeleteTabletData(data_state, last_logged_opid));
  LOG(INFO) << kLogPrefix << "Tablet deleted. Last logged OpId: "
            << meta->tombstone_last_logged_opid();
  MAYBE_FAULT(FLAGS_TEST_fault_crash_after_blocks_deleted);

  RETURN_NOT_OK(Log::DeleteOnDiskData(
      meta->fs_manager()->env(), meta->raft_group_id(), meta->wal_dir(),
      meta->fs_manager()->uuid()));
  MAYBE_FAULT(FLAGS_TEST_fault_crash_after_wal_deleted);

  // We do not delete the superblock or the consensus metadata when tombstoning
  // a tablet.
  if (data_state == TABLET_DATA_TOMBSTONED) {
    return Status::OK();
  }

  // Only TABLET_DATA_DELETED tablets get this far.
  RETURN_NOT_OK(ConsensusMetadata::DeleteOnDiskData(meta->fs_manager(), meta->raft_group_id()));
  MAYBE_FAULT(FLAGS_TEST_fault_crash_after_cmeta_deleted);
  return meta->DeleteSuperBlock();
}

void LogAndTombstone(const RaftGroupMetadataPtr& meta,
                     const std::string& msg,
                     const std::string& uuid,
                     const Status& s,
                     TSTabletManager* ts_manager) {
  const string& tablet_id = meta->raft_group_id();
  const string kLogPrefix = LogPrefix(tablet_id, uuid);
  LOG(WARNING) << kLogPrefix << msg << ": " << s.ToString();

  // Tombstone the tablet when remote bootstrap fails.
  LOG(INFO) << kLogPrefix << "Tombstoning tablet after failed remote bootstrap";
  Status delete_status = DeleteTabletData(meta,
                                          TABLET_DATA_TOMBSTONED,
                                          uuid,
                                          yb::OpId(),
                                          ts_manager);

  if (PREDICT_FALSE(FLAGS_TEST_sleep_after_tombstoning_tablet_secs > 0)) {
    // We sleep here so that the test can verify that the state of the tablet is
    // TABLET_DATA_TOMBSTONED.
    LOG(INFO) << "Sleeping after remote bootstrap failed";
    SleepFor(MonoDelta::FromSeconds(FLAGS_TEST_sleep_after_tombstoning_tablet_secs));
  }

  if (PREDICT_FALSE(!delete_status.ok())) {
    // This failure should only either indicate a bug or an IO error.
    LOG(FATAL) << kLogPrefix << "Failed to tombstone tablet after remote bootstrap: "
               << delete_status.ToString();
  }

  // Remove the child tracker if present.
  if (ts_manager != nullptr) {
    auto tracker = MemTracker::FindTracker(
        Format("tablet-$0", meta->raft_group_id()), ts_manager->server()->mem_tracker());
    if (tracker) {
      tracker->UnregisterFromParent();
    }
  }
}

TransitionInProgressDeleter::TransitionInProgressDeleter(
    TransitionInProgressMap* map, std::mutex* mutex, const TabletId& tablet_id)
    : in_progress_(map), mutex_(mutex), tablet_id_(tablet_id) {}

TransitionInProgressDeleter::~TransitionInProgressDeleter() {
  std::string transition;
  {
    std::unique_lock<std::mutex> lock(*mutex_);
    const auto iter = in_progress_->find(tablet_id_);
    CHECK(iter != in_progress_->end());
    transition = iter->second;
    in_progress_->erase(iter);
  }
  LOG(INFO) << "Deleted transition in progress " << transition
            << " for tablet " << tablet_id_;
}

Status ShutdownAndTombstoneTabletPeerNotOk(
    const Status& status, const tablet::TabletPeerPtr& tablet_peer,
    const tablet::RaftGroupMetadataPtr& meta, const std::string& uuid, const char* msg,
    TSTabletManager* ts_tablet_manager) {
  if (status.ok()) {
    return status;
  }
  // If shutdown was initiated by someone else we should not wait for shutdown to complete.
  if (tablet_peer && tablet_peer->StartShutdown(
                         tablet::DisableFlushOnShutdown::kFalse, tablet::AbortOps::kFalse)) {
    tablet_peer->CompleteShutdown();
  }
  tserver::LogAndTombstone(meta, msg, uuid, status, ts_tablet_manager);
  return status;
}

} // namespace yb::tserver
