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

import static org.yb.AssertionWrappers.assertEquals;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBParameterizedTestRunner;

/**
 * Applying an UPDATE to a table with a column that exists only on the
 * subscriber.
 *
 * The apply worker builds updatedCols from the columns the publisher actually
 * sent, excluding those with no remote counterpart, and YBCExecuteUpdate writes
 * only that set - so DocDB performs a partial update and the subscriber-only
 * column keeps its stored value, unless something local computes one for it.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionSubscriberOnlyColumn
    extends BasePgSubscriptionApplyTest {
  public TestPgSubscriptionSubscriberOnlyColumn(String replicaIdentity) {
    super(replicaIdentity);
  }

  @Test
  public void testUpdateOfTableWithSubscriberOnlyColumn() throws Exception {
    // t_indexed's secondary index also sends the UPDATE through the index
    // maintenance that compares the old and new rows.
    String[] tables = {"t_plain", "t_indexed", "t_trigger", "t_generated"};
    for (String table : tables) {
      exec(pubConn, "CREATE TABLE " + table + " (a int PRIMARY KEY, b int)");
      exec(pubConn, "ALTER TABLE " + table + " REPLICA IDENTITY " + replicaIdentity);
      exec(pubConn, "INSERT INTO " + table + " VALUES (1, 1)");

      if (table.equals("t_generated")) {
        exec(subConn, "CREATE TABLE " + table + " (a int PRIMARY KEY, b int, "
                      + "c int GENERATED ALWAYS AS (b * 10) STORED)");
        exec(subConn, "INSERT INTO " + table + " VALUES (1, 1)");
      } else {
        // c's default is deliberately not the value stored, so filling the
        // default is distinguishable from preserving the row.
        exec(subConn, "CREATE TABLE " + table + " (a int PRIMARY KEY, b int, c int DEFAULT 0)");
        exec(subConn, "INSERT INTO " + table + " VALUES (1, 1, 42)");
      }
    }
    exec(subConn, "CREATE INDEX ON t_indexed (b)");
    exec(subConn, "CREATE FUNCTION set_c() RETURNS trigger LANGUAGE plpgsql "
                  + "AS $$ BEGIN NEW.c := NEW.b * 10; RETURN NEW; END $$");
    exec(subConn, "CREATE TRIGGER trg BEFORE UPDATE ON t_trigger "
                  + "FOR EACH ROW EXECUTE FUNCTION set_c()");
    // Apply workers run with session_replication_role = replica, where only
    // REPLICA and ALWAYS triggers fire.
    exec(subConn, "ALTER TABLE t_trigger ENABLE REPLICA TRIGGER trg");
    createPubSub(tables);

    for (String table : tables) {
      exec(pubConn, "UPDATE " + table + " SET b = 7 WHERE a = 1");
      waitForSubscriberValue("SELECT b::text FROM " + table + " WHERE a = 1", "7");
    }
    checkC("t_plain", "42", "a column the publisher never sent must not be touched");
    checkC("t_indexed", "42", "a column the publisher never sent must not be touched");
    checkC("t_trigger", "70", "a BEFORE UPDATE trigger's assignment must be written");
    checkC("t_generated", "70", "a stored generated column must be recomputed and written");
  }

  private void checkC(String table, String want, String why) throws Exception {
    assertEquals(table + ": " + why, want,
                 scalar(subConn, "SELECT c::text FROM " + table + " WHERE a = 1"));
  }
}
