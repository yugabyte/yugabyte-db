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
#include <mutex>

#include "yb/gutil/thread_annotations.h"

namespace yb {

struct FileRelocationCounts {
  uint64_t started = 0;
  uint64_t in_progress = 0;
};

// Counts operations that place files that already exist at new paths, by hard-linking them, by
// renaming a directory that holds them, or by copying them from another tserver under that
// tserver's universe keys. A walk that reads the universe key of every file under the
// data directories misses a file that is moved during the walk from a directory it has not read
// into one it has. If no such operation ran during the walk, the walk saw every file.
//
// FsManager owns the tracker for its data directories. An operation that links, renames or copies
// in existing files under them must hold a ScopedFileRelocation on it while it does.
class FileRelocationTracker {
 public:
  FileRelocationCounts GetCounts() const EXCLUDES(mutex_);

  // The number of relocations that may have run since before was read: those in progress then and
  // those started since.
  uint64_t RelocationsSince(const FileRelocationCounts& before) const EXCLUDES(mutex_);

 private:
  friend class ScopedFileRelocation;

  void Start() EXCLUDES(mutex_);
  void Finish() EXCLUDES(mutex_);

  mutable std::mutex mutex_;
  FileRelocationCounts counts_ GUARDED_BY(mutex_);
};

class ScopedFileRelocation {
 public:
  explicit ScopedFileRelocation(FileRelocationTracker& tracker);
  ~ScopedFileRelocation();

  ScopedFileRelocation(const ScopedFileRelocation&) = delete;
  void operator=(const ScopedFileRelocation&) = delete;

 private:
  FileRelocationTracker& tracker_;
};

} // namespace yb
