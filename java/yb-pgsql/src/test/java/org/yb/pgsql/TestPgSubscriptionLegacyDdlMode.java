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

import java.sql.Statement;
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * Subscriptions require transactional DDL, object locking and invalidation
 * messages, so CREATE SUBSCRIPTION refuses to run without them.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionLegacyDdlMode extends BasePgSQLTest {
  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    toggleDDLMode(flagMap, true /* useLegacy */);
    appendToYsqlPgConf(flagMap, "yb_enable_pg_subscription=true");
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    toggleDDLMode(flagMap, true /* useLegacy */);
    return flagMap;
  }

  @Test
  public void testCreateSubscriptionRefused() throws Exception {
    try (Statement stmt = connection.createStatement()) {
      // connect = false: without the refusal this succeeds with no publisher.
      runInvalidQuery(stmt,
                      "CREATE SUBSCRIPTION s CONNECTION 'host=127.0.0.1 "
                      + "dbname=yugabyte' PUBLICATION p WITH (connect = false)",
                      "CREATE SUBSCRIPTION is unavailable");
    }
  }
}
