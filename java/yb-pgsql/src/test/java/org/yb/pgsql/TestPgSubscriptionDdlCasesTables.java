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

import org.junit.Ignore;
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

  @Test
  public void testColumns() throws Exception {
    runCases(
        onT("add column").run("ALTER TABLE t ADD COLUMN c INT",
                              "INSERT INTO t VALUES (11, 1, 'x', 5)"),
        onT("add column not null default").run(
            "ALTER TABLE t ADD COLUMN c INT NOT NULL DEFAULT 7",
            "INSERT INTO t (id) VALUES (11)"),
        onT("add column if not exists").run(
            "ALTER TABLE t ADD COLUMN IF NOT EXISTS a INT",
            "ALTER TABLE t ADD COLUMN IF NOT EXISTS c TEXT DEFAULT 'd'",
            "INSERT INTO t VALUES (11, 1, 'x', 'y')"),
        onT("several changes in one ALTER").run(
            "ALTER TABLE t ADD COLUMN c INT, ADD COLUMN d TEXT DEFAULT 'q', DROP COLUMN a",
            "INSERT INTO t VALUES (11, 'x', 1, 'y')"),
        onT("add stored generated column").run(
            "ALTER TABLE t ADD COLUMN g INT GENERATED ALWAYS AS (id * 2) STORED",
            "INSERT INTO t VALUES (11, 1, 'x')", "UPDATE t SET a = 3 WHERE id = 1")
            .stops("rewrites table c.t",
                   "ALTER TABLE t ADD COLUMN g INT GENERATED ALWAYS AS (id * 2) STORED",
                   "TRUNCATE t"),
        onT("add virtual generated column").run(
            "ALTER TABLE t ADD COLUMN g INT GENERATED ALWAYS AS (id * 2) VIRTUAL",
            "INSERT INTO t VALUES (11, 1, 'x')", "UPDATE t SET a = 3 WHERE id = 1"),
        onT("add column now()").run("ALTER TABLE t ADD COLUMN c TIMESTAMPTZ DEFAULT now()")
            .stops("is not immutable"),
        onT("add column random()").run("ALTER TABLE t ADD COLUMN c FLOAT8 DEFAULT random()")
            .stops("is not immutable", "ALTER TABLE t ADD COLUMN c FLOAT8 DEFAULT random()",
                   "TRUNCATE t"),
        onT("add serial column").run("ALTER TABLE t ADD COLUMN c SERIAL").stops("is serial"),
        onT("add identity column").run(
            "ALTER TABLE t ADD COLUMN c INT GENERATED ALWAYS AS IDENTITY")
            .stops("is an identity column"),
        onT("drop middle column").run("ALTER TABLE t DROP COLUMN a",
                                      "INSERT INTO t VALUES (11, 'x')"),
        onT("drop indexed column").run("CREATE INDEX t_a ON t (a)", "ALTER TABLE t DROP COLUMN a",
                                       "INSERT INTO t VALUES (11, 'x')"),
        onT("drop column cascade").run("CREATE VIEW v AS SELECT id, a FROM t",
                                       "ALTER TABLE t DROP COLUMN a CASCADE",
                                       "INSERT INTO t VALUES (11, 'x')"),
        onT("drop column and add it again").run(
            "ALTER TABLE t DROP COLUMN a", "ALTER TABLE t ADD COLUMN a TEXT",
            "INSERT INTO t VALUES (11, 'x', 'new')"),
        onT("rename column").run("ALTER TABLE t RENAME COLUMN a TO z",
                                 "INSERT INTO t (id, z) VALUES (11, 1)",
                                 "UPDATE t SET z = 9 WHERE id = 1"),
        ddl("swap two column names").setup(
            "CREATE TABLE t (id INT PRIMARY KEY, a INT, b INT)", "INSERT INTO t VALUES (1, 2, 3)")
            .run("ALTER TABLE t RENAME COLUMN a TO x", "ALTER TABLE t RENAME COLUMN b TO a",
                 "ALTER TABLE t RENAME COLUMN x TO b",
                 "INSERT INTO t (id, a, b) VALUES (2, 20, 30)",
                 "UPDATE t SET a = 5 WHERE id = 1"),
        onT("rename key column").run("ALTER TABLE t RENAME COLUMN id TO k",
                                     "INSERT INTO t (k, a) VALUES (11, 1)",
                                     "UPDATE t SET a = 9 WHERE k = 1"),
        onT("set and drop default and not null").run(
            "ALTER TABLE t ALTER COLUMN a SET DEFAULT 42", "INSERT INTO t (id) VALUES (11)",
            "ALTER TABLE t ALTER COLUMN a SET NOT NULL", "INSERT INTO t VALUES (12, 1, NULL)",
            "ALTER TABLE t ALTER COLUMN a DROP NOT NULL", "INSERT INTO t VALUES (13, NULL, NULL)",
            "ALTER TABLE t ALTER COLUMN a DROP DEFAULT", "INSERT INTO t (id) VALUES (14)"),
        onT("set statistics, storage and compression").run(
            "ALTER TABLE t ALTER COLUMN a SET STATISTICS 50", "INSERT INTO t VALUES (11, 1, 'x')"));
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

  @Test
  public void testConstraints() throws Exception {
    runCases(
        onT("check").run("ALTER TABLE t ADD CONSTRAINT t_c CHECK (a > 0)",
                         "INSERT INTO t VALUES (11, 1, 'x')",
                         "ALTER TABLE t RENAME CONSTRAINT t_c TO t_c2",
                         "ALTER TABLE t DROP CONSTRAINT t_c2",
                         "INSERT INTO t VALUES (12, -1, 'x')"),
        onT("check not valid, then validate").run(
            "INSERT INTO t VALUES (11, -1, 'x')",
            "ALTER TABLE t ADD CONSTRAINT t_c CHECK (a > 0) NOT VALID",
            "DELETE FROM t WHERE id = 11", "ALTER TABLE t VALIDATE CONSTRAINT t_c",
            "INSERT INTO t VALUES (12, 1, 'x')"),
        onT("unique").run("ALTER TABLE t ADD CONSTRAINT t_u UNIQUE (a)",
                          "INSERT INTO t VALUES (11, 1, 'x')",
                          "ALTER TABLE t DROP CONSTRAINT t_u",
                          "INSERT INTO t VALUES (12, 1, 'x')"),
        onT("unnamed unique").run("ALTER TABLE t ADD UNIQUE (a)", "ALTER TABLE t ADD UNIQUE (b, a)",
                                  "INSERT INTO t VALUES (11, 1, 'x')",
                                  "ALTER TABLE t DROP CONSTRAINT t_a_key"),
        onT("unique using index").run("CREATE UNIQUE INDEX t_u ON t (a)",
                                      "ALTER TABLE t ADD CONSTRAINT t_uc UNIQUE USING INDEX t_u",
                                      "INSERT INTO t VALUES (11, 1, 'x')"),
        onT("foreign key").run("CREATE TABLE f (id INT PRIMARY KEY, t_id INT)",
                               "INSERT INTO f VALUES (1, 1)",
                               "ALTER TABLE f ADD CONSTRAINT f_fk FOREIGN KEY (t_id) "
                               + "REFERENCES t (id) ON DELETE CASCADE",
                               "INSERT INTO f VALUES (2, 2)", "DELETE FROM t WHERE id = 2",
                               "ALTER TABLE f DROP CONSTRAINT f_fk"),
        onT("foreign key not valid, then validate").run(
            "CREATE TABLE f (id INT PRIMARY KEY, t_id INT)", "INSERT INTO f VALUES (1, 1)",
            "ALTER TABLE f ADD CONSTRAINT f_fk FOREIGN KEY (t_id) REFERENCES t (id) NOT VALID",
            "ALTER TABLE f VALIDATE CONSTRAINT f_fk", "INSERT INTO f VALUES (2, 2)"),
        onT("exclusion of nulls and named keys").run(
            "CREATE TABLE u (id INT CONSTRAINT my_key PRIMARY KEY, "
            + "x INT UNIQUE NULLS NOT DISTINCT)", "INSERT INTO u VALUES (1, NULL)"));
  }

  @Test
  public void testRenamesAndTableSettings() throws Exception {
    runCases(
        onT("rename table").run("ALTER TABLE t RENAME TO t2", "INSERT INTO t2 VALUES (11, 1, 'x')",
                                "UPDATE t2 SET a = 9 WHERE id = 1", "DELETE FROM t2 WHERE id = 2"),
        onT("rename table, then use the old name again").run(
            "ALTER TABLE t RENAME TO t_old", "CREATE TABLE t (id INT PRIMARY KEY, z TEXT)",
            "INSERT INTO t VALUES (1, 'new')", "INSERT INTO t_old VALUES (11, 1, 'old')"),
        onT("swap two tables").run(
            "CREATE TABLE s (id INT PRIMARY KEY, a INT, b TEXT)",
            "INSERT INTO s VALUES (1, 1, 's')",
            "BEGIN", "ALTER TABLE t RENAME TO x", "ALTER TABLE s RENAME TO t",
            "ALTER TABLE x RENAME TO s", "COMMIT", "INSERT INTO t VALUES (21, 1, 'was s')",
            "INSERT INTO s VALUES (22, 1, 'was t')", "UPDATE s SET a = 0 WHERE id = 3"),
        onT("set schema").run("CREATE SCHEMA c2", "ALTER TABLE t SET SCHEMA c2",
                              "INSERT INTO c2.t VALUES (11, 1, 'x')",
                              "UPDATE c2.t SET a = 9 WHERE id = 1").cleanup("DROP SCHEMA c2 "
                              + "CASCADE"),
        onT("rename schema").run("ALTER SCHEMA c RENAME TO c3", "SET search_path = c3",
                                 "INSERT INTO c3.t VALUES (11, 1, 'x')",
                                 "UPDATE c3.t SET a = 9 WHERE id = 1",
                                 "DELETE FROM c3.t WHERE id = 2").cleanup("DROP SCHEMA c3 CASCADE"),
        onT("owner").run("ALTER TABLE t OWNER TO owner1", "INSERT INTO t VALUES (11, 1, 'x')"),
        onT("replica identity full").run("ALTER TABLE t REPLICA IDENTITY FULL",
                                         "UPDATE t SET a = 9 WHERE id = 1",
                                         "DELETE FROM t WHERE id = 2"),
        onT("replica identity default").run("ALTER TABLE t REPLICA IDENTITY DEFAULT",
                                            "UPDATE t SET a = 9 WHERE id = 1",
                                            "DELETE FROM t WHERE id = 2"),
        onT("replica identity nothing").run("ALTER TABLE t REPLICA IDENTITY NOTHING",
                                            "INSERT INTO t VALUES (11, 1, 'x')"),
        onT("row level security").run("ALTER TABLE t ENABLE ROW LEVEL SECURITY",
                                      "CREATE POLICY p ON t USING (a > 10)",
                                      "INSERT INTO t VALUES (11, 1, 'x')",
                                      "ALTER POLICY p ON t RENAME TO p2",
                                      "ALTER TABLE t FORCE ROW LEVEL SECURITY",
                                      "INSERT INTO t VALUES (12, 1, 'x')", "DROP POLICY p2 ON t",
                                      "ALTER TABLE t DISABLE ROW LEVEL SECURITY"));
  }

  @Test
  public void testCreateAndDropTable() throws Exception {
    runCases(
        ddl("common types").run(
            "CREATE TABLE y (id BIGINT PRIMARY KEY, a SMALLINT, b REAL, c FLOAT8, d NUMERIC(9, 3), "
            + "e CHAR(5), f BYTEA, g DATE, h TIME, i TIMESTAMP, j TIMESTAMPTZ, k INTERVAL, l UUID, "
            + "m JSON, n JSONB, o INT[], p TEXT[], q INET, r BOOLEAN, s MONEY, t BIT(3), u POINT, "
            + "v INT4RANGE, w TIMETZ, x TSVECTOR, z XML)",
            "INSERT INTO y VALUES (1, 2, 1.5, 2.5, 3.25, 'ab', '\\x01ff', '2026-01-02', '03:04', "
            + "'2026-01-02 03:04', '2026-01-02 03:04+05', '1 day 2 hours', "
            + "'5b5a2b1e-0000-4000-8000-000000000001', '{\"a\": 1}', '{\"b\": [1, 2]}', '{1,2}', "
            + "'{x,NULL,\"y z\"}', '10.0.0.1/8', true, 12.34, B'101', '(1,2)', '[1,5)', "
            + "'03:04+05', 'a fat cat', '<a/>')", "INSERT INTO y (id) VALUES (2)"),
        ddl("no key").run("CREATE TABLE n (a INT, b TEXT)",
                          "INSERT INTO n VALUES (1, 'x'), (1, 'x')"),
        onT("if not exists").run("CREATE TABLE IF NOT EXISTS t (other INT)",
                                 "CREATE TABLE IF NOT EXISTS n (id INT PRIMARY KEY)",
                                 "INSERT INTO n VALUES (1)", "INSERT INTO t VALUES (11, 1, 'x')"),
        onT("like including all").run(
            "CREATE INDEX t_ab ON t (a, b)", "CREATE TABLE l (LIKE t INCLUDING ALL, extra INT)",
            "INSERT INTO l VALUES (1, 1, 'x', 5)"),
        ddl("identity, serial and generated columns").run(
            "CREATE TABLE s (id SERIAL PRIMARY KEY, i INT GENERATED BY DEFAULT AS IDENTITY, "
            + "g INT GENERATED ALWAYS AS (i + 1) STORED, w TIMESTAMPTZ DEFAULT now())",
            "INSERT INTO s DEFAULT VALUES", "INSERT INTO s DEFAULT VALUES"),
        ddl("split into tablets").run(
            "CREATE TABLE h (id INT, PRIMARY KEY (id HASH)) SPLIT INTO 3 TABLETS",
            "CREATE TABLE r (id INT, PRIMARY KEY (id ASC)) SPLIT AT VALUES ((10), (20))",
            "INSERT INTO h VALUES (1), (15), (25)", "INSERT INTO r VALUES (1), (15), (25)"),
        ddl("unlogged").run("CREATE UNLOGGED TABLE ul (id INT PRIMARY KEY)",
                            "INSERT INTO ul VALUES (1)"),
        ddl("inheritance").run("CREATE TABLE p (id INT PRIMARY KEY, a INT)",
                               "CREATE TABLE ch (b INT, PRIMARY KEY (id)) INHERITS (p)",
                               "INSERT INTO ch VALUES (1, 2, 3)", "ALTER TABLE p ADD COLUMN z INT",
                               "INSERT INTO ch (id, z) VALUES (2, 4)"),
        onT("create table as").run("CREATE TABLE ca AS SELECT * FROM t",
                                   "INSERT INTO ca VALUES (11, 1, 'x')"),
        onT("create table as with no data").run("CREATE TABLE ca AS SELECT * FROM t WITH NO DATA",
                                                "INSERT INTO ca VALUES (11, 1, 'x')"),
        onT("create table as if not exists").run(
            "CREATE TABLE IF NOT EXISTS ca AS SELECT id FROM t",
            "CREATE TABLE IF NOT EXISTS ca AS SELECT id FROM t", "INSERT INTO ca VALUES (11)"),
        onT("select into").run("SELECT id, b INTO si FROM t WHERE id < 4",
                               "INSERT INTO si VALUES (11, 'x')"),
        onT("create table as in a transaction").run(
            "BEGIN", "INSERT INTO t VALUES (11, 1, 'x')", "CREATE TABLE ca AS SELECT * FROM t",
            "UPDATE t SET a = 5 WHERE id = 11", "INSERT INTO ca VALUES (12, 1, 'x')",
            "CREATE TABLE c.cb (i, w) AS SELECT id, b FROM ca", "COMMIT",
            "INSERT INTO cb VALUES (13, 'y')"),
        onT("create table as that fails").run(
            FAILS + "CREATE TABLE ca AS SELECT 1 / (id - 1) AS x FROM t",
            FAILS + "CREATE TABLE t AS SELECT 1 AS id", "INSERT INTO t VALUES (11, 1, 'x')"),
        onT("temporary table as").run("CREATE TEMP TABLE tt AS SELECT id FROM t",
                                      "INSERT INTO t SELECT id + 100, 1, 'x' FROM tt"),
        onT("create table as from a temporary table").run(
            "CREATE TEMP TABLE tt AS SELECT id FROM t", "CREATE TABLE ca AS SELECT id FROM tt",
            "INSERT INTO ca VALUES (11)").stops("both temporary and permanent objects"),
        onT("drop table").run("INSERT INTO t VALUES (11, 1, 'x')", "DROP TABLE t"),
        onT("drop several, one missing").run("CREATE TABLE t2 (id INT PRIMARY KEY)",
                                             "INSERT INTO t2 VALUES (1)",
                                             "DROP TABLE IF EXISTS t, t2, missing"),
        onT("drop a missing table").run("DROP TABLE IF EXISTS missing",
                                        "INSERT INTO t VALUES (11, 1, 'x')"),
        onT("drop table cascade").run("CREATE VIEW v AS SELECT * FROM t",
                                      "CREATE TABLE f (id INT PRIMARY KEY REFERENCES t (id))",
                                      "INSERT INTO f VALUES (1)", "DROP TABLE t CASCADE",
                                      "INSERT INTO f VALUES (99)"),
        onT("drop and create again").run("DROP TABLE t",
                                         "CREATE TABLE t (id INT PRIMARY KEY, n TEXT)",
                                         "INSERT INTO t VALUES (1, 'new')"));
  }

  @Test
  public void testColocation() throws Exception {
    runCases(
        ddl("explicit colocation id outside a colocated database").run(
            "CREATE TABLE co (id INT PRIMARY KEY) WITH (colocation = false)",
            "INSERT INTO co VALUES (1)"),
        ddl("colocated table").colocated().run(
            // The publisher loses the first rows, until its tserver refreshes the stream's tables.
            "CREATE TABLE t (id INT PRIMARY KEY, a INT)", "SELECT pg_sleep(5)",
            "INSERT INTO t VALUES (1, 1)",
            "ALTER TABLE t ADD COLUMN b INT DEFAULT 2", "CREATE INDEX i ON t (a)",
            "INSERT INTO t VALUES (2, 2, 3)", FAILS + "TRUNCATE t"),
        ddl("table outside the colocation group").colocated().run(
            "CREATE TABLE t (id INT PRIMARY KEY) WITH (colocation = false)",
            "INSERT INTO t VALUES (1)"),
        ddl("create and drop a colocated table").colocated().run(
            "CREATE TABLE t (id INT PRIMARY KEY)", "INSERT INTO t VALUES (1)", "DROP TABLE t"),
        ddl("create and drop a colocated table in one transaction").colocated().run(
            "BEGIN", "CREATE TABLE t (id INT PRIMARY KEY)", "DROP TABLE t", "COMMIT"),
        ddl("create and drop a colocated table while disabled").colocated().lagging().run(
            "CREATE TABLE t (id INT PRIMARY KEY)", "INSERT INTO t VALUES (1)", "DROP TABLE t"),
        // Without a published table in the tablegroup before the slot, the publisher never gets
        // past the creation of the first one.
        ddl("table in a tablegroup").publication(
            "FOR ALL TABLES", "CREATE SCHEMA c", "CREATE TABLEGROUP tg",
            "CREATE TABLE c.used (id INT PRIMARY KEY) TABLEGROUP tg").run(
            "CREATE TABLE t (id INT PRIMARY KEY) TABLEGROUP tg", "SELECT pg_sleep(5)",
            "INSERT INTO t VALUES (1)"),
        ddl("create and drop a table in a tablegroup").publication(
            "FOR ALL TABLES", "CREATE SCHEMA c", "CREATE TABLEGROUP tg",
            "CREATE TABLE c.used (id INT PRIMARY KEY) TABLEGROUP tg").run(
            "CREATE TABLE t (id INT PRIMARY KEY) TABLEGROUP tg", "INSERT INTO t VALUES (1)",
            "DROP TABLE t"),
        // Tablegroup commands fire no event triggers, so nothing is captured.
        ddl("create and drop a tablegroup").run("CREATE TABLEGROUP tg2", "DROP TABLEGROUP tg2"));
  }

  private static final String[] PARTITIONED = {
      "CREATE TABLE p (id INT, k INT, v TEXT, PRIMARY KEY (id, k)) PARTITION BY RANGE (k)",
      "CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10)",
      "CREATE TABLE p2 PARTITION OF p FOR VALUES FROM (10) TO (20)",
      "INSERT INTO p VALUES (1, 1, 'a'), (2, 11, 'b')"};

  private static DdlCase[] partitionCases(String publication, String suffix) {
    return new DdlCase[] {
        ddl("create partitioned table" + suffix).publication(publication).run(PARTITIONED),
        ddl("add a leaf" + suffix).publication(publication).setup(PARTITIONED).run(
            "CREATE TABLE p3 PARTITION OF p FOR VALUES FROM (20) TO (30)",
            "INSERT INTO p VALUES (3, 21, 'c')", "UPDATE p SET v = 'z' WHERE id = 3"),
        ddl("list, hash and default partitions" + suffix).publication(publication).run(
            "CREATE TABLE l (id INT, k TEXT) PARTITION BY LIST (k)",
            "CREATE TABLE l1 PARTITION OF l FOR VALUES IN ('a', 'b')",
            "CREATE TABLE ld PARTITION OF l DEFAULT",
            "CREATE TABLE h (id INT) PARTITION BY HASH (id)",
            "CREATE TABLE h0 PARTITION OF h FOR VALUES WITH (MODULUS 2, REMAINDER 0)",
            "CREATE TABLE h1 PARTITION OF h FOR VALUES WITH (MODULUS 2, REMAINDER 1)",
            "INSERT INTO l VALUES (1, 'a'), (2, 'zz')", "INSERT INTO h VALUES (1), (2), (3)"),
        ddl("sub-partitions" + suffix).publication(publication).setup(PARTITIONED).run(
            "CREATE TABLE p3 PARTITION OF p FOR VALUES FROM (20) TO (40) PARTITION BY RANGE (k)",
            "CREATE TABLE p31 PARTITION OF p3 FOR VALUES FROM (20) TO (30)",
            "INSERT INTO p VALUES (3, 21, 'c')"),
        ddl("attach" + suffix).publication(publication).setup(PARTITIONED).run(
            "CREATE TABLE a (id INT, k INT NOT NULL, v TEXT, PRIMARY KEY (id, k))",
            "INSERT INTO a VALUES (4, 31, 'before')",
            "ALTER TABLE p ATTACH PARTITION a FOR VALUES FROM (30) TO (40)",
            "INSERT INTO p VALUES (5, 32, 'after')", "UPDATE p SET v = 'z' WHERE id = 4"),
        ddl("detach" + suffix).publication(publication).setup(PARTITIONED).run(
            "ALTER TABLE p DETACH PARTITION p2", "INSERT INTO p2 VALUES (6, 12, 'alone')",
            "UPDATE p2 SET v = 'z' WHERE id = 2", "INSERT INTO p VALUES (7, 2, 'x')"),
        ddl("drop a leaf" + suffix).publication(publication).setup(PARTITIONED).run(
            "DROP TABLE p2", "INSERT INTO p VALUES (7, 2, 'x')"),
        ddl("add a column to the parent" + suffix).publication(publication).setup(PARTITIONED).run(
            "ALTER TABLE p ADD COLUMN n INT DEFAULT 3", "INSERT INTO p VALUES (7, 2, 'x', 4)"),
        ddl("index on the parent" + suffix).publication(publication).setup(PARTITIONED).run(
            "CREATE INDEX p_v ON p (v)", "INSERT INTO p VALUES (7, 2, 'x')",
            "CREATE TABLE p3 PARTITION OF p FOR VALUES FROM (20) TO (30)",
            "INSERT INTO p VALUES (3, 21, 'c')"),
        ddl("truncate the parent and a leaf" + suffix).publication(publication).setup(PARTITIONED)
            .run("TRUNCATE p1", "INSERT INTO p VALUES (7, 2, 'x')", "TRUNCATE p",
                 "INSERT INTO p VALUES (8, 3, 'y')"),
        ddl("move a row to another partition" + suffix).publication(publication).setup(PARTITIONED)
            .run("UPDATE p SET k = 12 WHERE id = 1", "ALTER TABLE p ADD COLUMN n INT",
                 "UPDATE p SET k = 3 WHERE id = 1")};
  }

  @Test
  public void testPartitions() throws Exception {
    runCases(partitionCases("FOR ALL TABLES", ""));
  }

  @Test
  public void testPublishViaPartitionRoot() throws Exception {
    runCases(partitionCases("FOR ALL TABLES WITH (publish_via_partition_root = true)",
                            " via root"));
  }

  @Test
  public void testTruncate() throws Exception {
    runCases(
        onT("truncate").run("TRUNCATE t", "INSERT INTO t VALUES (1, 1, 'x')"),
        onT("truncate an empty table").run("CREATE TABLE e (id INT PRIMARY KEY)", "TRUNCATE e",
                                           "INSERT INTO e VALUES (1)"),
        onT("truncate several").run("CREATE TABLE t2 (id INT PRIMARY KEY)",
                                    "INSERT INTO t2 VALUES (1)", "TRUNCATE t, t2",
                                    "INSERT INTO t2 VALUES (1)",
                                    "INSERT INTO t VALUES (1, 1, 'x')"),
        onT("truncate cascade").run("CREATE TABLE f (id INT PRIMARY KEY REFERENCES t (id))",
                                    "INSERT INTO f VALUES (1)", "TRUNCATE t CASCADE",
                                    "INSERT INTO t VALUES (1, 1, 'x')", "INSERT INTO f VALUES (1)"),
        ddl("truncate restart identity").setup("CREATE TABLE s (id SERIAL PRIMARY KEY, a INT)",
                                               "INSERT INTO s (a) VALUES (1), (2)").run(
            "TRUNCATE s RESTART IDENTITY", "INSERT INTO s (a) VALUES (3)"),
        onT("truncate an indexed table").run("CREATE INDEX t_a ON t (a)", "TRUNCATE t",
                                             "INSERT INTO t VALUES (1, 1, 'x')"));
  }

  private static final String[] TABLE_WITHOUT_KEY = {
      "CREATE SCHEMA c", "CREATE TABLE c.k (a INT, b INT)",
      "ALTER TABLE c.k REPLICA IDENTITY FULL"};

  @Test
  public void testReplicaIdentityWithoutKey() throws Exception {
    runCases(ddl("update and delete without a key")
        .publication("FOR ALL TABLES", TABLE_WITHOUT_KEY).run(
            "INSERT INTO k VALUES (1, 10), (2, 20), (3, 30)", "UPDATE k SET b = 11 WHERE a = 1",
            "DELETE FROM k WHERE a = 2"));
  }

  @Ignore("The slot forgets the replica identity at a new storage table (#35978)")
  @Test
  public void testRewritesWithoutKey() throws Exception {
    runCases(
        ddl("truncate without a key").publication("FOR ALL TABLES", TABLE_WITHOUT_KEY).run(
            "INSERT INTO k VALUES (9, 90)", "TRUNCATE k",
            "INSERT INTO k VALUES (1, 10), (2, 20), (3, 30)", "UPDATE k SET b = 11 WHERE a = 1",
            "DELETE FROM k WHERE a = 2"),
        ddl("type change of an empty table without a key")
            .publication("FOR ALL TABLES", TABLE_WITHOUT_KEY).run(
                "ALTER TABLE k ALTER COLUMN b TYPE BIGINT",
                "INSERT INTO k VALUES (1, 10), (2, 20), (3, 30)",
                "UPDATE k SET b = 11 WHERE a = 1", "DELETE FROM k WHERE a = 2"));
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

  /** Publication commands inside a transaction with rows, and with the other commands around. */
  @Test
  public void testPublicationChanges() throws Exception {
    String[] both = {"CREATE SCHEMA c", "CREATE TABLE c.t (id INT PRIMARY KEY, a INT)",
                     "CREATE TABLE c.u (id INT PRIMARY KEY, a INT)"};
    runCases(
        ddl("add a table between rows").publication("FOR TABLE c.t", both).run(
            "BEGIN", "INSERT INTO t VALUES (1, 1)", "ALTER PUBLICATION pub ADD TABLE u",
            "INSERT INTO t VALUES (2, 1)", "COMMIT", "INSERT INTO u VALUES (1, 1)"),
        ddl("create, add and insert in one transaction").publication("FOR TABLE c.t", both).run(
            "BEGIN", "CREATE TABLE n (id INT PRIMARY KEY)", "INSERT INTO t VALUES (1, 1)",
            "ALTER PUBLICATION pub ADD TABLE n", "INSERT INTO t VALUES (2, 1)",
            "INSERT INTO n VALUES (1)", "COMMIT", "INSERT INTO n VALUES (2)"),
        ddl("drop a table between rows").publication("FOR TABLE c.t, c.u", both).run(
            "INSERT INTO u VALUES (1, 1)", "BEGIN", "INSERT INTO t VALUES (1, 1)",
            "ALTER PUBLICATION pub DROP TABLE u", "INSERT INTO t VALUES (2, 1)", "COMMIT",
            "INSERT INTO t VALUES (3, 1)", "DROP TABLE u"),
        ddl("set the tables between rows").publication("FOR TABLE c.t", both).run(
            "BEGIN", "INSERT INTO t VALUES (1, 1)", "ALTER PUBLICATION pub SET TABLE t, u, "
            + "public.marker, public.gate, " + DDL_QUEUE, "INSERT INTO t VALUES (2, 1)", "COMMIT",
            "INSERT INTO u VALUES (1, 1)"),
        ddl("add a table, rolled back").publication("FOR TABLE c.t", both).run(
            "BEGIN", "INSERT INTO t VALUES (1, 1)", "ALTER PUBLICATION pub ADD TABLE u",
            "ROLLBACK", "INSERT INTO t VALUES (2, 1)"),
        ddl("add a table with a row filter").publication("FOR TABLE c.t", both).run(
            "ALTER PUBLICATION pub ADD TABLE u WHERE (id > 1)", "INSERT INTO t VALUES (1, 1)")
            .stops("has a row filter or a column list"),
        // YugabyteDB does not support schemas in a publication.
        ddl("add a schema").publication("FOR TABLE c.t", both).run(
            FAILS + "ALTER PUBLICATION pub ADD TABLES IN SCHEMA c",
            "INSERT INTO t VALUES (1, 1)"));
  }
}
