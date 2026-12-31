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

#include "yb/yql/pgwrapper/pg_mini_test_base.h"

#include <signal.h>

#include <string>

#include <boost/interprocess/mapped_region.hpp>

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/pg_client_service.h"
#include "yb/tserver/pg_shared_mem_pool.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/tserver_shared_mem.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/metrics.h"
#include "yb/util/scope_exit.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

using namespace std::literals;

METRIC_DECLARE_histogram(handler_latency_yb_tserver_PgClientService_Perform);
METRIC_DECLARE_event_stats(pg_client_exchange_response_size);

DECLARE_bool(enable_load_balancing);
DECLARE_bool(pg_client_use_shared_memory);
DECLARE_bool(TEST_pg_client_crash_on_shared_memory_send);
DECLARE_bool(TEST_skip_remove_tserver_shared_memory_object);
DECLARE_int32(ysql_client_read_write_timeout_ms);
DECLARE_uint64(io_thread_pool_size);
DECLARE_int32(pg_client_extra_timeout_ms);
DECLARE_int32(TEST_transactional_read_delay_ms);
DECLARE_uint64(TEST_doc_op_next_result_prefetching_delay_ms);
DECLARE_uint64(TEST_shared_exchange_big_response_delay_ms);
DECLARE_uint64(big_shared_memory_segment_expiration_time_ms);
DECLARE_uint64(big_shared_memory_segment_session_expiration_time_ms);
DECLARE_uint64(TEST_big_shared_memory_segment_initial_id);
DECLARE_int32(TEST_slowdown_pgsql_aggregate_read_ms);

namespace yb {

extern bool TEST_fail_to_create_second_thread_in_thread_pool_without_queue;

}

namespace yb::pgwrapper {

class PgSharedMemTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_use_shared_memory) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_extra_timeout_ms) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_client_read_write_timeout_ms) = GetReadWriteTimeout();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_big_shared_memory_segment_session_expiration_time_ms) = 1000;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_big_shared_memory_segment_expiration_time_ms) = 1000;
    PgMiniTestBase::SetUp();
    // The bootstrap's CREATE TABLE starts tablet-peer threads that stay alive. ConnectionShutdown
    // must take its thread-count baseline after they exist.
    ASSERT_OK(WaitForListenNotifyBootstrap());
  }

  virtual int GetReadWriteTimeout() const {
    return RegularBuildVsSanitizers(2, 20) * 1000;
  }

  // Cumulative number of worker threads ever created across all tserver shared memory exchange
  // thread pools. Scoped to the exchange pools, so it is not affected by unrelated background
  // thread creation in the cluster.
  size_t SumExchangeThreadPoolWorkersCreated() const {
    size_t result = 0;
    for (const auto& mini_server : cluster_->mini_tablet_servers()) {
      result += mini_server->server()->TEST_GetPgClientService()
          ->TEST_ExchangeThreadPoolWorkersCreated();
    }
    return result;
  }

  std::pair<size_t, size_t> SumBigSharedMemUsage() const {
    std::pair<size_t, size_t> result(0, 0);
    for (const auto& mini_server : cluster_->mini_tablet_servers()) {
      auto server_tracker = mini_server->mem_tracker();
      auto allocated_tracker = server_tracker->FindChild(
          tserver::PgSharedMemoryPool::kAllocatedMemTrackerId);
      auto available_tracker = allocated_tracker->FindChild(
          tserver::PgSharedMemoryPool::kAvailableMemTrackerId);
      result.first += allocated_tracker->consumption();
      result.second += available_tracker->consumption();
    }
    return result;
  }

  void TestSimple();
};

void PgSharedMemTest::TestSimple() {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_OK(conn.Execute("INSERT INTO t (key, value) VALUES (1, 'hello')"));

  auto conn2 = ASSERT_RESULT(Connect());
  auto value = ASSERT_RESULT(conn2.FetchRow<std::string>("SELECT value FROM t WHERE key = 1"));
  ASSERT_EQ(value, "hello");
}

TEST_F(PgSharedMemTest, Simple) {
  TestSimple();
}

TEST_F(PgSharedMemTest, ThreadStartFailure) {
  ANNOTATE_UNPROTECTED_WRITE(TEST_fail_to_create_second_thread_in_thread_pool_without_queue) = true;

  TestSimple();
}

TEST_F(PgSharedMemTest, Restart) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_remove_tserver_shared_memory_object) = true;

  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO t (key) VALUES (1)"));

  ASSERT_OK(RestartCluster());

  conn = ASSERT_RESULT(Connect());
  auto value = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT * FROM t"));
  ASSERT_EQ(value, 1);
}

TEST_F(PgSharedMemTest, TimeOut) {
  constexpr auto kNumRows = 100;

  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY) SPLIT INTO 1 TABLETS"));

  for (auto delay : {true, false}) {
    ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT generate_series(1, $0)", kNumRows));

    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transactional_read_delay_ms) =
        delay ? FLAGS_ysql_client_read_write_timeout_ms * 2 : 0;
    auto result = conn.FetchRow<int64_t>(
        "SELECT SUM(key) FROM t WHERE key > 0 OR key < 0");
    if (delay) {
      ASSERT_NOK(result);
      ASSERT_OK(conn.RollbackTransaction());
    } else {
      ASSERT_OK(result);
      ASSERT_EQ(*result, kNumRows * (kNumRows + 1) / 2);
      ASSERT_OK(conn.CommitTransaction());
    }
  }
}

TEST_F(PgSharedMemTest, BigData) {
  auto no_allocated_segments_functor = [this] {
    auto usage = SumBigSharedMemUsage();
    LOG(INFO) << "Allocated big shared mem bytes: " << usage.first;
    return usage.first == 0;
  };

  auto conn = ASSERT_RESULT(Connect());
  auto value = RandomHumanReadableString(boost::interprocess::mapped_region::get_page_size());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t (key, value) VALUES (1, '$0')", value));

  ASSERT_OK(WaitFor(no_allocated_segments_functor, 5s, "No allocated segments"));

  auto result = ASSERT_RESULT(conn.FetchRow<std::string>("SELECT value FROM t WHERE key = 1"));
  ASSERT_EQ(result, value);

  auto usage = SumBigSharedMemUsage();
  ASSERT_GT(usage.first, 0); // allocated big shared memory segment
  ASSERT_EQ(usage.second, 0); // big shared memory segment in use

  auto segment_in_pool_functor = [this] {
    auto usage = SumBigSharedMemUsage();
    LOG(INFO) << "Big shared mem bytes, allocated: " << usage.first << ", available: "
              << usage.second;
    return usage.first == usage.second;
  };

  ASSERT_OK(WaitFor(segment_in_pool_functor, 5s, "Connection released big shared memory segment"));
  auto new_usage = SumBigSharedMemUsage();
  ASSERT_GT(new_usage.first, 0); // Check segment still in pool.

  result = ASSERT_RESULT(conn.FetchRow<std::string>("SELECT value FROM t WHERE key = 1"));
  ASSERT_EQ(result, value);
  new_usage = SumBigSharedMemUsage();
  ASSERT_EQ(new_usage, usage); // Check segment taken from pool.

  ASSERT_OK(WaitFor(segment_in_pool_functor, 5s, "Connection released big shared memory segment"));

  ASSERT_OK(WaitFor(no_allocated_segments_functor, 5s, "Big shared memory segment released"));
}

// Reproduces the scenario from GH #31711. PG times out waiting for a shared exchange response,
// while the tserver completes the request successfully just after that. The late response does
// not fit into the exchange buffer, so the tserver stores it in a big shared memory segment and
// marks the segment as in use. PG never loads this response, so the in use flag is never cleared.
// The next request is sent over the exchange (failed previous request path), and when its big
// response reuses the same segment, the tserver hits the "Big shared mem segment still in use"
// DFATAL.
TEST_F(PgSharedMemTest, AbandonedBigResponse) {
  auto conn = ASSERT_RESULT(Connect());
  auto value = RandomHumanReadableString(boost::interprocess::mapped_region::get_page_size());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t (key, value) VALUES (1, '$0')", value));

  // Delay sending the big response, so PG gives up on the request, while the tserver completes
  // it successfully and stores the big response into a big shared memory segment.
  const auto response_delay_ms = FLAGS_ysql_client_read_write_timeout_ms * 2;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_shared_exchange_big_response_delay_ms) =
      response_delay_ms;
  ASSERT_NOK(conn.FetchRow<std::string>("SELECT value FROM t WHERE key = 1"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_shared_exchange_big_response_delay_ms) = 0;

  // Wait for the abandoned response to occupy a big shared memory segment attached to the
  // session with the in use flag set.
  ASSERT_OK(WaitFor([this] {
    auto usage = SumBigSharedMemUsage();
    LOG(INFO) << "Big shared mem bytes, allocated: " << usage.first
              << ", available: " << usage.second;
    return usage.first > 0 && usage.second == 0;
  }, response_delay_ms * 1ms + 10s, "Abandoned big response written"));

  // Fetch twice, since the first fetch could fall back to TCP in case the abandoned response was
  // not sent yet at the time of the check.
  for (int i = 0; i != 2; ++i) {
    auto result = ASSERT_RESULT(conn.FetchRow<std::string>("SELECT value FROM t WHERE key = 1"));
    ASSERT_EQ(result, value);
  }
}

class PgSharedMemNextResultPrefetchingDelayTest : public PgSharedMemTest {
 protected:
  void SetUp() override {
    PgSharedMemTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_doc_op_next_result_prefetching_delay_ms) =
        FLAGS_ysql_client_read_write_timeout_ms + 2 * kExtraDelayMs;
  }

  int GetReadWriteTimeout() const override {
    return RegularBuildVsSanitizers(2, 10) * 1000;
  }

  static constexpr auto kExtraDelayMs = 500;
};

// The test checks absence of unexpectedly missed responses after first request timeout.
// Test simulates the following situation:
// 1. pggate initiates request over shared exchange
// 2. t-server respond with delay large then request's deadline
// 3. pggate marks request as failed due to timeout
// 4. pggate initiates new read request, but shared exchange is busy, so request goes over RPC
// 5. pggate initiates prefetching of next request after delay, to be sure that shared exchange is
//   free and request will go over it
// 6. pggate initiates new read request without waiting for previous request's response,
//    it is expected that shared exchange is busy and request will go over RPC
// Note: In case on step #6 shared exchange will be used, the response for prefetching request
//       (sent on step #5) will be overwritten. Later pggate's attempt to get response for this
//       request will fail with the 'Timed out waiting kResponseSent, state: kIdle' error
TEST_F_EX(
    PgSharedMemTest, ReadAfterPreviousRequestTimeout, PgSharedMemNextResultPrefetchingDelayTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t(k INT, v INT, PRIMARY KEY(k ASC))"));
  ASSERT_OK(conn.Execute("CREATE TABLE long_text(k INT, v TEXT, PRIMARY KEY(k ASC))"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION any_read(key INT) RETURNS INT AS $$"
      "DECLARE"
      " result INT;"
      "BEGIN "
      "  SELECT v FROM t WHERE k = key INTO result; "
      "  RETURN result; "
      "END;$$ LANGUAGE plpgsql"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION read_after_shared_exchange_timeout() RETURNS INT AS $$ "
      "DECLARE"
      " result INT; "
      " msg_text TEXT; "
      "BEGIN "
      "  BEGIN "
      "    SELECT SUM(LENGTH(v)) FROM long_text INTO result; "
      "  EXCEPTION WHEN OTHERS THEN "
      "    GET STACKED DIAGNOSTICS msg_text = MESSAGE_TEXT; "
      "    RAISE NOTICE 'Expected time out exception: %', msg_text; "
      "  END;"
      "  SELECT COUNT(any_read(k)) FROM t INTO result;"
      "  RETURN result; "
      "END;$$ LANGUAGE plpgsql"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_shared_exchange_big_response_delay_ms) =
      FLAGS_ysql_client_read_write_timeout_ms + kExtraDelayMs;
  constexpr auto kFetchRowLimit = 10;
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT s, s FROM generate_series(1, $0) AS s", kFetchRowLimit * 2));

  auto do_read_after_shared_exchange_timeout = [&conn]() {
    return conn.FetchRow<int32_t>("SELECT read_after_shared_exchange_timeout()");
  };

  // Warmup YSQL caches
  ASSERT_RESULT(do_read_after_shared_exchange_timeout());

  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO long_text SELECT s, '$0' FROM generate_series(1, 10) AS s",
      RandomHumanReadableString(512*100)));

  ASSERT_OK(conn.ExecuteFormat("SET yb_fetch_row_limit = $0", kFetchRowLimit));
  auto row = ASSERT_RESULT(do_read_after_shared_exchange_timeout());
  ASSERT_EQ(row, 20);
}

TEST_F(PgSharedMemTest, Crash) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO t (key) VALUES (1)"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pg_client_crash_on_shared_memory_send) = true;
  // We do not wait for pg because the wait logic uses a pg connection to verify the tserver is
  // ready to accept connections.
  ASSERT_OK(RestartCluster());

  auto settings = MakeConnSettings();
  settings.connect_timeout = 5;
  auto conn_result = PGConnBuilder(settings).Connect();
  ASSERT_NOK(conn_result);
  ASSERT_TRUE(conn_result.status().IsNetworkError());
}

TEST_F(PgSharedMemTest, Batches) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY)"));
  ASSERT_OK(SetMaxBatchSize(&conn, 4));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT GENERATE_SERIES(1, 10)"));

  auto value = AsString(ASSERT_RESULT(conn.FetchRows<int32_t>("SELECT * FROM t ORDER BY key")));
  ASSERT_EQ(value, "[1, 2, 3, 4, 5, 6, 7, 8, 9, 10]");
}

class PgSharedMemSingleTServerTest : public PgSharedMemTest {
 protected:
  size_t NumTabletServers() override {
    return 1;
  }
};

struct PerformCount {
  size_t rpc;
  size_t shared_mem;
};

struct PerformCountDescriber : public MetricWatcherDeltaDescriberTraits<PerformCount, 2> {
  explicit PerformCountDescriber(std::reference_wrapper<const MetricEntity> entity)
      : descriptors{
            Descriptor{
                &delta.rpc, entity, METRIC_handler_latency_yb_tserver_PgClientService_Perform},
            Descriptor{&delta.shared_mem, entity, METRIC_pg_client_exchange_response_size}} {}

  DeltaType delta;
  Descriptors descriptors;
};

// Back-to-back Performs with local tablet calls should all go over the shared memory exchange,
// i.e. the tserver should release the exchange before pggate gets the response. GH #36032, #36337.
// SKIP LOCKED locks each row with a separate Perform.
TEST_F_EX(PgSharedMemTest, BackToBackLocalPerforms, PgSharedMemSingleTServerTest) {
  constexpr int kNumRows = 50;
  constexpr int kNumStatements = 20;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT)"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, i FROM generate_series(1, $0) i", kNumRows));

  MetricWatcher<PerformCountDescriber> watcher(
      std::cref(*cluster_->mini_tablet_server(kPgTsIndex)->server()->metric_entity()));
  auto delta = ASSERT_RESULT(watcher.Delta([&conn]() -> Status {
    for (int i = 0; i != kNumStatements; ++i) {
      RETURN_NOT_OK(conn.Fetch("SELECT * FROM t FOR UPDATE SKIP LOCKED"));
    }
    return Status::OK();
  }));
  LOG(INFO) << "Performs over RPC: " << delta.rpc
            << ", over shared memory: " << delta.shared_mem;
  ASSERT_GE(delta.shared_mem, kNumRows * kNumStatements);
  ASSERT_EQ(delta.rpc, 0);
}

class PgSharedMemBigTimeoutTest : public PgSharedMemTest {
 protected:
  int GetReadWriteTimeout() const override {
    return 120000;
  }
};

TEST_F_EX(PgSharedMemTest, LongRead, PgSharedMemBigTimeoutTest) {
  // Disable load balancing, as tablet leader move might happen during the long-running read
  // by load balancer and causing test to fail, here is the steps:
  // 1. Perform long read and start sleep FLAGS_TEST_transactional_read_delay_ms (65 seconds)
  // 2. During this time, the tablet leader is moved by the load balancer
  // 3. After the 65s sleep, it detects the leader change retries the read on the new leader
  // 4. The retried read also sleeps for 65 seconds. Combined, the total read time exceeds the 120s
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY) SPLIT INTO 1 TABLETS"));

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1)"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transactional_read_delay_ms) = 65000;
  auto result = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT * FROM t"));
  ASSERT_EQ(result, 1);
  ASSERT_OK(conn.CommitTransaction());
}

TEST_F(PgSharedMemTest, ConnectionShutdown) {
  // Load balancer tablet moves start new tablet peers, which spawn threads and break the count.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  {
    auto conn = ASSERT_RESULT(Connect());

    ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY) SPLIT INTO 1 TABLETS"));
    ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1)"));
  }

  size_t threads_before = 0;
  size_t workers_created_before = 0;
  constexpr size_t kNumIterations = 16;

  // Iteration 0 is a warm-up: the first read spawns one-time background threads, so the baseline
  // is taken after it.
  for (size_t i = 0; i <= kNumIterations; ++i) {
    if (i == 1) {
      threads_before = CountManagedThreads();
      workers_created_before = SumExchangeThreadPoolWorkersCreated();
    }
    auto conn = ASSERT_RESULT(Connect());
    auto result = ASSERT_RESULT(conn.FetchAllAsString("SELECT * FROM t"));
    ASSERT_EQ(result, "1");
    std::this_thread::sleep_for(100ms * kTimeMultiplier);
  }

  auto threads_after = CountManagedThreads();
  auto workers_created_after = SumExchangeThreadPoolWorkersCreated();

  LOG(INFO) << "Running threads: " << threads_before << ", " << threads_after
            << ", exchange pool workers created: " << workers_created_before << ", "
            << workers_created_after;

  // Connections are created and destroyed sequentially, so a single reused exchange thread per
  // tserver is enough to serve all of them. Expect far fewer new workers than connections, which
  // confirms the exchange thread pool reuses threads instead of spawning one per connection.
  ASSERT_LT(workers_created_after, workers_created_before + kNumIterations);

  ASSERT_OK(WaitFor([threads_before] {
    return CountManagedThreads() <= threads_before;
  }, 5s * kTimeMultiplier, "Threads cleanup"));

  auto* client_service = cluster_->mini_tablet_server(0)->server()->TEST_GetPgClientService();
  ASSERT_OK(WaitFor([client_service] {
    return client_service->TEST_SessionsCount() <= 1;
  }, 5s * kTimeMultiplier, "Sessions cleanup"));
}

// The test checks PgClientService detects postgres process (with in-flight RPC) termination faster
// than session expiration based on heartbeat and performs required session cleanup actions.
TEST_F_EX(PgSharedMemTest, ConnectionWithInFlightRPCShutdown, PgSharedMemBigTimeoutTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY) SPLIT INTO 1 TABLETS"));

  constexpr auto kNumIterations = RegularBuildVsSanitizers(16, 8);
  constexpr auto kQueryMinExecutionTimeMs = 5000;
  constexpr auto kWaitTimeout = 1ms * kQueryMinExecutionTimeMs * kTimeMultiplier;

  {
    // Slowdown some further queries to simulate in-flight RPC
    auto flag_guard = ChangeFlagTemporary(
        FLAGS_TEST_slowdown_pgsql_aggregate_read_ms, kQueryMinExecutionTimeMs);
    TestThreadHolder thread_holder;
    for ([[maybe_unused]] const auto _ : std::views::iota(0, kNumIterations)) {
      auto aux_conn = ASSERT_RESULT(Connect());
      const auto aux_conn_backend_pid = aux_conn.BackendPID();
      thread_holder.AddThread(
          [aux_conn = std::move(aux_conn)]() mutable {
            const auto status = ResultToStatus(aux_conn.FetchRow<PGUint64>(
                "SELECT COUNT(*) FROM t"));
            ASSERT_TRUE(status.IsNetworkError());
          });
      constexpr auto kMinQueryRunningTimeMsecs = 100 * kTimeMultiplier;
      ASSERT_OK(WaitFor(
          [&conn, aux_conn_backend_pid] {
            return TryTerminateBackendWithRunningQuery(
                conn, aux_conn_backend_pid, kMinQueryRunningTimeMsecs);
          },
          kWaitTimeout, "Active query termination"));
    }
  }

  auto& client_service = *cluster_->mini_tablet_server(0)->server()->TEST_GetPgClientService();
  ASSERT_OK(WaitFor(
      [&client_service] { return client_service.TEST_SessionsCount() <= 2; },
      kWaitTimeout, "Sessions cleanup"));
}

class PgSharedMemBigSegmentOverflowTest : public PgSharedMemTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_big_shared_memory_segment_initial_id) =
        tserver::kBigSharedMemoryMaxId;
    PgSharedMemTest::SetUp();
  }
};

TEST_F_EX(PgSharedMemTest, BigDataOverflow, PgSharedMemBigSegmentOverflowTest) {
  auto no_allocated_segments_functor = [this] {
    auto usage = SumBigSharedMemUsage();
    LOG(INFO) << "Allocated big shared mem bytes: " << usage.first;
    return usage.first == 0;
  };

  auto conn = ASSERT_RESULT(Connect());
  auto value = RandomHumanReadableString(boost::interprocess::mapped_region::get_page_size());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t (key, value) VALUES (1, '$0')", value));

  ASSERT_OK(WaitFor(no_allocated_segments_functor, 5s, "No allocated segments"));

  for (size_t i = 0; i < 2; ++i) {
    auto result = ASSERT_RESULT(conn.FetchRow<std::string>("SELECT value FROM t WHERE key = 1"));
    ASSERT_EQ(result, value);

    auto usage = SumBigSharedMemUsage();
    ASSERT_GT(usage.first, 0); // allocated big shared memory segment
    ASSERT_EQ(usage.second, 0); // big shared memory segment in use

    auto segment_in_pool_functor = [this] {
      auto usage = SumBigSharedMemUsage();
      LOG(INFO) << "Big shared mem bytes, allocated: " << usage.first << ", available: "
                << usage.second;
      return usage.first == usage.second;
    };

    ASSERT_OK(WaitFor(
        segment_in_pool_functor, 5s, "Connection released big shared memory segment"));
    usage = SumBigSharedMemUsage();
    ASSERT_GT(usage.first, 0); // Check segment still in pool.

    ASSERT_OK(WaitFor(
        no_allocated_segments_functor,
        FLAGS_big_shared_memory_segment_expiration_time_ms * 2ms,
        "Big shared memory segment cleaned up"));
  }
}

class PgSharedMemSchedulerBlockTest : public PgSharedMemTest {
 protected:
  void SetUp() override {
    // A single IO thread makes one blocked session destructor stall the whole scheduler.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_io_thread_pool_size) = 1;
    PgSharedMemTest::SetUp();
  }

  size_t NumTabletServers() override {
    return 1;
  }

  static constexpr int kReadDelayMs = RegularBuildVsSanitizers(10000, 30000);
};

// Reproduces GH #33616. PgSessionSharedMemoryManager::Impl destructor waits without a deadline
// for the shared exchange to become idle. Expired sessions are destroyed on an RPC scheduler
// thread from the messenger IO thread pool, so the wait blocks scheduler tasks, including all
// periodic timers (e.g. Raft heartbeats). The test keeps a request busy in the tserver with a
// delayed transactional read and kills the PG backend so its session is destroyed mid-request.
// While the destructor blocks the only IO thread, no scheduler task can run, which is observed
// naturally: a bystander connection closed during that window does not get its session cleaned
// up in time, since session cleanup runs on the same scheduler.
TEST_F_EX(PgSharedMemTest, SessionShutdownBlocksScheduler, PgSharedMemSchedulerBlockTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY) SPLIT INTO 1 TABLETS"));
  const auto backend_pid = conn.BackendPID();
  std::optional<PGConn> bystander = ASSERT_RESULT(Connect());

  auto* client_service =
      cluster_->mini_tablet_server(kPgTsIndex)->server()->TEST_GetPgClientService();
  const auto num_sessions = client_service->TEST_SessionsCount();

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transactional_read_delay_ms) = kReadDelayMs;
  auto reset_delay = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transactional_read_delay_ms) = 0;
  });

  // The INSERT makes the transaction real, so the SELECT takes the delayed transactional read
  // path: it hangs in the tserver keeping the shared exchange busy, and fails when the backend
  // is killed below.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1)"));
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&conn] {
    ASSERT_NOK(conn.Fetch("SELECT * FROM t"));
  });
  // Let the read reach the tserver and mark the exchange busy.
  SleepFor(1s * kTimeMultiplier);

  ASSERT_EQ(kill(backend_pid, SIGKILL), 0);
  thread_holder.JoinAll();

  // The dead backend's session expires and its destructor runs on the scheduler IO thread.
  ASSERT_OK(WaitFor([client_service, num_sessions] {
    return client_service->TEST_SessionsCount() < num_sessions;
  }, 10s * kTimeMultiplier, "Killed backend session expired"));
  // Give the destructor time to start waiting on the busy exchange.
  SleepFor(2s * kTimeMultiplier);

  bystander.reset();
  ASSERT_OK(WaitFor([client_service, num_sessions] {
    return client_service->TEST_SessionsCount() <= num_sessions - 2;
  }, MonoDelta::FromMilliseconds(kReadDelayMs / 4), "Bystander session cleaned up"));
}

class PgSharedMemLocalReadsTest : public PgSharedMemTest {
 protected:
  // Makes all tablet leaders local to the PG session.
  size_t NumTabletServers() override {
    return 1;
  }

  int GetReadWriteTimeout() const override {
    return 60000 * kTimeMultiplier;
  }
};

// A read that runs on the session thread should not block other requests of the same session. The
// cursor keeps such a read in progress, because pggate prefetches the next page.
TEST_F_EX(PgSharedMemTest, LocalReadDoesNotBlockSession, PgSharedMemLocalReadsTest) {
  const auto kReadDelay = 5s * kTimeMultiplier;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT, PRIMARY KEY (key ASC))"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT generate_series(1, 5)"));
  ASSERT_OK(conn.Execute("CREATE TABLE other (key INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("SET yb_fetch_row_limit = 1"));

  // The INSERT makes the transaction distributed, TEST_transactional_read_delay_ms requires it.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("INSERT INTO other VALUES (1)"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT key FROM other WHERE key = 1")), 1);
  ASSERT_OK(conn.Execute("DECLARE c CURSOR FOR SELECT key FROM t ORDER BY key"));
  StringWaiterLogSink delayed_reads("TEST: Delaying transactional read");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transactional_read_delay_ms) =
      narrow_cast<int32_t>(ToMilliseconds(kReadDelay));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("FETCH c")), 1);
  const auto start = CoarseMonoClock::now();
  // The first delayed read is the FETCH itself, the second one is the prefetch of the next page.
  ASSERT_OK(WaitFor(
      [&delayed_reads] { return delayed_reads.GetEventCount() >= 2; }, 30s * kTimeMultiplier,
      "Prefetch started"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transactional_read_delay_ms) = 0;

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT key FROM other WHERE key = 1")), 1);
  ASSERT_LT(CoarseMonoClock::now() - start, kReadDelay / 2);

  // The prefetch was in progress all this time.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("FETCH c")), 2);
  ASSERT_GE(CoarseMonoClock::now() - start, kReadDelay * 3 / 4);
  ASSERT_OK(conn.CommitTransaction());
}

} // namespace yb::pgwrapper
