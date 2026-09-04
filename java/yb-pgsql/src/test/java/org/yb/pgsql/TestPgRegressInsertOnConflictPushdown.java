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
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * Runs the whole INSERT ... ON CONFLICT schedule with conflict-resolution pushdown enabled for
 * every session, so that the correctness files exercise the pushdown path for any statement whose
 * shape is eligible for it, alongside the batched and non-batched paths covered by
 * {@link TestPgRegressInsertOnConflict} and its Batch* subclasses.
 *
 * Pushdown only changes the request pattern, never the result, so the same expected files apply.
 * DO NOTHING and DO UPDATE each have their own preview flag, and both are enabled here. As the
 * eligibility gate widens (multi-row, partitioned targets), those files start validating pushdown
 * results without any further test changes.
 */
@RunWith(value=YBTestRunner.class)
public class TestPgRegressInsertOnConflictPushdown extends TestPgRegressInsertOnConflict {
  private static final String[] PUSHDOWN_FLAGS = {
      "ysql_yb_enable_ioc_do_nothing_pushdown",
      "ysql_yb_enable_ioc_do_update_pushdown",
  };

  // Also used by TestPgRegressIsolationInsertOnConflictPushdown.
  static void enablePushdownFlags(Map<String, String> flags) {
    for (String flag : PUSHDOWN_FLAGS) {
      flags.merge("allowed_preview_flags_csv", flag, (e, a) -> e + "," + a);
      flags.put(flag, "true");
    }
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flags = super.getTServerFlags();
    enablePushdownFlags(flags);
    return flags;
  }
}
