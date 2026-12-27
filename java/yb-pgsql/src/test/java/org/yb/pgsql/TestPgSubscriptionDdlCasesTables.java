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

/** Replicated DDL on tables: columns, constraints, rewrites, renames, partitions, TRUNCATE. */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionDdlCasesTables extends BasePgSubscriptionDdlCasesTest {
  public TestPgSubscriptionDdlCasesTables(String mode) {
    super(mode);
  }

  private static final String[] T = {
      "CREATE TABLE t (id INT PRIMARY KEY, a INT, b TEXT)",
      "INSERT INTO t SELECT g, g * 10, 'r' || g FROM generate_series(1, 5) g"};

  private static DdlCase onT(String name) {
    return ddl(name).setup(T);
  }

  /**
   * The publisher sends the rows a rewrite copies again, as inserts, so the subscriber stops at a
   * rewrite of a table with rows.  Resuming by hand means making the change and emptying the table.
   */
  @Test
  public void testTypeChanges() throws Exception {
    String[] v = {"CREATE TABLE t (id INT PRIMARY KEY, v VARCHAR(10), n INT)",
                  "CREATE INDEX t_v ON t (v)",
                  "INSERT INTO t SELECT g, 'v' || g, g FROM generate_series(1, 5) g"};
    runCases(
        ddl("widen varchar").setup(v).run("ALTER TABLE t ALTER COLUMN v TYPE VARCHAR(20)",
                                          "INSERT INTO t VALUES (11, 'longer than ten', 1)"),
        ddl("varchar to text").setup(v).run("ALTER TABLE t ALTER COLUMN v TYPE TEXT",
                                            "INSERT INTO t VALUES (11, 'longer than ten', 1)"),
        ddl("int to bigint").setup(v).run("ALTER TABLE t ALTER COLUMN n TYPE BIGINT",
                                          "INSERT INTO t VALUES (11, 'x', 5000000000)",
                                          "UPDATE t SET n = 7 WHERE id = 1",
                                          "DELETE FROM t WHERE id = 2")
            .stops("rewrites table c.t", "ALTER TABLE t ALTER COLUMN n TYPE BIGINT", "TRUNCATE t"),
        ddl("type change with USING").setup(v).run(
            "ALTER TABLE t ALTER COLUMN n TYPE TEXT USING 'n' || n::text",
            "INSERT INTO t VALUES (11, 'x', 'y')", "UPDATE t SET n = 'z' WHERE id = 1",
            "DELETE FROM t WHERE id = 2")
            .stops("rewrites table c.t",
                   "ALTER TABLE t ALTER COLUMN n TYPE TEXT USING 'n' || n::text", "TRUNCATE t"),
        ddl("type change of an indexed column").setup(v).run(
            "ALTER TABLE t ALTER COLUMN v TYPE INT USING length(v)",
            "INSERT INTO t VALUES (11, 9, 1)", "UPDATE t SET v = 7 WHERE id = 1")
            .stops("rewrites table c.t",
                   "ALTER TABLE t ALTER COLUMN v TYPE INT USING length(v)", "TRUNCATE t"),
        ddl("type change of the key").setup(v).run("ALTER TABLE t ALTER COLUMN id TYPE BIGINT",
                                                   "INSERT INTO t VALUES (5000000000, 'x', 1)",
                                                   "UPDATE t SET n = 7 WHERE id = 1")
            .stops("rewrites table c.t",
                   "ALTER TABLE t ALTER COLUMN id TYPE BIGINT", "TRUNCATE t"),
        ddl("type change without a key").setup("CREATE TABLE t (a INT, b INT)",
                                               "INSERT INTO t VALUES (1, 1), (2, 2)").run(
            "ALTER TABLE t ALTER COLUMN b TYPE BIGINT", "INSERT INTO t VALUES (3, 3)")
            .stops("rewrites table c.t", "ALTER TABLE t ALTER COLUMN b TYPE BIGINT", "TRUNCATE t"),
        ddl("type change after rows in one transaction").setup(v).run(
            "BEGIN", "INSERT INTO t VALUES (6, 'x', 6)",
            "ALTER TABLE t ALTER COLUMN n TYPE BIGINT", "INSERT INTO t VALUES (7, 'y', 7)",
            "COMMIT")
            .stops("rewrites table c.t"),
        ddl("two type changes").setup(v).run("ALTER TABLE t ALTER COLUMN n TYPE BIGINT",
                                             "ALTER TABLE t ALTER COLUMN n TYPE TEXT",
                                             "INSERT INTO t VALUES (11, 'x', 'y')")
            .stops("rewrites table c.t"),
        ddl("type change of an empty table").setup("CREATE TABLE t (id INT PRIMARY KEY, n INT)")
            .run("ALTER TABLE t ALTER COLUMN n TYPE BIGINT", "INSERT INTO t VALUES (1, 1)",
                 "UPDATE t SET n = 5000000000"));
  }

  @Test
  public void testPrimaryKeyChanges() throws Exception {
    runCases(
        ddl("add primary key").setup("CREATE TABLE t (id INT NOT NULL, a INT)",
                                     "INSERT INTO t VALUES (1, 1), (2, 2)").run(
            "ALTER TABLE t ADD PRIMARY KEY (id)", "INSERT INTO t VALUES (3, 3)",
            "UPDATE t SET a = 9 WHERE id = 1", "DELETE FROM t WHERE id = 2")
            .stops("rewrites table c.t", "ALTER TABLE t ADD PRIMARY KEY (id)", "TRUNCATE t"),
        ddl("add a primary key to an empty table").setup("CREATE TABLE t (id INT NOT NULL, a INT)")
            .run("ALTER TABLE t ADD PRIMARY KEY (id)", "INSERT INTO t VALUES (1, 1), (2, 2)",
                 "UPDATE t SET a = 9 WHERE id = 1"),
        onT("drop primary key").run("ALTER TABLE t DROP CONSTRAINT t_pkey",
                                    "INSERT INTO t VALUES (11, 1, 'x')")
            .stops("rewrites table c.t", "ALTER TABLE t DROP CONSTRAINT t_pkey", "TRUNCATE t"),
        onT("change the primary key").run("ALTER TABLE t DROP CONSTRAINT t_pkey",
                                          "ALTER TABLE t ADD PRIMARY KEY (a)",
                                          "INSERT INTO t VALUES (11, 1, 'x')",
                                          "UPDATE t SET b = 'z' WHERE a = 10")
            .stops("rewrites table c.t"),
        onT("change the primary key in one transaction").run(
            "BEGIN", "ALTER TABLE t DROP CONSTRAINT t_pkey", "ALTER TABLE t ADD PRIMARY KEY (a)",
            "COMMIT", "INSERT INTO t VALUES (11, 1, 'x')", "UPDATE t SET b = 'z' WHERE a = 10")
            .stops("rewrites table c.t"));
  }

  /** Membership when the publication does not publish every table. */
  @Test
  public void testNarrowPublications() throws Exception {
    String[] both = {"CREATE SCHEMA c", "CREATE TABLE c.t (id INT PRIMARY KEY, a INT)"};
    String[] partitioned = {
        "CREATE SCHEMA c",
        "CREATE TABLE c.p (id INT, k INT, PRIMARY KEY (id, k)) PARTITION BY RANGE (k)",
        "CREATE TABLE c.p1 PARTITION OF c.p FOR VALUES FROM (0) TO (10)"};
    String createA = "CREATE TABLE a (id INT, k INT, PRIMARY KEY (id, k))";
    String createLeaf = "CREATE TABLE p2 PARTITION OF p FOR VALUES FROM (10) TO (20)";
    String attachLeaf = "ALTER TABLE p ATTACH PARTITION a FOR VALUES FROM (10) TO (20)";
    runCases(
        ddl("create, insert, then add to the publication").publication("FOR TABLE c.t", both).run(
            "CREATE TABLE n (id INT PRIMARY KEY)", "INSERT INTO n VALUES (1)",
            "ALTER PUBLICATION pub ADD TABLE n", "INSERT INTO n VALUES (2)"),
        ddl("create, never add to the publication").publication("FOR TABLE c.t", both).run(
            "CREATE TABLE n (id INT PRIMARY KEY)", "INSERT INTO t VALUES (1, 1)"),
        ddl("add a leaf to a published partitioned table").publication(
            "FOR TABLE c.p", partitioned).run(
            "INSERT INTO p VALUES (1, 1)", createLeaf, "INSERT INTO p VALUES (2, 11)",
            "ALTER PUBLICATION pub ADD TABLE p2", "INSERT INTO p VALUES (3, 12)").stops(
            "does not send the rows of table \"c.p2\"", createLeaf),
        ddl("attach a leaf to a published partitioned table").publication(
            "FOR TABLE c.p", partitioned).run(
            createA, "INSERT INTO a VALUES (1, 11)", attachLeaf, "INSERT INTO p VALUES (2, 12)",
            "ALTER PUBLICATION pub ADD TABLE a", "INSERT INTO p VALUES (3, 13)").stops(
            "does not send the rows of table \"c.a\"", attachLeaf),
        // The publisher answers as of now, when the partition is no longer one.
        ddl("add and detach a leaf while disabled").publication(
            "FOR TABLE c.p", partitioned).lagging().run(
            createLeaf, "INSERT INTO p VALUES (2, 11)", "ALTER TABLE p DETACH PARTITION p2").stops(
            "does not send the rows of table \"c.p2\""),
        ddl("attach and detach a leaf while disabled").publication(
            "FOR TABLE c.p", partitioned).lagging().run(
            createA, attachLeaf, "INSERT INTO p VALUES (2, 12)",
            "ALTER TABLE p DETACH PARTITION a").stops(
            "does not send the rows of table \"c.a\""),
        ddl("attach a leaf that is published by itself").publication(
            "FOR TABLE c.p, c.a", "CREATE SCHEMA c", partitioned[1], partitioned[2],
            "CREATE TABLE c.a (id INT, k INT, PRIMARY KEY (id, k))").run(
            "INSERT INTO a VALUES (1, 11)", attachLeaf, "INSERT INTO p VALUES (2, 12)"),
        ddl("drop a table from the publication and add it again").publication(
            "FOR TABLE c.t", both).run(
            "INSERT INTO t VALUES (1, 1)", "ALTER PUBLICATION pub DROP TABLE t",
            "TRUNCATE t", "ALTER PUBLICATION pub ADD TABLE t", "INSERT INTO t VALUES (2, 1)"));
  }
}
