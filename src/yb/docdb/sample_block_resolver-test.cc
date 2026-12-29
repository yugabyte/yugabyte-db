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

#include "yb/docdb/sample_block_resolver.h"

#include <algorithm>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "yb/common/common.pb.h"
#include "yb/common/ql_value.h"
#include "yb/common/schema.h"

#include "yb/docdb/doc_read_context.h"
#include "yb/docdb/docdb_test_base.h"
#include "yb/docdb/key_bounds.h"
#include "yb/docdb/ql_rocksdb_storage.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/doc_path.h"
#include "yb/dockv/partition.h"
#include "yb/dockv/value_type.h"

#include "yb/gutil/casts.h"

#include "yb/rocksdb/db.h"
#include "yb/rocksdb/table.h"
#include "yb/rocksdb/table_properties.h"

#include "yb/util/cast.h"
#include "yb/util/coding.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/random_util.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/test_macros.h"

DECLARE_bool(rocksdb_write_cumulative_index_entry_counts);
DECLARE_bool(rocksdb_disable_compactions);
DECLARE_bool(ysql_docdb_blocks_sampling_use_position);
DECLARE_int32(index_block_restart_interval);
DECLARE_int64(db_block_size_bytes);
DECLARE_int64(db_index_block_size_bytes);
DECLARE_int64(db_min_keys_per_index_block);
DECLARE_uint32(ysql_docdb_blocks_sampling_extra_picks_percent);
DECLARE_uint32(ysql_docdb_blocks_sampling_min_sst_index_entries_per_pick);

namespace yb::docdb {

using dockv::DocKey;
using dockv::DocPath;
using dockv::KeyEntryValue;

namespace {

YB_STRONGLY_TYPED_BOOL(ByPosition);

// Logged only when GetSampleBlocks() picked sample blocks by position, rather than walking the
// merged SST index.
constexpr auto kByPositionLog = "Finished ANALYZE block sampling by position";

// Tiny blocks, so a few hundred rows give many data blocks per file and several index levels.
constexpr int64_t kBlockSize = 256;
constexpr int64_t kIndexBlockSize = 64;
constexpr int kMinIndexLevels = 3;
constexpr size_t kValueSize = 40;
// A row with this many wide columns spans several data blocks, so consecutive SST index entries
// share its DocKey.
constexpr int kNumWideColumns = 40;
constexpr size_t kWideValueSize = 100;
constexpr int kFirstWideColumn = 100;
// Above the number of sample blocks in any case, so GetSampleBlocks() keeps every sample block, in
// walk order.
constexpr size_t kNumBlocksForSample = 100000;

// Where WriteTwoTablets() splits its rows.
constexpr int kSplitRow = 300;

constexpr ColocationId kColocationIds[] = {16384, 20000, 30000};

std::string BlockToString(const std::optional<SampleBlock>& block) {
  if (!block) {
    return "none";
  }
  return Format(
      "[$0, $1)", block->first.AsSlice().ToDebugHexString(),
      block->second.AsSlice().ToDebugHexString());
}

bool IsEmpty(const SampleBlock& block) {
  return block.first.empty() && block.second.empty();
}

// The filled slots of `reservoir`, as sorted strings.
std::vector<std::string> FilledSlots(const YQLStorageIf::SampleBlocksReservoir& reservoir) {
  std::vector<std::string> blocks;
  for (const auto& block : reservoir) {
    if (!IsEmpty(block)) {
      blocks.push_back(BlockToString(block));
    }
  }
  std::sort(blocks.begin(), blocks.end());
  return blocks;
}

DocKeyHash HashOfRow(int row) {
  return narrow_cast<DocKeyHash>(row * 100);
}

DocKey HashDocKey(int row) {
  return DocKey(HashOfRow(row), dockv::KeyEntryValues{KeyEntryValue::Int32(row)});
}

DocKey ColocatedDocKey(ColocationId colocation_id, int row) {
  DocKey doc_key(colocation_id);
  doc_key.range_group().push_back(KeyEntryValue::Int32(row));
  return doc_key;
}

KeyBuffer EncodedHashPartitionKey(DocKeyHash hash) {
  PartitionSchemaPB partition_schema;
  partition_schema.set_hash_schema(PartitionSchemaPB::MULTI_COLUMN_HASH_SCHEMA);
  return KeyBuffer(CHECK_RESULT(dockv::PartitionSchema::GetEncodedPartitionKey(
      dockv::PartitionSchema::EncodeMultiColumnHashValue(hash), partition_schema)));
}

Schema HashSchema() {
  return Schema(
      {ColumnSchema("k", DataType::INT32, ColumnKind::HASH), ColumnSchema("v", DataType::STRING)},
      {ColumnId(10), ColumnId(11)});
}

Schema ColocatedSchema(ColocationId colocation_id) {
  return Schema(
      {ColumnSchema("k", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
       ColumnSchema("v", DataType::STRING)},
      {ColumnId(10), ColumnId(11)}, TableProperties(), Uuid::Nil(), colocation_id);
}

// How GetSampleBlocks() sampled a tablet, from what it logged.
struct SampleLog {
  bool walk_is_cheaper = false;
  bool pool_ran_out = false;
  bool picked = false;
};

SampleLog ParseSampleLog(const StringVectorSink& sink) {
  SampleLog log;
  for (const auto& msg : sink.logged_msgs()) {
    const auto walked =
        msg.find("Walking the merged SST index, can't pick sample blocks by position") !=
        std::string::npos;
    log.walk_is_cheaper |=
        walked && msg.find("Cheaper to walk the merged SST index") != std::string::npos;
    log.pool_ran_out |= walked && msg.find("accepted only") != std::string::npos;
    log.picked |= msg.find(kByPositionLog) != std::string::npos;
  }
  return log;
}

struct CheckStats {
  uint64_t num_items = 0;
  size_t num_blocks = 0;
  size_t num_dropped = 0;
};

} // namespace

class SampleBlockResolverTest : public DocDBTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_size_bytes) = kBlockSize;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_index_block_size_bytes) = kIndexBlockSize;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_min_keys_per_index_block) = 2;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_write_cumulative_index_entry_counts) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_use_position) = true;
    // These tablets are small enough that walking would be cheaper. Pick by position anyway.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_min_sst_index_entries_per_pick) = 0;
    // Every flush must stay its own SST file, so the files overlap.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_disable_compactions) = true;
    DocDBTestBase::SetUp();
  }

  Schema CreateSchema() override {
    return HashSchema();
  }

  void WriteColumns(
      const DocKey& doc_key, int first_column, int num_columns, size_t value_size) {
    const auto encoded_doc_key = doc_key.Encode();
    for (int column = first_column; column < first_column + num_columns; ++column) {
      ASSERT_OK(SetPrimitive(
          DocPath(encoded_doc_key, KeyEntryValue::MakeColumnId(ColumnId(column))),
          QLValue::Primitive(std::string(value_size, 'a' + column % 26)),
          HybridTime::FromMicros(++num_writes_)));
    }
  }

  void Flush() {
    ASSERT_OK(FlushRocksDbAndWait(rocksdb::FlushReason::kTestOnly));
  }

  // Files of hash-partitioned rows, each a window of rows overlapping the next file's. One row in
  // the second file is wide.
  void WriteHashFiles(int num_files) {
    constexpr int kRowsPerFile = 300;
    constexpr int kFileStride = 100;
    constexpr int kWideRow = 250;
    for (int file = 0; file < num_files; ++file) {
      for (int row = file * kFileStride; row < file * kFileStride + kRowsPerFile; ++row) {
        ASSERT_NO_FATALS(WriteColumns(HashDocKey(row), file, 1, kValueSize));
      }
      if (file == 1) {
        ASSERT_NO_FATALS(WriteColumns(
            HashDocKey(kWideRow), kFirstWideColumn, kNumWideColumns, kWideValueSize));
      }
      ASSERT_NO_FATALS(Flush());
    }
  }

  // Two files with the same rows, which give the same index keys in both.
  void WriteIdenticalFiles() {
    constexpr int kNumRows = 300;
    for (int file = 0; file < 2; ++file) {
      for (int row = 0; row < kNumRows; ++row) {
        ASSERT_NO_FATALS(WriteColumns(HashDocKey(row), 0, 1, kValueSize));
      }
      ASSERT_NO_FATALS(Flush());
    }
  }

  // Rows of two tablets split at kSplitRow, those of tablet `dropping` in two identical files, so
  // it drops about half its positions, and the other tablet's in one file.
  void WriteTwoTablets(int dropping) {
    for (int tablet = 0; tablet != 2; ++tablet) {
      for (int file = 0; file < (tablet == dropping ? 2 : 1); ++file) {
        for (int row = tablet * kSplitRow; row < (tablet + 1) * kSplitRow; ++row) {
          ASSERT_NO_FATALS(WriteColumns(HashDocKey(row), 0, 1, kValueSize));
        }
        ASSERT_NO_FATALS(Flush());
      }
    }
  }

  // Files holding rows of every table in kColocationIds, overlapping like WriteHashFiles(). One row
  // of the middle table is wide.
  void WriteColocatedFiles() {
    constexpr int kNumFiles = 3;
    constexpr int kRowsPerFile = 120;
    constexpr int kFileStride = 50;
    constexpr int kWideRow = 100;
    for (int file = 0; file < kNumFiles; ++file) {
      for (auto colocation_id : kColocationIds) {
        for (int row = file * kFileStride; row < file * kFileStride + kRowsPerFile; ++row) {
          ASSERT_NO_FATALS(WriteColumns(
              ColocatedDocKey(colocation_id, row), file, 1, kValueSize));
        }
      }
      if (file == 2) {
        ASSERT_NO_FATALS(WriteColumns(
            ColocatedDocKey(kColocationIds[1], kWideRow), kFirstWideColumn, kNumWideColumns,
            kWideValueSize));
      }
      ASSERT_NO_FATALS(Flush());
    }
  }

  // Returns the number of index levels of each SST file.
  Result<std::vector<uint32_t>> IndexLevels() {
    std::vector<uint32_t> result;
    rocksdb::TablePropertiesCollection props_by_file;
    RETURN_NOT_OK(rocksdb()->GetPropertiesOfAllTables(&props_by_file));
    for (const auto& [file_name, props] : props_by_file) {
      const auto& user_props = props->user_collected_properties;
      const auto it = user_props.find(rocksdb::BlockBasedTablePropertyNames::kNumIndexLevels);
      SCHECK(it != user_props.end(), NotFound, Format("No index level count in $0", file_name));
      result.push_back(DecodeFixed32(pointer_cast<const uint8_t*>(it->second.data())));
    }
    return result;
  }

  void CheckIndexLevels(size_t num_files) {
    const auto levels = ASSERT_RESULT(IndexLevels());
    ASSERT_EQ(levels.size(), num_files);
    for (auto num_levels : levels) {
      ASSERT_GE(num_levels, kMinIndexLevels) << AsString(levels);
    }
  }

  // The user keys of the SST index entries the walk in GetSampleBlocks() visits, in its order: the
  // same Seek(), step over an entry equal to the start key, and stop at the first DocKey at or past
  // `upper`.
  Result<std::vector<KeyBuffer>> WalkedEntryUserKeys(Slice lower, Slice upper) {
    auto iter = rocksdb()->NewDataBlockAwareIndexIterator(
        rocksdb::ReadOptions(), rocksdb::SkipLastEntry::kTrue);
    const auto start = TableRowsStart(lower);
    iter->Seek(start);
    if (iter->Valid() && iter->key() == start) {
      iter->Next();
    }
    std::vector<KeyBuffer> result;
    for (; iter->Valid(); iter->Next()) {
      if (!upper.empty() && TryExtractDocKey(iter->key()).compare(upper) >= 0) {
        break;
      }
      result.emplace_back(iter->key());
    }
    RETURN_NOT_OK(iter->status());
    return result;
  }

  // Checks every item against the SPLIT_INTERSECTING_BLOCKS_V3 walk in GetSampleBlocks(). The
  // reservoir only holds sample blocks, so the walk's result per entry is rebuilt from the entries
  // it visits, and the rebuild is checked against the reservoir first. Results are compared as
  // sorted lists, because the resolver numbers items file by file, not in the walk's order.
  void CheckItems(
      const DocReadContext& doc_read_context, const EncodedPartitionBounds& partition_bounds,
      CheckStats* stats_out) {
    CheckStats stats;
    // Same as GetSampleBlocks().
    Slice lower;
    Slice upper;
    if (doc_read_context.schema().is_colocated()) {
      lower = doc_read_context.table_key_prefix();
      upper = doc_read_context.upperbound();
    } else {
      lower = partition_bounds.start_key.AsSlice();
      upper = partition_bounds.end_key.AsSlice();
    }
    SCOPED_TRACE(Format(
        "lower: $0, upper: $1", lower.ToDebugHexString(), upper.ToDebugHexString()));

    QLRocksDBStorage storage("", doc_db(), partition_bounds);
    YQLStorageIf::BlocksSamplingState state{.num_blocks_processed = 0, .num_blocks_collected = 0};
    // Without position sampling, GetSampleBlocks() walks the merged SST index, which is what to
    // compare against.
    const bool by_position = FLAGS_ysql_docdb_blocks_sampling_use_position;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_use_position) = false;
    auto reservoir_result = storage.GetSampleBlocks(
        doc_read_context, DocDbBlocksSamplingMethod::SPLIT_INTERSECTING_BLOCKS_V3,
        kNumBlocksForSample, &state);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_use_position) = by_position;
    auto reservoir = ASSERT_RESULT(std::move(reservoir_result));
    ASSERT_LT(state.num_blocks_collected, kNumBlocksForSample);
    reservoir.resize(state.num_blocks_collected);

    const auto walked = ASSERT_RESULT(WalkedEntryUserKeys(lower, upper));
    const auto make_block = [](Slice block_lower, Slice block_upper) -> std::optional<SampleBlock> {
      if (block_lower == block_upper && !block_lower.empty()) {
        return std::nullopt;
      }
      return SampleBlock(KeyBuffer(block_lower), KeyBuffer(block_upper));
    };
    std::vector<std::string> expected_items;
    std::vector<std::string> expected_blocks;
    for (size_t i = 0; i != walked.size(); ++i) {
      const auto block = make_block(
          i == 0 ? lower : TryExtractDocKey(walked[i - 1].AsSlice()),
          TryExtractDocKey(walked[i].AsSlice()));
      expected_items.push_back(BlockToString(block));
      if (block) {
        expected_blocks.push_back(BlockToString(block));
      }
    }
    const auto final_block_v3 = make_block(
        walked.empty() ? lower : TryExtractDocKey(walked.back().AsSlice()), upper);
    if (final_block_v3) {
      expected_blocks.push_back(BlockToString(final_block_v3));
    }
    std::vector<std::string> reservoir_blocks;
    for (const auto& block : reservoir) {
      reservoir_blocks.push_back(BlockToString(block));
    }
    ASSERT_EQ(expected_blocks, reservoir_blocks);

    auto sst_files = ASSERT_RESULT(rocksdb()->NewSstFileIndexIterators(rocksdb::ReadOptions()));
    SampleBlockResolver resolver(*sst_files, KeyBounds(lower, upper));
    ASSERT_OK(resolver.Init());
    stats.num_items = resolver.num_items();
    ASSERT_EQ(resolver.num_items(), walked.size() + 1);
    std::vector<std::string> actual_items;
    for (uint64_t position = 0; position < resolver.num_items(); ++position) {
      const auto block = ASSERT_RESULT(resolver.Resolve(position));
      actual_items.push_back(BlockToString(block));
      if (block) {
        ++stats.num_blocks;
      } else {
        ++stats.num_dropped;
      }
    }
    // The last item is the tail block.
    ASSERT_EQ(actual_items.back(), BlockToString(final_block_v3));
    actual_items.pop_back();
    std::sort(expected_items.begin(), expected_items.end());
    std::sort(actual_items.begin(), actual_items.end());
    ASSERT_EQ(expected_items, actual_items);
    ASSERT_EQ(stats.num_blocks, reservoir.size());
    ASSERT_EQ(stats.num_items, stats.num_blocks + stats.num_dropped);
    LOG(INFO) << "lower: " << lower.ToDebugHexString() << ", upper: " << upper.ToDebugHexString()
              << ", items: " << stats.num_items << ", blocks: " << stats.num_blocks
              << ", dropped: " << stats.num_dropped;
    if (stats_out) {
      *stats_out = stats;
    }
  }

  Status InitResolver(const rocksdb::ReadOptions& read_options) {
    auto sst_files = VERIFY_RESULT(rocksdb()->NewSstFileIndexIterators(read_options));
    SampleBlockResolver resolver(*sst_files, KeyBounds::kNoBounds);
    return resolver.Init();
  }

  // The resolver's number of items for the tablet with `partition_bounds`, by default the whole
  // tablet.
  Result<uint64_t> NumItems(const EncodedPartitionBounds& partition_bounds = {}) {
    auto sst_files = VERIFY_RESULT(rocksdb()->NewSstFileIndexIterators(rocksdb::ReadOptions()));
    SampleBlockResolver resolver(
        *sst_files,
        KeyBounds(partition_bounds.start_key.AsSlice(), partition_bounds.end_key.AsSlice()));
    RETURN_NOT_OK(resolver.Init());
    return resolver.num_items();
  }

  // GetSampleBlocks() for the hash-partitioned tablet with `partition_bounds`, continuing pggate's
  // reservoir from `state`. Sets `log`, if given, to how it sampled.
  Result<YQLStorageIf::SampleBlocksReservoir> TabletSampleBlocks(
      const EncodedPartitionBounds& partition_bounds, size_t num_blocks_for_sample,
      YQLStorageIf::BlocksSamplingState* state, SampleLog* log = nullptr) {
    StringVectorSink sink;
    ScopedRegisterSink registered(&sink);
    const auto doc_read_context = DocReadContext::TEST_Create(HashSchema());
    QLRocksDBStorage storage("", doc_db(), partition_bounds);
    auto reservoir = storage.GetSampleBlocks(
        doc_read_context, DocDbBlocksSamplingMethod::SPLIT_INTERSECTING_BLOCKS_V3,
        num_blocks_for_sample, state);
    if (log) {
      *log = ParseSampleLog(sink);
    }
    return reservoir;
  }

  // GetSampleBlocks() for a tablet with no earlier ones, with its sample blocks as sorted strings.
  // Fails unless it picked sample blocks by position exactly when `by_position` is set.
  Result<std::pair<std::vector<std::string>, YQLStorageIf::BlocksSamplingState>> SampleBlocks(
      size_t num_blocks_for_sample, ByPosition by_position,
      const EncodedPartitionBounds& partition_bounds = {}, SampleLog* log = nullptr) {
    YQLStorageIf::BlocksSamplingState state{.num_blocks_processed = 0, .num_blocks_collected = 0};
    SampleLog sample_log;
    auto reservoir = VERIFY_RESULT(
        TabletSampleBlocks(partition_bounds, num_blocks_for_sample, &state, &sample_log));
    SCHECK_EQ(sample_log.picked, by_position.get(), IllegalState, "Unexpected sampling path");
    if (log) {
      *log = sample_log;
    }
    SCHECK_LE(state.num_blocks_collected, reservoir.size(), IllegalState, "Too many blocks");
    reservoir.resize(state.num_blocks_collected);
    std::vector<std::string> blocks;
    for (const auto& block : reservoir) {
      blocks.push_back(BlockToString(block));
    }
    std::sort(blocks.begin(), blocks.end());
    return std::make_pair(std::move(blocks), state);
  }

  // Every block of the tablet with `partition_bounds`, walked, as sorted strings.
  Result<std::pair<std::vector<std::string>, YQLStorageIf::BlocksSamplingState>> WalkedBlocks(
      const EncodedPartitionBounds& partition_bounds = {}) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_use_position) = false;
    auto result = SampleBlocks(kNumBlocksForSample, ByPosition::kFalse, partition_bounds);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_use_position) = true;
    return result;
  }

  void WriteFilesWithoutCounts(int num_files) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_write_cumulative_index_entry_counts) = false;
    ASSERT_OK(ReinitDBOptions(tablet_id()));
    ASSERT_NO_FATALS(WriteHashFiles(num_files));
  }

  uint64_t num_writes_ = 0;
};

TEST_F(SampleBlockResolverTest, HashPartitioned) {
  const auto doc_read_context = DocReadContext::TEST_Create(HashSchema());

  // No files: the only item is the tail block, which covers the whole tablet.
  CheckStats no_files;
  ASSERT_NO_FATALS(CheckItems(doc_read_context, EncodedPartitionBounds{}, &no_files));
  ASSERT_EQ(no_files.num_items, 1);
  ASSERT_EQ(no_files.num_blocks, 1);

  constexpr int kNumFiles = 4;
  ASSERT_NO_FATALS(WriteHashFiles(kNumFiles));
  ASSERT_NO_FATALS(CheckIndexLevels(kNumFiles));

  // Whole tablet. The wide row gives entries with equal DocKeys.
  CheckStats whole;
  ASSERT_NO_FATALS(CheckItems(doc_read_context, EncodedPartitionBounds{}, &whole));
  ASSERT_GT(whole.num_dropped, 0);

  // Split tablets: a middle one, the first and the last.
  const auto lower_key = EncodedHashPartitionKey(HashOfRow(120));
  const auto upper_key = EncodedHashPartitionKey(HashOfRow(380));
  for (const auto& bounds : {
           EncodedPartitionBounds{.start_key = lower_key, .end_key = upper_key},
           EncodedPartitionBounds{.start_key = KeyBuffer(), .end_key = upper_key},
           EncodedPartitionBounds{.start_key = lower_key, .end_key = KeyBuffer()}}) {
    CheckStats stats;
    ASSERT_NO_FATALS(CheckItems(doc_read_context, bounds, &stats));
    ASSERT_GT(stats.num_blocks, 1);
    ASSERT_LT(stats.num_items, whole.num_items);
  }

  // Bounds equal to index keys, which GetSampleBlocks() treats specially at the start, and to the
  // wide row's DocKey, inside which every entry has the same DocKey as the bound.
  const auto walked = ASSERT_RESULT(WalkedEntryUserKeys(Slice(), Slice()));
  ASSERT_GT(walked.size(), 20);
  ASSERT_NO_FATALS(CheckItems(
      doc_read_context, EncodedPartitionBounds{
          .start_key = walked[10], .end_key = walked[walked.size() - 10]},
      /* stats_out = */ nullptr));
  const KeyBuffer wide_row_key(HashDocKey(250).Encode().AsSlice());
  ASSERT_NO_FATALS(CheckItems(
      doc_read_context, EncodedPartitionBounds{.start_key = wide_row_key, .end_key = KeyBuffer()},
      /* stats_out = */ nullptr));
  ASSERT_NO_FATALS(CheckItems(
      doc_read_context, EncodedPartitionBounds{.start_key = KeyBuffer(), .end_key = wide_row_key},
      /* stats_out = */ nullptr));

  // Bounds with no SST index entry between them.
  const auto empty_lower = EncodedHashPartitionKey(narrow_cast<DocKeyHash>(HashOfRow(200) + 50));
  const auto empty_upper = EncodedHashPartitionKey(narrow_cast<DocKeyHash>(HashOfRow(200) + 60));
  CheckStats empty;
  ASSERT_NO_FATALS(CheckItems(
      doc_read_context, EncodedPartitionBounds{.start_key = empty_lower, .end_key = empty_upper},
      &empty));
  ASSERT_EQ(empty.num_items, 1);
}

// The same rows in two files give the same index keys in both, which the resolver orders by file.
TEST_F(SampleBlockResolverTest, IdenticalIndexKeys) {
  ASSERT_NO_FATALS(WriteIdenticalFiles());
  ASSERT_NO_FATALS(CheckIndexLevels(2));
  const auto walked = ASSERT_RESULT(WalkedEntryUserKeys(Slice(), Slice()));
  size_t num_identical = 0;
  for (size_t i = 1; i < walked.size(); ++i) {
    num_identical += walked[i] == walked[i - 1];
  }
  ASSERT_GT(num_identical, 0);
  CheckStats stats;
  ASSERT_NO_FATALS(CheckItems(
      DocReadContext::TEST_Create(HashSchema()), EncodedPartitionBounds{}, &stats));
  ASSERT_GE(stats.num_dropped, num_identical);
}

TEST_F(SampleBlockResolverTest, Colocated) {
  ASSERT_NO_FATALS(WriteColocatedFiles());
  ASSERT_NO_FATALS(CheckIndexLevels(3));
  // The first and last tables' bounds reach past the data at one end.
  for (auto colocation_id : kColocationIds) {
    SCOPED_TRACE(Format("colocation_id: $0", colocation_id));
    const auto doc_read_context = DocReadContext::TEST_Create(ColocatedSchema(colocation_id));
    CheckStats stats;
    ASSERT_NO_FATALS(CheckItems(doc_read_context, EncodedPartitionBounds{}, &stats));
    ASSERT_GT(stats.num_blocks, 1);
    if (colocation_id == kColocationIds[1]) {
      ASSERT_GT(stats.num_dropped, 0);
    }
  }
  // The whole tablet, across all tables.
  ASSERT_NO_FATALS(CheckItems(
      DocReadContext::TEST_Create(HashSchema()), EncodedPartitionBounds{},
      /* stats_out = */ nullptr));
}

// Every case the resolver can't handle returns NotSupported, so the caller falls back to the walk.
TEST_F(SampleBlockResolverTest, FallsBackWhenUnsupported) {
  ASSERT_NO_FATALS(WriteHashFiles(2));
  ASSERT_OK(InitResolver(rocksdb::ReadOptions()));

  // The merged SST index iterator would skip the files a filter rejects.
  class AcceptAllFilter : public rocksdb::ReadFileFilter {
   public:
    bool Filter(const rocksdb::FdWithBoundaries&) const override { return true; }
  };
  rocksdb::ReadOptions filtered_read_options;
  filtered_read_options.file_filter = std::make_shared<AcceptAllFilter>();
  auto status = InitResolver(filtered_read_options);
  ASSERT_TRUE(status.IsNotSupported()) << status;

  // The merged SST index iterator rejects this read tier too.
  rocksdb::ReadOptions cache_only_read_options;
  cache_only_read_options.read_tier = rocksdb::kBlockCacheTier;
  status = InitResolver(cache_only_read_options);
  ASSERT_TRUE(status.IsNotSupported()) << status;

  // Files without counts, next to files with them. A single-level index needs no counts, so these
  // files need more than one index level.
  ASSERT_NO_FATALS(WriteFilesWithoutCounts(2));
  ASSERT_NO_FATALS(CheckIndexLevels(4));
  status = InitResolver(rocksdb::ReadOptions());
  ASSERT_TRUE(status.IsNotSupported()) << status;

  // Index blocks with restart interval above 1 get no counts, even with the flag on.
  ASSERT_OK(DestroyRocksDB());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_write_cumulative_index_entry_counts) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_index_block_restart_interval) = 2;
  ASSERT_OK(ReinitDBOptions(tablet_id()));
  ASSERT_OK(OpenRocksDB());
  ASSERT_NO_FATALS(WriteHashFiles(2));
  ASSERT_NO_FATALS(CheckIndexLevels(2));
  status = InitResolver(rocksdb::ReadOptions());
  ASSERT_TRUE(status.IsNotSupported()) << status;
}

// A data block count in the table properties that doesn't match its SST index is Corruption.
TEST_F(SampleBlockResolverTest, NumDataBlocksMismatch) {
  ASSERT_NO_FATALS(WriteHashFiles(2));
  for (int delta : {-1, 1}) {
    SCOPED_TRACE(Format("delta: $0", delta));
    auto sst_files = ASSERT_RESULT(rocksdb()->NewSstFileIndexIterators(rocksdb::ReadOptions()));
    ASSERT_FALSE(sst_files->files.empty());
    sst_files->files[0].num_data_blocks += delta;
    SampleBlockResolver resolver(*sst_files, KeyBounds::kNoBounds);
    const auto status = resolver.Init();
    ASSERT_TRUE(status.IsCorruption()) << status;
  }
}

// Picking sample blocks by position gives a subset of the walk's sample blocks, or all of them when
// the sample is as large as the tablet. An SST file with a multi-level index and no counts makes
// GetSampleBlocks() walk the merged SST index.
TEST_F(SampleBlockResolverTest, GetSampleBlocksByPosition) {
  ASSERT_NO_FATALS(WriteHashFiles(4));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_use_position) = false;
  const auto [walk, walk_state] =
      ASSERT_RESULT(SampleBlocks(kNumBlocksForSample, ByPosition::kFalse));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_use_position) = true;

  const auto [all, all_state] =
      ASSERT_RESULT(SampleBlocks(kNumBlocksForSample, ByPosition::kTrue));
  ASSERT_EQ(all, walk);
  ASSERT_EQ(all_state.num_blocks_collected, walk_state.num_blocks_collected);
  ASSERT_EQ(all_state.num_blocks_processed, walk_state.num_blocks_processed);

  // About a sixth of these items are dropped: a pool twice the sample's size always fills it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_extra_picks_percent) = 100;
  constexpr size_t kNumBlocks = 20;
  ASSERT_GT(walk.size(), kNumBlocks);
  const auto [some, some_state] = ASSERT_RESULT(SampleBlocks(kNumBlocks, ByPosition::kTrue));
  ASSERT_EQ(some.size(), kNumBlocks);
  ASSERT_EQ(std::adjacent_find(some.begin(), some.end()), some.end());
  ASSERT_TRUE(std::includes(walk.begin(), walk.end(), some.begin(), some.end()));
  ASSERT_EQ(some_state.num_blocks_collected, some.size());
  ASSERT_GE(some_state.num_blocks_processed, some.size());

  // Continuing pggate's reservoir after earlier tablets: free slots fill first, until none is left,
  // the rest replace earlier sample blocks, and the counts add to the earlier ones.
  for (const auto& earlier : {
           YQLStorageIf::BlocksSamplingState{.num_blocks_processed = 5, .num_blocks_collected = 5},
           YQLStorageIf::BlocksSamplingState{
               .num_blocks_processed = 1000, .num_blocks_collected = kNumBlocks}}) {
    SCOPED_TRACE(earlier.ToString());
    auto state = earlier;
    SampleLog log;
    const auto reservoir = ASSERT_RESULT(
        TabletSampleBlocks(EncodedPartitionBounds{}, kNumBlocks, &state, &log));
    ASSERT_TRUE(log.picked);
    ASSERT_EQ(reservoir.size(), kNumBlocks);
    ASSERT_EQ(state.num_blocks_collected, kNumBlocks);
    ASSERT_GT(state.num_blocks_processed, earlier.num_blocks_processed);
    for (size_t slot = 0; slot != reservoir.size(); ++slot) {
      const auto& block = reservoir[slot];
      const auto is_empty = block.first.empty() && block.second.empty();
      if (slot < earlier.num_blocks_collected) {
        // Earlier tablets' sample blocks, or this tablet's replacements of them.
        ASSERT_TRUE(is_empty || std::binary_search(walk.begin(), walk.end(), BlockToString(block)));
      } else {
        // Free slots: filled in order, up to the new count.
        ASSERT_EQ(is_empty, slot >= state.num_blocks_collected) << "slot: " << slot;
        if (!is_empty) {
          ASSERT_TRUE(std::binary_search(walk.begin(), walk.end(), BlockToString(block)));
        }
      }
    }
  }

  ASSERT_NO_FATALS(WriteFilesWithoutCounts(1));
  ASSERT_NO_FATALS(CheckIndexLevels(5));
  const auto [fallback, fallback_state] =
      ASSERT_RESULT(SampleBlocks(kNumBlocksForSample, ByPosition::kFalse));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_use_position) = false;
  const auto [walk_without_counts, walk_without_counts_state] =
      ASSERT_RESULT(SampleBlocks(kNumBlocksForSample, ByPosition::kFalse));
  ASSERT_EQ(fallback, walk_without_counts);
  ASSERT_EQ(fallback_state.num_blocks_processed, walk_without_counts_state.num_blocks_processed);
}

// About half the positions of identical files are dropped, yet a large enough pool fills the
// reservoir without walking, and a pool holding every position keeps every block.
TEST_F(SampleBlockResolverTest, FillsReservoirDespiteDroppedPositions) {
  ASSERT_NO_FATALS(WriteIdenticalFiles());
  const auto [walk, walk_state] = ASSERT_RESULT(WalkedBlocks());
  const auto num_items = ASSERT_RESULT(NumItems());
  ASSERT_GT(num_items, walk.size() * 3 / 2);

  // A pool five times the sample's size expects about two and a half times its blocks, and doesn't
  // hold every position.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_extra_picks_percent) = 400;
  const auto num_blocks_for_sample = walk.size() / 3;
  ASSERT_LT(num_blocks_for_sample * 5, num_items);
  // Fixed, so the check can't flake, although the tolerance is wide enough for any seed.
  ThreadLocalRandom().seed(42);
  // pggate scales its row estimate by num_blocks_processed. Here it is estimated from the share of
  // resolved positions that own a block, so average it over runs.
  constexpr int kNumRuns = 20;
  double mean_num_blocks_processed = 0;
  for (int run = 0; run != kNumRuns; ++run) {
    const auto [some, some_state] =
        ASSERT_RESULT(SampleBlocks(num_blocks_for_sample, ByPosition::kTrue));
    ASSERT_EQ(some.size(), num_blocks_for_sample);
    ASSERT_EQ(std::adjacent_find(some.begin(), some.end()), some.end());
    ASSERT_TRUE(std::includes(walk.begin(), walk.end(), some.begin(), some.end()));
    mean_num_blocks_processed += 1.0 * some_state.num_blocks_processed / kNumRuns;
  }
  LOG(INFO) << "Mean num_blocks_processed: " << mean_num_blocks_processed
            << ", walk: " << walk_state.num_blocks_processed;
  // A run's estimate has a standard deviation of about 10%, so the mean's is about 2%.
  ASSERT_NEAR(
      mean_num_blocks_processed, walk_state.num_blocks_processed,
      0.1 * walk_state.num_blocks_processed);

  // Fewer slots than items, but a pool twice the sample's size holds them all.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_extra_picks_percent) = 100;
  const auto num_all_blocks_for_sample = (walk.size() + num_items) / 2;
  ASSERT_LT(num_all_blocks_for_sample, num_items);
  const auto [all, all_state] =
      ASSERT_RESULT(SampleBlocks(num_all_blocks_for_sample, ByPosition::kTrue));
  ASSERT_EQ(all, walk);
  ASSERT_EQ(all_state.num_blocks_processed, walk_state.num_blocks_processed);
}

// A tablet that no pool value lands in still counts only the sample blocks the walk would see, not
// every position: about half the positions of identical files own no block.
TEST_F(SampleBlockResolverTest, CountsBlocksWithoutPoolInTablet) {
  ASSERT_NO_FATALS(WriteIdenticalFiles());
  const auto [walk, walk_state] = ASSERT_RESULT(WalkedBlocks());
  const auto num_items = ASSERT_RESULT(NumItems());
  ASSERT_GT(num_items, walk.size() * 3 / 2);

  // So many earlier blocks that no pool value lands in this tablet, and a full reservoir.
  constexpr size_t kNumBlocks = 20;
  const YQLStorageIf::BlocksSamplingState earlier{
      .num_blocks_processed = 1'000'000'000'000, .num_blocks_collected = kNumBlocks};
  // Fixed, so the check can't flake, although the tolerance is wide enough for any seed.
  ThreadLocalRandom().seed(42);
  constexpr int kNumRuns = 500;
  double mean_num_blocks = 0;
  for (int run = 0; run != kNumRuns; ++run) {
    auto state = earlier;
    SampleLog log;
    const auto reservoir = ASSERT_RESULT(TabletSampleBlocks({}, kNumBlocks, &state, &log));
    ASSERT_TRUE(log.picked);
    ASSERT_TRUE(FilledSlots(reservoir).empty());
    ASSERT_EQ(state.num_blocks_collected, kNumBlocks);
    mean_num_blocks +=
        1.0 * (state.num_blocks_processed - earlier.num_blocks_processed) / kNumRuns;
  }
  LOG(INFO) << "Mean blocks counted: " << mean_num_blocks
            << ", walk: " << walk_state.num_blocks_processed << ", items: " << num_items;
  // A run resolves one position, as the pool puts almost none in this tablet, so its count is all
  // the items or none. The mean over the runs has a standard deviation of about 4%.
  ASSERT_NEAR(
      mean_num_blocks, walk_state.num_blocks_processed, 0.12 * walk_state.num_blocks_processed);
}

// A pool that runs out walks this tablet, whether pggate's reservoir has free slots or is full, but
// the next tablet still picks by position.
TEST_F(SampleBlockResolverTest, WalksWhenPoolRunsOut) {
  ASSERT_NO_FATALS(WriteTwoTablets(/* dropping = */ 0));
  const auto split_key = EncodedHashPartitionKey(HashOfRow(kSplitRow));
  const EncodedPartitionBounds first_bounds{.start_key = KeyBuffer(), .end_key = split_key};
  const EncodedPartitionBounds second_bounds{.start_key = split_key, .end_key = KeyBuffer()};
  const auto [first_walk, first_walk_state] = ASSERT_RESULT(WalkedBlocks(first_bounds));
  const auto num_first_items = ASSERT_RESULT(NumItems(first_bounds));
  // Fixed, so the full reservoir's pool below can't fill by luck.
  ThreadLocalRandom().seed(42);

  // More slots than the first tablet has blocks, with a pool that doesn't hold all its positions.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_extra_picks_percent) = 50;
  const auto num_blocks_for_sample = first_walk.size() + 10;
  ASSERT_LT(num_blocks_for_sample * 3 / 2 + 1, num_first_items);
  SampleLog log;
  auto [first, state] = ASSERT_RESULT(
      SampleBlocks(num_blocks_for_sample, ByPosition::kFalse, first_bounds, &log));
  ASSERT_TRUE(log.pool_ran_out);
  ASSERT_EQ(first, first_walk);
  ASSERT_EQ(state.num_blocks_processed, first_walk_state.num_blocks_processed);

  // The next tablet still picks by position, and fills the free slots.
  auto reservoir =
      ASSERT_RESULT(TabletSampleBlocks(second_bounds, num_blocks_for_sample, &state, &log));
  ASSERT_TRUE(log.picked);
  ASSERT_EQ(state.num_blocks_collected, num_blocks_for_sample);

  // The first tablet again, now with a full reservoir and no margin.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_extra_picks_percent) = 0;
  const auto full = state;
  reservoir = ASSERT_RESULT(TabletSampleBlocks(first_bounds, num_blocks_for_sample, &state, &log));
  ASSERT_TRUE(log.pool_ran_out);
  ASSERT_EQ(state.num_blocks_collected, num_blocks_for_sample);
  ASSERT_EQ(
      state.num_blocks_processed,
      full.num_blocks_processed + first_walk_state.num_blocks_processed);
  const auto replaced = FilledSlots(reservoir);
  ASSERT_GT(replaced.size(), 0);
  ASSERT_EQ(std::adjacent_find(replaced.begin(), replaced.end()), replaced.end());
  ASSERT_TRUE(
      std::includes(first_walk.begin(), first_walk.end(), replaced.begin(), replaced.end()));
}

// A tablet with fewer SST index entries per position in its pool, margin included, than
// ysql_docdb_blocks_sampling_min_sst_index_entries_per_pick is walked instead.
TEST_F(SampleBlockResolverTest, WalksWhenCheaper) {
  ASSERT_NO_FATALS(WriteHashFiles(4));
  const auto [walk, walk_state] = ASSERT_RESULT(WalkedBlocks());
  const auto num_items = ASSERT_RESULT(NumItems());

  // With no earlier tablets, 20 slots and a margin of 100% give a pool of 40, all in the tablet.
  constexpr size_t kNumBlocks = 20;
  ASSERT_GT(walk.size(), kNumBlocks);
  ASSERT_GT(num_items, 150);
  const auto max_items_per_pick = narrow_cast<uint32_t>(num_items / 40);
  // The largest setting that picks, then the next, then the same with a pool of 60.
  for (const auto& [min_items_per_pick, extra_picks_percent, expect_walk] : {
           std::tuple(max_items_per_pick, 100U, false),
           std::tuple(max_items_per_pick + 1, 100U, true),
           std::tuple(max_items_per_pick, 200U, true)}) {
    SCOPED_TRACE(Format(
        "min_items_per_pick: $0, extra_picks_percent: $1", min_items_per_pick,
        extra_picks_percent));
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_min_sst_index_entries_per_pick) =
        min_items_per_pick;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_extra_picks_percent) =
        extra_picks_percent;
    SampleLog log;
    const auto [some, some_state] =
        ASSERT_RESULT(SampleBlocks(kNumBlocks, ByPosition(!expect_walk), {}, &log));
    ASSERT_EQ(log.walk_is_cheaper, expect_walk);
    ASSERT_EQ(some.size(), kNumBlocks);
    ASSERT_TRUE(std::includes(walk.begin(), walk.end(), some.begin(), some.end()));
    if (expect_walk) {
      ASSERT_EQ(some_state.num_blocks_processed, walk_state.num_blocks_processed);
    }
  }
}

// A tablet's share of the sample follows its blocks, not its positions: the second tablet drops
// about half its positions, so it should get about half the slots, not about two thirds.
TEST_F(SampleBlockResolverTest, TabletShareFollowsBlocks) {
  ASSERT_NO_FATALS(WriteTwoTablets(/* dropping = */ 1));
  const auto split_key = EncodedHashPartitionKey(HashOfRow(kSplitRow));
  const EncodedPartitionBounds first_bounds{.start_key = KeyBuffer(), .end_key = split_key};
  const EncodedPartitionBounds second_bounds{.start_key = split_key, .end_key = KeyBuffer()};
  const auto num_first_blocks = ASSERT_RESULT(WalkedBlocks(first_bounds)).first.size();
  const double num_second_blocks = ASSERT_RESULT(WalkedBlocks(second_bounds)).first.size();
  const double num_second_items = ASSERT_RESULT(NumItems(second_bounds));
  constexpr size_t kNumBlocks = 20;
  ASSERT_GT(num_first_blocks, kNumBlocks);
  ASSERT_GT(num_second_items, num_second_blocks * 3 / 2);

  // A pool four times the sample's size, so dropped positions never make it run out.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_docdb_blocks_sampling_extra_picks_percent) = 300;
  // Fixed, so the check can't flake, although the tolerance is wide enough for any seed.
  ThreadLocalRandom().seed(42);
  // Means over the runs of the second tablet's share, of the uniform share given the count the
  // first tablet left, and of the share by positions.
  constexpr int kNumRuns = 100;
  double share = 0;
  double expected = 0;
  double by_positions = 0;
  for (int run = 0; run != kNumRuns; ++run) {
    YQLStorageIf::BlocksSamplingState state{.num_blocks_processed = 0, .num_blocks_collected = 0};
    ASSERT_OK(TabletSampleBlocks(first_bounds, kNumBlocks, &state));
    ASSERT_EQ(state.num_blocks_collected, kNumBlocks);
    const double num_earlier_blocks = state.num_blocks_processed;
    SampleLog log;
    const auto reservoir =
        ASSERT_RESULT(TabletSampleBlocks(second_bounds, kNumBlocks, &state, &log));
    ASSERT_TRUE(log.picked);
    share += 1.0 * FilledSlots(reservoir).size() / kNumBlocks / kNumRuns;
    expected += num_second_blocks / (num_earlier_blocks + num_second_blocks) / kNumRuns;
    by_positions += num_second_items / (num_earlier_blocks + num_second_items) / kNumRuns;
  }
  LOG(INFO) << "Second tablet's mean share: " << share << ", expected: " << expected
            << ", by positions: " << by_positions;
  // The test tells the two apart.
  ASSERT_GT(by_positions, expected + 0.1);
  // A run's share has a standard deviation of about 0.1, so the mean's is about 0.01.
  ASSERT_NEAR(share, expected, 0.04);
}

} // namespace yb::docdb
