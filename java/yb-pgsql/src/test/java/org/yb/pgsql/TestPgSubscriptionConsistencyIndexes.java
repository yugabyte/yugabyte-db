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

import java.util.Arrays;
import java.util.List;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBParameterizedTestRunner;

/**
 * Index types on the subscriber: lsm (hash, ASC, DESC, unique, partial, expression, INCLUDE,
 * multi-column), ybgin (jsonb_ops, jsonb_path_ops, arrays, tsvector, pg_trgm) and ybhnsw.  Each
 * UPDATE changes the columns of a different set of indexes, so that an index the apply path
 * leaves stale shows up in its probe.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionConsistencyIndexes
    extends BasePgSubscriptionSchemaConsistencyTest {

  public TestPgSubscriptionConsistencyIndexes(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected TestPgSubscriptionConsistencyIndexes(boolean pgPublisher, String replicaIdentity,
                                                 String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  @Test
  public void testIndexes() throws Exception {
    runMatrix(tables(false));
  }

  /**
   * The tables.  A colocated table takes neither HASH columns nor SPLIT, so colocated drops them:
   * its hash indexes are range indexes there.
   */
  static List<Table> tables(boolean colocated) {
    return Arrays.asList(lsm(colocated), gin(), vector(colocated));
  }

  static Table lsm(boolean colocated) {
    String hash = colocated ? "" : " HASH";
    String rows = "INSERT INTO lsm SELECT i, i % 10, 'B' || (i % 13), i, 'd' || i, "
        + "CASE WHEN i % 9 = 0 THEN NULL ELSE i END, 'f' FROM generate_series(%d, %d) i";
    return new Table("lsm")
        .ddl("CREATE TABLE lsm (k int PRIMARY KEY, a int, b text, c int, d text, e int, f text)",
             "CREATE INDEX lsm_a_hash ON lsm (a" + hash + ")",
             "CREATE INDEX lsm_b_asc ON lsm (b ASC)",
             "CREATE INDEX lsm_c_desc ON lsm (c DESC)",
             "CREATE UNIQUE INDEX lsm_d_uniq ON lsm (d)",
             "CREATE INDEX lsm_part ON lsm (a ASC) WHERE c > 50",
             "CREATE INDEX lsm_expr ON lsm (lower(b))",
             "CREATE INDEX lsm_incl ON lsm (c ASC) INCLUDE (b, e)",
             "CREATE INDEX lsm_multi ON lsm ("
             + (colocated ? "a, c" : "(a, c) HASH") + ", b DESC)",
             "CREATE UNIQUE INDEX lsm_uniq_multi ON lsm (e ASC, c DESC)")
        .preload(series(rows, 1, 100))
        .stream(series(rows, 101, 130),
                "UPDATE lsm SET a = a + 1 WHERE k % 4 = 0",
                "UPDATE lsm SET b = 'Z' || b WHERE k % 4 = 1",
                // Moves rows out of lsm_part's predicate.
                "UPDATE lsm SET c = c - 60 WHERE k % 4 = 2",
                "UPDATE lsm SET f = 'g' WHERE k % 4 = 3",
                "UPDATE lsm SET d = d || 'x' WHERE k % 6 = 0",
                "UPDATE lsm SET e = NULL WHERE k % 10 = 1",
                "UPDATE lsm SET k = k + 1000 WHERE k % 10 = 7",
                "DELETE FROM lsm WHERE k % 5 = 0")
        .probe("lsm_a_hash", "SELECT k FROM lsm WHERE a = 3")
        .probe("lsm_b_asc", "SELECT k, b FROM lsm WHERE b >= 'B5'")
        .probeIndexOnly("lsm_b_asc", "SELECT b FROM lsm WHERE b >= 'B5'")
        .probe("lsm_c_desc", "SELECT k, c FROM lsm WHERE c < 40")
        .probe("lsm_d_uniq", "SELECT k FROM lsm WHERE d IN ('d6x', 'd7', 'd12', 'd12x')")
        .probe("lsm_part", "SELECT k FROM lsm WHERE a < 5 AND c > 50")
        .probe("lsm_expr", "SELECT k FROM lsm WHERE lower(b) IN ('b3', 'zb3')")
        .probeIndexOnly("lsm_incl", "SELECT c, b, e FROM lsm WHERE c BETWEEN 10 AND 70")
        .probe("lsm_multi", "SELECT k FROM lsm WHERE a = 3 AND c = 13")
        .probeIndexOnly("lsm_uniq_multi", "SELECT e, c FROM lsm WHERE e > 50");
  }

  static Table gin() {
    String rows = "INSERT INTO gin SELECT i, "
        + "jsonb_build_object('a', i % 10, 'c', jsonb_build_object('d', 'x' || i)) "
        + "|| CASE WHEN i % 2 = 1 THEN '{\"odd\": true}'::jsonb ELSE '{}'::jsonb END, "
        + "ARRAY[i % 7, i % 11], ARRAY['t' || (i % 5)], "
        + "to_tsvector('english', 'row ' || i || ' jumps over the lazy dog'), "
        + "'body text ' || md5(i::text), 'f' FROM generate_series(%d, %d) i";
    return new Table("gin")
        .needs("pg_trgm")
        .ddl("CREATE TABLE gin (k int PRIMARY KEY, j jsonb, arr int[], tags text[], "
             + "doc tsvector, body text, f text)",
             "CREATE INDEX gin_j ON gin USING ybgin (j)",
             "CREATE INDEX gin_jp ON gin USING ybgin (j jsonb_path_ops)",
             "CREATE INDEX gin_arr ON gin USING ybgin (arr)",
             "CREATE INDEX gin_tags ON gin USING ybgin (tags)",
             "CREATE INDEX gin_doc ON gin USING ybgin (doc)",
             "CREATE INDEX gin_trgm ON gin USING ybgin (body gin_trgm_ops)")
        .preload(series(rows, 1, 60),
                 "INSERT INTO gin (k) VALUES (900), (901)",
                 "INSERT INTO gin VALUES (902, '{}', '{}', '{}', '', '', 'f')")
        .stream(series(rows, 61, 80),
                "UPDATE gin SET j = j || '{\"a\": 5}' WHERE k % 4 = 0",
                "UPDATE gin SET j = j - 'odd' WHERE k % 4 = 1",
                "UPDATE gin SET arr = array_append(arr, 3), tags = tags || 't2'::text "
                + "WHERE k % 4 = 2",
                "UPDATE gin SET doc = to_tsvector('english', 'replaced text 7 lazy'), "
                + "body = 'other body ' || k WHERE k % 4 = 3",
                "UPDATE gin SET f = 'g' WHERE k % 3 = 0",
                "UPDATE gin SET k = k + 1000 WHERE k % 10 = 9",
                "UPDATE gin SET j = NULL, arr = NULL WHERE k % 11 = 0",
                "UPDATE gin SET j = '{\"a\": 5}', arr = '{3}', tags = '{t2}', doc = 'lazi 7', "
                + "body = 'c4ca42' WHERE k = 900",
                "DELETE FROM gin WHERE k % 5 = 0")
        .probe("gin_j", "SELECT k FROM gin WHERE j @> '{\"a\": 5}'")
        .probe("gin_j", "SELECT k FROM gin WHERE j ? 'odd'")
        .probe("gin_jp", "SELECT k FROM gin WHERE j @> '{\"c\": {\"d\": \"x7\"}}'")
        .probe("gin_arr", "SELECT k FROM gin WHERE arr @> ARRAY[3]")
        .probe("gin_tags", "SELECT k FROM gin WHERE tags @> ARRAY['t2']")
        .probe("gin_doc", "SELECT k FROM gin WHERE doc @@ 'lazi & 7'::tsquery")
        .probe("gin_trgm", "SELECT k FROM gin WHERE body LIKE '%c4ca42%'");
  }

  /** ybhnsw takes a table of one tablet only. */
  static Table vector(boolean colocated) {
    String rows = "INSERT INTO vec SELECT i, "
        + "ARRAY[sin(i), cos(i), sin(2 * i), cos(3 * i)]::real[]::vector, 't' || i "
        + "FROM generate_series(%d, %d) i";
    String query = "'[0.1, 0.2, 0.3, 0.4]'";
    return new Table("vec")
        .needs("vector")
        .ddl("CREATE TABLE vec (k int PRIMARY KEY, v vector(4), tag text)"
             + (colocated ? "" : " SPLIT INTO 1 TABLETS"),
             "CREATE INDEX vec_l2 ON vec USING ybhnsw (v vector_l2_ops)",
             "CREATE INDEX vec_cos ON vec USING ybhnsw (v vector_cosine_ops)",
             "CREATE INDEX vec_ip ON vec USING ybhnsw (v vector_ip_ops)")
        .preload(series(rows, 1, 60),
                 "INSERT INTO vec VALUES (100, NULL, 'null')")
        .stream(series(rows, 61, 80),
                "UPDATE vec SET v = ARRAY[cos(k), sin(k), cos(2 * k), sin(3 * k)]::real[]::vector "
                + "WHERE k % 4 = 0",
                "UPDATE vec SET tag = tag || '!' WHERE k % 4 = 1",
                "UPDATE vec SET k = k + 1000 WHERE k % 10 = 3",
                "UPDATE vec SET v = NULL WHERE k = 2",
                "UPDATE vec SET v = " + query + " WHERE k = 100",
                "DELETE FROM vec WHERE k % 5 = 0")
        .probeTopK("vec_l2", "SELECT k FROM vec ORDER BY v <-> " + query + " LIMIT 10")
        .probeTopK("vec_cos", "SELECT k FROM vec ORDER BY v <=> " + query + " LIMIT 10")
        .probeTopK("vec_ip", "SELECT k FROM vec ORDER BY v <#> " + query + " LIMIT 10");
  }
}
