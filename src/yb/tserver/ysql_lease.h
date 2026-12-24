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

#include <cstdint>

#include "yb/util/monotime.h"

namespace yb::tserver {

struct YSQLLeaseInfo {
  // Whether the lease checker still treats the lease as live.  It clears this only on its next run
  // after the lease expires, so it can lag behind expiry_time.
  bool is_live;
  uint64_t lease_epoch;
  // When the lease expires locally.  CoarseTimePoint::max() when local expiry checks are disabled.
  CoarseTimePoint expiry_time = CoarseTimePoint::max();

  // Whether the lease is live and has not expired yet.  Ops served under the lease must use this.
  bool IsLiveNow() const { return is_live && CoarseMonoClock::now() < expiry_time; }
};

}  // namespace yb::tserver
