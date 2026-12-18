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
import org.yb.YBParameterizedTestRunner;

/** The random workload with the apply worker left alone; see the base class. */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionTxnRandomWorkload extends BasePgSubscriptionRandomWorkloadTest {
  public TestPgSubscriptionTxnRandomWorkload(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected TestPgSubscriptionTxnRandomWorkload(
      boolean pgPublisher, String replicaIdentity, String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  @Test
  public void testRandomWorkload() throws Exception {
    runWorkload(seedFromEnv(), intFromEnv("YB_SUB_TXN_SESSIONS", 4), 3,
                intFromEnv("YB_SUB_TXN_PER_ROUND", 200), null);
  }
}
