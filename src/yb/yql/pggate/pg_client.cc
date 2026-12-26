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

#include "yb/yql/pggate/pg_client.h"

#include <chrono>
#include <concepts>
#include <mutex>

#include "opentelemetry/nostd/shared_ptr.h"
#include "opentelemetry/trace/span.h"

#include "yb/ash/rpc_wait_state.h"

#include "yb/cdc/cdc_service.proxy.h"
#include "yb/client/client-internal.h"
#include "yb/client/session.h"
#include "yb/client/table.h"
#include "yb/client/table_info.h"
#include "yb/client/tablet_server.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/wire_protocol.h"
#include "yb/common/common_net.pb.h"

#include "yb/docdb/object_lock_shared_state.h"

#include "yb/gutil/casts.h"

#include "yb/rpc/call_data.h"
#include "yb/rpc/outbound_call.h"
#include "yb/rpc/poller.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/serialization.h"

#include "yb/tserver/pg_client.messages.h"
#include "yb/tserver/pg_client.pb.h"
#include "yb/tserver/pg_client.proxy.h"
#include "yb/tserver/pg_shared_mem_trace.h"
#include "yb/tserver/tserver_shared_mem.h"

#include "yb/util/dist_trace.h"
#include "yb/util/flag_validators.h"
#include "yb/util/logging.h"
#include "yb/util/result.h"
#include "yb/util/scope_exit.h"
#include "yb/util/shared_mem.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"

#include "yb/yql/pggate/pg_op.h"
#include "yb/yql/pggate/pg_session_commands.h"
#include "yb/yql/pggate/pg_shared_mem.h"
#include "yb/yql/pggate/pg_tabledesc.h"
#include "yb/yql/pggate/pggate_flags.h"
#include "yb/yql/pggate/util/ybc_guc.h"
#include "yb/yql/pggate/ybc_pggate.h"

DECLARE_bool(enable_object_lock_fastpath);
DECLARE_bool(pg_client_session_use_workers);
DECLARE_int32(yb_client_admin_operation_timeout_sec);
DECLARE_uint32(ddl_verification_timeout_multiplier);

DEFINE_UNKNOWN_uint64(pg_client_heartbeat_interval_ms, 10000,
    "Pg client heartbeat interval in ms. Needs to be greater than 1000ms.");
DEFINE_validator(pg_client_heartbeat_interval_ms, FLAG_GT_VALUE_VALIDATOR(1000));

DEFINE_NON_RUNTIME_int32(pg_client_extra_timeout_ms, 2000,
   "Adding this value to RPC call timeout, so postgres could detect timeout by it's own mechanism "
   "and report it.");

DEFINE_RUNTIME_int32(remote_pg_query_execution_rpc_timeout_ms, 15000,
    "Timeout for RPCs of remote PG queries from PG to remote tserver "
    "in milliseconds.");
TAG_FLAG(remote_pg_query_execution_rpc_timeout_ms, advanced);

DEFINE_test_flag(bool, emulate_op_lost_on_write, false,
    "Emulate lost of operation with serial_no by incrementing counter twice.");

DECLARE_bool(TEST_index_read_multiple_partitions);
DECLARE_bool(TEST_ash_fetch_wait_states_for_raft_log);
DECLARE_bool(TEST_ash_fetch_wait_states_for_rocksdb_flush_and_compaction);
DECLARE_bool(TEST_export_wait_state_names);
DECLARE_int32(ysql_yb_ash_sample_size);
DECLARE_bool(ysql_yb_enable_consistent_replication_from_hash_range);
DECLARE_bool(ysql_yb_enable_implicit_dynamic_tables_logical_replication);
DECLARE_bool(enable_table_rewrite_for_cdcsdk_table);

extern int yb_locks_min_txn_age;
extern int yb_locks_max_transactions;
extern int yb_locks_txn_locks_per_tablet;

using namespace std::literals;
using yb::tserver::PgClientServiceProxy;
using yb::cdc::CDCServiceProxy;
using yb::ash::PggateRPC;

namespace yb::pggate {

MonoDelta DefaultRpcTimeout() {
  return MonoDelta::FromMilliseconds(client::YsqlClientReadWriteTimeoutMs()) +
      MonoDelta::FromMilliseconds(FLAGS_pg_client_extra_timeout_ms);
}

namespace {
// The following two terms are used to express how long an operation can take to complete:
// - Timeout: the maximum duration of time that an operation is allowed to run for.
//            For example: '30s'. Timeouts are relative.
// - Deadline: the fixed point in time by which an operation must complete.
//            For example: '13450s since epoch'. Deadlines are absolute.
//
// Pggate encounters the following classes of timeouts/deadlines:
// 1. Global timeout/deadline (from postgres): GUCs such as 'statement_timeout',
//    'transaction_timeout' (PG 17+) represent a timeout for a group of RPCs. These timeouts are
//    expressed as deadlines in pggate. These deadlines are enforced by postgres' timer mechanism
//    since pggate does not know how many RPCs the given statement/query will generate.
// 2. RPC timeout (from pggate): This represents how long a specific RPC is allowed to take. If the
//    deadline for the RPC exceeds the global deadline, the RPC timeout is clamped to the global
//    deadline.
// 3. Operation timeout (from postgres): GUCs such as 'lock_timeout', 'deadlock_timeout' represent
//    timeouts for specific operations. Each RPC may be composed of multiple operations. While
//    global and RPC timeouts are client-side timeouts (ie. enforced by pggate::PgClient), operation
//    timeouts must be implemented on the server side (ie. enforced by the tservers). Consequently,
//    operation timeouts must be communicated to the server as part of the RPC.
//
// There exists another class of timeouts, which does not affect pggate:
// 4. Idle timeout (from postgres): GUCs such as 'idle_in_transaction_session_timeout',
//    'idle_session_timeout' represent how long a session can be idle. These timeouts are enforced
//    in postgres and are not propagated to pggate.
class PgTimeout {
 public:
  void SetPGTimeoutAsGlobalDeadline(int timeout_ms) {
    const MonoDelta adjusted_timeout =
        MonoDelta::FromMilliseconds(timeout_ms) +
        MonoDelta::FromMilliseconds(FLAGS_pg_client_extra_timeout_ms);

    global_deadline_ = CoarseMonoClock::now() + adjusted_timeout;
  }

  void ClearGlobalDeadline() {
    global_deadline_ = CoarseTimePoint();
  }

  void SetLockTimeout(int timeout_ms) {
    if (timeout_ms <= 0) {
      // TODO(kramanathan): When disabled by PG, evaluate whether the lock timeout should be set to
      // a default value.
      lock_timeout_ = GetDefaultRpcTimeout();
      return;
    }

    lock_timeout_ =
        MonoDelta::FromMilliseconds(timeout_ms) +
        MonoDelta::FromMilliseconds(FLAGS_pg_client_extra_timeout_ms);
  }

  // TODO: Lock timeouts are the only operation timeouts currently supported and are implemented as
  // both client-side (RPC timeout) and server-side timeouts (tserver RPC timeout). They instead
  // need to be a part of the RPC message (since each RPC may have multiple operations, each of
  // which may have its own timeout).
  template<typename T>
  std::pair<CoarseTimePoint, MonoDelta> GetDeadlineAndTimeoutForRPC(
      CoarseTimePoint rpc_deadline = CoarseTimePoint()) const {

    const auto now = CoarseMonoClock::now();
    const auto operation_timeout = GetOperationTimeout<T>();

    // Prioritize the minimum of RPC and global deadline, if supplied.
    auto deadline = MinDeadline(rpc_deadline, global_deadline_);

    // If an operation timeout is applicable, apply it to further clamp the deadline.
    if (operation_timeout.Initialized()) {
      deadline = MinDeadline(deadline, now + operation_timeout);
    }

    // If none of the timeouts/deadlines are applicable, set it to a default value.
    if (deadline == CoarseTimePoint()) {
      deadline = now + GetDefaultRpcTimeout();
    }

    // If an RPC is being scheduled while we're in the grace period, it is likely that the
    // statement timer has already fired in postgres. Therefore check for interrupts.
    if (global_deadline_ != CoarseTimePoint() &&
        (global_deadline_ - FLAGS_pg_client_extra_timeout_ms * 1ms) < now &&
        !CheckForPgInterrupts().ok()) [[unlikely]] {
        deadline = now;
    }

    return {deadline, deadline - now};
  }

 private:
  template<typename T>
  MonoDelta GetOperationTimeout() const {
    if constexpr (std::is_same_v<T, tserver::PgAcquireAdvisoryLockRequestPB> ||
                  std::is_same_v<T, tserver::LWPgAcquireObjectLockRequestPB>) {
      return lock_timeout_;
    }

    return MonoDelta();
  }

  static MonoDelta GetDefaultRpcTimeout() {
    return DefaultRpcTimeout();
  }

  const CoarseTimePoint& MinDeadline(const CoarseTimePoint& a, const CoarseTimePoint& b) const {
    if (a == CoarseTimePoint()) {
      return b;
    }
    if (b == CoarseTimePoint()) {
      return a;
    }

    return a < b ? a : b;
  }

  // The deadline representing statement timeout in postgres.
  // Unset if statement_timeout is set to 0 (ie. no timeout).
  // This deadline is not applicable to heartbeats.
  CoarseTimePoint global_deadline_;
  // The timeout representing lock_timeout in postgres.
  MonoDelta lock_timeout_;
};

constexpr int32_t kUnknownClusterConfigVersion = -1;

class BigSharedMemoryDescriptor {
 public:
  uint64_t id() const { return id_; }
  void* data() const { return region_.get_address(); }

  static Result<BigSharedMemoryDescriptor> Make(const std::string& instance_id, uint64_t id) {
    auto object = VERIFY_RESULT(InterprocessSharedMemoryObject::Open(
        tserver::MakeSharedMemoryBigSegmentName(instance_id, id)));
    return BigSharedMemoryDescriptor(id, std::move(object), VERIFY_RESULT(object.Map()));
  }

 private:
  BigSharedMemoryDescriptor(
      uint64_t id, InterprocessSharedMemoryObject&& object, InterprocessMappedRegion&& region)
      : id_(id), object_(std::move(object)), region_(std::move(region)) {
  }

  uint64_t id_;
  InterprocessSharedMemoryObject object_;
  InterprocessMappedRegion region_;
};

class FetchBigDataCallback {
 public:
  virtual void BigDataFetched(Result<rpc::CallData>* call_data) = 0;
  virtual ~FetchBigDataCallback() = default;
};

template <class Info>
Result<rpc::CallData> MakeFetchBigDataResult(const Info& info) {
  RETURN_NOT_OK(info.controller->status());
  RETURN_NOT_OK(ResponseStatus(*info.fetch_resp));
  auto sidecar = VERIFY_RESULT(info.controller->ExtractSidecar(info.fetch_resp->sidecar()));
  return rpc::CallData(std::move(sidecar));
}

class BigDataFetcher {
 public:
  virtual void FetchBigData(uint64_t data_id, FetchBigDataCallback* callback) = 0;
  virtual Result<Slice> FetchBigSharedMemory(uint64_t id, size_t size) = 0;
  // Marks whether a response stored in a big shared memory segment has been announced via the
  // exchange but not yet loaded and released. Used as a sanity check: the exchange must not be
  // reused for the next request while such a response is pending, otherwise the tserver could
  // reclaim the still-in-use segment.
  virtual void SetBigSharedMemoryResponsePending(bool pending) = 0;
  virtual ~BigDataFetcher() = default;
};

template <class T>
struct ResponseReadyTraits;

template <>
struct ResponseReadyTraits<bool> {
  static bool AllowNotReady() {
    return true;
  }

  static bool NotReady() {
    return false;
  }

  static bool FromStatus(const Status& status) {
    return true;
  }

  static bool FromSlice(Slice slice) {
    return true;
  }

  static bool FromBigCallData(rpc::CallData* big_call_data) {
    return true;
  }
};

template <>
struct ResponseReadyTraits<Result<rpc::CallData>> {
  using ResultType = Result<rpc::CallData>;

  static bool AllowNotReady() {
    return false;
  }

  static ResultType NotReady() {
    CHECK(false);
  }

  static ResultType FromStatus(const Status& status) {
    return status;
  }

  static ResultType FromSlice(Slice slice) {
    rpc::CallData call_data(slice.size());
    slice.CopyTo(call_data.data());
    return call_data;
  }

  static ResultType FromBigCallData(rpc::CallData* big_call_data) {
    return std::move(*big_call_data);
  }
};

std::string PrettyFunctionName(const char* name) {
  std::string result;
  for (const char* ch = name; *ch; ++ch) {
    if (!result.empty() && std::isupper(*ch)) {
      result += ' ';
    }
    result += *ch;
  }
  return result;
}

template <class Req>
std::string PrettyRequest(const char* name, const Req& req) {
  return PrettyFunctionName(name);
}

std::string PrettyRequest(const char* name, const tserver::PgCreateTableRequestPB& req) {
  return Format("'$0' table creation", req.table_name());
}

} // namespace

namespace pg_client::internal {

template <class Data>
ExchangeFuture<Data>::ExchangeFuture() = default;

template <class Data>
ExchangeFuture<Data>::ExchangeFuture(std::shared_ptr<Data> data) : data_(std::move(data)) {}

template <class Data>
ExchangeFuture<Data>::ExchangeFuture(ExchangeFuture&& rhs) noexcept : data_(std::move(rhs.data_)) {}

template <class Data>
ExchangeFuture<Data>& ExchangeFuture<Data>::operator=(ExchangeFuture&& rhs) noexcept {
  data_ = std::move(rhs.data_);
  return *this;
}

template <class Data>
bool ExchangeFuture<Data>::valid() const {
  return data_ != nullptr;
}

template <class Data>
void ExchangeFuture<Data>::wait() const {
  if (!value_) {
    value_ = MakeExchangeResult(*data_, data_->Complete());
    tserver::EndSharedMemSpan(&data_->otel_span, value_->status);
  }
}

template <class Data>
bool ExchangeFuture<Data>::ready() const {
  return data_->template ResponseReady<bool>();
}

template <class Data>
ExchangeFuture<Data>::Result ExchangeFuture<Data>::get() {
  wait();
  data_.reset();
  return *value_;
}

// True iff T has a generated TracingAttributes() (emitted only for (yb.rpc.trace)-tagged messages).
template <class T, class = void>
struct HasTracingAttributes : std::false_type {};
template <class T>
struct HasTracingAttributes<
    T, std::void_t<decltype(std::declval<const T&>().TracingAttributes())>> : std::true_type {};

template <class LWReqPB, class LWRespPB, class ResTp, tserver::PgSharedExchangeReqType ShExcReqType>
struct PgClientData : public FetchBigDataCallback {
  using RequestType = LWReqPB;
  using ResultType = ResTp;
  static constexpr tserver::PgSharedExchangeReqType kSharedExchangeRequestType = ShExcReqType;

  const LWReqPB& req;
  LWRespPB resp;
  rpc::RpcController controller;

  tserver::SharedExchange* exchange = nullptr;
  CoarseTimePoint deadline;
  BigDataFetcher* big_data_fetcher;

  std::promise<ResTp> promise;

  std::mutex exchange_mutex;
  std::condition_variable exchange_cond;
  std::optional<Result<Slice>> exchange_result GUARDED_BY(exchange_mutex);
  bool fetching_big_data GUARDED_BY(exchange_mutex) = false;
  rpc::CallData big_call_data GUARDED_BY(exchange_mutex);
  // Only the owning future accesses this span while starting or finishing the shared-memory
  // request. Exchange callbacks do not touch it, so it does not need exchange_mutex protection.
  opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> otel_span;

  PgClientData(const LWReqPB& req_, ThreadSafeArena* arena_) : req(req_), resp(arena_) {}

  void StartSharedMemorySpan() {
    if constexpr (HasTracingAttributes<LWReqPB>::value) {
      if (dist_trace::HasActiveContext()) {
        for (auto& p : req.TracingAttributes()) {
          dist_trace::AddPendingRpcStringAttr(std::move(p.first), std::move(p.second));
        }
      }
    }
    otel_span = dist_trace::StartClientSpan(
        tserver::GetSharedMemSpanName(kSharedExchangeRequestType));
    if (otel_span) {
      // Mirror the attributes the RPC outbound span carries (outbound_call.cc).
      otel_span->SetAttribute("rpc.system", "yb_shmem");
    }
  }

  void SetupExchange(
      tserver::SharedExchange* exchange_, BigDataFetcher* big_data_fetcher_,
      CoarseTimePoint deadline_) {
    exchange = exchange_;
    big_data_fetcher = big_data_fetcher_;
    deadline = deadline_;
  }

  bool BigDataReady() const REQUIRES(exchange_mutex) {
    return !big_call_data.empty() || !exchange_result->ok();
  }

  template <class Res>
  Res FetchBigSharedMemory(size_t encoded_id_and_size) {
    if constexpr (std::is_same_v<Res, bool>) {
      // The response is ready, but its load is deferred to the blocking fetch below. Mark the
      // segment as pending, so that reusing the exchange before the deferred load releases the
      // segment is caught as a sanity check.
      big_data_fetcher->SetBigSharedMemoryResponsePending(true);
      return true;
    } else {
      using Traits = ResponseReadyTraits<Res>;
      auto id = encoded_id_and_size >> tserver::kBigSharedMemoryIdShift;
      auto size = encoded_id_and_size & ((1ULL << tserver::kBigSharedMemoryIdShift) - 1);
      auto slice_res = big_data_fetcher->FetchBigSharedMemory(id, size);
      big_data_fetcher->SetBigSharedMemoryResponsePending(false);
      if (!slice_res) {
        return slice_res.status();
      }
      auto slice = *slice_res;
      auto& in_use = *pointer_cast<std::atomic<bool>*>(slice.mutable_data());
      auto result = Traits::FromSlice(slice.WithoutPrefix(sizeof(std::atomic<bool>)));
      in_use.store(false);
      return result;
    }
  }

  template <class Res>
  Res ResponseReady() {
    using Traits = ResponseReadyTraits<Res>;
    UniqueLock lock(exchange_mutex);
    if (!exchange_result) {
      if (Traits::AllowNotReady() && !exchange->ResponseReady()) {
        return Traits::NotReady();
      }
      exchange_result = exchange->FetchResponse(deadline);
    }
    if (!exchange_result->ok()) {
      return Traits::FromStatus(exchange_result->status());
    }
    auto slice = **exchange_result;
    if (slice.data()) {
      return Traits::FromSlice(slice);
    }
    uint64_t data_id;
    if (fetching_big_data) {
      if (BigDataReady()) {
        if (!big_call_data.empty()) {
          return Traits::FromBigCallData(&big_call_data);
        } else {
          return Traits::FromStatus(exchange_result->status());
        }
      }
      if (Traits::AllowNotReady()) {
        return Traits::NotReady();
      }
      data_id = tserver::kTooBigResponseMark;
    } else {
      data_id = (**exchange_result).size() ^ tserver::kTooBigResponseMark;
      if (data_id & tserver::kBigSharedMemoryMark) {
        return FetchBigSharedMemory<Res>(data_id ^ tserver::kBigSharedMemoryMark);
      }
      fetching_big_data = true;
    }
    lock.unlock();
    if (data_id != tserver::kTooBigResponseMark) {
      big_data_fetcher->FetchBigData(data_id, this);
    }
    if (Traits::AllowNotReady()) {
      return Traits::NotReady();
    }
    lock.lock();
    WaitOnConditionVariable(&exchange_cond, &lock, [this]() NO_THREAD_SAFETY_ANALYSIS {
      return BigDataReady();
    });
    if (!big_call_data.empty()) {
      return Traits::FromBigCallData(&big_call_data);
    } else {
      return Traits::FromStatus(exchange_result->status());
    }
  }

  void BigDataFetched(Result<rpc::CallData>* call_data) override {
    std::lock_guard lock(exchange_mutex);
    if (!call_data->ok()) {
      exchange_result = call_data->status();
    } else {
      big_call_data = std::move(**call_data);
    }
    exchange_cond.notify_all();
  }

  Result<rpc::CallResponsePtr> Complete() {
    auto call_data = ResponseReady<Result<rpc::CallData>>();
    RETURN_NOT_OK(call_data);
    auto response = std::make_shared<rpc::CallResponse>();
    RETURN_NOT_OK(response->ParseFrom(&*call_data));
    RETURN_NOT_OK(resp.ParseFromSlice(response->serialized_response()));
    return response;
  }
};

struct PerformData : public PgClientData<tserver::LWPgPerformRequestPB,
                                         tserver::LWPgPerformResponsePB,
                                         PerformResult,
                                         tserver::PgSharedExchangeReqType::PERFORM> {
  PgsqlOps operations;
  PgDocMetrics& metrics;

  PerformData(
      const tserver::LWPgPerformRequestPB& req_, ThreadSafeArena* arena, PgsqlOps&& operations_,
      PgDocMetrics& metrics_)
      : PgClientData(req_, arena), operations(std::move(operations_)), metrics(metrics_) {}

  Status Process() {
    auto& responses = *resp.mutable_responses();
    SCHECK_EQ(implicit_cast<size_t>(responses.size()), operations.size(), RuntimeError,
              Format("Wrong number of responses: $0, while $1 expected",
                     responses.size(), operations.size()));
    uint32_t i = 0;
    for (auto& op_response : responses) {
      auto& arena = operations[i]->arena();
      if (&arena != &operations.front()->arena()) {
        operations[i]->set_response(arena.NewObject<LWPgsqlResponsePB>(&arena, op_response));
      } else {
        operations[i]->set_response(&op_response);
      }
      ++i;
    }
    return Status::OK();
  }
};

static_assert(
    std::is_same_v<
        typename ResultTypeResolver<PerformData>::ResultType,
        typename PerformData::ResultType>);

struct AcquireObjectLockResult {
  Status status;

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(status);
  }
};

struct AcquireObjectLockData : public PgClientData<
    tserver::LWPgAcquireObjectLockRequestPB,
    tserver::LWPgAcquireObjectLockResponsePB,
    AcquireObjectLockResult,
    tserver::PgSharedExchangeReqType::ACQUIRE_OBJECT_LOCK> {
  AcquireObjectLockData(
      const tserver::LWPgAcquireObjectLockRequestPB& req_, ThreadSafeArena* arena_)
      : PgClientData(req_, arena_) {}
};

} // namespace pg_client::internal

using pg_client::internal::PerformData;
using pg_client::internal::AcquireObjectLockResult;
using pg_client::internal::AcquireObjectLockData;
using pg_client::internal::ResultFuture;
using pg_client::internal::ExchangeFuture;

namespace {

template <class Req>
concept HasSessionStep = requires (Req& req) { req.mutable_session_step(); };

template <class Req>
concept HasOptionsWithSessionStep =
    requires (Req& req) { req.mutable_options()->mutable_session_step(); };

// Requests that do not use the regular transaction or its read points have none.
template <class Req>
tserver::PgSessionStepPB* MutableSessionStep(Req& req) {
  if constexpr (HasOptionsWithSessionStep<Req>) {
    return req.mutable_options()->mutable_session_step();
  } else if constexpr (HasSessionStep<Req>) {
    return req.mutable_session_step();
  } else {
    return nullptr;
  }
}

Status DoProcessResponse(
    PerformData& data, PerformResult& result, const rpc::CallResponsePtr& response) {
  result.response = response;
  RETURN_NOT_OK(ResponseStatus(data.resp));
  RETURN_NOT_OK(data.Process());
  if (data.resp.has_catalog_read_time()) {
    VLOG(2) << "Got catalog_read_time: " << data.resp.catalog_read_time().ShortDebugString();
    result.catalog_read_time = ReadHybridTime::FromPB(data.resp.catalog_read_time());
  }
  result.used_in_txn_limit = HybridTime::FromPB(data.resp.used_in_txn_limit_ht());
  result.operations = std::move(data.operations);
  return Status::OK();
}

Status DoProcessResponse(
    AcquireObjectLockData& data, AcquireObjectLockResult& result,
    const Result<rpc::CallResponsePtr>& response) {
  return ResponseStatus(data.resp);
}

template <class Data>
auto MakeExchangeResult(
    Data& data, const Result<rpc::CallResponsePtr>& response) {
  typename Data::ResultType result;
  result.status = response.ok() ? DoProcessResponse(data, result, *response) : response.status();
  return result;
}

client::VersionedTablePartitionList BuildTablePartitionList(
    const tserver::PgTablePartitionsPB& partitionsPB, const PgObjectId& table_id) {
  client::VersionedTablePartitionList partition_list;
  partition_list.version = partitionsPB.version();
  const auto& keys = partitionsPB.keys();
  if (PREDICT_FALSE(FLAGS_TEST_index_read_multiple_partitions && keys.size() > 1)) {
    // It is required to simulate tablet splitting. This is done by reducing number of partitions.
    // Only middle element is used to split table into 2 partitions.
    // DocDB partition schema like [, 12, 25, 37, 50, 62, 75, 87] will be interpret by YSQL
    // as [, 50].
    partition_list.keys = {PartitionKey(), keys[keys.size() / 2]};
    static auto key_printer = [](const auto& key) { return Slice(key).ToDebugHexString(); };
    LOG(INFO) << "Partitions for " << table_id << " are joined."
              << " source: " << yb::ToString(keys, key_printer)
              << " result: " << yb::ToString(partition_list.keys, key_printer);
  } else {
    partition_list.keys.assign(keys.begin(), keys.end());
  }
  return partition_list;
}

} // namespace

// List of additional RPCs that are logged by
// yb_debug_log_docdb_requests
static PggateRPC kDebugLogRPCs[] = {
  PggateRPC::kOpenTable,
  PggateRPC::kAlterTable,
  PggateRPC::kCreateDatabase,
  PggateRPC::kBackfillIndex,
  PggateRPC::kAlterDatabase,
  PggateRPC::kCreateTable,
  PggateRPC::kCreateTablegroup,
  PggateRPC::kDropDatabase,
  PggateRPC::kDropTable,
  PggateRPC::kDropTablegroup,
  PggateRPC::kAcquireAdvisoryLock,
  PggateRPC::kReleaseAdvisoryLock,
  PggateRPC::kAcquireObjectLock,
  PggateRPC::kTruncateTable,
  PggateRPC::kReleaseSessionObjectLock,
  PggateRPC::kWaitForLockersMultiple
};

class RequestSequenceNum {
 public:
  explicit RequestSequenceNum(std::atomic<uint64_t>& next_op_serial_no)
      : next_serial_no_(next_op_serial_no) {}

  void Register(tserver::LWPgPerformRequestPB& req) {
    auto& sn = *req.mutable_sequence_num();
    if (last_serial_no_) {
      sn.mutable_predecessor_serial_no()->set_value(*last_serial_no_);
    }
    last_serial_no_ = next_serial_no_.fetch_add(1, std::memory_order_acq_rel);
    sn.set_serial_no(*last_serial_no_);
  }

 private:
  std::atomic<uint64_t>& next_serial_no_;
  std::optional<uint64_t> last_serial_no_;
};

class PgClient::Impl : public BigDataFetcher {
 public:
  Impl(
      const ProxyInitInfo& proxy_init_info,
      std::reference_wrapper<const WaitEventWatcher> wait_event_watcher,
      std::atomic<uint64_t>& next_perform_op_serial_no, bool is_parallel_worker)
      : proxy_(
            &proxy_init_info.cache, proxy_init_info.host_port, nullptr /* protocol */,
            proxy_init_info.resolve_cache_timeout),
        local_cdc_service_proxy_(
            &proxy_init_info.cache, proxy_init_info.host_port, nullptr /* protocol */,
            proxy_init_info.resolve_cache_timeout),
        heartbeat_poller_(std::bind(&Impl::Heartbeat, this, false)),
        wait_event_watcher_(wait_event_watcher),
        request_sequence_num_(next_perform_op_serial_no),
        session_commands_(next_perform_op_serial_no, is_parallel_worker) {
    tablet_server_count_cache_.fill(0);
  }

  ~Impl() {
    heartbeat_poller_.Shutdown();
  }

  Status Start(rpc::Scheduler& scheduler, std::optional<uint64_t> session_id) {
    if (!session_id) {
      auto future = create_session_promise_.get_future();
      Heartbeat(true);
      session_id_ = VERIFY_RESULT(future.get());
    } else {
      session_id_ = *session_id;
    }
    LOG_WITH_PREFIX(INFO) << "Session id acquired. Postgres backend pid: " << getpid();
    heartbeat_poller_.Start(&scheduler, FLAGS_pg_client_heartbeat_interval_ms * 1ms);
    return Status::OK();
  }

  void Interrupt() {
    if (session_shared_mem_) {
      session_shared_mem_->exchange().SignalStop();
    }
  }

  uint64_t SessionID() { return session_id_; }

  PgSessionCommands& session_commands() { return session_commands_; }

  void PublishOldestReadPointSerialNo(uint64_t serial_no) {
    if (session_shared_mem_) {
      session_shared_mem_->SetOldestReadPointSerialNo(serial_no);
    }
  }

  void Heartbeat(bool create) {
    {
      bool expected = false;
      if (!heartbeat_running_.compare_exchange_strong(expected, true)) {
        LOG_WITH_PREFIX(DFATAL) << "Heartbeat did not complete yet";
        return;
      }
    }
    tserver::PgHeartbeatRequestPB req;
    if (create) {
      req.set_pid(getpid());
    } else {
      req.set_session_id(session_id_);
    }
    if (auto v = cluster_config_.version.load(std::memory_order_acquire);
        v != kUnknownClusterConfigVersion) {
      req.set_cluster_config_version(v);
    }
    proxy_.HeartbeatAsync(
        req, &heartbeat_resp_, PrepareHeartbeatController(),
        [this, create] {
      auto status = heartbeat_controller_.status();
      if (status.ok()) {
        status = ResponseStatus(heartbeat_resp_);;
      }
      if (create) {
        if (!status.ok()) {
          create_session_promise_.set_value(status);
        } else {
          auto instance_id = heartbeat_resp_.instance_id();
          if (!instance_id.empty()) {
            auto session_shared_mem = tserver::PgSessionSharedMemoryManager::Make(
                instance_id, heartbeat_resp_.session_id(), tserver::Create::kFalse);
            if (session_shared_mem.ok()) {
              session_shared_mem_.emplace(std::move(*session_shared_mem));
            } else {
              LOG(DFATAL) << "Failed to create shared memory: " << session_shared_mem.status();
            }
          }
          create_session_promise_.set_value(heartbeat_resp_.session_id());
        }
      }
      if (heartbeat_resp_.has_cluster_config()) {
        const auto& config = heartbeat_resp_.cluster_config();
        std::lock_guard l(cluster_config_.mutex);
        cluster_config_.replication_info = config.replication_info();
        cluster_config_.version.store(config.version(), std::memory_order_release);
      }
      heartbeat_running_ = false;
      if (!status.ok()) {
        if (status.IsInvalidArgument()) {
          // Unknown session errors are handled as FATALs in the postgres layer. Since the error
          // response of heartbeat RPCs is not propagated to postgres, we handle the error here by
          // shutting down the heartbeat mechanism. Nothing further can be done in this session, and
          // the next user activity will trigger a FATAL anyway. This is done specifically to avoid
          // log spew of the warning message below in cases where the session is idle (ie. no other
          // RPCs are being sent to the tserver).
          LOG(DFATAL) << "Heartbeat failed. Connection needs to be reset. "
                      << "Shutting down heartbeating mechanism due to unknown session "
                      << session_id_;
          heartbeat_poller_.Shutdown();
          return;
        }

        LOG_WITH_PREFIX(WARNING) << "Heartbeat failed: " << status;
      }
    });
  }

  void SetTimeout(int timeout_ms) {
    timeouts_.SetPGTimeoutAsGlobalDeadline(timeout_ms);
  }

  void SetOriginationHt(uint64_t origination_ht) {
    origination_ht_ = origination_ht;
  }

  void ClearTimeout() {
    timeouts_.ClearGlobalDeadline();
  }

  void SetLockTimeout(int timeout_ms) {
    timeouts_.SetLockTimeout(timeout_ms);
  }

  Result<PgTableDescPtr> OpenTable(
      const PgObjectId& table_id, bool reopen, uint64_t min_ysql_catalog_version,
      master::IncludeHidden include_hidden) {
    tserver::PgOpenTableRequestPB req;
    req.set_table_id(table_id.GetYbTableId());
    req.set_reopen(reopen);
    if (min_ysql_catalog_version > 0) {
      req.set_ysql_catalog_version(min_ysql_catalog_version);
    }
    req.set_include_hidden(include_hidden);
    tserver::PgOpenTableResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::OpenTable,
        req, resp, PggateRPC::kOpenTable));
    RETURN_NOT_OK(ResponseStatus(resp));

    auto result = make_scoped_refptr<PgTableDesc>(
        table_id, resp.info(), BuildTablePartitionList(resp.partitions(), table_id));
    RETURN_NOT_OK(result->Init());
    return result;
  }

  Result<client::VersionedTablePartitionList> GetTablePartitionList(const PgObjectId& table_id) {
    tserver::PgGetTablePartitionListRequestPB req;
    req.set_table_id(table_id.GetYbTableId());

    tserver::PgGetTablePartitionListResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::GetTablePartitionList,
        req, resp, PggateRPC::kGetTablePartitionList));
    RETURN_NOT_OK(ResponseStatus(resp));

    return BuildTablePartitionList(resp.partitions(), table_id);
  }

  Result<tserver::PgListClonesResponsePB> ListDatabaseClones() {
    tserver::PgListClonesRequestPB req;
    tserver::PgListClonesResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::ListClones,
        req, resp, PggateRPC::kListClones));
    return resp;
  }

  Result<tserver::PgQueryAutoAnalyzeResponsePB> QueryAutoAnalyze(PgOid db_oid) {
    tserver::PgQueryAutoAnalyzeRequestPB req;
    tserver::PgQueryAutoAnalyzeResponsePB resp;
    req.set_database_oid(db_oid);
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::QueryAutoAnalyze,
        req, resp, PggateRPC::kQueryAutoAnalyze));
    return resp;
  }

  Status ResetAutoAnalyzeMutationCounters(const PgObjectId& table_id) {
    tserver::PgResetAutoAnalyzeMutationCountersRequestPB req;
    tserver::PgResetAutoAnalyzeMutationCountersResponsePB resp;
    req.set_database_oid(table_id.database_oid);
    req.set_table_relfilenode_oid(table_id.object_oid);
    RETURN_NOT_OK(DoSyncRPC(
        &PgClientServiceProxy::ResetAutoAnalyzeMutationCounters, req, resp,
        PggateRPC::kResetAutoAnalyzeMutationCounters));
    return ResponseStatus(resp);
  }

  Status FinishTransaction(
      Commit commit, const std::optional<DdlMode>& ddl_mode, uint64_t transaction) {
    tserver::PgFinishTransactionRequestPB req;
    req.set_session_id(session_id_);
    if (FLAGS_pg_client_session_use_workers) {
      req.mutable_session_step()->set_transaction(transaction);
    }
    req.set_commit(commit);
    bool has_docdb_schema_changes = false;
    if (ddl_mode) {
      ddl_mode->ToPB(req.mutable_ddl_mode());
      has_docdb_schema_changes = ddl_mode->has_docdb_schema_changes;
    }
    tserver::PgFinishTransactionResponsePB resp;

    if (PREDICT_FALSE(yb_debug_log_docdb_requests)) {
      LOG_WITH_PREFIX(INFO) << Format("$0$1 transaction",
                                      (commit ? "Committing" : "Aborting"),
                                      (ddl_mode ? " DDL" : ""));
    }

    // If docdb schema changes are present, then this transaction had DDL changes that changed the
    // DocDB schema. In this case FinishTransaction has to wait for any post-processing for these
    // DDLs to complete. Some examples of such post-processing is rolling back any DocDB schema
    // changes in case this transaction was aborted (or) dropping a column/table marked for deletion
    // after commit. Increase the deadline in that case for this operation. FinishTransaction waits
    // for FLAGS_ddl_verification_timeout_multiplier times the normal timeout for this operation,
    // so we have to wait longer than that here.
    auto deadline = !has_docdb_schema_changes ? CoarseTimePoint() :
        CoarseMonoClock::Now() +
            MonoDelta::FromSeconds((FLAGS_ddl_verification_timeout_multiplier + 1) *
                                   FLAGS_yb_client_admin_operation_timeout_sec);

    auto wait_event = commit ?
        ash::WaitStateCode::kTransactionCommit :
        ash::WaitStateCode::kTransactionTerminate;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::FinishTransaction,
        req, resp, wait_event, deadline));

    return ResponseStatus(resp);
  }

  Result<master::GetNamespaceInfoResponsePB> GetDatabaseInfo(uint32_t oid) {
    tserver::PgGetDatabaseInfoRequestPB req;
    req.set_oid(oid);

    tserver::PgGetDatabaseInfoResponsePB resp;

    RETURN_NOT_OK(proxy_.GetDatabaseInfo(req, &resp, PrepareController()));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp.info();
  }

  Result<PgClient::DbColocationInfo> IsDatabaseColocated(uint32_t oid) {
    tserver::PgIsDatabaseColocatedRequestPB req;
    req.set_database_oid(oid);

    tserver::PgIsDatabaseColocatedResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(
        &PgClientServiceProxy::IsDatabaseColocated, req, resp, PggateRPC::kIsDatabaseColocated));
    RETURN_NOT_OK(ResponseStatus(resp));
    return PgClient::DbColocationInfo{
        .colocated = resp.colocated(),
        .legacy_colocated_database = resp.legacy_colocated_database()};
  }

  Result<bool> PollVectorIndexReady(const PgObjectId& table_id) {
    tserver::PgPollVectorIndexReadyRequestPB req;
    req.set_table_id(table_id.GetYbTableId());

    tserver::PgPollVectorIndexReadyResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::PollVectorIndexReady,
        req, resp, PggateRPC::kPollVectorIndexReady));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp.ready();
  }

  Status RollbackToSubTransaction(SubTransactionId id, tserver::PgPerformOptionsPB* options) {
    tserver::PgRollbackToSubTransactionRequestPB req;
    req.set_session_id(session_id_);
    if (options) {
      options->Swap(req.mutable_options());
    }
    req.set_sub_transaction_id(id);

    tserver::PgRollbackToSubTransactionResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::RollbackToSubTransaction,
        req, resp, ash::WaitStateCode::kTransactionRollbackToSavepoint));
    return ResponseStatus(resp);
  }

  Result<tserver::PgRestartTransactionForRetryResponsePB> RestartTransactionForRetry(
      tserver::PgPerformOptionsPB* options,
      tserver::PgRestartTransactionForRetryRequestPB::Kind kind) {
    tserver::PgRestartTransactionForRetryRequestPB req;
    req.set_session_id(session_id_);
    options->Swap(req.mutable_options());
    req.set_kind(kind);

    tserver::PgRestartTransactionForRetryResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::RestartTransactionForRetry,
        req, resp, PggateRPC::kRestartTransactionForRetry));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Status RunSessionCommands(tserver::PgPerformOptionsPB* options) {
    tserver::PgRunSessionCommandsRequestPB req;
    req.set_session_id(session_id_);
    options->Swap(req.mutable_options());

    tserver::PgRunSessionCommandsResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::RunSessionCommands,
        req, resp, PggateRPC::kRunSessionCommands));
    return ResponseStatus(resp);
  }

  Status InsertSequenceTuple(int64_t db_oid,
                             int64_t seq_oid,
                             uint64_t ysql_catalog_version,
                             bool using_table_locks_globally,
                             int64_t last_val,
                             bool is_called) {
    tserver::PgInsertSequenceTupleRequestPB req;
    req.set_session_id(session_id_);
    req.set_origination_ht(origination_ht_);
    req.set_db_oid(db_oid);
    req.set_seq_oid(seq_oid);
    req.set_ysql_db_catalog_version(ysql_catalog_version);
    req.set_using_table_locks_globally(using_table_locks_globally);
    req.set_last_val(last_val);
    req.set_is_called(is_called);

    tserver::PgInsertSequenceTupleResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::InsertSequenceTuple,
        req, resp, PggateRPC::kInsertSequenceTuple));
    return ResponseStatus(resp);
  }

  Result<bool> UpdateSequenceTuple(int64_t db_oid,
                                   int64_t seq_oid,
                                   uint64_t ysql_catalog_version,
                                   bool using_table_locks_globally,
                                   int64_t last_val,
                                   bool is_called,
                                   std::optional<int64_t> expected_last_val,
                                   std::optional<bool> expected_is_called) {
    tserver::PgUpdateSequenceTupleRequestPB req;
    req.set_session_id(session_id_);
    req.set_origination_ht(origination_ht_);
    req.set_db_oid(db_oid);
    req.set_seq_oid(seq_oid);
    req.set_ysql_db_catalog_version(ysql_catalog_version);
    req.set_using_table_locks_globally(using_table_locks_globally);
    req.set_last_val(last_val);
    req.set_is_called(is_called);
    if (expected_last_val && expected_is_called) {
      req.set_has_expected(true);
      req.set_expected_last_val(*expected_last_val);
      req.set_expected_is_called(*expected_is_called);
    }

    tserver::PgUpdateSequenceTupleResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::UpdateSequenceTuple,
        req, resp, PggateRPC::kUpdateSequenceTuple));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp.skipped();
  }

  Result<std::pair<int64_t, int64_t>> FetchSequenceTuple(int64_t db_oid,
                                                         int64_t seq_oid,
                                                         uint64_t ysql_catalog_version,
                                                         bool using_table_locks_globally,
                                                         uint32_t fetch_count,
                                                         int64_t inc_by,
                                                         int64_t min_value,
                                                         int64_t max_value,
                                                         bool cycle) {
    tserver::PgFetchSequenceTupleRequestPB req;
    req.set_session_id(session_id_);
    req.set_origination_ht(origination_ht_);
    req.set_db_oid(db_oid);
    req.set_seq_oid(seq_oid);
    req.set_ysql_db_catalog_version(ysql_catalog_version);
    req.set_using_table_locks_globally(using_table_locks_globally);
    req.set_fetch_count(fetch_count);
    req.set_inc_by(inc_by);
    req.set_min_value(min_value);
    req.set_max_value(max_value);
    req.set_cycle(cycle);

    tserver::PgFetchSequenceTupleResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::FetchSequenceTuple,
        req, resp, PggateRPC::kFetchSequenceTuple));
    RETURN_NOT_OK(ResponseStatus(resp));
    return std::make_pair(resp.first_value(), resp.last_value());
  }

  Result<std::pair<int64_t, bool>> ReadSequenceTuple(
      int64_t db_oid, int64_t seq_oid, std::optional<uint64_t> ysql_catalog_version,
      bool using_table_locks_globally, std::optional<uint64_t> read_time) {
    tserver::PgReadSequenceTupleRequestPB req;
    req.set_session_id(session_id_);
    req.set_db_oid(db_oid);
    req.set_seq_oid(seq_oid);
    if (ysql_catalog_version) {
      req.set_ysql_db_catalog_version(*ysql_catalog_version);
    }
    req.set_using_table_locks_globally(using_table_locks_globally);

    if (read_time) {
      req.set_read_time(*read_time);
    }

    tserver::PgReadSequenceTupleResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::ReadSequenceTuple,
        req, resp, PggateRPC::kReadSequenceTuple));
    RETURN_NOT_OK(ResponseStatus(resp));
    return std::make_pair(resp.last_val(), resp.is_called());
  }

  Status DeleteSequenceTuple(int64_t db_oid, int64_t seq_oid) {
    tserver::PgDeleteSequenceTupleRequestPB req;
    req.set_session_id(session_id_);
    req.set_origination_ht(origination_ht_);
    req.set_db_oid(db_oid);
    req.set_seq_oid(seq_oid);

    tserver::PgDeleteSequenceTupleResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::DeleteSequenceTuple,
        req, resp, PggateRPC::kDeleteSequenceTuple));
    return ResponseStatus(resp);
  }

  Status DeleteDBSequences(int64_t db_oid) {
    tserver::PgDeleteDBSequencesRequestPB req;
    req.set_session_id(session_id_);
    req.set_origination_ht(origination_ht_);
    req.set_db_oid(db_oid);

    tserver::PgDeleteDBSequencesResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::DeleteDBSequences,
        req, resp, PggateRPC::kDeleteDBSequences));
    return ResponseStatus(resp);
  }

  template <class Data, class Method, class... Args>
  ResultFuture<Data> PrepareAndSend(Method method, Args&&... args) {
    auto data = std::make_shared<Data>(std::forward<Args>(args)...);
    if (session_shared_mem_ && session_shared_mem_->exchange().ReadyToSend()) {
      ash::MetadataSerializer metadata(rpc::MetadataSerializationMode::kWriteOnZero);
      constexpr size_t kHeaderSize = sizeof(uint8_t) + sizeof(uint64_t);
      const size_t kMetadataSize = metadata.SerializedSize();
      // Sized before the span exists, so a too-large request falls back to RPC without having
      // consumed the pending span attributes.
      const size_t kTraceContextSize =
          rpc::TraceContextSerializer::SerializedSizeFor(dist_trace::HasActiveContext());
      auto& exchange = session_shared_mem_->exchange();
      // Sanity check: the exchange must not be reused while a big shared memory response from a
      // previous request has been announced but not yet loaded and released. Otherwise the tserver
      // would observe the in-use segment on this request and reclaim it as abandoned, while we
      // still intend to load it (see PgClientSession::ReleaseAbandonedBigSharedMemSegment).
      LOG_IF(DFATAL, big_shared_memory_response_pending_)
          << "Reusing shared exchange while a big shared memory response is still pending";
      const size_t obtained_size =
          kHeaderSize + kMetadataSize + kTraceContextSize + data->req.SerializedSize();
      auto out = exchange.Obtain(obtained_size);
      if (out) {
        // The request fits, so it goes over shared memory: start its span only now.
        data->StartSharedMemorySpan();
        rpc::TraceContextSerializer trace_context;
        if (data->otel_span) {
          trace_context.SetTraceContext(data->otel_span->GetContext());
        }
        const auto [rpc_deadline, rpc_timeout] =
            timeouts_.GetDeadlineAndTimeoutForRPC<typename Data::RequestType>();
        const auto* start = out;
        *reinterpret_cast<uint8_t *>(out) = Data::kSharedExchangeRequestType;
        out += sizeof(uint8_t);
        LittleEndian::Store64(out, rpc_timeout.ToMilliseconds());
        out += sizeof(uint64_t);
        out = pointer_cast<std::byte*>(metadata.SerializeToArray(to_uchar_ptr(out)));
        out = pointer_cast<std::byte*>(trace_context.SerializeToArray(to_uchar_ptr(out)));
        auto* end = pointer_cast<std::byte*>(
            data->req.SerializeToArray(pointer_cast<uint8_t*>(out)));
        Status status;
        if ((size_t)(end - start) != obtained_size) {
          status = STATUS(InternalError, "Obtained size does not match serialized size");
        }
        if (status.ok()) {
          status = exchange.SendRequest();
        }
        if (!status.ok()) {
          auto result = MakeExchangeResult(*data, status);
          tserver::EndSharedMemSpan(&data->otel_span, result.status);
          data->promise.set_value(std::move(result));
          return data->promise.get_future();
        }
        data->SetupExchange(&exchange, this, rpc_deadline);
        return ExchangeFuture<Data>(std::move(data));
      }
    }
    data->controller.set_invoke_callback_mode(rpc::InvokeCallbackMode::kReactorThread);
    method(
        &proxy_, data->req, &data->resp,
        SetupController<typename Data::RequestType>(&data->controller),
        [data] {
          data->promise.set_value(MakeExchangeResult(*data, data->controller.CheckedResponse()));
        });
    return data->promise.get_future();
  }

  PerformResultFuture PerformAsync(
      tserver::PgPerformOptionsPB* options, PgsqlOps&& operations, PgDocMetrics& metrics) {
    auto& arena = operations.front()->arena();
    tserver::LWPgPerformRequestPB req(&arena);
    req.set_session_id(session_id_);
    const auto lose_request =
        FLAGS_TEST_emulate_op_lost_on_write && !options->ddl_mode() && operations.size() == 1 &&
        operations.front()->is_write();
    if (FLAGS_pg_client_session_use_workers) {
      if (lose_request) [[unlikely]] {
        tserver::PgSessionStepPB lost;
        session_commands_.MoveTo(lost);
        LOG(INFO) << "Emulating loss of the commands " << lost.ShortDebugString();
      }
      session_commands_.MoveTo(*options->mutable_session_step());
    } else {
      request_sequence_num_.Register(req);
      if (lose_request) [[unlikely]] {
        const auto lost_serial_no = req.sequence_num().serial_no();
        request_sequence_num_.Register(req);
        LOG(INFO) << "Emulating lost of operation with serial_no=" << lost_serial_no;
      }
    }
    *req.mutable_options() = std::move(*options);

    PrepareOperations(&req, operations);
    auto method = [](auto* proxy, const auto& req, auto* resp, auto* controller, auto callback) {
      proxy->PerformAsync(req, resp, controller, std::move(callback));
    };
    return PrepareAndSend<PerformData>(method, req, &arena, std::move(operations), metrics);
  }

  Status AcquireObjectLock(
      tserver::PgPerformOptionsPB* options, const YbcObjectLockId& lock_id,
      YbcObjectLockMode mode, bool is_session_lock, std::optional<PgTablespaceOid> tablespace_oid) {
    object_locks_arena_.Reset(ResetMode::kKeepLast);
    tserver::LWPgAcquireObjectLockRequestPB req(&object_locks_arena_);
    req.set_session_id(session_id_);
    if (FLAGS_pg_client_session_use_workers) {
      session_commands_.MoveTo(*options->mutable_session_step());
    }
    *req.mutable_options() = std::move(*options);
    auto& lock_oid = *req.mutable_lock_oid();
    lock_oid.set_database_oid(lock_id.db_oid);
    lock_oid.set_relation_oid(lock_id.relation_oid);
    lock_oid.set_object_oid(lock_id.object_oid);
    lock_oid.set_object_sub_oid(lock_id.object_sub_oid);
    if (tablespace_oid) {
      lock_oid.set_tablespace_oid(*tablespace_oid);
    }
    const auto lock_type = static_cast<tserver::ObjectLockMode>(mode);
    req.set_lock_type(lock_type);
    req.set_is_session_lock(is_session_lock);

    auto method = [](auto* proxy, const auto& req, auto* resp, auto* controller, auto callback) {
      proxy->AcquireObjectLockAsync(req, resp, controller, std::move(callback));
    };
    // The backend stays blocked until the lock is granted. Report it as waiting on the TServer,
    // which breaks the wait down further (ObjectLock_WaitInQueue / ObjectLock_WaitOnMaster).
    auto watcher = wait_event_watcher_(
        ash::WaitStateCode::kWaitingOnTServer, PggateRPC::kAcquireObjectLock, 0 /* aux */);
    return VERIFY_RESULT(
        PrepareAndSend<AcquireObjectLockData>(method, req, &object_locks_arena_).Get()).status;
  }

  bool TryAcquireObjectLockInSharedMemory(
      SubTransactionId subtxn_id, const YbcObjectLockId& lock_id,
      docdb::ObjectLockFastpathLockType lock_type) {
    if (auto lock_shared = GetObjectLockSharedState()) {
      return (*lock_shared)->Lock({
          .subtxn_id = subtxn_id,
          .database_oid = lock_id.db_oid,
          .relation_oid = lock_id.relation_oid,
          .object_oid = lock_id.object_oid,
          .object_sub_oid = lock_id.object_sub_oid,
          .lock_type = lock_type});
    }
    return false;
  }

  bool TryReleaseAllObjectLocksInSharedMemory() {
    if (auto lock_shared = GetObjectLockSharedState()) {
      return (*lock_shared)->UnlockAll();
    }
    return false;
  }

  bool IsObjectLockSharedStateEnabled() {
    if (auto lock_shared = GetObjectLockSharedState()) {
      return (*lock_shared)->IsEnabled();
    }
    return false;
  }

  void FetchBigData(uint64_t data_id, FetchBigDataCallback* callback) override {
    struct FetchBigDataInfo {
      FetchBigDataCallback* callback;
      tserver::LWPgFetchDataRequestPB* fetch_req;
      tserver::LWPgFetchDataResponsePB* fetch_resp;
      rpc::RpcController* controller;
    };
    auto arena = SharedThreadSafeArena();
    auto info = std::shared_ptr<FetchBigDataInfo>(arena, arena->NewObject<FetchBigDataInfo>());
    info->callback = callback;
    info->fetch_req = arena->NewArenaObject<tserver::LWPgFetchDataRequestPB>();
    info->fetch_req->set_session_id(session_id_);
    info->fetch_req->set_data_id(data_id);
    info->fetch_resp = arena->NewArenaObject<tserver::LWPgFetchDataResponsePB>();
    info->controller = arena->NewObject<rpc::RpcController>();
    proxy_.FetchDataAsync(
        *info->fetch_req, info->fetch_resp, SetupController(info->controller), [info]() {
      auto se = ScopeExit([&info] {
        info->controller->~RpcController();
      });
      Result<rpc::CallData> result = MakeFetchBigDataResult(*info);
      info->callback->BigDataFetched(&result);
    });
  }

  Result<Slice> FetchBigSharedMemory(uint64_t id, size_t size) override {
    if (!big_shared_memory_ || big_shared_memory_->id() != id) {
      big_shared_memory_.emplace(
          VERIFY_RESULT(BigSharedMemoryDescriptor::Make(session_shared_mem_->instance_id(), id)));
    }
    return Slice(
        static_cast<const char*>(big_shared_memory_->data()), size + sizeof(std::atomic<bool>));
  }

  void SetBigSharedMemoryResponsePending(bool pending) override {
    big_shared_memory_response_pending_ = pending;
  }

  void PrepareOperations(tserver::LWPgPerformRequestPB* req, const PgsqlOps& operations) {
    auto& ops = *req->mutable_ops();
    for (const auto& op : operations) {
      auto& union_op = ops.emplace_back();
      if (op->is_read()) {
        auto& read_op = down_cast<PgsqlReadOp&>(*op);
        union_op.ref_read(&read_op.read_request());
      } else {
        auto& write_op = down_cast<PgsqlWriteOp&>(*op);
        if (write_op.write_time()) {
          req->set_write_time(write_op.write_time().ToUint64());
        }
        union_op.ref_write(&write_op.write_request());
      }
    }
  }

  Result<std::pair<PgOid, PgOid>> ReserveOids(PgOid database_oid, PgOid next_oid, uint32_t count) {
    tserver::PgReserveOidsRequestPB req;
    req.set_database_oid(database_oid);
    req.set_next_oid(next_oid);
    req.set_count(count);

    tserver::PgReserveOidsResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::ReserveOids,
        req, resp, PggateRPC::kReserveOids));
    RETURN_NOT_OK(ResponseStatus(resp));
    return std::pair<PgOid, PgOid>(resp.begin_oid(), resp.end_oid());
  }

  Result<PgOid> GetNewObjectId(PgOid db_oid) {
    tserver::PgGetNewObjectIdRequestPB req;
    req.set_db_oid(db_oid);

    tserver::PgGetNewObjectIdResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::GetNewObjectId,
        req, resp, PggateRPC::kGetNewObjectId));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp.new_oid();
  }

  Result<bool> IsInitDbDone() {
    tserver::PgIsInitDbDoneRequestPB req;
    tserver::PgIsInitDbDoneResponsePB resp;

    RETURN_NOT_OK(proxy_.IsInitDbDone(req, &resp, PrepareController()));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp.done();
  }

  Result<uint64_t> GetCatalogMasterVersion() {
    tserver::PgGetCatalogMasterVersionRequestPB req;
    tserver::PgGetCatalogMasterVersionResponsePB resp;

    RETURN_NOT_OK(proxy_.GetCatalogMasterVersion(req, &resp, PrepareController()));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp.version();
  }

  // Assert to make sure YbcXClusterReplicationRole is updated when new roles are added.
  static_assert(XClusterNamespaceInfoPB::XClusterRole_ARRAYSIZE == 5, "array length mismatch");
  Result<uint32_t> GetXClusterRole(uint32_t db_oid) {
    tserver::PgGetXClusterRoleRequestPB req;
    tserver::PgGetXClusterRoleResponsePB resp;

    req.set_db_oid(db_oid);
    RETURN_NOT_OK(DoSyncRPC(
        &PgClientServiceProxy::GetXClusterRole, req, resp,
        PggateRPC::kGetXClusterRole));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp.xcluster_role();
  }

  Status CreateSequencesDataTable() {
    tserver::PgCreateSequencesDataTableRequestPB req;
    tserver::PgCreateSequencesDataTableResponsePB resp;

    RETURN_NOT_OK(proxy_.CreateSequencesDataTable(req, &resp, PrepareController()));
    return ResponseStatus(resp);
  }

  Result<client::YBTableName> DropTable(
      tserver::PgDropTableRequestPB* req, CoarseTimePoint deadline) {
    req->set_session_id(session_id_);
    tserver::PgDropTableResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::DropTable,
        *req, resp, PggateRPC::kDropTable, deadline));
    RETURN_NOT_OK(ResponseStatus(resp));
    client::YBTableName result;
    if (resp.has_indexed_table()) {
      result.GetFromTableIdentifierPB(resp.indexed_table());
    }
    return result;
  }

  Result<int> WaitForBackendsCatalogVersion(
      tserver::PgWaitForBackendsCatalogVersionRequestPB* req, CoarseTimePoint deadline) {
    tserver::PgWaitForBackendsCatalogVersionResponsePB resp;
    req->set_session_id(session_id_);
    RETURN_NOT_OK(DoSyncRPC(
        &PgClientServiceProxy::WaitForBackendsCatalogVersion,
        *req, resp, PggateRPC::kWaitForBackendsCatalogVersion, deadline));
    RETURN_NOT_OK(ResponseStatus(resp));
    if (resp.num_lagging_backends() != -1) {
      return resp.num_lagging_backends();
    }
    return STATUS_FORMAT(
        TryAgain,
        "Counting backends in progress: database oid $0, catalog version $1",
        req->database_oid(), req->catalog_version());
  }

  Status BackfillIndex(
      tserver::PgBackfillIndexRequestPB* req, CoarseTimePoint deadline) {
    tserver::PgBackfillIndexResponsePB resp;
    req->set_session_id(session_id_);

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::BackfillIndex,
        *req, resp, PggateRPC::kBackfillIndex, deadline));
    return ResponseStatus(resp);
  }

  Status StartTableBackfill(
      tserver::PgStartTableBackfillRequestPB* req, CoarseTimePoint deadline) {
    tserver::PgStartTableBackfillResponsePB resp;
    req->set_session_id(session_id_);

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::StartTableBackfill,
        *req, resp, PggateRPC::kStartTableBackfill, deadline));
    return ResponseStatus(resp);
  }

  Status GetIndexBackfillProgress(const std::vector<PgObjectId>& index_ids,
                                  uint64_t* num_rows_read_from_table,
                                  double* num_rows_backfilled) {
    tserver::PgGetIndexBackfillProgressRequestPB req;
    tserver::PgGetIndexBackfillProgressResponsePB resp;

    for (const auto& index_id : index_ids) {
      index_id.ToPB(req.add_index_ids());
    }

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::GetIndexBackfillProgress,
        req, resp, PggateRPC::kGetIndexBackfillProgress));
    RETURN_NOT_OK(ResponseStatus(resp));
    for (int i = 0; i < resp.num_rows_read_from_table_for_backfill_size(); ++i) {
      num_rows_read_from_table[i] = resp.num_rows_read_from_table_for_backfill(i);
      if (num_rows_backfilled) {
        num_rows_backfilled[i] = resp.num_rows_backfilled_in_index(i);
      }
    }
    return Status::OK();
  }

  std::optional<PgClient::ReplicationInfo> RefreshClusterReplicationInfo(
      std::optional<int32_t> version) {
    const auto current_version = cluster_config_.version.load(std::memory_order_acquire);
    if ((version && current_version <= *version) ||
        current_version == kUnknownClusterConfigVersion) {
      return std::nullopt;
    }
    std::lock_guard lock(cluster_config_.mutex);
    return PgClient::ReplicationInfo{
        cluster_config_.version.load(std::memory_order_acquire), cluster_config_.replication_info};
  }

  Result<yb::tserver::PgGetLockStatusResponsePB> GetLockStatusData(
      const std::string& table_id, const std::string& transaction_id) {
    tserver::PgGetLockStatusRequestPB req;
    tserver::PgGetLockStatusResponsePB resp;

    if (!table_id.empty()) {
      req.set_table_id(table_id);
    }
    if (!transaction_id.empty()) {
      req.set_transaction_id(transaction_id);
    }
    req.set_min_txn_age_ms(yb_locks_min_txn_age);
    req.set_max_num_txns(yb_locks_max_transactions);
    req.set_max_txn_locks_per_tablet(yb_locks_txn_locks_per_tablet);

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::GetLockStatus,
        req, resp, PggateRPC::kGetLockStatus));
    RETURN_NOT_OK(ResponseStatus(resp));

    return resp;
  }

  Result<int32> TabletServerCount(bool primary_only) {
    if (tablet_server_count_cache_[primary_only] > 0) {
      return tablet_server_count_cache_[primary_only];
    }
    tserver::PgTabletServerCountRequestPB req;
    tserver::PgTabletServerCountResponsePB resp;
    req.set_primary_only(primary_only);

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::TabletServerCount,
        req, resp, PggateRPC::kTabletServerCount));
    RETURN_NOT_OK(ResponseStatus(resp));
    tablet_server_count_cache_[primary_only] = resp.count();
    return resp.count();
  }

  Result<client::TabletServersInfo> ListLiveTabletServers(bool primary_only) {
    tserver::PgListLiveTabletServersRequestPB req;
    tserver::PgListLiveTabletServersResponsePB resp;
    req.set_primary_only(primary_only);

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::ListLiveTabletServers,
        req, resp, PggateRPC::kListLiveTabletServers));
    RETURN_NOT_OK(ResponseStatus(resp));
    client::TabletServersInfo result;
    result.tablet_servers.reserve(resp.servers().size());
    for (const auto& server : resp.servers()) {
      result.tablet_servers.push_back(client::YBTabletServerPlacementInfo::FromPB(server));
    }
    result.universe_uuid = resp.universe_uuid();
    return result;
  }

  Status ValidatePlacement(tserver::PgValidatePlacementRequestPB* req) {
    tserver::PgValidatePlacementResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::ValidatePlacement,
        *req, resp, PggateRPC::kValidatePlacement));
    return ResponseStatus(resp);
  }

  Result<client::TableSizeInfo> GetTableDiskSizeFromRequest(
      tserver::PgGetTableDiskSizeRequestPB& req) {
    tserver::PgGetTableDiskSizeResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::GetTableDiskSize,
        req, resp, PggateRPC::kGetTableDiskSize));
    if (resp.has_status()) {
      return StatusFromPB(resp.status());
    }
    return client::TableSizeInfo{resp.size(), resp.num_missing_tablets()};
  }

  Result<client::TableSizeInfo> GetTableDiskSize(
      const PgObjectId& table_oid) {
    tserver::PgGetTableDiskSizeRequestPB req;
    table_oid.ToPB(req.mutable_table_id());
    return GetTableDiskSizeFromRequest(req);
  }

  Result<client::TableSizeInfo> GetTableDiskSizeByYbTableId(const TableId& yb_table_id) {
    tserver::PgGetTableDiskSizeRequestPB req;
    req.set_yb_table_id(yb_table_id);
    return GetTableDiskSizeFromRequest(req);
  }

  Result<bool> CheckIfPitrActive() {
    tserver::PgCheckIfPitrActiveRequestPB req;
    tserver::PgCheckIfPitrActiveResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::CheckIfPitrActive,
        req, resp, PggateRPC::kCheckIfPitrActive));
    if (resp.has_status()) {
      return StatusFromPB(resp.status());
    }
    return resp.is_pitr_active();
  }

  Result<bool> IsObjectPartOfXRepl(const PgObjectId& table_id) {
    tserver::PgIsObjectPartOfXReplRequestPB req;
    tserver::PgIsObjectPartOfXReplResponsePB resp;
    table_id.ToPB(req.mutable_table_id());
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::IsObjectPartOfXRepl,
        req, resp, PggateRPC::kIsObjectPartOfXRepl));
    if (resp.has_status()) {
      return StatusFromPB(resp.status());
    }
    return resp.is_object_part_of_xrepl();
  }

  Result<bool> IsNamespacePartOfCDCSDK(uint32_t database_oid) {
    tserver::PgIsNamespacePartOfCDCSDKRequestPB req;
    tserver::PgIsNamespacePartOfCDCSDKResponsePB resp;
    req.set_database_oid(database_oid);
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::IsNamespacePartOfCDCSDK,
        req, resp, PggateRPC::kIsNamespacePartOfCDCSDK));
    if (resp.has_status()) {
      return StatusFromPB(resp.status());
    }
    return resp.is_namespace_part_of_cdcsdk();
  }

  Status EnumerateActiveTransactions(
      const ActiveTransactionCallback& callback, bool for_current_session_only) {
    tserver::PgGetActiveTransactionListRequestPB req;
    tserver::PgGetActiveTransactionListResponsePB resp;
    if (for_current_session_only) {
      req.mutable_session_id()->set_value(session_id_);
    }

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::GetActiveTransactionList,
        req, resp, PggateRPC::kGetActiveTransactionList));
    RETURN_NOT_OK(ResponseStatus(resp));

    const auto& entries = resp.entries();
    if (entries.empty()) {
      return Status::OK();
    }

    for (auto i = entries.begin(), end = entries.end();;) {
      const auto& entry = *i;
      const auto is_last = (++i == end);
      RETURN_NOT_OK(callback(entry, is_last));
      if (is_last) {
        break;
      }
    }

    return Status::OK();
  }

  Result<TableKeyRanges> GetTableKeyRanges(
      const PgObjectId& table_id, Slice lower_bound_key, Slice upper_bound_key,
      uint64_t max_num_ranges, uint64_t range_size_bytes, bool is_forward,
      uint32_t max_key_length) {
    tserver::PgGetTableKeyRangesRequestPB req;
    tserver::PgGetTableKeyRangesResponsePB resp;
    req.set_session_id(session_id_);
    table_id.ToPB(req.mutable_table_id());
    if (!lower_bound_key.empty()) {
      req.mutable_lower_bound_key()->assign(lower_bound_key.cdata(), lower_bound_key.size());
    }
    if (!upper_bound_key.empty()) {
      req.mutable_upper_bound_key()->assign(upper_bound_key.cdata(), upper_bound_key.size());
    }
    req.set_max_num_ranges(max_num_ranges);
    req.set_range_size_bytes(range_size_bytes);
    req.set_is_forward(is_forward);
    req.set_max_key_length(max_key_length);

    auto* controller = PrepareController();

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::GetTableKeyRanges,
        req, resp, PggateRPC::kGetTableKeyRanges, controller));
    if (resp.has_status()) {
      return StatusFromPB(resp.status());
    }

    TableKeyRanges result;
    result.reserve(controller->GetSidecarsCount());
    for (size_t i = 0; i < controller->GetSidecarsCount(); ++i) {
      result.push_back(VERIFY_RESULT(controller->ExtractSidecar(i)));
    }
    return result;
  }

  Result<tserver::PgGetTserverCatalogVersionInfoResponsePB> GetTserverCatalogVersionInfo(
      bool size_only, uint32_t db_oid) {
    tserver::PgGetTserverCatalogVersionInfoRequestPB req;
    tserver::PgGetTserverCatalogVersionInfoResponsePB resp;
    req.set_size_only(size_only);
    req.set_db_oid(db_oid);
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::GetTserverCatalogVersionInfo,
        req, resp, PggateRPC::kGetTserverCatalogVersionInfo));
    if (resp.has_status()) {
      return StatusFromPB(resp.status());
    }
    return resp;
  }

  Result<tserver::PgGetTserverCatalogMessageListsResponsePB> GetTserverCatalogMessageLists(
      uint32_t db_oid, uint64_t ysql_catalog_version, uint32_t num_catalog_versions) {
    tserver::PgGetTserverCatalogMessageListsRequestPB req;
    tserver::PgGetTserverCatalogMessageListsResponsePB resp;
    req.set_db_oid(db_oid);
    req.set_ysql_catalog_version(ysql_catalog_version);
    req.set_num_catalog_versions(num_catalog_versions);
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::GetTserverCatalogMessageLists,
        req, resp, PggateRPC::kGetTserverCatalogMessageLists));
    if (resp.has_status()) {
      return StatusFromPB(resp.status());
    }
    return resp;
  }

  Result<tserver::PgSetTserverCatalogMessageListResponsePB> SetTserverCatalogMessageList(
      uint32_t db_oid, bool is_breaking_change, uint64_t new_catalog_version,
      const std::optional<std::string>& message_list) {
    tserver::PgSetTserverCatalogMessageListRequestPB req;
    tserver::PgSetTserverCatalogMessageListResponsePB resp;
    req.set_db_oid(db_oid);
    req.set_is_breaking_change(is_breaking_change);
    req.set_new_catalog_version(new_catalog_version);
    if (message_list.has_value()) {
      req.mutable_message_list()->set_message_list(message_list.value());
    }
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::SetTserverCatalogMessageList,
        req, resp, PggateRPC::kSetTserverCatalogMessageList));
    if (resp.has_status()) {
      return StatusFromPB(resp.status());
    }
    return resp;
  }

  Status TriggerRelcacheInitConnection(std::string dbname) {
    tserver::PgTriggerRelcacheInitConnectionRequestPB req;
    tserver::PgTriggerRelcacheInitConnectionResponsePB resp;
    req.set_database_name(dbname);
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::TriggerRelcacheInitConnection,
        req, resp, PggateRPC::kTriggerRelcacheInitConnection));
    return ResponseStatus(resp);
  }

  #define YB_PG_CLIENT_SIMPLE_METHOD_IMPL(r, data, method) \
  Status method( \
      tserver::BOOST_PP_CAT(BOOST_PP_CAT(Pg, method), RequestPB)* req, \
      CoarseTimePoint deadline) { \
    tserver::BOOST_PP_CAT(BOOST_PP_CAT(Pg, method), ResponsePB) resp; \
    req->set_session_id(session_id_); \
    auto status = DoSyncRPC(&PgClientServiceProxy::method, \
        *req, resp, BOOST_PP_CAT(PggateRPC::k, method), deadline); \
    if (!status.ok()) { \
      if (status.IsTimedOut()) { \
        return STATUS_FORMAT(TimedOut, "Timed out waiting for $0", PrettyRequest(__func__, *req)); \
      } \
      return status; \
    } \
    return ResponseStatus(resp); \
  }

  BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_SIMPLE_METHOD_IMPL, ~, YB_PG_CLIENT_SIMPLE_METHODS);

  Status CancelTransaction(const unsigned char* transaction_id) {
    tserver::PgCancelTransactionRequestPB req;
    req.set_transaction_id(transaction_id, kUuidSize);
    tserver::PgCancelTransactionResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::CancelTransaction,
        req, resp, ash::WaitStateCode::kTransactionCancel));
    return ResponseStatus(resp);
  }

  Result<tserver::PgCreateReplicationSlotResponsePB> CreateReplicationSlot(
      tserver::PgCreateReplicationSlotRequestPB* req, CoarseTimePoint deadline) {
    tserver::PgCreateReplicationSlotResponsePB resp;
    req->set_session_id(session_id_);
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::CreateReplicationSlot,
        *req, resp, PggateRPC::kCreateReplicationSlot, deadline));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Result<tserver::PgListSlotEntriesResponsePB> ListSlotEntries() {
    tserver::PgListSlotEntriesRequestPB req;
    tserver::PgListSlotEntriesResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::ListSlotEntries,
        req, resp, PggateRPC::kListSlotEntries));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Result<tserver::PgListReplicationSlotsResponsePB> ListReplicationSlots() {
    tserver::PgListReplicationSlotsRequestPB req;
    tserver::PgListReplicationSlotsResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::ListReplicationSlots,
        req, resp, PggateRPC::kListReplicationSlots));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Result<tserver::PgGetReplicationSlotResponsePB> GetReplicationSlot(
      const ReplicationSlotName& slot_name) {
    tserver::PgGetReplicationSlotRequestPB req;
    req.set_replication_slot_name(slot_name.ToString());

    tserver::PgGetReplicationSlotResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::GetReplicationSlot,
        req, resp, PggateRPC::kGetReplicationSlot));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Result<std::string> ExportTxnSnapshot(tserver::PgExportTxnSnapshotRequestPB* req) {
    tserver::PgExportTxnSnapshotResponsePB resp;
    req->set_session_id(session_id_);
    RETURN_NOT_OK(DoSyncRPC(
        &PgClientServiceProxy::ExportTxnSnapshot, *req, resp,
        PggateRPC::kExportTxnSnapshot));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp.snapshot_id();
  }

  Result<PgTxnSnapshotPB> ImportTxnSnapshot(
      std::string_view snapshot_id, tserver::PgPerformOptionsPB&& options) {
    tserver::PgImportTxnSnapshotRequestPB req;
    tserver::PgImportTxnSnapshotResponsePB resp;
    req.set_session_id(session_id_);
    req.set_snapshot_id(snapshot_id.data(), snapshot_id.size());
    *req.mutable_options() = std::move(options);
    RETURN_NOT_OK(DoSyncRPC(
        &PgClientServiceProxy::ImportTxnSnapshot, req, resp,
        PggateRPC::kImportTxnSnapshot));
    RETURN_NOT_OK(ResponseStatus(resp));
    return std::move(resp.snapshot());
  }

  Status ClearExportedTxnSnapshots() {
    tserver::PgClearExportedTxnSnapshotsRequestPB req;
    tserver::PgClearExportedTxnSnapshotsResponsePB resp;
    req.set_session_id(session_id_);
    RETURN_NOT_OK(DoSyncRPC(
        &PgClientServiceProxy::ClearExportedTxnSnapshots, req, resp,
        PggateRPC::kClearExportedTxnSnapshots));
    return ResponseStatus(resp);
  }

  Result<tserver::PgActiveSessionHistoryResponsePB> ActiveSessionHistory() {
    tserver::PgActiveSessionHistoryRequestPB req;
    req.set_fetch_tserver_states(true);
    req.set_fetch_raft_log_appender_states(FLAGS_TEST_ash_fetch_wait_states_for_raft_log);
    req.set_fetch_flush_and_compaction_states(
        FLAGS_TEST_ash_fetch_wait_states_for_rocksdb_flush_and_compaction);
    req.set_fetch_cql_states(true);
    req.set_ignore_ash_and_perform_calls(true);
    req.set_export_wait_state_code_as_string(FLAGS_TEST_export_wait_state_names);
    req.set_sample_size(FLAGS_ysql_yb_ash_sample_size);
    tserver::PgActiveSessionHistoryResponsePB resp;

    RETURN_NOT_OK(proxy_.ActiveSessionHistory(req, &resp, PrepareController()));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Result<tserver::PgYCQLStatementStatsResponsePB> YCQLStatementStats() {
    tserver::PgYCQLStatementStatsRequestPB req;
    tserver::PgYCQLStatementStatsResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::YCQLStatementStats,
        req, resp, PggateRPC::kYCQLStatementStats));
    return resp;
  }

  Result<cdc::InitVirtualWALForCDCResponsePB> InitVirtualWALForCDC(
      const std::string& stream_id, const std::vector<PgObjectId>& table_ids,
      const std::unordered_map<uint32_t, uint32_t>& oid_to_relfilenode,
      const YbcReplicationSlotHashRange* slot_hash_range, uint64_t active_pid,
      const std::vector<PgOid>& publication_oids, bool pub_all_tables) {
    cdc::InitVirtualWALForCDCRequestPB req;

    req.set_session_id(session_id_);
    req.set_stream_id(stream_id);
    req.set_active_pid(active_pid);
    for (const auto& table_id : table_ids) {
      *req.add_table_id() = table_id.GetYbTableId();
    }

    if (FLAGS_enable_table_rewrite_for_cdcsdk_table) {
      for (const auto& e : oid_to_relfilenode) {
        req.mutable_oid_to_relfilenode()->emplace(e.first, e.second);
      }
    }

    if (FLAGS_ysql_yb_enable_implicit_dynamic_tables_logical_replication) {
      for (const auto& publication_oid : publication_oids) {
        req.add_publication_oid(publication_oid);
      }
      req.set_pub_all_tables(pub_all_tables);
    }

    if (FLAGS_ysql_yb_enable_consistent_replication_from_hash_range) {
      if (slot_hash_range != nullptr) {
        VLOG(1) << "Setting hash ranges in InitVirtualVWAL request - start_range: "
                << slot_hash_range->start_range << ", end_range: " << slot_hash_range->end_range;
        auto req_slot_range = req.mutable_slot_hash_range();
        req_slot_range->set_start_range(slot_hash_range->start_range);
        req_slot_range->set_end_range(slot_hash_range->end_range);
      } else {
        VLOG(1) << "No hash range constraints to be set in InitVirtualVWAL request";
      }
    }

    cdc::InitVirtualWALForCDCResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&CDCServiceProxy::InitVirtualWALForCDC,
        req, resp, PggateRPC::kInitVirtualWALForCDC));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Result<cdc::GetLagMetricsResponsePB> GetLagMetrics(
      const std::string& stream_id, int64_t* lag_metric) {
    cdc::GetLagMetricsRequestPB req;
    req.set_stream_id(stream_id);
    cdc::GetLagMetricsResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&CDCServiceProxy::GetLagMetrics,
        req, resp, PggateRPC::kGetLagMetrics));
    RETURN_NOT_OK(ResponseStatus(resp));
    *lag_metric = resp.lag_metric();
    return resp;
  }

  Result<cdc::UpdatePublicationTableListResponsePB> UpdatePublicationTableList(
      const std::string& stream_id, const std::vector<PgObjectId>& table_ids,
      const std::unordered_map<uint32_t, uint32_t>& oid_to_relfilenode) {
    cdc::UpdatePublicationTableListRequestPB req;
    req.set_session_id(session_id_);
    req.set_stream_id(stream_id);
    for (const auto& table_id : table_ids) {
      *req.add_table_id() = table_id.GetYbTableId();
    }

    if (FLAGS_enable_table_rewrite_for_cdcsdk_table) {
      for (const auto& e : oid_to_relfilenode) {
        req.mutable_oid_to_relfilenode()->emplace(e.first, e.second);
      }
    }

    cdc::UpdatePublicationTableListResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&CDCServiceProxy::UpdatePublicationTableList,
        req, resp, PggateRPC::kUpdatePublicationTableList));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Result<cdc::DestroyVirtualWALForCDCResponsePB> DestroyVirtualWALForCDC() {
    cdc::DestroyVirtualWALForCDCRequestPB req;
    req.set_session_id(session_id_);

    cdc::DestroyVirtualWALForCDCResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&CDCServiceProxy::DestroyVirtualWALForCDC,
        req, resp, PggateRPC::kDestroyVirtualWALForCDC));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Result<cdc::GetConsistentChangesResponsePB> GetConsistentChangesForCDC(
      const std::string& stream_id) {
    cdc::GetConsistentChangesRequestPB req;
    req.set_session_id(session_id_);
    req.set_stream_id(stream_id);

    cdc::GetConsistentChangesResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&CDCServiceProxy::GetConsistentChanges,
        req, resp, PggateRPC::kGetConsistentChanges));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Result<cdc::UpdateAndPersistLSNResponsePB> UpdateAndPersistLSN(
    const std::string& stream_id, YbcPgXLogRecPtr restart_lsn, YbcPgXLogRecPtr confirmed_flush) {
    cdc::UpdateAndPersistLSNRequestPB req;
    req.set_session_id(session_id_);
    req.set_stream_id(stream_id);
    req.set_restart_lsn(restart_lsn);
    req.set_confirmed_flush_lsn(confirmed_flush);

    cdc::UpdateAndPersistLSNResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(&CDCServiceProxy::UpdateAndPersistLSN,
        req, resp, PggateRPC::kUpdateAndPersistLSN));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Result<tserver::PgTabletsMetadataResponsePB> TabletsMetadata(bool local_only) {
    tserver::PgTabletsMetadataRequestPB req;
    req.set_local_only(local_only);
    tserver::PgTabletsMetadataResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::TabletsMetadata,
        req, resp, PggateRPC::kTabletsMetadata));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Result<std::string> GetTabletForKey(
      const std::string& table_id, const std::string& partition_key) {
    tserver::PgGetTabletForKeyRequestPB req;
    req.set_table_id(table_id);
    req.set_partition_key(partition_key);

    tserver::PgGetTabletForKeyResponsePB resp;
    RETURN_NOT_OK(DoSyncRPC(
        &PgClientServiceProxy::GetTabletForKey, req, resp, PggateRPC::kGetTabletForKey));
    RETURN_NOT_OK(ResponseStatus(resp));

    return resp.tablet_id();
  }

  Result<tserver::PgServersMetricsResponsePB> ServersMetrics() {
    tserver::PgServersMetricsRequestPB req;
    tserver::PgServersMetricsResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::ServersMetrics,
        req, resp, PggateRPC::kServersMetrics));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp;
  }

  Status SetCronLastMinute(int64_t last_minute) {
    tserver::PgCronSetLastMinuteRequestPB req;
    req.set_last_minute(last_minute);
    tserver::PgCronSetLastMinuteResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::CronSetLastMinute,
        req, resp, PggateRPC::kCronSetLastMinute));
    return ResponseStatus(resp);
  }

  Result<int64_t> GetCronLastMinute() {
    tserver::PgCronGetLastMinuteRequestPB req;
    tserver::PgCronGetLastMinuteResponsePB resp;

    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::CronGetLastMinute,
        req, resp, PggateRPC::kCronGetLastMinute));
    RETURN_NOT_OK(ResponseStatus(resp));
    return resp.last_minute();
  }

  Status GetYbSystemTableInfo(
      PgOid namespace_oid, std::string_view table_name, PgOid* oid, PgOid* relfilenode) {
    tserver::PgGetYbSystemTableInfoRequestPB req;
    tserver::PgGetYbSystemTableInfoResponsePB resp;
    req.set_namespace_oid(namespace_oid);
    req.set_table_name(table_name.data(), table_name.size());
    RETURN_NOT_OK(DoSyncRPC(
        &PgClientServiceProxy::GetYbSystemTableInfo, req, resp, PggateRPC::kGetYbSystemTableInfo));
    RETURN_NOT_OK(ResponseStatus(resp));
    *oid = resp.table_oid();
    *relfilenode = resp.relfilenode();
    return Status::OK();
  }

  Result<RemoteExecData> RemoteExec(
      std::string_view query, std::string_view database_name, std::string_view tserver_uuid,
      const std::vector<std::optional<std::string>>& params) {
    tserver::PgRemoteExecRequestPB req;
    RemoteExecData data;

    req.set_query(query.data(), query.size());
    req.set_tserver_uuid(tserver_uuid.data(), tserver_uuid.size());
    req.set_database_name(database_name.data(), database_name.size());

    for (const auto& p : params) {
      auto* param = req.add_params();
      if (p.has_value()) {
        param->set_value(*p);
      }
    }

    const auto [deadline, _] = timeouts_.GetDeadlineAndTimeoutForRPC<void>(
        CoarseMonoClock::now() +
        MonoDelta::FromMilliseconds(FLAGS_remote_pg_query_execution_rpc_timeout_ms));

    auto* controller = PrepareController<tserver::PgRemoteExecRequestPB>(deadline);
    RETURN_NOT_OK(DoSyncRPC(&PgClientServiceProxy::RemoteExec,
        req, data.resp, PggateRPC::kRemotePgExec, controller));

    RETURN_NOT_OK(ResponseStatus(data.resp));

    if (data.resp.reached_size_limit()) {
      LOG(WARNING) << "Reached max RPC size limit for remote pg exec query. "
                      "Received truncated response.";
    }

    if (data.resp.has_rows_sidecar()) {
      data.rows_data = VERIFY_RESULT(controller->ExtractSidecar(data.resp.rows_sidecar()));
    }
    return data;
  }

 private:
  std::string LogPrefix() const {
    return Format("Session id $0: ", session_id_);
  }

  template <typename T = void>
  rpc::RpcController* SetupController(
      rpc::RpcController* controller,
      CoarseTimePoint rpc_deadline = CoarseTimePoint()) {
    const auto [_, timeout] = timeouts_.GetDeadlineAndTimeoutForRPC<T>(rpc_deadline);
    controller->set_timeout(timeout);
    return controller;
  }

  template <typename T = void>
  rpc::RpcController* PrepareController(CoarseTimePoint rpc_deadline = CoarseTimePoint()) {
    controller_.Reset();
    return SetupController<T>(&controller_, rpc_deadline);
  }

  template <typename T = void>
  rpc::RpcController* PrepareController(rpc::RpcController* controller) {
    return controller;
  }

  rpc::RpcController* PrepareHeartbeatController() {
    heartbeat_controller_.Reset();
    // Should update the flag validator if the 1s grace period is changed.
    heartbeat_controller_.set_timeout(FLAGS_pg_client_heartbeat_interval_ms * 1ms - 1s);
    return &heartbeat_controller_;
  }

  template <class Proxy, class Req, class Resp>
  using SyncRPCFunc = Status (Proxy::*)(
      const Req&, Resp*, rpc::RpcController*) const;

  template <class Proxy, class Req, class Resp>
  Status DoSyncRPCImpl(
      Proxy& proxy, SyncRPCFunc<Proxy, Req, Resp> func, Req& req, Resp& resp,
      PggateRPC rpc_enum, rpc::RpcController* controller, ash::WaitStateCode wait_event) {

    const auto log_detail =
        yb_debug_log_docdb_requests &&
        std::ranges::any_of(kDebugLogRPCs, [rpc_enum](auto value) { return value == rpc_enum; });

    if (auto* step = MutableSessionStep(req); step && FLAGS_pg_client_session_use_workers) {
      session_commands_.MoveTo(*step);
    }

    LOG_IF_WITH_FUNC(INFO, log_detail) << GetTypeName<Req>() << ":\n " << req.ShortDebugString();

    auto watcher = wait_event_watcher_(wait_event, rpc_enum, 0 /* aux */);
    const auto s = (proxy.*func)(req, &resp, controller);

    LOG_IF_WITH_FUNC(INFO, log_detail)
        << GetTypeName<Resp>() << " response:\n"
        << "status " << s << "\n" << resp.ShortDebugString();

    RETURN_NOT_OK(CheckForPgInterrupts());

    return s;
  }

  template <class Proxy>
  Proxy& GetProxy() {
    if constexpr (std::same_as<Proxy, PgClientServiceProxy>) {
      return proxy_;
    } else {
      return local_cdc_service_proxy_;
    }
  }

  template <class Proxy, class Req, class Resp, class... Args>
  Status DoSyncRPC(
      SyncRPCFunc<Proxy, Req, Resp> func,
      Req& req, Resp& resp, PggateRPC rpc_enum, Args&&... args) {
    return DoSyncRPCImpl(
        GetProxy<Proxy>(), func, req, resp, rpc_enum,
        PrepareController<Req>(std::forward<Args>(args)...), ash::WaitStateCode::kWaitingOnTServer);
  }

  // Overload for when wait_event is specific enough and RPC name is not needed.
  template <class Proxy, class Req, class Resp, class... Args>
  Status DoSyncRPC(
      SyncRPCFunc<Proxy, Req, Resp> func,
      Req& req, Resp& resp, ash::WaitStateCode wait_event, Args&&... args) {
    return DoSyncRPCImpl(
        GetProxy<Proxy>(), func, req, resp, PggateRPC::kNoRPC,
        PrepareController<Req>(std::forward<Args>(args)...), wait_event);
  }

  std::optional<RobustLentObjectReference<docdb::ObjectLockSharedState>>
  GetObjectLockSharedState() {
    if (!FLAGS_enable_object_lock_fastpath) {
      return std::nullopt;
    }

    if (!session_shared_mem_) {
      LOG(WARNING) << "Not using object locking fastpath: session shared memory not ready";
      return std::nullopt;
    }

    auto lock_shared = session_shared_mem_->object_locking_data().get();
    if (!lock_shared) {
      LOG(WARNING) << "Not using object locking fastpath: locking shared memory not ready";
      return std::nullopt;
    }

    return std::make_optional(std::move(lock_shared));
  }

  struct ClusterConfig {
    std::atomic<int32_t> version{kUnknownClusterConfigVersion};
    std::mutex mutex;
    ReplicationInfoPB replication_info GUARDED_BY(mutex);
  };

  PgClientServiceProxy proxy_;
  CDCServiceProxy local_cdc_service_proxy_;

  rpc::RpcController controller_;
  uint64_t session_id_ = 0;
  uint64_t origination_ht_ = 0;

  rpc::Poller heartbeat_poller_;
  std::atomic<bool> heartbeat_running_{false};
  rpc::RpcController heartbeat_controller_;
  tserver::PgHeartbeatResponsePB heartbeat_resp_;
  std::optional<tserver::PgSessionSharedMemoryManager> session_shared_mem_;
  std::promise<Result<uint64_t>> create_session_promise_;
  std::array<int, 2> tablet_server_count_cache_;
  PgTimeout timeouts_;

  const WaitEventWatcher& wait_event_watcher_;

  std::optional<BigSharedMemoryDescriptor> big_shared_memory_;
  bool big_shared_memory_response_pending_ = false;
  ThreadSafeArena object_locks_arena_;
  RequestSequenceNum request_sequence_num_;
  PgSessionCommands session_commands_;
  ClusterConfig cluster_config_;
};

std::string DdlMode::ToString() const {
  return YB_STRUCT_TO_STRING(
      has_docdb_schema_changes, silently_altered_db, use_regular_transaction_block);
}

void DdlMode::ToPB(tserver::PgFinishTransactionRequestPB_DdlModePB* dest) const {
  dest->set_has_docdb_schema_changes(has_docdb_schema_changes);
  if (silently_altered_db) {
    dest->mutable_silently_altered_db()->set_value(*silently_altered_db);
  }
  dest->set_use_regular_transaction_block(use_regular_transaction_block);
}

PgClient::PgClient(
    const ProxyInitInfo& proxy_init_info,
    std::reference_wrapper<const WaitEventWatcher> wait_event_watcher,
    std::atomic<uint64_t>& seq_number, bool is_parallel_worker)
    : impl_(new Impl(proxy_init_info, wait_event_watcher, seq_number, is_parallel_worker)) {}

PgClient::~PgClient() = default;

Status PgClient::Start(rpc::Scheduler& scheduler, std::optional<uint64_t> session_id) {
  return impl_->Start(scheduler, session_id);
}

void PgClient::Interrupt() {
  impl_->Interrupt();
}

void PgClient::SetTimeout(int timeout_ms) {
  impl_->SetTimeout(timeout_ms);
}

void PgClient::SetOriginationHt(uint64_t origination_ht) {
  impl_->SetOriginationHt(origination_ht);
}

void PgClient::ClearTimeout() {
  impl_->ClearTimeout();
}

void PgClient::SetLockTimeout(int lock_timeout_ms) {
  impl_->SetLockTimeout(lock_timeout_ms);
}

uint64_t PgClient::SessionID() const { return impl_->SessionID(); }

void PgClient::PublishOldestReadPointSerialNo(uint64_t serial_no) {
  impl_->PublishOldestReadPointSerialNo(serial_no);
}

Result<PgTableDescPtr> PgClient::OpenTable(
    const PgObjectId& table_id, bool reopen, uint64_t min_ysql_catalog_version,
    master::IncludeHidden include_hidden) {
  return impl_->OpenTable(table_id, reopen, min_ysql_catalog_version, include_hidden);
}

Result<client::VersionedTablePartitionList> PgClient::GetTablePartitionList(
    const PgObjectId& table_id) {
  return impl_->GetTablePartitionList(table_id);
}

Status PgClient::FinishTransaction(
    Commit commit, const std::optional<DdlMode>& ddl_mode, uint64_t transaction) {
  return impl_->FinishTransaction(commit, ddl_mode, transaction);
}

Status PgClient::RunSessionCommands(tserver::PgPerformOptionsPB* options) {
  return impl_->RunSessionCommands(options);
}

PgSessionCommands& PgClient::session_commands() {
  return impl_->session_commands();
}

Result<tserver::PgListClonesResponsePB> PgClient::ListDatabaseClones() {
  return impl_->ListDatabaseClones();
}

Result<tserver::PgQueryAutoAnalyzeResponsePB> PgClient::QueryAutoAnalyze(PgOid db_oid) {
    return impl_->QueryAutoAnalyze(db_oid);
}

Status PgClient::ResetAutoAnalyzeMutationCounters(const PgObjectId& table_id) {
  return impl_->ResetAutoAnalyzeMutationCounters(table_id);
}


Result<master::GetNamespaceInfoResponsePB> PgClient::GetDatabaseInfo(uint32_t oid) {
  return impl_->GetDatabaseInfo(oid);
}

Result<PgClient::DbColocationInfo> PgClient::IsDatabaseColocated(uint32_t oid) {
  return impl_->IsDatabaseColocated(oid);
}

Result<bool> PgClient::PollVectorIndexReady(const PgObjectId& table_id) {
  return impl_->PollVectorIndexReady(table_id);
}

Result<std::pair<PgOid, PgOid>> PgClient::ReserveOids(
    PgOid database_oid, PgOid next_oid, uint32_t count) {
  return impl_->ReserveOids(database_oid, next_oid, count);
}

Result<PgOid> PgClient::GetNewObjectId(PgOid db_oid) {
  return impl_->GetNewObjectId(db_oid);
}

Result<bool> PgClient::IsInitDbDone() {
  return impl_->IsInitDbDone();
}

Result<uint64_t> PgClient::GetCatalogMasterVersion() {
  return impl_->GetCatalogMasterVersion();
}

Result<uint32_t> PgClient::GetXClusterRole(uint32_t db_oid) {
  return impl_->GetXClusterRole(db_oid);
}

Status PgClient::CreateSequencesDataTable() {
  return impl_->CreateSequencesDataTable();
}

Result<client::YBTableName> PgClient::DropTable(
    tserver::PgDropTableRequestPB* req, CoarseTimePoint deadline) {
  return impl_->DropTable(req, deadline);
}

Result<int> PgClient::WaitForBackendsCatalogVersion(
    tserver::PgWaitForBackendsCatalogVersionRequestPB* req, CoarseTimePoint deadline) {
  return impl_->WaitForBackendsCatalogVersion(req, deadline);
}

Status PgClient::BackfillIndex(
    tserver::PgBackfillIndexRequestPB* req, CoarseTimePoint deadline) {
  return impl_->BackfillIndex(req, deadline);
}

Status PgClient::StartTableBackfill(
    tserver::PgStartTableBackfillRequestPB* req, CoarseTimePoint deadline) {
  return impl_->StartTableBackfill(req, deadline);
}

Status PgClient::GetIndexBackfillProgress(
    const std::vector<PgObjectId>& index_ids,
    uint64_t* num_rows_read_from_table,
    double* num_rows_backfilled) {
  return impl_->GetIndexBackfillProgress(index_ids,
                                         num_rows_read_from_table,
                                         num_rows_backfilled);
}

std::optional<PgClient::ReplicationInfo> PgClient::RefreshClusterReplicationInfo(
    std::optional<int32_t> known_version) {
  return impl_->RefreshClusterReplicationInfo(known_version);
}

Result<yb::tserver::PgGetLockStatusResponsePB> PgClient::GetLockStatusData(
    const std::string& table_id, const std::string& transaction_id) {
  return impl_->GetLockStatusData(table_id, transaction_id);
}

Result<int32> PgClient::TabletServerCount(bool primary_only) {
  return impl_->TabletServerCount(primary_only);
}

Result<client::TabletServersInfo> PgClient::ListLiveTabletServers(bool primary_only) {
  return impl_->ListLiveTabletServers(primary_only);
}

Status PgClient::RollbackToSubTransaction(
    SubTransactionId id, tserver::PgPerformOptionsPB* options) {
  return impl_->RollbackToSubTransaction(id, options);
}

Result<tserver::PgRestartTransactionForRetryResponsePB> PgClient::RestartTransactionForRetry(
    tserver::PgPerformOptionsPB* options,
    tserver::PgRestartTransactionForRetryRequestPB::Kind kind) {
  return impl_->RestartTransactionForRetry(options, kind);
}

Status PgClient::ValidatePlacement(tserver::PgValidatePlacementRequestPB* req) {
  return impl_->ValidatePlacement(req);
}

Result<client::TableSizeInfo> PgClient::GetTableDiskSize(
    const PgObjectId& table_oid) {
  return impl_->GetTableDiskSize(table_oid);
}

Result<client::TableSizeInfo> PgClient::GetTableDiskSizeByYbTableId(
    const TableId& yb_table_id) {
  return impl_->GetTableDiskSizeByYbTableId(yb_table_id);
}

Status PgClient::InsertSequenceTuple(int64_t db_oid,
                                     int64_t seq_oid,
                                     uint64_t ysql_catalog_version,
                                     bool using_table_locks_globally,
                                     int64_t last_val,
                                     bool is_called) {
  return impl_->InsertSequenceTuple(
      db_oid, seq_oid, ysql_catalog_version, using_table_locks_globally, last_val, is_called);
}

Result<bool> PgClient::UpdateSequenceTuple(int64_t db_oid,
                                           int64_t seq_oid,
                                           uint64_t ysql_catalog_version,
                                           bool using_table_locks_globally,
                                           int64_t last_val,
                                           bool is_called,
                                           std::optional<int64_t> expected_last_val,
                                           std::optional<bool> expected_is_called) {
  return impl_->UpdateSequenceTuple(
      db_oid, seq_oid, ysql_catalog_version, using_table_locks_globally, last_val, is_called,
      expected_last_val, expected_is_called);
}

Result<std::pair<int64_t, int64_t>> PgClient::FetchSequenceTuple(int64_t db_oid,
                                                                 int64_t seq_oid,
                                                                 uint64_t ysql_catalog_version,
                                                                 bool using_table_locks_globally,
                                                                 uint32_t fetch_count,
                                                                 int64_t inc_by,
                                                                 int64_t min_value,
                                                                 int64_t max_value,
                                                                 bool cycle) {
  return impl_->FetchSequenceTuple(
      db_oid, seq_oid, ysql_catalog_version, using_table_locks_globally, fetch_count, inc_by,
      min_value, max_value, cycle);
}

Result<std::pair<int64_t, bool>> PgClient::ReadSequenceTuple(
    int64_t db_oid, int64_t seq_oid, std::optional<uint64_t> ysql_catalog_version,
    bool using_table_locks_globally, std::optional<uint64_t> read_time) {
  return impl_->ReadSequenceTuple(
      db_oid, seq_oid, ysql_catalog_version, using_table_locks_globally, read_time);
}

Status PgClient::DeleteSequenceTuple(int64_t db_oid, int64_t seq_oid) {
  return impl_->DeleteSequenceTuple(db_oid, seq_oid);
}

Status PgClient::DeleteDBSequences(int64_t db_oid) {
  return impl_->DeleteDBSequences(db_oid);
}

PerformResultFuture PgClient::PerformAsync(
    tserver::PgPerformOptionsPB* options, PgsqlOps&& operations, PgDocMetrics& metrics) {
  return impl_->PerformAsync(options, std::move(operations), metrics);
}

bool PgClient::TryAcquireObjectLockInSharedMemory(
    SubTransactionId subtxn_id, const YbcObjectLockId& pg_lock_id,
    docdb::ObjectLockFastpathLockType lock_type) {
  return impl_->TryAcquireObjectLockInSharedMemory(subtxn_id, pg_lock_id, lock_type);
}

bool PgClient::TryReleaseAllObjectLocksInSharedMemory() {
  return impl_->TryReleaseAllObjectLocksInSharedMemory();
}

bool PgClient::IsObjectLockSharedStateEnabled() {
  return impl_->IsObjectLockSharedStateEnabled();
}

Status PgClient::AcquireObjectLock(
    tserver::PgPerformOptionsPB* options, const YbcObjectLockId& lock_id, YbcObjectLockMode mode,
    bool is_session_lock, std::optional<PgTablespaceOid> tablespace_oid) {
  return impl_->AcquireObjectLock(options, lock_id, mode, is_session_lock, tablespace_oid);
}

Result<bool> PgClient::CheckIfPitrActive() {
  return impl_->CheckIfPitrActive();
}

Result<bool> PgClient::IsObjectPartOfXRepl(const PgObjectId& table_id) {
  return impl_->IsObjectPartOfXRepl(table_id);
}

Result<bool> PgClient::IsNamespacePartOfCDCSDK(uint32_t database_oid) {
  return impl_->IsNamespacePartOfCDCSDK(database_oid);
}

Result<TableKeyRanges> PgClient::GetTableKeyRanges(
    const PgObjectId& table_id, Slice lower_bound_key, Slice upper_bound_key,
    uint64_t max_num_ranges, uint64_t range_size_bytes, bool is_forward, uint32_t max_key_length) {
  return impl_->GetTableKeyRanges(
      table_id, lower_bound_key, upper_bound_key, max_num_ranges, range_size_bytes, is_forward,
      max_key_length);
}

Result<tserver::PgGetTserverCatalogVersionInfoResponsePB> PgClient::GetTserverCatalogVersionInfo(
    bool size_only, uint32_t db_oid) {
  return impl_->GetTserverCatalogVersionInfo(size_only, db_oid);
}

Result<tserver::PgGetTserverCatalogMessageListsResponsePB> PgClient::GetTserverCatalogMessageLists(
    uint32_t db_oid, uint64_t ysql_catalog_version, uint32_t num_catalog_versions) {
  return impl_->GetTserverCatalogMessageLists(db_oid, ysql_catalog_version, num_catalog_versions);
}

Result<tserver::PgSetTserverCatalogMessageListResponsePB> PgClient::SetTserverCatalogMessageList(
    uint32_t db_oid, bool is_breaking_change,
    uint64_t new_catalog_version, const std::optional<std::string>& message_list) {
  return impl_->SetTserverCatalogMessageList(db_oid, is_breaking_change,
                                             new_catalog_version, message_list);
}

Status PgClient::TriggerRelcacheInitConnection(const std::string& dbname) {
  return impl_->TriggerRelcacheInitConnection(dbname);
}

Status PgClient::EnumerateActiveTransactions(
    const ActiveTransactionCallback& callback, bool for_current_session_only) const {
  return impl_->EnumerateActiveTransactions(callback, for_current_session_only);
}

#define YB_PG_CLIENT_SIMPLE_METHOD_DEFINE(r, data, method) \
Status PgClient::method( \
    tserver::BOOST_PP_CAT(BOOST_PP_CAT(Pg, method), RequestPB)* req, \
    CoarseTimePoint deadline) { \
  return impl_->method(req, deadline); \
}

BOOST_PP_SEQ_FOR_EACH(YB_PG_CLIENT_SIMPLE_METHOD_DEFINE, ~, YB_PG_CLIENT_SIMPLE_METHODS);

Status PgClient::CancelTransaction(const unsigned char* transaction_id) {
  return impl_->CancelTransaction(transaction_id);
}

Result<tserver::PgCreateReplicationSlotResponsePB> PgClient::CreateReplicationSlot(
    tserver::PgCreateReplicationSlotRequestPB* req, CoarseTimePoint deadline) {
  return impl_->CreateReplicationSlot(req, deadline);
}

Result<tserver::PgListSlotEntriesResponsePB> PgClient::ListSlotEntries() {
  return impl_->ListSlotEntries();
}

Result<tserver::PgListReplicationSlotsResponsePB> PgClient::ListReplicationSlots() {
  return impl_->ListReplicationSlots();
}

Result<tserver::PgGetReplicationSlotResponsePB> PgClient::GetReplicationSlot(
    const ReplicationSlotName& slot_name) {
  return impl_->GetReplicationSlot(slot_name);
}

Result<std::string> PgClient::ExportTxnSnapshot(tserver::PgExportTxnSnapshotRequestPB* req) {
  return impl_->ExportTxnSnapshot(req);
}

Result<PgTxnSnapshotPB> PgClient::ImportTxnSnapshot(
    std::string_view snapshot_id, tserver::PgPerformOptionsPB&& options) {
  return impl_->ImportTxnSnapshot(snapshot_id, std::move(options));
}

Status PgClient::ClearExportedTxnSnapshots() { return impl_->ClearExportedTxnSnapshots(); }

Result<tserver::PgActiveSessionHistoryResponsePB> PgClient::ActiveSessionHistory() {
  return impl_->ActiveSessionHistory();
}

Result<tserver::PgYCQLStatementStatsResponsePB> PgClient::YCQLStatementStats() {
  return impl_->YCQLStatementStats();
}

Result<cdc::InitVirtualWALForCDCResponsePB> PgClient::InitVirtualWALForCDC(
    const std::string& stream_id, const std::vector<PgObjectId>& table_ids,
    const std::unordered_map<uint32_t, uint32_t>& oid_to_relfilenode,
    const YbcReplicationSlotHashRange* slot_hash_range, uint64_t active_pid,
    const std::vector<PgOid>& publication_oids, bool pub_all_tables) {
  return impl_->InitVirtualWALForCDC(
      stream_id, table_ids, oid_to_relfilenode, slot_hash_range, active_pid, publication_oids,
      pub_all_tables);
}

Result<cdc::GetLagMetricsResponsePB> PgClient::GetLagMetrics(
    const std::string& stream_id, int64_t* lag_metric) {
  return impl_->GetLagMetrics(stream_id, lag_metric);
}

Result<cdc::UpdatePublicationTableListResponsePB> PgClient::UpdatePublicationTableList(
    const std::string& stream_id, const std::vector<PgObjectId>& table_ids,
    const std::unordered_map<uint32_t, uint32_t>& oid_to_relfilenode) {
  return impl_->UpdatePublicationTableList(stream_id, table_ids, oid_to_relfilenode);
}

Result<cdc::DestroyVirtualWALForCDCResponsePB> PgClient::DestroyVirtualWALForCDC() {
  return impl_->DestroyVirtualWALForCDC();
}

Result<cdc::GetConsistentChangesResponsePB> PgClient::GetConsistentChangesForCDC(
    const std::string& stream_id) {
  return impl_->GetConsistentChangesForCDC(stream_id);
}

Result<cdc::UpdateAndPersistLSNResponsePB> PgClient::UpdateAndPersistLSN(
    const std::string& stream_id, YbcPgXLogRecPtr restart_lsn, YbcPgXLogRecPtr confirmed_flush) {
  return impl_->UpdateAndPersistLSN(stream_id, restart_lsn, confirmed_flush);
}

Result<tserver::PgTabletsMetadataResponsePB> PgClient::TabletsMetadata(bool local_only) {
  return impl_->TabletsMetadata(local_only);
}

Result<std::string> PgClient::GetTabletForKey(
    const std::string& table_id, const std::string& partition_key) {
  return impl_->GetTabletForKey(table_id, partition_key);
}

Result<tserver::PgServersMetricsResponsePB> PgClient::ServersMetrics() {
  return impl_->ServersMetrics();
}

Status PgClient::SetCronLastMinute(int64_t last_minute) {
  return impl_->SetCronLastMinute(last_minute);
}

Result<int64_t> PgClient::GetCronLastMinute() { return impl_->GetCronLastMinute(); }

Status PgClient::GetYbSystemTableInfo(
    PgOid namespace_oid, std::string_view table_name, PgOid* oid, PgOid* relfilenode) {
  return impl_->GetYbSystemTableInfo(namespace_oid, table_name, oid, relfilenode);
}

Result<RemoteExecData> PgClient::RemoteExec(
    std::string_view query, std::string_view database_name, std::string_view tserver_uuid,
    const std::vector<std::optional<std::string>>& params) {
  return impl_->RemoteExec(query, database_name, tserver_uuid, params);
}

template class pg_client::internal::ExchangeFuture<pg_client::internal::PerformData>;
template class pg_client::internal::ResultFuture<pg_client::internal::PerformData>;

}  // namespace yb::pggate
