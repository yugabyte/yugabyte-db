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

#include <atomic>

namespace yb {

namespace {

// An operation increments in_progress before started, and GetFileRelocationCounts reads them in
// the opposite order. So an operation whose increment of started a reader did not see begins only
// after that read, and one whose increment it did see is counted as in progress unless it has
// already ended.
std::atomic<uint64_t> in_progress{0};
std::atomic<uint64_t> started{0};

} // namespace

ScopedFileRelocation::ScopedFileRelocation() {
  ++in_progress;
  ++started;
}

ScopedFileRelocation::~ScopedFileRelocation() {
  --in_progress;
}

FileRelocationCounts GetFileRelocationCounts() {
  FileRelocationCounts counts;
  counts.started = started.load();
  counts.in_progress = in_progress.load();
  return counts;
}

uint64_t FileRelocationsSince(const FileRelocationCounts& before) {
  return before.in_progress + (started.load() - before.started);
}

} // namespace yb
