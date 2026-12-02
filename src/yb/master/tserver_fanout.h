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

#include <functional>
#include <memory>
#include <vector>

#include "yb/master/master_fwd.h"

#include "yb/util/status_callback.h"

namespace yb {
namespace master {

using TServerTaskFactory =
    std::function<std::shared_ptr<RetrySpecificTSRpcTask>(size_t i, StdStatusCallback callback)>;

using TServerFanoutCallback = std::function<void(std::vector<Status> statuses)>;

// Schedules num_tasks tasks built by make_task, which must pass callback to the task to run when it
// finishes. Once every task has finished, calls done with each task's final status, by index, on
// the catalog manager's async task pool, or on this thread if num_tasks is 0. If the pool rejects
// done, as at shutdown, done runs on the last task's thread with every status set to that error.
// Nothing waits for the tasks, so this can be used from an RPC handler that responds from done.
void LaunchTServerFanout(
    CatalogManager& catalog_manager, size_t num_tasks, const TServerTaskFactory& make_task,
    TServerFanoutCallback done);

} // namespace master
} // namespace yb
