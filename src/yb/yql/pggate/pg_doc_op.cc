//--------------------------------------------------------------------------------------------------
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
//--------------------------------------------------------------------------------------------------

#include "yb/yql/pggate/pg_doc_op.h"

#include <algorithm>

#include "yb/ash/wait_state.h"

#include "yb/client/yb_op.h"

#include "yb/common/pgsql_utils.h"
#include "yb/common/row_mark.h"

#include "yb/dockv/doc_key.h"

#include "yb/gutil/casts.h"
#include "yb/gutil/strings/escaping.h"

#include "yb/rpc/outbound_call.h"

#include "yb/util/lw_function.h"
#include "yb/util/random_util.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"

#include "yb/yql/pggate/pg_table.h"
#include "yb/yql/pggate/pg_tools.h"
#include "yb/yql/pggate/pggate_flags.h"
#include "yb/yql/pggate/util/pg_doc_data.h"
#include "yb/yql/pggate/util/ybc-internal.h"
#include "yb/yql/pggate/util/ybc_util.h"
#include "yb/yql/pggate/ybc_pggate.h"

DECLARE_uint64(rpc_max_message_size);
DECLARE_double(max_buffer_size_to_rpc_limit_ratio);
DEFINE_test_flag(uint64, doc_op_next_result_prefetching_delay_ms, 0,
                 "Delay before prefetching next portion of data.");

namespace yb::pggate {
namespace {

struct PgDocReadOpCachedHelper {
  PgTable dummy_table;
};

class PgDocReadOpCached : private PgDocReadOpCachedHelper, public PgDocOp {
 public:
  PgDocReadOpCached(const PgSessionPtr& pg_session, PrefetchedDataHolder data)
      : PgDocOp(pg_session, &dummy_table) {
    std::list<DocResult> results;
    for (const auto& d : *data) {
      results.emplace_back(d);
    }
    result_stream_ = std::make_unique<CachedPgDocOpFetchStream>(std::move(results));
    VLOG(3) << "Created CachedPgDocOpFetchStream";
  }

  Status FetchMoreResults() override {
    return STATUS(IllegalState, "FetchMoreResults is not valid for PgDocReadOpCached");
  }

  Status ExecuteInit(const YbcPgExecParameters* exec_params) override {
    return Status::OK();
  }

  Result<RequestSent> Execute(ForceNonBufferable force_non_bufferable) override {
    return RequestSent::kTrue;
  }

  bool IsWrite() const override {
    return false;
  }

 protected:
  Status DoPopulateByYbctidOps(const YbctidGenerator& generator, KeepOrder keep_order) override {
    return Status::OK();
  }

  Status DoPopulateMergeStreamRequests(
      MergeSortKeysPtr merge_sort_keys, PgTable& bind,
      InPermutationGenerator&& merge_streams) override {
    return STATUS(InternalError,
                  "DoPopulateMergeStreamRequests is not defined for PgDocReadOpCached");
  }

  Result<bool> DoCreateRequests() override {
    return STATUS(InternalError, "DoCreateRequests is not defined for PgDocReadOpCached");
  }

 private:
  Status CompleteProcessResponse() override {
    return STATUS(InternalError, "CompleteProcessResponse is not defined for PgDocReadOpCached");
  }
};

[[nodiscard]] inline ash::WaitStateCode ResolveWaitEventCode(
    TableType table_type, IsForWritePgDoc is_write) {
  switch (table_type) {
    case TableType::SYSTEM:
      return is_write ? ash::WaitStateCode::kCatalogWrite
                      : ash::WaitStateCode::kCatalogRead;
    case TableType::INDEX:
      return is_write ? ash::WaitStateCode::kIndexWrite
                      : ash::WaitStateCode::kIndexRead;
    case TableType::USER:
      return is_write ? ash::WaitStateCode::kTableWrite
                      : ash::WaitStateCode::kTableRead;
  }
  FATAL_INVALID_ENUM_VALUE(TableType, table_type);
}

Status UpdateMetricOnGettingResponse(
    const LWFunction<Status()>& getter, const PgDocResponse::MetricInfo& info,
    PgDocMetrics& metrics) {
  // Update session stats instrumentation for write requests only. Writes are buffered and flushed
  // asynchronously, and thus it is not possible to correlate wait/execution times directly with
  // the request. We update instrumentation for writes exactly once, after successfully sending an
  // RPC request to the underlying storage layer.
  if (info.is_write && info.is_buffered == IsOpBuffered::kTrue) {
    // For buffered writes, we only track the write request without timing.
    // Timing will be tracked when the buffer is actually flushed.
    metrics.WriteRequest(info.table_type);
    return getter();
  }
  // For non-buffered writes and reads, track timing information
  uint64_t wait_time = 0;
  RETURN_NOT_OK(metrics.CallWithDuration(getter, &wait_time));
  if (info.is_write) {
    // Non-buffered write: track both write and flush
    metrics.WriteRequest(info.table_type);
    metrics.FlushRequest(wait_time);
  } else {
    // Update session stats instrumentation only for read requests. Reads are executed
    // synchronously with respect to Postgres query execution, and thus it is possible to
    // correlate wait/execution times directly with the request. We update instrumentation for
    // reads exactly once, upon receiving a success response from the underlying storage layer.
    metrics.ReadRequest(info.table_type, wait_time);
  }
  return Status::OK();
}

Status UpdateMetricOnRequestBuffering(
    const PgDocResponse::MetricInfo& info, PgDocMetrics& metrics) {
  DCHECK(info.is_write);
  return UpdateMetricOnGettingResponse(
      make_lw_function([]() -> Status { return Status::OK(); }), info, metrics);
}

Result<PgDocResponse::Data> GetResponse(
    PgDocResponse::FutureInfo& future_info, PgSession& session) {
  PgDocResponse::Data result;
  const auto& metric_info = future_info.metrics;

  RETURN_NOT_OK(UpdateMetricOnGettingResponse(make_lw_function(
      [&result, &future = future_info.future, &metric_info, &session] () -> Status {
        auto event_watcher = session.StartWaitEvent(
            ResolveWaitEventCode(metric_info.table_type, metric_info.is_write),
            metric_info.relation_oid);
        result = VERIFY_RESULT(future.Get(session));
        return Status::OK();
      }),
      metric_info, session.metrics()));
  return result;
}

// Helper function to determine the type of relation that the given Pgsql operation is being
// performed on. This function classifies the operation into one of three buckets: system catalog,
// secondary index or user table requests.
[[nodiscard]] TableType ResolveRelationType(const PgsqlOp& op, const PgTableDesc& table) {
  if (table.schema().table_properties().is_ysql_catalog_table()) {
    // We don't distinguish between table reads and index reads for a catalog table.
    return TableType::SYSTEM;
  }

  // Check if we're making an index request.
  // Any request that lands on a secondary index table is treated as an index request, while
  // primary key lookups on the main table are treated as user table requests. No such distinction
  // is made for system catalog tables.
  // We make use of the following info to make this decision:
  // read_request().has_index_request() : is true for colocated secondary index requests.
  // table->isIndex() : is true for all secondary index writes and non-colocated secondary index
  //                    reads.
  return
      table.IsIndex() ||
      (op.is_read() && down_cast<const PgsqlReadOp&>(op).read_request().has_index_request())
          ? TableType::INDEX : TableType::USER;
}

bool IsActiveOp(const PgsqlOpPtr& op) {
  return DCHECK_NOTNULL(op)->is_active();
}

bool IsReadOp(const PgsqlOpPtr& op) {
  return DCHECK_NOTNULL(op)->is_read();
}

PgsqlReadOp& AsReadOp(const PgsqlOpPtr& op) {
  DCHECK(IsReadOp(op));
  return down_cast<PgsqlReadOp&>(*op);
}

LWPgsqlReadRequestPB& AsReadReq(const PgsqlOpPtr& op) {
  return AsReadOp(op).read_request();
}

// Returns a checker telling whether a ybctid satisfies the given request bound. The bound's kind
// is resolved once here, so the checker only compares the ybctid with the bound key.
// The checker compares bytes, and a ybctid never carries the table prefix that a colocated table's
// row bound does (#40821). With an int32 key the ybctid starts 0x48 and the bound 0x30, so every
// ybctid sorts above every upper bound. Remove the prefix so both sides use the ybctid format; the
// bound still names the same key, as DocDB decodes a bound with or without the prefix.
std::function<bool(Slice)> MakeBoundChecker(
    const LWPgsqlPartitionBound* bound, bool is_lower, Slice table_prefix) {
  if (!bound) {
    return [](Slice) { return true; };
  }
  DCHECK(!dockv::PartitionSchema::IsValidHashPartitionKeyBound(bound->key()));
  auto key = bound->key();
  if (key.starts_with(table_prefix)) {
    key.RemovePrefix(table_prefix.size());
  }
  if (is_lower) {
    if (bound->is_inclusive()) {
      return [key](Slice ybctid) { return ybctid >= key; };
    }
    return [key](Slice ybctid) { return ybctid > key; };
  }
  if (bound->is_inclusive()) {
    return [key](Slice ybctid) { return ybctid <= key; };
  }
  return [key](Slice ybctid) { return ybctid < key; };
}

// Values of a hash-column IN live in the nested condition built by PgColumn::SetSubExprs.
// An unexpected shape counts as one value so it is not treated as a multi-key scan.
size_t HashInValueCount(const LWPgsqlExpressionPB& expr) {
  const auto& operands = expr.condition().operands();
  if (operands.size() < 2 || !operands.back().has_condition()) {
    return 1;
  }
  return operands.back().condition().operands().size();
}

// The column_lists path walks the hash permutations to find the tablets they reach only when the
// product is at most this many permutations. A larger product is not walked: the read fans out to
// every tablet in the request range. At ~35ns per permutation hash, a walk to the cap takes ~0.6ms,
// about what one tablet the keys do not reach spends expanding the same product in DocDB.
constexpr size_t kHashColumnListsWalkCap = size_t{1} << 14;

// The copies of the column lists that a read sends to its tablets stay within this fraction of one
// RPC (rpc_max_message_size).
constexpr uint64_t kHashColumnListsRpcLimitDivisor = 4;

// Past this many bytes of column lists x tablets, sending and expanding the copies costs more
// than the round trips they save. On 3 nodes, reads up to ~0.8MB ran faster as column lists and
// reads from ~3MB ran slower.
constexpr size_t kHashColumnListsMaxBytes = 1_MB;

// Bytes a permutation tuple ROW(yb_hash_code, h1, ..., hn) adds beyond its hash values: its list
// elem and tuple_value framing (~5) and the yb_hash_code elem (~6).
constexpr size_t kHashPermutationOverheadBytes = 12;

// Estimated bytes of the whole product sent as permutation tuples. A tuple elem has the same
// framing as a list elem, so each column adds its average list elem size.
double HashPermutationsBytes(const LWPgsqlHashColumnListsPB& column_lists) {
  double num_permutations = 1;
  double permutation_bytes = kHashPermutationOverheadBytes;
  for (const auto& column_list : column_lists.column_list()) {
    const auto& list = column_list.list_value();
    const auto num_values = std::max<size_t>(list.elems().size(), 1);
    num_permutations *= num_values;
    permutation_bytes += static_cast<double>(list.SerializedSize()) / num_values;
  }
  return num_permutations * permutation_bytes;
}

// Every tablet a read reaches gets the whole column lists, while the permutation path splits the
// product across the tablets. So more tablets favor permutations and more columns favor the lists:
// use the lists only when their copies are smaller than the permutations. The requests for all
// tablets also go to the local tserver in one Perform RPC, so the copies stay within a fixed cap.
bool HashColumnListsWithinBudget(const LWPgsqlHashColumnListsPB& column_lists, size_t num_tablets) {
  const auto cap = std::min<uint64_t>(
      kHashColumnListsMaxBytes, FLAGS_rpc_max_message_size / kHashColumnListsRpcLimitDivisor);
  const auto lists_bytes = column_lists.SerializedSize() * std::max<size_t>(num_tablets, 1);
  return lists_bytes <= cap && lists_bytes < HashPermutationsBytes(column_lists);
}

} // namespace

//--------------------------------------------------------------------------------------------------

PgDocResponse::PgDocResponse(PerformFuture&& future, const MetricInfo& info)
    : holder_(std::in_place_type<FutureInfo>, std::move(future), info) {}

PgDocResponse::PgDocResponse(ProviderPtr provider)
    : holder_(std::move(provider)) {}

bool PgDocResponse::Valid() const {
  return std::holds_alternative<FutureInfo>(holder_)
      ? std::get<FutureInfo>(holder_).future.Valid()
      : static_cast<bool>(std::get<ProviderPtr>(holder_));
}

Result<PgDocResponse::Data> PgDocResponse::Get(PgSession& session) {
  DCHECK(Valid());
  if (std::holds_alternative<FutureInfo>(holder_)) {
    return GetResponse(std::get<FutureInfo>(holder_), session);
  }

  // Detach provider pointer after first usage to make PgDocResponse::Valid return false.
  ProviderPtr provider;
  std::get<ProviderPtr>(holder_).swap(provider);
  return provider->Get();
}

//--------------------------------------------------------------------------------------------------

PgDocOp::PgDocOp(const PgSessionPtr& pg_session, PgTable* table, const Sender& sender)
    : pg_session_(pg_session), table_(*table), sender_(sender) {}

Status PgDocOp::ExecuteInit(const YbcPgExecParameters *exec_params) {
  end_of_data_ = false;
  if (exec_params) {
    exec_params_ = *exec_params;
  }
  return Status::OK();
}

const YbcPgExecParameters& PgDocOp::ExecParameters() const {
  return exec_params_;
}

Result<RequestSent> PgDocOp::Execute(ForceNonBufferable force_non_bufferable) {
  // As of 09/25/2018, DocDB doesn't cache or keep any execution state for a statement, so we
  // have to call query execution every time.
  // - Normal SQL convention: Exec, Fetch, Fetch, ...
  // - Our SQL convention: Exec & Fetch, Exec & Fetch, ...
  // This refers to the sequence of operations between this layer and the underlying tablet
  // server / DocDB layer, not to the sequence of operations between the PostgreSQL layer and this
  // layer.
  if (end_of_data_) {
    return RequestSent(false);
  }
  RETURN_NOT_OK(SendRequest(force_non_bufferable));
  return RequestSent(response_.Valid());
}

Status PgDocOp::FetchMoreResults() {
  // If the execution has error, return without reading any rows.
  RETURN_NOT_OK(exec_status_);

  if (end_of_data_) {
    DCHECK(!HasActiveOps());
    return Status::OK();
  }

  // Send request now in case prefetching was suppressed.
  if (!response_.Valid()) {
    RETURN_NOT_OK(SendRequest());
  }

  // This may block until results are available
  const auto result_data = VERIFY_RESULT(response_.Get(*pg_session_));
  RETURN_NOT_OK(ProcessResponse(result_data));

  // In case ProcessResponse doesn't fail with an error
  // it should return non empty rows, copy paging info from the responses into requests
  // and set end_of_data_.
  if (end_of_data_ || suppress_next_result_prefetching_) {
    suppress_next_result_prefetching_ = false;
    return Status::OK();
  }

  // Prefetch next portion of data if needed.
  AtomicFlagSleepMs(&FLAGS_TEST_doc_op_next_result_prefetching_delay_ms);
  return SendRequest();
}

PgDocOpFetchStream& PgDocOp::ResultStream() {
  static CachedPgDocOpFetchStream dummy_stream({});
  return result_stream_ ? *result_stream_ : dummy_stream;
}

void PgDocOp::SetFetchedTargets(FetchedTargetsPtr targets) {
  targets_ = targets;
  if (result_stream_) {
    result_stream_->SetFetchedTargets(targets);
  }
}

Result<int32_t> PgDocOp::GetRowsAffectedCount() const {
  RETURN_NOT_OK(exec_status_);
  DCHECK(end_of_data_);
  return rows_affected_count_;
}

Result<PgsqlResponsePB::PgsqlOnConflictOutcome> PgDocOp::GetOnConflictOutcome() const {
  RETURN_NOT_OK(exec_status_);
  DCHECK(end_of_data_);
  return on_conflict_outcome_;
}

void PgDocOp::ResetResultStream() {
  if (result_stream_) {
    result_stream_->ResetOps();
  }
}

void PgDocOp::AddOpsToResultStream() {
  if (result_stream_) {
    result_stream_->ResetOps(pgsql_ops_);
  }
}

size_t PgDocOp::MoveInactiveOpsOutside() {
  return std::ranges::partition(pgsql_ops_, &IsActiveOp).begin() - pgsql_ops_.begin();
}

Status PgDocOp::SendRequest(ForceNonBufferable force_non_bufferable) {
  DCHECK(exec_status_.ok());
  DCHECK(!response_.Valid());
  exec_status_ = SendRequestImpl(force_non_bufferable);
  return exec_status_;
}

auto PgDocOp::ActiveOps() const {
  return pgsql_ops_ | std::views::take_while(&IsActiveOp);
}

bool PgDocOp::HasActiveOps() const {
  return !pgsql_ops_.empty() && pgsql_ops_.front()->is_active();
}

Status PgDocOp::SendRequestImpl(ForceNonBufferable force_non_bufferable) {
  // Populate collected information into protobuf requests before sending to DocDB.
  size_t active_op_count;
  do {
    active_op_count = VERIFY_RESULT(CreateRequests());
  } while (!active_op_count && !request_population_completed_);
  if (!active_op_count) {
    return Status::OK();
  }

  // Send at most "parallelism_level_" number of requests at one time.
  const auto send_count = std::min(parallelism_level_, active_op_count);

  uint64_t max_size = FLAGS_rpc_max_message_size * FLAGS_max_buffer_size_to_rpc_limit_ratio
                      / send_count;

  for (auto& read_req : ActiveOps() |
                        std::views::filter(&IsReadOp) |
                        std::views::transform(&AsReadReq)) {
    const auto req_size_limit = read_req.size_limit();
    if (req_size_limit > 0) {
      VLOG(2) << "Capping read op at size limit: " << max_size
              << " (from " << req_size_limit << ")";
    }

    // Cap the size limit if the size limit is unset or exceeds the maximum size.
    if (req_size_limit > max_size || req_size_limit == 0) {
        read_req.set_size_limit(max_size);
    }
  }

  auto is_write = IsForWritePgDoc(IsWrite());
  auto table_type = ResolveRelationType(**pgsql_ops_.data(), *table_);

  // Count read ops.  Write ops should be the same as write requests, so no need to track them.
  if (!is_write) {
    pg_session_->metrics().ReadOp(table_type, send_count);
  }

  VLOG(1) << "Number of " << table_type << " operations to send: " << send_count;
  response_ = VERIFY_RESULT(sender_(
      pg_session_.get(), {pgsql_ops_.begin(), send_count}, *table_,
      {HybridTime::FromPB(GetInTxnLimitHt()), force_non_bufferable}, is_write));
  if (!result_stream_) {
    // Default PgDocOpFetchStream
    result_stream_ = std::make_unique<ParallelPgDocOpFetchStream>(
        [this]() { return this->FetchMoreResults(); }, pgsql_ops_);
    if (targets_) {
      result_stream_->SetFetchedTargets(targets_);
    }
  }

  return Status::OK();
}

void PgDocOp::RecordRequestMetrics() {
  auto& metrics = pg_session_->metrics();
  for (const auto& op : ActiveOps()) {
    const auto* response = op->response();
    if (!(response && response->has_metrics())) {
      continue;
    }
    const auto& response_metrics = response->metrics();

    // Record the number of DocDB rows read.
    // Index Scans on secondary indexes in colocated tables need special handling: the target
    // table for such ops is the secondary index, however the scanned_table_rows field returns
    // the number of main table rows scanned scanned. Hence, if a request has both table and index
    // rows_scanned set, then we do not resolve the target table type. In all other cases, the
    // index_rows_scanned field is not populated and the table type can be resolved to figure out
    // the kind of rows scanned.
    if (!response_metrics.has_scanned_table_rows()) {
      continue;
    }

    if (table_->IsColocated() && response_metrics.has_scanned_index_rows()) {
      metrics.RecordStorageRowsRead(TableType::USER, response_metrics.scanned_table_rows());
      metrics.RecordStorageRowsRead(TableType::INDEX, response_metrics.scanned_index_rows());
    } else {
      metrics.RecordStorageRowsRead(
          ResolveRelationType(*op, *table_), response_metrics.scanned_table_rows());
    }
  }
}

Status PgDocOp::ProcessResponse(const Result<PgDocResponse::Data>& response) {
  VLOG(1) << __PRETTY_FUNCTION__ << ": Received response for request " << this;
  // Check operation status.
  DCHECK(exec_status_.ok());

  RecordRequestMetrics();

  exec_status_ = ProcessResponseImpl(response);
  return exec_status_;
}

Status PgDocOp::ProcessResponseImpl(const Result<PgDocResponse::Data>& response) {
  if (!response.ok()) {
    return response.status();
  }
  const auto& data = *response;
  RETURN_NOT_OK(ProcessCallResponse(*data.response));

  if (data.used_in_txn_limit) {
    GetInTxnLimitHt() = data.used_in_txn_limit.ToUint64();
  }
  return CompleteProcessResponse();
}

Status PgDocOp::ProcessCallResponse(const rpc::CallResponse& response) {
  // Process data coming from tablet server.

  rows_affected_count_ = 0;
  on_conflict_outcome_ = PgsqlResponsePB::PGSQL_ON_CONFLICT_OUTCOME_UNKNOWN;

  for (const auto& op : ActiveOps()) {
    auto* op_response = op->response();
    if (!op_response) {
      continue;
    }

    if (op_response->has_partition_list_version()) {
      table_->SetLatestKnownPartitionListVersion(op_response->partition_list_version());
    }

    rows_affected_count_ += op_response->rows_affected_count();
    if (op_response->has_on_conflict_outcome()) {
      on_conflict_outcome_ = op_response->on_conflict_outcome();
    }
    if (!op_response->has_rows_data_sidecar()) {
      continue;
    }

    // A single batch of requests almost always is directed to fetch data from a single tablet.
    // However, when tablets split, data can be sharded/distributed across multiple tablets.
    // Due to automatic tablet splitting, there can exist scenarios where a pgsql_operation prepares
    // a request for a single tablet before the split occurs and then a tablet can be split to
    // multiple tablets. Hence, a single pgsql_op would potentially end up fetching data from
    // multiple tablets.
    //
    // For example consider a query select * from table where i=1 order by j;
    // where there exists a secondary index table_i_j_idx (i HASH, j ASC). Since, there is an
    // ordering constraint, the ybctids are ordered on j;
    //     ybctid[partition 1] contains (ybctid_1, ybctid_3, ybctid_4)
    //     ybctid[partition 2] contains (ybctid_2, ybctid_6)
    //     ybctid[partition 3] contains (ybctid_5, ybctid_7)
    //
    // say partition 1 splits into partition 1.1 and partition 1.2
    // ybctid[partition 1.1] contains (ybctid_1, ybctid_4) -> pgsql_op for partition 1
    // ybctid[partition 1.2] contains (ybctid_3) -> pgsql_op partition 1 with paging state
    //
    // In order to match the ordering constraints between the request and the responses, we
    // obtain the orders of requests executed in each partition and send it along with the responses
    // so that pg_gate can send responses to the postgres layer in the correct order.

    auto rows_data = VERIFY_RESULT(response.GetSidecarHolder(op_response->rows_data_sidecar()));

    // rows_data contains the row count, as well as the row data received from the docdb in Slice
    // format. Since EmplaceOpDocResult already takes the slice and extracts the number of rows
    // received, we are using that get the row count and increment the metric with the row count.
    auto rows_received = VERIFY_RESULT(
        ResultStream().EmplaceOpDocResult(op, std::move(rows_data), *op_response));

    DCHECK_NOTNULL(pg_session_)->metrics().RecordStorageRowsReceived(
        ResolveRelationType(*op, *table_), rows_received);
  }

  return Status::OK();
}

uint64_t& PgDocOp::GetInTxnLimitHt() {
  return !IsWrite() && exec_params_.stmt_in_txn_limit_ht_for_reads
      ? *exec_params_.stmt_in_txn_limit_ht_for_reads
      : in_txn_limit_ht_;
}

Result<size_t> PgDocOp::CreateRequests() {
  if (!request_population_completed_) {
    if (VERIFY_RESULT(DoCreateRequests())) {
      request_population_completed_ = true;
    }
  }
  return CompleteRequests();
}

Result<bool> PgDocOp::PopulateByYbctidOps(const YbctidGenerator& generator, KeepOrder keep_order) {
  RETURN_NOT_OK(DoPopulateByYbctidOps(generator, keep_order));
  request_population_completed_ = true;
  if (HasActiveOps()) {
    RETURN_NOT_OK(CompleteRequests());
    return true;
  }
  return false;
}

Result<bool> PgDocOp::PopulateMergeStreamRequests(
    MergeSortKeysPtr merge_sort_keys, PgTable& bind, InPermutationGenerator&& merge_streams) {
  RETURN_NOT_OK(DoPopulateMergeStreamRequests(merge_sort_keys, bind, std::move(merge_streams)));
  request_population_completed_ = true;
  if (HasActiveOps()) {
    RETURN_NOT_OK(CompleteRequests());
    return true;
  }
  return false;
}

Result<size_t> PgDocOp::CompleteRequests() {
  size_t count = 0;
  for (const auto& op : ActiveOps()) {
    RETURN_NOT_OK(op->InitPartitionKey(*table_));
    ++count;
  }
  return count;
}

Result<PgDocResponse> PgDocOp::DefaultSender(
    PgSession* session, std::span<const PgsqlOpPtr> ops, const PgTableDesc& table,
    const PgSession::RunOptions& options, IsForWritePgDoc is_write) {
  PgDocResponse::MetricInfo metrics{
    ResolveRelationType(*ops.front(), table), is_write,
    IsOpBuffered(!options.force_non_bufferable), table.pg_table_id().object_oid};
  auto result = PgDocResponse{VERIFY_RESULT(session->RunAsync(ops, table, options)), metrics};
  if (!result.Valid()) {
    // session->RunAsync() calls PgSession::DoRunAsync() -> RunHelper::Flush().
    // RunHelper::Flush() returns PerformFuture() (empty constructor) when ops_info_.ops.Empty()
    // is true, meaning all operations were buffered. The empty PerformFuture makes
    // result.Valid() return false, indicating the operation was queued for later execution
    // rather than sent immediately. Buffered operations will have their flush requests
    // counted when the buffer is eventually flushed.
    // Operations flushing returns an invalid result.
    // when all operations are buffered and not performed immediately.
    // These ops will have their metrics counted when the buffer is flushed eventually.
    metrics.is_buffered = IsOpBuffered::kTrue;
    RETURN_NOT_OK(UpdateMetricOnRequestBuffering(metrics, session->metrics()));
  }
  return result;
}

//-------------------------------------------------------------------------------------------------

InExpressionWrapper InExpressionWrapper::Make(
    const PgTable& table, size_t idx, const LWPgsqlExpressionPB* expr) {
  if (expr->has_condition()) {
    const auto& front = expr->condition().operands().front();
    const auto& back = expr->condition().operands().back();
    std::vector<const LWPgsqlExpressionPB*> values;
    values.reserve(back.condition().operands().size());
    for (const auto& value : back.condition().operands()) {
      values.push_back(&value);
    }
    if (front.has_tuple()) {
      auto first_column_id = table->schema().first_column_id();
      std::vector<size_t> targets;
      targets.reserve(front.tuple().elems().size());
      for (const auto& lhs_elem : front.tuple().elems()) {
        targets.emplace_back(lhs_elem.column_id() - first_column_id);
      }
      return InExpressionWrapper(
          std::move(targets), std::move(values), &InExpressionWrapper::GetRowInValues);
    }
    return InExpressionWrapper({idx}, std::move(values), &InExpressionWrapper::GetInValue);
  }
  return InExpressionWrapper({idx}, {expr}, &InExpressionWrapper::GetSingleValue);
}

bool InExpressionWrapper::Next() {
  if (++pos_ == values_.size()) {
    pos_ = 0;
    return false;
  }
  return true;
}

void InExpressionWrapper::GetValues(std::vector<const LWQLValuePB*>* permutation) {
  (this->*GetValuesFn_)(permutation);
}

void InExpressionWrapper::GetSingleValue(std::vector<const LWQLValuePB*>* permutation) {
  (*permutation)[targets_[0]] = &values_[0]->value();
}

void InExpressionWrapper::GetInValue(std::vector<const LWQLValuePB*>* permutation) {
  (*permutation)[targets_[0]] = &values_[pos_]->value();
}

void InExpressionWrapper::GetRowInValues(std::vector<const LWQLValuePB*>* permutation) {
  auto val_it = values_[pos_]->value().tuple_value().elems().begin();
  for (const auto idx : targets_) {
    (*permutation)[idx] = &*val_it;
    ++val_it;
  }
}

InPermutationGenerator::InPermutationGenerator(
    PgTable& table,
    std::vector<InExpressionWrapper>&& source_exprs,
    std::vector<size_t>&& targets)
    : all_targets_(std::move(targets)),
      source_exprs_(std::move(source_exprs)),
      current_permutation_(table->num_key_columns(), nullptr) {}

size_t InPermutationGenerator::Size() {
  size_t result = 1;
  for (const auto& expr : source_exprs_) {
    result *= expr.Size();
  }
  return result;
}

const std::vector<const LWQLValuePB*>& InPermutationGenerator::NextPermutation() {
  DCHECK(!done_);
  for (auto& expr : source_exprs_) {
    expr.GetValues(&current_permutation_);
  }
  Next();
  return current_permutation_;
}

void InPermutationGenerator::Reset() {
  done_ = false;
  current_permutation_.assign(current_permutation_.size(), nullptr);
  for (auto& expr : source_exprs_) {
    expr.ResetPos();
  }
}

void InPermutationGenerator::Next() {
  DCHECK(!done_);
  for (auto& expr : source_exprs_) {
    if (expr.Next()) {
      return;
    }
  }
  done_ = true;
}

void InPermutationBuilder::AddExpression(size_t idx, const LWPgsqlExpressionPB* expr) {
  source_exprs_.push_back(InExpressionWrapper::Make(table_, idx, expr));
}

InPermutationGenerator InPermutationBuilder::Build() {
  std::vector<size_t> all_targets;
  for (const auto& expr : source_exprs_) {
    const auto& targets = expr.Targets();
    all_targets.insert(all_targets.end(), targets.begin(), targets.end());
  }
  std::sort(all_targets.begin(), all_targets.end());
  DCHECK(TargetsAreValid(all_targets));
  return InPermutationGenerator(table_, std::move(source_exprs_), std::move(all_targets));
}

bool InPermutationBuilder::TargetsAreValid(const std::vector<size_t>& all_targets) {
  // If there're more targets than keys, there are either duplicate targets, or non-key targets
  if (all_targets.size() > table_->num_key_columns()) {
    LOG(WARNING) << "Too many targets (" << all_targets.size() << ")";
    return false;
  }
  // All hash column must present
  for (size_t idx = 0; idx < table_->num_hash_key_columns(); ++idx) {
    if (all_targets[idx] != idx) {
      LOG(WARNING) << "Bad hash target: " << all_targets[idx] << " @ " << idx;
      return false;
    }
  }
  for (size_t idx = table_->num_hash_key_columns(); idx < all_targets.size(); ++idx) {
    // Targets must be keys
    if (all_targets[idx] >= table_->num_key_columns()) {
      LOG(WARNING) << "Target out of bounds: " << all_targets[idx] << " @ " << idx;
      return false;
    }
    // Targets must me sorted. Since all hash keys are already here as the first targets, this
    // also implicitly verifies that remaining targets are range keys.
    if (idx > 0 && all_targets[idx] <= all_targets[idx - 1]) {
      LOG(WARNING) << "Duplicate or out of order target: " << all_targets[idx]
                   << " after " << all_targets[idx - 1] << " @ " << idx;
      return false;
    }
  }
  return true;
}

//-------------------------------------------------------------------------------------------------

PgDocReadOp::PgDocReadOp(const PgSessionPtr& pg_session,
                         PgTable* table,
                         PgsqlReadOpPtr read_op)
    : PgDocOp(pg_session, table), read_op_(std::move(read_op)) {}

PgDocReadOp::PgDocReadOp(const PgSessionPtr& pg_session,
                         PgTable* table,
                         PgsqlReadOpPtr read_op,
                         const Sender& sender)
    : PgDocOp(pg_session, table, sender), read_op_(std::move(read_op)) {}

Status PgDocReadOp::ExecuteInit(const YbcPgExecParameters* exec_params) {
  RSTATUS_DCHECK(
      pgsql_ops_.empty() || !exec_params,
      IllegalState, "Exec params can't be changed for already created operations");
  RETURN_NOT_OK(PgDocOp::ExecuteInit(exec_params));
  if (!VERIFY_RESULT(SetScanBounds(table_, read_op_->read_request()))) {
    DCHECK(!HasActiveOps());
    end_of_data_ = true;
    return Status::OK();
  }

  read_op_->read_request().set_return_paging_state(true);
  RETURN_NOT_OK(SetRequestPrefetchLimit());
  SetBackfillSpec();
  SetRowMark();
  SetReadTimeForBackfill();
  return Status::OK();
}

Result<bool> PgDocReadOp::SetScanBounds(PgTable& table, LWPgsqlReadRequestPB& request) {
  if (table->schema().num_hash_key_columns() > 0) {
    // TODO: figure out if we can clarify bounds of a hash table scan
    return true;
  }
  VLOG_WITH_FUNC(4) << "Request: " << request.ShortDebugString();
  // A hacky way to handle merge sort case.
  // The range_column_values() may contain some IN conditions at this point to set up streams,
  // but client::GetRangePartitionBounds can't handle them.
  // So try to detect this case and skip bounds evaluation for now.
  // We are going to set the bounds for individual streams anyway.
  for (const auto& range_expr : request.range_column_values()) {
    if (range_expr.has_condition()) {
      VLOG_WITH_FUNC(4) << "Range expression has condition: " << range_expr.ShortDebugString();
      return true;
    }
  }
  std::vector<dockv::KeyEntryValue> lower_range_components, upper_range_components;
  RETURN_NOT_OK(client::GetRangePartitionBounds(
      table->schema(), request, &lower_range_components, &upper_range_components));
  if (lower_range_components.empty() && upper_range_components.empty()) {
    return true;
  }
  auto scan_range = PgReadRange(table_);
  if (!lower_range_components.empty()) {
    auto lower_bound = dockv::DocKey(table->schema(), std::move(lower_range_components));
    VLOG_WITH_FUNC(4) << "New lower bound: " << lower_bound.ToString();
    scan_range.SetDocKeyBound(lower_bound, true /* is_inclusive */, true /* is_lower */);
  }
  if (!upper_range_components.empty()) {
    auto upper_bound = dockv::DocKey(table->schema(), std::move(upper_range_components));
    VLOG_WITH_FUNC(4) << "New upper bound: " << upper_bound.ToString();
    scan_range.SetDocKeyBound(upper_bound, false /* is_inclusive */, false /* is_lower */);
  }
  return scan_range.ApplyBounds(request);
}

bool CouldBeExecutedInParallel(const LWPgsqlReadRequestPB& req) {
  if (req.index_request().has_vector_idx_options()) {
    // Executed in parallel on PgClient
    return false;
  }
  // At this time ordered scan requires tablet scan order, so they have to be done sequentially.
  // An unset direction means row order does not matter (NoMovementScanDirection on the PG side,
  // see create_index_path in pathnode.c).
  return !req.has_is_forward_scan();
}

bool CanPushHashColumnLists(const LWPgsqlReadRequestPB& req, bool hash_batching_enabled) {
  if (!yb_push_hash_column_lists_to_docdb) {
    return false;
  }
  // column_lists replaces the batched hash IN, so it follows the same switch: with
  // yb_enable_hash_batch_in off, each permutation is one request. Hash batching is also off under
  // SERIALIZABLE, which cannot lock many non-contiguous hash keys from one request.
  if (!hash_batching_enabled) {
    return false;
  }
  const auto& partition_column_values = req.partition_column_values();
  // Range and sequential scans have no hash binds.
  if (partition_column_values.empty()) {
    return false;
  }
  // column_lists does not return rows in key order: each tablet expands its keys in chunks and
  // the tablets are read in parallel. A scan that needs order has its direction set (see
  // create_index_path in pathnode.c) and stays on the permutation path.
  if (req.has_is_forward_scan()) {
    return false;
  }
  // A single hash key (WHERE h = 5) stays on the exact-key path: column_lists clears
  // partition_column_values, which is the read-intent key for FOR UPDATE/SHARE. An empty IN does
  // not arrive: ExecEvalScalarArrayOp returns false for an empty array, and YbBindSearchArray sets
  // quit_scan when YbCullArray leaves no elements, before ybcBindColumnCondIn.
  bool single_hash_key = true;
  for (const auto& col_expr : partition_column_values) {
    if (!col_expr.has_condition()) {
      continue;
    }
    // A correlated ROW(h1, h2, ...) IN (...) bind cannot be split into per-column lists. It uses
    // the tuple batching path.
    if (col_expr.condition().operands().front().has_tuple()) {
      return false;
    }
    if (HashInValueCount(col_expr) != 1) {
      single_hash_key = false;
    }
  }
  return !single_hash_key;
}

// Convert partition_column_values IN/equality expressions into compact per-column lists.
// The source expressions stay on the caller's arena; list elems are refs, not copies.
// A bind that is not a scalar or a non-empty IN is an error. An empty IN is rejected in scan-key
// binding and does not reach here.
Status InitHashColumnLists(
    ArenaList<LWPgsqlExpressionPB>& partition_column_values,
    LWPgsqlHashColumnListsPB& column_lists) {
  size_t col_idx = 0;
  for (auto& col_expr : partition_column_values) {
    if (col_expr.has_value()) {
      column_lists.add_column_list()->mutable_list_value()->mutable_elems()->push_back_ref(
          col_expr.mutable_value());
      ++col_idx;
      continue;
    }
    if (!col_expr.has_condition() || col_expr.condition().operands().size() < 2) {
      return STATUS_FORMAT(
          InvalidArgument, "Hash column bind $0 cannot be represented as a compact IN list",
          col_idx);
    }
    auto& cond = *col_expr.mutable_condition();
    auto& operands = *cond.mutable_operands();
    auto* list = column_lists.add_column_list()->mutable_list_value();
    // Equality is a scalar RHS. IN stores values as operands of a nested condition; calling
    // mutable_condition() on a scalar RHS would drop the bound.
    if (cond.op() == QL_OP_EQUAL) {
      if (!operands.back().has_value()) {
        return STATUS_FORMAT(
            InvalidArgument, "Hash column bind $0 cannot be represented as a compact IN list",
            col_idx);
      }
      list->mutable_elems()->push_back_ref(operands.back().mutable_value());
      ++col_idx;
      continue;
    }
    if (cond.op() != QL_OP_IN || !operands.back().has_condition() ||
        operands.back().condition().operands().empty()) {
      return STATUS_FORMAT(
          InvalidArgument, "Hash column bind $0 cannot be represented as a compact IN list",
          col_idx);
    }
    for (auto& value : *operands.back().mutable_condition()->mutable_operands()) {
      if (!value.has_value()) {
        return STATUS_FORMAT(
            InvalidArgument, "Hash column bind $0 cannot be represented as a compact IN list",
            col_idx);
      }
      list->mutable_elems()->push_back_ref(value.mutable_value());
    }
    ++col_idx;
  }
  return Status::OK();
}

Result<bool> PgDocReadOp::DoCreateRequests() {
  // All information from the SQL request has been collected and setup. This code populates
  // Protobuf requests before sending them to DocDB. For performance reasons, requests are
  // constructed differently for different statements.
  const auto& req = read_op_->read_request();
  // Use partition column values to filter out partitions without possible matches.
  // If there is a query with conditions on multiple partition columns, like
  // - SELECT * FROM sql_table WHERE hash_c1 IN (1, 2, 3) AND hash_c2 IN (4, 5, 6);
  // the function creates multiple requests for possible hash permutations / keys.
  // The requests are also configured to run in parallel.
  // When CanPushHashColumnLists() allows it, the hash binds go to DocDB as column_lists and pggate
  // only routes the permutations to the tablets they cover. After the first range the template
  // carries column_lists in place of the binds.
  if (!req.partition_column_values().empty() || req.has_column_lists()) {
    if (UseHashColumnLists() && !hash_column_lists_over_budget_) {
      const auto done = VERIFY_RESULT(PopulateHashColumnListsOps());
      if (!hash_column_lists_over_budget_) {
        return done;
      }
    }
    return PopulateNextHashPermutationOps();

  // There is no key values to filter out partitions, send requests to all of them.
  // Requests pushing down aggregates and/or filter expression tend to do more work on DocDB side,
  // so it takes longer to return responses, and Postgres side has generally less work to do.
  // Hence we optimize by sending multiple parallel requests to the tablets, allowing their
  // simultaneous processing.
  // Effect may be less than expected if the nodes are already heavily loaded and CPU consumption
  // is high, or selectivity of the filter is low.
  // Other concern than Postgres being a bottleneck, is an index scan over a range partitioned
  // table. Such scan is able to return rows ordered, and that order may be relied upon by upper
  // plan nodes, but parallel execution messes the order up. Here where we are preparing the
  // requests, we do not know if the query relies on the row order, we even may not be able to tell,
  // if we are doing sequential or primary key scan, hence we should not parallelize non-aggregate
  // scans on range partitioned tables.
  // TODO(GHI 13737): as explained above, explicitly indicate, if operation should return ordered
  // results.
  // A scan limited to one tablet by exec_params.partition_key must not go parallel: the parallel
  // path ignores the partition boundary, so a backfill's resume key would fall outside its tablet
  // and the backfill would never finish.
  } else if (!exec_params_.partition_key && CouldBeExecutedInParallel(req)) {
    return PopulateParallelSelectOps();
  } else {
    // No optimization.
    // Target partition boundaries do not intersect with request boundaries, no results
    if (exec_params_.partition_key && !VERIFY_RESULT(SetScanPartitionBoundary())) {
      return false;
    }
    ClonePgsqlOps(1);
    auto& read_op = GetReadOp(0);
    read_op.set_active(true);
    if (req.has_ybctid_column_value()) {
      const Slice& ybctid = req.ybctid_column_value().value().binary_value();
      const size_t partition = VERIFY_RESULT(table_->FindPartitionIndex(ybctid));
      return SetLowerUpperBound(&read_op.read_request(), partition);
    }
    return true;
  }
}

Status PgDocReadOp::DoPopulateByYbctidOps(const YbctidGenerator& generator, KeepOrder keep_order) {
  // NOTE on a typical process.
  // 1- Statement:
  //    SELECT xxx FROM <table> WHERE ybctid IN (SELECT ybctid FROM INDEX);
  //
  // 2- Select 1024 ybctids (prefetch limit) from INDEX.
  //
  // 3- Assign the selected ybctids to operators. A partition's operator is
  //    cloned from template_op_ when its first ybctid is assigned, so partitions that get no
  //    ybctids cost nothing.
  //
  // 4- Send requests to tablet servers to read data from <tab> associated with ybctid values.
  //
  // 5- Repeat step 2 thru 4 for the next batch of 1024 ybctids till done.
  end_of_data_ = false;
  InitializeYbctidOperators();
  VLOG(1) << "Row order " << (keep_order ? "is" : "is not") << " important";
  // The template carries the request bounds, so an out of bounds ybctid does not cause a clone.
  const auto& template_req = GetTemplateReadReq();
  dockv::KeyBytes table_prefix;
  dockv::DocKeyEncoder(&table_prefix).Schema(table_->schema());
  const auto satisfies_lower_bound = MakeBoundChecker(
      template_req.has_lower_bound() ? &template_req.lower_bound() : nullptr,
      /* is_lower= */ true, table_prefix.AsSlice());
  const auto satisfies_upper_bound = MakeBoundChecker(
      template_req.has_upper_bound() ? &template_req.upper_bound() : nullptr,
      /* is_lower= */ false, table_prefix.AsSlice());
  // This batch's operators, by partition. Operators left in pgsql_ops_ by a previous batch are
  // never assigned ybctids, as they may still be active.
  std::vector<PgsqlOpPtr> partition_ops(table_->GetPartitionListSize());
  const auto first_batch_op = pgsql_ops_.size();
  while (true) {
    const auto ybctid = generator.next();
    if (ybctid.empty()) {
      break;
    }
    if (!satisfies_lower_bound(ybctid) || !satisfies_upper_bound(ybctid)) {
      continue;
    }

    // Find partition. The partition index is the boundary order minus 1.
    // - For hash partitioning, we use hashcode to find the right index.
    // - For range partitioning, we pass partition key to seek the index.
    const auto partition = VERIFY_RESULT(table_->FindPartitionIndex(ybctid));
    // Assign ybctids to operators.
    auto& partition_op = partition_ops[partition];
    if (!partition_op) {
      CloneOnePgsqlOp();
      partition_op = pgsql_ops_.back();
      // For every read operation set partition boundary. In case a tablet is split between
      // preparing requests and executing them, DocDB will return a paging state for pggate to
      // continue till the end of current tablet is reached.
      // The ybctid is within both the request and the partition bounds, so they intersect.
      const auto range_non_empty =
          VERIFY_RESULT(SetLowerUpperBound(&AsReadReq(partition_op), partition));
      RSTATUS_DCHECK(
          range_non_empty, IllegalState, "Empty read range for partition $0", partition);
      partition_op->set_active(true);
    }
    auto& read_req = AsReadReq(partition_op);

    // Append ybctid and its order to batch_arguments.
    // The "ybctid" values are returned in the same order as the row in the IndexTable. To keep
    // track of this order, each argument is assigned an order-number.
    auto* batch_arg = read_req.add_batch_arguments();
    if (keep_order) {
      batch_arg->set_order(batch_row_ordering_counter_++);
    }
    auto* arg_value = batch_arg->mutable_ybctid()->mutable_value();
    arg_value->dup_binary_value(ybctid);

    // We must set "ybctid_column_value" in the request for the sake of rolling upgrades.
    // Servers before 2.15 will read only "ybctid_column_value" as they are not aware
    // of ybctid-batching.
    if (!read_req.has_ybctid_column_value() ||
        arg_value->binary_value() < read_req.ybctid_column_value().value().binary_value()) {
      read_req.mutable_ybctid_column_value()->mutable_value()
          ->ref_binary_value(arg_value->binary_value());
    }
  }

  // Lay out this batch's operators as when one was cloned per partition up front and
  // MoveInactiveOpsOutside() then moved the active ones to the front. That partition is not
  // stable, so repeat it over the per-partition slots to keep the order in which unordered reads
  // return rows.
  const auto used_ops = std::ranges::subrange(
      partition_ops.begin(),
      std::ranges::partition(partition_ops, [](const auto& op) { return op != nullptr; }).begin());
  pgsql_ops_.erase(pgsql_ops_.begin() + first_batch_op, pgsql_ops_.end());
  std::ranges::move(used_ops, std::back_inserter(pgsql_ops_));

  parallelism_level_ = pgsql_ops_.size();
  if (keep_order && !result_stream_) {
    result_stream_ = std::make_unique<MergingPgDocOpFetchStream<DocResult>>(
        [this]() { return this->FetchMoreResults(); }, pgsql_ops_);
    result_stream_->SetFetchedTargets(targets_);
    VLOG(3) << "Created MergingPgDocOpFetchStream";
  } else {
    AddOpsToResultStream();
  }

  // Done creating request, but not all partition or operator has arguments (inactive).
  MoveInactiveOpsOutside();

  // Sort each active partition's batch_arguments ascending by ybctid binary value when row
  // order isn't preserved by per-arg orders. This gives the server monotonic key access
  // (filter-block / data-block cache locality) while keeping wire order == processed order so
  // count-based pagination stays correct.
  // Sorting once at population time means paginated re-sends see an already-sorted suffix
  // (pop_front preserves relative order), so no work is redone on the wire.
  //
  // We must NOT sort when keep_order is set. Order tags are assigned in generator-traversal
  // order, and the client's k-way merge over per-partition response streams (priority_queue
  // keyed by row_orders_[head]) requires each stream to be monotonically non-decreasing in
  // its order tags. The server preserves that invariant by iterating wire-order; reordering
  // the wire by ybctid would scramble the tags within each stream and break the merge.
  if (!keep_order) {
    for (auto& read_req : ActiveOps() |
                          std::views::filter(&IsReadOp) |
                          std::views::transform(&AsReadReq)) {
      auto* args = read_req.mutable_batch_arguments();
      if (args->size() > 1) {
        args->sort([](const LWPgsqlBatchArgumentPB& a, const LWPgsqlBatchArgumentPB& b) {
          return a.ybctid().value().binary_value() < b.ybctid().value().binary_value();
        });
      }
    }
  }

  return Status::OK();
}

void PgDocReadOp::InitializeYbctidOperators() {
  if (!pgsql_op_arena_) {
    // First batch, create arena for operations
    DCHECK(pgsql_ops_.empty());
    pgsql_op_arena_ = SharedThreadSafeArena();
  }
  ResetInactivePgsqlOps();
}

Status PgDocReadOp::DoPopulateMergeStreamRequests(
    MergeSortKeysPtr merge_sort_keys, PgTable& bind, InPermutationGenerator&& merge_streams) {
  DCHECK(merge_sort_keys && !merge_sort_keys->empty());
  ClonePgsqlOps(merge_streams.Size());
  size_t active_op_count = 0;
  for (size_t idx = 0; idx < merge_streams.Size(); ++idx) {
    DCHECK(merge_streams.HasPermutation());
    auto& read_op = GetReadOp(idx);
    auto& read_req = read_op.read_request().has_index_request()
        ? *read_op.read_request().mutable_index_request()
        : read_op.read_request();
    read_req.mutable_range_column_values()->clear();
    if (VERIFY_RESULT(BindExprsRegular(bind, read_req, merge_streams.NextPermutation()))) {
      read_op.set_active(true);
      read_op.set_is_merge_stream(true);
      ++active_op_count;
    }
  }
  DCHECK(!merge_streams.HasPermutation());
  MoveInactiveOpsOutside();
  // We need a specialized result stream to handle responses from merge stream operations: in
  // addition to merging, it consumes the merge sort key columns that the responses carry.  That is
  // needed even if only one operation remains active: the default result stream cannot parse such
  // responses.  No active ops means no execution.
  if (active_op_count > 0) {
    DCHECK(!result_stream_);
    result_stream_ = std::make_unique<MergingPgDocOpFetchStream<PgDocResult>>(
        [this]() { return this->FetchMoreResults(); }, pgsql_ops_);
    result_stream_->SetFetchedTargets(targets_);
    result_stream_->SetMergeSortKeys(merge_sort_keys);
  }
  return Status::OK();
}

Result<bool> PgDocReadOp::BindExprsRegular(
    PgTable& table, LWPgsqlReadRequestPB& read_req, const QLValuePBs& values) {
  if (table->num_hash_key_columns() > 0) {
    std::span hash_values(values.begin(), table->num_hash_key_columns());
    auto hash = VERIFY_RESULT(table->partition_schema().PgsqlHashColumnCompoundValue(hash_values));
    PgReadRange scan_range(table);
    if (yb_allow_dockey_bounds) {
      RETURN_NOT_OK(scan_range.SetHashAndRangeValuesBound(
          hash, values, true /* is_inclusive */, true /* is_lower */));
      RETURN_NOT_OK(scan_range.SetHashAndRangeValuesBound(
          hash, values, true /* is_inclusive */, false /* is_lower */));
    } else {
      scan_range.SetHashCodeBound(hash, true /* is_inclusive */, true /* is_lower */);
      scan_range.SetHashCodeBound(hash, true /* is_inclusive */, false /* is_lower */);
    }
    if (!scan_range.ApplyBounds(read_req)) {
      return false;
    }
    read_req.mutable_partition_column_values()->clear();
    for (size_t index = 0; index < table->num_hash_key_columns(); ++index) {
      auto* partition_column_value = read_req.add_partition_column_values()->mutable_value();
      *partition_column_value = *values[index];
    }
  }

  for (size_t index = table->num_hash_key_columns(); index < table->num_key_columns(); ++index) {
    auto* elem = values[index];
    if (elem) {
      if (!read_req.has_condition_expr()) {
        read_req.mutable_condition_expr()->mutable_condition()->set_op(QL_OP_AND);
      }
      auto* op = read_req.mutable_condition_expr()->mutable_condition()->add_operands();
      auto* pgcond = op->mutable_condition();
      pgcond->set_op(QL_OP_EQUAL);
      pgcond->add_operands()->set_column_id(table.ColumnForIndex(index).id());
      *pgcond->add_operands()->mutable_value() = *elem;
    }
  }
  if (table->num_hash_key_columns() == 0) {
    return SetScanBounds(table, read_req);
  }
  return true;
}

Result<PgDocReadOp::PartitionBatch*> PgDocReadOp::EnsurePartitionBatch(
    PartitionBatches& partition_batches,
    const std::string& partition_key,
    const ReadOpProvider& read_op_provider,
    const PartitionOpInitFn& init_fn,
    size_t* unclassified) {
  auto partition = client::FindPartitionStartIndex(table_->GetPartitionList(), partition_key);
  DCHECK(partition < partition_batches.size());
  auto& batch = partition_batches[partition];
  if (batch.request_range && batch.request_range->IsEmpty()) {
    return nullptr;
  }
  if (batch.read_op) {
    return &batch;
  }
  if (unclassified) {
    --*unclassified;
  }
  PgReadRange request_range(table_);
  request_range.SetRequestBounds(GetTemplateReadReq());
  request_range.SetPartitionBounds(partition);
  // read_op_provider clones an op, so check the request bounds before taking one.
  if (request_range.IsEmpty()) {
    batch.request_range.emplace(std::move(request_range));
    return nullptr;
  }
  batch.read_op = &VERIFY_RESULT_REF(read_op_provider());
  auto& read_req = batch.read_op->read_request();
  // The clone carries the template bounds, which request_range already includes.
  const auto applied = request_range.ApplyBounds(read_req);
  DCHECK(applied);
  init_fn(batch, read_req);
  PgReadRange partition_range(table_);
  partition_range.SetPartitionBounds(partition);
  if (request_range != partition_range) {
    batch.request_range.emplace(std::move(request_range));
  }
  return &batch;
}

Result<bool> PgDocReadOp::PermutationInRequestRange(
    const PartitionBatch& batch, uint16_t hash_code, const QLValuePBs& values) {
  if (!batch.request_range) {
    return true;
  }
  // The hash permutation key generally is a range, keys with the same hash code and the hash
  // values, but different range values. It is a single value range if there's no range columns.
  // Skip the permutation if it is fully outside of the request range.
  PgReadRange permutation_range(table_);
  RETURN_NOT_OK(permutation_range.SetHashAndRangeValuesBound(
      hash_code, values, true /* is_inclusive */, true /* is_lower */));
  RETURN_NOT_OK(permutation_range.SetHashAndRangeValuesBound(
      hash_code, values, true /* is_inclusive */, false /* is_lower */));
  return batch.request_range->Intersects(permutation_range);
}

Result<bool> PgDocReadOp::BindExprsToBatch(
    PartitionBatches& partition_batches, const QLValuePBs& values,
    const ReadOpProvider& read_op_provider) {
  std::span hash_values(values.begin(), table_->num_hash_key_columns());
  auto partition_key = VERIFY_RESULT(table_->partition_schema().EncodePgsqlHash(hash_values));
  auto hash_code = table_->partition_schema().DecodeMultiColumnHashValue(partition_key);
  const auto init_fn = [this](PartitionBatch& batch, LWPgsqlReadRequestPB& read_req) {
    batch.rhs_values = InitHashPermutationBatch(read_req);
  };
  auto* partition_batch = VERIFY_RESULT(EnsurePartitionBatch(
      partition_batches, partition_key, read_op_provider, make_lw_function(init_fn)));
  if (!partition_batch) {
    return false;
  }
  if (!VERIFY_RESULT(PermutationInRequestRange(*partition_batch, hash_code, values))) {
    return false;
  }
  auto* mutable_rhs_values = partition_batch->rhs_values->mutable_value()->mutable_list_value();
  // Add new tuple with the hash code and the provided key values
  auto* tup_elements = mutable_rhs_values->add_elems()->mutable_tuple_value();
  auto* new_elem = tup_elements->add_elems();
  new_elem->set_int32_value(hash_code);
  for (auto* elem : values) {
    if (elem) {
      new_elem = tup_elements->add_elems();
      *new_elem = *elem;
    }
  }
  partition_batch->read_op->set_active(true);

  return true;
}

bool PgDocReadOp::IsHashBatchingEnabled() {
  if (PREDICT_FALSE(!is_hash_batched_.has_value())) {
    is_hash_batched_ = pg_session_->IsHashBatchingEnabled() && hash_permutations_->Size() > 1;
  }
  return *is_hash_batched_;
}

bool PgDocReadOp::IsBatchFlushRequired(size_t limit) const {
  return limit > 0 && pgsql_op_arena_ && pgsql_op_arena_->UsedBytes() > limit;
}

// Collect hash expressions to prepare for generating permutations.
InPermutationGenerator PgDocReadOp::InitializeHashPermutationStates() {
  InPermutationBuilder builder(table_);
  size_t c_idx = 0;
  for (const auto& col_expr : read_op_->read_request().partition_column_values()) {
    if (col_expr.expr_case() != PgsqlExpressionPB::EXPR_NOT_SET) {
      builder.AddExpression(c_idx, &col_expr);
    }
    ++c_idx;
  }
  return builder.Build();
}

Result<bool> PgDocReadOp::PopulateNextHashPermutationOps() {
  // Create permutation state, if it does not exist.
  // We keep permutation state between batches, but need operations cleanup
  // Permutations and operations are reset between parallel ranges, in this case we need to clone
  // a new set of operations.
  if (!hash_permutations_) {
    DCHECK(pgsql_ops_.empty());
    hash_permutations_.emplace(InitializeHashPermutationStates());
    // Setup arena to control memory footprint
    if (!pgsql_op_arena_) {
      pgsql_op_arena_ = SharedThreadSafeArena();
    }
  } else {
    ResetInactivePgsqlOps();
  }

  // Continue with operations if any are still in flight
  if (HasActiveOps()) {
    return false;
  }

  // Setup operations
  if (IsHashBatchingEnabled()) {
    DCHECK(pgsql_ops_.empty());
    PartitionBatches batches(table_->GetPartitionListSize());
    size_t limit = 0;
    if (exec_params_.work_mem > 0) {
      limit = pgsql_op_arena_->UsedBytes() + (implicit_cast<size_t>(exec_params_.work_mem) * 1024);
    }
    VLOG(4) << "arena size limit: " << limit;
    // Clone an op only when a permutation first reaches its tablet. The clones are not charged to
    // work_mem: the limit grows by what each clone takes from the arena.
    const auto op_provider = [this, &limit]() -> Result<PgsqlReadOp&> {
      const auto used_before = pgsql_op_arena_->UsedBytes();
      auto& op = CloneOnePgsqlOp();
      if (limit > 0) {
        limit += pgsql_op_arena_->UsedBytes() - used_before;
      }
      return op;
    };
    for (; hash_permutations_->HasPermutation(); ) {
      if (VERIFY_RESULT(BindExprsToBatch(
              batches, hash_permutations_->NextPermutation(), make_lw_function(op_provider))) &&
          IsBatchFlushRequired(limit)) {
        break;
      }
    }
    VLOG(4) << "arena size after bind: " << pgsql_op_arena_->UsedBytes();
    AddOpsToResultStream();
    parallelism_level_ = pgsql_ops_.size();
  } else {
    ClonePgsqlOps(std::min(hash_permutations_->Size(),
                           implicit_cast<size_t>(FLAGS_ysql_request_limit)));
    for (auto it = pgsql_ops_.begin();
         it != pgsql_ops_.end() && hash_permutations_->HasPermutation(); ++it) {
      if (VERIFY_RESULT(BindExprsRegular(
          table_, AsReadReq(*it), hash_permutations_->NextPermutation()))) {
        (**it).set_active(true);
      }
    }
  }

  MoveInactiveOpsOutside();
  return !hash_permutations_->HasPermutation();
}

LWPgsqlExpressionPB* PgDocReadOp::InitHashPermutationBatch(LWPgsqlReadRequestPB& read_req) {
  read_req.mutable_partition_column_values()->clear();
  if (!read_req.has_condition_expr()) {
    read_req.mutable_condition_expr()->mutable_condition()->set_op(QL_OP_AND);
  }
  auto& cond_bind_expr = *read_req.mutable_condition_expr()->mutable_condition()->add_operands();
  cond_bind_expr.mutable_condition()->set_op(QL_OP_IN);
  auto& add_targets = *cond_bind_expr.mutable_condition()->add_operands()->mutable_tuple();

  // ROW(YbHashCode, HashColumns, RangeColumns)
  auto& yb_hash_code = *add_targets.add_elems();
  yb_hash_code.set_column_id(kYbHashCodeColId);
  for (auto idx : hash_permutations_->Targets()) {
    add_targets.add_elems()->set_column_id(table_.ColumnForIndex(idx).id());
  }
  // RHS of IN condition
  return cond_bind_expr.mutable_condition()->add_operands();
}

bool PgDocReadOp::UseHashColumnLists() {
  if (PREDICT_TRUE(use_hash_column_lists_.has_value())) {
    return *use_hash_column_lists_;
  }
  use_hash_column_lists_ = CanPushHashColumnLists(
      read_op_->read_request(), pg_session_->IsHashBatchingEnabled());
  return *use_hash_column_lists_;
}

Result<bool> PgDocReadOp::ActivatePartitionForPermutation(
    PartitionBatches& partition_batches, const QLValuePBs& values,
    const ReadOpProvider& read_op_provider,
    size_t* unclassified) {
  std::span hash_values(values.begin(), table_->num_hash_key_columns());
  auto partition_key = VERIFY_RESULT(table_->partition_schema().EncodePgsqlHash(hash_values));
  // The clone copies column_lists from the template, so there is nothing to add.
  const auto init_fn = [](PartitionBatch& /*batch*/, LWPgsqlReadRequestPB& /*read_req*/) {};
  auto* partition_batch = VERIFY_RESULT(EnsurePartitionBatch(
      partition_batches, partition_key, read_op_provider, make_lw_function(init_fn), unclassified));
  if (!partition_batch) {
    return false;
  }
  if (partition_batch->request_range) {
    auto hash_code = table_->partition_schema().DecodeMultiColumnHashValue(partition_key);
    if (!VERIFY_RESULT(PermutationInRequestRange(*partition_batch, hash_code, values))) {
      return false;
    }
  }
  partition_batch->read_op->set_active(true);
  return true;
}

Result<bool> PgDocReadOp::PopulateHashColumnListsOps() {
  // The binds are converted once per op: the template then carries column_lists in their place,
  // and each clone copies the lists like the template's other fields. ResetPgsqlOps re-runs
  // DoCreateRequests for each PG parallel range, which reuses the lists. Clones go on
  // pgsql_op_arena_, which ResetPgsqlOps resets.
  if (!pgsql_op_arena_) {
    DCHECK(pgsql_ops_.empty());
    pgsql_op_arena_ = SharedThreadSafeArena();
  }
  auto& template_req = read_op_->read_request();
  if (!template_req.has_column_lists()) {
    auto* binds = template_req.mutable_partition_column_values();
    RETURN_NOT_OK(InitHashColumnLists(*binds, *template_req.mutable_column_lists()));
    hash_column_list_permutations_.emplace(InitializeHashPermutationStates());
    // DocDB takes either the hash binds or column_lists. The list elems and the permutation
    // generator point into the binds, which stay on the template's arena.
    hash_column_binds_.emplace(&binds->arena());
    hash_column_binds_->swap(binds);
  }
  // TODO(tsplit): what if table partition is changed during PgDocReadOp lifecycle?
  const auto& partition_keys = table_->GetPartitionList();
  auto& permutations = *hash_column_list_permutations_;
  permutations.Reset();

  // Pruning walks permutations until every tablet is classified. With randomly spread keys that
  // takes ~T ln T permutations (T tablets), but the keys of a batched nested loop batch often come
  // from a scan in hash order and reach only one or two tablets. The walk then visits the whole
  // product, and it is what keeps the read from sending ops to tablets that return no rows. So walk
  // any product up to kHashColumnListsWalkCap. A larger product fans out to every tablet. That is
  // safe: DocDB expands column_lists per tablet and a tablet with no matching permutation returns
  // no rows.
  const size_t num_partitions = partition_keys.size();
  const bool walk = permutations.Size() <= kHashColumnListsWalkCap;

  // Check the size budget before cloning anything. A fan-out reaches the tablets that the request
  // range overlaps. A walk reaches at most the tablets its permutations hash to, counted here
  // without cloning; the product is below walk_cap, so this pass is cheap.
  size_t num_tablets = 0;
  for (size_t partition = 0; partition < num_partitions; ++partition) {
    PgReadRange request_range(table_);
    request_range.SetRequestBounds(GetTemplateReadReq());
    request_range.SetPartitionBounds(partition);
    num_tablets += !request_range.IsEmpty();
  }
  if (walk) {
    std::vector<bool> hit(num_partitions);
    size_t num_hit = 0;
    while (permutations.HasPermutation() && num_hit < num_tablets) {
      const auto& values = permutations.NextPermutation();
      std::span hash_values(values.begin(), table_->num_hash_key_columns());
      const auto partition = client::FindPartitionStartIndex(
          partition_keys,
          VERIFY_RESULT(table_->partition_schema().EncodePgsqlHash(hash_values)));
      if (!hit[partition]) {
        hit[partition] = true;
        ++num_hit;
      }
    }
    permutations.Reset();
    num_tablets = std::min(num_tablets, num_hit);
  }
  const auto& column_lists = template_req.column_lists();
  if (!HashColumnListsWithinBudget(column_lists, num_tablets)) {
    VLOG(1) << "Hash column lists: " << column_lists.SerializedSize() << " bytes to "
            << num_tablets << " tablets, permutations ~" << HashPermutationsBytes(column_lists)
            << " bytes; using hash permutations";
    DCHECK(pgsql_ops_.empty());
    // The permutation path, which this op keeps from now on, reads the binds on the template.
    hash_column_binds_->swap(template_req.mutable_partition_column_values());
    template_req.clear_column_lists();
    hash_column_binds_.reset();
    hash_column_list_permutations_.reset();
    hash_column_lists_over_budget_ = true;
    return false;
  }

  PartitionBatches batches(partition_keys.size());
  size_t unclassified = batches.size();
  const auto op_provider = [this]() -> Result<PgsqlReadOp&> { return CloneOnePgsqlOp(); };
  const auto can_stop = [&batches, &unclassified]() {
    if (unclassified != 0) {
      return false;
    }
    // A covered tablet with a tighter request range may still be inactive: the classifying
    // permutation can fall outside that range while a later one falls inside. Keep walking
    // until every such tablet is activated (or permutations are exhausted).
    for (const auto& batch : batches) {
      if (batch.read_op && batch.request_range && !batch.read_op->is_active()) {
        return false;
      }
    }
    return true;
  };
  if (walk) {
    while (permutations.HasPermutation() && !can_stop()) {
      RETURN_NOT_OK(ActivatePartitionForPermutation(
          batches, permutations.NextPermutation(), make_lw_function(op_provider),
          &unclassified));
    }
  } else {
    VLOG(2) << "Hash column lists: " << permutations.Size() << " permutations over "
            << num_partitions << " tablets, cap " << kHashColumnListsWalkCap << "; fanning out";
    const auto init_fn = [](PartitionBatch& /*batch*/, LWPgsqlReadRequestPB& /*read_req*/) {};
    // A partition's start key maps back to that partition. EnsurePartitionBatch skips partitions
    // whose request range is empty. An op whose request range is narrower than its partition is
    // activated too: DocDB applies the request bounds.
    for (const auto& partition_key : partition_keys) {
      auto* batch = VERIFY_RESULT(EnsurePartitionBatch(
          batches, partition_key, make_lw_function(op_provider), make_lw_function(init_fn),
          &unclassified));
      if (batch) {
        batch->read_op->set_active(true);
      }
    }
  }
  // Match ClonePgsqlOps on the legacy hash-batch path: one Perform for every covered-tablet op.
  // ysql_select_parallelism is for range/aggregate scans, not this fan-out.
  parallelism_level_ = pgsql_ops_.size();

  // A covered tablet whose bounds turn out empty stays inactive. Move it out of the active prefix.
  MoveInactiveOpsOutside();
  AddOpsToResultStream();

  return true;
}

Result<bool> PgDocReadOp::PopulateParallelSelectOps() {
  SCHECK(read_op_->read_request().partition_column_values().empty(),
         IllegalState,
         "Request with non empty partition_column_values can't be parallelized");
  // Create batch operators, one per partition, to execute in parallel.
  // TODO(tsplit): what if table partition is changed during PgDocReadOp lifecycle before or after
  // the following line?
  ClonePgsqlOps(table_->GetPartitionListSize());
  // Set "parallelism_level_" to control how many operators can be sent at one time.
  //
  // TODO(neil) The calculation for this control variable should be applied to ALL operators, but
  // the following calculation needs to be refined before it can be used for all statements.
  auto parallelism_level = FLAGS_ysql_select_parallelism;
  if (parallelism_level < 0) {
    auto tserver_count = VERIFY_RESULT(pg_session_->pg_client().TabletServerCount(
        true /* primary_only */));

    // Establish lower and upper bounds on parallelism.
    int kMinParSelParallelism = 1;
    int kMaxParSelParallelism = 16;
    parallelism_level_ =
      std::min(std::max(tserver_count * 2, kMinParSelParallelism), kMaxParSelParallelism);
  } else {
    parallelism_level_ = parallelism_level;
  }

  // Get table partitions
  const auto& partition_keys = table_->GetPartitionList();
  SCHECK_EQ(partition_keys.size(), pgsql_ops_.size(), IllegalState,
            "Number of partitions and number of partition keys are not the same");

  // Create operations, one per partition, and apply partition boundaries to ther requests.
  // Activate operation if partition boundaries intersect with boundaries that may be already set.
  // If boundaries do not intersect the operation won't produce any result.
  for (size_t partition = 0; partition < partition_keys.size(); ++partition) {
    if (VERIFY_RESULT(SetLowerUpperBound(&GetReadReq(partition), partition))) {
      pgsql_ops_[partition]->set_active(true);
    }
  }

  MoveInactiveOpsOutside();

  return true;
}

// When postgres requests to scan a specific partition, set the partition parameter accordingly.
Result<bool> PgDocReadOp::SetScanPartitionBoundary() {
  // Boundary to scan from a given key to the end of its associated tablet.
  // - Lower: The given partition key (inclusive).
  // - Upper: Beginning of next tablet (not inclusive).
  SCHECK(exec_params_.partition_key != nullptr, Uninitialized, "expected non-null partition_key");

  // Seek the tablet of the given key.
  // TODO(tsplit): what if table partition is changed during PgDocReadOp lifecycle before or after
  // the following line?
  const auto& partition_keys = table_->GetPartitionList();
  auto partition_key = std::find(
      partition_keys.begin(), partition_keys.end(), a2b_hex(exec_params_.partition_key));
  RSTATUS_DCHECK(
      partition_key != partition_keys.end(), InvalidArgument, "invalid partition key given");
  auto partition = std::distance(partition_keys.begin(), partition_key);
  return SetLowerUpperBound(&read_op_->read_request(), partition);
}

Status PgDocReadOp::CompleteProcessResponse() {
  for (auto& read_op : ActiveOps() |
                       std::views::take(parallelism_level_) |
                       std::views::transform(&AsReadOp)) {
    // Check for completion.
    bool has_more_arg = false;
    auto& res = *read_op.response();
    auto& req = read_op.read_request();

    // Save the backfill_spec if tablet server wants to return it.
    if (res.is_backfill_batch_done()) {
      out_param_backfill_spec_ = res.backfill_spec().ToBuffer();
    } else if (read_op.PrepareNextRequest(exec_params_.yb_fetch_row_limit)) {
      has_more_arg = true;
    }

    // Check for batch execution.
    if (res.batch_arg_count() < static_cast<int64_t>(req.batch_arguments().size())) {
      has_more_arg = true;

      // Delete the executed arguments from batch and keep those that haven't been executed.
      for (auto i = res.batch_arg_count(); i-- > 0;) {
        req.mutable_batch_arguments()->pop_front();
      }

      // Due to rolling upgrade reason, we must copy the first batch_arg to the scalar arg.
      FormulateRequestForRollingUpgrade(&req);
    }

    if (!has_more_arg) {
      read_op.set_active(false);
    }
  }

  MoveInactiveOpsOutside();
  end_of_data_ =  !HasActiveOps() && request_population_completed_;

  if (exec_params_.out_param && has_out_param_backfill_spec()) {
    YbcPgExecOutParamValue value;
    value.bfoutput = out_param_backfill_spec();
    YBCGetPgCallbacks()->WriteExecOutParam(exec_params_.out_param, &value);
  }

  return Status::OK();
}

Status PgDocReadOp::SetRequestPrefetchLimit() {
  auto& req = read_op_->read_request();

  // Limits: 0 means 'unlimited'.
  uint64_t default_row_limit = exec_params_.yb_fetch_row_limit;
  uint64_t size_limit = exec_params_.yb_fetch_size_limit;
  uint64_t row_limit = default_row_limit;
  suppress_next_result_prefetching_ = false;

  // If plan limit is defined and lower than the default optimistically attempt to fetch exact
  // amount of data that the plan needs. Hence we apply the plan limit to the request and disable
  // prefetching to avoid sending second request.
  if (exec_params_.plan_limit > 0 &&
      (default_row_limit == 0 || exec_params_.plan_limit < default_row_limit)) {
    row_limit = exec_params_.plan_limit;
    suppress_next_result_prefetching_ = true;
  }

  req.set_limit(row_limit);
  req.set_size_limit(size_limit);

  VLOG(3) << __func__
          << " exec_params_.plan_limit=" << exec_params_.plan_limit
          << " exec_params_.yb_fetch_row_limit=" << exec_params_.yb_fetch_row_limit
          << " exec_params_.yb_fetch_size_limit=" << exec_params_.yb_fetch_size_limit
          << " row_limit=" << row_limit
          << " size_limit=" << size_limit
          << " suppress_next_result_prefetching_="
          << (suppress_next_result_prefetching_ ? "true" : "false");
  return Status::OK();
}

void PgDocReadOp::SetRowMark() {
  auto& req = read_op_->read_request();
  const auto row_mark_type = GetRowMarkType(&exec_params_);
  if (IsValidRowMarkType(row_mark_type)) {
    req.set_row_mark_type(row_mark_type);
    req.set_wait_policy(static_cast<yb::WaitPolicy>(exec_params_.docdb_wait_policy));
  } else {
    req.clear_row_mark_type();
  }
}

void PgDocReadOp::SetBackfillSpec() {
  auto& req = read_op_->read_request();

  if (exec_params_.bfinstr) {
    req.dup_backfill_spec(Slice(exec_params_.bfinstr));
  } else {
    req.clear_backfill_spec();
  }
}

void PgDocReadOp::SetReadTimeForBackfill() {
  if (exec_params_.backfill_read_time) {
    read_op_->read_request().set_is_for_backfill(true);
    read_op_->set_read_time(ReadHybridTime::FromUint64(exec_params_.backfill_read_time));
  }
}

void PgDocReadOp::ResetInactivePgsqlOps() {
  if (pgsql_ops_.empty()) {
    return;
  }
  if (pgsql_op_arena_ && !HasActiveOps()) {
    // All past operations are done, can perform full reset to release memory
    VLOG_WITH_FUNC(3) << "do full reset";
    ResetResultStream();
    pgsql_ops_.clear();
    pgsql_op_arena_->Reset(ResetMode::kKeepLast);
    return;
  }
  // Clear the existing requests.
  for (auto& read_req : std::views::reverse(pgsql_ops_) |
                        std::views::take_while(std::not_fn(&IsActiveOp)) |
                        std::views::transform(&AsReadReq)) {
    read_req.clear_ybctid_column_value();
    read_req.mutable_batch_arguments()->clear();
    read_req.clear_hash_code();
    read_req.clear_max_hash_code();
    read_req.clear_paging_state();
    read_req.clear_lower_bound();
    read_req.clear_upper_bound();
  }
}

Status PgDocReadOp::ResetPgsqlOps() {
  SCHECK(!HasActiveOps(), IllegalState, "Can't reset operations when some of them are active");
  // Discard outstanding results, if any
  result_stream_ = nullptr;
  // Request cleanup for recycling like in ResetInactivePgsqlOps isn't sufficient here
  pgsql_ops_.clear();
  if (pgsql_op_arena_) {
    pgsql_op_arena_->Reset(ResetMode::kKeepLast);
  }
  if (hash_permutations_) {
    hash_permutations_->Reset();
  }
  request_population_completed_ = false;
  return Status::OK();
}

void PgDocReadOp::FormulateRequestForRollingUpgrade(LWPgsqlReadRequestPB *read_req) {
  if (read_req->batch_arguments().empty()) {
    return;
  }

  // Copy first batch-argument to scalar arg because older server does not support batch arguments.
  auto& batch_arg = read_req->mutable_batch_arguments()->front();

  if (batch_arg.has_ybctid()) {
    read_req->ref_ybctid_column_value(batch_arg.mutable_ybctid());
  }

  if (!batch_arg.partition_column_values().empty()) {
    read_req->set_hash_code(batch_arg.hash_code());
    read_req->set_max_hash_code(batch_arg.max_hash_code());
    read_req->ref_partition_column_values(batch_arg.mutable_partition_column_values());
  }
}

PgsqlReadOp& PgDocReadOp::GetReadOp(size_t op_index) {
  DCHECK(op_index < pgsql_ops_.size());
  return AsReadOp(pgsql_ops_[op_index]);
}

LWPgsqlReadRequestPB& PgDocReadOp::GetReadReq(size_t op_index) {
  return GetReadOp(op_index).read_request();
}

Result<bool> PgDocReadOp::SetLowerUpperBound(LWPgsqlReadRequestPB* request, size_t partition) {
  auto scan_range = PgReadRange(table_);
  scan_range.SetPartitionBounds(partition);
  return scan_range.ApplyBounds(*request);
}

void PgDocReadOp::ClonePgsqlOps(size_t op_count) {
  // Allocate batch operator, one per partition.
  DCHECK_GT(op_count, 0);
  pgsql_ops_.reserve(op_count);
  while (pgsql_ops_.size() < op_count) {
    CloneOnePgsqlOp();
  }
  AddOpsToResultStream();
  // Set parallelism_level_ to maximum possible of operators to be executed at one time.
  parallelism_level_ = pgsql_ops_.size();
}

PgsqlReadOp& PgDocReadOp::CloneOnePgsqlOp() {
  DCHECK(!end_of_data_);
  const auto& arena = pgsql_op_arena_ ? pgsql_op_arena_ : GetSharedArena(read_op_);
  pgsql_ops_.push_back(read_op_->DeepCopy(arena));
  pgsql_ops_.back()->set_active(false);
  return AsReadOp(pgsql_ops_.back());
}

//--------------------------------------------------------------------------------------------------

PgDocWriteOp::PgDocWriteOp(const PgSessionPtr& pg_session,
                           PgTable* table,
                           PgsqlWriteOpPtr write_op)
    : PgDocOp(pg_session, table), write_op_(std::move(write_op)) {
}

Status PgDocWriteOp::CompleteProcessResponse() {
  end_of_data_ = true;
  return Status::OK();
}

Result<bool> PgDocWriteOp::DoCreateRequests() {
  // Setup a singular operator.
  pgsql_ops_.push_back(write_op_);
  pgsql_ops_.back()->set_active(true);
  AddOpsToResultStream();

  // Log non buffered request.
  VLOG_IF(1, response_.Valid()) << __PRETTY_FUNCTION__ << ": Sending request for " << this;
  return true;
}

void PgDocWriteOp::SetWriteTime(const HybridTime& write_time) {
  write_op_->SetWriteTime(write_time);
}

LWPgsqlWriteRequestPB& PgDocWriteOp::GetWriteOp(int op_index) {
  return down_cast<PgsqlWriteOp&>(*pgsql_ops_[op_index]).write_request();
}

PgDocOp::SharedPtr MakeDocReadOpWithData(
    const PgSessionPtr& pg_session, PrefetchedDataHolder data) {
  return std::make_shared<PgDocReadOpCached>(pg_session, std::move(data));
}

}  // namespace yb::pggate
