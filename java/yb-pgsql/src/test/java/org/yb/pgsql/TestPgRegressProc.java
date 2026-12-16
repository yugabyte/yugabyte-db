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
 * Runs the pg_regress test suite on YB code.
 */
@RunWith(value=YBTestRunner.class)
public class TestPgRegressProc extends BasePgRegressTest {
  @Override
  public int getTestMethodTimeoutSec() {
    return 1200;
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    // Setting the below flag stabilizes yb_lock_status tests.
    flagMap.put("TEST_delay_before_get_old_transactions_heartbeat_intervals", "2");
    flagMap.put("skip_prefix_locks", "false");
    // The schedule has a few pg_locks tests whose output varies when object locking is enabled,
    // as the object locks on catalog tables don't seem very deterministic amidst DDLs. Hence
    // disabling object locking for this tests (there are other tests where pg_locks is tested for
    // with object locking enabled).
    toggleDDLMode(flagMap, /* useLegacy */ true);
    // (Auto-Analyze #28057) Auto analyze can run on a table in the middle of a test. The plans
    // of yb.orig.yb_hash_code then depend on its timing.
    flagMap.put("ysql_enable_auto_analyze", "false");
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    toggleDDLMode(flagMap, /* useLegacy */ true);
    return flagMap;
  }

  @Test
  public void testPgRegressProc() throws Exception {
    runPgRegressTest("yb_proc_schedule");
  }
}
