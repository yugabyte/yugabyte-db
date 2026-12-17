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

// Layer 13 of the CDC table: poller performance, end to end. With each of the poller's
// optimizations off, a walsender still streams every row exactly once.

#include "yb/integration-tests/cdcsdk_cdc_table_system_test_base.h"

DECLARE_bool(cdc_table_poller_local_get_changes);
DECLARE_bool(cdc_table_poller_skip_empty_apply);

namespace yb::cdc {

// Each of these cdc_table_poller_* flags is a way back to the code path from before an
// optimization. With one of them, or both, at its other value, the pollers still write every
// change once with an honest safe time, and a walsender streams every row exactly once, through a
// DDL, a split, a tserver restart and a stretch of idleness.
class CDCSDKCdcTablePollerPerformanceFlagTest : public CDCSDKCdcTableSystemTest,
                                                public testing::WithParamInterface<std::string> {
 public:
  void SetUp() override {
    CDCSDKCdcTableSystemTest::SetUp();
    const auto off = [](const std::string& flag) {
      return GetParam() == flag || GetParam() == "all";
    };
    // The flags not under test are on, whatever the run's defaults are.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_poller_local_get_changes) =
        !off("local_get_changes");
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_poller_skip_empty_apply) = !off("skip_empty_apply");
  }
};

INSTANTIATE_TEST_CASE_P(
    Flag, CDCSDKCdcTablePollerPerformanceFlagTest,
    ::testing::Values("local_get_changes", "skip_empty_apply", "all"),
    [](const testing::TestParamInfo<std::string>& info) { return info.param; });

TEST_P(CDCSDKCdcTablePollerPerformanceFlagTest, ExactlyOnceThroughDdlSplitAndRestart) {
  ASSERT_NO_FATALS(StreamExactlyOnceThroughDdlSplitAndRestart());
}

}  // namespace yb::cdc
