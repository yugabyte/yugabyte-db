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

#include "yb/cdc/cdc_service.pb.h"

#include "yb/common/constants.h"
#include "yb/common/ql_value.h"
#include "yb/common/schema.h"
#include "yb/common/wire_protocol.h"

#include "yb/docdb/ql_rowwise_iterator_interface.h"

#include "yb/dockv/reader_projection.h"

#include "yb/master/master_admin.pb.h"
#include "yb/master/master_admin.proxy.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/qlexpr/ql_expr.h"

#include "yb/rpc/lightweight_message.h"
#include "yb/rpc/rpc_controller.h"

#include "yb/server/server_base.pb.h"
#include "yb/server/server_base.proxy.h"

#include "yb/tablet/operations/change_metadata_operation.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/write_query.h"

#include "yb/tserver/master_leader_poller.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/tserver.messages.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/xcluster_write_interface.h"

#include "yb/util/async_util.h"
#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/metrics.h"
#include "yb/util/random_util.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/thread.h"
#include "yb/util/threadpool.h"

DEFINE_RUNTIME_uint32(local_catalog_bootstrap_retry_max_backoff_ms, 30000,
    "Upper bound of the jittered backoff between attempts to bootstrap the tserver's copy of the "
    "system catalog.");

DEFINE_RUNTIME_uint32(local_catalog_master_rpc_timeout_ms, 30000,
    "Timeout of the requests the tserver's copy of the system catalog sends to master while it "
    "bootstraps.");

DEFINE_RUNTIME_uint32(local_catalog_apply_write_timeout_ms, 60000,
    "Timeout for one write of pushed records into the tserver-local catalog copy.");

DEFINE_RUNTIME_uint32(local_catalog_release_apply_wait_ms, 500,
    "How long an object lock release waits for the tserver's copy of the system catalog to reach "
    "the release's safe time before it answers that the copy is behind and keeps its locks.");

DEFINE_test_flag(bool, local_catalog_pause_applier, false,
    "Pause the applier of the tserver's copy of the system catalog before each task until the "
    "flag is cleared.");

DEFINE_test_flag(bool, local_catalog_record_queued_release_pages, false,
    "Record the number of pages and bytes of each release whose pages the copy queues.");

DEFINE_test_flag(bool, local_catalog_inject_apply_error, false,
    "Make every ApplyBatch call return an error, for testing.");

DEFINE_test_flag(bool, local_catalog_pause_apply, false,
    "Pause at the start of ApplyBatch until the flag is cleared, for testing concurrent pushes.");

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
METRIC_DEFINE_counter(server, local_catalog_apply_batches,
    "Local catalog apply batches", yb::MetricUnit::kOperations,
    "Number of WAL batches applied to the tserver's local catalog copy.");
METRIC_DEFINE_counter(server, local_catalog_apply_errors,
    "Local catalog apply errors", yb::MetricUnit::kOperations,
    "Number of ApplyBatch failures on the tserver's local catalog copy.");
METRIC_DEFINE_gauge_uint64(server, local_catalog_safe_time_micros,
    "Local catalog safe time", yb::MetricUnit::kMicroseconds,
    "Physical microseconds of the safe time of the tserver's copy of the system catalog: the copy "
    "holds every catalog transaction committed at or before it. 0 while the copy has none.");
METRIC_DEFINE_counter(server, local_catalog_release_behind,
    "Local catalog releases behind", yb::MetricUnit::kRequests,
    "Object lock releases answered that the tserver's copy of the system catalog had not reached "
    "their safe time in time. Their locks were kept.");
METRIC_DEFINE_gauge_uint64(server, local_catalog_apply_safe_time_lag_ms,
    "Local catalog apply safe time lag", yb::MetricUnit::kMilliseconds,
    "Milliseconds between the wall clock and the safe time the tserver's local catalog copy "
    "has certified, as of its last push.");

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
        bootstrap_attempts(METRIC_local_catalog_bootstrap_attempts.Instantiate(entity)),
        apply_batches(METRIC_local_catalog_apply_batches.Instantiate(entity)),
        apply_errors(METRIC_local_catalog_apply_errors.Instantiate(entity)),
        apply_safe_time_lag_ms(
            METRIC_local_catalog_apply_safe_time_lag_ms.Instantiate(entity, 0)),
        safe_time_micros(METRIC_local_catalog_safe_time_micros.Instantiate(entity, 0)),
        release_behind(METRIC_local_catalog_release_behind.Instantiate(entity)) {}

  scoped_refptr<AtomicGauge<int64_t>> state;
  scoped_refptr<Counter> bootstraps;
  scoped_refptr<Counter> bootstrap_attempts;
  scoped_refptr<Counter> apply_batches;
  scoped_refptr<Counter> apply_errors;
  scoped_refptr<AtomicGauge<uint64_t>> apply_safe_time_lag_ms;
  scoped_refptr<AtomicGauge<uint64_t>> safe_time_micros;
  scoped_refptr<Counter> release_behind;
};

struct LocalCatalogCopy::ApplyWait {
  std::mutex mutex;
  std::condition_variable cv;
  std::optional<Status> status GUARDED_BY(mutex);

  void Set(const Status& value) {
    {
      std::lock_guard lock(mutex);
      if (status) {
        return;
      }
      status = value;
    }
    cv.notify_all();
  }

  // Returns nullopt if the deadline passes first.
  // NO_THREAD_SAFETY_ANALYSIS: the analysis does not track std::unique_lock.
  std::optional<Status> WaitUntil(CoarseTimePoint deadline) NO_THREAD_SAFETY_ANALYSIS {
    std::unique_lock lock(mutex);
    auto ready = [this]() NO_THREAD_SAFETY_ANALYSIS { return status.has_value(); };
    if (deadline == CoarseTimePoint::max()) {
      cv.wait(lock, ready);
    } else if (!cv.wait_until(lock, deadline, ready)) {
      return std::nullopt;
    }
    return *status;
  }
};

// A push owned by its applier task, which can outlive the RPCs that waited for it.
struct LocalCatalogCopy::PushTask {
  PushCatalogChangesRequestPB req;
  PushCatalogChangesResponsePB resp;
  std::shared_ptr<ApplyWait> wait = std::make_shared<ApplyWait>();
  ScopedTrackedConsumption consumption;
};

struct LocalCatalogCopy::ReleasePayload {
  LocalCatalogChangesPB changes;
  ScopedTrackedConsumption consumption;
};

namespace {

// Answers the wait of a task that the applier drops at shutdown without running it.
class ApplyAnswerer {
 public:
  explicit ApplyAnswerer(std::function<void(const Status&)> answer) : answer_(std::move(answer)) {}

  ~ApplyAnswerer() {
    if (answer_) {
      answer_(STATUS(ServiceUnavailable, "The local catalog copy is shutting down"));
    }
  }

  void Answer(const Status& status) {
    if (answer_) {
      answer_(status);
      answer_ = nullptr;
    }
  }

 private:
  std::function<void(const Status&)> answer_;
};

// The time to stop waiting for the applier so that the answer reaches the caller by its deadline.
CoarseTimePoint PushWaitDeadline(CoarseTimePoint deadline) {
  if (deadline == CoarseTimePoint::max()) {
    return deadline;
  }
  const auto now = CoarseMonoClock::Now();
  if (deadline <= now) {
    return now;
  }
  const CoarseDuration slack = std::max<CoarseDuration>(1s, (deadline - now) / 5);
  return deadline - slack;
}

// Runs a function when destroyed: after the applier runs the task holding it, or drops it.
class RunOnDestroy {
 public:
  explicit RunOnDestroy(std::function<void()> fn) : fn_(std::move(fn)) {}
  ~RunOnDestroy() { fn_(); }

 private:
  std::function<void()> fn_;
};

}  // namespace

LocalCatalogCopy::LocalCatalogCopy(TabletServer* server, TSTabletManager* tablet_manager)
    : server_(server), tablet_manager_(tablet_manager),
      metrics_(std::make_unique<Metrics>(server->metric_entity())),
      // TODO: cap the queued bytes; the gate then needs an answer for a release it cannot queue.
      queued_changes_mem_tracker_(MemTracker::FindOrCreateTracker(
          -1 /* byte_limit */, "LocalCatalogQueuedChanges", server->mem_tracker())) {}

Status LocalCatalogCopy::Init() {
  RETURN_NOT_OK(
      ThreadPoolBuilder("local_catalog_apply").set_max_threads(1).Build(&apply_pool_));
  apply_token_ = apply_pool_->NewToken(ThreadPool::ExecutionMode::SERIAL);
  return Status::OK();
}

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
  NotifyAll();
  if (finder_) {
    finder_->Shutdown();
  }
  // The task applying finishes on a live peer and answers while the messenger still runs; queued
  // tasks answer ServiceUnavailable.
  // Null when Init failed.
  if (apply_token_ && !apply_token_shut_down_.exchange(true)) {
    apply_token_->Shutdown();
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
  if (apply_pool_) {
    apply_pool_->Shutdown();
  }
}

Status LocalCatalogCopy::HandlePush(
    const PushCatalogChangesRequestPB& req, PushCatalogChangesResponsePB* resp,
    CoarseTimePoint deadline) {
  {
    std::lock_guard lock(mutex_);
    switch (state_) {
      case LocalCatalogCopyState::kAbsent: [[fallthrough]];
      case LocalCatalogCopyState::kBootstrapping:
        resp->set_code(PushCatalogChangesResponsePB::BOOTSTRAPPING);
        OpId(0, 0).ToPB(resp->mutable_applied_op_id());
        return Status::OK();
      case LocalCatalogCopyState::kStopped:
        return STATUS(ServiceUnavailable, "The local catalog copy is shutting down");
      case LocalCatalogCopyState::kOpen:
        break;
    }

    if (req.has_leader_term() && req.leader_term() > newest_seen_leader_term_) {
      newest_seen_leader_term_ = req.leader_term();
    }

    if (req.reseed_required()) {
      // A reseed from a term lower than the highest seen is from a stale leader; ignore it.
      if (req.has_leader_term() && req.leader_term() < newest_seen_leader_term_) {
        FillAnswer(PushCatalogChangesResponsePB::OK, resp);
        return Status::OK();
      }
      // Set state directly without calling SetState, which would deadlock by re-acquiring mutex_.
      state_ = LocalCatalogCopyState::kBootstrapping;
      metrics_->state->set_value(static_cast<int64_t>(state_));
      reseed_ = true;
      OpId(0, 0).ToPB(resp->mutable_applied_op_id());
      resp->set_code(PushCatalogChangesResponsePB::OK);
    }
  }
  if (req.reseed_required()) {
    NotifyAll();
    return Status::OK();
  }

  // The master resends a push its RPC timed out on. One equal to a push still queued waits for
  // that push instead of queueing another copy.
  const PushKey key(
      OpId::FromPB(req.from_op_id()), OpId::FromPB(req.to_op_id()),
      req.has_safe_time() ? req.safe_time() : 0);
  auto task = std::make_shared<PushTask>();
  bool queued;
  {
    std::lock_guard lock(mutex_);
    auto it = queued_pushes_.find(key);
    queued = it != queued_pushes_.end();
    if (queued) {
      task = it->second;
    } else {
      queued_pushes_.emplace(key, task);
    }
  }
  if (!queued) {
    task->req = req;
    task->consumption = ScopedTrackedConsumption(
        queued_changes_mem_tracker_, task->req.SpaceUsedLong());
    auto dequeue = std::make_shared<RunOnDestroy>([this, key, task_ptr = task.get()] {
      std::lock_guard lock(mutex_);
      auto it = queued_pushes_.find(key);
      if (it != queued_pushes_.end() && it->second.get() == task_ptr) {
        queued_pushes_.erase(it);
      }
    });
    RETURN_NOT_OK(SubmitToApplier(
        [this, task, dequeue] { return ApplyPushOnApplier(task->req, &task->resp); },
        task->wait));
  }
  auto status = task->wait->WaitUntil(PushWaitDeadline(deadline));
  if (status) {
    RETURN_NOT_OK(*status);
    if (!queued) {
      *resp = task->resp;
      return Status::OK();
    }
  }
  std::lock_guard lock(mutex_);
  switch (state_) {
    case LocalCatalogCopyState::kAbsent: [[fallthrough]];
    case LocalCatalogCopyState::kBootstrapping:
      resp->set_code(PushCatalogChangesResponsePB::BOOTSTRAPPING);
      OpId(0, 0).ToPB(resp->mutable_applied_op_id());
      return Status::OK();
    case LocalCatalogCopyState::kStopped:
      return STATUS(ServiceUnavailable, "The local catalog copy is shutting down");
    case LocalCatalogCopyState::kOpen:
      break;
  }
  if (!status) {
    FillAnswer(PushCatalogChangesResponsePB::GAP, resp);
    return Status::OK();
  }
  // Answered as if applied after the equal push it waited for: OK when that push took the copy
  // past it, or it starts at the position; GAP when it no longer starts at the position.
  const auto& from_op_id = std::get<0>(key);
  const auto& to_op_id = std::get<1>(key);
  FillAnswer(
      to_op_id.index < applied_op_id_.index || from_op_id == applied_op_id_
          ? PushCatalogChangesResponsePB::OK
          : PushCatalogChangesResponsePB::GAP,
      resp);
  return Status::OK();
}

Status LocalCatalogCopy::SubmitToApplier(
    std::function<Status()> task, std::shared_ptr<ApplyWait> wait) {
  auto answerer = std::make_shared<ApplyAnswerer>(
      wait ? std::function<void(const Status&)>([wait](const Status& status) { wait->Set(status); })
           : std::function<void(const Status&)>());
  return apply_token_->SubmitFunc([this, task = std::move(task), answerer] {
    PauseWhile(FLAGS_TEST_local_catalog_pause_applier, "applier");
    answerer->Answer(task());
  });
}

void LocalCatalogCopy::FillAnswer(
    PushCatalogChangesResponsePB::Code code, PushCatalogChangesResponsePB* resp) {
  applied_op_id_.ToPB(resp->mutable_applied_op_id());
  if (safe_time_.is_valid()) {
    resp->set_safe_time(safe_time_.ToUint64());
  }
  resp->set_code(code);
}

void LocalCatalogCopy::SetSafeTime(HybridTime safe_time) {
  safe_time_ = safe_time;
  metrics_->safe_time_micros->set_value(
      safe_time.is_valid() ? safe_time.GetPhysicalValueMicros() : 0);
}

void LocalCatalogCopy::NotifyAll() {
  stop_cv_.notify_all();
  safe_time_cv_.notify_all();
}

// NO_THREAD_SAFETY_ANALYSIS: uses unique_lock with explicit unlock/relock, which the analysis
// does not track correctly.
Status LocalCatalogCopy::ApplyPushOnApplier(
    const PushCatalogChangesRequestPB& req, PushCatalogChangesResponsePB* resp)
    NO_THREAD_SAFETY_ANALYSIS {
  std::unique_lock lock(mutex_);
  switch (state_) {
    case LocalCatalogCopyState::kAbsent: [[fallthrough]];
    case LocalCatalogCopyState::kBootstrapping:
      resp->set_code(PushCatalogChangesResponsePB::BOOTSTRAPPING);
      OpId(0, 0).ToPB(resp->mutable_applied_op_id());
      return Status::OK();
    case LocalCatalogCopyState::kStopped:
      return STATUS(ServiceUnavailable, "The local catalog copy is shutting down");
    case LocalCatalogCopyState::kOpen:
      break;
  }

  const auto to_op_id = OpId::FromPB(req.to_op_id());
  const auto from_op_id = OpId::FromPB(req.from_op_id());

  // A batch whose to_op_id is strictly behind the copy's position carries no new data; return OK.
  // When to_op_id == applied_op_id_ the master may be sending a safe-time-only empty batch;
  // fall through to the apply path so safe_time_ advances.
  if (to_op_id.index < applied_op_id_.index) {
    FillAnswer(PushCatalogChangesResponsePB::OK, resp);
    return Status::OK();
  }

  // Batches are applied one at a time, so one that does not start at the position was overtaken,
  // or was built from a position the copy has not reached.
  if (from_op_id != applied_op_id_) {
    // A batch that ends at the position carries only entries the copy holds, so its safe time
    // holds for the copy.
    bool advanced = false;
    if (to_op_id == applied_op_id_ && req.has_safe_time()) {
      const auto batch_safe_time = HybridTime(req.safe_time());
      if (!safe_time_.is_valid() || batch_safe_time > safe_time_) {
        SetSafeTime(batch_safe_time);
        advanced = true;
      }
    }
    FillAnswer(PushCatalogChangesResponsePB::GAP, resp);
    if (advanced) {
      lock.unlock();
      safe_time_cv_.notify_all();
    }
    return Status::OK();
  }

  // After re-locking the position is verified unchanged: if a reseed completed mid-apply,
  // ThreadMain would have reset applied_op_id_ to OpId(), and the batch, written to the abandoned
  // peer, must not advance it.
  const auto snapshot_applied = applied_op_id_;
  auto peer = peer_;
  lock.unlock();

  auto apply_status = ApplyBatch(req, peer);

  lock.lock();
  if (!apply_status.ok()) {
    metrics_->apply_errors->Increment();
    return apply_status;
  }

  if (state_ != LocalCatalogCopyState::kOpen || applied_op_id_ != snapshot_applied) {
    return STATUS(ServiceUnavailable, "The local catalog copy is no longer open");
  }

  if (req.records_size() > 0) {
    metrics_->apply_batches->Increment();
  }
  applied_op_id_ = to_op_id;
  if (req.has_safe_time()) {
    const auto batch_safe_time = HybridTime(req.safe_time());
    if (!safe_time_.is_valid() || batch_safe_time > safe_time_) {
      SetSafeTime(batch_safe_time);
    }
    const auto now_us = server_->Clock()->Now().GetPhysicalValueMicros();
    const auto safe_time_us = safe_time_.GetPhysicalValueMicros();
    const uint64_t lag_ms = now_us > safe_time_us ? (now_us - safe_time_us) / 1000 : 0;
    metrics_->apply_safe_time_lag_ms->set_value(lag_ms);
  }
  FillAnswer(PushCatalogChangesResponsePB::OK, resp);
  lock.unlock();
  safe_time_cv_.notify_all();
  return Status::OK();
}

// NO_THREAD_SAFETY_ANALYSIS: the wait uses std::unique_lock, which the analysis does not track.
LocalCatalogGateResult LocalCatalogCopy::GateRelease(
    HybridTime min_safe_time, const std::string& pages, CoarseTimePoint deadline)
    NO_THREAD_SAFETY_ANALYSIS {
  auto reached = [this, min_safe_time]() REQUIRES(mutex_) {
    return safe_time_.is_valid() && safe_time_ >= min_safe_time;
  };
  {
    std::lock_guard lock(mutex_);
    // TODO: a copy that is not open passes the gate; once reads come from the copy, it must not
    // serve reads below the release's min_safe_time.
    if (state_ != LocalCatalogCopyState::kOpen) {
      return LocalCatalogGateResult::kPass;
    }
    if (reached()) {
      return LocalCatalogGateResult::kPass;
    }
  }

  if (!pages.empty()) {
    auto payload = std::make_unique<ReleasePayload>();
    auto& changes = payload->changes;
    if (!changes.ParseFromString(pages)) {
      LOG_WITH_PREFIX(WARNING) << "Cannot parse the system catalog pages of an object lock release";
    } else if (changes.pages_size() > 0) {
      // A retried release carries pages from the position the master last learned. While the
      // copy has not moved, they repeat pages already queued, unless a later certificate let them
      // reach further.
      const auto& last = changes.pages(changes.pages_size() - 1);
      QueuedReleasePages entry {
        .id = 0,
        .from = OpId::FromPB(changes.pages(0).from_op_id()),
        .to = OpId::FromPB(last.to_op_id()),
        .safe_time = last.has_safe_time() ? HybridTime(last.safe_time()) : HybridTime::kInvalid,
        .superseded = false,
        .payload = nullptr,
      };
      bool covered = false;
      uint64_t id = 0;
      {
        std::lock_guard lock(mutex_);
        // A stale leader's reseed must not discard a copy that pages from a newer leader caught up.
        for (const auto& page : changes.pages()) {
          if (page.has_leader_term() && page.leader_term() > newest_seen_leader_term_) {
            newest_seen_leader_term_ = page.leader_term();
          }
        }
        for (const auto& queued : queued_release_pages_) {
          if (!queued.superseded && queued.from == entry.from &&
              queued.to.index >= entry.to.index &&
              (!entry.safe_time.is_valid() ||
               (queued.safe_time.is_valid() && queued.safe_time >= entry.safe_time))) {
            covered = true;
            break;
          }
        }
        if (!covered) {
          for (auto& queued : queued_release_pages_) {
            if (queued.from == entry.from) {
              queued.superseded = true;
              queued.payload.reset();
            }
          }
          id = entry.id = ++next_release_pages_id_;
          if (FLAGS_TEST_local_catalog_record_queued_release_pages) {
            TEST_queued_release_pages_.emplace_back(changes.pages_size(), pages.size());
          }
          payload->consumption =
              ScopedTrackedConsumption(queued_changes_mem_tracker_, pages.size());
          entry.payload = std::move(payload);
          queued_release_pages_.push_back(std::move(entry));
        }
      }
      if (!covered) {
        auto dequeue = std::make_shared<RunOnDestroy>([this, id] {
          std::lock_guard lock(mutex_);
          std::erase_if(queued_release_pages_, [id](const auto& queued) {
            return queued.id == id;
          });
        });
        // Not waited for here: the wait below is on the safe time, which a push can also advance.
        auto apply = [this, dequeue, id]() -> Status {
          std::unique_ptr<ReleasePayload> payload;
          {
            std::lock_guard lock(mutex_);
            auto it = std::find_if(
                queued_release_pages_.begin(), queued_release_pages_.end(),
                [id](const auto& queued) { return queued.id == id; });
            if (it == queued_release_pages_.end() || it->superseded || !it->payload) {
              return Status::OK();
            }
            payload = std::move(it->payload);
          }
          for (const auto& page : payload->changes.pages()) {
            PushCatalogChangesResponsePB resp;
            auto status = ApplyPushOnApplier(page, &resp);
            if (!status.ok()) {
              LOG_WITH_PREFIX(WARNING)
                  << "Cannot apply the system catalog page of a release from "
                  << OpId::FromPB(page.from_op_id()) << " to " << OpId::FromPB(page.to_op_id())
                  << ": " << status;
              return status;
            }
          }
          return Status::OK();
        };
        auto status = SubmitToApplier(std::move(apply), /* wait= */ nullptr);
        WARN_NOT_OK(status, LogPrefix() + "Cannot queue the system catalog pages of a release");
      }
    }
  }

  const auto wait_deadline = std::min(
      PushWaitDeadline(deadline),
      CoarseMonoClock::Now() + FLAGS_local_catalog_release_apply_wait_ms * 1ms);
  std::unique_lock lock(mutex_);
  safe_time_cv_.wait_until(lock, wait_deadline, [this, &reached]() NO_THREAD_SAFETY_ANALYSIS {
    return state_ != LocalCatalogCopyState::kOpen || reached();
  });
  if (state_ != LocalCatalogCopyState::kOpen) {
    return LocalCatalogGateResult::kPass;
  }
  if (reached()) {
    return LocalCatalogGateResult::kPass;
  }
  metrics_->release_behind->Increment();
  VLOG_WITH_PREFIX(1) << "Copy at " << applied_op_id_ << " with safe time " << safe_time_
                      << " is behind a release at " << min_safe_time;
  return LocalCatalogGateResult::kBehind;
}

std::optional<std::pair<OpId, HybridTime>> LocalCatalogCopy::OpenPosition() const {
  std::lock_guard lock(mutex_);
  if (state_ != LocalCatalogCopyState::kOpen) {
    return std::nullopt;
  }
  return std::make_pair(applied_op_id_, safe_time_);
}

std::vector<std::pair<int, size_t>> LocalCatalogCopy::TEST_queued_release_pages() const {
  std::lock_guard lock(mutex_);
  return TEST_queued_release_pages_;
}

LocalCatalogCopyState LocalCatalogCopy::state() const {
  std::lock_guard lock(mutex_);
  return state_;
}

OpId LocalCatalogCopy::applied_op_id() const {
  std::lock_guard lock(mutex_);
  return applied_op_id_;
}

HybridTime LocalCatalogCopy::safe_time() const {
  std::lock_guard lock(mutex_);
  return safe_time_;
}

tablet::TabletPeerPtr LocalCatalogCopy::TEST_tablet_peer() const {
  std::lock_guard lock(mutex_);
  return peer_;
}

Result<std::pair<std::vector<std::string>, HybridTime>> LocalCatalogCopy::TEST_ReadCopyRows(
    const std::string& table_id) const {
  tablet::TabletPeerPtr peer;
  HybridTime read_time;
  {
    std::lock_guard lock(mutex_);
    SCHECK_EQ(
        state_, LocalCatalogCopyState::kOpen, IllegalState, "The local catalog copy is not open");
    SCHECK(safe_time_.is_valid(), IllegalState, "The local catalog copy has no safe time");
    peer = peer_;
    read_time = safe_time_;
  }
  auto tablet = VERIFY_RESULT(peer->shared_tablet());
  RETURN_NOT_OK(tablet->SafeTime(
      tablet::RequireLease::kFalse, read_time,
      CoarseMonoClock::Now() + MasterRpcTimeout().ToSteadyDuration()));
  auto table_info = VERIFY_RESULT(tablet->metadata()->GetTableInfo(table_id));
  const auto& schema = table_info->schema();
  dockv::ReaderProjection projection(schema);
  auto iter = VERIFY_RESULT(tablet->NewRowIterator(
      projection, ReadHybridTime::SingleTime(read_time), table_id));
  std::vector<std::string> rows;
  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    std::string text;
    for (size_t i = 0; i != schema.num_columns(); ++i) {
      const auto& column = schema.column(i);
      auto value = row.GetValue(schema.column_id(i));
      if (!text.empty()) {
        text += ", ";
      }
      text += column.name() + "=" + (value ? value->get().ShortDebugString() : "null");
    }
    rows.push_back(std::move(text));
  }
  return std::make_pair(std::move(rows), read_time);
}

std::string LocalCatalogCopy::LogPrefix() const {
  return Format(
      "T $0 P $1 [local catalog copy]: ", kLocalCatalogTabletId, server_->permanent_uuid());
}

void LocalCatalogCopy::SetState(LocalCatalogCopyState state) {
  {
    std::lock_guard lock(mutex_);
    if (state_ == LocalCatalogCopyState::kStopped) {
      return;
    }
    state_ = state;
    metrics_->state->set_value(static_cast<int64_t>(state));
  }
  safe_time_cv_.notify_all();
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
    if (!status.ok()) {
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
      continue;
    }

    LOG_WITH_PREFIX(INFO) << "Local catalog copy is open at " << applied_op_id();
    backoff = kInitialBackoff;

    // Wait in kOpen until stopped or reseeded.
    {
      std::unique_lock lock(mutex_);
      stop_cv_.wait(lock, [this]() NO_THREAD_SAFETY_ANALYSIS { return Stopping() || reseed_; });
    }
    if (Stopping()) {
      break;
    }

    // Reseed: state_ is already kBootstrapping (set by HandlePush under lock).
    LOG_WITH_PREFIX(INFO) << "Reseeding local catalog copy";
    tablet::TabletPeerPtr old_peer;
    {
      std::lock_guard lock(mutex_);
      reseed_ = false;
      old_peer = std::move(peer_);
      applied_op_id_ = OpId();
      SetSafeTime(HybridTime::kInvalid);
      // newest_seen_leader_term_ is intentionally kept: a reseed never lowers the
      // high-water mark, so a delayed reseed from the same stale leader cannot
      // re-trigger a reseed after the new bootstrap completes.
    }
    if (old_peer) {
      if (old_peer->StartShutdown(
              tablet::DisableFlushOnShutdown::kFalse, tablet::AbortOps::kTrue)) {
        old_peer->CompleteShutdown();
      }
    }
    // Loop back: DoBootstrapAndOpen calls OpenOrCreateLocalCatalogTablet which
    // deletes and re-downloads the tablet.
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
    SetSafeTime(HybridTime::kInvalid);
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

Status LocalCatalogCopy::ApplyBatch(
    const PushCatalogChangesRequestPB& req, const tablet::TabletPeerPtr& peer) {
  if (PREDICT_FALSE(FLAGS_TEST_local_catalog_inject_apply_error)) {
    return STATUS(InternalError, "Injected apply error for testing");
  }
  PauseWhile(FLAGS_TEST_local_catalog_pause_apply, "in apply");
  return ApplyRecords(req.records(), peer);
}

Status LocalCatalogCopy::ApplyRecords(
    const google::protobuf::RepeatedPtrField<cdc::CDCRecordPB>& records,
    const tablet::TabletPeerPtr& peer) {
  std::unique_ptr<XClusterWriteInterface> write_strategy;
  ResetWriteInterface(&write_strategy);

  auto flush_pending = [&]() -> Status {
    while (auto write_request = write_strategy->FetchNextRequest()) {
      RETURN_NOT_OK(WriteBatchToLocalTablet(write_request, peer));
    }
    return Status::OK();
  };

  for (const auto& record : records) {
    switch (record.operation()) {
      case cdc::CDCRecordPB::WRITE:
      case cdc::CDCRecordPB::DELETE:
      case cdc::CDCRecordPB::APPLY: {
        const ProcessRecordInfo info{
            .tablet_id = kLocalCatalogTabletId,
            .schema_versions_map = {},
            .colocation_id = kColocationIdNotSet,
        };
        RETURN_NOT_OK(write_strategy->ProcessRecord(info, record));
        break;
      }
      case cdc::CDCRecordPB::CHANGE_METADATA: {
        // Flush buffered writes before applying the schema change.
        RETURN_NOT_OK(flush_pending());
        ResetWriteInterface(&write_strategy);
        RETURN_NOT_OK(ApplyChangeMetadataRecord(record, peer));
        break;
      }
      case cdc::CDCRecordPB::SPLIT_OP:
        return STATUS(IllegalState, "SPLIT_OP in system catalog push");
      default:
        return STATUS_FORMAT(
            IllegalState, "Unexpected CDC op type $0 in system catalog push",
            record.operation());
    }
  }

  RETURN_NOT_OK(flush_pending());
  return Status::OK();
}

Status LocalCatalogCopy::WriteBatchToLocalTablet(
    const std::shared_ptr<WriteRequestMsg>& write_request, const tablet::TabletPeerPtr& peer) {
  auto tablet = VERIFY_RESULT(peer->shared_tablet());
  auto response = rpc::MakeSharedMessage<WriteResponseMsg>();
  auto query = std::make_unique<tablet::WriteQuery>(
      peer->LeaderTerm(),
      CoarseMonoClock::Now() +
          std::chrono::milliseconds(FLAGS_local_catalog_apply_write_timeout_ms),
      peer.get(), tablet, nullptr, response.get());
  query->set_client_request(std::cref(*write_request));
  Synchronizer sync;
  query->set_callback(sync.AsStdStatusCallback());
  peer->WriteAsync(std::move(query));
  RETURN_NOT_OK(sync.Wait());
  if (response->has_error()) {
    return StatusFromPB(response->error().status());
  }
  return Status::OK();
}

Status LocalCatalogCopy::ApplyChangeMetadataRecord(
    const cdc::CDCRecordPB& record, const tablet::TabletPeerPtr& peer) {
  auto tablet = VERIFY_RESULT(peer->shared_tablet());
  const auto leader_term = peer->LeaderTerm();
  auto operation =
      std::make_unique<tablet::ChangeMetadataOperation>(tablet, peer->log());
  auto* request = operation->AllocateRequest(record.change_metadata_request());
  // AllocateRequest overrides use_mvcc with FLAGS_change_metadata_use_mvcc; restore the
  // master's decision so the copy mirrors the master's behavior exactly.
  request->set_use_mvcc(record.change_metadata_request().use_mvcc());
  request->dup_tablet_id(kLocalCatalogTabletId);
  Synchronizer synchronizer;
  operation->set_completion_callback(synchronizer.AsStdStatusCallback());
  peer->Submit(std::move(operation), leader_term);
  return synchronizer.Wait();
}

}  // namespace yb::tserver
