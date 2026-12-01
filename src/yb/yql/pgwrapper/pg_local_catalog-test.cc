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
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_set>

#include "yb/cdc/cdc_service.pb.h"

#include "yb/client/client.h"
#include "yb/client/snapshot_test_util.h"

#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/hybrid_time.h"
#include "yb/common/opid.h"

#include "yb/consensus/consensus.messages.h"
#include "yb/consensus/consensus_meta.h"
#include "yb/consensus/log.h"
#include "yb/consensus/log_anchor_registry.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/docdb/consensus_frontier.h"
#include "yb/docdb/docdb_rocksdb_util.h"
#include "yb/docdb/docdb_util.h"

#include "yb/integration-tests/mini_cluster.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/master.h"
#include "yb/master/master_cluster.proxy.h"
#include "yb/master/master_encryption.proxy.h"
#include "yb/master/mini_master.h"
#include "yb/master/sys_catalog.h"
#include "yb/master/sys_catalog_pusher.h"

#include "yb/rocksdb/db.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/operations/write_operation.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_options.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/tablet_snapshots.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tserver/backup.pb.h"
#include "yb/tserver/local_catalog.proxy.h"
#include "yb/tserver/local_catalog_copy.h"
#include "yb/tserver/local_catalog_service.h"
#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/remote_bootstrap.proxy.h"
#include "yb/tserver/remote_bootstrap_file_downloader.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/env.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/metrics.h"
#include "yb/util/path_util.h"
#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

using namespace std::literals;

DECLARE_bool(TEST_check_broadcast_address);
DECLARE_bool(TEST_local_catalog_answer_gap);
DECLARE_bool(TEST_local_catalog_drop_checkpoint_regular_frontier);
DECLARE_bool(TEST_local_catalog_fail_peer_start);
DECLARE_bool(TEST_local_catalog_fail_transaction_load);
DECLARE_bool(TEST_local_catalog_answer_gap_behind);
DECLARE_bool(TEST_local_catalog_bootstrap_source_leader);
DECLARE_bool(TEST_local_catalog_fail_pushes);
DECLARE_bool(TEST_local_catalog_push_fail_batch_build);
DECLARE_bool(TEST_local_catalog_ignore_copy_session);
DECLARE_bool(TEST_local_catalog_pause_after_fixup);
DECLARE_bool(TEST_local_catalog_pause_after_preflush);
DECLARE_bool(TEST_local_catalog_pause_during_fetch);
DECLARE_bool(TEST_local_catalog_pause_load_finished);
DECLARE_bool(TEST_local_catalog_pause_reask);
DECLARE_bool(TEST_local_catalog_pause_source_selection);
DECLARE_bool(TEST_local_catalog_record_pushes);
DECLARE_bool(TEST_local_catalog_settle_op_below_frontier);
DECLARE_bool(TEST_local_catalog_skip_copy);
DECLARE_bool(TEST_pause_create_checkpoint);
DECLARE_bool(TEST_pause_sys_catalog_restore_before_shutdown_storages);
DECLARE_bool(TEST_pause_sys_catalog_restore_holding_checkpoint_lock);
DECLARE_bool(TEST_tablet_pause_apply_write_ops);
DECLARE_bool(advance_intents_flushed_op_id_to_match_regular);
DECLARE_bool(durable_wal_write);
DECLARE_bool(enable_local_tserver_catalog);
DECLARE_bool(enable_ysql_operation_lease);
DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_bool(local_catalog_serve_copy_sessions);
DECLARE_bool(ysql_yb_enable_invalidation_messages);
DECLARE_double(TEST_transaction_ignore_applying_probability);
DECLARE_int32(TEST_fetch_next_delay_ms);
DECLARE_int32(TEST_local_catalog_copy_begin_delay_ms);
DECLARE_int32(TEST_local_catalog_push_answer_delay_ms);
DECLARE_int32(TEST_local_catalog_push_delay_before_send_ms);
DECLARE_int32(TEST_local_catalog_push_delay_before_term_check_ms);
DECLARE_int32(TEST_local_catalog_push_empty_at_read);
DECLARE_int32(TEST_local_catalog_push_log_gone_at_read);
DECLARE_int32(TEST_local_catalog_push_reseed_answer_delay_ms);
DECLARE_int32(TEST_rbs_sleep_after_taking_metadata_ms);
DECLARE_int32(local_catalog_push_interval_ms);
DECLARE_int32(local_catalog_push_max_inflight_rpcs);
DECLARE_int32(log_min_seconds_to_retain);
DECLARE_int32(log_min_segments_to_retain);
DECLARE_int32(master_ts_rpc_timeout_ms);
DECLARE_int32(rbs_init_max_number_of_retries);
DECLARE_int32(retryable_request_timeout_secs);
DECLARE_string(TEST_fetch_next_delay_column);
DECLARE_string(TEST_local_catalog_delay_copy_begin_uuid);
DECLARE_string(TEST_local_catalog_refuse_copy_sessions_uuid);
DECLARE_uint64(consensus_max_batch_size_bytes);
DECLARE_uint32(local_catalog_begin_session_timeout_ms);
DECLARE_uint32(local_catalog_bootstrap_old_master_backoff_ms);
DECLARE_uint32(local_catalog_bootstrap_retry_max_backoff_ms);
DECLARE_uint32(local_catalog_open_txn_wait_ms);
DECLARE_uint64(local_catalog_copy_preflush_min_interval_ms);
DECLARE_uint64(local_catalog_noncopy_checkpoint_wait_ms);
DECLARE_uint64(local_catalog_push_batch_max_bytes);
DECLARE_uint64(log_segment_size_bytes);
DECLARE_uint64(remote_bootstrap_idle_timeout_ms);
DECLARE_uint64(rpc_max_message_size);
DECLARE_uint64(transaction_resend_applying_interval_usec);

METRIC_DECLARE_counter(local_catalog_bootstrap_attempts);
METRIC_DECLARE_counter(local_catalog_bootstraps);
METRIC_DECLARE_counter(local_catalog_bootstrap_retries_native_txns);
METRIC_DECLARE_counter(local_catalog_copy_init_failures);
METRIC_DECLARE_counter(local_catalog_copy_sessions_refused);
METRIC_DECLARE_counter(local_catalog_copy_sessions_refused_for_restore);
METRIC_DECLARE_counter(local_catalog_copy_sessions_refused_for_snapshot);
METRIC_DECLARE_counter(local_catalog_frontier_above_settle);
METRIC_DECLARE_counter(local_catalog_open_txn_reasks);
METRIC_DECLARE_counter(local_catalog_open_txn_rebootstraps);
METRIC_DECLARE_counter(local_catalog_open_txn_wait_expired);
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
METRIC_DECLARE_gauge_int32(num_remote_bootstrap_sessions_serving_data);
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
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_push_batch_max_bytes) = 1;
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

// A copy is reseeded when the log no longer holds the entries after its position by the time the
// batch reads them.
TEST_F(PgLocalCatalogPushTest, LogGoneAtFirstReadIsReseeded) {
  const auto position = ASSERT_RESULT(SeedCopies());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_log_gone_at_read) = 1;
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds);

  const auto result = ASSERT_RESULT(RunCycleUntil([](const auto&) { return true; }));
  const auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  ASSERT_FALSE(pushes.empty());
  ASSERT_TRUE(pushes.front().reseed_required());
  ASSERT_EQ(OpId::FromPB(pushes.front().from_op_id()), position);
  ASSERT_EQ(pushes.front().records_size(), 0);
  ASSERT_GT(PushCounter(METRIC_local_catalog_push_reseeds), reseeds);
  ASSERT_TRUE(result.caught_up_ts_uuids.empty());
}

// When the log no longer holds the entries after what a batch has read so far, the copy is sent
// what was read, without the cycle's safe time, and the next batch starts from there.
TEST_F(PgLocalCatalogPushTest, LogGoneMidBatchSendsWhatWasRead) {
  const auto from = ASSERT_RESULT(SeedCopies());
  auto conn = ASSERT_RESULT(Connect());
  for (int i = 0; i != 3; ++i) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE local_catalog_t$0 (k INT PRIMARY KEY)", i));
  }
  // Each read of the log returns one entry.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_max_batch_size_bytes) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_log_gone_at_read) = 2;
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds);

  const auto result = ASSERT_RESULT(RunCycleUntilCaughtUp());
  const auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  ASSERT_NO_FATALS(CheckBatchChain(pushes, from, result));
  for (const auto& push : pushes) {
    ASSERT_EQ(push.to_op_id().index(), push.from_op_id().index() + 1) << push.ShortDebugString();
  }
  const auto records = RecordsOf(pushes);
  for (int i = 0; i != 3; ++i) {
    ASSERT_TRUE(FindCommit(records, Format("local_catalog_t$0", i)));
  }
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_reseeds), reseeds);
}

// When a read of the log returns nothing after a batch has read some entries, the copy is sent
// what was read, and the next batch starts from there.
TEST_F(PgLocalCatalogPushTest, EmptyReadMidBatchSendsWhatWasRead) {
  const auto from = ASSERT_RESULT(SeedCopies());
  auto conn = ASSERT_RESULT(Connect());
  for (int i = 0; i != 3; ++i) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE local_catalog_t$0 (k INT PRIMARY KEY)", i));
  }
  // Each read of the log returns one entry.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_max_batch_size_bytes) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_push_empty_at_read) = 2;
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds);
  const auto cycle_failures = PushCounter(METRIC_local_catalog_push_cycle_failures);

  const auto result = ASSERT_RESULT(RunCycleUntilCaughtUp());
  const auto pushes = LocalCatalogService().TEST_TakeRecordedPushes();
  ASSERT_NO_FATALS(CheckBatchChain(pushes, from, result));
  for (const auto& push : pushes) {
    ASSERT_EQ(push.to_op_id().index(), push.from_op_id().index() + 1) << push.ShortDebugString();
  }
  const auto records = RecordsOf(pushes);
  for (int i = 0; i != 3; ++i) {
    ASSERT_TRUE(FindCommit(records, Format("local_catalog_t$0", i)));
  }
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_reseeds), reseeds);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_cycle_failures), cycle_failures);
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
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_push_batch_max_bytes) = 16_MB;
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

// A copy behind a point-in-time restore of the catalog is pushed the entries before the restore and
// then reseeded, since the restored rows are not in the log.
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
  const auto reseed_from = OpId::FromPB(reseed->from_op_id());
  for (const auto& push : pushes) {
    if (!push.reseed_required()) {
      ASSERT_LE(push.to_op_id().index(), reseed_from.index) << push.ShortDebugString();
    }
  }
  ASSERT_TRUE(std::ranges::any_of(pushes, [&reseed_from](const auto& push) {
    return !push.reseed_required() && OpId::FromPB(push.to_op_id()) == reseed_from;
  }));

  auto consensus = ASSERT_RESULT(LeaderMaster().sys_catalog().tablet_peer()->GetRaftConsensus());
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
  const auto state = Pusher().TEST_GetTargetState(TsUuid(0));
  ASSERT_TRUE(state && state->safe_time.is_valid());
  ASSERT_LT(state->safe_time, restore_time);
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

master::MiniMaster* FindMaster(MiniCluster& cluster, const std::string& uuid) {
  for (size_t i = 0; i != cluster.num_masters(); ++i) {
    if (cluster.mini_master(i)->permanent_uuid() == uuid) {
      return cluster.mini_master(i);
    }
  }
  return nullptr;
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

// Opens a remote bootstrap session of the system catalog tablet on the master and returns its id.
// With leader set, the request carries the leader's registration, as a master remote bootstrap
// from a follower source does.
Result<std::string> BeginSession(
    MiniCluster& cluster, master::MiniMaster& master, bool for_copy,
    MonoDelta timeout = MonoDelta::FromSeconds(30) * kTimeMultiplier,
    master::MiniMaster* leader = nullptr,
    const std::string& requestor_uuid = "local_catalog_test_requestor") {
  tserver::RemoteBootstrapServiceProxy proxy(&cluster.proxy_cache(), master.bound_rpc_addr());
  tserver::BeginRemoteBootstrapSessionRequestPB req;
  req.set_requestor_uuid(requestor_uuid);
  req.set_tablet_id(master::kSysCatalogTabletId);
  req.set_for_local_catalog_copy(for_copy);
  if (leader) {
    RETURN_NOT_OK(leader->master()->GetMasterRegistration(req.mutable_tablet_leader_conn_info()));
  }
  tserver::BeginRemoteBootstrapSessionResponsePB resp;
  rpc::RpcController controller;
  controller.set_timeout(timeout);
  RETURN_NOT_OK(tserver::UnwindRemoteError(
      proxy.BeginRemoteBootstrapSession(req, &resp, &controller), controller));
  return resp.session_id();
}

Status EndSession(
    MiniCluster& cluster, master::MiniMaster& master, const std::string& session_id) {
  tserver::RemoteBootstrapServiceProxy proxy(&cluster.proxy_cache(), master.bound_rpc_addr());
  tserver::EndRemoteBootstrapSessionRequestPB req;
  req.set_session_id(session_id);
  req.set_is_success(false);
  tserver::EndRemoteBootstrapSessionResponsePB resp;
  rpc::RpcController controller;
  controller.set_timeout(30s * kTimeMultiplier);
  return tserver::UnwindRemoteError(
      proxy.EndRemoteBootstrapSession(req, &resp, &controller), controller);
}

// Tservers that keep a copy of the catalog. Tablet server kCopyTsIndex runs no postgres, so tests
// restart it to bootstrap its copy again.
class PgLocalCatalogCopyTest : public PgLocalCatalogPushTest {
 protected:
  static constexpr size_t kCopyTsIndex = kPgTsIndex == 0 ? 1 : 0;
  using CopyState = tserver::LocalCatalogCopyState;

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_bootstrap_retry_max_backoff_ms) = 1000;
    // Every copy session flushes, so a DDL held open is in the downloaded intents.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_copy_preflush_min_interval_ms) = 0;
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

  static int64_t MasterCounter(const CounterPrototype& prototype, master::MiniMaster& master) {
    auto counter = master.master()->metric_entity()->FindOrNull<Counter>(prototype);
    return counter ? counter->value() : 0;
  }

  int64_t TotalMasterCounter(const CounterPrototype& prototype) {
    int64_t result = 0;
    for (size_t i = 0; i != cluster_->num_masters(); ++i) {
      result += MasterCounter(prototype, *cluster_->mini_master(i));
    }
    return result;
  }

  static int32_t SessionsServingData(master::MiniMaster& master) {
    auto gauge = master.master()->metric_entity()->FindOrNull<AtomicGauge<int32_t>>(
        METRIC_num_remote_bootstrap_sessions_serving_data);
    return gauge ? gauge->value() : 0;
  }

  // Remote bootstrap session checkpoints of the master's system catalog tablet.
  static Result<size_t> NumCheckpointDirs(master::MiniMaster& master) {
    const auto dir = JoinPathSegments(
        master.sys_catalog().tablet_peer()->tablet_metadata()->rocksdb_dir(), "checkpoints");
    auto* env = Env::Default();
    if (!env->FileExists(dir)) {
      return 0;
    }
    return VERIFY_RESULT(env->GetChildren(dir, ExcludeDots::kTrue)).size();
  }

  static size_t AnchorCount(master::MiniMaster& master) {
    return master.sys_catalog().tablet_peer()->log_anchor_registry()->GetAnchorCountForTests();
  }

  // Waits until no master holds a remote bootstrap session or its checkpoint.
  Status WaitForNoSessions() {
    return WaitFor(
        [this]() -> Result<bool> {
          for (size_t i = 0; i != cluster_->num_masters(); ++i) {
            auto& master = *cluster_->mini_master(i);
            if (VERIFY_RESULT(NumCheckpointDirs(master)) != 0 || SessionsServingData(master) != 0) {
              return false;
            }
          }
          return true;
        },
        30s * kTimeMultiplier, "No remote bootstrap sessions");
  }

  // Restarts the tserver, which wipes its copy and bootstraps it again.
  Status RestartCopyTs() {
    RETURN_NOT_OK(CopyTs().Restart());
    return CopyTs().WaitStarted();
  }

  // Shuts the tserver down and returns how long the shutdown took.
  MonoDelta TimedShutdown() {
    const auto start = MonoTime::Now();
    CopyTs().Shutdown();
    return MonoTime::Now() - start;
  }

  // The flushed frontier in the manifest of a DB of the copy that is not open.
  Result<docdb::ConsensusFrontier> ReadCopyManifestFrontier(
      const std::string& db_dir, docdb::StorageDbType db_type) {
    auto& server = *CopyTs().server();
    auto tablet_options = server.tablet_manager()->tablet_options();
    tablet_options.rocksdb_env = server.GetRocksDBEnv();
    rocksdb::Options options;
    docdb::InitRocksDBOptions(
        &options, "test copy manifest: ", tserver::kLocalCatalogTabletId,
        /* statistics= */ nullptr, tablet_options, db_type);
    rocksdb::DB* db_raw = nullptr;
    auto status = rocksdb::DB::OpenForReadOnly(options, db_dir, &db_raw);
    std::unique_ptr<rocksdb::DB> db(db_raw);
    RETURN_NOT_OK(status);
    auto frontier = db->GetFlushedFrontier();
    SCHECK(frontier, NotFound, Format("No flushed frontier in $0", db_dir));
    return down_cast<const docdb::ConsensusFrontier&>(*frontier);
  }

  // The superblock on disk of the copy, for a copy that is not open.
  Result<tablet::RaftGroupReplicaSuperBlockPB> CopySuperBlock() {
    auto meta = VERIFY_RESULT(
        tablet::RaftGroupMetadata::Load(&Copy().fs_manager(), tserver::kLocalCatalogTabletId));
    tablet::RaftGroupReplicaSuperBlockPB superblock;
    meta->ToSuperBlock(&superblock);
    return superblock;
  }
};

class PgLocalCatalogCopyFailoverTest : public PgLocalCatalogCopyTest {
 protected:
  size_t NumMasters() override { return 3; }
};

// The copy is a tablet of its own FsManager: the tserver neither lists it nor reports it.
TEST_F(PgLocalCatalogCopyTest, CopyIsInvisible) {
  auto& ts = CopyTs();
  for (const auto& peer : ts.server()->tablet_manager()->GetTabletPeers()) {
    ASSERT_NE(peer->tablet_id(), tserver::kLocalCatalogTabletId);
  }
  ASSERT_NOK(ts.server()->tablet_manager()->GetTablet(tserver::kLocalCatalogTabletId));

  auto proxy = cluster_->GetTServerProxy<tserver::TabletServerServiceProxy>(kCopyTsIndex);
  tserver::ListTabletsRequestPB req;
  tserver::ListTabletsResponsePB resp;
  rpc::RpcController controller;
  controller.set_timeout(10s * kTimeMultiplier);
  ASSERT_OK(proxy.ListTablets(req, &resp, &controller));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
  for (const auto& entry : resp.status_and_schema()) {
    ASSERT_NE(entry.tablet_status().tablet_id(), tserver::kLocalCatalogTabletId);
  }

  // Heartbeats carry full and incremental tablet reports; give the master a few of them.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_NOK(LeaderMaster().catalog_manager().GetTabletInfo(tserver::kLocalCatalogTabletId));
  ASSERT_NE(Copy().permanent_uuid(), ts.server()->permanent_uuid());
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

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_fixup) = true;
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this] { return CopyCounter(METRIC_local_catalog_bootstraps) == 1; },
      60s * kTimeMultiplier, "Copy fixed up"));
  ASSERT_EQ(Copy().state(), CopyState::kBootstrapping);

  const auto superblock = ASSERT_RESULT(CopySuperBlock());
  SCOPED_TRACE(superblock.ShortDebugString());
  ASSERT_EQ(superblock.raft_group_id(), tserver::kLocalCatalogTabletId);
  ASSERT_EQ(superblock.kv_store().kv_store_id(), tserver::kLocalCatalogTabletId);
  ASSERT_EQ(superblock.primary_table_id(), master::kSysCatalogTableId);
  ASSERT_EQ(superblock.kv_store().snapshot_schedules_size(), 0);
  ASSERT_GT(superblock.kv_store().tables_size(), 0);
  const auto downloads = Copy().TEST_downloads();
  ASSERT_EQ(downloads.size(), 1);
  const auto& begin = downloads.front().begin_response;
  const auto marker_op_id = std::max(
      OpId::FromPB(begin.checkpoint_intents_op_id()),
      OpId::FromPB(begin.checkpoint_regular_op_id()));
  ASSERT_EQ(OpId::FromPB(superblock.last_flushed_change_metadata_op_id()), marker_op_id);

  auto* env = Env::Default();
  ASSERT_FALSE(env->FileExists(
      tablet::TabletSnapshots::SnapshotsDirName(superblock.kv_store().rocksdb_dir())));

  std::unique_ptr<consensus::ConsensusMetadata> cmeta;
  ASSERT_OK(consensus::ConsensusMetadata::Load(
      &Copy().fs_manager(), tserver::kLocalCatalogTabletId, Copy().permanent_uuid(), &cmeta));
  const auto& config = cmeta->committed_config();
  ASSERT_EQ(config.peers_size(), 1);
  ASSERT_EQ(config.peers(0).permanent_uuid(), Copy().permanent_uuid());
  ASSERT_FALSE(cmeta->has_pending_config());
  ASSERT_FALSE(cmeta->has_voted_for());
  ASSERT_GE(cmeta->current_term(), marker_op_id.term);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_fixup) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  auto peer = Copy().TEST_tablet_peer();
  ASSERT_TRUE(peer);
  ASSERT_EQ(peer->tablet_id(), tserver::kLocalCatalogTabletId);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
}

TEST_F(PgLocalCatalogCopyTest, BootstrapFromMasterWithSnapshotSchedule) {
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
  // Wait for a second snapshot; see BootstrapResetsMasterState for the reason.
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
  ASSERT_EQ(superblock.kv_store().snapshot_schedules_size(), 0) << superblock.ShortDebugString();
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

// After re-bootstrap the copy's regular RocksDB contains exactly the key-value pairs that were in
// the master's regular RocksDB at the time the checkpoint was taken.
TEST_F(PgLocalCatalogCopyTest, BootstrappedCopyMatchesMasterCatalog) {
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

  // Flush the master's tablet so the checkpoint captures all DDLs above.
  auto& master = LeaderMaster();
  auto master_tablet = ASSERT_RESULT(master.sys_catalog().tablet_peer()->shared_tablet());
  ASSERT_OK(master_tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));

  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));

  auto copy_peer = Copy().TEST_tablet_peer();
  ASSERT_TRUE(copy_peer);
  auto copy_tablet = ASSERT_RESULT(copy_peer->shared_tablet());

  const auto master_kvs = ASSERT_RESULT(RegularDbKvs(*master_tablet));
  const auto copy_kvs = ASSERT_RESULT(RegularDbKvs(*copy_tablet));

  ASSERT_FALSE(copy_kvs.empty());
  ASSERT_EQ(copy_kvs, master_kvs);
}

TEST_F(PgLocalCatalogCopyTest, BootstrapEndsSourceSession) {
  ASSERT_OK(WaitForNoSessions());
  auto& master = LeaderMaster();
  const auto anchors = AnchorCount(master);
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  const auto sources = Copy().TEST_session_sources();
  ASSERT_EQ(sources, std::vector<std::string>{master.permanent_uuid()});
  ASSERT_OK(WaitForNoSessions());
  ASSERT_OK(WaitFor(
      [&master, anchors] { return AnchorCount(master) == anchors; }, 30s * kTimeMultiplier,
      "Log anchors released"));
}

// With one master, the leader serves the copy.
TEST_F(PgLocalCatalogCopyTest, BootstrapUsesLeaderWithoutFollowers) {
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(Copy().TEST_session_sources(), std::vector<std::string>{
      LeaderMaster().permanent_uuid()});
}

TEST_F(PgLocalCatalogCopyFailoverTest, BootstrapPrefersFollower) {
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    const auto sources = Copy(i).TEST_session_sources();
    ASSERT_EQ(sources.size(), 1);
    ASSERT_NE(sources.front(), LeaderMaster().permanent_uuid());
  }
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  const auto sources = Copy().TEST_session_sources();
  ASSERT_EQ(sources.size(), 1);
  ASSERT_NE(sources.front(), LeaderMaster().permanent_uuid());
}

// A copy answers BOOTSTRAPPING until it opens, and the pusher does not reseed it for that. An open
// copy answers that it keeps no copy, since it applies no pushes yet.
TEST_F(PgLocalCatalogCopyTest, BootstrappingAnswersDoNotReseed) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_fixup) = true;
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(CopyTs().server()->StartYSQLLeaseRefresher());
  ASSERT_OK(WaitFor(
      [this] { return CopyCounter(METRIC_local_catalog_bootstraps) == 1; },
      60s * kTimeMultiplier, "Copy fixed up"));
  const auto reseeds = PushCounter(METRIC_local_catalog_push_reseeds);
  ASSERT_RESULT(RunCycleUntil([this](const PushCycleResult&) {
    return PushGauge(METRIC_local_catalog_push_targets_bootstrapping) == 1;
  }));
  for (int i = 0; i != 3; ++i) {
    ASSERT_RESULT(Pusher().TEST_RunCycle());
    ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_bootstrapping), 1);
    ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_without_copy), 1);
  }
  ASSERT_EQ(Copy().state(), CopyState::kBootstrapping);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_fixup) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_RESULT(RunCycleUntil([this](const PushCycleResult&) {
    return PushGauge(METRIC_local_catalog_push_targets_bootstrapping) == 0;
  }));
  ASSERT_EQ(PushGauge(METRIC_local_catalog_push_targets_without_copy), 2);
  ASSERT_EQ(PushCounter(METRIC_local_catalog_push_reseeds), reseeds);
}

// A DDL open at the checkpoint holds the copy in kOpening, re-asking the source, until it ends.
TEST_F(PgLocalCatalogCopyTest, BootstrapRetriesWhileDdlOpen) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_open_ddl (k INT PRIMARY KEY)"));
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this] { return CopyCounter(METRIC_local_catalog_open_txn_reasks) >= 3; },
      60s * kTimeMultiplier, "Copy re-asks"));
  ASSERT_EQ(Copy().state(), CopyState::kOpening);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);

  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstrap_attempts), 1);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_open_txn_rebootstraps), 0);
  ASSERT_EQ(Copy().TEST_session_sources().size(), 1);
}

TEST_F(PgLocalCatalogCopyFailoverTest, ReaskSourceRestartRebootstraps) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_open_ddl (k INT PRIMARY KEY)"));
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this] { return CopyCounter(METRIC_local_catalog_open_txn_reasks) >= 1; },
      60s * kTimeMultiplier, "Copy re-asks"));
  const auto sources = Copy().TEST_session_sources();
  ASSERT_EQ(sources.size(), 1);
  master::MiniMaster* source = nullptr;
  for (size_t i = 0; i != cluster_->num_masters(); ++i) {
    if (cluster_->mini_master(i)->permanent_uuid() == sources.front()) {
      source = cluster_->mini_master(i);
    }
  }
  ASSERT_TRUE(source);
  ASSERT_OK(source->Restart());
  ASSERT_OK(WaitFor(
      [this] { return CopyCounter(METRIC_local_catalog_bootstraps) >= 2; }, 60s * kTimeMultiplier,
      "Copy re-bootstraps"));
  ASSERT_GE(Copy().TEST_session_sources().size(), 2);

  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
}

TEST_F(PgLocalCatalogCopyTest, ReaskBoundExpiresRebootstraps) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_open_txn_wait_ms) = 2000 * kTimeMultiplier;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_open_ddl (k INT PRIMARY KEY)"));
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this] {
        EXPECT_NE(Copy().state(), CopyState::kOpen);
        return CopyCounter(METRIC_local_catalog_open_txn_wait_expired) >= 2;
      },
      60s * kTimeMultiplier, "Re-ask bound expired twice"));
  ASSERT_GE(CopyCounter(METRIC_local_catalog_bootstraps), 2);
  ASSERT_GE(CopyCounter(METRIC_local_catalog_open_txn_rebootstraps), 2);
  ASSERT_NE(Copy().state(), CopyState::kOpen);

  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
}

TEST_F(PgLocalCatalogCopyTest, CheckpointFrontiersMatchManifests) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_durable_wal_write) = false;
  bool regular_below_settle = false;
  std::atomic<bool> stop{false};
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, &stop] {
    auto conn = ASSERT_RESULT(Connect());
    for (int i = 0; !stop.load(); ++i) {
      ASSERT_OK(conn.ExecuteFormat("CREATE TABLE local_catalog_loop_$0 (k INT PRIMARY KEY)", i));
      ASSERT_OK(conn.ExecuteFormat("DROP TABLE local_catalog_loop_$0", i));
    }
  });
  // In the first run a DDL is applied after the checkpoint is taken and before the source reads
  // the settle op id.
  std::atomic<bool> hold_after_checkpoint{true};
  CountDownLatch checkpoint_taken(1);
  CountDownLatch ddl_done(1);
  auto* sync_point = yb::SyncPoint::GetInstance();
  sync_point->SetCallBack(
      "TabletSnapshots::CreateCheckpoint:CopyReleased",
      [&hold_after_checkpoint, &checkpoint_taken, &ddl_done](void*) {
        if (hold_after_checkpoint.exchange(false)) {
          checkpoint_taken.CountDown();
          ddl_done.WaitFor(60s * kTimeMultiplier);
        }
      });
  sync_point->EnableProcessing();
  auto reset_sync_point = ScopeExit([sync_point, &ddl_done] {
    ddl_done.CountDown();
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });
  auto ddl_conn = ASSERT_RESULT(Connect());
  for (int run = 0; run != 3; ++run) {
    SCOPED_TRACE(Format("run $0", run));
    ASSERT_OK(RestartCopyTs());
    if (run == 0) {
      ASSERT_TRUE(checkpoint_taken.WaitFor(60s * kTimeMultiplier));
      ASSERT_OK(
          ddl_conn.Execute("CREATE TABLE local_catalog_after_checkpoint (k INT PRIMARY KEY)"));
      ddl_done.CountDown();
    }
    ASSERT_OK(WaitForCopyState(CopyState::kOpen));
    const auto downloads = Copy().TEST_downloads();
    ASSERT_FALSE(downloads.empty());
    for (const auto& download : downloads) {
      const auto& begin = download.begin_response;
      SCOPED_TRACE(begin.ShortDebugString());
      ASSERT_EQ(download.manifest_intents_op_id, OpId::FromPB(begin.checkpoint_intents_op_id()));
      ASSERT_EQ(download.manifest_regular_op_id, OpId::FromPB(begin.checkpoint_regular_op_id()));
      ASSERT_LE(OpId::FromPB(begin.checkpoint_intents_op_id()), OpId::FromPB(begin.settle_op_id()));
      ASSERT_LE(OpId::FromPB(begin.checkpoint_regular_op_id()), OpId::FromPB(begin.settle_op_id()));
      regular_below_settle = regular_below_settle ||
          OpId::FromPB(begin.checkpoint_regular_op_id()) < OpId::FromPB(begin.settle_op_id());
    }
  }
  stop = true;
  thread_holder.JoinAll();
  ASSERT_TRUE(regular_below_settle);
}

TEST_F(PgLocalCatalogCopyTest, IdleCatalogMarkerWithoutWalEntry) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_fixup) = true;
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this] { return CopyCounter(METRIC_local_catalog_bootstraps) == 1; },
      60s * kTimeMultiplier, "Copy fixed up"));
  const auto superblock = ASSERT_RESULT(CopySuperBlock());
  auto* env = Env::Default();
  const auto wal_files = ASSERT_RESULT(env->GetChildren(superblock.wal_dir(), ExcludeDots::kTrue));
  ASSERT_EQ(wal_files, std::vector<std::string>{"quiescent_marker"});

  const auto& rocksdb_dir = superblock.kv_store().rocksdb_dir();
  const auto intents = ASSERT_RESULT(ReadCopyManifestFrontier(
      docdb::GetStorageDir(rocksdb_dir, docdb::kIntentsDirName), docdb::StorageDbType::kIntents));
  const auto regular = ASSERT_RESULT(
      ReadCopyManifestFrontier(rocksdb_dir, docdb::StorageDbType::kRegular));
  const auto marker = ASSERT_RESULT(
      log::Log::ReadQuiescentMarkerFile(Copy().fs_manager().encrypted_env(), superblock.wal_dir()));
  SCOPED_TRACE(Format(
      "marker: $0, intents: $1, regular: $2", marker.ShortDebugString(), intents, regular));
  ASSERT_EQ(OpId::FromPB(marker.op_id()), std::max(intents.op_id(), regular.op_id()));
  ASSERT_EQ(
      HybridTime(marker.hybrid_time()), std::max(intents.hybrid_time(), regular.hybrid_time()));
  const auto sources = Copy().TEST_session_sources();
  ASSERT_EQ(sources.size(), 1);
  auto* source = FindMaster(*cluster_, sources.front());
  ASSERT_TRUE(source);
  auto source_consensus = ASSERT_RESULT(source->sys_catalog().tablet_peer()->GetRaftConsensus());
  ASSERT_LE(OpId::FromPB(marker.op_id()), source_consensus->GetLastAppliedOpId());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_fixup) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
}

TEST_F(PgLocalCatalogCopyTest, ServeCopySessionsOffRefuses) {
  ASSERT_OK(WaitForNoSessions());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_serve_copy_sessions) = false;
  const auto refused = TotalMasterCounter(METRIC_local_catalog_copy_sessions_refused);
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this, refused]() -> Result<bool> {
        EXPECT_EQ(VERIFY_RESULT(NumCheckpointDirs(LeaderMaster())), 0);
        return TotalMasterCounter(METRIC_local_catalog_copy_sessions_refused) >= refused + 2;
      },
      60s * kTimeMultiplier, "Copy sessions refused"));
  ASSERT_EQ(Copy().state(), CopyState::kBootstrapping);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstrap_attempts), 0);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_serve_copy_sessions) = true;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
}

// A refused copy session leaves no session, checkpoint or log anchor on the source: when refused
// before its checkpoint, at its try-lock, and after its checkpoint was taken.
TEST_F(PgLocalCatalogCopyTest, CopyRefusalLeavesNoSession) {
  ASSERT_OK(WaitForNoSessions());
  auto& master = LeaderMaster();
  const auto anchors = AnchorCount(master);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_serve_copy_sessions) = false;
  const auto refused = MasterCounter(METRIC_local_catalog_copy_sessions_refused, master);
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [&master, refused] {
        return MasterCounter(METRIC_local_catalog_copy_sessions_refused, master) >= refused + 3;
      },
      60s * kTimeMultiplier, "Copy sessions refused"));
  ASSERT_EQ(ASSERT_RESULT(NumCheckpointDirs(master)), 0);
  ASSERT_EQ(SessionsServingData(master), 0);
  ASSERT_EQ(AnchorCount(master), anchors);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_serve_copy_sessions) = true;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_OK(WaitForNoSessions());

  MatchingLogSink pause_log("Pausing due to flag TEST_pause_create_checkpoint");
  std::future<Result<std::string>> holder;
  std::future<Result<std::string>> copy_session;
  auto tablet = master.sys_catalog().tablet_peer()->shared_tablet_maybe_null();
  ASSERT_TRUE(tablet);
  bool restore_marked = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = true;
  auto reset_flags = ScopeExit([&tablet, &restore_marked] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
    if (restore_marked) {
      tablet->snapshots().RestoreSysCatalogPendingFinished();
    }
  });

  // A session that is not for a copy holds the checkpoint lock, so the copy fails its try-lock.
  holder = std::async(std::launch::async, [this, &master] {
    return BeginSession(
        *cluster_, master, /* for_copy = */ false, 60s * kTimeMultiplier, nullptr,
        "local_catalog_test_holder");
  });
  ASSERT_OK(WaitFor(
      [&pause_log] { return pause_log.size() >= 1; }, 30s * kTimeMultiplier,
      "Checkpoint lock held"));
  const auto holder_dirs = ASSERT_RESULT(NumCheckpointDirs(master));
  const auto holder_sessions = SessionsServingData(master);
  const auto refused_at_lock = MasterCounter(METRIC_local_catalog_copy_sessions_refused, master);
  auto refused_session = BeginSession(*cluster_, master, /* for_copy = */ true);
  ASSERT_NOK(refused_session);
  ASSERT_STR_CONTAINS(refused_session.status().ToString(), "LOCAL_CATALOG_COPY_RETRY");
  ASSERT_STR_CONTAINS(refused_session.status().ToString(), "Unable to acquire checkpoint lock");
  ASSERT_GT(MasterCounter(METRIC_local_catalog_copy_sessions_refused, master), refused_at_lock);
  ASSERT_EQ(ASSERT_RESULT(NumCheckpointDirs(master)), holder_dirs);
  ASSERT_EQ(SessionsServingData(master), holder_sessions);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  const auto holder_id = ASSERT_RESULT(holder.get());
  ASSERT_OK(EndSession(*cluster_, master, holder_id));
  ASSERT_OK(WaitForNoSessions());

  // A restore that becomes pending while the copy checkpoint is taken refuses the session after
  // the checkpoint exists.
  const auto pauses = pause_log.size();
  const auto refused_for_restore =
      MasterCounter(METRIC_local_catalog_copy_sessions_refused_for_restore, master);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = true;
  copy_session = std::async(std::launch::async, [this, &master] {
    return BeginSession(*cluster_, master, /* for_copy = */ true, 60s * kTimeMultiplier);
  });
  ASSERT_OK(WaitFor(
      [&pause_log, pauses] { return pause_log.size() > pauses; }, 30s * kTimeMultiplier,
      "Copy checkpoint held"));
  tablet->snapshots().RestoreSysCatalogPendingStarted();
  restore_marked = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  const auto after_checkpoint = copy_session.get();
  ASSERT_NOK(after_checkpoint);
  ASSERT_STR_CONTAINS(after_checkpoint.status().ToString(), "LOCAL_CATALOG_COPY_RETRY");
  ASSERT_STR_CONTAINS(after_checkpoint.status().ToString(), "restore is pending");
  ASSERT_GT(
      MasterCounter(METRIC_local_catalog_copy_sessions_refused_for_restore, master),
      refused_for_restore);
  tablet->snapshots().RestoreSysCatalogPendingFinished();
  restore_marked = false;
  ASSERT_OK(WaitForNoSessions());
  ASSERT_EQ(AnchorCount(master), anchors);
}

TEST_F(PgLocalCatalogCopyTest, OldMasterNeverServesCopy) {
  constexpr auto kBackoff = 3s;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_bootstrap_old_master_backoff_ms) = 3000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_ignore_copy_session) = true;
  const auto start = CoarseMonoClock::Now();
  ASSERT_OK(RestartCopyTs());
  while (CoarseMonoClock::Now() - start < 10s * kTimeMultiplier) {
    ASSERT_NE(Copy().state(), CopyState::kOpen);
    SleepFor(100ms);
  }
  const auto elapsed = CoarseMonoClock::Now() - start;
  const auto sources = Copy().TEST_session_sources();
  ASSERT_GE(sources.size(), 2);
  // One session at start, then at most one per backoff.
  ASSERT_LE(sources.size(), static_cast<size_t>(1 + elapsed / kBackoff));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 0);
  ASSERT_OK(WaitForNoSessions());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_ignore_copy_session) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
}

TEST_F(PgLocalCatalogCopyFailoverTest, FrontierAboveSettleRefused) {
  // The flag applies to every master in the process.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_settle_op_below_frontier) = true;
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this] { return Copy().TEST_session_sources().size() >= 2; }, 60s * kTimeMultiplier,
      "Second copy session"));
  ASSERT_NE(Copy().state(), CopyState::kOpen);
  ASSERT_GE(CopyCounter(METRIC_local_catalog_frontier_above_settle), 1);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 0);
  const auto sources = Copy().TEST_session_sources();
  ASSERT_NE(sources[0], sources[1]);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_settle_op_below_frontier) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
}

TEST_F(PgLocalCatalogCopyTest, ShutdownDuringFetchAndReask) {
  const auto kMaxShutdown = MonoDelta(15s * kTimeMultiplier);

  // Shut down while the fetch is held.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_during_fetch) = true;
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this] { return CopyCounter(METRIC_local_catalog_bootstrap_attempts) == 1; },
      60s * kTimeMultiplier, "Copy session started"));
  ASSERT_LT(TimedShutdown(), kMaxShutdown);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_during_fetch) = false;
  ASSERT_OK(CopyTs().Start());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
  ASSERT_OK(WaitForNoSessions());

  // Shut down while a re-ask of a held DDL is held.
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_open_ddl (k INT PRIMARY KEY)"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_reask) = true;
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpening));
  ASSERT_LT(TimedShutdown(), kMaxShutdown);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_reask) = false;
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_OK(CopyTs().Start());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);

  // Stop the copy while its thread sleeps before source selection. The copy is stopped on its own
  // first, so its state can be read before the tserver destroys it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_source_selection) = true;
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kBootstrapping));
  SleepFor(1s);
  const auto start = MonoTime::Now();
  Copy().CompleteShutdown();
  ASSERT_EQ(Copy().state(), CopyState::kStopped);
  CopyTs().Shutdown();
  ASSERT_LT(MonoTime::Now() - start, kMaxShutdown);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_source_selection) = false;
  ASSERT_OK(CopyTs().Start());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
}

std::set<TableId> SuperBlockTableIds(const tablet::RaftGroupMetadata& meta) {
  tablet::RaftGroupReplicaSuperBlockPB superblock;
  meta.ToSuperBlock(&superblock);
  std::set<TableId> result;
  for (const auto& table : superblock.kv_store().tables()) {
    result.insert(table.table_id());
  }
  return result;
}

// A DDL aborted while a read on the source holds the participant's requests stays in the
// participant's map, so it is open at the checkpoint. The copy re-asks until the read ends instead
// of downloading again.
TEST_F(PgLocalCatalogCopyTest, ReaskResolvesAbortedDdl) {
  auto ddl_conn = ASSERT_RESULT(Connect());
  auto read_conn = ASSERT_RESULT(Connect());
  const std::string read_query = "SELECT count(*) FROM pg_class WHERE relname LIKE 'pg_%'";
  ASSERT_RESULT(read_conn.FetchRow<PGUint64>(read_query));
  ASSERT_OK(ddl_conn.Execute("BEGIN"));
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE local_catalog_aborted_ddl (k INT PRIMARY KEY)"));

  MatchingLogSink delay_log("Delaying read for");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fetch_next_delay_column) = "relname";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fetch_next_delay_ms) = 200;
  std::atomic<bool> read_done{false};
  TestThreadHolder thread_holder;
  auto reset_delay = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fetch_next_delay_ms) = 0;
  });
  thread_holder.AddThreadFunctor([&read_conn, &read_query, &read_done] {
    // The read only has to run; its result does not matter.
    WARN_NOT_OK(read_conn.FetchRow<PGUint64>(read_query), "Held read failed");
    read_done = true;
  });
  ASSERT_OK(WaitFor(
      [&delay_log] { return delay_log.size() >= 1; }, 30s * kTimeMultiplier, "Read is held"));
  ASSERT_OK(ddl_conn.Execute("ROLLBACK"));

  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this] { return CopyCounter(METRIC_local_catalog_open_txn_reasks) >= 3; },
      60s * kTimeMultiplier, "Copy re-asks"));
  ASSERT_FALSE(read_done.load());
  ASSERT_EQ(Copy().state(), CopyState::kOpening);
  const auto downloads = Copy().TEST_downloads();
  ASSERT_EQ(downloads.size(), 1);
  ASSERT_GT(downloads.front().begin_response.open_transaction_ids_size(), 0);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fetch_next_delay_ms) = 0;
  thread_holder.JoinAll();
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstrap_attempts), 1);
}

class PgLocalCatalogCopyLogGcTest : public PgLocalCatalogCopyTest {
 protected:
  void SetUp() override {
    // Applies to the system catalog tablet only when its master starts.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_retryable_request_timeout_secs) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_segment_size_bytes) = 128 * 1024;
    PgLocalCatalogCopyTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_min_seconds_to_retain) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_min_segments_to_retain) = 1;
  }

  // Runs one YSQL DDL, then writes the system catalog only outside transactions, through YCQL
  // keyspace creates and deletes, flushing it and collecting its log until the log no longer holds
  // the DDL. With past_intents_frontier, also until it no longer holds the intents DB's flushed
  // op id. Returns the DDL's op id.
  Result<OpId> CollectLogPastDdl(bool past_intents_frontier) {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.Execute("CREATE TABLE local_catalog_gc_ddl (k INT PRIMARY KEY)"));
    const auto ddl_op_id = VERIFY_RESULT(CommittedOpId());
    auto peer = LeaderMaster().sys_catalog().tablet_peer();
    auto tablet = VERIFY_RESULT(peer->shared_tablet());
    auto consensus = VERIFY_RESULT(peer->GetRaftConsensus());
    const auto collected = [&consensus](int64_t index) {
      auto op_id = consensus->LookupOpId(index);
      return !op_id.ok() && op_id.status().IsNotFound();
    };
    int keyspace_idx = 0;
    RETURN_NOT_OK(WaitFor(
        [&]() -> Result<bool> {
          const auto name = Format("local_catalog_ks$0", keyspace_idx++);
          RETURN_NOT_OK(client_->CreateNamespace(name, YQL_DATABASE_CQL));
          RETURN_NOT_OK(client_->DeleteNamespace(name, YQL_DATABASE_CQL));
          RETURN_NOT_OK(tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
          RETURN_NOT_OK(peer->RunLogGC(/* rollover = */ true));
          if (!collected(ddl_op_id.index)) {
            return false;
          }
          return !past_intents_frontier ||
                 collected(docdb::MaxPersistentOpIdForDb(tablet->intents_db(), false).index);
        },
        120s * kTimeMultiplier, "Log collected past the DDL"));
    return ddl_op_id;
  }
};

// Without transactional writes, the intents DB's flushed op id follows the regular DB's, so the
// log keeps holding it.
TEST_F(PgLocalCatalogCopyLogGcTest, IdleIntentsFrontierFollowsRegular) {
  const auto ddl_op_id = ASSERT_RESULT(CollectLogPastDdl(/* past_intents_frontier = */ false));
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstrap_attempts), 1);
  const auto downloads = Copy().TEST_downloads();
  ASSERT_EQ(downloads.size(), 1);
  const auto& begin = downloads.front().begin_response;
  SCOPED_TRACE(begin.ShortDebugString());
  const auto f_i = OpId::FromPB(begin.checkpoint_intents_op_id());
  const auto f_r = OpId::FromPB(begin.checkpoint_regular_op_id());
  ASSERT_GT(f_i.index, ddl_op_id.index);
  ASSERT_LE(f_i, f_r);
}

TEST_F(PgLocalCatalogCopyLogGcTest, SourceRefusesWhenLogLacksFrontier) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_advance_intents_flushed_op_id_to_match_regular) = false;
  ASSERT_RESULT(CollectLogPastDdl(/* past_intents_frontier = */ true));
  ASSERT_OK(WaitForNoSessions());
  MatchingLogSink refusal_log("Log does not hold the intents frontier");
  const auto refused = TotalMasterCounter(METRIC_local_catalog_copy_sessions_refused);
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this, refused] {
        return TotalMasterCounter(METRIC_local_catalog_copy_sessions_refused) >= refused + 2;
      },
      60s * kTimeMultiplier, "Copy sessions refused"));
  ASSERT_GE(refusal_log.size(), 2);
  ASSERT_EQ(Copy().state(), CopyState::kBootstrapping);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstrap_attempts), 0);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 0);
  ASSERT_OK(WaitForNoSessions());

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_after_gc (k INT PRIMARY KEY)"));
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
}

// A copy session re-reads the superblock after its checkpoint and retries when it changed, so the
// copy holds the tables of a database created during the checkpoint.
TEST_F(PgLocalCatalogCopyTest, SuperblockChangeDuringCheckpointRetries) {
  MatchingLogSink sleep_log("TEST: Sleeping after taking tablet metadata");
  MatchingLogSink changed_log("Metadata changed while creating checkpoint");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_rbs_sleep_after_taking_metadata_ms) =
      static_cast<int32_t>(15000 * kTimeMultiplier);
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [&sleep_log] { return sleep_log.size() >= 1; }, 60s * kTimeMultiplier,
      "Copy session sleeps"));
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE local_catalog_db1"));
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_GE(changed_log.size(), 1);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
  ASSERT_EQ(Copy().TEST_session_sources().size(), 1);
  ASSERT_EQ(
      SuperBlockTableIds(*Copy().TEST_tablet_peer()->tablet_metadata()),
      SuperBlockTableIds(*LeaderMaster().sys_catalog().tablet_peer()->tablet_metadata()));

  // Without retries, the session is refused for the copy to try again.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rbs_init_max_number_of_retries) = 0;
  MatchingLogSink failed_log("Local catalog copy bootstrap failed");
  const auto refused = TotalMasterCounter(METRIC_local_catalog_copy_sessions_refused);
  const auto sleeps = sleep_log.size();
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [&sleep_log, sleeps] { return sleep_log.size() > sleeps; }, 60s * kTimeMultiplier,
      "Copy session sleeps"));
  ASSERT_OK(conn.Execute("CREATE DATABASE local_catalog_db2"));
  ASSERT_OK(WaitFor(
      [this, refused] {
        return TotalMasterCounter(METRIC_local_catalog_copy_sessions_refused) > refused;
      },
      60s * kTimeMultiplier, "Copy session refused"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_rbs_sleep_after_taking_metadata_ms) = 0;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  const auto failures = failed_log.lines();
  ASSERT_FALSE(failures.empty());
  for (const auto& line : failures) {
    ASSERT_STR_CONTAINS(line, "LOCAL_CATALOG_COPY_RETRY");
  }
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
  ASSERT_EQ(
      SuperBlockTableIds(*Copy().TEST_tablet_peer()->tablet_metadata()),
      SuperBlockTableIds(*LeaderMaster().sys_catalog().tablet_peer()->tablet_metadata()));
}

// A Begin that times out is retried on the same master, which replaces the session of the same
// requestor rather than keeping both.
TEST_F(PgLocalCatalogCopyTest, BeginTimeoutDoesNotLeakSession) {
  ASSERT_OK(WaitForNoSessions());
  auto& master = LeaderMaster();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_begin_session_timeout_ms) = 3000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_rbs_sleep_after_taking_metadata_ms) = 5000;
  ASSERT_OK(RestartCopyTs());
  const auto uuid = Copy().permanent_uuid();
  ASSERT_OK(WaitFor(
      [this, &master] {
        EXPECT_LE(SessionsServingData(master), 1);
        return Copy().TEST_session_sources().size() >= 2;
      },
      60s * kTimeMultiplier, "Copy retries the session"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_rbs_sleep_after_taking_metadata_ms) = 0;
  ASSERT_OK(WaitFor(
      [this, &master] {
        EXPECT_LE(SessionsServingData(master), 1);
        return Copy().state() == CopyState::kOpen;
      },
      120s * kTimeMultiplier, "Copy open"));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
  ASSERT_EQ(Copy().permanent_uuid(), uuid);
  ASSERT_OK(WaitForNoSessions());
}

// The flag pauses every checkpoint in the process, so the master remote bootstrap is a session
// opened on the source directly.
TEST_F(PgLocalCatalogCopyTest, MasterRbsWaitsForCopyCheckpoint) {
  const MonoDelta kWait = 10s * kTimeMultiplier;
  const MonoDelta kRpcTimeout = kWait * 3;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_noncopy_checkpoint_wait_ms) =
      kWait.ToMilliseconds();
  auto& master = LeaderMaster();
  MatchingLogSink pause_log("Pausing due to flag TEST_pause_create_checkpoint");
  std::future<Result<std::string>> begin;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = true;
  auto reset_pause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  });
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [&pause_log] { return pause_log.size() >= 1; }, 60s * kTimeMultiplier,
      "Copy checkpoint held"));

  // Released within the wait.
  begin = std::async(std::launch::async, [this, &master, kRpcTimeout] {
    return BeginSession(*cluster_, master, /* for_copy = */ false, kRpcTimeout);
  });
  ASSERT_EQ(begin.wait_for(1s * kTimeMultiplier), std::future_status::timeout);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  const auto session_id = ASSERT_RESULT(begin.get());
  ASSERT_OK(EndSession(*cluster_, master, session_id));
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));

  // Held longer than the wait.
  const auto pauses = pause_log.size();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = true;
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [&pause_log, pauses] { return pause_log.size() > pauses; }, 60s * kTimeMultiplier,
      "Copy checkpoint held"));
  const auto start = MonoTime::Now();
  const auto result = BeginSession(*cluster_, master, /* for_copy = */ false, kRpcTimeout);
  const auto elapsed = MonoTime::Now() - start;
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.status().ToString(), "Unable to acquire checkpoint lock");
  ASSERT_GE(elapsed, kWait - 100ms);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
}

// A copy session registers no remote log anchor on the leader. A session that is not for a copy,
// opened on the follower directly, does.
TEST_F(PgLocalCatalogCopyFailoverTest, CopySessionSkipsAnchorAndRetryableFlush) {
  ASSERT_OK(WaitForNoSessions());
  auto& leader = LeaderMaster();
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t1 (k INT PRIMARY KEY)"));
  const auto anchors = AnchorCount(leader);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_during_fetch) = true;
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this] { return CopyCounter(METRIC_local_catalog_bootstrap_attempts) == 1; },
      60s * kTimeMultiplier, "Copy session started"));
  const auto source_uuid = Copy().TEST_session_sources().back();
  auto* source = FindMaster(*cluster_, source_uuid);
  ASSERT_TRUE(source);
  ASSERT_NE(source, &leader);
  ASSERT_EQ(AnchorCount(leader), anchors);

  ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_t2 (k INT PRIMARY KEY)"));
  const auto committed = ASSERT_RESULT(CommittedOpId());
  auto source_consensus = ASSERT_RESULT(source->sys_catalog().tablet_peer()->GetRaftConsensus());
  ASSERT_OK(WaitFor(
      [&source_consensus, committed] {
        return source_consensus->GetLastAppliedOpId() >= committed;
      },
      30s * kTimeMultiplier, "Follower applied the DDL"));
  // The sys catalog never flushes its retryable requests for a remote bootstrap session, so only
  // the anchor tells the two kinds of session apart.
  const auto session_id = ASSERT_RESULT(BeginSession(
      *cluster_, *source, /* for_copy = */ false, 30s * kTimeMultiplier, &leader));
  ASSERT_GT(AnchorCount(leader), anchors);
  ASSERT_OK(EndSession(*cluster_, *source, session_id));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_during_fetch) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_OK(WaitFor(
      [&leader, anchors] { return AnchorCount(leader) == anchors; }, 30s * kTimeMultiplier,
      "Log anchors released"));
}

// The committed op id that intent removal stamps its writes with is read under the lock the apply
// loop holds, so it is never above the last applied op.
TEST_F(PgLocalCatalogCopyFailoverTest, YB_DEBUG_ONLY_TEST(IntentRemovalStampNotAboveApplied)) {
  auto& leader = LeaderMaster();
  master::MiniMaster* follower = nullptr;
  for (size_t i = 0; i != cluster_->num_masters(); ++i) {
    if (cluster_->mini_master(i) != &leader) {
      follower = cluster_->mini_master(i);
      break;
    }
  }
  ASSERT_TRUE(follower);
  auto peer = follower->sys_catalog().tablet_peer();
  auto consensus = ASSERT_RESULT(peer->GetRaftConsensus());
  auto conn = ASSERT_RESULT(Connect());
  // The flag pauses the apply of write ops on every tablet in the process, the leader's included.
  // The DDL's write reaches the follower's log only if it is the first write the leader replicates
  // once the flag is set, so the test waits for the sys catalog to go quiet first.
  auto before = peer->log()->GetLatestEntryOpId();
  ASSERT_OK(WaitFor(
      [&peer, &before] {
        SleepFor(2s);
        const auto latest = peer->log()->GetLatestEntryOpId();
        const auto quiet = latest == before;
        before = latest;
        return quiet;
      },
      60s * kTimeMultiplier, "Sys catalog is quiet"));

  auto follower_tablet = ASSERT_RESULT(peer->shared_tablet());
  std::mutex held_mutex;
  std::optional<OpId> held_op_id;
  auto* sync_point = yb::SyncPoint::GetInstance();
  sync_point->SetCallBack(
      "WriteOperation::ApplyOperation:BeforePause",
      [&follower_tablet, &held_mutex, &held_op_id](void* arg) {
        auto* operation = static_cast<tablet::WriteOperation*>(arg);
        if (operation->tablet_nullable() != follower_tablet) {
          return;
        }
        std::lock_guard lock(held_mutex);
        if (!held_op_id) {
          held_op_id = operation->op_id();
        }
      });
  sync_point->EnableProcessing();
  auto reset_sync_point = ScopeExit([sync_point] {
    sync_point->DisableProcessing();
    sync_point->ClearAllCallBacks();
  });

  TestThreadHolder thread_holder;
  std::future<Result<tablet::RemoveIntentsData>> replicated;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tablet_pause_apply_write_ops) = true;
  auto reset_pause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tablet_pause_apply_write_ops) = false;
  });
  thread_holder.AddThreadFunctor([&conn] {
    ASSERT_OK(conn.Execute("CREATE TABLE local_catalog_held (k INT PRIMARY KEY)"));
  });
  ASSERT_OK(WaitFor(
      [&held_mutex, &held_op_id] {
        std::lock_guard lock(held_mutex);
        return held_op_id.has_value();
      },
      30s * kTimeMultiplier, "Follower holds the DDL's write"));
  const auto held_index = [&held_mutex, &held_op_id] {
    std::lock_guard lock(held_mutex);
    return held_op_id->index;
  }();

  replicated = std::async(std::launch::async, [peer]() -> Result<tablet::RemoveIntentsData> {
    tablet::RemoveIntentsData data;
    RETURN_NOT_OK(peer->GetLastReplicatedData(&data));
    return data;
  });
  ASSERT_EQ(replicated.wait_for(3s * kTimeMultiplier), std::future_status::timeout);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tablet_pause_apply_write_ops) = false;
  const auto data = ASSERT_RESULT(replicated.get());
  ASSERT_GE(data.op_id.index, held_index);
  thread_holder.JoinAll();

  auto tablet = ASSERT_RESULT(peer->shared_tablet());
  ASSERT_OK(tablet->Flush(
      tablet::FlushMode::kSync, tablet::FlushFlags::kIntents, rocksdb::FlushReason::kTestOnly));
  const auto flushed = docdb::MaxPersistentOpIdForDb(tablet->intents_db(), false);
  ASSERT_LE(flushed, consensus->GetLastAppliedOpId());
}

// The copy opens only once its participant has recorded the load as finished, though its loader
// completed before that.
TEST_F(PgLocalCatalogCopyTest, OpenWaitsForLoadFinished) {
  MatchingLogSink pause_log("Pausing at load finished");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_load_finished) = true;
  auto reset_pause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_load_finished) = false;
  });
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [&pause_log] { return pause_log.size() >= 1; }, 60s * kTimeMultiplier, "Load held"));
  SleepFor(2s * kTimeMultiplier);
  ASSERT_EQ(Copy().state(), CopyState::kOpening);
  ASSERT_FALSE(Env::Default()->FileExists(Copy().SettleFilePath()));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_load_finished) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
}

// A failed transaction load fails the open, and the copy bootstraps again.
TEST_F(PgLocalCatalogCopyTest, LoaderFailureRebootstraps) {
  MatchingLogSink failed_log("Loading the copy's transactions failed");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_transaction_load) = true;
  auto reset_flag = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_transaction_load) = false;
  });
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this, &failed_log] {
        EXPECT_NE(Copy().state(), CopyState::kOpen);
        return failed_log.size() >= 2 && CopyCounter(METRIC_local_catalog_bootstraps) >= 2;
      },
      60s * kTimeMultiplier, "Transaction load failed twice"));
  ASSERT_NE(Copy().state(), CopyState::kOpen);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_transaction_load) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
}

// A follower that refuses copy sessions is avoided, so the copy bootstraps from the other follower
// rather than trying the refusing one again.
TEST_F(PgLocalCatalogCopyFailoverTest, RefusingFollowerIsAvoided) {
  const auto refusing = Copy().TEST_session_sources().front();
  ASSERT_NE(refusing, LeaderMaster().permanent_uuid());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_refuse_copy_sessions_uuid) = refusing;
  auto reset_flag = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_refuse_copy_sessions_uuid) = "";
  });
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  const auto sources = Copy().TEST_session_sources();
  ASSERT_GE(sources.size(), 2);
  ASSERT_EQ(sources.front(), refusing);
  for (size_t i = 1; i != sources.size(); ++i) {
    ASSERT_NE(sources[i], refusing) << AsString(sources);
  }
  ASSERT_NE(sources.back(), LeaderMaster().permanent_uuid());
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
}

// A master whose Begin times out gets one more attempt, then is avoided like any other failure.
TEST_F(PgLocalCatalogCopyFailoverTest, RepeatedBeginTimeoutAvoidsSource) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_begin_session_timeout_ms) =
      2000 * kTimeMultiplier;
  // A failed source is avoided for twice the maximum backoff, which leaves the third attempt
  // ample time to start while the slow master is still avoided.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_bootstrap_retry_max_backoff_ms) =
      5000 * kTimeMultiplier;
  const auto slow = Copy().TEST_session_sources().front();
  ASSERT_NE(slow, LeaderMaster().permanent_uuid());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_copy_begin_delay_ms) =
      4000 * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_delay_copy_begin_uuid) = slow;
  auto reset_flags = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_delay_copy_begin_uuid) = "";
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_copy_begin_delay_ms) = 0;
  });
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  const auto sources = Copy().TEST_session_sources();
  ASSERT_GE(sources.size(), 3) << AsString(sources);
  ASSERT_EQ(sources[0], slow);
  ASSERT_EQ(sources[1], slow);
  for (size_t i = 2; i != sources.size(); ++i) {
    ASSERT_NE(sources[i], slow) << AsString(sources);
  }
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
}

// A master avoided after a repeated Begin timeout is left holding no session of the copy, long
// before the session would expire.
TEST_F(PgLocalCatalogCopyFailoverTest, TimedOutBeginSessionEnded) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_begin_session_timeout_ms) =
      2000 * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_bootstrap_retry_max_backoff_ms) =
      5000 * kTimeMultiplier;
  const auto slow = Copy().TEST_session_sources().front();
  ASSERT_NE(slow, LeaderMaster().permanent_uuid());
  auto* slow_master = FindMaster(*cluster_, slow);
  ASSERT_NE(slow_master, nullptr);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_copy_begin_delay_ms) =
      4000 * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_delay_copy_begin_uuid) = slow;
  auto reset_flags = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_delay_copy_begin_uuid) = "";
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_copy_begin_delay_ms) = 0;
  });
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  const auto sources = Copy().TEST_session_sources();
  ASSERT_GE(sources.size(), 3) << AsString(sources);
  ASSERT_EQ(sources[1], slow);
  for (size_t i = 2; i != sources.size(); ++i) {
    ASSERT_NE(sources[i], slow) << AsString(sources);
  }
  const auto wait = 20s * kTimeMultiplier;
  ASSERT_GT(FLAGS_remote_bootstrap_idle_timeout_ms * 1ms, 2 * wait);
  ASSERT_OK(WaitFor(
      [slow_master]() -> Result<bool> {
        return SessionsServingData(*slow_master) == 0 &&
               VERIFY_RESULT(NumCheckpointDirs(*slow_master)) == 0;
      },
      wait, "Slow master holds no session"));
}

// When the timeout retry is refused before CreateRemoteSession can prune the first session, the
// copy ends it by requestor and tablet. The refuse flag gives a deterministic refused retry:
// pause_source_selection holds the copy in SelectSource long enough for the flag to be set.
TEST_F(PgLocalCatalogCopyFailoverTest, RefusedRetryAfterTimeoutCleansSession) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_begin_session_timeout_ms) =
      2000 * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_bootstrap_retry_max_backoff_ms) =
      5000 * kTimeMultiplier;
  const auto slow = Copy().TEST_session_sources().front();
  ASSERT_NE(slow, LeaderMaster().permanent_uuid());
  auto* slow_master = FindMaster(*cluster_, slow);
  ASSERT_NE(slow_master, nullptr);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_copy_begin_delay_ms) =
      4000 * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_delay_copy_begin_uuid) = slow;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_source_selection) = true;
  auto reset_flags = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_delay_copy_begin_uuid) = "";
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_copy_begin_delay_ms) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_source_selection) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_refuse_copy_sessions_uuid) = "";
  });
  MatchingLogSink timeout_log("Local catalog copy bootstrap failed");
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [&timeout_log] { return timeout_log.size() >= 1; }, 30s * kTimeMultiplier,
      "Attempt 1 timed out"));
  // Set the refuse flag while the copy holds in SelectSource (the 3s pause). The retry's
  // CreateRemoteSession fires before the prune, so the first session is not pruned by Begin.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_refuse_copy_sessions_uuid) = slow;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  const auto sources = Copy().TEST_session_sources();
  ASSERT_GE(sources.size(), 2) << AsString(sources);
  ASSERT_EQ(sources[1], slow) << AsString(sources);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_refuse_copy_sessions_uuid) = "";
  const auto wait = 20s * kTimeMultiplier;
  ASSERT_GT(FLAGS_remote_bootstrap_idle_timeout_ms * 1ms, 2 * wait);
  ASSERT_OK(WaitFor(
      [slow_master]() -> Result<bool> {
        return SessionsServingData(*slow_master) == 0 &&
               VERIFY_RESULT(NumCheckpointDirs(*slow_master)) == 0;
      },
      wait, "Slow master holds no session after refused retry"));
}

// A bootstrap attempt that fails after its download avoids its source, so the next attempt uses
// another master.
TEST_F(PgLocalCatalogCopyFailoverTest, PostDownloadFailureAvoidsSource) {
  MatchingLogSink failed_log("Flag TEST_local_catalog_fail_peer_start set");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_peer_start) = true;
  auto reset_flag = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_peer_start) = false;
  });
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [&failed_log] { return failed_log.size() >= 1; }, 60s * kTimeMultiplier,
      "Peer start failed"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_peer_start) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  const auto sources = Copy().TEST_session_sources();
  ASSERT_GE(sources.size(), 2) << AsString(sources);
  ASSERT_NE(sources[1], sources[0]) << AsString(sources);
}

// A checkpoint that is not for a copy fails at once behind another checkpoint that is not for a
// copy, without waiting for local_catalog_noncopy_checkpoint_wait_ms.
TEST_F(PgLocalCatalogCopyTest, NoncopyCheckpointFailsFastBehindNoncopyHolder) {
  ASSERT_OK(WaitForNoSessions());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_noncopy_checkpoint_wait_ms) =
      10000 * kTimeMultiplier;
  auto& master = LeaderMaster();
  MatchingLogSink pause_log("Pausing due to flag TEST_pause_create_checkpoint");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = true;
  auto reset_pause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  });
  auto holder = std::async(std::launch::async, [this, &master] {
    return BeginSession(
        *cluster_, master, /* for_copy = */ false, 60s * kTimeMultiplier, nullptr, "holder");
  });
  ASSERT_OK(WaitFor(
      [&pause_log] { return pause_log.size() >= 1; }, 30s * kTimeMultiplier,
      "Checkpoint lock held"));
  const auto start = MonoTime::Now();
  const auto second = BeginSession(
      *cluster_, master, /* for_copy = */ false, 30s * kTimeMultiplier, nullptr, "second");
  const auto elapsed = MonoTime::Now() - start;
  ASSERT_NOK(second);
  ASSERT_STR_CONTAINS(second.status().ToString(), "Unable to acquire checkpoint lock");
  ASSERT_LT(elapsed, 500ms * kTimeMultiplier);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  const auto holder_id = ASSERT_RESULT(holder.get());
  ASSERT_OK(EndSession(*cluster_, master, holder_id));
}

// A transaction load that does not finish within local_catalog_open_txn_wait_ms of the download
// fails the open, and the copy bootstraps again.
TEST_F(PgLocalCatalogCopyTest, LoadWaitTimeoutRebootstraps) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_open_txn_wait_ms) = 2000 * kTimeMultiplier;
  MatchingLogSink timeout_log("The copy's transactions are not loaded");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_load_finished) = true;
  auto reset_pause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_load_finished) = false;
  });
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this, &timeout_log] {
        EXPECT_NE(Copy().state(), CopyState::kOpen);
        return timeout_log.size() >= 1 && CopyCounter(METRIC_local_catalog_bootstraps) >= 2;
      },
      60s * kTimeMultiplier, "Load wait expired"));
  ASSERT_NE(Copy().state(), CopyState::kOpen);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_load_finished) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
}

// A peer that fails to start is shut down before it is destroyed, and the copy bootstraps again.
TEST_F(PgLocalCatalogCopyTest, PeerStartFailureRebootstraps) {
  MatchingLogSink not_shut_down_log("TabletPeer not fully shut down");
  MatchingLogSink failed_log("Flag TEST_local_catalog_fail_peer_start set");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_peer_start) = true;
  auto reset_flag = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_peer_start) = false;
  });
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [&failed_log] { return failed_log.size() >= 2; }, 60s * kTimeMultiplier,
      "Peer start failed twice"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_fail_peer_start) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(not_shut_down_log.size(), 0) << AsString(not_shut_down_log.lines());
}

// A copy that cannot init leaves the tserver up and serving, without a copy.
TEST_F(PgLocalCatalogCopyTest, CorruptCopyInstanceFileLeavesTserverUp) {
  std::vector<std::string> instance_paths;
  for (const auto& root : Copy().fs_manager().GetFsRootDirs()) {
    instance_paths.push_back(Copy().fs_manager().GetInstanceMetadataPath(root));
  }
  CopyTs().Shutdown();
  for (const auto& path : instance_paths) {
    ASSERT_OK(WriteStringToFile(Env::Default(), "not an instance file", path));
  }
  ASSERT_OK(CopyTs().Start());
  ASSERT_OK(CopyTs().WaitStarted());
  ASSERT_EQ(CopyTs().server()->TEST_GetLocalCatalogCopy(), nullptr);

  auto proxy = cluster_->GetTServerProxy<tserver::TabletServerServiceProxy>(kCopyTsIndex);
  tserver::ListTabletsRequestPB req;
  tserver::ListTabletsResponsePB resp;
  rpc::RpcController controller;
  controller.set_timeout(10s * kTimeMultiplier);
  ASSERT_OK(proxy.ListTablets(req, &resp, &controller));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();

  auto counter = CopyTs().server()->metric_entity()->FindOrNull<Counter>(
      METRIC_local_catalog_copy_init_failures);
  ASSERT_TRUE(counter);
  ASSERT_EQ(counter->value(), 1);
}

// A checkpoint that is not for a copy waits for one copy checkpoint after another, as long as each
// holds the lock. The sync points order copy B's try-lock after copy A releases the lock, and the
// waiter's retry after copy B holds it.
TEST_F(PgLocalCatalogCopyTest, NoncopyCheckpointWaitsAcrossCopies) {
  ASSERT_OK(WaitForNoSessions());
  const MonoDelta kWait = 10s * kTimeMultiplier;
  const MonoDelta kRpcTimeout = kWait * 3;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_noncopy_checkpoint_wait_ms) =
      kWait.ToMilliseconds();
  auto& master = LeaderMaster();
  MatchingLogSink pause_log("Pausing due to flag TEST_pause_create_checkpoint");
  auto* sync_point = yb::SyncPoint::GetInstance();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = true;
  auto reset = ScopeExit([sync_point] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
    sync_point->DisableProcessing();
    sync_point->ClearTrace();
    sync_point->ClearAllCallBacks();
  });

  auto copy_a = std::async(std::launch::async, [this, &master, kRpcTimeout] {
    return BeginSession(*cluster_, master, /* for_copy = */ true, kRpcTimeout, nullptr, "a");
  });
  ASSERT_OK(WaitFor(
      [&pause_log] { return pause_log.size() >= 1; }, 30s * kTimeMultiplier,
      "Copy A holds the checkpoint lock"));

  sync_point->LoadDependency({
      {"TabletSnapshots::CreateCheckpoint:CopyReleased",
       "TabletSnapshots::CreateCheckpoint:CopyBeforeTryLock"},
      {"TabletSnapshots::CreateCheckpoint:CopyMarked",
       "TabletSnapshots::TryLockCheckpoint:Retry"},
  });
  sync_point->EnableProcessing();

  const auto rbs_start = MonoTime::Now();
  auto rbs = std::async(std::launch::async, [this, &master, kRpcTimeout] {
    return BeginSession(*cluster_, master, /* for_copy = */ false, kRpcTimeout, nullptr, "rbs");
  });
  auto copy_b = std::async(std::launch::async, [this, &master, kRpcTimeout] {
    return BeginSession(*cluster_, master, /* for_copy = */ true, kRpcTimeout, nullptr, "b");
  });
  ASSERT_EQ(rbs.wait_for(1s * kTimeMultiplier), std::future_status::timeout);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;

  const auto session_a = ASSERT_RESULT(copy_a.get());
  const auto rbs_session = rbs.get();
  ASSERT_OK(rbs_session);
  ASSERT_LT(MonoTime::Now() - rbs_start, kWait);
  const auto session_b = copy_b.get();
  LOG(INFO) << "Copy B: " << (session_b.ok() ? "served" : session_b.status().ToString());
  ASSERT_OK(EndSession(*cluster_, master, session_a));
  ASSERT_OK(EndSession(*cluster_, master, *rbs_session));
  if (session_b.ok()) {
    ASSERT_OK(EndSession(*cluster_, master, *session_b));
  }
  sync_point->DisableProcessing();
  ASSERT_OK(WaitForNoSessions());
}

// A source refuses a checkpoint without a regular frontier as a retry, so the copy does not take it
// for an old master.
TEST_F(PgLocalCatalogCopyTest, SourceRefusesCheckpointWithoutRegularFrontier) {
  auto& master = LeaderMaster();
  const auto refused = MasterCounter(METRIC_local_catalog_copy_sessions_refused, master);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_drop_checkpoint_regular_frontier) = true;
  auto reset_flag = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_drop_checkpoint_regular_frontier) = false;
  });
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [&master, refused] {
        return MasterCounter(METRIC_local_catalog_copy_sessions_refused, master) >= refused + 2;
      },
      60s * kTimeMultiplier, "Copy sessions refused"));
  ASSERT_EQ(Copy().state(), CopyState::kBootstrapping);
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstrap_attempts), 0);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_drop_checkpoint_regular_frontier) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
}

// A sys catalog restore refuses copy sessions at once while it is pending, both before it pauses
// the tablet's operations and while it holds the checkpoint lock. The sessions are opened on the
// master directly, to time each refusal.
TEST_F(PgLocalCatalogCopyTest, BootstrapDuringPitrRestore) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_local_catalog_begin_session_timeout_ms) = 10000;
  const std::string db_name = "local_catalog_db";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", db_name));
  client::SnapshotTestUtil snapshot_util;
  snapshot_util.SetProxy(&client_->proxy_cache());
  snapshot_util.SetCluster(cluster_.get());
  const auto schedule_id = ASSERT_RESULT(snapshot_util.CreateSchedule(
      nullptr, YQL_DATABASE_PGSQL, db_name, client::WaitSnapshot::kTrue, 1s * kTimeMultiplier,
      60s * kTimeMultiplier));
  const auto first_snapshot = ASSERT_RESULT(snapshot_util.WaitScheduleSnapshot(schedule_id));
  const HybridTime first_snapshot_time(first_snapshot.entry().snapshot_hybrid_time());
  ASSERT_OK(WaitFor(
      [this, first_snapshot_time] { return LeaderMaster().Now() > first_snapshot_time; },
      10s * kTimeMultiplier, "Clock past the first snapshot"));
  auto restore_at = LeaderMaster().Now();
  auto db_conn = ASSERT_RESULT(ConnectToDB(db_name));
  ASSERT_OK(db_conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
  ASSERT_RESULT(snapshot_util.WaitScheduleSnapshot(schedule_id, restore_at));

  auto& master = LeaderMaster();
  for (auto* flag : {&FLAGS_TEST_pause_sys_catalog_restore_before_shutdown_storages,
                     &FLAGS_TEST_pause_sys_catalog_restore_holding_checkpoint_lock}) {
    MatchingLogSink pause_log("Pausing due to flag TEST_pause_sys_catalog_restore");
    // The restore RPC returns once the sys catalog restore is done, so it runs in the background
    // while the restore is held.
    std::future<Result<TxnSnapshotRestorationId>> restoration;
    ANNOTATE_UNPROTECTED_WRITE(*flag) = true;
    auto reset_pause = ScopeExit([flag] { ANNOTATE_UNPROTECTED_WRITE(*flag) = false; });
    const auto refused =
        MasterCounter(METRIC_local_catalog_copy_sessions_refused_for_restore, master);
    restoration = std::async(std::launch::async, [&snapshot_util, &schedule_id, &restore_at] {
      return snapshot_util.StartScheduleRestoration(schedule_id, restore_at);
    });
    ASSERT_OK(WaitFor(
        [&pause_log] { return pause_log.size() >= 1; }, 60s * kTimeMultiplier,
        "Restore held"));
    const auto start = MonoTime::Now();
    const auto session =
        BeginSession(*cluster_, master, /* for_copy = */ true, 10s * kTimeMultiplier);
    ASSERT_LT(MonoTime::Now() - start, 1s * kTimeMultiplier);
    ASSERT_NOK(session);
    ASSERT_STR_CONTAINS(session.status().ToString(), "LOCAL_CATALOG_COPY_RETRY");
    ASSERT_GT(MasterCounter(METRIC_local_catalog_copy_sessions_refused_for_restore, master),
              refused);
    ANNOTATE_UNPROTECTED_WRITE(*flag) = false;
    const auto restoration_id = ASSERT_RESULT(restoration.get());
    ASSERT_OK(snapshot_util.WaitRestorationInState(
        restoration_id, master::SysSnapshotEntryPB::RESTORED));
    // A restore to a time before the previous restore completed is refused.
    restore_at = LeaderMaster().Now();
    ASSERT_RESULT(snapshot_util.WaitScheduleSnapshot(schedule_id, restore_at));
  }

  ASSERT_OK(WaitForNoSessions());
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
}

// Regular files under the dir and its subdirectories.
Result<std::vector<std::string>> RegularFiles(const std::string& dir) {
  auto* env = Env::Default();
  std::vector<std::string> result;
  for (const auto& child : VERIFY_RESULT(env->GetChildren(dir, ExcludeDots::kTrue))) {
    const auto path = JoinPathSegments(dir, child);
    bool is_dir = false;
    RETURN_NOT_OK(env->IsDirectory(path, &is_dir));
    if (is_dir) {
      auto files = VERIFY_RESULT(RegularFiles(path));
      result.insert(result.end(), files.begin(), files.end());
    } else {
      result.push_back(path);
    }
  }
  return result;
}

Result<std::string> RawFileContent(const std::string& path) {
  faststring content;
  RETURN_NOT_OK(ReadFileToString(Env::Default(), path, &content));
  return content.ToString();
}

Result<bool> HasEncryptionHeader(const std::string& path) {
  return VERIFY_RESULT(RawFileContent(path)).starts_with("encrypt!");
}

// Restores a database to a time before a table created in it, from a snapshot schedule.
class PgLocalCatalogCopyRestoreTest : public PgLocalCatalogCopyFailoverTest {
 protected:
  // Creates the database, its schedule and the table, and waits for a snapshot after the table.
  void CreateRestorableDatabase(MonoDelta interval) {
    const std::string db_name = "local_catalog_db";
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", db_name));
    snapshot_util_.SetProxy(&client_->proxy_cache());
    snapshot_util_.SetCluster(cluster_.get());
    schedule_id_ = ASSERT_RESULT(snapshot_util_.CreateSchedule(
        nullptr, YQL_DATABASE_PGSQL, db_name, client::WaitSnapshot::kTrue, interval,
        interval * 10));
    const auto first_snapshot = ASSERT_RESULT(snapshot_util_.WaitScheduleSnapshot(schedule_id_));
    const HybridTime first_snapshot_time(first_snapshot.entry().snapshot_hybrid_time());
    ASSERT_OK(WaitFor(
        [this, first_snapshot_time] { return LeaderMaster().Now() > first_snapshot_time; },
        10s * kTimeMultiplier, "Clock past the first snapshot"));
    restore_at_ = LeaderMaster().Now();
    auto db_conn = ASSERT_RESULT(ConnectToDB(db_name));
    ASSERT_OK(db_conn.Execute("CREATE TABLE local_catalog_t (k INT PRIMARY KEY)"));
    interval_ = interval;
    ASSERT_OK(WaitSnapshotAfterRestorePoint());
  }

  // A restore to a time before the previous restore completed is refused, so a second restore
  // needs a new restore point.
  Status NewRestorePoint() {
    restore_at_ = LeaderMaster().Now();
    return WaitSnapshotAfterRestorePoint();
  }

  Status WaitSnapshotAfterRestorePoint() {
    // Each wait gives up after 15 s, which can be shorter than the interval.
    return WaitFor(
        [this] { return snapshot_util_.WaitScheduleSnapshot(schedule_id_, restore_at_).ok(); },
        interval_ * 3, "Schedule snapshot after the restore point");
  }

  // The restore RPC returns once the sys catalog restore is done on the leader, so it runs in the
  // background while a test holds the restore.
  std::future<Result<TxnSnapshotRestorationId>> StartRestoration() {
    return std::async(std::launch::async, [this] {
      return snapshot_util_.StartScheduleRestoration(schedule_id_, restore_at_);
    });
  }

  static bool RestorePending(master::MiniMaster& master) {
    auto tablet = master.sys_catalog().tablet_peer()->shared_tablet_maybe_null();
    return tablet && tablet->snapshots().RestoreSysCatalogPending();
  }

  client::SnapshotTestUtil snapshot_util_;
  SnapshotScheduleId schedule_id_ = SnapshotScheduleId::Nil();
  HybridTime restore_at_;
  MonoDelta interval_;
};

// A restore on follower F waits for the one copy checkpoint that holds the lock there, and refuses
// copy sessions until it completes. Copy B's session is opened on F directly, to time its refusal.
TEST_F(PgLocalCatalogCopyRestoreTest, RestoreWaitsForOneCopyCheckpoint) {
  // Every checkpoint in the process pauses under the flag, so the schedule takes no snapshot while
  // the test holds one.
  ASSERT_NO_FATALS(CreateRestorableDatabase(40s));
  MatchingLogSink pause_log("Pausing due to flag TEST_pause_create_checkpoint");
  std::future<Result<TxnSnapshotRestorationId>> restoration;
  std::future<Result<TxnSnapshotRestorationId>> second_restoration;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = true;
  auto reset_flags = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_preflush) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_sys_catalog_restore_before_shutdown_storages) =
        false;
  });
  // Copy A.
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this, &pause_log] {
        return pause_log.size() >= 1 && !Copy().TEST_session_sources().empty();
      },
      60s * kTimeMultiplier, "Copy A's checkpoint held"));
  auto* follower = FindMaster(*cluster_, Copy().TEST_session_sources().back());
  ASSERT_TRUE(follower);
  ASSERT_NE(follower, &LeaderMaster());

  restoration = StartRestoration();
  ASSERT_OK(WaitFor(
      [follower] { return RestorePending(*follower); }, 30s * kTimeMultiplier,
      "Restore pending on the follower"));
  // Copy B.
  const auto sessions = SessionsServingData(*follower);
  auto start = MonoTime::Now();
  const auto session =
      BeginSession(*cluster_, *follower, /* for_copy = */ true, 10s * kTimeMultiplier);
  ASSERT_LT(MonoTime::Now() - start, 1s * kTimeMultiplier);
  ASSERT_NOK(session);
  ASSERT_STR_CONTAINS(session.status().ToString(), "LOCAL_CATALOG_COPY_RETRY");
  ASSERT_EQ(SessionsServingData(*follower), sessions);

  SleepFor(2s);
  ASSERT_TRUE(RestorePending(*follower));
  start = MonoTime::Now();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  ASSERT_OK(WaitFor(
      [follower] { return !RestorePending(*follower); }, 30s * kTimeMultiplier,
      "Restore done on the follower"));
  ASSERT_LT(MonoTime::Now() - start, 1s * kTimeMultiplier);
  const auto restoration_id = ASSERT_RESULT(restoration.get());
  ASSERT_OK(snapshot_util_.WaitRestorationInState(
      restoration_id, master::SysSnapshotEntryPB::RESTORED));
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));

  ASSERT_OK(NewRestorePoint());
  // Copy C is held after its pre-flush, so it starts before the restore and reaches its checkpoint
  // while the restore is pending.
  MatchingLogSink preflush_log("Pausing due to flag TEST_local_catalog_pause_after_preflush");
  MatchingLogSink checkpoint_refused_log("Local catalog copy checkpoint refused");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_preflush) = true;
  // Copy C.
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [&preflush_log] { return preflush_log.size() >= 1; }, 60s * kTimeMultiplier,
      "Copy C held after its pre-flush"));
  ASSERT_EQ(Copy().TEST_session_sources().back(), follower->permanent_uuid());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_sys_catalog_restore_before_shutdown_storages) = true;
  second_restoration = StartRestoration();
  ASSERT_OK(WaitFor(
      [follower] { return RestorePending(*follower); }, 30s * kTimeMultiplier,
      "Restore pending on the follower"));
  const auto refused =
      MasterCounter(METRIC_local_catalog_copy_sessions_refused_for_restore, *follower);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_preflush) = false;
  ASSERT_OK(WaitFor(
      [&checkpoint_refused_log] { return checkpoint_refused_log.size() >= 1; },
      60s * kTimeMultiplier, "Copy C refused at its checkpoint"));
  ASSERT_GT(MasterCounter(METRIC_local_catalog_copy_sessions_refused_for_restore, *follower),
            refused);
  start = MonoTime::Now();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_sys_catalog_restore_before_shutdown_storages) =
      false;
  ASSERT_OK(WaitFor(
      [follower] { return !RestorePending(*follower); }, 30s * kTimeMultiplier,
      "Restore done on the follower"));
  ASSERT_LT(MonoTime::Now() - start, 1s * kTimeMultiplier);
  const auto second_restoration_id = ASSERT_RESULT(second_restoration.get());
  ASSERT_OK(snapshot_util_.WaitRestorationInState(
      second_restoration_id, master::SysSnapshotEntryPB::RESTORED));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
}

// A snapshot that finds a copy checkpoint holding the lock waits for that one only: copy
// checkpoints are refused while the snapshot waits.
TEST_F(PgLocalCatalogCopyTest, SnapshotApplyWaitsForOneCopyCheckpoint) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_bootstrap_source_leader) = true;
  const std::string db_name = "local_catalog_db";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", db_name));
  auto& master = LeaderMaster();
  auto tablet = master.sys_catalog().tablet_peer()->shared_tablet_maybe_null();
  ASSERT_TRUE(tablet);
  auto& snapshots = tablet->snapshots();

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = true;
  auto reset_pause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  });
  // Copy A.
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [&snapshots] { return snapshots.TEST_CopyHoldsCheckpointLock(); }, 60s * kTimeMultiplier,
      "Copy A holds the checkpoint lock"));

  // Copy B, held after its pre-flush, begins before the snapshot and reaches its checkpoint while
  // the snapshot waits.
  const auto refused =
      MasterCounter(METRIC_local_catalog_copy_sessions_refused_for_snapshot, master);
  const auto sessions = SessionsServingData(master);
  MatchingLogSink preflush_log("Pausing due to flag TEST_local_catalog_pause_after_preflush");
  std::future<Result<std::string>> session;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_preflush) = true;
  auto reset_preflush_pause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_preflush) = false;
  });
  session = std::async(std::launch::async, [this, &master] {
    return BeginSession(*cluster_, master, /* for_copy = */ true, 120s * kTimeMultiplier);
  });
  ASSERT_OK(WaitFor(
      [&preflush_log] { return preflush_log.size() >= 1; }, 60s * kTimeMultiplier,
      "Copy B held after its pre-flush"));

  // The schedule starts after copy A holds the lock, so its first snapshot is the one that waits.
  MatchingLogSink started_log("Started tablet snapshot creation");
  client::SnapshotTestUtil snapshot_util;
  snapshot_util.SetProxy(&client_->proxy_cache());
  snapshot_util.SetCluster(cluster_.get());
  const auto schedule_id = ASSERT_RESULT(snapshot_util.CreateSchedule(
      nullptr, YQL_DATABASE_PGSQL, db_name, client::WaitSnapshot::kFalse, 60s * kTimeMultiplier,
      600s * kTimeMultiplier));
  const auto leader_prefix =
      Format("T $0 P $1:", master::kSysCatalogTabletId, master.permanent_uuid());
  ASSERT_OK(WaitFor(
      [&started_log, &leader_prefix] {
        for (const auto& line : started_log.lines()) {
          if (line.find(leader_prefix) != std::string::npos) {
            return true;
          }
        }
        return false;
      },
      60s * kTimeMultiplier, "Snapshot creation started on the leader"));
  // From that line to the lock wait, the snapshot only cleans up its temporary dir.
  SleepFor(500ms * kTimeMultiplier);
  ASSERT_TRUE(snapshots.TEST_CopyHoldsCheckpointLock());

  const auto start = MonoTime::Now();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_preflush) = false;
  const auto session_result = session.get();
  ASSERT_LT(MonoTime::Now() - start, 1s * kTimeMultiplier);
  ASSERT_NOK(session_result);
  ASSERT_STR_CONTAINS(session_result.status().ToString(), "LOCAL_CATALOG_COPY_RETRY");
  ASSERT_GT(
      MasterCounter(METRIC_local_catalog_copy_sessions_refused_for_snapshot, master), refused);
  ASSERT_EQ(SessionsServingData(master), sessions);

  // Copy C begins while the snapshot waits.
  ASSERT_TRUE(snapshots.SnapshotCreationWaiting());
  const auto refused_before_c =
      MasterCounter(METRIC_local_catalog_copy_sessions_refused_for_snapshot, master);
  const auto c_start = MonoTime::Now();
  const auto session_c =
      BeginSession(*cluster_, master, /* for_copy = */ true, 10s * kTimeMultiplier);
  ASSERT_LT(MonoTime::Now() - c_start, 1s * kTimeMultiplier);
  ASSERT_NOK(session_c);
  ASSERT_STR_CONTAINS(session_c.status().ToString(), "LOCAL_CATALOG_COPY_RETRY");
  ASSERT_GT(
      MasterCounter(METRIC_local_catalog_copy_sessions_refused_for_snapshot, master),
      refused_before_c);
  ASSERT_EQ(SessionsServingData(master), sessions);

  // Once copy A's checkpoint is done, the snapshot takes the lock and no copy is ahead of it.
  const auto release = MonoTime::Now();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  ASSERT_OK(WaitFor(
      [&snapshots] { return !snapshots.SnapshotCreationWaiting(); }, 30s * kTimeMultiplier,
      "Snapshot checkpoint done"));
  ASSERT_LT(MonoTime::Now() - release, 1s * kTimeMultiplier);
  ASSERT_RESULT(snapshot_util.WaitScheduleSnapshot(schedule_id));
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  ASSERT_EQ(CopyCounter(METRIC_local_catalog_bootstraps), 1);
}

// Three tablet servers fit the loopback addresses of the test hosts, so two copies bootstrap at
// once.
class PgLocalCatalogCopyManyTsTest : public PgLocalCatalogCopyFailoverTest {
 protected:
  size_t NumTabletServers() override { return 3; }
};

TEST_F(PgLocalCatalogCopyManyTsTest, ConcurrentBootstrapsWithoutCap) {
  MatchingLogSink failed_log("Local catalog copy bootstrap failed");
  std::atomic<bool> stop{false};
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, &stop] {
    auto conn = ASSERT_RESULT(Connect());
    for (int i = 0; !stop.load(); ++i) {
      ASSERT_OK(conn.ExecuteFormat("CREATE TABLE local_catalog_loop_$0 (k INT PRIMARY KEY)", i));
      ASSERT_OK(conn.ExecuteFormat("DROP TABLE local_catalog_loop_$0", i));
    }
  });
  std::vector<size_t> copy_ts_indexes;
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    if (i != kPgTsIndex) {
      copy_ts_indexes.push_back(i);
    }
  }
  for (auto i : copy_ts_indexes) {
    CopyTs(i).Shutdown();
  }
  // Both copies hold a session at once.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_during_fetch) = true;
  auto reset_pause = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_during_fetch) = false;
  });
  for (auto i : copy_ts_indexes) {
    ASSERT_OK(CopyTs(i).Start());
  }
  ASSERT_OK(WaitFor(
      [this, &copy_ts_indexes] {
        int32_t sessions = 0;
        for (size_t i = 0; i != cluster_->num_masters(); ++i) {
          sessions += SessionsServingData(*cluster_->mini_master(i));
        }
        if (sessions < 2) {
          return false;
        }
        for (auto i : copy_ts_indexes) {
          if (CopyCounter(METRIC_local_catalog_bootstrap_attempts, i) != 1) {
            return false;
          }
        }
        return true;
      },
      60s * kTimeMultiplier, "Both copies hold a session"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_during_fetch) = false;
  for (auto i : copy_ts_indexes) {
    ASSERT_OK(WaitForCopyState(CopyState::kOpen, i, 300s * kTimeMultiplier));
  }
  stop = true;
  thread_holder.JoinAll();
  const auto failures = failed_log.lines();
  LOG(INFO) << failures.size() << " failed bootstrap attempts";
  for (const auto& line : failures) {
    if (line.find("Received error code") != std::string::npos) {
      ASSERT_STR_CONTAINS(line, "LOCAL_CATALOG_COPY_RETRY");
    }
  }
}

// The tserver encrypts every file of the copy, though the master it is downloaded from does not.
TEST_F(PgLocalCatalogCopyTest, CopyIsEncryptedAtRest) {
  const std::string key_id = "local_catalog_key";
  const auto key = RandomBytes(32);
  master::AddUniverseKeysRequestPB add_req;
  (*add_req.mutable_universe_keys()->mutable_map())[key_id] = std::string(key.begin(), key.end());
  for (size_t i = 0; i != cluster_->num_masters(); ++i) {
    master::MasterEncryptionProxy proxy(
        &cluster_->proxy_cache(), cluster_->mini_master(i)->bound_rpc_addr());
    master::AddUniverseKeysResponsePB resp;
    rpc::RpcController controller;
    controller.set_timeout(10s * kTimeMultiplier);
    ASSERT_OK(proxy.AddUniverseKeys(add_req, &resp, &controller));
    ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
    master::HasUniverseKeyInMemoryRequestPB has_req;
    has_req.set_version_id(key_id);
    ASSERT_OK(WaitFor(
        [&proxy, &has_req]() -> Result<bool> {
          master::HasUniverseKeyInMemoryResponsePB has_resp;
          rpc::RpcController has_controller;
          has_controller.set_timeout(10s * kTimeMultiplier);
          RETURN_NOT_OK(proxy.HasUniverseKeyInMemory(has_req, &has_resp, &has_controller));
          return has_resp.has_key();
        },
        30s * kTimeMultiplier, "Master has the universe key"));
  }
  {
    master::MasterEncryptionProxy proxy(&cluster_->proxy_cache(), LeaderMaster().bound_rpc_addr());
    master::ChangeEncryptionInfoRequestPB req;
    req.set_encryption_enabled(true);
    req.set_in_memory(true);
    req.set_version_id(key_id);
    master::ChangeEncryptionInfoResponsePB resp;
    rpc::RpcController controller;
    controller.set_timeout(10s * kTimeMultiplier);
    ASSERT_OK(proxy.ChangeEncryptionInfo(req, &resp, &controller));
    ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
  }
  // The tservers receive the key in heartbeat responses.
  SleepFor(3s * kTimeMultiplier);

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE ROLE local_catalog_role LOGIN PASSWORD 'local_catalog_secret'"));
  const auto password = ASSERT_RESULT(conn.FetchRow<std::string>(
      "SELECT rolpassword FROM pg_authid WHERE rolname = 'local_catalog_role'"));
  const auto secret = password.substr(password.rfind(':') + 1);
  ASSERT_GE(secret.size(), 20) << password;
  auto master_peer = LeaderMaster().sys_catalog().tablet_peer();
  auto master_tablet = ASSERT_RESULT(master_peer->shared_tablet());
  ASSERT_OK(master_tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
  bool master_has_secret = false;
  for (const auto& path :
       ASSERT_RESULT(RegularFiles(master_peer->tablet_metadata()->rocksdb_dir()))) {
    if (ASSERT_RESULT(RawFileContent(path)).find(secret) != std::string::npos) {
      master_has_secret = true;
    }
  }
  ASSERT_TRUE(master_has_secret) << "The master's SST files do not hold the password hash";

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_fixup) = true;
  ASSERT_OK(RestartCopyTs());
  ASSERT_OK(WaitFor(
      [this] { return CopyCounter(METRIC_local_catalog_bootstraps) == 1; },
      60s * kTimeMultiplier, "Copy fixed up"));
  const auto root = Copy().fs_manager().GetDefaultRootDir();
  const auto files = ASSERT_RESULT(RegularFiles(root));
  ASSERT_FALSE(files.empty());
  // FsManager writes the instance file, which holds only the uuid, without encryption on every
  // server.
  const auto instance_file = JoinPathSegments(root, "instance");
  std::vector<std::string> unencrypted;
  for (const auto& path : files) {
    if (path != instance_file && !ASSERT_RESULT(HasEncryptionHeader(path))) {
      unencrypted.push_back(path);
    }
    ASSERT_EQ(ASSERT_RESULT(RawFileContent(path)).find(secret), std::string::npos) << path;
  }
  LOG(INFO) << "Copy files: " << AsString(files);
  ASSERT_EQ(unencrypted, std::vector<std::string>{}) << AsString(unencrypted);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_local_catalog_pause_after_fixup) = false;
  ASSERT_OK(WaitForCopyState(CopyState::kOpen));
  auto peer = Copy().TEST_tablet_peer();
  ASSERT_TRUE(peer);
  std::vector<std::string> opened_files = ASSERT_RESULT(
      RegularFiles(peer->tablet_metadata()->wal_dir()));
  opened_files.push_back(JoinPathSegments(root, "local_catalog_settle"));
  for (const auto& path : opened_files) {
    ASSERT_TRUE(ASSERT_RESULT(HasEncryptionHeader(path))) << path;
    ASSERT_EQ(ASSERT_RESULT(RawFileContent(path)).find(secret), std::string::npos) << path;
  }
}

// One of three masters behaves as a master that predates copy sessions. The copy tries it, backs
// off it and bootstraps from a new master.
class PgLocalCatalogMixedMastersTest : public LibPqTestBase {
 protected:
  int GetNumMasters() const override { return 3; }
  int GetNumTabletServers() const override { return 1; }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->extra_master_flags.push_back("--enable_local_tserver_catalog=true");
    options->extra_tserver_flags.push_back("--enable_local_tserver_catalog=true");
    options->extra_tserver_flags.push_back("--local_catalog_bootstrap_retry_max_backoff_ms=1000");
  }

  Result<int64_t> Bootstraps() {
    return cluster_->tablet_server(0)->GetMetric<int64_t>(
        "server", "yb.tabletserver", "local_catalog_bootstraps", "value");
  }
};

class CollectingListener : public ExternalDaemon::StringListener {
 public:
  explicit CollectingListener(std::string pattern) : pattern_(std::move(pattern)) {}

  void Handle(const GStringPiece& s) override {
    if (s.find(pattern_) != GStringPiece::npos) {
      std::lock_guard lock(mutex_);
      lines_.push_back(s.ToString());
    }
  }

  std::vector<std::string> lines() const {
    std::lock_guard lock(mutex_);
    return lines_;
  }

 private:
  const std::string pattern_;
  mutable std::mutex mutex_;
  std::vector<std::string> lines_;
};

TEST_F(PgLocalCatalogMixedMastersTest, MixedMastersBootstrapFromNew) {
  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> { return VERIFY_RESULT(Bootstraps()) == 1; },
      120s * kTimeMultiplier, "Copy bootstrapped"));

  master::ListMastersRequestPB req;
  master::ListMastersResponsePB resp;
  rpc::RpcController controller;
  controller.set_timeout(10s * kTimeMultiplier);
  ASSERT_OK(cluster_->GetLeaderMasterProxy<master::MasterClusterProxy>().ListMasters(
      req, &resp, &controller));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
  std::string old_uuid;
  for (const auto& entry : resp.masters()) {
    if (entry.role() == PeerRole::FOLLOWER) {
      old_uuid = entry.instance_id().permanent_uuid();
      break;
    }
  }
  ASSERT_FALSE(old_uuid.empty()) << resp.ShortDebugString();
  ExternalMaster* old_master = nullptr;
  for (size_t i = 0; i != cluster_->num_masters(); ++i) {
    if (cluster_->master(i)->uuid() == old_uuid) {
      old_master = cluster_->master(i);
    }
  }
  ASSERT_TRUE(old_master);
  ASSERT_OK(cluster_->SetFlag(old_master, "TEST_local_catalog_ignore_copy_session", "true"));

  auto* ts = cluster_->tablet_server(0);
  CollectingListener listener("[local catalog copy]");
  ts->SetLogListener(&listener);
  auto remove_listener = ScopeExit([ts, &listener] { ts->RemoveLogListener(&listener); });
  ts->Shutdown();
  ASSERT_OK(ts->Restart());
  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        auto bootstraps = Bootstraps();
        return bootstraps.ok() && *bootstraps == 1;
      },
      120s * kTimeMultiplier, "Copy bootstrapped after the restart"));

  const auto old_line = Format("Master $0 does not serve local catalog copy sessions", old_uuid);
  int old_refusals = 0;
  std::string bootstrapped_line;
  for (const auto& line : listener.lines()) {
    if (line.find(old_line) != std::string::npos) {
      ++old_refusals;
    }
    if (line.find("Bootstrapped from master ") != std::string::npos) {
      bootstrapped_line = line;
    }
  }
  ASSERT_EQ(old_refusals, 1) << AsString(listener.lines());
  ASSERT_FALSE(bootstrapped_line.empty()) << AsString(listener.lines());
  ASSERT_EQ(bootstrapped_line.find("Bootstrapped from master " + old_uuid), std::string::npos)
      << bootstrapped_line;
}

}  // namespace yb::pgwrapper
