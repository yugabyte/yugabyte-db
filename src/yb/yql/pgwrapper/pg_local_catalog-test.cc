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

#include "yb/consensus/consensus.messages.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/fs/fs_manager.h"

#include "yb/common/entity_ids.h"

#include "yb/integration-tests/external_mini_cluster.h"
#include "yb/integration-tests/mini_cluster.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/master.h"
#include "yb/master/master_cluster.proxy.h"
#include "yb/master/mini_master.h"
#include "yb/master/object_lock_info_manager.h"
#include "yb/master/sys_catalog.h"
#include "yb/master/sys_catalog_pusher.h"
#include "yb/master/ts_descriptor.h"
#include "yb/master/ts_manager.h"

#include "yb/rocksdb/db.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tserver/backup.pb.h"
#include "yb/tserver/heartbeater.h"
#include "yb/tserver/local_catalog.proxy.h"
#include "yb/tserver/local_catalog_copy.h"
#include "yb/tserver/local_catalog_service.h"
#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_local_lock_manager.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/env.h"
#include "yb/util/flags/auto_flags.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/metrics.h"
#include "yb/util/path_util.h"
#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

using namespace std::literals;

DECLARE_bool(TEST_check_broadcast_address);
DECLARE_bool(TEST_local_catalog_answer_gap);
DECLARE_bool(TEST_local_catalog_answer_gap_behind);
DECLARE_bool(TEST_local_catalog_fail_pushes);
DECLARE_bool(TEST_local_catalog_inject_apply_error);
DECLARE_bool(TEST_local_catalog_pause_apply);
DECLARE_bool(TEST_local_catalog_pause_applier);
DECLARE_bool(TEST_local_catalog_pause_before_download);
DECLARE_bool(TEST_local_catalog_pause_before_leader);
DECLARE_bool(TEST_local_catalog_push_fail_batch_build);
DECLARE_bool(TEST_local_catalog_record_pushes);
DECLARE_bool(TEST_local_catalog_record_queued_release_pages);
DECLARE_bool(TEST_local_catalog_skip_copy);
DECLARE_bool(TEST_pause_update_majority_replicated);
DECLARE_bool(rocksdb_disable_compactions);
DECLARE_bool(enable_heartbeat_pg_catalog_versions_cache);
DECLARE_bool(enable_local_tserver_catalog);
DECLARE_bool(enable_ysql_operation_lease);
DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_bool(ysql_yb_enable_invalidation_messages);
DECLARE_double(TEST_transaction_ignore_applying_probability);
DECLARE_int32(TEST_local_catalog_push_answer_delay_ms);
DECLARE_int32(TEST_local_catalog_push_delay_before_send_ms);
DECLARE_int32(TEST_local_catalog_push_delay_before_term_check_ms);

DECLARE_int32(TEST_local_catalog_push_reseed_answer_delay_ms);
DECLARE_int32(local_catalog_push_interval_ms);
DECLARE_int32(local_catalog_push_max_inflight_rpcs);
DECLARE_int32(log_min_seconds_to_retain);
DECLARE_int32(log_min_segments_to_retain);
DECLARE_int32(master_ts_rpc_timeout_ms);
DECLARE_int32(retryable_request_timeout_secs);
DECLARE_uint32(local_catalog_apply_write_timeout_ms);
DECLARE_uint32(local_catalog_bootstrap_retry_max_backoff_ms);
DECLARE_uint32(local_catalog_push_page_bytes);
DECLARE_uint32(local_catalog_release_apply_wait_ms);
DECLARE_uint32(local_catalog_release_inline_max_bytes);
DECLARE_uint64(consensus_max_batch_size_bytes);

DECLARE_uint64(rpc_max_message_size);
DECLARE_uint64(transaction_resend_applying_interval_usec);

METRIC_DECLARE_counter(local_catalog_apply_batches);
METRIC_DECLARE_counter(local_catalog_apply_errors);
METRIC_DECLARE_counter(local_catalog_bootstrap_attempts);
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
METRIC_DECLARE_gauge_uint64(local_catalog_push_max_target_lag_ops);
METRIC_DECLARE_gauge_uint64(local_catalog_push_safe_time_lag_ms);
METRIC_DECLARE_gauge_uint64(local_catalog_push_targets);
METRIC_DECLARE_gauge_uint64(local_catalog_push_targets_bootstrapping);
METRIC_DECLARE_gauge_uint64(local_catalog_push_targets_caught_up);
METRIC_DECLARE_gauge_uint64(local_catalog_push_targets_without_copy);
METRIC_DECLARE_counter(local_catalog_release_behind);
METRIC_DECLARE_counter(local_catalog_release_certifications);
METRIC_DECLARE_counter(local_catalog_release_ungated);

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
    // The catalog versions cache requests a cycle when a DDL bumps a version, and these tests run
    // every cycle themselves.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_heartbeat_pg_catalog_versions_cache) = false;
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

  // A DDL release whose certification failed keeps its locks held on the master until a later
  // retry completes it. A lock acquire waiting behind it blocks master shutdown.
  Status WaitForMasterLocksReleased() {
    auto lock_manager = LeaderMaster().catalog_manager_impl().object_lock_info_manager()
        ->TEST_ts_local_lock_manager();
    return WaitFor(
        [&lock_manager] { return lock_manager->TEST_GrantedLocksSize() == 0; },
        60s * kTimeMultiplier, "Master object locks released");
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
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_push_page_bytes) = 1;
    return position;
  }

  // Checks that the pushes run in order from the position to at least the end of the cycle, in
  // more than one batch, and that only the last carries the cycle's safe time. The last batch can
  // end past the cycle's end with entries committed after the cycle certified it.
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
    ASSERT_GE(position.index, result.end_index);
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

  auto consensus = ASSERT_RESULT(LeaderMaster().sys_catalog().tablet_peer()->GetRaftConsensus());
  const auto term = consensus->LeaderTerm();
  ASSERT_NE(term, OpId::kUnknownTerm);
  for (const auto& push : pushes) {
    ASSERT_EQ(push.leader_term(), term) << push.ShortDebugString();
  }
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
  const auto rpcs = PushCounter(METRIC_local_catalog_push_rpcs);
  thread_holder.AddThreadFunctor([this, promise] { promise->set_value(Pusher().TEST_RunCycle()); });

  // Building a batch also charges the tracker for the log read; sample only once the push is sent.
  ASSERT_OK(WaitFor(
      [this, rpcs] { return PushCounter(METRIC_local_catalog_push_rpcs) > rpcs; },
      30s * kTimeMultiplier, "Batch sent"));
  const int64_t charged = mem_tracker->consumption();
  ASSERT_GT(charged, 0);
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
  ASSERT_OK(WaitForMasterLocksReleased());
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

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transaction_ignore_applying_probability) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_ts_rpc_timeout_ms) = saved_timeout;
  ASSERT_OK(WaitForMasterLocksReleased());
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

TEST_F(PgLocalCatalogPushTest, CopyBehindCatalogRestoreIsReseeded) {
  const std::string db_name = "local_catalog_db";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", db_name));
  client::SnapshotTestUtil snapshot_util;
  snapshot_util.SetProxy(&client_->proxy_cache());
  snapshot_util.SetCluster(cluster_.get());
  const auto schedule_id = ASSERT_RESULT(snapshot_util.CreateSchedule(
      nullptr, YQL_DATABASE_PGSQL, db_name, client::WaitSnapshot::kTrue, 1s * kTimeMultiplier,
      60s * kTimeMultiplier));
  // A schedule restores only to times from its first snapshot on, and a snapshot's time can be
  // ahead of the clock when it completes.
  const auto first_snapshot = ASSERT_RESULT(snapshot_util.WaitScheduleSnapshot(schedule_id));
  const HybridTime first_snapshot_time(first_snapshot.entry().snapshot_hybrid_time());
  ASSERT_OK(WaitFor(
      [this, first_snapshot_time] { return LeaderMaster().Now() > first_snapshot_time; },
      10s * kTimeMultiplier, "Clock past the first snapshot"));
  const auto restore_at = LeaderMaster().Now();
  auto db_conn = ASSERT_RESULT(ConnectToDB(db_name));
  ASSERT_OK(db_conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  ASSERT_RESULT(snapshot_util.WaitScheduleSnapshot(schedule_id, restore_at));
  ASSERT_OK(SeedCopies());
  // Leaves the copy entries to be pushed before the restore, in a database it does not restore.
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_other (k INT PRIMARY KEY)"));
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds);

  ASSERT_OK(snapshot_util.RestoreSnapshotSchedule(schedule_id, restore_at));
  ASSERT_RESULT(RunCycleUntil([this, reseeds](const PushCycleResult&) {
    return PushCounter(METRIC_local_catalog_push_reseeds) > reseeds;
  }));

  const auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  const auto reseed = std::ranges::find_if(
      pushes, [](const auto& push) { return push.reseed_required(); });
  ASSERT_NE(reseed, pushes.end());
  auto consensus = ASSERT_RESULT(LeaderMaster().sys_catalog().tablet_peer()->GetRaftConsensus());
  ASSERT_EQ(reseed->leader_term(), consensus->LeaderTerm());
  const auto reseed_from = OpId::FromPB(reseed->from_op_id());
  for (const auto& push : pushes) {
    if (!push.reseed_required()) {
      ASSERT_LE(push.to_op_id().index(), reseed_from.index) << push.ShortDebugString();
    }
  }
  ASSERT_TRUE(std::ranges::any_of(pushes, [&reseed_from](const auto& push) {
    return !push.reseed_required() && OpId::FromPB(push.to_op_id()) == reseed_from;
  }));

  const auto next = ASSERT_RESULT(consensus->ReadReplicatedMessagesForXCluster(
      reseed_from, CoarseMonoClock::Now() + 10s * kTimeMultiplier,
      /* fetch_single_entry = */ false));
  ASSERT_FALSE(next.result.messages.empty());
  const auto& restore = *next.result.messages.front();
  ASSERT_EQ(restore.id().index(), reseed_from.index + 1);
  ASSERT_EQ(restore.op_type(), consensus::OperationType::SNAPSHOT_OP);
  ASSERT_EQ(
      restore.snapshot_request().operation(),
      tserver::TabletSnapshotOpRequestPB::RESTORE_SYS_CATALOG);

  // No safe time at or after the restore reaches the copy.
  const HybridTime restore_time(restore.hybrid_time());
  for (const auto& push : pushes) {
    if (push.has_safe_time()) {
      ASSERT_LT(HybridTime(push.safe_time()), restore_time) << push.ShortDebugString();
    }
  }
  // A copy that answers a reseed by bootstrapping again has its target state reset.
  const auto state = Pusher().TEST_GetTargetState(TsUuid(0));
  if (state && state->safe_time.is_valid()) {
    ASSERT_LT(state->safe_time, restore_time);
  }
}

// With invalidation messages off no cycle pushes, so a release that carries catalog versions is
// sent without a gate. A flag validator refuses invalidation messages off with object locking on,
// so this runs in process, where the master's flag is set directly.
TEST_F(PgLocalCatalogPushTest, UngatedWhenInvalidationMessagesOff) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const auto ungated = PushCounter(METRIC_local_catalog_release_ungated);
  const auto certifications = PushCounter(METRIC_local_catalog_release_certifications);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_invalidation_messages) = false;
  auto restore = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_invalidation_messages) = true;
  });
  ASSERT_OK(conn.Execute("ALTER TABLE local_catalog_t ADD COLUMN c2 INT"));
  ASSERT_GT(PushCounter(METRIC_local_catalog_release_ungated), ungated);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_release_certifications), certifications);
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
  // Each batch can end past the cycle's end, at a different position for each copy.
  ASSERT_GE(new_state->position->index, result.end_index);
  ASSERT_GE(old_state->position->index, result.end_index);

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

// A leader master that shuts down with a push in flight stops without waiting for the answer. The
// next leader catches the copy up and completes the releases of later DDLs.
TEST_F(PgLocalCatalogPushFailoverTest, ShutdownWithPushInFlight) {
  ASSERT_OK(SeedCopies());
  auto* old_leader = &LeaderMaster();
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  const int32_t delay_ms = 5000 * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_answer_delay_ms) = delay_ms;
  const auto rpcs = PushCounter(METRIC_local_catalog_push_rpcs, old_leader);
  const auto answered = LocalCatalogService().TEST_NumAnswered();

  // The tracker belongs to the old leader's master, which the shutdown below destroys.
  const auto mem_tracker = PushMemTracker();
  const auto old_leader_uuid = old_leader->permanent_uuid();
  auto cycle = RunCycleAsync(old_leader);
  ASSERT_OK(WaitFor(
      [&] { return PushCounter(METRIC_local_catalog_push_rpcs, old_leader) > rpcs; },
      30s * kTimeMultiplier, "Push in flight"));
  // The pusher shuts down only when its master does.
  const auto start = CoarseMonoClock::Now();
  old_leader->Shutdown();
  ASSERT_LT(CoarseMonoClock::Now() - start, delay_ms * 1ms);
  const auto result = cycle.get();
  ASSERT_NOK(result);
  ASSERT_TRUE(result.status().IsShutdownInProgress()) << result.status();
  ASSERT_EQ(mem_tracker->consumption(), 0);

  // The answer arrives after the master has shut down.
  ASSERT_OK(WaitFor(
      [this, answered] { return LocalCatalogService().TEST_NumAnswered() > answered; },
      delay_ms * 2ms, "Push answered"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_answer_delay_ms) = 0;
  ASSERT_OK(WaitFor(
      [this, &old_leader_uuid]() -> Result<bool> {
        auto leader = cluster_->GetLeaderMiniMaster();
        return leader.ok() && (*leader)->permanent_uuid() != old_leader_uuid;
      },
      30s * kTimeMultiplier, "New master leader"));
  ASSERT_RESULT(RunCycleUntilCaughtUp());
  ASSERT_TRUE(FindCommit(RecordsOf(LocalCatalogService().TEST_TakeRecordedPushes()),
                         "local_catalog_t"));

  // The new leader completes the releases: the second DDL takes the lock the first released.
  ASSERT_OK(conn.Execute("ALTER TABLE local_catalog_t ADD COLUMN c2 INT"));
  ASSERT_OK(conn.Execute("ALTER TABLE local_catalog_t ADD COLUMN c3 INT"));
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

// The copy is not a system catalog tablet: it has a transaction participant that does not resolve
// transaction statuses, and it does not enter quiescent mode.
TEST_F(PgLocalCatalogCopyTest, CopyIsNotSysCatalogTablet) {
  MatchingLogSink resolution_off("transaction status resolution is off");
  MatchingLogSink resolution_on("starting transaction status resolution");
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));

  const auto copy_lines = [](const MatchingLogSink& sink) {
    return std::ranges::count_if(sink.lines(), [](const auto& line) {
      return line.find(kLocalCatalogTabletId) != std::string::npos;
    });
  };
  ASSERT_OK(WaitFor(
      [&] { return copy_lines(resolution_off) > 0; }, 30s * kTimeMultiplier,
      "Copy's transaction load finished"));
  ASSERT_EQ(copy_lines(resolution_on), 0);

  auto peer = Copy().TEST_tablet_peer();
  ASSERT_TRUE(peer);
  auto tablet = ASSERT_RESULT(peer->shared_tablet());
  ASSERT_FALSE(tablet->is_sys_catalog());
  ASSERT_TRUE(tablet->local_catalog_copy());
  ASSERT_TRUE(tablet->transaction_participant());

  auto status = peer->EnterQuiescentMode(OpId(1, 1));
  ASSERT_TRUE(status.IsNotSupported()) << status;
}

// Master writes an AutoFlags config op on every promotion. The op writes nothing to RocksDB, so
// when it is master's last op, the copy's bootstrap replays it from the copied log, and skips it.
TEST_F(PgLocalCatalogCopyTest, AutoFlagsConfigOpIsSkipped) {
  // The restart's own catalog writes land before the copy downloads.
  ASSERT_OK(WaitForPause(
      &FLAGS_TEST_local_catalog_pause_before_download, "before download",
      [this] { return RestartCopyTs(); }));
  auto resume = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_before_download) = false;
  });
  auto leader_consensus =
      ASSERT_RESULT(LeaderMaster().sys_catalog().tablet_peer()->GetRaftConsensus());
  // Wait for master's log to stop growing, so the promotion is its last op.
  ASSERT_OK(WaitFor(
      [&leader_consensus, last = OpId()]() mutable {
        const auto current = leader_consensus->GetLastReceivedOpId();
        const bool stable = current == last;
        last = current;
        return stable;
      },
      60s * kTimeMultiplier, "Master's log is idle", 2s));

  auto proxy = ASSERT_RESULT(cluster_->GetLeaderMasterProxy<master::MasterClusterProxy>());
  master::PromoteAutoFlagsRequestPB req;
  req.set_max_flag_class(ToString(AutoFlagClass::kExternal));
  req.set_promote_non_runtime_flags(true);
  // Bumps the config version, and so writes the op, even when no flag is left to promote.
  req.set_force(true);
  master::PromoteAutoFlagsResponsePB resp;
  rpc::RpcController controller;
  controller.set_timeout(30s * kTimeMultiplier);
  ASSERT_OK(proxy.PromoteAutoFlags(req, &resp, &controller));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
  ASSERT_TRUE(resp.flags_promoted()) << resp.ShortDebugString();

  const auto promotion_op_id = leader_consensus->GetLastReceivedOpId();

  MatchingLogSink skipped("Skipping AutoFlags config op");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_before_download) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_GT(skipped.size(), 0) << "Promotion at " << promotion_op_id << ", master's last op "
                               << leader_consensus->GetLastReceivedOpId();
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstrap_attempts), 1);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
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
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
    PgLocalCatalogCopyTest::SetUp();
    // kCopyTsIndex runs no postgres and therefore has no automatic YSQL lease.
    // RunCycleUntilCaughtUp requires every tserver to be a push target, which
    // requires a live YSQL lease, so start one here.
    ASSERT_OK(CopyTs().server()->StartYSQLLeaseRefresher());
  }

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

// A batch from behind the copy's position that ends at it, as two releases built from the same
// position send, is answered GAP, and its later safe time holds for the copy.
TEST_F(PgLocalCatalogApplyTest, BatchEndingAtPositionAdvancesSafeTime) {
  const auto p = ASSERT_RESULT(CatchUp());
  ASSERT_GT(p.index, 0);
  const auto safe_time = Copy().safe_time();
  ASSERT_TRUE(safe_time.is_valid());
  const auto later = safe_time.AddSeconds(1);
  const auto resp = ASSERT_RESULT(PushToCopy(
      OpId(p.term, p.index - 1), p, /* reseed_required= */ false, /* leader_term= */ -1,
      kCopyTsIndex, later));
  ASSERT_EQ(resp.code(), PushResponsePB::GAP) << resp.ShortDebugString();
  ASSERT_EQ(OpId::FromPB(resp.applied_op_id()), p);
  ASSERT_EQ(Copy().applied_op_id(), p);
  ASSERT_EQ(Copy().safe_time(), later);
}

// Release pages carry the term of the leader that built them, so a reseed from an older leader does
// not discard a copy that those pages reached.
TEST_F(PgLocalCatalogApplyTest, ReleasePagesRaiseLeaderTerm) {
  const auto p = ASSERT_RESULT(CatchUp());
  const auto safe_time = Copy().safe_time();
  ASSERT_TRUE(safe_time.is_valid());
  // Far above the term of any push the copy has seen.
  const int64_t new_term = p.term + 1000;
  const auto later = safe_time.AddSeconds(1);
  tserver::LocalCatalogChangesPB changes;
  auto* page = changes.add_pages();
  p.ToPB(page->mutable_from_op_id());
  p.ToPB(page->mutable_to_op_id());
  page->set_leader_term(new_term);
  page->set_safe_time(later.ToUint64());
  ASSERT_EQ(
      Copy().GateRelease(
          later, changes.SerializeAsString(), CoarseMonoClock::Now() + 30s * kTimeMultiplier),
      tserver::LocalCatalogGateResult::kPass);

  const auto resp = ASSERT_RESULT(PushToCopy(
      OpId::Min(), OpId::Min(), /* reseed_required= */ true, /* leader_term= */ new_term - 1));
  ASSERT_EQ(resp.code(), PushResponsePB::OK) << resp.ShortDebugString();
  ASSERT_EQ(Copy().state(), tserver::LocalCatalogCopyState::kOpen);
  ASSERT_EQ(Copy().applied_op_id(), p);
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

// A push equal to one still queued is not queued again: it waits for the first, which advances P,
// and is answered GAP, since it no longer starts at P.
TEST_F(PgLocalCatalogApplyTest, OverlappingPushesAreIdempotent) {
  const auto p = ASSERT_RESULT(CatchUp());
  ASSERT_TRUE(p.valid());
  // next need not exist on the master; with no records in the push the apply is a no-op.
  const auto next = OpId(p.term, p.index + 1);

  MatchingLogSink paused("Pausing at in apply");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_apply) = true;
  auto unpause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_apply) = false;
  });

  Result<PushResponsePB> result1 = STATUS(Uninitialized, "");
  Result<PushResponsePB> result2 = STATUS(Uninitialized, "");
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, p, next, &result1] { result1 = PushToCopy(p, next); });
  ASSERT_OK(WaitFor(
      [&paused] { return paused.size() >= 1; },
      30s * kTimeMultiplier, "First push paused in apply"));
  thread_holder.AddThreadFunctor([this, p, next, &result2] { result2 = PushToCopy(p, next); });
  // The second push waits behind the first; it never reaches the apply while the first holds it.
  SleepFor(1s * kTimeMultiplier);
  ASSERT_EQ(paused.size(), 1);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_apply) = false;
  thread_holder.JoinAll();

  ASSERT_OK(result1);
  ASSERT_OK(result2);
  ASSERT_EQ(result1->code(), PushResponsePB::OK) << result1->ShortDebugString();
  ASSERT_EQ(OpId::FromPB(result1->applied_op_id()), next);
  ASSERT_EQ(result2->code(), PushResponsePB::GAP) << result2->ShortDebugString();
  ASSERT_EQ(OpId::FromPB(result2->applied_op_id()), next);
  ASSERT_EQ(paused.size(), 1);
  ASSERT_EQ(Copy().applied_op_id(), next);
}

// A release carries as many whole pages as fit its budget. The copy answers BEHIND until the rest
// reaches it through the retries of the release and the cycle they request.
TEST_F(PgLocalCatalogApplyTest, ReleaseCarriesPagesWithinBudget) {
  constexpr uint32_t kInlineMaxBytes = 16_KB;
  // The budget of each release's pages; room is left for the rest of the request.
  constexpr size_t kBudget = kInlineMaxBytes - 1_KB;
  // Long enough for the pages of a release to be applied, so that the copy answers BEHIND only
  // when they do not reach the release's safe time.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_release_apply_wait_ms) = 5000 * kTimeMultiplier;
  // Set before any DDL below, so that every release the test records was built with this budget.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_release_inline_max_bytes) = kInlineMaxBytes;
  ASSERT_RESULT(CatchUp());
  auto conn = ASSERT_RESULT(Connect());
  const auto db_oid = ASSERT_RESULT(
      conn.FetchRow<PGOid>("SELECT oid FROM pg_database WHERE datname = current_database()"));
  const auto behind = CopyCounter(METRIC_local_catalog_release_behind);
  const auto certifications = PushCounter(METRIC_local_catalog_release_certifications);

  ASSERT_OK(conn.Execute("BEGIN"));
  for (int i = 0; i != 10; ++i) {
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE lc_paged_t$0 (k INT PRIMARY KEY, v1 INT, v2 INT, v3 INT, v4 INT)", i));
  }
  // Its columns are written in one log entry, a page over the budget that no release carries.
  std::string wide_columns;
  for (int i = 0; i != 300; ++i) {
    wide_columns += Format(", lc_wide_column_$0 INT", i);
  }
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE lc_paged_wide (k INT PRIMARY KEY$0)", wide_columns));
  // Each read takes one log entry and seals a page; a release has room for a few of them.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_max_batch_size_bytes) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_push_page_bytes) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_record_queued_release_pages) = true;
  ASSERT_OK(conn.Execute("COMMIT"));

  const auto pg_class_id = GetPgsqlTableId(db_oid, kPgClassTableOid);
  ASSERT_OK(WaitFor(
      [this, &pg_class_id]() -> Result<bool> {
        const auto rows = VERIFY_RESULT(Copy().TEST_ReadCopyRows(pg_class_id)).first;
        return std::ranges::any_of(rows, [](const auto& row) {
          return row.find("lc_paged_wide") != std::string::npos;
        });
      },
      60s * kTimeMultiplier, "Copy holds the DDL"));

  ASSERT_GT(PushCounter(METRIC_local_catalog_release_certifications), certifications);
  ASSERT_GT(CopyCounter(METRIC_local_catalog_release_behind), behind);
  const auto queued = Copy().TEST_queued_release_pages();
  ASSERT_TRUE(std::ranges::any_of(queued, [](const auto& entry) { return entry.first > 1; }))
      << AsString(queued);
  for (const auto& [pages, bytes] : queued) {
    ASSERT_LE(bytes, kBudget) << AsString(queued);
  }
}

// A push the applier has not applied in time to answer by the RPC deadline is answered GAP at the
// copy's position. It stays queued, and is applied once the applier resumes.
TEST_F(PgLocalCatalogApplyTest, PushNotAppliedByDeadlineAnswersGap) {
  const auto p = ASSERT_RESULT(CatchUp());
  // With no records the apply is a no-op, so next need not exist on the master.
  const auto next = OpId(p.term, p.index + 1);

  MatchingLogSink paused("Pausing at in apply");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_apply) = true;
  auto unpause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_apply) = false;
  });

  auto proxy = cluster_->GetTServerProxy<tserver::LocalCatalogServiceProxy>(kCopyTsIndex);
  tserver::PushCatalogChangesRequestPB req;
  p.ToPB(req.mutable_from_op_id());
  next.ToPB(req.mutable_to_op_id());
  PushResponsePB resp;
  rpc::RpcController controller;
  controller.set_timeout(3s * kTimeMultiplier);
  ASSERT_OK(proxy.PushCatalogChanges(req, &resp, &controller));
  ASSERT_EQ(resp.code(), PushResponsePB::GAP) << resp.ShortDebugString();
  ASSERT_EQ(OpId::FromPB(resp.applied_op_id()), p);
  ASSERT_EQ(paused.size(), 1);
  ASSERT_EQ(Copy().applied_op_id(), p);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_apply) = false;
  ASSERT_OK(WaitFor(
      [this, &next] { return Copy().applied_op_id() == next; }, 30s * kTimeMultiplier,
      "Queued push applied"));
}

// Pages of a release from a position where queued pages reach at least as far are not queued
// again. Pages from it that reach further replace the queued ones, which are then not applied.
TEST_F(PgLocalCatalogApplyTest, ReleasePagesReachingFurtherReplaceQueuedOnes) {
  const auto p = ASSERT_RESULT(CatchUp());
  // With no records the applies are no-ops, so these positions need not exist on the master.
  const auto near = OpId(p.term, p.index + 1);
  const auto far = OpId(p.term, p.index + 2);
  auto pages_to = [&p](const OpId& to) {
    tserver::LocalCatalogChangesPB changes;
    auto* page = changes.add_pages();
    p.ToPB(page->mutable_from_op_id());
    to.ToPB(page->mutable_to_op_id());
    return changes.SerializeAsString();
  };
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_record_queued_release_pages) = true;
  MatchingLogSink paused("Pausing at applier");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_applier) = true;
  auto unpause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_applier) = false;
  });

  // The copy cannot reach this safe time, so each gate queues its pages and answers BEHIND.
  const auto deadline = CoarseMonoClock::Now() + 30s * kTimeMultiplier;
  ASSERT_EQ(
      Copy().GateRelease(HybridTime::kMax, pages_to(near), deadline),
      tserver::LocalCatalogGateResult::kBehind);
  ASSERT_OK(WaitFor(
      [&paused] { return paused.size() > 0; }, 30s * kTimeMultiplier, "Applier paused"));
  ASSERT_EQ(
      Copy().GateRelease(HybridTime::kMax, pages_to(near), deadline),
      tserver::LocalCatalogGateResult::kBehind);
  ASSERT_EQ(
      Copy().GateRelease(HybridTime::kMax, pages_to(far), deadline),
      tserver::LocalCatalogGateResult::kBehind);
  const auto queued = Copy().TEST_queued_release_pages();
  ASSERT_EQ(queued.size(), 2) << AsString(queued);

  // Had the first pages been applied, the copy would be at near, where the further pages, which
  // start at p, answer GAP.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_applier) = false;
  ASSERT_OK(WaitFor(
      [this, &far] { return Copy().applied_op_id() == far; }, 30s * kTimeMultiplier,
      "Further pages applied"));
}

// Lock releases gated on the tserver copies of the catalog, on an external cluster of two tservers,
// so that each tserver runs its own postgres.
class PgLocalCatalogReleaseTest : public LibPqTestBase {
 protected:
  static constexpr size_t kDdlTs = 0;
  static constexpr size_t kOtherTs = 1;
  static constexpr uint32_t kPgClassOid = 1259;
  static constexpr uint32_t kPgAttributeOid = 1249;
  static constexpr uint32_t kPgAuthIdOid = 1260;

  int GetNumTabletServers() const override { return 2; }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    for (auto* flags : {&options->extra_master_flags, &options->extra_tserver_flags}) {
      flags->push_back("--enable_local_tserver_catalog=true");
      AppendFlagToAllowedPreviewFlagsCsv(*flags, "enable_local_tserver_catalog");
      flags->push_back("--enable_object_locking_for_table_locks=true");
      flags->push_back("--ysql_yb_ddl_transaction_block_enabled=true");
      flags->push_back("--enable_ysql_operation_lease=true");
      flags->push_back("--ysql_yb_enable_invalidation_messages=true");
      flags->push_back("--ysql_enable_auto_analyze=false");
      flags->push_back("--local_catalog_bootstrap_retry_max_backoff_ms=1000");
    }
    // No timer cycles: the copies move only through releases and the cycles they request.
    options->extra_master_flags.push_back("--local_catalog_push_interval_ms=3600000");
    // The catalog versions cache requests a cycle when a DDL bumps a version, which would bring the
    // copies the DDL without the gate.
    options->extra_master_flags.push_back("--enable_heartbeat_pg_catalog_versions_cache=false");
    options->extra_tserver_flags.push_back("--TEST_enable_local_catalog_read_copy_rows=true");
  }

  void SetUp() override {
    LibPqTestBase::SetUp();
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      ASSERT_OK(WaitFor(
          [this, i]() -> Result<bool> {
            auto state = TsMetric(i, "local_catalog_copy_state");
            return state.ok() && *state == 2;
          },
          120s * kTimeMultiplier, Format("Copy on tserver $0 open", i)));
    }
    // A first gated release brings every copy to a safe time.
    auto conn = ASSERT_RESULT(ConnectTo(kDdlTs));
    ASSERT_OK(conn.Execute("CREATE TABLE lc_warmup (k INT PRIMARY KEY)"));
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      ASSERT_OK(WaitFor(
          [this, i]() -> Result<bool> {
            return VERIFY_RESULT(TsMetric(i, "local_catalog_safe_time_micros")) > 0;
          },
          60s * kTimeMultiplier, Format("Copy on tserver $0 has a safe time", i)));
    }
  }

  ExternalTabletServer& TServer(size_t idx) { return *cluster_->tablet_server(idx); }

  Result<PGConn> ConnectTo(size_t idx) { return ConnectToTs(TServer(idx)); }

  Result<int64_t> TsMetric(size_t idx, const char* name) {
    return TServer(idx).GetMetric<int64_t>("server", nullptr, name, "value");
  }

  Result<int64_t> MasterMetric(const char* name, ExternalMaster* master = nullptr) {
    return (master ? master : cluster_->GetLeaderMaster())
        ->GetMetric<int64_t>("cluster", nullptr, name, "value");
  }

  Result<uint32_t> DatabaseOid(PGConn* conn) {
    return conn->FetchRow<PGOid>(
        "SELECT oid FROM pg_database WHERE datname = current_database()");
  }

  // The rows of a catalog table in the copy on tserver idx, read at the copy's safe time.
  Result<std::vector<std::string>> CopyRows(size_t idx, uint32_t db_oid, uint32_t table_oid) {
    auto proxy = cluster_->GetTServerProxy<tserver::LocalCatalogServiceProxy>(idx);
    tserver::TEST_ReadCopyRowsRequestPB req;
    req.set_table_id(GetPgsqlTableId(db_oid, table_oid));
    tserver::TEST_ReadCopyRowsResponsePB resp;
    rpc::RpcController controller;
    controller.set_timeout(30s * kTimeMultiplier);
    RETURN_NOT_OK(proxy.TEST_ReadCopyRows(req, &resp, &controller));
    return std::vector<std::string>(resp.rows().begin(), resp.rows().end());
  }

  // Whether a row of the table in the copy on tserver idx contains every one of the texts.
  Result<bool> CopyHasRow(
      size_t idx, uint32_t db_oid, uint32_t table_oid, const std::vector<std::string>& texts) {
    for (const auto& row : VERIFY_RESULT(CopyRows(idx, db_oid, table_oid))) {
      if (std::all_of(texts.begin(), texts.end(), [&row](const auto& text) {
            return row.find(text) != std::string::npos;
          })) {
        return true;
      }
    }
    return false;
  }

  Status SetOnTServers(const std::string& flag, const std::string& value) {
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      RETURN_NOT_OK(cluster_->SetFlag(&TServer(i), flag, value));
    }
    return Status::OK();
  }
};

// The DDL's catalog change is in the other tserver's copy once the DDL returns.
TEST_F(PgLocalCatalogReleaseTest, CrossTserverDdlVisibleImmediately) {
  auto conn = ASSERT_RESULT(ConnectTo(kDdlTs));
  const auto db_oid = ASSERT_RESULT(DatabaseOid(&conn));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  const auto behind = ASSERT_RESULT(TsMetric(kOtherTs, "local_catalog_release_behind"));
  ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN lc_c2 INT"));
  ASSERT_TRUE(ASSERT_RESULT(CopyHasRow(kOtherTs, db_oid, kPgAttributeOid, {"lc_c2"})));
  // The release's own pages brought the change: a BEHIND answer would have requested a cycle.
  ASSERT_EQ(ASSERT_RESULT(TsMetric(kOtherTs, "local_catalog_release_behind")), behind);

  auto other = ASSERT_RESULT(ConnectTo(kOtherTs));
  ASSERT_OK(other.Execute("INSERT INTO t (k, lc_c2) VALUES (1, 1)"));
}

// With the DDL's own release dropped, master's DDL verifier releases the locks, and that release
// is gated too: once DML on the table gets its lock on the other tserver, the copy there holds the
// DDL.
TEST_F(PgLocalCatalogReleaseTest, VerifierOnlyReleaseIsGated) {
  auto conn = ASSERT_RESULT(ConnectTo(kDdlTs));
  const auto db_oid = ASSERT_RESULT(DatabaseOid(&conn));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  ASSERT_OK(cluster_->SetFlag(&TServer(kDdlTs), "TEST_drop_pg_object_lock_release", "true"));
  ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN lc_c2 INT"));

  auto other = ASSERT_RESULT(ConnectTo(kOtherTs));
  ASSERT_OK(other.Execute("INSERT INTO t (k, lc_c2) VALUES (1, 1)"));
  ASSERT_TRUE(ASSERT_RESULT(CopyHasRow(kOtherTs, db_oid, kPgAttributeOid, {"lc_c2"})));
}

// A DDL in an explicit transaction block is in the other tserver's copy once COMMIT returns.
TEST_F(PgLocalCatalogReleaseTest, ExplicitBlockDdlVisibleImmediately) {
  auto conn = ASSERT_RESULT(ConnectTo(kDdlTs));
  const auto db_oid = ASSERT_RESULT(DatabaseOid(&conn));
  const auto behind = ASSERT_RESULT(TsMetric(kOtherTs, "local_catalog_release_behind"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE lc_block_t (k INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_TRUE(ASSERT_RESULT(CopyHasRow(kOtherTs, db_oid, kPgClassOid, {"lc_block_t"})));
  ASSERT_EQ(ASSERT_RESULT(TsMetric(kOtherTs, "local_catalog_release_behind")), behind);
}

class PgLocalCatalogReleaseNoIncrementTest : public PgLocalCatalogReleaseTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLocalCatalogReleaseTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.push_back(
        "--ysql_pg_conf_csv=yb_test_make_all_ddl_statements_incrementing=false,"
        "yb_always_increment_catalog_version_on_ddl=false");
  }
};

// A DDL that does not increment the catalog version is gated as well.
TEST_F(PgLocalCatalogReleaseNoIncrementTest, NonIncrementingDdlIsGated) {
  auto conn = ASSERT_RESULT(ConnectTo(kDdlTs));
  const auto db_oid = ASSERT_RESULT(DatabaseOid(&conn));
  const auto version_query =
      "SELECT current_version FROM pg_yb_catalog_version WHERE db_oid = "
      "(SELECT oid FROM pg_database WHERE datname = current_database())";
  const auto version_before = ASSERT_RESULT(conn.FetchRow<PGUint64>(version_query));
  ASSERT_OK(conn.Execute("CREATE TABLE lc_no_increment_t (k INT PRIMARY KEY)"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>(version_query)), version_before);
  ASSERT_TRUE(ASSERT_RESULT(CopyHasRow(kOtherTs, db_oid, kPgClassOid, {"lc_no_increment_t"})));
}

// While the other tserver's applier is paused, its copy cannot reach the release's safe time: the
// release there answers that the copy is behind and keeps the locks, so DML on the table waits.
// Once the applier runs again, the DDL and the DML both finish.
TEST_F(PgLocalCatalogReleaseTest, GateHoldsDdlWhileApplierIsPaused) {
  auto conn = ASSERT_RESULT(ConnectTo(kDdlTs));
  auto other = ASSERT_RESULT(ConnectTo(kOtherTs));
  auto observer = ASSERT_RESULT(ConnectTo(kOtherTs));
  ASSERT_OK(observer.Execute("SET yb_locks_min_txn_age = '0s'"));
  const auto db_oid = ASSERT_RESULT(DatabaseOid(&conn));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  const auto behind_before = ASSERT_RESULT(TsMetric(kOtherTs, "local_catalog_release_behind"));

  // Declared before the threads, so that they outlive them, and the applier is resumed before the
  // threads are joined.
  std::atomic<bool> ddl_done{false};
  std::atomic<bool> dml_done{false};
  Status ddl_status;
  Status dml_status;
  TestThreadHolder threads;
  ASSERT_OK(cluster_->SetFlag(&TServer(kOtherTs), "TEST_local_catalog_pause_applier", "true"));
  CancelableScopeExit resume_applier([this] {
    WARN_NOT_OK(
        cluster_->SetFlag(&TServer(kOtherTs), "TEST_local_catalog_pause_applier", "false"),
        "Cannot resume the applier");
  });

  threads.AddThreadFunctor([&conn, &ddl_done, &ddl_status] {
    ddl_status = conn.Execute("ALTER TABLE t ADD COLUMN lc_c2 INT");
    ddl_done = true;
  });
  ASSERT_OK(WaitFor(
      [this, behind_before]() -> Result<bool> {
        return VERIFY_RESULT(TsMetric(kOtherTs, "local_catalog_release_behind")) > behind_before;
      },
      60s * kTimeMultiplier, "Release answered behind"));

  threads.AddThreadFunctor([&other, &dml_done, &dml_status] {
    dml_status = other.Execute("INSERT INTO t VALUES (1)");
    dml_done = true;
  });
  ASSERT_OK(WaitFor(
      [&observer]() -> Result<bool> {
        // pg_locks asks every transaction status tablet, and can fail while a leader moves.
        auto waiting = observer.FetchRow<int64_t>(
            "SELECT COUNT(*) FROM pg_locks WHERE relation = 't'::regclass AND NOT granted");
        return waiting.ok() && *waiting > 0;
      },
      60s * kTimeMultiplier, "INSERT waits for its lock"));
  ASSERT_FALSE(ddl_done.load());
  ASSERT_FALSE(dml_done.load());
  ASSERT_FALSE(ASSERT_RESULT(CopyHasRow(kOtherTs, db_oid, kPgAttributeOid, {"lc_c2"})));

  ASSERT_OK(cluster_->SetFlag(&TServer(kOtherTs), "TEST_local_catalog_pause_applier", "false"));
  resume_applier.Cancel();
  threads.JoinAll();
  ASSERT_OK(ddl_status);
  ASSERT_OK(dml_status);
  ASSERT_TRUE(ASSERT_RESULT(CopyHasRow(kOtherTs, db_oid, kPgAttributeOid, {"lc_c2"})));
}

// A failed certification sends the release to no tserver, so every tserver keeps the locks, and the
// DDL returns without waiting for its deadline. Once certifications succeed again, the cleanup
// poller relaunches the release, gated.
TEST_F(PgLocalCatalogReleaseTest, CertificationFailureSendsNothing) {
  auto conn = ASSERT_RESULT(ConnectTo(kDdlTs));
  const auto db_oid = ASSERT_RESULT(DatabaseOid(&conn));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  auto* master = cluster_->GetLeaderMaster();
  const auto failures_before =
      ASSERT_RESULT(MasterMetric("local_catalog_release_certify_failures"));
  ASSERT_OK(cluster_->SetFlag(master, "TEST_local_catalog_fail_release_certify", "true"));

  const auto start = MonoTime::Now();
  ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN lc_c2 INT"));
  ASSERT_LT(MonoTime::Now() - start, MonoDelta::FromSeconds(30));
  ASSERT_GT(ASSERT_RESULT(MasterMetric("local_catalog_release_certify_failures")), failures_before);

  // Declared before the threads, so that they outlive them, and certifications are restored before
  // the threads are joined.
  std::atomic<bool> dml_done{false};
  Status dml_status;
  auto other = ASSERT_RESULT(ConnectTo(kOtherTs));
  TestThreadHolder threads;
  CancelableScopeExit restore_certify([this, master] {
    WARN_NOT_OK(
        cluster_->SetFlag(master, "TEST_local_catalog_fail_release_certify", "false"),
        "Cannot restore release certification");
  });
  threads.AddThreadFunctor([&other, &dml_done, &dml_status] {
    dml_status = other.Execute("INSERT INTO t VALUES (1)");
    dml_done = true;
  });
  auto own = ASSERT_RESULT(ConnectTo(kDdlTs));
  ASSERT_OK(own.Execute("SET statement_timeout = '2s'"));
  ASSERT_NOK(own.Execute("INSERT INTO t VALUES (2)"));
  ASSERT_FALSE(dml_done.load());

  const auto certifications_before =
      ASSERT_RESULT(MasterMetric("local_catalog_release_certifications"));
  ASSERT_OK(cluster_->SetFlag(master, "TEST_local_catalog_fail_release_certify", "false"));
  restore_certify.Cancel();
  threads.JoinAll();
  ASSERT_OK(dml_status);
  ASSERT_GT(
      ASSERT_RESULT(MasterMetric("local_catalog_release_certifications")), certifications_before);
  ASSERT_TRUE(ASSERT_RESULT(CopyHasRow(kOtherTs, db_oid, kPgAttributeOid, {"lc_c2"})));
}

class PgLocalCatalogReleaseFailoverTest : public PgLocalCatalogReleaseTest {
 protected:
  int GetNumMasters() const override { return 3; }
};

// A leader stepping down while it certifies a release sends nothing; the new leader relaunches the
// persisted release, gated.
TEST_F(PgLocalCatalogReleaseFailoverTest, LeaderChangeMidRelease) {
  auto conn = ASSERT_RESULT(ConnectTo(kDdlTs));
  const auto db_oid = ASSERT_RESULT(DatabaseOid(&conn));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  auto* old_leader = cluster_->GetLeaderMaster();
  const auto certifications_before =
      ASSERT_RESULT(MasterMetric("local_catalog_release_certifications", old_leader));
  const auto failures_before =
      ASSERT_RESULT(MasterMetric("local_catalog_release_certify_failures", old_leader));
  // The old leader checks its term after the step down below.
  ASSERT_OK(cluster_->SetFlag(
      old_leader, "TEST_local_catalog_push_delay_before_term_check_ms",
      std::to_string(5000 * kTimeMultiplier)));

  Status ddl_status;
  TestThreadHolder threads;
  threads.AddThreadFunctor([&conn, &ddl_status] {
    ddl_status = conn.Execute("ALTER TABLE t ADD COLUMN lc_c2 INT");
  });
  ASSERT_OK(WaitFor(
      [this, old_leader, certifications_before]() -> Result<bool> {
        return VERIFY_RESULT(MasterMetric("local_catalog_release_certifications", old_leader)) >
               certifications_before;
      },
      60s * kTimeMultiplier, "Old leader certifying the release"));
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
  ASSERT_OK(WaitFor(
      [this, old_leader, failures_before]() -> Result<bool> {
        return VERIFY_RESULT(MasterMetric("local_catalog_release_certify_failures", old_leader)) >
               failures_before;
      },
      60s * kTimeMultiplier, "Old leader's certification failed"));
  ASSERT_OK(cluster_->SetFlag(
      old_leader, "TEST_local_catalog_push_delay_before_term_check_ms", "0"));
  threads.JoinAll();
  ASSERT_OK(ddl_status);

  auto* new_leader = cluster_->GetLeaderMaster();
  ASSERT_NE(new_leader, old_leader);
  auto other = ASSERT_RESULT(ConnectTo(kOtherTs));
  ASSERT_OK(other.Execute("INSERT INTO t (k, lc_c2) VALUES (1, 1)"));
  ASSERT_GT(ASSERT_RESULT(MasterMetric("local_catalog_release_certifications", new_leader)), 0);
  ASSERT_TRUE(ASSERT_RESULT(CopyHasRow(kOtherTs, db_oid, kPgAttributeOid, {"lc_c2"})));
}

class PgLocalCatalogReleaseSkewedMasterTest : public PgLocalCatalogReleaseTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    PgLocalCatalogReleaseTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back("--time_source=skewed,-250");
  }
};

// With master's clock behind the tservers', the DDL is still in the other copy on return.
TEST_F(PgLocalCatalogReleaseSkewedMasterTest, MasterClockBehindCommit) {
  auto conn = ASSERT_RESULT(ConnectTo(kDdlTs));
  const auto db_oid = ASSERT_RESULT(DatabaseOid(&conn));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  for (int i = 0; i != 5; ++i) {
    const auto column = Format("lc_c$0", i);
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE t ADD COLUMN $0 INT", column));
    ASSERT_TRUE(ASSERT_RESULT(CopyHasRow(kOtherTs, db_oid, kPgAttributeOid, {column})))
        << column;
  }
}

// DDLs from both tservers at once are each in both copies when they return, and the copies end
// with the tables master has.
TEST_F(PgLocalCatalogReleaseTest, ConcurrentDdlsFromTwoTserversConverge) {
  constexpr int kIterations = 5;
  auto conn0 = ASSERT_RESULT(ConnectTo(0));
  auto conn1 = ASSERT_RESULT(ConnectTo(1));
  const auto db_oid = ASSERT_RESULT(DatabaseOid(&conn0));
  for (int i = 0; i != kIterations; ++i) {
    Status status0, status1;
    {
      TestThreadHolder threads;
      threads.AddThreadFunctor([&conn0, &status0, i] {
        status0 = conn0.ExecuteFormat("CREATE TABLE lc_p_$0 (k INT PRIMARY KEY)", i);
      });
      threads.AddThreadFunctor([&conn1, &status1, i] {
        status1 = conn1.ExecuteFormat("CREATE TABLE lc_q_$0 (k INT PRIMARY KEY)", i);
      });
      threads.JoinAll();
    }
    ASSERT_OK(status0);
    ASSERT_OK(status1);
    for (size_t ts = 0; ts != cluster_->num_tablet_servers(); ++ts) {
      for (const auto& name : {Format("lc_p_$0", i), Format("lc_q_$0", i)}) {
        ASSERT_TRUE(ASSERT_RESULT(CopyHasRow(ts, db_oid, kPgClassOid, {"\"" + name})))
            << "tserver " << ts << ": " << name;
      }
    }
  }

  auto master_names = ASSERT_RESULT(conn0.FetchRows<std::string>(
      "SELECT relname::text FROM pg_class WHERE relname ~ '^lc_[pq]_' AND relkind = 'r' "
      "ORDER BY 1"));
  ASSERT_EQ(master_names.size(), 2 * kIterations);
  for (size_t ts = 0; ts != cluster_->num_tablet_servers(); ++ts) {
    size_t found = 0;
    for (const auto& row : ASSERT_RESULT(CopyRows(ts, db_oid, kPgClassOid))) {
      for (const auto& name : master_names) {
        if (row.find("\"" + name + "\\000") != std::string::npos ||
            row.find("\"" + name + "\"") != std::string::npos) {
          ++found;
        }
      }
    }
    ASSERT_EQ(found, master_names.size()) << "tserver " << ts;
  }
}

// After ALTER ROLE ... NOLOGIN returns, every copy holds rolcanlogin false, and the role cannot log
// in on any tserver.
TEST_F(PgLocalCatalogReleaseTest, LoginAfterNoLoginFailsEverywhere) {
  auto conn = ASSERT_RESULT(ConnectTo(kDdlTs));
  ASSERT_OK(conn.Execute("CREATE ROLE lc_role LOGIN"));
  for (size_t ts = 0; ts != cluster_->num_tablet_servers(); ++ts) {
    ASSERT_OK(ConnectToTsAsUser(TServer(ts), "lc_role"));
  }
  ASSERT_OK(conn.Execute("ALTER ROLE lc_role NOLOGIN"));
  for (size_t ts = 0; ts != cluster_->num_tablet_servers(); ++ts) {
    ASSERT_TRUE(ASSERT_RESULT(CopyHasRow(
        ts, kTemplate1Oid, kPgAuthIdOid, {"lc_role", "rolcanlogin=bool_value: false"})))
        << "tserver " << ts;
  }
  for (size_t ts = 0; ts != cluster_->num_tablet_servers(); ++ts) {
    // A short timeout, since a refused login is retried until the timeout.
    ASSERT_NOK(PGConnBuilder({
      .host = TServer(ts).bind_host(),
      .port = TServer(ts).ysql_port(),
      .user = "lc_role",
      .connect_timeout = 5,
    }).Connect(/* simple_query_protocol= */ true)) << "tserver " << ts;
  }
}

// With global object locks and the copy on, the DDL's backend leaves the new catalog version to the
// release, and sends no SetTserverCatalogMessageList. Without global object locks it still does.
TEST_F(PgLocalCatalogReleaseTest, SharedVersionOptimizationFollowsGlobalLocks) {
  constexpr auto kMetric =
      "handler_latency_yb_tserver_PgClientService_SetTserverCatalogMessageList";
  auto message_list_rpcs = [this]() -> Result<int64_t> {
    return TServer(kDdlTs).GetMetric<int64_t>("server", nullptr, kMetric, "total_count");
  };
  {
    auto conn = ASSERT_RESULT(ConnectTo(kDdlTs));
    ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
    const auto before = ASSERT_RESULT(message_list_rpcs());
    ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN lc_c2 INT"));
    ASSERT_EQ(ASSERT_RESULT(message_list_rpcs()), before);
  }

  auto& ts = TServer(kDdlTs);
  ts.Shutdown();
  ts.mutable_flags()->push_back("--disable_global_object_locks=true");
  ASSERT_OK(ts.Restart());
  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        auto conn = ConnectTo(kDdlTs);
        return conn.ok();
      },
      120s * kTimeMultiplier, "Postgres on the restarted tserver"));
  auto conn = ASSERT_RESULT(ConnectTo(kDdlTs));
  const auto before = ASSERT_RESULT(message_list_rpcs());
  ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN lc_c3 INT"));
  ASSERT_GT(ASSERT_RESULT(message_list_rpcs()), before);
}

}  // namespace yb::pgwrapper
