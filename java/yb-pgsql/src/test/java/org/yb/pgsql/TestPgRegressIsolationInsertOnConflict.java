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

import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;
import org.yb.util.SkipOnTSAN;

/**
 * Runs the INSERT ... ON CONFLICT isolation specs.  {@link
 * TestPgRegressIsolationInsertOnConflictPushdown} runs them again with conflict-resolution
 * pushdown enabled, against the same expected files, so both paths must give the same results.
 */
@SkipOnTSAN
@RunWith(value=YBTestRunner.class)
public class TestPgRegressIsolationInsertOnConflict extends BasePgRegressTest {
  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    flagMap.put("yb_enable_read_committed_isolation", "true");
    return flagMap;
  }

  @Override
  public int getTestMethodTimeoutSec() {
    return 1800;
  }

  @Test
  public void testPgRegress() throws Exception {
    runPgRegressTest(
        PgRegressBuilder.PG_ISOLATION_REGRESS_DIR /* inputDir */,
        "yb_isolation_insert_on_conflict_schedule",
        0 /* maxRuntimeMillis */, PgRegressBuilder.PG_ISOLATION_REGRESS_EXECUTABLE);
  }
}
