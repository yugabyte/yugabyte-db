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

#include "yb/util/cpu_sharded.h"

#include <algorithm>

#include "yb/gutil/sysinfo.h"

namespace yb {

size_t NumCpuShards(size_t flag_value) {
  if (flag_value) {
    return flag_value;
  }
  // A cgroup CPU quota limits CPU time, not how many CPUs run the process threads at once, so the
  // shard count follows the CPU count rather than NumEffectiveCPUs().
  static const size_t result = std::clamp<size_t>(base::NumCPUs() / 8, 1, 64);
  return result;
}

} // namespace yb
