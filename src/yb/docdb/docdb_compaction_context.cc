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

#include "yb/docdb/docdb_compaction_context.h"

#include <memory>

#include "yb/common/schema.h"
#include "yb/docdb/consensus_frontier.h"
#include "yb/dockv/doc_key.h"
#include "yb/dockv/doc_ttl_util.h"
#include "yb/docdb/key_bounds.h"
#include "yb/dockv/doc_vector_id.h"
#include "yb/dockv/packed_row.h"
#include "yb/dockv/packed_value.h"
#include "yb/docdb/pgsql_operation.h"
#include "yb/dockv/schema_packing.h"
#include "yb/dockv/value.h"
#include "yb/dockv/value_type.h"

#include "yb/rocksdb/compaction_filter.h"

#include "yb/util/memory/arena.h"
#include "yb/util/fast_varint.h"
#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/metrics.h"
#include "yb/util/result.h"
#include "yb/util/status_format.h"
#include "yb/util/string_util.h"

using namespace std::literals;
using std::shared_ptr;
using std::unique_ptr;

DECLARE_bool(ycql_enable_packed_row);
DECLARE_bool(ysql_use_packed_row_v2);

DECLARE_uint64(ycql_packed_row_size_limit);
DECLARE_uint64(ysql_packed_row_size_limit);

DEFINE_test_flag(bool, keep_intent_doc_ht, false,
                 "Whether to keep intent doc hybrid time when packing column during compaction.");

DEFINE_RUNTIME_bool(docdb_keep_unmerged_column_tombstones_over_packed_row, true,
    "During compaction, keep a column tombstone that was not merged into the packed row it "
    "shadows when that packed row participates in the same compaction (e.g. the merge is "
    "skipped because packed row is disabled via flags). Setting this to false reverts to the "
    "old behavior of garbage-collecting such tombstones, which resurrects deleted column "
    "values.");

DEFINE_RUNTIME_uint32(xcluster_colocated_missing_schema_rows_retention_sec, 24 * 3600,
    "On an xCluster target, compaction keeps rows of a colocated table with no schema until they "
    "are this many seconds below the history cutoff. The target gets an index's backfill rows "
    "before it runs the CREATE INDEX, so set this above the longest expected backfill. "
    "0 disables.");

METRIC_DEFINE_counter(tablet, docdb_column_tombstones_kept_unmerged,
    "Unmerged Column Tombstones Kept over Packed Row",
    yb::MetricUnit::kKeys,
    "Number of times compaction kept a column tombstone over the packed row it shadows because "
    "the tombstone could not be merged into that row. Every later compaction that sees the same "
    "tombstone counts it again, so this tracks compaction activity rather than how many "
    "tombstones are stuck. Only a compaction whose input includes the packed row can count, so a "
    "flat series on its own is not proof of health. The intended check is comparative: once "
    "packing is enabled and a full compaction has completed, this should stop incrementing.");

METRIC_DEFINE_counter(tablet, docdb_column_tombstones_dropped_unmerged,
    "Unmerged Column Tombstones Dropped over Packed Row",
    yb::MetricUnit::kKeys,
    "Number of times compaction dropped a column tombstone over the packed row it shadows "
    "without merging it into that row, resurrecting the deleted column value. Only non-zero "
    "when docdb_keep_unmerged_column_tombstones_over_packed_row is false. Counts decisions and "
    "has the same coverage limits as docdb_column_tombstones_kept_unmerged.");

namespace yb::docdb {

using dockv::Expiration;
using dockv::ValueControlFields;

namespace {

YB_STRONGLY_TYPED_BOOL(RepackAllowed);

struct OverwriteData {
  EncodedDocHybridTime encoded_doc_ht;
  Expiration expiration;

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(encoded_doc_ht, expiration);
  }
};

Result<std::pair<std::optional<dockv::PackedRowVersion>, SchemaVersion>> ParseValueHeader(
    Slice* value) {
  auto packed_row_version = dockv::GetPackedRowVersion(static_cast<dockv::ValueEntryType>(
      value->consume_byte()));
  if (!packed_row_version) {
    return std::pair(packed_row_version, 0);
  }
  return std::pair(
      packed_row_version,
      narrow_cast<SchemaVersion>(VERIFY_RESULT(FastDecodeUnsignedVarInt(value))));
}

// Interface to pass packed rows to underlying key value feed.
class PackedRowFeed {
 public:
  virtual Status FeedPackedRow(const Slice& key, const Slice& value, size_t doc_key_serial) = 0;

  virtual ~PackedRowFeed() = default;
};

// Lazily decode doc hybrid time and return hybrid time part, since callers are not interested in
// it.
class LazyHybridTime {
 public:
  explicit LazyHybridTime(std::reference_wrapper<const EncodedDocHybridTime> encoded_doc_ht)
      : encoded_doc_ht_(encoded_doc_ht) {
  }

  Result<HybridTime> Get() {
    if (!value_) {
      auto temp = DocHybridTime::FullyDecodeFrom(encoded_doc_ht_.AsSlice());
      if (temp.ok()) {
        value_.emplace(temp->hybrid_time());
      } else {
        value_.emplace(temp.status());
      }
    }
    return *value_;
  }

 private:
  const EncodedDocHybridTime& encoded_doc_ht_;
  std::optional<Result<HybridTime>> value_;
};

Result<CompactionSchemaInfo> GetCompactionSchemaInfoForCoprefix(
    SchemaPackingProvider* schema_packing_provider, Slice coprefix,
    HistoryCutoff history_cutoff) {
  SCHECK_NOTNULL(schema_packing_provider);
  HybridTime chosen_ht = GetHistoryCutoffForKey(coprefix, history_cutoff);
  if (coprefix.empty()) {
    return schema_packing_provider->CotablePacking(
        Uuid::Nil(), kLatestSchemaVersion, chosen_ht);
  } else if (coprefix.TryConsumeByte(dockv::KeyEntryTypeAsChar::kColocationId)) {
    if (coprefix.size() != sizeof(ColocationId)) {
      return STATUS_FORMAT(Corruption, "Wrong colocation size: $0", coprefix.ToDebugHexString());
    }
    uint32_t colocation_id = BigEndian::Load32(coprefix.data());
    return schema_packing_provider->ColocationPacking(
        colocation_id, kLatestSchemaVersion, chosen_ht);
  } else if (coprefix.TryConsumeByte(dockv::KeyEntryTypeAsChar::kTableId)) {
    auto cotable_id = VERIFY_RESULT(Uuid::FromComparable(coprefix));
    return schema_packing_provider->CotablePacking(
        cotable_id, kLatestSchemaVersion, chosen_ht);
  }
  return STATUS_FORMAT(Corruption, "Wrong coprefix: $0", coprefix.ToDebugHexString());
}

class PackedRowData {
 public:
  PackedRowData(PackedRowFeed* feed, SchemaPackingProvider* provider,
                HistoryCutoff history_cutoff)
      : feed_(*feed), schema_packing_provider_(provider),
        history_cutoff_(history_cutoff) {
  }

  bool active() const {
    return !key_.empty();
  }

  bool active_coprefix_missing_schema() const {
    return active_coprefix_missing_schema_;
  }

  bool active_coprefix_missing_schema_has_table_tombstone() const {
    return !active_coprefix_missing_schema_table_tombstone_ht_.is_min();
  }

  const EncodedDocHybridTime& active_coprefix_missing_schema_table_tombstone_ht() const {
    return active_coprefix_missing_schema_table_tombstone_ht_;
  }

  void set_active_coprefix_missing_schema_table_tombstone(const EncodedDocHybridTime& doc_ht) {
    active_coprefix_missing_schema_table_tombstone_ht_.MakeAtLeast(doc_ht);
  }

  bool can_start_packing() const {
    return new_packing_.packed_row_version.has_value();
  }

  bool repack_allowed() const {
    return active() && repack_allowed_;
  }

  // Whether the active row is being built from individual columns (StartPacking), as opposed to
  // being picked up from an existing packed row (ProcessPackedRow). Only meaningful while a row
  // is active.
  bool packing_from_individual_columns() const {
    DCHECK(active());
    return packing_from_individual_columns_;
  }

  // Write time of the active packed row.
  const EncodedDocHybridTime& packed_row_doc_ht() const {
    return encoded_doc_ht_;
  }

  bool ColumnDeleted(ColumnId column_id) const {
    return new_packing_.deleted_cols.count(column_id) != 0;
  }

  Status UpdateMeta(rocksdb::FileMetaData* meta) {
    if (!meta->smallest.user_frontier || !meta->largest.user_frontier) {
      // Relevant in tests only.
      return Status::OK();
    }
    auto& smallest = down_cast<ConsensusFrontier&>(*meta->smallest.user_frontier);
    smallest.ResetSchemaVersion();
    auto& largest = down_cast<ConsensusFrontier&>(*meta->largest.user_frontier);
    largest.ResetSchemaVersion();
    for (const auto& p : used_schema_versions_) {
      smallest.AddSchemaVersion(p.first, p.second.first);
      largest.AddSchemaVersion(p.first, p.second.second);
    }
    return Status::OK();
  }

  // Handle packed row that was forwarded to underlying feed w/o changes.
  Status ProcessForwardedPackedRow(Slice value) {
    if (active_coprefix_missing_schema_) {
      // This row does not have a matching schema, so don't update the schema versions.
      // Either this is a record for a table that has been dropped, or it is for an xCluster
      // automatic mode target colocated table that is upcoming.
      return Status::OK();
    }
    return UsedSchemaVersion(VERIFY_RESULT(ParseValueHeader(&value)).second);
  }

  Status ProcessPackedRow(
      Slice internal_key, size_t doc_key_size, Slice full_value, size_t control_fields_size,
      const ValueControlFields& control_fields,
      const EncodedDocHybridTime& encoded_row_doc_ht, size_t new_doc_key_serial,
      RepackAllowed repack_allowed) {
    VLOG_WITH_FUNC(4)
        << "Key: " << internal_key.ToDebugHexString() << ", full_value: "
        << full_value.ToDebugHexString() << ", control_fields_size: " << control_fields_size
        << ", row_doc_ht: " << encoded_row_doc_ht.ToString() << ", repack_allowed: "
     << repack_allowed;
    RSTATUS_DCHECK(!active(), Corruption, Format(
        "Double packed rows: $0, $1", key_.AsSlice().ToDebugHexString(),
        internal_key.ToDebugHexString()));

    RETURN_NOT_OK(UsedSchemaVersion(new_packing_.schema_version));

    InitKey(internal_key, doc_key_size, new_doc_key_serial);

    // The control fields of the row being repacked carry over, unless a newer liveness entry
    // replaces the CDR stamp among them (ProcessLivenessColumn). They are kept decoded and encoded
    // only when the packer is created, so replacing a field does not depend on the encoding.
    row_control_fields_ = control_fields;
    row_cdr_doc_ht_ = encoded_row_doc_ht;
    encoded_doc_ht_ = encoded_row_doc_ht;
    repack_allowed_ = repack_allowed;
    packing_from_individual_columns_ = false;

    old_value_.Assign(full_value);
    old_value_slice_ = old_value_.AsSlice().WithoutPrefix(control_fields_size);
    std::tie(old_packing_.packed_row_version, old_schema_version_) =
        VERIFY_RESULT(ParseValueHeader(&old_value_slice_));
    if (old_schema_version_ < new_packing_.schema_version) {
      return StartRepacking();
    }
    if (old_schema_version_ > new_packing_.schema_version) {
      RETURN_NOT_OK(UsedSchemaVersion(old_schema_version_));
    }
    packing_started_ = false;
    return Status::OK();
  }

  Status StartPacking(
      const Slice& internal_key, size_t doc_key_size,
      const EncodedDocHybridTime& encoded_doc_ht,
      size_t new_doc_key_serial,
      const ValueControlFields& liveness_control_fields) {
    RETURN_NOT_OK(UsedSchemaVersion(new_packing_.schema_version));

    InitKey(internal_key, doc_key_size, new_doc_key_serial);

    // The liveness column has the CDR stamp for a row that is not packed, so the stamp has
    // to move onto the packed row or it will be lost at the first compaction.
    row_control_fields_ = {};
    row_control_fields_.cdr_metadata = liveness_control_fields.cdr_metadata;
    row_cdr_doc_ht_ = encoded_doc_ht;
    encoded_doc_ht_ = encoded_doc_ht;
    old_value_slice_ = Slice();
    repack_allowed_ = true;
    packing_from_individual_columns_ = true;
    return InitPacker();
  }

  Status ProcessLivenessColumn(
      const EncodedDocHybridTime& doc_ht, const ValueControlFields& control_fields) {
    if (doc_ht <= row_cdr_doc_ht_) {
      return Status::OK();
    }
    row_cdr_doc_ht_ = doc_ht;

    if (row_control_fields_.cdr_metadata == control_fields.cdr_metadata) {
      return Status::OK();
    }
    row_control_fields_.cdr_metadata = control_fields.cdr_metadata;

    // Resetting the packer is safe only before any column is packed: liveness entries sort ahead
    // of every column entry of the row.
    RSTATUS_DCHECK(
        !packing_started_ || PackerBase(&*packer_).Empty(), IllegalState,
        "Liveness column processed after packing other columns");
    packer_.reset();
    return packing_started_ ? InitPacker() : StartRepacking();
  }

  // Returns true if column was processed. Otherwise caller should handle this column.
  // lazy_ht - in/out parameter to access entry hybrid time.
  Result<bool> ProcessColumn(
      ColumnId column_id, Slice value, const EncodedDocHybridTime& column_doc_ht,
      const ValueControlFields& control_fields, Slice intent_doc_ht,
      size_t encoded_control_fields_size, LazyHybridTime* lazy_ht) {
    if (!packing_started_) {
      RETURN_NOT_OK(StartRepacking());
    }
    auto& packer_base = PackerBase(&*packer_);
    auto next_column_id = packer_base.NextColumnId();
    VLOG(4) << "Next column id: " << next_column_id << ", current column id: " << column_id;
    while (next_column_id < column_id) {
      RETURN_NOT_OK(PackOldValue(next_column_id));
      next_column_id = packer_base.NextColumnId();
    }
    if (next_column_id > column_id) {
      if (new_packing_.schema_packing->SkippedColumn(column_id)) {
        VLOG(4) << "Collection column: " << column_id;
        return false;
      }

      VLOG(4) << "Deleted column from schema: " << next_column_id << ", " << column_id;
      // Column was deleted.
      return true;
    }

    size_t tail_size = 0; // As usual, when not specified size is in bytes.
    if (!old_value_slice_.empty()) {
      auto* end = std::visit([column_id](auto& decoder) {
        return decoder.GetEnd(column_id);
      }, old_row_decoder_);
      // If end is nullptr, it means that column_id does not present in old packing.
      // It could happen only to columns that were added after this packing was created.
      // So we could assume that there is no tail after it.
      if (end) {
        tail_size = old_value_slice_.end() - end;
      }
    }

    VLOG(4) << "Update value: " << column_id << ", " << value.ToDebugHexString() << ", tail size: "
            << tail_size;
    std::optional<ValueControlFields> control_fields_copy;
    if (!intent_doc_ht.empty()) {
      control_fields_copy = control_fields;
    }
    if (new_packing_.keep_write_time() && !control_fields.has_timestamp()) {
      if (!control_fields_copy) {
        control_fields_copy = control_fields;
      }
      control_fields_copy->timestamp = VERIFY_RESULT(lazy_ht->Get()).GetPhysicalValueMicros();
    }
    if (control_fields_copy) {
      control_fields_buffer_.clear();
      control_fields_copy->AppendEncodedWithIntentDocHt(
          PREDICT_FALSE(FLAGS_TEST_keep_intent_doc_ht) ? intent_doc_ht : Slice(),
          &control_fields_buffer_);
      dockv::PackedValueV1 value_v1(value.WithoutPrefix(encoded_control_fields_size));
      return std::visit([this, column_id, value_v1, tail_size](auto& packer) {
        return packer.AddValue(column_id, control_fields_buffer_.AsSlice(), value_v1, tail_size);
      }, *packer_);
    }
    dockv::PackedValueV1 value_v1(value);
    return std::visit([column_id, value_v1, tail_size](auto& packer) {
      return packer.AddValue(column_id, value_v1, tail_size);
    }, *packer_);
  }

  Status StartRepacking() {
    if (old_schema_version_ != old_packing_.schema_version) {
      auto packed_row_version = old_packing_.packed_row_version;
      HybridTime chosen_ht = GetHistoryCutoffForKey(
          active_coprefix_.AsSlice(), history_cutoff_);
      old_packing_ = VERIFY_RESULT(schema_packing_provider_->CotablePacking(
          new_packing_.cotable_id, old_schema_version_, chosen_ht));
      // CotablePacking returns desired packed row type, so keep type extracted from actual row.
      old_packing_.packed_row_version = packed_row_version;
    }
    if (!new_packing_.packed_row_version.has_value()) {
      new_packing_.packed_row_version = old_packing_.packed_row_version;
    }
    RETURN_NOT_OK(InitPacker());
    old_row_decoder_ = dockv::MakePackedRowDecoder(
        *old_packing_.packed_row_version, *old_packing_.schema_packing, old_value_slice_.data());
    return Status::OK();
  }

  Status InitPacker() {
    if (!new_packing_.packed_row_version.has_value()) {
      return STATUS(IllegalState, "Packed row version is not set");
    }
    packing_started_ = true;
    if (!packer_) {
      auto packed_row_version = *new_packing_.packed_row_version;
      if (packed_row_version == dockv::PackedRowVersion::kV2 &&
          !new_packing_.schema_packing->HasDataType()) {
        LOG(DFATAL) << "Attempted to start V2 packing without data type";
        packed_row_version = dockv::PackedRowVersion::kV1;
      }
      control_fields_buffer_.clear();
      row_control_fields_.AppendEncoded(&control_fields_buffer_);
      switch (packed_row_version) {
        case dockv::PackedRowVersion::kV1:
          InitPackerHelper<dockv::RowPackerV1>();
          return Status::OK();
        case dockv::PackedRowVersion::kV2:
          InitPackerHelper<dockv::RowPackerV2>();
          return Status::OK();
      }
      FATAL_INVALID_ENUM_VALUE(dockv::PackedRowVersion, packed_row_version);
    } else {
      CHECK(false);
    }
    return Status::OK();
  }

  template <class Packer>
  void InitPackerHelper() {
    packer_.emplace(
        std::in_place_type_t<Packer>(), new_packing_.schema_version, *new_packing_.schema_packing,
        new_packing_.pack_limit(), control_fields_buffer_.AsSlice(),
        /* is_update= */ false,
        new_packing_.table_owns_vector_reverse_mapping
            ? dockv::VectorValueFormat::kTyped : dockv::VectorValueFormat::kLegacy);
  }

  Status Flush() {
    if (!active()) {
      return Status::OK();
    }
    key_.PushBack(dockv::KeyEntryTypeAsChar::kHybridTime);
    key_.Append(encoded_doc_ht_.AsSlice());
    key_.Append(last_internal_component_, sizeof(last_internal_component_));

    Slice value_slice;

    VLOG_WITH_FUNC(4)
        << "Has packer: " << (packer_ && !dockv::PackerBase(&*packer_).Empty())
        << ", packing_started: " << packing_started_;
    if (packing_started_) {
      auto& base_packer = dockv::PackerBase(&*packer_);
      while (!base_packer.Finished()) {
        RETURN_NOT_OK(PackOldValue(base_packer.NextColumnId()));
      }
      value_slice = VERIFY_RESULT(std::visit([](auto& packer) {
        return packer.Complete();
      }, *packer_));
    } else {
      value_slice = old_value_.AsSlice();
    }
    VLOG_WITH_FUNC(4)
        << key_.AsSlice().ToDebugHexString() << " => " << value_slice.ToDebugHexString();
    RETURN_NOT_OK(feed_.FeedPackedRow(key_.AsSlice(), value_slice, doc_key_serial_));
    key_.Clear();
    return Status::OK();
  }

  Status PackOldValue(ColumnId column_id) {
    return std::visit([this, column_id](auto& decoder) {
      if (old_value_slice_.empty() ||
          decoder.GetPackedIndex(column_id) == dockv::SchemaPacking::kSkippedColumnIdx) {
        VLOG(4) << "Packing missing value for column " << column_id;
        const auto& missing_value = VERIFY_RESULT_REF(
            dockv::PackerBase(&*packer_).NextColumnData()).missing_value;
        return CheckPackOldValueResult(
            column_id, std::visit([column_id, missing_value](auto& packer) {
          return packer.AddValue(column_id, missing_value, dockv::kUnlimitedTail);
        }, *packer_));
      }
      return DoPackOldValue(column_id, decoder.FetchValue(decoder.GetPackedIndex(column_id)));
    }, old_row_decoder_);
  }

  template <class Value>
  Status DoPackOldValue(ColumnId column_id, Value column_value) {
    if (column_value.IsNull()) {
      const auto& column_data = VERIFY_RESULT_REF(dockv::PackerBase(&*packer_).NextColumnData());
      RSTATUS_DCHECK(column_data.varlen(), Corruption, Format(
          "Don't have value for fixed size column: $0, in $1, schema_version: $2",
          column_id, old_value_slice_.ToDebugHexString(), old_packing_.schema_version));
    }
    VLOG(4) << "Keep value for column " << column_id << ": " << column_value->ToDebugHexString();
    // Use min ssize_t value to be sure that packing always succeed.
    return CheckPackOldValueResult(column_id, std::visit([column_id, column_value](auto& packer) {
      return packer.AddValue(column_id, column_value, dockv::kUnlimitedTail);
    }, *packer_));
  }

  Status CheckPackOldValueResult(ColumnId column_id, Result<bool> result) {
    RETURN_NOT_OK(result);
    RSTATUS_DCHECK(*result, Corruption, "Unable to pack old value for $0", column_id);
    return Status::OK();
  }

  Status UsedSchemaVersion(SchemaVersion version) {
    Status s = schema_packing_provider_->CheckCotablePacking(
        new_packing_.cotable_id, version, HybridTime::kMax);
    if (PREDICT_FALSE(!s.ok())) {
      LOG_WITH_FUNC(DFATAL)
          << Format("Check cotable packing for cotable $0 with schema version $1 failed: $2",
                    new_packing_.cotable_id, version, s);
      return s;
    }
    if (used_schema_versions_it_ == used_schema_versions_.end()) {
      used_schema_versions_it_ = used_schema_versions_.emplace(
          new_packing_.cotable_id, std::make_pair(version, version)).first;
    } else {
      used_schema_versions_it_->second.first = std::min(
          used_schema_versions_it_->second.first, version);
      used_schema_versions_it_->second.second = std::max(
          used_schema_versions_it_->second.second, version);
    }
    old_packing_.schema_version = kLatestSchemaVersion;
    packer_.reset();
    return Status::OK();
  }

  // Updates current coprefix. Coprefix is located at start of the key and identifies cotable or
  // colocation.
  Status UpdateCoprefix(const Slice& coprefix) {
    if (!schema_packing_provider_) {
      return Status::OK();
    }
    if (coprefix == active_coprefix_.AsSlice()) {
      return Status::OK();
    }
    RETURN_NOT_OK(Flush());

    active_coprefix_missing_schema_table_tombstone_ht_ = DocHybridTime::EncodedMin();

    auto packing = GetCompactionSchemaInfo(coprefix);
    if (!packing.ok()) {
      if (packing.status().IsNotFound()) {
        active_coprefix_ = coprefix;
        active_coprefix_missing_schema_ = true;
        return Status::OK();
      }
      return packing.status();
    }
    active_coprefix_ = coprefix;
    active_coprefix_missing_schema_ = false;
    new_packing_ = *packing;
    used_schema_versions_it_ = used_schema_versions_.find(new_packing_.cotable_id);
    return Status::OK();
  }

  Result<CompactionSchemaInfo> GetCompactionSchemaInfo(Slice coprefix) {
    return GetCompactionSchemaInfoForCoprefix(
        schema_packing_provider_, coprefix, history_cutoff_);
  }

 private:
  void InitKey(Slice internal_key, size_t doc_key_size, size_t new_doc_key_serial) {
    doc_key_serial_ = new_doc_key_serial;
    key_.Assign(internal_key.cdata(), doc_key_size);
    memcpy(
        last_internal_component_, internal_key.end() - rocksdb::kLastInternalComponentSize,
        sizeof(last_internal_component_));
  }

  PackedRowFeed& feed_;
  SchemaPackingProvider* schema_packing_provider_; // Owned externally.

  ValueControlFields row_control_fields_;
  EncodedDocHybridTime row_cdr_doc_ht_;
  size_t doc_key_serial_ = std::numeric_limits<size_t>::max();
  KeyBuffer key_;
  EncodedDocHybridTime encoded_doc_ht_;
  char last_internal_component_[rocksdb::kLastInternalComponentSize];

  // All old_ fields are related to original row packing.
  // I.e. row state that had place before the compaction.
  ValueBuffer old_value_;
  ValueBuffer control_fields_buffer_;
  Slice old_value_slice_;
  SchemaVersion old_schema_version_;
  CompactionSchemaInfo old_packing_;
  dockv::PackedRowDecoderVariant old_row_decoder_;

  bool packing_started_ = false; // Whether we have started packing the row.
  bool repack_allowed_ = false;
  // See packing_from_individual_columns().
  bool packing_from_individual_columns_ = false;

  // Use fake coprefix as default value.
  // So we will trigger table change on the first record.
  ByteBuffer<1 + kUuidSize> active_coprefix_{"FAKE_PREFIX"s};

  // True if the active coprefix is for a table that does not exist.
  bool active_coprefix_missing_schema_ = false;

  // Newest table-level tombstone kept for the current missing-schema coprefix, min if none.
  // When there is one, row-level tombstones for this coprefix are redundant and can be dropped.
  // Otherwise, we keep the row-level tombstones to not reveal older data for this coprefix.
  EncodedDocHybridTime active_coprefix_missing_schema_table_tombstone_ht_ =
      DocHybridTime::EncodedMin();

  CompactionSchemaInfo new_packing_;
  std::optional<dockv::RowPackerVariant> packer_;

  HistoryCutoff history_cutoff_;

  using UsedSchemaVersionsMap =
      std::unordered_map<Uuid, std::pair<SchemaVersion, SchemaVersion>>;

  // Schema version ranges for each found table.
  // That could be a surprise, but when we are talking about range and use pair to represent range
  // the first usually means min value of the range, while the second means max value of the range.
  // The range is inclusive.
  UsedSchemaVersionsMap used_schema_versions_;

  // Iterator into used_schema_versions for the active coprefix.
  UsedSchemaVersionsMap::iterator used_schema_versions_it_ = used_schema_versions_.end();
};

class VectorMetadataFilter {
 public:
  VectorMetadataFilter(
      rocksdb::CompactionReason compaction_reason,
      const KeyBounds* key_bounds,
      SchemaPackingProvider* schema_packing_provider,
      HistoryCutoff history_cutoff,
      DocVectorMetadataIteratorProvider* vector_metadata_iterator_provider)
      : compaction_reason_(compaction_reason),
        key_bounds_(key_bounds),
        schema_packing_provider_(schema_packing_provider),
        history_cutoff_(history_cutoff),
        iterator_provider_(vector_metadata_iterator_provider) {
    VLOG(1) << "VectorMetadataFilter: compaction_reason: " << compaction_reason_
            << ", key_bounds: " << (key_bounds_ ? key_bounds_->ToString() : "none")
            << ", schema_packing_provider: " << (schema_packing_provider_ != nullptr)
            << ", iterator_provider: " << (iterator_provider_ != nullptr);
  }

  // Discards reverse mappings whose ybctid is outside tablet key bounds. Runs for every
  // compaction reason so parent-inherited entries on split children get cleaned up eagerly,
  // not only during the async post-split compaction. Tombstone -> live-entry lookup remains
  // post-split-only (see DoFilter).
  Result<rocksdb::FilterDecision> Filter(Slice key, Slice value) {
    DCHECK(key.starts_with(dockv::KeyEntryTypeAsChar::kVectorIndexMetadata));

    auto decision = DoFilter(key, value);
    VLOG_WITH_FUNC(4)
        << "key: " << key.ToDebugHexString() << ", "
        << "value: " << value.ToDebugHexString() << ", "
        << "decision: " << decision;
    return decision;
  }

  // Discards the entry if (1) colocation is gone or (2) vector column was deleted.
  Result<rocksdb::FilterDecision> FilterRetained(Slice key, Slice value) {
    DCHECK(key.starts_with(dockv::KeyEntryTypeAsChar::kVectorIndexMetadata));

    if (!schema_packing_provider_) {
      return rocksdb::FilterDecision::kKeep;
    }

    // Tombstones are passed through the standard Feed overwrite/retention flow.
    // Legacy raw ybctid values have no packing association - leave them alone.
    if (value.starts_with(dockv::ValueEntryTypeAsChar::kTombstone) ||
        !value.starts_with(dockv::KeyEntryTypeAsChar::kVectorIndexMetadata)) {
      return rocksdb::FilterDecision::kKeep;
    }

    auto decision = DoFilterRetained(value);
    VLOG_WITH_FUNC(4)
        << "key: " << key.ToDebugHexString() << ", "
        << "value: " << value.ToDebugHexString() << ", "
        << "decision: " << decision;
    return decision;
  }

  // See DocVectorMetadataIteratorProvider::ShouldKeepTableTombstone.
  bool ShouldKeepTableTombstone(Slice table_key_prefix, HybridTime hybrid_time) const {
    return iterator_provider_ &&
           iterator_provider_->ShouldKeepTableTombstone(table_key_prefix, hybrid_time);
  }

 private:
  bool HasKeyBounds() const {
    return key_bounds_ && key_bounds_->IsInitialized();
  }

  bool IsPostSplitCompaction() const {
    return compaction_reason_ == rocksdb::CompactionReason::kPostSplitCompaction;
  }

  rocksdb::FilterDecision DoFilterYbctid(Slice ybctid) {
    DCHECK(HasKeyBounds());

    // Discarding an out-of-bounds live entry is safe in any compaction reason: tablet key bounds
    // never re-expand after a split and the child never serves the sibling's rows. Reverse-mapping
    // keys sit outside the row-coprefix regions covered by GetLiveRanges() and are therefore
    // included in every compaction's live ranges, so a non-post-split compaction may legitimately
    // observe parent-inherited entries for the sibling's range before the async post-split
    // compaction runs (or if it is skipped once rocksdb_parent_data_compacted is set).
    return IsWithinBounds(key_bounds_, ybctid)
        ? rocksdb::FilterDecision::kKeep : rocksdb::FilterDecision::kDiscard;
  }

  Result<rocksdb::FilterDecision> DoFilterValue(Slice value) {
    auto decoded = VERIFY_RESULT(dockv::EncodedDocVectorMetaValue::Decode(value));

    // Sanity checks:
    // 1. The caller guarantees value is not a tombstone.
    // 2. Post-split compaction is not used for colocated tables.
    DCHECK(!decoded.IsTombstone()) << "Unexpected tombstone while filtering reverse mapping value";
    DCHECK(!IsPostSplitCompaction() || decoded.table_key_prefix.empty());

    return DoFilterYbctid(decoded.ybctid);
  }

  Result<rocksdb::FilterDecision> DoFilter(Slice key, Slice value) {
    if (!HasKeyBounds()) {
      return rocksdb::FilterDecision::kKeep;
    }

    if (!value.starts_with(dockv::ValueEntryTypeAsChar::kTombstone)) {
      return DoFilterValue(value);
    }

    // Tombstones are left to the standard Feed flow. Only post-split needs the corresponding
    // live value's ybctid so DoFilterValue can apply key-bounds filtering.
    if (!iterator_provider_ || !IsPostSplitCompaction()) {
      return rocksdb::FilterDecision::kKeep;
    }

    // Special handling for the tombstoned entries: need to find entry's corresponding ybctid.
    RETURN_NOT_OK(EnsureIteratorCreated());

    // Seek for the next record.
    dockv::KeyBytes next_key { key, dockv::KeyEntryTypeAsChar::kMaxByte };
    iterator()->Seek(next_key.AsSlice(), SeekFilter::kAll);
    const auto& entry = VERIFY_RESULT_REF(iterator()->Fetch());

    // Make sure extracted entry matches the specified key.
    if (!entry || !entry.key.starts_with(key.Prefix(dockv::kEncodedDocVectorKeyStaticSize))) {
      // No mapping entry for the tombstone. Either it was already removed, e.g. by an earlier
      // iteration of this post-split compaction, or the transaction which wrote the vector is
      // committed but not applied yet and writes the entry at apply time, below the tombstone.
      // That transaction started before the tombstone was written and counts as running until it
      // is applied, so min running is not newer than its start: a tombstone which is not older
      // than min running is kept, and is removed later by a regular compaction. On an xCluster
      // target, min running is kMin while the tablet holds external intents of such a transaction.
      // On a non-transactional target, a regular compaction can remove the tombstone before
      // the apply, see GH #38648.
      EncodedDocHybridTime encoded_doc_ht;
      RETURN_NOT_OK(DocHybridTime::EncodedFromEnd(key, &encoded_doc_ht));
      const auto keep = encoded_doc_ht >= encoded_min_running_ht_;
      VLOG_WITH_FUNC(2)
          << (keep ? "Keeping" : "Discarding")
          << " vector index reverse mapping tombstone without mapping entry"
          << ", expected: " << key.Prefix(dockv::kEncodedDocVectorKeyStaticSize).ToDebugHexString()
          << ", located: " << (entry ? entry.key.ToDebugHexString() : "<end>")
          << ", min running ht: " << encoded_min_running_ht_.ToString();
      return keep ? rocksdb::FilterDecision::kKeep : rocksdb::FilterDecision::kDiscard;
    }

    return DoFilterValue(entry.value);
  }

  Result<rocksdb::FilterDecision> DoFilterRetained(Slice value) {
    auto decoded = VERIFY_RESULT(dockv::EncodedDocVectorMetaValue::Decode(value));

    // Sanity checks: caller already filters out legacy / tombstone values.
    if (decoded.IsTombstone()) {
      LOG(DFATAL) << "Unexpected tombstone while filtering reverse mapping value: "
                  << value.ToDebugHexString();
      return rocksdb::FilterDecision::kKeep;
    }
    if (decoded.column_id == kInvalidColumnId) {
      LOG(DFATAL) << "Unexpected invalid column id in V1 vector reverse mapping: "
                  << value.ToDebugHexString();
      return rocksdb::FilterDecision::kKeep;
    }

    // TODO(vector_index): Vector reverse-mapping keys sort by vector_id, so table_key_prefix
    // (which lives in the value) does not cluster the way it does for row keys. Still, for
    // a tablet with a single V1-owning table every entry carries the same coprefix, and even
    // in the multi-coprefix case the last-seen coprefix's packing could be cached to avoid
    // repeated provider lookups.
    auto packing = GetCompactionSchemaInfoForCoprefix(
        schema_packing_provider_, decoded.table_key_prefix, history_cutoff_);
    if (!packing.ok()) {
      if (packing.status().IsNotFound()) {
        // Indexed table / colocation is gone.
        // TODO(vector_index): xCluster DDL may replicate colocated data before the table exists
        // locally (same "upcoming table" case as SubDocKey missing-schema handling / #28314). For
        // those coprefixes packing is also NotFound, but rows must be kept. Align reverse-mapping
        // GC with that path later if V1 reverse mappings can appear in that window.
        return rocksdb::FilterDecision::kDiscard;
      }

      // Any non-NotFound failure here would otherwise abort the entire compaction. Hence, using
      // a DFATAL and keep the record: GC will retry on the next compaction.
      LOG(DFATAL) << "Unexpected packing lookup failure for V1 reverse mapping, coprefix: "
                  << decoded.table_key_prefix.ToDebugHexString()
                  << ", status: " << packing.status();
      return rocksdb::FilterDecision::kKeep;
    }

    if (packing->deleted_cols.contains(decoded.column_id)) {
      return rocksdb::FilterDecision::kDiscard;
    }

    return rocksdb::FilterDecision::kKeep;
  }

  Status EnsureIteratorCreated() {
    if (iterator()) {
      return Status::OK();
    }
    SCHECK_NOTNULL(iterator_provider_);
    encoded_min_running_ht_ =
        EncodedDocHybridTime(iterator_provider_->MinRunningHybridTime(), kMinWriteId);
    iterator_holder_ =
        VERIFY_RESULT(iterator_provider_->CreateVectorMetadataIterator(
            ReadHybridTime::Max(), nullptr));
    SCHECK_NOTNULL(iterator());
    return Status::OK();
  }

  inline IntentAwareIterator* iterator() {
    return iterator_holder_.iter.get();
  }

  rocksdb::CompactionReason compaction_reason_;
  const KeyBounds* key_bounds_;
  SchemaPackingProvider* schema_packing_provider_;
  HistoryCutoff history_cutoff_;
  DocVectorMetadataIteratorProvider* iterator_provider_;
  IntentAwareIteratorWithBounds iterator_holder_;
  EncodedDocHybridTime encoded_min_running_ht_;
};

std::unique_ptr<VectorMetadataFilter> CreateVectorMetadataFilter(
    rocksdb::CompactionReason compaction_reason,
    const KeyBounds* key_bounds,
    SchemaPackingProvider* schema_packing_provider,
    HistoryCutoff history_cutoff,
    DocVectorMetadataIteratorProvider* vector_metadata_iterator_provider) {
  return std::make_unique<VectorMetadataFilter>(
      compaction_reason, key_bounds, schema_packing_provider, history_cutoff,
      vector_metadata_iterator_provider);
}

HybridTime MissingSchemaHistoryCutoff(const HistoryRetentionDirective& retention) {
  const auto history_cutoff = retention.history_cutoff.primary_cutoff_ht;
  const uint64_t retention_us = FLAGS_xcluster_colocated_missing_schema_rows_retention_sec *
                                MonoTime::kMicrosecondsPerSecond;
  if (!retention.is_transactional_xcluster_target || retention_us == 0 ||
      history_cutoff.is_special()) {
    return history_cutoff;
  }
  const auto cutoff_us = history_cutoff.GetPhysicalValueMicros();
  return cutoff_us > retention_us ? HybridTime::FromMicros(cutoff_us - retention_us)
                                  : HybridTime::kMin;
}

class DocDBCompactionFeed : public rocksdb::CompactionFeed, public PackedRowFeed {
 public:
  DocDBCompactionFeed(
      rocksdb::CompactionReason compaction_reason,
      rocksdb::CompactionFeed* next_feed,
      const HistoryRetentionDirective& retention,
      const CompactionHybridTimeConstraints& hybrid_time_limits,
      rocksdb::BoundaryValuesExtractor* boundary_extractor,
      const KeyBounds* key_bounds,
      SchemaPackingProvider* schema_packing_provider,
      DocVectorMetadataIteratorProvider* vector_metadata_iterator_provider,
      const CompactionMetrics& metrics)
      : next_feed_(*next_feed),
        retention_directive_(retention),
        // Use max write id, to be sure that entries with hybrid time equals to history cutoff
        // would not be garbage collected.
        encoded_history_cutoff_information_(retention_directive_.history_cutoff),
        encoded_missing_schema_cutoff_(
            MissingSchemaHistoryCutoff(retention_directive_), kMaxWriteId),
        key_bounds_(key_bounds),
        // We use min write id for two fields below to correctly handle entries with
        // matching hybrid time.
        encoded_min_other_data_ht_(
            retention_directive_.retain_delete_markers_in_major_compaction
                ? HybridTime::kMin : hybrid_time_limits.other_min,
            kMinWriteId),
        encoded_repack_min_ht_(hybrid_time_limits.repack_range_min, kMaxWriteId),
        encoded_repack_max_ht_(hybrid_time_limits.repack_range_max, kMinWriteId),
        could_change_key_range_(!CanHaveOtherDataBefore(
            EncodedDocHybridTime(hybrid_time_limits.input_min, kMinWriteId))),
        boundary_extractor_(boundary_extractor),
        packed_row_(this, schema_packing_provider, retention_directive_.history_cutoff),
        vector_metadata_filter_(CreateVectorMetadataFilter(
            compaction_reason, key_bounds_, schema_packing_provider,
            retention_directive_.history_cutoff, vector_metadata_iterator_provider)),
        metrics_(metrics) {
    // TODO: switch this to VLOG if it becomes too chatty.
    LOG(DETAIL)
        << "DocDB compaction feed, min_other_data_ht: " << encoded_min_other_data_ht_.ToString()
        << ", history_cutoff = " << retention_directive_.history_cutoff
        << ", repack range: " << encoded_repack_min_ht_.ToString()
        << " - " << encoded_repack_max_ht_.ToString();
  }

  Status Feed(const Slice& internal_key, const Slice& value) override;

  Status UpdateMeta(rocksdb::FileMetaData* meta) {
    if (could_change_key_range_) {
      meta->smallest.user_values = smallest_;
      meta->largest.user_values = largest_;
    }
    return packed_row_.UpdateMeta(meta);
  }

  Status ForwardToNextFeed(const Slice& key, const Slice& value) {
    if (!packed_row_.active()) {
      return PassToNextFeed(key, value, doc_key_serial_);
    }

    auto* pending_row = static_cast<PendingEntry*>(pending_rows_arena_.AllocateBytesAligned(
        sizeof(PendingEntry) + key.size() + value.size(), alignof(PendingEntry)));
    pending_row->next = nullptr;
    pending_row->doc_key_serial = doc_key_serial_;
    pending_row->key_size = key.size();
    pending_row->value_size = value.size();
    *last_pending_row_next_ = pending_row;
    last_pending_row_next_ = &pending_row->next;
    char* data = pointer_cast<char*>(pending_row) + sizeof(PendingEntry);
    memcpy(data, key.data(), key.size());
    data += key.size();
    memcpy(data, value.data(), value.size());
    return Status::OK();
  }

  Status FeedPackedRow(const Slice& key, const Slice& value, size_t doc_key_serial) override {
    RETURN_NOT_OK(PassToNextFeed(key, value, doc_key_serial));

    auto* pending_row = first_pending_row_;
    if (!pending_row) {
      return Status::OK();
    }

    while (pending_row) {
      char* data = pointer_cast<char*>(pending_row) + sizeof(PendingEntry);
      Slice pending_key(data, pending_row->key_size);
      data += pending_row->key_size;
      Slice pending_value(data, pending_row->value_size);
      RETURN_NOT_OK(PassToNextFeed(pending_key, pending_value, pending_row->doc_key_serial));
      pending_row = pending_row->next;
    }

    pending_rows_arena_.Reset(ResetMode::kKeepLast);
    first_pending_row_ = nullptr;
    last_pending_row_next_ = &first_pending_row_;
    return Status::OK();
  }

  Status Flush() override {
    RETURN_NOT_OK(packed_row_.Flush());
    if (first_pending_row_) {
      return STATUS(IllegalState, "Have pending rows after packed row flush");
    }
    return next_feed_.Flush();
  }

  void CompactionFinished() {
    // Vector index metadata filter may hold an iterator to the Rocks DB. The iterator
    // must be freed while the compaction is being finished and DB mutex is unheld.
    vector_metadata_filter_.reset();
  }

 private:
  // Assigns prev_key_ from memory addressed by data. The length of key is taken from
  // sub_key_ends_ and same_bytes are reused.
  void AssignPrevKey(const char* data, size_t same_bytes);

  Status PassToNextFeed(const Slice& key, const Slice& value, size_t doc_key_serial) {
    if (last_passed_doc_key_serial_ != doc_key_serial) {
      RSTATUS_DCHECK_GT(doc_key_serial, last_passed_doc_key_serial_, InternalError,
                        Format("Doc key serial stream failure for key $0", key.ToDebugHexString()));
      RETURN_NOT_OK(UpdateBoundaryValues(key));
      last_passed_doc_key_serial_ = doc_key_serial;
    }
    return next_feed_.Feed(key, value);
  }

  Status UpdateBoundaryValues(const Slice& key) {
    if (!could_change_key_range_) {
      return Status::OK();
    }
    user_values_.clear();
    RETURN_NOT_OK(boundary_extractor_->Extract(rocksdb::ExtractUserKey(key), &user_values_));
    rocksdb::UpdateUserValues(user_values_, storage::UpdateUserValueType::kSmallest, &smallest_);
    rocksdb::UpdateUserValues(user_values_, storage::UpdateUserValueType::kLargest, &largest_);
    return Status::OK();
  }

  bool CanHaveOtherDataBefore(const EncodedDocHybridTime& ht) const {
    return ht >= encoded_min_other_data_ht_;
  }

  // DecodeDocKeyAndSubKeyEnds pushes no doc-key end for the empty DocKey of a table tombstone,
  // leaving only the coprefix end.
  Result<bool> IsTableTombstone(Slice value) const {
    return sub_key_ends_.size() == 1 && VERIFY_RESULT(dockv::Value::IsTombstoned(value));
  }

  // Whether the tombstone with the key is a table tombstone of a colocated table which must be
  // kept, see DocVectorMetadataIteratorProvider::ShouldKeepTableTombstone.
  Result<bool> ShouldKeepTableTombstone(
      Slice key, dockv::KeyEntryType key_type, const EncodedDocHybridTime& doc_ht) const {
    if (key_type != dockv::KeyEntryType::kColocationId || sub_key_ends_.size() != 1) {
      return false;
    }
    return vector_metadata_filter_->ShouldKeepTableTombstone(
        key.Prefix(sub_key_ends_[0]), VERIFY_RESULT(doc_ht.Decode()).hybrid_time());
  }

  // An xCluster target gets an index's backfill rows before it runs the CREATE INDEX, so they
  // have no schema yet. Keep such rows up to xcluster_colocated_missing_schema_rows_retention_sec
  // below the history cutoff, unless a table tombstone covers them.
  bool InXClusterMissingSchemaRetentionWindow(
      dockv::KeyEntryType key_type, const EncodedDocHybridTime& doc_ht,
      const EncodedDocHybridTime& history_cutoff) const {
    return key_type == dockv::KeyEntryType::kColocationId &&
           packed_row_.active_coprefix_missing_schema() &&
           doc_ht <= history_cutoff &&
           doc_ht > encoded_missing_schema_cutoff_ &&
           doc_ht > packed_row_.active_coprefix_missing_schema_table_tombstone_ht();
  }

  inline Expiration CalcExpiration(
      bool is_ttl_row, const Expiration& popped_exp, MonoDelta ttl,
      LazyHybridTime* doc_ht) {
    if (within_merge_block_) {
      return popped_exp;
    }

    const auto& last_expiration = LastExpiration();
    if (ttl == ValueControlFields::kMaxTtl && !is_ttl_row) {
      return last_expiration;
    }

    auto ht = doc_ht->Get();
    if (!ht.ok()) {
      LOG(DFATAL) << "Failed to decode doc hybrid time for expiration: " << doc_ht;
      return last_expiration;
    }
    if (*ht < last_expiration.write_ht) {
      return last_expiration;
    }

    return Expiration(*ht, ttl);
  }

  const Expiration& LastExpiration() const {
    if (overwrite_.empty()) {
      static const Expiration kDefaultExpiration;
      return kDefaultExpiration;
    }
    return overwrite_.back().expiration;
  }

  rocksdb::CompactionFeed& next_feed_;
  const HistoryRetentionDirective retention_directive_;
  EncodedHistoryCutoff encoded_history_cutoff_information_;
  const EncodedDocHybridTime encoded_missing_schema_cutoff_;
  const KeyBounds* key_bounds_;
  const EncodedDocHybridTime encoded_min_other_data_ht_;
  const EncodedDocHybridTime encoded_repack_min_ht_;
  const EncodedDocHybridTime encoded_repack_max_ht_;
  const bool could_change_key_range_;
  rocksdb::BoundaryValuesExtractor* boundary_extractor_;
  ValueBuffer new_value_buffer_;

  std::vector<char> prev_key_;

  // Result of DecodeMetaSubKeyEnds() or DecodeDocKeyAndSubKeyEnds() for prev_key_.
  boost::container::small_vector<size_t, 16> sub_key_ends_;

  size_t last_passed_doc_key_serial_ = 0;
  // Serial number of doc key in processed key stream.
  size_t doc_key_serial_ = 0;
  // Whether the doc key of prev_key_ is a row of the CDC table below its garbage collection bound,
  // so that every entry of it is dropped.
  bool drop_doc_key_below_cdc_table_gc_bound_ = false;
  boost::container::small_vector<rocksdb::UserBoundaryValueRef, 0x10> user_values_;
  boost::container::small_vector<rocksdb::UserBoundaryValue, 0x10> smallest_;
  boost::container::small_vector<rocksdb::UserBoundaryValue, 0x10> largest_;

  // A stack of highest hybrid_times lower than or equal to history_cutoff_ at which parent
  // subdocuments of the key that has just been processed, or the subdocument / primitive value
  // itself stored at that key itself, were fully overwritten or deleted. A full overwrite of a
  // parent document is considered a full overwrite of all its subdocuments at every level for the
  // purpose of this definition. Therefore, the following inequalities hold:
  //
  // overwrite_ht_[0] <= ... <= overwrite_ht_[N - 1] <= history_cutoff_
  //
  // The following example shows contents of RocksDB being compacted, as well as the state of the
  // overwrite_ht_ stack and how it is being updated at each step. history_cutoff_ is 25 in this
  // example.
  //
  // RocksDB key/value                    | overwrite_ht_ | Feed logic
  // ----------------------------------------------------------------------------------------------
  // doc_key1 HT(30) -> {}                | [MinHT]       | Always keeping the first entry
  // doc_key1 HT(20) -> DEL               | [20]          | 20 >= MinHT, keeping the entry
  //                                      |               | ^^    ^^^^^
  //                                      | Note: we're comparing the hybrid_time in this key with
  //                                      | the previous stack top of overwrite_ht_.
  //                                      |               |
  // doc_key1 HT(10) -> {}                | [20]          | 10 < 20, deleting the entry
  // doc_key1 subkey1 HT(35) -> "value4"  | [20, 20]      | 35 >= 20, keeping the entry
  //                     ^^               |      ^^       |
  //                      \----------------------/ HT(35) is higher than history_cutoff_, so we're
  //                                      |        just duplicating the top value on the stack
  //                                      |        HT(20) this step.
  //                                      |               |
  // doc_key1 subkey1 HT(23) -> "value3"  | [20, 23]      | 23 >= 20, keeping the entry
  //                                      |      ^^       |
  //                                      |      Now we have actually found a hybrid_time that is
  //                                      |      <= history_cutoff_, so we're replacing the stack
  //                                      |      top with that hybrid_time.
  //                                      |               |
  // doc_key1 subkey1 HT(21) -> "value2"  | [20, 23]      | 21 < 23, deleting the entry
  // doc_key1 subkey1 HT(15) -> "value1"  | [20, 23]      | 15 < 23, deleting the entry

  std::vector<OverwriteData> overwrite_;

  // We use this to only log a message that the feed is being used once on the first call to
  // the Filter function.
  bool within_merge_block_ = false;

  PackedRowData packed_row_;
  Arena pending_rows_arena_;

  struct PendingEntry {
    PendingEntry* next;
    size_t doc_key_serial; // Serial number of stored doc key.
    size_t key_size;
    size_t value_size;
  };

  PendingEntry* first_pending_row_ = nullptr;
  PendingEntry** last_pending_row_next_ = &first_pending_row_;

  std::unique_ptr<VectorMetadataFilter> vector_metadata_filter_;

  const CompactionMetrics metrics_;
};

// ------------------------------------------------------------------------------------------------

namespace {

inline bool IsMetaKey(dockv::KeyEntryType key_type) {
  // Checking for regular db meta keys only since it is not expected DocDBCompactionFeed
  // to be used for intents db.
  return dockv::IsRegularDBMetaKeyType(key_type);
}

Result<size_t> DecodeMetaKeySize(Slice key) {
  switch (dockv::DecodeKeyEntryType(key)) {
    case yb::dockv::KeyEntryType::kVectorIndexMetadata:
      return dockv::EncodedDocVectorKeySize(key);

    case dockv::KeyEntryType::kTransactionApplyState:
      // It could be handled by DocKey since it matches its expected structure.
      return dockv::DocKey::EncodedSize(key, dockv::DocKeyPart::kWholeDocKey);

    default: {
      auto status = STATUS_FORMAT(
          InvalidArgument, "Unexpected meta key $0", key.ToDebugHexString());
      LOG_WITH_FUNC(DFATAL) << status;
      return status;
    }
  }
}

// A caller must take care the `key` is a MetaKey.
Status DecodeMetaSubKeyEnds(Slice key, boost::container::small_vector_base<size_t>& out) {
  // Sanity checks for input args.
  DCHECK(IsMetaKey(dockv::DecodeKeyEntryType(key)));

  if (out.empty()) {
    const auto size = VERIFY_RESULT(DecodeMetaKeySize(key));
    out.push_back(size);
  } else {
    // It is supposed that if `out` contains more than zero elements, then the first one should
    // match corresponding meta key and it is not expected to have any meta sub keys as of now.
    // Let's make a DEBUG only sanity check for the scenario.
    DCHECK_EQ(out.size(), 1);
    DCHECK_EQ(out.front(), VERIFY_RESULT(DecodeMetaKeySize(key)));
  }

  return Status::OK();
}

// Whether doc_key has the shape of a key of the CDC table, a hash code and the hashed components
// followed by commit_time as an int64 range component, with commit_time below bound. The CDC table
// is not colocated, so a key with a cotable or colocation id does not have that shape.
Result<bool> IsCdcTableKeyBelowGcBound(Slice doc_key, uint64_t bound) {
  dockv::DocKeyDecoder decoder(doc_key);
  if (VERIFY_RESULT(decoder.DecodeCotableId()) || VERIFY_RESULT(decoder.DecodeColocationId()) ||
      !VERIFY_RESULT(decoder.DecodeHashCode())) {
    return false;
  }
  while (!decoder.GroupEnded()) {
    RETURN_NOT_OK(decoder.DecodeKeyEntryValue());
  }
  RETURN_NOT_OK(decoder.ConsumeGroupEnd());
  if (decoder.GroupEnded()) {
    return false;
  }
  dockv::KeyEntryValue commit_time;
  RETURN_NOT_OK(decoder.DecodeKeyEntryValue(&commit_time));
  if (commit_time.type() != dockv::KeyEntryType::kInt64) {
    return false;
  }
  const auto value = commit_time.GetInt64();
  return value >= 0 && static_cast<uint64_t>(value) < bound;
}

} // namespace

Status DocDBCompactionFeed::Feed(const Slice& internal_key, const Slice& value) {
  const auto key = internal_key.WithoutSuffix(rocksdb::kLastInternalComponentSize);
  const auto key_type = dockv::DecodeKeyEntryType(key);
  const auto is_sub_doc_key = !IsMetaKey(key_type);

  VLOG(4) << "Feed: " << internal_key.ToDebugHexString() << "/"
          << dockv::SubDocKey::DebugSliceToString(key) << " => " << value.ToDebugHexString();

  // Just remove intent records from regular DB, because it was a beta feature.
  // Currently intents are stored in separate DB. Added for backward compatibility.
  if (key_type == dockv::KeyEntryType::kObsoleteIntentPrefix) {
    return Status::OK();
  }

  if (is_sub_doc_key && !IsWithinBounds(key_bounds_, key)) {
    // If we reach this point, then we're processing a record which should have been excluded by
    // proper use of GetLiveRanges(). We include this as a sanity check, but we should never get
    // here.
    LOG(DFATAL) << "Unexpectedly filtered out-of-bounds key during compaction: "
        << dockv::SubDocKey::DebugSliceToString(key)
        << " with bounds: " << key_bounds_->ToString();
    return Status::OK();
  }

  // Filtering vector index reverse mapping records whose ybctid is out of key_bounds.
  if (key_type == dockv::KeyEntryType::kVectorIndexMetadata &&
      VERIFY_RESULT(vector_metadata_filter_->Filter(key, value)) ==
          rocksdb::FilterDecision::kDiscard) {
    return Status::OK();
  }

  auto same_bytes = strings::MemoryDifferencePos(
      key.data(), prev_key_.data(), std::min(key.size(), prev_key_.size()));

  // The number of initial components (including cotable_id, document key and subkeys) that this
  // SubDocKey shares with previous one. This does not care about the hybrid_time field.
  size_t num_shared_components;
  if (!same_bytes) {
    // There is special case, when we move from key w/o cotable to key with cotable.
    // sub_key_ends_[0] will be 0, and logic below would never update it.
    num_shared_components = 0;
  } else {
    num_shared_components = sub_key_ends_.size();
    VLOG_WITH_FUNC(4) << "Old sub_key_ends: " << AsString(sub_key_ends_) << ", same bytes: "
                      << same_bytes;
    while (num_shared_components > 0 && sub_key_ends_[num_shared_components - 1] > same_bytes) {
      --num_shared_components;
    }
  }

  VLOG_WITH_FUNC(4) << "num_shared_components: " << num_shared_components << ", overwrite: "
                    << AsString(overwrite_);

  // Check if a key has been changed. It depends on the type of the record:
  // - for SubDocKey, the first component is a cotable and the second component is a DocKey,
  //   so num_shared_components < 2 means a new row (same cotable does not mean the same row).
  // - for MetaKey, only two types are supported: kVectorReverseMapping and kTransactionApplyState,
  //   both consist of a single component (Id), so num_shared_components < 1 means a new row.
  const bool new_doc_key = num_shared_components < (is_sub_doc_key ? 2 : 1);
  if (new_doc_key) {
    VLOG_WITH_FUNC(4) << "Flush on new key, num_shared_components: " << num_shared_components;
    RETURN_NOT_OK(packed_row_.Flush());
    ++doc_key_serial_;
  }

  sub_key_ends_.resize(num_shared_components);

  if (is_sub_doc_key) {
    RETURN_NOT_OK(dockv::SubDocKey::DecodeDocKeyAndSubKeyEnds(key, &sub_key_ends_));
    VLOG_WITH_FUNC(4) << "SubDocKey sub_key_ends: " << AsString(sub_key_ends_);

    RETURN_NOT_OK(packed_row_.UpdateCoprefix(key.Prefix(sub_key_ends_[0])));
  } else {
    RETURN_NOT_OK(DecodeMetaSubKeyEnds(key, sub_key_ends_));
    VLOG_WITH_FUNC(4) << "MetaKey sub_key_ends: " << AsString(sub_key_ends_);
  }

  const size_t new_stack_size = sub_key_ends_.size();

  // Remove overwrite hybrid_times for components that are no longer relevant for the current
  // SubDocKey.
  if (num_shared_components < overwrite_.size()) {
    overwrite_.erase(overwrite_.begin() + num_shared_components, overwrite_.end());
    DVLOG_WITH_FUNC(4) << "Adjusted overwrite: " << AsString(overwrite_);
  }

  if (new_doc_key && retention_directive_.cdc_table_gc_bound.is_valid()) {
    drop_doc_key_below_cdc_table_gc_bound_ = false;
    // sub_key_ends_ has no doc key end for the empty DocKey of a table tombstone.
    if (is_sub_doc_key && sub_key_ends_.size() > 1) {
      auto below = IsCdcTableKeyBelowGcBound(
          key.Prefix(sub_key_ends_[1]), retention_directive_.cdc_table_gc_bound.ToUint64());
      if (below.ok()) {
        drop_doc_key_below_cdc_table_gc_bound_ = *below;
      } else {
        LOG(DFATAL) << "Failed to decode " << key.ToDebugHexString()
                    << " as a key of the CDC table: " << below.status();
      }
    }
  }
  // Not held back until the history cutoff passes the row, as other deletes are: slots read only at
  // or above the bound, and waiting would let what holds the cutoff, such as a PITR schedule, hold
  // garbage collection too. Only other readers of the table, such as an admin's SELECT that started
  // before the compaction, can notice.
  if (drop_doc_key_below_cdc_table_gc_bound_) {
    // Keeps prev_key_ in step with sub_key_ends_, which the next key's shared prefix is taken from.
    AssignPrevKey(key.cdata(), same_bytes);
    return Status::OK();
  }
  EncodedDocHybridTime encoded_doc_ht;
  RETURN_NOT_OK(DocHybridTime::EncodedFromEnd(key, &encoded_doc_ht));
  // We're comparing the hybrid time in this key with the stack top of overwrite_ht_ after
  // truncating the stack to the number of components in the common prefix of previous and current
  // key.
  //
  // Example (history_cutoff_ = 12):
  // --------------------------------------------------------------------------------------------
  // Key          overwrite_ht_ stack and relevant notes
  // --------------------------------------------------------------------------------------------
  // k1 T10       [MinHT]
  //
  // k1 T5        [T10]
  //
  // k1 col1 T11  [T10, T11]
  //
  // k1 col1 T7   The stack does not get truncated (shared prefix length is 2), so
  //              prev_overwrite_ht = 11. Removing this entry because 7 < 11.
  //              The stack stays at [T10, T11].
  //
  // k1 col2 T9   Truncating the stack to [T10], setting prev_overwrite_ht to 10, and therefore
  //              deciding to remove this entry because 9 < 10.
  //
  EncodedDocHybridTime prev_overwrite_ht(
      overwrite_.empty() ? DocHybridTime::EncodedMin() : overwrite_.back().encoded_doc_ht);

  // We only keep entries with hybrid_time equal to or later than the latest time the subdocument
  // was fully overwritten or deleted prior to or at the history cutoff time. The intuition is that
  // key/value pairs that were overwritten at or before history cutoff time will not be visible at
  // history cutoff time or any later time anyway.
  //
  // Furthermore, we only need to update the overwrite hybrid_time stack in case we have decided to
  // keep the new entry. Otherwise, the current entry's hybrid time ht is less than the previous
  // overwrite hybrid_time prev_overwrite_ht, and therefore it does not provide any new information
  // about key/value pairs that follow being overwritten at a particular hybrid time. Another way to
  // explain this is to look at the logic that follows. If we don't early-exit here while ht is less
  // than prev_overwrite_ht, we'll end up adding more prev_overwrite_ht values to the overwrite
  // hybrid_time stack, and we might as well do that while handling the next key/value pair that
  // does not get cleaned up the same way as this one.
  //
  // TODO: When more merge records are supported, isTtlRow should be redefined appropriately.
  bool is_ttl_row = dockv::IsMergeRecord(value);
  bool skip = encoded_doc_ht < prev_overwrite_ht && !is_ttl_row;
  VLOG_WITH_FUNC(4) << "Ht: " << encoded_doc_ht.ToString()
                    << ", prev_overwrite_ht: " << prev_overwrite_ht.ToString()
                    << ", is_ttl_row: " << is_ttl_row
                    << ", skip: " << skip;
  if (skip) {
    return Status::OK();
  }

  // Every subdocument was fully overwritten at least at the time any of its parents was fully
  // overwritten.
  if (overwrite_.size() < new_stack_size - 1) {
    overwrite_.resize(new_stack_size - 1, {prev_overwrite_ht, LastExpiration()});
    DVLOG_WITH_FUNC(4) << "Resize overwrite: " << AsString(overwrite_);
  }

  Expiration popped_exp = overwrite_.empty() ? Expiration() : overwrite_.back().expiration;
  // This will happen in case previous key has the same document key and subkeys as the current
  // key, and the only difference is in the hybrid_time. We want to replace the hybrid_time at the
  // top of the overwrite_ht stack in this case. It's a common case for vector index mapping.
  if (overwrite_.size() == new_stack_size) {
    overwrite_.pop_back();
  }

  // Check whether current key is the same as the previous key, except for the timestamp.
  if (same_bytes != sub_key_ends_.back()) {
    within_merge_block_ = false;
  } else {
    VLOG_WITH_FUNC(4) << "Same key as previous except HT";
  }

  // See if we found a higher hybrid time not exceeding the history cutoff hybrid time at which the
  // subdocument (including a primitive value) rooted at the current key was fully overwritten.
  // In case of ht > history_cutoff_, we just keep the parent document's highest known overwrite
  // hybrid time that does not exceed the cutoff hybrid time. In that case this entry is obviously
  // too new to be garbage-collected.
  HybridTime chosen_doc_ht =
      retention_directive_.history_cutoff.primary_cutoff_ht;
  EncodedDocHybridTime encoded_chosen_doc_ht =
      encoded_history_cutoff_information_.primary_cutoff_encoded;
  // For cotables on master, use the cotables_cutoff_ht.
  if (key_type == dockv::KeyEntryType::kTableId &&
      retention_directive_.history_cutoff.cotables_cutoff_ht) {
    encoded_chosen_doc_ht =
        encoded_history_cutoff_information_.cotables_cutoff_encoded;
    chosen_doc_ht =
        retention_directive_.history_cutoff.cotables_cutoff_ht;
  }
  if (InXClusterMissingSchemaRetentionWindow(key_type, encoded_doc_ht, encoded_chosen_doc_ht)) {
    // Record the time of a table tombstone at or below the cutoff, so the window still honors it.
    if (VERIFY_RESULT(IsTableTombstone(value))) {
      packed_row_.set_active_coprefix_missing_schema_table_tombstone(encoded_doc_ht);
    }
    // Use the lower cutoff, so the check below keeps this entry.
    encoded_chosen_doc_ht = encoded_missing_schema_cutoff_;
  }
  VLOG_WITH_FUNC(4) << "Chosen hybrid time cutoff: " << encoded_chosen_doc_ht.ToString();

  if (encoded_doc_ht > encoded_chosen_doc_ht) {
    AssignPrevKey(key.cdata(), same_bytes);
    overwrite_.push_back({prev_overwrite_ht, LastExpiration()});
    VLOG_WITH_FUNC(4)
        << "Feed to next because of history cutoff: " << encoded_doc_ht.ToString() << ", "
        << encoded_chosen_doc_ht.ToString() << ", overwrite: " << AsString(overwrite_);
    auto value_slice = value;
    RETURN_NOT_OK(ValueControlFields::Decode(&value_slice));
    if (IsPackedRow(dockv::DecodeValueEntryType(value_slice))) {
      // Check packed row version for rows left untouched.
      RETURN_NOT_OK(packed_row_.ProcessForwardedPackedRow(value_slice));
    }
    return ForwardToNextFeed(internal_key, value);
  }

  // Only drop row with missing schema if the row is outside the history cutoff.
  // This is used for xCluster DDL replication to handle upcoming colocated tables that have not yet
  // been created on the target side.
  if (packed_row_.active_coprefix_missing_schema()) {
    VLOG_WITH_FUNC(3) << "Active coprefix missing schema: " << key.ToDebugHexString()
                      << " => " << value.ToDebugHexString();
    // During partial compaction, removing tombstones may expose older records from SST files not
    // included in this compaction. This is relevant because cotable_id/colocation_id can be
    // reused. For example: https://github.com/yugabyte/yugabyte-db/issues/28314.
    if (CanHaveOtherDataBefore(encoded_doc_ht)) {
      // If a table-level tombstone (empty DocKey) is present, it masks all row-level data,
      // making individual row tombstones redundant.
      if (VERIFY_RESULT(IsTableTombstone(value))) {
        packed_row_.set_active_coprefix_missing_schema_table_tombstone(encoded_doc_ht);
        VLOG_WITH_FUNC(3) << "Active coprefix missing schema: keeping table-level tombstone";
        return ForwardToNextFeed(internal_key, value);
      }
      if (!packed_row_.active_coprefix_missing_schema_has_table_tombstone() &&
          VERIFY_RESULT(dockv::Value::IsTombstoned(value))) {
        // Having a row-level tombstone without a table-level tombstone for a missing-schema
        // coprefix is not generally expected. However, let's be conservative here and keep
        // the row-level tombstone. Maybe some info/warning would be useful here.
        VLOG_WITH_FUNC(3) << "Active coprefix missing schema: keeping row-level tombstone";
        return ForwardToNextFeed(internal_key, value);
      }
    }

    return Status::OK();
  }

  // Filtering vector index reverse mapping records past history cutoff.
  if (key_type == dockv::KeyEntryType::kVectorIndexMetadata &&
      VERIFY_RESULT(vector_metadata_filter_->FilterRetained(key, value)) ==
          rocksdb::FilterDecision::kDiscard) {
    return Status::OK();
  }

  Slice value_slice = value;
  Slice intent_doc_ht;
  ValueControlFields control_fields = VERIFY_RESULT(ValueControlFields::DecodeWithIntentDocHt(
      &value_slice, &intent_doc_ht));
  LazyHybridTime lazy_ht(encoded_doc_ht);

  // Check for columns deleted from the schema. This is done regardless of whether this is a
  // major or minor compaction.
  //
  // TODO: could there be a case when there is still a read request running that uses an old schema,
  //       and we end up removing some data that the client expects to see?
  if (sub_key_ends_.size() > 1) {
    DCHECK(is_sub_doc_key);
    // 0 - end of cotable id section.
    // 1 - end of doc key section.
    // Column ID is the first subkey in every row.
    auto doc_key_size = sub_key_ends_[1];
    auto sub_key_type = dockv::DecodeKeyEntryType(key[doc_key_size]);
    VLOG_WITH_FUNC(4) << "First subkey type: " << sub_key_type;
    if (sub_key_type == dockv::KeyEntryType::kColumnId ||
        sub_key_type == dockv::KeyEntryType::kSystemColumnId) {
      Slice column_id_slice = key.WithoutPrefix(doc_key_size + 1);
      auto column_id = VERIFY_RESULT(ColumnId::Decode(&column_id_slice));

      if (packed_row_.ColumnDeleted(column_id)) {
        return Status::OK();
      }

      bool start_packing =
          !packed_row_.active() &&
          packed_row_.can_start_packing() &&
          // Start packing only for rows with liveness column.
          column_id == dockv::KeyEntryValue::kLivenessColumn.GetColumnId() &&
          // Don't start packing with deleted columns. TODO check if it is necessary.
          !value_slice.starts_with(dockv::ValueEntryTypeAsChar::kTombstone) &&
          // Don't start packing if we already passed columns for this key.
          // Could happen because of history retention.
          doc_key_serial_ != last_passed_doc_key_serial_ &&
          !CanHaveOtherDataBefore(encoded_doc_ht) &&
          encoded_doc_ht < encoded_repack_max_ht_ &&
          encoded_doc_ht > encoded_repack_min_ht_;
      VLOG_WITH_FUNC(4)
          << "Packed row active: " << packed_row_.active() << ", can start packing: "
          << packed_row_.can_start_packing() << ", doc_key_serial: " << doc_key_serial_
          << ", last_passed_doc_key_serial: " << last_passed_doc_key_serial_
          << ", can have other data before: " << CanHaveOtherDataBefore(encoded_doc_ht)
          << ", start packing: " << start_packing
          << ", encoded_doc_ht: " << encoded_doc_ht.ToString()
          << ", encoded_repack_max_ht_: " << encoded_repack_max_ht_.ToString()
          << ", repack allowed: " << packed_row_.repack_allowed();
      if (start_packing) {
        RETURN_NOT_OK(packed_row_.StartPacking(
            internal_key, doc_key_size, encoded_doc_ht, doc_key_serial_, control_fields));
        AssignPrevKey(key.cdata(), same_bytes);
      }
      if (packed_row_.can_start_packing() && packed_row_.repack_allowed()) {
        // Like a column, a liveness entry at or above the repack window is kept: data outside this
        // compaction may sit between it and the packed row, and its CDR stamp must stay above that.
        if (encoded_doc_ht < encoded_repack_max_ht_) {
          if (sub_key_type == dockv::KeyEntryType::kSystemColumnId &&
              column_id == dockv::KeyEntryValue::kLivenessColumn.GetColumnId()) {
            return packed_row_.ProcessLivenessColumn(encoded_doc_ht, control_fields);
          }
          // Return if column was processed by packed row.
          auto encoded_control_fields_size = value_slice.data() - value.data();
          if (VERIFY_RESULT(packed_row_.ProcessColumn(
                  column_id, value, encoded_doc_ht, control_fields, intent_doc_ht,
                  encoded_control_fields_size, &lazy_ht))) {
            return Status::OK();
          }
        }
      }
    }
  }

  const auto& overwrite_ht = is_ttl_row || prev_overwrite_ht > encoded_doc_ht
      ? prev_overwrite_ht : encoded_doc_ht;

  const auto value_type = dockv::DecodeValueEntryType(value_slice);

  // If within the merge block.
  //     If the row is a TTL row, delete it.
  //     Otherwise, replace it with the cached TTL (i.e., apply merge).
  // Otherwise,
  //     If this is a TTL row, cache TTL (start merge block).
  //     If normal row, compute its ttl and continue.

  auto expiration = CalcExpiration(is_ttl_row, popped_exp, control_fields.ttl, &lazy_ht);

  overwrite_.push_back({overwrite_ht, expiration});
  DVLOG_WITH_FUNC(4) << "Overwrite: " << AsString(overwrite_);

  if (overwrite_.size() != new_stack_size) {
    return STATUS_FORMAT(Corruption, "Overwrite size does not match new_stack_size: $0 vs $1",
                         overwrite_.size(), new_stack_size);
  }
  AssignPrevKey(key.cdata(), same_bytes);

  // If we are backfilling an index table, we want to preserve the delete markers in the table
  // until the backfill process is completed. For other normal use cases, delete markers/tombstones
  // can be cleaned up on a major compaction.
  // retention_.retain_delete_markers_in_major_compaction will be set to true until the index
  // backfill is complete.
  //
  // Tombstones at or below the history cutoff hybrid_time can always be cleaned up on full (major)
  // compactions. However, we do need to update the overwrite hybrid time stack in this case (as we
  // just did), because this deletion (tombstone) entry might be the only reason for cleaning up
  // more entries appearing at earlier hybrid times.
  // TODO(vector_index): optimization https://github.com/yugabyte/yugabyte-db/issues/28755.
  //
  // Exception: a column tombstone can shadow a value stored inside a packed row rather than a
  // standalone entry. The overwrite logic above never rewrites the packed row itself, so removing
  // such a tombstone is only safe when it was merged into the packed row (ProcessColumn consumed
  // the entry above and we never get here) or when no live packed row for this doc key
  // participates in the compaction (packed_row_ is not active). If the row is packed but the
  // merge did not happen -- e.g. packing is disabled via gflags so can_start_packing() is false,
  // or repack is not allowed for this row -- dropping the tombstone would resurrect the
  // pre-delete column value. Keep it; a later compaction that performs the merge collects it.
  //
  // Exception: a table tombstone that a vector index of the table still needs, see
  // DocVectorMetadataIteratorProvider::ShouldKeepTableTombstone.
  bool keeping_unmerged_column_tombstone = false;
  if (value_type == dockv::ValueEntryType::kTombstone && !CanHaveOtherDataBefore(encoded_doc_ht) &&
      !VERIFY_RESULT(ShouldKeepTableTombstone(key, key_type, encoded_doc_ht))) {
    if (!packed_row_.active()) {
      DVLOG_WITH_FUNC(4) << "Skipping due to Tombstoned value and no data before";
      return Status::OK();
    }
    if (!FLAGS_docdb_keep_unmerged_column_tombstones_over_packed_row) {
      // Only a tombstone that genuinely shadows a carried packed row resurrects a value when
      // dropped; the individual-columns exemption is the one the RSTATUS_DCHECK below spells out.
      if (!packed_row_.packing_from_individual_columns() &&
          encoded_doc_ht > packed_row_.packed_row_doc_ht()) {
        IncrementCounter(metrics_.column_tombstones_dropped_unmerged);
      }
      DVLOG_WITH_FUNC(4) << "Skipping due to Tombstoned value and no data before";
      return Status::OK();
    }
    // A tombstone shadows a carried packed row, never the other way around: the packed row put
    // its own write time on the overwrite stack at the doc key level (see overwrite_ handling
    // above), so a tombstone the packed row overwrites -- one written before it, e.g. before a
    // row delete + re-insert -- was already dropped by the encoded_doc_ht < prev_overwrite_ht
    // check. A row being built from individual columns by StartPacking is exempt: there the
    // tombstone can legitimately be older (e.g. a YCQL upsert rewrote the liveness column after
    // the column delete), and keeping it is still correct since a newer-or-equal entry wins on
    // read.
    RSTATUS_DCHECK(
        packed_row_.packing_from_individual_columns() ||
            encoded_doc_ht > packed_row_.packed_row_doc_ht(),
        Corruption,
        "Column tombstone older than the packed row it should shadow: $0 ($1) vs $2",
        dockv::SubDocKey::DebugSliceToString(key), encoded_doc_ht.ToString(),
        packed_row_.packed_row_doc_ht().ToString());
    keeping_unmerged_column_tombstone = true;
    VLOG_WITH_FUNC(3)
        << "Keeping unmerged column tombstone over active packed row: "
        << dockv::SubDocKey::DebugSliceToString(key);
  }

  // If the entry has the TTL flag, delete the entry.
  if (is_ttl_row) {
    within_merge_block_ = true;
    return Status::OK();
  }

  // Only check for expiration if the current hybrid time is at or below history cutoff.
  // The key could not have possibly expired by history_cutoff_ otherwise.
  MonoDelta true_ttl = dockv::ComputeTTL(expiration.ttl, retention_directive_.table_ttl);
  const auto has_expired = dockv::HasExpiredTTL(
      true_ttl == expiration.ttl ? expiration.write_ht : VERIFY_RESULT(lazy_ht.Get()),
      true_ttl, chosen_doc_ht);
  // As of 02/2017, we don't have init markers for top level documents in QL. As a result, we can
  // compact away each column if it has expired, including the liveness system column. The init
  // markers in Redis wouldn't be affected since they don't have any TTL associated with them and
  // the TTL would default to kMaxTtl which would make has_expired false.
  Slice new_value = value;
  if (has_expired) {
    // This is consistent with the condition we're testing for deletes at the bottom of the function
    // because ht_at_or_below_cutoff is implied by has_expired.
    if (!CanHaveOtherDataBefore(encoded_doc_ht)) {
      return Status::OK();
    }

    // During minor compactions, expired values are written back as tombstones because removing the
    // record might expose earlier values which would be incorrect.
    new_value = dockv::Value::EncodedTombstone();
  } else if (within_merge_block_) {
    if (expiration.ttl != ValueControlFields::kMaxTtl) {
      expiration.ttl += overwrite_.back().expiration.write_ht.PhysicalDiff(
          VERIFY_RESULT(lazy_ht.Get()));
      overwrite_.back().expiration.ttl = expiration.ttl;
      DVLOG_WITH_FUNC(4) << "Last component expiration: " << expiration.ToString();
    }

    control_fields.ttl = expiration.ttl;
    new_value_buffer_.Clear();

    // We are reusing the existing encoded value without decoding/encoding it.
    control_fields.AppendEncoded(&new_value_buffer_);
    new_value_buffer_.Append(value_slice);
    new_value = new_value_buffer_.AsSlice();
    within_merge_block_ = false;
  } else {
    if (!intent_doc_ht.empty()) {
      // Cleanup intent doc hybrid time when we don't need it anymore, packed rows included.
      // See https://github.com/yugabyte/yugabyte-db/issues/4535 for details.
      // Applying a transaction puts the intent doc hybrid time at the start of the value.
      new_value = Slice(intent_doc_ht.end(), value.end());
    }
    if (IsPackedRow(value_type)) {
      return packed_row_.ProcessPackedRow(
          internal_key, sub_key_ends_.back(), new_value, new_value.size() - value_slice.size(),
          control_fields, encoded_doc_ht, doc_key_serial_,
          RepackAllowed(encoded_doc_ht > encoded_repack_min_ht_));
    }
  }

  // Counted here rather than at the decision above because the TTL-expiry branch drops the entry
  // on the same !CanHaveOtherDataBefore condition that guards the tombstone block, so a tombstone
  // can be kept and then dropped a few lines later. Only tombstones that reach the output count.
  if (keeping_unmerged_column_tombstone) {
    IncrementCounter(metrics_.column_tombstones_kept_unmerged);
  }

  VLOG_WITH_FUNC(4) << "Feed next at the end";
  return ForwardToNextFeed(internal_key, new_value);
}

void DocDBCompactionFeed::AssignPrevKey(const char* data, size_t same_bytes) {
  size_t size = sub_key_ends_.back();
  prev_key_.resize(size);
  memcpy(prev_key_.data() + same_bytes, data + same_bytes, size - same_bytes);
}

// DocDB compaction feed. A new instance of this class is created for every compaction.
class DocDBCompactionContext : public rocksdb::CompactionContext {
 public:
  DocDBCompactionContext(
      rocksdb::CompactionReason compaction_reason,
      rocksdb::CompactionFeed* next_feed,
      HistoryRetentionDirective retention,
      const CompactionHybridTimeConstraints& hybrid_time_limits,
      rocksdb::BoundaryValuesExtractor* boundary_extractor,
      const KeyBounds* key_bounds,
      SchemaPackingProvider* schema_packing_provider,
      DocVectorMetadataIteratorProvider* vector_metadata_iterator_provider,
      const CompactionMetrics& metrics);

  ~DocDBCompactionContext() = default;

  rocksdb::CompactionFeed* Feed() override {
    return feed_.get();
  }

  // This indicates we don't have a cached TTL. We need this to be different from kMaxTtl
  // and kResetTtl because a PERSIST call would lead to a cached TTL of kMaxTtl, and kResetTtl
  // indicates no TTL in Cassandra.
  const MonoDelta kNoTtl = MonoDelta::FromNanoseconds(-1);

  // This is used to provide the history_cutoff timestamp to the compaction as a field in the
  // ConsensusFrontier, so that it can be persisted in RocksDB metadata and recovered on bootstrap.
  storage::UserFrontierPtr GetLargestUserFrontier() const override;

  // Returns an empty list when key_ranges_ is not set, denoting that the whole key range of the
  // tablet should be considered live.
  //
  // When key_ranges_ is set, returns two live ranges:
  // (1) A range covering any ApplyTransactionState records which may have been written
  // (2) A range covering all valid keys in key_ranges_, i.e. all user data this tablet is
  //     responsible for.
  std::vector<std::pair<Slice, Slice>> GetLiveRanges() const override;

  Status UpdateMeta(rocksdb::FileMetaData* meta) override {
    return feed_->UpdateMeta(meta);
  }

  void CompactionFinished() override {
    feed_->CompactionFinished();
  }

 private:
  HistoryCutoff history_cutoff_;
  const KeyBounds* key_bounds_;
  std::unique_ptr<DocDBCompactionFeed> feed_;
};

DocDBCompactionContext::DocDBCompactionContext(
    rocksdb::CompactionReason compaction_reason,
    rocksdb::CompactionFeed* next_feed,
    HistoryRetentionDirective retention,
    const CompactionHybridTimeConstraints& hybrid_time_limits,
    rocksdb::BoundaryValuesExtractor* boundary_extractor,
    const KeyBounds* key_bounds,
    SchemaPackingProvider* schema_packing_provider,
    DocVectorMetadataIteratorProvider* vector_metadata_iterator_provider,
    const CompactionMetrics& metrics)
    : history_cutoff_(retention.history_cutoff),
      key_bounds_(key_bounds),
      feed_(std::make_unique<DocDBCompactionFeed>(
          compaction_reason, next_feed, std::move(retention), hybrid_time_limits,
          boundary_extractor, key_bounds, schema_packing_provider,
          vector_metadata_iterator_provider, metrics)) {
}

storage::UserFrontierPtr DocDBCompactionContext::GetLargestUserFrontier() const {
  auto* consensus_frontier = new ConsensusFrontier();
  consensus_frontier->set_history_cutoff_information(history_cutoff_);
  return storage::UserFrontierPtr(consensus_frontier);
}

std::vector<std::pair<Slice, Slice>> DocDBCompactionContext::GetLiveRanges() const {
  static constexpr char kMetaRegionEnd = dockv::KeyEntryTypeAsChar::kTransactionApplyState + 1;
  if (!key_bounds_ || (key_bounds_->lower.empty() && key_bounds_->upper.empty())) {
    return {};
  }

  // TODO: consider concatenating into a single range if first_range.second == second_range.first.
  // This could happen if lower < end_apply_state_region.
  auto meta_region_end = Slice(&kMetaRegionEnd, 1);
  auto first_range = std::make_pair(Slice(), meta_region_end);
  auto second_range = std::make_pair(
    key_bounds_->lower.AsSlice().Less(meta_region_end)
        ? meta_region_end : key_bounds_->lower.AsSlice(),
    key_bounds_->upper.AsSlice());

  return {first_range, second_range};
}

} // namespace

std::optional<dockv::PackedRowVersion> PackedRowVersion(TableType table_type, bool is_colocated) {
  switch (table_type) {
    case TableType::YQL_TABLE_TYPE:
      if (FLAGS_ycql_enable_packed_row) {
        return dockv::PackedRowVersion::kV1;
      }
      return std::nullopt;
    case TableType::PGSQL_TABLE_TYPE:
      if (!ShouldYsqlPackRow(is_colocated)) {
        return std::nullopt;
      }
      return FLAGS_ysql_use_packed_row_v2 ? dockv::PackedRowVersion::kV2
                                          : dockv::PackedRowVersion::kV1;
    case TableType::REDIS_TABLE_TYPE: [[fallthrough]];
    case TableType::TRANSACTION_STATUS_TABLE_TYPE:
      return std::nullopt;
  }
  FATAL_INVALID_ENUM_VALUE(TableType, table_type);
}

size_t CompactionSchemaInfo::pack_limit() const {
  switch (table_type) {
    case TableType::YQL_TABLE_TYPE:
      return FLAGS_ycql_packed_row_size_limit;
    case TableType::PGSQL_TABLE_TYPE:
      return FLAGS_ysql_packed_row_size_limit;
    case TableType::REDIS_TABLE_TYPE: [[fallthrough]];
    case TableType::TRANSACTION_STATUS_TABLE_TYPE:
      return false;
  }
  FATAL_INVALID_ENUM_VALUE(TableType, table_type);
}

bool CompactionSchemaInfo::keep_write_time() const {
  switch (table_type) {
    case TableType::YQL_TABLE_TYPE:
      return true;
    case TableType::PGSQL_TABLE_TYPE:
      return false;
    // Packed rows are not supported for table types below.
    case TableType::REDIS_TABLE_TYPE: [[fallthrough]];
    case TableType::TRANSACTION_STATUS_TABLE_TYPE:
      return false;
  }
  FATAL_INVALID_ENUM_VALUE(TableType, table_type);
}

// ------------------------------------------------------------------------------------------------

CompactionMetrics CreateCompactionMetrics(const MetricEntityPtr& tablet_metric_entity) {
  if (!tablet_metric_entity) {
    return CompactionMetrics();
  }
  return CompactionMetrics {
    .column_tombstones_kept_unmerged =
        METRIC_docdb_column_tombstones_kept_unmerged.Instantiate(tablet_metric_entity),
    .column_tombstones_dropped_unmerged =
        METRIC_docdb_column_tombstones_dropped_unmerged.Instantiate(tablet_metric_entity),
  };
}

std::shared_ptr<rocksdb::CompactionContextFactory> CreateCompactionContextFactory(
    std::shared_ptr<HistoryRetentionPolicy> retention_policy,
    const KeyBounds* key_bounds,
    const CompactionHybridTimeLimitsProvider& compaction_hybrid_time_limit_provider,
    SchemaPackingProvider* schema_packing_provider,
    DocVectorMetadataIteratorProvider* vector_metadata_iterator_provider,
    const CompactionMetrics& metrics) {
  // Capturing the counters by value keeps them referenced for the life of the DB, so
  // RetireOldMetrics cannot reap an untouched counter and the series reads 0 from tablet open
  // rather than being absent. Alerting depends on that distinction.
  return std::make_shared<rocksdb::CompactionContextFactory>(
      [retention_policy, key_bounds, compaction_hybrid_time_limit_provider,
       schema_packing_provider, vector_metadata_iterator_provider, metrics](
          rocksdb::CompactionFeed* next_feed, const rocksdb::CompactionContextOptions& options) {
      return std::make_unique<DocDBCompactionContext>(
          options.compaction_reason,
          next_feed,
          retention_policy->GetRetentionDirective(),
          compaction_hybrid_time_limit_provider
              ? compaction_hybrid_time_limit_provider(options.level0_inputs)
              : CompactionHybridTimeConstraints{},
          options.boundary_extractor,
          key_bounds,
          schema_packing_provider,
          vector_metadata_iterator_provider,
          metrics);
  });
}

// ------------------------------------------------------------------------------------------------

HistoryRetentionDirective ManualHistoryRetentionPolicy::GetRetentionDirective() {
  std::lock_guard<std::mutex> l(history_cutoff_mutex_);
  LOG(INFO) << "Retention directive from manual policy " << history_cutoff_;
  return { history_cutoff_,
          table_ttl_.load(std::memory_order_acquire),
          ShouldRetainDeleteMarkersInMajorCompaction::kFalse,
          is_transactional_xcluster_target_.load(std::memory_order_acquire),
          cdc_table_gc_bound_ };
}

// TODO(Sanket): Is this even used anywhere?
HybridTime ManualHistoryRetentionPolicy::ProposedHistoryCutoff() {
  std::lock_guard<std::mutex> l(history_cutoff_mutex_);
  return history_cutoff_.primary_cutoff_ht;
}

void ManualHistoryRetentionPolicy::SetHistoryCutoff(HybridTime history_cutoff) {
  // Set primary cutoff by default.
  std::lock_guard<std::mutex> l(history_cutoff_mutex_);
  history_cutoff_ = { HybridTime::kInvalid, history_cutoff };
}

void ManualHistoryRetentionPolicy::SetHistoryCutoff(HistoryCutoff history_cutoff) {
  std::lock_guard<std::mutex> l(history_cutoff_mutex_);
  history_cutoff_ = history_cutoff;
}

void ManualHistoryRetentionPolicy::SetTableTTLForTests(MonoDelta ttl) {
  table_ttl_.store(ttl, std::memory_order_release);
}

void ManualHistoryRetentionPolicy::SetIsTransactionalXClusterTargetForTests(bool value) {
  is_transactional_xcluster_target_.store(value, std::memory_order_release);
}

void ManualHistoryRetentionPolicy::SetCdcTableGcBoundForTests(HybridTime bound) {
  std::lock_guard<std::mutex> l(history_cutoff_mutex_);
  cdc_table_gc_bound_ = bound;
}

HistoryCutoff ConstructMinCutoff(HistoryCutoff a, HistoryCutoff b) {
  return { std::min(a.cotables_cutoff_ht, b.cotables_cutoff_ht),
           std::min(a.primary_cutoff_ht, b.primary_cutoff_ht) };
}

bool operator==(HistoryCutoff lhs, HistoryCutoff rhs) {
  return YB_STRUCT_EQUALS(primary_cutoff_ht, cotables_cutoff_ht);
}

std::ostream& operator<<(std::ostream& out, HistoryCutoff cutoff) {
  return out << cutoff.ToString();
}

HybridTime GetHistoryCutoffForKey(Slice coprefix, HistoryCutoff cutoff_info) {
  // True only for cotables on the master.
  if (!coprefix.empty() && cutoff_info.cotables_cutoff_ht) {
    VLOG(4) << "Cotable on the master, cutoff " << cutoff_info.cotables_cutoff_ht;
    return cutoff_info.cotables_cutoff_ht;
  }
  VLOG(4) << "Primary cutoff " << cutoff_info.primary_cutoff_ht;
  return cutoff_info.primary_cutoff_ht;
}

void CompactionHybridTimeConstraints::HandleOtherRange(HybridTime min, HybridTime max) {
  VLOG_WITH_FUNC(4) << ToString() << ", min: " << min << ", max: " << max;
  other_min = std::min(other_min, min);

  // Adjust the repack interval so that it does not overlap with another range.
  // We compute the intersection between the input range `()` and the other range `[]`,
  // and shrink the input range accordingly.
  //
  // Possible overlap cases:
  //
  // 1) [(])  -- partial overlap on the right
  //    The right part of the input range overlaps with the other range.
  //    We keep only the non-overlapping right segment: `])`.
  //
  // 2) ([)]  -- partial overlap on the left
  //    The left part of the input range overlaps with the other range.
  //    We keep only the non-overlapping left segment: `([`.
  //
  // 3) [()]  -- input range fully inside the other range
  //    The input range is completely covered by the other range.
  //    Repacking is not possible.
  //
  // 4) ([])  -- other range fully inside the input range
  //    This splits the input range into two valid non-overlapping subranges.
  //    In theory, both could be used, but this case is rare.
  //    For simplicity, we keep only one subrange (the right one): `])`.
  //
  // This approach avoids overlap while keeping the logic simple and efficient.
  if (min <= input_min || max < input_max) {
    repack_range_min = std::max(repack_range_min, max);
  }
  if (max >= input_max) {
    repack_range_max = std::min(repack_range_max, min);
  }
}

void CompactionHybridTimeConstraints::HandleOtherRange(
    const storage::UserFrontier& smallest, const storage::UserFrontier& largest) {
  HandleOtherRange(
      down_cast<const docdb::ConsensusFrontier&>(smallest).hybrid_time(),
      down_cast<const docdb::ConsensusFrontier&>(largest).hybrid_time());
}

std::string CompactionHybridTimeConstraints::ToString() const {
  return YB_STRUCT_TO_STRING(input_min, input_max, other_min, repack_range_min, repack_range_max);
}

}  // namespace yb::docdb
