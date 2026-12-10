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

#include "yb/tserver/local_catalog_copy.h"

#include <algorithm>

#include "yb/common/constants.h"


#include "yb/master/master_admin.pb.h"
#include "yb/master/master_admin.proxy.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/server/server_base.pb.h"
#include "yb/server/server_base.proxy.h"

#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/master_leader_poller.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"

#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/metrics.h"
#include "yb/util/random_util.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/thread.h"

DEFINE_RUNTIME_uint32(local_catalog_bootstrap_retry_max_backoff_ms, 30000,
    "Upper bound of the jittered backoff between attempts to bootstrap the tserver's copy of the "
    "system catalog.");

DEFINE_RUNTIME_uint32(local_catalog_master_rpc_timeout_ms, 30000,
    "Timeout of the requests the tserver's copy of the system catalog sends to master while it "
    "bootstraps.");

DEFINE_test_flag(bool, local_catalog_skip_copy, false,
    "Do not create the tserver's copy of the system catalog even when enable_local_tserver_catalog "
    "is set.");

DEFINE_test_flag(bool, local_catalog_pause_before_download, false,
    "Pause the local catalog copy after it found the master leader, before it downloads from it.");

DEFINE_test_flag(bool, local_catalog_pause_before_leader, false,
    "Pause the local catalog copy after its tablet is opened, before it starts its election. The "
    "copy can still elect itself during the pause.");

METRIC_DEFINE_gauge_int64(server, local_catalog_copy_state,
    "Local catalog copy state", yb::MetricUnit::kUnits,
    "State of the tserver's copy of the system catalog: 0 absent, 1 bootstrapping, 2 open, "
    "3 stopped.");
METRIC_DEFINE_counter(server, local_catalog_bootstraps,
    "Local catalog bootstraps", yb::MetricUnit::kOperations,
    "Number of copies of the master's system catalog tablet the tserver downloaded and opened.");
METRIC_DEFINE_counter(server, local_catalog_bootstrap_attempts,
    "Local catalog bootstrap attempts", yb::MetricUnit::kOperations,
    "Number of downloads of the master's system catalog tablet the tserver started.");

using namespace std::literals;

namespace yb::tserver {

namespace {

constexpr auto kInitialBackoff = 500ms;
constexpr auto kInitDbPollInterval = 1s;

MonoDelta MasterRpcTimeout() {
  return MonoDelta::FromMilliseconds(FLAGS_local_catalog_master_rpc_timeout_ms);
}

}  // namespace

struct LocalCatalogCopy::Metrics {
  explicit Metrics(const scoped_refptr<MetricEntity>& entity)
      : state(METRIC_local_catalog_copy_state.Instantiate(entity, 0)),
        bootstraps(METRIC_local_catalog_bootstraps.Instantiate(entity)),
        bootstrap_attempts(METRIC_local_catalog_bootstrap_attempts.Instantiate(entity)) {}

  scoped_refptr<AtomicGauge<int64_t>> state;
  scoped_refptr<Counter> bootstraps;
  scoped_refptr<Counter> bootstrap_attempts;
};

LocalCatalogCopy::LocalCatalogCopy(TabletServer* server, TSTabletManager* tablet_manager)
    : server_(server), tablet_manager_(tablet_manager),
      metrics_(std::make_unique<Metrics>(server->metric_entity())) {}

LocalCatalogCopy::~LocalCatalogCopy() {
  CompleteShutdown();
}

Status LocalCatalogCopy::Start() {
  finder_ = std::make_unique<MasterLeaderFinder>(
      server_->messenger(), server_->proxy_cache(), server_->options().GetMasterAddresses());
  return Thread::Create(
      "local_catalog", "copy", &LocalCatalogCopy::ThreadMain, this, &thread_);
}

void LocalCatalogCopy::StartShutdown() {
  tablet::TabletPeerPtr peer;
  {
    std::lock_guard lock(mutex_);
    if (state_ != LocalCatalogCopyState::kStopped) {
      state_ = LocalCatalogCopyState::kStopped;
      metrics_->state->set_value(static_cast<int64_t>(state_));
    }
    stop_.store(true, std::memory_order_release);
    peer = std::move(peer_);
    peer_ = nullptr;
  }
  stop_cv_.notify_all();
  if (finder_) {
    finder_->Shutdown();
  }
  if (peer) {
    if (peer->StartShutdown(tablet::DisableFlushOnShutdown::kFalse, tablet::AbortOps::kTrue)) {
      std::lock_guard lock(mutex_);
      shutting_down_peer_ = std::move(peer);
    }
  }
}

void LocalCatalogCopy::CompleteShutdown() {
  StartShutdown();
  if (thread_) {
    thread_->Join();
    thread_ = nullptr;
  }
  tablet::TabletPeerPtr started;
  tablet::TabletPeerPtr opened_later;
  {
    std::lock_guard lock(mutex_);
    started = std::move(shutting_down_peer_);
    shutting_down_peer_ = nullptr;
    opened_later = std::move(peer_);
    peer_ = nullptr;
  }
  if (started) {
    started->CompleteShutdown();
  }
  if (opened_later) {
    if (opened_later->StartShutdown(
            tablet::DisableFlushOnShutdown::kFalse, tablet::AbortOps::kTrue)) {
      opened_later->CompleteShutdown();
    }
  }
}

Status LocalCatalogCopy::HandlePush(
    const PushCatalogChangesRequestPB& req, PushCatalogChangesResponsePB* resp) {
  std::lock_guard lock(mutex_);
  switch (state_) {
    case LocalCatalogCopyState::kAbsent: [[fallthrough]];
    case LocalCatalogCopyState::kBootstrapping:
      resp->set_code(PushCatalogChangesResponsePB::BOOTSTRAPPING);
      OpId(0, 0).ToPB(resp->mutable_applied_op_id());
      return Status::OK();
    case LocalCatalogCopyState::kOpen:
      resp->set_code(PushCatalogChangesResponsePB::NO_COPY);
      return Status::OK();
    case LocalCatalogCopyState::kStopped:
      return STATUS(ServiceUnavailable, "The local catalog copy is shutting down");
  }
  FATAL_INVALID_ENUM_VALUE(LocalCatalogCopyState, state_);
}

LocalCatalogCopyState LocalCatalogCopy::state() const {
  std::lock_guard lock(mutex_);
  return state_;
}

OpId LocalCatalogCopy::applied_op_id() const {
  std::lock_guard lock(mutex_);
  return applied_op_id_;
}

tablet::TabletPeerPtr LocalCatalogCopy::TEST_tablet_peer() const {
  std::lock_guard lock(mutex_);
  return peer_;
}

std::string LocalCatalogCopy::LogPrefix() const {
  return Format(
      "T $0 P $1 [local catalog copy]: ", kLocalCatalogTabletId, server_->permanent_uuid());
}

void LocalCatalogCopy::SetState(LocalCatalogCopyState state) {
  std::lock_guard lock(mutex_);
  if (state_ == LocalCatalogCopyState::kStopped) {
    return;
  }
  state_ = state;
  metrics_->state->set_value(static_cast<int64_t>(state));
}

bool LocalCatalogCopy::WaitUnlessStopped(MonoDelta delay) {
  std::unique_lock lock(mutex_);
  stop_cv_.wait_for(lock, delay.ToSteadyDuration(), [this] { return Stopping(); });
  return !Stopping();
}

void LocalCatalogCopy::PauseWhile(const bool& flag, const char* name) {
  if (!flag) {
    return;
  }
  LOG_WITH_PREFIX(INFO) << "Pausing at " << name;
  while (flag && WaitUnlessStopped(100ms)) {
  }
  LOG_WITH_PREFIX(INFO) << "Resuming from " << name;
}

void LocalCatalogCopy::ThreadMain() {
  auto backoff = MonoDelta(kInitialBackoff);
  const auto max_backoff = [] {
    return MonoDelta::FromMilliseconds(FLAGS_local_catalog_bootstrap_retry_max_backoff_ms);
  };
  while (!Stopping()) {
    auto status = BootstrapAndOpen();
    if (status.ok()) {
      LOG_WITH_PREFIX(INFO) << "Local catalog copy is open at " << applied_op_id();
      break;
    }
    if (Stopping()) {
      break;
    }
    LOG_WITH_PREFIX(WARNING) << "Local catalog copy bootstrap failed: " << status;
    backoff = std::min(backoff, max_backoff());
    const auto delay = MonoDelta::FromMilliseconds(RandomUniformInt<int64_t>(
        backoff.ToMilliseconds() / 2, std::max<int64_t>(backoff.ToMilliseconds(), 1)));
    if (!WaitUnlessStopped(delay)) {
      break;
    }
    backoff = std::min(backoff * 2, max_backoff());
  }
  LOG_WITH_PREFIX(INFO) << "Local catalog copy thread done";
}

Status LocalCatalogCopy::BootstrapAndOpen() {
  tablet::TabletPeerPtr peer;
  auto status = DoBootstrapAndOpen(&peer);
  if (status.ok() || !peer) {
    return status;
  }
  {
    std::lock_guard lock(mutex_);
    // Once StartShutdown has taken the peer, the shutdown owns it.
    if (peer_ != peer) {
      return status;
    }
    peer_ = nullptr;
    applied_op_id_ = OpId();
  }
  WARN_NOT_OK(
      tablet_manager_->DeleteLocalCatalogTablet(kLocalCatalogTabletId, peer),
      LogPrefix() + "Unable to delete the local catalog copy");
  return status;
}

Status LocalCatalogCopy::DoBootstrapAndOpen(tablet::TabletPeerPtr* peer) {
  SetState(LocalCatalogCopyState::kBootstrapping);
  RETURN_NOT_OK(WaitForInitDbDone());
  // The copy is taken from the master leader, whose log master pushes from.
  const auto leader = VERIFY_RESULT(FindMasterLeader(MasterRpcTimeout()));
  const auto leader_uuid = VERIFY_RESULT(GetPeerUuid(leader));
  PauseWhile(FLAGS_TEST_local_catalog_pause_before_download, "before download");
  if (Stopping()) {
    return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
  }

  LOG_WITH_PREFIX(INFO) << "Copying the system catalog tablet from master " << leader_uuid
                        << " at " << leader;
  metrics_->bootstrap_attempts->Increment();
  OpId applied_op_id;
  *peer = VERIFY_RESULT(tablet_manager_->OpenOrCreateLocalCatalogTablet(
      kLocalCatalogTabletId, master::kSysCatalogTabletId, leader_uuid, leader,
      /* force_reseed= */ true, &applied_op_id));
  {
    std::lock_guard lock(mutex_);
    peer_ = *peer;
  }

  // TODO: A DDL transaction open on the source at download time leaves native intents in the copy
  // whose APPLY arrives only as a pushed external record. Not handled yet.
  {
    std::lock_guard lock(mutex_);
    applied_op_id_ = applied_op_id;
  }
  LOG_WITH_PREFIX(INFO) << "Opened the local catalog copy at " << applied_op_id;

  PauseWhile(FLAGS_TEST_local_catalog_pause_before_leader, "before leader");
  if (Stopping()) {
    return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
  }
  RETURN_NOT_OK(tablet_manager_->MakeLocalCatalogTabletLeader(*peer));
  SetState(LocalCatalogCopyState::kOpen);
  metrics_->bootstraps->Increment();
  return Status::OK();
}

Status LocalCatalogCopy::WaitForInitDbDone() {
  // The copy of a system catalog that initdb is still writing would miss the rest of initdb and
  // the initial snapshot restore, which replaces the tablet's files.
  for (;;) {
    const auto timeout = MasterRpcTimeout();
    const auto leader = VERIFY_RESULT(FindMasterLeader(timeout));
    master::MasterAdminProxy proxy(&finder_->get_proxy_cache(), leader);
    master::IsInitDbDoneRequestPB req;
    master::IsInitDbDoneResponsePB resp;
    rpc::RpcController controller;
    controller.set_timeout(timeout);
    RETURN_NOT_OK(proxy.IsInitDbDone(req, &resp, &controller));
    SCHECK(
        !resp.has_error(), IllegalState,
        Format("IsInitDbDone failed: $0", resp.error().ShortDebugString()));
    if (resp.done()) {
      SCHECK(
          !resp.has_initdb_error() || resp.initdb_error().empty(), IllegalState,
          Format("initdb failed: $0", resp.initdb_error()));
      return Status::OK();
    }
    VLOG_WITH_PREFIX(1) << "initdb is not done";
    if (!WaitUnlessStopped(kInitDbPollInterval)) {
      return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
    }
  }
}

Result<HostPort> LocalCatalogCopy::FindMasterLeader(MonoDelta timeout) {
  // The tserver's master addresses change when masters are added or replaced.
  finder_->set_master_addresses(server_->options().GetMasterAddresses());
  return finder_->UpdateMasterLeaderHostPort(timeout);
}

Result<std::string> LocalCatalogCopy::GetPeerUuid(const HostPort& host_port) {
  server::GenericServiceProxy proxy(&finder_->get_proxy_cache(), host_port);
  server::GetStatusRequestPB req;
  server::GetStatusResponsePB resp;
  rpc::RpcController controller;
  controller.set_timeout(MasterRpcTimeout());
  RETURN_NOT_OK(proxy.GetStatus(req, &resp, &controller));
  return resp.status().node_instance().permanent_uuid();
}

}  // namespace yb::tserver
