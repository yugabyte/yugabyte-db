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

/**
 * Runs the pg_regress subscription-related tests on YB code.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgRegressPgSubscription extends BasePgRegressTestPorted {

  @Override
  public int getTestMethodTimeoutSec() {
    return 1800;
  }

  @Test
  public void testPgRegressSubscription() throws Exception {
    runPgRegressTest("yb_pg_subscription_schedule");
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    // CREATE SUBSCRIPTION requires transactional DDL and cluster-wide object
    // locking, which debug builds leave off by default.
    toggleDDLMode(flagMap, false /* useLegacy */);
    flagMap.put("ysql_yb_enable_pg_subscription", "true");
    return flagMap;
  }

  // The masters create the table the subscriber persists origin progress in.
  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    toggleDDLMode(flagMap, false /* useLegacy */);
    flagMap.put("ysql_yb_enable_pg_subscription", "true");
    return flagMap;
  }
}
