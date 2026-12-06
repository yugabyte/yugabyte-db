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

#include "yb/dockv/partition.h"

#include <algorithm>
#include <climits>
#include <limits>
#include <set>

#include "yb/util/format.h"
#include "yb/util/logging.h"

#include "yb/common/common.pb.h"
#include "yb/common/crc16.h"
#include "yb/common/key_encoder.h"
#include "yb/dockv/partial_row.h"
#include "yb/common/pgsql_protocol.messages.h"
#include "yb/common/ql_value.h"
#include "yb/common/row.h"
#include "yb/common/schema.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/key_entry_value.h"
#include "yb/dockv/value_type.h"

#include "yb/yql/pggate/util/ybc_guc.h"

#include "yb/gutil/hash/hash.h"
#include "yb/gutil/map-util.h"
#include "yb/gutil/strings/join.h"

#include "yb/util/status_format.h"

#include "yb/yql/redis/redisserver/redis_constants.h"

namespace yb::dockv {

using std::set;
using std::string;
using std::vector;
using std::max;

using google::protobuf::RepeatedPtrField;

// The encoded size of a hash bucket in a partition key.
static const size_t kEncodedBucketSize = sizeof(uint32_t);

Slice Partition::range_key_start() const {
  return range_key(partition_key_start());
}

Slice Partition::range_key_end() const {
  return range_key(partition_key_end());
}

Slice Partition::range_key(const string& partition_key) const {
  size_t hash_size = kEncodedBucketSize * hash_buckets().size();
  if (partition_key.size() > hash_size) {
    Slice s = Slice(partition_key);
    s.remove_prefix(hash_size);
    return s;
  } else {
    return Slice();
  }
}

void Partition::ToPB(PartitionPB* pb) const {
  pb->Clear();
  pb->mutable_hash_buckets()->Reserve(narrow_cast<int>(hash_buckets_.size()));
  for (int32_t bucket : hash_buckets()) {
    pb->add_hash_buckets(bucket);
  }
  pb->set_partition_key_start(partition_key_start());
  pb->set_partition_key_end(partition_key_end());
}

void Partition::FromPB(const PartitionPB& pb, Partition* partition) {
  partition->hash_buckets_.clear();
  partition->hash_buckets_.reserve(pb.hash_buckets_size());
  for (int32_t hash_bucket : pb.hash_buckets()) {
    partition->hash_buckets_.push_back(hash_bucket);
  }

  partition->partition_key_start_ = pb.partition_key_start();
  partition->partition_key_end_ = pb.partition_key_end();
}

uint16_t Partition::GetKeyStartAsHashCode() const {
  DCHECK(PartitionSchema::IsValidHashPartitionKeyBound(partition_key_start_));
  return PartitionSchema::DecodePartitionKeyStartAsHashLeftBoundInclusive(partition_key_start_);
}

Result<std::pair<uint16_t, uint16_t>> Partition::GetKeysAsHashBoundsInclusive() const {
  return PartitionSchema::DecodePartitionAsHashBoundsInclusive(*this);
}

std::string Partition::ToString() const {
  return Format(
      "{ partition_key_start: $0 partition_key_end: $1 hash_buckets: $2 }",
      Slice(partition_key_start_).ToDebugString(),
      Slice(partition_key_end_).ToDebugString(),
      hash_buckets_);
}

namespace {
// Extracts the column IDs from a protobuf repeated field of column identifiers.
Status ExtractColumnIds(const RepeatedPtrField<PartitionSchemaPB_ColumnIdentifierPB>& identifiers,
                        const Schema& schema,
                        vector<ColumnId>* column_ids) {
    column_ids->reserve(identifiers.size());
    for (PartitionSchemaPB_ColumnIdentifierPB identifier : identifiers) {
      switch (identifier.identifier_case()) {
        case PartitionSchemaPB_ColumnIdentifierPB::kId: {
          ColumnId column_id(identifier.id());
          if (schema.find_column_by_id(column_id) == Schema::kColumnNotFound) {
            return STATUS(InvalidArgument, "unknown column id", identifier.DebugString());
          }
          column_ids->push_back(column_id);
          continue;
        }
        case PartitionSchemaPB_ColumnIdentifierPB::kName: {
          auto column_idx = schema.find_column(identifier.name());
          if (column_idx == Schema::kColumnNotFound) {
            return STATUS(InvalidArgument, "unknown column", identifier.DebugString());
          }
          column_ids->push_back(schema.column_id(column_idx));
          continue;
        }
        default: return STATUS(InvalidArgument, "unknown column", identifier.DebugString());
      }
    }
    return Status::OK();
}
// Sets a repeated field of column identifiers to the provided column IDs.
void SetColumnIdentifiers(const vector<ColumnId>& column_ids,
                          RepeatedPtrField<PartitionSchemaPB_ColumnIdentifierPB>* identifiers) {
    identifiers->Reserve(narrow_cast<int>(column_ids.size()));
    for (ColumnId column_id : column_ids) {
      identifiers->Add()->set_id(column_id);
    }
}

} // namespace

bool PartitionSchema::IsHashPartitioning(const PartitionSchemaPB& pb) {
  return pb.has_hash_schema();
}

Status PartitionSchema::FromPB(const PartitionSchemaPB& pb,
                               const Schema& schema,
                               PartitionSchema* partition_schema) {
  if (pb.hash_bucket_schemas_size() > 0) {
    // Maybe dead code. Leave it here for now just in case we use it.
    return KuduFromPB(pb, schema, partition_schema);
  }

  // TODO(neil) Fix bug github #5832.
  // SCHECK(!pb.has_hash_schema() && !pb.has_range_schema(), IllegalState,
  //        "Table definition does not specify partition schema");

  // TODO(neil) We should allow schema definition that has both hash and range partition in PK
  // without forcing users to use secondary index, which is a lot slower. However, its
  // specification needs to be well-defined and discussed.
  //
  // One example for interpretation
  // - Use range-partition schema to SPLIT by TIME, so that users can archive old data away.
  // - Use hash-partition schema for performance purposes.
  SCHECK(!pb.has_hash_schema() || !pb.has_range_schema() || pb.range_schema().splits_size() == 0,
         Corruption, "Table schema that has both hash and range partition is not yet supported");

  // Initialize partition schema.
  partition_schema->Clear();

  // YugaByte hash partition.
  if (pb.has_hash_schema()) {
    switch (pb.hash_schema()) {
      case PartitionSchemaPB::MULTI_COLUMN_HASH_SCHEMA:
        VLOG(3) << "Using multi-column hash value for partitioning";
        partition_schema->hash_schema_ = YBHashSchema::kMultiColumnHash;
        return Status::OK();

      case PartitionSchemaPB::REDIS_HASH_SCHEMA:
        VLOG(3) << "Using redis hash schema for partitioning";
        partition_schema->hash_schema_ = YBHashSchema::kRedisHash;
        return Status::OK();

      case PartitionSchemaPB::PGSQL_HASH_SCHEMA:
        VLOG(3) << "Using pgsql hash schema for partitioning";
        partition_schema->hash_schema_ = YBHashSchema::kPgsqlHash;
        return Status::OK();
    }
  }

  // YugaByte range partition whose schema also defines split_rows.
  if (pb.has_range_schema()) {
    const PartitionSchemaPB_RangeSchemaPB& range_pb = pb.range_schema();
    RETURN_NOT_OK(ExtractColumnIds(range_pb.columns(), schema,
                                   &partition_schema->range_schema_.column_ids));
    partition_schema->range_schema_.splits.reserve(range_pb.splits_size());
    for (const auto& split : range_pb.splits()) {
      partition_schema->range_schema_.splits.emplace_back(split.column_bounds());
    }

  } else {
    // Currently system table schema does not define partitioning method (See github issue #5832).
    // NOTE: Each system table uses only one tablet.
    for (size_t column_idx = 0; column_idx < schema.num_key_columns(); column_idx++) {
      partition_schema->range_schema_.column_ids.push_back(schema.column_id(column_idx));
    }
  }

  // Done processing.
  return Status::OK();
}

void PartitionSchema::ToPB(PartitionSchemaPB* pb) const {
  if (hash_bucket_schemas_.size() > 0) {
    // Maybe dead code. Leave it here for now just in case we use it.
    return KuduToPB(pb);
  }

  // Initialize protobuf.
  pb->Clear();

  // Hash partitioning schema.
  if (IsHashPartitioning()) {
    switch (*hash_schema_) {
      case YBHashSchema::kMultiColumnHash:
        pb->set_hash_schema(PartitionSchemaPB::MULTI_COLUMN_HASH_SCHEMA);
        break;
      case YBHashSchema::kRedisHash:
        pb->set_hash_schema(PartitionSchemaPB::REDIS_HASH_SCHEMA);
        break;
      case YBHashSchema::kPgsqlHash:
        pb->set_hash_schema(PartitionSchemaPB::PGSQL_HASH_SCHEMA);
        break;
    }
  }

  // Range partitioning schema.
  if (IsRangePartitioning()) {
    SetColumnIdentifiers(range_schema_.column_ids, pb->mutable_range_schema()->mutable_columns());
    for (const auto& split : range_schema_.splits) {
      pb->mutable_range_schema()->add_splits()->set_column_bounds(split.column_bounds);
    }
  }
}

Status PartitionSchema::KuduFromPB(const PartitionSchemaPB& pb,
                                   const Schema& schema,
                                   PartitionSchema* partition_schema) {
  // The following is Kudu's original partitioning code and should not be used for YBTable.
  // - Don't modify the following code. Leave it as is.
  // - Current system tables in master might still be using this.
  // - If this code is deleted, Kudu's original test needs to be updated.
  partition_schema->Clear();

  for (const PartitionSchemaPB_HashBucketSchemaPB& hash_bucket_pb : pb.hash_bucket_schemas()) {
    HashBucketSchema hash_bucket;
    RETURN_NOT_OK(ExtractColumnIds(hash_bucket_pb.columns(), schema, &hash_bucket.column_ids));

    // Hashing is column-order dependent, so sort the column_ids to ensure that
    // hash components with the same columns hash consistently. This is
    // important when deserializing a user-supplied partition schema during
    // table creation; after that the columns should remain in sorted order.
    std::sort(hash_bucket.column_ids.begin(), hash_bucket.column_ids.end());

    hash_bucket.seed = hash_bucket_pb.seed();
    hash_bucket.num_buckets = hash_bucket_pb.num_buckets();
    partition_schema->hash_bucket_schemas_.push_back(hash_bucket);
  }

  if (pb.has_range_schema()) {
    const PartitionSchemaPB_RangeSchemaPB& range_pb = pb.range_schema();
    RETURN_NOT_OK(ExtractColumnIds(range_pb.columns(), schema,
                                   &partition_schema->range_schema_.column_ids));
  } else {
    // Fill in the default range partition (PK columns).
    // like the sorting above, this should only happen during table creation
    // while deserializing the user-provided partition schema.
    for (size_t column_idx = 0; column_idx < schema.num_key_columns(); column_idx++) {
      partition_schema->range_schema_.column_ids.push_back(schema.column_id(column_idx));
    }
  }

  return partition_schema->Validate(schema);
}

void PartitionSchema::KuduToPB(PartitionSchemaPB* pb) const {
  // The following is Kudu's original partitioning code and should not be used for YBTable.
  // - Don't modify the following code. Leave it as is.
  // - Current system tables in master might still be using this.
  // - If this code is deleted, Kudu's original test needs to be updated.
  pb->Clear();

  pb->mutable_hash_bucket_schemas()->Reserve(narrow_cast<int>(hash_bucket_schemas_.size()));
  for (const HashBucketSchema& hash_bucket : hash_bucket_schemas_) {
    PartitionSchemaPB_HashBucketSchemaPB* hash_bucket_pb = pb->add_hash_bucket_schemas();
    SetColumnIdentifiers(hash_bucket.column_ids, hash_bucket_pb->mutable_columns());
    hash_bucket_pb->set_num_buckets(hash_bucket.num_buckets);
    hash_bucket_pb->set_seed(hash_bucket.seed);
  }

  SetColumnIdentifiers(range_schema_.column_ids, pb->mutable_range_schema()->mutable_columns());
}

Status PartitionSchema::EncodeRedisKey(const YBPartialRow& row, string* buf) const {
  CHECK_EQ(row.schema()->num_hash_key_columns(), 1);
  ConstContiguousRow cont_row(row.schema(), row.row_data_);
  return EncodeRedisKey(cont_row, buf);
}

Status PartitionSchema::EncodeRedisKey(const ConstContiguousRow& row, string* buf) const {
  auto slice = reinterpret_cast<const Slice*>(row.cell_ptr(0));
  return EncodeRedisKey(*slice, buf);
}

Status PartitionSchema::EncodeRedisKey(const Slice& slice, string* buf) const {
  size_t i = 0;
  for (i = 0; i < slice.size(); i++) {
    if (slice.data()[i] == '{') break;
  }

  for (size_t j = i + 1; j < slice.size(); j++) {
    if (slice.data()[j] == '}') {
      if (j - i > 1) {
        *buf = EncodeMultiColumnHashValue(
            crc16(&slice.data()[i + 1], j - i - 1) % kRedisClusterSlots);
        return Status::OK();
      }
      // We only search up to the first '}' character following the first '{' character.
      break;
    }
  }

  *buf = EncodeMultiColumnHashValue(crc16(slice.data(), slice.size()) % kRedisClusterSlots);
  return Status::OK();
}

Status PartitionSchema::EncodeKey(const RepeatedPtrField<QLExpressionPB>& hash_col_values,
                                  string* buf) const {
  return DoEncodeKey(hash_col_values, buf);
}

Status PartitionSchema::EncodeKey(const ArenaList<LWQLExpressionPB>& hash_col_values,
                                  string* buf) const {
  return DoEncodeKey(hash_col_values, buf);
}

template <class Col>
Status PartitionSchema::DoEncodeKey(const Col& hash_col_values, string* buf) const {
  if (!hash_schema_) {
    return Status::OK();
  }

  switch (*hash_schema_) {
    case YBHashSchema::kMultiColumnHash: {
      string tmp;
      for (const auto &col_expr_pb : hash_col_values) {
        AppendToKey(col_expr_pb.value(), &tmp);
      }
      const auto hash_value = YBPartition::HashColumnCompoundValue(tmp);
      *buf = EncodeMultiColumnHashValue(hash_value);
      return Status::OK();
    }
    case YBHashSchema::kPgsqlHash:
      DLOG(FATAL) << "Illegal code path. PGSQL hash cannot be computed from CQL expression";
      break;
    case YBHashSchema::kRedisHash:
      DLOG(FATAL) << "Illegal code path. REDIS hash cannot be computed from CQL expression";
      break;
  }

  return STATUS(InvalidArgument, "Unsupported Partition Schema Type.");
}

Status PartitionSchema::EncodeKey(const YBPartialRow& row, string* buf) const {
  if (hash_schema_) {
    switch (*hash_schema_) {
      case YBHashSchema::kPgsqlHash:
        // TODO(neil) Discussion is needed. PGSQL hash should be done appropriately.
        // For now, let's not doing anything. Just borrow code from multi column hashing style.
        FALLTHROUGH_INTENDED;
      case YBHashSchema::kMultiColumnHash:
        return EncodeColumns(row, buf);
      case YBHashSchema::kRedisHash:
        return EncodeRedisKey(row, buf);
    }
  }

  const KeyEncoder<string>& hash_encoder = GetKeyEncoder<string>(GetTypeInfo(DataType::UINT32));

  for (const HashBucketSchema& hash_bucket_schema : hash_bucket_schemas_) {
    int32_t bucket;
    RETURN_NOT_OK(BucketForRow(row, hash_bucket_schema, &bucket));
    hash_encoder.Encode(&bucket, buf);
  }

  return EncodeColumns(row, range_schema_.column_ids, buf);
}

Status PartitionSchema::EncodeKey(const ConstContiguousRow& row, string* buf) const {
  if (hash_schema_) {
    switch (*hash_schema_) {
      case YBHashSchema::kRedisHash:
        LOG(FATAL) << "Invalid hash schema kRedisHash passed to EncodeKey";
      case YBHashSchema::kPgsqlHash:
        // TODO(neil) Discussion is needed. PGSQL hash should be done appropriately.
        // For now, let's not doing anything. Just borrow code from multi column hashing style.
        FALLTHROUGH_INTENDED;
      case YBHashSchema::kMultiColumnHash:
        return EncodeColumns(row, buf);
    }
  }

  const KeyEncoder<string>& hash_encoder = GetKeyEncoder<string>(GetTypeInfo(DataType::UINT32));
  for (const HashBucketSchema& hash_bucket_schema : hash_bucket_schemas_) {
    int32_t bucket;
    RETURN_NOT_OK(BucketForRow(row, hash_bucket_schema, &bucket));
    hash_encoder.Encode(&bucket, buf);
  }

  return EncodeColumns(row, range_schema_.column_ids, buf);
}

string PartitionSchema::EncodeMultiColumnHashValue(uint16_t hash_value) {
  char value_bytes[kPartitionKeySize];
  BigEndian::Store16(value_bytes, hash_value);
  return std::string(value_bytes, kPartitionKeySize);
}

Result<std::string> PartitionSchema::PartitionKeyFromYbctid(const Schema& schema, Slice ybctid) {
  if (schema.num_hash_key_columns() == 0) {
    return ybctid.ToBuffer();
  }
  return EncodeMultiColumnHashValue(VERIFY_RESULT(DocKey::DecodeHash(ybctid)));
}

uint16_t PartitionSchema::DecodeMultiColumnHashValue(Slice partition_key) {
  DCHECK_GE(partition_key.size(), kPartitionKeySize);
  return BigEndian::Load16(partition_key.data());
}

uint16_t PartitionSchema::DecodePartitionKeyStartAsHashLeftBoundInclusive(Slice partition_key) {
  return partition_key.empty()
             ? std::numeric_limits<uint16_t>::min()
             : DecodeMultiColumnHashValue(partition_key);
}

Result<uint16_t> PartitionSchema::DecodePartitionKeyEndAsHashRightBoundInclusive(
    Slice partition_key) {
  if (partition_key.empty()) {
    return std::numeric_limits<uint16_t>::max();
  }
  const auto value = DecodeMultiColumnHashValue(partition_key);
  SCHECK_FORMAT(
      value > 0, InvalidArgument,
      "Invalid hash right bound: $0", partition_key.ToDebugHexString());
  return value - 1;
}

Result<std::pair<uint16_t, uint16_t>> PartitionSchema::DecodePartitionKeysAsHashBoundsInclusive(
    Slice partition_key_start, Slice partition_key_end) {
  RETURN_NOT_OK_PREPEND(CheckHashPartitionKeyBound(partition_key_start), "Key start");
  RETURN_NOT_OK_PREPEND(CheckHashPartitionKeyBound(partition_key_end), "Key end");

  const auto left_bound =
      PartitionSchema::DecodePartitionKeyStartAsHashLeftBoundInclusive(partition_key_start);
  const auto right_bound = VERIFY_RESULT_PREPEND_FUNC(
      PartitionSchema::DecodePartitionKeyEndAsHashRightBoundInclusive(partition_key_end));
  if (left_bound > right_bound) {
    return STATUS_FORMAT(
        InvalidArgument,
        "partition_key_start: \"$0\" must be less than or equal to partition_key_end: \"$1\"",
        partition_key_start.ToDebugHexString(),
        partition_key_end.ToDebugHexString());
  }
  return std::make_pair(left_bound, right_bound);
}

Result<std::pair<uint16_t, uint16_t>> PartitionSchema::DecodePartitionAsHashBoundsInclusive(
    const Partition& partition) {
  return DecodePartitionKeysAsHashBoundsInclusive(
      partition.partition_key_start(), partition.partition_key_end());
}

std::optional<uint16_t> PartitionSchema::DecodeEncodedHashPartitionKeyBound(Slice bound) {
  DocKeyDecoder decoder(bound);
  uint16_t hash_code;
  auto result = decoder.DecodeHashCode(&hash_code);
  if (!result.ok() || !*result) {
    return std::nullopt;
  }
  // The entry type is kInvalid if the left input is empty.
  const auto next_key_entry_type = DecodeKeyEntryType(decoder.left_input());
  if (next_key_entry_type == KeyEntryType::kInvalid ||
      next_key_entry_type == KeyEntryType::kLowest) {
    return hash_code;
  }
  if (hash_code < UINT16_MAX && next_key_entry_type == KeyEntryType::kHighest) {
    return hash_code + 1;
  }
  return std::nullopt;
}

KeyBytes PartitionSchema::HashCodeToDocKeyBound(
    const Schema& schema, uint16_t hash_code, bool is_lower) {
  static const KeyEntryValues kLowest{KeyEntryValue{KeyEntryType::kLowest}};
  static const KeyEntryValues kHighest{KeyEntryValue{KeyEntryType::kHighest}};

  const auto& hash_range_components = is_lower ? kLowest : kHighest;
  return DocKey(schema, hash_code, hash_range_components, hash_range_components).Encode();
}

namespace {

Result<std::string> GetEncodedHashPartitionKey(const std::string& partition_key) {
  const auto doc_key_hash = PartitionSchema::DecodeMultiColumnHashValue(partition_key);

  // Following the standard flow to get the hash part of a key instead of simple `AppendHash` call
  // in order to be guarded from any possible future update in the flow.
  KeyBytes prefix_bytes;
  DocKeyEncoderAfterTableIdStep(&prefix_bytes).Hash(doc_key_hash, KeyEntryValues());
  const auto prefix_size =
      VERIFY_RESULT(DocKey::EncodedSize(prefix_bytes, DocKeyPart::kUpToHashCode));
  if (PREDICT_FALSE((prefix_size == 0))) {
    // Sanity check, should not happen for normal state.
    return STATUS(IllegalState,
        Format("Failed to get encoded size of a hash key, key: $0", prefix_bytes));
  }
  prefix_bytes.Truncate(prefix_size);
  return prefix_bytes.ToStringBuffer();
}

} // namespace

Result<std::string> PartitionSchema::GetEncodedPartitionKey(
    const std::string& partition_key) const {
  if (!IsHashPartitioning() || partition_key.empty()) {
    return partition_key;
  }
  return GetEncodedHashPartitionKey(partition_key);
}

Result<std::string> PartitionSchema::GetEncodedPartitionKey(
    const std::string& partition_key, const PartitionSchemaPB& partition_schema) {
  if (!IsHashPartitioning(partition_schema) || partition_key.empty()) {
    return partition_key;
  }
  return GetEncodedHashPartitionKey(partition_key);
}

Status PartitionSchema::CheckPartitionBounds(
    Slice partition_key_start, Slice partition_key_end) const {
  if (IsHashPartitioning()) {
    return CheckHashPartitionBounds(partition_key_start, partition_key_end);
  }

  // TODO: implement CheckRangePartitionBounds()
  return Status::OK();
}

Status PartitionSchema::CheckHashPartitionBounds(
    Slice partition_key_start, Slice partition_key_end) {
  return ResultToStatus(
      DecodePartitionKeysAsHashBoundsInclusive(partition_key_start, partition_key_end));
}

bool PartitionSchema::IsValidHashPartitionKeyBound(Slice partition_key) {
  return partition_key.empty() || partition_key.size() == kPartitionKeySize;
}

Status PartitionSchema::CheckHashPartitionKeyBound(Slice partition_key) {
  SCHECK_FORMAT(
      IsValidHashPartitionKeyBound(partition_key), InvalidArgument,
      "Invalid partition key \"$0\"", partition_key.ToDebugHexString());
  return Status::OK();
}

Result<std::string> PartitionSchema::GetLexicographicMiddleKey(
    const std::string& key_start, const std::string& key_end) {
  constexpr uint16_t base = UCHAR_MAX + 1;
  // Note:
  // Currently for range sharded tablets, this algorithm may end up overweighing unused ASCII values
  // at the key range edges (since all ASCII values are assumed equally weighted). This preference
  // may lead to the end tablets, ("", __) and (__, "") to be selected more frequently for xCluster
  // poller assignments.
  SCHECK(
      key_end.empty() || (key_start <= key_end), InvalidArgument,
      "key_start ($0) cannot be larger than key_end ($1)", Slice(key_start).ToDebugHexString(),
      Slice(key_end).ToDebugHexString());
  string middle_key = {};
  size_t key_size = max(key_start.size(), key_end.size());

  if (key_size == 0) {
    // Pick the center ASCII char (128) as the midpoint for ["",""].
    middle_key.push_back((unsigned char)(base / 2));
    return middle_key;
  }
  middle_key.reserve(key_size);

  uint16_t carry_over = 0;
  // Take average of each character from both strings. If we have a remainder, keep track of that
  // in carry_over, and use that in next average calculation too. Note that when doing so, we may
  // end up overflowing, in which case we need to correct for the previous char as well.
  // Example:
  // Middle of {1, 255, 20} and {2, 5, 101} (converting chars to ASCII vals).
  // First char 1, 2:
  //    1 + 2 = 3
  //    3 // 2 = 1 and carry over 1
  // Second char 255, 5:
  //    255 + 5 + 256 (carryover) = 516
  //    516 / 2 = 258
  //    258 >= 256, so need to overflow to previous char and add 1 (so now first char is 1+1=2)
  //    258 - 256 = 2 and no carry over
  // Third char 20, 100:
  //    20 + 101 = 121
  //    121 // 2 = 60 and no carry over since this is the last char.
  //
  // So in the end we get {2, 2, 60}.
  for (size_t i = 0; i < key_size; ++i) {
    // Keep everything in [0,255] so that averages work as expected.
    uint8_t left = (i >= key_start.size()) ? 0 : key_start[i];
    uint8_t right = (i >= key_end.size()) ? UCHAR_MAX : key_end[i];

    uint16_t sum = left + right + carry_over;
    uint16_t avg = sum / 2;  // Intentionally truncating.
    if (avg >= base) {
      // Need to modify the previous value due to overflow. At most we could have:
      //  ((base-1) + (base-1) + base) / 2 < 3/2 base
      // So if avg >= base, then we only need to add an overflow of 1 to previous value.
      // No worries then about overflowing the previous value as it is strictly less than UCHAR_MAX.
      middle_key.back() += 1;
      // Same as avg = avg % base.
      avg -= base;
    }
    middle_key.push_back((unsigned char)avg);
    // Update carry over for next value.
    carry_over = sum % 2 ? base : 0;
  }

  return middle_key;
}

bool PartitionSchema::HasOverlap(
    Slice key_start, Slice key_end, Slice other_key_start, Slice other_key_end) {
  return (other_key_end.empty() || key_start < other_key_end) &&
         (key_end.empty() || other_key_start < key_end);
}

Status PartitionSchema::CreateRangePartitions(std::vector<Partition>* partitions) const {
  // Create the start range keys.
  // NOTE: When converting FromPB to partition schema, we already error-check, so we don't need
  // to error-check again for its content here.
  partitions->clear();
  string start_key;
  for (const auto& split : range_schema_.splits) {
    Partition partition;
    partition.partition_key_start_.append(start_key);
    partition.partition_key_end_.append(split.column_bounds);
    partitions->push_back(partition);
    start_key = split.column_bounds;
  }

  // Add the final partition
  Partition partition;
  partition.partition_key_start_.append(start_key);
  partitions->push_back(partition);
  return Status::OK();
}

std::optional<std::pair<Partition, Partition>> PartitionSchema::SplitHashPartitionForStatusTablet(
    const Partition& partition) {
  auto hash_bounds_result = partition.GetKeysAsHashBoundsInclusive();
  if (!hash_bounds_result.ok()) {
    LOG(DFATAL) << hash_bounds_result.status();
    return std::nullopt;
  }

  const auto start = hash_bounds_result->first;
  const auto end  = hash_bounds_result->second;
  if (start == end) {
    // The partition has the min range already.
    return std::nullopt;
  }

  // Not using (start + end) / 2 + 1, in order to avoid overflow.
  auto encoded_mid = EncodeMultiColumnHashValue((end - start) / 2 + start + 1);

  Partition left;
  left.partition_key_start_ = partition.partition_key_start_;
  left.partition_key_end_ = encoded_mid;

  Partition right;
  right.partition_key_start_ = encoded_mid;
  right.partition_key_end_ = partition.partition_key_end_;

  return std::make_pair(left, right);
}

Result<std::vector<std::string>> PartitionSchema::CreateHashSplitKeys(
    int32_t num_tablets, uint16_t min_partition_key, uint16_t max_partition_key) {
  DCHECK_LE(max_partition_key, kMaxPartitionKey);
  DCHECK_LT(min_partition_key, max_partition_key);

  SCHECK_FORMAT(
      min_partition_key < max_partition_key,
      InvalidArgument,
      "min_partition_key $0 should be in [$1, $2).",
      min_partition_key, 0, max_partition_key);

  SCHECK_FORMAT(
      min_partition_key < max_partition_key && max_partition_key <= kMaxPartitionKey,
      InvalidArgument,
      "max_partition_key $0 should be in ($1, $2].",
      max_partition_key, min_partition_key, kMaxPartitionKey);

  // Note: This error message was preserved from CreateHashPartitions() for consistency.
  SCHECK_GT(
      num_tablets, 0, InvalidArgument,
      "num_tablets should be greater than 0. "
      "Client would need to wait for master leader get heartbeats from tserver.");

  const auto parent_interval = max_partition_key + 1 - min_partition_key;
  // TODO(tsplit): Can we allow num_tablets to be equal to parent_interval?
  SCHECK_FORMAT(
      num_tablets < parent_interval,
      InvalidArgument, "Too many tablets requested: $0, expected fewer than $1 tablets.",
      num_tablets, parent_interval);

  std::vector<std::string> split_points;
  split_points.reserve(num_tablets - 1);
  for (int32_t partition_index = 1; partition_index < num_tablets; partition_index++) {
    // We don't cache parent_interval / num_tablets into additional variable, because
    // we want to avoid uneven distribution due to floating number truncation and still use integer
    // calculations.
    uint16_t pend = min_partition_key + partition_index * parent_interval / num_tablets;
    split_points.push_back(EncodeMultiColumnHashValue(pend));
  }

  DCHECK_EQ(split_points.size(), num_tablets - 1);
  return split_points;
}

Status PartitionSchema::CreateHashPartitions(int32_t num_tablets,
                                             vector<Partition> *partitions,
                                             uint16_t max_partition_key) const {
  // May be also add an upper bound to num_tablets? TODO.
  VLOG(1) << "Creating partitions with num_tablets: " << num_tablets;

  // Allocate the partitions.
  partitions->resize(num_tablets);

  constexpr auto min_partition_key = 0;
  auto pends =
      VERIFY_RESULT(CreateHashSplitKeys(num_tablets, min_partition_key, max_partition_key));
  for (int32_t partition_index = 0; partition_index < num_tablets; partition_index++) {
    // For the first tablet, start key is open-ended:
    if (partition_index != 0) {
      (*partitions)[partition_index].partition_key_start_ = std::move(pends[partition_index - 1]);
    }

    if (partition_index < num_tablets - 1) {
      (*partitions)[partition_index].partition_key_end_ = pends[partition_index];
    }
  }

  return Status::OK();
}

Status PartitionSchema::CreatePartitions(int32_t num_tablets, vector<Partition> *partitions) const {
  SCHECK(!hash_schema_ || !IsRangePartitioning(), IllegalState,
         "Schema containing both hash and range partitioning is not yet supported");

  if (!IsHashPartitioning() && !IsRangePartitioning()) {
    // Partitioning method is not defined. This bug is file as github issue #5832.
    // For compatibility reasons, we create tablet using HASH schema option. However, we should
    // have created tablet using RANGE schema option.
    return CreateHashPartitions(num_tablets, partitions);
  }

  if (IsHashPartitioning()) {
    switch (*hash_schema_) {
      case YBHashSchema::kPgsqlHash:
        // TODO(neil) After a discussion, PGSQL hash should be done appropriately.
        // For now, let's not doing anything. Just borrow the multi column hash.
        FALLTHROUGH_INTENDED;
      case YBHashSchema::kMultiColumnHash: {
        // Use the given number of tablets to create partitions and ignore the other schema
        // options in the request.
        RETURN_NOT_OK(CreateHashPartitions(num_tablets, partitions));
        break;
      }
      case YBHashSchema::kRedisHash: {
        RETURN_NOT_OK(CreateHashPartitions(num_tablets, partitions, kRedisClusterSlots));
        break;
      }
    }
  }

  if (IsRangePartitioning()) {
    RETURN_NOT_OK(CreateRangePartitions(partitions));
  }

  return Status::OK();
}

Status PartitionSchema::CreatePartitions(const vector<YBPartialRow>& split_rows,
                                         const Schema& schema,
                                         vector<Partition>* partitions) const {
  const KeyEncoder<string>& hash_encoder = GetKeyEncoder<string>(GetTypeInfo(DataType::UINT32));

  // Create a partition per hash bucket combination.
  *partitions = vector<Partition>(1);
  for (const HashBucketSchema& bucket_schema : hash_bucket_schemas_) {
    vector<Partition> new_partitions;
    // For each of the partitions created so far, replicate it
    // by the number of buckets in the next hash bucketing component
    for (const Partition& base_partition : *partitions) {
      for (int32_t bucket = 0; bucket < bucket_schema.num_buckets; bucket++) {
        Partition partition = base_partition;
        partition.hash_buckets_.push_back(bucket);
        hash_encoder.Encode(&bucket, &partition.partition_key_start_);
        hash_encoder.Encode(&bucket, &partition.partition_key_end_);
        new_partitions.push_back(partition);
      }
    }
    partitions->swap(new_partitions);
  }

  std::unordered_set<size_t> range_column_idxs;
  for (ColumnId column_id : range_schema_.column_ids) {
    int column_idx = schema.find_column_by_id(column_id);
    if (column_idx == Schema::kColumnNotFound) {
      return STATUS_FORMAT(
          InvalidArgument, "Range partition column ID $0 not found in table schema", column_id);
    }
    if (!InsertIfNotPresent(&range_column_idxs, column_idx)) {
      return STATUS(InvalidArgument, "Duplicate column in range partition",
                                     schema.column(column_idx).name());
    }
  }

  // Create the start range keys.
  set<string> start_keys;
  string start_key;
  for (const YBPartialRow& row : split_rows) {
    int column_count = 0;
    for (size_t column_idx = 0; column_idx < schema.num_columns(); column_idx++) {
      const ColumnSchema& column = schema.column(column_idx);
      if (row.IsColumnSet(column_idx)) {
        if (ContainsKey(range_column_idxs, column_idx)) {
          column_count++;
        } else {
          return STATUS(InvalidArgument, "Split rows may only contain values for "
                                         "range partitioned columns", column.name());
        }
      }
    }

    // Check for an empty split row.
    if (column_count == 0) {
    return STATUS(InvalidArgument, "Split rows must contain a value for at "
                                   "least one range partition column");
    }

    start_key.clear();
    RETURN_NOT_OK(EncodeColumns(row, range_schema_.column_ids, &start_key));

    // Check for a duplicate split row.
    if (!InsertIfNotPresent(&start_keys, start_key)) {
      return STATUS(InvalidArgument, "Duplicate split row", row.ToString());
    }
  }

  // Create a partition per range and hash bucket combination.
  vector<Partition> new_partitions;
  for (const Partition& base_partition : *partitions) {
    start_key.clear();

    for (const string& end_key : start_keys) {
      Partition partition = base_partition;
      partition.partition_key_start_.append(start_key);
      partition.partition_key_end_.append(end_key);
      new_partitions.push_back(partition);
      start_key = end_key;
    }

    // Add the final range.
    Partition partition = base_partition;
    partition.partition_key_start_.append(start_key);
    new_partitions.push_back(partition);
  }
  partitions->swap(new_partitions);

  // Note: the following discussion and logic only takes effect when the table's
  // partition schema includes at least one hash bucket component.
  //
  // At this point, we have the full set of partitions built up, but each
  // partition only covers a finite slice of the partition key-space. Some
  // operations involving partitions are easier (pruning, client meta cache) if
  // it can be assumed that the partition keyspace does not have holes.
  //
  // In order to 'fill in' the partition key space, the absolute first and last
  // partitions are extended to cover the rest of the lower and upper partition
  // range by clearing the start and end partition key, respectively.
  //
  // When the table has two or more hash components, there will be gaps in
  // between partitions at the boundaries of the component ranges. Similar to
  // the absolute start and end case, these holes are filled by clearing the
  // partition key beginning at the hash component. For a concrete example,
  // see PartitionTest::TestCreatePartitions.
  for (Partition& partition : *partitions) {
    if (partition.range_key_start().empty()) {
      for (size_t i = partition.hash_buckets().size(); i > 0;) {
        --i;
        if (partition.hash_buckets()[i] != 0) {
          break;
        }
        partition.partition_key_start_.erase(kEncodedBucketSize * i);
      }
    }
    if (partition.range_key_end().empty()) {
      for (size_t i = partition.hash_buckets().size(); i > 0;) {
        --i;
        partition.partition_key_end_.erase(kEncodedBucketSize * i);
        int32_t hash_bucket = partition.hash_buckets()[i] + 1;
        if (hash_bucket != hash_bucket_schemas_[i].num_buckets) {
          hash_encoder.Encode(&hash_bucket, &partition.partition_key_end_);
          break;
        }
      }
    }
  }

  return Status::OK();
}

template<typename Row>
Status PartitionSchema::PartitionContainsRowImpl(const Partition& partition,
                                                 const Row& row,
                                                 bool* contains) const {
  CHECK_EQ(partition.hash_buckets().size(), hash_bucket_schemas_.size());
  for (size_t i = 0; i < hash_bucket_schemas_.size(); i++) {
    const HashBucketSchema& hash_bucket_schema = hash_bucket_schemas_[i];
    int32_t bucket;
    RETURN_NOT_OK(BucketForRow(row, hash_bucket_schema, &bucket));

    if (bucket != partition.hash_buckets()[i]) {
      *contains = false;
      return Status::OK();
    }
  }

  string partition_key;
  if (hash_schema_) {
    switch (*hash_schema_) {
      case YBHashSchema::kPgsqlHash:
        // TODO(neil) Discussion is needed. PGSQL hash should be done appropriately.
        // For now, let's not doing anything. Just borrow code from multi column hashing style.
        FALLTHROUGH_INTENDED;
      case YBHashSchema::kMultiColumnHash:
        RETURN_NOT_OK(EncodeColumns(row, &partition_key));
        break;
      case YBHashSchema::kRedisHash:
        RETURN_NOT_OK(EncodeRedisKey(row, &partition_key));
        break;
    }
  }

  // If all of the hash buckets match, then the row is contained in the
  // partition if the row is gte the lower bound; and if there is no upper
  // bound, or the row is lt the upper bound.
  *contains = (Slice(partition_key).compare(partition.range_key_start()) >= 0)
           && (partition.range_key_end().empty()
                || Slice(partition_key).compare(partition.range_key_end()) < 0);

  return Status::OK();
}

Status PartitionSchema::PartitionContainsRow(const Partition& partition,
                                             const YBPartialRow& row,
                                             bool* contains) const {
  return PartitionContainsRowImpl(partition, row, contains);
}

Status PartitionSchema::PartitionContainsRow(const Partition& partition,
                                             const ConstContiguousRow& row,
                                             bool* contains) const {
  return PartitionContainsRowImpl(partition, row, contains);
}

Status PartitionSchema::DecodeRangeKey(Slice* encoded_key,
                                       YBPartialRow* row,
                                       Arena* arena) const {
  ContiguousRow cont_row(row->schema(), row->row_data_);
  for (size_t i = 0; i < range_schema_.column_ids.size(); i++) {

    if (encoded_key->empty()) {
      // This can happen when decoding partition start and end keys, since they
      // are truncated to simulate absolute upper and lower bounds.
      continue;
    }

    int32_t column_idx = row->schema()->find_column_by_id(range_schema_.column_ids[i]);
    const ColumnSchema& column = row->schema()->column(column_idx);
    const KeyEncoder<faststring>& key_encoder = GetKeyEncoder<faststring>(column.type_info());
    bool is_last = i == (range_schema_.column_ids.size() - 1);

    // Decode the column.
    RETURN_NOT_OK_PREPEND(key_encoder.Decode(encoded_key,
                                             is_last,
                                             arena,
                                             cont_row.mutable_cell_ptr(column_idx)),
                          Format("Error decoding partition key range component '$0'",
                                 column.name()));
    // Mark the column as set.
    BitmapSet(row->isset_bitmap_, column_idx);
  }
  if (!encoded_key->empty()) {
    return STATUS(InvalidArgument, "unable to fully decode partition key range components");
  }
  return Status::OK();
}

// Decodes a slice of a partition key into the buckets. The slice is modified to
// remove the hash components.
Status PartitionSchema::DecodeHashBuckets(Slice* encoded_key,
                                          vector<int32_t>* buckets) const {
  size_t hash_components_size = kEncodedBucketSize * hash_bucket_schemas_.size();
  if (encoded_key->size() < hash_components_size) {
    return STATUS(InvalidArgument,
        Format("expected encoded hash key to be at least $0 bytes (only found $1)",
               hash_components_size, encoded_key->size()));
  }
  for (const auto& schema : hash_bucket_schemas_) {
    (void) schema; // quiet unused variable warning
    uint32_t big_endian;
    memcpy(&big_endian, encoded_key->data(), sizeof(uint32_t));
    buckets->push_back(BigEndian::ToHost32(big_endian));
    encoded_key->remove_prefix(sizeof(uint32_t));
  }

  return Status::OK();
}

string PartitionSchema::RangePartitionDebugString(const Partition& partition,
                                                  const Schema& schema) const {
  CHECK(!schema.num_hash_key_columns());
  std::string s;
  s.append("range: [");
  if (partition.partition_key_start().empty()) {
    s.append("<start>");
  } else {
    s.append(DocKey::DebugSliceToString(partition.partition_key_start()));
  }
  s.append(", ");
  if (partition.partition_key_end().empty()) {
    s.append("<end>");
  } else {
    s.append(DocKey::DebugSliceToString(partition.partition_key_end()));
  }
  s.append(")");
  return s;
}

namespace {

std::string HashBoundsDebugString(const Partition& partition) {
  auto bounds = partition.GetKeysAsHashBoundsInclusive();
  if (!bounds.ok()) {
    return bounds.status().ToString();
  }
  return Format(
      "[0x$0, 0x$1]", Uint16ToHexString(bounds->first), Uint16ToHexString(bounds->second));
}

std::string HashPartitionDebugString(const Partition& partition) {
  return Format("hash_split: $0", HashBoundsDebugString(partition));
}

} // namespace

string PartitionSchema::PartitionDebugString(
    const Partition& partition, const Schema& schema) const {
  if (schema.num_hash_key_columns() == 0) {
    return RangePartitionDebugString(partition, schema);
  }

  if (hash_schema_) {
    switch (*hash_schema_) {
      case YBHashSchema::kRedisHash: FALLTHROUGH_INTENDED;
      case YBHashSchema::kPgsqlHash: FALLTHROUGH_INTENDED;
      case YBHashSchema::kMultiColumnHash: {
        return HashPartitionDebugString(partition);
      }
    }
  }

  std::string s;
  if (!partition.hash_buckets().empty()) {
    vector<string> components;
    for (int32_t bucket : partition.hash_buckets()) {
      components.push_back(Format("$0", bucket));
    }
    s.append("hash buckets: (");
    s.append(JoinStrings(components, ", "));
    if (!range_schema_.column_ids.empty()) {
      s.append("), ");
    } else {
      s.append(")");
    }
  }

  if (!range_schema_.column_ids.empty()) {
    Arena arena(1024, 128 * 1024);
    YBPartialRow start_row(&schema);
    YBPartialRow end_row(&schema);

    s.append("range: [");

    vector<string> start_components;
    Slice encoded_range_key_start = partition.range_key_start();
    Status status;
    status = DecodeRangeKey(&encoded_range_key_start, &start_row, &arena);
    if (status.ok()) {
      AppendRangeDebugStringComponentsOrString(start_row, "<start>", &start_components);
      s.append(JoinStrings(start_components, ", "));
    } else {
      s.append(Format("<decode-error: $0>", status.ToString()));
    }
    s.append(", ");

    vector<string> end_components;
    Slice encoded_range_key_end = partition.range_key_end();
    status = DecodeRangeKey(&encoded_range_key_end, &end_row, &arena);
    if (status.ok()) {
      AppendRangeDebugStringComponentsOrString(end_row, "<end>", &end_components);
      s.append(JoinStrings(end_components, ", "));
    } else {
      s.append(Format("<decode-error: $0>", status.ToString()));
    }
    s.append(")");
  }

  return s;
}

void PartitionSchema::AppendRangeDebugStringComponentsOrString(const YBPartialRow& row,
                                                               const GStringPiece default_string,
                                                               vector<string>* components) const {
  ConstContiguousRow const_row(row.schema(), row.row_data_);

  for (ColumnId column_id : range_schema_.column_ids) {
    string column;
    int32_t column_idx = row.schema()->find_column_by_id(column_id);
    if (column_idx == Schema::kColumnNotFound) {
      components->push_back("<unknown-column>");
      continue;
    }
    const ColumnSchema& column_schema = row.schema()->column(column_idx);

    if (!row.IsColumnSet(column_idx)) {
      components->push_back(default_string.as_string());
      break;
    } else {
      column_schema.DebugCellAppend(const_row.cell(column_idx), &column);
    }

    components->push_back(column);
  }
}

void PartitionSchema::AppendRangeDebugStringComponentsOrMin(const YBPartialRow& row,
                                                            vector<string>* components) const {
  ConstContiguousRow const_row(row.schema(), row.row_data_);

  for (ColumnId column_id : range_schema_.column_ids) {
    string column;
    int32_t column_idx = row.schema()->find_column_by_id(column_id);
    if (column_idx == Schema::kColumnNotFound) {
      components->push_back("<unknown-column>");
      continue;
    }
    const ColumnSchema& column_schema = row.schema()->column(column_idx);

    if (!row.IsColumnSet(column_idx)) {
      uint8_t min_value[kLargestTypeSize];
      column_schema.type_info()->CopyMinValue(&min_value);
      SimpleConstCell cell(&column_schema, &min_value);
      column_schema.DebugCellAppend(cell, &column);
    } else {
      column_schema.DebugCellAppend(const_row.cell(column_idx), &column);
    }

    components->push_back(column);
  }
}

string PartitionSchema::RowDebugString(const ConstContiguousRow& row) const {
  vector<string> components;

  for (const HashBucketSchema& hash_bucket_schema : hash_bucket_schemas_) {
    int32_t bucket;
    Status s = BucketForRow(row, hash_bucket_schema, &bucket);
    if (s.ok()) {
      components.push_back(Format("bucket=$0", bucket));
    } else {
      components.push_back(Format("<bucket-error: $0>", s.ToString()));
    }
  }

  for (ColumnId column_id : range_schema_.column_ids) {
    string column;
    int32_t column_idx = row.schema()->find_column_by_id(column_id);
    if (column_idx == Schema::kColumnNotFound) {
      components.push_back("<unknown-column>");
      break;
    }
    row.schema()->column(column_idx).DebugCellAppend(row.cell(column_idx), &column);
    components.push_back(column);
  }

  return JoinStrings(components, ", ");
}

string PartitionSchema::RowDebugString(const YBPartialRow& row) const {
  vector<string> components;

  for (const HashBucketSchema& hash_bucket_schema : hash_bucket_schemas_) {
    int32_t bucket;
    Status s = BucketForRow(row, hash_bucket_schema, &bucket);
    if (s.ok()) {
      components.push_back(Format("bucket=$0", bucket));
    } else {
      components.push_back(Format("<bucket-error: $0>", s.ToString()));
    }
  }

  AppendRangeDebugStringComponentsOrMin(row, &components);

  return JoinStrings(components, ", ");
}

string PartitionSchema::PartitionKeyDebugString(const string& key, const Schema& schema) const {
  Slice encoded_key = key;

  vector<string> components;

  if (hash_schema_) {
    switch (*hash_schema_) {
      case YBHashSchema::kRedisHash: FALLTHROUGH_INTENDED;
      case YBHashSchema::kMultiColumnHash:
        if (key.empty()) {
          return "hash_code: NaN";
        } else {
          return Format("hash_code: $0", DecodeMultiColumnHashValue(key));
        }
      case YBHashSchema::kPgsqlHash:
        return "Pgsql Hash";
    }
  }

  if (!hash_bucket_schemas_.empty()) {
    vector<int32_t> buckets;
    Status s = DecodeHashBuckets(&encoded_key, &buckets);
    if (!s.ok()) {
      return Format("<hash-decode-error: $0>", s.ToString());
    }
    for (int32_t bucket : buckets) {
      components.push_back(Format("bucket=$0", bucket));
    }
  }

  if (!range_schema_.column_ids.empty()) {
    Arena arena(1024, 128 * 1024);
    YBPartialRow row(&schema);

    Status s = DecodeRangeKey(&encoded_key, &row, &arena);
    if (!s.ok()) {
      return Format("<range-decode-error: $0>", s.ToString());
    }

    AppendRangeDebugStringComponentsOrMin(row, &components);
  }

  return JoinStrings(components, ", ");
}

namespace {
// Converts a list of column IDs to a string with the column names seperated by
// a comma character.
string ColumnIdsToColumnNames(const Schema& schema,
                              const vector<ColumnId> column_ids) {
  vector<string> names;
  for (ColumnId column_id : column_ids) {
    names.push_back(schema.column(schema.find_column_by_id(column_id)).name());
  }

  return JoinStrings(names, ", ");
}
} // namespace

string PartitionSchema::DebugString(const Schema& schema) const {
  vector<string> component_types;

  if (hash_schema_) {
    switch (*hash_schema_) {
      case YBHashSchema::kRedisHash:
        return "Redis Hash Partition";
      case YBHashSchema::kMultiColumnHash: {
        string component = "Multi Column Hash Partition. Partition columns: ";
        const std::vector<ColumnSchema>& cols = schema.columns();
        for (size_t idx = 0; idx < schema.num_hash_key_columns(); idx++) {
          component.append(Format("$0($1)  ", cols[idx].name(), cols[idx].type_info()->name));
        }
        component_types.push_back(component);
        break;
      }
      case YBHashSchema::kPgsqlHash:
        return "Pgsql Hash Partition";
    }
  }

  if (!hash_bucket_schemas_.empty()) {
    vector<string> hash_components;
    for (const HashBucketSchema& hash_bucket_schema : hash_bucket_schemas_) {
      string component;
      component.append(Format("(bucket count: $0", hash_bucket_schema.num_buckets));
      if (hash_bucket_schema.seed != 0) {
        component.append(Format(", seed: $0", hash_bucket_schema.seed));
      }
      component.append(Format(", columns: [$0])",
                              ColumnIdsToColumnNames(schema, hash_bucket_schema.column_ids)));
      hash_components.push_back(component);
    }
    component_types.push_back(Format("hash bucket components: [$0]",
                                     JoinStrings(hash_components, ", ")));
  }

  if (!range_schema_.column_ids.empty()) {
    component_types.push_back(Format("range columns: [$0]",
                                     ColumnIdsToColumnNames(schema, range_schema_.column_ids)));
  }
  return JoinStrings(component_types, ", ");
}

bool PartitionSchema::Equals(const PartitionSchema& other) const {
  if (this == &other) return true;

  // Compare if both partitions schema are using a hash based scheme.
  if ((hash_schema_ != other.hash_schema_) ||
      (hash_schema_ && other.hash_schema_ && *hash_schema_ != *other.hash_schema_)) {
    return false;
  }

  // Compare range component.
  if (range_schema_ != other.range_schema_) return false;

  // Compare hash bucket components.
  if (hash_bucket_schemas_ != other.hash_bucket_schemas_) return false;

  return true;
}

// Encodes the specified primary key columns of the supplied row into the buffer.
Status PartitionSchema::EncodeColumns(const ConstContiguousRow& row,
                                      const vector<ColumnId>& column_ids,
                                      string* buf) {
  for (size_t i = 0; i < column_ids.size(); i++) {
    ColumnId column_id = column_ids[i];
    int32_t column_idx = row.schema()->find_column_by_id(column_id);
    const TypeInfo* type = row.schema()->column(column_idx).type_info();
    GetKeyEncoder<string>(type).Encode(row.cell_ptr(column_idx), i + 1 == column_ids.size(), buf);
  }
  return Status::OK();
}

// Encodes the specified primary key columns of the supplied row into the buffer.
Status PartitionSchema::EncodeColumns(const YBPartialRow& row,
                                      const vector<ColumnId>& column_ids,
                                      string* buf) {
  for (size_t i = 0; i < column_ids.size(); i++) {
    int32_t column_idx = row.schema()->find_column_by_id(column_ids[i]);
    CHECK(column_idx != Schema::kColumnNotFound);
    const TypeInfo* type_info = row.schema()->column(column_idx).type_info();
    const KeyEncoder<string>& encoder = GetKeyEncoder<string>(type_info);

    if (PREDICT_FALSE(!row.IsColumnSet(column_idx))) {
      uint8_t min_value[kLargestTypeSize];
      type_info->CopyMinValue(min_value);
      encoder.Encode(min_value, i + 1 == column_ids.size(), buf);
    } else {
      ContiguousRow cont_row(row.schema(), row.row_data_);
      encoder.Encode(cont_row.cell_ptr(column_idx), i + 1 == column_ids.size(), buf);
    }
  }
  return Status::OK();
}

uint16_t PartitionSchema::HashColumnCompoundValue(std::string_view compound) {
  // In the future, if you wish to change the hashing behavior, you must introduce a new hashing
  // method for your newly-created tables.  Existing tables must continue to use their hashing
  // methods that was define by their PartitionSchema.

  // At the moment, Jenkins' hash is the only method we are using. In the future, we'll keep this
  // as the default hashing behavior. Constant 'kseed" cannot be changed as it'd yield a different
  // hashing result.
  static const int kseed = 97;
  const uint64_t hash_value = Hash64StringWithSeed(compound, kseed);

  // Convert the 64-bit hash value to 16 bit integer.
  const uint64_t h1 = hash_value >> 48;
  const uint64_t h2 = 3 * (hash_value >> 32);
  const uint64_t h3 = 5 * (hash_value >> 16);
  const uint64_t h4 = 7 * (hash_value & 0xffff);

  return (h1 ^ h2 ^ h3 ^ h4) & 0xffff;
}

// Encodes the hash columns of the supplied row into a 2-byte partition key.
Status PartitionSchema::EncodeColumns(const ConstContiguousRow& row, string* buf) {
  string tmp;
  auto num_cols = row.schema()->num_hash_key_columns();
  for (size_t col_idx = 0; col_idx < num_cols; col_idx++) {
    const TypeInfo* type = row.schema()->column(col_idx).type_info();
    GetKeyEncoder<string>(type).Encode(row.cell_ptr(col_idx), col_idx + 1 == num_cols, &tmp);
  }

  uint16_t hash_value = HashColumnCompoundValue(tmp);
  *buf = EncodeMultiColumnHashValue(hash_value);
  return Status::OK();
}

// Encodes the hash columns of the supplied row into a 2-byte partition key.
Status PartitionSchema::EncodeColumns(const YBPartialRow& row, string* buf) {
  string tmp;
  auto num_cols = row.schema()->num_hash_key_columns();
  for (size_t col_idx = 0; col_idx < num_cols; col_idx++) {
    const TypeInfo* type_info = row.schema()->column(col_idx).type_info();
    const KeyEncoder<string>& encoder = GetKeyEncoder<string>(type_info);

    if (PREDICT_FALSE(!row.IsColumnSet(col_idx))) {
      LOG(FATAL) << "Hash column must be specified: " << col_idx;
    } else {
      ContiguousRow cont_row(row.schema(), row.row_data_);
      encoder.Encode(cont_row.cell_ptr(col_idx), col_idx + 1 == num_cols, &tmp);
    }
  }

  uint16_t hash_value = HashColumnCompoundValue(tmp);
  *buf = EncodeMultiColumnHashValue(hash_value);
  return Status::OK();
}

template<typename Row>
Status PartitionSchema::BucketForRow(const Row& row,
                                     const HashBucketSchema& hash_bucket_schema,
                                     int32_t* bucket) {
  string buf;
  RETURN_NOT_OK(EncodeColumns(row, hash_bucket_schema.column_ids, &buf));
  uint16_t hash_value = HashColumnCompoundValue(buf);
  *bucket = hash_value % static_cast<uint64_t>(hash_bucket_schema.num_buckets);
  return Status::OK();
}

//------------------------------------------------------------
// Template instantiations: We instantiate all possible templates to avoid linker issues.
// see: https://isocpp.org/wiki/faq/templates#separate-template-fn-defn-from-decl
//------------------------------------------------------------

template
Status PartitionSchema::BucketForRow(const YBPartialRow& row,
                                     const HashBucketSchema& hash_bucket_schema,
                                     int32_t* bucket);

template
Status PartitionSchema::BucketForRow(const ConstContiguousRow& row,
                                     const HashBucketSchema& hash_bucket_schema,
                                     int32_t* bucket);

void PartitionSchema::Clear() {
  hash_bucket_schemas_.clear();
  range_schema_.column_ids.clear();
  hash_schema_ = std::nullopt;
}

Status PartitionSchema::Validate(const Schema& schema) const {
  set<ColumnId> hash_columns;
  for (const PartitionSchema::HashBucketSchema& hash_schema : hash_bucket_schemas_) {
    if (hash_schema.num_buckets < 2) {
      return STATUS(InvalidArgument, "must have at least two hash buckets");
    }

    if (hash_schema.column_ids.size() < 1) {
      return STATUS(InvalidArgument, "must have at least one hash column");
    }

    for (ColumnId hash_column : hash_schema.column_ids) {
      if (!hash_columns.insert(hash_column).second) {
        return STATUS(InvalidArgument, "hash bucket schema components must not "
                                       "contain columns in common");
      }
      int32_t column_idx = schema.find_column_by_id(hash_column);
      if (column_idx == Schema::kColumnNotFound) {
        return STATUS(InvalidArgument, "must specify existing columns for hash "
                                       "bucket partition components");
      } else if (implicit_cast<size_t>(column_idx) >= schema.num_key_columns()) {
        return STATUS(InvalidArgument, "must specify only primary key columns for "
                                       "hash bucket partition components");
      }
    }
  }

  for (ColumnId column_id : range_schema_.column_ids) {
    int32_t column_idx = schema.find_column_by_id(column_id);
    if (column_idx == Schema::kColumnNotFound) {
      return STATUS(InvalidArgument, "must specify existing columns for range "
                                     "partition component");
    } else if (implicit_cast<size_t>(column_idx) >= schema.num_key_columns()) {
      return STATUS(InvalidArgument, "must specify only primary key columns for "
                                     "range partition component");
    }
  }

  return Status::OK();
}

bool PartitionSchema::IsHashPartitioning() const { return hash_schema_ != std::nullopt; }

YBHashSchema PartitionSchema::hash_schema() const {
  CHECK(hash_schema_);
  return *hash_schema_;
}

const PartitionSchema::RangeSchema& PartitionSchema::range_schema() const {
  return range_schema_;
}

void PartitionSchema::ProcessHashKeyEntry(const LWQLValuePB& value_pb, std::string* out) {
  AppendToKey(value_pb, out);
}

void PartitionSchema::ProcessHashKeyEntry(const LWPgsqlExpressionPB& expr, std::string* out) {
  AppendToKey(expr.value(), out);
}

void PartitionSchema::ProcessHashKeyEntry(const PgsqlExpressionPB& expr, std::string* out) {
  AppendToKey(expr.value(), out);
}

template <class Col>
Result<KeyEntryValues> GetRangeComponents(
    const Schema& schema, const Col& range_cols, const bool lower_bound) {
  size_t column_idx = 0;
  auto range_cols_it = range_cols.begin();
  const auto num_range_key_columns = schema.num_range_key_columns();
  KeyEntryValues result;
  for (const auto& col_id : schema.column_ids()) {
    if (!schema.is_range_column(col_id)) {
      continue;
    }

    const ColumnSchema& column_schema = VERIFY_RESULT(schema.column_by_id(col_id));

    if (schema.table_properties().partitioning_version() > 0) {
      if (column_idx < static_cast<size_t>(range_cols.size())) {
        result.push_back(KeyEntryValue::FromQLValuePBForKey(
            range_cols_it->value(), column_schema.sorting_type()));
      } else {
        result.emplace_back(lower_bound ? KeyEntryType::kLowest : KeyEntryType::kHighest);
      }
    } else {
      if (column_idx >= static_cast<size_t>(range_cols.size()) ||
          range_cols_it->value().value_case() == QLValuePB::VALUE_NOT_SET) {
        result.emplace_back(lower_bound ? KeyEntryType::kLowest : KeyEntryType::kHighest);
      } else {
        result.push_back(KeyEntryValue::FromQLValuePB(
            range_cols_it->value(), column_schema.sorting_type()));
      }
    }

    ++range_cols_it;
    if (++column_idx == num_range_key_columns) {
      break;
    }
  }

  if (!lower_bound) {
    result.emplace_back(KeyEntryType::kHighest);
  }
  return result;
}

template <class Col>
Result<std::string> GetRangePartitionKey(const Schema& schema, const Col& range_cols) {
  RSTATUS_DCHECK(!schema.num_hash_key_columns(), IllegalState,
      "Cannot get range partition key for hash partitioned table");

  auto range_components = VERIFY_RESULT(GetRangeComponents(schema, range_cols, true));
  return DocKey(std::move(range_components)).Encode().ToStringBuffer();
}

#define YB_INSTANTIATE_RANGE_KEY_FUNCS(Col) \
    template Result<KeyEntryValues> GetRangeComponents<Col>(const Schema&, const Col&, bool); \
    template Result<std::string> GetRangePartitionKey<Col>(const Schema&, const Col&);

YB_INSTANTIATE_RANGE_KEY_FUNCS(google::protobuf::RepeatedPtrField<PgsqlExpressionPB>)
YB_INSTANTIATE_RANGE_KEY_FUNCS(ArenaList<LWPgsqlExpressionPB>)

#undef YB_INSTANTIATE_RANGE_KEY_FUNCS

namespace {

void SetPartitionKey(const Slice& value, LWPgsqlReadRequestPB* request) {
  request->dup_partition_key(value);
}

void SetPartitionKey(const Slice& value, LWPgsqlWriteRequestPB* request) {
  request->dup_partition_key(value);
}

void SetPartitionKey(const Slice& value, PgsqlReadRequestPB* request) {
  request->set_partition_key(value.cdata(), value.size());
}

void SetPartitionKey(const Slice& value, PgsqlWriteRequestPB* request) {
  request->set_partition_key(value.cdata(), value.size());
}

template <class Req>
void SetHashCodePartitionKey(uint16_t hash_code, Req* request) {
  if (request->is_forward_scan()) {
    if (hash_code == 0) {
      request->clear_partition_key();
    } else {
      SetPartitionKey(PartitionSchema::EncodeMultiColumnHashValue(hash_code), request);
    }
  } else {
    if (hash_code == PartitionSchema::kMaxPartitionKey) {
      request->clear_partition_key();
    } else {
      SetPartitionKey(PartitionSchema::EncodeMultiColumnHashValue(hash_code + 1), request);
    }
  }
}

template<class Req>
auto* GetPagingState(const Req& request) {
  if (request.has_index_request()) {
    return request.index_request().has_paging_state()
        ? &request.index_request().paging_state() : nullptr;
  }
  return request.has_paging_state() ? &request.paging_state() : nullptr;
}

Result<uint16_t> GetHashCodeFromBound(const Slice& key) {
  uint16_t hash_code;
  if (PartitionSchema::IsValidHashPartitionKeyBound(key)) {
    DCHECK(!yb_allow_dockey_bounds) << "Invalid request bound: " << key.ToDebugHexString();
    hash_code = PartitionSchema::DecodeMultiColumnHashValue(key);
  } else {
    DCHECK(yb_allow_dockey_bounds) << "Invalid request bound: " << key.ToDebugHexString();
    hash_code = VERIFY_RESULT(DocKey::DecodeHash(key));
  }
  return hash_code;
}

template<class Req>
Status InitHashPartitionKey(
    const Schema& schema, const PartitionSchema& partition_schema, Req* request) {
  // Seek a specific partition_key from read_request, also set the hash_code/max_hash_code bounds.
  // 1. paging_state -- Use the partition key provided by the server. It is a follow-up request, so
  //    the hash code bounds are already set.
  // 2. hash column values -- Full set of hash values allow to calculate the hash code, which sets
  //    the partition key, and the both hash code bounds.
  // 3. lower and upper bound -- If set, provide the value for the hash_code and the max_hash_code
  //    respectively. Depending on the scan direction, one of them provides the partition key value.
  if (auto* paging_state = GetPagingState(*request); paging_state) {
    // TODO: DocDB used to set the next partition key as the hash code of the next row (see
    // PgsqlReadOperation::SetPagingState) regardless of the scan direction. That is inconsistent
    // with the current semantics of the partition key, which is exclusive in the backward scan.
    // While we have fixed it in DocDB, there is a backward compatibility problem, at the time of
    // upgrade there may be nodes still sending the inclusive hash code.
    // So for now we extract the hash code from the next row key, later on, when we don't have to
    // maintain backward compatibility with older versions, we can use the partition key from the
    // paging state unconditionally.
    if (paging_state->has_next_row_key()) {
      auto hash_code = VERIFY_RESULT(DocKey::DecodeHash(paging_state->next_row_key()));
      SetHashCodePartitionKey(hash_code, request);
    } else {
      SetPartitionKey(paging_state->next_partition_key(), request);
    }
    return Status::OK();
  }
  if (!request->partition_column_values().empty()) {
    // If hashed columns are set, use them to compute the exact key and set the bounds
    auto hash_code = VERIFY_RESULT(partition_schema.PgsqlHashColumnCompoundValue(
        request->partition_column_values()));
    request->set_hash_code(hash_code);
    request->set_max_hash_code(hash_code);
    SetHashCodePartitionKey(hash_code, request);
    return Status::OK();
  }
  request->clear_partition_key();
  if (request->has_lower_bound()) {
    auto hash_code = VERIFY_RESULT(GetHashCodeFromBound(request->lower_bound().key()));
    request->set_hash_code(hash_code);
    if (request->is_forward_scan()) {
      SetHashCodePartitionKey(hash_code, request);
    }
  }
  if (request->has_upper_bound()) {
    auto max_hash_code = VERIFY_RESULT(GetHashCodeFromBound(request->upper_bound().key()));
    request->set_max_hash_code(max_hash_code);
    if (!request->is_forward_scan()) {
      SetHashCodePartitionKey(max_hash_code, request);
    }
  }
  return Status::OK();
}

template<class Req>
Status InitRangePartitionKey(const Schema& schema, Req* request) {
  // Seek a specific partition_key from read_request
  // 1. paging_state -- Use the partition key provided by the server.
  // 2. upper or lower bound -- If the scan direction is forward, the lower bound is the
  //    partition key. For the backward scan the partition key is implicitly exclusive, so if the
  //    upper bound is set and is inclusive, the partition key should be set strictly greater than
  //    the upper bound.
  if (auto *paging_state = GetPagingState(*request); paging_state) {
    SetPartitionKey(paging_state->next_partition_key(), request);
    return Status::OK();
  }
  request->clear_partition_key();
  if (request->has_lower_bound() && request->is_forward_scan()) {
    SetPartitionKey(request->lower_bound().key(), request);
  }
  if (request->has_upper_bound() && !request->is_forward_scan()) {
    if (request->upper_bound().is_inclusive()) {
      // Partition key is exclusive, so we add +inf to include the upper bound value itself.
      DocKey doc_key;
      VERIFY_RESULT(doc_key.DecodeFrom(
          request->upper_bound().key(), DocKeyPart::kWholeDocKey, AllowSpecial::kTrue));
      doc_key.AddRangeComponent(KeyEntryValue(KeyEntryType::kHighest));
      SetPartitionKey(doc_key.Encode(), request);
    } else {
      SetPartitionKey(request->upper_bound().key(), request);
    }
  }
  return Status::OK();
}

template<class Req>
Status InitReadPartitionKeyImpl(
    const Schema& schema, const PartitionSchema& partition_schema, Req* request) {
  if (schema.num_hash_key_columns() > 0) {
    return InitHashPartitionKey(schema, partition_schema, request);
  }

  return InitRangePartitionKey(schema, request);
}

template<class Req>
Status InitWritePartitionKeyImpl(
    const Schema& schema, const PartitionSchema& partition_schema, Req* request) {
  const auto& ybctid = request->ybctid_column_value().value();
  if (schema.num_hash_key_columns() > 0) {
    if (!IsNull(ybctid)) {
      const uint16 hash_code = VERIFY_RESULT(DocKey::DecodeHash(ybctid.binary_value()));
      request->set_hash_code(hash_code);
      SetPartitionKey(PartitionSchema::EncodeMultiColumnHashValue(hash_code), request);
      return Status::OK();
    }

    // Computing the partition_key.
    auto partition_key = VERIFY_RESULT(partition_schema.EncodePgsqlHash(
        request->partition_column_values()));
    request->set_hash_code(PartitionSchema::DecodeMultiColumnHashValue(partition_key));
    SetPartitionKey(partition_key, request);
    return Status::OK();
  } else {
    // Range partitioned table
    if (!IsNull(ybctid)) {
      SetPartitionKey(ybctid.binary_value(), request);
      return Status::OK();
    }

    // Computing the range key.
    SetPartitionKey(
        VERIFY_RESULT(GetRangePartitionKey(schema, request->range_column_values())), request);
    return Status::OK();
  }
}

}  // namespace

Status InitPartitionKey(
    const Schema& schema, const PartitionSchema& partition_schema, PgsqlReadRequestPB* request) {
  return InitReadPartitionKeyImpl(schema, partition_schema, request);
}

Status InitPartitionKey(
    const Schema& schema, const PartitionSchema& partition_schema, PgsqlWriteRequestPB* request) {
  return InitWritePartitionKeyImpl(schema, partition_schema, request);
}

Status InitPartitionKey(
    const Schema& schema, const PartitionSchema& partition_schema, LWPgsqlReadRequestPB* request) {
  return InitReadPartitionKeyImpl(schema, partition_schema, request);
}

Status InitPartitionKey(
    const Schema& schema, const PartitionSchema& partition_schema, LWPgsqlWriteRequestPB* request) {
  return InitWritePartitionKeyImpl(schema, partition_schema, request);
}

}  // namespace yb::dockv
