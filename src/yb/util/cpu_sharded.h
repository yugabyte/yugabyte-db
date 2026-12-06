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

#pragma once

#include <absl/synchronization/mutex.h>

#include <memory>
#include <type_traits>

#include "yb/gutil/port.h"
#include "yb/gutil/sysinfo.h"
#include "yb/gutil/thread_annotations.h"

namespace yb {

// Number of shards for state that threads on all CPUs update: flag_value if it is not zero, else an
// eighth of the effective CPUs, at least 1 and at most 64. Up to 8 CPUs share a shard, which keeps
// contention low while the per object cost of the shards stays bounded.
size_t NumCpuShards(size_t flag_value);

// Base of a CpuSharded shard: cache line aligned, with its own mutex that the shard's methods use.
class alignas(CACHELINE_SIZE) CpuShard {
 public:
  absl::Mutex& mutex() const RETURN_CAPABILITY(mutex_) {
    return mutex_;
  }

 protected:
  mutable absl::Mutex mutex_;
};

// Shards, derived from CpuShard, that threads pick by the CPU they run on, so threads on different
// CPUs rarely contend on a lock or a cache line. Locking the object itself locks all shards, in
// index order, for code that needs a consistent view of them.
template <class Shard>
class CAPABILITY("mutex") CpuSharded {
  static_assert(std::is_base_of_v<CpuShard, Shard>);

 public:
  explicit CpuSharded(size_t num_shards)
      : num_shards_(num_shards), shards_(new Shard[num_shards]) {}

  size_t CurrentShardIndex() const {
    return base::CurrentCpuShardIndex(num_shards_);
  }

  Shard& shard(size_t index) {
    return shards_[index];
  }

  // The analysis cannot tie the loop's shard mutexes to this object's capability.
  void lock() ACQUIRE() NO_THREAD_SAFETY_ANALYSIS {
    for (size_t i = 0; i != num_shards_; ++i) {
      shards_[i].mutex().Lock();
    }
  }

  void unlock() RELEASE() NO_THREAD_SAFETY_ANALYSIS {
    for (size_t i = num_shards_; i-- > 0;) {
      shards_[i].mutex().Unlock();
    }
  }

  // Calls f(Shard&) for each shard, taking no locks.
  template <class F>
  void ForEach(const F& f) {
    for (size_t i = 0; i != num_shards_; ++i) {
      f(shards_[i]);
    }
  }

 private:
  const size_t num_shards_;
  std::unique_ptr<Shard[]> shards_;
};

} // namespace yb
