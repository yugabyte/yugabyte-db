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

#include <assert.h>
#include <stdio.h>

#include <absl/synchronization/mutex.h>

#include "yb/rocksdb/cache.h"
#include "yb/rocksdb/port/port.h"
#include "yb/rocksdb/statistics.h"
#include "yb/rocksdb/util/autovector.h"
#include "yb/rocksdb/util/hash.h"
#include "yb/rocksdb/util/mutexlock.h"
#include "yb/rocksdb/util/statistics.h"

#include "yb/util/cache_metrics.h"
#include "yb/util/enums.h"
#include "yb/util/flag_validators.h"
#include "yb/util/flags.h"
#include "yb/util/metrics.h"
#include "yb/util/random_util.h"

using std::shared_ptr;

// 0 value means that there exist no single_touch cache and
// 1 means that the entire cache is treated as a multi-touch cache.
DEFINE_UNKNOWN_double(cache_single_touch_ratio, 0.2,
              "Fraction of the cache dedicated to single-touch items");

DEFINE_UNKNOWN_bool(cache_overflow_single_touch, true,
            "Whether to enable overflow of single touch cache into the multi touch cache "
            "allocation");

DEFINE_NON_RUNTIME_bool(cache_overflow_multi_touch, true,
    "Whether the multi touch cache can grow past its share into space that the single touch cache "
    "is not using. Single touch insertions take that space back when the cache is full.");

DEFINE_NON_RUNTIME_string(db_block_cache_type, "lru",
    "Replacement policy of the shared RocksDB block cache and of each RocksDB table cache (the "
    "cache of open SST file readers). lru: LRU with separate single-touch and multi-touch pools, "
    "each shard behind a mutex. concurrent_lru: the same pools, but hits take the shard mutex in "
    "shared mode, Release takes no lock and LRU order is approximate. hyper_clock: lock-free "
    "CLOCK cache ported from upstream RocksDB's HyperClockCache. It has a single pool, reported "
    "as multi-touch usage. concurrent_lru and hyper_clock scale better when many threads read "
    "the same blocks or files.");
DEFINE_validator(db_block_cache_type,
    FLAG_IN_SET_VALIDATOR("lru", "concurrent_lru", "hyper_clock"));
TAG_FLAG(db_block_cache_type, advanced);

DEFINE_NON_RUNTIME_double(concurrent_lru_cache_promote_distance_ratio, 0.25,
    "For --db_block_cache_type=concurrent_lru: a hit moves its entry to the newest end of its LRU "
    "list only once the entry may have drifted more than this fraction of its pool's capacity "
    "from that end. Lower keeps LRU order closer to exact at the cost of more exclusive locking. "
    "Read when a cache is created.");

DEFINE_NON_RUNTIME_uint32(concurrent_lru_cache_evict_max_steps, 64,
    "For --db_block_cache_type=concurrent_lru: the most entries one eviction walk examines while "
    "holding the exclusive lock. Read when a cache is created.");

DEFINE_test_flag(bool, lru_cache_use_concurrent_shard, false,
    "Make NewLRUCache return the cache NewConcurrentLRUCache returns, unless it has a strict "
    "capacity limit. Lets the LRU cache tests run against that shard.");

namespace rocksdb {

Cache::~Cache() {
}

namespace {

size_t SubtractOrZero(size_t a, size_t b) {
  return a > b ? a - b : 0;
}

// LRU cache implementation

// An entry is a variable length heap-allocated structure.
// Entries are referenced by cache and/or by any external entity.
// The cache keeps all its entries in table. Some elements
// are also stored on LRU list.
//
// LRUHandle can be in these states:
// 1. Referenced externally AND in hash table.
//  In that case the entry is *not* in the LRU. (refs > 1 && in_cache == true)
// 2. Not referenced externally and in hash table. In that case the entry is
// in the LRU and can be freed. (refs == 1 && in_cache == true)
// 3. Referenced externally and not in hash table. In that case the entry is
// in not on LRU and not in table. (refs >= 1 && in_cache == false)
//
// All newly created LRUHandles are in state 1. If you call LRUCache::Release
// on entry in state 1, it will go into state 2. To move from state 1 to
// state 3, either call LRUCache::Erase or LRUCache::Insert with the same key.
// To move from state 2 to state 1, use LRUCache::Lookup.
// Before destruction, make sure that no handles are in state 1. This means
// that any successful LRUCache::Lookup/LRUCache::Insert have a matching
// RUCache::Release (to move into state 2) or LRUCache::Erase (for state 3)
//
// LRU also supports scan resistant access by allowing it to be one of two
// caches. query_id is to detect that multiple touches from the same query will not
// upgrade the cache element from single touch LRU into the multiple touch LRU.
// query_id == kInMultiTouchId means that the handle is in the multi
// touch cache, which means that this item will be evicted only for new values
// that are accessed multiple times by different queries.
// query_id == kNoCacheQueryId means that this Handle is not going to be added
// into the cache.

struct LRUHandle {
  void* value;
  void (*deleter)(const Slice&, void* value);
  LRUHandle* next_hash;
  LRUHandle* next;
  LRUHandle* prev;
  size_t charge;      // TODO(opt): Only allow uint32_t?
  size_t key_length;
  uint32_t refs;      // a number of refs to this entry
                      // cache itself is counted as 1
  bool in_cache;      // true, if this entry is referenced by the hash table
  uint32_t hash;      // Hash of key(); used for fast sharding and comparisons
  QueryId query_id;  // Query id that added the value to the cache.
  char key_data[1];   // Beginning of key

  Slice key() const {
    // For cheaper lookups, we allow a temporary Handle object
    // to store a pointer to a key in "value".
    if (next == this) {
      return *(reinterpret_cast<Slice*>(value));
    } else {
      return Slice(key_data, key_length);
    }
  }

  void Free(yb::CacheMetrics* metrics) {
    DCHECK((refs == 1 && in_cache) || (refs == 0 && !in_cache))
        << "refs: " << refs << " in_cache: " << in_cache;
    (*deleter)(key(), value);
    if (metrics != nullptr) {
      if (GetSubCacheType() == MULTI_TOUCH) {
        metrics->multi_touch_cache_usage->DecrementBy(charge);
      } else if (GetSubCacheType() == SINGLE_TOUCH) {
        metrics->single_touch_cache_usage->DecrementBy(charge);
      }
      metrics->cache_usage->DecrementBy(charge);
    }
    delete[] reinterpret_cast<char*>(this);
  }

  SubCacheType GetSubCacheType() const {
    return (query_id == kInMultiTouchId) ? MULTI_TOUCH : SINGLE_TOUCH;
  }

  QueryId GetQueryId() const { return query_id; }
  void SetQueryId(QueryId id) { query_id = id; }
  bool InCache() const { return in_cache; }
  bool IdleInCache() const { return refs == 1; }
};

// Entry of ConcurrentLRUCache. Unlike LRUHandle, an entry is on its pool's LRU list for as long as
// it is in the hash table, pinned or not, and pinning it does not need the exclusive lock.
//
// Rules the shard relies on:
// 1. An entry is in the hash table if and only if it is on exactly one pool's LRU list.
// 2. Only a holder of the exclusive lock changes the hash table, an LRU list, a pool's usage, an
//    entry's pool (query_id), or the fields marked "exclusive lock" below.
// 3. While the exclusive lock is held, an entry's external reference count can only go down:
//    Lookup, the only way to add a reference, needs at least the shared lock.
// 4. kInCache and the external reference count share one atomic word, so exactly one party frees
//    an erased entry: the eraser if it saw no external references, otherwise the last Release.
constexpr uint32_t kInCache = 1u << 31;
constexpr uint32_t kExternalRefsMask = kInCache - 1;

inline uint32_t ExternalRefs(uint32_t meta) { return meta & kExternalRefsMask; }

struct ConcurrentLRUHandle {
  void* value = nullptr;
  void (*deleter)(const Slice&, void* value) = nullptr;
  // Exclusive lock to write. Readers under the shared lock follow next_hash.
  ConcurrentLRUHandle* next_hash = nullptr;
  ConcurrentLRUHandle* next = nullptr;
  ConcurrentLRUHandle* prev = nullptr;
  size_t charge = 0;
  size_t key_length = 0;
  uint32_t hash = 0;
  // Exclusive lock to write. The pool's head_seq when this entry was last placed at the newest
  // end of its LRU list.
  uint64_t promo_seq = 0;

  std::atomic<uint32_t> meta{0};
  // Exclusive lock to write. Atomic because GetSubCacheType() is called by holders of a handle
  // without any lock.
  std::atomic<QueryId> query_id{0};
  // A hit wanted to move this entry to the newest end but could not get the lock. The eviction
  // walk does the move instead of evicting it. Cleared whenever the entry is placed at the newest
  // end.
  std::atomic<bool> referenced{false};
  // Set by the one thread that promotes this entry to the multi touch pool.
  std::atomic<bool> multi_touch_pending{false};

  char key_data[1];

  // Unlike LRUHandle::key(), never looks at `next`: readers call it under the shared lock while a
  // writer may relink the entry.
  Slice key() const { return Slice(key_data, key_length); }

  SubCacheType GetSubCacheType() const {
    return GetQueryId() == kInMultiTouchId ? MULTI_TOUCH : SINGLE_TOUCH;
  }

  QueryId GetQueryId() const { return query_id.load(std::memory_order_relaxed); }
  void SetQueryId(QueryId id) { query_id.store(id, std::memory_order_relaxed); }
  bool InCache() const { return meta.load(std::memory_order_acquire) & kInCache; }
  bool IdleInCache() const { return meta.load(std::memory_order_acquire) == kInCache; }

  static ConcurrentLRUHandle* New(const Slice& key) {
    char* buf = new char[sizeof(ConcurrentLRUHandle) - 1 + key.size()];
    auto* e = new (buf) ConcurrentLRUHandle;
    e->key_length = key.size();
    memcpy(e->key_data, key.data(), key.size());
    return e;
  }

  void Free(yb::CacheMetrics* metrics) {
    DCHECK_EQ(ExternalRefs(meta.load(std::memory_order_acquire)), 0U);
    (*deleter)(key(), value);
    if (metrics != nullptr) {
      if (GetSubCacheType() == MULTI_TOUCH) {
        metrics->multi_touch_cache_usage->DecrementBy(charge);
      } else {
        metrics->single_touch_cache_usage->DecrementBy(charge);
      }
      metrics->cache_usage->DecrementBy(charge);
    }
    this->~ConcurrentLRUHandle();
    delete[] reinterpret_cast<char*>(this);
  }
};

// Reads before writing, so that hits on a hot entry do not keep dirtying its cache line.
inline void SetIfClear(std::atomic<bool>* flag) {
  if (!flag->load(std::memory_order_relaxed)) {
    flag->store(true, std::memory_order_relaxed);
  }
}

// We provide our own simple hash table since it removes a whole bunch
// of porting hacks and is also faster than some of the built-in hash
// table implementations in some of the compiler/runtime combinations
// we have tested.  E.g., readrandom speeds up by ~5% over the g++
// 4.4.3's builtin hashtable.
template <class H>
class HandleTable {
 public:
  HandleTable() :
      length_(0), elems_(0), list_(nullptr), metrics_(nullptr) { Resize(); }

  template <typename T>
  void ApplyToAllCacheEntries(T func) {
    for (uint32_t i = 0; i < length_; i++) {
      H* h = list_[i];
      while (h != nullptr) {
        auto n = h->next_hash;
        assert(h->InCache());
        func(h);
        h = n;
      }
    }
  }

  ~HandleTable() {
    ApplyToAllCacheEntries([this](H* h) {
      if (h->IdleInCache()) {
        h->Free(metrics_.get());
      }
    });
    delete[] list_;
  }

  H* Lookup(const Slice& key, uint32_t hash) const {
    return *FindPointer(key, hash);
  }

  void SetMetrics(shared_ptr<yb::CacheMetrics> metrics) { metrics_ = metrics; }

  // Checks if the newly created handle is a candidate to be inserted into the multi touch cache.
  // It checks to see if the same value is in the multi touch cache, or if it is in the single
  // touch cache, checks to see if the query ids are different.
  SubCacheType GetSubCacheTypeCandidate(H* h) {
    if (h->GetSubCacheType() == MULTI_TOUCH) {
      return MULTI_TOUCH;
    }

    H* val = Lookup(h->key(), h->hash);
    if (val != nullptr &&
        (val->GetSubCacheType() == MULTI_TOUCH || val->GetQueryId() != h->GetQueryId())) {
      h->SetQueryId(kInMultiTouchId);
      return MULTI_TOUCH;
    }
    return SINGLE_TOUCH;
  }

  H* Insert(H* h) {
    H** ptr = FindPointer(h->key(), h->hash);
    H* old = *ptr;
    h->next_hash = (old == nullptr ? nullptr : old->next_hash);
    *ptr = h;
    if (old == nullptr) {
      ++elems_;
      if (elems_ > length_) {
        // Since each cache entry is fairly large, we aim for a small
        // average linked list length (<= 1).
        Resize();
      }
    }
    return old;
  }

  H* Remove(const Slice& key, uint32_t hash) {
    H** ptr = FindPointer(key, hash);
    H* result = *ptr;
    if (result != nullptr) {
      *ptr = result->next_hash;
      --elems_;
    }
    return result;
  }

 private:
  // The table consists of an array of buckets where each bucket is
  // a linked list of cache entries that hash into the bucket.
  uint32_t length_;
  uint32_t elems_;
  H** list_;
  shared_ptr<yb::CacheMetrics> metrics_;

  // Return a pointer to slot that points to a cache entry that
  // matches key/hash.  If there is no such cache entry, return a
  // pointer to the trailing slot in the corresponding linked list.
  H** FindPointer(const Slice& key, uint32_t hash) const {
    H** ptr = &list_[hash & (length_ - 1)];
    while (*ptr != nullptr &&
           ((*ptr)->hash != hash || key != (*ptr)->key())) {
      ptr = &(*ptr)->next_hash;
    }
    return ptr;
  }

  void Resize() {
    uint32_t new_length = 16;
    while (new_length < elems_ * 1.5) {
      new_length *= 2;
    }
    H** new_list = new H*[new_length];
    memset(new_list, 0, sizeof(new_list[0]) * new_length);
    uint32_t count __attribute__((unused)) = 0;
    H* h;
    H* next;
    H** ptr;
    uint32_t hash;
    for (uint32_t i = 0; i < length_; i++) {
      h = list_[i];
      while (h != nullptr) {
        next = h->next_hash;
        hash = h->hash;
        ptr = &new_list[hash & (new_length - 1)];
        h->next_hash = *ptr;
        *ptr = h;
        h = next;
        count++;
      }
    }
    assert(elems_ == count);
    delete[] list_;
    list_ = new_list;
    length_ = new_length;
  }
};

// Sub-cache of the LRUCache that is used to track different LRU pointers, capacity and usage.
class LRUSubCache {
 public:
  LRUSubCache();
  ~LRUSubCache();

  // Accessors.
  size_t Usage() const {
    return usage_;
  }

  size_t LRU_Usage() const {
    return lru_usage_;
  }

  LRUHandle& LRU_Head() {
    return lru_;
  }

  // Checks if the head of the LRU linked list is pointing to itself,
  // meaning that LRU list is empty.
  bool IsLRUEmpty() const {
    return lru_.next == &lru_;
  }

  size_t GetPinnedUsage() const {
    assert(usage_ >= lru_usage_);
    return usage_ - lru_usage_;
  }

  void DecrementUsage(const size_t charge) {
    DCHECK_GE(usage_, charge);
    usage_ -= charge;
  }

  void IncrementUsage(const size_t charge) {
    DCHECK_GT(usage_ + charge, 0);
    usage_ += charge;
  }

  void LRU_Remove(LRUHandle* e);
  void LRU_Append(LRUHandle *e);

 private:
  // Dummy heads of single-touch and multi-touch LRU list.
  // lru.prev is newest entry, lru.next is oldest entry.
  // LRU contains items which can be evicted, ie referenced only by cache.
  LRUHandle lru_;

  // Memory size for entries residing in the cache.
  // Includes entries in the LRU list and referenced by callers and thus not eligible for cleanup.
  size_t usage_;

  // Memory size for entries residing only in the LRU list
  size_t lru_usage_;
};

LRUSubCache::LRUSubCache() : usage_(0), lru_usage_(0) {
  // Make empty circular linked list
  lru_.next = &lru_;
  lru_.prev = &lru_;
}

LRUSubCache::~LRUSubCache() {}

// Remove the handle from the LRU list of the sub cache.
void LRUSubCache::LRU_Remove(LRUHandle* e) {
  assert(e->next != nullptr);
  assert(e->prev != nullptr);
  e->next->prev = e->prev;
  e->prev->next = e->next;
  e->prev = e->next = nullptr;
  lru_usage_ -= e->charge;
}

// Append to the LRU header of the sub cache.
void LRUSubCache::LRU_Append(LRUHandle *e) {
  assert(e->next == nullptr);
  assert(e->next == nullptr);
  e->next = &lru_;
  e->prev = lru_.prev;
  e->prev->next = e;
  e->next->prev = e;
  lru_usage_ += e->charge;
}

// Pool of ConcurrentLRUCache. Every entry of the pool is on its list, pinned or not, so the usage
// of the list is the usage of the pool. All members need the exclusive lock to write; Lookup reads
// usage_ and head_seq_ under the shared lock.
class ConcurrentLRUSubCache {
 public:
  ConcurrentLRUSubCache() {
    lru_.next = &lru_;
    lru_.prev = &lru_;
  }

  size_t Usage() const { return usage_; }

  void DecrementUsage(size_t charge) {
    DCHECK_GE(usage_, charge);
    usage_ -= charge;
  }

  void IncrementUsage(size_t charge) { usage_ += charge; }

  bool IsLRUEmpty() const { return lru_.next == &lru_; }

  ConcurrentLRUHandle* Oldest() { return lru_.next; }

  void LRU_Remove(ConcurrentLRUHandle* e) {
    DCHECK(e->next != nullptr && e->prev != nullptr);
    e->next->prev = e->prev;
    e->prev->next = e->next;
    e->prev = e->next = nullptr;
  }

  void LRU_Append(ConcurrentLRUHandle* e) {
    DCHECK(e->next == nullptr && e->prev == nullptr);
    e->next = &lru_;
    e->prev = lru_.prev;
    e->prev->next = e;
    e->next->prev = e;
    head_seq_ += e->charge;
    e->promo_seq = head_seq_;
    // The entry's position is up to date, so no move is owed to it.
    e->referenced.store(false, std::memory_order_relaxed);
  }

  void MoveToHead(ConcurrentLRUHandle* e) {
    LRU_Remove(e);
    LRU_Append(e);
  }

  // Bytes placed at the newest end since e was. Entries removed in between make it larger than
  // e's actual distance from the newest end, never smaller, so an entry never looks fresher than
  // it is.
  uint64_t DistanceFromHead(const ConcurrentLRUHandle& e) const {
    return head_seq_ - e.promo_seq;
  }

  template <class F>
  void ForEach(const F& f) {
    for (auto* e = lru_.next; e != &lru_; e = e->next) {
      f(e);
    }
  }

 private:
  // Dummy head. lru_.prev is the newest entry, lru_.next the oldest.
  ConcurrentLRUHandle lru_;
  size_t usage_ = 0;
  // Bytes ever placed at the newest end of the list.
  uint64_t head_seq_ = 0;
};

template <class H>
class HandleDeleter {
 public:
  explicit HandleDeleter(yb::CacheMetrics* metrics) : metrics_(metrics) {}

  void Add(H* handle) {
    handles_.push_back(handle);
  }

  size_t TotalCharge() const {
    size_t result = 0;
    for (H* handle : handles_) {
      result += handle->charge;
    }
    return result;
  }

  ~HandleDeleter() {
    for (H* handle : handles_) {
      handle->Free(metrics_);
    }
  }

 private:
  yb::CacheMetrics* metrics_;
  autovector<H*> handles_;
};

using LRUHandleDeleter = HandleDeleter<LRUHandle>;
using ConcurrentLRUHandleDeleter = HandleDeleter<ConcurrentLRUHandle>;

// What both shard types share: the two pools, the capacity split between them, the hash table and
// the mutex. Derived::EvictFromLRU and Derived::DetachedUsage() supply the parts that differ.
template <class Derived, class H, class SubCache>
class LRUCacheShardBase {
 public:
  using HandleType = H;
  using Deleter = HandleDeleter<H>;

  // Separate from constructor so caller can easily make an array of LRUCache
  // if current usage is more than new capacity, the function will attempt to
  // free the needed space
  void SetCapacity(size_t capacity) {
    Deleter last_reference_list(metrics_.get());
    absl::MutexLock l(&mutex_);
    base_total_capacity_ = capacity;
    UpdateCapacities(&last_reference_list);
  }

  // Reserve/return space that is not backed by a cache entry. Reduces/restores the effective
  // capacity available to real entries and evicts as needed. See Cache::ConsumeSpace.
  void ConsumeSpace(size_t bytes) {
    Deleter last_reference_list(metrics_.get());
    absl::MutexLock l(&mutex_);
    space_consumed_ += bytes;
    UpdateCapacities(&last_reference_list);
  }

  void ReleaseSpace(size_t bytes) {
    Deleter last_reference_list(metrics_.get());
    absl::MutexLock l(&mutex_);
    space_consumed_ = SubtractOrZero(space_consumed_, bytes);
    UpdateCapacities(&last_reference_list);
  }

  void SetMetrics(shared_ptr<yb::CacheMetrics> metrics) {
    metrics_ = metrics;
    table_.SetMetrics(metrics);
  }

  // Set the flag to reject insertion if cache if full.
  void SetStrictCapacityLimit(bool strict_capacity_limit) {
    absl::MutexLock l(&mutex_);
    // Allow setting strict capacity limit only when there are no elements in the cache.
    // This is because we disable overflow when strict_capacity_limit_ is true.
    // We cannot ensure that neither subcache has already overflown when the cache already has
    // elements in it.
    DCHECK(TotalUsage() == 0 ||
           (!FLAGS_cache_overflow_single_touch && !FLAGS_cache_overflow_multi_touch));
    strict_capacity_limit_ = strict_capacity_limit;
  }

  void ApplyToAllCacheEntries(void (*callback)(void*, size_t), bool thread_safe) {
    absl::MutexLockMaybe l{thread_safe ? &mutex_ : nullptr};
    table_.ApplyToAllCacheEntries([callback](H* h) {
      callback(h->value, h->charge);
    });
  }

  std::pair<size_t, size_t> TEST_GetIndividualUsages() {
    return std::pair<size_t, size_t>(
        single_touch_sub_cache_.Usage(), multi_touch_sub_cache_.Usage());
  }

 protected:
  Derived& derived() { return static_cast<Derived&>(*this); }
  const Derived& derived() const { return static_cast<const Derived&>(*this); }

  // Returns the correct SubCache based on the input argument.
  SubCache* GetSubCache(const SubCacheType subcache_type) {
    if (FLAGS_cache_single_touch_ratio == 0) {
      return &multi_touch_sub_cache_;
    } else if (FLAGS_cache_single_touch_ratio == 1) {
      return &single_touch_sub_cache_;
    }
    return (subcache_type == SubCacheType::MULTI_TOUCH) ? &multi_touch_sub_cache_ :
                                                          &single_touch_sub_cache_;
  }

  // Recomputes total_capacity_/multi_touch_share_ from base_total_capacity_ and space_consumed_,
  // then evicts to fit. Caller must hold mutex_; evicted handles are freed via `deleted`.
  void UpdateCapacities(Deleter* deleted) {
    total_capacity_ = SubtractOrZero(base_total_capacity_, space_consumed_);
    multi_touch_share_ = round((1 - FLAGS_cache_single_touch_ratio) * total_capacity_);
    derived().EvictFromLRU(0, deleted, MULTI_TOUCH);
    derived().EvictFromLRU(0, deleted, SINGLE_TOUCH);
  }

  // Returns the capacity of the subcache.
  // Without overflow, each subcache is capped at its share of the cache. With overflow, the single
  // touch cache can use any space that the multi touch cache is not using, and the multi touch
  // cache can grow past its share into space that the single touch cache is not using.
  size_t GetSubCacheCapacity(const SubCacheType subcache_type) {
    switch (subcache_type) {
      case SINGLE_TOUCH :
        if (!CanOverflow(SINGLE_TOUCH)) {
          return total_capacity_ - multi_touch_share_;
        }
        // total_capacity_ can drop below the multi-touch usage held by pinned entries once
        // ConsumeSpace (block cache reservation) shrinks the effective capacity. Guard against the
        // unsigned underflow; otherwise EvictFromLRU would compute a huge single-touch capacity
        // and evict nothing, leaving the single-touch LRU non-empty while the cache reports full
        // and tripping the IsLRUEmpty() assertion in Release.
        return SubtractOrZero(
            total_capacity_, multi_touch_sub_cache_.Usage() + derived().DetachedUsage());
      case MULTI_TOUCH :
        if (!CanOverflow(MULTI_TOUCH)) {
          return multi_touch_share_;
        }
        // Like the single touch cache, the multi touch cache can use any space the other one is
        // not using, but it keeps its share even when the single touch cache overflows into it.
        return std::max(
            multi_touch_share_,
            SubtractOrZero(
                total_capacity_, single_touch_sub_cache_.Usage() + derived().DetachedUsage()));
    }
    FATAL_INVALID_ENUM_VALUE(SubCacheType, subcache_type);
  }

  // Whether the subcache can grow past its share into space that the other one is not using.
  bool CanOverflow(SubCacheType subcache_type) const {
    if (strict_capacity_limit_) {
      return false;
    }
    switch (subcache_type) {
      case SINGLE_TOUCH: return FLAGS_cache_overflow_single_touch;
      case MULTI_TOUCH: return FLAGS_cache_overflow_multi_touch;
    }
    FATAL_INVALID_ENUM_VALUE(SubCacheType, subcache_type);
  }

  // Checks if the corresponding subcache contains space.
  bool HasFreeSpace(const SubCacheType subcache_type) {
    switch(subcache_type) {
      case SINGLE_TOUCH :
        if (!CanOverflow(SINGLE_TOUCH)) {
          return single_touch_sub_cache_.Usage() <= (total_capacity_ - multi_touch_share_);
        }
        return TotalUsage() <= total_capacity_;
      case MULTI_TOUCH :
        return multi_touch_sub_cache_.Usage() <= GetSubCacheCapacity(MULTI_TOUCH);
    }
    FATAL_INVALID_ENUM_VALUE(SubCacheType, subcache_type);
  }

  size_t TotalUsage() const {
    return single_touch_sub_cache_.Usage() + multi_touch_sub_cache_.Usage() +
           derived().DetachedUsage();
  }

  SubCache single_touch_sub_cache_;
  SubCache multi_touch_sub_cache_;

  // total_capacity_ is the effective capacity (base_total_capacity_ minus space_consumed_);
  // multi_touch_share_ is derived from it. base_total_capacity_ is the configured capacity and
  // space_consumed_ is reserved-but-not-stored space (see ConsumeSpace).
  size_t total_capacity_ = 0;
  size_t multi_touch_share_ = 0;
  size_t base_total_capacity_ = 0;
  size_t space_consumed_ = 0;

  // Whether to reject insertion if cache reaches its full capacity.
  bool strict_capacity_limit_ = false;

  // mutex_ protects the following state.
  // We don't count mutex_ as the cache's internal state so semantically we
  // don't mind mutex_ invoking the non-const actions.
  mutable absl::Mutex mutex_;

  HandleTable<H> table_;

  shared_ptr<yb::CacheMetrics> metrics_;
};

// A single shard of sharded cache.
class LRUCache : public LRUCacheShardBase<LRUCache, LRUHandle, LRUSubCache> {
 public:
  LRUCache();
  ~LRUCache();

  // Like Cache methods, but with an extra "hash" parameter.
  Status Insert(const Slice& key, uint32_t hash, const QueryId query_id,
                void* value, size_t charge, void (*deleter)(const Slice& key, void* value),
                Cache::Handle** handle, Statistics* statistics);
  Cache::Handle* Lookup(const Slice& key, uint32_t hash, const QueryId query_id,
                        Statistics* statistics = nullptr);
  void Release(Cache::Handle* handle);
  void Erase(const Slice& key, uint32_t hash);
  size_t Evict(size_t required);

  // Although in some platforms the update of size_t is atomic, to make sure
  // GetUsage() and GetPinnedUsage() work correctly under any platform, we'll
  // protect them with mutex_.

  size_t GetUsage() const {
    absl::MutexLock l(&mutex_);
    return single_touch_sub_cache_.Usage() + multi_touch_sub_cache_.Usage();
  }

  size_t GetPinnedUsage() const {
    absl::MutexLock l(&mutex_);
    return single_touch_sub_cache_.GetPinnedUsage() + multi_touch_sub_cache_.GetPinnedUsage();
  }

 private:
  friend class LRUCacheShardBase<LRUCache, LRUHandle, LRUSubCache>;

  // An erased entry that is still pinned stays in its pool's usage until its last Release.
  size_t DetachedUsage() const { return 0; }

  void LRU_Remove(LRUHandle* e);
  void LRU_Append(LRUHandle* e);

  // Just reduce the reference count by 1.
  // Return true if last reference
  bool Unref(LRUHandle* e);

  // Evicts from the multi touch LRU while the multi touch cache is above its share and the cache
  // has no room for `charge` more bytes, so that single touch entries get their share back.
  void EvictMultiTouchOverShare(size_t charge, LRUHandleDeleter* deleted);

  void EvictLRUHead(LRUSubCache* sub_cache, LRUHandleDeleter* deleted);

  // Free some space following strict LRU policy until enough space
  // to hold (usage_ + charge) is freed or the lru list is empty.
  // This function is not thread safe - it needs to be executed while
  // holding the mutex_
  void EvictFromLRU(size_t charge, LRUHandleDeleter* deleted, SubCacheType subcache_type);

  void DecrementUsage(const SubCacheType subcache_type, const size_t charge);
};

LRUCache::LRUCache() {}

LRUCache::~LRUCache() {}

bool LRUCache::Unref(LRUHandle* e) {
  assert(e->refs > 0);
  e->refs--;
  return e->refs == 0;
}

void LRUCache::DecrementUsage(const SubCacheType subcache_type, const size_t charge) {
  GetSubCache(subcache_type)->DecrementUsage(charge);
}

void LRUCache::LRU_Remove(LRUHandle* e) {
  GetSubCache(e->GetSubCacheType())->LRU_Remove(e);
}

void LRUCache::LRU_Append(LRUHandle* e) {
  // Make "e" newest entry by inserting just before lru_
  GetSubCache(e->GetSubCacheType())->LRU_Append(e);
}

void LRUCache::EvictLRUHead(LRUSubCache* sub_cache, LRUHandleDeleter* deleted) {
  LRUHandle* old = sub_cache->LRU_Head().next;
  DCHECK(old->in_cache);
  DCHECK_EQ(old->refs, 1U);  // LRU list contains elements which may be evicted
  sub_cache->LRU_Remove(old);
  table_.Remove(old->key(), old->hash);
  old->in_cache = false;
  Unref(old);
  sub_cache->DecrementUsage(old->charge);
  deleted->Add(old);
}

void LRUCache::EvictFromLRU(const size_t charge,
                            LRUHandleDeleter* deleted,
                            const SubCacheType subcache_type) {
  LRUSubCache* sub_cache =  GetSubCache(subcache_type);
  const size_t capacity = GetSubCacheCapacity(subcache_type);
  while (sub_cache->Usage() + charge > capacity && !sub_cache->IsLRUEmpty())  {
    EvictLRUHead(sub_cache, deleted);
  }
}

void LRUCache::EvictMultiTouchOverShare(const size_t charge, LRUHandleDeleter* deleted) {
  while (multi_touch_sub_cache_.Usage() > multi_touch_share_ &&
         TotalUsage() + charge > total_capacity_ && !multi_touch_sub_cache_.IsLRUEmpty()) {
    EvictLRUHead(&multi_touch_sub_cache_, deleted);
  }
}

Cache::Handle* LRUCache::Lookup(const Slice& key, uint32_t hash, const QueryId query_id,
                                Statistics* statistics)  {
  LRUHandle* e;
  int64_t multi_touch_increment = 0;
  LRUHandleDeleter multi_touch_eviction_list(metrics_.get());
  {
    absl::MutexLock l(&mutex_);
    e = table_.Lookup(key, hash);
    if (e != nullptr) {
      assert(e->in_cache);
      // Since the entry is now referenced externally, cannot be evicted, so remove from LRU.
      if (e->refs == 1) {
        LRU_Remove(e);
      }
      // Increase the number of references and move to state 1. (in cache and not in LRU)
      e->refs++;

      // Now the handle will be added to the multi touch pool only if it exists.
      if (FLAGS_cache_single_touch_ratio < 1 && e->GetSubCacheType() != MULTI_TOUCH &&
          e->query_id != query_id) {
        // Cannot have any single touch elements in this case.
        assert(FLAGS_cache_single_touch_ratio != 0);
        if (!strict_capacity_limit_ ||
            multi_touch_sub_cache_.Usage() - multi_touch_sub_cache_.LRU_Usage() + e->charge <=
            multi_touch_share_) {
          e->query_id = kInMultiTouchId;
          single_touch_sub_cache_.DecrementUsage(e->charge);
          multi_touch_sub_cache_.IncrementUsage(e->charge);
          multi_touch_increment = e->charge;
          // Promotion does not change the total usage, so with overflow this normally evicts
          // nothing.
          EvictFromLRU(0, &multi_touch_eviction_list, MULTI_TOUCH);
        }
      }
    }
  }

  RecordTick(statistics, e ? BLOCK_CACHE_HIT : BLOCK_CACHE_MISS);
  if (multi_touch_increment && metrics_) {
    metrics_->multi_touch_cache_usage->IncrementBy(multi_touch_increment);
    metrics_->single_touch_cache_usage->DecrementBy(multi_touch_increment);
  }
  return reinterpret_cast<Cache::Handle*>(e);
}

void LRUCache::Release(Cache::Handle* handle) {
  if (handle == nullptr) {
    return;
  }
  LRUHandle* e = reinterpret_cast<LRUHandle*>(handle);
  bool last_reference = false;
  LRUHandleDeleter evicted(metrics_.get());
  {
    absl::MutexLock l(&mutex_);
    LRUSubCache* sub_cache = GetSubCache(e->GetSubCacheType());
    last_reference = Unref(e);
    if (last_reference) {
      sub_cache->DecrementUsage(e->charge);
    }
    if (e->refs == 1 && e->in_cache) {
      // The item is still in cache, and nobody else holds a reference to it.
      // Insert keeps an entry that does not fit when the rest of the subcache is pinned, so the
      // subcache can be over capacity with that entry on its LRU list. Evict such entries first.
      EvictFromLRU(0, &evicted, e->GetSubCacheType());
      if (!HasFreeSpace(e->GetSubCacheType())) {
        // The LRU list must be empty since the cache is full.
        DCHECK(sub_cache->IsLRUEmpty());
        // take this opportunity and remove the item
        table_.Remove(e->key(), e->hash);
        e->in_cache = false;
        Unref(e);
        sub_cache->DecrementUsage(e->charge);
        last_reference = true;
      } else {
        // put the item on the list to be potentially freed.
        LRU_Append(e);
      }
    }
  }

  // free outside of mutex
  if (last_reference) {
    e->Free(metrics_.get());
  }
}

size_t LRUCache::Evict(size_t required) {
  LRUHandleDeleter evicted(metrics_.get());
  {
    absl::MutexLock l(&mutex_);
    // Like Insert, evict multi touch entries above the multi touch share before single touch ones.
    if (CanOverflow(MULTI_TOUCH)) {
      while (evicted.TotalCharge() < required &&
             multi_touch_sub_cache_.Usage() > multi_touch_share_ &&
             !multi_touch_sub_cache_.IsLRUEmpty()) {
        EvictLRUHead(&multi_touch_sub_cache_, &evicted);
      }
    }
    for (auto* sub_cache : {&single_touch_sub_cache_, &multi_touch_sub_cache_}) {
      while (evicted.TotalCharge() < required && !sub_cache->IsLRUEmpty()) {
        EvictLRUHead(sub_cache, &evicted);
      }
    }
  }
  return evicted.TotalCharge();
}

Status LRUCache::Insert(const Slice& key, uint32_t hash, const QueryId query_id,
                        void* value, size_t charge, void (*deleter)(const Slice& key, void* value),
                        Cache::Handle** handle, Statistics* statistics) {
  // Don't use the cache if disabled by the caller using the special query id.
  if (query_id == kNoCacheQueryId) {
    return STATUS(InvalidArgument, "Inserting to cache when cache is disabled");
  }
  // Allocate the memory here outside of the mutex
  // If the cache is full, we'll have to release it
  // It shouldn't happen very often though.
  LRUHandle* e = reinterpret_cast<LRUHandle*>(
                    new char[sizeof(LRUHandle) - 1 + key.size()]);
  Status s;
  LRUHandleDeleter last_reference_list(metrics_.get());

  e->value = value;
  e->deleter = deleter;
  e->charge = charge;
  e->key_length = key.size();
  e->hash = hash;
  e->refs = (handle == nullptr
                 ? 1
                 : 2);  // One from LRUCache, one for the returned handle
  e->next = e->prev = nullptr;
  e->in_cache = true;
  // Adding query id to the handle.
  e->query_id = query_id;
  memcpy(e->key_data, key.data(), key.size());

  SubCacheType subcache_type;
  {
    absl::MutexLock l(&mutex_);
    // Free the space following strict LRU policy until enough space
    // is freed or the lru list is empty.
    // Check if there is a single touch cache.
    if (FLAGS_cache_single_touch_ratio == 0) {
      e->query_id = kInMultiTouchId;
      subcache_type = MULTI_TOUCH;
    } else if (FLAGS_cache_single_touch_ratio == 1) {
      // If there is no multi touch cache, default to single cache.
      subcache_type = SINGLE_TOUCH;
    } else {
      subcache_type = table_.GetSubCacheTypeCandidate(e);
    }
    if (subcache_type == SINGLE_TOUCH && CanOverflow(MULTI_TOUCH)) {
      EvictMultiTouchOverShare(charge, &last_reference_list);
    }
    EvictFromLRU(charge, &last_reference_list, subcache_type);
    LRUSubCache* sub_cache = GetSubCache(subcache_type);
    // If the cache no longer has any more space in the given pool.
    if (strict_capacity_limit_ &&
        sub_cache->Usage() - sub_cache->LRU_Usage() + charge > GetSubCacheCapacity(subcache_type)) {
      if (handle == nullptr) {
        last_reference_list.Add(e);
      } else {
        delete[] reinterpret_cast<char*>(e);
        *handle = nullptr;
      }
      s = STATUS(Incomplete, "Insert failed due to LRU cache being full.");
    } else {
      // insert into the cache
      // note that the cache might get larger than its capacity if not enough
      // space was freed
      LRUHandle* old = table_.Insert(e);
      sub_cache->IncrementUsage(e->charge);
      if (old != nullptr) {
        old->in_cache = false;
        if (Unref(old)) {
          DecrementUsage(old->GetSubCacheType(), old->charge);
          // old is on LRU because it's in cache and its reference count
          // was just 1 (Unref returned 0)
          LRU_Remove(old);
          last_reference_list.Add(old);
        }
      }
      // No external reference, so put it in LRU to be potentially evicted.
      if (handle == nullptr) {
        LRU_Append(e);
      } else {
        *handle = reinterpret_cast<Cache::Handle*>(e);
      }
      if (subcache_type == MULTI_TOUCH && FLAGS_cache_single_touch_ratio != 0) {
        // Evict entries from single touch cache if the total size increases. This can happen if
        // single touch entries has overflown and we insert entries directly into the multi touch
        // cache without it going through the single touch cache.
        EvictFromLRU(0, &last_reference_list, SINGLE_TOUCH);
      }
      s = Status::OK();
    }
  }
  if (statistics != nullptr) {
    if (s.ok()) {
      RecordTick(statistics, BLOCK_CACHE_ADD);
      RecordTick(statistics, BLOCK_CACHE_BYTES_WRITE, charge);
      if (subcache_type == SubCacheType::MULTI_TOUCH) {
        RecordTick(statistics, BLOCK_CACHE_MULTI_TOUCH_BYTES_WRITE, charge);
      } else {
        RecordTick(statistics, BLOCK_CACHE_SINGLE_TOUCH_BYTES_WRITE, charge);
      }
    } else {
      RecordTick(statistics, BLOCK_CACHE_ADD_FAILURES);
    }
  }
  if (metrics_ != nullptr) {
    if (subcache_type == MULTI_TOUCH) {
      metrics_->multi_touch_cache_usage->IncrementBy(charge);
    } else {
      metrics_->single_touch_cache_usage->IncrementBy(charge);
    }
    metrics_->cache_usage->IncrementBy(charge);
  }
  return s;
}

void LRUCache::Erase(const Slice& key, uint32_t hash) {
  LRUHandle* e;
  bool last_reference = false;
  {
    absl::MutexLock l(&mutex_);
    e = table_.Remove(key, hash);
    if (e != nullptr) {
      last_reference = Unref(e);
      if (last_reference) {
        DecrementUsage(e->GetSubCacheType(), e->charge);
      }
      if (last_reference && e->in_cache) {
        LRU_Remove(e);
      }
      e->in_cache = false;
    }
  }
  // mutex not held here
  // last_reference will only be true if e != nullptr
  if (last_reference) {
    e->Free(metrics_.get());
  }
}

// A shard in which a hit does not wait for other hits (issue #37920). Same pools, capacity split
// and Cache interface as LRUCache, with three differences:
// - Lookup takes mutex_ in shared mode. A hit pins its entry with an atomic add, and takes the
//   exclusive lock only to promote the entry to multi touch (once per entry, by one thread) or,
//   if TryLock succeeds, to move an entry that has drifted far from the newest end.
// - Release is an atomic subtract and takes no lock, except for one thread per shard that cleans
//   up after the shard went over capacity.
// - LRU order is approximate. A hit near the newest end does not move its entry. A hit further
//   down moves it, or sets its `referenced` bit when the lock is busy, and the eviction walk gives
//   such an entry a second chance instead of evicting it. The walk also skips pinned entries.
// Strict capacity limit is not supported: NewLRUCache uses LRUCache for it.
class ConcurrentLRUCache
    : public LRUCacheShardBase<ConcurrentLRUCache, ConcurrentLRUHandle, ConcurrentLRUSubCache> {
 public:
  ConcurrentLRUCache()
      : promote_distance_ratio_(FLAGS_concurrent_lru_cache_promote_distance_ratio),
        evict_max_steps_(std::max<uint32_t>(FLAGS_concurrent_lru_cache_evict_max_steps, 1)) {}

  Status Insert(const Slice& key, uint32_t hash, const QueryId query_id,
                void* value, size_t charge, void (*deleter)(const Slice& key, void* value),
                Cache::Handle** handle, Statistics* statistics);
  Cache::Handle* Lookup(const Slice& key, uint32_t hash, const QueryId query_id,
                        Statistics* statistics = nullptr);
  void Release(Cache::Handle* handle);
  void Erase(const Slice& key, uint32_t hash);
  size_t Evict(size_t required);

  size_t GetUsage() const {
    absl::ReaderMutexLock l(&mutex_);
    return TotalUsage();
  }

  // Walks both lists: pinned entries are no longer kept apart from the others. An exact counter
  // would be a shard-wide atomic written on almost every hit.
  size_t GetPinnedUsage() const;

 private:
  friend class LRUCacheShardBase<
      ConcurrentLRUCache, ConcurrentLRUHandle, ConcurrentLRUSubCache>;
  using H = ConcurrentLRUHandle;

  // Usage of entries erased or replaced while pinned. They are on no list and in no pool, and
  // their last Release, which takes no lock, subtracts their charge here.
  size_t DetachedUsage() const { return detached_usage_.load(std::memory_order_relaxed); }

  // Exclusive lock. Takes out of its pool an entry already removed from the hash table and its
  // list, and frees it now or leaves that to its last Release (rule 4).
  void Detach(H* e, ConcurrentLRUHandleDeleter* deleted);

  // Shared lock. Whether e may be further from the newest end than the move threshold.
  bool IsInColdPart(const H& e);

  // Pool whose capacity governs entries of this type, given that GetSubCache() sends every entry
  // to one pool when cache_single_touch_ratio is 0 or 1.
  static SubCacheType EffectiveSubCacheType(SubCacheType type) {
    if (FLAGS_cache_single_touch_ratio == 0) {
      return MULTI_TOUCH;
    }
    if (FLAGS_cache_single_touch_ratio == 1) {
      return SINGLE_TOUCH;
    }
    return type;
  }

  // Once per entry, so waiting for the exclusive lock is acceptable.
  void PromoteBlocking(H* e);

  // Can happen on every hit to a cold entry, so it never waits.
  void TryMoveToHead(H* e);

  // Exclusive lock. Walks from the oldest end of sc until fits() or evict_max_steps_ entries were
  // examined, moving pinned and referenced entries to the newest end and evicting the others.
  template <class Fits>
  void EvictWhile(ConcurrentLRUSubCache* sc, const Fits& fits, ConcurrentLRUHandleDeleter* deleted);

  void EvictFromLRU(size_t charge, ConcurrentLRUHandleDeleter* deleted, SubCacheType type);
  void EvictMultiTouchOverShare(size_t charge, ConcurrentLRUHandleDeleter* deleted);

  // Exclusive lock. Called after anything that can change usage or capacity.
  void UpdateOverCapacity();

  const double promote_distance_ratio_;
  const uint32_t evict_max_steps_;

  std::atomic<size_t> detached_usage_{0};
  // A pool is over its capacity. Written only under the exclusive lock, and rarely, so that
  // Release can read it on every call without contention.
  std::atomic<bool> over_capacity_{false};
  // Set by the one Release that cleans up after over_capacity_.
  std::atomic<bool> cleanup_claimed_{false};
};

size_t ConcurrentLRUCache::GetPinnedUsage() const {
  // The exclusive lock keeps pins from being added during the walk (rule 3).
  absl::MutexLock l(&mutex_);
  size_t result = DetachedUsage();
  auto add_pinned = [&result](const H* e) {
    if (ExternalRefs(e->meta.load(std::memory_order_acquire)) > 0) {
      result += e->charge;
    }
  };
  auto* self = const_cast<ConcurrentLRUCache*>(this);
  self->single_touch_sub_cache_.ForEach(add_pinned);
  self->multi_touch_sub_cache_.ForEach(add_pinned);
  return result;
}

void ConcurrentLRUCache::Detach(H* e, ConcurrentLRUHandleDeleter* deleted) {
  GetSubCache(e->GetSubCacheType())->DecrementUsage(e->charge);
  // Count it as detached before clearing kInCache: from then on, its last Release may subtract it.
  detached_usage_.fetch_add(e->charge, std::memory_order_relaxed);
  const uint32_t prev = e->meta.fetch_and(~kInCache, std::memory_order_acq_rel);
  DCHECK(prev & kInCache);
  if (ExternalRefs(prev) == 0) {
    detached_usage_.fetch_sub(e->charge, std::memory_order_relaxed);
    deleted->Add(e);
  }
}

bool ConcurrentLRUCache::IsInColdPart(const H& e) {
  const SubCacheType type = EffectiveSubCacheType(e.GetSubCacheType());
  return GetSubCache(type)->DistanceFromHead(e) >
         GetSubCacheCapacity(type) * promote_distance_ratio_;
}

Cache::Handle* ConcurrentLRUCache::Lookup(const Slice& key, uint32_t hash, const QueryId query_id,
                                          Statistics* statistics) {
  H* e;
  bool promote = false;
  bool move_to_head = false;
  {
    absl::ReaderMutexLock l(&mutex_);
    e = table_.Lookup(key, hash);
    if (e != nullptr) {
      // Pinning under the shared lock is safe: removing e from table_ needs the exclusive lock.
      e->meta.fetch_add(1, std::memory_order_relaxed);
      const QueryId owner = e->GetQueryId();
      if (FLAGS_cache_single_touch_ratio < 1 && owner != kInMultiTouchId && owner != query_id) {
        // exchange() returns the old value, so exactly one thread gets false.
        promote = !e->multi_touch_pending.load(std::memory_order_relaxed) &&
                  !e->multi_touch_pending.exchange(true, std::memory_order_acq_rel);
      } else {
        move_to_head = IsInColdPart(*e);
      }
    }
  }
  // The pin keeps e from being freed below, but another thread may erase it.
  if (promote) {
    PromoteBlocking(e);
  } else if (move_to_head) {
    TryMoveToHead(e);
  }
  RecordTick(statistics, e ? BLOCK_CACHE_HIT : BLOCK_CACHE_MISS);
  return reinterpret_cast<Cache::Handle*>(e);
}

void ConcurrentLRUCache::PromoteBlocking(H* e) {
  ConcurrentLRUHandleDeleter evicted(metrics_.get());
  bool promoted = false;
  {
    absl::MutexLock l(&mutex_);
    e->multi_touch_pending.store(false, std::memory_order_relaxed);
    if (e->InCache() && e->GetSubCacheType() == SINGLE_TOUCH) {
      // Remove from the single touch list before changing query_id, which selects the list.
      single_touch_sub_cache_.LRU_Remove(e);
      single_touch_sub_cache_.DecrementUsage(e->charge);
      e->SetQueryId(kInMultiTouchId);
      multi_touch_sub_cache_.IncrementUsage(e->charge);
      multi_touch_sub_cache_.LRU_Append(e);
      // Promotion does not change the total usage, so with overflow this normally evicts nothing.
      EvictFromLRU(0, &evicted, MULTI_TOUCH);
      promoted = true;
    }
  }
  if (promoted && metrics_) {
    metrics_->multi_touch_cache_usage->IncrementBy(e->charge);
    metrics_->single_touch_cache_usage->DecrementBy(e->charge);
  }
}

void ConcurrentLRUCache::TryMoveToHead(H* e) {
  // Fails while any reader holds the lock, so on a busy shard the bit is the usual outcome.
  if (!mutex_.TryLock()) {
    SetIfClear(&e->referenced);
    return;
  }
  if (e->InCache()) {
    GetSubCache(e->GetSubCacheType())->MoveToHead(e);
  }
  mutex_.Unlock();
}

void ConcurrentLRUCache::Release(Cache::Handle* handle) {
  if (handle == nullptr) {
    return;
  }
  auto* e = reinterpret_cast<H*>(handle);
  const uint32_t old = e->meta.fetch_sub(1, std::memory_order_acq_rel);
  DCHECK_GE(ExternalRefs(old), 1U);
  if (old == 1) {
    // The last external reference, and kInCache was already clear: e was erased while pinned.
    detached_usage_.fetch_sub(e->charge, std::memory_order_relaxed);
    e->Free(metrics_.get());
  }
  // e must not be touched below this point.

  // The shard can be over capacity because an insertion or capacity change found everything
  // pinned. A release is the first chance to recover that memory, and a workload with no misses
  // may not insert again for a long time.
  if (!over_capacity_.load(std::memory_order_relaxed)) {
    return;
  }
  if (cleanup_claimed_.load(std::memory_order_relaxed) ||
      cleanup_claimed_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  ConcurrentLRUHandleDeleter evicted(metrics_.get());
  {
    // Waits rather than TryLock, which almost always fails on a busy shard. At most one thread
    // per shard waits here.
    absl::MutexLock l(&mutex_);
    EvictFromLRU(0, &evicted, MULTI_TOUCH);
    EvictFromLRU(0, &evicted, SINGLE_TOUCH);
  }
  cleanup_claimed_.store(false, std::memory_order_release);
}

template <class Fits>
void ConcurrentLRUCache::EvictWhile(
    ConcurrentLRUSubCache* sc, const Fits& fits, ConcurrentLRUHandleDeleter* deleted) {
  for (uint32_t steps = 0; steps < evict_max_steps_ && !fits() && !sc->IsLRUEmpty(); ++steps) {
    H* e = sc->Oldest();
    const uint32_t meta = e->meta.load(std::memory_order_acquire);
    DCHECK(meta & kInCache);
    if (ExternalRefs(meta) > 0 || e->referenced.load(std::memory_order_relaxed)) {
      // Pinned, or used since its last move (second chance). MoveToHead clears `referenced`.
      sc->MoveToHead(e);
      continue;
    }
    sc->LRU_Remove(e);
    table_.Remove(e->key(), e->hash);
    // No external references, and none can be added while we hold the exclusive lock (rule 3).
    e->meta.store(0, std::memory_order_release);
    sc->DecrementUsage(e->charge);
    deleted->Add(e);
  }
}

void ConcurrentLRUCache::EvictFromLRU(
    size_t charge, ConcurrentLRUHandleDeleter* deleted, SubCacheType type) {
  auto* sc = GetSubCache(type);
  const size_t capacity = GetSubCacheCapacity(type);
  EvictWhile(sc, [sc, charge, capacity] { return sc->Usage() + charge <= capacity; }, deleted);
  UpdateOverCapacity();
}

void ConcurrentLRUCache::EvictMultiTouchOverShare(
    size_t charge, ConcurrentLRUHandleDeleter* deleted) {
  EvictWhile(
      &multi_touch_sub_cache_,
      [this, charge] {
        return multi_touch_sub_cache_.Usage() <= multi_touch_share_ ||
               TotalUsage() + charge <= total_capacity_;
      },
      deleted);
}

void ConcurrentLRUCache::UpdateOverCapacity() {
  const bool over =
      single_touch_sub_cache_.Usage() > GetSubCacheCapacity(SINGLE_TOUCH) ||
      multi_touch_sub_cache_.Usage() > GetSubCacheCapacity(MULTI_TOUCH);
  if (over_capacity_.load(std::memory_order_relaxed) != over) {
    over_capacity_.store(over, std::memory_order_relaxed);
  }
}

size_t ConcurrentLRUCache::Evict(size_t required) {
  ConcurrentLRUHandleDeleter evicted(metrics_.get());
  {
    absl::MutexLock l(&mutex_);
    auto enough = [&evicted, required] { return evicted.TotalCharge() >= required; };
    // Like Insert, evict multi touch entries above the multi touch share before single touch ones.
    if (CanOverflow(MULTI_TOUCH)) {
      EvictWhile(
          &multi_touch_sub_cache_,
          [this, &enough] {
            return enough() || multi_touch_sub_cache_.Usage() <= multi_touch_share_;
          },
          &evicted);
    }
    for (auto* sub_cache : {&single_touch_sub_cache_, &multi_touch_sub_cache_}) {
      EvictWhile(sub_cache, enough, &evicted);
    }
    UpdateOverCapacity();
  }
  return evicted.TotalCharge();
}

Status ConcurrentLRUCache::Insert(
    const Slice& key, uint32_t hash, const QueryId query_id, void* value, size_t charge,
    void (*deleter)(const Slice& key, void* value), Cache::Handle** handle,
    Statistics* statistics) {
  if (query_id == kNoCacheQueryId) {
    return STATUS(InvalidArgument, "Inserting to cache when cache is disabled");
  }
  H* e = H::New(key);
  e->value = value;
  e->deleter = deleter;
  e->charge = charge;
  e->hash = hash;
  e->SetQueryId(query_id);
  e->meta.store(kInCache | (handle != nullptr ? 1 : 0), std::memory_order_relaxed);

  ConcurrentLRUHandleDeleter last_reference_list(metrics_.get());
  SubCacheType subcache_type;
  {
    absl::MutexLock l(&mutex_);
    if (FLAGS_cache_single_touch_ratio == 0) {
      e->SetQueryId(kInMultiTouchId);
      subcache_type = MULTI_TOUCH;
    } else if (FLAGS_cache_single_touch_ratio == 1) {
      subcache_type = SINGLE_TOUCH;
    } else {
      subcache_type = table_.GetSubCacheTypeCandidate(e);
    }
    if (subcache_type == SINGLE_TOUCH && CanOverflow(MULTI_TOUCH)) {
      EvictMultiTouchOverShare(charge, &last_reference_list);
    }
    EvictFromLRU(charge, &last_reference_list, subcache_type);
    // The cache might get larger than its capacity if not enough space was freed.
    auto* sub_cache = GetSubCache(subcache_type);
    H* old = table_.Insert(e);
    sub_cache->IncrementUsage(e->charge);
    // Always on a list, even when the caller gets a handle (rule 1).
    sub_cache->LRU_Append(e);
    if (old != nullptr) {
      GetSubCache(old->GetSubCacheType())->LRU_Remove(old);
      Detach(old, &last_reference_list);
    }
    if (handle != nullptr) {
      *handle = reinterpret_cast<Cache::Handle*>(e);
    }
    if (subcache_type == MULTI_TOUCH && FLAGS_cache_single_touch_ratio != 0) {
      // Evict entries from single touch cache if the total size increases. This can happen if
      // single touch entries has overflown and we insert entries directly into the multi touch
      // cache without it going through the single touch cache.
      EvictFromLRU(0, &last_reference_list, SINGLE_TOUCH);
    }
    UpdateOverCapacity();
  }
  if (statistics != nullptr) {
    RecordTick(statistics, BLOCK_CACHE_ADD);
    RecordTick(statistics, BLOCK_CACHE_BYTES_WRITE, charge);
    if (subcache_type == SubCacheType::MULTI_TOUCH) {
      RecordTick(statistics, BLOCK_CACHE_MULTI_TOUCH_BYTES_WRITE, charge);
    } else {
      RecordTick(statistics, BLOCK_CACHE_SINGLE_TOUCH_BYTES_WRITE, charge);
    }
  }
  if (metrics_ != nullptr) {
    if (subcache_type == MULTI_TOUCH) {
      metrics_->multi_touch_cache_usage->IncrementBy(charge);
    } else {
      metrics_->single_touch_cache_usage->IncrementBy(charge);
    }
    metrics_->cache_usage->IncrementBy(charge);
  }
  return Status::OK();
}

void ConcurrentLRUCache::Erase(const Slice& key, uint32_t hash) {
  ConcurrentLRUHandleDeleter deleted(metrics_.get());
  absl::MutexLock l(&mutex_);
  H* e = table_.Remove(key, hash);
  if (e == nullptr) {
    return;
  }
  GetSubCache(e->GetSubCacheType())->LRU_Remove(e);
  Detach(e, &deleted);
  UpdateOverCapacity();
}

template <class ShardType>
class ShardedLRUCache : public Cache {
 private:
  using LRUHandle = typename ShardType::HandleType;

  ShardType* shards_;
  port::Mutex id_mutex_;
  port::Mutex capacity_mutex_;
  uint64_t last_id_;
  size_t num_shard_bits_;
  size_t capacity_;
  size_t space_consumed_ = 0;
  bool strict_capacity_limit_;
  shared_ptr<yb::CacheMetrics> metrics_;

  static inline uint32_t HashSlice(const Slice& s) {
    return Hash(s.data(), s.size(), 0);
  }

  uint32_t Shard(uint32_t hash) {
    // Note, hash >> 32 yields hash in gcc, not the zero we expect!
    return (num_shard_bits_ > 0) ? (hash >> (32 - num_shard_bits_)) : 0;
  }

  bool IsValidQueryId(const QueryId query_id) {
    return query_id >= 0 || query_id == kInMultiTouchId || query_id == kNoCacheQueryId;
  }

 public:
  ShardedLRUCache(size_t capacity, int num_shard_bits,
                  bool strict_capacity_limit)
      : last_id_(0),
        num_shard_bits_(num_shard_bits),
        capacity_(capacity),
        strict_capacity_limit_(strict_capacity_limit),
        metrics_(nullptr) {
    int num_shards = 1 << num_shard_bits_;
    shards_ = new ShardType[num_shards];
    const size_t per_shard = (capacity + (num_shards - 1)) / num_shards;
    for (int s = 0; s < num_shards; s++) {
      shards_[s].SetStrictCapacityLimit(strict_capacity_limit);
      shards_[s].SetCapacity(per_shard);
    }
  }

  virtual ~ShardedLRUCache() {
    delete[] shards_;
  }

  void SetCapacity(size_t capacity) override {
    int num_shards = 1 << num_shard_bits_;
    const size_t per_shard = (capacity + (num_shards - 1)) / num_shards;
    MutexLock l(&capacity_mutex_);
    for (int s = 0; s < num_shards; s++) {
      shards_[s].SetCapacity(per_shard);
    }
    capacity_ = capacity;
  }

  yb::Result<bool> ConsumeSpace(size_t bytes, ReservationMode mode) override {
    int num_shards = 1 << num_shard_bits_;
    const size_t per_shard = (bytes + (num_shards - 1)) / num_shards;
    MutexLock l(&capacity_mutex_);
    const bool within_capacity = bytes <= SubtractOrZero(capacity_, space_consumed_);
    if (!within_capacity && mode == ReservationMode::kStrict) {
      return STATUS(TryAgain, "Block cache reservation would exceed capacity");
    }
    space_consumed_ += bytes;
    for (int s = 0; s < num_shards; s++) {
      shards_[s].ConsumeSpace(per_shard);
    }
    return within_capacity;
  }

  void ReleaseSpace(size_t bytes) override {
    int num_shards = 1 << num_shard_bits_;
    const size_t per_shard = (bytes + (num_shards - 1)) / num_shards;
    MutexLock l(&capacity_mutex_);
    space_consumed_ = SubtractOrZero(space_consumed_, bytes);
    for (int s = 0; s < num_shards; s++) {
      shards_[s].ReleaseSpace(per_shard);
    }
  }

  virtual Status Insert(const Slice& key, const QueryId query_id, void* value, size_t charge,
                        void (*deleter)(const Slice& key, void* value),
                        Handle** handle, Statistics* statistics) override {
    DCHECK(IsValidQueryId(query_id));
    // Queries with no cache query ids are not cached.
    if (query_id == kNoCacheQueryId) {
      return Status::OK();
    }
    const uint32_t hash = HashSlice(key);
    return shards_[Shard(hash)].Insert(key, hash, query_id, value, charge, deleter,
                                       handle, statistics);
  }

  size_t Evict(size_t bytes_to_evict) override {
    auto num_shards = 1ULL << num_shard_bits_;
    size_t total_evicted = 0;
    // Start at random shard.
    auto index = Shard(yb::RandomUniformInt<uint32_t>());
    for (size_t i = 0; bytes_to_evict > total_evicted && i != num_shards; ++i) {
      total_evicted += shards_[index].Evict(bytes_to_evict - total_evicted);
      index = (index + 1) & (num_shards - 1);
    }
    return total_evicted;
  }

  Handle* Lookup(const Slice& key, const QueryId query_id, Statistics* statistics) override {
    DCHECK(IsValidQueryId(query_id));
    if (query_id == kNoCacheQueryId) {
      return nullptr;
    }
    const uint32_t hash = HashSlice(key);
    return shards_[Shard(hash)].Lookup(key, hash, query_id, statistics);
  }

  void Release(Handle* handle) override {
    LRUHandle* h = reinterpret_cast<LRUHandle*>(handle);
    shards_[Shard(h->hash)].Release(handle);
  }

  void Erase(const Slice& key) override {
    const uint32_t hash = HashSlice(key);
    shards_[Shard(hash)].Erase(key, hash);
  }

  void* Value(Handle* handle) override {
    return reinterpret_cast<LRUHandle*>(DCHECK_NOTNULL(handle))->value;
  }

  uint64_t NewId() override {
    MutexLock l(&id_mutex_);
    return ++(last_id_);
  }

  size_t GetCapacity() const override { return capacity_; }

  bool HasStrictCapacityLimit() const override {
    return strict_capacity_limit_;
  }

  size_t GetUsage() const override {
    // We will not lock the cache when getting the usage from shards.
    int num_shards = 1 << num_shard_bits_;
    size_t usage = 0;
    for (int s = 0; s < num_shards; s++) {
      usage += shards_[s].GetUsage();
    }
    return usage;
  }

  size_t GetUsage(Handle* handle) const override {
    return reinterpret_cast<LRUHandle*>(handle)->charge;
  }

  size_t GetPinnedUsage() const override {
    // We will not lock the cache when getting the usage from shards.
    int num_shards = 1 << num_shard_bits_;
    size_t usage = 0;
    for (int s = 0; s < num_shards; s++) {
      usage += shards_[s].GetPinnedUsage();
    }
    return usage;
  }

  SubCacheType GetSubCacheType(Handle* e) const override {
    LRUHandle* h = reinterpret_cast<LRUHandle*>(e);
    return h->GetSubCacheType();
  }

  void DisownData() override {
    shards_ = nullptr;
  }

  virtual void ApplyToAllCacheEntries(void (*callback)(void*, size_t),
                                      bool thread_safe) override {
    int num_shards = 1 << num_shard_bits_;
    for (int s = 0; s < num_shards; s++) {
      shards_[s].ApplyToAllCacheEntries(callback, thread_safe);
    }
  }

  virtual void SetMetrics(const scoped_refptr<yb::MetricEntity>& entity) override {
    int num_shards = 1 << num_shard_bits_;
    metrics_ = std::make_shared<yb::CacheMetrics>(entity);
    for (int s = 0; s < num_shards; s++) {
      shards_[s].SetMetrics(metrics_);
    }
  }

  virtual std::vector<std::pair<size_t, size_t>> TEST_GetIndividualUsages() override {
    std::vector<std::pair<size_t, size_t>> cache_sizes;
    cache_sizes.reserve(1 << num_shard_bits_);

    for (int i = 0; i < 1 << num_shard_bits_; ++i) {
      cache_sizes.emplace_back(shards_[i].TEST_GetIndividualUsages());
    }
    return cache_sizes;
  }
};

}  // end anonymous namespace

shared_ptr<Cache> NewLRUCache(size_t capacity) {
  return NewLRUCache(capacity, kSharedLRUCacheDefaultNumShardBits, false);
}

shared_ptr<Cache> NewLRUCache(size_t capacity, int num_shard_bits) {
  return NewLRUCache(capacity, num_shard_bits, false);
}

shared_ptr<Cache> NewLRUCache(size_t capacity, int num_shard_bits,
                              bool strict_capacity_limit) {
  if (num_shard_bits > kSharedLRUCacheMaxNumShardBits) {
    return nullptr;  // the cache cannot be sharded into too many fine pieces
  }
  // ConcurrentLRUCache does not track pinned usage, which strict capacity limit needs.
  if (FLAGS_TEST_lru_cache_use_concurrent_shard && !strict_capacity_limit) {
    return NewConcurrentLRUCache(capacity, num_shard_bits);
  }
  return std::make_shared<ShardedLRUCache<LRUCache>>(capacity, num_shard_bits,
                                                     strict_capacity_limit);
}

shared_ptr<Cache> NewConcurrentLRUCache(size_t capacity, int num_shard_bits) {
  if (num_shard_bits > kSharedLRUCacheMaxNumShardBits) {
    return nullptr;
  }
  return std::make_shared<ShardedLRUCache<ConcurrentLRUCache>>(
      capacity, num_shard_bits, false /* strict_capacity_limit */);
}

shared_ptr<Cache> NewCacheOfConfiguredType(
    size_t capacity, int num_shard_bits, size_t hyper_clock_estimated_entry_charge,
    size_t hyper_clock_min_avg_entry_charge) {
  if (FLAGS_db_block_cache_type == "hyper_clock") {
    return NewHyperClockCache(
        capacity, num_shard_bits, /* strict_capacity_limit= */ false,
        hyper_clock_estimated_entry_charge, hyper_clock_min_avg_entry_charge);
  }
  if (FLAGS_db_block_cache_type == "concurrent_lru") {
    return NewConcurrentLRUCache(capacity, num_shard_bits);
  }
  return NewLRUCache(capacity, num_shard_bits);
}

}  // namespace rocksdb
