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

#include <filesystem>
#include <set>
#include <string>

#include <gtest/gtest.h>

#include "yb/common/llvm_profile_dumper.h"
#include "yb/common/llvm_profile_hook.h"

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

// Shared libraries loaded from the directory that holds libyb_common.
std::set<std::string> LoadedYbLibraries() {
  struct Context {
    std::filesystem::path lib_dir;
    std::set<std::string> libs;
  } context;
  context.lib_dir = std::filesystem::path(
      LibraryOf(reinterpret_cast<const void*>(&LlvmProfileDumper::DumpAllModules))).parent_path();
  dl_iterate_phdr([](dl_phdr_info* info, size_t, void* data) {
    auto& ctx = *static_cast<Context*>(data);
    if (info->dlpi_name && *info->dlpi_name) {
      std::error_code ec;
      auto path = std::filesystem::canonical(info->dlpi_name, ec);
      if (!ec && path.parent_path() == ctx.lib_dir) {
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

}  // namespace yb
