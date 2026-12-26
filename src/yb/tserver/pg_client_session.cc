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

#include "yb/tserver/pg_client_session.h"
#include "yb/tserver/pg_client_session_util.h"

#include <sys/types.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <mutex>
#include <optional>
#include <ostream>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "yb/client/batcher.h"
#include "yb/client/client.h"
#include "yb/client/client_utils.h"
#include "yb/client/error.h"
#include "yb/client/namespace_alterer.h"
#include "yb/client/session.h"
#include "yb/client/table.h"
#include "yb/client/table_alterer.h"
#include "yb/client/transaction.h"
#include "yb/client/transaction_manager.h"
#include "yb/client/yb_op.h"

#include "yb/common/cdr_metadata.h"
#include "yb/common/common.pb.h"
#include "yb/common/common_util.h"
#include "yb/common/pgsql_error.h"
#include "yb/common/ql_type.h"
#include "yb/common/ql_value.h"
#include "yb/common/row_mark.h"
#include "yb/common/schema.h"
#include "yb/common/transaction_error.h"
#include "yb/common/transaction_priority.h"
#include "yb/common/wire_protocol.h"

#include "yb/docdb/object_lock_shared_state.h"
#include "yb/docdb/object_lock_shared_state_manager.h"

#include "yb/dockv/doc_vector_id.h"
#include "yb/dockv/key_bytes.h"
#include "yb/dockv/partition.h"

#include "yb/master/master_ddl.pb.h"

#include "yb/rpc/lightweight_message.h"
#include "yb/rpc/messenger.h"
#include "yb/rpc/rpc_context.h"
#include "yb/rpc/rpc_header.pb.h"
#include "yb/rpc/serialization.h"
#include "yb/rpc/sidecars.h"
#include "yb/rpc/scheduler.h"

#include "yb/tserver/pg_client.messages.h"
#include "yb/tserver/pg_create_table.h"
#include "yb/tserver/pg_mutation_counter.h"
#include "yb/tserver/pg_response_cache.h"
#include "yb/tserver/pg_sequence_cache.h"
#include "yb/tserver/pg_session_guard.h"
#include "yb/tserver/pg_session_worker.h"
#include "yb/tserver/pg_shared_mem_pool.h"
#include "yb/tserver/pg_shared_mem_trace.h"
#include "yb/tserver/pg_table_cache.h"
#include "yb/tserver/service_util.h"
#include "yb/tserver/ts_local_lock_manager.h"
#include "yb/tserver/tserver_cgroup_manager.h"
#include "yb/tserver/tserver_shared_mem.h"
#include "yb/tserver/tserver_xcluster_context_if.h"
#include "yb/tserver/ysql_advisory_lock_table.h"

#include "yb/util/atomic.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/cast.h"
#include "yb/util/cgroups.h"
#include "yb/util/coding.h"
#include "yb/util/debug-util.h"
#include "yb/util/dist_trace.h"
#include "yb/util/enums.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/lw_function.h"
#include "yb/util/operation_counter.h"
#include "yb/util/pb_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/std_util.h"
#include "yb/util/string_util.h"
#include "yb/util/sync_point.h"
#include "yb/util/trace.h"
#include "yb/util/transit_owner.h"
#include "yb/util/write_buffer.h"
#include "yb/util/yb_pg_errcodes.h"

#include "yb/yql/pggate/util/pg_doc_data.h"

using namespace std::chrono_literals;

DEFINE_RUNTIME_bool(report_ysql_ddl_txn_status_to_master, true,
                    "If set, at the end of DDL operation, the TServer will notify the YB-Master "
                    "whether the DDL operation was committed or aborted");

DEFINE_NON_RUNTIME_bool(ysql_enable_table_mutation_counter, false,
                    "Enable counting of mutations on a per-table basis. These mutations are used "
                    "to automatically trigger ANALYZE as soon as the mutations of a table cross a "
                    "certain threshold (decided based on ysql_auto_analyze_tuples_threshold and "
                    "ysql_auto_analyze_scale_factor).");
TAG_FLAG(ysql_enable_table_mutation_counter, experimental);

DEFINE_RUNTIME_bool(ysql_ddl_transaction_wait_for_ddl_verification, true,
                    "If set, DDL transactions will wait for DDL verification to complete before "
                    "returning to the client. ");

DEFINE_RUNTIME_bool(use_tablespace_based_transaction_placement, false,
                    "Use tablespace-local locality will be used instead of region-local locality.");

// Postgres sends PgVectorReadOptionsPB.partition_key_prefixes only to its local tserver, and the
// per-tablet copies drop them, so the field never reaches a process of another version. The
// AutoFlag still keeps the routing off until the whole universe is upgraded.
DEFINE_RUNTIME_AUTO_bool(vector_index_enable_pk_routing, kLocalVolatile, false, true,
    "When a vector index query filters on the primary key (all hash columns, or a leading prefix "
    "of the range columns), only search the tablets that can hold the matching rows.");

DEFINE_RUNTIME_uint64(big_shared_memory_segment_session_expiration_time_ms, 5000,
    "Time to release unused allocated big memory segment from session to pool.");

DEFINE_RUNTIME_bool(xcluster_target_manual_override, false,
    "When set, arbitrary DDLs, DMLs, and sequence manipulation functions are allowed on an "
    "automatic-mode target database.  This is likely to cause data loss, so consult with "
    "YugabyteDB support before using.");
TAG_FLAG(xcluster_target_manual_override, hidden);

DEFINE_test_flag(bool, request_unknown_tables_during_perform, false,
    "Add several unknown tables while processing perfrom request. "
    "It is expected that opening of such tables will fail");

DEFINE_test_flag(bool, perform_ignore_pg_is_region_local, false,
    "Ignore the is_all_region_local field of PgPerformOptionsPB. The intended state is for "
    "everything to work when this field is not set, as the field is only left in for upgrade from "
    "older versions and to be removed in the future.");

DEFINE_test_flag(bool, force_initial_region_local, false,
    "Force transaction to start as region-local initially.");

DEFINE_test_flag(bool, fail_create_table_rpc, false,
    "Fail all create table requests received at PgClientSession layer.");

DEFINE_test_flag(bool, pause_session_lock_before_release, false,
    "Pause before releasing session object lock.");

DEFINE_test_flag(bool, fail_cached_connection_prefetch, false,
    "Fail the rounds of a connection start's prefetch that the cache gives a setter, with a "
    "snapshot-too-old error. PG then falls through its cached prefetch starters to the one that "
    "reads without the cache, which otherwise needs a real read to run out of snapshot three "
    "times over.");

DEFINE_test_flag(bool, pause_uncached_connection_prefetch, false,
    "Hold every round of a connection start's prefetch that carries no caching info, so a test "
    "can let another connection arrive while such a read is in flight. Pauses after the claim "
    "has been settled for the round, which is what that other connection reads.");

DEFINE_test_flag(bool, pause_perform_with_paging_state, false,
    "Pause Perform requests that contain a read operation with a "
    "paging state, until the flag is reset.");

DEFINE_test_flag(bool, pause_perform_with_packed_rows, false,
    "Pause Perform requests that contain a write operation with packed rows, until the flag is "
    "reset.");

DEFINE_test_flag(bool, pause_session_lock_after_release, false,
    "Pause after releasing session object lock.");

DEFINE_test_flag(bool, fail_write_perform_early, false,
    "Fail Perform requests with a write before their operations use the session, as an expired "
    "lease does.");

DEFINE_test_flag(bool, hold_write_perform_before_turn, false,
    "Keep Perform requests with a write from getting their turn until the flag is reset. Only for "
    "pg_client_session_use_workers.");

DEFINE_test_flag(uint64, shared_exchange_big_response_delay_ms, 0,
    "Delay before sending response that does not fit into the shared exchange buffer.");

DEFINE_test_flag(bool, perform_async_error, false,
    "Fail every Perform RPC when its response is sent, i.e. after the handler has already "
    "returned success.");

#ifdef __linux__
DECLARE_bool(enable_qos);
#endif

DECLARE_bool(enable_object_lock_fastpath);
DECLARE_bool(enforce_xcluster_guarded_lease);
DECLARE_bool(vector_index_dump_stats);
DECLARE_bool(yb_enable_cdc_consistent_snapshot_streams);
DECLARE_bool(ysql_serializable_isolation_for_ddl_txn);
DECLARE_bool(ysql_yb_enable_ddl_atomicity_infra);
DECLARE_bool(ysql_yb_allow_replication_slot_lsn_types);
DECLARE_bool(ysql_yb_allow_replication_slot_ordering_modes);
DECLARE_bool(ysql_yb_enable_advisory_locks);
DECLARE_bool(ysql_lease_reject_stale_ops);
DECLARE_bool(ysql_yb_ddl_transaction_block_enabled);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(ysql_yb_enable_ddl_savepoint_support);

DECLARE_string(ysql_sequence_cache_method);

DECLARE_uint64(rpc_max_message_size);

DECLARE_int32(tserver_yb_client_default_timeout_ms);
DECLARE_int32(txn_print_trace_every_n);
DECLARE_int32(txn_slow_op_threshold_ms);

METRIC_DEFINE_event_stats(server, pg_client_exchange_response_size,
    "The size of PgClient exchange response in bytes", yb::MetricUnit::kBytes,
    "The size of PgClient exchange response in bytes");
METRIC_DEFINE_event_stats(server, vector_index_fetch_us,
    "Time to fetch vector index results from tablets", yb::MetricUnit::kMicroseconds,
    "Time (microseconds) that query spent fetching list of vectors from tablets.");
METRIC_DEFINE_event_stats(server, vector_index_collect_us,
    "Time to collect vector index tablets results", yb::MetricUnit::kMicroseconds,
    "Time (microseconds) that query spent parsing vectors index tablets results.");
METRIC_DEFINE_event_stats(server, vector_index_reduce_us,
    "Time to reduce vector index results", yb::MetricUnit::kMicroseconds,
    "Time (microseconds) that query spent reducing list of vectors from tablets.");
METRIC_DEFINE_event_stats(server, vector_index_partitions_queried,
    "Tablets searched per vector index fetch", yb::MetricUnit::kRequests,
    "Number of tablets a vector index query sent a search to in one fetch round.");

namespace yb::tserver {
namespace {

YB_DEFINE_ENUM(PgClientSessionKind,
    (kPlain)(kAutonomousDdl)(kLegacyCatalog)(kSequence)(kPgSession)(kHistoricalRead));
YB_DEFINE_ENUM(GlobalObjectLocksReleaseMode, (kAsync)(kSync));

constexpr const size_t kPgSequenceLastValueColIdx = 2;
constexpr const size_t kPgSequenceIsCalledColIdx = 3;
const std::string kTxnLogPrefixTagSource("Session ");
client::LogPrefixName kTxnLogPrefixTag = client::LogPrefixName::Build<&kTxnLogPrefixTagSource>();

using UsedReadTimeApplier = std::function<void(client::TabletReadTime&&)>;

struct UsedReadTime {
  simple_spinlock lock;
  std::optional<client::TabletReadTime> data GUARDED_BY(lock);
  size_t signature GUARDED_BY(lock) = 0;
};

struct PendingUsedReadTime {
  UsedReadTime value;
  bool pending_update = false;
};

struct SessionData {
  client::YBSessionPtr session;
  client::YBTransactionPtr transaction;
};

struct SetupSessionResult {
  SessionData session_data;
  PgClientSessionKind kind = PgClientSessionKind::kPlain;
};

struct PgClientSessionOperation {
  std::shared_ptr<client::YBPgsqlOp> op;
  std::shared_ptr<LWPgsqlReadRequestPB> vector_index_read_request;
  // TODO(vector_index): Handle table-splitting when it will be supported.
  size_t partition_idx = 0;

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(partition_idx, vector_index_read_request, op);
  }
};

using PgClientSessionOperations = std::vector<PgClientSessionOperation>;

Status TryAppendTxnConflictOpIndex(
    const Status& status, const client::CollectedErrors& errors,
    const PgClientSessionOperations& ops) {
  DCHECK(!status.ok());
  if (GetTransactionErrorCode(status) != TransactionErrorCode::kNone && !ops.empty()) {
    for (const auto& error : errors) {
      if (GetTransactionErrorCode(error->status()) == TransactionErrorCode::kConflict) {
        const auto ops_begin = ops.begin();
        const auto ops_end = ops.end();
        const auto op_it = std::find_if(
            ops.begin(), ops_end,
            [failed_op = error->failed_op().SplitOrigin()](const auto& op) {
              return op.op.get() == failed_op;
            });

        if (PREDICT_FALSE(op_it == ops_end)) {
          LOG(DFATAL) << "Unknown operation failed with conflict";
          break;
        }

        return status.CloneAndAddErrorCode(OpIndex(op_it - ops_begin));
      }
    }
  }
  return status;
}

// Bring the shared two-argument overload into this scope alongside the ops-aware one below.
using tserver::CombineErrorsToStatus;

Status CombineErrorsToStatus(
    const client::CollectedErrors& errors, const Status& status,
    const PgClientSessionOperations& ops) {
  return errors.empty()
      ? status
      : TryAppendTxnConflictOpIndex(tserver::CombineErrorsToStatus(errors, status), errors, ops);
}

// Pauses a request which fetches a continuation page of a previous request. Allows tests to
// control the interleaving of the requests of a single catalog prefetching chain.
void MaybePauseReadWithPagingStateForTesting(const PgPerformRequestMsg& req) {
  if (PREDICT_TRUE(!ANNOTATE_UNPROTECTED_READ(FLAGS_TEST_pause_perform_with_paging_state))) {
    return;
  }

  for (const auto& op : req.ops()) {
    if (!op.has_read()) {
      continue;
    }
    // The paging state belongs to the innermost query of a nested request.
    const auto* read = &op.read();
    while (read->has_index_request()) {
      read = &read->index_request();
    }
    if (read->has_paging_state()) {
      TEST_PAUSE_IF_FLAG(TEST_pause_perform_with_paging_state);
      return;
    }
  }
}

void MaybePauseWriteWithPackedRowsForTesting(const PgPerformRequestMsg& req) {
  if (PREDICT_TRUE(!ANNOTATE_UNPROTECTED_READ(FLAGS_TEST_pause_perform_with_packed_rows))) {
    return;
  }

  for (const auto& op : req.ops()) {
    if (op.has_write() && !op.write().packed_rows().empty()) {
      TEST_PAUSE_IF_FLAG(TEST_pause_perform_with_packed_rows);
      return;
    }
  }
}

struct FetchedVector {
  uint64_t distance;
  RefCntSlice data;
  size_t partition_idx;

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(partition_idx, distance, data);
  }
};

struct VectorIndexQueryPartitionData {
  size_t number_of_vectors_returned_to_postgres = 0;
  size_t number_of_vectors_fetched_from_tablet = 0;
  // Fetched vectors that were dropped as not farther than max_fetched_distance.
  size_t number_of_vectors_dropped = 0;
  std::optional<uint64_t> max_fetched_distance;
  bool last_fetch_dropped = false;
  bool whether_all_vectors_was_fetched = false;

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(
        number_of_vectors_returned_to_postgres, number_of_vectors_fetched_from_tablet,
        number_of_vectors_dropped, max_fetched_distance, last_fetch_dropped,
        whether_all_vectors_was_fetched);
  }
};

class VectorIndexQuery {
 public:
  explicit VectorIndexQuery(std::reference_wrapper<const PgClientSessionMetrics> metrics)
      : metrics_(metrics) {}

  bool active() const {
    return active_;
  }

  bool IsContinuation(const PgsqlPagingStateMsg& paging_state) const {
    return paging_state.main_key() == id_.ToString();
  }

  Status Prepare(
      const ThreadSafeArenaPtr& arena, const LWPgsqlReadRequestPB& read_req,
      const client::YBTablePtr& table, PgClientSessionOperations& ops) {
    DCHECK(!active_);
    active_ = true;

    auto partitions = table->GetVersionedPartitions();
    RETURN_NOT_OK(UpdatePartitions(table->id(), *partitions));

    table_ = table;
    aggregated_metrics_.Clear();
    auto prefetch_size = read_req.index_request().vector_idx_options().prefetch_size();
    prefetch_size_ = prefetch_size < 0 ? std::numeric_limits<size_t>::max() : prefetch_size;

    const auto selected_partitions = SelectPartitions(
        read_req.index_request().vector_idx_options(), *table, partitions->keys);

    sidecars_ = std::make_unique<rpc::Sidecars>();
    const auto num_ops_before = ops.size();
    size_t partition_idx = 0;
    for (const auto& key : partitions->keys) {
      auto& partition_state = partitions_[partition_idx];
      if (!selected_partitions[partition_idx]) {
        // The partition can't hold rows matching the query. Marking it as fully fetched keeps
        // CouldFetchMore() from waiting for it.
        partition_state.whether_all_vectors_was_fetched = true;
      }
      VLOG_WITH_FUNC(4) << partition_idx << ": " << partition_state.ToString();
      if (NeedsFetch(partition_state)) {
        auto new_read_req = arena->NewArenaObject<LWPgsqlReadRequestPB>(read_req);
        new_read_req->dup_partition_key(key);
        auto& vector_idx_options = *new_read_req->mutable_index_request()
            ->mutable_vector_idx_options();
        vector_idx_options.set_num_top_vectors_to_remove(
            partition_state.number_of_vectors_fetched_from_tablet);
        // Tablets don't use the partition key prefixes, they only select the partitions above.
        vector_idx_options.mutable_partition_key_prefixes()->clear();
        auto read_op = std::make_shared<client::YBPgsqlReadOp>(
            table, arena, *sidecars_, new_read_req);
        ops.push_back(PgClientSessionOperation {
          .op = std::move(read_op),
          .vector_index_read_request = std::shared_ptr<LWPgsqlReadRequestPB>(arena, new_read_req),
          .partition_idx = partition_idx,
        });
      }
      ++partition_idx;
    }
    metrics_.vector_index_partitions_queried->Increment(ops.size() - num_ops_before);
    return_paging_state_ = read_req.return_paging_state();
    fetch_start_ = MonoTime::Now();

    return Status::OK();
  }

  Status ProcessResponse(
      const PgClientSessionOperations& ops, client::TabletReadTime* used_read_time,
      PgPerformResponseMsg& resp, rpc::Sidecars& sidecars) {
    VLOG_WITH_FUNC(4) << "Resp: " << resp.ShortDebugString();
    active_ = false;
    auto process_start_time = MonoTime::Now();

    MonoTime reduce_start_time;
    bool partitions_are_stale = false;
    const auto table_partition_list_version = table_->GetPartitionListVersion();
    if (partitions_version_ != table_partition_list_version) {
      LOG_WITH_FUNC(INFO) << Format(
          "Partition list version changed ($0 => $1), request results should be ignored",
          partitions_version_, table_partition_list_version);
      // If a paging state has not been requested, the PG layer will not retry the request,
      // so we must notify the user that the request needs to be retried explicitly.
      if (!return_paging_state_) {
        return STATUS(TryAgain, "Partition list was changed. Please retry the request");
      }

      // TODO(vector_index): it seems possible to refresh the batcher logic to retry vector index
      // query internally, as the PG layer does not track partitions list for a vector index.
      partitions_are_stale = true;
    }

    // If partitions became stale, it is required to return an empty response to let the PG
    // to retrigger the request transparently and to force partitions refresh by Prepare().
    if (!partitions_are_stale && !ops.empty()) {
      ProcessOperationsResponse(ops, used_read_time);
      reduce_start_time = MonoTime::Now();

      // TODO(vector_index): Actually "old" vectors already sorted.
      // So we could sort newly added vectors, then just merge with this first part.
      // Or even more advances, there are several sorted chunks in vectors.
      // Could merge them instead of full sort.
      std::ranges::sort(vectors_, [](const auto& lhs, const auto& rhs) {
        return lhs.distance < rhs.distance;
      });
    } else {
      reduce_start_time = process_start_time;
    }

    auto& responses = *resp.mutable_responses();
    auto& out_resp = *responses.Add();
    auto& write_buffer = sidecars.Start();

    // Rows are merged in order only while each partition that could have more has prefetch_size_
    // rows buffered. A partition left short by dropped rows could have nearer rows than those
    // buffered, so return nothing and requery it, which moves past the dropped rows. Other short
    // pages are returned: their requery may repeat itself and stall the query. The gate applies to
    // stale pages too: their buffered rows may be out of order as well.
    size_t response_size = std::min(prefetch_size_, vectors_.size());
    if (std::ranges::any_of(partitions_, [this](const auto& partition) {
      return partition.last_fetch_dropped && NeedsFetch(partition);
    })) {
      response_size = 0;
    }

    pggate::PgWire::WriteInt64(response_size, &write_buffer);
    for (size_t i = 0; i != response_size; ++i) {
      const auto& vector = vectors_[i];
      ++partitions_[vector.partition_idx].number_of_vectors_returned_to_postgres;
      out_resp.mutable_vector_index_distances()->push_back(vector.distance);
      write_buffer.Append(vector.data.AsSlice());
    }
    vectors_.erase(vectors_.begin(), vectors_.begin() + response_size);

    // TODO(vector_index): Check actual response status.
    out_resp.set_status(PgsqlResponsePB::PGSQL_STATUS_OK);
    out_resp.set_rows_data_sidecar(narrow_cast<int32_t>(sidecars.Complete()));
    out_resp.set_partition_list_version(table_partition_list_version);
    if (aggregated_metrics_.gauge_metrics_size() > 0 ||
        aggregated_metrics_.counter_metrics_size() > 0 ||
        aggregated_metrics_.event_metrics_size() > 0 ||
        aggregated_metrics_.has_scanned_table_rows() ||
        aggregated_metrics_.has_scanned_index_rows()) {
      *out_resp.mutable_metrics() = aggregated_metrics_;
    }
    if (return_paging_state_ && (CouldFetchMore() || partitions_are_stale)) {
      auto& paging_state = *out_resp.mutable_paging_state();
      paging_state.dup_table_id(table_->id());
      paging_state.dup_main_key(id_.ToString());
      if (used_read_time) {
        used_read_time->value.ToPB(paging_state.mutable_read_time());
      }
      VLOG_WITH_FUNC(3) << "Paging state: " << AsString(paging_state);
    }

    auto reduce_time = MonoTime::Now() - reduce_start_time;
    auto fetch_time = process_start_time - fetch_start_;
    auto collect_time = reduce_start_time - process_start_time;
    metrics_.vector_index_fetch_us->Increment(fetch_time.ToMicroseconds());
    metrics_.vector_index_collect_us->Increment(collect_time.ToMicroseconds());
    metrics_.vector_index_reduce_us->Increment(reduce_time.ToMicroseconds());
    LOG_IF(INFO, FLAGS_vector_index_dump_stats)
        << "VI_STATS: Fetch time: " << fetch_time.ToPrettyString()
        << ", collect time: " << collect_time.ToPrettyString()
        << ", reduce time: " << reduce_time.ToPrettyString();

    return Status::OK();
  }

  std::string ToString() const {
    return YB_CLASS_TO_STRING(active, id);
  }

 private:
  static boost::dynamic_bitset<> AllPartitions(size_t num_partitions) {
    boost::dynamic_bitset<> result(num_partitions);
    result.set();
    return result;
  }

  // Returns one bit per partition, set for the partitions that have to be searched.
  static boost::dynamic_bitset<> SelectPartitions(
      const LWPgVectorReadOptionsPB& options, const client::YBTable& table,
      const client::TablePartitionList& partitions) {
    if (options.partition_key_prefixes().empty() ||
        !FLAGS_vector_index_enable_pk_routing ||
        partitions.size() <= 1) {
      return AllPartitions(partitions.size());
    }
    boost::dynamic_bitset<> selected(partitions.size());
    for (const auto& prefix : options.partition_key_prefixes()) {
      auto status = client::SelectPartitionsForPartitionKeyPrefix(partitions, prefix, selected);
      if (!status.ok()) {
        // Searching all partitions is always correct, so don't fail the query.
        LOG_WITH_FUNC(DFATAL) << "Failed to route vector index query of " << table.id() << ": "
                              << status;
        return AllPartitions(partitions.size());
      }
    }
    VLOG_WITH_FUNC(2) << "Selected partitions: " << selected;
    return selected;
  }

  size_t CalculateNumVectorSentToPg() const {
    DCHECK(!partitions_.empty());
    return std::accumulate(
        partitions_.begin(), partitions_.end(), /* initial value = */ 0,
        [](size_t sum, const auto& partition) {
          return sum + partition.number_of_vectors_returned_to_postgres;
        });
  }

  void ResetPartitions(const client::VersionedTablePartitionList& table_partitions) {
    partitions_.clear();
    partitions_.resize(table_partitions.keys.size());
    partitions_version_ = table_partitions.version;
    VLOG_WITH_FUNC(2) << AsString(table_partitions);
  }

  Status UpdatePartitions(
      const TableId& table_id, const client::VersionedTablePartitionList& table_partitions) {
    if (partitions_.empty()) {
      ResetPartitions(table_partitions);
      return Status::OK();
    }

    // Sanity check to make sure table is the same.
    DCHECK_EQ(table_->id(), table_id);
    DCHECK_LE(partitions_version_, table_partitions.version);

    // No update is required if partition version hasn't been changed. Only sanity checks.
    if (partitions_version_ == table_partitions.version) {
      DCHECK_EQ(partitions_.size(), table_partitions.keys.size());
      return Status::OK();
    }

    // Partitions has been updated due to a split operation. Let's try to refresh partitions
    // if nothing got sent to PG layer. Otherwise, an error should be returned to notify
    // the user that the request retry is required.
    const auto num_vectors_sent_to_pg = CalculateNumVectorSentToPg();
    LOG_WITH_FUNC(INFO) << Format(
        "Partitions version changed ($0 => $1), num vectors sent to PG: $2",
        partitions_version_, table_partitions.version, num_vectors_sent_to_pg);

    // Currently, there's no way to correctly update the paging state if a partition has been split,
    // so an error is returned to the PG layer to notify the user to retry the entire request.
    // However, if no vectors have been returned to PG yet, we can try to tolerate the split and
    // just refresh the partitions.
    if (num_vectors_sent_to_pg > 0) {
      return STATUS(TryAgain, "Partition list changed. Please retry the request");
    }

    // We don't expect any vector to be stored.
    LOG_IF_WITH_FUNC(DFATAL, !vectors_.empty()) <<
        "No vector are expected, current number of vectors: " << vectors_.size();
    vectors_.clear();

    ResetPartitions(table_partitions);
    return Status::OK();
  }

  // Whether the partition could have more rows and has fewer than prefetch_size_ buffered.
  bool NeedsFetch(const VectorIndexQueryPartitionData& partition) const {
    return !partition.whether_all_vectors_was_fetched &&
           partition.number_of_vectors_fetched_from_tablet - partition.number_of_vectors_dropped
               - partition.number_of_vectors_returned_to_postgres < prefetch_size_;
  }

  bool CouldFetchMore() const {
    if (!vectors_.empty()) {
      return true;
    }
    auto pred = [](const auto& partition) {
      return !partition.whether_all_vectors_was_fetched;
    };
    return std::ranges::any_of(partitions_, pred);
  }

  void ProcessOperationsResponse(
      const PgClientSessionOperations& ops, client::TabletReadTime* used_read_time) {
    for (const auto& op : ops) {
      auto op_sidecars = sidecars_->Extract(*op.op->sidecar_index());
      auto& op_resp = op.op->response();
      if (op_resp.has_metrics()) {
        for (const auto& metric : op_resp.metrics().gauge_metrics()) {
          *aggregated_metrics_.add_gauge_metrics() = metric.ToGoogleProtobuf();
        }
        for (const auto& metric : op_resp.metrics().counter_metrics()) {
          *aggregated_metrics_.add_counter_metrics() = metric.ToGoogleProtobuf();
        }
        for (const auto& metric : op_resp.metrics().event_metrics()) {
          *aggregated_metrics_.add_event_metrics() = metric.ToGoogleProtobuf();
        }
        if (op_resp.metrics().has_scanned_table_rows()) {
          aggregated_metrics_.set_scanned_table_rows(
              aggregated_metrics_.scanned_table_rows() + op_resp.metrics().scanned_table_rows());
        }
        if (op_resp.metrics().has_scanned_index_rows()) {
          aggregated_metrics_.set_scanned_index_rows(
              aggregated_metrics_.scanned_index_rows() + op_resp.metrics().scanned_index_rows());
        }
      }
      auto& distances = op_resp.vector_index_distances();
      auto& ends = op_resp.vector_index_ends();
      auto& partition_state = partitions_[op.partition_idx];
      // A later page re-runs the search and skips the rows fetched before by count. The new search
      // may find rows the earlier one missed, so a skipped row may be returned again. Keep only
      // the rows farther than all fetched before. Rows the re-run newly finds within that distance
      // are lost, as approximate search allows, and so are ties past
      // vector_index_max_extra_tied_results. A compaction that moves a cosine vector between
      // chunks with and without VectorLSMChunkPB::vectors_normalized can change its distance in
      // the last bits, so a row at the page boundary may be returned twice.
      const auto skip_distances_up_to = partition_state.max_fetched_distance;
      const auto dropped_before = partition_state.number_of_vectors_dropped;
      size_t sidecar_offset = 8;
      for (size_t index = 0; index != distances.size(); ++index) {
        auto new_offset = ends[index];
        auto distance = distances[index];
        if (!skip_distances_up_to || distance > *skip_distances_up_to) {
          vectors_.push_back(FetchedVector {
            .distance = distance,
            .data = op_sidecars.SubSlice(sidecar_offset, new_offset),
            .partition_idx = op.partition_idx,
          });
          partition_state.max_fetched_distance = std::max(
              partition_state.max_fetched_distance.value_or(0), distance);
        } else {
          ++partition_state.number_of_vectors_dropped;
        }
        sidecar_offset = new_offset;
      }
      partition_state.last_fetch_dropped =
          partition_state.number_of_vectors_dropped != dropped_before;
      // Counts the dropped rows too: the tablet skips them on the next page.
      partition_state.number_of_vectors_fetched_from_tablet += distances.size();
      if (!op_resp.vector_index_could_have_more_data()) {
        partitions_[op.partition_idx].whether_all_vectors_was_fetched = true;
      }
      VLOG_WITH_FUNC(4) << op.partition_idx << ": " << partitions_[op.partition_idx].ToString();
    }
  }

  const PgClientSessionMetrics& metrics_;
  Uuid id_ = Uuid::Generate();
  bool active_ = false;
  size_t prefetch_size_ = 0;
  std::vector<FetchedVector> vectors_;
  client::YBTablePtr table_;
  std::vector<VectorIndexQueryPartitionData> partitions_;
  client::PartitionListVersion partitions_version_ = 0;
  std::unique_ptr<rpc::Sidecars> sidecars_;
  PgsqlRequestMetricsPB aggregated_metrics_;
  bool return_paging_state_ = false;
  MonoTime fetch_start_;
};
using VectorIndexQueryPtr = std::shared_ptr<VectorIndexQuery>;

[[nodiscard]] std::vector<RefCntSlice> ExtractRowsSidecar(
    const PgPerformResponseMsg& resp, const rpc::Sidecars& sidecars) {
  std::vector<RefCntSlice> result;
  result.reserve(resp.responses_size());
  for (const auto& r : resp.responses()) {
    result.push_back(r.has_rows_data_sidecar()
        ? sidecars.Extract(r.rows_data_sidecar())
        : RefCntSlice());
  }
  return result;
}

std::byte* WriteVarint32ToArray(uint32_t value, std::byte* out) {
  return pointer_cast<std::byte*>(google::protobuf::io::CodedOutputStream::WriteVarint32ToArray(
      value, pointer_cast<uint8_t*>(out)));
}

std::byte* SerializeWithCachedSizesToArray(
    const google::protobuf::MessageLite& msg, std::byte* out) {
  return pointer_cast<std::byte*>(msg.SerializeWithCachedSizesToArray(pointer_cast<uint8_t*>(out)));
}

template <class T>
concept QueryTraitsType = requires {
  typename T::ReqPB;
  typename T::RespPB;
  { T::kMethodName } -> std::convertible_to<const char*>;
  { T::kReqType } -> std::convertible_to<PgSharedExchangeReqType>;
  { T::kTrackWaitStateUntilResponse } -> std::convertible_to<bool>;
  { T::AshTracker() } -> std::same_as<ash::WaitStateTracker&>;
};

struct PerformQueryTraits {
  using ReqPB = PgPerformRequestMsg;
  using RespPB = PgPerformResponseMsg;
  static constexpr const char* kMethodName = "Perform";
  static constexpr auto kReqType = PgSharedExchangeReqType::PERFORM;
  // Work done after the handler returns is sampled via the downstream tablet RPCs, so the Perform
  // itself is only sampled while the handler runs.
  static constexpr bool kTrackWaitStateUntilResponse = false;
  static ash::WaitStateTracker& AshTracker() { return ash::SharedMemoryPgPerformTracker(); }
};

struct ObjectLockQueryTraits {
  using ReqPB = const PgAcquireObjectLockRequestMsg;
  using RespPB = PgAcquireObjectLockResponseMsg;
  static constexpr const char* kMethodName = "AcquireObjectLock";
  static constexpr auto kReqType = PgSharedExchangeReqType::ACQUIRE_OBJECT_LOCK;
  // The lock may be granted asynchronously after the handler returns (wait queue, global lock via
  // master), and that wait is only visible through this request's wait state.
  static constexpr bool kTrackWaitStateUntilResponse = true;
  static ash::WaitStateTracker& AshTracker() {
    return ash::SharedMemoryPgAcquireObjectLockTracker();
  }
};

using ResponseSender = std::function<void()>;

template <QueryTraitsType T>
struct QueryDataBase {
  using ReqPB = T::ReqPB;
  using RespPB = T::RespPB;

  ThreadSafeArenaPtr arena;
  ReqPB& req;
  RespPB& resp;
  rpc::Sidecars& sidecars;

  // Populated when FLAGS_TEST_enable_pg_client_mock is on.
  PgClientServiceMockImpl* TEST_mock_service = nullptr;

  void SendResponse() {
    if (PREDICT_FALSE(TEST_mock_service != nullptr)) {
      MaybeRunAfterMock();
    }

    response_sender_();
  }

 protected:
  const uint64_t session_id_;

  QueryDataBase(
      uint64_t session_id, ThreadSafeArenaPtr arena_, ReqPB& req_, RespPB& resp_,
      rpc::Sidecars& sidecars_, ResponseSender&& response_sender)
      : arena(std::move(arena_)), req(req_),
        resp(resp_),
        sidecars(sidecars_),
        session_id_(session_id), response_sender_(std::move(response_sender)) {}

  PrefixLogger LogPrefix() const { return PrefixLogger{session_id_}; }

  Status ValidateSidecars() const {
    const size_t max_size = FLAGS_rpc_max_message_size;
    return sidecars.size() > max_size
        ? STATUS_FORMAT(InvalidArgument,
                        "Sending too long RPC message ($0 bytes of data), limit: $1 bytes",
                        sidecars.size(), max_size)
        : Status::OK();
  }

 private:
  void MaybeRunAfterMock() {
    // Note that client deadline is not plumbed through for "After" mocks.
    PgClientMockCallContext mock_ctx{.rpc = nullptr};
    auto result = TEST_mock_service->DispatchMock(
        Format("$0After", T::kMethodName), &req, &resp, &mock_ctx);
    if (!result.ok()) {
      StatusToPB(result.status(), resp.mutable_status());
      sidecars.Reset();
    }
  }

  ResponseSender response_sender_;
};

template <QueryTraitsType T>
struct QueryData;

template <>
struct QueryData<PerformQueryTraits> final : public QueryDataBase<PerformQueryTraits>,
                                             public PgResponseCacheWaiter {
  PgTableCache& table_cache;
  PgClientSessionOperations ops;
  client::YBTransactionPtr transaction;
  PgMutationCounter* pg_node_level_mutation_counter;
  SubTransactionId subtxn_id;
  UsedReadTimeApplier used_read_time_applier;
  PgResponseCache::Setter cache_setter;
  // Set only for the last request of a connection start that reads without the cache, which has
  // no setter to end its claim.
  PgResponseCache::FillTokenPtr completes_prefetch_token;
  HybridTime used_in_txn_limit;
  VectorIndexQueryPtr vector_index_query;

  QueryData(
      PgTableCache& table_cache_,
      uint64_t session_id,
      ThreadSafeArenaPtr arena, ReqPB& req, RespPB& resp,
      rpc::Sidecars& sidecars, ResponseSender&& response_sender)
      : QueryDataBase(session_id, arena, req, resp, sidecars, std::move(response_sender)),
        table_cache(table_cache_) {}

  void FlushDone(client::FlushStatus* flush_status) {
    client::TabletReadTime used_read_time;
    if (VLOG_IS_ON(3)) {
      std::vector<std::string> status_strings;
      for (const auto& error : flush_status->errors) {
        status_strings.push_back(error->status().ToString());
      }
      VLOG_WITH_PREFIX(3)
          << "Flush status: " << flush_status->status << ", Errors: " << AsString(status_strings);
    }
    auto status = CombineErrorsToStatus(flush_status->errors, flush_status->status, ops);
    VLOG_WITH_PREFIX(3) << "Combined status: " << status;
    if (status.ok()) {
      status = ProcessResponse(used_read_time_applier ? &used_read_time : nullptr);
    }

    if (status.ok()) {
      status = ValidateSidecars();
    }

    if (!status.ok()) {
      StatusToPB(status, resp.mutable_status());
      sidecars.Reset();
      used_read_time = {};
    }
    if (cache_setter) {
      cache_setter({resp, ExtractRowsSidecar(resp, sidecars)});
    }
    PgResponseCache::EndConnectionPrefetchClaim(resp, completes_prefetch_token);
    if (used_read_time_applier) {
      used_read_time_applier(std::move(used_read_time));
    }
    SendResponse();
  }

  void Apply(const PgResponseCache::Response& value) override {
    resp = *value.response;
    auto rows_data_it = value.rows_data.begin();
    for (auto& op : *resp.mutable_responses()) {
      if (op.has_rows_data_sidecar()) {
        sidecars.Start().Append(rows_data_it->AsSlice());
        op.set_rows_data_sidecar(narrow_cast<int>(sidecars.Complete()));
      } else {
        DCHECK(!*rows_data_it);
      }
      ++rows_data_it;
    }
    SendResponse();
  }

 private:
  Status ProcessResponse(client::TabletReadTime* used_read_time) {
    RETURN_NOT_OK(HandleResponse(used_read_time));
    if (used_in_txn_limit) {
      resp.set_used_in_txn_limit_ht(used_in_txn_limit.ToUint64());
    }
    if (vector_index_query && vector_index_query->active()) {
      return vector_index_query->ProcessResponse(ops, used_read_time, resp, sidecars);
    }
    auto& responses = *resp.mutable_responses();
    for (const auto& op : ops) {
      auto& op_resp = responses.push_back_ref(&op.op->response());
      if (const auto sidecar_index = op.op->sidecar_index(); sidecar_index) {
        op_resp.set_rows_data_sidecar(narrow_cast<int>(*sidecar_index));
      }
      if (op_resp.has_paging_state()) {
        if (resp.has_catalog_read_time()) {
          // Prevent further paging reads from read restart errors.
          // See the ProcessUsedReadTime(...) function for details.
          *op_resp.mutable_paging_state()->mutable_read_time() = resp.catalog_read_time();
        } else {
          // Clear read time for the next page here unless absolutely necessary.
          //
          // Otherwise, if we do not clear read time here, a request for the
          // next page with this read time can be sent back by the pg layer.
          // Explicit read time in the request clears out existing local limits
          // since the pg client session incorrectly believes that this passed
          // read time is new. However, paging read time is simply a copy of
          // the previous read time.
          //
          // Rely on
          // 1. Either pg client session to set the read time.
          //   See pg_client_session.cc's SetupSession
          //     and transaction.cc's SetReadTimeIfNeeded
          //     and batcher.cc's ExecuteOperations
          // 2. Or transaction used read time logic in transaction.cc
          // 3. Or plain session's used read time logic in CheckPlainSessionPendingUsedReadTime
          //   to set the read time for the next page.
          //
          // Catalog sessions are not handled by the above logic, so
          // we set the paging read time above.
          op_resp.mutable_paging_state()->clear_read_time();
        }
      }
      op_resp.set_partition_list_version(op.op->table()->GetPartitionListVersion());
    }
    return Status::OK();
  }

  Status HandleResponse(client::TabletReadTime* used_read_time) {
    int idx = -1;
    for (const auto& op : ops) {
      ++idx;
      const auto status = HandleOperationResponse(session_id_, *op.op, &resp, used_read_time);
      if (!status.ok()) {
        if (PgsqlRequestStatus(status) == PgsqlResponsePB::PGSQL_STATUS_SCHEMA_VERSION_MISMATCH) {
          table_cache.Invalidate(op.op->table()->id());
        }
        VLOG_WITH_PREFIX_AND_FUNC(2)
            << "status: " << status << ", failed op[" << idx << "]: " << AsString(op.op);
        return status.CloneAndAddErrorCode(OpIndex(idx));
      }
      // In case of write operations, increase mutation counters for non-index relations.
      if (!op.op->read_only() && !op.op->table()->IsIndex() && pg_node_level_mutation_counter) {
        const auto& write_op = down_cast<const client::YBPgsqlWriteOp&>(*op.op);
        const auto& table_id = write_op.table()->id();
        const auto num_rows = write_op.NumRows();

        VLOG_WITH_PREFIX(4)
            << "Increasing "
            << (transaction ? "transaction's mutation counters" : "pg_node_level_mutation_counter")
            << " by " << num_rows << " for table_id: " << table_id;

        // If there is no distributed transaction, it means we can directly update the TServer
        // level aggregate. Otherwise increase the transaction level aggregate.
        if (!transaction) {
          pg_node_level_mutation_counter->Increase(table_id, num_rows);
        } else {
          transaction->IncreaseMutationCounts(subtxn_id, table_id, num_rows);
        }
      }
      if (op.op->response().is_backfill_batch_done() &&
          op.op->type() == client::YBOperation::Type::PGSQL_READ &&
          down_cast<const client::YBPgsqlReadOp&>(*op.op).request().is_for_backfill()) {
        // After backfill table schema version is updated, so we reset cache in advance.
        table_cache.Invalidate(op.op->table()->id());
      }
    }

    return Status::OK();
  }
};

template <>
struct QueryData<ObjectLockQueryTraits> final : public QueryDataBase<ObjectLockQueryTraits> {

  QueryData(uint64_t session_id, ThreadSafeArenaPtr arena, ReqPB& req, RespPB& resp,
            rpc::Sidecars& sidecars, ResponseSender&& response_sender)
      : QueryDataBase(session_id, std::move(arena), req, resp, sidecars,
                      std::move(response_sender)) {}

  void FlushDone(client::FlushStatus* flush_status) {
    auto status = CombineErrorsToStatus(flush_status->errors, flush_status->status);
    VLOG_WITH_PREFIX(3) << "Combined status: " << status;
    if (status.ok()) {
      status = ValidateSidecars();
    }

    if (!status.ok()) {
      StatusToPB(status, resp.mutable_status());
      sidecars.Reset();
    }
    SendResponse();
  }
};

template <QueryTraitsType Traits>
using QueryDataPtr = std::shared_ptr<QueryData<Traits>>;

using ObjectLockQueryDataPtr = QueryDataPtr<ObjectLockQueryTraits>;
using PerformQueryDataPtr = QueryDataPtr<PerformQueryTraits>;

template <QueryTraitsType T>
class SharedExchangeQuery : public std::enable_shared_from_this<SharedExchangeQuery<T>> {
  class PrivateTag {};
 public:
  SharedExchangeQuery(
      PrivateTag, std::shared_ptr<PgClientSession>&& session, SharedExchange& exchange,
      const EventStatsPtr& stats_exchange_response_size, OperationCounter& queries)
      : operation_(queries), req_(arena_.get()), resp_(arena_.get()),
        session_(std::move(session)), exchange_(exchange),
        stats_exchange_response_size_(stats_exchange_response_size) {}

  ~SharedExchangeQuery() {
    // Timed out local calls could read the request from the exchange until the query is destroyed,
    // so only now the response is written over it. Busy is reset before the response is posted, so
    // pggate does not find the exchange busy when it sends the next request.
    LOG_IF(DFATAL, !responded_.load()) << "Response did not send";
    const auto response_size = responded_.load() ? WriteResponse() : 0;
    exchange_.ResetBusy();
    if (response_size) {
      exchange_.Respond(response_size);
    }
  }

  using RequestInfo = std::pair<std::shared_ptr<QueryData<T>>, CoarseTimePoint>;

  // Initialize query from data stored in exchange with specified size.
  // The serialized query has the following format:
  // 8 bytes - timeout in milliseconds.
  // next - size of serialized AshMetadataPB protobuf (say 'x').
  // next 'x' bytes - serialized AshMetadataPB protobuf.
  // next - size of serialized TraceContextPB protobuf (say 'y').
  // next 'y' bytes - serialized TraceContextPB protobuf.
  // remaining bytes - serialized PgPerformRequestPB protobuf.
  template <class... Args>
  Result<RequestInfo> ParseRequest(
      uint8_t* input, size_t size, uint64_t session_id, Args&&... args) {
    DCHECK(!data_);
    DCHECK(DCHECK_NOTNULL(session_.lock().get())->id() == session_id);
    const auto end = input + size;
    const auto timeout = MonoDelta::FromMilliseconds(LittleEndian::Load64(input));
    input += sizeof(uint64_t);
    RETURN_NOT_OK(rpc::ParseMetadataFromSharedMemory(
        &input, end - input, rpc::AnyMessagePtr(&ash_metadata_)));
    uint32_t trace_context_size = 0;
    input = const_cast<uint8_t*>(GetVarint32Ptr(input, end, &trace_context_size));
    if (input == nullptr || trace_context_size > static_cast<size_t>(end - input)) {
      return STATUS(Corruption, "Unable to parse trace context size");
    }
    if (trace_context_size > 0) {
      auto trace_context = rpc::ParseTraceContext(Slice(input, trace_context_size));
      if (trace_context.ok()) {
        if (dist_trace::IsDistTraceEnabled()) {
          trace_span_ = dist_trace::StartServerSpan(
              GetSharedMemSpanName(T::kReqType), *trace_context);
          if (trace_span_) {
            trace_span_->SetAttribute("rpc.system", "yb_shmem");
          }
        }
      } else {
        YB_LOG_EVERY_N_SECS(WARNING, 1)
            << "Bad trace context in shared memory request: " << trace_context.status();
      }
      input += trace_context_size;
    }
    RETURN_NOT_OK(req_.ParseFromSlice(Slice(input, end)));
    data_.emplace(
        std::forward<Args>(args)..., session_id, arena_, req_, resp_, sidecars_,
        [this] { SendResponse(); });
    return RequestInfo{
        SharedField(this->shared_from_this(), &*data_), CoarseMonoClock::Now() + timeout};
  }

  void SendErrorResponse(const Status& s) {
    DCHECK(!s.ok());
    StatusToPB(s, resp_.mutable_status());
    if (data_) {
      data_->SendResponse();
    } else {
      SendResponse();
    }
  }

  template <class... Args>
  [[nodiscard]] static auto MakeShared(Args&&... args) {
    return std::make_shared<SharedExchangeQuery>(PrivateTag{}, std::forward<Args>(args)...);
  }

  const AshMetadataPB& ash_metadata() const { return ash_metadata_; }

  // Keeps the wait state sampled by ASH until the response is sent. Must be called before the
  // request is handed off for processing.
  void TrackWaitStateUntilResponse(const ash::WaitStateInfoPtr& wait_state) {
    DCHECK(!ash_tracking_);
    ash_tracking_.emplace(T::AshTracker(), wait_state);
  }

  const opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span>& trace_span() const {
    return trace_span_;
  }

 private:
  void SendResponse() {
    EndSharedMemSpan(
        &trace_span_, resp_.has_status() ? StatusFromPB(resp_.status()) : Status::OK());
    ash_tracking_.reset();
    responded_ = true;
  }

  // Runs from the destructor, so everything the response references without a copy must be owned
  // by the query: arena_, sidecars_ or the ops in data_, which hold their RPC response buffers.
  // Returns the size to post to the exchange, 0 when the session is gone.
  size_t WriteResponse() {
    auto locked_session = session_.lock();
    if (!locked_session) {
      return 0;
    }

    using google::protobuf::io::CodedOutputStream;
    rpc::ResponseHeader header;
    header.set_call_id(42);
    const auto resp_size = resp_.SerializedSize();
    sidecars_.MoveOffsetsTo(resp_size, header.mutable_sidecar_offsets());
    const auto header_size = header.ByteSize();
    const auto body_size = narrow_cast<uint32_t>(resp_size + sidecars_.size());
    const auto full_size =
        CodedOutputStream::VarintSize32(header_size) + header_size +
        CodedOutputStream::VarintSize32(body_size) + body_size;

    if (stats_exchange_response_size_) {
      stats_exchange_response_size_->Increment(full_size);
    }

    auto* start = exchange_.Obtain(full_size);
    std::pair<uint64_t, std::byte*> shared_memory_segment(0, nullptr);
    RefCntBuffer buffer;
    if (!start) {
      AtomicFlagSleepMs(&FLAGS_TEST_shared_exchange_big_response_delay_ms);
      shared_memory_segment = locked_session->ObtainBigSharedMemorySegment(full_size);
      if (shared_memory_segment.second) {
        start = shared_memory_segment.second;
      }

      if (!start) {
        buffer = RefCntBuffer(full_size - sidecars_.size());
        start = pointer_cast<std::byte*>(buffer.data());
      }
    }
    auto* out = start;
    out = WriteVarint32ToArray(header_size, out);
    out = SerializeWithCachedSizesToArray(header, out);
    out = WriteVarint32ToArray(body_size, out);
    out = resp_.SerializeToArray(out);
    auto response_size = full_size;
    if (!buffer) {
      sidecars_.CopyTo(out);
      out += sidecars_.size();
      DCHECK_EQ(out - start, full_size);
      if (shared_memory_segment.second) {
        response_size =
            kTooBigResponseMark | kBigSharedMemoryMark | full_size |
            (shared_memory_segment.first << kBigSharedMemoryIdShift);
      }
    } else {
      auto id = locked_session->SaveData(buffer, std::move(sidecars_.buffer()));
      response_size = kTooBigResponseMark | id;
    }
    return response_size;
  }

  // Destroyed last, after the destructor is done with the exchange. The session waits for it
  // before the exchange is unmapped.
  ScopedOperation operation_;
  ThreadSafeArenaPtr arena_ = SharedThreadSafeArena();
  std::remove_const_t<typename T::ReqPB> req_;
  typename T::RespPB resp_;
  AshMetadataPB ash_metadata_;
  // Started only when the request carried a valid trace context; ended by SendResponse.
  opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> trace_span_;
  // Set by TrackWaitStateUntilResponse; reset by SendResponse.
  std::optional<ash::ScopedWaitStateTracking> ash_tracking_;
  rpc::Sidecars sidecars_;
  std::weak_ptr<PgClientSession> session_;
  SharedExchange& exchange_;
  EventStatsPtr stats_exchange_response_size_;
  std::atomic<bool> responded_{false};
  std::optional<QueryData<T>> data_;
};

// Returns true if a mock fully handled the shared-memory query.
template <QueryTraitsType T>
Result<bool> TEST_HandleSharedQueryMocks(PgClientServiceMockImpl* mock_service,
    QueryData<T>& data, CoarseTimePoint deadline) {
  RSTATUS_DCHECK(mock_service, IllegalState, "mock_service is not initialized");
  PgClientMockCallContext mock_ctx{
      .deadline = deadline,
      .rpc = nullptr,
  };
  const auto* method = T::kMethodName;
  RETURN_NOT_OK(mock_service->DispatchMock(
      Format("$0Before", method), &data.req, &data.resp, &mock_ctx));
  auto result = mock_service->DispatchMock(method, &data.req, &data.resp, &mock_ctx);
  RETURN_NOT_OK(result);
  if (*result) {
    data.SendResponse();
    return true;
  }
  return false;
}

client::YBSessionPtr CreateSession(
    client::YBClient* client, CoarseTimePoint deadline, const scoped_refptr<ClockBase>& clock,
    const ThreadSafeArenaPtr& arena) {
  auto result = std::make_shared<client::YBSession>(client, deadline, clock, arena);
  result->SetForceConsistentRead(client::ForceConsistentRead::kTrue);
  result->set_allow_local_calls_in_curr_thread(false);
  return result;
}

template <class PB>
HybridTime GetInTxnLimit(const PB& options, ClockBase* clock) {
  if (!options.has_in_txn_limit_ht()) {
    return {};
  }
  auto in_txn_limit = HybridTime::FromPB(options.in_txn_limit_ht().value());
  return in_txn_limit ? in_txn_limit : clock->Now();
}

PgClientSessionKind GetSessionKindBasedOnDDLOptions(
    bool ddl_mode, bool ddl_use_regular_transaction_block) {
  return ddl_mode && !ddl_use_regular_transaction_block ? PgClientSessionKind::kAutonomousDdl
                                                        : PgClientSessionKind::kPlain;
}

bool IsDDLUseRegularTxnBlock(const PgFinishTransactionRequestPB& req) {
  return req.has_ddl_mode() && req.ddl_mode().use_regular_transaction_block();
}

PgClientSessionKind GetSessionKindBasedOnDDLOptions(const PgFinishTransactionRequestPB& req) {
  return GetSessionKindBasedOnDDLOptions(req.has_ddl_mode(), IsDDLUseRegularTxnBlock(req));
}

UsedReadTimeApplier BuildUsedReadTimeApplier(
    std::weak_ptr<UsedReadTime> used_read_time, size_t signature) {
  return [used_read_time_weak = std::move(used_read_time), signature](
      client::TabletReadTime&& read_time_data) {
    const auto used_read_time_ptr = used_read_time_weak.lock();
    if (!used_read_time_ptr) {
      return;
    }
    auto& used_read_time = *used_read_time_ptr;
    std::lock_guard guard(used_read_time.lock);
    if (used_read_time.signature == signature) {
      DCHECK(!used_read_time.data);
      used_read_time.data = std::move(read_time_data);
    } else {
      LOG(INFO) << "Skipping used_read_time update " << read_time_data.value
                << " due to signature mismatch "
                << signature << " vs " << used_read_time.signature;
    }
  };
}

Result<PgReplicaIdentity> GetReplicaIdentityEnumValue(
    PgReplicaIdentityType replica_identity_proto) {
  switch (replica_identity_proto) {
    case DEFAULT:
      return PgReplicaIdentity::DEFAULT;
    case FULL:
      return PgReplicaIdentity::FULL;
    case NOTHING:
      return PgReplicaIdentity::NOTHING;
    case CHANGE:
      return PgReplicaIdentity::CHANGE;
    default:
      RSTATUS_DCHECK(false, InvalidArgument, "Invalid Replica Identity Type");
  }
}

std::atomic<bool>& InUseAtomic(const SharedMemorySegmentHandle& handle) {
  return *pointer_cast<std::atomic<bool>*>(handle.address() - sizeof(std::atomic<bool>));
}

struct ObjectLockRegistration {
  std::mutex mutex;
  std::optional<docdb::ObjectLockOwnerRegistry::RegistrationGuard> guard GUARDED_BY(mutex);
};

class TransactionProvider {
 public:
  YB_STRONGLY_TYPED_BOOL(EnsureGlobal);

  TransactionProvider(
      PgClientSession::TransactionBuilder&& builder,
      tserver::TSLocalLockManager* ts_lock_manager,
      docdb::ObjectLockOwnerRegistry* lock_owner_registry,
      docdb::ObjectLockSharedState* object_lock_shared_state)
      : builder_(std::move(builder)),
        ts_lock_manager_(ts_lock_manager),
        lock_owner_registry_(lock_owner_registry),
        object_lock_shared_state_(object_lock_shared_state),
        object_lock_registration_(std::make_shared<ObjectLockRegistration>()) {}

  template<PgClientSessionKind kind, class... Args>
  requires(
      kind == PgClientSessionKind::kPlain ||
      kind == PgClientSessionKind::kAutonomousDdl ||
      kind == PgClientSessionKind::kPgSession)
  auto Take(Args&&... args) {
    if constexpr (kind == PgClientSessionKind::kPlain) {
      return TakeForPlain(std::forward<Args>(args)...);
    } else if constexpr (kind == PgClientSessionKind::kAutonomousDdl) {
      return TakeForDdl(std::forward<Args>(args)...);
    } else if constexpr (kind == PgClientSessionKind::kPgSession) {
      return TakeForPgSession(std::forward<Args>(args)...);
    }
  }

  Result<TransactionMetadata> CheckTxnMetaForPlainFinish() {
    RSTATUS_DCHECK(
        next_plain_, IllegalState,
        "Attempt to access next_plain_ transaction where there isn't one");
    // next_plain_ would be ready at this point i.e status tablet picked.
    auto txn_meta_res = next_plain_->metadata();
    if (txn_meta_res.ok()) {
      next_plain_->SetStartTimeIfNecessary();
      return *txn_meta_res;
    }
    VLOG_WITH_FUNC(1) << "transaction already failed";
    // If the transaction has already failed due to some reason, we should release the locks.
    // And also reset next_plain_, so the subsequent ysql transaction would use a new docdb txn.
    TransactionMetadata txn_meta_for_release;
    txn_meta_for_release.transaction_id = next_plain_->id();
    ConsumePlainTxn();
    return txn_meta_for_release;
  }

  void ConsumePlainTxn() {
    if (next_plain_) {
      VLOG_WITH_FUNC(1)
          << "Consuming re-usable kPlain txn " << next_plain_->id()
          << ", next_plain_ transaction reset";
      next_plain_ = nullptr;
      next_plain_prepared_ = false;
    }
    ResetObjectLockRegistration();
  }

  void ResetObjectLockRegistration() {
    std::lock_guard lock(object_lock_registration_->mutex);
    object_lock_registration_->guard.reset();
  }

  void ResolveObjectLockRegistration() {
    std::lock_guard lock(object_lock_registration_->mutex);
    if (object_lock_registration_->guard) {
      object_lock_registration_->guard->ResolveOwnerInfo();
    }
  }

  Result<TransactionMetadata> NextTxnMetaForPlain(
      TransactionFullLocality locality, CoarseTimePoint deadline) {
    client::internal::InFlightOpsGroupsWithMetadata ops_info;
    bool new_txn = false;
    if (!next_plain_) {
      VLOG_WITH_FUNC(1) << "requesting new transaction of locality " << locality;
      auto txn = Build(locality, deadline, {});
      // Don't execute txn->GetMetadata() here since the transaction is not iniatialized with
      // its full metadata yet, like isolation level.
      LOG_IF(DFATAL, PgSessionWorker::Current()) << "Transaction should be prepared before";
      Synchronizer synchronizer;
      if (txn->batcher_if().Prepare(
          &ops_info, client::ForceConsistentRead::kFalse, deadline, client::Initial::kFalse,
          synchronizer.AsStdStatusCallback())) {
        synchronizer.StatusCB(Status::OK());
      }
      RETURN_NOT_OK(synchronizer.Wait());
      next_plain_.swap(txn);
      new_txn = true;
    } else {
      VLOG_WITH_FUNC(1) << "trying to reuse existing transaction " << next_plain_->id();
    }
    new_txn |= std::exchange(next_plain_prepared_, false);
    // next_plain_ would be ready at this point i.e status tablet picked.
    auto metadata = VERIFY_RESULT(next_plain_->metadata());
    next_plain_->SetStartTimeIfNecessary();

    if (new_txn) {
      std::lock_guard lock(object_lock_registration_->mutex);
      if (object_lock_shared_state_ &&
          (!object_lock_registration_->guard ||
           object_lock_registration_->guard->txn_id() != metadata.transaction_id)) {
        object_lock_registration_->guard.reset();
        object_lock_registration_->guard.emplace(DCHECK_NOTNULL(lock_owner_registry_)->Register(
            *object_lock_shared_state_, metadata.transaction_id, metadata.status_tablet));

        next_plain_->RemoteAbortCallback([
            registration_ptr = std::weak_ptr{object_lock_registration_},
            transaction_id = metadata.transaction_id] {
          if (auto registration = registration_ptr.lock()) {
            std::lock_guard lock(registration->mutex);
            if (registration->guard && registration->guard->txn_id() == transaction_id) {
              VLOG_WITH_FUNC(1) << "Clearing lock owner registration for remote aborted txn "
                                << transaction_id;
              registration->guard.reset();
            }
          }
        });
      }

      next_plain_->PromotionCallback([
          ts_lock_manager = ts_lock_manager_,
          lock_owner_registry = lock_owner_registry_,
          registration_ptr = std::weak_ptr{object_lock_registration_},
          transaction_id = metadata.transaction_id](TabletId status_tablet) {
        if (auto registration = registration_ptr.lock()) {
          std::lock_guard lock(registration->mutex);
          if (registration->guard && registration->guard->txn_id() == transaction_id) {
            lock_owner_registry->UpdateRegistrationStatusTablet(
                *registration->guard, status_tablet);
          }
        }
        if (ts_lock_manager) {
          ts_lock_manager->UpdateStatusTablet(transaction_id, std::move(status_tablet));
        }
      });
    }
    DEBUG_ONLY_TEST_SYNC_POINT_CALLBACK(
        "TransactionProvider::NextTxnMetaForPlain", &metadata.transaction_id);
    return metadata;
  }

  bool HasNextTxnForPlain() const {
    return next_plain_ != nullptr;
  }

  // NextTxnMetaForPlain in two steps, for a caller that must not block: when there is no next
  // transaction build one here, wait until it is prepared, and pass it to SetPreparedNextPlain.
  client::YBTransactionPtr BuildNextPlain(
      TransactionFullLocality locality, CoarseTimePoint deadline) {
    return Build(locality, deadline, {});
  }

  void SetPreparedNextPlain(client::YBTransactionPtr&& txn) {
    DCHECK(!next_plain_);
    next_plain_ = std::move(txn);
    next_plain_prepared_ = true;
  }

 private:
  struct BuildStrategy {
    bool is_ddl = false;
    bool force_create = false;
  };

  client::YBTransactionPtr Build(
      TransactionFullLocality locality, CoarseTimePoint deadline, const BuildStrategy& strategy) {
    return builder_(
        IsDDL{strategy.is_ddl}, locality, deadline,
        client::ForceCreateTransaction{strategy.force_create});
  }

  client::YBTransactionPtr TakeForPgSession(CoarseTimePoint deadline) {
    // The transaction coordinator needs to know that this is a session level transaction as the
    // handling on deadlocks and heartbeats etc are different for regular docdb transactions and
    // session level transactions. Hence, we create a new transaction instead of using a ready
    // transaction (whose state at the coordinator would be different from what we want to set).
    //
    // Advisory locks table is not placement local, hence we need a global transaction for tagging
    // the requested session advisory locks.
    return Build(TransactionFullLocality::Global(), deadline, {.force_create = true});
  }

  client::YBTransactionPtr TakeForDdl(CoarseTimePoint deadline) {
    return Build(TransactionFullLocality::Global(), deadline, {.is_ddl = true});
  }

  client::YBTransactionPtr TakeForPlain(
      TransactionFullLocality locality, CoarseTimePoint deadline) {
    next_plain_prepared_ = false;
    return next_plain_ ? std::exchange(next_plain_, {}) : Build(locality, deadline, {});
  }

  const PgClientSession::TransactionBuilder builder_;
  tserver::TSLocalLockManager* ts_lock_manager_ = nullptr;
  docdb::ObjectLockOwnerRegistry* lock_owner_registry_ = nullptr;
  docdb::ObjectLockSharedState* object_lock_shared_state_;
  std::shared_ptr<ObjectLockRegistration> object_lock_registration_;
  client::YBTransactionPtr next_plain_;
  // next_plain_ was set by SetPreparedNextPlain and NextTxnMetaForPlain did not see it yet.
  bool next_plain_prepared_ = false;
};

YB_STRONGLY_TYPED_BOOL(IsTxnUsingTableLocks);
YB_STRONGLY_TYPED_BOOL(IsTxnUsingTableLocksLocally);
YB_STRONGLY_TYPED_BOOL(DeferReadPoint);

// Whether the autonomous DDL transaction, if created by this request, should pick a deferred read
// point. Only meaningful for the first request of the DDL that creates the transaction.
template <class Req>
DeferReadPoint GetDeferReadPoint(const Req& req) {
  return DeferReadPoint(req.options().read_time_options().defer_read_point());
}

Result<std::pair<PgClientSessionOperations, VectorIndexQueryPtr>> PrepareOperations(
    const ThreadSafeArenaPtr& arena, LWPgPerformRequestPB* req, client::YBSession* session,
    rpc::Sidecars* sidecars,
    const PgTablesQueryResult& tables, PgTableCache& table_cache,
    VectorIndexQueryPtr& vector_index_query,
    const std::optional<TransactionMetadata>& object_lock_owner,
    IsTxnUsingTableLocks is_txn_using_table_locks,
    const PgClientSessionMetrics& metrics,
    const OriginationInfo& origination_info) {
  auto write_time = HybridTime::FromPB(req->write_time());
  std::pair<PgClientSessionOperations, VectorIndexQueryPtr> result;
  auto& ops = result.first;
  ops.reserve(req->ops().size());
  client::YBTablePtr table;
  CancelableScopeExit abort_se{[session] { session->Abort(); }};
  const auto read_from_followers = req->options().read_from_followers();

  // Index names for the rpc.table_names span attribute, one cache-only lookup for the batch.
  boost::container::small_vector<client::YBTablePtr, 4> index_tables;
  if (dist_trace::HasActiveContext()) {
    boost::container::small_vector<TableId, 4> index_table_ids;
    for (const auto& op : req->ops()) {
      if (op.has_read() && op.read().has_index_request()) {
        index_table_ids.push_back(op.read().index_request().table_id().ToBuffer());
      }
    }
    table_cache.GetIfCached(index_table_ids, index_tables);
  }
  auto next_index_table = index_tables.begin();

  // TODO(vector_index): it is unexpected to have a mix of vector index read ops and
  // non-vector index read ops. A sanity DCHECK is required.
  for (auto& op : *req->mutable_ops()) {
    if (op.has_read()) {
      auto& read = *op.mutable_read();
      RETURN_NOT_OK(GetTable(read.table_id(), tables, &table));
      client::YBTablePtr index_table;
      if (read.has_index_request() && next_index_table != index_tables.end()) {
        index_table = std::move(*next_index_table++);
      }
      if (is_txn_using_table_locks) {
        read.set_using_table_locks_globally(true);
      }
      if (read.index_request().has_vector_idx_options()) {
        if (req->ops_size() != 1) {
          auto status = STATUS_FORMAT(
              NotSupported, "Only single vector index query is supported, while $0 provided",
              req->ops_size());
          LOG(DFATAL) << status << ": " << req->ShortDebugString();
          return status;
        }
        if (!vector_index_query ||
            !vector_index_query->IsContinuation(read.index_request().paging_state())) {
          vector_index_query = std::make_shared<VectorIndexQuery>(metrics);
        }
        result.second = vector_index_query;
        RETURN_NOT_OK(result.second->Prepare(arena, read, table, ops));
      } else {
        auto read_op = std::make_shared<client::YBPgsqlReadOp>(table, arena, *sidecars, &read);
        if (index_table) {
          read_op->set_index_table(index_table);
        }
        if (read_from_followers) {
          read_op->set_yb_consistency_level(YBConsistencyLevel::CONSISTENT_PREFIX);
        }
        ops.push_back(PgClientSessionOperation {
          .op = std::move(read_op),
          .vector_index_read_request = nullptr,
        });
      }
    } else {
      RSTATUS_DCHECK(
          !req->options().use_historical_read_session(), InvalidArgument,
          "Write operations are not allowed in a historical read session");

      auto& write = *op.mutable_write();
      RETURN_NOT_OK(GetTable(write.table_id(), tables, &table));
      if (is_txn_using_table_locks) {
        write.set_using_table_locks_globally(true);
      }
      auto write_op = std::make_shared<client::YBPgsqlWriteOp>(table, arena, *sidecars, &write);
      if (write_time) {
        write_op->SetWriteTime(write_time);
      }
      write_op->SetCdrMetadata({
          .source_origin = req->options().xrepl_origin_id(),
          .source_write_ht = HybridTime::FromPB(req->options().xrepl_source_write_ht()),
      });
      if (origination_info.IsSet()) {
        write_op->SetOriginationInfo(origination_info);
      }
      ops.push_back(PgClientSessionOperation {
        .op = std::move(write_op),
        .vector_index_read_request = nullptr,
      });
    }
  }

  for (const auto& pg_client_session_operation : ops) {
    session->Apply(pg_client_session_operation.op);
  }
  if (object_lock_owner) {
    session->SetObjectLockingTxnMeta(*object_lock_owner);
  }

  abort_se.Cancel();
  return result;
}

template <class PB>
auto ObtainArena(rpc::RpcContext* context, const PB& pb) {
  return SharedField(context->shared_params(), &pb.arena());
}

template <QueryTraitsType T>
class RpcQuery : public std::enable_shared_from_this<RpcQuery<T>> {
  class PrivateTag {};
  using ReqPB = T::ReqPB;
  using RespPB = T::RespPB;

 public:
  rpc::RpcContext context;

  template <class... Args>
  RpcQuery(
      PrivateTag, uint64_t session_id, pid_t session_pid, ReqPB& req, RespPB& resp,
      rpc::RpcContext&& context_, Args&&... args)
      : context(std::move(context_)),
        data_(
            std::forward<Args>(args)..., session_id, ObtainArena(&context, resp), req, resp,
            context.sidecars(), [this] { SendResponse(); }) {}

  [[nodiscard]] auto SharedData() { return SharedField(this->shared_from_this(), &data_); }

  void SendErrorResponse(const Status& s) {
    DCHECK(!s.ok());
    StatusToPB(s, data_.resp.mutable_status());
    data_.SendResponse();
  }

  template <class... Args>
  [[nodiscard]] static auto MakeShared(Args&&... args) {
    return std::make_shared<RpcQuery>(PrivateTag{}, std::forward<Args>(args)...);
  }

 private:
  void SendResponse() {
    if constexpr (std::is_same_v<T, PerformQueryTraits>) {
      if (PREDICT_FALSE(FLAGS_TEST_perform_async_error)) {
        context.RespondFailure(STATUS(InternalError, "TEST_perform_async_error"));
        return;
      }
    }
    context.RespondSuccess();
  }

  QueryData<T> data_;
};

YsqlAdvisoryLocksTableLockId MakeAdvisoryLockId(uint32_t db_oid, const AdvisoryLockIdPB& lock_pb) {
  return {.db_oid = db_oid,
          .class_oid = lock_pb.classid(),
          .objid = lock_pb.objid(),
          .objsubid = lock_pb.objsubid()};
}

size_t RenewSignature(UsedReadTime& used_read_time) {
  std::lock_guard guard(used_read_time.lock);
  used_read_time.data.reset();
  return ++used_read_time.signature;
}

bool IsTableLockTypeGlobal(TableLockType lock_type) {
  switch (lock_type) {
    // ACCESS_SHARE, ROW_SHARE, ROW_EXCLUSIVE don't conflict among themselves, and hence acquire
    // these locks just locally.
    case TableLockType::NONE: [[fallthrough]];
    case ACCESS_SHARE: [[fallthrough]];
    case ROW_SHARE: [[fallthrough]];
    case ROW_EXCLUSIVE: return false;
    // The rest either conflict among themselves or with the above ACCESS_SHARE, ROW_SHARE &
    // ROW_EXCLUSIVE. Hence we try acquiring them globally in order to rightly detect conflicts.
    case SHARE_UPDATE_EXCLUSIVE: [[fallthrough]];
    case SHARE: [[fallthrough]];
    case SHARE_ROW_EXCLUSIVE: [[fallthrough]];
    case EXCLUSIVE: [[fallthrough]];
    case ACCESS_EXCLUSIVE: return true;
  }
  FATAL_INVALID_ENUM_VALUE(TableLockType, lock_type);
}

Status MergeStatus(Status&& main, Status&& aux) {
  if (!main.ok() && !aux.ok()) {
    return main.CloneAndPrepend(aux.message());
  }
  return std::move(main.ok() ? aux : main);
}

template <typename Request>
Request AcquireRequestFor(
    const std::string& session_host_uuid, const TransactionId& txn_id, SubTransactionId subtxn_id,
    auto lock_oid, TableLockType lock_type, uint64_t lease_epoch, ClockBase* clock,
    CoarseTimePoint deadline, const TabletId& status_tablet,
    std::optional<TransactionMetadata> bg_txn_meta) {
  auto now = clock->Now();
  Request req;
  req.set_txn_id(txn_id.data(), txn_id.size());
  req.set_subtxn_id(subtxn_id);
  req.set_session_host_uuid(session_host_uuid);
  req.set_lease_epoch(lease_epoch);
  auto deadline_ht = now.AddMicroseconds(ToMicroseconds(deadline - ToCoarse(MonoTime::Now())));
  req.set_ignore_after_hybrid_time(deadline_ht.ToUint64());
  if (clock) {
    req.set_propagated_hybrid_time(now.ToUint64());
  }
  auto* lock = req.add_object_locks();
  lock->set_database_oid(lock_oid.database_oid());
  lock->set_relation_oid(lock_oid.relation_oid());
  lock->set_object_oid(lock_oid.object_oid());
  lock->set_object_sub_oid(lock_oid.object_sub_oid());
  lock->set_lock_type(lock_type);
  req.set_status_tablet(status_tablet);
  if (bg_txn_meta) {
    req.set_background_transaction_id(
        bg_txn_meta->transaction_id.data(), bg_txn_meta->transaction_id.size());
  }
  return req;
}

template <typename Request>
Request ReleaseRequestFor(
    const std::string& session_host_uuid, const TransactionId& txn_id,
    std::optional<SubTransactionId> subtxn_id, uint64_t lease_epoch = 0,
    ClockBase* clock = nullptr) {
  Request req;
  req.set_txn_id(txn_id.data(), txn_id.size());
  if (subtxn_id) {
    req.set_subtxn_id(*subtxn_id);
  }
  req.set_session_host_uuid(session_host_uuid);
  if (lease_epoch) {
    req.set_lease_epoch(lease_epoch);
  }
  if (clock) {
    req.set_propagated_hybrid_time(clock->Now().ToUint64());
  }
  return req;
}

template <class ReadTimeOptionsPB>
bool IsReadPointResetRequested(const ReadTimeOptionsPB& read_time_options) {
  return read_time_options.has_read_time() && !read_time_options.read_time().has_read_ht();
}

void InitSharedMemoryPgWaitState(
    ash::WaitStateInfo& wait_state, const AshMetadataPB& metadata, const char* method_name) {
  static std::atomic<int64_t> next_rpc_id{0};
  wait_state.UpdateMetadataFromPB(metadata);
  wait_state.UpdateMetadata(
    {.rpc_request_id = next_rpc_id.fetch_add(1, std::memory_order_relaxed)});
  wait_state.UpdateAuxInfo({.method = method_name});
}

struct GetOpTablespaceOid {
  template <class PB>
  PgTablespaceOid operator()(const PB& op) const {
    return op.has_write() ? op.write().tablespace_oid() : op.read().tablespace_oid();
  }
};

struct FinishTxnLogPrefix {
  FinishTxnLogPrefix(
      const PgFinishTransactionRequestPB& req_, client::YBTransaction* txn_ = nullptr)
      : req(req_), txn(txn_) {}

  const PgFinishTransactionRequestPB& req;
  client::YBTransaction* txn;
};

std::ostream& operator<<(std::ostream& str, const FinishTxnLogPrefix& value) {
  const auto& req = value.req;
  return str
      << "[ddl: " << req.has_ddl_mode()
      << ", session kind: " << ToString(GetSessionKindBasedOnDDLOptions(req))
      << ", ddl_use_regular_transaction_block: " << IsDDLUseRegularTxnBlock(req)
      << ", has_docdb_schema_changes: "
      << (req.has_ddl_mode() && req.ddl_mode().has_docdb_schema_changes())
      << ", txn: " << (value.txn ? ToString(value.txn->id()) : "-none-") << "] ";
}

void ClearTransaction(client::YBSession& session) {
  const auto momento = session.read_point()->GetMomento();
  session.SetTransaction(nullptr);
  session.read_point()->SetMomento(momento);
}

// Returns the key used to route a GetTableKeyRanges request with the specified exclusive upper
// bound. Tablet::GetTabletKeyRanges returns the boundary between hash tablets as the encoded hash
// partition key [kUInt16Hash, B]. InitHashPartitionKey decodes it as the inclusive max hash code
// B, so the backward request would be routed back to the tablet starting at B. We route it by
// [kUInt16Hash, B - 1, kHighest] instead, which has the same keys below it. Other representations
// of the same boundary (see PartitionSchema::DecodeEncodedHashPartitionKeyBound) are routed the
// same way.
std::string UpperBoundRoutingKey(const Schema& schema, Slice upper_bound_key) {
  if (schema.num_hash_key_columns() == 0) {
    return upper_bound_key.ToBuffer();
  }
  const auto hash_code =
      dockv::PartitionSchema::DecodeEncodedHashPartitionKeyBound(upper_bound_key);
  // Hash code 0 is the start of the first tablet, it is never returned as the boundary.
  if (!hash_code || *hash_code == 0) {
    return upper_bound_key.ToBuffer();
  }
  return dockv::PartitionSchema::HashCodeToDocKeyBound(
      schema, *hash_code - 1, /* is_lower = */ false).ToStringBuffer();
}

class ClientProvider {
  friend class PgClientSession::Impl;

  explicit ClientProvider(const std::shared_ptr<client::YBClient>& client)
      : client_(client) {}

 public:
  Result<std::shared_ptr<client::YBClient>> Get() const {
    auto ptr = client_.lock();
    SCHECK(ptr, Aborted, "Session no longer exists");
    return ptr;
  }

 private:
  std::weak_ptr<client::YBClient> client_;
};

class BackfillIndexRequest : public std::enable_shared_from_this<BackfillIndexRequest> {
  class PrivateTag {};
  using Self = BackfillIndexRequest;

 public:
  BackfillIndexRequest(
      PrivateTag, ClientProvider&& client,
      const PgBackfillIndexRequestPB& req, PgBackfillIndexResponsePB* resp,
      rpc::RpcContext&& context) :
      client_(std::move(client)),
      holder_(MakeTypedPBRpcContextHolder(req, resp, std::move(context))),
      index_id_(PgObjectId::GetYbTableIdFromPB(holder_.req().table_id())),
      waiter_(GetClientDeadline(), kDefaultMaxRetryWait) {}

  template<class... Args>
  static void Run(const std::optional<TransactionMetadata>& txn_metadata, Args&&... args) {
    auto self = std::make_shared<Self>(PrivateTag{}, std::forward<Args>(args)...);
    self->RespondIfFailed(self->DoRun(txn_metadata));
  }

 private:
  template<class... Args>
  auto MakeCallback(Status (Self::*method)(Args...)) {
    return [self = shared_from_this(), method](Args... args) {
      self->RespondIfFailed(std::invoke(method, self, std::forward<Args>(args)...));
    };
  }

  CoarseTimePoint GetClientDeadline() const { return holder_->GetClientDeadline(); }

  Status DoRun(const std::optional<TransactionMetadata>& txn_metadata) {
    VERIFY_RESULT(client_.Get())->BackfillIndexAsync(
        index_id_, txn_metadata, GetClientDeadline(),
        MakeCallback(&Self::HandleBackfillIndexResult));
    return Status::OK();
  }

  Status HandleBackfillIndexResult(Result<const TableId&>&& table_id) {
    table_id_ = VERIFY_RESULT_REF(std::move(table_id));
    return ScheduleBackfillProgressCheck();
  }

  Status ScheduleBackfillProgressCheck() {
    waiter_.NextAttempt();
    SCHECK(!waiter_.ExpiredNow(), TimedOut, "Timed out waiting for Backfill Index");
    if (const auto delay = waiter_.DelayForNow(); delay > MonoDelta::kZero) {
      VERIFY_RESULT(client_.Get())->messenger()->scheduler().Schedule(
          MakeCallback(&Self::CheckBackfillProgress), delay);
      return Status::OK();
    }
    return CheckBackfillProgress();
  }

  Status CheckBackfillProgress(const Status& status = Status::OK()) {
    RETURN_NOT_OK(status);
    VERIFY_RESULT(client_.Get())->IsBackfillIndexInProgressAsync(
        table_id_, index_id_, GetClientDeadline(),
        MakeCallback(&Self::HandleIsBackfillIndexInProgressResult));
    return Status::OK();
  }

  Status HandleIsBackfillIndexInProgressResult(Result<bool>&& result) {
    if (VERIFY_RESULT(std::move(result))) {
      return ScheduleBackfillProgressCheck();
    }
    LOG(INFO) << "Backfilled index " << index_id_;
    holder_->RespondSuccess();
    return Status::OK();
  }

  void RespondIfFailed(const Status& status) {
    if (status.ok()) {
      return;
    }
    StatusToPB(status, holder_.resp().mutable_status());
    holder_->RespondSuccess();
  }

  const ClientProvider client_;
  rpc::TypedPBRpcContextHolder<
      PgBackfillIndexRequestPB, PgBackfillIndexResponsePB, rpc::RpcCallPBParamsImpl> holder_;

  TableId table_id_;
  TableId index_id_;
  CoarseBackoffWaiter waiter_;
};

} // namespace

class PgClientSession::Impl {
 public:
  Impl(
      TransactionBuilder&& transaction_builder, std::shared_ptr<PgClientSession> shared_this,
      client::YBClient& client, const PgClientSessionContext& context, uint64_t id, pid_t pid,
      uint64_t lease_epoch, TSLocalLockManagerPtr lock_manager,
      std::optional<docdb::ObjectLockSharedStateHolder> object_lock_shared_state,
      rpc::Scheduler& scheduler)
      : client_(client),
        context_(context),
        shared_this_(std::move(shared_this)),
        id_(id),
        pid_(pid),
        lease_epoch_(lease_epoch),
        ts_lock_manager_(std::move(lock_manager)),
        object_lock_shared_state_(std::move(object_lock_shared_state)),
        transaction_provider_(
            std::move(transaction_builder), ts_lock_manager_.get(), context_.lock_owner_registry,
            object_lock_shared_state_ ? object_lock_shared_state_->get() : nullptr),
        big_shared_mem_expiration_task_("big_shared_mem_expiration_task", &scheduler),
        read_point_history_(PrefixLogger(id_, pid_)) {}

  ~Impl() {
    // The session shared memory is unmapped right after the session is destroyed.
    shared_exchange_queries_.Shutdown();
  }

  [[nodiscard]] auto id() const {return id_; }
  [[nodiscard]] pid_t pid() const { return pid_; }

  PgOid TEST_database_oid() const { return database_oid_.load(std::memory_order_acquire); }

  void SetupSharedData(const PgClientSession::SharedDataDescriptor& descriptor) {
    if (object_lock_shared_state_) {
      ParentProcessGuard g;
      object_lock_lend_guard_.emplace(
          descriptor.object_lock.Lend(*object_lock_shared_state_->get()));
    }
    oldest_read_point_serial_no_ = &descriptor.oldest_read_point_serial_no;
  }

  Status CreateTable(
      const PgCreateTableRequestPB& req, PgCreateTableResponsePB* resp, rpc::RpcContext* context) {
    VLOG_WITH_FUNC(2) << "req: " << req.DebugString();

    if (PREDICT_FALSE(FLAGS_TEST_fail_create_table_rpc)) {
      return STATUS_FORMAT(IllegalState, "FLAGS_TEST_fail_create_table_rpc set");
    }

    PgCreateTable helper(req);
    RETURN_NOT_OK(helper.Prepare());

    if (xcluster_context()) {
      xcluster_context()->PrepareCreateTableHelper(req, helper);
    }

    RETURN_NOT_OK(SetupSessionForDdl(
        req.use_regular_transaction_block(), req.options(), context->GetClientDeadline()));
    const auto* metadata = VERIFY_RESULT(GetDdlTransactionMetadata(
        req.use_transaction(), req.use_regular_transaction_block(), context->GetClientDeadline(),
        IsTxnUsingTableLocks(req.options().using_table_locks_globally()), GetDeferReadPoint(req),
        req.options().origination_ht()));
    RETURN_NOT_OK(helper.Exec(
        &client_, metadata, req.options().active_sub_transaction_id(),
        context->GetClientDeadline()));
    VLOG_WITH_PREFIX(1) << __func__ << ": " << req.table_name();
    const auto& indexed_table_id = helper.indexed_table_id();
    if (indexed_table_id.IsValid()) {
      table_cache().Invalidate(indexed_table_id.GetYbTableId());
    }
    return Status::OK();
  }

  Status CreateDatabase(
      const PgCreateDatabaseRequestPB& req, PgCreateDatabaseResponsePB* resp,
      rpc::RpcContext* context) {
    VLOG_WITH_FUNC(2) << "req: " << req.DebugString();
    bool is_clone =
        req.source_database_name() != "" &&
        req.source_database_name() != "template0" &&
        req.source_database_name() != "template1";
    std::optional<YbcCloneInfo> yb_clone_info;
    if (is_clone) {
      yb_clone_info = YbcCloneInfo {
        .clone_time = req.clone_time(),
        .src_db_name = req.source_database_name().c_str(),
        .tgt_owner = req.target_owner().c_str(),
      };
    }
    RETURN_NOT_OK(SetupSessionForDdl(
      req.use_regular_transaction_block(), req.options(), context->GetClientDeadline()));
    return client_.CreateNamespace(
        req.database_name(), YQL_DATABASE_PGSQL, "" /* creator_role_name */,
        GetPgsqlNamespaceId(req.database_oid()),
        req.source_database_oid() != kPgInvalidOid
            ? GetPgsqlNamespaceId(req.source_database_oid()) : "",
        req.next_oid(),
        VERIFY_RESULT(GetDdlTransactionMetadata(
            req.use_transaction(), req.use_regular_transaction_block(),
            context->GetClientDeadline(),
            IsTxnUsingTableLocks(req.options().using_table_locks_globally()),
            GetDeferReadPoint(req),
            req.options().origination_ht())),
        req.colocated(), context->GetClientDeadline(), yb_clone_info);
  }

  Status DropDatabase(
      const PgDropDatabaseRequestPB& req, PgDropDatabaseResponsePB* resp,
      rpc::RpcContext* context) {
    VLOG_WITH_FUNC(2) << "req: " << req.DebugString();
    return client_.DeleteNamespace(
        req.database_name(), YQL_DATABASE_PGSQL, GetPgsqlNamespaceId(req.database_oid()),
        context->GetClientDeadline());
  }

  Status DropTable(
      const PgDropTableRequestPB& req, PgDropTableResponsePB* resp, rpc::RpcContext* context) {
    VLOG_WITH_FUNC(2) << "req: " << req.DebugString();
    const auto yb_table_id = PgObjectId::GetYbTableIdFromPB(req.table_id());
    RETURN_NOT_OK(SetupSessionForDdl(
      req.use_regular_transaction_block(), req.options(), context->GetClientDeadline()));
    const auto* metadata = VERIFY_RESULT(GetDdlTransactionMetadata(
        true /* use_transaction */, req.use_regular_transaction_block(),
        context->GetClientDeadline(),
        IsTxnUsingTableLocks(req.options().using_table_locks_globally()),
        GetDeferReadPoint(req),
        req.options().origination_ht()));
    // If ddl rollback is enabled, the table will not be deleted now, so we cannot wait for the
    // table/index deletion to complete. The table will be deleted in the background only after the
    // transaction has been determined to be a success.
    if (req.index()) {
      client::YBTableName indexed_table;
      RETURN_NOT_OK(client_.DeleteIndexTable(
          yb_table_id, &indexed_table, !YsqlDdlRollbackEnabled() /* wait */,
          metadata, req.options().active_sub_transaction_id(), context->GetClientDeadline()));
      indexed_table.SetIntoTableIdentifierPB(resp->mutable_indexed_table());
      table_cache().Invalidate(indexed_table.table_id());
      table_cache().Invalidate(yb_table_id);
      return Status::OK();
    }

    RETURN_NOT_OK(client_.DeleteTable(yb_table_id, !YsqlDdlRollbackEnabled(), metadata,
      req.options().active_sub_transaction_id(), context->GetClientDeadline()));
    table_cache().Invalidate(yb_table_id);
    return Status::OK();
  }

  Status AlterDatabase(
      const PgAlterDatabaseRequestPB& req, PgAlterDatabaseResponsePB* resp,
      rpc::RpcContext* context) {
    VLOG_WITH_FUNC(2) << "req: " << req.DebugString();
    const auto alterer = client_.NewNamespaceAlterer(
        req.database_name(), GetPgsqlNamespaceId(req.database_oid()));
    alterer->SetDatabaseType(YQL_DATABASE_PGSQL);
    alterer->RenameTo(req.new_name());
    return alterer->Alter(context->GetClientDeadline());
  }

  Status AlterTable(
      const PgAlterTableRequestPB& req, PgAlterTableResponsePB* resp, rpc::RpcContext* context) {
    VLOG_WITH_FUNC(2) << "req: " << req.DebugString();
    const auto table_id = PgObjectId::GetYbTableIdFromPB(req.table_id());
    const auto alterer = client_.NewTableAlterer(table_id);
    RETURN_NOT_OK(SetupSessionForDdl(
      req.use_regular_transaction_block(), req.options(), context->GetClientDeadline()));
    const auto txn = VERIFY_RESULT(GetDdlTransactionMetadata(
        req.use_transaction(), req.use_regular_transaction_block(), context->GetClientDeadline(),
        IsTxnUsingTableLocks(req.options().using_table_locks_globally()), GetDeferReadPoint(req),
        req.options().origination_ht()));
    if (txn) {
      alterer->part_of_transaction(txn);
    }
    alterer->part_of_sub_transaction(req.options().active_sub_transaction_id());
    if (req.innermost_savepoint_sub_transaction_id()) {
      alterer->innermost_savepoint_sub_transaction(req.innermost_savepoint_sub_transaction_id());
    }
    if (req.increment_schema_version()) {
      alterer->set_increment_schema_version();
    }
    std::optional<dockv::VectorValueFormat> vector_value_format;
    for (const auto& add_column : req.add_columns()) {
      const auto yb_type = QLType::Create(ToLW(
          static_cast<PersistentDataType>(add_column.attr_ybtype())));
      auto column_spec = alterer->AddColumn(add_column.attr_name())
            ->Type(yb_type)->Order(add_column.attr_num())->PgTypeOid(add_column.attr_pgoid());
      auto missing_val = add_column.attr_missing_val();
      if (yb_type->main() == DataType::VECTOR && !IsNull(missing_val)) {
        if (!vector_value_format) {
          client::YBTablePtr yb_table;
          RETURN_NOT_OK(GetTable(table_id, table_cache(), &yb_table));
          vector_value_format = yb_table->schema().table_properties().owns_vector_reverse_mapping()
              ? dockv::VectorValueFormat::kTyped
              : dockv::VectorValueFormat::kLegacy;
        }
        missing_val =
            VERIFY_RESULT(dockv::EncodeVectorSchemaMissingValue(missing_val, *vector_value_format));
      }
      column_spec->SetMissing(missing_val);
      // Do not set 'nullable' attribute as PgCreateTable::AddColumn() does not do it.
    }
    for (const auto& rename_column : req.rename_columns()) {
      alterer->AlterColumn(rename_column.old_name())->RenameTo(rename_column.new_name());
    }
    for (const auto& drop_column : req.drop_columns()) {
      alterer->DropColumn(drop_column);
    }

    if (!req.rename_table().table_name().empty() ||
        !req.rename_table().schema_name().empty()) {
      const auto ns_id = PgObjectId::GetYbNamespaceIdFromPB(req.table_id());
      // Change table name and/or schema name. DB name cannot be changed.
      client::YBTableName new_table_name(YQL_DATABASE_PGSQL);
      new_table_name.set_table_id(table_id);
      new_table_name.set_namespace_id(ns_id);
      if (!req.rename_table().table_name().empty()) {
        new_table_name.set_table_name(req.rename_table().table_name());
      }
      if (!req.rename_table().schema_name().empty()) {
        new_table_name.set_pgschema_name(req.rename_table().schema_name());
      }
      alterer->RenameTo(new_table_name);
    }

    if (req.has_replica_identity()) {
      client::YBTablePtr yb_table;
      RETURN_NOT_OK(GetTable(table_id, table_cache(), &yb_table));
      auto table_properties = yb_table->schema().table_properties();
      auto replica_identity = VERIFY_RESULT(GetReplicaIdentityEnumValue(
          req.replica_identity().replica_identity()));
      table_properties.SetReplicaIdentity(replica_identity);
      alterer->SetTableProperties(table_properties);
    }
    alterer->timeout(context->GetClientDeadline() - CoarseMonoClock::now());
    RETURN_NOT_OK(alterer->Alter());
    table_cache().Invalidate(table_id);
    return Status::OK();
  }

  Status TruncateTable(
      const PgTruncateTableRequestPB& req, PgTruncateTableResponsePB* resp,
      rpc::RpcContext* context) {
    return client_.TruncateTable(PgObjectId::GetYbTableIdFromPB(req.table_id()));
  }

  Status AlterPublicationModifyTables(
      const PgAlterPublicationModifyTablesRequestPB& req,
      PgAlterPublicationModifyTablesResponsePB* resp, rpc::RpcContext* context) {
    RETURN_NOT_OK(SetupSessionForDdl(
        req.use_regular_transaction_block(), req.options(), context->GetClientDeadline()));
    const auto* metadata = VERIFY_RESULT(GetDdlTransactionMetadata(
        true /* use_transaction */, req.use_regular_transaction_block(),
        context->GetClientDeadline(),
        IsTxnUsingTableLocks(req.options().using_table_locks_globally()),
        GetDeferReadPoint(req)));
    TableIds tables_to_add(req.added_table_ids().begin(), req.added_table_ids().end());
    TableIds tables_to_drop(req.dropped_table_ids().begin(), req.dropped_table_ids().end());
    const auto master_time = VERIFY_RESULT(client_.AlterPublicationModifyTables(
        GetPgsqlNamespaceId(req.database_oid()), req.publication_name(), tables_to_add,
        tables_to_drop, *metadata, clock()->Now(), context->GetClientDeadline()));
    if (master_time.is_valid()) {
      clock()->Update(master_time);
    }
    return Status::OK();
  }

  Status CreateReplicationSlot(
      const PgCreateReplicationSlotRequestPB& req, PgCreateReplicationSlotResponsePB* resp,
      rpc::RpcContext* context) {
    std::unordered_map<std::string, std::string> options;
    options.reserve(4);
    options.emplace(cdc::kIdType, cdc::kNamespaceId);
    options.emplace(cdc::kRecordFormat, CDCRecordFormat_Name(cdc::CDCRecordFormat::PROTO));
    options.emplace(cdc::kSourceType, CDCRequestSource_Name(cdc::CDCRequestSource::CDCSDK));
    options.emplace(cdc::kCheckpointType, CDCCheckpointType_Name(cdc::CDCCheckpointType::EXPLICIT));

    std::optional<CDCSDKSnapshotOption> snapshot_option;
    if (FLAGS_yb_enable_cdc_consistent_snapshot_streams) {
      switch (req.snapshot_action()) {
        case REPLICATION_SLOT_NOEXPORT_SNAPSHOT:
          snapshot_option = CDCSDKSnapshotOption::NOEXPORT_SNAPSHOT;
          break;
        case REPLICATION_SLOT_USE_SNAPSHOT:
          snapshot_option = CDCSDKSnapshotOption::USE_SNAPSHOT;
          break;
        case REPLICATION_SLOT_EXPORT_SNAPSHOT:
          snapshot_option = CDCSDKSnapshotOption::EXPORT_SNAPSHOT;
          break;
        case REPLICATION_SLOT_UNKNOWN_SNAPSHOT:
          // Crash in debug and return InvalidArgument in release mode.
          RSTATUS_DCHECK(false, InvalidArgument, "invalid snapshot_action UNKNOWN");
        default:
          return STATUS_FORMAT(
              InvalidArgument, "invalid snapshot_action $0", req.snapshot_action());
      }
    }

    std::optional<yb::ReplicationSlotLsnType> lsn_type;
    if (FLAGS_ysql_yb_allow_replication_slot_lsn_types) {
      switch (req.lsn_type()) {
        case ReplicationSlotLsnTypePg_SEQUENCE:
          lsn_type = ReplicationSlotLsnType::ReplicationSlotLsnType_SEQUENCE;
          break;
        case ReplicationSlotLsnTypePg_HYBRID_TIME:
          lsn_type = ReplicationSlotLsnType::ReplicationSlotLsnType_HYBRID_TIME;
          break;
        default:
          return STATUS_FORMAT(InvalidArgument, "invalid lsn_type $0", req.lsn_type());
      }
    }

    std::optional<yb::ReplicationSlotOrderingMode> ordering_mode;
    if (FLAGS_ysql_yb_allow_replication_slot_ordering_modes) {
      switch (req.ordering_mode()) {
        case ReplicationSlotOrderingModePg_ROW:
          ordering_mode = ReplicationSlotOrderingMode::ReplicationSlotOrderingMode_ROW;
          break;
        case ReplicationSlotOrderingModePg_TRANSACTION:
          ordering_mode = ReplicationSlotOrderingMode::ReplicationSlotOrderingMode_TRANSACTION;
          break;
        default:
          return STATUS_FORMAT(InvalidArgument, "invalid ordering_mode $0", req.ordering_mode());
      }
    }

    std::optional<std::string> bound_publication_name;
    std::vector<TableId> bound_publication_table_ids;
    bool bound_publication_all_tables = false;
    if (!req.bound_publication_name().empty()) {
      bound_publication_name = req.bound_publication_name();
      bound_publication_table_ids.assign(
          req.bound_publication_table_ids().begin(), req.bound_publication_table_ids().end());
      bound_publication_all_tables = req.bound_publication_all_tables();
    }

    uint64_t consistent_snapshot_time;
    auto stream_result = VERIFY_RESULT(client_.CreateCDCSDKStreamForNamespace(
        GetPgsqlNamespaceId(req.database_oid()), options,
        /* populate_namespace_id_as_table_id */ false,
        ReplicationSlotName(req.replication_slot_name()),
        req.output_plugin_name(), snapshot_option,
        context->GetClientDeadline(),
        CDCSDKDynamicTablesOption::DYNAMIC_TABLES_ENABLED,
        &consistent_snapshot_time,
        lsn_type,
        ordering_mode,
        /* bound_table_ids */ {},
        bound_publication_name,
        bound_publication_table_ids,
        bound_publication_all_tables));
    *resp->mutable_stream_id() = stream_result.ToString();
    resp->set_cdcsdk_consistent_snapshot_time(consistent_snapshot_time);
    return Status::OK();
  }

  Status DropReplicationSlot(
      const PgDropReplicationSlotRequestPB& req, PgDropReplicationSlotResponsePB* resp,
      rpc::RpcContext* context) {
    return client_.DeleteCDCStream(ReplicationSlotName(req.replication_slot_name()));
  }

  Result<ReadHybridTime> GetTxnSnapshotReadTime(
      const PgPerformOptionsPB& options, CoarseTimePoint deadline) {
    auto setup_session_result = VERIFY_RESULT(SetupSession(
        options, deadline, /* arena= */ nullptr));
    RSTATUS_DCHECK(setup_session_result.kind == PgClientSessionKind::kPlain,
        IllegalState, "Unexpected session is prepared");
    return setup_session_result.session_data.session->read_point()->GetReadTime();
  }

  Status SetTxnSnapshotReadTime(
      const PgPerformOptionsPB& options, CoarseTimePoint deadline) {
    SCHECK(
        options.read_time_options().has_read_time(), InvalidArgument,
        "Snapshot Read Time not provided");
    if (queue_) {
      // The session holds the read point that the request names.
      auto& session = *Session(PgClientSessionKind::kPlain);
      SCHECK(
          !session.read_point()->GetReadTime(), IllegalState,
          "Snapshot read time can only be set at the very beginning of transaction.");
      session.SetReadPoint(ReadHybridTime::FromPB(options.read_time_options().read_time()));
      return Status::OK();
    }
    SCHECK(
        txn_serial_no_ != options.txn_serial_no(), IllegalState,
        "Snapshot read time can only be set at the very beginning of transaction.");
    return ResultToStatus(SetupSession(options, deadline, /* arena= */ nullptr));
  }

  Status WaitForBackendsCatalogVersion(
      const PgWaitForBackendsCatalogVersionRequestPB& req,
      PgWaitForBackendsCatalogVersionResponsePB* resp,
      rpc::RpcContext* context) {
    // TODO(jason): send deadline to client.
    const int num_lagging_backends = VERIFY_RESULT(client_.WaitForYsqlBackendsCatalogVersion(
        req.database_oid(), req.catalog_version(), context->GetClientDeadline(),
        req.requestor_pg_backend_pid()));
    resp->set_num_lagging_backends(num_lagging_backends);
    return Status::OK();
  }

  void BackfillIndex(
      const PgBackfillIndexRequestPB& req, PgBackfillIndexResponsePB* resp,
      rpc::RpcContext&& context, PgSessionGuard& guard) {
    // The PG backend holds a DDL transaction open for the entire backfill duration
    // (StartTransactionCommand at indexcmds.c:2334). Pass it to the master so it can detect when
    // this backend is killed (-> txn aborted) and stop launching new backfill chunks.
    auto meta = GetDdlTransactionMetadata(
        /*use_transaction=*/true, req.use_regular_transaction_block(), context.GetClientDeadline(),
        IsTxnUsingTableLocks(false), DeferReadPoint::kFalse, req.origination_ht());
    std::optional<TransactionMetadata> txn_metadata;
    if (!meta.ok()) {
      LOG(WARNING) << "BackfillIndex: failed to get DDL transaction metadata: " << meta.status();
    } else if (*meta) {
      txn_metadata = **meta;
    }
    BackfillIndexRequest::Run(
        txn_metadata, MakeClientProvider(), req, resp, std::move(context));
  }

  Status StartTableBackfill(
      const PgStartTableBackfillRequestPB& req,
      PgStartTableBackfillResponsePB* resp,
      rpc::RpcContext* context) {
    return client_.StartTableBackfill(
        PgObjectId::GetYbTableIdFromPB(req.source_table_id()),
        req.target_table_oid(), req.transform_fn_oid(),
        req.backfill_timestamp(), req.pg_job_id(),
        context->GetClientDeadline());
  }

  Status CreateTablegroup(
      const PgCreateTablegroupRequestPB& req, PgCreateTablegroupResponsePB* resp,
      rpc::RpcContext* context) {
    VLOG_WITH_FUNC(2) << "req: " << req.DebugString();
    const auto id = PgObjectId::FromPB(req.tablegroup_id());
    const auto tablespace_id = PgObjectId::FromPB(req.tablespace_id());
    RETURN_NOT_OK(SetupSessionForDdl(
      req.use_regular_transaction_block(), req.options(), context->GetClientDeadline()));
    const auto* metadata = VERIFY_RESULT(GetDdlTransactionMetadata(
        true /* use_transaction */, req.use_regular_transaction_block(),
        context->GetClientDeadline(),
        IsTxnUsingTableLocks(req.options().using_table_locks_globally()),
        GetDeferReadPoint(req),
        req.options().origination_ht()));
    const auto s = client_.CreateTablegroup(
        req.database_name(), GetPgsqlNamespaceId(id.database_oid), id.GetYbTablegroupId(),
        tablespace_id.IsValid() ? tablespace_id.GetYbTablespaceId() : "", metadata,
        req.options().active_sub_transaction_id());
    if (s.ok()) {
      return Status::OK();
    }

    SCHECK(!s.IsAlreadyPresent(), InvalidArgument, "Duplicate tablegroup");

    return STATUS_FORMAT(
        InvalidArgument, "Invalid table definition: $0",
        s.ToString(false /* include_file_and_line */, false /* include_code */));
  }

  Status DropTablegroup(
      const PgDropTablegroupRequestPB& req, PgDropTablegroupResponsePB* resp,
      rpc::RpcContext* context) {
    VLOG_WITH_FUNC(2) << "req: " << req.DebugString();
    const auto id = PgObjectId::FromPB(req.tablegroup_id());
    RETURN_NOT_OK(SetupSessionForDdl(
      req.use_regular_transaction_block(), req.options(), context->GetClientDeadline()));
    const auto* metadata = VERIFY_RESULT(GetDdlTransactionMetadata(
        true /* use_transaction */, req.use_regular_transaction_block(),
        context->GetClientDeadline(),
        IsTxnUsingTableLocks(req.options().using_table_locks_globally()),
        GetDeferReadPoint(req),
        req.options().origination_ht()));
    const auto status =
        client_.DeleteTablegroup(GetPgsqlTablegroupId(id.database_oid, id.object_oid), metadata,
        req.options().active_sub_transaction_id());
    if (status.IsNotFound()) {
      return Status::OK();
    }
    return status;
  }

  Status RestartTransactionForRetry(
      const PgRestartTransactionForRetryRequestPB& req,
      PgRestartTransactionForRetryResponsePB* resp, rpc::RpcContext* context) {
    VLOG_WITH_PREFIX_AND_FUNC(2) << req.ShortDebugString();
    TEST_SYNC_POINT("PgClientSession::RestartTransactionForRetry");
    const auto& session = Session(PgClientSessionKind::kPlain);
    // The limits are taken only from a read point with a pending restart, i.e. the one that faced
    // it. If a request with another read time serial no switched the session's read point since,
    // no limits are returned and the retry gets full uncertainty windows: capping at another
    // point's limits, e.g. a clamped catalog read point, could close the retry's windows.
    if (session && session->read_point()->IsRestartRequired()) {
      const auto& read_point = *session->read_point();
      if (const auto global_limit = read_point.GetReadTime().global_limit;
          global_limit.is_valid()) {
        resp->set_global_limit_ht(global_limit.ToUint64());
        auto& local_limits = *resp->mutable_local_limits();
        for (const auto& [tablet, local_limit] : read_point.RestartLocalLimits()) {
          local_limits[tablet] = local_limit.ToUint64();
        }
      }
      // The retry reads at the current time, so it must already be past the restart time, which
      // the restarting read's response propagated to this clock.
      const auto restart_read_ht = read_point.GetRestartReadHt();
      LOG_IF_WITH_PREFIX(DFATAL, read_point.Now() <= restart_read_ht)
          << "Clock is not past the restart time " << restart_read_ht;
    }
    switch (req.kind()) {
      case PgRestartTransactionForRetryRequestPB::FETCH_GLOBAL_LOCAL_LIMITS_ONLY:
        return Status::OK();
      case PgRestartTransactionForRetryRequestPB::REPLACE_DIST_TRANSACTION_ONLY:
        return ReplacePlainTransaction(context->GetClientDeadline());
      case PgRestartTransactionForRetryRequestPB::DEFAULT:
        if (queue_) {
          // Without a distributed transaction the object locks stay with the transaction that is
          // prepared for the session.
          return session && Transaction(PgClientSessionKind::kPlain)
              ? ReplacePlainTransaction(context->GetClientDeadline()) : Status::OK();
        }
        return ResultToStatus(
            SetupSession(req.options(), context->GetClientDeadline(), /* arena= */ nullptr));
      default:
        break;
    }
    return STATUS_FORMAT(InvalidArgument, "Unexpected retry kind: $0", req.kind());
  }

  // The retry's next request starts a new distributed transaction for the same txn_serial_no, with
  // the replaced transaction's priority. The read point is reset so the new transaction does not
  // take the failed attempt's read time as its own (BeginTransactionIfNecessary keeps a read time
  // the session already has), whether the retry reads or writes first. A non-transactional session
  // only releases the failed attempt's object locks: the retry's new read_time_serial_no resets its
  // read point.
  Status ReplacePlainTransaction(CoarseTimePoint deadline) {
    constexpr auto kKind = PgClientSessionKind::kPlain;
    auto& session_data = GetSessionData(kKind);
    auto& txn = session_data.transaction;
    RETURN_NOT_OK(ReleaseObjectLocksIfNecessary(txn, kKind, deadline));
    if (!txn) {
      return Status::OK();
    }
    saved_priority_ = txn->GetPriority();
    txn->Abort();
    session_data.session->SetTransaction(nullptr);
    txn = nullptr;
    ResetReadPoint(kKind);
    return Status::OK();
  }

  // The commands run before every request, see StartRequest.
  Status RunSessionCommands(
      const PgRunSessionCommandsRequestPB& req, PgRunSessionCommandsResponsePB* resp,
      rpc::RpcContext* context) {
    return Status::OK();
  }

  Status RollbackToSubTransaction(
      const PgRollbackToSubTransactionRequestPB& req, PgRollbackToSubTransactionResponsePB* resp,
      rpc::RpcContext* context) {
    VLOG_WITH_PREFIX_AND_FUNC(2) << req.ShortDebugString();
    const auto subtxn_id = req.sub_transaction_id();
    RSTATUS_DCHECK_GE(
        subtxn_id, kMinSubTransactionId,
        InvalidArgument,
        Format("Expected sub_transaction_id to be >= $0", kMinSubTransactionId));
    if (queue_ && !transaction_error_.ok()) {
      return Status::OK();
    }

    /*
    * Currently we do not support a transaction block that has both DDL and DML statements (we
    * support it syntactically but not semantically). Thus, when a DDL is encountered in a
    * transaction block, a separate transaction is created for the DDL statement, which is
    * committed at the end of that statement. This is why there are 2 session objects here, one
    * corresponds to the DML transaction, and the other to a possible separate transaction object
    * created for the DDL. However, subtransaction-id increases across both sessions in YSQL.
    *
    * Rolling back to a savepoint from either the DDL or DML txn will only revert any writes/ lock
    * acquisitions done as part of that txn. Consider the below example, the "Rollback to
    * Savepoint 1" will only revert things done in the DDL's context and not the commands that
    * follow Savepoint 1 in the DML's context.
    *
    * -- Start DML
    * ---- Commands...
    * ---- Savepoint 1
    * ---- Commands...
    * ---- Start DDL
    * ------ Commands...
    * ------ Savepoint 2
    * ------ Commands...
    * ------ Rollback to Savepoint 1
    */
    const auto is_ddl_mode = req.has_options() && req.options().ddl_mode();
    const auto kind = GetSessionKindBasedOnDDLOptions(
        is_ddl_mode, req.has_options() && req.options().ddl_use_regular_transaction_block());

    auto transaction = Transaction(kind);

    if (!transaction) {
      LOG_WITH_PREFIX_AND_FUNC(WARNING)
        << "RollbackToSubTransaction " << subtxn_id
        << " when no distributed transaction of kind"
        << (kind == PgClientSessionKind::kPlain ? "kPlain" : "kAutonomousDdl")
        << " is running. This can happen if no distributed transaction has been started yet"
        << " e.g., BEGIN; SAVEPOINT a; ROLLBACK TO a;";
      return Status::OK();
    }

    // Before rolling back to req.sub_transaction_id(), set the active sub transaction id to be the
    // same as that in the request. This is necessary because of the following reasoning:
    //
    // ROLLBACK TO SAVEPOINT leads to many calls to YBCRollbackToSubTransaction(), not just 1:
    // Assume the current sub-txns are from 1 to 10 and then a ROLLBACK TO X is performed where
    // X corresponds to sub-txn 5. In this case, 6 calls are made to
    // YBCRollbackToSubTransaction() with sub-txn ids: 5, 10, 9, 8, 7, 6, 5. The first call is
    // made in RollbackToSavepoint() but the latter 5 are redundant and called from the
    // AbortSubTransaction() handling for each sub-txn.
    //
    // Now consider the following scenario:
    //   1. In READ COMMITTED isolation, a new internal sub transaction is created at the start of
    //      each statement (even a ROLLBACK TO). So, a ROLLBACK TO X like above, will first create a
    //      new internal sub-txn 11.
    //   2. YBCRollbackToSubTransaction() will be called 7 times on sub-txn ids:
    //        5, 11, 10, 9, 8, 7, 6
    //
    //  So, it is necessary to first bump the active-sub txn id to 11 and then perform the rollback.
    //  Otherwise, an error will be thrown that the sub-txn doesn't exist when
    //  YBCRollbackToSubTransaction() is called for sub-txn id 11.

    if (req.has_options()) {
      RSTATUS_DCHECK_GE(
          req.options().active_sub_transaction_id(), kMinSubTransactionId,
          InvalidArgument,
          Format("Expected active_sub_transaction_id to be >= $0", kMinSubTransactionId));
      transaction->SetActiveSubTransaction(req.options().active_sub_transaction_id());
    }

    RSTATUS_DCHECK(transaction->HasSubTransaction(subtxn_id), InvalidArgument,
                   Format("Transaction $0 of kind $1 doesn't have sub transaction $2",
                          transaction->id(),
                          kind == PgClientSessionKind::kPlain ? "kPlain" : "kAutonomousDdl",
                          subtxn_id));
    const auto deadline = context->GetClientDeadline();
    bool is_heartbeat_aborted_or_expired = false;
    RETURN_NOT_OK(
        transaction->RollbackToSubTransaction(
            subtxn_id, deadline, &is_heartbeat_aborted_or_expired));

    if (YsqlDdlSavepointEnabled() &&
        is_ddl_mode && req.options().ddl_use_regular_transaction_block() &&
        // Ensure that we have executed a DDL in this transaction block.
        // We can arrive here in case a transaction aborts due to a failure
        // during processing a DDL. In that case, ddl_mode in the request will
        // be true since we start the ddl_mode upon receiving a DDL statement.
        !ddl_txn_metadata_.transaction_id.IsNil()) {
      RSTATUS_DCHECK(ddl_txn_metadata_.transaction_id == transaction->id(), IllegalState,
                     Format("Unexpected DDL transaction metadata found. Expected: $0, found: $1",
                            transaction->id(), ddl_txn_metadata_.transaction_id));

      // Prevent split-brain: if the transaction is completely aborted at the DocDB level,
      // we must propagate an error back to PostgreSQL so it triggers a full rollback and
      // clears the stale relcache.
      if (is_heartbeat_aborted_or_expired) {
        return STATUS_FORMAT(
            Aborted,
            "Distributed transaction $0 was aborted due to deadlock or other failure",
            transaction->id());
      }

      RETURN_NOT_OK(client_.RollbackDocdbSchemaToSubtxn(ddl_txn_metadata_, subtxn_id));
      RETURN_NOT_OK(
          client_.WaitForRollbackDocdbSchemaToSubtxnToFinish(ddl_txn_metadata_, subtxn_id));
    }

    return ReleaseObjectLocksIfNecessary(
        transaction, kind, deadline, is_ddl_mode, GlobalObjectLocksReleaseMode::kAsync, subtxn_id);
  }

  void FinishTransaction(
      const PgFinishTransactionRequestPB& req, PgFinishTransactionResponsePB* resp,
      rpc::RpcContext&& context, PgSessionGuard& guard) {
    TransitOwner context_owner{std::move(context)};
    const auto opt_status = DoFinishTransaction(req, resp, context_owner, guard);
    if (opt_status) {
      if (!context_owner.Owns()) {
        LOG_WITH_FUNC(DFATAL)
            << "RpcContext ownership was unexpectedly transferred, unable to send response";
        return;
      }
      StatusToPB(*opt_status, resp->mutable_status());
      context_owner->RespondSuccess();
    }
  }

  Status CleanupObjectLocks() {
    // Release session object locks if any.
    if (auto txn = GetSessionData(PgClientSessionKind::kPgSession).transaction; txn) {
      VLOG_WITH_FUNC(1) << "Releasing session object locks of txn " << txn->id().ToString();
      auto release_req = std::make_shared<master::ReleaseObjectLocksGlobalRequestPB>(
          ReleaseRequestFor<master::ReleaseObjectLocksGlobalRequestPB>(
              instance_uuid(), txn->id(), std::nullopt /* subtxn */, lease_epoch_,
              context_.clock.get()));
      ReleaseWithRetriesGlobal(
          client_, ts_lock_manager(), txn->id(), std::nullopt /* subtxn */, release_req);
    }
    auto deadline = CoarseMonoClock::Now() +
                    MonoDelta::FromMilliseconds(FLAGS_tserver_yb_client_default_timeout_ms);
    return MergeStatus(
        ReleaseObjectLocksIfNecessary(
            GetSessionData(PgClientSessionKind::kPlain).transaction, PgClientSessionKind::kPlain,
            deadline),
        ReleaseObjectLocksIfNecessary(
            GetSessionData(PgClientSessionKind::kAutonomousDdl).transaction,
            PgClientSessionKind::kAutonomousDdl, deadline));
  }

  void Perform(
      PgPerformRequestMsg& req, PgPerformResponseMsg& resp, rpc::RpcContext&& context,
      const PgTablesQueryResult& tables) {
    auto query = RpcQuery<PerformQueryTraits>::MakeShared(
        id_, pid_, req, resp, std::move(context), table_cache());
    auto& ctx = query->context;
    const auto status = DoPerform(tables, query->SharedData(), ctx.GetClientDeadline(), &ctx);
    if (!status.ok()) {
      query->SendErrorResponse(status);
    }
  }

  Status InsertSequenceTuple(
      const PgInsertSequenceTupleRequestMsg& req, PgInsertSequenceTupleResponseMsg* resp,
      rpc::RpcContext* context) {
    PgObjectId table_oid(kPgSequencesDataDatabaseOid, kPgSequencesDataTableOid);
    auto result = table_cache().Get(table_oid.GetYbTableId());
    if (!result.ok()) {
      RETURN_NOT_OK(CreateSequencesDataTable(&client_, context->GetClientDeadline()));
      // Try one more time.
      result = table_cache().Get(table_oid.GetYbTableId());
    }
    auto table = VERIFY_RESULT(std::move(result));

    auto arena = ObtainArena(context, *resp);
    auto psql_write = client::YBPgsqlWriteOp::NewInsert(table, arena, &context->sidecars());
    StampSequenceOp(*psql_write, req);

    auto write_request = psql_write->mutable_request();
    RETURN_NOT_OK(SetCatalogVersion(req, write_request));
    write_request->add_partition_column_values()->mutable_value()->set_int64_value(req.db_oid());
    write_request->add_partition_column_values()->mutable_value()->set_int64_value(req.seq_oid());

    auto* column_value = write_request->add_column_values();
    column_value->set_column_id(table->schema().ColumnId(kPgSequenceLastValueColIdx));
    column_value->mutable_expr()->mutable_value()->set_int64_value(req.last_val());

    column_value = write_request->add_column_values();
    column_value->set_column_id(table->schema().ColumnId(kPgSequenceIsCalledColIdx));
    column_value->mutable_expr()->mutable_value()->set_bool_value(req.is_called());

    auto& session = EnsureSession(
        PgClientSessionKind::kSequence, context->GetClientDeadline(), arena);
    // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
    auto s = session->TEST_ApplyAndFlush(psql_write);
    if (!s.ok() || psql_write->response().status() ==
        PgsqlResponsePB_RequestStatus::PgsqlResponsePB_RequestStatus_PGSQL_STATUS_OK) {
      return s;
    }
    return STATUS_FORMAT(
        InternalError, "Unknown error while trying to insert into sequences_data DocDB table: $0",
        PgsqlResponsePB::RequestStatus_Name(psql_write->response().status()));
  }

  // Drop the server-side TServer cache entry for the given sequence so that a subsequent nextval
  // does not hand out stale values after the sequence was modified out-of-band (setval(),
  // ALTER SEQUENCE ... RESTART, or DROP). The cache method is a runtime flag, so this runs even
  // when it is not currently "server": a later switch back to "server" must not serve a range
  // cached before this call. No-op when the sequence has no cache entry.
  Status InvalidateSequenceCacheEntry(
      PgOid db_oid, PgOid sequence_oid, CoarseTimePoint deadline) {
    const PgObjectId sequence_id(db_oid, sequence_oid);
    return sequence_cache().Invalidate(sequence_id, ToSteady(deadline));
  }

  Status UpdateSequenceTuple(
      const PgUpdateSequenceTupleRequestMsg& req, PgUpdateSequenceTupleResponseMsg* resp,
      rpc::RpcContext* context) {
    RETURN_NOT_OK(ValidateSequenceModificationFunctionForXCluster(req.db_oid()));

    PgObjectId table_oid(kPgSequencesDataDatabaseOid, kPgSequencesDataTableOid);
    auto table = VERIFY_RESULT(table_cache().Get(table_oid.GetYbTableId()));

    auto arena = ObtainArena(context, *resp);
    auto psql_write = client::YBPgsqlWriteOp::NewUpdate(table, arena, &context->sidecars());
    StampSequenceOp(*psql_write, req);

    auto write_request = psql_write->mutable_request();
    RETURN_NOT_OK(SetCatalogVersion(req, write_request));
    write_request->add_partition_column_values()->mutable_value()->set_int64_value(req.db_oid());
    write_request->add_partition_column_values()->mutable_value()->set_int64_value(req.seq_oid());

    auto* column_value = write_request->add_column_new_values();
    column_value->set_column_id(table->schema().ColumnId(kPgSequenceLastValueColIdx));
    column_value->mutable_expr()->mutable_value()->set_int64_value(req.last_val());

    column_value = write_request->add_column_new_values();
    column_value->set_column_id(table->schema().ColumnId(kPgSequenceIsCalledColIdx));
    column_value->mutable_expr()->mutable_value()->set_bool_value(req.is_called());

    auto where_pb = write_request->mutable_where_expr()->mutable_condition();

    if (req.has_expected()) {
      // WHERE clause => WHERE last_val == expected_last_val AND is_called == expected_is_called.
      where_pb->set_op(QL_OP_AND);

      auto cond = where_pb->add_operands()->mutable_condition();
      cond->set_op(QL_OP_EQUAL);
      cond->add_operands()->set_column_id(table->schema().ColumnId(kPgSequenceLastValueColIdx));
      cond->add_operands()->mutable_value()->set_int64_value(req.expected_last_val());

      cond = where_pb->add_operands()->mutable_condition();
      cond->set_op(QL_OP_EQUAL);
      cond->add_operands()->set_column_id(table->schema().ColumnId(kPgSequenceIsCalledColIdx));
      cond->add_operands()->mutable_value()->set_bool_value(req.expected_is_called());
    } else {
      where_pb->set_op(QL_OP_EXISTS);
    }

    // For compatibility set deprecated column_refs
    write_request->mutable_column_refs()->add_ids(
        table->schema().ColumnId(kPgSequenceLastValueColIdx));
    write_request->mutable_column_refs()->add_ids(
        table->schema().ColumnId(kPgSequenceIsCalledColIdx));
    // Same values, to be consumed by current TServers
    write_request->add_col_refs()->set_column_id(
        table->schema().ColumnId(kPgSequenceLastValueColIdx));
    write_request->add_col_refs()->set_column_id(
        table->schema().ColumnId(kPgSequenceIsCalledColIdx));

    auto& session = EnsureSession(
        PgClientSessionKind::kSequence, context->GetClientDeadline(), arena);
    // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
    auto flush_status = session->TEST_ApplyAndFlush(psql_write);
    // Invalidate even if flush failed: TimedOut/NetworkError may still mean the write applied,
    // and clearing the cache when it did not is harmless.
    auto invalidate_status = InvalidateSequenceCacheEntry(
        narrow_cast<PgOid>(req.db_oid()), narrow_cast<PgOid>(req.seq_oid()),
        context->GetClientDeadline());
    RETURN_NOT_OK(flush_status);
    resp->set_skipped(psql_write->response().skipped());
    return invalidate_status;
  }

  // The functions from here to RunFinishTransaction are used when the session belongs to a worker.
  // Then they take the place of ProcessSharedRequest, Perform, AcquireObjectLock and
  // FinishTransaction. See pg_session_worker.h for the rules.

  void SetQueue(PgSessionQueue& queue) { queue_ = &queue; }

  // Any thread.
  void RunPerform(
      PgPerformRequestMsg& req, PgPerformResponseMsg& resp, rpc::RpcContext&& context) {
    auto query = RpcQuery<PerformQueryTraits>::MakeShared(
        id_, pid_, req, resp, std::move(context), table_cache());
    queue_->worker().Post([this, self = SharedSessionFromThis(), query,
                           scope = MakeRpcScope(&query->context)] {
      PerformCoroutine(
          self, query, query->SharedData(), query->context.GetClientDeadline(), &query->context,
          scope);
    });
  }

  // Any thread.
  void RunAcquireObjectLock(
      const PgAcquireObjectLockRequestMsg& req, PgAcquireObjectLockResponseMsg* resp,
      rpc::RpcContext&& context) {
    auto query =
        RpcQuery<ObjectLockQueryTraits>::MakeShared(id_, pid_, req, *resp, std::move(context));
    queue_->worker().Post([this, self = SharedSessionFromThis(), query,
                           scope = MakeRpcScope(&query->context)] {
      AcquireObjectLockCoroutine(
          self, query, query->SharedData(), query->context.GetClientDeadline(), scope);
    });
  }

  // Any thread.
  void RunFinishTransaction(
      const PgFinishTransactionRequestPB& req, PgFinishTransactionResponsePB* resp,
      rpc::RpcContext&& context) {
    auto holder = MakeSharedFromMoveOnly(
        MakeTypedPBRpcContextHolder(req, resp, std::move(context)));
    queue_->worker().Post([this, self = SharedSessionFromThis(), holder,
                           scope = MakeRpcScope(&holder->context())] {
      FinishTransactionCoroutine(self, holder, scope);
    });
  }

  // Worker thread only.
  void RunSharedRequest(size_t size, SharedExchange* exchange) {
    ReleaseAbandonedBigSharedMemSegment();
    auto input = to_uchar_ptr(exchange->Obtain(size));
    const auto req_type = static_cast<tserver::PgSharedExchangeReqType>(*input);
    ++input;
    --size;
    switch (req_type) {
      case tserver::PgSharedExchangeReqType::PERFORM:
        return RunSharedQuery<PerformQueryTraits>(*exchange, input, size, table_cache());
      case tserver::PgSharedExchangeReqType::ACQUIRE_OBJECT_LOCK:
        return RunSharedQuery<ObjectLockQueryTraits>(*exchange, input, size);
      case tserver::PgSharedExchangeReqType_INT_MIN_SENTINEL_DO_NOT_USE_: [[fallthrough]];
      case tserver::PgSharedExchangeReqType_INT_MAX_SENTINEL_DO_NOT_USE_: break;
    }
    FATAL_INVALID_PB_ENUM_VALUE(tserver::PgSharedExchangeReqType, req_type);
  }

  // Worker thread only. For the requests that are not coroutines.
  template <class StepPB, class OptionsPB>
  PgSessionAwaitable<Result<PgSessionTurn>> StartRequest(
      const StepPB& step, const OptionsPB& options, CoarseTimePoint deadline,
      ash::WaitStateInfoPtr wait_state, TracePtr trace) {
    const auto scope = MakeScope(std::move(wait_state), std::move(trace));
    co_return co_await StartRequest(
        step, options, TransactionFullLocality::RegionLocal(), deadline, scope);
  }

  // Gives the turn to a rollback to a savepoint. It has nothing to do in a transaction that has
  // failed, see RollbackToSubTransaction. An error would close the connection.
  PgSessionAwaitable<Result<PgSessionTurn>> StartRollback(
      const PgPerformOptionsPB& options, CoarseTimePoint deadline, ash::WaitStateInfoPtr wait_state,
      TracePtr trace) {
    const auto scope = MakeScope(std::move(wait_state), std::move(trace));
    const auto& step = options.session_step();
    CO_ASSIGN_OR_RETURN(auto turn, co_await TakeTurn(
        step, options, TransactionFullLocality::RegionLocal(), deadline, scope));
    if (step.transaction() && transaction_error_.ok()) {
      CO_RETURN_NOT_OK(CheckTransactionOpen(step.transaction()));
    }
    // A commit after it must cover what was written before it.
    co_await queue_->WritesFinished();
    co_return std::move(turn);
  }

  size_t SaveData(const RefCntBuffer& buffer, WriteBuffer&& sidecars) {
    std::lock_guard lock(pending_data_mutex_);
    for (size_t i = 0; i != pending_data_.size(); ++i) {
      if (pending_data_[i].empty()) {
        pending_data_[i].AddBlock(buffer, 0);
        pending_data_[i].Take(&sidecars);
        return i;
      }
    }
    pending_data_.emplace_back(0);
    pending_data_.back().AddBlock(buffer, 0);
    pending_data_.back().Take(&sidecars);
    return pending_data_.size() - 1;
  }

  Status FetchData(
      const PgFetchDataRequestPB& req, PgFetchDataResponsePB* resp,
      rpc::RpcContext* context) {
    size_t data_id = req.data_id();
    std::lock_guard lock(pending_data_mutex_);
    if (data_id >= pending_data_.size() || pending_data_[data_id].empty()) {
      return STATUS_FORMAT(NotFound, "Data $0 not found for session $1", data_id, id_);
    }
    context->sidecars().Start().Take(&pending_data_[data_id]);
    return Status::OK();
  }

  // Allocate the next sequence range in sequences_data and return its start and end.
  Result<std::pair<int64_t, int64_t>> AllocateSequenceRange(
      const PgFetchSequenceTupleRequestMsg& req, PgFetchSequenceTupleResponseMsg* resp,
      rpc::RpcContext* context) {
    using pggate::PgDocData;

    PgObjectId table_oid(kPgSequencesDataDatabaseOid, kPgSequencesDataTableOid);
    auto table = VERIFY_RESULT(table_cache().Get(table_oid.GetYbTableId()));

    auto arena = ObtainArena(context, *resp);
    auto psql_write = client::YBPgsqlWriteOp::NewFetchSequence(table, arena, &context->sidecars());
    StampSequenceOp(*psql_write, req);

    auto* write_request = psql_write->mutable_request();
    RETURN_NOT_OK(SetCatalogVersion(req, write_request));
    write_request->add_partition_column_values()->mutable_value()->set_int64_value(req.db_oid());
    write_request->add_partition_column_values()->mutable_value()->set_int64_value(req.seq_oid());

    auto* fetch_sequence_params = write_request->mutable_fetch_sequence_params();
    fetch_sequence_params->set_fetch_count(req.fetch_count());
    fetch_sequence_params->set_inc_by(req.inc_by());
    fetch_sequence_params->set_min_value(req.min_value());
    fetch_sequence_params->set_max_value(req.max_value());
    fetch_sequence_params->set_cycle(req.cycle());

    write_request->add_col_refs()->set_column_id(
        table->schema().ColumnId(kPgSequenceLastValueColIdx));
    write_request->add_col_refs()->set_column_id(
        table->schema().ColumnId(kPgSequenceIsCalledColIdx));

    auto& session = EnsureSession(
        PgClientSessionKind::kSequence, context->GetClientDeadline(), arena);
    session->Apply(std::move(psql_write));
    // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
    auto fetch_status = session->TEST_FlushAndGetOpsErrors();
    RETURN_NOT_OK(CombineErrorsToStatus(fetch_status.errors, fetch_status.status));

    // Expect exactly two rows on success: sequence value range start and end, each as a single
    // value in its own row. Even if a single value is fetched, both should be equal. If no value is
    // fetched, the response should come with an error.
    Slice cursor;
    int64_t row_count;
    PgDocData::LoadCache(context->sidecars().GetFirst(), &row_count, &cursor);
    if (row_count != 2) {
      return STATUS_FORMAT(
          InternalError, "Invalid row count has been fetched from sequence $0", req.seq_oid());
    }

    // Get the range start
    if (PgDocData::ReadHeaderIsNull(&cursor)) {
      return STATUS_FORMAT(InternalError,
                           "Invalid value range start has been fetched from sequence $0",
                           req.seq_oid());
    }
    auto first_value = PgDocData::ReadNumber<int64_t>(&cursor);

    // Get the range end
    if (PgDocData::ReadHeaderIsNull(&cursor)) {
      return STATUS_FORMAT(InternalError,
                           "Invalid value range end has been fetched from sequence $0",
                           req.seq_oid());
    }
    auto last_value = PgDocData::ReadNumber<int64_t>(&cursor);
    return std::make_pair(first_value, last_value);
  }

  Status FetchSequenceTuple(
      const PgFetchSequenceTupleRequestMsg& req, PgFetchSequenceTupleResponseMsg* resp,
      rpc::RpcContext* context) {
    RETURN_NOT_OK(ValidateSequenceModificationFunctionForXCluster(req.db_oid()));

    const auto db_oid = narrow_cast<PgOid>(req.db_oid());
    const auto inc_by = req.inc_by();
    std::shared_ptr<PgSequenceCache::Entry> cache_entry;
    if (FLAGS_ysql_sequence_cache_method == "server") {
      const PgObjectId sequence_id(db_oid, narrow_cast<uint32_t>(req.seq_oid()));
      cache_entry = VERIFY_RESULT(
          sequence_cache().GetWhenAvailable(sequence_id, ToSteady(context->GetClientDeadline())));
      DCHECK(cache_entry);
    }
    // On exit we should notify a waiter for this sequence id that it is available.
    auto sequence_entry_notifier = cache_entry
        ? MakeOptionalScopeExit([&cache_entry] { cache_entry->NotifyWaiter(); })
        : std::nullopt;

    auto sequence_value = cache_entry
        ? cache_entry->GetValueIfCached(inc_by, sequence_cache().DatabaseEpoch(db_oid))
        : std::nullopt;
    // If the cache has a value, return immediately.
    if (sequence_value) {
      // Since the TServer cache is enabled, the connection cache size is implicitly 1
      // so the first and last value are the same.
      resp->set_first_value(*sequence_value);
      resp->set_last_value(*sequence_value);
      return Status::OK();
    }

    // Retry when the database epoch moves during the DocDB fetch. The range already written to
    // sequences_data is left unused; returning it could reinstall values from before switchover.
    for (;;) {
      const uint64_t epoch_at_fetch = sequence_cache().DatabaseEpoch(db_oid);
      std::pair<int64_t, int64_t> first_last_pair =
          VERIFY_RESULT(AllocateSequenceRange(req, resp, context));
      const uint64_t epoch_now = sequence_cache().DatabaseEpoch(db_oid);

      if (epoch_now != epoch_at_fetch) {
        // Epoch moved while this range was allocated. Do not cache it and do not hand it out.
        if (CoarseMonoClock::Now() >= context->GetClientDeadline()) {
          return STATUS_FORMAT(TimedOut,
              "Timed out refetching sequence $0 after cache epoch change", req.seq_oid());
        }
        context->sidecars().Reset();
        continue;
      }

      // cache_entry is non-null only in 'server' mode. That mode keeps
      // the allocated block in the TServer cache and returns one value.
      // 'connection' mode has no entry, so the allocated block is returned as-is.
      if (cache_entry) {
        cache_entry->SetRange(first_last_pair.first, first_last_pair.second, epoch_now);
        auto optional_sequence_value = cache_entry->GetValueIfCached(inc_by, epoch_now);
        RSTATUS_DCHECK(
            optional_sequence_value.has_value(), InternalError,
            "Value for sequence $0 was not found.", req.seq_oid());
        // Since the TServer cache is enabled, the connection cache size is implicitly 1
        // so the first and last value are the same.
        first_last_pair.first = first_last_pair.second = *optional_sequence_value;
      }

      resp->set_first_value(first_last_pair.first);
      resp->set_last_value(first_last_pair.second);
      return Status::OK();
    }
  }

  Status ReadSequenceTuple(
      const PgReadSequenceTupleRequestMsg& req, PgReadSequenceTupleResponseMsg* resp,
      rpc::RpcContext* context) {
    using pggate::PgDocData;
    using pggate::PgWireDataHeader;
    VLOG(5) << Format("Servicing ReadSequenceTuple RPC: $0", req.ShortDebugString());
    PgObjectId table_oid(kPgSequencesDataDatabaseOid, kPgSequencesDataTableOid);
    auto table = VERIFY_RESULT(table_cache().Get(table_oid.GetYbTableId()));

    auto arena = ObtainArena(context, *resp);
    auto psql_read = client::YBPgsqlReadOp::NewSelect(table, arena, &context->sidecars());

    auto read_request = psql_read->mutable_request();
    RETURN_NOT_OK(SetCatalogVersion(req, read_request));
    read_request->add_partition_column_values()->mutable_value()->set_int64_value(req.db_oid());
    read_request->add_partition_column_values()->mutable_value()->set_int64_value(req.seq_oid());

    read_request->add_targets()->set_column_id(
        table->schema().ColumnId(kPgSequenceLastValueColIdx));
    read_request->add_targets()->set_column_id(
        table->schema().ColumnId(kPgSequenceIsCalledColIdx));

    // For compatibility set deprecated column_refs
    read_request->mutable_column_refs()->add_ids(
        table->schema().ColumnId(kPgSequenceLastValueColIdx));
    read_request->mutable_column_refs()->add_ids(
        table->schema().ColumnId(kPgSequenceIsCalledColIdx));
    // Same values, to be consumed by current TServers
    read_request->add_col_refs()->set_column_id(
        table->schema().ColumnId(kPgSequenceLastValueColIdx));
    read_request->add_col_refs()->set_column_id(
        table->schema().ColumnId(kPgSequenceIsCalledColIdx));
    std::optional<uint64_t> read_time = std::nullopt;
    if (req.read_time() != 0) {
      read_time = req.read_time();
    }

    auto& session = EnsureSession(
        PgClientSessionKind::kSequence, context->GetClientDeadline(), arena, read_time);
    // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
    RETURN_NOT_OK(session->TEST_ApplyAndFlush(psql_read));

    CHECK_EQ(*psql_read->sidecar_index(), 0);

    Slice cursor;
    int64_t row_count = 0;
    PgDocData::LoadCache(context->sidecars().GetFirst(), &row_count, &cursor);
    if (row_count == 0) {
      return STATUS_FORMAT(NotFound, "Unable to find relation for sequence $0", req.seq_oid());
    }
    if (PgDocData::ReadHeaderIsNull(&cursor)) {
      return STATUS_FORMAT(NotFound, "Unable to find relation for sequence $0", req.seq_oid());
    }
    auto last_val = PgDocData::ReadNumber<int64_t>(&cursor);
    resp->set_last_val(last_val);

    if (PgDocData::ReadHeaderIsNull(&cursor)) {
      return STATUS_FORMAT(NotFound, "Unable to find relation for sequence $0", req.seq_oid());
    }
    auto is_called = PgDocData::ReadNumber<bool>(&cursor);
    resp->set_is_called(is_called);
    return Status::OK();
  }

  Status DeleteSequenceTuple(
      const PgDeleteSequenceTupleRequestMsg& req, PgDeleteSequenceTupleResponseMsg* resp,
      rpc::RpcContext* context) {
    PgObjectId table_oid(kPgSequencesDataDatabaseOid, kPgSequencesDataTableOid);
    auto table = VERIFY_RESULT(table_cache().Get(table_oid.GetYbTableId()));

    auto arena = ObtainArena(context, *resp);
    auto psql_delete(client::YBPgsqlWriteOp::NewDelete(table, arena, &context->sidecars()));
    StampSequenceOp(*psql_delete, req);
    auto delete_request = psql_delete->mutable_request();

    delete_request->add_partition_column_values()->mutable_value()->set_int64_value(req.db_oid());
    delete_request->add_partition_column_values()->mutable_value()->set_int64_value(req.seq_oid());

    auto& session = EnsureSession(
        PgClientSessionKind::kSequence, context->GetClientDeadline(), arena);
    // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
    auto flush_status = session->TEST_ApplyAndFlush(std::move(psql_delete));
    // Invalidate even if flush failed: TimedOut/NetworkError may still mean the delete applied,
    // and clearing the cache when it did not is harmless.
    auto invalidate_status = InvalidateSequenceCacheEntry(
        narrow_cast<PgOid>(req.db_oid()), narrow_cast<PgOid>(req.seq_oid()),
        context->GetClientDeadline());
    RETURN_NOT_OK(flush_status);
    return invalidate_status;
  }

  Status DeleteDBSequences(
      const PgDeleteDBSequencesRequestMsg& req, PgDeleteDBSequencesResponseMsg* resp,
      rpc::RpcContext* context) {
    PgObjectId table_oid(kPgSequencesDataDatabaseOid, kPgSequencesDataTableOid);
    auto table_res = table_cache().Get(table_oid.GetYbTableId());
    if (!table_res.ok()) {
      // Sequence table is not yet created.
      return Status::OK();
    }

    auto table = std::move(*table_res);
    if (table == nullptr) {
      return Status::OK();
    }

    auto arena = ObtainArena(context, *resp);
    auto psql_delete = client::YBPgsqlWriteOp::NewDelete(table, arena, &context->sidecars());
    StampSequenceOp(*psql_delete, req);
    auto delete_request = psql_delete->mutable_request();

    delete_request->add_partition_column_values()->mutable_value()->set_int64_value(req.db_oid());

    auto& session = EnsureSession(
        PgClientSessionKind::kSequence, context->GetClientDeadline(), arena);
    // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
    return session->TEST_ApplyAndFlush(std::move(psql_delete));
  }

  void GetTableKeyRanges(
      PgGetTableKeyRangesRequestMsg const& req,
      PgGetTableKeyRangesResponseMsg* resp, rpc::RpcContext&& context, PgSessionGuard&) {
    const auto table = table_cache().Get(PgObjectId::GetYbTableIdFromPB(req.table_id()));
    resp->set_current_ht(clock()->Now().ToUint64());
    if (!table.ok()) {
      StatusToPB(table.status(), resp->mutable_status());
      context.RespondSuccess();
      return;
    }

    auto arena = ObtainArena(&context, *resp);
    // Every request on the catalog session sets its own read time, so resetting it here doesn't
    // affect other requests.
    auto& session = EnsureSession(
        PgClientSessionKind::kLegacyCatalog, context.GetClientDeadline(), arena);
    session->ResetReadPoint();

    // TODO(get_table_key_ranges): consider using separate GetTabletKeyRanges RPC to tablet leader
    // instead of passing through YBSession.
    auto psql_read = client::YBPgsqlReadOp::NewSelect(
        *table, arena, &context.sidecars());

    auto* read_request = psql_read->mutable_request();

    read_request->set_limit(req.max_num_ranges());
    read_request->set_is_forward_scan(req.is_forward());
    auto* embedded_req = read_request->mutable_get_tablet_key_ranges_request();

    // IsInclusive is actually ignored by Tablet::GetTabletKeyRanges, it does not matter for
    // the parallel ranges collection. We set it here to route the request to the correct tablet,
    // if the bound is equal to the tablet key.
    if (!req.lower_bound_key().empty()) {
      read_request->mutable_lower_bound()->set_is_inclusive(true);
      for (auto* dest_key :
           {embedded_req->mutable_lower_bound_key(),
            read_request->mutable_lower_bound()->mutable_key(),
            read_request->mutable_partition_key()}) {
        *dest_key = req.lower_bound_key();
      }
    }
    if (!req.upper_bound_key().empty()) {
      read_request->mutable_upper_bound()->set_is_inclusive(false);
      *embedded_req->mutable_upper_bound_key() = req.upper_bound_key();
      read_request->mutable_upper_bound()->dup_key(
          UpperBoundRoutingKey((*table)->InternalSchema(), req.upper_bound_key()));
    }
    embedded_req->set_range_size_bytes(req.range_size_bytes());
    embedded_req->set_max_key_length(req.max_key_length());

    session->Apply(psql_read);
    session->FlushAsync([callback = MakeRpcOperationCompletionCallback(
                             std::move(context), resp, /* clock = */ nullptr)](
                            client::FlushStatus* flush_status) {
      callback(CombineErrorsToStatus(flush_status->errors, flush_status->status));
    });
  }

  Status DoHandleSharedExchangeQuery(
      const RequestProcessingPreconditionWaiter& precondition_waiter, PerformQueryDataPtr&& data,
      CoarseTimePoint deadline) {
    boost::container::small_vector<TableId, 4> table_ids;
    PreparePgTablesQuery(data->req, table_ids);
    auto tables_res = table_cache().GetTables(table_ids, deadline);
    // To avoid waiting by further requests for predecessor make sure request is registered.
    // In case of table lookup failure request is not going to be processed, so no reasons to wait
    // for appropriate preconditions till request's deadline.
    const auto status = precondition_waiter(
        data->req.sequence_num(), tables_res.ok() ? deadline : CoarseMonoClock::Now());
    RETURN_NOT_OK(tables_res);
    RETURN_NOT_OK(status);
    return DoPerform(*tables_res, data, deadline);
  }

  Status DoHandleSharedExchangeQuery(
      const RequestProcessingPreconditionWaiter&, ObjectLockQueryDataPtr&& data,
      CoarseTimePoint deadline) {
    return DoAcquireObjectLock(data, deadline);
  }

  template <QueryTraitsType T, class... Args>
  Status DoHandleSharedExchangeQuery(
      const RequestProcessingPreconditionWaiter& precondition_waiter, SharedExchangeQuery<T>& query,
      uint8_t* input, size_t size, uint64_t session_id, pid_t session_pid, Args&&... args) {
    auto [data, deadline] = VERIFY_RESULT(
        query.ParseRequest(input, size, session_id, std::forward<Args>(args)...));
    auto wait_state = yb::ash::WaitStateInfo::CreateIfAshIsEnabled<yb::ash::WaitStateInfo>();
    ADOPT_WAIT_STATE(wait_state);
    SCOPED_WAIT_STATUS(OnCpu_Active);
    std::optional<ash::ScopedWaitStateTracking> track_guard;
    if (wait_state) {
      InitSharedMemoryPgWaitState(*wait_state, query.ash_metadata(), T::kMethodName);
      if constexpr (T::kTrackWaitStateUntilResponse) {
        query.TrackWaitStateUntilResponse(wait_state);
      } else {
        track_guard.emplace(T::AshTracker(), wait_state);
      }
    }
    if (PREDICT_FALSE(context_.TEST_mock_service != nullptr) &&
        VERIFY_RESULT(TEST_HandleSharedQueryMocks(
            context_.TEST_mock_service, *data, deadline))) {
      return Status::OK();
    }

    dist_trace::ScopedAdoptSpan trace_scope(query.trace_span());
    return DoHandleSharedExchangeQuery(precondition_waiter, std::move(data), deadline);
  }

  template <QueryTraitsType T, class... Args>
  void HandleSharedExchangeQuery(
      const RequestProcessingPreconditionWaiter& precondition_waiter,
      SharedExchange& exchange, uint8_t* input, size_t size, Args&&... args) {
    auto query = SharedExchangeQuery<T>::MakeShared(
        SharedSessionFromThis(), exchange, stats_exchange_response_size(),
        shared_exchange_queries_);
    const auto status = DoHandleSharedExchangeQuery(
        precondition_waiter, *query, input, size, id(), pid_, std::forward<Args>(args)...);
    if (!status.ok()) {
      query->SendErrorResponse(status);
    }
  }

  void ProcessSharedRequest(
      size_t size, SharedExchange* exchange,
      const RequestProcessingPreconditionWaiter& precondition_waiter) {
    ReleaseAbandonedBigSharedMemSegment();
    auto input = to_uchar_ptr(exchange->Obtain(size));
    const auto req_type_id = *input;
    input += sizeof(req_type_id);
    size -= sizeof(req_type_id);
    auto req_type = static_cast<tserver::PgSharedExchangeReqType>(req_type_id);
    switch (req_type) {
      case tserver::PgSharedExchangeReqType::PERFORM:
        return HandleSharedExchangeQuery<PerformQueryTraits>(
            precondition_waiter, *exchange, input, size, table_cache());
      case tserver::PgSharedExchangeReqType::ACQUIRE_OBJECT_LOCK:
        return HandleSharedExchangeQuery<ObjectLockQueryTraits>(
            precondition_waiter, *exchange, input, size);
      case tserver::PgSharedExchangeReqType_INT_MIN_SENTINEL_DO_NOT_USE_: [[fallthrough]];
      case tserver::PgSharedExchangeReqType_INT_MAX_SENTINEL_DO_NOT_USE_: break;
    }
    LOG_WITH_PREFIX_AND_FUNC(DFATAL)
        << "Unexpected request type with id: " << req_type_id
        << ", min allowed: " << tserver::PgSharedExchangeReqType_MIN
        << ", max allowed: " << tserver::PgSharedExchangeReqType_MAX
        << ". Would lead to pg backend timing out/entering a stuck state.";
    FATAL_INVALID_PB_ENUM_VALUE(tserver::PgSharedExchangeReqType, req_type);
  }

  // Postgres releases the big shared memory segment before reusing the exchange for the next
  // request. It could only skip the release after a request failure, like a timeout, when the
  // response is abandoned without being loaded. So when a new request is received via the
  // exchange while the segment is still marked as in use, the response stored in the segment was
  // abandoned and it is safe to clear the flag, making the segment reusable. The same is not true
  // for requests received via TCP, since they could be issued while the exchange response is
  // delivered but not yet loaded.
  void ReleaseAbandonedBigSharedMemSegment() {
    {
      std::lock_guard lock(big_shared_mem_mutex_);
      if (!big_shared_mem_handle_ || !InUseAtomic(big_shared_mem_handle_).exchange(false)) {
        return;
      }
    }
    LOG_WITH_PREFIX(INFO) << "Big shared memory response was abandoned by postgres";
  }

  std::pair<uint64_t, std::byte*> ObtainBigSharedMemorySegment(size_t size) {
    std::pair<uint64_t, std::byte*> result;
    bool schedule_expiration_task = false;
    {
      std::lock_guard lock(big_shared_mem_mutex_);
      if (big_shared_mem_handle_ && big_shared_mem_handle_.size() >= size) {
        auto& in_use = InUseAtomic(big_shared_mem_handle_);
        LOG_IF_WITH_PREFIX(DFATAL, in_use.load()) << "Big shared mem segment still in use";
        in_use.store(true);
      } else {
        auto new_handle = shared_mem_pool().Obtain(size + sizeof(std::atomic<bool>));
        if (!new_handle) {
          return {0, nullptr};
        }
        new (new_handle.address()) std::atomic<bool>(true);
        new_handle.TruncateLeft(sizeof(std::atomic<bool>));
        big_shared_mem_handle_ = std::move(new_handle);
      }
      result = {big_shared_mem_handle_.id(), big_shared_mem_handle_.address()};
      last_big_shared_memory_access_ = CoarseMonoClock::now();
      if (!big_shared_mem_expiration_task_scheduled_) {
        big_shared_mem_expiration_task_scheduled_ = true;
        schedule_expiration_task = true;
      }
    }
    if (schedule_expiration_task) {
      ScheduleBigSharedMemExpirationCheck(
          FLAGS_big_shared_memory_segment_session_expiration_time_ms * 1ms);
    }
    return result;
  }

  Status AcquireAdvisoryLock(
      const PgAcquireAdvisoryLockRequestPB& req, PgAcquireAdvisoryLockResponsePB* resp,
      rpc::RpcContext* context) {
    VLOG(2) << "Servicing AcquireAdvisoryLock: " << req.ShortDebugString();
    SCHECK(FLAGS_ysql_yb_enable_advisory_locks, NotSupported, "advisory locks are disabled");
    const auto deadline = context->GetClientDeadline();
    auto* primary_session_data = &GetSessionData(GetSessionKindBasedOnDDLOptions(
        req.has_options() && req.options().ddl_mode(),
        req.has_options() && req.options().ddl_use_regular_transaction_block()));
    auto* background_session_data = &GetSessionData(PgClientSessionKind::kPgSession);
    if (req.session()) {
      SCHECK(
          !subtxn_with_session_object_locks_, IllegalState,
          "Unexpected session advisory lock call while session has active session object locks");
      // Update subtxn of host transaction as it is required for retries with statement rollbacks.
      if (const auto& txn = primary_session_data->transaction; txn) {
        txn->SetActiveSubTransaction(req.options().active_sub_transaction_id());
      }
      std::swap(primary_session_data, background_session_data);
      const auto& pg_session_data = VERIFY_RESULT_REF(BeginPgSessionLevelTxnIfNecessary(
          deadline, /* arena= */ nullptr));
      DCHECK(&pg_session_data == primary_session_data) << "Expected session of kind kPgSession.";
    } else {
      RETURN_NOT_OK(SetupSession(req.options(), deadline, /* arena= */ nullptr));
    }
    RSTATUS_DCHECK(
        primary_session_data->session && primary_session_data->transaction,
        IllegalState, "Transaction on primary session is required.");

    auto& session = *primary_session_data->session;
    // Set background transaction to achieve the following:
    // - When acquiring a session advisory lock, the session level txn should ignore conflicts with
    //   the current active regular/plain txn, if any.
    // - When acquiring a txn advisory lock, the regular/plain txn should ignore conflicts with the
    //   session level transaction, if exists.
    if (const auto& background_txn = background_session_data->transaction; background_txn) {
      auto background_txn_meta_res = background_txn->GetMetadata(deadline).get();
      RETURN_NOT_OK(background_txn_meta_res);
      session.SetBatcherBackgroundTransactionMeta(*background_txn_meta_res);
    }

    auto& txn = *primary_session_data->transaction;
    for (const auto& lock : req.locks()) {
      auto lock_op = VERIFY_RESULT(advisory_locks_table().MakeLockOp(
          MakeAdvisoryLockId(req.db_oid(), lock.lock_id()), lock.lock_mode(), req.wait()));
      VLOG(4) << "Applying lock op: " << lock_op;
      session.Apply(lock_op);
    }
    // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
    auto flush_status = session.FlushFuture().get();
    auto status = CombineErrorsToStatus(flush_status.errors, flush_status.status);
    VLOG_WITH_PREFIX_AND_FUNC(4)
        << "Acquired advisory locks with transaction " << txn.id() << " status: " << status;
    return status;
  }

  Status ReleaseAdvisoryLock(
      const PgReleaseAdvisoryLockRequestPB& req, PgReleaseAdvisoryLockResponsePB* resp,
      rpc::RpcContext* context) {
    VLOG(2) << "Servicing ReleaseAdvisoryLock: " << req.ShortDebugString();
    // Release Advisory lock api is only invoked for session advisory locks.
    const auto& session_data = VERIFY_RESULT_REF(BeginPgSessionLevelTxnIfNecessary(
        context->GetClientDeadline(), /* arena= */ nullptr));
    DCHECK(session_data.session && session_data.transaction)
        << "Expected non null session and transaction for PgClientSessionKind::kPgSession";
    auto& session = *session_data.session;
    auto& txn = *session_data.transaction;
    if (const auto& locks = req.locks(); !locks.empty()) {
      for (const auto& lock : locks) {
        session.Apply(VERIFY_RESULT(advisory_locks_table().MakeUnlockOp(
            MakeAdvisoryLockId(req.db_oid(), lock.lock_id()), lock.lock_mode())));
      }
    } else {
      session.Apply(VERIFY_RESULT(advisory_locks_table().MakeUnlockAllOps(req.db_oid())));
    }
    // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
    auto flush_status = session.FlushFuture().get();
    auto status = CombineErrorsToStatus(flush_status.errors, flush_status.status);
    VLOG_WITH_PREFIX_AND_FUNC(4)
        << "Releasing advisory locks with transaction " << txn.id() << " status: " << status;
    return status;
  }

  // The transaction that takes an object lock, and what is needed to wait for its metadata.
  struct ObjectLockTxn {
    PgClientSessionKind primary_session_kind;
    SessionData* primary_session_data;
    SessionData* background_session_data;
    SubTransactionId active_subtxn_id;
    TransactionFullLocality locality;
  };

  Status DoAcquireObjectLock(const ObjectLockQueryDataPtr& data, CoarseTimePoint deadline) {
    const auto txn = VERIFY_RESULT(SetupObjectLockTxn(data, deadline));

    std::optional<TransactionMetadata> opt_bg_txn_meta = std::nullopt;
    if (const auto& background_txn = txn.background_session_data->transaction; background_txn) {
      auto background_txn_meta_res = background_txn->GetMetadata(deadline).get();
      RETURN_NOT_OK(background_txn_meta_res);
      opt_bg_txn_meta = std::move(*background_txn_meta_res);
    }

    auto txn_meta_res = txn.primary_session_data->transaction
        ? txn.primary_session_data->transaction->GetMetadata(deadline).get()
        : NextObjectLockingTxnMeta(txn.locality, deadline);
    RETURN_NOT_OK(txn_meta_res);
    return SendObjectLock(data, deadline, txn, opt_bg_txn_meta, txn_meta_res);
  }

  TransactionFullLocality GetObjectLockLocality(const PgAcquireObjectLockRequestMsg& req) const {
    // Don't promote local txns when requesting local locks on catalog relations.
    const auto relation_oid = req.lock_oid().relation_oid();
    // Promote txns with global locks to detect potential deadlock. txns for DDLs should
    // probably be globally replicated anyways to avoid issues if one region goes down.
    if (IsTableLockTypeGlobal(static_cast<TableLockType>(req.lock_type())) ||
        req.options().force_global_transaction()) {
      return TransactionFullLocality::Global();
    }
    return relation_oid >= kPgFirstNormalObjectId
        ? GetTargetTransactionLocality(req) : TransactionFullLocality::RegionLocal();
  }

  Result<ObjectLockTxn> SetupObjectLockTxn(
      const ObjectLockQueryDataPtr& data, CoarseTimePoint deadline) {
    data->TEST_mock_service = context_.TEST_mock_service;
    const auto& options = data->req.options();
    const auto lock_type = static_cast<TableLockType>(data->req.lock_type());
    const auto locality = GetObjectLockLocality(data->req);
    VLOG_WITH_PREFIX(3)
        << "Object lock for relation " << AsString(data->req.lock_oid())
        << " with lock type " << AsString(lock_type);

    RSTATUS_DCHECK(
        options.using_table_locks_locally(), IllegalState,
        "Object lock request from a transaction that does not use object locks locally");
    RSTATUS_DCHECK(
        options.read_time_options().read_time_serial_no() == kInvalidReadTimeSerialNo,
        IllegalState, "Object lock RPCs must not carry a read time serial no");

    transaction_provider_.ResolveObjectLockRegistration();

    auto primary_session_kind = GetSessionKindBasedOnDDLOptions(
        options.ddl_mode(), options.ddl_use_regular_transaction_block());
    auto* primary_session_data = &GetSessionData(primary_session_kind);
    auto* background_session_data = &GetSessionData(PgClientSessionKind::kPgSession);
    SubTransactionId active_subtxn_id;
    if (data->req.is_session_lock()) {
      std::swap(primary_session_data, background_session_data);
      primary_session_kind = PgClientSessionKind::kPgSession;
      const auto& pg_session_data = VERIFY_RESULT_REF(BeginPgSessionLevelTxnIfNecessary(
          deadline, data->arena));
      DCHECK(&pg_session_data == primary_session_data) << "Expected session of kind kPgSession.";
      if (!subtxn_with_session_object_locks_) {
        // If there are no active session object locks, bump the active subtxn id and use it
        // for the new session object lock. This is necessary as releasing all session object
        // locks rollsback the subtxn, and we could have active session advisory locks tagged
        // to the previous subtxns which would still need to be honored.
        subtxn_with_session_object_locks_ =
            primary_session_data->transaction->IncrementAndGetSubTransactionId();
      }
      active_subtxn_id = *subtxn_with_session_object_locks_;
    } else {
      RETURN_NOT_OK(SetupSession(
          options, deadline, /* arena= */ nullptr, /* in_txn_limit */ {}, locality));
      active_subtxn_id = options.active_sub_transaction_id();
    }

    RSTATUS_DCHECK(
        primary_session_data->transaction || primary_session_kind == PgClientSessionKind::kPlain,
        IllegalState, Format("Expected valid transaction for $0", AsString(primary_session_kind)));

    return ObjectLockTxn{
        .primary_session_kind = primary_session_kind,
        .primary_session_data = primary_session_data,
        .background_session_data = background_session_data,
        .active_subtxn_id = active_subtxn_id,
        .locality = locality,
    };
  }

  Status SendObjectLock(
      const ObjectLockQueryDataPtr& data, CoarseTimePoint deadline, const ObjectLockTxn& lock_txn,
      const std::optional<TransactionMetadata>& opt_bg_txn_meta,
      Result<TransactionMetadata>& txn_meta_res) {
    const auto lock_type = static_cast<TableLockType>(data->req.lock_type());
    const auto& [primary_session_kind, primary_session_data, background_session_data,
                 active_subtxn_id, locality] = lock_txn;
    VLOG_WITH_PREFIX_AND_FUNC(4) << "txn_id " << txn_meta_res->transaction_id << " subtxn_id "
                                 << active_subtxn_id
                                 << " lock_type: " << AsString(lock_type)
                                 << " req: " << data->req.ShortDebugString()
                                 << " background txn meta: " << AsString(opt_bg_txn_meta);
    DEBUG_ONLY_TEST_SYNC_POINT_CALLBACK(
        "PgClientSession::Impl::DoAcquireObjectLock", &txn_meta_res->transaction_id);

    // It's possible that locking in shared memory is now possible (because transaction has now been
    // created, or because a conflicting exclusive lock was released, etc.). Prefer doing that over
    // locking with ObjectLockManager, since lock release fastpath depends on all lock acquires
    // being done via shared memory.
    if (TryAcquireObjectLockInSharedMemory(active_subtxn_id, data->req)) {
      client::FlushStatus flush_status;
      data->FlushDone(&flush_status);
      return Status::OK();
    }

    auto callback = [data](const Status& s) {
      client::FlushStatus flush_status;
      flush_status.status = s;
      data->FlushDone(&flush_status);
    };
    if (IsTableLockTypeGlobal(lock_type)) {
      if (primary_session_kind == PgClientSessionKind::kPlain) {
        plain_session_has_exclusive_object_locks_.store(true);
      }
      ts_lock_manager()->TrackDeadlineForGlobalAcquire(
          txn_meta_res->transaction_id, active_subtxn_id, deadline);
      auto lock_req = AcquireRequestFor<master::AcquireObjectLocksGlobalRequestPB>(
          instance_uuid(), txn_meta_res->transaction_id, active_subtxn_id,
          data->req.lock_oid().ToGoogleProtobuf(), lock_type, lease_epoch_, context_.clock.get(),
          deadline, txn_meta_res->status_tablet, opt_bg_txn_meta);
      client_.AcquireObjectLocksGlobalAsync(
          lock_req, std::move(callback), deadline,
          [txn = primary_session_data->transaction]() -> Status {
            RETURN_NOT_OK(txn->metadata());
            return Status::OK();
          });
      return Status::OK();
    }
    auto lock_req = AcquireRequestFor<tserver::AcquireObjectLockRequestPB>(
        instance_uuid(), txn_meta_res->transaction_id, active_subtxn_id,
        data->req.lock_oid().ToGoogleProtobuf(), lock_type, lease_epoch_, context_.clock.get(),
        deadline, txn_meta_res->status_tablet, opt_bg_txn_meta);
    AcquireObjectLockLocallyWithRetries(
        ts_lock_manager(), std::move(lock_req), deadline, std::move(callback),
        [session_impl = this, txn = primary_session_data->transaction, locality = locality,
         self = queue_ ? SharedSessionFromThis() : nullptr,
         request = queue_ ? queue_->TrackRequest() : nullptr]
            (CoarseTimePoint deadline) -> Status {
          if (txn) {
            RETURN_NOT_OK(txn->metadata());
          } else if (session_impl->queue_ && !PgSessionWorker::Current() &&
                     !PgSessionQueue::CurrentBlocking()) {
            // Only the worker may change the next transaction.
            return session_impl->PrepareNextPlainFromOtherThread(locality, deadline);
          } else {
            RETURN_NOT_OK(session_impl->NextObjectLockingTxnMeta(locality, deadline));
          }
          return Status::OK();
        });
    return Status::OK();
  }

  bool TryAcquireObjectLockInSharedMemory(
      SubTransactionId subtxn_id, const PgAcquireObjectLockRequestMsg& req) {
    if (FLAGS_enable_object_lock_fastpath && object_lock_shared_state_ && !req.is_session_lock()) {
      if (auto fastpath_lock_type =
          docdb::MakeObjectLockFastpathLockType(TableLockType(req.lock_type()))) {
        ParentProcessGuard g;
        return (*object_lock_shared_state_)->TServerLock({
            .subtxn_id = subtxn_id,
            .database_oid = req.lock_oid().database_oid(),
            .relation_oid = req.lock_oid().relation_oid(),
            .object_oid = req.lock_oid().object_oid(),
            .object_sub_oid = req.lock_oid().object_sub_oid(),
            .lock_type = *fastpath_lock_type});
      }
    }
    return false;
  }

  void AcquireObjectLock(
      const PgAcquireObjectLockRequestMsg& req, PgAcquireObjectLockResponseMsg* resp,
      yb::rpc::RpcContext&& context, PgSessionGuard&) {
    auto query =
        RpcQuery<ObjectLockQueryTraits>::MakeShared(id_, pid_, req, *resp, std::move(context));
    const auto s = DoAcquireObjectLock(
        query->SharedData(), query->context.GetClientDeadline());
    if (!s.ok()) {
      query->SendErrorResponse(s);
    }
  }

  Status ReleaseSessionObjectLock(
      const PgReleaseSessionObjectLockRequestPB& req, PgReleaseSessionObjectLockResponsePB* resp,
      rpc::RpcContext* context) {
    // If we fail to release the lock for any reason, return InvalidArgument as status so as to
    // force the backend to FATAL, thus freeing all object locks associated with it.
    TEST_PAUSE_IF_FLAG(TEST_pause_session_lock_before_release);
    VLOG_WITH_FUNC(1) << req.ShortDebugString();
    const auto kind = PgClientSessionKind::kPgSession;
    auto* session_data = &GetSessionData(kind);
    RSTATUS_DCHECK(
        session_data->transaction != nullptr, InvalidArgument, "Expected non-null kPgSession txn");
    auto txn_meta_res = session_data->transaction->GetMetadata(context->GetClientDeadline()).get();
    if (!txn_meta_res.ok()) {
      LOG_AND_RETURN(WARNING, STATUS(InvalidArgument, txn_meta_res.status().message()));
    }

    SCHECK(
        subtxn_with_session_object_locks_.has_value(), InvalidArgument,
        "Session object lock release without active session object locks");
    const SubTransactionId subtxn_id = *subtxn_with_session_object_locks_;
    RSTATUS_DCHECK_EQ(
        session_data->transaction->GetActiveSubTransactionId(), subtxn_id, IllegalState,
        "Expected the session txn's active subtxn to hold the session object locks");
    if (req.release_all()) {
      // All session object locks as part of a phased DDLs are tagged to the same subtxn id.
      // When releasing all of them, abort the subtxn and bump up the active subtxn id.
      subtxn_with_session_object_locks_.reset();
      RETURN_NOT_OK(session_data->transaction->RollbackToSubTransaction(
          subtxn_id, context->GetClientDeadline()));
      const auto new_subtxn_id = session_data->transaction->IncrementAndGetSubTransactionId();
      RSTATUS_DCHECK(
          subtxn_id == new_subtxn_id - 1, IllegalState,
          "Expected all session object locks to be associated with the same subtxn");
    }
    RSTATUS_DCHECK(
        req.release_all() || req.has_lock_oid(), InvalidArgument,
        "Expected to see valid lock id in session lock release request or release_all option set");
    auto release_req = std::make_shared<master::ReleaseObjectLocksGlobalRequestPB>(
        ReleaseRequestFor<master::ReleaseObjectLocksGlobalRequestPB>(
            instance_uuid(), txn_meta_res->transaction_id, subtxn_id, lease_epoch_,
            context_.clock.get()));
    if (!req.release_all()) {
      auto* lock = release_req->add_object_locks();
      lock->set_database_oid(req.lock_oid().database_oid());
      lock->set_relation_oid(req.lock_oid().relation_oid());
      lock->set_object_oid(req.lock_oid().object_oid());
      lock->set_object_sub_oid(req.lock_oid().object_sub_oid());
      lock->set_lock_type(TableLockType::NONE);
    }
    ReleaseWithRetriesGlobal(
        client_, ts_lock_manager(), txn_meta_res->transaction_id,
        subtxn_id, release_req);
    TEST_PAUSE_IF_FLAG(TEST_pause_session_lock_after_release);
    // Release control to the pg backend, and let the release continue in async mode.
    return Status::OK();
  }

  Status DoWaitForLockersMultiple(
      const LWPgWaitForLockersMultipleRequestPB& req,
      LWPgWaitForLockersMultipleResponsePB* resp,
      std::shared_ptr<rpc::RpcContext> context) {
    VLOG_WITH_FUNC(1) << req.ShortDebugString();

    master::WaitForLockersMultipleGlobalRequestPB master_req;
    master_req.set_session_host_uuid(instance_uuid());
    master_req.set_lease_epoch(lease_epoch_);
    auto now = clock().get()->Now();
    master_req.set_propagated_hybrid_time(now.ToUint64());
    for (const auto& entry : req.lock_entries()) {
      auto* lock = master_req.add_object_locks();
      lock->set_database_oid(entry.lock_oid().database_oid());
      lock->set_relation_oid(entry.lock_oid().relation_oid());
      lock->set_object_oid(entry.lock_oid().object_oid());
      lock->set_object_sub_oid(entry.lock_oid().object_sub_oid());
      lock->set_lock_type(static_cast<TableLockType>(entry.lock_mode()));
    }
    auto deadline = context->GetClientDeadline();
    auto& background_session_data = GetSessionData(PgClientSessionKind::kPgSession);
    if (background_session_data.transaction) {
      auto txn_meta_res = background_session_data.transaction->GetMetadata(deadline).get();
      RETURN_NOT_OK(txn_meta_res);
      const auto& txn_meta = *txn_meta_res;
      master_req.set_background_transaction_id(
          txn_meta.transaction_id.data(), txn_meta.transaction_id.size());
      master_req.set_background_transaction_status_tablet(txn_meta.status_tablet);
    }

    client_.WaitForLockersMultipleGlobalAsync(
        master_req,
        [resp, context](const Status& status) {
          if (!status.ok()) {
            StatusToPB(status, resp->mutable_status());
          }
          context->RespondSuccess();
        },
        deadline);
    return Status::OK();
  }

  void WaitForLockersMultiple(
      const LWPgWaitForLockersMultipleRequestPB& req, LWPgWaitForLockersMultipleResponsePB* resp,
      rpc::RpcContext&& context, PgSessionGuard&) {
    auto shared_ctx = std::make_shared<rpc::RpcContext>(std::move(context));
    auto s = DoWaitForLockersMultiple(req, resp, shared_ctx);
    if (!s.ok()) {
      StatusToPB(s, resp->mutable_status());
      shared_ctx->RespondSuccess();
      return;
    }
  }

  void StartShutdown(bool pg_service_shutting_down) {
    VLOG(2) << "StartShutdown for session id: " << id();
    ClearReadTimePin();
    if (!pg_service_shutting_down) {
      WARN_NOT_OK(CleanupObjectLocks(), "Error cleaning up object locks");

      // Abort txns attached to this session
      for (const auto kind :
           {PgClientSessionKind::kPlain, PgClientSessionKind::kAutonomousDdl,
            PgClientSessionKind::kPgSession}) {
        const auto& txn = Transaction(kind);
        if (!txn) {
          continue;
        }
        LOG(INFO) << "Aborting txn of kind " << yb::ToString(kind) << " with id " << txn->id()
                  << " belonging to expired PG session ID: " << id();
        txn->Abort();
      }
    }
    big_shared_mem_expiration_task_.StartShutdown();
  }

  bool ReadyToShutdown() {
    return big_shared_mem_expiration_task_.ReadyToShutdown() &&
           shared_exchange_queries_.ReadyToShutdown();
  }

  void CompleteShutdown() {
    big_shared_mem_expiration_task_.CompleteShutdown();
  }

  // Lock-free read of the last published pin HT. Call RefreshHistoryRetentionPinFromSharedMemory()
  // under the session lock first when a fresher SHMEM serial should be applied.
  PgClientSessionDbHistoryRetentionPin GetDbHistoryRetentionPin() const {
    const auto read_time = HybridTime::FromPB(
        history_retention_pin_read_time_.load(std::memory_order_acquire));
    return PgClientSessionDbHistoryRetentionPin{
        .db_oid = database_oid_.load(std::memory_order_acquire),
        .read_time = read_time,
        .pid = pid_};
  }

  bool ClearNonPublishedOldestReadPointSerial() {
    if (oldest_read_point_serial_no_ &&
        oldest_read_point_serial_no_->load(std::memory_order_acquire) != 0) {
      return false;
    }
    ClearReadTimePin();
    return true;
  }

  void ClearReadTimePin() {
    history_retention_pin_read_time_.store(0, std::memory_order_release);
  }

  // Map the PG-published oldest serial from session SHMEM into history_retention_pin_read_time_.
  //
  // snapmgr gates whether a pin is published (GUC + DDL mode) and writes the oldest live serial
  // (or 0 when pinning is off / no live snapshot). Resolution:
  //   - older serial: look up ReadPointHistory
  //   - current serial: use the plain/DDL session read point
  //   - serial 0: clear the pin
  void RefreshHistoryRetentionPinFromSharedMemory() {
    if (database_oid_.load(std::memory_order_relaxed) == kInvalidOid ||
        !oldest_read_point_serial_no_) {
      return;
    }
    const auto serial = oldest_read_point_serial_no_->load(std::memory_order_acquire);
    if (serial == applied_oldest_read_point_serial_no_.load(std::memory_order_acquire)) {
      return;
    }
    if (serial == 0) {
      ClearReadTimePin();
      return;
    }
    const auto read_time = ResolveReadTimeForPinSerial(serial);
    if (!read_time.is_valid()) {
      return;
    }
    history_retention_pin_read_time_.store(read_time.ToPB(), std::memory_order_release);
    applied_oldest_read_point_serial_no_.store(serial, std::memory_order_release);
  }

 private:
  // What the threads that run parts of a request should adopt. These are thread local, so they
  // are adopted for each part between two waits, not for the whole coroutine.
  struct RequestScope {
    ash::WaitStateInfoPtr wait_state;
    opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span;
    std::shared_ptr<ash::ScopedWaitStateTracking> tracking;
    TracePtr trace;
    std::optional<opentelemetry::trace::SpanContext> parent_span_context;

    template <class F>
    auto Run(const F& f) const {
      ADOPT_WAIT_STATE(wait_state);
      SCOPED_WAIT_STATUS(OnCpu_Active);
      ADOPT_TRACE(trace.get());
      dist_trace::ScopedAdoptSpan parent_scope(parent_span_context);
      dist_trace::ScopedAdoptSpan span_scope(span);
      return f();
    }
  };

  static RequestScope MakeScope(ash::WaitStateInfoPtr wait_state, TracePtr trace) {
    return RequestScope{
        .wait_state = std::move(wait_state),
        .span = {},
        .tracking = {},
        .trace = std::move(trace),
        .parent_span_context = {},
    };
  }

  static RequestScope MakeRpcScope(rpc::RpcContext* context) {
    // The worker can start the request before the thread of the RPC leaves its wait status.
    ASH_ENABLE_CONCURRENT_UPDATES();
    return RequestScope{
        .wait_state = ash::WaitStateInfo::CurrentWaitState(),
        .span = {},
        .tracking = {},
        .trace = TracePtr(context->trace()),
        .parent_span_context = dist_trace::TraceParent().context(),
    };
  }

  template <QueryTraitsType T, class... Args>
  void RunSharedQuery(SharedExchange& exchange, uint8_t* input, size_t size, Args&&... args) {
    auto query = SharedExchangeQuery<T>::MakeShared(
        SharedSessionFromThis(), exchange, stats_exchange_response_size(),
        shared_exchange_queries_);
    auto parsed = query->ParseRequest(input, size, id(), std::forward<Args>(args)...);
    if (!parsed.ok()) {
      query->SendErrorResponse(parsed.status());
      return;
    }
    auto& [data, deadline] = *parsed;
    RequestScope scope;
    scope.wait_state = ash::WaitStateInfo::CreateIfAshIsEnabled<ash::WaitStateInfo>();
    scope.span = query->trace_span();
    if (scope.wait_state) {
      InitSharedMemoryPgWaitState(*scope.wait_state, query->ash_metadata(), T::kMethodName);
      if constexpr (T::kTrackWaitStateUntilResponse) {
        query->TrackWaitStateUntilResponse(scope.wait_state);
      } else {
        scope.tracking = std::make_shared<ash::ScopedWaitStateTracking>(
            T::AshTracker(), scope.wait_state);
      }
    }
    if (PREDICT_FALSE(context_.TEST_mock_service != nullptr)) {
      auto handled = TEST_HandleSharedQueryMocks(context_.TEST_mock_service, *data, deadline);
      if (!handled.ok()) {
        query->SendErrorResponse(handled.status());
        return;
      }
      if (*handled) {
        return;
      }
    }
    if constexpr (std::is_same_v<T, PerformQueryTraits>) {
      PerformCoroutine(
          SharedSessionFromThis(), std::move(query), std::move(data), deadline,
          /* context= */ nullptr, std::move(scope));
    } else {
      AcquireObjectLockCoroutine(
          SharedSessionFromThis(), std::move(query), std::move(data), deadline, std::move(scope));
    }
  }

  // Runs one part of a request, in another thread when it could block.
  template <class F>
  PgSessionAwaitable<Status> RunPart(bool could_block, const RequestScope& scope, F f) {
    Status result;
    if (could_block) {
      auto status = co_await queue_->RunBlocking([&result, &scope, &f] { result = scope.Run(f); });
      co_return status.ok() ? result : status;
    }
    result = scope.Run(f);
    co_return result;
  }

  // Each converted request has two coroutines. The outer one responds. The inner one does the work,
  // holds the turn while it runs, and returns at the first failure.
  //
  // Parameters are destroyed in the reverse order, so self goes last. The response to a shared
  // memory request is written when the last reference to the query goes away.
  template <class QueryPtr>
  PgSessionCoroutine PerformCoroutine(
      std::shared_ptr<PgClientSession> self, QueryPtr query, PerformQueryDataPtr data,
      CoarseTimePoint deadline, rpc::RpcContext* context, RequestScope scope) {
    const auto request = queue_->TrackRequest();
    const auto status = co_await StartPerform(data, deadline, context, scope);
    if (!status.ok()) {
      query->SendErrorResponse(status);
    }
  }

  // Returns when the operations are sent. FlushDone responds when they are done.
  PgSessionAwaitable<Status> StartPerform(
      const PerformQueryDataPtr& data, CoarseTimePoint deadline, rpc::RpcContext* context,
      const RequestScope& scope) {
    const auto& options = data->req.options();
    const auto locality = GetTargetTransactionLocality(data->req);
    while (PREDICT_FALSE(ANNOTATE_UNPROTECTED_READ(FLAGS_TEST_hold_write_perform_before_turn)) &&
           HasWrites(data->req)) {
      co_await Sleep(10ms);
    }
    CO_ASSIGN_OR_RETURN(
        const auto turn,
        co_await StartRequest(options.session_step(), options, locality, deadline, scope));
    const auto kind = GetSessionKind(options);
    if (kind == PgClientSessionKind::kPlain && !options.session_step().read_point()) {
      co_await LoadReadPoint(kInvalidReadTimeSerialNo);
    }
    CO_ASSIGN_OR_RETURN(const auto tables, co_await GetTables(data->req, deadline));
    CO_ASSIGN_OR_RETURN(
        const auto proceed, scope.Run([&] { return BeginPerform(data, deadline, context); }));
    if (!proceed) {
      co_return Status::OK();
    }
    SetupSessionResult setup;
    CO_RETURN_NOT_OK(co_await RunSetup(kind, scope, [&]() -> Status {
      setup = VERIFY_RESULT(SetupSession(
          options, deadline, data->arena, data->used_in_txn_limit, locality));
      return Status::OK();
    }));
    std::optional<TransactionMetadata> object_lock_owner;
    if (WritesNeedObjectLockOwner(data->req, setup)) {
      CO_RETURN_NOT_OK(co_await PrepareNextPlain(locality, deadline));
      CO_ASSIGN_OR_RETURN(object_lock_owner, NextObjectLockingTxnMeta(locality, deadline));
    }
    co_return scope.Run([&] {
      return SendPerform(tables, data, setup, object_lock_owner, context);
    });
  }

  template <class QueryPtr>
  PgSessionCoroutine AcquireObjectLockCoroutine(
      std::shared_ptr<PgClientSession> self, QueryPtr query, ObjectLockQueryDataPtr data,
      CoarseTimePoint deadline, RequestScope scope) {
    const auto request = queue_->TrackRequest();
    const auto status = co_await StartAcquireObjectLock(data, deadline, scope);
    if (!status.ok()) {
      query->SendErrorResponse(status);
    }
  }

  // Returns when the lock is requested. The lock manager responds when it is granted.
  PgSessionAwaitable<Status> StartAcquireObjectLock(
      const ObjectLockQueryDataPtr& data, CoarseTimePoint deadline, const RequestScope& scope) {
    const auto& options = data->req.options();
    CO_ASSIGN_OR_RETURN(
        const auto turn,
        co_await StartRequest(
            options.session_step(), options, GetObjectLockLocality(data->req), deadline, scope));
    ObjectLockTxn lock_txn;
    CO_RETURN_NOT_OK(co_await RunSetup(GetSessionKind(options), scope, [&]() -> Status {
      lock_txn = VERIFY_RESULT(SetupObjectLockTxn(data, deadline));
      return Status::OK();
    }));

    std::optional<TransactionMetadata> background_metadata;
    if (const auto& txn = lock_txn.background_session_data->transaction; txn) {
      CO_ASSIGN_OR_RETURN(background_metadata, co_await GetTxnMetadata(txn, deadline));
    }
    const auto& txn = lock_txn.primary_session_data->transaction;
    if (!txn) {
      CO_RETURN_NOT_OK(co_await PrepareNextPlain(lock_txn.locality, deadline));
    }
    auto metadata = txn ? co_await GetTxnMetadata(txn, deadline)
                        : NextObjectLockingTxnMeta(lock_txn.locality, deadline);
    CO_RETURN_NOT_OK(ResultToStatus(metadata));
    co_return scope.Run([&] {
      return SendObjectLock(data, deadline, lock_txn, background_metadata, metadata);
    });
  }

  template <class HolderPtr>
  PgSessionCoroutine FinishTransactionCoroutine(
      std::shared_ptr<PgClientSession> self, HolderPtr holder, RequestScope scope) {
    const auto request = queue_->TrackRequest();
    const auto status = co_await FinishTransactionInTurn(
        holder->req(), holder->context().GetClientDeadline(), scope);
    if (!status.ok()) {
      StatusToPB(status, holder->resp().mutable_status());
    }
    holder->context().RespondSuccess();
  }

  PgSessionAwaitable<Status> FinishTransactionInTurn(
      const PgFinishTransactionRequestPB& req, CoarseTimePoint deadline,
      const RequestScope& scope) {
    const auto& step = req.session_step();
    CO_ASSIGN_OR_RETURN(const auto turn, co_await TakeTurn(
        step, PgPerformOptionsPB::default_instance(), TransactionFullLocality::RegionLocal(),
        deadline, scope));
    const auto kind = GetSessionKindBasedOnDDLOptions(req);
    Status can_commit;
    if (kind == PgClientSessionKind::kPlain) {
      auto open = CheckTransactionOpen(step.transaction());
      if (!open.ok()) {
        co_return req.commit() ? open : Status::OK();
      }
      transaction_open_ = false;
      can_commit = transaction_error_;
    }
    if (!req.commit()) {
      co_return co_await EndTransaction(req, kind, /* commit= */ false, deadline, scope);
    }
    if (can_commit.ok() && CoarseMonoClock::now() > deadline) {
      can_commit = RequestTimedOutStatus();
    }
    if (can_commit.ok()) {
      can_commit = CheckYsqlLease();
    }
    // When a commit is refused, this aborts the transaction, because Postgres does not end it
    // again.
    auto status = co_await EndTransaction(req, kind, can_commit.ok(), deadline, scope);
    co_return can_commit.ok() ? status : can_commit;
  }

  // The same steps as DoFinishTransaction, HandleCommit and the callback between them. The request
  // keeps the turn until it returns, so no state of the session changes at the waits below.
  PgSessionAwaitable<Status> EndTransaction(
      const PgFinishTransactionRequestPB& req, PgClientSessionKind kind, bool commit,
      CoarseTimePoint deadline, const RequestScope& scope) {
    const auto is_ddl = req.has_ddl_mode();
    auto& session_data = GetSessionData(kind);
    ClearReadTimePin();

    if (!session_data.transaction) {
      VLOG_WITH_PREFIX_AND_FUNC(2)
          << FinishTxnLogPrefix(req) << (commit ? "commit" : "abort");
      if (commit || is_ddl || !IsObjectLockingEnabled()) {
        const auto released = ReleaseLocksInSharedMemory(kind);
        co_return co_await RunPart(is_ddl || !released, scope, [&] {
          return ReleaseObjectLocksIfNecessary(
              session_data.transaction, kind, deadline, is_ddl,
              GlobalObjectLocksReleaseMode::kSync);
        });
      }
      // The transaction prepared for object locks is not used again after an abort.
      if (!transaction_provider_.HasNextTxnForPlain()) {
        co_return Status::OK();
      }
      session_data.transaction = transaction_provider_.Take<PgClientSessionKind::kPlain>(
          TransactionFullLocality::RegionLocal(), deadline);
      VLOG_WITH_PREFIX_AND_FUNC(1)
          << "Consuming re-usable kPlain txn " << session_data.transaction->id();
    }

    const auto txn = std::exchange(session_data.transaction, nullptr);
    ClearTransaction(*session_data.session);
    const auto ddl_metadata = is_ddl ? &ddl_txn_metadata_ : nullptr;
    const auto has_schema_changes = is_ddl && req.ddl_mode().has_docdb_schema_changes();
    const auto clear_ddl_metadata = ScopeExit(
        [this, owns_metadata = ddl_txn_metadata_.transaction_id == txn->id()] {
          if (owns_metadata) {
            ddl_txn_metadata_ = {};
          }
        });
    if (has_schema_changes && commit && ddl_metadata->transaction_id.IsNil()) {
      LOG_WITH_PREFIX(DFATAL) << "Valid ddl metadata is required for ddl commit";
      co_return STATUS(IllegalState, "Valid ddl metadata is required for ddl commit");
    }

    Status commit_status;
    PgResponseCache::Disabler disabler;
    if (commit) {
      if (is_ddl && req.ddl_mode().has_silently_altered_db()) {
        disabler = response_cache().Disable(req.ddl_mode().silently_altered_db().value());
      }
      // A commit covers all writes sent before it.
      co_await queue_->WritesFinished();
      VLOG_WITH_PREFIX_AND_FUNC(2) << FinishTxnLogPrefix(req, &*txn) << "committing";
      // Only template1 and initdb backends, whose database is never recorded, commit unstamped.
      LOG_IF_WITH_PREFIX(
          DFATAL, database_oid_.load(std::memory_order_relaxed) != kInvalidOid &&
                  !txn->GetOriginationInfo().IsSet())
          << "Committing transaction " << txn->id() << " without origination stamp";
      const PgSessionEvent<Status> committed(queue_->worker());
      scope.Run([&txn, &committed] {
        txn->Commit([committed](const Status& status) { committed.Set(status); });
        return Status::OK();
      });
      commit_status = co_await committed;
      VLOG_WITH_PREFIX_AND_FUNC(2)
          << FinishTxnLogPrefix(req, &*txn) << "commit status: " << commit_status;
      if (commit_status.ok() && pg_node_level_mutation_counter()) {
        pg_node_level_mutation_counter()->IncreaseBatch(txn->GetTableMutationCounts());
      }
    } else {
      VLOG_WITH_PREFIX_AND_FUNC(2) << FinishTxnLogPrefix(req, &*txn) << "abort";
      txn->Abort();
    }

    // Unknown when the commit failed: the coordinator could have committed the transaction before
    // the failure. The master finds out itself then.
    const auto committed = commit_status.ok() ? std::optional(commit) : std::nullopt;
    // Releases the locks that are left. For a DDL also waits for the master.
    const auto released = ReleaseLocksInSharedMemory(kind);
    auto status = co_await RunPart(is_ddl || !released, scope, [&] {
      return DdlAtomicityFinishTransaction(
          txn, kind, is_ddl, has_schema_changes, ddl_metadata, committed, deadline);
    });
    LOG_IF_WITH_PREFIX(DFATAL, !commit_status.ok() && !status.ok())
        << "DdlAtomicityFinishTransaction failed: " << status;
    co_return commit_status.ok()
        ? status : MergeStatus(std::move(commit_status), std::move(status));
  }

  // Releases the object locks of a finished transaction when all of them are in shared memory, or
  // when there are none. Otherwise returns false, and ReleaseObjectLocksIfNecessary has to wait for
  // the lock manager or the master.
  bool ReleaseLocksInSharedMemory(PgClientSessionKind kind) {
    if (!IsObjectLockingEnabled() || kind == PgClientSessionKind::kAutonomousDdl) {
      return true;
    }
    if (plain_session_has_exclusive_object_locks_.load() || !FLAGS_enable_object_lock_fastpath ||
        !object_lock_shared_state_) {
      return false;
    }
    ParentProcessGuard g;
    return (*object_lock_shared_state_)->TServerUnlockAll();
  }

  // Gives a request its turn. After this the session has done what happened in Postgres before the
  // request, and holds the transaction and the read point that the request names.
  template <class StepPB, class OptionsPB>
  PgSessionAwaitable<Result<PgSessionTurn>> StartRequest(
      const StepPB& step, const OptionsPB& options, TransactionFullLocality locality,
      CoarseTimePoint deadline, const RequestScope& scope) {
    CO_ASSIGN_OR_RETURN(auto turn, co_await TakeTurn(step, options, locality, deadline, scope));
    if (step.transaction()) {
      CO_RETURN_NOT_OK(CheckTransactionOpen(step.transaction()));
      if (!transaction_error_.ok()) {
        co_return transaction_error_;
      }
      if (step.read_point()) {
        CO_RETURN_NOT_OK(co_await UseReadPoint(step, options, deadline));
      }
    }
    if (CoarseMonoClock::now() > deadline) {
      co_return RequestTimedOutStatus();
    }
    co_return std::move(turn);
  }

  static Status RequestTimedOutStatus() {
    return STATUS(TimedOut, "The request timed out before its turn");
  }

  // Waits for the turn and runs the commands. When one of them fails, or was lost with an earlier
  // request, the transaction has failed, as in Postgres after an error: its requests get the same
  // error until Postgres ends it.
  template <class StepPB, class OptionsPB>
  PgSessionAwaitable<Result<PgSessionTurn>> TakeTurn(
      const StepPB& step, const OptionsPB& options, TransactionFullLocality locality,
      CoarseTimePoint deadline, const RequestScope& scope) {
    const auto& sequence_num = step.sequence_num();
    CO_ASSIGN_OR_RETURN(auto ordered, co_await queue_->TurnAfter(
        sequence_num.serial_no(),
        sequence_num.has_predecessor_serial_no()
            ? std::optional(sequence_num.predecessor_serial_no().value()) : std::nullopt));
    if (ordered.predecessor_lost) {
      transaction_error_ = STATUS(
          IllegalState, "An earlier request of the session was lost, with what it said about the "
                        "transaction");
      LOG_WITH_PREFIX(WARNING) << transaction_error_;
    }
    EnsureSessionDatabase(options);
    EnsureSession(PgClientSessionKind::kPlain, deadline, /* arena= */ nullptr);
    for (const auto& command : step.commands()) {
      auto status = co_await RunCommand(command, options, locality, deadline, scope);
      if (!status.ok() && transaction_error_.ok()) {
        transaction_error_ = std::move(status);
      }
    }
    co_return std::move(ordered.turn);
  }

  template <class CommandPB, class OptionsPB>
  PgSessionAwaitable<Status> RunCommand(
      const CommandPB& command, const OptionsPB& options, TransactionFullLocality locality,
      CoarseTimePoint deadline, const RequestScope& scope) {
    VLOG_WITH_PREFIX_AND_FUNC(2) << command.ShortDebugString();
    if (command.has_begin_transaction()) {
      co_return co_await BeginTransaction(command.begin_transaction(), deadline, scope);
    }
    if (command.has_start_distributed_transaction()) {
      co_return co_await StartDistributedTransaction(
          command.start_distributed_transaction(), options, locality, deadline, scope);
    }
    if (command.has_create_read_point()) {
      co_return co_await CreateReadPoint(command.create_read_point());
    }
    if (command.has_pick_read_time()) {
      co_return co_await PickReadTime(command.pick_read_time().read_point());
    }
    co_return STATUS(NotSupported, "Unknown session command");
  }

  template <class BeginPB>
  PgSessionAwaitable<Status> BeginTransaction(
      const BeginPB& begin, CoarseTimePoint deadline, const RequestScope& scope) {
    constexpr auto kKind = PgClientSessionKind::kPlain;
    auto& data = GetSessionData(kKind);
    const auto not_ended = std::exchange(data.transaction, nullptr);
    if (not_ended) {
      ClearTransaction(*data.session);
    }
    txn_serial_no_ = begin.transaction();
    transaction_open_ = true;
    transaction_error_ = Status::OK();
    pending_read_time_.reset();
    SwitchReadPoint(kInvalidReadTimeSerialNo);
    read_point_history_.Cleanup(begin.oldest_read_point());
    std::erase_if(read_points_, [&begin](auto number) {
      return number < begin.oldest_read_point();
    });
    if (!not_ended) {
      co_return Status::OK();
    }
    LOG_WITH_PREFIX(INFO) << "Abort transaction that was not ended: " << not_ended->id();
    const auto released = ReleaseLocksInSharedMemory(kKind);
    auto status = co_await RunPart(!released, scope, [&] {
      return ReleaseObjectLocksIfNecessary(not_ended, kKind, deadline);
    });
    not_ended->Abort();
    co_return status;
  }

  template <class StartPB, class OptionsPB>
  PgSessionAwaitable<Status> StartDistributedTransaction(
      const StartPB& start, const OptionsPB& options, TransactionFullLocality locality,
      CoarseTimePoint deadline, const RequestScope& scope) {
    if (!transaction_error_.ok()) {
      co_return transaction_error_;
    }
    const auto& txn = GetSessionData(PgClientSessionKind::kPlain).transaction;
    if (txn) {
      co_return STATUS_FORMAT(IllegalState, "Transaction $0 has started already", txn->id());
    }
    // The transaction continues with the read point of the session, except for SERIALIZABLE.
    const auto isolation = static_cast<IsolationLevel>(start.isolation());
    co_await LoadReadPoint(
        isolation == IsolationLevel::SERIALIZABLE_ISOLATION
            ? kInvalidReadTimeSerialNo : read_time_serial_no_);
    co_return scope.Run([&]() -> Status {
      RETURN_NOT_OK(CreatePlainTransaction(
          isolation, /* keep_read_time= */ true, options, deadline, locality));
      AttachPlainTransaction(start.priority());
      return Status::OK();
    });
  }

  template <class CreatePB>
  PgSessionAwaitable<Status> CreateReadPoint(const CreatePB& create) {
    if (!read_points_.insert(create.read_point()).second) {
      co_return STATUS_FORMAT(IllegalState, "Read point $0 exists already", create.read_point());
    }
    co_await LoadReadPoint(create.read_point());
    auto& read_point = *Session(PgClientSessionKind::kPlain)->read_point();
    switch (create.read_time_source()) {
      case ReadTimeSource::PICKED_BY_TABLET:
        break;
      case ReadTimeSource::PICKED_NOW:
        read_point.SetCurrentReadTime();
        break;
      case ReadTimeSource::PICKED_NOW_EXACT:
        read_point.SetCurrentReadTime(ClampUncertaintyWindow::kTrue);
        break;
      case ReadTimeSource::PICKED_NOW_DEFERRED:
        CO_RETURN_NOT_OK(read_point.TrySetDeferredCurrentReadTime());
        break;
      case ReadTimeSource::PICKED_FOR_FOLLOWERS:
        SetFollowerReadTime(read_point, create.follower_staleness_ms());
        break;
      default:
        co_return STATUS_FORMAT(
            NotSupported, "Unknown read time source: $0",
            std::to_underlying(create.read_time_source()));
    }
    CapReadLimits(create, read_point);
    co_return Status::OK();
  }

  PgSessionAwaitable<Status> PickReadTime(uint64_t number) {
    CO_RETURN_NOT_OK(CheckReadPointExists(number));
    co_await LoadReadPoint(number);
    auto& read_point = *Session(PgClientSessionKind::kPlain)->read_point();
    if (!read_point.GetReadTime()) {
      read_point.SetCurrentReadTime();
    }
    co_return Status::OK();
  }

  Status CheckTransactionOpen(uint64_t number) const {
    SCHECK_FORMAT(
        transaction_open_ && number == txn_serial_no_, IllegalState,
        "Transaction $0 is not open", number);
    return Status::OK();
  }

  Status CheckReadPointExists(uint64_t number) const {
    SCHECK_FORMAT(read_points_.contains(number), IllegalState, "Unknown read point $0", number);
    return Status::OK();
  }

  template <class StepPB, class OptionsPB>
  PgSessionAwaitable<Status> UseReadPoint(
      const StepPB& step, const OptionsPB& options, CoarseTimePoint deadline) {
    CO_RETURN_NOT_OK(CheckReadPointExists(step.read_point()));
    co_await LoadReadPoint(step.read_point());
    auto& session = *Session(PgClientSessionKind::kPlain);
    if (step.has_read_time()) {
      session.SetReadPoint(ReadHybridTime::FromPB(step.read_time()));
    }
    auto& read_point = *session.read_point();
    CO_ASSIGN_OR_RETURN(auto ready, SetXClusterReadTime(options, read_point));
    while (!ready) {
      if (CoarseMonoClock::now() > deadline) {
        co_return STATUS(TimedOut, "Timed out waiting for xCluster safe time");
      }
      co_await Sleep(100ms);
      CO_ASSIGN_OR_RETURN(
          ready, XClusterSafeTimeReached(options.namespace_id(), read_point.GetReadTime().read));
    }
    co_return Status::OK();
  }

  PgSessionAwaitable<bool> Sleep(CoarseDuration duration) {
    const PgSessionEvent<bool> timer(queue_->worker());
    co_return co_await timer.WaitUntil(CoarseMonoClock::now() + duration, [] { return true; });
  }

  // Makes this the read point of the session. The one before it has to keep its read time, so when
  // the response with it did not arrive yet, waits for it.
  PgSessionAwaitable<bool> LoadReadPoint(uint64_t number) {
    if (pending_read_time_) {
      const auto pending = *pending_read_time_;
      const auto picked = co_await pending;
      pending_read_time_.reset();
      // It is empty when the request failed, and when a transaction has the read time.
      if (picked.value) {
        Session(PgClientSessionKind::kPlain)->SetReadPoint(picked.value, picked.tablet_id);
      }
    }
    if (number != read_time_serial_no_ || number == kInvalidReadTimeSerialNo) {
      SwitchReadPoint(number);
    }
    co_return true;
  }

  // Keeps the read time of the current read point under its number, and continues with that of the
  // given one, if it has one.
  void SwitchReadPoint(uint64_t number) {
    auto& session = *Session(PgClientSessionKind::kPlain);
    auto& read_point = *session.read_point();
    if (read_point.GetReadTime()) {
      read_point_history_.Save(read_point, read_time_serial_no_);
    }
    if (!read_point_history_.Restore(&read_point, number)) {
      session.ResetReadPoint();
    }
    read_time_serial_no_ = number;
  }

  template <class LimitCapsPB>
  static void CapReadLimits(const LimitCapsPB& caps, ConsistentReadPoint& read_point) {
    const auto global_cap = HybridTime::FromPB(caps.global_limit_cap_ht());
    if (!global_cap) {
      return;
    }
    // A read time picked by DocDB would get an uncapped global limit.
    if (!read_point.GetReadTime()) {
      read_point.SetCurrentReadTime();
    }
    read_point.CapGlobalLimit(global_cap);
    for (const auto& entry : caps.local_limit_caps()) {
      using rpc::map_util::ExtractKey;
      using rpc::map_util::ExtractValue;
      read_point.CapLocalLimit(ExtractKey(entry), HybridTime(ExtractValue(entry)));
    }
  }

  // The setup of a separate DDL transaction waits for the metadata of a new transaction.
  template <class F>
  PgSessionAwaitable<Status> RunSetup(PgClientSessionKind kind, const RequestScope& scope, F f) {
    co_return co_await RunPart(kind == PgClientSessionKind::kAutonomousDdl, scope, std::move(f));
  }

  PgSessionAwaitable<Result<PgTablesQueryResult>> GetTables(
      const PgPerformRequestMsg& req, CoarseTimePoint deadline) {
    using Event = PgSessionEvent<Result<PgTablesQueryResult>>;
    class Listener : public PgTablesQueryListenerNonBlocking {
     public:
      explicit Listener(const Event& event) : event_(event) {}

      void ReadyNonBlocking(PgTablesQueryResult&& result) override {
        event_.Set(std::move(result));
      }

     private:
      const Event event_;
    };

    const Event event(queue_->worker());
    boost::container::small_vector<TableId, 4> table_ids;
    PreparePgTablesQuery(req, table_ids);
    table_cache().GetTables(table_ids, std::make_shared<Listener>(event));
    co_return co_await event.WaitUntil(deadline, []() -> Result<PgTablesQueryResult> {
      return STATUS(TimedOut, "Timed out waiting for table information");
    });
  }

  PgSessionAwaitable<Status> WaitTxnReady(
      const client::YBTransactionPtr& txn, CoarseTimePoint deadline) {
    client::internal::InFlightOpsGroupsWithMetadata ops_info;
    const PgSessionEvent<Status> event(queue_->worker());
    if (txn->batcher_if().Prepare(
            &ops_info, client::ForceConsistentRead::kFalse, deadline, client::Initial::kFalse,
            [event](const Status& status) { event.Set(status); })) {
      event.Set(Status::OK());
    }
    co_return co_await event.WaitUntil(deadline, [] {
      return STATUS(TimedOut, "Timed out waiting for transaction status tablet");
    });
  }

  PgSessionAwaitable<Result<TransactionMetadata>> GetTxnMetadata(
      const client::YBTransactionPtr& txn, CoarseTimePoint deadline) {
    auto future = txn->GetMetadata(deadline);
    if (future.wait_for(0s) == std::future_status::ready) {
      co_return future.get();
    }
    const auto status = co_await WaitTxnReady(txn, deadline);
    if (!status.ok()) {
      co_return status;
    }
    co_return txn->metadata();
  }

  // The caller should hold the turn.
  PgSessionAwaitable<Status> PrepareNextPlain(
      TransactionFullLocality locality, CoarseTimePoint deadline) {
    if (transaction_provider_.HasNextTxnForPlain()) {
      co_return Status::OK();
    }
    auto txn = transaction_provider_.BuildNextPlain(locality, deadline);
    auto status = co_await WaitTxnReady(txn, deadline);
    if (status.ok()) {
      transaction_provider_.SetPreparedNextPlain(std::move(txn));
    }
    co_return status;
  }

  // Blocks the calling thread, which should not be the worker.
  Status PrepareNextPlainFromOtherThread(
      TransactionFullLocality locality, CoarseTimePoint deadline) {
    auto promise = std::make_shared<std::promise<Status>>();
    auto future = promise->get_future();
    queue_->worker().Post([this, self = SharedSessionFromThis(), locality, deadline, promise] {
      PrepareNextPlainCoroutine(self, locality, deadline, promise);
    });
    return future.wait_until(deadline) == std::future_status::ready
        ? future.get() : STATUS(TimedOut, "Timed out waiting for object lock transaction");
  }

  PgSessionCoroutine PrepareNextPlainCoroutine(
      std::shared_ptr<PgClientSession> self, TransactionFullLocality locality,
      CoarseTimePoint deadline, std::shared_ptr<std::promise<Status>> promise) {
    const auto request = queue_->TrackRequest();
    auto turn = co_await queue_->Turn();
    auto status = ResultToStatus(turn);
    if (status.ok()) {
      status = co_await PrepareNextPlain(locality, deadline);
    }
    if (status.ok()) {
      status = ResultToStatus(NextObjectLockingTxnMeta(locality, deadline));
    }
    promise->set_value(status);
  }

  const TserverXClusterContextIf* xcluster_context() const {
    return context_.xcluster_context;
  }

  YsqlAdvisoryLocksTable& advisory_locks_table() const {
    return context_.advisory_locks_table;
  }

  PgMutationCounter* pg_node_level_mutation_counter() const {
    return context_.pg_node_level_mutation_counter;
  }

  HybridTime ResolveReadTimeForPinSerial(uint64_t pin_read_time_serial_no) {
    if (pin_read_time_serial_no == 0) {
      return HybridTime::kInvalid;
    }
    // History may already hold the HT saved after FlushAsync (including for the current serial).
    ConsistentReadPoint from_history(clock());
    if (read_point_history_.Restore(&from_history, pin_read_time_serial_no)) {
      return from_history.GetReadTime().read;
    }
    for (const auto kind :
         {PgClientSessionKind::kPlain, PgClientSessionKind::kAutonomousDdl}) {
      const auto& session = GetSessionData(kind).session;
      if (!session) {
        continue;
      }
      const auto read_time = session->read_point()->GetReadTime().read;
      if (read_time.is_valid() &&
          (kind == PgClientSessionKind::kAutonomousDdl ||
           pin_read_time_serial_no == read_time_serial_no_)) {
        return read_time;
      }
    }
    if (pin_read_time_serial_no == read_time_serial_no_ && pending_read_time_) {
      if (const auto picked = pending_read_time_->Peek(); picked && picked->value) {
        return picked->value.read;
      }
    }
    // Non-txn path: used read time may be pending until the next Perform applies it,
    // directly read from read_time.pending_update.
    if (pin_read_time_serial_no == read_time_serial_no_ &&
        plain_session_used_read_time_.pending_update) {
      std::lock_guard guard(plain_session_used_read_time_.value.lock);
      if (plain_session_used_read_time_.value.data) {
        const auto& read_time = plain_session_used_read_time_.value.data->value.read;
        if (read_time.is_valid()) {
          return read_time;
        }
      }
    }
    return HybridTime::kInvalid;
  }

  const scoped_refptr<ClockBase>& clock() const {
    return context_.clock;
  }

  PgTableCache& table_cache() const {
    return context_.table_cache;
  }

  PgResponseCache& response_cache() const {
    return context_.response_cache;
  }

  PgSequenceCache& sequence_cache() const {
    return context_.sequence_cache;
  }

  PgSharedMemoryPool& shared_mem_pool() const {
    return context_.shared_mem_pool;
  }

  const EventStatsPtr& stats_exchange_response_size() const {
    return context_.metrics.exchange_response_size;
  }

  const tserver::TSLocalLockManagerPtr& ts_lock_manager() const {
    return ts_lock_manager_;
  }

  const std::string instance_uuid() const {
    return context_.instance_uuid;
  }

  PrefixLogger LogPrefix() const { return PrefixLogger{id_, pid_}; }

  Status DdlAtomicityFinishTransaction(
      const client::YBTransactionPtr& txn, PgClientSessionKind used_session_kind, bool is_ddl,
      bool has_docdb_schema_changes, const TransactionMetadata* metadata,
      std::optional<bool> commit, CoarseTimePoint deadline) {
    // If this transaction was DDL that had DocDB syscatalog changes, then the YB-Master may have
    // any operations postponed to the end of transaction. If the status is known
    // (commit.has_value() is true), then report the status of the transaction and wait for the
    // post-processing by YB-Master to end.
    if (YsqlDdlRollbackEnabled() && metadata && !metadata->transaction_id.IsNil()) {
      if (has_docdb_schema_changes ) {
        if (commit.has_value() && FLAGS_report_ysql_ddl_txn_status_to_master) {
          TEST_SYNC_POINT(
              "PgClientSession::DdlAtomicityFinishTransaction:BeforeReportYsqlDdlTxnStatus");

          // If we failed to report the status of this DDL transaction, we can just log and ignore
          // it, as the poller in the YB-Master will figure out the status of this transaction using
          // the transaction status tablet and PG catalog.
          // This tserver's clock was updated from the commit response, so it is past the commit
          // time; propagate it to the master.
          WARN_NOT_OK(client_.ReportYsqlDdlTxnStatus(*metadata, *commit, clock()->Now()),
                      Format("Sending ReportYsqlDdlTxnStatus call of $0 failed", *commit));
        }

        if (FLAGS_ysql_ddl_transaction_wait_for_ddl_verification) {
          // Wait for DDL verification to end. This may include actions such as a) removing an added
          // column in case of ADD COLUMN abort b) dropping a column marked for deletion in case of
          // DROP COLUMN commit. c) removing DELETE marker on a column if DROP COLUMN aborted d)
          // rollback changes to table/column names in case of txn abort. d) dropping a table in
          // case of DROP TABLE commit. All the above actions take place only after the transaction
          // is completed.
          // Note that this is called even when the DDL transaction status is not known
          // (commit.has_value() is false), the purpose is to use the side effect of
          // WaitForDdlVerificationToFinish to trigger the start of a background task to
          // complete the DDL transaction at the DocDB side.
          WARN_NOT_OK(client_.WaitForDdlVerificationToFinish(*metadata),
                      "WaitForDdlVerificationToFinish call failed");
        }
      }
    }
    // Notify master/local tserver's lock manager of the release. We expect 3 types of transactions
    // here.
    // 1. transactions with docdb schema changes tracked by master's ddl verifier.
    // 2. transactions without docdb schema changes (hence not tracked by master's ddl verification
    //    task) but with exclusive object locks. For instance, as part of CREATE INDEX, we launch
    //    a DDL that changes the permissions of the index and increments the catalog version.
    // 3. DDLs without any exclusive locks - GRANT/REVOKE without concurrent DDL enabled
    // 4. DMLs without any exclusive locks
    return ReleaseObjectLocksIfNecessary(
        txn, used_session_kind, deadline, is_ddl, GlobalObjectLocksReleaseMode::kSync);
  }

  static bool MayBeAutomaticTarget(XClusterNamespaceInfoPB::XClusterRole role) {
    // The role is UNAVAILABLE when this TServer does not hold a current xCluster-guarded
    // information lease, so it cannot tell whether the database is an automatic-mode target; fail
    // closed by treating it as if it could be an automatic target.
    return role == XClusterNamespaceInfoPB::AUTOMATIC_TARGET ||
           role == XClusterNamespaceInfoPB::UNAVAILABLE;
  }

  // Precondition: MayBeAutomaticTarget(role).
  static Status MakeForbiddenOnAutomaticTargetStatus(
      XClusterNamespaceInfoPB::XClusterRole role, const char* operations) {
    CHECK(MayBeAutomaticTarget(role));
    if (role == XClusterNamespaceInfoPB::UNAVAILABLE) {
      return STATUS_FORMAT(
          IllegalState,
          "$0 are forbidden because the xCluster role of the database is currently unavailable; "
          "retry later",
          operations);
    }
    return STATUS_FORMAT(
        IllegalState,
        "$0 are forbidden on a database that is the target of automatic mode xCluster replication",
        operations);
  }

  template <class DataPtr, class Options>
  Status ValidateRequestForXCluster(const Options& options, const DataPtr& data) {
    if (options.yb_non_ddl_txn_for_sys_tables_allowed() || !xcluster_context()) {
      return Status::OK();
    }
    const auto role = xcluster_context()->GetXClusterRole(options.namespace_id());
    const bool may_be_automatic_target = MayBeAutomaticTarget(role);
    if (may_be_automatic_target && FLAGS_xcluster_target_manual_override) {
      return Status::OK();
    }

    if (options.ddl_mode()) {
      // In xCluster Automatic mode, DDLs are not allowed on the target database unless it is run
      // via the target poller or in forced manual mode.
      if (may_be_automatic_target && !options.xcluster_target_ddl_bypass()) {
        // Force catalog modifications is set for temp table, and in-place materialized view
        // refresh. These DDLs are safe to perform on xCluster target in automatic mode.
        for (const auto& op : data->req.ops()) {
          if (op.has_write()) {
            return MakeForbiddenOnAutomaticTargetStatus(role, "DDL operations");
          }
        }
      }

      return Status::OK();
    }

    // DMLs.
    // Without enforce_xcluster_guarded_lease, the role is UNAVAILABLE only before this TServer's
    // first heartbeat.  Do not refuse DMLs to every database then: nothing guarantees writes are
    // refused to targets in that window anyway, since IsReadOnlyMode is also false until then.
    const bool refuse_dmls_because_role =
        role == XClusterNamespaceInfoPB::AUTOMATIC_TARGET ||
        (role == XClusterNamespaceInfoPB::UNAVAILABLE && FLAGS_enforce_xcluster_guarded_lease);
    if (xcluster_context()->IsReadOnlyMode(options.namespace_id()) || refuse_dmls_because_role) {
      for (const auto& op : data->req.ops()) {
        if (op.has_write() && !op.write().is_backfill()) {
          TEST_SYNC_POINT_CALLBACK("WriteDetectedOnXClusterReadOnlyModeTarget", nullptr);
          if (role == XClusterNamespaceInfoPB::UNAVAILABLE) {
            return MakeForbiddenOnAutomaticTargetStatus(role, "DML operations");
          }
          // Only DDLs and index backfill is allowed in xCluster read-only mode.
          return STATUS(
              IllegalState,
              "Data modification is forbidden on database that is the target of a transactional "
              "xCluster replication");
        }
      }
    }

    return Status::OK();
  }

  Status ValidateSequenceModificationFunctionForXCluster(int64_t db_oid) {
    if (!xcluster_context() || FLAGS_xcluster_target_manual_override) {
      return Status::OK();
    }
    const auto role =
        xcluster_context()->GetXClusterRole(GetPgsqlNamespaceId(narrow_cast<uint32_t>(db_oid)));
    if (MayBeAutomaticTarget(role)) {
      return MakeForbiddenOnAutomaticTargetStatus(role, "Sequence manipulation functions");
    }
    return Status::OK();
  }

  Status DoPerform(
      const PgTablesQueryResult& tables, const PerformQueryDataPtr& data, CoarseTimePoint deadline,
      rpc::RpcContext* context = nullptr) {
    if (!VERIFY_RESULT(BeginPerform(data, deadline, context))) {
      return Status::OK();
    }
    const auto locality = GetTargetTransactionLocality(data->req);
    auto setup = VERIFY_RESULT(SetupSession(
        data->req.options(), deadline, DCHECK_NOTNULL(data->arena), data->used_in_txn_limit,
        locality));
    std::optional<TransactionMetadata> object_lock_owner;
    if (WritesNeedObjectLockOwner(data->req, setup)) {
      object_lock_owner = VERIFY_RESULT(NextObjectLockingTxnMeta(locality, deadline));
    }
    return SendPerform(tables, data, setup, object_lock_owner, context);
  }

  // Writes outside of a distributed transaction take local locks for the transaction that is
  // prepared for the session.
  static bool WritesNeedObjectLockOwner(
      const PgPerformRequestMsg& req, const SetupSessionResult& setup) {
    return !setup.session_data.transaction && req.options().using_table_locks_locally() &&
           HasWrites(req);
  }

  static bool HasWrites(const PgPerformRequestMsg& req) {
    return std::ranges::any_of(req.ops(), [](const auto& op) { return op.has_write(); });
  }

  // Returns false when the response came from the cache.
  Result<bool> BeginPerform(
      const PerformQueryDataPtr& data, CoarseTimePoint deadline, rpc::RpcContext* context) {
    data->TEST_mock_service = context_.TEST_mock_service;
    auto& options = *data->req.mutable_options();
    if (VLOG_IS_ON(3)) {
      std::stringstream ss;
      bool is_ddl = options.ddl_mode();
      bool is_regular_transaction_block = options.ddl_use_regular_transaction_block();
      bool is_legacy_catalog = options.use_legacy_catalog_session();
      bool is_historical_read = options.use_historical_read_session();
      ss << LogPrefix() << " ";
      if (is_ddl && !is_regular_transaction_block) {
        ss << "Autonomous DDL op: ";
      } else if (is_historical_read) {
        ss << "Historical read op: ";
      } else if (is_legacy_catalog) {
        ss << "Legacy catalog op: ";
      } else {
        ss << "Plain session op: ";
      }
      ss << "txn_serial_no: " << options.txn_serial_no() << ", ";
      ss << "read_time_serial_no: " << options.read_time_options().read_time_serial_no() << "; ";
      for (const auto& op : data->req.ops()) {
        if (op.has_read()) {
          ss << "Read op: " << op.read().table_id();
        } else {
          ss << "Write op: " << op.write().table_id();
        }
        ss << ";";
      }
      LOG(INFO) << ss.str();
    }

    VLOG(5) << "Perform request: " << data->req.ShortDebugString();

    RETURN_NOT_OK(ValidateRequestForXCluster(options, data));
    RETURN_NOT_OK(CheckYsqlLease());
    if (PREDICT_FALSE(ANNOTATE_UNPROTECTED_READ(FLAGS_TEST_fail_write_perform_early)) &&
        HasWrites(data->req)) {
      return STATUS(IllegalState, "TEST_fail_write_perform_early");
    }

    MaybePauseReadWithPagingStateForTesting(data->req);
    MaybePauseWriteWithPackedRowsForTesting(data->req);

    const auto database_oid = EnsureSessionDatabase(options);
    // Only the session's own exchange thread may be moved into the database's cgroup, never an RPC
    // worker thread, which is shared by every session.  A Perform runs on the exchange thread
    // exactly when it arrived through the shared memory exchange, which is the only path that
    // calls DoPerform without an RpcContext; Performs arriving over TCP (shared memory exchange
    // off, or not yet set up for this session) run on worker threads and must not move.
    // A session worker is shared as well.
    if (database_oid && !moved_to_database_cgroup_ && context == nullptr && !queue_) {
      moved_to_database_cgroup_ = true;
      WARN_NOT_OK(MoveSessionToDatabaseCgroup(*database_oid), "Setting cgroup of PgClientSession");
    }

    // A request that is not part of a connection start's prefetch drops the session's
    // reference to the claim here rather than leaving it for the session to go away. A round
    // still in flight holds the same token, so the database stays counted until that round
    // lands. Such a request usually means the prefetch is over, having finished or given up.
    //
    // The exception is a read of a sys table the prefetch did not register: it drops the claim
    // while the prefetch is still running, so the gaps between its remaining requests go
    // uncounted until its next fill takes a fresh token. What is lost is the gap cover, not the
    // protection while a round is filling. pggate logs such a read as not prefetched, and the
    // answer to it is to register the table.
    const PgResponseCache::ConnectionPrefetchInfo prefetch{
        .part_of_connection_prefetch = options.part_of_connection_prefetch(),
        .completes_connection_prefetch = options.completes_connection_prefetch()};
    if (!prefetch.part_of_connection_prefetch) {
      prefetch_fill_token_.reset();
    }

    if (options.has_caching_info()) {
      VLOG_WITH_PREFIX(3)
          << "Executing read from response cache for session " << data->req.session_id();
      data->cache_setter = VERIFY_RESULT(response_cache().Get(
          options.mutable_caching_info(), prefetch, deadline, data, &prefetch_fill_token_));
      if (!data->cache_setter) {
        return false;
      }
    } else if (prefetch.completes_connection_prefetch) {
      // A connection start that reads without the cache leaves the cache no setter and no stored
      // response to test, so the claim is ended from FlushDone instead. The token is whatever an
      // earlier caching attempt of this session left in the slot, which may be nothing.
      data->completes_prefetch_token = prefetch_fill_token_;
    }

    // After the cache call, so a failing round leaves behind what a real snapshot-too-old
    // partway through a prefetch does.
    if (FLAGS_TEST_fail_cached_connection_prefetch &&
        prefetch.part_of_connection_prefetch && options.has_caching_info()) {
      return STATUS(
          InternalError, "TEST_fail_cached_connection_prefetch",
          TransactionError(TransactionErrorCode::kSnapshotTooOld));
    }

    if (FLAGS_TEST_pause_uncached_connection_prefetch &&
        prefetch.part_of_connection_prefetch && !options.has_caching_info()) {
      TEST_PAUSE_IF_FLAG(TEST_pause_uncached_connection_prefetch);
    }

    data->used_in_txn_limit = GetInTxnLimit(options, clock().get());
    VLOG_WITH_PREFIX(5) << "using in_txn_limit_ht: " << data->used_in_txn_limit;
    return true;
  }

  Status SendPerform(
      const PgTablesQueryResult& tables, const PerformQueryDataPtr& data, SetupSessionResult& setup,
      const std::optional<TransactionMetadata>& object_lock_owner, rpc::RpcContext* context) {
    const auto& options = data->req.options();
    auto* session = setup.session_data.session.get();
    auto& transaction = setup.session_data.transaction;

    if (transaction && options.xrepl_origin_id()) {
      transaction->SetOriginId(options.xrepl_origin_id());
    }
    // With DDL rollback off, a drop postponed until after a DDL's commit leaves an unfinished DDL
    // transaction that the next DDL adopts, carrying the earlier stamp.  An older stamp only errs
    // on the blocking side.
    if (transaction && options.origination_ht() && YsqlDdlRollbackEnabled()) {
      const auto origination_info = transaction->GetOriginationInfo();
      DCHECK(!origination_info.IsSet() ||
             origination_info.origination_ht == HybridTime(options.origination_ht()))
          << "Transaction " << transaction->id() << " stamped with " << origination_info.ToString()
          << " but Perform carries origination_ht " << HybridTime(options.origination_ht());
    }

    // A catalog read time picked here rather than by the storage layer is not echoed back via
    // used_read_time, so report it explicitly to keep all further catalog reads of the session on
    // the same snapshot. See ProcessUsedReadTime for the other case.
    if (options.use_legacy_catalog_session() && !options.read_time_options().has_read_time()) {
      const auto read_time = session->read_point()->GetReadTime();
      if (read_time) {
        read_time.ToPB(data->resp.mutable_catalog_read_time());
      }
    }

    TracePtr trace = Trace::CurrentTrace();
    bool trace_created_locally = false;
    MonoTime start_time = MonoTime::kUninitialized;
    if (options.trace_requested()) {
      if (transaction) {
        transaction->EnsureTraceCreated();
        trace = transaction->trace();
        trace->set_must_print(true);
      }
      if (context) {
        context->EnsureTraceCreated();
        // If available, prefer to use the current Rpc's trace for logging.
        trace = context->trace();
        if (transaction) {
          // Make current Rpc-trace the child of the transaction trace.
          // Traces will be printed at the end of the transaction.
          transaction->trace()->AddChildTrace(context->trace());
          transaction->trace()->set_must_print(true);
        } else {
          // There is no transaction here, so the trace will be printed at the end of the Rpc.
          context->trace()->set_must_print(true);
        }
      } else if (!transaction) {
        // This is the codepath where there is no rpc (because we are using shared memory) and
        // no transaction. A trace will be locally created and printed at the end of the
        // session->FlushAsync callback.
        DCHECK(!trace) << "trace should not be set if context and transaction are not set";
        trace = new Trace();
        TRACE_TO(trace.get(), "DoPerform performing operation with no context or transaction");
        trace_created_locally = true;
        start_time = ToSteady(CoarseMonoClock::now());
        trace->set_must_print(true);
      }
    }
    ADOPT_TRACE(trace.get());

    data->used_read_time_applier = MakeUsedReadTimeApplier(setup, data->req);
    // MakeUsedReadTimeApplier has set plain_session_used_read_time_.pending_update, so the next
    // request expects a used read time stored by the applier, which
    // CheckPlainSessionPendingUsedReadTime consumes while resetting the flag. Failing out below
    // without running the applier would leave nothing stored, making that check reject every later
    // request on this session. An empty read time is its "request has finished with error" case.
    CancelableScopeExit applier_se{[data] {
      if (data->used_read_time_applier) {
        data->used_read_time_applier(client::TabletReadTime{});
      }
    }};
    data->transaction = std::move(transaction);
    data->pg_node_level_mutation_counter = pg_node_level_mutation_counter();
    data->subtxn_id = options.active_sub_transaction_id();

    std::tie(data->ops, data->vector_index_query) = VERIFY_RESULT(PrepareOperations(
        data->arena, &data->req, session, &data->sidecars, tables, table_cache(),
        vector_index_query_data_, object_lock_owner,
        IsTxnUsingTableLocks(options.using_table_locks_globally()),
        context_.metrics,
        MakeOriginationInfo(options.origination_ht())));
    // PrepareOperations has already applied the ops to the session. Failing out before the flush
    // must drop them, or they would go out with the next one.
    CancelableScopeExit abort_se{[session] { session->Abort(); }};
    if (options.uses_catalog_snapshot()) {
      const auto serializable =
          data->transaction && data->transaction->isolation() == SERIALIZABLE_ISOLATION;
      for (const auto& op_data : data->ops) {
        RSTATUS_DCHECK(
            op_data.op->table()->InternalSchema().table_properties().is_ysql_catalog_table(),
            IllegalState, "Non-catalog op on $0 uses the catalog snapshot",
            op_data.op->table()->name());
        if (!op_data.op->read_only()) {
          continue;
        }
        auto& read_op = down_cast<client::YBPgsqlReadOp&>(*op_data.op);
        if (serializable && !IsValidRowMarkType(GetRowMarkTypeFromPB(read_op.request()))) {
          read_op.set_force_snapshot_read();
        }
      }
    }
    if (VLOG_IS_ON(2) || options.trace_requested()) {
      const auto& read_point = *session->read_point();
      const char* session_kind_str =
          options.use_historical_read_session()                                  ? "kHistoricalRead"
          : options.use_legacy_catalog_session()                                 ? "kLegacyCatalog"
          : (options.ddl_mode() && !options.ddl_use_regular_transaction_block()) ? "kAutonomousDdl"
                                                                                 : "kPlain";
      std::vector<std::string> op_summaries;
      op_summaries.reserve(data->ops.size());
      for (const auto& op_data : data->ops) {
        const auto& op = *op_data.op;
        op_summaries.push_back(
            Format("$0:$1", op.read_only() ? "R" : "W", op.table()->name().table_name()));
      }
      auto read_time_str =
          read_point.GetReadTime() ? AsString(read_point.GetReadTime()) : "not set yet";
      auto txn_str = data->transaction ? data->transaction->id().ToString() : "none";
      VLOG_WITH_PREFIX(2) << "Performing RPC: pid=" << pid_ << ", session_kind=" << session_kind_str
                          << ", ops=[" << JoinStrings(op_summaries, ", ") << "]"
                          << ", read_time=" << read_time_str
                          << ", read_time_serial_no=" << read_time_serial_no_
                          << ", txn=" << txn_str;
      if (options.trace_requested()) {
        TRACE(
            "Performing RPC: session_id=$0, pid=$1, session_kind=$2, ops=[$3], read_time=$4, "
            "read_time_serial_no=$5, txn=$6",
            id_, pid_, session_kind_str, JoinStrings(op_summaries, ", "), read_time_str,
            read_time_serial_no_, txn_str);
      }
    }

    applier_se.Cancel();
    abort_se.Cancel();
    const auto track_write = queue_ && std::ranges::any_of(
        data->ops, [](const auto& op_data) { return !op_data.op->read_only(); });
    if (track_write) {
      queue_->WriteStarted();
    }
    // The response is built and sent by the thread that completes the operations, not by the worker
    // of the session. It uses the data of the request only, and going through the worker would add
    // a thread handoff.
    session->FlushAsync([this, data, trace, trace_created_locally, track_write, start_time,
                         self = queue_ ? SharedSessionFromThis() : nullptr,
                         request = queue_ ? queue_->TrackRequest() : nullptr](
                            client::FlushStatus* flush_status) {
      ADOPT_TRACE(trace.get());
      data->FlushDone(flush_status);
      if (track_write) {
        queue_->WriteFinished();
      }
      const auto ops_count = data->ops.size();
      if (data->transaction) {
        VLOG_WITH_PREFIX(2)
            << "FlushAsync of " << ops_count << " ops completed with transaction id "
            << data->transaction->id();
      } else {
        VLOG_WITH_PREFIX(2)
            << "FlushAsync of " << ops_count << " ops completed for non-distributed transaction";
      }
      VLOG_WITH_PREFIX(5) << "Perform resp: " << data->resp.ShortDebugString();
      if (trace_created_locally) {
        const bool must_log_trace =
            ToSteady(CoarseMonoClock::now()) - start_time >= FLAGS_txn_slow_op_threshold_ms * 1ms;
        Trace::DumpTraceIfNecessary(trace.get(), FLAGS_txn_print_trace_every_n, must_log_trace);
      }
    }, /* buffers_holder= */ data);
    RefreshHistoryRetentionPinFromSharedMemory();
    return Status::OK();
  }

  void ProcessReadTimeManipulation(
      ReadTimeManipulation manipulation, uint64_t read_time_serial_no) {
    VLOG_WITH_PREFIX(2) << "ProcessReadTimeManipulation: " << manipulation
                        << ", read_time_serial_no: " << read_time_serial_no
                        << ", read_time_serial_no_: " << read_time_serial_no_;

    auto& read_point = *Session(PgClientSessionKind::kPlain)->read_point();
    switch (manipulation) {
      case ReadTimeManipulation::ENSURE_READ_TIME_IS_SET:
        if (!read_point.GetReadTime() || (read_time_serial_no_ != read_time_serial_no)) {
          read_point.SetCurrentReadTime();
          VLOG(1) << "Setting current ht as read point " << read_point.GetReadTime();
        }
        return;
      case ReadTimeManipulation::NONE:
        return;
      case ReadTimeManipulation::ReadTimeManipulation_INT_MIN_SENTINEL_DO_NOT_USE_:
      case ReadTimeManipulation::ReadTimeManipulation_INT_MAX_SENTINEL_DO_NOT_USE_:
        break;
    }
    FATAL_INVALID_ENUM_VALUE(ReadTimeManipulation, manipulation);
  }

  template <class OptionsPB>
  Status UpdateReadPointForXClusterConsistentReads(
      const OptionsPB& options, const CoarseTimePoint& deadline,
      ConsistentReadPoint* read_point) {
    if (VERIFY_RESULT(SetXClusterReadTime(options, *read_point))) {
      return Status::OK();
    }
    // If read_point is set to a time ahead of the xcluster safe time then we wait.
    const auto& namespace_id = options.namespace_id();
    const auto read_time = read_point->GetReadTime().read;
    SCOPED_WAIT_STATUS(XCluster_WaitForSafeTime);
    return WaitFor(
        [&namespace_id, read_time, this] {
          return XClusterSafeTimeReached(namespace_id, read_time);
        },
        deadline - CoarseMonoClock::now(),
        Format(
            "Wait for xCluster safe time of namespace $0 to move above the requested read time $1",
            namespace_id, read_time),
        100ms /* initial_delay */, 1 /* delay_multiplier */);
  }

  template <class NamespaceId>
  Result<bool> XClusterSafeTimeReached(const NamespaceId& namespace_id, HybridTime read_time) {
    auto safe_time = VERIFY_RESULT(xcluster_context()->GetSafeTime(namespace_id));
    // Without a safe time there is no need to wait anymore.
    return !safe_time || read_time <= *safe_time;
  }

  // Returns false when the read time is ahead of the xCluster safe time.
  template <class OptionsPB>
  Result<bool> SetXClusterReadTime(const OptionsPB& options, ConsistentReadPoint& read_point) {
    const auto& namespace_id = options.namespace_id();

    // Early exit if namespace not provided or atomic reads not enabled
    if (namespace_id.empty() ||
        !xcluster_context() ||
        !options.use_xcluster_database_consistency()) {
      return true;
    }

    auto xcluster_safe_time = VERIFY_RESULT(xcluster_context()->GetSafeTime(namespace_id));
    if (!xcluster_safe_time) {
      // No xCluster safe time for this namespace.
      return true;
    }

    RSTATUS_DCHECK(
        !xcluster_safe_time->is_special(), TryAgain,
        Format("xCluster safe time for namespace $0 is invalid", namespace_id));

    // read_point is set for Distributed txns.
    // Single shard implicit txn will not have read_point set and the serving tablet uses its latest
    // time. If read_point is not set then we set it to the xCluster safe time.
    const auto read_time = read_point.GetReadTime().read;
    if (read_time.is_special()) {
      read_point.SetReadTime(
          ReadHybridTime::SingleTime(*xcluster_safe_time), {} /* local_limits */);
      VLOG_WITH_PREFIX(3) << "Reset read time to xCluster safe time: " << read_point.GetReadTime();
      return true;
    }

    return XClusterSafeTimeReached(namespace_id, read_time);
  }

  Result<const SessionData&> BeginPgSessionLevelTxnIfNecessary(
      CoarseTimePoint deadline, const ThreadSafeArenaPtr& arena) {
    constexpr auto kSessionKind = PgClientSessionKind::kPgSession;
    EnsureSession(kSessionKind, deadline, arena);
    auto& session_data = GetSessionData(kSessionKind);
    auto& txn = session_data.transaction;
    if (!txn) {
      txn = transaction_provider_.Take<kSessionKind>(deadline);
      txn->SetLogPrefixTag(kTxnLogPrefixTag, id_);
      txn->SetYsqlLeaseEpoch(YsqlLeaseEpochToStamp());
      txn->InitPgSessionRequestVersion();
      // Set the start time (epoch microseconds, like pg_txn_start_us) before initializing the
      // transaction to allow start time to be propagated to txn coordinator.
      // Session level txns is only used for advisory locks. These would not touch regular tables.
      RETURN_NOT_OK(txn->SetPgTxnStart(
          static_cast<int64_t>(clock()->Now().GetPhysicalValueMicros()),
          IsTxnUsingTableLocks::kFalse));
      // Isolation level doesn't matter but we need to set it for conflict resolution to not treat
      // it as a single shard/fast-path transaction.
      RETURN_NOT_OK(txn->Init(IsolationLevel::READ_COMMITTED));
      session_data.session->SetTransaction(txn);
    }
    return session_data;
  }

  // Attaches the transaction the historical read should be performed in to the historical read
  // session. The transaction is fabricated from the id provided by the caller and is treated as
  // committed by the participants, so that the DDL's own intents are visible to the read.
  template <class OptionsPB>
  Status EnsureHistoricalReadTxnIfNecessary(
      const OptionsPB& options, CoarseTimePoint deadline, const ThreadSafeArenaPtr& arena) {
    constexpr auto kSessionKind = PgClientSessionKind::kHistoricalRead;
    auto& session = EnsureSession(kSessionKind, deadline, arena);
    auto& txn = GetSessionData(kSessionKind).transaction;

    if (options.historical_read_transaction_id().empty()) {
      if (txn) {
        VLOG_WITH_PREFIX(2) << "Detaching historical read transaction " << txn->id();
        txn = nullptr;
        session->SetTransaction(nullptr);
      }
      return Status::OK();
    }

    const auto read_txn_id = VERIFY_RESULT(FullyDecodeTransactionId(
        options.historical_read_transaction_id()));
    if (txn && txn->id() == read_txn_id) {
      return Status::OK();
    }

    TransactionMetadata metadata;
    metadata.transaction_id = read_txn_id;
    metadata.isolation = IsolationLevel::SNAPSHOT_ISOLATION;
    metadata.is_read_only_historical_committed_txn = true;
    txn = client::YBTransaction::Fabricate(
        &context_.transaction_manager_provider(), metadata,
        VERIFY_RESULT(SubtxnSet::FromPB(options.historical_read_aborted_subtxns().set())));
    txn->SetLogPrefixTag(kTxnLogPrefixTag, id_);
    session->SetTransaction(txn);
    VLOG_WITH_PREFIX(2) << "Fabricated historical read transaction " << read_txn_id;
    return Status::OK();
  }

  template <class OptionsPB>
  static PgClientSessionKind GetSessionKind(const OptionsPB& options) {
    if (options.use_historical_read_session()) {
      return PgClientSessionKind::kHistoricalRead;
    }
    if (options.use_legacy_catalog_session()) {
      return PgClientSessionKind::kLegacyCatalog;
    }
    if (options.ddl_mode() && !options.ddl_use_regular_transaction_block()) {
      return PgClientSessionKind::kAutonomousDdl;
    }
    return PgClientSessionKind::kPlain;
  }

  template <class OptionsPB>
  Result<SetupSessionResult> SetupSession(
      const OptionsPB& options, CoarseTimePoint deadline, const ThreadSafeArenaPtr& arena,
      HybridTime in_txn_limit = {},
      TransactionFullLocality locality = TransactionFullLocality::RegionLocal()) {
    EnsureSessionDatabase(options);
    const auto kind = GetSessionKind(options);
    EnsureSession(kind, deadline, arena);
    const auto uses_session_step = queue_ && kind == PgClientSessionKind::kPlain;
    if (kind == PgClientSessionKind::kHistoricalRead) {
      RETURN_NOT_OK(EnsureHistoricalReadTxnIfNecessary(options, deadline, arena));
    } else if (kind == PgClientSessionKind::kLegacyCatalog) {
      SCHECK(!options.read_from_followers(),
          InvalidArgument, "Reading catalog from followers is not allowed");
    } else if (kind == PgClientSessionKind::kAutonomousDdl) {
      RETURN_NOT_OK(GetDdlTransactionMetadata(
          true /* use_transaction */, false /* use_regular_transaction_block */, deadline,
          IsTxnUsingTableLocks(options.using_table_locks_globally()),
          DeferReadPoint(options.read_time_options().defer_read_point()),
          options.origination_ht(), arena, options.priority(), options.pg_txn_start_us()));
    } else if (uses_session_step) {
      // The session holds the transaction and the read point, see StartRequest.
      const auto& data = GetSessionData(kind);
      if (data.transaction) {
        RETURN_NOT_OK(EnsurePlainTransactionLocality(
            *data.transaction, options, deadline, locality));
      }
      data.session->SetForceConsistentRead(client::ForceConsistentRead(!data.transaction));
      if (in_txn_limit) {
        data.session->SetInTxnLimit(in_txn_limit);
      }
    } else {
      RETURN_NOT_OK(SetupPlainSessionReadTime(options));
      RETURN_NOT_OK(BeginTransactionIfNecessary(options, deadline, locality, arena));
    }

    auto& session_data = GetSessionData(kind);
    auto& session = *session_data.session;
    auto& txn = session_data.transaction;

    VLOG_WITH_PREFIX_AND_FUNC(4) << options.ShortDebugString() << ", deadline: "
        << MonoDelta(deadline - CoarseMonoClock::now());

    if (!uses_session_step) {
      RETURN_NOT_OK(UpdateReadTime(options, kind, deadline, in_txn_limit));
    }

    session.SetDeadline(deadline);

    // Fabricated historical-read txns are read-only and do not participate in subtransactions or
    // session-level advisory locking.
    if (txn && kind != PgClientSessionKind::kHistoricalRead) {
      RSTATUS_DCHECK_GE(
          options.active_sub_transaction_id(), kMinSubTransactionId,
          InvalidArgument,
          Format("Expected active_sub_transaction_id to be >= $0", kMinSubTransactionId));
      txn->SetActiveSubTransaction(options.active_sub_transaction_id());
      if (const auto& pg_session_txn = Transaction(PgClientSessionKind::kPgSession);
          pg_session_txn) {
        pg_session_txn->SetBackgroundTransaction(txn);
      }
    }

    session.ResetArena(arena);

    return SetupSessionResult{.session_data = session_data, .kind = kind};
  }

  template <class OptionsPB>
  Status UpdateReadTime(
      const OptionsPB& options, PgClientSessionKind kind, CoarseTimePoint deadline,
      HybridTime in_txn_limit = {}) {
    auto& session_data = GetSessionData(kind);
    auto& session = *session_data.session;
    auto& txn = session_data.transaction;

    const auto& read_time_options = options.read_time_options();
    const auto txn_serial_no = options.txn_serial_no();
    const auto read_time_serial_no = read_time_options.read_time_serial_no();
    const auto skip_read_time =
        read_time_serial_no == kInvalidReadTimeSerialNo && kind == PgClientSessionKind::kPlain;

    RSTATUS_DCHECK(
        kind != PgClientSessionKind::kHistoricalRead ||
            (read_time_options.has_read_time() && read_time_options.read_time().has_read_ht()),
        IllegalState, "Historical read session must have a read time");

    if (!skip_read_time) {
      const auto is_plain_session = (kind == PgClientSessionKind::kPlain);
      const auto has_read_time = read_time_options.has_read_time();
      const auto has_follower_staleness = read_time_options.has_follower_read_staleness_ms();
      const auto has_time_manipulation =
          read_time_options.read_time_manipulation() != ReadTimeManipulation::NONE;
      RSTATUS_DCHECK(
          !has_time_manipulation || !(has_read_time || has_follower_staleness),
          IllegalState,
          "Unexpected combination of read time fields: has_read_time_manipulation=true, "
          "has_read_time=$0, has_follower_read_staleness_ms=$1",
          has_read_time, has_follower_staleness);

      if (has_time_manipulation) {
        VLOG_WITH_PREFIX(3) << "Processing read time manipulation"
            << read_time_options.read_time_manipulation();
        RSTATUS_DCHECK(
            is_plain_session, IllegalState,
            "Read time manipulation can't be specified for non kPlain sessions");
        RSTATUS_DCHECK(
            !read_time_options.defer_read_point(), IllegalState,
            "Cannot manipulate read time when read point needs to be deferred.");
        ProcessReadTimeManipulation(
            read_time_options.read_time_manipulation(), read_time_serial_no);
      } else if (has_follower_staleness) {
        auto& read_point = *session.read_point();
        if (read_time_serial_no_ != read_time_serial_no) {
          SetFollowerReadTime(read_point, read_time_options.follower_read_staleness_ms().value());
        } else {
          RSTATUS_DCHECK(
              read_point.GetReadTime(), IllegalState,
              "Follower read with an unchanged read_time_serial_no must already have a read time");
        }
      } else if (has_read_time && read_time_options.read_time().has_read_ht()) {
        const auto read_time = ReadHybridTime::FromPB(read_time_options.read_time());
        session.SetReadPoint(read_time);
        VLOG_WITH_PREFIX(3) << "Read time: " << read_time;
      } else if (IsReadPointResetRequested(read_time_options) ||
                options.use_legacy_catalog_session() ||
                (is_plain_session && (read_time_serial_no_ != read_time_serial_no))) {
        VLOG_WITH_PREFIX(3) << "Resetting read point for session kind " << kind
            << " read point reset requested: " << IsReadPointResetRequested(read_time_options)
            << " use legacy catalog session: " << options.use_legacy_catalog_session()
            << " change in read time serial number "
            << read_time_serial_no_ << ", " << read_time_serial_no;
        ResetReadPoint(kind);
      } else {
        VLOG_WITH_PREFIX(3) << "Keep read time: " << session.read_point()->GetReadTime();

        // TODO: The below check would have caught #29283.
        //
        // Weexpect a read time to be already set except for cases such as:
        //
        // 1. Serializable isolation
        //
        // 2. NON_TRANSACTIONAL writes. For example, the PgOpBufferingTest.FKCheckWithNonTxnWrites
        // test results in an INSERT performing a NON_TRANSACTIONAL write followed by a
        // transactional write with the same read_time_serial_no. This will fail the below check.
        //
        // 3. Any session other than kPlain
        //
        // 4. The rpcs before this rpc were AcquireObjectLock rpcs which don't pick a
        //    read time.
        //
        // The check is disabled now because the above list might not be exhaustive.
        //
        // auto invariant = session.read_point()->GetReadTime().read != HybridTime::kInvalid ||
        //     !is_plain_session ||
        //     (txn && txn->isolation() == SERIALIZABLE_ISOLATION) ||
        //     (options.isolation() == IsolationLevel::NON_TRANSACTIONAL);
        // if (!invariant) {
        //   LOG(ERROR) << "Read time is expected to be set";
        //   return STATUS(IllegalState, "Read time is expected to be set");
        // }
      }
    }

    if (!skip_read_time) {
      RETURN_NOT_OK(
          UpdateReadPointForXClusterConsistentReads(options, deadline, session.read_point()));

      if (!options.ddl_mode() && !options.use_legacy_catalog_session() &&
          read_time_options.defer_read_point()) {
        // For DMLs, only fast path writes cannot be deferred.
        RETURN_NOT_OK(session.read_point()->TrySetDeferredCurrentReadTime());
        VLOG_WITH_PREFIX(3) << "Set current read time for deferred mode "
            << session.read_point()->GetReadTime();
      }

      // TODO(#30357): Measure the performance of picking time here instead of the storage layer.
      if (read_time_options.clamp_uncertainty_window() && !session.read_point()->GetReadTime()) {
        RSTATUS_DCHECK(
          options.uses_catalog_snapshot() || !(txn && txn->isolation() == SERIALIZABLE_ISOLATION),
          IllegalState, "Clamping applies to SERIALIZABLE txns only for catalog snapshot reads.");
        session.read_point()->SetCurrentReadTime(ClampUncertaintyWindow::kTrue);
        VLOG_WITH_PREFIX(2) << "Clamping read time to " << session.read_point()->GetReadTime();
      }

      // After clamping, so a clamped read keeps its empty uncertainty window. A reset read point
      // (e.g. non-transactional writes) must get its read time from the storage layer, so it is
      // not capped.
      if (const auto cap = HybridTime::FromPB(read_time_options.global_limit_cap_ht());
          cap && kind == PgClientSessionKind::kPlain &&
          !IsReadPointResetRequested(read_time_options) &&
          !(txn && txn->isolation() == SERIALIZABLE_ISOLATION)) {
        // A read time picked by DocDB would get an uncapped global limit.
        if (!session.read_point()->GetReadTime()) {
          session.read_point()->SetCurrentReadTime();
        }
        auto& read_point = *session.read_point();
        read_point.CapGlobalLimit(cap);
        for (const auto& entry : read_time_options.local_limit_caps()) {
          using rpc::map_util::ExtractKey;
          using rpc::map_util::ExtractValue;
          read_point.CapLocalLimit(ExtractKey(entry), HybridTime(ExtractValue(entry)));
        }
      }
    }

    // TODO: Reset in_txn_limit which might be on session from past Perform? Not resetting will not
    // cause any issue, but should we reset for safety?
    if (!(options.ddl_mode() && !options.ddl_use_regular_transaction_block()) &&
        !options.use_legacy_catalog_session() &&
        !options.use_historical_read_session()) {
      txn_serial_no_ = txn_serial_no;
      if (!skip_read_time) {
        read_time_serial_no_ = read_time_serial_no;
        if (in_txn_limit) {
          // TODO: Shouldn't the below logic for DDL transactions as well?
          session.SetInTxnLimit(in_txn_limit);
        }
      }
    }

    return Status::OK();
  }

  void ResetReadPoint(PgClientSessionKind kind) {
    const auto is_plain_session = (kind == PgClientSessionKind::kPlain);
    DCHECK(is_plain_session || kind == PgClientSessionKind::kLegacyCatalog);
    const auto& data = GetSessionData(kind);
    auto& session = *data.session;
    session.ResetReadPoint();
    VLOG_WITH_PREFIX(3) << "Reset read time: " << session.read_point()->GetReadTime();

    if (!is_plain_session || data.transaction || !plain_session_used_read_time_.pending_update) {
      return;
    }
    LOG(INFO) << "Previous pending used_read_time update is still active, deactivating";
    plain_session_used_read_time_.pending_update = false;
    RenewSignature(plain_session_used_read_time_.value);
  }

  template <class OptionsPB>
  Status BeginTransactionIfNecessary(
      const OptionsPB& options, CoarseTimePoint deadline,
      TransactionFullLocality locality, const ThreadSafeArenaPtr& arena) {
    RETURN_NOT_OK(DoBeginTransactionIfNecessary(options, deadline, locality, arena));
    const auto& data = GetSessionData(PgClientSessionKind::kPlain);
    data.session->SetForceConsistentRead(client::ForceConsistentRead(!data.transaction));
    return Status::OK();
  }

  template <class OptionsPB>
  Status DoBeginTransactionIfNecessary(
      const OptionsPB& options, CoarseTimePoint deadline,
      TransactionFullLocality locality, const ThreadSafeArenaPtr& arena) {
    const auto isolation = static_cast<IsolationLevel>(options.isolation());

    constexpr auto kSessionKind = PgClientSessionKind::kPlain;
    auto& session = EnsureSession(kSessionKind, deadline, arena);
    auto& txn = GetSessionData(kSessionKind).transaction;
    if (txn && txn_serial_no_ != options.txn_serial_no()) {
      VLOG_WITH_PREFIX(2)
          << "Abort previous transaction, use existing priority: "
          << options.use_existing_priority()
          << ", new isolation: " << IsolationLevel_Name(isolation);

      if (options.use_existing_priority()) {
        saved_priority_ = txn->GetPriority();
      }
      RETURN_NOT_OK(ReleaseObjectLocksIfNecessary(txn, kSessionKind, deadline));
      txn->Abort();
      ClearTransaction(*session);
      txn = nullptr;
    }

    // TODO(advisory-locks): The session level transaction could get aborted in the background, for
    // instance, it could happen if the heartbeats get delayed due to load etc. If we decide to
    // honor the assumption that all session advisory locks taken in the past are active till the
    // ysql session ends, then we need to explicitly check status of pg_session_transaction_, if
    // exists, and fail all read/write ops if pg_session_transaction_ has failed.
    //
    // Refer https://github.com/yugabyte/yugabyte-db/issues/25566 for details.
    if (isolation == IsolationLevel::NON_TRANSACTIONAL) {
      return Status::OK();
    }

    if (txn) {
      if (txn->isolation() != isolation) {
        return STATUS_FORMAT(
          IllegalState,
          "Attempt to change isolation level of running transaction from $0 to $1",
          txn->isolation(), isolation);
      }
      return EnsurePlainTransactionLocality(*txn, options, deadline, locality);
    }

    RETURN_NOT_OK(CreatePlainTransaction(
        isolation, /* keep_read_time= */ txn_serial_no_ == options.txn_serial_no(),
        options, deadline, locality));
    RETURN_NOT_OK(UpdateReadPointForXClusterConsistentReads(options, deadline, &txn->read_point()));
    AttachPlainTransaction(saved_priority_.value_or(options.priority()));
    saved_priority_ = std::nullopt;
    return Status::OK();
  }

  template <class OptionsPB>
  static Status EnsurePlainTransactionLocality(
      client::YBTransaction& txn, const OptionsPB& options, CoarseTimePoint deadline,
      const TransactionFullLocality& locality) {
    return locality.IsGlobal() ||
           (options.ddl_mode() && options.ddl_use_regular_transaction_block())
               ? txn.EnsureGlobal(deadline)
               : Status::OK();
  }

  // The caller should attach the transaction after this.
  template <class OptionsPB>
  Status CreatePlainTransaction(
      IsolationLevel isolation, bool keep_read_time, const OptionsPB& options,
      CoarseTimePoint deadline, TransactionFullLocality locality) {
    constexpr auto kSessionKind = PgClientSessionKind::kPlain;
    auto& [session, txn] = GetSessionData(kSessionKind);
    const bool global_required =
        options.force_global_transaction() ||
        (options.ddl_mode() && options.ddl_use_regular_transaction_block()) ||
        locality.IsGlobal();
    if (global_required) {
      locality = TransactionFullLocality::Global();
    }
    // Amit: Is it possible that we'd be enabling table locks for one type of session (say plain)
    // but have it disabled for another type (say kDDl) ? Would that cause a problem?
    // should only go from off -> on. Not the other way around.
    // The txn should be marked correctly?
    txn = transaction_provider_.Take<kSessionKind>(locality, deadline);
    txn->SetLogPrefixTag(kTxnLogPrefixTag, id_);
    RETURN_NOT_OK(txn->SetPgTxnStart(
        options.pg_txn_start_us(), IsTxnUsingTableLocks(options.using_table_locks_globally())));
    StampTransaction(*txn, options.origination_ht());
    auto* read_point = session->read_point();
    if ((isolation == IsolationLevel::SNAPSHOT_ISOLATION ||
         isolation == IsolationLevel::READ_COMMITTED) &&
        keep_read_time &&
        (read_point && read_point->GetReadTime())) {
      txn->InitWithReadPoint(isolation, std::move(*read_point));
      VLOG_WITH_PREFIX(2) << "Start transaction " << IsolationLevel_Name(isolation)
                          << ", id: " << txn->id()
                          << ", kept read time: " << txn->read_point().GetReadTime();
    } else {
      VLOG_WITH_PREFIX(2) << "Start transaction " << IsolationLevel_Name(isolation)
                          << ", id: " << txn->id()
                          << ", new read time";
      RETURN_NOT_OK(txn->Init(isolation));
    }
    if (global_required) {
      RETURN_NOT_OK(txn->EnsureGlobal(deadline));
    }
    return Status::OK();
  }

  void AttachPlainTransaction(uint64_t priority) {
    auto& [session, txn] = GetSessionData(PgClientSessionKind::kPlain);
    txn->SetPriority(priority);
    session->SetTransaction(txn);
  }

  Status SetupSessionForDdl(
      bool use_regular_transaction_block, const PgPerformOptionsPB& options,
      CoarseTimePoint deadline) {
    EnsureSessionDatabase(options);
    if (!use_regular_transaction_block) {
      // Separate DDL transactions do not need to setup the session. They will create the
      // transaction in GetDdlTransactionMetadata().
      return Status::OK();
    }

    VLOG_WITH_PREFIX(1) << "Setting up session for DDL with options: "
                        << options.ShortDebugString();
    RSTATUS_DCHECK(
        options.read_time_options().read_time_serial_no() == kInvalidReadTimeSerialNo,
        IllegalState, "Schema change RPCs must not carry a read time serial no");
    RETURN_NOT_OK(SetupSession(
        options, deadline, /* arena= */ nullptr, {}, TransactionFullLocality::Global()));
    return Status::OK();
  }

  // All DDLs use kHighestPriority unless specified otherwise.
  Result<const TransactionMetadata*> GetDdlTransactionMetadata(
      bool use_transaction, bool use_regular_transaction_block, CoarseTimePoint deadline,
      IsTxnUsingTableLocks is_txn_using_table_locks,
      DeferReadPoint defer_read_point = DeferReadPoint::kFalse, uint64_t origination_ht = 0,
      const ThreadSafeArenaPtr& arena = nullptr, uint64_t priority = kHighPriTxnUpperBound,
      uint64_t pg_txn_start_us = 0) {
    if (!use_transaction) {
      return nullptr;
    }

    const auto kSessionKind = use_regular_transaction_block
        ? PgClientSessionKind::kPlain
        : PgClientSessionKind::kAutonomousDdl;
    auto& txn = GetSessionData(kSessionKind).transaction;
    if (use_regular_transaction_block) {
      RSTATUS_DCHECK(FLAGS_ysql_yb_ddl_transaction_block_enabled, IllegalState,
                     "Received DDL request in regular transaction block, but DDL transaction block "
                     "support is disabled");
      // Since this DDL is being executed in the regular transaction block, we should never need to
      // create a new transaction here.
      RSTATUS_DCHECK(txn, IllegalState,
                     "Transaction unexpectly not set for DDL request in regular transaction block");
      if (ddl_txn_metadata_.transaction_id == txn->id()) {
        return &ddl_txn_metadata_;
      }
      // Set and return the plain transaction metadata as the DDL transaction metadata.
      ddl_txn_metadata_ = VERIFY_RESULT(Copy(txn->GetMetadata(deadline).get()));
      return &ddl_txn_metadata_;
    }

    if (!txn) {
      const auto isolation = FLAGS_ysql_serializable_isolation_for_ddl_txn
          ? IsolationLevel::SERIALIZABLE_ISOLATION : IsolationLevel::SNAPSHOT_ISOLATION;
      txn = transaction_provider_.Take<PgClientSessionKind::kAutonomousDdl>(deadline);
      RETURN_NOT_OK(txn->SetPgTxnStart(
          pg_txn_start_us ? pg_txn_start_us
                          : static_cast<int64_t>(clock()->Now().GetPhysicalValueMicros()),
          is_txn_using_table_locks));
      StampTransaction(*txn, origination_ht);
      RETURN_NOT_OK(txn->Init(isolation));
      txn->SetPriority(priority);
      txn->SetLogPrefixTag(kTxnLogPrefixTag, id_);
      ddl_txn_metadata_ = VERIFY_RESULT(Copy(txn->GetMetadata(deadline).get()));
      EnsureSession(kSessionKind, deadline, arena)->SetTransaction(txn);
      if (isolation != IsolationLevel::SERIALIZABLE_ISOLATION) {
        auto& read_point = txn->read_point();
        if (defer_read_point) {
          RETURN_NOT_OK(read_point.TrySetDeferredCurrentReadTime());
        } else {
          read_point.SetCurrentReadTime(ClampUncertaintyWindow::kFalse);
        }
        VLOG(1) << "For autonomous DDL txn, setting current ht as read point "
            << read_point.GetReadTime();
      }
    }

    return &ddl_txn_metadata_;
  }

  client::YBSessionPtr& EnsureSession(
      PgClientSessionKind kind, CoarseTimePoint deadline, const ThreadSafeArenaPtr& arena,
      std::optional<uint64_t> read_time = std::nullopt) {
    auto& session = Session(kind);
    if (!session) {
      session = CreateSession(&client_, deadline, clock(), arena);
      session->SetYsqlLeaseEpoch(YsqlLeaseEpochToStamp());
    } else {
      session->SetDeadline(deadline);
      session->ResetArena(arena);
    }
#ifdef __linux__
    if (const auto database_oid = database_oid_.load(std::memory_order_relaxed);
        FLAGS_enable_qos && database_oid) {
      session->SetPoolTag(database_oid);
    }
#endif
    if (read_time) {
      // Set the read_time only for sequence YBSession. Other types of sessions set their read_time
      // differently.
      DCHECK(kind == PgClientSessionKind::kSequence);
      VLOG(4) << "Setting read_time of sequences_data table to: "
              << ReadHybridTime::FromMicros(*read_time);
      session->SetReadPoint(ReadHybridTime::FromMicros(*read_time));
    } else {
      // Reset the read_time for sequence queries to read recent data. This is required in case the
      // user reset yb_read_time to 0 in a session.
      if (kind == PgClientSessionKind::kSequence) {
        session->ResetReadPoint();
      }
    }
    return session;
  }

  template <class OptionsPB>
  Status SetupPlainSessionReadTime(const OptionsPB& options) {
    const auto& session_data = GetSessionData(PgClientSessionKind::kPlain);
    RETURN_NOT_OK(CheckPlainSessionPendingUsedReadTime(session_data, options));
    read_point_history_.Cleanup(options.read_time_options().read_time_serial_no_history_min());
    const auto read_time_serial_no = options.read_time_options().read_time_serial_no();
    if (read_time_serial_no != read_time_serial_no_) {
      // Update history because a read point could have been chosen (due to multiple reasons:
      // a used read time was received from DocDB or a read time was chosen while sending previous
      // request).
      auto& read_point = *session_data.session->read_point();
      if (read_point.GetReadTime()) {
        read_point_history_.Save(read_point, read_time_serial_no_);
      }
      if (read_point_history_.Restore(&read_point, read_time_serial_no)) {
        read_time_serial_no_ = read_time_serial_no;
      }
    }
    return Status::OK();
  }

  template <class OptionsPB>
  Status CheckPlainSessionPendingUsedReadTime(
      const SessionData& plain_session_data, const OptionsPB& options) {
    if (!plain_session_used_read_time_.pending_update) {
      return Status::OK();
    }
    client::TabletReadTime read_time_data;
    {
      auto& used_read_time = plain_session_used_read_time_.value;
      std::lock_guard guard(used_read_time.lock);
      if (!used_read_time.data) {
        if (txn_serial_no_ != options.txn_serial_no()) {
          // Allow sending request with new txn_serial_no in case previous request with different
          // txn_serial_no has not been finished yet. This may help to prevent stuck in case of
          // request timeout.
          return Status::OK();
        }
        if (options.read_time_options().read_time_serial_no() == read_time_serial_no_ &&
            !plain_session_data.transaction &&
            options.isolation() == IsolationLevel::NON_TRANSACTIONAL &&
            IsReadPointResetRequested(options.read_time_options())) {
          // Read time from previous operations is not required for non-transaction operation which
          // will reset session's read time prior to the execution.
          return Status::OK();
        }

        return STATUS(
            IllegalState, "Expecting a used read time from the previous RPC but didn't find one");
      }
      read_time_data = std::move(*used_read_time.data);
      used_read_time.data.reset();
    }
    plain_session_used_read_time_.pending_update = false;
    // At this point the read_time_data.value could be empty in 2 cases:
    // - session already has a read time (i.e. was selected prior to sending of the request)
    // - request has finished with error
    auto& session = *plain_session_data.session;
    if (read_time_data.value) {
      VLOG_WITH_PREFIX(3) << "Applying non empty used read time: " << read_time_data.value
          << " to read time serial no: " << read_time_serial_no_;
      session.SetReadPoint(read_time_data.value, read_time_data.tablet_id);
    }
    return Status::OK();
  }

  void ScheduleBigSharedMemExpirationCheck(std::chrono::steady_clock::duration delay) {
    big_shared_mem_expiration_task_.Schedule([this](const Status& status) {
      if (!status.ok()) {
        std::lock_guard lock(big_shared_mem_mutex_);
        big_shared_mem_expiration_task_scheduled_ = false;
        return;
      }
      auto expiration_time =
          last_big_shared_memory_access_.load() +
          FLAGS_big_shared_memory_segment_session_expiration_time_ms * 1ms;
      auto now = CoarseMonoClock::Now();
      if (expiration_time < now) {
        expiration_time = now + 100ms; // in case of scheduling recheck
        std::lock_guard lock(big_shared_mem_mutex_);
        if (big_shared_mem_handle_ && !InUseAtomic(big_shared_mem_handle_).load()) {
          big_shared_mem_handle_ = {};
          big_shared_mem_expiration_task_scheduled_ = false;
          return;
        }
      }
      ScheduleBigSharedMemExpirationCheck(expiration_time - now);
    }, delay);
  }

  template <class T>
  static auto& DoSessionData(T* that, PgClientSessionKind kind) {
    return that->sessions_[std::to_underlying(kind)];
  }

  SessionData& GetSessionData(PgClientSessionKind kind) {
    return DoSessionData(this, kind);
  }

  const SessionData& GetSessionData(PgClientSessionKind kind) const {
    return DoSessionData(this, kind);
  }

  client::YBSessionPtr& Session(PgClientSessionKind kind) {
    return GetSessionData(kind).session;
  }

  const client::YBSessionPtr& Session(PgClientSessionKind kind) const {
    return GetSessionData(kind).session;
  }

  const client::YBTransactionPtr& Transaction(PgClientSessionKind kind) const {
    return GetSessionData(kind).transaction;
  }

  template <class InRequestPB, class OutRequestPB>
  Status SetCatalogVersion(const InRequestPB& in_req, OutRequestPB* out_req) const {
    // Note that in initdb/bootstrap mode, even if FLAGS_enable_db_catalog_version_mode is
    // on it will be ignored and we'll use ysql_catalog_version not ysql_db_catalog_version.
    // That's why we must use in_req as the source of truth. Unlike the older version google
    // protobuf, this protobuf of in_req (google proto3) does not have has_ysql_catalog_version()
    // and has_ysql_db_catalog_version() member functions so we use invalid version 0 as an
    // alternative.
    // For now we either use global catalog version or db catalog version but not both.
    // So it is an error if both are set.
    // It is possible that neither is set during initdb.
    SCHECK(in_req.ysql_catalog_version() == 0 || in_req.ysql_db_catalog_version() == 0,
           InvalidArgument, "Wrong catalog versions: $0 and $1",
           in_req.ysql_catalog_version(), in_req.ysql_db_catalog_version());
    if (in_req.ysql_db_catalog_version()) {
      out_req->set_ysql_db_catalog_version(in_req.ysql_db_catalog_version());
      out_req->set_ysql_db_oid(narrow_cast<uint32_t>(in_req.db_oid()));
    } else if (in_req.ysql_catalog_version()) {
      out_req->set_ysql_catalog_version(in_req.ysql_catalog_version());
    }
    if (in_req.using_table_locks_globally()) {
      out_req->set_using_table_locks_globally(true);
    }
    return Status::OK();
  }

  std::optional<Status> DoFinishTransaction(
      const PgFinishTransactionRequestPB& req, PgFinishTransactionResponsePB* resp,
      TransitOwner<rpc::RpcContext>& context_owner, PgSessionGuard& guard) {
    saved_priority_.reset();
    const auto is_ddl_mode = req.has_ddl_mode();
    const auto is_commit = req.commit();
    const auto ddl_use_regular_transaction_block =
        is_ddl_mode && req.ddl_mode().use_regular_transaction_block();
    const auto kind =
        GetSessionKindBasedOnDDLOptions(is_ddl_mode, ddl_use_regular_transaction_block);
    // Clear any history retention pin published by this transaction (plain or autonomous DDL) as it
    // finishes.
    if (kind == PgClientSessionKind::kPlain || kind == PgClientSessionKind::kAutonomousDdl) {
      ClearReadTimePin();
    }
    const auto deadline = context_owner->GetClientDeadline();
    auto& txn = GetSessionData(kind).transaction;
    if (!txn) {
      VLOG_WITH_PREFIX_AND_FUNC(2)
          << FinishTxnLogPrefix(req) << (is_commit ? "commit" : "abort");
      if (is_commit || is_ddl_mode || !IsObjectLockingEnabled()) {
        return ReleaseObjectLocksIfNecessary(
            txn, kind, deadline, is_ddl_mode, GlobalObjectLocksReleaseMode::kSync);
      }
      // When object locking is enabled, prevent re-use of plain docdb txn is case of abort.
      if (!transaction_provider_.HasNextTxnForPlain()) {
        return Status::OK();
      }
      txn = transaction_provider_.Take<PgClientSessionKind::kPlain>(
          TransactionFullLocality::RegionLocal(), deadline);
      VLOG_WITH_PREFIX_AND_FUNC(1) << "Consuming re-usable kPlain txn " << txn->id();
    }

    // Checked while the transaction is still attached to the session, so that the abort PG sends
    // after a refused commit cleans it up.
    if (is_commit) {
      RETURN_NOT_OK(CheckYsqlLease());
    }

    // If this transaction executed a DDL statement, then cleanup the ddl_txn_metadata_ post
    // finishing. This is applicable to both separate DDL transactions or regular transactions with
    // txn ddl enabled.
    client::YBTransactionPtr txn_value;
    txn.swap(txn_value);
    ClearTransaction(*Session(kind));

    auto metadata_cleanupper = ddl_txn_metadata_.transaction_id == txn_value->id()
        ? MakeOptionalScopeExit([this] { ddl_txn_metadata_ = {}; }) : std::nullopt;

    auto has_docdb_schema_changes = false;
    std::optional<uint32_t> silently_altered_db;
    const TransactionMetadata* metadata = nullptr;
    if (is_ddl_mode) {
      const auto& ddl_mode = req.ddl_mode();
      has_docdb_schema_changes = ddl_mode.has_docdb_schema_changes();
      if (ddl_mode.has_silently_altered_db()) {
        silently_altered_db = ddl_mode.silently_altered_db().value();
      }
      metadata = &ddl_txn_metadata_;
    }
    // DDL abort might not have metadata set in the following cases:
    // 1. backend detects timeout before the previous rpc (which sets ddl_txn_metadata_) returns.
    // 2. DDL fails even before moving to the phase where ddl_txn_metadata_ gets set.
    //
    // In all such cases, no state would exist with the master's ddl verifier, it is ok to
    // just abort the YBTransaction and move on.
    RSTATUS_DCHECK(
        !has_docdb_schema_changes || !metadata->transaction_id.IsNil() || !is_commit,
        IllegalState, "Valid ddl metadata is required for ddl commit");

    if (is_commit) {
      auto commit_callback = [
          self = SharedField(SharedSessionFromThis(), this), txn_value,
          disabler = silently_altered_db
              ? response_cache().Disable(*silently_altered_db) : PgResponseCache::Disabler(),
          holder = MakeSharedFromMoveOnly(
              MakeTypedPBRpcContextHolder(req, resp, context_owner.Release()),
              guard.ConvertToCrossThreadGuard(),
              std::move(metadata_cleanupper))](Status commit_status) {
        auto& [context, guard, metadata_cleanupper] = *holder;
        auto status = self->HandleCommit(
            context.req(), txn_value, context->GetClientDeadline(), std::move(commit_status));
        if (!status.ok()) {
          StatusToPB(status, context.resp().mutable_status());
        }
        context->RespondSuccess();
      };
      VLOG_WITH_PREFIX_AND_FUNC(2) << FinishTxnLogPrefix(req, &*txn_value) << "committing";
      // Only template1 and initdb backends, whose database is never recorded, commit unstamped.
      LOG_IF_WITH_PREFIX(
          DFATAL, database_oid_.load(std::memory_order_relaxed) != kInvalidOid &&
                  !txn_value->GetOriginationInfo().IsSet())
          << "Committing transaction " << txn_value->id() << " without origination stamp";
      txn_value->Commit(commit_callback);
      return std::nullopt;
    } else {
      VLOG_WITH_PREFIX_AND_FUNC(2) << FinishTxnLogPrefix(req, &*txn_value) << "abort";
      txn_value->Abort();
    }
    return DdlAtomicityFinishTransaction(
        txn_value, kind, is_ddl_mode, has_docdb_schema_changes, metadata, is_commit, deadline);
  }

  Status HandleCommit(
      const PgFinishTransactionRequestPB& req, const client::YBTransactionPtr& txn,
      CoarseTimePoint deadline, Status commit_status) {
    const auto is_ddl_mode = req.has_ddl_mode();
    const auto* metadata = is_ddl_mode ? &ddl_txn_metadata_ : nullptr;
    const auto kind = GetSessionKindBasedOnDDLOptions(
        is_ddl_mode, req.ddl_mode().use_regular_transaction_block());
    const auto has_docdb_schema_changes = is_ddl_mode && req.ddl_mode().has_docdb_schema_changes();
    VLOG_WITH_PREFIX_AND_FUNC(2)
        << FinishTxnLogPrefix(req, &*txn) << "commit status: " << commit_status;
    // If commit_status is not ok, we cannot be sure whether the commit was successful or not. It
    // is possible that the commit succeeded at the transaction coordinator but we failed to get
    // the response back. Thus we will not report any status to the YB-Master in this case. But
    // we still need to call WaitForDdlVerificationToFinish so that YB-Master can start its
    // background task to figure out whether the transaction succeeded or failed.
    if (!commit_status.ok()) {
      auto status = DdlAtomicityFinishTransaction(
          txn, kind, is_ddl_mode, has_docdb_schema_changes, metadata, std::nullopt, deadline);
      if (!status.ok()) {
        // As of 2024-09-24, it is known that if we come here it is possible that YB-Master will
        // not be able to start a background task to figure out whether the DDL transaction
        // status (committed or aborted) and do the necessary cleanup of leftover any DocDB index
        // table. Therefore we can have orphaned DocDB tables/indexes that are not garbage
        // collected. One way to fix this we need to add a periodic scan job in YB-Master to look
        // for any table/index that are involved in a DDL transaction and start a background task
        // to complete the DDL transaction at the DocDB side.
        LOG(DFATAL) << "DdlAtomicityFinishTransaction failed: " << status;
      }
      return MergeStatus(std::move(commit_status), std::move(status));
    }
    if (pg_node_level_mutation_counter()) {
      // Gather # of mutated rows for each table (count only the committed sub-transactions).
      auto table_mutations = txn->GetTableMutationCounts();
      VLOG_WITH_PREFIX(4) << "Incrementing global mutation count using table to mutations map: "
                          << AsString(table_mutations) << " for txn: " << txn->id();
      pg_node_level_mutation_counter()->IncreaseBatch(table_mutations);
    }
    return DdlAtomicityFinishTransaction(
        txn, kind, is_ddl_mode, has_docdb_schema_changes, metadata, true, deadline);
  }

  Status ReleaseObjectLocksIfNecessary(
      const client::YBTransactionPtr& txn, PgClientSessionKind kind, CoarseTimePoint deadline,
      bool is_ddl = false,
      GlobalObjectLocksReleaseMode release_mode = GlobalObjectLocksReleaseMode::kAsync,
      std::optional<SubTransactionId> subtxn_id = std::nullopt) {
    // An autonomous DDL takes no object locks, so its separate DDL transaction has none to release.
    if (!IsObjectLockingEnabled() || kind == PgClientSessionKind::kAutonomousDdl) {
      return Status::OK();
    }
    if (!txn && kind != PgClientSessionKind::kPlain) {
      return Status::OK();
    }

    const bool is_final_release = !subtxn_id;
    auto unregister_scope = is_final_release && txn
        ? MakeOptionalScopeExit([this] { transaction_provider_.ResetObjectLockRegistration(); })
        : std::nullopt;

    const auto use_global_release_path =
        is_ddl || plain_session_has_exclusive_object_locks_.load();
    if (plain_session_has_exclusive_object_locks_.load() && !subtxn_id) {
      plain_session_has_exclusive_object_locks_.store(false);
      DEBUG_ONLY_TEST_SYNC_POINT("PlainTxnStateReset");
    }
    if (txn) {
      return ResultToStatus(DoReleaseObjectLocks(
          txn->id(), subtxn_id, deadline, use_global_release_path, release_mode));
    }
    // It could happen that transaction_provider_.next_plain_ is null when txn finish
    // calls are redundant. If so, treat it as a no-op instead of setting next_plain_.
    if (!transaction_provider_.HasNextTxnForPlain()) {
      return Status::OK();
    }
    auto txn_meta = VERIFY_RESULT(transaction_provider_.CheckTxnMetaForPlainFinish());
    if (VERIFY_RESULT((DoReleaseObjectLocks(
            txn_meta.transaction_id, subtxn_id, deadline, use_global_release_path,
            release_mode)))) {
      // This re-usable transaction was a blocker for some other transaction. Consume it to
      // prevent re-use so in order to avoid false deadlock issues.
      transaction_provider_.ConsumePlainTxn();
    }
    return Status::OK();
  }

  Result<docdb::TxnBlockedTableLockRequests> DoReleaseObjectLocks(
      const TransactionId& txn_id, std::optional<SubTransactionId> subtxn_id,
      CoarseTimePoint deadline, bool use_global_release_path,
      GlobalObjectLocksReleaseMode release_mode) {
    auto& wait_state = ash::WaitStateInfo::CurrentWaitState();
    VLOG_WITH_PREFIX_AND_FUNC(1)
        << "Requesting release of " << (use_global_release_path ? "global" : "local")
        << " locks for txn " << txn_id << " subtxn_id " << AsString(subtxn_id)
        << " ash_meta: " << (wait_state ? wait_state->metadata().ToString() : "n/a");
    if (!use_global_release_path) {
      // The shared memory fastpath can only drop all locks of the session, so it must not be used
      // when releasing locks of a single subtxn (ROLLBACK TO SAVEPOINT).
      if (!subtxn_id && FLAGS_enable_object_lock_fastpath && object_lock_shared_state_) {
        ParentProcessGuard g;
        if ((*object_lock_shared_state_)->TServerUnlockAll()) {
          return docdb::TxnBlockedTableLockRequests::kFalse;
        }
      }
      return ts_lock_manager()->ReleaseObjectLocks(
          ReleaseRequestFor<tserver::ReleaseObjectLockRequestPB>(
              instance_uuid(), txn_id, subtxn_id),
          deadline);
    }
    auto release_req = std::make_shared<master::ReleaseObjectLocksGlobalRequestPB>(
        ReleaseRequestFor<master::ReleaseObjectLocksGlobalRequestPB>(
            instance_uuid(), txn_id, subtxn_id, lease_epoch_, context_.clock.get()));
    if (release_mode == GlobalObjectLocksReleaseMode::kSync) {
      release_req->set_wait_for_completion(true);
    }
    ReleaseWithRetriesGlobal(client_, ts_lock_manager(), txn_id, subtxn_id, release_req);
    return docdb::TxnBlockedTableLockRequests::kTrue;
  }

  UsedReadTimeApplier MakeUsedReadTimeApplier(
      const SetupSessionResult& result, const LWPgPerformRequestPB& req) {
    if (queue_) {
      return ExpectReadTime(result, req);
    }
    auto* read_point = result.session_data.session->read_point();
    if (result.kind != PgClientSessionKind::kPlain ||
        result.session_data.transaction ||
        (read_point && read_point->GetReadTime()) ||
        HybridTime::FromPB(req.write_time())) {
      // For index backfill, req.write_time carries the backfill write time
      // which is later patched to also become the read time in async_rpc.cc
      // Any read time saved to read point history from current state is not
      // useful, so disabling the read time applier here.
      return {};
    }

    plain_session_used_read_time_.pending_update = true;
    auto& used_read_time = plain_session_used_read_time_.value;
    return BuildUsedReadTimeApplier(
        SharedField(SharedSessionFromThis(), &used_read_time), RenewSignature(used_read_time));
  }

  // When the tablets pick the read time of the read point, the next request that uses the session
  // waits for it. A transaction takes the read time itself, but the next request has to wait too.
  UsedReadTimeApplier ExpectReadTime(
      const SetupSessionResult& result, const PgPerformRequestMsg& req) {
    const auto& txn = result.session_data.transaction;
    if (result.kind != PgClientSessionKind::kPlain ||
        read_time_serial_no_ == kInvalidReadTimeSerialNo ||
        result.session_data.session->read_point()->GetReadTime() ||
        (txn && txn->isolation() == IsolationLevel::SERIALIZABLE_ISOLATION) ||
        HybridTime::FromPB(req.write_time())) {
      return {};
    }
    pending_read_time_.emplace(queue_->worker());
    return [pending = *pending_read_time_, has_txn = txn != nullptr](
               client::TabletReadTime&& read_time) {
      pending.Set(has_txn ? client::TabletReadTime{} : std::move(read_time));
    };
  }

  // A transaction without global object locks takes local DML locks whatever the value of
  // ysql_yb_enable_global_object_locking_infra (#36572), which can also change while it runs. So
  // locks are released based on this alone.
  [[nodiscard]] bool IsObjectLockingEnabled() const {
    return ts_lock_manager() != nullptr && FLAGS_enable_object_locking_for_table_locks;
  }

  Result<TransactionMetadata> NextObjectLockingTxnMeta(
      TransactionFullLocality locality, CoarseTimePoint deadline) {
    return transaction_provider_.NextTxnMetaForPlain(locality, deadline);
  }

  TransactionFullLocality GetTargetTransactionLocality(const PgPerformRequestPB& request) const {
    return GetTargetTransactionLocality(
        request.options(), request.ops() | std::views::transform(GetOpTablespaceOid()));
  }

  TransactionFullLocality GetTargetTransactionLocality(const LWPgPerformRequestPB& request) const {
    return GetTargetTransactionLocality(
        request.options(), request.ops() | std::views::transform(GetOpTablespaceOid()));
  }

  TransactionFullLocality GetTargetTransactionLocality(
      const PgAcquireObjectLockRequestMsg& request) const {
    return GetTargetTransactionLocality(
        request.options(), std::views::single(request.lock_oid().tablespace_oid()));
  }

  template <class OptionsPB>
  TransactionFullLocality GetTargetTransactionLocality(
      const OptionsPB& options, std::ranges::range auto&& tablespace_oids) const {
    if (PREDICT_FALSE(FLAGS_TEST_force_initial_region_local)) {
      return TransactionFullLocality::RegionLocal();
    }

    if (context_.transaction_manager_provider().TablespaceLocalTransactionsPossible() &&
        (FLAGS_use_tablespace_based_transaction_placement || options.force_tablespace_locality())) {
      if (auto oid = options.force_tablespace_locality_oid()) {
        return TransactionFullLocality::TablespaceLocal(oid);
      }
      return CalculateTablespaceBasedLocality(std::move(tablespace_oids));
    }

    return CalculateRegionBasedLocality(std::move(tablespace_oids), options.is_all_region_local());
  }

  TransactionFullLocality CalculateRegionBasedLocality(
      std::ranges::range auto&& tablespace_oids, bool is_all_region_local) const {
    // TODO: is_all_region_local() handles exactly two cases that tablespace oid check does not:
    // 1. until upgrade is finalized (enable_tablespace_based_transaction_placement autoflag on
    //    master), tablespace oid check does not work, so it is needed to avoid global latencies
    //    during the upgrade. This is only for upgrades from before 2025.1.2/2025.2.0.
    // 2. if auto_create_local_transaction_tables is OFF (not default), and transaction tables
    //    are manually created, tablespace oid will not be mapped to a transaction table, and
    //    TablespaceIsRegionLocal() returns false. But this case is not really supported, aside
    //    from use setting up some unit tests.
    // Once these are no longer of concern, is_all_region_local and corresponding code in
    // pggate/pg can be removed.
    if (!FLAGS_TEST_perform_ignore_pg_is_region_local && is_all_region_local) {
      return TransactionFullLocality::RegionLocal();
    }
    // Similar to above, but for the case of table-level locks when tablespace oid locality
    // calculations are not yet possible, we always return region-local, since requests from
    // table-level lock acquisition never have the old is_all_region_local field set.
    if (!context_.transaction_manager_provider().TablespaceLocalTransactionsPossible()) {
      return TransactionFullLocality::RegionLocal();
    }
    auto& transaction_manager = context_.transaction_manager_provider();
    bool all_region_local = transaction_manager.RegionLocalTransactionsPossible();
    for (PgTablespaceOid oid : tablespace_oids) {
      all_region_local = all_region_local && transaction_manager.TablespaceIsRegionLocal(oid);
    }
    return all_region_local
        ? TransactionFullLocality::RegionLocal() : TransactionFullLocality::Global();
  }

  TransactionFullLocality CalculateTablespaceBasedLocality(
      std::ranges::range auto&& tablespace_oids) const {
    auto& transaction_manager = context_.transaction_manager_provider();
    PgTablespaceOid tablespace_oid = kInvalidOid;
    for (PgTablespaceOid oid : tablespace_oids) {
      if (tablespace_oid == kInvalidOid ||
          transaction_manager.TablespaceContainsTablespace(oid, tablespace_oid)) {
        tablespace_oid = oid;
      } else if (!transaction_manager.TablespaceContainsTablespace(tablespace_oid, oid)) {
        return TransactionFullLocality::Global();
      }
    }
    return tablespace_oid == kInvalidOid
        ? TransactionFullLocality::Global()
        : TransactionFullLocality::TablespaceLocal(tablespace_oid);
  }

  std::shared_ptr<PgClientSession> SharedSessionFromThis() const {
    return shared_this_.lock();
  }

  // Get stamp for this session's work: the connected database and the given origination time.
  // Unset for template1 backends, whose database is never recorded, and when pggate sent no
  // origination time (initdb).
  OriginationInfo MakeOriginationInfo(uint64_t origination_ht) const {
    const auto database_oid = database_oid_.load(std::memory_order_acquire);
    if (!origination_ht || database_oid == kInvalidOid) {
      return {};
    }
    return {.database_oid = database_oid, .origination_ht = HybridTime(origination_ht)};
  }

  void StampTransaction(client::YBTransaction& txn, uint64_t origination_ht) const {
    if (auto origination_info = MakeOriginationInfo(origination_ht); origination_info.IsSet()) {
      txn.SetOriginationInfo(origination_info);
    }
    txn.SetYsqlLeaseEpoch(YsqlLeaseEpochToStamp());
  }

  // The lease epoch this session stamps its work with, 0 for none.  Lease epoch floors, and so the
  // checks on the stamp, only exist with object locking.
  uint64_t YsqlLeaseEpochToStamp() const {
    return IsObjectLockingEnabled() ? lease_epoch_ : 0;
  }

  // Refuses to send this session's work once the YSQL lease epoch the session was created under
  // is no longer this TServer's live lease epoch.  Such a session is about to be killed, but that
  // can lag; meanwhile master may have granted conflicting DDL locks, whose holders would not see
  // this session's work.  The TServers serving the work check its stamp too (see
  // YsqlLeaseStampPB), since the lease can be lost after this check passes.
  Status CheckYsqlLease() const {
    if (!FLAGS_ysql_lease_reject_stale_ops || !IsObjectLockingEnabled()) {
      return Status::OK();
    }
    // Fails only when there is no YSQL lease at all: on master, and with the lease disabled.
    auto lease_info = context_.tablet_server.GetYSQLLeaseInfo();
    if (!lease_info.ok()) {
      return Status::OK();
    }
    if (!lease_info->IsLiveNow() || lease_info->lease_epoch != lease_epoch_) {
      return STATUS_EC_FORMAT(
          IllegalState, TabletServerError(TabletServerErrorPB::INVALID_YSQL_LEASE),
          "PG session was created under YSQL lease epoch $0, but this tablet server's YSQL "
          "lease $1",
          lease_epoch_,
          lease_info->IsLiveNow() ? Format("epoch is now $0", lease_info->lease_epoch)
                                  : std::string("is not live"));
    }
    return Status::OK();
  }

  template <class Req>
  static void StampSequenceOp(client::YBPgsqlWriteOp& op, const Req& req) {
    // Sequence operations carry their own database, so they can be stamped even before the session
    // records the connected database.
    if (req.origination_ht()) {
      op.SetOriginationInfo(
          {.database_oid = narrow_cast<PgOid>(req.db_oid()),
           .origination_ht = HybridTime(req.origination_ht())});
    }
  }

  // Records the backend's database from the request if not yet recorded.  Returns the recorded
  // database, or nullopt while it is unknown (template1 backends stay unrecorded).
  template <class OptionsPB>
  std::optional<PgOid> EnsureSessionDatabase(const OptionsPB& options) {
    if (const auto recorded = database_oid_.load(std::memory_order_relaxed);
        recorded != kInvalidOid) {
      return recorded;
    }
    const auto database_oid = options.connected_database_oid();
    if (database_oid == kInvalidOid || database_oid == kTemplate1Oid) {
      return std::nullopt;
    }
    // Release: lock-free GetDbHistoryRetentionPin acquires this before attributing a pin HT.
    database_oid_.store(database_oid, std::memory_order_release);
    return database_oid;
  }

  Status MoveSessionToDatabaseCgroup(PgOid database_oid) {
#ifdef __linux__
    if (context_.cgroup_manager && FLAGS_enable_qos) {
      auto& cgroup = VERIFY_RESULT_REF(context_.cgroup_manager->CgroupForDb(database_oid));
      RETURN_NOT_OK(cgroup.MoveCurrentThreadToGroup());
      // Register the name of the "postgres" system database for cgroup metrics.
      // User databases get their names registered by the tablet manager when
      // tablets open; the postgres database has no tablets, so we hardcode it.
      if (database_oid == kPgPostgresDbOid &&
          !context_.cgroup_manager->IsDbNameKnown(database_oid)) {
        context_.cgroup_manager->RegisterDbName(database_oid, "postgres");
      }
    }
#endif
    return Status::OK();
  }

  ClientProvider MakeClientProvider() {
    return ClientProvider{SharedField(SharedSessionFromThis(), &client_)};
  }

  client::YBClient& client_;
  const PgClientSessionContext& context_;
  const std::weak_ptr<PgClientSession> shared_this_;
  const uint64_t id_;
  const pid_t pid_;
  const uint64_t lease_epoch_;
  const tserver::TSLocalLockManagerPtr ts_lock_manager_;
  const std::optional<docdb::ObjectLockSharedStateHolder> object_lock_shared_state_;
  TransactionProvider transaction_provider_;
  std::mutex big_shared_mem_mutex_;
  std::atomic<CoarseTimePoint> last_big_shared_memory_access_;
  SharedMemorySegmentHandle big_shared_mem_handle_ GUARDED_BY(big_shared_mem_mutex_);
  bool big_shared_mem_expiration_task_scheduled_ GUARDED_BY(big_shared_mem_mutex_) = false;
  rpc::ScheduledTaskTracker big_shared_mem_expiration_task_;
  // Shared exchange queries, which use the session shared memory until destroyed.
  OperationCounter shared_exchange_queries_{Format("Session $0: ", id_)};

  std::array<SessionData, kPgClientSessionKindMapSize> sessions_;
  uint64_t txn_serial_no_ = 0;
  uint64_t read_time_serial_no_ = 0;
  ReadPointHistory read_point_history_;
  std::optional<uint64_t> saved_priority_;
  TransactionMetadata ddl_txn_metadata_;
  PendingUsedReadTime plain_session_used_read_time_;

  // Set when the session belongs to a worker, see pg_session_worker.h. The fields after it are used
  // only then, by the request that has the turn.
  PgSessionQueue* queue_ = nullptr;
  // Whether Postgres has begun the transaction txn_serial_no_ and not ended it.
  bool transaction_open_ = false;
  // Why that transaction has failed, see TakeTurn.
  Status transaction_error_;
  // Read points that exist. The session holds one of them, read_time_serial_no_. The others that
  // have a read time are in read_point_history_.
  std::unordered_set<uint64_t> read_points_;
  // Set while the first request of the current read point picks its read time.
  std::optional<PgSessionEvent<client::TabletReadTime>> pending_read_time_;

  simple_spinlock pending_data_mutex_;
  std::vector<WriteBuffer> pending_data_ GUARDED_BY(pending_data_mutex_);

  std::atomic<bool> plain_session_has_exclusive_object_locks_{false};
  VectorIndexQueryPtr vector_index_query_data_;

  // Written once under the session lock; read lock-free by the heartbeat pin path.
  std::atomic<PgOid> database_oid_{kInvalidOid};
  // Whether a Perform has moved this session's thread into the database's cgroup; see DoPerform.
  // Only accessed under the session lock.
  bool moved_to_database_cgroup_ = false;

  // This session's claim on its database while a connection start's prefetch runs. Held here
  // rather than by the request that took it, so the gaps between that prefetch's requests do
  // not read as an idle database. Three things end it: the request that completes the prefetch,
  // the next request that is not part of one, which DoPerform resets it on, and the session.
  //
  // The pointer is only touched under the session lock, but the token it names is not: the
  // setter releases it from FlushDone with the lock already dropped. That is one thread; a
  // second arrives only where parallel workers run a connection start of their own, which
  // needs preload_rel_cache, since they share their leader's session and so this slot.
  // FillToken::Release carries both.
  PgResponseCache::FillTokenPtr prefetch_fill_token_;

  std::optional<SubTransactionId> subtxn_with_session_object_locks_;

  std::atomic<uint64_t> history_retention_pin_read_time_{0};
  // Points into PgSessionSharedHeader when session shared memory is active; null otherwise.
  std::atomic<uint64_t>* oldest_read_point_serial_no_ = nullptr;
  // Last SHMEM serial applied into history_retention_pin_read_time_.
  std::atomic<uint64_t> applied_oldest_read_point_serial_no_{0};

  std::optional<RobustLendGuard<docdb::ObjectLockSharedState>> object_lock_lend_guard_;
};

PgClientSession::PgClientSession(
    SharedThisSource shared_this_source, rpc::Scheduler& scheduler,
    TransactionBuilder&& transaction_builder, client::YBClient& client,
    std::reference_wrapper<const PgClientSessionContext> context,
    uint64_t id, pid_t pid, uint64_t lease_epoch,
    tserver::TSLocalLockManagerPtr ts_local_lock_manager,
    std::optional<docdb::ObjectLockSharedStateHolder> object_lock_shared_state)
    : impl_(new Impl(
          std::move(transaction_builder), {std::move(shared_this_source), this}, client, context,
          id, pid, lease_epoch, std::move(ts_local_lock_manager),
          std::move(object_lock_shared_state), scheduler)) {}

PgClientSession::~PgClientSession() = default;

uint64_t PgClientSession::id() const {
  return impl_->id();
}

pid_t PgClientSession::pid() const {
  return impl_->pid();
}

PgOid PgClientSession::TEST_database_oid() const {
  return impl_->TEST_database_oid();
}

void PgClientSession::SetupSharedData(const SharedDataDescriptor& descriptor) {
  impl_->SetupSharedData(descriptor);
}

void PgClientSession::Perform(
    PgPerformRequestMsg& req, PgPerformResponseMsg& resp, rpc::RpcContext&& context,
    const PgTablesQueryResult& tables) {
  impl_->Perform(req, resp, std::move(context), tables);
}

void PgClientSession::ProcessSharedRequest(
    size_t size, SharedExchange* exchange,
    const RequestProcessingPreconditionWaiter& precondition_waiter) {
  impl_->ProcessSharedRequest(size, exchange, precondition_waiter);
}

void PgClientSession::SetQueue(PgSessionQueue& queue) {
  impl_->SetQueue(queue);
}

void PgClientSession::RunPerform(
    PgPerformRequestMsg& req, PgPerformResponseMsg& resp, rpc::RpcContext&& context) {
  impl_->RunPerform(req, resp, std::move(context));
}

void PgClientSession::RunAcquireObjectLock(
    const PgAcquireObjectLockRequestMsg& req, PgAcquireObjectLockResponseMsg* resp,
    rpc::RpcContext&& context) {
  impl_->RunAcquireObjectLock(req, resp, std::move(context));
}

void PgClientSession::RunFinishTransaction(
    const PgFinishTransactionRequestPB& req, PgFinishTransactionResponsePB* resp,
    rpc::RpcContext&& context) {
  impl_->RunFinishTransaction(req, resp, std::move(context));
}

PgSessionAwaitable<Result<PgSessionTurn>> PgClientSession::StartRequest(
    const PgPerformOptionsPB& options, CoarseTimePoint deadline, ash::WaitStateInfoPtr wait_state,
    TracePtr trace) {
  return impl_->StartRequest(
      options.session_step(), options, deadline, std::move(wait_state), std::move(trace));
}

PgSessionAwaitable<Result<PgSessionTurn>> PgClientSession::StartRollback(
    const PgPerformOptionsPB& options, CoarseTimePoint deadline, ash::WaitStateInfoPtr wait_state,
    TracePtr trace) {
  return impl_->StartRollback(options, deadline, std::move(wait_state), std::move(trace));
}

PgSessionAwaitable<Result<PgSessionTurn>> PgClientSession::StartRequest(
    const PgSessionStepPB& step, CoarseTimePoint deadline, ash::WaitStateInfoPtr wait_state,
    TracePtr trace) {
  return impl_->StartRequest(
      step, PgPerformOptionsPB::default_instance(), deadline, std::move(wait_state),
      std::move(trace));
}

PgSessionAwaitable<Result<PgSessionTurn>> PgClientSession::StartRequest(
    const LWPgPerformOptionsPB& options, CoarseTimePoint deadline, ash::WaitStateInfoPtr wait_state,
    TracePtr trace) {
  return impl_->StartRequest(
      options.session_step(), options, deadline, std::move(wait_state), std::move(trace));
}

void PgClientSession::RunSharedRequest(size_t size, SharedExchange* exchange) {
  impl_->RunSharedRequest(size, exchange);
}

size_t PgClientSession::SaveData(const RefCntBuffer& buffer, WriteBuffer&& sidecars) {
  return impl_->SaveData(buffer, std::move(sidecars));
}

PgClientSessionDbHistoryRetentionPin PgClientSession::GetDbHistoryRetentionPin() const {
  return impl_->GetDbHistoryRetentionPin();
}

bool PgClientSession::ClearNonPublishedOldestReadPointSerial() {
  return impl_->ClearNonPublishedOldestReadPointSerial();
}

void PgClientSession::ClearReadTimePin() {
  impl_->ClearReadTimePin();
}

void PgClientSession::RefreshHistoryRetentionPinFromSharedMemory() {
  impl_->RefreshHistoryRetentionPinFromSharedMemory();
}

std::pair<uint64_t, std::byte*> PgClientSession::ObtainBigSharedMemorySegment(size_t size) {
  return impl_->ObtainBigSharedMemorySegment(size);
}

void PgClientSession::StartShutdown(bool pg_service_shutting_down) {
  return impl_->StartShutdown(pg_service_shutting_down);
}

bool PgClientSession::ReadyToShutdown() const {
  return impl_->ReadyToShutdown();
}

void PgClientSession::CompleteShutdown() {
  impl_->CompleteShutdown();
}

Result<ReadHybridTime> PgClientSession::GetTxnSnapshotReadTime(
    const PgPerformOptionsPB& options, CoarseTimePoint deadline) {
  return impl_->GetTxnSnapshotReadTime(options, deadline);
}

Status PgClientSession::SetTxnSnapshotReadTime(
    const PgPerformOptionsPB& options, CoarseTimePoint deadline) {
  return impl_->SetTxnSnapshotReadTime(options, deadline);
}

#define PG_CLIENT_SESSION_METHOD_DEFINE_IMPL(ret, params, args, prefix, method) \
  ret PgClientSession::method( \
      const YB_PG_CLIENT_METHOD_ARG(prefix, method, Request)& req, \
      YB_PG_CLIENT_METHOD_ARG(prefix, method, Response)* resp, \
      BOOST_PP_REMOVE_PARENS params) { \
        return impl_->method(req, resp, BOOST_PP_REMOVE_PARENS args); \
      }

#define PG_CLIENT_SESSION_METHOD_DEFINE(r, data_tuple, method) \
  PG_CLIENT_SESSION_METHOD_DEFINE_IMPL( \
      BOOST_PP_TUPLE_ELEM(4, 0, data_tuple), (BOOST_PP_TUPLE_ELEM(4, 1, data_tuple)), \
      (BOOST_PP_TUPLE_ELEM(4, 2, data_tuple)), BOOST_PP_TUPLE_ELEM(4, 3, data_tuple), method)

BOOST_PP_SEQ_FOR_EACH(
    PG_CLIENT_SESSION_METHOD_DEFINE, (Status, (rpc::RpcContext* context), (context), BOOST_PP_NIL),
    PG_CLIENT_SESSION_METHODS);
BOOST_PP_SEQ_FOR_EACH(
    PG_CLIENT_SESSION_METHOD_DEFINE, (Status, (rpc::RpcContext* context), (context), (LW)),
    PG_CLIENT_SESSION_LW_METHODS);
BOOST_PP_SEQ_FOR_EACH(
    PG_CLIENT_SESSION_METHOD_DEFINE,
    (void, (rpc::RpcContext&& context, PgSessionGuard& guard), (std::move(context), guard),
     BOOST_PP_NIL),
    PG_CLIENT_SESSION_ASYNC_METHODS);
BOOST_PP_SEQ_FOR_EACH(
    PG_CLIENT_SESSION_METHOD_DEFINE,
    (void, (rpc::RpcContext&& context, PgSessionGuard& guard), (std::move(context), guard), (LW)),
    PG_CLIENT_SESSION_ASYNC_LW_METHODS);

void PreparePgTablesQuery(
    const LWPgPerformRequestPB& req, boost::container::small_vector_base<TableId>& table_ids) {
  for (const auto& op : req.ops()) {
    AddIfMissing(table_ids, op.has_read() ? op.read().table_id() : op.write().table_id());
  }
  if (PREDICT_FALSE(FLAGS_TEST_request_unknown_tables_during_perform)) {
    table_ids.insert(
        table_ids.end(),
        { GetPgsqlTableId(kPgInvalidOid, 0), GetPgsqlTableId(kPgInvalidOid, 1),
          GetPgsqlTableId(kPgInvalidOid, 2) });
  }
}

PgClientSessionMetrics::PgClientSessionMetrics(MetricEntity* metric_entity)
    : exchange_response_size(METRIC_pg_client_exchange_response_size.Instantiate(metric_entity)),
      vector_index_fetch_us(METRIC_vector_index_fetch_us.Instantiate(metric_entity)),
      vector_index_collect_us(METRIC_vector_index_collect_us.Instantiate(metric_entity)),
      vector_index_reduce_us(METRIC_vector_index_reduce_us.Instantiate(metric_entity)),
      vector_index_partitions_queried(
          METRIC_vector_index_partitions_queried.Instantiate(metric_entity)) {
}

}  // namespace yb::tserver
