// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS
// , WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.
//

#include "yb/docdb/doc_vector_index.h"

#include <boost/algorithm/string.hpp>

#include "yb/ann_methods/hnswlib_wrapper.h"
#include "yb/ann_methods/usearch_wrapper.h"

#include "yb/common/common.pb.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/doc_vector_id.h"

#include "yb/docdb/consensus_frontier.h"
#include "yb/docdb/doc_rowwise_iterator.h"
#include "yb/docdb/docdb_util.h"
#include "yb/docdb/key_bounds.h"
#include "yb/docdb/read_operation_data.h"
#include "yb/docdb/rocksdb_writer.h"

#include "yb/gutil/casts.h"

#include "yb/hnsw/hnsw_block_cache.h"

#include "yb/qlexpr/index.h"

#include "yb/util/decimal.h"
#include "yb/util/endian_util.h"
#include "yb/util/flags.h"
#include "yb/util/path_util.h"
#include "yb/util/result.h"
#include "yb/util/status_format.h"
#include "yb/util/sync_point.h"

#include "yb/vector_index/distance.h"
#include "yb/vector_index/vectorann_util.h"
#include "yb/vector_index/vector_lsm.h"
#include "yb/vector_index/vector_lsm_metadata.h"

METRIC_DEFINE_event_stats(table, vector_index_convert_us,
    "Time to convert list of vector ids to ybctids", yb::MetricUnit::kMicroseconds,
    "Time (microseconds) that operations spent converting list of vector ids to ybctids.");
METRIC_DEFINE_event_stats(table, vector_index_filter_checked,
    "Checked entries during vector index search", yb::MetricUnit::kEntries,
    "Number of entries checked by filter during vector index search.");
METRIC_DEFINE_event_stats(table, vector_index_filter_accepted,
    "Accepted entries during vector index search", yb::MetricUnit::kEntries,
    "Number of entries passed the filter during vector index search.");
METRIC_DEFINE_event_stats(table, vector_index_filter_removed,
    "Removed entries during vector index search", yb::MetricUnit::kEntries,
    "Number of removed entries touched during vector index search.");
METRIC_DEFINE_event_stats(table, vector_index_filter_read_rows,
    "Rows read by the filter during vector index search", yb::MetricUnit::kRows,
    "Number of indexed table rows read to check the entries found during vector index search.");
METRIC_DEFINE_event_stats(table, vector_index_read_data_us,
    "Time to read data for vector index entries", yb::MetricUnit::kMicroseconds,
    "Time (microseconds) that operations spent reading data for found vectors.");
METRIC_DEFINE_event_stats(table, vector_index_read_intents_us,
    "Time to read data for vector index intents", yb::MetricUnit::kMicroseconds,
    "Time (microseconds) that operations spent reading vector index intents.");
METRIC_DEFINE_event_stats(table, vector_index_merge_us,
    "Time to merge vector index entries from LSM and intents", yb::MetricUnit::kMicroseconds,
    "Time (microseconds) that operations spent merging vector index entries found in intents and "
    "LSM.");
METRIC_DEFINE_event_stats(table, vector_index_found_intents,
    "Found intents during vector index search", yb::MetricUnit::kEntries,
    "Number of intents found during vector index search.");
METRIC_DEFINE_event_stats(table, vector_index_result_size,
    "Resulting entries of vector index search", yb::MetricUnit::kEntries,
    "Number of entries returned by vector index search.");
METRIC_DEFINE_counter(table, vector_index_backfill_inserted_entries,
    "Backfilled entries of vector index", yb::MetricUnit::kEntries,
    "Number of entries inserted into the vector index during backfill, tracks its progress. "
    "Ineligible vectors, e.g. zero vectors of a cosine index, are not counted.");

DEFINE_RUNTIME_uint64(vector_index_max_extra_tied_results, 1024,
    "Max number of vectors tied in distance with the last vector of a vector index search page "
    "that the page returns past its size. A tie cut by a page may be left out of the search "
    "results. 0 disables returning such vectors.");

DEFINE_test_flag(bool, vector_index_skip_insert, false,
    "Skip inserting vectors into vector indexes, leaving the rows without index entries.");

DEFINE_test_flag(bool, vector_index_corrupt_inserted_vectors, false,
    "Alter the first coordinate of every vector inserted into vector indexes, so the index "
    "stores vectors which differ from the ones in the rows.");

DEFINE_test_flag(bool, vector_index_corrupt_inserted_payloads, false,
    "Append a byte to the ybctid in the payload of every vector inserted into vector indexes, so "
    "the payload references a row which does not exist.");

DEFINE_test_flag(bool, vector_index_skip_payload_write_time, false,
    "Insert vectors without their write times, as the releases before the write time was added to "
    "the payload.");

DEFINE_test_flag(bool, vector_index_skip_reverse_mapping_write, false,
    "Skip writing vector reverse mapping entries and tombstones.");

DEFINE_test_flag(bool, vector_index_duplicate_inserted_vectors, false,
    "Insert every vector into vector indexes twice, into different chunks.");

// An AutoFlag because chunks store normalized vectors in place of the row vectors, which the vector
// index check of an older binary reports as mismatches. Hidden because turning it off brings back
// the NaN distances of #37160 for the vectors inserted after that.
DEFINE_RUNTIME_AUTO_bool(vector_index_normalize_cosine_vectors, kLocalPersisted, false, true,
    "Normalize the vectors of cosine vector indexes and build their new chunks with inner "
    "product. Applies to the indexes opened after it is set.");
TAG_FLAG(vector_index_normalize_cosine_vectors, hidden);

DECLARE_bool(vector_index_dump_stats);
DECLARE_bool(vector_index_skip_filter_check);
DECLARE_bool(TEST_vector_index_insert_ineligible_vectors);

namespace yb::docdb {

namespace {

// Shared by the forced OpId stamps of an open index, DocVectorIndex::ModifyFlushedFrontier, and
// of one that is not open, ForceVectorIndexStorageOpId, so both write the same frontiers.
// Also drops the large apply progress: a restore stamps the op id, and the applies the progress
// describes either finished before the snapshot or are of transactions after the restore point.
void SetChunkOpId(storage::UserFrontiers& frontiers, const OpId& op_id) {
  for (auto* frontier : {&frontiers.Smallest(), &frontiers.Largest()}) {
    auto& consensus_frontier = down_cast<ConsensusFrontier&>(*frontier);
    consensus_frontier.set_op_id(op_id);
    consensus_frontier.ClearLargeApplies();
  }
}

// The frontiers of the chunk without a file that a stamp adds.
ConsensusFrontiers StampChunkFrontiers(const OpId& op_id) {
  ConsensusFrontiers frontiers;
  frontiers.Largest().set_op_id(op_id);
  return frontiers;
}

vector_index::DistanceKind ConvertDistanceKind(PgVectorDistanceType dist_type) {
  switch (dist_type) {
    case PgVectorDistanceType::DIST_L2:
      return vector_index::DistanceKind::kL2Squared;
    case PgVectorDistanceType::DIST_IP:
      return vector_index::DistanceKind::kInnerProduct;
    case PgVectorDistanceType::DIST_COSINE:
      return vector_index::DistanceKind::kCosine;
    case PgVectorDistanceType::INVALID_DIST:
      break;
  }
  FATAL_INVALID_ENUM_VALUE(PgVectorDistanceType, dist_type);
}

vector_index::HNSWOptions ConvertToHnswOptions(
    const PgVectorIdxOptionsPB& options, vector_index::DistanceKind distance_kind) {
  return {
    .dimensions = options.dimensions(),
    .num_neighbors_per_vertex = options.hnsw().m(),
    .num_neighbors_per_vertex_base = options.hnsw().m0(),
    .ef_construction = options.hnsw().ef_construction(),
    .distance_kind = distance_kind,
  };
}

Result<HybridTime> PayloadWriteTime(Slice payload) {
  return VERIFY_RESULT(dockv::DecodeDocVectorIndexPayload(payload)).write_time.hybrid_time();
}

template<vector_index::IndexableVectorType Vector,
         vector_index::ValidDistanceResultType DistanceResult>
Result<vector_index::VectorIndexTraitsPtr<Vector, DistanceResult>> HnswTraits(
    const hnsw::BlockCachePtr& block_cache, const PgVectorIdxOptionsPB& options,
    vector_index::DistanceKind distance_kind, const MemTrackerPtr& mem_tracker) {
  auto hnsw_options = ConvertToHnswOptions(options, distance_kind);
  auto backend = options.hnsw().backend();
  switch (backend) {
    case HnswBackend::YB_HNSW_USEARCH:
      return ann_methods::CreateUsearchIndexTraits<Vector, DistanceResult>(
          block_cache, hnsw_options, mem_tracker);
    case HnswBackend::YB_HNSW_HNSWLIB: {
      vector_index::VectorTenantExtractor tenant_extractor;
      if (options.tenant_hash_group_and_range_components()) {
        tenant_extractor = [](Slice payload) -> Result<Slice> {
          return VERIFY_RESULT(dockv::DecodeDocVectorIndexPayload(payload)).tenant;
        };
      }
      return ann_methods::CreateHnswlibIndexTraits<Vector, DistanceResult>(
          block_cache, hnsw_options, mem_tracker, std::move(tenant_extractor));
    }
    case HnswBackend::DEPRECATED_USEARCH: [[fallthrough]];
    case HnswBackend::DEPRECATED_HNSWLIB:
      break;
  }
  return STATUS_FORMAT(
      NotSupported,
      "Vector index backend $0 is no longer supported. Roll back to the previous release and drop "
      "the index before upgrading",
      HnswBackend_Name(backend));
}

template<vector_index::IndexableVectorType Vector,
         vector_index::ValidDistanceResultType DistanceResult>
auto GetVectorLSMTraits(
    const hnsw::BlockCachePtr& block_cache, const PgVectorIdxOptionsPB& options,
    vector_index::DistanceKind distance_kind, const MemTrackerPtr& mem_tracker)
    -> Result<vector_index::VectorIndexTraitsPtr<Vector, DistanceResult>> {
  switch (options.idx_type()) {
    case PgVectorIndexType::HNSW:
      return HnswTraits<Vector, DistanceResult>(block_cache, options, distance_kind, mem_tracker);
    case PgVectorIndexType::DEPRECATED_DUMMY: [[fallthrough]];
    case PgVectorIndexType::IVFFLAT: [[fallthrough]];
    case PgVectorIndexType::UNKNOWN_IDX:
      break;
  }
  return STATUS_FORMAT(
        NotSupported, "Vector index $0 is not supported",
        PgVectorIndexType_Name(options.idx_type()));
}

template<vector_index::IndexableVectorType Vector>
Result<Vector> VectorFromYSQL(Slice slice) {
  Slice original_slice = slice;
  size_t size = VERIFY_RESULT((CheckedRead<uint16_t, LittleEndian>(slice)));
  slice.RemovePrefix(2);
  SCHECK_EQ(
      slice.size(), size * sizeof(typename Vector::value_type), Corruption,
      Format("Wrong vector value size, vector: $0", original_slice.ToDebugHexString()));
  Vector result;
  auto* input = slice.data();
  result.reserve(size);
  for (size_t i = 0; i != size; ++i) {
    result.push_back(Load<typename Vector::value_type, LittleEndian>(input));
    input += sizeof(typename Vector::value_type);
  }
  return result;
}

// Inverse of VectorFromYSQL: dimensions, the unused int16 of the pgvector header, coordinates.
template<vector_index::IndexableVectorType Vector>
void VectorToYSQL(const Vector& vector, ValueBuffer* out) {
  using Coordinate = typename Vector::value_type;
  out->clear();
  out->reserve(2 * sizeof(uint16_t) + vector.size() * sizeof(Coordinate));
  char buffer[2 * sizeof(uint16_t)] = {};
  Store<uint16_t, LittleEndian>(buffer, narrow_cast<uint16_t>(vector.size()));
  out->Append(Slice(buffer, sizeof(buffer)));
  // Store takes integers only, so the coordinate goes through the unsigned type of its size,
  // the same one Load returns for it.
  using RawCoordinate = decltype(LoadRaw<Coordinate, LittleEndian>(nullptr));
  for (const auto& coordinate : vector) {
    char coordinate_buffer[sizeof(Coordinate)];
    Store<RawCoordinate, LittleEndian>(coordinate_buffer, bit_cast<RawCoordinate>(coordinate));
    out->Append(Slice(coordinate_buffer, sizeof(coordinate_buffer)));
  }
}

YB_STRONGLY_TYPED_BOOL(SkipZeroVectors);

template<vector_index::IndexableVectorType Vector>
class DocVectorIndexInsertBatchImpl : public DocVectorIndexInsertBatch {
 public:
  using Entries = std::vector<vector_index::VectorLSMInsertEntry<Vector>>;
  // Otherwise std::vector copies the buffered vectors each time entries_ grows.
  static_assert(std::is_nothrow_move_constructible_v<typename Entries::value_type>);

  DocVectorIndexInsertBatchImpl(
      vector_index::StoreVectorPayload store_payload, size_t tenant_components,
      SkipZeroVectors skip_zero_vectors)
      : store_payload_(store_payload), tenant_components_(tenant_components),
        skip_zero_vectors_(skip_zero_vectors) {}

  Status Add(Slice value, Slice ybctid, DocHybridTime write_time) override {
    if (FLAGS_TEST_vector_index_skip_payload_write_time) {
      write_time = DocHybridTime::kInvalid;
    }
    const auto write_ht = write_time.hybrid_time();
    if (write_ht) {
      min_write_time_.MakeAtMost(write_ht);
    } else {
      has_unknown_write_time_ = true;
    }
    if (FLAGS_TEST_vector_index_skip_insert) {
      return Status::OK();
    }

    RSTATUS_DCHECK(!value.empty(), InvalidArgument, "Vector value is not specified");
    RSTATUS_DCHECK(
        !store_payload_ || !ybctid.empty(), InvalidArgument, "Vector ybctid is not specified");

    auto encoded = dockv::EncodedDocVectorValue::FromSlice(value);
    auto vector = VERIFY_RESULT(VectorFromYSQL<Vector>(encoded.data));
    if (FLAGS_TEST_vector_index_corrupt_inserted_vectors && !vector.empty()) {
      vector.front() += 1;
    }
    auto vector_id = VERIFY_RESULT(encoded.DecodeId());
    // Not SquaredLength(vector) != 0: it gives the same answer, but goes through all
    // coordinates, while IsZeroVector usually stops at the first one.
    if (skip_zero_vectors_ && vector_index::IsZeroVector(vector)) {
      return Status::OK();
    }
    ValueBuffer payload;
    if (store_payload_) {
      // Master keeps the tenant components below the components of the table.
      auto tenant_prefix_size = VERIFY_RESULT(
          dockv::DocKey::EncodedHashGroupAndRangeComponentsSizeStrict(ybctid, tenant_components_));
      if (FLAGS_TEST_vector_index_corrupt_inserted_payloads) {
        // Sorts after every key of the row.
        dockv::KeyBytes corrupted_ybctid(ybctid, dockv::KeyEntryTypeAsChar::kMaxByte);
        payload = dockv::DocVectorIndexPayload(
            corrupted_ybctid.AsSlice(), tenant_prefix_size, write_time);
      } else {
        payload = dockv::DocVectorIndexPayload(ybctid, tenant_prefix_size, write_time);
      }
    }
    entries_.push_back(vector_index::VectorLSMInsertEntry<Vector> {
      .vector_id = vector_id,
      .vector = std::move(vector),
      .payload = std::move(payload),
    });
    return Status::OK();
  }

  Entries& entries() {
    return entries_;
  }

  // See VectorLSMInsertContext::min_vector_hybrid_time.
  HybridTime min_write_time() const {
    return has_unknown_write_time_ ? HybridTime::kInvalid : min_write_time_;
  }

 private:
  const vector_index::StoreVectorPayload store_payload_;
  const size_t tenant_components_;
  const SkipZeroVectors skip_zero_vectors_;
  Entries entries_;
  HybridTime min_write_time_;
  bool has_unknown_write_time_ = false;
};

template<vector_index::IndexableVectorType Vector,
         vector_index::ValidDistanceResultType DistanceResult>
class DocVectorIndexViewImpl : public DocVectorIndexView {
 public:
  using VectorIndexPtr = vector_index::VectorIndexIfPtr<Vector, DistanceResult>;

  explicit DocVectorIndexViewImpl(std::vector<VectorIndexPtr> indexes)
      : indexes_(std::move(indexes)) {}

  Status ForEachVector(const DocVectorIndexEntryCallback& callback) const override {
    ValueBuffer buffer;
    for (const auto& index : indexes_) {
      auto it = index->CreateIterator();
      for (; it->Valid(); it->Next()) {
        const auto& entry = it->Entry();
        VectorToYSQL(entry.vector, &buffer);
        RETURN_NOT_OK(callback(DocVectorIndexEntry {
          .vector_id = entry.vector_id,
          .vector = buffer.AsSlice(),
          .payload = entry.payload,
        }));
      }
      RETURN_NOT_OK(it->status());
    }
    return Status::OK();
  }

  size_t NumVectors() const override {
    size_t result = 0;
    for (const auto& index : indexes_) {
      result += index->Size();
    }
    return result;
  }

 private:
  const std::vector<VectorIndexPtr> indexes_;
};

EncodedDistance EncodeDistance(float distance) {
  uint32_t v = bit_cast<uint32_t>(distance);
  if (v >> 31) {
    return ~v;
  } else {
    return v ^ util::kInt32SignBitFlipMask;
  }
}

// Whether the row the payload points to is within the tablet key bounds.
Result<bool> IsPayloadWithinKeyBounds(const KeyBounds& key_bounds, Slice payload) {
  if (!key_bounds.IsInitialized()) {
    return true;
  }
  return key_bounds.IsWithinBounds(VERIFY_RESULT(dockv::DocVectorIndexPayloadYbctid(payload)));
}

class VectorMergeFilter : public vector_index::VectorLSMMergeFilter {
 public:
  // reverse_mapping_reader is null when the index has no reverse mapping, see
  // DocVectorIndex::HasReverseMapping. The vectors written at or below truncate_time, when valid,
  // are dropped, see DocVectorIndexContext::IndexedTableTombstoneTime.
  VectorMergeFilter(
      const std::string& log_prefix, const KeyBounds& key_bounds,
      DocVectorIndexReverseMappingReaderPtr reverse_mapping_reader, DocHybridTime truncate_time)
      : log_prefix_(log_prefix), key_bounds_(key_bounds),
        reverse_mapping_reader_(std::move(reverse_mapping_reader)),
        truncate_(truncate_time) {
  }

  const std::string& LogPrefix() const {
    return log_prefix_;
  }

  rocksdb::FilterDecision Filter(vector_index::VectorId vector_id, Slice payload) override {
    if (FLAGS_vector_index_skip_filter_check) {
      kept_unknown_write_time_ = true;
      return rocksdb::FilterDecision::kKeep;
    }

    auto [decision, unknown_write_time] = DoFilter(vector_id, payload);
    if (decision == rocksdb::FilterDecision::kKeep && unknown_write_time) {
      kept_unknown_write_time_ = true;
    }
    VLOG_WITH_PREFIX(4) << "Filtering " << vector_id << " => " << decision;
    return decision;
  }

  HybridTime MinKeptVectorHybridTime() const override {
    return truncate_ && !kept_unknown_write_time_
        ? truncate_.hybrid_time().Incremented() : HybridTime::kMin;
  }

  HybridTime HistoryCutoff() const override {
    return truncate_ ? truncate_.hybrid_time() : HybridTime::kMin;
  }

 private:
  struct FilterResult {
    rocksdb::FilterDecision decision;
    // Also set for a vector written at the hybrid time of the truncate, e.g. by an AFTER TRUNCATE
    // trigger, since MinKeptVectorHybridTime is above it.
    bool unknown_write_time = true;
  };

  // Keeps the vector in case of error.
  FilterResult DoFilter(vector_index::VectorId vector_id, Slice payload) {
    bool unknown_write_time = true;
    if (!payload.empty()) {
      // Vectors of the sibling tablet left by a split are dropped by the key bounds.
      auto within_bounds = IsPayloadWithinKeyBounds(key_bounds_, payload);
      if (!within_bounds.ok()) {
        LOG_WITH_PREFIX(DFATAL)
            << "Failed to decode payload of " << vector_id << ": " << within_bounds.status();
        return {rocksdb::FilterDecision::kKeep};
      }
      if (!*within_bounds) {
        return {rocksdb::FilterDecision::kDiscard};
      }
      if (truncate_) {
        auto content = dockv::DecodeDocVectorIndexPayload(payload);
        if (!content.ok()) {
          LOG_WITH_PREFIX(DFATAL)
              << "Failed to decode payload of " << vector_id << ": " << content.status();
          return {rocksdb::FilterDecision::kKeep};
        }
        if (truncate_.Deletes(content->write_time)) {
          return {rocksdb::FilterDecision::kDiscard};
        }
        unknown_write_time = !truncate_.IsBefore(content->write_time);
      }
    }

    // Without the reverse mapping compaction cannot tell whether the row of the vector still
    // exists.
    if (!reverse_mapping_reader_) {
      return {rocksdb::FilterDecision::kKeep, unknown_write_time};
    }

    // Use FetchEntry (raw value), not FetchYbctidEntry: only the presence and the time of the
    // reverse mapping entry matter. Decoding is unnecessary, and FetchYbctidEntry would treat
    // tombstones as missing while this filter relies on regular compaction to clean those up.
    // FetchEntry also drops live mappings whose ybctid is outside tablet key bounds.
    auto entry = reverse_mapping_reader_->FetchEntry(dockv::DocVectorKey(vector_id));
    if (!entry.ok()) {
      LOG_WITH_PREFIX(DFATAL) << "Failed to fetch ybctid, status: " << entry.status();
      return {rocksdb::FilterDecision::kKeep};
    }
    // Drops the vector without a reverse mapping entry, or with one written at or below the
    // truncate. A tombstone has the deletion time: a vector deleted above the truncate was written
    // above it too, or by its transaction, see MinKeptVectorHybridTime. Regular compactions clean
    // up the tombstoned entries.
    if (!*entry || truncate_.Deletes(entry->write_time)) {
      return {rocksdb::FilterDecision::kDiscard};
    }
    return {
        rocksdb::FilterDecision::kKeep,
        /* unknown_write_time= */ !truncate_.IsBefore(entry->write_time)};
  }

  const std::string& log_prefix_;
  const KeyBounds& key_bounds_;
  DocVectorIndexReverseMappingReaderPtr reverse_mapping_reader_;
  const VectorIndexTruncate truncate_;
  bool kept_unknown_write_time_ = false;
};

template<vector_index::IndexableVectorType Vector,
         vector_index::ValidDistanceResultType DistanceResult>
class DocVectorIndexImpl : public DocVectorIndex {
 public:
  DocVectorIndexImpl(
      const TableId& table_id, const TableId& indexed_table_id,
      const PgVectorIdxOptionsPB& options, HybridTime hybrid_time,
      Slice indexed_table_key_prefix, TableWritesReverseMapping table_writes_reverse_mapping,
      DocVectorIndexContextPtr vector_index_context,
      const hnsw::BlockCachePtr& block_cache, const MemTrackerPtr& mem_tracker,
      const MetricEntityPtr& metric_entity, const MemTrackerPtr& insert_queue_mem_tracker)
      : table_id_(table_id),
        indexed_table_id_(indexed_table_id),
        indexed_table_key_prefix_(indexed_table_key_prefix),
        options_(options),
        stores_payload_(options.store_payload() || !table_writes_reverse_mapping),
        table_writes_reverse_mapping_(table_writes_reverse_mapping),
        hybrid_time_(hybrid_time),
        context_(std::move(vector_index_context)),
        block_cache_(block_cache),
        mem_tracker_(mem_tracker),
        insert_queue_mem_tracker_(insert_queue_mem_tracker),
        metric_entity_(metric_entity),
        metrics_(metric_entity) {
    DCHECK_ONLY_NOTNULL(context_.get());
  }

  const TableId& table_id() const override {
    return table_id_;
  }

  const TableId& indexed_table_id() const override {
    return indexed_table_id_;
  }

  bool StoresPayload() const override {
    return stores_payload_;
  }

  Result<bool> IsEligibleVector(Slice value) const override {
    if (ZeroVectorsEligible()) {
      return true;
    }
    auto encoded = dockv::EncodedDocVectorValue::FromSlice(value);
    return !vector_index::IsZeroVector(VERIFY_RESULT(VectorFromYSQL<Vector>(encoded.data)));
  }

  bool HasReverseMapping() const override {
    return table_writes_reverse_mapping_;
  }

  std::optional<vector_index::VectorLSMDeletionsLookup> DeletionsLookup() const override {
    if (HasReverseMapping()) {
      return std::nullopt;
    }
    return lsm_.DeletionsLookup();
  }

  HybridTime MinVectorHybridTime() const override {
    return lsm_.MinVectorHybridTime();
  }

  Result<DocVectorIndexViewPtr> CreateImmutableView() override {
    return std::make_unique<DocVectorIndexViewImpl<Vector, DistanceResult>>(
        VERIFY_RESULT(lsm_.ManifestIndexes()));
  }

  Slice indexed_table_key_prefix() const override {
    return indexed_table_key_prefix_.AsSlice();
  }

  const std::string& path() const override {
    return lsm_.StorageDir();
  }

  const PgVectorIdxOptionsPB& options() const override {
    return options_;
  }

  ColumnId column_id() const override {
    return ColumnId(options_.column_id());
  }

  HybridTime hybrid_time() const override {
    return hybrid_time_;
  }

  uint64_t split_generation() const override {
    return split_generation_;
  }

  const DocVectorIndexContext& context() const override {
    return *context_;
  }

  const DocVectorIndexMetrics& metrics() const override {
    return metrics_;
  }

  Status Open(const std::string& log_prefix,
              const std::string& storage_dir,
              uint64_t split_generation,
              const DocVectorIndexThreadPoolProvider& thread_pool_provider) {
    name_ = RemoveLogPrefixColon(log_prefix);
    auto thread_pools = thread_pool_provider();
    const auto distance_kind = ConvertDistanceKind(options_.dist_type());
    // Normalize cosine vectors, since cosine float kernels return NaN when the squared length
    // leaves the float range, see #37160.
    typename LSM::VectorIndexTraits normalized_traits;
    if (distance_kind == vector_index::DistanceKind::kCosine) {
      normalized_traits = VERIFY_RESULT((GetVectorLSMTraits<Vector, DistanceResult>(
          block_cache_, options_, vector_index::DistanceKind::kInnerProduct, mem_tracker_)));
    }
    typename LSM::Options lsm_options = {
      .log_prefix = log_prefix,
      .storage_dir = storage_dir,
      .vector_index_traits = VERIFY_RESULT((GetVectorLSMTraits<Vector, DistanceResult>(
          block_cache_, options_, distance_kind, mem_tracker_))),
      .thread_pool = thread_pools.thread_pool,
      .insert_thread_pool = thread_pools.insert_thread_pool,
      .compaction_token = thread_pools.compaction_token,
      .frontiers_factory = [] { return std::make_unique<docdb::ConsensusFrontiers>(); },
      .wait_frontier_durable = [this](const storage::UserFrontier& frontier) {
        context_->WaitWalDurable(down_cast<const ConsensusFrontier&>(frontier).op_id());
      },
      .vector_merge_filter_factory = [this] { return CreateMergeFilter(); },
      // Only indexes without the reverse mapping get deletions, see
      // VectorIndexesUpdater::DeleteVectors. A backfill inserts the vectors of the rows it read
      // later than their deletions, so they stay until it is done.
      .deletions_cutoff = HasReverseMapping()
          ? typename LSM::Options::DeletionsCutoffProvider()
          : [this]() -> Result<HybridTime> {
              if (!VERIFY_RESULT(BackfillDone())) {
                return HybridTime::kMin;
              }
              return context_->DeletionsCutoff();
            },
      .compaction_frontier = [](HybridTime history_cutoff) -> storage::UserFrontierPtr {
        return std::make_unique<ConsensusFrontier>(
            OpId(), HybridTime::kInvalid,
            HistoryCutoff { .cotables_cutoff_ht = {}, .primary_cutoff_ht = history_cutoff });
      },
      .drop_non_idempotent_frontiers = [](storage::UserFrontiers& frontiers) {
        down_cast<ConsensusFrontier&>(frontiers.Largest()).ClearLargeApplies();
      },
      .write_time_extractor = StoresPayload() ? &PayloadWriteTime : nullptr,
      .file_extension = GetVectorIndexChunkFileExtension(options_),
      .metric_entity = metric_entity_,
      .block_cache_capacity = block_cache_ ? block_cache_->capacity() : 0,
      .insert_queue_mem_tracker = insert_queue_mem_tracker_,
      // Fixed by master at index creation: the chunk payload mode and the reverse mapping
      // writes must stay consistent for the whole lifetime of the index.
      .store_vector_payload = vector_index::StoreVectorPayload(StoresPayload()),
      .normalized_vector_index_traits = std::move(normalized_traits),
      .normalize_vectors = FLAGS_vector_index_normalize_cosine_vectors,
    };
    RETURN_NOT_OK(lsm_.Open(std::move(lsm_options)));

    return InitFrontiers(split_generation);
  }

  void StartDestroy() override {
    lsm_.StartDestroy();
  }

  Status Destroy() override {
    return lsm_.Destroy();
  }

  DocVectorIndexInsertBatchPtr CreateInsertBatch() const override {
    return std::make_unique<InsertBatch>(
        vector_index::StoreVectorPayload(StoresPayload()),
        options_.tenant_hash_group_and_range_components(),
        SkipZeroVectors(
            !ZeroVectorsEligible() && !FLAGS_TEST_vector_index_insert_ineligible_vectors));
  }

  Result<size_t> Insert(
      DocVectorIndexInsertBatch&& batch, const InsertOptions& insert_options) override {
    auto& batch_impl = down_cast<InsertBatch&>(batch);
    auto& entries = batch_impl.entries();
    vector_index::VectorLSMInsertContext context {
      .frontiers = insert_options.frontiers,
      .chunk_size = insert_options.chunk_size,
      .reservation_mode = insert_options.reservation_mode,
      .chunk_holds = insert_options.chunk_holds,
      .deletions = insert_options.deletions,
      .min_vector_hybrid_time = insert_options.source_write_times
          ? HybridTime::kInvalid : batch_impl.min_write_time(),
      .wait_for_free_tasks = insert_options.wait_for_free_tasks,
    };
    auto num_inserted = entries.size();
    if (FLAGS_TEST_vector_index_duplicate_inserted_vectors && !entries.empty()) {
      RETURN_NOT_OK(lsm_.Insert(entries, context));
      // The mutable chunk could keep only one copy.
      RETURN_NOT_OK(lsm_.Flush(/* wait= */ false));
      // A vector is deleted once.
      context.deletions = {};
    }
    RETURN_NOT_OK(lsm_.Insert(std::move(entries), context));
    return num_inserted;
  }

  size_t EstimateNumVectorsForBytes(size_t bytes_limit) const override {
    return lsm_.EstimateNumVectorsForBytes(bytes_limit);
  }

  size_t DefaultChunkCapacity() const override {
    return lsm_.DefaultChunkCapacity();
  }

  Result<DocVectorIndexSearchResult> Search(
      Slice vector, const vector_index::SearchOptions& options, bool could_have_missing_entries,
      DocVectorIndexReverseMappingReader* reverse_mapping_reader) override {
    auto query_vector = VERIFY_RESULT(VectorFromYSQL<Vector>(vector));

    // The next page skips the vectors of this one by count, which would cut a tie at the end of
    // this page arbitrarily. So look one vector past the limit, and while it ties with the last
    // one, widen the search to return the whole tie.
    // TODO(vector_index) The tied vectors may take the page past the response size limit, which
    // fails the search since a vector search page can't be paginated, see #25788.
    const auto limit = options.max_num_results;
    const size_t max_search_limit = limit == 0 ? 0 : limit + std::min<size_t>(
        FLAGS_vector_index_max_extra_tied_results, std::numeric_limits<size_t>::max() - limit);
    auto search_options = VERIFY_RESULT(LsmSearchOptions(options));
    search_options.max_num_results = limit < max_search_limit ? limit + 1 : limit;
    typename LSM::SearchResults entries;
    for (;;) {
      entries = VERIFY_RESULT(SearchWithinKeyBounds(query_vector, search_options));
      const auto search_limit = search_options.max_num_results;
      if (entries.size() < search_limit || search_limit == max_search_limit ||
          entries.back().distance != entries[limit - 1].distance) {
        break;
      }
      search_options.max_num_results += std::min(search_limit, max_search_limit - search_limit);
    }
    auto could_have_more_entries = could_have_missing_entries && entries.size() >= limit;
    if (entries.size() > limit) {
      auto tie_end = std::find_if(
          entries.begin() + limit, entries.end(),
          [distance = entries[limit - 1].distance](const auto& entry) {
            return entry.distance != distance;
          });
      // The erased vectors are left to the next page.
      could_have_more_entries = could_have_more_entries || tie_end != entries.end();
      entries.erase(tie_end, entries.end());
    }

    auto dump_stats = FLAGS_vector_index_dump_stats;
    auto start_time = MonoTime::Now();

    // Let a test apply a DELETE's reverse-mapping tombstone between the filter's read and the
    // resolution below, reproducing the "Vector not found" race.
    TEST_SYNC_POINT("DocVectorIndexImpl::Search:AfterFilter");
    TEST_SYNC_POINT("DocVectorIndexImpl::Search:BeforeResolve");

    // Entries which carry a payload resolve directly from it. Other entries are
    // resolved with the caller's reader -- the same one the filter used -- so both see one
    // snapshot. Otherwise a DELETE whose reverse-mapping tombstone lands between the two reads lets
    // the filter accept an entry that resolves empty here; such a row is still dropped when its
    // ybctid is fetched (the row delete is intent-tracked, unlike the physical-only reverse map).
    DocVectorIndexSearchResult result;
    VLOG_WITH_FUNC(4) << "could_have_missing_entries: " << could_have_missing_entries
                      << ", entries.size(): " << entries.size()
                      << ", options.max_num_results: " << options.max_num_results;
    result.could_have_more_data = could_have_more_entries;
    result.entries.reserve(entries.size());
    for (auto& entry : entries) {
      Slice ybctid;
      if (!entry.payload.empty()) {
        ybctid = VERIFY_RESULT(dockv::DocVectorIndexPayloadYbctid(entry.payload.AsSlice()));
      }
      const auto ybctid_from_payload = !ybctid.empty();
      if (ybctid.empty()) {
        // The index does not store payloads, resolve the ybctid via the reverse mapping.
        SCHECK_NOTNULL(reverse_mapping_reader);
        ybctid = VERIFY_RESULT(reverse_mapping_reader->FetchYbctid(entry.vector_id));
        if (ybctid.empty()) {
          if (could_have_missing_entries) {
            continue;
          }
          return STATUS_FORMAT(NotFound, "Vector not found: $0", entry.vector_id);
        }
      }
      VLOG_WITH_FUNC(4)
          << "vector_id: " << entry.vector_id << ", ybctid: " << ybctid.ToDebugHexString()
          << ", source: " << (ybctid_from_payload ? "payload" : "reverse mapping");

      result.entries.push_back(DocVectorIndexSearchResultEntry {
        .encoded_distance = EncodeDistance(entry.distance),
        .key = KeyBuffer(ybctid),
      });

#ifndef NDEBUG
      if (result.entries.size() > 1) {
        CHECK_GE(result.entries.back().encoded_distance,
                 result.entries[result.entries.size() - 2].encoded_distance);
      }
#endif
    }

    auto passed = MonoTime::Now() - start_time;
    metrics_.convert_us->Increment(passed.ToMicroseconds());

    LOG_IF(INFO, dump_stats)
        << "VI_STATS: Convert vector id to ybctid time: "
        << passed.ToPrettyString()
        << ", entries: " << result.entries.size()
        << ", could_have_more_data: " << result.could_have_more_data;

    return result;
  }

  Result<EncodedDistance> Distance(Slice lhs, Slice rhs) override {
    auto lhs_vec = VERIFY_RESULT(VectorFromYSQL<Vector>(lhs));
    auto rhs_vec = VERIFY_RESULT(VectorFromYSQL<Vector>(rhs));
    return EncodeDistance(lsm_.Distance(lhs_vec, rhs_vec));
  }

  Result<bool> VectorMatches(Slice row_vector, Slice index_vector) const override {
    if (row_vector == index_vector) {
      return true;
    }
    // Any chunk of a cosine index can hold normalized vectors, also one without
    // VectorLSMChunkPB::vectors_normalized that an older binary compacted after a rollback.
    if (options_.dist_type() != PgVectorDistanceType::DIST_COSINE) {
      return false;
    }
    auto vector = VERIFY_RESULT(VectorFromYSQL<Vector>(row_vector));
    vector_index::NormalizeVector(vector);
    ValueBuffer buffer;
    VectorToYSQL(vector, &buffer);
    return buffer.AsSlice() == index_vector;
  }

  void EnableAutoCompactions() override {
    lsm_.EnableAutoCompactions();
  }

  Status Compact() override {
    return lsm_.Compact(/* wait = */ false);
  }

  Status WaitForCompaction() override {
    return lsm_.WaitForCompaction();
  }

  Status Flush() override {
    return lsm_.Flush(/* wait = */ false);
  }

  Status WaitForFlush() override {
    return lsm_.WaitForFlush();
  }

  storage::FrontierInfo GetFrontiers(storage::FrontierKinds kinds) override {
    return lsm_.GetFrontiers(kinds);
  }

  Status ModifyFlushedFrontier(
      const ConsensusFrontier& frontier, rocksdb::FrontierModificationMode mode) override {
    if (mode == rocksdb::FrontierModificationMode::kForce) {
      // Flushed first, as Tablet::ModifyFlushedFrontier does: unflushed data, frontiers of empty
      // inserts included, would raise the flushed OpId above the forced one once flushed.
      RETURN_NOT_OK(Flush());
      RETURN_NOT_OK(WaitForFlush());
      RETURN_NOT_OK(lsm_.ModifyChunkFrontiers([&frontier](storage::UserFrontiers& frontiers) {
        SetChunkOpId(frontiers, frontier.op_id());
      }));
    }
    // An empty insert only carries the frontier into the mutable chunk, the following flush
    // persists it. Same shape as the split generation update above.
    auto frontiers = StampChunkFrontiers(frontier.op_id());
    RETURN_NOT_OK(InsertFrontiers(frontiers));
    // Wait for the flush: callers stamp an OpId to make it durable, and an ungraceful restart
    // could otherwise happen before the chunk reaches the manifest.
    RETURN_NOT_OK(Flush());
    return WaitForFlush();
  }

  Result<bool> AdvanceFlushedOpId(const OpId& op_id) override {
    ConsensusFrontiers frontiers;
    frontiers.Largest().set_op_id(op_id);
    return lsm_.AdvanceFlushedFrontier(frontiers);
  }

  rocksdb::FlushAbility GetFlushAbility(
      storage::IncludeMemTableWithoutEntries include_without_entries) override {
    return lsm_.GetFlushAbility(include_without_entries);
  }

  Status GetFlushStatus() const override {
    return lsm_.GetFlushStatus();
  }

  Status CreateCheckpoint(const std::string& out) override {
    return lsm_.CreateCheckpoint(out);
  }

  const std::string& ToString() const override {
    return name_;
  }

  Result<size_t> TotalEntries() const override {
    return lsm_.TotalEntries();
  }

  uint64_t OnDiskSize() const override {
    return lsm_.OnDiskSize();
  }

  void StartShutdown() override {
    lsm_.StartShutdown();
  }

  void CompleteShutdown() override {
    lsm_.CompleteShutdown();
  }

  bool InsertTasksSoftLimitReached() const override {
    return lsm_.InsertTasksSoftLimitReached();
  }

  void SetInsertsWaitForFreeTasks(vector_index::WaitForFreeTasks value) override {
    lsm_.SetInsertsWaitForFreeTasks(value);
  }

  void StartFlushDrain(vector_index::FlushMutableChunk flush) override {
    lsm_.StartFlushDrain(flush);
  }

  bool FlushDrained() override {
    return lsm_.FlushDrained();
  }

  bool TEST_HasBackgroundInserts() const override {
    return lsm_.TEST_HasBackgroundInserts();
  }

  size_t TEST_NextManifestFileNo() const override {
    return lsm_.TEST_NextManifestFileNo();
  }

 private:
  using LSM = vector_index::VectorLSM<Vector, DistanceResult>;
  using InsertBatch = DocVectorIndexInsertBatchImpl<Vector>;

  const std::string& LogPrefix() const {
    return lsm_.LogPrefix();
  }

  // Carries the frontiers into the mutable chunk without vectors.
  Status InsertFrontiers(const storage::UserFrontiers& frontiers) {
    return ResultToStatus(Insert(
        InsertBatch(
            vector_index::StoreVectorPayload::kFalse, /* tenant_components= */ 0,
            SkipZeroVectors::kFalse),
        { .frontiers = &frontiers }));
  }

  // Checks that the query has a tenant of the index, see PgVectorReadOptionsPB::tenant.
  Result<vector_index::SearchOptions> LsmSearchOptions(vector_index::SearchOptions options) const {
    const auto num_components = options_.tenant_hash_group_and_range_components();
    if (!num_components) {
      options.tenant = Slice();
      return options;
    }
    SCHECK(
        !options.tenant.empty(), InvalidArgument,
        Format("Search of a vector index with tenants got no tenant. Postgres passes it from "
               "pushed down conditions that compare each of the first $0 primary key components, "
               "all hash columns counting as one, with a single value", num_components));
    auto tenant_size = VERIFY_RESULT(dockv::DocKey::EncodedHashGroupAndRangeComponentsSize(
        options.tenant, num_components));
    SCHECK(
        tenant_size == options.tenant.size(), InvalidArgument,
        Format("Tenant $0 does not have $1 hash group and range components",
               options.tenant.ToDebugHexString(), num_components));
    return options;
  }

  Result<typename LSM::SearchResults> SearchWithinKeyBounds(
      const Vector& query_vector, const vector_index::SearchOptions& options) const {
    const auto& key_bounds = context_->key_bounds();
    // Checked before the search takes its chunks: inherited chunks never come back once compacted.
    if (!StoresPayload() || !key_bounds.IsInitialized() || ParentDataCompacted()) {
      return lsm_.Search(query_vector, options);
    }
    // Chunks inherited from the split parent keep the sibling tablet vectors until compaction.
    // Skip them, so they do not displace the vectors of this tablet from the result.
    TEST_SYNC_POINT("DocVectorIndexImpl::SearchWithinKeyBounds:KeyBoundsFilter");
    auto search_options = options;
    search_options.filter = [&key_bounds, &filter = options.filter](
        const vector_index::VectorId& vector_id, Slice payload) {
      // A payload which fails to decode is passed through: the caller's filter
      // or the ybctid resolution in Search reports it if it reaches either.
      auto within_bounds = IsPayloadWithinKeyBounds(key_bounds, payload);
      return (!within_bounds.ok() || *within_bounds) && (!filter || filter(vector_id, payload));
    };
    return lsm_.Search(query_vector, search_options);
  }

  Result<vector_index::VectorLSMMergeFilterPtr> CreateMergeFilter() {
    // Before the reader, which blocks the tablet shutdown while it exists: this could wait for WAL.
    auto truncate_time = CompactionTruncateTime();
    if (!truncate_time.ok()) {
      LOG_WITH_PREFIX(WARNING)
          << "Compaction keeps the truncated vectors: " << truncate_time.status();
    }
    DocVectorIndexReverseMappingReaderPtr reader;
    if (HasReverseMapping()) {
      reader = VERIFY_RESULT(context_->CreateReverseMappingReader(ReadHybridTime::Max(), nullptr));
    }
    return std::make_unique<VectorMergeFilter>(
        lsm_.LogPrefix(), context_->key_bounds(), std::move(reader),
        truncate_time.ok() ? *truncate_time : DocHybridTime::kInvalid);
  }

  // Returns the time of the in-place truncate whose vectors a compaction drops, invalid when there
  // is none. No read is below the cutoff, and no write at or below it is still to be applied.
  // TODO(#40776): on an xCluster target the cutoff is a local hybrid time, while the truncate and
  // vector write times are source ones.
  Result<DocHybridTime> CompactionTruncateTime() const {
    // Taking the cutoff advances the history cutoff of the tablet, so not without a truncate.
    auto last_truncate_time = VERIFY_RESULT(
        context_->IndexedTableTombstoneTime(ReadHybridTime::Max()));
    if (!last_truncate_time.is_valid()) {
      return last_truncate_time;
    }
    auto cutoff = VERIFY_RESULT(context_->DeletionsCutoff());
    auto truncate_time = VERIFY_RESULT(
        context_->IndexedTableTombstoneTime(ReadHybridTime::SingleTime(cutoff)));
    if (truncate_time.is_valid()) {
      // A power loss could still drop the truncate from the WAL and bring its rows back, while the
      // vectors dropped by it would stay lost.
      RETURN_NOT_OK(context_->WaitAppliedWalDurable());
    }
    return truncate_time;
  }

  // Detects whether a new split occurred. If so, records the new split generation and
  // split_min_chunk_serial_no so ParentDataCompacted() can check whether all inherited chunks gone.
  Status InitFrontiers(uint64_t split_generation) {
    auto frontier = GetFlushedFrontier();

    // Sanity check. Absent frontier is possible only if there are no data chunks yet.
    // It is safe to read MinSerialNo() as no flush could be happening at this point.
    DCHECK(frontier || !lsm_.MinSerialNo());

    const auto persisted_split_generation = frontier ? frontier->split_generation() : 0;
    if (persisted_split_generation > split_generation) {
      // Having split_generation == 0 (taken from the superblock) with a non-zero split_generation
      // from the vector index manifest means the superblock lost the field: either an older build
      // rewrote KvStoreInfo without it, or the metadata came from a snapshot predating the field.
      // Tablet restores the superblock from the vector indexes manifests after open.
      if (split_generation == 0) {
        LOG_WITH_PREFIX(WARNING)
            << "Superblock split_generation is 0 while vector index manifest has "
            << persisted_split_generation
            << "; will be restored after tablet opened";
      } else {
        // Any other mismatch is unexpected.
        LOG_WITH_PREFIX(DFATAL)
            << "Persisted split generation " << persisted_split_generation << " is greater than "
            << "the current split generation " << split_generation;
      }
    }

    // No split happened, just pick the current split_min_chunk_serial_no for the cases when
    // previous post-split compaction was not yet completed.
    if (split_generation <= persisted_split_generation) {
      split_generation_ = persisted_split_generation;
      split_min_chunk_serial_no_ = frontier ? frontier->split_min_chunk_serial_no() : 0;
      return Status::OK();
    }

    // No frontier means the index has no data chunks yet. Which means we can treat it as
    // all parent data compacted and avoid persisting frontiers without chunks.
    // However, we still need to persist the split generation to not treat it as a new split
    // when opening the index, when it is created on a split child.
    if (frontier) {
      // A new split happened since the last recording, update split_min_chunk_serial_no.
      split_min_chunk_serial_no_ = lsm_.LastSerialNo() + 1;
    }

    // Update the split generation.
    DCHECK_GT(split_generation, 0);
    split_generation_ = split_generation;

    // Persist the new split generation together with split_min_chunk_serial_no, so
    // ParentDataCompacted() can later tell whether all pre-split chunks have been compacted away.
    ConsensusFrontiers frontiers;
    frontiers.Largest().SetSplitGeneration(split_generation_);
    if (split_min_chunk_serial_no_) {
      frontiers.Largest().SetSplitMinChunkSerialNo(split_min_chunk_serial_no_);
    }

    // No need to wait for flush here, as Insert happens on vector index open, before any data
    // is inserted, and VectorLSM keeps flushes ordered, so the boundary can not miss a chunk.
    RETURN_NOT_OK(InsertFrontiers(frontiers));
    return Flush();
  }

  // Checks whether all data chunks have serial_no >= split_min_chunk_serial_no.
  // split_min_chunk_serial_no == 0 or no data chunks means no pending post-split compaction.
  bool ComputeParentDataCompacted() const override {
    // All legacy vector indexes (created before introducing this parameter) are treated as
    // already compacted, because there's no simple way to tell whether they were really compacted.
    if (split_min_chunk_serial_no_ == 0) {
      return true;
    }

    // Treat no chunks as all parent data has been compacted.
    auto min_serial_no = lsm_.MinSerialNo();
    if (!min_serial_no) {
      return true;
    }

    return *min_serial_no >= split_min_chunk_serial_no_;
  }

  // Cosine distance to a zero vector is not defined, and the index would rank it at distance 1,
  // ahead of farther vectors. So zero vectors are not eligible for a cosine index, as in pgvector.
  bool ZeroVectorsEligible() const {
    return options_.dist_type() != PgVectorDistanceType::DIST_COSINE;
  }

  const TableId table_id_;
  const TableId indexed_table_id_;
  const KeyBuffer indexed_table_key_prefix_;
  const PgVectorIdxOptionsPB options_;
  const bool stores_payload_;
  const bool table_writes_reverse_mapping_;
  const HybridTime hybrid_time_;
  const DocVectorIndexContextPtr context_;
  const hnsw::BlockCachePtr block_cache_;
  const MemTrackerPtr mem_tracker_;
  const MemTrackerPtr insert_queue_mem_tracker_;
  const MetricEntityPtr metric_entity_;
  const DocVectorIndexMetrics metrics_;

  // Both are set by InitFrontiers() during Open() and stay immutable afterwards.
  uint64_t split_generation_ = 0;
  uint64_t split_min_chunk_serial_no_ = 0;

  std::string name_;
  LSM lsm_;
};

} // namespace

Result<DocVectorIndexReverseMappingEntry> DocVectorIndexReverseMappingReader::FetchYbctidEntry(
    const vector_index::VectorId& vector_id) {
  auto entry = VERIFY_RESULT(FetchEntry(dockv::DocVectorKey(vector_id)));
  if (!entry) {
    return entry;
  }

  auto decoded = VERIFY_RESULT(dockv::EncodedDocVectorMetaValue::Decode(entry.value));
  if (decoded.IsTombstone()) {
    return DocVectorIndexReverseMappingEntry{};
  }
  entry.value = decoded.ybctid;
  return entry;
}

ConsensusFrontierPtr DocVectorIndex::GetFlushedFrontier() {
  return down_cast<ConsensusFrontier>(
      GetFrontiers(storage::FrontierKinds{storage::FrontierKind::kFlushed}).flushed);
}

storage::UserFrontierRange DocVectorIndex::GetInMemoryFrontiers() {
  return GetFrontiers(storage::FrontierKinds{
      storage::FrontierKind::kInMemorySmallest,
      storage::FrontierKind::kInMemoryLargest}).in_memory;
}

storage::UserFrontierPtr DocVectorIndex::GetInMemoryFrontier(storage::UpdateUserValueType type) {
  if (type == storage::UpdateUserValueType::kSmallest) {
    return GetFrontiers(storage::FrontierKinds{
        storage::FrontierKind::kInMemorySmallest}).in_memory.smallest;
  }
  return GetFrontiers(storage::FrontierKinds{
      storage::FrontierKind::kInMemoryLargest}).in_memory.largest;
}

bool DocVectorIndex::IsIndexedTableKey(Slice key) const {
  return key.starts_with(indexed_table_key_prefix());
}

Result<bool> DocVectorIndex::BackfillDone() {
  if (backfill_done_cache_.load()) {
    return true;
  }
  auto frontier = GetFlushedFrontier();
  if (frontier && frontier->backfill_done()) {
    backfill_done_cache_.store(true);
    return true;
  }
  std::lock_guard lock(backfill_status_mutex_);
  if (!backfill_status_.ok()) {
    return backfill_status_;
  }
  return false;
}

void DocVectorIndex::SetBackfillStatus(const Status& status) {
  std::lock_guard lock(backfill_status_mutex_);
  backfill_status_ = status;
}

bool DocVectorIndex::ParentDataCompacted() const {
  if (parent_data_compacted_cache_.load(std::memory_order_relaxed)) {
    return true;
  }

  if (ComputeParentDataCompacted()) {
    parent_data_compacted_cache_.store(true, std::memory_order_relaxed);
    return true;
  }

  return false;
}

void DocVectorIndex::ApplyReverseEntry(
    rocksdb::DirectWriteHandler& handler, Slice ybctid, Slice vector_id, DocHybridTime write_ht,
    ColumnId column_id, Slice table_key_prefix) {
  if (FLAGS_TEST_vector_index_skip_reverse_mapping_write) {
    return;
  }
  DocHybridTimeBuffer ht_buf;
  auto encoded_write_time = ht_buf.EncodeWithValueType(write_ht);

  // Legacy format.
  if (column_id == kInvalidColumnId) {
    handler.Put(dockv::DocVectorKeyAsParts(vector_id, encoded_write_time), { &ybctid, 1 });
    return;
  }

  auto value_buffer = dockv::DocVectorMetaValue(table_key_prefix, ybctid, column_id);
  auto value_slice = value_buffer.AsSlice();
  handler.Put(dockv::DocVectorKeyAsParts(vector_id, encoded_write_time), { &value_slice, 1 });
}

Result<bool> ForceVectorIndexStorageOpId(const std::string& storage_dir, const OpId& op_id) {
  // The added chunk gives an index restored without chunks the OpId too.
  // The same env VectorLSM loads its manifest with.
  return vector_index::VectorLSMMetadataModifyChunkFrontiers(
      Env::Default(), storage_dir, [] { return std::make_unique<ConsensusFrontiers>(); },
      [&op_id](storage::UserFrontiers& frontiers) { SetChunkOpId(frontiers, op_id); },
      StampChunkFrontiers(op_id));
}

Result<DocVectorIndexPtr> CreateDocVectorIndex(
    const std::string& log_prefix,
    const std::string& storage_dir,
    const DocVectorIndexThreadPoolProvider& thread_pool_provider,
    Slice indexed_table_key_prefix,
    TableWritesReverseMapping table_writes_reverse_mapping,
    HybridTime hybrid_time,
    uint64_t split_generation,
    const qlexpr::IndexInfo& index_info,
    DocVectorIndexContextPtr vector_index_context,
    const hnsw::BlockCachePtr& block_cache,
    const MemTrackerPtr& mem_tracker,
    const MetricEntityPtr& metric_entity,
    const MemTrackerPtr& insert_queue_mem_tracker) {
  auto result = std::make_shared<DocVectorIndexImpl<std::vector<float>, float>>(
      index_info.table_id(), index_info.indexed_table_id(), index_info.vector_idx_options(),
      hybrid_time, indexed_table_key_prefix,
      table_writes_reverse_mapping, std::move(vector_index_context), block_cache, mem_tracker,
      metric_entity, insert_queue_mem_tracker);
  RETURN_NOT_OK(result->Open(log_prefix, storage_dir, split_generation, thread_pool_provider));
  return result;
}

DocVectorIndexMetrics::DocVectorIndexMetrics(const MetricEntityPtr& metric_entity)
    : convert_us(METRIC_vector_index_convert_us.Instantiate(metric_entity)),
      filter_checked(METRIC_vector_index_filter_checked.Instantiate(metric_entity)),
      filter_accepted(METRIC_vector_index_filter_accepted.Instantiate(metric_entity)),
      filter_removed(METRIC_vector_index_filter_removed.Instantiate(metric_entity)),
      filter_read_rows(METRIC_vector_index_filter_read_rows.Instantiate(metric_entity)),
      read_data_us(METRIC_vector_index_read_data_us.Instantiate(metric_entity)),
      read_intents_us(METRIC_vector_index_read_intents_us.Instantiate(metric_entity)),
      merge_us(METRIC_vector_index_merge_us.Instantiate(metric_entity)),
      found_intents(METRIC_vector_index_found_intents.Instantiate(metric_entity)),
      result_size(METRIC_vector_index_result_size.Instantiate(metric_entity)),
      backfill_inserted_entries(
          METRIC_vector_index_backfill_inserted_entries.Instantiate(metric_entity)) {
}

} // namespace yb::docdb
