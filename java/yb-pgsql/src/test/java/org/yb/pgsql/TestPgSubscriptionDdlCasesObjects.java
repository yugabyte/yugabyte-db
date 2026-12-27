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

  @Test
  public void testIndexes() throws Exception {
    runCases(
        onT("kinds of index").run(
            "CREATE UNIQUE INDEX i1 ON t (a)", "CREATE INDEX i2 ON t (b) WHERE a > 10",
            "CREATE INDEX i3 ON t (lower(b))", "CREATE INDEX i4 ON t (a) INCLUDE (b)",
            "CREATE INDEX i5 ON t (a HASH, b DESC NULLS LAST)", "INSERT INTO t VALUES (11, 1, 'X')",
            "UPDATE t SET a = 5 WHERE id = 1"),
        onT("unnamed indexes").run("CREATE INDEX ON t (a)", "CREATE INDEX ON t (a)",
                                   "CREATE INDEX ON t (lower(b))",
                                   "INSERT INTO t VALUES (11, 1, 'x')", "DROP INDEX t_a_idx1"),
        onT("concurrently and nonconcurrently").run(
            "CREATE INDEX CONCURRENTLY i1 ON t (a)", "CREATE INDEX NONCONCURRENTLY i2 ON t (b)",
            "INSERT INTO t VALUES (11, 1, 'x')", "DROP INDEX i1"),
        ddl("gin").setup("CREATE TABLE g (id INT PRIMARY KEY, j JSONB, a INT[])",
                         "INSERT INTO g VALUES (1, '{\"a\": 1}', '{1,2}')").run(
            "CREATE INDEX gj ON g USING ybgin (j)", "CREATE INDEX ga ON g USING ybgin (a)",
            "INSERT INTO g VALUES (2, '{\"a\": 2}', '{3}')"),
        ddl("vector").run(
            "CREATE EXTENSION vector WITH SCHEMA c",
            "CREATE TABLE v (id INT PRIMARY KEY, e vector(3))",
            "INSERT INTO v VALUES (1, '[1,2,3]')",
            "CREATE INDEX v_e ON v USING ybhnsw (e vector_l2_ops)",
            "INSERT INTO v VALUES (2, '[4,5,6]')", "DROP INDEX v_e"),
        onT("rename and set an index").run("CREATE INDEX i1 ON t (a)",
                                           "ALTER INDEX i1 RENAME TO i1b",
                                           "INSERT INTO t VALUES (11, 1, 'x')", "DROP INDEX i1b"),
        onT("split index").run("CREATE INDEX i1 ON t (a ASC) SPLIT AT VALUES ((10), (20))",
                               "INSERT INTO t VALUES (11, 1, 'x')"));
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
  public void testTypes() throws Exception {
    runCases(
        ddl("enum").run(
            "CREATE TYPE e AS ENUM ('a', 'c')", "CREATE TABLE t (id INT PRIMARY KEY, v e)",
            "INSERT INTO t VALUES (1, 'a')", "ALTER TYPE e ADD VALUE 'd'",
            "ALTER TYPE e ADD VALUE 'b' BEFORE 'c'", "ALTER TYPE e ADD VALUE 'a2' AFTER 'a'",
            "INSERT INTO t VALUES (2, 'b'), (3, 'd'), (4, 'a2')",
            "ALTER TYPE e RENAME VALUE 'd' TO 'z'", "INSERT INTO t VALUES (5, 'z')"),
        ddl("composite").run(
            "CREATE TYPE ct AS (x INT, y TEXT)", "CREATE TABLE t (id INT PRIMARY KEY, v ct)",
            "INSERT INTO t VALUES (1, (1, 'a'))", "ALTER TYPE ct RENAME TO ct2",
            "INSERT INTO t VALUES (2, (2, 'b'))"),
        ddl("domain").run(
            "CREATE DOMAIN d AS INT CHECK (VALUE > 0)", "CREATE TABLE t (id INT PRIMARY KEY, v d)",
            "INSERT INTO t VALUES (1, 1)", "ALTER DOMAIN d SET DEFAULT 5",
            "INSERT INTO t (id) VALUES (2)", "ALTER DOMAIN d RENAME TO d2",
            "INSERT INTO t (id) VALUES (3)"),
        ddl("range type").run(
            "CREATE TYPE fr AS RANGE (subtype = float8)",
            "CREATE TABLE t (id INT PRIMARY KEY, v fr)", "INSERT INTO t VALUES (1, '[1.5,2.5)')"),
        ddl("rename and drop types").run(
            "CREATE TYPE e AS ENUM ('a')", "ALTER TYPE e RENAME TO e2",
            "CREATE TABLE t (id INT PRIMARY KEY, v e2)", "INSERT INTO t VALUES (1, 'a')",
            "ALTER TABLE t DROP COLUMN v", "DROP TYPE e2", "INSERT INTO t VALUES (2)"),
        ddl("sequence").run(
            "CREATE TABLE t (id INT PRIMARY KEY, v INT)", "CREATE SEQUENCE s INCREMENT 5",
            "ALTER SEQUENCE s OWNED BY t.v",
            "ALTER TABLE t ALTER COLUMN v SET DEFAULT nextval('s')",
            "INSERT INTO t (id) VALUES (1), (2)", "ALTER SEQUENCE s MAXVALUE 1000",
            "ALTER TABLE t ALTER COLUMN v DROP DEFAULT", "DROP SEQUENCE s"));
  }

  @Test
  public void testViewsAndRoutines() throws Exception {
    runCases(
        onT("views and rules").run(
            "CREATE VIEW v AS SELECT id, a FROM t", "CREATE OR REPLACE VIEW v AS "
            + "SELECT id, a, b FROM t", "CREATE RULE r AS ON INSERT TO v DO INSTEAD "
            + "INSERT INTO t VALUES (NEW.id, NEW.a, NEW.b)", "INSERT INTO v VALUES (11, 1, 'x')",
            "ALTER VIEW v RENAME TO v2", "DROP RULE r ON v2", "DROP VIEW v2"),
        onT("materialized view").run(
            "CREATE MATERIALIZED VIEW m AS SELECT id, a FROM t",
            "INSERT INTO t VALUES (11, 1, 'x')",
            "REFRESH MATERIALIZED VIEW m", "CREATE UNIQUE INDEX m_id ON m (id)",
            "INSERT INTO t VALUES (12, 1, 'x')", "REFRESH MATERIALIZED VIEW CONCURRENTLY m",
            "ALTER MATERIALIZED VIEW m RENAME TO m2"),
        onT("functions and procedures").run(
            "CREATE FUNCTION f(x INT) RETURNS INT LANGUAGE sql IMMUTABLE AS 'SELECT x + 1'",
            "CREATE INDEX t_f ON t (f(a))", "INSERT INTO t VALUES (11, 1, 'x')",
            "CREATE OR REPLACE FUNCTION g() RETURNS void LANGUAGE plpgsql AS $$ BEGIN "
            + "INSERT INTO t VALUES (50, 1, 'from a function; with a semicolon'); END $$",
            "SELECT g()", "CREATE PROCEDURE pr() LANGUAGE sql AS 'DELETE FROM t WHERE id = 3'",
            "CALL pr()", "ALTER FUNCTION g() RENAME TO g2", "DROP PROCEDURE pr"),
        onT("function body with a missing object").run(
            "SET check_function_bodies = off",
            "CREATE FUNCTION bad() RETURNS INT LANGUAGE sql AS 'SELECT x FROM missing'",
            "RESET check_function_bodies", "INSERT INTO t VALUES (11, 1, 'x')"),
        onT("sql-standard function body").run(
            "CREATE FUNCTION s(x INT) RETURNS BIGINT LANGUAGE sql "
            + "BEGIN ATOMIC SELECT count(*) FROM t WHERE a > x; END",
            "INSERT INTO t VALUES (11, 1, 'x')"),
        ddl("aggregate, operator and cast").run(
            "CREATE AGGREGATE mysum(INT) (sfunc = int4pl, stype = INT, initcond = '0')",
            "CREATE FUNCTION addabs(INT, INT) RETURNS INT LANGUAGE sql IMMUTABLE AS "
            + "'SELECT abs($1) + abs($2)'",
            "CREATE OPERATOR @+@ (leftarg = INT, rightarg = INT, function = addabs)",
            "CREATE TYPE ct AS (x INT)", "CREATE FUNCTION to_ct(INT) RETURNS ct LANGUAGE sql "
            + "IMMUTABLE AS 'SELECT ROW($1)::ct'",
            "CREATE CAST (INT AS ct) WITH FUNCTION to_ct(INT)",
            "CREATE TABLE t (id INT PRIMARY KEY, v INT DEFAULT (1 @+@ -2))",
            "INSERT INTO t (id) VALUES (1)", "DROP AGGREGATE mysum(INT)"),
        onT("ordinary and always triggers").run(
            "CREATE TABLE log (id INT PRIMARY KEY, w TEXT)",
            "CREATE FUNCTION lg() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
            + "INSERT INTO c.log VALUES (NEW.id, TG_NAME) ON CONFLICT DO NOTHING; RETURN NEW; "
            + "END $$",
            "CREATE TRIGGER o AFTER INSERT ON t FOR EACH ROW EXECUTE FUNCTION lg()",
            "INSERT INTO t VALUES (11, 1, 'x')", "ALTER TABLE t DISABLE TRIGGER o",
            "INSERT INTO t VALUES (12, 1, 'x')", "DROP TRIGGER o ON t"));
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
            "CREATE FOREIGN TABLE ft (id INT) SERVER sv", "DROP FOREIGN TABLE ft",
            "DROP SERVER sv CASCADE"),
        ddl("alter foreign table").run(
            "CREATE EXTENSION IF NOT EXISTS postgres_fdw",
            "CREATE SERVER sv FOREIGN DATA WRAPPER postgres_fdw OPTIONS (host 'localhost')",
            "CREATE FOREIGN TABLE ft (id INT OPTIONS (column_name 'x')) SERVER sv",
            "ALTER FOREIGN TABLE ft ADD COLUMN y INT",
            "ALTER FOREIGN TABLE ft ALTER COLUMN id OPTIONS (SET column_name 'z')",
            "ALTER FOREIGN TABLE ft RENAME TO ft2", "DROP SERVER sv CASCADE"),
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

  /** Schemas, policies of an ordinary role, and objects of the kinds the other tests leave out. */
  @Test
  public void testSchemasAndServerObjects() throws Exception {
    String placement = "'{\"num_replicas\": 1, \"placement_blocks\": [{\"cloud\": \"cloud1\", "
        + "\"region\": \"datacenter1\", \"zone\": \"rack1\", \"min_num_replicas\": 1}]}'";
    String tablespace = "ts_" + mode;
    String language = "CREATE LANGUAGE lang2 HANDLER plpgsql_call_handler "
        + "INLINE plpgsql_inline_handler VALIDATOR plpgsql_validator";
    String[] ownedByPlain = {
        "GRANT ALL ON SCHEMA c TO plain", "SET ROLE plain",
        "CREATE TABLE r (id INT PRIMARY KEY, a INT)", "ALTER TABLE r ENABLE ROW LEVEL SECURITY",
        "CREATE POLICY p ON r USING (a > 1)", "RESET ROLE"};
    runCases(
        onT("drop a schema with its objects").run(
            "CREATE SCHEMA c5", "CREATE TABLE c5.d (id INT PRIMARY KEY)",
            "INSERT INTO c5.d VALUES (1)", "CREATE VIEW v AS SELECT id FROM c5.d",
            FAILS + "DROP SCHEMA c5", "DROP SCHEMA c5 CASCADE",
            "INSERT INTO t VALUES (11, 1, 'x')"),
        ddl("owner of a schema").run(
            "CREATE SCHEMA c6 AUTHORIZATION plain", "ALTER SCHEMA c6 OWNER TO owner1",
            "SET ROLE owner1", "CREATE TABLE c6.o (id INT PRIMARY KEY)",
            "INSERT INTO c6.o VALUES (1)", "RESET ROLE").cleanup("DROP SCHEMA c6 CASCADE"),
        ddl("policy of an ordinary role").setup(ownedByPlain).run(
            "INSERT INTO r VALUES (1, 1), (2, 2)", "UPDATE r SET a = 0 WHERE id = 2"),
        // PostgreSQL's apply worker refuses a table whose policies apply to the role it runs as.
        ddl("forced policy of an ordinary role").setup(ownedByPlain).run(
            "ALTER TABLE r FORCE ROW LEVEL SECURITY", "INSERT INTO r VALUES (1, 1)").stops(
            "cannot replicate into relation with row-level security enabled"),
        ddl("import a foreign schema").run(
            "CREATE EXTENSION IF NOT EXISTS postgres_fdw",
            String.format("CREATE SERVER sv FOREIGN DATA WRAPPER postgres_fdw OPTIONS "
                          + "(host '%s', port '%d', dbname 'yugabyte')",
                          getPgHost(0), getPgPort(0)),
            "CREATE USER MAPPING FOR CURRENT_USER SERVER sv",
            "IMPORT FOREIGN SCHEMA pg_catalog LIMIT TO (pg_am) FROM SERVER sv INTO c",
            "CREATE TABLE t (id INT PRIMARY KEY)", "INSERT INTO t VALUES (1)",
            "DROP SERVER sv CASCADE"),
        ddl("collation").run(
            "CREATE COLLATION nc FROM \"C\"", "CREATE TABLE t (id INT PRIMARY KEY, "
            + "v TEXT COLLATE nc)", "INSERT INTO t VALUES (1, 'a')",
            "ALTER COLLATION nc RENAME TO nc2", "INSERT INTO t VALUES (2, 'B')"),
        onT("security label without a provider").run(
            FAILS + "SECURITY LABEL ON TABLE t IS 'x'", "INSERT INTO t VALUES (11, 1, 'x')"),
        ddl("language").run(language).stops("CREATE LANGUAGE is not replicated", language),
        onT("vacuum").run("VACUUM t", "VACUUM ANALYZE t", "INSERT INTO t VALUES (11, 1, 'x')"),
        // DROP DATABASE waits for every backend, and one that waits for an advisory lock, as the
        // worker does during a backlog, does not answer.
        onT("another database").run("CREATE DATABASE other_" + mode,
                                    "INSERT INTO t VALUES (11, 1, 'x')").cleanup(
            "DROP DATABASE other_" + mode),
        ddl("tablespaces").run(
            "CREATE TABLESPACE " + tablespace + " WITH (replica_placement = " + placement + ")",
            "CREATE TABLE t (id INT PRIMARY KEY, a INT) TABLESPACE " + tablespace,
            "CREATE INDEX t_a ON t (a) TABLESPACE " + tablespace, "INSERT INTO t VALUES (1, 1)",
            "SET default_tablespace = " + tablespace, "CREATE TABLE t2 (id INT PRIMARY KEY)",
            "RESET default_tablespace", "INSERT INTO t2 VALUES (1)"));
  }
}
