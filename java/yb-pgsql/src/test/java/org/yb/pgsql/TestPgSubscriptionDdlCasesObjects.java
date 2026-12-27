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

/** Replicated DDL on indexes, types, functions, views, privileges and other objects. */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionDdlCasesObjects extends BasePgSubscriptionDdlCasesTest {
  public TestPgSubscriptionDdlCasesObjects(String mode) {
    super(mode);
  }

  private static final String[] T = {
      "CREATE TABLE t (id INT PRIMARY KEY, a INT, b TEXT)",
      "INSERT INTO t SELECT g, g * 10, 'r' || g FROM generate_series(1, 5) g"};

  private static DdlCase onT(String name) {
    return ddl(name).setup(T);
  }

  /** An index build that fails on the publisher leaves an invalid index there. */
  @Test
  public void testInvalidIndexes() throws Exception {
    String[] duplicate = {"CREATE TABLE t (id INT PRIMARY KEY, a INT)",
                          "INSERT INTO t VALUES (1, 1), (2, 1)"};
    String failedBuild = FAILS + "CREATE UNIQUE INDEX CONCURRENTLY i ON t (a)";
    runCases(
        ddl("drop an invalid index").setup(duplicate).run(
            failedBuild, "DROP INDEX i", "INSERT INTO t VALUES (3, 3)"),
        ddl("drop an invalid index if it exists").setup(duplicate).run(
            failedBuild, "DROP INDEX IF EXISTS i", "INSERT INTO t VALUES (3, 3)"),
        ddl("reindex an invalid index").setup(duplicate).run(
            failedBuild, "DELETE FROM t WHERE id = 2", "REINDEX INDEX i",
            "INSERT INTO t VALUES (3, 3)").stops(
            "REINDEX is not replicated", "CREATE UNIQUE INDEX i ON c.t (a)"),
        ddl("rename an invalid index").setup(duplicate).run(
            failedBuild, "ALTER INDEX i RENAME TO j", "DROP INDEX j",
            "INSERT INTO t VALUES (3, 3)"),
        ddl("an invalid index takes a derived name").setup(duplicate).run(
            FAILS + "CREATE UNIQUE INDEX CONCURRENTLY ON t (a)", "CREATE INDEX ON t (a)",
            "DROP INDEX t_a_idx1", "DROP INDEX t_a_idx", "INSERT INTO t VALUES (3, 3)"),
        ddl("an invalid index goes with its table").setup(duplicate).run(
            failedBuild, "DROP TABLE t"),
        ddl("reindex a valid index").setup(duplicate).run(
            "CREATE INDEX i ON t (a)", FAILS + "REINDEX INDEX i", FAILS + "REINDEX TABLE t",
            "INSERT INTO t VALUES (3, 3)"));
  }

  @Test
  public void testPrivilegesAndOthers() throws Exception {
    runCases(
        onT("grant and default privileges").run(
            "GRANT SELECT, UPDATE (a) ON t TO plain",
            "REVOKE UPDATE (a) ON t FROM plain",
            "ALTER DEFAULT PRIVILEGES IN SCHEMA c GRANT SELECT ON TABLES TO plain",
            "CREATE TABLE t2 (id INT PRIMARY KEY)", "INSERT INTO t2 VALUES (1)",
            "GRANT USAGE ON SCHEMA c TO plain",
            "GRANT ALL ON ALL TABLES IN SCHEMA c TO plain"),
        onT("comments and statistics").run(
            "COMMENT ON TABLE t IS 'it''s a table'", "COMMENT ON COLUMN t.a IS 'col'",
            "CREATE STATISTICS st ON a, b FROM t", "INSERT INTO t VALUES (11, 1, 'x')",
            "DROP STATISTICS st"),
        ddl("extension").run(
            "CREATE EXTENSION pgcrypto", "CREATE TABLE t (id INT PRIMARY KEY, d BYTEA)",
            "INSERT INTO t VALUES (1, digest('x', 'sha256'))", "CREATE EXTENSION hstore",
            "CREATE TABLE h (id INT PRIMARY KEY, v hstore)", "INSERT INTO h VALUES (1, 'a=>1')",
            "DROP EXTENSION hstore CASCADE", "INSERT INTO h VALUES (2)", "DROP EXTENSION pgcrypto"),
        ddl("text search").run(
            "CREATE TEXT SEARCH DICTIONARY td (TEMPLATE = simple)",
            "CREATE TEXT SEARCH CONFIGURATION tc (COPY = pg_catalog.english)",
            "ALTER TEXT SEARCH CONFIGURATION tc ALTER MAPPING FOR asciiword WITH td",
            "DROP TEXT SEARCH CONFIGURATION tc"),
        ddl("foreign data").run(
            "CREATE EXTENSION IF NOT EXISTS postgres_fdw",
            "CREATE SERVER sv FOREIGN DATA WRAPPER postgres_fdw OPTIONS (host 'localhost')",
            "CREATE USER MAPPING FOR plain SERVER sv OPTIONS (user 'u')",
            "CREATE FOREIGN TABLE ft (id INT) SERVER sv", "ALTER FOREIGN TABLE ft ADD COLUMN x INT",
            "DROP FOREIGN TABLE ft", "DROP SERVER sv CASCADE"),
        onT("drop owned").run(
            "GRANT ALL ON SCHEMA c TO owner1", "ALTER TABLE t OWNER TO owner1",
            "DROP OWNED BY owner1").stops("whatever the role owns", "DROP OWNED BY owner1"),
        onT("reassign owned").run(
            "GRANT ALL ON SCHEMA c TO owner1, plain", "ALTER TABLE t OWNER TO owner1",
            "REASSIGN OWNED BY owner1 TO plain", "INSERT INTO t VALUES (11, 1, 'x')").stops(
            "whatever the role owns", "ALTER TABLE c.t OWNER TO plain"),
        ddl("temporary tables").run(
            "CREATE TEMP TABLE tt (id INT)", "ALTER TABLE tt ADD COLUMN x INT", "DROP TABLE tt",
            "CREATE TABLE t (id INT PRIMARY KEY)", "INSERT INTO t VALUES (1)"),
        ddl("temporary and permanent in one statement").run(
            "CREATE TEMP TABLE tt (id INT)", "CREATE TABLE t (id INT PRIMARY KEY)",
            "DROP TABLE t, tt").stops("both temporary and permanent", "DROP TABLE t"),
        onT("maintenance and global objects").run(
            "ANALYZE t", "CREATE ROLE r2", "ALTER ROLE r2 NOLOGIN", "DROP ROLE r2",
            "INSERT INTO t VALUES (11, 1, 'x')"),
        ddl("transform and language").run(
            "CREATE OR REPLACE TRUSTED LANGUAGE plpgsql", "CREATE TABLE t (id INT PRIMARY KEY)",
            "INSERT INTO t VALUES (1)"),
        ddl("event trigger").run(
            "CREATE FUNCTION et() RETURNS event_trigger LANGUAGE plpgsql AS $$ BEGIN NULL; END $$",
            "CREATE EVENT TRIGGER ev ON ddl_command_end EXECUTE FUNCTION et()",
            "CREATE TABLE t (id INT PRIMARY KEY)", "INSERT INTO t VALUES (1)",
            "ALTER EVENT TRIGGER ev DISABLE", "DROP EVENT TRIGGER ev"));
  }
}
