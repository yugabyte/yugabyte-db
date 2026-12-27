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

/** Replicated DDL together with DML, savepoints and session settings. */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionDdlCasesTransactions extends BasePgSubscriptionDdlCasesTest {
  public TestPgSubscriptionDdlCasesTransactions(String mode) {
    super(mode);
  }

  private static final String[] T = {
      "CREATE TABLE t (id INT PRIMARY KEY, a INT, b TEXT)",
      "INSERT INTO t SELECT g, g * 10, 'r' || g FROM generate_series(1, 5) g"};

  private static DdlCase onT(String name) {
    return ddl(name).setup(T);
  }

  /** How the statement is sent and what its session has set. */
  @Test
  public void testStatementsAndSettings() throws Exception {
    String longList = new String(new char[3000]).replace("\0", "'some value', ");
    runCases(
        onT("two DDLs in one query string").run(
            "ALTER TABLE t ADD COLUMN x INT; ALTER TABLE t ADD COLUMN y INT",
            "INSERT INTO t VALUES (11, 1, 'x', 2, 3)"),
        onT("DDL and DML in one query string").run(
            "INSERT INTO t VALUES (11, 1, 'x'); ALTER TABLE t DROP COLUMN a; "
            + "INSERT INTO t VALUES (12, 'y')"),
        onT("DO block").run(
            "DO $$ BEGIN INSERT INTO t VALUES (11, 1, 'x'); ALTER TABLE t ADD COLUMN x INT; "
            + "INSERT INTO t VALUES (12, 1, 'x', 5); "
            + "EXECUTE 'CREATE TABLE ' || quote_ident('d 1') || ' (id INT PRIMARY KEY)'; END $$",
            "INSERT INTO \"d 1\" VALUES (1)"),
        onT("function").run(
            "CREATE FUNCTION mk(n TEXT) RETURNS void LANGUAGE plpgsql AS $$ BEGIN "
            + "EXECUTE format('CREATE TABLE %I (id INT PRIMARY KEY)', n); "
            + "EXECUTE format('INSERT INTO %I VALUES (1)', n); END $$",
            "SELECT mk('m1')", "SELECT mk('m2')", "INSERT INTO m1 VALUES (2)"),
        onT("procedure that commits").run(
            "CREATE PROCEDURE pc() LANGUAGE plpgsql AS $$ BEGIN "
            + "ALTER TABLE t ADD COLUMN x INT; INSERT INTO t VALUES (11, 1, 'x', 1); COMMIT; "
            + "ALTER TABLE t ADD COLUMN y INT; INSERT INTO t VALUES (12, 1, 'x', 1, 2); END $$",
            "CALL pc()", "INSERT INTO t VALUES (13, 1, 'x', 1, 2)"),
        onT("object in the second schema of search_path").run(
            "CREATE SCHEMA c2", "CREATE TABLE c2.o (id INT PRIMARY KEY)",
            "CREATE TYPE c2.e AS ENUM ('a')", "SET search_path = c, c2",
            "ALTER TABLE o ADD COLUMN x e DEFAULT 'a'", "INSERT INTO o VALUES (1)",
            "SET search_path = c2, c", "ALTER TABLE t ADD COLUMN z e", "CREATE TABLE q (id INT)",
            "INSERT INTO q VALUES (1)", "INSERT INTO t (id, z) VALUES (11, 'a')",
            "SET search_path = c").cleanup("DROP SCHEMA c2 CASCADE"),
        onT("quoted schema in search_path").run(
            "CREATE SCHEMA \"My Schema\"", "SET search_path = \"My Schema\", c",
            "CREATE TABLE \"My Table\" (\"Id\" INT PRIMARY KEY, \"naïve ☃\" TEXT DEFAULT 'ü')",
            "INSERT INTO \"My Table\" VALUES (1)", "ALTER TABLE t ADD COLUMN \"Up\" INT",
            "SET search_path = c").cleanup("DROP SCHEMA \"My Schema\" CASCADE"),
        onT("comments and a long statement").run(
            "/* lead; */ ALTER TABLE t -- it's; a comment\n ADD COLUMN x INT /* tail */",
            "ALTER TABLE t ADD CONSTRAINT lc CHECK (b NOT IN (" + longList + "'last'))",
            "INSERT INTO t VALUES (11, 1, 'x', 1)"),
        onT("time zone and date style").run(
            "SET timezone = 'Asia/Kolkata'", "SET datestyle = 'ISO, DMY'",
            "SET intervalstyle = 'iso_8601'",
            "ALTER TABLE t ADD COLUMN d DATE DEFAULT '02/03/2026'",
            "ALTER TABLE t ADD COLUMN z TIMESTAMPTZ DEFAULT '02/03/2026 10:00'",
            "ALTER TABLE t ADD COLUMN i INTERVAL DEFAULT 'P1DT2H'", "RESET timezone",
            "RESET datestyle", "RESET intervalstyle", "INSERT INTO t (id) VALUES (11)"),
        onT("transform_null_equals").run(
            "SET transform_null_equals = on", "CREATE VIEW v AS SELECT id FROM t WHERE a = NULL",
            "RESET transform_null_equals"),
        onT("xmloption").run(
            "SET xmloption = document", "ALTER TABLE t ADD COLUMN x BOOLEAN DEFAULT "
            + "(XMLSERIALIZE(CONTENT xml '<a/>' AS text) = '<a/>')", "RESET xmloption",
            "INSERT INTO t (id) VALUES (11)"),
        onT("array_nulls").run(
            "SET array_nulls = off", "ALTER TABLE t ADD COLUMN x TEXT[] DEFAULT '{a,NULL}'",
            "RESET array_nulls", "INSERT INTO t (id) VALUES (11)"),
        onT("hash splitting off").run(
            "SET yb_use_hash_splitting_by_default = off", "CREATE TABLE r (id INT PRIMARY KEY)",
            "CREATE INDEX t_a ON t (a)", "RESET yb_use_hash_splitting_by_default",
            "INSERT INTO r VALUES (1)"),
        onT("non-superuser role").run(
            "GRANT ALL ON SCHEMA c TO plain", "SET ROLE plain",
            "CREATE TABLE ro (id INT PRIMARY KEY)", "INSERT INTO ro VALUES (1)", "RESET ROLE",
            "INSERT INTO ro VALUES (2)"));
  }
}
