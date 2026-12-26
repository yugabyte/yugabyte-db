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
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "yb/util/logging.h"
#include <gtest/gtest.h>

#include "yb/common/common.pb.h"
#include "yb/common/entity_ids_types.h"

#include "yb/consensus/consensus.pb.h"
#include "yb/consensus/consensus.proxy.h"

#include "yb/gutil/algorithm.h"

#include "yb/integration-tests/external_mini_cluster.h"

#include "yb/master/master_admin.proxy.h"
#include "yb/master/master_ddl.proxy.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/format.h"
#include "yb/util/metrics.h"
#include "yb/util/result.h"
#include "yb/util/status.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"
#include "yb/util/tsan_util.h"

using std::string;
using std::vector;
using std::min;
using yb::tserver::TabletServerErrorPB;

using namespace std::chrono_literals;

METRIC_DECLARE_entity(tablet);
METRIC_DECLARE_gauge_uint64(log_wal_size);

DECLARE_int32(consensus_rpc_timeout_ms);

namespace yb {
namespace master {

// Test master addition and removal config changes via an external mini cluster
class MasterChangeConfigTest : public YBTest {
 public:
  MasterChangeConfigTest() {}

  ~MasterChangeConfigTest() {}

 protected:
  void SetUp() override {
    YBTest::SetUp();
    ExternalMiniClusterOptions opts;
    opts.master_rpc_ports = { 0, 0, 0 }; // external mini-cluster Start() gets the free ports.
    opts.num_masters = num_masters_ = opts.master_rpc_ports.size();
    opts.num_tablet_servers = 0;
    opts.timeout = MonoDelta::FromSeconds(30);
    // Master failovers should not be happening concurrently with us trying to load an initial sys
    // catalog snapshot. At least this is not supported as of 05/27/2019.
    opts.enable_ysql = false;
    opts.extra_master_flags = ExtraMasterFlags();
    cluster_.reset(new ExternalMiniCluster(opts));
    ASSERT_OK(cluster_->Start());

    ASSERT_OK(cluster_->WaitForLeaderCommitTermAdvance());

    ASSERT_OK(CheckNumMastersWithCluster("Start"));
  }

  void TearDown() override {
    if (cluster_) {
      cluster_->Shutdown();
      cluster_.reset();
    }

    YBTest::TearDown();
  }

  Status CheckNumMastersWithCluster(string msg) {
    if (num_masters_ != cluster_->num_masters()) {
      return STATUS(IllegalState, Format(
          "$0 : expected to have $1 masters but our cluster has $2 masters.",
          msg, num_masters_, cluster_->num_masters()));
    }

    return Status::OK();
  }

  Status RestartCluster() {
    if (!cluster_) {
      return STATUS(IllegalState, "Cluster was not initialized, cannot restart.");
    }

    RETURN_NOT_OK(CheckNumMastersWithCluster("Pre Restart"));

    cluster_->Shutdown();
    RETURN_NOT_OK(cluster_->Restart());

    RETURN_NOT_OK(CheckNumMastersWithCluster("Post Restart"));

    RETURN_NOT_OK(cluster_->WaitForLeaderCommitTermAdvance());

    return Status::OK();
  }

  // Ensure that the leader's in-memory state has the expected number of peers.
  void VerifyLeaderMasterPeerCount();

  // Ensure that each non-leader's in-memory state has the expected number of peers.
  void VerifyNonLeaderMastersPeerCount();

  // Waits till the master leader is ready - as deemed by the catalog manager. If the leader never
  // loads the sys catalog, this api will timeout. If 'master' is not the leader it will surely
  // timeout. Return status of OK() implies leader is ready.
  Status WaitForMasterLeaderToBeReady(ExternalMaster* master, int timeout_sec);

  // API to capture the latest commit index on the master leader.
  void SetCurLogIndex();

  virtual std::vector<std::string> ExtraMasterFlags() { return {}; }

  size_t num_masters_;
  int64_t cur_log_index_;
  std::unique_ptr<ExternalMiniCluster> cluster_;
};

void MasterChangeConfigTest::VerifyLeaderMasterPeerCount() {
  int num_peers = 0;
  ExternalMaster *leader_master = cluster_->GetLeaderMaster();
  LOG(INFO) << "Checking leader at port " << leader_master->bound_rpc_hostport().port();
  Status s = cluster_->GetNumMastersAsSeenBy(leader_master, &num_peers);
  ASSERT_OK_PREPEND(s, "Leader master number of peers lookup returned error");
  EXPECT_EQ(num_peers, num_masters_);
}

void MasterChangeConfigTest::VerifyNonLeaderMastersPeerCount() {
  int num_peers = 0;
  auto leader_index = ASSERT_RESULT(cluster_->GetLeaderMasterIndex());

  for (size_t i = 0; i < num_masters_; i++) {
    if (i == leader_index) {
      continue;
    }

    ExternalMaster *non_leader_master = cluster_->master(i);

    LOG(INFO) << "Checking non_leader " << i << " at port "
              << non_leader_master->bound_rpc_hostport().port();
    num_peers = 0;
    Status s;
    ASSERT_OK_PREPEND(
        WaitFor(
            [&] {
              s = cluster_->GetNumMastersAsSeenBy(non_leader_master, &num_peers);
              return s.ok();
            },
            5s * kTimeMultiplier, "Waiting master is initialized"),
        Format("Non-leader master number of peers lookup returned error: $0", s));
    EXPECT_EQ(num_peers, num_masters_);
  }
}

Status MasterChangeConfigTest::WaitForMasterLeaderToBeReady(
    ExternalMaster* master,
    int timeout_sec) {
  MonoTime now = MonoTime::Now();
  MonoTime deadline = now;
  deadline.AddDelta(MonoDelta::FromSeconds(timeout_sec));
  Status s;

  for (int i = 1; now.ComesBefore(deadline); ++i) {
    s = cluster_->GetIsMasterLeaderServiceReady(master);
    if (!s.ok()) {
      // Spew out error info only if it is something other than not-the-leader.
      if (s.ToString().find("NOT_THE_LEADER") == std::string::npos) {
        LOG(WARNING) << "Hit error '" << s.ToString() << "', in iter " << i;
      }
    } else {
      LOG(INFO) << "Got leader ready in iter " << i;
      return Status::OK();
    }
    SleepFor(MonoDelta::FromMilliseconds(min(i, 10)));
    now = MonoTime::Now();
  }

  return STATUS(TimedOut, Format("Timed out as master leader $0 term not ready.",
                                 master->bound_rpc_hostport().ToString()));
}

void MasterChangeConfigTest::SetCurLogIndex() {
  OpIdPB op_id;
  ASSERT_OK(cluster_->GetLastOpIdForLeader(&op_id));
  cur_log_index_ = op_id.index();
  LOG(INFO) << "cur_log_index_ " << cur_log_index_;
}

class MasterLaggingFollowerTest : public MasterChangeConfigTest {
 protected:
  std::vector<std::string> ExtraMasterFlags() override {
    return {
      "--initial_log_segment_size_bytes=65536",
      "--log_segment_size_bytes=65536",
      "--log_cache_size_limit_mb=1",
      "--log_min_segments_to_retain=1",
      "--log_min_seconds_to_retain=0",
      "--xcluster_checkpoint_max_staleness_secs=0",
      "--maintenance_manager_polling_interval_ms=100",
    };
  }

  void SetUp() override {
    MasterChangeConfigTest::SetUp();
    leader_idx_ = ASSERT_RESULT(cluster_->GetLeaderMasterIndex());
    lagging_idx_ = (leader_idx_ + 1) % num_masters_;
    healthy_idx_ = (leader_idx_ + 2) % num_masters_;
  }

  // Takes the proxy because finding the leader waits out a timeout on a paused master.
  void CreateNamespace(master::MasterDdlProxy* proxy, const std::string& name) {
    master::CreateNamespaceRequestPB req;
    master::CreateNamespaceResponsePB resp;
    req.set_name(name);
    req.set_database_type(YQL_DATABASE_CQL);
    rpc::RpcController rpc;
    rpc.set_timeout(30s);
    ASSERT_OK(proxy->CreateNamespace(req, &resp, &rpc));
    ASSERT_FALSE(resp.has_error()) << resp.error().ShortDebugString();
  }

  // Pauses the lagging master and has the leader garbage collect the WAL segments it needs. The
  // caller resumes it.
  void MakeFollowerLag() {
    ASSERT_OK(cluster_->master(lagging_idx_)->Pause());

    // Enough writes to overflow the leader's log cache (log_cache_size_limit_mb), which otherwise
    // still serves the lagging master everything the log has dropped.
    auto proxy = cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>();
    for (int i = 0; i < 6000; ++i) {
      ASSERT_NO_FATALS(CreateNamespace(&proxy, Format("ks$0", i)));
    }

    // Log GC keeps every segment the sys catalog has not flushed, so flush, then hold the follower
    // down until the leader has dropped the segments it needs.
    auto* leader = cluster_->master(leader_idx_);
    auto leader_wal_size = [&]() -> Result<int64_t> {
      return leader->GetMetric<int64>(
          &METRIC_ENTITY_tablet, master::kSysCatalogTabletId, &METRIC_log_wal_size, "value");
    };
    const auto wal_size_before_gc = ASSERT_RESULT(leader_wal_size());
    {
      master::FlushSysCatalogRequestPB req;
      master::FlushSysCatalogResponsePB resp;
      rpc::RpcController rpc;
      rpc.set_timeout(30s);
      ASSERT_OK(cluster_->GetProxy<master::MasterAdminProxy>(leader).FlushSysCatalog(
          req, &resp, &rpc));
      ASSERT_FALSE(resp.has_error()) << resp.error().ShortDebugString();
    }
    ASSERT_OK(WaitFor([&]() -> Result<bool> {
      return VERIFY_RESULT(leader_wal_size()) < wal_size_before_gc / 2;
    }, 60s * kTimeMultiplier, "leader garbage collects its WAL"));
  }

  Result<int64_t> LeaderConfigOpIdIndex() {
    auto* leader = cluster_->master(leader_idx_);
    consensus::GetConsensusStateRequestPB req;
    consensus::GetConsensusStateResponsePB resp;
    req.set_dest_uuid(leader->uuid());
    req.set_tablet_id(master::kSysCatalogTabletId);
    req.set_type(consensus::CONSENSUS_CONFIG_COMMITTED);
    rpc::RpcController rpc;
    rpc.set_timeout(30s);
    RETURN_NOT_OK(cluster_->GetProxy<consensus::ConsensusServiceProxy>(leader).GetConsensusState(
        req, &resp, &rpc));
    SCHECK(!resp.has_error(), IllegalState, resp.error().ShortDebugString());
    return resp.cstate().config().committed_op_index();
  }

  // The lagging master is a working follower again: it commits a new write, and the Raft config
  // never changed.
  void VerifyFollowerRecovered(int64_t config_opid_index_before) {
    auto proxy = cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>();
    ASSERT_NO_FATALS(CreateNamespace(&proxy, "after_recovery"));
    ASSERT_NO_FATALS(SetCurLogIndex());
    ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_));
    ASSERT_EQ(leader_idx_, ASSERT_RESULT(cluster_->GetLeaderMasterIndex()));
    ASSERT_EQ(config_opid_index_before, ASSERT_RESULT(LeaderConfigOpIdIndex()));
    VerifyLeaderMasterPeerCount();
  }

  size_t leader_idx_ = 0;
  size_t lagging_idx_ = 0;
  size_t healthy_idx_ = 0;
};

class MasterLaggingFollowerRecoveryTest : public MasterLaggingFollowerTest {
 protected:
  std::vector<std::string> ExtraMasterFlags() override {
    auto flags = MasterLaggingFollowerTest::ExtraMasterFlags();
    flags.push_back("--master_restart_lagging_follower_for_remote_bootstrap=true");
    return flags;
  }
};

// By default a master follower that is down while the leader garbage collects the WAL segments it
// needs stays as it is.
TEST_F(MasterLaggingFollowerTest, TestFollowerBehindLogGCStaysByDefault) {
  ASSERT_NO_FATALS(MakeFollowerLag());

  auto* lagging = cluster_->master(lagging_idx_);
  LogWaiter garbage_collected(
      cluster_->master(leader_idx_), "The logs necessary to catch up peer " + lagging->uuid());
  ASSERT_OK(lagging->Resume());
  ASSERT_OK(garbage_collected.WaitFor(60s * kTimeMultiplier));

  SleepFor(10s * kTimeMultiplier);
  ASSERT_TRUE(lagging->IsProcessAlive());
  VerifyLeaderMasterPeerCount();
}

// With recovery enabled such a follower tombstones its sys catalog and crashes. Once restarted it
// comes up in shell mode and the leader remote bootstraps it, without it leaving the Raft config.
TEST_F(MasterLaggingFollowerRecoveryTest, TestFollowerBehindLogGCIsRemoteBootstrapped) {
  const auto config_opid_index = ASSERT_RESULT(LeaderConfigOpIdIndex());
  ASSERT_NO_FATALS(MakeFollowerLag());

  auto* lagging = cluster_->master(lagging_idx_);
  ASSERT_OK(lagging->Resume());
  ASSERT_OK(WaitFor([&] {
    return !lagging->IsProcessAlive();
  }, 120s * kTimeMultiplier, "lagging master tombstones its sys catalog and crashes"));

  lagging->Shutdown();
  LogWaiter bootstrapped(lagging, "Master completed remote bootstrap and is out of shell mode");
  ASSERT_OK(lagging->Restart());
  ASSERT_OK(bootstrapped.WaitFor(120s * kTimeMultiplier));

  ASSERT_NO_FATALS(VerifyFollowerRecovered(config_opid_index));
}

// A master restarted on a tombstoned sys catalog has no data to start from, so it waits to be
// remote bootstrapped even when recovery has since been turned off.
TEST_F(MasterLaggingFollowerRecoveryTest, TestTombstonedFollowerRestartedWithRecoveryOff) {
  const auto config_opid_index = ASSERT_RESULT(LeaderConfigOpIdIndex());
  ASSERT_NO_FATALS(MakeFollowerLag());

  auto* lagging = cluster_->master(lagging_idx_);
  ASSERT_OK(lagging->Resume());
  ASSERT_OK(WaitFor([&] {
    return !lagging->IsProcessAlive();
  }, 120s * kTimeMultiplier, "lagging master tombstones its sys catalog and crashes"));

  lagging->Shutdown();
  lagging->mutable_flags()->push_back(
      "--master_restart_lagging_follower_for_remote_bootstrap=false");
  LogWaiter bootstrapped(lagging, "Master completed remote bootstrap and is out of shell mode");
  ASSERT_OK(lagging->Restart());
  ASSERT_OK(bootstrapped.WaitFor(120s * kTimeMultiplier));

  ASSERT_NO_FATALS(VerifyFollowerRecovered(config_opid_index));
  ASSERT_TRUE(lagging->IsProcessAlive());
}

// The leader keeps asking a tombstoned follower to remote bootstrap for as long as the copy runs,
// and keeps taking writes. The follower must turn the repeats away, finish the one copy, and catch
// up on those writes by replication.
TEST_F(MasterLaggingFollowerRecoveryTest, TestSlowRemoteBootstrapOfLaggingFollower) {
  const auto config_opid_index = ASSERT_RESULT(LeaderConfigOpIdIndex());
  ASSERT_NO_FATALS(MakeFollowerLag());

  auto* lagging = cluster_->master(lagging_idx_);
  ASSERT_OK(lagging->Resume());
  ASSERT_OK(WaitFor([&] {
    return !lagging->IsProcessAlive();
  }, 120s * kTimeMultiplier, "lagging master tombstones its sys catalog and crashes"));

  lagging->Shutdown();
  lagging->mutable_flags()->push_back("--TEST_inject_latency_during_remote_bootstrap_secs=10");
  {
    LogWaiter copying(lagging, "seconds of latency for test");
    ASSERT_OK(lagging->Restart());
    ASSERT_OK(copying.WaitFor(120s * kTimeMultiplier));
  }
  // A daemon has one log listener at a time, so this one starts once the copy is under way.
  LogWaiter bootstrapped(lagging, "Master completed remote bootstrap and is out of shell mode");

  auto proxy = cluster_->GetProxy<master::MasterDdlProxy>(cluster_->master(leader_idx_));
  for (int i = 0; i < 200; ++i) {
    ASSERT_NO_FATALS(CreateNamespace(&proxy, Format("during_copy$0", i)));
  }

  ASSERT_OK(bootstrapped.WaitFor(120s * kTimeMultiplier));
  ASSERT_NO_FATALS(VerifyFollowerRecovered(config_opid_index));
  ASSERT_TRUE(lagging->IsProcessAlive());
}

// A follower killed in the middle of the copy restarts on a partly copied sys catalog. It must come
// up in shell mode again and be remote bootstrapped from scratch.
TEST_F(MasterLaggingFollowerRecoveryTest, TestCrashDuringRemoteBootstrapOfLaggingFollower) {
  const auto config_opid_index = ASSERT_RESULT(LeaderConfigOpIdIndex());
  ASSERT_NO_FATALS(MakeFollowerLag());

  auto* lagging = cluster_->master(lagging_idx_);
  ASSERT_OK(lagging->Resume());
  ASSERT_OK(WaitFor([&] {
    return !lagging->IsProcessAlive();
  }, 120s * kTimeMultiplier, "lagging master tombstones its sys catalog and crashes"));

  lagging->Shutdown();
  lagging->mutable_flags()->push_back("--TEST_inject_latency_during_remote_bootstrap_secs=30");
  {
    LogWaiter copying(lagging, "seconds of latency for test");
    ASSERT_OK(lagging->Restart());
    ASSERT_OK(copying.WaitFor(120s * kTimeMultiplier));
  }

  lagging->Shutdown();
  lagging->mutable_flags()->pop_back();
  {
    LogWaiter partly_copied(lagging, "SysCatalogTable on disk is TABLET_DATA_COPYING");
    ASSERT_OK(lagging->Restart());
    ASSERT_OK(partly_copied.WaitFor(120s * kTimeMultiplier));
  }

  ASSERT_NO_FATALS(VerifyFollowerRecovered(config_opid_index));
  ASSERT_TRUE(lagging->IsProcessAlive());
}

// The leader changes while the follower sits tombstoned in shell mode. The new leader, in a later
// term, finds the same "tablet not found" and remote bootstraps it.
TEST_F(MasterLaggingFollowerRecoveryTest, TestLeaderChangeBeforeRemoteBootstrapOfLaggingFollower) {
  const auto config_opid_index = ASSERT_RESULT(LeaderConfigOpIdIndex());
  ASSERT_NO_FATALS(MakeFollowerLag());

  // Keep either leader from restoring the follower until the leader has changed.
  for (auto idx : {leader_idx_, healthy_idx_}) {
    ASSERT_OK(cluster_->SetFlag(cluster_->master(idx), "TEST_enable_remote_bootstrap", "false"));
  }

  auto* lagging = cluster_->master(lagging_idx_);
  ASSERT_OK(lagging->Resume());
  ASSERT_OK(WaitFor([&] {
    return !lagging->IsProcessAlive();
  }, 120s * kTimeMultiplier, "lagging master tombstones its sys catalog and crashes"));

  lagging->Shutdown();
  {
    LogWaiter shell_mode(lagging, "Starting master in shell mode on a tombstoned sys catalog");
    ASSERT_OK(lagging->Restart());
    ASSERT_OK(shell_mode.WaitFor(120s * kTimeMultiplier));
  }

  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader(
      cluster_->master(healthy_idx_)->uuid()));
  ASSERT_EQ(healthy_idx_, ASSERT_RESULT(cluster_->GetLeaderMasterIndex()));
  std::swap(leader_idx_, healthy_idx_);

  for (auto idx : {leader_idx_, healthy_idx_}) {
    ASSERT_OK(cluster_->SetFlag(cluster_->master(idx), "TEST_enable_remote_bootstrap", "true"));
  }

  ASSERT_NO_FATALS(VerifyFollowerRecovered(config_opid_index));
  ASSERT_TRUE(lagging->IsProcessAlive());
}

TEST_F(MasterChangeConfigTest, TestAddMaster) {
  // NOTE: Not using smart pointer as ExternalMaster is derived from a RefCounted base class.
  auto new_master = ASSERT_RESULT(cluster_->StartShellMaster());

  SetCurLogIndex();

  Status s = cluster_->ChangeConfig(new_master, consensus::ADD_SERVER);
  ASSERT_OK_PREPEND(s, "Change Config returned error : ");

  // Adding a server will generate two ChangeConfig calls. One to add a server as a learner, and one
  // to promote this server to a voter once bootstrapping is finished.
  cur_log_index_ += 2;
  ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_));
  ++num_masters_;

  VerifyLeaderMasterPeerCount();
  VerifyNonLeaderMastersPeerCount();
}

TEST_F(MasterChangeConfigTest, TestSlowRemoteBootstrapDoesNotCrashMaster) {
  auto new_master = ASSERT_RESULT(cluster_->StartShellMaster());
  ASSERT_OK(
      cluster_->SetFlag(new_master.get(), "TEST_inject_latency_during_remote_bootstrap_secs", "8"));

  SetCurLogIndex();

  Status s = cluster_->ChangeConfig(new_master, consensus::ADD_SERVER);
  ASSERT_OK_PREPEND(s, "Change Config returned error : ");

  // Adding a server will generate two ChangeConfig calls. One to add a server as a learner, and one
  // to promote this server to a voter once bootstrapping is finished.
  cur_log_index_ += 2;
  ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_));
  ++num_masters_;

  VerifyLeaderMasterPeerCount();
  VerifyNonLeaderMastersPeerCount();
}

TEST_F(MasterChangeConfigTest, TestRemoveMaster) {
  auto non_leader_index = ASSERT_RESULT(cluster_->GetFirstNonLeaderMasterIndex());
  ExternalMaster* remove_master = cluster_->master(non_leader_index);

  LOG(INFO) << "Going to remove master at port " << remove_master->bound_rpc_hostport().port();

  SetCurLogIndex();

  auto s = cluster_->ChangeConfig(remove_master, consensus::REMOVE_SERVER);
  ASSERT_OK_PREPEND(s, "Change Config returned error");

  // REMOVE_SERVER causes the op index to increase by one.
  ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(++cur_log_index_));

  --num_masters_;

  VerifyLeaderMasterPeerCount();
  VerifyNonLeaderMastersPeerCount();
}

TEST_F(MasterChangeConfigTest, TestRemoveDeadMaster) {
  auto non_leader_index = ASSERT_RESULT(cluster_->GetFirstNonLeaderMasterIndex());
  ExternalMaster* remove_master = cluster_->master(non_leader_index);
  remove_master->Shutdown();
  LOG(INFO) << "Stopped and removing master at " << remove_master->bound_rpc_hostport().port();

  SetCurLogIndex();

  auto s = cluster_->ChangeConfig(remove_master, consensus::REMOVE_SERVER,
                                  consensus::PeerMemberType::PRE_VOTER, true /* use_hostport */);
  ASSERT_OK_PREPEND(s, "Change Config returned error");

  // REMOVE_SERVER causes the op index to increase by one.
  ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(++cur_log_index_));

  --num_masters_;

  VerifyLeaderMasterPeerCount();
  VerifyNonLeaderMastersPeerCount();
}

TEST_F(MasterChangeConfigTest, TestRestartAfterConfigChange) {
  auto new_master = ASSERT_RESULT(cluster_->StartShellMaster());

  SetCurLogIndex();

  Status s = cluster_->ChangeConfig(new_master, consensus::ADD_SERVER);
  ASSERT_OK_PREPEND(s, "Change Config returned error");

  ++num_masters_;

  // Adding a server will generate two ChangeConfig calls. One to add a server as a learner, and one
  // to promote this server to a voter once bootstrapping is finished.
  cur_log_index_ += 2;
  ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_));

  VerifyLeaderMasterPeerCount();
  VerifyNonLeaderMastersPeerCount();

  // Give time for cmeta to get flushed on all peers - TODO(Bharat) ENG-104
  SleepFor(MonoDelta::FromSeconds(5));

  s = RestartCluster();
  ASSERT_OK_PREPEND(s, "Restart Cluster failed");

  VerifyLeaderMasterPeerCount();
  VerifyNonLeaderMastersPeerCount();
}

TEST_F(MasterChangeConfigTest, TestNewLeaderWithPendingConfigLoadsSysCatalog) {
  const auto timeout_secs = ANNOTATE_UNPROTECTED_READ(FLAGS_consensus_rpc_timeout_ms) / 1000 + 1;
  auto new_master = ASSERT_RESULT(cluster_->StartShellMaster());

  LOG(INFO) << "New master " << new_master->bound_rpc_hostport().ToString();

  SetCurLogIndex();

  // This will disable new elections on the old masters.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_do_not_start_election_test_only", "true"));
  // Do not let the followers commit change role - to keep their opid same as the new master,
  // and hence will vote for it.
  ASSERT_OK(cluster_->SetFlagOnMasters(
      "inject_delay_commit_pre_voter_to_voter_secs", Format("$0", 2 * timeout_secs)));

  // Wait for 5 seconds on new master to commit voter mode transition. Note that this should be
  // less than the timeout sent to WaitForMasterLeaderToBeReady() below. We want the pending
  // config to be preset when the new master is deemed as leader to start the sys catalog load, but
  // would need to get that pending config committed for load to progress.
  ASSERT_OK(cluster_->SetFlag(
      new_master.get(), "inject_delay_commit_pre_voter_to_voter_secs",
      Format("$0", 3 * timeout_secs)));
  // And don't let it start an election too soon.
  ASSERT_OK(cluster_->SetFlag(new_master.get(), "TEST_do_not_start_election_test_only", "true"));

  LogWaiter log_waiter(new_master.get(), "Updating active role from LEARNER to FOLLOWER");
  Status s = cluster_->ChangeConfig(new_master, consensus::ADD_SERVER);
  ASSERT_OK_PREPEND(s, "Change Config returned error");

  // Wait for addition of the new master as a PRE_VOTER to commit on all peers. The CHANGE_ROLE
  // part is not committed on all the followers, as that might block the new master from becoming
  // the leader as others would have a opid higher than the new master and will not vote for it.
  // The new master will become FOLLOWER and can start an election once it has a pending change
  // that makes it a VOTER.
  cur_log_index_ += 1;
  ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_));
  TabletServerErrorPB::Code dummy_err = TabletServerErrorPB::UNKNOWN_ERROR;
  // Leader step down.
  s = cluster_->StepDownMasterLeader(&dummy_err);

  // Now the new master should start the election process.
  ASSERT_OK(cluster_->SetFlag(new_master.get(), "TEST_do_not_start_election_test_only", "false"));

  // Stepdown is expected to fail while the new master is a live PRE_VOTER (possibly in RBS).
  // If it does, start an election on the new master.
  if (!s.IsIllegalState()) {
    ASSERT_OK_PREPEND(s,  "Leader step down failed.");
  } else {
    // The StartRemoteBootstrap rpc would timeout after 3s since the new peer would not see itself
    // being promoted to VOTER because if above logic to delay it. So the next update consensus
    // request would come only after the previous StartRemoteBootstrap times out, which changes
    // the role to FOLLOWER, and thus the new peer can start an election.
    ASSERT_OK(log_waiter.WaitFor(3 * timeout_secs * 1s * kTimeMultiplier));
    LOG(INFO) << "Triggering election as step down failed.";
    ASSERT_OK_PREPEND(cluster_->StartElection(new_master.get()), "Start Election failed");
  }

  // Ensure that the new leader is the new master we spun up above. A forced election can be lost
  // when the failure detector of the new master starts a competing pre-election, so keep
  // triggering elections until the new master wins one.
  ASSERT_OK(WaitFor([this, &new_master]() -> Result<bool> {
    ExternalMaster* leader = cluster_->GetLeaderMaster();
    LOG(INFO) << "Current leader " << leader->bound_rpc_hostport().ToString();
    if (leader->bound_rpc_addr().port() == new_master->bound_rpc_addr().port()) {
      return true;
    }
    RETURN_NOT_OK(cluster_->StartElection(new_master.get()));
    return false;
  }, 60s * kTimeMultiplier, "New master to become the leader", 1s /* initial_delay */,
     1.0 /* delay_multiplier */));

  // This check ensures that the sys catalog is loaded into new leader even when it has a
  // pending config change.
  ASSERT_OK(WaitForMasterLeaderToBeReady(new_master.get(), 8 /* timeout_sec */));
}

TEST_F(MasterChangeConfigTest, TestChangeAllMasters) {
  ExternalMasterPtr new_masters[3] = {nullptr, nullptr, nullptr};
  ExternalMasterPtr remove_master = nullptr;

  // Create all new masters before to avoid rpc port reuse.
  for (int idx = 0; idx <= 2; idx++) {
    new_masters[idx] = ASSERT_RESULT(cluster_->StartShellMaster());
  }

  SetCurLogIndex();

  for (int idx = 0; idx <= 2; idx++) {
    LOG(INFO) << "LOOP " << idx << " start.";
    LOG(INFO) << "ADD " << new_masters[idx]->bound_rpc_hostport().ToString();
    ASSERT_OK_PREPEND(cluster_->ChangeConfig(new_masters[idx], consensus::ADD_SERVER),
                      "Add Change Config returned error");
    ++num_masters_;
    remove_master = cluster_->master(0);
    LOG(INFO) << "REMOVE " << remove_master->bound_rpc_hostport().ToString();
    ASSERT_OK_PREPEND(cluster_->ChangeConfig(remove_master, consensus::REMOVE_SERVER),
                      "Remove Change Config returned error");
    --num_masters_;
    LOG(INFO) << "LOOP " << idx << " end.";
  }

  // Followers might not be up to speed as we did not wait, so just check leader.
  VerifyLeaderMasterPeerCount();
}

TEST_F(MasterChangeConfigTest, TestAddPreObserverMaster) {
  auto new_master = ASSERT_RESULT(cluster_->StartShellMaster());

  SetCurLogIndex();
  ASSERT_OK_PREPEND(cluster_->ChangeConfig(new_master, consensus::ADD_SERVER,
                                           consensus::PeerMemberType::PRE_OBSERVER),
                    "Add Change Config returned error");
  ++num_masters_;

  // Followers might not be up to speed as we did not wait, so just check leader.
  VerifyLeaderMasterPeerCount();
}

TEST_F(MasterChangeConfigTest, TestWaitForChangeRoleCompletion) {
  auto new_master = ASSERT_RESULT(cluster_->StartShellMaster());
  ExternalMaster* leader = cluster_->GetLeaderMaster();

  // Ensure leader does not change.
  for (int idx = 0; idx <= 2; idx++) {
    ExternalMaster* master = cluster_->master(idx);
    if (master->bound_rpc_hostport().port() != leader->bound_rpc_hostport().port()) {
      ASSERT_OK(cluster_->SetFlag(master, "TEST_do_not_start_election_test_only", "false"));
    }
  }

  ASSERT_OK(cluster_->SetFlag(leader,
            "TEST_inject_delay_leader_change_role_append_secs", "8"));
  SetCurLogIndex();
  ASSERT_OK_PREPEND(cluster_->ChangeConfig(new_master, consensus::ADD_SERVER),
                    "Add Change Config returned error");

  // Wait a bit for PRE_VOTER to be committed. This should be less than the value of 8 seconds
  // set in the injected delay above.
  SleepFor(MonoDelta::FromSeconds(1));

  LOG(INFO) << "Remove Leader " << leader->bound_rpc_hostport().ToString();
  ASSERT_OK_PREPEND(cluster_->ChangeConfig(leader, consensus::REMOVE_SERVER),
                    "Remove Change Config returned error");

  VerifyLeaderMasterPeerCount();
}

TEST_F(MasterChangeConfigTest, TestStepDownSucceedsWithStalePreVoter) {
  auto initial_masters = cluster_->master_daemons();
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_skip_change_role", "true"));
  ASSERT_OK(cluster_->SetFlagOnMasters("evict_failed_followers", "false"));
  // Validator requires follower_unavailable >= heartbeat * missed_periods (6s under TSAN).
  ASSERT_OK(cluster_->SetFlagOnMasters("raft_heartbeat_interval_ms", "500"));
  ASSERT_OK(cluster_->SetFlagOnMasters("follower_unavailable_considered_failed_sec", "5"));

  auto new_master = ASSERT_RESULT(cluster_->StartShellMaster());
  SetCurLogIndex();
  ASSERT_OK_PREPEND(cluster_->ChangeConfig(new_master, consensus::ADD_SERVER),
                    "Change Config(ADD_SERVER) returned error");
  ++num_masters_;
  // ADD_SERVER only: TEST_skip_change_role prevents the PRE_VOTER -> VOTER promotion.
  cur_log_index_ += 1;
  ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_, initial_masters));

  ExternalMaster* old_leader = cluster_->GetLeaderMaster();
  TabletServerErrorPB::Code dummy_err = TabletServerErrorPB::UNKNOWN_ERROR;
  Status s = cluster_->StepDownMasterLeader(&dummy_err);
  ASSERT_TRUE(s.IsIllegalState()) << s;
  ASSERT_EQ(TabletServerErrorPB::LEADER_NOT_READY_TO_STEP_DOWN, dummy_err);

  new_master->Shutdown();
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        TabletServerErrorPB::Code err = TabletServerErrorPB::UNKNOWN_ERROR;
        auto status = cluster_->StepDownMasterLeader(&err);
        if (status.ok()) {
          return true;
        }
        if (status.IsIllegalState() &&
            err == TabletServerErrorPB::LEADER_NOT_READY_TO_STEP_DOWN) {
          return false;
        }
        return status;
      },
      30s * kTimeMultiplier, "stepdown after PRE_VOTER became unreachable"));
  ExternalMaster* new_leader = cluster_->GetLeaderMaster();
  ASSERT_NE(old_leader->bound_rpc_addr().port(), new_leader->bound_rpc_addr().port());

  ASSERT_OK_PREPEND(cluster_->ChangeConfig(new_master, consensus::REMOVE_SERVER),
                    "Change Config(REMOVE_SERVER) of stale PRE_VOTER returned error");
  --num_masters_;
  // The new leader's NO_OP and the REMOVE_SERVER.
  cur_log_index_ += 2;
  ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_, initial_masters));

  VerifyLeaderMasterPeerCount();
  VerifyNonLeaderMastersPeerCount();
}

TEST_F(MasterChangeConfigTest, TestLeaderSteppedDownNotElected) {
  SetCurLogIndex();
  ExternalMaster* old_leader = cluster_->GetLeaderMaster();
  // Give the other peers few iterations to converge.
  ASSERT_OK(cluster_->SetFlag(old_leader, "leader_failure_max_missed_heartbeat_periods", "24"));
  LOG(INFO) << "Current leader bound to " << old_leader->bound_rpc_hostport().ToString();
  TabletServerErrorPB::Code dummy_err = TabletServerErrorPB::UNKNOWN_ERROR;
  ASSERT_OK_PREPEND(cluster_->StepDownMasterLeader(&dummy_err),
                    "Leader step down failed.");
  // Ensure that the new leader is not the old leader.
  ExternalMaster* new_leader = cluster_->GetLeaderMaster();
  LOG(INFO) << "New leader bound to " << new_leader->bound_rpc_hostport().ToString();
  ASSERT_NE(old_leader->bound_rpc_addr().port(), new_leader->bound_rpc_addr().port());
}

TEST_F(MasterChangeConfigTest, TestMulitpleLeaderRestarts) {
  ExternalMaster* first_leader = cluster_->GetLeaderMaster();
  first_leader->Shutdown();
  // Ensure that the new leader is not the old leader.
  ExternalMaster* second_leader = cluster_->GetLeaderMaster();
  ASSERT_NE(second_leader->bound_rpc_addr().port(), first_leader->bound_rpc_addr().port());
  // Revive the first leader.
  ASSERT_OK(first_leader->Restart());
  ExternalMaster* check_leader = cluster_->GetLeaderMaster();
  // Leader should not be first leader.
  ASSERT_NE(check_leader->bound_rpc_addr().port(), first_leader->bound_rpc_addr().port());
  second_leader->Shutdown();
  check_leader = cluster_->GetLeaderMaster();
  // Leader should not be second one, it can be any one of the other masters.
  ASSERT_NE(second_leader->bound_rpc_addr().port(), check_leader->bound_rpc_addr().port());
}

TEST_F(MasterChangeConfigTest, TestPingShellMaster) {
  // Create a shell master as `peers` is empty (for master_addresses).
  auto new_shell_master = ASSERT_RESULT(cluster_->StartMaster(/*peer_addrs=*/""));
  // Add the new shell master to the quorum and ensure it is still running and pingable.
  SetCurLogIndex();
  Status s = cluster_->ChangeConfig(new_shell_master, consensus::ADD_SERVER);
  LOG(INFO) << "Started shell " << new_shell_master->bound_rpc_hostport().ToString();
  ASSERT_OK_PREPEND(s, "Change Config returned error : ");
  ++num_masters_;
  ASSERT_OK(cluster_->PingMaster(new_shell_master.get()));
}

TEST_F(MasterChangeConfigTest, TestConcurrentAddMastersFails) {
  auto initial_masters = cluster_->master_daemons();
  ExternalMasterPtr second_new_master = nullptr;
  SetCurLogIndex();

  auto first_new_master = ASSERT_RESULT(cluster_->StartShellMaster());
  // Delay rbs so that the master leader gets to process ADD_SERVER request for the second new
  // master while the first new master is in PRE_VOTER state.
  ASSERT_OK(cluster_->SetFlag(
      first_new_master.get(), "TEST_inject_latency_during_remote_bootstrap_secs", "15"));
  ASSERT_OK_PREPEND(cluster_->ChangeConfig(first_new_master, consensus::ADD_SERVER),
                    "Change Config(ADD_SERVER) returned error: ");
  // Just ADD_SERVER gets processed, so increment the log index only by 1.
  cur_log_index_ += 1;
  ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_, initial_masters, 5s));
  ++num_masters_;
  // Try adding the second new master. This should block until the above added master gets promoted
  // from PRE_VOTER to VOTER.
  auto status_future = std::async(std::launch::async, [&]() {
    second_new_master = VERIFY_RESULT(cluster_->StartShellMaster());
    return cluster_->ChangeConfig(second_new_master, consensus::ADD_SERVER);
  });
  ASSERT_TRUE(status_future.wait_for(10s) == std::future_status::timeout)
      << "Change Config(ADD_SERVER) should have been blocked for at least 10 secs.";

  // Wait for the first new master to raise a CHANGE_ROLE request.
  cur_log_index_ += 1;
  ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_));
  // Now the ADD_SERVER for the second master should go through.
  ASSERT_OK_PREPEND(status_future.get(), "Change Config(ADD_SERVER) returned error: ");
  // Wait for the log index to be incremented by 2, one for ADD_SERVER and other for CHANGE_ROLE.
  cur_log_index_ += 2;
  ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_));
  ++num_masters_;
  VerifyLeaderMasterPeerCount();
  VerifyNonLeaderMastersPeerCount();
}

TEST_F(MasterChangeConfigTest, TestBlockRemoveServerWhenConfigHasTransitioningServer) {
  auto current_masters = cluster_->master_daemons();
  const size_t num_add_masters = 2;
  for (size_t i = 0 ; i < num_add_masters ; i++) {
    auto new_master = ASSERT_RESULT(cluster_->StartShellMaster());
    // Make this peer stay in the PRE_VOTER phase for a while. Setting the delay to 15 secs as the
    // timeout for WaitForMastersToCommitUpTo is set to 30 secs. So when we finally wait below for
    // this peer to become a VOTER (at max for 30 secs), the call wouldn't fail.
    ASSERT_OK(cluster_->SetFlag(
        new_master.get(), "TEST_inject_latency_during_remote_bootstrap_secs", "15"));

    SetCurLogIndex();

    Status s = cluster_->ChangeConfig(new_master, consensus::ADD_SERVER);
    ASSERT_OK_PREPEND(s, "Change Config(ADD_SERVER) returned error: ");
    // Adding a server will generate two ChangeConfig calls. One to add a server as a learner, and
    // one to promote this server to a voter once bootstrapping is finished. Since we don't want to
    // wait until the new peer becomes a VOTER, just wait for the log index to be incremented by 1.
    cur_log_index_ += 1;
    ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_, current_masters));
    ++num_masters_;

    // REMOVE_SERVER of any peer other than the one in transition is rejected on sys.catalog, so
    // pick a follower (not the transitioning new master) as the removal target.
    if (cluster_->GetLeaderMaster()->uuid() == current_masters.back()->uuid()) {
      std::swap(current_masters.back(), current_masters.front());
    }
    // Even the follower removal shouldn't go through until the above added server is in transition.
    ExternalMaster* follower_to_remove = current_masters.back();
    auto status_future = std::async(std::launch::async, [&, follower_to_remove]() {
      return cluster_->ChangeConfig(follower_to_remove, consensus::REMOVE_SERVER);
    });
    ASSERT_TRUE(status_future.wait_for(10s) == std::future_status::timeout)
        << "Change Config(REMOVE_SERVER) should have been blocked for at least 10 secs.";
    current_masters.pop_back();
    // Wait for the above added server to transition from PRE_VOTER to VOTER.
    cur_log_index_ += 1;
    ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_, current_masters));
    current_masters.push_back(new_master.get());
    // Now the REMOVE_SERVER request should go through.
    ASSERT_OK_PREPEND(status_future.get(), "Change Config(REMOVE_SERVER) returned error: ");
    cur_log_index_ += 1;
    ASSERT_OK(cluster_->WaitForMastersToCommitUpTo(cur_log_index_, current_masters));
    --num_masters_;
  }

  VerifyLeaderMasterPeerCount();
  VerifyNonLeaderMastersPeerCount();
}

} // namespace master
} // namespace yb
