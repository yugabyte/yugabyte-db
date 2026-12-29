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

#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include "yb/client/client_fwd.h"

#include "yb/common/hybrid_time.h"
#include "yb/common/pg_types.h"

#include "yb/gutil/ref_counted.h"

#include "yb/rpc/rpc_fwd.h"

#include "yb/server/server_base_options.h"

#include "yb/tserver/pg_cache_util.h"
#include "yb/tserver/pg_client.service.h"
#include "yb/tserver/pg_txn_snapshot_manager.h"

#include "yb/util/monotime.h"

namespace yb {

class MemTracker;

namespace tserver {

class PgClientServiceMockImpl;
class PgMutationCounter;
class TserverXClusterContextIf;

// Forwards call to corresponding PgClientSession sync method (see PG_CLIENT_SESSION_METHODS).
#define YB_PG_CLIENT_METHODS \
    (ActiveSessionHistory) \
    (AlterDatabase) \
    (AlterPublicationModifyTables) \
    (AlterTable) \
    (StartTableBackfill) \
    (CancelTransaction) \
    (CheckIfPitrActive) \
    (CreateDatabase) \
    (CreateReplicationSlot) \
    (CreateSequencesDataTable) \
    (CreateTable) \
    (CreateTablegroup) \
    (DropDatabase) \
    (DropReplicationSlot) \
    (DropTable) \
    (DropTablegroup) \
    (FetchData) \
    (GetActiveTransactionList) \
    (GetCatalogMasterVersion) \
    (GetDatabaseInfo) \
    (GetIndexBackfillProgress) \
    (GetLockStatus) \
    (GetReplicationSlot) \
    (GetTableDiskSize) \
    (GetTablePartitionList) \
    (GetTserverCatalogMessageLists) \
    (SetTserverCatalogMessageList) \
    (GetTserverCatalogVersionInfo) \
    (GetXClusterRole) \
    (Heartbeat) \
    (IsInitDbDone) \
    (IsObjectPartOfXRepl) \
    (IsNamespacePartOfCDCSDK) \
    (ListClones) \
    (QueryAutoAnalyze) \
    (ResetAutoAnalyzeMutationCounters) \
    (ListLiveTabletServers) \
    (ListSlotEntries) \
    (ListReplicationSlots) \
    (RemoteExec) \
    (ReserveOids) \
    (GetNewObjectId) \
    (RollbackToSubTransaction) \
    (RestartTransactionForRetry) \
    (ServersMetrics) \
    (TabletsMetadata) \
    (GetTabletForKey) \
    (TabletServerCount) \
    (TruncateTable) \
    (ValidatePlacement) \
    (WaitForBackendsCatalogVersion) \
    (YCQLStatementStats) \
    (CronSetLastMinute) \
    (CronGetLastMinute) \
    (AcquireAdvisoryLock) \
    (ReleaseAdvisoryLock) \
    (ExportTxnSnapshot) \
    (ImportTxnSnapshot) \
    (ClearExportedTxnSnapshots) \
    (GetYbSystemTableInfo) \
    (ReleaseSessionObjectLock) \
    /**/

#define YB_PG_CLIENT_LW_METHODS \
    (DeleteDBSequences) \
    (DeleteSequenceTuple) \
    (FetchSequenceTuple) \
    (InsertSequenceTuple) \
    (ReadSequenceTuple) \
    (UpdateSequenceTuple) \
    /**/

#define YB_PG_CLIENT_TRIVIAL_METHODS \
    (PollVectorIndexReady) \
    /**/

#define YB_PG_CLIENT_METHOD_ARG(prefix, method, type) \
    BOOST_PP_CAT(BOOST_PP_CAT(BOOST_PP_CAT(BOOST_PP_CAT(\
        BOOST_PP_APPLY(prefix), Pg), method), type), PB)

// Forwards call to corresponding PgClientSession async method (see
// PG_CLIENT_SESSION_ASYNC_METHODS).
#define YB_PG_CLIENT_ASYNC_METHODS \
    (BackfillIndex) \
    (FinishTransaction) \
    (IsDatabaseColocated) \
    (OpenTable) \
    (TriggerRelcacheInitConnection) \
    /**/

#define YB_PG_CLIENT_ASYNC_LW_METHODS \
    (AcquireObjectLock) \
    (GetTableKeyRanges) \
    (WaitForLockersMultiple) \
    /**/

class PgClientServiceImpl : public PgClientServiceIf {
 public:
  explicit PgClientServiceImpl(
      std::reference_wrapper<const TabletServerIf> tablet_server,
      const std::shared_future<client::YBClient*>& client_future,
      const scoped_refptr<ClockBase>& clock,
      TransactionManagerProvider transaction_manager_provider,
      TransactionPoolProvider transaction_pool_provider,
      const std::shared_ptr<MemTracker>& parent_mem_tracker,
      const scoped_refptr<MetricEntity>& entity, rpc::Messenger* messenger,
      const std::string& permanent_uuid, const server::ServerBaseOptions& tablet_server_opts,
      const TserverXClusterContextIf* xcluster_context = nullptr,
      PgMutationCounter* pg_node_level_mutation_counter = nullptr);

  ~PgClientServiceImpl();

  void Perform(
      const PgPerformRequestMsg* req, PgPerformResponseMsg* resp,
      rpc::RpcContext context) override;

  void InvalidateTableCache(const std::optional<PgTableCacheInvalidationFilter>& filter);

  // Advance the per-database sequence-cache epoch.
  void BumpDatabaseSequenceCacheEpoch(PgOid db_oid);

  Result<PgTxnSnapshot> GetLocalPgTxnSnapshot(const PgTxnSnapshotLocalId& snapshot_id);

  // Runs PgClientSession::CheckSessionTxnNotAborted on the session with this id. An unknown
  // session passes.
  Status CheckSessionTxnNotAborted(uint64_t session_id);

  // Returns the current per-database read-time pins registered by local PG sessions,
  // map[db_oid] -> read_time.
  // The pin for a database is the oldest read time any live local transaction may still need,
  // any history below it must be retained.
  // Intended to be exported to the master in the tserver heartbeat.
  std::unordered_map<PgOid, HybridTime> GetDatabasePins();

  size_t TEST_SessionsCount();

  // The database recorded by the session of the backend with the given pid: kInvalidOid if the
  // session has recorded none yet, nullopt if no session belongs to that pid.
  std::optional<PgOid> TEST_SessionDatabaseOid(pid_t pid);

  // Cumulative number of worker threads ever created by the shared memory exchange thread pool.
  // Used to verify that the pool reuses threads across postgres connections.
  size_t TEST_ExchangeThreadPoolWorkersCreated();

  // Allows shared-memory RPCs to consult the same mock registry as the network path.
  // Non-owning. The mock must outlive this service.
  void TEST_SetMockService(PgClientServiceMockImpl* mock);

  PgTableCache& TEST_TableCache();

  void Shutdown() override;

#define YB_PG_CLIENT_METHOD_DECLARE(r, data, method) \
  void method( \
      const YB_PG_CLIENT_METHOD_ARG(data, method, Request)* req, \
      YB_PG_CLIENT_METHOD_ARG(data, method, Response)* resp, \
      rpc::RpcContext context) override;

#define YB_PG_CLIENT_TRIVIAL_METHOD_DECLARE(r, data, method) \
  Result<YB_PG_CLIENT_METHOD_ARG(data, method, Response)> method( \
      const YB_PG_CLIENT_METHOD_ARG(data, method, Request)& req, \
      CoarseTimePoint deadline) override;

  BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_METHOD_DECLARE, BOOST_PP_NIL, YB_PG_CLIENT_METHODS);
  BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_METHOD_DECLARE, BOOST_PP_NIL, YB_PG_CLIENT_ASYNC_METHODS);
  BOOST_PP_SEQ_FOR_EACH(
      YB_PG_CLIENT_METHOD_DECLARE, (LW), YB_PG_CLIENT_LW_METHODS);
  BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_METHOD_DECLARE, (LW), YB_PG_CLIENT_ASYNC_LW_METHODS);

  BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_TRIVIAL_METHOD_DECLARE, ~, YB_PG_CLIENT_TRIVIAL_METHODS);

 private:
  class Impl;

  std::unique_ptr<Impl> impl_;
};

#define YB_PG_CLIENT_MOCKABLE_METHODS \
    YB_PG_CLIENT_METHODS \
    YB_PG_CLIENT_ASYNC_METHODS \
    /**/

#define YB_PG_CLIENT_MOCKABLE_LW_METHODS \
    (Perform) \
    YB_PG_CLIENT_LW_METHODS \
    YB_PG_CLIENT_ASYNC_LW_METHODS \
    /**/

// "After" mocks are only wired for Perform and AcquireObjectLock methods currently.
#define YB_PG_CLIENT_AFTER_MOCKABLE_LW_METHODS \
    (Perform) \
    (AcquireObjectLock) \
    /**/

// Context passed to PgClientService mock callbacks.
// Network RPCs populate `rpc`. Shared-memory mocks populate only `deadline`.
struct PgClientMockCallContext {
  CoarseTimePoint deadline = CoarseTimePoint::max();
  rpc::RpcContext* rpc = nullptr;

  CoarseTimePoint GetClientDeadline() const;
  void CloseConnection();
};

// PgClientServiceMockImpl implements the PgClientService interface to allow for mocking of tserver
// responses in MiniCluster tests. This implementation defaults to forwarding calls to
// PgClientServiceImpl if a suitable mock is not available. Usage of this implementation can be
// toggled via the test tserver gflag 'FLAGS_TEST_enable_pg_client_mock'.
class PgClientServiceMockImpl : public PgClientServiceIf {
 public:
  using Functor = std::function<Status(const void*, void*, PgClientMockCallContext*)>;
  using SharedFunctor = std::shared_ptr<Functor>;

  PgClientServiceMockImpl(const scoped_refptr<MetricEntity>& entity, PgClientServiceIf* impl);

  class Handle {
    explicit Handle(SharedFunctor&& mock) : mock_(std::move(mock)) {}
    SharedFunctor mock_;

    friend class PgClientServiceMockImpl;
  };

#define YB_PG_CLIENT_MOCK_METHOD_SETTER_DECLARE(r, data, method) \
  [[nodiscard]] Handle BOOST_PP_CAT(Mock, method)( \
      const std::function<Status( \
          const YB_PG_CLIENT_METHOD_ARG(data, method, Request)*, \
          YB_PG_CLIENT_METHOD_ARG(data, method, Response)*, PgClientMockCallContext*)>& mock);

  BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_METHOD_DECLARE, BOOST_PP_NIL, YB_PG_CLIENT_MOCKABLE_METHODS);
  BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_METHOD_DECLARE, (LW), YB_PG_CLIENT_MOCKABLE_LW_METHODS);
  BOOST_PP_SEQ_FOR_EACH(
      YB_PG_CLIENT_MOCK_METHOD_SETTER_DECLARE, BOOST_PP_NIL, YB_PG_CLIENT_MOCKABLE_METHODS);
  BOOST_PP_SEQ_FOR_EACH(
      YB_PG_CLIENT_MOCK_METHOD_SETTER_DECLARE, (LW), YB_PG_CLIENT_MOCKABLE_LW_METHODS);

#define YB_PG_CLIENT_MOCK_BEFORE_SETTER_DECLARE(r, data, method) \
  [[nodiscard]] Handle BOOST_PP_CAT(BOOST_PP_CAT(Mock, method), Before)( \
      const std::function<Status( \
          const YB_PG_CLIENT_METHOD_ARG(data, method, Request)*, \
          YB_PG_CLIENT_METHOD_ARG(data, method, Response)*, PgClientMockCallContext*)>& before);

  BOOST_PP_SEQ_FOR_EACH(
      YB_PG_CLIENT_MOCK_BEFORE_SETTER_DECLARE, BOOST_PP_NIL, YB_PG_CLIENT_MOCKABLE_METHODS);
  BOOST_PP_SEQ_FOR_EACH(
      YB_PG_CLIENT_MOCK_BEFORE_SETTER_DECLARE, (LW), YB_PG_CLIENT_MOCKABLE_LW_METHODS);

  // "After" mocks run after the real method work completes and before the response is sent.
  // Only Perform and AcquireObjectLock are supported.
#define YB_PG_CLIENT_MOCK_AFTER_SETTER_DECLARE(r, data, method) \
  [[nodiscard]] Handle BOOST_PP_CAT(BOOST_PP_CAT(Mock, method), After)( \
      const std::function<Status( \
          const YB_PG_CLIENT_METHOD_ARG(data, method, Request)*, \
          YB_PG_CLIENT_METHOD_ARG(data, method, Response)*, PgClientMockCallContext*)>& after);

  BOOST_PP_SEQ_FOR_EACH(
      YB_PG_CLIENT_MOCK_AFTER_SETTER_DECLARE, (LW), YB_PG_CLIENT_AFTER_MOCKABLE_LW_METHODS);

  Result<PgPollVectorIndexReadyResponsePB> PollVectorIndexReady(
      const PgPollVectorIndexReadyRequestPB& req, CoarseTimePoint deadline) override {
    return STATUS(NotSupported, "Mocking PollVectorIndexReady is not supported");
  }

  void UnsetMock(const std::string& method);

  // Returns true if a mock handled the call, false if no mock is registered.
  Result<bool> DispatchMock(
      const std::string& method, const void* req, void* resp, PgClientMockCallContext* context);

 private:
  PgClientServiceIf* impl_;
  std::unordered_map<std::string, SharedFunctor::weak_type> mocks_;
  rw_spinlock mutex_;

  Handle SetMock(const std::string& method, SharedFunctor&& mock);
};

struct PgClientServiceHolder {
  template <class... Args>
  explicit PgClientServiceHolder(Args&&... args) : impl(std::forward<Args>(args)...) {}

  std::optional<PgClientServiceMockImpl> mock;
  PgClientServiceImpl impl;
};

}  // namespace tserver
}  // namespace yb
