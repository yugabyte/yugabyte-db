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

#include <array>

#include <boost/iterator/transform_iterator.hpp>
#include <boost/multi_index/composite_key.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/multi_index_container.hpp>
#include <boost/range/iterator_range_core.hpp>
#include <boost/tuple/tuple.hpp>
#include "yb/util/logging.h"

#include "yb/gutil/casts.h"

#include "yb/master/master_fwd.h"
#include "yb/master/catalog_entity_info.pb.h"

#include "yb/util/monotime.h"
#include "yb/util/status.h"
#include "yb/util/tostring.h"

namespace yb::master {

YB_STRONGLY_TYPED_BOOL(ForClient);

class StateWithTablets {
 public:
  enum class PrepareResult {
    kScheduled,
    kSkip,
    kStop,
  };

  StateWithTablets(
      SnapshotCoordinatorContext* context, SysSnapshotEntryPB::State initial_state,
      std::string log_prefix);

  virtual ~StateWithTablets() = default;

  StateWithTablets(const StateWithTablets&) = delete;
  void operator=(const StateWithTablets&) = delete;

  SnapshotCoordinatorContext& context() const {
    return context_;
  }

  SysSnapshotEntryPB::State initial_state() const {
    return initial_state_;
  }

  // If any of tablets failed returns this failure.
  // Otherwise if any of tablets is in initial state returns initial state.
  // Otherwise all tablets should be in the same state, which is returned.
  Result<SysSnapshotEntryPB::State> AggregatedState() const;

  Status AnyFailure() const;
  bool AllTabletsDone() const;
  bool PassedSinceCompletion(const MonoDelta& duration) const;
  std::vector<TabletId> TabletIdsInState(SysSnapshotEntryPB::State state) const;
  std::vector<TabletId> TabletIdsInStateOrDispatched(SysSnapshotEntryPB::State state) const;

  // Returns true if the tablet is in a terminal state now.
  bool Done(const TabletId& tablet_id, int64_t serial, Status status);
  bool AllInState(SysSnapshotEntryPB::State state) const;
  bool HasInState(SysSnapshotEntryPB::State state) const;
  void SetInitialTabletsState(SysSnapshotEntryPB::State state);

  // Initialize tablet states from serialized data.
  template<class Tablets>
  void InitTablets(const Tablets& tablets) {
    tablets_.clear();
    num_tablets_in_state_.fill(0);
    num_aborted_running_tablets_ = 0;
    for (const auto& tablet : tablets) {
      if (tablets_.emplace(tablet.id(), tablet.state()).second) {
        IncrementStateCount(tablet.state());
      }
    }
    CheckCompleteness();
  }

  template <class TabletIds>
  void InitTabletIds(const TabletIds& tablet_ids, SysSnapshotEntryPB::State state) {
    tablets_.clear();
    num_tablets_in_state_.fill(0);
    num_aborted_running_tablets_ = 0;
    for (const auto& id : tablet_ids) {
      tablets_.emplace(id, state);
    }
    IncrementStateCount(state, tablets_.size());
    CheckCompleteness();
  }

  // Initialize tablet states using tablet ids, i.e. put all tablets in initial state.
  template <class TabletIds>
  void InitTabletIds(const TabletIds& tablet_ids) {
    InitTabletIds(tablet_ids, initial_state_);
  }

  template <class PB>
  void TabletsToPB(google::protobuf::RepeatedPtrField<PB>* out) const {
    out->Reserve(narrow_cast<int>(tablets_.size()));
    for (const auto& tablet : tablets_) {
      auto* tablet_state = out->Add();
      tablet_state->set_id(tablet.id);
      tablet_state->set_state(tablet.state);
    }
  }

  // Invokes callback for non-running operations that are still in the initial state.
  // Marks each tablet running on kScheduled, advances on kSkip, and stops the batch on kStop.
  template <class Functor>
  void DoPrepareOperations(const Functor& functor) {
    if (NumTabletsInState(initial_state_) == 0) {
      return;
    }
    auto& running_index = tablets_.get<RunningTag>();
    VLOG_WITH_PREFIX_AND_FUNC(4) << "tablets: " << AsString(running_index);
    for (auto it = running_index.lower_bound(boost::make_tuple(int64_t{0}, initial_state_));
         it != running_index.end() && it->running_task_serial_no == 0 &&
             it->state == initial_state_;) {
      auto running_serial = NextTaskSerialNo();
      switch (functor(*it, running_serial)) {
        case PrepareResult::kStop:
          return;
        case PrepareResult::kSkip:
          ++it;
          continue;
        case PrepareResult::kScheduled:
          break;
      }
      VLOG_WITH_PREFIX_AND_FUNC(4) << "Prepare operation for " << it->ToString();

      // Here we modify indexed value, so iterator could be advanced to the next element.
      // Taking next before modify.
      auto new_it = it;
      ++new_it;
      running_index.modify(it, [running_serial](TabletData& data) {
        data.running_task_serial_no = running_serial;
        data.dispatched = true;
      });
      it = new_it;
    }
  }

  void RemoveTablets(const std::vector<std::string>& tablet_ids);

  auto tablet_ids() const {
    auto lambda = [](const TabletData& data) { return data.id; };
    return boost::make_iterator_range(
        boost::make_transform_iterator(tablets_.begin(), lambda),
        boost::make_transform_iterator(tablets_.end(), lambda));
  }

  const std::string& LogPrefix() const;
  // Determine whether we can transition to a terminal state
  virtual std::optional<SysSnapshotEntryPB::State> GetTerminalStateForStatus(
      const Status& status) = 0;

  virtual Status CheckDoneStatus(const Status& status) {
    return status;
  }

  virtual size_t ResetRunning();

  bool Empty() {
    return tablets().empty();
  }

 protected:
  struct TabletData {
    TabletId id;
    SysSnapshotEntryPB::State state;
    Status last_error;
    // In-memory record of whether the task is running. A non-zero value indicates that the task is
    // running.
    int64_t running_task_serial_no = 0;
    bool aborted = false;
    // True once an operation for the current initial_state_ has been prepared for this tablet.
    bool dispatched = false;

    TabletData(const TabletId& id_, SysSnapshotEntryPB::State state_)
        : id(id_), state(state_) {
    }

    std::string ToString() const {
      return YB_STRUCT_TO_STRING(
          id, (state, SysSnapshotEntryPB::State_Name(state)), last_error, running_task_serial_no);
    }
  };

  const std::string& InitialStateName() const;

  class RunningTag;

  typedef boost::multi_index_container<
    TabletData,
    boost::multi_index::indexed_by<
      boost::multi_index::hashed_unique<
        boost::multi_index::member<TabletData, TabletId, &TabletData::id>
      >,
      boost::multi_index::ordered_non_unique<
        boost::multi_index::tag<RunningTag>,
        boost::multi_index::composite_key<
          TabletData,
          boost::multi_index::member<TabletData, int64_t, &TabletData::running_task_serial_no>,
          boost::multi_index::member<TabletData, SysSnapshotEntryPB::State, &TabletData::state>
        >
      >
    >
  > Tablets;

  const Tablets& tablets() const {
    return tablets_;
  }

  // Marks every tablet still in initial_state_ as aborted/FAILED while preserving already-finished
  // tablets (such as RESTORED). Tracks in-flight aborted tasks so AllTabletsDone() waits for their
  // late Done() callbacks.
  template <class MakeStatus>
  void AbortTablets(const MakeStatus& make_status) {
    const bool was_done = AllTabletsDone();
    for (auto it = tablets_.begin(); it != tablets_.end(); ++it) {
      if (it->state != initial_state_) {
        continue;
      }
      const bool was_running = it->running_task_serial_no != 0;
      const bool was_aborted = it->aborted;
      auto status = make_status(it->id);
      tablets_.modify(it, [&status](TabletData& data) {
        data.aborted = true;
        data.last_error = std::move(status);
      });
      TransitionTabletState(it, SysSnapshotEntryPB::FAILED);
      if (was_running && !was_aborted) {
        ++num_aborted_running_tablets_;
      }
    }
    if (!was_done) {
      CheckCompleteness();
    }
  }

  SysSnapshotEntryPB::State initial_state_;

 private:
  static int64_t NextTaskSerialNo();

  size_t NumTabletsInState(SysSnapshotEntryPB::State state) const;
  void IncrementStateCount(SysSnapshotEntryPB::State state, size_t count = 1);
  void DecrementStateCount(SysSnapshotEntryPB::State state);
  void DecrementAbortedRunningTablets(const TabletId& tablet_id);
  void TransitionTabletState(Tablets::iterator it, SysSnapshotEntryPB::State new_state);
  void CheckCompleteness();

  SnapshotCoordinatorContext& context_;
  const std::string log_prefix_;

  Tablets tablets_;

  std::array<size_t, SysSnapshotEntryPB::State_ARRAYSIZE> num_tablets_in_state_{};
  // Number of tablets marked aborted while an async task was already running; decremented when
  // those late callbacks arrive in Done() or when ResetRunning() clears in-flight state.
  size_t num_aborted_running_tablets_ = 0;
  // Time when last tablet were transferred from initial state.
  CoarseTimePoint complete_at_;
};

} // namespace yb::master
