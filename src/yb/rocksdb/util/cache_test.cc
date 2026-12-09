//  Copyright (c) 2011-present, Facebook, Inc.  All rights reserved.
//  This source code is licensed under the BSD-style license found in the
//  LICENSE file in the root directory of this source tree. An additional grant
//  of patent rights can be found in the PATENTS file in the same directory.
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
// Copyright (c) 2011 The LevelDB Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file. See the AUTHORS file for names of contributors.

#include <forward_list>
#include <string>
#include <unordered_set>
#include <vector>

#include <gtest/gtest.h>

#include "yb/rocksdb/cache.h"
#include "yb/rocksdb/db/table_cache.h"
#include "yb/rocksdb/util/coding.h"

#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/monotime.h"
#include "yb/util/string_util.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/rocksdb/util/testharness.h"
#include "yb/rocksdb/util/testutil.h"

using std::shared_ptr;

DECLARE_double(cache_single_touch_ratio);
DECLARE_bool(cache_overflow_single_touch);
DECLARE_bool(cache_overflow_multi_touch);
DECLARE_uint32(concurrent_lru_cache_evict_max_steps);
DECLARE_bool(TEST_lru_cache_use_concurrent_shard);
DECLARE_string(db_block_cache_type);

namespace rocksdb {

// Conversions between numeric keys/values and the types expected by Cache.
static std::string EncodeKey(int k) {
  std::string result;
  PutFixed32(&result, k);
  return result;
}
static int DecodeKey(const Slice& k) {
  assert(k.size() == 4);
  return DecodeFixed32(k.data());
}
static void* EncodeValue(uintptr_t v) { return reinterpret_cast<void*>(v); }
static int DecodeValue(void* v) {
  return static_cast<int>(reinterpret_cast<uintptr_t>(v));
}

class CacheTest : public RocksDBTest {
 public:
  static CacheTest* current_;

  static void Deleter(const Slice& key, void* v) {
    current_->deleted_keys_.push_back(DecodeKey(key));
    current_->deleted_values_.push_back(DecodeValue(v));
  }

  static const int kCacheSize = 1000;
  static const int kNumShardBits = 4;

  static const int kCacheSize2 = 100;
  static const int kNumShardBits2 = 2;

  static const QueryId kTestQueryId = 1;

  std::vector<int> deleted_keys_;
  std::vector<int> deleted_values_;
  shared_ptr<Cache> cache_;
  shared_ptr<Cache> cache2_;

  CacheTest() :
      cache_(NewLRUCache(kCacheSize, kNumShardBits)),
      cache2_(NewLRUCache(kCacheSize2, kNumShardBits2)) {
    current_ = this;
  }

  ~CacheTest() {
  }

  int Lookup(shared_ptr<Cache> cache, int key, QueryId query_id = kTestQueryId) {
    Cache::Handle* handle = cache->Lookup(EncodeKey(key), query_id);
    const int r = (handle == nullptr) ? -1 : DecodeValue(cache->Value(handle));
    if (handle != nullptr) {
      cache->Release(handle);
    }
    return r;
  }

  bool LookupAndCheckInMultiTouch(shared_ptr<Cache> cache, int key,
                                  int expected_value,
                                  QueryId query_id = kTestQueryId) {
    Cache::Handle* handle = cache->Lookup(EncodeKey(key), query_id);
    if (handle != nullptr) {
      const int r = DecodeValue(cache->Value(handle));
      SubCacheType subcache_type = cache->GetSubCacheType(handle);
      cache->Release(handle);
      return (subcache_type == MULTI_TOUCH && r == expected_value);
    } else {
      return false;
    }
  }

  Status Insert(shared_ptr<Cache> cache, int key, int value, int charge = 1,
                QueryId query_id = kTestQueryId) {
    return cache->Insert(EncodeKey(key), query_id, EncodeValue(value), charge,
                         &CacheTest::Deleter);
  }

  void Erase(shared_ptr<Cache> cache, int key) {
    cache->Erase(EncodeKey(key));
  }


  int Lookup(int key, QueryId query_id = kTestQueryId) {
    return Lookup(cache_, key, query_id);
  }

  bool LookupAndCheckInMultiTouch(int key, int expected_value, QueryId query_id = kTestQueryId) {
    return LookupAndCheckInMultiTouch(cache_, key, expected_value, query_id);
  }

  Status Insert(int key, int value, int charge = 1, QueryId query_id = kTestQueryId) {
    return Insert(cache_, key, value, charge, query_id);
  }

  void Erase(int key) {
    Erase(cache_, key);
  }

  int Lookup2(int key) {
    return Lookup(cache2_, key);
  }

  Status Insert2(int key, int value, int charge = 1) {
    return Insert(cache2_, key, value, charge);
  }

  void Erase2(int key) {
    Erase(cache2_, key);
  }
};
CacheTest* CacheTest::current_;

namespace {
void dumbDeleter(const Slice& key, void* value) { }
}  // namespace

TEST_F(CacheTest, UsageTest) {
  // cache is shared_ptr and will be automatically cleaned up.
  const uint64_t kCapacity = 100000;
  auto cache = NewLRUCache(kCapacity, 8);

  size_t usage = 0;
  char value[10] = "abcdef";
  // make sure everything will be cached
  for (int i = 1; i < 100; ++i) {
    std::string key(i, 'a');
    auto kv_size = key.size() + 5;
    ASSERT_OK(cache->Insert(key, kTestQueryId, reinterpret_cast<void*>(value),
                            kv_size, dumbDeleter));
    usage += kv_size;
    ASSERT_EQ(usage, cache->GetUsage());
  }

  // make sure the cache will be overloaded
  for (uint64_t i = 1; i < kCapacity; ++i) {
    auto key = ToString(i);
    ASSERT_OK(cache->Insert(
        key, kTestQueryId, reinterpret_cast<void*>(value), key.size() + 5, dumbDeleter));
  }

  // the usage should be close to the capacity
  ASSERT_GT(kCapacity, cache->GetUsage());
  ASSERT_LT(kCapacity * 0.95, cache->GetUsage());
}

TEST_F(CacheTest, PinnedUsageTest) {
  // cache is shared_ptr and will be automatically cleaned up.
  const uint64_t kCapacity = 100000;
  auto cache = NewLRUCache(kCapacity / FLAGS_cache_single_touch_ratio, 8);

  size_t pinned_usage = 0;
  char value[10] = "abcdef";

  std::forward_list<Cache::Handle*> unreleased_handles;

  // Add entries. Unpin some of them after insertion. Then, pin some of them
  // again. Check GetPinnedUsage().
  for (int i = 1; i < 100; ++i) {
    std::string key(i, 'a');
    auto kv_size = key.size() + 5;
    Cache::Handle* handle;
    ASSERT_OK(cache->Insert(
        key, kTestQueryId, reinterpret_cast<void*>(value), kv_size, dumbDeleter, &handle));
    pinned_usage += kv_size;
    ASSERT_EQ(pinned_usage, cache->GetPinnedUsage());
    if (i % 2 == 0) {
      cache->Release(handle);
      pinned_usage -= kv_size;
      ASSERT_EQ(pinned_usage, cache->GetPinnedUsage());
    } else {
      unreleased_handles.push_front(handle);
    }
    if (i % 3 == 0) {
      unreleased_handles.push_front(cache->Lookup(key, kTestQueryId));
      // If i % 2 == 0, then the entry was unpinned before Lookup, so pinned
      // usage increased
      if (i % 2 == 0) {
        pinned_usage += kv_size;
      }
      ASSERT_EQ(pinned_usage, cache->GetPinnedUsage());
    }
  }

  // check that overloading the cache does not change the pinned usage
  for (uint64_t i = 1; i < 2 * kCapacity; ++i) {
    auto key = ToString(i);
    ASSERT_OK(cache->Insert(
        key, kTestQueryId, reinterpret_cast<void*>(value), key.size() + 5, dumbDeleter));
  }
  ASSERT_EQ(pinned_usage, cache->GetPinnedUsage());

  // release handles for pinned entries to prevent memory leaks
  for (auto handle : unreleased_handles) {
    cache->Release(handle);
  }
}

TEST_F(CacheTest, HitAndMiss) {
  ASSERT_EQ(-1, Lookup(100));

  ASSERT_OK(Insert(100, 101));
  ASSERT_EQ(101, Lookup(100));
  ASSERT_EQ(-1,  Lookup(200));
  ASSERT_EQ(-1,  Lookup(300));

  ASSERT_OK(Insert(200, 201));
  ASSERT_EQ(101, Lookup(100));
  ASSERT_EQ(201, Lookup(200));
  ASSERT_EQ(-1,  Lookup(300));

  ASSERT_OK(Insert(100, 102));
  ASSERT_EQ(102, Lookup(100));
  ASSERT_EQ(201, Lookup(200));
  ASSERT_EQ(-1,  Lookup(300));

  ASSERT_EQ(1U, deleted_keys_.size());
  ASSERT_EQ(100, deleted_keys_[0]);
  ASSERT_EQ(101, deleted_values_[0]);
}


TEST_F(CacheTest, Erase) {
  Erase(200);
  ASSERT_EQ(0U, deleted_keys_.size());

  ASSERT_OK(Insert(100, 101));
  ASSERT_OK(Insert(200, 201));
  Erase(100);
  ASSERT_EQ(-1,  Lookup(100));
  ASSERT_EQ(201, Lookup(200));
  ASSERT_EQ(1U, deleted_keys_.size());
  ASSERT_EQ(100, deleted_keys_[0]);
  ASSERT_EQ(101, deleted_values_[0]);

  Erase(100);
  ASSERT_EQ(-1,  Lookup(100));
  ASSERT_EQ(201, Lookup(200));
  ASSERT_EQ(1U, deleted_keys_.size());
}

TEST_F(CacheTest, EntriesArePinned) {
  ASSERT_OK(Insert(100, 101));
  Cache::Handle* h1 = cache_->Lookup(EncodeKey(100), kTestQueryId);
  ASSERT_EQ(101, DecodeValue(cache_->Value(h1)));
  ASSERT_EQ(1U, cache_->GetUsage());

  ASSERT_OK(Insert(100, 102));
  Cache::Handle* h2 = cache_->Lookup(EncodeKey(100), kTestQueryId);
  ASSERT_EQ(102, DecodeValue(cache_->Value(h2)));
  ASSERT_EQ(0U, deleted_keys_.size());
  ASSERT_EQ(2U, cache_->GetUsage());

  cache_->Release(h1);
  ASSERT_EQ(1U, deleted_keys_.size());
  ASSERT_EQ(100, deleted_keys_[0]);
  ASSERT_EQ(101, deleted_values_[0]);
  ASSERT_EQ(1U, cache_->GetUsage());

  Erase(100);
  ASSERT_EQ(-1, Lookup(100));
  ASSERT_EQ(1U, deleted_keys_.size());
  ASSERT_EQ(1U, cache_->GetUsage());

  cache_->Release(h2);
  ASSERT_EQ(2U, deleted_keys_.size());
  ASSERT_EQ(100, deleted_keys_[1]);
  ASSERT_EQ(102, deleted_values_[1]);
  ASSERT_EQ(0U, cache_->GetUsage());
}

TEST_F(CacheTest, EvictionPolicy) {
  ASSERT_OK(Insert(100, 101));
  ASSERT_OK(Insert(200, 201));

  // Frequently used entry must be kept around
  for (int i = 0; i < kCacheSize + 100; i++) {
    ASSERT_OK(Insert(1000 + i, 2000 + i));
    ASSERT_EQ(2000 + i, Lookup(1000 + i));
    ASSERT_EQ(101, Lookup(100));
  }
  ASSERT_EQ(101, Lookup(100));
  ASSERT_EQ(-1, Lookup(200));
}

TEST_F(CacheTest, EvictionPolicyRef) {
  ASSERT_OK(Insert(100, 101));
  ASSERT_OK(Insert(101, 102));
  ASSERT_OK(Insert(102, 103));
  ASSERT_OK(Insert(103, 104));
  ASSERT_OK(Insert(200, 101));
  ASSERT_OK(Insert(201, 102));
  ASSERT_OK(Insert(202, 103));
  ASSERT_OK(Insert(203, 104));
  Cache::Handle* h201 = cache_->Lookup(EncodeKey(200), kTestQueryId);
  Cache::Handle* h202 = cache_->Lookup(EncodeKey(201), kTestQueryId);
  Cache::Handle* h203 = cache_->Lookup(EncodeKey(202), kTestQueryId);
  Cache::Handle* h204 = cache_->Lookup(EncodeKey(203), kTestQueryId);
  ASSERT_OK(Insert(300, 101));
  ASSERT_OK(Insert(301, 102));
  ASSERT_OK(Insert(302, 103));
  ASSERT_OK(Insert(303, 104));

  // Insert entries much more than Cache capacity
  for (int i = 0; i < kCacheSize + 100; i++) {
    ASSERT_OK(Insert(1000 + i, 2000 + i));
  }

  // Check whether the entries inserted in the beginning
  // are evicted. Ones without extra ref are evicted and
  // those with are not.
  ASSERT_EQ(-1, Lookup(100));
  ASSERT_EQ(-1, Lookup(101));
  ASSERT_EQ(-1, Lookup(102));
  ASSERT_EQ(-1, Lookup(103));

  ASSERT_EQ(-1, Lookup(300));
  ASSERT_EQ(-1, Lookup(301));
  ASSERT_EQ(-1, Lookup(302));
  ASSERT_EQ(-1, Lookup(303));

  ASSERT_EQ(101, Lookup(200));
  ASSERT_EQ(102, Lookup(201));
  ASSERT_EQ(103, Lookup(202));
  ASSERT_EQ(104, Lookup(203));

  // Cleaning up all the handles
  cache_->Release(h201);
  cache_->Release(h202);
  cache_->Release(h203);
  cache_->Release(h204);
}

TEST_F(CacheTest, ErasedHandleState) {
  // insert a key and get two handles
  ASSERT_OK(Insert(100, 1000));
  Cache::Handle* h1 = cache_->Lookup(EncodeKey(100), kTestQueryId);
  Cache::Handle* h2 = cache_->Lookup(EncodeKey(100), kTestQueryId);
  ASSERT_EQ(h1, h2);
  ASSERT_EQ(DecodeValue(cache_->Value(h1)), 1000);
  ASSERT_EQ(DecodeValue(cache_->Value(h2)), 1000);

  // delete the key from the cache
  Erase(100);
  // can no longer find in the cache
  ASSERT_EQ(-1, Lookup(100));

  // release one handle
  cache_->Release(h1);
  // still can't find in cache
  ASSERT_EQ(-1, Lookup(100));

  cache_->Release(h2);
}

TEST_F(CacheTest, EvictionPolicyAllSingleTouch) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 1;
  const int kCapacity = 100;
  auto cache = NewLRUCache(kCapacity, 0, true);
  Status s;
  for (int i = 0; i < kCapacity; i++) {
    ASSERT_OK(Insert(cache, i, i + 1, kTestQueryId));
  }

  // Check that all values are in the cache and are all single touch.
  for (int i = 0; i < kCapacity; i++) {
    ASSERT_EQ(i + 1, Lookup(cache, i, kTestQueryId));
    ASSERT_FALSE(LookupAndCheckInMultiTouch(cache, i, i + 1));
  }
  ASSERT_EQ(kCapacity, cache->GetUsage());

  // Returning the flag back.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
}

TEST_F(CacheTest, EvictionPolicyNoSingleTouch) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0;
  const int kCapacity = 100;
  auto cache = NewLRUCache(kCapacity , 0, true);
  Status s;
  for (int i = 0; i < kCapacity; i++) {
    ASSERT_OK(Insert(cache, i, i + 1, kTestQueryId));
  }

  // Check that all values are in the cache and are all multi touch.
  for (int i = 0; i < kCapacity; i++) {
    ASSERT_EQ(i + 1, Lookup(cache, i, kTestQueryId));
    ASSERT_TRUE(LookupAndCheckInMultiTouch(cache, i, i + 1));
  }
  ASSERT_EQ(kCapacity, cache->GetUsage());

  // Returning the flag back.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
}

TEST_F(CacheTest, MultiTouch) {
  ASSERT_EQ(-1, Lookup(100));
  ASSERT_FALSE(LookupAndCheckInMultiTouch(100, -1));

  // Use two different query ids.
  QueryId qid1 = 1000;
  QueryId qid2 = 1001;

  ASSERT_OK(Insert(100, 101, 1, qid1));
  ASSERT_FALSE(LookupAndCheckInMultiTouch(100, 101, qid1));
  ASSERT_OK(Insert(100, 101, 1, qid2));
  ASSERT_TRUE(LookupAndCheckInMultiTouch(100, 101, qid2));
}

TEST_F(CacheTest, EvictionPolicyMultiTouch) {
  QueryId qid1 = 1000;
  QueryId qid2 = 1001;
  QueryId qid3 = 1002;
  ASSERT_OK(Insert(100, 101, 1, qid1));
  ASSERT_OK(Insert(100, 101, 1, qid2));
  ASSERT_TRUE(LookupAndCheckInMultiTouch(100, 101, qid2));
  ASSERT_OK(Insert(200, 201, 1, qid3));
  ASSERT_FALSE(LookupAndCheckInMultiTouch(200, 201, qid3));

  // We are adding a single element (key: 100, value: 101) to multi touch cache.
  // Even if we overload the cache with single touch items, multi touch item should not be evicted.
  for (int i = 0; i < kCacheSize + 100; i++) {
    ASSERT_OK(Insert(1000 + i, 2000 + i));
    ASSERT_EQ(2000 + i, Lookup(1000 + i));
  }
  ASSERT_TRUE(LookupAndCheckInMultiTouch(100, 101, qid2));
  ASSERT_EQ(-1, Lookup(200));
  ASSERT_LT(kCacheSize * FLAGS_cache_single_touch_ratio, cache_->GetUsage());
}

TEST_F(CacheTest, HeavyEntries) {
  // Add a bunch of light and heavy entries and then count the combined
  // size of items still in the cache, which must be approximately the
  // same as the total capacity.
  const int kLight = 1;
  const int kHeavy = 10;
  int added = 0;
  int index = 0;
  while (added < 2*kCacheSize) {
    const int weight = (index & 1) ? kLight : kHeavy;
    ASSERT_OK(Insert(index, 1000 + index, weight));
    added += weight;
    index++;
  }

  int cached_weight = 0;
  for (int i = 0; i < index; i++) {
    const int weight = (i & 1 ? kLight : kHeavy);
    int r = Lookup(i);
    if (r >= 0) {
      cached_weight += weight;
      ASSERT_EQ(1000 + i, r);
    }
  }
  ASSERT_LE(cached_weight, kCacheSize + kCacheSize/10);
}

TEST_F(CacheTest, NewId) {
  uint64_t a = cache_->NewId();
  uint64_t b = cache_->NewId();
  ASSERT_NE(a, b);
}


class Value {
 private:
  size_t v_;
 public:
  explicit Value(size_t v) : v_(v) { }

  ~Value() { std::cout << v_ << " is destructed\n"; }
};

namespace {
void deleter(const Slice& key, void* value) {
  delete static_cast<Value *>(value);
}
}  // namespace

TEST_F(CacheTest, SetCapacity) {
  // test1: increase capacity
  // lets create a cache with capacity 10.
  std::shared_ptr<Cache> cache = NewLRUCache(10, 0);
  std::vector<Cache::Handle*> handles(16);

  // Insert 8 entries, but not releasing.
  for (size_t i = 0; i < 8; i++) {
    std::string key = ToString(i + 1);
    Status s = cache->Insert(key, kTestQueryId, new Value(i + 1), 1, &deleter, &handles[i]);
    ASSERT_TRUE(s.ok());
  }
  ASSERT_EQ(10U, cache->GetCapacity());
  ASSERT_EQ(8U, cache->GetUsage());
  cache->SetCapacity(20);
  ASSERT_EQ(20U, cache->GetCapacity());
  ASSERT_EQ(8U, cache->GetUsage());

  // test2: decrease capacity
  // insert 8 more elements to cache, then release 8,
  // then decrease capacity to 15.
  // and usage should be 15 from all singles
  for (size_t i = 8; i < 16; i++) {
    std::string key = ToString(i+1);
    Status s = cache->Insert(key, kTestQueryId, new Value(i + 1), 1, &deleter, &handles[i]);
    ASSERT_TRUE(s.ok());
  }

  ASSERT_EQ(20U, cache->GetCapacity());
  ASSERT_EQ(16U, cache->GetUsage());
  for (size_t i = 0; i < 8; i++) {
    cache->Release(handles[i]);
  }
  ASSERT_EQ(20U, cache->GetCapacity());
  ASSERT_EQ(16U, cache->GetUsage());
  cache->SetCapacity(15);
  ASSERT_EQ(15, cache->GetCapacity());
  ASSERT_EQ(15, cache->GetUsage());

  // release remaining 8 to keep valgrind happy
  for (size_t i = 8; i < 16; i++) {
    cache->Release(handles[i]);
  }
}

TEST_F(CacheTest, ConsumeSpaceReservationModes) {
  auto cache = NewLRUCache(10, 0);

  auto result = cache->ConsumeSpace(6, Cache::ReservationMode::kStrict);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.get());

  result = cache->ConsumeSpace(5, Cache::ReservationMode::kStrict);
  ASSERT_FALSE(result.ok());
  ASSERT_TRUE(result.status().IsTryAgain());

  result = cache->ConsumeSpace(4, Cache::ReservationMode::kStrict);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.get());

  cache->ReleaseSpace(10);
  result = cache->ConsumeSpace(11, Cache::ReservationMode::kAlways);
  ASSERT_TRUE(result.ok());
  ASSERT_FALSE(result.get());

  result = cache->ConsumeSpace(1, Cache::ReservationMode::kStrict);
  ASSERT_FALSE(result.ok());
  ASSERT_TRUE(result.status().IsTryAgain());

  cache->ReleaseSpace(11);
  result = cache->ConsumeSpace(10, Cache::ReservationMode::kStrict);
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.get());
  cache->ReleaseSpace(10);
}

TEST_F(CacheTest, SetStrictCapacityLimit) {
  std::shared_ptr<Cache> cache = NewLRUCache(10, 0, true);
  std::vector<Cache::Handle*> handles(2);
  Status s;

  for (size_t i = 0; i < 2; i++) {
    std::string key = ToString(i + 1);
    s = cache->Insert(key, kTestQueryId, new Value(i + 1), 1, &deleter, &handles[i]);
    ASSERT_TRUE(s.ok());
    ASSERT_NE(nullptr, handles[i]);
  }

  Cache::Handle* handle;
  std::string extra_key = "extra";
  Value* extra_value = new Value(0);

  s = cache->Insert(extra_key, kTestQueryId, extra_value, 1, &deleter, &handle);
  ASSERT_TRUE(s.IsIncomplete());
  ASSERT_EQ(nullptr, handle);
  // test insert without handle
  s = cache->Insert(extra_key, kTestQueryId, extra_value, 1, &deleter);
  ASSERT_TRUE(s.IsIncomplete());
  ASSERT_EQ(2, cache->GetUsage());

  for (size_t i = 0; i < 2; i++) {
    cache->Release(handles[i]);
  }
}

TEST_F(CacheTest, OverCapacity) {
  size_t cache_size = 50;
  size_t single_touch_cache_size = cache_size;

  // a LRUCache with n entries and one shard only
  std::shared_ptr<Cache> cache = NewLRUCache(cache_size, 0);

  std::vector<Cache::Handle*> handles(cache_size + 1);

  // Insert cache_size + 1 entries, but not releasing.
  for (size_t i = 0; i < single_touch_cache_size + 1; i++) {
    std::string key = ToString(i + 1);
    Status s = cache->Insert(key, kTestQueryId, new Value(i + 1), 1, &deleter, &handles[i]);
    ASSERT_TRUE(s.ok());
  }

  // Guess what's in the cache now?
  for (size_t i = 0; i < single_touch_cache_size + 1; i++) {
    std::string key = ToString(i + 1);
    auto h = cache->Lookup(key, kTestQueryId);
    std::cout << key << (h?" found\n":" not found\n");
    ASSERT_TRUE(h != nullptr);
    if (h) cache->Release(h);
  }

  // the cache is over capacity since nothing could be evicted
  ASSERT_EQ(single_touch_cache_size + 1U, cache->GetUsage());
  for (size_t i = 0; i < single_touch_cache_size + 1; i++) {
    cache->Release(handles[i]);
  }

  // cache is under capacity now since elements were released
  ASSERT_EQ(single_touch_cache_size, cache->GetUsage());

  // element 0 is evicted and the rest is there
  // This is consistent with the LRU policy since the element 0
  // was released first
  for (size_t i = 0; i < single_touch_cache_size + 1; i++) {
    std::string key = ToString(i + 1);
    auto h = cache->Lookup(key, kTestQueryId);
    if (h) {
      ASSERT_NE(i, 0U);
      cache->Release(h);
    } else {
      ASSERT_EQ(i, 0U);
    }
  }
}

namespace {
std::vector<std::pair<int, int>> callback_state;
void callback(void* entry, size_t charge) {
  callback_state.push_back({DecodeValue(entry), static_cast<int>(charge)});
}
};

TEST_F(CacheTest, ApplyToAllCacheEntiresTest) {
  std::vector<std::pair<int, int>> inserted;
  callback_state.clear();

  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(Insert(i, i * 2, i + 1));
    inserted.push_back({i * 2, i + 1});
  }
  cache_->ApplyToAllCacheEntries(callback, true);

  sort(inserted.begin(), inserted.end());
  sort(callback_state.begin(), callback_state.end());
  ASSERT_TRUE(inserted == callback_state);
}

void AssertCacheSizes(Cache *cache, size_t single_touch_count, size_t multi_touch_count) {
  std::vector<std::pair<size_t, size_t>> usages = cache->TEST_GetIndividualUsages();
  ASSERT_EQ(usages.size(), 1);
  ASSERT_EQ(usages[0].first, single_touch_count);
  ASSERT_EQ(usages[0].second, multi_touch_count);
}

Status InsertIntoCache(const std::shared_ptr<Cache>& cache, int key, int value,
                       int query_id = CacheTest::kTestQueryId, int charge = 1,
                       Cache::Handle **handle = nullptr) {
  return cache->Insert(ToString(key), query_id, new Value(value), charge, &deleter, handle);
}

TEST_F(CacheTest, OverFlowTest) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
  size_t cache_size = 10;
  std::shared_ptr<Cache> cache = NewLRUCache(cache_size, 0);

  // Insert single touch entries until the max.
  for (int i = 0; i <= 9; i++) {
    ASSERT_OK(InsertIntoCache(cache, i /* key */, i /* value */));
  }
  AssertCacheSizes(cache.get(), 10, 0);

  // Insert a new element and make sure that the size is still the same.
  {
    ASSERT_OK(InsertIntoCache(cache, 10 /* key */, 10 /* value */));

    // Make sure that entry '0' is not present.
    Cache::Handle* h = cache->Lookup(ToString(0), 100 /* query_id */);
    ASSERT_EQ(h, nullptr);
  }
  AssertCacheSizes(cache.get(), 10, 0);

  // Push the min number of elements to multi-touch cache.
  for (int i = 1; i <= 2; ++i) {
    Cache::Handle* h = cache->Lookup(ToString(i), 100 /* query_id */);
    cache->Release(h);
  }
  AssertCacheSizes(cache.get(), 8, 2);

  // Perform Lookups for elements in the single-touch cache to move them to multi-touch cache.
  for (int i = 3; i <= 8; ++i) {
    Cache::Handle* h = cache->Lookup(ToString(i), 100 /* query_id */);
    cache->Release(h);
  }
  AssertCacheSizes(cache.get(), 2, 8);

  // Perform more lookups. Multi-touch grows into the unused single-touch space, and the cache
  // stays full.
  {
    Cache::Handle* h = cache->Lookup(ToString(9), 100 /* query_id */);
    cache->Release(h);
    AssertCacheSizes(cache.get(), 1, 9);
  }
  {
    Cache::Handle* h = cache->Lookup(ToString(10), 100 /* query_id */);
    cache->Release(h);
    AssertCacheSizes(cache.get(), 0, 10);
  }

  // Single-touch insertions take back the single-touch share from the oldest multi-touch entries.
  ASSERT_OK(InsertIntoCache(cache, 11 /* key */, 11 /* value */));
  AssertCacheSizes(cache.get(), 1, 9);
  ASSERT_OK(InsertIntoCache(cache, 12 /* key */, 12 /* value */));
  AssertCacheSizes(cache.get(), 2, 8);
  for (int i = 1; i <= 2; ++i) {
    Cache::Handle* h = cache->Lookup(ToString(i), 100 /* query_id */);
    ASSERT_EQ(h, nullptr);
  }

  // Once multi-touch is back to its share, single-touch insertions evict single-touch entries.
  ASSERT_OK(InsertIntoCache(cache, 13 /* key */, 13 /* value */));
  AssertCacheSizes(cache.get(), 2, 8);
  {
    Cache::Handle* h = cache->Lookup(ToString(11), 100 /* query_id */);
    ASSERT_EQ(h, nullptr);
  }

  // Make sure that direct insertion into the multi-touch cache works properly.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.4;
  cache_size = 5;
  cache = NewLRUCache(cache_size, 0);

  for (int i = 1; i <= 5; ++i) {
    ASSERT_OK(InsertIntoCache(cache, i /* key */, i /* value */));
  }
  Cache::Handle *h;
  ASSERT_OK(InsertIntoCache(cache, 9 /* key */, 9 /* value */, CacheTest::kTestQueryId, 1, &h));

  // Insert elements directly into the multi-touch pool
  for (int i = 6; i <= 8; ++i) {
    ASSERT_OK(InsertIntoCache(cache, i /* key */, i /* value */, -1 /* query_id */));
  }
  cache->Release(h);
}

TEST_F(CacheTest, MultiTouchOverflow) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
  std::shared_ptr<Cache> cache = NewLRUCache(10, 0);

  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(InsertIntoCache(cache, i /* key */, i /* value */));
  }
  AssertCacheSizes(cache.get(), 10, 0);

  // Promote every entry while it is pinned. Promotions only move entries between the sub-caches,
  // so they must not evict anything.
  std::vector<Cache::Handle*> handles;
  for (int i = 0; i < 10; ++i) {
    handles.push_back(cache->Lookup(ToString(i), 100 /* query_id */));
    ASSERT_NE(handles.back(), nullptr);
  }
  AssertCacheSizes(cache.get(), 0, 10);

  // Releasing the handles keeps the entries in the cache.
  for (auto* h : handles) {
    cache->Release(h);
  }
  AssertCacheSizes(cache.get(), 0, 10);
  for (int i = 0; i < 10; ++i) {
    Cache::Handle* h = cache->Lookup(ToString(i), 100 /* query_id */);
    ASSERT_NE(h, nullptr);
    cache->Release(h);
  }

  // Shrinking the cache evicts multi-touch entries only down to the space that single-touch is not
  // using, and later single-touch insertions take back the single-touch share.
  cache->SetCapacity(5);
  AssertCacheSizes(cache.get(), 0, 5);
  ASSERT_OK(InsertIntoCache(cache, 10 /* key */, 10 /* value */));
  AssertCacheSizes(cache.get(), 1, 4);
  ASSERT_OK(InsertIntoCache(cache, 11 /* key */, 11 /* value */));
  AssertCacheSizes(cache.get(), 1, 4);
}

TEST_F(CacheTest, MultiTouchOverflowDisabled) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_overflow_multi_touch) = false;
  std::shared_ptr<Cache> cache = NewLRUCache(10, 0);

  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(InsertIntoCache(cache, i /* key */, i /* value */));
  }
  AssertCacheSizes(cache.get(), 10, 0);

  // Multi-touch stays at its share, so promotions past it evict multi-touch entries.
  for (int i = 0; i < 10; ++i) {
    Cache::Handle* h = cache->Lookup(ToString(i), 100 /* query_id */);
    ASSERT_NE(h, nullptr);
    cache->Release(h);
  }
  AssertCacheSizes(cache.get(), 0, 8);

  // Single-touch can still overflow into unused multi-touch space.
  ASSERT_OK(InsertIntoCache(cache, 10 /* key */, 10 /* value */));
  ASSERT_OK(InsertIntoCache(cache, 11 /* key */, 11 /* value */));
  AssertCacheSizes(cache.get(), 2, 8);
}

TEST_F(CacheTest, MultiTouchOverShareWithoutOverflow) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_overflow_multi_touch) = false;
  std::shared_ptr<Cache> cache = NewLRUCache(10, 0);

  // Fill the multi-touch share with pinned entries.
  std::vector<Cache::Handle*> handles;
  for (int i = 0; i < 8; ++i) {
    ASSERT_OK(InsertIntoCache(cache, i /* key */, i /* value */));
    handles.push_back(cache->Lookup(ToString(i), 100 /* query_id */));
    ASSERT_NE(handles.back(), nullptr);
  }
  AssertCacheSizes(cache.get(), 0, 8);

  // A second query loading the same block inserts it directly into multi-touch, past its share.
  ASSERT_OK(InsertIntoCache(cache, 8 /* key */, 8 /* value */));
  ASSERT_OK(InsertIntoCache(cache, 8 /* key */, 8 /* value */, 2 /* query_id */));
  ASSERT_OK(InsertIntoCache(cache, 9 /* key */, 9 /* value */));
  AssertCacheSizes(cache.get(), 1, 9);

  // Without multi-touch overflow, a single-touch insertion evicts single-touch entries only.
  ASSERT_OK(InsertIntoCache(cache, 10 /* key */, 10 /* value */));
  AssertCacheSizes(cache.get(), 1, 9);
  {
    Cache::Handle* h = cache->Lookup(ToString(9), 100 /* query_id */);
    ASSERT_EQ(h, nullptr);
  }

  // Releasing the pinned entries evicts the oldest multi-touch entry. The LRU shard keeps pinned
  // entries off its list and appends them on release, so that is 8. The concurrent shard keeps
  // them in place, so that is 0.
  for (auto* h : handles) {
    cache->Release(h);
  }
  AssertCacheSizes(cache.get(), 1, 8);
  {
    const int evicted = FLAGS_TEST_lru_cache_use_concurrent_shard ? 0 : 8;
    Cache::Handle* h = cache->Lookup(ToString(evicted), 100 /* query_id */);
    ASSERT_EQ(h, nullptr);
  }
}

TEST_F(CacheTest, SingleTouchOverflowDisabled) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.5;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_overflow_single_touch) = false;
  std::shared_ptr<Cache> cache = NewLRUCache(4, 0);

  auto promote = [&cache](int key) {
    Cache::Handle* h = cache->Lookup(ToString(key), 100 /* query_id */);
    ASSERT_NE(h, nullptr);
    cache->Release(h);
  };
  auto assert_evicted = [&cache](int key) {
    ASSERT_EQ(cache->Lookup(ToString(key), 100 /* query_id */), nullptr);
  };

  // Single-touch is capped at its share.
  for (int i = 0; i < 4; ++i) {
    ASSERT_OK(InsertIntoCache(cache, i /* key */, i /* value */));
  }
  AssertCacheSizes(cache.get(), 2, 0);

  // Multi-touch can still grow into unused single-touch space.
  promote(2);
  promote(3);
  AssertCacheSizes(cache.get(), 0, 2);
  ASSERT_OK(InsertIntoCache(cache, 4 /* key */, 4 /* value */));
  ASSERT_OK(InsertIntoCache(cache, 5 /* key */, 5 /* value */));
  AssertCacheSizes(cache.get(), 2, 2);
  promote(4);
  promote(5);
  AssertCacheSizes(cache.get(), 0, 4);

  // Single-touch insertions take back the single-touch share from the oldest multi-touch entries.
  ASSERT_OK(InsertIntoCache(cache, 6 /* key */, 6 /* value */));
  AssertCacheSizes(cache.get(), 1, 3);
  assert_evicted(2);
  ASSERT_OK(InsertIntoCache(cache, 7 /* key */, 7 /* value */));
  AssertCacheSizes(cache.get(), 2, 2);
  assert_evicted(3);

  // Once multi-touch is back to its share, single-touch insertions evict single-touch entries.
  ASSERT_OK(InsertIntoCache(cache, 8 /* key */, 8 /* value */));
  AssertCacheSizes(cache.get(), 2, 2);
  assert_evicted(6);
}

TEST_F(CacheTest, EvictNotFull) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
  std::shared_ptr<Cache> cache = NewLRUCache(10, 0);

  for (int i = 0; i < 9; ++i) {
    ASSERT_OK(InsertIntoCache(cache, i /* key */, i /* value */));
  }
  for (int i = 0; i < 4; ++i) {
    Cache::Handle* h = cache->Lookup(ToString(i), 100 /* query_id */);
    ASSERT_NE(h, nullptr);
    cache->Release(h);
  }
  AssertCacheSizes(cache.get(), 5, 4);

  // Evict releases the requested amount even though the cache has room for it, taking the oldest
  // single-touch entries first and then the oldest multi-touch entries.
  ASSERT_EQ(cache->Evict(1), 1U);
  AssertCacheSizes(cache.get(), 4, 4);
  ASSERT_EQ(cache->Evict(6), 6U);
  AssertCacheSizes(cache.get(), 0, 2);

  // Pinned entries are not evicted.
  std::vector<Cache::Handle*> handles;
  for (int i = 2; i < 4; ++i) {
    handles.push_back(cache->Lookup(ToString(i), 100 /* query_id */));
    ASSERT_NE(handles.back(), nullptr);
  }
  ASSERT_EQ(cache->Evict(5), 0U);
  for (auto* h : handles) {
    cache->Release(h);
  }
  AssertCacheSizes(cache.get(), 0, 2);
}

TEST_F(CacheTest, EvictMultiTouchOverShare) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
  std::shared_ptr<Cache> cache = NewLRUCache(10, 0);

  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(InsertIntoCache(cache, i /* key */, i /* value */));
  }
  for (int i = 0; i < 9; ++i) {
    Cache::Handle* h = cache->Lookup(ToString(i), 100 /* query_id */);
    ASSERT_NE(h, nullptr);
    cache->Release(h);
  }
  AssertCacheSizes(cache.get(), 1, 9);

  // Like Insert, Evict takes the oldest multi-touch entries above the multi-touch share first.
  ASSERT_EQ(cache->Evict(1), 1U);
  AssertCacheSizes(cache.get(), 1, 8);
  ASSERT_EQ(cache->Lookup(ToString(0), 100 /* query_id */), nullptr);

  // Then single-touch entries, then the remaining multi-touch entries.
  ASSERT_EQ(cache->Evict(2), 2U);
  AssertCacheSizes(cache.get(), 0, 7);
  ASSERT_EQ(cache->Lookup(ToString(9), 100 /* query_id */), nullptr);
  ASSERT_EQ(cache->Lookup(ToString(1), 100 /* query_id */), nullptr);
}

TEST_F(CacheTest, StrictCapacityLimitRefusedPromotion) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
  std::shared_ptr<Cache> cache = NewLRUCache(10, 0, true /* strict_capacity_limit */);

  // Fill the multi-touch share, with all entries but the last one pinned.
  std::vector<Cache::Handle*> handles;
  for (int i = 0; i < 8; ++i) {
    ASSERT_OK(InsertIntoCache(cache, i /* key */, i /* value */));
    handles.push_back(cache->Lookup(ToString(i), 100 /* query_id */));
    ASSERT_NE(handles.back(), nullptr);
  }
  cache->Release(handles.back());
  handles.pop_back();
  AssertCacheSizes(cache.get(), 0, 8);

  // The pinned multi-touch entries leave no room to promote this entry, so the promotion is
  // refused, and it does not evict the unpinned multi-touch entry.
  ASSERT_OK(InsertIntoCache(
      cache, 8 /* key */, 8 /* value */, CacheTest::kTestQueryId, 2 /* charge */));
  Cache::Handle* h = cache->Lookup(ToString(8), 100 /* query_id */);
  ASSERT_NE(h, nullptr);
  ASSERT_EQ(cache->GetSubCacheType(h), SINGLE_TOUCH);
  cache->Release(h);
  AssertCacheSizes(cache.get(), 2, 8);
  h = cache->Lookup(ToString(7), 100 /* query_id */);
  ASSERT_NE(h, nullptr);
  cache->Release(h);

  for (auto* handle : handles) {
    cache->Release(handle);
  }
}

// Runs random operations on a cache with several shards. After each one, checks that the usage
// matches the cache entries, that pinned entries stay in the cache, and that unpinned entries fit
// in the capacity.
void RunRandomOperations(bool strict_capacity_limit) {
  constexpr size_t kShards = 4;
  constexpr int kMaxCharge = 4;
  // With cache_single_touch_ratio = 0.2, a shard with this much room fits an entry of kMaxCharge
  // in both its single touch and multi touch shares.
  constexpr int kRoomForEntryInEachShare = 20;
  constexpr int kMaxShardCapacity = 48;
  // The consumed space can exceed the capacity, which leaves no room at all.
  constexpr int kMaxShardSpaceConsumed = 8;
  constexpr int kMaxHandlesLog = 5;
  constexpr int kRecentKeys = 64;
  constexpr int kStepsPerPhase = 500;
  constexpr int kSteps = 10000;

  struct HeldHandle {
    Cache::Handle* handle;
    int key;
    // Whether the entry was erased or replaced while pinned.
    bool detached;
  };

  Random rnd(test::RandomSeed());
  size_t shard_capacity = 32;
  size_t shard_space_consumed = 0;
  auto cache = NewLRUCache(
      kShards * shard_capacity, 2 /* num_shard_bits */, strict_capacity_limit);
  std::vector<HeldHandle> handles;
  // The most entries to keep pinned during the current phase.
  size_t max_handles = 0;
  int next_key = 0;
  int next_value = 1;

  auto recent_key = [&] {
    return next_key - 1 - static_cast<int>(rnd.Uniform(std::min(next_key, kRecentKeys)));
  };
  auto detach = [&handles](int key) {
    for (auto& h : handles) {
      if (h.key == key) {
        h.detached = true;
      }
    }
  };
  auto check = [&] {
    callback_state.clear();
    cache->ApplyToAllCacheEntries(callback, true /* thread_safe */);
    size_t usage = 0;
    std::unordered_set<int> values;
    for (const auto& [value, charge] : callback_state) {
      usage += charge;
      values.insert(value);
    }
    std::unordered_set<Cache::Handle*> detached;
    for (const auto& h : handles) {
      if (h.detached) {
        detached.insert(h.handle);
      } else {
        ASSERT_TRUE(values.contains(DecodeValue(cache->Value(h.handle)))) << "key: " << h.key;
      }
    }
    for (auto* handle : detached) {
      usage += cache->GetUsage(handle);
    }
    ASSERT_EQ(cache->GetUsage(), usage);

    const size_t shard_space =
        shard_capacity > shard_space_consumed ? shard_capacity - shard_space_consumed : 0;
    // An insertion keeps its entry even when there is no room for it. If both shares fit an
    // entry, unpinned usage still stays within the capacity. Otherwise each share can keep one
    // entry that does not fit.
    const size_t max_unpinned = shard_space >= kRoomForEntryInEachShare
        ? shard_space : shard_space + 2 * kMaxCharge;
    ASSERT_LE(cache->GetUsage() - cache->GetPinnedUsage(), kShards * max_unpinned);
    if (handles.empty()) {
      for (const auto& [single_touch, multi_touch] : cache->TEST_GetIndividualUsages()) {
        ASSERT_LE(single_touch + multi_touch, max_unpinned);
      }
    }
  };

  for (int step = 0; step < kSteps; ++step) {
    if (step % kStepsPerPhase == 0) {
      // Mostly a few pinned entries, so that unpinned entries fill the cache, and sometimes more
      // than a shard can hold.
      max_handles = rnd.Skewed(kMaxHandlesLog);
    }
    const auto op = rnd.Uniform(20);
    if (op < 8 || next_key == 0) {
      // Inserting a key that is already in the cache replaces its entry, and puts the new one in
      // multi touch if the query id differs.
      const int key = next_key > 0 && rnd.OneIn(4) ? recent_key() : next_key++;
      const QueryId query_id = rnd.OneIn(8) ? kInMultiTouchId : 1 + rnd.Uniform(2);
      Cache::Handle* handle = nullptr;
      const bool pin = handles.size() < max_handles && rnd.OneIn(2);
      auto s = cache->Insert(
          EncodeKey(key), query_id, EncodeValue(next_value++), 1 + rnd.Uniform(kMaxCharge),
          &dumbDeleter, pin ? &handle : nullptr);
      if (s.ok()) {
        detach(key);
        if (handle != nullptr) {
          handles.push_back({handle, key, false /* detached */});
        }
      } else {
        ASSERT_TRUE(strict_capacity_limit && s.IsIncomplete()) << s;
      }
    } else if (op < 14) {
      const int key = recent_key();
      Cache::Handle* handle = cache->Lookup(EncodeKey(key), 1 + rnd.Uniform(3) /* query_id */);
      if (handle != nullptr) {
        if (handles.size() < max_handles) {
          handles.push_back({handle, key, false /* detached */});
        } else {
          cache->Release(handle);
        }
      }
    } else if (op < 17) {
      if (!handles.empty() && (handles.size() > max_handles || rnd.OneIn(4))) {
        const size_t i = rnd.Uniform(static_cast<int>(handles.size()));
        cache->Release(handles[i].handle);
        handles[i] = handles.back();
        handles.pop_back();
      }
    } else if (op == 17) {
      const int key = recent_key();
      cache->Erase(EncodeKey(key));
      detach(key);
    } else if (op == 18) {
      cache->Evict(1 + rnd.Uniform(4 * kMaxCharge));
    } else if (rnd.OneIn(2)) {
      // Usually leave room for an entry in each share after the consumed space, but not always.
      constexpr int kMinLargeShardCapacity = kRoomForEntryInEachShare + kMaxShardSpaceConsumed;
      shard_capacity = rnd.OneIn(4)
          ? rnd.Uniform(kMinLargeShardCapacity)
          : kMinLargeShardCapacity + rnd.Uniform(kMaxShardCapacity - kMinLargeShardCapacity + 1);
      cache->SetCapacity(kShards * shard_capacity);
    } else {
      const size_t consumed = rnd.Uniform(kMaxShardSpaceConsumed + 1);
      if (consumed > shard_space_consumed) {
        ASSERT_RESULT(cache->ConsumeSpace(
            kShards * (consumed - shard_space_consumed), Cache::ReservationMode::kAlways));
      } else {
        cache->ReleaseSpace(kShards * (shard_space_consumed - consumed));
      }
      shard_space_consumed = consumed;
    }
    ASSERT_NO_FATALS(check()) << "step: " << step;
  }

  for (const auto& h : handles) {
    cache->Release(h.handle);
  }
  handles.clear();
  ASSERT_NO_FATALS(check());
}

TEST_F(CacheTest, RandomOperations) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
  for (const bool overflow_single_touch : {true, false}) {
    for (const bool overflow_multi_touch : {true, false}) {
      SCOPED_TRACE(yb::Format(
          "overflow_single_touch: $0, overflow_multi_touch: $1",
          overflow_single_touch, overflow_multi_touch));
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_overflow_single_touch) = overflow_single_touch;
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_overflow_multi_touch) = overflow_multi_touch;
      ASSERT_NO_FATALS(RunRandomOperations(false /* strict_capacity_limit */));
    }
  }
  SCOPED_TRACE("strict_capacity_limit");
  ASSERT_NO_FATALS(RunRandomOperations(true /* strict_capacity_limit */));
}


// Tests of NewConcurrentLRUCache (ConcurrentLRUCache shards).

std::shared_ptr<Cache> MakeConcurrentCache(
    size_t capacity, int num_shard_bits = 0, uint32_t evict_max_steps = 64) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_concurrent_lru_cache_evict_max_steps) = evict_max_steps;
  return NewConcurrentLRUCache(capacity, num_shard_bits);
}

bool InCache(Cache* cache, int key) {
  Cache::Handle* h = cache->Lookup(ToString(key), 100 /* query_id */);
  if (h == nullptr) {
    return false;
  }
  cache->Release(h);
  return true;
}

TEST_F(CacheTest, ConcurrentErasePinned) {
  auto cache = MakeConcurrentCache(kCacheSize, kNumShardBits);
  ASSERT_OK(Insert(cache, 100, 101));
  Cache::Handle* h1 = cache->Lookup(EncodeKey(100), kTestQueryId);
  Cache::Handle* h2 = cache->Lookup(EncodeKey(100), kTestQueryId);
  ASSERT_EQ(h1, h2);

  Erase(cache, 100);
  ASSERT_EQ(-1, Lookup(cache, 100));
  // A pinned entry keeps counting until its last Release frees it.
  ASSERT_EQ(1U, cache->GetUsage());
  ASSERT_EQ(1U, cache->GetPinnedUsage());

  cache->Release(h1);
  ASSERT_EQ(0U, deleted_keys_.size());
  ASSERT_EQ(1U, cache->GetUsage());

  cache->Release(h2);
  ASSERT_EQ(1U, deleted_keys_.size());
  ASSERT_EQ(101, deleted_values_[0]);
  ASSERT_EQ(0U, cache->GetUsage());
  ASSERT_EQ(0U, cache->GetPinnedUsage());

  // Erasing an unpinned entry frees it at once.
  ASSERT_OK(Insert(cache, 200, 201));
  Erase(cache, 200);
  ASSERT_EQ(2U, deleted_keys_.size());
  ASSERT_EQ(0U, cache->GetUsage());
}

TEST_F(CacheTest, ConcurrentReplacePinned) {
  auto cache = MakeConcurrentCache(kCacheSize, kNumShardBits);
  ASSERT_OK(Insert(cache, 100, 101));
  Cache::Handle* h1 = cache->Lookup(EncodeKey(100), kTestQueryId);
  ASSERT_OK(Insert(cache, 100, 102));
  Cache::Handle* h2 = cache->Lookup(EncodeKey(100), kTestQueryId);
  ASSERT_EQ(102, DecodeValue(cache->Value(h2)));
  ASSERT_EQ(0U, deleted_keys_.size());
  ASSERT_EQ(2U, cache->GetUsage());
  ASSERT_EQ(2U, cache->GetPinnedUsage());

  cache->Release(h1);
  ASSERT_EQ(1U, deleted_keys_.size());
  ASSERT_EQ(101, deleted_values_[0]);
  ASSERT_EQ(1U, cache->GetUsage());
  ASSERT_EQ(1U, cache->GetPinnedUsage());

  cache->Release(h2);
  ASSERT_EQ(1U, deleted_keys_.size());
  ASSERT_EQ(0U, cache->GetPinnedUsage());
  ASSERT_EQ(102, Lookup(cache, 100));
}

TEST_F(CacheTest, ConcurrentPromotePinned) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
  auto cache = MakeConcurrentCache(10);
  Cache::Handle* h;
  ASSERT_OK(InsertIntoCache(cache, 1 /* key */, 1 /* value */, 1 /* query_id */, 1, &h));
  AssertCacheSizes(cache.get(), 1, 0);

  // A hit from a second query promotes the entry while the inserting caller still holds it.
  Cache::Handle* h2 = cache->Lookup(ToString(1), 2 /* query_id */);
  ASSERT_EQ(h, h2);
  ASSERT_EQ(cache->GetSubCacheType(h), MULTI_TOUCH);
  AssertCacheSizes(cache.get(), 0, 1);
  cache->Release(h);
  cache->Release(h2);
  AssertCacheSizes(cache.get(), 0, 1);
  ASSERT_EQ(0U, cache->GetPinnedUsage());
}

TEST_F(CacheTest, ConcurrentPromoteOnce) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
  constexpr int kThreads = 16;
  constexpr int kKeys = 64;
  auto cache = MakeConcurrentCache(1000);
  for (int key = 0; key < kKeys; ++key) {
    ASSERT_OK(InsertIntoCache(cache, key, key, 1 /* query_id */, 2 /* charge */));
  }
  AssertCacheSizes(cache.get(), 2 * kKeys, 0);

  // Every thread is a different query, so each key qualifies for promotion on every thread at
  // once. Promoting a key twice would move its charge out of single touch twice.
  yb::TestThreadHolder threads;
  std::atomic<int> ready{0};
  for (int t = 0; t < kThreads; ++t) {
    threads.AddThreadFunctor([&cache, &ready, t] {
      ++ready;
      while (ready.load() < kThreads) {}
      for (int key = 0; key < kKeys; ++key) {
        Cache::Handle* h = cache->Lookup(ToString(key), 10 + t /* query_id */);
        ASSERT_NE(h, nullptr);
        cache->Release(h);
      }
    });
  }
  threads.JoinAll();
  AssertCacheSizes(cache.get(), 0, 2 * kKeys);
  ASSERT_EQ(0U, cache->GetPinnedUsage());
}

TEST_F(CacheTest, ConcurrentEvictionSkipsPinned) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 1;
  auto cache = MakeConcurrentCache(4);
  // Key 0 is the oldest, and pinned. (A Lookup would move it to the newest end.)
  Cache::Handle* h0;
  ASSERT_OK(InsertIntoCache(cache, 0, 0, CacheTest::kTestQueryId, 1, &h0));
  for (int key = 1; key < 4; ++key) {
    ASSERT_OK(InsertIntoCache(cache, key, key));
  }
  ASSERT_OK(InsertIntoCache(cache, 4, 4));
  ASSERT_EQ(4U, cache->GetUsage());
  ASSERT_FALSE(InCache(cache.get(), 1));
  cache->Release(h0);

  // The walk moved key 0 to the newest end when it skipped it, so it outlives keys 2 and 3.
  ASSERT_OK(InsertIntoCache(cache, 5, 5));
  ASSERT_OK(InsertIntoCache(cache, 6, 6));
  ASSERT_FALSE(InCache(cache.get(), 2));
  ASSERT_FALSE(InCache(cache.get(), 3));
  ASSERT_TRUE(InCache(cache.get(), 0));
}

TEST_F(CacheTest, ConcurrentHotEntryIsNotEvicted) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 1;
  auto cache = MakeConcurrentCache(8);
  ASSERT_OK(InsertIntoCache(cache, 0, 0));
  // A hit near the newest end does not move the entry, but it is hit again before it reaches the
  // oldest end, by which time it has drifted past the threshold and is moved.
  for (int key = 1; key < 1000; ++key) {
    ASSERT_OK(InsertIntoCache(cache, key, key));
    ASSERT_TRUE(InCache(cache.get(), 0)) << "key: " << key;
  }
  ASSERT_EQ(8U, cache->GetUsage());
}

TEST_F(CacheTest, ConcurrentOverCapacityCleanupOnRelease) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 1;
  constexpr int kCapacity = 4;
  // Each walk examines at most 2 entries, so walks that meet pinned entries stop early.
  auto cache = MakeConcurrentCache(kCapacity, 0, 2 /* evict_max_steps */);
  std::vector<Cache::Handle*> handles(kCapacity);
  for (int key = 0; key < kCapacity; ++key) {
    ASSERT_OK(InsertIntoCache(cache, key, key, CacheTest::kTestQueryId, 1, &handles[key]));
  }
  for (int key = kCapacity; key < kCapacity + 4; ++key) {
    ASSERT_OK(InsertIntoCache(cache, key, key));
  }
  ASSERT_GT(cache->GetUsage(), kCapacity);
  ASSERT_EQ(kCapacity, cache->GetPinnedUsage());

  for (auto* h : handles) {
    cache->Release(h);
  }
  // Every Release while the shard is over capacity runs one more bounded walk.
  for (int i = 0; i < 10 && cache->GetUsage() > kCapacity; ++i) {
    for (int key = 0; key < kCapacity + 4; ++key) {
      InCache(cache.get(), key);
    }
  }
  ASSERT_EQ(kCapacity, cache->GetUsage());
  ASSERT_EQ(0U, cache->GetPinnedUsage());
}

TEST_F(CacheTest, ConcurrentShrinkCapacityWhilePinned) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 1;
  auto cache = MakeConcurrentCache(10);
  std::vector<Cache::Handle*> handles(5);
  for (int key = 0; key < 10; ++key) {
    ASSERT_OK(InsertIntoCache(
        cache, key, key, CacheTest::kTestQueryId, 1, key < 5 ? &handles[key] : nullptr));
  }
  cache->SetCapacity(5);
  ASSERT_EQ(5U, cache->GetUsage());
  for (int key = 0; key < 5; ++key) {
    ASSERT_TRUE(InCache(cache.get(), key));
  }

  // The reservation leaves room for 3, and only pinned entries are left to evict.
  ASSERT_RESULT(cache->ConsumeSpace(2, Cache::ReservationMode::kAlways));
  ASSERT_EQ(5U, cache->GetUsage());
  for (auto* h : handles) {
    cache->Release(h);
  }
  ASSERT_EQ(3U, cache->GetUsage());
  cache->ReleaseSpace(2);
}

TEST_F(CacheTest, ConcurrentScanResistance) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
  constexpr int kHotKeys = 10;
  auto cache = MakeConcurrentCache(100);
  for (int key = 0; key < kHotKeys; ++key) {
    ASSERT_OK(InsertIntoCache(cache, key, key, 1 /* query_id */));
    ASSERT_TRUE(InCache(cache.get(), key));  // A second query: promoted to multi touch.
  }
  AssertCacheSizes(cache.get(), 0, kHotKeys);

  // A scan reads many blocks once each, all from one query.
  for (int key = 1000; key < 2000; ++key) {
    ASSERT_OK(InsertIntoCache(cache, key, key, 2 /* query_id */));
    Cache::Handle* h = cache->Lookup(ToString(key), 2 /* query_id */);
    ASSERT_NE(h, nullptr);
    cache->Release(h);
  }
  for (int key = 0; key < kHotKeys; ++key) {
    Cache::Handle* h = cache->Lookup(ToString(key), 3 /* query_id */);
    ASSERT_NE(h, nullptr) << "key: " << key;
    ASSERT_EQ(cache->GetSubCacheType(h), MULTI_TOUCH);
    cache->Release(h);
  }
}

namespace {

std::atomic<int64_t> stress_freed{0};

// Values encode their key, so a handle that outlived its entry would show up as a mismatch or a
// sanitizer error.
void StressDeleter(const Slice& key, void* value) {
  CHECK_EQ(DecodeKey(key), DecodeValue(value));
  stress_freed.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

TEST_F(CacheTest, ConcurrentStress) {
  google::FlagSaver flag_saver;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cache_single_touch_ratio) = 0.2;
  constexpr int kThreads = 16;
  constexpr int kKeys = 512;
  constexpr int kShardBits = 2;
  constexpr size_t kCapacity = 256;
  stress_freed = 0;
  std::atomic<int64_t> inserted{0};
  {
    auto cache = MakeConcurrentCache(kCapacity, kShardBits, 8 /* evict_max_steps */);
    yb::TestThreadHolder threads;
    for (int t = 0; t < kThreads; ++t) {
      threads.AddThreadFunctor([&cache, &inserted, &stop = threads.stop_flag(), t] {
        Random rnd(t + 1);
        std::vector<Cache::Handle*> held;
        while (!stop.load(std::memory_order_acquire)) {
          // A few hot keys take most hits, to put many threads on the same entries.
          const int key = rnd.OneIn(2) ? rnd.Uniform(8) : rnd.Uniform(kKeys);
          const auto op = rnd.Uniform(100);
          if (op < 70) {
            Cache::Handle* h = cache->Lookup(EncodeKey(key), 1 + rnd.Uniform(4) /* query_id */);
            if (h != nullptr) {
              ASSERT_EQ(key, DecodeValue(cache->Value(h)));
              if (held.size() < 4 && rnd.OneIn(4)) {
                held.push_back(h);
              } else {
                cache->Release(h);
              }
            }
          } else if (op < 90) {
            Cache::Handle* h = nullptr;
            ASSERT_OK(cache->Insert(
                EncodeKey(key), 1 + rnd.Uniform(4) /* query_id */, EncodeValue(key),
                1 + rnd.Uniform(4) /* charge */, &StressDeleter, rnd.OneIn(4) ? &h : nullptr));
            inserted.fetch_add(1, std::memory_order_relaxed);
            if (h != nullptr) {
              held.push_back(h);
            }
          } else if (op < 95) {
            cache->Erase(EncodeKey(key));
          } else if (op < 96) {
            cache->Evict(1 + rnd.Uniform(8));
          } else if (!held.empty()) {
            cache->Release(held.back());
            held.pop_back();
          }
        }
        for (auto* h : held) {
          cache->Release(h);
        }
      });
    }
    threads.WaitAndStop(std::chrono::seconds(10));

    ASSERT_EQ(0U, cache->GetPinnedUsage());
    callback_state.clear();
    cache->ApplyToAllCacheEntries(callback, true /* thread_safe */);
    size_t usage = 0;
    for (const auto& entry : callback_state) {
      usage += entry.second;
    }
    ASSERT_EQ(usage, cache->GetUsage());
    // A release after the threads stop finishes any cleanup a bounded walk left over.
    for (int key = 0; key < kKeys && cache->GetUsage() > kCapacity; ++key) {
      Lookup(cache, key);
    }
    ASSERT_LE(cache->GetUsage(), kCapacity);
  }
  // Destroying the cache frees what is left, and every entry is freed exactly once.
  ASSERT_EQ(inserted.load(), stress_freed.load());
}

namespace {

void NoopDeleter(const Slice&, void*) {}

}  // namespace

// DBImpl charges each open table reader 1. Built the way DBImpl builds it, a table cache of every
// type must keep open all the readers that fit in its capacity, not close some to make room.
TEST(TableCacheTypeTest, KeepsEveryReaderThatFits) {
  google::FlagSaver flag_saver;
  // DBImpl's table cache capacity with the default max_open_files, and the default shard count.
  constexpr size_t kCapacity = 4990;
  constexpr int kNumShardBits = 4;
  // Far enough under capacity that no shard fills up.
  constexpr int kNumReaders = 3000;
  for (const auto* type : {"lru", "concurrent_lru", "hyper_clock"}) {
    SCOPED_TRACE(type);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_block_cache_type) = type;
    auto cache = TableCache::NewCache(kCapacity, kNumShardBits);
    for (int i = 0; i != kNumReaders; ++i) {
      ASSERT_OK(cache->Insert(
          EncodeKey(i), kDefaultQueryId, EncodeValue(i), /* charge= */ 1, &NoopDeleter));
    }
    ASSERT_EQ(cache->GetUsage(), static_cast<size_t>(kNumReaders));
    for (int i = 0; i != kNumReaders; ++i) {
      auto* handle = cache->Lookup(EncodeKey(i), kDefaultQueryId);
      ASSERT_NE(handle, nullptr) << "reader " << i;
      cache->Release(handle);
    }
  }
}

}  // namespace rocksdb

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  // --TEST_lru_cache_use_concurrent_shard runs the whole suite against the concurrent shard.
  GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true /* remove_flags */);
  return RUN_ALL_TESTS();
}
