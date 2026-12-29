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

#include "yb/tablet/tablet.h"

#include <algorithm>
#include <deque>
#include <tuple>
#include <utility>

#include <boost/container/static_vector.hpp>

#include "yb/client/client.h"
#include "yb/client/meta_data_cache.h"
#include "yb/client/session.h"
#include "yb/client/table.h"
#include "yb/client/transaction.h"
#include "yb/client/yb_op.h"

#include "yb/common/pgsql_error.h"
#include "yb/common/ql_type.h"
#include "yb/common/ql_value.h"
#include "yb/common/schema.h"
#include "yb/common/schema_pbutil.h"
#include "yb/common/transaction.h"
#include "yb/common/transaction_error.h"

#include "yb/consensus/consensus.messages.h"
#include "yb/consensus/log.h"
#include "yb/consensus/log_anchor_registry.h"

#include "yb/docdb/compaction_file_filter.h"
#include "yb/docdb/conflict_resolution.h"
#include "yb/docdb/consensus_frontier.h"
#include "yb/docdb/cql_operation.h"
#include "yb/docdb/doc_read_context.h"
#include "yb/docdb/doc_rowwise_iterator.h"
#include "yb/docdb/doc_vector_index.h"
#include "yb/docdb/doc_write_batch.h"
#include "yb/docdb/docdb.h"
#include "yb/docdb/docdb_compaction_filter_intents.h"
#include "yb/docdb/docdb_debug.h"
#include "yb/docdb/docdb_rocksdb_util.h"
#include "yb/docdb/docdb_statistics.h"
#include "yb/docdb/docdb_util.h"
#include "yb/docdb/properties_collector/sst_stats_aggregator.h"
#include "yb/docdb/properties_collector/sst_stats_collector.h"
#include "yb/docdb/properties_collector/sst_stats_metrics.h"
#include "yb/docdb/pgsql_operation.h"
#include "yb/docdb/ql_rocksdb_storage.h"
#include "yb/docdb/redis_operation.h"
#include "yb/docdb/rocksdb_writer.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/key_bytes.h"
#include "yb/dockv/key_entry_value.h"
#include "yb/dockv/partition.h"
#include "yb/dockv/value.h"
#include "yb/dockv/value_type.h"

#include "yb/gutil/casts.h"
#include "yb/gutil/endian.h"

#include "yb/rocksdb/db/db_impl.h"
#include "yb/rocksdb/db/memtable.h"
#include "yb/rocksdb/utilities/checkpoint.h"

#include "yb/rocksutil/yb_rocksdb.h"

#include "yb/qlexpr/index_column.h"
#include "yb/qlexpr/ql_rowblock.h"

#include "yb/rpc/thread_pool.h"

#include "yb/server/auto_flags_manager_base.h"
#include "yb/server/hybrid_clock.h"

#include "yb/tablet/operations/change_metadata_operation.h"
#include "yb/tablet/operations/operation.h"
#include "yb/tablet/operations/snapshot_operation.h"
#include "yb/tablet/operations/split_operation.h"
#include "yb/tablet/operations/truncate_operation.h"
#include "yb/tablet/operations/write_operation.h"
#include "yb/tablet/read_result.h"
#include "yb/tablet/snapshot_coordinator.h"
#include "yb/tablet/tablet_bootstrap_if.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_metrics.h"
#include "yb/tablet/tablet_retention_policy.h"
#include "yb/tablet/tablet_snapshots.h"
#include "yb/tablet/tablet_vector_indexes.h"
#include "yb/tablet/transaction_coordinator.h"
#include "yb/tablet/transaction_participant.h"
#include "yb/tablet/write_query.h"

#include "yb/tserver/tserver_error.h"
#include "yb/tserver/ysql_advisory_lock_table.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/debug-util.h"
#include "yb/util/debug/long_operation_tracker.h"
#include "yb/util/debug/trace_event.h"
#include "yb/util/file_util.h"
#include "yb/util/flag_validators.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/math_util.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/metrics.h"
#include "yb/util/net/net_util.h"
#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/stopwatch.h"
#include "yb/util/sync_point.h"
#include "yb/util/trace.h"
#include "yb/util/yb_partition.h"
#include "yb/util/yb_pg_errcodes.h"

#include "yb/yql/pggate/util/pg_doc_data.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

DEPRECATE_FLAG(bool, tablet_do_dup_key_checks, "02_2024");

DEFINE_UNKNOWN_bool(tablet_do_compaction_cleanup_for_intents, true,
            "Whether to clean up intents for aborted transactions in compaction.");

DEPRECATE_FLAG(int32, tablet_bloom_block_size, "06_2023");
DEPRECATE_FLAG(double, tablet_bloom_target_fp_rate, "06_2023");

METRIC_DEFINE_entity(tablet);

DEPRECATE_FLAG(int32, tablet_rocksdb_ops_quiet_down_timeout_ms, "04_2023");

DEFINE_UNKNOWN_int32(intents_flush_max_delay_ms, 2000,
    "Max time to wait for regular db to flush during flush of intents. "
    "After this time flush of regular db will be forced.");

DEFINE_RUNTIME_int32(vector_index_num_raft_ops_to_force_flush, 10000,
    "When the oldest unflushed Raft operation of a vector index is more than this many operations "
    "behind the log tail, the index is flushed. Bounds both the WAL a vector index retains and the "
    "entries tablet bootstrap replays into it. Entries inserted by backfill do not count.");

DEFINE_UNKNOWN_int32(num_raft_ops_to_force_idle_intents_db_to_flush, 1000,
    "When writes to intents RocksDB are stopped and the number of Raft operations after "
    "the last write to the intents RocksDB "
    "is greater than this value, the intents RocksDB would be requested to flush.");

DEFINE_RUNTIME_uint64(intents_db_wal_size_mb_to_force_flush, 1024,
    "When the WAL retained for the oldest unflushed write of the intents RocksDB is larger than "
    "this many MB, the intents RocksDB is requested to flush. 0 disables it.");

DEFINE_RUNTIME_bool(delete_intents_sst_files, true,
    "Delete whole intents .SST files when possible.");

DEFINE_RUNTIME_uint64(backfill_index_write_batch_size, 128,
    "The batch size for backfilling the index.");
TAG_FLAG(backfill_index_write_batch_size, advanced);

DEFINE_RUNTIME_int32(backfill_index_rate_rows_per_sec, 0,
    "Rate of at which the indexed table's entries are populated into the index table during index "
    "backfill. This is a per-tablet flag, i.e. a tserver responsible for "
    "multiple tablets could be processing more than this.");
TAG_FLAG(backfill_index_rate_rows_per_sec, advanced);

DEFINE_RUNTIME_uint64(verify_index_read_batch_size, 128, "The batch size for reading the index.");
TAG_FLAG(verify_index_read_batch_size, advanced);

DEFINE_RUNTIME_int32(verify_index_rate_rows_per_sec, 0,
    "Rate of at which the indexed table's entries are read during index consistency checks."
    "This is a per-tablet flag, i.e. a tserver responsible for multiple tablets could be "
    "processing more than this.");
TAG_FLAG(verify_index_rate_rows_per_sec, advanced);

DEFINE_RUNTIME_uint64(online_schema_change_backfill_rows_per_chunk, 10000000,
    "How many source rows one online schema change backfill chunk RPC copies before returning to "
    "the master. The master persists the chunk's resume key and refreshes progress on every "
    "response, and applies an operator cancel between chunks, so this bounds how much work a crash "
    "repeats, how stale pg_yb_online_schema_change's counters can be, and how long a cancel takes "
    "to be honored -- against one master sys_catalog write and one new postgres backend per chunk. "
    "The chunk is also bounded by the RPC deadline, which at the default usually ends it first. "
    "Rounded up to a whole prefetch page (yb_fetch_row_limit), since the chunk only stops between "
    "pages. 0 leaves the chunk bounded only by the RPC deadline.");
TAG_FLAG(online_schema_change_backfill_rows_per_chunk, advanced);

DEFINE_RUNTIME_int32(backfill_index_timeout_grace_margin_ms, -1,
             "The time we give the backfill process to wrap up the current set "
             "of writes and return successfully the RPC with the information about "
             "how far we have processed the rows.");
TAG_FLAG(backfill_index_timeout_grace_margin_ms, advanced);

DEFINE_RUNTIME_bool(backfill_index_check_snapshot_too_old, true,
    "Whether an index backfill's read of the indexed table registers its fixed read time with the "
    "retention policy, failing with SnapshotTooOld if the tablet's history cutoff has already "
    "advanced past that read time.  Without the check, such a read can silently return "
    "garbage-collected state and produce an incorrect index.");
TAG_FLAG(backfill_index_check_snapshot_too_old, advanced);

DEFINE_RUNTIME_bool(yql_allow_compatible_schema_versions, true,
            "Allow YCQL requests to be accepted even if they originate from a client who is ahead "
            "of the server's schema, but is determined to be compatible with the current version.");
TAG_FLAG(yql_allow_compatible_schema_versions, advanced);

DEFINE_RUNTIME_bool(dump_metrics_to_trace, false,
    "Whether to dump changed metrics in tracing.");

DEFINE_RUNTIME_bool(ysql_analyze_dump_metrics, true,
    "Whether to return changed metrics for YSQL queries in RPC response.");

DEFINE_RUNTIME_bool(cleanup_intents_sst_files, true,
    "Cleanup intents files that are no more relevant to any running transaction.");

DEFINE_UNKNOWN_int32(ysql_transaction_abort_timeout_ms, 15 * 60 * 1000,  // 15 minutes
    "Max amount of time we can wait for active transactions to abort on a tablet "
    "after DDL (eg. DROP TABLE) is executed. This deadline is same as "
    "unresponsive_ts_rpc_timeout_ms");

DEFINE_test_flag(bool, fail_tier_target_db_update, false,
    "Fail the regular DB's target_path_id update in SetTierMigrationTarget, after the target is "
    "persisted.");

DEFINE_test_flag(int32, backfill_sabotage_frequency, 0,
    "If set to value greater than 0, every nth row will be corrupted in the backfill process "
    "to create an inconsistency between the index and the indexed tables where n is the "
    "input parameter given.");

DEFINE_test_flag(int32, backfill_drop_frequency, 0,
    "If set to value greater than 0, every nth row will be dropped in the backfill process "
    "to create an inconsistency between the index and the indexed tables where n is the "
    "input parameter given.");

DEFINE_NON_RUNTIME_bool(tablet_enable_ttl_file_filter, false,
    "Enables compaction to directly delete files that have expired based on TTL, "
    "rather than removing them via the normal compaction process.");

DEFINE_RUNTIME_bool(enable_schema_packing_gc, true,
    "Whether schema packing GC is enabled.");

DEFINE_RUNTIME_bool(batch_tablet_metrics_update, true,
    "Batch update of rocksdb and tablet metrics to once per request rather than "
    "updating immediately.");

DEFINE_test_flag(int32, slowdown_backfill_by_ms, 0,
    "If set > 0, slows down the backfill process by this amount.");

DEFINE_test_flag(uint64, backfill_paging_size, 0,
    "If set > 0, returns early after processing this number of rows.");

DEFINE_test_flag(bool, skip_write_stop_check_in_should_apply_write, false,
    "When true, ShouldApplyWrite() does not check AreWritesStopped(). "
    "Used to verify that the AreWritesStopped() check is necessary. See #30728.");

DEFINE_test_flag(bool, tablet_verify_flushed_frontier_after_modifying, false,
    "After modifying the flushed frontier in RocksDB, verify that the restored value "
    "of it is as expected. Used for testing.");

DEFINE_test_flag(bool, docdb_log_write_batches, false,
                 "Dump write batches being written to RocksDB");

DEFINE_test_flag(string, file_to_dump_docdb_writes, "",
    "Dump write batches being written to RocksDB to a file");

DEFINE_NON_RUNTIME_bool(export_intentdb_metrics, true,
    "Dump intentsdb statistics to prometheus metrics");

DEFINE_test_flag(bool, pause_before_full_compaction, false,
    "Pause before triggering full compaction.");

DEFINE_test_flag(bool, disable_adding_user_frontier_to_sst, false,
    "Prevents adding the UserFrontier to SST file in order to mimic older files.");

DEFINE_test_flag(bool, skip_post_split_compaction, false,
    "Skip processing post split compaction.");

DEFINE_test_flag(uint64, sleep_before_hybrid_time_filter_compaction_ms, 0,
    "Sleep at the start of the compaction of the hybrid time filtered files.");

DEFINE_RUNTIME_uint64(post_split_compaction_input_size_threshold_bytes, 256_MB,
    "Max size of a files to be compacted within one iteration. "
    "Set to 0 to compact all files at once during post split compaction.");

DEFINE_test_flag(bool, pause_before_getting_safe_time, false,
    "Pause before doing Tablet::DoGetSafeTime");

DEFINE_RUNTIME_bool(tablet_exclusive_post_split_compaction, false,
    "Enables exclusive mode for post-split compaction for a tablet: all scheduled and "
    "unscheduled compactions are run before post-split compaction and no other compaction "
    "will get scheduled during post-split compaction.");

DEFINE_RUNTIME_bool(compact_hybrid_time_filtered_files, true,
    "Whether to compact the regular DB files that a restore to a time or a clone as of a time "
    "leaves behind a hybrid time filter. Until a compaction drops the entries the filter hides, a "
    "lookup of a key with a hidden version steps over them.");

DEFINE_RUNTIME_bool(tablet_exclusive_full_compaction, false,
    "Enables exclusive mode for any non-post-split full compaction for a tablet: all "
    "scheduled and unscheduled compactions are run before the full compaction and no other "
    "compactions will get scheduled during a full compaction.");

DEFINE_RUNTIME_bool(tablet_split_use_middle_user_key, true,
    "Consider only user keys while determining middle key for tablet split");

DEFINE_RUNTIME_bool(use_cross_split_key_detection_algorithm, true,
    "If true, detect split keys so each child tablet holds roughly the same amount of SST data. "
    "If false, 2-way splits use an approximate middle key, and N-way splits evenly divide hash "
    "space (hash-partitioned tables only).");
TAG_FLAG(use_cross_split_key_detection_algorithm, advanced);

DECLARE_uint32(cdcsdk_retention_barrier_no_revision_interval_secs);

DEFINE_RUNTIME_bool(ycql_rocksdb_use_delta_encoding, true,
    "Whether to use delta encoding to compress keys inside data blocks for YCQL.");
TAG_FLAG(ycql_rocksdb_use_delta_encoding, hidden);

DEFINE_RUNTIME_bool(ysql_rocksdb_use_delta_encoding, true,
    "Whether to use delta encoding to compress keys inside data blocks for YSQL.");
TAG_FLAG(ysql_rocksdb_use_delta_encoding, hidden);

DEFINE_RUNTIME_string(ycql_regular_tablets_data_block_key_value_encoding, "three_shared_parts",
    "YCQL: Key-value encoding to use for regular data blocks in RocksDB. Possible options: "
    "shared_prefix, three_shared_parts");
TAG_FLAG(ycql_regular_tablets_data_block_key_value_encoding, hidden);
DEFINE_validator(ycql_regular_tablets_data_block_key_value_encoding,
    FLAG_OK_VALIDATOR(yb::docdb::GetConfiguredKeyValueEncodingFormat(_value)));

DEFINE_RUNTIME_string(ysql_regular_tablets_data_block_key_value_encoding, "shared_prefix",
    "YSQL: Key-value encoding to use for regular data blocks in RocksDB. Possible options: "
    "shared_prefix, three_shared_parts");
TAG_FLAG(ysql_regular_tablets_data_block_key_value_encoding, hidden);
DEFINE_validator(ysql_regular_tablets_data_block_key_value_encoding,
    FLAG_OK_VALIDATOR(yb::docdb::GetConfiguredKeyValueEncodingFormat(_value)));


// FLAGS_TEST_disable_getting_user_frontier_from_mem_table is used in conjunction with
// FLAGS_TEST_disable_adding_user_frontier_to_sst.  Two flags are needed for the case in which
// we're writing a mixture of SST files with and without UserFrontiers, to ensure that we're
// not attempting to read the UserFrontier from the MemTable in either case.
DEFINE_test_flag(bool, disable_getting_user_frontier_from_mem_table, false,
    "Prevents checking the MemTable for a UserFrontier for test cases where we are "
    "generating SST files without UserFrontiers.");

DEFINE_test_flag(bool, disable_adding_last_compaction_to_tablet_metadata, false,
    "Prevents adding the last full compaction time to tablet metadata upon "
    "full compaction completion.");

DEFINE_test_flag(uint64, inject_sleep_before_applying_write_batch_ms, 0,
    "Sleep before applying write batches");

DEFINE_test_flag(uint64, inject_sleep_before_applying_intents_ms, 0,
    "Sleep before applying intents to docdb after transaction commit");

DEFINE_test_flag(double, inject_delay_before_external_intents_write_probability, 0.0,
    "Probability of injecting a random delay between an external write batch's regular db "
    "write and its intents db write in ApplyKeyValueRowOperations. Each firing sleeps for a "
    "duration drawn uniformly from [0, TEST_inject_delay_before_external_intents_write_max_ms]. "
    "Widens the otherwise sub-millisecond window in which a regular db flush can force-advance "
    "the intents db flushed frontier past not-yet-written external intents (see "
    "advance_intents_flushed_op_id_to_match_regular).");

DEFINE_test_flag(uint64, inject_delay_before_external_intents_write_max_ms, 100,
    "Upper bound in milliseconds of the random delay injected when "
    "TEST_inject_delay_before_external_intents_write_probability fires.");

DEFINE_test_flag(bool, skip_remove_intent, false,
    "If true, remove intent will be skipped");

DEFINE_test_flag(bool, simulate_load_txn_for_cdc, false,
    "If true GetMinStartHTRunningTxnsForCDCProducer returns kInvalid");

DEFINE_RUNTIME_bool(advance_intents_flushed_op_id_to_match_regular, true,
    "If true, the flushed op id of intents db may be updated to match that of "
    "regular db during flushing regular db memtable. Implicitly disabled for a "
    "tablet once it has applied an external (xCluster target) write batch, until "
    "the next tserver restart.");

DEFINE_RUNTIME_bool(advance_deactivated_vector_index_flushed_op_id, true,
    "If true, the flushed op id of a deactivated vector index, e.g. one dropped while a snapshot "
    "schedule retains it, is advanced to that of the regular db after a regular db flush.");
TAG_FLAG(advance_deactivated_vector_index_flushed_op_id, advanced);

DEFINE_RUNTIME_bool(vector_index_include_into_post_split_compaction, true,
    "Whether to include vector indexes into tablet's post split compaction");
TAG_FLAG(vector_index_include_into_post_split_compaction, hidden);

DEFINE_RUNTIME_bool(vector_index_require_parent_data_compacted_before_split, true,
    "Whether to require co-hosted vector indexes to complete post-split compaction before allowing "
    "further tablet splits. When set to false, the vector index post-split compaction state is "
    "ignored, so tablets may be split (and load balancer moves re-enabled) without waiting for "
    "potentially long-running vector index post-split compactions to finish. The vector index "
    "post-split compaction itself is not affected by this flag and is still scheduled based on "
    "the value of vector_index_include_into_post_split_compaction flag (true by default).");
TAG_FLAG(vector_index_require_parent_data_compacted_before_split, advanced);

DEFINE_RUNTIME_uint64(cdc_min_sec_to_retain_intent, 8 * 3600,
    "Minimum number of seconds for which intent SST files of tablets under CDCSDK replication are "
    "retained when cdc_enable_time_based_intent_retention is true. Intent SST files are not "
    "deleted until their maximum hybrid time is at least this many seconds old. This flag is not "
    "applicable when cdc_enable_time_based_intent_retention is false.");

DEFINE_RUNTIME_AUTO_bool(enable_transaction_metadata_update, kLocalPersisted, false, true,
    "Allow transaction metadata update records to be written to intentsdb.");

DECLARE_bool(cdc_immediate_transaction_cleanup);
DECLARE_bool(cdc_enable_time_based_intent_retention);
DECLARE_bool(consistent_restore);
DECLARE_bool(enable_tiered_storage);
DECLARE_bool(docdb_enable_sst_stats_collector);
DECLARE_bool(flush_rocksdb_on_shutdown);
DECLARE_bool(TEST_invalidate_last_change_metadata_op);
DECLARE_int32(client_read_write_timeout_ms);
DECLARE_int32(rocksdb_level0_stop_writes_trigger);
DECLARE_int32(rocksdb_level0_slowdown_writes_trigger);
DECLARE_int64(apply_intents_task_injected_delay_ms);
DECLARE_int64(db_block_size_bytes);
DECLARE_int64(rocksdb_compact_flush_rate_limit_bytes_per_sec);
DECLARE_uint64(cdc_intent_retention_ms);
DECLARE_uint64(rocksdb_max_file_size_for_compaction);
DECLARE_string(regular_tablets_data_block_key_value_encoding);

using namespace std::placeholders;

using std::shared_ptr;
using std::string;
using std::unordered_set;
using std::vector;
using std::unique_ptr;
using namespace std::literals;  // NOLINT
using namespace yb::size_literals;

using rocksdb::SequenceNumber;

namespace yb::tablet {

bool TEST_fail_on_seq_scan_with_vector_indexes = false;


using client::YBSession;
using client::YBTablePtr;

using dockv::DocKey;
using dockv::KeyEntryTypeAsChar;
using docdb::DocRowwiseIterator;
using docdb::TableInfoProvider;
using dockv::SubDocKey;
using docdb::StorageDbType;
using qlexpr::IndexInfo;
using qlexpr::QLTableRow;

const std::hash<std::string> hash_for_data_root_dir;

// Returns true if the given transaction ids are sorted when compared in encoded string notation.
bool IsSortedAscendingEncoded(
    const std::pair<TransactionId, SubtxnSet>& id1,
    const std::pair<TransactionId, SubtxnSet>& id2) {
  return id1.first.ToString() <= id2.first.ToString();
}

////////////////////////////////////////////////////////////
// Tablet
////////////////////////////////////////////////////////////

class ActiveCompactionToken {
 public:
  explicit ActiveCompactionToken(std::atomic<size_t>& counter) : counter_(counter) {
    ++counter;
  }

  ~ActiveCompactionToken() {
    --counter_;
  }

  ActiveCompactionToken(const ActiveCompactionToken&) = delete;
  void operator=(const ActiveCompactionToken&) = delete;

 private:
  std::atomic<size_t>& counter_;
};

namespace {

// The file filter of a tablet whose metadata holds a CDC table garbage collection bound, none on
// any other. Checks the bound first, since the DocDB factory gets the retention directive of the
// tablet on each compaction pick.
class CdcTableGcFileFilterFactory : public rocksdb::CompactionFileFilterFactory {
 public:
  CdcTableGcFileFilterFactory(
      RaftGroupMetadataPtr metadata,
      std::shared_ptr<rocksdb::CompactionFileFilterFactory> docdb_factory)
      : metadata_(std::move(metadata)), docdb_factory_(std::move(docdb_factory)) {}

  std::unique_ptr<rocksdb::CompactionFileFilter> CreateCompactionFileFilter(
      const std::vector<rocksdb::FileMetaData*>& inputs) override {
    if (!metadata_->cdc_table_gc_bound().is_valid()) {
      return nullptr;
    }
    return docdb_factory_->CreateCompactionFileFilter(inputs);
  }

  const char* Name() const override { return "CdcTableGcFileFilterFactory"; }

 private:
  const RaftGroupMetadataPtr metadata_;
  const std::shared_ptr<rocksdb::CompactionFileFilterFactory> docdb_factory_;
};

class MetricsScope {
 public:
  MetricsScope(TabletMetrics& global_metrics, rocksdb::Statistics& regulardb_statistics,
               rocksdb::Statistics& intentsdb_statistics) :
      MetricsScope(
          global_metrics, regulardb_statistics, intentsdb_statistics,
          FLAGS_batch_tablet_metrics_update) { }

  ~MetricsScope() {
    if (!IsBatchedMetricsUpdate()) {
      return;
    }

    if (FLAGS_dump_metrics_to_trace) {
      TraceScopedMetrics();
    }

    scoped_tablet_metrics_.MergeAndClear(&global_metrics_);
    scoped_docdb_statistics_.MergeAndClear(&regulardb_statistics_, &intentsdb_statistics_);
  }

  docdb::DocDBStatistics* statistics() {
    return statistics_;
  }

  TabletMetrics* metrics() {
    return &metrics_;
  }

 protected:
  static thread_local docdb::DocDBStatistics scoped_docdb_statistics_;
  static thread_local ScopedTabletMetrics scoped_tablet_metrics_;

  bool IsBatchedMetricsUpdate() {
    return statistics_ != nullptr;
  }

 private:
  MetricsScope(TabletMetrics& global_metrics, rocksdb::Statistics& regulardb_statistics,
               rocksdb::Statistics& intentsdb_statistics, bool batch_metrics_update) :
      global_metrics_(global_metrics), regulardb_statistics_(regulardb_statistics),
      intentsdb_statistics_(intentsdb_statistics),
      statistics_(batch_metrics_update ? &scoped_docdb_statistics_ : nullptr),
      metrics_(batch_metrics_update ? scoped_tablet_metrics_ : global_metrics_) { }

  void TraceScopedMetrics() {
    std::stringstream ss;
    ss << "Metric changes:\n";
    size_t changes = scoped_docdb_statistics_.Dump(&ss);
    changes += scoped_tablet_metrics_.Dump(&ss);
    if (changes > 0) {
      TRACE(ss.str());
    }
  }

  TabletMetrics& global_metrics_;
  rocksdb::Statistics& regulardb_statistics_;
  rocksdb::Statistics& intentsdb_statistics_;

  docdb::DocDBStatistics* statistics_;
  TabletMetrics& metrics_;
};

class YSQLMetricsScope : public MetricsScope {
 public:
  YSQLMetricsScope(TabletMetrics& global_metrics, rocksdb::Statistics& regulardb_statistics,
                   rocksdb::Statistics& intentsdb_statistics,
                   PgsqlMetricsCaptureType metrics_capture, PgsqlResponseMsg& pgsql_response):
      MetricsScope(global_metrics, regulardb_statistics, intentsdb_statistics),
      metrics_capture_(metrics_capture), pgsql_response_(pgsql_response) { }

  ~YSQLMetricsScope() {
    if (!IsBatchedMetricsUpdate()) {
      return;
    }

    if (FLAGS_ysql_analyze_dump_metrics &&
        metrics_capture_ != PgsqlMetricsCaptureType::PGSQL_METRICS_CAPTURE_NONE) {
      scoped_tablet_metrics_.CopyToPgsqlResponse(&pgsql_response_, metrics_capture_);
      scoped_docdb_statistics_.CopyToPgsqlResponse(&pgsql_response_, metrics_capture_);
    }
  }

 private:
  PgsqlMetricsCaptureType metrics_capture_;
  PgsqlResponseMsg& pgsql_response_;
};

thread_local docdb::DocDBStatistics MetricsScope::scoped_docdb_statistics_;
thread_local ScopedTabletMetrics MetricsScope::scoped_tablet_metrics_;

std::string MakeTabletLogPrefix(
    const TabletId& tablet_id, const std::string& log_prefix_suffix) {
  return Format("T $0$1: ", tablet_id, log_prefix_suffix);
}

// When write is caused by transaction apply, we have 2 hybrid times.
// log_ht - apply raft operation hybrid time.
// commit_ht - transaction commit hybrid time.
// So frontiers should cover range of those times.
// log_ht is invalid for an apply resumed from a state written by a version that did not store it,
// and HybridTime::kInvalid would be the largest one, so their frontiers cover commit_ht only.
void InitFrontiers(
    OpId op_id, HybridTime log_ht, HybridTime commit_ht, docdb::ConsensusFrontiers& frontiers) {
  set_op_id(op_id, &frontiers);
  HybridTime min_ht = log_ht ? log_ht : commit_ht;
  HybridTime max_ht = min_ht;
  if (commit_ht) {
    min_ht = std::min(min_ht, commit_ht);
    max_ht = std::max(max_ht, commit_ht);
  }
  frontiers.Smallest().set_hybrid_time(min_ht);
  frontiers.Largest().set_hybrid_time(max_ht);
}

void InitFrontiers(const TransactionApplyData& data, docdb::ConsensusFrontiers& frontiers) {
  InitFrontiers(data.op_id, data.log_ht, data.commit_ht, frontiers);
}

void InitFrontiers(const RemoveIntentsData& data, docdb::ConsensusFrontiers& frontiers) {
  InitFrontiers(data.op_id, data.log_ht, HybridTime::kInvalid, frontiers);
}

storage::UserFrontierPtr GetMutableMemTableFrontierFromDb(
    rocksdb::DB* db, storage::UpdateUserValueType type,
    rocksdb::IncludeMemTableWithoutEntries include_without_entries) {
  if (FLAGS_TEST_disable_getting_user_frontier_from_mem_table) {
    return nullptr;
  }
  return db->GetMutableMemTableFrontier(type, include_without_entries);
}


// Returns how many live SST files are numbered below file_number, and how many of those are being
// compacted. Files numbered below post_split_compaction_file_number_upper_bound are inherited from
// the parent tablet.
std::pair<size_t, size_t> CountLiveFilesBelow(rocksdb::DB& db, uint64_t file_number) {
  size_t num_files = 0;
  size_t num_being_compacted = 0;
  for (const auto& file : db.GetLiveFilesMetaData()) {
    if (file.name_id < file_number) {
      ++num_files;
      num_being_compacted += file.being_compacted;
    }
  }
  return {num_files, num_being_compacted};
}

} // namespace

class Tablet::RocksDbListener : public rocksdb::EventListener {
 public:
  RocksDbListener(Tablet& tablet, const std::string& log_prefix)
      : tablet_(tablet), log_prefix_(log_prefix) {}

  void OnFlushScheduled(rocksdb::DB*, const storage::UserFrontier* largest_frontier) override {
    // WalState starts the WAL fsync if needed, so the flush filter usually finds the memtables
    // durable on the first attempt.
    if (largest_frontier) {
      tablet_.tablet_context_->WalState(
          down_cast<const docdb::ConsensusFrontier&>(*largest_frontier).op_id());
    }
  }

  void OnFlushCompleted(rocksdb::DB*, const rocksdb::FlushJobInfo&) override {
    if (auto* participant = tablet_.transaction_participant()) {
      VLOG_WITH_PREFIX_AND_FUNC(2)
          << "RocksDB flush completed, triggering cleanup of recently applied transactions";
      auto status = participant->ProcessRecentlyAppliedTransactions();
      // Best-effort cleanup; a failure is not fatal. Suppress the expected ShutdownInProgress (a
      // full shutdown stops the scoped-op counter); the rarer TryAgain during restore/truncate
      // still warns to aid investigation.
      LOG_IF_WITH_PREFIX_AND_FUNC(WARNING, !status.ok() && !status.IsShutdownInProgress())
          << "Failed to clean up recently applied transactions: " << status;
    }
  }

 protected:
  const std::string& LogPrefix() const {
    return log_prefix_;
  }

  Tablet& tablet_;
  const std::string log_prefix_;
};

class Tablet::RegularRocksDbListener : public Tablet::RocksDbListener {
 public:
  RegularRocksDbListener(Tablet& tablet, const std::string& log_prefix)
      : RocksDbListener(tablet, log_prefix) {}

  void OnCompactionCompleted(rocksdb::DB* db, const rocksdb::CompactionJobInfo& ci) override {
    if (const auto sst_stats = tablet_.sst_stats()) {
      sst_stats->OnCompactionCompleted(ci);
    }

    auto& metadata = *CHECK_NOTNULL(tablet_.metadata());
    const auto file_number_upper_bound =
        metadata.post_split_compaction_file_number_upper_bound().value_or(0);
    if (ci.is_full_compaction) {
      if (PREDICT_TRUE(!FLAGS_TEST_disable_adding_last_compaction_to_tablet_metadata)) {
        metadata.set_last_full_compaction_time(tablet_.clock()->Now().ToUint64());
      }
      metadata.OnPostSplitCompactionDone();
      ERROR_NOT_OK(metadata.Flush(), log_prefix_);
    } else if (!metadata.rocksdb_parent_data_compacted() && file_number_upper_bound > 0) {
      // Without a bound (unset or 0), files inherited from the parent tablet can't be told apart,
      // so only a full compaction marks the parent data as compacted.
      const auto [num_inherited, num_being_compacted] =
          CountLiveFilesBelow(*db, file_number_upper_bound);
      if (num_inherited == 0) {
        // Any compaction can remove the last file inherited from the parent tablet, including a
        // background one that picked those files before the post-split compaction. A no-op
        // post-split compaction is not enough: another compaction may still hold those files.
        if (metadata.OnPostSplitCompactionDone()) {
          ERROR_NOT_OK(metadata.Flush(), log_prefix_);
        }
      } else if (ci.is_no_op_compaction &&
                 ci.compaction_reason == rocksdb::CompactionReason::kPostSplitCompaction) {
        LOG_WITH_PREFIX(INFO) << "Post-split compaction found no more files to pick while "
                              << num_inherited << " files inherited from the parent tablet remain ("
                              << num_being_compacted << " being compacted); parent data will be "
                              << "marked as compacted once they are removed";
      }
    }

    if (FLAGS_enable_schema_packing_gc) {
      OldSchemaGC();
    }

    if (tablet_.hybrid_time_filter_compaction_retry_.exchange(false) &&
        !tablet_.IsShutdownRequested()) {
      tablet_.TriggerHybridTimeFilterCompactionIfNeeded();
    }
  }

  void OnFlushCompleted(rocksdb::DB* db, const rocksdb::FlushJobInfo& flush_job_info) override {
    RocksDbListener::OnFlushCompleted(db, flush_job_info);
    if (const auto sst_stats = tablet_.sst_stats()) {
      sst_stats->OnFlushCompleted(flush_job_info);
    }
    auto status = tablet_.MayModifyIntentsDbFlushedOpId();
    // Best-effort; not fatal. As above, suppress ShutdownInProgress and let TryAgain warn.
    LOG_IF_WITH_PREFIX_AND_FUNC(WARNING, !status.ok() && !status.IsShutdownInProgress())
        << "Failed to update intents db flushed op id: " << status;
    status = tablet_.MayAdvanceDeactivatedVectorIndexesFlushedOpId();
    LOG_IF_WITH_PREFIX_AND_FUNC(WARNING, !status.ok() && !status.IsShutdownInProgress())
        << "Failed to advance deactivated vector indexes flushed op id: " << status;
  }

 private:
  void OldSchemaGC() {
    docdb::CotableSchemaVersionMap table_id_to_min_schema_version;
    {
      auto scoped_read_operation = tablet_.CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
      if (!scoped_read_operation.ok()) {
        VLOG_WITH_PREFIX_AND_FUNC(4) << "Skip";
        return;
      }

      // Collect min schema version from all DB entries. I.e. stored in memory and flushed to disk.
      FillMinSchemaVersion(tablet_.regular_db_.get(), &table_id_to_min_schema_version);
      FillMinSchemaVersion(tablet_.intents_db_.get(), &table_id_to_min_schema_version);
      tablet_.vector_indexes().FillMinSchemaVersion(&table_id_to_min_schema_version);
    }

    FillMinXClusterSchemaVersion(&table_id_to_min_schema_version);
    ERROR_NOT_OK(tablet_.metadata()->OldSchemaGC(table_id_to_min_schema_version), log_prefix_);

    if (VLOG_IS_ON(2)) {
      VLOG_WITH_PREFIX_AND_FUNC(2) << AsString(table_id_to_min_schema_version);
      if (tablet_.regular_db_) {
        for (const auto& file : tablet_.regular_db_->GetLiveFilesMetaData()) {
          VLOG_WITH_PREFIX_AND_FUNC(2)
              << "file: " << file.name_id << ", smallest: "
              << AsString(file.smallest.user_frontier);
        }
      }
    }
  }

  // Checks XCluster config to determine the min schema version at which to expect rows.
  void FillMinXClusterSchemaVersion(
      docdb::CotableSchemaVersionMap* table_id_to_min_schema_version) {
    if (nullptr == tablet_.get_min_xcluster_schema_version_) {
      return;
    }

    auto& min_schema_versions = *table_id_to_min_schema_version;
    auto primary_table_id = tablet_.metadata()->table_id();
    if(!tablet_.metadata()->colocated()) {
      auto schema_version = tablet_.get_min_xcluster_schema_version_(primary_table_id,
          kColocationIdNotSet);
      VLOG_WITH_PREFIX_AND_FUNC(4) <<
          Format("MinNonXClusterSchemaVersion, MinXClusterSchemaVersion for $0:$1,$2",
              primary_table_id, min_schema_versions[Uuid::Nil()], schema_version);
      if (schema_version < min_schema_versions[Uuid::Nil()]) {
        min_schema_versions[Uuid::Nil()] = schema_version;
      }
      return;
    }

    // We only need to handle colocated tables that have been created. Upcoming colocated tables are
    // not included in this list, but that is fine since they are skipped by compaction.
    auto colocated_tables = tablet_.metadata()->GetAllColocatedTablesWithColocationId();
    for(auto& [table_id, schema_version] : min_schema_versions) {
      ColocationId colocation_id = colocated_tables[table_id.ToHexString()];
      auto xcluster_min_schema_version = tablet_.get_min_xcluster_schema_version_(primary_table_id,
          colocation_id);
      VLOG_WITH_PREFIX_AND_FUNC(4) << Format(
          "MinNonXClusterSchemaVersion, MinXClusterSchemaVersion for $0,$1:$2,$3", primary_table_id,
          colocation_id, min_schema_versions[table_id], xcluster_min_schema_version);
      if (xcluster_min_schema_version < min_schema_versions[table_id]) {
        min_schema_versions[table_id] = xcluster_min_schema_version;
      }
    }
  }

  void FillMinSchemaVersion(
      rocksdb::DB* db, docdb::CotableSchemaVersionMap* table_id_to_min_schema_version) {
    if (!db) {
      return;
    }
    {
      auto smallest = db->GetInMemoryFrontier(storage::UpdateUserValueType::kSmallest);
      if (smallest) {
        down_cast<docdb::ConsensusFrontier&>(*smallest).MakeExternalSchemaVersionsAtMost(
            table_id_to_min_schema_version);
      }
    }
    for (const auto& file : db->GetLiveFilesMetaData()) {
      if (!file.smallest.user_frontier) {
        continue;
      }
      auto& smallest = down_cast<docdb::ConsensusFrontier&>(*file.smallest.user_frontier);
      smallest.MakeExternalSchemaVersionsAtMost(table_id_to_min_schema_version);
    }
  }
};

Tablet::Tablet(const TabletInitData& data)
    : key_schema_(std::make_unique<Schema>(data.metadata->schema()->CreateKeyProjection())),
      metadata_(data.metadata),
      table_type_(data.metadata->table_type()),
      log_anchor_registry_(data.log_anchor_registry),
      mem_tracker_(MemTracker::FindOrCreateTracker(
          Format("tablet-$0", tablet_id()), /* metric_name */ "PerTablet", data.parent_mem_tracker,
              AddToParent::kTrue, CreateMetrics::kFalse)),
      parent_block_based_table_mem_tracker_(data.parent_block_based_table_mem_tracker),
      parent_block_based_table_builder_mem_tracker_(
          data.parent_block_based_table_builder_mem_tracker),
      clock_(data.clock),
      mvcc_(
          MakeTabletLogPrefix(data.metadata->raft_group_id(), data.log_prefix_suffix), data.clock),
      tablet_options_(data.tablet_options),
      mutable_tablet_options_(data.mutable_tablet_options),
      pending_op_counter_blocking_rocksdb_shutdown_start_(Format(
          "T $0 Read/write operations blocking start of RocksDB shutdown",
          metadata_->raft_group_id())),
      pending_op_counter_not_blocking_rocksdb_shutdown_start_(Format(
          "T $0 Read/write operations not blocking start of RocksDB shutdown",
          metadata_->raft_group_id())),
      write_ops_being_submitted_counter_("Tablet schema"),
      client_future_(data.client_future),
      transaction_manager_provider_(data.transaction_manager_provider),
      metadata_cache_(data.metadata_cache),
      local_tablet_filter_(data.local_tablet_filter),
      log_prefix_suffix_(data.log_prefix_suffix),
      tablet_context_(DCHECK_NOTNULL(data.tablet_context)),
      is_sys_catalog_(data.is_sys_catalog),
      txns_enabled_(data.txns_enabled),
      is_transactional_table_(data.metadata->schema()->table_properties().is_transactional()),
      allowed_history_cutoff_provider_(data.allowed_history_cutoff_provider),
      retention_policy_(std::make_shared<TabletRetentionPolicy>(
          clock_, [this](const auto&) { return AllowedHistoryCutoff(); }, metadata_.get(),
          data.is_transactional_xcluster_target_provider)),
      full_compaction_pool_(data.full_compaction_pool),
      tier_migration_hooks_(std::move(data.tier_migration_hooks)),
      admin_triggered_compaction_pool_(data.admin_triggered_compaction_pool),
      ts_post_split_compaction_added_(std::move(data.post_split_compaction_added)),
      get_min_xcluster_schema_version_(std::move(data.get_min_xcluster_schema_version)),
      schedule_tablet_metadata_validation_(
          std::move(data.schedule_tablet_metadata_validation)) {
  CHECK(schema()->has_column_ids());
  LOG_WITH_PREFIX(INFO) << "Schema version for " << metadata_->table_name() << " is "
                        << metadata_->primary_table_schema_version();

  if (data.metric_registry) {
    // TODO(KUDU-745): table_id is apparently not set in the metadata.
    auto table_info = metadata_->primary_table_info();
    table_metrics_entity_ = table_info->CreateMetricEntity(data.metric_registry);
    metric_mem_tracker_ = MemTracker::CreateTracker(
        "Metrics", mem_tracker_, AddToParent::kTrue, CreateMetrics::kFalse);
    tablet_metrics_entity_ = METRIC_ENTITY_tablet.Instantiate(
        data.metric_registry, tablet_id(), table_info->CreateMetricAttributeMap(),
        metric_mem_tracker_);
    // If we are creating a KV table create the metrics callback.
    regulardb_statistics_ =
        rocksdb::CreateDBStatistics(table_metrics_entity_, tablet_metrics_entity_);
    intentsdb_statistics_ =
        (FLAGS_export_intentdb_metrics
             ? rocksdb::CreateDBStatistics(table_metrics_entity_, tablet_metrics_entity_, true)
             : rocksdb::CreateDBStatistics(nullptr, nullptr, true));

    metrics_.reset(CreateTabletMetrics(table_metrics_entity_, tablet_metrics_entity_).release());

    mem_tracker_->SetMetricEntity(tablet_metrics_entity_);
  }

  auto table_info = metadata_->primary_table_info();
  bool has_index = !table_info->index_map->empty();
  if (is_transactional_table_) {
    server::HybridClock::EnableClockSkewControl();
  }
  if (txns_enabled_ &&
      data.transaction_participant_context &&
      (is_sys_catalog_ || is_transactional_table_)) {
    transaction_participant_ = std::make_unique<TransactionParticipant>(
        data.transaction_participant_context, this, DCHECK_NOTNULL(tablet_metrics_entity_),
        data.parent_mem_tracker);
    if (data.waiting_txn_registry) {
      auto wq_token =
          DCHECK_NOTNULL(data.wait_queue_pool)->NewToken(ThreadPool::ExecutionMode::SERIAL);
#ifdef __linux__
      if (data.wait_queue_cgroup) {
        wq_token->SetTaskCgroup(data.wait_queue_cgroup);
      }
#endif
      transaction_participant_->SetWaitQueue(std::make_unique<docdb::WaitQueue>(
          transaction_participant_.get(), metadata_->fs_manager()->uuid(),
          data.waiting_txn_registry, client_future_, clock(),
          DCHECK_NOTNULL(tablet_metrics_entity_), std::move(wq_token), data.messenger));
    }
    // Created here rather than when the tablet peer is initialized, so the intents DB flush filter
    // can post regular DB flushes during bootstrap as well.
    cleanup_intent_files_token_ =
        DCHECK_NOTNULL(data.intent_cleanup_pool)->NewToken(ThreadPool::ExecutionMode::SERIAL);
  }

  LOG_IF(FATAL, has_index && !metadata_cache_)
      << "Metadata cache is missing when indexes are present";

  if (data.transaction_coordinator_context &&
      table_info->table_type == TableType::TRANSACTION_STATUS_TABLE_TYPE) {
    transaction_coordinator_ = std::make_unique<TransactionCoordinator>(
        metadata_->fs_manager()->uuid(),
        data.transaction_coordinator_context,
        metrics_.get(),
        DCHECK_NOTNULL(tablet_metrics_entity_));
  }

  snapshots_ = std::make_unique<TabletSnapshots>(this);
  vector_indexes_ = std::make_unique<TabletVectorIndexes>(
      this,
      data.vector_index_thread_pool_provider,
      data.vector_index_compaction_token_provider,
      data.vector_index_block_cache,
      data.metric_registry);

  snapshot_coordinator_ = data.snapshot_coordinator;

  if (metadata_->tablet_data_state() == TabletDataState::TABLET_DATA_SPLIT_COMPLETED) {
    SplitDone();
  }
  auto restoration_hybrid_time = metadata_->restoration_hybrid_time();
  if (restoration_hybrid_time && transaction_participant_) {
    transaction_participant_->IgnoreAllTransactionsStartedBefore(restoration_hybrid_time);
  }
  SyncRestoringOperationFilter(ResetSplit::kFalse);

  if (is_sys_catalog_) {
    auto_flags_manager_ = data.auto_flags_manager;
  }
}

Tablet::~Tablet() {
  if (StartShutdown(DisableFlushOnShutdown::kFalse, AbortOps::kFalse)) {
    CompleteShutdown();
  } else {
    auto state = state_;
    if (state != kShutdown) {
      LOG_WITH_PREFIX(DFATAL) << "Destroying Tablet that did not complete shutdown: " << state;
      // Still try to complete shutdown in release builds.
      CompleteShutdown();
    }
  }
  if (regulardb_block_based_table_mem_tracker_) {
    regulardb_block_based_table_mem_tracker_->UnregisterFromParent();
  }
  if (regulardb_block_based_table_builder_mem_tracker_) {
    regulardb_block_based_table_builder_mem_tracker_->UnregisterFromParent();
  }
  if (intentsdb_block_based_table_mem_tracker_) {
    intentsdb_block_based_table_mem_tracker_->UnregisterFromParent();
  }
  if (intentsdb_block_based_table_builder_mem_tracker_) {
    intentsdb_block_based_table_builder_mem_tracker_->UnregisterFromParent();
  }
  if (metric_mem_tracker_) {
    metric_mem_tracker_->UnregisterFromParent();
  }
  mem_tracker_->UnregisterFromParent();
}

Status Tablet::Open() {
  TRACE_EVENT0("tablet", "Tablet::Open");
  std::lock_guard lock(component_lock_);
  CHECK_EQ(state_, kInitialized) << "already open";
  CHECK(schema()->has_column_ids());

  switch (table_type_) {
    case TableType::PGSQL_TABLE_TYPE: FALLTHROUGH_INTENDED;
    case TableType::YQL_TABLE_TYPE: FALLTHROUGH_INTENDED;
    case TableType::REDIS_TABLE_TYPE:
      RETURN_NOT_OK(OpenKeyValueTablet());
      state_ = kBootstrapping;
      return Status::OK();
    case TableType::TRANSACTION_STATUS_TABLE_TYPE:
      state_ = kBootstrapping;
      return Status::OK();
  }
  FATAL_INVALID_ENUM_VALUE(TableType, table_type_);

  return Status::OK();
}

Status Tablet::CreateTabletDirectories(const string& db_dir, FsManager* fs) {
  LOG_WITH_PREFIX(INFO) << "Creating RocksDB database in dir " << db_dir;

  // Create the directory table-uuid first.
  RETURN_NOT_OK_PREPEND(fs->CreateDirIfMissingAndSync(DirName(db_dir)),
                        Format("Failed to create RocksDB table directory $0", DirName(db_dir)));

  RETURN_NOT_OK_PREPEND(fs->CreateDirIfMissingAndSync(db_dir),
                        Format("Failed to create RocksDB tablet directory $0", db_dir));

  RETURN_NOT_OK_PREPEND(
      fs->CreateDirIfMissingAndSync(docdb::GetStorageDir(db_dir, docdb::kIntentsDirName)),
      Format("Failed to create RocksDB tablet intents directory $0", db_dir));

  RETURN_NOT_OK(snapshots_->CreateDirectories(db_dir, fs));

  return Status::OK();
}

client::YBMetaDataCache* Tablet::YBMetaDataCache() {
  return metadata_cache_;
}

void Tablet::ResetYBMetaDataCache() {
  if (metadata_cache_) {
    metadata_cache_->Reset();
  }
}

template <class F>
auto MakeMemTableFlushFilterFactory(const F& f) {
  // Trick to get type of mem_table_flush_filter_factory field.
  using MemTableFlushFilterFactoryType =
      typename decltype(static_cast<rocksdb::Options*>(nullptr)
                            ->mem_table_flush_filter_factory)::element_type;
  return std::make_shared<MemTableFlushFilterFactoryType>(f);
}

template <class F>
auto MakeExcludeFromCompactionFunction(const F& f) {
  return std::make_shared<rocksdb::CompactionFileExcluder>(f);
}

namespace {

// Largest op index whose rows are all flushed. The flushed frontier alone could overstate it: a
// single apply op id may span both a flushed and an unflushed batch of a large transaction. So it
// is clamped to one below the smallest op id that is still only in memory.
int64_t LargestFlushedOpIndex(const storage::FrontierInfo& frontiers) {
  int64_t result = std::numeric_limits<int64_t>::min();
  if (frontiers.flushed) {
    result = down_cast<const docdb::ConsensusFrontier&>(*frontiers.flushed).op_id().index;
  }
  if (frontiers.in_memory.smallest) {
    result = std::min(result, down_cast<const docdb::ConsensusFrontier&>(
        *frontiers.in_memory.smallest).op_id().index - 1);
  }
  return result;
}

} // namespace

struct Tablet::IntentsDbFlushFilterState {
  VectorIndexList vector_indexes;
  boost::container::small_vector<int64_t, 4> largest_flushed_index;
  boost::container::small_vector<rocksdb::FlushAbility, 4> flush_ability;

  void AddLargestFlushedIndex(const storage::FrontierInfo& frontiers) {
    largest_flushed_index.push_back(LargestFlushedOpIndex(frontiers));
  }

  bool HasNewData(int64_t memtable_op_index) const {
    for (size_t idx = 0; idx != flush_ability.size(); ++idx) {
      if (flush_ability[idx] != rocksdb::FlushAbility::kNoNewData &&
          !Flushed(idx, memtable_op_index)) {
        return true;
      }
    }
    return false;
  }

  bool Flushed(size_t idx, int64_t memtable_op_index) const {
    return !largest_flushed_index.empty() && largest_flushed_index[idx] >= memtable_op_index;
  }

  bool NeedFlush(size_t idx, int64_t memtable_op_index) {
    if (flush_ability[idx] != rocksdb::FlushAbility::kHasNewData) {
      return false;
    }
    return !Flushed(idx, memtable_op_index);
  }

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(vector_indexes, largest_flushed_index, flush_ability);
  }
};

bool Tablet::WalAllowsPersist(const OpId& op_id, const char* what) {
  auto state = tablet_context_->WalState(op_id);
  switch (state) {
    case log::WalEntryState::kAppended:
      // A power loss could drop the ops from the WAL while their data is persisted.
      return false;
    case log::WalEntryState::kSyncFailed:
      // Waiting could block flushes, including the shutdown one, for as long as fsync keeps
      // failing, so risk the power loss case instead.
      YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 10)
          << "Flushing " << what << " with ops not fsynced in log, op id: " << op_id;
      return true;
    case log::WalEntryState::kDurable:
      return true;
  }
  FATAL_INVALID_ENUM_VALUE(log::WalEntryState, state);
}

Result<bool> Tablet::RegularDbFlushFilter(const rocksdb::MemTable& memtable) {
  auto frontiers = memtable.Frontiers();
  if (frontiers) {
    const auto& op_id = down_cast<const docdb::ConsensusFrontier&>(frontiers->Largest()).op_id();
    // Otherwise bootstrap after a power loss could fail with "WAL files missing".
    // A skipped flush is retried after the fsync.
    return WalAllowsPersist(op_id, "memtable");
  }

  // It is correct to not have frontiers when memtable is empty
  if (memtable.IsEmpty()) {
    return true;
  }

  // This is a degenerate case that should ideally never occur. An empty memtable got into the
  // list of immutable memtables. We say it is OK to flush it and move on.
  static const char* error_msg =
      "A memtable with no frontiers set found when deciding what memtables to "
      "flush! This should not happen.";
  LOG_WITH_PREFIX(DFATAL) << error_msg;
  return STATUS(IllegalState, error_msg);
}

void Tablet::WaitWalDurable(const OpId& op_id) {
  BusyWait(
      make_lw_function([this, &op_id] { return WalAllowsPersist(op_id, "vector index"); }),
      Format("$0op $1 to become durable in log", LogPrefix(), op_id),
      /* poll_interval= */ 1ms, /* warn_after= */ 10s, /* max_poll_interval= */ 100ms);
}

Result<bool> Tablet::IntentsDbFlushFilter(
    const rocksdb::MemTable& memtable, bool write_blocked,
    std::shared_ptr<Tablet::IntentsDbFlushFilterState> state) {
  VLOG_WITH_PREFIX(4) << __func__;

  if (state->flush_ability.empty() && state->largest_flushed_index.empty()) {
    state->vector_indexes = vector_indexes_->List();
  }

  auto frontiers = memtable.Frontiers();
  OpId memtable_op_id;
  int64_t memtable_index = std::numeric_limits<int64_t>::max();
  if (frontiers) {
    memtable_op_id = down_cast<const docdb::ConsensusFrontier&>(frontiers->Largest()).op_id();
    memtable_index = memtable_op_id.index;

    if (state->largest_flushed_index.empty()) {
      // We allow to flush intents DB only after regular DB.
      // Otherwise we could lose applied intents when corresponding regular records were not
      // flushed.
      const storage::FrontierKinds frontier_kinds{
          storage::FrontierKind::kFlushed, storage::FrontierKind::kInMemorySmallest};
      state->AddLargestFlushedIndex(regular_db_->GetFrontiers(frontier_kinds));
      if (state->vector_indexes) {
        for (const auto& vector_index : *state->vector_indexes) {
          state->AddLargestFlushedIndex(vector_index->GetFrontiers(frontier_kinds));
        }
      }
      VLOG_WITH_PREFIX_AND_FUNC(4)
          << "memtable_index: " << memtable_index << ", largest_flushed_index: "
          << AsString(state->largest_flushed_index);
    }

    bool all_flushed = true;
    for (auto flushed_index : state->largest_flushed_index) {
      if (flushed_index < memtable_index) {
        all_flushed = false;
        break;
      }
    }
    if (all_flushed) {
      VLOG_WITH_PREFIX_AND_FUNC(4) << "Already flushed: " << state->ToString();
      return true;
    }
  } else {
    VLOG_WITH_PREFIX_AND_FUNC(4) << "No frontiers";
  }

  bool initial = state->flush_ability.empty();
  if (initial) {
    // Frontiers alone, e.g. of applies that only took row locks, do not bound the intents flush.
    state->flush_ability.push_back(
        regular_db_->GetFlushAbility(rocksdb::IncludeMemTableWithoutEntries::kFalse));
    if (state->vector_indexes) {
      for (const auto& index : *state->vector_indexes) {
        state->flush_ability.push_back(
            index->GetFlushAbility(storage::IncludeMemTableWithoutEntries::kTrue));
      }
    }
    VLOG_WITH_PREFIX_AND_FUNC(4) << "Flush ability: " << AsString(state->flush_ability);
  }

  // A failed vector save cannot satisfy an intents durability dependency. Check even when flush
  // ability was cached as kAlreadyFlushing; no further save task may remain to make progress.
  if (state->vector_indexes) {
    for (size_t idx = 0; idx != state->vector_indexes->size(); ++idx) {
      if (state->flush_ability[idx + 1] != rocksdb::FlushAbility::kNoNewData &&
          !state->Flushed(idx + 1, memtable_index)) {
        RETURN_NOT_OK((*state->vector_indexes)[idx]->GetFlushStatus());
      }
    }
  }

  // If regular db does not have anything to flush, it means that we have just added intents,
  // without apply, so it is OK to flush the intents RocksDB.
  if (!state->HasNewData(memtable_index)) {
    VLOG_WITH_PREFIX_AND_FUNC(4) << "No new data: " << state->ToString();
    // Regular DB flushed op id does not bound this flush, so the intents must be durable in WAL.
    if (!frontiers) {
      return true;
    }
    return WalAllowsPersist(memtable_op_id, "intents");
  }

  // Force flush of regular DB if we were not able to flush for too long.
  // rocksdb_shutdown_requested_ covers teardowns that skip Tablet::StartShutdown (e.g. snapshot
  // restore), so their synchronous shutdown flush does not wait out the timeout.
  auto timeout = std::chrono::milliseconds(FLAGS_intents_flush_max_delay_ms);
  if (initial &&
      (shutdown_requested_.load(std::memory_order_acquire) ||
       rocksdb_shutdown_requested_.load(std::memory_order_acquire) || write_blocked ||
       std::chrono::steady_clock::now() > memtable.FlushStartTime() + timeout)) {
    for (size_t idx = 0; idx != state->flush_ability.size(); ++idx) {
      if (state->NeedFlush(idx, memtable_index)) {
        VLOG_WITH_PREFIX_AND_FUNC(2) << "Force flush";
        if (idx == 0) {
          DEBUG_ONLY_TEST_SYNC_POINT("Tablet::IntentsDbFlushFilter:BeforeRegularDbFlush");
          RETURN_NOT_OK(RequestRegularDbFlushForIntentsFlush());
        } else {
          RETURN_NOT_OK((*state->vector_indexes)[idx - 1]->Flush());
        }
      }
    }
  }

  TEST_SYNC_POINT_CALLBACK("Tablet::IntentsDbFlushFilter:Blocked", this);
  return false;
}

std::string Tablet::LogPrefix() const {
  return MakeTabletLogPrefix(tablet_id(), log_prefix_suffix_);
}

namespace {

std::string LogDbTypePrefix(docdb::StorageDbType db_type) {
  switch (db_type) {
    case docdb::StorageDbType::kRegular:
      return "R";
    case docdb::StorageDbType::kIntents:
      return "I";
  }
  FATAL_INVALID_ENUM_VALUE(docdb::StorageDbType, db_type);
}

std::string MakeTabletLogPrefix(
    const TabletId& tablet_id, const std::string& log_prefix_suffix, docdb::StorageDbType db_type) {
  return MakeTabletLogPrefix(
      tablet_id, Format("$0 [$1]", log_prefix_suffix, LogDbTypePrefix(db_type)));
}

bool UseDeltaEncoding(TableType table_type) {
  const bool kDefault = true;
  switch (table_type) {
    case TableType::YQL_TABLE_TYPE:
      return FLAGS_ycql_rocksdb_use_delta_encoding;
    case TableType::PGSQL_TABLE_TYPE:
      return FLAGS_ysql_rocksdb_use_delta_encoding;
    case TableType::REDIS_TABLE_TYPE:
      return kDefault;
    case TableType::TRANSACTION_STATUS_TABLE_TYPE:
      return kDefault;
  }
  FATAL_INVALID_ENUM_VALUE(TableType, table_type);
}

Result<rocksdb::KeyValueEncodingFormat> GetConfiguredKeyValueEncodingFormat(TableType table_type) {
  const auto kDefault = rocksdb::KeyValueEncodingFormat::kKeyDeltaEncodingSharedPrefix;
  switch (table_type) {
    case TableType::YQL_TABLE_TYPE:
      return docdb::GetConfiguredKeyValueEncodingFormat(
          FLAGS_ycql_regular_tablets_data_block_key_value_encoding);
    case TableType::PGSQL_TABLE_TYPE:
      return docdb::GetConfiguredKeyValueEncodingFormat(
          FLAGS_ysql_regular_tablets_data_block_key_value_encoding);
    case TableType::REDIS_TABLE_TYPE:
      return kDefault;
    case TableType::TRANSACTION_STATUS_TABLE_TYPE:
      return kDefault;
  }
  FATAL_INVALID_ENUM_VALUE(TableType, table_type);
}

} // namespace

std::string Tablet::LogPrefix(docdb::StorageDbType db_type) const {
  return MakeTabletLogPrefix(tablet_id(), log_prefix_suffix_, db_type);
}

Status Tablet::OpenKeyValueTablet() {
  compactions_enabled_ = false;
  auto common_options = VERIFY_RESULT(CommonRocksDBOptions());

  key_bounds_ = metadata()->MakeKeyBounds();
  encoded_partition_bounds_ = VERIFY_RESULT(metadata()->MakeEncodedPartitionBounds());

  RETURN_NOT_OK(snapshots_->Open());
  RETURN_NOT_OK(OpenRegularDB(common_options));
  RETURN_NOT_OK(OpenIntentsDB(common_options));
  rocksdb::AllowCompactionFailures allow_compaction_failures =
      rocksdb::AllowCompactionFailures::kFalse;
  {
    SharedLock lock(mutable_tablet_options_mutex_);
    allow_compaction_failures = mutable_tablet_options_.allow_compaction_failures;
  }
  for (auto* db : {regular_db_.get(), intents_db_.get()}) {
    if (!db) {
      continue;
    }
    db->SetAllowCompactionFailures(allow_compaction_failures);
  }

  auto regular_flushed_frontier = regular_db_->GetFlushedFrontier();
  const docdb::ConsensusFrontier* consensus_frontier = nullptr;
  docdb::HistoryCutoff history_cutoff;
  if (regular_flushed_frontier) {
    consensus_frontier = down_cast<const docdb::ConsensusFrontier*>(regular_flushed_frontier.get());
    history_cutoff = consensus_frontier->history_cutoff();
  }

  RETURN_NOT_OK(vector_indexes_->Open(consensus_frontier));

  // Don't allow reads at timestamps lower than the highest history cutoff of a past compaction,
  // of the regular DB or of a vector index.
  if (auto vector_indexes = vector_indexes_->List()) {
    for (const auto& vector_index : *vector_indexes) {
      if (auto frontier = vector_index->GetFlushedFrontier()) {
        history_cutoff.MakeAtLeast(frontier->history_cutoff());
      }
    }
  }
  retention_policy_->SeedHistoryCutoffFromFlushedFrontier(history_cutoff);

  LOG_WITH_PREFIX(INFO)
      << "Successfully opened a RocksDB database at " << metadata()->rocksdb_dir();

  return Status::OK();
}

Result<rocksdb::Options> Tablet::CommonRocksDBOptions() {
  rocksdb::Options rocksdb_options;
  InitRocksDBBaseOptions(&rocksdb_options);

  if (FLAGS_tablet_enable_ttl_file_filter) {
    rocksdb_options.compaction_file_filter_factory =
        std::make_shared<docdb::DocDBCompactionFileFilterFactory>(retention_policy_, clock());
  }

  // Use a function that checks the table TTL before returning a value for max file size
  // for compactions.
  rocksdb_options.exclude_from_compaction = MakeExcludeFromCompactionFunction(
    [this](const rocksdb::FileMetaData& file) {
      if (!HasActiveTTLFileExpiration()) {
        return false;
      }

      auto status = docdb::CheckTtlFileExpirationConsistency(
          file, retention_policy_->GetRetentionDirective().table_ttl);
      if (!status.ok()) {
        LOG_WITH_PREFIX(INFO)
            << "File TTL expiry cannot be applied for the file "
            << file.ToString() << ", status: " << status;
        return false;
      }

      // Exclude based on file size.
      const auto max_file_size = FLAGS_rocksdb_max_file_size_for_compaction;
      const bool need_exclude = max_file_size && (file.fd.GetTotalFileSize() > max_file_size);
      LOG_IF_WITH_PREFIX(INFO, need_exclude)
          << "File " << file.ToString() << " excluded from the compaction based on "
          << "File TTL expiration and max file size of " << max_file_size << " bytes";
      return need_exclude;
    }
  );

  rocksdb_options.disable_auto_compactions = true;
  rocksdb_options.level0_slowdown_writes_trigger = std::numeric_limits<int>::max();
  rocksdb_options.level0_stop_writes_trigger = std::numeric_limits<int>::max();
  return rocksdb_options;
}

Status Tablet::OpenRegularDB(const rocksdb::Options& common_options) {
  static const std::string kRegularDB = "RegularDB"s;

  rocksdb::Options regular_rocksdb_options(common_options);
  docdb::SetLogPrefix(&regular_rocksdb_options, LogPrefix(docdb::StorageDbType::kRegular));
  regular_rocksdb_options.statistics = regulardb_statistics_;

  // CDC table garbage collection drops whole files below its bound through the file filter. The
  // bound comes by Raft after the tablet opens, and only to tablets of a CDC table, so the factory
  // goes on every tablet that could get one and acts only once its metadata holds a bound. Not by
  // the table name, which a user table can have too.
  if (!regular_rocksdb_options.compaction_file_filter_factory &&
      table_type_ == TableType::PGSQL_TABLE_TYPE && !metadata()->colocated()) {
    regular_rocksdb_options.compaction_file_filter_factory =
        std::make_shared<CdcTableGcFileFilterFactory>(
            metadata_, std::make_shared<docdb::DocDBCompactionFileFilterFactory>(
                           retention_policy_, clock()));
  }

  {
    rocksdb::BlockBasedTableOptions table_options;
    if (!metadata()->primary_table_info()->index_info || metadata()->colocated()) {
      // This tablet is not dedicated to the index table, so it should be effective to use
      // advanced key-value encoding algorithm optimized for docdb keys structure.
      table_options.data_block_key_value_encoding_format =
          VERIFY_RESULT(GetConfiguredKeyValueEncodingFormat(table_type_));
    }
    table_options.use_delta_encoding = UseDeltaEncoding(table_type_);
    regular_rocksdb_options.table_factory = docdb::CreateRocksDBTableFactory(
        tablet_options_, docdb::StorageDbType::kRegular, regular_rocksdb_options.info_log.get(),
        std::move(table_options));
  }

  if (FLAGS_docdb_enable_sst_stats_collector) {
    regular_rocksdb_options.table_properties_collector_factories.push_back(
        docdb::MakeSstStatsCollectorFactory());
    // Before DB::Open, so that the listener installed below always sees it. A reopen of a live
    // tablet (truncate, snapshot restore) replaces the previous aggregator, which stays alive for
    // as long as any reader still holds it.
    auto sst_stats = std::make_shared<docdb::SstStatsAggregator>();
    sst_stats_metrics_.reset();
    if (tablet_metrics_entity_) {
      sst_stats_metrics_ =
          std::make_unique<docdb::SstStatsMetrics>(tablet_metrics_entity_, sst_stats);
    }
    {
      std::lock_guard lock(sst_stats_mutex_);
      sst_stats_ = std::move(sst_stats);
    }
  }

  // Install the history cleanup handler. Note that TabletRetentionPolicy is going to hold a raw ptr
  // to this tablet. So, we ensure that rocksdb_ is reset before this tablet gets destroyed.
  regular_rocksdb_options.compaction_context_factory = docdb::CreateCompactionContextFactory(
      retention_policy_, &key_bounds_,
      std::bind(&Tablet::CompactionHybridTimeConstraints, this, _1),
      metadata_.get(), vector_indexes_.get(),
      docdb::CreateCompactionMetrics(tablet_metrics_entity_));

  regular_rocksdb_options.mem_table_flush_filter_factory = MakeMemTableFlushFilterFactory([this] {
    return [this](const rocksdb::MemTable& memtable, bool) {
      return RegularDbFlushFilter(memtable);
    };
  });

  regular_rocksdb_options.listeners.push_back(
      std::make_shared<RegularRocksDbListener>(*this, regular_rocksdb_options.log_prefix));
  regular_rocksdb_options.mem_tracker = MemTracker::FindOrCreateTracker(kRegularDB, mem_tracker_);
  regulardb_block_based_table_mem_tracker_ = MemTracker::FindOrCreateTracker(
      Format("$0-$1", kRegularDB, tablet_id()), /* metric_name */ kRegularDB,
      parent_block_based_table_mem_tracker_, AddToParent::kTrue, CreateMetrics::kFalse);
  regular_rocksdb_options.block_based_table_mem_tracker = regulardb_block_based_table_mem_tracker_;
  if (parent_block_based_table_builder_mem_tracker_) {
    regulardb_block_based_table_builder_mem_tracker_ = MemTracker::FindOrCreateTracker(
        Format("$0-$1", kRegularDB, tablet_id()), /* metric_name */ kRegularDB,
        parent_block_based_table_builder_mem_tracker_, AddToParent::kTrue, CreateMetrics::kFalse);
    regular_rocksdb_options.block_based_table_builder_mem_tracker =
        regulardb_block_based_table_builder_mem_tracker_;
  }

  // We may not have a metrics_entity_ instantiated in tests.
  if (tablet_metrics_entity_) {
    regular_rocksdb_options.block_based_table_mem_tracker->SetMetricEntity(tablet_metrics_entity_);
    if (regular_rocksdb_options.block_based_table_builder_mem_tracker) {
      regular_rocksdb_options.block_based_table_builder_mem_tracker->SetMetricEntity(
          tablet_metrics_entity_);
    }
  }

  const auto& db_dir = metadata()->rocksdb_dir();
  RETURN_NOT_OK(CreateTabletDirectories(db_dir, metadata()->fs_manager()));

  // Tiered storage: populate db_paths from the tablet's persisted tier_paths so RocksDB is
  // aware of all tier directories at open time.
  // Invariants:
  //   - slot 0 must equal db_dir (MANIFEST/CURRENT/OPTIONS live there).
  //   - target_size = UINT64_MAX for every slot so RocksDB's automatic
  //    size-based db_path selection does not spill files to another path_id.
  {
    const auto& tier_paths = metadata()->tier_paths();
    if (!tier_paths.empty()) {
      auto* fs = metadata()->fs_manager();
      regular_rocksdb_options.db_paths.clear();
      std::string desc;
      for (const auto& tp : tier_paths) {
        if (tp.path != db_dir) {
          RETURN_NOT_OK(CreateTabletDirectories(tp.path, fs));
        }
        regular_rocksdb_options.db_paths.emplace_back(
            tp.path, std::numeric_limits<uint64_t>::max());
        desc += Format("$0[$1]=$2 ", tp.tier, tp.path_id, tp.path);
      }
      LOG_IF_WITH_PREFIX(DFATAL, regular_rocksdb_options.db_paths.front().path != db_dir)
          << "tier_paths[0] (" << regular_rocksdb_options.db_paths.front().path
          << ") does not match home rocksdb_dir (" << db_dir << ")";

      // Point flushes and compaction output at the persisted target disk. OpenTablet validated or
      // repaired target_tier_path_id (ResolveTargetTierPathId) before this runs, except for a
      // target tier with no disks on this node, whose stale path_id is used as is (follow-up).
      regular_rocksdb_options.target_path_id = metadata()->target_tier_path_id();
      LOG_WITH_PREFIX(INFO) << "Opening RocksDB with " << tier_paths.size()
                            << " tiered db_paths (target_path_id="
                            << regular_rocksdb_options.target_path_id << "): " << desc;
      LOG_IF_WITH_PREFIX(WARNING, !FLAGS_enable_tiered_storage && tier_paths.size() > 1)
          << "Tiered storage is disabled but this tablet spans " << tier_paths.size()
          << " disks; keeping all of them so existing SST files stay reachable";
    }
  }

  LOG(INFO) << "Opening RocksDB at: " << db_dir;
  rocksdb::DB* db = nullptr;
  rocksdb::Status rocksdb_open_status = rocksdb::DB::Open(regular_rocksdb_options, db_dir, &db);
  if (!rocksdb_open_status.ok()) {
    LOG_WITH_PREFIX(ERROR) << "Failed to open a RocksDB database in directory " << db_dir << ": "
                           << rocksdb_open_status;
    if (db != nullptr) {
      delete db;
    }
    return rocksdb_open_status;
  }
  regular_db_.reset(db);
  regular_db_->ListenFilesChanged([this] { RegularDbFilesChanged(); });

  return Status::OK();
}

Status Tablet::OpenIntentsDB(const rocksdb::Options& common_options) {
  if (!transaction_participant_) {
    return Status::OK();
  }
  static const std::string kIntentsDB = "IntentsDB"s;

  const auto& db_dir = metadata()->rocksdb_dir();

  auto intents_dir = docdb::GetStorageDir(db_dir, docdb::kIntentsDirName);
  LOG_WITH_PREFIX(INFO) << "Opening intents DB at: " << intents_dir;
  rocksdb::Options intents_rocksdb_options(common_options);
  docdb::SetLogPrefix(&intents_rocksdb_options, LogPrefix(docdb::StorageDbType::kIntents));
  intents_rocksdb_options.statistics = intentsdb_statistics_;

  {
    rocksdb::BlockBasedTableOptions table_options;
    table_options.use_delta_encoding = UseDeltaEncoding(table_type_);
    intents_rocksdb_options.table_factory = docdb::CreateRocksDBTableFactory(
        tablet_options_, docdb::StorageDbType::kIntents, intents_rocksdb_options.info_log.get(),
        std::move(table_options));
  }

  intents_rocksdb_options.compaction_context_factory = {};
  intents_rocksdb_options.tablet_id = tablet_id();

  intents_rocksdb_options.mem_table_flush_filter_factory = MakeMemTableFlushFilterFactory([this] {
    return std::bind(
        &Tablet::IntentsDbFlushFilter, this, _1, _2,
        std::make_shared<IntentsDbFlushFilterState>());
  });

  intents_rocksdb_options.compaction_filter_factory =
      FLAGS_tablet_do_compaction_cleanup_for_intents ?
      std::make_shared<docdb::DocDBIntentsCompactionFilterFactory>(this, &key_bounds_) : nullptr;

  intents_rocksdb_options.mem_tracker = MemTracker::FindOrCreateTracker(kIntentsDB, mem_tracker_);
  intentsdb_block_based_table_mem_tracker_ = MemTracker::FindOrCreateTracker(
      Format("$0-$1", kIntentsDB, tablet_id()), /* metric_name */ kIntentsDB,
      parent_block_based_table_mem_tracker_, AddToParent::kTrue, CreateMetrics::kFalse);
  intents_rocksdb_options.block_based_table_mem_tracker = intentsdb_block_based_table_mem_tracker_;
  if (parent_block_based_table_builder_mem_tracker_) {
    intentsdb_block_based_table_builder_mem_tracker_ = MemTracker::FindOrCreateTracker(
        Format("$0-$1", kIntentsDB, tablet_id()), /* metric_name */ kIntentsDB,
        parent_block_based_table_builder_mem_tracker_, AddToParent::kTrue, CreateMetrics::kFalse);
    intents_rocksdb_options.block_based_table_builder_mem_tracker =
        intentsdb_block_based_table_builder_mem_tracker_;
  }
  // We may not have a metrics_entity_ instantiated in tests.
  if (tablet_metrics_entity_) {
    intents_rocksdb_options.block_based_table_mem_tracker->SetMetricEntity(
        tablet_metrics_entity_);
    if (intents_rocksdb_options.block_based_table_builder_mem_tracker) {
      intents_rocksdb_options.block_based_table_builder_mem_tracker->SetMetricEntity(
          tablet_metrics_entity_);
    }
  }

  intents_rocksdb_options.listeners.push_back(
      std::make_shared<RocksDbListener>(*this, intents_rocksdb_options.log_prefix));

  rocksdb::DB* intents_db = nullptr;
  RETURN_NOT_OK(rocksdb::DB::Open(intents_rocksdb_options, intents_dir, &intents_db));
  intents_db_.reset(intents_db);
  intents_db_->ListenFilesChanged([this] { CleanupIntentFiles(); });

  // We need to set the "cdc_sdk_min_checkpoint_op_id" so that intents don't get
  // garbage collected after transactions are loaded.
  // Passing HybridTime::kInvalid for "min_start_ht_cdc_unstreamed_txns" to prevent
  // unintended cleanup of intent SST files.
  transaction_participant_->SetIntentRetainOpIdAndTime(
      metadata_->cdc_sdk_min_checkpoint_op_id(),
      MonoDelta::FromMilliseconds(FLAGS_cdc_intent_retention_ms),
      /* min_start_ht_cdc_unstreamed_txns */ HybridTime::kInvalid);
  RETURN_NOT_OK(transaction_participant_->SetDB(
      doc_db(), &pending_op_counter_blocking_rocksdb_shutdown_start_));
  if (FLAGS_cdc_immediate_transaction_cleanup) {
    CleanupIntentFiles();
  }
  return Status::OK();
}

void Tablet::RegularDbFilesChanged() {
  std::lock_guard lock(num_sst_files_changed_listener_mutex_);
  if (num_sst_files_changed_listener_) {
    num_sst_files_changed_listener_();
  }
}

void Tablet::SetCleanupPool(ThreadPool* snapshot_cleanup_pool, rpc::Scheduler* scheduler) {
  snapshots_->SetCleanupPool(snapshot_cleanup_pool, scheduler);
  vector_indexes_->SetScheduler(scheduler);

  CleanupIntentFiles();
}

void Tablet::CleanupIntentFiles() {
  auto scoped_read_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  if (!scoped_read_operation.ok() || state_ != State::kOpen || !FLAGS_delete_intents_sst_files ||
      !cleanup_intent_files_token_) {
    VLOG_WITH_PREFIX_AND_FUNC(4) << "Skip";
    return;
  }

  WARN_NOT_OK(
      cleanup_intent_files_token_->SubmitFunc([this] { DoCleanupIntentFiles(); }),
      "Submit cleanup intent files failed");
}

Result<HybridTime> Tablet::SafeTimeBelowRunningTransactions() {
  auto result = VERIFY_RESULT(SafeTime(RequireLease::kFalse));
  if (auto* participant = transaction_participant()) {
    auto min_running_ht = participant->MinRunningHybridTime();
    SCHECK_NE(min_running_ht, HybridTime::kInvalid, TryAgain, "Transactions are not loaded yet");
    result.MakeAtMost(min_running_ht.Decremented());
  }
  return result;
}

HybridTime Tablet::GetMinStartHTRunningTxnsForCDCProducer() const {
  HybridTime min_start_ht_running_txns = HybridTime::kInvalid;
  if (PREDICT_FALSE(FLAGS_TEST_simulate_load_txn_for_cdc)) {
    LOG_WITH_FUNC(INFO) << "Returning " << min_start_ht_running_txns
                        << " as TEST_simulate_load_txn is true";
    return min_start_ht_running_txns;
  }

  // If there does not exist a transaction participant and the table is non-transactional, there
  // will be no running txns, so we return kMax. This is the case when distributed transactions are
  // not enabled on YCQL tables.
  if (!transaction_participant() && !IsTransactionalRequest(false /* is_ysql_request */)) {
    return HybridTime::kMax;
  }

  if (transaction_participant()) {
    min_start_ht_running_txns = transaction_participant()->MinRunningHybridTime();
    VLOG_WITH_PREFIX(2) << "min_start_ht_running_txns from txn participant: "
                        << min_start_ht_running_txns;
  }

  return min_start_ht_running_txns;
}

HybridTime Tablet::GetMinStartHTRunningTxnsForCDCLogCallback() const {
  HybridTime min_start_ht_running_txns = HybridTime::kMax;
  if (transaction_participant()) {
    min_start_ht_running_txns = transaction_participant()->MinRunningHybridTime();
    VLOG_WITH_PREFIX(2) << "min_start_ht_running_txns from txn participant: "
                        << min_start_ht_running_txns;
  }

  // Indicates loading of transactions is not yet completed.
  if (!min_start_ht_running_txns.is_valid()) {
    min_start_ht_running_txns = HybridTime::kInitial;
    VLOG_WITH_PREFIX(2) << "min_start_ht_running_txns after parsing: " << min_start_ht_running_txns;
    return min_start_ht_running_txns;
  }

  // Indicates no running transactions.
  if (min_start_ht_running_txns == HybridTime::kMax) {
    auto safe_time_result = SafeTime();
    if (safe_time_result.ok() && *safe_time_result != HybridTime::kInvalid) {
      min_start_ht_running_txns = *safe_time_result;
      VLOG_WITH_PREFIX(2)
          << "No running transactions. min_start_ht_running_txns from tablet leader safe time: "
          << min_start_ht_running_txns;
      return min_start_ht_running_txns;
    }

    LOG_WITH_PREFIX(WARNING) << "Could not retrive a valid safe time so setting minimum start time "
                                "of running txns to kInitial.";
    return HybridTime::kInitial;
  }

  VLOG_WITH_PREFIX(2) << "min_start_ht_running_txns after parsing: " << min_start_ht_running_txns;
  return min_start_ht_running_txns;
}

Status Tablet::RequestRegularDbFlushForIntentsFlush() {
  // Called from the intents DB flush job under the intents DB mutex. A regular DB flush from here
  // would wait for the regular write thread, whose leader may be parked in a write stall that ends
  // only after the regular flush listeners take the intents DB mutex. So the flush is posted, and
  // this job keeps deferring the intents memtable until the regular data is flushed.
  //
  // No scoped operation: the filter does not run once the intents DB's StartShutdown has been
  // called, which precedes the pause of operations and the reset of the token.
  // One posted flush at a time: the intents flush job retries this filter every
  // rocksdb_nothing_in_memtable_to_flush_sleep_ms while its memtable is deferred.
  if (regular_db_flush_for_intents_posted_.exchange(true)) {
    return Status::OK();
  }
  // The closure owns the reset of the flag, so it happens whether the task ran, the submit failed
  // or the closing pool dropped the task.
  auto status = cleanup_intent_files_token_->SubmitFunc(
      [this, clear_posted = std::shared_ptr<void>(
                 nullptr, [this](void*) { regular_db_flush_for_intents_posted_ = false; })] {
        FlushRegularDbForIntentsFlush();
      });
  // A failed filter makes the flush job flush the intents memtable ahead of the regular data it
  // depends on, so the failure to post, which only happens while the pool shuts down, is not
  // returned.
  LOG_IF_WITH_PREFIX_AND_FUNC(WARNING, !status.ok() && !status.IsShutdownInProgress())
      << "Failed to post the regular DB flush: " << status;
  return Status::OK();
}

void Tablet::FlushRegularDbForIntentsFlush() {
  // The not-blocking counter: this flush can wait behind a writer parked in a write stall, which
  // StartShutdownStorages wakes only after the blocking counter has drained.
  auto scoped_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  if (!scoped_operation.ok()) {
    return;
  }
  DEBUG_ONLY_TEST_SYNC_POINT("Tablet::FlushRegularDbForIntentsFlush:BeforeFlush");
  // Tablet::Flush skips a regular DB that a failed truncate or restore left closed.
  auto status = Flush(
      FlushMode::kAsync, FlushFlags::kRegular | FlushFlags::kNoScopedOperation,
      rocksdb::FlushReason::kIntentsApply);
  LOG_IF_WITH_PREFIX_AND_FUNC(WARNING, !status.ok() && !status.IsShutdownInProgress())
      << "Failed to flush the regular DB: " << status;
}

void Tablet::DoCleanupIntentFiles() {
  if (metadata_->IsUnderXClusterReplication()) {
    VLOG_WITH_PREFIX_AND_FUNC(4) << "Exit because of xCluster replication";
    return;
  }

  HybridTime best_file_max_ht = HybridTime::kMax;
  OpId best_file_op_id = OpId::Max();
  std::vector<rocksdb::LiveFileMetaData> files;
  // Stops when there are no more files to delete.
  uint64_t previous_name_id = std::numeric_limits<uint64_t>::max();
  // If intents SST file deletion was blocked by running transactions we want to wait for running
  // transactions to have time larger than best_file_max_ht by calling
  // transaction_participant_->WaitMinRunningHybridTime outside of ScopedReadOperation.
  bool has_deletions_blocked_by_running_transations = false;
  while (FLAGS_cleanup_intents_sst_files) {
    auto scoped_read_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
    if (!scoped_read_operation.ok()) {
      VLOG_WITH_PREFIX_AND_FUNC(4) << "Failed to acquire scoped read operation";
      break;
    }

    best_file_max_ht = HybridTime::kMax;
    best_file_op_id = OpId::Max();
    const rocksdb::LiveFileMetaData* best_file = nullptr;
    files.clear();
    intents_db_->GetLiveFilesMetaData(&files);
    auto min_largest_seq_no = std::numeric_limits<rocksdb::SequenceNumber>::max();

    VLOG_WITH_PREFIX_AND_FUNC(5) << "Files: " << AsString(files);

    for (const auto& file : files) {
      if (file.largest.seqno < min_largest_seq_no) {
        min_largest_seq_no = file.largest.seqno;
        if (file.largest.user_frontier) {
          auto& frontier = down_cast<docdb::ConsensusFrontier&>(*file.largest.user_frontier);
          best_file_max_ht = frontier.hybrid_time();
          best_file_op_id = frontier.op_id();
        } else {
          best_file_max_ht = HybridTime::kMax;
          best_file_op_id = OpId::Max();
        }
        best_file = &file;
      }
    }

    auto min_running_start_ht = transaction_participant_->MinRunningHybridTime();
    if (!min_running_start_ht.is_valid() || min_running_start_ht <= best_file_max_ht) {
      has_deletions_blocked_by_running_transations = true;
      VLOG_WITH_PREFIX_AND_FUNC(4)
          << "Cannot delete because of running transactions: " << min_running_start_ht
          << ", best file max ht: " << best_file_max_ht;
      break;
    }

    auto min_start_ht_cdc_unstreamed_txns =
        transaction_participant_->GetMinStartHTCDCUnstreamedTxns();
    if (metadata_->is_under_cdc_sdk_replication()) {
      if (FLAGS_cdc_enable_time_based_intent_retention) {
        auto file_age = clock_->Now().PhysicalDiff(best_file_max_ht);
        if (file_age.ToSeconds() < static_cast<int64_t>(FLAGS_cdc_min_sec_to_retain_intent)) {
          VLOG_WITH_PREFIX_AND_FUNC(4)
              << "Cannot delete because of time-based intent retention, file age (seconds): "
              << file_age.ToSeconds() << ", best file max ht: " << best_file_max_ht;
          break;
        }
      } else if (FLAGS_cdc_immediate_transaction_cleanup) {
        if (!min_start_ht_cdc_unstreamed_txns.is_valid() ||
            min_start_ht_cdc_unstreamed_txns <= best_file_max_ht) {
          VLOG_WITH_PREFIX_AND_FUNC(4)
              << "Cannot delete because of CDC, min_start_ht_cdc_unstreamed_txns: "
              << min_start_ht_cdc_unstreamed_txns << ", best file max ht: " << best_file_max_ht;
          break;
        }
      }
    }
    if (best_file->name_id == previous_name_id) {
      LOG_WITH_PREFIX_AND_FUNC(INFO)
          << "Attempt to delete same file: " << previous_name_id << ", stopping cleanup";
      break;
    }
    previous_name_id = best_file->name_id;

    LOG_WITH_PREFIX_AND_FUNC(INFO)
        << "Intents SST file will be deleted: " << best_file->ToString()
        << ", max ht: " << best_file_max_ht
        << ", min running transaction start ht: " << min_running_start_ht
        << ", min_start_ht_cdc_unstreamed_txns: " << min_start_ht_cdc_unstreamed_txns;
    if (TEST_sleep_before_delete_intents_file_) {
      std::this_thread::sleep_for(TEST_sleep_before_delete_intents_file_.ToSteadyDuration());
    }

    auto flush_status = Flush(
        FlushMode::kSync,
        FlushFlags::kRegular | FlushFlags::kVectorIndexes | FlushFlags::kNoScopedOperation,
        rocksdb::FlushReason::kIntentFilesCleanup);
    if (!flush_status.ok()) {
      LOG_WITH_PREFIX_AND_FUNC(WARNING)
          << "Failed to flush regular db or vector indexes: " << flush_status;
      break;
    }
    auto delete_status = intents_db_->DeleteFile(best_file->Name());
    if (!delete_status.ok()) {
      LOG_WITH_PREFIX_AND_FUNC(WARNING)
          << "Failed to delete " << best_file->ToString() << ", all files " << AsString(files)
          << ": " << delete_status;
      break;
    }
  }

  if (best_file_max_ht != HybridTime::kMax && has_deletions_blocked_by_running_transations) {
    VLOG_WITH_PREFIX_AND_FUNC(4) << "Wait min running hybrid time: " << best_file_max_ht;
    transaction_participant_->WaitMinRunningHybridTime(best_file_max_ht);
  }
}

Status Tablet::EnableCompactions(
    ScopedRWOperationPause* blocking_rocksdb_shutdown_start_ops_pause) {
  if (state_ != kOpen) {
    LOG_WITH_PREFIX(INFO) << Format(
        "Cannot enable compaction for the tablet in state other than kOpen, current state is $0",
        state_);
    return Status::OK();
  }
  if (!blocking_rocksdb_shutdown_start_ops_pause) {
    auto operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
    RETURN_NOT_OK(operation);
    return DoEnableCompactions();
  }

  return DoEnableCompactions();
}

Status Tablet::DoEnableCompactions() {
  // Set even if enabling auto compactions fails below, since manual compactions do not need them.
  compactions_enabled_ = true;
  vector_indexes().List().EnableAutoCompactions();

  Status regular_db_status;
  std::unordered_map<std::string, std::string> new_options = {
      { "level0_slowdown_writes_trigger"s,
        std::to_string(max_if_negative(FLAGS_rocksdb_level0_slowdown_writes_trigger))},
      { "level0_stop_writes_trigger"s,
        std::to_string(max_if_negative(FLAGS_rocksdb_level0_stop_writes_trigger))},
  };
  if (regular_db_) {
    WARN_WITH_PREFIX_NOT_OK(
        regular_db_->SetOptions(new_options, /* dump_options= */ false),
        "Failed to set options on regular DB");
    regular_db_status =
        regular_db_->EnableAutoCompaction({regular_db_->DefaultColumnFamily()});
    if (!regular_db_status.ok()) {
      LOG_WITH_PREFIX(WARNING) << "Failed to enable compactions on regular DB: "
                               << regular_db_status;
    }
  }
  if (intents_db_) {
    WARN_WITH_PREFIX_NOT_OK(
        intents_db_->SetOptions(new_options, /* dump_options= */ false),
        "Failed to set options on provisional records DB");
    Status intents_db_status =
        intents_db_->EnableAutoCompaction({intents_db_->DefaultColumnFamily()});
    if (!intents_db_status.ok()) {
      LOG_WITH_PREFIX(WARNING)
          << "Failed to enable compactions on provisional records DB: " << intents_db_status;
      return intents_db_status;
    }
  }
  return regular_db_status;
}

void Tablet::MarkFinishedBootstrapping() {
  CHECK_EQ(state_, kBootstrapping);
  state_ = kOpen;
}

void Tablet::Start() {
  if (transaction_coordinator_) {
    transaction_coordinator_->Start();
  }

  if (transaction_participant_) {
    transaction_participant_->Start();
  }

  // A read racing ahead of this still skips the cache and does not fill it.
  ArmColocatedTombstoneCaches();

  // Launch vector index backfill only now, after the tablet has been published by its TabletPeer.
  // The backfill resolves transaction statuses of provisional records, which reads the tablet's
  // safe time; running it during bootstrap (before TabletPeer::tablet_ is assigned) would race with
  // that assignment.
  vector_indexes_->LaunchBackfillsIfNecessary();
  // Bootstrap can replay rows committed before the cutoff into a deactivated index. Nothing else
  // flushes it, since it gets no new rows, and its unflushed rows would hold back log GC and
  // intents DB flushes.
  vector_indexes_->FlushDeactivated();
}

bool Tablet::StartShutdown(
    const DisableFlushOnShutdown disable_flush_on_shutdown, const AbortOps abort_ops) {
  LOG_WITH_PREFIX(INFO) << __func__;

  bool expected = false;
  if (!shutdown_requested_.compare_exchange_strong(expected, true)) {
    return false;
  }
  // shutdown_requested_ is now set, so the vector index backfill will observe it and exit. This
  // sync point fires before StartShutdownStorages pauses read/write operations, so a test can
  // release a backfill parked at TabletVectorIndexes::Backfill:Start here without deadlocking that
  // pause.
  TEST_SYNC_POINT("Tablet::StartShutdown");

  snapshots_->StartShutdown();

  // Stop the transaction coordinator's pollers before StartShutdownStorages pauses read/write
  // operations below: otherwise a poll could submit a transaction status update operation against
  // the paused tablet and fail with a non-shutdown status, tripping a DFATAL. See issue #32211.
  if (transaction_coordinator_) {
    transaction_coordinator_->StartShutdown();
  }

  if (transaction_participant_) {
    transaction_participant_->StartShutdown();
  }

  // Abort in-flight safe time waits before StartShutdownStorages pauses read/write operations.
  // Safe time stops advancing once shutdown starts, so an operation blocked in
  // MvccManager::SafeTime/SafeTimeForFollower (e.g. a vector index backfill resolving an aborted
  // transaction) would otherwise never release its ScopedRWOperation, deadlocking the pause.
  mvcc_.StartShutdown();

  // Start shutting the RocksDB instances down (signalling shutdown, pausing read/write operations)
  // here, before TabletPeer::CompleteShutdown drains the peer strand. StartShutdownStorages signals
  // RocksDB shutdown, which releases any writer parked in DBImpl::DelayWrite on a write stall (the
  // stall loop breaks out once the DB reports it is shutting down). Otherwise the shutdown would
  // deadlock: the strand drain waits for in-flight RemoveIntents (and similar) tasks to finish, but
  // a RemoveIntents write stalled on an intents-DB write stall that never clears would never be
  // released until StartShutdownStorages runs -- which used to happen only later, from
  // CompleteShutdown, i.e. after the strand drain. See issue #32211.
  // The op pauses must outlive this call (they keep operations paused until the RocksDB instances
  // are destroyed in CompleteShutdownStorages), so they are stored in a member.
  shutdown_op_pauses_ = StartShutdownStorages(disable_flush_on_shutdown, abort_ops, Stop::kTrue);

  return true;
}

Status Tablet::CompleteStartup() {
  // Rate limit bytes per sec could have been changed during a tablet bootstrapping.
  SetCompactFlushRateLimitBytesPerSec(FLAGS_rocksdb_compact_flush_rate_limit_bytes_per_sec);

  return EnableCompactions(/* blocking_rocksdb_shutdown_start_ops_pause = */ nullptr);
}

void Tablet::CompleteShutdown() {
  LOG_WITH_PREFIX(INFO) << __func__;

  // StartShutdown must have been called before CompleteShutdown (via TabletPeer::StartShutdown or
  // Tablet::~Tablet). It runs StartShutdownStorages and populates shutdown_op_pauses_, which we
  // consume below.
  LOG_IF_WITH_PREFIX(DFATAL, !shutdown_requested_.load(std::memory_order_acquire))
      << "CompleteShutdown called without a preceding StartShutdown";

  snapshots_->CompleteShutdown();

  // Final, unlike the vector index shutdown below, which a truncate or a restore also runs before
  // re-opening the storages.
  vector_indexes_->StopBackfillRetry();

  cleanup_intent_files_token_.reset();

  if (transaction_coordinator_) {
    transaction_coordinator_->CompleteShutdown();
  }

  if (transaction_participant_) {
    transaction_participant_->CompleteShutdown();
  }

  {
    std::lock_guard lock(operation_filters_mutex_);

    if (completed_split_log_anchor_) {
      WARN_NOT_OK(log_anchor_registry_->Unregister(completed_split_log_anchor_.get()),
                  "Unregister split anchor");
    }

    if (completed_split_operation_filter_) {
      UnregisterOperationFilterUnlocked(completed_split_operation_filter_.get());
    }

    if (restoring_operation_filter_) {
      UnregisterOperationFilterUnlocked(restoring_operation_filter_.get());
    }
  }

  std::lock_guard lock(component_lock_);

  // Shutdown the RocksDB instance for this tablet, if present.
  // Destruct intents DB and regular DB in-memory objects in reverse order to their creation.
  // Also it makes sure that regular DB is alive during flush filter of intents db.
  CompleteShutdownStorages(shutdown_op_pauses_);

  {
    std::lock_guard compaction_lock(full_compaction_token_mutex_);
    if (full_compaction_task_pool_token_) {
      full_compaction_task_pool_token_->Shutdown();
    }
  }

  state_ = kShutdown;

  for (auto* op_pause : shutdown_op_pauses_.AsArray()) {
    // Release the mutex that prevents snapshot restore / truncate operations from running. Such
    // operations are no longer possible because the tablet has shut down. When we start the
    // "read/write operation pause", we incremented the "exclusive operation" counter. This will
    // prevent us from decrementing that counter back, disabling read/write operations permanently.
    op_pause->ReleaseMutexButKeepDisabled();
    // Ensure that op_pause stays in scope throughout this function.
    LOG_IF(DFATAL, !op_pause->status().ok()) << op_pause->status();
  }
}

TabletScopedRWOperationPauses Tablet::StartShutdownStorages(
    DisableFlushOnShutdown disable_flush_on_shutdown, AbortOps abort_ops, Stop stop) {
  TabletScopedRWOperationPauses op_pauses;

  // For graceful shutdown flush all storages while they are fully operational, so the intents DB
  // flush filter keeps the intents DB flushed OpId behind the vector index flushed OpIds.
  // Entries applied after this flush are recovered from the WAL during bootstrap (GH #32691).
  if (!disable_flush_on_shutdown && !TEST_disable_flush_on_shutdown_ &&
      FLAGS_flush_rocksdb_on_shutdown) {
    WARN_NOT_OK(
        Flush(FlushMode::kSync, FlushFlags::kAllDbs, rocksdb::FlushReason::kShutdown),
        LogPrefix() + "Failed to flush storages before shutdown");
  }

  auto pause = [this, stop](const BlockingRocksDbShutdownStart is_blocking) {
    auto op_pause = PauseReadWriteOperations(is_blocking, stop);
    if (!op_pause.ok()) {
      LOG(FATAL) << "Failed to stop read/write operations: " << op_pause.status();
    }
    return op_pause;
  };

  op_pauses.blocking_rocksdb_shutdown_start = pause(BlockingRocksDbShutdownStart::kTrue);

  // Blocking operations stay unavailable until that pause is released, so a test can park a task
  // that acquires one, e.g. a vector index backfill, until here to make it fail with TryAgain.
  TEST_SYNC_POINT("Tablet::StartShutdownStorages:BlockingPaused");

  // Triggering vector indexes shutting down before RocksDB to let vector indexes release
  // ScopedRWOperation instances if any.
  vector_indexes_->StartShutdown();

  bool expected = false;
  // If shutdown has been already requested, we still might need to wait for all pending read/write
  // operations to complete here, because caller is not holding ScopedRWOperationPause.
  if (rocksdb_shutdown_requested_.compare_exchange_strong(expected, true)) {
    for (auto* db : {regular_db_.get(), intents_db_.get()}) {
      if (db) {
        // Flushes are either already done above or not desired at all. Also at this point the
        // intents DB flush filter cannot check the vector index flushed state anymore.
        db->SetDisableFlushOnShutdown();
        db->StartShutdown();
      }
    }
  }

  // Abort in-flight operations polling the abort source (e.g. iterators), so the pause below
  // does not wait for their natural completion. Clearing the signal on return is safe: both
  // counters are drained and disabled by then.
  auto abort_scope = abort_ops
      ? std::make_optional(abort_pending_op_source_.Abort(
            STATUS_FORMAT(ShutdownInProgress, "$0aborted pending operations", LogPrefix())))
      : std::nullopt;

  op_pauses.not_blocking_rocksdb_shutdown_start = pause(BlockingRocksDbShutdownStart::kFalse);

  return op_pauses;
}

std::vector<std::string> Tablet::CompleteShutdownStorages(
    const TabletScopedRWOperationPauses& ops_pauses) {
  // We need ops_pauses just to guarantee that PauseReadWriteOperations has been called.

  // Both op counters have drained by this point, so every reader that was blocking RocksDB
  // shutdown is gone and the DBs are about to be destroyed.
  TEST_SYNC_POINT("Tablet::CompleteShutdownStorages:Start");

  if (intents_db_) {
    intents_db_->ListenFilesChanged(nullptr);
  }

  rocksdb::Options rocksdb_options;

  std::vector<std::string> db_paths;
  // Vector indexes use regular and intents db, so should shutdown them first.
  vector_indexes_->CompleteShutdown(db_paths);
  for (auto* db_uniq_ptr : {&intents_db_, &regular_db_}) {
    if (*db_uniq_ptr) {
      db_paths.push_back((*db_uniq_ptr)->GetName());
      db_uniq_ptr->reset();
    }
  }
  // Freeze the gauges before making the old regular DB's aggregate unavailable.
  sst_stats_metrics_.reset();
  {
    std::lock_guard lock(sst_stats_mutex_);
    // The file numbers tracked by this instance belong to the regular DB just destroyed. Existing
    // readers keep it alive through their shared_ptr; new readers see no aggregate until
    // OpenRegularDB installs one for the replacement DB.
    sst_stats_.reset();
  }

  key_bounds_ = docdb::KeyBounds();
  // Reset rocksdb_shutdown_requested_ to the initial state like RocksDBs were never opened,
  // so we don't have to reset it on RocksDB open (we potentially can have several places in the
  // code doing opening RocksDB while RocksDB shutdown is always going through
  // Tablet::ShutdownRocksDBs).
  rocksdb_shutdown_requested_ = false;

  return db_paths;
}

Status Tablet::DeleteStorages(const std::vector<std::string>& db_paths) {
  rocksdb::Options rocksdb_options;
  InitRocksDBOptionsWithoutTableFactory(&rocksdb_options, LogPrefix());

  // Tiered storage: hand DestroyDB the regular DB's tier disks so its cleanup removes SST files
  // spread across all tiers.
  for (const auto& tp : metadata()->tier_paths()) {
    rocksdb_options.db_paths.emplace_back(tp.path, std::numeric_limits<uint64_t>::max());
  }

  Status status;
  for (const auto& db_path : db_paths) {
    // Attempt to delete each RocksDB and return the first error encountered.
    const auto s = rocksdb::DestroyDB(db_path, rocksdb_options);
    ERROR_NOT_OK(s, "Failed to delete rocksdb:");
    if (status.ok()) {
      status = s;
    }
  }
  return status;
}

Result<docdb::DocRowwiseIteratorPtr> Tablet::NewUninitializedDocRowIterator(
    const dockv::ReaderProjection& projection,
    const ReadHybridTime& read_hybrid_time,
    const TableId& table_id,
    CoarseTimePoint deadline,
    AllowBootstrappingState allow_bootstrapping_state,
    docdb::IncludeIntents include_intents) const {
  if (state_ != kOpen && (!allow_bootstrapping_state || state_ != kBootstrapping)) {
    return STATUS_FORMAT(IllegalState, "Tablet in wrong state: $0", state_);
  }

  if (table_type_ != TableType::YQL_TABLE_TYPE && table_type_ != TableType::PGSQL_TABLE_TYPE) {
    return STATUS_FORMAT(NotSupported, "Invalid table type: $0", table_type_);
  }

  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  VLOG_WITH_PREFIX(2) << "Created new Iterator reading at " << read_hybrid_time.ToString();

  const auto table_info = VERIFY_RESULT(metadata_->GetTableInfo(table_id));

  TransactionOperationContext txn_op_ctx;
  if (include_intents) {
    txn_op_ctx = VERIFY_RESULT(CreateTransactionOperationContext(
        /* transaction_id */ std::nullopt,
        table_info->schema().table_properties().is_ysql_catalog_table()));
  }

  docdb::ReadOperationData read_operation_data;
  RETURN_NOT_OK(GetSafeTimeReadOperationData(read_hybrid_time, deadline, read_operation_data));

  return std::make_unique<DocRowwiseIterator>(
      projection, table_info->doc_read_context, txn_op_ctx,
      include_intents ? doc_db() : doc_db().WithoutIntents(), read_operation_data,
      std::move(scoped_read_operation));
}

Result<std::unique_ptr<docdb::YQLRowwiseIteratorIf>> Tablet::NewRowIterator(
    const dockv::ReaderProjection& projection,
    const ReadHybridTime& read_hybrid_time,
    const TableId& table_id,
    CoarseTimePoint deadline,
    docdb::SkipSeek skip_seek) const {
  auto iter = VERIFY_RESULT(NewUninitializedDocRowIterator(
      projection, read_hybrid_time, table_id, deadline, AllowBootstrappingState::kFalse));
  RETURN_NOT_OK(iter->InitForTableType(table_type_, Slice(), skip_seek));
  return std::move(iter);
}

Status Tablet::ApplyRowOperations(
    WriteOperation* operation, const docdb::StorageSet& apply_to_storages,
    bool skip_opid_update) {
  AtomicFlagSleepMs(&FLAGS_TEST_inject_sleep_before_applying_write_batch_ms);
  const auto& write_request =
      operation->consensus_round() && operation->consensus_round()->replicate_msg()
          // Online case.
          ? operation->consensus_round()->replicate_msg()->write()
          // Bootstrap case.
          : *operation->request();
  const auto& put_batch = write_request.write_batch();
  if (metrics()) {
    VLOG(3) << "Applying write batch (write_pairs=" << put_batch.write_pairs().size() << "): "
            << put_batch.ShortDebugString();
    metrics()->IncrementBy(TabletCounters::kRowsInserted, put_batch.write_pairs().size());
  }

  return ApplyOperation(
      *operation, write_request.batch_idx(), put_batch, apply_to_storages, skip_opid_update,
      docdb::XClusterTargetApplied(write_request.xcluster_target_applied()));
}

Status Tablet::UpdateOpIdForOperation(WriteOperation* operation) {
  SCHECK(
      operation->consensus_round() && operation->consensus_round()->replicate_msg(), IllegalState,
      "Operation is not a consensus round");
  docdb::ConsensusFrontiers frontiers;
  set_op_id(operation->op_id(), &frontiers);
  return intents_db_->UpdateFrontiers(frontiers);
}

Status Tablet::ApplyOperation(
    const Operation& operation, int64_t batch_idx, const docdb::LWKeyValueWriteBatchPB& write_batch,
    const docdb::StorageSet& apply_to_storages, bool skip_opid_update,
    docdb::XClusterTargetApplied xcluster_target_applied) {
  VLOG_WITH_FUNC(4)
      << "operation: " << AsString(operation) << ", batch_idx: " << batch_idx << ", write_batch: "
      << AsString(write_batch) << ", apply_to_storages: " << AsString(apply_to_storages);

  // The write_hybrid_time is MVCC timestamp to be applied to the records in the batch. This will be
  // different from batch_hybrid_time in cases like xcluster and index backfill.
  auto write_hybrid_time = operation.WriteHybridTime();
  auto batch_hybrid_time = operation.hybrid_time();

  docdb::ConsensusFrontiers frontiers;
  // Even if we have an external hybrid time, use the local commit hybrid time in the consensus
  // frontier.
  InitFrontiers(
    skip_opid_update ? OpId() : operation.op_id(), batch_hybrid_time,
      /* commit_ht= */ HybridTime::kInvalid, frontiers);
  auto ttl = write_batch.has_ttl() ? MonoDelta::FromNanoseconds(write_batch.ttl())
                                   : dockv::ValueControlFields::kMaxTtl;
  frontiers.Largest().set_max_value_level_ttl_expiration_time(
      dockv::FileExpirationFromValueTTL(batch_hybrid_time, ttl));
  for (const auto& p : write_batch.table_schema_version()) {
    // Since new frontiers does not contain schema version just add it there.
    auto table_id = p.table_id().empty()
        ? Uuid::Nil() : VERIFY_RESULT(Uuid::FromSlice(p.table_id()));
    frontiers.Smallest().AddSchemaVersion(table_id, p.schema_version());
    frontiers.Largest().AddSchemaVersion(table_id, p.schema_version());
  }
  return ApplyKeyValueRowOperations(
      batch_idx, write_batch, frontiers, write_hybrid_time, batch_hybrid_time, apply_to_storages,
      xcluster_target_applied);
}

Status Tablet::WriteTransactionMetadataUpdate(
    OpId op_id, HybridTime write_hybrid_time, Slice transaction_id,
    const LWTransactionMetadataPB& metadata_update) {
  if (!FLAGS_enable_transaction_metadata_update) {
    return Status::OK();
  }

  docdb::ConsensusFrontiers frontiers;
  InitFrontiers(op_id, write_hybrid_time, /*commit_ht=*/HybridTime::kInvalid, frontiers);

  docdb::TransactionMetadataUpdateWriter writer(transaction_id, write_hybrid_time, metadata_update);
  rocksdb::WriteBatch write_batch;
  write_batch.SetDirectWriter(&writer);

  RequestScope request_scope = VERIFY_RESULT(CreateRequestScope(/* allow_when_closing= */ true));
  WriteToRocksDB(frontiers, &write_batch, StorageDbType::kIntents);
  if (auto duration = write_batch.GetWriteGroupJoinDuration().ToMicroseconds()) {
    metrics_->Increment(TabletEventStats::kIntentDbWriteThreadJoinDuration, duration);
  }

  return Status::OK();
}

Status Tablet::WriteTransactionalBatch(
    int64_t batch_idx, const docdb::LWKeyValueWriteBatchPB& put_batch, HybridTime hybrid_time,
    const storage::UserFrontiers& frontiers) {
  auto transaction_id = VERIFY_RESULT(
      FullyDecodeTransactionId(put_batch.transaction().transaction_id()));

  bool store_metadata = false;
  if (put_batch.transaction().has_isolation()) {
    // Store transaction metadata (status tablet, isolation level etc.)
    auto metadata = VERIFY_RESULT(TransactionMetadata::FromPB(put_batch.transaction()));
    auto add_result = transaction_participant()->Add(metadata, hybrid_time);
    if (!add_result.ok()) {
      return add_result.status();
    }
    store_metadata = add_result.get();
  }
  boost::container::small_vector<uint8_t, 16> encoded_replicated_batch_idx_set;
  auto prepare_batch_data = VERIFY_RESULT(transaction_participant()->PrepareBatchData(
      transaction_id, batch_idx, &encoded_replicated_batch_idx_set,
      !put_batch.write_pairs().empty()));
  if (!prepare_batch_data) {
    // If metadata is missing it could be caused by aborted and removed transaction.
    // In this case we should not add new intents for it.
    return CreateAbortedStatus(
        "Transaction metadata missing: $0, looks like it was just aborted", transaction_id);
  }

  auto isolation_level = prepare_batch_data->first;
  auto& last_batch_data = prepare_batch_data->second;

  const dockv::SkipPrefixLocks skip_prefix_locks = put_batch.transaction().skip_prefix_locks() ?
      dockv::SkipPrefixLocks::kTrue : dockv::SkipPrefixLocks::kFalse;
  docdb::TransactionalWriter writer(
      put_batch, hybrid_time, transaction_id, isolation_level,
      dockv::PartialRangeKeyIntents(metadata_->UsePartialRangeKeyIntents()),
      Slice(encoded_replicated_batch_idx_set.data(), encoded_replicated_batch_idx_set.size()),
      last_batch_data.next_write_id, this, skip_prefix_locks);
  if (store_metadata) {
    writer.SetMetadataToStore(&put_batch.transaction());
  }
  rocksdb::WriteBatch write_batch;
  write_batch.SetDirectWriter(&writer);
  RequestScope request_scope = VERIFY_RESULT(CreateRequestScope(/* allow_when_closing= */ true));

  WriteToRocksDB(frontiers, &write_batch, StorageDbType::kIntents);

  const auto duration = write_batch.GetWriteGroupJoinDuration();
  if (duration > MonoDelta::kZero) {
    // Track only if the duration is positive so we know how many write has non-zero duration.
    metrics_->Increment(TabletEventStats::kIntentDbWriteThreadJoinDuration,
                        duration.ToMicroseconds());
  }

  last_batch_data.hybrid_time = hybrid_time;
  last_batch_data.next_write_id = writer.intra_txn_write_id();
  transaction_participant()->BatchReplicated(transaction_id, last_batch_data);

  return Status::OK();
}

Status Tablet::ApplyKeyValueRowOperations(
    int64_t batch_idx, const docdb::LWKeyValueWriteBatchPB& put_batch,
    docdb::ConsensusFrontiers& frontiers, HybridTime write_hybrid_time,
    HybridTime batch_hybrid_time, const docdb::StorageSet& apply_to_storages,
    docdb::XClusterTargetApplied xcluster_target_applied) {
  if (put_batch.write_pairs().empty() && put_batch.read_pairs().empty() &&
      put_batch.lock_pairs().empty() && put_batch.apply_external_transactions().empty()) {
    return Status::OK();
  }

  // Could return failure only for cases where it is safe to skip applying operations to DB.
  // For instance where aborted transaction intents are written.
  // In all other cases we should crash instead of skipping apply.

  if (put_batch.has_transaction()) {
    RETURN_NOT_OK(WriteTransactionalBatch(batch_idx, put_batch, write_hybrid_time, frontiers));
  } else {
    // Searches skip the row check of index candidates until the tablet has a vector deletion, so
    // it is recorded before the vectors replacing the deleted ones reach the indexes.
    if (put_batch.has_delete_vector_ids() && !vector_indexes_->has_vector_deletion()) {
      vector_indexes_->SetHasVectorDeletion();
    }
    // See comments for PrepareExternalWriteBatch.
    rocksdb::WriteBatch intents_write_batch;
    docdb::NonTransactionalBatchWriter batcher(
        put_batch, write_hybrid_time, batch_hybrid_time, intents_db_.get(), &intents_write_batch,
        key_bounds_, GetSchemaPackingProvider(), frontiers, vector_indexes_->List().impl(),
        apply_to_storages, table_type(), &can_advance_intents_flush_op_id_,
        xcluster_target_applied);

    rocksdb::WriteBatch regular_write_batch;
    regular_write_batch.SetDirectWriter(&batcher);
    WriteToRocksDB(frontiers, &regular_write_batch, StorageDbType::kRegular);
    // External-intent table tombstones: second notify after the memtable publish so a concurrent
    // IntentAwareIterator miss cannot re-cache "no tombstone" under the raised watermark
    // (see NonTransactionalBatchWriter::FlushPendingTableTombstoneNotifies).
    batcher.FlushPendingTableTombstoneNotifies();

    if (!vector_indexes_->has_vector_deletion() &&
        frontiers.Largest().has_vector_deletion()) {
      vector_indexes_->SetHasVectorDeletion();
    }

    if (intents_write_batch.Count() != 0) {
      TEST_SYNC_POINT("Tablet::ApplyKeyValueRowOperations:BeforeIntentsWrite");
      if (PREDICT_FALSE(RandomActWithProbability(
              FLAGS_TEST_inject_delay_before_external_intents_write_probability))) {
        const auto delay_ms = RandomUniformInt<uint64>(
            0, FLAGS_TEST_inject_delay_before_external_intents_write_max_ms);
        LOG_WITH_PREFIX(INFO) << "TEST: injecting " << delay_ms
                              << " ms delay before external intents write";
        SleepFor(MonoDelta::FromMilliseconds(delay_ms));
      }
      if (!metadata_->IsUnderXClusterReplication()) {
        RETURN_NOT_OK(metadata_->SetIsUnderXClusterReplicationAndFlush(true));
      }
      WriteToRocksDB(frontiers, &intents_write_batch, StorageDbType::kIntents);
    }

    if (snapshot_coordinator_) {
      for (const auto& pair : put_batch.write_pairs()) {
        WARN_NOT_OK(snapshot_coordinator_->ApplyWritePair(pair.key(), pair.value()),
                    "ApplyWritePair failed");
      }
    }
  }

  return Status::OK();
}

void Tablet::WriteToRocksDB(
    const storage::UserFrontiers& frontiers,
    rocksdb::WriteBatch* write_batch,
    docdb::StorageDbType storage_db_type) {
  rocksdb::DB* dest_db = nullptr;
  switch (storage_db_type) {
    case StorageDbType::kRegular: dest_db = regular_db_.get(); break;
    case StorageDbType::kIntents: dest_db = intents_db_.get(); break;
  }

  write_batch->SetFrontiers(&frontiers);

  // We are using Raft replication index for the RocksDB sequence number for
  // all members of this write batch.
  rocksdb::WriteOptions write_options;
  InitRocksDBWriteOptions(&write_options);

  std::optional<docdb::DocWriteBatchFormatter> formatter;
  if (FLAGS_TEST_docdb_log_write_batches) {
    formatter.emplace(
        storage_db_type, BinaryOutputFormat::kEscapedAndHex, WriteBatchOutputFormat::kArrow,
        "  " + LogPrefix(storage_db_type), &GetSchemaPackingProvider());
    write_batch->SetHandlerForLogging(&*formatter);
  }

  auto rocksdb_write_status = dest_db->Write(write_options, write_batch);
  if (!rocksdb_write_status.ok()) {
    LOG_WITH_PREFIX(FATAL)
        << "Failed to write a batch with " << write_batch->Count()
        << " indirect operations into RocksDB, frontiers: " << AsString(frontiers)
        << ": " << rocksdb_write_status;
  }

  // The flag may be flipped concurrently, so check whether the formatter was created.
  if (formatter) {
    std::ostringstream oss;
    oss << "Wrote " << formatter->Count()
      << " key/value pairs to " << storage_db_type
      << " RocksDB:\n" << formatter->str();
    LOG_WITH_PREFIX(INFO) << oss.str();
    if (!FLAGS_TEST_file_to_dump_docdb_writes.empty()) {
      const std::string desc =
        storage_db_type == StorageDbType::kIntents ? "intent_write" : "regular_write";
      WARN_NOT_OK(TEST_DumpStringToFile(
          desc, oss.str(), FLAGS_TEST_file_to_dump_docdb_writes), "failed to dump");
    }
  }
}

//--------------------------------------------------------------------------------------------------
// Redis Request Processing.
Status Tablet::HandleRedisReadRequest(const docdb::ReadOperationData& read_operation_data,
                                      const RedisReadRequestMsg& redis_read_request,
                                      RedisResponseMsg* response) {
  // TODO: move this locking to the top-level read request handler in TabletService.
  auto scoped_read_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart(
      read_operation_data.deadline);
  RETURN_NOT_OK(scoped_read_operation);

  ScopedTabletMetricsLatencyTracker metrics_tracker(
      metrics_.get(), TabletEventStats::kQlReadLatency);

  docdb::RedisReadOperation doc_op(redis_read_request, *response, doc_db(), read_operation_data);
  RETURN_NOT_OK(doc_op.Execute());
  return Status::OK();
}

bool IsSchemaVersionCompatible(
    SchemaVersion current_version, SchemaVersion request_version,
    bool compatible_with_previous_version) {
  if (request_version == current_version) {
    return true;
  }

  if (compatible_with_previous_version && request_version == current_version + 1) {
    DVLOG(1) << (FLAGS_yql_allow_compatible_schema_versions ? "A" : "Not a")
             << "ccepting request that is ahead of us by 1 version";
    return FLAGS_yql_allow_compatible_schema_versions;
  }

  return false;
}

//--------------------------------------------------------------------------------------------------
// CQL Request Processing.
Status Tablet::HandleQLReadRequest(
    const docdb::ReadOperationData& read_operation_data,
    const QLReadRequestMsg& ql_read_request,
    const TransactionMetadataMsg& transaction_metadata,
    QLReadRequestResult* result,
    WriteBuffer* rows_data) {
  auto scoped_read_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart(
      read_operation_data.deadline);
  RETURN_NOT_OK(scoped_read_operation);

  MetricsScope metrics_scope(*metrics_, *regulardb_statistics_, *intentsdb_statistics_);

  ScopedTabletMetricsLatencyTracker metrics_tracker(
      metrics_scope.metrics(), TabletEventStats::kQlReadLatency);

  docdb::QLRocksDBStorage storage{
      LogPrefix(), doc_db(metrics_scope.metrics()), encoded_partition_bounds_};

  bool schema_version_compatible = IsSchemaVersionCompatible(
      metadata()->primary_table_schema_version(), ql_read_request.schema_version(),
      ql_read_request.is_compatible_with_previous_version());

  Status status;
  if (schema_version_compatible) {
    Result<TransactionOperationContext> txn_op_ctx =
        CreateTransactionOperationContext(transaction_metadata, /* is_ysql_catalog_table */ false);
    RETURN_NOT_OK(txn_op_ctx);
    status = AbstractTablet::HandleQLReadRequest(
        read_operation_data.WithStatistics(metrics_scope.statistics()), ql_read_request,
        *txn_op_ctx, storage, scoped_read_operation, result, rows_data);

    schema_version_compatible = IsSchemaVersionCompatible(
        metadata()->primary_table_schema_version(), ql_read_request.schema_version(),
        ql_read_request.is_compatible_with_previous_version());
  }

  if (!schema_version_compatible) {
    DVLOG(1) << "Setting status for read as YQL_STATUS_SCHEMA_VERSION_MISMATCH";
    result->response = result->response->arena().NewArenaObject<LWQLResponsePB>();
    result->response->set_status(QLResponsePB::YQL_STATUS_SCHEMA_VERSION_MISMATCH);
    result->response->dup_error_message(Format(
        "schema version mismatch for table $0: expected $1, got $2 (compt with prev: $3)",
        metadata()->table_id(),
        metadata()->primary_table_schema_version(),
        ql_read_request.schema_version(),
        ql_read_request.is_compatible_with_previous_version()));
    return Status::OK();
  }

  return status;
}

Status Tablet::CreatePagingStateForRead(const QLReadRequestMsg& ql_read_request,
                                        const size_t row_count,
                                        QLResponseMsg* response) const {

  // If the response does not have a next partition key, it means we are done reading the current
  // tablet. But, if the request does not have the hash columns set, this must be a table-scan,
  // so we need to decide if we are done or if we need to move to the next tablet.
  // If we did not reach the:
  //   1. max number of results (LIMIT clause -- if set)
  //   2. end of the table (this was the last tablet)
  //   3. max partition key (upper bound condition using 'token' -- if set)
  // we set the paging state to point to the exclusive end partition key of this tablet, which is
  // the start key of the next tablet).
  if (ql_read_request.hashed_column_values().empty() &&
      !response->paging_state().has_next_partition_key()) {
    // Check we did not reach the results limit.
    // If return_paging_state is set, it means the request limit is actually just the page size.
    if (!ql_read_request.has_limit() ||
        row_count < ql_read_request.limit() ||
        ql_read_request.return_paging_state()) {

      // Check we did not reach the last tablet.
      const string& next_partition_key = metadata_->partition()->partition_key_end();
      if (!next_partition_key.empty()) {
        uint16_t next_hash_code = dockv::PartitionSchema::DecodeMultiColumnHashValue(
            next_partition_key);

        // Check we did not reach the max partition key.
        if (!ql_read_request.has_max_hash_code() ||
            next_hash_code <= ql_read_request.max_hash_code()) {
          response->mutable_paging_state()->dup_next_partition_key(next_partition_key);
        }
      }
    }
  }

  // If there is a paging state, update the total number of rows read so far.
  if (response->has_paging_state()) {
    response->mutable_paging_state()->set_total_num_rows_read(
        ql_read_request.paging_state().total_num_rows_read() + row_count);
  }
  return Status::OK();
}

//--------------------------------------------------------------------------------------------------
// PGSQL Request Processing.
//--------------------------------------------------------------------------------------------------
Status Tablet::HandlePgsqlReadRequest(
    const docdb::ReadOperationData& read_operation_data,
    bool is_explicit_request_read_time,
    const TableInfoPtr& table_info,
    const PgsqlReadRequestMsg& pgsql_read_request,
    const TransactionMetadataMsg& transaction_metadata,
    const SubTransactionMetadataMsg& subtransaction_metadata,
    PgsqlReadRequestResult* result) {

  TRACE(LogPrefix());
  auto scoped_read_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart(
      read_operation_data.deadline);
  RETURN_NOT_OK(scoped_read_operation);

  YSQLMetricsScope metrics_scope(
      *metrics_, *regulardb_statistics_, *intentsdb_statistics_,
      pgsql_read_request.metrics_capture(), *result->response);

  return DoHandlePgsqlReadRequest(
      &scoped_read_operation, metrics_scope.metrics(),
      read_operation_data.WithStatistics(metrics_scope.statistics()),
      is_explicit_request_read_time, *table_info, pgsql_read_request, transaction_metadata,
      subtransaction_metadata, result);
}

Status Tablet::DoHandlePgsqlReadRequest(
    ScopedRWOperation* scoped_read_operation,
    TabletMetrics* metrics,
    const docdb::ReadOperationData& read_operation_data,
    bool is_explicit_request_read_time,
    const TableInfo& table_info,
    const PgsqlReadRequestMsg& pgsql_read_request,
    const TransactionMetadataMsg& transaction_metadata,
    const SubTransactionMetadataMsg& subtransaction_metadata,
    PgsqlReadRequestResult* result) {
  ScopedTabletMetricsLatencyTracker metrics_tracker(
      metrics, TabletEventStats::kQlReadLatency);

  docdb::QLRocksDBStorage storage{LogPrefix(), doc_db(metrics), encoded_partition_bounds_};

  if (pgsql_read_request.is_aggregate()) {
    TEST_SYNC_POINT("Tablet::DoHandlePgsqlReadRequest::Aggregate");
  }

  Status status;
  if (pgsql_read_request.has_get_tablet_key_ranges_request()) {
    status = ProcessPgsqlGetTableKeyRangesRequest(pgsql_read_request, result);
  } else {
    auto txn_op_ctx = VERIFY_RESULT(CreateTransactionOperationContext(
        transaction_metadata,
        table_info.schema().table_properties().is_ysql_catalog_table(),
        &subtransaction_metadata));

    docdb::DocVectorIndexPtr vector_index;
    TableId index_table_id;
    if (pgsql_read_request.has_index_request()) {
      index_table_id = pgsql_read_request.index_request().table_id();
      if (pgsql_read_request.index_request().has_vector_idx_options()) {
        vector_index = vector_indexes_->IndexForTable(index_table_id);
      }
#ifndef NDEBUG
    } else if (vector_indexes_->TEST_HasIndexes()) {
      CHECK(!TEST_fail_on_seq_scan_with_vector_indexes ||
            pgsql_read_request.has_ybctid_column_value()) << pgsql_read_request.ShortDebugString();
#endif
    }
    auto index_doc_read_context = !index_table_id.empty()
        ? VERIFY_RESULT(GetDocReadContext(index_table_id)) : nullptr;
    // partition() locks data_mutex_ and copies a shared_ptr: skip it for reads that don't need it.
    const auto& scan_request =
        index_doc_read_context ? pgsql_read_request.index_request() : pgsql_read_request;

    docdb::PgsqlReadOperationData data = {
      .read_operation_data = read_operation_data,
      .is_explicit_request_read_time = is_explicit_request_read_time,
      .request = pgsql_read_request,
      .doc_read_context = *table_info.doc_read_context,
      .index_doc_read_context = index_doc_read_context.get(),
      .txn_op_context = txn_op_ctx,
      .ql_storage = storage,
      .pending_op = *scoped_read_operation,
      .vector_index = vector_index,
      .table_has_vector_deletion = vector_indexes().has_vector_deletion(),
      .partition = scan_request.has_column_lists() ? metadata_->partition() : nullptr,
    };

    status = ProcessPgsqlReadRequest(data, result);
  }

  // Assert the table is a Postgres table.
  DCHECK_EQ(table_info.table_type, TableType::PGSQL_TABLE_TYPE);
  if (table_info.schema_version != pgsql_read_request.schema_version()) {
    result->response->Clear();
    result->response->set_status(PgsqlResponsePB::PGSQL_STATUS_SCHEMA_VERSION_MISMATCH);
    result->response->dup_error_message(
        Format("schema version mismatch for table $0: expected $1, got $2",
               table_info.table_id,
               table_info.schema_version,
               pgsql_read_request.schema_version()));
    return Status::OK();
  }

  return status;
}

// Find out if the request's scope is limited to only one tablet "permanently".
// That means, the request has already been fulfilled, or request is conditioned to
// a "non-splittable" area of the tablet.
bool Tablet::MayTargetMultipleTablets(
    const PgsqlReadRequestMsg& pgsql_read_request, size_t row_count) const {
  // Request is for ybctids and all they are processed
  size_t ybctid_count = pgsql_read_request.batch_arguments_size();
  // TODO The ybctid_column_value may be removed as well as this block
  // See https://github.com/yugabyte/yugabyte-db/issues/28017 for details
  if (ybctid_count == 0 &&
      !pgsql_read_request.ybctid_column_value().value().binary_value().empty()) {
    ybctid_count = 1;
  }
  if (ybctid_count > 0 && ybctid_count == row_count) {
    return false;
  }
  // Request was for specific number of rows, now completed.
  // TODO may not be needed, see https://github.com/yugabyte/yugabyte-db/issues/28018
  if (!pgsql_read_request.return_paging_state() &&
      pgsql_read_request.has_limit() && row_count == pgsql_read_request.limit()) {
    return false;
  }
  // Cases when request can't span onto multiple tablets:
  // - colocated;
  // - has partition_column_values (we currently don't allow partial partition_column_values, so it
  // actually means "full partition_column_values", or specific hash code, in other words);
  // - range partitioned and has full range_column_values, or specific PK value.
  if (schema()->is_colocated()) {
    return false;
  }
  if (!pgsql_read_request.partition_column_values().empty()) {
    return false;
  }
  if (schema()->num_hash_key_columns() == 0 &&
      schema()->num_range_key_columns() ==
          implicit_cast<size_t>(pgsql_read_request.range_column_values_size())) {
    return false;
  }
  return true;
}

// Find if the next partition is in the read scope, so the scan should (eventually) switch
// partitions. Return pointer to the partition key if it is, nullptr otherwise.
const std::string* Tablet::NextReadPartitionKey(
    const PgsqlReadRequestMsg& pgsql_read_request) const {
  const auto& partition_key =
      pgsql_read_request.is_forward_scan()
          ? metadata_->partition()->partition_key_end()
          : metadata_->partition()->partition_key_start();
  if (partition_key.empty()) {
    return nullptr;
  }
  if (pgsql_read_request.is_forward_scan()) {
    // Scan bound by hash code (always inclusive)
    if (schema()->num_hash_key_columns() > 0) {
      if (pgsql_read_request.has_max_hash_code()) {
        auto hash_code = dockv::PartitionSchema::DecodeMultiColumnHashValue(partition_key);
        if (pgsql_read_request.max_hash_code() < hash_code) {
          return nullptr;
        }
      }
    } else if (pgsql_read_request.has_upper_bound()) {
      if (pgsql_read_request.upper_bound().is_inclusive()) {
        if (pgsql_read_request.upper_bound().key() < partition_key) {
          return nullptr;
        }
      } else { // exclusive
        if (pgsql_read_request.upper_bound().key() <= partition_key) {
          return nullptr;
        }
      }
    }
  } else { // backward
    if (schema()->num_hash_key_columns() > 0) {
      if (pgsql_read_request.has_hash_code()) {
        auto hash_code = dockv::PartitionSchema::DecodeMultiColumnHashValue(partition_key);
        if (pgsql_read_request.hash_code() >= hash_code) {
          return nullptr;
        }
      }
    } else if (pgsql_read_request.has_lower_bound() &&
               pgsql_read_request.lower_bound().key() >= partition_key) {
      return nullptr;
    }
  }
  // No applicable bound, the partition key is in the read range
  return &partition_key;
}

bool Tablet::SwitchToNextTablet(
    const PgsqlReadRequestMsg& pgsql_read_request, const PgsqlResponseMsg& response) const {
  if (response.has_paging_state()) {
    const auto& paging_state = response.paging_state();
    VLOG_WITH_FUNC(3) << "Paging state: " << paging_state.ShortDebugString();
    return !paging_state.has_next_partition_key();
  }
  return true;
}

namespace {

void SetBackfillSpecForYsqlBackfill(
    const PgsqlReadRequestMsg& pgsql_read_request,
    const size_t& row_count,
    PgsqlResponseMsg* response) {
  PgsqlBackfillSpecPB in_spec;
  in_spec.ParseFromString(a2b_hex(pgsql_read_request.backfill_spec()));

  auto limit = in_spec.limit();
  PgsqlBackfillSpecPB out_spec;
  out_spec.set_limit(limit);
  out_spec.set_count(in_spec.count() + static_cast<uint64_t>(row_count));
  response->set_is_backfill_batch_done(!response->has_paging_state());
  if (out_spec.count() >= limit) {
    // Hint postgres to stop scanning now. And set up the
    // next_row_key based on the paging state.
    if (response->has_paging_state()) {
      const auto& next_row_key = response->paging_state().next_row_key();
      out_spec.set_next_row_key(next_row_key.data(), next_row_key.size());
    }
    response->set_is_backfill_batch_done(true);
  }

  VLOG(2) << "Got input spec { " << in_spec.ShortDebugString()
          << " } set output spec { " << out_spec.ShortDebugString()
          << " } batch_done=" << response->is_backfill_batch_done();
  string serialized_pb;
  out_spec.SerializeToString(&serialized_pb);
  response->dup_backfill_spec(b2a_hex(serialized_pb));
}

}  // namespace

Status Tablet::CreatePagingStateForRead(const PgsqlReadRequestMsg& pgsql_read_request,
                                        const size_t row_count,
                                        PgsqlResponseMsg* response) const {
  // Paging state may already be set by DocDB to resume scan of the local partition.
  // Here we check if the request needs to switch to other partition. If DocDB haven't set the
  // paging state the switch should happen now, so facilitate it.
  // Hint PgGate about possible future partition switch by setting current_partition_end.
  if (MayTargetMultipleTablets(pgsql_read_request, row_count)) {
    const auto* next_partition_key = NextReadPartitionKey(pgsql_read_request);
    if (next_partition_key) {
      if (SwitchToNextTablet(pgsql_read_request, *response)) {
        response->mutable_paging_state()->dup_next_partition_key(*next_partition_key);
      }
      response->mutable_paging_state()->dup_next_tablet_bound(*next_partition_key);
    }
  }

  // Next partition/row key hasn't been added, neither by the DocDB nor by the above logic, remove
  // the paging state to prevent further pagination.
  if (response->has_paging_state() &&
      !response->paging_state().has_next_partition_key() &&
      !response->paging_state().has_next_row_key()) {
    response->clear_paging_state();
  }

  // If there is a paging state, update the total number of rows read so far.
  if (response->has_paging_state()) {
    response->mutable_paging_state()->set_total_num_rows_read(
        pgsql_read_request.paging_state().total_num_rows_read() + row_count);
  }

  if (pgsql_read_request.is_for_backfill()) {
    // BackfillSpec is used to implement "paging" across multiple BackfillIndex
    // rpcs from the master.
    SetBackfillSpecForYsqlBackfill(pgsql_read_request, row_count, response);
  }
  return Status::OK();
}

//--------------------------------------------------------------------------------------------------

void Tablet::AcquireLocksAndPerformDocOperations(std::unique_ptr<WriteQuery> query) {
  TRACE(__func__);
  if (table_type_ == TableType::TRANSACTION_STATUS_TABLE_TYPE) {
    query->Cancel(
        STATUS(NotSupported, "Transaction status table does not support write"));
    return;
  }

  WriteQuery::Execute(std::move(query));
}

Result<size_t> Tablet::EvictTableReaders() {
  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  size_t evicted = 0;
  for (auto* db : {regular_db_.get(), intents_db_.get()}) {
    if (db) {
      evicted += db->EvictTableReaders();
    }
  }
  return evicted;
}

Status Tablet::Flush(
    FlushMode mode, FlushFlags flags, int64_t ignore_if_flushed_after_tick,
    rocksdb::FlushReason rocksdb_flush_reason) {
  TRACE_EVENT0("tablet", "Tablet::Flush");

  ScopedRWOperation pending_op;
  if (!HasFlags(flags, FlushFlags::kNoScopedOperation)) {
    pending_op = CreateScopedRWOperationBlockingRocksDbShutdownStart();
    // A background flush (e.g. from TabletMemoryManager) legitimately races with shutdown of the
    // tablet it picked, and its caller just logs the returned error.
    LOG_IF(DFATAL, !pending_op.ok() && !IsShutdownRequested())
        << "CreateScopedRWOperationBlockingRocksDbShutdownStart failed";
    RETURN_NOT_OK(pending_op);
  }

  // A failed vector index flush is returned last, so it does not keep the RocksDB flushes, e.g.
  // the memory manager's, from running.
  VectorIndexList vector_indexes_list;
  Status vector_indexes_flush_status;
  if (HasFlags(flags, FlushFlags::kVectorIndexes)) {
    vector_indexes_list = vector_indexes_->List();
    vector_indexes_flush_status = vector_indexes_list.Flush();
    // VectorIndexList::Flush skips indexes that are shutting down. A caller holding a blocking
    // operation only sees that for a dropped index, but one holding a non-blocking operation, e.g.
    // DoCleanupIntentFiles, can race tablet shutdown, which stops the indexes before pausing such
    // operations. Their unflushed vectors still need the log and the intents. StartShutdown marks
    // the tablet's indexes before stopping each one, so this check sees it.
    if (vector_indexes_flush_status.ok() && vector_indexes_->ShutdownStarted()) {
      vector_indexes_flush_status = STATUS_FORMAT(
          ShutdownInProgress, "$0Vector indexes are shutting down", LogPrefix());
    }
  }

  rocksdb::FlushOptions options(rocksdb_flush_reason);
  options.ignore_if_flushed_after_tick = ignore_if_flushed_after_tick;
  bool flush_intents = intents_db_ && HasFlags(flags, FlushFlags::kIntents);
  if (flush_intents) {
    options.wait = false;
    RETURN_NOT_OK(intents_db_->Flush(options));
  }

  if (HasFlags(flags, FlushFlags::kRegular) && regular_db_) {
    options.wait = mode == FlushMode::kSync;
    RETURN_NOT_OK(regular_db_->Flush(options));
  }

  if (mode == FlushMode::kSync) {
    if (flush_intents) {
      RETURN_NOT_OK(intents_db_->WaitForFlush());
    }
    RETURN_NOT_OK(vector_indexes_list.WaitForFlush());
  }

  return vector_indexes_flush_status;
}

Status Tablet::Flush(FlushMode mode, FlushFlags flags, rocksdb::FlushReason rocksdb_flush_reason) {
  return Flush(mode, flags, rocksdb::FlushOptions::kNeverIgnore, rocksdb_flush_reason);
}

Status Tablet::Flush(FlushMode mode, rocksdb::FlushReason rocksdb_flush_reason) {
  return Flush(
      mode, FlushFlags::kAllDbs, rocksdb::FlushOptions::kNeverIgnore, rocksdb_flush_reason);
}

Status Tablet::WaitForFlush() {
  TRACE_EVENT0("tablet", "Tablet::WaitForFlush");

  RETURN_NOT_OK(vector_indexes_->List().WaitForFlush());

  if (regular_db_) {
    RETURN_NOT_OK(regular_db_->WaitForFlush());
  }
  if (intents_db_) {
    RETURN_NOT_OK(intents_db_->WaitForFlush());
  }

  return Status::OK();
}

Status Tablet::FlushSuperblock(OnlyIfDirty only_if_dirty) {
  return metadata_->Flush(only_if_dirty);
}

Status Tablet::ImportData(const std::string& source_dir) {
  // We import only regular records, so don't have to deal with intents here.
  return regular_db_->Import(source_dir);
}

// We apply intents by iterating over whole transaction reverse index.
// Using value of reverse index record we find original intent record and apply it.
// After that we delete both intent record and reverse index record.
docdb::ApplyTransactionState Tablet::ApplyIntents(const TransactionApplyData& data) {
  VLOG_WITH_PREFIX_AND_FUNC(4) << data.transaction_id;

  HybridTime min_running_ht = transaction_participant_->MinRunningHybridTime();

  if (auto sleep = TEST_sleep_before_apply_intents_.load(std::memory_order_relaxed)) {
    std::this_thread::sleep_for(sleep.ToSteadyDuration());
  }
  // This flag enables tests to induce a situation where a transaction has committed but its intents
  // haven't yet moved to regular db for a sufficiently long period. For example, it can help a test
  // to reliably assert that conflict resolution/ concurrency control with a conflicting committed
  // transaction is done properly in the rare situation where the committed transaction's intents
  // are still in intents db and not yet in regular db.
  AtomicFlagSleepMs(&FLAGS_TEST_inject_sleep_before_applying_intents_ms);
  docdb::ConsensusFrontiers frontiers;
  InitFrontiers(data, frontiers);
  auto vector_indexes = vector_indexes_->List().impl();
  docdb::ApplyIntentsContextCompleteListener complete_listener;
  if (!vector_indexes_->has_vector_deletion()) {
    complete_listener = [this](const docdb::ConsensusFrontiers& frontiers) {
      if (frontiers.Largest().has_vector_deletion()) {
        vector_indexes_->SetHasVectorDeletion();
      }
    };
  }
  docdb::ApplyIntentsContext context(
      tablet_id(), data.transaction_id, data.apply_state, data.aborted, data.commit_ht, data.log_ht,
      min_running_ht, data.op_id, &key_bounds_, *metadata_, frontiers, intents_db_.get(),
      vector_indexes, data.apply_to_storages, data.resume_states.get(), table_type(),
      std::move(complete_listener));
  docdb::IntentsWriter intents_writer(
      data.apply_state ? data.apply_state->key : Slice(), min_running_ht,
      intents_db_.get(), &context);
  rocksdb::WriteBatch regular_write_batch;
  regular_write_batch.SetDirectWriter(&intents_writer);
  // data.hybrid_time contains transaction commit time.
  // We don't set transaction field of put_batch, otherwise we would write another bunch of intents.
  WriteToRocksDB(frontiers, &regular_write_batch, StorageDbType::kRegular);
  return context.apply_state();
}

docdb::ApplyResumeStatesPtr Tablet::ResumeStatesFromStorages(
    const docdb::StorageSet& storages, const SubtxnSet& aborted) {
  return vector_indexes_->ResumeStatesFromStorages(storages, aborted);
}

template <class Ids>
Status Tablet::RemoveIntentsImpl(
    const RemoveIntentsData& data, RemoveReason reason, const Ids& ids) {
  if (PREDICT_FALSE(FLAGS_TEST_skip_remove_intent)) {
    return Status::OK();
  }
  auto scoped_read_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  rocksdb::WriteBatch intents_write_batch;
  HybridTime min_running_ht = CHECK_NOTNULL(transaction_participant_)->MinRunningHybridTime();
  for (const auto& id : ids) {
    std::optional<docdb::ApplyTransactionState> apply_state;
    for (;;) {
      docdb::RemoveIntentsContext context(id, static_cast<uint8_t>(reason));
      docdb::IntentsWriter writer(
          apply_state ? apply_state->key : Slice(), min_running_ht, intents_db_.get(), &context);
      intents_write_batch.SetDirectWriter(&writer);
      docdb::ConsensusFrontiers frontiers;
      InitFrontiers(data, frontiers);
      WriteToRocksDB(frontiers, &intents_write_batch, StorageDbType::kIntents);

      const auto duration = intents_write_batch.GetWriteGroupJoinDuration();
      if (duration > MonoDelta::kZero) {
        // Track only if the duration is positive so we know how many write has non-zero duration.
        metrics_->Increment(TabletEventStats::kIntentDbRemoveThreadJoinDuration,
                            duration.ToMicroseconds());
      }

      if (!context.apply_state().active()) {
        break;
      }

      apply_state = std::move(context.apply_state());
      intents_write_batch.Clear();

      AtomicFlagSleepMs(&FLAGS_apply_intents_task_injected_delay_ms);
    }
  }
  DEBUG_ONLY_TEST_SYNC_POINT("Tablet::RemoveIntentsImpl");
  return Status::OK();
}

Status Tablet::RemoveAdvisoryLock(
      const TransactionId& transaction_id, const Slice& key,
      const dockv::IntentTypeSet& intent_types, rocksdb::DirectWriteHandler& handler) {
  VLOG_WITH_PREFIX_AND_FUNC(4) << "Transaction " << transaction_id
      << " is going to release lock "<< key.ToDebugString()
      << " with type " << yb::ToString(intent_types);
  auto scoped_read_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  RSTATUS_DCHECK(
      transaction_participant_, IllegalState, "Transaction participant is not initialized");
  HybridTime min_running_ht = transaction_participant_->MinRunningHybridTime();
  std::optional<docdb::ApplyTransactionState> apply_state;
  dockv::KeyBytes advisory_lock_key(key);
  advisory_lock_key.AppendKeyEntryType(dockv::KeyEntryType::kIntentTypeSet);
  advisory_lock_key.AppendIntentTypeSet(intent_types);
  docdb::RemoveIntentsContext context(transaction_id, static_cast<uint8_t>(RemoveReason::kUnlock));
  docdb::IntentsWriter writer(
      Slice(), min_running_ht,
      intents_db_.get(), &context, /* ignore_metadata= */ true, advisory_lock_key);
  RETURN_NOT_OK(writer.Apply(handler));
  LOG_IF(DFATAL, !writer.key_applied()) << "Lock not found for " << key.ToDebugString();
  // TODO (advisory-locks): The waiters would get scheduled for resumption (async), but the required
  // shared in-memory locks are still held by this request. Don't see a better way of signaling the
  // wait-queue on all peers post a session level advisory unlock request for now.
  transaction_participant_->ForceRefreshWaitersForBlocker(transaction_id);
  return Status::OK();
}

Status Tablet::RemoveAdvisoryLocks(const TransactionId& id, rocksdb::DirectWriteHandler& handler) {
  auto scoped_read_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  RSTATUS_DCHECK(transaction_participant_, IllegalState,
                 "Transaction participant is not initialized");
  HybridTime min_running_ht = transaction_participant_->MinRunningHybridTime();
  std::optional<docdb::ApplyTransactionState> apply_state;
  for (;;) {
    docdb::RemoveIntentsContext context(id, static_cast<uint8_t>(RemoveReason::kUnlock));
    docdb::IntentsWriter writer(
        apply_state ? apply_state->key : Slice(), min_running_ht, intents_db_.get(), &context,
        /* ignore_metadata */ true);
    RETURN_NOT_OK(writer.Apply(handler));

    if (!context.apply_state().active()) {
      break;
    }
    apply_state = std::move(context.apply_state());
  }
  // TODO (advisory-locks): The waiters would get scheduled for resumption (async), but the required
  // shared in-memory locks are still held by this request. Don't see a better way of signaling the
  // wait-queue on all peers post a session level advisory unlock request for now.
  transaction_participant_->ForceRefreshWaitersForBlocker(id);
  return Status::OK();
}

Status Tablet::RemoveIntents(
    const RemoveIntentsData& data, RemoveReason reason, const TransactionId& id) {
  return RemoveIntentsImpl(data, reason, std::initializer_list<TransactionId>{id});
}

Status Tablet::RemoveIntents(
    const RemoveIntentsData& data, RemoveReason reason, const TransactionIdSet& transactions) {
  return RemoveIntentsImpl(data, reason, transactions);
}

Status Tablet::WritePostApplyMetadata(std::span<const PostApplyTransactionMetadata> metadatas) {
  if (metadatas.empty()) {
    return Status::OK();
  }

  OpId min_op_id = OpId::Max();
  OpId max_op_id = OpId::Min();
  HybridTime min_ht;
  HybridTime max_ht;

  for (const auto& metadata : metadatas) {
    min_op_id = std::min(min_op_id, metadata.apply_op_id);
    max_op_id = std::max(max_op_id, metadata.apply_op_id);
    DCHECK(metadata.commit_ht) << metadata.ToString();
    for (auto ht : {metadata.commit_ht, metadata.log_ht}) {
      min_ht.MakeAtMost(ht);
      max_ht.MakeAtLeast(ht);
    }
  }

  docdb::ConsensusFrontiers frontiers;
  frontiers.Smallest().set_op_id(min_op_id);
  frontiers.Smallest().set_hybrid_time(min_ht);
  frontiers.Largest().set_op_id(max_op_id);
  frontiers.Largest().set_hybrid_time(max_ht);

  rocksdb::WriteBatch write_batch;
  docdb::PostApplyMetadataWriter writer(metadatas);
  write_batch.SetDirectWriter(&writer);

  WriteToRocksDB(frontiers, &write_batch, StorageDbType::kIntents);

  return Status::OK();
}

// We batch this as some tx could be very large and may not fit in one batch
Status Tablet::GetIntentsForCDC(
    const TransactionId& id, const SubtxnSet& aborted,
    std::vector<docdb::IntentKeyValueForCDC>* key_value_intents,
    docdb::ApplyTransactionState* stream_state) {
  auto scoped_read_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  docdb::ApplyTransactionState new_stream_state;

  new_stream_state = VERIFY_RESULT(docdb::GetIntentsBatchForCDC(
      id, &key_bounds_, stream_state, aborted, intents_db_.get(), key_value_intents));
  stream_state->key = new_stream_state.key;
  stream_state->write_id = new_stream_state.write_id;

  return Status::OK();
}

HybridTime Tablet::ApplierSafeTime(HybridTime min_allowed, CoarseTimePoint deadline) {
  // We could not use mvcc_ directly, because correct lease should be passed to it.
  auto safe_time = mvcc_.SafeTimeForFollower(min_allowed, deadline);
  return safe_time.ok() ? *safe_time : HybridTime::kInvalid;
}

Result<std::unique_ptr<docdb::YQLRowwiseIteratorIf>> Tablet::CreateCDCSnapshotIterator(
    const dockv::ReaderProjection& projection, const ReadHybridTime& time, const string& next_key,
    const TableId& table_id) {
  VLOG_WITH_PREFIX(2) << "The nextKey is " << next_key;

  dockv::KeyBytes encoded_next_key;
  if (!next_key.empty()) {
    dockv::SubDocKey start_sub_doc_key;
    dockv::KeyBytes start_key_bytes(next_key);
    RETURN_NOT_OK(start_sub_doc_key.FullyDecodeFrom(start_key_bytes.AsSlice()));
    encoded_next_key = start_sub_doc_key.doc_key().Encode();
    VLOG_WITH_PREFIX(2) << "The nextKey doc is " << encoded_next_key;
  }
  auto iter = VERIFY_RESULT(NewUninitializedDocRowIterator(
      projection, time, table_id, CoarseTimePoint::max(), AllowBootstrappingState::kFalse));
  RETURN_NOT_OK(iter->InitForTableType(table_type_, encoded_next_key));
  return std::move(iter);
}

Status Tablet::SetAllCDCRetentionBarriersUnlocked(
    int64 cdc_wal_index, OpId cdc_sdk_intents_op_id, MonoDelta cdc_sdk_op_id_expiration,
    HybridTime cdc_sdk_history_cutoff, bool require_history_cutoff, bool initial_retention_barrier,
    HybridTime min_start_ht_cdc_unstreamed_txns,
    CDCRetentionBarrierMoveSelector barrier_move_selector) {
  // WAL, History, Intents Retention
  RETURN_NOT_OK(metadata_->SetAllCDCRetentionBarriers(cdc_wal_index,
                                                      cdc_sdk_intents_op_id,
                                                      cdc_sdk_history_cutoff,
                                                      require_history_cutoff,
                                                      initial_retention_barrier,
                                                      barrier_move_selector));
  // Intents Retention setting on txn_participant
  // 1. cdc_sdk_intents_op_id - opid beyond which GC will not happen. This is same as what is
  // persisted in the tablet metadata above.
  // 2. cdc_sdk_op_id_expiration - time limit upto which intents barrier setting holds
  // 3. min_start_ht_cdc_unstreamed_txns - time up to which intents SST files retained for CDC can
  // be deleted, provided their maximum record time is earlier than this value.
  auto txn_participant = transaction_participant();
  if (barrier_move_selector.move_cdc_sdk_min_checkpoint_op_id && txn_participant) {
    const auto intents_op_id = metadata_->cdc_sdk_min_checkpoint_op_id();
    VLOG_WITH_PREFIX_AND_FUNC(1)
        << "Intents op id = " << intents_op_id << " (requested " << cdc_sdk_intents_op_id
        << "), intents opid retention duration = " << cdc_sdk_op_id_expiration
        << ", Minimum start time for CDC unstreamed txns from available gc log segments = "
        << min_start_ht_cdc_unstreamed_txns;
    txn_participant->SetIntentRetainOpIdAndTime(
        intents_op_id, cdc_sdk_op_id_expiration, min_start_ht_cdc_unstreamed_txns);
    if (FLAGS_cdc_immediate_transaction_cleanup) {
      CleanupIntentFiles();
    }
  }

  return Status::OK();
}

// Applies to both CDCSDK and XCluster streams attempting to set their initial
// retention barrier
Status Tablet::SetAllInitialCDCRetentionBarriers(
    log::Log* log, int64 cdc_wal_index, OpId cdc_sdk_intents_op_id,
    HybridTime cdc_sdk_history_cutoff, bool require_history_cutoff,
    CDCRetentionBarrierMoveSelector barrier_move_selector) {

  VLOG_WITH_PREFIX(1) << "CDC Retention barrier initialization request";
  std::lock_guard lock(cdcsdk_retention_barrier_lock_);

  cdcsdk_block_barrier_revision_start_time_ = MonoTime::Now();

  if (barrier_move_selector.move_cdc_min_replicated_index && log &&
      log->cdc_min_replicated_index() > cdc_wal_index) {
    log->set_cdc_min_replicated_index(cdc_wal_index);
  }
  auto intent_retention_duration =
      MonoDelta::FromMilliseconds(FLAGS_cdc_intent_retention_ms);

  auto min_start_ht_cdc_unstreamed_txns = GetMinStartHTCDCUnstreamedTxns(log);

  return SetAllCDCRetentionBarriersUnlocked(
      cdc_wal_index, cdc_sdk_intents_op_id, intent_retention_duration, cdc_sdk_history_cutoff,
      require_history_cutoff, true /* initial_retention_barrier */,
      min_start_ht_cdc_unstreamed_txns, barrier_move_selector);
}

// This is called From ChangeMetadaOperation::Apply during the
// creation of the CDCSDK stream and also possibly during Tablet Bootstrap.
//
// One thing to note here is that the retention barrier on the consensus layer
// is not set in both these situations. This is no different from the
// current behaviour during Tablet Bootstrap. This is alright since
// that is only for the Log Cache's eviction policy. The Cache will reload
// from the Log segments if there is a cache miss.
//
// Here, a stream is setting its initial retention barrier on the tablet.
// It will be conservative. That is, it will reset the barrier only if
// the current barrier is ahead of its requirement. If there is already
// another slower consumer with a stricter barrier requirement, that
// will be left alone and the barrier will not be reset.
Status Tablet::SetAllInitialCDCSDKRetentionBarriers(
    log::Log* log, OpId cdc_sdk_op_id, HybridTime cdc_sdk_history_cutoff,
    bool require_history_cutoff) {

  VLOG_WITH_PREFIX(1) << "CDCSDK Retention barrier initialization request";
  RETURN_NOT_OK(SetAllInitialCDCRetentionBarriers(
      log, cdc_sdk_op_id.index, cdc_sdk_op_id, cdc_sdk_history_cutoff, require_history_cutoff));
  TEST_SYNC_POINT("Tablet::SetAllInitialCDCSDKRetentionBarriers::End");
  return Status::OK();
}

// Applies to the combined requirement of both CDCSDK and XCluster streams.
Result<bool> Tablet::MoveForwardAllCDCRetentionBarriers(
    log::Log* log, int64 cdc_wal_index, OpId cdc_sdk_intents_op_id,
    MonoDelta cdc_sdk_op_id_expiration, HybridTime cdc_sdk_history_cutoff,
    bool require_history_cutoff, CDCRetentionBarrierMoveSelector barrier_move_selector) {

  VLOG_WITH_PREFIX(1) << "Move forward CDC Retention barrier request";
  std::lock_guard lock(cdcsdk_retention_barrier_lock_);

  // Retention barriers cannot be moved forward if the barrier revision
  // has been recently blocked
  auto duration_since_last_blocked =
      MonoTime::Now().GetDeltaSince(cdcsdk_block_barrier_revision_start_time_).ToSeconds();
  VLOG_WITH_PREFIX(1) << "Duration since last blocked: " << duration_since_last_blocked;

  if (duration_since_last_blocked >
      FLAGS_cdcsdk_retention_barrier_no_revision_interval_secs) {
    VLOG_WITH_PREFIX(1) << "Advance CDC retention barriers";

    if (barrier_move_selector.move_cdc_min_replicated_index && log) {
      log->set_cdc_min_replicated_index(cdc_wal_index);
    }

    auto min_start_ht_cdc_unstreamed_txns = GetMinStartHTCDCUnstreamedTxns(log);

    RETURN_NOT_OK(SetAllCDCRetentionBarriersUnlocked(
        cdc_wal_index, cdc_sdk_intents_op_id, cdc_sdk_op_id_expiration, cdc_sdk_history_cutoff,
        require_history_cutoff, false /* initial_retention_barrier */,
        min_start_ht_cdc_unstreamed_txns, barrier_move_selector));
    return true;
  } else {
    VLOG_WITH_PREFIX(1) << "Revision of CDC retention barriers is currently blocked";
  }

  return false;
}

HybridTime Tablet::GetMinStartHTCDCUnstreamedTxns(log::Log* log) const {
  if (log) {
    return log->GetMinStartHTOfRunningTxnsFromGCSegments();
  }

  VLOG_WITH_PREFIX_AND_FUNC(1)
      << "log not available, returning invalid HT for min_start_ht_cdc_unstreamed_txns";
  return HybridTime::kInvalid;
}

Status Tablet::CreatePreparedChangeMetadata(
    ChangeMetadataOperation *operation, const Schema* schema, IsLeaderSide is_leader_side) {
  if (schema) {
    // On follower, the previous op for adding table may not finish applying.
    // GetKeySchema might fail in this case.
    if (is_leader_side) {
      // The table could have been removed, e.g. by hidden table cleanup after PITR. Failing
      // prepare here is fatal once the consensus round exists, so let Apply skip the op instead.
      auto key_schema = GetKeySchema(
          operation->has_table_id() ? operation->table_id().ToBuffer() : "");
      if (!key_schema.ok() && !key_schema.status().IsNotFound()) {
        return key_schema.status();
      }
      if (key_schema.ok() && !key_schema->KeyEquals(*schema)) {
        return STATUS_FORMAT(
            InvalidArgument,
            "Schema keys cannot be altered. New schema key: $0. Existing schema key: $1",
            schema->CreateKeyProjection(),
            *key_schema);
      }
    }

    if (!schema->has_column_ids()) {
      // this probably means that the request is not from the Master
      return STATUS(InvalidArgument, "Missing Column IDs");
    }
  }

  operation->set_schema(schema);
  return Status::OK();
}

Status Tablet::AddTableInMemory(const TableInfoPB& table_info, const OpId& op_id, HybridTime ht) {
  Schema schema;
  RETURN_NOT_OK(SchemaFromPB(table_info.schema(), &schema));

  dockv::PartitionSchema partition_schema;
  RETURN_NOT_OK(dockv::PartitionSchema::FromPB(
      table_info.partition_schema(), schema, &partition_schema));

  std::optional<qlexpr::IndexInfo> index_info;
  if (table_info.has_index_info()) {
    index_info.emplace(table_info.index_info(), ht);
  }

  // A restore can add back a vector index whose storage is still being destroyed, or was left by a
  // crash during its removal. The metadata must not list the index before the storage is gone, see
  // RemoveTable. Blocks the apply, but only in that case.
  if (index_info && index_info->is_vector_index()) {
    RETURN_NOT_OK(vector_indexes_->PrepareAddIndex(table_info.table_id(), *index_info));
  }

  // Decided before the table is added, so that the mark goes into the superblock together with the
  // table: a flush in between would record this operation as applied without the mark.
  const bool repair_pending =
      NeedsVectorReverseMappingRepair(schema, table_info.old_schema_packings()) &&
      !metadata_->HasTable(table_info.table_id());
  auto table_info_ptr = VERIFY_RESULT(metadata_->AddTable(
      table_info.table_id(), table_info.namespace_name(), table_info.namespace_id(),
      table_info.table_name(),
      table_info.table_type(), schema, qlexpr::IndexMap(), partition_schema, index_info,
      table_info.schema_version(), op_id, ht, table_info.pg_table_id(),
      SkipTableTombstoneCheck(table_info.skip_table_tombstone_check()),
      table_info.old_schema_packings(), repair_pending));
  if (repair_pending && state_ != State::kBootstrapping) {
    vector_indexes_->ScheduleReverseMappingRepair(table_info.table_id());
  }

  if (table_info_ptr->NeedVectorIndex()) {
    auto indexed_table_info = VERIFY_RESULT(metadata_->GetTableInfo(
        index_info->indexed_table_id()));
    VLOG_WITH_PREFIX_AND_FUNC(3) << table_info_ptr->ToString();
    // AddTable above keeps the existing table info for a repeated add, so an existing index stays
    // as it is.
    RETURN_NOT_OK(vector_indexes_->CreateIndexIfMissing(
        *table_info_ptr, indexed_table_info, state_ == State::kBootstrapping));
  }

  // Analogous to ScheduleValidation on tablet open for non-colocated index tablets.
  if (schedule_tablet_metadata_validation_) {
    schedule_tablet_metadata_validation_(*metadata_);
  }

  // New colocated DocReadContext is constructed unarmed (watermark kMax). Arm with the create HT.
  //
  // Arming here is safe against the colocation-id reuse case (DROP then CREATE with the same id),
  // where the DROP's tombstone lands at its commit hybrid time via an APPLYING op that raft may
  // order either side of this ADD_TABLE. Note that gives no ordering between the create HT and the
  // tombstone HT, so the two cases are covered differently:
  //   - tombstone applies after this: its notify resolves GetTableInfo(colocation_id) through the
  //     colocation_to_table entry this op just repointed, so it raises *this* context's watermark.
  //   - tombstone applied before this: its commit hybrid time was already known when this op's ht
  //     was assigned, so hybrid-clock propagation puts ht above it.
  // PgMiniTest.TestNoStaleDataOnColocationIdReuse covers the applies-after leg.
  //
  // A replayed ADD_TABLE re-arms an already-armed context and bumps the generation, dropping a warm
  // cache. Perf only.
  if (table_info_ptr->doc_read_context && table_info_ptr->schema().has_colocation_id()) {
    HybridTime arm_ht = ht;
    if (!arm_ht.is_valid() || arm_ht == HybridTime::kMax) {
      auto safe_time = SafeTime(RequireLease::kFalse);
      if (safe_time.ok()) {
        arm_ht = *safe_time;
      }
    }
    if (arm_ht.is_valid() && arm_ht != HybridTime::kMax) {
      table_info_ptr->doc_read_context->AdvanceTombstoneCacheWatermark(arm_ht);
    }
  }

  return Status::OK();
}

namespace {

// Buffers the entries VectorIndexesUpdater writes, so they can be written after the scan that
// produced them, and writes them as a DirectWriter.
class BufferedReverseMappingWriter
    : public rocksdb::DirectWriteHandler, public rocksdb::DirectWriter {
 public:
  std::pair<Slice, Slice> Put(const SliceParts& key, const SliceParts& value) override {
    auto& entry = entries_.emplace_back(
        std::string(key.SumSizes(), '\0'), std::string(value.SumSizes(), '\0'));
    key.CopyAllTo(entry.first.data());
    value.CopyAllTo(entry.second.data());
    return {entry.first, entry.second};
  }

  void SingleDelete(const Slice& key) override {
    LOG(DFATAL) << "Unexpected single delete: " << key.ToDebugHexString();
  }

  Status Apply(rocksdb::DirectWriteHandler& handler) override {
    for (const auto& [key, value] : entries_) {
      Slice key_slice(key);
      Slice value_slice(value);
      handler.Put({&key_slice, 1}, {&value_slice, 1});
    }
    return Status::OK();
  }

  size_t size() const {
    return entries_.size();
  }

  void Clear() {
    entries_.clear();
  }

 private:
  // A deque keeps the slices Put returns valid.
  std::deque<std::pair<std::string, std::string>> entries_;
};

// A vector column added by an ALTER before an xCluster target's CREATE TABLE is only in the old
// packings the table is created with.
bool HasVectorColumn(
    const Schema& schema,
    const google::protobuf::RepeatedPtrField<dockv::SchemaPackingPB>& old_schema_packings) {
  for (const auto& column : schema.columns()) {
    if (column.type()->main() == DataType::VECTOR) {
      return true;
    }
  }
  for (const auto& packing : old_schema_packings) {
    for (const auto& column : packing.columns()) {
      if (column.data_type() == PersistentDataType::VECTOR) {
        return true;
      }
    }
  }
  return false;
}

} // namespace

// An automatic mode xCluster target applies the rows of a new colocated table before the DDL queue
// creates the table there (#34504). With no packing for the colocation id, the apply path wrote
// none of the reverse mapping entries the table owns.
bool Tablet::NeedsVectorReverseMappingRepair(
    const Schema& schema,
    const google::protobuf::RepeatedPtrField<dockv::SchemaPackingPB>& old_schema_packings) {
  const auto& table_properties = schema.table_properties();
  if (!schema.has_colocation_id() || !table_properties.owns_vector_reverse_mapping() ||
      !table_properties.writes_vector_reverse_mapping() || !regular_db_ ||
      !HasVectorColumn(schema, old_schema_packings)) {
    return false;
  }
  // The key prefix of a colocated YSQL table, as DocReadContext::UpdateKeyPrefix builds it.
  char table_key_prefix_buffer[1 + sizeof(ColocationId)];
  table_key_prefix_buffer[0] = dockv::KeyEntryTypeAsChar::kColocationId;
  BigEndian::Store32(table_key_prefix_buffer + 1, schema.colocation_id());
  const Slice table_key_prefix(table_key_prefix_buffer, sizeof(table_key_prefix_buffer));

  rocksdb::ReadOptions read_options;
  read_options.fill_cache = false;
  std::unique_ptr<rocksdb::Iterator> iter(regular_db_->NewIterator(read_options));
  iter->Seek(table_key_prefix);
  if (iter->Valid()) {
    return iter->key().starts_with(table_key_prefix);
  }
  if (!iter->status().ok()) {
    // A spurious repair only costs a scan, a missed one leaves the rows unreachable.
    LOG_WITH_PREFIX(WARNING)
        << "Failed to check for rows of colocation " << schema.colocation_id()
        << " applied before its table, repairing its reverse mapping: " << iter->status();
    return true;
  }
  return false;
}

// Writes the entries each at the write time of the value it maps, as the apply path would have, so
// later tombstones of those vectors still win.
Status Tablet::WriteMissingVectorReverseMappings(const TableInfo& table_info, const OpId& op_id) {
  constexpr size_t kEntriesPerWrite = 10000;

  const auto start = MonoTime::Now();
  const auto table_key_prefix = table_info.doc_read_context->table_key_prefix();
  // An empty prefix would scan, and write entries for, every table of the tablet.
  SCHECK_FORMAT(
      table_key_prefix.starts_with(dockv::KeyEntryTypeAsChar::kColocationId), IllegalState,
      "Unexpected key prefix of colocated table $0: $1", table_info.table_id,
      table_key_prefix.ToDebugHexString());
  docdb::ConsensusFrontiers write_frontiers;
  write_frontiers.Smallest().set_op_id(op_id);
  write_frontiers.Largest().set_op_id(op_id);
  BufferedReverseMappingWriter writer;
  size_t num_scanned = 0;
  size_t num_written = 0;
  auto write = [this, &writer, &write_frontiers, &num_written] {
    if (writer.size() == 0) {
      return;
    }
    rocksdb::WriteBatch write_batch;
    write_batch.SetDirectWriter(&writer);
    WriteToRocksDB(write_frontiers, &write_batch, docdb::StorageDbType::kRegular);
    num_written += writer.size();
    writer.Clear();
  };

  // Raw entries, every version: the rows were applied at their source commit times, which can be
  // above the hybrid time of the operation that added the table.
  rocksdb::ReadOptions read_options;
  read_options.fill_cache = false;
  std::unique_ptr<rocksdb::Iterator> iter(regular_db_->NewIterator(read_options));
  auto decode_key = [&iter]() -> Result<std::pair<Slice, DocHybridTime>> {
    Slice key = iter->key();
    auto doc_ht = VERIFY_RESULT(DocHybridTime::DecodeFromEnd(&key));
    SCHECK(
        key.ends_with(dockv::KeyEntryTypeAsChar::kHybridTime), Corruption,
        Format("Missing hybrid time marker: $0", iter->key().ToDebugHexString()));
    key.remove_suffix(1);
    return std::pair(key, doc_ht);
  };

  // The colocation id can be reused after a DROP TABLE, whose rows stay behind the table tombstone
  // until compaction removes them. They are not rows of this table.
  dockv::KeyBytes table_tombstone_key(table_key_prefix);
  table_tombstone_key.AppendKeyEntryType(dockv::KeyEntryType::kGroupEnd);
  DocHybridTime table_tombstone_time = DocHybridTime::kMin;
  for (iter->Seek(table_tombstone_key.AsSlice());
       iter->Valid() && iter->key().starts_with(table_tombstone_key.AsSlice()); iter->Next()) {
    auto [key, doc_ht] = VERIFY_RESULT(decode_key());
    // A colocated DROP or TRUNCATE writes the tombstone in a transaction, with control fields.
    auto is_tombstone = dockv::Value::IsTombstoned(iter->value());
    if (key == table_tombstone_key.AsSlice() && is_tombstone.ok() && *is_tombstone) {
      table_tombstone_time = std::max(table_tombstone_time, doc_ht);
    }
  }
  RETURN_NOT_OK(iter->status());

  docdb::ConsensusFrontiers frontiers;
  vector_index::VectorLSMChunkHolds chunk_holds;
  const auto apply_to_storages = docdb::StorageSet::All();
  docdb::VectorIndexesUpdater updater(
      /* indexes= */ nullptr, *metadata_, frontiers, apply_to_storages, chunk_holds);
  for (iter->Seek(table_key_prefix);
       iter->Valid() && iter->key().starts_with(table_key_prefix); iter->Next()) {
    if (++num_scanned % kEntriesPerWrite == 0) {
      // Raised while pending operations are drained, for a shutdown but also for a truncate or a
      // restore, which wait for this scan otherwise. The latter return TryAgain to repeat the
      // repair once the storages are back.
      if (auto status = abort_pending_op_source_.AbortStatus(); !status.ok()) {
        return IsShutdownRequested()
            ? status : STATUS_FORMAT(TryAgain, "Storages are being replaced: $0", status);
      }
    }
    auto [key, doc_ht] = VERIFY_RESULT(decode_key());
    if (doc_ht <= table_tombstone_time) {
      continue;
    }
    RETURN_NOT_OK(updater.Feed(writer, key, iter->value(), doc_ht));
    if (writer.size() >= kEntriesPerWrite) {
      write();
    }
  }
  RETURN_NOT_OK(iter->status());
  write();

  LOG_WITH_PREFIX(INFO)
      << "Scanned " << num_scanned << " entries of " << table_info.table_id << " for reverse "
      << "mapping entries applied before the table, wrote " << num_written << " in "
      << MonoTime::Now() - start;
  return Status::OK();
}

Status Tablet::AddTable(const TableInfoPB& table_info, const OpId& op_id, HybridTime ht) {
  RETURN_NOT_OK(AddTableInMemory(table_info, op_id, ht));
  if (!metadata_->IsLazySuperblockFlushEnabled()) {
    RETURN_NOT_OK(metadata_->Flush());
  } else {
    VLOG_WITH_PREFIX(1) << "Skipping superblock flush on " << table_info.table_name()
                        << " table creation, will be done lazily";
  }
  return Status::OK();
}

// TODO(lazy_sb_flush): Lazily flush the superblock here when extending the feature to cotables.
Status Tablet::AddMultipleTables(
    const ArenaList<LWTableInfoPB>& table_infos, const OpId& op_id, HybridTime ht) {
  // If nothing has changed then return.
  RSTATUS_DCHECK_GT(table_infos.size(), 0, Ok, "No table to add to metadata");
  for (const auto& table_info : table_infos) {
    RETURN_NOT_OK(AddTableInMemory(table_info.ToGoogleProtobuf(), op_id, ht));
  }
  return metadata_->Flush();
}

Status Tablet::RemoveTable(const std::string& table_id, const OpId& op_id) {
  auto complete_remove_vector_index = VERIFY_RESULT(vector_indexes_->Remove(table_id));
  metadata_->RemoveTable(table_id, op_id);
  RETURN_NOT_OK(metadata_->Flush());
  // Not before the flush: bootstrap fails to open a listed index from partly deleted storage.
  complete_remove_vector_index();
  return Status::OK();
}

Status Tablet::MarkBackfillDone(
    const OpId& op_id, const TableId& table_id, uint64_t birth_time) {
  LOG_WITH_PREFIX(INFO) << "Setting backfill as done";
  auto status = metadata_->OnBackfillDone(op_id, table_id, birth_time);
  if (!status.ok()) {
    LOG_WITH_PREFIX(WARNING) << "Triggering backfill done failed: " << status;
    return status;
  }
  return metadata_->Flush();
}

Status Tablet::MarkNonConcurrentIndexDone(
    const OpId& op_id, const TableId& table_id, uint64_t birth_time) {
  LOG_WITH_PREFIX(INFO) << "Setting non-concurrent index as done";
  auto status = metadata_->OnNonConcurrentIndexDone(op_id, table_id, birth_time);
  if (!status.ok()) {
    LOG_WITH_PREFIX(WARNING) << "Triggering non-concurrent index done failed: " << status;
    return status;
  }
  return metadata_->Flush();
}

Status Tablet::AlterSchema(ChangeMetadataOperation* operation) {
  const auto* request = operation->request();
  auto current_table_info = VERIFY_RESULT(metadata_->GetTableInfo(
      request->has_alter_table_id() ? request->alter_table_id().ToBuffer() : ""));
  auto key_schema = current_table_info->schema().CreateKeyProjection();

  RSTATUS_DCHECK_NE(operation->schema(), static_cast<void*>(nullptr), InvalidArgument,
                    "Schema could not be null");
  RSTATUS_DCHECK(key_schema.KeyEquals(*DCHECK_NOTNULL(operation->schema())), InvalidArgument,
                 "Schema keys cannot be altered");

  // If the current version >= new version, there is nothing to do.
  if (current_table_info->schema_version >= operation->schema_version()) {
    LOG_WITH_PREFIX(INFO)
        << "Already running schema version " << current_table_info->schema_version
        << " got alter request for version " << operation->schema_version();
    return Status::OK();
  }

  // Handle insert_packed_schema separately.
  if (request->insert_packed_schema()) {
    return InsertPackedSchemaForXClusterTarget(operation, current_table_info);
  }

  LOG_WITH_PREFIX(INFO) << "Alter schema from " << current_table_info->schema().ToString()
                        << " version " << current_table_info->schema_version
                        << " to " << operation->schema()->ToString()
                        << " version " << operation->schema_version();

  // Find out which columns have been deleted in this schema change, and add them to metadata.
  int32_t first_provisional_column_id = std::numeric_limits<int32_t>::max();
  if (request->has_first_provisional_column_id()) {
    first_provisional_column_id = request->first_provisional_column_id();
    DCHECK_GE(first_provisional_column_id, 0);
  }
  vector<DeletedColumn> deleted_cols;
  for (const auto& col : current_table_info->schema().column_ids()) {
    if (operation->schema()->find_column_by_id(col) != Schema::kColumnNotFound) {
      continue;
    }
    if (col.ToUint64() >= (uint32_t)first_provisional_column_id) {
      LOG_WITH_PREFIX(INFO) << "Column " << col
                            << " not recorded as deleted because of its provisional nature.";
    } else {
      deleted_cols.emplace_back(col, clock_->Now());
      LOG_WITH_PREFIX(INFO) << "Column " << col << " recorded as deleted.";
    }
  }

  // Unset when bootstrap replays a change metadata operation from a superblock that does not
  // track the last applied one, and in tests that apply the operation locally. Neither removes a
  // vector index from an index map: a superblock hosting a vector index always tracks it.
  const auto hybrid_time = operation->hybrid_time_even_if_unset();
  if (operation->has_new_table_name()) {
    metadata_->SetSchemaAndTableName(
        *operation->schema(), operation->index_map(), deleted_cols,
        operation->schema_version(), current_table_info->namespace_name,
        operation->new_table_name().ToBuffer(),
        operation->op_id(),
        current_table_info->table_id,
        hybrid_time);
    // We shouldn't update the attributes of the colocation parent table's metrics when we alter
    // a colocated table.
    if (!metadata_->colocated()) {
      if (table_metrics_entity_) {
        table_metrics_entity_->SetAttribute("table_name", operation->new_table_name().ToBuffer());
        table_metrics_entity_->SetAttribute("namespace_name", current_table_info->namespace_name);
      }
      if (tablet_metrics_entity_) {
        tablet_metrics_entity_->SetAttribute("table_name", operation->new_table_name().ToBuffer());
        tablet_metrics_entity_->SetAttribute("namespace_name", current_table_info->namespace_name);
      }
    }
  } else {
    metadata_->SetSchema(
        *operation->schema(), operation->index_map(), deleted_cols,
        operation->schema_version(),
        operation->op_id(),
        current_table_info->table_id,
        hybrid_time);
  }

  // The alter could bring back a vector column that was missing when its vector index table was
  // added to the tablet (see TabletVectorIndexes::DoCreateIndex), instantiate such indexes now.
  RETURN_NOT_OK(vector_indexes_->CreateSkippedIndexes(
      VERIFY_RESULT(metadata_->GetTableInfo(current_table_info->table_id)),
      state_ == State::kBootstrapping));
  vector_indexes_->RefreshDeactivation();

  // Cleanup the index from cache which are deleted or updated.
  if (current_table_info->index_map && !current_table_info->index_map->empty()) {
    for (const auto& index : *current_table_info->index_map) {
      const auto it = operation->index_map().find(index.first);
      // Remove entry if it's not found in updated map or it's version has changed.
      if (it == operation->index_map().end()) {
        YBMetaDataCache()->RemoveCachedTable(index.second.table_id());
      } else if (it->second.schema_version() != index.second.schema_version()) {
        YBMetaDataCache()->RemoveCachedTable(index.second.table_id(), it->second.schema_version());
      }
    }
  }

  // Flush the updated schema metadata to disk.
  RETURN_NOT_OK(metadata_->Flush());

  // SetSchema built new DocReadContexts, which start unarmed.
  ArmColocatedTombstoneCaches();
  return Status::OK();
}

void Tablet::ArmColocatedTombstoneCaches() {
  auto safe_time = SafeTime(RequireLease::kFalse);
  if (safe_time.ok() && safe_time->is_valid()) {
    metadata_->ArmColocatedTombstoneCaches(*safe_time);
  }
}

Status Tablet::InsertPackedSchemaForXClusterTarget(
    ChangeMetadataOperation* operation, std::shared_ptr<yb::tablet::TableInfo> current_table_info) {
  SCHECK(operation->schema()->has_column_ids(), IllegalState, "Schema must have column ids");

  metadata_->InsertPackedSchemaForXClusterTarget(
      *operation->schema(), operation->index_map(), operation->schema_version(), operation->op_id(),
      current_table_info->table_id);

  // Flush the updated schema metadata to disk.
  RETURN_NOT_OK(metadata_->Flush());

  // This is an AlterSchema early return, so it misses the arm at the end of AlterSchema. The two
  // TableInfos built above (version-1 and version) carry fresh unarmed DocReadContexts and
  // colocation_to_table now points at them, so without this the cache stays off until restart.
  ArmColocatedTombstoneCaches();
  return Status::OK();
}

Status Tablet::AlterWalRetentionSecs(ChangeMetadataOperation* operation) {
  if (operation->has_wal_retention_secs()) {
    LOG_WITH_PREFIX(INFO) << "Altering metadata wal_retention_secs from "
                          << metadata_->wal_retention_secs()
                          << " to " << operation->wal_retention_secs();
    metadata_->set_wal_retention_secs(operation->wal_retention_secs());
    // Update OpId of the last change metadata operation.
    // It can happen that we change the wal_retention without modifying
    // the schema in which case the alter table will return early
    // without modifying the RaftGroupMetadata but we
    // still need to persist the op id corresponding to this operation
    // so as to avoid replaying during tablet bootstrap.
    // We don't update if the passed op id is invalid. One case when this will happen:
    // If we are replaying during tablet bootstrap and last_flushed_change_metadata_op_id
    // was invalid - For e.g. after upgrade when new code reads old data.
    // In such a case, we ensure that we are no worse than old code's behavior
    // which essentially implies that we mute this new logic for the entire
    // duration of the bootstrap. However, once bootstrap finishes we set this
    // field so that subsequent restarts can start leveraging this feature.
    metadata_->OnChangeMetadataOperationApplied(operation->op_id());
    // Flush the updated schema metadata to disk.
    return metadata_->Flush();
  }
  return STATUS_FORMAT(InvalidArgument, "Invalid ChangeMetadataOperation: $0",
                       operation->ToString());
}

namespace {

string GenerateSerializedBackfillSpec(uint64_t batch_size, const string& next_row_to_backfill) {
  PgsqlBackfillSpecPB backfill_spec;
  std::string serialized_backfill_spec;
  // Note that although we set the desired batch_size as the limit, postgres
  // has its own internal paging size of 1024 (controlled by --ysql_prefetch_limit). So the actual
  // rows processed could be larger than the limit set here; unless it happens
  // to be a multiple of FLAGS_ysql_prefetch_limit
  backfill_spec.set_limit(batch_size);
  backfill_spec.set_next_row_key(next_row_to_backfill);
  backfill_spec.SerializeToString(&serialized_backfill_spec);
  VLOG(2) << "Generating backfill_spec { " << yb::ToString(backfill_spec)
          << (VLOG_IS_ON(3) ? Format(" } encoded as $0",
                                     b2a_hex(serialized_backfill_spec))
                            : " }");
  return serialized_backfill_spec;
}

constexpr auto kBackfillReadSnapshotTooOldRemedy =
    "Consider increasing tserver timestamp_history_retention_interval_sec above the expected "
    "CREATE INDEX duration and retrying";

// Maps the error of a YSQL backfill query to the status the backfill reports. Returns one of
// - TryAgain: for retryable errors
// - IllegalState: for nonretryable errors
Status BackfillChunkQueryError(const Status& query_status, const string& query) {
  const auto libpq_error_msg = AuxilaryMessage(query_status).value();
  LOG(WARNING) << "libpq query \"" << query << "\" returned " << query_status << ": "
               << libpq_error_msg;
  const auto pg_error_code = PgsqlError::ValueFromStatus(query_status);
  // Keep the SQLSTATE so that an error which reaches the CREATE INDEX backend is raised with
  // the PostgreSQL error code it failed with.
  const auto keep_pg_error_code = [&pg_error_code](Status status) {
    return pg_error_code ? status.CloneAndAddErrorCode(PgsqlError(*pg_error_code)) : status;
  };
  // The 2 spaces after ERROR: is necessary to match the error message.
  constexpr auto kSchemaMismatchSubstring = "ERROR:  schema version mismatch";
  if (libpq_error_msg.starts_with(kSchemaMismatchSubstring)) {
    return STATUS(TryAgain, libpq_error_msg, query_status.ErrorCodesSlice(), size_t(0));
  }
  // Attach the remedy hint to SnapshotTooOld errors.  The SQLSTATE does not say which read was
  // rejected, so the hint may also land on a SnapshotTooOld arising from something other than
  // the indexed-table scan, such as the syscatalog snapshot.  That is acceptable: such cases are
  // practically unreachable from a fresh per-chunk backend, and the hint is merely advisory.
  if (pg_error_code && *pg_error_code == YBPgErrorCode::YB_PG_SNAPSHOT_TOO_OLD) {
    return keep_pg_error_code(STATUS(IllegalState, Format(
        "$0. $1", libpq_error_msg, kBackfillReadSnapshotTooOldRemedy)));
  }
  return keep_pg_error_code(STATUS(IllegalState, libpq_error_msg));
}

// On success, returns
// - backfilled_until
// - num rows processed in table
// - num rows backfilled to index
// On failure, returns what BackfillChunkQueryError does.
Result<std::tuple<std::string, uint64_t, double>> QueryPostgresToDoBackfill(
    pgwrapper::PGConn* conn, const string& query) {
  auto result = conn->FetchRow<std::string, double, double>(query);
  if (!result.ok()) {
    return BackfillChunkQueryError(result.status(), query);
  }
  const auto [returned_spec, num_rows_backfilled_in_index, num_rows_scanned] = *result;
  PgsqlBackfillSpecPB spec;
  spec.ParseFromString(a2b_hex(returned_spec));
  VLOG(3) << "Returned backfill spec: { " << spec.ShortDebugString() << " }"
          << ", rows scanned: " << num_rows_scanned;
  VLOG(4) << "Returned backfill spec (raw): " << returned_spec;
  // The spec's count only accounts for the rows returned to postgres, which excludes the rows DocDB
  // filtered out when the index predicate is pushed down.  Postgres reports the number of rows
  // scanned separately, which is the number of base table rows that were processed.
  return std::make_tuple(
      spec.next_row_key(), static_cast<uint64_t>(num_rows_scanned), num_rows_backfilled_in_index);
}

struct BackfillChunkResult {
  PgsqlBackfillSpecPB spec;
  double num_rows;
};

// On failure, returns what BackfillChunkQueryError does.
Result<BackfillChunkResult> QueryPostgresBackfillChunk(
    pgwrapper::PGConn* conn, const string& query) {
  auto result = conn->FetchRow<std::string, double>(query);
  if (!result.ok()) {
    return BackfillChunkQueryError(result.status(), query);
  }
  const auto& [returned_spec, num_rows] = *result;
  BackfillChunkResult chunk;
  chunk.spec.ParseFromString(a2b_hex(returned_spec));
  chunk.num_rows = num_rows;
  VLOG(3) << "Returned backfill spec: { " << chunk.spec.ShortDebugString() << " }";
  VLOG(4) << "Returned backfill spec (raw): " << returned_spec;
  return chunk;
}

// Opens an internal PG connection for a YSQL backfill. It uses snapshot isolation because the
// backfill reads at a fixed read time, which SERIALIZABLE does not allow.
Result<pgwrapper::PGConn> CreateBackfillPGConn(
    const HostPort& pgsql_proxy_bind_address, const std::string& database_name,
    uint64_t postgres_auth_key, CoarseTimePoint deadline,
    std::string_view yb_internal_conn_kind = {}) {
  auto conn_result = pgwrapper::CreateInternalPGConnBuilder(
                         pgsql_proxy_bind_address, database_name,
                         pgwrapper::PGConnSettings::kDefaultUser, postgres_auth_key, deadline,
                         yb_internal_conn_kind)
                         .Connect();
  return pgwrapper::SetDefaultTransactionIsolation(
      std::move(conn_result), IsolationLevel::SNAPSHOT_ISOLATION);
}

struct BackfillParams {
  explicit BackfillParams(const CoarseTimePoint deadline, bool is_ysql)
      : start_time(CoarseMonoClock::Now()),
        deadline(deadline),
        rate_per_sec(FLAGS_backfill_index_rate_rows_per_sec),
        batch_size(FLAGS_backfill_index_write_batch_size) {
    auto grace_margin_ms = FLAGS_backfill_index_timeout_grace_margin_ms;
    if (grace_margin_ms < 0) {
      // We need: grace_margin_ms >= 1000 * batch_size / rate_per_sec;
      // To be safe, set it to twice that number or the default margin, whichever is higher.
      // YSQL default: 3m
      // YCQL default: 1s
      const auto kDefaultGraceMarginMs = is_ysql ? 180000 : 1000;
      grace_margin_ms = std::max<decltype(grace_margin_ms)>(
          kDefaultGraceMarginMs,
          rate_per_sec > 0 ? 1000 * (2.0 * batch_size / rate_per_sec) : 0);
      YB_LOG_EVERY_N_SECS(INFO, 10)
          << "Using grace margin of " << grace_margin_ms << "ms, original deadline: "
          << MonoDelta(deadline - start_time);
    }
    modified_deadline = deadline - grace_margin_ms * 1ms;
  }

  CoarseTimePoint start_time;
  CoarseTimePoint deadline;
  size_t rate_per_sec;
  uint64_t batch_size;
  CoarseTimePoint modified_deadline;
};

// Slow down before the next batch to throttle the rate of processing.
void MaybeSleepToThrottleBackfill(
    const CoarseTimePoint& start_time,
    uint64_t number_of_rows_processed) {
  if (FLAGS_backfill_index_rate_rows_per_sec <= 0) {
    return;
  }

  auto now = CoarseMonoClock::Now();
  auto duration_for_rows_processed = MonoDelta(now - start_time);
  auto expected_time_for_processing_rows = MonoDelta::FromMilliseconds(
      number_of_rows_processed * 1000 / FLAGS_backfill_index_rate_rows_per_sec);
  DVLOG(3) << "Duration since last batch " << duration_for_rows_processed << " expected duration "
           << expected_time_for_processing_rows << " extra time to sleep: "
           << expected_time_for_processing_rows - duration_for_rows_processed;
  if (duration_for_rows_processed < expected_time_for_processing_rows) {
    SleepFor(expected_time_for_processing_rows - duration_for_rows_processed);
  }
}

bool CanProceedToBackfillMoreRows(
    const BackfillParams& backfill_params,
    uint64_t number_of_rows_processed) {
  auto now = CoarseMonoClock::Now();
  if (now > backfill_params.modified_deadline ||
      (FLAGS_TEST_backfill_paging_size > 0 &&
       number_of_rows_processed >= FLAGS_TEST_backfill_paging_size)) {
    // We are done if we are out of time.
    // Or, if for testing purposes we have a bound on the size of batches to process.
    return false;
  }
  return true;
}

bool CanProceedToBackfillMoreRows(
    const BackfillParams& backfill_params,
    const string& backfilled_until,
    uint64_t number_of_rows_processed) {
  if (backfilled_until.empty()) {
    // The backfill is done for this tablet. No need to do another batch.
    return false;
  }

  return CanProceedToBackfillMoreRows(backfill_params, number_of_rows_processed);
}

void SlowdownBackfillForTests() {
  if (PREDICT_FALSE(FLAGS_TEST_slowdown_backfill_by_ms > 0)) {
    TRACE("Sleeping for $0 ms", FLAGS_TEST_slowdown_backfill_by_ms);
    SleepFor(MonoDelta::FromMilliseconds(FLAGS_TEST_slowdown_backfill_by_ms));
  }
}

struct YsqlBackfillPage {
  std::string backfilled_until;
  uint64_t num_rows;
};

// Runs YSQL backfill pages over one PG connection until the tablet is done, the deadline is near,
// or max_rows rows are processed (0 means no row limit). run_page runs the page described by a
// serialized backfill spec.
template <class RunPage>
Status RunYsqlBackfillPages(
    const BackfillParams& backfill_params, uint64_t max_rows, const RunPage& run_page,
    uint64_t* number_of_rows_processed, std::string* backfilled_until) {
  do {
    // Rebuild the spec from the resume key rather than reuse the returned one: the returned
    // spec's `count` accumulates across pages, so reusing it would put `count` past `limit` from
    // the second page on.
    const auto page = VERIFY_RESULT(run_page(
        GenerateSerializedBackfillSpec(backfill_params.batch_size, *backfilled_until)));
    *backfilled_until = page.backfilled_until;
    *number_of_rows_processed += page.num_rows;

    VLOG(2) << "Processed " << *number_of_rows_processed << " rows so far in this chunk. "
            << "Setting backfilled_until to \"" << b2a_hex(*backfilled_until) << "\"";

    MaybeSleepToThrottleBackfill(backfill_params.start_time, *number_of_rows_processed);
  } while (CanProceedToBackfillMoreRows(
               backfill_params, *backfilled_until, *number_of_rows_processed) &&
           (max_rows == 0 || *number_of_rows_processed < max_rows));
  return Status::OK();
}

}  // namespace

// Assume that we are already in the Backfilling mode.
Status Tablet::BackfillIndexesForYsql(
    const IndexInfo& index,
    const std::string& backfill_from,
    const CoarseTimePoint deadline,
    const HybridTime read_time,
    const HybridTime origination_ht,
    const HostPort& pgsql_proxy_bind_address,
    const std::string& database_name,
    const uint64_t postgres_auth_key,
    bool is_xcluster_target,
    uint64_t* number_of_rows_processed,
    double* num_rows_backfilled_in_index,
    std::string* backfilled_until) {
  LOG(INFO) << "Begin " << __func__ << " of tablet " << tablet_id() << " at " << read_time
            << " from row \"" << strings::b2a_hex(backfill_from)
            << "\" for index " << AsString(index);
  SlowdownBackfillForTests();
  *backfilled_until = backfill_from;
  BackfillParams backfill_params(deadline, true /* is_ysql */);
  auto conn = VERIFY_RESULT(CreateBackfillPGConn(
      pgsql_proxy_bind_address, database_name, postgres_auth_key,
      backfill_params.modified_deadline));

  if (is_xcluster_target) {
    // For xCluster targets, we don't need to use the xCluster safe time as we are reading at
    // a point in time.
    // For automatic mode colocated indexes, this is necessary since the ddl_queue table would
    // hold up the xCluster safe time, and thus backfill would get stuck.
    RETURN_NOT_OK(conn.Execute("SET yb_xcluster_consistency_level = tablet;"));
  }

  // The backfill's writes are made on behalf of a CREATE INDEX DDL, so they need to carry its
  // origination time, not that of the BACKFILL INDEX statements.
  if (origination_ht) {
    VLOG(1) << "Backfilling index " << index.table_id() << " with origination time "
            << origination_ht.GetPhysicalValueMicros();
    RETURN_NOT_OK(conn.ExecuteFormat(
        "SET yb_origination_time_override = $0;", origination_ht.GetPhysicalValueMicros()));
  }

  // Cannot use Oid type because for large OID such as 2147500041, it overflows Postgres
  // lexer <ival> type. Use int to output as -2147467255 that is accepted by <ival>.
  int index_oid_int = VERIFY_RESULT(GetPgsqlTableOid(index.table_id()));
  std::string partition_key = metadata_->partition()->partition_key_start();

  // Caller should have initialized these counters to zero.
  DCHECK_EQ(*number_of_rows_processed, 0);
  DCHECK_EQ(*num_rows_backfilled_in_index, 0.0);

  SCOPED_WAIT_STATUS(BackfillIndex_WaitToBackfillTablet);
  RETURN_NOT_OK(RunYsqlBackfillPages(
      backfill_params, 0 /* max_rows */,
      [&](const std::string& serialized_backfill_spec) -> Result<YsqlBackfillPage> {
        // This should be safe from injection attacks because the parameters only consist of
        // characters [-,0-9a-f].
        std::string query_str = Format(
            "BACKFILL INDEX $0 WITH x'$1' READ TIME $2 PARTITION x'$3';",
            index_oid_int,
            b2a_hex(serialized_backfill_spec),
            read_time.ToUint64(),
            b2a_hex(partition_key));
        VLOG(1) << "BackfillIndexesForYsql: libpq query string: " << query_str;

        const auto tup = VERIFY_RESULT(QueryPostgresToDoBackfill(&conn, query_str));
        *num_rows_backfilled_in_index += std::get<2>(tup);
        return YsqlBackfillPage{std::get<0>(tup), std::get<1>(tup)};
      },
      number_of_rows_processed, backfilled_until));

  VLOG(1) << "Processed " << *number_of_rows_processed << " base table rows in this chunk. "
          << "Set backfilled_until to \"" << b2a_hex(*backfilled_until) << "\"";
  return Status::OK();
}

Status Tablet::BackfillTableForYsql(
    uint32_t src_oid, uint32_t dst_oid, uint32_t transform_oid,
    const std::string& backfill_from,
    const CoarseTimePoint deadline,
    const HybridTime read_time,
    const HostPort& pgsql_proxy_bind_address,
    const std::string& database_name,
    const uint64_t postgres_auth_key,
    uint64_t* number_of_rows_processed,
    std::string* backfilled_until) {
  LOG(INFO) << "Begin " << __func__ << " of tablet " << tablet_id() << " at " << read_time
            << " from row \"" << strings::b2a_hex(backfill_from)
            << "\" for online schema change src_oid=" << src_oid << " dst_oid=" << dst_oid;
  SlowdownBackfillForTests();

  BackfillParams backfill_params(deadline, true /* is_ysql */);
  auto conn = VERIFY_RESULT(CreateBackfillPGConn(
      pgsql_proxy_bind_address, database_name, postgres_auth_key,
      backfill_params.modified_deadline,
      pgwrapper::YbInternalConnKindWireName::kOnlineSchemaChangeBackfill));

  const std::string partition_key = metadata_->partition()->partition_key_start();

  // backfill_from is the DocDB key to resume at; empty means the start of the tablet.
  *number_of_rows_processed = 0;
  *backfilled_until = backfill_from;

  // Also bound the chunk by rows, so the master gets resume points, progress and a chance to
  // cancel at a tunable interval.
  RETURN_NOT_OK(RunYsqlBackfillPages(
      backfill_params, FLAGS_online_schema_change_backfill_rows_per_chunk,
      [&](const std::string& bfinstr) -> Result<YsqlBackfillPage> {
        // A NULL next_bfinstr becomes an empty spec, which has no next_row_key and so also means
        // done.
        std::string query_str = Format(
            "SELECT COALESCE(encode(next_bfinstr, 'hex'), ''), rows_processed::float8 "
            "FROM pg_catalog.yb_backfill_online_schema_change_chunk("
            "$0, $1, $2, $3, decode('$4', 'hex'), decode('$5', 'hex'))",
            src_oid, dst_oid, transform_oid,
            read_time.ToUint64(),
            b2a_hex(partition_key),
            b2a_hex(bfinstr));
        VLOG(1) << "BackfillTableForYsql: libpq query: " << query_str;

        const auto chunk = VERIFY_RESULT(QueryPostgresBackfillChunk(&conn, query_str));
        // next_row_key is empty only when the scan reached the end of the tablet.
        return YsqlBackfillPage{
            chunk.spec.next_row_key(), static_cast<uint64_t>(chunk.num_rows)};
      },
      number_of_rows_processed, backfilled_until));

  VLOG(1) << "Done " << __func__ << " of tablet " << tablet_id()
          << " processed " << *number_of_rows_processed << " rows"
          << " backfilled_until: \""
          << (backfilled_until->empty() ? "<end>" : b2a_hex(*backfilled_until)) << "\"";
  return Status::OK();
}

std::vector<ColumnId> Tablet::GetColumnSchemasForIndex(
    const std::vector<IndexInfo>& indexes) {
  std::unordered_set<ColumnId> col_ids_set;
  std::vector<ColumnId> columns;

  for (auto id : schema()->column_ids()) {
    if (schema()->is_key_column(id)) {
      col_ids_set.insert(id);
      columns.push_back(id);
    }
  }
  for (const IndexInfo& idx : indexes) {
    for (const auto& idx_col : idx.columns()) {
      if (col_ids_set.insert(idx_col.indexed_column_id).second) {
        columns.push_back(idx_col.indexed_column_id);
      }
    }
    if (idx.where_predicate_spec()) {
      for (const auto col_in_pred : idx.where_predicate_spec()->column_ids()) {
        ColumnId col_id_in_pred(col_in_pred);
        if (col_ids_set.insert(col_id_in_pred).second) {
          columns.push_back(col_id_in_pred);
        }
      }
    }
  }
  return columns;
}

namespace {

std::vector<TableId> GetIndexIds(const std::vector<IndexInfo>& indexes) {
  std::vector<TableId> index_ids;
  for (const IndexInfo& idx : indexes) {
    index_ids.push_back(idx.table_id());
  }
  return index_ids;
}

template <typename SomeVector>
void SleepToThrottleRate(
    SomeVector* index_requests, int32 row_access_rate_per_sec, CoarseTimePoint* last_flushed_at) {
  auto now = CoarseMonoClock::Now();
  if (row_access_rate_per_sec > 0) {
    auto duration_since_last_batch = MonoDelta(now - *last_flushed_at);
    auto expected_duration_ms =
        MonoDelta::FromMilliseconds(index_requests->size() * 1000 / row_access_rate_per_sec);
    DVLOG(3) << "Duration since last batch " << duration_since_last_batch << " expected duration "
             << expected_duration_ms
             << " extra time so sleep: " << expected_duration_ms - duration_since_last_batch;
    if (duration_since_last_batch < expected_duration_ms) {
      SleepFor(expected_duration_ms - duration_since_last_batch);
    }
  }
}

}  // namespace

Result<RequestScope> Tablet::CreateRequestScope(bool allow_when_closing) {
  RequestScope scope;
  if (transaction_participant_) {
    return RequestScope::Create(transaction_participant_.get(), allow_when_closing);
  }
  return scope;
}

// Should backfill the index with the information contained in this tablet.
// Assume that we are already in the Backfilling mode.
Status Tablet::BackfillIndexes(
    const std::vector<IndexInfo>& indexes,
    const std::string& backfill_from,
    const CoarseTimePoint deadline,
    const HybridTime read_time,
    uint64_t* number_of_rows_processed,
    std::string* backfilled_until,
    std::unordered_set<TableId>* failed_indexes) {
  TRACE(__func__);
  VLOG(2) << "Begin BackfillIndexes at " << read_time << " for " << AsString(indexes);
  SCOPED_WAIT_STATUS(BackfillIndex_WaitToBackfillTablet);
  SlowdownBackfillForTests();
  std::vector<TableId> index_ids = GetIndexIds(indexes);
  auto columns = GetColumnSchemasForIndex(indexes);

  dockv::ReaderProjection projection(*schema(), columns);
  // We must hold this RequestScope for the lifetime of this iterator to ensure backfill has a
  // consistent snapshot of the tablet w.r.t. transaction state.
  RequestScope scope = VERIFY_RESULT(CreateRequestScope());
  // The scan below reads via a direct iterator, not the guarded tserver read path, so register the
  // fixed backfill read time with the retention policy ourselves.  This rejects the read with
  // SnapshotTooOld if the history cutoff has already advanced past the read time (reading anyway
  // can silently return garbage-collected state and build an incorrect index) and prevents
  // compaction from garbage-collecting history past the read time for the duration of this chunk.
  ScopedReadOperation backfill_read_op;
  if (PREDICT_TRUE(FLAGS_backfill_index_check_snapshot_too_old)) {
    auto read_op_result = ScopedReadOperation::Create(
        this, RequireLease::kFalse, ReadHybridTime::SingleTime(read_time));
    if (!read_op_result.ok()) {
      if (read_op_result.status().IsSnapshotTooOld() && metrics()) {
        metrics()->Increment(TabletCounters::kBackfillReadsRejectedBelowHistoryCutoff);
      }
      LOG_WITH_PREFIX(WARNING) << "Rejecting index backfill read at " << read_time << ": "
                               << read_op_result.status();
      return STATUS_FORMAT(
          IllegalState, "Index backfill read of the indexed table failed: $0. $1",
          read_op_result.status().message().ToBuffer(), kBackfillReadSnapshotTooOldRemedy);
    }
    backfill_read_op = std::move(*read_op_result);
  }
  auto iter = VERIFY_RESULT(NewRowIterator(
      projection, ReadHybridTime::SingleTime(read_time), "" /* table_id */, deadline,
      docdb::SkipSeek(!backfill_from.empty())));
  QLTableRow row;
  docdb::IndexRequests index_requests;

  BackfillParams backfill_params{deadline, false /* is_ysql */};
  constexpr auto kProgressInterval = 1000;

  if (!backfill_from.empty()) {
    VLOG(1) << "Resuming backfill from " << b2a_hex(backfill_from);
    *backfilled_until = backfill_from;
    // For backfill we just position to current position, so filter key is not used.
    iter->SeekTuple(Slice(backfill_from), docdb::UpdateFilterKey::kFalse);
  }

  string resume_backfill_from;
  *number_of_rows_processed = 0;
  int TEST_number_rows_corrupted = 0;
  int TEST_number_rows_dropped = 0;

  auto arena = SharedThreadSafeArena();
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    if (index_requests.empty()) {
      *backfilled_until = iter->GetTupleId().ToBuffer();
      MaybeSleepToThrottleBackfill(backfill_params.start_time, *number_of_rows_processed);
    }

    if (!CanProceedToBackfillMoreRows(backfill_params, *number_of_rows_processed)) {
      resume_backfill_from = iter->GetTupleId().ToBuffer();
      break;
    }

    if (FLAGS_TEST_backfill_sabotage_frequency > 0 &&
        *number_of_rows_processed % FLAGS_TEST_backfill_sabotage_frequency == 0) {
      VLOG(1) << "Corrupting fetched row: " << row.ToString();
      // Corrupt first key column, since index should not be built on primary key
      row.MarkTombstoned(schema()->column_id(0));
      TEST_number_rows_corrupted++;
    }

    if (FLAGS_TEST_backfill_drop_frequency > 0 &&
        *number_of_rows_processed % FLAGS_TEST_backfill_drop_frequency == 0) {
      (*number_of_rows_processed)++;
      VLOG(1) << "Dropping fetched row: " << row.ToString();
      TEST_number_rows_dropped++;
      continue;
    }

    DVLOG(2) << "Building index for fetched row: " << row.ToString();
    RETURN_NOT_OK(UpdateIndexInBatches(
        row, indexes, read_time, backfill_params.deadline, arena, &index_requests,
        failed_indexes));

    if (++(*number_of_rows_processed) % kProgressInterval == 0) {
      VLOG(1) << "Processed " << *number_of_rows_processed << " rows";
    }
  }
  // Destruct RequestScope once iterator is no longer used to ensure transaction participant can
  // clean-up old transactions.
  scope = RequestScope();

  if (FLAGS_TEST_backfill_sabotage_frequency > 0) {
    LOG(INFO) << "In total, " << TEST_number_rows_corrupted
              << " rows were corrupted in index backfill.";
  }

  if (FLAGS_TEST_backfill_drop_frequency > 0) {
    LOG(INFO) << "In total, " << TEST_number_rows_dropped
              << " rows were dropped in index backfill.";
  }

  VLOG(1) << "Processed " << *number_of_rows_processed << " rows";
  RETURN_NOT_OK(FlushWriteIndexBatch(
      read_time, backfill_params.deadline, arena, &index_requests, failed_indexes));
  MaybeSleepToThrottleBackfill(backfill_params.start_time, *number_of_rows_processed);
  *backfilled_until = resume_backfill_from;
  LOG(INFO) << "Done BackfillIndexes at " << read_time << " for " << AsString(index_ids)
            << " until "
            << (backfilled_until->empty() ? "<end of the tablet>" : b2a_hex(*backfilled_until));
  return Status::OK();
}

Status Tablet::UpdateIndexInBatches(
    const QLTableRow& row,
    const std::vector<IndexInfo>& indexes,
    const HybridTime write_time,
    const CoarseTimePoint deadline,
    ThreadSafeArenaPtr& arena,
    docdb::IndexRequests* index_requests,
    std::unordered_set<TableId>* failed_indexes) {
  const QLTableRow& kEmptyRow = QLTableRow::empty_row();
  qlexpr::QLExprExecutor expr_executor;

  for (const IndexInfo& index : indexes) {
    auto* const index_request = VERIFY_RESULT(
        docdb::CreateAndSetupIndexInsertRequest(
            &expr_executor, /* index_has_write_permission */ true,
            kEmptyRow, row, &index, *arena, index_requests));
    if (index_request) {
      index_request->set_is_backfill(true);
    }
  }

  // Update the index write op.
  return FlushWriteIndexBatchIfRequired(
      write_time, deadline, arena, index_requests, failed_indexes);
}

Result<std::shared_ptr<YBSession>> Tablet::GetSessionForVerifyOrBackfill(
    const CoarseTimePoint deadline) {
  if (!client_future_.valid()) {
    return STATUS_FORMAT(IllegalState, "Client future is not set up for $0", tablet_id());
  }

  auto client = client_future_.get();
  return client->NewSession(deadline);
}

Status Tablet::FlushWriteIndexBatchIfRequired(
    const HybridTime write_time,
    const CoarseTimePoint deadline,
    ThreadSafeArenaPtr& arena,
    docdb::IndexRequests* index_requests,
    std::unordered_set<TableId>* failed_indexes) {
  if (index_requests->size() < FLAGS_backfill_index_write_batch_size) {
    return Status::OK();
  }
  RETURN_NOT_OK(FlushWriteIndexBatch(write_time, deadline, arena, index_requests, failed_indexes));
  arena = SharedThreadSafeArena();
  return Status::OK();
}

Status Tablet::FlushWriteIndexBatch(
    const HybridTime write_time,
    const CoarseTimePoint deadline,
    const ThreadSafeArenaPtr& arena,
    docdb::IndexRequests* index_requests,
    std::unordered_set<TableId>* failed_indexes) {
  if (!client_future_.valid()) {
    return STATUS_FORMAT(IllegalState, "Client future is not set up for $0", tablet_id());
  }
  std::shared_ptr<YBSession> session = VERIFY_RESULT(GetSessionForVerifyOrBackfill(deadline));

  std::unordered_set<
      client::YBqlWriteOpPtr, client::YBqlWritePrimaryKeyComparator,
      client::YBqlWritePrimaryKeyComparator>
      ops_by_primary_key;
  std::vector<shared_ptr<client::YBqlWriteOp>> write_ops;

  constexpr int kMaxNumRetries = 10;
  auto metadata_cache = YBMetaDataCache();
  SCHECK(metadata_cache, IllegalState, "Table metadata cache is not present for index update");

  for (const auto& [index_info, request] : *index_requests) {
    auto index_table = VERIFY_RESULT(metadata_cache->GetTable(index_info->table_id()));

    shared_ptr<client::YBqlWriteOp> index_op(index_table->NewQLWrite(arena, request));
    index_op->set_write_time_for_backfill(write_time);
    if (index_table->IsUniqueIndex()) {
      if (ops_by_primary_key.count(index_op) > 0) {
        VLOG(2) << "Splitting the batch of writes because " << index_op->ToString()
                << " collides with an existing update in this batch.";
        VLOG(1) << "Flushing " << ops_by_primary_key.size() << " ops to the index";
        RETURN_NOT_OK(FlushWithRetries(session, write_ops, kMaxNumRetries, failed_indexes));
        VLOG(3) << "Done flushing ops to the index";
        ops_by_primary_key.clear();
      }
      ops_by_primary_key.insert(index_op);
    }
    session->Apply(index_op);
    write_ops.push_back(index_op);
  }

  VLOG(1) << Format("Flushing $0 ops to the index",
                    (!ops_by_primary_key.empty() ? ops_by_primary_key.size()
                                                 : write_ops.size()));
  RETURN_NOT_OK(FlushWithRetries(session, write_ops, kMaxNumRetries, failed_indexes));
  index_requests->clear();

  return Status::OK();
}

template <typename SomeYBqlOp>
Status Tablet::FlushWithRetries(
    shared_ptr<YBSession> session,
    const std::vector<shared_ptr<SomeYBqlOp>>& index_ops,
    int num_retries,
    std::unordered_set<TableId>* failed_indexes) {
  auto retries_left = num_retries;
  std::vector<std::shared_ptr<SomeYBqlOp>> pending_ops = index_ops;
  UnorderedStringMap<std::string, int32_t> error_msg_cnts;
  do {
    std::vector<std::shared_ptr<SomeYBqlOp>> failed_ops;
    // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
    RETURN_NOT_OK_PREPEND(session->TEST_Flush(), "Flush failed.");
    VLOG(3) << "Done flushing ops to the index";
    for (auto index_op : pending_ops) {
      if (index_op->response().status() == QLResponsePB::YQL_STATUS_OK) {
        continue;
      }

      VLOG(2) << "Got response " << AsString(index_op->response()) << " for "
              << AsString(index_op->request());
      if (index_op->response().status() != QLResponsePB::YQL_STATUS_RESTART_REQUIRED_ERROR) {
        failed_indexes->insert(index_op->table()->id());
        std::string_view error_message = index_op->response().error_message();
        error_msg_cnts[std::string(error_message)]++;
        VLOG_WITH_PREFIX(3) << "Failing index " << index_op->table()->id()
                            << " due to non-retryable errors " << error_message;
        continue;
      }

      failed_ops.push_back(index_op);
      session->Apply(index_op);
    }

    if (!failed_ops.empty()) {
      VLOG(1) << Format("Flushing $0 failed ops again to the index", failed_ops.size());
    }
    pending_ops = std::move(failed_ops);
  } while (!pending_ops.empty() && --retries_left > 0);

  if (!failed_indexes->empty()) {
    VLOG_WITH_PREFIX(1) << "Failed due to non-retryable errors " << AsString(*failed_indexes);
  }
  if (!pending_ops.empty()) {
    for (auto index_op : pending_ops) {
      failed_indexes->insert(index_op->table()->id());
      error_msg_cnts[std::string(index_op->response().error_message())]++;
    }
    VLOG_WITH_PREFIX(1) << "Failed indexes including retryable and non-retryable errors are "
                        << AsString(*failed_indexes);
  }
  return (
      failed_indexes->empty()
          ? Status::OK()
          : STATUS_FORMAT(
                IllegalState, "Index op failed for $0 requests after $1 retries with errors: $2",
                pending_ops.size(), num_retries, AsString(error_msg_cnts)));
}

Status Tablet::VerifyIndexTableConsistencyForCQL(
    const std::vector<IndexInfo>& indexes,
    const std::string& start_key,
    const int num_rows,
    const CoarseTimePoint deadline,
    const HybridTime read_time,
    std::unordered_map<TableId, uint64>* consistency_stats,
    std::string* verified_until) {
  std::vector<TableId> index_ids = GetIndexIds(indexes);
  auto columns = GetColumnSchemasForIndex(indexes);
  return VerifyTableConsistencyForCQL(
      index_ids, columns, start_key, num_rows, deadline, read_time, false, consistency_stats,
      verified_until);
}

Status Tablet::VerifyMainTableConsistencyForCQL(
    const TableId& main_table_id,
    const std::string& start_key,
    const int num_rows,
    const CoarseTimePoint deadline,
    const HybridTime read_time,
    std::unordered_map<TableId, uint64>* consistency_stats,
    std::string* verified_until) {
  const auto& columns = schema()->column_ids();
  const std::vector<TableId>& table_ids = {main_table_id};
  return VerifyTableConsistencyForCQL(
      table_ids, columns, start_key, num_rows, deadline, read_time, true, consistency_stats,
      verified_until);
}

Status Tablet::VerifyTableConsistencyForCQL(
    const std::vector<TableId>& table_ids,
    const std::vector<ColumnId>& columns,
    const std::string& start_key,
    const int num_rows,
    const CoarseTimePoint deadline,
    const HybridTime read_time,
    const bool is_main_table,
    std::unordered_map<TableId, uint64>* consistency_stats,
    std::string* verified_until) {
  dockv::ReaderProjection projection(*schema(), columns);
  // We must hold this RequestScope for the lifetime of this iterator to ensure verification has a
  // consistent snapshot of the tablet w.r.t. transaction state.
  RequestScope scope = VERIFY_RESULT(CreateRequestScope());
  auto iter = VERIFY_RESULT(NewRowIterator(
      projection, ReadHybridTime::SingleTime(read_time), "" /* table_id */, deadline));

  if (!start_key.empty()) {
    VLOG(2) << "Starting verify index from " << b2a_hex(start_key);
    iter->SeekTuple(Slice(start_key), docdb::UpdateFilterKey::kFalse);
  }

  constexpr int kProgressInterval = 1000;
  CoarseTimePoint last_flushed_at;

  QLTableRow row;
  std::vector<std::pair<const TableId, QLReadRequestMsg*>> requests;
  std::unordered_set<TableId> failed_indexes;
  std::string resume_verified_from;

  int rows_verified = 0;
  auto arena = SharedThreadSafeArena();
  while (VERIFY_RESULT(iter->FetchNext(&row)) && rows_verified < num_rows &&
         CoarseMonoClock::Now() < deadline) {
    resume_verified_from = iter->GetTupleId().ToBuffer();
    VLOG(1) << "Verifying index for main table row: " << row.ToString();

    RETURN_NOT_OK(VerifyTableInBatches(
        row, table_ids, read_time, deadline, is_main_table, arena, &requests, &last_flushed_at,
        &failed_indexes, consistency_stats));
    if (++rows_verified % kProgressInterval == 0) {
      VLOG(1) << "Verified " << rows_verified << " rows";
    }
    *verified_until = resume_verified_from;
  }
  // Destruct RequestScope once iterator is no longer used to ensure transaction participant can
  // clean-up old transactions.
  scope = RequestScope();
  return FlushVerifyBatch(
      read_time, deadline, arena, &requests, &last_flushed_at, &failed_indexes, consistency_stats);
}

namespace {

QLConditionMsg* InitWhereOp(QLReadRequestMsg* req) {
  // Add the hash column values
  DCHECK(req->hashed_column_values().empty());

  // Add the range column values to the where clause
  auto* where_pb = req->mutable_where_expr()->mutable_condition();
  if (!where_pb->has_op()) {
    where_pb->set_op(QL_OP_AND);
  }
  DCHECK_EQ(where_pb->op(), QL_OP_AND);
  return where_pb;
}

void SetSelectedExprToTrue(QLReadRequestMsg* req) {
  // Set TRUE as selected exprs helps reduce
  // the need for row retrieval in the index read request
  req->add_selected_exprs()->mutable_value()->set_bool_value(true);
  auto* rsrow_desc = req->mutable_rsrow_desc();
  auto* rscol_desc = rsrow_desc->add_rscol_descs();
  rscol_desc->ref_name("1");
  rscol_desc->mutable_ql_type()->set_main(PersistentDataType::BOOL);
}

Status WhereMainTableToPB(
    const QLTableRow& key,
    const IndexInfo& index_info,
    const Schema& main_table_schema,
    QLReadRequestMsg* req) {
  std::unordered_map<ColumnId, ColumnId> column_id_map;
  for (const auto& col : index_info.columns()) {
    column_id_map.insert({col.indexed_column_id, col.column_id});
  }

  auto column_refs = req->mutable_column_refs();
  auto* where_pb = InitWhereOp(req);

  for (const auto& col_id : main_table_schema.column_ids()) {
    if (main_table_schema.is_hash_key_column(col_id)) {
      *req->add_hashed_column_values()->mutable_value() = *key.GetValue(column_id_map[col_id]);
      column_refs->add_ids(col_id);
    } else {
      auto it = column_id_map.find(col_id);
      if (it != column_id_map.end()) {
        auto* col_cond_pb = where_pb->add_operands()->mutable_condition();
        col_cond_pb->set_op(QL_OP_EQUAL);
        col_cond_pb->add_operands()->set_column_id(col_id);
        *col_cond_pb->add_operands()->mutable_value() = *key.GetValue(it->second);
        column_refs->add_ids(col_id);
      }
    }
  }

  SetSelectedExprToTrue(req);
  return Status::OK();
}

// Schema is index schema while key is row from main table
Status WhereIndexToPB(
    const QLTableRow& key,
    const IndexInfo& index_info,
    const Schema& schema,
    QLReadRequestMsg* req) {
  auto* where_pb = InitWhereOp(req);
  auto column_refs = req->mutable_column_refs();

  for (size_t idx = 0; idx < index_info.columns().size(); idx++) {
    const ColumnId& column_id = index_info.column(idx).column_id;
    const ColumnId& indexed_column_id = index_info.column(idx).indexed_column_id;
    if (schema.is_hash_key_column(column_id)) {
      *req->add_hashed_column_values()->mutable_value() = *key.GetValue(indexed_column_id);
    } else {
      auto* col_cond_pb = where_pb->add_operands()->mutable_condition();
      col_cond_pb->set_op(QL_OP_EQUAL);
      col_cond_pb->add_operands()->set_column_id(column_id);
      *col_cond_pb->add_operands()->mutable_value() = *key.GetValue(indexed_column_id);
    }
    column_refs->add_ids(column_id);
  }

  SetSelectedExprToTrue(req);
  return Status::OK();
}

}  // namespace

Status Tablet::VerifyTableInBatches(
    const QLTableRow& row,
    const std::vector<TableId>& table_ids,
    const HybridTime read_time,
    const CoarseTimePoint deadline,
    const bool is_main_table,
    const ThreadSafeArenaPtr& arena,
    std::vector<std::pair<const TableId, QLReadRequestMsg*>>* requests,
    CoarseTimePoint* last_flushed_at,
    std::unordered_set<TableId>* failed_indexes,
    std::unordered_map<TableId, uint64>* consistency_stats) {
  auto client = client_future_.get();
  auto local_index_info = metadata_->primary_table_info()->index_info.get();
  for (const TableId& table_id : table_ids) {
    std::shared_ptr<client::YBTable> table;
    RETURN_NOT_OK(client->OpenTable(table_id, &table));
    std::shared_ptr<client::YBqlReadOp> read_op(table->NewQLSelect(arena));

    auto* req = read_op->mutable_request();
    if (is_main_table) {
      RETURN_NOT_OK(WhereMainTableToPB(row, *local_index_info, table->InternalSchema(), req));
    } else {
      RETURN_NOT_OK(WhereIndexToPB(row, table->index_info(), table->InternalSchema(), req));
    }

    requests->emplace_back(table_id, req);
  }

  return FlushVerifyBatchIfRequired(
      read_time, deadline, arena, requests, last_flushed_at, failed_indexes, consistency_stats);
}

Status Tablet::FlushVerifyBatchIfRequired(
    const HybridTime read_time,
    const CoarseTimePoint deadline,
    const ThreadSafeArenaPtr& arena,
    std::vector<std::pair<const TableId, QLReadRequestMsg*>>* requests,
    CoarseTimePoint* last_flushed_at,
    std::unordered_set<TableId>* failed_indexes,
    std::unordered_map<TableId, uint64>* consistency_stats) {
  if (requests->size() < FLAGS_verify_index_read_batch_size) {
    return Status::OK();
  }
  return FlushVerifyBatch(
      read_time, deadline, arena, requests, last_flushed_at, failed_indexes, consistency_stats);
}

Status Tablet::FlushVerifyBatch(
    const HybridTime read_time,
    const CoarseTimePoint deadline,
    const ThreadSafeArenaPtr& arena,
    std::vector<std::pair<const TableId, QLReadRequestMsg*>>* requests,
    CoarseTimePoint* last_flushed_at,
    std::unordered_set<TableId>* failed_indexes,
    std::unordered_map<TableId, uint64>* consistency_stats) {
  std::vector<client::YBqlReadOpPtr> read_ops;
  std::shared_ptr<YBSession> session = VERIFY_RESULT(GetSessionForVerifyOrBackfill(deadline));

  auto client = client_future_.get();
  for (const auto& [table_id, request] : *requests) {
    client::YBTablePtr table;
    RETURN_NOT_OK(client->OpenTable(table_id, &table));

    client::YBqlReadOpPtr read_op(table->NewQLRead(arena, request));
    read_op->SetReadTime(ReadHybridTime::SingleTime(read_time));

    session->Apply(read_op);

    // Note: always emplace at tail because row keys must
    // correspond sequentially with the read_ops in the vector
    read_ops.push_back(read_op);
  }

  RETURN_NOT_OK(FlushWithRetries(session, read_ops, 0, failed_indexes));

  for (size_t idx = 0; idx < requests->size(); idx++) {
    const client::YBqlReadOpPtr& read_op = read_ops[idx];
    auto row_block = read_op->MakeRowBlock();
    if (row_block && row_block->row_count() == 1) continue;
    (*consistency_stats)[read_op->table()->id()]++;
  }

  SleepToThrottleRate(requests, FLAGS_verify_index_rate_rows_per_sec, last_flushed_at);
  *last_flushed_at = CoarseMonoClock::Now();
  requests->clear();

  return Status::OK();
}

ScopedRWOperationPause Tablet::PauseReadWriteOperations(
    BlockingRocksDbShutdownStart blocking_rocksdb_shutdown_start, const Stop stop) {
  VTRACE(1, LogPrefix());
  LOG_SLOW_EXECUTION(WARNING, 1000,
                     Format("$0Waiting for pending ops to complete", LogPrefix())) {
    return ScopedRWOperationPause(
        blocking_rocksdb_shutdown_start ? &pending_op_counter_blocking_rocksdb_shutdown_start_
                                        : &pending_op_counter_not_blocking_rocksdb_shutdown_start_,
        CoarseTimePoint::max(), stop);
  }
  FATAL_ERROR("Unreachable code -- the previous block must always return");
}

ScopedRWOperation Tablet::CreateScopedRWOperationNotBlockingRocksDbShutdownStart(
    const CoarseTimePoint deadline) const {
  return ScopedRWOperation(&pending_op_counter_not_blocking_rocksdb_shutdown_start_, deadline);
}

ScopedRWOperation Tablet::CreateScopedRWOperationBlockingRocksDbShutdownStart(
    const CoarseTimePoint deadline) const {
  return ScopedRWOperation(&pending_op_counter_blocking_rocksdb_shutdown_start_, deadline);
}

Status Tablet::ModifyFlushedFrontier(
    const docdb::ConsensusFrontier& frontier,
    rocksdb::FrontierModificationMode mode,
    FlushFlags flags) {
  LongOperationTracker long_operation_tracker("Modify flushed frontier", 5s);
  // Snapshot operations modify the flushed frontier on the Raft apply path, so its steps are
  // logged like theirs.
  auto step_start = MonoTime::Now();
  // We should always flush RocksDBs before modifying their frontiers, otherwise if we crash between
  // frontier is modified and regular DB is flushed we can lose data because of skipping ops replay
  // during local bootstrap.
  RETURN_NOT_OK(Flush(
      FlushMode::kSync, flags | FlushFlags::kRegular | FlushFlags::kIntents,
      rocksdb::FlushOptions::kNeverIgnore, rocksdb::FlushReason::kFlushedFrontierModification));
  step_start = LogSnapshotStepDone(LogPrefix(), "Flushed frontier flush", step_start);
  const Status s = regular_db_->ModifyFlushedFrontier(frontier.Clone(), mode);
  if (PREDICT_FALSE(!s.ok())) {
    auto status = STATUS(IllegalState, "Failed to set flushed frontier", s.ToString());
    LOG_WITH_PREFIX(WARNING) << status;
    return status;
  }
  step_start = LogSnapshotStepDone(LogPrefix(), "Regular DB flushed frontier write", step_start);
  {
    auto flushed_frontier = regular_db_->GetFlushedFrontier();
    const auto& consensus_flushed_frontier = *down_cast<docdb::ConsensusFrontier*>(
        flushed_frontier.get());
    DCHECK_EQ(frontier.op_id(), consensus_flushed_frontier.op_id());
    DCHECK_EQ(frontier.hybrid_time(), consensus_flushed_frontier.hybrid_time());
  }

  if (FLAGS_TEST_tablet_verify_flushed_frontier_after_modifying &&
      mode == rocksdb::FrontierModificationMode::kForce) {
    LOG(INFO) << "Verifying that flushed frontier was force-set successfully";
    string test_data_dir = VERIFY_RESULT(Env::Default()->GetTestDirectory());
    const string checkpoint_dir_for_test = Format(
        "$0/test_checkpoint_$1_$2", test_data_dir, tablet_id(), MonoTime::Now().ToUint64());
    RETURN_NOT_OK(
        rocksdb::checkpoint::CreateCheckpoint(regular_db_.get(), checkpoint_dir_for_test));
    auto se = ScopeExit([checkpoint_dir_for_test] {
      CHECK_OK(Env::Default()->DeleteRecursively(checkpoint_dir_for_test));
    });
    rocksdb::Options rocksdb_options;
    docdb::InitRocksDBOptions(
        &rocksdb_options, LogPrefix(), tablet_id(), /* statistics = */ nullptr, tablet_options_,
        docdb::StorageDbType::kRegular, rocksdb::BlockBasedTableOptions(),
        hash_for_data_root_dir(metadata_->data_root_dir()));
    rocksdb_options.create_if_missing = false;
    LOG_WITH_PREFIX(INFO) << "Opening the test RocksDB at " << checkpoint_dir_for_test
        << ", expecting to see flushed frontier of " << frontier.ToString();
    std::unique_ptr<rocksdb::DB> test_db = VERIFY_RESULT(
        rocksdb::DB::Open(rocksdb_options, checkpoint_dir_for_test));
    LOG_WITH_PREFIX(INFO) << "Getting flushed frontier from test RocksDB at "
                          << checkpoint_dir_for_test;
    auto restored_flushed_frontier = test_db->GetFlushedFrontier();
    if (!restored_flushed_frontier) {
      LOG_WITH_PREFIX(FATAL) << LogPrefix() << "Restored flushed frontier not present";
    }
    CHECK_EQ(
        frontier,
        down_cast<docdb::ConsensusFrontier&>(*restored_flushed_frontier));
    LOG_WITH_PREFIX(INFO) << "Successfully verified persistently stored flushed frontier: "
        << frontier.ToString();
  }

  if (intents_db_) {
    // It is OK to flush intents even if the regular DB is not yet flushed,
    // because it would wait for flush of regular DB if we have unflushed intents.
    // Otherwise it does not matter which flushed op id is stored.
    RETURN_NOT_OK(intents_db_->ModifyFlushedFrontier(frontier.Clone(), mode));
    LogSnapshotStepDone(LogPrefix(), "Intents DB flushed frontier write", step_start);
  }

  return Status::OK();
}

Status Tablet::Truncate(TruncateOperation* operation) {
  if (metadata_->table_type() == TableType::TRANSACTION_STATUS_TABLE_TYPE) {
    // We use only Raft log for transaction status table.
    return Status::OK();
  }

  auto op_pauses = StartShutdownStorages(DisableFlushOnShutdown::kTrue, AbortOps::kTrue);

  // Check if tablet is in shutdown mode.
  if (IsShutdownRequested()) {
    return STATUS(IllegalState, "Tablet was shut down");
  }

  const rocksdb::SequenceNumber sequence_number = regular_db_->GetLatestSequenceNumber();
  const string db_dir = regular_db_->GetName();

  auto s = DeleteStorages(CompleteShutdownStorages(op_pauses));
  if (PREDICT_FALSE(!s.ok())) {
    LOG_WITH_PREFIX(WARNING) << "Failed to clean up db dir " << db_dir << ": " << s;
    return STATUS(IllegalState, "Failed to clean up db dir", s.ToString());
  }

  // Create a new database.
  // Note: db_dir == metadata()->rocksdb_dir() is still valid db dir.
  s = OpenKeyValueTablet();
  if (PREDICT_FALSE(!s.ok())) {
    LOG_WITH_PREFIX(WARNING) << "Failed to create a new db: " << s;
    return s;
  }

  docdb::ConsensusFrontier frontier;
  frontier.set_op_id(operation->op_id());
  frontier.set_hybrid_time(operation->hybrid_time());
  // We use the kUpdate mode here, because unlike the case of restoring a snapshot to a completely
  // different tablet in an arbitrary Raft group, here there is no possibility of the flushed
  // frontier needing to go backwards.
  RETURN_NOT_OK(ModifyFlushedFrontier(
      frontier, rocksdb::FrontierModificationMode::kUpdate,
      FlushFlags::kAllDbs | FlushFlags::kNoScopedOperation));
  // The vector indexes were replaced together with the regular DB. Without this stamp the new
  // ones start from an empty frontier, and bootstrap replays the truncated writes back into them.
  // Stamped here rather than in ModifyFlushedFrontier: every snapshot op goes through that one, and
  // each stamp adds a chunk to the index manifest.
  RETURN_NOT_OK(
      vector_indexes_->ModifyFlushedFrontier(frontier, rocksdb::FrontierModificationMode::kUpdate));

  LOG_WITH_PREFIX(INFO) << "Created new db for truncated tablet";
  LOG_WITH_PREFIX(INFO) << "Sequence numbers: old=" << sequence_number
                        << ", new=" << regular_db_->GetLatestSequenceNumber();

  // Ensure that op_pauses stays in scope throughout this function.
  for (auto* op_pause : op_pauses.AsArray()) {
    LOG_IF(FATAL, !op_pause->ok()) << op_pause->status();
  }

  // Compactions are enabled only after the pause is released, see
  // TabletSnapshots::RestoreCheckpoint. During bootstrap EnableCompactions does nothing, and
  // CompleteStartup enables them.
  op_pauses.Reset();
  s = EnableCompactions(/* blocking_rocksdb_shutdown_start_ops_pause = */ nullptr);
  return s.IsShutdownInProgress() ? Status::OK() : s;
}

void Tablet::UpdateMonotonicCounter(int64_t value) {
  int64_t counter = monotonic_counter_;
  while (true) {
    if (counter >= value) {
      break;
    }
    if (monotonic_counter_.compare_exchange_weak(counter, value)) {
      break;
    }
  }
}

////////////////////////////////////////////////////////////
// Tablet
////////////////////////////////////////////////////////////

Result<bool> Tablet::HasSSTables() const {
  if (!regular_db_) {
    return false;
  }

  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  std::vector<rocksdb::LiveFileMetaData> live_files_metadata;
  regular_db_->GetLiveFilesMetaData(&live_files_metadata);
  return !live_files_metadata.empty();
}

Result<DocDbPersistentState> Tablet::GetPersistentState(bool invalid_if_no_new_data) const {
  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  DocDbPersistentState result;
  // Frontiers alone, e.g. of applies that only took row locks, need no WAL kept for the regular DB.
  // Otherwise WAL would grow on a tablet with only such applies, since nothing flushes them.
  result.regular = docdb::MaxPersistentOpIdForDb(
      regular_db_.get(), invalid_if_no_new_data, storage::IncludeMemTableWithoutEntries::kFalse);
  result.intents = docdb::MaxPersistentOpIdForDb(
      intents_db_.get(), invalid_if_no_new_data, storage::IncludeMemTableWithoutEntries::kTrue);
  vector_indexes_->FillPersistentStates(result.vector_indexes, invalid_if_no_new_data);
  return result;
}

Result<int64_t> Tablet::EarliestNeededLogIndex(
    const yb::OpId& latest_log_entry_op_id, const LogIndexFactorCallback& add_factor,
    const LogSizeRetainedCallback& log_size_retained) {
  FlushIntentsDbIfNecessary(latest_log_entry_op_id, log_size_retained);
  auto persistent_state = VERIFY_RESULT(GetPersistentState(true /* invalid_if_no_new_data */));
  int64_t min_index = std::numeric_limits<int64_t>::max();
  auto add_storage = [&min_index, &add_factor](const char* name, const OpId& op_id) {
    if (!op_id.valid()) {
      return;
    }
    min_index = std::min(min_index, op_id.index);
    add_factor(name, op_id.index, std::string());
  };
  add_storage("max persistent regular op ID idx", persistent_state.regular);
  add_storage("max persistent intents op ID idx", persistent_state.intents);
  return std::min(
      min_index,
      VERIFY_RESULT(EarliestNeededLogIndexForVectorIndexes(latest_log_entry_op_id, add_factor)));
}

Result<int64_t> Tablet::EarliestNeededLogIndexForVectorIndexes(
    const yb::OpId& latest_log_entry_op_id, const LogIndexFactorCallback& add_factor) {
  int64_t min_index = std::numeric_limits<int64_t>::max();
  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  auto vector_indexes = vector_indexes_->List();
  if (!vector_indexes) {
    return min_index;
  }

  // Vector indexes are reduced to one factor, naming each index and its OpId, so that a tablet
  // with several of them does not emit a row per index with no way to tell them apart.
  std::string details;
  for (const auto& vector_index : *vector_indexes) {
    auto flush_ability =
        vector_index->GetFlushAbility(storage::IncludeMemTableWithoutEntries::kTrue);
    if (flush_ability == rocksdb::FlushAbility::kNoNewData) {
      continue;
    }
    // Bound by the oldest operation the index holds in memory rather than by its flushed OpId: a
    // backfill chunk is stamped with the OpId of the index creation while its entries come from
    // the regular DB, so a backfilled index lags the log tail without needing the WAL. Backfill
    // entries carry no OpId, so an empty smallest in-memory OpId means all unflushed entries are
    // from backfill.
    auto frontier = vector_index->GetInMemoryFrontier(storage::UpdateUserValueType::kSmallest);
    if (!frontier) {
      continue;
    }
    auto op_id = down_cast<const docdb::ConsensusFrontier&>(*frontier).op_id();
    if (op_id.empty()) {
      continue;
    }
    min_index = std::min(min_index, op_id.index);
    if (!details.empty()) {
      details += ", ";
    }
    details += Format("$0: $1", vector_index->table_id(), op_id.index);

    auto index_delta = latest_log_entry_op_id.index - op_id.index;
    if (index_delta > FLAGS_vector_index_num_raft_ops_to_force_flush &&
        flush_ability == rocksdb::FlushAbility::kHasNewData) {
      LOG_WITH_PREFIX(INFO)
          << "Force flushing vector index " << vector_index->table_id() << ", it holds operations "
          << index_delta << " behind the log tail, while only "
          << FLAGS_vector_index_num_raft_ops_to_force_flush << " is allowed";
      WARN_NOT_OK(vector_index->Flush(), "Flush vector index failed");
    }
  }
  if (min_index != std::numeric_limits<int64_t>::max()) {
    add_factor("min unflushed vector index op ID idx", min_index, Format(" ($0)", details));
  }
  return min_index;
}

void Tablet::FlushIntentsDbIfNecessary(
    const yb::OpId& lastest_log_entry_op_id, const LogSizeRetainedCallback& log_size_retained) {
  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  if (!scoped_read_operation.ok() || !intents_db_) {
    return;
  }

  // Frontiers without entries, e.g. of an intents removal that found nothing, need a flush too.
  auto frontier_op_id = [this](storage::UpdateUserValueType type) -> std::optional<OpId> {
    auto frontier = GetMutableMemTableFrontierFromDb(
        intents_db_.get(), type, rocksdb::IncludeMemTableWithoutEntries::kTrue);
    if (!frontier) {
      return std::nullopt;
    }
    return down_cast<const docdb::ConsensusFrontier&>(*frontier).op_id();
  };
  auto flush = [this](rocksdb::FlushReason reason) {
    rocksdb::FlushOptions options(reason);
    options.wait = false;
    WARN_NOT_OK(intents_db_->Flush(options), "Flush intents db failed");
  };

  auto newest_op_id = frontier_op_id(storage::UpdateUserValueType::kLargest);
  if (!newest_op_id) {
    return;
  }
  auto index_delta = lastest_log_entry_op_id.index - newest_op_id->index;
  if (index_delta > FLAGS_num_raft_ops_to_force_idle_intents_db_to_flush) {
    LOG_WITH_PREFIX(INFO)
        << "Force flushing intents DB since it was not flushed for " << index_delta
        << " operations, while only " << FLAGS_num_raft_ops_to_force_idle_intents_db_to_flush
        << " is allowed";
    flush(rocksdb::FlushReason::kIdleIntents);
    return;
  }

  // Steady writes keep the newest op recent, so also bound the WAL retained for the oldest one.
  auto max_log_size = FLAGS_intents_db_wal_size_mb_to_force_flush * 1_MB;
  if (max_log_size == 0) {
    return;
  }
  auto oldest_op_id = frontier_op_id(storage::UpdateUserValueType::kSmallest);
  if (!oldest_op_id) {
    return;
  }
  auto log_size = log_size_retained(oldest_op_id->index);
  if (log_size <= max_log_size) {
    return;
  }
  LOG_WITH_PREFIX(INFO)
      << "Force flushing intents DB since the WAL retained for its oldest unflushed operation "
      << *oldest_op_id << " is " << log_size << " bytes, while only " << max_log_size
      << " is allowed";
  flush(rocksdb::FlushReason::kLogRetention);
}

Status Tablet::MayAdvanceDeactivatedVectorIndexesFlushedOpId() {
  if (!FLAGS_advance_deactivated_vector_index_flushed_op_id) {
    return Status::OK();
  }
  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);
  if (!regular_db_) {
    return Status::OK();
  }
  // Read before the indexes' flush ability, as in MayModifyIntentsDbFlushedOpId. A row that passes
  // the write gate is registered in the index's mutable chunk while its regular DB write is
  // applied, so an index that took rows from an operation up to this OpId still has them
  // unflushed, or already in the manifest.
  auto regular_op_id = docdb::MaxPersistentOpIdForDb(
      regular_db_.get(), /* invalid_if_no_new_data= */ false,
      storage::IncludeMemTableWithoutEntries::kTrue);
  if (!regular_op_id.is_valid_not_empty()) {
    return Status::OK();
  }
  vector_indexes_->AdvanceDeactivatedFlushedOpIds(regular_op_id);
  return Status::OK();
}

Status Tablet::MayModifyIntentsDbFlushedOpId() {
  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);
  if (!intents_db_ || !regular_db_) {
    return Status::OK();
  }

  OpId regular_op_id = docdb::MaxPersistentOpIdForDb(
      regular_db_.get(), /*invalid_if_no_new_data*/ false,
      storage::IncludeMemTableWithoutEntries::kTrue);
  OpId intents_op_id = docdb::MaxPersistentOpIdForDb(
      intents_db_.get(), /*invalid_if_no_new_data*/ false,
      storage::IncludeMemTableWithoutEntries::kTrue);

  // Read the flag AFTER 'regular_op_id', never before. An external batch goes through these steps,
  // in this order:
  //   1. its entries are written into the regular db memtable M;
  //   2. still inside that same write, NonTransactionalBatchWriter::Apply clears the flag -- and
  //      only after Apply returns does WriteBatch::Iterate stamp M's frontier with the op id;
  //   3. M is switched, which needs the write thread, so only after that write completes;
  //   4. M is flushed, and only now does the batch's op id reach regular_op_id.
  // So if 'regular_op_id' covers an external batch, the flag was cleared in step 2, before its op
  // id was even stamped into M's frontier -- this load must read false. Reading the flag before
  // 'regular_op_id' has no such ordering: with multiple flush threads, an earlier flush's listener
  // could pass the check while a later flush covers the batch, bringing the bug back.
  //
  // Conversely, if the flag is true here, nothing covered by 'regular_op_id' is waiting for an
  // intents db write => advancing the intents flushed op id up to 'regular_op_id' is safe.
  if (!can_advance_intents_flush_op_id_.load(std::memory_order_acquire)) {
    VLOG_WITH_PREFIX(4) << "Skip updating intents DB flushed op id: external intents write seen";
    return Status::OK();
  }

  // Frontiers alone count: advancing the flushed op id past them would lose them on restart.
  auto intents_flush_ability =
      intents_db_->GetFlushAbility(rocksdb::IncludeMemTableWithoutEntries::kTrue);
  VLOG_WITH_PREFIX(4) << "regular_op_id: " << regular_op_id << ", intents_op_id: " << intents_op_id
                      << ", intents_flush_ability: " << intents_flush_ability;

  // We take regular frontier and intents frontier first, and intents_flush_ability last. If
  // intents_flush_ability is kNoNewData, it means intents flushed op id can be at least advanced
  // to match regular db.
  if (intents_flush_ability != rocksdb::FlushAbility::kNoNewData ||
      !FLAGS_advance_intents_flushed_op_id_to_match_regular) {
    return Status::OK();
  }

  // Like IntentsDbFlushFilter, keep the intents DB flushed OpId behind the rows a vector index
  // holds only in memory. Bootstrap gates the replay of an xCluster external WRITE_OP on the
  // intents DB flushed OpId, so advancing past such rows loses them from the vector index on an
  // ungraceful restart, while the regular DB keeps them (GH#34699).
  //
  // Read after 'regular_op_id': rows of an operation covered by it were registered in the index
  // while its regular DB write was applied, so the flush ability and the in-memory frontier report
  // them even while their insert tasks run. Such rows belong to chunks after the flushed one, so
  // the flushed OpId bounds them.
  auto new_intents_op_id = regular_op_id;
  if (auto vector_indexes = vector_indexes_->List()) {
    const storage::FrontierKinds frontier_kinds{
        storage::FrontierKind::kFlushed, storage::FrontierKind::kInMemorySmallest};
    for (const auto& vector_index : *vector_indexes) {
      auto frontiers = vector_index->GetFrontiers(frontier_kinds);
      if (vector_index->GetFlushAbility(storage::IncludeMemTableWithoutEntries::kTrue) ==
              rocksdb::FlushAbility::kNoNewData) {
        continue;
      }
      // A clamped index has no term, so only the flushed OpId itself can bound the advance.
      if (!frontiers.flushed) {
        VLOG_WITH_PREFIX(4) << "Skip updating intents DB flushed op id: "
                            << vector_index->ToString() << " was never flushed";
        return Status::OK();
      }
      auto flushed_op_id = down_cast<const docdb::ConsensusFrontier&>(*frontiers.flushed).op_id();
      if (LargestFlushedOpIndex(frontiers) < flushed_op_id.index) {
        VLOG_WITH_PREFIX(4) << "Skip updating intents DB flushed op id: "
                            << vector_index->ToString() << " flushed " << flushed_op_id
                            << " with rows of that op still in memory";
        return Status::OK();
      }
      new_intents_op_id = std::min(new_intents_op_id, flushed_op_id);
    }
  }

  if (new_intents_op_id > intents_op_id) {
    LOG_WITH_PREFIX(INFO)
          << "Update intents DB flushed op id from " << intents_op_id << " to "
          << new_intents_op_id << " (regular: " << regular_op_id << ")";
    docdb::ConsensusFrontier frontier;
    frontier.set_op_id(new_intents_op_id);
    RETURN_NOT_OK(intents_db_->ModifyFlushedFrontier(
        frontier.Clone(), rocksdb::FrontierModificationMode::kUpdateIgnoreBackwards));
  }

  return Status::OK();
}

bool Tablet::IsTransactionalRequest(bool is_ysql_request) const {
  // We consider all YSQL tables within the sys catalog transactional.
  return txns_enabled_ && (is_transactional_table_ || (is_sys_catalog_ && is_ysql_request));
}

Result<HybridTime> Tablet::MaxPersistentHybridTime() const {
  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  if (!regular_db_) {
    return HybridTime::kMin;
  }

  HybridTime result = HybridTime::kMin;
  auto temp = regular_db_->GetFlushedFrontier();
  if (temp) {
    result.MakeAtLeast(down_cast<docdb::ConsensusFrontier*>(temp.get())->hybrid_time());
  }
  if (intents_db_) {
    temp = intents_db_->GetFlushedFrontier();
    if (temp) {
      result.MakeAtLeast(down_cast<docdb::ConsensusFrontier*>(temp.get())->hybrid_time());
    }
  }
  return result;
}

Result<HybridTime> Tablet::OldestMutableMemtableWriteHybridTime() const {
  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  HybridTime result = HybridTime::kMax;
  for (auto* db : { regular_db_.get(), intents_db_.get() }) {
    if (db) {
      // A memtable without entries holds no memory to free.
      auto mem_frontier = GetMutableMemTableFrontierFromDb(
          db, storage::UpdateUserValueType::kSmallest,
          rocksdb::IncludeMemTableWithoutEntries::kFalse);
      if (mem_frontier) {
        const auto hybrid_time =
            static_cast<const docdb::ConsensusFrontier&>(*mem_frontier).hybrid_time();
        result = std::min(result, hybrid_time);
      }
    }
  }
  return result;
}

const yb::SchemaPtr Tablet::schema() const {
  return metadata_->schema();
}

Status Tablet::DebugDump(vector<string> *lines) {
  switch (table_type_) {
    case TableType::PGSQL_TABLE_TYPE: FALLTHROUGH_INTENDED;
    case TableType::YQL_TABLE_TYPE: FALLTHROUGH_INTENDED;
    case TableType::REDIS_TABLE_TYPE:
      DocDBDebugDump(lines);
      return Status::OK();
    case TableType::TRANSACTION_STATUS_TABLE_TYPE:
      return Status::OK();
  }
  FATAL_INVALID_ENUM_VALUE(TableType, table_type_);
}

void Tablet::DocDBDebugDump(std::vector<string>* lines) {
  LOG_STRING(INFO, lines) << "Dumping tablet:";
  LOG_STRING(INFO, lines) << "---------------------------";
  docdb::DocDBDebugDump(
      regular_db_.get(), LOG_STRING(INFO, lines), &GetSchemaPackingProvider(),
      docdb::StorageDbType::kRegular);
}

Status Tablet::TEST_SwitchMemtable() {
  auto scoped_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_operation);

  if (regular_db_) {
    regular_db_->TEST_SwitchMemtable();
  } else {
    LOG_WITH_PREFIX(INFO) << "Ignoring TEST_SwitchMemtable: no regular RocksDB";
  }
  return Status::OK();
}

Result<HybridTime> Tablet::DoGetSafeTime(
    RequireLease require_lease, HybridTime min_allowed, CoarseTimePoint deadline) const {
  TEST_PAUSE_IF_FLAG(TEST_pause_before_getting_safe_time);
  if (require_lease == RequireLease::kFalse) {
    return mvcc_.SafeTimeForFollower(min_allowed, deadline);
  }
  FixedHybridTimeLease ht_lease;
  if (ht_lease_provider_) {
    // This will block until a leader lease reaches the given value or a timeout occurs.
    auto ht_lease_result = ht_lease_provider_(min_allowed, deadline);
    if (!ht_lease_result.ok()) {
      if (require_lease == RequireLease::kFallbackToFollower &&
          ht_lease_result.status().IsIllegalState()) {
        return mvcc_.SafeTimeForFollower(min_allowed, deadline);
      }
      return ht_lease_result.status();
    }
    ht_lease = *ht_lease_result;
    if (min_allowed > ht_lease.time) {
      return STATUS_FORMAT(
          InternalError, "Read request hybrid time after current time: $0, lease: $1",
          min_allowed, ht_lease);
    }
  } else if (min_allowed) {
    SCOPED_WAIT_STATUS(WaitForReadTime);
    RETURN_NOT_OK(WaitUntil(clock_.get(), min_allowed, deadline));
  }
  if (min_allowed > ht_lease.lease) {
    return STATUS_FORMAT(
        InternalError, "Read request hybrid time after leader lease: $0, lease: $1",
        min_allowed, ht_lease);
  }
  return mvcc_.SafeTime(min_allowed, deadline, ht_lease);
}

ScopedRWOperationPause Tablet::PauseWritePermits(CoarseTimePoint deadline) {
  TRACE("Blocking write permit(s)");
  auto se = ScopeExit([] { TRACE("Blocking write permit(s) done"); });
  // Prevent new write ops from being submitted.
  return ScopedRWOperationPause(&write_ops_being_submitted_counter_, deadline, Stop::kFalse);
}

ScopedRWOperation Tablet::GetPermitToWrite(CoarseTimePoint deadline) {
  TRACE("Acquiring write permit");
  auto se = ScopeExit([] { TRACE("Acquiring write permit done"); });
  return ScopedRWOperation(&write_ops_being_submitted_counter_, deadline);
}

Result<bool> Tablet::StillHasOrphanedPostSplitData() {
  auto scoped_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_operation);
  return StillHasOrphanedPostSplitDataAbortable();
}

bool Tablet::HasUncompactedRocksDbParentData() const {
  return key_bounds().IsInitialized() && !metadata()->rocksdb_parent_data_compacted();
}

bool Tablet::NeedPostSplitCompaction() {
  if (!key_bounds().IsInitialized()) {
    return false;
  }

  return HasUncompactedRocksDbParentData() || vector_indexes().PostSplitCompactionRequired();
}

bool Tablet::StillHasOrphanedPostSplitDataAbortable() {
  if (!NeedPostSplitCompaction()) {
    return false;
  }

  if (FLAGS_vector_index_require_parent_data_compacted_before_split) {
    // There's leftover parent data (RocksDB or vector index), and the flag requires waiting for
    // both, so there's nothing else to check.
    return true;
  }

  VLOG_WITH_PREFIX(1) << "Vector index parent data compaction is not required before split";
  return HasUncompactedRocksDbParentData();
}

bool Tablet::MayHaveOrphanedPostSplitData() {
  auto res = StillHasOrphanedPostSplitData();
  if (!res.ok()) {
    LOG(WARNING) << "Failed to call StillHasOrphanedPostSplitData: " << res.ToString();
    return true;
  }
  return res.get();
}

bool Tablet::ShouldDisableLbMove() {
  // Same policy as StillHasOrphanedPostSplitData: vector-index leftover is ignored when
  // vector_index_require_parent_data_compacted_before_split is false.
  auto still_has_parent_data_result = StillHasOrphanedPostSplitData();
  if (still_has_parent_data_result.ok()) {
    return still_has_parent_data_result.get();
  }
  // If this call failed, one of three things may be true:
  // 1. We are in the middle of a tablet shutdown.
  //
  // In this case, what we report is not of much consequence, as the load balancer shouldn't try to
  // move us anyways. We choose to return false.
  //
  // 2. We are in the middle of a TRUNCATE.
  //
  // In this case, any concurrent attempted LB move should fail before trying to move data,
  // since the RocksDB instances are destroyed. On top of that, we do want to allow the LB to move
  // this tablet after the TRUNCATE completes, so we should return false.
  //
  // 3. We are in the middle of an AlterSchema operation. This is only true for tablets belonging to
  //    colocated tables.
  //
  // In this case, we want to disable tablet moves. We conservatively return true for any failure
  // if the tablet is part of a colocated table.
  return metadata_->schema()->has_colocation_id();
}

void Tablet::SetRocksDbTaskCgroup([[maybe_unused]] Cgroup* cgroup) {
#ifdef __linux__
  if (regular_db_) {
    down_cast<rocksdb::DBImpl*>(regular_db_.get())->SetTaskCgroup(cgroup);
  }
  if (intents_db_) {
    down_cast<rocksdb::DBImpl*>(intents_db_.get())->SetTaskCgroup(cgroup);
  }
#endif
}

Status Tablet::ForceManualRocksDBCompact(docdb::SkipFlush skip_flush) {
  return ForceRocksDBCompact(rocksdb::CompactionReason::kManualCompaction, skip_flush);
}

Status Tablet::ForceRocksDBCompact(
    rocksdb::CompactionReason compaction_reason, docdb::SkipFlush skip_flush,
    rocksdb::SkipCorruptDataBlocksUnsafe skip_corrupt_data_blocks_unsafe) {
  rocksdb::CompactRangeOptions options;
  options.skip_flush = skip_flush;
  options.compaction_reason = compaction_reason;
  options.skip_corrupt_data_blocks_unsafe = skip_corrupt_data_blocks_unsafe;
  if (compaction_reason != rocksdb::CompactionReason::kPostSplitCompaction) {
    options.exclusive_manual_compaction = FLAGS_tablet_exclusive_full_compaction;
    // Ensure the compaction output goes to the correct tier.
    // Only apply to regular DB, as the intents DB has a single db_paths entry.
    auto regular_options = options;
    regular_options.target_path_id = metadata()->target_tier_path_id();
    return ForceRocksDBCompact(regular_options, options);
  }

  // Specific handling for post split compaction.
  options.exclusive_manual_compaction = FLAGS_tablet_exclusive_post_split_compaction;

  // We may want to modify options for regular db compaction, let's do a copy.
  auto regular_options = options;
  if (regular_db_) {
    // Our expectations at this point:
    // 1) If rocksdb_parent_data_compacted then we don't want to compact again.
    // 2) If file_number_upper_bound is not set, then we don't setup limited compaction.
    // 3) If file_number_upper_bound is 0 and !rocksdb_parent_data_compacted then it looks like a
    //    bug, but we still want to compact to have rocksdb_parent_data_compacted.
    // (1) and (3) are possible due to async nature of triggering ForceRocksDBCompact()
    // via TriggerPostSplitCompactionIfNeeded().
    // Read both under one lock: any compaction that removes the last inherited file can call
    // OnPostSplitCompactionDone() concurrently, which sets the flag and resets the bound to 0.
    const auto [rocksdb_parent_data_compacted, file_number_upper_bound] =
        metadata()->post_split_compaction_state();
    if (rocksdb_parent_data_compacted) {
      LOG_WITH_PREFIX(WARNING) << "Ignoring post split compaction as "
                               << "parent data have already been compacted.";
      return Status::OK();
    }

    LOG_IF(DFATAL, file_number_upper_bound == 0) <<
          "It is unexpected to have file_number_upper_bound == 0 when parent data has not been "
          "compacted yet, it is an inconsistent state. Please check the logic. Ignoring "
          "file_number_upper_bound as if it is not specified.";

    const auto input_size_threshold = FLAGS_post_split_compaction_input_size_threshold_bytes;
    if (file_number_upper_bound > 0 && input_size_threshold > 0) {
      regular_options.file_number_upper_bound = *file_number_upper_bound;
      regular_options.input_size_limit_per_job = input_size_threshold;
    }
    regular_options.target_path_id = metadata()->target_tier_path_id();
  }

  return ForceRocksDBCompact(regular_options, options);
}

Status Tablet::ForceRocksDBCompact(
    const rocksdb::CompactRangeOptions& regular_options,
    const rocksdb::CompactRangeOptions& intents_options) {
  auto scoped_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_operation);
  RETURN_NOT_OK(CheckCompactionsEnabled());
  if (regular_db_) {
    RETURN_NOT_OK(docdb::ForceRocksDBCompact(regular_db_.get(), regular_options));
  }
  if (intents_db_) {
    if (!intents_options.skip_flush) {
      RETURN_NOT_OK_PREPEND(
          intents_db_->Flush(rocksdb::FlushOptions(rocksdb::FlushReason::kCompactionDependency)),
          "Pre-compaction flush of intents db failed");
    }
    RETURN_NOT_OK(docdb::ForceRocksDBCompact(intents_db_.get(), intents_options));
  }
  return Status::OK();
}

// Tiered storage: bookkeeping for one migration pass, from StartTierMigrationPass to
// FinishTierMigrationPass. Refcounted via shared_ptr, each scheduled file's callback holds a ref,
// so `op` (which keeps regular_db_ alive) outlives every callback that might still fire,
// including the ones RocksDB's own shutdown aborts.
struct TierMigrationPass {
  ScopedRWOperation op;
  std::string target_dir;
  uint32_t target_path_id = 0;
  ReconcilerPass reconciler_pass = ReconcilerPass::kFalse;

  std::atomic<size_t> pending{0};
  std::atomic<uint32_t> moved{0};
  std::atomic<uint32_t> deferred{0};
  std::atomic<uint32_t> obsoleted{0};
  std::atomic<uint32_t> hard_failed{0};

  std::mutex error_mutex;
  Status first_hard_error;
};

Result<TierPathInfo> Tablet::LookupTierPath(uint32_t path_id) const {
  for (const auto& tier_path : metadata()->tier_paths()) {
    if (tier_path.path_id == path_id) {
      return tier_path;
    }
  }
  return STATUS_FORMAT(
      InvalidArgument, "Tablet $0 has no directory pinned for path_id $1", tablet_id(), path_id);
}

Result<std::string> Tablet::LookupTierDir(uint32_t path_id) const {
  return VERIFY_RESULT(LookupTierPath(path_id)).path;
}

std::vector<uint64_t> Tablet::CollectTierMigrationCandidates(uint32_t target_path_id) const {
  std::vector<uint64_t> candidates;
  if (regular_db_) {
    // Not GetLiveFilesMetaData: the reconciler scans every targeted tablet each pass, converged
    // ones included, and that builds a LiveFileMetaData per live SST under the DB mutex when only
    // the file numbers are wanted.
    regular_db_->GetLiveFileNumbersNotOnPath(target_path_id, &candidates);
  }
  return candidates;
}

Result<ScopedRWOperation> Tablet::CheckTierTargetUsable(
    const std::string& target_tier, uint32_t target_path_id) {
  auto scoped_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_operation);
  if (!regular_db_) {
    return STATUS(IllegalState, "Tablet has no regular RocksDB open");
  }
  const auto tier_path = VERIFY_RESULT(LookupTierPath(target_path_id));
  if (tier_path.tier != target_tier) {
    // A caller that read the tier and the path_id separately pairs a tier with another tier's
    // disk when a concurrent AlterTabletTier switches the tablet in between. Persisting that
    // pair would move every SST to the wrong tier and let a scan declare kDone for the tier the
    // operator asked for.
    return STATUS_FORMAT(
        InvalidArgument, "Tablet $0: path_id $1 is a '$2' disk, not '$3'",
        tablet_id(), target_path_id, tier_path.tier, target_tier);
  }
  return scoped_operation;
}

Status Tablet::SetTierMigrationTarget(const std::string& target_tier, uint32_t target_path_id) {
  auto scoped_operation = VERIFY_RESULT(CheckTierTargetUsable(target_tier, target_path_id));
  bool changed = false;
  Status write_status;
  {
    std::lock_guard lock(tier_target_mutex_);
    write_status = SetTierMigrationTargetUnlocked(target_tier, target_path_id, &changed);
  }
  if (changed) {
    NotifyTierStateChanged();
  }
  return write_status;
}

Status Tablet::SetTierMigrationTargetUnlocked(
    const std::string& target_tier, uint32_t target_path_id, bool* changed) {
  *changed = false;
  const bool same_target = IsPersistedTierTarget(target_tier, target_path_id);
  {
    std::lock_guard lock(tier_migration_mutex_);
    if (tier_migration_status_.migration_pass_in_flight && !same_target) {
      // ScheduleDBPathMove has no cancel: the pass would keep copying to the old disk, and
      // FinishTierMigrationPass would book its outcome against the new target. The same target
      // re-asserts what the pass is already doing, so it goes through as usual.
      return STATUS_FORMAT(
          ServiceUnavailable,
          "Tier migration pass toward tier '$0' (path_id $1) is in flight; retry when it ends",
          metadata()->target_storage_tier(), metadata()->target_tier_path_id());
    }
  }
  if (!same_target) {
    RETURN_NOT_OK(metadata()->SetTargetTier(target_tier, target_path_id));
  }
  const auto db_status = FLAGS_TEST_fail_tier_target_db_update
      ? STATUS(IOError, "Injected target_path_id update failure")
      : regular_db_->SetOptions({{"target_path_id", std::to_string(target_path_id)}});
  {
    std::lock_guard lock(tier_migration_mutex_);
    const bool state_changed = ReassertTierIntentUnlocked();
    *changed = state_changed || !same_target;
  }
  RETURN_NOT_OK_PREPEND(db_status, "Failed to set target_path_id on regular DB");
  return Status::OK();
}

bool Tablet::ReassertTierIntentUnlocked() {
  const bool changed = tier_migration_status_.state != TierMigrationStatus::State::kInProgress;
  tier_migration_status_.state = TierMigrationStatus::State::kInProgress;
  tier_migration_status_.consecutive_failed_passes = 0;
  tier_migration_status_.last_error = Status::OK();
  return changed;
}

bool Tablet::IsPersistedTierTarget(
    const std::string& target_tier, uint32_t target_path_id) const {
  return metadata()->target_storage_tier() == target_tier &&
         metadata()->target_tier_path_id() == target_path_id;
}

Status Tablet::CheckTierTargetStillPersisted(
    const std::string& target_tier, uint32_t target_path_id) const {
  if (IsPersistedTierTarget(target_tier, target_path_id)) {
    return Status::OK();
  }
  return STATUS_FORMAT(
      ServiceUnavailable,
      "Target replaced by a concurrent request with tier '$0' (path_id $1) before this one's "
      "pass could start",
      metadata()->target_storage_tier(), metadata()->target_tier_path_id());
}

Result<TierReconcileResult> Tablet::RunTierMigrationPass(
    const TierReconcileOptions& options, ReconcilerPass reconciler_pass,
    const std::optional<TierTarget>& expected_target) {
  auto result = DoRunTierMigrationPass(options, reconciler_pass, expected_target);
  if (result.ok() && result->state_changed) {
    NotifyTierStateChanged();
  }
  return result;
}

Result<TierReconcileResult> Tablet::DoRunTierMigrationPass(
    const TierReconcileOptions& options, ReconcilerPass reconciler_pass,
    const std::optional<TierTarget>& expected_target) {
  using State = TierMigrationStatus::State;

  auto scoped_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_operation);
  if (!regular_db_) {
    return STATUS(IllegalState, "Tablet has no regular RocksDB open");
  }

  TierReconcileResult result;
  uint32_t target_path_id = 0;
  std::string target_dir;
  {
    // Held from reading the target to claiming the pass, so the pass is toward the persisted
    // target and AlterTabletTier cannot swap it for another until the pass ends. Not held across
    // the scan or the scheduling below.
    std::lock_guard target_lock(tier_target_mutex_);
    if (metadata()->target_storage_tier().empty()) {
      return STATUS(IllegalState, "Tablet has no target storage tier");
    }
    if (expected_target) {
      // A concurrent AlterTabletTier may have replaced the target the caller wrote; a pass toward
      // the replacement would be reported to the caller as its own.
      RETURN_NOT_OK(
          CheckTierTargetStillPersisted(expected_target->tier, expected_target->path_id));
    }
    target_path_id = metadata()->target_tier_path_id();
    target_dir = VERIFY_RESULT(LookupTierDir(target_path_id));

    // A move writes the copy under a new file number, above
    // post_split_compaction_file_number_upper_bound, so the post-split compaction, which only
    // takes files below that bound, would skip it and its parent data would never be compacted
    // away. Only RocksDB parent data holds the pass: a pending vector-index post-split compaction
    // does not touch RocksDB file numbers, which is why this is narrower than
    // NeedPostSplitCompaction().
    if (HasUncompactedRocksDbParentData()) {
      result.awaiting_post_split_compaction = true;
      result.status = tier_migration_status();
      VLOG_WITH_PREFIX(1) << "Tier migration pass deferred until the post-split compaction has run";
      return result;
    }

    std::lock_guard lock(tier_migration_mutex_);
    auto& status = tier_migration_status_;
    if (status.migration_pass_in_flight) {
      return STATUS(
          ServiceUnavailable, "A tier migration pass is already in flight for this tablet");
    }
    if (reconciler_pass && status.state == State::kFailed) {
      // Retries stopped; only a new AlterTabletTier restarts them.
      result.status = status;
      return result;
    }
    status.migration_pass_in_flight = true;
  }

  auto candidates = CollectTierMigrationCandidates(target_path_id);
  result.candidates = candidates.size();
  // Lets a test send a target change between the scan and the verdict on it.
  DEBUG_ONLY_TEST_SYNC_POINT("Tablet::RunTierMigrationPass:AfterScan");

  {
    std::lock_guard lock(tier_migration_mutex_);
    auto& status = tier_migration_status_;
    // state_changed is measured against the state the verdict replaces, not the one the pass
    // started from: a same-target AlterTabletTier during the scan sets kInProgress and reports
    // it, and the verdict that restores kDone has to be reported too.
    const auto state_before = status.state;
    if (candidates.empty()) {
      status.migration_pass_in_flight = false;
      status.files_total = 0;
      status.files_moved = 0;
      status.files_deferred = 0;
      status.files_failed = 0;
      status.obsoleted = 0;
      status.consecutive_failed_passes = 0;
      status.last_error = Status::OK();
      // Every live SST is under the target directory, which is the definition of converged. Only
      // the reconciler declares it: its scans keep running, so a file that a flush or compaction
      // already in flight lands on the old disk after this scan is caught by a later one.
      status.state = reconciler_pass ? State::kDone : State::kInProgress;
      result.state_changed = status.state != state_before;
      result.status = status;
      if (result.state_changed && status.state == State::kDone) {
        LOG_WITH_PREFIX(INFO) << "Tier migration converged: every live SST is under " << target_dir
                              << " (path_id=" << target_path_id << ")";
      }
      return result;
    }
    if (reconciler_pass && options.failed_pass_threshold > 0 &&
        status.consecutive_failed_passes >= options.failed_pass_threshold) {
      // The counters of the last failed pass stay as they were, for GetTierInfo.
      status.migration_pass_in_flight = false;
      status.state = State::kFailed;
      result.state_changed = status.state != state_before;
      result.status = status;
      LOG_WITH_PREFIX(WARNING) << "Tier migration to path_id=" << target_path_id
                               << " stopped after " << status.consecutive_failed_passes
                               << " consecutive failed passes, " << candidates.size()
                               << " SST(s) still outside " << target_dir
                               << "; last error: " << status.last_error
                               << ". A new AlterTabletTier restarts it.";
      return result;
    }
    status.state = State::kInProgress;
    status.files_total = narrow_cast<uint32_t>(candidates.size());
    status.files_moved = 0;
    status.files_deferred = 0;
    status.files_failed = 0;
    status.obsoleted = 0;
    result.state_changed = status.state != state_before;
  }

  LOG_WITH_PREFIX(INFO) << "Tier migration pass (path_id=" << target_path_id << "): scheduling "
                        << candidates.size() << " SST move(s) to " << target_dir;

  result.scheduled = candidates.size();
  auto pass = std::make_shared<TierMigrationPass>();
  pass->op = std::move(scoped_operation);
  pass->target_dir = target_dir;
  pass->target_path_id = target_path_id;
  pass->reconciler_pass = reconciler_pass;
  ScheduleTierMigrationFiles(std::move(pass), std::move(candidates));

  std::lock_guard lock(tier_migration_mutex_);
  result.status = tier_migration_status_;
  return result;
}

Result<TierMigrationStatus> Tablet::StartTierMigrationPass(
    const std::optional<TierTarget>& expected_target) {
  auto result = VERIFY_RESULT(
      RunTierMigrationPass(TierReconcileOptions{}, ReconcilerPass::kFalse, expected_target));
  // Nothing to move: the verdict is the reconciler's to act on now. A pass that scheduled moves
  // wakes it from FinishTierMigrationPass instead, and one waiting on the post-split compaction
  // has nothing for it yet.
  if (result.scheduled == 0 && !result.awaiting_post_split_compaction) {
    WakeTierMigrationReconciler();
  }
  return result.status;
}

Result<TierReconcileResult> Tablet::RunTierReconcilePass(const TierReconcileOptions& options) {
  return RunTierMigrationPass(options, ReconcilerPass::kTrue, /* expected_target = */ std::nullopt);
}

TierMigrationStatus Tablet::tier_migration_status() const {
  std::lock_guard lock(tier_migration_mutex_);
  return tier_migration_status_;
}

Result<TierMigrationStatus> Tablet::AlterTabletTier(
    const std::string& target_tier, uint32_t target_path_id) {
  auto scoped_operation = VERIFY_RESULT(CheckTierTargetUsable(target_tier, target_path_id));

  bool changed = false;
  std::optional<TierMigrationStatus> in_flight;
  Status write_status;
  {
    std::lock_guard target_lock(tier_target_mutex_);
    write_status = SetTierMigrationTargetUnlocked(target_tier, target_path_id, &changed);
    if (write_status.ok()) {
      std::lock_guard lock(tier_migration_mutex_);
      if (tier_migration_status_.migration_pass_in_flight) {
        in_flight = tier_migration_status_;
      }
    }
  }
  if (changed) {
    NotifyTierStateChanged();
  }
  RETURN_NOT_OK(write_status);
  if (in_flight) {
    // Only the same target gets past the write with a pass in flight: that pass already serves
    // this request, re-asserted just now like any accepted one, so report it.
    return *in_flight;
  }

  // Lets a test slip another target in after the write, before the pass starts.
  DEBUG_ONLY_TEST_SYNC_POINT("Tablet::AlterTabletTier:BeforeStartPass");

  auto status = StartTierMigrationPass(TierTarget{.tier = target_tier, .path_id = target_path_id});
  if (status.ok() || !status.status().IsServiceUnavailable()) {
    return status;
  }
  // A pass is in flight, or the target was replaced. While the target is still this one, the pass
  // read it after the write above and serves this request, so report its progress. Checked again
  // here rather than inferred from the status: the pass that refused the start may have ended and
  // the target been replaced since.
  std::lock_guard target_lock(tier_target_mutex_);
  RETURN_NOT_OK(CheckTierTargetStillPersisted(target_tier, target_path_id));
  std::lock_guard lock(tier_migration_mutex_);
  return tier_migration_status_;
}

void Tablet::ScheduleTierMigrationFiles(
    std::shared_ptr<TierMigrationPass> pass, std::vector<uint64_t> candidates) {
  // Lets a test race a candidate away after it was collected but before it is scheduled, to
  // exercise the NotFound path in OnTierMigrationFileDone.
  DEBUG_ONLY_TEST_SYNC_POINT("Tablet::ScheduleTierMigrationFiles");

  pass->pending.store(candidates.size(), std::memory_order_relaxed);

  for (const auto file_number : candidates) {
    VLOG_WITH_PREFIX(2) << "TieredStorage Tablet::StartTierMigrationPass: scheduling move file="
                        << file_number << " to='" << pass->target_dir << "' (target_path_id="
                        << pass->target_path_id << ")";

    // The callback can fire inline, on this thread, if the pool rejects the task, so `pass` must
    // already carry everything it needs, and this thread must hold no lock the callback takes.
    auto callback = [this, pass](const Status& status) {
      OnTierMigrationFileDone(pass, status);
    };
    auto status = regular_db_->ScheduleDBPathMove(
        file_number, pass->target_path_id, callback);
    if (!status.ok()) {
      // ScheduleDBPathMove never invoked the callback in this case, so report the outcome here.
      OnTierMigrationFileDone(pass, status);
    }
  }
}

void Tablet::OnTierMigrationFileDone(
    const std::shared_ptr<TierMigrationPass>& pass, const Status& status) {
  if (status.ok() || status.IsAlreadyPresent()) {
    // AlreadyPresent: the file reached the target by another route before the move ran, e.g. a
    // compaction whose output already targeted target_path_id replaced it.
    pass->moved.fetch_add(1, std::memory_order_relaxed);
  } else if (status.IsAborted()) {
    // Busy with a compaction. Not a failure: the next pass retries it, unless that compaction's
    // own output has landed it on the target by then.
    pass->deferred.fetch_add(1, std::memory_order_relaxed);
  } else if (status.IsNotFound()) {
    // Gone between the scan and the move, e.g. a compaction rewrote it away. It no longer
    // needs moving either way.
    pass->obsoleted.fetch_add(1, std::memory_order_relaxed);
  } else {
    pass->hard_failed.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard lock(pass->error_mutex);
    if (pass->first_hard_error.ok()) {
      pass->first_hard_error = status;
    }
  }

  if (pass->pending.fetch_sub(1, std::memory_order_acq_rel) != 1) {
    return;  // Not the last callback.
  }

  FinishTierMigrationPass(pass);
}

void Tablet::FinishTierMigrationPass(const std::shared_ptr<TierMigrationPass>& pass) {
  const uint32_t moved = pass->moved.load(std::memory_order_relaxed);
  const uint32_t deferred = pass->deferred.load(std::memory_order_relaxed);
  const uint32_t obsoleted = pass->obsoleted.load(std::memory_order_relaxed);
  const uint32_t hard_failed = pass->hard_failed.load(std::memory_order_relaxed);
  Status hard_error;
  {
    std::lock_guard lock(pass->error_mutex);
    hard_error = pass->first_hard_error;
  }

  // Even a pass with nothing left behind proves nothing by itself: a flush or compaction that was
  // already running when the target switched can have landed a file on the old disk since the
  // scan. Deciding that the tablet has converged (kDone) is the background reconciler's job, from
  // a fresh scan of its own.
  {
    std::lock_guard lock(tier_migration_mutex_);
    auto& status = tier_migration_status_;
    status.migration_pass_in_flight = false;
    status.files_moved = moved;
    status.files_deferred = deferred;
    status.files_failed = hard_failed;
    status.obsoleted = obsoleted;
    if (hard_failed == 0) {
      status.consecutive_failed_passes = 0;
      status.last_error = Status::OK();
    } else {
      status.last_error = hard_error;
      status.consecutive_failed_passes = moved > 0 ? 0 : status.consecutive_failed_passes + 1;
    }
  }

  if (tier_migration_hooks_) {
    if (tier_migration_hooks_->files_moved) {
      tier_migration_hooks_->files_moved->IncrementBy(moved);
    }
    if (tier_migration_hooks_->files_failed) {
      tier_migration_hooks_->files_failed->IncrementBy(hard_failed);
    }
  }

  // Wake reconciler if this was a normal pass that didn't defer any files and didn't hard-fail any.
  if (!pass->reconciler_pass && deferred == 0 && hard_failed == 0) {
    WakeTierMigrationReconciler();
  }

  LOG_WITH_PREFIX(INFO) << "Tier migration pass (path_id=" << pass->target_path_id
                        << ") done: moved=" << moved << " deferred=" << deferred
                        << " obsoleted=" << obsoleted << " hard_failed=" << hard_failed
                        << (hard_error.ok() ? "" : Format(", first error: $0", hard_error));
}

void Tablet::WakeTierMigrationReconciler() {
  if (tier_migration_hooks_ && tier_migration_hooks_->wake_reconciler) {
    tier_migration_hooks_->wake_reconciler();
  }
}

void Tablet::NotifyTierStateChanged() {
  if (tier_migration_hooks_ && tier_migration_hooks_->tier_state_changed) {
    tier_migration_hooks_->tier_state_changed(tablet_id());
  }
}

Result<TabletTierInfo> Tablet::GetTierInfo() const {
  // Keeps regular_db_ alive for the GetLiveFilesMetaData scan below: a concurrent tablet
  // shutdown/delete waits for this to be released before destroying the DB.
  auto scoped_read_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  TabletTierInfo info;
  {
    std::lock_guard lock(tier_migration_mutex_);
    info.migration = tier_migration_status_;
  }
  info.wal_dir = metadata()->wal_dir();
  info.target_tier = metadata()->target_storage_tier();
  info.target_tier_path_id = metadata()->target_tier_path_id();

  info.tier_paths.reserve(metadata()->tier_paths().size());
  for (const auto& tp : metadata()->tier_paths()) {
    TierPathStats stats;
    stats.path_id = tp.path_id;
    stats.tier = tp.tier;
    stats.path = tp.path;
    stats.is_home = (tp.path_id == 0);
    info.tier_paths.push_back(stats);
  }

  // An empty tablet (no live SSTs yet: still bootstrapping, or never flushed) is trivially "on"
  // the tier its next flush lands on rather than "none": the target's disk when a target is set,
  // the home disk (path_id 0) otherwise. This agrees with the reconciler, which declares such a
  // tablet converged. Overwritten below once there is at least one live SST to derive
  // current_tier from directly.
  const uint32_t next_flush_path_id = info.target_tier.empty() ? 0 : info.target_tier_path_id;
  for (const auto& stats : info.tier_paths) {
    if (stats.path_id == next_flush_path_id) {
      info.current_tier = stats.tier;
      break;
    }
  }

  if (!regular_db_) {
    return info;
  }

  std::unordered_set<std::string> tiers_seen;
  for (const auto& file : regular_db_->GetLiveFilesMetaData()) {
    TierPathStats* matched_stats = nullptr;
    for (auto& stats : info.tier_paths) {
      if (stats.path == file.db_path) {
        matched_stats = &stats;
        break;
      }
    }

    if (matched_stats) {
      ++matched_stats->sst_count;
      matched_stats->total_bytes += file.total_size;
      tiers_seen.insert(matched_stats->tier);
    } else {
      ++info.unmatched_sst_count;
      // Should never happen: every live SST's db_path is one of db_paths, which OpenRocksDB
      // populated directly from tier_paths. A mismatch here means tier_paths on this replica no
      // longer matches what RocksDB was actually opened with.
      LOG_WITH_PREFIX(DFATAL) << "Live SST file=" << file.name_id << " db_path='" << file.db_path
                              << "' matches no tier_paths entry";
    }
  }

  if (tiers_seen.size() == 1) {
    info.current_tier = *tiers_seen.begin();
  } else if (tiers_seen.size() > 1) {
    // Straddling more than one tier (e.g. mid-migration): neither the next-flush default set
    // above nor a single derived tier is accurate, so leave it unset rather than pick one.
    info.current_tier.clear();
  }
  return info;
}

Result<std::string> Tablet::CurrentStorageTier() const {
  auto scoped_read_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);
  const auto target_path_id = metadata()->target_tier_path_id();
  if (!metadata()->target_storage_tier().empty() && regular_db_ &&
      CollectTierMigrationCandidates(target_path_id).empty()) {
    // Every live SST is under the target's disk, or there is none yet: GetTierInfo would derive
    // that disk's tier, after building a LiveFileMetaData per SST under the DB mutex.
    for (const auto& tier_path : metadata()->tier_paths()) {
      if (tier_path.path_id == target_path_id) {
        return tier_path.tier;
      }
    }
  }
  return VERIFY_RESULT(GetTierInfo()).current_tier;
}

std::string Tablet::TEST_DocDBDumpStr(
    docdb::IncludeIntents include_intents, docdb::IncludeWriteTime include_write_time) {
  if (!regular_db_) return "";

  if (!include_intents) {
    return docdb::DocDBDebugDumpToStr(
        doc_db().WithoutIntents(), &GetSchemaPackingProvider(), docdb::IncludeBinary::kFalse,
        include_write_time);
  }

  return docdb::DocDBDebugDumpToStr(
      doc_db(), &GetSchemaPackingProvider(), docdb::IncludeBinary::kFalse, include_write_time);
}

template <class Out>
void Tablet::TEST_DocDBDumpToContainerImpl(
    Out& out, docdb::IncludeIntents include_intents, docdb::IncludeWriteTime include_write_time) {
  if (!regular_db_) {
    return;
  }

  if (!include_intents) {
    return docdb::DocDBDebugDumpToContainer(
        out, doc_db().WithoutIntents(), &GetSchemaPackingProvider(), include_write_time);
  }

  return docdb::DocDBDebugDumpToContainer(out, doc_db(), &GetSchemaPackingProvider());
}

void Tablet::TEST_DocDBDumpToContainer(
    std::unordered_set<std::string>& out, docdb::IncludeIntents include_intents,
    docdb::IncludeWriteTime include_write_time) {
  TEST_DocDBDumpToContainerImpl(out, include_intents, include_write_time);
}

void Tablet::TEST_DocDBDumpToContainer(
    std::vector<std::string>& out, docdb::IncludeIntents include_intents,
    docdb::IncludeWriteTime include_write_time) {
  TEST_DocDBDumpToContainerImpl(out, include_intents, include_write_time);
}

void Tablet::TEST_DocDBDumpToLog(docdb::IncludeIntents include_intents) {
  if (!regular_db_) {
    LOG_WITH_PREFIX(INFO) << "No RocksDB to dump";
    return;
  }

  docdb::DumpRocksDBToLog(
      regular_db_.get(), &GetSchemaPackingProvider(), StorageDbType::kRegular, LogPrefix());

  if (include_intents && intents_db_) {
    docdb::DumpRocksDBToLog(
        intents_db_.get(), &GetSchemaPackingProvider(), StorageDbType::kIntents, LogPrefix());
  }
}

Result<size_t> Tablet::TEST_CountDBRecords(docdb::StorageDbType db_type) {
  auto* db = db_type == docdb::StorageDbType::kRegular ? regular_db_.get() : intents_db_.get();
  if (!db) return 0;
  rocksdb::ReadOptions read_opts;
  read_opts.query_id = rocksdb::kDefaultQueryId;
  docdb::BoundedRocksDbIterator iter(db, read_opts, &key_bounds_);

  size_t result = 0;
  for (iter.SeekToFirst(); iter.Valid(); iter.Next()) {
    ++result;
  }
  RETURN_NOT_OK(iter.status());
  return result;
}

template <class F>
auto Tablet::GetRegularDbStat(const F& func, const decltype(func())& default_value) const {
  auto scoped_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  std::lock_guard lock(component_lock_);

  // In order to get actual stats we would have to wait.
  // This would give us correct stats but would make this request slower.
  if (!scoped_operation.ok() || !regular_db_) {
    return default_value;
  }
  return func();
}

uint64_t Tablet::GetCurrentVersionSstFilesSize() const {
  return GetRegularDbStat([this] {
    return regular_db_->GetCurrentVersionSstFilesSize();
  }, 0);
}

uint64_t Tablet::GetCurrentVersionSstFilesUncompressedSize() const {
  return GetRegularDbStat([this] {
    return regular_db_->GetCurrentVersionSstFilesUncompressedSize();
  }, 0);
}

std::pair<uint64_t, uint64_t> Tablet::GetCurrentVersionSstFilesAllSizes() const {
  return GetRegularDbStat([this] {
    return regular_db_->GetCurrentVersionSstFilesAllSizes();
  }, std::pair<uint64_t, uint64_t>(0, 0));
}

uint64_t Tablet::GetCurrentVersionNumSSTFiles() const {
  return GetRegularDbStat([this] {
    return regular_db_->GetCurrentVersionNumSSTFiles();
  }, 0);
}

std::shared_ptr<docdb::SstStatsAggregator> Tablet::sst_stats() const {
  std::lock_guard lock(sst_stats_mutex_);
  return sst_stats_;
}

Status Tablet::ResyncSstStats() {
  // Held for the whole resync: a truncate or a snapshot restore may install a new aggregator while
  // this one is still installing its result.
  const auto sst_stats = this->sst_stats();
  if (!sst_stats) {
    return Status::OK();
  }

  // Held across both snapshot phases and an optional retry so a truncate or snapshot restore
  // cannot replace regular_db_ between the live-file and properties reads. This flavor does not
  // prevent RocksDB shutdown from starting; that shutdown can make either callback fail.
  auto scoped_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_operation);
  SCHECK(regular_db_, IllegalState, "No regular DB to read SST statistics from");
  return sst_stats->Resync({
      .live_files = [this](std::vector<rocksdb::LiveFileMetaData>* live_files) {
        regular_db_->GetLiveFilesMetaData(live_files);
        return Status::OK();
      },
      .properties = [this](rocksdb::TablePropertiesCollection* properties) {
        // Keep files whose properties cannot be read absent from the map. Resync compares this
        // with the live-file list and counts each absence as uncovered instead of letting one bad
        // properties block prevent this tablet from ever completing its first resync.
        return regular_db_->GetPropertiesOfAllTables(
            properties, rocksdb::TablePropertiesErrorHandling::kSkip);
      },
  });
}

std::pair<int, int> Tablet::GetNumMemtables() const {
  int intents_num_memtables = 0;
  int regular_num_memtables = 0;

  {
    auto scoped_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
    if (!scoped_operation.ok()) {
      return std::make_pair(0, 0);
    }
    std::lock_guard lock(component_lock_);
    if (intents_db_) {
      // NOTE: 1 is added on behalf of cfd->mem().
      intents_num_memtables = 1 + intents_db_->GetCfdImmNumNotFlushed();
    }
    if (regular_db_) {
      // NOTE: 1 is added on behalf of cfd->mem().
      regular_num_memtables = 1 + regular_db_->GetCfdImmNumNotFlushed();
    }
  }

  return std::make_pair(intents_num_memtables, regular_num_memtables);
}

// ------------------------------------------------------------------------------------------------

template <class TransactionMetadata, class SubTransactionMetadata>
Result<TransactionOperationContext> Tablet::DoCreateTransactionOperationContext(
    const TransactionMetadata& transaction_metadata,
    bool is_ysql_catalog_table,
    const SubTransactionMetadata* subtransaction_metadata) const {
  if (!txns_enabled_) {
    return TransactionOperationContext();
  }

  if (transaction_metadata.has_transaction_id()) {
    auto txn_id = VERIFY_RESULT(FullyDecodeTransactionId(
        transaction_metadata.transaction_id()));
    return CreateTransactionOperationContext(
        std::make_optional(txn_id), is_ysql_catalog_table, subtransaction_metadata);
  } else {
    return CreateTransactionOperationContext(
        /* transaction_id */ std::nullopt, is_ysql_catalog_table, subtransaction_metadata);
  }
}

Result<TransactionOperationContext> Tablet::CreateTransactionOperationContext(
    const TransactionMetadataPB& transaction_metadata,
    bool is_ysql_catalog_table,
    const SubTransactionMetadataPB* subtransaction_metadata) const {
  return DoCreateTransactionOperationContext(
      transaction_metadata, is_ysql_catalog_table, subtransaction_metadata);
}

Result<TransactionOperationContext> Tablet::CreateTransactionOperationContext(
    const LWTransactionMetadataPB& transaction_metadata,
    bool is_ysql_catalog_table,
    const LWSubTransactionMetadataPB* subtransaction_metadata) const {
  return DoCreateTransactionOperationContext(
      transaction_metadata, is_ysql_catalog_table, subtransaction_metadata);
}

Result<TransactionOperationContext> Tablet::CreateTransactionOperationContext(
    const std::optional<TransactionId>& transaction_id, bool is_ysql_catalog_table,
    const SubTransactionMetadataPB* subtransaction_metadata) const {
  return DoCreateTransactionOperationContext(
      transaction_id, is_ysql_catalog_table, subtransaction_metadata);
}

Result<TransactionOperationContext> Tablet::CreateTransactionOperationContext(
    const std::optional<TransactionId>& transaction_id, bool is_ysql_catalog_table,
    const LWSubTransactionMetadataPB* subtransaction_metadata) const {
  return DoCreateTransactionOperationContext(
      transaction_id, is_ysql_catalog_table, subtransaction_metadata);
}

template <class SubTransactionPB>
Result<TransactionOperationContext> Tablet::DoCreateTransactionOperationContext(
    const std::optional<TransactionId>& transaction_id, bool is_ysql_catalog_table,
    const SubTransactionPB* subtransaction_metadata) const {
  if (!txns_enabled_) {
    return TransactionOperationContext();
  }

  const TransactionId* txn_id = nullptr;

  if (transaction_id.has_value()) {
    txn_id = &transaction_id.value();
  } else if (is_transactional_table_ || is_ysql_catalog_table) {
    // deadbeef-dead-beef-dead-beef00000075
    static const TransactionId kArbitraryTxnIdForNonTxnReads(
        17275436393656397278ULL, 8430738506459819486ULL);
    // We still need context with transaction participant in order to resolve intents during
    // possible reads.
    txn_id = &kArbitraryTxnIdForNonTxnReads;
  } else {
    return TransactionOperationContext();
  }

  if (!transaction_participant_) {
    return STATUS(IllegalState, "Transactional operation for non transactional tablet");
  }

  if (!subtransaction_metadata) {
    return TransactionOperationContext(*txn_id, transaction_participant());
  }

  auto subtxn = VERIFY_RESULT(SubTransactionMetadata::FromPB(*subtransaction_metadata));
  return TransactionOperationContext(*txn_id, std::move(subtxn), transaction_participant());
}

Status Tablet::CreateReadIntents(
    IsolationLevel level,
    const TransactionMetadataMsg& transaction_metadata,
    const SubTransactionMetadataMsg& subtransaction_metadata,
    const QLReadRequestMsgs& ql_batch,
    const PgsqlReadRequestMsgs& pgsql_batch,
    docdb::LWKeyValueWriteBatchPB* write_batch) {
  auto txn_op_ctx = VERIFY_RESULT(CreateTransactionOperationContext(
      transaction_metadata,
      /* is_ysql_catalog_table */ pgsql_batch.size() > 0 && is_sys_catalog_,
      &subtransaction_metadata));

  auto table_info = metadata_->primary_table_info();
  for (const auto& ql_read : ql_batch) {
    docdb::QLReadOperation doc_op(ql_read, txn_op_ctx);
    RETURN_NOT_OK(doc_op.GetIntents(table_info->schema(), write_batch));
  }

  for (const auto& pgsql_read : pgsql_batch) {
    if (table_info == nullptr || table_info->table_id != pgsql_read.table_id()) {
      table_info = VERIFY_RESULT(metadata_->GetTableInfo(pgsql_read.table_id()));
    }
    RETURN_NOT_OK(docdb::GetIntents(pgsql_read, table_info->schema(), level, write_batch));
  }

  return Status::OK();
}

bool Tablet::ShouldApplyWrite() {
  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  if (!scoped_read_operation.ok()) {
    return false;
  }

  if (PREDICT_FALSE(FLAGS_TEST_skip_write_stop_check_in_should_apply_write)) {
    return !regular_db_->NeedsDelay();
  }

  if (regular_db_->NeedsDelay() || regular_db_->AreWritesStopped()) {
    return false;
  }
  if (intents_db_ && (intents_db_->NeedsDelay() || intents_db_->AreWritesStopped())) {
    return false;
  }
  return true;
}

bool Tablet::AreWritesStopped() {
  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  if (!scoped_read_operation.ok()) {
    return true;
  }
  return (regular_db_ && regular_db_->AreWritesStopped()) ||
         (intents_db_ && intents_db_->AreWritesStopped());
}

Result<IsolationLevel> Tablet::GetIsolationLevel(const TransactionMetadataPB& transaction) {
  return DoGetIsolationLevel(transaction);
}

Result<IsolationLevel> Tablet::GetIsolationLevel(const LWTransactionMetadataPB& transaction) {
  return DoGetIsolationLevel(transaction);
}

template <class PB>
Result<IsolationLevel> Tablet::DoGetIsolationLevel(const PB& transaction) {
  if (transaction.has_isolation()) {
    return transaction.isolation();
  }
  return VERIFY_RESULT(transaction_participant_->PrepareMetadata(transaction)).isolation;
}

Result<RaftGroupMetadataPtr> Tablet::CreateSplitChildTablet(
    const TabletId& tablet_id, const dockv::Partition& partition,
    const docdb::KeyBounds& key_bounds, const OpId& split_op_id,
    const HybridTime& split_op_hybrid_time) {
  SCHECK(key_bounds.IsInitialized(), IllegalState, "Key bounds must be set");

  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_read_operation);

  // SplitOperation rejects new WRITE_OPs once the split is pending, but ApplyIntents of
  // already-replicated commits is not fenced and can still vector-Insert on this parent.
  // CreateCheckpoint flushes the vector indexes after the regular DB checkpoint, so the children
  // get the vectors of every row in it. Applies that have not finished yet are still in intents;
  // children will apply them.
  RETURN_NOT_OK(Flush(FlushMode::kSync, rocksdb::FlushReason::kSplitChildTabletCreation));

  auto metadata = VERIFY_RESULT(metadata_->CreateSplitChildMetadata(
      tablet_id, partition, key_bounds.lower.ToStringBuffer(), key_bounds.upper.ToStringBuffer()));

  RETURN_NOT_OK(snapshots_->CreateCheckpoint(
      metadata->rocksdb_dir(), CreateCheckpointIn::kUseSuffix));

  // We want flushed frontier to cover split_op_id, so during bootstrap of after-split tablets
  // we don't replay split operation.
  docdb::ConsensusFrontier frontier;
  frontier.set_op_id(split_op_id);
  frontier.set_hybrid_time(split_op_hybrid_time);

  struct RocksDbDirWithType {
    std::string db_dir;
    docdb::StorageDbType db_type;
  };
  boost::container::static_vector<RocksDbDirWithType, 2> subtablet_rocksdbs(
      {{ metadata->rocksdb_dir(), docdb::StorageDbType::kRegular }});
  if (intents_db_) {
    subtablet_rocksdbs.push_back(
        { metadata->intents_rocksdb_dir(), docdb::StorageDbType::kIntents });
  }
  for (const auto& db_info : subtablet_rocksdbs) {
    rocksdb::Options rocksdb_options;
    docdb::InitRocksDBOptions(
        &rocksdb_options, MakeTabletLogPrefix(tablet_id, log_prefix_suffix_, db_info.db_type),
        tablet_id, /* statistics = */ nullptr, tablet_options_,
        db_info.db_type,
        rocksdb::BlockBasedTableOptions(), hash_for_data_root_dir(metadata->data_root_dir()));
    rocksdb_options.create_if_missing = false;
    // Disable background compactions, we only need to update flushed frontier.
    rocksdb_options.compaction_style = rocksdb::CompactionStyle::kCompactionStyleNone;
    std::unique_ptr<rocksdb::DB> db =
        VERIFY_RESULT(rocksdb::DB::Open(rocksdb_options, db_info.db_dir));
    RETURN_NOT_OK(
        db->ModifyFlushedFrontier(frontier.Clone(), rocksdb::FrontierModificationMode::kUpdate));

    // Update meta with file number upper bound for post split compaction purpose.
    if (db_info.db_type == docdb::StorageDbType::kRegular) {
      const auto file_number_upper_bound = db->GetNextFileNumber();
      metadata->set_post_split_compaction_file_number_upper_bound(file_number_upper_bound);
      RETURN_NOT_OK(metadata->Flush());
    }
  }
  return metadata;
}

Result<int64_t> Tablet::CountIntents() {
  auto pending_op = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(pending_op);

  if (!intents_db_) {
    return 0;
  }
  rocksdb::ReadOptions read_options;
  auto intent_iter = std::unique_ptr<rocksdb::Iterator>(
      intents_db_->NewIterator(read_options));
  int64_t num_intents = 0;
  intent_iter->SeekToFirst();
  while (intent_iter->Valid()) {
    num_intents++;
    intent_iter->Next();
  }
  RETURN_NOT_OK(intent_iter->status());
  return num_intents;
}

Result<bool> Tablet::HasExternalIntents() const {
  // Set before the first external intents write, never reset, and inherited by split children.
  if (!metadata_->IsUnderXClusterReplication()) {
    return false;
  }

  auto pending_op = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(pending_op);

  if (!intents_db_) {
    return false;
  }
  static constexpr char kPrefix = dockv::KeyEntryTypeAsChar::kExternalTransactionId;
  static constexpr char kUpperBound = kPrefix + 1;
  Slice upper_bound(&kUpperBound, 1);
  auto iter = docdb::CreateRocksDBIterator(
      intents_db_.get(), &docdb::KeyBounds::kNoBounds, docdb::BloomFilterOptions::Inactive(),
      rocksdb::kDefaultQueryId, /* file_filter= */ nullptr, &upper_bound,
      rocksdb::CacheRestartBlockKeys::kFalse);
  iter.Seek(Slice(&kPrefix, 1));
  return iter.CheckedValid();
}

Result<std::optional<HybridTime>> Tablet::FirstCdcTableCommitTimeAfter(
    HybridTime after, int32_t num_buckets) const {
  auto pending_op = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(pending_op);

  if (!regular_db_) {
    return std::nullopt;
  }
  auto iter = docdb::CreateRocksDBIterator(
      regular_db_.get(), &key_bounds_, docdb::BloomFilterOptions::Inactive(),
      rocksdb::kDefaultQueryId, /* file_filter= */ nullptr, /* iterate_upper_bound= */ nullptr,
      rocksdb::CacheRestartBlockKeys::kFalse);
  const auto partition = metadata_->partition();
  std::optional<HybridTime> result;
  for (int32_t bucket_id = 0; bucket_id != num_buckets; ++bucket_id) {
    // As PartitionSchema::PgsqlHashColumnCompoundValue hashes the only hash column.
    QLValuePB bucket_id_pb;
    bucket_id_pb.set_int32_value(bucket_id);
    std::string encoded_bucket_id;
    AppendToKey(bucket_id_pb, &encoded_bucket_id);
    const auto hash = YBPartition::HashColumnCompoundValue(encoded_bucket_id);
    if (!partition->ContainsKey(dockv::PartitionSchema::EncodeMultiColumnHashValue(hash))) {
      continue;
    }
    auto prefix = dockv::DocKey(hash, {dockv::KeyEntryValue::Int32(bucket_id)}).Encode();
    // The end of the range components, which commit_time is the first of.
    prefix.RemoveLastByte();
    auto seek_key = prefix;
    dockv::KeyEntryValue::Int64(after.ToUint64() + 1).AppendToKey(&seek_key);
    iter.Seek(seek_key.AsSlice());
    if (!VERIFY_RESULT(iter.CheckedValid()) || !iter.key().starts_with(prefix.AsSlice())) {
      continue;
    }
    auto range_components = iter.key().WithoutPrefix(prefix.size());
    dockv::KeyEntryValue commit_time;
    RETURN_NOT_OK(commit_time.DecodeFromKey(&range_components));
    SCHECK_EQ(
        commit_time.type(), dockv::KeyEntryType::kInt64, Corruption,
        "Unexpected type of commit_time in a CDC table");
    const HybridTime time(commit_time.GetInt64());
    if (!result || time < *result) {
      result = time;
    }
  }
  return result;
}

Status Tablet::ReadIntents(std::vector<std::string>* intents) {
  auto pending_op = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(pending_op);

  if (!intents_db_) {
    return Status::OK();
  }

  rocksdb::ReadOptions read_options;
  auto intent_iter = std::unique_ptr<rocksdb::Iterator>(
      intents_db_->NewIterator(read_options));
  intent_iter->SeekToFirst();
  auto* schema_packing_provider = &GetSchemaPackingProvider();

  for (; intent_iter->Valid(); intent_iter->Next()) {
    auto item = EntryToString(
        intent_iter->key(), intent_iter->value(), schema_packing_provider,
        docdb::StorageDbType::kIntents);
    intents->push_back(item);
  }

  return intent_iter->status();
}

void Tablet::ListenNumSSTFilesChanged(std::function<void()> listener) {
  std::lock_guard lock(num_sst_files_changed_listener_mutex_);
  bool has_new_listener = listener != nullptr;
  bool has_old_listener = num_sst_files_changed_listener_ != nullptr;
  LOG_IF_WITH_PREFIX(DFATAL, has_new_listener == has_old_listener)
      << __func__ << " in wrong state, has_old_listener: " << has_old_listener;
  num_sst_files_changed_listener_ = std::move(listener);
}

void Tablet::InitRocksDBBaseOptions(rocksdb::Options* options) {
  docdb::InitRocksDBBaseOptions(
      options, LogPrefix(), tablet_id(), tablet_options_,
      hash_for_data_root_dir(metadata_->data_root_dir()));
}

void Tablet::InitRocksDBOptionsWithoutTableFactory(
    rocksdb::Options* options, const std::string& log_prefix) {
  docdb::InitRocksDBOptionsWithoutTableFactory(
      options, log_prefix, tablet_id(), /* statistics = */ nullptr, tablet_options_,
      hash_for_data_root_dir(metadata_->data_root_dir()));
}

void Tablet::InitRocksDBOptions(
    rocksdb::Options* options, const std::string& log_prefix, docdb::StorageDbType db_type) {
  docdb::InitRocksDBOptions(
      options, log_prefix, tablet_id(), /* statistics = */ nullptr, tablet_options_,
      db_type, rocksdb::BlockBasedTableOptions(),
      hash_for_data_root_dir(metadata_->data_root_dir()));
}

rocksdb::Env& Tablet::rocksdb_env() const {
  return *tablet_options_.rocksdb_env;
}

const std::string& Tablet::tablet_id() const {
  return metadata_->raft_group_id();
}

// TODO(tsplit): move `partition_split_key` outside the method,
// covered by https://github.com/yugabyte/yugabyte-db/issues/30092.
Result<std::string> Tablet::GetEncodedMiddleSplitKey(std::string* partition_split_key) const {
  // TODO(tsplit): should take key_bounds_ into account.
  Slice lower_bound_key;
  if (FLAGS_tablet_split_use_middle_user_key) {
    lower_bound_key = Slice(&dockv::kMinRegularDbTableRowFirstByte, 1);
    LOG_WITH_PREFIX(INFO) << "Middle split key lower bound: " << lower_bound_key.ToDebugHexString();
  }
  auto middle_key = VERIFY_RESULT(regular_db_->GetMiddleKey(lower_bound_key));
  return ValidateAndEncodeSplitKey(std::move(middle_key), partition_split_key);
}

Result<std::string> Tablet::ValidateAndEncodeSplitKey(
    std::string split_key, std::string* partition_split_key) const {
  auto error_prefix = [this]() {
    return Format(
        "Failed to detect split key, key_bounds [\"$1\" - \"$2\")",
        Slice(key_bounds_.lower).ToDebugHexString(),
        Slice(key_bounds_.upper).ToDebugHexString());
  };

  // In some rare cases the candidate can point to a special internal record which is not visible
  // for a user, but tablet splitting routines expect the specific structure for partition keys
  // that does not match the struct of the internally used records. Moreover, it is expected
  // to have child tablets with alive user records after the splitting, but the split
  // by the internal record will lead to a case when one tablet will consist of internal records
  // only and these records will be compacted out at some point making an empty tablet.
  if (PREDICT_FALSE(split_key.empty())) {
    return STATUS_FORMAT(IllegalState, "$0: got empty key", error_prefix());
  }
  if (PREDICT_FALSE(dockv::IsMetaKeyType(dockv::DecodeKeyEntryType(split_key[0])))) {
    return STATUS_FORMAT(
        IllegalState, "$0: got internal record \"$1\"",
        error_prefix(), Slice(split_key).ToDebugHexString());
  }

  const auto key_part = metadata()->partition_schema()->IsHashPartitioning()
                            ? dockv::DocKeyPart::kUpToHashCode
                            : dockv::DocKeyPart::kWholeDocKey;
  const auto split_key_size = VERIFY_RESULT(dockv::DocKey::EncodedSize(split_key, key_part));
  if (PREDICT_FALSE(split_key_size == 0)) {
    // Using this verification just to have a more sensible message. The below verification will
    // not pass with split_key_size == 0 also, but its message is not accurate enough. This failure
    // may happen when a key cannot be decoded with key_part inside DocKey::EncodedSize and the key
    // still valid for any reason (e.g. getting non-hash key for hash partitioning).
    return STATUS_FORMAT(
        IllegalState, "$0: got unexpected key \"$1\"",
        error_prefix(), Slice(split_key).ToDebugHexString());
  }

  split_key.resize(split_key_size);
  const Slice key_slice(split_key);
  if (key_slice.compare(key_bounds_.lower) <= 0 ||
      (!key_bounds_.upper.empty() && key_slice.compare(key_bounds_.upper) >= 0)) {
    // This error occurs if there is no key strictly between the tablet lower and upper bound. It
    // causes the tablet split manager to temporarily delay splitting for this tablet.
    // The error can occur if:
    // 1. There are only one or two keys in the tablet (e.g. when indexing a large tablet by a low
    //    cardinality column), in which case we do not want to keep retrying splits.
    // 2. A post-split tablet wasn't fully compacted after it split. In this case, delaying splits
    //    will prevent splits after the compaction completes, but we should not be trying to split
    //    an uncompacted tablet anyways.
    return STATUS_EC_FORMAT(IllegalState,
        tserver::TabletServerError(tserver::TabletServerErrorPB::TABLET_SPLIT_KEY_RANGE_TOO_SMALL),
        "$0: got \"$1\"", error_prefix(), key_slice.ToDebugHexString());
  }

  // Check key is strictly between tablet's partition bounds.
  const auto& partition_start = metadata()->partition()->partition_key_start();
  const auto& partition_end   = metadata()->partition()->partition_key_end();
  if (metadata()->partition_schema()->IsRangePartitioning()) {
    // No extra conversion is required for the range partitioning.
    if (partition_start < split_key && (partition_end.empty() || split_key < partition_end)) {
      return split_key;
    }
  } else {
    // Sanity check.
    CHECK(metadata()->partition_schema()->IsHashPartitioning());

    // It is required to compare hash codes for the hash partitioning.
    const auto key_hash = VERIFY_RESULT(dockv::DecodeDocKeyHash(split_key));
    if (key_hash.has_value()) {
      const auto key_hash_code = *key_hash;
      const auto hash_bounds = VERIFY_RESULT_PREPEND_FUNC(
          metadata()->partition()->GetKeysAsHashBoundsInclusive());
      // It is allowed for the middle key to match the inclusive upper bound.
      if (hash_bounds.first < key_hash_code && key_hash_code <= hash_bounds.second) {
        if (partition_split_key) {
          *partition_split_key = dockv::PartitionSchema::EncodeMultiColumnHashValue(key_hash_code);
        }
        return split_key;
      }
    }
  }

  // This error occurs when key is not strictly between partition bounds.
  return STATUS_EC_FORMAT(IllegalState,
      tserver::TabletServerError(tserver::TabletServerErrorPB::TABLET_SPLIT_KEY_RANGE_TOO_SMALL),
      "$0 partition bounds [\"$1\" - \"$2\"): got \"$3\"",
      error_prefix(), Slice{partition_start}.ToDebugHexString(),
      Slice{partition_end}.ToDebugHexString(), key_slice.ToDebugHexString());
}

Result<Tablet::SplitKeysData> Tablet::DoGetSplitKeys(const int split_factor) const {
  SCHECK_GE(
      split_factor, kDefaultNumSplitParts, InvalidArgument, "Split factor must be at least 2");

  if (FLAGS_use_cross_split_key_detection_algorithm) {
    return DoGetSplitKeysCross(split_factor);
  }

  if (split_factor > kDefaultNumSplitParts) {
    // Use a naive transitional N-way partitioning algorithm for hash-partitioned tables.
    if (metadata()->partition_schema()->IsHashPartitioning()) {
      const auto hash_bounds =
          VERIFY_RESULT_PREPEND_FUNC(metadata()->partition()->GetKeysAsHashBoundsInclusive());
      const auto split_keys_result = dockv::PartitionSchema::CreateHashSplitKeys(
          split_factor, hash_bounds.first, hash_bounds.second);
      if (!split_keys_result.ok()) {
        return STATUS_EC_FORMAT(
            IllegalState,
            tserver::TabletServerError(
                tserver::TabletServerErrorPB::TABLET_SPLIT_KEY_RANGE_TOO_SMALL),
            "Failed to detect split keys for using split factor $1: "
            "partition [\"$2\" - \"$3\"] is too small",
            split_factor, Uint16ToHexString(hash_bounds.first),
            Uint16ToHexString(hash_bounds.second));
      }

      const auto num_keys = split_factor - 1;
      SplitKeysData split_keys;
      split_keys.partition_keys = std::move(*split_keys_result);
      split_keys.encoded_keys.reserve(num_keys);
      for (const auto& partition_key : split_keys.partition_keys) {
        split_keys.encoded_keys.push_back(
            VERIFY_RESULT(metadata()->partition_schema()->GetEncodedPartitionKey(partition_key)));
      }

      return split_keys;
    }

    return STATUS_FORMAT(
        NotSupported, "Split factor $0 (tablet $1) is not supported for the range partitioning",
        split_factor, tablet_id());
  }

  std::string partition_key;
  auto encoded_key = VERIFY_RESULT(GetEncodedMiddleSplitKey(&partition_key));
  if (partition_key.empty()) {
    partition_key = encoded_key;
  }

  return SplitKeysData{{encoded_key}, {partition_key}};
}

Result<Tablet::SplitKeysData> Tablet::DoGetSplitKeysCross(const int split_factor) const {
  SCHECK_GE(
      split_factor, kDefaultNumSplitParts, InvalidArgument, "Split factor must be at least 2");

  const int num_keys = split_factor - 1;

  // Puts lower bound to data key so metadata can't be used as split key
  Slice lower_bound_key = key_bounds_.lower;
  if (FLAGS_tablet_split_use_middle_user_key) {
    lower_bound_key =
        std::max(lower_bound_key, Slice(&dockv::kMinRegularDbTableRowFirstByte, 1));
  }
  const Slice upper_bound_key = key_bounds_.upper;

  // Pinned for the whole loop: a target computed on one version's Cross scale can land outside the
  // search window when measured against another.
  const auto pinned_version = regular_db_->PinCurrentVersion();

  const uint64_t total_data_size = VERIFY_RESULT(pinned_version->TotalDataSize());
  SCHECK_GT(total_data_size, 0U, IllegalState, "No SST data available for size-based split");

  SplitKeysData split_keys;
  split_keys.encoded_keys.reserve(num_keys);
  split_keys.partition_keys.reserve(num_keys);

  const uint64_t lower_cross = VERIFY_RESULT(pinned_version->Cross(lower_bound_key));
  const uint64_t upper_cross = upper_bound_key.empty()
    ? total_data_size : VERIFY_RESULT(pinned_version->Cross(upper_bound_key));

  DCHECK_GE(upper_cross, lower_cross);
  auto chunk_size = (upper_cross - lower_cross) / split_factor;

  std::string last_key_buf = lower_bound_key.ToBuffer();
  for (int i = 0; i < num_keys; ++i) {
    auto target_size = lower_cross + chunk_size * (i + 1);
    auto split_data_key = pinned_version->FindTargetKey(last_key_buf, upper_bound_key, target_size);
    if (PREDICT_FALSE(!split_data_key.ok())) {
      // The Cross search found nothing to measure. For a 2-way split the approximate middle key is
      // a fine answer, so fall back rather than fail; call GetEncodedMiddleSplitKey directly, since
      // going through DoGetSplitKeys would re-check the flag and recurse. Not extended to wider
      // splits: the only non-Cross N-way algorithm divides hash space evenly rather than data,
      // which is what Cross exists to replace, so falling back would quietly return a bad split.
      if (split_data_key.status().IsIncomplete() && split_factor == kDefaultNumSplitParts) {
        LOG_WITH_PREFIX_AND_FUNC(WARNING)
            << "Cross split key detection did not converge, falling back to the middle key: "
            << split_data_key.status();
        std::string partition_key;
        auto encoded_key = VERIFY_RESULT(GetEncodedMiddleSplitKey(&partition_key));
        if (partition_key.empty()) {
          partition_key = encoded_key;
        }
        return SplitKeysData{{encoded_key}, {partition_key}};
      }
      return split_data_key.status();
    }
    std::string split_partition_key;
    auto split_encoded_key = VERIFY_RESULT(
        ValidateAndEncodeSplitKey(std::move(*split_data_key), &split_partition_key));
    if (split_partition_key.empty()) {
      split_partition_key = split_encoded_key;
    }
    // Truncation moves the split back to the start of the hash code or DocKey that FindTargetKey
    // landed in; if that key is large, the boundary after it can be closer to the target. For a
    // 2-way split, keep whichever is closer. N-way splits keep the truncated split: moving one
    // forward can leave the next split no legal key.
    if (split_factor == kDefaultNumSplitParts) {
      auto next_boundary = VERIFY_RESULT(NextSplitBoundary(split_encoded_key, split_partition_key));
      if (next_boundary) {
        const uint64_t truncated_cross = VERIFY_RESULT(pinned_version->Cross(split_encoded_key));
        const uint64_t next_cross = VERIFY_RESULT(pinned_version->Cross(next_boundary->first));
        VLOG_WITH_PREFIX_AND_FUNC(1)
            << "Target cross: " << target_size
            << ", truncated boundary: " << Slice(split_encoded_key).ToDebugHexString()
            << ", truncated boundary cross: " << truncated_cross
            << ", next boundary: " << Slice(next_boundary->first).ToDebugHexString()
            << ", next boundary cross: " << next_cross;
        if (unsigned_abs_diff(next_cross, target_size) <
            unsigned_abs_diff(truncated_cross, target_size)) {
          LOG_WITH_PREFIX_AND_FUNC(INFO)
            << "Using split boundary after the large key: "
            << Slice(next_boundary->first).ToDebugHexString() << " (cross " << next_cross
            << ") instead of " << Slice(split_encoded_key).ToDebugHexString()
            << " (cross " << truncated_cross << "), target cross " << target_size;
          split_encoded_key = std::move(next_boundary->first);
          split_partition_key = std::move(next_boundary->second);
        }
      }
    }
    if (!split_keys.encoded_keys.empty() && split_encoded_key <= split_keys.encoded_keys.back()) {
      return STATUS_EC_FORMAT(
          IllegalState,
          tserver::TabletServerError(
              tserver::TabletServerErrorPB::TABLET_SPLIT_KEY_RANGE_TOO_SMALL),
          "Failed to detect strictly increasing split keys for split factor $0: "
          "got \"$1\" after \"$2\"",
          split_factor, Slice(split_encoded_key).ToDebugHexString(),
          Slice(split_keys.encoded_keys.back()).ToDebugHexString());
    }
    last_key_buf = split_encoded_key;
    split_keys.encoded_keys.push_back(std::move(split_encoded_key));
    split_keys.partition_keys.push_back(std::move(split_partition_key));
  }

  return split_keys;
}

Result<std::optional<std::pair<std::string, std::string>>> Tablet::NextSplitBoundary(
    Slice encoded_key, Slice partition_key) const {
  std::string candidate;
  if (metadata()->partition_schema()->IsHashPartitioning()) {
    // Hash partitioning splits on hash codes, so the next boundary is hash + 1.
    const auto hash_code = dockv::PartitionSchema::DecodeMultiColumnHashValue(partition_key);
    if (hash_code == dockv::PartitionSchema::kMaxPartitionKey) {
      return std::nullopt;
    }
    candidate = VERIFY_RESULT(metadata()->partition_schema()->GetEncodedPartitionKey(
        dockv::PartitionSchema::EncodeMultiColumnHashValue(hash_code + 1)));
  } else {
    // Records of a DocKey are the DocKey plus a byte below kMaxByte, so DocKey + kMaxByte seeks to
    // the next DocKey. Reading the live DB is fine: any existing DocKey is a legal boundary, and
    // the caller measures both splits against its pinned version.
    dockv::KeyBytes seek_key(encoded_key);
    seek_key.AppendKeyEntryType(dockv::KeyEntryType::kMaxByte);
    rocksdb::ReadOptions read_opts;
    read_opts.query_id = rocksdb::kDefaultQueryId;
    docdb::BoundedRocksDbIterator iter(regular_db_.get(), read_opts, &key_bounds_);
    iter.Seek(seek_key);
    if (!VERIFY_RESULT(iter.CheckedValid())) {
      return std::nullopt;
    }
    candidate = iter.key().ToBuffer();
  }

  std::string next_partition_key;
  auto next_encoded_key = ValidateAndEncodeSplitKey(candidate, &next_partition_key);
  if (!next_encoded_key.ok()) {
    // Only an alternative to an already valid split, so don't fail the request over it.
    // TABLET_SPLIT_KEY_RANGE_TOO_SMALL (outside the tablet) is expected; log anything else.
    if (tserver::TabletServerError(next_encoded_key.status()) !=
        tserver::TabletServerErrorPB::TABLET_SPLIT_KEY_RANGE_TOO_SMALL) {
      LOG_WITH_PREFIX_AND_FUNC(WARNING)
          << "Ignoring next split boundary candidate " << Slice(candidate).ToDebugHexString()
          << ": " << next_encoded_key.status();
    }
    return std::nullopt;
  }
  if (next_partition_key.empty()) {
    next_partition_key = *next_encoded_key;
  }
  return std::make_pair(std::move(*next_encoded_key), std::move(next_partition_key));
}

Result<Tablet::SplitKeysData> Tablet::GetSplitKeys(const int split_factor) const {
  auto scoped_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_operation);
  auto result = DoGetSplitKeys(split_factor);
  if (!result.ok()) {
    LOG_WITH_PREFIX_AND_FUNC(INFO) << result.status();
  }
  return result;
}

bool Tablet::HasActiveFullCompaction() {
  std::lock_guard lock(full_compaction_token_mutex_);
  return HasActiveFullCompactionUnlocked();
}

bool Tablet::HasActiveFullCompactionUnlocked() const REQUIRES(full_compaction_token_mutex_) {
  return num_active_full_compactions_ != 0;
}

void Tablet::TriggerPostSplitCompactionIfNeeded() {
  if (PREDICT_FALSE(FLAGS_TEST_skip_post_split_compaction)) {
    LOG(INFO) << "Skipping post split compaction due to FLAGS_TEST_skip_post_split_compaction";
    return;
  }
  if (!NeedPostSplitCompaction()) {
    return;
  }

  auto status = TriggerManualCompactionIfNeeded(
      rocksdb::CompactionReason::kPostSplitCompaction, IncludeVectorIndexes::kTrue);
  if (!status.ok() && !status.IsServiceUnavailable()) {
    LOG_WITH_PREFIX(WARNING) << "Failed to submit compaction for post-split tablet: "
                             << status.ToString();
  }
}

std::vector<std::string> Tablet::HybridTimeFilteredFiles() {
  std::vector<std::string> result;
  for (const auto& file : regular_db_->GetLiveFilesMetaData()) {
    if (file.largest.user_frontier &&
        down_cast<const docdb::ConsensusFrontier&>(*file.largest.user_frontier).HasFilter()) {
      result.push_back(file.Name());
    }
  }
  return result;
}

bool Tablet::HybridTimeFilterCompactionAllowed() {
  // A compaction would merge the files kept apart for TTL file expiration, like the other
  // non-admin full compactions it is skipped for (see IsEligibleForFullCompaction).
  return FLAGS_compact_hybrid_time_filtered_files && !HasActiveTTLFileExpiration();
}

bool Tablet::NeedHybridTimeFilterCompaction() {
  if (!HybridTimeFilterCompactionAllowed()) {
    return false;
  }
  auto scoped_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  return scoped_operation.ok() && regular_db_ && !HybridTimeFilteredFiles().empty();
}

Status Tablet::CompactHybridTimeFilteredFiles() {
  if (!HybridTimeFilterCompactionAllowed()) {
    return Status::OK();
  }
  if (FLAGS_TEST_sleep_before_hybrid_time_filter_compaction_ms) {
    SleepFor(MonoDelta::FromMilliseconds(FLAGS_TEST_sleep_before_hybrid_time_filter_compaction_ms));
  }
  auto scoped_operation = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_operation);
  if (!regular_db_) {
    return Status::OK();
  }
  auto files = HybridTimeFilteredFiles();
  if (files.empty()) {
    return Status::OK();
  }
  // CompactFiles fails with Aborted while a background compaction holds one of the files. The
  // listener triggers this compaction again when a compaction completes, so the flag is set before
  // the attempt, to cover a background compaction that completes before CompactFiles returns.
  hybrid_time_filter_compaction_retry_ = true;
  // RocksDB adds the files between the filtered ones, so the compaction takes one contiguous run of
  // files: usually the files written after the restore time, while the older files stay hard
  // linked with the snapshot or the clone source.
  rocksdb::CompactionOptions options;
  options.compression = regular_db_->GetOptions().compression;
  auto status = regular_db_->CompactFiles(
      options, files, /* output_level= */ 0, static_cast<int>(metadata()->target_tier_path_id()));
  if (status.IsAborted()) {
    LOG_WITH_PREFIX(INFO) << "Compaction of hybrid time filtered files postponed until a running "
                          << "compaction completes: " << status;
    return Status::OK();
  }
  hybrid_time_filter_compaction_retry_ = false;
  return status;
}

void Tablet::TriggerHybridTimeFilterCompactionIfNeeded() {
  // Until a compaction drops the filtered out entries, a lookup of a key with a filtered out
  // version steps over them to the next visible entry, which in a file written after the restore
  // time is the end of the file. So e.g. an UPDATE of every row, or a vector index search, which
  // looks up every candidate, slows down with the square of the filtered out rows. The vector
  // indexes keep the rolled back vectors until their own compactions, but checking one costs a
  // single lookup then.
  if (!NeedHybridTimeFilterCompaction() || !full_compaction_pool_ || state_ != State::kOpen) {
    return;
  }

  std::lock_guard lock(full_compaction_token_mutex_);
  if (HasActiveFullCompactionUnlocked()) {
    // That compaction can leave filtered files, e.g. compact only the vector indexes, or compact
    // the regular DB before a restore applied, so it submits this compaction when it finishes.
    hybrid_time_filter_compaction_pending_ = true;
    return;
  }
  SubmitHybridTimeFilterCompactionUnlocked();
}

void Tablet::SubmitHybridTimeFilterCompactionUnlocked() {
  if (!full_compaction_task_pool_token_) {
    full_compaction_task_pool_token_ =
        full_compaction_pool_->NewToken(ThreadPool::ExecutionMode::SERIAL);
  }
  auto token = std::make_shared<ActiveCompactionToken>(num_active_full_compactions_);
  auto status = full_compaction_task_pool_token_->SubmitFunc([this, token]() mutable {
    WARN_WITH_PREFIX_NOT_OK(
        CompactHybridTimeFilteredFiles(), "Compaction of hybrid time filtered files failed");
    FinishFullCompaction(std::move(token));
  });
  if (!status.ok()) {
    LOG_WITH_PREFIX(WARNING) << "Failed to submit compaction of hybrid time filtered files: "
                             << status;
  }
}

void Tablet::FinishFullCompaction(std::shared_ptr<ActiveCompactionToken> token) {
  // CompleteShutdown holds the mutex while it waits for the full compaction tasks to finish, so a
  // task must not block on it. StartShutdown sets the flag before.
  std::unique_lock lock(full_compaction_token_mutex_, std::defer_lock);
  while (!lock.try_lock()) {
    if (IsShutdownRequested()) {
      return;
    }
    std::this_thread::yield();
  }
  token.reset();
  if (std::exchange(hybrid_time_filter_compaction_pending_, false) && !IsShutdownRequested()) {
    SubmitHybridTimeFilterCompactionUnlocked();
  }
}

Status Tablet::TriggerManualCompactionIfNeeded(
    rocksdb::CompactionReason compaction_reason,
    IncludeVectorIndexes include_vector_indexes) {
  DCHECK_NE(compaction_reason, rocksdb::CompactionReason::kUnknown);
  if (!full_compaction_pool_ || state_ != State::kOpen) {
    return STATUS(ServiceUnavailable, "Full compaction thread pool unavailable.");
  }
  RETURN_NOT_OK(CheckCompactionsEnabled());

  std::lock_guard lock(full_compaction_token_mutex_);
  if (HasActiveFullCompactionUnlocked()) {
    return STATUS(
        ServiceUnavailable, "Full compaction already running on this tablet.");
  }

  if (!full_compaction_task_pool_token_) {
    full_compaction_task_pool_token_ =
        full_compaction_pool_->NewToken(ThreadPool::ExecutionMode::SERIAL);
  }

  // Compaction status may change between here and the actual compaction task execution. This is
  // safe because each component (RocksDB and vector indexes) has its own compaction-time guard.
  bool compact_rocksdb = true;
  bool compact_vector_index = include_vector_indexes;
  if (compaction_reason == rocksdb::CompactionReason::kPostSplitCompaction) {
    compact_rocksdb = !metadata()->rocksdb_parent_data_compacted();
    compact_vector_index =
        compact_vector_index && vector_indexes().PostSplitCompactionRequired();
  }

  if (!compact_rocksdb && !compact_vector_index) {
    LOG_WITH_PREFIX(INFO) <<
        "Skipping post-split compaction: RocksDB and vector indexes "
        "are already post-split compacted";
    return Status::OK();
  }

  tablet::ManualCompactionOptions options {
      .compaction_reason = compaction_reason,
      .compaction_completion_callback = {},
      .vector_index_ids = compact_vector_index ? std::make_shared<TableIds>() : nullptr,
      .vector_index_only = VectorIndexOnly(!compact_rocksdb),
      .skip_corrupt_data_blocks_unsafe = rocksdb::SkipCorruptDataBlocksUnsafe::kFalse,
  };

  auto token = std::make_shared<ActiveCompactionToken>(num_active_full_compactions_);
  RETURN_NOT_OK(full_compaction_task_pool_token_->SubmitFunc([this, token, options]() mutable {
    WARN_NOT_OK(TriggerManualCompactionSync(options), "Trigger manual compaction failed");
    FinishFullCompaction(std::move(token));
  }));

  if (compaction_reason == rocksdb::CompactionReason::kPostSplitCompaction) {
    ts_post_split_compaction_added_->Increment();
  }
  return Status::OK();
}

Status Tablet::TriggerAdminFullCompactionIfNeeded(const ManualCompactionOptions& options) {
  CHECK_EQ(options.compaction_reason, rocksdb::CompactionReason::kAdminCompaction);
  if (!admin_triggered_compaction_pool_ || state_ != State::kOpen) {
    return STATUS(ServiceUnavailable, "Admin triggered compaction thread pool unavailable.");
  }
  RETURN_NOT_OK(CheckCompactionsEnabled());

  std::lock_guard lock(full_compaction_token_mutex_);
  if (!admin_full_compaction_task_pool_token_) {
    admin_full_compaction_task_pool_token_ =
        admin_triggered_compaction_pool_->NewToken(ThreadPool::ExecutionMode::SERIAL);
  }

  auto token = std::make_shared<ActiveCompactionToken>(num_active_full_compactions_);
  return admin_full_compaction_task_pool_token_->SubmitFunc([this, token, options]() mutable {
    WARN_NOT_OK(TriggerManualCompactionSyncUnsafe(options), "Trigger admin compaction failed");
    FinishFullCompaction(std::move(token));
  });
}

Status Tablet::TriggerVectorIndexCompactionSync(const ManualCompactionOptions& options) {
  if (!options.vector_index_ids) {
    // No vector indexes to compact.
    return Status::OK();
  }

  const auto& vector_index_ids = *options.vector_index_ids;
  LOG_WITH_PREFIX_AND_FUNC(INFO) << "vectors index ids: " << AsString(vector_index_ids);
  auto vector_index_list = vector_indexes().Collect(vector_index_ids);
  vector_index_list.Compact(options.compaction_reason);
  Status status = vector_index_list.WaitForCompaction();
  WARN_WITH_PREFIX_NOT_OK(
      status, Format("$0: Failed vector index compaction", log_prefix_suffix_));

  return status;
}

Status Tablet::TriggerManualCompactionSyncUnsafe(const ManualCompactionOptions& options) {
  DCHECK_NE(options.compaction_reason, rocksdb::CompactionReason::kUnknown);

  Status status;

  // Since full vector index compaction is not optimized and may take a significant amount of
  // time, it could be trigger separately from RocksDB manual compaction (default behavior now).
  const bool compact_vector_index_only = options.vector_index_ids && options.vector_index_only;
  if (!compact_vector_index_only) {
    status = TriggerManualCompactionSyncUnsafe(
        options.compaction_reason, options.skip_corrupt_data_blocks_unsafe);
  }

  // Vector index compaction may depend on RocksDB compaction: its merge filter decides what
  // to drop by looking up reverse mappings in RegularDB. If RocksDB compaction failed, obsolete
  // mappings are still there. No need to trigger vector index compaction if status is not OK.
  if (status.ok()) {
    status = TriggerVectorIndexCompactionSync(options);
  }

  if (options.compaction_completion_callback) {
    options.compaction_completion_callback(status);
  }

  return status;
}

Status Tablet::TriggerManualCompactionSync(const ManualCompactionOptions& options) {
  CHECK_EQ(options.skip_corrupt_data_blocks_unsafe, rocksdb::SkipCorruptDataBlocksUnsafe::kFalse);
  return TriggerManualCompactionSyncUnsafe(options);
}

Status Tablet::TriggerManualCompactionSyncUnsafe(
    rocksdb::CompactionReason reason,
    rocksdb::SkipCorruptDataBlocksUnsafe skip_corrupt_data_blocks_unsafe) {
  TEST_PAUSE_IF_FLAG(TEST_pause_before_full_compaction);
  auto status =
      ForceRocksDBCompact(reason, docdb::SkipFlush::kFalse, skip_corrupt_data_blocks_unsafe);
  WARN_WITH_PREFIX_NOT_OK(
      status,
      Format("$0: Failed tablet full compaction ($1)", log_prefix_suffix_, ToString(reason)));
  return status;
}

bool Tablet::HasActiveTTLFileExpiration() {
  return FLAGS_rocksdb_max_file_size_for_compaction > 0
      && retention_policy_->GetRetentionDirective().table_ttl !=
            dockv::ValueControlFields::kMaxTtl;
}

Status Tablet::WaitCompactionsEnabled(CoarseTimePoint deadline) const {
  if (compactions_enabled_) {
    return Status::OK();
  }
  TEST_SYNC_POINT("Tablet::WaitCompactionsEnabled");
  return Wait(
      [this]() -> Result<bool> {
        if (compactions_enabled_) {
          return true;
        }
        SCHECK(!IsShutdownRequested(), ShutdownInProgress, "Tablet is shutting down");
        SCHECK(!tablet_context_->Failed(), IllegalState, "Tablet peer failed");
        return false;
      },
      deadline, Format("$0Compactions enabled", LogPrefix()));
}

Status Tablet::CheckCompactionsEnabled() const {
  SCHECK(compactions_enabled_, ServiceUnavailable, "Compactions are not enabled yet");
  return Status::OK();
}

bool Tablet::IsEligibleForFullCompaction() {
  return compactions_enabled_
      && !HasActiveFullCompaction()
      && !HasActiveTTLFileExpiration()
      && GetCurrentVersionNumSSTFiles() != 0;
}

Status Tablet::VerifyDataIntegrity() {
  LOG_WITH_PREFIX(INFO) << "Beginning data integrity checks on this tablet";

  // Verify regular db.
  if (regular_db_) {
    RETURN_NOT_OK(
        OpenDbAndCheckIntegrity(metadata()->rocksdb_dir(), docdb::StorageDbType::kRegular));
  }

  // Verify intents db.
  if (intents_db_) {
    RETURN_NOT_OK(
        OpenDbAndCheckIntegrity(metadata()->intents_rocksdb_dir(), docdb::StorageDbType::kIntents));
  }

  return Status::OK();
}

Status Tablet::OpenDbAndCheckIntegrity(const std::string& db_dir, docdb::StorageDbType db_type) {
  // Similar to ldb's CheckConsistency, we open db as read-only with paranoid checks on.
  // If any corruption is detected then the open will fail with a Corruption status.
  rocksdb::Options db_opts;
  InitRocksDBOptions(&db_opts, LogPrefix(), db_type);
  db_opts.paranoid_checks = true;

  std::unique_ptr<rocksdb::DB> db;
  rocksdb::DB* db_raw = nullptr;
  rocksdb::Status st = rocksdb::DB::OpenForReadOnly(db_opts, db_dir, &db_raw);
  if (db_raw != nullptr) {
    db.reset(db_raw);
  }
  if (!st.ok()) {
    if (st.IsCorruption()) {
      LOG_WITH_PREFIX(WARNING) << "Detected rocksdb data corruption: " << st;
      // TODO: should we bump metric here or in top-level validation or both?
      metrics()->Increment(TabletCounters::kTabletDataCorruptions);
      return st;
    }

    LOG_WITH_PREFIX(WARNING) << "Failed to open read-only RocksDB in directory " << db_dir
                             << ": " << st;
    return Status::OK();
  }

  // TODO: we can add more checks here to verify block contents/checksums

  return Status::OK();
}

void Tablet::SplitDone() {
  {
    std::lock_guard lock(operation_filters_mutex_);
    if (completed_split_operation_filter_) {
      LOG_WITH_PREFIX(DFATAL) << "Already have split operation filter";
      return;
    }

    completed_split_operation_filter_ = MakeFunctorOperationFilter(
        [this](const OpId& op_id, consensus::OperationType op_type) -> Status {
          if (SplitOperation::ShouldAllowOpAfterSplitTablet(op_type)) {
            return Status::OK();
          }

          return SplitOperation::RejectionStatus(
              OpId(), op_id, op_type, metadata_->split_child_tablet_ids());
        });
    operation_filters_.push_back(*completed_split_operation_filter_);

    completed_split_log_anchor_ = std::make_unique<log::LogAnchor>();

    log_anchor_registry_->Register(
        metadata_->split_op_id().index, "Splitted tablet", completed_split_log_anchor_.get());
  }
}

void Tablet::SyncRestoringOperationFilter(ResetSplit reset_split) {
  std::lock_guard lock(operation_filters_mutex_);

  if (reset_split) {
    if (completed_split_log_anchor_) {
      WARN_NOT_OK(log_anchor_registry_->Unregister(completed_split_log_anchor_.get()),
                  "Unregister split anchor");
      completed_split_log_anchor_ = nullptr;
    }

    if (completed_split_operation_filter_) {
      UnregisterOperationFilterUnlocked(completed_split_operation_filter_.get());
      completed_split_operation_filter_ = nullptr;
    }
  }

  if (metadata_->has_active_restoration()) {
    if (restoring_operation_filter_) {
      return;
    }
    restoring_operation_filter_ = MakeFunctorOperationFilter(
        [](const OpId& op_id, consensus::OperationType op_type) -> Status {
      if (SnapshotOperation::ShouldAllowOpDuringRestore(op_type)) {
        return Status::OK();
      }

      return SnapshotOperation::RejectionStatus(op_id, op_type);
    });
    operation_filters_.push_back(*restoring_operation_filter_);
  } else {
    if (!restoring_operation_filter_) {
      return;
    }

    UnregisterOperationFilterUnlocked(restoring_operation_filter_.get());
    restoring_operation_filter_ = nullptr;
  }
}

Status Tablet::RestoreStarted(const TxnSnapshotRestorationId& restoration_id) {
  metadata_->RegisterRestoration(restoration_id);
  RETURN_NOT_OK(metadata_->Flush());

  SyncRestoringOperationFilter(ResetSplit::kTrue);

  return Status::OK();
}

Status Tablet::RestoreFinished(
    const TxnSnapshotRestorationId& restoration_id, HybridTime restoration_hybrid_time) {
  metadata_->UnregisterRestoration(restoration_id);
  if (restoration_hybrid_time) {
    metadata_->SetRestorationHybridTime(restoration_hybrid_time);
    if (transaction_participant_) {
      transaction_participant_->IgnoreAllTransactionsStartedBefore(restoration_hybrid_time);
    }
  }
  RETURN_NOT_OK(metadata_->Flush());

  SyncRestoringOperationFilter(ResetSplit::kFalse);

  return Status::OK();
}

Status Tablet::CheckRestorations(const RestorationCompleteTimeMap& restoration_complete_time) {
  auto restoration_hybrid_time = metadata_->CheckCompleteRestorations(restoration_complete_time);
  if (restoration_hybrid_time != HybridTime::kMin && transaction_participant_) {
    transaction_participant_->IgnoreAllTransactionsStartedBefore(restoration_hybrid_time);
  }

  // We cannot do it in a single shot, because should update transaction participant before
  // removing active transactions.
  if (!metadata_->CleanupRestorations(restoration_complete_time)) {
    return Status::OK();
  }

  RETURN_NOT_OK(metadata_->Flush());
  SyncRestoringOperationFilter(ResetSplit::kFalse);

  return Status::OK();
}

Status Tablet::CheckOperationAllowed(const OpId& op_id, consensus::OperationType op_type) {
  std::lock_guard lock(operation_filters_mutex_);
  for (const auto& filter : operation_filters_) {
    RETURN_NOT_OK(filter.CheckOperationAllowed(op_id, op_type));
  }

  return Status::OK();
}

void Tablet::RegisterOperationFilter(OperationFilter* filter) {
  std::lock_guard lock(operation_filters_mutex_);
  operation_filters_.push_back(*filter);
}

docdb::SchemaPackingProvider& Tablet::GetSchemaPackingProvider() {
  return *metadata_.get();
}

void Tablet::UnregisterOperationFilter(OperationFilter* filter) {
  std::lock_guard lock(operation_filters_mutex_);
  UnregisterOperationFilterUnlocked(filter);
}

void Tablet::UnregisterOperationFilterUnlocked(OperationFilter* filter) {
  operation_filters_.erase(operation_filters_.iterator_to(*filter));
}

docdb::DocReadContextPtr Tablet::GetDocReadContext() const {
  return metadata_->primary_table_info()->doc_read_context;
}

Result<docdb::DocReadContextPtr> Tablet::GetDocReadContext(const std::string& table_id) const {
  if (table_id.empty()) {
    return GetDocReadContext();
  }
  return VERIFY_RESULT(metadata_->GetTableInfo(table_id))->doc_read_context;
}

Result<Schema> Tablet::GetKeySchema(const std::string& table_id) const {
  if (table_id.empty()) {
    return *key_schema_;
  }
  auto table_info = VERIFY_RESULT(metadata_->GetTableInfo(table_id));
  return table_info->schema().CreateKeyProjection();
}

docdb::CompactionHybridTimeConstraints Tablet::CompactionHybridTimeConstraints(
    const std::vector<rocksdb::FileMetaData*>& inputs) {
  docdb::CompactionHybridTimeConstraints result;
  std::vector<uint64_t> input_names;
  input_names.reserve(inputs.size());
  for (const auto& file : inputs) {
    input_names.push_back(file->fd.GetNumber());
    if (!file->smallest.user_frontier) {
      // Frontiers are reset on files imported by bulk load, otherwise it should not happen.
      // In both cases consider input range as a full range.
      LOG_IF(DFATAL, !file->imported) << "Input file without frontier: " << file->ToString();
      result.input_min = HybridTime::kMin;
      result.input_max = HybridTime::kMax;
      continue;
    }
    auto& smallest = down_cast<docdb::ConsensusFrontier&>(*file->smallest.user_frontier);
    // Hybrid time is defined by Raft hybrid time and commit hybrid time of all records.
    result.input_min = std::min(result.input_min, smallest.hybrid_time());
    auto& largest = down_cast<docdb::ConsensusFrontier&>(*file->largest.user_frontier);
    result.input_max = std::max(result.input_max, largest.hybrid_time());
  }

  auto scoped_read_operation = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  if (!scoped_read_operation.ok()) {
    // Prevent markers from being deleted when we cannot calculate retention time during shutdown.
    result.other_min = HybridTime::kMin;
    result.repack_range_max = HybridTime::kMin;
    result.repack_range_min = HybridTime::kMax;
    VLOG_WITH_PREFIX_AND_FUNC(3)
        << "Exit because of " << MoveStatus(scoped_read_operation) << ": " << result.ToString();
    return result;
  }

  // Query order is important. Since it is not atomic, we should be sure that write would not sneak
  // our queries. So we follow write record travel order.

  if (transaction_participant_) {
    auto min_running_ht = transaction_participant_->MinRunningHybridTime();
    VLOG_WITH_PREFIX_AND_FUNC(4) << "min_running_ht: " << min_running_ht;
    result.HandleOtherRange(min_running_ht, HybridTime::kMax);
  }

  auto frontiers = regular_db_->GetInMemoryFrontiers();
  if (frontiers.smallest) {
    DCHECK_ONLY_NOTNULL(frontiers.largest.get());
    VLOG_WITH_PREFIX_AND_FUNC(4)
        << "Mem table frontiers: " << frontiers.smallest->ToString()
        << "-" << frontiers.largest->ToString();
    result.HandleOtherRange(*frontiers.smallest, *frontiers.largest);
  }

  auto files = regular_db_->GetLiveFilesMetaData();

  std::ranges::sort(input_names);
  for (const auto& file : files) {
    if (std::ranges::binary_search(input_names, file.name_id)) {
      continue;
    }
    if (!file.smallest.user_frontier) {
      // This should not happen, so disable repacking and delete marker cleanup for safety.
      LOG(DFATAL) << "Other file without frontier: " << file.ToString();
      result.HandleOtherRange(HybridTime::kMin, HybridTime::kMax);
      continue;
    }
    VLOG_WITH_PREFIX_AND_FUNC(4)
        << file.name_id << " frontiers: " << file.smallest.user_frontier->ToString()
        << "-" << file.largest.user_frontier->ToString();
    result.HandleOtherRange(*file.smallest.user_frontier, *file.largest.user_frontier);
  }

  VLOG_WITH_PREFIX_AND_FUNC(3) << "Result: " << result.ToString();
  return result;
}

Status Tablet::ProcessAutoFlagsConfigOperation(const AutoFlagsConfigPB& config) {
  if (!is_sys_catalog()) {
    LOG_WITH_PREFIX_AND_FUNC(DFATAL) << "AutoFlags config change ignored on non-sys_catalog tablet";
    return Status::OK();
  }

  if (!auto_flags_manager_) {
    LOG_WITH_PREFIX_AND_FUNC(DFATAL) << "AutoFlags manager not found";
    return STATUS(InternalError, "AutoFlags manager not found");
  }

  return auto_flags_manager_->ProcessAutoFlagsConfigOperation(config);
}

Status PopulateLockInfoFromIntent(
    Slice key, Slice val, const TableInfoProvider& table_info_provider,
    const std::map<TransactionId, SubtxnSet>& aborted_subtxn_info,
    TransactionLockInfoManager* lock_info_manager, uint32_t max_txn_locks) {
  auto parsed_intent = VERIFY_RESULT(dockv::ParseIntentKey(key, val));
  auto decoded_value = VERIFY_RESULT(dockv::DecodeIntentValue(
      val, nullptr /* verify_transaction_id_slice */, HasStrong(parsed_intent.types)));

  if (!aborted_subtxn_info.empty()) {
    auto aborted_subtxn_set_it = aborted_subtxn_info.find(decoded_value.transaction_id);
    RSTATUS_DCHECK(
        aborted_subtxn_set_it != aborted_subtxn_info.end(), IllegalState,
        "Processing intent for unexpected transaction");
    if (aborted_subtxn_set_it->second.Test(decoded_value.subtransaction_id)) {
      return Status::OK();
    }
  }

  auto& lock_entry = *lock_info_manager->GetOrAddTransactionLockInfo(decoded_value.transaction_id);
  if (max_txn_locks && static_cast<uint32_t>(lock_entry.granted_locks().size()) >= max_txn_locks) {
    lock_entry.set_has_additional_granted_locks(true);
    return Status::OK();
  }
  return docdb::PopulateLockInfoFromParsedIntent(
      parsed_intent, decoded_value, table_info_provider, lock_entry.add_granted_locks());
}

Status Tablet::GetLockStatus(const std::map<TransactionId, SubtxnSet>& transactions,
                             TabletLockInfoPB* tablet_lock_info,
                             uint64_t max_single_shard_waiter_start_time_us,
                             uint32_t max_txn_locks_per_tablet) const {
  if (metadata_->table_type() != PGSQL_TABLE_TYPE &&
      metadata_->table_name() != std::string(tserver::kPgAdvisoryLocksTableName)) {
    return STATUS_FORMAT(
        InvalidArgument,
        "Cannot get lock status for non-YSQL table and non-advisory lock table $0",
        metadata_->table_id());
  }
  if (!metadata_->colocated()) {
    // For colocated table, we don't populate table_id field of TabletLockInfoPB message. Instead,
    // it is populated in LockInfoPB by downstream code.
    auto pg_table_id = metadata_->primary_table_info()->pg_table_id.empty() ?
        metadata_->table_id() : metadata_->primary_table_info()->pg_table_id;
    tablet_lock_info->set_pg_table_id(pg_table_id);
  }
  tablet_lock_info->set_tablet_id(tablet_id());

  auto pending_op = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(pending_op);

  if (!intents_db_) {
    return Status::OK();
  }

  TransactionLockInfoManager lock_info_manager(tablet_lock_info);
  rocksdb::ReadOptions read_options;
  read_options.fill_cache = false;
  auto intent_iter = std::unique_ptr<rocksdb::Iterator>(intents_db_->NewIterator(read_options));
  intent_iter->SeekToFirst();
  // It could happen that the tablet gets a lock status request with the transactions field unset,
  // but max_single_shard_waiter_start_time_us set. If so, the response shouldn't be populated with
  // all active intents.
  if (transactions.empty() && max_single_shard_waiter_start_time_us == 0) {
    intent_iter->Seek(key_bounds_.lower);
    while (intent_iter->Valid() &&
           (key_bounds_.upper.empty() || intent_iter->key().compare(key_bounds_.upper) < 0)) {
      auto key = intent_iter->key();
      if (key[0] == KeyEntryTypeAsChar::kTransactionId) {
        static const std::array<char, 1> kAfterTransactionId{
            KeyEntryTypeAsChar::kTransactionId + 1};
        static const Slice kAfterTxnRegion(kAfterTransactionId);
        intent_iter->Seek(kAfterTxnRegion);
        continue;
      }

      RETURN_NOT_OK(PopulateLockInfoFromIntent(
          key, intent_iter->value(), *this, transactions, &lock_info_manager,
          max_txn_locks_per_tablet));

      intent_iter->Next();
    }

    RETURN_NOT_OK(intent_iter->status());
  } else {
    // While fetching intents of transactions below, we assume that the 'transactions' map is sorted
    // following the encoded string notation order of TransactionId. This assumption helps us avoid
    // repeated SeekToFirst calls on the rocksdb iterator so we can fetch relevant intents in one
    // forward pass.
    DCHECK(std::is_sorted(
        transactions.begin(), transactions.end(), IsSortedAscendingEncoded));

    std::vector<dockv::KeyBytes> txn_intent_keys;
    static constexpr size_t kReverseKeySize = 1 + sizeof(TransactionId);
    char reverse_key_data[kReverseKeySize];
    reverse_key_data[0] = KeyEntryTypeAsChar::kTransactionId;
    for (auto& txn : transactions) {
      auto& txn_id = txn.first;
      memcpy(&reverse_key_data[1], txn_id.data(), sizeof(TransactionId));
      auto reverse_key = Slice(reverse_key_data, kReverseKeySize);
      intent_iter->Seek(reverse_key);

      // Skip the transaction metadata entry.
      if (intent_iter->Valid() && intent_iter->key().compare(reverse_key) == 0) {
        intent_iter->Next();
      }

      // Scan the transaction's corresponding reverse index section.
      uint32_t txn_intents_count = 0;
      while (intent_iter->Valid() && intent_iter->key().compare_prefix(reverse_key) == 0 &&
             (!max_txn_locks_per_tablet || txn_intents_count <= max_txn_locks_per_tablet)) {
        DCHECK_EQ(intent_iter->key()[0], KeyEntryTypeAsChar::kTransactionId);

        // The delete list record of a batch holds vector ids, not an intent key.
        if (dockv::IsVectorIndexRecord(intent_iter->value())) {
          intent_iter->Next();
          continue;
        }

        // We should only consider intents whose value is within the tablet's key bounds.
        // Else, we would observe duplicate results in case of tablet split.
        if (key_bounds_.IsWithinBounds(intent_iter->value())) {
          txn_intent_keys.emplace_back(intent_iter->value());
          ++txn_intents_count;
        }
        intent_iter->Next();
      }
      RETURN_NOT_OK(intent_iter->status());
    }

    std::sort(txn_intent_keys.begin(), txn_intent_keys.end());
    intent_iter->SeekToFirst();
    RETURN_NOT_OK(intent_iter->status());
    DEBUG_ONLY_TEST_SYNC_POINT("Tablet::GetLockStatus:1");
    DEBUG_ONLY_TEST_SYNC_POINT("Tablet::GetLockStatus:2");
    for (const auto& intent_key : txn_intent_keys) {
      intent_iter->Seek(intent_key);
      RETURN_NOT_OK(intent_iter->status());
      // Since records could get added/tombstoned after we formed 'txn_intent_keys', ensure that
      // we are operating on the previously seen provisional record. If the record has been
      // tombstoned, move on to the next record of interest.
      if (intent_iter->Valid() && intent_iter->key() == intent_key) {
        RETURN_NOT_OK(PopulateLockInfoFromIntent(
            intent_iter->key(), intent_iter->value(), *this, transactions, &lock_info_manager,
            max_txn_locks_per_tablet));
      }
    }
  }

  const auto* wait_queue = transaction_participant()->wait_queue();
  if (wait_queue) {
    RETURN_NOT_OK(wait_queue->GetLockStatus(
        transactions, max_single_shard_waiter_start_time_us, *this, &lock_info_manager,
        max_txn_locks_per_tablet));
  }

  return Status::OK();
}

Status Tablet::ProcessPgsqlGetTableKeyRangesRequest(
      const PgsqlReadRequestMsg& req, PgsqlReadRequestResult* result) const {
  const auto& get_key_ranges_req = req.get_tablet_key_ranges_request();
  result->num_rows_read = 0;
  bool has_reached_end = false;
  Status key_error;
  auto status = GetTabletKeyRanges(
      get_key_ranges_req.lower_bound_key(), get_key_ranges_req.upper_bound_key(), req.limit(),
      get_key_ranges_req.range_size_bytes(),
      req.is_forward_scan() ? Direction::kForward : Direction::kBackward,
      get_key_ranges_req.max_key_length(),
      [result, &has_reached_end, &key_error](Slice key) {
        if (has_reached_end && key_error.ok()) {
          key_error = STATUS_FORMAT(
              InternalError, "Got key after reaching boundary: $0", key.ToDebugHexString());
          YB_LOG_EVERY_N_SECS(DFATAL, 60) << key_error;
        }
        pggate::WriteBinaryColumn(key, result->rows_data);
        ++result->num_rows_read;
        has_reached_end |= key.empty();
      }, req.table_id());
  if (status.ok() && !key_error.ok()) {
    status = key_error;
  }
  if (!status.ok()) {
    result->response->set_status(PgsqlResponsePB::PGSQL_STATUS_RUNTIME_ERROR);
    StatusToPB(status, result->response->add_error_status());
    return Status::OK();
  }

  if ((!req.has_limit() || result->num_rows_read < req.limit()) && !has_reached_end) {
    auto* paging_state = result->response->mutable_paging_state();
    paging_state->dup_next_partition_key(
        req.is_forward_scan() ? metadata_->partition()->partition_key_end()
                              : metadata_->partition()->partition_key_start());
    if (req.has_paging_state()) {
      paging_state->set_total_num_rows_read(
          req.paging_state().total_num_rows_read() + result->num_rows_read);
    }
  }

  result->response->set_status(PgsqlResponsePB::PGSQL_STATUS_OK);
  return Status::OK();
}

Result<TableInfoPtr> Tablet::GetTableInfo(ColocationId colocation_id) const {
  return metadata_->GetTableInfo(colocation_id);
}

namespace {

// Skips `num_keys_to_skip` keys using `skip_key_func` until `no_more_keys_func` return true.
// Stops at first key that satisfies `no_more_keys_func`.
// Can skip more keys if `has_key_changed_func` returns false.
template<typename NoMoreKeysFunc, typename SkipKeyFunc, typename HasKeyChangedFunc>
bool SkipKeys(
    const size_t num_keys_to_skip, NoMoreKeysFunc no_more_keys_func,
    SkipKeyFunc skip_key_func, HasKeyChangedFunc has_key_changed_func) {
  bool no_more_keys = no_more_keys_func();
  for (size_t i = 0; i < num_keys_to_skip && !no_more_keys; ++i) {
    skip_key_func();
    no_more_keys = no_more_keys_func();
  }
  while (!has_key_changed_func() && !no_more_keys) {
    skip_key_func();
    no_more_keys = no_more_keys_func();
  }
  return no_more_keys;
}

std::string IncrementedCopy(Slice key) {
  std::string key_str = key.ToBuffer();
  key = Slice(key_str);
  uint8_t* p = key.mutable_data() + key.size() - 1;
  while (p >= key.data()) {
    if (++(*p) != 0) {
      // No overflow - return.
      return key_str;
    }
    --p;
    // Overflow - try to increment previous byte.
  }
  // The whole key was 0xFF..FF, return max possible key (empty key).
  return "";
}

} // namespace

Status Tablet::AbortActiveTransactions(
    CoarseTimePoint deadline, std::optional<TransactionId>&& exclude_txn_id) const {
  if (transaction_participant() == nullptr) {
    return Status::OK();
  }
  HybridTime max_cutoff = HybridTime::kMax;
  LOG(INFO) << "Aborting transactions that started prior to " << max_cutoff << " for tablet id "
            << tablet_id();
  // This codepath is generally called during tablet deletion and during initdb.
  // We want to abort all active transactions (except the one requested to be excluded), regardless
  // of whether they are using table locks or not.
  return transaction_participant()->StopActiveTxnsPriorTo(
      OnlyAbortTxnsNotUsingTableLocks::kFalse, max_cutoff, deadline,
      exclude_txn_id.has_value() ? &*exclude_txn_id : nullptr);
}

Status Tablet::GetTabletKeyRanges(
    const Slice lower_bound_key, const Slice upper_bound_key, const uint64_t max_num_ranges,
    const uint64_t range_size_bytes, const Direction direction, const uint32_t max_key_length,
    WriteBuffer* keys_buffer, TableIdView colocated_table_id) const {
  if (table_type_ != PGSQL_TABLE_TYPE) {
    return STATUS_FORMAT(
        NotSupported, "GetTabletKeyRanges is only supported for YSQL, tablet_id: $0", tablet_id());
  }
  if (!metadata_->partition_schema()->IsRangePartitioning()) {
    return STATUS_FORMAT(
        NotSupported,
        "GetTabletKeyRanges is only supported for range-sharded tables, tablet_id: $0",
        tablet_id());
  }
  return GetTabletKeyRanges(
      lower_bound_key, upper_bound_key, max_num_ranges, range_size_bytes, direction, max_key_length,
      [&keys_buffer](Slice key) {
        pggate::WriteBinaryColumn(key, keys_buffer);
      }, colocated_table_id);
}

namespace {

YB_DEFINE_ENUM(RetrieveFullDocKeyResult, (kFound)(kSkipDataBlock)(kReachedEnd));

template<Direction direction>
const rocksdb::KeyValueEntry& MoveIterator(rocksdb::Iterator*);
template<>
const rocksdb::KeyValueEntry& MoveIterator<Direction::kForward>(rocksdb::Iterator* iter) {
  return iter->Next();
}
template<>
const rocksdb::KeyValueEntry& MoveIterator<Direction::kBackward>(rocksdb::Iterator* iter) {
  return iter->Prev();
}

// Retrieves from the data block full doc key pointed by index_iter.
// If its length less or equal to max_key_length and key is less than end_bound,
// pushes the key to the callback, updates last_key and returns kFound.
// Otherwise, returns kSkipDataBlock or kReachedEnd if we've reached end_bound.
template<Direction direction, typename Callback>
Result<RetrieveFullDocKeyResult> RetrieveFullDocKey(
    const std::string& log_prefix, rocksdb::Iterator* index_iter, rocksdb::Iterator* data_iter,
    std::string* last_key, const uint32_t max_key_length, const Slice end_bound,
    Callback callback) {
  if (!index_iter->Valid()) {
    return RetrieveFullDocKeyResult::kReachedEnd;
  }
  auto data_entry = data_iter->Seek(index_iter->key());
  RSTATUS_DCHECK(
      data_entry.Valid(), InternalError,
      Format(
          "Invalid data iterator after seeking to key from SST index: $0",
          index_iter->KeyDebugHexString()));

  for (; data_entry.Valid(); data_entry = MoveIterator<direction>(data_iter)) {
    VLOG_WITH_FUNC(2) << log_prefix << "data_entry.key: " << data_entry.key.ToDebugHexString();
    if (direction == Direction::kBackward && !end_bound.empty() && data_entry.key < end_bound) {
      // The doc key prefix of data_entry.key is also below end_bound, so nothing left to return.
      // RocksDB records of the doc key equal to end_bound sort above it (they have a hybrid time
      // suffix) and are excluded by the decoded key check below.
      return RetrieveFullDocKeyResult::kReachedEnd;
    }
    // Use encoded doc key to avoid breaking data related to the same row into halves.
    const auto doc_key_size_result =
        dockv::DocKey::EncodedSize(data_entry.key, dockv::DocKeyPart::kWholeDocKey);

    if (!doc_key_size_result.ok()) {
      YB_LOG_EVERY_N_SECS(WARNING, 60)
          << "Failed to get encoded size of key: " << data_entry.key.ToDebugHexString() << "."
          << doc_key_size_result.status();
      continue;
    }
    if (doc_key_size_result.get() > max_key_length) {
      // Skip keys longer than max_key_length. Also skip the whole block for efficiency.
      return RetrieveFullDocKeyResult::kSkipDataBlock;
    }
    const auto key = data_entry.key.Prefix(doc_key_size_result.get());

    switch (direction) {
      case Direction::kBackward:
        if (!end_bound.empty() && key <= end_bound) {
          return RetrieveFullDocKeyResult::kReachedEnd;
        }
        if (!last_key->empty() && key >= *last_key) {
          // Skips keys larger than or equal to last_key.
          continue;
        }
        break;
      case Direction::kForward:
        if (!end_bound.empty() && key >= end_bound) {
          return RetrieveFullDocKeyResult::kReachedEnd;
        }
        if (key == *last_key) {
          // Skips keys equal to last_key. Also skip the whole block for efficiency.
          return RetrieveFullDocKeyResult::kSkipDataBlock;
        }
        break;
    }

    VLOG_WITH_FUNC(2) << log_prefix << "key: " << key.ToDebugHexString();
    callback(key);
    *last_key = key.ToBuffer();
    return RetrieveFullDocKeyResult::kFound;
  }
  return RetrieveFullDocKeyResult::kReachedEnd;
}

template <
    Direction direction, typename NoMoreKeysFunc, typename SkipKeyFunc, typename HasKeyChangedFunc,
    typename Callback>
Status DoGetTabletKeyRanges(
    const std::string& log_prefix, rocksdb::Iterator* index_iter, rocksdb::Iterator* data_iter,
    std::string* last_key, NoMoreKeysFunc no_more_keys_func, SkipKeyFunc skip_key_func,
    HasKeyChangedFunc has_key_changed_func, const uint64_t max_num_ranges,
    uint64_t num_blocks_to_skip, const uint64_t num_blocks_to_skip_after_first,
    const uint32_t max_key_length, const bool use_empty_as_last_key, const Slice end_bound,
    Callback callback) {
  uint64_t num_keys = 1;

  while (num_keys <= max_num_ranges) {
    const auto no_more_keys = SkipKeys(
        num_blocks_to_skip, no_more_keys_func, skip_key_func, has_key_changed_func);
    num_blocks_to_skip = num_blocks_to_skip_after_first;

    VLOG_WITH_FUNC(2) << log_prefix << "last_key: " << Slice(*last_key).ToDebugHexString()
                      << ", index_iter: " << index_iter->KeyDebugHexString()
                      << ", no_more_keys: " << no_more_keys
                      << ", num_keys: " << num_keys;

    if (no_more_keys) {
      Slice key = use_empty_as_last_key ? Slice() : end_bound;
      VLOG_WITH_FUNC(2) << log_prefix << "key: " << key.ToDebugHexString();
      callback(key);
      break;
    }

    for (;;) {
      auto retrieve_full_doc_key_result = VERIFY_RESULT(RetrieveFullDocKey<direction>(
          log_prefix, index_iter, data_iter, last_key, max_key_length, end_bound,
          callback));
      VLOG_WITH_FUNC(2) << log_prefix << "retrieve_full_doc_key_result: "
                        << AsString(retrieve_full_doc_key_result);
      bool handled = false;
      switch (retrieve_full_doc_key_result) {
        case RetrieveFullDocKeyResult::kFound:
          ++num_keys;
          handled = true;
          break;
        case RetrieveFullDocKeyResult::kSkipDataBlock:
          MoveIterator<direction>(index_iter);
          continue;
        case RetrieveFullDocKeyResult::kReachedEnd:
          handled = true;
          break;
      }
      if (!handled) {
        FATAL_INVALID_ENUM_VALUE(RetrieveFullDocKeyResult, retrieve_full_doc_key_result);
      }

      break;
    }
  }
  return Status::OK();
}

// Not able to use typename Callback as template parameter because partial function template
// specification is not allowed.
template <Direction direction>
Status DoGetTabletKeyRanges(
    const std::string& log_prefix, rocksdb::Iterator* index_iter, rocksdb::Iterator* data_iter,
    Slice lower_bound_key, Slice upper_bound_key, const uint64_t max_num_ranges,
    const uint64_t num_blocks_to_skip, const uint32_t max_key_length,
    std::function<void(Slice key)> callback, const bool use_empty_as_last_key);

template<>
Status DoGetTabletKeyRanges<Direction::kForward>(
    const std::string& log_prefix, rocksdb::Iterator* index_iter, rocksdb::Iterator* data_iter,
    Slice lower_bound_key, Slice upper_bound_key, const uint64_t max_num_ranges,
    const uint64_t num_blocks_to_skip, const uint32_t max_key_length,
    std::function<void(Slice key)> callback, const bool use_empty_as_last_key) {
  if (lower_bound_key.empty()) {
    index_iter->SeekToFirst();
  } else {
    index_iter->Seek(lower_bound_key);
    if (index_iter->Valid() && index_iter->key() == lower_bound_key) {
      // Index iterator points to data block with keys <= lower_bound_key, skip it.
      index_iter->Next();
    }
  }
  VLOG_WITH_FUNC(2) << log_prefix << "index_iter: " << index_iter->KeyDebugHexString();

  // First index key is the last key in first data block, so we treat it as we've already
  // skipped one data block.
  const auto treat_first_block_as_skipped = index_iter->Valid();

  std::string last_key = lower_bound_key.ToBuffer();

  auto has_iter_key_changed_func = [&index_iter, &last_key]() {
    if (!index_iter->Valid()) {
      return true;
    }
    return index_iter->key() > last_key;
  };

  auto no_more_keys_func = [&index_iter, upper_bound_key]() {
    return !index_iter->Valid() ||
           (!upper_bound_key.empty() && index_iter->key().GreaterOrEqual(upper_bound_key));
  };

  auto skip_key_func = [&index_iter]() { index_iter->Next(); };

  return DoGetTabletKeyRanges<Direction::kForward>(
      log_prefix, index_iter, data_iter, &last_key, no_more_keys_func, skip_key_func,
      has_iter_key_changed_func, max_num_ranges, num_blocks_to_skip - treat_first_block_as_skipped,
      num_blocks_to_skip, max_key_length, use_empty_as_last_key, upper_bound_key,
      std::move(callback));
}

template<>
Status DoGetTabletKeyRanges<Direction::kBackward>(
    const std::string& log_prefix, rocksdb::Iterator* index_iter, rocksdb::Iterator* data_iter,
    Slice lower_bound_key, Slice upper_bound_key, const uint64_t max_num_ranges,
    const uint64_t num_blocks_to_skip, const uint32_t max_key_length,
    std::function<void(Slice key)> callback, const bool use_empty_as_last_key) {
  if (upper_bound_key.empty()) {
    index_iter->SeekToLast();
  } else {
    index_iter->Seek(upper_bound_key);
    if (!index_iter->Valid()) {
      index_iter->SeekToLast();
    }
  }

  VLOG_WITH_FUNC(2) << log_prefix << "index_iter: " << index_iter->KeyDebugHexString();

  std::string last_key = upper_bound_key.ToBuffer();

  auto has_iter_key_changed_func = [&index_iter, &last_key]() {
    if (!index_iter->Valid()) {
      return true;
    }
    return (last_key.empty() && !index_iter->key().empty()) || index_iter->key() < last_key;
  };

  auto no_more_keys_func = [&index_iter, lower_bound_key]() {
    return !index_iter->Valid() || lower_bound_key.GreaterOrEqual(index_iter->key());
  };

  auto skip_key_func = [&index_iter]() { index_iter->Prev(); };

  return DoGetTabletKeyRanges<Direction::kBackward>(
      log_prefix, index_iter, data_iter, &last_key, no_more_keys_func, skip_key_func,
      has_iter_key_changed_func, max_num_ranges, num_blocks_to_skip, num_blocks_to_skip,
      max_key_length, use_empty_as_last_key, lower_bound_key, std::move(callback));
}

} // namespace

Status Tablet::GetTabletKeyRanges(
    Slice lower_bound_key, Slice upper_bound_key, uint64_t max_num_ranges,
    const uint64_t range_size_bytes, const Direction direction, uint32_t max_key_length,
    std::function<void(Slice key)> callback, TableIdView colocated_table_id) const {
  VLOG_WITH_PREFIX_AND_FUNC(2) << "lower_bound_key: " << lower_bound_key.ToDebugHexString()
                               << " upper_bound_key: " << upper_bound_key.ToDebugHexString()
                               << " max_num_ranges: " << max_num_ranges
                               << " range_size_bytes: " << range_size_bytes
                               << " max_key_length: " << max_key_length
                               << " direction: " << AsString(direction);
  if (max_num_ranges == 0) {
    max_num_ranges = std::numeric_limits<decltype(max_num_ranges)>::max();
  }
  if (max_key_length == 0) {
    max_key_length = std::numeric_limits<decltype(max_key_length)>::max();
  }

  auto pending_op = CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(pending_op);

  std::string encoded_partition_key_start;
  std::string encoded_partition_key_end;
  Slice partition_lower_bound_key;
  Slice partition_upper_bound_key;

  const bool is_colocated = metadata()->colocated();
  if (is_colocated) {
    const auto table_info = VERIFY_RESULT(metadata_->GetTableInfo(colocated_table_id));
    const auto table_key_prefix = table_info->doc_read_context->table_key_prefix();
    partition_lower_bound_key = table_key_prefix;
    encoded_partition_key_end = IncrementedCopy(table_key_prefix);
    partition_upper_bound_key = encoded_partition_key_end;
  } else {
    const auto partition_schema = metadata_->partition_schema();
    const auto partition = metadata_->partition();
    encoded_partition_key_start =
        VERIFY_RESULT(partition_schema->GetEncodedPartitionKey(partition->partition_key_start()));
    encoded_partition_key_end =
        VERIFY_RESULT(partition_schema->GetEncodedPartitionKey(partition->partition_key_end()));
    partition_lower_bound_key = encoded_partition_key_start;
    partition_upper_bound_key = encoded_partition_key_end;
  }

  VLOG_WITH_PREFIX_AND_FUNC(2) << "partition_lower_bound_key: "
                               << Slice(partition_lower_bound_key).ToDebugHexString()
                               << " partition_upper_bound_key: "
                               << Slice(partition_upper_bound_key).ToDebugHexString();

  // Whether it make sense to continue fetching ranges for the caller if we reach end/start of
  // tablet(table) or upper/lower bound (depending on whether is_forward is true/false).
  std::optional<bool> use_empty_as_last_key;

  if (partition_lower_bound_key <= lower_bound_key) {
    if (direction == Direction::kBackward) {
      // Reaching lower bound means we can't have more keys in next tablet.
      use_empty_as_last_key = true;
    }
  } else {
    lower_bound_key = partition_lower_bound_key;
    if (direction == Direction::kBackward) {
      // Partition lower bound is higher than lower_bound_key, we can have more keys in the next (in
      // reverse order) tablet (unless colocated).
      use_empty_as_last_key = is_colocated;
    }
  }

  if (partition_upper_bound_key.empty() ||
      (!upper_bound_key.empty() && upper_bound_key <= partition_upper_bound_key)) {
    if (direction == Direction::kForward) {
      // Reaching upper bound means we can't have more keys in next tablet.
      use_empty_as_last_key = true;
    }
  } else {
    upper_bound_key = partition_upper_bound_key;
    if (direction == Direction::kForward) {
      // Partition upper bound is less than upper_bound_key, we can have more keys in the next
      // tablet (unless colocated).
      use_empty_as_last_key = is_colocated;
    }
  }

  RSTATUS_DCHECK(
      use_empty_as_last_key.has_value(), InternalError, "use_empty_as_last_key is not set");

  // Regular DB metadata records (see IsRegularDBMetaKeyType) sort before all user table rows and
  // are not valid doc keys, so start from the minimum possible table row key instead.
  const Slice table_rows_start(&dockv::kMinRegularDbTableRowFirstByte, 1);
  if (lower_bound_key < table_rows_start) {
    lower_bound_key = table_rows_start;
  }

  VLOG_WITH_PREFIX_AND_FUNC(2) << "lower_bound_key: " << lower_bound_key.ToDebugHexString()
                               << " upper_bound_key: " << upper_bound_key.ToDebugHexString()
                               << " use_empty_as_last_key: " << *use_empty_as_last_key;

  const auto num_blocks_to_skip = std::max<size_t>(range_size_bytes / FLAGS_db_block_size_bytes, 1);

  rocksdb::ReadOptions read_options;
  // An index block contains one entry per data block, where the key is a string >= last key in that
  // data block and < the first key in the successive data block. The value is the BlockHandle
  // (file offset and length) for the data block.
  // So, we need to skip last key in each SST index because there are no data keys after the last
  // index key.
  auto index_iter = regular_db_->NewIndexIterator(read_options, rocksdb::SkipLastEntry::kTrue);

  // TODO(get_table_key_ranges): consider reusing index_iter and BlockHandle to avoid double SST
  // index seek.
  auto data_iter = std::unique_ptr<rocksdb::Iterator>(regular_db_->NewIterator(read_options));

  // TODO(get_table_key_ranges): As of 2023-09 we get full encoded doc keys and skip keys longer
  // than max_key_length. Consider reworking that to allow using key prefixes as lower/upper bound
  // for scan, currently it is not accepted by QLRocksDBStorage::GetIterator.
  switch (direction) {
    case Direction::kForward:
        return DoGetTabletKeyRanges<Direction::kForward>(
            LogPrefix(), index_iter.get(), data_iter.get(), lower_bound_key, upper_bound_key,
            max_num_ranges, num_blocks_to_skip, max_key_length, std::move(callback),
            *use_empty_as_last_key);
    case Direction::kBackward:
      return DoGetTabletKeyRanges<Direction::kBackward>(
          LogPrefix(), index_iter.get(), data_iter.get(), lower_bound_key, upper_bound_key,
          max_num_ranges, num_blocks_to_skip, max_key_length, std::move(callback),
          *use_empty_as_last_key);
  }
  FATAL_INVALID_ENUM_VALUE(Direction, direction);
}

docdb::HistoryCutoff Tablet::AllowedHistoryCutoff() {
  // MVCC operations this replica has not applied yet are above its safe time, and some read the
  // history at their hybrid time, e.g. a vector index backfill (ChangeMetadataRequestPB::use_mvcc).
  // Read before the caps below: an operation applied before this read already registered what they
  // check, e.g. its vector index, and one applied after it is above this safe time.
  // SafeTimeForFollower returns at once for min_allowed kMin.
  auto safe_time = mvcc_.SafeTimeForFollower(HybridTime::kMin, CoarseTimePoint::max());
  docdb::HistoryCutoff result = {
    .cotables_cutoff_ht = HybridTime::kInvalid,
    .primary_cutoff_ht = HybridTime::kMax,
  };
  if (allowed_history_cutoff_provider_) {
    result.MakeAtMost(allowed_history_cutoff_provider_(metadata_.get()));
  }
  result.primary_cutoff_ht.MakeAtMost(snapshots_->AllowedHistoryCutoff());
  result.primary_cutoff_ht.MakeAtMost(vector_indexes_->AllowedHistoryCutoff());
  if (!safe_time.ok()) {
    YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 10)
        << "Failed to get safe time, not moving history cutoff: " << safe_time.status();
  }
  auto safe_time_cap = safe_time.ok() ? *safe_time : HybridTime::kMin;
  result.primary_cutoff_ht.MakeAtMost(safe_time_cap);
  // An invalid cotables cutoff means that the tablet has none, and MakeAtMost would set one.
  if (result.cotables_cutoff_ht) {
    result.cotables_cutoff_ht.MakeAtMost(safe_time_cap);
  }
  return result;
}

void Tablet::SetCompactFlushRateLimitBytesPerSec(int64_t bytes_per_sec) {
  for (auto* db : { regular_db_.get(), intents_db_.get() }) {
    if (!db || !db->GetDBOptions().rate_limiter) {
      continue;
    }

    std::string log_prefix = Format(
        "Rate limiter ($0): set bytes_per_second ",
        db == regular_db_.get() ? "regular db" : "intents db");
    auto ret = db->GetDBOptions().rate_limiter->SetBytesPerSecond(bytes_per_sec);
    if (ret.ok()) {
      LOG_WITH_PREFIX(INFO) << log_prefix << "to " << bytes_per_sec;
    } else {
      LOG_WITH_PREFIX(WARNING) << log_prefix << "failed: " << ret.status();
    }
  }
}

void Tablet::SetAllowCompactionFailures(
    rocksdb::AllowCompactionFailures allow_compaction_failures) {
  {
    std::lock_guard lock(mutable_tablet_options_mutex_);
    mutable_tablet_options_.allow_compaction_failures = allow_compaction_failures;
  }
  auto scoped_op = CreateScopedRWOperationBlockingRocksDbShutdownStart();
  for (auto* db : {regular_db(), intents_db()}) {
    if (!db) {
      continue;
    }
    db->SetAllowCompactionFailures(allow_compaction_failures);
  }
}

Status Tablet::GetSafeTimeReadOperationData(
    const ReadHybridTime& read_hybrid_time, CoarseTimePoint deadline,
    docdb::ReadOperationData& read_operation_data) const {
  read_operation_data = {
      .deadline = deadline,
      .read_time = read_hybrid_time
          ? read_hybrid_time
          : ReadHybridTime::SingleTime(VERIFY_RESULT(SafeTime(RequireLease::kFalse))),
  };
  return Status::OK();
}

// ------------------------------------------------------------------------------------------------

Result<google::protobuf::RepeatedPtrField<tablet::FilePB>> ListFiles(const std::string& dir) {
  std::vector<std::string> files;
  auto env = Env::Default();
  auto status = env->GetChildren(dir, ExcludeDots::kTrue, &files);
  if (!status.ok()) {
    return STATUS_FORMAT(IllegalState, "Unable to get files in dir $0: $1", dir, status.ToString());
  }

  google::protobuf::RepeatedPtrField<tablet::FilePB> result;
  result.Reserve(narrow_cast<int>(files.size()));
  for (const auto& file : files) {
    auto full_path = JoinPathSegments(dir, file);
    if (VERIFY_RESULT(env->IsDirectory(full_path))) {
      auto sub_files = VERIFY_RESULT(ListFiles(full_path));
      for (auto& subfile : sub_files) {
        subfile.set_name(JoinPathSegments(file, subfile.name()));
        *result.Add() = std::move(subfile);
      }
      continue;
    }
    auto file_pb = result.Add();
    file_pb->set_name(file);
    file_pb->set_size_bytes(VERIFY_RESULT(env->GetFileSize(full_path)));
    file_pb->set_inode(VERIFY_RESULT(env->GetFileINode(full_path)));
  }

  return result;
}

}  // namespace yb::tablet
