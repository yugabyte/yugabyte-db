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
import org.yb.client.TestUtils;
import org.yb.YBTestRunner;

import java.io.File;

import java.util.Map;


@RunWith(value=YBTestRunner.class)
public class TestPgRegressContribPostgresFdw extends BasePgRegressTestPorted {
  @Override
  public int getTestMethodTimeoutSec() {
    return 1800;
  }

  // (Auto-Analyze) proactively disable auto analyze because the test
  // checks query plan.
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    flagMap.put("ysql_enable_auto_analyze", "false");
    // The schedule runs DDL inside a transaction block and its expected output assumes the DDL
    // is part of that transaction, so it needs the new DDL mode in every build type.
    toggleDDLMode(flagMap, /* useLegacy */ false);
    // TODO(#29196): [plan-regression] Plans in yb.port.postgres_fdw change with yb_enable_cbo = on.
    // The setting is cluster-wide because postgres_fdw plans the remote query in a loopback
    // session. A SET in the test does not reach that session. Remove after fixing the test.
    appendToYsqlPgConf(flagMap, "yb_enable_cbo=legacy_mode");
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    toggleDDLMode(flagMap, /* useLegacy */ false);
    return flagMap;
  }

  @Test
  public void schedule() throws Exception {
    runPgRegressTest(new File(TestUtils.getBuildRootDir(), "postgres_build/contrib/postgres_fdw"),
                     "yb_pg_schedule");
  }
}
