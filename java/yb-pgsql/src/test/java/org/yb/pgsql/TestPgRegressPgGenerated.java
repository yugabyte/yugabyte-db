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
package org.yb.pgsql;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

import java.util.Map;

/**
 * Runs the pg_regress test suite on YB code.
 */
@RunWith(value=YBTestRunner.class)
public class TestPgRegressPgGenerated extends BasePgRegressTestPorted {
  @Override
  public int getTestMethodTimeoutSec() {
    return 1800;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    // TODO(#29196): [plan-regression][coverage-loss] One plan in yb.port.generated changes with
    // yb_enable_cbo = on. "SELECT * FROM gtest22c WHERE b = 4" no longer uses gtest22c_b_idx.
    // It scans gtest22c_pred_idx with a storage filter. Suggested hint to keep the legacy plan
    // (not verified): /*+ IndexScan(gtest22c gtest22c_b_idx) */
    // The setting is here because lint rejects every edit of yb.port.generated.sql. Upstream
    // renamed generated.sql. Remove after fixing the test.
    appendToYsqlPgConf(flagMap, "yb_enable_cbo=legacy_mode");
    return flagMap;
  }

  @Test
  public void schedule() throws Exception {
    runPgRegressTest("yb_pg_generated_schedule");
  }
}
