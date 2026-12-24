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

#include <stdint.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <span>
#include <type_traits>

#include "yb/util/flags.h"

#include "yb/gutil/callback.h"
#include "yb/gutil/integral_types.h"

#include "yb/rpc/rpc.h"

#include "yb/tablet/transaction_intent_applier.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/util/delayer.h"
#include "yb/util/math_util.h"
#include "yb/util/shared_lock.h"
#include "yb/util/status_callback.h"

namespace yb {
namespace tablet {

class MinRunningNotifier {
 public:
  explicit MinRunningNotifier(TransactionIntentApplier* applier) : applier_(applier) {}

  void Satisfied() {
    satisfied_ = true;
  }

  ~MinRunningNotifier() {
    if (satisfied_ && applier_) {
      applier_->MinRunningHybridTimeSatisfied();
    }
  }
 private:
  bool satisfied_ = false;
  TransactionIntentApplier* applier_;
};

class RunningTransaction;

typedef std::shared_ptr<RunningTransaction> RunningTransactionPtr;

class RunningTransactionContext {
 public:
  RunningTransactionContext(TransactionParticipantContext* participant_context,
                            TransactionIntentApplier* applier)
      : participant_context_(*participant_context), applier_(*applier) {
  }

  virtual ~RunningTransactionContext() {}

  virtual bool RemoveUnlocked(
      const TransactionId& id, RemoveReason reason, MinRunningNotifier* min_running_notifier) = 0;

  virtual void EnqueueRemoveUnlocked(
      const TransactionId& id, const TabletId& status_tablet, RemoveReason reason,
      MinRunningNotifier* min_running_notifier, const Status& expected_deadlock_status) = 0;

  // Request ids are serial * kRequestIdRadix + shard_id, where shard_id is the shard of a running
  // request and 0 otherwise. Each serial is allocated once, so ids compare as their serials do.
  // kRequestIdRadix is also the maximum number of running request shards.
  static constexpr int64_t kRequestIdRadix = 64;

  int64_t NextRequestIdUnlocked() {
    return NextRequestId(0);
  }

  int64_t NextRequestId(int64_t shard_id) {
    return (request_serial_.fetch_add(1, std::memory_order_seq_cst) + 1) * kRequestIdRadix +
           shard_id;
  }

  // Greater than any id allocated so far, and not greater than any id allocated later.
  int64_t LastRequestId() const {
    return (request_serial_.load(std::memory_order_seq_cst) + 1) * kRequestIdRadix;
  }

  // Used tp signal the wait-queue that the transaction has been aborted.
  virtual void SignalAborted(const TransactionId& id) = 0;

  virtual const std::string& LogPrefix() const = 0;

  Delayer& delayer() {
    return delayer_;
  }

  virtual std::weak_ptr<void> RetainWeak() = 0;

  virtual bool Closing() const = 0;

  virtual Status CheckClosing() const = 0;

  virtual FastModeTransactionScope CreateFastModeTransactionScope(
      const TransactionMetadata& metadata) = 0;

 protected:
  friend class RunningTransaction;

  rpc::Rpcs rpcs_;
  TransactionParticipantContext& participant_context_;
  TransactionIntentApplier& applier_;
  // Shared by status requests and running requests, which allocate ids outside mutex_.
  std::atomic<int64_t> request_serial_{0};
  std::mutex mutex_;

  // Used only in tests.
  Delayer delayer_;
};

// Wraps a callback so it only executes while the weak_ptr target is alive.
// The locked shared_ptr is held for the callback's duration, preventing destruction mid-callback.
template <class Callback>
auto GuardedByWeak(std::weak_ptr<void> weak, Callback&& callback) {
  return [weak = std::move(weak), callback = std::forward<Callback>(callback)](auto&&... args) {
    auto guard = weak.lock();
    if (!guard) {
      return;
    }
    callback(std::forward<decltype(args)>(args)...);
  };
}

} // namespace tablet
} // namespace yb
