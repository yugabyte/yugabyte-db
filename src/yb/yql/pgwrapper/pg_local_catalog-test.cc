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

#include <algorithm>
#include <future>
#include <mutex>
#include <unordered_set>

#include "yb/cdc/cdc_service.pb.h"

#include "yb/client/client.h"
#include "yb/client/snapshot_test_util.h"

#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/doc_hybrid_time.h"
#include "yb/common/hybrid_time.h"
#include "yb/common/opid.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.messages.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/fs/fs_manager.h"

#include "yb/integration-tests/mini_cluster.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/master.h"
#include "yb/master/master_ysql_lease.proxy.h"
#include "yb/master/mini_master.h"
#include "yb/master/sys_catalog.h"
#include "yb/master/sys_catalog_pusher.h"
#include "yb/master/ts_descriptor.h"
#include "yb/master/ts_manager.h"

#include "yb/rocksdb/db.h"

#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/sidecars.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/heartbeater.h"
#include "yb/tserver/local_catalog.proxy.h"
#include "yb/tserver/local_catalog_copy.h"
#include "yb/tserver/local_catalog_service.h"
#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/pg_client.messages.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/env.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/metrics.h"
#include "yb/util/path_util.h"
#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"

#include "yb/yql/pgwrapper/pg_mini_test_base.h"

using namespace std::literals;

DECLARE_bool(TEST_check_broadcast_address);
DECLARE_bool(TEST_local_catalog_answer_gap);
DECLARE_bool(TEST_local_catalog_answer_gap_behind);
DECLARE_bool(TEST_local_catalog_fail_pushes);
DECLARE_bool(TEST_local_catalog_inject_apply_error);
DECLARE_bool(TEST_local_catalog_pause_apply);
DECLARE_bool(TEST_enable_ysql_operation_lease_expiry_check);
DECLARE_bool(TEST_local_catalog_pause_read);
DECLARE_bool(TEST_tserver_enable_ysql_lease_refresh);
DECLARE_uint64(master_ysql_operation_lease_ttl_ms);
DECLARE_uint64(max_clock_skew_usec);
DECLARE_bool(TEST_local_catalog_pause_before_download);
DECLARE_bool(TEST_local_catalog_pause_before_leader);
DECLARE_bool(TEST_local_catalog_push_fail_batch_build);
DECLARE_bool(TEST_local_catalog_record_pushes);
DECLARE_bool(TEST_local_catalog_refuse_push_requests);
DECLARE_bool(TEST_local_catalog_skip_copy);
DECLARE_bool(TEST_pause_update_majority_replicated);
DECLARE_bool(rocksdb_disable_compactions);
DECLARE_bool(enable_local_tserver_catalog);
DECLARE_bool(enable_ysql_operation_lease);
DECLARE_bool(log_local_catalog_read_routing);
DECLARE_bool(pg_client_use_shared_memory);
DECLARE_uint64(rpc_max_message_size);
DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_bool(ysql_yb_enable_invalidation_messages);
DECLARE_double(TEST_transaction_ignore_applying_probability);
DECLARE_int32(TEST_local_catalog_push_answer_delay_ms);
DECLARE_int32(TEST_local_catalog_push_delay_before_send_ms);
DECLARE_int32(TEST_local_catalog_push_delay_before_term_check_ms);

DECLARE_int32(TEST_local_catalog_push_request_interval_ms);
DECLARE_int32(TEST_local_catalog_push_reseed_answer_delay_ms);
DECLARE_int32(TEST_local_catalog_waiters_timer_early_ms);
DECLARE_int32(local_catalog_push_interval_ms);
DECLARE_int32(local_catalog_push_max_inflight_rpcs);
DECLARE_int32(local_catalog_push_min_cycle_interval_ms);
DECLARE_int32(log_min_seconds_to_retain);
DECLARE_int32(log_min_segments_to_retain);
DECLARE_int32(master_ts_rpc_timeout_ms);
DECLARE_int32(retryable_request_timeout_secs);
DECLARE_int32(timestamp_history_retention_interval_sec);
DECLARE_int32(timestamp_syscatalog_history_retention_interval_sec);
DECLARE_uint32(local_catalog_apply_write_timeout_ms);
DECLARE_uint32(local_catalog_bootstrap_retry_max_backoff_ms);
DECLARE_uint64(consensus_max_batch_size_bytes);

DECLARE_uint64(rpc_max_message_size);
DECLARE_uint64(transaction_resend_applying_interval_usec);

METRIC_DECLARE_histogram(handler_latency_yb_tserver_TabletServerService_Read);
METRIC_DECLARE_counter(local_catalog_reads_to_master);
METRIC_DECLARE_counter(local_catalog_apply_batches);
METRIC_DECLARE_counter(local_catalog_apply_errors);
METRIC_DECLARE_gauge_uint64(local_catalog_apply_safe_time_lag_ms);
METRIC_DECLARE_counter(local_catalog_bootstraps);
METRIC_DECLARE_counter(local_catalog_push_bytes);
METRIC_DECLARE_counter(local_catalog_push_cycle_failures);
METRIC_DECLARE_counter(local_catalog_push_cycles);
METRIC_DECLARE_counter(local_catalog_push_cycles_skipped);
METRIC_DECLARE_counter(local_catalog_push_records);
METRIC_DECLARE_counter(local_catalog_push_reseeds);
METRIC_DECLARE_counter(local_catalog_push_rpc_failures);
METRIC_DECLARE_counter(local_catalog_push_rpcs);
METRIC_DECLARE_counter(local_catalog_push_stalls);
METRIC_DECLARE_event_stats(local_catalog_push_batch_bytes);
METRIC_DECLARE_event_stats(local_catalog_push_cycle_duration);
METRIC_DECLARE_event_stats(local_catalog_push_resolve_intents_wait);
METRIC_DECLARE_event_stats(local_catalog_read_latency);
METRIC_DECLARE_gauge_uint64(local_catalog_push_max_target_lag_ops);
METRIC_DECLARE_gauge_uint64(local_catalog_push_safe_time_lag_ms);
METRIC_DECLARE_gauge_uint64(local_catalog_push_targets);
METRIC_DECLARE_gauge_uint64(local_catalog_push_targets_bootstrapping);
METRIC_DECLARE_gauge_uint64(local_catalog_push_targets_caught_up);
METRIC_DECLARE_gauge_uint64(local_catalog_push_targets_without_copy);

namespace yb::pgwrapper {

using PushResponsePB = tserver::PushCatalogChangesResponsePB;

class PgLocalCatalogTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_local_tserver_catalog) = LocalCatalogEnabled();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_skip_copy) = !CopyEnabled();
    // No timer cycle pushes during a test unless the test sets a shorter interval.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_push_interval_ms) = PushIntervalMs();
    PgMiniTestBase::SetUp();
  }

  virtual bool LocalCatalogEnabled() { return true; }
  // Tests that set the service's position themselves run without the tserver's copy, which would
  // answer pushes on its own.
  virtual bool CopyEnabled() { return false; }
  virtual int32_t PushIntervalMs() { return 3600 * 1000; }

  size_t NumTabletServers() override { return 1; }

  Result<PushResponsePB> Push(
      const OpId& from_op_id, const OpId& to_op_id, HybridTime safe_time = HybridTime::kInvalid) {
    auto proxy = cluster_->GetTServerProxy<tserver::LocalCatalogServiceProxy>(0);
    tserver::PushCatalogChangesRequestPB req;
    from_op_id.ToPB(req.mutable_from_op_id());
    to_op_id.ToPB(req.mutable_to_op_id());
    if (safe_time.is_valid()) {
      req.set_safe_time(safe_time.ToUint64());
    }
    PushResponsePB resp;
    rpc::RpcController controller;
    controller.set_timeout(10s * kTimeMultiplier);
    RETURN_NOT_OK(proxy.PushCatalogChanges(req, &resp, &controller));
    return resp;
  }

  tserver::LocalCatalogServiceImpl& LocalCatalogService(size_t ts_idx = 0) {
    return *cluster_->mini_tablet_server(ts_idx)->server()->TEST_GetLocalCatalogService();
  }
};

// The test receiver records only a batch that starts at its position, acknowledges a batch it is
// already past, and answers every push with its position and safe time.
TEST_F(PgLocalCatalogTest, TestReceiverAppliesBatchesInOrder) {
  auto resp = ASSERT_RESULT(Push(OpId::Min(), OpId(1, 5)));
  ASSERT_EQ(resp.code(), PushResponsePB::NO_COPY);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_record_pushes) = true;
  const auto safe_time1 = HybridTime::FromMicros(1000);
  const auto safe_time2 = HybridTime::FromMicros(2000);

  resp = ASSERT_RESULT(Push(OpId::Min(), OpId(1, 5), safe_time1));
  ASSERT_EQ(resp.code(), PushResponsePB::OK);
  ASSERT_EQ(OpId::FromPB(resp.applied_op_id()), OpId(1, 5));
  ASSERT_EQ(HybridTime(resp.safe_time()), safe_time1);

  resp = ASSERT_RESULT(Push(OpId(1, 7), OpId(1, 9)));
  ASSERT_EQ(resp.code(), PushResponsePB::GAP);
  ASSERT_EQ(OpId::FromPB(resp.applied_op_id()), OpId(1, 5));
  ASSERT_EQ(HybridTime(resp.safe_time()), safe_time1);

  resp = ASSERT_RESULT(Push(OpId::Min(), OpId(1, 3)));
  ASSERT_EQ(resp.code(), PushResponsePB::OK);
  ASSERT_EQ(OpId::FromPB(resp.applied_op_id()), OpId(1, 5));

  resp = ASSERT_RESULT(Push(OpId(1, 5), OpId(1, 9), safe_time2));
  ASSERT_EQ(resp.code(), PushResponsePB::OK);
  ASSERT_EQ(OpId::FromPB(resp.applied_op_id()), OpId(1, 9));
  ASSERT_EQ(HybridTime(resp.safe_time()), safe_time2);

  auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  ASSERT_EQ(pushes.size(), 2);
  ASSERT_EQ(OpId::FromPB(pushes[0].to_op_id()), OpId(1, 5));
  ASSERT_EQ(OpId::FromPB(pushes[1].to_op_id()), OpId(1, 9));
}

using PushCycleResult = master::SysCatalogPusher::PushCycleResult;
using RecordPB = cdc::CDCRecordPB;

// Returns the commit time of the transaction that wrote a row containing text, if its apply record
// is among the records.
std::optional<HybridTime> FindCommit(
    const std::vector<RecordPB>& records, const std::string& text) {
  std::unordered_set<std::string> txn_ids;
  for (const auto& record : records) {
    if (record.operation() != RecordPB::WRITE || !record.has_transaction_state()) {
      continue;
    }
    for (const auto& change : record.changes()) {
      if (change.value().binary_value().find(text) != std::string::npos) {
        txn_ids.insert(record.transaction_state().transaction_id());
      }
    }
  }
  for (const auto& record : records) {
    if (record.operation() == RecordPB::APPLY &&
        record.transaction_state().has_commit_hybrid_time() &&
        txn_ids.contains(record.transaction_state().transaction_id())) {
      return HybridTime(record.transaction_state().commit_hybrid_time());
    }
  }
  return std::nullopt;
}

bool HasTransactionalRow(const std::vector<RecordPB>& records, const std::string& text) {
  for (const auto& record : records) {
    if (record.operation() != RecordPB::WRITE || !record.has_transaction_state()) {
      continue;
    }
    for (const auto& change : record.changes()) {
      if (change.value().binary_value().find(text) != std::string::npos) {
        return true;
      }
    }
  }
  return false;
}

bool HasNonTransactionalRow(const std::vector<RecordPB>& records, const std::string& text) {
  for (const auto& record : records) {
    if (record.operation() != RecordPB::WRITE || record.has_transaction_state()) {
      continue;
    }
    for (const auto& change : record.changes()) {
      if (change.value().binary_value().find(text) != std::string::npos) {
        return true;
      }
    }
  }
  return false;
}

std::vector<RecordPB> RecordsOf(const std::vector<tserver::PushCatalogChangesRequestPB>& pushes) {
  std::vector<RecordPB> records;
  for (const auto& push : pushes) {
    records.insert(records.end(), push.records().begin(), push.records().end());
  }
  return records;
}

// The master leader pushes its system catalog to every tserver, whose test receivers record the
// batches. Cycles run only when the test runs them.
class PgLocalCatalogPushTest : public PgLocalCatalogTest {
 protected:
  void SetUp() override {
    ToggleDDLMode(UseLegacyDdlMode());
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_invalidation_messages) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_record_pushes) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_check_broadcast_address) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
    PgLocalCatalogTest::SetUp();
    ASSERT_NE(LeaderMaster().catalog_manager_impl().sys_catalog_pusher(), nullptr);
  }

  // Legacy DDL mode turns object locking off.
  virtual bool UseLegacyDdlMode() { return false; }

  master::MiniMaster& LeaderMaster() { return *CHECK_RESULT(cluster_->GetLeaderMiniMaster()); }

  // The pusher and metrics of the given master, or of the leader master.
  master::SysCatalogPusher& Pusher(master::MiniMaster* master = nullptr) {
    return *(master ? *master : LeaderMaster()).catalog_manager_impl().sys_catalog_pusher();
  }

  template <class MetricType>
  MetricType& PushMetric(const MetricPrototype& prototype, master::MiniMaster* master = nullptr) {
    auto metric = (master ? *master : LeaderMaster()).master()->metric_entity_cluster()
        ->FindOrNull<MetricType>(prototype);
    CHECK(metric) << prototype.name();
    return *metric;
  }

  int64_t PushCounter(const CounterPrototype& prototype, master::MiniMaster* master = nullptr) {
    return PushMetric<Counter>(prototype, master).value();
  }

  template <template <class> class GaugeType = AtomicGauge>
  uint64_t PushGauge(
      const GaugePrototype<uint64_t>& prototype, master::MiniMaster* master = nullptr) {
    return PushMetric<GaugeType<uint64_t>>(prototype, master).value();
  }

  uint64_t PushStatsCount(
      const EventStatsPrototype& prototype, master::MiniMaster* master = nullptr) {
    return PushMetric<EventStats>(prototype, master).TotalCount();
  }

  MemTrackerPtr PushMemTracker() {
    return LeaderMaster().master()->mem_tracker()->FindChild("SysCatalogPusher");
  }

  // A timer cycle can hold a batch for a moment, but a batch left charged stays charged.
  Status WaitForMemoryReleased() {
    return WaitFor(
        [this] { return PushMemTracker()->consumption() == 0; }, 30s * kTimeMultiplier,
        "Batch memory released");
  }

  std::string TsUuid(size_t ts_idx) {
    return cluster_->mini_tablet_server(ts_idx)->server()->permanent_uuid();
  }

  Result<OpId> CommittedOpId() {
    auto consensus =
        VERIFY_RESULT(LeaderMaster().sys_catalog().tablet_peer()->GetRaftConsensus());
    return consensus->GetLastCommittedOpId();
  }

  // Runs push cycles until every copy is caught up, and returns the last cycle's result.
  Result<PushCycleResult> RunCycleUntilCaughtUp() {
    return RunCycleUntil([this](const PushCycleResult& result) {
      return result.caught_up_ts_uuids.size() == cluster_->num_tablet_servers();
    });
  }

  // Runs push cycles until one returns a result that satisfies the condition.
  Result<PushCycleResult> RunCycleUntil(std::function<bool(const PushCycleResult&)> condition) {
    std::optional<PushCycleResult> result;
    RETURN_NOT_OK(WaitFor(
        [this, &result, &condition]() -> Result<bool> {
          auto cycle = Pusher().TEST_RunCycle();
          if (!cycle.ok() && cycle.status().IsTryAgain()) {
            return false;
          }
          auto value = VERIFY_RESULT(std::move(cycle));
          if (!value) {
            return false;
          }
          result = std::move(*value);
          return condition(*result);
        },
        60s * kTimeMultiplier, "Push cycle condition"));
    return std::move(*result);
  }

  // Sets every copy at the current position, as if it had just been bootstrapped, pushes until
  // every copy is caught up, and returns the position the copies reached.
  Result<OpId> SeedCopies() {
    const auto position = VERIFY_RESULT(CommittedOpId());
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      LocalCatalogService(i).TEST_SetPosition(position);
    }
    RETURN_NOT_OK(RunCycleUntilCaughtUp());
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      LocalCatalogService(i).TEST_TakeRecordedPushes();
    }
    const auto state = Pusher().TEST_GetTargetState(TsUuid(0));
    SCHECK(state && state->position, IllegalState, "Seeded copy has no position");
    return *state->position;
  }

  // Sets the copies behind by a few DDLs, with every log entry pushed in a batch of its own.
  Result<OpId> FallBehindInSmallBatches() {
    const auto position = VERIFY_RESULT(SeedCopies());
    auto conn = VERIFY_RESULT(Connect());
    for (int i = 0; i != 3; ++i) {
      RETURN_NOT_OK(conn.ExecuteFormat("CREATE TABLE local_catalog_t$0 (k INT PRIMARY KEY)", i));
    }
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_max_batch_size_bytes) = 1;
    return position;
  }

  // Checks that the pushes run in order from the position to the end of the cycle, in more than
  // one batch, and that only the last carries the cycle's safe time.
  static void CheckBatchChain(
      const std::vector<tserver::PushCatalogChangesRequestPB>& pushes, const OpId& from,
      const PushCycleResult& result) {
    ASSERT_GT(pushes.size(), 1);
    auto position = from;
    for (size_t i = 0; i != pushes.size(); ++i) {
      const auto& push = pushes[i];
      SCOPED_TRACE(Format("push $0: $1", i, push.ShortDebugString()));
      ASSERT_FALSE(push.reseed_required());
      ASSERT_EQ(OpId::FromPB(push.from_op_id()), position);
      position = OpId::FromPB(push.to_op_id());
      ASSERT_EQ(push.has_safe_time(), i + 1 == pushes.size());
    }
    ASSERT_EQ(position.index, result.end_index);
    ASSERT_EQ(HybridTime(pushes.back().safe_time()), result.safe_time);
  }
};

// A copy far enough behind is caught up in one cycle by a chain of batches, each built from the
// position the copy answered the last one with.
TEST_F(PgLocalCatalogPushTest, LongCatchUpIsSplitIntoBatches) {
  const auto from = ASSERT_RESULT(FallBehindInSmallBatches());
  const auto rpcs = PushCounter(METRIC_local_catalog_push_rpcs);
  const auto batches = PushStatsCount(METRIC_local_catalog_push_batch_bytes);
  const auto stalls = PushCounter(METRIC_local_catalog_push_stalls);
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds);

  const auto result = ASSERT_RESULT(RunCycleUntilCaughtUp());
  const auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  ASSERT_NO_FATALS(CheckBatchChain(pushes, from, result));
  const auto records = RecordsOf(pushes);
  for (int i = 0; i != 3; ++i) {
    const auto commit = FindCommit(records, Format("local_catalog_t$0", i));
    ASSERT_TRUE(commit);
    ASSERT_GE(result.safe_time, *commit);
  }

  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_rpcs) - rpcs, std::ssize(pushes));
  ASSERT_EQ(PushStatsCount(METRIC_local_catalog_push_batch_bytes) - batches, pushes.size());
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_stalls), stalls);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_reseeds), reseeds);
  ASSERT_OK(WaitForMemoryReleased());
}

// The cycle after a DDL commits pushes the DDL's rows and apply record, and certifies a safe time
// at or after the commit.
TEST_F(PgLocalCatalogPushTest, CycleAfterDdlPushesDdl) {
  ASSERT_OK(SeedCopies());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));

  const auto result = ASSERT_RESULT(RunCycleUntilCaughtUp());
  const auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  ASSERT_TRUE(std::ranges::any_of(pushes, [&result](const auto& push) {
    return HybridTime(push.safe_time()) == result.safe_time;
  }));
  const auto commit = FindCommit(RecordsOf(pushes), "local_catalog_t");
  ASSERT_TRUE(commit);
  ASSERT_GE(result.safe_time, *commit);
}

// Every requested cycle certifies a new safe time.
TEST_F(PgLocalCatalogPushTest, RequestedCycleMovesSafeTime) {
  ASSERT_OK(SeedCopies());
  const auto cycles = PushCounter(METRIC_local_catalog_push_cycles);
  const auto rpcs = PushCounter(METRIC_local_catalog_push_rpcs);
  const auto durations = PushStatsCount(METRIC_local_catalog_push_cycle_duration);
  const auto first = ASSERT_RESULT(RunCycleUntilCaughtUp());
  const auto second = ASSERT_RESULT(RunCycleUntilCaughtUp());
  ASSERT_GT(second.safe_time, first.safe_time);
  ASSERT_GE(PushCounter(METRIC_local_catalog_push_cycles), cycles + 2);
  ASSERT_GE(PushCounter(METRIC_local_catalog_push_rpcs), rpcs + 2);
  ASSERT_GE(PushStatsCount(METRIC_local_catalog_push_cycle_duration), durations + 2);
}

// A requested cycle runs on the pusher thread without waiting for the push interval, and runs
// again when requested while the WAL has not moved and every copy is caught up.
TEST_F(PgLocalCatalogPushTest, RequestCycleRunsOnPusherThread) {
  ASSERT_OK(SeedCopies());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));

  std::vector<RecordPB> records;
  Pusher().RequestCycle();
  ASSERT_OK(WaitFor(
      [this, &records] {
        auto pushed = RecordsOf(LocalCatalogService().TEST_TakeRecordedPushes());
        records.insert(records.end(), pushed.begin(), pushed.end());
        return FindCommit(records, "local_catalog_t").has_value();
      },
      30s * kTimeMultiplier, "DDL pushed by a requested cycle"));

  // Waits until two cycles in a row end at the same index with every copy caught up, so that a
  // timed cycle would now be skipped.
  std::optional<int64_t> end_index;
  ASSERT_RESULT(RunCycleUntil([this, &end_index](const PushCycleResult& result) {
    const bool caught_up = result.caught_up_ts_uuids.size() == cluster_->num_tablet_servers();
    const bool quiet = caught_up && end_index == result.end_index;
    end_index = caught_up ? std::optional(result.end_index) : std::nullopt;
    return quiet;
  }));

  const auto cycles = PushCounter(METRIC_local_catalog_push_cycles);
  Pusher().RequestCycle();
  ASSERT_OK(WaitFor(
      [this, cycles] { return PushCounter(METRIC_local_catalog_push_cycles) > cycles; },
      30s * kTimeMultiplier, "Second requested cycle"));
  const auto state = Pusher().TEST_GetTargetState(TsUuid(0));
  ASSERT_TRUE(state && state->position);
  ASSERT_EQ(state->position->index, *end_index);
}

// A cycle that fails on the pusher thread is run again without waiting for the push interval.
TEST_F(PgLocalCatalogPushTest, FailedCycleIsRetried) {
  ASSERT_OK(SeedCopies());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto failed_builds = Pusher().TEST_NumFailedBatchBuilds();

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_fail_batch_build) = true;
  auto restore = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_fail_batch_build) = false;
  });
  Pusher().RequestCycle();
  ASSERT_OK(WaitFor(
      [this, failed_builds] { return Pusher().TEST_NumFailedBatchBuilds() > failed_builds; },
      30s * kTimeMultiplier, "Requested cycle fails"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_fail_batch_build) = false;

  std::vector<RecordPB> records;
  ASSERT_OK(WaitFor(
      [this, &records] {
        auto pushed = RecordsOf(LocalCatalogService().TEST_TakeRecordedPushes());
        records.insert(records.end(), pushed.begin(), pushed.end());
        return FindCommit(records, "local_catalog_t").has_value();
      },
      30s * kTimeMultiplier, "DDL pushed by the retried cycle"));
}

// A copy that answers with a gap stalls, and the cycle leaves it.
TEST_F(PgLocalCatalogPushTest, GapAnswerIsStall) {
  const auto position = ASSERT_RESULT(SeedCopies());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto stalls = PushCounter(METRIC_local_catalog_push_stalls);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_answer_gap) = true;
  std::optional<PushCycleResult> result;
  ASSERT_OK(WaitFor(
      [this, &result]() -> Result<bool> {
        auto cycle = Pusher().TEST_RunCycle();
        if (!cycle.ok() && cycle.status().IsTryAgain()) {
          return false;
        }
        result = VERIFY_RESULT(std::move(cycle));
        return result.has_value();
      },
      30s * kTimeMultiplier, "Cycle run"));
  ASSERT_TRUE(result->caught_up_ts_uuids.empty());
  ASSERT_GT(PushCounter(METRIC_local_catalog_push_stalls), stalls);
  const auto state = Pusher().TEST_GetTargetState(TsUuid(0));
  ASSERT_TRUE(state && state->position);
  ASSERT_EQ(*state->position, position);
}

// A batch is charged to the pusher's memory tracker at its size while its push is in flight, and
// released once the push is answered.
TEST_F(PgLocalCatalogPushTest, BatchMemoryIsChargedWhileInFlight) {
  ASSERT_OK(SeedCopies());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto mem_tracker = PushMemTracker();
  ASSERT_TRUE(mem_tracker);
  ASSERT_EQ(mem_tracker->consumption(), 0);

  TestThreadHolder thread_holder;
  // Declared after thread_holder so that a failed assertion clears the delay before the cycle is
  // joined.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_answer_delay_ms) =
      3000 * kTimeMultiplier;
  auto clear_delay = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_answer_delay_ms) = 0;
  });
  auto promise = std::make_shared<std::promise<Result<std::optional<PushCycleResult>>>>();
  auto cycle = promise->get_future();
  thread_holder.AddThreadFunctor([this, promise] { promise->set_value(Pusher().TEST_RunCycle()); });

  int64_t charged = 0;
  ASSERT_OK(WaitFor(
      [&mem_tracker, &charged] {
        charged = mem_tracker->consumption();
        return charged > 0;
      },
      30s * kTimeMultiplier, "Batch charged"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_answer_delay_ms) = 0;
  const auto result = ASSERT_RESULT(cycle.get());
  ASSERT_TRUE(result);
  thread_holder.JoinAll();

  // With a single target, only the first batch is held while its push is in flight.
  const auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  ASSERT_FALSE(pushes.empty());
  ASSERT_EQ(charged, pushes.front().ByteSizeLong());
  ASSERT_EQ(mem_tracker->consumption(), 0);
}

// A copy whose position has a term other than the master's entry at that index is reseeded.
TEST_F(PgLocalCatalogPushTest, DivergedCopyIsReseeded) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto committed = ASSERT_RESULT(CommittedOpId());
  LocalCatalogService().TEST_SetPosition(OpId(committed.term + 1, committed.index - 1));
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds);
  const auto stalls = PushCounter(METRIC_local_catalog_push_stalls);

  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        auto cycle = Pusher().TEST_RunCycle();
        if (!cycle.ok() && !cycle.status().IsTryAgain()) {
          return cycle.status();
        }
        auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
        SCHECK(std::ranges::none_of(pushes, [](const auto& push) {
          return push.records_size() > 0;
        }), IllegalState, "Records pushed to a diverged copy");
        return std::ranges::any_of(pushes, [](const auto& push) {
          return push.reseed_required();
        });
      },
      30s * kTimeMultiplier, "Diverged copy reseeded"));
  ASSERT_GT(PushCounter(METRIC_local_catalog_push_reseeds), reseeds);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_stalls), stalls);
}

// A DDL's rows are pushed while it is open. Once it commits, a cycle certifies a safe time at or
// after the commit only when the DDL's apply record is in the WAL, and pushes that record.
TEST_F(PgLocalCatalogPushTest, CycleWaitsForCommittedDdlApply) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_transaction_resend_applying_interval_usec) = 200000;
  ASSERT_OK(SeedCopies());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto open_result = ASSERT_RESULT(RunCycleUntilCaughtUp());
  auto records = RecordsOf(LocalCatalogService().TEST_TakeRecordedPushes());
  ASSERT_TRUE(HasTransactionalRow(records, "local_catalog_t"));
  ASSERT_FALSE(FindCommit(records, "local_catalog_t"));

  using CycleResult = Result<std::optional<PushCycleResult>>;
  TestThreadHolder thread_holder;

  // The system catalog drops the coordinator's apply requests, so the DDL commits without its apply
  // record reaching the WAL. Declared after thread_holder so that a failed assertion releases the
  // apply record before the waiting cycle is joined.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transaction_ignore_applying_probability) = 1;
  auto release_apply = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transaction_ignore_applying_probability) = 0;
  });
  ASSERT_OK(conn.Execute("COMMIT"));
  auto start_cycle = [this, &thread_holder] {
    auto promise = std::make_shared<std::promise<CycleResult>>();
    auto future = promise->get_future();
    thread_holder.AddThreadFunctor([this, promise] {
      promise->set_value(Pusher().TEST_RunCycle());
    });
    return future;
  };

  // A cycle that finishes while the apply record is held must certify a safe time before the
  // commit. Once the safe time passes the commit, a cycle waits for the apply record.
  std::vector<HybridTime> held_safe_times;
  auto timeouts = Pusher().TEST_NumResolveIntentsTimeouts();
  auto cycle = start_cycle();
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        if (Pusher().TEST_NumResolveIntentsTimeouts() > timeouts) {
          return true;
        }
        if (cycle.wait_for(0s) == std::future_status::timeout) {
          return false;
        }
        auto result = VERIFY_RESULT(cycle.get());
        SCHECK(result, IllegalState, "Master is not the leader");
        held_safe_times.push_back(result->safe_time);
        timeouts = Pusher().TEST_NumResolveIntentsTimeouts();
        cycle = start_cycle();
        return false;
      },
      30s * kTimeMultiplier, "A cycle waits for the apply record"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transaction_ignore_applying_probability) = 0;
  const auto result = ASSERT_RESULT(cycle.get());
  ASSERT_TRUE(result);
  ASSERT_EQ(result->caught_up_ts_uuids, std::vector{TsUuid(0)});
  auto applied_records = RecordsOf(LocalCatalogService().TEST_TakeRecordedPushes());
  records.insert(records.end(), applied_records.begin(), applied_records.end());
  const auto commit = FindCommit(records, "local_catalog_t");
  ASSERT_TRUE(commit);
  ASSERT_GE(result->safe_time, *commit);
  ASSERT_LT(open_result.safe_time, *commit);
  for (const auto& safe_time : held_safe_times) {
    ASSERT_LT(safe_time, *commit);
  }
  ASSERT_GE(
      PushMetric<EventStats>(METRIC_local_catalog_push_resolve_intents_wait).MaxValue(),
      ToMicroseconds(1s));
  thread_holder.JoinAll();
}

// A cycle whose deadline passes while a committed DDL's apply record is missing fails.
TEST_F(PgLocalCatalogPushTest, CycleFailsWithoutDdlApply) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_transaction_resend_applying_interval_usec) = 200000;
  ASSERT_OK(SeedCopies());
  const auto failures = PushCounter(METRIC_local_catalog_push_cycle_failures);
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transaction_ignore_applying_probability) = 1;
  const auto saved_timeout = FLAGS_master_ts_rpc_timeout_ms;
  auto restore = ScopeExit([saved_timeout] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transaction_ignore_applying_probability) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_ts_rpc_timeout_ms) = saved_timeout;
  });
  ASSERT_OK(conn.Execute("COMMIT"));
  const auto timeouts = Pusher().TEST_NumResolveIntentsTimeouts();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_ts_rpc_timeout_ms) = 3000 * kTimeMultiplier;
  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        auto cycle = Pusher().TEST_RunCycle();
        if (cycle.ok() || cycle.status().IsTryAgain()) {
          return false;
        }
        SCHECK(cycle.status().IsTimedOut(), IllegalState, cycle.status().ToString());
        return true;
      },
      60s * kTimeMultiplier, "A cycle times out"));
  ASSERT_GT(PushCounter(METRIC_local_catalog_push_cycle_failures), failures);
  ASSERT_GT(Pusher().TEST_NumResolveIntentsTimeouts(), timeouts);
}

// A copy whose answers keep changing without progress is left for the next cycle after its fourth
// such answer.
TEST_F(PgLocalCatalogPushTest, CopyFallingBackIsLeftForNextCycle) {
  ASSERT_OK(SeedCopies());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_answer_gap_behind) = true;
  const auto stalls = PushCounter(METRIC_local_catalog_push_stalls);
  const auto rpcs = PushCounter(METRIC_local_catalog_push_rpcs);

  const auto result = ASSERT_RESULT(RunCycleUntil([](const auto&) { return true; }));
  ASSERT_TRUE(result.caught_up_ts_uuids.empty());
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_stalls) - stalls, 4);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_rpcs) - rpcs, 4);
}


// Writes a table comment of about the given size, starting with the marker, in one transaction.
Status WriteLargeComment(PGConn& conn, const std::string& marker, size_t bytes) {
  return conn.ExecuteFormat(
      "COMMENT ON TABLE local_catalog_t IS '$0$1'", marker, std::string(bytes, 'x'));
}

size_t RecordsBytes(const tserver::PushCatalogChangesRequestPB& push) {
  size_t bytes = 0;
  for (const auto& record : push.records()) {
    bytes += record.ByteSizeLong();
  }
  return bytes;
}

// A copy whose next log entry alone is over the RPC size limit is reseeded rather than sent the
// entry.
TEST_F(PgLocalCatalogPushTest, EntryOverRpcLimitIsReseeded) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto position = ASSERT_RESULT(SeedCopies());
  ASSERT_OK(WriteLargeComment(conn, "local_catalog_big", 2_MB));
  // Log reads must stay under the RPC size limit. A read still returns an entry larger than this.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_max_batch_size_bytes) = 512_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rpc_max_message_size) = 1_MB;
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds);
  const auto rpc_failures = PushCounter(METRIC_local_catalog_push_rpc_failures);

  const auto result = ASSERT_RESULT(RunCycleUntil([this, reseeds](const auto&) {
    return PushCounter(METRIC_local_catalog_push_reseeds) > reseeds;
  }));
  const auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  ASSERT_FALSE(pushes.empty());
  ASSERT_FALSE(HasTransactionalRow(RecordsOf(pushes), "local_catalog_big"));
  const auto& last = pushes.back();
  ASSERT_TRUE(last.reseed_required()) << last.ShortDebugString();
  ASSERT_EQ(last.records_size(), 0);
  ASSERT_GE(OpId::FromPB(last.from_op_id()).index, position.index);
  ASSERT_GT(PushCounter(METRIC_local_catalog_push_reseeds), reseeds);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_rpc_failures), rpc_failures);
  ASSERT_TRUE(result.caught_up_ts_uuids.empty());
}

// A batch ends before an entry that would take it over the RPC size limit, and the next batch
// starts with that entry.
TEST_F(PgLocalCatalogPushTest, BatchEndsBeforeEntryOverRpcLimit) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto from = ASSERT_RESULT(SeedCopies());
  ASSERT_OK(WriteLargeComment(conn, "local_catalog_big_a", 600_KB));
  ASSERT_OK(WriteLargeComment(conn, "local_catalog_big_b", 600_KB));
  // Log reads must stay under the RPC size limit. A read still returns an entry larger than this.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_max_batch_size_bytes) = 512_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rpc_max_message_size) = 1_MB;
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds);
  const auto rpc_failures = PushCounter(METRIC_local_catalog_push_rpc_failures);

  const auto result = ASSERT_RESULT(RunCycleUntilCaughtUp());
  const auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  ASSERT_NO_FATALS(CheckBatchChain(pushes, from, result));
  std::optional<size_t> push_a, push_b;
  for (size_t i = 0; i != pushes.size(); ++i) {
    std::vector<RecordPB> records(pushes[i].records().begin(), pushes[i].records().end());
    if (HasTransactionalRow(records, "local_catalog_big_a")) {
      push_a = i;
    }
    if (HasTransactionalRow(records, "local_catalog_big_b")) {
      push_b = i;
    }
    ASSERT_LE(RecordsBytes(pushes[i]), 1_MB) << "Push " << i;
  }
  ASSERT_TRUE(push_a);
  ASSERT_TRUE(push_b);
  ASSERT_LT(*push_a, *push_b);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_reseeds), reseeds);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_rpc_failures), rpc_failures);
}

// The system catalog log is kept only as long as nothing else needs it.
class PgLocalCatalogPushLogGcTest : public PgLocalCatalogPushTest {
 protected:
  void SetUp() override {
    // Applies to the system catalog tablet only when its master starts.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_retryable_request_timeout_secs) = 0;
    PgLocalCatalogPushTest::SetUp();
  }
};

// A copy whose position the log no longer holds is reseeded.
TEST_F(PgLocalCatalogPushLogGcTest, CopyBehindLogGcIsReseeded) {
  const auto position = ASSERT_RESULT(SeedCopies());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_min_seconds_to_retain) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_min_segments_to_retain) = 1;
  auto tablet_peer = LeaderMaster().sys_catalog().tablet_peer();
  auto consensus = ASSERT_RESULT(tablet_peer->GetRaftConsensus());
  auto conn = ASSERT_RESULT(Connect());
  int table_idx = 0;
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        RETURN_NOT_OK(conn.ExecuteFormat(
            "CREATE TABLE local_catalog_t$0 (k INT PRIMARY KEY)", table_idx++));
        RETURN_NOT_OK(VERIFY_RESULT(tablet_peer->shared_tablet())->Flush(
            tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
        RETURN_NOT_OK(tablet_peer->RunLogGC(/* rollover = */ true));
        auto op_id = consensus->LookupOpId(position.index);
        return !op_id.ok() && op_id.status().IsNotFound();
      },
      60s * kTimeMultiplier, "Log collected past the copy's position"));
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds);

  const auto result = ASSERT_RESULT(RunCycleUntil([](const auto&) { return true; }));
  const auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  ASSERT_FALSE(pushes.empty());
  ASSERT_TRUE(pushes.front().reseed_required());
  ASSERT_EQ(OpId::FromPB(pushes.front().from_op_id()), position);
  ASSERT_GT(PushCounter(METRIC_local_catalog_push_reseeds), reseeds);
  ASSERT_TRUE(result.caught_up_ts_uuids.empty());
}

// A change to the system catalog tablet's metadata ends the batch it is in.
TEST_F(PgLocalCatalogPushTest, ChangeMetadataEndsBatch) {
  ASSERT_OK(SeedCopies());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE local_catalog_db"));

  ASSERT_RESULT(RunCycleUntilCaughtUp());
  const auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  size_t ended_by_change_metadata = 0;
  for (size_t i = 0; i != pushes.size(); ++i) {
    const auto& records = pushes[i].records();
    for (int j = 0; j != records.size(); ++j) {
      if (records[j].operation() != RecordPB::CHANGE_METADATA) {
        continue;
      }
      ASSERT_EQ(j + 1, records.size()) << "Push " << i << ": " << pushes[i].ShortDebugString();
      if (i + 1 != pushes.size()) {
        ++ended_by_change_metadata;
      }
    }
  }
  ASSERT_GT(ended_by_change_metadata, 0);
}


// A copy behind the others is pushed the records from its own position.
class PgLocalCatalogPushTwoCopiesTest : public PgLocalCatalogPushTest {
 protected:
  size_t NumTabletServers() override { return 2; }

  void SetUp() override {
    PgLocalCatalogPushTest::SetUp();
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      if (i != kPgTsIndex) {
        ASSERT_OK(StartLease(i));
      }
    }
  }

  // Only the tserver running postgres takes a YSQL operation lease on its own.
  Status StartLease(size_t ts_idx) {
    return cluster_->mini_tablet_server(ts_idx)->server()->StartYSQLLeaseRefresher();
  }

  size_t OtherTsIndex() { return kPgTsIndex == 0 ? 1 : 0; }
};

TEST_F(PgLocalCatalogPushTwoCopiesTest, OlderCopyGetsRecordsFromItsPosition) {
  const auto old_position = ASSERT_RESULT(CommittedOpId());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto new_position = ASSERT_RESULT(CommittedOpId());
  ASSERT_GT(new_position.index, old_position.index);

  LocalCatalogService(0).TEST_SetPosition(new_position);
  LocalCatalogService(1).TEST_SetPosition(old_position);
  const auto result = ASSERT_RESULT(RunCycleUntilCaughtUp());

  const auto new_pushes = LocalCatalogService(0).TEST_TakeRecordedPushes();
  ASSERT_FALSE(new_pushes.empty());
  ASSERT_EQ(OpId::FromPB(new_pushes.front().from_op_id()), new_position);
  // The DDL's rows are all before new_position; only its apply record can be after it.
  ASSERT_FALSE(HasTransactionalRow(RecordsOf(new_pushes), "local_catalog_t"));

  const auto old_pushes = LocalCatalogService(1).TEST_TakeRecordedPushes();
  ASSERT_FALSE(old_pushes.empty());
  ASSERT_EQ(OpId::FromPB(old_pushes.front().from_op_id()), old_position);
  ASSERT_TRUE(FindCommit(RecordsOf(old_pushes), "local_catalog_t"));
  ASSERT_GT(RecordsOf(old_pushes).size(), RecordsOf(new_pushes).size());

  const auto new_state = Pusher().TEST_GetTargetState(TsUuid(0));
  const auto old_state = Pusher().TEST_GetTargetState(TsUuid(1));
  ASSERT_TRUE(new_state && new_state->position);
  ASSERT_TRUE(old_state && old_state->position);
  ASSERT_EQ(*new_state->position, *old_state->position);
  ASSERT_GE(new_state->position->index, result.end_index);

  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets), 2);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_caught_up), 2);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_max_target_lag_ops), 0);
  ASSERT_GE(
      PushCounter(METRIC_local_catalog_push_records),
      RecordsOf(new_pushes).size() + RecordsOf(old_pushes).size());
  ASSERT_GT(PushCounter(METRIC_local_catalog_push_bytes), 0);
  ASSERT_GT(PushStatsCount(METRIC_local_catalog_push_batch_bytes), 0);
  const auto mem_tracker = PushMemTracker();
  ASSERT_TRUE(mem_tracker);
  ASSERT_GT(mem_tracker->peak_consumption(), 0);
  ASSERT_GE(
      mem_tracker->peak_consumption(),
      PushMetric<EventStats>(METRIC_local_catalog_push_batch_bytes).MaxValue());
  ASSERT_EQ(mem_tracker->consumption(), 0);
}

// Copies at the same position share each batch of a long catch up, and both catch up with one push
// in flight at a time.
TEST_F(PgLocalCatalogPushTwoCopiesTest, ManyBatchesWithOneRpcInFlight) {
  const auto from = ASSERT_RESULT(FallBehindInSmallBatches());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_push_max_inflight_rpcs) = 1;
  const auto rpcs = PushCounter(METRIC_local_catalog_push_rpcs);
  const auto batches = PushStatsCount(METRIC_local_catalog_push_batch_bytes);

  const auto result = ASSERT_RESULT(RunCycleUntilCaughtUp());
  const auto pushes0 = LocalCatalogService(0).TEST_TakeRecordedPushes();
  const auto pushes1 = LocalCatalogService(1).TEST_TakeRecordedPushes();
  ASSERT_NO_FATALS(CheckBatchChain(pushes0, from, result));
  ASSERT_NO_FATALS(CheckBatchChain(pushes1, from, result));
  ASSERT_EQ(pushes0.size(), pushes1.size());
  for (size_t i = 0; i != pushes0.size(); ++i) {
    ASSERT_EQ(pushes0[i].ShortDebugString(), pushes1[i].ShortDebugString());
  }

  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_rpcs) - rpcs, 2 * std::ssize(pushes0));
  ASSERT_EQ(PushStatsCount(METRIC_local_catalog_push_batch_bytes) - batches, pushes0.size());
  ASSERT_OK(WaitForMemoryReleased());
}

// A cycle whose batch cannot be built fails without sending to the copies, or building the same
// batch for the other copy.
TEST_F(PgLocalCatalogPushTwoCopiesTest, FailedBatchBuildEndsCycle) {
  ASSERT_OK(SeedCopies());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto rpcs = PushCounter(METRIC_local_catalog_push_rpcs);
  const auto failed_builds = Pusher().TEST_NumFailedBatchBuilds();

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_fail_batch_build) = true;
  auto restore = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_fail_batch_build) = false;
  });
  ASSERT_NOK(Pusher().TEST_RunCycle());

  ASSERT_EQ(Pusher().TEST_NumFailedBatchBuilds() - failed_builds, 1);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_rpcs), rpcs);
}

// A push that fails for one copy does not stop the other copy from catching up in the same cycle.
TEST_F(PgLocalCatalogPushTwoCopiesTest, FailedPushLeavesOtherCopyCatchingUp) {
  ASSERT_OK(SeedCopies());
  const auto other = OtherTsIndex();
  LocalCatalogService(other).TEST_SetFailPushes(true);
  auto restore = ScopeExit([this, other] { LocalCatalogService(other).TEST_SetFailPushes(false); });
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto rpc_failures = PushCounter(METRIC_local_catalog_push_rpc_failures);

  const auto result = ASSERT_RESULT(Pusher().TEST_RunCycle());
  ASSERT_TRUE(result);
  ASSERT_EQ(result->caught_up_ts_uuids, std::vector{TsUuid(kPgTsIndex)});
  ASSERT_GT(PushCounter(METRIC_local_catalog_push_rpc_failures), rpc_failures);
  ASSERT_FALSE(LocalCatalogService(kPgTsIndex).TEST_TakeRecordedPushes().empty());
  ASSERT_TRUE(LocalCatalogService(other).TEST_TakeRecordedPushes().empty());
}

// A tserver that shuts down gives up its lease and is no longer pushed to, while the other copy
// is still caught up.
TEST_F(PgLocalCatalogPushTwoCopiesTest, TserverThatLeavesIsDropped) {
  ASSERT_OK(SeedCopies());
  const auto other = OtherTsIndex();
  const auto leaving_uuid = TsUuid(other);
  const std::vector<std::string> staying_uuids = {TsUuid(kPgTsIndex)};
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets), 2);
  cluster_->mini_tablet_server(other)->Shutdown();

  ASSERT_RESULT(RunCycleUntil([this, &staying_uuids, &leaving_uuid](const auto& result) {
    return result.caught_up_ts_uuids == staying_uuids &&
           !Pusher().TEST_GetTargetState(leaving_uuid);
  }));
  ASSERT_FALSE(Pusher().TEST_GetTargetState(leaving_uuid));
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets), 1);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_caught_up), 1);
}

// A tserver that restarts takes a new lease with a copy that has nothing to build on, and is
// reseeded.
TEST_F(PgLocalCatalogPushTwoCopiesTest, RestartedTserverIsReseeded) {
  ASSERT_OK(SeedCopies());
  const auto other = OtherTsIndex();
  ASSERT_OK(cluster_->mini_tablet_server(other)->Restart());
  ASSERT_OK(cluster_->mini_tablet_server(other)->WaitStarted());
  ASSERT_OK(StartLease(other));
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds);

  ASSERT_OK(WaitFor(
      [this, other]() -> Result<bool> {
        auto cycle = Pusher().TEST_RunCycle();
        if (!cycle.ok() && !cycle.status().IsTryAgain()) {
          return cycle.status();
        }
        return std::ranges::any_of(
            LocalCatalogService(other).TEST_TakeRecordedPushes(),
            [](const auto& push) { return push.reseed_required(); });
      },
      60s * kTimeMultiplier, "Restarted copy reseeded"));
  ASSERT_GT(PushCounter(METRIC_local_catalog_push_reseeds), reseeds);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets), 2);
}

// A tserver that joins and takes a lease becomes a target, and its copy is caught up from the
// position it answers with.
TEST_F(PgLocalCatalogPushTwoCopiesTest, JoiningTserverIsCaughtUp) {
  ASSERT_OK(SeedCopies());
  ASSERT_OK(cluster_->AddTabletServer());
  const auto joined = cluster_->num_tablet_servers() - 1;
  const auto position = ASSERT_RESULT(CommittedOpId());
  LocalCatalogService(joined).TEST_SetPosition(position);
  ASSERT_OK(StartLease(joined));

  const auto result = ASSERT_RESULT(RunCycleUntilCaughtUp());
  ASSERT_TRUE(std::ranges::count(result.caught_up_ts_uuids, TsUuid(joined)));
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets), 3);
  const auto state = Pusher().TEST_GetTargetState(TsUuid(joined));
  ASSERT_TRUE(state && state->position);
  ASSERT_GE(state->position->index, result.end_index);
  ASSERT_GE(state->safe_time, result.safe_time);
}

// A tserver started without the local catalog has no service to push to, and is counted as a target
// without a copy while the other copies are caught up.
TEST_F(PgLocalCatalogPushTwoCopiesTest, TserverWithoutLocalCatalogHasNoCopy) {
  ASSERT_OK(SeedCopies());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_local_tserver_catalog) = false;
  ASSERT_OK(cluster_->AddTabletServer());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_local_tserver_catalog) = true;
  const auto joined = cluster_->num_tablet_servers() - 1;
  const auto joined_uuid = TsUuid(joined);
  ASSERT_EQ(cluster_->mini_tablet_server(joined)->server()->TEST_GetLocalCatalogService(), nullptr);
  ASSERT_OK(StartLease(joined));
  const auto rpc_failures = PushCounter(METRIC_local_catalog_push_rpc_failures);

  auto expected = std::vector{TsUuid(0), TsUuid(1)};
  std::ranges::sort(expected);
  ASSERT_RESULT(RunCycleUntil([this, &expected](const auto& result) {
    auto caught_up = result.caught_up_ts_uuids;
    std::ranges::sort(caught_up);
    return caught_up == expected &&
           PushGauge(METRIC_local_catalog_push_targets_without_copy) == 1;
  }));
  const auto state = Pusher().TEST_GetTargetState(joined_uuid);
  ASSERT_TRUE(state);
  ASSERT_FALSE(state->position);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets), 3);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_caught_up), 2);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_rpc_failures), rpc_failures);

  // The tserver without the service is not pushed to again under the same lease, even once the WAL
  // moves.
  LocalCatalogService(0).TEST_TakeRecordedPushes();
  LocalCatalogService(1).TEST_TakeRecordedPushes();
  const auto rpcs = PushCounter(METRIC_local_catalog_push_rpcs);
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  ASSERT_RESULT(RunCycleUntil([&expected](const auto& result) {
    auto caught_up = result.caught_up_ts_uuids;
    std::ranges::sort(caught_up);
    return caught_up == expected;
  }));
  const auto pushes = std::ssize(LocalCatalogService(0).TEST_TakeRecordedPushes()) +
                      std::ssize(LocalCatalogService(1).TEST_TakeRecordedPushes());
  ASSERT_GT(pushes, 0);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_rpcs) - rpcs, pushes);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_without_copy), 1);
}

// With object locking off, the targets are the holders of the YSQL operation lease.
class PgLocalCatalogPushLegacyTest : public PgLocalCatalogPushTwoCopiesTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql_operation_lease) = true;
    PgLocalCatalogPushTwoCopiesTest::SetUp();
  }

  bool UseLegacyDdlMode() override { return true; }
};

// Every lease holder is a target, and a DDL reaches every copy with a safe time at or after its
// commit.
TEST_F(PgLocalCatalogPushLegacyTest, DdlReachesEveryCopy) {
  ASSERT_OK(SeedCopies());
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets), 2);
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));

  const auto result = ASSERT_RESULT(RunCycleUntilCaughtUp());
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    SCOPED_TRACE(Format("tserver $0", i));
    const auto commit =
        FindCommit(RecordsOf(LocalCatalogService(i).TEST_TakeRecordedPushes()), "local_catalog_t");
    ASSERT_TRUE(commit);
    ASSERT_GE(result.safe_time, *commit);
  }
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_caught_up), 2);
}

// Without object locking, the master does not push while the YSQL operation lease or invalidation
// messages are off.
TEST_F(PgLocalCatalogPushLegacyTest, GateOffPushesNothing) {
  ASSERT_OK(SeedCopies());
  const auto rpcs = PushCounter(METRIC_local_catalog_push_rpcs);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_invalidation_messages) = false;
  ASSERT_FALSE(ASSERT_RESULT(Pusher().TEST_RunCycle()));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_invalidation_messages) = true;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql_operation_lease) = false;
  ASSERT_FALSE(ASSERT_RESULT(Pusher().TEST_RunCycle()));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql_operation_lease) = true;

  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_rpcs), rpcs);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets), 0);
}

// After a master leader change, the new leader pushes to the copies from their positions, with a
// safe time past the old leader's, and the old leader reports no targets and no lag.
class PgLocalCatalogPushFailoverTest : public PgLocalCatalogPushTest {
 protected:
  size_t NumMasters() override { return 3; }

  // Waits for a master other than the given one to lead.
  Status WaitForOtherLeader(master::MiniMaster* old_leader) {
    const auto old_leader_uuid = old_leader->permanent_uuid();
    return WaitFor(
        [this, &old_leader_uuid]() -> Result<bool> {
          auto leader = cluster_->GetLeaderMiniMaster();
          return leader.ok() && (*leader)->permanent_uuid() != old_leader_uuid;
        },
        30s * kTimeMultiplier, "New master leader");
  }

  Status StepDownLeader(master::MiniMaster* old_leader) {
    VERIFY_RESULT(cluster_->StepDownMasterLeader());
    return WaitForOtherLeader(old_leader);
  }

  // Runs a cycle on the master's pusher on another thread.
  std::future<Result<std::optional<PushCycleResult>>> RunCycleAsync(master::MiniMaster* master) {
    return std::async(
        std::launch::async,
        [pusher = master->catalog_manager_impl().sys_catalog_pusher()] {
          return pusher->TEST_RunCycle();
        });
  }
};

TEST_F(PgLocalCatalogPushFailoverTest, NewLeaderPushesFromCopyPositions) {
  ASSERT_OK(SeedCopies());
  const auto before = ASSERT_RESULT(RunCycleUntilCaughtUp());
  auto* old_leader = &LeaderMaster();
  const auto position = Pusher().TEST_GetTargetState(TsUuid(0));
  ASSERT_TRUE(position && position->position);
  LocalCatalogService().TEST_TakeRecordedPushes();

  ASSERT_OK(StepDownLeader(old_leader));

  const auto after = ASSERT_RESULT(RunCycleUntilCaughtUp());
  ASSERT_GT(after.safe_time, before.safe_time);
  const auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  ASSERT_TRUE(std::ranges::none_of(pushes, [](const auto& push) {
    return push.reseed_required();
  }));
  ASSERT_FALSE(pushes.empty());
  ASSERT_EQ(OpId::FromPB(pushes.front().from_op_id()), *position->position);

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  ASSERT_RESULT(RunCycleUntilCaughtUp());
  ASSERT_TRUE(FindCommit(RecordsOf(LocalCatalogService().TEST_TakeRecordedPushes()),
                         "local_catalog_t"));

  // The old leader learns that it is not the leader on its next cycle.
  ASSERT_FALSE(ASSERT_RESULT(Pusher(old_leader).TEST_RunCycle()));
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets, old_leader), 0);
  ASSERT_EQ(
      PushGauge<FunctionGauge>(METRIC_local_catalog_push_safe_time_lag_ms, old_leader), 0);
}

// A new leader pushes to the copies once it has loaded the catalog, without waiting for the push
// interval.
TEST_F(PgLocalCatalogPushFailoverTest, NewLeaderPushesWithoutWaiting) {
  ASSERT_OK(SeedCopies());
  const auto before = ASSERT_RESULT(RunCycleUntilCaughtUp());
  ASSERT_OK(StepDownLeader(&LeaderMaster()));

  ASSERT_OK(WaitFor(
      [this, &before] {
        const auto state = Pusher().TEST_GetTargetState(TsUuid(0));
        return state && state->safe_time.is_valid() && state->safe_time > before.safe_time;
      },
      30s * kTimeMultiplier, "New leader pushes"));
}

// A leader that loses its lease for a while is still the leader: its cycles push nothing and are
// retried without counting a failure, and its gauges keep the targets and the copies' lag. The lag
// grows even when the last cycle before the lapse found the copies current and was skipped.
TEST_F(PgLocalCatalogPushFailoverTest, LeaseLapseKeepsGauges) {
  ASSERT_OK(SeedCopies());
  auto* leader = &LeaderMaster();
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets, leader), 1);
  const auto skipped = PushCounter(METRIC_local_catalog_push_cycles_skipped, leader);
  ASSERT_OK(WaitFor(
      [this, leader, skipped]() -> Result<bool> {
        RETURN_NOT_OK(Pusher(leader).TEST_RunCycle(/* skip_if_wal_unchanged = */ true));
        return PushCounter(METRIC_local_catalog_push_cycles_skipped, leader) > skipped;
      },
      30s * kTimeMultiplier, "Cycle skipped"));
  ASSERT_EQ(PushGauge<FunctionGauge>(METRIC_local_catalog_push_safe_time_lag_ms, leader), 0);
  for (size_t i = 0; i != cluster_->num_masters(); ++i) {
    if (cluster_->mini_master(i) != leader) {
      cluster_->mini_master(i)->Shutdown();
    }
  }
  auto consensus = ASSERT_RESULT(leader->sys_catalog().tablet_peer()->GetRaftConsensus());
  ASSERT_OK(WaitFor(
      [&consensus] { return consensus->LeaderTerm() == OpId::kUnknownTerm; },
      30s * kTimeMultiplier, "Leader lease lapsed"));
  ASSERT_EQ(consensus->role(), PeerRole::LEADER);

  const auto failures = PushCounter(METRIC_local_catalog_push_cycle_failures, leader);
  const auto cycle = Pusher(leader).TEST_RunCycle();
  ASSERT_NOK(cycle);
  ASSERT_TRUE(cycle.status().IsTryAgain()) << cycle.status();
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_cycle_failures, leader), failures);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets, leader), 1);
  ASSERT_GT(PushGauge<FunctionGauge>(METRIC_local_catalog_push_safe_time_lag_ms, leader), 0);
}

// A cycle that finds the leader changed after it resolved intents ends without pushing, as on a
// master that is not the leader, and is not a failure.
TEST_F(PgLocalCatalogPushFailoverTest, LeaderChangeBeforePushEndsCycle) {
  ASSERT_OK(SeedCopies());
  auto* old_leader = &LeaderMaster();
  const auto cycles = PushCounter(METRIC_local_catalog_push_cycles, old_leader);
  const auto failures = PushCounter(METRIC_local_catalog_push_cycle_failures, old_leader);
  const auto waits = PushStatsCount(METRIC_local_catalog_push_resolve_intents_wait, old_leader);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_delay_before_term_check_ms) =
      5000 * kTimeMultiplier;

  auto cycle = RunCycleAsync(old_leader);
  ASSERT_OK(WaitFor(
      [&] {
        return PushStatsCount(METRIC_local_catalog_push_resolve_intents_wait, old_leader) > waits;
      },
      30s * kTimeMultiplier, "Cycle resolved intents"));
  ASSERT_OK(StepDownLeader(old_leader));

  ASSERT_FALSE(ASSERT_RESULT(cycle.get()));
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_cycles, old_leader), cycles);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_cycle_failures, old_leader), failures);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets, old_leader), 0);
  ASSERT_TRUE(LocalCatalogService().TEST_TakeRecordedPushes().empty());
}

// A master that stops being the leader during a cycle does not reseed a copy, and the cycle ends
// as on a master that is not the leader, without counting a failure.
TEST_F(PgLocalCatalogPushFailoverTest, OldLeaderDoesNotReseed) {
  ASSERT_OK(SeedCopies());
  auto* old_leader = &LeaderMaster();
  const auto committed = ASSERT_RESULT(CommittedOpId());
  LocalCatalogService().TEST_SetPosition(OpId(committed.term + 1, committed.index - 1));
  const auto cycles = PushCounter(METRIC_local_catalog_push_cycles, old_leader);
  const auto failures = PushCounter(METRIC_local_catalog_push_cycle_failures, old_leader);
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds, old_leader);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_delay_before_send_ms) =
      5000 * kTimeMultiplier;

  auto cycle = RunCycleAsync(old_leader);
  ASSERT_OK(WaitFor(
      [&] { return PushCounter(METRIC_local_catalog_push_cycles, old_leader) > cycles; },
      30s * kTimeMultiplier, "Cycle passed the term check"));
  ASSERT_OK(StepDownLeader(old_leader));

  ASSERT_FALSE(ASSERT_RESULT(cycle.get()));
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_cycle_failures, old_leader), failures);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_reseeds, old_leader), reseeds);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets, old_leader), 0);
  ASSERT_TRUE(LocalCatalogService().TEST_TakeRecordedPushes().empty());
}

class PgLocalCatalogPushFailoverTwoCopiesTest : public PgLocalCatalogPushFailoverTest {
 protected:
  size_t NumTabletServers() override { return 2; }

  void SetUp() override {
    PgLocalCatalogPushFailoverTest::SetUp();
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      if (i != kPgTsIndex) {
        // Only the tserver running postgres takes a YSQL operation lease on its own.
        ASSERT_OK(cluster_->mini_tablet_server(i)->server()->StartYSQLLeaseRefresher());
      }
    }
  }
};

// A reseed built for one copy is not sent to another copy at the same position once the master
// stops being the leader, and the cycle ends as on a master that is not the leader.
TEST_F(PgLocalCatalogPushFailoverTwoCopiesTest, OldLeaderDoesNotSendSharedReseed) {
  ASSERT_OK(SeedCopies());
  auto* old_leader = &LeaderMaster();
  const auto committed = ASSERT_RESULT(CommittedOpId());
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    LocalCatalogService(i).TEST_SetPosition(OpId(committed.term + 1, committed.index - 1));
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_push_max_inflight_rpcs) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_reseed_answer_delay_ms) =
      5000 * kTimeMultiplier;
  const auto failures = PushCounter(METRIC_local_catalog_push_cycle_failures, old_leader);
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds, old_leader);

  auto cycle = RunCycleAsync(old_leader);
  ASSERT_OK(WaitFor(
      [&] { return PushCounter(METRIC_local_catalog_push_reseeds, old_leader) > reseeds; },
      30s * kTimeMultiplier, "First reseed sent"));
  ASSERT_OK(StepDownLeader(old_leader));

  ASSERT_FALSE(ASSERT_RESULT(cycle.get()));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_reseed_answer_delay_ms) = 0;
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_reseeds, old_leader), reseeds + 1);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_cycle_failures, old_leader), failures);
}

class PgLocalCatalogPushFailoverLogGcTest : public PgLocalCatalogPushFailoverTest {
 protected:
  void SetUp() override {
    // Applies to the system catalog tablet only when its master starts.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_retryable_request_timeout_secs) = 0;
    PgLocalCatalogPushFailoverTest::SetUp();
  }
};

// A master that leads again pushes from where the copies are, not from what they answered in its
// earlier term, so a copy that another leader moved on is not reseeded once this master's log no
// longer holds the position it last knew.
TEST_F(PgLocalCatalogPushFailoverLogGcTest, ReturningLeaderDoesNotReseedFromOldPosition) {
  const auto old_position = ASSERT_RESULT(SeedCopies());
  auto* first_leader = &LeaderMaster();
  ASSERT_OK(StepDownLeader(first_leader));

  const auto saved_seconds = FLAGS_log_min_seconds_to_retain;
  const auto saved_segments = FLAGS_log_min_segments_to_retain;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_min_seconds_to_retain) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_min_segments_to_retain) = 1;
  auto tablet_peer = first_leader->sys_catalog().tablet_peer();
  auto consensus = ASSERT_RESULT(tablet_peer->GetRaftConsensus());
  auto conn = ASSERT_RESULT(Connect());
  int table_idx = 0;
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        RETURN_NOT_OK(conn.ExecuteFormat(
            "CREATE TABLE local_catalog_t$0 (k INT PRIMARY KEY)", table_idx++));
        RETURN_NOT_OK(VERIFY_RESULT(tablet_peer->shared_tablet())->Flush(
            tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
        RETURN_NOT_OK(tablet_peer->RunLogGC(/* rollover = */ true));
        auto op_id = consensus->LookupOpId(old_position.index);
        return !op_id.ok() && op_id.status().IsNotFound();
      },
      60s * kTimeMultiplier, "First leader's log collected past the copy's position"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_min_seconds_to_retain) = saved_seconds;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_min_segments_to_retain) = saved_segments;

  // The other leader moves the copy past old_position.
  ASSERT_RESULT(RunCycleUntilCaughtUp());
  LocalCatalogService().TEST_TakeRecordedPushes();

  ASSERT_RESULT(cluster_->StepDownMasterLeader(first_leader->permanent_uuid()));
  ASSERT_OK(WaitFor(
      [this, first_leader]() -> Result<bool> {
        auto leader = cluster_->GetLeaderMiniMaster();
        return leader.ok() && *leader == first_leader;
      },
      30s * kTimeMultiplier, "First leader leads again"));
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds, first_leader);

  ASSERT_RESULT(RunCycleUntilCaughtUp());
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_reseeds, first_leader), reseeds);
  ASSERT_TRUE(std::ranges::none_of(LocalCatalogService().TEST_TakeRecordedPushes(),
                                   [](const auto& push) { return push.reseed_required(); }));
}

// A pusher that shuts down with a push in flight stops without waiting for the answer, and then
// reports no targets and no lag. The next leader catches the copy up.
TEST_F(PgLocalCatalogPushFailoverTest, ShutdownWithPushInFlight) {
  ASSERT_OK(SeedCopies());
  auto* old_leader = &LeaderMaster();
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const int32_t delay_ms = 5000 * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_answer_delay_ms) = delay_ms;
  const auto rpcs = PushCounter(METRIC_local_catalog_push_rpcs, old_leader);
  const auto answered = LocalCatalogService().TEST_NumAnswered();

  auto pusher = old_leader->catalog_manager_impl().sys_catalog_pusher();
  auto cycle = RunCycleAsync(old_leader);
  ASSERT_OK(WaitFor(
      [&] { return PushCounter(METRIC_local_catalog_push_rpcs, old_leader) > rpcs; },
      30s * kTimeMultiplier, "Push in flight"));
  const auto start = CoarseMonoClock::Now();
  pusher->CompleteShutdown();
  ASSERT_LT(CoarseMonoClock::Now() - start, delay_ms * 1ms);
  const auto result = cycle.get();
  ASSERT_NOK(result);
  ASSERT_TRUE(result.status().IsShutdownInProgress()) << result.status();
  ASSERT_EQ(PushMemTracker()->consumption(), 0);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets, old_leader), 0);
  ASSERT_EQ(
      PushGauge<FunctionGauge>(METRIC_local_catalog_push_safe_time_lag_ms, old_leader), 0);

  // The answer arrives after the pusher has shut down.
  ASSERT_OK(WaitFor(
      [this, answered] { return LocalCatalogService().TEST_NumAnswered() > answered; },
      delay_ms * 2ms, "Push answered"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_answer_delay_ms) = 0;
  pusher.reset();
  ASSERT_OK(StepDownLeader(old_leader));
  ASSERT_RESULT(RunCycleUntilCaughtUp());
  ASSERT_TRUE(FindCommit(RecordsOf(LocalCatalogService().TEST_TakeRecordedPushes()),
                         "local_catalog_t"));
}

// Push cycles run on the timer.
class PgLocalCatalogPushTimerTest : public PgLocalCatalogPushTest {
 protected:
  int32_t PushIntervalMs() override { return 200; }
};

// A write by the master alone, outside any transaction, reaches the copy on the timer.
TEST_F(PgLocalCatalogPushTimerTest, MasterWriteArrivesOnTimer) {
  ASSERT_OK(SeedCopies());
  ASSERT_OK(client_->CreateNamespaceIfNotExists("local_catalog_ks", YQLDatabase::YQL_DATABASE_CQL));
  std::vector<RecordPB> records;
  ASSERT_OK(WaitFor(
      [this, &records] {
        auto pushed = RecordsOf(LocalCatalogService().TEST_TakeRecordedPushes());
        records.insert(records.end(), pushed.begin(), pushed.end());
        return HasNonTransactionalRow(records, "local_catalog_ks");
      },
      30s * kTimeMultiplier, "Namespace write pushed"));
}

// A copy that a cycle left behind is caught up on the timer although the WAL has not moved.
TEST_F(PgLocalCatalogPushTimerTest, TimerCatchesUpCopyLeftBehind) {
  const auto position = ASSERT_RESULT(SeedCopies());
  // The push fails, so the cycle leaves the copy without the cycle's safe time.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_pushes) = true;
  const auto rpc_failures = PushCounter(METRIC_local_catalog_push_rpc_failures);
  const auto result = ASSERT_RESULT(Pusher().TEST_RunCycle());
  ASSERT_TRUE(result);
  ASSERT_TRUE(result->caught_up_ts_uuids.empty());
  ASSERT_GT(PushCounter(METRIC_local_catalog_push_rpc_failures), rpc_failures);
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_caught_up), 0);
  ASSERT_OK(WaitForMemoryReleased());

  LocalCatalogService().TEST_TakeRecordedPushes();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_pushes) = false;
  ASSERT_OK(WaitFor(
      [this, &position] {
        return std::ranges::any_of(
            LocalCatalogService().TEST_TakeRecordedPushes(), [&position](const auto& push) {
              return OpId::FromPB(push.from_op_id()) == position && push.has_safe_time() &&
                     OpId::FromPB(push.to_op_id()) == position;
            });
      },
      30s * kTimeMultiplier, "Copy caught up on the timer"));
}

// A tserver that keeps no copy is pushed to on the timer only once the WAL moves.
TEST_F(PgLocalCatalogPushTimerTest, TimerSkipsTargetWithoutCopy) {
  ASSERT_OK(SeedCopies());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_record_pushes) = false;
  ASSERT_RESULT(Pusher().TEST_RunCycle());
  auto state = Pusher().TEST_GetTargetState(TsUuid(0));
  ASSERT_TRUE(state);
  ASSERT_FALSE(state->position);

  // The copy appears without a new lease.
  const auto position = ASSERT_RESULT(CommittedOpId());
  LocalCatalogService().TEST_SetPosition(position);
  const auto skipped = PushCounter(METRIC_local_catalog_push_cycles_skipped);
  const auto rpcs = PushCounter(METRIC_local_catalog_push_rpcs);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_record_pushes) = true;
  ASSERT_OK(WaitFor(
      [this, skipped] {
        return PushCounter(METRIC_local_catalog_push_cycles_skipped) >= skipped + 5;
      },
      30s * kTimeMultiplier, "Timer cycles skipped"));
  ASSERT_EQ(ASSERT_RESULT(CommittedOpId()), position) << "The WAL moved during the check";
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_rpcs), rpcs);
  ASSERT_TRUE(LocalCatalogService().TEST_TakeRecordedPushes().empty());
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_without_copy), 1);
  ASSERT_EQ(PushGauge<FunctionGauge>(METRIC_local_catalog_push_safe_time_lag_ms), 0);

  ASSERT_OK(client_->CreateNamespaceIfNotExists("local_catalog_ks", YQLDatabase::YQL_DATABASE_CQL));
  ASSERT_OK(WaitFor(
      [this, &position] {
        return std::ranges::any_of(
            LocalCatalogService().TEST_TakeRecordedPushes(), [&position](const auto& push) {
              return OpId::FromPB(push.from_op_id()) == position && push.has_safe_time();
            });
      },
      30s * kTimeMultiplier, "Copy caught up once the WAL moved"));
}

// The lag gauges grow while a copy is left behind, and drop to 0 once it is caught up and the WAL
// is idle.
TEST_F(PgLocalCatalogPushTimerTest, LagGaugesTrackCopyLeftBehind) {
  ASSERT_OK(SeedCopies());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_pushes) = true;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto batches = PushStatsCount(METRIC_local_catalog_push_batch_bytes);
  ASSERT_RESULT(Pusher().TEST_RunCycle());
  ASSERT_GT(PushStatsCount(METRIC_local_catalog_push_batch_bytes), batches);
  ASSERT_OK(WaitForMemoryReleased());
  ASSERT_GT(PushGauge(METRIC_local_catalog_push_max_target_lag_ops), 0);
  ASSERT_OK(WaitFor(
      [this] {
        return PushGauge<FunctionGauge>(METRIC_local_catalog_push_safe_time_lag_ms) > 0;
      },
      30s * kTimeMultiplier, "Safe time lag grows"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_pushes) = false;
  ASSERT_OK(WaitFor(
      [this] {
        return PushGauge(METRIC_local_catalog_push_max_target_lag_ops) == 0 &&
               PushGauge<FunctionGauge>(METRIC_local_catalog_push_safe_time_lag_ms) == 0;
      },
      30s * kTimeMultiplier, "Lag gauges drop to 0"));
}

// A master started without the local catalog has no pusher and no push metrics, and pushes
// nothing to a tserver that keeps a copy.
class PgLocalCatalogMasterOffTest : public PgLocalCatalogTest {
 protected:
  void SetUp() override {
    ToggleDDLMode(/* use_legacy = */ false);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_invalidation_messages) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_record_pushes) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_check_broadcast_address) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
    PgLocalCatalogTest::SetUp();
  }

  bool LocalCatalogEnabled() override { return false; }
  int32_t PushIntervalMs() override { return 200; }
  size_t NumTabletServers() override { return 2; }
};

TEST_F(PgLocalCatalogMasterOffTest, MasterWithoutLocalCatalogPushesNothing) {
  auto* master = cluster_->mini_master();
  ASSERT_EQ(master->catalog_manager_impl().sys_catalog_pusher(), nullptr);
  ASSERT_FALSE(static_cast<bool>(master->master()->metric_entity_cluster()->FindOrNull<Counter>(
      METRIC_local_catalog_push_cycles)));
  ASSERT_FALSE(master->master()->mem_tracker()->FindChild("SysCatalogPusher"));

  // A tserver restarted with the local catalog keeps a copy and holds a lease.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_local_tserver_catalog) = true;
  const size_t ts_idx = kPgTsIndex == 0 ? 1 : 0;
  auto* ts = cluster_->mini_tablet_server(ts_idx);
  ASSERT_OK(ts->Restart());
  ASSERT_OK(ts->WaitStarted());
  ASSERT_OK(ts->server()->StartYSQLLeaseRefresher());
  auto consensus = ASSERT_RESULT(master->sys_catalog().tablet_peer()->GetRaftConsensus());
  LocalCatalogService(ts_idx).TEST_SetPosition(consensus->GetLastCommittedOpId());

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  SleepFor(10 * PushIntervalMs() * 1ms * kTimeMultiplier);
  ASSERT_TRUE(LocalCatalogService(ts_idx).TEST_TakeRecordedPushes().empty());
}

// Keeps the log lines that contain a pattern.
class MatchingLogSink : public google::LogSink {
 public:
  explicit MatchingLogSink(std::string pattern) : pattern_(std::move(pattern)) {
    google::AddLogSink(this);
  }

  ~MatchingLogSink() override { google::RemoveLogSink(this); }

  void send(
      google::LogSeverity severity, const char* full_filename, const char* base_filename, int line,
      const struct ::tm* tm_time, const char* message, size_t message_len) override {
    std::string_view text(message, message_len);
    if (text.find(pattern_) == std::string_view::npos) {
      return;
    }
    std::lock_guard lock(mutex_);
    lines_.emplace_back(text);
  }

  std::vector<std::string> lines() const {
    std::lock_guard lock(mutex_);
    return lines_;
  }

  size_t size() const {
    std::lock_guard lock(mutex_);
    return lines_.size();
  }

 private:
  const std::string pattern_;
  mutable std::mutex mutex_;
  std::vector<std::string> lines_ GUARDED_BY(mutex_);
};

// Tservers that keep a copy of the catalog. Tablet server kCopyTsIndex runs no postgres, so tests
// restart it to bootstrap its copy again.
class PgLocalCatalogCopyTest : public PgLocalCatalogPushTest {
 protected:
  static constexpr size_t kCopyTsIndex = kPgTsIndex == 0 ? 1 : 0;
  using CopyState = tserver::LocalCatalogCopyState;

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_bootstrap_retry_max_backoff_ms) = 1000;
    PgLocalCatalogPushTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_record_pushes) = false;
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      ASSERT_OK(WaitForCopyState(CopyState::kOpen, i));
    }
  }

  bool CopyEnabled() override { return true; }
  size_t NumTabletServers() override { return 2; }

  tserver::MiniTabletServer& CopyTs(size_t ts_idx = kCopyTsIndex) {
    return *cluster_->mini_tablet_server(ts_idx);
  }

  tserver::LocalCatalogCopy& Copy(size_t ts_idx = kCopyTsIndex) {
    auto* copy = CopyTs(ts_idx).server()->TEST_GetLocalCatalogCopy();
    CHECK(copy);
    return *copy;
  }

  Status WaitForCopyState(
      CopyState state, size_t ts_idx = kCopyTsIndex,
      MonoDelta timeout = MonoDelta::FromSeconds(120) * kTimeMultiplier) {
    return WaitFor(
        [this, state, ts_idx] { return Copy(ts_idx).state() == state; }, timeout,
        Format("Copy on tserver $0 in state $1", ts_idx, state));
  }

  int64_t CopyCounter(const CounterPrototype& prototype, size_t ts_idx = kCopyTsIndex) {
    auto counter = CopyTs(ts_idx).server()->metric_entity()->FindOrNull<Counter>(prototype);
    CHECK(counter) << prototype.name();
    return counter->value();
  }

  // Restarts the tserver, which deletes its copy and bootstraps it again.
  Status RestartCopyTs() {
    RETURN_NOT_OK(CopyTs().Restart());
    return CopyTs().WaitStarted();
  }

  // A wait for the copy's safe time that has been started.
  struct CopySafeTimeWait {
    std::future<Status> future;
    MonoDelta timeout;

    // Returns the status the callback was called with.
    Status Get() {
      if (future.wait_for((timeout + 10s * kTimeMultiplier).ToSteadyDuration()) !=
          std::future_status::ready) {
        return STATUS(IllegalState, "The callback was not called by its deadline");
      }
      return future.get();
    }
  };

  // Starts a wait until the copy holds every catalog change committed at or before `time`.
  CopySafeTimeWait StartCopySafeTimeWait(
      HybridTime time, MonoDelta timeout = 30s * kTimeMultiplier, size_t ts_idx = kCopyTsIndex) {
    auto promise = std::make_shared<std::promise<Status>>();
    auto future = promise->get_future();
    Copy(ts_idx).WaitForSafeTime(
        time, CoarseMonoClock::Now() + timeout,
        [promise](const Status& status) { promise->set_value(status); });
    return {.future = std::move(future), .timeout = timeout};
  }

  Status WaitForCopySafeTime(
      HybridTime time, MonoDelta timeout = 30s * kTimeMultiplier, size_t ts_idx = kCopyTsIndex) {
    return StartCopySafeTimeWait(time, timeout, ts_idx).Get();
  }

  // Sets the pause flag and waits until the copy pauses at it.
  Status WaitForPause(bool* flag, const std::string& name, const std::function<Status()>& action) {
    MatchingLogSink sink("Pausing at " + name);
    ANNOTATE_UNPROTECTED_WRITE(*flag) = true;
    RETURN_NOT_OK(action());
    return WaitFor(
        [&sink] { return sink.size() > 0; }, 60s * kTimeMultiplier, "Copy paused at " + name);
  }
};

// Compactions change the raw key-value pairs without changing what they hold.
class PgLocalCatalogCopyNoCompactionsTest : public PgLocalCatalogCopyTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
    PgLocalCatalogCopyTest::SetUp();
  }
};

class PgLocalCatalogCopyFailoverTest : public PgLocalCatalogCopyTest {
 protected:
  size_t NumMasters() override { return 3; }
};

// The copy is a tablet the tserver neither lists nor reports.
TEST_F(PgLocalCatalogCopyTest, CopyIsInvisible) {
  auto& ts = CopyTs();
  for (const auto& peer : ts.server()->tablet_manager()->GetTabletPeers()) {
    ASSERT_NE(peer->tablet_id(), kLocalCatalogTabletId);
  }
  ASSERT_NOK(ts.server()->tablet_manager()->GetTablet(kLocalCatalogTabletId));

  auto proxy = cluster_->GetTServerProxy<tserver::TabletServerServiceProxy>(kCopyTsIndex);
  tserver::ListTabletsRequestPB req;
  tserver::ListTabletsResponsePB resp;
  rpc::RpcController controller;
  controller.set_timeout(10s * kTimeMultiplier);
  ASSERT_OK(proxy.ListTablets(req, &resp, &controller));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
  for (const auto& entry : resp.status_and_schema()) {
    ASSERT_NE(entry.tablet_status().tablet_id(), kLocalCatalogTabletId);
  }

  // Heartbeats carry full and incremental tablet reports; let the master process a few of them.
  auto ts_desc = ASSERT_RESULT(LeaderMaster().master()->ts_manager()->LookupTSByUUID(
      ts.server()->permanent_uuid()));
  for (int i = 0; i != 3; ++i) {
    const auto previous = ts_desc->LastHeartbeatTime();
    ts.server()->heartbeater()->TriggerASAP();
    ASSERT_OK(WaitFor(
        [&ts_desc, previous] { return ts_desc->LastHeartbeatTime() > previous; },
        30s * kTimeMultiplier, "Heartbeat processed"));
  }
  ASSERT_NOK(LeaderMaster().catalog_manager().GetTabletInfo(kLocalCatalogTabletId));
}

// A tserver restarted without the copy keeps the copy's data on disk and does not open it.
TEST_F(PgLocalCatalogCopyTest, CopyIsNotOpenedWithFlagOff) {
  auto& ts = CopyTs();
  const auto meta_path =
      ASSERT_RESULT(ts.server()->fs_manager()->GetRaftGroupMetadataPath(kLocalCatalogTabletId));
  ASSERT_TRUE(Env::Default()->FileExists(meta_path));

  ts.Shutdown();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_local_tserver_catalog) = false;
  ASSERT_OK(ts.Start());
  ASSERT_OK(ts.WaitStarted());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_local_tserver_catalog) = true;

  ASSERT_EQ(ts.server()->TEST_GetLocalCatalogCopy(), nullptr);
  for (const auto& peer : ts.server()->tablet_manager()->GetTabletPeers()) {
    ASSERT_NE(peer->tablet_id(), kLocalCatalogTabletId);
  }
  ASSERT_NOK(ts.server()->tablet_manager()->GetTablet(kLocalCatalogTabletId));

  auto ts_desc = ASSERT_RESULT(LeaderMaster().master()->ts_manager()->LookupTSByUUID(
      ts.server()->permanent_uuid()));
  for (int i = 0; i != 3; ++i) {
    const auto previous = ts_desc->LastHeartbeatTime();
    ts.server()->heartbeater()->TriggerASAP();
    ASSERT_OK(WaitFor(
        [&ts_desc, previous] { return ts_desc->LastHeartbeatTime() > previous; },
        30s * kTimeMultiplier, "Heartbeat processed"));
  }
  ASSERT_TRUE(Env::Default()->FileExists(meta_path));
}

// The fields a master sets only for a restore, CDC, xCluster or stateful services are not checked:
// none can be set on the system catalog tablet here, so their checks could not fail.
TEST_F(PgLocalCatalogCopyTest, BootstrapResetsMasterState) {
  const std::string db_name = "local_catalog_db";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", db_name));
  client::SnapshotTestUtil snapshot_util;
  snapshot_util.SetProxy(&client_->proxy_cache());
  snapshot_util.SetCluster(cluster_.get());
  const auto schedule_id = ASSERT_RESULT(snapshot_util.CreateSchedule(
      nullptr, YQL_DATABASE_PGSQL, db_name, client::WaitSnapshot::kTrue, 1s * kTimeMultiplier,
      60s * kTimeMultiplier));
  const auto first_snap = ASSERT_RESULT(snapshot_util.WaitScheduleSnapshot(schedule_id));
  // Wait for a second snapshot. CreateReplicated adds the entry to snapshots_ before writing the
  // superblock; waiting for the next entry ensures the first entry's superblock flush is done.
  ASSERT_RESULT(snapshot_util.WaitScheduleSnapshot(
      schedule_id, HybridTime(first_snap.entry().snapshot_hybrid_time()).Incremented()));
  tablet::RaftGroupReplicaSuperBlockPB master_superblock;
  LeaderMaster().sys_catalog().tablet_peer()->tablet_metadata()->ToSuperBlock(&master_superblock);
  ASSERT_GT(master_superblock.kv_store().snapshot_schedules_size(), 0)
      << "The master's superblock has no schedule to reset";

  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  auto peer = Copy().TEST_tablet_peer();
  ASSERT_TRUE(peer);
  tablet::RaftGroupReplicaSuperBlockPB superblock;
  peer->tablet_metadata()->ToSuperBlock(&superblock);
  SCOPED_TRACE(superblock.ShortDebugString());
  ASSERT_EQ(superblock.raft_group_id(), kLocalCatalogTabletId);
  ASSERT_EQ(superblock.kv_store().kv_store_id(), kLocalCatalogTabletId);
  ASSERT_EQ(superblock.primary_table_id(), master::kSysCatalogTableId);
  ASSERT_EQ(superblock.kv_store().snapshot_schedules_size(), 0);
  ASSERT_GT(superblock.kv_store().tables_size(), 0);

  auto consensus = ASSERT_RESULT(peer->GetRaftConsensus());
  const auto config = consensus->CommittedConfig();
  ASSERT_EQ(config.peers_size(), 1) << config.ShortDebugString();
  ASSERT_EQ(config.peers(0).permanent_uuid(), CopyTs().server()->permanent_uuid());
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
}

namespace {

// Collects all key-value pairs from a tablet's regular RocksDB into a map.
Result<std::map<std::string, std::string>> RegularDbKvs(tablet::Tablet& tablet) {
  rocksdb::ReadOptions read_opts;
  read_opts.fill_cache = false;
  std::unique_ptr<rocksdb::Iterator> iter(tablet.regular_db()->NewIterator(read_opts));
  std::map<std::string, std::string> result;
  for (iter->SeekToFirst(); iter->Valid(); iter->Next()) {
    result.emplace(iter->key().ToBuffer(), iter->value().ToBuffer());
  }
  RETURN_NOT_OK(iter->status());
  return result;
}

} // namespace

// After re-bootstrap the copy's regular RocksDB holds exactly the key-value pairs of the master's.
TEST_F(PgLocalCatalogCopyNoCompactionsTest, BootstrappedCopyMatchesMasterCatalog) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE local_catalog_copy_check_db"));
  {
    auto db_conn = ASSERT_RESULT(ConnectToDB("local_catalog_copy_check_db"));
    ASSERT_OK(db_conn.Execute("CREATE SCHEMA copy_check_schema"));
    ASSERT_OK(db_conn.Execute(
        "CREATE TABLE copy_check_schema.t1 (k INT PRIMARY KEY, v TEXT)"));
    ASSERT_OK(db_conn.Execute(
        "CREATE TABLE copy_check_schema.t2 (k INT PRIMARY KEY, ts TIMESTAMPTZ)"));
    ASSERT_OK(db_conn.Execute(
        "CREATE TABLE copy_check_schema.t3 (k INT, v INT, PRIMARY KEY (k, v))"));
  }

  auto& master = LeaderMaster();
  auto master_tablet = ASSERT_RESULT(master.sys_catalog().tablet_peer()->shared_tablet());
  auto master_consensus = ASSERT_RESULT(master.sys_catalog().tablet_peer()->GetRaftConsensus());

  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));

  auto copy_peer = Copy().TEST_tablet_peer();
  ASSERT_TRUE(copy_peer);
  auto copy_tablet = ASSERT_RESULT(copy_peer->shared_tablet());
  const auto applied_op_id = Copy().applied_op_id();
  ASSERT_TRUE(applied_op_id.valid());
  ASSERT_LE(applied_op_id, master_consensus->GetLastCommittedOpId());

  const auto copy_kvs = ASSERT_RESULT(RegularDbKvs(*copy_tablet));
  ASSERT_FALSE(copy_kvs.empty());

  // Master keeps writing its catalog after the copy was taken. Compare only master's entries
  // written no later than the copy's newest entry.
  DocHybridTime copy_max_ht = DocHybridTime::kMin;
  for (const auto& [key, value] : copy_kvs) {
    copy_max_ht = std::max(copy_max_ht, ASSERT_RESULT(DocHybridTime::DecodeFromEnd(key)));
  }
  auto all_master_kvs = ASSERT_RESULT(RegularDbKvs(*master_tablet));
  std::map<std::string, std::string> master_kvs;
  for (auto& [key, value] : all_master_kvs) {
    if (ASSERT_RESULT(DocHybridTime::DecodeFromEnd(key)) <= copy_max_ht) {
      master_kvs.emplace(key, std::move(value));
    }
  }

  ASSERT_EQ(copy_kvs, master_kvs);
}

TEST_F(PgLocalCatalogCopyFailoverTest, BootstrapUsesLeader) {
  MatchingLogSink sink("Copying the system catalog tablet from master ");
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  const auto lines = sink.lines();
  ASSERT_EQ(lines.size(), 1) << AsString(lines);
  ASSERT_NE(lines.front().find(LeaderMaster().permanent_uuid()), std::string::npos)
      << lines.front();
}

// A copy answers BOOTSTRAPPING until it opens, and the pusher does not reseed it for that. An open
// copy applies pushed records and no longer counts as without a copy.
TEST_F(PgLocalCatalogCopyTest, BootstrappingAnswersDoNotReseed) {
  ASSERT_OK(WaitForPause(&FLAGS_TEST_local_catalog_pause_before_leader, "before leader", [this] {
    RETURN_NOT_OK(RestartCopyTs());
    return CopyTs().server()->StartYSQLLeaseRefresher();
  }));
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds);
  ASSERT_RESULT(RunCycleUntil([this](const PushCycleResult&) {
    return PushGauge(METRIC_local_catalog_push_targets_bootstrapping) == 1;
  }));
  for (int i = 0; i != 3; ++i) {
    ASSERT_RESULT(Pusher().TEST_RunCycle());
    ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_bootstrapping), 1);
    ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_without_copy), 0);
  }
  ASSERT_EQ(Copy().state(), CopyState::kBootstrapping);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_before_leader) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_RESULT(RunCycleUntil([this](const PushCycleResult&) {
    return PushGauge(METRIC_local_catalog_push_targets_bootstrapping) == 0;
  }));
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_without_copy), 0);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_reseeds), reseeds);
}

// The master leader's log can end with entries it has not committed. The copy starts from the last
// committed entry, and its own first entry takes the place of that tail.
TEST_F(PgLocalCatalogCopyFailoverTest, UncommittedTailIsNotApplied) {
  ASSERT_OK(WaitForPause(
      &FLAGS_TEST_local_catalog_pause_before_download, "before download",
      [this] { return RestartCopyTs(); }));
  auto& leader = LeaderMaster();
  auto leader_consensus = ASSERT_RESULT(leader.sys_catalog().tablet_peer()->GetRaftConsensus());

  // The leader replicates its entries but does not mark them committed.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_update_majority_replicated) = true;
  auto resume_commits = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_update_majority_replicated) = false;
  });
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this] {
    WARN_NOT_OK(
        client_->CreateNamespace("local_catalog_tail_ns", YQLDatabase::YQL_DATABASE_CQL),
        "Create namespace");
  });
  ASSERT_OK(WaitFor(
      [&leader_consensus] {
        return leader_consensus->GetLastReceivedOpId().index >
               leader_consensus->GetLastCommittedOpIdLockFree().index;
      },
      30s * kTimeMultiplier, "Uncommitted entries on the master leader"));
  const auto leader_committed = leader_consensus->GetLastCommittedOpIdLockFree();

  MatchingLogSink dropped("uncommitted entries of the copied log");
  ASSERT_OK(WaitForPause(&FLAGS_TEST_local_catalog_pause_before_leader, "before leader", [] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_before_download) = false;
    return Status::OK();
  }));
  ASSERT_EQ(dropped.size(), 1);
  auto peer = Copy().TEST_tablet_peer();
  ASSERT_TRUE(peer);
  auto consensus = ASSERT_RESULT(peer->GetRaftConsensus());
  const auto applied_op_id = Copy().applied_op_id();
  ASSERT_TRUE(applied_op_id.valid());
  ASSERT_LE(applied_op_id, leader_committed);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_update_majority_replicated) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_before_leader) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_OK(WaitFor(
      [&consensus, &applied_op_id] {
        return consensus->GetLastCommittedOpIdLockFree().index > applied_op_id.index;
      },
      30s * kTimeMultiplier, "Copy's own entry committed"));
  const auto committed = consensus->GetLastCommittedOpIdLockFree();
  ASSERT_EQ(committed.index, applied_op_id.index + 1);
  ASSERT_GT(committed.term, applied_op_id.term);
  thread_holder.JoinAll();
}

class PgLocalCatalogApplyTest : public PgLocalCatalogCopyTest {
 protected:
  void SetUp() override {
    // Disable compactions so RegularDbKvs comparisons are deterministic: a compaction on the master
    // removes old versions while the copy retains them from bootstrap, causing a spurious mismatch.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = DisableCompactions();
    PgLocalCatalogCopyTest::SetUp();
    // kCopyTsIndex runs no postgres and therefore has no automatic YSQL lease.
    // RunCycleUntilCaughtUp requires every tserver to be a push target, which
    // requires a live YSQL lease, so start one here.
    ASSERT_OK(CopyTs().server()->StartYSQLLeaseRefresher());
  }

  virtual bool DisableCompactions() const { return true; }

  // Runs one push cycle until all copies are caught up and returns the copy's applied_op_id.
  Result<OpId> CatchUp() {
    RETURN_NOT_OK(RunCycleUntilCaughtUp());
    return Copy().applied_op_id();
  }

  // Sends a push directly to the copy tserver.
  Result<PushResponsePB> PushToCopy(
      const OpId& from_op_id, const OpId& to_op_id, bool reseed_required = false,
      int64_t leader_term = -1, size_t ts_idx = kCopyTsIndex,
      HybridTime safe_time = HybridTime::kInvalid) {
    auto proxy = cluster_->GetTServerProxy<tserver::LocalCatalogServiceProxy>(ts_idx);
    tserver::PushCatalogChangesRequestPB req;
    from_op_id.ToPB(req.mutable_from_op_id());
    to_op_id.ToPB(req.mutable_to_op_id());
    if (safe_time.is_valid()) {
      req.set_safe_time(safe_time.ToUint64());
    }
    if (reseed_required) {
      req.set_reseed_required(true);
    }
    if (leader_term >= 0) {
      req.set_leader_term(leader_term);
    }
    PushResponsePB resp;
    rpc::RpcController controller;
    controller.set_timeout(10s * kTimeMultiplier);
    RETURN_NOT_OK(proxy.PushCatalogChanges(req, &resp, &controller));
    return resp;
  }
};

TEST_F(PgLocalCatalogApplyTest, ApplyBatchAdvancesPosition) {
  const auto before = ASSERT_RESULT(CatchUp());
  ASSERT_TRUE(before.valid());

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto applied = ASSERT_RESULT(CatchUp());
  ASSERT_GT(applied, before);
}

TEST_F(PgLocalCatalogApplyTest, AppliedDataMatchesMaster) {
  const auto before = ASSERT_RESULT(CatchUp());
  ASSERT_TRUE(before.valid());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE local_catalog_apply_db"));
  const auto applied = ASSERT_RESULT(CatchUp());
  ASSERT_GT(applied, before);

  auto copy_peer = Copy().TEST_tablet_peer();
  ASSERT_TRUE(copy_peer);
  auto copy_tablet = ASSERT_RESULT(copy_peer->shared_tablet());
  const auto copy_kvs = ASSERT_RESULT(RegularDbKvs(*copy_tablet));
  ASSERT_FALSE(copy_kvs.empty());

  DocHybridTime copy_max_ht = DocHybridTime::kMin;
  for (const auto& [key, value] : copy_kvs) {
    copy_max_ht = std::max(copy_max_ht, ASSERT_RESULT(DocHybridTime::DecodeFromEnd(key)));
  }

  auto master_tablet =
      ASSERT_RESULT(LeaderMaster().sys_catalog().tablet_peer()->shared_tablet());
  auto all_master_kvs = ASSERT_RESULT(RegularDbKvs(*master_tablet));
  std::map<std::string, std::string> master_kvs;
  for (auto& [key, value] : all_master_kvs) {
    if (ASSERT_RESULT(DocHybridTime::DecodeFromEnd(key)) <= copy_max_ht) {
      master_kvs.emplace(key, std::move(value));
    }
  }

  // The XCluster write path assigns write_ids sequentially across the whole pushed batch
  // while the master assigned them per Raft op.  The resulting DocHT suffixes differ for
  // entries that share a HybridTime across op boundaries, but the base keys and values are
  // identical.  Compare (base_key, value) pairs after stripping the DocHT suffix.
  //
  // For each base_key the sorted map orders the latest version first (DocHT uses a reversed
  // encoding), so emplace keeps the most-recent entry for any base_key that appears at more
  // than one DocHT.
  //
  // The xCluster write path sends logical values without the intent.doc_ht prefix that master's
  // intent application prepends (kHybridTime + DocHybridTime bytes). Strip both write_ids (key
  // suffix) and that value prefix before comparing.
  auto base_kvs = [](const std::map<std::string, std::string>& kvs)
      -> Result<std::map<std::string, std::string>> {
    std::map<std::string, std::string> result;
    for (const auto& [k, v] : kvs) {
      Slice s(k);
      RETURN_NOT_OK(DocHybridTime::DecodeFromEnd(&s));
      Slice val_slice(v);
      if (val_slice.size() > 1 && val_slice[0] == '#') {
        const size_t max_dht = std::min(val_slice.size() - 1, kMaxBytesPerEncodedHybridTime);
        for (size_t dht_size = max_dht; dht_size >= 1; --dht_size) {
          Slice c(val_slice.data() + 1, dht_size);
          if (DocHybridTime::FullyDecodeFrom(c).ok()) {
            val_slice.remove_prefix(1 + dht_size);
            break;
          }
        }
      }
      result.emplace(s.ToBuffer(), val_slice.ToBuffer());
    }
    return result;
  };
  const auto copy_base = ASSERT_RESULT(base_kvs(copy_kvs));
  const auto master_base = ASSERT_RESULT(base_kvs(master_kvs));
  if (copy_base != master_base) {
    int copy_only = 0, master_only = 0, value_diff = 0, shown = 0;
    for (const auto& [k, v] : copy_base) {
      auto it = master_base.find(k);
      if (it == master_base.end()) {
        ++copy_only;
      } else if (it->second != v) {
        ++value_diff;
        if (++shown <= 3) {
          LOG(INFO) << "Value diff base_key=" << Slice(k).ToDebugHexString();
          LOG(INFO) << "  copy   value=" << Slice(v).ToDebugHexString();
          LOG(INFO) << "  master value=" << Slice(it->second).ToDebugHexString();
          for (const auto& [fk, fv] : copy_kvs) {
            Slice s(fk);
            auto dht = DocHybridTime::DecodeFromEnd(&s);
            if (dht.ok() && s.ToBuffer() == k) {
              LOG(INFO) << "  copy   full_key=" << Slice(fk).ToDebugHexString()
                        << " ht=" << *dht << " value=" << Slice(fv).ToDebugHexString();
            }
          }
          for (const auto& [fk, fv] : master_kvs) {
            Slice s(fk);
            auto dht = DocHybridTime::DecodeFromEnd(&s);
            if (dht.ok() && s.ToBuffer() == k) {
              LOG(INFO) << "  master full_key=" << Slice(fk).ToDebugHexString()
                        << " ht=" << *dht << " value=" << Slice(fv).ToDebugHexString();
            }
          }
        }
      }
    }
    for (const auto& [k, v] : master_base) {
      if (copy_base.find(k) == copy_base.end()) {
        ++master_only;
      }
    }
    LOG(INFO) << "KV comparison: copy=" << copy_base.size()
              << " master=" << master_base.size()
              << " copy_only=" << copy_only
              << " master_only=" << master_only
              << " value_diff=" << value_diff;
  }
  ASSERT_EQ(copy_base, master_base);
}

TEST_F(PgLocalCatalogApplyTest, AlreadyPastBatchIsAcknowledged) {
  const auto p = ASSERT_RESULT(CatchUp());
  ASSERT_TRUE(p.valid());
  // A batch ending before the copy's position is acknowledged without apply.
  const auto resp = ASSERT_RESULT(
      PushToCopy(OpId::Min(), OpId(p.term, p.index > 0 ? p.index - 1 : 0)));
  ASSERT_EQ(resp.code(), PushResponsePB::OK);
  ASSERT_EQ(OpId::FromPB(resp.applied_op_id()), p);
}

TEST_F(PgLocalCatalogApplyTest, GapReturnedWhenFromMismatch) {
  const auto p = ASSERT_RESULT(CatchUp());
  ASSERT_TRUE(p.valid());
  // A batch starting past the copy's position triggers a GAP response.
  const auto resp =
      ASSERT_RESULT(PushToCopy(OpId(p.term, p.index + 5), OpId(p.term, p.index + 10)));
  ASSERT_EQ(resp.code(), PushResponsePB::GAP);
  ASSERT_EQ(OpId::FromPB(resp.applied_op_id()), p);
}

TEST_F(PgLocalCatalogApplyTest, ReseedTriggersRebootstrap) {
  const auto p = ASSERT_RESULT(CatchUp());
  ASSERT_TRUE(p.valid());
  const auto bootstraps_before = CopyCounter(METRIC_local_catalog_bootstraps);
  ASSERT_OK(PushToCopy(
      OpId::Min(), OpId::Min(), /* reseed_required= */ true, /* leader_term= */ 1));
  // Wait for the bootstrap counter rather than the kBootstrapping state: the reseed worker can
  // finish rebootstrap before WaitForCopyState starts, in which case the state is already kOpen.
  ASSERT_OK(WaitFor(
      [this, bootstraps_before] {
        return CopyCounter(METRIC_local_catalog_bootstraps) > bootstraps_before;
      },
      30s * kTimeMultiplier, "Reseed triggers rebootstrap"));
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  const auto after = Copy().applied_op_id();
  ASSERT_TRUE(after.valid());
  ASSERT_GE(after, p);
}

// A reseed request whose leader_term is below the highest term seen so far is ignored.
// Advance newest_seen_leader_term_ via a direct push (since the master does not yet set
// leader_term in push requests) before sending the stale reseed.
TEST_F(PgLocalCatalogApplyTest, StaleReseedIsIgnored) {
  const auto p = ASSERT_RESULT(CatchUp());
  ASSERT_TRUE(p.valid());
  // Advance the highest-term watermark to 2 by piggybacking on an already-past push.
  const auto advance_resp = ASSERT_RESULT(
      PushToCopy(OpId::Min(), OpId(p.term, p.index > 0 ? p.index - 1 : 0),
                 /* reseed_required= */ false, /* leader_term= */ 2));
  ASSERT_EQ(advance_resp.code(), PushResponsePB::OK);
  // A reseed with term 0 (< 2) is stale and must be ignored.
  const auto stale_resp = ASSERT_RESULT(
      PushToCopy(OpId::Min(), OpId::Min(), /* reseed_required= */ true, /* leader_term= */ 0));
  ASSERT_EQ(stale_resp.code(), PushResponsePB::OK);
  ASSERT_EQ(Copy().state(), CopyState::kOpen);
  ASSERT_EQ(Copy().applied_op_id(), p);
}

TEST_F(PgLocalCatalogApplyTest, SafeTimeAdvancesWithBatch) {
  ASSERT_OK(CatchUp());
  const auto safe_time_1 = Copy().safe_time();

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_safe_t (k INT PRIMARY KEY)"));
  const auto batches_before = CopyCounter(METRIC_local_catalog_apply_batches);
  ASSERT_OK(CatchUp());

  const auto safe_time_2 = Copy().safe_time();
  ASSERT_TRUE(safe_time_2.is_valid());
  ASSERT_GT(safe_time_2, safe_time_1);
  ASSERT_GT(CopyCounter(METRIC_local_catalog_apply_batches), batches_before);
}

TEST_F(PgLocalCatalogApplyTest, ApplyErrorIncrementedOnInjectFailure) {
  const auto p = ASSERT_RESULT(CatchUp());
  ASSERT_TRUE(p.valid());

  const auto errors_before = CopyCounter(METRIC_local_catalog_apply_errors);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_inject_apply_error) = true;
  auto restore = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_inject_apply_error) = false;
  });
  // A push that would normally be applied triggers the injected error.
  ASSERT_NOK(PushToCopy(p, OpId(p.term, p.index + 1)));
  ASSERT_GT(CopyCounter(METRIC_local_catalog_apply_errors), errors_before);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_inject_apply_error) = false;
  const auto after = ASSERT_RESULT(CatchUp());
  ASSERT_GE(after, p);
}

TEST_F(PgLocalCatalogApplyTest, ChangeMetadataRecordIsApplied) {
  const auto op_id_before = ASSERT_RESULT(CatchUp());
  ASSERT_TRUE(op_id_before.valid());

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE local_catalog_meta_db"));
  ASSERT_OK(CatchUp());

  const auto op_id_after = Copy().applied_op_id();
  ASSERT_GT(op_id_after, op_id_before);

  auto copy_peer = Copy().TEST_tablet_peer();
  ASSERT_TRUE(copy_peer);
  auto copy_tablet = ASSERT_RESULT(copy_peer->shared_tablet());
  const auto copy_kvs = ASSERT_RESULT(RegularDbKvs(*copy_tablet));
  ASSERT_FALSE(copy_kvs.empty());

  DocHybridTime copy_max_ht = DocHybridTime::kMin;
  for (const auto& [key, value] : copy_kvs) {
    copy_max_ht = std::max(copy_max_ht, ASSERT_RESULT(DocHybridTime::DecodeFromEnd(key)));
  }
  auto master_tablet =
      ASSERT_RESULT(LeaderMaster().sys_catalog().tablet_peer()->shared_tablet());
  auto all_master_kvs = ASSERT_RESULT(RegularDbKvs(*master_tablet));
  std::map<std::string, std::string> master_kvs;
  for (auto& [key, value] : all_master_kvs) {
    if (ASSERT_RESULT(DocHybridTime::DecodeFromEnd(key)) <= copy_max_ht) {
      master_kvs.emplace(key, std::move(value));
    }
  }
  // Compare (base_key, value) pairs: strip both write_ids (key suffix) and the intent.doc_ht
  // prefix (value prefix added by master's intent application, absent on the copy).
  auto base_kvs = [](const std::map<std::string, std::string>& kvs)
      -> Result<std::map<std::string, std::string>> {
    std::map<std::string, std::string> result;
    for (const auto& [k, v] : kvs) {
      Slice s(k);
      RETURN_NOT_OK(DocHybridTime::DecodeFromEnd(&s));
      Slice val_slice(v);
      if (val_slice.size() > 1 && val_slice[0] == '#') {
        const size_t max_dht = std::min(val_slice.size() - 1, kMaxBytesPerEncodedHybridTime);
        for (size_t dht_size = max_dht; dht_size >= 1; --dht_size) {
          Slice c(val_slice.data() + 1, dht_size);
          if (DocHybridTime::FullyDecodeFrom(c).ok()) {
            val_slice.remove_prefix(1 + dht_size);
            break;
          }
        }
      }
      result.emplace(s.ToBuffer(), val_slice.ToBuffer());
    }
    return result;
  };
  const auto copy_base = ASSERT_RESULT(base_kvs(copy_kvs));
  const auto master_base = ASSERT_RESULT(base_kvs(master_kvs));
  if (copy_base != master_base) {
    int copy_only = 0, master_only = 0, value_diff = 0, shown = 0;
    for (const auto& [k, v] : copy_base) {
      auto it = master_base.find(k);
      if (it == master_base.end()) {
        ++copy_only;
      } else if (it->second != v) {
        ++value_diff;
        if (++shown <= 3) {
          LOG(INFO) << "Value diff base_key=" << Slice(k).ToDebugHexString();
          LOG(INFO) << "  copy   value=" << Slice(v).ToDebugHexString();
          LOG(INFO) << "  master value=" << Slice(it->second).ToDebugHexString();
          for (const auto& [fk, fv] : copy_kvs) {
            Slice s(fk);
            auto dht = DocHybridTime::DecodeFromEnd(&s);
            if (dht.ok() && s.ToBuffer() == k) {
              LOG(INFO) << "  copy   full_key=" << Slice(fk).ToDebugHexString()
                        << " ht=" << *dht << " value=" << Slice(fv).ToDebugHexString();
            }
          }
          for (const auto& [fk, fv] : master_kvs) {
            Slice s(fk);
            auto dht = DocHybridTime::DecodeFromEnd(&s);
            if (dht.ok() && s.ToBuffer() == k) {
              LOG(INFO) << "  master full_key=" << Slice(fk).ToDebugHexString()
                        << " ht=" << *dht << " value=" << Slice(fv).ToDebugHexString();
            }
          }
        }
      }
    }
    for (const auto& [k, v] : master_base) {
      if (copy_base.find(k) == copy_base.end()) {
        ++master_only;
      }
    }
    LOG(INFO) << "KV comparison: copy=" << copy_base.size()
              << " master=" << master_base.size()
              << " copy_only=" << copy_only
              << " master_only=" << master_only
              << " value_diff=" << value_diff;
  }
  ASSERT_EQ(copy_base, master_base);
}

// Two HandlePush calls that both pass the from==P position check while the mutex is released can
// race to apply the same batch. The snapshot re-verify (applied_op_id_ != snapshot_applied) after
// re-locking ensures only one advances P and the other is rejected without corrupting state.
TEST_F(PgLocalCatalogApplyTest, OverlappingPushesAreIdempotent) {
  const auto p = ASSERT_RESULT(CatchUp());
  ASSERT_TRUE(p.valid());
  // next need not exist on the master; with no records in the push the apply is a no-op.
  const auto next = OpId(p.term, p.index + 1);

  // Pause both pushes inside ApplyBatch (after the mutex is released) until both are there.
  MatchingLogSink paused("Pausing at in apply");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_apply) = true;
  auto unpause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_apply) = false;
  });

  // Thread 1: push with from=P, to=next. Passes the position check then pauses.
  Status result1, result2;
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, p, next, &result1] {
    auto resp = PushToCopy(p, next);
    result1 = resp.ok() ? Status::OK() : resp.status();
  });
  ASSERT_OK(WaitFor(
      [&paused] { return paused.size() >= 1; },
      30s * kTimeMultiplier, "First push paused in apply"));

  // Thread 2: same batch, still passes from==P (P unchanged), also pauses.
  TestThreadHolder thread_holder2;
  thread_holder2.AddThreadFunctor([this, p, next, &result2] {
    auto resp = PushToCopy(p, next);
    result2 = resp.ok() ? Status::OK() : resp.status();
  });
  ASSERT_OK(WaitFor(
      [&paused] { return paused.size() >= 2; },
      30s * kTimeMultiplier, "Both pushes paused in apply"));

  // Both are mid-apply with the mutex released and the same snapshot (p).
  // Clear the pause: both proceed, re-acquire the mutex, and race to advance P.
  // One succeeds; the other finds applied_op_id_ != snapshot and returns ServiceUnavailable.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_apply) = false;
  thread_holder.JoinAll();
  thread_holder2.JoinAll();

  ASSERT_NE(result1.ok(), result2.ok())
      << "Expected exactly one push to succeed; result1=" << result1 << " result2=" << result2;
  const Status& bad = result1.ok() ? result2 : result1;
  ASSERT_TRUE(bad.IsServiceUnavailable()) << bad;
  ASSERT_EQ(Copy().applied_op_id(), next);
}

// A tserver may wait for a time up to the clock skew bound ahead of its clock. The bound is longer
// in slow builds, so that the test can act while such a time is still ahead of the master's clock.
class PgLocalCatalogWaitTest : public PgLocalCatalogApplyTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_clock_skew_usec) = 500000 * kTimeMultiplier;
    PgLocalCatalogApplyTest::SetUp();
  }
};

// A tserver that waits for its copy to reach a time asks the master leader for a push. The push
// timer is one hour here, so only the request can end the wait.
TEST_F(PgLocalCatalogWaitTest, WaitForSafeTimeRequestsPush) {
  ASSERT_OK(CatchUp());
  auto& copy = Copy();
  auto* clock = CopyTs().server()->Clock();
  const auto wait = [this](HybridTime time, MonoDelta timeout = 30s * kTimeMultiplier) {
    return WaitForCopySafeTime(time, timeout);
  };

  // No catalog change since the last push.
  auto time = clock->Now();
  ASSERT_LT(copy.safe_time(), time);
  ASSERT_OK(wait(time));
  ASSERT_GE(copy.safe_time(), time);

  // A time ahead of the master's clock, as from a tserver whose clock is ahead.
  time = clock->MaxGlobalNow();
  ASSERT_OK(wait(time));
  ASSERT_GE(copy.safe_time(), time);

  // A wait for a time ahead of the master's clock does not hold back a wait for an earlier time:
  // the earlier one ends with a push whose safe time is less than the time ahead.
  {
    const auto ahead = clock->MaxGlobalNow();
    auto ahead_wait = StartCopySafeTimeWait(ahead);
    auto promise = std::make_shared<std::promise<std::pair<Status, HybridTime>>>();
    auto future = promise->get_future();
    copy.WaitForSafeTime(
        clock->Now(), CoarseMonoClock::Now() + 30s * kTimeMultiplier,
        [promise, &copy](const Status& status) {
          promise->set_value({status, copy.safe_time()});
        });
    ASSERT_EQ(future.wait_for(40s * kTimeMultiplier), std::future_status::ready);
    const auto [status, safe_time_at_callback] = future.get();
    ASSERT_OK(status);
    ASSERT_LT(safe_time_at_callback, ahead);
    ASSERT_OK(ahead_wait.Get());
    ASSERT_GE(copy.safe_time(), ahead);
  }

  // A time less than the minimum interval between requested cycles ahead of the master's clock
  // costs one cycle: that cycle waits for the clock.
  {
    // The pause after the last requested cycle is over, so that the cycle for this request starts
    // at once, while the time is still ahead. The request is not repeated, so that a slow build
    // does not add a cycle.
    SleepFor(FLAGS_local_catalog_push_min_cycle_interval_ms * 3ms);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_request_interval_ms) = 600 * 1000;
    const auto cycles_before = PushCounter(METRIC_local_catalog_push_cycles);
    time = clock->Now().AddMilliseconds(30);
    ASSERT_OK(wait(time));
    ASSERT_GE(copy.safe_time(), time);
    ASSERT_EQ(PushCounter(METRIC_local_catalog_push_cycles), cycles_before + 1);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_request_interval_ms) = 0;
  }

  // A time further ahead than clock skew allows is refused by the tserver, and by the master, so
  // that no cycle waits for it.
  const auto too_far = clock->Now().AddSeconds(3600);
  ASSERT_TRUE(wait(too_far).IsInvalidArgument());
  {
    auto proxy = ASSERT_RESULT(cluster_->GetLeaderMasterProxy<master::MasterYsqlLeaseProxy>());
    master::RequestCatalogPushRequestPB req;
    req.set_floor(too_far.ToUint64());
    master::RequestCatalogPushResponsePB resp;
    rpc::RpcController controller;
    controller.set_timeout(10s * kTimeMultiplier);
    ASSERT_OK(proxy.RequestCatalogPush(req, &resp, &controller));
    ASSERT_TRUE(resp.has_error());
    ASSERT_TRUE(StatusFromPB(resp.error().status()).IsInvalidArgument());
  }
  time = clock->Now();
  ASSERT_OK(wait(time));
  ASSERT_GE(copy.safe_time(), time);

  // An error from the master leader does not start a search for another leader.
  {
    MatchingLogSink sink("Looking for the master leader");
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_refuse_push_requests) = true;
    ASSERT_TRUE(wait(clock->Now(), 3s).IsTimedOut());
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_refuse_push_requests) = false;
    ASSERT_EQ(sink.size(), 0);
  }
  time = clock->Now();
  ASSERT_OK(wait(time));
  ASSERT_GE(copy.safe_time(), time);

  // Without a push the request is repeated at its interval, which is 1 s outside slow builds:
  // at 0, 1, 2 and 3 intervals. Each request starts a cycle.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_pushes) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_request_interval_ms) =
      1000 * kTimeMultiplier;
  auto cycles = PushCounter(METRIC_local_catalog_push_cycles);
  ASSERT_TRUE(wait(clock->Now(), 3500ms * kTimeMultiplier).IsTimedOut());
  ASSERT_GE(PushCounter(METRIC_local_catalog_push_cycles), cycles + 4);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_request_interval_ms) = 0;

  // The wait ends at its deadline also when its timer runs before the coarse clock has reached
  // the deadline.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_waiters_timer_early_ms) = 50;
  ASSERT_TRUE(wait(clock->Now(), 2s).IsTimedOut());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_waiters_timer_early_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_pushes) = false;
  time = clock->Now();
  ASSERT_OK(wait(time));
  ASSERT_GE(copy.safe_time(), time);

  // A requested cycle that fails is tried again after the minimum interval, while a tserver
  // waits for it; not only after the 1 s that the master waits after any failed cycle.
  {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_fail_batch_build) = true;
    const auto failed_builds = Pusher().TEST_NumFailedBatchBuilds();
    auto wait_during_failures = StartCopySafeTimeWait(clock->Now(), 60s * kTimeMultiplier);
    SleepFor(500ms * kTimeMultiplier);
    ASSERT_GE(Pusher().TEST_NumFailedBatchBuilds(), failed_builds + 3);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_fail_batch_build) = false;
    ASSERT_OK(wait_during_failures.Get());
  }

  // Requests that arrive within the minimum interval after a requested cycle share one cycle.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_push_min_cycle_interval_ms) =
      3000 * kTimeMultiplier;
  cycles = PushCounter(METRIC_local_catalog_push_cycles);
  Pusher().RequestCycle();
  ASSERT_OK(WaitFor(
      [this, cycles] { return PushCounter(METRIC_local_catalog_push_cycles) > cycles; },
      30s * kTimeMultiplier, "Requested cycle"));
  cycles = PushCounter(METRIC_local_catalog_push_cycles);
  time = clock->Now();
  TestThreadHolder thread_holder;
  for (int i = 0; i != 100; ++i) {
    thread_holder.AddThreadFunctor([&wait, time, i] {
      ASSERT_OK(wait(time.AddMicroseconds(i)));
    });
  }
  thread_holder.JoinAll();
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_cycles), cycles + 1);

  // The minimum interval is counted from the end of a requested cycle, so that the master has a
  // pause between two cycles also when a cycle takes longer than the interval.
  const auto cycle_time = 1000ms * kTimeMultiplier;
  const auto interval = 2000ms * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_push_min_cycle_interval_ms) =
      narrow_cast<int32_t>(ToMilliseconds(interval));
  SleepFor(interval + 200ms);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_delay_before_send_ms) =
      narrow_cast<int32_t>(ToMilliseconds(cycle_time));
  const auto start = CoarseMonoClock::Now();
  auto first_wait = StartCopySafeTimeWait(clock->Now(), 60s * kTimeMultiplier);
  // The first cycle is running. This wait has a later time, so it needs a second cycle, which
  // starts `interval` after the first one ended.
  SleepFor(cycle_time / 3);
  ASSERT_OK(wait(clock->Now()));
  ASSERT_GE(CoarseMonoClock::Now() - start, 2 * cycle_time + interval - cycle_time / 4);
  ASSERT_OK(first_wait.Get());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_delay_before_send_ms) = 0;

  // The second cycle for a time far ahead of the master's clock starts when the clock has reached
  // that time, also when the first cycle is still running then. Its start is the minimum interval
  // after the end of the first cycle, not a further `ahead_by` after it. The request is not
  // repeated here, so that only the master decides when the second cycle starts.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_push_min_cycle_interval_ms) = 50;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_request_interval_ms) = 600 * 1000;
  SleepFor(150ms);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_delay_before_send_ms) =
      narrow_cast<int32_t>(ToMilliseconds(cycle_time));
  const auto ahead_by = 400ms * kTimeMultiplier;
  const auto begin = CoarseMonoClock::Now();
  ASSERT_OK(wait(clock->Now().AddDelta(ahead_by)));
  ASSERT_LT(CoarseMonoClock::Now() - begin, 2 * cycle_time + ahead_by - 50ms * kTimeMultiplier);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_delay_before_send_ms) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_request_interval_ms) = 0;
}

// After a master leader change, the request of a waiter goes to the new leader as soon as the
// copy has found it, not at the next repeat of the request.
TEST_F(PgLocalCatalogCopyFailoverTest, WaitForSafeTimeFindsNewMasterLeader) {
  // This tserver runs postgres, so it holds a YSQL lease and the master pushes to it.
  auto* clock = CopyTs(kPgTsIndex).server()->Clock();
  auto time = clock->Now();
  ASSERT_OK(WaitForCopySafeTime(time, 30s * kTimeMultiplier, kPgTsIndex));

  // No repeat of the request within this test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_request_interval_ms) = 600 * 1000;
  auto* old_leader = &LeaderMaster();
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
  auto* new_leader = &LeaderMaster();
  ASSERT_NE(new_leader, old_leader);
  // The new leader pushes once on its own when it becomes the leader. After that, only a request
  // makes it push.
  ASSERT_OK(WaitFor(
      [this, new_leader] {
        return PushCounter(METRIC_local_catalog_push_cycles, new_leader) > 0;
      },
      30s * kTimeMultiplier, "First cycle of the new master leader"));

  MatchingLogSink sink("Looking for the master leader");
  time = clock->Now();
  ASSERT_OK(WaitForCopySafeTime(time, 30s * kTimeMultiplier, kPgTsIndex));
  ASSERT_GE(Copy(kPgTsIndex).safe_time(), time);
  ASSERT_GE(sink.size(), 1);

  // The other tserver runs no postgres and holds no YSQL lease, so the master does not push to it
  // and a wait on its copy stays open.
  auto open_wait = StartCopySafeTimeWait(CopyTs().server()->Clock()->Now(), 600s);
  // WaitForSafeTime has returned and the callback has not been called: the caller is not held.
  ASSERT_EQ(open_wait.future.wait_for(0s), std::future_status::timeout);
  // Shutdown ends the open wait.
  CopyTs().Shutdown();
  ASSERT_EQ(open_wait.future.wait_for(30s * kTimeMultiplier), std::future_status::ready);
  ASSERT_TRUE(open_wait.future.get().IsShutdownInProgress());

  // WaitForSafeTime returns at once also while the copy's thread searches for the master leader.
  // With every master down, the request of the first wait fails, and the search that follows
  // lasts until its timeout.
  for (size_t i = 0; i != cluster_->num_masters(); ++i) {
    cluster_->mini_master(i)->Shutdown();
  }
  auto& pg_ts_copy = Copy(kPgTsIndex);
  pg_ts_copy.WaitForSafeTime(clock->Now(), CoarseMonoClock::Now() + 600s, [](const Status&) {});
  SleepFor(1s * kTimeMultiplier);
  const auto start = CoarseMonoClock::Now();
  pg_ts_copy.WaitForSafeTime(clock->Now(), CoarseMonoClock::Now() + 600s, [](const Status&) {});
  ASSERT_LT(CoarseMonoClock::Now() - start, 5s * kTimeMultiplier);
}

class PgLocalCatalogReadTest : public PgLocalCatalogApplyTest {
 protected:
  // The read tests compare no raw key-value pairs, and one of them compacts the copy.
  bool DisableCompactions() const override { return false; }

  // Catalog read requests that the copy on the Postgres tserver answered.
  uint64_t CopyReadsServed() {
    auto stats = CopyTs(kPgTsIndex).server()->metric_entity()->FindOrNull<EventStats>(
        METRIC_local_catalog_read_latency);
    CHECK(stats);
    return stats->TotalCount();
  }

  // Reads one row of pg_class from the copy on the Postgres tserver at read_time, by default the
  // copy's safe time. Returns whether the copy served the read.
  Result<bool> CopyServesPgClassRead(HybridTime read_time = HybridTime::kInvalid) {
    auto& copy = Copy(kPgTsIndex);
    const auto table_id = GetPgsqlTableId(kTemplate1Oid, kPgClassTableOid);
    const auto tablet = VERIFY_RESULT(copy.TEST_tablet_peer()->shared_tablet());
    auto req = rpc::MakeSharedMessage<tserver::PgPerformRequestMsg>();
    auto& read = *req->add_ops()->mutable_read();
    read.dup_table_id(table_id);
    read.set_schema_version(
        VERIFY_RESULT(tablet->metadata()->GetTableInfo(table_id))->schema_version);
    read.set_limit(1);
    auto resp = rpc::MakeSharedMessage<tserver::PgPerformResponseMsg>();
    rpc::Sidecars sidecars;
    return copy.TryRead(
        read_time.is_valid() ? read_time : copy.ReadableSafeTime(),
        CoarseMonoClock::now() + 30s * kTimeMultiplier, *req, sidecars, resp.get());
  }

  // Read RPCs served by the master leader. A catalog read that a tserver forwards is one of them.
  uint64_t MasterReadRpcs() {
    return LeaderMaster().master()->metric_entity()->FindOrCreateMetric<Histogram>(
        &METRIC_handler_latency_yb_tserver_TabletServerService_Read)->TotalCount();
  }

  // The LISTEN/NOTIFY worker creates this table after the cluster starts. That DDL reads the
  // master, so it must be over before MasterReadRpcs is compared.
  Status WaitForNotificationsTable() {
    return WaitFor([this]() -> Result<bool> {
      auto conn = ConnectToDB("yb_system");
      if (!conn.ok()) {
        return false;
      }
      return VERIFY_RESULT(conn->FetchRow<int64_t>(
          "SELECT COUNT(*) FROM pg_class WHERE relname = 'pg_yb_notifications'")) == 1;
    }, 60s * kTimeMultiplier, "pg_yb_notifications is created");
  }
};

// A catalog cache miss outside a DDL is not sent to the master: on an open connection, and on a
// new one, whose startup reads are also cache misses.
TEST_F(PgLocalCatalogReadTest, CacheMissIsNotSentToMaster) {
  ASSERT_OK(WaitForNotificationsTable());
  auto ddl_conn = ASSERT_RESULT(Connect());
  // The copy serves from here on, so conn starts on the copy.
  ASSERT_OK(CatchUp());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_read_t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(ddl_conn.Execute("INSERT INTO local_catalog_read_t VALUES (1, 10)"));
  // The copy now holds the CREATE TABLE, and its safe time is after it.
  ASSERT_OK(CatchUp());

  // With this flag, each catalog read request logs where it went and why.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_local_catalog_read_routing) = true;
  MatchingLogSink served_log("Local catalog read routing: served by the copy");
  MatchingLogSink serializable_log(
      "Local catalog read routing: to master: SERIALIZABLE transaction");

  const auto reads_before = MasterReadRpcs();
  const auto served_before = CopyReadsServed();
  // conn has never seen the table, so this statement has to read its catalog rows.
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT v FROM local_catalog_read_t WHERE k = 1")), 10);
  ASSERT_EQ(MasterReadRpcs(), reads_before);
  ASSERT_GT(CopyReadsServed(), served_before);
  ASSERT_GE(served_log.size(), 1);

  // The startup reads of a new connection come from the copy, not from the tserver's response
  // cache.
  const auto served_before_connect = CopyReadsServed();
  auto new_conn = ASSERT_RESULT(Connect());
  ASSERT_GT(CopyReadsServed(), served_before_connect);
  ASSERT_EQ(
      ASSERT_RESULT(new_conn.FetchRow<int32_t>("SELECT v FROM local_catalog_read_t WHERE k = 1")),
      10);
  ASSERT_EQ(MasterReadRpcs(), reads_before);

  // The copy returns the same catalog rows as the master.
  const std::string catalog_query =
      "SELECT string_agg(attname || ':' || atttypid::text || ':' || attnum::text, ',' "
      "ORDER BY attnum) FROM pg_attribute WHERE attrelid = 'local_catalog_read_t'::regclass";
  const auto copy_rows = ASSERT_RESULT(new_conn.FetchRow<std::string>(catalog_query));
  ASSERT_EQ(MasterReadRpcs(), reads_before);
  auto master_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(master_conn.Execute("SET yb_non_ddl_txn_for_sys_tables_allowed = true"));
  const auto master_rows = ASSERT_RESULT(master_conn.FetchRow<std::string>(catalog_query));
  ASSERT_GT(MasterReadRpcs(), reads_before);
  ASSERT_EQ(copy_rows, master_rows);

  // The catalog reads of a DDL go to the master.
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_ddl_t (k INT PRIMARY KEY)"));
  ASSERT_OK(CatchUp());
  const auto reads_before_ddl = MasterReadRpcs();
  ASSERT_OK(conn.Execute("ALTER TABLE local_catalog_ddl_t ADD COLUMN v INT"));
  ASSERT_GT(MasterReadRpcs(), reads_before_ddl);
  ASSERT_OK(CatchUp());

  // A transaction block that ran a DDL reads its uncommitted catalog rows from the master.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE t9 (k INT)"));
  ASSERT_OK(conn.Fetch("SELECT * FROM t9"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(CatchUp());

  // Two catalog reads of one statement see one state, also when a push lands between them.
  //
  // The pushed DDL runs before the statement, and the statement only sleeps between its reads:
  // a DDL that reaches the backend, or a new statement, makes it take a new catalog snapshot.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_apply) = true;
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_push_t (k INT PRIMARY KEY)"));
  auto push = std::async(std::launch::async, [this] { return CatchUp(); });
  // conn takes the DDL's invalidation messages now, not in the middle of the statement below.
  ASSERT_OK(conn.Fetch("SELECT 1"));
  auto counts = std::async(std::launch::async, [&conn] {
    // The cast keeps the planner off the name index: a read through an index takes a new
    // catalog snapshot each time.
    const std::string count =
        "(SELECT count(*) FROM pg_class WHERE relname::text = 'local_catalog_push_t')";
    return conn.FetchRow<int64_t, int64_t>(Format(
        "SELECT a, b FROM (SELECT $0 AS a, pg_sleep($1) AS w, $0 AS b OFFSET 0) q",
        count, 2 * kTimeMultiplier));
  });
  // The statement sleeps: it has read the first count.
  ASSERT_OK(WaitFor(
      [&ddl_conn]() -> Result<bool> {
        return VERIFY_RESULT(ddl_conn.FetchRow<int64_t>(
            "SELECT count(*) FROM pg_stat_activity WHERE wait_event = 'PgSleep'")) == 1;
      },
      30s * kTimeMultiplier, "First count of the statement is read"));
  // The push lands now: the copy has the table. The next read of the statement is held until then.
  MatchingLogSink read_after_push("Pausing at in read");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_read) = true;
  auto resume_read = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_read) = false;
  });
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_apply) = false;
  ASSERT_OK(push.get());
  ASSERT_OK(WaitFor(
      [&read_after_push] { return read_after_push.size() >= 1; },
      30s * kTimeMultiplier, "Catalog read of the statement after the push"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_read) = false;
  const auto [before_push, after_push] = ASSERT_RESULT(counts.get());
  ASSERT_EQ(before_push, 0);
  ASSERT_EQ(after_push, 0);

  // While the copy cannot serve (rebuilt, no safe time yet), reads go to the master.
  const auto bootstraps_before = CopyCounter(METRIC_local_catalog_bootstraps, kPgTsIndex);
  ASSERT_OK(PushToCopy(
      OpId::Min(), OpId::Min(), /* reseed_required= */ true, /* leader_term= */ 1, kPgTsIndex));
  ASSERT_OK(WaitFor(
      [this, bootstraps_before] {
        return CopyCounter(METRIC_local_catalog_bootstraps, kPgTsIndex) > bootstraps_before;
      },
      30s * kTimeMultiplier, "Copy on the Postgres tserver is rebuilt"));
  ASSERT_OK(WaitForCopyState(CopyState::kOpen, kPgTsIndex));
  ASSERT_FALSE(Copy(kPgTsIndex).safe_time().is_valid());
  const auto reads_before_miss = MasterReadRpcs();
  const auto to_master_before = CopyCounter(METRIC_local_catalog_reads_to_master, kPgTsIndex);
  // new_conn has never seen this table.
  ASSERT_OK(new_conn.Fetch("SELECT * FROM local_catalog_push_t"));
  ASSERT_GT(MasterReadRpcs(), reads_before_miss);
  ASSERT_GT(CopyCounter(METRIC_local_catalog_reads_to_master, kPgTsIndex), to_master_before);
  ASSERT_OK(CatchUp());

  // A REPEATABLE READ transaction keeps its data snapshot across a catalog read from the copy.
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_rr_t (k INT PRIMARY KEY)"));
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_rr_w (k INT PRIMARY KEY)"));
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_rr_cold (k INT PRIMARY KEY)"));
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_ahead_t (k INT PRIMARY KEY)"));
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_serializable_t (k INT PRIMARY KEY)"));
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_read_time_t (k INT PRIMARY KEY)"));
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_no_read_time_t (k INT PRIMARY KEY)"));
  // A session sees its own new table only after the push.
  ASSERT_OK(CatchUp());
  ASSERT_OK(ddl_conn.Execute("INSERT INTO local_catalog_rr_t SELECT generate_series(1, 10)"));
  const std::string rr_count = "SELECT count(*) FROM local_catalog_rr_t";
  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(rr_count)), 10);
  // Committed after the transaction took its data snapshot.
  ASSERT_OK(ddl_conn.Execute("INSERT INTO local_catalog_rr_t VALUES (11)"));
  // The write starts a distributed transaction on the session.
  ASSERT_OK(conn.Execute("INSERT INTO local_catalog_rr_w VALUES (1)"));
  const auto reads_before_rr = MasterReadRpcs();
  // conn has never seen this table: a catalog cache miss inside the transaction.
  ASSERT_OK(conn.Fetch("SELECT * FROM local_catalog_rr_cold"));
  ASSERT_EQ(MasterReadRpcs(), reads_before_rr);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(rr_count)), 10);
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(rr_count)), 11);

  // A catalog scan in several pages is served by the copy and returns what the master returns.
  // The tablet keeps each answer under the RPC size limit, so a small limit gives several pages.
  const auto size_limit_before_paging = FLAGS_rpc_max_message_size;
  const auto reads_before_paging = MasterReadRpcs();
  const auto served_before_paging = CopyReadsServed();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rpc_max_message_size) = 16384;
  const auto paged_rows = conn.Fetch(
      "SELECT relname::text, reltype::text, relnamespace::text, relowner::text FROM pg_class");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rpc_max_message_size) = size_limit_before_paging;
  ASSERT_OK(paged_rows);
  ASSERT_EQ(MasterReadRpcs(), reads_before_paging);
  ASSERT_GT(
      CopyReadsServed() - served_before_paging, 1);
  ASSERT_EQ(
      PQntuples(paged_rows->get()),
      ASSERT_RESULT(master_conn.FetchRow<int64_t>("SELECT count(*) FROM pg_class")));

  // A catalog read of a SERIALIZABLE transaction goes to the master.
  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL SERIALIZABLE"));
  const auto reads_before_serializable = MasterReadRpcs();
  ASSERT_OK(conn.Fetch("SELECT * FROM local_catalog_serializable_t"));
  ASSERT_GT(MasterReadRpcs(), reads_before_serializable);
  ASSERT_GE(serializable_log.size(), 1);
  ASSERT_OK(conn.Execute("COMMIT"));

  // A catalog read at an explicit read time goes to the master. It does not make the session stay
  // on the master.
  ASSERT_OK(conn.ExecuteFormat("SET yb_read_time TO $0", GetCurrentTimeMicros()));
  const auto reads_before_read_time = MasterReadRpcs();
  ASSERT_OK(conn.Fetch("SELECT * FROM local_catalog_read_time_t"));
  ASSERT_GT(MasterReadRpcs(), reads_before_read_time);
  ASSERT_OK(conn.Execute("SET yb_read_time TO 0"));
  const auto reads_after_read_time = MasterReadRpcs();
  ASSERT_OK(conn.Fetch("SELECT * FROM local_catalog_no_read_time_t"));
  ASSERT_EQ(MasterReadRpcs(), reads_after_read_time);

  // A parallel query: its workers are new backends, and their catalog reads come from the copy.
  ASSERT_OK(ddl_conn.Execute("CREATE DATABASE local_catalog_cdb COLOCATED = TRUE"));
  ASSERT_OK(CatchUp());
  auto cdb_conn = ASSERT_RESULT(ConnectToDB("local_catalog_cdb"));
  ASSERT_OK(cdb_conn.Execute("CREATE TABLE parallel_t (k INT)"));
  ASSERT_OK(CatchUp());
  ASSERT_OK(cdb_conn.Execute("INSERT INTO parallel_t VALUES (generate_series(1, 100))"));
  ASSERT_OK(cdb_conn.Execute("SET yb_parallel_range_rows to 1"));
  ASSERT_OK(cdb_conn.Execute("SET yb_enable_base_scans_cost_model to true"));
  ASSERT_OK(cdb_conn.Execute("SET parallel_setup_cost = 0"));
  ASSERT_OK(cdb_conn.Execute("SET parallel_tuple_cost = 0"));
  const auto reads_before_parallel = MasterReadRpcs();
  auto plan = ASSERT_RESULT(cdb_conn.FetchRow<JsonDocument>(
      "EXPLAIN (ANALYZE, COSTS OFF, FORMAT JSON) SELECT COUNT(*) FROM parallel_t"));
  // The Gather node is below the node that adds up the workers' counts.
  auto node = plan.Root()[0]["Plan"];
  while (ASSERT_RESULT(node["Node Type"].GetString()) != "Gather") {
    node = node["Plans"][0];
  }
  ASSERT_GT(ASSERT_RESULT(node["Workers Launched"].GetInt32()), 0);
  ASSERT_EQ(MasterReadRpcs(), reads_before_parallel);

  // The two checks below run on a connection that talks to the tserver through shared memory and
  // on one that uses RPC.
  // One catalog row that is larger than the RPC size limit used below. The tablet keeps an answer
  // of several rows under the limit by itself.
  ASSERT_OK(ddl_conn.ExecuteFormat(
      "COMMENT ON TABLE local_catalog_read_t IS '$0'", std::string(10000, 'c')));
  ASSERT_OK(CatchUp());
  const auto use_shared_memory = FLAGS_pg_client_use_shared_memory;
  for (const auto shared_memory : {true, false}) {
    SCOPED_TRACE(Format("Shared memory: $0", shared_memory));
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_use_shared_memory) = shared_memory;
    auto path_conn = ASSERT_RESULT(Connect());
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_use_shared_memory) = use_shared_memory;

    // A trace that the session asks for is printed when the copy answers. With shared memory the
    // session prints it; with RPC the RPC layer does.
    ASSERT_OK(path_conn.Execute("SET yb_enable_docdb_tracing = true"));
    const auto reads_before_trace = MasterReadRpcs();
    {
      MatchingLogSink trace_printed(
          shared_memory ? "DoPerform performing operation with no context or transaction"
                        : "Handling call Perform");
      // The cast keeps the planner off the name index, so the statement is one catalog read.
      ASSERT_EQ(
          ASSERT_RESULT(path_conn.FetchRow<int64_t>(
              "SELECT count(*) FROM pg_class WHERE relname::text = 'local_catalog_read_t'")),
          1);
      ASSERT_EQ(MasterReadRpcs(), reads_before_trace);
      ASSERT_GE(trace_printed.size(), 1);
    }
    ASSERT_OK(path_conn.Execute("SET yb_enable_docdb_tracing = false"));

    // An answer of the copy over the RPC size limit is an error, as on the master path.
    const auto max_message_size = FLAGS_rpc_max_message_size;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rpc_max_message_size) = 4096;
    const auto too_long = path_conn.Fetch(
        "SELECT description FROM pg_description WHERE objoid = 'local_catalog_read_t'::regclass");
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rpc_max_message_size) = max_message_size;
    ASSERT_NOK(too_long);
    ASSERT_STR_CONTAINS(too_long.status().ToString(), "Sending too long RPC message");
  }

  // A catalog read that asks for a row lock goes to the master: the copy cannot take the lock.
  // TODO(#36224): a row lock on a catalog table crashes the backend before the request reaches
  // the tserver. Enable this check when that issue is fixed.
  // ASSERT_OK(conn.Execute("BEGIN"));
  // const auto reads_before_lock = MasterReadRpcs();
  // ASSERT_OK(conn.Fetch(
  //     "SELECT relname FROM pg_class WHERE oid = 'local_catalog_read_t'::regclass FOR UPDATE"));
  // ASSERT_GT(MasterReadRpcs(), reads_before_lock);
  // ASSERT_OK(conn.Execute("ROLLBACK"));

  // A push with a safe time ahead of this tserver's clock, as from a master whose clock is ahead.
  // A read at that time must not be held until its time limit.
  const auto position = Copy(kPgTsIndex).applied_op_id();
  const auto ahead =
      CopyTs(kPgTsIndex).server()->clock()->Now().AddSeconds(2 * kTimeMultiplier);
  const auto resp = ASSERT_RESULT(PushToCopy(
      position, position, /* reseed_required= */ false, /* leader_term= */ -1, kPgTsIndex, ahead));
  ASSERT_EQ(resp.code(), PushResponsePB::OK);
  ASSERT_EQ(Copy(kPgTsIndex).safe_time(), ahead);
  ASSERT_OK(conn.ExecuteFormat("SET statement_timeout = '$0s'", 20 * kTimeMultiplier));
  const auto reads_before_ahead = MasterReadRpcs();
  // conn has never seen this table.
  ASSERT_OK(conn.Fetch("SELECT * FROM local_catalog_ahead_t"));
  ASSERT_EQ(MasterReadRpcs(), reads_before_ahead);
}

// A session that read the master because the copy could not serve stays on the master until its
// connection ends. A new connection reads the copy.
TEST_F(PgLocalCatalogReadTest, SessionStaysOnMasterAfterCopyCouldNotServe) {
  ASSERT_OK(WaitForNotificationsTable());
  auto ddl_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_stay_a (k INT PRIMARY KEY)"));
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_stay_b (k INT PRIMARY KEY)"));
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_stay_s1 (k INT PRIMARY KEY)"));
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_stay_s2 (k INT PRIMARY KEY)"));
  ASSERT_OK(CatchUp());
  // The copy serves, so conn starts without a read on the master.
  auto conn = ASSERT_RESULT(Connect());
  auto serializable_conn = ASSERT_RESULT(Connect());

  // The copy is rebuilt and has no safe time yet: it cannot serve.
  const auto bootstraps_before = CopyCounter(METRIC_local_catalog_bootstraps, kPgTsIndex);
  ASSERT_OK(PushToCopy(
      OpId::Min(), OpId::Min(), /* reseed_required= */ true, /* leader_term= */ 1, kPgTsIndex));
  ASSERT_OK(WaitFor(
      [this, bootstraps_before] {
        return CopyCounter(METRIC_local_catalog_bootstraps, kPgTsIndex) > bootstraps_before;
      },
      30s * kTimeMultiplier, "Copy on the Postgres tserver is rebuilt"));
  ASSERT_OK(WaitForCopyState(CopyState::kOpen, kPgTsIndex));
  ASSERT_FALSE(Copy(kPgTsIndex).safe_time().is_valid());
  auto reads_before = MasterReadRpcs();
  ASSERT_OK(conn.Fetch("SELECT * FROM local_catalog_stay_a"));
  ASSERT_GT(MasterReadRpcs(), reads_before);
  // A catalog read of a SERIALIZABLE transaction goes to the master whatever the state of the
  // copy, so it does not make its session stay on the master.
  ASSERT_OK(serializable_conn.Execute("BEGIN ISOLATION LEVEL SERIALIZABLE"));
  ASSERT_OK(serializable_conn.Fetch("SELECT * FROM local_catalog_stay_s1"));
  ASSERT_OK(serializable_conn.Execute("COMMIT"));

  // The copy serves again. conn stays on the master.
  ASSERT_OK(CatchUp());
  reads_before = MasterReadRpcs();
  ASSERT_OK(conn.Fetch("SELECT * FROM local_catalog_stay_b"));
  ASSERT_GT(MasterReadRpcs(), reads_before);

  // serializable_conn reads the copy.
  reads_before = MasterReadRpcs();
  ASSERT_OK(serializable_conn.Fetch("SELECT * FROM local_catalog_stay_s2"));
  ASSERT_EQ(MasterReadRpcs(), reads_before);

  // A new connection reads the copy.
  reads_before = MasterReadRpcs();
  auto new_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(new_conn.Fetch("SELECT * FROM local_catalog_stay_b"));
  ASSERT_EQ(MasterReadRpcs(), reads_before);

  // The copy does not serve a request when its tablet answers one of the reads with an error
  // status, here a schema version mismatch, and it leaves no response of an earlier read behind.
  // It also does not serve a read through an index that it does not have.
  auto& copy = Copy(kPgTsIndex);
  const auto table_id = GetPgsqlTableId(kTemplate1Oid, kPgClassTableOid);
  const auto copy_tablet = ASSERT_RESULT(copy.TEST_tablet_peer()->shared_tablet());
  const auto version =
      ASSERT_RESULT(copy_tablet->metadata()->GetTableInfo(table_id))->schema_version;
  // Reads pg_class, or the given table, once per given schema version, through the index if one
  // is given, at the copy's safe time or the given read time. Returns the number of responses, if
  // served.
  const auto try_read = [&copy, &table_id](
      std::initializer_list<SchemaVersion> versions, const TableId& index_id = {},
      const TableId& read_table_id = {}, HybridTime read_time = HybridTime::kInvalid)
      -> Result<size_t> {
    auto req = rpc::MakeSharedMessage<tserver::PgPerformRequestMsg>();
    for (const auto read_version : versions) {
      auto& read = *req->add_ops()->mutable_read();
      read.dup_table_id(read_table_id.empty() ? table_id : read_table_id);
      read.set_schema_version(read_version);
      read.set_limit(1);
      if (!index_id.empty()) {
        read.mutable_index_request()->dup_table_id(index_id);
      }
    }
    auto resp = rpc::MakeSharedMessage<tserver::PgPerformResponseMsg>();
    rpc::Sidecars sidecars;
    const auto served = VERIFY_RESULT(copy.TryRead(
        read_time.is_valid() ? read_time : copy.ReadableSafeTime(),
        CoarseMonoClock::now() + 30s * kTimeMultiplier, *req, sidecars, resp.get()));
    SCHECK_EQ(served, !resp->responses().empty(), IllegalState, "Responses left behind");
    return resp->responses().size();
  };
  ASSERT_EQ(ASSERT_RESULT(try_read({version})), 1);
  ASSERT_EQ(ASSERT_RESULT(try_read({version + 1})), 0);
  ASSERT_EQ(ASSERT_RESULT(try_read({version, version + 1})), 0);
  // No table has this oid.
  ASSERT_EQ(ASSERT_RESULT(try_read({version}, GetPgsqlTableId(kTemplate1Oid, 999999))), 0);
  // Nor does it serve a read of a table that it does not have, a read at a time after its safe
  // time, a request without operations, or a write.
  ASSERT_EQ(
      ASSERT_RESULT(try_read({version}, {}, GetPgsqlTableId(kTemplate1Oid, 999999))), 0);
  ASSERT_EQ(
      ASSERT_RESULT(try_read({version}, {}, {}, copy.ReadableSafeTime().Incremented())), 0);
  ASSERT_EQ(ASSERT_RESULT(try_read({})), 0);
  {
    auto req = rpc::MakeSharedMessage<tserver::PgPerformRequestMsg>();
    req->add_ops()->mutable_write()->dup_table_id(table_id);
    auto resp = rpc::MakeSharedMessage<tserver::PgPerformResponseMsg>();
    rpc::Sidecars sidecars;
    ASSERT_FALSE(ASSERT_RESULT(copy.TryRead(
        copy.ReadableSafeTime(), CoarseMonoClock::now() + 30s * kTimeMultiplier, *req, sidecars,
        resp.get())));
  }

  // A read that is running when the copy is rebuilt is not served: the rebuild shuts down the
  // tablet that the read uses.
  MatchingLogSink paused("Pausing at in read");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_read) = true;
  // Each guard is created after its paused read, so that a failed assertion unpauses the read
  // before the test waits for its thread.
  const auto unpause = [] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_read) = false;
  };
  auto read = std::async(std::launch::async, [&try_read, version] { return try_read({version}); });
  auto unpause_read = ScopeExit(unpause);
  ASSERT_OK(WaitFor(
      [&paused] { return paused.size() >= 1; }, 30s * kTimeMultiplier, "Read paused"));
  ASSERT_OK(PushToCopy(
      OpId::Min(), OpId::Min(), /* reseed_required= */ true, /* leader_term= */ 2, kPgTsIndex));
  ASSERT_OK(WaitFor(
      [&copy_tablet] { return copy_tablet->IsShutdownRequested(); },
      30s * kTimeMultiplier, "Shutdown of the read's tablet started"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_read) = false;
  ASSERT_EQ(ASSERT_RESULT(read.get()), 0);

  // A read that took the copy's safe time and then goes to the master reads the master at the
  // current time: it sees a table that was created after the copy's safe time.
  ASSERT_OK(WaitFor(
      [&copy, &copy_tablet] {
        const auto peer = copy.TEST_tablet_peer();
        const auto tablet = peer ? peer->shared_tablet_maybe_null() : nullptr;
        return tablet && tablet != copy_tablet && copy.state() == CopyState::kOpen;
      },
      30s * kTimeMultiplier, "Copy on the Postgres tserver is rebuilt again"));
  ASSERT_OK(CatchUp());
  auto fresh_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_stay_new (k INT PRIMARY KEY)"));
  // fresh_conn takes the DDL's invalidation messages now, not in the statement below.
  ASSERT_OK(fresh_conn.Fetch("SELECT 1"));
  const auto tablet_in_use = ASSERT_RESULT(copy.TEST_tablet_peer()->shared_tablet());
  MatchingLogSink paused_again("Pausing at in read");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_read) = true;
  auto fetch = std::async(std::launch::async, [&fresh_conn] {
    return fresh_conn.Fetch("SELECT * FROM local_catalog_stay_new");
  });
  auto unpause_fetch = ScopeExit(unpause);
  ASSERT_OK(WaitFor(
      [&paused_again] { return paused_again.size() >= 1; },
      30s * kTimeMultiplier, "Read of the new table paused"));
  ASSERT_OK(PushToCopy(
      OpId::Min(), OpId::Min(), /* reseed_required= */ true, /* leader_term= */ 3, kPgTsIndex));
  ASSERT_OK(WaitFor(
      [&tablet_in_use] { return tablet_in_use->IsShutdownRequested(); },
      30s * kTimeMultiplier, "Shutdown of the tablet of the paused read started"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_read) = false;
  ASSERT_OK(fetch.get());

  // A read that is running when the tserver's YSQL lease ends is not served.
  ASSERT_OK(WaitFor(
      [&copy, &tablet_in_use] {
        const auto peer = copy.TEST_tablet_peer();
        const auto tablet = peer ? peer->shared_tablet_maybe_null() : nullptr;
        return tablet && tablet != tablet_in_use && copy.state() == CopyState::kOpen;
      },
      30s * kTimeMultiplier, "Copy on the Postgres tserver is rebuilt a third time"));
  ASSERT_OK(CatchUp());
  // fresh_conn, whose read the copy did not serve, stays on the master.
  reads_before = MasterReadRpcs();
  ASSERT_OK(fresh_conn.Fetch("SELECT * FROM local_catalog_stay_a"));
  ASSERT_GT(MasterReadRpcs(), reads_before);
  // A mini cluster does not let leases end. Let them, and use a short lease, so that it ends soon
  // after its refresh stops.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_ysql_operation_lease_expiry_check) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_ysql_operation_lease_ttl_ms) = 6000;
  auto restore_lease = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_ysql_operation_lease_expiry_check) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_enable_ysql_lease_refresh) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_ysql_operation_lease_ttl_ms) = 30000;
  });
  auto* pg_ts = CopyTs(kPgTsIndex).server();
  ASSERT_OK(WaitFor(
      [pg_ts]() -> Result<bool> {
        return VERIFY_RESULT(pg_ts->GetYSQLLeaseInfo()).expiry_time < CoarseMonoClock::now() + 6s;
      },
      30s * kTimeMultiplier, "Short lease in use"));
  MatchingLogSink paused_for_lease("Pausing at in read");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_read) = true;
  auto lease_read =
      std::async(std::launch::async, [&try_read, version] { return try_read({version}); });
  auto unpause_lease_read = ScopeExit(unpause);
  ASSERT_OK(WaitFor(
      [&paused_for_lease] { return paused_for_lease.size() >= 1; },
      30s * kTimeMultiplier, "Read paused before the lease ends"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tserver_enable_ysql_lease_refresh) = false;
  ASSERT_OK(WaitFor(
      [pg_ts]() -> Result<bool> { return !VERIFY_RESULT(pg_ts->GetYSQLLeaseInfo()).IsLiveNow(); },
      30s * kTimeMultiplier, "Lease of the Postgres tserver ended"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_read) = false;
  ASSERT_EQ(ASSERT_RESULT(lease_read.get()), 0);
}

// With no catalog writes the pusher skips its cycles, so the copy's safe time stays where the last
// push left it. A compaction of the copy after its history retention has passed must not stop
// reads at that safe time.
TEST_F(PgLocalCatalogReadTest, QuietCatalogOutlivesCopyHistoryRetention) {
  constexpr int kRetentionSec = 3;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_syscatalog_history_retention_interval_sec) =
      kRetentionSec;
  ASSERT_OK(WaitForNotificationsTable());
  auto ddl_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_quiet_t (k INT PRIMARY KEY)"));
  ASSERT_OK(CatchUp());
  const auto safe_time = Copy(kPgTsIndex).safe_time();
  ASSERT_TRUE(safe_time.is_valid());

  // The catalog stays quiet for longer than the copy's history retention.
  SleepFor(MonoDelta::FromSeconds(3 * kRetentionSec));
  ASSERT_EQ(Copy(kPgTsIndex).safe_time(), safe_time);

  // Without a compaction of the copy, a new session still reads the copy.
  auto served_before = CopyReadsServed();
  auto reads_before = MasterReadRpcs();
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Fetch("SELECT * FROM local_catalog_quiet_t"));
  }
  ASSERT_EQ(MasterReadRpcs(), reads_before);
  ASSERT_GT(CopyReadsServed(), served_before);

  auto peer = Copy(kPgTsIndex).TEST_tablet_peer();
  ASSERT_TRUE(peer);
  auto tablet = ASSERT_RESULT(peer->shared_tablet());
  ASSERT_OK(tablet->ForceManualRocksDBCompact());
  ASSERT_EQ(Copy(kPgTsIndex).safe_time(), safe_time);

  // After the compaction a new session still reads the copy.
  served_before = CopyReadsServed();
  const auto to_master_before = CopyCounter(METRIC_local_catalog_reads_to_master, kPgTsIndex);
  reads_before = MasterReadRpcs();
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Fetch("SELECT * FROM local_catalog_quiet_t"));
  ASSERT_EQ(MasterReadRpcs(), reads_before);
  ASSERT_GT(CopyReadsServed(), served_before);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_reads_to_master, kPgTsIndex), to_master_before);

  // A catalog write moves the safe time. After the retention and one more compaction, the copy
  // does not serve a read at the old safe time, which is before its history cutoff now.
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_quiet_u (k INT PRIMARY KEY)"));
  ASSERT_OK(CatchUp());
  ASSERT_GT(Copy(kPgTsIndex).safe_time(), safe_time);
  ASSERT_TRUE(ASSERT_RESULT(CopyServesPgClassRead(safe_time)));
  SleepFor(MonoDelta::FromSeconds(kRetentionSec + 1));
  ASSERT_OK(tablet->ForceManualRocksDBCompact());
  ASSERT_FALSE(ASSERT_RESULT(CopyServesPgClassRead(safe_time)));
  ASSERT_TRUE(ASSERT_RESULT(CopyServesPgClassRead()));
}

}  // namespace yb::pgwrapper
