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

namespace yb {

// Counts operations that place files that already exist at new paths, by hard-linking them, by
// renaming a directory that holds them, or by copying them from another tserver under that
// tserver's universe keys. A walk that reads the universe key of every file under the
// data directories misses a file that is moved during the walk from a directory it has not read
// into one it has. If no such operation ran during the walk, the walk saw every file.
//
// An operation that links, renames or copies in existing files under the data directories must hold
// a ScopedFileRelocation while it does.
class ScopedFileRelocation {
 public:
  ScopedFileRelocation();
  ~ScopedFileRelocation();

  ScopedFileRelocation(const ScopedFileRelocation&) = delete;
  void operator=(const ScopedFileRelocation&) = delete;
};

struct FileRelocationCounts {
  // Since the process started.
  uint64_t started = 0;
  uint64_t in_progress = 0;
};

FileRelocationCounts GetFileRelocationCounts();

// The number of relocations that may have run since before was read: those in progress then and
// those started since.
uint64_t FileRelocationsSince(const FileRelocationCounts& before);

} // namespace yb
