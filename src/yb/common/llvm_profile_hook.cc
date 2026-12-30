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

// Added to every shared library by the add_library wrapper in cov builds, and to libyb_pgbackend by
// src/postgres/src/backend/Makefile; see llvm_profile_hook.h.

#include "yb/common/llvm_profile_hook.h"

#if defined(YB_COVERAGE) && defined(__clang__)

#include <cstdint>
#include <cstdio>
#include <cstdlib>

extern "C" {
int __llvm_profile_write_file(void);
void __llvm_profile_set_filename(const char*);
void __llvm_profile_reset_counters(void);
uint64_t __llvm_profile_get_size_for_buffer(void);
int __llvm_profile_write_buffer(char*);
int __llvm_profile_check_compatibility(const char*, uint64_t);
const char* __llvm_profile_get_filename(void);
void __llvm_profile_recursive_mkdir(char*);
const char* __llvm_profile_begin_data(void);
const char* __llvm_profile_end_data(void);
char* __llvm_profile_begin_counters(void);
FILE* lprofOpenFileEx(const char*);

__attribute__((weak, visibility("default")))
std::atomic<YbLlvmProfileModule*> yb_llvm_profile_modules{nullptr};

__attribute__((weak, visibility("default")))
void yb_llvm_profile_write_and_reset_libraries() {
  for (auto* m = yb_llvm_profile_modules.load(std::memory_order_acquire); m; m = m->next) {
    m->write_and_reset();
  }
}

__attribute__((weak, visibility("default")))
void yb_llvm_profile_set_filename_libraries(const char* filename_pattern) {
  for (auto* m = yb_llvm_profile_modules.load(std::memory_order_acquire); m; m = m->next) {
    m->set_filename(filename_pattern);
  }
}
}

namespace {

void SetFilename(const char* filename_pattern) {
  __llvm_profile_set_filename(filename_pattern);
}

struct RawProfileHeader {
#define INSTR_PROF_RAW_HEADER(Type, Name, Init) Type Name;
#include "profile/InstrProfData.inc"
};

// Subtracts what it wrote, because a reset after the write would lose the hits of other threads in
// between. Returns false if the file cannot be opened or holds another profile.
bool WriteAndSubtract(char* profile, char* old_profile, size_t size) {
  if (__llvm_profile_write_buffer(profile) != 0) {
    return false;
  }
  const auto& header = *reinterpret_cast<const RawProfileHeader*>(profile);
  const size_t counters_offset = sizeof(header) + header.BinaryIdsSize +
                                 (__llvm_profile_end_data() - __llvm_profile_begin_data()) +
                                 header.PaddingBytesBeforeCounters;
  auto* counters = reinterpret_cast<uint64_t*>(profile + counters_offset);
  const auto* old_counters = reinterpret_cast<const uint64_t*>(old_profile + counters_offset);

  auto* filename = const_cast<char*>(__llvm_profile_get_filename());
  if (!*filename) {
    return false;
  }
  __llvm_profile_recursive_mkdir(filename);
  FILE* file = lprofOpenFileEx(filename);  // Locks out other processes, not other threads.
  free(filename);
  if (!file) {
    return false;
  }
  const size_t old_size = fread(old_profile, 1, size, file);
  bool ok = old_size == 0 ||
            (old_size == size && __llvm_profile_check_compatibility(old_profile, size) == 0);
  if (ok) {
    for (size_t i = 0; i < header.NumCounters; ++i) {
      counters[i] += old_counters[i];
    }
    rewind(file);
    ok = fwrite(profile, 1, size, file) == size;
  }
  if (fclose(file) != 0 || !ok) {
    return false;
  }
  auto* live = reinterpret_cast<uint64_t*>(__llvm_profile_begin_counters());
  for (size_t i = 0; i < header.NumCounters; ++i) {
    __atomic_fetch_sub(&live[i], counters[i] - old_counters[i], __ATOMIC_RELAXED);
  }
  return true;
}

void WriteAndReset() {
  const size_t size = __llvm_profile_get_size_for_buffer();
  auto* buffer = static_cast<char*>(calloc(2, size));
  if (!buffer || !WriteAndSubtract(buffer, buffer + size, size)) {
    __llvm_profile_write_file();
    __llvm_profile_reset_counters();
  }
  free(buffer);
}

YbLlvmProfileModule module_entry{&SetFilename, &WriteAndReset, nullptr};

__attribute__((constructor)) void RegisterModule() {
  auto* head = yb_llvm_profile_modules.load(std::memory_order_relaxed);
  do {
    module_entry.next = head;
  } while (!yb_llvm_profile_modules.compare_exchange_weak(
      head, &module_entry, std::memory_order_release, std::memory_order_relaxed));
}

}  // namespace

#endif
