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

#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "yb/common/hybrid_time.h"
#include "yb/common/schema.h"
#include "yb/common/snapshot.h"
#include "yb/common/transaction_error.h"

#include "yb/docdb/docdb.pb.h"
#include "yb/dockv/value_type.h"

#include "yb/master/async_snapshot_tasks.h"
#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager.h"
#include "yb/master/master.h"
#include "yb/master/master_backup.pb.h"
#include "yb/master/master_error.h"
#include "yb/master/master_heartbeat.pb.h"
#include "yb/master/master_snapshot_coordinator.h"
#include "yb/master/mini_master.h"
#include "yb/master/restoration_state.h"
#include "yb/master/snapshot_coordinator_context.h"
#include "yb/master/snapshot_schedule_state.h"
#include "yb/master/snapshot_state.h"
#include "yb/master/sys_catalog.h"

#include "yb/rpc/io_thread_pool.h"
#include "yb/rpc/scheduler.h"

#include "yb/server/logical_clock.h"

#include "yb/tablet/operations/operation.h"
#include "yb/tablet/operations/snapshot_operation.h"
#include "yb/tablet/operations/write_operation.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/backup.pb.h"
#include "yb/tserver/tserver_error.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/monotime.h"
#include "yb/util/port_picker.h"
#include "yb/util/result.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"

DECLARE_bool(TEST_disable_cdc_state_insert_on_setup);
DECLARE_bool(TEST_enable_sync_points);
DECLARE_bool(TEST_mark_snapshot_as_failed);
DECLARE_bool(catalog_manager_check_ts_count_for_create_table);
DECLARE_bool(enable_ysql);
DECLARE_int64(max_concurrent_restoration_rpcs);
DECLARE_bool(reject_writes_when_disk_full);
DECLARE_uint64(snapshot_coordinator_poll_interval_ms);
DECLARE_uint32(tablet_replicas_per_gib_limit);

using namespace std::literals;

namespace yb::master {

namespace {

class StubSnapshotCoordinatorContext : public SnapshotCoordinatorContext {
 public:
  TabletInfos GetTabletInfos(const std::vector<TabletId>& ids) override {
    return TabletInfos(ids.size());
  }

  AsyncTabletSnapshotOpPtr CreateAsyncTabletSnapshotOp(
      const TabletInfoPtr& tablet, const std::string& snapshot_id,
      tserver::TabletSnapshotOpRequestPB::Operation operation, const LeaderEpoch& epoch,
      TabletSnapshotOperationCallback callback) override {
    return nullptr;
  }

  void ScheduleTabletSnapshotOp(const AsyncTabletSnapshotOpPtr& operation) override {}

  Result<SysRowEntries> CollectEntriesForSnapshot(
      const google::protobuf::RepeatedPtrField<TableIdentifierPB>& tables,
      IncludeHiddenTables include_hidden_tables) override {
    return SysRowEntries();
  }

  Status RestoreSysCatalog(
      SnapshotScheduleRestoration* restoration, tablet::Tablet* tablet, bool leader_mode,
      Status* complete_status) override {
    return Status::OK();
  }

  Status VerifyRestoredObjects(
      const std::unordered_map<std::string, SysRowEntryType>& objects,
      const google::protobuf::RepeatedPtrField<TableIdentifierPB>& tables) override {
    return Status::OK();
  }

  Status CheckNoYsqlDdlVerificationInProgress(const NamespaceId& namespace_id) const override {
    return Status::OK();
  }

  void CleanupHiddenObjects(
      const ScheduleMinRestoreTime& schedule_min_restore_time, const LeaderEpoch& epoch) override {}

  const Schema& schema() override {
    return schema_;
  }

  Status Submit(std::unique_ptr<tablet::Operation> operation, int64_t leader_term) override {
    return Status::OK();
  }

  void PrepareRestore(const TxnSnapshotRestorationId& restoration_id) override {}

  rpc::Scheduler& Scheduler() override {
    LOG(FATAL) << "Unexpected Scheduler() call";
  }

  int64_t LeaderTerm() override {
    return 1;
  }

  server::Clock* Clock() override {
    return nullptr;
  }

  Result<size_t> GetNumLiveTServersForActiveCluster() override {
    return 1;
  }

  Result<scoped_refptr<TableInfo>> GetTableById(const TableId& table_id) const override {
    return STATUS(NotFound, "Not implemented");
  }

  void AddPendingBackFill(const TableId& id) override {}

  Status AdvanceOidCounters(const NamespaceId& namespace_id) override {
    return Status::OK();
  }

  PitrCount pitr_count() const override {
    return 0;
  }

  Result<SysRowEntries> CollectEntriesAsOfTime(
      const NamespaceId& namespace_id, CollectFlags flags, HybridTime read_time,
      CoarseTimePoint deadline) override {
    return SysRowEntries();
  }

 private:
  Schema schema_;
};

class ManualAsyncTabletSnapshotOp : public AsyncTabletSnapshotOp {
 public:
  ManualAsyncTabletSnapshotOp(
      const TabletInfoPtr& tablet, const std::string& snapshot_id,
      tserver::TabletSnapshotOpRequestPB::Operation op, LeaderEpoch epoch,
      TabletSnapshotOperationCallback callback)
      : AsyncTabletSnapshotOp(
            /* master= */ nullptr, /* callback_pool= */ nullptr, tablet, snapshot_id, op,
            std::move(epoch)),
        tablet_id_(tablet->tablet_id()),
        snapshot_id_(
            snapshot_id.empty() ? TxnSnapshotId::Nil()
                                : CHECK_RESULT(FullyDecodeTxnSnapshotId(snapshot_id))),
        op_type_(op),
        test_callback_(std::move(callback)) {}

  ~ManualAsyncTabletSnapshotOp() override {
    state_.store(server::MonitoredTaskState::kComplete, std::memory_order_release);
  }

  const TabletId& tablet_id_copy() const { return tablet_id_; }
  const TxnSnapshotId& decoded_snapshot_id() const { return snapshot_id_; }
  tserver::TabletSnapshotOpRequestPB::Operation op_type() const { return op_type_; }

  void InvokeCallback(Result<const tserver::TabletSnapshotOpResponsePB&> resp) {
    test_callback_(std::move(resp));
  }

 private:
  TabletId tablet_id_;
  TxnSnapshotId snapshot_id_;
  tserver::TabletSnapshotOpRequestPB::Operation op_type_;
  TabletSnapshotOperationCallback test_callback_;
};

// Deterministic coordinator context that records scheduled tablet snapshot RPCs so tests can fire
// callbacks in any exact interleaving across multiple snapshots.
class ManualCallbackCoordinatorContext : public StubSnapshotCoordinatorContext {
 public:
  explicit ManualCallbackCoordinatorContext(tablet::TabletPtr sys_catalog_tablet)
      : schema_(SysCatalogTable::BuildTableSchema()),
        sys_catalog_tablet_(std::move(sys_catalog_tablet)),
        clock_(server::LogicalClock::CreateStartingAt(HybridTime::FromMicros(1000))),
        io_thread_pool_("test_snap_io", 1),
        scheduler_(&io_thread_pool_.io_service()),
        dummy_table_info_(make_scoped_refptr<TableInfo>("test-table", /* colocated= */ false)) {
    CHECK_OK(clock_->Init());
  }

  ~ManualCallbackCoordinatorContext() override {
    Shutdown();
  }

  void set_coordinator(MasterSnapshotCoordinator* coordinator) {
    coordinator_ = coordinator;
  }

  void set_collect_tablets(std::vector<TabletId> tablet_ids) {
    std::lock_guard l(mu_);
    collect_tablet_ids_ = std::move(tablet_ids);
    collect_status_ = Status::OK();
  }

  void set_collect_error(Status status) {
    std::lock_guard l(mu_);
    collect_status_ = std::move(status);
  }

  void set_defer_create_submit(bool defer) {
    std::lock_guard l(mu_);
    defer_create_submit_ = defer;
  }

  void set_apply_write_ops(bool apply) {
    std::lock_guard l(mu_);
    apply_write_ops_ = apply;
  }

  void set_fail_next_write_count(size_t count) {
    std::lock_guard l(mu_);
    fail_next_write_count_ = count;
  }

  void set_defer_write_ops(bool defer) {
    std::lock_guard l(mu_);
    defer_write_ops_ = defer;
  }

  Status WaitForDeferredWriteCount(size_t expected_count) {
    return WaitFor(
        [&]() -> Result<bool> {
          std::lock_guard l(mu_);
          return deferred_writes_.size() >= expected_count;
        },
        10s, Format("Wait for $0 deferred writes", expected_count));
  }

  size_t DeferredWriteCount() {
    std::lock_guard l(mu_);
    return deferred_writes_.size();
  }

  Status ApplyNextDeferredWrite() {
    DeferredWrite write;
    {
      std::lock_guard l(mu_);
      SCHECK(!deferred_writes_.empty(), IllegalState, "No deferred write");
      write = std::move(deferred_writes_.front());
      deferred_writes_.pop_front();
    }
    for (const auto& [k, v] : write.pairs) {
      RETURN_NOT_OK(coordinator_->ApplyWritePair(k, v));
      std::lock_guard l(mu_);
      applied_writes_.emplace_back(k, v);
    }
    write.op->CompleteWithStatus(Status::OK());
    return Status::OK();
  }

  void mark_tablet_deleted(const TabletId& id) {
    std::lock_guard l(mu_);
    deleted_tablets_.insert(id);
  }

  void mark_tablet_missing(const TabletId& id) {
    std::lock_guard l(mu_);
    missing_tablets_.insert(id);
  }

  std::vector<std::pair<std::string, std::string>> applied_writes() {
    std::lock_guard l(mu_);
    return applied_writes_;
  }

  Result<TxnSnapshotId> ApplyDeferredCreate() {
    std::unique_ptr<tablet::Operation> op;
    {
      std::lock_guard l(mu_);
      SCHECK(!deferred_creates_.empty(), IllegalState, "No deferred create operation");
      op = std::move(deferred_creates_.front());
      deferred_creates_.pop_front();
    }
    auto* snap_op = static_cast<tablet::SnapshotOperation*>(op.get());
    const auto snap_id = VERIFY_RESULT(
        FullyDecodeTxnSnapshotId(snap_op->request()->snapshot_id()));
    SnapshotState state(this, snap_id, snap_op->request()->ToGoogleProtobuf());
    docdb::KeyValueWriteBatchPB batch;
    RETURN_NOT_OK(state.StoreToWriteBatch(&batch));
    const auto& pair = batch.write_pairs(0);
    RETURN_NOT_OK(coordinator_->ApplyWritePair(pair.key(), pair.value()));
    snap_op->CompleteWithStatus(Status::OK());
    return snap_id;
  }

  Status AbortDeferredCreate(const Status& status) {
    std::unique_ptr<tablet::Operation> op;
    {
      std::lock_guard l(mu_);
      SCHECK(!deferred_creates_.empty(), IllegalState, "No deferred create operation");
      op = std::move(deferred_creates_.front());
      deferred_creates_.pop_front();
    }
    op->CompleteWithStatus(status);
    return Status::OK();
  }

  void Shutdown() {
    if (shutdown_) {
      return;
    }
    shutdown_ = true;
    // Abort unapplied writes as Raft does on shutdown: the submitted WriteQuery is owned by the
    // operation's completion callback and leaks if the operation is dropped uncompleted.
    std::deque<DeferredWrite> deferred_writes;
    {
      std::lock_guard l(mu_);
      deferred_writes.swap(deferred_writes_);
    }
    for (auto& write : deferred_writes) {
      write.op->CompleteWithStatus(STATUS(Aborted, "Coordinator context shutting down"));
    }
    scheduler_.Shutdown();
    io_thread_pool_.Shutdown();
    io_thread_pool_.Join();
  }

  TabletInfos GetTabletInfos(const std::vector<TabletId>& ids) override {
    std::lock_guard l(mu_);
    TabletInfos result;
    result.reserve(ids.size());
    for (const auto& id : ids) {
      if (missing_tablets_.contains(id)) {
        result.push_back(nullptr);
        continue;
      }
      auto info = std::make_shared<TabletInfo>(dummy_table_info_, id);
      if (deleted_tablets_.contains(id)) {
        auto lock = info->LockForWrite();
        lock.mutable_data()->pb.set_state(SysTabletsEntryPB::DELETED);
        lock.Commit();
      }
      result.push_back(std::move(info));
    }
    return result;
  }

  AsyncTabletSnapshotOpPtr CreateAsyncTabletSnapshotOp(
      const TabletInfoPtr& tablet, const std::string& snapshot_id,
      tserver::TabletSnapshotOpRequestPB::Operation operation, const LeaderEpoch& epoch,
      TabletSnapshotOperationCallback callback) override {
    return std::make_shared<ManualAsyncTabletSnapshotOp>(
        tablet, snapshot_id, operation, epoch, std::move(callback));
  }

  void ScheduleTabletSnapshotOp(const AsyncTabletSnapshotOpPtr& operation) override {
    auto op = std::static_pointer_cast<ManualAsyncTabletSnapshotOp>(operation);
    std::lock_guard l(mu_);
    pending_ops_.push_back(std::move(op));
  }

  const Schema& schema() override {
    return schema_;
  }

  Status Submit(std::unique_ptr<tablet::Operation> operation, int64_t leader_term) override {
    if (auto* snap_op = dynamic_cast<tablet::SnapshotOperation*>(operation.get())) {
      const auto snap_id = VERIFY_RESULT(
          FullyDecodeTxnSnapshotId(snap_op->request()->snapshot_id()));
      if (snap_op->operation() == tserver::TabletSnapshotOpRequestPB::CREATE_ON_MASTER) {
        {
          std::lock_guard l(mu_);
          if (defer_create_submit_) {
            deferred_creates_.push_back(std::move(operation));
            return Status::OK();
          }
        }
        SnapshotState state(this, snap_id, snap_op->request()->ToGoogleProtobuf());
        docdb::KeyValueWriteBatchPB batch;
        RETURN_NOT_OK(state.StoreToWriteBatch(&batch));
        const auto& pair = batch.write_pairs(0);
        RETURN_NOT_OK(coordinator_->ApplyWritePair(pair.key(), pair.value()));
      } else if (snap_op->operation() == tserver::TabletSnapshotOpRequestPB::DELETE_ON_MASTER) {
        ListSnapshotsResponsePB list_resp;
        RETURN_NOT_OK(coordinator_->ListSnapshots(
            snap_id, /* list_deleted= */ true, ListSnapshotsDetailOptionsPB(), &list_resp));
        SCHECK_EQ(list_resp.snapshots_size(), 1, NotFound, "Snapshot not found for delete");
        auto entry = list_resp.snapshots(0).entry();
        entry.set_state(SysSnapshotEntryPB::DELETING);
        for (auto& tablet : *entry.mutable_tablet_snapshots()) {
          tablet.set_state(SysSnapshotEntryPB::DELETING);
        }
        SnapshotState state(this, snap_id, entry);
        docdb::KeyValueWriteBatchPB batch;
        RETURN_NOT_OK(state.StoreToWriteBatch(&batch));
        const auto& pair = batch.write_pairs(0);
        RETURN_NOT_OK(coordinator_->ApplyWritePair(pair.key(), pair.value()));
      }
      snap_op->CompleteWithStatus(Status::OK());
      return Status::OK();
    }

    if (auto* write_op = dynamic_cast<tablet::WriteOperation*>(operation.get())) {
      bool should_apply = false;
      bool should_fail = false;
      bool should_defer = false;
      {
        std::lock_guard l(mu_);
        should_apply = apply_write_ops_;
        should_defer = defer_write_ops_;
        if (should_apply && fail_next_write_count_ > 0) {
          --fail_next_write_count_;
          should_fail = true;
        }
      }
      if (should_apply && coordinator_ != nullptr) {
        if (sys_catalog_tablet_) {
          operation->SetTablet(sys_catalog_tablet_);
        }
        std::vector<std::pair<std::string, std::string>> pairs;
        for (const auto& pair : write_op->request()->write_batch().write_pairs()) {
          pairs.emplace_back(pair.key().ToBuffer(), pair.value().ToBuffer());
        }
        if (should_defer) {
          std::lock_guard l(mu_);
          deferred_writes_.push_back(DeferredWrite{
              .op = std::shared_ptr<tablet::Operation>(std::move(operation)),
              .pairs = std::move(pairs),
          });
          return Status::OK();
        }
        scheduler_.io_service().post(
            [this, op = std::shared_ptr<tablet::Operation>(std::move(operation)),
             pairs = std::move(pairs), should_fail]() {
              if (should_fail) {
                op->CompleteWithStatus(STATUS(Aborted, "transient write failure"));
                return;
              }
              for (const auto& [k, v] : pairs) {
                CHECK_OK(coordinator_->ApplyWritePair(k, v));
                std::lock_guard l(mu_);
                applied_writes_.emplace_back(k, v);
              }
              op->CompleteWithStatus(Status::OK());
            });
        return Status::OK();
      }
    }

    if (sys_catalog_tablet_) {
      operation->SetTablet(sys_catalog_tablet_);
    }
    operation->CompleteWithStatus(Status::OK());
    return Status::OK();
  }

  rpc::Scheduler& Scheduler() override {
    return scheduler_;
  }

  server::Clock* Clock() override {
    return clock_.get();
  }

  Result<size_t> GetNumLiveTServersForActiveCluster() override {
    return 16;
  }

  Result<SysRowEntries> CollectEntriesAsOfTime(
      const NamespaceId& namespace_id, CollectFlags flags, HybridTime read_time,
      CoarseTimePoint deadline) override {
    std::lock_guard l(mu_);
    if (!collect_status_.ok()) {
      return collect_status_;
    }
    SysRowEntries entries;
    auto* ns_entry = entries.add_entries();
    ns_entry->set_type(SysRowEntryType::NAMESPACE);
    ns_entry->set_id(namespace_id);
    for (const auto& tablet_id : collect_tablet_ids_) {
      auto* tablet_entry = entries.add_entries();
      tablet_entry->set_type(SysRowEntryType::TABLET);
      tablet_entry->set_id(tablet_id);
    }
    return entries;
  }

  Result<std::vector<std::shared_ptr<ManualAsyncTabletSnapshotOp>>> WaitForOps(
      const TxnSnapshotId& snapshot_id,
      tserver::TabletSnapshotOpRequestPB::Operation op_type,
      size_t expected_count) {
    std::vector<std::shared_ptr<ManualAsyncTabletSnapshotOp>> matched;
    RETURN_NOT_OK(WaitFor(
        [&]() -> Result<bool> {
          std::lock_guard l(mu_);
          size_t count = 0;
          for (const auto& op : pending_ops_) {
            if (op->decoded_snapshot_id() == snapshot_id && op->op_type() == op_type) {
              ++count;
            }
          }
          return count >= expected_count;
        },
        10s, Format("Wait for $0 ops for snapshot $1", expected_count, snapshot_id)));

    std::lock_guard l(mu_);
    for (auto it = pending_ops_.begin(); it != pending_ops_.end();) {
      if ((*it)->decoded_snapshot_id() == snapshot_id && (*it)->op_type() == op_type) {
        matched.push_back(std::move(*it));
        it = pending_ops_.erase(it);
      } else {
        ++it;
      }
    }
    return matched;
  }

  Result<std::vector<std::shared_ptr<ManualAsyncTabletSnapshotOp>>> WaitForOpsByType(
      tserver::TabletSnapshotOpRequestPB::Operation op_type, size_t expected_count) {
    std::vector<std::shared_ptr<ManualAsyncTabletSnapshotOp>> matched;
    RETURN_NOT_OK(WaitFor(
        [&]() -> Result<bool> {
          std::lock_guard l(mu_);
          size_t count = 0;
          for (const auto& op : pending_ops_) {
            if (op->op_type() == op_type) {
              ++count;
            }
          }
          return count >= expected_count;
        },
        10s, Format("Wait for $0 ops of type $1", expected_count, op_type)));

    std::lock_guard l(mu_);
    for (auto it = pending_ops_.begin(); it != pending_ops_.end();) {
      if ((*it)->op_type() == op_type) {
        matched.push_back(std::move(*it));
        it = pending_ops_.erase(it);
      } else {
        ++it;
      }
    }
    return matched;
  }

  size_t PendingOpCount(tserver::TabletSnapshotOpRequestPB::Operation op_type) {
    std::lock_guard l(mu_);
    size_t count = 0;
    for (const auto& op : pending_ops_) {
      if (op->op_type() == op_type) {
        ++count;
      }
    }
    return count;
  }

 private:
  Schema schema_;
  tablet::TabletPtr sys_catalog_tablet_;
  server::ClockPtr clock_;
  rpc::IoThreadPool io_thread_pool_;
  rpc::Scheduler scheduler_;
  scoped_refptr<TableInfo> dummy_table_info_;
  MasterSnapshotCoordinator* coordinator_ = nullptr;
  std::mutex mu_;
  Status collect_status_;
  std::vector<TabletId> collect_tablet_ids_;
  bool defer_create_submit_ = false;
  bool apply_write_ops_ = false;
  bool defer_write_ops_ = false;
  size_t fail_next_write_count_ = 0;
  std::unordered_set<TabletId> deleted_tablets_;
  std::unordered_set<TabletId> missing_tablets_;
  std::vector<std::pair<std::string, std::string>> applied_writes_;
  struct DeferredWrite {
    std::shared_ptr<tablet::Operation> op;
    std::vector<std::pair<std::string, std::string>> pairs;
  };
  std::deque<DeferredWrite> deferred_writes_;
  std::deque<std::unique_ptr<tablet::Operation>> deferred_creates_;
  std::deque<std::shared_ptr<ManualAsyncTabletSnapshotOp>> pending_ops_;
  bool shutdown_ = false;
};

tserver::TabletSnapshotOpRequestPB MakeCreateRequest(size_t num_tablets) {
  tserver::TabletSnapshotOpRequestPB req;
  req.set_snapshot_hybrid_time(HybridTime::FromMicros(1000).ToUint64());
  for (size_t i = 0; i < num_tablets; ++i) {
    req.add_tablet_id(Format("tablet-$0", i));
  }
  return req;
}

} // namespace

class SnapshotStateTest : public YBTest {
 protected:
  StubSnapshotCoordinatorContext context_;
};

TEST_F(SnapshotStateTest, EmptySnapshotStateAndNamespaceAnchor) {
  const auto req = MakeCreateRequest(/* num_tablets= */ 0);
  SnapshotState snapshot(&context_, TxnSnapshotId::GenerateRandom(), req);

  ASSERT_TRUE(snapshot.Empty());
  ASSERT_TRUE(snapshot.AllTabletsDone());
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::COMPLETE);
  ASSERT_TRUE(snapshot.AllInState(SysSnapshotEntryPB::COMPLETE));
  ASSERT_FALSE(snapshot.HasInState(SysSnapshotEntryPB::COMPLETE));
  ASSERT_FALSE(snapshot.ShouldRemoveNamespaceAnchor());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_mark_snapshot_as_failed) = true;
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::FAILED);
  ASSERT_TRUE(snapshot.ShouldRemoveNamespaceAnchor());

  snapshot.SetInitialTabletsState(SysSnapshotEntryPB::DELETING);
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::FAILED);
  ASSERT_TRUE(snapshot.ShouldRemoveNamespaceAnchor());
}

TEST_F(SnapshotStateTest, LifecycleTransitions) {
  const auto req = MakeCreateRequest(/* num_tablets= */ 4);
  SnapshotState snapshot(&context_, TxnSnapshotId::GenerateRandom(), req);

  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::CREATING);
  ASSERT_FALSE(snapshot.AllTabletsDone());
  ASSERT_TRUE(snapshot.AllInState(SysSnapshotEntryPB::CREATING));
  ASSERT_TRUE(snapshot.HasInState(SysSnapshotEntryPB::CREATING));
  ASSERT_FALSE(snapshot.HasInState(SysSnapshotEntryPB::COMPLETE));
  ASSERT_FALSE(snapshot.ShouldRemoveNamespaceAnchor());
  ASSERT_OK(snapshot.AnyFailure());

  TabletSnapshotOperations create_ops;
  snapshot.PrepareOperations(&create_ops);
  ASSERT_EQ(create_ops.size(), 4);

  // A stale task_serial_no is ignored and leaves state counts unchanged.
  ASSERT_FALSE(snapshot.Done(create_ops[0].tablet_id, create_ops[0].serial_no + 999, Status::OK()));
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::CREATING);
  ASSERT_TRUE(snapshot.AllInState(SysSnapshotEntryPB::CREATING));

  for (size_t i = 0; i + 1 < create_ops.size(); ++i) {
    ASSERT_TRUE(snapshot.Done(create_ops[i].tablet_id, create_ops[i].serial_no, Status::OK()));
    ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::CREATING);
    ASSERT_FALSE(snapshot.AllTabletsDone());
    ASSERT_FALSE(snapshot.AllInState(SysSnapshotEntryPB::CREATING));
    ASSERT_FALSE(snapshot.AllInState(SysSnapshotEntryPB::COMPLETE));
    ASSERT_TRUE(snapshot.HasInState(SysSnapshotEntryPB::CREATING));
    ASSERT_TRUE(snapshot.HasInState(SysSnapshotEntryPB::COMPLETE));
    ASSERT_FALSE(snapshot.ShouldRemoveNamespaceAnchor());
  }

  ASSERT_TRUE(snapshot.Done(
      create_ops.back().tablet_id, create_ops.back().serial_no, Status::OK()));
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::COMPLETE);
  ASSERT_TRUE(snapshot.AllTabletsDone());
  ASSERT_TRUE(snapshot.AllInState(SysSnapshotEntryPB::COMPLETE));
  ASSERT_FALSE(snapshot.HasInState(SysSnapshotEntryPB::CREATING));
  ASSERT_FALSE(snapshot.ShouldRemoveNamespaceAnchor());

  // Transition to DELETING and exercise OK, TABLET_NOT_FOUND, and TABLET_NOT_RUNNING completions.
  snapshot.SetInitialTabletsState(SysSnapshotEntryPB::DELETING);
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::DELETING);
  ASSERT_FALSE(snapshot.AllTabletsDone());
  ASSERT_TRUE(snapshot.AllInState(SysSnapshotEntryPB::DELETING));
  ASSERT_FALSE(snapshot.HasInState(SysSnapshotEntryPB::COMPLETE));

  TabletSnapshotOperations delete_ops;
  snapshot.PrepareOperations(&delete_ops);
  ASSERT_EQ(delete_ops.size(), 4);

  ASSERT_TRUE(snapshot.Done(
      delete_ops[0].tablet_id, delete_ops[0].serial_no,
      STATUS_EC_FORMAT(
          NotFound, tserver::TabletServerError(tserver::TabletServerErrorPB::TABLET_NOT_FOUND),
          "Tablet not found")));
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::DELETING);

  ASSERT_TRUE(snapshot.Done(
      delete_ops[1].tablet_id, delete_ops[1].serial_no,
      STATUS_EC_FORMAT(
          NotFound, MasterError(MasterErrorPB::TABLET_NOT_RUNNING), "Tablet not running")));
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::DELETING);

  ASSERT_TRUE(snapshot.Done(delete_ops[2].tablet_id, delete_ops[2].serial_no, Status::OK()));
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::DELETING);
  ASSERT_FALSE(snapshot.AllTabletsDone());

  ASSERT_TRUE(snapshot.Done(delete_ops[3].tablet_id, delete_ops[3].serial_no, Status::OK()));
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::DELETED);
  ASSERT_TRUE(snapshot.AllTabletsDone());
  ASSERT_TRUE(snapshot.AllInState(SysSnapshotEntryPB::DELETED));
  ASSERT_FALSE(snapshot.ShouldRemoveNamespaceAnchor());
}

TEST_F(SnapshotStateTest, TransientAndTerminalFailures) {
  const auto req = MakeCreateRequest(/* num_tablets= */ 3);
  SnapshotState snapshot(&context_, TxnSnapshotId::GenerateRandom(), req);

  TabletSnapshotOperations ops;
  snapshot.PrepareOperations(&ops);
  ASSERT_EQ(ops.size(), 3);

  // A retriable error leaves the tablet in CREATING and does not fail the snapshot.
  ASSERT_TRUE(snapshot.Done(
      ops[0].tablet_id, ops[0].serial_no, STATUS(NetworkError, "transient network error")));
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::CREATING);
  ASSERT_FALSE(snapshot.AllTabletsDone());
  ASSERT_FALSE(snapshot.HasInState(SysSnapshotEntryPB::FAILED));
  ASSERT_OK(snapshot.AnyFailure());
  ASSERT_FALSE(snapshot.ShouldRemoveNamespaceAnchor());

  // A terminal failure transitions the snapshot's aggregated state to FAILED immediately,
  // even while other tablets remain in CREATING.
  ASSERT_TRUE(snapshot.Done(
      ops[1].tablet_id, ops[1].serial_no,
      STATUS_EC_FORMAT(
          IllegalState, TransactionError(TransactionErrorCode::kSnapshotTooOld),
          "Snapshot too old")));
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::FAILED);
  ASSERT_FALSE(snapshot.AllTabletsDone());
  ASSERT_TRUE(snapshot.HasInState(SysSnapshotEntryPB::FAILED));
  ASSERT_NOK(snapshot.AnyFailure());
  ASSERT_TRUE(snapshot.ShouldRemoveNamespaceAnchor());

  // If a snapshot fails during DELETING, ShouldRemoveNamespaceAnchor returns true so the
  // coordinator can release its own anchor (if still held) without affecting other snapshots.
  snapshot.SetInitialTabletsState(SysSnapshotEntryPB::DELETING);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_mark_snapshot_as_failed) = true;
  TabletSnapshotOperations delete_ops;
  snapshot.PrepareOperations(&delete_ops);
  ASSERT_EQ(delete_ops.size(), 3);
  ASSERT_TRUE(snapshot.Done(delete_ops[0].tablet_id, delete_ops[0].serial_no, Status::OK()));
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::FAILED);
  ASSERT_TRUE(snapshot.ShouldRemoveNamespaceAnchor());
}

TEST_F(SnapshotStateTest, InitFromEntryAndConflictingTerminalStates) {
  SysSnapshotEntryPB entry;
  entry.set_state(SysSnapshotEntryPB::CREATING);
  entry.set_snapshot_hybrid_time(HybridTime::FromMicros(2000).ToUint64());
  for (int i = 0; i < 3; ++i) {
    auto* t = entry.add_tablet_snapshots();
    t->set_id(Format("t-$0", i));
    t->set_state(SysSnapshotEntryPB::CANCELLED);
  }

  // Duplicate tablet IDs in serialized input must not overcount state buckets.
  auto* dup = entry.add_tablet_snapshots();
  dup->set_id("t-0");
  dup->set_state(SysSnapshotEntryPB::CANCELLED);

  SnapshotState cancelled(&context_, TxnSnapshotId::GenerateRandom(), entry);
  ASSERT_TRUE(cancelled.AllTabletsDone());
  ASSERT_TRUE(cancelled.AllInState(SysSnapshotEntryPB::CANCELLED));
  ASSERT_EQ(ASSERT_RESULT(cancelled.AggregatedState()), SysSnapshotEntryPB::CANCELLED);
  ASSERT_TRUE(cancelled.ShouldRemoveNamespaceAnchor());

  entry.mutable_tablet_snapshots()->RemoveLast();

  // FAILED takes precedence even when other tablets hold different terminal states.
  entry.mutable_tablet_snapshots(0)->set_state(SysSnapshotEntryPB::COMPLETE);
  entry.mutable_tablet_snapshots(1)->set_state(SysSnapshotEntryPB::DELETED);
  entry.mutable_tablet_snapshots(2)->set_state(SysSnapshotEntryPB::FAILED);
  SnapshotState failed_mixed(&context_, TxnSnapshotId::GenerateRandom(), entry);
  ASSERT_EQ(ASSERT_RESULT(failed_mixed.AggregatedState()), SysSnapshotEntryPB::FAILED);
  ASSERT_TRUE(failed_mixed.ShouldRemoveNamespaceAnchor());

  // Conflicting terminal states in persisted data return IllegalState.
  entry.mutable_tablet_snapshots(0)->set_state(SysSnapshotEntryPB::COMPLETE);
  entry.mutable_tablet_snapshots(1)->set_state(SysSnapshotEntryPB::DELETED);
  entry.mutable_tablet_snapshots(2)->set_state(SysSnapshotEntryPB::CREATING);
  SnapshotState conflicting(&context_, TxnSnapshotId::GenerateRandom(), entry);
  ASSERT_FALSE(conflicting.AllTabletsDone());
  const auto state_res = conflicting.AggregatedState();
  ASSERT_NOK(state_res);
  ASSERT_TRUE(state_res.status().IsIllegalState());
  ASSERT_FALSE(conflicting.ShouldRemoveNamespaceAnchor());

  // Removing the conflicting DELETED and remaining CREATING tablets leaves only COMPLETE.
  conflicting.RemoveTablets({"t-1", "t-2"});
  ASSERT_TRUE(conflicting.AllTabletsDone());
  ASSERT_EQ(ASSERT_RESULT(conflicting.AggregatedState()), SysSnapshotEntryPB::COMPLETE);
  ASSERT_TRUE(conflicting.AllInState(SysSnapshotEntryPB::COMPLETE));
}

TEST_F(SnapshotStateTest, LargeTabletCountCallbacks) {
  constexpr size_t kNumTablets = 10000;
  const auto req = MakeCreateRequest(kNumTablets);
  SnapshotState snapshot(&context_, TxnSnapshotId::GenerateRandom(), req);

  TabletSnapshotOperations create_ops;
  snapshot.PrepareOperations(&create_ops);
  ASSERT_EQ(create_ops.size(), kNumTablets);

  for (size_t i = 0; i < kNumTablets; ++i) {
    ASSERT_TRUE(snapshot.Done(create_ops[i].tablet_id, create_ops[i].serial_no, Status::OK()));
    ASSERT_FALSE(snapshot.ShouldRemoveNamespaceAnchor());
    const bool expected_done = (i + 1 == kNumTablets);
    ASSERT_EQ(snapshot.AllTabletsDone(), expected_done);
  }
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::COMPLETE);
  ASSERT_TRUE(snapshot.AllInState(SysSnapshotEntryPB::COMPLETE));

  snapshot.SetInitialTabletsState(SysSnapshotEntryPB::DELETING);
  TabletSnapshotOperations delete_ops;
  snapshot.PrepareOperations(&delete_ops);
  ASSERT_EQ(delete_ops.size(), kNumTablets);

  for (size_t i = 0; i < kNumTablets; ++i) {
    ASSERT_TRUE(snapshot.Done(delete_ops[i].tablet_id, delete_ops[i].serial_no, Status::OK()));
    ASSERT_FALSE(snapshot.ShouldRemoveNamespaceAnchor());
    const bool expected_done = (i + 1 == kNumTablets);
    ASSERT_EQ(snapshot.AllTabletsDone(), expected_done);
  }
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::DELETED);
  ASSERT_TRUE(snapshot.AllInState(SysSnapshotEntryPB::DELETED));
}

TEST_F(SnapshotStateTest, ThrottledPrepareOperations) {
  constexpr size_t kNumTablets = 10000;
  constexpr uint64_t kBatchSize = 3;
  const auto req = MakeCreateRequest(kNumTablets);
  SnapshotState snapshot(&context_, TxnSnapshotId::GenerateRandom(), req, kBatchSize);

  std::unordered_set<TabletId> retried_once;
  size_t total_completed = 0;
  while (!snapshot.AllTabletsDone()) {
    TabletSnapshotOperations ops;
    snapshot.PrepareOperations(&ops);
    ASSERT_GT(ops.size(), 0);
    ASSERT_LE(ops.size(), kBatchSize);
    for (const auto& op : ops) {
      Status cb_status = Status::OK();
      if (retried_once.size() < 5 && retried_once.insert(op.tablet_id).second) {
        cb_status = STATUS(NetworkError, "transient retry");
      } else {
        ++total_completed;
      }
      ASSERT_TRUE(snapshot.Done(op.tablet_id, op.serial_no, cb_status));
      snapshot.Throttler().RemoveOutstandingTask();
    }
  }
  ASSERT_EQ(total_completed, kNumTablets);
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::COMPLETE);
  ASSERT_TRUE(snapshot.AllInState(SysSnapshotEntryPB::COMPLETE));

  TabletSnapshotOperations extra_ops;
  snapshot.PrepareOperations(&extra_ops);
  ASSERT_TRUE(extra_ops.empty());

  // Transitioning CREATING -> DELETING while all throttler slots are full must release the
  // superseded create slots so delete RPCs are not wedged behind ignored create callbacks.
  constexpr size_t kEarlyDeleteTablets = 6;
  constexpr uint64_t kEarlyDeleteBatch = 3;
  SnapshotState early_del(
      &context_, TxnSnapshotId::GenerateRandom(), MakeCreateRequest(kEarlyDeleteTablets),
      kEarlyDeleteBatch);
  TabletSnapshotOperations in_flight_creates;
  early_del.PrepareOperations(&in_flight_creates);
  ASSERT_EQ(in_flight_creates.size(), kEarlyDeleteBatch);

  early_del.SetInitialTabletsState(SysSnapshotEntryPB::DELETING);

  TabletSnapshotOperations first_deletes;
  early_del.PrepareOperations(&first_deletes);
  ASSERT_EQ(first_deletes.size(), kEarlyDeleteBatch);

  // Stale create callbacks are ignored and must not release delete slots.
  for (const auto& op : in_flight_creates) {
    ASSERT_FALSE(early_del.Done(op.tablet_id, op.serial_no, Status::OK()));
  }
  TabletSnapshotOperations throttled_deletes;
  early_del.PrepareOperations(&throttled_deletes);
  ASSERT_TRUE(throttled_deletes.empty());

  for (size_t i = 0; i < first_deletes.size(); ++i) {
    ASSERT_TRUE(early_del.Done(
        first_deletes[i].tablet_id, first_deletes[i].serial_no, Status::OK()));
    ASSERT_EQ(early_del.Throttler().RemoveOutstandingTask(), i + 1 == first_deletes.size());
  }
  TabletSnapshotOperations remaining_deletes;
  early_del.PrepareOperations(&remaining_deletes);
  ASSERT_EQ(remaining_deletes.size(), kEarlyDeleteTablets - kEarlyDeleteBatch);
  for (size_t i = 0; i < remaining_deletes.size(); ++i) {
    ASSERT_TRUE(early_del.Done(
        remaining_deletes[i].tablet_id, remaining_deletes[i].serial_no, Status::OK()));
    ASSERT_EQ(early_del.Throttler().RemoveOutstandingTask(), i + 1 == remaining_deletes.size());
  }
  ASSERT_TRUE(early_del.AllTabletsDone());
  ASSERT_EQ(ASSERT_RESULT(early_del.AggregatedState()), SysSnapshotEntryPB::DELETED);

  // DoPrepareOperations distinguishes kSkip (advance past one tablet) from kStop (end the batch).
  SnapshotState skip_stop_snap(
      &context_, TxnSnapshotId::GenerateRandom(), MakeCreateRequest(/* num_tablets= */ 5));
  std::vector<TabletId> seen;
  std::vector<TabletId> scheduled;
  skip_stop_snap.DoPrepareOperations(
      [&](const auto& data, int64_t /* serial_no */) -> StateWithTablets::PrepareResult {
    seen.push_back(data.id);
    if (seen.size() == 1) {
      return StateWithTablets::PrepareResult::kSkip;
    }
    if (seen.size() == 2) {
      scheduled.push_back(data.id);
      return StateWithTablets::PrepareResult::kScheduled;
    }
    return StateWithTablets::PrepareResult::kStop;
  });
  ASSERT_EQ(seen.size(), 3);
  ASSERT_EQ(scheduled.size(), 1);
  // The skipped tablet and remaining tablets stay unscheduled; a subsequent pass picks them up.
  TabletSnapshotOperations remaining_after_skip;
  skip_stop_snap.PrepareOperations(&remaining_after_skip);
  ASSERT_EQ(remaining_after_skip.size(), 4);
}

TEST_F(SnapshotStateTest, RestorationAbortQueuedAndInFlight) {
  // Build a COMPLETE snapshot with 4 tablets to construct RestorationState instances from.
  auto create_req = MakeCreateRequest(/* num_tablets= */ 4);
  create_req.set_imported(true);
  SnapshotState snapshot(&context_, TxnSnapshotId::GenerateRandom(), create_req);
  ASSERT_EQ(ASSERT_RESULT(snapshot.AggregatedState()), SysSnapshotEntryPB::COMPLETE);

  std::unordered_set<TabletId> snapshot_tablets;
  for (const auto& id : snapshot.tablet_ids()) {
    snapshot_tablets.insert(id);
  }

  // Case 1: mix of already-RESTORED, in-flight RESTORING, and queued RESTORING tablets.
  RestorationState restoration(
      &context_, TxnSnapshotRestorationId::GenerateRandom(), &snapshot,
      HybridTime::FromMicros(1000), IsSysCatalogRestored::kTrue, /* throttle_limit= */ 3);
  TabletRestoreOperations ops;
  restoration.PrepareOperations(&ops, snapshot_tablets, /* db_oid= */ std::nullopt);
  ASSERT_EQ(ops.size(), 3);

  // Finish ops[0] before abort; leave ops[1] and ops[2] in flight, and the 4th tablet queued.
  ASSERT_TRUE(restoration.Done(ops[0].tablet_id, ops[0].serial_no, Status::OK()));
  restoration.Throttler().RemoveOutstandingTask();
  ASSERT_EQ(ASSERT_RESULT(restoration.AggregatedState()), SysSnapshotEntryPB::RESTORING);
  ASSERT_FALSE(restoration.AllTabletsDone());

  ASSERT_OK(restoration.Abort());
  ASSERT_EQ(ASSERT_RESULT(restoration.AggregatedState()), SysSnapshotEntryPB::FAILED);
  ASSERT_TRUE(restoration.HasInState(SysSnapshotEntryPB::RESTORED));
  ASSERT_TRUE(restoration.HasInState(SysSnapshotEntryPB::FAILED));
  ASSERT_TRUE(restoration.AnyFailure().IsAborted());
  ASSERT_FALSE(restoration.AllTabletsDone());

  // Serialized ToPB() reports FAILED immediately, preserves already-RESTORED ops[0], and marks
  // the remaining queued and in-flight tablets FAILED.
  RestorationInfoPB pb;
  ASSERT_OK(restoration.ToPB(&pb));
  ASSERT_EQ(pb.entry().state(), SysSnapshotEntryPB::FAILED);
  ASSERT_EQ(pb.entry().tablet_restorations_size(), 4);
  for (const auto& tablet_pb : pb.entry().tablet_restorations()) {
    const auto expected_state = tablet_pb.id() == ops[0].tablet_id
        ? SysSnapshotEntryPB::RESTORED
        : SysSnapshotEntryPB::FAILED;
    ASSERT_EQ(tablet_pb.state(), expected_state);
  }

  // No queued tablets should be scheduled after Abort().
  TabletRestoreOperations post_abort_ops;
  restoration.PrepareOperations(&post_abort_ops, snapshot_tablets, /* db_oid= */ std::nullopt);
  ASSERT_TRUE(post_abort_ops.empty());

  // Repeating Abort() is idempotent and does not inflate the in-flight aborted count.
  ASSERT_OK(restoration.Abort());
  ASSERT_FALSE(restoration.AllTabletsDone());

  // First late callback (even with Status::OK()) preserves FAILED and keeps AllTabletsDone() false
  // until the second in-flight tablet finishes.
  ASSERT_TRUE(restoration.Done(ops[1].tablet_id, ops[1].serial_no, Status::OK()));
  restoration.Throttler().RemoveOutstandingTask();
  ASSERT_EQ(ASSERT_RESULT(restoration.AggregatedState()), SysSnapshotEntryPB::FAILED);
  ASSERT_FALSE(restoration.AllTabletsDone());

  // Second late callback finishes the last in-flight tablet and completes the aborted restoration.
  ASSERT_TRUE(restoration.Done(
      ops[2].tablet_id, ops[2].serial_no, STATUS(Aborted, "rpc cancelled")));
  restoration.Throttler().RemoveOutstandingTask();
  ASSERT_EQ(ASSERT_RESULT(restoration.AggregatedState()), SysSnapshotEntryPB::FAILED);
  ASSERT_TRUE(restoration.AllTabletsDone());
  {
    auto dispatched_or_restored =
        restoration.TabletIdsInStateOrDispatched(SysSnapshotEntryPB::RESTORED);
    ASSERT_EQ(dispatched_or_restored.size(), 3);
    std::unordered_set<TabletId> ids(
        dispatched_or_restored.begin(), dispatched_or_restored.end());
    ASSERT_TRUE(ids.contains(ops[0].tablet_id));
    ASSERT_TRUE(ids.contains(ops[1].tablet_id));
    ASSERT_TRUE(ids.contains(ops[2].tablet_id));
  }

  // Case 2: Abort() with only queued tablets (0 in flight) completes immediately.
  RestorationState queued_only(
      &context_, TxnSnapshotRestorationId::GenerateRandom(), &snapshot,
      HybridTime::FromMicros(1000), IsSysCatalogRestored::kTrue, /* throttle_limit= */ 3);
  ASSERT_FALSE(queued_only.AllTabletsDone());
  ASSERT_OK(queued_only.Abort());
  ASSERT_EQ(ASSERT_RESULT(queued_only.AggregatedState()), SysSnapshotEntryPB::FAILED);
  ASSERT_TRUE(queued_only.AllInState(SysSnapshotEntryPB::FAILED));
  ASSERT_TRUE(queued_only.AllTabletsDone());
  ASSERT_TRUE(queued_only.TabletIdsInStateOrDispatched(SysSnapshotEntryPB::RESTORED).empty());

  // Case 3: Abort() rejects an already-completed restoration.
  RestorationState completed(
      &context_, TxnSnapshotRestorationId::GenerateRandom(), &snapshot,
      HybridTime::FromMicros(1000), IsSysCatalogRestored::kTrue);
  TabletRestoreOperations all_ops;
  completed.PrepareOperations(&all_ops, snapshot_tablets, /* db_oid= */ std::nullopt);
  ASSERT_EQ(all_ops.size(), 4);
  for (const auto& op : all_ops) {
    ASSERT_TRUE(completed.Done(op.tablet_id, op.serial_no, Status::OK()));
  }
  ASSERT_TRUE(ASSERT_RESULT(completed.RestorationComplete()));
  ASSERT_TRUE(completed.Abort().IsIllegalState());

  // Case 4: ResetRunning() clears aborted in-flight count and marks restoration done.
  RestorationState reset_after_abort(
      &context_, TxnSnapshotRestorationId::GenerateRandom(), &snapshot,
      HybridTime::FromMicros(1000), IsSysCatalogRestored::kTrue, /* throttle_limit= */ 2);
  TabletRestoreOperations reset_ops;
  reset_after_abort.PrepareOperations(&reset_ops, snapshot_tablets, /* db_oid= */ std::nullopt);
  ASSERT_EQ(reset_ops.size(), 2);
  ASSERT_OK(reset_after_abort.Abort());
  ASSERT_FALSE(reset_after_abort.AllTabletsDone());
  ASSERT_EQ(reset_after_abort.ResetRunning(), 2);
  ASSERT_TRUE(reset_after_abort.AllTabletsDone());
  ASSERT_EQ(ASSERT_RESULT(reset_after_abort.AggregatedState()), SysSnapshotEntryPB::FAILED);

  // Case 5: RemoveTablets() on aborted in-flight tablets decrements the in-flight count.
  RestorationState remove_after_abort(
      &context_, TxnSnapshotRestorationId::GenerateRandom(), &snapshot,
      HybridTime::FromMicros(1000), IsSysCatalogRestored::kTrue, /* throttle_limit= */ 2);
  TabletRestoreOperations remove_ops;
  remove_after_abort.PrepareOperations(&remove_ops, snapshot_tablets, /* db_oid= */ std::nullopt);
  ASSERT_EQ(remove_ops.size(), 2);
  ASSERT_OK(remove_after_abort.Abort());
  ASSERT_FALSE(remove_after_abort.AllTabletsDone());
  remove_after_abort.RemoveTablets({remove_ops[0].tablet_id});
  ASSERT_FALSE(remove_after_abort.AllTabletsDone());
  remove_after_abort.RemoveTablets({remove_ops[1].tablet_id});
  ASSERT_TRUE(remove_after_abort.AllTabletsDone());

  // Case 6: Completion attempt IDs are unique across distinct RestorationState instances (e.g.
  // after LoadEntry replaces the object), so a late failure from the old object cannot clear
  // CompletionInProgress() on the replacement.
  RestorationState old_rest(
      &context_, TxnSnapshotRestorationId::GenerateRandom(), &snapshot,
      HybridTime::FromMicros(1000), IsSysCatalogRestored::kTrue);
  RestorationState replacement_rest(
      &context_, old_rest.restoration_id(), &snapshot, HybridTime::FromMicros(1000),
      IsSysCatalogRestored::kTrue);
  const uint64_t old_attempt = old_rest.StartCompletion();
  const uint64_t new_attempt = replacement_rest.StartCompletion();
  ASSERT_NE(old_attempt, new_attempt);
  replacement_rest.AbortCompletion(old_attempt);
  ASSERT_TRUE(replacement_rest.CompletionInProgress());
  replacement_rest.AbortCompletion(new_attempt);
  ASSERT_FALSE(replacement_rest.CompletionInProgress());
}

TEST_F(SnapshotStateTest, NamespaceAnchorConcurrentSnapshotsAndEarlyDelete) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_reject_writes_when_disk_full) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_cdc_state_insert_on_setup) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_check_ts_count_for_create_table) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_replicas_per_gib_limit) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_poll_interval_ms) = 5;

  PortPicker port_picker;
  MiniMaster mini_master(
      Env::Default(), GetTestPath("AnchorMaster"), port_picker.AllocateFreePort(),
      port_picker.AllocateFreePort(), /* index= */ 0);
  ASSERT_OK(mini_master.Start());
  ASSERT_OK(mini_master.master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());

  auto* cm = mini_master.master()->catalog_manager_impl();
  auto sys_tablet = ASSERT_RESULT(cm->tablet_peer()->shared_tablet());
  ManualCallbackCoordinatorContext ctx(std::move(sys_tablet));
  MasterSnapshotCoordinator coordinator(
      &ctx, cm, mini_master.master()->tablet_split_manager());
  ctx.set_coordinator(&coordinator);
  coordinator.Start();
  auto cleanup = ScopeExit([&] {
    coordinator.Shutdown();
    ctx.Shutdown();
    mini_master.Shutdown();
  });

  const NamespaceId kNamespaceId = "ns-anchor-test";
  const auto kCreateOp = tserver::TabletSnapshotOpRequestPB::CREATE_ON_TABLET;
  const auto kDeleteOp = tserver::TabletSnapshotOpRequestPB::DELETE_ON_TABLET;
  const auto kSnapshotTooOld = STATUS_EC_FORMAT(
      IllegalState, TransactionError(TransactionErrorCode::kSnapshotTooOld), "Snapshot too old");

  // Interleaving 1: Snapshot A fails on its first tablet (releasing A's anchor), Snapshot B starts
  // in the same namespace, and late OK + failure callbacks arrive for A. B's anchor must survive.
  ctx.set_collect_tablets({"t-0", "t-1", "t-2"});
  const auto snap_a = ASSERT_RESULT(coordinator.Create(
      kNamespaceId, /* imported= */ false, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 10s, /* retention_duration_hours= */ 1));
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));
  auto ops_a = ASSERT_RESULT(ctx.WaitForOps(snap_a, kCreateOp, /* expected_count= */ 3));

  ops_a[0]->InvokeCallback(kSnapshotTooOld);
  ASSERT_FALSE(coordinator.IsNamespaceRetained(kNamespaceId));

  ctx.set_collect_tablets({"t-0", "t-1"});
  const auto snap_b = ASSERT_RESULT(coordinator.Create(
      kNamespaceId, /* imported= */ false, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 10s, /* retention_duration_hours= */ 1));
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));
  auto ops_b = ASSERT_RESULT(ctx.WaitForOps(snap_b, kCreateOp, /* expected_count= */ 2));

  // Late callbacks for failed snapshot A must not erase B's anchor.
  ops_a[1]->InvokeCallback(tserver::TabletSnapshotOpResponsePB());
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));
  ops_a[2]->InvokeCallback(kSnapshotTooOld);
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));

  // Finishing B releases the last anchor on kNamespaceId.
  for (auto& op : ops_b) {
    op->InvokeCallback(tserver::TabletSnapshotOpResponsePB());
  }
  ASSERT_FALSE(coordinator.IsNamespaceRetained(kNamespaceId));

  // Interleaving 2: Concurrent creates C and D in the same namespace. Completing C must keep the
  // namespace anchored until D also finishes.
  ctx.set_collect_tablets({"t-0", "t-1"});
  const auto snap_c = ASSERT_RESULT(coordinator.Create(
      kNamespaceId, /* imported= */ false, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 10s, /* retention_duration_hours= */ 1));
  const auto snap_d = ASSERT_RESULT(coordinator.Create(
      kNamespaceId, /* imported= */ false, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 10s, /* retention_duration_hours= */ 1));
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));
  auto ops_c = ASSERT_RESULT(ctx.WaitForOps(snap_c, kCreateOp, /* expected_count= */ 2));
  auto ops_d = ASSERT_RESULT(ctx.WaitForOps(snap_d, kCreateOp, /* expected_count= */ 2));

  for (auto& op : ops_c) {
    op->InvokeCallback(tserver::TabletSnapshotOpResponsePB());
  }
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));

  for (auto& op : ops_d) {
    op->InvokeCallback(tserver::TabletSnapshotOpResponsePB());
  }
  ASSERT_FALSE(coordinator.IsNamespaceRetained(kNamespaceId));

  // Interleaving 3a: Snapshot E is deleted before creation finishes and its delete fails. E must
  // release its own anchor instead of leaking it.
  ctx.set_collect_tablets({"t-0", "t-1"});
  const auto snap_e = ASSERT_RESULT(coordinator.Create(
      kNamespaceId, /* imported= */ false, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 10s, /* retention_duration_hours= */ 1));
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));
  auto ops_e_create = ASSERT_RESULT(ctx.WaitForOps(snap_e, kCreateOp, /* expected_count= */ 2));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_mark_snapshot_as_failed) = true;
  ASSERT_OK(coordinator.Delete(snap_e, /* leader_term= */ 1, CoarseMonoClock::Now() + 10s));
  auto ops_e_delete = ASSERT_RESULT(ctx.WaitForOps(snap_e, kDeleteOp, /* expected_count= */ 2));
  for (auto& op : ops_e_delete) {
    op->InvokeCallback(tserver::TabletSnapshotOpResponsePB());
  }
  ASSERT_FALSE(coordinator.IsNamespaceRetained(kNamespaceId));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_mark_snapshot_as_failed) = false;

  // Interleaving 3b: Snapshot F is deleted before creation finishes while Snapshot G is creating
  // in the same namespace. F's delete (and failed delete callbacks) must keep G's anchor intact.
  const auto snap_f = ASSERT_RESULT(coordinator.Create(
      kNamespaceId, /* imported= */ false, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 10s, /* retention_duration_hours= */ 1));
  const auto snap_g = ASSERT_RESULT(coordinator.Create(
      kNamespaceId, /* imported= */ false, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 10s, /* retention_duration_hours= */ 1));
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));
  auto ops_f_create = ASSERT_RESULT(ctx.WaitForOps(snap_f, kCreateOp, /* expected_count= */ 2));
  auto ops_g_create = ASSERT_RESULT(ctx.WaitForOps(snap_g, kCreateOp, /* expected_count= */ 2));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_mark_snapshot_as_failed) = true;
  ASSERT_OK(coordinator.Delete(snap_f, /* leader_term= */ 1, CoarseMonoClock::Now() + 10s));
  auto ops_f_delete = ASSERT_RESULT(ctx.WaitForOps(snap_f, kDeleteOp, /* expected_count= */ 2));
  for (auto& op : ops_f_create) {
    op->InvokeCallback(tserver::TabletSnapshotOpResponsePB());
  }
  for (auto& op : ops_f_delete) {
    op->InvokeCallback(tserver::TabletSnapshotOpResponsePB());
  }
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_mark_snapshot_as_failed) = false;

  // Interleaving 4: A Create() that fails before SubmitCreate releases only its own anchor.
  ctx.set_collect_error(STATUS(Aborted, "collect failed"));
  ASSERT_NOK(coordinator.Create(
      kNamespaceId, /* imported= */ false, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 10s, /* retention_duration_hours= */ 1));
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));

  for (auto& op : ops_g_create) {
    op->InvokeCallback(tserver::TabletSnapshotOpResponsePB());
  }
  ASSERT_FALSE(coordinator.IsNamespaceRetained(kNamespaceId));

  ASSERT_NOK(coordinator.Create(
      kNamespaceId, /* imported= */ false, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 10s, /* retention_duration_hours= */ 1));
  ASSERT_FALSE(coordinator.IsNamespaceRetained(kNamespaceId));

  // Interleaving 5a: Create() times out waiting for Raft replication, then Raft aborts. The
  // anchor stays held until the completion callback fires and does not affect another snapshot.
  ctx.set_collect_tablets({"t-0", "t-1"});
  ctx.set_defer_create_submit(true);
  const auto timed_out_abort = coordinator.Create(
      kNamespaceId, /* imported= */ false, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 50ms, /* retention_duration_hours= */ 1);
  ASSERT_NOK(timed_out_abort);
  ASSERT_TRUE(timed_out_abort.status().IsTimedOut());
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));
  ASSERT_OK(ctx.AbortDeferredCreate(STATUS(Aborted, "leader stepped down")));
  ASSERT_FALSE(coordinator.IsNamespaceRetained(kNamespaceId));

  // Interleaving 5b: Create() times out waiting for Raft replication, then Raft commits. The
  // anchor must remain held across the timeout until the snapshot's tablet callbacks finish.
  const auto timed_out_commit = coordinator.Create(
      kNamespaceId, /* imported= */ false, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 50ms, /* retention_duration_hours= */ 1);
  ASSERT_NOK(timed_out_commit);
  ASSERT_TRUE(timed_out_commit.status().IsTimedOut());
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));

  const auto snap_h = ASSERT_RESULT(ctx.ApplyDeferredCreate());
  ctx.set_defer_create_submit(false);
  ASSERT_TRUE(coordinator.IsNamespaceRetained(kNamespaceId));
  auto ops_h = ASSERT_RESULT(ctx.WaitForOps(snap_h, kCreateOp, /* expected_count= */ 2));
  for (auto& op : ops_h) {
    op->InvokeCallback(tserver::TabletSnapshotOpResponsePB());
  }
  ASSERT_FALSE(coordinator.IsNamespaceRetained(kNamespaceId));

  // Interleaving 6: 0-tablet (empty) and imported snapshots release their anchors immediately.
  ctx.set_collect_tablets({});
  ASSERT_OK(coordinator.Create(
      kNamespaceId, /* imported= */ false, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 10s, /* retention_duration_hours= */ 1));
  ASSERT_FALSE(coordinator.IsNamespaceRetained(kNamespaceId));

  ctx.set_collect_tablets({"t-0", "t-1"});
  ASSERT_OK(coordinator.Create(
      kNamespaceId, /* imported= */ true, CollectFlags{}, /* leader_term= */ 1,
      CoarseMonoClock::Now() + 10s, /* retention_duration_hours= */ 1));
  ASSERT_FALSE(coordinator.IsNamespaceRetained(kNamespaceId));
}

TEST_F(SnapshotStateTest, RestorationAbortCompletionAndFailover) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_reject_writes_when_disk_full) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_cdc_state_insert_on_setup) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_check_ts_count_for_create_table) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_replicas_per_gib_limit) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_poll_interval_ms) = 5;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_concurrent_restoration_rpcs) = 2;

  PortPicker port_picker;
  MiniMaster mini_master(
      Env::Default(), GetTestPath("AbortRestoreMaster"), port_picker.AllocateFreePort(),
      port_picker.AllocateFreePort(), /* index= */ 0);
  ASSERT_OK(mini_master.Start());
  ASSERT_OK(mini_master.master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());

  auto* cm = mini_master.master()->catalog_manager_impl();
  auto sys_tablet = ASSERT_RESULT(cm->tablet_peer()->shared_tablet());
  ManualCallbackCoordinatorContext ctx(sys_tablet);
  MasterSnapshotCoordinator coordinator(
      &ctx, cm, mini_master.master()->tablet_split_manager());
  ctx.set_coordinator(&coordinator);
  ctx.set_apply_write_ops(true);
  auto cleanup = ScopeExit([&] {
    coordinator.Shutdown();
    ctx.Shutdown();
    mini_master.Shutdown();
  });

  const std::vector<TabletId> kTablets = {"rt-0", "rt-1", "rt-2", "rt-3"};
  const auto kRestoreOp = tserver::TabletSnapshotOpRequestPB::RESTORE_ON_TABLET;
  const auto kRestoreFinishedOp = tserver::TabletSnapshotOpRequestPB::RESTORE_FINISHED;

  // Create a COMPLETE imported snapshot with 4 tablets.
  const auto snap_id = TxnSnapshotId::GenerateRandom();
  tserver::TabletSnapshotOpRequestPB snap_req;
  snap_req.set_snapshot_hybrid_time(HybridTime::FromMicros(1000).ToUint64());
  snap_req.set_imported(true);
  for (const auto& t : kTablets) {
    snap_req.add_tablet_id(t);
  }
  SnapshotState complete_snap(&ctx, snap_id, snap_req);
  docdb::KeyValueWriteBatchPB snap_batch;
  ASSERT_OK(complete_snap.StoreToWriteBatch(&snap_batch));
  const auto snap_pair = snap_batch.write_pairs(0);
  ASSERT_OK(coordinator.ApplyWritePair(snap_pair.key(), snap_pair.value()));

  // Case A: AbortRestore with 0 dispatched tasks persists complete_time_ht immediately and sends
  // no RESTORE_FINISHED RPCs (untouched tablets must not have their transactions aborted).
  const auto rest_zero = TxnSnapshotRestorationId::GenerateRandom();
  RestorationState queued_rest(
      &ctx, rest_zero, &complete_snap, HybridTime::FromMicros(1000), IsSysCatalogRestored::kTrue);
  docdb::KeyValueWriteBatchPB queued_batch;
  ASSERT_OK(queued_rest.StoreToWriteBatch(&queued_batch));
  ASSERT_OK(coordinator.ApplyWritePair(
      queued_batch.write_pairs(0).key(), queued_batch.write_pairs(0).value()));

  TSHeartbeatResponsePB hb_before_zero;
  ASSERT_OK(coordinator.FillHeartbeatResponse(&hb_before_zero));
  ASSERT_OK(coordinator.AbortRestore(rest_zero, /* leader_term= */ 1, CoarseMonoClock::Now() + 5s));
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        ListSnapshotRestorationsResponsePB resp;
        RETURN_NOT_OK(coordinator.ListRestorations(rest_zero, TxnSnapshotId::Nil(), &resp));
        if (resp.restorations_size() != 1 ||
            resp.restorations(0).entry().state() != SysSnapshotEntryPB::FAILED ||
            !resp.restorations(0).entry().has_complete_time_ht()) {
          return false;
        }
        TSHeartbeatResponsePB hb_after;
        RETURN_NOT_OK(coordinator.FillHeartbeatResponse(&hb_after));
        return hb_after.snapshots_info().last_restorations_update_ht() !=
               hb_before_zero.snapshots_info().last_restorations_update_ht();
      },
      10s, "Wait for zero-in-flight aborted restoration complete_time_ht"));
  ASSERT_EQ(ctx.PendingOpCount(kRestoreFinishedOp), 0);

  // Case B: AbortRestore with 1 already-RESTORED, 2 in-flight, and 1 queued tablet persists
  // FAILED first, then completes once late callbacks arrive and sends RESTORE_FINISHED only to the
  // 3 restored/dispatched tablets (excluding the 4th queued-only tablet).
  coordinator.Start();
  const auto rest_mixed = ASSERT_RESULT(
      coordinator.Restore(snap_id, HybridTime::FromMicros(1000), /* leader_term= */ 1));
  auto first_batch = ASSERT_RESULT(ctx.WaitForOpsByType(kRestoreOp, 2));
  first_batch[0]->InvokeCallback(tserver::TabletSnapshotOpResponsePB());
  auto next_op = ASSERT_RESULT(ctx.WaitForOpsByType(kRestoreOp, 1));
  ASSERT_EQ(next_op.size(), 1);

  ASSERT_OK(
      coordinator.AbortRestore(rest_mixed, /* leader_term= */ 1, CoarseMonoClock::Now() + 5s));
  // Capture the aborted-but-not-yet-completed write persisted by AbortRestore for Case C.
  std::pair<std::string, std::string> aborted_write_pair;
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto writes = ctx.applied_writes();
        for (auto it = writes.rbegin(); it != writes.rend(); ++it) {
          if (it->second.size() > 1) {
            SysRestorationEntryPB entry;
            if (entry.ParseFromArray(it->second.data() + 1, narrow_cast<int>(it->second.size() - 1))
                && !entry.has_complete_time_ht()) {
              bool has_failed = false;
              for (const auto& t : entry.tablet_restorations()) {
                if (t.state() == SysSnapshotEntryPB::FAILED) {
                  has_failed = true;
                  break;
                }
              }
              if (has_failed) {
                aborted_write_pair = *it;
                return true;
              }
            }
          }
        }
        return false;
      },
      10s, "Wait for AbortRestore persisted FAILED write"));

  ASSERT_EQ(ctx.PendingOpCount(kRestoreFinishedOp), 0);
  {
    ListSnapshotRestorationsResponsePB resp;
    ASSERT_OK(coordinator.ListRestorations(rest_mixed, TxnSnapshotId::Nil(), &resp));
    ASSERT_EQ(resp.restorations_size(), 1);
    ASSERT_EQ(resp.restorations(0).entry().state(), SysSnapshotEntryPB::FAILED);
    ASSERT_FALSE(resp.restorations(0).entry().has_complete_time_ht());
  }

  // Late callbacks finish: one succeeds (OK) after racing with abort, one returns Aborted.
  first_batch[1]->InvokeCallback(tserver::TabletSnapshotOpResponsePB());
  next_op[0]->InvokeCallback(STATUS(Aborted, "rpc aborted"));

  auto finished_mixed = ASSERT_RESULT(ctx.WaitForOpsByType(kRestoreFinishedOp, 3));
  ASSERT_EQ(finished_mixed.size(), 3);
  {
    std::unordered_set<TabletId> finished_ids;
    for (const auto& op : finished_mixed) {
      finished_ids.insert(op->tablet_id_copy());
    }
    ASSERT_EQ(finished_ids.size(), 3);
    ASSERT_TRUE(finished_ids.contains(first_batch[0]->tablet_id_copy()));
    ASSERT_TRUE(finished_ids.contains(first_batch[1]->tablet_id_copy()));
    ASSERT_TRUE(finished_ids.contains(next_op[0]->tablet_id_copy()));
  }
  ASSERT_EQ(ctx.PendingOpCount(kRestoreFinishedOp), 0);

  // Case C: Master failover right after AbortRestore persisted FAILED without complete_time_ht,
  // with a transient completion-write failure before Poll() retries. Only live RESTORED tablets
  // receive RESTORE_FINISHED (FAILED tablets rely on heartbeat CheckRestorations; deleted and
  // missing RESTORED tablets are skipped without DFATAL).
  ManualCallbackCoordinatorContext ctx2(sys_tablet);
  MasterSnapshotCoordinator coordinator2(
      &ctx2, cm, mini_master.master()->tablet_split_manager());
  ctx2.set_coordinator(&coordinator2);
  ctx2.set_apply_write_ops(true);
  ctx2.set_fail_next_write_count(1);
  ctx2.mark_tablet_deleted("rf-2");
  ctx2.mark_tablet_missing("rf-3");
  auto cleanup2 = ScopeExit([&] {
    coordinator2.Shutdown();
    ctx2.Shutdown();
  });

  // Also verify AbortRestore rejects a restoration whose sys catalog restore is still pending.
  const auto rest_pending_sys = TxnSnapshotRestorationId::GenerateRandom();
  RestorationState pending_sys_rest(
      &ctx2, rest_pending_sys, &complete_snap, HybridTime::FromMicros(1000),
      IsSysCatalogRestored::kFalse);
  docdb::KeyValueWriteBatchPB pending_sys_batch;
  ASSERT_OK(pending_sys_rest.StoreToWriteBatch(&pending_sys_batch));
  ASSERT_OK(coordinator2.ApplyWritePair(
      pending_sys_batch.write_pairs(0).key(), pending_sys_batch.write_pairs(0).value()));
  ASSERT_TRUE(coordinator2.AbortRestore(
      rest_pending_sys, /* leader_term= */ 1, CoarseMonoClock::Now() + 5s).IsIllegalState());

  // Build a second failover entry with live, deleted, and missing RESTORED tablets plus a FAILED
  // tablet to verify deleted/missing RESTORED tablets are skipped and FAILED tablets are excluded.
  const auto rest_deleted_missing = TxnSnapshotRestorationId::GenerateRandom();
  SysRestorationEntryPB partial_entry;
  partial_entry.set_state(SysSnapshotEntryPB::RESTORING);
  partial_entry.set_snapshot_id(snap_id.data(), snap_id.size());
  partial_entry.set_is_sys_catalog_restored(true);
  partial_entry.set_restore_at_ht(HybridTime::FromMicros(1000).ToUint64());
  partial_entry.set_version(1);
  auto add_tablet_state = [&partial_entry](const TabletId& id, SysSnapshotEntryPB::State st) {
    auto* t = partial_entry.add_tablet_restorations();
    t->set_id(id);
    t->set_state(st);
  };
  add_tablet_state("rf-0", SysSnapshotEntryPB::RESTORED);
  add_tablet_state("rf-1", SysSnapshotEntryPB::FAILED);
  add_tablet_state("rf-2", SysSnapshotEntryPB::RESTORED);
  add_tablet_state("rf-3", SysSnapshotEntryPB::RESTORED);
  RestorationState partial_rest(&ctx2, rest_deleted_missing, partial_entry);
  docdb::KeyValueWriteBatchPB partial_batch;
  ASSERT_OK(partial_rest.StoreToWriteBatch(&partial_batch));

  ASSERT_OK(coordinator2.ApplyWritePair(snap_pair.key(), snap_pair.value()));
  ASSERT_OK(coordinator2.ApplyWritePair(aborted_write_pair.first, aborted_write_pair.second));
  ASSERT_OK(coordinator2.ApplyWritePair(
      partial_batch.write_pairs(0).key(), partial_batch.write_pairs(0).value()));
  coordinator2.SysCatalogLoaded(/* leader_term= */ 1);
  coordinator2.Start();

  // Only the 2 live RESTORED tablets (first_batch[0] from aborted_write_pair and "rf-0" from
  // partial_rest) should receive RESTORE_FINISHED.
  auto finished_failover = ASSERT_RESULT(ctx2.WaitForOpsByType(kRestoreFinishedOp, 2));
  ASSERT_EQ(finished_failover.size(), 2);
  {
    std::unordered_set<TabletId> finished_ids;
    for (const auto& op : finished_failover) {
      finished_ids.insert(op->tablet_id_copy());
    }
    ASSERT_TRUE(finished_ids.contains(first_batch[0]->tablet_id_copy()));
    ASSERT_TRUE(finished_ids.contains("rf-0"));
  }
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        TSHeartbeatResponsePB hb;
        RETURN_NOT_OK(coordinator2.FillHeartbeatResponse(&hb));
        size_t completed_count = 0;
        for (const auto& r : hb.snapshots_info().restorations()) {
          if (r.has_complete_time_ht()) {
            ++completed_count;
          }
        }
        return completed_count == 2;
      },
      10s, "Wait for failover leader to advertise aborted restorations complete_time_ht"));
  ASSERT_EQ(ctx2.PendingOpCount(kRestoreFinishedOp), 0);
}

TEST_F(SnapshotStateTest, ScheduleEditSerializedWithRestorationCompletion) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_reject_writes_when_disk_full) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_cdc_state_insert_on_setup) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_enable_sync_points) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_check_ts_count_for_create_table) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_replicas_per_gib_limit) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_poll_interval_ms) = 5000;

  auto clear_sync_points = ScopeExit([] {
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });
  SyncPoint::GetInstance()->EnableProcessing();

  PortPicker port_picker;
  MiniMaster mini_master(
      Env::Default(), GetTestPath("ScheduleEditSerializeMaster"), port_picker.AllocateFreePort(),
      port_picker.AllocateFreePort(), /* index= */ 0);
  ASSERT_OK(mini_master.Start());
  ASSERT_OK(mini_master.master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());

  auto* cm = mini_master.master()->catalog_manager_impl();
  auto sys_tablet = ASSERT_RESULT(cm->tablet_peer()->shared_tablet());
  ManualCallbackCoordinatorContext ctx(std::move(sys_tablet));
  MasterSnapshotCoordinator coordinator(
      &ctx, cm, mini_master.master()->tablet_split_manager());
  ctx.set_coordinator(&coordinator);
  ctx.set_apply_write_ops(true);
  auto cleanup = ScopeExit([&] {
    coordinator.Shutdown();
    ctx.Shutdown();
    mini_master.Shutdown();
  });

  // Register a snapshot schedule and a COMPLETE scheduled snapshot.
  SnapshotScheduleOptionsPB sched_opts;
  sched_opts.set_interval_sec(60);
  sched_opts.set_retention_duration_sec(3600);
  auto schedule = ASSERT_RESULT(SnapshotScheduleState::Create(&ctx, sched_opts));
  const auto schedule_id = schedule.id();
  docdb::KeyValueWriteBatchPB sched_batch;
  ASSERT_OK(schedule.StoreToWriteBatch(&sched_batch));
  ASSERT_OK(coordinator.ApplyWritePair(
      sched_batch.write_pairs(0).key(), sched_batch.write_pairs(0).value()));

  const auto snap_id = TxnSnapshotId::GenerateRandom();
  tserver::TabletSnapshotOpRequestPB snap_req;
  snap_req.set_snapshot_hybrid_time(HybridTime::FromMicros(1000).ToUint64());
  snap_req.set_schedule_id(schedule_id.data(), schedule_id.size());
  snap_req.set_imported(true);
  snap_req.add_tablet_id("st-0");
  SnapshotState complete_snap(&ctx, snap_id, snap_req);
  docdb::KeyValueWriteBatchPB snap_batch;
  ASSERT_OK(complete_snap.StoreToWriteBatch(&snap_batch));
  ASSERT_OK(coordinator.ApplyWritePair(
      snap_batch.write_pairs(0).key(), snap_batch.write_pairs(0).value()));

  // Direction 1: EditSnapshotSchedule arrives after PersistRestorationComplete submits its write
  // batch but before Raft applies it. The edit must wait until completion applies so the new
  // restoration_times entry is preserved in the edited schedule.
  const auto rest1_id = TxnSnapshotRestorationId::GenerateRandom();
  RestorationState rest1(
      &ctx, rest1_id, &complete_snap, HybridTime::FromMicros(1000), IsSysCatalogRestored::kTrue);
  docdb::KeyValueWriteBatchPB rest1_batch;
  ASSERT_OK(rest1.StoreToWriteBatch(&rest1_batch));
  ASSERT_OK(coordinator.ApplyWritePair(
      rest1_batch.write_pairs(0).key(), rest1_batch.write_pairs(0).value()));

  ctx.set_defer_write_ops(true);
  ASSERT_OK(coordinator.AbortRestore(rest1_id, /* leader_term= */ 1, CoarseMonoClock::Now() + 5s));
  ASSERT_OK(ctx.WaitForDeferredWriteCount(1));

  CountDownLatch edit1_waiting(1);
  SyncPoint::GetInstance()->SetCallBack(
      "MasterSnapshotCoordinator::RunSerializedScheduleWrite:BeforeWait",
      [&edit1_waiting](void*) { edit1_waiting.CountDown(); });

  Result<SnapshotScheduleInfoPB> edit1_res = STATUS(Uninitialized, "not run");
  TestThreadHolder threads1;
  threads1.AddThreadFunctor([&] {
    EditSnapshotScheduleRequestPB edit_req;
    edit_req.set_interval_sec(120);
    edit_req.set_retention_duration_sec(7200);
    edit1_res = coordinator.EditSnapshotSchedule(
        schedule_id, edit_req, /* leader_term= */ 1, CoarseMonoClock::Now() + 10s);
  });

  // Deterministically wait until the edit thread is blocked on the in-flight completion gate.
  edit1_waiting.Wait();
  SyncPoint::GetInstance()->ClearAllCallBacks();
  ASSERT_EQ(ctx.DeferredWriteCount(), 1);
  ASSERT_OK(ctx.ApplyNextDeferredWrite());

  // Now the edit submits its write using the applied options containing restoration_times[0].
  ASSERT_OK(ctx.WaitForDeferredWriteCount(1));
  ASSERT_OK(ctx.ApplyNextDeferredWrite());
  threads1.JoinAll();

  ASSERT_OK(edit1_res);
  ASSERT_EQ(edit1_res->options().interval_sec(), 120);
  ASSERT_EQ(edit1_res->options().retention_duration_sec(), 7200);
  ASSERT_EQ(edit1_res->options().restoration_times_size(), 1);

  // Direction 2: Normal FinishRestoration arrives while EditSnapshotSchedule is in flight.
  // Completion defers until the edit applies, then Poll() appends the second restoration time on
  // top of the edited schedule options without overwriting the edit.
  const auto rest2_id = TxnSnapshotRestorationId::GenerateRandom();
  RestorationState rest2(
      &ctx, rest2_id, &complete_snap, HybridTime::FromMicros(1000), IsSysCatalogRestored::kTrue);
  docdb::KeyValueWriteBatchPB rest2_batch;
  ASSERT_OK(rest2.StoreToWriteBatch(&rest2_batch));
  ASSERT_OK(coordinator.ApplyWritePair(
      rest2_batch.write_pairs(0).key(), rest2_batch.write_pairs(0).value()));
  coordinator.SysCatalogLoaded(/* leader_term= */ 1);
  auto rest2_ops = ASSERT_RESULT(
      ctx.WaitForOpsByType(tserver::TabletSnapshotOpRequestPB::RESTORE_ON_TABLET, 1));
  ASSERT_EQ(rest2_ops.size(), 1);

  Result<SnapshotScheduleInfoPB> edit2_res = STATUS(Uninitialized, "not run");
  TestThreadHolder threads2;
  threads2.AddThreadFunctor([&] {
    EditSnapshotScheduleRequestPB edit_req;
    edit_req.set_interval_sec(180);
    edit2_res = coordinator.EditSnapshotSchedule(
        schedule_id, edit_req, /* leader_term= */ 1, CoarseMonoClock::Now() + 10s);
  });
  ASSERT_OK(ctx.WaitForDeferredWriteCount(1));

  // Finish rest2 while EditSnapshotSchedule's write is in flight; completion must defer rather
  // than submitting a stale schedule row over the edit.
  rest2_ops[0]->InvokeCallback(tserver::TabletSnapshotOpResponsePB());
  ASSERT_EQ(ctx.DeferredWriteCount(), 1);

  // Apply EditSnapshotSchedule; its notify_poll triggers Poll() immediately to persist rest2
  // completion together with the second restoration_times entry on top of interval_sec == 180.
  ctx.set_defer_write_ops(false);
  ASSERT_OK(ctx.ApplyNextDeferredWrite());
  threads2.JoinAll();

  ASSERT_OK(edit2_res);
  ASSERT_EQ(edit2_res->options().interval_sec(), 180);

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        ListSnapshotSchedulesResponsePB list_resp;
        RETURN_NOT_OK(coordinator.ListSnapshotSchedules(schedule_id, &list_resp));
        return list_resp.schedules_size() == 1 &&
               list_resp.schedules(0).options().interval_sec() == 180 &&
               list_resp.schedules(0).options().restoration_times_size() == 2;
      },
      10s, "Wait for deferred restoration completion to preserve edit and append time"));

  // Direction 3: A timed-out EditSnapshotSchedule caller must keep the gate held until its
  // in-flight Raft write applies, so a subsequent AbortRestore (0 running tasks) defers schedule
  // completion (persisting FAILED first) and Poll() preserves the timed-out edit's retention.
  const auto rest3_id = TxnSnapshotRestorationId::GenerateRandom();
  RestorationState rest3(
      &ctx, rest3_id, &complete_snap, HybridTime::FromMicros(1000), IsSysCatalogRestored::kTrue);
  rest3.SetLeaderTerm(/* leader_term= */ 1);
  docdb::KeyValueWriteBatchPB rest3_batch;
  ASSERT_OK(rest3.StoreToWriteBatch(&rest3_batch));
  ASSERT_OK(coordinator.ApplyWritePair(
      rest3_batch.write_pairs(0).key(), rest3_batch.write_pairs(0).value()));
  coordinator.SysCatalogLoaded(/* leader_term= */ 1);
  auto rest3_ops = ASSERT_RESULT(
      ctx.WaitForOpsByType(tserver::TabletSnapshotOpRequestPB::RESTORE_ON_TABLET, 1));
  ASSERT_EQ(rest3_ops.size(), 1);

  ctx.set_defer_write_ops(true);
  {
    EditSnapshotScheduleRequestPB edit_req;
    edit_req.set_retention_duration_sec(9000);
    const auto timeout_res = coordinator.EditSnapshotSchedule(
        schedule_id, edit_req, /* leader_term= */ 1, CoarseMonoClock::Now() + 30ms);
    ASSERT_NOK(timeout_res);
    ASSERT_TRUE(timeout_res.status().IsTimedOut());
  }
  ASSERT_EQ(ctx.DeferredWriteCount(), 1);

  // Abort rest3 (still has 1 op running; clear its running op to simulate 0-in-flight abort).
  ASSERT_OK(coordinator.AbortRestore(rest3_id, /* leader_term= */ 1, CoarseMonoClock::Now() + 5s));
  ASSERT_OK(ctx.WaitForDeferredWriteCount(2));
  rest3_ops[0]->InvokeCallback(STATUS(Aborted, "rpc aborted"));
  // Completion is still deferred behind the timed-out edit's in-flight write.
  ASSERT_EQ(ctx.DeferredWriteCount(), 2);

  // Apply the timed-out edit (write 1) and AbortRestore's FAILED write (write 2).
  ctx.set_defer_write_ops(false);
  ASSERT_OK(ctx.ApplyNextDeferredWrite());
  ASSERT_OK(ctx.ApplyNextDeferredWrite());

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        ListSnapshotSchedulesResponsePB list_resp;
        RETURN_NOT_OK(coordinator.ListSnapshotSchedules(schedule_id, &list_resp));
        return list_resp.schedules_size() == 1 &&
               list_resp.schedules(0).options().retention_duration_sec() == 9000 &&
               list_resp.schedules(0).options().restoration_times_size() == 3;
      },
      10s, "Wait for timed-out edit and deferred abort completion to both persist"));

  // Direction 5: A restoration becomes terminal while a schedule write is in flight, and its
  // source snapshot is deleted before the write applies. The deferred completion must still be
  // persisted by Poll() even though the snapshot no longer exists.
  const auto rest4_id = TxnSnapshotRestorationId::GenerateRandom();
  RestorationState rest4(
      &ctx, rest4_id, &complete_snap, HybridTime::FromMicros(1000), IsSysCatalogRestored::kTrue);
  docdb::KeyValueWriteBatchPB rest4_batch;
  ASSERT_OK(rest4.StoreToWriteBatch(&rest4_batch));
  ASSERT_OK(coordinator.ApplyWritePair(
      rest4_batch.write_pairs(0).key(), rest4_batch.write_pairs(0).value()));
  coordinator.SysCatalogLoaded(/* leader_term= */ 1);
  auto rest4_ops = ASSERT_RESULT(
      ctx.WaitForOpsByType(tserver::TabletSnapshotOpRequestPB::RESTORE_ON_TABLET, 1));
  ASSERT_EQ(rest4_ops.size(), 1);

  ctx.set_defer_write_ops(true);
  {
    EditSnapshotScheduleRequestPB edit_req;
    edit_req.set_interval_sec(200);
    const auto timeout_res = coordinator.EditSnapshotSchedule(
        schedule_id, edit_req, /* leader_term= */ 1, CoarseMonoClock::Now() + 30ms);
    ASSERT_NOK(timeout_res);
    ASSERT_TRUE(timeout_res.status().IsTimedOut());
  }
  ASSERT_EQ(ctx.DeferredWriteCount(), 1);

  // The final restore callback makes rest4 terminal; completion defers behind the edit.
  rest4_ops[0]->InvokeCallback(STATUS(NotFound, "snapshot not found on tablet"));
  ASSERT_EQ(ctx.DeferredWriteCount(), 1);

  // Schedule retention deletes the source snapshot before the edit applies.
  const std::string tombstone(1, dockv::ValueEntryTypeAsChar::kTombstone);
  ASSERT_OK(coordinator.ApplyWritePair(snap_batch.write_pairs(0).key(), tombstone));

  ctx.set_defer_write_ops(false);
  ASSERT_OK(ctx.ApplyNextDeferredWrite());

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        ListSnapshotRestorationsResponsePB resp;
        RETURN_NOT_OK(coordinator.ListRestorations(rest4_id, TxnSnapshotId::Nil(), &resp));
        if (resp.restorations_size() != 1 ||
            !resp.restorations(0).entry().has_complete_time_ht()) {
          return false;
        }
        ListSnapshotSchedulesResponsePB list_resp;
        RETURN_NOT_OK(coordinator.ListSnapshotSchedules(schedule_id, &list_resp));
        return list_resp.schedules_size() == 1 &&
               list_resp.schedules(0).options().interval_sec() == 200 &&
               list_resp.schedules(0).options().restoration_times_size() == 4;
      },
      10s, "Wait for deferred completion to persist after source snapshot deletion"));

  // Direction 4: Shutdown() wakes a blocked EditSnapshotSchedule waiter with Aborted instead of
  // letting it submit a new write after shutdown.
  ctx.set_defer_write_ops(true);
  {
    EditSnapshotScheduleRequestPB edit_req;
    edit_req.set_interval_sec(240);
    const auto holder_res = coordinator.EditSnapshotSchedule(
        schedule_id, edit_req, /* leader_term= */ 1, CoarseMonoClock::Now() + 30ms);
    ASSERT_NOK(holder_res);
    ASSERT_TRUE(holder_res.status().IsTimedOut());
  }
  ASSERT_EQ(ctx.DeferredWriteCount(), 1);

  CountDownLatch shutdown_waiter(1);
  SyncPoint::GetInstance()->SetCallBack(
      "MasterSnapshotCoordinator::RunSerializedScheduleWrite:BeforeWait",
      [&shutdown_waiter](void*) { shutdown_waiter.CountDown(); });

  Result<SnapshotScheduleInfoPB> shutdown_edit_res = STATUS(Uninitialized, "not run");
  TestThreadHolder threads3;
  threads3.AddThreadFunctor([&] {
    EditSnapshotScheduleRequestPB edit_req;
    edit_req.set_interval_sec(300);
    shutdown_edit_res = coordinator.EditSnapshotSchedule(
        schedule_id, edit_req, /* leader_term= */ 1, CoarseMonoClock::Now() + 10s);
  });
  shutdown_waiter.Wait();
  SyncPoint::GetInstance()->ClearAllCallBacks();

  coordinator.Shutdown();
  threads3.JoinAll();
  ASSERT_NOK(shutdown_edit_res);
  ASSERT_TRUE(shutdown_edit_res.status().IsAborted());
  ASSERT_EQ(ctx.DeferredWriteCount(), 1);
}

// A new leader loads two terminal restorations that have no complete_time_ht. Poll() must
// complete both, also the one whose source snapshot is already deleted.
TEST_F(SnapshotStateTest, TerminalRestorationCompletesAfterFailoverWhenSnapshotIsGone) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_reject_writes_when_disk_full) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_cdc_state_insert_on_setup) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_check_ts_count_for_create_table) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tablet_replicas_per_gib_limit) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_poll_interval_ms) = 5;

  PortPicker port_picker;
  MiniMaster mini_master(
      Env::Default(), GetTestPath("SnapshotGoneFailoverMaster"), port_picker.AllocateFreePort(),
      port_picker.AllocateFreePort(), /* index= */ 0);
  ASSERT_OK(mini_master.Start());
  ASSERT_OK(mini_master.master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());

  auto* cm = mini_master.master()->catalog_manager_impl();
  auto sys_tablet = ASSERT_RESULT(cm->tablet_peer()->shared_tablet());
  ManualCallbackCoordinatorContext ctx(std::move(sys_tablet));
  MasterSnapshotCoordinator coordinator(&ctx, cm, mini_master.master()->tablet_split_manager());
  ctx.set_coordinator(&coordinator);
  ctx.set_apply_write_ops(true);
  auto cleanup = ScopeExit([&] {
    coordinator.Shutdown();
    ctx.Shutdown();
    mini_master.Shutdown();
  });

  auto make_snapshot_request = [](const TabletId& tablet_id) {
    tserver::TabletSnapshotOpRequestPB req;
    req.set_snapshot_hybrid_time(HybridTime::FromMicros(1000).ToUint64());
    req.set_imported(true);
    req.add_tablet_id(tablet_id);
    return req;
  };
  // What the old leader wrote for an aborted restoration: all tablets FAILED, no complete_time_ht.
  auto apply_aborted_restoration = [&](
      const TxnSnapshotRestorationId& restoration_id, SnapshotState* snapshot) -> Status {
    RestorationState restoration(
        &ctx, restoration_id, snapshot, HybridTime::FromMicros(1000), IsSysCatalogRestored::kTrue);
    RETURN_NOT_OK(restoration.Abort());
    SCHECK(restoration.AllTabletsDone(), IllegalState, "Aborted restoration is not terminal");
    docdb::KeyValueWriteBatchPB batch;
    RETURN_NOT_OK(restoration.StoreToWriteBatch(&batch));
    return coordinator.ApplyWritePair(batch.write_pairs(0).key(), batch.write_pairs(0).value());
  };
  auto has_complete_time = [&](const TxnSnapshotRestorationId& restoration_id) -> Result<bool> {
    ListSnapshotRestorationsResponsePB resp;
    RETURN_NOT_OK(coordinator.ListRestorations(restoration_id, TxnSnapshotId::Nil(), &resp));
    return resp.restorations_size() == 1 && resp.restorations(0).entry().has_complete_time_ht();
  };

  // The new leader has this snapshot.
  SnapshotState present_snapshot(
      &ctx, TxnSnapshotId::GenerateRandom(), make_snapshot_request("present-0"));
  docdb::KeyValueWriteBatchPB present_batch;
  ASSERT_OK(present_snapshot.StoreToWriteBatch(&present_batch));
  ASSERT_OK(coordinator.ApplyWritePair(
      present_batch.write_pairs(0).key(), present_batch.write_pairs(0).value()));
  // This snapshot was deleted before the failover, so the new leader never loads it.
  SnapshotState deleted_snapshot(
      &ctx, TxnSnapshotId::GenerateRandom(), make_snapshot_request("deleted-0"));

  const auto restoration_with_snapshot = TxnSnapshotRestorationId::GenerateRandom();
  const auto restoration_without_snapshot = TxnSnapshotRestorationId::GenerateRandom();
  ASSERT_OK(apply_aborted_restoration(restoration_with_snapshot, &present_snapshot));
  ASSERT_OK(apply_aborted_restoration(restoration_without_snapshot, &deleted_snapshot));

  coordinator.SysCatalogLoaded(/* leader_term= */ 1);
  coordinator.Start();

  ASSERT_OK(WaitFor(
      [&] { return has_complete_time(restoration_with_snapshot); }, 10s,
      "Restoration with source snapshot gets complete_time_ht"));
  ASSERT_OK(WaitFor(
      [&] { return has_complete_time(restoration_without_snapshot); }, 10s,
      "Restoration without source snapshot gets complete_time_ht"));
}

} // namespace yb::master
