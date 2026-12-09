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

#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "yb/consensus/consensus_fwd.h"
#include "yb/consensus/log.fwd.h"
#include "yb/consensus/log_metrics.h"
#include "yb/consensus/log_fwd.h"

#include "yb/gutil/ref_counted.h"

#include "yb/util/locks.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/monotime.h"

namespace yb {

class Env;
struct OpId;

namespace cdc {
class CDCServiceTestMaxRentionTime_TestLogRetentionByOpId_MaxRentionTime_Test;
class CDCServiceTestMinSpace_TestLogRetentionByOpId_MinSpace_Test;
}

namespace log {

// Reads a set of segments from a given path. Segment headers and footers
// are read and parsed, but entries are not.
// This class is thread safe.
class LogReader {
 private:
  class PrivateTag {};

 public:
  ~LogReader();

  LogReader(
      Env* env, const scoped_refptr<LogIndex>& index, std::string log_prefix,
      const scoped_refptr<MetricEntity>& table_metric_entity,
      const scoped_refptr<MetricEntity>& tablet_metric_entity,
      std::shared_ptr<MemTracker> read_wal_mem_tracker, PrivateTag);

  // Opens a LogReader on a specific log directory.
  //
  // 'index' may be nullptr, but if it is, ReadReplicatesInRange() may not be used.
  // 'wal_dir_files' is the listing of 'tablet_wal_path', if the caller has one.
  static Result<LogReaderPtr> Open(
      Env* env, const scoped_refptr<LogIndex>& index, std::string log_prefix,
      const std::string& tablet_wal_path, const scoped_refptr<MetricEntity>& table_metric_entity,
      const scoped_refptr<MetricEntity>& tablet_metric_entity,
      std::shared_ptr<MemTracker> read_wal_mem_tracker,
      const std::vector<std::string>* wal_dir_files = nullptr);

  // Returns the biggest prefix of segments, from the current sequence, guaranteed
  // not to include any replicate messages with indexes >= 'index'.
  Status GetSegmentPrefixNotIncluding(int64_t index, SegmentSequence* segments,
                                      std::string* retention_details = nullptr) const;

  Status GetSegmentPrefixNotIncluding(int64_t index, int64_t cdc_min_replicated_index,
                                      SegmentSequence* segments,
                                      std::string* retention_details = nullptr) const;

  // Whether GC keeps the segment, and so every later one, while `index` is needed.
  static bool SegmentMayHoldIndex(const ReadableLogSegment& segment, int64_t index);

  // Return the minimum replicate index that is retained in the currently available
  // logs. May return -1 if no replicates have been logged.
  int64_t GetMinReplicateIndex() const;

  // Return a readable segment with the given sequence number, or NotFound error if it
  // cannot be found (e.g. if it has already been GCed).
  Result<scoped_refptr<ReadableLogSegment>> GetSegmentBySequenceNumber(int64_t seq) const;

  // Returns the age in seconds (based on the close timestamp) of the segment with the given
  // sequence number, or std::nullopt if unknown (segment not found, no footer, or no close
  // timestamp).
  std::optional<int64_t> GetSegmentCloseAgeSecs(int64_t segment_seq_num) const;

  // Copies a snapshot of the current sequence of segments into 'segments'.
  // 'segments' will be cleared first.
  Status GetSegmentsSnapshot(SegmentSequence* segments) const;

  // Reads all ReplicateMsgs from 'starting_at' to 'up_to' both inclusive.
  // The caller takes ownership of the returned ReplicateMsg objects.
  //
  // Will attempt to read no more than 'max_bytes_to_read', unless it is set to
  // LogReader::kNoSizeLimit.  If the size limit would prevent reading any operations at all, then
  // will read exactly one operation.  Exception: if obey_memory_limit is true then may fail to read
  // even one operation if doing so would exceed the log reader memory tracker limit; returns Busy
  // in that case.
  //
  // Requires that a LogIndex was passed into LogReader::Open().
  // Requires up_to operation index to be Raft-committed, otherwise might return NotFound error if
  // Raft operation at up_to index will be rewritten (due to term change).
  //
  // The parameters starting_op_segment_seq_num, modified_schema, schema_version are used to read
  // appropriate schema corresponding to the from_op_id in the segment header or from the segment
  // itself if there is a DDL log.
  Status ReadReplicatesInRange(
      const int64_t starting_at,
      const int64_t up_to,
      int64_t max_bytes_to_read,
      ObeyMemoryLimit obey_memory_limit,
      consensus::ReplicateMsgs* replicates,
      int64_t* starting_op_segment_seq_num,
      CoarseTimePoint deadline = CoarseTimePoint::max()) const;

  static const int64_t kNoSizeLimit;

  // Look up the OpId for the given operation index.
  // Returns a bad Status if the log index fails to load (eg. due to an IO error).
  // Returns NotFound if there is no index entry for such op_index or if Raft operation at op_index
  // will be rewritten due to term change.
  Result<yb::OpId> LookupOpId(int64_t op_index) const;
  Result<int64_t> LookupOpWalSegmentNumber(int64_t op_index) const;

  // Returns the number of segments.
  size_t num_segments() const;

  std::string ToString() const;

  const std::string& LogPrefix() const {
    return log_prefix_;
  }

  // Returns NotFound if there is no index entry for such op_index or if Raft operation at op_index
  // will be rewritten due to term change.
  // If segment is set, just lazily load index from the segment.
  Result<LogIndexEntry> GetIndexEntry(
      int64_t op_index, ReadableLogSegment* segment = nullptr) const;
  Result<LogIndexEntry> DoGetIndexEntry(
      int64_t op_index, ReadableLogSegment* segment = nullptr) const;

  Result<LogIndexEntry> TEST_GetIndexEntry(int64_t index) const;

 private:
  FRIEND_TEST(cdc::CDCServiceTestMaxRentionTime, TestLogRetentionByOpId_MaxRentionTime);
  FRIEND_TEST(cdc::CDCServiceTestMinSpace, TestLogRetentionByOpId_MinSpace);
  FRIEND_TEST(LogTest, TestLogReader);
  FRIEND_TEST(LogTest, TestReadLogWithReplacedReplicates);
  friend class Log;
  friend class LogTest;

  enum State {
    kLogReaderInitialized,
    kLogReaderReading,
    kLogReaderClosed
  };

  // Appends 'segment' to the segments available for read by this reader.
  // Index entries in 'segment's footer will be added to the index.
  // If the segment has no footer it will be scanned so this should not be used
  // for new segments.
  Status AppendSegment(const scoped_refptr<ReadableLogSegment>& segment);

  // Same as above but for segments without any entries.
  // Used by the Log to add "empty" segments. The first such segment becomes the min indexed one.
  Status AppendEmptySegment(const scoped_refptr<ReadableLogSegment>& segment);

  // Removes segments with sequence numbers less than or equal to 'seg_seqno' from this reader.
  Status TrimSegmentsUpToAndIncluding(int64_t seg_seqno);

  // Replaces the last segment in the reader with 'segment'.
  // Used to replace a segment that was still in the process of being written
  // with its complete version which has a footer and index entries.
  // Requires that the last segment in 'segments_' has the same sequence
  // number as 'segment'.
  // Expects 'segment' to be properly closed and to have footer.
  Status ReplaceLastSegment(const scoped_refptr<ReadableLogSegment>& segment);

  // Appends 'segment' to the segment sequence.
  // Assumes that the segment was scanned, if no footer was found.
  // To be used only internally, clients of this class with private access (i.e. friends)
  // should use the thread safe version, AppendSegment(), which will also scan the segment
  // if no footer is present.
  Status AppendSegmentUnlocked(const scoped_refptr<ReadableLogSegment>& segment);

  // Appends segment which doesn't have a footer to the segment sequence.
  // This function is used in the case that, during rebooting the tablet, we reusing the last
  // segment (that was left in-progress from a crash) as active writable segment at bootstrap.
  Status AppendUnclosedSegmentUnlocked(const scoped_refptr<ReadableLogSegment>& segment);

  // Used by Log to update its LogReader on how far it is possible to read
  // the current segment. Requires that the reader has at least one segment
  // and that the last segment has no footer, meaning it is currently being
  // written to.
  Status UpdateLastSegmentOffset(int64_t readable_to_offset);

  // Read the LogEntryBatch pointed to by the provided index entry.
  // 'tmp_buf' is used as scratch space to avoid extra allocation.
  //
  // Returns status Busy if obey_memory_limit is set and there is insufficient memory to hold the
  // batch.
  Result<std::shared_ptr<LWLogEntryBatchPB>> ReadBatchUsingIndexEntry(
      const LogIndexEntry& index_entry, ObeyMemoryLimit obey_memory_limit) const;

  // Reads the headers of all segments in 'path_'.
  Status Init(const std::string& path, const std::vector<std::string>* wal_dir_files);

  // Initializes an 'empty' reader for tests, i.e. does not scan a path looking for segments.
  Status InitEmptyReaderForTests();

  // Determines if a file is older than the time specified by FLAGS_log_max_seconds_to_retain.
  bool ViolatesMaxTimePolicy(const scoped_refptr<ReadableLogSegment>& segment) const;

  // Return true if by keeping this log segment, we would violate the required minimum free space.
  // potential_reclaimed_space is used for the calculation of free space. If NotEnoughSpace returns
  // true, it will add the size of segment to potential_reclaimed_space.
  bool ViolatesMinSpacePolicy(const scoped_refptr<ReadableLogSegment>& segment,
                              int64_t *potential_reclaimed_space) const;

  Env *env_;

  const scoped_refptr<LogIndex> log_index_;
  const std::string log_prefix_;

  // Metrics
  scoped_refptr<Counter> bytes_read_;
  scoped_refptr<Counter> entries_read_;
  scoped_refptr<EventStats> read_batch_latency_;

  std::shared_ptr<MemTracker> read_wal_mem_tracker_;

  // The sequence of all current log segments in increasing sequence number order.
  SegmentSequence segments_;

  mutable simple_spinlock lock_;

  State state_;

  mutable std::mutex load_index_mutex_;

  // Used for test only.
  mutable std::unique_ptr<std::vector<ReadableLogSegmentPtr>>
      TEST_segments_violate_max_time_policy_;
  mutable std::unique_ptr<std::vector<ReadableLogSegmentPtr>>
      TEST_segments_violate_min_space_policy_;

  DISALLOW_COPY_AND_ASSIGN(LogReader);
};

}  // namespace log
}  // namespace yb
