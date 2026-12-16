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

import static org.yb.AssertionWrappers.assertTrue;

import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * yb_subscription_apply_batch_defer_checks on: remote transactions that leave deferred trigger
 * events still join a batch, and their checks run once, at the batch's commit.  Its own class
 * because the GUC is set for the cluster; TestPgSubscriptionApplyBatchLookups has the default.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionApplyBatchDeferChecks extends BasePgSubscriptionApplyBatchTest {

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    appendToYsqlPgConf(flagMap, "yb_subscription_apply_batch_defer_checks=on");
    return flagMap;
  }

  @Test
  public void testDeferredChecksJoinTheBatch() throws Exception {
    int localTxns = applyBacklogWithDeferredTrigger();
    assertTrue("20 remote transactions in " + localTxns + " local ones", localTxns < 20);
  }
}
