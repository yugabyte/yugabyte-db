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

import java.util.List;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.junit.runners.Parameterized;
import org.yb.YBParameterizedTestRunner;

/**
 * Every logical replication subscriber TAP test (yb_subscription/t, plus the upstream
 * subscription/t files it does not override), one JUnit test per file, between a YugabyteDB
 * publisher and a YugabyteDB subscriber.  A test added under either t/ directory is picked up
 * without a change here.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionTap extends BasePgSubscriptionTapTest {
  private final String tapTest;

  public TestPgSubscriptionTap(String tapTest) {
    this.tapTest = tapTest;
  }

  @Parameterized.Parameters(name = "{0}")
  public static List<Object[]> parameters() {
    return discoverTapTests();
  }

  @Test
  public void testTap() throws Exception {
    runTapTest(tapTest);
  }
}
