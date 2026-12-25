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

// The reader should only use the bloom filter from filter_policy_name, so later releases can add
// other bloom filters to SST files.

#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "yb/rocksdb/db/dbformat.h"
#include "yb/rocksdb/filter_policy.h"
#include "yb/rocksdb/options.h"
#include "yb/rocksdb/statistics.h"
#include "yb/rocksdb/table.h"
#include "yb/rocksdb/table/block_based_table_factory.h"
#include "yb/rocksdb/table/block.h"
#include "yb/rocksdb/table/block_builder.h"
#include "yb/rocksdb/table/block_based_table_builder.h"
#include "yb/rocksdb/table/block_based_table_reader.h"
#include "yb/rocksdb/table/format.h"
#include "yb/rocksdb/table/get_context.h"
#include "yb/rocksdb/table/internal_iterator.h"
#include "yb/rocksdb/table/meta_blocks.h"
#include "yb/rocksdb/util/coding.h"
#include "yb/rocksdb/util/crc32c.h"
#include "yb/rocksdb/util/file_reader_writer.h"
#include "yb/rocksdb/util/testharness.h"
#include "yb/rocksdb/util/testutil.h"

#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/status_log.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/test_macros.h"

namespace rocksdb {

namespace {

constexpr int kNumKeys = 1000;

// Same as DocDB's policies, but can have any name.
class NamedFixedSizePolicy : public FilterPolicy {
 public:
  explicit NamedFixedSizePolicy(std::string name)
      : name_(std::move(name)),
        builtin_(NewFixedSizeFilterPolicy(
            FilterPolicy::kDefaultFixedSizeFilterBits,
            FilterPolicy::kDefaultFixedSizeFilterErrorRate, nullptr)) {}

  const char* Name() const override { return name_.c_str(); }
  void CreateFilter(const Slice* keys, int n, std::string* dst) const override {
    builtin_->CreateFilter(keys, n, dst);
  }
  bool KeyMayMatch(const Slice& key, const Slice& filter) const override {
    return builtin_->KeyMayMatch(key, filter);
  }
  FilterBitsBuilder* GetFilterBitsBuilder() const override {
    return builtin_->GetFilterBitsBuilder();
  }
  FilterBitsReader* GetFilterBitsReader(const Slice& contents) const override {
    return builtin_->GetFilterBitsReader(contents);
  }
  FilterType GetFilterType() const override { return builtin_->GetFilterType(); }
  uint64_t GroupMask() const override { return kDefaultGroupMask; }

 private:
  std::string name_;
  std::unique_ptr<const FilterPolicy> builtin_;
};

YB_STRONGLY_TYPED_BOOL(Present);

std::vector<std::string> UserKeys(Present present) {
  std::vector<std::string> result;
  for (int i = 0; i < kNumKeys; ++i) {
    result.push_back(yb::Format("$0-$1", present ? "present" : "absent", 10000 + i));
  }
  return result;
}

// Same policies as in DocDB versions that don't have DocKeyPrefixFilter.<k>. Don't add it here,
// because the tests need a name that the reader doesn't know.
BlockBasedTableOptions ReaderTableOptions() {
  BlockBasedTableOptions opts;
  opts.block_cache = NewLRUCache(8 * 1024 * 1024);
  auto current = std::make_shared<NamedFixedSizePolicy>("DocKeyV3Filter");
  opts.filter_policy = current;
  opts.supported_filter_policies = std::make_shared<BlockBasedTableOptions::FilterPoliciesMap>();
  for (const auto* name : {"DocKeyHashedComponentsFilter", "DocKeyV2Filter"}) {
    opts.supported_filter_policies->emplace(name, std::make_shared<NamedFixedSizePolicy>(name));
  }
  opts.supported_filter_policies->emplace("DocKeyV3Filter", current);
  return opts;
}

// Writes an SST file with the given bloom filter policy (nullptr = no bloom filter).
std::string WriteSst(std::shared_ptr<const FilterPolicy> writer_policy) {
  return test::WriteSst(std::move(writer_policy), UserKeys(Present::kTrue));
}

// Simulates an SST file with a second bloom filter from a later release.
std::string AddMetaIndexEntry(const std::string& contents, const std::string& extra_key) {
  auto file = test::NewStringFileReader(contents);
  Footer footer;
  CHECK_OK(ReadFooterFromFile(file.get(), contents.size(), &footer, kBlockBasedTableMagicNumber));
  BlockContents metaindex_contents;
  CHECK_OK(ReadBlockContents(
      file.get(), footer, ReadOptions(), footer.metaindex_handle(), &metaindex_contents,
      Env::Default(), /* mem_tracker= */ nullptr, /* do_uncompress= */ false));
  Block metaindex_block(std::move(metaindex_contents));
  std::unique_ptr<InternalIterator> it(metaindex_block.NewIterator(
      BytewiseComparator(), kMetaIndexBlockKeyValueEncodingFormat));
  std::map<std::string, BlockHandle> entries;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    Slice value = it->value();
    BlockHandle handle;
    CHECK_OK(handle.DecodeFrom(&value));
    entries.emplace(it->key().ToString(), handle);
  }
  CHECK_OK(it->status());
  CHECK(!entries.contains(extra_key));
  entries.emplace(extra_key, footer.index_handle());

  MetaIndexBuilder builder(/* mem_tracker= */ nullptr);
  for (const auto& [key, handle] : entries) {
    builder.Add(key, handle);
  }
  const Slice block = builder.Finish();

  std::string result = contents;
  BlockHandle new_metaindex_handle;
  new_metaindex_handle.set_offset(result.size());
  new_metaindex_handle.set_size(block.size());
  result.append(block.cdata(), block.size());
  char trailer[kBlockTrailerSize];
  trailer[0] = kNoCompression;
  CHECK_EQ(footer.checksum(), kCRC32c);
  auto crc = crc32c::Value(block.cdata(), block.size());
  crc = crc32c::Extend(crc, trailer, 1);
  EncodeFixed32(trailer + 1, crc32c::Mask(crc));
  result.append(trailer, kBlockTrailerSize);

  Footer new_footer(footer.table_magic_number(), footer.version());
  new_footer.set_checksum(footer.checksum());
  new_footer.set_index_handle(footer.index_handle());
  new_footer.set_metaindex_handle(new_metaindex_handle);
  new_footer.AppendEncodedTo(&result);
  return result;
}

struct ReadResult {
  Status open_status;
  std::string filter_policy_name;
  int found_by_get = 0;
  int absent_found_by_get = 0;
  int found_by_scan = 0;
  size_t file_filter_true_present = 0;
  size_t file_filter_true_absent = 0;
  uint64_t checked = 0;
  uint64_t useful = 0;
};

ReadResult OpenAndRead(const std::string& contents) {
  ReadResult r;
  test::OpenedSst sst(
      std::shared_ptr<TableFactory>(NewBlockBasedTableFactory(ReaderTableOptions())), contents);
  r.open_status = sst.open_status;
  LOG(INFO) << "Open status: " << r.open_status;
  if (!r.open_status.ok()) {
    return r;
  }
  r.filter_policy_name = sst.reader->GetTableProperties()->filter_policy_name;

  for (bool present : {true, false}) {
    const auto user_keys = UserKeys(Present(present));
    for (const auto& user_key : user_keys) {
      std::string value;
      GetContext get_context(BytewiseComparator(), nullptr, nullptr, nullptr,
                             GetContext::kNotFound, user_key, &value, nullptr, nullptr, nullptr);
      CHECK_OK(sst.reader->Get(
          ReadOptions(), InternalKey(user_key, 1, kTypeValue).Encode(), &get_context));
      if (get_context.State() == GetContext::kFound) {
        ++(present ? r.found_by_get : r.absent_found_by_get);
      }
    }
    // DocDB iterator path.
    (present ? r.file_filter_true_present : r.file_filter_true_absent) = sst.NumKeysKept(
        BloomFilterAwareFileFilter(/* policy_groups= */ std::numeric_limits<uint64_t>::max()),
        user_keys);
  }

  std::unique_ptr<InternalIterator> iter(sst.reader->NewIterator(ReadOptions()));
  for (iter->SeekToFirst(); iter->Valid(); iter->Next()) {
    ++r.found_by_scan;
  }
  CHECK_OK(iter->status());

  r.checked = sst.options.statistics->getTickerCount(BLOOM_FILTER_CHECKED);
  r.useful = sst.options.statistics->getTickerCount(BLOOM_FILTER_USEFUL);
  LOG(INFO) << yb::Format(
      "File filter_policy_name='$0' found_by_get=$1/$2 absent_found_by_get=$3 "
      "found_by_scan=$4 file_filter_true_present=$5 file_filter_true_absent=$6 "
      "BLOOM_FILTER_CHECKED=$7 BLOOM_FILTER_USEFUL=$8",
      r.filter_policy_name, r.found_by_get, kNumKeys, r.absent_found_by_get, r.found_by_scan,
      r.file_filter_true_present, r.file_filter_true_absent, r.checked, r.useful);
  return r;
}

}  // namespace

class UnknownFilterNameTest : public RocksDBTest {};

// Case (a): SST file written by a policy whose name the reader does not know.
TEST_F(UnknownFilterNameTest, UnknownName) {
  auto contents = WriteSst(std::make_shared<NamedFixedSizePolicy>("DocKeyPrefixFilter.3"));
  auto r = OpenAndRead(contents);
#ifndef NDEBUG
  ASSERT_FALSE(r.open_status.ok());
  ASSERT_TRUE(r.open_status.IsIllegalState()) << r.open_status;
#else
  ASSERT_OK(r.open_status);
  ASSERT_EQ(r.filter_policy_name, "DocKeyPrefixFilter.3");
  ASSERT_EQ(r.found_by_get, kNumKeys);
  ASSERT_EQ(r.found_by_scan, kNumKeys);
  ASSERT_EQ(r.file_filter_true_present, kNumKeys);
  ASSERT_EQ(r.file_filter_true_absent, kNumKeys);
  ASSERT_EQ(r.checked, 0);
  ASSERT_EQ(r.useful, 0);
#endif
}

// Case (b): SST file written with no filter policy, read with a filter policy configured.
TEST_F(UnknownFilterNameTest, NoFilterBlock) {
  auto contents = WriteSst(nullptr);
  auto r = OpenAndRead(contents);
  ASSERT_OK(r.open_status);
  ASSERT_EQ(r.filter_policy_name, "");
  ASSERT_EQ(r.found_by_get, kNumKeys);
  ASSERT_EQ(r.found_by_scan, kNumKeys);
  ASSERT_EQ(r.file_filter_true_present, kNumKeys);
  ASSERT_EQ(r.file_filter_true_absent, kNumKeys);
  ASSERT_EQ(r.checked, 0);
  ASSERT_EQ(r.useful, 0);
}

// The unknown entry points to a data index block, so the reader would not reject absent keys if it
// used this entry.
TEST_F(UnknownFilterNameTest, SecondUnknownFilterEntry) {
  auto contents = WriteSst(std::make_shared<NamedFixedSizePolicy>("DocKeyV3Filter"));
  contents = AddMetaIndexEntry(contents, "fixedsizefilter.SomeLaterFilter");
  auto r = OpenAndRead(contents);
  ASSERT_OK(r.open_status);
  ASSERT_EQ(r.filter_policy_name, "DocKeyV3Filter");
  ASSERT_EQ(r.found_by_get, kNumKeys);
  ASSERT_EQ(r.absent_found_by_get, 0);
  ASSERT_EQ(r.found_by_scan, kNumKeys);
  ASSERT_EQ(r.file_filter_true_present, kNumKeys);
  // A 1% false positive rate lets a few absent keys through.
  ASSERT_LT(r.file_filter_true_absent, kNumKeys / 10);
  ASSERT_GT(r.checked, 0);
  ASSERT_GT(r.useful, 0);
}

}  // namespace rocksdb

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
