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

#include "yb/client/client.h"

#include "yb/common/common_flags.h"
#include "yb/common/ddl_mode-test-util.h"
#include "yb/tserver/ts_local_lock_manager.h"

#include "yb/docdb/docdb-test.h"
#include "yb/docdb/lock_util.h"
#include "yb/docdb/object_lock_data.h"
#include "yb/docdb/object_lock_shared_state.h"
#include "yb/docdb/object_lock_shared_state_manager.h"

#include "yb/master/master_ddl.pb.h"

#include "yb/rpc/thread_pool.h"

#include "yb/server/hybrid_clock.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/tablet_server_interface.h"
#include "yb/tserver/tablet_server-test-base.h"
#include "yb/tserver/tserver_shared_mem.h"

#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"
#include "yb/util/tsan_util.h"

DECLARE_bool(TEST_assert_olm_empty_locks_map);
DECLARE_bool(TEST_olm_skip_scheduling_waiter_resumption);
DECLARE_bool(TEST_olm_skip_sending_wait_for_probes);
DECLARE_bool(enable_object_lock_fastpath);
DECLARE_bool(enable_ysql);

DECLARE_uint64(object_lock_fastpath_buffer_size);

METRIC_DECLARE_counter(object_locking_lock_acquires);
METRIC_DECLARE_counter(object_locking_lock_releases);
METRIC_DECLARE_gauge_uint64(object_locking_fastpath_pg_acquires);
METRIC_DECLARE_gauge_uint64(object_locking_fastpath_pg_releases);
METRIC_DECLARE_gauge_uint64(object_locking_fastpath_tserver_acquires);
METRIC_DECLARE_gauge_uint64(object_locking_fastpath_tserver_releases);

using namespace std::literals;

using yb::docdb::DocDBTableLocksConflictMatrixTest;
using yb::docdb::IntentTypeSetAdd;
using yb::docdb::LockState;
using yb::docdb::ObjectLockFastpathLockType;
using yb::docdb::ObjectLockOwner;
using yb::docdb::ObjectLockPrefix;

namespace yb::tserver {

using LockStateMap = std::unordered_map<ObjectLockPrefix, LockState>;

auto kTxn1 = ObjectLockOwner{TransactionId::GenerateRandom(), 1};
auto kTxn2 = ObjectLockOwner{TransactionId::GenerateRandom(), 1};
auto kTxn3 = ObjectLockOwner{TransactionId::GenerateRandom(), 1};

constexpr auto kDatabase1 = 1;
constexpr auto kDatabase2 = 2;
constexpr auto kObject1 = 1;
constexpr auto kObject2 = 2;
constexpr auto kObject3 = 3;
constexpr auto kObject4 = 4;
constexpr uint32_t kDefaultObjectId = 0;
constexpr uint32_t kDefaultObjectSubId = 0;
constexpr auto kDefaultTestStatusTabletId = "test_status_tablet";

class TSLocalLockManagerTest : public TabletServerTestBase {
 protected:
  void SetUp() override {
    ToggleDDLMode(/* use_legacy = */ false);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_assert_olm_empty_locks_map) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_olm_skip_sending_wait_for_probes) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_object_lock_fastpath) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql) = true;
    TabletServerTestBase::SetUp();
    StartTabletServer();
    auto& server = *mini_server_->server();
    lm_ = CHECK_NOTNULL(server.ts_local_lock_manager()).get();
    LockManagerBootstrap();
    lm_->TEST_MarkBootstrapped();
    BeforeSharedMemorySetup();
    // Skip shared mem negotiation since there is no pg supervisor managing conections,
    // and hence the negotiation callback never happens.
    ASSERT_OK(server.SkipSharedMemoryNegotiation());
    shared_manager_ = server.ObjectLockSharedStateManager();
    lock_owner_registry_ = &shared_manager_->registry();
  }

  virtual void LockManagerBootstrap() {}

  virtual void BeforeSharedMemorySetup() {}

  void TearDown() override {
    shared_mem_states_.clear();
    TabletServerTestBase::TearDown();
  }

  Status LockRelations(
      const ObjectLockOwner& owner, uint32_t database_id, const std::vector<uint32_t>& relation_ids,
      const std::vector<TableLockType>& lock_types,
      CoarseTimePoint deadline = CoarseTimePoint::max(), LockStateMap* state_map = nullptr,
      TransactionId bg_txn = TransactionId::Nil(),
      std::optional<uint64_t> start_time = std::nullopt) {
    SCHECK_EQ(relation_ids.size(), lock_types.size(), IllegalState, "Expected equal sizes");
    tserver::AcquireObjectLockRequestPB req;
    owner.PopulateLockRequest(&req);
    req.set_status_tablet(kDefaultTestStatusTabletId);
    for (size_t i = 0; i < relation_ids.size(); i++) {
      auto* lock = req.add_object_locks();
      lock->set_database_oid(database_id);
      lock->set_relation_oid(relation_ids[i]);
      lock->set_object_oid(kDefaultObjectId);
      lock->set_object_sub_oid(kDefaultObjectSubId);
      lock->set_lock_type(lock_types[i]);
    }
    req.set_propagated_hybrid_time(start_time.value_or(MonoTime::Now().ToUint64()));
    if (!bg_txn.IsNil()) {
      req.set_background_transaction_id(bg_txn.data(), bg_txn.size());
    }
    Synchronizer synchronizer;
    lm_->AcquireObjectLocksAsync(req, deadline, synchronizer.AsStdStatusCallback());
    RETURN_NOT_OK(synchronizer.Wait());
    if (!state_map) {
      return Status::OK();
    }
    auto res = VERIFY_RESULT(DetermineObjectsToLock(req.object_locks()));
    bool is_lock_redundant = std::ranges::all_of(res.lock_batch, [&](auto lock_batch_entry) {
      return docdb::LockStateContains(
          (*state_map)[lock_batch_entry.key], IntentTypeSetAdd(lock_batch_entry.intent_types));
    });
    if (!is_lock_redundant) {
      for (auto& lock_batch_entry : res.lock_batch) {
        (*state_map)[lock_batch_entry.key] += IntentTypeSetAdd(lock_batch_entry.intent_types);
      }
    }
    return Status::OK();
  }

  Status LockRelation(
      const ObjectLockOwner& owner, uint32_t database_id, uint32_t relation_id,
      TableLockType lock_type, CoarseTimePoint deadline = CoarseTimePoint::max(),
      LockStateMap* state_map = nullptr, TransactionId bg_txn = TransactionId::Nil()) {
    if (deadline == CoarseTimePoint{}) {
      deadline = CoarseMonoClock::Now() + 1s * kTimeMultiplier;
    }
    return LockRelations(
        owner, database_id, {relation_id}, {lock_type}, deadline, state_map, bg_txn);
  }

  struct FenceOptions {
    bool fence = false;
    TransactionId co_owner = TransactionId::Nil();
    bool pass_any = false;
    TransactionId bg_txn = TransactionId::Nil();
  };

  // Locks `relation_ids` of kDatabase1 in `lock_type`, with the given fence options. A fence owner
  // has no status tablet.
  Status LockRelationsWithFenceOptions(
      const ObjectLockOwner& owner, const std::vector<uint32_t>& relation_ids,
      TableLockType lock_type, const FenceOptions& options,
      CoarseTimePoint deadline = CoarseTimePoint()) {
    if (deadline == CoarseTimePoint()) {
      deadline = CoarseMonoClock::Now() + 1s * kTimeMultiplier;
    }
    tserver::AcquireObjectLockRequestPB req;
    owner.PopulateLockRequest(&req);
    if (!options.fence) {
      req.set_status_tablet(kDefaultTestStatusTabletId);
    }
    for (auto relation_id : relation_ids) {
      auto* lock = req.add_object_locks();
      lock->set_database_oid(kDatabase1);
      lock->set_relation_oid(relation_id);
      lock->set_object_oid(kDefaultObjectId);
      lock->set_object_sub_oid(kDefaultObjectSubId);
      lock->set_lock_type(lock_type);
    }
    req.set_propagated_hybrid_time(MonoTime::Now().ToUint64());
    req.set_fence(options.fence);
    if (!options.co_owner.IsNil()) {
      req.set_fence_co_owner_txn_id(options.co_owner.data(), options.co_owner.size());
    }
    req.set_pass_any_fence(options.pass_any);
    if (!options.bg_txn.IsNil()) {
      req.set_background_transaction_id(options.bg_txn.data(), options.bg_txn.size());
    }
    Synchronizer synchronizer;
    lm_->AcquireObjectLocksAsync(req, deadline, synchronizer.AsStdStatusCallback());
    return synchronizer.Wait();
  }

  Status LockRelationWithFenceOptions(
      const ObjectLockOwner& owner, uint32_t relation_id, TableLockType lock_type,
      const FenceOptions& options, CoarseTimePoint deadline = CoarseTimePoint()) {
    return LockRelationsWithFenceOptions(owner, {relation_id}, lock_type, options, deadline);
  }

  Status ReleaseLocksForSubtxn(
      const ObjectLockOwner& owner, CoarseTimePoint deadline = CoarseTimePoint::max()) {
    tserver::ReleaseObjectLockRequestPB req;
    owner.PopulateReleaseRequest(&req, false /* release all locks */);
    return ResultToStatus(lm_->ReleaseObjectLocks(req, deadline));
  }

  Status ReleaseLocksForOwner(
      const ObjectLockOwner& owner, CoarseTimePoint deadline = CoarseTimePoint::max()) {
    tserver::ReleaseObjectLockRequestPB req;
    owner.PopulateReleaseRequest(&req);
    return ResultToStatus(lm_->ReleaseObjectLocks(req, deadline));
  }

  Result<docdb::ObjectLockOwnerRegistry::RegistrationGuard>
  RegisterTransaction(TransactionId txn_id) {
    ParentProcessGuard g;
    auto shared_state = VERIFY_RESULT(shared_manager_->AllocateShared());
    auto& state = *shared_state.get();
    shared_mem_states_.try_emplace(txn_id, std::move(shared_state));
    return lock_owner_registry_->Register(state, txn_id, TabletId());
  }

  struct TransactionRegistrator {
    std::promise<Result<TransactionMetadata>> promise;
    TransactionId txn_id;

    void resolve() {
      promise.set_value(TransactionMetadata(txn_id));
    }
    void fail() {
      promise.set_value(STATUS(RuntimeError, "Simulating failure to get metadata"));
    }
  };

  Result<std::pair<docdb::ObjectLockOwnerRegistry::RegistrationGuard, TransactionRegistrator>>
  RegisterTransactionDeferred(TransactionId txn_id) {
    ParentProcessGuard g;
    auto shared_state = VERIFY_RESULT(shared_manager_->AllocateShared());
    auto& state = *shared_state.get();
    shared_mem_states_.try_emplace(txn_id, std::move(shared_state));
    std::promise<Result<TransactionMetadata>> promise;
    std::shared_future future = promise.get_future();
    return std::make_pair(
      lock_owner_registry_->Register(state, std::move(future)),
      TransactionRegistrator(std::move(promise), txn_id));
  }

  bool LockRelationPgFastpath(
      TransactionId txn_id, SubTransactionId subtxn_id, uint32_t database_id, uint32_t relation_id,
      ObjectLockFastpathLockType lock_type) {
    auto iter = shared_mem_states_.find(txn_id);
    CHECK(iter != shared_mem_states_.end());
    return iter->second->Lock({
        .subtxn_id = subtxn_id,
        .database_oid = database_id,
        .relation_oid = relation_id,
        .object_oid = kDefaultObjectId,
        .object_sub_oid = kDefaultObjectSubId,
        .lock_type = lock_type});
  }

  bool LockRelationTServerFastpath(
      TransactionId txn_id, SubTransactionId subtxn_id, uint32_t database_id, uint32_t relation_id,
      ObjectLockFastpathLockType lock_type) {
    ParentProcessGuard g;
    auto iter = shared_mem_states_.find(txn_id);
    CHECK(iter != shared_mem_states_.end());
    return iter->second->TServerLock({
        .subtxn_id = subtxn_id,
        .database_oid = database_id,
        .relation_oid = relation_id,
        .object_oid = kDefaultObjectId,
        .object_sub_oid = kDefaultObjectSubId,
        .lock_type = lock_type});
  }

  bool ReleaseLocksPgFastpath(TransactionId txn_id) {
    auto iter = shared_mem_states_.find(txn_id);
    CHECK(iter != shared_mem_states_.end());
    return iter->second->UnlockAll();
  }

  bool ReleaseLocksTServerFastpath(TransactionId txn_id) {
    ParentProcessGuard g;
    auto iter = shared_mem_states_.find(txn_id);
    CHECK(iter != shared_mem_states_.end());
    return iter->second->TServerUnlockAll();
  }

  size_t GrantedLocksSize() {
    return lm_->TEST_GrantedLocksSize();
  }

  size_t WaitingLocksSize() {
    return lm_->TEST_WaitingLocksSize();
  }

  bool DoesLockTypeContainLock(TableLockType a, TableLockType b) {
    auto entries1 = docdb::GetEntriesForLockType(a);
    auto entries2 = docdb::GetEntriesForLockType(b);
    for (auto& [key2, intent_type2] : entries2) {
      bool contains = std::ranges::any_of(entries1, [&](auto key_and_intent) {
        return key_and_intent.first == key2 &&
               docdb::LockStateContains(IntentTypeSetAdd(key_and_intent.second),
                                        IntentTypeSetAdd(intent_type2));
      });
      if (!contains) {
        return false;
      }
    }
    return true;
  }

  template<typename Metric>
  auto ReadMetric(const auto& prototype) {
    return mini_server_->metric_entity().FindOrNull<Metric>(prototype)->value();
  }

  uint64_t ReadCounter(const auto& prototype) {
    return ReadMetric<Counter>(prototype);
  }

  uint64_t ReadFunctionGauge(const auto& prototype) {
    return ReadMetric<FunctionGauge<uint64_t>>(prototype);
  }

  tserver::TSLocalLockManager* lm_;
  tserver::SharedMemoryManager* shared_mem_manager_;
  docdb::ObjectLockSharedStateManager* shared_manager_;
  docdb::ObjectLockOwnerRegistry* lock_owner_registry_;
  std::unordered_map<TransactionId, docdb::ObjectLockSharedStateHolder> shared_mem_states_;
};

TEST_F(TSLocalLockManagerTest, TestLockAndRelease) {
  for (auto l = TableLockType_MIN + 1; l <= TableLockType_MAX; l++) {
    ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType(l)));
    ASSERT_GE(GrantedLocksSize(), 1);
    ASSERT_EQ(WaitingLocksSize(), 0);

    ASSERT_OK(ReleaseLocksForOwner(kTxn1));
    ASSERT_EQ(GrantedLocksSize(), 0);
    ASSERT_EQ(WaitingLocksSize(), 0);
  }
}

TEST_F(TSLocalLockManagerTest, TestAcquireAppliesLeaseEpochFloorsBeforeValidation) {
  constexpr auto kSessionHostUuid = "origin-ts";
  constexpr uint64_t kRejectedLeaseEpoch = 10;
  constexpr uint64_t kAcceptedLeaseEpoch = 11;
  constexpr uint64_t kIgnoreLeaseEpochsBefore = 11;

  auto make_acquire = [&](const ObjectLockOwner& owner, uint64_t lease_epoch) {
    tserver::AcquireObjectLockRequestPB req;
    owner.PopulateLockRequest(&req);
    req.set_status_tablet(kDefaultTestStatusTabletId);
    req.set_session_host_uuid(kSessionHostUuid);
    req.set_lease_epoch(lease_epoch);
    req.set_propagated_hybrid_time(MonoTime::Now().ToUint64());
    auto* lock = req.add_object_locks();
    lock->set_database_oid(kDatabase1);
    lock->set_relation_oid(kObject1);
    lock->set_object_oid(kDefaultObjectId);
    lock->set_object_sub_oid(kDefaultObjectSubId);
    lock->set_lock_type(TableLockType::ACCESS_SHARE);
    return req;
  };

  auto rejected_owner = ObjectLockOwner{TransactionId::GenerateRandom(), 1};
  auto rejected_req = make_acquire(rejected_owner, kRejectedLeaseEpoch);
  auto* floor = rejected_req.add_lease_epoch_floors();
  floor->set_session_host_uuid(kSessionHostUuid);
  floor->set_ignore_lease_epochs_before(kIgnoreLeaseEpochsBefore);
  Synchronizer rejected_sync;
  lm_->AcquireObjectLocksAsync(
      rejected_req, CoarseMonoClock::Now() + 5s, rejected_sync.AsStdStatusCallback());
  auto rejected_status = rejected_sync.Wait();
  ASSERT_NOK(rejected_status);
  ASSERT_STR_CONTAINS(rejected_status.ToString(), "latest valid lease epoch");

  auto accepted_owner = ObjectLockOwner{TransactionId::GenerateRandom(), 1};
  auto accepted_req = make_acquire(accepted_owner, kAcceptedLeaseEpoch);
  Synchronizer accepted_sync;
  lm_->AcquireObjectLocksAsync(
      accepted_req, CoarseMonoClock::Now() + 5s, accepted_sync.AsStdStatusCallback());
  ASSERT_OK(accepted_sync.Wait());
  ASSERT_OK(ReleaseLocksForOwner(accepted_owner));
}

// CheckRequestorLeaseEpoch is what the YSQL read, write and commit paths use to refuse ops from a
// session whose lease epoch master has revoked.
//
// Three tservers are involved:
// - S, whose lock manager is lm_: it serves the ops and checks them.
// - R (kSessionHostUuid): hosts the session the ops come from. The CheckRequestorLeaseEpoch calls
//   below check an op from R stamped with the given lease epoch.
// - O (kOtherHostUuid): any other tserver. Its global lock request, as master fans it out to S,
//   carries master's lease epoch floor for R; that is how S learns R's floor here. Its other
//   fields are just what an acquire needs.
TEST_F(TSLocalLockManagerTest, TestCheckRequestorLeaseEpoch) {
  constexpr auto kSessionHostUuid = "origin-ts";
  constexpr auto kOtherHostUuid = "other-ts";

  // No floor recorded for the host yet: any epoch passes.
  ASSERT_OK(lm_->CheckRequestorLeaseEpoch(kSessionHostUuid, 1));

  // Has S acquire, and release, a lock for O with master's floor for R attached.
  auto apply_floor = [&](uint64_t ignore_lease_epochs_before) -> Status {
    auto owner = ObjectLockOwner{TransactionId::GenerateRandom(), 1};
    tserver::AcquireObjectLockRequestPB req;
    owner.PopulateLockRequest(&req);
    req.set_status_tablet(kDefaultTestStatusTabletId);
    req.set_session_host_uuid(kOtherHostUuid);
    req.set_lease_epoch(1);
    req.set_propagated_hybrid_time(MonoTime::Now().ToUint64());
    auto* lock = req.add_object_locks();
    lock->set_database_oid(kDatabase1);
    lock->set_relation_oid(kObject1);
    lock->set_object_oid(kDefaultObjectId);
    lock->set_object_sub_oid(kDefaultObjectSubId);
    lock->set_lock_type(TableLockType::ACCESS_SHARE);
    auto* floor = req.add_lease_epoch_floors();
    floor->set_session_host_uuid(kSessionHostUuid);
    floor->set_ignore_lease_epochs_before(ignore_lease_epochs_before);
    Synchronizer sync;
    lm_->AcquireObjectLocksAsync(req, CoarseMonoClock::Now() + 5s, sync.AsStdStatusCallback());
    RETURN_NOT_OK(sync.Wait());
    return ReleaseLocksForOwner(owner);
  };

  ASSERT_OK(apply_floor(3));
  ASSERT_NOK_STR_CONTAINS(
      lm_->CheckRequestorLeaseEpoch(kSessionHostUuid, 2), "latest valid lease epoch");
  ASSERT_OK(lm_->CheckRequestorLeaseEpoch(kSessionHostUuid, 3));
  ASSERT_OK(lm_->CheckRequestorLeaseEpoch(kSessionHostUuid, 4));
  // Floors are per host.
  ASSERT_OK(lm_->CheckRequestorLeaseEpoch(kOtherHostUuid, 1));

  // Floors only move forward: a stale, lower floor does not readmit epoch 2.
  ASSERT_OK(apply_floor(1));
  ASSERT_NOK(lm_->CheckRequestorLeaseEpoch(kSessionHostUuid, 2));
}

TEST_F(TSLocalLockManagerTest, TestFastpathLockAndRelease) {
  auto txn1 = ASSERT_RESULT(RegisterTransaction(kTxn1.txn_id));
  for (auto l = TableLockType_MIN + 1; l <= TableLockType_MAX; l++) {
    auto lock_type = docdb::MakeObjectLockFastpathLockType(TableLockType(l));
    if (!lock_type) {
      continue;
    }

    ASSERT_TRUE(LockRelationPgFastpath(
        kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1, *lock_type));
    ASSERT_GE(GrantedLocksSize(), 1);
    ASSERT_EQ(WaitingLocksSize(), 0);

    ASSERT_OK(ReleaseLocksForOwner(kTxn1));
    ASSERT_EQ(GrantedLocksSize(), 0);
    ASSERT_EQ(WaitingLocksSize(), 0);
  }
  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
}

TEST_F(TSLocalLockManagerTest, TestFastpathConflictMatrix) {
  google::SetVLOGLevel("object_lock_shared*", 1);
  auto inner_txn = ASSERT_RESULT(RegisterTransaction(kTxn2.txn_id));
  for (auto l = TableLockType_MIN + 1; l <= TableLockType_MAX; l++) {
    auto outer_lock = TableLockType(l);
    auto outer_entries = docdb::GetEntriesForLockType(outer_lock);
    ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, outer_lock));
    for (auto fastpath_lock : docdb::ObjectLockFastpathLockTypeList()) {
      auto inner_lock = FastpathLockTypeToTableLockType(fastpath_lock);
      auto inner_entries = docdb::GetEntriesForLockType(inner_lock);
      LOG(INFO) << "Checking fastpath for " << TableLockType_Name(inner_lock)
                << " with existing lock " << TableLockType_Name(outer_lock);
      auto is_conflicting = ASSERT_RESULT(
          DocDBTableLocksConflictMatrixTest::ObjectLocksConflict(outer_entries, inner_entries));
      auto lock_acquired = LockRelationPgFastpath(
          kTxn2.txn_id, kTxn2.subtxn_id, kDatabase1, kObject1, fastpath_lock);
      ASSERT_TRUE(is_conflicting ^ lock_acquired)
          << "lock type " << TableLockType_Name(outer_lock)
          << ", " << TableLockType_Name(inner_lock)
          << " - is_conflicting: " << is_conflicting
          << ", fastpath_lock_acquired: " << lock_acquired;
      ASSERT_OK(ReleaseLocksForOwner(kTxn2));
    }
    ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  }
}

TEST_F(TSLocalLockManagerTest, TestFastpathMultipleSessions) {
  auto txn1 = ASSERT_RESULT(RegisterTransaction(kTxn1.txn_id));
  auto txn2 = ASSERT_RESULT(RegisterTransaction(kTxn2.txn_id));

  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowExclusive));
  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn2.txn_id, kTxn2.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowExclusive));

  ASSERT_EQ(GrantedLocksSize(), 4);
  ASSERT_EQ(WaitingLocksSize(), 0);
  ASSERT_OK(ReleaseLocksForOwner(kTxn1));

  ASSERT_EQ(GrantedLocksSize(), 2);
  ASSERT_EQ(WaitingLocksSize(), 0);
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
}

TEST_F(TSLocalLockManagerTest, TestFastpathConflictWithExisting) {
  auto txn1 = ASSERT_RESULT(RegisterTransaction(kTxn1.txn_id));

  ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::EXCLUSIVE));

  ASSERT_FALSE(LockRelationPgFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowExclusive));

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));

  ASSERT_EQ(GrantedLocksSize(), 2);
  ASSERT_EQ(WaitingLocksSize(), 0);
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
}

TEST_F(TSLocalLockManagerTest, TestFastpathBlockLaterConflicting) {
  auto txn1 = ASSERT_RESULT(RegisterTransaction(kTxn1.txn_id));

  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowExclusive));

  auto status_future = std::async(std::launch::async, [&]() {
    return LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::EXCLUSIVE);
  });

  SleepFor(1s * kTimeMultiplier);
  ASSERT_GE(WaitingLocksSize(), 1);

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));

  ASSERT_OK(status_future.get());

  ASSERT_EQ(GrantedLocksSize(), 2);
  ASSERT_EQ(WaitingLocksSize(), 0);
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
}

TEST_F(TSLocalLockManagerTest, TestFastpathBlockLaterConflictingTimeout) {
  auto txn1 = ASSERT_RESULT(RegisterTransaction(kTxn1.txn_id));

  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowExclusive));

  ASSERT_NOK(LockRelation(
      kTxn2, kDatabase1, kObject1, TableLockType::EXCLUSIVE,
      CoarseMonoClock::Now() + 1s * kTimeMultiplier));

  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowExclusive));

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));

  ASSERT_EQ(GrantedLocksSize(), 0);
  ASSERT_EQ(WaitingLocksSize(), 0);
}

TEST_F(TSLocalLockManagerTest, TestFastpathReleaseDuplicateExclusiveIntents) {
  auto txn2 = ASSERT_RESULT(RegisterTransaction(kTxn2.txn_id));
  // Test that exclusive lock intents from repeated locks on the same object are properly released.
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::EXCLUSIVE));
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::EXCLUSIVE));
  ASSERT_OK(ReleaseLocksForOwner(kTxn1));

  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn2.txn_id, kTxn2.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowExclusive));
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
}

TEST_F(TSLocalLockManagerTest, TestFastpathWeakStrongNoConflict) {
  auto txn2 = ASSERT_RESULT(RegisterTransaction(kTxn2.txn_id));
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::SHARE));
  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn2.txn_id, kTxn2.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowShare));
  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
}

TEST_F(TSLocalLockManagerTest, TestReleaseLocksForOwner) {
  for (int i = 0; i < 5; i++) {
    ASSERT_OK(LockRelation(kTxn1, kDatabase1, i, TableLockType::ACCESS_SHARE));
  }

  TestThreadHolder thread_holder;
  CountDownLatch blocker_pending{1};
  thread_holder.AddThreadFunctor([this, &blocker_pending] {
    for (int i = 0; i < 5; i++) {
      ASSERT_OK(LockRelation(kTxn2, kDatabase1, i, TableLockType::ACCESS_EXCLUSIVE));
    }
    blocker_pending.CountDown();
  });
  SleepFor(2s * kTimeMultiplier);
  ASSERT_EQ(blocker_pending.count(), 1);

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_TRUE(blocker_pending.WaitFor(2s * kTimeMultiplier));
  thread_holder.WaitAndStop(2s * kTimeMultiplier);
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
}

TEST_F(TSLocalLockManagerTest, TestWaitersAndBlocker) {
  constexpr auto kNumReaders = 5;

  CountDownLatch blocker_started{1};
  CountDownLatch waiters_started{kNumReaders};
  CountDownLatch waiters_blocked{kNumReaders};

  std::vector<ObjectLockOwner> reader_txns;
  for (uint64_t i = 0; i < kNumReaders; i++) {
    reader_txns.push_back(
        ObjectLockOwner{TransactionId::GenerateRandom(), 1});
    ASSERT_OK(LockRelation(
        reader_txns[i],
        kDatabase1, kObject1, TableLockType::ACCESS_SHARE));
  }
  ASSERT_EQ(GrantedLocksSize(), kNumReaders);
  ASSERT_EQ(WaitingLocksSize(), 0);

  auto status_future = std::async(std::launch::async, [&]() {
    blocker_started.CountDown();
    return LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::ACCESS_EXCLUSIVE);
  });

  ASSERT_TRUE(blocker_started.WaitFor(2s * kTimeMultiplier));
  SleepFor(2s * kTimeMultiplier);
  ASSERT_GE(WaitingLocksSize(), 1);

  for (int i = 0; i < kNumReaders; i++) {
    ASSERT_OK(ReleaseLocksForOwner(reader_txns[i]));
    if (i + 1 < kNumReaders) {
      ASSERT_NE(status_future.wait_for(0s), std::future_status::ready);
    }
  }
  ASSERT_OK(status_future.get());

  TestThreadHolder thread_holder;
  for (int i = 0; i < kNumReaders; i++) {
    thread_holder.AddThreadFunctor([&, i] {
      waiters_started.CountDown();
      ASSERT_OK(LockRelation(reader_txns[i], kDatabase1, kObject1, TableLockType::ACCESS_SHARE));
      waiters_blocked.CountDown();
    });
  }
  ASSERT_EQ(waiters_blocked.count(), 5);

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_TRUE(waiters_blocked.WaitFor(2s * kTimeMultiplier));
  ASSERT_EQ(GrantedLocksSize(), kNumReaders);
  thread_holder.WaitAndStop(2s * kTimeMultiplier);
  for (int i = 0; i < kNumReaders; i++) {
    ASSERT_OK(ReleaseLocksForOwner(reader_txns[i]));
  }
}

TEST_F(TSLocalLockManagerTest, TestLockTypeNoneErrors) {
  ASSERT_NOK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::NONE));
  ASSERT_GE(GrantedLocksSize(), 0);
}

TEST_F(TSLocalLockManagerTest, TestSessionIgnoresLockConflictWithSelf) {
  for (auto l = TableLockType_MIN + 1; l <= TableLockType_MAX; l++) {
    ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType(l)));
  }
  // The above lock requests would lead to 2 entries in the granted locks map for the following keys
  // {1, kWeakObjectLock}
  // {1, kStrongObjectLock}
  ASSERT_EQ(GrantedLocksSize(), 2);
  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
}

// The below test asserts that the lock manager signals the corresponding condition variable on
// every release call so as to unblock potential waiters.
TEST_F(TSLocalLockManagerTest, TestWaitersSignaledOnEveryRelease) {
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::ACCESS_SHARE));
  ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::ACCESS_SHARE));

  auto status_future = std::async(std::launch::async, [&]() {
    return LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::ACCESS_EXCLUSIVE);
  });
  ASSERT_NE(status_future.wait_for(1s * kTimeMultiplier), std::future_status::ready);

  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_OK(status_future.get());
  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
}

#ifndef NDEBUG
// When a lock rpc fails while locking the k'th key, only locks acquired as part of that rpc
// i.e (1 -> k-1) are rolled back/released. Previous locks acquired by the txn still remain
// valid until an explicit unlock request is executed. The below test asserts this behavior.
TEST_F(TSLocalLockManagerTest, TestFailedLockRpcSemantics) {
  ASSERT_OK(LockRelations(
      kTxn1, kDatabase1, {kObject1, kObject2},
      {TableLockType::ACCESS_SHARE, TableLockType::SHARE_UPDATE_EXCLUSIVE}));

  ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::ACCESS_SHARE));
  // Granted locks map would have the following keys
  // txn1 + {1, kWeakObjectLock}
  // txn1 + {2, kWeakObjectLock}
  // txn1 + {2, kStrongObjectLock}
  // txn2 + {1, kWeakObjectLock}
  ASSERT_EQ(GrantedLocksSize(), 4);

  SyncPoint::GetInstance()->LoadDependency({
    {"ObjectLockManagerImpl::DoLockSingleEntry", "TestFailedLockRpcSemantics"}});
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();

  auto status_future = std::async(std::launch::async, [&]() {
    // txn2 + {2, kWeakObjectLock} -> would be granted
    // txn2 + {2, kStrongObjectLock} -> would end up waiting
    return LockRelation(
        kTxn2, kDatabase1, kObject2, TableLockType::SHARE,
        CoarseMonoClock::Now() + 5s);
  });
  DEBUG_ONLY_TEST_SYNC_POINT("TestFailedLockRpcSemantics");

  ASSERT_EQ(GrantedLocksSize(), 5);
  ASSERT_EQ(WaitingLocksSize(), 1);
  ASSERT_NOK(status_future.get());
  // Assert that all successfull previous locks belonging to txn2 (and txn1) still exist.
  ASSERT_EQ(GrantedLocksSize(), 4);
  ASSERT_EQ(WaitingLocksSize(), 0);

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_EQ(GrantedLocksSize(), 1);
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
}

TEST_F(TSLocalLockManagerTest, TestReleaseWaitingLocks) {
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::ACCESS_SHARE));

  SyncPoint::GetInstance()->LoadDependency(
      {{"ObjectLockManagerImpl::DoLockSingleEntry", "TestReleaseWaitingLocks"}});
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();

  auto status_future = std::async(std::launch::async, [&]() {
    // txn2 + {1, kWeakObjectLock} -> would be granted
    // txn2 + {1, kStrongObjectLock} -> would end up waiting
    return LockRelation(
        kTxn2, kDatabase1, kObject1, TableLockType::ACCESS_EXCLUSIVE, CoarseMonoClock::Now() + 5s);
  });
  DEBUG_ONLY_TEST_SYNC_POINT("TestReleaseWaitingLocks");
  ASSERT_EQ(WaitingLocksSize(), 1);
  ASSERT_TRUE(status_future.valid());
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_NOK(status_future.get());
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
}
#endif // NDEBUG

TEST_F(TSLocalLockManagerTest, TestLockAgainstDifferentDbsDontConflict) {
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::ACCESS_EXCLUSIVE));
  ASSERT_GE(GrantedLocksSize(), 1);
  ASSERT_EQ(WaitingLocksSize(), 0);

  ASSERT_OK(LockRelation(kTxn2, kDatabase2, kObject1, TableLockType::ACCESS_EXCLUSIVE));
  ASSERT_GE(GrantedLocksSize(), 2);
  ASSERT_EQ(WaitingLocksSize(), 0);

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_GE(GrantedLocksSize(), 1);
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
}

TEST_F(TSLocalLockManagerTest, TestDowngradeDespiteExclusiveLockWaiter) {
  for (auto l1 = TableLockType_MIN + 1; l1 <= TableLockType_MAX; l1++) {
    auto lock_type_1 = TableLockType(l1);
    auto entries1 = docdb::GetEntriesForLockType(lock_type_1);
    for (auto l2 = TableLockType_MIN + 1; l2 <= TableLockType_MAX; l2++) {
      auto lock_type_2 = TableLockType(l2);
      auto entries2 = docdb::GetEntriesForLockType(lock_type_2);
      const auto is_conflicting = ASSERT_RESULT(
          DocDBTableLocksConflictMatrixTest::ObjectLocksConflict(entries1, entries2));

      if (is_conflicting) {
        SyncPoint::GetInstance()->LoadDependency({
            {"ObjectLockManagerImpl::DoLockSingleEntry",
                 "TestDowngradeDespiteExclusiveLockWaiter"}});
        SyncPoint::GetInstance()->ClearTrace();
        SyncPoint::GetInstance()->EnableProcessing();

        ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, lock_type_1));
        auto status_future = std::async(std::launch::async, [&]() {
        // Queue a waiter waiting for a conflicting lock w.r.t lock_type_1.
        return LockRelation(
            kTxn2, kDatabase1, kObject1, lock_type_2, CoarseMonoClock::Now() + 60s);
        });
        DEBUG_ONLY_TEST_SYNC_POINT("TestDowngradeDespiteExclusiveLockWaiter");

        for (auto l3 = l1; l3 >= TableLockType_MIN + 1; l3--) {
          // Despite a waiter waiting on a conflicting lock, the blocker should be able to
          // downgrade its lock without being blocked.
          const auto deadline = CoarseMonoClock::Now() + 2s * kTimeMultiplier;
          const auto lock_type_3 = TableLockType(l3);
          ASSERT_OK_PREPEND(
              LockRelation(kTxn1, kDatabase1, kObject1, lock_type_3, deadline),
              Format("Couldn't acquire $0 despite already having $1 when waiter waiting on $2",
                     TableLockType_Name(lock_type_3), TableLockType_Name(lock_type_1),
                     TableLockType_Name(lock_type_2)));
        }

        ASSERT_OK(ReleaseLocksForOwner(kTxn1));
        EXPECT_OK(WaitFor([&]() {
          return status_future.wait_for(0s) == std::future_status::ready;
        }, 2s * kTimeMultiplier, "Timed out waiting for unblocker waiter to acquire lock"));
        ASSERT_OK(status_future.get());
        ASSERT_OK(ReleaseLocksForOwner(kTxn2));
      }
    }
  }
}

TEST_F(TSLocalLockManagerTest, TestSanity) {
  const auto kNumConns = 30;
  const auto kNumbObjects = 5;
  TestThreadHolder thread_holder;
  for (int i = 0; i < kNumConns; i++) {
    thread_holder.AddThreadFunctor([&, &stop = thread_holder.stop_flag()]() {
      LockStateMap state_map;
      auto owner = ObjectLockOwner{TransactionId::GenerateRandom(), 1};
      while (!stop) {
        LockStateMap prev = state_map;
        auto deadline = CoarseMonoClock::Now() + 2s;
        unsigned int seed = SeedRandom();
        auto lock_type = TableLockType((rand_r(&seed) % TableLockType_MAX) + 1);
        auto failed = false;
        while(!failed && rand_r(&seed) % 3) {
          failed = !LockRelation(
              owner, kDatabase1, rand_r(&seed) % kNumbObjects, lock_type, deadline,
              &state_map).ok();
        }
        if (failed) {
          ASSERT_OK(ReleaseLocksForSubtxn(owner, deadline));
          state_map = prev;
        }
        owner.subtxn_id++;
        auto actual_state_map = lm_->TEST_GetLockStateMapForTxn(owner.txn_id);
        for (auto& [key, state] : state_map) {
          auto it = actual_state_map.find(key);
          ASSERT_TRUE(it != actual_state_map.end());
          ASSERT_EQ(it->second, state);
          actual_state_map.erase(it);
        }
        for (auto& [_, state] : actual_state_map) {
          ASSERT_EQ(state, 0);
        }
        if (rand_r(&seed) % 3) {
          ASSERT_OK(ReleaseLocksForOwner(owner, deadline));
          state_map.clear();
          owner.subtxn_id = 1;
        }
      }
      ASSERT_OK(ReleaseLocksForOwner(owner, CoarseTimePoint::max()));
    });
  }
  thread_holder.WaitAndStop(45s);
}

#ifndef NDEBUG
TEST_F(TSLocalLockManagerTest, TestWaiterResetsStateDuringShutdown) {
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::ACCESS_SHARE));

  SyncPoint::GetInstance()->LoadDependency(
      {{"ObjectLockManagerImpl::DoLockSingleEntry", "TestWaiterResetsStateDuringShutdown"}});
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();

  auto status_future = std::async(std::launch::async, [&]() {
    return LockRelation(
        kTxn2, kDatabase1, kObject1, TableLockType::ACCESS_EXCLUSIVE, CoarseMonoClock::Now() + 10s);
  });
  DEBUG_ONLY_TEST_SYNC_POINT("TestWaiterResetsStateDuringShutdown");

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_olm_skip_scheduling_waiter_resumption) = true;
  ASSERT_OK(ReleaseLocksForOwner(kTxn1, CoarseTimePoint::max()));
  mini_server_->Shutdown();
  auto status = status_future.get();
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "Object Lock Manager shutting down");
}

// Below test asserts that waiters are resumed despite other active waiters being amidst resumption
// when they aren't conflicting with the in progress set.
// - txn1 holds ACCESS_EXCLUSIVE lock
// - txn2, txn3 & txn4 wait for EXCLUSIVE, ROW_EXCLUSIVE & ACCESS_SHARE respectively on the same key
// - txn1 finishes, releasing just txn2, the EXCLUSIVE waiter
// - txn2 acquires EXCLUSIVE lock on the same key for another subtxn, and then releases it
//   signaling the wait-queue
// - Both txn3 & txn4 are resumed from the queue, txn4 (ACCESS_SHARE) is purposefully held back from
//   acquiring the locks for asserting the signaling mechanism.
// - Now txn3 re-enters the wait-queue since it conflicts with EXCLUSIVE
// - txn2 finishes, signaling the wait-queue.
// - txn3 is now resumed despite non-zero waiters_in_resuming_state because it is non-conflicting
TEST_F(TSLocalLockManagerTest, TestWaiterResumptionStateLogic) {
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::ACCESS_EXCLUSIVE));
  google::SetVLOGLevel("object_lock_manager*", 1);

  const size_t kTotalNumWaiters = 3;
  const size_t kNumExclusiveWaiters = 1;
  const size_t kNumRowExclusiveWaiters = 1;
  const size_t kNumAccessShareWaiters = 1;
  ASSERT_EQ(kTotalNumWaiters,
            kNumExclusiveWaiters + kNumRowExclusiveWaiters + kNumAccessShareWaiters);

  std::atomic<bool> hold_waiter_being_resumed{false};
  std::atomic<uint32_t> resumed_waiters{0};
  std::vector<std::future<Status>> status_futures;
  status_futures.reserve(kTotalNumWaiters);
  std::vector<ObjectLockOwner> lock_owners;
  lock_owners.reserve(kTotalNumWaiters);
  for (size_t i = 0 ; i < kTotalNumWaiters; i++) {
    lock_owners.push_back(ObjectLockOwner{TransactionId::GenerateRandom(), 1});
  }
  auto add_waiter_fn = [&](TableLockType lock_type, size_t idx) {
    auto log_waiter = StringWaiterLogSink("added to wait-queue on");
    status_futures.push_back(std::async(std::launch::async, [&]() {
      return LockRelation(
          lock_owners[idx], kDatabase1, kObject1,
          lock_type, CoarseMonoClock::Now() + 60s);
    }));
    ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromMilliseconds(5 * kTimeMultiplier)));
  };

  yb::SyncPoint::GetInstance()->SetCallBack(
      "WaiterEntry::Resume", [&](void* arg) {
        ++resumed_waiters;
        auto txn_id = *(static_cast<TransactionId*>(arg));
        while (hold_waiter_being_resumed && txn_id == lock_owners[2].txn_id) {
          SleepFor(100ms);
          LOG(INFO) << "Waiting for hold_waiter_being_resumed to be set to false";
        }
      });
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();

  add_waiter_fn(TableLockType::EXCLUSIVE, 0);
  add_waiter_fn(TableLockType::ROW_EXCLUSIVE, 1);
  add_waiter_fn(TableLockType::ACCESS_SHARE, 2);

  ASSERT_OK(ReleaseLocksForOwner(kTxn1, CoarseTimePoint::max()));
  ASSERT_OK(WaitFor([&]() {
    return resumed_waiters >= kNumExclusiveWaiters;
  }, 5s * kTimeMultiplier, "Expected 1 waiter to be scheduled for resumption"));
  ASSERT_OK(status_futures[0].get());
  ASSERT_OK(LockRelation(
      ObjectLockOwner{lock_owners[0].txn_id, 2}, kDatabase1, kObject1,
      TableLockType::EXCLUSIVE, CoarseMonoClock::Now() + 60s));

  hold_waiter_being_resumed = true;
  {
    auto log_waiter = StringWaiterLogSink("added to wait-queue on");
    ASSERT_OK(ReleaseLocksForSubtxn(
        ObjectLockOwner{lock_owners[0].txn_id, 2}, CoarseTimePoint::max()));
    ASSERT_OK(WaitFor([&]() {
      return resumed_waiters >= kTotalNumWaiters;
    }, 5s * kTimeMultiplier, "Expected 2 more waiters to be scheduled for resumption"));
    ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(5 * kTimeMultiplier)));
  }

  auto log_waiter =
      StringWaiterLogSink("Resuming waiter despite active waiters since they don't conflict");
  const auto old_resumed_waiters_count = resumed_waiters.load();
  ASSERT_OK(ReleaseLocksForOwner(lock_owners[0], CoarseTimePoint::max()));
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(5 * kTimeMultiplier)));
  ASSERT_OK(WaitFor([&]() {
    return resumed_waiters >= old_resumed_waiters_count + 1;
  }, 5s * kTimeMultiplier, "Expected another waiter to be scheduled for resumption"));
  ASSERT_OK(WaitFor([&]() {
    return status_futures[1].wait_for(0s) == std::future_status::ready;
  }, 5s * kTimeMultiplier, "Expected ROW_EXCLUSIVE waiter to have been resumed"));

  hold_waiter_being_resumed = false;
  ASSERT_OK(status_futures[2].get());
  ASSERT_OK(status_futures[1].get());
  ASSERT_OK(ReleaseLocksForOwner(lock_owners[1], CoarseTimePoint::max()));
  ASSERT_OK(ReleaseLocksForOwner(lock_owners[2], CoarseTimePoint::max()));
}

TEST_F(TSLocalLockManagerTest, TestTimedOutResumeSignalsNextWaiter) {
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::ACCESS_EXCLUSIVE));

  const auto head_deadline = CoarseMonoClock::Now() + 8s * kTimeMultiplier;
  std::atomic<bool> head_gave_up{false};
  std::atomic<bool> next_resumed_before_head_gave_up{false};
  SyncPoint::GetInstance()->SetCallBack("WaiterEntry::Resume", [&](void* arg) {
    const auto txn_id = *static_cast<TransactionId*>(arg);
    if (txn_id == kTxn2.txn_id) {
      while (CoarseMonoClock::Now() <= head_deadline) {
        SleepFor(10ms);
      }
      head_gave_up.store(true);
      return;
    }
    if (txn_id == kTxn3.txn_id && !head_gave_up.load()) {
      next_resumed_before_head_gave_up.store(true);
    }
  });
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();
  auto disable_sync_point = ScopeExit([] {
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });

  auto head = std::async(std::launch::async, [&] {
    return LockRelation(
        kTxn2, kDatabase1, kObject1, TableLockType::ACCESS_EXCLUSIVE, head_deadline);
  });
  ASSERT_OK(WaitFor([&]() {
    return WaitingLocksSize() >= 1;
  }, 5s * kTimeMultiplier, "Waiting for the head waiter to be queued"));
  auto next = std::async(std::launch::async, [&]() {
    return LockRelation(
        kTxn3, kDatabase1, kObject1, TableLockType::ACCESS_EXCLUSIVE,
        CoarseMonoClock::Now() + 60s);
  });
  ASSERT_OK(WaitFor([&] {
    return WaitingLocksSize() >= 2;
  }, 5s * kTimeMultiplier, "Both requests should be queued behind the holder"));

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  auto head_status = head.get();
  ASSERT_NOK(head_status);
  ASSERT_STR_CONTAINS(head_status.ToString(), "Failed to acquire object locks within deadline");
  ASSERT_FALSE(next_resumed_before_head_gave_up.load())
      << "Release resumed the next waiter itself; the head deadline had already expired";

  ASSERT_OK(WaitFor([&] {
    return next.wait_for(0s) == std::future_status::ready;
  }, 5s * kTimeMultiplier, "Next waiter wasn't resumed after head waiter missed its deadline"));
  ASSERT_OK(next.get());
  ASSERT_OK(ReleaseLocksForOwner(kTxn3));
}

// A DML queued behind a DDL only because of the DDL's queued request (and not any conflicting
// holder) shouldn't slip through when the DDL request times out at Poll. The DDL's retry carries
// its original start time, re-enters the queue ahead of the DML, and is granted first.
TEST_F(TSLocalLockManagerTest, TestPollTimedOutWaiterDoesNotResumeNextWaiter) {
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::ROW_EXCLUSIVE));

  std::atomic<bool> dml_resumed{false};
  SyncPoint::GetInstance()->SetCallBack("WaiterEntry::Resume", [&](void* arg) {
    if (*static_cast<TransactionId*>(arg) == kTxn3.txn_id) {
      dml_resumed.store(true);
    }
  });
  SyncPoint::GetInstance()->ClearTrace();
  SyncPoint::GetInstance()->EnableProcessing();
  auto disable_sync_point = ScopeExit([] {
    SyncPoint::GetInstance()->DisableProcessing();
    SyncPoint::GetInstance()->ClearAllCallBacks();
  });

  const auto ddl_start_time = MonoTime::Now().ToUint64();
  auto lock_ddl = [&](CoarseTimePoint deadline) {
    return LockRelations(
        kTxn2, kDatabase1, {kObject1}, {TableLockType::SHARE}, deadline,
        /*state_map=*/nullptr, /*bg_txn=*/TransactionId::Nil(), ddl_start_time);
  };

  auto ddl = std::async(std::launch::async, [&] {
    return lock_ddl(CoarseMonoClock::Now() + 2s * kTimeMultiplier);
  });
  ASSERT_OK(WaitFor([&] {
    return WaitingLocksSize() >= 1;
  }, 5s * kTimeMultiplier, "DDL should wait on the DML holder"));
  auto dml = std::async(std::launch::async, [&] {
    return LockRelation(
        kTxn3, kDatabase1, kObject1, TableLockType::ROW_EXCLUSIVE, CoarseMonoClock::Now() + 60s);
  });
  ASSERT_OK(WaitFor([&] {
    return WaitingLocksSize() >= 2;
  }, 5s * kTimeMultiplier, "DML should queue behind the waiting DDL"));

  auto ddl_status = ddl.get();
  ASSERT_NOK(ddl_status);
  ASSERT_STR_CONTAINS(ddl_status.ToString(), "Failed to acquire object locks within deadline");
  // Give an erroneously scheduled resumption of the DML a chance to run.
  SleepFor(500ms * kTimeMultiplier);
  ASSERT_FALSE(dml_resumed.load()) << "DML resumed on the DDL's Poll timeout";
  ASSERT_EQ(dml.wait_for(0s), std::future_status::timeout);

  ddl = std::async(std::launch::async, [&] {
    return lock_ddl(CoarseMonoClock::Now() + 60s);
  });
  ASSERT_OK(WaitFor([&] {
    return WaitingLocksSize() >= 2;
  }, 5s * kTimeMultiplier, "DDL retry should re-enter the wait-queue"));
  ASSERT_FALSE(dml_resumed.load());

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_OK(ddl.get());
  SleepFor(500ms * kTimeMultiplier);
  ASSERT_FALSE(dml_resumed.load()) << "DML resumed ahead of the DDL retry";
  ASSERT_EQ(dml.wait_for(0s), std::future_status::timeout);

  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_OK(dml.get());
  ASSERT_OK(ReleaseLocksForOwner(kTxn3));
}
#endif

TEST_F(TSLocalLockManagerTest, YB_LINUX_DEBUG_ONLY_TEST(TestFastpathCrash)) {
  constexpr const char* kCrashPoints[] = {
    "ObjectLockSharedState::AddLockRequest:unfinalized",
    "ObjectLockSharedState::AddLockRequest:finalized",
  };

  ASSERT_EQ(GrantedLocksSize(), 0);
  ASSERT_EQ(WaitingLocksSize(), 0);

  auto txn1 = ASSERT_RESULT(RegisterTransaction(kTxn1.txn_id));

  for (uint32_t i = 0; i < arraysize(kCrashPoints); ++i) {
    ASSERT_OK(ForkAndRunToCrashPoint([&] {
      (void) LockRelationPgFastpath(
          kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, i,
          ObjectLockFastpathLockType::kRowShare);
    }, kCrashPoints[i]));
  }

  ASSERT_EQ(GrantedLocksSize(), 1);
  ASSERT_EQ(WaitingLocksSize(), 0);

  ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject2, TableLockType::EXCLUSIVE));
  ASSERT_EQ(GrantedLocksSize(), 3);
  ASSERT_EQ(WaitingLocksSize(), 0);
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_EQ(GrantedLocksSize(), 1);
  ASSERT_EQ(WaitingLocksSize(), 0);

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
}

TEST_F(TSLocalLockManagerTest, RedundadntLockBecomesNoOp) {
  google::SetVLOGLevel("object_lock_manager*", 4);
  for (auto l1 = TableLockType_MIN + 1; l1 <= TableLockType_MAX; l1++) {
    auto lock_type_1 = TableLockType(l1);
    for (auto l2 = TableLockType_MIN + 1; l2 <= TableLockType_MAX; l2++) {
      auto lock_type_2 = TableLockType(l2);
      bool is_inner_lock_redundant = DoesLockTypeContainLock(lock_type_1, lock_type_2);
      auto deadline = CoarseMonoClock::Now() + 60s;
      LOG(INFO) << "Checking " << TableLockType_Name(lock_type_1)
                << ", " << TableLockType_Name(lock_type_2);
      ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, lock_type_1, deadline));
      auto log_waiter = is_inner_lock_redundant
          ? RegexWaiterLogSink(".*Ignoring redundant acquire.*")
          : RegexWaiterLogSink(".*Locking key :.*with existing state:.*");
      ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, lock_type_2, deadline));
      ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(5 * kTimeMultiplier)));
      ASSERT_OK(ReleaseLocksForOwner(kTxn1));
    }
  }
}

TEST_F(TSLocalLockManagerTest, TestConflictsWithBgTxnAreIgnored) {
  google::SetVLOGLevel("object_lock_manager*", 4);
  for (auto l1 = TableLockType_MIN + 1; l1 <= TableLockType_MAX; l1++) {
    auto lock_type_1 = TableLockType(l1);
    auto entries1 = docdb::GetEntriesForLockType(lock_type_1);
    for (auto l2 = TableLockType_MIN + 1; l2 <= TableLockType_MAX; l2++) {
      auto lock_type_2 = TableLockType(l2);
      auto entries2 = docdb::GetEntriesForLockType(lock_type_2);
      const auto is_conflicting = ASSERT_RESULT(
          DocDBTableLocksConflictMatrixTest::ObjectLocksConflict(entries1, entries2));
      if (!is_conflicting) {
        continue;
      }
      ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, lock_type_1));
      ASSERT_OK(LockRelation(
          kTxn2, kDatabase1, kObject1, lock_type_2, CoarseMonoClock::Now() + 1s * kTimeMultiplier,
          nullptr, kTxn1.txn_id));
      ASSERT_OK(LockRelation(
          kTxn2, kDatabase1, kObject1, lock_type_1, CoarseMonoClock::Now() + 1s * kTimeMultiplier,
          nullptr, kTxn1.txn_id));
      ASSERT_OK(LockRelation(
          kTxn1, kDatabase1, kObject1, lock_type_2, CoarseMonoClock::Now() + 1s * kTimeMultiplier,
          nullptr, kTxn2.txn_id));

      ASSERT_OK(ReleaseLocksForOwner(kTxn1));
      ASSERT_OK(ReleaseLocksForOwner(kTxn2));
      ASSERT_EQ(GrantedLocksSize(), 0);
      ASSERT_EQ(WaitingLocksSize(), 0);
    }
  }
}

class TSLocalLockManagerBootstrappedLocksTest : public TSLocalLockManagerTest {
 public:
  void LockManagerBootstrap() override {
    DdlLockEntriesPB entries;
    auto* lock_request = entries.mutable_lock_entries()->Add();
    lock_request->set_txn_id(kTxn1.txn_id.data(), kTxn1.txn_id.size());
    lock_request->set_status_tablet(kDefaultTestStatusTabletId);
    lock_request->set_subtxn_id(kTxn1.subtxn_id);
    auto* lock = lock_request->mutable_object_locks()->Add();
    lock->set_database_oid(kDatabase1);
    lock->set_relation_oid(kObject1);
    lock->set_object_oid(kDefaultObjectId);
    lock->set_object_sub_oid(kDefaultObjectSubId);
    lock->set_lock_type(TableLockType::EXCLUSIVE);
    ASSERT_OK(lm_->BootstrapDdlObjectLocks(entries));
  }

  void TearDown() override {
    ASSERT_OK(ReleaseLocksForOwner(kTxn1));
    ASSERT_EQ(GrantedLocksSize(), 0);
    ASSERT_EQ(WaitingLocksSize(), 0);
    TSLocalLockManagerTest::TearDown();
  }
};

TEST_F(TSLocalLockManagerBootstrappedLocksTest, TestSimple) {
  ASSERT_GE(GrantedLocksSize(), 1);
  ASSERT_EQ(WaitingLocksSize(), 0);

  auto txn2 = ASSERT_RESULT(RegisterTransaction(kTxn2.txn_id));
  ASSERT_FALSE(LockRelationPgFastpath(
      kTxn2.txn_id, kTxn2.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowExclusive));
}

class TSLocalLockManagerBootstrapLeaseEpochFloorsTest : public TSLocalLockManagerTest {
 protected:
  static constexpr auto kSessionHostUuid = "origin-ts";
  static constexpr uint64_t kStaleLeaseEpoch = 3;
  static constexpr uint64_t kLeaseEpochFloor = 5;

  // Replayed entries may be from lease epochs older than the floors shipped alongside them, e.g.
  // master replaying locks whose release hasn't been acked by all tservers.
  void LockManagerBootstrap() override {
    DdlLockEntriesPB entries;
    auto* req = entries.add_lock_entries();
    kTxn1.PopulateLockRequest(req);
    req->set_status_tablet(kDefaultTestStatusTabletId);
    req->set_session_host_uuid(kSessionHostUuid);
    req->set_lease_epoch(kStaleLeaseEpoch);
    req->set_propagated_hybrid_time(MonoTime::Now().ToUint64());
    auto* lock = req->add_object_locks();
    lock->set_database_oid(kDatabase1);
    lock->set_relation_oid(kObject1);
    lock->set_object_oid(kDefaultObjectId);
    lock->set_object_sub_oid(kDefaultObjectSubId);
    lock->set_lock_type(TableLockType::ACCESS_SHARE);
    auto* floor = entries.add_lease_epoch_floors();
    floor->set_session_host_uuid(kSessionHostUuid);
    floor->set_ignore_lease_epochs_before(kLeaseEpochFloor);
    ASSERT_OK(lm_->BootstrapDdlObjectLocks(entries));
  }
};

TEST_F_EX(
    TSLocalLockManagerTest, TestFloorsAppliedAfterReplay,
    TSLocalLockManagerBootstrapLeaseEpochFloorsTest) {
  ASSERT_GE(GrantedLocksSize(), 1);

  auto make_acquire = [&](uint64_t lease_epoch) {
    AcquireObjectLockRequestPB req;
    kTxn2.PopulateLockRequest(&req);
    req.set_status_tablet(kDefaultTestStatusTabletId);
    req.set_session_host_uuid(kSessionHostUuid);
    req.set_lease_epoch(lease_epoch);
    req.set_propagated_hybrid_time(MonoTime::Now().ToUint64());
    auto* lock = req.add_object_locks();
    lock->set_database_oid(kDatabase1);
    lock->set_relation_oid(kObject1);
    lock->set_object_oid(kDefaultObjectId);
    lock->set_object_sub_oid(kDefaultObjectSubId);
    lock->set_lock_type(TableLockType::ACCESS_SHARE);
    return req;
  };

  Synchronizer rejected_sync;
  lm_->AcquireObjectLocksAsync(
      make_acquire(kLeaseEpochFloor - 1), CoarseMonoClock::Now() + 5s,
      rejected_sync.AsStdStatusCallback());
  auto rejected_status = rejected_sync.Wait();
  ASSERT_NOK(rejected_status);
  ASSERT_STR_CONTAINS(rejected_status.ToString(), "latest valid lease epoch");

  Synchronizer accepted_sync;
  lm_->AcquireObjectLocksAsync(
      make_acquire(kLeaseEpochFloor), CoarseMonoClock::Now() + 5s,
      accepted_sync.AsStdStatusCallback());
  ASSERT_OK(accepted_sync.Wait());

  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_EQ(GrantedLocksSize(), 0);
  ASSERT_EQ(WaitingLocksSize(), 0);
}

class TSLocalLockManagerLockBeforeSharedMemorySetupTest : public TSLocalLockManagerTest {
 protected:
  void BeforeSharedMemorySetup() override {
    ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::ACCESS_SHARE));
    ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::EXCLUSIVE));
    ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject2, TableLockType::ACCESS_SHARE));
    ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject2, TableLockType::EXCLUSIVE));
    ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  }
};

TEST_F_EX(TSLocalLockManager, TestLockBeforeSharedMemorySetup,
          TSLocalLockManagerLockBeforeSharedMemorySetupTest) {
  auto txn3 = ASSERT_RESULT(RegisterTransaction(kTxn3.txn_id));
  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn3.txn_id, kTxn3.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowExclusive));
  ASSERT_FALSE(LockRelationPgFastpath(
      kTxn3.txn_id, kTxn3.subtxn_id, kDatabase1, kObject2,
      ObjectLockFastpathLockType::kRowExclusive));
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn3.txn_id, kTxn3.subtxn_id, kDatabase1, kObject2,
      ObjectLockFastpathLockType::kRowExclusive));
  ASSERT_OK(ReleaseLocksForOwner(kTxn3));
}

TEST_F(TSLocalLockManagerTest, AllocateSharedStateAfterLeaseManagerShutdown) {
  auto& server = *mini_server_->server();
  server.ShutdownYSQLLeaseManager();
  auto result = server.object_lock_shared_state_manager()->AllocateShared();
  ASSERT_NOK(result);
  ASSERT_TRUE(result.status().IsShutdownInProgress()) << result.status();
}

TEST_F(TSLocalLockManagerTest, TestAcquireMetrics) {
  {
    auto txn1 = ASSERT_RESULT(RegisterTransaction(kTxn1.txn_id));
    auto txn2 = ASSERT_RESULT(RegisterTransaction(kTxn2.txn_id));

    ASSERT_TRUE(LockRelationPgFastpath(
        kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
        ObjectLockFastpathLockType::kRowExclusive));
    ASSERT_TRUE(LockRelationTServerFastpath(
        kTxn2.txn_id, kTxn2.subtxn_id, kDatabase1, kObject1,
        ObjectLockFastpathLockType::kAccessShare));
    ASSERT_TRUE(LockRelationPgFastpath(
        kTxn2.txn_id, kTxn2.subtxn_id, kDatabase1, kObject1,
        ObjectLockFastpathLockType::kRowShare));
    ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::ROW_EXCLUSIVE));
    ASSERT_OK(LockRelation(kTxn3, kDatabase1, kObject1, TableLockType::ROW_EXCLUSIVE));

    ASSERT_EQ(4, ReadCounter(METRIC_object_locking_lock_acquires));
    ASSERT_EQ(3, ReadFunctionGauge(METRIC_object_locking_fastpath_pg_acquires));
    ASSERT_EQ(1, ReadFunctionGauge(METRIC_object_locking_fastpath_tserver_acquires));

    ASSERT_OK(ReleaseLocksForOwner(kTxn3));
    ASSERT_OK(ReleaseLocksForOwner(kTxn2));
    ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  }

  // Shared states released; this should result in per-session counters being added to the
  // ObjectLockSharedStateManager counter before destruction.
  shared_mem_states_.clear();

  ASSERT_EQ(4, ReadCounter(METRIC_object_locking_lock_acquires));
  ASSERT_EQ(3, ReadFunctionGauge(METRIC_object_locking_fastpath_pg_acquires));
  ASSERT_EQ(1, ReadFunctionGauge(METRIC_object_locking_fastpath_tserver_acquires));
}

TEST_F(TSLocalLockManagerTest, TestFastpathRelease) {
  auto txn1 = ASSERT_RESULT(RegisterTransaction(kTxn1.txn_id));

  // No locks released.
  ASSERT_TRUE(ReleaseLocksPgFastpath(kTxn1.txn_id));
  ASSERT_EQ(0, ReadFunctionGauge(METRIC_object_locking_fastpath_pg_releases));
  ASSERT_EQ(0, ReadFunctionGauge(METRIC_object_locking_fastpath_tserver_releases));
  ASSERT_EQ(0, ReadCounter(METRIC_object_locking_lock_releases));

  ASSERT_TRUE(LockRelationTServerFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowExclusive));
  ASSERT_TRUE(ReleaseLocksPgFastpath(kTxn1.txn_id));
  ASSERT_EQ(1, ReadFunctionGauge(METRIC_object_locking_fastpath_pg_releases));

  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject2,
      ObjectLockFastpathLockType::kRowExclusive));
  ASSERT_TRUE(ReleaseLocksTServerFastpath(kTxn1.txn_id));
  ASSERT_EQ(1, ReadFunctionGauge(METRIC_object_locking_fastpath_tserver_releases));

  // Fastpath lock was released so this should not block.
  ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::EXCLUSIVE, /*deadline=*/{}));
  ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject2, TableLockType::EXCLUSIVE, /*deadline=*/{}));
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_EQ(1, ReadCounter(METRIC_object_locking_lock_releases));

  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowExclusive));

  // Should block, and also consume the lock.
  ASSERT_NOK(LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::EXCLUSIVE, /*deadline=*/{}));

  // Fastpath should not be blocked on the object.
  auto txn3 = ASSERT_RESULT(RegisterTransaction(kTxn3.txn_id));
  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn3.txn_id, kTxn3.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowExclusive));
  ASSERT_TRUE(ReleaseLocksPgFastpath(kTxn3.txn_id));

  // Fastpath should not be blocked for transaction with consumed lock requests.
  ASSERT_TRUE(LockRelationPgFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject2,
      ObjectLockFastpathLockType::kRowExclusive));

  // Not allowed since we have been registered into ObjectLockManager.
  ASSERT_FALSE(ReleaseLocksPgFastpath(kTxn1.txn_id));
  ASSERT_FALSE(ReleaseLocksTServerFastpath(kTxn1.txn_id));
  ASSERT_EQ(2, ReadFunctionGauge(METRIC_object_locking_fastpath_pg_releases));
  ASSERT_EQ(1, ReadFunctionGauge(METRIC_object_locking_fastpath_tserver_releases));

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_EQ(2, ReadCounter(METRIC_object_locking_lock_releases));

  // Nothing left over, this should not block.
  ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::EXCLUSIVE, /*deadline=*/{}));
  ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject2, TableLockType::EXCLUSIVE, /*deadline=*/{}));
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_EQ(3, ReadCounter(METRIC_object_locking_lock_releases));
}

TEST_F(TSLocalLockManagerTest, TestFastpathReleaseNotBlockedByUnrelatedRelease) {
  auto txn1 = ASSERT_RESULT(RegisterTransaction(kTxn1.txn_id));
  auto txn2 = ASSERT_RESULT(RegisterTransaction(kTxn2.txn_id));

  // This consumes all lock requests, but txn1 doesn't have any, so it should not be blocked.
  ASSERT_OK(LockRelation(
      {kTxn2.txn_id, 1}, kDatabase1, kObject1, TableLockType::SHARE, /*deadline=*/{}));
  ASSERT_OK(LockRelation(
      {kTxn2.txn_id, 2}, kDatabase1, kObject2, TableLockType::EXCLUSIVE, /*deadline=*/{}));

  ASSERT_TRUE(LockRelationTServerFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowShare));
  ASSERT_TRUE(ReleaseLocksPgFastpath(kTxn1.txn_id));

  ASSERT_TRUE(LockRelationTServerFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowShare));
  // Subtransaction release case. This should not consume txn1's locks and force txn1 to use lock
  // manager release.
  ASSERT_OK(ReleaseLocksForSubtxn({kTxn2.txn_id, 1}));
  ASSERT_TRUE(ReleaseLocksPgFastpath(kTxn1.txn_id));

  ASSERT_TRUE(LockRelationTServerFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowShare));
  // Release all case. This should not consume txn1's locks and force txn1 to use lock manager
  // release.
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_TRUE(ReleaseLocksPgFastpath(kTxn1.txn_id));
}

TEST_F(TSLocalLockManagerTest, TestFastpathOverflow) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_object_lock_fastpath_buffer_size) = 1;

  auto txn1 = ASSERT_RESULT(RegisterTransaction(kTxn1.txn_id));
  auto txn2 = ASSERT_RESULT(RegisterTransaction(kTxn2.txn_id));

  ASSERT_TRUE(LockRelationTServerFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowShare));
  ASSERT_TRUE(LockRelationTServerFastpath(
      kTxn2.txn_id, kTxn2.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowShare));

  // Shared memory is at capacity.
  ASSERT_FALSE(LockRelationTServerFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject2,
      ObjectLockFastpathLockType::kRowShare));
  ASSERT_FALSE(LockRelationTServerFastpath(
      kTxn2.txn_id, kTxn2.subtxn_id, kDatabase1, kObject2,
      ObjectLockFastpathLockType::kRowShare));

  ASSERT_OK(LockRelation(
      kTxn1, kDatabase1, kObject2, TableLockType::ROW_SHARE, /*deadline=*/{}));

  // Shared memory buffer should have been consumed for txn1.
  ASSERT_TRUE(LockRelationTServerFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject3,
      ObjectLockFastpathLockType::kRowShare));
  ASSERT_FALSE(LockRelationTServerFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject4,
      ObjectLockFastpathLockType::kRowShare));

  // kObject1 is already held in the lock manager, so this acquire is redundant. It should still
  // consume the buffer for txn1.
  ASSERT_OK(LockRelation(
      kTxn1, kDatabase1, kObject1, TableLockType::ROW_SHARE, /*deadline=*/{}));
  ASSERT_TRUE(LockRelationTServerFastpath(
      kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject4,
      ObjectLockFastpathLockType::kRowShare));

  // Locks were consumed for txn1, fastpath release blocked.
  ASSERT_FALSE(ReleaseLocksPgFastpath(kTxn1.txn_id));
  // Locks were not consumed for txn2, fastpath release allowed.
  ASSERT_TRUE(ReleaseLocksPgFastpath(kTxn2.txn_id));

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
}

TEST_F(TSLocalLockManagerTest, TestFastpathDeferredTransaction) {
  {
    auto [txn1, register_txn1] = ASSERT_RESULT(RegisterTransactionDeferred(kTxn1.txn_id));
    // Typical fastpath, transaction id/status tablet never checked.
    ASSERT_TRUE(LockRelationTServerFastpath(
        kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
        ObjectLockFastpathLockType::kRowShare));
    ASSERT_TRUE(ReleaseLocksPgFastpath(kTxn1.txn_id));

    ASSERT_TRUE(LockRelationTServerFastpath(
        kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject1,
        ObjectLockFastpathLockType::kAccessShare));
    register_txn1.fail();
    // Case where registration fails (e.g., because transaction was aborted, so metadata not
    // available). Fastpath is disabled if locks are consumed.
    ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::EXCLUSIVE));
    ASSERT_FALSE(LockRelationTServerFastpath(
        kTxn1.txn_id, kTxn1.subtxn_id, kDatabase1, kObject2,
        ObjectLockFastpathLockType::kRowShare));
    ASSERT_OK(ReleaseLocksForOwner(kTxn1));
    ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  }

  auto [txn2, register_txn2] = ASSERT_RESULT(RegisterTransactionDeferred(kTxn2.txn_id));
  ASSERT_TRUE(LockRelationTServerFastpath(
      kTxn2.txn_id, kTxn2.subtxn_id, kDatabase1, kObject1,
      ObjectLockFastpathLockType::kRowShare));
  // Acquire via slow path should resolve the registration.
  register_txn2.resolve();
  ASSERT_OK(LockRelation(
      kTxn2, kDatabase1, kObject2, TableLockType::ROW_SHARE, /*deadline=*/{}));

  auto [txn3, register_txn3] = ASSERT_RESULT(RegisterTransactionDeferred(kTxn3.txn_id));
  ASSERT_TRUE(LockRelationTServerFastpath(
      kTxn3.txn_id, kTxn3.subtxn_id, kDatabase1, kObject3,
      ObjectLockFastpathLockType::kAccessShare));
  // Consumption by unrelated process should wait for registration to resolve.
  std::jthread t([&register_txn3] {
    std::this_thread::sleep_for(1s);
    register_txn3.resolve();
  });
  ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject3, TableLockType::EXCLUSIVE));
  ASSERT_OK(ReleaseLocksForOwner(kTxn3));
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
}

// A release naming specific objects leaves the subtxn's other locks held, so it must keep the
// subtxn's tracked acquire deadline. Otherwise the later release-all of the subtxn finds no
// deadline and schedules no lost-message retry.
TEST_F(TSLocalLockManagerTest, NamedReleaseKeepsDeadlineForReleaseAll) {
  // No master is needed: the retries are scheduled far enough out that shutdown aborts them before
  // they use the client.
  auto client = ASSERT_RESULT(client::YBClientBuilder()
      .add_master_server_addr("127.0.0.1:1")
      .set_skip_master_leader_resolution(true)
      .Build());
  auto lock_manager = mini_server_->server()->ts_local_lock_manager();
  const auto& txn_id = kTxn1.txn_id;
  const auto subtxn_id = kTxn1.subtxn_id;
  const auto deadline = CoarseMonoClock::Now() + 1h;
  lm_->TrackDeadlineForGlobalAcquire(txn_id, subtxn_id, deadline);

  auto named_release = std::make_shared<master::ReleaseObjectLocksGlobalRequestPB>();
  auto* lock = named_release->add_object_locks();
  lock->set_database_oid(kDatabase1);
  lock->set_relation_oid(kObject1);
  lock->set_lock_type(TableLockType::NONE);
  lm_->ScheduleReleaseForLostMessages(*client, lock_manager, txn_id, subtxn_id, named_release);
  ASSERT_EQ(lm_->TEST_MaxDeadlineForTxn(txn_id, subtxn_id), deadline);

  lm_->ScheduleReleaseForLostMessages(
      *client, lock_manager, txn_id, subtxn_id,
      std::make_shared<master::ReleaseObjectLocksGlobalRequestPB>());
  ASSERT_EQ(lm_->TEST_MaxDeadlineForTxn(txn_id, subtxn_id), std::nullopt);
}


// A request that conflicts with a fence fails at once instead of waiting for it, leaves no waiter
// behind, and releases what it took earlier in its batch. Requests that do not conflict go through.
TEST_F(TSLocalLockManagerTest, FenceFailsConflictingRequestsAtOnce) {
  const auto fence = ObjectLockOwner{TransactionId::GenerateRandom(), 1};
  ASSERT_OK(LockRelationWithFenceOptions(
      fence, kObject2, TableLockType::SHARE_UPDATE_EXCLUSIVE, {.fence = true}));

  const auto start = CoarseMonoClock::Now();
  auto status = LockRelationsWithFenceOptions(
      kTxn1, {kObject1, kObject2}, TableLockType::ACCESS_EXCLUSIVE, {},
      CoarseMonoClock::Now() + 10s * kTimeMultiplier);
  ASSERT_NOK(status);
  ASSERT_LT(CoarseMonoClock::Now() - start, 2s * kTimeMultiplier);
  ASSERT_STR_CONTAINS(status.ToString(), "locked by online schema change job");
  ASSERT_EQ(WaitingLocksSize(), 0);
  // kObject1, locked first in the failed batch, was released.
  ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::ACCESS_EXCLUSIVE));
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));

  // DML does not conflict with a SHARE UPDATE EXCLUSIVE fence.
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject2, TableLockType::ROW_EXCLUSIVE));
  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_OK(ReleaseLocksForOwner(fence));

  // Released fences leave nothing behind.
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject2, TableLockType::ACCESS_EXCLUSIVE));
  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_EQ(GrantedLocksSize(), 0);
}

// Only requests that name the fence pass it.
TEST_F(TSLocalLockManagerTest, FenceCoOwnerPasses) {
  const auto fence = ObjectLockOwner{TransactionId::GenerateRandom(), 1};
  ASSERT_OK(LockRelationWithFenceOptions(
      fence, kObject1, TableLockType::EXCLUSIVE, {.fence = true}));

  ASSERT_NOK_STR_CONTAINS(
      LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::ROW_EXCLUSIVE),
      "locked by online schema change job");
  ASSERT_NOK_STR_CONTAINS(
      LockRelationWithFenceOptions(
          kTxn1, kObject1, TableLockType::ROW_EXCLUSIVE,
          {.co_owner = TransactionId::GenerateRandom()}),
      "locked by online schema change job");
  ASSERT_OK(LockRelationWithFenceOptions(
      kTxn1, kObject1, TableLockType::ROW_EXCLUSIVE, {.co_owner = fence.txn_id}));
  ASSERT_OK(LockRelationWithFenceOptions(
      kTxn2, kObject1, TableLockType::ROW_EXCLUSIVE, {.co_owner = fence.txn_id}));
  // Plain reads never conflict with an EXCLUSIVE fence.
  ASSERT_OK(LockRelation(kTxn3, kDatabase1, kObject1, TableLockType::ACCESS_SHARE));

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_OK(ReleaseLocksForOwner(kTxn3));
  ASSERT_OK(ReleaseLocksForOwner(fence));
  ASSERT_EQ(GrantedLocksSize(), 0);
}

// A request that may pass any fence (ANALYZE) passes the fence, but still conflicts with other
// holders.
TEST_F(TSLocalLockManagerTest, PassAnyFence) {
  const auto fence = ObjectLockOwner{TransactionId::GenerateRandom(), 1};
  ASSERT_OK(LockRelationWithFenceOptions(
      fence, kObject1, TableLockType::SHARE_UPDATE_EXCLUSIVE, {.fence = true}));

  ASSERT_NOK_STR_CONTAINS(
      LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::SHARE_UPDATE_EXCLUSIVE),
      "locked by online schema change job");
  ASSERT_OK(LockRelationWithFenceOptions(
      kTxn1, kObject1, TableLockType::SHARE_UPDATE_EXCLUSIVE, {.pass_any = true}));
  // A second ANALYZE waits for the first, as without a fence.
  auto status = LockRelationWithFenceOptions(
      kTxn2, kObject1, TableLockType::SHARE_UPDATE_EXCLUSIVE, {.pass_any = true},
      CoarseMonoClock::Now() + 500ms);
  ASSERT_NOK(status);
  ASSERT_STR_NOT_CONTAINS(status.ToString(), "online schema change");

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_OK(ReleaseLocksForOwner(fence));
  ASSERT_EQ(GrantedLocksSize(), 0);
}

// Passing a fence does not jump the queue: a co-owner's writer queues behind a waiting co-owner's
// ACCESS EXCLUSIVE (a job's cutover), so the cutover is not starved by a stream of writers.
TEST_F(TSLocalLockManagerTest, FenceCoOwnerQueuesBehindWaitingCoOwner) {
  const auto fence = ObjectLockOwner{TransactionId::GenerateRandom(), 1};
  ASSERT_OK(LockRelationWithFenceOptions(
      fence, kObject1, TableLockType::EXCLUSIVE, {.fence = true}));
  const FenceOptions co_owner{.co_owner = fence.txn_id};
  ASSERT_OK(LockRelationWithFenceOptions(kTxn1, kObject1, TableLockType::ROW_EXCLUSIVE, co_owner));

  auto cutover = std::async(std::launch::async, [&] {
    return LockRelationWithFenceOptions(
        kTxn2, kObject1, TableLockType::ACCESS_EXCLUSIVE, co_owner,
        CoarseMonoClock::Now() + 10s * kTimeMultiplier);
  });
  ASSERT_OK(WaitFor(
      [&] { return WaitingLocksSize() >= 1; }, 5s * kTimeMultiplier, "cutover waits"));

  ASSERT_NOK(LockRelationWithFenceOptions(
      kTxn3, kObject1, TableLockType::ROW_EXCLUSIVE, co_owner, CoarseMonoClock::Now() + 500ms));
  ASSERT_NE(cutover.wait_for(0s), std::future_status::ready);

  ASSERT_OK(ReleaseLocksForOwner(kTxn1));
  ASSERT_OK(cutover.get());

  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_OK(ReleaseLocksForOwner(kTxn3));
  ASSERT_OK(ReleaseLocksForOwner(fence));
  ASSERT_EQ(GrantedLocksSize(), 0);
  ASSERT_EQ(WaitingLocksSize(), 0);
}

// A fence request never waits: it fails on any conflicting holder and keeps nothing.
TEST_F(TSLocalLockManagerTest, FenceRequestNeverWaits) {
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject2, TableLockType::ROW_EXCLUSIVE));
  const auto fence = ObjectLockOwner{TransactionId::GenerateRandom(), 1};
  const auto start = CoarseMonoClock::Now();
  ASSERT_NOK(LockRelationsWithFenceOptions(
      fence, {kObject1, kObject2}, TableLockType::EXCLUSIVE, {.fence = true},
      CoarseMonoClock::Now() + 10s * kTimeMultiplier));
  ASSERT_LT(CoarseMonoClock::Now() - start, 2s * kTimeMultiplier);
  ASSERT_EQ(WaitingLocksSize(), 0);
  ASSERT_OK(ReleaseLocksForOwner(fence));
  ASSERT_OK(ReleaseLocksForOwner(kTxn1));

  // Nothing of the failed fence is left on kObject1.
  ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::ACCESS_EXCLUSIVE));
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_EQ(GrantedLocksSize(), 0);
}

// A fence taken with the locking transaction as its background transaction does not conflict with
// it: this is how a job's begin hands its locks over to the job's fence. Once the transaction
// releases, the fence alone holds the object.
TEST_F(TSLocalLockManagerTest, FenceTakesOverFromBackgroundTransaction) {
  ASSERT_OK(LockRelation(kTxn1, kDatabase1, kObject1, TableLockType::EXCLUSIVE));
  const auto fence = ObjectLockOwner{TransactionId::GenerateRandom(), 1};
  ASSERT_OK(LockRelationWithFenceOptions(
      fence, kObject1, TableLockType::SHARE_UPDATE_EXCLUSIVE,
      {.fence = true, .bg_txn = kTxn1.txn_id}));
  ASSERT_OK(ReleaseLocksForOwner(kTxn1));

  ASSERT_NOK_STR_CONTAINS(
      LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::ACCESS_EXCLUSIVE),
      "locked by online schema change job");
  ASSERT_OK(LockRelation(kTxn2, kDatabase1, kObject1, TableLockType::ROW_EXCLUSIVE));
  ASSERT_OK(ReleaseLocksForOwner(kTxn2));
  ASSERT_OK(ReleaseLocksForOwner(fence));
  ASSERT_EQ(GrantedLocksSize(), 0);
}

} // namespace yb::tserver
