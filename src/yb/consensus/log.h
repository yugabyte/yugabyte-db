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

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <boost/atomic.hpp>

#include "yb/ash/ash_fwd.h"

#include "yb/common/common_fwd.h"
#include "yb/common/hybrid_time.h"
#include "yb/common/opid.h"

#include "yb/consensus/log_util.h"

#include "yb/fs/fs_manager.h"

#include "yb/gutil/macros.h"
#include "yb/gutil/ref_counted.h"

#include "yb/util/coro/fiber_cv.h"
#include "yb/util/disk_space_checker.h"
#include "yb/util/locks.h"
#include "yb/util/monotime.h"
#include "yb/util/promise.h"
#include "yb/util/status_callback.h"
#include "yb/util/status_fwd.h"
#include "yb/util/threadpool.h"

namespace yb {

class Cgroup;
class MetricEntity;
class ThreadPool;

namespace cdc {
class CDCServiceTestMaxRentionTime_TestLogRetentionByOpId_MaxRentionTime_Test;
class CDCServiceTestMinSpace_TestLogRetentionByOpId_MinSpace_Test;
}

namespace log {

YB_DEFINE_ENUM(SyncType,
    (kNoSync)
    (kAsyncFsync)
    (kForceFsync)
);

YB_STRONGLY_TYPED_BOOL(CreateNewSegment);
YB_DEFINE_ENUM(SegmentAllocationState,
    (kAllocationNotStarted)  // No segment allocation requested
    (kAllocationInProgress)  // Next segment allocation started
    (kAllocationFinished)    // Next segment ready
    (kAllocationFailed)      // Next segment allocation failed
);

YB_DEFINE_ENUM(SegmentOpIdRelation,
    // Segment is empty
    (kEmptySegment)
    // OpId is before the segment
    (kOpIdBeforeSegment)
    // OpId is inside the segment, but not the last
    (kOpIdIsInsideAndNotLast)
    // OpId corresponds to the last operation in the segment
    (kOpIdIsLast)
    // Segment holds nothing past OpId: copy it whole and continue. OpId can still be the segment's
    // last entry when this is decided from the footer.
    (kOpIdAfterSegment)
);

YB_STRONGLY_TYPED_BOOL(SkipWalWrite);

struct WalRetentionDiagnostics {
  std::string details;
  int64_t first_retained_segment_age_secs = -1;
};

using NewSegmentAllocationCallback = std::function<Status(void)>;

// The op-index floors that bound WAL GC for a tablet, computed once by
// TabletPeer::GetEarliestNeededLogIndex() and consumed by both the Log GC path and remote
// bootstrap. Bundling them keeps a single source of truth for "what must the WAL retain".
struct MinRetainLogIndexInfo {
  // Earliest op index the tablet's own correctness requires retaining (durability, recovery,
  // anchors, pending ops, ...). HARD floor: GC never deletes a segment at or above this,
  // regardless of other policies.
  int64_t earliest_needed_log_index = std::numeric_limits<int64_t>::max();

  // Op index xrepl (CDCSDK + xCluster) still needs the source to retain. SOFT floor: GC keeps
  // segments at or above it unless they also violate the max-time / min-disk-space policies.
  // std::numeric_limits<int64_t>::max() means "no xrepl constraint".
  int64_t log_index_needed_by_cdc = std::numeric_limits<int64_t>::max();

  std::string ToString() const;
};

// Log interface, inspired by Raft's (logcabin) Log. Provides durability to YugaByte as a normal
// Write Ahead Log and also plays the role of persistent storage for the consensus state machine.
//
// Note: This class is not thread safe, the caller is expected to synchronize Log::Reserve() and
// Log::Append() calls.
//
// Log uses group commit to improve write throughput and latency without compromising ordering and
// durability guarantees.
//
// To add operations to the log, the caller must obtain the lock and call Reserve() with the
// collection of operations to be added. Then, the caller may release the lock and call
// AsyncAppend(). Reserve() reserves a slot on a queue for the log entry; AsyncAppend() indicates
// that the entry in the slot is safe to write to disk and adds a callback that will be invoked once
// the entry is written and synchronized to disk.
//
// For sample usage see mt-log-test.cc
//
// Methods on this class are _not_ thread-safe and must be externally synchronized unless otherwise
// noted.
//
// Note: The Log needs to be Close()d before any log-writing class is destroyed, otherwise the Log
// might hold references to these classes to execute the callbacks after each write.
class Log : public RefCountedThreadSafe<Log> {
 public:
  static const Status kLogShutdownStatus;

  // Opens or continues a log and sets 'log' to the newly built Log.
  // After a successful Open() the Log is ready to receive entries, if create_new_segment is true.
  static Status Open(
      const LogOptions& options,
      const std::string& tablet_id,
      const std::string& wal_dir,
      const std::string& peer_uuid,
      const Schema& schema,
      uint32_t schema_version,
      const scoped_refptr<MetricEntity>& table_metric_entity,
      const scoped_refptr<MetricEntity>& tablet_metric_entity,
      std::shared_ptr<MemTracker> read_wal_mem_tracker,
      ThreadPool* append_thread_pool,
      ThreadPool* allocation_thread_pool,
      ThreadPool* background_sync_threadpool,
      scoped_refptr<Log>* log,
      const PreLogRolloverCallback& pre_log_rollover_callback = {},
      NewSegmentAllocationCallback callback = {},
      CreateNewSegment create_new_segment = CreateNewSegment::kTrue,
      MinStartHTRunningTxnsCallback min_start_ht_running_txns_callback = {});

  ~Log();

  Status TEST_ReserveAndAppend(
      std::shared_ptr<LWLogEntryBatchPB> batch, const ReplicateMsgs& replicates,
      const StatusCallback& callback);

  // Synchronously append a new entry to the log.  Log does not take ownership of the passed
  // 'entry'. If skip_wal_write is true, only update consensus metadata and LogIndex, skip write
  // to wal.
  // TODO get rid of this method, transition to the asynchronous API.
  Status Append(
      const std::shared_ptr<LWLogEntryPB>& entry, LogEntryMetadata entry_metadata,
      SkipWalWrite skip_wal_write = SkipWalWrite::kFalse);

  // Append the given set of replicate messages, asynchronously.  This requires that the replicates
  // have already been assigned OpIds.
  Status AsyncAppendReplicates(const ReplicateMsgs& replicates, const OpId& committed_op_id,
                               RestartSafeCoarseTimePoint batch_mono_time,
                               const StatusCallback& callback);

  // Blocks the current thread until all the entries in the log queue are flushed and fsynced (if
  // fsync of log entries is enabled).
  Status WaitUntilAllFlushed();

  // Re-evaluates the periodic-sync policy and, if it is overdue, kicks off an fsync on the
  // log-sync pool. Returns true if a background sync was submitted.
  //
  // Used to honor interval_durable_wal_write_ms semantics on a somewhat quiet tablet that
  // receives writes in intervals > interval_durable_wal_write_ms. Callers are expected to be
  // something that keeps ticking on an idle tablet - today the follower's UpdateConsensus path,
  // which a leader heartbeat reaches even with no ops attached.
  //
  // This never fsyncs on the calling thread, a kForceFsync is downgraded to a background sync
  // and hence is safe to call on a consensus thread.
  bool MaybeSyncInBackground() EXCLUDES(background_sync_token_mutex_);

  // The closure submitted to allocation_pool_ to allocate a new segment.
  void SegmentAllocationTask();

  // Syncs all state and closes the log.
  Status Close();

  // Return true if there is any on-disk data for the given tablet.
  static bool HasOnDiskData(FsManager* fs_manager, const std::string& tablet_id);

  // Delete all WAL data from the log associated with this tablet.
  // REQUIRES: The Log must be closed.
  static Status DeleteOnDiskData(Env* env,
                                         const std::string& tablet_id,
                                         const std::string& wal_dir,
                                         const std::string& peer_uuid);

  // Returns a reader that is able to read through the previous segments.
  // Returns IllegalState if the log has been closed and the reader is no longer available.
  Result<LogReaderPtr> GetLogReader() const;

  Status GetSegmentsSnapshot(SegmentSequence* segments) const;

  void SetMaxSegmentSizeForTests(uint64_t max_segment_size) {
    max_segment_size_ = max_segment_size;
  }

  void DisableSync() {
    sync_disabled_ = true;
  }

  // If we previous called DisableSync(), we should restore the default behavior and then call
  // Sync() which will perform the actual syncing if required.
  Status ReEnableSyncIfRequired() {
    sync_disabled_ = false;
    return Sync();
  }

  // Get ID of tablet.
  const std::string& tablet_id() const {
    return tablet_id_;
  }

  // Gets the last-used OpId written to the log.  If no entry has ever been written to the log,
  // returns (0, 0)
  OpId GetLatestEntryOpId() const;

  // What WaitForSafeOpIdToApply would return now for any op id, without waiting.
  OpId SafeOpIdToApply() const;

  // Returns the state of the entry with op_id.
  // Starts a background fsync when it is kAppended and already written.
  WalEntryState WalState(const OpId& op_id) EXCLUDES(background_sync_token_mutex_);

  int64_t GetMinReplicateIndex() const;

  // Returns the index of the earliest op in the log.
  Result<int64_t> EarliestOpIndex() const EXCLUDES(state_lock_);

  // Returns the lowest index at which a log anchor can be registered: a peer whose last op has
  // this index can be sent the following ops. It is L for a quiescent log, whose ops start at L+1.
  Result<int64_t> MinAnchorableIndex() const EXCLUDES(state_lock_);

  // Runs the garbage collector on the set of previous segments. Segments that only refer to in-mem
  // state that has been flushed are candidates for garbage collection.
  //
  // 'min_retain_log_index_info' carries the op-index floors required to be retained (see
  // MinRetainLogIndexInfo). If successful, num_gced is set to the number of deleted log segments.
  //
  // This method is thread-safe.
  Status GC(const MinRetainLogIndexInfo& min_retain_log_index_info, int* num_gced);

  // Test-only convenience overload for callers with no xrepl (CDCSDK/xCluster) retention constraint
  // of their own: equivalent to passing log_index_needed_by_cdc = int64 max. GC still applies the
  // Log's own current xrepl floor internally, so this never drops xrepl-needed WAL.
  Status TEST_GC(int64_t earliest_needed_log_index, int* num_gced) {
    return GC(MinRetainLogIndexInfo{earliest_needed_log_index}, num_gced);
  }

  // Computes the amount of bytes that would have been GC'd if Log::GC had been called.
  Status GetGCableDataSize(
      const MinRetainLogIndexInfo& min_retain_log_index_info, int64_t* total_size,
      WalRetentionDiagnostics* diagnostics = nullptr) const;

  // Test-only public wrapper around the private GetSegmentsToGC, used by unit tests that need to
  // compute the GC-eligible prefix Log::GC would pick for a given 'min_op_idx' (with the full
  // retention policy stack applied: xCluster/CDC retention, FLAGS_log_min_segments_to_retain, and
  // time-based retention). Production callers should not consult GC's reclaimable set directly --
  // remote bootstrap, for instance, drives its own trim off a frozen GetSegmentsSnapshot() to
  // avoid races with the GC thread.
  //
  // This method is thread-safe.
  Status TEST_GetSegmentsToGC(int64_t min_op_idx, SegmentSequence* segments_to_gc) const
      EXCLUDES(state_lock_) {
    return GetSegmentsToGC(MinRetainLogIndexInfo{min_op_idx}, segments_to_gc);
  }

  // Returns the file system location of the currently active WAL segment.
  const WritableLogSegment* TEST_ActiveSegment() const {
    return active_segment_.get();
  }

  // If active segment is not empty, forces the Log to allocate a new segment and roll over.
  // This can be used to make sure all entries appended up to this point are available in closed,
  // readable segments. Note that this assumes there is already a valid active_segment_.
  Status AllocateSegmentAndRollOver();

  // If active segment is not empty, forces the Log to allocate a new segment and roll over
  // asynchronously and won't wait for wal rotation is actually done.
  Status AsyncAllocateSegmentAndRollover();

  // When WAL restarts from a crash, instead of allocating a new segment, we try to reuse the
  // left in-progress segment as writable active_segment_. If return value is false, it means
  // we fail to reuse the segment because the size of the segment is too large.
  // If true, this function restored footer_builder_, log_index_, and other attributes of WAl,
  // then reopen the file as writable active_segment_.
  Result<bool>  ReuseAsActiveSegment(
      const scoped_refptr<ReadableLogSegment>& recover_segment) EXCLUDES(active_segment_mutex_);

  // For a log created with CreateNewSegment::kFalse, this is used to finish log initialization.
  // Reuses the left in-progress segment that doesn't have footer. Otherwise the next segment is
  // allocated by the first append.
  Status EnsureSegmentInitialized() EXCLUDES(state_lock_);

  Status EnsureSegmentInitializedUnlocked(CreateNewSegment create_new_segment)
      REQUIRES(state_lock_);

  // Returns the total size of the current segments, in bytes.
  // Returns 0 if the log is shut down.
  uint64_t OnDiskSize();

  // Set the schema for the _next_ log segment.
  //
  // This method is thread-safe.
  void SetSchemaForNextLogSegment(const Schema& schema, uint32_t version);

  void set_wal_retention_secs(uint32_t wal_retention_secs);

  uint32_t wal_retention_secs() const;

  // The same per-segment time-retention predicate ApplyTimeRetentionPolicy applies during GC;
  // it only reads the passed segment's footer and this Log's atomics, never the live segment
  // state, so callers (e.g. remote bootstrap) can apply the policy to a frozen segment snapshot
  // without racing against concurrent GC.
  bool SegmentAgedOutOfTimeRetention(const ReadableLogSegment& segment,
                                     const uint32_t* cached_wal_retention_secs = nullptr,
                                     std::string* retention_details = nullptr) const;

  // Waits until specified op id is added to log.
  // Returns current op id after waiting, which could be greater than or equal to specified op id.
  //
  // On timeout returns default constructed OpId.
  OpId WaitForSafeOpIdToApply(const OpId& op_id, MonoDelta duration = MonoDelta());

  // Return a readable segment with the given sequence number, or NotFound error if it
  // cannot be found (e.g. if it has already been GCed).
  Result<scoped_refptr<ReadableLogSegment>> GetSegmentBySequenceNumber(int64_t seq) const;

  void TEST_SetSleepDuration(const std::chrono::nanoseconds& duration) {
    sleep_duration_.store(duration, std::memory_order_release);
  }

  void TEST_SetAllOpIdsSafe(bool value) {
    all_op_ids_safe_ = value;
  }

  uint64_t active_segment_sequence_number() const;

  SegmentAllocationState allocation_state() {
    return allocation_state_.load(std::memory_order_acquire);
  }

  Status TEST_GetAllocationStatus() {
    return allocation_status_.Get();
  }

  Status TEST_SubmitFuncToAppendToken(const std::function<void()>& func);

  // Number of segments GetSegmentOpIdRelation has read in full.
  size_t TEST_NumSegmentOpIdRelationReads() const {
    return num_segment_op_id_relation_reads_.load(std::memory_order_acquire);
  }

  // Returns the number of segments.
  size_t num_segments() const;

  const std::string& LogPrefix() const {
    return log_prefix_;
  }

  std::string wal_dir() const {
    return wal_dir_;
  }

  void set_cdc_min_replicated_index(int64_t cdc_min_replicated_index) {
    // TODO: check that the passed index is greater than the current index.
    cdc_min_replicated_index_.store(cdc_min_replicated_index, std::memory_order_release);
  }

  int64_t cdc_min_replicated_index() {
    return cdc_min_replicated_index_.load(std::memory_order_acquire);
  }

  // Minimum replicate index that xrepl (CDCSDK + xCluster) still requires the source to retain --
  // the same boundary GetSegmentsToGCUnlocked() applies on top of the caller-supplied min_op_idx
  // (see the cdc_min_replicated_index argument of LogReader::GetSegmentPrefixNotIncluding).
  // Returns std::numeric_limits<int64_t>::max() when no xrepl consumer constrains retention.
  // If 'factors_detail' is set, the cdc_min_replicated_index_/xcluster_min_index_to_retain
  // components it took the min of are written to it.
  int64_t GetXReplMinReplicatedIndex(std::string* factors_detail = nullptr) const;

  // Copies log to a new dir. Expects dest_wal_dir to be absent.
  // If max_included_op_id is specified - only part of the log up to and including
  // max_included_op_id is copied. max_included_op_id must be committed: GetSegmentOpIdRelation
  // relies on no later entry having an index <= max_included_op_id.index.
  // Flushes necessary files and uses hard links where it is safe.
  // The quiescent marker, if any, is copied with dest_tablet_id.
  Status CopyTo(
      const std::string& dest_wal_dir, OpId max_included_op_id = OpId(),
      const std::string& dest_tablet_id = std::string());

  // Closes the active segment without starting a new one, if the last appended op is
  // expected_last_op_id. Runs on the appender thread. Fills marker with the values of that op,
  // except monotonic_counter.
  // Returns TryAgain if another op was appended.
  Status CloseActiveSegment(const OpId& expected_last_op_id, QuiescentMarkerPB* marker);

  // Durably writes the quiescent marker to the WAL dir and makes it the marker of this log.
  Status WriteQuiescentMarker(const QuiescentMarkerPB& marker) EXCLUDES(state_lock_);

  // Deletes segments that contain only ops covered by the marker. Returns the number of deleted
  // segments.
  Result<size_t> DeleteSegmentsCoveredByQuiescentMarker() EXCLUDES(state_lock_);

  // Returns true if the segment is closed and the marker covers all its ops. Covered segments
  // form a prefix of the log.
  static bool SegmentCoveredByQuiescentMarker(
      const ReadableLogSegment& segment, const QuiescentMarkerPB& marker);

  // Returns when a REPLICATE message was last appended, or when the log was opened.
  CoarseTimePoint last_append_time() const {
    return last_append_time_.load(std::memory_order_acquire);
  }

  // Returns the op id of the quiescent marker, or an empty op id if the log has no marker.
  OpId quiescent_marker_op_id() const;

  std::optional<QuiescentMarkerPB> quiescent_marker() const EXCLUDES(state_lock_);

  // Looks up the op id for the given index in the log reader or the quiescent marker.
  Result<OpId> LookupOpId(int64_t op_index) const EXCLUDES(state_lock_);

  static std::string QuiescentMarkerPath(const std::string& wal_dir);

  static Result<QuiescentMarkerPB> ReadQuiescentMarkerFile(Env* env, const std::string& wal_dir);

  static Status WriteQuiescentMarkerFile(
      Env* env, const std::string& wal_dir, const QuiescentMarkerPB& marker);

  // Waits until all entries flushed, then resets last appended, synced and durable op ids to op_id.
  Status ResetLastSyncedEntryOpId(const OpId& op_id);

  Status TEST_WriteCorruptedEntryBatchAndSync();

  bool HasSufficientDiskSpaceForWrite();

  void SetGetXClusterMinIndexToRetainFunc(
      std::function<int64_t(const std::string&)> get_xcluster_required_index_func) {
    std::lock_guard l(get_xcluster_index_lock_);
    if (get_xcluster_min_index_to_retain_ == nullptr) {
      get_xcluster_min_index_to_retain_ = std::move(get_xcluster_required_index_func);
    }
  }

  HybridTime GetMinStartHTOfRunningTxnsFromGCSegments() const;

  // Set per-DB cgroup on all internal pool tokens for per-DB cgroup mode.
  void SetPerDbCgroup(Cgroup* cgroup);

 private:
  friend class LogTest;
  friend class LogTestBase;

  FRIEND_TEST(LogTest, TestMultipleEntriesInABatch);
  FRIEND_TEST(LogTest, TestReadLogWithReplacedReplicates);
  FRIEND_TEST(LogTest, TestWriteAndReadToAndFromInProgressSegment);
  FRIEND_TEST(LogTest, TestLogMetrics);
  FRIEND_TEST(LogTest, TestLogMetricsWithSegmentReuse);
  FRIEND_TEST(LogTest, TestWalSyncOverdueMetric);
  FRIEND_TEST(LogTest, TestWalSyncOverdueMetricUnderDurableWalWrite);
  FRIEND_TEST(LogTest, TestWalSyncOverdueMetricWhenIntervalDisabled);
  FRIEND_TEST(LogTest, AsyncRolloverMarker);
  FRIEND_TEST(cdc::CDCServiceTestMaxRentionTime, TestLogRetentionByOpId_MaxRentionTime);
  FRIEND_TEST(cdc::CDCServiceTestMinSpace, TestLogRetentionByOpId_MinSpace);

  class Appender;
  class LogEntryBatch;

  // Log state.
  enum LogState {
    kLogInitialized,
    kLogWriting,
    kLogClosed
  };

  Log(LogOptions options,
      std::string wal_dir,
      std::string tablet_id,
      std::string peer_uuid,
      const Schema& schema,
      uint32_t schema_version,
      const scoped_refptr<MetricEntity>& table_metric_entity,
      const scoped_refptr<MetricEntity>& tablet_metric_entity,
      std::shared_ptr<MemTracker> read_wal_mem_tracker,
      ThreadPool* append_thread_pool,
      ThreadPool* allocation_thread_pool,
      ThreadPool* background_sync_threadpool,
      NewSegmentAllocationCallback callback,
      const PreLogRolloverCallback& pre_log_rollover_callback,
      CreateNewSegment create_new_segment = CreateNewSegment::kTrue,
      MinStartHTRunningTxnsCallback min_start_ht_running_txns_callback = {});

  // Value of the log_wal_sync_overdue_ms gauge: how far past interval_durable_wal_write_ the
  // oldest unsynced entry is, or 0 if nothing is unsynced or the interval does not apply. Read on
  // the metrics thread, concurrently with the appender and the background fsync.
  int64_t WalSyncOverdueMs() const;

  Env* get_env() {
    return options_.env;
  }

  // Initializes a new one or continues an existing log.
  Status Init();

  // Make segments roll over. Note this assumes there was an existing valid active_segment_ we are
  // rolling over from.
  Status RollOver();

  // Writes the footer and closes the current segment.
  Status CloseCurrentSegment() EXCLUDES(active_segment_mutex_);

  // Starts a new active segment, when there is none.
  Status StartActiveSegment() EXCLUDES(active_segment_mutex_);

  // Waits for the segment allocation in progress, if any, and drops the allocated segment.
  Status DropAllocatedSegment();

  Status DoCloseActiveSegment(const OpId& expected_last_op_id, QuiescentMarkerPB* marker)
      EXCLUDES(state_lock_, active_segment_mutex_);

  // Loads the quiescent marker from the WAL dir, if there is one, and continues the log after it.
  // Deletes the temp files of marker writes that a crash interrupted.
  Status LoadQuiescentMarker(const std::vector<std::string>& wal_dir_files) REQUIRES(state_lock_);

  // Trims from the reader the prefix of segments that contain only ops covered by the quiescent
  // marker, and returns them. The caller deletes their files.
  Status TrimSegmentsCoveredByQuiescentMarkerUnlocked(SegmentSequence* segments)
      REQUIRES(state_lock_);

  // Deletes files of segments that were trimmed from the reader.
  Status DeleteSegmentFiles(const SegmentSequence& segments, bool update_metrics);

  // Sets 'out' to a newly created temporary file (see Env::NewTempWritableFile()) for a placeholder
  // segment. Sets 'result_path' to the fully qualified path to the unique filename created for the
  // segment.
  Status CreatePlaceholderSegment(const WritableFileOptions& opts,
                                  std::string* result_path,
                                  std::shared_ptr<WritableFile>* out);

  // Creates a new WAL segment on disk, writes the next_segment_header_ to disk as the header, and
  // sets active_segment_ to point to this new segment.
  Status SwitchToAllocatedSegment() EXCLUDES(active_segment_mutex_);

  // Preallocates the space for a new segment.
  Status PreAllocateNewSegment();

  // Returns the desired size for the next log segment to be created.
  // If next_max_segment_size_ is specified, return it directly.
  uint64_t NextSegmentDesiredSize();

  // Writes serialized contents of 'entry' to the log. Called inside AppenderThread. If
  // 'caller_owns_operation' is true, then the 'operation' field of the entry will be released after
  // the entry is appended. If skip_wal_write is true, only update consensus metadata and LogIndex,
  // skip WAL write.
  //
  // TODO once Append() is removed, 'caller_owns_operation' and associated logic will no longer be
  // needed.
  Status DoAppend(LogEntryBatch* entry, SkipWalWrite skip_wal_write = SkipWalWrite::kFalse);

  // Update footer_builder_ to reflect the log indexes seen in 'batch'.
  void UpdateFooterForBatch(LogEntryBatch* batch);

  // Update the LogIndex to include entries for the replicate messages found in 'batch'. The index
  // entry points to the offset 'start_offset' in the current log segment.
  Status UpdateIndexForBatch(const LogEntryBatch& batch);

  // Replaces the last "empty" segment in 'log_reader_', i.e. the one currently being written to, by
  // the same segment once properly closed.
  Status ReplaceSegmentInReaderUnlocked();

  // Returns the type of sync required to perform now based on time interval since last sync AND
  // current unsynced data. Return value is one among kNoSync, kAsyncFsync, kForceFsync.
  SyncType FindSyncType();

  // With the append drain on thread-per-core shards (--tserver_thread_per_core_wal_on_shard),
  // whether the next appends may block their thread in fsync: a segment roll (it syncs the segment
  // it closes, slow while a RocksDB flush keeps the disk busy) or an fsync that is due in line.
  // Such a drain runs on the append pool instead, since a blocked shard stalls every call it
  // serves.
  bool AppendMayBlock();

  // DoSync flushes the dirty log segment data to disk by executing fsync on the current active log
  // segment file. It is called either from the background log-sync threadpool maintained at tserver
  // level or in-line with the critical path from ::Sync() function.
  // fsync tasks are pushed to the background threadpool when [using ::DoSyncAndResetTaskInQueue]
  // - time interval/unsynced data exceeds lower limits and FLAGS_log_enable_background_sync is set
  //   time lower limit: (interval_durable_wal_write_ * FLAGS_log_background_sync_interval_fraction
  //   data lower limit: bytes_durable_wal_write_mb_ * FLAGS_log_background_sync_data_fraction (MB)
  // DoSync fn is called in-line when
  // - when durable_wal_write_ is set to true
  // - time interval/unsynced data exceeds upper limits
  //   time upper limit: interval_durable_wal_write_
  //   data upper limit: bytes_durable_wal_write_mb_ (MB)
  // written_op_id must already be written to the log; it is durable once DoSync succeeds.
  // Without it, the last synced entry op id is read under active_segment_mutex_, so it cannot race
  // with the reset in DoResetLastSyncedEntryOpId.
  Status DoSync(std::optional<OpId> written_op_id) EXCLUDES(active_segment_mutex_);

  // Runs on the appender thread, which owns last_appended_entry_op_id_.
  void DoResetLastSyncedEntryOpId(
      const OpId& op_id, const StatusCallback& callback, const Status& status)
      EXCLUDES(active_segment_mutex_);

  // Calls ::DoSync and resets fsync_task_in_queue_.
  void DoSyncAndResetTaskInQueue() EXCLUDES(active_segment_mutex_);

  // Submits DoSyncAndResetTaskInQueue() on background_sync_threadpool_token_ unless one is
  // already queued or running, and returns whether it submitted. Never blocks on the fsync
  // itself. Shared by the append path (::Sync) and by ::MaybeSyncInBackground.
  bool SubmitBackgroundSync() EXCLUDES(background_sync_token_mutex_);

  Status Sync() EXCLUDES(active_segment_mutex_, background_sync_token_mutex_);

  // Updates the reader on how far it can read the active segment. Called from ::Sync()
  Status UpdateSegmentReadableOffset() EXCLUDES(active_segment_mutex_);

  // Helper method to get the segment sequence to GC based on the provided retention floors.
  Status GetSegmentsToGCUnlocked(const MinRetainLogIndexInfo& min_retain_log_index_info,
                                 SegmentSequence* segments_to_gc,
                                 std::string* retention_details = nullptr) const
      REQUIRES_SHARED(state_lock_);
  Status GetSegmentsToGC(
      const MinRetainLogIndexInfo& min_retain_log_index_info, SegmentSequence* segments_to_gc) const
      EXCLUDES(state_lock_);

  // Discards segments from 'segments_to_gc' if they have not yet met the minimim retention time.
  void ApplyTimeRetentionPolicy(SegmentSequence* segments_to_gc,
                                std::string* retention_details = nullptr) const;

  // Kick off an asynchronous task that pre-allocates a new log-segment, setting
  // 'allocation_status_'. To wait for the result of the task, use allocation_status_.Get().
  Status AsyncAllocateSegment();

  Result<std::unique_ptr<LogEntryBatch>> ReserveMarker(LogEntryTypePB type);

  // Returns WritableFileOptions for a new segment writable file.
  WritableFileOptions GetNewSegmentWritableFileOptions();

  // See SegmentOpIdRelation comments.
  // Returns SegmentOpIdRelation::kOpIdAfterSegment if op_id is not valid or empty, or if the
  // footer shows no entry with an index above op_id.index (op_id must be committed).
  // Note: this function can potentially read all entries from WAL segment that might a large amount
  // of data.
  Result<SegmentOpIdRelation> GetSegmentOpIdRelation(
      ReadableLogSegment* segment, const OpId& op_id);

  // Copies (can use hardlink as an optimization) log segment up to and including
  // max_included_op_id.
  // If max_included_op_id is not in this log segment - copies (using hardlink) the whole
  // segment.
  // Returns true if max_included_op_id is before or inside the segment and false otherwise.

  Result<bool> CopySegmentUpTo(
      ReadableLogSegment* segment, const std::string& dest_wal_dir, const OpId& max_included_op_id);

  // Asynchronously appends 'entry' to the log. Once the append completes and is synced, 'callback'
  // will be invoked.
  Status AsyncAppend(std::unique_ptr<LogEntryBatch> entry, const StatusCallback& callback);

  // Reserves a spot in the log's queue for 'entry_batch'.
  //
  // 'reserved_entry' is initialized by this method and any resources associated with it will be
  // released in AsyncAppend().  In order to ensure correct ordering of operations across multiple
  // threads, calls to this method must be externally synchronized.
  //
  // WARNING: the caller _must_ call AsyncAppend() or else the log will "stall" and will never be
  // able to make forward progress.
  Result<std::unique_ptr<LogEntryBatch>> Reserve(
      LogEntryTypePB type, std::shared_ptr<LWLogEntryBatchPB> entry_batch);

  void WriteLatestMinStartTimeRunningTxnsInFooterBuilder();

  // Updates 'min_start_time_running_txns_from_gc_segments_' from the available segments for GC.
  void UpdateMinStartTimeRunningTxnsFromGCSegments(const SegmentSequence& segments) const;

  LogOptions options_;

  // The dir path where the write-ahead log for this tablet is stored.
  std::string wal_dir_;

  // The ID of the tablet this log is dedicated to.
  std::string tablet_id_;

  // Peer this log is dedicated to.
  std::string peer_uuid_;

  // Lock to protect modifications to schema_ and schema_version_.
  mutable rw_spinlock schema_lock_;

  // The current schema of the tablet this log is dedicated to.
  std::unique_ptr<Schema> schema_;

  // The schema version
  uint32_t schema_version_;

  // Mutex used to ensure mutual exclusion among the following
  // 1. Between conucrrent fsync calls.
  // 2. Between log segment rollover/switch and fsync call.
  std::mutex active_segment_mutex_;

  // The currently active segment being written. WritableLogSegment is not threadsafe.
  // We are performing Sync() and WriteEntryBatch() from different threads which is safe
  // as underlying system calls to 'fsync' and 'writev' are atomic. This assumption is
  // true as long as append/truncate are being performed by the same thread.
  std::unique_ptr<WritableLogSegment> active_segment_;

  // The current (active) segment sequence number. Initialized in the Log constructor based on
  // LogOptions.
  std::atomic<uint64_t> active_segment_sequence_number_;

  // The writable file for the next allocated segment
  std::shared_ptr<WritableFile> next_segment_file_;

  // The path for the next allocated segment.
  std::string next_segment_path_;

  // Lock to protect mutations to log_state_ and other shared state variables.
  mutable PerCpuRwMutex state_lock_;

  LogState log_state_;

  // A reader for the previous segments that were not yet GC'd.
  // Shared so that a reference handed out by GetLogReader() outlives a concurrent Close()
  // resetting reader_ mid-read.
  LogReaderPtr reader_;

  // Index which translates between operation indexes and the position of the operation in the log.
  scoped_refptr<LogIndex> log_index_;

  // Lock for notification of last_synced_entry_op_id_ changes.
  mutable std::mutex last_synced_entry_op_id_mutex_;
  mutable coro::FiberCondVar last_synced_entry_op_id_cond_;

  // The last known OpId for a REPLICATE message appended and synced to this log (any segment).
  // NOTE: this op is not necessarily durable unless gflag durable_wal_write is true.
  boost::atomic<OpId> last_synced_entry_op_id_{OpId()};

  // The last known OpId for a REPLICATE message that is fsynced, with all entries before it.
  // Lowered by ResetLastSyncedEntryOpId, since the replacing tail could have an earlier term.
  std::atomic<OpId> last_durable_entry_op_id_{OpId()};

  // Whether the last fsync failed.
  std::atomic<bool> sync_failed_{false};

  // The last know OpId for a REPLICATE message appended to this log (any segment).
  // This variable is not accessed concurrently.
  OpId last_appended_entry_op_id_;

  // Hybrid time and restart-safe batch time of the last appended REPLICATE message.
  HybridTime last_appended_entry_hybrid_time_;
  uint64_t last_appended_entry_time_ = 0;

  std::atomic<CoarseTimePoint> last_append_time_{CoarseMonoClock::Now()};

  // Ops up to the quiescent marker op id are durable outside of the WAL. See QuiescentMarkerPB.
  std::optional<QuiescentMarkerPB> quiescent_marker_ GUARDED_BY(state_lock_);
  boost::atomic<OpId> quiescent_marker_op_id_{OpId()};

  OpId last_submitted_op_id_;

  // A footer being prepared for the current segment.  When the segment is closed, it will be
  // written.
  LogSegmentFooterPB footer_builder_;

  // The maximum segment size, in bytes.
  uint64_t max_segment_size_;

  // The maximum segment size we want for the current WAL segment, in bytes.  This value keeps
  // doubling (for each subsequent WAL segment) till it gets to max_segment_size_.
  uint64_t cur_max_segment_size_;

  // The maximum segment size we want for the next WAL segment, in bytes. Use this value instead of
  // doubling cur_max_segment_size_ if it's specifed.
  std::optional<uint64_t> next_max_segment_size_;

  // Appender manages a TaskStream writing to the log. We will use one taskstream per tablet.
  std::unique_ptr<Appender> appender_;

  // A thread pool for asynchronously pre-allocating new log segments.
  std::unique_ptr<ThreadPoolToken> allocation_token_;

  // Protects the reset of background_sync_threadpool_token_ (::Close) from its access
  // (::MaybeSyncInBackground), as they can happen on different threads.
  mutable rw_spinlock background_sync_token_mutex_;

  // A thread pool for performing log fsync operations.
  std::unique_ptr<ThreadPoolToken> background_sync_threadpool_token_
      GUARDED_BY(background_sync_token_mutex_);

  // If true, sync on all appends.
  bool durable_wal_write_;

  // If non-zero, sync every interval of time.
  MonoDelta interval_durable_wal_write_;

  // If non-zero, sync if more than given amount of data to sync.
  int32_t bytes_durable_wal_write_mb_;

  // Keeps track of oldest entry which needs to be synced.
  std::atomic<MonoTime> periodic_sync_earliest_unsync_entry_time_{MonoTime::kMin};

  // For periodic sync, indicates if there are entries to be sync'ed.
  std::atomic<bool> periodic_sync_needed_ = {false};

  // If true, implies that there is a enqueued/running ::DoSyncAndResetTaskInQueue task
  std::atomic<bool> fsync_task_in_queue_ = false;

  // For periodic sync, indicates number of bytes which need to be sync'ed.
  // Needs to be atomic since it might be operated by concurrent threads
  // when gflag log_enable_background_sync is set to true.
  std::atomic<size_t> periodic_sync_unsynced_bytes_ = 0;

  // If true, ignore the 'durable_wal_write_' flags above.  This is used to disable fsync during
  // bootstrap.
  std::atomic<bool> sync_disabled_;

  // The status of the most recent log-allocation action.
  Promise<Status> allocation_status_;

  std::atomic<SegmentAllocationState> allocation_state_;

  scoped_refptr<MetricEntity> table_metric_entity_;
  scoped_refptr<MetricEntity> tablet_metric_entity_;
  std::unique_ptr<LogMetrics> metrics_;
  // Detaches the function gauge in metrics_ from this Log on destruction. Declared after the
  // members the gauge reads.
  std::shared_ptr<void> metric_detacher_;

  std::shared_ptr<MemTracker> read_wal_mem_tracker_;

  // The cached on-disk size of the log, used to track its size even if it has been closed.
  std::atomic<uint64_t> on_disk_size_;

  std::atomic<size_t> num_segment_op_id_relation_reads_{0};

  // Listener that will be invoked after new entry was appended to the log.
  std::function<void()> post_append_listener_;

  // Used in tests delay writing log entries.
  std::atomic<std::chrono::nanoseconds> sleep_duration_{std::chrono::nanoseconds(0)};

  // Used in tests to declare all operations as safe.
  bool all_op_ids_safe_ = false;

  const std::string log_prefix_;

  std::atomic<uint32_t> wal_retention_secs_{0};

  // Minimum replicate index for the current log being written. Used for CDC read initialization.
  std::atomic<int64_t> min_replicate_index_{-1};

  // Stores the min_start_time_running_txns from WAL segments that are available for GC based on
  // index.
  mutable std::atomic<HybridTime> min_start_time_running_txns_from_gc_segments_ =
      HybridTime::kInvalid;

  // The current replicated index that CDC has read.  Used for CDC read cache optimization.
  std::atomic<int64_t> cdc_min_replicated_index_{std::numeric_limits<int64_t>::max()};

  // Also serializes quiescent marker writes and deletions of segments covered by it with Close.
  std::mutex log_copy_mutex_;

  // Used by GetSegmentsToGCUnlocked() as an anchor.
  int64_t log_copy_min_index_ GUARDED_BY(state_lock_) = std::numeric_limits<int64_t>::max();

  CreateNewSegment create_new_segment_at_start_;

  NewSegmentAllocationCallback new_segment_allocation_callback_;

  PreLogRolloverCallback pre_log_rollover_callback_;

  const yb::ash::WaitStateInfoPtr background_synchronizer_wait_state_;

  // Initialised during tablet bootstrap to TabletPeer::GetMinStartHTRunningTxnsOrLeaderSafeTime.
  // The callback guarantees that value returned would be a 'valid' Hybrid time.
  MinStartHTRunningTxnsCallback min_start_ht_running_txns_callback_;

  DiskSpaceChecker disk_space_checker_;

  // Protect access to the get_xcluster_min_index_to_retain_.
  mutable PerCpuRwMutex get_xcluster_index_lock_;

  // Function pointer to CDCServiceImpl::GetXClusterMinRequiredIndex.
  // This function retrieves the xCluster minimum required index for a given tablet.
  std::function<int64_t(const std::string&)> get_xcluster_min_index_to_retain_
      GUARDED_BY(get_xcluster_index_lock_);

  // Tracks on-disk size of active log segment file for metric reporting.
  int64_t active_segment_ondisk_size_ = 0;

  DISALLOW_COPY_AND_ASSIGN(Log);
};

}  // namespace log
}  // namespace yb
