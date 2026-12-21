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

#include "yb/master/sys_catalog_pusher.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <utility>

#include <google/protobuf/io/coded_stream.h>

#include "yb/cdc/cdc_error.h"
#include "yb/cdc/cdc_producer.h"
#include "yb/cdc/xrepl_stream_metadata.h"

#include "yb/common/common_flags.h"
#include "yb/common/ysql_operation_lease.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus.messages.h"
#include "yb/consensus/log_cache.h"
#include "yb/consensus/raft_consensus.h"
#include "yb/consensus/replicate_msgs_holder.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/object_lock_info_manager.h"
#include "yb/master/ts_descriptor.h"

#include "yb/rpc/outbound_call.h"
#include "yb/rpc/rpc_controller.h"

#include "yb/server/clock.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tserver/backup.pb.h"
#include "yb/tserver/local_catalog.proxy.h"

#include "yb/util/flag_validators.h"
#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/metrics.h"
#include "yb/util/monotime.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/thread.h"
#include "yb/util/unique_lock.h"

using namespace std::literals;
using namespace yb::size_literals;

DEFINE_RUNTIME_int32(local_catalog_push_interval_ms, 60000,
    "How often the master leader pushes the system catalog changes to the tserver copies of the "
    "catalog. A push is skipped when the system catalog WAL has not moved and every copy was "
    "caught up by the last push.");
DEFINE_validator(local_catalog_push_interval_ms, FLAG_GT_VALUE_VALIDATOR(0));

DEFINE_RUNTIME_int32(local_catalog_push_max_inflight_rpcs, 64,
    "Maximum number of push RPCs to the tserver copies of the catalog in flight at once. Further "
    "tservers wait for a free slot in arrival order.");
DEFINE_validator(local_catalog_push_max_inflight_rpcs, FLAG_GT_VALUE_VALIDATOR(0));

DEFINE_test_flag(int32, local_catalog_push_delay_before_term_check_ms, 0,
    "Delay each system catalog push cycle by this many milliseconds after it resolves intents and "
    "before it checks that the leader term has not changed.");

DEFINE_test_flag(int32, local_catalog_push_delay_before_send_ms, 0,
    "Delay each system catalog push cycle by this many milliseconds after it checks the leader "
    "term and before it sends to the tservers.");
DEFINE_test_flag(bool, local_catalog_push_fail_batch_build, false,
    "Have every build of a system catalog push batch fail.");

DEFINE_RUNTIME_uint32(local_catalog_push_page_bytes, 1024 * 1024,
    "Size of the change records at which the master seals a page of system catalog changes for "
    "the tserver copies of the catalog.");
DEFINE_validator(local_catalog_push_page_bytes, FLAG_GT_VALUE_VALIDATOR(0));

DEFINE_RUNTIME_uint32(local_catalog_release_inline_max_bytes, 4 * 1024 * 1024,
    "The most change pages, in bytes, that an object lock release carries to one tserver's copy "
    "of the system catalog. A copy that needs more answers the release that it is behind and is "
    "caught up by a push cycle.");

DEFINE_test_flag(bool, local_catalog_fail_release_certify, false,
    "Fail every certification of a safe time for object lock releases.");

DECLARE_uint64(rpc_max_message_size);

METRIC_DECLARE_entity(cluster);

METRIC_DEFINE_gauge_uint64(cluster, local_catalog_push_safe_time_lag_ms,
    "Local catalog push safe time lag", yb::MetricUnit::kMilliseconds,
    "Time since the safe time of the last push cycle that caught up every tserver copy of the "
    "catalog. 0 when the last timed push cycle found nothing to push, or on a master that is not "
    "the leader.");
METRIC_DEFINE_gauge_uint64(cluster, local_catalog_push_max_target_lag_ops,
    "Local catalog push max copy lag", yb::MetricUnit::kEntries,
    "WAL entries between the end of the last push cycle and the tserver copy furthest behind it, "
    "among the copies that have answered with a position.");
METRIC_DEFINE_gauge_uint64(cluster, local_catalog_push_targets,
    "Local catalog push targets", yb::MetricUnit::kUnits,
    "Tservers holding a YSQL operation lease in the last push cycle.");
METRIC_DEFINE_gauge_uint64(cluster, local_catalog_push_targets_caught_up,
    "Local catalog push targets caught up", yb::MetricUnit::kUnits,
    "Tservers whose copy of the catalog reached the end and safe time of the last push cycle.");
METRIC_DEFINE_gauge_uint64(cluster, local_catalog_push_targets_without_copy,
    "Local catalog push targets without a copy", yb::MetricUnit::kUnits,
    "Tservers in the last push cycle that keep no copy of the catalog.");
METRIC_DEFINE_gauge_uint64(cluster, local_catalog_push_targets_bootstrapping,
    "Local catalog push targets bootstrapping", yb::MetricUnit::kUnits,
    "Tservers in the last push cycle whose copy of the catalog is being built.");

METRIC_DEFINE_counter(cluster, local_catalog_push_cycles,
    "Local catalog push cycles", yb::MetricUnit::kOperations,
    "Push cycles that certified a safe time.");
METRIC_DEFINE_counter(cluster, local_catalog_push_cycles_skipped,
    "Local catalog push cycles skipped", yb::MetricUnit::kOperations,
    "Timed push cycles skipped because the system catalog WAL had not moved and every copy was "
    "caught up.");
METRIC_DEFINE_counter(cluster, local_catalog_push_cycle_failures,
    "Local catalog push cycle failures", yb::MetricUnit::kOperations,
    "Push cycles that failed.");
METRIC_DEFINE_counter(cluster, local_catalog_push_rpcs,
    "Local catalog push RPCs", yb::MetricUnit::kRequests,
    "Push RPCs sent to the tserver copies of the catalog.");
METRIC_DEFINE_counter(cluster, local_catalog_push_rpc_failures,
    "Local catalog push RPC failures", yb::MetricUnit::kRequests,
    "Pushes to a tserver that had no proxy or whose RPC failed.");
METRIC_DEFINE_counter(cluster, local_catalog_push_reseeds,
    "Local catalog push reseeds", yb::MetricUnit::kRequests,
    "Pushes telling a tserver copy of the catalog that it must be rebuilt.");
METRIC_DEFINE_counter(cluster, local_catalog_push_stalls,
    "Local catalog push stalls", yb::MetricUnit::kRequests,
    "Push answers in which the copy made no progress, other than answers to a reseed.");
METRIC_DEFINE_counter(cluster, local_catalog_push_bytes,
    "Local catalog push bytes", yb::MetricUnit::kBytes,
    "Bytes of push requests sent to the tserver copies of the catalog.");
METRIC_DEFINE_counter(cluster, local_catalog_push_records,
    "Local catalog push records", yb::MetricUnit::kEntries,
    "Change records sent to the tserver copies of the catalog.");

METRIC_DEFINE_counter(cluster, local_catalog_release_certifications,
    "Local catalog release certifications", yb::MetricUnit::kOperations,
    "Certifications of a safe time that object lock releases are gated on. Releases that arrive "
    "while one runs share the next.");
METRIC_DEFINE_counter(cluster, local_catalog_release_ungated,
    "Local catalog ungated releases", yb::MetricUnit::kRequests,
    "Object lock releases with catalog versions sent without a gate on the tserver copies of the "
    "catalog, because the YSQL lease or invalidation messages are off.");
METRIC_DEFINE_counter(cluster, local_catalog_release_certify_failures,
    "Local catalog release certify failures", yb::MetricUnit::kOperations,
    "Certifications for object lock releases that failed. Their releases send nothing and are "
    "retried.");

METRIC_DEFINE_event_stats(cluster, local_catalog_push_cycle_duration,
    "Local catalog push cycle duration", yb::MetricUnit::kMicroseconds,
    "Duration of a push cycle that certified a safe time.");
METRIC_DEFINE_event_stats(cluster, local_catalog_push_resolve_intents_wait,
    "Local catalog push resolve intents wait", yb::MetricUnit::kMicroseconds,
    "Time a push cycle waited for the catalog transactions committed at or before its safe time "
    "to be applied.");
METRIC_DEFINE_event_stats(cluster, local_catalog_push_batch_bytes,
    "Local catalog push batch size", yb::MetricUnit::kBytes,
    "Size of each push request built.");

namespace yb::master {

namespace {

using tserver::PushCatalogChangesResponsePB;

// A target that, this many times in one cycle, answers without progress is left for the next cycle.
constexpr int kMaxStallsPerCycle = 3;

// How often a cycle waiting for the safe time or for intents to resolve checks for shutdown.
constexpr auto kShutdownCheckInterval = 1s;

// How soon the pusher thread runs another cycle after one fails, when the push interval is longer.
constexpr std::chrono::milliseconds kFailedCycleRetryInterval = 1s;

// How long BuildBatch waits between retries when the log cache is over its memory limit.
constexpr auto kCommitWaitInterval = 10ms;

Status ShutdownStatus() {
  return STATUS(ShutdownInProgress, "System catalog pusher is shutting down");
}

bool IsMethodMissing(const Status& status) {
  const auto rpc_error = rpc::RpcError(status);
  return rpc_error == rpc::ErrorStatusPB::ERROR_NO_SUCH_METHOD ||
         rpc_error == rpc::ErrorStatusPB::ERROR_NO_SUCH_SERVICE;
}

// The leader state of this master, from one read.
struct ObservedLeader {
  // The leader term while this master is the leader and ready, kUnknownTerm otherwise.
  int64_t term;
  // This master is the leader but cannot act as one for now: it has no leader lease, an old
  // leader may still hold one, or, newly elected, its first entry is not committed yet.
  bool lease_lapsed;

  // The term to record for this master: the leader term, or, while the lease is lapsed, the term
  // last recorded.
  int64_t TermToRecord(int64_t last_term) const {
    return lease_lapsed ? last_term : term;
  }
};

ObservedLeader ObserveLeader(const consensus::Consensus& consensus) {
  const auto state = consensus.GetLeaderState();
  return ObservedLeader {
    .term = state.term,
    .lease_lapsed = state.status != consensus::LeaderStatus::NOT_LEADER &&
                    state.status != consensus::LeaderStatus::LEADER_AND_READY,
  };
}

Status LeaseLapsedStatus() {
  return STATUS(TryAgain, "System catalog leader has no leader lease");
}

// The bytes a page takes in a LocalCatalogChangesPB: its tag and length, then its body.
size_t EncodedPageBytes(const tserver::PushCatalogChangesRequestPB& page) {
  const auto bytes = page.ByteSizeLong();
  return 1 + google::protobuf::io::CodedOutputStream::VarintSize64(bytes) + bytes;
}

tserver::PushCatalogChangesRequestPB NewBatch(const OpId& from, int64_t leader_term) {
  tserver::PushCatalogChangesRequestPB batch;
  from.ToPB(batch.mutable_from_op_id());
  from.ToPB(batch.mutable_to_op_id());
  batch.set_leader_term(leader_term);
  return batch;
}

}  // namespace

class SysCatalogPusherMetrics {
 public:
  SysCatalogPusherMetrics(
      const scoped_refptr<MetricEntity>& entity, const MemTrackerPtr& parent_mem_tracker,
      server::Clock* clock)
      : max_target_lag_ops(METRIC_local_catalog_push_max_target_lag_ops.Instantiate(entity, 0)),
        targets(METRIC_local_catalog_push_targets.Instantiate(entity, 0)),
        targets_caught_up(METRIC_local_catalog_push_targets_caught_up.Instantiate(entity, 0)),
        targets_without_copy(
            METRIC_local_catalog_push_targets_without_copy.Instantiate(entity, 0)),
        targets_bootstrapping(
            METRIC_local_catalog_push_targets_bootstrapping.Instantiate(entity, 0)),
        cycles(METRIC_local_catalog_push_cycles.Instantiate(entity)),
        cycles_skipped(METRIC_local_catalog_push_cycles_skipped.Instantiate(entity)),
        cycle_failures(METRIC_local_catalog_push_cycle_failures.Instantiate(entity)),
        rpcs(METRIC_local_catalog_push_rpcs.Instantiate(entity)),
        rpc_failures(METRIC_local_catalog_push_rpc_failures.Instantiate(entity)),
        reseeds(METRIC_local_catalog_push_reseeds.Instantiate(entity)),
        stalls(METRIC_local_catalog_push_stalls.Instantiate(entity)),
        bytes(METRIC_local_catalog_push_bytes.Instantiate(entity)),
        records(METRIC_local_catalog_push_records.Instantiate(entity)),
        release_certifications(METRIC_local_catalog_release_certifications.Instantiate(entity)),
        release_ungated(METRIC_local_catalog_release_ungated.Instantiate(entity)),
        release_certify_failures(
            METRIC_local_catalog_release_certify_failures.Instantiate(entity)),
        cycle_duration(METRIC_local_catalog_push_cycle_duration.Instantiate(entity)),
        resolve_intents_wait(METRIC_local_catalog_push_resolve_intents_wait.Instantiate(entity)),
        batch_bytes(METRIC_local_catalog_push_batch_bytes.Instantiate(entity)),
        mem_tracker(MemTracker::FindOrCreateTracker("SysCatalogPusher", parent_mem_tracker)),
        clock_(clock) {
    METRIC_local_catalog_push_safe_time_lag_ms.InstantiateFunctionGauge(
        entity, Bind(&SysCatalogPusherMetrics::SafeTimeLagMs, Unretained(this)))
        ->AutoDetach(&detacher_);
  }

  void LeaderChanged(bool is_leader) {
    caught_up_at_ = is_leader ? NowMicros() : 0;
    idle_ = false;
    max_target_lag_ops->set_value(0);
    targets->set_value(0);
    targets_caught_up->set_value(0);
    targets_without_copy->set_value(0);
    targets_bootstrapping->set_value(0);
  }

  // A cycle was not skipped, so the copies may lag until a cycle catches them all up.
  void NotSkipped() { idle_ = false; }

  // Every copy reached the given safe time.
  void CaughtUpAll(HybridTime safe_time) { caught_up_at_ = safe_time.GetPhysicalValueMicros(); }

  // A timed cycle found the WAL unchanged and every copy caught up, so the copies are current as
  // of now.
  void Skipped() {
    caught_up_at_ = NowMicros();
    idle_ = true;
    IncrementCounter(cycles_skipped);
  }

  const scoped_refptr<AtomicGauge<uint64_t>> max_target_lag_ops;
  const scoped_refptr<AtomicGauge<uint64_t>> targets;
  const scoped_refptr<AtomicGauge<uint64_t>> targets_caught_up;
  const scoped_refptr<AtomicGauge<uint64_t>> targets_without_copy;
  const scoped_refptr<AtomicGauge<uint64_t>> targets_bootstrapping;
  const CounterPtr cycles;
  const CounterPtr cycles_skipped;
  const CounterPtr cycle_failures;
  const CounterPtr rpcs;
  const CounterPtr rpc_failures;
  const CounterPtr reseeds;
  const CounterPtr stalls;
  const CounterPtr bytes;
  const CounterPtr records;
  const CounterPtr release_certifications;
  const CounterPtr release_ungated;
  const CounterPtr release_certify_failures;
  const EventStatsPtr cycle_duration;
  const EventStatsPtr resolve_intents_wait;
  const EventStatsPtr batch_bytes;
  const MemTrackerPtr mem_tracker;

 private:
  MicrosTime NowMicros() const { return clock_->Now().GetPhysicalValueMicros(); }

  uint64_t SafeTimeLagMs() const {
    const MicrosTime since = caught_up_at_;
    if (since == 0 || idle_) {
      return 0;
    }
    const auto now = NowMicros();
    return now > since ? (now - since) / 1000 : 0;
  }

  server::Clock* const clock_;
  // 0 when this master is not the leader.
  std::atomic<MicrosTime> caught_up_at_{0};
  std::atomic<bool> idle_{false};
  std::shared_ptr<void> detacher_;
};

std::shared_ptr<SysCatalogPusherMetrics> CreateSysCatalogPusherMetrics(
    const scoped_refptr<MetricEntity>& metric_entity, const MemTrackerPtr& parent_mem_tracker,
    server::Clock* clock) {
  return std::make_shared<SysCatalogPusherMetrics>(metric_entity, parent_mem_tracker, clock);
}

struct SysCatalogPusher::Inbox {
  struct Answer {
    std::string ts_uuid;
    Status status;
    PushCatalogChangesResponsePB resp;
  };

  std::mutex mutex;
  std::condition_variable cv;
  std::deque<Answer> answers GUARDED_BY(mutex);
  bool closing GUARDED_BY(mutex) = false;

  void Add(Answer answer) {
    {
      std::lock_guard lock(mutex);
      // Answers to pushes still in flight at shutdown arrive after Close() and are not taken.
      if (closing) {
        return;
      }
      answers.push_back(std::move(answer));
    }
    cv.notify_all();
  }

  // Returns the next answer, or nullopt when shutting down.
  std::optional<Answer> Take() {
    UniqueLock lock(mutex);
    cv.wait(GetLockForCondition(lock), [this]() REQUIRES(mutex) {
      return closing || !answers.empty();
    });
    if (closing) {
      return std::nullopt;
    }
    auto answer = std::move(answers.front());
    answers.pop_front();
    return answer;
  }

  void Close() {
    {
      std::lock_guard lock(mutex);
      closing = true;
    }
    cv.notify_all();
  }
};

// A batch is charged to the memory tracker once, at its serialized size. The serialized copy that
// each push RPC holds while in flight is not charged.
struct SysCatalogPusher::Batch {
  tserver::PushCatalogChangesRequestPB request;
  size_t bytes;
  ScopedTrackedConsumption consumption;
};

struct SysCatalogPusher::CertifyRequest {
  HybridTime min_safe_time;
  ReleaseCertificateCallback callback;
};

struct SysCatalogPusher::BuiltPages {
  std::vector<tserver::PushCatalogChangesRequestPB> pages;
  bool reseed = false;
};

struct SysCatalogPusher::CycleState {
  SysCatalogPusherMetrics* metrics;
  int64_t term;
  std::shared_ptr<tablet::TabletPeer> tablet_peer;
  std::shared_ptr<consensus::RaftConsensus> consensus;
  HybridTime safe_time;
  OpId end;
  std::vector<ObjectLockInfoManager::LiveLease> lease_holders;

  // The batches of this cycle by their from_op_id: a target at position P is sent the batch at P.
  // The slot at P lives while a target at P waits to be sent or waits for its answer. Its batch is
  // built when the first target at P is sent, and the targets after it reuse that batch.
  struct Slot {
    int users = 0;
    std::optional<Batch> batch;
  };
  std::map<OpId, Slot> slots;
  std::deque<Target*> waiting;
  int in_flight = 0;
  Status status;

  const Batch* AddBatch(const OpId& from, tserver::PushCatalogChangesRequestPB request) {
    const auto bytes = request.ByteSizeLong();
    IncrementStats(metrics->batch_bytes, bytes);
    return &slots[from].batch.emplace(Batch {
      .request = std::move(request),
      .bytes = bytes,
      .consumption = ScopedTrackedConsumption(metrics->mem_tracker, bytes),
    });
  }

  const Batch* FindBatch(const OpId& from) const {
    auto it = slots.find(from);
    return it != slots.end() && it->second.batch ? &*it->second.batch : nullptr;
  }

  static OpId From(const Target& target, const OpId& end) {
    return target.state.position.value_or(end);
  }

  void Enqueue(Target* target) {
    ++slots[From(*target, end)].users;
    waiting.push_back(target);
  }

  // Called once a target no longer waits for the batch from from.
  void Release(const OpId& from) {
    auto it = slots.find(from);
    DCHECK(it != slots.end()) << from;
    if (--it->second.users == 0) {
      slots.erase(it);
    }
  }
};

// Runs a pusher thread. Throws the Status of a failure to create the thread.
class SysCatalogPusher::RunThread {
 public:
  RunThread(SysCatalogPusher* pusher, const char* name, void (SysCatalogPusher::*run)()) {
    auto status = Thread::Create("catalog manager", name, run, pusher, &thread_);
    if (!status.ok()) {
      throw status;
    }
  }

  ~RunThread() {
    Stop();
  }

  // Waits for the thread to exit. Every caller waits, including one that calls it while another
  // is waiting.
  void Stop() {
    std::lock_guard lock(mutex_);
    if (thread_) {
      CHECK_OK(ThreadJoiner(thread_.get()).Join());
      thread_.reset();
    }
  }

 private:
  std::mutex mutex_;
  scoped_refptr<Thread> thread_ GUARDED_BY(mutex_);
};

SysCatalogPusher::SysCatalogPusher(
    CatalogManager& catalog_manager, std::shared_ptr<SysCatalogPusherMetrics> metrics)
    : catalog_manager_(catalog_manager), metrics_(std::move(metrics)),
      inbox_(std::make_shared<Inbox>()) {}

SysCatalogPusher::~SysCatalogPusher() {
  CompleteShutdown();
}

Status SysCatalogPusher::Start() {
  DCHECK(!thread_);
  try {
    thread_ = std::make_unique<RunThread>(this, "sys_catalog_pusher", &SysCatalogPusher::Run);
    certifier_thread_ = std::make_unique<RunThread>(
        this, "sys_catalog_certifier", &SysCatalogPusher::RunCertifier);
  } catch (const Status& status) {
    return status;
  }
  return Status::OK();
}

void SysCatalogPusher::StartShutdown() {
  {
    std::lock_guard lock(wake_mutex_);
    closing_ = true;
  }
  wake_cv_.notify_all();
  inbox_->Close();
}

void SysCatalogPusher::CompleteShutdown() {
  StartShutdown();
  if (thread_) {
    thread_->Stop();
  }
  if (certifier_thread_) {
    certifier_thread_->Stop();
  }
  // Waits for a cycle that another caller of TEST_RunCycle is running.
  std::lock_guard lock(cycle_mutex_);
  // Until the master starts a new pusher, it reports as a master that is not the leader.
  NoteLeaderTerm(OpId::kUnknownTerm);
}

bool SysCatalogPusher::WaitUnlessClosing(std::chrono::milliseconds timeout) {
  UniqueLock lock(wake_mutex_);
  wake_cv_.wait_for(
      GetLockForCondition(lock), timeout, [this]() REQUIRES(wake_mutex_) { return closing_; });
  return !closing_;
}

void SysCatalogPusher::RequestCycle() {
  {
    std::lock_guard lock(wake_mutex_);
    cycle_requested_ = true;
  }
  wake_cv_.notify_all();
}

void SysCatalogPusher::Run() {
  bool last_cycle_failed = false;
  for (;;) {
    bool requested;
    {
      UniqueLock lock(wake_mutex_);
      const std::chrono::milliseconds interval = FLAGS_local_catalog_push_interval_ms * 1ms;
      wake_cv_.wait_for(
          GetLockForCondition(lock),
          last_cycle_failed ? std::min(interval, kFailedCycleRetryInterval) : interval,
          [this]() REQUIRES(wake_mutex_) { return closing_ || cycle_requested_; });
      if (closing_) {
        return;
      }
      // A request made from here on starts another cycle after this one.
      requested = std::exchange(cycle_requested_, false);
    }
    std::lock_guard lock(cycle_mutex_);
    auto result = DoRunCycle(/* skip_if_wal_unchanged = */ !requested);
    last_cycle_failed = !result.ok();
    if (!result.ok() && !result.status().IsShutdownInProgress() && !result.status().IsTryAgain()) {
      YB_LOG_EVERY_N_SECS(WARNING, 60) << "System catalog push cycle failed: " << result.status();
    }
  }
}

Result<std::optional<SysCatalogPusher::PushCycleResult>> SysCatalogPusher::TEST_RunCycle(
    bool skip_if_wal_unchanged) {
  std::lock_guard lock(cycle_mutex_);
  return DoRunCycle(skip_if_wal_unchanged);
}

struct SysCatalogPusher::CycleLeader {
  std::shared_ptr<tablet::TabletPeer> tablet_peer;
  std::shared_ptr<consensus::RaftConsensus> consensus;
  int64_t term;
  tablet::TabletPtr tablet;
  tablet::TransactionParticipant* participant;
  std::vector<ObjectLockInfoManager::LiveLease> lease_holders;
  // The deadline for deciding whether to skip the cycle and for certifying it.
  CoarseTimePoint deadline;
};

struct SysCatalogPusher::Certificate {
  HybridTime safe_time;
  int64_t end_index;
};

Result<std::optional<SysCatalogPusher::PushCycleResult>> SysCatalogPusher::DoRunCycle(
    bool skip_if_wal_unchanged) {
  const auto cycle_start = MonoTime::Now();
  auto leader = VERIFY_RESULT(PrepareCycle());
  if (!leader) {
    return std::nullopt;
  }
  if (skip_if_wal_unchanged && VERIFY_RESULT(WalUnchangedSinceCaughtUp(*leader))) {
    metrics_->Skipped();
    return std::nullopt;
  }
  metrics_->NotSkipped();
  auto result = CertifyAndPush(std::move(*leader), cycle_start);
  if (result.ok() || result.status().IsShutdownInProgress() || result.status().IsTryAgain()) {
    return result;
  }
  // A cycle cut short by a leader change returns as it would on a master that is not the leader.
  if (RefreshLeaderTerm()) {
    return std::nullopt;
  }
  if (LeaderLeaseLapsed()) {
    return LeaseLapsedStatus();
  }
  IncrementCounter(metrics_->cycle_failures);
  return result;
}

void SysCatalogPusher::NoteLeaderTerm(int64_t term) {
  if (term != leader_term_) {
    // Another leader may have pushed to the copies since this master last heard from them.
    for (auto& [_, target] : targets_) {
      target.state = TargetState();
    }
    last_cycle_caught_up_all_ = false;
    std::lock_guard lock(positions_mutex_);
    positions_.clear();
  }
  const bool was_leader = leader_term_ != OpId::kUnknownTerm;
  const bool is_leader = term != OpId::kUnknownTerm;
  leader_term_ = term;
  if (is_leader != was_leader) {
    metrics_->LeaderChanged(is_leader);
  }
}

bool SysCatalogPusher::RefreshLeaderTerm() {
  auto tablet_peer = catalog_manager_.tablet_peer();
  if (!tablet_peer) {
    return false;
  }
  auto consensus = tablet_peer->GetRaftConsensus();
  if (!consensus.ok()) {
    return false;
  }
  const auto term = ObserveLeader(**consensus).TermToRecord(leader_term_);
  if (term == leader_term_) {
    return false;
  }
  NoteLeaderTerm(term);
  return true;
}

bool SysCatalogPusher::LeaderLeaseLapsed() {
  auto tablet_peer = catalog_manager_.tablet_peer();
  if (!tablet_peer) {
    return false;
  }
  auto consensus = tablet_peer->GetRaftConsensus();
  return consensus.ok() && ObserveLeader(**consensus).lease_lapsed;
}

Result<std::optional<SysCatalogPusher::CycleLeader>> SysCatalogPusher::PrepareCycle() {
  if (!IsYsqlLeaseEnabled() || !FLAGS_ysql_yb_enable_invalidation_messages) {
    NoteLeaderTerm(OpId::kUnknownTerm);
    return std::nullopt;
  }
  auto tablet_peer = catalog_manager_.tablet_peer();
  if (!tablet_peer) {
    NoteLeaderTerm(OpId::kUnknownTerm);
    return std::nullopt;
  }
  auto consensus = VERIFY_RESULT(tablet_peer->GetRaftConsensus());
  const auto observed = ObserveLeader(*consensus);
  NoteLeaderTerm(observed.TermToRecord(leader_term_));
  if (observed.lease_lapsed) {
    metrics_->NotSkipped();
    return LeaseLapsedStatus();
  }
  const auto term = observed.term;
  if (term == OpId::kUnknownTerm) {
    return std::nullopt;
  }
  auto tablet = VERIFY_RESULT(tablet_peer->shared_tablet());
  auto* participant = tablet->transaction_participant();
  if (!participant) {
    return STATUS(IllegalState, "System catalog tablet has no transaction participant");
  }
  // ResolveIntents starts with WaitAllLoaded; this converts that wait into a quicker TryAgain.
  if (!participant->AllTransactionsLoaded()) {
    return STATUS(TryAgain, "System catalog transactions are not loaded yet");
  }
  auto lease_holders = catalog_manager_.object_lock_info_manager()->GetLiveLeases();
  // The address of a replaced tserver now reaches the tserver that replaced it.
  std::erase_if(lease_holders, [](const auto& holder) { return holder.ts->IsReplaced(); });
  return CycleLeader {
    .tablet_peer = std::move(tablet_peer),
    .consensus = std::move(consensus),
    .term = term,
    .tablet = std::move(tablet),
    .participant = participant,
    .lease_holders = std::move(lease_holders),
    .deadline = CoarseMonoClock::Now() + FLAGS_master_ts_rpc_timeout_ms * 1ms,
  };
}

Result<bool> SysCatalogPusher::WalUnchangedSinceCaughtUp(const CycleLeader& leader) {
  // TODO: A target without a copy is pushed again only once the WAL moves or its lease changes,
  // so a copy that appears under the same lease waits for the next catalog write. Have the tserver
  // report that it now keeps a copy.
  if (!last_cycle_caught_up_all_ || !LeaseHoldersAreTargets(leader)) {
    return false;
  }
  const auto index = VERIFY_RESULT(leader.consensus->ReadReplicatedMessagesForXCluster(
      OpId::Max(), leader.deadline, /* fetch_single_entry = */ true)).majority_replicated_index;
  return index == last_end_index_;
}

Status SysCatalogPusher::RetryInSlices(
    CoarseTimePoint deadline, const char* what,
    const std::function<Result<bool>(CoarseTimePoint)>& attempt) {
  for (;;) {
    auto done = attempt(std::min(deadline, CoarseMonoClock::Now() + kShutdownCheckInterval));
    {
      std::lock_guard lock(wake_mutex_);
      if (closing_) {
        return ShutdownStatus();
      }
    }
    if (VERIFY_RESULT(std::move(done))) {
      return Status::OK();
    }
    if (CoarseMonoClock::Now() >= deadline) {
      return STATUS(TimedOut, what);
    }
  }
}

Result<std::optional<SysCatalogPusher::Certificate>> SysCatalogPusher::Certify(
    const CycleLeader& leader) {
  int64_t current_term = OpId::kUnknownTerm;
  bool lease_lapsed = false;
  auto certificate = VERIFY_RESULT(CertifyAt(
      leader.tablet_peer, *leader.consensus, leader.term, HybridTime::kMin, leader.deadline,
      &current_term, &lease_lapsed));
  if (certificate) {
    return certificate;
  }
  NoteLeaderTerm(lease_lapsed ? leader_term_ : current_term);
  if (lease_lapsed) {
    return LeaseLapsedStatus();
  }
  return std::nullopt;
}

Result<std::optional<SysCatalogPusher::Certificate>> SysCatalogPusher::CertifyAt(
    const std::shared_ptr<tablet::TabletPeer>& tablet_peer, consensus::RaftConsensus& consensus,
    int64_t term, HybridTime min_allowed, CoarseTimePoint deadline, int64_t* changed_term,
    bool* lease_lapsed) {
  auto tablet = VERIFY_RESULT(tablet_peer->shared_tablet());
  auto* participant = tablet->transaction_participant();
  if (!participant) {
    return STATUS(IllegalState, "System catalog tablet has no transaction participant");
  }
  HybridTime safe_time;
  RETURN_NOT_OK(RetryInSlices(
      deadline, "No leader safe time for the system catalog",
      [&tablet, min_allowed, &safe_time](CoarseTimePoint slice_deadline) -> Result<bool> {
        auto result = tablet->SafeTime(tablet::RequireLease::kTrue, min_allowed, slice_deadline);
        if (!result.ok()) {
          if (result.status().IsTimedOut()) {
            return false;
          }
          return result.status();
        }
        if (result->is_special()) {
          return false;
        }
        safe_time = *result;
        return true;
      }));
  // Every catalog transaction that committed at or before safe_time has its apply record in the
  // WAL once this returns.
  const auto resolve_start = MonoTime::Now();
  RETURN_NOT_OK(RetryInSlices(
      deadline, "System catalog intents did not resolve",
      [this, participant, safe_time](CoarseTimePoint slice_deadline) -> Result<bool> {
        auto status = participant->ResolveIntents(
            safe_time, slice_deadline, tablet::WaitForApply::kFalse);
        if (status.IsTimedOut()) {
          ++TEST_resolve_intents_timeouts_;
          return false;
        }
        RETURN_NOT_OK(status);
        return true;
      }));
  IncrementStats(
      metrics_->resolve_intents_wait, (MonoTime::Now() - resolve_start).ToMicroseconds());

  // Every entry at or before safe_time is committed: SafeTime advances past an op only once it is
  // committed and applied, and ResolveIntents above waits for APPLYING records to be replicated.
  const auto end_index = consensus.GetLastCommittedOpId().index;
  if (FLAGS_TEST_local_catalog_push_delay_before_term_check_ms > 0) {
    SleepFor(MonoDelta::FromMilliseconds(FLAGS_TEST_local_catalog_push_delay_before_term_check_ms));
  }
  if (const auto observed = ObserveLeader(consensus); observed.term != term) {
    if (changed_term) {
      *changed_term = observed.term;
    }
    if (lease_lapsed) {
      *lease_lapsed = observed.lease_lapsed;
    }
    return std::nullopt;
  }
  return Certificate {
    .safe_time = safe_time,
    .end_index = end_index,
  };
}

bool SysCatalogPusher::GatesReleases() const {
  return IsYsqlLeaseEnabled() && FLAGS_ysql_yb_enable_invalidation_messages;
}

void SysCatalogPusher::NoteUngatedRelease() {
  IncrementCounter(metrics_->release_ungated);
}

void SysCatalogPusher::CertifyForRelease(
    HybridTime min_safe_time, ReleaseCertificateCallback callback) {
  {
    std::lock_guard lock(wake_mutex_);
    if (!closing_) {
      certify_requests_.push_back(CertifyRequest {
        .min_safe_time = min_safe_time,
        .callback = std::move(callback),
      });
      callback = nullptr;
    }
  }
  if (callback) {
    callback(ShutdownStatus());
    return;
  }
  wake_cv_.notify_all();
}

void SysCatalogPusher::RunCertifier() {
  for (;;) {
    std::vector<CertifyRequest> requests;
    bool closing;
    {
      UniqueLock lock(wake_mutex_);
      wake_cv_.wait(GetLockForCondition(lock), [this]() REQUIRES(wake_mutex_) {
        return closing_ || !certify_requests_.empty();
      });
      closing = closing_;
      requests.swap(certify_requests_);
    }
    if (closing) {
      for (auto& request : requests) {
        request.callback(ShutdownStatus());
      }
      return;
    }
    auto min_safe_time = HybridTime::kMin;
    for (const auto& request : requests) {
      min_safe_time = std::max(min_safe_time, request.min_safe_time);
    }
    IncrementCounter(metrics_->release_certifications);
    auto result = CertifyRelease(min_safe_time);
    if (!result.ok()) {
      IncrementCounter(metrics_->release_certify_failures);
      YB_LOG_EVERY_N_SECS(WARNING, 10)
          << "Certification of a safe time for " << requests.size() << " object lock releases "
          << "failed: " << result.status();
      // The cycle records a new leader term, which the certifier does not write.
      RequestCycle();
    }
    for (auto& request : requests) {
      request.callback(result);
    }
  }
}

Result<SysCatalogPusher::ReleaseCertificatePtr> SysCatalogPusher::CertifyRelease(
    HybridTime min_safe_time) {
  if (FLAGS_TEST_local_catalog_fail_release_certify) {
    return STATUS(TryAgain, "Failing the release certification for a test");
  }
  auto tablet_peer = catalog_manager_.tablet_peer();
  if (!tablet_peer) {
    return STATUS(IllegalState, "No system catalog tablet");
  }
  auto consensus = VERIFY_RESULT(tablet_peer->GetRaftConsensus());
  const auto observed = ObserveLeader(*consensus);
  if (observed.lease_lapsed) {
    return LeaseLapsedStatus();
  }
  const auto term = observed.term;
  if (term == OpId::kUnknownTerm) {
    return STATUS(IllegalState, "Not the system catalog leader");
  }
  auto tablet = VERIFY_RESULT(tablet_peer->shared_tablet());
  auto* participant = tablet->transaction_participant();
  if (!participant) {
    return STATUS(IllegalState, "System catalog tablet has no transaction participant");
  }
  if (!participant->AllTransactionsLoaded()) {
    return STATUS(TryAgain, "System catalog transactions are not loaded yet");
  }
  const auto deadline = CoarseMonoClock::Now() + FLAGS_master_ts_rpc_timeout_ms * 1ms;
  auto certificate =
      VERIFY_RESULT(CertifyAt(tablet_peer, *consensus, term, min_safe_time, deadline));
  if (!certificate) {
    return STATUS(IllegalState, "System catalog leader term changed during the certification");
  }
  return std::make_shared<const ReleaseCertificate>(ReleaseCertificate {
    .safe_time = certificate->safe_time,
    .end_index = certificate->end_index,
    .term = term,
    .tablet_peer = std::move(tablet_peer),
    .consensus = std::move(consensus),
  });
}

void SysCatalogPusher::NotePosition(
    const std::string& ts_uuid, uint64_t lease_epoch, int64_t term, const OpId& position,
    HybridTime safe_time) {
  std::lock_guard lock(positions_mutex_);
  auto [it, inserted] = positions_.try_emplace(ts_uuid);
  auto& known = it->second;
  if (!inserted) {
    if (lease_epoch < known.lease_epoch || term < known.term) {
      return;
    }
    // A late answer must not move the position back.
    if (lease_epoch == known.lease_epoch && term == known.term) {
      if (position.index < known.position.index) {
        return;
      }
      if (position.index == known.position.index) {
        if (safe_time.is_valid() &&
            (!known.safe_time.is_valid() || safe_time > known.safe_time)) {
          known.safe_time = safe_time;
        }
        return;
      }
    }
  }
  known = KnownPosition {
    .lease_epoch = lease_epoch,
    .term = term,
    .position = position,
    .safe_time = safe_time,
  };
}

void SysCatalogPusher::ForgetPosition(const std::string& ts_uuid) {
  std::lock_guard lock(positions_mutex_);
  positions_.erase(ts_uuid);
}

void SysCatalogPusher::NoteReleaseAnswer(
    const std::string& ts_uuid, uint64_t lease_epoch, int64_t term, const OpId& position,
    HybridTime safe_time) {
  NotePosition(ts_uuid, lease_epoch, term, position, safe_time);
}

SysCatalogPusher::ReleasePagesPtr SysCatalogPusher::BuildReleasePages(
    const ReleaseCertificate& certificate, const std::string& ts_uuid, uint64_t lease_epoch,
    size_t budget, CoarseTimePoint deadline, ReleasePagesByPosition* built_from) {
  std::optional<OpId> position;
  {
    std::lock_guard lock(positions_mutex_);
    auto it = positions_.find(ts_uuid);
    if (it != positions_.end() && it->second.lease_epoch == lease_epoch &&
        it->second.term == certificate.term) {
      position = it->second.position;
    }
  }
  if (!position || budget == 0) {
    return nullptr;
  }
  if (built_from) {
    auto it = built_from->find(*position);
    if (it == built_from->end()) {
      it = built_from->emplace(
          *position, BuildReleasePagesFrom(certificate, ts_uuid, *position, budget, deadline))
          .first;
    }
    return it->second;
  }
  return BuildReleasePagesFrom(certificate, ts_uuid, *position, budget, deadline);
}

SysCatalogPusher::ReleasePagesPtr SysCatalogPusher::BuildReleasePagesFrom(
    const ReleaseCertificate& certificate, const std::string& ts_uuid, const OpId& position,
    size_t budget, CoarseTimePoint deadline) {
  auto built = BuildPages(
      certificate.tablet_peer, *certificate.consensus, position, certificate.end_index,
      certificate.safe_time, certificate.term, budget, deadline);
  if (!built.ok()) {
    YB_LOG_EVERY_N_SECS(WARNING, 60)
        << "Cannot build the system catalog pages of an object lock release to " << ts_uuid
        << " from " << position << ": " << built.status();
    return nullptr;
  }
  if (built->reseed || built->pages.empty()) {
    return nullptr;
  }
  tserver::LocalCatalogChangesPB changes;
  for (auto& page : built->pages) {
    *changes.add_pages() = std::move(page);
  }
  return std::make_shared<const std::string>(changes.SerializeAsString());
}

Result<std::optional<SysCatalogPusher::PushCycleResult>> SysCatalogPusher::CertifyAndPush(
    CycleLeader leader, MonoTime cycle_start) {
  const auto certificate = VERIFY_RESULT(Certify(leader));
  if (!certificate) {
    return std::nullopt;
  }
  const auto safe_time = certificate->safe_time;
  const auto end_index = certificate->end_index;
  IncrementCounter(metrics_->cycles);
  auto record_duration = ScopeExit([this, cycle_start] {
    IncrementStats(metrics_->cycle_duration, (MonoTime::Now() - cycle_start).ToMicroseconds());
  });
  if (FLAGS_TEST_local_catalog_push_delay_before_send_ms > 0) {
    SleepFor(MonoDelta::FromMilliseconds(FLAGS_TEST_local_catalog_push_delay_before_send_ms));
  }

  CycleState cycle;
  cycle.metrics = metrics_.get();
  cycle.term = leader.term;
  cycle.tablet_peer = std::move(leader.tablet_peer);
  cycle.consensus = std::move(leader.consensus);
  cycle.safe_time = safe_time;
  cycle.end = OpId(OpId::kUnknownTerm, end_index);
  cycle.lease_holders = std::move(leader.lease_holders);
  // end carries no term, so a target at an unknown position answers an empty batch at end with GAP
  // and its own position.
  last_cycle_caught_up_all_ = false;
  RETURN_NOT_OK(SendToTargets(&cycle));
  auto summary = SummarizeTargets(end_index, safe_time);
  UpdateTargetMetrics(summary);
  RETURN_NOT_OK(cycle.status);
  last_end_index_ = end_index;

  // A target that keeps no copy needs no further push until it gets a new lease or the WAL moves.
  last_cycle_caught_up_all_ =
      summary.caught_up_ts_uuids.size() + summary.without_copy == targets_.size();
  if (last_cycle_caught_up_all_) {
    metrics_->CaughtUpAll(safe_time);
  }
  return PushCycleResult {
    .safe_time = safe_time,
    .end_index = end_index,
    .caught_up_ts_uuids = std::move(summary.caught_up_ts_uuids),
  };
}

SysCatalogPusher::TargetSummary SysCatalogPusher::SummarizeTargets(
    int64_t end_index, HybridTime safe_time) {
  TargetSummary summary;
  for (const auto& [uuid, target] : targets_) {
    if (target.IsCaughtUp(end_index, safe_time)) {
      summary.caught_up_ts_uuids.push_back(uuid);
    } else if (target.no_copy) {
      ++summary.without_copy;
    } else if (target.bootstrapping) {
      ++summary.bootstrapping;
    } else if (target.state.position) {
      summary.max_lag = std::max(summary.max_lag, end_index - target.state.position->index);
    }
  }
  return summary;
}

void SysCatalogPusher::UpdateTargetMetrics(const TargetSummary& summary) {
  metrics_->max_target_lag_ops->set_value(summary.max_lag);
  metrics_->targets->set_value(targets_.size());
  metrics_->targets_caught_up->set_value(summary.caught_up_ts_uuids.size());
  metrics_->targets_without_copy->set_value(summary.without_copy);
  metrics_->targets_bootstrapping->set_value(summary.bootstrapping);
}

bool SysCatalogPusher::LeaseHoldersAreTargets(const CycleLeader& leader) {
  if (leader.lease_holders.size() != targets_.size()) {
    return false;
  }
  for (const auto& holder : leader.lease_holders) {
    auto it = targets_.find(holder.ts->permanent_uuid());
    if (it == targets_.end() || it->second.lease_epoch != holder.lease_epoch) {
      return false;
    }
  }
  return true;
}

void SysCatalogPusher::RebuildTargets(CycleState* cycle) {
  // TODO: Right after a leader change the live lease set may not be rebuilt yet, so a lease holder
  // can be left out until the next cycle. Choose targets only once the set is rebuilt.
  decltype(targets_) targets;
  for (auto& holder : cycle->lease_holders) {
    const auto& uuid = holder.ts->permanent_uuid();
    auto node = targets_.extract(uuid);
    auto& target =
        (node ? targets.insert(std::move(node)).position : targets.try_emplace(uuid).first)->second;
    // A new lease may be held by a new process, whose copy is not the one the last answer was
    // about.
    if (target.lease_epoch != holder.lease_epoch) {
      target.state = TargetState();
      target.no_copy = false;
      target.no_service = false;
      target.bootstrapping = false;
      target.lease_epoch = holder.lease_epoch;
    }
    target.done = false;
    target.stalls = 0;
    target.ts = std::move(holder.ts);
  }
  targets_ = std::move(targets);
}

Status SysCatalogPusher::SendToTargets(CycleState* cycle) {
  RebuildTargets(cycle);

  auto needs_push = [cycle](const Target& target) {
    return !target.done && !target.no_service &&
           !target.IsCaughtUp(cycle->end.index, cycle->safe_time);
  };

  for (auto& [_, target] : targets_) {
    if (needs_push(target)) {
      cycle->Enqueue(&target);
    }
  }

  const auto max_inflight = FLAGS_local_catalog_push_max_inflight_rpcs;
  // TODO: A cycle ends only when every target is caught up or has left it, so a slow or far-behind
  // target delays the next safe time for every copy, and one failed batch build stops the pushes
  // to the targets still queued. Replace the cycle loop with per-target scheduling: certify on its
  // own, keep one push in flight per target toward the latest certificate, and back off only the
  // target that fails.
  while (!cycle->waiting.empty() || cycle->in_flight > 0) {
    // After a failure the cycle fails, so no further target is sent; the answers in flight are
    // still taken.
    while (cycle->status.ok() && cycle->in_flight < max_inflight && !cycle->waiting.empty()) {
      auto* target = cycle->waiting.front();
      cycle->waiting.pop_front();
      Send(cycle, target);
    }
    if (cycle->in_flight == 0) {
      break;
    }

    auto answer = inbox_->Take();
    if (!answer) {
      return ShutdownStatus();
    }
    auto it = targets_.find(answer->ts_uuid);
    if (it == targets_.end()) {
      LOG(DFATAL) << "Push answer from " << answer->ts_uuid << ", which is not a target";
      --cycle->in_flight;
      continue;
    }
    auto& target = it->second;
    --cycle->in_flight;
    const auto sent_from = CycleState::From(target, cycle->end);
    const auto* sent = cycle->FindBatch(sent_from);
    const bool reseed = sent && sent->request.reseed_required();
    // A target queued again at the same position is sent the batch it was sent before.
    auto release = ScopeExit([cycle, &sent_from] { cycle->Release(sent_from); });

    if (!answer->status.ok()) {
      target.done = true;
      if (IsMethodMissing(answer->status)) {
        target.no_copy = true;
        target.no_service = true;
        target.bootstrapping = false;
        target.state = TargetState();
      } else {
        IncrementCounter(metrics_->rpc_failures);
        YB_LOG_EVERY_N_SECS(WARNING, 60)
            << "System catalog push to " << answer->ts_uuid << " failed: " << answer->status;
      }
      continue;
    }

    const auto& resp = answer->resp;
    if (resp.code() == PushCatalogChangesResponsePB::NO_COPY) {
      ForgetPosition(answer->ts_uuid);
      target.state = TargetState();
      target.no_copy = true;
      target.bootstrapping = false;
      target.done = true;
      continue;
    }
    if (resp.code() == PushCatalogChangesResponsePB::BOOTSTRAPPING) {
      ForgetPosition(answer->ts_uuid);
      target.state = TargetState();
      target.no_copy = false;
      target.bootstrapping = true;
      target.done = true;
      continue;
    }
    // A code this master does not know parses as no code.
    if (!resp.has_code() || !resp.has_applied_op_id()) {
      YB_LOG_EVERY_N_SECS(WARNING, 60)
          << "System catalog push to " << answer->ts_uuid << " got an answer without a code or "
          << "position: " << resp.ShortDebugString();
      target.done = true;
      continue;
    }
    target.no_copy = false;
    target.bootstrapping = false;

    const auto previous = target.state;
    target.state.position = OpId::FromPB(resp.applied_op_id());
    target.state.safe_time =
        resp.has_safe_time() ? HybridTime(resp.safe_time()) : HybridTime::kInvalid;
    // The copy progressed if:
    // - its position was not known before,
    // - its index moved forward, or
    // - it kept its position and gained a safe time or a newer one, as in the final answer to a
    //   cycle.
    const bool progressed =
        !previous.position || target.state.position->index > previous.position->index ||
        (*previous.position == *target.state.position && target.state.safe_time.is_valid() &&
         (!previous.safe_time.is_valid() || target.state.safe_time > previous.safe_time));
    // A copy answers a reseed without moving, which is not a stall.
    const bool stalled = !progressed && !reseed;
    if (stalled) {
      IncrementCounter(metrics_->stalls);
    }
    if (stalled && ++target.stalls > kMaxStallsPerCycle) {
      LOG(WARNING) << "System catalog push to " << answer->ts_uuid << " keeps answering at "
                   << *target.state.position << ", leaving it for the next cycle";
      target.done = true;
    }
    // An answer that changes nothing would repeat forever.
    if (previous.position == target.state.position &&
        previous.safe_time == target.state.safe_time) {
      VLOG(1) << "System catalog push to " << answer->ts_uuid << " got the same answer again at "
              << *target.state.position << ", leaving it for the next cycle";
      target.done = true;
    }
    // A copy told to reseed is replaced, so nothing more is pushed to it this cycle.
    // Clear state so the reply's {0,0} position is not used as the next From: with an unknown
    // position the next cycle builds a normal (non-reseed) batch from cycle->end.
    if (reseed) {
      ForgetPosition(answer->ts_uuid);
      target.state = TargetState();
      target.done = true;
    } else {
      NotePosition(
          answer->ts_uuid, target.lease_epoch, cycle->term, *target.state.position,
          target.state.safe_time);
    }
    if (needs_push(target)) {
      cycle->Enqueue(&target);
    } else {
      target.done = true;
    }
  }
  return Status::OK();
}

void SysCatalogPusher::Send(CycleState* cycle, Target* target) {
  // A target whose position is unknown is sent an empty batch at the end, and answers with its
  // position.
  const auto from = CycleState::From(*target, cycle->end);
  auto fail_cycle = [cycle, target, &from](Status status) {
    cycle->status = std::move(status);
    target->done = true;
    cycle->Release(from);
  };
  const auto* batch = cycle->FindBatch(from);
  if (!batch) {
    // TODO: Building a batch can wait up to master_ts_rpc_timeout_ms while the log cache is over
    // its memory limit, once per distinct position, on this thread and without sending to other
    // targets or handling answers meanwhile.
    auto built = BuildBatch(cycle, from);
    if (!built.ok()) {
      if (!built.status().IsShutdownInProgress()) {
        YB_LOG_EVERY_N_SECS(WARNING, 60)
            << "Cannot push the system catalog from " << from << " to "
            << target->ts->permanent_uuid() << ": " << built.status();
        ++TEST_failed_batch_builds_;
      }
      fail_cycle(built.status());
      return;
    }
    batch = *built;
  }
  // A master that is no longer the leader, or that has lost its leader lease and so may already
  // have been replaced, can lack the entries that the new leader pushed, so it must not tell a copy
  // to throw its own away. Checked at every send of a reseed, including one built for an earlier
  // target. The leader can still change between this check and the push; the request carries the
  // leader term for the copy to refuse a reseed from an older term.
  // TODO: Have the copy refuse a reseed from a term older than the newest it has seen.
  if (batch->request.reseed_required()) {
    const auto observed = ObserveLeader(*cycle->consensus);
    if (observed.lease_lapsed) {
      fail_cycle(LeaseLapsedStatus());
      return;
    }
    if (observed.term != cycle->term) {
      fail_cycle(STATUS(IllegalState, "System catalog leader changed during the push cycle"));
      return;
    }
  }

  std::shared_ptr<tserver::LocalCatalogServiceProxy> proxy;
  auto status = target->ts->GetProxy(&proxy);
  if (!status.ok()) {
    IncrementCounter(metrics_->rpc_failures);
    LOG(WARNING) << "No proxy to " << target->ts->permanent_uuid() << ": " << status;
    target->done = true;
    cycle->Release(from);
    return;
  }

  struct Call {
    rpc::RpcController controller;
    PushCatalogChangesResponsePB resp;
  };
  auto call = std::make_shared<Call>();
  call->controller.set_timeout(FLAGS_master_ts_rpc_timeout_ms * 1ms);
  ++cycle->in_flight;
  IncrementCounter(metrics_->rpcs);
  IncrementCounterBy(metrics_->bytes, batch->bytes);
  IncrementCounterBy(metrics_->records, batch->request.records_size());
  if (batch->request.reseed_required()) {
    IncrementCounter(metrics_->reseeds);
  }
  // TODO: The batch is serialized again for every target sent it, and these copies are not charged
  // to the memory tracker. Serialize each batch once and send the bytes, and bound the bytes in
  // flight rather than only the number of RPCs.
  proxy->PushCatalogChangesAsync(
      batch->request, &call->resp, &call->controller,
      [inbox = inbox_, call, uuid = target->ts->permanent_uuid()]() mutable {
        inbox->Add(Inbox::Answer {
          .ts_uuid = std::move(uuid),
          .status = call->controller.status(),
          .resp = std::move(call->resp),
        });
      });
}

Result<const SysCatalogPusher::Batch*> SysCatalogPusher::BuildBatch(
    CycleState* cycle, const OpId& from) {
  if (FLAGS_TEST_local_catalog_push_fail_batch_build) {
    return STATUS(IllegalState, "Failing the batch build for a test");
  }
  auto built = VERIFY_RESULT(BuildPages(
      cycle->tablet_peer, *cycle->consensus, from, cycle->end.index, cycle->safe_time,
      cycle->term, /* budget= */ 0,
      CoarseMonoClock::Now() + FLAGS_master_ts_rpc_timeout_ms * 1ms));
  if (built.reseed) {
    auto batch = NewBatch(from, cycle->term);
    batch.set_reseed_required(true);
    return cycle->AddBatch(from, std::move(batch));
  }
  RSTATUS_DCHECK_EQ(built.pages.size(), 1U, IllegalState, "Expected one page");
  return cycle->AddBatch(from, std::move(built.pages.front()));
}

Result<SysCatalogPusher::BuiltPages> SysCatalogPusher::BuildPages(
    const std::shared_ptr<tablet::TabletPeer>& tablet_peer, consensus::RaftConsensus& consensus,
    const OpId& from, int64_t end_index, HybridTime safe_time, int64_t leader_term, size_t budget,
    CoarseTimePoint deadline) {
  BuiltPages result;
  // A copy's own position always has a term; only the master's end lacks one.
  if (from.term == OpId::kUnknownTerm && from.index < end_index) {
    result.reseed = true;
    return result;
  }
  // A copy whose entry at its position differs from this log's, or is not in it, has diverged
  // from it or is too far behind.
  if (from.index > 0 && from.term != OpId::kUnknownTerm) {
    auto op_id = consensus.LookupOpId(from.index);
    if (!op_id.ok()) {
      if (op_id.status().IsNotFound() || op_id.status().IsIncomplete()) {
        result.reseed = true;
        return result;
      }
      return op_id.status();
    }
    if (*op_id != from) {
      result.reseed = true;
      return result;
    }
  }

  if (from.index >= end_index) {
    auto page = NewBatch(from, leader_term);
    if (from.term != OpId::kUnknownTerm) {
      page.set_safe_time(safe_time.ToUint64());
    }
    if (budget == 0 || EncodedPageBytes(page) <= budget) {
      result.pages.push_back(std::move(page));
    }
    return result;
  }
  // A copy always starts from a remote bootstrap at a real position, so a copy at index 0 has
  // nothing to build on.
  if (from.index == 0) {
    result.reseed = true;
    return result;
  }

  // Leaves room for the rest of the request.
  const size_t page_limit =
      FLAGS_rpc_max_message_size > 1_KB ? FLAGS_rpc_max_message_size - 1_KB : 0;
  const size_t page_bytes = FLAGS_local_catalog_push_page_bytes;

  // The caller already certified (safe_time, end_index), so the stream is not transactional and a
  // page takes its safe time only from the certificate.
  auto stream_metadata = std::make_unique<cdc::StreamMetadata>();
  stream_metadata->InitForSysCatalogChangeStream();
  const auto& tablet_id = tablet_peer->tablet_id();
  const auto stream_id = stream_metadata->GetStreamId();

  cdc::GetChangesResponsePB response;
  consensus::HaveMoreMessages have_more_messages = consensus::HaveMoreMessages::kFalse;
  int64_t last_readable_opid_index = 0;
  consensus::ReplicateMsgsHolder msgs_holder;

  bool at_restore = false;
  OpId position = from;
  auto page = NewBatch(from, leader_term);
  size_t total_bytes = 0;
  auto page_has_entries = [&page] {
    return OpId::FromPB(page.to_op_id()) != OpId::FromPB(page.from_op_id());
  };
  auto read_any = [&result, &page_has_entries] {
    return !result.pages.empty() || page_has_entries();
  };
  // Adds the page unless it is over the budget. Returns false once no further page may be added.
  auto seal = [&]() -> bool {
    if (position.index >= end_index) {
      page.set_safe_time(safe_time.ToUint64());
    }
    const auto bytes = EncodedPageBytes(page);
    if (budget != 0 && total_bytes + bytes > budget) {
      return false;
    }
    total_bytes += bytes;
    result.pages.push_back(std::move(page));
    page = NewBatch(position, leader_term);
    return budget != 0;
  };

  bool done = false;
  while (!done && position.index < end_index) {
    response.Clear();
    at_restore = false;
    cdc::XClusterGetChangesContext xcluster_context{
        .stream_id = stream_id,
        .tablet_id = tablet_id,
        .from_op_id = position,
        .tablet_peer = tablet_peer,
        .update_on_split_op_func =
            [](const consensus::ReplicateMsg&) -> Status { return Status::OK(); },
        .mem_tracker = metrics_->mem_tracker,
        .deadline = deadline,
        .stream_metadata = stream_metadata.get(),
        .msgs_holder = &msgs_holder,
        .resp = &response,
        .have_more_messages = &have_more_messages,
        .last_readable_opid_index = &last_readable_opid_index,
        .override_include_subtransactions = true,
        // A restore of the system catalog rewrites catalog rows that the WAL does not hold, so a
        // page ends before it and a copy is never caught up past it.
        .update_on_snapshot_op_func =
            [&at_restore](const consensus::ReplicateMsg& msg) -> Result<bool> {
              at_restore = msg.snapshot_request().operation() ==
                           tserver::TabletSnapshotOpRequestPB::RESTORE_SYS_CATALOG;
              return at_restore;
            },
    };
    auto status = cdc::GetChangesForXCluster(xcluster_context);
    if (!status.ok()) {
      if (cdc::CDCError(status) == cdc::CDCErrorPB::CHECKPOINT_TOO_OLD) {
        if (!read_any()) {
          result.reseed = true;
          return result;
        }
        break;
      }
      return status;
    }

    const auto checkpoint = OpId::FromPB(response.checkpoint().op_id());
    if (checkpoint == position) {
      // What was read so far is sent; the next build continues from it.
      if (read_any()) {
        break;
      }
      // The copy is at the entry just before a restore.
      // TODO: Apply the restore on the copy in place, and reseed only a copy whose history does
      // not reach back to the restore time.
      if (at_restore) {
        result.reseed = true;
        return result;
      }
      // No progress: the log cache may be over its memory limit. Retry until the deadline.
      if (CoarseMonoClock::Now() >= deadline) {
        return STATUS_FORMAT(
            TimedOut, "No committed entries after $0 to read up to $1; the committed index may be "
            "behind or the log cache over its memory limit", position, end_index);
      }
      if (!WaitUnlessClosing(kCommitWaitInterval)) {
        return ShutdownStatus();
      }
      continue;
    }

    // Records carry no op id, so a read is never split across pages. A read too large for the RPC
    // layer cannot be delivered, so a copy that has nothing else to read first is reseeded. A read
    // stops at consensus_max_batch_size_bytes but returns at least one entry, so only a single
    // committed entry can exceed the limit, and a copy bootstrapped again starts past it. A copy
    // is reseeded at most once for each such entry.
    const size_t read_bytes = response.ByteSizeLong();
    if (read_bytes > page_limit) {
      if (!read_any()) {
        result.reseed = true;
        return result;
      }
      break;
    }
    if (page_has_entries() && page.ByteSizeLong() + read_bytes > page_limit && !seal()) {
      done = true;
      break;
    }

    const bool ends_with_change_metadata =
        response.records_size() > 0 &&
        response.records(response.records_size() - 1).operation() ==
            cdc::CDCRecordPB::CHANGE_METADATA;
    for (auto& record : *response.mutable_records()) {
      *page.add_records() = std::move(record);
    }
    checkpoint.ToPB(page.mutable_to_op_id());
    position = checkpoint;
    if (position.index >= end_index) {
      break;
    }
    if ((ends_with_change_metadata || page.ByteSizeLong() >= page_bytes) && !seal()) {
      done = true;
    }
  }
  if (!done && page_has_entries()) {
    seal();
  }
  return result;
}

std::optional<SysCatalogPusher::TargetState> SysCatalogPusher::TEST_GetTargetState(
    const std::string& ts_uuid) {
  std::lock_guard lock(cycle_mutex_);
  auto it = targets_.find(ts_uuid);
  if (it == targets_.end()) {
    return std::nullopt;
  }
  return it->second.state;
}

}  // namespace yb::master
