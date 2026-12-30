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
import org.yb.YBTestRunner;
import org.yb.client.TestUtils;

/**
 * Applying an UPDATE that omits columns, under REPLICA IDENTITY CHANGE with the
 * yboutput plugin.
 *
 * Under CHANGE, the publisher sends only the columns that the UPDATE changed,
 * and yboutput marks the others as unchanged ('u').  This is the only way the
 * apply worker can get such a column from a YB publisher.  pgoutput rejects
 * CHANGE, and the subscriber always creates pgoutput slots, so the test creates
 * the slot itself and uses create_slot = false.
 *
 * An omitted column must keep its stored value.
 */
@RunWith(value = YBTestRunner.class)
public class TestPgSubscriptionYbOutputChange
    extends BasePgSubscriptionApplyTest {
  private static final String SLOT = "yb_change_slot";

  /** No secondary index. */
  private static final String PLAIN = "t_plain";
  /** Secondary index on the subscriber. */
  private static final String INDEXED = "t_indexed";
  /** The omitted column is NOT NULL on the subscriber. */
  private static final String NOT_NULL = "t_not_null";

  /**
   * Publishes tables under REPLICA IDENTITY CHANGE and subscribes to them
   * through a yboutput slot (see the class comment).
   */
  private void subscribeUnderChange(String options, String... tables) throws Exception {
    for (String table : tables) {
      // CHANGE is the YB default; set it explicitly so the test states what it
      // exercises.  Under it an UPDATE sends only the columns it touched.
      exec(pubConn, "ALTER TABLE " + table + " REPLICA IDENTITY CHANGE");
    }
    exec(pubConn, "CREATE PUBLICATION " + PUB_NAME + " FOR TABLE " + String.join(", ", tables));
    scalar(pubConn, "SELECT slot_name FROM pg_create_logical_replication_slot('"
                    + SLOT + "', 'yboutput', yb_lsn_type => 'HYBRID_TIME')");
    assertEquals("the slot must be using the yboutput plugin", "yboutput",
                 scalar(pubConn, "SELECT plugin FROM pg_replication_slots "
                                 + "WHERE slot_name = '" + SLOT + "'"));
    exec(subConn, createSubscriptionSql(
        SUB_NAME, PUB_NAME,
        "copy_data = false, create_slot = false, slot_name = '" + SLOT + "'"
        + options));
    waitForTablesReady(tables.length);
  }

  /** Waits until b of row 1 is want, or the apply has failed; returns b. */
  private String waitForBOrApplyError(String table, String want) throws Exception {
    String query = "SELECT b::text FROM " + table + " WHERE a = 1";
    TestUtils.waitFor(() -> want.equals(scalar(subConn, query)) || applyErrorCount() > 0,
                      TIMEOUT_MS, POLL_INTERVAL_MS);
    return scalar(subConn, query);
  }

  /**
   * The omitted column of t_not_null is NOT NULL.  The worker must read the
   * stored row, or it would check the constraint against a NULL and fail.
   */
  @Test
  public void testOmittedColumnKeepsStoredValue() throws Exception {
    String[] tables = {PLAIN, INDEXED, NOT_NULL};
    for (String table : tables) {
      exec(pubConn, "CREATE TABLE " + table + " (a int PRIMARY KEY, b int, c int)");
      exec(pubConn, "INSERT INTO " + table + " VALUES (1, 1, 42)");
      exec(subConn, "CREATE TABLE " + table + " (a int PRIMARY KEY, b int, c int"
                    + (table.equals(NOT_NULL) ? " NOT NULL)" : ")"));
      // The publisher has 42 here.  After the UPDATE, 99 means that c was
      // omitted and kept its value, 42 means that it was sent, and NULL means
      // that it was applied as a NULL.
      exec(subConn, "INSERT INTO " + table + " VALUES (1, 1, 99)");
    }
    exec(subConn, "CREATE INDEX ON " + INDEXED + " (b)");
    subscribeUnderChange("", tables);

    // Touches b only, so c is omitted from the message rather than sent.
    for (String table : tables) {
      exec(pubConn, "UPDATE " + table + " SET b = 7 WHERE a = 1");
      assertEquals("the UPDATE of " + table + " must apply", "7", waitForBOrApplyError(table, "7"));
      assertEquals("the omitted column of " + table + " must keep its stored value", "99",
                   scalar(subConn, "SELECT c::text FROM " + table + " WHERE a = 1"));
    }
  }

  /**
   * A CHECK on an omitted column must see the stored value, so the worker must
   * read the row.  Here the stored value fails the CHECK, as it would on PG.  A
   * NULL would pass it.
   */
  @Test
  public void testCheckSeesStoredValueOfOmittedColumn() throws Exception {
    exec(pubConn, "CREATE TABLE " + PLAIN + " (a int PRIMARY KEY, b int, c int)");
    exec(pubConn, "INSERT INTO " + PLAIN + " VALUES (1, 1, 5)");
    exec(subConn, "CREATE TABLE " + PLAIN + " (a int PRIMARY KEY, b int, c int, "
                  + "CHECK (b < c))");
    exec(subConn, "INSERT INTO " + PLAIN + " VALUES (1, 1, 5)");
    subscribeUnderChange(", disable_on_error = true", PLAIN);

    exec(pubConn, "UPDATE " + PLAIN + " SET b = 10 WHERE a = 1");
    String enabled = "SELECT subenabled::text FROM pg_subscription "
                     + "WHERE subname = '" + SUB_NAME + "'";
    String b = "SELECT b::text FROM " + PLAIN + " WHERE a = 1";
    TestUtils.waitFor(() -> "false".equals(scalar(subConn, enabled))
                            || "10".equals(scalar(subConn, b)),
                      TIMEOUT_MS, POLL_INTERVAL_MS);
    assertEquals("the CHECK must have rejected the UPDATE", "1", scalar(subConn, b));
    assertEquals("the rejected UPDATE must disable the subscription", "false",
                 scalar(subConn, enabled));
  }
}
