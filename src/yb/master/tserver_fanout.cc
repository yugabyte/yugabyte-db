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

#include "yb/master/tserver_fanout.h"

#include <atomic>

#include "yb/master/async_rpc_tasks_base.h"
#include "yb/master/catalog_manager.h"

#include "yb/util/status_format.h"

namespace yb {
namespace master {

namespace {

class TServerFanout {
 public:
  TServerFanout(size_t num_tasks, TServerFanoutCallback done)
      : statuses_(num_tasks, STATUS(IllegalState, "Task did not report")),
        pending_(num_tasks),
        done_(std::move(done)) {}

  void TaskFinished(size_t i, const Status& status) {
    statuses_[i] = status;
    // The last decrement sees every other task's write to statuses_.
    if (pending_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      done_(std::move(statuses_));
    }
  }

 private:
  std::vector<Status> statuses_;
  std::atomic<size_t> pending_;
  TServerFanoutCallback done_;
};

} // namespace

void LaunchTServerFanout(
    CatalogManager& catalog_manager, size_t num_tasks, const TServerTaskFactory& make_task,
    TServerFanoutCallback done) {
  if (num_tasks == 0) {
    done({});
    return;
  }
  auto fanout = std::make_shared<TServerFanout>(num_tasks, std::move(done));
  for (size_t i = 0; i != num_tasks; ++i) {
    auto task = make_task(i, [fanout, i](const Status& status) {
      fanout->TaskFinished(i, status);
    });
    auto status = catalog_manager.ScheduleTask(task);
    if (!status.ok()) {
      // ScheduleTask may or may not have aborted the task, depending on where it failed. Aborting
      // again is a no-op, and the task's callback runs exactly once either way.
      task->AbortAndReturnPrevState(status, /* call_task_finisher= */ true);
    }
  }
}

} // namespace master
} // namespace yb
