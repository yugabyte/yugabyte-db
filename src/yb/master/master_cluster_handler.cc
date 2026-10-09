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

#include "yb/master/master_cluster_handler.h"

#include <unordered_set>

#include "yb/master/catalog_manager.h"
#include "yb/master/catalog_manager_util.h"
#include "yb/master/master_cluster.pb.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_util.h"
#include "yb/master/sys_catalog.h"
#include "yb/master/ts_descriptor.h"
#include "yb/master/ts_manager.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/format.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"

DECLARE_bool(send_blacklisted_tservers_on_heartbeat);
DECLARE_bool(ysql_yb_enable_listen_notify);

DEFINE_RUNTIME_int32(blacklist_progress_initial_delay_secs, yb::master::kDelayAfterFailoverSecs,
    "When a master leader failsover, the time until which the progress of load movement "
    "off the blacklisted tservers is reported as 0. This initial delay "
    "gives sufficient time for heartbeats so that we don't report"
    " a premature incorrect completion.");

DEFINE_RUNTIME_bool(delay_leader_blacklist_completion_percent_until_tservers_heartbeat, true,
    "When set, the master will wait for all live tservers to heartbeat before reporting "
    "leader blacklist completion percent.");
TAG_FLAG(delay_leader_blacklist_completion_percent_until_tservers_heartbeat, advanced);

DEFINE_RUNTIME_bool(wait_for_full_tablet_reports_on_blacklist_completion, false,
    "When no blacklisted replicas are found after master failover, wait for full tablet reports "
    "from all known live tservers before reporting 100% completion. Requires "
    "persist_tserver_registry to include live tservers that have not heartbeated to this leader. "
    "A live tserver that never completes its report can block completion; disable this flag to "
    "restore the time-based grace period.");
TAG_FLAG(wait_for_full_tablet_reports_on_blacklist_completion, advanced);

DEFINE_RUNTIME_bool(delay_blacklist_completion_percent_until_tservers_heartbeat, true,
    "When set, the master will wait for all live tservers to heartbeat before reporting "
    "blacklist load move completion percent.");
TAG_FLAG(delay_blacklist_completion_percent_until_tservers_heartbeat, advanced);

namespace yb::master {

MasterClusterHandler::MasterClusterHandler(CatalogManager* catalog_manager, TSManager* ts_manager)
    : catalog_manager_(DCHECK_NOTNULL(catalog_manager)), ts_manager_(DCHECK_NOTNULL(ts_manager)) {}

Status MasterClusterHandler::GetClusterConfig(GetMasterClusterConfigResponsePB* resp) {
  *resp->mutable_cluster_config() = VERIFY_RESULT(catalog_manager_->GetClusterConfig());
  return Status::OK();
}

Status MasterClusterHandler::SetClusterConfig(
    const ChangeMasterClusterConfigRequestPB* req, ChangeMasterClusterConfigResponsePB* resp,
    rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  SysClusterConfigEntryPB config(req->cluster_config());

  if (config.has_server_blacklist()) {
    config.mutable_server_blacklist()->set_initial_replica_load(
        narrow_cast<int32_t>(catalog_manager_->GetNumRelevantReplicas(
            config.server_blacklist(), false /* leaders_only */)));
    LOG(INFO) << Format(
        "Set blacklist of total tservers: $0, with initial load: $1",
        config.server_blacklist().hosts().size(), config.server_blacklist().initial_replica_load());
  }
  if (config.has_leader_blacklist()) {
    config.mutable_leader_blacklist()->set_initial_leader_load(
        narrow_cast<int32_t>(catalog_manager_->GetNumRelevantReplicas(
            config.leader_blacklist(), true /* leaders_only */)));
    LOG(INFO) << Format(
        "Set leader blacklist of total tservers: $0, with initial load: $1",
        config.leader_blacklist().hosts().size(), config.leader_blacklist().initial_leader_load());
  }

  auto cluster_config = catalog_manager_->ClusterConfig();
  auto l = cluster_config->LockForWrite();
  // We should only set the config, if the caller provided us with a valid update to the
  // existing config.
  if (l->pb.version() != config.version()) {
    Status s = STATUS_FORMAT(
        IllegalState,
        "Config version does not match, got $0, but most recent one is $1. Should call Get again",
        config.version(), l->pb.version());
    return SetupError(resp->mutable_error(), MasterErrorPB::CONFIG_VERSION_MISMATCH, s);
  }

  if (config.cluster_uuid() != l->pb.cluster_uuid()) {
    Status s = STATUS(InvalidArgument, "Config cluster UUID cannot be updated");
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_CLUSTER_CONFIG, s);
  }

  if (config.universe_uuid() != l->pb.universe_uuid()) {
    Status s = STATUS(InvalidArgument, "Config Universe UUID cannot be updated");
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_CLUSTER_CONFIG, s);
  }

  // TODO(bogdan): should this live here?
  const ReplicationInfoPB& replication_info = config.replication_info();
  for (auto& read_replica : replication_info.read_replicas()) {
    Status s = CatalogManagerUtil::IsPlacementInfoValid(read_replica);
    if (!s.ok()) {
      return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_CLUSTER_CONFIG, s);
    }
    if (!read_replica.has_placement_uuid()) {
      s = STATUS(IllegalState, "All read-only clusters must have a placement uuid specified");
      return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_CLUSTER_CONFIG, s);
    }
  }

  // Validate placement information according to rules defined.
  if (replication_info.has_live_replicas()) {
    Status s = CatalogManagerUtil::IsPlacementInfoValid(replication_info.live_replicas());
    if (!s.ok()) {
      return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_CLUSTER_CONFIG, s);
    }
  }

  auto old_leader_blacklist = ToBlacklistSet(
      GetBlacklist(l->pb, /*blacklist_leader=*/true));

  l.mutable_data()->pb.CopyFrom(config);
  // Bump the config version, to indicate an update.
  l.mutable_data()->pb.set_version(config.version() + 1);

  LOG(INFO) << Format(
      "Updating cluster config to version $0, new config: $1", config.version() + 1,
      config.ShortDebugString());

  RETURN_NOT_OK(catalog_manager_->sys_catalog()->Upsert(epoch.leader_term, cluster_config.get()));

  l.Commit();

  auto new_leader_blacklist = ToBlacklistSet(
      GetBlacklist(config, /*blacklist_leader=*/true));
  if (new_leader_blacklist.size() > old_leader_blacklist.size()) {
    ts_manager_->MarkTServersForLeaderBlacklistNotification();
  }

  return Status::OK();
}

Status MasterClusterHandler::GetLoadMoveCompletionPercent(GetLoadMovePercentResponsePB* resp) {
  return GetLoadMoveCompletionPercent(resp, false);
}

Status MasterClusterHandler::GetLeaderBlacklistCompletionPercent(
    GetLoadMovePercentResponsePB* resp) {
  return GetLoadMoveCompletionPercent(resp, true);
}

Status MasterClusterHandler::AreLeadersOnPreferredOnly(
    const AreLeadersOnPreferredOnlyRequestPB* req, AreLeadersOnPreferredOnlyResponsePB* resp) {
  // If we have cluster replication info, then only fetch live tservers (ignore read replicas).
  TSDescriptorVector ts_descs;
  std::string live_replicas_placement_uuid = "";
  {
    auto l = catalog_manager_->ClusterConfig()->LockForRead();
    const ReplicationInfoPB& cluster_replication_info = l->pb.replication_info();
    if (cluster_replication_info.has_live_replicas()) {
      live_replicas_placement_uuid = cluster_replication_info.live_replicas().placement_uuid();
    }
    BlacklistSet blacklist = ToBlacklistSet(GetBlacklist(l->pb, false));
    if (live_replicas_placement_uuid.empty()) {
      ts_manager_->GetAllLiveDescriptors(&ts_descs, blacklist);
    } else {
      ts_manager_->GetAllLiveDescriptorsInCluster(
          &ts_descs, live_replicas_placement_uuid, blacklist);
    }
  }

  std::vector<TableInfoPtr> tables;
  tables = catalog_manager_->GetTables(GetTablesMode::kRunning);

  auto l = catalog_manager_->ClusterConfig()->LockForRead();
  Status s = CatalogManagerUtil::AreLeadersOnPreferredOnly(
      ts_descs, l->pb.replication_info(), catalog_manager_->GetTablespaceManager(), tables);
  if (!s.ok()) {
    return SetupError(
        resp->mutable_error(), MasterErrorPB::CAN_RETRY_ARE_LEADERS_ON_PREFERRED_ONLY_CHECK, s);
  }

  return Status::OK();
}

Status MasterClusterHandler::SetPreferredZones(
    const SetPreferredZonesRequestPB* req, SetPreferredZonesResponsePB* resp, rpc::RpcContext* rpc,
    const LeaderEpoch& epoch) {
  auto cluster_config = catalog_manager_->ClusterConfig();
  auto l = cluster_config->LockForWrite();
  auto replication_info = l.mutable_data()->pb.mutable_replication_info();

  RETURN_NOT_OK(CatalogManagerUtil::SetPreferredZones(req, replication_info));

  l.mutable_data()->pb.set_version(l.mutable_data()->pb.version() + 1);

  LOG(INFO) << "Updating cluster config to " << l.mutable_data()->pb.version();

  Status s = catalog_manager_->sys_catalog()->Upsert(epoch.leader_term, cluster_config.get());
  if (!s.ok()) {
    return SetupError(resp->mutable_error(), MasterErrorPB::INVALID_CLUSTER_CONFIG, s);
  }

  l.Commit();

  return Status::OK();
}

Status MasterClusterHandler::RemoveTabletServer(
    const RemoveTabletServerRequestPB* req, RemoveTabletServerResponsePB* resp,
    rpc::RpcContext* rpc, const LeaderEpoch& epoch) {
  auto blacklist = VERIFY_RESULT(catalog_manager_->BlacklistSetFromPB());
  auto tables = catalog_manager_->GetTables(GetTablesMode::kAll, PrimaryTablesOnly::kTrue);
  RETURN_NOT_OK(
      ts_manager_->RemoveTabletServer(req->permanent_uuid(), blacklist, tables, epoch));

  if (FLAGS_ysql_yb_enable_listen_notify) {
    WARN_NOT_OK(
        catalog_manager_->DeleteNotificationsReplicationSlot(req->permanent_uuid()),
        Format(
            "Failed to delete notifications replication slot for removed tserver $0",
            req->permanent_uuid()));
  }

  return Status::OK();
}

Status MasterClusterHandler::GetLoadMoveCompletionPercent(
    GetLoadMovePercentResponsePB* resp, bool blacklist_leader) {
  // Check before scanning: reports may finish concurrently and populate previously empty maps.
  const bool waiting_for_reports = FLAGS_wait_for_full_tablet_reports_on_blacklist_completion &&
      !catalog_manager_->AreTabletReportsComplete();
  // Fine to pass in empty defaults if server_blacklist or leader_blacklist is not filled.
  auto state = GetBlacklist(catalog_manager_->ClusterConfig()->LockForRead()->pb, blacklist_leader);
  int64_t blacklist_replicas = catalog_manager_->GetNumRelevantReplicas(state, blacklist_leader);
  int64_t initial_load =
      (blacklist_leader) ? state.initial_leader_load() : state.initial_replica_load();
  // If we are starting up and don't find any load on the tservers, return progress as 0.
  // We expect that by blacklist_progress_initial_delay_secs time, this should go away and if the
  // load is reported as 0 on the blacklisted tservers after this time then it means that
  // the transfer is successfully complete. Optionally wait for full reports as well: a slow
  // catalog load can consume the grace period before any tserver can report.
  if (blacklist_replicas == 0 &&
      (waiting_for_reports || catalog_manager_->TimeSinceElectedLeader() <=
          MonoDelta::FromSeconds(FLAGS_blacklist_progress_initial_delay_secs))) {
    LOG(INFO) << "Reporting blacklist progress as 0% with no remaining load observed: "
              << (waiting_for_reports ? "waiting for full tablet reports after master failover."
                                      : "within the post-failover grace period.");
    resp->set_percent(0);
    resp->set_total(initial_load);
    resp->set_remaining(initial_load);
    return Status::OK();
  }

  // On change of master leader, initial_load_ information may be lost temporarily. Reset to
  // current value to avoid reporting progress percent as 100. Note that doing so will report
  // progress percent as 0 instead.
  // TODO(Sanket): This might be no longer relevant after we persist and load the initial load
  // on failover. Need to investigate.
  if (initial_load < blacklist_replicas) {
    LOG(INFO) << Format(
        "Initial load: $0, current load: $1."
        " Initial load is less than the current load. Probably a master leader change."
        " Reporting progress as 0",
        state.initial_replica_load(), blacklist_replicas);
    initial_load = blacklist_replicas;
  }

  LOG(INFO) << "Blacklisted count " << blacklist_replicas << " across " << state.hosts_size()
            << " servers, with initial load " << initial_load;

  // Case when a blacklisted servers did not have any starting load. Zero load is still a drain
  // the hint has to announce, e.g. a tserver that died and lost its replicas before it was
  // blacklisted, so fall through to the waits below rather than returning here.
  if (initial_load == 0) {
    resp->set_percent(100);
  } else {
    resp->set_percent(100 - (static_cast<double>(blacklist_replicas) * 100 / initial_load));
    resp->set_remaining(blacklist_replicas);
    resp->set_total(initial_load);
  }

  // The waits for the server blacklist only make sense while the master is sending the hint they
  // confirm the delivery of.
  const bool delay_until_heartbeat = blacklist_leader
      ? FLAGS_delay_leader_blacklist_completion_percent_until_tservers_heartbeat
      : FLAGS_delay_blacklist_completion_percent_until_tservers_heartbeat &&
            FLAGS_send_blacklisted_tservers_on_heartbeat;
  if (blacklist_replicas == 0 && delay_until_heartbeat) {
    // Best effort wait to ensure all tservers have updated their meta-cache: marked the leader
    // blacklisted tservers with no leaders as followers, or the blacklisted tservers with no
    // tablets as failed. A heartbeat only proves delivery of the hint if the response was built
    // after the hint became true, so for the server blacklist first wait for the background task
    // to have derived the drained set from the same replica maps this function just scanned.
    auto start_time = MonoTime::Now();
    if (!blacklist_leader) {
      const auto blacklist_set = ToBlacklistSet(state);
      WARN_NOT_OK(
          WaitFor([&]() {
            const auto drained_vector = catalog_manager_->GetDrainedBlacklistedTServers();
            const std::unordered_set<TabletServerId> drained(
                drained_vector.begin(), drained_vector.end());
            for (const auto& desc : ts_manager_->GetAllDescriptors()) {
              if (desc->IsBlacklisted(blacklist_set) && !drained.contains(desc->permanent_uuid())) {
                return false;
              }
            }
            return true;
          }, 10s, "Wait for the drained tserver set to include all blacklisted tservers"),
          "Timed out waiting for the master to derive the drained blacklisted tserver set.");
      start_time = MonoTime::Now();
    }
    WARN_NOT_OK(
        WaitFor([&]() {
          TSDescriptorVector descs;
          ts_manager_->GetAllLiveDescriptors(&descs);
          return std::all_of(descs.begin(), descs.end(), [&](const auto& desc) {
            return desc->LastHeartbeatTime() > start_time;
          });
        }, 10s, "Wait for live tservers to heartbeat before reporting blacklist completion"),
        "Timed out waiting for master to propagate blacklisted tserver info on heartbeats.");
  }
  return Status::OK();
}

}  // namespace yb::master
