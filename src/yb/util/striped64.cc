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

#include <atomic>
#include <random>

#include "yb/gutil/port.h"

#include "yb/gutil/sysinfo.h"

#include "yb/util/logging.h"
#include "yb/util/monotime.h"
#include "yb/util/striped64.h"

namespace yb {

namespace {

const size_t kNumCpus = base::RawNumCPUs();

size_t ComputeNumCells() {
  size_t n = 1;
  // Calculate the size. Nearest power of two >= NCPU.
  // Also handle a negative NCPU, can happen if sysconf name is unknown
  while (kNumCpus > n) {
    n <<= 1;
  }
  return n;
}

const size_t kNumCells = ComputeNumCells();
const uint64_t kCellMask = kNumCells - 1;

thread_local uint64_t thread_hashcode_ = 0;

uint64_t GetThreadHashcode() {
  if (PREDICT_FALSE(thread_hashcode_ == 0)) {
    std::mt19937_64 random(MonoTime::Now().GetDeltaSince(MonoTime::Min()).ToNanoseconds());
    const uint64_t hash = random();
    thread_hashcode_ = (hash == 0) ? 1 : hash;  // Avoid zero to allow xorShift rehash
  }
  return thread_hashcode_;
}

} // namespace

Striped64::Cell* const Striped64::kCellsLocked = reinterpret_cast<Striped64::Cell*>(-1L);

Striped64::~Striped64() {
  if (auto* cells = cells_.load(std::memory_order_acquire); cells && cells != kCellsLocked) {
    delete [] cells;
  }
}

void Striped64::IncrementBy(int64_t x) {
  // Use hash table if present. If that fails, call RetryUpdate to rehash and retry.
  // If no hash table, try to CAS the base counter. If that fails, RetryUpdate to init the table.
  if (auto* cells = cells_.load(std::memory_order_acquire); cells && cells != kCellsLocked) {
    Cell* cell = &(cells[GetThreadHashcode() & kCellMask]);
    DCHECK_EQ(0, reinterpret_cast<const uintptr_t>(cell) & (sizeof(Cell) - 1))
        << "unaligned Cell not allowed for Striped64";
    int64_t old = cell->value_.load(std::memory_order_relaxed);
    if (!cell->value_.compare_exchange_weak(old, old + x)) {
      // When we hit a hash table contention, signal RetryUpdate to rehash.
      RetryUpdate(x, Rehash::kRehash);
    }
  } else {
    int64_t b = base_.load(std::memory_order_relaxed);
    if (!base_.compare_exchange_weak(b, b + x)) {
      // Attempt to initialize the table. No need to rehash since the contention was for the
      // base counter, not the hash table.
      RetryUpdate(x, Rehash::kNoRehash);
    }
  }
}

int64_t Striped64::Value() const {
  int64_t sum = base_.load(std::memory_order_relaxed);
  if (auto* cells = cells_.load(std::memory_order_acquire); cells && cells != kCellsLocked) {
    for (size_t i = 0; i < kNumCells; ++i) {
      sum += cells_[i].value_.load(std::memory_order_relaxed);
    }
  }
  return sum;
}

void Striped64::RetryUpdate(int64_t x, Rehash contention) {
  uint64_t h = GetThreadHashcode();
  // There are three operations in this loop.
  //
  // 1. Try to add to the Cell hash table entry for the thread if the table exists.
  //    When there's contention, rehash to try a different Cell.
  // 2. Try to initialize the hash table.
  // 3. Try to update the base counter.
  //
  // These are predicated on successful CAS operations, which is why it's all wrapped in an
  // infinite retry loop.
  while (true) {
    auto* cells = cells_.load(std::memory_order_acquire);
    if (cells && cells != kCellsLocked) {
      if (contention == Rehash::kRehash) {
        // CAS failed already, rehash before trying to increment.
        contention = Rehash::kNoRehash;
      } else {
        Cell *cell = &(cells_[h & kCellMask]);
        int64_t v = cell->value_.load(std::memory_order_relaxed);
        if (cell->value_.compare_exchange_weak(v, v + x)) {
          // Successfully CAS'd the corresponding cell, done.
          break;
        }
      }
      // Rehash since we failed to CAS, either previously or just now.
      h ^= h << 13;
      h ^= h >> 17;
      h ^= h << 5;
    } else if (!cells && cells_.compare_exchange_weak(cells, kCellsLocked)) {
      cells_.store(new Cell[kNumCells], std::memory_order_release);
    } else {
      // Fallback to adding to the base value.
      // Means the table wasn't initialized or we failed to init it.
      int64_t v = base_.load(std::memory_order_relaxed);
      if (base_.compare_exchange_weak(v, v + x)) {
        break;
      }
    }
  }
  // Record index for next time
  thread_hashcode_ = h;
}

void Striped64::Reset(int64_t value) {
  Cell* c;
  do {
    c = cells_.load(std::memory_order_acquire);
  } while (c == kCellsLocked);
  if (c) {
    for (size_t i = 0; i < kNumCells; i++) {
      c[i].value_.store(0, std::memory_order_relaxed);
    }
  }
  base_.store(value, std::memory_order_relaxed);
}

} // namespace yb
