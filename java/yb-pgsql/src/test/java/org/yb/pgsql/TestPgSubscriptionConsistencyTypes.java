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
 * Column types through the subscriber: one wide table with a column of every type and an lsm
 * index on each type lsm can index, keys of enum, uuid, domain, numeric and float8 values, and
 * large values.  NULLs, numeric and float8 edge values and multi-row UPDATEs are in all of them.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionConsistencyTypes
    extends BasePgSubscriptionSchemaConsistencyTest {

  public TestPgSubscriptionConsistencyTypes(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected TestPgSubscriptionConsistencyTypes(boolean pgPublisher, String replicaIdentity,
                                               String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  @Test
  public void testTypes() throws Exception {
    runMatrix(tables());
  }

  /** The tables, which also run in a colocated database (Colocated). */
  static List<Table> tables() {
    return Arrays.asList(wideTypes(), typeKeys(), numericKeys(), numericScale(), largeValues());
  }

  /** Rows from to to of ty, every column set. */
  private static String tyRows(int from, int to) {
    return "INSERT INTO ty (k, j, js, ts, u, m, b, vb, x, ci, h, e, d, c, ai, at, r, tr, n, f8, "
        + "by, pt, ln, ls, bx, pa, pg, cr) "
        + "SELECT i, "
        + "jsonb_build_object('a', i, 'b', ARRAY[i, i + 1], "
        + "                   'c', jsonb_build_object('d', 'x' || i)), "
        + "json_build_object('a', i, 'z', 'y'), "
        + "to_tsvector('english', 'row number ' || i || ' jumps over the lazy dog'), "
        + "md5(i::text)::uuid, "
        + "(i * 1.25)::numeric::money, "
        + "(i % 256)::bit(8), "
        + "(i % 1024)::bit(10)::varbit, "
        + "xmlparse(content '<r id=\"' || i || '\"><v>' || i || '</v></r>'), "
        + "'MiXeD' || i, "
        + "hstore(ARRAY['k' || i, 'v'], ARRAY['x', i::text]), "
        + "(ARRAY['sad', 'ok', 'happy']::mood[])[1 + i % 3], "
        + "i + 1, "
        + "ROW(i, 'p' || i)::pair, "
        + "ARRAY[i, NULL, -i], "
        + "ARRAY['a' || i, '', NULL, 'quote\"s'], "
        + "int4range(i, i + 10), "
        + "tstzrange('2020-01-01 00:00:00+00'::timestamptz + i * interval '1 hour', NULL), "
        + "(CASE i % 5 WHEN 0 THEN '1e+120' WHEN 1 THEN '1e-30' "
        + "  WHEN 2 THEN '-123456789012345678901234567890.123456789' "
        + "  ELSE ((i::float8 / 7)::numeric)::text END)::numeric, "
        + "(CASE i % 5 WHEN 0 THEN 'Infinity' WHEN 1 THEN '-0' WHEN 2 THEN 'NaN' "
        + "  ELSE (i / 3.0)::text END)::float8, "
        + "decode(md5(i::text), 'hex'), "
        + "point(i, -i), line(point(0, i), point(1, i + 1)), lseg(point(i, 0), point(0, i)), "
        + "box(point(i, i), point(0, 0)), path(polygon(box(point(i, i), point(0, 0)))), "
        + "polygon(box(point(i, i), point(0, 0))), circle(point(i, i), i + 1) "
        + "FROM generate_series(" + from + ", " + to + ") i";
  }

  /**
   * ty has a column of every type.  lsm cannot index bit, varbit, composites, citext, ranges,
   * arrays, jsonb, hstore or the geometric types; those are covered by the row comparison, and
   * jsonb and citext by expression indexes.
   */
  static Table wideTypes() {
    return new Table("ty")
        .needs("citext", "hstore")
        .ddl("CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy')",
             "CREATE DOMAIN posint AS int CHECK (VALUE > 0)",
             "CREATE TYPE pair AS (a int, b text)",
             "CREATE TABLE ty (k int PRIMARY KEY, j jsonb, js json, ts tsvector, u uuid, m money, "
             + "b bit(8), vb varbit(16), x xml, ci citext, h hstore, e mood, d posint, c pair, "
             + "ai int[], at text[], r int4range, tr tstzrange, n numeric, f8 float8, by bytea, "
             + "pt point, ln line, ls lseg, bx box, pa path, pg polygon, cr circle)",
             "CREATE INDEX ty_u ON ty (u)",
             "CREATE INDEX ty_m ON ty (m ASC)",
             "CREATE INDEX ty_e ON ty (e)",
             "CREATE INDEX ty_d ON ty (d ASC)",
             "CREATE INDEX ty_n ON ty (n ASC)",
             "CREATE INDEX ty_f8 ON ty (f8 DESC)",
             "CREATE INDEX ty_by ON ty (by)",
             "CREATE INDEX ty_ja ON ty ((j ->> 'a'))",
             "CREATE INDEX ty_ci ON ty (lower(ci::text)) INCLUDE (u)")
        .preload(tyRows(1, 40),
                 "INSERT INTO ty (k) SELECT i FROM generate_series(901, 903) i")
        .stream(tyRows(41, 60),
                // Indexed columns.
                "UPDATE ty SET u = md5((k * 7)::text)::uuid, n = -n, e = 'happy', d = d + 100, "
                + "m = m + '$1' WHERE k % 4 = 0",
                // Unindexed columns.
                "UPDATE ty SET x = xmlparse(content '<u/>'), pt = point(0, 0), "
                + "js = '{\"u\": [1, 2]}', c = ROW(-k, NULL), at = ARRAY[NULL]::text[], "
                + "ts = to_tsvector('simple', 'updated'), h = h || hstore('new', NULL), "
                + "r = 'empty', tr = '(,)', pg = polygon(circle(point(0, 0), 1)), "
                + "ln = line(point(0, 0), point(1, 1)), b = ~b, vb = vb || B'1' "
                + "WHERE k % 4 = 1",
                // Columns under expression indexes.
                "UPDATE ty SET j = j || '{\"a\": \"changed\"}', ci = upper(ci::text) "
                + "WHERE k % 4 = 2",
                "UPDATE ty SET k = k + 1000 WHERE k % 10 = 3",
                "UPDATE ty SET j = NULL, u = NULL, n = NULL, f8 = NULL, b = NULL, by = NULL, "
                + "bx = NULL, ai = NULL WHERE k % 7 = 0",
                "UPDATE ty SET j = '{\"a\": 6}', n = 0, f8 = 'NaN', u = md5('null')::uuid, "
                + "e = 'sad', ai = '{}', h = '', x = xmlparse(content '') WHERE k = 901",
                "DELETE FROM ty WHERE k % 5 = 0 OR k = 902")
        .probe("ty_u", "SELECT k, u FROM ty WHERE u = md5('6')::uuid")
        .probe("ty_m", "SELECT k, m FROM ty WHERE m > '$20'")
        .probe("ty_e", "SELECT k FROM ty WHERE e = 'ok'")
        .probe("ty_d", "SELECT k, d FROM ty WHERE d BETWEEN 5 AND 30")
        .probe("ty_n", "SELECT k, n FROM ty WHERE n < 1")
        .probe("ty_f8", "SELECT k, f8 FROM ty WHERE f8 > 5")
        .probe("ty_by", "SELECT k FROM ty WHERE by = decode(md5('6'), 'hex')")
        .probe("ty_ja", "SELECT k FROM ty WHERE j ->> 'a' IN ('6', 'changed')")
        .probe("ty_ci", "SELECT k, u FROM ty WHERE lower(ci::text) IN ('mixed6', 'mixed9')");
  }

  /** A key of uuid, enum and domain columns. */
  static Table typeKeys() {
    String rows = "INSERT INTO typk SELECT md5((i % 7)::text)::uuid, "
        + "(ARRAY['sad', 'ok', 'happy']::mood[])[1 + i % 3], i, 'v' || i "
        + "FROM generate_series(%d, %d) i";
    return new Table("typk")
        .ddl("CREATE TABLE typk (u uuid, e mood, d posint, val text, "
             + "PRIMARY KEY (u, e ASC, d DESC))")
        .preload(series(rows, 1, 40))
        .stream(series(rows, 41, 50),
                "UPDATE typk SET e = 'happy' WHERE d % 6 = 1 AND e <> 'happy'",
                "UPDATE typk SET val = val || '!' WHERE d % 3 = 0",
                "UPDATE typk SET u = md5('moved')::uuid WHERE d % 9 = 2",
                "DELETE FROM typk WHERE d % 8 = 0")
        .probe("typk_pkey", "SELECT d, val FROM typk WHERE u = md5('3')::uuid AND e = 'sad'");
  }

  /** A range key over numeric and float8 edge values, -0 and NaN among them. */
  static Table numericKeys() {
    return new Table("numk")
        .ddl("CREATE TABLE numk (n numeric, f float8, val text, PRIMARY KEY (n ASC, f DESC))")
        .preload("INSERT INTO numk SELECT n::numeric, f::float8, n || '/' || f "
                 + "FROM unnest(ARRAY['-1e+120', '-123456789012345678901234567890.123456789', "
                 + "'-1', '-1e-30', '0', '1e-30', '0.1', '1', '12345678901234567890', "
                 + "'1e+120']) n, "
                 + "unnest(ARRAY['-Infinity', '-1.5', '0', '1.5', 'Infinity', 'NaN']) f")
        .stream("UPDATE numk SET val = 'u' WHERE f = 'NaN'",
                "UPDATE numk SET n = n + 0.5 WHERE f = 0",
                "DELETE FROM numk WHERE f = '-Infinity'",
                "INSERT INTO numk VALUES (2.5, '-0', 'negative zero'), "
                + "(0.000000000000000000000000000000000000001, 'NaN', 'tiny')")
        .probe("numk_pkey", "SELECT n, f FROM numk WHERE n BETWEEN -1 AND 1 AND f > 0");
  }

  /**
   * Numerics with trailing zeros, which YugabyteDB does not store: '2.000' reads back as 2.  The
   * same on both sides of a YugabyteDB publisher; a PostgreSQL one keeps them.  ty avoids them.
   */
  static Table numericScale() {
    return new Table("nscale")
        .ddl("CREATE TABLE nscale (k int PRIMARY KEY, n numeric, n4 numeric(10, 4))")
        .preload("INSERT INTO nscale VALUES (1, '2.000', '1.1'), (2, '0.50', '2'), "
                 + "(3, '100.0', '0'), (4, '1e+3', NULL)")
        .stream("INSERT INTO nscale VALUES (5, '7.70', '3.3')",
                "UPDATE nscale SET n = n * 1.0 WHERE k = 2",
                "DELETE FROM nscale WHERE k = 3")
        .knownFailure((identity, buffer, postgres) -> postgres
            ? "YugabyteDB drops a numeric's trailing zeros on storage, so the publisher's 2.000 "
              + "reads back as 2 on the subscriber; not the subscriber's code"
            : null);
  }

  /**
   * Values of a few hundred KB, which PostgreSQL would TOAST.  The UPDATE of small alone is the
   * one where a PostgreSQL publisher sends the large columns as unchanged.
   */
  static Table largeValues() {
    String rows = "INSERT INTO big SELECT i, i, repeat(md5(i::text), 8000), "
        + "decode(repeat(md5(i::text), 6000), 'hex'), "
        + "(SELECT jsonb_agg(jsonb_build_object('n', g, 's', md5((g + i)::text))) "
        + " FROM generate_series(1, 2000) g) "
        + "FROM generate_series(%d, %d) i";
    return new Table("big")
        .ddl("CREATE TABLE big (k int PRIMARY KEY, small int, t text, b bytea, j jsonb)",
             "CREATE INDEX big_t ON big (md5(t))")
        .preload(series(rows, 1, 6))
        .stream(series(rows, 7, 8),
                "UPDATE big SET small = small + 100 WHERE k IN (1, 2)",
                "UPDATE big SET t = t || 'tail' WHERE k = 3",
                "UPDATE big SET b = NULL, j = j || '[1]' WHERE k = 4",
                "UPDATE big SET k = 100 WHERE k = 5",
                "DELETE FROM big WHERE k = 6")
        .probe("big_t", "SELECT k, small FROM big WHERE md5(t) = md5(repeat(md5('2'), 8000))");
  }
}
