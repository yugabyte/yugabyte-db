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

#include "yb/tablet/running_requests_shard.h"

#include <limits>

#include "yb/util/logging.h"

namespace yb::tablet {

RunningRequestsShard::UnregisterResult RunningRequestsShard::Unregister(int64_t request) {
  absl::MutexLock lock(&mutex_);
  DCHECK(!running_.empty());
  if (running_.front() != request) {
    complete_.push(request);
    return UnregisterResult::kEarlierRunning;
  }
  running_.pop_front();
  while (!complete_.empty() && complete_.top() == running_.front()) {
    complete_.pop();
    running_.pop_front();
  }
  if (!running_.empty()) {
    return UnregisterResult::kAdvanced;
  }
  // Before the caller loads cleanup_request_bound_: a RemoveUnlocked that saw this request
  // running stored max to the bound before its check, so the caller sees it or a later bound.
  has_running_.store(false, std::memory_order_seq_cst);
  return UnregisterResult::kEmpty;
}

int64_t RunningRequestsShard::MinRunning() {
  absl::MutexLock lock(&mutex_);
  return running_.empty() ? std::numeric_limits<int64_t>::max() : running_.front();
}

}  // namespace yb::tablet
