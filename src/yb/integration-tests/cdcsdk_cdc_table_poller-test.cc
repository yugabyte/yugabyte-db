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

// Layer 13 of the CDC table: poller performance. Each optimization of the CDC table pollers has a
// cdc_table_poller_* flag that turns it off. With any of them off the pollers write the same rows
// with an honest CDC safe time, and with each on, its counter shows the pollers take its path.
//
// The tests of layers 1 to 3 run with the flags at their defaults; run them with the flags off
// too, by passing the flags on the command line.

#include "yb/cdc/cdc_service.h"
#include "yb/cdc/cdc_service.pb.h"
#include "yb/cdc/cdc_state_table.h"

#include "yb/client/client.h"

#include "yb/integration-tests/cdc_test_util.h"
#include "yb/integration-tests/cdcsdk_cdc_table_scope_test_base.h"

#include "yb/tserver/cdc_table_output_client.h"
#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"

#include "yb/util/metrics.h"
#include "yb/util/scope_exit.h"
#include "yb/util/semaphore.h"

DECLARE_double(cdc_get_changes_free_rpc_ratio);
DECLARE_bool(cdc_table_poller_local_get_changes);
DECLARE_bool(cdc_table_poller_skip_empty_apply);
DECLARE_int32(rpc_workers_limit);
DECLARE_double(TEST_xcluster_simulate_random_failure_after_apply);
DECLARE_uint32(replication_failure_delay_exponent);

METRIC_DECLARE_counter(cdc_table_poller_local_get_changes);
METRIC_DECLARE_counter(cdc_table_poller_poll_failure_count);
METRIC_DECLARE_counter(cdc_table_poller_skipped_applies);

namespace yb::cdc {

class CDCSDKCdcTablePollerTest : public CDCSDKCdcTableScopeTest {
 public:
  // The value of the counter, summed over the tservers that run.
  int64_t PollerMetric(CounterPrototype& metric) {
    int64_t sum = 0;
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      auto* tserver = test_cluster()->mini_tablet_server(i);
      if (tserver->is_started()) {
        sum += metric.Instantiate(tserver->server()->metric_entity())->value();
      }
    }
    return sum;
  }

  // The apply failures of the tablet's CDC table poller, if a tserver runs one.
  std::optional<uint32_t> ApplyFailuresOf(const TabletId& tablet_id) {
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      auto* tserver = test_cluster()->mini_tablet_server(i);
      auto* consumer = tserver->is_started() ? tserver->server()->GetXClusterConsumer() : nullptr;
      if (!consumer) {
        continue;
      }
      for (const auto& poller : consumer->TEST_ListPollers()) {
        if (poller->GetProducerTabletInfo().tablet_id == tablet_id) {
          return poller->TEST_apply_failures();
        }
      }
    }
    return std::nullopt;
  }
};

// Idle pollers poll about ten times a second each. The counters grow while the flags are on, and
// stop once they are off.
TEST_F(CDCSDKCdcTablePollerTest, FlagsOffAtRuntime) {
  // On whatever the run's defaults are.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_poller_local_get_changes) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_poller_skip_empty_apply) = true;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateSlot());
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 10) i"));
  ASSERT_OK(WaitForChanges(conn, 10));

  const auto local_on = PollerMetric(METRIC_cdc_table_poller_local_get_changes);
  const auto skipped_on = PollerMetric(METRIC_cdc_table_poller_skipped_applies);
  SleepFor(3s * kTimeMultiplier);
  ASSERT_GT(PollerMetric(METRIC_cdc_table_poller_local_get_changes), local_on);
  ASSERT_GT(PollerMetric(METRIC_cdc_table_poller_skipped_applies), skipped_on);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_poller_local_get_changes) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_poller_skip_empty_apply) = false;
  // Polls already on their way still count, so wait until the counters hold still for a second,
  // which is many polls.
  int64_t local_off = -1;
  int64_t skipped_off = -1;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        const auto local = PollerMetric(METRIC_cdc_table_poller_local_get_changes);
        const auto skipped = PollerMetric(METRIC_cdc_table_poller_skipped_applies);
        const bool still = local == local_off && skipped == skipped_off;
        local_off = local;
        skipped_off = skipped;
        return still;
      },
      kTimeout, "Wait for the counters to stop", 1s * kTimeMultiplier /* initial_delay */,
      1.0 /* delay_multiplier */, 1s * kTimeMultiplier /* max_delay */));
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'b' FROM generate_series(11, 20) i"));
  ASSERT_OK(WaitForChanges(conn, 20));
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(PollerMetric(METRIC_cdc_table_poller_local_get_changes), local_off);
  ASSERT_EQ(PollerMetric(METRIC_cdc_table_poller_skipped_applies), skipped_off);

  // The rows are the same: each change once.
  ASSERT_NO_FATALS(VerifyInserts(conn, "t1"));
}

// After a run of failed applies, the skipped applies of the idle tablet clear the apply backoff as
// applies of no records would, so the next change is written without waiting it out.
TEST_F(CDCSDKCdcTablePollerTest, IdlePollsClearApplyBackoff) {
  // On whatever the run's defaults are.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_poller_local_get_changes) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_poller_skip_empty_apply) = true;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  // One tablet, so that both rows go through the same poller.
  ASSERT_OK(CreateTestTable(conn, "t1", /* num_tablets= */ 1));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateSlot());
  const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));

  // The poller retries the failed apply of the row after a backoff that doubles each time, here
  // up to 2^13 ms: the 12th failure comes about 4 s in, and the retry after it 4 s later.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_replication_failure_delay_exponent) = 13;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulate_random_failure_after_apply) = 1;
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  constexpr uint32_t kFailures = 12;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        const auto failures = ApplyFailuresOf(tablet_ids[0]);
        return failures && *failures >= kFailures;
      },
      kTimeout, "Wait for the applies to fail"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_xcluster_simulate_random_failure_after_apply) = 0;
  ASSERT_OK(WaitForChanges(conn, 1));

  // The retry succeeded and left all but 2 of the failures, which the idle polls clear, 2 per poll.
  // Nothing else would clear them before the next change is applied.
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        const auto failures = ApplyFailuresOf(tablet_ids[0]);
        return failures && *failures == 0;
      },
      kTimeout, "Wait for the idle polls to clear the apply failures"));
  // The CDC service sometimes returns a committed change about 1 s late, so the time the row takes
  // cannot tell a backoff apart. This only checks that the row arrives.
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  ASSERT_OK(WaitForChanges(conn, 2));
}

// While the GetChanges semaphore of the CDC service is full, the CDC service answers the local
// GetChanges of the pollers with LEADER_NOT_READY. The pollers retry it, as a GetChangesRpc does,
// without a poll failure, and write the change once the semaphore has room.
TEST_F(CDCSDKCdcTablePollerTest, FullGetChangesSemaphoreIsNotAPollFailure) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_poller_local_get_changes) = true;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateSlot());
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
  ASSERT_OK(WaitForChanges(conn, 1));

  // All of it, as CDCServiceImpl sizes it, so that the calls in progress cannot leave room as they
  // end.
  const auto capacity = static_cast<int>(std::max(
      1.0, floor(FLAGS_rpc_workers_limit * (1 - FLAGS_cdc_get_changes_free_rpc_ratio))));
  std::vector<Semaphore*> semaphores;
  const auto release = [&semaphores, capacity] {
    for (auto* semaphore : semaphores) {
      for (int i = 0; i < capacity; ++i) {
        semaphore->Release();
      }
    }
    semaphores.clear();
  };
  ScopeExit release_on_failure(release);
  for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
    auto& semaphore = test_cluster()->mini_tablet_server(i)->server()->GetCDCService()
                          ->TEST_get_changes_rpc_sem();
    for (int j = 0; j < capacity; ++j) {
      semaphore.Acquire();
    }
    semaphores.push_back(&semaphore);
  }

  const auto failures = PollerMetric(METRIC_cdc_table_poller_poll_failure_count);
  ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
  // Well within cdc_read_rpc_timeout_ms, the deadline of the retries.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 1);
  ASSERT_EQ(PollerMetric(METRIC_cdc_table_poller_poll_failure_count), failures);

  release();
  ASSERT_OK(WaitForChanges(conn, 2));
  ASSERT_EQ(PollerMetric(METRIC_cdc_table_poller_poll_failure_count), failures);
}

// A cdc_state write that cannot reach a majority ends at the deadline it is given, such as the
// deadline of the GetChanges that writes its checkpoint, and not at the session's timeout. A local
// GetChanges holds a poller thread until it ends.
TEST_F(CDCSDKCdcTablePollerTest, CdcStateWriteEndsAtDeadline) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto stream_id = ASSERT_RESULT(CreateSlot());
  const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));

  auto cdc_state_table = MakeCDCStateTable(test_client());
  CDCStateTableEntry entry(tablet_ids[0], stream_id);
  entry.active_time = GetCurrentTimeMicros();
  ASSERT_OK(cdc_state_table.UpdateEntries({entry}));

  const auto timeout = 2s;
  const auto slack = 3s * kTimeMultiplier;
  // Otherwise the session would end the write in time without the deadline.
  ASSERT_GT(test_client()->default_rpc_timeout(), MonoDelta(timeout + slack));

  // Each cdc_state tablet has a replica on each of the three tservers.
  test_cluster()->mini_tablet_server(1)->Shutdown();
  test_cluster()->mini_tablet_server(2)->Shutdown();
  entry.active_time = GetCurrentTimeMicros();
  const auto start = CoarseMonoClock::now();
  const auto status = cdc_state_table.UpdateEntries({entry}, false, {}, start + timeout);
  const auto elapsed = CoarseMonoClock::now() - start;
  ASSERT_TRUE(status.IsTimedOut()) << status;
  ASSERT_LT(elapsed, timeout + slack);
}

// With one of the cdc_table_poller_* flags off, or all of them, the pollers write every change
// once, through a tablet split and a table added to the publication, and no change shows up below
// a CDC safe time that was handed out. The counter of a flag that is off does not move.
class CDCSDKCdcTablePollerFlagOffTest : public CDCSDKCdcTablePollerTest,
                                        public testing::WithParamInterface<std::string> {
 public:
  void SetUp() override {
    CDCSDKCdcTablePollerTest::SetUp();
    // The flags not under test are on, whatever the run's defaults are.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_poller_local_get_changes) =
        !Off("local_get_changes");
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_poller_skip_empty_apply) =
        !Off("skip_empty_apply");
  }

  bool Off(const std::string& flag) { return GetParam() == flag || GetParam() == "all"; }

  void CheckMetric(const std::string& flag, CounterPrototype& metric) {
    if (Off(flag)) {
      ASSERT_EQ(PollerMetric(metric), 0) << flag;
    } else {
      ASSERT_GT(PollerMetric(metric), 0) << flag;
    }
  }
};

INSTANTIATE_TEST_CASE_P(
    Flag, CDCSDKCdcTablePollerFlagOffTest,
    ::testing::Values("local_get_changes", "skip_empty_apply", "all"),
    [](const testing::TestParamInfo<std::string>& info) { return info.param; });

TEST_P(CDCSDKCdcTablePollerFlagOffTest, ChangesAndSafeTime) {
  SetTabletSplitTestFlags();
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  ASSERT_RESULT(CreateSlot());
  ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
  const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));

  std::map<HybridTime, int64_t> changes_up_to;
  TestThreadHolder thread_holder;
  StartInserts(&thread_holder, "t1");
  StartSafeTimeSampling(&thread_holder, database_oid, &changes_up_to);
  ASSERT_OK(WaitForChanges(conn, 100));

  SplitTablet("t1", tablet_ids[0], 4);
  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));

  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(conn.Execute("INSERT INTO t2 SELECT i, 'x' FROM generate_series(1, 50) i"));
  // Idle polls of t2 once its rows are in.
  SleepFor(5s * kTimeMultiplier);

  thread_holder.Stop();
  // Every row is in by the time the CDC safe time covers it, once.
  const auto t1_rows = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t1"));
  ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, ASSERT_RESULT(TableFilter("t1")))), t1_rows);
  ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, ASSERT_RESULT(TableFilter("t2")))), 50);
  ASSERT_NO_FATALS(VerifySampledSafeTimes(conn, changes_up_to));

  ASSERT_NO_FATALS(CheckMetric("local_get_changes", METRIC_cdc_table_poller_local_get_changes));
  ASSERT_NO_FATALS(CheckMetric("skip_empty_apply", METRIC_cdc_table_poller_skipped_applies));
}

// What the output client has to see decides whether a poller can skip the apply of a response.
TEST(CdcTableOutputClientTest, NeedsApply) {
  using tserver::CdcTableOutputClient;
  const std::optional<std::unordered_set<TableId>> all;
  const std::optional<std::unordered_set<TableId>> published = std::unordered_set<TableId>{"t1"};

  auto add = [](GetChangesResponsePB& resp, RowMessage::Op op, const TableId& table_id = "") {
    auto* row = resp.add_cdc_sdk_proto_records()->mutable_row_message();
    row->set_op(op);
    row->set_table_id(table_id);
    return row;
  };

  GetChangesResponsePB resp;
  ASSERT_FALSE(CdcTableOutputClient::NeedsApply(resp, all));

  // A transaction's BEGIN and COMMIT, and the records that carry no row change, write nothing.
  add(resp, RowMessage::BEGIN);
  add(resp, RowMessage::DDL);
  add(resp, RowMessage::SAFEPOINT);
  add(resp, RowMessage::COMMIT);
  ASSERT_FALSE(CdcTableOutputClient::NeedsApply(resp, all));

  // The changes in later responses of the transaction are written with its aborted
  // subtransactions.
  GetChangesResponsePB begin_with_aborted;
  add(begin_with_aborted, RowMessage::BEGIN)->mutable_aborted_subtxns()->add_set(1);
  ASSERT_TRUE(CdcTableOutputClient::NeedsApply(begin_with_aborted, all));

  for (auto op : {RowMessage::INSERT, RowMessage::UPDATE, RowMessage::DELETE}) {
    GetChangesResponsePB change;
    add(change, op, "t2");
    ASSERT_TRUE(CdcTableOutputClient::NeedsApply(change, all)) << op;
    // A change of an unpublished table, which a colocated tablet returns, is not written.
    ASSERT_FALSE(CdcTableOutputClient::NeedsApply(change, published)) << op;
    add(change, op, "t1");
    ASSERT_TRUE(CdcTableOutputClient::NeedsApply(change, published)) << op;
  }
}

}  // namespace yb::cdc
