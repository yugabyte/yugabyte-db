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


// Compiled into the odyssey executable (see yb_setup_odyssey in YugabyteFunctions.cmake), not into
// the ysql_conn_mgr_wrapper library: the services act on the process that calls them.

#include <stdlib.h>
#include <string.h>

#include "yb_conn_mgr/odyssey/sources/yb_host_platform.h"

#include "yb/util/logging.h"

#ifdef YB_GOOGLE_TCMALLOC

#include <string>
#include <vector>

#include "yb/util/format.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/result.h"
#include "yb/util/tcmalloc_profile.h"
#include "yb/util/tcmalloc_util.h"

namespace yb {
namespace {

std::string HeapSnapshotToString() {
  auto heap_snapshot_result = GetAggregateAndSortHeapSnapshot(
      SampleOrder::kEstimatedBytes, HeapSnapshotType::kCurrentHeap, SampleFilter::kAllSamples,
      "\n");
  if (!heap_snapshot_result.ok()) {
    return Format("Failed to get heap snapshot: $0\n", heap_snapshot_result.status());
  }

  // Keep the wording consistent with the heap snapshot that the tserver logs.
  std::string output = Format(
      "Dumping all the stacks from heap snapshot. Actual heap usage (excluding "
      "TCMalloc internals): $0\n",
      GetTCMallocCurrentAllocatedBytes());
  int64_t total_estimated_bytes = 0;
  for (const auto& [stack, info] : *heap_snapshot_result) {
    const int64_t estimated_bytes = info.estimated_bytes.value_or(0);
    output += Format(
        "Estimated bytes: $0 ($1KB) , estimated count: $2, sampled bytes: $3, sampled count: $4, "
        "stack: $5\n",
        estimated_bytes, FixedPoint(estimated_bytes / 1024.0, 6), info.estimated_count.value_or(0),
        info.sampled_allocated_bytes, info.sampled_count, stack);
    total_estimated_bytes += estimated_bytes;
  }
  output += Format(
      "Total estimated bytes: $0 ($1KB)\n",
      total_estimated_bytes, FixedPoint(total_estimated_bytes / 1024.0, 6));
  return output;
}

}  // namespace
}  // namespace yb

char* yb_host_heap_profile() {
  return strdup(yb::HeapSnapshotToString().c_str());
}

void yb_host_set_heap_sample_period(uint64_t period_bytes) {
  yb::SetTCMallocSamplingPeriod(period_bytes);
}

bool yb_host_release_free_memory() {
  return yb::MemTracker::GcTcmallocIfNeeded();
}

#else  // YB_GOOGLE_TCMALLOC

char* yb_host_heap_profile() {
  return nullptr;
}

void yb_host_set_heap_sample_period(uint64_t period_bytes) {}

bool yb_host_release_free_memory() {
  return false;
}

#endif  // YB_GOOGLE_TCMALLOC

// The tserver key, which Postgres checks with the yb-tserver-key HBA method. YsqlConnMgrWrapper
// sets the variable when it starts the pooler.
char* yb_host_server_password() {
  const char* tserver_key = getenv("YB_YSQL_CONN_MGR_PASSWORD");
  if (!tserver_key) {
    LOG(ERROR) << "YB_YSQL_CONN_MGR_PASSWORD is not set";
    return nullptr;
  }
  return strdup(tserver_key);
}
