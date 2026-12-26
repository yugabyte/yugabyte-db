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

// Added to every shared library by the add_library wrapper in cov builds; see llvm_profile_hook.h.

#include "yb/common/llvm_profile_hook.h"

#if defined(YB_COVERAGE) && defined(__clang__)

extern "C" {
int __llvm_profile_write_file(void);
void __llvm_profile_set_filename(const char*);
void __llvm_profile_reset_counters(void);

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

void WriteAndReset() {
  __llvm_profile_write_file();
  __llvm_profile_reset_counters();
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
