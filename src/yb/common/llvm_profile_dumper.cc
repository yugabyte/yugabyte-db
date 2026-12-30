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

#include "yb/common/llvm_profile_dumper.h"

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>

#include "yb/common/llvm_profile_hook.h"

#include "yb/util/callsite_profiling.h"
#include "yb/util/logging.h"
#include "yb/util/status_log.h"
#include "yb/util/subprocess.h"
#include "yb/util/thread.h"

#if (defined(YB_PROFGEN) || defined(YB_COVERAGE)) && defined(__clang__)
#define LLVM_PROFILE_DUMPER_ENABLED
#endif

#if defined(YB_PROFGEN) && defined(__clang__)
extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_set_filename(const char *);
extern "C" void __llvm_profile_reset_counters();
#endif

using namespace std::chrono_literals;

namespace yb {

namespace {

[[maybe_unused]] bool HasMergePool(const char* pattern) {
  for (const char* p = pattern; *p; ++p) {
    if (*p != '%') {
      continue;
    }
    const char* q = p + 1;
    while (std::isdigit(static_cast<unsigned char>(*q))) {
      ++q;
    }
    if (*q == 'm') {
      return true;
    }
  }
  return false;
}

}  // namespace

LlvmProfileDumper::~LlvmProfileDumper() {
  if (thread_) {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }
    YB_PROFILE(cond_variable_.notify_all());
    CHECK_OK(ThreadJoiner(thread_.get()).Join());
  }
}

Status LlvmProfileDumper::Start() {
#if defined(LLVM_PROFILE_DUMPER_ENABLED)
  std::lock_guard lock(mutex_);
  if (thread_) {
    return Status::OK();
  }
  return Thread::Create(
      "llvm_profile_dumper", "loop", &LlvmProfileDumper::ProfileDumpLoop, this, &thread_);
#else
  return Status::OK();
#endif
}

size_t LlvmProfileDumper::SetFilenameForAllModules(const char* filename_pattern) {
  size_t count = 0;
#if defined(YB_COVERAGE) && defined(__clang__)
  for (auto* m = yb_llvm_profile_modules.load(std::memory_order_acquire); m; m = m->next) {
    m->set_filename(filename_pattern);
    ++count;
  }
#endif
  return count;
}

size_t LlvmProfileDumper::DumpAllModules() {
  size_t count = 0;
#if defined(YB_COVERAGE) && defined(__clang__)
  for (auto* m = yb_llvm_profile_modules.load(std::memory_order_acquire); m; m = m->next) {
    m->write_and_reset();
    ++count;
  }
#endif
  return count;
}

void LlvmProfileDumper::ProfileDumpLoop() {
#if defined(YB_COVERAGE) && defined(__clang__)
  const char* profile_file = std::getenv("LLVM_PROFILE_FILE");
  if (profile_file == nullptr) {
    SetFilenameForAllModules(Subprocess::kDefaultLlvmProfileFile);
  } else if (strstr(profile_file, "%c")) {
    LOG(INFO) << "LLVM_PROFILE_FILE=" << profile_file << " uses continuous mode: counters are "
              << "already mapped to the file, no periodic dump";
    return;
  } else if (!HasMergePool(profile_file)) {
    LOG(WARNING) << "LLVM_PROFILE_FILE=" << profile_file << " has no %m or %<N>m: a restart "
                 << "truncates the file, and processes that share it can make it unreadable";
  }
  LOG(INFO) << "Writing coverage counters of " << DumpAllModules() << " libraries every 60s to "
            << (profile_file ? profile_file : Subprocess::kDefaultLlvmProfileFile);
  while (true) {
    std::unique_lock lock(mutex_);
    if (cond_variable_.wait_for(lock, 60s, [this]() REQUIRES(mutex_) { return stop_; })) {
      return;
    }
    lock.unlock();
    DumpAllModules();
  }
#elif defined(LLVM_PROFILE_DUMPER_ENABLED)
  __llvm_profile_set_filename("tserver-%p-%m.profraw");
  while (true) {
    __llvm_profile_write_file();
    __llvm_profile_reset_counters();

    std::unique_lock lock(mutex_);
    if (cond_variable_.wait_for(lock, 60s, [this]() REQUIRES(mutex_) { return stop_; })) {
      return;
    }
  }
#endif
}
}  // namespace yb
