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

#include <future>

#include <gtest/gtest.h>

#include <boost/algorithm/string/join.hpp>

#include "yb/integration-tests/cdcsdk_ysql_test_base.h"
#include "yb/rocksdb/db.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"

#include "yb/util/atomic.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/metrics.h"
#include "yb/util/scope_exit.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/pg_mini_test_base.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

using std::string;

using namespace std::literals;

DECLARE_bool(docdb_keep_unmerged_column_tombstones_over_packed_row);
DECLARE_bool(enable_load_balancing);
DECLARE_bool(enable_wait_queues);
DECLARE_bool(pg_client_use_shared_memory);
DECLARE_bool(TEST_fail_in_apply_if_no_metadata);
DECLARE_bool(TEST_fail_perform_before_session_ops);
DECLARE_bool(TEST_running_test);
DECLARE_bool(yb_enable_read_committed_isolation);
DECLARE_bool(ysql_enable_packed_row);
DECLARE_double(TEST_transaction_ignore_applying_probability);
DECLARE_int32(replication_factor);
DECLARE_int32(rocksdb_level0_file_num_compaction_trigger);
DECLARE_int32(rocksdb_universal_compaction_min_merge_width);
DECLARE_int32(rocksdb_universal_compaction_size_ratio);
DECLARE_int32(rpc_workers_limit);
DECLARE_int32(timestamp_history_retention_interval_sec);
DECLARE_int32(txn_max_apply_batch_records);
DECLARE_int64(db_filter_block_size_bytes);
DECLARE_int64(db_write_buffer_size);
DECLARE_string(time_source);
DECLARE_uint64(rocksdb_universal_compaction_always_include_size_threshold);

METRIC_DECLARE_counter(docdb_column_tombstones_dropped_unmerged);
METRIC_DECLARE_counter(docdb_column_tombstones_kept_unmerged);

namespace yb::pgwrapper {

namespace {

Result<int64_t> SumTabletCounter(
    MiniCluster* cluster, const std::string& table_name, ListPeersFilter filter,
    const MetricPrototype& prototype) {
  int64_t sum = 0;
  for (const auto& peer : VERIFY_RESULT(ListTabletPeersForTableName(cluster, table_name, filter))) {
    const auto& entity = VERIFY_RESULT(peer->shared_tablet())->GetTabletMetricsEntity();
    if (!entity) {
      continue;
    }
    auto counter = entity->FindOrNull<Counter>(prototype);
    if (counter) {
      sum += counter->value();
    }
  }
  return sum;
}

struct ColumnTombstoneCounters {
  int64_t kept_unmerged = 0;
  int64_t dropped_unmerged = 0;
};

// Reads the leader only. Compaction runs on every replica, so summing all of them would make the
// expected delta depend on how many replicas happened to compact. Callers must therefore disable
// load balancing: a leader move between the two reads compares counters of two different peers,
// and the promoted peer may be a replica that never even received the write, so it has nothing to
// compact and its counter never moves.
Result<ColumnTombstoneCounters> GetColumnTombstoneCounters(
    MiniCluster* cluster, const std::string& table_name) {
  const auto filter = ListPeersFilter::kLeaders;
  return ColumnTombstoneCounters {
    .kept_unmerged = VERIFY_RESULT(SumTabletCounter(
        cluster, table_name, filter, METRIC_docdb_column_tombstones_kept_unmerged)),
    .dropped_unmerged = VERIFY_RESULT(SumTabletCounter(
        cluster, table_name, filter, METRIC_docdb_column_tombstones_dropped_unmerged)),
  };
}

// Tablet::CompactionHybridTimeConstraints feeds MinRunningHybridTime() to HandleOtherRange, so a
// transaction that is still running or applying pulls other_min below a column tombstone's hybrid
// time. CanHaveOtherDataBefore then becomes true and the whole keep/drop branch is skipped, which
// fails every assertion in these tests at once.
Status WaitForNoRunningTransactions(MiniCluster* cluster, const std::string& table_name) {
  for (const auto& peer : VERIFY_RESULT(ListTabletPeersForTableName(
           cluster, table_name, ListPeersFilter::kAll))) {
    auto* participant = VERIFY_RESULT(peer->shared_tablet())->transaction_participant();
    if (!participant) {
      continue;
    }
    RETURN_NOT_OK(WaitFor(
        [participant] { return participant->MinRunningHybridTime() == HybridTime::kMax; },
        30s * kTimeMultiplier, Format("No running transactions on $0", peer->tablet_id())));
  }
  return Status::OK();
}

} // namespace

class PgTxnTest : public PgMiniTestBase {
 protected:
  void AssertEffectiveIsolationLevel(PGConn* conn, const string& expected) {
    auto value_from_deprecated_guc = ASSERT_RESULT(
        conn->FetchRow<std::string>("SHOW yb_effective_transaction_isolation_level"));
    auto value_from_proc = ASSERT_RESULT(
        conn->FetchRow<std::string>("SELECT yb_get_effective_transaction_isolation_level()"));
    ASSERT_EQ(value_from_deprecated_guc, value_from_proc);
    ASSERT_EQ(value_from_deprecated_guc, expected);
  }
};

TEST_F(PgTxnTest, YB_DISABLE_TEST_IN_SANITIZERS(EmptyUpdate)) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_in_apply_if_no_metadata) = true;

  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE test (key TEXT, value TEXT, PRIMARY KEY((key) HASH))"));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("UPDATE test SET value = 'a' WHERE key = 'b'"));
  ASSERT_OK(conn.CommitTransaction());
}

TEST_F(PgTxnTest, YB_DISABLE_TEST_IN_SANITIZERS(ShowEffectiveYBIsolationLevel)) {
  auto original_read_committed_setting = FLAGS_yb_enable_read_committed_isolation;

  // Ensure the original setting is restored at the end of this scope
  auto scope_exit = ScopeExit([original_read_committed_setting]() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) =
        original_read_committed_setting;
  });

  if (FLAGS_yb_enable_read_committed_isolation) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = false;
    ASSERT_OK(RestartCluster());
  }

  auto conn = ASSERT_RESULT(Connect());
  AssertEffectiveIsolationLevel(&conn, "repeatable read");

  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL READ UNCOMMITTED"));
  AssertEffectiveIsolationLevel(&conn, "repeatable read");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL READ COMMITTED"));
  AssertEffectiveIsolationLevel(&conn, "repeatable read");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  AssertEffectiveIsolationLevel(&conn, "repeatable read");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL SERIALIZABLE"));
  AssertEffectiveIsolationLevel(&conn, "serializable");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("SET TRANSACTION ISOLATION LEVEL READ UNCOMMITTED"));
  AssertEffectiveIsolationLevel(&conn, "repeatable read");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("SET TRANSACTION ISOLATION LEVEL READ COMMITTED"));
  AssertEffectiveIsolationLevel(&conn, "repeatable read");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  AssertEffectiveIsolationLevel(&conn, "repeatable read");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("SET TRANSACTION ISOLATION LEVEL SERIALIZABLE"));
  AssertEffectiveIsolationLevel(&conn, "serializable");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = true;
  ASSERT_OK(RestartCluster());

  conn = ASSERT_RESULT(Connect());
  AssertEffectiveIsolationLevel(&conn, "read committed");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL READ UNCOMMITTED"));
  AssertEffectiveIsolationLevel(&conn, "read committed");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL READ COMMITTED"));
  AssertEffectiveIsolationLevel(&conn, "read committed");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  AssertEffectiveIsolationLevel(&conn, "repeatable read");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL SERIALIZABLE"));
  AssertEffectiveIsolationLevel(&conn, "serializable");
  ASSERT_OK(conn.Execute("ROLLBACK"));

  // TODO(read committed): test cases with "BEGIN" followed by "SET TRANSACTION ISOLATION LEVEL".
  // This can be done after #12494 is fixed.
}

class SmallRpcWorkersTest : public PgTxnTest {
 public:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rpc_workers_limit) = 32;
    PgMiniTestBase::SetUp();
  }
};

TEST_F_EX(PgTxnTest, ManyCommitsWithSmallRpcWorkers, SmallRpcWorkersTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT, PRIMARY KEY(k ASC))"));
  std::atomic<int> counter(0);
  ThreadHolder thread_holder;
  for ([[maybe_unused]] auto _  : std::views::iota(0, FLAGS_rpc_workers_limit * 2)) {
    thread_holder.AddThread([this, &stop_flag = thread_holder.stop_flag(), &counter]() {
      auto conn = ASSERT_RESULT(Connect());
      while (!stop_flag) {
        ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
        ASSERT_OK(conn.ExecuteFormat("INSERT INTO t VALUES($0)", ++counter));
        std::this_thread::sleep_until(NextDiscreteTimePoint(500ms));
        ASSERT_OK(conn.CommitTransaction());
      }
    });
  }
  thread_holder.WaitAndStop(5s);
  ASSERT_GT(counter, FLAGS_rpc_workers_limit);
}

struct Configuration {
  std::optional<size_t> num_tservers = std::nullopt;
  std::optional<bool> enable_read_committed = std::nullopt;
  std::optional<bool> client_use_shared_memory = std::nullopt;
};

template<class T>
std::optional<T> Merge(const std::optional<T>& o1, const std::optional<T>& o2) {
  return o2.has_value() ? o2 : o1;
}

Configuration Merge(const Configuration& c1, const Configuration& c2) {
  return {
      .num_tservers = Merge(c1.num_tservers, c2.num_tservers),
      .enable_read_committed = Merge(c1.enable_read_committed, c2.enable_read_committed),
      .client_use_shared_memory = Merge(c1.client_use_shared_memory, c2.client_use_shared_memory)};
}

template<class T>
void UpdateFlag(T& flag, const std::optional<T>& value) {
  if (value) {
    ANNOTATE_UNPROTECTED_WRITE(flag) = *value;
  }
}

template<const Configuration& Config>
class ConfigurableTest : public PgMiniTestBase {
 public:
  size_t NumTabletServers() override {
    return Config.num_tservers ? *Config.num_tservers : PgMiniTestBase::NumTabletServers();
  }

  void SetUp() override {
    UpdateFlag(FLAGS_yb_enable_read_committed_isolation, Config.enable_read_committed);
    UpdateFlag(FLAGS_pg_client_use_shared_memory, Config.client_use_shared_memory);
    PgMiniTestBase::SetUp();
  }
};

const Configuration kRF1Config = { .num_tservers = 1 };

using PgTxnRF1Test = ConfigurableTest<kRF1Config>;

TEST_F_EX(PgTxnTest, SelectRF1ReadOnlyDeferred, PgTxnRF1Test) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE test (key INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1)"));
  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL SERIALIZABLE, READ ONLY, DEFERRABLE"));
  auto res = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT * FROM test"));
  ASSERT_EQ(res, 1);
  ASSERT_OK(conn.Execute("COMMIT"));
}

class PgTxnTestFailOnConflict : public PgTxnTest {
 protected:
  void SetUp() override {
    // This test depends on fail-on-conflict concurrency control to perform its validation.
    // TODO(wait-queues): https://github.com/yugabyte/yugabyte-db/issues/17871
    EnableFailOnConflict();
    PgTxnTest::SetUp();
  }
};

TEST_F_EX(PgTxnTest, SerializableReadWriteConflicts, PgTxnTestFailOnConflict) {
  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());
  constexpr double kPriorityBound = 0.5;

  ASSERT_OK(conn1.ExecuteFormat("SET yb_transaction_priority_lower_bound = $0", kPriorityBound));
  ASSERT_OK(conn1.Execute("CREATE TABLE test (key INT, value INT, PRIMARY KEY((key) HASH))"));
  ASSERT_OK(conn1.Execute("CREATE INDEX idx ON test (value)"));
  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
  ASSERT_OK(conn1.Execute("INSERT INTO test VALUES (1, 1)"));
  ASSERT_OK(conn2.ExecuteFormat("SET yb_transaction_priority_upper_bound = $0", kPriorityBound));
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
  ASSERT_NOK(conn2.Fetch("SELECT key FROM test WHERE value = 1"));
  ASSERT_OK(conn1.Execute("COMMIT"));
}

// Test concurrently insert increasing values, and in parallel perform read of several recent
// values.
// Checking that reads could be serialized.
TEST_F(PgTxnTest, ReadRecentSet) {
  auto conn = ASSERT_RESULT(Connect());
  constexpr int kWriters = 16;
  constexpr int kReaders = 16;
  constexpr int kReadLength = 32;

  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key INT, value INT, PRIMARY KEY((key) HASH)) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute(
      "CREATE INDEX idx ON test (value) SPLIT INTO 2 TABLETS"));
  TestThreadHolder thread_holder;
  std::atomic<int> value(0);
  for (int i = 0; i != kWriters; ++i) {
    thread_holder.AddThreadFunctor(
        [this, &stop = thread_holder.stop_flag(), &value] {
      auto connection = ASSERT_RESULT(Connect());
      while (!stop.load()) {
        int cur = value.fetch_add(1);
        ASSERT_OK(connection.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
        auto status = connection.ExecuteFormat("INSERT INTO test VALUES ($0, $0)", cur);
        if (status.ok()) {
          status = connection.CommitTransaction();
        }
        if (!status.ok()) {
          ASSERT_OK(connection.RollbackTransaction());
        }
      }
    });
  }
  std::mutex reads_mutex;
  struct Read {
    int read_min;
    uint64_t mask;

    static std::string ValuesToString(int read_min, uint64_t mask) {
      auto v = read_min;
      auto m = mask;
      std::vector<int> values;
      while (m) {
        if (m & 1ULL) {
          values.push_back(v);
        }
        ++v;
        m >>= 1ULL;
      }

      return AsString(values);
    }

    std::string ToString() const {
      return Format("{ read range: $0-$1 values: $2 }",
                    read_min, read_min + kReadLength - 1, ValuesToString(read_min, mask));
    }
  };
  std::vector<Read> reads;
  for (int i = 0; i != kReaders; ++i) {
    thread_holder.AddThreadFunctor(
        [this, &stop = thread_holder.stop_flag(), &value, &reads, &reads_mutex] {
      auto connection = ASSERT_RESULT(Connect());
      char str_buffer[0x200];
      while (!stop.load()) {
        const auto read_min = std::max(value.load() - kReadLength, 0);
        char* p = str_buffer;
        for (auto v = read_min; v != read_min + kReadLength; ++v) {
          if (p != str_buffer) {
            *p++ = ',';
          }
          p = FastInt64ToBufferLeft(v, p);
        }
        ASSERT_OK(connection.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
        auto values_res = connection.FetchRows<int32_t>(
            Format("SELECT value FROM test WHERE value in ($0)", str_buffer));
        if (!values_res.ok()) {
          ASSERT_OK(connection.RollbackTransaction());
          continue;
        }
        auto status = connection.CommitTransaction();
        if (!status.ok()) {
          ASSERT_OK(connection.RollbackTransaction());
          continue;
        }
        uint64_t mask = 0;
        for (const auto& value : *values_res) {
          mask |= 1ULL << (value - read_min);
        }
        std::lock_guard lock(reads_mutex);
        Read new_read{read_min, mask};
        reads.erase(std::remove_if(reads.begin(), reads.end(),
            [&new_read, &stop](const auto& old_read) {
          int read_min_delta = new_read.read_min - old_read.read_min;
          // Existing read is too old, remove it.
          if (read_min_delta >= 64) {
            return true;
          }
          // New read is too old, cannot check it.
          if (read_min_delta <= -64) {
            return false;
          }
          constexpr auto kFullMask = (1ULL << kReadLength) - 1ULL;
          // Extract only numbers that belong to both reads.
          uint64_t lmask, rmask;
          if (read_min_delta >= 0) {
            lmask = new_read.mask & (kFullMask >> read_min_delta);
            rmask = (old_read.mask >> read_min_delta) & kFullMask;
          } else {
            lmask = (new_read.mask >> -read_min_delta) & kFullMask;
            rmask = old_read.mask & (kFullMask >> -read_min_delta);
          }
          // Check that one set is subset of another subset.
          // I.e. only one set is allowed to have elements that is not contained in another set.
          if ((lmask | rmask) != std::max(lmask, rmask)) {
            const auto read = std::max(old_read.read_min, new_read.read_min);
            ADD_FAILURE() << "R1: " << old_read.ToString() << "\nR2: " << new_read.ToString()
                          << "\nR1-R2: " << Read::ValuesToString(read, rmask ^ (lmask & rmask))
                          << ", R2-R1: " << Read::ValuesToString(read, lmask ^ (lmask & rmask));
            stop.store(true);
          }
          return false;
        }), reads.end());
        reads.push_back(new_read);
      }
    });
  }

  thread_holder.WaitAndStop(30s);
}

// This test ensures that concurrent SELECT...FOR UPDATE queries to the same row perform conflict
// resolution and intent writes in serial with each other. It does this by setting a sync point in
// the write path code immediately after in-memory locks are acquired, which depends on a sync point
// in the test which is only hit after the test thread has spawned multiple concurrent queries and
// slept. In the time the test thread is sleeping, we expect the following sequence of events:
// 1. One of the postgres sessions successfully acquires the locks, and is hanging on the sync point
// 2. All other sessions are now blocked on the lock acquisition
// 3. The test thread sleeps
// 4. While the test thread is sleeping, some number of the sessions time out, returning error
// 5. Test thread wakes up and hits the sync point, thereby releasing the first session that was
//    waiting there with the locks.
// 6. Among those which did not timeout, they should now perform conflict resolution in serial.
//    These sessions will either
//      (1) succeed and abort any txns which have written intents
//      -or-
//      (2) fail and return error status
// 7. At the end of this, exactly one session should have successfully committed.
//
// If multiple sessions are allowed to acquire the same in-memory locks, then we will likely see
// more than one of them succeed, as they will perform conflict resolution concurrently and not see
// each others intents. This test therefore ensures with high likelihood that the in-memory locking
// is working correctly for SELECT...FOR UPDATE queries.
//
// Important note -- sync point only works in debug mode. Non-debug test runs may not catch these
// issues as reliably.
TEST_F_EX(PgTxnTest, SelectForUpdateExclusiveRead, PgTxnTestFailOnConflict) {
  // Note -- we disable wait-on-conflict behavior here because this regression test is specifically
  // targeting a bug in fail-on-conflict behavior.
  constexpr int kNumThreads = 10;
  constexpr int kNumSleepSeconds = 1;
  TestThreadHolder thread_holder;

  auto setup_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(setup_conn.Execute("CREATE TABLE test (key INT NOT NULL PRIMARY KEY, value INT)"));
  ASSERT_OK(setup_conn.Execute("INSERT INTO test SELECT generate_series(1, 5), 0"));

  // Ensure that any request threads which are allowed to acquire a lock on the row read below wait
  // until the SleepFor duration specified at this test's sync point to create the opportunity for
  // a race.
#ifndef NDEBUG
  SyncPoint::GetInstance()->LoadDependency({{
    "PgTxnTest::SelectForUpdateExclusiveRead::SelectComplete",
    "WriteQuery::DoExecute::PreparedDocWriteOps"
  }});
  SyncPoint::GetInstance()->EnableProcessing();
#endif // NDEBUG

  bool read_succeeded[kNumThreads] {};
  std::vector<PGConn> conns;
  // Each thread holds a reference to its element of conns, so conns must not reallocate while the
  // later connections are added.
  conns.reserve(kNumThreads);

  for (int thread_idx = 0; thread_idx < kNumThreads; ++thread_idx) {
    conns.emplace_back(ASSERT_RESULT(Connect()));
    thread_holder.AddThreadFunctor([thread_idx, &read_succeeded, &conns] {
      auto& conn = conns[thread_idx];
      ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));

      // Each thread will try to acquire an exclusive lock on the same row. Only one thread should
      // be able to acquire it at a given time. If the code being tested has the correct behavior,
      // then we should expect one RPC thread to hold the lock for 10s while the others wait for
      // the sync point in this test to be hit. Then, each RPC thread should proceed in serial after
      // that, acquiring the lock and resolving conflicts.
      auto res = conn.FetchRow<int32_t>("SELECT value FROM test WHERE key=1 FOR UPDATE");

      read_succeeded[thread_idx] = res.ok();
      LOG(INFO) << "Thread read " << thread_idx << (res.ok() ? " succeeded" : " failed");
    });
  }

  SleepFor(1s * kNumSleepSeconds * kTimeMultiplier);
  TEST_SYNC_POINT("PgTxnTest::SelectForUpdateExclusiveRead::SelectComplete");

  thread_holder.WaitAndStop(1s * kNumSleepSeconds * kTimeMultiplier);

#ifndef NDEBUG
  SyncPoint::GetInstance()->DisableProcessing();
  SyncPoint::GetInstance()->ClearTrace();
#endif // NDEBUG

  bool found_success = false;
  for (int thread_idx = 0; thread_idx < kNumThreads; ++thread_idx) {
    // It's possible that two threads had a successful SELECT...FOR UPDATE if a later one was
    // assigned higher priority. However, in that case, the earlier thread should not commit. In
    // general, only one thread should have a successful read and a successful commit.
    if (read_succeeded[thread_idx] && conns[thread_idx].CommitTransaction().ok()) {
      LOG(INFO) << "Read succeeded on thread_idx " << thread_idx;
      EXPECT_FALSE(found_success)
          << "Found more than one thread with successful concurrent exclusive read.";
      found_success = true;
    }
  }
  // We expect one of the threads to have succeeded.
  EXPECT_TRUE(found_success);

  // Once the successful thread commits, we should be free to read the same row without conflict.
  EXPECT_OK(setup_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  EXPECT_OK(setup_conn.Fetch("SELECT * FROM test WHERE key=1 FOR UPDATE"));
  EXPECT_OK(setup_conn.CommitTransaction());
}

const auto kReadCommittedConfig = Merge(kRF1Config, { .enable_read_committed = true });

using PgReadCommittedTxnTest = ConfigurableTest<kReadCommittedConfig>;

// The test check that read committed transaction detects conflict while reading at multiple
// timestamps. The UPDATE statement and nested function slow_down uses different read timestamps.
// And the UPDATE statement are able to detect conflict when nested function returns control.
TEST_F_EX(PgTxnTest, ReadAtMultipleTimestampsWithConflict, PgReadCommittedTxnTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT, v INT, PRIMARY KEY(k ASC))"));
  ASSERT_OK(conn.Execute("CREATE TABLE aux_t (k INT, v INT, PRIMARY KEY(k ASC))"));
  ASSERT_OK(conn.Execute("INSERT INTO aux_t VALUES(1, 1)"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION slow_down(n INT) RETURNS INT AS '"
      "  DECLARE"
      "    vvv INT;"
      "  BEGIN "
      "    PERFORM pg_sleep(1);"
      "    SELECT v FROM aux_t WHERE k = 1 INTO vvv;"
      "    RETURN n + vvv / vvv - 1;"
      "  END;' language plpgsql"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES(1, 1), (2, 2), (3, 3), (4, 4), (5, 5)"));
  {
    CountDownLatch latch(1);
    auto aux_conn = ASSERT_RESULT(SetDefaultTransactionIsolation(
        Connect(), IsolationLevel::READ_COMMITTED));
    TestThreadHolder holder;
    holder.AddThreadFunctor([&aux_conn, &latch]{
        latch.CountDown();
        ASSERT_OK(aux_conn.Execute("UPDATE t SET v = v + 10 WHERE slow_down(k) = k"));
    });
    latch.Wait();
    SleepFor(NonTsanVsTsan(2s, 4s));
    ASSERT_OK(conn.Execute("UPDATE t SET v = v + 1000 WHERE k = 5"));
  }
  auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>("SELECT * FROM t")));
  ASSERT_EQ(rows, (decltype(rows){{1, 11}, {2, 12}, {3, 13}, {4, 14}, {5, 1015}}));
}

// The test check that statement in read committed transaction may use different read timestamps.
// In current test statement initiate the read and when perform a long sleep. After some delay
// another transaction updates all records in the table. Statement continues reading from the table
// and returns data prior to modification.
// Note: There is no read restart after the data modification, because modification is performed
// after delay and DB can detect that it was performed after the read start.
TEST_F_EX(PgTxnTest, ReadAtMultipleTimestamps, PgReadCommittedTxnTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET yb_fetch_row_limit = 1"));
  ASSERT_OK(conn.Execute("CREATE TABLE t (pk INT, v INT, PRIMARY KEY(pk ASC))"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION fresh_v(k INT) RETURNS INT AS '"
      "  DECLARE"
      "    v INT;"
      "  BEGIN "
      "    SELECT t.v FROM t WHERE t.pk = k INTO v;"
      "    RETURN v;"
      "  END;' language plpgsql"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION same_value_with_sleep(k INT) RETURNS INT AS '"
      "  DECLARE"
      "    v INT;"
      "  BEGIN "
      "    IF k = 1 THEN "
      "      PERFORM pg_sleep(10); "
      "      v := fresh_v(k); "
      "      IF v <> 1010 THEN "
      "        RAISE EXCEPTION ''Bad value %'', v; "
      "      END IF;"
      "    END IF;"
      "    RETURN k;"
      "  END;' language plpgsql"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION same_value(k INT) RETURNS INT AS 'BEGIN RETURN k; END;' language plpgsql"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i, i * 10 FROM generate_series(1, 10) AS i"));
  {
    CountDownLatch latch(2);
    auto aux_conn = ASSERT_RESULT(SetDefaultTransactionIsolation(
        Connect(), IsolationLevel::READ_COMMITTED));
    TestThreadHolder holder;
    holder.AddThreadFunctor([&aux_conn, &latch]{
        latch.CountDown();
        latch.Wait();
        SleepFor(NonTsanVsTsan(2s, 4s));
        ASSERT_OK(aux_conn.Execute("UPDATE t SET v = v + 1000"));
    });
    latch.CountDown();
    latch.Wait();
    auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t, int32_t, int32_t>(
        "SELECT t_1.pk, t_1.v, t_2.v, fresh_v(t_1.pk)"
        "  FROM t AS t_1 INNER JOIN t AS t_2 ON (t_1.pk = same_value(t_2.pk))"
        "  WHERE t_1.pk = same_value_with_sleep(t_1.pk)"
        "  ORDER BY t_1.pk")));
    // Check that only last column (i.e. fresh_v(t_1.pk)) reads data with modification
    ASSERT_EQ(
        rows,
        (decltype(rows){
            {1, 10, 10, 1010},
            {2, 20, 20, 1020},
            {3, 30, 30, 1030},
            {4, 40, 40, 1040},
            {5, 50, 50, 1050},
            {6, 60, 60, 1060},
            {7, 70, 70, 1070},
            {8, 80, 80, 1080},
            {9, 90, 90, 1090},
            {10, 100, 100, 1100}}));
  }
}

// Test that in READ COMMITTED isolation level, a transaction executing
// a large number of statements (in the order of a few hundred thousand)
// does not crash at transaction COMMIT time.
// See issue https://github.com/yugabyte/yugabyte-db/issues/23742
// Before the fix to 23742, a large number of statements
// in a transaction running in READ COMMITTED isolation level
// will lead to error "Thread stack size exceeded due to excessive recursion" and
// result in a SIGSEGV crashing the backend process.

TEST_F_EX(
    PgTxnTest, YB_DISABLE_TEST_IN_SANITIZERS(LargeNumberOfStatements), PgReadCommittedTxnTest) {
  auto conn = ASSERT_RESULT(Connect());
  constexpr size_t kPayloadBytes = 1024;
  ASSERT_OK(conn.Execute("CREATE TABLE tt_test (id INT PRIMARY KEY, val TEXT)"));
  ASSERT_OK(conn.Execute("CREATE TABLE tt_insert_log (id INT PRIMARY KEY, val TEXT)"));
  ASSERT_OK(conn.Execute(R"(
    CREATE FUNCTION tt_write_large_insert() RETURNS trigger LANGUAGE plpgsql AS $$
    BEGIN
      INSERT INTO tt_insert_log SELECT id, val FROM new_table;
      RETURN NULL;
    END;
    $$;
  )"));

  // The AFTER INSERT trigger below allocates AfterTriggersTableData
  // in CurTransactionContext in the function GetAfterTriggersTableData
  // in trigger.c. This allocation in CurTransactionContext ensures
  // that in AtSubCommit_Memory() in xact.c, the function does not
  // MemoryContextDelete the CurTransactionContext trivially because
  // it is empty. We need non empty CurTransactionContext for each
  // internal savepoint created for each statement in a READ COMMITTED
  // transaction in order to reproduce the backend crash due to
  // stack overflow.
  ASSERT_OK(conn.Execute(R"(
    CREATE TRIGGER tt_test_ins AFTER INSERT ON tt_test
      REFERENCING NEW TABLE AS new_table
      FOR EACH STATEMENT EXECUTE FUNCTION tt_write_large_insert()
  )"));
  const auto insert_query_template =
      Format("INSERT INTO tt_test VALUES ($$0, repeat('x', $0))", kPayloadBytes);
  // In order to reproduce the stack overflow we need num_stms to be
  // about 385000. To avoid test timeouts, we use a smaller number of statements.
  uint32_t num_stms = 10000;
  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL READ COMMITTED"));
  for (uint32_t idx = 0; idx < num_stms; ++idx) {
    ASSERT_OK(conn.ExecuteFormat(insert_query_template, idx));
  }
  ASSERT_OK(conn.Execute("COMMIT"));
}

TEST_F(PgTxnTest, MultiInsertUpdate) {
  constexpr int kBig = 100000000;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE test (id INT PRIMARY KEY, value INT)"));
  TestThreadHolder thread_holder;
  // Use the same type as key/value in the table.
  std::atomic<int> counter = 0;
  for (int i = 0; i != 8; ++i) {
    thread_holder.AddThreadFunctor(
        [this, &stop_flag = thread_holder.stop_flag(), &counter] {
      auto conn = ASSERT_RESULT(Connect());
      std::vector<int> values(5);
      while (!stop_flag.load()) {
        std::generate(values.begin(), values.end(), [&counter]() {return ++counter; });
        ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
        for (auto value : values) {
          ASSERT_OK(conn.ExecuteFormat(
              "INSERT INTO test VALUES ($0, $1)", value, value + kBig));
        }
        ASSERT_OK(conn.CommitTransaction());
        ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
        for (auto value : values) {
          ASSERT_OK(conn.ExecuteFormat(
              "UPDATE test SET value = $0 WHERE id = $0", value));
        }
        ASSERT_OK(conn.CommitTransaction());
      }
    });
  }
  thread_holder.WaitAndStop(3s);

  auto res = ASSERT_RESULT((conn.FetchRows<int, int>("SELECT * FROM test ORDER BY id")));
  ASSERT_EQ(res.size(), counter.load());
  int i = 0;
  for (auto [key, value] : res) {
    ++i;
    ASSERT_EQ(i, key);
    ASSERT_EQ(i, value);
  }
}

TEST_F(PgTxnTest, CleanupIntentsDuringShutdown) {
  constexpr int kNumRows = 256;
  constexpr int64_t kExpectedSum = (kNumRows + 1) * kNumRows / 2;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE test (id INT PRIMARY KEY, value INT)"));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO test SELECT generate_series(1, $0), 0", kNumRows));

  auto tablets = ASSERT_RESULT(ListTabletsForTableName(cluster_.get(), "test"));
  for (const auto& tablet : tablets) {
    tablet->TEST_SleepBeforeApplyIntents(1s * kTimeMultiplier);
    tablet->TEST_SleepBeforeDeleteIntentsFile(1s * kTimeMultiplier);
  }

  ASSERT_OK(conn.CommitTransaction());
  auto sum = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT SUM(id) FROM test"));
  ASSERT_EQ(sum, kExpectedSum);
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync, tablet::FlushFlags::kAllDbs));
  DisableFlushOnShutdown(*cluster_, true);
  ASSERT_OK(RestartCluster());
  conn = ASSERT_RESULT(Connect());
  sum = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT SUM(id) FROM test"));
  ASSERT_EQ(sum, kExpectedSum);
}

// A large transaction is applied in several batches bounded by txn_max_apply_batch_records. The
// first batch is applied synchronously during replicated apply, the rest by the async apply task.
// This test flushes the regular DB after the first batch (so the persisted apply state points past
// the first batch), lets the transaction apply fully, then flushes only the intents DB. After a
// restart that skips the flush-on-shutdown, the records applied in the later batches live only in
// the (lost) regular DB memtable while their intents are already gone, so they must still be
// recoverable. All inserted records must be present.
TEST_F_EX(PgTxnTest, ApplyLargeTransactionPartialFlush, PgTxnRF1Test) {
  constexpr int kBatchRecords = 100;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) = kBatchRecords;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;

  constexpr int kNumRows = kBatchRecords * 3 / 2;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (id INT PRIMARY KEY, value INT) SPLIT INTO 1 TABLETS"));

  // Block the apply task right before it applies the second batch. By the time the task loop is
  // reached, the first batch has already been applied synchronously to the regular DB memtable.
  SyncPointScope sync_point;
  sync_point->SetCallBack(
      "ApplyIntentsTask::Run:Loop", [this](void*) {
    ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync, tablet::FlushFlags::kRegular));
  });
  sync_point->EnableProcessing();

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO test SELECT generate_series(1, $0), 0", kNumRows));
  ASSERT_OK(conn.CommitTransaction());

  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  // Flush only the intents DB; records applied after the regular flush stay in the regular DB
  // memtable.
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync, tablet::FlushFlags::kIntents));

  DisableFlushOnShutdown(*cluster_, true);
  ASSERT_OK(RestartCluster());

  conn = ASSERT_RESULT(Connect());
  auto count = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test"));
  ASSERT_EQ(count, kNumRows);
}

TEST_F(PgTxnTest, FlushLargeTransaction) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) = 14;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_filter_block_size_bytes) = 1_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_write_buffer_size) = 128_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = 2;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_universal_compaction_size_ratio) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_universal_compaction_always_include_size_threshold) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_universal_compaction_min_merge_width) = 2;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  constexpr auto kTxnRows = 15;
  constexpr auto kValueLen = 16_KB;
  constexpr auto kExtraRows = 1;
  constexpr auto kExtraValueLen = 16_KB;

  auto random_string_expr = Format(
      "array_to_string(ARRAY("
          "SELECT chr((97 + round(random() * 25))::INT) FROM generate_series(1, $0)), '')",
      kValueLen);

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (id INT PRIMARY KEY, value TEXT) SPLIT INTO 1 TABLETS"));

  // The memtable holding the first apply batch is flushed only once its op is durable in the WAL.
  // Make it durable before the next batch switches the memtable, otherwise a later flush could
  // write both memtables into one SST file.
  {
    auto peers = ASSERT_RESULT(ListTabletsForTableName(cluster_.get(), "test"));
    SyncPointScope sync_point;
    sync_point->SetCallBack("ApplyIntentsTask::Run:Loop", [peers](void*) {
      for (const auto& peer : peers) {
        auto frontier = peer->regular_db()->GetMutableMemTableFrontier(
            storage::UpdateUserValueType::kLargest, rocksdb::IncludeMemTableWithoutEntries::kFalse);
        if (frontier) {
          peer->WaitWalDurable(down_cast<docdb::ConsensusFrontier&>(*frontier).op_id());
        }
      }
    });
    sync_point->EnableProcessing();

    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO test SELECT generate_series(1, $0), $1", kTxnRows, random_string_expr));
    ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  }
  // At this point we should have single SST file with primary_schema_version 0
  // (before fix for GHI #25106 primary_schema_version was empty).

  // This flush is not necessary to reproduce the bug, but there is some logic to check
  // that test itself is not broken and verifies desired behaviour.
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync, tablet::FlushFlags::kRegular));

  auto tablets = ASSERT_RESULT(ListTabletsForTableName(
      cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(tablets.size(), 1);
  auto leader = tablets[0];
  std::set<uint64_t> name_ids;
  auto two_files_waiter = [leader, &name_ids]() -> Result<bool> {
    auto files = leader->doc_db().regular->GetLiveFilesMetaData();
    LOG(INFO) << leader->LogPrefix() << "Files: " << AsString(files);
    if (files.size() != 2) {
      return false;
    }
    name_ids.clear();
    for (const auto& file : files) {
      name_ids.insert(file.name_id);
    }
    return true;
  };
  ASSERT_OK(WaitFor(two_files_waiter, 10s, "Wait for second SST file to flush"));
  ASSERT_OK(conn.Execute("ALTER TABLE test ADD COLUMN v2 TEXT"));

  for (int i = kTxnRows; i++ <= kTxnRows + kExtraRows; ++i) {
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO test VALUES($0, '$1', '$1')", i, RandomHumanReadableString(kExtraValueLen)));
    ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
    ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync, tablet::FlushFlags::kRegular));
  }

  auto old_name_ids = name_ids;
  // This logic ensures the tserver's behavior remains unchanged and validates that the test
  // still confirms the expected functionality.
  ASSERT_OK(WaitFor(two_files_waiter, 10s, "Wait for compaction"));
  // Check that the first file (before fix w/o primary_schema_version) still there.
  ASSERT_EQ(*old_name_ids.begin(), *name_ids.begin());
  // Check that other files were compacted.
  // Since we have 0 retention, this file will contain only rows with most recent schema version.
  ASSERT_NE(*(++old_name_ids.begin()), *(++name_ids.begin()));

  auto res = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT SUM(LENGTH(value)) FROM test"));
  ASSERT_EQ(res, kValueLen * kTxnRows + kExtraValueLen * kExtraRows);
}

const auto kReadCommittedClientWithoutSharedMemoryConfig =
    Merge(kReadCommittedConfig, { .client_use_shared_memory = false });

// The test checks absence of error in case of using user defined function as a filter.
TEST_F_EX(
    PgTxnTest, ReadCommitedFilterFunction,
    ConfigurableTest<kReadCommittedClientWithoutSharedMemoryConfig>) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET yb_fetch_row_limit = 1"));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT, v INT, PRIMARY KEY(k ASC))"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION fetch_limited_v(key INT, l INT) RETURNS INT AS '"
      "  DECLARE"
      "    v INT;"
      "  BEGIN "
      "    SELECT t.v FROM t WHERE t.k = key AND t.v < l INTO v;"
      "    RETURN v;"
      "  END;' language plpgsql"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i, i FROM generate_series(1, 10) AS i"));
  for (size_t i = 0; i < 200; ++i) {
    const auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>(
        "SELECT * FROM t WHERE k = fetch_limited_v(k, 6) ORDER BY k")));
    ASSERT_EQ(rows, (decltype(rows){{1, 1}, {2, 2}, {3, 3}, {4, 4}, {5, 5}}));
  }
}

TEST_F(PgTxnTest, RepackWithDelayedApplyAfter) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transaction_ignore_applying_probability) = 1.0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  // A load balancer stepdown leaves the tablet without a ready leader, so the DocDB dump below
  // would silently come back empty.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key INT, value INT, PRIMARY KEY((key) HASH)) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1, 1)"));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (2, 2)"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  ASSERT_OK(conn.Execute("UPDATE test SET value = 3 WHERE key = 2"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("UPDATE test SET value = 2 WHERE key = 1"));
  ASSERT_OK(conn.CommitTransaction());

  ASSERT_OK(conn.Execute("UPDATE test SET value = 3 WHERE key = 1"));
  ASSERT_OK(cluster_->CompactTablets(docdb::SkipFlush::kFalse));

  auto records = ASSERT_RESULT(DumpTableLeadersDocDB(cluster_.get(), "test"));
  auto column_id = kFirstColumnIdRep + 1;
  ASSERT_EQ(
      records,
      Format("SubDocKey(DocKey(0x1210, [1], []), []) -> { $0: 1 }\n"
             "SubDocKey(DocKey(0x1210, [1], []), [ColumnId($0)]) -> 3\n"
             "SubDocKey(DocKey(0xc0c4, [2], []), []) -> { $0: 3 }", column_id));

  auto res = ASSERT_RESULT(conn.FetchAllAsString("SELECT * FROM test ORDER BY key"));
  ASSERT_EQ(res, "1, 3; 2, 3");
}

TEST_F(PgTxnTest, RepackWithDelayedApplyBefore) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transaction_ignore_applying_probability) = 1.0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  // Disable automatic compactions: this test must keep the SST file containing the original
  // packed row + value="2" out of the compacted range. Driving compaction manually ensures the
  // packed row is processed as an "other range" before the input, exercising the safe-interval
  // logic deterministically (relying on universal-compaction file selection is too fragile).
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;
  // Pin the tablet leader: leader changes mid-test would cause flushes to land on different
  // leaders, producing fewer files than expected on the leader we inspect.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key INT, value TEXT, temp INT, PRIMARY KEY((key) HASH)) "
          "SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (2, '1')"));
  ASSERT_OK(conn.CommitTransaction());

  ASSERT_OK(conn.Execute("ALTER TABLE test DROP COLUMN temp"));

  ASSERT_OK(conn.Execute("UPDATE test SET value = '2' WHERE key = 2"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (3, 2)"));
  ASSERT_OK(conn.Execute("UPDATE test SET value = '3' WHERE key = 3"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transaction_ignore_applying_probability) = 0.0;
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  ASSERT_OK(conn.Execute("UPDATE test SET value = '3' WHERE key = 2"));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1, '1')"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  // Compact every file except the oldest one (the one with the packed row + value="2"). The
  // remaining file's range becomes a "before" other-range during compaction, which is exactly the
  // scenario this test is designed to cover.
  auto peers = ASSERT_RESULT(ListTabletPeersForTableName(
      cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);
  auto tablet = ASSERT_RESULT(peers.front()->shared_tablet());
  auto* db = tablet->doc_db().regular;
  auto files = db->GetLiveFilesMetaData();
  ASSERT_EQ(files.size(), 3);
  std::ranges::sort(files, {}, [](const auto& file) { return file.smallest.seqno; });
  std::vector<std::string> input_files;
  for (size_t i = 1; i < files.size(); ++i) {
    input_files.push_back(files[i].Name());
  }
  ASSERT_OK(db->CompactFiles(rocksdb::CompactionOptions(), input_files, /* output_level= */ 0));

  auto res = ASSERT_RESULT(conn.FetchAllAsString(
      "SELECT * FROM test WHERE key < 10 ORDER BY key"));
  ASSERT_EQ(res, "1, 1; 2, 3; 3, 3");

  auto records = ASSERT_RESULT(DumpTableLeadersDocDBToVector(cluster_.get(), "test"));
  std::erase_if(records, [](const auto& record) {
    return !record.starts_with("SubDocKey(DocKey(0x1210") &&
           !record.starts_with("SubDocKey(DocKey(0xc0c4") &&
           !record.starts_with("SubDocKey(DocKey(0xfca0");
  });
  auto column_id = kFirstColumnIdRep + 1;
  ASSERT_EQ(
      boost::algorithm::join(records, "\n"),
      Format("SubDocKey(DocKey(0x1210, [1], []), []) -> { $0: \"1\" }\n"
             "SubDocKey(DocKey(0xc0c4, [2], []), []) -> { $0: \"1\" }\n"
             "SubDocKey(DocKey(0xc0c4, [2], []), [ColumnId($0)]) -> \"3\"\n"
             "SubDocKey(DocKey(0xc0c4, [2], []), [ColumnId($0)]) -> \"2\"\n"
             "SubDocKey(DocKey(0xfca0, [3], []), []) -> { $0: \"3\" }", column_id));
}

// Regression test: when repacking is disabled due to overlapping other data (e.g. a
// committed-but-not-applied transaction), the packed row must still be forwarded to the compaction
// output. Otherwise, columns that only exist in the packed row (never updated individually) are
// lost.
TEST_F(PgTxnTest, RepackDisabledPreservesPackedRow) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transaction_ignore_applying_probability) = 1.0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key INT, value INT, extra INT, PRIMARY KEY((key) HASH)) "
      "SPLIT INTO 1 TABLETS"));
  // INSERT creates a packed row containing both value=1 and extra=42.
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1, 1, 42)"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  // Committed-but-not-applied transaction: its presence makes MinRunningHybridTime finite,
  // which pushes repack_range_min to kMax and sets repack_allowed=false for the packed row.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("UPDATE test SET value = 2 WHERE key = 1"));
  ASSERT_OK(conn.CommitTransaction());

  // Direct single-shard UPDATE: writes a column update for 'value' only (not 'extra').
  ASSERT_OK(conn.Execute("UPDATE test SET value = 3 WHERE key = 1"));
  ASSERT_OK(cluster_->CompactTablets(docdb::SkipFlush::kFalse));

  // 'extra' must survive: it only exists in the packed row, which must not be dropped.
  auto res = ASSERT_RESULT(conn.FetchAllAsString("SELECT * FROM test"));
  ASSERT_EQ(res, "1, 3, 42");
}

// Regression test for the column-tombstone GC hole. A column tombstone (from
// UPDATE ... SET col = NULL on a column with no missing value) can shadow a value that lives
// inside a packed row rather than in a standalone entry. Compaction only effects that delete by
// merging the tombstone into the packed row, and the merge is skipped when packed row is
// unavailable to the compaction -- notably when ysql_enable_packed_row is false at compaction
// time. The tombstone garbage-collection check in DocDBCompactionFeed::Feed used to run
// regardless, dropping the delete while the packed row it shadows was forwarded unchanged, which
// durably resurrected the pre-delete column value.
TEST_F(PgTxnTest, ColumnTombstoneSurvivesCompactionWithPackingDisabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key INT, value INT, PRIMARY KEY((key) HASH)) SPLIT INTO 1 TABLETS"));
  // Packed row carrying value=23.
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1, 23)"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  // 'value' has no missing value, so setting it to NULL writes a column tombstone.
  ASSERT_OK(conn.Execute("UPDATE test SET value = NULL WHERE key = 1"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  // With packing off the compaction can no longer merge the tombstone into the packed row, while
  // the packed row itself is still forwarded to the output.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = false;
  ASSERT_OK(WaitForNoRunningTransactions(cluster_.get(), "test"));
  auto before = ASSERT_RESULT(GetColumnTombstoneCounters(cluster_.get(), "test"));
  ASSERT_OK(cluster_->CompactTablets(docdb::SkipFlush::kFalse));
  auto after = ASSERT_RESULT(GetColumnTombstoneCounters(cluster_.get(), "test"));

  auto dump = ASSERT_RESULT(DumpTableLeadersDocDB(cluster_.get(), "test"));
  LOG(INFO) << "DocDB after compaction with packing disabled:\n" << dump;

  // The delete must survive the compaction: the tombstone is kept alongside the packed row.
  ASSERT_NE(dump.find("DEL"), std::string::npos);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchAllAsString("SELECT key, value FROM test")), "1, NULL");

  ASSERT_EQ(after.kept_unmerged - before.kept_unmerged, 1);
  ASSERT_EQ(after.dropped_unmerged, before.dropped_unmerged);

  // A kept tombstone is not permanent garbage: once packing is available again, the next
  // compaction merges it into the packed row and collects it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  before = after;
  ASSERT_OK(cluster_->CompactTablets(docdb::SkipFlush::kFalse));
  after = ASSERT_RESULT(GetColumnTombstoneCounters(cluster_.get(), "test"));

  dump = ASSERT_RESULT(DumpTableLeadersDocDB(cluster_.get(), "test"));
  LOG(INFO) << "DocDB after compaction with packing re-enabled:\n" << dump;

  ASSERT_EQ(dump.find("DEL"), std::string::npos);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchAllAsString("SELECT key, value FROM test")), "1, NULL");

  ASSERT_EQ(after.kept_unmerged, before.kept_unmerged);
  ASSERT_EQ(after.dropped_unmerged, before.dropped_unmerged);
}

// Control for the test above: with packing left enabled the tombstone is merged into the packed
// row, so the delete survives on every build. Keeping both makes the packed-row flag state at
// compaction time the only difference between a passing and a failing run.
TEST_F(PgTxnTest, ColumnTombstoneSurvivesCompactionWithPackingEnabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key INT, value INT, PRIMARY KEY((key) HASH)) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1, 23)"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  ASSERT_OK(conn.Execute("UPDATE test SET value = NULL WHERE key = 1"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  ASSERT_OK(WaitForNoRunningTransactions(cluster_.get(), "test"));
  auto before = ASSERT_RESULT(GetColumnTombstoneCounters(cluster_.get(), "test"));
  ASSERT_OK(cluster_->CompactTablets(docdb::SkipFlush::kFalse));
  auto after = ASSERT_RESULT(GetColumnTombstoneCounters(cluster_.get(), "test"));

  ASSERT_EQ(ASSERT_RESULT(conn.FetchAllAsString("SELECT key, value FROM test")), "1, NULL");

  // Nothing is counted on the happy path: a counter that fired on every tombstone it saw, merged
  // or not, would pass every other assertion in this file.
  ASSERT_EQ(after.kept_unmerged, before.kept_unmerged);
  ASSERT_EQ(after.dropped_unmerged, before.dropped_unmerged);
}

// A column tombstone that is OLDER than the packed row for the same key (the row was deleted and
// re-inserted after the column delete) is shadowed by that packed row, not shadowing it. Such a
// tombstone must still be garbage-collected even while packing is off: the overwrite handling in
// DocDBCompactionFeed::Feed drops it before the tombstone GC check runs, because the newer packed
// row put its own write time on the overwrite stack at the doc key level. This pins the ordering
// guarantee that makes the keep-check above safe without an explicit write time comparison, and
// verifies that keeping unmerged tombstones does not turn overwritten ones into permanent garbage.
TEST_F(PgTxnTest, ColumnTombstoneOlderThanPackedRowIsCollected) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key INT, value INT, PRIMARY KEY((key) HASH)) SPLIT INTO 1 TABLETS"));
  // Packed row carrying value=23.
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1, 23)"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  // Column tombstone over the packed row.
  ASSERT_OK(conn.Execute("UPDATE test SET value = NULL WHERE key = 1"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  // Delete the row and re-insert it: the new packed row is newer than the column tombstone.
  ASSERT_OK(conn.Execute("DELETE FROM test WHERE key = 1"));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1, 42)"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = false;
  ASSERT_OK(WaitForNoRunningTransactions(cluster_.get(), "test"));
  auto before = ASSERT_RESULT(GetColumnTombstoneCounters(cluster_.get(), "test"));
  ASSERT_OK(cluster_->CompactTablets(docdb::SkipFlush::kFalse));
  auto after = ASSERT_RESULT(GetColumnTombstoneCounters(cluster_.get(), "test"));

  auto dump = ASSERT_RESULT(DumpTableLeadersDocDB(cluster_.get(), "test"));
  LOG(INFO) << "DocDB after compaction:\n" << dump;

  // Everything below the new packed row is overwritten and must be gone: the old packed row, the
  // row tombstone, and the column tombstone.
  ASSERT_EQ(dump.find("DEL"), std::string::npos);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchAllAsString("SELECT key, value FROM test")), "1, 42");

  // The tombstone is dropped by the overwrite logic well before the keep-check, so neither counter
  // may move: they must not fire above the packed_row_.active() early return.
  ASSERT_EQ(after.kept_unmerged, before.kept_unmerged);
  ASSERT_EQ(after.dropped_unmerged, before.dropped_unmerged);
}

// The counter for the reverted behavior: with the keep disabled, compaction drops the unmerged
// tombstone and resurrects the deleted value.
TEST_F(PgTxnTest, ColumnTombstoneDroppedCounterWithKeepDisabled) {
  // Flags here are process-wide; the keep flag most of all: no other test sets it, so nothing
  // downstream defends itself, and leaving it off silently resurrects deleted column values.
  const auto original_packed_row = FLAGS_ysql_enable_packed_row;
  const auto original_retention = FLAGS_timestamp_history_retention_interval_sec;
  const auto original_keep_tombstones =
      FLAGS_docdb_keep_unmerged_column_tombstones_over_packed_row;
  auto restore_flags = ScopeExit([original_packed_row, original_retention,
                                  original_keep_tombstones] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = original_packed_row;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = original_retention;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_docdb_keep_unmerged_column_tombstones_over_packed_row) =
        original_keep_tombstones;
  });

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_docdb_keep_unmerged_column_tombstones_over_packed_row) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key INT, value INT, PRIMARY KEY((key) HASH)) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1, 23)"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  ASSERT_OK(conn.Execute("UPDATE test SET value = NULL WHERE key = 1"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = false;
  ASSERT_OK(WaitForNoRunningTransactions(cluster_.get(), "test"));
  auto before = ASSERT_RESULT(GetColumnTombstoneCounters(cluster_.get(), "test"));
  ASSERT_OK(cluster_->CompactTablets(docdb::SkipFlush::kFalse));
  auto after = ASSERT_RESULT(GetColumnTombstoneCounters(cluster_.get(), "test"));

  ASSERT_EQ(after.dropped_unmerged - before.dropped_unmerged, 1);
  ASSERT_EQ(after.kept_unmerged, before.kept_unmerged);

  // The dropped tombstone resurrected the pre-delete value.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchAllAsString("SELECT key, value FROM test")), "1, 23");
}

// The keep-check must not fire for every compaction that is not a full one: a compaction holding
// out only files newer than the tombstone can still merge, and a tombstone kept there would be
// garbage that no later compaction is obliged to collect. Holding out newer files leaves
// repack_range_min at kMin -- HandleOtherRange only narrows the repack range for a
// non-participating range that starts at or before the input range or ends inside it -- so the
// repack is allowed and the merge happens.
//
// The mirror case, a merge skipped because the repack was disallowed while packing was available,
// is not constructible from a tablet-level test at all: with num_levels == 1 every SST is in L0,
// RocksDB pulls all L0 files between the oldest and newest input back into the compaction
// (SanitizeCompactionInputFiles fills the gap, and the universal picker only produces
// time-contiguous input sets), so nothing held out can end inside the input range -- and ending
// inside is the only geometry that narrows the repack range without also pulling other_min below
// the tombstone, which would stop the tombstone from being collectable at all.
// Leaving it uncovered costs little: it reaches the same increment as the packing-disabled route,
// which the tests above cover.
TEST_F(PgTxnTest, ColumnTombstoneCollectedByPartialCompaction) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  // CompactFilesImpl aborts if any input file is already marked being_compacted, so a background
  // compaction that picks up one of the files chosen below fails the test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;
  // A leader change would point the file-layout assertions and CompactFiles below at a different
  // replica. FlushTablets flushes every peer, but a replica that lagged in replication can batch
  // two of the writes into one memtable and end up with a different set of files.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key INT, value INT, PRIMARY KEY((key) HASH)) SPLIT INTO 1 TABLETS"));

  // File 0: packed row for key 1 carrying value=23.
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1, 23)"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  // File 1: the column tombstone shadowing that packed row.
  ASSERT_OK(conn.Execute("UPDATE test SET value = NULL WHERE key = 1"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  // File 2: held out of the compaction below. Newer than the tombstone, so the tombstone is still
  // collectable -- everything the compaction does not see was written after it.
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (2, 99)"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  auto peers = ASSERT_RESULT(ListTabletPeersForTableName(
      cluster_.get(), "test", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);
  auto tablet = ASSERT_RESULT(peers.front()->shared_tablet());
  auto* db = tablet->doc_db().regular;
  auto files = db->GetLiveFilesMetaData();
  ASSERT_EQ(files.size(), 3);
  std::ranges::sort(files, {}, [](const auto& file) { return file.smallest.seqno; });
  std::vector<std::string> input_files = {files[0].Name(), files[1].Name()};

  ASSERT_OK(WaitForNoRunningTransactions(cluster_.get(), "test"));
  auto before = ASSERT_RESULT(GetColumnTombstoneCounters(cluster_.get(), "test"));
  ASSERT_OK(db->CompactFiles(rocksdb::CompactionOptions(), input_files, /* output_level= */ 0));
  auto after = ASSERT_RESULT(GetColumnTombstoneCounters(cluster_.get(), "test"));

  ASSERT_EQ(after.kept_unmerged, before.kept_unmerged);
  ASSERT_EQ(after.dropped_unmerged, before.dropped_unmerged);

  auto dump = ASSERT_RESULT(DumpTableLeadersDocDB(cluster_.get(), "test"));
  LOG(INFO) << "DocDB after partial compaction:\n" << dump;

  ASSERT_EQ(dump.find("DEL"), std::string::npos);
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString("SELECT key, value FROM test WHERE key = 1")),
      "1, NULL");
}

class PgSessionOpsTest : public PgTxnTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_yb_enable_read_committed_isolation) = true;
    PgTxnTest::SetUp();
  }
};

// The session is told once about a transaction, its DocDB transaction and its read point.
// Statements that bring nothing new send no session op.
TEST_F_EX(PgTxnTest, SessionOpsAreSentOnce, PgSessionOpsTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i, 0 FROM generate_series(1, 100) i"));

  // Background sessions use READ COMMITTED, so the isolation level tells which ops are ours.
  std::atomic<IsolationLevel> isolation_of_test{IsolationLevel::NON_TRANSACTIONAL};
  std::atomic<int> num_ops{0};
  auto& sync_point = *SyncPoint::GetInstance();
  sync_point.SetCallBack("PgClientSession::ExecuteSessionOp", [&](void* isolation) {
    if (*static_cast<IsolationLevel*>(isolation) == isolation_of_test) {
      ++num_ops;
    }
  });
  sync_point.EnableProcessing();

  const auto run = [&conn](int k) {
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>(Format("SELECT v FROM t WHERE k = $0", k))), 0);
    ASSERT_OK(conn.ExecuteFormat("UPDATE t SET v = 1 WHERE k = $0", k));
  };
  for (const auto isolation :
       {IsolationLevel::SNAPSHOT_ISOLATION, IsolationLevel::SERIALIZABLE_ISOLATION}) {
    SCOPED_TRACE(IsolationLevel_Name(isolation));
    isolation_of_test = isolation;
    num_ops = 0;
    ASSERT_OK(conn.StartTransaction(isolation));
    // Loads the catalog cache, which uses read points of its own, and begins everything.
    ASSERT_NO_FATALS(run(1));
    ASSERT_NO_FATALS(run(2));
    ASSERT_GT(num_ops.load(), 0);
    num_ops = 0;
    for (int k = 3; k != 13; ++k) {
      ASSERT_NO_FATALS(run(k));
    }
    ASSERT_EQ(num_ops.load(), 0);
    ASSERT_OK(conn.RollbackTransaction());
  }
  sync_point.DisableProcessing();
  sync_point.ClearAllCallBacks();
}

// In READ COMMITTED each statement has read points of its own. They are closed when it ends, and
// not only at the end of the transaction.
TEST_F_EX(PgTxnTest, ReadPointsAreClosed, PgSessionOpsTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 0)"));
  std::atomic<size_t> max_read_points{0};
  auto& sync_point = *SyncPoint::GetInstance();
  sync_point.SetCallBack("PgClientSession::UseReadPoint", [&](void* num_read_points) {
    UpdateAtomicMax(&max_read_points, *static_cast<size_t*>(num_read_points));
  });
  sync_point.EnableProcessing();
  ASSERT_OK(conn.StartTransaction(IsolationLevel::READ_COMMITTED));
  constexpr auto kNumStatements = 100;
  for (int i = 0; i != kNumStatements; ++i) {
    ASSERT_OK(conn.Execute("UPDATE t SET v = v + 1 WHERE k = 1"));
  }
  ASSERT_OK(conn.CommitTransaction());
  sync_point.DisableProcessing();
  sync_point.ClearAllCallBacks();
  LOG(INFO) << "Read points: " << max_read_points.load();
  ASSERT_GT(max_read_points.load(), 0);
  ASSERT_LT(max_read_points.load(), 10);
}

// A cursor continues with its read point after later statements used other ones. It reads in small
// pages, so that FETCH ALL still has to read.
TEST_F_EX(PgTxnTest, ReadPointOfOpenCursor, PgSessionOpsTest) {
  constexpr auto kNumRows = 100;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, 0 FROM generate_series(1, $0) i", kNumRows));
  auto writer = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET yb_fetch_row_limit = 5"));

  ASSERT_OK(conn.StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn.Execute("DECLARE c CURSOR FOR SELECT v FROM t"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("FETCH 1 FROM c")), 0);
  ASSERT_OK(writer.Execute("UPDATE t SET v = 1"));
  for (int i = 0; i != 3; ++i) {
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT COUNT(*) FROM t WHERE v = 1")),
              kNumRows);
  }
  const auto values = ASSERT_RESULT(conn.FetchRows<int32_t>("FETCH ALL FROM c"));
  ASSERT_EQ(values, std::vector<int32_t>(kNumRows - 1, 0));
  ASSERT_OK(conn.CommitTransaction());
}

// A request can fail before the session runs its ops. The transaction goes on after ROLLBACK TO, so
// the next request has to send the ops again.
TEST_F_EX(PgTxnTest, SessionOpsOfFailedRequest, PgSessionOpsTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 0)"));
  const auto read = [&conn] { return conn.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1"); };
  const auto update = [&conn] { return conn.Execute("UPDATE t SET v = v + 1 WHERE k = 1"); };
  // Loads the catalog cache.
  ASSERT_OK(read());
  ASSERT_OK(update());

  for (const auto isolation :
       {IsolationLevel::READ_COMMITTED, IsolationLevel::SNAPSHOT_ISOLATION,
        IsolationLevel::SERIALIZABLE_ISOLATION}) {
    // The first UPDATE begins the DocDB transaction, so its request always has an op.
    for (const auto fail_update : {false, true}) {
      SCOPED_TRACE(Format("$0, fail update: $1", IsolationLevel_Name(isolation), fail_update));
      ASSERT_OK(conn.StartTransaction(isolation));
      ASSERT_OK(conn.Execute("SAVEPOINT a"));
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_perform_before_session_ops) = true;
      const auto status = fail_update ? update() : ResultToStatus(read());
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_perform_before_session_ops) = false;
      ASSERT_NOK(status);
      ASSERT_OK(conn.Execute("ROLLBACK TO a"));
      const auto value = ASSERT_RESULT(read());
      ASSERT_OK(update());
      ASSERT_OK(conn.CommitTransaction());
      ASSERT_EQ(ASSERT_RESULT(read()), value + 1);
    }
  }
}

// The transaction and the read point of each request come from the ops before it:
// - a catalog read is the first request of a SERIALIZABLE transaction, so the read point is used by
//   a distributed transaction that starts with the same request;
// - a cursor keeps its read point while later statements use newer ones, and after the transaction;
// - two SERIALIZABLE transactions must conflict, and a REPEATABLE READ snapshot must not move.
TEST_F_EX(PgTxnTest, SessionOps, PgSessionOpsTest) {
  auto setup_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(setup_conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(setup_conn.Execute("INSERT INTO t SELECT i, 0 FROM generate_series(1, 10) i"));

  auto conn1 = ASSERT_RESULT(Connect());
  auto conn2 = ASSERT_RESULT(Connect());

  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
  ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1")), 0);
  ASSERT_EQ(ASSERT_RESULT(conn2.FetchRow<int32_t>("SELECT v FROM t WHERE k = 2")), 0);
  auto skew = [](PGConn& conn, int k) -> Status {
    RETURN_NOT_OK(conn.ExecuteFormat("UPDATE t SET v = 1 WHERE k = $0", k));
    return conn.CommitTransaction();
  };
  auto update1 = std::async(std::launch::async, [&] { return skew(conn1, 2); });
  auto update2 = std::async(std::launch::async, [&] { return skew(conn2, 1); });
  ASSERT_NE(update1.get().ok(), update2.get().ok());
  ASSERT_OK(conn1.Execute("ROLLBACK"));
  ASSERT_OK(conn2.Execute("ROLLBACK"));

  ASSERT_OK(conn1.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  const auto sum = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT SUM(v) FROM t"));
  ASSERT_OK(conn2.Execute("UPDATE t SET v = v + 10"));
  ASSERT_OK(conn1.Execute("UPDATE t SET v = 0 WHERE k = 100"));
  ASSERT_EQ(ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT SUM(v) FROM t")), sum);
  ASSERT_OK(conn1.CommitTransaction());

  ASSERT_EQ(
      ASSERT_RESULT(conn1.FetchRow<std::string>("SHOW yb_effective_transaction_isolation_level")),
      "read committed");
  ASSERT_OK(conn1.Execute("SET yb_fetch_row_limit = 2"));
  ASSERT_OK(conn1.StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn1.Execute("DECLARE c CURSOR WITH HOLD FOR SELECT v FROM t"));
  int64_t cursor_sum = ASSERT_RESULT(conn1.FetchRow<int32_t>("FETCH 1 FROM c"));
  ASSERT_OK(conn2.Execute("UPDATE t SET v = v + 100"));
  ASSERT_OK(conn1.Execute("SAVEPOINT a"));
  ASSERT_NOK(conn1.Fetch("SELECT * FROM no_such_table"));
  ASSERT_OK(conn1.Execute("ROLLBACK TO a"));
  ASSERT_EQ(
      ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT SUM(v) FROM t")), sum + 10 * (10 + 100));
  ASSERT_OK(conn1.CommitTransaction());
  for (auto v : ASSERT_RESULT(conn1.FetchRows<int32_t>("FETCH ALL FROM c"))) {
    cursor_sum += v;
  }
  ASSERT_EQ(cursor_sum, sum + 10 * 10);
}

} // namespace yb::pgwrapper
