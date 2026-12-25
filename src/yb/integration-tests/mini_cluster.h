// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#pragma once

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "yb/client/client_fwd.h"

#include "yb/docdb/docdb_fwd.h"

#include "yb/gutil/macros.h"

#include "yb/gutil/ref_counted.h"
#include "yb/integration-tests/mini_cluster_base.h"

#include "yb/master/master_client.fwd.h"
#include "yb/master/master_fwd.h"

#include "yb/rocksdb/rocksdb_fwd.h"

#include "yb/tablet/tablet_fwd.h"

#include "yb/tserver/tserver_fwd.h"

#include "yb/util/net/net_util.h"
#include "yb/util/port_picker.h"
#include "yb/util/tsan_util.h"

using namespace std::literals;

namespace yb {

class Env;

// Returns Env::Default(). Avoids pulling the full definition of yb::Env.
Env* DefaultMiniClusterEnv();

namespace server {
class SkewedClockDeltaChanger;
}

namespace master {
class MiniMaster;
}

namespace tserver {
class MiniTabletServer;
}

YB_DEFINE_ENUM(ListPeersFilter, (kAll)(kLeaders)(kNonLeaders));
YB_STRONGLY_TYPED_BOOL(ActiveTabletsOnly);
YB_STRONGLY_TYPED_BOOL(ForceStepDown);
YB_STRONGLY_TYPED_BOOL(RequireLeaderIsReady)
YB_STRONGLY_TYPED_BOOL(WaitForApplied);

struct MiniClusterOptions {
  // Number of master servers.
  size_t num_masters = 1;

  // Number of TS to start.
  size_t num_tablet_servers = 1;

  // Number of drives to use on TS.
  int num_drives = 1;

  Env* master_env = DefaultMiniClusterEnv();

  // Custom Env and rocksdb::Env to be used by MiniTabletServer,
  // otherwise MiniTabletServer will use own Env and rocksdb::Env.
  Env* ts_env = nullptr;
  rocksdb::Env* ts_rocksdb_env = nullptr;

  // Directory in which to store data.
  // Default: empty string, which auto-generates a unique path for this cluster.
  // The default may only be used from a gtest unit test.
  std::string data_root{};

  // Cluster id used to create fs path when we create tests with multiple clusters.
  std::string cluster_id{};

  // By default, we create max(2, num_tablet_servers) tablets per transaction table. If this is
  // set to a non-zero value, this value is used instead.
  int transaction_table_num_tablets = 0;

  // Tiered storage: the storage tier label of each drive, by drive index, applied to every TS
  // (as --fs_data_dirs=path:tier would). Drives past the end of the list stay unlabeled. Needs
  // num_drives > 1 and --enable_tiered_storage. The default initializer lets designated
  // initializers of this struct keep omitting it.
  std::vector<std::string> ts_drive_storage_tiers{};
};

// An in-process cluster with a MiniMaster and a configurable
// number of MiniTabletServers for use in tests.
class MiniCluster : public MiniClusterBase {
 public:
  typedef std::vector<std::shared_ptr<master::MiniMaster> > MiniMasters;
  typedef std::vector<std::shared_ptr<tserver::MiniTabletServer> > MiniTabletServers;
  typedef std::vector<uint16_t> Ports;
  typedef MiniClusterOptions Options;

  explicit MiniCluster(const MiniClusterOptions& options);
  ~MiniCluster();

  // Start a cluster with a Master and 'num_tablet_servers' TabletServers.
  // All servers run on the loopback interface with ephemeral ports.
  //
  // Note: the no-arg overloads are defined out-of-line so that mini_cluster.h
  // does not need the full definition of tserver::TabletServerOptions (the
  // default-arg form would require std::vector<TabletServerOptions>{} which
  // instantiates std::vector ops on an incomplete T).
  Status StartAsync(const std::vector<tserver::TabletServerOptions>& extra_tserver_options);
  Status StartAsync();

  // Like StartAsync but performs initialization synchronously, i.e. this will
  // wait for all TS's to be started and initialized. Tests should use this if
  // they interact with tablets immediately after Start();
  Status Start(const std::vector<tserver::TabletServerOptions>& extra_tserver_options);
  Status Start();

  // Deprecated. Use Start() instead.
  Status StartSync() { return Start(); }

  // Stop and restart the mini cluster synchronously. The cluster's persistent state will be kept.
  Status RestartSync();

  void StopSync();

  void Shutdown();
  Status FlushTablets(
      tablet::FlushMode mode = tablet::FlushMode::kSync,
      tablet::FlushFlags flags = tablet::FlushFlags::kAllDbs);
  Status CompactTablets(docdb::SkipFlush skip_flush = docdb::SkipFlush::kFalse);
  Status CompactTablet(
      const TabletId& tablet_id, docdb::SkipFlush skip_flush = docdb::SkipFlush::kFalse);
  Status SwitchMemtables();
  Status CleanTabletLogs();

  // Setup a consensus configuration of distributed masters, with count specified in
  // 'options'. Requires that a reserve RPC port is specified in
  // 'options' for each master.
  Status StartMasters();

  // Add a new TS to the cluster. The new TS is started.
  // Requires that the master is already running.
  Status AddTabletServer(
      const tserver::TabletServerOptions& extra_opts, bool wait_for_registration = true);

  // Same as above, but get options from flags.
  Status AddTabletServer(bool wait_for_registration = true);

  // Start YB Controller servers for all the existing TSs.
  Status StartYbControllerServers();

  // Add a new YB Controller server for the given tablet server
  Status AddYbControllerServer(const std::shared_ptr<tserver::MiniTabletServer>& ts);

  Status AddTServerToBlacklist(const tserver::MiniTabletServer& ts);
  Status AddTServerToLeaderBlacklist(const tserver::MiniTabletServer& ts);
  Status ClearBlacklist();

  // Defined out-of-line so that mini_cluster.h does not need the full
  // definition of tserver::MiniTabletServer.
  Status AddTServerToBlacklist(size_t idx);
  Status AddTServerToLeaderBlacklist(size_t idx);

  // If this cluster is configured for a single non-distributed
  // master, return the single master. Exits with a CHECK failure if
  // there are multiple masters.
  master::MiniMaster* mini_master() {
    CHECK_EQ(mini_masters_.size(), 1);
    return mini_master(0);
  }

  // Returns the leader Master for this MiniCluster or error if none can be
  // elected within kMasterLeaderElectionWaitTimeSeconds. May block until a leader Master is ready.
  Result<master::MiniMaster*> GetLeaderMiniMaster();

  Result<TabletServerId> StepDownMasterLeader(const std::string& new_leader_uuid = "");

  // Repeats master leader step down until new_leader_uuid is the leader, or, if it is empty, until
  // any other master is the leader. Retrying is needed because the protege's election may fail and
  // let another master win.
  Status StepDownMasterLeaderAndWaitForNewLeader(
      const TabletServerId& new_leader_uuid = "",
      MonoDelta timeout = MonoDelta::FromSeconds(60) * kTimeMultiplier);

  ssize_t LeaderMasterIdx();

  // Returns the Master at index 'idx' for this MiniCluster.
  master::MiniMaster* mini_master(size_t idx);

  // Return number of mini masters.
  size_t num_masters() const { return mini_masters_.size(); }

  const MiniMasters& mini_masters() { return mini_masters_; }

  // Returns the TabletServer at index 'idx' of this MiniCluster.
  // 'idx' must be between 0 and 'num_tablet_servers' -1.
  tserver::MiniTabletServer* mini_tablet_server(size_t idx);

  tserver::MiniTabletServer* find_tablet_server(const std::string& uuid);

  const MiniTabletServers& mini_tablet_servers() { return mini_tablet_servers_; }

  size_t num_tablet_servers() const { return mini_tablet_servers_.size(); }

  const Ports& tserver_web_ports() const { return tserver_web_ports_; }

  std::string GetMasterFsRoot(size_t indx);

  std::string GetTabletServerFsRoot(size_t idx);

  std::string GetYbControllerServerFsRoot(size_t idx);

  std::string GetTabletServerDrive(size_t idx, int drive_index);

  // The comma separated string of the master adresses host/ports from current list of masters.
  std::string GetMasterAddresses() const override;

    // The comma separated string of the tserver adresses host/ports from current list of tservers.
  std::string GetTserverHTTPAddresses() const;

  std::vector<std::shared_ptr<tablet::TabletPeer>> GetTabletPeers(size_t idx);

  Result<size_t> GetTabletLeaderIndex(const TabletId& tablet_id);

  Result<std::vector<size_t>> GetTabletFollowerIndexes(const TabletId& tablet_id);

  // Return all YBController servers.
  std::vector<scoped_refptr<ExternalYbController>> yb_controller_daemons() const override;

  tserver::TSTabletManager* GetTabletManager(size_t idx);

  // Wait for the given tablet to have 'expected_count' replicas
  // reported on the master. Returns the locations in '*locations'.
  // Requires that the master has started;
  // Returns a bad Status if the tablet does not reach the required count
  // within kTabletReportWaitTimeSeconds.
  Status WaitForReplicaCount(const TableId& tablet_id,
                             int expected_count,
                             master::TabletLocationsPB* locations);

  // Wait until the number of registered tablet servers reaches the given
  // count. Returns Status::TimedOut if the desired count is not achieved
  // within kRegistrationWaitTimeSeconds.
  Result<std::vector<std::shared_ptr<master::TSDescriptor>>> WaitForTabletServerCount(
      size_t count, bool live_only = false);

  // Waits for the tablet server to heartbeat successfully to the master leader.
  Status WaitForTabletServerToRegister(const std::string& uuid, MonoDelta timeout);

  // Wait for all tablet servers to be registered. Returns Status::TimedOut if the desired count is
  // not achieved within kRegistrationWaitTimeSeconds.
  Status WaitForAllTabletServers();

  uint16_t AllocateFreePort() {
    return port_picker_.AllocateFreePort();
  }

  Status WaitForLoadBalancerToStabilize(MonoDelta timeout);

  template <typename T>
  Result<T> GetLeaderMasterProxy() {
    return T(proxy_cache_.get(), VERIFY_RESULT(DoGetLeaderMasterBoundRpcAddr()));
  }

  // Returns the bound RPC address of the single master. CHECKs that there is
  // exactly one master. Defined out-of-line so that mini_cluster.h does not
  // need the full definition of master::MiniMaster.
  HostPort GetMasterBoundRpcAddr();

  template <typename T>
  T GetMasterProxy() {
    return T(proxy_cache_.get(), GetMasterBoundRpcAddr());
  }

  // Returns the bound RPC address of the i-th tablet server. Defined
  // out-of-line so that mini_cluster.h does not need the full definition
  // of tserver::MiniTabletServer.
  HostPort GetTServerBoundRpcAddr(size_t i);

  template <typename T>
  T GetTServerProxy(size_t i) {
    return T(&proxy_cache(), GetTServerBoundRpcAddr(i));
  }

  std::string GetClusterId() { return options_.cluster_id; }

  bool WasUnsafeShutdown() const override { return false; }

  HostPort YsqlHostport() const override {
    CHECK(ysql_hostport_ != HostPort());
    return ysql_hostport_;
  }

  void SetYsqlHostport(const HostPort& value) {
    ysql_hostport_ = value;
  }

  std::string GetTabletServerHTTPAddresses() const override;

  rpc::ProxyCache& proxy_cache() override { return *proxy_cache_; }

  void SetPgTServerSelected(size_t pg_ts_idx, const HostPort& pgsql_proxy_bind_address) {
     pg_ts_selected_ = std::make_pair(pg_ts_idx, pgsql_proxy_bind_address);
  }

 private:

  void ConfigureClientBuilder(client::YBClientBuilder* builder) override;

  Result<HostPort> DoGetLeaderMasterBoundRpcAddr() override;

  // Allocates ports for the given daemon type and saves them to the ports vector. Does not
  // overwrite values in the ports vector that are non-zero already.
  void AllocatePortsForDaemonType(std::string daemon_type,
                                  size_t num_daemons,
                                  std::string port_type,
                                  std::vector<uint16_t>* ports);

  // Picks free ports for the necessary number of masters / tservers and saves those ports in
  // {master,tserver}_{rpc,web}_ports_ vectors. Values of 0 for the number of masters / tservers
  // mean we pick the maximum number of masters/tservers that we already know we'll need.
  void EnsurePortsAllocated(size_t new_num_masters = 0, size_t num_tservers = 0);

  Status ChangeClusterConfig(std::function<void(master::SysClusterConfigEntryPB*)> config_changer);

  const MiniClusterOptions options_;
  const std::string fs_root_;

  Ports master_rpc_ports_;
  Ports master_web_ports_;
  Ports tserver_rpc_ports_;
  Ports tserver_web_ports_;

  MiniMasters mini_masters_;
  MiniTabletServers mini_tablet_servers_;

  std::vector<scoped_refptr<ExternalYbController>> yb_controller_servers_;

  PortPicker port_picker_;
  std::unique_ptr<rpc::Messenger> messenger_;
  std::unique_ptr<rpc::ProxyCache> proxy_cache_;
  HostPort ysql_hostport_;
  std::optional<std::pair<size_t, HostPort>> pg_ts_selected_;
};

// Requires that skewed clock is registered as physical clock.
// Jumps the physical clock by delta
// i.e. no effect on hybrid ts unless by physical clock.
// new_clock = old_clock + delta (clocks are moving).
// Returns an RAII structure that resets the delta change
// when it goes out of scope.
server::SkewedClockDeltaChanger JumpClock(
    tserver::MiniTabletServer* server, std::chrono::milliseconds delta);

MUST_USE_RESULT std::vector<server::SkewedClockDeltaChanger> SkewClocks(
    MiniCluster* cluster, std::chrono::milliseconds clock_skew);

MUST_USE_RESULT std::vector<server::SkewedClockDeltaChanger> JumpClocks(
    MiniCluster* cluster, std::chrono::milliseconds delta);

void StepDownAllTablets(MiniCluster* cluster);
void StepDownRandomTablet(MiniCluster* cluster);

using TabletPeerFilter = std::function<bool(const tablet::TabletPeerPtr&)>;

std::unordered_set<std::string> ListTabletIdsForTable(
    MiniCluster* cluster, const std::string& table_id);

std::unordered_set<std::string> ListActiveTabletIdsForTable(
    MiniCluster* cluster, const std::string& table_id);

std::vector<tablet::TabletPeerPtr> ListTabletPeers(
    MiniCluster* cluster, ListPeersFilter filter,
    UserTabletsOnly user_tablets_only = UserTabletsOnly::kTrue);

std::vector<tablet::TabletPeerPtr> ListTabletPeers(
    MiniCluster* cluster, TabletPeerFilter filter,
    UserTabletsOnly user_tablets_only = UserTabletsOnly::kTrue);

Result<std::vector<tablet::TabletPeerPtr>> ListTabletPeers(
    MiniCluster* cluster, const TabletId& tablet_id, TabletPeerFilter filter = TabletPeerFilter());

Result<std::vector<tablet::TabletPeerPtr>> ListTabletActivePeers(
    MiniCluster* cluster, const TabletId& tablet_id);

// Returns all vector indexes hosted by tablet peers matching the given filter.
std::vector<docdb::DocVectorIndexPtr> ListVectorIndexes(
    MiniCluster* cluster, ListPeersFilter filter = ListPeersFilter::kAll);

std::vector<tablet::TabletPeerPtr> ListTableTabletPeers(
    MiniCluster* cluster, const TableId& table_id, ListPeersFilter filter = ListPeersFilter::kAll);

Result<std::vector<tablet::TabletPeerPtr>> ListTabletPeersForTableName(
    MiniCluster* cluster, const std::string& table_name,
    ListPeersFilter filter = ListPeersFilter::kAll);

// Waits until ListTabletPeersForTableName returns num_peers peers and returns them.
// A replica is listed only after it applies the table's creation, so followers may lag.
Result<std::vector<tablet::TabletPeerPtr>> WaitForTableNumPeers(
    MiniCluster* cluster, const std::string& table_name, size_t num_peers, MonoDelta timeout,
    ListPeersFilter filter = ListPeersFilter::kAll);

Result<std::vector<tablet::TabletPtr>> ListTabletsForTableName(
    MiniCluster* cluster, const std::string& table_name,
    ListPeersFilter filter = ListPeersFilter::kAll);

Result<std::string> DumpTableLeadersDocDB(MiniCluster* cluster, const std::string& table_name);
Result<std::vector<std::string>> DumpTableLeadersDocDBToVector(
    MiniCluster* cluster, const std::string& table_name);

std::vector<tablet::TabletPtr> PeersToTablets(const std::vector<tablet::TabletPeerPtr>& peers);

// By active tablet here we mean tablet is ready or going to be ready to serve read/write requests,
// i.e. not yet completed split or deleted (tombstoned).
std::vector<tablet::TabletPeerPtr> ListTableActiveTabletLeadersPeers(
    MiniCluster* cluster, const TableId& table_id);

// Waits up to the timeout for every active tablet of the table to have a ready leader.
// Zero timeout means no wait.
Result<std::vector<tablet::TabletPeerPtr>> ListTableActiveTabletLeadersPeers(
    MiniCluster* cluster, const TableId& table_id, CoarseDuration timeout);

std::vector<tablet::TabletPeerPtr> ListTableActiveTabletPeers(
    MiniCluster* cluster, const TableId& table_id);
std::vector<tablet::TabletPeerPtr> ListTableInactiveSplitTabletPeers(
    MiniCluster* cluster, const TableId& table_id);

Result<tablet::TabletPeerPtr> GetLeaderPeerForTablet(
    MiniCluster* cluster, const std::string& tablet_id);
tserver::MiniTabletServer* GetLeaderForTablet(
      MiniCluster* cluster, const std::string& tablet_id, size_t* leader_idx = nullptr);

std::vector<tablet::TabletPeerPtr> ListActiveTabletLeadersPeers(
    MiniCluster* cluster);

Result<std::vector<tablet::TabletPeerPtr>> WaitForTableActiveTabletLeadersPeers(
    MiniCluster* cluster, const TableId& table_id, size_t num_active_leaders,
    MonoDelta timeout = std::chrono::seconds(30) * kTimeMultiplier);

Status WaitUntilTabletHasLeader(
    MiniCluster* cluster, const TabletId& tablet_id, CoarseTimePoint deadline,
    RequireLeaderIsReady require_leader_is_ready = RequireLeaderIsReady::kFalse);

Status WaitForLeaderOfSingleTablet(
    MiniCluster* cluster, tablet::TabletPeerPtr leader, MonoDelta duration,
    const std::string& description);

Status WaitForLeaderOfSingleTablet(
    MiniCluster* cluster, const TabletId& leader, MonoDelta duration,
    const std::string& description);

// ActiveTabletsOnly::kTrue skips inactive tablets (e.g. split parents), which may have no leader,
// and waits for the table to have at least one active tablet.
Status WaitForTableLeaders(
    MiniCluster* cluster, const TableId& table_id, CoarseTimePoint deadline,
    RequireLeaderIsReady require_leader_is_ready, ActiveTabletsOnly active_tablets_only);

// Also waits for leaders of inactive tablets.
Status WaitForTableLeaders(
    MiniCluster* cluster, const TableId& table_id, CoarseDuration timeout,
    RequireLeaderIsReady require_leader_is_ready = RequireLeaderIsReady::kFalse);

Status WaitUntilMasterHasLeader(MiniCluster* cluster, MonoDelta timeout);

Status StepDown(
    tablet::TabletPeerPtr leader, const std::string& new_leader_uuid,
    ForceStepDown force_step_down, MonoDelta timeout = 10s);

Status TransferLeadership(
    MiniCluster* cluster, const TabletId& tablet_id, const TabletServerId& new_leader_uuid,
    MonoDelta timeout = 10s);

// Waits until all tablet peers of the specified cluster are in the Running state.
// And total number of those peers equals to the number of tablet servers for each known tablet.
// Additionally checks peers for the specified table if table_id is specified.
Status WaitAllReplicasReady(
    MiniCluster* cluster, MonoDelta timeout,
    UserTabletsOnly user_tablets_only = UserTabletsOnly::kTrue);

Status WaitAllReplicasReady(MiniCluster* cluster, const TableId& table_id, MonoDelta timeout);

// Waits until all tablet peers of specified cluster have the specified index in their log.
// And total number of those peers equals to the number of tablet servers for each known tablet.
Status WaitAllReplicasHaveIndex(MiniCluster* cluster, int64_t index, MonoDelta timeout);

std::thread RestartsThread(
    MiniCluster* cluster, CoarseDuration interval, std::atomic<bool>* stop_flag);

std::vector<rocksdb::DB*> GetAllRocksDbs(MiniCluster* cluster, bool include_intents = true);

int NumTotalRunningCompactions(MiniCluster* cluster);

int NumRunningFlushes(MiniCluster* cluster);

Result<master::TableInfoPtr> FindTable(
    MiniCluster* cluster, const client::YBTableName& table_name);
Result<TableId> FindTableId(MiniCluster* cluster, const std::string& table_name);

Status WaitForInitDb(MiniCluster* cluster);

size_t CountIntents(MiniCluster* cluster, const TabletPeerFilter& filter = TabletPeerFilter());

void ShutdownAllTServers(MiniCluster* cluster);
Status StartAllTServers(MiniCluster* cluster);
void ShutdownAllMasters(MiniCluster* cluster);
Status StartAllMasters(MiniCluster* cluster);

YB_DEFINE_ENUM(Connectivity, (kOn)(kOff));

Status BreakConnectivity(MiniCluster* cluster, size_t idx1, size_t idx2);
Status SetupConnectivity(
    MiniCluster* cluster, size_t idx1, size_t idx2, Connectivity connectivity);

Status BreakConnectivityWithAll(MiniCluster* cluster, size_t idx);
Status SetupConnectivityWithAll(
    MiniCluster* cluster, size_t idx, Connectivity connectivity = Connectivity::kOn);

Result<size_t> ServerWithLeaders(MiniCluster* cluster);

// Sets FLAGS_rocksdb_compact_flush_rate_limit_bytes_per_sec and also adjusts rate limiter
// for already created tablets.
void SetCompactFlushRateLimitBytesPerSec(MiniCluster* cluster, size_t bytes_per_sec);

Status InvokeSplitTabletRpc(
    MiniCluster* cluster, const TabletId& tablet_id,
    MonoDelta timeout = MonoDelta::FromSeconds(60) * kTimeMultiplier);

Status InvokeSplitTabletRpcAndWaitForDataCompacted(
    MiniCluster* cluster, const master::TableInfoPtr& table, const master::TabletInfoPtr& tablet,
    MonoDelta rpc_timeout = MonoDelta::FromSeconds(60) * kTimeMultiplier);

Status InvokeSplitTabletRpcAndWaitForDataCompacted(
    MiniCluster* cluster, const TabletId& tablet_id,
    MonoDelta rpc_timeout = MonoDelta::FromSeconds(60) * kTimeMultiplier);

// Waits until every replica of each tablet has committed the leader's committed op id, or applied
// it if wait_for_applied is set. A LEADER_NOT_READY leader's committed op id may not cover every
// write acknowledged to clients, so pass require_leader_is_ready to wait for a LEADER_AND_READY
// leader instead.
Status WaitAllReplicasSynchronizedWithLeader(
    MiniCluster* cluster, CoarseTimePoint deadline,
    RequireLeaderIsReady require_leader_is_ready,
    WaitForApplied wait_for_applied = WaitForApplied::kFalse);

Status WaitAllReplicasSynchronizedWithLeader(
    MiniCluster* cluster, CoarseDuration timeout,
    RequireLeaderIsReady require_leader_is_ready,
    WaitForApplied wait_for_applied = WaitForApplied::kFalse);

Status WaitForAnySstFiles(
    tablet::TabletPeerPtr peer, MonoDelta timeout = MonoDelta::FromSeconds(5) * kTimeMultiplier);

Status WaitForAnySstFiles(
    MiniCluster* cluster, const TabletId& tablet_id,
    MonoDelta timeout = MonoDelta::FromSeconds(5) * kTimeMultiplier);

Status WaitForPeersPostSplitCompacted(
    MiniCluster* cluster, const std::vector<TabletId>& tablet_ids,
    MonoDelta timeout = MonoDelta::FromSeconds(15) * kTimeMultiplier);

Status WaitForTableIntentsApplied(
    MiniCluster* cluster, const TableId& table_id, MonoDelta timeout = MonoDelta::FromSeconds(30));

Status WaitForAllIntentsApplied(
    MiniCluster* cluster, MonoDelta timeout = MonoDelta::FromSeconds(30));

// Activate compaction time logging on existing cluster tablet server.
// Multiple calls will result in duplicate logging.
void ActivateCompactionTimeLogging(MiniCluster* cluster);

void DumpDocDB(MiniCluster* cluster, ListPeersFilter filter = ListPeersFilter::kLeaders);
std::vector<std::string> DumpDocDBToStrings(
    MiniCluster* cluster, ListPeersFilter filter = ListPeersFilter::kLeaders);

void ClearAllMetaCachesOnTServers(MiniCluster* cluster);

Status WaitForTabletHidden(
    MiniCluster* cluster, const TabletId& tablet_id,
    MonoDelta timeout = MonoDelta::FromSeconds(60) * kTimeMultiplier);

void DisableFlushOnShutdown(MiniCluster& cluster, bool disable);

// Helper to check if a row exists in a tablet using tserver proxy directly
// This allows reading from a specific tablet peer (which may not be the leader)
// Assumes the table is a PGSQL table
Result<bool> RowExistsInTablet(MiniCluster* cluster,
                               client::YBClient* client,
                               const TableId& table_id,
                               const TabletId& tablet_id,
                               int32_t key,
                               size_t tserver_idx,
                               const MonoDelta& timeout = 30s);

}  // namespace yb
