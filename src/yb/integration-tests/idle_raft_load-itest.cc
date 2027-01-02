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

#include <sys/wait.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <string>
#include <vector>

#include <boost/algorithm/string/split.hpp>

#include "yb/client/client.h"
#include "yb/client/schema.h"
#include "yb/client/table_creator.h"
#include "yb/client/yb_table_name.h"

#include "yb/integration-tests/external_mini_cluster-itest-base.h"
#include "yb/integration-tests/external_mini_cluster.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/monotime.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/subprocess.h"
#include "yb/util/test_thread_holder.h"

using namespace std::literals;
using namespace yb::size_literals;

DEFINE_NON_RUNTIME_int32(idle_raft_test_num_tables, 2, "Number of tables to create.");
DEFINE_NON_RUNTIME_int32(idle_raft_test_tablets_per_table, 6,
    "Number of tablets per table. With RF3 on 3 tservers every tserver hosts "
    "num_tables * tablets_per_table replicas.");
DEFINE_NON_RUNTIME_int32(idle_raft_test_idle_secs, 5, "Length of each measured idle window.");
DEFINE_NON_RUNTIME_int32(idle_raft_test_settle_secs, 5,
    "Wait after the load balancer becomes idle and before measuring.");
DEFINE_NON_RUNTIME_int32(idle_raft_test_create_threads, 8, "Number of threads creating tables.");
DEFINE_NON_RUNTIME_int32(idle_raft_test_timeout_secs, 1800,
    "Timeout for table creation and for the load balancer to become idle.");
DEFINE_NON_RUNTIME_int64(idle_raft_test_tserver_memory_limit_bytes, 32_GB,
    "Hard memory limit for each tserver.");
DEFINE_NON_RUNTIME_string(idle_raft_test_tserver_flags, "",
    "Comma-separated extra tserver flags, e.g. --enable_multi_raft_heartbeat_batcher=true.");
DEFINE_NON_RUNTIME_string(idle_raft_test_perf_dir, "",
    "If set, record a perf profile of the first idle_raft_test_perf_tservers tservers to "
    "ts<N>.perf.data in this directory, in an extra idle window after the measured ones. Linux "
    "only.");
DEFINE_NON_RUNTIME_int32(idle_raft_test_perf_tservers, 1,
    "Number of tservers to profile. The perf processes share the per-user "
    "perf_event_mlock_kb budget, so profiling all of them can fail to map buffers.");
DEFINE_NON_RUNTIME_string(idle_raft_test_perf_binary, "/usr/bin/perf",
    "perf binary used by idle_raft_test_perf_dir.");
DEFINE_NON_RUNTIME_int32(idle_raft_test_perf_frequency, 999, "perf record sampling frequency.");

namespace yb {

namespace {

struct TServerCounters {
  int64_t utime_ms = 0;
  int64_t stime_ms = 0;
  int64_t voluntary_switches = 0;
  int64_t involuntary_switches = 0;
  int64_t update_consensus = 0;
  int64_t multi_raft_update_consensus = 0;

  TServerCounters operator-(const TServerCounters& rhs) const {
    return {
      .utime_ms = utime_ms - rhs.utime_ms,
      .stime_ms = stime_ms - rhs.stime_ms,
      .voluntary_switches = voluntary_switches - rhs.voluntary_switches,
      .involuntary_switches = involuntary_switches - rhs.involuntary_switches,
      .update_consensus = update_consensus - rhs.update_consensus,
      .multi_raft_update_consensus = multi_raft_update_consensus - rhs.multi_raft_update_consensus,
    };
  }

  int64_t cpu_ms() const {
    return utime_ms + stime_ms;
  }
};

struct WindowResult {
  MonoDelta duration;
  std::vector<TServerCounters> deltas;

  double PerSec(int64_t value) const {
    return value / duration.ToSeconds();
  }

  int64_t TotalCpuMs() const {
    int64_t result = 0;
    for (const auto& delta : deltas) {
      result += delta.cpu_ms();
    }
    return result;
  }

  // Cores used by all tservers together.
  double TotalCores() const {
    return TotalCpuMs() / static_cast<double>(MonoTime::kMillisecondsPerSecond) /
           duration.ToSeconds();
  }
};

struct ReplicaCounts {
  int replicas = 0;
  int leaders = 0;
};

} // namespace

// Measures the CPU that tservers spend while every tablet is idle, which is dominated by Raft
// heartbeats. Defaults are small so the test is fast in regular runs. Scale it up via
// idle_raft_test_* flags to benchmark.
class IdleRaftLoadTest : public ExternalMiniClusterITestBase {
 protected:
  void SetUpOptions(ExternalMiniClusterOptions& opts) override {
    ExternalMiniClusterITestBase::SetUpOptions(opts);
    opts.num_tablet_servers = 3;
    opts.replication_factor = 3;
    opts.extra_master_flags.push_back("--max_create_tablets_per_ts=1000000");
    opts.extra_master_flags.push_back(Format("--tablet_creation_timeout_ms=$0",
        FLAGS_idle_raft_test_timeout_secs * MonoTime::kMillisecondsPerSecond));
    // Production values: the mini cluster enables tracing and raises the missed heartbeat periods.
    opts.extra_tserver_flags.push_back("--enable_tracing=false");
    opts.extra_tserver_flags.push_back("--leader_failure_max_missed_heartbeat_periods=6");
    // Log to files like production, the stderr pipe to the test process is not free.
    opts.extra_tserver_flags.push_back("--logtostderr=false");
    opts.extra_tserver_flags.push_back(
        Format("--memory_limit_hard_bytes=$0", FLAGS_idle_raft_test_tserver_memory_limit_bytes));
    if (!FLAGS_idle_raft_test_tserver_flags.empty()) {
      std::vector<std::string> flags;
      boost::split(flags, FLAGS_idle_raft_test_tserver_flags, [](char c) { return c == ','; });
      for (auto& flag : flags) {
        if (!flag.empty()) {
          opts.extra_tserver_flags.push_back(std::move(flag));
        }
      }
    }
  }

  MonoDelta Timeout() const {
    return MonoDelta::FromSeconds(FLAGS_idle_raft_test_timeout_secs);
  }

  Result<int64_t> GetTServerMetric(size_t idx, const char* metric, const char* field) {
    return cluster_->tablet_server(idx)->GetMetric<int64_t>(
        "server", "yb.tabletserver", metric, field);
  }

  Result<TServerCounters> ReadCounters(size_t idx) {
    TServerCounters result;
    result.utime_ms = VERIFY_RESULT(GetTServerMetric(idx, "cpu_utime", "value"));
    result.stime_ms = VERIFY_RESULT(GetTServerMetric(idx, "cpu_stime", "value"));
    result.voluntary_switches = VERIFY_RESULT(GetTServerMetric(
        idx, "voluntary_context_switches", "value"));
    result.involuntary_switches = VERIFY_RESULT(GetTServerMetric(
        idx, "involuntary_context_switches", "value"));
    result.update_consensus = VERIFY_RESULT(GetTServerMetric(
        idx, "handler_latency_yb_consensus_ConsensusService_UpdateConsensus", "total_count"));
    // The histogram exists only after the first batched call.
    result.multi_raft_update_consensus = ResultToValue(GetTServerMetric(
        idx, "handler_latency_yb_consensus_ConsensusService_MultiRaftUpdateConsensus",
        "total_count"), int64_t{0});
    return result;
  }

  Result<std::vector<TServerCounters>> ReadAllCounters() {
    std::vector<TServerCounters> result;
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      result.push_back(VERIFY_RESULT(ReadCounters(i)));
    }
    return result;
  }

  Result<ReplicaCounts> CountReplicas(size_t idx) {
    tserver::ListTabletsForTabletServerRequestPB req;
    tserver::ListTabletsForTabletServerResponsePB resp;
    rpc::RpcController rpc;
    rpc.set_timeout(30s);
    auto proxy = cluster_->GetProxy<tserver::TabletServerServiceProxy>(
        cluster_->tablet_server(idx));
    RETURN_NOT_OK(proxy.ListTabletsForTabletServer(req, &resp, &rpc));
    ReplicaCounts result;
    for (const auto& entry : resp.entries()) {
      ++result.replicas;
      if (entry.is_leader()) {
        ++result.leaders;
      }
    }
    return result;
  }

  Result<std::vector<std::unique_ptr<Subprocess>>> StartPerf() {
    std::vector<std::unique_ptr<Subprocess>> result;
    if (FLAGS_idle_raft_test_perf_dir.empty()) {
      return result;
    }
    auto num_tservers = std::min<size_t>(
        cluster_->num_tablet_servers(), FLAGS_idle_raft_test_perf_tservers);
    for (size_t i = 0; i != num_tservers; ++i) {
      auto perf = std::make_unique<Subprocess>(
          FLAGS_idle_raft_test_perf_binary, std::vector<std::string>{
              FLAGS_idle_raft_test_perf_binary, "record", "-g",
              "-F", std::to_string(FLAGS_idle_raft_test_perf_frequency),
              "-p", std::to_string(cluster_->tablet_server(i)->pid()),
              "-o", Format("$0/ts$1.perf.data", FLAGS_idle_raft_test_perf_dir, i)});
      RETURN_NOT_OK(perf->Start());
      result.push_back(std::move(perf));
    }
    return result;
  }

  // Stops and waits for every perf process, then returns the first error. SIGINT lets perf finish
  // its output file.
  Status StopPerf(std::vector<std::unique_ptr<Subprocess>>* perfs) {
    Status result;
    for (auto& perf : *perfs) {
      auto status = perf->Kill(SIGINT);
      if (result.ok()) {
        result = status;
      }
    }
    for (auto& perf : *perfs) {
      int wait_status = 0;
      auto status = perf->Wait(&wait_status);
      // perf re-raises the SIGINT once its output is written. Anything else means it exited early.
      if (status.ok() && !(WIFSIGNALED(wait_status) && WTERMSIG(wait_status) == SIGINT) &&
          !(WIFEXITED(wait_status) && WEXITSTATUS(wait_status) == 0)) {
        status = STATUS_FORMAT(RuntimeError, "perf failed, wait status $0", wait_status);
      }
      if (result.ok()) {
        result = status;
      }
    }
    perfs->clear();
    return result;
  }

  // In a window of its own: perf's sampling is charged to the tservers' CPU.
  Status RecordPerf() {
    auto perfs = VERIFY_RESULT(StartPerf());
    if (perfs.empty()) {
      return Status::OK();
    }
    SleepFor(FLAGS_idle_raft_test_idle_secs * 1s);
    return StopPerf(&perfs);
  }

  Result<WindowResult> MeasureIdleWindow() {
    auto before = VERIFY_RESULT(ReadAllCounters());
    auto start = MonoTime::Now();
    SleepFor(FLAGS_idle_raft_test_idle_secs * 1s);
    auto after = VERIFY_RESULT(ReadAllCounters());
    WindowResult result { .duration = MonoTime::Now() - start, .deltas = {} };
    for (size_t i = 0; i != after.size(); ++i) {
      result.deltas.push_back(after[i] - before[i]);
    }
    return result;
  }

  void LogWindow(const std::string& name, const WindowResult& window,
                 const std::vector<ReplicaCounts>& replicas) {
    for (size_t i = 0; i != window.deltas.size(); ++i) {
      const auto& delta = window.deltas[i];
      LOG(INFO) << name << " ts" << i
                << ": replicas " << (replicas.empty() ? 0 : replicas[i].replicas)
                << ", leaders " << (replicas.empty() ? 0 : replicas[i].leaders)
                << ", cpu " << FixedPoint(window.PerSec(delta.cpu_ms()), 2)
                << " ms/s (user " << FixedPoint(window.PerSec(delta.utime_ms), 2)
                << ", sys " << FixedPoint(window.PerSec(delta.stime_ms), 2)
                << "), context switches/s voluntary "
                << FixedPoint(window.PerSec(delta.voluntary_switches), 2)
                << " involuntary " << FixedPoint(window.PerSec(delta.involuntary_switches), 2)
                << ", UpdateConsensus/s " << FixedPoint(window.PerSec(delta.update_consensus), 2)
                << ", MultiRaftUpdateConsensus/s "
                << FixedPoint(window.PerSec(delta.multi_raft_update_consensus), 2);
    }
    LOG(INFO) << name << " total: " << FixedPoint(window.TotalCores(), 3) << " cores over "
              << window.duration;
  }

  Status CreateTable(const client::YBTableName& name) {
    client::YBSchemaBuilder b;
    b.AddColumn("k")->Type(DataType::INT32)->NotNull()->HashPrimaryKey();
    b.AddColumn("v")->Type(DataType::INT32)->NotNull();
    client::YBSchema schema;
    RETURN_NOT_OK(b.Build(&schema));
    return client_->NewTableCreator()->table_name(name)
        .schema(&schema)
        .num_tablets(FLAGS_idle_raft_test_tablets_per_table)
        .timeout(Timeout())
        .Create();
  }
};

TEST_F(IdleRaftLoadTest, Measure) {
  ASSERT_OK(StartCluster(ExternalMiniClusterOptions()));
  client_->TEST_set_admin_operation_timeout(Timeout());

  auto base = ASSERT_RESULT(MeasureIdleWindow());
  LogWindow("BASE", base, {});

  const std::string kNamespace = "idle_raft_test";
  ASSERT_OK(client_->CreateNamespaceIfNotExists(kNamespace, YQL_DATABASE_CQL));
  const int num_tables = FLAGS_idle_raft_test_num_tables;
  LOG(INFO) << "Creating " << num_tables << " tables with "
            << FLAGS_idle_raft_test_tablets_per_table << " tablets each";
  auto create_start = MonoTime::Now();
  {
    std::atomic<int> next_table{0};
    TestThreadHolder threads;
    for (int t = 0; t < FLAGS_idle_raft_test_create_threads; ++t) {
      threads.AddThreadFunctor([this, &next_table, &kNamespace, num_tables] {
        for (;;) {
          int i = next_table.fetch_add(1);
          if (i >= num_tables) {
            break;
          }
          ASSERT_OK(CreateTable(
              client::YBTableName(YQL_DATABASE_CQL, kNamespace, Format("t$0", i))));
        }
      });
    }
    threads.JoinAll();
  }
  ASSERT_FALSE(HasFatalFailure());
  LOG(INFO) << "Tables created in " << (MonoTime::Now() - create_start);

  // Leaders start unevenly spread; the load balancer moves them. It can report idle before it has
  // looked at the new tablets, so also wait for the leader counts to even out.
  auto balance_start = MonoTime::Now();
  const int expected_replicas = num_tables * FLAGS_idle_raft_test_tablets_per_table;
  std::vector<ReplicaCounts> replicas;
  ASSERT_OK(WaitFor([this, &replicas, expected_replicas]() -> Result<bool> {
    replicas.clear();
    int min_leaders = std::numeric_limits<int>::max();
    int max_leaders = 0;
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      replicas.push_back(VERIFY_RESULT(CountReplicas(i)));
      if (replicas.back().replicas < expected_replicas) {
        return false;
      }
      min_leaders = std::min(min_leaders, replicas.back().leaders);
      max_leaders = std::max(max_leaders, replicas.back().leaders);
    }
    return max_leaders - min_leaders <= std::max(1, max_leaders / 50);
  }, Timeout(), "Leaders balanced"));
  ASSERT_OK(cluster_->WaitForLoadBalancerToBecomeIdle(client_, Timeout()));
  LOG(INFO) << "Leaders balanced in " << (MonoTime::Now() - balance_start);
  SleepFor(FLAGS_idle_raft_test_settle_secs * 1s);

  int total_replicas = 0;
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    replicas[i] = ASSERT_RESULT(CountReplicas(i));
    total_replicas += replicas[i].replicas;
  }

  auto loaded = ASSERT_RESULT(MeasureIdleWindow());
  LogWindow("LOADED", loaded, replicas);
  ASSERT_OK(RecordPerf());

  constexpr int kReplicasPerReport = 1000;
  const auto extra_cores = loaded.TotalCores() - base.TotalCores();
  LOG(INFO) << "SUMMARY: " << total_replicas << " replicas, base "
            << FixedPoint(base.TotalCores(), 3) << " cores, loaded "
            << FixedPoint(loaded.TotalCores(), 3) << " cores, "
            << FixedPoint(extra_cores * kReplicasPerReport / total_replicas, 3)
            << " cores per " << kReplicasPerReport << " idle replicas";

  // Drains ts0's leaders, as a rolling restart does: dormant tablets have to wake before they can
  // hand over leadership.
  auto drain_start = MonoTime::Now();
  ASSERT_OK(cluster_->AddTServerToLeaderBlacklist(
      cluster_->GetLeaderMaster(), cluster_->tablet_server(0)));
  ASSERT_OK(WaitFor([this]() -> Result<bool> {
    return VERIFY_RESULT(CountReplicas(0)).leaders == 0;
  }, Timeout(), "ts0 leads no tablet"));
  LOG(INFO) << "DRAIN: " << replicas[0].leaders << " leaders moved off ts0 in "
            << (MonoTime::Now() - drain_start);
}

}  // namespace yb
