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

#include "yb/tserver/tserver_metrics_heartbeat_data_provider.h"

#include "yb/consensus/log.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/master/master_heartbeat.pb.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/tablet_vector_indexes.h"

#include "yb/tserver/xcluster_consumer_if.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver_service.service.h"

#include "yb/util/logging.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/metrics.h"

DEFINE_RUNTIME_int32(tserver_heartbeat_metrics_interval_ms, 5000,
    "Interval (in milliseconds) at which tserver sends its metrics in a heartbeat to master.");

DEFINE_RUNTIME_bool(tserver_heartbeat_metrics_add_drive_data, true,
            "Add drive data to metrics which tserver sends to master");

DEFINE_RUNTIME_bool(tserver_heartbeat_metrics_add_replication_status, true,
            "Add replication status to metrics tserver sends to master");

DEFINE_RUNTIME_bool(tserver_heartbeat_metrics_add_leader_info, true,
            "Add leader info to metrics tserver sends to master");

DEFINE_RUNTIME_bool(tserver_heartbeat_metrics_send_tablet_metadata_on_change, true,
    "Send a tablet's storage metadata and full compaction status to the master only when they "
    "changed since the master last processed them, instead of in every metrics heartbeat.");

DEFINE_RUNTIME_uint64(tserver_heartbeat_metrics_storage_size_change_threshold_bytes, 1024 * 1024,
    "Changes of at most this many bytes in a tablet's WAL size or total on-disk size alone do not "
    "count as a storage metadata change for "
    "tserver_heartbeat_metrics_send_tablet_metadata_on_change.");

DECLARE_uint64(rocksdb_max_file_size_for_compaction);
DECLARE_bool(enable_tiered_storage);

using namespace std::literals;

namespace yb {
namespace tserver {

namespace {

// WAL and total size move with every write; the other fields change only on flush, compaction,
// split or backfill, so they are compared exactly.
bool StorageMetadataChanged(
    const master::TabletDriveStorageMetadataPB& acked,
    const master::TabletDriveStorageMetadataPB& current) {
  auto size_changed = [](uint64_t acked_size, uint64_t current_size) {
    auto diff = acked_size > current_size ? acked_size - current_size : current_size - acked_size;
    return diff > FLAGS_tserver_heartbeat_metrics_storage_size_change_threshold_bytes;
  };
  return acked.sst_file_size() != current.sst_file_size() ||
         acked.uncompressed_sst_file_size() != current.uncompressed_sst_file_size() ||
         acked.vector_index_size() != current.vector_index_size() ||
         acked.may_have_orphaned_post_split_data() != current.may_have_orphaned_post_split_data() ||
         acked.has_active_vector_index_backfill() != current.has_active_vector_index_backfill() ||
         size_changed(acked.wal_file_size(), current.wal_file_size()) ||
         size_changed(acked.total_size(), current.total_size());
}

} // namespace

TServerMetricsHeartbeatDataProvider::TServerMetricsHeartbeatDataProvider(TabletServer* server)
    : PeriodicalHeartbeatDataProvider(server), start_time_(MonoTime::Now()) {}

MonoDelta TServerMetricsHeartbeatDataProvider::Period() const {
  return MonoDelta::FromMilliseconds(FLAGS_tserver_heartbeat_metrics_interval_ms);
}

void TServerMetricsHeartbeatDataProvider::AddData(
    const master::TSHeartbeatResponsePB& last_resp, master::TSHeartbeatRequestPB* req) {
  // Still set here only if the previous heartbeat got no successful response.
  pending_storage_metadata_.clear();
  pending_full_compaction_status_.clear();
  PeriodicalHeartbeatDataProvider::AddData(last_resp, req);
}

void TServerMetricsHeartbeatDataProvider::OnHeartbeatResponse(
    const master::TSHeartbeatResponsePB& resp) {
  if (resp.tablet_metadata_processed()) {
    for (const auto& tablet_id : resp.tablet_metadata_not_applied()) {
      pending_storage_metadata_.erase(tablet_id);
      pending_full_compaction_status_.erase(tablet_id);
    }
    for (auto& [tablet_id, storage_metadata] : pending_storage_metadata_) {
      acked_storage_metadata_[tablet_id] = std::move(storage_metadata);
    }
    for (auto& [tablet_id, status] : pending_full_compaction_status_) {
      acked_full_compaction_status_[tablet_id] = std::move(status);
    }
  }
  pending_storage_metadata_.clear();
  pending_full_compaction_status_.clear();
}

void TServerMetricsHeartbeatDataProvider::DoAddData(
    bool needs_full_tablet_report, master::TSHeartbeatRequestPB* req) {
  // Get the total memory used.
  size_t mem_usage = MemTracker::GetRootTracker()->GetUpdatedConsumption(true /* force */);
  auto* metrics = req->mutable_metrics();
  metrics->set_total_ram_usage(static_cast<int64_t>(mem_usage));
  VLOG_WITH_PREFIX(4) << "Total Memory Usage: " << mem_usage;

  uint64_t total_file_sizes = 0;
  uint64_t uncompressed_file_sizes = 0;
  uint64_t num_files = 0;

  bool no_full_tablet_report = !req->has_tablet_report() || req->tablet_report().is_incremental();
  bool should_add_tablet_data =
      FLAGS_tserver_heartbeat_metrics_add_drive_data && no_full_tablet_report;

  // A full tablet report means the master (re)built its view of this tserver's replicas.
  if (needs_full_tablet_report) {
    acked_storage_metadata_.clear();
    acked_full_compaction_status_.clear();
  }
  std::unordered_set<TabletId> tablets_with_storage_metadata;
  std::unordered_set<TabletId> tablets_with_full_compaction_status;

  for (const auto& tablet_peer : server().tablet_manager()->GetTabletPeers()) {
    if (tablet_peer) {
      auto tablet = tablet_peer->shared_tablet_maybe_null();
      if (tablet) {
        auto on_disk_size_info = tablet_peer->GetOnDiskSizeInfo();
        total_file_sizes += on_disk_size_info.sst_files_disk_size;
        uncompressed_file_sizes += on_disk_size_info.uncompressed_sst_files_disk_size;
        num_files += tablet->GetCurrentVersionNumSSTFiles();
        if (should_add_tablet_data && tablet_peer->log_available() &&
            CanServeTabletData(tablet_peer->tablet_metadata()->tablet_data_state())) {
          const auto& tablet_id = tablet_peer->tablet_id();
          master::TabletDriveStorageMetadataPB storage_metadata;
          storage_metadata.set_tablet_id(tablet_id);
          storage_metadata.set_sst_file_size(on_disk_size_info.sst_files_disk_size);
          storage_metadata.set_wal_file_size(on_disk_size_info.wal_files_disk_size);
          storage_metadata.set_uncompressed_sst_file_size(
              on_disk_size_info.uncompressed_sst_files_disk_size);
          storage_metadata.set_may_have_orphaned_post_split_data(
                tablet->MayHaveOrphanedPostSplitData());
          storage_metadata.set_total_size(on_disk_size_info.total_on_disk_size);
          storage_metadata.set_vector_index_size(on_disk_size_info.vector_index_disk_size);
          storage_metadata.set_has_active_vector_index_backfill(
              tablet->vector_indexes().HasActiveBackfill());
          tablets_with_storage_metadata.insert(tablet_id);
          auto acked = acked_storage_metadata_.find(tablet_id);
          if (!FLAGS_tserver_heartbeat_metrics_send_tablet_metadata_on_change ||
              acked == acked_storage_metadata_.end() ||
              StorageMetadataChanged(acked->second, storage_metadata)) {
            req->add_storage_metadata()->CopyFrom(storage_metadata);
            pending_storage_metadata_[tablet_id] = std::move(storage_metadata);
          }
          if (FLAGS_tserver_heartbeat_metrics_add_leader_info) {
            auto consensus_result = tablet_peer->GetRaftConsensus();
            if (consensus_result) {
              MicrosTime ht_lease_exp;
              // Only for a leader: the master ignores leader_info from a replica that it does not
              // hold as the leader, see MasterHeartbeatServiceImpl::ProcessLeaderInfo.
              auto leader_lease_status =
                  consensus_result.get()->TryGetLeaderLeaseStatus(&ht_lease_exp);
              if (leader_lease_status) {
                auto leader_info = req->add_leader_info();
                leader_info->set_tablet_id(tablet_peer->tablet_id());
                leader_info->set_leader_lease_status(*leader_lease_status);
                if (*leader_lease_status == consensus::LeaderLeaseStatus::HAS_LEASE) {
                  leader_info->set_ht_lease_expiration(ht_lease_exp);
                }
              }
            }
          }
        }

        if (no_full_tablet_report) {
          const auto& tablet_id = tablet->tablet_id();
          master::FullCompactionStatusPB full_compaction_status;
          full_compaction_status.set_tablet_id(tablet_id);
          if (tablet->HasActiveFullCompaction()) {
            full_compaction_status.set_full_compaction_state(tablet::COMPACTING);
          } else {
            full_compaction_status.set_full_compaction_state(tablet::IDLE);
          }
          full_compaction_status.set_last_full_compaction_time(
              tablet->metadata()->last_full_compaction_time());
          tablets_with_full_compaction_status.insert(tablet_id);
          auto acked = acked_full_compaction_status_.find(tablet_id);
          if (!FLAGS_tserver_heartbeat_metrics_send_tablet_metadata_on_change ||
              acked == acked_full_compaction_status_.end() ||
              acked->second.full_compaction_state() !=
                  full_compaction_status.full_compaction_state() ||
              acked->second.last_full_compaction_time() !=
                  full_compaction_status.last_full_compaction_time()) {
            req->add_full_compaction_statuses()->CopyFrom(full_compaction_status);
            pending_full_compaction_status_[tablet_id] = std::move(full_compaction_status);
          }
        }
      }
    }
  }
  // Tablets gone from this tserver may come back with a new, empty replica entry on the master.
  if (should_add_tablet_data) {
    std::erase_if(acked_storage_metadata_, [&tablets_with_storage_metadata](const auto& entry) {
      return !tablets_with_storage_metadata.contains(entry.first);
    });
  }
  if (no_full_tablet_report) {
    std::erase_if(
        acked_full_compaction_status_, [&tablets_with_full_compaction_status](const auto& entry) {
          return !tablets_with_full_compaction_status.contains(entry.first);
        });
  }
  // Report xCluster consumer heartbeat info via the metric collector only when a full report is
  // required. The partial reports are sent via the regular heartbeat request.
  if (needs_full_tablet_report && FLAGS_tserver_heartbeat_metrics_add_replication_status) {
    auto xcluster_consumer = server().GetXClusterConsumer();
    if (xcluster_consumer != nullptr) {
      xcluster_consumer->PopulateMasterHeartbeatRequest(req, needs_full_tablet_report);
    }
  }

  metrics->set_total_sst_file_size(total_file_sizes);
  metrics->set_uncompressed_sst_file_size(uncompressed_file_sizes);
  metrics->set_num_sst_files(num_files);

  // Get the total number of read and write operations.
  auto reads_hist = server().GetMetricsHistogram(
      TabletServerServiceRpcMethodIndexes::kRead);
  uint64_t num_reads = (reads_hist != nullptr) ? reads_hist->TotalCount() : 0;

  auto writes_hist = server().GetMetricsHistogram(
      TabletServerServiceRpcMethodIndexes::kWrite);
  uint64_t num_writes = (writes_hist != nullptr) ? writes_hist->TotalCount() : 0;

  // Calculate the read and write ops per second.
  MonoDelta diff = CoarseMonoClock::Now() - prev_run_time();
  double_t div = diff.ToSeconds();

  double rops_per_sec = (div > 0 && num_reads > 0) ?
      (static_cast<double>(num_reads - prev_reads_) / div) : 0;

  double wops_per_sec = (div > 0 && num_writes > 0) ?
      (static_cast<double>(num_writes - prev_writes_) / div) : 0;

  prev_reads_ = num_reads;
  prev_writes_ = num_writes;
  metrics->set_read_ops_per_sec(rops_per_sec);
  metrics->set_write_ops_per_sec(wops_per_sec);
  uint64_t uptime_seconds = CalculateUptime();

  metrics->set_uptime_seconds(uptime_seconds);
  // If the "max file size for compaction" flag is greater than 0, then tablet splitting should
  // be disabled for tablets with a default TTL.
  metrics->set_disable_tablet_split_if_default_ttl(FLAGS_rocksdb_max_file_size_for_compaction > 0);

  VLOG_WITH_PREFIX(4) << "Read Ops per second: " << rops_per_sec;
  VLOG_WITH_PREFIX(4) << "Write Ops per second: " << wops_per_sec;
  VLOG_WITH_PREFIX(4) << "Total SST File Sizes: "<< total_file_sizes;
  VLOG_WITH_PREFIX(4) << "Uptime seconds: "<< uptime_seconds;

  if (FLAGS_tserver_heartbeat_metrics_add_drive_data) {
    auto* fs_mgr = server().fs_manager();
    for (const std::string& path : fs_mgr->GetFsRootDirs()) {
      auto stat = server().GetEnv()->GetFilesystemStatsBytes(path.c_str());
      if (!stat.ok()) {
        continue;
      }
      auto* path_metric = metrics->add_path_metrics();
      path_metric->set_path_id(path);
      path_metric->set_used_space(stat->used_space);
      path_metric->set_total_space(stat->total_space);
      // Advertise the storage tier for data roots (tiered storage only). A WAL-only root has no
      // tier: it still reports its space, which counts toward the node's capacity, but it is
      // never counted as a data disk on any tier.
      if (FLAGS_enable_tiered_storage) {
        const auto& tier = fs_mgr->GetTierForDataRoot(path);
        if (!tier.empty()) {
          path_metric->set_storage_tier(tier);
        }
      }
    }
  }
}

uint64_t TServerMetricsHeartbeatDataProvider::CalculateUptime() {
  MonoDelta delta = MonoTime::Now().GetDeltaSince(start_time_);
  uint64_t uptime_seconds = static_cast<uint64_t>(delta.ToSeconds());
  return uptime_seconds;
}


} // namespace tserver
} // namespace yb
