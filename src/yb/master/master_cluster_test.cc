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

#include <set>

#include "yb/client/client.h"
#include "yb/client/schema.h"
#include "yb/client/table.h"
#include "yb/client/table_creator.h"
#include "yb/client/yb_table_name.h"

#include "yb/integration-tests/mini_cluster.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager.h"
#include "yb/master/cluster_balance.h"
#include "yb/master/master.h"
#include "yb/master/master_cluster_client.h"
#include "yb/master/master_error.h"
#include "yb/master/master_heartbeat.pb.h"
#include "yb/master/mini_master.h"
#include "yb/master/ts_descriptor.h"
#include "yb/master/ts_manager.h"

#include "yb/rpc/messenger.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/status_format.h"
#include "yb/util/test_util.h"

DECLARE_bool(enable_automatic_tablet_splitting);
DECLARE_bool(enable_load_balancing);
DECLARE_bool(enable_ysql);
DECLARE_bool(master_list_raft_peers_check_is_leader);
DECLARE_bool(persist_tserver_registry);
DECLARE_bool(send_removed_tservers_on_heartbeat);
DECLARE_int32(cleanup_split_tablets_interval_sec);
DECLARE_int32(replication_factor);
DECLARE_int32(transaction_table_num_tablets);
DECLARE_int32(tserver_unresponsive_timeout_ms);
DECLARE_uint32(xcluster_guarded_lease_duration_ms);

namespace yb::master {

class MasterClusterTest : public YBTest {
 public:
  virtual void SetUp() override;

  virtual void TearDown() override;

  virtual MiniClusterOptions CreateMiniClusterOptions();

  Result<MasterClusterClient> CreateClusterClient();

  Result<tserver::TabletServerServiceProxy> CreateTabletServerServiceProxy(const std::string& uuid);

  Result<tserver::ListTabletsForTabletServerResponsePB> ListTabletsForTabletServer(
      const tserver::TabletServerServiceProxy& proxy);
  Result<tserver::ListTabletsForTabletServerResponsePB> ListTabletsForTabletServer(
      const std::string& uuid);

  Status DrainTabletServer(
      const std::string& uuid, const MasterClusterClient& client, MonoDelta timeout);

  Status ShutdownTabletServer(const std::string& uuid);

  Status WaitForMasterLeaderToMarkTabletServerDead(
      const std::string& uuid, const MasterClusterClient& client, MonoDelta timeout);

  Status WaitForMasterLeaderToMarkTabletServerLeaseless(
      const std::string& uuid, MonoDelta timeout);

 protected:
  std::unique_ptr<MiniCluster> cluster_;
  std::unique_ptr<rpc::Messenger> messenger_;
  std::unique_ptr<rpc::ProxyCache> proxy_cache_;
};

class RemoveTabletServerTest : public MasterClusterTest {
 public:
  virtual void SetUp() override;

  virtual MiniClusterOptions CreateMiniClusterOptions() override;

};

class RemovedTServerHintsTest : public MasterClusterTest,
                              public testing::WithParamInterface<bool> {
 public:
  void SetUp() override {
    // Fake tservers cannot host the automatically created transaction table.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = GetParam();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_send_removed_tservers_on_heartbeat) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
    MasterClusterTest::SetUp();

    // Finish internal client leader resolution before this short test shuts down the master.
    auto* master = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->master();
    const auto deadline = CoarseMonoClock::Now() + 10s * kTimeMultiplier;
    ASSERT_OK(Wait(master->client_future(), deadline));
    ASSERT_OK(Wait(master->cdc_state_client_future(), deadline));
  }

  MiniClusterOptions CreateMiniClusterOptions() override {
    auto opts = MasterClusterTest::CreateMiniClusterOptions();
    opts.num_tablet_servers = 0;
    return opts;
  }

  Result<TSDescriptorPtr> Register(const std::string& uuid, uint16_t port) {
    TSHeartbeatRequestPB req;
    auto& instance = *req.mutable_common()->mutable_ts_instance();
    instance.set_permanent_uuid(uuid);
    instance.set_instance_seqno(1);
    auto& address = *req.mutable_registration()->mutable_common()->add_private_rpc_addresses();
    address.set_host("192.0.2.1");
    address.set_port(port);
    auto* master = VERIFY_RESULT(cluster_->GetLeaderMiniMaster());
    return master->ts_manager().RegisterFromHeartbeat(
        req, master->catalog_manager().GetLeaderEpochInternal(), CloudInfoPB(), proxy_cache_.get());
  }

  void MakeRemovable(const TSDescriptorPtr& desc) {
    auto lock = desc->LockForWrite();
    lock.mutable_data()->pb.set_state(SysTabletServerEntryPB::UNRESPONSIVE);
    lock.mutable_data()->pb.set_xcluster_guarded_lease_state(
        SysTabletServerEntryPB::DEFINITELY_NO_LEASE);
    lock.Commit();
  }

  Status Remove(const std::string& uuid, uint16_t port) {
    auto* master = VERIFY_RESULT(cluster_->GetLeaderMiniMaster());
    return master->ts_manager().RemoveTabletServer(
        uuid, {HostPort("192.0.2.1", port)}, {},
        master->catalog_manager().GetLeaderEpochInternal());
  }
};

TEST_P(RemovedTServerHintsTest, SuccessfulRemovalQueuesOnlyLiveRecipients) {
  auto victim = ASSERT_RESULT(Register("victim", 9100));
  auto live = ASSERT_RESULT(Register("live", 9101));
  auto unresponsive = ASSERT_RESULT(Register("unresponsive", 9102));
  auto replaced = ASSERT_RESULT(Register("replaced", 9103));
  MakeRemovable(unresponsive);
  {
    auto lock = replaced->LockForWrite();
    lock.mutable_data()->pb.set_state(SysTabletServerEntryPB::REPLACED);
    lock.Commit();
  }

  ASSERT_NOK(Remove("victim", 9100));
  ASSERT_TRUE(live->TakeRemovedTServers().empty());
  MakeRemovable(victim);
  ASSERT_TRUE(live->TakeRemovedTServers().empty());
  ASSERT_NOK(Remove("victim", 9199));
  ASSERT_TRUE(live->TakeRemovedTServers().empty());
  {
    auto lock = victim->LockForWrite();
    lock.mutable_data()->pb.set_xcluster_guarded_lease_state(
        SysTabletServerEntryPB::MAYBE_HAS_LEASE);
    lock.Commit();
  }
  ASSERT_NOK(Remove("victim", 9100));
  ASSERT_TRUE(live->TakeRemovedTServers().empty());
  MakeRemovable(victim);

  ASSERT_OK(Remove("victim", 9100));
  for (int attempt = 0; attempt != 3; ++attempt) {
    ASSERT_EQ(live->TakeRemovedTServers(), std::set<std::string>{"victim"});
  }
  ASSERT_TRUE(victim->TakeRemovedTServers().empty());
  ASSERT_TRUE(unresponsive->TakeRemovedTServers().empty());
  ASSERT_TRUE(replaced->TakeRemovedTServers().empty());
  auto late = ASSERT_RESULT(Register("late", 9104));
  ASSERT_TRUE(late->TakeRemovedTServers().empty());
  ASSERT_NOK(Remove("victim", 9100));
  ASSERT_TRUE(live->TakeRemovedTServers().empty());
  ASSERT_TRUE(late->TakeRemovedTServers().empty());
}

TEST_P(RemovedTServerHintsTest, PendingRemovalsCoalesceAndDrainWhenDisabled) {
  auto live = ASSERT_RESULT(Register("live", 9100));
  for (const auto& uuid : {"victim-1", "victim-1", "victim-2"}) {
    auto victim = ASSERT_RESULT(Register(uuid, 9101));
    MakeRemovable(victim);
    ASSERT_OK(Remove(uuid, 9101));
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_send_removed_tservers_on_heartbeat) = false;
  auto disabled_victim = ASSERT_RESULT(Register("disabled-victim", 9101));
  MakeRemovable(disabled_victim);
  ASSERT_OK(Remove("disabled-victim", 9101));
  for (int attempt = 0; attempt != 3; ++attempt) {
    ASSERT_EQ(live->TakeRemovedTServers(), (std::set<std::string>{"victim-1", "victim-2"}));
  }
  ASSERT_TRUE(live->TakeRemovedTServers().empty());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_send_removed_tservers_on_heartbeat) = true;
  ASSERT_TRUE(live->TakeRemovedTServers().empty());
}

INSTANTIATE_TEST_CASE_P(Persistence, RemovedTServerHintsTest, testing::Bool());

class ListMasterRaftPeersTest : public MasterClusterTest {
 public:
  // Init 3 masters to test both leader and non-leader master behavior
  MiniClusterOptions CreateMiniClusterOptions() override {
    auto opts = MasterClusterTest::CreateMiniClusterOptions();
    opts.num_masters = 3;
    return opts;
  }

 protected:
  MasterClusterProxy ProxyFor(MiniMaster* mm) {
    return MasterClusterProxy(proxy_cache_.get(), mm->bound_rpc_addr());
  }

  Result<ListMasterRaftPeersResponsePB> ListMasterRaftPeersOn(MiniMaster* mm) {
    auto proxy = ProxyFor(mm);
    ListMasterRaftPeersRequestPB req;
    ListMasterRaftPeersResponsePB resp;
    rpc::RpcController controller;
    RETURN_NOT_OK(proxy.ListMasterRaftPeers(req, &resp, &controller));
    return resp;
  }

  Result<MiniMaster*> GetAnyFollowerMiniMaster() {
    auto* leader = VERIFY_RESULT(cluster_->GetLeaderMiniMaster());
    for (size_t i = 0; i < cluster_->num_masters(); ++i) {
      auto* mm = cluster_->mini_master(i);
      if (mm != leader) {
        return mm;
      }
    }
    return STATUS(NotFound, "No follower master found in cluster");
  }
};

TEST_F(ListMasterRaftPeersTest, FollowerServesRequestWhenCheckDisabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_list_raft_peers_check_is_leader) = false;
  auto* follower = ASSERT_RESULT(GetAnyFollowerMiniMaster());
  auto resp = ASSERT_RESULT(ListMasterRaftPeersOn(follower));
  ASSERT_FALSE(resp.has_error()) << resp.error().DebugString();
  EXPECT_EQ(resp.masters_size(), cluster_->num_masters());
}

TEST_F(ListMasterRaftPeersTest, LeaderServesRequestWhenCheckEnabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_list_raft_peers_check_is_leader) = true;
  auto* leader = ASSERT_RESULT(cluster_->GetLeaderMiniMaster());
  auto resp = ASSERT_RESULT(ListMasterRaftPeersOn(leader));
  ASSERT_FALSE(resp.has_error()) << resp.error().DebugString();
  EXPECT_EQ(resp.masters_size(), cluster_->num_masters());
}

TEST_F(ListMasterRaftPeersTest, FollowerRejectsRequestWhenCheckEnabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_list_raft_peers_check_is_leader) = true;
  auto* follower = ASSERT_RESULT(GetAnyFollowerMiniMaster());
  auto resp = ASSERT_RESULT(ListMasterRaftPeersOn(follower));
  ASSERT_TRUE(resp.has_error())
      << "Expected NOT_THE_LEADER from follower; got success: " << resp.DebugString();
  EXPECT_EQ(resp.error().code(), MasterErrorPB::NOT_THE_LEADER);
}

TEST_F(RemoveTabletServerTest, HappyPath) {
  auto cluster_client = ASSERT_RESULT(CreateClusterClient());
  auto tserver_resp = ASSERT_RESULT(cluster_client.ListTabletServers());
  ASSERT_GE(tserver_resp.servers().size(), 3);
  auto tserver_to_remove = tserver_resp.servers(0);
  auto& uuid_to_remove = tserver_to_remove.instance_id().permanent_uuid();
  ASSERT_OK(DrainTabletServer(uuid_to_remove, cluster_client, 60s));
  ASSERT_OK(ShutdownTabletServer(uuid_to_remove));

  // Reduce the timeout so we don't have to wait too long for the tserver to be marked unresponsive.
  // (The xCluster-guarded lease duration is already shortened to match in SetUp; it is not a
  // runtime flag.)
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 5 * 1000;
  ASSERT_OK(WaitForMasterLeaderToMarkTabletServerDead(uuid_to_remove, cluster_client, 30s));
  ASSERT_OK(WaitForMasterLeaderToMarkTabletServerLeaseless(uuid_to_remove, 30s));
  ASSERT_OK(cluster_client.RemoveTabletServer(
      std::string(tserver_to_remove.instance_id().permanent_uuid())));
  // Verify the tablet server is removed by calling the list tablet servers rpc.
  auto find_tserver_result = ASSERT_RESULT(cluster_client.GetTabletServer(uuid_to_remove));
  EXPECT_EQ(find_tserver_result, std::nullopt);
}

TEST_F(RemoveTabletServerTest, NotBlacklisted) {
  auto cluster_client = ASSERT_RESULT(CreateClusterClient());
  auto tserver_resp = ASSERT_RESULT(cluster_client.ListTabletServers());
  ASSERT_GE(tserver_resp.servers().size(), 3);
  auto tserver_to_remove = tserver_resp.servers(0);
  auto& uuid_to_remove = tserver_to_remove.instance_id().permanent_uuid();
  ASSERT_OK(DrainTabletServer(uuid_to_remove, cluster_client, 60s));

  ASSERT_OK(ShutdownTabletServer(uuid_to_remove));
  // Reduce the timeout so we don't have to wait too long for the tserver to be marked unresponsive.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 5 * 1000;
  ASSERT_OK(WaitForMasterLeaderToMarkTabletServerDead(uuid_to_remove, cluster_client, 30s));

  // Disable the cluster balancer and unblacklist the node.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ASSERT_OK(cluster_client.ClearBlacklist());

  auto s = cluster_client.RemoveTabletServer(
      std::string(tserver_to_remove.instance_id().permanent_uuid()));
  ASSERT_NOK(s);
  ASSERT_STR_CONTAINS(s.ToUserMessage(), "because it is not blacklisted");
}

TEST_F(RemoveTabletServerTest, StillAlive) {
  auto cluster_client = ASSERT_RESULT(CreateClusterClient());
  auto tserver_resp = ASSERT_RESULT(cluster_client.ListTabletServers());
  ASSERT_GE(tserver_resp.servers().size(), 3);
  auto tserver_to_remove = tserver_resp.servers(0);
  auto& uuid_to_remove = tserver_to_remove.instance_id().permanent_uuid();
  ASSERT_OK(DrainTabletServer(uuid_to_remove, cluster_client, 60s));

  auto s = cluster_client.RemoveTabletServer(
      std::string(tserver_to_remove.instance_id().permanent_uuid()));
  ASSERT_NOK(s);
  ASSERT_STR_CONTAINS(s.ToUserMessage(), "because it is live");
}

TEST_F(RemoveTabletServerTest, MayStillHoldLease) {
  // Make the lease outlast the test so the TServer stays in MAYBE_HAS_LEASE after it is dead.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_guarded_lease_duration_ms) = 10 * 60 * 1000;
  auto cluster_client = ASSERT_RESULT(CreateClusterClient());
  auto tserver_response = ASSERT_RESULT(cluster_client.ListTabletServers());
  ASSERT_GE(tserver_response.servers().size(), 4);
  auto tserver_to_remove = tserver_response.servers(0);
  auto& uuid_to_remove = tserver_to_remove.instance_id().permanent_uuid();
  ASSERT_OK(DrainTabletServer(uuid_to_remove, cluster_client, 60s));
  ASSERT_OK(ShutdownTabletServer(uuid_to_remove));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 5 * 1000;
  ASSERT_OK(WaitForMasterLeaderToMarkTabletServerDead(uuid_to_remove, cluster_client, 30s));

  auto s = cluster_client.RemoveTabletServer(
      std::string(tserver_to_remove.instance_id().permanent_uuid()));
  ASSERT_NOK(s);
  ASSERT_STR_CONTAINS(s.ToUserMessage(), "may still hold a xCluster-guarded information");
}

TEST_F(RemoveTabletServerTest, StillHostingTablets) {
  auto cluster_client = ASSERT_RESULT(CreateClusterClient());
  auto tserver_resp = ASSERT_RESULT(cluster_client.ListTabletServers());
  // Pick a tserver that is hosting tablets. This should work because the global transaction table
  // is created automatically and its tablets are hosted by tservers.
  auto tserver_it = std::find_if(
      tserver_resp.servers().begin(), tserver_resp.servers().end(), [this](const auto& server) {
        auto& uuid = server.instance_id().permanent_uuid();
        auto result = ListTabletsForTabletServer(uuid);
        if (!result.ok()) {
          return false;
        }
        for (const auto& entry : result->entries()) {
          if (entry.state() == tablet::RaftGroupStatePB::RUNNING) {
            return true;
          }
        }
        return false;
      });
  ASSERT_NE(tserver_it, tserver_resp.servers().end())
      << "Couldn't find a tserver hosting live tablets";
  // We're going to blacklist the tserver to avoid triggering the "not blacklisted" validation
  // logic. So disable the cluster balancer.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  auto tserver_to_remove = *tserver_it;
  auto& uuid_to_remove = tserver_to_remove.instance_id().permanent_uuid();

  ASSERT_OK(ShutdownTabletServer(uuid_to_remove));
  // Reduce the timeout so we don't have to wait too long for the tserver to be marked unresponsive.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 5 * 1000;
  ASSERT_OK(WaitForMasterLeaderToMarkTabletServerDead(uuid_to_remove, cluster_client, 30s));
  ASSERT_OK(cluster_client.BlacklistHost(
      HostPortPB(tserver_to_remove.registration().common().broadcast_addresses(0))));
  auto s = cluster_client.RemoveTabletServer(
      std::string(tserver_to_remove.instance_id().permanent_uuid()));
  ASSERT_NOK(s);
  ASSERT_STR_CONTAINS(s.ToUserMessage(), "because it is hosting tablet");
}

TEST_F(RemoveTabletServerTest, RemoveMissingTabletServer) {
  auto cluster_client = ASSERT_RESULT(CreateClusterClient());
  auto result = cluster_client.RemoveTabletServer("foobarbaz");
  ASSERT_NOK(result);
  ASSERT_EQ(master::MasterError(result), master::MasterErrorPB::TABLET_SERVER_NOT_FOUND);
}

// Deleted split parents remain in TableInfo::tablets_, so remove must ignore them.
TEST_F(RemoveTabletServerTest, DeletedSplitParentWithStaleReplicaDoesNotBlockRemove) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cleanup_split_tablets_interval_sec) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_automatic_tablet_splitting) = false;

  auto client = ASSERT_RESULT(cluster_->CreateClient());
  const client::YBTableName table_name(YQL_DATABASE_CQL, "my_keyspace", "split_remove_ts_test");
  ASSERT_OK(client->CreateNamespaceIfNotExists(table_name.namespace_name()));

  client::YBSchema schema;
  client::YBSchemaBuilder schema_builder;
  schema_builder.AddColumn("key")->Type(DataType::INT32)->NotNull()->HashPrimaryKey();
  schema_builder.AddColumn("value")->Type(DataType::INT32)->NotNull();
  ASSERT_OK(schema_builder.Build(&schema));
  auto table_creator = client->NewTableCreator();
  ASSERT_OK(table_creator->table_name(table_name)
                .schema(&schema)
                .num_tablets(1)
                .hash_schema(dockv::YBHashSchema::kMultiColumnHash)
                .Create());

  auto* mini_master = ASSERT_RESULT(cluster_->GetLeaderMiniMaster());
  auto& catalog_manager = mini_master->catalog_manager();
  auto yb_table = ASSERT_RESULT(client->OpenTable(table_name));
  auto table_info = catalog_manager.GetTableInfo(yb_table->id());
  ASSERT_NE(table_info, nullptr);
  auto parent = ASSERT_RESULT(table_info->GetTablets())[0];
  ASSERT_OK(WaitFor(
      [&parent]() -> Result<bool> {
        return !parent->GetReplicaLocations()->empty();
      },
      30s, "Wait for parent tablet replicas to be reported"));

  ASSERT_OK(catalog_manager.TEST_SplitTablet(parent, 1 /* split_hash_code */));
  ASSERT_OK(WaitFor(
      [&parent]() -> Result<bool> { return parent->LockForRead()->is_deleted(); }, 60s,
      "Wait for split parent tablet to be deleted"));

  // Pick a TS still listed on the deleted parent's replica map.
  const auto stale_parent_replicas = parent->GetReplicaLocations();
  ASSERT_FALSE(stale_parent_replicas->empty())
      << "Deleted split parent " << parent->id()
      << " has an empty replica map; cannot reproduce stale-replica remove failure";
  const auto uuid_to_remove = stale_parent_replicas->begin()->first;

  auto cluster_client = ASSERT_RESULT(CreateClusterClient());
  ASSERT_OK(DrainTabletServer(uuid_to_remove, cluster_client, 60s));
  ASSERT_OK(ShutdownTabletServer(uuid_to_remove));
  // Reduce the timeout so we don't have to wait too long for the tserver to be marked unresponsive.
  // (The xCluster-guarded lease duration is already shortened to match in SetUp; it is not a
  // runtime flag.)
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 5 * 1000;
  ASSERT_OK(WaitForMasterLeaderToMarkTabletServerDead(uuid_to_remove, cluster_client, 30s));
  ASSERT_OK(WaitForMasterLeaderToMarkTabletServerLeaseless(uuid_to_remove, 30s));

  auto config = ASSERT_RESULT(cluster_client.GetMasterClusterConfig());
  ASSERT_EQ(
      mini_master->catalog_manager_impl().GetNumRelevantReplicas(
          config.server_blacklist(), false /* leaders_only */),
      0);

  ASSERT_TRUE(parent->GetReplicaLocations()->contains(uuid_to_remove));
  ASSERT_OK(cluster_client.RemoveTabletServer(std::string(uuid_to_remove)));
}

void MasterClusterTest::SetUp() {
  YBTest::SetUp();
  cluster_ = std::make_unique<MiniCluster>(CreateMiniClusterOptions());
  ASSERT_OK(cluster_->Start());
  messenger_ = ASSERT_RESULT(
      rpc::MessengerBuilder("master-cluster-test-messenger").set_num_reactors(1).Build());
  proxy_cache_ = std::make_unique<rpc::ProxyCache>(messenger_.get());
}

void MasterClusterTest::TearDown() {
  messenger_->Shutdown();
  cluster_->Shutdown();
  cluster_ = nullptr;
  YBTest::TearDown();
}

MiniClusterOptions MasterClusterTest::CreateMiniClusterOptions() {
  return MiniClusterOptions();
}

Result<MasterClusterClient> MasterClusterTest::CreateClusterClient() {
  return MasterClusterClient(MasterClusterProxy(
      proxy_cache_.get(), VERIFY_RESULT(cluster_->GetLeaderMiniMaster())->bound_rpc_addr()));
}

Result<tserver::TabletServerServiceProxy> MasterClusterTest::CreateTabletServerServiceProxy(
    const std::string& uuid) {
  auto mini_ts = cluster_->find_tablet_server(uuid);
  if (mini_ts == nullptr) {
    return STATUS_FORMAT(NotFound, "Couldn't find tserver with uuid $0", uuid);
  }
  return tserver::TabletServerServiceProxy(
      proxy_cache_.get(), HostPort::FromBoundEndpoint(mini_ts->bound_rpc_addr()));
}

Result<tserver::ListTabletsForTabletServerResponsePB> MasterClusterTest::ListTabletsForTabletServer(
    const tserver::TabletServerServiceProxy& proxy) {
  tserver::ListTabletsForTabletServerRequestPB req;
  tserver::ListTabletsForTabletServerResponsePB resp;
  rpc::RpcController rpc;
  RETURN_NOT_OK(proxy.ListTabletsForTabletServer(req, &resp, &rpc));
  return resp;
}

Result<tserver::ListTabletsForTabletServerResponsePB> MasterClusterTest::ListTabletsForTabletServer(
    const std::string& uuid) {
  auto proxy = VERIFY_RESULT(CreateTabletServerServiceProxy(uuid));
  return ListTabletsForTabletServer(proxy);
}

Status MasterClusterTest::DrainTabletServer(
    const std::string& uuid, const MasterClusterClient& client, MonoDelta timeout) {
  auto tservers_resp = VERIFY_RESULT(client.ListTabletServers());
  auto tserver_it = std::find_if(
      tservers_resp.servers().begin(), tservers_resp.servers().end(),
      [&uuid](const auto& server) { return server.instance_id().permanent_uuid() == uuid; });
  if (tserver_it == tservers_resp.servers().end()) {
    return STATUS_FORMAT(
        NotFound, "Couldn't find tserver with uuid $0 in ListTabletServers response", uuid);
  }
  auto& hp = tserver_it->registration().common().broadcast_addresses(0);
  RETURN_NOT_OK(client.BlacklistHost(HostPortPB(hp)));

  // A balancer run that read the old blacklist may have queued an add to this ts, and that task
  // outlives the run. Only trust the checks below once a run that started after the blacklist
  // change has ended with no balancer tasks pending.
  auto latest_balancer_activity = [this]() -> Result<ClusterBalancerActivityInfo> {
    auto* leader = VERIFY_RESULT(cluster_->GetLeaderMiniMaster());
    return leader->catalog_manager_impl().cluster_balancer()->GetLatestActivityInfo();
  };
  const auto blacklist_time = MonoTime::Now();
  RETURN_NOT_OK(WaitFor(
      [&latest_balancer_activity, blacklist_time]() -> Result<bool> {
        return VERIFY_RESULT(latest_balancer_activity()).run_end_time_ > blacklist_time;
      },
      timeout, "Cluster balancer run after blacklist change"));
  const auto fresh_run_start = MonoTime::Now();

  // Now wait for the cluster balancer to move all tablets off the tserver.
  auto ts_proxy = VERIFY_RESULT(CreateTabletServerServiceProxy(uuid));
  std::string message;
  return WaitFor(
      [this, &ts_proxy, &message, &uuid, &client, &latest_balancer_activity,
       fresh_run_start]() -> Result<bool> {
        auto activity = VERIFY_RESULT(latest_balancer_activity());
        if (activity.run_end_time_ <= fresh_run_start) {
          message = "waiting for a cluster balancer run that saw the blacklist";
          return false;
        }
        if (!activity.IsIdle()) {
          message = "waiting for the cluster balancer to have no pending tasks";
          return false;
        }
        auto resp = VERIFY_RESULT(ListTabletsForTabletServer(ts_proxy));
        for (const auto& entry : resp.entries()) {
          if (entry.state() != tablet::RaftGroupStatePB::SHUTDOWN) {
            message = Format(
                "ts $0 is still hosting a tablet peer, example: $1", uuid, entry.DebugString());
            return false;
          }
        }
        // The master may still list the ts in a Raft config, e.g. as a PRE_VOTER whose remote
        // bootstrap has not started yet, so the tserver-side check alone is not sufficient.
        auto config = VERIFY_RESULT(client.GetMasterClusterConfig());
        auto* leader = VERIFY_RESULT(cluster_->GetLeaderMiniMaster());
        auto num_replicas = leader->catalog_manager_impl().GetNumRelevantReplicas(
            config.server_blacklist(), false /* leaders_only */);
        if (num_replicas != 0) {
          message = Format("master still lists $0 replicas on ts $1", num_replicas, uuid);
          return false;
        }
        return true;
      },
      timeout, message);
}

Status MasterClusterTest::ShutdownTabletServer(const std::string& uuid) {
  auto mini_ts = cluster_->find_tablet_server(uuid);
  if (!mini_ts) {
    return STATUS_FORMAT(NotFound, "Couldn't find tserver $0 in minicluster", uuid);
  }
  mini_ts->Shutdown();
  return Status::OK();
}

Status MasterClusterTest::WaitForMasterLeaderToMarkTabletServerDead(
    const std::string& uuid, const MasterClusterClient& client, MonoDelta timeout) {
  return WaitFor(
      [&client, &uuid]() -> Result<bool> {
        auto tserver = VERIFY_RESULT(client.GetTabletServer(uuid));
        return tserver && !tserver->alive();
      },
      timeout, "Tserver not present or still alive");
}

Status MasterClusterTest::WaitForMasterLeaderToMarkTabletServerLeaseless(
    const std::string& uuid, MonoDelta timeout) {
  return WaitFor(
      [this, &uuid]() -> Result<bool> {
        auto* leader = VERIFY_RESULT(cluster_->GetLeaderMiniMaster());
        auto desc = VERIFY_RESULT(leader->ts_manager().LookupTSByUUID(uuid));
        return !desc->MaybeHasXClusterGuardedLease();
      },
      timeout, "TServer may still hold a xCluster-guarded information lease");
}

void RemoveTabletServerTest::SetUp() {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_transaction_table_num_tablets) = 1;
  // Removal requires the TServer to be in DEFINITELY_NO_LEASE; keep the wait short.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_guarded_lease_duration_ms) = 5 * 1000;
  MasterClusterTest::SetUp();
}

MiniClusterOptions RemoveTabletServerTest::CreateMiniClusterOptions() {
  auto opts = MiniClusterOptions();
  opts.num_tablet_servers = 4;
  return opts;
}

}  // namespace yb::master
