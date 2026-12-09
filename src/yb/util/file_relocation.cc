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

#include "yb/util/file_relocation.h"

namespace yb {

FileRelocationCounts FileRelocationTracker::GetCounts() const {
  std::lock_guard lock(mutex_);
  return counts_;
}

uint64_t FileRelocationTracker::RelocationsSince(const FileRelocationCounts& before) const {
  std::lock_guard lock(mutex_);
  return before.in_progress + (counts_.started - before.started);
}

void FileRelocationTracker::Start() {
  std::lock_guard lock(mutex_);
  ++counts_.started;
  ++counts_.in_progress;
}

void FileRelocationTracker::Finish() {
  std::lock_guard lock(mutex_);
  --counts_.in_progress;
}

ScopedFileRelocation::ScopedFileRelocation(FileRelocationTracker& tracker) : tracker_(tracker) {
  tracker_.Start();
}

ScopedFileRelocation::~ScopedFileRelocation() {
  tracker_.Finish();
}

} // namespace yb
