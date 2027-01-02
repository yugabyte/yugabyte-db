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

import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * Runs TestPgSubscriptionApplyReadTime under read committed, which yugabyted and YugabyteDB
 * Anywhere use.  There, taking a snapshot resets the read time, so the worker must pick it after
 * the snapshot.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionApplyReadTimeReadCommitted extends TestPgSubscriptionApplyReadTime {
  @Override
  protected boolean enableReadCommitted() {
    return true;
  }
}
