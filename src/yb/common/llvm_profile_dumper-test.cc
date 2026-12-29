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

#include <dlfcn.h>
#if defined(__linux__)
#include <link.h>
#endif

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>

#include <gtest/gtest.h>

#include "yb/common/hybrid_time.h"
#include "yb/common/llvm_profile_dumper.h"
#include "yb/common/llvm_profile_hook.h"

#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"

namespace yb {

class LlvmProfileDumperTest : public YBTest {
 protected:
  void SetUp() override {
    YBTest::SetUp();
#if !defined(YB_COVERAGE) || !defined(__clang__) || !defined(__linux__)
    GTEST_SKIP() << "Coverage hooks are tested only in the cov build type on Linux";
#endif
  }
};

#if defined(YB_COVERAGE) && defined(__clang__) && defined(__linux__)
#define YB_LLVM_PROFILE_HOOK_TESTED

namespace {

std::string LibraryOf(const void* address) {
  Dl_info info;
  if (!dladdr(address, &info) || !info.dli_fname) {
    return "";
  }
  return std::filesystem::canonical(info.dli_fname).string();
}

// Shared libraries loaded from the directories that hold libyb_common and libyb_pgbackend.
std::set<std::string> LoadedYbLibraries() {
  struct Context {
    std::set<std::filesystem::path> lib_dirs;
    std::set<std::string> libs;
  } context;
  const auto lib_dir = std::filesystem::path(
      LibraryOf(reinterpret_cast<const void*>(&LlvmProfileDumper::DumpAllModules))).parent_path();
  context.lib_dirs = {lib_dir, lib_dir.parent_path() / "postgres" / "lib"};
  dl_iterate_phdr([](dl_phdr_info* info, size_t, void* data) {
    auto& ctx = *static_cast<Context*>(data);
    if (info->dlpi_name && *info->dlpi_name) {
      std::error_code ec;
      auto path = std::filesystem::canonical(info->dlpi_name, ec);
      if (!ec && ctx.lib_dirs.contains(path.parent_path())) {
        ctx.libs.insert(path.string());
      }
    }
    return 0;
  }, &context);
  return context.libs;
}

std::set<std::string> RegisteredLibraries() {
  std::set<std::string> result;
  for (auto* m = yb_llvm_profile_modules.load(); m; m = m->next) {
    result.insert(LibraryOf(reinterpret_cast<const void*>(m->write_and_reset)));
  }
  return result;
}

}  // namespace

#endif

TEST_F(LlvmProfileDumperTest, EveryLoadedLibraryIsRegistered) {
#if defined(YB_LLVM_PROFILE_HOOK_TESTED)
  auto loaded = LoadedYbLibraries();
  ASSERT_GT(loaded.size(), 1U);
  ASSERT_TRUE(std::ranges::any_of(loaded, [](const auto& lib) {
    return lib.find("/libyb_pgbackend.") != std::string::npos;
  }));
  auto registered = RegisteredLibraries();
  for (const auto& lib : loaded) {
    EXPECT_TRUE(registered.contains(lib)) << lib << " is loaded but not registered";
  }
#endif
}

TEST_F(LlvmProfileDumperTest, DumpWritesEveryLibrary) {
#if defined(YB_LLVM_PROFILE_HOOK_TESTED)
  auto dir = GetTestPath("profiles");
  std::filesystem::create_directories(dir);
  auto pattern = dir + "/%4m.profraw";
  auto modules = LlvmProfileDumper::SetFilenameForAllModules(pattern.c_str());
  ASSERT_EQ(modules, RegisteredLibraries().size());
  ASSERT_EQ(LlvmProfileDumper::DumpAllModules(), modules);

  size_t files = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().extension() == ".profraw") {
      ++files;
    }
  }
  ASSERT_EQ(files, modules);
#endif
}

TEST_F(LlvmProfileDumperTest, ConcurrentIncrementsAreNotLost) {
#if defined(YB_LLVM_PROFILE_HOOK_TESTED)
  // Resets the counters: some calls are made at startup.
  LlvmProfileDumper::DumpAllModules();
  auto dir = GetTestPath("profiles");
  LlvmProfileDumper::SetFilenameForAllModules((dir + "/%4m.profraw").c_str());
  // A raw profile stores counters as 64-bit words. The total is odd, so it cannot be confused with
  // the offsets in the same file.
  HybridTime::kMin.ToUint64();
  std::atomic<uint64_t> num_calls{1};
  TestThreadHolder threads;
  for (int i = 0; i < 8; ++i) {
    threads.AddThreadFunctor([&num_calls, &stop = threads.stop_flag()] {
      constexpr uint64_t kBatchSize = 1000;
      while (!stop.load(std::memory_order_acquire)) {
        for (uint64_t call = 0; call < kBatchSize; ++call) {
          HybridTime::kMin.ToUint64();
        }
        num_calls += kBatchSize;
      }
    });
  }
  for (int i = 0; i < 5; ++i) {
    LlvmProfileDumper::DumpAllModules();
  }
  threads.Stop();
  LlvmProfileDumper::DumpAllModules();

  bool found = false;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    std::ifstream profile(entry.path(), std::ios::binary);
    for (uint64_t word; profile.read(reinterpret_cast<char*>(&word), sizeof(word));) {
      found |= word == num_calls;
    }
  }
  ASSERT_TRUE(found) << num_calls;
#endif
}

}  // namespace yb
