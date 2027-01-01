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

#include "yb/master/state_with_tablets.h"

#include "yb/util/enums.h"
#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/result.h"
#include "yb/util/status_format.h"

DEFINE_test_flag(bool, mark_snapshot_as_failed, false,
    "Whether we should mark snapshots as FAILED instead of their normal terminal state.");

namespace yb::master {

namespace {

const std::initializer_list<std::pair<SysSnapshotEntryPB::State, SysSnapshotEntryPB::State>>
    kStateTransitions = {
  { SysSnapshotEntryPB::CREATING, SysSnapshotEntryPB::COMPLETE },
  { SysSnapshotEntryPB::DELETING, SysSnapshotEntryPB::DELETED },
  { SysSnapshotEntryPB::RESTORING, SysSnapshotEntryPB::RESTORED },
};

SysSnapshotEntryPB::State InitialStateToTerminalState(SysSnapshotEntryPB::State state) {
  for (const auto& initial_and_terminal_states : kStateTransitions) {
    if (state == initial_and_terminal_states.first) {
      if (PREDICT_FALSE(FLAGS_TEST_mark_snapshot_as_failed)) {
        LOG(INFO) << "TEST: Mark " << SysSnapshotEntryPB::State_Name(state)
                  << " snapshot as FAILED";
        return SysSnapshotEntryPB::FAILED;
      }
      return initial_and_terminal_states.second;
    }
  }

  FATAL_INVALID_PB_ENUM_VALUE(SysSnapshotEntryPB::State, state);
}

} // namespace

StateWithTablets::StateWithTablets(
    SnapshotCoordinatorContext* context, SysSnapshotEntryPB::State initial_state,
    std::string log_prefix)
    : initial_state_(initial_state), context_(*context), log_prefix_(std::move(log_prefix)) {
}

Result<SysSnapshotEntryPB::State> StateWithTablets::AggregatedState() const {
  if (tablets_.empty()) {
    return InitialStateToTerminalState(initial_state_);
  }
  if (NumTabletsInState(SysSnapshotEntryPB::FAILED) > 0) {
    return SysSnapshotEntryPB::FAILED;
  }
  std::optional<SysSnapshotEntryPB::State> terminal_state;
  for (size_t idx = 0; idx < num_tablets_in_state_.size(); ++idx) {
    if (num_tablets_in_state_[idx] == 0) {
      continue;
    }
    const auto state = static_cast<SysSnapshotEntryPB::State>(idx);
    if (state == initial_state_) {
      continue;
    }
    if (!terminal_state) {
      terminal_state = state;
    } else {
      // Should not happen.
      return STATUS_FORMAT(
          IllegalState, "Tablets in different terminal states: $0 and $1",
          SysSnapshotEntryPB::State_Name(*terminal_state),
          SysSnapshotEntryPB::State_Name(state));
    }
  }
  const auto result =
      NumTabletsInState(initial_state_) > 0 || !terminal_state ? initial_state_ : *terminal_state;
  VLOG_WITH_PREFIX_AND_FUNC(4)
      << "Tablets: " << AsString(tablets_) << ", result: "
      << SysSnapshotEntryPB::State_Name(result);
  return result;
}

Status StateWithTablets::AnyFailure() const {
  if (NumTabletsInState(SysSnapshotEntryPB::FAILED) == 0) {
    return Status::OK();
  }
  for (const auto& tablet : tablets_) {
    if (tablet.state == SysSnapshotEntryPB::FAILED) {
      return tablet.last_error;
    }
  }
  return Status::OK();
}

bool StateWithTablets::AllTabletsDone() const {
  return NumTabletsInState(initial_state_) == 0 && num_aborted_running_tablets_ == 0;
}

bool StateWithTablets::PassedSinceCompletion(const MonoDelta& duration) const {
  if (!AllTabletsDone()) {
    return false;
  }

  if (complete_at_ == CoarseTimePoint()) {
    YB_LOG_EVERY_N_SECS(DFATAL, 30)
        << LogPrefix() << "All tablets done but complete done was not set";
    return false;
  }

  return CoarseMonoClock::Now() > complete_at_ + duration;
}

std::vector<TabletId> StateWithTablets::TabletIdsInState(SysSnapshotEntryPB::State state) const {
  std::vector<TabletId> result;
  result.reserve(tablets_.size());
  for (const auto& tablet : tablets_) {
    if (tablet.state == state) {
      result.push_back(tablet.id);
    }
  }
  return result;
}

std::vector<TabletId> StateWithTablets::TabletIdsInStateOrDispatched(
    SysSnapshotEntryPB::State state) const {
  std::vector<TabletId> result;
  result.reserve(tablets_.size());
  for (const auto& tablet : tablets_) {
    if (tablet.state == state || tablet.dispatched) {
      result.push_back(tablet.id);
    }
  }
  return result;
}


bool StateWithTablets::Done(const TabletId& tablet_id, int64_t task_serial_no, Status status) {
  VLOG_WITH_PREFIX_AND_FUNC(4) << tablet_id << ", " << status;

  auto it = tablets_.find(tablet_id);
  if (it == tablets_.end()) {
    LOG_WITH_PREFIX(DFATAL)
        << "Finished " << InitialStateName() <<  " at unknown tablet "
        << tablet_id << ": " << status;
    return false;
  }

  if (it->running_task_serial_no != task_serial_no) {
    LOG_WITH_PREFIX(INFO)
        << "Finished " << InitialStateName() <<  " at " << tablet_id
        << " that has different running serial " << it->running_task_serial_no << " vs "
        << task_serial_no << " state: " << SysSnapshotEntryPB::State_Name(it->state) << ": "
        << status;
    return false;
  }

  tablets_.modify(it, [](TabletData& data) { data.running_task_serial_no = 0; });

  if (it->aborted) {
    LOG_WITH_PREFIX(INFO) << Format("Tablet $0 was aborted before task finished.", tablet_id);
    DecrementAbortedRunningTablets(tablet_id);
    CheckCompleteness();
    return true;
  }

  const auto state = it->state;
  if (state != initial_state_) {
    LOG_WITH_PREFIX(DFATAL)
        << "Finished " << InitialStateName() << " at tablet " << tablet_id << " in a wrong state "
        << state << ": " << status;
    return false;
  }

  const size_t num_running = NumTabletsInState(initial_state_);
  status = CheckDoneStatus(status);
  if (status.ok()) {
    TransitionTabletState(it, InitialStateToTerminalState(initial_state_));
    CheckCompleteness();
    if (AllTabletsDone()) {
      LOG_WITH_PREFIX(INFO) << "Finished " << InitialStateName() << " at " << tablet_id
                            << ", all " << tablets_.size() << " tablets done";
    } else {
      VLOG_WITH_PREFIX(1) << "Finished " << InitialStateName() << " at " << tablet_id << ", "
                          << num_running << " was running";
    }
  } else {
    auto full_status = status.CloneAndPrepend(
        Format("Failed to $0 snapshot at $1", InitialStateName(), tablet_id));
    auto maybe_terminal_state = GetTerminalStateForStatus(status);
    tablets_.modify(it, [&full_status](TabletData& data) {
      data.last_error = full_status;
    });

    LOG_WITH_PREFIX(WARNING) << Format(
        "$0, terminal: $1, $2 was running", full_status, maybe_terminal_state.has_value(),
        num_running);
    if (!maybe_terminal_state) {
      return true;
    }
    TransitionTabletState(it, *maybe_terminal_state);
    CheckCompleteness();
  }
  return true;
}

bool StateWithTablets::AllInState(SysSnapshotEntryPB::State state) const {
  return NumTabletsInState(state) == tablets_.size();
}

bool StateWithTablets::HasInState(SysSnapshotEntryPB::State state) const {
  return NumTabletsInState(state) > 0;
}

void StateWithTablets::SetInitialTabletsState(SysSnapshotEntryPB::State state) {
  // Release in-flight serials and subclass throttler slots before clearing them; late Done()
  // callbacks for superseded operations are ignored on serial mismatch and will not release slots.
  ResetRunning();
  initial_state_ = state;
  for (auto it = tablets_.begin(); it != tablets_.end(); ++it) {
    tablets_.modify(it, [state](TabletData& data) {
      data.state = state;
      data.aborted = false;
      data.dispatched = false;
    });
  }
  num_tablets_in_state_.fill(0);
  num_aborted_running_tablets_ = 0;
  IncrementStateCount(state, tablets_.size());
}

const std::string& StateWithTablets::InitialStateName() const {
  return SysSnapshotEntryPB::State_Name(initial_state_);
}

size_t StateWithTablets::NumTabletsInState(SysSnapshotEntryPB::State state) const {
  const auto idx = static_cast<size_t>(state);
  if (idx >= num_tablets_in_state_.size()) {
    LOG_WITH_PREFIX(DFATAL) << "Invalid tablet snapshot state: " << state;
    return 0;
  }
  return num_tablets_in_state_[idx];
}

void StateWithTablets::IncrementStateCount(SysSnapshotEntryPB::State state, size_t count) {
  const auto idx = static_cast<size_t>(state);
  if (idx >= num_tablets_in_state_.size()) {
    LOG_WITH_PREFIX(DFATAL) << "Invalid tablet snapshot state: " << state;
    return;
  }
  num_tablets_in_state_[idx] += count;
}

void StateWithTablets::DecrementStateCount(SysSnapshotEntryPB::State state) {
  const auto idx = static_cast<size_t>(state);
  if (idx >= num_tablets_in_state_.size()) {
    LOG_WITH_PREFIX(DFATAL) << "Invalid tablet snapshot state: " << state;
    return;
  }
  if (num_tablets_in_state_[idx] == 0) {
    LOG_WITH_PREFIX(DFATAL)
        << "State count underflow for " << SysSnapshotEntryPB::State_Name(state);
    return;
  }
  --num_tablets_in_state_[idx];
}

void StateWithTablets::DecrementAbortedRunningTablets(const TabletId& tablet_id) {
  if (num_aborted_running_tablets_ == 0) {
    LOG_WITH_PREFIX(DFATAL) << "Aborted running tablets count underflow at " << tablet_id;
    return;
  }
  --num_aborted_running_tablets_;
}

void StateWithTablets::TransitionTabletState(
    Tablets::iterator it, SysSnapshotEntryPB::State new_state) {
  const auto old_state = it->state;
  if (old_state == new_state) {
    return;
  }
  tablets_.modify(it, [new_state](TabletData& data) {
    data.state = new_state;
  });
  DecrementStateCount(old_state);
  IncrementStateCount(new_state);
}

void StateWithTablets::CheckCompleteness() {
  if (AllTabletsDone()) {
    complete_at_ = CoarseMonoClock::Now();
  }
}

void StateWithTablets::RemoveTablets(const std::vector<std::string>& tablet_ids) {
  const bool was_done = AllTabletsDone();
  for (const auto& id : tablet_ids) {
    auto it = tablets_.find(id);
    if (it != tablets_.end()) {
      if (it->aborted && it->running_task_serial_no != 0) {
        DecrementAbortedRunningTablets(id);
      }
      DecrementStateCount(it->state);
      tablets_.erase(it);
    }
  }
  if (!was_done) {
    CheckCompleteness();
  }
}

const std::string& StateWithTablets::LogPrefix() const {
  return log_prefix_;
}

size_t StateWithTablets::ResetRunning() {
  if (tablets_.empty()) {
    return 0;
  }
  const bool was_done = AllTabletsDone();
  size_t result = 0;
  auto& index = tablets_.get<RunningTag>();
  for (;;) {
    auto last = --index.end();
    if (!last->running_task_serial_no) {
      break;
    }
    if (last->aborted) {
      DecrementAbortedRunningTablets(last->id);
    }
    index.modify(last, [](auto& tablet) {
      tablet.running_task_serial_no = 0;
    });
    ++result;
  }
  if (!was_done) {
    CheckCompleteness();
  }
  return result;
}

int64_t StateWithTablets::NextTaskSerialNo() {
  static std::atomic<int64_t> task_serial_no_counter_{0};
  return ++task_serial_no_counter_;
}

} // namespace yb::master
