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

import static org.junit.Assume.assumeTrue;

import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;

import org.yb.YBTestRunner;

@RunWith(value=YBTestRunner.class)
public class TestPgRegressIsolationObjectLocking extends BasePgRegressTest {
  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    flagMap.put("yb_enable_read_committed_isolation", "true");
    toggleDDLMode(flagMap, /* useLegacy */ false);
    flagMap.put("ysql_yb_enable_ddl_savepoint_support", "true");
    flagMap.put("ysql_suppress_unsafe_alter_notice", "true");
    flagMap.put("ysql_beta_features", "true");
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    toggleDDLMode(flagMap, /* useLegacy */ false);
    flagMap.put("ysql_yb_enable_ddl_savepoint_support", "true");
    return flagMap;
  }

  @Override
  public int getTestMethodTimeoutSec() {
    return 900;
  }

  // The specs are split across two schedules so that each test method finishes within its
  // timeout. The second schedule holds the slowest specs.
  protected String getSchedule() {
    return "yb_isolation_object_locking_schedule";
  }

  // Returns null when there is no second schedule, which skips the testPgRegress2* methods.
  protected String getSchedule2() {
    return "yb_isolation_object_locking2_schedule";
  }

  private void runSchedule(String schedule, boolean useAllHosts) throws Exception {
    runPgRegressTest(
      PgRegressBuilder.PG_ISOLATION_REGRESS_DIR /* inputDir */,
      schedule,
      0 /* maxRuntimeMillis */, PgRegressBuilder.PG_ISOLATION_REGRESS_EXECUTABLE,
      useAllHosts);
  }

  @Test
  public void testPgRegress() throws Exception {
    runSchedule(getSchedule(), false /* useAllHosts */);
  }

  // Sessions are spread round-robin across tservers, so conflicting sessions acquire object locks
  // and receive invalidation messages on different nodes.
  @Test
  public void testPgRegressAcrossTServers() throws Exception {
    runSchedule(getSchedule(), true /* useAllHosts */);
  }

  @Test
  public void testPgRegress2() throws Exception {
    assumeTrue(getSchedule2() != null);
    runSchedule(getSchedule2(), false /* useAllHosts */);
  }

  @Test
  public void testPgRegress2AcrossTServers() throws Exception {
    assumeTrue(getSchedule2() != null);
    runSchedule(getSchedule2(), true /* useAllHosts */);
  }
}
