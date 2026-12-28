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

#include <optional>
#include <string>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "yb/docdb/bounded_rocksdb_iterator.h"
#include "yb/docdb/docdb_rocksdb_util.h"
#include "yb/docdb/key_bounds.h"

#include "yb/dockv/doc_key.h"

#include "yb/rocksdb/cache.h"
#include "yb/rocksdb/db.h"
#include "yb/rocksdb/filter_policy.h"
#include "yb/rocksdb/options.h"
#include "yb/rocksdb/statistics.h"

#include "yb/tablet/tablet_options.h"

#include "yb/util/result.h"
#include "yb/util/size_literals.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"

using namespace yb::size_literals;

namespace yb::docdb {

// Tests for BoundedRocksDbIterator, which wraps a RocksDB iterator and restricts the visible
// key range to [key_bounds.lower, key_bounds.upper) (inclusive lower, exclusive upper).
//
// These tests focus on SeekToLast(), which only matters when an upper bound is set, i.e. the 2nd
// post-split tablet bounded above by key_bounds.upper (e.g. during a reverse scan). Because the
// upper bound is exclusive, SeekToLast() must seek to the upper bound and step back to the
// previous key (and fall back to the real last key when the seek finds nothing).
//
// BoundedRocksDbIterator only ever compares keys as raw bytes (via Slice::compare / KeyBounds),
// so the tests run against a plain RocksDB using the default bytewise comparator and write plain
// (non-DocDB-encoded) keys. This keeps the focus on the bound handling itself, independent of any
// DocDB key encoding.
class BoundedRocksDbIteratorTest : public YBTest {
 protected:
  void SetUp() override {
    YBTest::SetUp();
    rocksdb::Options options;
    options.create_if_missing = true;
    rocksdb::DB* db = nullptr;
    ASSERT_OK(rocksdb::DB::Open(options, GetTestPath("rocksdb"), &db));
    db_.reset(db);
  }

  void TearDown() override {
    db_.reset();
    YBTest::TearDown();
  }

  void PutKey(const std::string& key) {
    ASSERT_OK(db_->Put(rocksdb::WriteOptions(), key, key + "_value"));
  }

  void PopulateKeys() {
    for (const auto& key : kKeys) {
      ASSERT_NO_FATALS(PutKey(key));
    }
  }

  // Returns the key that SeekToLast() lands on, or std::nullopt if the iterator is not valid.
  Result<std::optional<std::string>> SeekToLastKey(const KeyBounds& bounds) {
    rocksdb::ReadOptions read_opts;
    read_opts.query_id = rocksdb::kDefaultQueryId;
    BoundedRocksDbIterator it(db_.get(), read_opts, &bounds);
    const auto& entry = it.SeekToLast();
    if (!VERIFY_RESULT(it.CheckedValid())) {
      return std::nullopt;
    }
    return entry.key.ToBuffer();
  }

  static KeyBounds MakeBounds(const std::string& lower, const std::string& upper) {
    return KeyBounds(Slice(lower), Slice(upper));
  }

  // Keys present in the database for the populated test cases.
  const std::vector<std::string> kKeys = {"k1", "k3", "k5", "k7", "k9"};

  std::unique_ptr<rocksdb::DB> db_;
};

TEST_F(BoundedRocksDbIteratorTest, SeekToLastNoBounds) {
  ASSERT_NO_FATALS(PopulateKeys());
  // Empty lower and upper: SeekToLast should return the actual last key.
  ASSERT_EQ(ASSERT_RESULT(SeekToLastKey(KeyBounds())), "k9");
}

TEST_F(BoundedRocksDbIteratorTest, SeekToLastUpperBoundMatchesExistingKey) {
  ASSERT_NO_FATALS(PopulateKeys());
  // Upper bound is exclusive and equals an existing key: the last visible key is the one before it.
  // Regression case -- the old code seeked to the upper bound without stepping back, landing on
  // "k5", which then fails the exclusive-upper bounds check and yields no last key instead of "k3".
  ASSERT_EQ(ASSERT_RESULT(SeekToLastKey(MakeBounds(/* lower= */ "", /* upper= */ "k5"))), "k3");
}

TEST_F(BoundedRocksDbIteratorTest, SeekToLastUpperBoundBetweenKeys) {
  ASSERT_NO_FATALS(PopulateKeys());
  // Upper bound falls between two keys: Seek(upper) lands on "k7", Prev() yields "k5".
  ASSERT_EQ(ASSERT_RESULT(SeekToLastKey(MakeBounds(/* lower= */ "", /* upper= */ "k6"))), "k5");
}

TEST_F(BoundedRocksDbIteratorTest, SeekToLastUpperBoundAboveAllKeys) {
  ASSERT_NO_FATALS(PopulateKeys());
  // Upper bound is past every key: Seek(upper) finds nothing, fall back to the real last key.
  ASSERT_EQ(ASSERT_RESULT(SeekToLastKey(MakeBounds(/* lower= */ "", /* upper= */ "z"))), "k9");
}

TEST_F(BoundedRocksDbIteratorTest, SeekToLastUpperBoundBelowAllKeys) {
  ASSERT_NO_FATALS(PopulateKeys());
  // Upper bound excludes every key: Seek(upper) lands on "k1", Prev() steps before the first key.
  ASSERT_EQ(ASSERT_RESULT(SeekToLastKey(MakeBounds(/* lower= */ "", /* upper= */ "a"))),
            std::nullopt);
}

TEST_F(BoundedRocksDbIteratorTest, SeekToLastWithinLowerAndUpperBound) {
  ASSERT_NO_FATALS(PopulateKeys());
  // Both bounds set: last key in [k3, k8) is "k7".
  ASSERT_EQ(ASSERT_RESULT(SeekToLastKey(MakeBounds(/* lower= */ "k3", /* upper= */ "k8"))), "k7");
}

TEST_F(BoundedRocksDbIteratorTest, SeekToLastPrevFallsBelowLowerBound) {
  ASSERT_NO_FATALS(PopulateKeys());
  // Range [k4, k5) contains no key. Seek(upper="k5") lands on "k5", Prev() yields "k3", which is
  // below the lower bound and must be filtered out.
  ASSERT_EQ(ASSERT_RESULT(SeekToLastKey(MakeBounds(/* lower= */ "k4", /* upper= */ "k5"))),
            std::nullopt);
}

TEST_F(BoundedRocksDbIteratorTest, SeekToLastEmptyUpperBoundRespectsLowerBound) {
  ASSERT_NO_FATALS(PopulateKeys());
  // Empty upper bound takes the SeekToLast() fast path; the resulting key still satisfies the
  // lower bound, so "k9" is returned.
  ASSERT_EQ(ASSERT_RESULT(SeekToLastKey(MakeBounds(/* lower= */ "k1", /* upper= */ ""))), "k9");
}

TEST_F(BoundedRocksDbIteratorTest, SeekToLastEmptyUpperBoundLowerBoundAboveAllKeys) {
  ASSERT_NO_FATALS(PopulateKeys());
  // Empty upper bound: SeekToLast() returns "k9", but the lower bound is past every key, so it is
  // filtered out.
  ASSERT_EQ(ASSERT_RESULT(SeekToLastKey(MakeBounds(/* lower= */ "z", /* upper= */ ""))),
            std::nullopt);
}

TEST_F(BoundedRocksDbIteratorTest, SeekToLastEmptyDatabase) {
  // No keys written. SeekToLast() must report an invalid (empty) result for every bound variant.
  ASSERT_EQ(ASSERT_RESULT(SeekToLastKey(KeyBounds())), std::nullopt);
  ASSERT_EQ(ASSERT_RESULT(SeekToLastKey(MakeBounds(/* lower= */ "", /* upper= */ "k5"))),
            std::nullopt);
  ASSERT_EQ(ASSERT_RESULT(SeekToLastKey(MakeBounds(/* lower= */ "k1", /* upper= */ "k9"))),
            std::nullopt);
}

YB_STRONGLY_TYPED_BOOL(CollectFilterPolicies);

// Tests for the bloom filter checks of an iterator.
class BoundedRocksDbIteratorFilterKeyTest : public YBTest {
 protected:
  void SetUp() override {
    YBTest::SetUp();
    tablet::TabletOptions tablet_options;
    // Without a block cache the reader doesn't load fixed-size bloom filters.
    tablet_options.block_cache = rocksdb::NewLRUCache(8_MB);
    rocksdb::Options options;
    options.create_if_missing = true;
    options.table_factory = CreateRocksDBTableFactory(
        tablet_options, StorageDbType::kRegular, /* info_log= */ nullptr);
    statistics_ = rocksdb::CreateDBStatisticsForTests();
    options.statistics = statistics_;
    rocksdb::DB* db = nullptr;
    ASSERT_OK(rocksdb::DB::Open(options, GetTestPath("rocksdb"), &db));
    db_.reset(db);
    // One SST file with DocKeyV3Filter, holding row (1, 2).
    auto row = RowKey(1, 2);
    ASSERT_OK(db_->Put(rocksdb::WriteOptions(), row.AsSlice(), "value"));
    ASSERT_OK(db_->Flush(rocksdb::FlushOptions()));
  }

  void TearDown() override {
    db_.reset();
    YBTest::TearDown();
  }

  static dockv::KeyBytes RowKey(int32_t k1, int32_t k2) {
    return dockv::DocKey(dockv::KeyEntryValues{
        dockv::KeyEntryValue::Int32(k1), dockv::KeyEntryValue::Int32(k2)}).Encode();
  }

  BoundedRocksDbIterator Iterator(const BloomFilterOptions& bloom_filter) {
    return CreateRocksDBIterator(
        db_.get(), &KeyBounds::kNoBounds, bloom_filter, rocksdb::kDefaultQueryId,
        /* file_filter= */ nullptr, /* iterate_upper_bound= */ nullptr,
        rocksdb::CacheRestartBlockKeys::kFalse, statistics_.get());
  }

  uint64_t Checked() const { return statistics_->getTickerCount(rocksdb::BLOOM_FILTER_CHECKED); }

  // Seeks once with key as the variable-mode user key for bloom filter. Returns the bloom filter
  // checks it made.
  template <class Key>
  uint64_t SeekVariable(BloomFilterPolicyGroups policy_groups, const Key& key) {
    const auto checked = Checked();
    auto iter = Iterator(BloomFilterOptions::Variable(
        policy_groups, /* common_user_key_for_filter= */ UserKeyForFilter()));
    iter.UpdateFilterKey(key, Slice());
    iter.Seek(key.AsSlice());
    return Checked() - checked;
  }

  uint64_t SeekFixed(const BloomFilterOptions& options) {
    const auto checked = Checked();
    auto iter = Iterator(options);
    iter.Seek(options.common_user_key_for_filter());
    return Checked() - checked;
  }

  std::shared_ptr<rocksdb::Statistics> statistics_;
  std::unique_ptr<rocksdb::DB> db_;
};

// An empty key should not be an error.
TEST_F(BoundedRocksDbIteratorFilterKeyTest, KeysThatPass) {
  const BloomFilterPolicyGroups kHashOrFirstRange = BloomFilterPolicyGroup::kHashOrFirstRange;
  const auto kAll =
      BloomFilterPolicyGroup::kHashOrFirstRange | BloomFilterPolicyGroup::kPrefixColumns;
  const auto absent = RowKey(7, 8);
  ASSERT_GT(SeekVariable(kHashOrFirstRange, UserKeyForFilter::WholeKey(absent.AsSlice())), 0);
  ASSERT_GT(SeekVariable(kHashOrFirstRange, UserKeyForHashOrFirstRangeFilter(absent.AsSlice())), 0);
  ASSERT_GT(SeekFixed(BloomFilterOptions::Fixed(
      UserKeyForHashOrFirstRangeFilter(absent.AsSlice()))), 0);
  ASSERT_GT(SeekVariable(kAll, UserKeyForFilter::WholeKey(absent.AsSlice())), 0);
  ASSERT_GT(SeekFixed(BloomFilterOptions::Fixed(
                UserKeyForFilter::WholeKey(absent.AsSlice()), kAll)), 0);
  ASSERT_EQ(SeekVariable(kAll, UserKeyForFilter()), 0);
  ASSERT_EQ(SeekFixed(BloomFilterOptions::Fixed(UserKeyForFilter(), kAll)), 0);
}

// An iterator that checks bloom filters other than kHashOrFirstRange should not use a key that is
// only safe for kHashOrFirstRange.
TEST_F(BoundedRocksDbIteratorFilterKeyTest, HashOrFirstRangeKeyWhenCheckingAllFilters) {
  const auto kAll =
      BloomFilterPolicyGroup::kHashOrFirstRange | BloomFilterPolicyGroup::kPrefixColumns;
  const auto absent = RowKey(7, 8);
  const auto seek = [&] {
    return SeekVariable(kAll, UserKeyForHashOrFirstRangeFilter(absent.AsSlice()));
  };
#ifdef NDEBUG
  ASSERT_EQ(seek(), 0);
#else
  ASSERT_DEATH(seek(), "checks bloom filters other than kHashOrFirstRange");
#endif
}

// If the up-front key excludes an SST file, the iterator should never check or read it again.
TEST_F(BoundedRocksDbIteratorFilterKeyTest, CommonUserKey) {
  const auto kAll =
      BloomFilterPolicyGroup::kHashOrFirstRange | BloomFilterPolicyGroup::kPrefixColumns;
  const auto present = RowKey(1, 2);
  const auto absent = RowKey(7, 8);
  auto seek = [](BoundedRocksDbIterator& iter, const dockv::KeyBytes& key) {
    iter.UpdateFilterKey(UserKeyForFilter::WholeKey(key.AsSlice()), Slice());
    return iter.Seek(key.AsSlice()).Valid();
  };
  auto checked = Checked();
  {
    auto iter = Iterator(BloomFilterOptions::Variable(
        kAll, UserKeyForFilter::WholeKey(absent.AsSlice())));
    ASSERT_EQ(Checked() - checked, 1);
    // Against the contract of the up-front key, which the row (1, 2) doesn't share.
    ASSERT_FALSE(seek(iter, present));
    ASSERT_EQ(Checked() - checked, 1);
  }
  checked = Checked();
  auto iter = Iterator(BloomFilterOptions::Variable(
      kAll, UserKeyForFilter::WholeKey(present.AsSlice())));
  ASSERT_EQ(Checked() - checked, 1);
  // Otherwise the file is checked again for each later key.
  ASSERT_FALSE(seek(iter, absent));
  ASSERT_TRUE(seek(iter, present));
  ASSERT_EQ(Checked() - checked, 3);
}

// Only collected on request in variable mode, for SST files that the iterator uses.
TEST_F(BoundedRocksDbIteratorFilterKeyTest, FilterPolicies) {
  const auto kAll =
      BloomFilterPolicyGroup::kHashOrFirstRange | BloomFilterPolicyGroup::kPrefixColumns;
  const auto names = [this](BloomFilterOptions options, CollectFilterPolicies collect) {
    if (collect) {
      options.CollectFilterPolicies();
    }
    std::vector<std::string> result;
    auto iter = Iterator(options);
    for (const auto* policy : iter.filter_policies()) {
      result.push_back(policy->Name());
    }
    return result;
  };
  // Two SST files with the same filter policy.
  ASSERT_OK(db_->Put(rocksdb::WriteOptions(), RowKey(1, 3).AsSlice(), "value"));
  ASSERT_OK(db_->Flush(rocksdb::FlushOptions()));
  const auto present = RowKey(1, 2);
  const auto absent = RowKey(7, 8);
  ASSERT_EQ(names(
                BloomFilterOptions::Variable(kAll, UserKeyForFilter::WholeKey(present.AsSlice())),
                CollectFilterPolicies::kTrue),
            std::vector<std::string>{"DocKeyV3Filter"});
  ASSERT_EQ(names(
                BloomFilterOptions::Variable(kAll, UserKeyForFilter::WholeKey(present.AsSlice())),
                CollectFilterPolicies::kFalse),
            std::vector<std::string>());
  ASSERT_EQ(names(
                BloomFilterOptions::Variable(kAll, UserKeyForFilter::WholeKey(absent.AsSlice())),
                CollectFilterPolicies::kTrue),
            std::vector<std::string>());
  ASSERT_EQ(names(
                BloomFilterOptions::Fixed(UserKeyForFilter::WholeKey(present.AsSlice()), kAll),
                CollectFilterPolicies::kTrue),
            std::vector<std::string>());
}

}  // namespace yb::docdb
