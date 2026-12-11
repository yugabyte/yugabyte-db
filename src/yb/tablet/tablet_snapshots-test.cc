// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License. You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the
// License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND,
// either express or implied. See the License for the specific language governing permissions and
// limitations under the License.

#include "yb/tablet/tablet_snapshots.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <vector>

#include <gtest/gtest.h>

#include "yb/common/ql_protocol_util.h"
#include "yb/common/snapshot.h"
#include "yb/common/wire_protocol-test-util.h"

#include "yb/docdb/consensus_frontier.h"
#include "yb/docdb/key_bounds.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/partition.h"

#include "yb/rocksdb/db.h"

#include "yb/rpc/messenger.h"

#include "yb/tablet/local_tablet_writer.h"
#include "yb/tablet/operations/snapshot_operation.h"
#include "yb/tablet/tablet-test-harness.h"
#include "yb/tablet/tablet-test-util.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"

#include "yb/tserver/backup.pb.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/env.h"
#include "yb/util/env_util.h"
#include "yb/util/format.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/metrics.h"
#include "yb/util/path_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/test_util.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/threadpool.h"

DECLARE_bool(enable_async_snapshot_directory_cleanup);
DECLARE_bool(enable_tiered_storage);
DECLARE_int32(TEST_snapshot_cleanup_retry_delay_ms);
DECLARE_int32(tablet_snapshot_op_slow_log_threshold_ms);

METRIC_DECLARE_counter(snapshot_cleanup_failures);
METRIC_DECLARE_counter(snapshot_cleanup_retries);
METRIC_DECLARE_counter(snapshot_cleanup_successes);
METRIC_DECLARE_counter(snapshot_parent_sync_failures);
METRIC_DECLARE_counter(snapshot_tombstone_failures);
METRIC_DECLARE_counter(snapshot_tombstone_successes);
METRIC_DECLARE_gauge_uint64(snapshot_oldest_pending_deletion_age_ms);
METRIC_DECLARE_gauge_uint64(snapshot_pending_logical_deletions);
METRIC_DECLARE_gauge_uint64(snapshot_pending_physical_deletions);

namespace yb::tablet {
namespace {

using namespace std::literals;

class SnapshotCleanupTestEnv : public EnvWrapper {
 public:
  SnapshotCleanupTestEnv() : EnvWrapper(Env::Default()) {}

  void FailDirectoryChecks(int count) {
    directory_check_failures_.store(count, std::memory_order_release);
  }

  void FailRenames(int count) { rename_failures_.store(count, std::memory_order_release); }

  void FailSyncs(int count) { sync_failures_.store(count, std::memory_order_release); }

  void FailDeletes(int count) { delete_failures_.store(count, std::memory_order_release); }

  void BlockDeletes() {
    std::lock_guard lock(mutex_);
    block_deletes_ = true;
  }

  void ReleaseDeletes() {
    {
      std::lock_guard lock(mutex_);
      block_deletes_ = false;
    }
    condition_.notify_all();
  }

  int active_deletes() const {
    std::lock_guard lock(mutex_);
    return active_deletes_;
  }

  int max_active_deletes() const {
    std::lock_guard lock(mutex_);
    return max_active_deletes_;
  }

  int delete_calls() const { return delete_calls_.load(std::memory_order_acquire); }

  int sync_calls() const { return sync_calls_.load(std::memory_order_acquire); }

  Status IsDirectory(const std::string& path, bool* is_dir) override {
    if (IsSnapshotPath(path) && ConsumeFailure(&directory_check_failures_)) {
      return STATUS(IOError, "Injected snapshot directory check failure");
    }
    return target()->IsDirectory(path, is_dir);
  }

  Status RenameFile(const std::string& source, const std::string& target_path) override {
    if (IsSnapshotPath(source) && ConsumeFailure(&rename_failures_)) {
      return STATUS(IOError, "Injected snapshot rename failure");
    }
    return target()->RenameFile(source, target_path);
  }

  Status SyncDir(const std::string& path) override {
    if (IsSnapshotPath(path)) {
      sync_calls_.fetch_add(1, std::memory_order_acq_rel);
      if (ConsumeFailure(&sync_failures_)) {
        return STATUS(IOError, "Injected snapshot parent sync failure");
      }
    }
    return target()->SyncDir(path);
  }

  Status DeleteRecursively(const std::string& path) override {
    if (!TabletSnapshots::IsDeletedSnapshotDir(path)) {
      return target()->DeleteRecursively(path);
    }

    delete_calls_.fetch_add(1, std::memory_order_acq_rel);
    {
      std::unique_lock lock(mutex_);
      ++active_deletes_;
      max_active_deletes_ = std::max(max_active_deletes_, active_deletes_);
      condition_.notify_all();
      condition_.wait(lock, [this] { return !block_deletes_; });
    }
    auto decrement_active = ScopeExit([this] {
      std::lock_guard lock(mutex_);
      --active_deletes_;
      condition_.notify_all();
    });

    if (ConsumeFailure(&delete_failures_)) {
      return STATUS(IOError, "Injected recursive snapshot deletion failure");
    }
    return target()->DeleteRecursively(path);
  }

 private:
  static bool ConsumeFailure(std::atomic<int>* failures) {
    int value = failures->load(std::memory_order_acquire);
    while (value > 0) {
      if (failures->compare_exchange_weak(
              value, value - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return true;
      }
    }
    return false;
  }

  static bool IsSnapshotPath(const std::string& path) {
    return path.find(".snapshots") != std::string::npos;
  }

  std::atomic<int> directory_check_failures_{0};
  std::atomic<int> rename_failures_{0};
  std::atomic<int> sync_failures_{0};
  std::atomic<int> delete_failures_{0};
  std::atomic<int> delete_calls_{0};
  std::atomic<int> sync_calls_{0};

  mutable std::mutex mutex_;
  std::condition_variable condition_;
  // Protected by mutex_. Thread-safety annotations are omitted because libc++'s condition-variable
  // wait does not preserve the lock capability through its predicate.
  bool block_deletes_ = false;
  int active_deletes_ = 0;
  int max_active_deletes_ = 0;
};

class TabletSnapshotsTest : public YBTest {
 public:
  static constexpr int kCleanupThreadPoolSize = 2;
  // Snapshot op ids start above anything LocalTabletWriter assigns to the rows written by the
  // tests, so that a flushed frontier update records exactly the snapshot op's id.
  static constexpr int64_t kSnapshotOpIndexBase = 1000000;

  void SetUp() override {
    YBTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_async_snapshot_directory_cleanup) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_snapshot_cleanup_retry_delay_ms) = 10;

    schema_ = GetSimpleTestSchema();
    schema_.InitColumnIdsByDefault();
    test_env_ = std::make_unique<SnapshotCleanupTestEnv>();
    TabletTestHarness::Options options(GetTestPath("tablet"));
    options.env = test_env_.get();
    options.table_type = TableType::YQL_TABLE_TYPE;
    SetUpHarnessOptions(&options);
    harness_ = std::make_unique<TabletTestHarness>(schema_, std::move(options));
    ASSERT_OK(harness_->Create(/* first_time = */ true));
    ASSERT_OK(harness_->Open());

    messenger_ = ASSERT_RESULT(rpc::MessengerBuilder("snapshot-cleanup-test").Build());
    ASSERT_OK(ThreadPoolBuilder("snapshot-cleanup-test")
                  .set_max_threads(kCleanupThreadPoolSize)
                  .Build(&cleanup_pool_));
  }

  void TearDown() override {
    test_env_->ReleaseDeletes();
    if (harness_) {
      harness_->tablet()->StartShutdown(DisableFlushOnShutdown::kFalse, AbortOps::kFalse);
      harness_->tablet()->CompleteShutdown();
      harness_.reset();
    }
    cleanup_pool_->Shutdown();
    messenger_->Shutdown();
    YBTest::TearDown();
  }

 protected:
  struct SnapshotPaths {
    std::string active;
    std::string tombstone;
  };

  virtual void SetUpHarnessOptions(TabletTestHarness::Options* options) {}

  void InstallCleanupPool() {
    harness_->tablet()->snapshots().SetCleanupPool(cleanup_pool_.get(), &messenger_->scheduler());
  }

  SnapshotPaths CreateSnapshotDirectory(const std::string& snapshot_id, int64_t op_index) {
    const auto snapshots_dir = harness_->tablet()->metadata()->snapshots_dir();
    CHECK_OK(test_env_->CreateDirs(snapshots_dir));
    SnapshotPaths result = {
        .active = JoinPathSegments(snapshots_dir, snapshot_id),
        .tombstone = {},
    };
    result.tombstone = TabletSnapshots::DeletedSnapshotDir(result.active, OpId(1, op_index));
    CHECK_OK(test_env_->CreateDir(result.active));
    return result;
  }

  Status DeleteSnapshot(const std::string& snapshot_id, int64_t op_index) {
    tserver::TabletSnapshotOpRequestPB request;
    request.set_snapshot_id(snapshot_id);
    SnapshotOperation operation(harness_->tablet());
    operation.AllocateRequest()->CopyFrom(request);
    operation.set_op_id(OpId(1, op_index));
    return harness_->tablet()->snapshots().Delete(operation);
  }

  Status WriteRow(int32_t key) {
    LocalTabletWriter writer(harness_->tablet());
    QLWriteRequestPB req;
    QLAddInt32HashValue(&req, key);
    QLAddInt32ColumnValue(&req, kFirstColumnId + 1, key);
    QLAddStringColumnValue(&req, kFirstColumnId + 2, "value");
    return writer.Write(&req);
  }

  Status PrepareSnapshotOperation(tserver::TabletSnapshotOpRequestPB::Operation op_type) {
    tserver::TabletSnapshotOpRequestPB request;
    request.set_operation(op_type);
    SnapshotOperation operation(harness_->tablet());
    operation.AllocateRequest()->CopyFrom(request);
    RETURN_NOT_OK(operation.Prepare(IsLeaderSide::kTrue));
    return operation.Prepare(IsLeaderSide::kFalse);
  }

  // Applies the operation the way Raft apply and bootstrap replay do, through
  // SnapshotOperation::DoReplicated, which is where the flushed frontier update happens.
  Status ReplicateSnapshotOperation(
      tserver::TabletSnapshotOpRequestPB::Operation op_type, const std::string& snapshot_id,
      int64_t op_index) {
    tserver::TabletSnapshotOpRequestPB request;
    request.set_operation(op_type);
    request.set_snapshot_id(snapshot_id);
    SnapshotOperation operation(harness_->tablet());
    operation.AllocateRequest()->CopyFrom(request);
    operation.set_op_id(OpId(1, op_index));
    operation.set_hybrid_time(harness_->clock()->Now());
    return operation.Replicated(OpId::kUnknownTerm, WasPending::kFalse);
  }

  OpId RegularDbFlushedOpId() {
    return docdb::MaxPersistentOpIdForDb(
        harness_->tablet()->regular_db(), /* invalid_if_no_new_data = */ false,
        storage::IncludeMemTableWithoutEntries::kTrue);
  }

  uint64_t NumRegularDbSSTFiles() {
    return harness_->tablet()->GetCurrentVersionNumSSTFiles();
  }

  template <class Metric, class Prototype>
  uint64_t MetricValue(const Prototype& prototype) {
    return harness_->tablet()->GetTabletMetricsEntity()->FindOrNull<Metric>(prototype)->value();
  }

  Status WaitForRemoved(const SnapshotPaths& paths) {
    return WaitFor(
        [this, &paths] {
          return !test_env_->FileExists(paths.active) && !test_env_->FileExists(paths.tombstone);
        },
        10s, "Wait for snapshot cleanup");
  }

  Schema schema_;
  std::unique_ptr<SnapshotCleanupTestEnv> test_env_;
  std::unique_ptr<ThreadPool> cleanup_pool_;
  std::unique_ptr<rpc::Messenger> messenger_;
  std::unique_ptr<TabletTestHarness> harness_;
};

TEST(TabletSnapshotPathTest, AsyncCleanupDisabledByDefault) {
  ASSERT_FALSE(FLAGS_enable_async_snapshot_directory_cleanup);
}

TEST(TabletSnapshotPathTest, DeletedSnapshotDirectoryName) {
  const std::string snapshot_dir = "/tmp/snapshots/snapshot.id";
  const auto deleted_snapshot_dir =
      TabletSnapshots::DeletedSnapshotDir(snapshot_dir, OpId(7, 1234));

  ASSERT_EQ(deleted_snapshot_dir, snapshot_dir + ".7.1234.deleted.tmp");
  ASSERT_TRUE(TabletSnapshots::IsTempSnapshotDir(deleted_snapshot_dir));
  ASSERT_TRUE(TabletSnapshots::IsDeletedSnapshotDir(deleted_snapshot_dir));
  ASSERT_EQ(
      ASSERT_RESULT(
          TabletSnapshots::ActiveSnapshotDirFromDeletedSnapshotDir(deleted_snapshot_dir)),
      snapshot_dir);
  ASSERT_FALSE(TabletSnapshots::IsDeletedSnapshotDir(snapshot_dir + ".tmp"));
  ASSERT_FALSE(
      TabletSnapshots::IsDeletedSnapshotDir(snapshot_dir + ".invalid.1234.deleted.tmp"));
}

TEST(TabletSnapshotPathTest, RecoverActivePath) {
  ASSERT_EQ(
      ASSERT_RESULT(
          TabletSnapshots::ActiveSnapshotDirFromDeletedSnapshotDir(
              "/tmp/snapshots/snapshot.id.with.dots.7.1234.deleted.tmp")),
      "/tmp/snapshots/snapshot.id.with.dots");
  ASSERT_EQ(
      ASSERT_RESULT(
          TabletSnapshots::ActiveSnapshotDirFromDeletedSnapshotDir(
              "snapshot.id.7.1234.deleted.tmp")),
      "snapshot.id");
  ASSERT_NOK(TabletSnapshots::ActiveSnapshotDirFromDeletedSnapshotDir("snapshot.id.tmp"));
  ASSERT_NOK(
      TabletSnapshots::ActiveSnapshotDirFromDeletedSnapshotDir(
          "snapshot.id.invalid.1234.deleted.tmp"));
  ASSERT_NOK(TabletSnapshots::ActiveSnapshotDirFromDeletedSnapshotDir(".7.1234.deleted.tmp"));
}

TEST_F(TabletSnapshotsTest, DeletesSynchronouslyWhenAsyncCleanupDisabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_async_snapshot_directory_cleanup) = false;

  const auto paths = CreateSnapshotDirectory("snapshot.sync.delete", 1);
  ASSERT_OK(DeleteSnapshot("snapshot.sync.delete", 1));

  // The active directory is removed synchronously and no tombstone is ever created.
  ASSERT_FALSE(test_env_->FileExists(paths.active));
  ASSERT_FALSE(test_env_->FileExists(paths.tombstone));
  ASSERT_EQ(MetricValue<AtomicGauge<uint64_t>>(METRIC_snapshot_pending_logical_deletions), 0);
  ASSERT_EQ(MetricValue<AtomicGauge<uint64_t>>(METRIC_snapshot_pending_physical_deletions), 0);
}

TEST_F(TabletSnapshotsTest, LogsSlowStepsAtInfo) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_async_snapshot_directory_cleanup) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_snapshot_op_slow_log_threshold_ms) = 0;
  StringWaiterLogSink flush_log("Snapshot flush done in");
  StringWaiterLogSink checkpoint_log("Regular DB checkpoint done in");
  StringWaiterLogSink rename_log("Snapshot dir rename done in");
  StringWaiterLogSink delete_log("Snapshot dir delete done in");

  ASSERT_OK(WriteRow(1));
  ASSERT_OK(harness_->tablet()->snapshots().Create(CreateSnapshotData{
      .snapshot_hybrid_time = HybridTime::kInvalid,
      .hybrid_time = harness_->clock()->Now(),
      .op_id = OpId(1, 1),
      .snapshot_dir = JoinPathSegments(
          harness_->tablet()->metadata()->snapshots_dir(), "snapshot.logged"),
      .schedule_id = SnapshotScheduleId::Nil(),
  }));
  ASSERT_TRUE(flush_log.IsEventOccurred());
  ASSERT_TRUE(checkpoint_log.IsEventOccurred());
  ASSERT_TRUE(rename_log.IsEventOccurred());

  ASSERT_OK(DeleteSnapshot("snapshot.logged", 2));
  ASSERT_TRUE(delete_log.IsEventOccurred());

  // Fast steps only go to VLOG(1), so pin the verbosity to keep them out of the log sink.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_snapshot_op_slow_log_threshold_ms) = 3600 * 1000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_v) = 0;
  const auto old_vlog_level = google::SetVLOGLevel("tablet_snapshots", 0);
  auto restore_vlog_level = ScopeExit([old_vlog_level] {
    google::SetVLOGLevel("tablet_snapshots", old_vlog_level);
  });
  StringWaiterLogSink fast_delete_log("Snapshot dir delete done in");
  CreateSnapshotDirectory("snapshot.fast", 3);
  ASSERT_OK(DeleteSnapshot("snapshot.fast", 3));
  ASSERT_FALSE(fast_delete_log.IsEventOccurred());
}

TEST_F(TabletSnapshotsTest, RetainsDeletionUntilCleanupPoolIsInstalled) {
  const auto paths = CreateSnapshotDirectory("snapshot.before.pool", 1);
  ASSERT_OK(DeleteSnapshot("snapshot.before.pool", 1));
  ASSERT_FALSE(test_env_->FileExists(paths.active));
  ASSERT_TRUE(test_env_->FileExists(paths.tombstone));
  ASSERT_EQ(MetricValue<AtomicGauge<uint64_t>>(METRIC_snapshot_pending_physical_deletions), 1);

  test_env_->BlockDeletes();
  SleepFor(5ms);
  InstallCleanupPool();
  ASSERT_OK(WaitFor(
      [this] { return test_env_->active_deletes() == 1; }, 10s,
      "Wait for retained snapshot cleanup"));
  const auto pending_age =
      MetricValue<FunctionGauge<uint64_t>>(METRIC_snapshot_oldest_pending_deletion_age_ms);
  ASSERT_GT(pending_age, 0);
  SleepFor(5ms);
  ASSERT_GT(
      MetricValue<FunctionGauge<uint64_t>>(METRIC_snapshot_oldest_pending_deletion_age_ms),
      pending_age);
  test_env_->ReleaseDeletes();
  ASSERT_OK(WaitForRemoved(paths));
  ASSERT_EQ(MetricValue<AtomicGauge<uint64_t>>(METRIC_snapshot_pending_physical_deletions), 0);
}

TEST_F(TabletSnapshotsTest, RetriesDirectoryCheckAndRenameFailures) {
  InstallCleanupPool();
  const auto paths = CreateSnapshotDirectory("snapshot.rename.retry", 2);
  test_env_->FailDirectoryChecks(2);
  test_env_->FailRenames(2);
  test_env_->BlockDeletes();

  ASSERT_OK(DeleteSnapshot("snapshot.rename.retry", 2));
  ASSERT_OK(WaitFor(
      [this] { return test_env_->active_deletes() == 1; }, 10s,
      "Wait for retried snapshot deletion"));
  ASSERT_EQ(MetricValue<AtomicGauge<uint64_t>>(METRIC_snapshot_pending_logical_deletions), 0);
  ASSERT_EQ(MetricValue<AtomicGauge<uint64_t>>(METRIC_snapshot_pending_physical_deletions), 1);
  test_env_->ReleaseDeletes();
  ASSERT_OK(WaitForRemoved(paths));
  ASSERT_GE(MetricValue<Counter>(METRIC_snapshot_tombstone_failures), 4);
  // Three failing cleanup passes (the fourth injected failure is consumed by the tombstone
  // attempt inside Delete, which does not schedule a retry).
  ASSERT_GE(MetricValue<Counter>(METRIC_snapshot_cleanup_retries), 3);
  ASSERT_EQ(MetricValue<Counter>(METRIC_snapshot_tombstone_successes), 1);
}

TEST_F(TabletSnapshotsTest, RetriesParentSyncFailure) {
  InstallCleanupPool();
  const auto paths = CreateSnapshotDirectory("snapshot.sync.retry", 3);
  test_env_->FailSyncs(2);

  ASSERT_OK(DeleteSnapshot("snapshot.sync.retry", 3));
  ASSERT_OK(WaitForRemoved(paths));
  ASSERT_EQ(MetricValue<Counter>(METRIC_snapshot_parent_sync_failures), 2);
  ASSERT_GE(MetricValue<Counter>(METRIC_snapshot_cleanup_retries), 1);
}

TEST_F(TabletSnapshotsTest, RetriesPhysicalDeletionFailure) {
  InstallCleanupPool();
  const auto paths = CreateSnapshotDirectory("snapshot.delete.retry", 4);
  test_env_->FailDeletes(1);

  ASSERT_OK(DeleteSnapshot("snapshot.delete.retry", 4));
  ASSERT_OK(WaitForRemoved(paths));
  ASSERT_EQ(MetricValue<Counter>(METRIC_snapshot_cleanup_failures), 1);
  ASSERT_EQ(MetricValue<Counter>(METRIC_snapshot_cleanup_successes), 1);
  ASSERT_GE(MetricValue<Counter>(METRIC_snapshot_cleanup_retries), 1);
}

TEST_F(TabletSnapshotsTest, CoalescesDuplicateDeletionRequests) {
  InstallCleanupPool();
  const auto paths = CreateSnapshotDirectory("snapshot.duplicate", 5);
  test_env_->BlockDeletes();
  ASSERT_OK(DeleteSnapshot("snapshot.duplicate", 5));
  ASSERT_OK(WaitFor(
      [this] { return test_env_->active_deletes() == 1; }, 10s,
      "Wait for first snapshot deletion"));
  ASSERT_OK(DeleteSnapshot("snapshot.duplicate", 5));
  ASSERT_EQ(MetricValue<AtomicGauge<uint64_t>>(METRIC_snapshot_pending_physical_deletions), 1);

  test_env_->ReleaseDeletes();
  ASSERT_OK(WaitForRemoved(paths));
  ASSERT_OK(WaitFor(
      [this] {
        return MetricValue<AtomicGauge<uint64_t>>(METRIC_snapshot_pending_physical_deletions) == 0;
      },
      10s, "Wait for duplicate snapshot deletion to complete"));
  ASSERT_EQ(test_env_->delete_calls(), 1);
  // The duplicate request bumped the pending entry's epoch, so the first pass's completion was
  // discarded and exactly one retry pass was scheduled to finish the deletion.
  ASSERT_EQ(MetricValue<Counter>(METRIC_snapshot_cleanup_retries), 1);
}

TEST_F(TabletSnapshotsTest, RetriesFinalParentSyncFailure) {
  InstallCleanupPool();
  const auto paths = CreateSnapshotDirectory("snapshot.final.sync", 5);
  test_env_->BlockDeletes();
  ASSERT_OK(DeleteSnapshot("snapshot.final.sync", 5));
  ASSERT_OK(WaitFor(
      [this] { return test_env_->active_deletes() == 1; }, 10s,
      "Wait for snapshot physical deletion"));
  test_env_->FailSyncs(1);
  test_env_->ReleaseDeletes();

  ASSERT_OK(WaitForRemoved(paths));
  ASSERT_OK(WaitFor(
      [this] {
        return MetricValue<AtomicGauge<uint64_t>>(METRIC_snapshot_pending_physical_deletions) == 0;
      },
      10s, "Wait for final snapshot parent sync retry"));
  ASSERT_EQ(MetricValue<Counter>(METRIC_snapshot_parent_sync_failures), 1);
  ASSERT_GE(MetricValue<Counter>(METRIC_snapshot_cleanup_retries), 1);
}

TEST_F(TabletSnapshotsTest, ScanRecoversActiveAndTombstonePair) {
  const auto paths = CreateSnapshotDirectory("snapshot.recovered", 5);
  ASSERT_OK(test_env_->CreateDir(paths.tombstone));

  InstallCleanupPool();
  ASSERT_OK(WaitForRemoved(paths));
  ASSERT_EQ(MetricValue<Counter>(METRIC_snapshot_cleanup_successes), 2);
  ASSERT_EQ(MetricValue<Counter>(METRIC_snapshot_tombstone_successes), 1);
}

TEST_F(TabletSnapshotsTest, SharedPoolBoundsCleanupConcurrency) {
  constexpr size_t kNumTablets = 4;
  std::vector<std::unique_ptr<TabletTestHarness>> harnesses;
  std::vector<SnapshotPaths> paths;
  harnesses.reserve(kNumTablets);
  paths.reserve(kNumTablets);
  test_env_->BlockDeletes();
  auto release_deletes = ScopeExit([this] { test_env_->ReleaseDeletes(); });

  for (size_t i = 0; i != kNumTablets; ++i) {
    TabletTestHarness::Options options(GetTestPath(Format("tablet-$0", i)));
    options.env = test_env_.get();
    options.tablet_id = Format("snapshot-tablet-$0", i);
    options.table_type = TableType::YQL_TABLE_TYPE;
    auto tablet_harness = std::make_unique<TabletTestHarness>(schema_, std::move(options));
    ASSERT_OK(tablet_harness->Create(/* first_time = */ true));
    ASSERT_OK(tablet_harness->Open());
    tablet_harness->tablet()->snapshots().SetCleanupPool(
        cleanup_pool_.get(), &messenger_->scheduler());

    const auto snapshot_id = Format("snapshot-$0", i);
    const auto active =
        JoinPathSegments(tablet_harness->tablet()->metadata()->snapshots_dir(), snapshot_id);
    ASSERT_OK(test_env_->CreateDirs(active));
    const auto op_index = static_cast<int64_t>(i + 1);
    paths.push_back({
        .active = active,
        .tombstone = TabletSnapshots::DeletedSnapshotDir(active, OpId(1, op_index)),
    });

    tserver::TabletSnapshotOpRequestPB request;
    request.set_snapshot_id(snapshot_id);
    SnapshotOperation operation(tablet_harness->tablet());
    operation.AllocateRequest()->CopyFrom(request);
    operation.set_op_id(OpId(1, op_index));
    ASSERT_OK(tablet_harness->tablet()->snapshots().Delete(operation));
    harnesses.push_back(std::move(tablet_harness));
  }

  ASSERT_OK(WaitFor(
      [this] { return test_env_->active_deletes() == kCleanupThreadPoolSize; }, 10s,
      "Wait for snapshot cleanup pool saturation"));
  ASSERT_EQ(test_env_->max_active_deletes(), kCleanupThreadPoolSize);
  test_env_->ReleaseDeletes();
  for (const auto& path : paths) {
    ASSERT_OK(WaitFor(
        [this, &path] {
          return !test_env_->FileExists(path.active) && !test_env_->FileExists(path.tombstone);
        },
        10s, "Wait for bounded snapshot cleanup"));
  }

  for (auto& tablet_harness : harnesses) {
    tablet_harness->tablet()->StartShutdown(DisableFlushOnShutdown::kFalse, AbortOps::kFalse);
    tablet_harness->tablet()->CompleteShutdown();
  }
}

TEST_F(TabletSnapshotsTest, SkipsTombstonePhaseDuringCleanupWhenLogicallyDeleted) {
  InstallCleanupPool();
  const auto initial_syncs = test_env_->sync_calls();

  const auto paths = CreateSnapshotDirectory("snapshot.happy.path", 7);
  ASSERT_OK(DeleteSnapshot("snapshot.happy.path", 7));
  ASSERT_OK(WaitForRemoved(paths));
  ASSERT_OK(WaitFor(
      [this] {
        return MetricValue<AtomicGauge<uint64_t>>(METRIC_snapshot_pending_physical_deletions) ==
               0;
      },
      10s, "Wait for pending deletion to complete"));

  // Exactly two parent syncs: one while tombstoning and one after the recursive deletion. The
  // cleanup pass must not re-run the tombstone phase (and its extra fsync) once logical deletion
  // has already durably completed.
  ASSERT_EQ(test_env_->sync_calls() - initial_syncs, 2);
}

TEST_F(TabletSnapshotsTest, ToleratesTombstoneRemovedOutOfBand) {
  const auto paths = CreateSnapshotDirectory("snapshot.out.of.band", 8);
  ASSERT_OK(DeleteSnapshot("snapshot.out.of.band", 8));
  ASSERT_FALSE(test_env_->FileExists(paths.active));
  ASSERT_TRUE(test_env_->FileExists(paths.tombstone));

  // Remove the tombstone out of band while the pending deletion still references it. The cleanup
  // pass skips the tombstone-phase existence checks when logical deletion already completed, so
  // it must tolerate the tombstone being gone rather than retrying forever.
  ASSERT_OK(test_env_->DeleteRecursively(paths.tombstone));
  InstallCleanupPool();
  ASSERT_OK(WaitFor(
      [this] {
        return MetricValue<AtomicGauge<uint64_t>>(METRIC_snapshot_pending_physical_deletions) ==
               0;
      },
      10s, "Wait for pending deletion to complete"));
}

TEST_F(TabletSnapshotsTest, ShutdownWaitsForRunningCleanup) {
  InstallCleanupPool();
  const auto paths = CreateSnapshotDirectory("snapshot.shutdown", 6);
  test_env_->BlockDeletes();
  ASSERT_OK(DeleteSnapshot("snapshot.shutdown", 6));
  ASSERT_OK(WaitFor(
      [this] { return test_env_->active_deletes() == 1; }, 10s,
      "Wait for blocked snapshot cleanup"));

  std::atomic<bool> shutdown_complete = false;
  TestThreadHolder shutdown_thread;
  shutdown_thread.AddThreadFunctor([this, &shutdown_complete] {
    harness_->tablet()->snapshots().StartShutdown();
    harness_->tablet()->snapshots().CompleteShutdown();
    shutdown_complete.store(true, std::memory_order_release);
  });
  SleepFor(50ms);
  ASSERT_FALSE(shutdown_complete.load(std::memory_order_acquire));

  test_env_->ReleaseDeletes();
  shutdown_thread.JoinAll();
  ASSERT_TRUE(shutdown_complete.load(std::memory_order_acquire));
  ASSERT_FALSE(test_env_->FileExists(paths.tombstone));
}

TEST_F(TabletSnapshotsTest, PrepareDoesNotFlush) {
  ASSERT_OK(WriteRow(1));
  ASSERT_OK(PrepareSnapshotOperation(tserver::TabletSnapshotOpRequestPB::CREATE_ON_TABLET));
  ASSERT_OK(PrepareSnapshotOperation(tserver::TabletSnapshotOpRequestPB::DELETE_ON_TABLET));
  ASSERT_EQ(NumRegularDbSSTFiles(), 0);
}

// DELETE_ON_TABLET writes nothing to RocksDB, so recording it in the flushed frontier only saved
// its replay on bootstrap, and that replay is a no-op (see
// SnapshotTest.UnflushedDeleteReplayedOnRestart). The synchronous flush the update requires is
// what stalled writes on busy tablets (#36655). CREATE_ON_TABLET keeps the update: replaying a
// create after history was compacted past its snapshot time would produce a different snapshot.
TEST_F(TabletSnapshotsTest, DeleteDoesNotFlushOrUpdateFlushedFrontier) {
  constexpr int64_t kDeleteOpIndex = kSnapshotOpIndexBase + 1;
  constexpr int64_t kCreateOpIndex = kSnapshotOpIndexBase + 2;
  constexpr int64_t kSecondDeleteOpIndex = kSnapshotOpIndexBase + 3;

  ASSERT_OK(WriteRow(1));
  const auto paths = CreateSnapshotDirectory("snapshot.delete", kDeleteOpIndex);
  ASSERT_OK(ReplicateSnapshotOperation(
      tserver::TabletSnapshotOpRequestPB::DELETE_ON_TABLET, "snapshot.delete", kDeleteOpIndex));
  ASSERT_FALSE(test_env_->FileExists(paths.active));
  ASSERT_TRUE(test_env_->FileExists(paths.tombstone));
  // The row is still only in the memtable and no frontier was ever recorded.
  ASSERT_EQ(NumRegularDbSSTFiles(), 0);
  ASSERT_EQ(RegularDbFlushedOpId(), OpId());

  ASSERT_OK(ReplicateSnapshotOperation(
      tserver::TabletSnapshotOpRequestPB::CREATE_ON_TABLET, "snapshot.create", kCreateOpIndex));
  ASSERT_EQ(NumRegularDbSSTFiles(), 1);
  ASSERT_EQ(RegularDbFlushedOpId(), OpId(1, kCreateOpIndex));

  ASSERT_OK(WriteRow(2));
  ASSERT_OK(ReplicateSnapshotOperation(
      tserver::TabletSnapshotOpRequestPB::DELETE_ON_TABLET, "snapshot.create",
      kSecondDeleteOpIndex));
  ASSERT_FALSE(test_env_->FileExists(
      JoinPathSegments(harness_->tablet()->metadata()->snapshots_dir(), "snapshot.create")));
  ASSERT_EQ(NumRegularDbSSTFiles(), 1);
  ASSERT_EQ(RegularDbFlushedOpId(), OpId(1, kCreateOpIndex));
}

// The flushed frontier must never advance past data that is still in the memtables: bootstrap
// skips every op at or below it, so a crash right after the frontier is saved would lose that data
// (#26910). Tablet::ModifyFlushedFrontier therefore flushes before it stamps the frontier.
// SnapshotTest.CrashAfterFlushedFrontierSaved covered this through the delete's frontier update,
// which no longer exists; the create's update is always preceded by Create's own flush.
TEST_F(TabletSnapshotsTest, ModifyFlushedFrontierFlushesBeforeStampingFrontier) {
  constexpr int64_t kFrontierOpIndex = kSnapshotOpIndexBase + 1;

  ASSERT_OK(WriteRow(1));
  ASSERT_EQ(NumRegularDbSSTFiles(), 0);

  docdb::ConsensusFrontier frontier;
  frontier.set_op_id(OpId(1, kFrontierOpIndex));
  frontier.set_hybrid_time(harness_->clock()->Now());
  ASSERT_OK(harness_->tablet()->ModifyFlushedFrontier(
      frontier, rocksdb::FrontierModificationMode::kUpdate));

  // The row reached an SST file before the frontier was stamped, so not replaying it is safe.
  ASSERT_EQ(NumRegularDbSSTFiles(), 1);
  ASSERT_EQ(RegularDbFlushedOpId(), OpId(1, kFrontierOpIndex));
}

// A tablet created with tiered storage off has no tier paths at all, not even the home one.
TEST_F(TabletSnapshotsTest, RestoreWithoutTierPaths) {
  constexpr auto kSnapshotId = "snapshot.restore";
  auto& tablet = *harness_->tablet();
  ASSERT_TRUE(tablet.metadata()->tier_paths().empty());

  ASSERT_OK(WriteRow(1));
  ASSERT_OK(tablet.Flush(FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
  ASSERT_OK(ReplicateSnapshotOperation(
      tserver::TabletSnapshotOpRequestPB::CREATE_ON_TABLET, kSnapshotId,
      kSnapshotOpIndexBase + 1));
  const auto num_records =
      ASSERT_RESULT(tablet.TEST_CountDBRecords(docdb::StorageDbType::kRegular));

  ASSERT_OK(WriteRow(2));
  ASSERT_OK(tablet.Flush(FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
  ASSERT_EQ(NumRegularDbSSTFiles(), 2);

  ASSERT_OK(ReplicateSnapshotOperation(
      tserver::TabletSnapshotOpRequestPB::RESTORE_ON_TABLET, kSnapshotId,
      kSnapshotOpIndexBase + 2));
  ASSERT_EQ(NumRegularDbSSTFiles(), 1);
  ASSERT_EQ(
      ASSERT_RESULT(tablet.TEST_CountDBRecords(docdb::StorageDbType::kRegular)), num_records);
}

// A tablet with a tier path on each of two data dirs, which stand in for two disks. A hard link
// cannot cross disks, so a snapshot has to keep the SST files of each tier path on its disk.
class TabletTierSnapshotsTest : public TabletSnapshotsTest {
 public:
  static constexpr uint32_t kHomePathId = 0;
  static constexpr uint32_t kOtherPathId = 1;
  static constexpr auto kSnapshotId = "snapshot.tiers";

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tiered_storage) = true;
    TabletSnapshotsTest::SetUp();
    ASSERT_EQ(metadata()->tier_paths().size(), 2);
  }

 protected:
  void SetUpHarnessOptions(TabletTestHarness::Options* options) override {
    options->extra_data_dirs.emplace_back(GetTestPath("tablet_hdd"), "hdd");
  }

  RaftGroupMetadata* metadata() { return harness_->tablet()->metadata(); }

  Status WriteRowAndFlush(int32_t key) {
    RETURN_NOT_OK(WriteRow(key));
    return harness_->tablet()->Flush(FlushMode::kSync, rocksdb::FlushReason::kTestOnly);
  }

  // Leaves the tablet as an unfinished tier migration does: an SST file with row 1 on the home
  // tier path, and one with row 2 on the other tier path.
  Status WriteSstFileToEachTierPath() {
    RETURN_NOT_OK(WriteRowAndFlush(1));
    RETURN_NOT_OK(harness_->tablet()->SetTierMigrationTarget(
        metadata()->tier_paths()[kOtherPathId].tier, kOtherPathId));
    RETURN_NOT_OK(WriteRowAndFlush(2));
    return CheckSstFilesPerTierPath(harness_->tablet(), 1, 1);
  }

  static Status CheckSstFilesPerTierPath(
      const TabletPtr& tablet, uint32_t on_home_path, uint32_t on_other_path) {
    const auto info = VERIFY_RESULT(tablet->GetTierInfo());
    SCHECK_EQ(info.tier_paths.size(), 2, IllegalState, "Unexpected number of tier paths");
    SCHECK_EQ(
        Format("$0 + $1", info.tier_paths[kHomePathId].sst_count,
               info.tier_paths[kOtherPathId].sst_count),
        Format("$0 + $1", on_home_path, on_other_path), IllegalState,
        "Unexpected number of SST files on the home and on the other tier path");
    SCHECK_EQ(info.unmatched_sst_count, 0, IllegalState, "SST files outside of the tier paths");
    return Status::OK();
  }

  // Entry i is where the snapshot keeps the SST files of tier path i.
  std::vector<std::string> SnapshotDirs(const std::string& snapshot_id = kSnapshotId) {
    auto result =
        metadata()->TierPathDirs(JoinPathSegments(metadata()->snapshots_dir(), snapshot_id));
    CHECK_EQ(result.size(), 2);
    return result;
  }

  size_t NumFilesWithSuffix(const std::string& dir, const std::string& suffix) {
    std::vector<std::string> files;
    if (!test_env_->GetChildren(dir, ExcludeDots::kTrue, &files).ok()) {
      return 0;
    }
    return std::count_if(files.begin(), files.end(), [&suffix](const std::string& file) {
      return file.ends_with(suffix);
    });
  }

  // Number of SST files of the regular DB in dir, 0 when there is no such directory.
  size_t NumSstFiles(const std::string& dir) { return NumFilesWithSuffix(dir, ".sst"); }

  // Entries of every snapshots dir of the tablet, as "<tier path id>/<name>".
  std::vector<std::string> SnapshotsDirsEntries() {
    std::vector<std::string> result;
    const auto dirs = metadata()->TierPathDirs(metadata()->snapshots_dir());
    for (size_t i = 0; i != dirs.size(); ++i) {
      std::vector<std::string> entries;
      if (test_env_->GetChildren(dirs[i], ExcludeDots::kTrue, &entries).ok()) {
        for (const auto& entry : entries) {
          result.push_back(Format("$0/$1", i, entry));
        }
      }
    }
    std::sort(result.begin(), result.end());
    return result;
  }

  Status CreateSnapshot(int64_t op_index) {
    return ReplicateSnapshotOperation(
        tserver::TabletSnapshotOpRequestPB::CREATE_ON_TABLET, kSnapshotId, op_index);
  }

  // Swaps the SST files that the snapshot keeps for the home and for the other tier path.
  Status SwapSnapshotSstFiles() {
    const auto dirs = SnapshotDirs();
    std::vector<std::string> files[2];
    for (size_t i = 0; i != 2; ++i) {
      RETURN_NOT_OK(test_env_->GetChildren(dirs[i], ExcludeDots::kTrue, &files[i]));
    }
    for (size_t i = 0; i != 2; ++i) {
      for (const auto& file : files[i]) {
        if (file.find(".sst") != std::string::npos) {
          RETURN_NOT_OK(test_env_->RenameFile(
              JoinPathSegments(dirs[i], file), JoinPathSegments(dirs[1 - i], file)));
        }
      }
    }
    return Status::OK();
  }

  Result<size_t> NumRecords(const TabletPtr& tablet) {
    return tablet->TEST_CountDBRecords(docdb::StorageDbType::kRegular);
  }

  // Creates and opens the split child that covers the lower or the upper half of the hash range.
  Result<TabletPtr> CreateAndOpenSplitChild(bool lower_half) {
    const auto split_hash_code = std::numeric_limits<docdb::DocKeyHash>::max() / 2;
    const auto split_partition_key =
        dockv::PartitionSchema::EncodeMultiColumnHashValue(split_hash_code);
    dockv::KeyBytes split_doc_key;
    dockv::DocKeyEncoderAfterTableIdStep(&split_doc_key).Hash(
        split_hash_code, dockv::KeyEntryValues());

    auto partition = *metadata()->partition();
    docdb::KeyBounds key_bounds;
    if (lower_half) {
      partition.set_partition_key_end(split_partition_key);
      key_bounds.upper = split_doc_key;
    } else {
      partition.set_partition_key_start(split_partition_key);
      key_bounds.lower = split_doc_key;
    }
    const auto child_id =
        Format("$0-$1", harness_->tablet()->tablet_id(), lower_half ? "lower" : "upper");
    RETURN_NOT_OK(harness_->tablet()->CreateSplitChildTablet(
        child_id, partition, key_bounds, OpId{}, HybridTime{}));
    return harness_->OpenTablet(child_id);
  }
};

TEST_F(TabletTierSnapshotsTest, CreateKeepsSstFilesOnTheirTierPath) {
  ASSERT_OK(WriteSstFileToEachTierPath());
  ASSERT_OK(CreateSnapshot(kSnapshotOpIndexBase + 1));

  const auto dirs = SnapshotDirs();
  ASSERT_TRUE(dirs[kOtherPathId].starts_with(
      GetDataRootFromTabletDir(metadata()->tier_paths()[kOtherPathId].path)))
      << AsString(dirs);
  ASSERT_EQ(NumSstFiles(dirs[kHomePathId]), 1);
  ASSERT_EQ(NumSstFiles(dirs[kOtherPathId]), 1);
  ASSERT_TRUE(test_env_->FileExists(JoinPathSegments(dirs[kHomePathId], "CURRENT")));
  ASSERT_FALSE(test_env_->FileExists(JoinPathSegments(dirs[kOtherPathId], "CURRENT")));
  // No temporary directory is left on either disk.
  ASSERT_EQ(
      AsString(SnapshotsDirsEntries()),
      AsString(std::vector<std::string>{Format("0/$0", kSnapshotId), Format("1/$0", kSnapshotId)}));
  ASSERT_OK(CheckSstFilesPerTierPath(harness_->tablet(), 1, 1));
}

// A snapshot of a tablet with nothing on the other tier path takes no directory there.
TEST_F(TabletTierSnapshotsTest, CreateWithAllSstFilesOnHomeTierPath) {
  ASSERT_OK(WriteRowAndFlush(1));
  ASSERT_OK(CreateSnapshot(kSnapshotOpIndexBase + 1));

  ASSERT_EQ(NumSstFiles(SnapshotDirs()[kHomePathId]), 1);
  ASSERT_EQ(
      AsString(SnapshotsDirsEntries()),
      AsString(std::vector<std::string>{Format("0/$0", kSnapshotId)}));
}

TEST_F(TabletTierSnapshotsTest, DeleteRemovesEveryTierPathDir) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_async_snapshot_directory_cleanup) = false;
  ASSERT_OK(WriteSstFileToEachTierPath());
  ASSERT_OK(CreateSnapshot(kSnapshotOpIndexBase + 1));
  ASSERT_EQ(SnapshotsDirsEntries().size(), 2);

  ASSERT_OK(DeleteSnapshot(kSnapshotId, kSnapshotOpIndexBase + 2));
  ASSERT_EQ(AsString(SnapshotsDirsEntries()), "[]");
  // The tablet does not lose the files the snapshot had hard links to.
  ASSERT_OK(CheckSstFilesPerTierPath(harness_->tablet(), 1, 1));
  ASSERT_EQ(ASSERT_RESULT(NumRecords(harness_->tablet())), 2);
}

TEST_F(TabletTierSnapshotsTest, AsyncDeleteRemovesEveryTierPathDir) {
  InstallCleanupPool();
  ASSERT_OK(WriteSstFileToEachTierPath());
  ASSERT_OK(CreateSnapshot(kSnapshotOpIndexBase + 1));
  ASSERT_EQ(SnapshotsDirsEntries().size(), 2);

  ASSERT_OK(DeleteSnapshot(kSnapshotId, kSnapshotOpIndexBase + 2));
  // The delete renames each directory before it returns, so that none of them is a snapshot.
  for (const auto& dir : SnapshotDirs()) {
    ASSERT_FALSE(test_env_->FileExists(dir)) << dir;
  }
  ASSERT_OK(WaitFor(
      [this] { return SnapshotsDirsEntries().empty(); }, 10s,
      "Wait for snapshot cleanup on every tier path"));
}

// A tablet that went down in the middle of a delete can have a tombstone on any tier path.
TEST_F(TabletTierSnapshotsTest, ScanFindsTombstonesOnEveryTierPath) {
  std::vector<std::string> tombstones;
  for (const auto& dir : SnapshotDirs()) {
    tombstones.push_back(TabletSnapshots::DeletedSnapshotDir(dir, OpId(1, 5)));
    ASSERT_OK(test_env_->CreateDirs(tombstones.back()));
  }
  ASSERT_EQ(SnapshotsDirsEntries().size(), 2);

  InstallCleanupPool();
  ASSERT_OK(WaitFor(
      [this] { return SnapshotsDirsEntries().empty(); }, 10s,
      "Wait for snapshot cleanup on every tier path"));
}

TEST_F(TabletTierSnapshotsTest, RestorePutsSstFilesBackOnTheirTierPath) {
  ASSERT_OK(WriteSstFileToEachTierPath());
  ASSERT_OK(CreateSnapshot(kSnapshotOpIndexBase + 1));
  const auto num_records = ASSERT_RESULT(NumRecords(harness_->tablet()));

  // Rows past the snapshot, on the other tier path.
  ASSERT_OK(WriteRowAndFlush(3));
  ASSERT_OK(WriteRowAndFlush(4));
  ASSERT_OK(CheckSstFilesPerTierPath(harness_->tablet(), 1, 3));
  ASSERT_GT(ASSERT_RESULT(NumRecords(harness_->tablet())), num_records);

  ASSERT_OK(ReplicateSnapshotOperation(
      tserver::TabletSnapshotOpRequestPB::RESTORE_ON_TABLET, kSnapshotId,
      kSnapshotOpIndexBase + 2));
  ASSERT_OK(CheckSstFilesPerTierPath(harness_->tablet(), 1, 1));
  ASSERT_EQ(ASSERT_RESULT(NumRecords(harness_->tablet())), num_records);

  // The restored tablet shares files with the snapshot on both disks, and must survive losing it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_async_snapshot_directory_cleanup) = false;
  ASSERT_OK(DeleteSnapshot(kSnapshotId, kSnapshotOpIndexBase + 3));
  ASSERT_EQ(AsString(SnapshotsDirsEntries()), "[]");
  ASSERT_EQ(ASSERT_RESULT(NumRecords(harness_->tablet())), num_records);
  ASSERT_OK(WriteRowAndFlush(5));
  ASSERT_GT(ASSERT_RESULT(NumRecords(harness_->tablet())), num_records);
}

// The copy of a snapshot that a restore of the sequences data reads has the SST files of each tier
// path linked on the disk of that path, and is opened with its directories as the db paths.
TEST_F(TabletTierSnapshotsTest, RestoreToTemporaryLinksSstFilesOfEveryTierPath) {
  const auto snapshot_id = TxnSnapshotId::GenerateRandom();
  ASSERT_OK(WriteSstFileToEachTierPath());
  const auto restore_at = harness_->clock()->Now();
  ASSERT_OK(WriteRowAndFlush(3));
  ASSERT_OK(CheckSstFilesPerTierPath(harness_->tablet(), 1, 2));
  ASSERT_OK(ReplicateSnapshotOperation(
      tserver::TabletSnapshotOpRequestPB::CREATE_ON_TABLET, snapshot_id.ToString(),
      kSnapshotOpIndexBase + 1));

  // The second pass has to replace what the first one left on both disks.
  for (int pass = 0; pass != 2; ++pass) {
    SCOPED_TRACE(Format("Pass $0", pass));
    const auto temp_dir = ASSERT_RESULT(
        harness_->tablet()->snapshots().RestoreToTemporary(snapshot_id, restore_at));
    const auto temp_dirs = metadata()->TierPathDirs(temp_dir);
    ASSERT_EQ(temp_dirs.size(), 2);
    ASSERT_EQ(NumSstFiles(temp_dirs[kHomePathId]), 1);
    ASSERT_EQ(NumSstFiles(temp_dirs[kOtherPathId]), 2);

    rocksdb::Options rocksdb_options;
    harness_->tablet()->InitRocksDBOptions(
        &rocksdb_options, "TMP: ", docdb::StorageDbType::kRegular);
    rocksdb_options.compaction_style = rocksdb::kCompactionStyleNone;
    rocksdb_options.db_paths.clear();
    for (const auto& dir : temp_dirs) {
      rocksdb_options.db_paths.emplace_back(dir, std::numeric_limits<uint64_t>::max());
    }
    // Fails when a file is not in the db path that the MANIFEST has for it.
    auto db = ASSERT_RESULT(rocksdb::DB::Open(rocksdb_options, temp_dir));
    std::vector<rocksdb::LiveFileMetaData> files;
    db->GetLiveFilesMetaData(&files);
    ASSERT_EQ(files.size(), 3);
  }
}

// The MANIFEST of a snapshot has the path ids of the tablet it was taken on. A tablet with the
// tier paths in another order, e.g. a clone, has the files of the snapshot under other path ids.
TEST_F(TabletTierSnapshotsTest, RestoreFindsSstFilesOnAnotherTierPath) {
  ASSERT_OK(WriteRowAndFlush(1));
  ASSERT_OK(WriteRowAndFlush(2));
  ASSERT_OK(harness_->tablet()->SetTierMigrationTarget(
      metadata()->tier_paths()[kOtherPathId].tier, kOtherPathId));
  ASSERT_OK(WriteRowAndFlush(3));
  ASSERT_OK(CheckSstFilesPerTierPath(harness_->tablet(), 2, 1));
  ASSERT_OK(CreateSnapshot(kSnapshotOpIndexBase + 1));
  const auto num_records = ASSERT_RESULT(NumRecords(harness_->tablet()));

  ASSERT_OK(SwapSnapshotSstFiles());
  ASSERT_OK(ReplicateSnapshotOperation(
      tserver::TabletSnapshotOpRequestPB::RESTORE_ON_TABLET, kSnapshotId,
      kSnapshotOpIndexBase + 2));
  ASSERT_OK(CheckSstFilesPerTierPath(harness_->tablet(), 1, 2));
  ASSERT_EQ(ASSERT_RESULT(NumRecords(harness_->tablet())), num_records);
}

// The files a restore replaces are gone from every tier path, not only from the home one. The
// restore has to delete them: RocksDB removes at open only a file whose number no live file has,
// so a file with the number of a restored one would stay where it is.
TEST_F(TabletTierSnapshotsTest, RestoreDropsNewerSstFilesOfEveryTierPath) {
  ASSERT_OK(WriteRowAndFlush(1));
  ASSERT_OK(CreateSnapshot(kSnapshotOpIndexBase + 1));
  const auto num_records = ASSERT_RESULT(NumRecords(harness_->tablet()));

  ASSERT_OK(harness_->tablet()->SetTierMigrationTarget(
      metadata()->tier_paths()[kOtherPathId].tier, kOtherPathId));
  ASSERT_OK(WriteRowAndFlush(2));
  ASSERT_OK(CheckSstFilesPerTierPath(harness_->tablet(), 1, 1));
  const auto other_tier_path = metadata()->tier_paths()[kOtherPathId].path;
  ASSERT_EQ(NumSstFiles(other_tier_path), 1);

  // A file on the other tier path with the number of the file that the snapshot has on the home
  // one, as a flush leaves after an earlier restore took the file numbers back.
  const auto snapshot_dir = SnapshotDirs()[kHomePathId];
  std::vector<std::string> snapshot_files;
  ASSERT_OK(test_env_->GetChildren(snapshot_dir, ExcludeDots::kTrue, &snapshot_files));
  for (const auto& file : snapshot_files) {
    if (file.find(".sst") != std::string::npos) {
      ASSERT_OK(env_util::CopyFile(
          test_env_.get(), JoinPathSegments(snapshot_dir, file),
          JoinPathSegments(other_tier_path, file)));
    }
  }
  ASSERT_EQ(NumSstFiles(other_tier_path), 2);

  ASSERT_OK(ReplicateSnapshotOperation(
      tserver::TabletSnapshotOpRequestPB::RESTORE_ON_TABLET, kSnapshotId,
      kSnapshotOpIndexBase + 2));
  ASSERT_OK(CheckSstFilesPerTierPath(harness_->tablet(), 1, 0));
  ASSERT_EQ(NumSstFiles(other_tier_path), 0);
  ASSERT_EQ(ASSERT_RESULT(NumRecords(harness_->tablet())), num_records);
}

TEST_F(TabletTierSnapshotsTest, SplitChildrenGetSstFilesOfEveryTierPath) {
  ASSERT_OK(WriteSstFileToEachTierPath());
  const auto num_records = ASSERT_RESULT(NumRecords(harness_->tablet()));

  size_t num_child_records = 0;
  for (bool lower_half : {true, false}) {
    auto child = ASSERT_RESULT(CreateAndOpenSplitChild(lower_half));
    auto shutdown_child = ScopeExit([&child] {
      child->StartShutdown(DisableFlushOnShutdown::kFalse, AbortOps::kFalse);
      child->CompleteShutdown();
    });
    ASSERT_OK(CheckSstFilesPerTierPath(child, 1, 1));
    // Reads the files on both tier paths.
    num_child_records += ASSERT_RESULT(NumRecords(child));
  }
  ASSERT_EQ(num_child_records, num_records);
  ASSERT_OK(CheckSstFilesPerTierPath(harness_->tablet(), 1, 1));
}

}  // namespace
}  // namespace yb::tablet
