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

// Block cache Lookup + Release throughput for each --db_block_cache_type: lru (cache:0),
// concurrent_lru (cache:1) and hyper_clock (cache:2).

#include <benchmark/benchmark.h>

#include <memory>
#include <string>
#include <vector>

#include "yb/rocksdb/cache.h"
#include "yb/rocksdb/util/coding.h"

#include "yb/util/status_log.h"

namespace rocksdb {
namespace {

constexpr size_t kCharge = 4096;

void NoopDeleter(const Slice&, void*) {}

std::shared_ptr<Cache> cache;
std::vector<std::string> keys;

// Keys shaped like block cache keys: a 16-byte file prefix and a varint offset.
std::string BlockKey(uint64_t n) {
  std::string key(16, 'p');
  PutVarint64(&key, n * kCharge);
  return key;
}

// Thread 0 sets up before the timing loop and tears down after it. The benchmark library starts
// and ends the loop on all threads together, so the others see the cache.
void SetUp(const benchmark::State& state, size_t num_keys, size_t capacity_keys) {
  if (state.thread_index() != 0) {
    return;
  }
  constexpr int kNumShardBits = 4;
  const size_t capacity = capacity_keys * kCharge;
  switch (state.range(0)) {
    case 0: cache = NewLRUCache(capacity, kNumShardBits); break;
    case 1: cache = NewConcurrentLRUCache(capacity, kNumShardBits); break;
    default: cache = NewHyperClockCache(capacity, kNumShardBits); break;
  }
  keys.clear();
  for (size_t i = 0; i < num_keys; ++i) {
    keys.push_back(BlockKey(i));
  }
  for (size_t i = 0; i < std::min(num_keys, capacity_keys); ++i) {
    // Straight into multi touch, where hot blocks read by many queries end up.
    CHECK_OK(cache->Insert(keys[i], kInMultiTouchId, nullptr, kCharge, &NoopDeleter));
  }
}

void TearDown(const benchmark::State& state) {
  if (state.thread_index() == 0) {
    cache.reset();
  }
}

uint64_t NextRandom(uint64_t* x) {
  *x ^= *x << 13;
  *x ^= *x >> 7;
  *x ^= *x << 17;
  return *x;
}

// Every key is cached. With 8 keys, all threads hit a few entries in a few shards (issue #37920's
// microbenchmark is 32 threads on 8 hot keys). With 100000, threads rarely meet.
void BM_LookupRelease(benchmark::State& state) {
  const size_t num_keys = state.range(1);
  // Room to spare in every shard, so that keys hashing to the same shard never evict each other.
  SetUp(state, num_keys, std::max<size_t>(num_keys * 2, 1024));
  uint64_t x = 0x9E3779B97F4A7C15ULL * (state.thread_index() + 1);
  for (auto _ : state) {
    Cache::Handle* h = cache->Lookup(keys[NextRandom(&x) % num_keys], 1 /* query_id */);
    CHECK(h != nullptr);
    cache->Release(h);
  }
  state.SetItemsProcessed(state.iterations());
  TearDown(state);
}
BENCHMARK(BM_LookupRelease)
    ->ArgNames({"cache", "keys"})
    ->ArgsProduct({{0, 1, 2}, {8, 100000}})
    ->ThreadRange(1, 64)
    ->UseRealTime();

// Half the keys fit, so about half the reads miss and insert, and Insert's eviction walk runs
// under the exclusive lock while other threads hit.
void BM_LookupOrInsert(benchmark::State& state) {
  constexpr size_t kKeys = 100000;
  SetUp(state, kKeys, kKeys / 2);
  uint64_t x = 0x9E3779B97F4A7C15ULL * (state.thread_index() + 1);
  for (auto _ : state) {
    const auto& key = keys[NextRandom(&x) % kKeys];
    Cache::Handle* h = cache->Lookup(key, 1 /* query_id */);
    if (h != nullptr) {
      cache->Release(h);
    } else {
      CHECK_OK(cache->Insert(key, kInMultiTouchId, nullptr, kCharge, &NoopDeleter));
    }
  }
  state.SetItemsProcessed(state.iterations());
  TearDown(state);
}
BENCHMARK(BM_LookupOrInsert)
    ->ArgNames({"cache"})
    ->DenseRange(0, 2)
    ->ThreadRange(1, 64)
    ->UseRealTime();

} // namespace
} // namespace rocksdb
