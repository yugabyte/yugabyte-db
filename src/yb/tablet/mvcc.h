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

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "yb/common/opid.h"

#include "yb/gutil/thread_annotations.h"

#include "yb/server/clock.h"

#include "yb/util/enums.h"
#include "yb/util/math_util.h"
#include "yb/util/priority_queue.h"
#include "yb/util/result.h"

namespace yb {

class Synchronizer;

namespace tablet {

// Allows us to keep track of how a particular value of safe time was obtained, for sanity
// checking purposes.
YB_DEFINE_ENUM(SafeTimeSource,
               (kUnknown)(kNow)(kNextInQueue)(kHybridTimeLease)(kPropagated)(kLastReplicated));

struct SafeTimeWithSource {
  HybridTime safe_time = HybridTime::kMin;
  SafeTimeSource source = SafeTimeSource::kUnknown;

  std::string ToString() const;
};

struct FixedHybridTimeLease {
  HybridTime time;
  HybridTime lease = HybridTime::kMax;

  bool empty() const {
    return lease.GetPhysicalValueMicros() >= kMaxHybridTimePhysicalMicros;
  }

  std::string ToString() const;
};

inline std::ostream& operator<<(std::ostream& out, const FixedHybridTimeLease& ht_lease) {
  return out << ht_lease.ToString();
}

// MvccManager is used to track operations.
// When new operation is initiated its time should be added using AddPending.
// When operation is replicated or aborted, MvccManager is notified using Replicated or Aborted
// methods.
// Operations could be replicated only in the same order as they were added.
// Time of newly added operation should be after time of all previously added operations.
class MvccManager {
 public:
  // `prefix` is used for logging.
  explicit MvccManager(std::string prefix, server::ClockPtr clock);
  ~MvccManager();

  // Set special RF==1 mode flag to handle safe time requests correctly in case
  // there are no heartbeats to update internal propagated_safe_time_ correctly.
  void SetLeaderOnlyMode(bool leader_only) EXCLUDES(mutex_);

  // Sets time of last replicated operation, used after bootstrap.
  void SetLastReplicated(HybridTime ht) EXCLUDES(mutex_);

  // Sets safe time that was sent to us by the leader. Should be called on followers.
  void SetPropagatedSafeTimeOnFollower(HybridTime ht) EXCLUDES(mutex_);

  // Updates the propagated_safe_time field to the current safe time. This should be called in the
  // majority-replicated watermark callback from Raft. If we have some read requests that were
  // initiated when this server was a follower and are waiting for the safe time to advance past
  // a certain point, they can also get unblocked by this update of propagated_safe_time.
  void UpdatePropagatedSafeTimeOnLeader(const FixedHybridTimeLease& ht_lease) EXCLUDES(mutex_);

  // Adds time of new tracked follower operation.
  // OpId is being passed for the ease of debugging.
  void AddFollowerPending(HybridTime ht, const OpId& op_id) EXCLUDES(mutex_);

  // Adds leader operation and returns its time.
  // OpId is being passed for the ease of debugging.
  HybridTime AddLeaderPending(const OpId& op_id) EXCLUDES(mutex_);

  // Notifies that operation with appropriate time was replicated.
  // It should be first operation in queue.
  void Replicated(HybridTime ht, const OpId& op_id) EXCLUDES(mutex_);

  // Notifies that operation with appropriate time was aborted.
  void Aborted(HybridTime ht, const OpId& op_id) EXCLUDES(mutex_);

  // Returns maximum allowed timestamp to read at. No operations that are initiated after this call
  // will receive hybrid time less than what's returned, provided that `ht_lease` is set to the
  // hybrid time leader lease expiration.
  //
  // `min_allowed` - result should be greater than or equal to `min_allowed`, otherwise it tries to
  // wait until safe hybrid time to read at reaches this value or `deadline` happens. Should be
  // less than the current hybrid time.
  //
  // `ht_lease` - result should be less than or equal to `ht_lease`, unless we have replicated
  // records past it. Should be past `min_allowed`. This is normally used to pass in the hybrid time
  // leader lease expiration, which limits the range of hybrid times that the current leader has
  // authority over, and thus imposes an upper bound on the safe time.
  //
  // Returns a TimedOut error if it cannot satisfy the provided requirements before the deadline,
  // and a ShutdownInProgress error once the tablet starts shutting down (see StartShutdown).
  Result<HybridTime> SafeTime(
      HybridTime min_allowed, CoarseTimePoint deadline, const FixedHybridTimeLease& ht_lease) const
      EXCLUDES(mutex_);

  Result<HybridTime> SafeTime(const FixedHybridTimeLease& ht_lease) const EXCLUDES(mutex_) {
    return SafeTime(HybridTime::kMin /* min_allowed */, CoarseTimePoint::max() /* deadline */,
                    ht_lease);
  }

  Result<HybridTime> SafeTimeForFollower(HybridTime min_allowed, CoarseTimePoint deadline) const
      EXCLUDES(mutex_);

  // On a leader, Raft advances the propagated safe time for each response. A leader whose peers
  // are dormant gets no responses, so SafeTimeForFollower pulls the leader's hybrid time lease from
  // the provider when the propagated safe time is below min_allowed or older than pull_interval,
  // and again every pull_interval while it waits. The provider returns nullopt unless this replica
  // leads, and takes no lock a caller of SafeTimeForFollower may hold. Set before use.
  using LeaderLeaseProvider = std::function<std::optional<FixedHybridTimeLease>()>;
  void SetLeaderLeaseProvider(LeaderLeaseProvider provider, MonoDelta pull_interval);

  // Aborts any in-flight safe time waits and makes subsequent ones fail fast with a
  // ShutdownInProgress error. Called when the tablet is shutting down so that waiters blocked until
  // safe time advances -- which no longer happens once shutdown starts -- do not hang forever.
  void StartShutdown() EXCLUDES(mutex_);

  // Returns time of last replicated operation.
  HybridTime LastReplicatedHybridTime() const EXCLUDES(mutex_);

  class MvccOpTrace;

  void TEST_DumpTrace(std::ostream* out);

 private:
  Result<HybridTime> DoGetSafeTime(HybridTime min_allowed,
                           CoarseTimePoint deadline,
                           const FixedHybridTimeLease& ht_lease,
                           std::unique_lock<std::mutex>* lock) const REQUIRES(mutex_);

  Result<HybridTime> DoSafeTimeForFollower(HybridTime min_allowed, CoarseTimePoint deadline) const
      EXCLUDES(mutex_);

  // Advances the propagated safe time with the provider's lease if it is below min_allowed or
  // stale. Returns whether the provider gave a lease, i.e. this replica leads.
  bool MaybePullLeaderSafeTime(HybridTime min_allowed) const EXCLUDES(mutex_);

  // A thread that waits for safe time to reach min_allowed. Shared ownership lets a waker signal a
  // waiter after releasing mutex_, and lets a timed-out waiter leave its entry for the next waker
  // or StartShutdown to take out.
  struct SafeTimeWaiter {
    HybridTime min_allowed;
    std::shared_ptr<Synchronizer> synchronizer;
  };

  // Puts the waiter with the lowest min_allowed on top.
  struct SafeTimeWaiterCompare {
    bool operator()(const SafeTimeWaiter& lhs, const SafeTimeWaiter& rhs) const {
      return lhs.min_allowed > rhs.min_allowed;
    }
  };

  using SafeTimeWaiters =
      PriorityQueue<SafeTimeWaiter, std::vector<SafeTimeWaiter>, SafeTimeWaiterCompare>;

  // Waits until safe_time_func() reaches min_allowed and returns the safe time it reached.
  template <class SafeTimeFunc>
  Result<SafeTimeWithSource> WaitForSafeTime(
      SafeTimeWaiters* waiters, HybridTime min_allowed, CoarseTimePoint deadline,
      const SafeTimeFunc& safe_time_func, std::unique_lock<std::mutex>* lock) const
      REQUIRES(mutex_);

  // Takes out the waiters that the current safe time could let through. The caller wakes them
  // after releasing mutex_.
  [[nodiscard]] std::vector<std::shared_ptr<Synchronizer>> ExtractReachedWaiters() const
      REQUIRES(mutex_);

  SafeTimeWithSource FollowerSafeTime() const REQUIRES(mutex_);

  const std::string& LogPrefix() const { return prefix_; }

  struct InvariantViolationLoggingHelper;
  InvariantViolationLoggingHelper InvariantViolationLogPrefix() const REQUIRES(mutex_);

  friend std::ostream& operator<<(
      std::ostream& out, const InvariantViolationLoggingHelper& helper);

  void AddPending(HybridTime ht, const OpId& op_id, bool is_follower_side) REQUIRES(mutex_);

  std::string prefix_;
  server::ClockPtr clock_;
  mutable std::mutex mutex_;

  // Waiters in DoGetSafeTime and in SafeTimeForFollower.
  mutable SafeTimeWaiters safe_time_waiters_ GUARDED_BY(mutex_);
  mutable SafeTimeWaiters follower_safe_time_waiters_ GUARDED_BY(mutex_);

  struct QueueItem {
    HybridTime hybrid_time;
    OpId op_id;

    std::string ToString() const;
    bool Eq(const QueueItem& rhs) const;

    friend bool operator==(const QueueItem& lhs, const QueueItem& rhs) {
      return lhs.Eq(rhs);
    }

    friend bool operator<(const QueueItem& lhs, const QueueItem& rhs) {
      return lhs.hybrid_time < rhs.hybrid_time ||
             (lhs.hybrid_time == rhs.hybrid_time && lhs.op_id < rhs.op_id);
    }

    friend bool operator>(const QueueItem& lhs, const QueueItem& rhs) {
      return rhs < lhs;
    }

    friend std::ostream& operator<<(std::ostream& out, const QueueItem& item) {
      return out << item.ToString();
    }
  };
  // An ordered queue of times of tracked operations.
  std::deque<QueueItem> queue_;

  HybridTime last_replicated_ = HybridTime::kMin;

  // If we are a follower, this is the latest safe time sent by the leader to us. If we are the
  // leader, this is a safe time that gets updated every time the majority-replicated watermarks
  // change.
  mutable HybridTime propagated_safe_time_ = HybridTime::kMin;

  LeaderLeaseProvider leader_lease_provider_;
  MonoDelta leader_lease_pull_interval_;
  // Special flag for RF==1 mode when propagated_safe_time_ can be not up-to-date.
  bool leader_only_mode_ = false;

  // Set once the tablet starts shutting down. Safe time waits check it and bail out with invalid
  // hybrid time instead of blocking forever, since safe time no longer advances after shutdown.
  bool closing_ = false;

  mutable SafeTimeWithSource max_safe_time_returned_with_lease_;
  mutable SafeTimeWithSource max_safe_time_returned_without_lease_;
  mutable SafeTimeWithSource max_safe_time_returned_for_follower_ { HybridTime::kMin };

  std::unique_ptr<MvccOpTrace> op_trace_ GUARDED_BY(mutex_);
};

}  // namespace tablet
}  // namespace yb
