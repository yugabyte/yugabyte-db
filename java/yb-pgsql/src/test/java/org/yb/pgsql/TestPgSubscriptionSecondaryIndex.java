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
import static org.yb.AssertionWrappers.assertTrue;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBParameterizedTestRunner;
import org.yb.client.TestUtils;

/**
 * Secondary index maintenance on the apply path.
 *
 * A DocDB row write does not touch index entries, so the apply worker writes
 * them itself; these tests check them from the outside, by looking rows up
 * through the index, and by counting the index tablets' writes where an
 * index must be left alone.
 *
 * Split out of {@link TestPgSubscription} for runtime: every test method
 * recreates the mini-cluster, so a single class holding all of them runs up
 * against the per-class fork timeout.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionSecondaryIndex extends BasePgSubscriptionApplyTest {
  /** Per-tablet count of IntentsDB writes; one or more for each index touched. */
  private static final String INDEX_WRITES_METRIC = "intentsdb_rocksdb_write_self";

  public TestPgSubscriptionSecondaryIndex(String replicaIdentity) {
    super(replicaIdentity);
  }

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    flagMap.put("export_intentdb_metrics", "true");
    return flagMap;
  }

  /** Checks the ids the subscriber finds for a condition on an indexed column. */
  private void assertLookup(String condition, String... wantIds) throws Exception {
    List<List<String>> want = new ArrayList<>();
    for (String id : wantIds) {
      want.add(row(id));
    }
    assertEquals("ids WHERE " + condition, want,
                 fetchRows(subConn, "SELECT id FROM t WHERE " + condition));
  }

  /**
   * Under REPLICA IDENTITY DEFAULT the publisher omits the old tuple, so the
   * apply worker must fetch the local row to learn the old values of indexed
   * columns; deleting the old index entries with values taken from the new
   * tuple leaves the real old entries behind (stale index entries).
   */
  @Test
  public void testDmlMaintainsSecondaryIndexes() throws Exception {
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (id INT PRIMARY KEY, a TEXT, b INT, email TEXT UNIQUE)");
      stmt.execute("CREATE INDEX idx_a ON t (a)");
      stmt.execute("CREATE INDEX idx_b ON t (b)");
    });

    execOnPublisher("INSERT INTO t VALUES (1, 'foo', 100, 'alice@example.com')");
    execOnPublisher("INSERT INTO t VALUES (2, 'bar', 200, 'bob@example.com')");
    waitForRowCount("t", 2);
    assertLookup("a = 'foo'", "1");
    assertLookup("b = 100", "1");
    assertLookup("email = 'alice@example.com'", "1");

    // The old entries must be gone and the new ones present.
    execOnPublisher("UPDATE t SET a = 'baz', b = 300 WHERE id = 1");
    waitForRows("SELECT id, a, b FROM t WHERE id = 1", Arrays.asList(row("1", "baz", "300")));
    assertLookup("a = 'foo'");
    assertLookup("a = 'baz'", "1");
    assertLookup("b = 100");
    assertLookup("b = 300", "1");

    // A YB publisher streams a key change as DELETE+INSERT.  The apply path's
    // own key-change branch, YBCExecuteUpdateReplace, is reached by a single
    // key-changing UPDATE from a PostgreSQL publisher, or by a subscriber
    // trigger that changes the key: see testTriggerKeyChangeMovesRow.
    execOnPublisher("UPDATE t SET id = 3 WHERE id = 1");
    waitForRows("SELECT id FROM t", Arrays.asList(row("2"), row("3")));
    assertLookup("a = 'baz'", "3");
    assertLookup("b = 300", "3");
    assertLookup("email = 'alice@example.com'", "3");

    execOnPublisher("DELETE FROM t WHERE id = 3");
    waitForRowCount("t", 1);
    assertLookup("a = 'baz'");
    assertLookup("b = 300");
    assertLookup("email = 'alice@example.com'");
    assertLookup("a = 'bar'", "2");
  }

  private Map<String, Long> indexWrites(String... indexes) throws Exception {
    Map<String, Long> writes = new HashMap<>();
    for (String index : indexes) {
      writes.put(index, getTserverMetricCountForTable(INDEX_WRITES_METRIC, index));
    }
    return writes;
  }

  /**
   * Index writes once they stop changing.  Applying a transaction's intents
   * happens after its commit, so the counts can trail the row by a moment.
   */
  private Map<String, Long> settledIndexWrites(String... indexes) throws Exception {
    Map<String, Long> last = new HashMap<>();
    TestUtils.waitFor(() -> {
      Map<String, Long> now = indexWrites(indexes);
      boolean settled = now.equals(last);
      last.clear();
      last.putAll(now);
      return settled;
    }, TIMEOUT_MS, 1000);
    return last;
  }

  /**
   * A replicated UPDATE that read its old row writes only the indexes whose
   * columns changed, as an SQL UPDATE does.  REPLICA IDENTITY FULL makes a
   * YugabyteDB publisher send every column, not only the changed ones, so an
   * unchanged one has to be recognised by comparing values; the text column
   * checks that the comparison isn't thrown off by the message's 4-byte
   * varlena headers, where the stored row has 1-byte ones.
   *
   * The indexes exist on the subscriber only, under names of their own, so the
   * tablet metrics count the apply worker's writes and nothing else.
   */
  @Test
  public void testUpdateWritesOnlyChangedIndexes() throws Exception {
    exec(pubConn, "CREATE TABLE t (id INT PRIMARY KEY, n INT, s TEXT, other INT)");
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY FULL");
    exec(subConn, "CREATE TABLE t (id INT PRIMARY KEY, n INT, s TEXT, other INT)");
    exec(subConn, "CREATE INDEX sub_idx_n ON t (n)");
    exec(subConn, "CREATE INDEX sub_idx_s ON t (s)");
    createPubSub("t");

    execOnPublisher("INSERT INTO t VALUES (1, 10, 'abc', 0)");
    waitForRows("SELECT id, n, s, other FROM t",
                Arrays.asList(row("1", "10", "abc", "0")));
    Map<String, Long> before = settledIndexWrites("sub_idx_n", "sub_idx_s");

    // No indexed column changes: neither index may be written.
    execOnPublisher("UPDATE t SET other = 1 WHERE id = 1");
    waitForRows("SELECT id, n, s, other FROM t",
                Arrays.asList(row("1", "10", "abc", "1")));
    Map<String, Long> after = settledIndexWrites("sub_idx_n", "sub_idx_s");
    assertEquals("an UPDATE of an unindexed column must not write the int index",
                 before.get("sub_idx_n"), after.get("sub_idx_n"));
    assertEquals("an unchanged text value must not write its index",
                 before.get("sub_idx_s"), after.get("sub_idx_s"));

    // Only the text column changes: only its index is written.
    before = after;
    execOnPublisher("UPDATE t SET s = 'abd' WHERE id = 1");
    waitForRows("SELECT id, n, s, other FROM t",
                Arrays.asList(row("1", "10", "abd", "1")));
    after = settledIndexWrites("sub_idx_n", "sub_idx_s");
    assertEquals("an UPDATE of s must not write the index on n",
                 before.get("sub_idx_n"), after.get("sub_idx_n"));
    assertTrue("an UPDATE of s must write the index on s",
               after.get("sub_idx_s") > before.get("sub_idx_s"));

    // Only the int column changes: only its index is written.
    before = after;
    execOnPublisher("UPDATE t SET n = 11 WHERE id = 1");
    waitForRows("SELECT id, n, s, other FROM t",
                Arrays.asList(row("1", "11", "abd", "1")));
    after = settledIndexWrites("sub_idx_n", "sub_idx_s");
    assertTrue("an UPDATE of n must write the index on n",
               after.get("sub_idx_n") > before.get("sub_idx_n"));
    assertEquals("an UPDATE of n must not write the index on s",
                 before.get("sub_idx_s"), after.get("sub_idx_s"));

    // The index that was written resolves to the row's new value only.
    assertEquals(Arrays.asList(row("1")),
                 fetchRows(subConn, "SELECT id FROM t WHERE n = 11"));
    assertEquals(0, fetchRows(subConn, "SELECT id FROM t WHERE n = 10").size());
    assertEquals(Arrays.asList(row("1")),
                 fetchRows(subConn, "SELECT id FROM t WHERE s = 'abd'"));
    assertEquals(0, fetchRows(subConn, "SELECT id FROM t WHERE s = 'abc'").size());
  }

  /**
   * An UPDATE that keeps a text key is applied in place.  The stored key has a
   * 1-byte varlena header where the replicated one has 4; taken for a key
   * change, the UPDATE would delete and re-insert the row and every index
   * entry, writing the index on n.
   */
  @Test
  public void testUnchangedTextKeyUpdatesInPlace() throws Exception {
    exec(pubConn, "CREATE TABLE t (k TEXT PRIMARY KEY, n INT, other INT)");
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY " + replicaIdentity);
    exec(subConn, "CREATE TABLE t (k TEXT PRIMARY KEY, n INT, other INT)");
    exec(subConn, "CREATE INDEX sub_idx_kn ON t (n)");
    createPubSub("t");

    execOnPublisher("INSERT INTO t VALUES ('k1', 10, 0)");
    waitForRows("SELECT k, n, other FROM t", Arrays.asList(row("k1", "10", "0")));
    Map<String, Long> before = settledIndexWrites("sub_idx_kn");

    execOnPublisher("UPDATE t SET other = 1 WHERE k = 'k1'");
    waitForRows("SELECT k, n, other FROM t", Arrays.asList(row("k1", "10", "1")));
    Map<String, Long> after = settledIndexWrites("sub_idx_kn");
    assertEquals("an UPDATE that keeps the text key must not write the index on n",
                 before.get("sub_idx_kn"), after.get("sub_idx_kn"));
    exec(subConn, "SET enable_seqscan = off");
    assertEquals(Arrays.asList(row("k1")),
                 fetchRows(subConn, "SELECT k FROM t WHERE n = 10"));
  }

  /**
   * A subscriber BEFORE UPDATE trigger that changes the key turns a replicated
   * UPDATE into a key change, which YB applies as a delete of the old key plus
   * an insert of the new one: the ybctid is the row's DocDB key.  A YB
   * publisher never sends a key-changing UPDATE itself, so this is how one
   * reaches the apply path.  The new row must keep the subscriber-only column,
   * and the index must move with it.
   */
  @Test
  public void testTriggerKeyChangeMovesRow() throws Exception {
    exec(pubConn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT)");
    exec(pubConn, "ALTER TABLE t REPLICA IDENTITY DEFAULT");
    exec(subConn, "CREATE TABLE t (id INT PRIMARY KEY, val TEXT, extra INT DEFAULT 7)");
    exec(subConn, "CREATE INDEX t_val ON t (val)");
    createPubSub("t");

    execOnPublisher("INSERT INTO t VALUES (1, 'a')");
    waitForRows("SELECT id, val, extra FROM t", Arrays.asList(row("1", "a", "7")));
    exec(subConn, "UPDATE t SET extra = 42 WHERE id = 1");

    // Created after the local UPDATE, which it would otherwise rekey.
    exec(subConn, "CREATE FUNCTION t_rekey() RETURNS TRIGGER AS $$ "
                  + "BEGIN NEW.id := NEW.id + 100; RETURN NEW; END; $$ LANGUAGE plpgsql");
    exec(subConn, "CREATE TRIGGER t_rekey BEFORE UPDATE ON t "
                  + "FOR EACH ROW EXECUTE FUNCTION t_rekey()");
    exec(subConn, "ALTER TABLE t ENABLE ALWAYS TRIGGER t_rekey");

    execOnPublisher("UPDATE t SET val = 'b' WHERE id = 1");
    waitForRows("SELECT id, val, extra FROM t", Arrays.asList(row("101", "b", "42")));

    exec(subConn, "SET enable_seqscan = off");
    assertEquals(Arrays.asList(row("101")),
                 fetchRows(subConn, "SELECT id FROM t WHERE val = 'b'"));
    assertEquals(0, fetchRows(subConn, "SELECT id FROM t WHERE val = 'a'").size());
  }
}
