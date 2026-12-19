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

#include <cstdlib>
#include <filesystem>
#include <string>

#include <gtest/gtest.h>

#include "yb/util/backoff_waiter.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"

using namespace std::chrono_literals;

namespace yb::pgwrapper {

class PgCoverageTest : public PgMiniTestBase {
 protected:
  size_t NumTabletServers() override { return 1; }

  void SetUp() override {
#if !defined(YB_COVERAGE) || !defined(__clang__)
    GTEST_SKIP() << "Coverage dumps exist only in the cov build type";
#endif
    profile_dir_ = GetTestPath("profiles");
    std::filesystem::create_directories(profile_dir_);
    // Postgres inherits this; the test process read its own copy at startup and keeps it.
    setenv("LLVM_PROFILE_FILE", (profile_dir_ + "/%p-%4m.profraw").c_str(), /* overwrite */ 1);
    PgMiniTestBase::SetUp();
  }

  bool HasProfileOfProcess(int pid) const {
    const auto prefix = std::to_string(pid) + "-";
    for (const auto& entry : std::filesystem::directory_iterator(profile_dir_)) {
      if (entry.path().filename().string().starts_with(prefix)) {
        return true;
      }
    }
    return false;
  }

  std::string profile_dir_;
};

// A backend that stays connected must write its coverage periodically, so that a crash or SIGKILL
// does not lose everything it ran since it connected.
TEST_F(PgCoverageTest, IdleBackendWritesCoverage) {
  auto conn = ASSERT_RESULT(Connect());
  const auto pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));
  ASSERT_FALSE(HasProfileOfProcess(pid));
  ASSERT_OK(WaitFor(
      [this, pid] { return HasProfileOfProcess(pid); }, 90s * kTimeMultiplier,
      "connected backend writes its coverage"));
}

}  // namespace yb::pgwrapper
