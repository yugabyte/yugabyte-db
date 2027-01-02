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

#include "yb/client/client.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/colocated_util.h"

#include "yb/consensus/log.h"
#include "yb/consensus/raft_consensus.h"

#include "yb/docdb/consensus_frontier.h"
#include "yb/docdb/docdb_rocksdb_util.h"

#include "yb/gutil/strings/escaping.h"
#include "yb/gutil/strings/split.h"

#include "yb/rocksdb/db.h"

#include "yb/rpc/local_call.h"
#include "yb/rpc/messenger.h"
#include "yb/rpc/rpc_context.h"
#include "yb/rpc/rpc_controller.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/tablet_service.h"
#include "yb/tserver/tserver.messages.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/errno.h"
#include "yb/util/hdr_histogram.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/metrics_writer.h"
#include "yb/util/metrics.h"
#include "yb/util/random_util.h"
#include "yb/util/range.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/stol_utils.h"
#include "yb/util/stopwatch.h"
#include "yb/util/string_case.h"
#include "yb/util/string_util.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/to_stream.h"

#include "yb/yql/pggate/pggate_flags.h"
#include "yb/yql/pggate/util/pg_wire.h"

#include "yb/yql/pgwrapper/pg_mini_test_base.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

DEFINE_test_flag(int32, scan_tests_num_rows, 0,
                 "Number of rows to load for various scanning tests, or 0 for default.");

DECLARE_bool(cleanup_intents_sst_files);
DECLARE_bool(never_fsync);
DECLARE_bool(rocksdb_use_logging_iterator);
DECLARE_bool(TEST_disable_flush_on_shutdown);
DECLARE_bool(TEST_skip_applying_truncate);
DECLARE_bool(TEST_store_apply_state_without_apply_op_id_and_log_ht);
DECLARE_bool(use_fast_backward_scan);
DECLARE_bool(ysql_catalog_preload_additional_tables);
DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_bool(ysql_enable_packed_row_for_colocated_table);
DECLARE_bool(ysql_enable_packed_row);
DECLARE_bool(ysql_use_packed_row_v2);
DECLARE_bool(ysql_use_packed_row_v2);
DECLARE_bool(ysql_yb_enable_alter_table_rewrite);
DECLARE_double(TEST_transaction_ignore_applying_probability);
DECLARE_int32(history_cutoff_propagation_interval_ms);
DECLARE_int32(master_max_concurrent_ysql_catalog_prefetches);
DECLARE_int32(max_prevs_to_avoid_seek);
DECLARE_bool(rocksdb_disable_compactions);
DECLARE_int32(retryable_request_timeout_secs);
DECLARE_int32(rocksdb_level0_file_num_compaction_trigger);
DECLARE_int32(rocksdb_max_write_buffer_number);
DECLARE_int32(rpc_workers_limit);
DECLARE_int32(TEST_inject_load_transaction_delay_ms);
DECLARE_int32(TEST_pause_and_skip_apply_intents_task_loop_ms);
DECLARE_int32(timestamp_history_retention_interval_sec);
DECLARE_int32(txn_max_apply_batch_records);
DECLARE_int64(db_block_cache_size_bytes);
DECLARE_int64(db_block_size_bytes);
DECLARE_int64(global_memstore_size_mb_max);
DECLARE_uint64(arena_warn_threshold_bytes);
DECLARE_uint64(max_clock_skew_usec);
DECLARE_uint64(sst_files_hard_limit);
DECLARE_uint64(sst_files_soft_limit);
DECLARE_uint64(TEST_inject_sleep_before_applying_intents_ms);

METRIC_DECLARE_histogram(handler_latency_yb_tserver_TabletServerService_Read);
METRIC_DECLARE_histogram(handler_latency_yb_tserver_TabletServerService_Write);
METRIC_DECLARE_entity(table);

DEFINE_RUNTIME_int32(TEST_scan_reads, 3, "Number of reads in scan tests");
DEFINE_test_flag(int32, direct_read_threads, 4, "Threads in DirectReadBenchmark.");
DEFINE_test_flag(string, direct_read_cpus, "",
    "CPUs for DirectReadBenchmark threads, e.g. 0-3 or 0,4,8,12. Thread i is pinned to the i-th "
    "CPU of the list, modulo its size. Empty means no pinning. Linux only.");
DEFINE_test_flag(int32, direct_read_seconds, 10, "Duration of DirectReadBenchmark.");
DEFINE_test_flag(int32, direct_read_retention_pause_us, 0,
    "If not zero, a DirectReadBenchmark thread calls GetRetentionDirective on the tablet in a "
    "loop, pausing this long between calls, or not at all if negative.");
DECLARE_bool(TEST_enable_sync_points);
DECLARE_bool(skip_prefix_locks);
DECLARE_bool(docdb_ht_filter_conflict_with_committed);

using namespace std::literals;

namespace yb {

extern int TEST_scan_trivial_expectation;
extern const char* TEST_scan_trivial_column;

namespace pgwrapper {

class PgSingleTServerTest : public PgMiniTestBase {
 protected:
  static constexpr const char* kDatabaseName = "testdb";

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_alter_table_rewrite) = false;
    // Disable auto analyze to prevent query plan from changing.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
    // disable skip_prefix_locks because serializable is being used
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_skip_prefix_locks) = false;
    PgMiniTestBase::SetUp();
  }

  size_t NumTabletServers() override {
    return 1;
  }

  void SetupTableAndRunBenchmark(
      const std::string& create_table_cmd, const std::string& insert_cmd,
      const std::string& select_cmd, int rows, int block_size, int reads, bool compact,
      bool aggregate) {
    auto conn = ASSERT_RESULT(Connect());
    if (use_colocation_) {
      ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 with COLOCATION = true", kDatabaseName));

      conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    }

    ASSERT_OK(conn.Execute(create_table_cmd));

    {
      auto write_histogram =
          cluster_->mini_tablet_server(0)->metric_entity().FindOrCreateMetric<Histogram>(
              &METRIC_handler_latency_yb_tserver_TabletServerService_Write)->underlying();
      auto metric_start = write_histogram->TotalSum();
      auto start = MonoTime::Now();
      auto last_row = 0;
      while (last_row < rows) {
        auto first_row = last_row + 1;
        last_row = std::min(rows, last_row + block_size);
        ASSERT_OK(conn.ExecuteFormat(insert_cmd, first_row, last_row));
      }
      auto finish = MonoTime::Now();
      auto metric_finish = write_histogram->TotalSum();
      LOG(INFO) << "Insert time: " << finish - start << ", tserver time: "
                << MonoDelta::FromMicroseconds(metric_finish - metric_start);
    }

    auto peers = ListTabletPeers(cluster_.get(), ListPeersFilter::kAll);
    for (const auto& peer : peers) {
      auto tablet = peer->shared_tablet_maybe_null();
      if (!tablet) {
        continue;
      }
      auto tp = tablet->transaction_participant();
      if (tp) {
        const auto count_intents_result = tp->TEST_CountIntents();
        const auto count_intents =
            count_intents_result.ok() ? count_intents_result->num_intents : 0;
        LOG(INFO) << peer->LogPrefix() << "Intents: " << count_intents;
      }
    }

    if (select_cmd.empty()) {
      LOG(INFO) << "Skipping read workload";
      return;
    }

    if (compact) {
      FlushAndCompactTablets();
    }

    LOG(INFO) << "Perform read. Row count: " << rows;

    if (VLOG_IS_ON(4)) {
      google::SetVLOGLevel("intent_aware_iterator", 4);
      google::SetVLOGLevel("docdb_rocksdb_util", 4);
      google::SetVLOGLevel("docdb", 4);
    }

    MeasureRead(conn, reads, aggregate, select_cmd, rows);
  }

  void MeasureRead(
      PGConn& conn, int reads, bool aggregate, const std::string& select_cmd, int64_t rows) {
    auto read_histogram =
        cluster_->mini_tablet_server(0)->metric_entity().FindOrCreateMetric<Histogram>(
            &METRIC_handler_latency_yb_tserver_TabletServerService_Read)->underlying();

    for (int i = 0; i != reads; ++i) {
      int64_t fetched_rows;
      auto metric_start = read_histogram->TotalSum();
      auto start = MonoTime::Now();
      if (aggregate) {
        fetched_rows = ASSERT_RESULT(conn.FetchRow<PGUint64>(select_cmd));
      } else {
        auto res = ASSERT_RESULT(conn.Fetch(select_cmd));
        fetched_rows = PQntuples(res.get());
      }
      auto finish = MonoTime::Now();
      auto metric_finish = read_histogram->TotalSum();
      LOG(INFO) << i << ") Full Time: " << finish - start
                << ", tserver time: " << MonoDelta::FromMicroseconds(metric_finish - metric_start)
                << ", fetched rows: " << fetched_rows;
    }
  }

  tserver::TabletServer& tablet_server() {
    return *cluster_->mini_tablet_server(0)->server();
  }

  Result<std::string> GetColocatedTableId() {
    if (!colocated_table_id_.empty()) {
      return colocated_table_id_;
    }
    auto yb_client = VERIFY_RESULT(client::YBClientBuilder()
        .add_master_server_addr(cluster_->GetMasterAddresses())
        .default_admin_operation_timeout(MonoDelta::FromSeconds(60))
        .Build(tablet_server().messenger()));
    auto tables = VERIFY_RESULT(yb_client->ListTables(/* filter= */ "", /* exclude_ysql= */ false));
    std::string colocated_table_id;
    for (const auto& table : tables) {
      if (StringEndsWith(table.table_id(), kColocationParentTableIdSuffix)) {
        colocated_table_id = table.table_id();
        break;
      }
    }
    if (colocated_table_id.empty()) {
      return STATUS(IllegalState, "Could not identify colocated table id");
    }
    colocated_table_id_ = colocated_table_id;
    return colocated_table_id;
  }

  Result<std::pair<int64_t, int64_t>> GetBlockCacheHitMissCounts() {
    auto* metric_registry = tablet_server().tablet_manager()->TEST_metric_registry();

    std::stringstream out;

    MetricPrometheusOptions opts;
    PrometheusWriter writer(&out, opts);

    RETURN_NOT_OK(metric_registry->WriteForPrometheus(&writer, opts));
    auto lines = StringSplit(out.str(), '\n');
    int64_t block_cache_hit_count = -1;
    int64_t block_cache_miss_count = -1;
    auto colocated_table_id = VERIFY_RESULT(GetColocatedTableId());
    auto try_parse_metric =
        [](const char* prefix, const std::string& line, int64_t& result) -> Status {
          if (!StringStartsWithOrEquals(line, prefix)) {
            return Status::OK();
          }
          auto items = StringSplit(line, ' ');
          if (items.size() < 3) {
            return Status::OK();
          }
          int64_t number = -1;
          try {
            number = std::stoll(items[items.size() - 2]);
          } catch (const std::exception& exc) {
            return STATUS_FORMAT(InvalidArgument, "Error parsing metric from line: $0", line);
          }
          if (result != -1) {
            return STATUS_FORMAT(
                IllegalState,
                "Duplicate values for metric with prefix '$0': $1 vs $2",
                prefix, result, number);
          }
          result = number;
          return Status::OK();
        };
    for (const auto& line : lines) {
      if (line.find(colocated_table_id) != std::string::npos) {
        RETURN_NOT_OK(
            try_parse_metric("rocksdb_block_cache_data_hit{", line, block_cache_hit_count));
        RETURN_NOT_OK(
            try_parse_metric("rocksdb_block_cache_data_miss{", line, block_cache_miss_count));
      }
    }
    LOG(INFO) << "Data block cache hit count: " << block_cache_hit_count
              << ", miss count: " << block_cache_miss_count;
    SCHECK_GE(block_cache_hit_count, 0, IllegalState,
              "Data block cache hit metric not found for colocated table");
    SCHECK_GE(block_cache_miss_count, 0, IllegalState,
              "Data block cache miss metric not found for colocated table");
    return std::make_pair(block_cache_hit_count, block_cache_miss_count);
  }

  void TestIndexScan(int fetch_column_idx);

  bool use_colocation_ = true;

 private:
  std::string colocated_table_id_;
};

TEST_F(PgSingleTServerTest, ManyRowsInsert) {
  constexpr int kRows = RegularBuildVsDebugVsSanitizers(100000, 10000, 1000);
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY)"));

  auto start = MonoTime::Now();
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT generate_series(1, $0)", kRows));
  auto finish = MonoTime::Now();
  LOG(INFO) << "Time: " << finish - start;
}

// Exercises the aggregate-private arena recycling path in DocExprExecutor via
// the YSQL aggregate-pushdown route. Many large varchar rows would otherwise
// grow a single arena well past the warning threshold.
TEST_F(PgSingleTServerTest, AggregateArenaReset) {
  constexpr int kNumRows = 1000;
  constexpr size_t kValueLen = 1000;

  use_colocation_ = false;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE tbl (k INT PRIMARY KEY, v TEXT) SPLIT INTO 1 TABLETS"));

  std::string expected_min;
  for (int i = 0; i < kNumRows; ++i) {
    auto v = RandomHumanReadableString(kValueLen);
    if (expected_min.empty() || v < expected_min) {
      expected_min = v;
    }
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO tbl (k, v) VALUES ($0, '$1')", i, v));
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_arena_warn_threshold_bytes) = 256 * 1024;
  StringWaiterLogSink arena_warning_sink("exceeded warning threshold");
  auto actual_min = ASSERT_RESULT(conn.FetchRow<std::string>("SELECT min(v) FROM tbl"));
  ASSERT_EQ(expected_min, actual_min);

  ASSERT_EQ(arena_warning_sink.GetEventCount(), 0);
}

class PgMiniBigPrefetchTest : public PgSingleTServerTest {
 public:
  Status SetupConnection(PGConn* conn) const override {
    return conn->Execute("SET yb_fetch_row_limit = 20000000");
  }

  void Run(int rows, int block_size, int reads, bool compact = false, bool select = false) {
    const std::string create_cmd = "CREATE TABLE t (a int PRIMARY KEY)";
    const std::string insert_cmd = "INSERT INTO t SELECT generate_series($0, $1)";
    const std::string select_cmd = select ? "SELECT * FROM t" : "SELECT count(*) FROM t";
    SetupTableAndRunBenchmark(
        create_cmd, insert_cmd, select_cmd, rows, block_size, reads, compact,
        /* aggregate = */ !select);
  }
};

class PgMiniSmallMemstoreAndCacheTest : public PgSingleTServerTest {
  void OverrideMiniClusterOptions(MiniClusterOptions* options) override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_global_memstore_size_mb_max) = 16;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_cache_size_bytes) = 32 * 1024 * 1024;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_max_write_buffer_number) = 2;
  }
};

TEST_F_EX(PgSingleTServerTest, BigRead, PgMiniBigPrefetchTest) {
  constexpr int kRows = RegularBuildVsDebugVsSanitizers(1000000, 100000, 10000);
  constexpr int kBlockSize = 1000;
  constexpr int kReads = 3;

  Run(kRows, kBlockSize, kReads);
}

TEST_F_EX(PgSingleTServerTest, BigReadWithCompaction,
          PgMiniBigPrefetchTest) {
  constexpr int kRows = RegularBuildVsDebugVsSanitizers(1000000, 100000, 10000);
  constexpr int kBlockSize = 1000;
  constexpr int kReads = 3;

  Run(kRows, kBlockSize, kReads, /* compact= */ true);
}

TEST_F_EX(PgSingleTServerTest, SmallRead, PgMiniBigPrefetchTest) {
  constexpr int kRows = 10;
  constexpr int kBlockSize = kRows;
  constexpr int kReads = 1;

  Run(kRows, kBlockSize, kReads);
}

namespace {

Result<std::vector<int>> ParseCpuList(const std::string& str) {
  std::vector<int> result;
  for (const auto& part : StringSplit(str, ',')) {
    if (part.empty()) {
      continue;
    }
    auto dash = part.find('-');
    auto first = VERIFY_RESULT(CheckedStoi(part.substr(0, dash)));
    auto last = dash == std::string::npos
        ? first : VERIFY_RESULT(CheckedStoi(part.substr(dash + 1)));
    for (auto cpu = first; cpu <= last; ++cpu) {
      result.push_back(cpu);
    }
  }
  return result;
}

Status PinCurrentThread(int cpu) {
#ifdef __linux__
  SCHECK_BOUNDS(cpu, 0, CPU_SETSIZE - 1, InvalidArgument, "CPU out of range");
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  if (sched_setaffinity(0, sizeof(set), &set) != 0) {
    return STATUS_FROM_ERRNO(Format("Pin to CPU $0", cpu), errno);
  }
#endif
  return Status::OK();
}

// Serves the read the way a local RPC call would, but on the calling thread.
Status DirectRead(
    tserver::TabletServiceImpl& service, rpc::Messenger& messenger,
    const tserver::ReadRequestMsg& req) {
  static const rpc::RemoteMethod kReadMethod("yb.tserver.TabletServerService", "Read");
  ThreadSafeArena arena;
  auto& resp = *arena.NewArenaObject<tserver::ReadResponseMsg>();
  rpc::RpcController controller;
  controller.set_timeout(10s);
  std::atomic<bool> done{false};
  auto call = std::make_shared<rpc::LocalOutboundCall>(
      kReadMethod, /* outbound_call_metrics= */ nullptr, rpc::AnyMessagePtr(&resp), &controller,
      messenger.rpc_metrics(), [&done] { done.store(true, std::memory_order_release); },
      /* callback_thread_pool= */ nullptr);
  RETURN_NOT_OK(call->SetRequestParam(
      rpc::AnyMessageConstPtr(&req), /* sidecars= */ nullptr, /* mem_tracker= */ nullptr));
  call->SetQueued();
  [[maybe_unused]] auto sent = call->SetSent();
  rpc::RpcContext context(call->CreateLocalInboundCall(
      /* call_state_listener_factory= */ nullptr, /* buffers_holder= */ nullptr));
  service.Read(&req, &resp, std::move(context));
  while (!done.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  if (resp.has_error()) {
    return STATUS_FORMAT(RuntimeError, "Read failed: $0", resp.error().ShortDebugString());
  }
  // An RPC-level failure responds without filling the response.
  SCHECK_EQ(resp.pgsql_batch().size(), 1U, RuntimeError, "Read failed at RPC level");
  return Status::OK();
}

// Returns the tserver read request of a point read on table_id by the query.
Result<tserver::ReadRequestPB> CaptureRead(
    PGConn& conn, const TableId& table_id, const std::string& query) {
  tserver::ReadRequestPB captured;
  {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
    SyncPointScope sync_point;
    sync_point->SetCallBack("TabletServiceImpl::Read", [&captured, &table_id](void* arg) {
      auto& req = *static_cast<tserver::ReadRequestMsg*>(arg);
      if (!req.pgsql_batch().empty() && req.pgsql_batch().front().table_id() == table_id) {
        req.ToGoogleProtobuf(&captured);
      }
    });
    sync_point->EnableProcessing();
    RETURN_NOT_OK(conn.Fetch(query));
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = false;
  SCHECK_EQ(captured.pgsql_batch_size(), 1, IllegalState, captured.ShortDebugString());
  return captured;
}

void SetReadKey(tserver::ReadRequestMsg& req, Slice key) {
  auto& batch = req.mutable_pgsql_batch()->front();
  batch.mutable_ybctid_column_value()->mutable_value()->ref_binary_value(key);
  batch.mutable_batch_arguments()->front().mutable_ybctid()->mutable_value()
      ->ref_binary_value(key);
}

} // namespace

// Point reads that call TabletServiceImpl::Read directly from the benchmark threads, without
// Postgres, the RPC layer or thread pools, so that per-read shared state in the tserver dominates.
TEST_F(PgSingleTServerTest, DirectReadBenchmark) {
  constexpr int kRows = RegularBuildVsDebugVsSanitizers(100000, 10000, 1000);
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE kv (k INT, v INT, PRIMARY KEY (k HASH)) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO kv SELECT i, i FROM generate_series(1, $0) i", kRows));
  ASSERT_OK(cluster_->FlushTablets());
  auto table_id = ASSERT_RESULT(GetTableIDFromTableName("kv"));

  auto captured = ASSERT_RESULT(CaptureRead(conn, table_id, "SELECT v FROM kv WHERE k = 1"));
  // The benchmark threads replace the key in the ybctid batch argument.
  ASSERT_EQ(captured.pgsql_batch(0).batch_arguments_size(), 1) << captured.ShortDebugString();
  ASSERT_TRUE(captured.pgsql_batch(0).has_ybctid_column_value()) << captured.ShortDebugString();
  LOG(INFO) << "Captured read: " << captured.ShortDebugString();

  auto* server = cluster_->mini_tablet_server(0)->server();
  auto service = server->TEST_GetTabletServerService();
  ASSERT_NE(service, nullptr);
  auto& messenger = *server->messenger();

  std::vector<std::string> keys;
  for (const auto& hex : ASSERT_RESULT(conn.FetchRows<std::string>(
           "SELECT encode(ybctid, 'hex') FROM kv"))) {
    keys.push_back(a2b_hex(hex));
  }
  ASSERT_EQ(keys.size(), kRows);

  // A replayed read keeps the captured hash code, so check over RPC that other keys still find
  // their rows. The row count leads the rows sidecar.
  auto proxy = cluster_->GetTServerProxy<tserver::TabletServerServiceProxy>(0);
  for (const auto& key : {keys.front(), keys.back()}) {
    ThreadSafeArena arena;
    tserver::ReadRequestMsg req(&arena, captured);
    SetReadKey(req, key);
    tserver::ReadRequestPB req_pb;
    req.ToGoogleProtobuf(&req_pb);
    tserver::ReadResponsePB resp;
    rpc::RpcController controller;
    controller.set_timeout(10s);
    ASSERT_OK(proxy.Read(req_pb, &resp, &controller));
    ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
    ASSERT_EQ(resp.pgsql_batch_size(), 1) << resp.ShortDebugString();
    auto rows_data = ASSERT_RESULT(
        controller.ExtractSidecar(resp.pgsql_batch(0).rows_data_sidecar()));
    auto cursor = rows_data.AsSlice();
    ASSERT_EQ(ASSERT_RESULT(pggate::PgWire::CheckedReadNumber<int64_t>(&cursor)), 1);
  }

  auto cpus = ASSERT_RESULT(ParseCpuList(FLAGS_TEST_direct_read_cpus));
  std::atomic<size_t> total_reads{0};
  std::atomic<size_t> failed_reads{0};
  TestThreadHolder thread_holder;
  auto& stop = thread_holder.stop_flag();
  for (int i = 0; i != FLAGS_TEST_direct_read_threads; ++i) {
    thread_holder.AddThreadFunctor(
        [i, &cpus, &captured, &keys, &stop, &total_reads, &failed_reads, &service, &messenger] {
      if (!cpus.empty()) {
        ASSERT_OK(PinCurrentThread(cpus[i % cpus.size()]));
      }
      ThreadSafeArena arena;
      tserver::ReadRequestMsg req(&arena, captured);
      std::minstd_rand rng(i + 1);
      size_t reads = 0;
      while (!stop.load(std::memory_order_acquire)) {
        SetReadKey(req, keys[rng() % keys.size()]);
        auto status = DirectRead(*service, messenger, req);
        if (!status.ok()) {
          if (failed_reads.fetch_add(1) == 0) {
            LOG(WARNING) << "Read failed: " << status;
          }
        }
        ++reads;
      }
      total_reads += reads;
    });
  }
  std::atomic<size_t> retention_calls{0};
  if (FLAGS_TEST_direct_read_retention_pause_us != 0) {
    tablet::TabletPtr tablet;
    for (const auto& peer : ListTabletPeers(cluster_.get(), ListPeersFilter::kAll)) {
      if (peer->tablet_metadata()->table_id() == table_id) {
        tablet = ASSERT_RESULT(peer->shared_tablet());
      }
    }
    ASSERT_NE(tablet, nullptr);
    thread_holder.AddThreadFunctor([tablet, &stop, &retention_calls] {
      auto pause = std::chrono::microseconds(FLAGS_TEST_direct_read_retention_pause_us);
      while (!stop.load(std::memory_order_acquire)) {
        tablet->RetentionPolicy()->GetRetentionDirective();
        ++retention_calls;
        if (pause.count() > 0) {
          std::this_thread::sleep_for(pause);
        }
      }
    });
  }
  auto duration = MonoDelta::FromSeconds(FLAGS_TEST_direct_read_seconds);
  thread_holder.WaitAndStop(duration.ToSteadyDuration());
  LOG(INFO) << "Direct reads: threads=" << FLAGS_TEST_direct_read_threads
            << " cpus=" << FLAGS_TEST_direct_read_cpus
            << " reads/s=" << total_reads.load() / duration.ToSeconds()
            << " retention_calls/s=" << retention_calls.load() / duration.ToSeconds()
            << " failed=" << failed_reads.load();
  ASSERT_EQ(failed_reads.load(), 0);
}

// A read returns the tablet's committed Raft config only to a client whose config is older.
TEST_F(PgSingleTServerTest, ReadReturnsConsensusInfoToStaleClient) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE kv (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO kv VALUES (1, 1)"));
  auto table_id = ASSERT_RESULT(GetTableIDFromTableName("kv"));
  auto captured = ASSERT_RESULT(CaptureRead(conn, table_id, "SELECT v FROM kv WHERE k = 1"));
  auto peer = ASSERT_RESULT(cluster_->mini_tablet_server(0)->server()->tablet_manager()
      ->GetServingTablet(captured.tablet_id()));
  const auto config_index =
      ASSERT_RESULT(peer->GetRaftConsensus())->CommittedConfig().committed_op_index();
  LOG(INFO) << "Client config index: " << captured.raft_config_opid_index()
            << ", committed: " << config_index;

  auto proxy = cluster_->GetTServerProxy<tserver::TabletServerServiceProxy>(0);
  for (auto stale : {false, true}) {
    auto req = captured;
    req.set_raft_config_opid_index(config_index - stale);
    tserver::ReadResponsePB resp;
    rpc::RpcController controller;
    controller.set_timeout(10s);
    ASSERT_OK(proxy.Read(req, &resp, &controller));
    ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
    if (!stale) {
      ASSERT_FALSE(resp.has_tablet_consensus_info()) << resp.ShortDebugString();
      continue;
    }
    const auto& info = resp.tablet_consensus_info();
    ASSERT_EQ(info.tablet_id(), captured.tablet_id());
    ASSERT_EQ(info.consensus_state().config().committed_op_index(), config_index);
    ASSERT_EQ(info.consensus_state().config().peers_size(), 1) << info.ShortDebugString();
  }
}

namespace {

constexpr int kReleaseNumScanRows = 1000000;
constexpr int kDebugNumScanRows = 100000;
constexpr int kSanitizerNumScanRows = 10000;

int NumScanRows() {
  auto n = FLAGS_TEST_scan_tests_num_rows;
  if (!n) {
    n = RegularBuildVsDebugVsSanitizers(
        kReleaseNumScanRows, kDebugNumScanRows, kSanitizerNumScanRows);
  }
  CHECK_GE(n, 0);
  return n;
}

constexpr int kScanBlockSize = 1000;

std::string CreateTableWithNValuesCommand(
    int num_columns, int num_keys = 1, int num_text_keys = 0) {
  std::string result = "CREATE TABLE t (";
  std::string pk = "";
  for (auto column : Range(num_keys + num_columns)) {
    if (column != 0) {
      result += ", ";
    }
    if (column < num_keys) {
      auto key_name = Format("k$0", column);
      if (column >= num_text_keys) {
        result += key_name + " INT";
      } else {
        result += key_name + " TEXT";
      }
      if (!pk.empty()) {
        pk += ", ";
      }
      pk += key_name;
    } else {
      result += Format("c$0 INT", column - num_keys);
    }
  }
  if (!pk.empty()) {
    result += ", PRIMARY KEY (" + pk + ")";
  }
  result += ")";
  return result;
}

constexpr int kValueRange = 100000000;

std::string InsertNValuesCommand(int num_columns, int num_text_columns = 0) {
  std::string result = "INSERT INTO t VALUES (";
  for (int i = 0; i != num_columns; ++i) {
    std::string column_value = i == 0 ? "generate_series($0, $1)"
                                      : Format("trunc(random()*$0)", kValueRange);
    if (i < num_text_columns) {
      column_value = Format("CONCAT('$0', $1)", RandomHumanReadableString(32), column_value);
    }
    if (i != 0) {
      result += ", ";
    }
    result += column_value;
  }
  result += ")";
  return result;
}

} // namespace

TEST_F_EX(PgSingleTServerTest, Scan, PgMiniBigPrefetchTest) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row_for_colocated_table) = false;
  Run(NumScanRows(), kScanBlockSize, FLAGS_TEST_scan_reads, /* compact= */ false,
      /* select= */ true);
}

TEST_F_EX(PgSingleTServerTest, ScanWithPackedRow, PgMiniBigPrefetchTest) {
  constexpr int kNumColumns = 10;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row_for_colocated_table) = true;

  auto create_cmd = CreateTableWithNValuesCommand(kNumColumns);
  auto insert_cmd = InsertNValuesCommand(kNumColumns);
  const std::string select_cmd = "SELECT * FROM t";
  SetupTableAndRunBenchmark(
      create_cmd, insert_cmd, select_cmd, NumScanRows(), kScanBlockSize, FLAGS_TEST_scan_reads,
      /* compact= */ false, /* aggregate= */ false);
}

TEST_F_EX(PgSingleTServerTest, ScanWithChoices, PgMiniBigPrefetchTest) {
  constexpr int kNumColumns = 3;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row_for_colocated_table) = true;

  auto create_cmd = CreateTableWithNValuesCommand(kNumColumns, 2);
  auto insert_cmd = InsertNValuesCommand(kNumColumns + 1);
  const std::string select_cmd = Format("SELECT COUNT(*) FROM t WHERE k1 > $0", kValueRange / 2);
  SetupTableAndRunBenchmark(
      create_cmd, insert_cmd, select_cmd, NumScanRows(), kScanBlockSize, FLAGS_TEST_scan_reads,
      /* compact= */ false, /* aggregate= */ true);
}

TEST_F_EX(PgSingleTServerTest, ScanWithTextChoices, PgMiniBigPrefetchTest) {
  constexpr int kNumColumns = 3;
  constexpr int kNumTextColumns = 1;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row_for_colocated_table) = true;

  auto create_cmd = CreateTableWithNValuesCommand(kNumColumns, 2, kNumTextColumns);
  auto insert_cmd = InsertNValuesCommand(kNumColumns + 1, kNumTextColumns);
  const std::string select_cmd = Format("SELECT COUNT(*) FROM t WHERE k1 > $0", kValueRange / 2);
  SetupTableAndRunBenchmark(
      create_cmd, insert_cmd, select_cmd, NumScanRows(), kScanBlockSize, FLAGS_TEST_scan_reads,
      /* compact= */ false, /* aggregate= */ true);
}

// Verifies that the hybrid time SST file filter lets conflict resolution skip files whose records
// all predate the transaction's read time. After the base data set is flushed into SST files, all
// of its rows are updated. Each update runs conflict resolution against committed records, which
// seeks the (existing) row in the regular DB. With the filter off that seek reads a data block of
// the flushed file; with the filter on the whole file is skipped because its largest hybrid time
// precedes the update's read time.
//
// The check is comparative and self-contained: the same update runs twice, once with the filter
// enabled and once with it disabled, and the two block cache deltas are compared. Comparing deltas
// measured under identical conditions removes the dependence on absolute counts that made earlier
// revisions of this test fail when the runtime environment changed.
//
// The data block size is set to one row per block, so each conflict check reads exactly one
// distinct data block; the difference between the two deltas is therefore the number of rows, with
// no dependence on packed-row size or build type. Each update runs inside a transaction that is
// rolled back, so it commits no data and leaves no new SST file behind, and both runs start from
// exactly the same on-disk state. Background compactions are disabled (before the colocated tablet
// is opened, since the flag is read only at open time), so no compaction can read data blocks and
// pollute the deltas.
TEST_F_EX(PgSingleTServerTest, HybridTimeFilterDuringConflictResolution,
          PgMiniSmallMemstoreAndCacheTest) {
  constexpr int kNumColumns = 10;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row_for_colocated_table) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_use_packed_row_v2) = false;
  // Put one row in each data block so that every conflict check reads exactly one distinct block.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_size_bytes) = 1;
  // Disable background compactions so they cannot read data blocks and pollute the block cache
  // deltas measured below. The flag is read when the tablet's RocksDB is opened, so it must be set
  // before the table (and its colocated tablet) is created.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;

  // A small data set is enough for the comparative check; one row per block keeps it light.
  const int num_rows = NumScanRows() / 100;

  auto create_cmd = CreateTableWithNValuesCommand(kNumColumns);
  auto insert_cmd = InsertNValuesCommand(kNumColumns);
  SetupTableAndRunBenchmark(
      create_cmd, insert_cmd, /* select_cmd= */ "", num_rows, kScanBlockSize,
      FLAGS_TEST_scan_reads, /* compact= */ false, /* aggregate= */ false);

  // Flush the base data so it all lives in SST files whose hybrid times precede any later
  // transaction. The updates below roll back, so they add no committed data and hence no new file.
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));

  // Updates every row inside a transaction that is rolled back and returns the resulting block
  // cache data hit + miss delta on the colocated table. Rolling back keeps the on-disk state
  // identical between calls, so the only difference between the two deltas is the conflict
  // resolution behavior controlled by the filter.
  auto measure_probe_batch = [&](bool enable_filter) -> Result<int64_t> {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_docdb_ht_filter_conflict_with_committed) = enable_filter;
    RETURN_NOT_OK(WaitForAllIntentsApplied(cluster_.get()));
    RETURN_NOT_OK(cluster_->FlushTablets());

    auto [hit_before, miss_before] = VERIFY_RESULT(GetBlockCacheHitMissCounts());
    RETURN_NOT_OK(conn.Execute("BEGIN"));
    auto update_status = conn.Execute("UPDATE t SET c0 = c0 + 1");
    RETURN_NOT_OK(conn.Execute("ROLLBACK"));
    RETURN_NOT_OK(update_status);

    auto [hit_after, miss_after] = VERIFY_RESULT(GetBlockCacheHitMissCounts());
    auto delta = (hit_after - hit_before) + (miss_after - miss_before);
    LOG(INFO) << "Filter " << (enable_filter ? "on" : "off") << ": block cache data access delta "
              << delta << " (hit " << hit_after - hit_before << ", miss "
              << miss_after - miss_before << ")";
    return delta;
  };

  auto delta_without_filter = ASSERT_RESULT(measure_probe_batch(/* enable_filter= */ false));
  auto delta_with_filter = ASSERT_RESULT(measure_probe_batch(/* enable_filter= */ true));

  // Both runs read the current value of every updated row. The run with the filter disabled
  // additionally reads one data block per conflict check, and with one row per block that is one
  // block per row. If the filter stops skipping files the two deltas become equal and this fails.
  ASSERT_GE(delta_without_filter - delta_with_filter, num_rows);
}

TEST_F_EX(PgSingleTServerTest, ScanWithLowerLimit, PgMiniBigPrefetchTest) {
  constexpr int kNumColumns = 5;

  auto create_cmd = CreateTableWithNValuesCommand(kNumColumns);
  auto insert_cmd = InsertNValuesCommand(kNumColumns);
  const std::string select_cmd = "SELECT * FROM t WHERE k0 > 0";
  SetupTableAndRunBenchmark(
      create_cmd, insert_cmd, select_cmd, NumScanRows(), kScanBlockSize, FLAGS_TEST_scan_reads,
      /* compact= */ false, /* aggregate = */ false);
}

void PgSingleTServerTest::TestIndexScan(int fetch_column_idx) {
  constexpr int kNumColumns = 2;

  auto create_cmd = CreateTableWithNValuesCommand(kNumColumns, 0) + ";";
  create_cmd += "CREATE INDEX ON t (c0 ASC);";
  auto insert_cmd = InsertNValuesCommand(kNumColumns - 1);
  const std::string select_cmd = Format("SELECT c$0 FROM t WHERE c0 > 0", fetch_column_idx);
  SetupTableAndRunBenchmark(
      create_cmd, insert_cmd, select_cmd, NumScanRows() / 2, kScanBlockSize, FLAGS_TEST_scan_reads,
      /* compact= */ false, /* aggregate = */ false);
}

TEST_F_EX(PgSingleTServerTest, IndexScan, PgMiniBigPrefetchTest) {
  use_colocation_ = true;
  TestIndexScan(0);
}

TEST_F_EX(PgSingleTServerTest, IndexScanNoColocation, PgMiniBigPrefetchTest) {
  use_colocation_ = false;
  TestIndexScan(1);
}

TEST_F_EX(PgSingleTServerTest, ScanWithCompaction, PgMiniBigPrefetchTest) {
  Run(NumScanRows(), kScanBlockSize, FLAGS_TEST_scan_reads, /* compact= */ true,
      /* select= */ true);
}

TEST_F_EX(PgSingleTServerTest, ScanSkipPK, PgMiniBigPrefetchTest) {
  const auto num_rows = NumScanRows() / 2;
  constexpr int kNumKeyColumns = 5;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row_for_colocated_table) = true;

  std::string create_cmd = "CREATE TABLE t (";
  std::string pk = "";
  std::string insert_cmd = "INSERT INTO t VALUES (";
  for (const auto column : Range(kNumKeyColumns)) {
    create_cmd += Format("r$0 TEXT, ", column);
    if (!pk.empty()) {
      pk += ", ";
    }
    pk += Format("r$0", column);
    insert_cmd += "MD5(random()::text), ";
  }
  create_cmd += "value INT, PRIMARY KEY (" + pk + "))";
  insert_cmd += "generate_series($0, $1))";
  const std::string select_cmd = "SELECT value FROM t";
  SetupTableAndRunBenchmark(
      create_cmd, insert_cmd, select_cmd, num_rows, kScanBlockSize, FLAGS_TEST_scan_reads,
      /* compact= */ false, /* aggregate = */ false);
}

TEST_F_EX(PgSingleTServerTest, ScanBigPK, PgMiniBigPrefetchTest) {
  const auto num_rows = NumScanRows() / 4;
  constexpr auto kNumRepetitions = 10;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row_for_colocated_table) = true;

  std::string create_cmd = "CREATE TABLE t (k TEXT PRIMARY KEY, value INT)";
  std::string insert_cmd = "INSERT INTO t (k, value) VALUES (";
  for (const auto i : Range(kNumRepetitions)) {
    if (i) {
      insert_cmd += "||";
    }
    insert_cmd += "md5(random()::TEXT)";
  }
  insert_cmd += ", generate_series($0, $1))";
  const std::string select_cmd = "SELECT k FROM t";
  SetupTableAndRunBenchmark(
      create_cmd, insert_cmd, select_cmd, num_rows, kScanBlockSize, FLAGS_TEST_scan_reads,
      /* compact= */ false, /* aggregate = */ false);
}

TEST_F_EX(PgSingleTServerTest, ScanComplexPK, PgMiniBigPrefetchTest) {
  const auto num_rows = NumScanRows() / 2;
  constexpr int kNumKeyColumns = 10;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row_for_colocated_table) = true;

  std::string create_cmd = "CREATE TABLE t (";
  std::string pk = "";
  std::string insert_cmd = "INSERT INTO t VALUES (generate_series($0, $1)";
  for (const auto column : Range(kNumKeyColumns)) {
    create_cmd += Format("r$0 INT, ", column);
    if (!pk.empty()) {
      pk += ", ";
    }
    pk += Format("r$0", column);
    insert_cmd += ", trunc(random()*100000000)";
  }
  create_cmd += "value INT, PRIMARY KEY (" + pk + "))";
  insert_cmd += ")";
  const std::string select_cmd = "SELECT * FROM t";
  SetupTableAndRunBenchmark(
      create_cmd, insert_cmd, select_cmd, num_rows, kScanBlockSize, FLAGS_TEST_scan_reads,
      /* compact= */ false, /* aggregate = */ false);
}

TEST_F_EX(PgSingleTServerTest, ScanSkipValues, PgMiniBigPrefetchTest) {
  const auto num_rows = NumScanRows() / 4;
  constexpr auto kNumExtraColumns = 10;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row_for_colocated_table) = true;

  std::string create_cmd = "CREATE TABLE t (k INT PRIMARY KEY, value INT";
  std::string insert_cmd = "INSERT INTO t (k, value";
  std::string insert_cmd_suffix;
  for (const auto i : Range(kNumExtraColumns)) {
    create_cmd += Format(", extra_value$0 TEXT", i);
    insert_cmd += Format(", extra_value$0", i);
    insert_cmd_suffix += ", md5(random()::TEXT)";
  }
  create_cmd += ")";
  insert_cmd += ") VALUES (generate_series($0, $1), trunc(random()*100000000)";
  insert_cmd += insert_cmd_suffix;
  insert_cmd += ")";
  const std::string select_cmd = "SELECT value FROM t";
  SetupTableAndRunBenchmark(
      create_cmd, insert_cmd, select_cmd, num_rows, kScanBlockSize, FLAGS_TEST_scan_reads,
      /* compact= */ false, /* aggregate = */ false);
}

TEST_F(PgSingleTServerTest, ScanOneColumn) {
  const auto num_rows = NumScanRows();

  std::string create_cmd = "CREATE TABLE t (k BIGINT, PRIMARY KEY (k ASC));";
  std::string insert_cmd = "INSERT INTO t (k) VALUES (generate_series($0, $1))";
  const std::string select_cmd = "SELECT k FROM t WHERE k > 0";
  SetupTableAndRunBenchmark(
      create_cmd, insert_cmd, select_cmd, num_rows, kScanBlockSize, FLAGS_TEST_scan_reads,
      /* compact= */ false, /* aggregate = */ false);
}

TEST_F(PgSingleTServerTest, BigValue) {
  constexpr size_t kValueSize = 32_MB;
  constexpr int kKey = 42;
  const std::string kValue = RandomHumanReadableString(kValueSize);

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (a int PRIMARY KEY, b TEXT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t VALUES ($0, '$1')", kKey, kValue));

  auto start = MonoTime::Now();
  auto result = ASSERT_RESULT(conn.FetchRow<std::string>(
      Format("SELECT md5(b) FROM t WHERE a = $0", kKey)));
  auto finish = MonoTime::Now();
  LOG(INFO) << "Passed: " << finish - start << ", result: " << result;
}

class PgSmallPrefetchTest : public PgSingleTServerTest {
 protected:
  Status SetupConnection(PGConn* conn) const override {
    return conn->Execute("SET yb_fetch_row_limit = 1");
  }

  void Run(int rows, int block_size, int reads) {
    const std::string create_cmd = "CREATE TABLE t (a int PRIMARY KEY)";
    const std::string insert_cmd = "INSERT INTO t SELECT generate_series($0, $1)";
    const std::string select_cmd = "SELECT * from t where a in (SELECT generate_series(1, 10000))";
    SetupTableAndRunBenchmark(
        create_cmd, insert_cmd, select_cmd, rows, block_size, reads, /* compact = */ true,
        /* aggregate = */ false);
  }
};

TEST_F_EX(PgSingleTServerTest, SingleRowScan, PgSmallPrefetchTest) {
  constexpr int kRows = RegularBuildVsDebugVsSanitizers(10000, 1000, 100);
  constexpr int kBlockSize = 100;
  constexpr int kReads = 3;

  Run(kRows, kBlockSize, kReads);
}

TEST_F_EX(
    PgSingleTServerTest, TestPagingInSerializableIsolation,
    PgSmallPrefetchTest) {
  // This test is related to #14284, #13041. As part of a regression, the read time set in the
  // paging state returned by the tserver to YSQL, was sent back by YSQL in subsequent read
  // requests even for serializable isolation level. This is only correct for the other isolation
  // levels. In serializable isolation level, a read time is invalid since each read is supposed to
  // read and lock the latest data. This resulted in the tserver crashing with -
  // "Read time should NOT be specified for serializable isolation level".
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE test (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO test SELECT GENERATE_SERIES(1, 10)"));

  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL SERIALIZABLE"));
  ASSERT_OK(conn.Execute("DECLARE c CURSOR FOR SELECT * FROM test"));
  ASSERT_OK(conn.Fetch("FETCH c"));
  ASSERT_OK(conn.Fetch("FETCH c"));
  ASSERT_OK(conn.Execute("COMMIT"));

  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL SERIALIZABLE"));
  ASSERT_OK(conn.Fetch("SELECT * FROM test"));
  ASSERT_OK(conn.Execute("COMMIT"));
}

TEST_F_EX(
    PgSingleTServerTest, TestDeferrablePagingInSerializableIsolation,
    PgSmallPrefetchTest) {
  // Caution: this number of rows is much smaller than that in most other tests in this file.
  const auto num_rows = 4;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE test (key INT PRIMARY KEY, v INT)"));
  for (auto i = 0; i < num_rows; ++i) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO test VALUES ($0, $1)", i, 0));
  }

  constexpr auto kWriteNumIterations = 1000u;

  CountDownLatch sync_start_latch(2);
  std::atomic<size_t> num_write_iterations{0};
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor(
      [this, &stop = thread_holder.stop_flag(), &num_write_iterations, &sync_start_latch]() {
        auto write_conn = ASSERT_RESULT(Connect());
        sync_start_latch.CountDown();
        sync_start_latch.Wait();
        while (!stop.load(std::memory_order_acquire)) {
          ASSERT_OK(write_conn.Execute("UPDATE test SET v=0"));
          ASSERT_OK(write_conn.Execute("UPDATE test SET v=1"));
          num_write_iterations.fetch_add(2, std::memory_order_acq_rel);
        }
      });

  // Since each DEFERRABLE waits for max_clock_skew_usec, set it to a low value to avoid a
  // very large test time.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_clock_skew_usec) = 2000;

  constexpr auto kReadNumIterations = 1000u;
  auto read_conn = ASSERT_RESULT(Connect());
  sync_start_latch.CountDown();
  sync_start_latch.Wait();
  for (auto i = 0u; i < kReadNumIterations ||
          num_write_iterations.load(std::memory_order_acquire) < kWriteNumIterations; ++i) {
    ASSERT_OK(read_conn.Execute(
        "BEGIN TRANSACTION ISOLATION LEVEL SERIALIZABLE, READ ONLY, DEFERRABLE"));

    auto res = ASSERT_RESULT(read_conn.FetchMatrix("SELECT v FROM test", num_rows, 1));

    // Ensure that all rows in the table have the same value.
    auto common_value_for_all_rows = ASSERT_RESULT(GetValue<int32_t>(res.get(), 0, 0));
    for (auto j = 1; i < num_rows; ++i) {
      ASSERT_EQ(common_value_for_all_rows, ASSERT_RESULT(GetValue<int32_t>(res.get(), j, 0)));
    }
    ASSERT_OK(read_conn.Execute("COMMIT"));
  }
}

// Microbenchmark, see
// https://github.com/yugabyte/benchbase/blob/main/config/yugabyte/scan_workloads/yb_colocated/
// scanG7_colo_pkey_rangescan_fullTableScan_increasingColumn.yaml
TEST_F(PgSingleTServerTest, YB_DISABLE_TEST(PerfScanG7RangePK100Columns)) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row_for_colocated_table) = true;

  constexpr auto kNumColumns = 100;
  const auto num_rows = RegularBuildVsDebugVsSanitizers(10'000, 1000, 100);
  constexpr auto kNumScansPerIteration = 10;
  constexpr auto kNumIterations = 3;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 with colocated=true", kDatabaseName));
  conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));

  {
    std::string create_stmt = "CREATE TABLE t(col_bigint_id_1 bigint,";
    for (int i = 1; i <= kNumColumns; ++i) {
      create_stmt += Format("col_bigint_$0 bigint, ", i);
    }
    create_stmt += "PRIMARY KEY(col_bigint_id_1 ASC));";
    ASSERT_OK(conn.Execute(create_stmt));
  }

  ASSERT_OK(
      conn.Execute("CREATE FUNCTION random_between(low INT, high INT) RETURNS INT AS \n"
                   "$$\n"
                   "BEGIN\n"
                   "   RETURN floor(random()*(high-low+1)+low);\n"
                   "END;\n"
                   "$$ LANGUAGE plpgsql STRICT;"));

  {
    LOG(INFO) << "Loading data...";

    Stopwatch s(Stopwatch::ALL_THREADS);
    s.start();

    std::string load_stmt = "INSERT INTO t SELECT i";
    for (int i = 1; i <= kNumColumns; ++i) {
      load_stmt += ", random_between(1, 1000000)";
    }
    load_stmt += Format(" FROM generate_series(1, $0) as i;", num_rows);
    ASSERT_OK(conn.ExecuteFormat(load_stmt));

    s.stop();
    LOG(INFO) << "Load took: " << AsString(s.elapsed());
  }

  FlushAndCompactTablets();

  const auto rows_inserted = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t"));
  LOG(INFO) << "Rows inserted: " << rows_inserted;
  ASSERT_EQ(rows_inserted, num_rows);

  for (int i = 0; i < kNumIterations; ++i) {
    Stopwatch s(Stopwatch::ALL_THREADS);
    s.start();

    for (int j = 0; j < kNumScansPerIteration; ++j) {
      auto res = ASSERT_RESULT(conn.Fetch("SELECT * FROM t WHERE col_bigint_id_1>1"));
      ASSERT_EQ(PQntuples(res.get()), num_rows - 1);
    }

    s.stop();
    LOG(INFO) << kNumScansPerIteration << " scan(s) took: " << AsString(s.elapsed());
  }
}

YB_DEFINE_ENUM(OptionalPackedRowVersion, (kNone)(kV1)(kV2));

std::string OptionalPackedRowVersionToString(
    const testing::TestParamInfo<OptionalPackedRowVersion>& param_info) {
  return AsString(param_info.param);
}

using FastBackwardScanParams = std::tuple<
    /* fast backward scan: on / off */ bool,
    /* with nulls: on / off */ bool,
    OptionalPackedRowVersion>;

std::string FastBackwardScanParamsToString(
    const testing::TestParamInfo<FastBackwardScanParams>& param_info) {
  return Format(
    "$0_$1_$2",
    std::get<0>(param_info.param) ? "Fast" : "Slow",
    std::get<1>(param_info.param) ? "WithNulls" : "WithoutNulls",
    AsString(std::get<2>(param_info.param)));
}

class PgFastBackwardScanTestBase : public PgSingleTServerTest {
 protected:
  enum class IntentsUsage { kRegularOnly, kIntentsOnly, kMixed };

  explicit PgFastBackwardScanTestBase(OptionalPackedRowVersion packed_row_version)
      : use_packed_row_(packed_row_version != OptionalPackedRowVersion::kNone),
        use_packed_row_v2_(packed_row_version == OptionalPackedRowVersion::kV2)
  {}

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = use_packed_row_;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row_for_colocated_table) = use_packed_row_;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_use_packed_row_v2) = use_packed_row_v2_;

    // Disable backgorund compactions.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;

    PgSingleTServerTest::SetUp();
  }

  Status CreateDB(bool colocated) {
    colocated_ = colocated;
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.ExecuteFormat("DROP DATABASE IF EXISTS $0", kDatabaseName));
    return conn.ExecuteFormat(
        "CREATE DATABASE $0 with COLOCATION = $1",
        kDatabaseName, (colocated_ ? "true" : "false"));
  }

  Status FetchAndValidate(
      PGConn& conn, const std::string& fetch_stmt,
      const std::string& expected_result, size_t num_iterations = 4) {
    VLOG_WITH_FUNC(1)
        << "fetch stmt: '" << fetch_stmt << "' expected result: '" << expected_result << "'";
    for ([[maybe_unused]] const auto _ : Range(num_iterations)) {
      const auto result = VERIFY_RESULT(conn.FetchAllAsString(fetch_stmt));
      VLOG_WITH_FUNC(1) << "iteration: " << _ << " actual result: '" << result << "'";
      SCHECK_EQ(result, expected_result, IllegalState, "Unexpected result");
    }
    return Status::OK();
  }

  friend std::ostream& operator<<(std::ostream& out, IntentsUsage usage) {
    switch (usage) {
      case IntentsUsage::kRegularOnly:
        return out << "regular only";
      case IntentsUsage::kIntentsOnly:
        return out << "intents only";
      case IntentsUsage::kMixed:
        return out << "mixed";
    }
    FATAL_INVALID_ENUM_VALUE(IntentsUsage, usage);
  }

 protected:
  const bool use_packed_row_;
  const bool use_packed_row_v2_;
  bool colocated_ = false;
};

class PgFastBackwardScanTest
    : public PgFastBackwardScanTestBase,
      public testing::WithParamInterface<FastBackwardScanParams> {

 public:
  PgFastBackwardScanTest()
      : PgFastBackwardScanTestBase(std::get<2>(GetParam())),
        use_fast_backward_scan_(std::get<0>(GetParam())),
        use_row_with_nulls_(std::get<1>(GetParam()))
  {}

 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_fast_backward_scan) = use_fast_backward_scan_;

    PgFastBackwardScanTestBase::SetUp();
  }

  void SimpleTest(const std::string& table_name, IntentsUsage intents_usage, bool with_nulls) {
    // A helper functor to generate RangeObject for to cover requested keys.
    auto keys = [](int min_key, int max_key = 0) {
      return Range(min_key, max_key > 0 ? max_key + 1 : min_key + 1);
    };
    const auto kColumns = keys(1, 9);
    const auto kHKeys   = keys(1, 2);

    // A helper functor to prepares values for 'INSERT INTO table VALUES ...' statement.
    auto build_values = [&kHKeys, &kColumns](const RangeObject<int>& r_keys, int value_base) {
      std::string values;
      for (const auto h : kHKeys) {
        for (const auto r : r_keys) {
          if (!values.empty()) {
            values += ", ";
          }
          values += Format("($0, $1", h, r);
          for (const auto i : kColumns) {
            values += Format(", $0", value_base + i);
          }
          values += ")";
        }
      }
      return values;
    };

    // Create database and setup a connection.
    auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));

    // A helper functor to execute 'INSERT INTO table VALUES <values>' statement.
    auto insert_values = [&conn, &table_name](const std::string& values) {
      return conn.ExecuteFormat("INSERT INTO $0 VALUES $1", table_name, values);
    };

    // A helper functor to execute a select statement for the test.
    auto fetch_and_validate = [this, &conn, &table_name, with_nulls](
        const std::string& expected_without_nulls, const std::string& expected_with_nulls) {
      const auto stmt =
          Format("SELECT c_1, c_5, r FROM $0 WHERE h = 1 ORDER BY r DESC", table_name);

      // Make sure the statement is backward scan.
      const auto explain = VERIFY_RESULT(conn.FetchAllAsString("EXPLAIN ANALYZE " + stmt));
      SCHECK(Slice(explain).starts_with("Index Scan Backward"), RuntimeError, "");

      return FetchAndValidate(conn,
          Format("SELECT c_1, c_5, r FROM $0 WHERE h = 1 ORDER BY r DESC", table_name),
          with_nulls ? expected_with_nulls : expected_without_nulls);
    };
    auto fetch_and_validate_pk_only = [this, &conn, &table_name](const std::string& expected) {
      const auto stmt = Format("SELECT r FROM $0 WHERE h = 1 ORDER BY r DESC", table_name);

      // Make sure the statement is backward scan.
      const auto explain = VERIFY_RESULT(conn.FetchAllAsString("EXPLAIN ANALYZE " + stmt));
      SCHECK(Slice(explain).starts_with("Index Scan Backward"), RuntimeError, "");

      return FetchAndValidate(conn, stmt, expected);
    };
    auto fetch_and_validate_pk_max = [this, &conn, &table_name](const std::string& expected) {
      const auto stmt = Format("SELECT max(r) FROM $0 WHERE h = 1", table_name);

      // Make sure the statement is backward scan.
      const auto explain = VERIFY_RESULT(conn.FetchAllAsString("EXPLAIN ANALYZE " + stmt));
      SCHECK(Slice(explain).Contains("Index Scan Backward"), RuntimeError, "");

      return FetchAndValidate(conn, stmt, expected);
    };
    auto fetch_and_validate_pk_sum = [this, &conn, &table_name](const std::string& expected) {
      const auto stmt = Format(
          "SELECT r, sum(h) FROM $0 WHERE h = 1 GROUP BY r ORDER BY r DESC", table_name);

      // Make sure the statement is backward scan.
      const auto explain = VERIFY_RESULT(conn.FetchAllAsString("EXPLAIN ANALYZE " + stmt));
      SCHECK(Slice(explain).Contains("Index Scan Backward"), RuntimeError, "");

      return FetchAndValidate(conn, stmt, expected, /* num_iterations = */ 2);
    };
    auto fetch_and_validate_pk_count = [this, &conn, &table_name](const std::string& expected) {
      const auto stmt = Format(
          "SELECT r, count(*) FROM $0 WHERE h = 1 GROUP BY r ORDER BY r DESC", table_name);

      // Make sure the statement is backward scan.
      const auto explain = VERIFY_RESULT(conn.FetchAllAsString("EXPLAIN ANALYZE " + stmt));
      SCHECK(Slice(explain).Contains("Index Scan Backward"), RuntimeError, "");

      return FetchAndValidate(conn, stmt, expected, /* num_iterations = */ 2);
    };

    // Create table.
    {
      std::string stmt = "CREATE TABLE $0(h int, r int, ";
      for (const auto i : kColumns) {
        stmt += Format("c_$0 int, ", i);
      }
      stmt += "PRIMARY KEY(h, r asc));";
      ASSERT_OK(conn.ExecuteFormat(stmt, table_name));
    }

    if (intents_usage == IntentsUsage::kIntentsOnly) {
      ASSERT_OK(conn.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
    }

    // Load data.
    {
      std::string stmt = "INSERT INTO $0 SELECT h_val, r_val";
      for (const auto i : kColumns) {
        stmt += (with_nulls && i == 1) ? ", NULL" : Format(", $0", i);
      }
      stmt += Format(
          " FROM generate_series(1, $0) h_val, generate_series(1, 3) r_val;", kHKeys.size());
      ASSERT_OK(conn.ExecuteFormat(stmt, table_name));
      ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));
    }

    // For mixed mode, regular DB contains records #1, #2, #3, intents DB is empty.
    ASSERT_OK(fetch_and_validate(
        "1, 5, 3; 1, 5, 2; 1, 5, 1", "NULL, 5, 3; NULL, 5, 2; NULL, 5, 1"
    ));
    ASSERT_OK(fetch_and_validate_pk_only("3; 2; 1"));
    ASSERT_OK(fetch_and_validate_pk_max("3"));
    ASSERT_OK(fetch_and_validate_pk_sum("3, 1; 2, 1; 1, 1"));
    ASSERT_OK(fetch_and_validate_pk_count("3, 1; 2, 1; 1, 1"));

    if (intents_usage == IntentsUsage::kMixed) {
      ASSERT_OK(conn.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
    }

    // Update some rows, make deletes and more inserts.
    ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET c_1 = 4096 WHERE h = 1 and r = 1", table_name));
    ASSERT_OK(insert_values(build_values(/* r_keys */ keys(4, 5), 255)));
    ASSERT_OK(conn.ExecuteFormat("DELETE FROM $0 WHERE r = 3", table_name));
    ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));
    ASSERT_OK(fetch_and_validate(
        "256, 260, 5; 256, 260, 4; 1, 5, 2; 4096, 5, 1",
        "256, 260, 5; 256, 260, 4; NULL, 5, 2; 4096, 5, 1"
    ));
    ASSERT_OK(fetch_and_validate_pk_only("5; 4; 2; 1"));
    ASSERT_OK(fetch_and_validate_pk_max("5"));
    ASSERT_OK(fetch_and_validate_pk_sum("5, 1; 4, 1; 2, 1; 1, 1"));
    ASSERT_OK(fetch_and_validate_pk_count("5, 1; 4, 1; 2, 1; 1, 1"));

    // Re-insert data for the deleted rows.
    ASSERT_OK(insert_values(build_values(/* r_keys */ keys(3), 16383)));
    ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));
    ASSERT_OK(fetch_and_validate(
        "256, 260, 5; 256, 260, 4; 16384, 16388, 3; 1, 5, 2; 4096, 5, 1",
        "256, 260, 5; 256, 260, 4; 16384, 16388, 3; NULL, 5, 2; 4096, 5, 1"
    ));
    ASSERT_OK(fetch_and_validate_pk_only("5; 4; 3; 2; 1"));
    ASSERT_OK(fetch_and_validate_pk_max("5"));
    ASSERT_OK(fetch_and_validate_pk_sum("5, 1; 4, 1; 3, 1; 2, 1; 1, 1"));
    ASSERT_OK(fetch_and_validate_pk_count("5, 1; 4, 1; 3, 1; 2, 1; 1, 1"));

    // Delete the same records again.
    ASSERT_OK(conn.ExecuteFormat("DELETE FROM $0 WHERE r = 3", table_name));
    ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));
    ASSERT_OK(fetch_and_validate(
        "256, 260, 5; 256, 260, 4; 1, 5, 2; 4096, 5, 1",
        "256, 260, 5; 256, 260, 4; NULL, 5, 2; 4096, 5, 1"));
    ASSERT_OK(fetch_and_validate_pk_only("5; 4; 2; 1"));
    ASSERT_OK(fetch_and_validate_pk_max("5"));
    ASSERT_OK(fetch_and_validate_pk_sum("5, 1; 4, 1; 2, 1; 1, 1"));
    ASSERT_OK(fetch_and_validate_pk_count("5, 1; 4, 1; 2, 1; 1, 1"));

    // Delete records from the intents DB in such way the very first row would be in regular DB.
    ASSERT_OK(conn.ExecuteFormat("DELETE FROM $0 WHERE r IN (4, 5, 6)", table_name));
    ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));
    ASSERT_OK(fetch_and_validate("1, 5, 2; 4096, 5, 1", "NULL, 5, 2; 4096, 5, 1"));
    ASSERT_OK(fetch_and_validate_pk_only("2; 1"));
    ASSERT_OK(fetch_and_validate_pk_max("2"));
    ASSERT_OK(fetch_and_validate_pk_sum("2, 1; 1, 1"));
    ASSERT_OK(fetch_and_validate_pk_count("2, 1; 1, 1"));

    // Insert some data which would be positioned before all the existing rows.
    ASSERT_OK(insert_values(build_values(/* r_keys */ keys(0), 65535)));
    ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));
    ASSERT_OK(fetch_and_validate(
        "1, 5, 2; 4096, 5, 1; 65536, 65540, 0", "NULL, 5, 2; 4096, 5, 1; 65536, 65540, 0"
    ));
    ASSERT_OK(fetch_and_validate_pk_only("2; 1; 0"));
    ASSERT_OK(fetch_and_validate_pk_max("2"));
    ASSERT_OK(fetch_and_validate_pk_sum("2, 1; 1, 1; 0, 1"));
    ASSERT_OK(fetch_and_validate_pk_count("2, 1; 1, 1; 0, 1"));

    if (intents_usage != IntentsUsage::kRegularOnly) {
      ASSERT_OK(conn.CommitTransaction());
    }

    // Remove all rows for the corresponding key outside the transaction.
    ASSERT_OK(conn.ExecuteFormat("DELETE FROM $0 WHERE h = 1 AND r >= 0", table_name));
    ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));
    ASSERT_OK(fetch_and_validate("", ""));
    ASSERT_OK(fetch_and_validate_pk_only(""));
    ASSERT_OK(fetch_and_validate_pk_max("NULL"));
    ASSERT_OK(fetch_and_validate_pk_sum(""));
    ASSERT_OK(fetch_and_validate_pk_count(""));

    LOG_WITH_FUNC(INFO) << "Done";
  }

  void RunSimpleTests() {
    size_t table_counter = 0;

    for (auto max_prevs : {10, 0, -1}) {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_prevs_to_avoid_seek) = max_prevs;
      std::this_thread::yield();
      std::this_thread::sleep_for(1s);
      for (auto intents_usage : {IntentsUsage::kRegularOnly,
                                 IntentsUsage::kIntentsOnly,
                                 IntentsUsage::kMixed}) {
        for (auto attempt = 0; attempt < 2; ++attempt) {
          const auto table_name = "ttable" + std::to_string(table_counter++);
          LOG(INFO) << "Running simple test attempt #" << attempt
                    << ": table_name = '" << table_name << "'"
                    << ", packed_row = " << use_packed_row_
                    << ", packed_row_v2 = " << use_packed_row_v2_
                    << ", fast_backward_scan = " << use_fast_backward_scan_
                    << ", row_with_nulls = " << use_row_with_nulls_
                    << ", max_prevs_to_avoid_seek = " << max_prevs
                    << ", intents_usage = " << intents_usage;

          SimpleTest(table_name, intents_usage, use_row_with_nulls_);
          if (HasFailure()) {
            return;
          }
        } // for (auto attempt... )
      } // for (auto intents_usage... )
    } // for (auto max_prevs... )
  }

 private:
  bool use_fast_backward_scan_;
  bool use_row_with_nulls_;
};

INSTANTIATE_TEST_SUITE_P(
    PgSingleTServerTest, PgFastBackwardScanTest,
    ::testing::Combine(
        ::testing::Bool(),
        ::testing::Bool(),
        ::testing::ValuesIn(kOptionalPackedRowVersionArray)),
    FastBackwardScanParamsToString);

TEST_P(PgFastBackwardScanTest, Simple) {
  ASSERT_OK(CreateDB(/* colocated */ false));
  RunSimpleTests();
}

TEST_P(PgFastBackwardScanTest, SimpleColocated) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_sst_files_soft_limit) = 256;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_sst_files_hard_limit) = 256;

  ASSERT_OK(CreateDB(/* colocated */ true));
  RunSimpleTests();
}

class PgFastBackwardScanOnlyTest
    : public PgFastBackwardScanTestBase,
      public testing::WithParamInterface<OptionalPackedRowVersion> {

 public:
  PgFastBackwardScanOnlyTest() : PgFastBackwardScanTestBase(GetParam())
  {}

 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_fast_backward_scan) = true;

    PgFastBackwardScanTestBase::SetUp();
  }

  void ColumnMultipleUpdateTest(const std::string& table_name, IntentsUsage intents_usage) {
    // A helper to generate RangeObject for to cover requested keys.
    auto keys = [](int min_key, int max_key = 0) {
      return Range(min_key, max_key > 0 ? max_key + 1 : min_key + 1);
    };
    const auto kColumns = keys(1, 5);
    const auto kKeys    = keys(1, 5);

    constexpr auto kNumUpdateRows = NonTsanVsTsan(50, 20);

    // Create database and setup a connection.
    auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));

    // Create table.
    {
      std::string stmt = "CREATE TABLE $0(h int, r int, ";
      for (const auto i : kColumns) {
        stmt += Format("c_$0 int, ", i);
      }
      stmt += "PRIMARY KEY(h, r asc))";
      ASSERT_OK(conn.ExecuteFormat(stmt, table_name));
    }

    if (intents_usage == IntentsUsage::kIntentsOnly) {
      ASSERT_OK(conn.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
    }

    // Load data.
    {
      std::string stmt = "INSERT INTO $0 SELECT k_val, k_val";
      for (const auto i : kColumns) {
        stmt += Format(", $0", i);
      }
      stmt += Format(" FROM generate_series($0, $1) k_val;", *kKeys.begin(), (*kKeys.end()) - 1);
      ASSERT_OK(conn.ExecuteFormat(stmt, table_name));
    }

    // A helper to get update value.
    auto gen_column_value = [](int column, int base_value = 0, int multiplier = 100) {
      return base_value + multiplier * column;
    };

    // A helper to generate column values for multiple updates.
    auto gen_column_update = [&gen_column_value](int column, int base_value) {
      return gen_column_value(column, base_value, 1000);
    };

    // A helper to check current rows
    auto check_rows =
      [&conn, &table_name, &kKeys, &kColumns,
       &gen_column_value, &gen_column_update](int base_value = 0) -> Status {
        for (const auto key : kKeys) {
          const auto fetch_stmt = Format(
              "SELECT * FROM $0 WHERE h = $1 ORDER BY r DESC", table_name, key);
          const auto key_row = VERIFY_RESULT(conn.FetchAllAsString(fetch_stmt));

          std::stringstream expected;
          expected << key << DefaultColumnSeparator() << key;
          for (const auto c : kColumns) {
            expected << DefaultColumnSeparator();
            if (base_value == 0 || ((key % 2) == 0)) {
              expected << gen_column_value(c);
            } else {
              expected << gen_column_update(c, base_value);
            }
          }

          SCHECK_EQ(expected.str(), key_row, IllegalState, "");
        }
        return Status::OK();
      };

    // Do some initial updates (one per column per row).
    {
      LOG(INFO) << "Inserting initial updates";
      for (const auto k : kKeys) {
        for (const auto i : kColumns) {
          ASSERT_OK(conn.ExecuteFormat(
              "UPDATE $0 SET c_$1 = $2 WHERE h = $3", table_name, i, gen_column_value(i), k));
        }
      }
      ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

      // Check rows are expected.
      ASSERT_OK(check_rows());
    }

    // A helper to update all columns for every odd keys.
    auto update_columns_and_flush =
        [this, &conn, &table_name, &kKeys, &kColumns, &gen_column_update](int base_value) {
          for (const auto k : kKeys) {
            // Would like to update only odd keys.
            if ((k % 2) == 0) {
              continue;
            }
            for (const auto i : kColumns) {
              const auto stmt_template =
                  Format("UPDATE $0 SET c_$1 = $$0 WHERE h = $2", table_name, i, k);
              for (auto n = base_value; n < base_value + kNumUpdateRows; ++n) {
                RETURN_NOT_OK(conn.ExecuteFormat(stmt_template, gen_column_update(i, n)));
              }
            }
          }
          return cluster_->FlushTablets(tablet::FlushMode::kSync);
        };

    // Insert multiple updates for several columns.
    LOG(INFO) << "Inserting multiple updates part 1";
    ASSERT_OK(update_columns_and_flush(100000));
    ASSERT_OK(check_rows(100000 + kNumUpdateRows - 1));

    if (intents_usage == IntentsUsage::kMixed) {
      ASSERT_OK(conn.StartTransaction(IsolationLevel::SERIALIZABLE_ISOLATION));
    }

    // Insert more updates for these columns.
    LOG(INFO) << "Inserting multiple updates part 2";
    ASSERT_OK(update_columns_and_flush(200000));
    ASSERT_OK(check_rows(200000 + kNumUpdateRows - 1));

    // A helper to parse some metrics from explain (analyze, dist, debug) output.
    static const auto read_request_pattern = "Storage Read Requests"s;
    auto parse_metrics = [](const std::string& explain_result) {
      static const auto metric_pattern = "  Metric rocksdb_number_db_"s;
      std::vector<std::string> metric_lines = strings::Split(
          explain_result, DefaultRowSeparator(),
          [](GStringPiece sp) {
            return sp.starts_with(read_request_pattern) || sp.starts_with(metric_pattern);
          }
      );

      // Using sorted order to be immutable to lines reordering in future.
      std::map<std::string, uint64_t> metrics;
      for (const auto& metric_kv : metric_lines) {
        std::pair<std::string, std::string> kv_pair {
            strings::Split(StripPrefixString(metric_kv, metric_pattern), ": ")};
        metrics.insert(std::make_pair(kv_pair.first, atoi_kmgt(kv_pair.second)));
      }
      return metrics;
    };

    // A helper to generate limits for a particular key based on the data inserted earlier.
    auto get_limits = [this, kNumColumns = kColumns.size()](size_t key) {
      // Any negative or zero for max_prevs_to_avoid_seek means the same -- do not try Prev
      // to seek backward, use Seek always.
      const size_t max_prevs_to_avoid_seek =
          std::max(0, ANNOTATE_UNPROTECTED_READ(FLAGS_max_prevs_to_avoid_seek));

      // The minimal number of Prev calls cannot be less than 1 for the fast backward scan
      // in either case, as it is required to make at least 1 Prev call to move to the previous
      // record.
      const size_t min_prevs_number = std::max(1UL, max_prevs_to_avoid_seek);

      // Number of updates for each column in accordance with the test.
      const size_t num_updates_per_columns = 1 + ((key % 2) == 0 ? 0 : 2 * kNumUpdateRows);

      // Each column has it's own record for non-packed row case.
      const size_t num_records_per_columns = (use_packed_row_ ? 0 : 1) + num_updates_per_columns;

      // Number of Prev calls for columns.
      size_t num_prev_for_columns = kNumColumns * num_records_per_columns;

      // Ideally one Seek to locate a key after the one used in the query (see below).
      size_t seek_min = 1;

      // Too many column updates are expected, new mechanic will be used (Seek to a column
      // in case if several Prev calls cannot move the cursor out of the current column).
      if (min_prevs_number < num_records_per_columns) {
        // Number of Prev calls per column should account the movement out of a column, hence
        // adding 1 to the max allowed prevs.
        num_prev_for_columns = kNumColumns * (min_prevs_number + 1);

        // Will do a seek for every column.
        seek_min += kNumColumns;

        // In the worst case we would have one more Seek per column to move to the previous
        // column after the Seek made due to a lot of updates and if doing Prevs reaches
        // the limit. For the current test this could happen only when max_prevs_to_avoid_seek
        // is turned off.
        if (max_prevs_to_avoid_seek == 0) {
          seek_min += kNumColumns;
        }
      }

      // A number of Prev calls should account a movement out of the very first record (which is
      // a packed row or inital row for non-packed case), and also 1 movement after the inital
      // Seek call (which would be pointing to a key after right after the used key in a query).
      // Hence additing 2 more to account these Prev calls.
      const auto prev_max = num_prev_for_columns + 2;

      // A Seek may fail if the key after the used one does not exist, in this case additional
      // SeekToLast will be done and one Prev is omitted because SeekToLast already positions
      // to the correct record. Also additional Seek could be done in case of colocated table
      // to retrive table's tombstone time via GetTableTombstoneTime().
      const auto prev_min = prev_max - 1;
      const auto seek_max = seek_min + 1 + colocated_;

      return std::unordered_map<std::string, std::pair<uint64_t, uint64_t>> {
        {"seek", {seek_min, seek_max}},
        {"prev", {prev_min, prev_max}}
      };
    };

    // Do explain analyze for every row and check the numbers for seek and prev are expected.
    // Unfortunately explain (analyze, dist, debug) does not return metrics for the intents db,
    // thus checking the result of 'select *' is expected.
    // TODO(fast-backward-scan) create GH for no statistics for intents and reference here.
    if (intents_usage == IntentsUsage::kRegularOnly) {
      for (const auto key : kKeys) {
        const auto fetch_stmt = Format(
            "EXPLAIN (ANALYZE, DIST, DEBUG) SELECT * FROM $0 WHERE h = $1 ORDER BY r DESC",
            table_name, key);

        auto metrics = parse_metrics(ASSERT_RESULT(conn.FetchAllAsString(fetch_stmt)));
        LOG(INFO) << "Key " << key << " metics: " << AsString(metrics);

        // The math works only for one request.
        ASSERT_EQ(1, metrics[read_request_pattern]);

        const auto limits = get_limits(key);
        for (const auto& metric_limit : limits) {
          LOG(INFO) << "Checking metric " << AsString(metric_limit);
          auto metric_it = metrics.find(metric_limit.first);
          ASSERT_TRUE(metric_it != metrics.end());
          ASSERT_GE(metric_it->second, metric_limit.second.first);
          ASSERT_LE(metric_it->second, metric_limit.second.second);
        }
      }
    }

    if (intents_usage != IntentsUsage::kRegularOnly) {
      ASSERT_OK(conn.CommitTransaction());
    }

    LOG_WITH_FUNC(INFO) << "Done";
  }

  void RunTests() {
    size_t table_counter = 0;

    for (auto max_prevs : {100000, 3, 0, -1}) {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_prevs_to_avoid_seek) = max_prevs;
      std::this_thread::yield();
      std::this_thread::sleep_for(1s);
      for (auto intents_usage : {IntentsUsage::kRegularOnly,
                                 IntentsUsage::kIntentsOnly,
                                 IntentsUsage::kMixed}) {
        const auto table_name = "ttable" + std::to_string(table_counter++);
        LOG(INFO) << "Running column multiple test"
                  << ": table_name = '" << table_name << "'"
                  << ", packed_row = " << use_packed_row_
                  << ", packed_row_v2 = " << use_packed_row_v2_
                  << ", max_prevs_to_avoid_seek = " << max_prevs
                  << ", intents_usage = " << intents_usage;

        ColumnMultipleUpdateTest(table_name, intents_usage);
        if (HasFailure()) {
          return;
        }
      } // for (auto intents_usage... )
    } // for (auto max_prevs... )
  }

  // A transaction's fast backward scan must see the transaction's own writes. Column w of
  // r = 2, the first row read, has more than max_prevs_to_avoid_seek versions, so
  // DoReadColumnBackward finishes it with a forward Seek(). No intent follows w within the scan's
  // upper bound (the end of the table for a colocated table, the end of the hash code range for a
  // hash-sharded one), so the Seek leaves the intent iterator invalid. The own writes to v of
  // r = 2, ordered before w, and to v of r = 1 are read after that. See GH #35147.
  void SameTransactionWritesAfterForwardSeekTest(bool colocated) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_prevs_to_avoid_seek) = 2;

    ASSERT_OK(CreateDB(colocated));
    auto conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE t (h INT, r INT, v INT, w INT, PRIMARY KEY (h $0, r ASC))",
        colocated ? "ASC" : "HASH"));
    // Single-row statements take the fast path, so these are applied when they return.
    ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 1, 0, 0)"));
    ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 2, 0, 0)"));
    for (int i = 1; i <= 3; ++i) {
      ASSERT_OK(conn.ExecuteFormat("UPDATE t SET w = $0 WHERE h = 1 AND r = 2", i));
    }

    ASSERT_OK(conn.Execute("SET enable_seqscan = off"));
    ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    ASSERT_OK(conn.Execute("UPDATE t SET v = 100 WHERE h = 1 AND r = 2"));
    ASSERT_OK(conn.Execute("UPDATE t SET v = 100 WHERE h = 1 AND r = 1"));

    const auto stmt = "SELECT r, v, w FROM t WHERE h = 1 ORDER BY r DESC";
    const auto explain = ASSERT_RESULT(conn.FetchAllAsString(Format("EXPLAIN $0", stmt)));
    ASSERT_TRUE(Slice(explain).starts_with("Index Scan Backward")) << explain;
    ASSERT_OK(FetchAndValidate(conn, stmt, "2, 100, 3; 1, 100, 0"));
    ASSERT_OK(conn.CommitTransaction());
  }
};

INSTANTIATE_TEST_SUITE_P(
    PgSingleTServerTest, PgFastBackwardScanOnlyTest,
    ::testing::ValuesIn(kOptionalPackedRowVersionArray),
    OptionalPackedRowVersionToString);


TEST_P(PgFastBackwardScanOnlyTest, ColumnMultipleUpdates) {
  ASSERT_OK(CreateDB(/* colocated */ false));
  RunTests();
}

TEST_P(PgFastBackwardScanOnlyTest, ColumnMultipleUpdatesColocated) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_sst_files_soft_limit) = 256;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_sst_files_hard_limit) = 256;

  ASSERT_OK(CreateDB(/* colocated */ true));
  RunTests();
}

TEST_P(PgFastBackwardScanOnlyTest, SameTransactionWritesAfterForwardSeekColocated) {
  SameTransactionWritesAfterForwardSeekTest(/* colocated = */ true);
}

TEST_P(PgFastBackwardScanOnlyTest, SameTransactionWritesAfterForwardSeekHashSharded) {
  SameTransactionWritesAfterForwardSeekTest(/* colocated = */ false);
}

// Covers https://github.com/yugabyte/yugabyte-db/issues/24118.
TEST_F(PgSingleTServerTest, FastBackwardScanSnapshotIsolationIntentRead) {
  // Disable backgorund compactions.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;

  // Enable fast backward scans.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_fast_backward_scan) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_prevs_to_avoid_seek) = RandomUniformInt<int32_t>(-1, 5);

  // Create DB.
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kDatabaseName));
  conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));

  // A helper functor to execute a select statement for the test.
  auto fetch_and_validate = [&conn](const std::string& expected) -> Status {
    const auto result = VERIFY_RESULT(conn.FetchAllAsString(
        "SELECT c_1, c_5, r FROM test WHERE h = 1 ORDER BY r DESC"));
    SCHECK_EQ(result, expected, IllegalState, "Unexpected result");
    return Status::OK();
  };

  // Create table.
  constexpr auto kNumColumns = 9;
  {
    std::string stmt = "CREATE TABLE test(h int, r int, ";

    for (auto i = 1; i <= kNumColumns; ++i) {
      stmt += Format("c_$0 int, ", i);
    }
    stmt += "PRIMARY KEY(h, r asc));";
    ASSERT_OK(conn.ExecuteFormat(stmt));
  }

  // Load data.
  {
    std::string stmt = "INSERT INTO test SELECT h_val, r_val";
    for (auto i = 1; i <= kNumColumns; ++i) {
      stmt += (i == 1) ? ", NULL" : Format(", $0", i);
    }
    stmt += Format(" FROM generate_series(1, 2) h_val, generate_series(1, 3) r_val;");
    ASSERT_OK(conn.ExecuteFormat(stmt));
    ASSERT_OK(fetch_and_validate("NULL, 5, 3; NULL, 5, 2; NULL, 5, 1"));
  }

  // Start transaction and make multiple updates for the same row.
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.ExecuteFormat("UPDATE test SET c_9 = 1044 WHERE r = 3"));

  const auto max_prevs = ANNOTATE_UNPROTECTED_READ(FLAGS_max_prevs_to_avoid_seek);
  auto num_updates = 3 * (max_prevs <= 0 ? 3 : max_prevs);
  LOG(INFO) << "max_prevs = " << max_prevs << ", num_updates = " << num_updates;

  while (num_updates-- > 0) {
    ASSERT_OK(conn.ExecuteFormat("UPDATE test SET c_5 = $0 WHERE r = 3", 2000 + num_updates));
  }

  ASSERT_OK(conn.ExecuteFormat("UPDATE test SET c_1 = 4096 WHERE h = 1 and r = 1"));
  ASSERT_OK(fetch_and_validate("NULL, 2000, 3; NULL, 5, 2; 4096, 5, 1"));
  ASSERT_OK(conn.CommitTransaction());

  // Final validation.
  ASSERT_OK(fetch_and_validate("NULL, 2000, 3; NULL, 5, 2; 4096, 5, 1"));
}

TEST_F(PgSingleTServerTest, FastBackwardScanAddColumnPackedRowV2) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_fast_backward_scan) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row_for_colocated_table) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_use_packed_row_v2) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kDatabaseName));
  conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));

  ASSERT_OK(conn.Execute(
      "CREATE TABLE t(h int, r int, c_1 int, PRIMARY KEY(h, r asc))"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO t SELECT 1, r, r FROM generate_series(1, 5) r"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN c_new int"));

  const auto stmt = "SELECT c_1, c_new, r FROM t WHERE h = 1 ORDER BY r DESC";
  const auto explain =
      ASSERT_RESULT(conn.FetchAllAsString(std::string{"EXPLAIN ANALYZE "} + std::string{stmt}));
  ASSERT_TRUE(Slice(explain).starts_with("Index Scan Backward")) << explain;

  const auto result = ASSERT_RESULT(conn.FetchAllAsString(stmt));
  ASSERT_EQ(result, "5, NULL, 5; 4, NULL, 4; 3, NULL, 3; 2, NULL, 2; 1, NULL, 1");
}

TEST_F_EX(PgSingleTServerTest, ColocatedJoinPerformance,
          PgSmallPrefetchTest) {
  constexpr int kNumRows = RegularBuildVsDebugVsSanitizers(10000, 1000, 100);
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 with colocated=true", kDatabaseName));

  conn = ASSERT_RESULT(ConnectToDB(kDatabaseName));

  ASSERT_OK(conn.Execute("CREATE TABLE t1(k INT PRIMARY KEY, v1 INT)"));
  ASSERT_OK(conn.Execute("CREATE TABLE t2(k INT PRIMARY KEY, v2 INT)"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t2 SELECT s, s FROM generate_series(1, $0) AS s", kNumRows));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t1 SELECT s, s FROM generate_series(1, $0) AS s", kNumRows));

  auto start = MonoTime::Now();
  auto res = ASSERT_RESULT(conn.FetchRow<int32_t>(
      "SELECT v1 + v2 FROM t1 INNER JOIN t2 ON (t1.k = t2.k) WHERE v2 < 2 OR v1 < 2"));
  auto finish = MonoTime::Now();
  ASSERT_EQ(res, 2);
  LOG(INFO) << "Time: " << finish - start;
}

// ------------------------------------------------------------------------------------------------
// Backward scan on an index
// ------------------------------------------------------------------------------------------------

class PgBackwardIndexScanTest : public PgSingleTServerTest {
 protected:
  void BackwardIndexScanTest(bool uncommitted_intents) {
    auto conn = ASSERT_RESULT(Connect());

    ASSERT_OK(conn.Execute(R"#(
        create table events_backwardscan (

          log       text not null,
          src       text not null,
          inserted  timestamp(3) without time zone not null,
          created   timestamp(3) without time zone not null,
          data      jsonb not null,

          primary key (log, src, created)
        );
      )#"));
    ASSERT_OK(conn.Execute("create index on events_backwardscan (inserted asc);"));

    for (int day = 1; day <= 31; ++day) {
      ASSERT_OK(conn.ExecuteFormat(R"#(
          insert into events_backwardscan

          select
            'log',
            'src',
            t,
            t,
            '{}'

          from generate_series(
            timestamp '2020-01-$0 00:00:00',
            timestamp '2020-01-$0 23:59:59',
            interval  '1 minute'
          )

          as t(day);
      )#", day));
    }

    std::optional<PGConn> uncommitted_intents_conn;
    if (uncommitted_intents) {
      uncommitted_intents_conn = ASSERT_RESULT(Connect());
      ASSERT_OK(uncommitted_intents_conn->Execute("BEGIN"));
      auto ts = "1970-01-01 00:00:00";
      ASSERT_OK(uncommitted_intents_conn->ExecuteFormat(
          "insert into events_backwardscan values ('log', 'src', '$0', '$0', '{}')", ts, ts));
    }

    auto count = ASSERT_RESULT(
        conn.FetchRow<PGUint64>("SELECT COUNT(*) FROM events_backwardscan"));
    LOG(INFO) << "Total rows inserted: " << count;

    auto select_result = ASSERT_RESULT(conn.Fetch(
        "select * from events_backwardscan order by inserted desc limit 100"
    ));
    ASSERT_EQ(PQntuples(select_result.get()), 100);

    if (uncommitted_intents) {
      ASSERT_OK(uncommitted_intents_conn->Execute("ROLLBACK"));
    }
  }
};

TEST_F_EX(PgSingleTServerTest,
          BackwardIndexScanNoIntents,
          PgBackwardIndexScanTest) {
  BackwardIndexScanTest(/* uncommitted_intents */ false);
}

TEST_F_EX(PgSingleTServerTest,
          BackwardIndexScanWithIntents,
          PgBackwardIndexScanTest) {
  BackwardIndexScanTest(/* uncommitted_intents */ true);
}

class PgRocksDbIteratorLoggingTest : public PgSingleTServerTest {
 public:
  struct IteratorLoggingTestConfig {
    int num_non_pk_columns;
    int num_rows;
    int num_overwrites;
    int first_row_to_scan;
    int last_row_to_scan;
  };

  void RunIteratorLoggingTest(const IteratorLoggingTestConfig& config) {
    auto conn = ASSERT_RESULT(Connect());

    std::string non_pk_columns_schema;
    std::string non_pk_column_names;
    for (int i = 0; i < config.num_non_pk_columns; ++i) {
      non_pk_columns_schema += Format(", $0 TEXT", GetNonPkColName(i));
      non_pk_column_names += Format(", $0", GetNonPkColName(i));
    }
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE t (pk TEXT, PRIMARY KEY (pk ASC)$0)",
                                 non_pk_columns_schema));
    // Delete and overwrite every row multiple times.
    for (int overwrite_index = 0; overwrite_index < config.num_overwrites; ++overwrite_index) {
      for (int row_index = 0; row_index < config.num_rows; ++row_index) {
        std::string non_pk_values;
        for (int non_pk_col_index = 0;
             non_pk_col_index < config.num_non_pk_columns;
             ++non_pk_col_index) {
          non_pk_values += Format(", '$0'", GetNonPkColValue(
              non_pk_col_index, row_index, overwrite_index));
        }

        const auto pk_value = GetPkForRow(row_index);
        ASSERT_OK(conn.ExecuteFormat(
            "INSERT INTO t(pk$0) VALUES('$1'$2)", non_pk_column_names, pk_value, non_pk_values));
        if (overwrite_index != config.num_overwrites - 1) {
          ASSERT_OK(conn.ExecuteFormat("DELETE FROM t WHERE pk = '$0'", pk_value));
        }
      }
    }
    const auto first_pk_to_scan = GetPkForRow(config.first_row_to_scan);
    const auto last_pk_to_scan = GetPkForRow(config.last_row_to_scan);
    auto count_stmt_str = Format(
        "SELECT COUNT(*) FROM t WHERE pk >= '$0' AND pk <= '$1'",
        first_pk_to_scan,
        last_pk_to_scan);
    // Do the same scan twice, and only turn on iterator logging on the second scan.
    // This way we won't be logging system table operations needed to fetch PostgreSQL metadata.
    for (bool is_warmup : {true, false}) {
      if (!is_warmup) {
        ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_use_logging_iterator) = true;
      }
      auto actual_num_rows = ASSERT_RESULT(conn.FetchRow<PGUint64>(count_stmt_str));
      const int expected_num_rows = config.last_row_to_scan - config.first_row_to_scan + 1;
      ASSERT_EQ(expected_num_rows, actual_num_rows);
    }
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_use_logging_iterator) = false;
  }

 private:
  std::string GetNonPkColName(int non_pk_col_index) {
    return Format("non_pk_col$0", non_pk_col_index);
  }

  std::string GetPkForRow(int row_index) {
    return Format("PrimaryKeyForRow$0", row_index);
  }

  std::string GetNonPkColValue(int non_pk_col_index, int row_index, int overwrite_index) {
    return Format("NonPkCol$0ValueForRow$1Overwrite$2",
                  non_pk_col_index, row_index, overwrite_index);
  }
};

TEST_F_EX(PgSingleTServerTest,
          IteratorLogPkOnly, PgRocksDbIteratorLoggingTest) {
  RunIteratorLoggingTest({
    .num_non_pk_columns = 0,
    .num_rows = 5,
    .num_overwrites = 100,
    .first_row_to_scan = 1,  // 0-based
    .last_row_to_scan = 3,
  });
}

TEST_F_EX(PgSingleTServerTest,
          IteratorLogTwoNonPkCols, PgRocksDbIteratorLoggingTest) {
  RunIteratorLoggingTest({
    .num_non_pk_columns = 2,
    .num_rows = 5,
    .num_overwrites = 100,
    .first_row_to_scan = 1,  // 0-based
    .last_row_to_scan = 3,
  });
}

// Repro for https://github.com/yugabyte/yugabyte-db/issues/17558.
TEST_F(PgSingleTServerTest, PagingSelectWithDelayedIntentsApply) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_sleep_before_applying_intents_ms) = 100;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (v INT) SPLIT INTO 2 TABLETS"));
  for (int i = 0; i != 20; ++i) {
    LOG(INFO) << "Delete iteration " << i;
    ASSERT_OK(conn.Execute("DELETE FROM t"));
    LOG(INFO) << "Insert iteration " << i;
    ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1)"));
    LOG(INFO) << "Reading iteration " << i;
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT * FROM t")), 1);
  }
}

// YB picks read time as safe time when the read time is picked on DocDB.
// Safe time is potentially a time point in the past and we should not ignore
// the uncertainty window for that reason.
// This test guards against SELECTs not seeing prior INSERTs from same session
// in relaxed read-after-commit-visibility for the above mentioned reason.
TEST_F(PgSingleTServerTest, NoSafeTimeClampingInRelaxedReadAfterCommit) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_sleep_before_applying_intents_ms) = 100;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET yb_read_after_commit_visibility ='relaxed'"));
  ASSERT_OK(conn.Execute("CREATE TABLE t (v INT) SPLIT INTO 2 TABLETS"));
  for (int i = 0; i != 20; ++i) {
    LOG(INFO) << "Delete iteration " << i;
    ASSERT_OK(conn.Execute("DELETE FROM t"));
    LOG(INFO) << "Insert iteration " << i;
    ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1)"));
    LOG(INFO) << "Reading iteration " << i;
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT * FROM t")), 1);
  }
}

TEST_F(PgSingleTServerTest, BoundedRangeScanWithLargeTransaction) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (r1 INT, r2 INT, PRIMARY KEY (r1 ASC, r2 ASC))"));
  TestThreadHolder holder;
  for (int i = 0; i != 10; ++i) {
    holder.AddThreadFunctor([this, &stop = holder.stop_flag()] {
      auto conn = ASSERT_RESULT(Connect());
      while (!stop) {
        auto values = ASSERT_RESULT(conn.FetchRows<int32_t>("SELECT r2 FROM t WHERE r2 <= 1"));
        if (!values.empty()) {
          ASSERT_EQ(values, decltype(values){1});
        }
      }
    });
  }
  ASSERT_OK(conn.Execute("INSERT INTO t (SELECT 1, i FROM GENERATE_SERIES(1, 100000) AS i)"));
  holder.WaitAndStop(std::chrono::seconds(5));
}

YB_DEFINE_ENUM(BoundType, (kNone)(kExclusive)(kInclusive));
YB_DEFINE_ENUM(State, (kBefore)(kBetween)(kAfter));

TEST_F(PgSingleTServerTest, Bounds) {
  constexpr int kNumColumns = 3;
  using Row = std::array<int, kNumColumns>;
  constexpr int kNumValues = 6;

  const int kNumBounds = 1 + pow(kElementsInBoundType, 2);
  const int kNumRows = pow(kNumValues, kNumColumns);
  const int kNumCombinations = pow(kNumBounds, kNumColumns);
  const std::array<std::string, kNumColumns> kColumnNames = {TEST_scan_trivial_column, "r1", "r2"};

  auto conn = ASSERT_RESULT(Connect());
  std::vector<Row> rows;
  {
    std::string cmd = "CREATE TABLE t (";
    std::string suffix;
    for (int i = 0; i != kNumColumns; ++i) {
      cmd += Format("$0 INT, ", kColumnNames[i]);
      if (i) {
        suffix += ", ";
      }
      suffix += Format("$0 ASC", kColumnNames[i]);
    }
    cmd += "PRIMARY KEY (" + suffix + "))";
    ASSERT_OK(conn.Execute(cmd));
  }
  rows.resize(kNumRows);
  for (int i = 0; i != kNumRows; ++i) {
    std::string cmd = "INSERT INTO t VALUES (";
    auto v = i;
    auto div = kNumRows;
    for (int c = 0; c != kNumColumns; ++c) {
      if (c) {
        cmd += ", ";
      }
      div /= kNumValues;
      auto value = v / div;
      cmd += std::to_string(value);
      rows[i][c] = value;
      v %= div;
    }
    cmd += ")";
    ASSERT_OK(conn.Execute(cmd));
  }

  for (int i = 0; i != kNumCombinations; ++i) {
    std::vector<std::function<bool(const Row&)>> conditions;
    std::vector<std::string> conditions_str;
    auto v = i;
    for (int c = 0; c != kNumColumns; ++c) {
      auto bounds = v % kNumBounds;
      v /= kNumBounds;
      if (!bounds) {
        conditions.push_back([c](const Row& row) { return row[c] == 2; });
        conditions_str.push_back(Format("$0 = 2", kColumnNames[c]));
        continue;
      }
      --bounds;
      auto lower_bound = static_cast<BoundType>(bounds % kElementsInBoundType);
      auto upper_bound = static_cast<BoundType>(bounds / kElementsInBoundType);
      switch (lower_bound) {
        case BoundType::kNone:
          break;
        case BoundType::kExclusive:
          conditions.push_back([c](const Row& row) { return row[c] > 1; });
          conditions_str.push_back(Format("$0 > 1", kColumnNames[c]));
          break;
        case BoundType::kInclusive:
          conditions.push_back([c](const Row& row) { return row[c] >= 1; });
          conditions_str.push_back(Format("$0 >= 1", kColumnNames[c]));
          break;
      }
      switch (upper_bound) {
        case BoundType::kNone:
          break;
        case BoundType::kExclusive:
          conditions.push_back([c](const Row& row) { return row[c] < 4; });
          conditions_str.push_back(Format("$0 < 4", kColumnNames[c]));
          break;
        case BoundType::kInclusive:
          conditions.push_back([c](const Row& row) { return row[c] <= 4; });
          conditions_str.push_back(Format("$0 <= 4", kColumnNames[c]));
          break;
      }
    }
    std::string cmd = "SELECT * FROM t";
    auto initial_length = cmd.length();
    for (const auto& condition : conditions_str) {
      cmd += cmd.length() == initial_length ? " WHERE " : " AND ";
      cmd += condition;
    }
    std::vector<std::tuple<int32_t, int32_t, int32_t>> expected;
    auto state = State::kBefore;
    auto trivial = true;
    for (const auto& row : rows) {
      bool match = true;
      for (const auto& condition : conditions) {
        match = match && condition(row);
      }
      switch (state) {
        case State::kBefore:
          if (match) {
            state = State::kBetween;
          }
          break;
        case State::kBetween:
          if (!match) {
            state = State::kAfter;
          }
          break;
        case State::kAfter:
          if (match) {
            trivial = false;
          }
          break;
      }
      if (match) {
        expected.push_back(std::tuple_cat(row));
      }
    }
    LOG(INFO) << "Trivial: " << trivial << ", cmd: " << cmd;
    ANNOTATE_UNPROTECTED_WRITE(TEST_scan_trivial_expectation) = trivial;
    auto fetched = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t, int32_t>(cmd)));
    ANNOTATE_UNPROTECTED_WRITE(TEST_scan_trivial_expectation) = -1;
    ASSERT_EQ(expected, fetched);
  }
}

TEST_F(PgSingleTServerTest, RangeConflict) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT, value INT, PRIMARY KEY (key ASC))"));

  auto conn2 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn2.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  LOG(INFO) << "Rows: " << AsString(conn2.FetchRows<std::string>("SELECT * FROM t"));

  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t VALUES (1, 1), (2, 1)"));
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  ASSERT_NOK(conn2.Execute("INSERT INTO t VALUES (0, 2), (1, 2)"));
}

TEST_F(PgSingleTServerTest, BootstrapReplayTruncate) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t(id INT PRIMARY KEY, s TEXT) SPLIT INTO 1 TABLETS;"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_applying_truncate) = true;
  ASSERT_OK(conn.Execute("TRUNCATE TABLE t;"));

  // Rollover and flush the WAL, so that the truncate will be replayed during next restart.
  auto peers = ListTabletPeers(cluster_.get(), ListPeersFilter::kAll);
  for (const auto& peer : peers) {
    auto tablet = peer->shared_tablet_maybe_null();
    if (!tablet) {
      continue;
    }
    if (tablet->transaction_participant()) {
      ASSERT_OK(peer->log()->AllocateSegmentAndRollOver());
    }
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_skip_applying_truncate) = false;

  auto* ts = cluster_->mini_tablet_server(0);

  ASSERT_OK(ts->Restart());

  auto timeout = MonoDelta::FromSeconds(10);
  if (!ts->server()->tablet_manager()->WaitForAllBootstrapsToFinish(timeout).ok()) {
    LOG(FATAL) << "Tablet bootstrap didn't complete within within " << timeout.ToString();
  }
}

TEST_F(PgSingleTServerTest, UpdateIndexWithHole) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (id INT PRIMARY KEY, value INT)"));
  // Need missing entry in index table, so UPSERT will be the first operation.
  ASSERT_OK(conn.Execute("CREATE INDEX value_idx ON t (value ASC) where value != 2"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 2), (2, 4)"));
  ASSERT_OK(conn.Execute("UPDATE t SET value = value - 1"));

  auto num_index_rows = ASSERT_RESULT(conn.FetchRow<int64_t>(
      "SELECT COUNT(*) FROM t WHERE value > 2"));
  ASSERT_EQ(num_index_rows, 1);
}

TEST_F(PgSingleTServerTest, VariableBloomFilterWithDeletes) {
  constexpr int kNumRows = 250;
  constexpr int kNumDeleted = 60;
  constexpr int kNumGroups = 29;
  constexpr int kGroupsPerQuery = 10;
  constexpr int kNumQueries = 500;

  std::mt19937_64 rng(42);

  // Full set of payload values that rows can take; the first kNumFilteredPayloads are the subset
  // used by the WHERE payload IN (...) filter below.
  const std::vector<std::string> kPayloads = {
    "e",
    "b",
    "c" + RandomHumanReadableString(1_KB, &rng),
    "f" + RandomHumanReadableString(1_KB, &rng)};
  constexpr size_t kNumFilteredPayloads = 3;

  const auto quote = [](const std::string& s) { return Format("'$0'", s); };
  const auto all_events_csv = JoinElements(
      kPayloads | std::views::transform(quote), ", ");
  const auto filtered_events_csv = JoinElements(
      kPayloads | std::views::take(kNumFilteredPayloads) | std::views::transform(quote), ", ");

  use_colocation_ = false;
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute(R"#(
      CREATE TABLE test (
          group_id int, payload text, id int,
          PRIMARY KEY (group_id ASC, payload ASC, id ASC)
      );
  )#"));

  // Insert rows with group_id and payload cycled deterministically over the keyspace so that
  // every run produces the same table contents.
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO test SELECT (i % $1)::int, (ARRAY[$2])[(i % $3) + 1], i "
      "FROM generate_series(1, $0) AS i",
      kNumRows, kNumGroups, all_events_csv, kPayloads.size()));

  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  auto select_ids_for_deletion_query = Format(
      "SELECT id FROM test ORDER BY md5(id::text) LIMIT $0", kNumDeleted);
  const auto deleted_ids_rows = ASSERT_RESULT(conn.FetchRows<int32_t>(
      select_ids_for_deletion_query));
  std::unordered_set<int32_t> deleted_ids(deleted_ids_rows.begin(), deleted_ids_rows.end());

  // Delete pseudo-randomly chosen rows. The md5 hash of the
  // id gives a deterministic but well-distributed ordering across the keyspace, so the same
  // rows are picked on every run.
  ASSERT_OK(conn.ExecuteFormat(
      "DELETE FROM test WHERE id IN ($0)", select_ids_for_deletion_query));

  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  const std::string query_template = Format(
      "SELECT group_id, id FROM test WHERE payload IN ($0) AND group_id IN ($$0)",
      filtered_events_csv);

  // Force a small read page size so the scan exercises multiple paginated reads.
  ASSERT_OK(conn.Execute("SET yb_fetch_row_limit = 8"));

  std::vector<int> all_group_ids = Range(kNumGroups).ToContainer();

  size_t total_rows = 0;
  const auto start = MonoTime::Now();
  for (int iter = 0; iter != kNumQueries; ++iter) {
    // Pick kGroupsPerQuery random group_ids out of kNumGroups by shuffling the full list and
    // taking the prefix.
    std::shuffle(all_group_ids.begin(), all_group_ids.end(), rng);
    std::vector<int> chosen(
        all_group_ids.begin(), all_group_ids.begin() + kGroupsPerQuery);

    const auto query = Format(query_template, JoinElements(chosen, ", "));
    const auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>(query)));
    for (const auto& [group_id, id] : rows) {
      ASSERT_FALSE(deleted_ids.contains(id))
          << "Iteration " << iter << " returned group_id=" << group_id
          << " with deleted id=" << id;
    }
    total_rows += rows.size();
  }
  const auto finish = MonoTime::Now();
  LOG(INFO) << "Ran " << kNumQueries << " queries in " << (finish - start)
            << ", total rows returned: " << total_rows;
  ASSERT_GT(total_rows, 0u);
}

TEST_F(PgSingleTServerTest, BoundedBackwardScanWithLargeTransaction) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) = 10;
  constexpr int kNumRows = 20;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key BIGINT, k2 BIGINT, value BIGINT, PRIMARY KEY (k2 ASC, key ASC))"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO test (key, k2, value) SELECT i, i, -i FROM generate_series(1, $0) AS i",
      kNumRows));
  auto result = ASSERT_RESULT(conn.FetchAllAsString(
      "SELECT key FROM test WHERE key >= 1 AND value >= -1 ORDER BY k2 DESC"));
  ASSERT_EQ(result, "1");
}

// Test for https://github.com/yugabyte/yugabyte-db/issues/27031.
TEST_F(PgSingleTServerTest, BackwardScanOnIndexDescendingColumn) {
  constexpr int kNumRows = 20;
  auto conn = ASSERT_RESULT(Connect());

  // Create table.
  ASSERT_OK(conn.Execute("CREATE TABLE test(c1 INT, c2 INT, c3 INT)"));
  ASSERT_OK(conn.Execute("CREATE INDEX ON test(c3 DESC, c2 ASC, c1)"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO test SELECT i, i, null FROM generate_series(1, $0) AS i", kNumRows));

  // Make sure backward scan is triggered.
  const auto row_number = RandomUniformInt(1, kNumRows);
  const auto stmt = Format("SELECT c3 FROM test WHERE c2 in ($0) ORDER BY c3", row_number);
  const auto explain = ASSERT_RESULT(conn.FetchAllAsString("EXPLAIN ANALYZE " + stmt));
  ASSERT_TRUE(Slice(explain).starts_with("Index Only Scan Backward"));

  const auto result = ASSERT_RESULT(conn.FetchAllAsString(stmt));
  ASSERT_STR_EQ(ToUpperCase(result), "NULL");
}

TEST_F(PgSingleTServerTest, ApplyLargeTransactionAfterRestart) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) = 10;
  constexpr int kNumRows = 20;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key BIGINT, k2 BIGINT, value BIGINT, PRIMARY KEY (k2 ASC, key ASC))"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_and_skip_apply_intents_task_loop_ms) = 10;
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO test (key, k2, value) SELECT i, i, -i FROM generate_series(1, $0) AS i",
      kNumRows));
  std::this_thread::sleep_for(1s);
  ASSERT_OK(cluster_->RestartSync());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_and_skip_apply_intents_task_loop_ms) = 0;
  std::this_thread::sleep_for(1s);
  ASSERT_OK(cluster_->FlushTablets());
  conn = ASSERT_RESULT(Connect());
  auto result = ASSERT_RESULT(conn.FetchAllAsString(
      "SELECT key FROM test WHERE key >= 1 AND value >= -1 ORDER BY k2 DESC"));
  ASSERT_EQ(result, "1");
}

// During bootstrap, StrandEnqueue would fail with "Thread pool not ready" because the strand
// was only initialized after bootstrap, this can cause some intents of a large txn not applied.
TEST_F(PgSingleTServerTest, ApplyLargeTransactionAfterRestartWithoutFlush) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) = 3;
  constexpr int kNumRows = 30;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key INT PRIMARY KEY, value INT) SPLIT INTO 1 TABLETS"));

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO test SELECT i, -i FROM generate_series(1, $0) AS i", kNumRows));
  ASSERT_OK(conn.CommitTransaction());

  // Restart without flushing RocksDB so the apply state is not persisted to regular DB.
  // This forces WAL replay to re-encounter the APPLY_TRANSACTION record and re-initiate
  // the large transaction apply from scratch.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_flush_on_shutdown) = true;
  auto* tserver = cluster_->mini_tablet_server(0);
  tserver->Shutdown();

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_flush_on_shutdown) = false;
  ASSERT_OK(tserver->Start());
  ASSERT_OK(tserver->WaitStarted());

  // Wait for the large transaction intents to be fully applied after restart. Without the fix,
  // WaitForAllIntentsApplied will timeout.
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get(), MonoDelta::FromSeconds(30) * kTimeMultiplier));

  conn = ASSERT_RESULT(Connect());

  // Verify all rows are visible.
  auto count = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test"));
  ASSERT_EQ(count, kNumRows);

  auto sum = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT SUM(value) FROM test"));
  ASSERT_EQ(sum, -kNumRows * (kNumRows + 1) / 2);
}

// Older releases stored the apply state of a large transaction without its apply op id and log
// hybrid time. A tserver that finds such a state on restart must resume and complete the apply.
TEST_F(PgSingleTServerTest, ApplyLargeTransactionAfterRestartWithoutStoredApplyOpId) {
  constexpr int kApplyBatchRecords = 10;
  constexpr int kNumRows = 50;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) = kApplyBatchRecords;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (key INT PRIMARY KEY, value INT) SPLIT INTO 1 TABLETS"));
  auto peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"));
  ASSERT_EQ(peers.size(), 1);
  auto tablet = ASSERT_RESULT(peers.front()->shared_tablet());

  // Apply only the first batch, and store the apply state for the rest the way older releases did.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_store_apply_state_without_apply_op_id_and_log_ht) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_and_skip_apply_intents_task_loop_ms) = 10;
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO test SELECT i, -i FROM generate_series(1, $0) AS i", kNumRows));
  ASSERT_OK(conn.CommitTransaction());
  // The first batch and its apply state are written together.
  ASSERT_OK(WaitFor([&tablet]() -> Result<bool> {
    return VERIFY_RESULT(tablet->TEST_CountDBRecords(docdb::StorageDbType::kRegular)) >
           static_cast<size_t>(kApplyBatchRecords);
  }, 10s * kTimeMultiplier, "First apply batch"));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_store_apply_state_without_apply_op_id_and_log_ht) = false;
  const auto tablet_id = tablet->tablet_id();
  peers.clear();
  tablet.reset();
  // A later write, so the flushed op id the resume uses is above the real apply op id.
  auto other_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(other_conn.ExecuteFormat(
      "INSERT INTO test VALUES ($0, $1)", kNumRows + 1, -(kNumRows + 1)));

  // The restart flushes the apply state, and the transaction loader finds it on startup.
  StringWaiterLogSink log_waiter("has no apply op id, resuming it with op id");
  ASSERT_OK(cluster_->RestartSync());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_and_skip_apply_intents_task_loop_ms) = 0;
  ASSERT_OK(log_waiter.WaitFor(10s * kTimeMultiplier));
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get(), MonoDelta::FromSeconds(30) * kTimeMultiplier));

  // Make the finished apply durable, then restart without flushing: the later row must come back
  // from the WAL, and the loader must find no pending apply.
  ASSERT_OK(cluster_->FlushTablets());
  // Without log hybrid time, the resumed apply must still give the regular DB files a valid largest
  // hybrid time.
  peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"));
  tablet = ASSERT_RESULT(peers.front()->shared_tablet());
  for (const auto& file : tablet->regular_db()->GetLiveFilesMetaData()) {
    ASSERT_TRUE(file.largest.user_frontier) << file.ToString();
    auto ht = down_cast<docdb::ConsensusFrontier&>(*file.largest.user_frontier).hybrid_time();
    ASSERT_TRUE(ht.is_valid()) << file.ToString();
  }
  peers.clear();
  tablet.reset();
  conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO test VALUES ($0, $1)", kNumRows + 2, -(kNumRows + 2)));
  StringWaiterLogSink pending_applies_sink("pending applies");
  RegexWaiterLogSink load_finished_sink(Format(
      ".*T $0 P [0-9a-f]+: LoadFinished: starting transaction status resolution.*", tablet_id));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_flush_on_shutdown) = true;
  auto* tserver = cluster_->mini_tablet_server(0);
  tserver->Shutdown();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_flush_on_shutdown) = false;
  ASSERT_OK(tserver->Start());
  ASSERT_OK(tserver->WaitStarted());
  ASSERT_OK(load_finished_sink.WaitFor(30s * kTimeMultiplier));
  ASSERT_EQ(pending_applies_sink.GetEventCount(), 0);

  conn = ASSERT_RESULT(Connect());
  auto count = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test"));
  ASSERT_EQ(count, kNumRows + 2);
  auto sum = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT SUM(value) FROM test"));
  ASSERT_EQ(sum, -(kNumRows + 2) * (kNumRows + 3) / 2);
}

// A compaction that runs before the transactions are loaded must keep the tombstone of a row that a
// large transaction has not applied yet.
TEST_F(PgSingleTServerTest, CompactDeletedRowWhileLoadingTransactions) {
  constexpr int kApplyBatchRecords = 10;
  constexpr int kNumRows = 50;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) = kApplyBatchRecords;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cleanup_intents_sst_files) = false;
  // Otherwise bootstrap reads the recent segments for the retryable requests.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_retryable_request_timeout_secs) = 0;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE test (key INT, value INT, PRIMARY KEY (key ASC))"));
  auto peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"));
  ASSERT_EQ(peers.size(), 1);
  auto tablet = ASSERT_RESULT(peers.front()->shared_tablet());

  // Apply only the first batch, which does not reach the deleted row.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_and_skip_apply_intents_task_loop_ms) = 10;
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO test SELECT i, -i FROM generate_series(1, $0) AS i", kNumRows));
  ASSERT_OK(conn.CommitTransaction());
  ASSERT_OK(WaitFor([&tablet]() -> Result<bool> {
    return VERIFY_RESULT(tablet->TEST_CountDBRecords(docdb::StorageDbType::kRegular)) >=
           static_cast<size_t>(kApplyBatchRecords);
  }, 10s * kTimeMultiplier, "First apply batch"));
  ASSERT_OK(conn.ExecuteFormat("DELETE FROM test WHERE key = $0", kNumRows));

  // Replay of a transactional operation waits for the loader, so flush all storages with a write
  // from a new segment, for bootstrap to skip the previous one.
  ASSERT_OK(peers.front()->log()->AllocateSegmentAndRollOver());
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO test VALUES ($0, $1)", kNumRows + 1, -(kNumRows + 1)));
  auto open_txn_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(open_txn_conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(open_txn_conn.ExecuteFormat("INSERT INTO test VALUES ($0, 0)", kNumRows + 2));
  ASSERT_OK(cluster_->FlushTablets());
  peers.clear();
  tablet.reset();

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_history_cutoff_propagation_interval_ms) = 1;
  auto* tserver = cluster_->mini_tablet_server(0);
  tserver->Shutdown();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_load_transaction_delay_ms) =
      narrow_cast<int32_t>(ToMilliseconds(60s * kTimeMultiplier));
  ASSERT_OK(tserver->Start());
  ASSERT_OK(tserver->WaitStarted());
  peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"));
  tablet = ASSERT_RESULT(peers.front()->shared_tablet());
  ASSERT_OK(docdb::ForceRocksDBCompact(
      tablet->regular_db(),
      { .skip_flush = true, .compaction_reason = rocksdb::CompactionReason::kManualCompaction }));
  ASSERT_FALSE(tablet->transaction_participant()->AllTransactionsLoaded());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_load_transaction_delay_ms) = 0;

  conn = ASSERT_RESULT(Connect());
  const auto kDeletedRowQuery = Format("SELECT COUNT(*) FROM test WHERE key = $0", kNumRows);
  EXPECT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(kDeletedRowQuery)), 0) << "Before the apply";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_and_skip_apply_intents_task_loop_ms) = 0;
  ASSERT_OK(WaitFor([&tablet] {
    return tablet->transaction_participant()->GetNumRunningTransactions() <= 1;
  }, 30s * kTimeMultiplier, "Only the open transaction is left"));
  EXPECT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(kDeletedRowQuery)), 0) << "After the apply";
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test")), kNumRows);
}

// The cleanup of intents SST files must wait for the transactions to load, not retry in a loop.
TEST_F(PgSingleTServerTest, IntentsCleanupWhileLoadingTransactions) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE test (key INT PRIMARY KEY) SPLIT INTO 1 TABLETS"));
  // Keep the intents of a committed transaction, for the loader to have a transaction to load.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transaction_ignore_applying_probability) = 1.0;
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES (1)"));
  ASSERT_OK(conn.CommitTransaction());
  ASSERT_OK(cluster_->FlushTablets());
  auto peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"));
  ASSERT_EQ(peers.size(), 1);
  const auto tablet_id = peers.front()->tablet_id();
  peers.clear();

  auto* tserver = cluster_->mini_tablet_server(0);
  tserver->Shutdown();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_load_transaction_delay_ms) =
      narrow_cast<int32_t>(ToMilliseconds(60s * kTimeMultiplier));
  const auto old_vlog_level = google::SetVLOGLevel("tablet", 4);
  auto restore_vlog_level = ScopeExit([old_vlog_level] {
    google::SetVLOGLevel("tablet", old_vlog_level);
  });
  RegexWaiterLogSink log_sink(Format(
      ".*T $0 P [0-9a-f]+: DoCleanupIntentFiles: Cannot delete because of running.*", tablet_id));
  ASSERT_OK(tserver->Start());
  ASSERT_OK(tserver->WaitStarted());
  ASSERT_OK(log_sink.WaitFor(10s * kTimeMultiplier));
  std::this_thread::sleep_for(1s);
  const auto num_attempts = log_sink.GetEventCount();
  peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"));
  ASSERT_FALSE(ASSERT_RESULT(
      peers.front()->shared_tablet())->transaction_participant()->AllTransactionsLoaded());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_load_transaction_delay_ms) = 0;
  ASSERT_LE(num_attempts, 5);
}

class PgSmallRpcWorkersTest : public PgSingleTServerTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rpc_workers_limit) = 32;

    PgSingleTServerTest::SetUp();
  }

  void TestManyYsqlConnections();
};

// Reproduces the pile-up behind issue #36104: preloading gives each connection a large catalog
// read and a prefetch limit of one serializes those reads, so the connections are released
// together and reach the rest of startup at the same instant with few RPC workers to serve them.
class PgThrottledCatalogPrefetchTest : public PgSmallRpcWorkersTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_catalog_preload_additional_tables) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_max_concurrent_ysql_catalog_prefetches) = 1;

    PgSmallRpcWorkersTest::SetUp();
  }
};

void PgSmallRpcWorkersTest::TestManyYsqlConnections() {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE test (key BIGINT PRIMARY KEY, value BIGINT)"));
  // The version increment is used to make sure that all the new connections which will be created
  // simultaneously will load new cache.
  ASSERT_OK(IncrementAllDBCatalogVersions(conn));
  ThreadHolder threads;
  std::atomic<int> key = 0;
  constexpr auto kConnectionCount = 64;
  CountDownLatch latch(kConnectionCount);
  for ([[maybe_unused]] auto _  : std::views::iota(0, kConnectionCount)) {
    threads.AddThread([this, &stop = threads.stop_flag(), &key, &latch] {
      latch.CountDown();
      latch.Wait();
      auto new_conn = ASSERT_RESULT(Connect());
      while (!stop.load()) {
        auto k = ++key;
        auto res = new_conn.ExecuteFormat("INSERT INTO test (key, value) VALUES ($0, -$0)", k);
        if (res.ok()) {
          continue;
        }
        auto msg = res.ToString();
        ASSERT_TRUE(msg.contains("Invalid column number") ||
                    msg.contains("marked for deletion in table") ||
                    msg.contains("schema version mismatch for table")) << res;
      }
    });
  }
  latch.Wait();
  for ([[maybe_unused]] auto _ : std::views::iota(0, 3)) {
    ASSERT_OK(conn.Execute("ALTER TABLE test ADD COLUMN v2 BIGINT"));
    std::this_thread::sleep_for(1s);
    ASSERT_OK(conn.Execute("ALTER TABLE test DROP COLUMN v2"));
    std::this_thread::sleep_for(1s);
  }
}

TEST_F_EX(PgSingleTServerTest, ManyYsqlConnections, PgSmallRpcWorkersTest) {
  TestManyYsqlConnections();
}

TEST_F_EX(PgSingleTServerTest, ManyYsqlConnectionsWithThrottledCatalogPrefetch,
          PgThrottledCatalogPrefetchTest) {
  TestManyYsqlConnections();
}

TEST_F(PgSingleTServerTest, IterKeyInvalidationDuringBackwardScan) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_fast_backward_scan) = false;

  constexpr size_t kNumKeys = 200;
  const auto kKeys = std::views::iota(0ULL, kNumKeys);

  use_colocation_ = false;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (h INT, r TEXT, v INT, PRIMARY KEY ((h) HASH, r DESC)) "
      "SPLIT INTO 1 TABLETS"));
  std::mt19937_64 rng(42);
  std::vector<std::string> rs(kNumKeys);
  for (auto i : kKeys) {
    // Here we need "magic" key length. So with doc hybrid time this key is encoded as 64 bytes.
    // But if key is written as a part of transaction, i.e. hybrid time has non-zero write time.
    // Then it is encoded as 65 bytes, which is causing KeyBuffer relocation.
    rs[i] = RandomHumanReadableString(RandomUniformInt(37, 42), &rng);
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO test VALUES ($0, '$1', 0)", i, rs[i]));
  }
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());
  for (auto i : kKeys) {
    ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
    ASSERT_OK(conn.ExecuteFormat("DELETE FROM test WHERE h = $0 AND r = '$1'", i, rs[i]));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO test VALUES ($0, '$1', 1)", i, rs[i]));
    ASSERT_OK(conn.CommitTransaction());
  }
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_transaction_ignore_applying_probability) = 1.0;

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  for (auto i : kKeys) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO test VALUES ($0, '{', 0)", i));
  }
  ASSERT_OK(conn.CommitTransaction());

  for (auto i : kKeys) {
    LOG(INFO) << "Query key: " << i;
    auto rows = ASSERT_RESULT(conn.FetchAllAsString(Format(
        "SELECT h, v FROM test WHERE h = $0 ORDER BY r LIMIT 1", i)));
    LOG(INFO) << "Rows: " << rows;
    ASSERT_EQ(rows, Format("$0, 1", i));
  }
}

TEST_F(PgSingleTServerTest, BloomFilterIn) {
  constexpr int kIterations = 1000;
  constexpr int32_t kMinKey = 1;
  constexpr int32_t kMaxKey = 20;

  use_colocation_ = false;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (k INT PRIMARY KEY, v INT) "
      "SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO test (SELECT i * 4, i * 2 FROM GENERATE_SERIES(1, 5) AS i)"));
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  ASSERT_OK(conn.Execute(
      "INSERT INTO test (SELECT i * 4 - 2, i * 2 - 1 FROM GENERATE_SERIES(1, 5) AS i)"));
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  auto peers = ASSERT_RESULT(ListTabletPeersForTableName(cluster_.get(), "test"));
  ASSERT_EQ(peers.size(), 1);
  auto get_useful = [
      stats = ASSERT_RESULT(peers.front()->shared_tablet())->regulardb_statistics()] {
    return stats->getTickerCount(rocksdb::BLOOM_FILTER_USEFUL);
  };

  auto useful_before = get_useful();
  std::mt19937_64 rng(42);
  for (int i = 0; i != kIterations; ++i) {
    auto pattern = RandomUniformInt<uintptr_t>(0, (1ULL << (kMaxKey - kMinKey + 1)) - 1, &rng);
    std::vector<int32_t> keys;
    for (int k : std::views::iota(kMinKey, kMaxKey + 1)) {
      if (pattern & (1ULL << (k - kMinKey))) {
        keys.push_back(k);
      }
    }

    auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>(
        Format("SELECT k, v FROM test WHERE k IN ($0)", JoinElements(keys, ", ")))));
    LOG(INFO) << "Rows: " << AsString(rows) << ", useful: " << get_useful();

    std::vector<int32_t> found_keys;

    for (const auto& [k, v] : rows) {
      found_keys.push_back(k);
      ASSERT_EQ(v * 2, k);
    }

    std::sort(found_keys.begin(), found_keys.end());
    std::vector<int32_t> expected_keys;
    for (const auto k : keys) {
      if (!(k & 1)) {
        expected_keys.push_back(k);
      }
    }

    ASSERT_EQ(AsString(expected_keys), AsString(found_keys));
  }

  ASSERT_GT(get_useful(), useful_before);
}

class PgSmallBlockCacheTest : public PgSingleTServerTest {
  void OverrideMiniClusterOptions(MiniClusterOptions* options) override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_cache_size_bytes) = 1_MB;
  }
};

TEST_F_EX(PgSingleTServerTest, BloomFilterPerf, PgSmallBlockCacheTest) {
  constexpr int kIterations = 1000;
  auto payload = RandomHumanReadableString(5_KB);
  constexpr int32_t kNumDiskRows = RegularBuildVsDebugVsSanitizers(100, 10, 1) * 1000;
  constexpr int32_t kNumMemoryRows = 50;

  use_colocation_ = false;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test (k INT PRIMARY KEY, v TEXT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO test (SELECT i * 2, '$1' FROM GENERATE_SERIES(0, $0) AS i)",
      kNumDiskRows - 1, payload));
  ASSERT_OK(WaitForAllIntentsApplied(cluster_.get()));
  ASSERT_OK(cluster_->FlushTablets());

  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO test (SELECT i * $1 + 1, '' FROM GENERATE_SERIES(0, $0) AS i)",
      kNumMemoryRows - 1, kNumDiskRows / kNumMemoryRows));

  std::mt19937_64 rng(42);
  auto start = MonoTime::Now();
  std::vector<int32_t> keys;
  for (int i = 0; i != kIterations; ++i) {
    auto pattern = RandomUniformInt<uintptr_t>(0, (1ULL << kNumMemoryRows) - 1, &rng);
    keys.clear();
    for (int k : std::views::iota(0, kNumMemoryRows)) {
      if (pattern & (1ULL << k)) {
        keys.push_back(k * (kNumDiskRows / kNumMemoryRows) + 1);
      }
    }

    auto max_length = ASSERT_RESULT(conn.FetchRow<int32_t>(
        Format("SELECT MAX(LENGTH(v)) FROM test WHERE k IN ($0)", JoinElements(keys, ", "))));
    ASSERT_EQ(max_length, 0);
  }
  auto finish = MonoTime::Now();
  LOG(INFO) << "Time passed: " << finish - start;
}

}  // namespace pgwrapper
}  // namespace yb
