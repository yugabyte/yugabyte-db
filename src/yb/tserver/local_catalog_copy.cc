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
#include <limits>
#include <unordered_set>

#include "yb/client/client.h"

#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus_meta.h"
#include "yb/consensus/log.h"
#include "yb/consensus/log.pb.h"
#include "yb/consensus/opid_util.h"
#include "yb/consensus/retryable_requests.h"
#include "yb/consensus/state_change_context.h"

#include "yb/docdb/consensus_frontier.h"
#include "yb/docdb/docdb_rocksdb_util.h"
#include "yb/docdb/docdb_util.h"

#include "yb/encryption/encrypted_file_factory.h"
#include "yb/encryption/header_manager.h"
#include "yb/encryption/header_manager_impl.h"

#include "yb/gutil/bind.h"

#include "yb/master/master_admin.pb.h"
#include "yb/master/master_admin.proxy.h"
#include "yb/master/master_cluster.pb.h"
#include "yb/master/master_cluster.proxy.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/rocksdb/db.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/rpc_header.pb.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_bootstrap_if.h"
#include "yb/tablet/tablet_bootstrap_state_manager.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_options.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/tablet_snapshots.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tserver/remote_bootstrap.proxy.h"
#include "yb/tserver/remote_bootstrap_client.h"
#include "yb/tserver/tablet_memory_manager.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"

#include "yb/util/env.h"
#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/metrics.h"
#include "yb/util/path_util.h"
#include "yb/util/pb_util.h"
#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/thread.h"

DEFINE_RUNTIME_uint32(local_catalog_bootstrap_retry_max_backoff_ms, 30000,
    "Upper bound of the jittered backoff between attempts to bootstrap the tserver's copy of the "
    "system catalog.");

DEFINE_RUNTIME_uint32(local_catalog_begin_session_timeout_ms, 30000,
    "Timeout of the request that begins a local catalog copy session on a master.");

DEFINE_RUNTIME_uint32(local_catalog_bootstrap_old_master_backoff_ms, 600000,
    "How long the local catalog copy avoids a master that answered a copy session without the "
    "copy fields, as a master without copy session support does.");

DEFINE_RUNTIME_uint32(local_catalog_open_txn_wait_ms, 300000,
    "How long after a download the local catalog copy keeps asking its source about transactions "
    "that were open at the checkpoint, before it bootstraps again. Keep it below the masters' "
    "log_min_seconds_to_retain, so the master's log still holds the ops the copy needs once the "
    "wait ends.");

DEFINE_RUNTIME_uint32(local_catalog_fetch_idle_timeout_ms, 180000,
    "Upper bound of the timeout of each data fetch of a local catalog copy session.");

DEFINE_test_flag(bool, local_catalog_skip_copy, false,
    "Do not create the tserver's copy of the system catalog even when enable_local_tserver_catalog "
    "is set.");

DEFINE_test_flag(bool, local_catalog_pause_wipe, false,
    "Pause the local catalog copy's wipe after the done file is deleted.");

DEFINE_test_flag(bool, local_catalog_bootstrap_source_leader, false,
    "Bootstrap the local catalog copy from the master leader only.");

DEFINE_test_flag(bool, local_catalog_pause_source_selection, false,
    "Sleep 3 seconds before the local catalog copy lists the masters, ignoring shutdown.");

DEFINE_test_flag(bool, local_catalog_pause_after_fixup, false,
    "Pause the local catalog copy after its done file is written, before the copy opens.");

DEFINE_test_flag(bool, local_catalog_pause_reask, false,
    "Pause the local catalog copy before each request for the state of the transactions that were "
    "open at the checkpoint.");

DEFINE_test_flag(bool, local_catalog_pause_during_fetch, false,
    "Pause the local catalog copy before it fetches the checkpoint's files.");

DEFINE_test_flag(bool, local_catalog_fail_peer_start, false,
    "Fail the local catalog copy's open after its tablet peer is initialized, instead of starting "
    "the peer.");

DECLARE_int32(retryable_request_timeout_secs);

METRIC_DEFINE_gauge_int64(server, local_catalog_copy_state,
    "Local catalog copy state", yb::MetricUnit::kUnits,
    "State of the tserver's copy of the system catalog: 0 absent, 1 bootstrapping, 2 opening, "
    "3 open, 4 stopped.");
METRIC_DEFINE_counter(server, local_catalog_bootstraps,
    "Local catalog bootstraps", yb::MetricUnit::kOperations,
    "Number of downloads of the system catalog that the tserver's copy completed and fixed up.");
METRIC_DEFINE_counter(server, local_catalog_bootstrap_attempts,
    "Local catalog bootstrap attempts", yb::MetricUnit::kOperations,
    "Number of copy sessions the tserver's copy of the system catalog began on a master.");
METRIC_DEFINE_counter(server, local_catalog_open_txn_rebootstraps,
    "Local catalog open transaction rebootstraps", yb::MetricUnit::kOperations,
    "Number of times the tserver's copy of the system catalog bootstrapped again because of a "
    "transaction open at the checkpoint.");
METRIC_DEFINE_counter(server, local_catalog_frontier_above_settle,
    "Local catalog frontier above settle op id", yb::MetricUnit::kOperations,
    "Number of downloads rejected because a flushed frontier was above the source's committed op "
    "id.");
METRIC_DEFINE_counter(server, local_catalog_bootstrap_retries_native_txns,
    "Local catalog bootstrap retries for native transactions", yb::MetricUnit::kOperations,
    "Number of downloads rejected because the copy loaded a transaction with a pending apply.");
METRIC_DEFINE_counter(server, local_catalog_open_txn_reasks,
    "Local catalog open transaction requests", yb::MetricUnit::kRequests,
    "Number of requests to the source for the state of transactions open at the checkpoint.");
METRIC_DEFINE_counter(server, local_catalog_open_txn_wait_expired,
    "Local catalog open transaction waits expired", yb::MetricUnit::kOperations,
    "Number of times local_catalog_open_txn_wait_ms passed with a transaction still open on the "
    "source.");

using namespace std::literals;

namespace yb::tserver {

const char* const kLocalCatalogTabletId = "00000000000000000000000000000001";

namespace {

const char* const kServerType = "tserver_local_catalog";
const char* const kDoneFileName = "local_catalog_bootstrap_done";
const char* const kSettleFileName = "local_catalog_settle";

constexpr auto kInitialBackoff = 500ms;
constexpr auto kListMastersTimeout = 5s;
constexpr auto kInitDbDoneTimeout = 5s;
constexpr auto kReaskTimeout = 5s;
constexpr auto kEndSessionsTimeout = 2s;
constexpr auto kReaskInitialBackoff = 200ms;
constexpr auto kReaskMaxBackoff = 5s;
constexpr auto kClientWaitStep = 100ms;
constexpr auto kProgressLogInterval = 60s;

void IgnoreStateChange(std::shared_ptr<consensus::StateChangeContext> context) {}

std::string TabletDataDir(const std::string& data_root) {
  return JoinPathSegments(
      data_root, FsManager::kRocksDBDirName, Format("table-$0", master::kSysCatalogTableId),
      Format("tablet-$0", kLocalCatalogTabletId));
}

Result<std::optional<docdb::ConsensusFrontier>> ReadFlushedFrontier(
    const std::string& db_dir, docdb::StorageDbType db_type, tablet::TabletOptions tablet_options,
    rocksdb::Env* rocksdb_env, const std::string& log_prefix) {
  tablet_options.rocksdb_env = rocksdb_env;
  rocksdb::Options options;
  docdb::InitRocksDBOptions(
      &options, log_prefix, kLocalCatalogTabletId, /* statistics= */ nullptr, tablet_options,
      db_type);
  rocksdb::DB* db_raw = nullptr;
  auto status = rocksdb::DB::OpenForReadOnly(options, db_dir, &db_raw);
  std::unique_ptr<rocksdb::DB> db(db_raw);
  RETURN_NOT_OK_PREPEND(status, Format("Unable to open $0 read-only", db_dir));
  auto frontier = db->GetFlushedFrontier();
  if (!frontier) {
    return std::nullopt;
  }
  return down_cast<const docdb::ConsensusFrontier&>(*frontier);
}

bool SameInstance(const NodeInstancePB& lhs, const NodeInstancePB& rhs) {
  return lhs.permanent_uuid() == rhs.permanent_uuid() &&
         lhs.instance_seqno() == rhs.instance_seqno();
}

std::vector<TransactionId> DecodeTransactionIds(
    const google::protobuf::RepeatedPtrField<std::string>& ids) {
  std::vector<TransactionId> result;
  result.reserve(ids.size());
  for (const auto& id : ids) {
    auto decoded = FullyDecodeTransactionId(id);
    if (decoded.ok()) {
      result.push_back(*decoded);
    } else {
      LOG(DFATAL) << "Invalid transaction id from source: " << decoded.status();
    }
  }
  return result;
}

}  // namespace

void FixUpLocalCatalogSuperBlock(
    const OpId& marker_op_id, tablet::RaftGroupReplicaSuperBlockPB* superblock) {
  marker_op_id.ToPB(superblock->mutable_last_flushed_change_metadata_op_id());
  superblock->clear_restoration_hybrid_time();
  superblock->clear_active_restorations();
  auto* kv_store = superblock->mutable_kv_store();
  kv_store->clear_snapshot_schedules();
  for (auto& table : *kv_store->mutable_tables()) {
    table.set_wal_retention_secs(0);
    table.clear_cdcsdk_schema_version_boundaries();
  }
  superblock->clear_cdc_min_replicated_index();
  superblock->clear_cdc_sdk_min_checkpoint_op_id();
  superblock->clear_cdc_sdk_safe_time();
  superblock->clear_is_under_cdc_sdk_replication();
  superblock->clear_is_under_xcluster_replication();
  superblock->clear_hosted_stateful_services();
}

consensus::RaftConfigPB LocalCatalogRaftConfig(const std::string& permanent_uuid) {
  consensus::RaftConfigPB config;
  config.set_committed_op_index(consensus::kInvalidOpIdIndex);
  auto* peer = config.add_peers();
  peer->set_permanent_uuid(permanent_uuid);
  peer->set_member_type(consensus::PeerMemberType::VOTER);
  return config;
}

struct LocalCatalogCopy::Metrics {
  explicit Metrics(const scoped_refptr<MetricEntity>& entity)
      : state(METRIC_local_catalog_copy_state.Instantiate(entity, 0)),
        bootstraps(METRIC_local_catalog_bootstraps.Instantiate(entity)),
        bootstrap_attempts(METRIC_local_catalog_bootstrap_attempts.Instantiate(entity)),
        open_txn_rebootstraps(METRIC_local_catalog_open_txn_rebootstraps.Instantiate(entity)),
        frontier_above_settle(METRIC_local_catalog_frontier_above_settle.Instantiate(entity)),
        bootstrap_retries_native_txns(
            METRIC_local_catalog_bootstrap_retries_native_txns.Instantiate(entity)),
        open_txn_reasks(METRIC_local_catalog_open_txn_reasks.Instantiate(entity)),
        open_txn_wait_expired(METRIC_local_catalog_open_txn_wait_expired.Instantiate(entity)) {}

  scoped_refptr<AtomicGauge<int64_t>> state;
  scoped_refptr<Counter> bootstraps;
  scoped_refptr<Counter> bootstrap_attempts;
  scoped_refptr<Counter> open_txn_rebootstraps;
  scoped_refptr<Counter> frontier_above_settle;
  scoped_refptr<Counter> bootstrap_retries_native_txns;
  scoped_refptr<Counter> open_txn_reasks;
  scoped_refptr<Counter> open_txn_wait_expired;
};

LocalCatalogCopy::LocalCatalogCopy(
    TabletServer* server, TSTabletManager* tablet_manager,
    encryption::UniverseKeyManager* universe_key_manager)
    : server_(server), tablet_manager_(tablet_manager),
      universe_key_manager_(universe_key_manager),
      metrics_(std::make_unique<Metrics>(server->metric_entity())) {}

LocalCatalogCopy::~LocalCatalogCopy() {
  CompleteShutdown();
}

Status LocalCatalogCopy::Init() {
  const auto& server_opts = server_->options().fs_opts;
  SCHECK(!server_opts.data_paths.empty(), IllegalState, "No data paths");
  SCHECK(!server_opts.wal_paths.empty(), IllegalState, "No WAL paths");
  FsManagerOpts opts;
  opts.metric_registry = server_->metric_registry();
  opts.parent_mem_tracker = server_->mem_tracker();
  opts.data_paths = {server_opts.data_paths[0]};
  opts.wal_paths = {server_opts.wal_paths[0]};
  opts.server_type = kServerType;
  fs_manager_ = std::make_unique<FsManager>(server_->GetEnv(), opts);
  if (universe_key_manager_) {
    fs_manager_->SetEncryptedEnv(
        encryption::NewEncryptedEnv(encryption::DefaultHeaderManager(universe_key_manager_)));
  }

  auto status = fs_manager_->CheckAndOpenFileSystemRoots();
  if (status.IsNotFound() || (!status.ok() && fs_manager_->HasAnyLockFiles())) {
    LOG_WITH_PREFIX(INFO) << "Creating the local catalog copy's FS layout: " << status;
    RETURN_NOT_OK_PREPEND(
        fs_manager_->CreateInitialFileSystemLayout(/* delete_fs_if_lock_found= */ true),
        "Could not create the local catalog copy's FS layout");
    status = fs_manager_->CheckAndOpenFileSystemRoots();
  }
  RETURN_NOT_OK_PREPEND(status, "Failed to load the local catalog copy's FS layout");
  fs_manager_->SetTabletPathByDataPath(kLocalCatalogTabletId, fs_manager_->GetDataRootDirs()[0]);
  log_prefix_uuid_ = fs_manager_->uuid();
  LOG_WITH_PREFIX(INFO) << "Local catalog copy uuid " << fs_manager_->uuid();
  return Status::OK();
}

Status LocalCatalogCopy::Start() {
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
    case LocalCatalogCopyState::kBootstrapping: [[fallthrough]];
    case LocalCatalogCopyState::kOpening:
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

const std::string& LocalCatalogCopy::permanent_uuid() const {
  return fs_manager_->uuid();
}

std::string LocalCatalogCopy::DoneFilePath() const {
  return JoinPathSegments(fs_manager_->GetDefaultRootDir(), kDoneFileName);
}

std::string LocalCatalogCopy::SettleFilePath() const {
  return JoinPathSegments(fs_manager_->GetDefaultRootDir(), kSettleFileName);
}

tablet::TabletPeerPtr LocalCatalogCopy::TEST_tablet_peer() const {
  std::lock_guard lock(mutex_);
  return peer_;
}

std::vector<std::string> LocalCatalogCopy::TEST_session_sources() const {
  std::lock_guard lock(test_mutex_);
  return TEST_session_sources_;
}

std::vector<LocalCatalogCopy::TEST_DownloadInfo> LocalCatalogCopy::TEST_downloads() const {
  std::lock_guard lock(test_mutex_);
  return TEST_downloads_;
}

std::string LocalCatalogCopy::LogPrefix() const {
  return Format(
      "T $0 P $1 [local catalog copy]: ", kLocalCatalogTabletId, log_prefix_uuid_);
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

Result<client::YBClient*> LocalCatalogCopy::WaitForClient() {
  const auto& future = server_->client_future();
  while (future.wait_for(kClientWaitStep) != std::future_status::ready) {
    if (Stopping()) {
      return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
    }
  }
  if (Stopping()) {
    return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
  }
  return future.get();
}

void LocalCatalogCopy::AvoidSource(const std::string& uuid, MonoDelta duration) {
  auto& until = avoid_until_[uuid];
  until = std::max(until, CoarseMonoClock::Now() + duration);
}

MonoDelta LocalCatalogCopy::FailedSourceAvoidDuration() {
  // Longer than any retry delay, so the next attempt goes to another master when there is one.
  return MonoDelta::FromMilliseconds(2 * FLAGS_local_catalog_bootstrap_retry_max_backoff_ms);
}

void LocalCatalogCopy::MaybeLogProgress() {
  const auto now = CoarseMonoClock::Now();
  if (now - last_progress_log_time_ < kProgressLogInterval) {
    return;
  }
  last_progress_log_time_ = now;
  LOG_WITH_PREFIX(INFO)
      << "Not open after " << attempts_ << " bootstrap attempts in "
      << MonoDelta(now - first_attempt_time_) << ", last cause: " << last_cause_;
}

void LocalCatalogCopy::ThreadMain() {
  first_attempt_time_ = CoarseMonoClock::Now();
  last_progress_log_time_ = first_attempt_time_;
  auto backoff = MonoDelta(kInitialBackoff);
  const auto max_backoff = [] {
    return MonoDelta::FromMilliseconds(FLAGS_local_catalog_bootstrap_retry_max_backoff_ms);
  };
  while (!Stopping()) {
    auto status = BootstrapAndOpen();
    if (status.ok()) {
      LOG_WITH_PREFIX(INFO) << "Local catalog copy is open";
      break;
    }
    if (Stopping()) {
      break;
    }
    last_cause_ = status.ToString();
    LOG_WITH_PREFIX(WARNING) << "Local catalog copy bootstrap failed: " << status;
    MaybeLogProgress();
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
  SetState(LocalCatalogCopyState::kBootstrapping);
  Quiesce();
  RETURN_NOT_OK(Wipe());
  RETURN_NOT_OK(WaitForInitDbDone());
  auto source = VERIFY_RESULT(SelectSource());
  begin_timed_out_ = false;
  frontier_mismatch_ = false;
  auto status = Download(source);
  if (status.ok()) {
    SetState(LocalCatalogCopyState::kOpening);
    if (Stopping()) {
      return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
    }
    status = Open();
    if (!status.ok()) {
      Quiesce();
    }
  }
  if (!status.ok()) {
    AttemptFailed(source);
    return status;
  }
  SetState(LocalCatalogCopyState::kOpen);
  return Status::OK();
}

void LocalCatalogCopy::AttemptFailed(const Source& source) {
  if (Stopping()) {
    return;
  }
  const bool timeout_retried = std::exchange(timeout_retry_uuid_, std::string()) == source.uuid;
  if (begin_timed_out_ && !timeout_retried) {
    // A master whose Begin timed out may still hold the session; trying it once more lets it
    // prune that session.
    preferred_source_uuid_ = source.uuid;
    timeout_retry_uuid_ = source.uuid;
    return;
  }
  // A download that differs from its source's answer says nothing against the source.
  if (frontier_mismatch_) {
    return;
  }
  if (timeout_retried) {
    // No Begin from this copy will reach the master while it is avoided, so prune the session now.
    // The retry may not have run its own Begin (refused before CreateRemoteSession, or
    // begin_timed_out_ again), so a new Begin from the retry would not have pruned the first
    // session. The source ends by requestor and tablet, covering both cases.
    EndSessionsOnSource(source);
  }
  AvoidSource(source.uuid, FailedSourceAvoidDuration());
}

void LocalCatalogCopy::EndSessionsOnSource(const Source& source) {
  struct EndCall {
    EndCall(rpc::ProxyCache* proxy_cache, const HostPort& host_port)
        : proxy(proxy_cache, host_port) {}

    RemoteBootstrapServiceProxy proxy;
    EndRemoteBootstrapSessionRequestPB req;
    EndRemoteBootstrapSessionResponsePB resp;
    rpc::RpcController controller;
  };
  auto call = std::make_shared<EndCall>(&server_->proxy_cache(), source.host_port);
  // The Begin returned no session id, so the source ends the sessions by requestor and tablet.
  call->req.set_session_id("");
  call->req.set_is_success(false);
  call->req.set_requestor_uuid(permanent_uuid());
  call->req.set_tablet_id(master::kSysCatalogTabletId);
  call->controller.set_timeout(kEndSessionsTimeout);
  LOG_WITH_PREFIX(INFO) << "Ending the copy's sessions on master " << source.uuid;
  // The callback owns everything it uses, so it may run after the copy is destroyed.
  call->proxy.EndRemoteBootstrapSessionAsync(
      call->req, &call->resp, &call->controller,
      [call, log_prefix = LogPrefix(), uuid = source.uuid] {
        const auto& status = call->controller.status();
        LOG_IF(INFO, !status.ok())
            << log_prefix << "Unable to end the copy's sessions on master " << uuid << ": "
            << status;
      });
}

void LocalCatalogCopy::Quiesce() {
  tablet::TabletPeerPtr peer;
  {
    std::lock_guard lock(mutex_);
    peer = std::move(peer_);
    peer_ = nullptr;
  }
  if (!peer) {
    return;
  }
  // The copy's files are wiped next, so there is nothing to flush.
  if (peer->StartShutdown(tablet::DisableFlushOnShutdown::kTrue, tablet::AbortOps::kTrue)) {
    peer->CompleteShutdown();
  }
}

Status LocalCatalogCopy::Wipe() {
  auto* env = fs_manager_->env();
  const auto root = fs_manager_->GetDefaultRootDir();

  // The done file goes first, so a wipe that stops part way leaves no done file and the next start
  // bootstraps.
  const auto done_path = DoneFilePath();
  if (env->FileExists(done_path)) {
    RETURN_NOT_OK_PREPEND(env->DeleteFile(done_path), "Unable to delete the done file");
  }
  RETURN_NOT_OK(env->SyncDir(root));
  PauseWhile(FLAGS_TEST_local_catalog_pause_wipe, "wipe");
  if (Stopping()) {
    return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
  }
  const auto settle_path = SettleFilePath();
  if (env->FileExists(settle_path)) {
    RETURN_NOT_OK_PREPEND(env->DeleteFile(settle_path), "Unable to delete the settle file");
  }

  const auto rocksdb_dir = TabletDataDir(fs_manager_->GetDataRootDirs()[0]);
  const std::vector<std::string> paths = {
    fs_manager_->GetFirstTabletWalDirOrDie(master::kSysCatalogTableId, kLocalCatalogTabletId),
    VERIFY_RESULT(fs_manager_->GetRaftGroupMetadataPath(kLocalCatalogTabletId)),
    rocksdb_dir,
    docdb::GetStorageDir(rocksdb_dir, docdb::kIntentsDirName),
    tablet::TabletSnapshots::SnapshotsDirName(rocksdb_dir),
    VERIFY_RESULT(fs_manager_->GetConsensusMetadataPath(kLocalCatalogTabletId)),
  };
  std::vector<std::string> trash;
  for (const auto& path : paths) {
    if (!env->FileExists(path)) {
      continue;
    }
    std::string trash_path;
    for (int n = 0;; ++n) {
      trash_path = Format("$0.trash.$1", path, n);
      if (!env->FileExists(trash_path)) {
        break;
      }
    }
    RETURN_NOT_OK_PREPEND(
        env->RenameFile(path, trash_path), Format("Unable to move $0 to the trash", path));
    RETURN_NOT_OK(env->SyncDir(DirName(path)));
    trash.push_back(std::move(trash_path));
  }
  for (const auto& path : trash) {
    bool is_dir = false;
    auto status = env->IsDirectory(path, &is_dir);
    if (status.ok()) {
      status = is_dir ? env->DeleteRecursively(path) : env->DeleteFile(path);
    }
    WARN_NOT_OK(status, LogPrefix() + "Unable to delete " + path);
  }
  return Status::OK();
}

Status LocalCatalogCopy::WaitForInitDbDone() {
  for (;;) {
    auto* client = VERIFY_RESULT(WaitForClient());
    const auto leader = client->GetMasterLeaderAddress();
    if (!leader.host().empty()) {
      master::MasterAdminProxy proxy(&client->proxy_cache(), leader);
      rpc::RpcController controller;
      controller.set_timeout(kInitDbDoneTimeout);
      master::IsInitDbDoneRequestPB req;
      master::IsInitDbDoneResponsePB resp;
      auto status = proxy.IsInitDbDone(req, &resp, &controller);
      if (status.ok() && !resp.has_error() && resp.done()) {
        if (resp.has_initdb_error() && !resp.initdb_error().empty()) {
          return STATUS_FORMAT(IllegalState, "initdb failed: $0", resp.initdb_error());
        }
        return Status::OK();
      }
      VLOG_WITH_PREFIX(1) << "initdb is not done: " << status << ", " << resp.ShortDebugString();
    }
    if (!WaitUnlessStopped(1s)) {
      return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
    }
  }
}

Result<LocalCatalogCopy::Source> LocalCatalogCopy::SelectSource() {
  if (FLAGS_TEST_local_catalog_pause_source_selection) {
    LOG_WITH_PREFIX(INFO) << "Sleeping before source selection";
    SleepFor(3s);
  }
  if (Stopping()) {
    return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
  }
  auto* client = VERIFY_RESULT(WaitForClient());
  const auto leader_address = client->GetMasterLeaderAddress();
  if (leader_address.host().empty()) {
    return STATUS(ServiceUnavailable, "No master leader");
  }
  master::MasterClusterProxy proxy(&client->proxy_cache(), leader_address);
  rpc::RpcController controller;
  controller.set_timeout(kListMastersTimeout);
  master::ListMastersRequestPB req;
  master::ListMastersResponsePB resp;
  RETURN_NOT_OK_PREPEND(proxy.ListMasters(req, &resp, &controller), "ListMasters failed");
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  const auto now = CoarseMonoClock::Now();
  const auto avoided = [this, now](const std::string& uuid) {
    auto it = avoid_until_.find(uuid);
    return it != avoid_until_.end() && now < it->second;
  };
  const auto old_master = [this, now](const std::string& uuid) {
    auto it = old_master_until_.find(uuid);
    return it != old_master_until_.end() && now < it->second;
  };
  std::vector<Source> followers;
  std::optional<Source> leader;
  for (const auto& entry : resp.masters()) {
    if (entry.has_error() || !entry.has_instance_id() || !entry.has_registration() ||
        entry.registration().private_rpc_addresses().empty()) {
      continue;
    }
    Source source {
      .uuid = entry.instance_id().permanent_uuid(),
      .host_port = HostPortFromPB(entry.registration().private_rpc_addresses(0)),
    };
    if (old_master(source.uuid)) {
      continue;
    }
    if (entry.role() == PeerRole::LEADER) {
      leader = std::move(source);
    } else if (entry.role() == PeerRole::FOLLOWER && !avoided(source.uuid)) {
      followers.push_back(std::move(source));
    }
  }

  std::optional<Source> chosen;
  if (!preferred_source_uuid_.empty()) {
    const auto preferred = std::exchange(preferred_source_uuid_, std::string());
    if (leader && leader->uuid == preferred) {
      chosen = leader;
    }
    for (const auto& follower : followers) {
      if (follower.uuid == preferred) {
        chosen = follower;
      }
    }
  }
  if (!chosen && !FLAGS_TEST_local_catalog_bootstrap_source_leader && !followers.empty()) {
    chosen = followers.front();
  }
  if (!chosen && leader &&
      (!FLAGS_TEST_local_catalog_bootstrap_source_leader || !avoided(leader->uuid) ||
       followers.empty())) {
    // The leader is taken when no follower is available, even when it is avoided.
    chosen = leader;
  }
  if (!chosen) {
    return STATUS(ServiceUnavailable, "No master can serve a local catalog copy");
  }
  return *chosen;
}

Status LocalCatalogCopy::Download(const Source& source) {
  // Guard against sending Begin after stop has been requested. SelectSource and Download
  // are called without a lock, so shutdown can arrive between them.
  if (Stopping()) {
    return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
  }
  const auto data_root = fs_manager_->GetDataRootDirs()[0];
  const auto wal_root = fs_manager_->GetWalRootDirs()[0];
  RemoteBootstrapClientOptions options {
    .source_tablet_id = master::kSysCatalogTabletId,
    .keep_session = false,
    .download_retryable_requests = false,
    .download_snapshots = false,
    .download_wal = false,
    .begin_session_timeout =
        MonoDelta::FromMilliseconds(FLAGS_local_catalog_begin_session_timeout_ms),
    .for_local_catalog_copy = true,
    .download_env = fs_manager_->encrypted_env(),
    .max_session_idle_timeout =
        MonoDelta::FromMilliseconds(FLAGS_local_catalog_fetch_idle_timeout_ms),
    .data_root_dir = data_root,
    .wal_root_dir = wal_root,
  };
  auto client = std::make_unique<RemoteBootstrapClient>(
      kLocalCatalogTabletId, fs_manager_.get(), [this] { return Stopping(); }, std::move(options));

  {
    std::lock_guard lock(test_mutex_);
    TEST_session_sources_.push_back(source.uuid);
  }
  tablet::RaftGroupMetadataPtr meta;
  auto status = client->Start(
      source.uuid, &server_->proxy_cache(), source.host_port, ServerRegistrationPB(),
      OpId::Invalid(), &meta, /* ts_manager= */ nullptr);
  if (!status.ok()) {
    begin_timed_out_ = status.IsTimedOut();
    return status.CloneAndPrepend(Format("Copy session on master $0 failed", source.uuid));
  }
  ++attempts_;
  metrics_->bootstrap_attempts->Increment();

  const auto begin_response = client->local_catalog_copy_begin_response();
  if (!begin_response.has_checkpoint_intents_op_id() ||
      !begin_response.has_checkpoint_regular_op_id() || !begin_response.has_settle_op_id() ||
      !begin_response.has_source_instance()) {
    // The source does not support copy sessions. Destroying the client ends the session.
    client.reset();
    old_master_until_[source.uuid] = CoarseMonoClock::Now() + MonoDelta::FromMilliseconds(
        FLAGS_local_catalog_bootstrap_old_master_backoff_ms);
    return STATUS_FORMAT(
        NotSupported, "Master $0 does not serve local catalog copy sessions", source.uuid);
  }

  PauseWhile(FLAGS_TEST_local_catalog_pause_during_fetch, "fetch");
  if (Stopping()) {
    return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
  }
  tablet::TabletStatusListener listener(meta);
  status = client->FetchAll(&listener);
  if (status.ok()) {
    status = client->Finish();
  }
  if (!status.ok()) {
    return status.CloneAndPrepend(Format("Download from master $0 failed", source.uuid));
  }
  client.reset();
  download_time_ = CoarseMonoClock::Now();
  current_source_ = source;
  return FixUp(source, begin_response, meta);
}

Status LocalCatalogCopy::FixUp(
    const Source& source, const BeginRemoteBootstrapSessionResponsePB& begin_response,
    const tablet::RaftGroupMetadataPtr& meta) {
  auto* env = fs_manager_->env();
  const auto f_i = OpId::FromPB(begin_response.checkpoint_intents_op_id());
  const auto f_r = OpId::FromPB(begin_response.checkpoint_regular_op_id());
  const auto settle = OpId::FromPB(begin_response.settle_op_id());

  const auto& tablet_options = tablet_manager_->tablet_options();
  auto intents_frontier = VERIFY_RESULT(ReadFlushedFrontier(
      meta->intents_rocksdb_dir(), docdb::StorageDbType::kIntents, tablet_options,
      server_->GetRocksDBEnv(), LogPrefix()));
  auto regular_frontier = VERIFY_RESULT(ReadFlushedFrontier(
      meta->rocksdb_dir(), docdb::StorageDbType::kRegular, tablet_options,
      server_->GetRocksDBEnv(), LogPrefix()));
  const auto manifest_intents = intents_frontier ? std::optional(intents_frontier->op_id())
                                                 : std::nullopt;
  const auto manifest_regular = regular_frontier ? std::optional(regular_frontier->op_id())
                                                 : std::nullopt;
  HybridTime max_hybrid_time = HybridTime::kMin;
  for (const auto& frontier : {intents_frontier, regular_frontier}) {
    if (frontier && frontier->hybrid_time().is_valid()) {
      max_hybrid_time = std::max(max_hybrid_time, frontier->hybrid_time());
    }
  }
  {
    std::lock_guard lock(test_mutex_);
    TEST_downloads_.push_back(TEST_DownloadInfo {
      .begin_response = begin_response,
      .manifest_intents_op_id = manifest_intents,
      .manifest_regular_op_id = manifest_regular,
      .manifest_max_hybrid_time = max_hybrid_time,
    });
  }
  if (manifest_intents != std::optional(f_i) || manifest_regular != std::optional(f_r)) {
    LOG_WITH_PREFIX(ERROR)
        << "Downloaded frontiers from master " << source.uuid << " differ from its answer: "
        << "intents " << AsString(manifest_intents) << " vs " << f_i << ", regular "
        << AsString(manifest_regular) << " vs " << f_r;
    frontier_mismatch_ = true;
    return STATUS_FORMAT(
        Corruption, "Downloaded frontiers differ from the answer of master $0", source.uuid);
  }
  if (f_i > settle || f_r > settle) {
    LOG_WITH_PREFIX(ERROR)
        << "Master " << source.uuid << " answered a flushed frontier above its committed op id: "
        << "intents " << f_i << ", regular " << f_r << ", committed " << settle;
    metrics_->frontier_above_settle->Increment();
    AvoidSource(
        source.uuid,
        MonoDelta::FromMilliseconds(FLAGS_local_catalog_bootstrap_old_master_backoff_ms));
    return STATUS_FORMAT(
        IllegalState, "Flushed frontier above the committed op id of master $0", source.uuid);
  }
  const auto marker_op_id = std::max(f_i, f_r);

  log::QuiescentMarkerPB marker;
  marker.set_tablet_id(kLocalCatalogTabletId);
  marker_op_id.ToPB(marker.mutable_op_id());
  marker.set_hybrid_time(max_hybrid_time.ToUint64());
  RETURN_NOT_OK_PREPEND(
      log::Log::WriteQuiescentMarkerFile(fs_manager_->encrypted_env(), meta->wal_dir(), marker),
      "Unable to write the quiescent marker");

  tablet::RaftGroupReplicaSuperBlockPB superblock;
  meta->ToSuperBlock(&superblock);
  FixUpLocalCatalogSuperBlock(marker_op_id, &superblock);
  RETURN_NOT_OK_PREPEND(meta->ReplaceSuperBlock(superblock), "Unable to replace the superblock");

  std::unique_ptr<consensus::ConsensusMetadata> cmeta;
  RETURN_NOT_OK(consensus::ConsensusMetadata::Load(
      fs_manager_.get(), kLocalCatalogTabletId, fs_manager_->uuid(), &cmeta));
  cmeta->set_committed_config(LocalCatalogRaftConfig(fs_manager_->uuid()));
  cmeta->clear_pending_config();
  cmeta->clear_pending_config_op_id_from_rbs();
  cmeta->clear_voted_for();
  cmeta->clear_leader_uuid();
  cmeta->set_current_term(std::max(cmeta->current_term(), marker_op_id.term));
  RETURN_NOT_OK_PREPEND(cmeta->Flush(), "Unable to write the consensus metadata");

  // Everything the done file vouches for is durable before the done file is written.
  for (const auto& dir : {
           meta->wal_dir(), meta->rocksdb_dir(), meta->intents_rocksdb_dir(),
           DirName(VERIFY_RESULT(fs_manager_->GetRaftGroupMetadataPath(kLocalCatalogTabletId))),
           DirName(VERIFY_RESULT(fs_manager_->GetConsensusMetadataPath(kLocalCatalogTabletId)))}) {
    RETURN_NOT_OK_PREPEND(env->SyncDir(dir), Format("Unable to sync $0", dir));
  }
  done_.Clear();
  f_i.ToPB(done_.mutable_intents_op_id());
  f_r.ToPB(done_.mutable_regular_op_id());
  settle.ToPB(done_.mutable_settle_op_id());
  *done_.mutable_open_transaction_ids() = begin_response.open_transaction_ids();
  marker_op_id.ToPB(done_.mutable_marker_op_id());
  done_.set_source_uuid(source.uuid);
  *done_.mutable_source_instance() = begin_response.source_instance();
  RETURN_NOT_OK_PREPEND(
      pb_util::WritePBContainerToPath(
          fs_manager_->encrypted_env(), DoneFilePath(), done_, pb_util::NO_OVERWRITE,
          pb_util::SYNC),
      "Unable to write the done file");
  RETURN_NOT_OK(env->SyncDir(fs_manager_->GetDefaultRootDir()));
  metrics_->bootstraps->Increment();
  LOG_WITH_PREFIX(INFO) << "Bootstrapped from master " << source.uuid << ": "
                        << done_.ShortDebugString();

  PauseWhile(FLAGS_TEST_local_catalog_pause_after_fixup, "after fix-up");
  if (Stopping()) {
    return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
  }
  return Status::OK();
}

Status LocalCatalogCopy::Open() {
  auto meta = VERIFY_RESULT(tablet::RaftGroupMetadata::Load(
      fs_manager_.get(), kLocalCatalogTabletId));

  consensus::RaftPeerPB local_peer_pb;
  local_peer_pb.set_permanent_uuid(fs_manager_->uuid());
  local_peer_pb.set_member_type(consensus::PeerMemberType::VOTER);

  auto peer = std::make_shared<tablet::TabletPeer>(
      meta, local_peer_pb, scoped_refptr<server::Clock>(server_->clock()), fs_manager_->uuid(),
      Bind(&IgnoreStateChange), tablet_manager_->metric_registry(),
      /* tablet_splitter= */ nullptr, /* persistence_gate= */ nullptr, server_->client_future());

  std::unique_ptr<consensus::ConsensusMetadata> cmeta;
  RETURN_NOT_OK(consensus::ConsensusMetadata::Load(
      fs_manager_.get(), kLocalCatalogTabletId, fs_manager_->uuid(), &cmeta));

  auto bootstrap_state_manager = std::make_shared<tablet::TabletBootstrapStateManager>(
      kLocalCatalogTabletId, fs_manager_.get(), meta->wal_dir());
  RETURN_NOT_OK(bootstrap_state_manager->Init());

  consensus::RetryableRequests retryable_requests(server_->mem_tracker(), LogPrefix());
  retryable_requests.SetServerClock(server_->clock());
  retryable_requests.SetRequestTimeout(FLAGS_retryable_request_timeout_secs);

  RETURN_NOT_OK(peer->SetBootstrapping());

  auto tablet_options = tablet_manager_->tablet_options();
  tablet_options.env = fs_manager_->encrypted_env();
  tablet_options.rocksdb_env = server_->GetRocksDBEnv();
  auto* mem_manager = tablet_manager_->tablet_memory_manager();

  tablet::TabletInitData tablet_init_data = {
      .metadata = meta,
      .client_future = server_->client_future(),
      .clock = scoped_refptr<server::Clock>(server_->clock()),
      .parent_mem_tracker = mem_manager->tablets_overhead_mem_tracker(),
      .parent_block_based_table_mem_tracker = mem_manager->block_based_table_mem_tracker(),
      .parent_block_based_table_builder_mem_tracker =
          mem_manager->block_based_table_builder_mem_tracker(),
      .read_wal_mem_tracker = mem_manager->read_wal_mem_tracker(),
      .metric_registry = tablet_manager_->metric_registry(),
      .log_anchor_registry = peer->log_anchor_registry(),
      .tablet_options = tablet_options,
      .mutable_tablet_options = tablet::MutableTabletOptions{},
      .log_prefix_suffix = " P " + peer->permanent_uuid(),
      .tablet_context = peer.get(),
      .transaction_participant_context = peer.get(),
      .local_tablet_filter = client::LocalTabletFilter(),
      .transaction_coordinator_context = peer.get(),
      .txns_enabled = tablet::TransactionsEnabled::kTrue,
      .is_sys_catalog = tablet::IsSysCatalogTablet::kTrue,
      .snapshot_coordinator = nullptr,
      .tablet_splitter = nullptr,
      .allowed_history_cutoff_provider = {},
      .transaction_manager_provider = nullptr,
      .auto_flags_manager = nullptr,
      .full_compaction_pool = tablet_manager_->full_compaction_pool(),
      .admin_triggered_compaction_pool = nullptr,
      .intent_cleanup_pool = tablet_manager_->raft_pool(),
      .post_split_compaction_added = nullptr,
      .tier_migration_hooks = nullptr,
      .metadata_cache = nullptr,
      .messenger = server_->messenger(),
      .local_catalog_copy = true,
  };
  tablet::BootstrapTabletData data = {
      .tablet_init_data = tablet_init_data,
      .listener = peer->status_listener(),
      .append_pool = tablet_manager_->append_pool(),
      .allocation_pool = tablet_manager_->allocation_pool(),
      .log_sync_pool = tablet_manager_->log_sync_pool(),
      .retryable_requests = &retryable_requests,
      .bootstrap_state_manager = bootstrap_state_manager.get(),
      .bootstrap_retryable_requests = true,
      .consensus_meta = cmeta.get(),
  };
  tablet::TabletPtr tablet;
  scoped_refptr<log::Log> log;
  consensus::ConsensusBootstrapInfo bootstrap_info;
  RETURN_NOT_OK_PREPEND(
      BootstrapTablet(data, &tablet, &log, &bootstrap_info), "Unable to bootstrap the copy");

  // A peer that InitTabletPeer touched must be shut down before it is destroyed.
  bool started = false;
  auto shut_down_unless_started = ScopeExit([&peer, &started] {
    if (!started && peer->StartShutdown(
            tablet::DisableFlushOnShutdown::kTrue, tablet::AbortOps::kTrue)) {
      peer->CompleteShutdown();
    }
  });
  RETURN_NOT_OK_PREPEND(
      peer->InitTabletPeer(
          tablet, server_->mem_tracker(), server_->messenger(),
          server_->messenger()->ThreadPoolPtr(), &server_->proxy_cache(), log,
          tablet->GetTableMetricsEntity(), tablet->GetTabletMetricsEntity(),
          tablet_manager_->raft_pool(), tablet_manager_->snapshot_cleanup_pool(),
          tablet_manager_->raft_notifications_pool(), tablet_manager_->tablet_prepare_pool(),
          &retryable_requests, bootstrap_state_manager, std::move(cmeta),
          /* multi_raft_manager= */ nullptr, /* flush_bootstrap_state_pool= */ nullptr),
      "Unable to init the copy's tablet peer");
  if (Stopping()) {
    return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
  }
  if (FLAGS_TEST_local_catalog_fail_peer_start) {
    return STATUS(IllegalState, "Flag TEST_local_catalog_fail_peer_start set");
  }
  RETURN_NOT_OK_PREPEND(peer->Start(bootstrap_info), "Unable to start the copy's tablet peer");

  {
    std::lock_guard lock(mutex_);
    peer_ = peer;
  }
  started = true;
  return OpenCheck(peer);
}

Status LocalCatalogCopy::OpenCheck(const tablet::TabletPeerPtr& peer) {
  auto tablet = VERIFY_RESULT(peer->shared_tablet());
  auto* participant = tablet->transaction_participant();
  SCHECK_NOTNULL(participant);
  const auto deadline =
      download_time_ + MonoDelta::FromMilliseconds(FLAGS_local_catalog_open_txn_wait_ms);
  for (;;) {
    auto load_finished = participant->PrivateCopyLoadFinished();
    if (!load_finished.ok()) {
      return load_finished.status().CloneAndPrepend("Loading the copy's transactions failed");
    }
    if (*load_finished) {
      break;
    }
    if (CoarseMonoClock::Now() >= deadline) {
      return STATUS(TimedOut, "The copy's transactions are not loaded");
    }
    if (!WaitUnlessStopped(10ms)) {
      return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
    }
  }

  // The copy has no coordinator to finish a pending apply with.
  if (participant->LoadedPendingApply()) {
    metrics_->bootstrap_retries_native_txns->Increment();
    return STATUS(IllegalState, "The download holds a transaction with a pending apply");
  }

  const auto loaded = participant->LoadedTransactionIds();
  const auto open_at_checkpoint = DecodeTransactionIds(done_.open_transaction_ids());
  const std::unordered_set<TransactionId, TransactionIdHash> loaded_set(
      loaded.begin(), loaded.end());
  std::vector<TransactionId> still_open;
  for (const auto& id : open_at_checkpoint) {
    if (loaded_set.contains(id)) {
      still_open.push_back(id);
    }
  }

  // A transaction open at the checkpoint and loaded by the copy is settled once the source says
  // it is no longer open.
  auto settle_op_id = OpId::FromPB(done_.settle_op_id());
  auto backoff = MonoDelta(kReaskInitialBackoff);
  while (!still_open.empty()) {
    if (CoarseMonoClock::Now() >= deadline) {
      metrics_->open_txn_wait_expired->Increment();
      metrics_->open_txn_rebootstraps->Increment();
      return STATUS_FORMAT(
          TimedOut, "$0 transactions open at the checkpoint are still open on master $1",
          still_open.size(), current_source_.uuid);
    }
    PauseWhile(FLAGS_TEST_local_catalog_pause_reask, "re-ask");
    if (Stopping()) {
      return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
    }
    bool rebootstrap = false;
    auto answer = Reask(still_open, &rebootstrap);
    if (answer.ok()) {
      if (!SameInstance(answer->source_instance(), done_.source_instance())) {
        metrics_->open_txn_rebootstraps->Increment();
        return STATUS_FORMAT(
            IllegalState, "Master $0 restarted while transactions were open",
            current_source_.uuid);
      }
      settle_op_id = OpId::FromPB(answer->settle_op_id());
      still_open = DecodeTransactionIds(answer->open_transaction_ids());
      if (still_open.empty()) {
        break;
      }
    } else if (rebootstrap) {
      return answer.status();
    } else {
      VLOG_WITH_PREFIX(1) << "Re-ask failed: " << answer.status();
    }
    if (!WaitUnlessStopped(backoff)) {
      return STATUS(ShutdownInProgress, "The local catalog copy is shutting down");
    }
    backoff = std::min(backoff * 2, MonoDelta(kReaskMaxBackoff));
  }

  LocalCatalogSettlePB settle;
  for (const auto& id : loaded) {
    settle.add_finished_transaction_ids(id.data(), id.size());
  }
  settle_op_id.ToPB(settle.mutable_settle_op_id());
  return pb_util::WritePBContainerToPath(
      fs_manager_->encrypted_env(), SettleFilePath(), settle, pb_util::NO_OVERWRITE,
      pb_util::SYNC);
}

Result<GetLocalCatalogTransactionStateResponsePB> LocalCatalogCopy::Reask(
    const std::vector<TransactionId>& open_ids, bool* rebootstrap) {
  metrics_->open_txn_reasks->Increment();
  RemoteBootstrapServiceProxy proxy(&server_->proxy_cache(), current_source_.host_port);
  GetLocalCatalogTransactionStateRequestPB req;
  req.set_tablet_id(master::kSysCatalogTabletId);
  for (const auto& id : open_ids) {
    req.add_transaction_ids(id.data(), id.size());
  }
  GetLocalCatalogTransactionStateResponsePB resp;
  rpc::RpcController controller;
  controller.set_timeout(kReaskTimeout);
  auto status = proxy.GetLocalCatalogTransactionState(req, &resp, &controller);
  if (status.ok()) {
    return resp;
  }
  *rebootstrap = true;
  if (status.IsRemoteError() && controller.error_response()) {
    const auto& error = *controller.error_response();
    switch (error.code()) {
      case rpc::ErrorStatusPB::ERROR_SERVER_TOO_BUSY:
        *rebootstrap = false;
        break;
      case rpc::ErrorStatusPB::ERROR_APPLICATION:
        if (error.HasExtension(RemoteBootstrapErrorPB::remote_bootstrap_error_ext)) {
          const auto& rbs_error =
              error.GetExtension(RemoteBootstrapErrorPB::remote_bootstrap_error_ext);
          *rebootstrap = rbs_error.code() != RemoteBootstrapErrorPB::LOCAL_CATALOG_COPY_RETRY;
        }
        break;
      default:
        break;
    }
  } else if (status.IsNetworkError() || status.IsTimedOut() || status.IsServiceUnavailable()) {
    *rebootstrap = false;
  }
  return UnwindRemoteError(status, controller)
      .CloneAndPrepend(Format("Re-ask on master $0 failed", current_source_.uuid));
}

}  // namespace yb::tserver
