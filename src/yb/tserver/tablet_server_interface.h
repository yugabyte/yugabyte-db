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

#pragma once

#include <future>
#include <string>
#include <string_view>
#include <unordered_set>

#include "yb/ash/wait_state.h"

#include "yb/cdc/cdc_fwd.h"
#include "yb/client/client_fwd.h"
#include "yb/common/common_types.pb.h"

#include "yb/docdb/docdb_fwd.h"
#include "yb/rpc/rpc_fwd.h"
#include "yb/master/master_heartbeat.fwd.h"
#include "yb/server/clock.h"

#include "yb/tablet/tablet_fwd.h"

#include "yb/tserver/tserver.pb.h"
#include "yb/tserver/tserver_fwd.h"
#include "yb/tserver/tserver_util_fwd.h"
#include "yb/tserver/local_tablet_server.h"
#include "yb/tserver/ysql_lease.h"

#include "yb/util/concurrent_value.h"
#include "yb/util/status_callback.h"

namespace yb {

class MemTracker;

namespace pgwrapper {
class PGConn;
} // namespace pgwrapper

namespace server {
class RpcAndWebServerBase;
class YCQLServerExternalInterface;
}

namespace tserver {
class PgYCQLStatementStatsRequestPB;
class PgYCQLStatementStatsResponsePB;

using PgConfigReloader = std::function<Status(void)>;

// Default role for internal pg connections (yb-tserver-key auth). Mirrors
// pgwrapper::PGConnSettings::kDefaultUser, duplicated here so this widely included
// header need not pull in the heavyweight libpq_utils.h.
inline constexpr std::string_view kDefaultInternalPgUser = "postgres";

class TabletServerIf : public LocalTabletServer {
 public:
  virtual ~TabletServerIf() {}

  virtual TSTabletManager* tablet_manager() const = 0;
  virtual TabletPeerLookupIf* tablet_peer_lookup() = 0;
  virtual TSLocalLockManagerPtr ts_local_lock_manager() const = 0;
#ifdef __linux__
  virtual TServerCgroupManager* cgroup_manager() const = 0;
#endif

  virtual server::Clock* Clock() = 0;
  virtual rpc::Publisher* GetPublisher() = 0;

  // use_cache: on the master implementation, when true and the heartbeat catalog version cache
  // is enabled, read from the cache instead of disk. Stale-tolerant callers (Read RPCs) can opt
  // in for the fast path; callers that need authoritative versions (e.g. WaitForYsqlBackends
  // catalog version) must leave it false. Tserver implementations ignore this parameter and
  // always read their local shared-memory view.
  virtual void get_ysql_catalog_version(uint64_t* current_version,
                                        uint64_t* last_breaking_version,
                                        bool use_cache = false) const = 0;
  virtual void get_ysql_db_catalog_version(uint32_t db_oid,
                                           uint64_t* current_version,
                                           uint64_t* last_breaking_version,
                                           bool use_cache = false) const = 0;

  virtual Status get_ysql_db_oid_to_cat_version_info_map(
      const tserver::GetTserverCatalogVersionInfoRequestPB& req,
      tserver::GetTserverCatalogVersionInfoResponsePB *resp) const = 0;

  virtual Status GetTserverCatalogMessageLists(
      const tserver::GetTserverCatalogMessageListsRequestPB& req,
      tserver::GetTserverCatalogMessageListsResponsePB *resp) const = 0;

  virtual Status SetTserverCatalogMessageList(
      uint32_t db_oid, bool is_breaking_change, uint64_t new_catalog_version,
      const std::optional<std::string>& message_list) = 0;

  // Records that this node now has a cached sys table prefetch for db_oid at catalog_version, so
  // that a backend starting up can read the catalog at that version locally instead of fetching it
  // from the master leader. Ignored for a database this node has no catalog version slot for, and
  // never moves the recorded version backwards.
  virtual void SetYsqlDbLastPrefetchedCatalogVersion(uint32_t db_oid, uint64_t catalog_version) = 0;

  // Asynchronously triggers an internal superuser PG connection that rebuilds the relcache init
  // file for `req.database_name()`. The callback is invoked once the operation finishes (or fails)
  // with the final Status. Implementations must not block the caller's thread waiting for the
  // result; multiple concurrent callers for the same database share a single underlying
  // operation and each receives its own callback invocation.
  virtual void TriggerRelcacheInitConnection(
      const tserver::TriggerRelcacheInitConnectionRequestPB& req,
      StdStatusCallback callback) = 0;

  virtual const scoped_refptr<MetricEntity>& MetricEnt() const = 0;

  virtual client::TransactionPool& TransactionPool() = 0;

  virtual const std::shared_future<client::YBClient*>& client_future() const = 0;

  virtual ConcurrentPointerReference<TServerSharedData> SharedObject() = 0;

  virtual docdb::ObjectLockSharedStateManager* ObjectLockSharedStateManager() const = 0;

  virtual Status GetLiveTServers(
      std::vector<master::TSInformationPB> *live_tservers) const = 0;

  // Returns connection info of all live tservers available at this server.
  virtual Result<std::vector<client::internal::RemoteTabletServerPtr>>
      GetRemoteTabletServers() const = 0;

  // Returns connection info for the passed in 'ts_uuids', if available. If unavailable,
  // returns a bad status.
  virtual Result<std::vector<client::internal::RemoteTabletServerPtr>>
      GetRemoteTabletServers(const std::unordered_set<std::string>& ts_uuids) const = 0;

  virtual const std::shared_ptr<MemTracker>& mem_tracker() const = 0;

  virtual void SetPublisher(rpc::Publisher service) = 0;

  virtual void RegisterCertificateReloader(CertificateReloader reloader) = 0;

  client::YBClient* client() const {
    return client_future().get();
  }

  virtual void SetCQLServer(yb::server::RpcAndWebServerBase* server,
      server::YCQLServerExternalInterface* cql_server_if) = 0;

  virtual rpc::Messenger* GetMessenger(ash::Component component) const = 0;

  virtual std::shared_ptr<cdc::CDCServiceImpl> GetCDCService() const = 0;

  virtual void ClearAllMetaCachesOnServer() = 0;

  virtual Status ClearMetacache(const std::string& namespace_id) = 0;

  virtual Status ClearYCQLMetaDataCache() = 0;

  virtual Status YCQLStatementStats(const tserver::PgYCQLStatementStatsRequestPB& req,
    tserver::PgYCQLStatementStatsResponsePB* resp) const = 0;

  virtual Result<std::vector<tablet::TabletStatusPB>> GetLocalTabletsMetadata() const = 0;
  virtual Result<std::vector<TserverMetricsInfoPB>> GetMetrics() const = 0;

  // Replaces the set of table IDs whose table-level metrics are exported by scrapes that opt into
  // active-table filtering. list_version is the caller's version of the list, zero if none.
  virtual Status SetActiveTableIdsForMetrics(
      std::unordered_set<std::string> table_ids, uint32_t list_version) = 0;

  virtual Result<pgwrapper::PGConn> CreateInternalPGConn(
      const std::string& database_name, std::string_view user = kDefaultInternalPgUser,
      bool simple_query_protocol = false,
      const std::optional<CoarseTimePoint>& deadline = std::nullopt,
      std::string_view yb_internal_conn_kind = {}) = 0;

  virtual Result<tserver::PgTxnSnapshot> GetLocalPgTxnSnapshot(
      const PgTxnSnapshotLocalId& snapshot_id) = 0;

  virtual bool SkipCatalogVersionChecks() { return false; }

  virtual bool IsXClusterAutomaticModeTarget(const NamespaceId& namespace_id) const {
    return false;
  }

  virtual const std::string& permanent_uuid() const = 0;

  virtual Result<std::string> GetUniverseUuid() const = 0;

  virtual void SetYsqlDBCatalogVersions(
      const tserver::DBCatalogVersionDataPB& db_catalog_version_data) = 0;

  virtual void SetYsqlDBCatalogVersionsWithInvalMessages(
      const tserver::DBCatalogVersionDataPB& db_catalog_version_data,
      const tserver::DBCatalogInvalMessagesDataPB& db_catalog_inval_messages_data) = 0;

  virtual void ResetCatalogVersionsFingerprint() = 0;

  virtual Result<YSQLLeaseInfo> GetYSQLLeaseInfo() const = 0;

  virtual Status RestartPG() const = 0;

  virtual Status KillPg() const = 0;

  virtual std::optional<docdb::ObjectLockSharedStateHolder> AllocateObjectLockSharedState() const
      = 0;

  virtual ConnectivityStateResponsePB ConnectivityState() = 0;

  virtual ReplicationInfoPB GetClusterReplicationInfo() const = 0;

  virtual int32_t cluster_config_version() const = 0;

  // Whether the master has reported this tserver as leader blacklisted with all of its leaders
  // drained, i.e. about to be taken down. Only a yb-tserver can be; the master's embedded tserver
  // never is.
  virtual bool leader_blacklisted_and_drained() const { return false; }
};

} // namespace tserver
} // namespace yb
