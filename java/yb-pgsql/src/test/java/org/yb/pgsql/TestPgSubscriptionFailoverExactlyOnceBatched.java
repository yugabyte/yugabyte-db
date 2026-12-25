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
 * TestPgSubscriptionFailoverExactlyOnce with batches kept open for up to two seconds, so that the
 * node is more likely killed with a batch of several remote transactions open.  The batch's rows
 * and its origin progress commit together, so the new worker resumes after the last batch that
 * committed and applies each transaction once.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionFailoverExactlyOnceBatched
    extends TestPgSubscriptionFailoverExactlyOnce {

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    appendToYsqlPgConf(flagMap, "yb_subscription_apply_batch_max_delay_ms=2000");
    return flagMap;
  }
}
