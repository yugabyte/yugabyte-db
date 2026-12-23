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

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <queue>
#include <vector>

#include "yb/gutil/thread_annotations.h"

#include "yb/util/cpu_sharded.h"
#include "yb/util/result.h"

namespace yb::tablet {

// A shard of TransactionParticipant's running requests: the requests that registered on CPUs that
// map to this shard.
class RunningRequestsShard : public CpuShard {
 public:
  // Adds the id that allocate_id returns. allocate_id runs under the shard lock, so:
  // - MinRunningRequest, which scans the shards one by one, either sees the id or scanned this
  //   shard before the id was allocated, i.e. the id is not less than any cleanup entry's
  //   request_id taken before the scan. Allocated outside the lock, the id could be missed by
  //   the scan and the cleanup could remove a transaction that the request still uses.
  // - allocate_id's check of running_requests_closed_, which is set with all shard locks held,
  //   keeps requests from registering once the participant is closed.
  template <class F>
  Result<int64_t> Register(const F& allocate_id) EXCLUDES(mutex_) {
    absl::MutexLock lock(&mutex_);
    // Set before the id is allocated, so a HasRunning that returns false precedes the
    // allocation: the request registers after the check that RemoveUnlocked makes.
    // seq_cst is required, see has_running_.
    has_running_.store(true, std::memory_order_seq_cst);
    auto result = allocate_id();
    if (!result.ok()) {
      has_running_.store(!running_.empty(), std::memory_order_seq_cst);
      return result;
    }
    running_.push_back(*result);
    return result;
  }

  enum class UnregisterResult {
    // An earlier request of the shard is still running, so its first running request is the same.
    kEarlierRunning,
    // The first running request advanced.
    kAdvanced,
    // No running request is left.
    kEmpty,
  };

  UnregisterResult Unregister(int64_t request) EXCLUDES(mutex_);

  // The first running request, or int64_t max when there is none.
  int64_t MinRunning() EXCLUDES(mutex_);

  // Lock free, since RemoveUnlocked checks it on every applied transaction.
  bool HasRunning() const {
    return has_running_.load(std::memory_order_seq_cst);
  }

  // The caller holds all shard locks through CpuSharded::lock(), which the analysis cannot tie
  // to mutex_.
  bool HasRunningUnlocked() NO_THREAD_SAFETY_ANALYSIS {
    return !running_.empty();
  }

 private:
  // Whether running_ is not empty. Written under mutex_, but loaded without it by
  // TransactionParticipant::Impl. seq_cst is required here and on cleanup_request_bound_, closing_
  // and request_serial_, since each side stores and then loads what the other side stores, which
  // acquire/release does not order:
  // - A registering request stores true, allocates its id, then reads the DB. An apply writes the
  //   regular DB, then RemoveUnlocked stores max to cleanup_request_bound_ and loads has_running_.
  //   If it loads false, it removes the transaction at once, so the request must see the applied
  //   records. The DB accesses are not seq_cst: the fetch_add in NextRequestId keeps the reads
  //   after the store of true, and the store of max keeps the load after the writes.
  // - A completing request stores false, then loads cleanup_request_bound_. Either RemoveUnlocked
  //   loads false, or the request sees the raised bound and runs the cleanup.
  // - A completing request stores false, then loads closing_. StartShutdown sets closing_, then
  //   CompleteShutdown loads has_running_. Either it loads false, or the request notifies it.
  std::atomic<bool> has_running_{false};
  // Ids of running requests, stored in increasing order.
  std::deque<int64_t> running_ GUARDED_BY(mutex_);
  // Ids of complete requests, minimal request is on top.
  // Contains only ids greater than first running request id, otherwise entry is removed
  // from both collections.
  std::priority_queue<int64_t, std::vector<int64_t>, std::greater<void>> complete_
      GUARDED_BY(mutex_);
};

}  // namespace yb::tablet
