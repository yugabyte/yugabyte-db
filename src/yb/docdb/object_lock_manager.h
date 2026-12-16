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

#include <unordered_map>
#include <vector>

#include "yb/docdb/docdb_fwd.h"
#include "yb/docdb/lock_util.h"
#include "yb/docdb/object_lock_shared_fwd.h"

#include "yb/server/server_fwd.h"

#include "yb/util/metrics.h"
#include "yb/util/status_callback.h"

namespace yb {

class ThreadPool;

namespace docdb {

struct LockData {
  DetermineKeysToLockResult<ObjectLockManager> key_to_lock;
  CoarseTimePoint deadline;
  ObjectLockOwner object_lock_owner;
  TabletId status_tablet;
  MonoTime start_time;
  TransactionId background_transaction_id = TransactionId::Nil();
  // The owner is a fence: a long-lived owner, such as an online schema change job, that is not a
  // transaction. Its locks are fence locks, which a conflicting request fails against at once
  // instead of waiting, unless it may pass the fence (below). A fence request never waits either:
  // it fails if it conflicts with any holder.
  bool fence = false;
  // The request may pass the fence of this owner: the fence's locks on a key count as the
  // request's own, as with background_transaction_id.
  TransactionId fence_co_owner = TransactionId::Nil();
  // The request may pass any fence. For statements that read the table and change no schema, such
  // as ANALYZE.
  bool pass_any_fence = false;
  // Callers may treat the request as finished once this is invoked, e.g. TSLocalLockManager leaves
  // its in-progress scope, after which Shutdown() can proceed. So after invoking it, including
  // inline from Lock(), nothing in the lock manager may be accessed other than state that
  // Shutdown() waits for.
  StdStatusCallback callback;

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(
        key_to_lock, deadline, object_lock_owner, status_tablet, start_time,
        background_transaction_id, fence, fence_co_owner, pass_any_fence);
  }
};

// Helper struct used for keying table/object locks of a transaction.
struct TrackedLockEntryKey {
  TrackedLockEntryKey(const ObjectLockOwner& object_lock_owner_, ObjectLockPrefix object_id_)
      : object_lock_owner(object_lock_owner_), object_id(object_id_) {}

  const ObjectLockOwner object_lock_owner;
  const ObjectLockPrefix object_id;

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(object_lock_owner, object_id);
  }

  bool operator==(const TrackedLockEntryKey& other) const = default;
};

class ObjectLockManagerImpl;

// This class manages locks on keys of type ObjectLockPrefix. On each key, the possibilities arise
// from a combination of kWeak/kStrong Read/Write intent types.
//
// Currently, this class is only being used for object/table level locks codepath. Each tablet
// server maintains an instance of the ObjectLockManager.
class ObjectLockManager {
 public:
  ObjectLockManager(
      ThreadPool* thread_pool, server::RpcServerBase& server, const MetricEntityPtr& metric_entity,
      ObjectLockSharedStateManager* shared_manager = nullptr);
  ~ObjectLockManager();

  // Attempt to lock a batch of keys and track the lock against data.object_lock_owner key. The
  // callback is executed with failure if the locks aren't able to be acquired within the deadline.
  void Lock(LockData&& data);

  // Release all locks held against the given object_lock_owner.
  TxnBlockedTableLockRequests Unlock(const ObjectLockOwner& object_lock_owner);

  // Unlock specific objects for the given owner, used for session object locks.
  void UnlockObjectsForSession(
      const TransactionId& txn, DetermineKeysToLockResult<ObjectLockManager>&& key_to_unlock);

  // Snapshot conflicting transactions for the given lock keys and register callbacks on each to
  // be notified when they release all locks. The callback fires once all conflicting transactions
  // have completed their unlock.
  //
  // Note: WaitForLockers is generally invoked at the start of a phase/txn when either no object
  // locks are held or session object locks alone are held.
  void WaitForConflictingLockers(
      const DetermineKeysToLockResult<ObjectLockManager>& keys_to_check,
      StdStatusCallback callback,
      CoarseTimePoint deadline,
      const TransactionId& background_txn_id,
      const TabletId& background_txn_status_tablet);

  void Poll();

  void Start(docdb::LocalWaitingTxnRegistry* waiting_txn_registry);
  void EnableSharedLockState();

  void Shutdown();

  void DumpStatusHtml(std::ostream& out);

  void ConsumePendingSharedLockRequests();

  // Collects, for each waiting object lock owner (transaction/subtransaction), the set of
  // transactions currently blocking it. Used to populate pg_locks.ybdetails.blocked_by for
  // object/table locks.
  void PopulateObjectLockWaiterBlockers(
      std::unordered_map<ObjectLockOwner, std::vector<TransactionId>>& blockers_by_owner);

  void UpdateStatusTablet(TransactionId txn_id, const TabletId& status_tablet);

  size_t TEST_GrantedLocksSize();
  size_t TEST_WaitingLocksSize();
  std::unordered_map<ObjectLockPrefix, LockState> TEST_GetLockStateMapForTxn(
      TransactionId txn) const;
  TabletId TEST_GetStatusTabletForTxn(TransactionId txn) const;

 private:
  std::unique_ptr<ObjectLockManagerImpl> impl_;
};

}  // namespace docdb
}  // namespace yb
