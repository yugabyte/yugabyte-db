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

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBParameterizedTestRunner;

/**
 * Table shapes on the subscriber: hash, range and mixed primary keys over several tablets,
 * partitioned tables (range, list, hash) with UPDATEs that move rows between partitions, a table
 * with no primary key under REPLICA IDENTITY FULL holding duplicate rows, and indexes on one
 * side only.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionConsistencyShapes
    extends BasePgSubscriptionSchemaConsistencyTest {

  public TestPgSubscriptionConsistencyShapes(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected TestPgSubscriptionConsistencyShapes(boolean pgPublisher, String replicaIdentity,
                                                String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  @Test
  public void testShapes() throws Exception {
    runMatrix(tables(false));
  }

  /**
   * The tables.  A colocated table takes neither HASH columns nor SPLIT, so colocated drops the
   * hash-sharded ones and the split clauses.
   */
  static List<Table> tables(boolean colocated) {
    List<Table> tables = new ArrayList<>();
    if (!colocated) {
      tables.add(hashKey());
      tables.add(mixedKey());
    }
    tables.addAll(Arrays.asList(rangeKey(colocated), descKey(colocated), rangePartitions(),
                                listPartitions(), hashPartitions(), noKey(), oneSideIndexes()));
    return tables;
  }

  static Table hashKey() {
    String rows = "INSERT INTO hk SELECT i, 'v' || i FROM generate_series(%d, %d) i";
    return new Table("hk")
        .ddl("CREATE TABLE hk (k int PRIMARY KEY, v text) SPLIT INTO 3 TABLETS",
             "CREATE INDEX hk_v ON hk (v)")
        .preload(series(rows, 1, 200))
        .stream(series(rows, 201, 260),
                "UPDATE hk SET v = v || 'u' WHERE k % 3 = 0",
                "UPDATE hk SET k = k + 1000 WHERE k % 10 = 1",
                "DELETE FROM hk WHERE k % 7 = 0")
        .probe("hk_v", "SELECT k FROM hk WHERE v IN ('v5', 'v6u', 'v1')");
  }

  static Table mixedKey() {
    String rows = "INSERT INTO mk SELECT i % 9, i, 'c' || (i % 4), 'v' || i "
        + "FROM generate_series(%d, %d) i";
    return new Table("mk")
        .ddl("CREATE TABLE mk (a int, b int, c text, v text, "
             + "PRIMARY KEY ((a) HASH, b ASC, c DESC)) SPLIT INTO 3 TABLETS")
        .preload(series(rows, 1, 150))
        .stream(series(rows, 151, 200),
                "UPDATE mk SET v = v || 'u' WHERE b % 3 = 0",
                "UPDATE mk SET a = a + 100 WHERE b % 10 = 1",
                "UPDATE mk SET c = 'moved' WHERE b % 10 = 2",
                "DELETE FROM mk WHERE b % 7 = 0")
        .probe("mk_pkey", "SELECT b, c FROM mk WHERE a = 4 AND b > 50");
  }

  static Table rangeKey(boolean colocated) {
    String rows = "INSERT INTO rk SELECT i, 'v' || (i % 17) FROM generate_series(%d, %d) i";
    return new Table("rk")
        .ddl("CREATE TABLE rk (k int, v text, PRIMARY KEY (k ASC))"
             + (colocated ? "" : " SPLIT AT VALUES ((100), (200))"),
             "CREATE INDEX rk_v ON rk (v DESC)")
        .preload(series(rows, 1, 300))
        .stream(series(rows, 301, 350),
                "UPDATE rk SET v = v || 'u' WHERE k % 3 = 0",
                // Moves rows between tablets.
                "UPDATE rk SET k = k + 1000 WHERE k % 10 = 1 AND k < 150",
                "DELETE FROM rk WHERE k % 7 = 0")
        .probe("rk_v", "SELECT k FROM rk WHERE v BETWEEN 'v12' AND 'v15'");
  }

  static Table descKey(boolean colocated) {
    String rows = "INSERT INTO rd SELECT chr(97 + i % 26) || i, i FROM generate_series(%d, %d) i";
    return new Table("rd")
        .ddl("CREATE TABLE rd (k text, v int, PRIMARY KEY (k DESC))"
             + (colocated ? "" : " SPLIT AT VALUES (('m'))"))
        .preload(series(rows, 1, 120))
        .stream(series(rows, 121, 160),
                "UPDATE rd SET v = -v WHERE v % 3 = 0",
                "UPDATE rd SET k = upper(k) WHERE v % 10 = 1",
                "DELETE FROM rd WHERE v % 7 = 0")
        .probe("rd_pkey", "SELECT k, v FROM rd WHERE k > 'p' AND k < 't'");
  }

  /** The replica identity of a partitioned table is its partitions'. */
  static Table rangePartitions() {
    String rows = "INSERT INTO pr SELECT i, '2020-01-01'::date + i * 7, 'v' || (i % 23) "
        + "FROM generate_series(%d, %d) i";
    return new Table("pr")
        .ddl("CREATE TABLE pr (k int, d date, v text, PRIMARY KEY (k, d)) PARTITION BY RANGE (d)",
             "CREATE TABLE pr_2020 PARTITION OF pr "
             + "FOR VALUES FROM ('2020-01-01') TO ('2021-01-01')",
             "CREATE TABLE pr_2021 PARTITION OF pr "
             + "FOR VALUES FROM ('2021-01-01') TO ('2022-01-01')",
             "CREATE TABLE pr_def PARTITION OF pr DEFAULT",
             "CREATE INDEX pr_v ON pr (v)")
        .alsoIdentity("pr_2020", "pr_2021", "pr_def")
        .preload(series(rows, 1, 120))
        .stream(series(rows, 121, 140),
                "UPDATE pr SET d = d + 365 WHERE k % 5 = 1",
                "UPDATE pr SET v = v || 'u' WHERE k % 5 = 2",
                "UPDATE pr SET k = k + 1000 WHERE k % 5 = 3",
                "DELETE FROM pr WHERE k % 5 = 4")
        .probe(null, "SELECT k, d FROM pr WHERE v = 'v17'");
  }

  static Table listPartitions() {
    String rows = "INSERT INTO pl SELECT i, (ARRAY['us', 'eu', 'uk', 'ap'])[1 + i % 4], "
        + "'v' || (i % 19) FROM generate_series(%d, %d) i";
    return new Table("pl")
        .ddl("CREATE TABLE pl (k int, region text, v text, PRIMARY KEY (k, region)) "
             + "PARTITION BY LIST (region)",
             "CREATE TABLE pl_us PARTITION OF pl FOR VALUES IN ('us')",
             "CREATE TABLE pl_eu PARTITION OF pl FOR VALUES IN ('eu', 'uk')",
             "CREATE TABLE pl_def PARTITION OF pl DEFAULT",
             "CREATE INDEX pl_v ON pl (v)")
        .alsoIdentity("pl_us", "pl_eu", "pl_def")
        .preload(series(rows, 1, 120))
        .stream(series(rows, 121, 140),
                "UPDATE pl SET region = 'us' WHERE k % 6 = 1 AND region <> 'us'",
                // Within one partition.
                "UPDATE pl SET region = 'uk' WHERE k % 6 = 2 AND region = 'eu'",
                "UPDATE pl SET v = v || 'u' WHERE k % 6 = 3",
                "UPDATE pl SET k = k + 1000 WHERE k % 6 = 4",
                "DELETE FROM pl WHERE k % 6 = 5")
        .probe(null, "SELECT k, region FROM pl WHERE v = 'v7'");
  }

  static Table hashPartitions() {
    String rows = "INSERT INTO ph SELECT i, 'v' || i, i % 13 FROM generate_series(%d, %d) i";
    return new Table("ph")
        .ddl("CREATE TABLE ph (k int PRIMARY KEY, v text, n int) PARTITION BY HASH (k)",
             "CREATE TABLE ph_0 PARTITION OF ph FOR VALUES WITH (MODULUS 3, REMAINDER 0)",
             "CREATE TABLE ph_1 PARTITION OF ph FOR VALUES WITH (MODULUS 3, REMAINDER 1)",
             "CREATE TABLE ph_2 PARTITION OF ph FOR VALUES WITH (MODULUS 3, REMAINDER 2)",
             "CREATE INDEX ph_n ON ph (n)")
        .alsoIdentity("ph_0", "ph_1", "ph_2")
        .preload(series(rows, 1, 120))
        .stream(series(rows, 121, 140),
                "UPDATE ph SET n = n + 100 WHERE k % 4 = 0",
                "UPDATE ph SET v = v || 'u' WHERE k % 4 = 1",
                "UPDATE ph SET k = k + 1000 WHERE k % 4 = 2",
                "DELETE FROM ph WHERE k % 9 = 0")
        .probe(null, "SELECT k FROM ph WHERE n = 5");
  }

  /**
   * No primary key, so REPLICA IDENTITY FULL whatever the test's identity; the subscriber finds
   * a row by all its columns.  Some rows are exact duplicates, and the ybctid-targeted DML changes
   * one of them only.
   */
  static Table noKey() {
    String oneDup = "ybctid = (SELECT ybctid FROM np WHERE b = 'dup' LIMIT 1)";
    String oneNull = "ybctid = (SELECT ybctid FROM np WHERE a IS NULL AND b IS NULL LIMIT 1)";
    return new Table("np")
        .ddl("CREATE TABLE np (a int, b text, c numeric)",
             "CREATE INDEX np_a ON np (a)")
        .identity("FULL")
        .preload("INSERT INTO np SELECT i % 20, 'b' || (i % 20), i % 3 "
                 + "FROM generate_series(1, 60) i",
                 "INSERT INTO np SELECT 1, 'dup', 1 FROM generate_series(1, 3)",
                 "INSERT INTO np VALUES (NULL, NULL, NULL), (NULL, NULL, NULL)")
        .stream("INSERT INTO np SELECT i % 20, 'b' || (i % 20), i % 3 "
                + "FROM generate_series(61, 80) i",
                "UPDATE np SET b = b || 'u' WHERE a = 3",
                "UPDATE np SET c = 5 WHERE " + oneDup,
                "DELETE FROM np WHERE " + oneDup,
                "UPDATE np SET b = 'was null' WHERE " + oneNull,
                "UPDATE np SET a = NULL WHERE a = 5",
                "DELETE FROM np WHERE a = 7")
        .probe("np_a", "SELECT a, b, c FROM np WHERE a = 1");
  }

  /** An index on the publisher only, and three on the subscriber only. */
  static Table oneSideIndexes() {
    String rows = "INSERT INTO ex SELECT i, i, 'b' || (i % 7) FROM generate_series(%d, %d) i";
    return new Table("ex")
        .ddl("CREATE TABLE ex (k int PRIMARY KEY, a int, b text)")
        .publisherDdl("CREATE INDEX ex_pub_a ON ex (a)")
        .subscriberDdl("CREATE INDEX ex_sub_b ON ex (b)",
                       "CREATE UNIQUE INDEX ex_sub_ab ON ex (a, b)",
                       "CREATE INDEX ex_sub_upper ON ex (upper(b))")
        .preload(series(rows, 1, 100))
        .stream(series(rows, 101, 130),
                "UPDATE ex SET b = b || 'u' WHERE k % 3 = 0",
                "UPDATE ex SET a = a + 1000 WHERE k % 4 = 0",
                "UPDATE ex SET k = k + 1000 WHERE k % 10 = 1",
                "DELETE FROM ex WHERE k % 7 = 0")
        .probe("ex_sub_b", "SELECT k FROM ex WHERE b = 'b3'")
        .probe("ex_sub_ab", "SELECT k, b FROM ex WHERE a IN (2, 1004)")
        .probe("ex_sub_upper", "SELECT k FROM ex WHERE upper(b) IN ('B3', 'B3U')");
  }
}
