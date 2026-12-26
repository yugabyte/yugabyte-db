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

#include <sys/types.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <utility>

#include <boost/preprocessor/punctuation/remove_parens.hpp>
#include <boost/preprocessor/seq/for_each.hpp>

#include "yb/ash/wait_state.h"

#include "yb/client/client_fwd.h"

#include "yb/common/consistent_read_point.h"
#include "yb/common/pg_types.h"
#include "yb/common/read_hybrid_time.h"
#include "yb/common/transaction.h"

#include "yb/docdb/object_lock_shared_fwd.h"

#include "yb/gutil/ref_counted.h"

#include "yb/rpc/rpc_fwd.h"

#include "yb/tserver/pg_client.fwd.h"
#include "yb/tserver/pg_client_service.h"
#include "yb/tserver/tserver_fwd.h"
#include "yb/tserver/tserver_shared_mem.h"

#include "yb/util/lw_function.h"
#include "yb/util/metrics.h"
#include "yb/util/result.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/trace.h"

namespace yb {

class WriteBuffer;

namespace tserver {

class PgSessionGuard;
class PgSessionQueue;
class PgSessionTurn;
template <class T>
class PgSessionAwaitable;

#define PG_CLIENT_SESSION_METHODS \
    (AlterDatabase) \
    (AlterPublicationModifyTables) \
    (AlterTable) \
    (StartTableBackfill) \
    (CreateDatabase) \
    (CreateReplicationSlot) \
    (CreateTable) \
    (CreateTablegroup) \
    (DropDatabase) \
    (DropReplicationSlot) \
    (DropTable) \
    (DropTablegroup) \
    (FetchData) \
    (RollbackToSubTransaction) \
    (RestartTransactionForRetry) \
    (RunSessionCommands) \
    (TruncateTable) \
    (WaitForBackendsCatalogVersion) \
    (AcquireAdvisoryLock) \
    (ReleaseAdvisoryLock) \
    (ReleaseSessionObjectLock) \
    /**/

#define PG_CLIENT_SESSION_LW_METHODS \
    (DeleteDBSequences) \
    (DeleteSequenceTuple) \
    (FetchSequenceTuple) \
    (InsertSequenceTuple) \
    (ReadSequenceTuple) \
    (UpdateSequenceTuple) \
    /**/

// These methods may respond with Status::OK() and continue async processing (including network
// operations). In this case it is their responsibility to fill response and call
// context.RespondSuccess asynchronously.
// If such method responds with error Status, it will be handled by the upper layer that will fill
// response with error status and call context.RespondSuccess.
#define PG_CLIENT_SESSION_ASYNC_METHODS \
    (BackfillIndex) \
    (FinishTransaction) \
    /**/

#define PG_CLIENT_SESSION_ASYNC_LW_METHODS \
    (AcquireObjectLock) \
    (GetTableKeyRanges) \
    (WaitForLockersMultiple) \
    /**/

YB_STRONGLY_TYPED_BOOL(IsDDL);

struct PgClientSessionMetrics {
  explicit PgClientSessionMetrics(MetricEntity* metric_entity);

  EventStatsPtr exchange_response_size;
  EventStatsPtr vector_index_fetch_us;
  EventStatsPtr vector_index_collect_us;
  EventStatsPtr vector_index_reduce_us;
  EventStatsPtr vector_index_partitions_queried;
};

struct PgClientSessionDbHistoryRetentionPin {
  PgOid db_oid = kPgInvalidOid;
  HybridTime read_time;
  pid_t pid = -1;
};

struct PgClientSessionContext {
  // xcluster_context is nullptr on master.
  const TserverXClusterContextIf* xcluster_context;
  YsqlAdvisoryLocksTable& advisory_locks_table;
  PgMutationCounter* pg_node_level_mutation_counter;
  const scoped_refptr<ClockBase>& clock;
  PgTableCache& table_cache;
  PgResponseCache& response_cache;
  PgSequenceCache& sequence_cache;
  PgSharedMemoryPool& shared_mem_pool;
  PgClientSessionMetrics metrics;
  const std::string& instance_uuid;
  docdb::ObjectLockOwnerRegistry* lock_owner_registry;
  const TransactionManagerProvider transaction_manager_provider;
  const TabletServerIf& tablet_server;
#ifdef __linux__
  TServerCgroupManager* cgroup_manager;
#endif
  // Set only when FLAGS_TEST_enable_pg_client_mock is on.
  PgClientServiceMockImpl* TEST_mock_service = nullptr;
};

using RequestProcessingPreconditionWaiter =
    LWFunction<Status(const ::yb::tserver::LWPgRequestSequenceNumPB&, CoarseTimePoint)>;

class PgClientSession final {
 private:
  using SharedThisSource = std::shared_ptr<void>;

 public:
  class Impl;
  using TransactionBuilder = std::function<client::YBTransactionPtr(
      IsDDL, TransactionFullLocality, CoarseTimePoint, client::ForceCreateTransaction)>;

  PgClientSession(
      SharedThisSource shared_this_source, rpc::Scheduler& scheduler,
      TransactionBuilder&& transaction_builder, client::YBClient& client,
      std::reference_wrapper<const PgClientSessionContext> context,
      uint64_t id, pid_t pid, uint64_t lease_epoch,
      tserver::TSLocalLockManagerPtr ts_local_lock_manager,
      std::optional<docdb::ObjectLockSharedStateHolder> object_lock_shared_state);
  ~PgClientSession();

  uint64_t id() const;
  pid_t pid() const;

  // The database recorded for the session's backend; kInvalidOid if none yet.
  PgOid TEST_database_oid() const;

  struct SharedDataDescriptor {
    PgSessionObjectLockData& object_lock;
    std::atomic<uint64_t>& oldest_read_point_serial_no;
  };

  void SetupSharedData(const SharedDataDescriptor& descriptor);

  void Perform(
      LWPgPerformRequestPB& req, LWPgPerformResponsePB& resp, rpc::RpcContext&& context,
      const PgTablesQueryResult& tables);

  void ProcessSharedRequest(
      size_t size, SharedExchange* exchange,
      const RequestProcessingPreconditionWaiter& precondition_waiter);

  // Used instead of Perform, AcquireObjectLock, FinishTransaction and ProcessSharedRequest when the
  // session belongs to a worker, see pg_session_worker.h. They do not block, and need no guard.
  void SetQueue(PgSessionQueue& queue);
  void RunPerform(
      LWPgPerformRequestPB& req, LWPgPerformResponsePB& resp, rpc::RpcContext&& context);
  void RunAcquireObjectLock(
      const LWPgAcquireObjectLockRequestPB& req, LWPgAcquireObjectLockResponsePB* resp,
      rpc::RpcContext&& context);
  void RunFinishTransaction(
      const PgFinishTransactionRequestPB& req, PgFinishTransactionResponsePB* resp,
      rpc::RpcContext&& context);
  // The functions below should be called by the worker of the session.
  // Gives a request that is not one of the above its turn, and does what its session step says.
  PgSessionAwaitable<Result<PgSessionTurn>> StartRequest(
      const PgPerformOptionsPB& options, CoarseTimePoint deadline, ash::WaitStateInfoPtr wait_state,
      TracePtr trace);
  PgSessionAwaitable<Result<PgSessionTurn>> StartRollback(
      const PgPerformOptionsPB& options, CoarseTimePoint deadline, ash::WaitStateInfoPtr wait_state,
      TracePtr trace);
  PgSessionAwaitable<Result<PgSessionTurn>> StartRequest(
      const PgSessionStepPB& step, CoarseTimePoint deadline, ash::WaitStateInfoPtr wait_state,
      TracePtr trace);
  PgSessionAwaitable<Result<PgSessionTurn>> StartRequest(
      const LWPgPerformOptionsPB& options, CoarseTimePoint deadline,
      ash::WaitStateInfoPtr wait_state, TracePtr trace);
  void RunSharedRequest(size_t size, SharedExchange* exchange);

  size_t SaveData(const RefCntBuffer& buffer, WriteBuffer&& sidecars);

  std::pair<uint64_t, std::byte*> ObtainBigSharedMemorySegment(size_t size);

  void StartShutdown(bool pg_service_shutting_down);
  bool ReadyToShutdown() const;
  void CompleteShutdown();

  // Returns the read-time pin this session currently contributes to its database's history
  // retention pin.
  // Safe to call from another thread without holding the session lock.
  PgClientSessionDbHistoryRetentionPin GetDbHistoryRetentionPin() const;

  // If PG has not published a non-zero oldest-read-point serial, clear the pin and
  // return true. Otherwise leave the pin alone and return false.
  bool ClearNonPublishedOldestReadPointSerial();

  void ClearReadTimePin();

  // Map the PG-published SHMEM oldest read-point serial to a HybridTime pin. Caller must hold the
  // session lock (Perform always calls this; heartbeat uses try_lock).
  void RefreshHistoryRetentionPinFromSharedMemory();

  Result<ReadHybridTime> GetTxnSnapshotReadTime(
      const PgPerformOptionsPB& options, CoarseTimePoint deadline);

  Status SetTxnSnapshotReadTime(const PgPerformOptionsPB& options, CoarseTimePoint deadline);

  #define PG_CLIENT_SESSION_METHOD_DECLARE_IMPL(ret, context, prefix, method) \
    ret method( \
        const YB_PG_CLIENT_METHOD_ARG(prefix, method, Request)& req, \
        YB_PG_CLIENT_METHOD_ARG(prefix, method, Response)* resp, \
        BOOST_PP_REMOVE_PARENS context);

  #define PG_CLIENT_SESSION_METHOD_DECLARE(r, data_tuple, method) \
    PG_CLIENT_SESSION_METHOD_DECLARE_IMPL( \
        BOOST_PP_TUPLE_ELEM(3, 0, data_tuple), (BOOST_PP_TUPLE_ELEM(3, 1, data_tuple)), \
        BOOST_PP_TUPLE_ELEM(3, 2, data_tuple), method)

  BOOST_PP_SEQ_FOR_EACH(
        PG_CLIENT_SESSION_METHOD_DECLARE, (Status, (rpc::RpcContext*), BOOST_PP_NIL),
        PG_CLIENT_SESSION_METHODS);
  BOOST_PP_SEQ_FOR_EACH(
        PG_CLIENT_SESSION_METHOD_DECLARE, (Status, (rpc::RpcContext*), (LW)),
        PG_CLIENT_SESSION_LW_METHODS);
  BOOST_PP_SEQ_FOR_EACH(
        PG_CLIENT_SESSION_METHOD_DECLARE,
        (void, (rpc::RpcContext&&, PgSessionGuard&), BOOST_PP_NIL),
        PG_CLIENT_SESSION_ASYNC_METHODS);
BOOST_PP_SEQ_FOR_EACH(
        PG_CLIENT_SESSION_METHOD_DECLARE,
        (void, (rpc::RpcContext&&, PgSessionGuard&), (LW)), PG_CLIENT_SESSION_ASYNC_LW_METHODS);

  #undef PG_CLIENT_SESSION_METHOD_DECLARE
  #undef PG_CLIENT_SESSION_METHOD_DECLARE_IMPL

 private:
  std::unique_ptr<Impl> impl_;
};

void PreparePgTablesQuery(
    const PgPerformRequestMsg& req, boost::container::small_vector_base<TableId>& table_ids);

} // namespace tserver
} // namespace yb
