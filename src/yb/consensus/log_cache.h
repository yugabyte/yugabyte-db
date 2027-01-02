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

#pragma once

#include <pthread.h>
#include <sys/types.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

#include <boost/container/small_vector.hpp>
#include <gtest/gtest_prod.h>

#include "yb/common/opid.h"

#include "yb/consensus/consensus_fwd.h"
#include "yb/consensus/consensus_types.pb.h"
#include "yb/consensus/log_fwd.h"
#include "yb/consensus/log_util.h"

#include "yb/gutil/macros.h"

#include "yb/util/locks.h"
#include "yb/util/metrics_fwd.h"
#include "yb/util/monotime.h"
#include "yb/util/restart_safe_clock.h"
#include "yb/util/status_callback.h"
#include "yb/util/trace.h"

namespace yb {

class MemTracker;
class MetricEntity;
class OpIdPB;

namespace consensus {

class ReplicateMsg;

struct ReadOpsResult {
  ReplicateMsgs messages;
  OpId preceding_op;
  HaveMoreMessages have_more_messages = HaveMoreMessages::kFalse;
  int64_t read_from_disk_size = 0;
};

struct XClusterReadOpsResult {
  ReadOpsResult result;
  int64_t majority_replicated_index;
};

// Write-through cache for the log.
//
// This stores a set of log messages by their index. New operations can be appended to the end as
// they are written to the log. Readers fetch entries that were explicitly appended, or they can
// fetch older entries which are asynchronously fetched from the disk.
class LogCache {
 public:
  LogCache(const scoped_refptr<MetricEntity>& metric_entity,
           const log::LogPtr& log,
           const std::shared_ptr<MemTracker>& server_tracker,
           const std::string& local_uuid,
           const std::string& tablet_id);
  ~LogCache();

  static std::shared_ptr<MemTracker> GetServerMemTracker(
      const std::shared_ptr<MemTracker>& server_tracker);

  // Initialize the cache.
  //
  // 'preceding_op' is the current latest op. The next AppendOperation() call must follow this op.
  //
  // Requires that the cache is empty.
  void Init(const OpIdPB& preceding_op);

  // Read operations from the log, following 'after_op_index'.
  //
  // If such an op exists in the log, an OK result will always include at least one operation.  Note
  // that even if such an op exists, if obey_memory_limit is set and reading in that op would have
  // required reading past the log reader memory limit, then status Busy will be returned instead.
  //
  // The result will be limited by the available log reader memory if obey_memory_limit is set.  It
  // will also be limited such that the total ByteSize() of the returned ops is less than
  // max_size_bytes, unless that would result in an empty result, in which case one over-size op is
  // allowed.
  //
  // The OpId that precedes the returned ops is returned in *preceding_op.  The index of this OpId
  // will match 'after_op_index'.
  //
  // If the ops being requested are not available in the log, this will synchronously read these ops
  // from disk.  Therefore, this function may take a substantial amount of time and should not be
  // called with important locks held, etc.
  Result<ReadOpsResult> ReadOps(
      int64_t after_op_index, size_t max_size_bytes, log::ObeyMemoryLimit obey_memory_limit);

  // Same as above but also includes a 'to_op_index' parameter which will be used to limit results
  // until 'to_op_index' (inclusive).  If deadline expires then no ops may be returned even if at
  // least one op exists in the log.
  //
  // If 'to_op_index' is 0, then all operations after 'after_op_index' will be included.
  //
  // If caller already knows the op at after_op_index, pass it in and we can skip LookupOpId.
  // We still do LookupOpId when that op is not known or doesn't match, e.g first xCluster/CDC
  // read where checkpoint index 0 gets remapped to the earliest retained log index.
  Result<ReadOpsResult> ReadOps(
      int64_t after_op_index,
      int64_t to_op_index,
      size_t max_size_bytes,
      log::ObeyMemoryLimit obey_memory_limit,
      CoarseTimePoint deadline = CoarseTimePoint::max(),
      bool fetch_single_entry = false,
      const OpId* known_preceding_op = nullptr);

  // Append the operations into the log and the cache.  When the messages have completed writing
  // into the on-disk log, fires 'callback'.
  //
  // If the cache memory limit is exceeded, the entries may no longer be in the cache when the
  // callback fires.
  //
  // Returns non-OK if the Log append itself fails.
  Status AppendOperations(const ReplicateMsgs& msgs, const yb::OpId& committed_op_id,
                          RestartSafeCoarseTimePoint batch_mono_time,
                          const StatusCallback& callback);

  // Return true if an operation with the given index has been written through the cache. The
  // operation may not necessarily be durable yet -- it could still be en route to the log.
  bool HasOpBeenWritten(int64_t log_index) const;

  // Evict any operations with op index <= 'index'.
  size_t EvictThroughOp(
      int64_t index, int64_t bytes_to_evict = std::numeric_limits<int64_t>::max());

  // Return the number of bytes of memory currently in use by the cache.
  int64_t BytesUsed() const;

  int64_t num_cached_ops() const;

  // See Log::EarliestOpIndex.
  Result<int64_t> earliest_op_index() const;

  // See Log::MinAnchorableIndex.
  Result<int64_t> min_anchorable_index() const;

  Result<HybridTime> GetMinStartTimeRunningTxnsFromSegmentFooter(int64_t segment_number) const;

  Result<int64_t> GetMaxReplicateIndexFromSegmentFooter(int64_t segment_number) const;

  int64_t GetActiveSegmentNumber() const;

  // Whether GC has removed the WAL segment. The log index can still map ops to such a segment.
  Result<bool> IsSegmentGCed(int64_t segment_number) const;

  // Dump the current contents of the cache to the log.
  void DumpToLog() const;

  // Dumps the contents of the cache to the provided string vector.
  void DumpToStrings(std::vector<std::string>* lines) const;

  void DumpToHtml(std::ostream& out) const;

  std::string StatsString() const;

  std::string ToString() const;

  // Look up the OpId for the given operation index.  If it is not in the cache, this consults the
  // on-disk log index and thus may take a non-trivial amount of time due to IO.
  //
  // Returns "Incomplete" if the op has not yet been written.
  // Returns "NotFound" if the op has been GCed.
  // Returns another bad Status if the log index fails to load (eg. due to an IO error).
  Result<yb::OpId> LookupOpId(int64_t op_index) const;

  Result<int64_t> LookupOpWalSegmentNumber (int64_t op_index) const;

  // Start memory tracking of following operations in case they are still present in cache.
  void TrackOperationsMemory(const OpIds& op_ids);

  Result<OpId> TEST_GetLastOpIdWithType(int64_t max_allowed_index, OperationType op_type);

 private:
  FRIEND_TEST(LogCacheTest, TestAppendAndGetMessages);
  FRIEND_TEST(LogCacheTest, TestGlobalMemoryLimitMB);
  FRIEND_TEST(LogCacheTest, TestGlobalMemoryLimitPercentage);
  FRIEND_TEST(LogCacheTest, TestReplaceMessages);
  friend class LogCacheTest;

  // An entry in the cache.
  struct CacheEntry {
    ReplicateMsgPtr msg;
    // The cached value of msg->SpaceUsedLong(). This method is expensive
    // to compute, so we compute it only once upon insertion.
    size_t mem_usage = 0;

    // Did we start memory tracking for this entry.
    bool tracked = false;
  };

  using ReplicateMsgVector = boost::container::small_vector<ReplicateMsgPtr, 8>;

  // Try to evict the oldest operations from the queue, stopping either when
  // 'bytes_to_evict' bytes have been evicted, or the op with index
  // 'stop_after_index' has been evicted, whichever comes first.
  size_t EvictSomeUnlocked(int64_t stop_after_index,
      int64_t bytes_to_evict,
      ReplicateMsgVector* evicted_messages) REQUIRES(lock_);

  // Update metrics and MemTracker to account for the removal of the
  // given message.
  void AccountForMessageRemovalUnlocked(const CacheEntry& entry) REQUIRES(lock_);

  // Return a string with stats
  std::string StatsStringUnlocked() const;

  std::string ToStringUnlocked() const REQUIRES(lock_);

  std::string LogPrefix() const;

  std::string LogPrefixUnlocked() const REQUIRES(lock_);

  void LogCallback(bool overwrite,
                   int64_t last_idx_in_batch,
                   yb::TracePtr trace,
                   const StatusCallback& user_callback,
                   const Status& log_status);

  struct PrepareAppendResult {
    // Mem required to store provided operations.
    int64_t mem_required = 0;
    // Last idx in batch of provided operations.
    int64_t last_idx_in_batch = -1;
    // If log cache has been overwritten when preparing append.
    bool overwritten_cache = false;
  };

  PrepareAppendResult PrepareAppendOperations(const ReplicateMsgs& msgs);

  log::LogPtr const log_;

  // The UUID of the local peer.
  const std::string local_uuid_;

  // The id of the tablet.
  const std::string tablet_id_;

  const std::string log_prefix_;

  mutable simple_spinlock lock_;

  // An ordered map that serves as the buffer for the cached messages.
  // Maps from log index -> ReplicateMsg
  // An ordered map that serves as the buffer for the cached messages.  Maps from log index ->
  // CacheEntry
  using MessageCache = std::map<int64_t, CacheEntry>;
  MessageCache cache_ GUARDED_BY(lock_);

  // The next log index to append. Each append operation must either start with this log index, or
  // go backward (but never skip forward).
  int64_t next_sequential_op_index_ GUARDED_BY(lock_);

  // Any operation with an index >= min_pinned_op_ may not be evicted from the cache. This is used
  // to prevent ops from being evicted until they successfully have been appended to the underlying
  // log.  Protected by lock_.
  int64_t min_pinned_op_index_ GUARDED_BY(lock_);

  // Number of batches in progress of preparing that have overwritten min_pinned_op_index_.
  int64_t num_batches_overwritten_cache_;

  // Pointer to a parent memtracker for all log caches. This exists to compute server-wide cache
  // size and enforce a server-wide memory limit.  When the first instance of a log cache is
  // created, a new entry is added to MemTracker's static map; subsequent entries merely increment
  // the refcount, so that the parent tracker can be deleted if all log caches are deleted (e.g., if
  // all tablets are deleted from a server, or if the server is shutdown).
  std::shared_ptr<MemTracker> parent_tracker_;

  // A MemTracker for this instance.
  std::shared_ptr<MemTracker> tracker_;

  struct Metrics {
    explicit Metrics(const scoped_refptr<MetricEntity>& metric_entity);

    // Keeps track of the total number of operations in the cache.
    scoped_refptr<AtomicGauge<int64_t>> num_ops;

    // Keeps track of the memory consumed by the cache, in bytes.
    scoped_refptr<AtomicGauge<int64_t>> size;

    scoped_refptr<Counter> disk_reads;
  };
  Metrics metrics_;

  DISALLOW_COPY_AND_ASSIGN(LogCache);
};

} // namespace consensus
} // namespace yb
