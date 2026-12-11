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

#include <array>
#include <atomic>
#include <future>
#include <map>
#include <string>
#include <vector>

#include "yb/client/ql-dml-test-base.h"
#include "yb/client/table.h"
#include "yb/client/table_handle.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus.pb.h"
#include "yb/consensus/dormant_raft.h"

#include "yb/integration-tests/mini_cluster.h"

#include "yb/tablet/mvcc.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/metrics.h"
#include "yb/util/random_util.h"
#include "yb/util/test_thread_holder.h"

using namespace std::literals;

DECLARE_bool(enable_history_cutoff_propagation);
DECLARE_bool(enable_load_balancing);
DECLARE_bool(enable_quiescent_tablets);
DECLARE_int32(interval_durable_wal_write_ms);
DECLARE_int32(leader_lease_duration_ms);
DECLARE_int32(quiescent_tablet_idle_sec);
DECLARE_uint32(raft_dormant_idle_ms);
DECLARE_bool(raft_enable_dormant_tablets);
DECLARE_double(TEST_dormant_raft_drop_response_probability);

METRIC_DECLARE_gauge_int64(log_wal_sync_overdue_ms);

namespace yb {

namespace {

constexpr size_t kNumTablets = 3;
constexpr int kNumKeys = 30;

struct LeaderInfo {
  TabletServerId uuid;
  int64_t term;

  bool operator==(const LeaderInfo&) const = default;

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(uuid, term);
  }
};

using Leaders = std::map<TabletId, LeaderInfo>;

struct DormantCounts {
  size_t leader = 0;
  size_t follower = 0;

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(leader, follower);
  }
};

Result<int64_t> WalSyncOverdueMs(const tablet::TabletPeerPtr& peer) {
  auto tablet = VERIFY_RESULT(peer->shared_tablet());
  auto metric = tablet->GetTabletMetricsEntity()->FindOrNull<FunctionGauge<int64_t>>(
      METRIC_log_wal_sync_overdue_ms);
  SCHECK(metric, NotFound, "No log_wal_sync_overdue_ms");
  return metric->value();
}

Result<HybridTime> FollowerSafeTime(const tablet::TabletPeerPtr& peer) {
  auto tablet = VERIFY_RESULT(peer->shared_tablet());
  return tablet->mvcc_manager()->SafeTimeForFollower(HybridTime::kMin, CoarseTimePoint::min());
}

} // namespace

class DormantRaftTest : public client::KeyValueTableTest<MiniCluster> {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_raft_enable_dormant_tablets) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_raft_dormant_idle_ms) = 500;
    // Keep replicas and leaders where the tests put them.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
    SetNumTablets(static_cast<int>(kNumTablets));
    mini_cluster_opt_.num_tablet_servers = static_cast<size_t>(ReplicationFactor());
    KeyValueTableTest::SetUp();
    CreateTable(client::Transactional::kFalse);
    ASSERT_OK(WriteKeys(0));
  }

  // Dormant (tablet, follower) pairs when every tablet is dormant.
  size_t NumPairs() {
    return kNumTablets * static_cast<size_t>(ReplicationFactor() - 1);
  }

  tserver::TabletServer* Server(size_t idx) {
    return cluster_->mini_tablet_server(idx)->server();
  }

  TabletServerId ServerUuid(size_t idx) {
    return cluster_->mini_tablet_server(idx)->server()->permanent_uuid();
  }

  consensus::DormantRaftManager& Manager(size_t idx) {
    return Server(idx)->tablet_manager()->dormant_raft_manager();
  }

  // Sums over running tservers.
  DormantCounts CountDormant() {
    DormantCounts result;
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      auto* server = Server(i);
      if (!server) {
        continue;
      }
      auto& manager = server->tablet_manager()->dormant_raft_manager();
      result.leader += manager.leader().NumTablets();
      result.follower += manager.follower().NumTablets();
    }
    return result;
  }

  Status WaitDormant(size_t num_pairs, MonoDelta timeout = 30s) {
    return LoggedWaitFor([this, num_pairs] {
      auto counts = CountDormant();
      YB_LOG_EVERY_N_SECS(INFO, 5) << "Dormant: " << counts.ToString();
      return counts.leader == num_pairs && counts.follower == num_pairs;
    }, timeout * kTimeMultiplier, Format("$0 dormant pairs", num_pairs));
  }

  Status WaitAllDormant(MonoDelta timeout = 30s) {
    return WaitDormant(NumPairs(), timeout);
  }

  // Waits until every tablet led by server 0 is dormant toward the follower on server idx.
  Status WaitDormantToward(size_t idx) {
    return LoggedWaitFor([this, uuid = ServerUuid(idx)] {
      return Manager(0).leader().NumTablets(uuid) == kNumTablets;
    }, 30s * kTimeMultiplier, Format("Tablets dormant toward $0", idx));
  }

  Status WaitAllQuiescent() {
    return LoggedWaitFor([this] {
      for (const auto& peer : ListTableTabletPeers(cluster_.get(), table_->id())) {
        if (!peer->IsQuiescent()) {
          return false;
        }
      }
      return true;
    }, 30s * kTimeMultiplier, "All replicas quiescent");
  }

  Result<Leaders> GetLeaders() {
    Leaders result;
    for (const auto& peer : ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id())) {
      auto term = peer->LeaderTerm();
      if (term == OpId::kUnknownTerm) {
        continue;
      }
      auto [it, inserted] = result.emplace(
          peer->tablet_id(), LeaderInfo{.uuid = peer->permanent_uuid(), .term = term});
      SCHECK(inserted, IllegalState, Format("Two leaders for $0", peer->tablet_id()));
    }
    SCHECK_EQ(result.size(), kNumTablets, IllegalState, "Not every tablet has a leader");
    return result;
  }

  // Waits until every tablet has a single leader, none of them on the excluded server.
  Result<Leaders> WaitForLeaders(const TabletServerId& excluded = {}) {
    Leaders result;
    RETURN_NOT_OK(WaitFor([this, &excluded, &result]() -> Result<bool> {
      auto leaders = GetLeaders();
      if (!leaders.ok()) {
        return false;
      }
      for (const auto& [tablet_id, leader] : *leaders) {
        if (leader.uuid == excluded) {
          return false;
        }
      }
      result = std::move(*leaders);
      return true;
    }, 60s * kTimeMultiplier, "Wait for leaders"));
    return result;
  }

  Status TransferAllLeadersTo(size_t idx) {
    auto leaders = VERIFY_RESULT(GetLeaders());
    for (const auto& [tablet_id, leader] : leaders) {
      RETURN_NOT_OK(TransferLeadership(cluster_.get(), tablet_id, ServerUuid(idx)));
    }
    return Status::OK();
  }

  Status CheckLeases() {
    for (const auto& peer : ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id())) {
      RETURN_NOT_OK(VERIFY_RESULT(peer->GetConsensus())->CheckIsActiveLeaderAndHasLease());
    }
    return Status::OK();
  }

  Status WriteKeys(int32_t value) {
    auto session = NewSession();
    for (int32_t key = 0; key != kNumKeys; ++key) {
      RETURN_NOT_OK(WriteRow(session, key, value));
    }
    return Status::OK();
  }

  void TestDisableAtRuntime(bool* flag, bool disabling_value);

  // One tserver per replica.
  int32_t ReplicationFactor() override {
    return 3;
  }

  Status CheckKeys(int32_t value) {
    auto rows = VERIFY_RESULT(SelectAllRows(NewSession()));
    SCHECK_EQ(rows.size(), kNumKeys, IllegalState, "Wrong number of rows");
    for (const auto& [key, row_value] : rows) {
      SCHECK_EQ(row_value, value, IllegalState, Format("Wrong value for key $0", key));
    }
    return Status::OK();
  }
};

// Idle tablets become dormant toward every follower and stay so with the same leaders, which keep
// their leases without per-tablet heartbeats.
TEST_F(DormantRaftTest, Enter) {
  ASSERT_OK(WaitAllDormant());
  auto leaders = ASSERT_RESULT(GetLeaders());

  std::this_thread::sleep_for(FLAGS_leader_lease_duration_ms * 3ms);

  ASSERT_EQ(CountDormant().leader, NumPairs());
  ASSERT_EQ(CountDormant().follower, NumPairs());
  ASSERT_EQ(ASSERT_RESULT(GetLeaders()), leaders);
  ASSERT_OK(CheckLeases());
  ASSERT_OK(CheckKeys(0));
  // Reads do not wake tablets.
  ASSERT_EQ(CountDormant().leader, NumPairs());
}

TEST_F(DormantRaftTest, WriteWakes) {
  for (int32_t value = 1; value <= 3; ++value) {
    ASSERT_OK(WaitAllDormant());
    ASSERT_OK(WriteKeys(value));
    ASSERT_OK(CheckKeys(value));
  }
  ASSERT_OK(WaitAllDormant());
  ASSERT_OK(CheckKeys(3));
}

TEST_F(DormantRaftTest, FollowerSafeTime) {
  ASSERT_OK(WaitAllDormant());
  auto followers = ListTableTabletPeers(cluster_.get(), table_->id(), ListPeersFilter::kNonLeaders);
  ASSERT_EQ(followers.size(), NumPairs());
  std::vector<HybridTime> before;
  for (const auto& peer : followers) {
    before.push_back(ASSERT_RESULT(FollowerSafeTime(peer)));
  }

  constexpr auto kWait = 3s;
  std::this_thread::sleep_for(kWait);

  ASSERT_EQ(CountDormant().follower, NumPairs());
  for (size_t i = 0; i != followers.size(); ++i) {
    auto after = ASSERT_RESULT(FollowerSafeTime(followers[i]));
    ASSERT_GE(after.PhysicalDiff(before[i]), MonoDelta(kWait / 2))
        << followers[i]->LogPrefix() << "before: " << before[i] << ", after: " << after;
  }
}

// Follower-consistency reads, history cutoff and transaction cleanup on a leader use its
// propagated safe time, which no UpdateConsensus response advances while its peers are dormant.
TEST_F(DormantRaftTest, LeaderSafeTimeForFollower) {
  ASSERT_OK(WaitAllDormant());
  auto leaders = ListTableTabletPeers(cluster_.get(), table_->id(), ListPeersFilter::kLeaders);
  ASSERT_FALSE(leaders.empty());
  std::vector<HybridTime> before;
  for (const auto& peer : leaders) {
    before.push_back(ASSERT_RESULT(FollowerSafeTime(peer)));
  }

  constexpr auto kWait = 3s;
  std::this_thread::sleep_for(kWait);

  ASSERT_EQ(CountDormant().leader, NumPairs());
  for (size_t i = 0; i != leaders.size(); ++i) {
    auto after = ASSERT_RESULT(FollowerSafeTime(leaders[i]));
    ASSERT_GE(after.PhysicalDiff(before[i]), MonoDelta(kWait / 2))
        << leaders[i]->LogPrefix() << "before: " << before[i] << ", after: " << after;
    // A read that needs the current time does not wait for a response that never comes.
    auto tablet = ASSERT_RESULT(leaders[i]->shared_tablet());
    ASSERT_OK(tablet->mvcc_manager()->SafeTimeForFollower(
        tablet->clock()->Now(), CoarseMonoClock::Now() + 5s));
  }
}

TEST_F(DormantRaftTest, TransferLeadership) {
  ASSERT_OK(WaitAllDormant());
  auto leaders = ASSERT_RESULT(GetLeaders());
  for (const auto& [tablet_id, leader] : leaders) {
    auto peers = ASSERT_RESULT(ListTabletPeers(cluster_.get(), tablet_id));
    auto it = std::find_if(peers.begin(), peers.end(), [&leader](const auto& peer) {
      return peer->permanent_uuid() != leader.uuid;
    });
    ASSERT_NE(it, peers.end());
    ASSERT_OK(yb::TransferLeadership(cluster_.get(), tablet_id, (**it).permanent_uuid()));
  }
  auto new_leaders = ASSERT_RESULT(WaitForLeaders());
  for (const auto& [tablet_id, leader] : new_leaders) {
    ASSERT_NE(leader.uuid, leaders[tablet_id].uuid) << tablet_id;
  }
  ASSERT_OK(WriteKeys(1));
  ASSERT_OK(CheckKeys(1));
  ASSERT_OK(WaitAllDormant());
}

TEST_F(DormantRaftTest, LeaderShutdown) {
  ASSERT_OK(TransferAllLeadersTo(1));
  ASSERT_OK(WaitAllDormant());
  auto uuid = ServerUuid(1);

  cluster_->mini_tablet_server(1)->Shutdown();
  ASSERT_RESULT(WaitForLeaders(uuid));
  ASSERT_OK(WriteKeys(1));
  ASSERT_OK(CheckKeys(1));

  ASSERT_OK(cluster_->mini_tablet_server(1)->Start());
  ASSERT_OK(WaitAllDormant(60s));
  ASSERT_OK(CheckKeys(1));
}

// Server 0 also hosts the master, so partition server 1.
TEST_F(DormantRaftTest, LeaderPartition) {
  ASSERT_OK(TransferAllLeadersTo(1));
  ASSERT_OK(WaitAllDormant());
  auto uuid = ServerUuid(1);

  ASSERT_OK(BreakConnectivityWithAll(cluster_.get(), 1));
  // The old leaders cannot learn about the new ones yet, so look at the others only.
  ASSERT_OK(WaitFor([this]() -> Result<bool> {
    size_t new_leaders = 0;
    for (size_t idx : {0, 2}) {
      new_leaders += static_cast<size_t>(Server(idx)->tablet_manager()->GetLeaderCount());
    }
    return new_leaders == kNumTablets;
  }, 60s * kTimeMultiplier, "New leaders elected"));
  ASSERT_OK(WriteKeys(1));
  ASSERT_OK(CheckKeys(1));

  ASSERT_OK(SetupConnectivityWithAll(cluster_.get(), 1));
  ASSERT_RESULT(WaitForLeaders(uuid));
  ASSERT_OK(WaitAllDormant(60s));
  ASSERT_OK(CheckKeys(1));
}

// The leaders see the follower's new instance and wake their tablets toward it; no tablet changes
// leader.
TEST_F(DormantRaftTest, FollowerRestart) {
  ASSERT_OK(TransferAllLeadersTo(0));
  ASSERT_OK(WaitAllDormant());
  auto leaders = ASSERT_RESULT(GetLeaders());

  ASSERT_OK(cluster_->mini_tablet_server(1)->Restart());
  ASSERT_OK(WaitAllDormant(60s));
  ASSERT_EQ(ASSERT_RESULT(GetLeaders()), leaders);
  ASSERT_OK(CheckLeases());
  ASSERT_OK(CheckKeys(0));
}

TEST_F(DormantRaftTest, FollowerPartition) {
  ASSERT_OK(TransferAllLeadersTo(0));
  ASSERT_OK(WaitAllDormant());
  auto leaders = ASSERT_RESULT(GetLeaders());
  auto uuid = ServerUuid(2);
  ASSERT_EQ(Manager(0).leader().NumTablets(uuid), kNumTablets);

  ASSERT_OK(BreakConnectivityWithAll(cluster_.get(), 2));
  // The leader wakes its tablets toward the unreachable follower, and stops heartbeating it.
  ASSERT_OK(LoggedWaitFor([this, &uuid] {
    return Manager(0).leader().NumTablets(uuid) == 0 &&
           Manager(0).leader().TEST_NumChanges(uuid) == 0;
  }, 30s * kTimeMultiplier, "Tablets toward partitioned follower woken"));
  ASSERT_OK(WriteKeys(1));
  ASSERT_OK(CheckKeys(1));
  // The other follower does not wait for the partitioned one.
  ASSERT_OK(WaitDormantToward(1));

  ASSERT_OK(SetupConnectivityWithAll(cluster_.get(), 2));
  ASSERT_OK(WaitAllDormant(60s));
  ASSERT_EQ(ASSERT_RESULT(GetLeaders()), leaders);
  ASSERT_OK(CheckKeys(1));
}

// Changes and wake reports are resent until acked, so lost responses neither move leaders nor lose
// state.
TEST_F(DormantRaftTest, LostResponses) {
  ASSERT_OK(WaitAllDormant());
  auto leaders = ASSERT_RESULT(GetLeaders());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_dormant_raft_drop_response_probability) = 0.5;
  for (int32_t value = 1; value <= 5; ++value) {
    ASSERT_OK(WaitAllDormant());
    ASSERT_OK(WriteKeys(value));
    ASSERT_OK(CheckKeys(value));
  }
  std::this_thread::sleep_for(2s);
  ASSERT_EQ(ASSERT_RESULT(GetLeaders()), leaders);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_dormant_raft_drop_response_probability) = 0;
  ASSERT_OK(WaitAllDormant());
  ASSERT_EQ(ASSERT_RESULT(GetLeaders()), leaders);
  ASSERT_OK(CheckKeys(5));
}

// Setting flag to disabling_value wakes every dormant tablet, and restoring it lets them re-enter.
void DormantRaftTest::TestDisableAtRuntime(bool* flag, bool disabling_value) {
  ASSERT_OK(WaitAllDormant());
  auto leaders = ASSERT_RESULT(GetLeaders());

  ANNOTATE_UNPROTECTED_WRITE(*flag) = disabling_value;
  ASSERT_OK(WaitDormant(0));
  std::this_thread::sleep_for(FLAGS_raft_dormant_idle_ms * 2ms);
  ASSERT_EQ(CountDormant().leader, 0);
  ASSERT_EQ(ASSERT_RESULT(GetLeaders()), leaders);
  ASSERT_OK(WriteKeys(1));
  ASSERT_OK(CheckKeys(1));

  ANNOTATE_UNPROTECTED_WRITE(*flag) = !disabling_value;
  ASSERT_OK(WaitAllDormant());
  ASSERT_EQ(ASSERT_RESULT(GetLeaders()), leaders);
}

TEST_F(DormantRaftTest, DisableAtRuntime) {
  ASSERT_NO_FATALS(TestDisableAtRuntime(&FLAGS_raft_enable_dormant_tablets, false));
}

TEST_F(DormantRaftTest, HistoryCutoffPropagationAtRuntime) {
  ASSERT_NO_FATALS(TestDisableAtRuntime(&FLAGS_enable_history_cutoff_propagation, true));
}

// Tablets keep entering and leaving dormancy under writes while followers hand out safe times. In
// debug builds MvccManager fails if a follower receives an op at or below a safe time it returned.
TEST_F(DormantRaftTest, WritesRacingWithEntering) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_raft_dormant_idle_ms) = 100;
  ASSERT_OK(WaitAllDormant());
  auto leaders = ASSERT_RESULT(GetLeaders());
  auto followers = ListTableTabletPeers(cluster_.get(), table_->id(), ListPeersFilter::kNonLeaders);
  ASSERT_EQ(followers.size(), NumPairs());

  constexpr int kNumWriters = 2;
  std::array<std::map<int32_t, int32_t>, kNumWriters> written;
  TestThreadHolder thread_holder;
  for (int writer = 0; writer != kNumWriters; ++writer) {
    thread_holder.AddThreadFunctor([this, writer, &written, &stop = thread_holder.stop_flag()] {
      auto session = NewSession();
      int32_t value = 0;
      while (!stop.load(std::memory_order_acquire)) {
        // Writers own disjoint keys, so the last value each wrote is the expected one.
        auto key = RandomUniformInt(0, kNumKeys / kNumWriters - 1) * kNumWriters + writer;
        ++value;
        ASSERT_OK(WriteRow(session, key, value));
        written[writer][key] = value;
        std::this_thread::sleep_for(RandomUniformInt(0, 800) * 1ms);
      }
    });
  }
  thread_holder.AddThreadFunctor([&followers, &stop = thread_holder.stop_flag()] {
    std::vector<HybridTime> last(followers.size(), HybridTime::kMin);
    while (!stop.load(std::memory_order_acquire)) {
      for (size_t i = 0; i != followers.size(); ++i) {
        auto safe_time = ASSERT_RESULT(FollowerSafeTime(followers[i]));
        ASSERT_GE(safe_time, last[i]);
        last[i] = safe_time;
      }
      std::this_thread::sleep_for(1ms);
    }
  });
  thread_holder.WaitAndStop(20s * kTimeMultiplier);

  ASSERT_EQ(ASSERT_RESULT(GetLeaders()), leaders);
  auto rows = ASSERT_RESULT(SelectAllRows(NewSession()));
  for (const auto& writer_keys : written) {
    for (const auto& [key, value] : writer_keys) {
      ASSERT_EQ(rows[key], value) << "Key: " << key;
    }
  }
  ASSERT_OK(WaitAllDormant());
}

TEST_F(DormantRaftTest, RemoveFollower) {
  ASSERT_OK(TransferAllLeadersTo(0));
  ASSERT_OK(WaitAllDormant());
  auto uuid = ServerUuid(2);
  auto leader = ListTableActiveTabletLeadersPeers(cluster_.get(), table_->id()).front();
  auto consensus = ASSERT_RESULT(leader->GetConsensus());

  consensus::ChangeConfigRequestPB req;
  req.set_tablet_id(leader->tablet_id());
  req.set_type(consensus::REMOVE_SERVER);
  req.mutable_server()->set_permanent_uuid(uuid);
  std::optional<tserver::TabletServerErrorPB::Code> error;
  auto promise = std::make_shared<std::promise<Status>>();
  auto future = promise->get_future();
  ASSERT_OK(consensus->ChangeConfig(
      req, [promise](const Status& status) { promise->set_value(status); }, &error));
  ASSERT_EQ(future.wait_for(30s * kTimeMultiplier), std::future_status::ready);
  ASSERT_OK(future.get());

  ASSERT_OK(WaitDormant(NumPairs() - 1));
  ASSERT_EQ(Manager(0).leader().NumTablets(uuid), kNumTablets - 1);
  ASSERT_OK(WriteKeys(1));
  ASSERT_OK(CheckKeys(1));
  ASSERT_OK(WaitDormant(NumPairs() - 1));
}

class DormantRaftQuiescentTest : public DormantRaftTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_quiescent_tablets) = false;
    // Tablets schedule their idle checks with the value they start with.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_quiescent_tablet_idle_sec) = 1;
    DormantRaftTest::SetUp();
  }
};

// Tablets that became dormant with quiescent tablets off go quiescent once they are turned on.
TEST_F(DormantRaftQuiescentTest, QuiescentAtRuntime) {
  // Ops that no request covers with an all-replicated op id.
  ASSERT_OK(WriteKeys(1));
  ASSERT_OK(WaitAllDormant());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_quiescent_tablets) = true;
  ASSERT_OK(WaitAllQuiescent());
  ASSERT_OK(CheckKeys(1));
}

// A follower that became dormant while another one was partitioned, so with an all-replicated op id
// below its last op, goes quiescent once the partitioned follower catches up.
TEST_F(DormantRaftQuiescentTest, QuiescentAfterFollowerPartition) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_quiescent_tablets) = true;
  ASSERT_OK(TransferAllLeadersTo(0));
  ASSERT_OK(WaitAllDormant());

  ASSERT_OK(BreakConnectivityWithAll(cluster_.get(), 2));
  ASSERT_OK(WriteKeys(1));
  ASSERT_OK(WaitDormantToward(1));

  ASSERT_OK(SetupConnectivityWithAll(cluster_.get(), 2));
  ASSERT_OK(WaitAllQuiescent());
  ASSERT_OK(CheckKeys(1));
}

class DormantRaftWalSyncTest : public DormantRaftTest {
 protected:
  void SetUp() override {
    // Long enough that no append or UpdateConsensus before dormancy starts an fsync: they do once
    // the oldest unsynced entry is older than log_background_sync_interval_fraction of it. Logs
    // read it when created.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_interval_durable_wal_write_ms) = 10000;
    DormantRaftTest::SetUp();
  }
};

// Dormant followers still fsync their last write within interval_durable_wal_write_ms.
TEST_F(DormantRaftWalSyncTest, FollowerWalSync) {
  ASSERT_OK(WaitAllDormant());
  ASSERT_OK(WriteKeys(1));
  ASSERT_OK(WaitAllDormant());
  auto followers = ListTableTabletPeers(cluster_.get(), table_->id(), ListPeersFilter::kNonLeaders);
  ASSERT_EQ(followers.size(), NumPairs());
  // The gauge reads 0 until the oldest unsynced entry is older than the interval.
  std::this_thread::sleep_for(FLAGS_interval_durable_wal_write_ms * 1ms);
  ASSERT_OK(LoggedWaitFor([&followers]() -> Result<bool> {
    for (const auto& peer : followers) {
      if (VERIFY_RESULT(WalSyncOverdueMs(peer)) != 0) {
        return false;
      }
    }
    return true;
  }, FLAGS_interval_durable_wal_write_ms * 1ms / 2 * kTimeMultiplier, "Follower WALs synced"));
  // Still dormant: the sync came from node heartbeats.
  ASSERT_EQ(CountDormant().follower, NumPairs());
}

class DormantRaftRf5Test : public DormantRaftTest {
 protected:
  int32_t ReplicationFactor() override {
    return 5;
  }
};

// The old leaders and one follower are cut off from the other three, which elect new leaders and
// write. The follower stays dormant toward the old leaders, whose node heartbeats must not raise
// its safe time past the new leaders' writes once they lose their majority leases.
TEST_F(DormantRaftRf5Test, MinorityPartition) {
  constexpr size_t kOldLeader = 1;
  constexpr size_t kFollower = 2;
  constexpr std::array<size_t, 3> kMajority = {0, 3, 4};
  ASSERT_OK(TransferAllLeadersTo(kOldLeader));
  ASSERT_OK(WaitAllDormant());

  for (auto idx : kMajority) {
    ASSERT_OK(BreakConnectivity(cluster_.get(), idx, kOldLeader));
    ASSERT_OK(BreakConnectivity(cluster_.get(), idx, kFollower));
  }
  ASSERT_OK(WaitFor([this, &kMajority]() -> Result<bool> {
    size_t new_leaders = 0;
    for (auto idx : kMajority) {
      new_leaders += static_cast<size_t>(Server(idx)->tablet_manager()->GetLeaderCount());
    }
    return new_leaders == kNumTablets;
  }, 60s * kTimeMultiplier, "New leaders elected"));
  ASSERT_OK(WriteKeys(1));

  std::map<TabletId, HybridTime> written;
  for (const auto& peer : ListTableTabletPeers(cluster_.get(), table_->id())) {
    auto uuid = peer->permanent_uuid();
    if (uuid != ServerUuid(kOldLeader) && uuid != ServerUuid(kFollower) &&
        peer->LeaderTerm() != OpId::kUnknownTerm) {
      auto tablet = ASSERT_RESULT(peer->shared_tablet());
      written[peer->tablet_id()] = tablet->mvcc_manager()->LastReplicatedHybridTime();
    }
  }
  ASSERT_EQ(written.size(), kNumTablets);

  // Gives the old leaders time for several node heartbeats.
  std::this_thread::sleep_for(FLAGS_leader_lease_duration_ms * 1ms);
  for (const auto& peer : ListTableTabletPeers(cluster_.get(), table_->id())) {
    if (peer->permanent_uuid() == ServerUuid(kFollower)) {
      ASSERT_LT(ASSERT_RESULT(FollowerSafeTime(peer)), written[peer->tablet_id()])
          << "Tablet: " << peer->tablet_id();
    }
  }

  for (auto idx : kMajority) {
    ASSERT_OK(SetupConnectivity(cluster_.get(), idx, kOldLeader, Connectivity::kOn));
    ASSERT_OK(SetupConnectivity(cluster_.get(), idx, kFollower, Connectivity::kOn));
  }
  ASSERT_RESULT(WaitForLeaders(ServerUuid(kOldLeader)));
  ASSERT_OK(WaitAllDormant(60s));
  ASSERT_OK(CheckKeys(1));
}

class DormantRaftHistoryCutoffTest : public DormantRaftTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_history_cutoff_propagation) = true;
    DormantRaftTest::SetUp();
  }
};

// The two features are not supported together yet.
TEST_F(DormantRaftHistoryCutoffTest, NoDormancy) {
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    ASSERT_FALSE(Manager(i).Enabled());
  }
  std::this_thread::sleep_for(FLAGS_raft_dormant_idle_ms * 1ms + 2s);
  ASSERT_EQ(CountDormant().leader, 0);
  ASSERT_OK(CheckKeys(0));
}

} // namespace yb
