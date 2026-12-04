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

#include "yb/tablet/cleanup_aborts_task.h"

#include "yb/rpc/scheduler.h"

#include "yb/tablet/transaction_intent_applier.h"
#include "yb/tablet/transaction_participant.h"
#include "yb/tablet/transaction_participant_context.h"

#include "yb/util/callsite_profiling.h"
#include "yb/util/logging.h"
#include "yb/util/operation_counter.h"
#include "yb/util/result.h"
#include "yb/util/status_log.h"

using namespace std::literals;

DECLARE_uint64(aborted_intent_cleanup_ms);

namespace yb::tablet {

namespace {

const MonoDelta kMaxTotalSleep = 10s;
const auto kSafeTimeRetryDelay = 100ms;

} // namespace

CleanupAbortsTask::CleanupAbortsTask(TransactionIntentApplier* applier,
                                     TransactionIdSet&& transactions_to_cleanup,
                                     TransactionParticipantContext* participant_context,
                                     TransactionStatusManager* status_manager,
                                     RWOperationCounter* pending_op_counter,
                                     const std::string& log_prefix)
    : applier_(applier), transactions_to_cleanup_(std::move(transactions_to_cleanup)),
      participant_context_(*participant_context),
      status_manager_(*status_manager),
      pending_op_counter_(pending_op_counter),
      log_prefix_(log_prefix) {}

void CleanupAbortsTask::Prepare(std::shared_ptr<CleanupAbortsTask> cleanup_task) {
  retain_self_ = std::move(cleanup_task);
}

void CleanupAbortsTask::Run() {
  if (!wait_safe_time_) {
    VLOG_WITH_PREFIX(1) << "CleanupAbortsTask: starting";
    initial_number_of_transactions_ = transactions_to_cleanup_.size();

    FilterTransactions();

    if (transactions_to_cleanup_.empty()) {
      LOG_WITH_PREFIX(INFO)
          << "Nothing to cleanup of " << initial_number_of_transactions_ << " transactions";
      return;
    }

    // RequestStatusAt updated the local clock, so wait for safe time to reach it.
    wait_safe_time_ = participant_context_.Now();
    wait_safe_time_deadline_ = CoarseMonoClock::now() + kMaxTotalSleep;
    VLOG_WITH_PREFIX(1) << "CleanupAbortsTask waiting for applier safe time to reach "
                        << wait_safe_time_;
  }

  // Do not wait on the strand: the safe time could wait for the tasks queued after this one, e.g.
  // ApplyIntentsTask while TransactionParticipant::WaitForPendingApplies waits for it.
  auto now = CoarseMonoClock::now();
  auto safetime = applier_->ApplierSafeTime(wait_safe_time_, now);
  if (!safetime) {
    if (now < wait_safe_time_deadline_) {
      retry_ = true;
      return;
    }
    LOG_WITH_PREFIX(WARNING) << "Tablet application did not catch up in " << kMaxTotalSleep;
    return;
  }
  VLOG_WITH_PREFIX(1) << "CleanupAbortsTask: applier safe time reached " << safetime
                      << " (was waiting for " << wait_safe_time_ << ")";

  std::erase_if(transactions_to_cleanup_, [this](const TransactionId& id) {
    // Untracked transactions stay eligible. Checking here first also keeps the status tablet
    // lookup below from counting them as not found a second time.
    const auto local_state = status_manager_.LocalTxnData(id);
    if (!local_state) {
      return false;
    }
    if (local_state->commit_ht.is_valid()) {
      return true;
    }
    // The abort may have come from the old coordinator. After safe time catches up,
    // a peer that applied the promotion can still be tracking the live transaction.
    const auto status_tablet = status_manager_.FindStatusTablet(id);
    if (!status_tablet.ok()) {
      YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 60)
          << "Skipping intent cleanup for " << id << ": " << status_tablet.status();
      return true;
    }
    return status_tablet->has_value();
  });
  if (transactions_to_cleanup_.empty()) {
    return;
  }

  RemoveIntentsData data;
  auto status = participant_context_.GetLastReplicatedDataLockFree(&data);
  if (!status.ok()) {
    LOG_WITH_PREFIX(INFO) << "Failed to get last replicated data: " << status;
    return;
  }
  status = applier_->RemoveIntents(data, RemoveReason::kCleanupAborts, transactions_to_cleanup_);
  WARN_NOT_OK(status, "RemoveIntents for transaction cleanup in compaction failed.");
  // Despite the task name CleanupAbortsTask, these are not necessarily aborts.  FilterTransactions
  // kept transactions the coordinator reported as ABORTED, or that this participant no longer
  // tracks in memory (a local NOT_FOUND).  Neither confirms an abort: the coordinator reports
  // ABORTED for any transaction it has forgotten, and a transaction missing from memory has an
  // unknown outcome -- either may in fact have committed.  So this is a count of *cleanable*
  // transactions.
  if (status.ok()) {
    LOG_WITH_PREFIX(INFO) << "Number of transactions cleaned up: "
                          << transactions_to_cleanup_.size() << " of "
                          << initial_number_of_transactions_ << " candidates passed to this task";
  }
}

void CleanupAbortsTask::Done(const Status& status) {
  if (std::exchange(retry_, false) && status.ok()) {
    // Keeps the tablet, and so participant_context_, from shutting down until the task is enqueued.
    auto operation = std::make_shared<ScopedRWOperation>(pending_op_counter_);
    if (operation->ok()) {
      participant_context_.scheduler().Schedule(
          [self = retain_self_, operation](const Status& schedule_status) {
        if (schedule_status.ok()) {
          self->participant_context_.StrandEnqueue(self.get());
        } else {
          self->Done(schedule_status);
        }
      }, kSafeTimeRetryDelay);
      return;
    }
  }
  transactions_to_cleanup_.clear();
  retain_self_ = nullptr;
}

CleanupAbortsTask::~CleanupAbortsTask() {
  LOG_WITH_PREFIX(INFO) << "Cleanup Aborts Task finished.";
}

const std::string& CleanupAbortsTask::LogPrefix() {
  return log_prefix_;
}

void CleanupAbortsTask::FilterTransactions() {
  size_t left_wait = transactions_to_cleanup_.size();
  std::unique_lock<std::mutex> lock(mutex_);

  auto now = participant_context_.Now();
  auto tid = std::this_thread::get_id();

  for (const TransactionId& transaction_id : transactions_to_cleanup_) {
    VLOG_WITH_PREFIX(1) << "Checking if transaction needs to be cleaned up: " << transaction_id;

    // If transaction is committed, no action required
    auto commit_time = status_manager_.LocalCommitTime(transaction_id);
    if (commit_time.is_valid()) {
      auto warning_time = commit_time.AddMilliseconds(FLAGS_aborted_intent_cleanup_ms);
      if (now >= warning_time) {
        LOG_WITH_PREFIX(WARNING)
            << "Transaction Id: " << transaction_id << " committed too long ago.";
      }
      VLOG_WITH_PREFIX(2) << "Transaction committed, should not cleanup: " << transaction_id;
      erased_transactions_.push_back(transaction_id);
      --left_wait;
      continue;
    }

    static const std::string kRequestReason = "cleanup"s;
    // Get transaction status
    StatusRequest request = {
        .id = &transaction_id,
        .read_ht = now,
        .global_limit_ht = now,
        .serial_no = 0,  // serial no. Could use 0 here, because read_ht == global_limit_ht.
        // So we cannot accept status with time >= read_ht and < global_limit_ht.
        .reason = &kRequestReason,
        .flags = TransactionLoadFlags{},
        .callback = [transaction_id, this, &left_wait,
                     tid](Result<TransactionStatusResult> result) {
          std::unique_lock<std::mutex> lock(mutex_, std::defer_lock);
          if (tid != std::this_thread::get_id()) {
            lock.lock();
          }
          // Best effort
          // Status of abort will result in cleanup of intents
          if ((result.ok() && result->status == TransactionStatus::ABORTED) ||
              (!result.ok() && result.status().IsNotFound())) {
            VLOG_WITH_PREFIX(3) << "Transaction being cleaned " << transaction_id << ".";
          } else {
            this->erased_transactions_.push_back(transaction_id);
            VLOG_WITH_PREFIX(2) << "Not cleaning up transaction (status not ABORTED, or status "
                                << "unavailable): " << transaction_id << ", " << result;
          }
          if (--left_wait == 0) {
            YB_PROFILE(cond_.notify_one());
          }
        }};
    status_manager_.RequestStatusAt(request);
  }

  cond_.wait(lock, [&left_wait] { return left_wait == 0; });

  for (const auto& transaction_id : erased_transactions_) {
    transactions_to_cleanup_.erase(transaction_id);
  }
}

} // namespace yb::tablet
