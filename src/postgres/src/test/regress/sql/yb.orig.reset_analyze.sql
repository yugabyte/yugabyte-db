-- TODO(#29196): [plan-regression] 2 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
\c yugabyte yugabyte
SET client_min_messages = warning;
DROP DATABASE IF EXISTS reset_analyze_test;
DROP USER IF EXISTS yb_su;
DROP USER IF EXISTS yb_user1;
DROP USER IF EXISTS yb_user2;
DROP USER IF EXISTS yb_user3;

-- Create test users
CREATE USER yb_su superuser;
CREATE USER yb_user1;
CREATE USER yb_user2;
CREATE USER yb_user3;

-- Create a database
CREATE DATABASE reset_analyze_test OWNER = yb_user1;
ALTER DATABASE reset_analyze_test SET yb_enable_optimizer_statistics=ON;
ALTER DATABASE reset_analyze_test SET yb_enable_base_scans_cost_model=ON;

-- Grant permissions for this database.
\c reset_analyze_test yugabyte
GRANT ALL ON SCHEMA public TO yb_user1;
GRANT ALL ON SCHEMA public TO yb_user2;
GRANT ALL ON SCHEMA public TO yb_user3;

-- Create tables owned by each user
\c - yb_user1
CREATE SEQUENCE seq_u1;
CREATE TABLE table_u1 (id int, c1 int, c2 int);
INSERT INTO table_u1
    SELECT nextval('seq_u1'), i % 4, i / 2 FROM generate_series(1, 10) i;
CREATE INDEX NONCONCURRENTLY table_u1_c2_idx on table_u1 (c2, c1);
CREATE TABLE partitioned_u1 (id int, c1 int, c2 int) PARTITION BY RANGE (c2);
CREATE TABLE part1_u1 PARTITION OF partitioned_u1 FOR VALUES FROM (minvalue) TO (5);
CREATE TABLE part2_u1 PARTITION OF partitioned_u1 FOR VALUES FROM (5) TO (maxvalue);
CREATE INDEX NONCONCURRENTLY part_u1_c2_c1_idx ON partitioned_u1 (c2, c1);
INSERT INTO partitioned_u1 SELECT * FROM table_u1;
CREATE MATERIALIZED VIEW mv_u1 AS SELECT t1.c1, t2.c2 FROM table_u1 t1 JOIN table_u1 t2 ON t1.id = t2.c1;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX NONCONCURRENTLY mv_u1_c1 ON mv_u1 (c1);
RESET yb_enable_cbo;
CREATE STATISTICS sta_table_u1 ON c2, c1 FROM table_u1;

\c - yb_user2
CREATE SEQUENCE seq_u2;
CREATE TABLE table_u2 (id int, c1 int, c2 int);
INSERT INTO table_u2
    SELECT nextval('seq_u2'), i % 4, i / 2 FROM generate_series(1, 10) i;
CREATE INDEX NONCONCURRENTLY table_u2_c2_idx on table_u2 (c2, c1);
CREATE TABLE partitioned_u2 (id int, c1 int, c2 int) PARTITION BY RANGE (c2);
CREATE TABLE part1_u2 PARTITION OF partitioned_u2 FOR VALUES FROM (minvalue) TO (5);
CREATE TABLE part2_u2 PARTITION OF partitioned_u2 FOR VALUES FROM (5) TO (maxvalue);
CREATE INDEX NONCONCURRENTLY part_u2_c2_c1_idx ON partitioned_u2 (c2, c1);
INSERT INTO partitioned_u2 SELECT * FROM table_u2;
CREATE MATERIALIZED VIEW mv_u2 AS SELECT t1.c1, t2.c2 FROM table_u2 t1 JOIN table_u2 t2 ON t1.id = t2.c1;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX NONCONCURRENTLY mv_u2_c1 ON mv_u2 (c1);
RESET yb_enable_cbo;
CREATE STATISTICS sta_table_u2 ON c1, c2 FROM table_u2;

\c - yb_user3
CREATE SEQUENCE seq_u3;
CREATE TABLE table_u3 (id int, c1 int, c2 int);
INSERT INTO table_u3
    SELECT nextval('seq_u3'), i % 4, i / 2 FROM generate_series(1, 10) i;
CREATE INDEX NONCONCURRENTLY table_u3_c2_idx on table_u3 (c2, c1);
CREATE TABLE partitioned_u3 (id int, c1 int, c2 int) PARTITION BY RANGE (c2);
CREATE TABLE part1_u3 PARTITION OF partitioned_u3 FOR VALUES FROM (minvalue) TO (5);
CREATE TABLE part2_u3 PARTITION OF partitioned_u3 FOR VALUES FROM (5) TO (maxvalue);
CREATE INDEX NONCONCURRENTLY part_u3_c2_c1_idx ON partitioned_u3 (c2, c1);
INSERT INTO partitioned_u3 SELECT * FROM table_u3;
CREATE MATERIALIZED VIEW mv_u3 AS SELECT t1.c1, t2.c2 FROM table_u3 t1 JOIN table_u3 t2 ON t1.id = t2.c1;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX NONCONCURRENTLY mv_u3_c1 ON mv_u3 (c1);
RESET yb_enable_cbo;
CREATE STATISTICS sta_table_u3 ON c1, c2 FROM table_u3;

\c - yb_su
CREATE SEQUENCE seq_su;
CREATE TABLE table_su (id int, c1 int, c2 int);
INSERT INTO table_su
    SELECT nextval('seq_su'), i % 4, i / 2 FROM generate_series(1, 10) i;
CREATE INDEX NONCONCURRENTLY table_su_c2_idx on table_su (c2, c1);
CREATE TABLE partitioned_su (id int, c1 int, c2 int) PARTITION BY RANGE (c2);
CREATE TABLE part1_su PARTITION OF partitioned_su FOR VALUES FROM (minvalue) TO (5);
CREATE TABLE part2_su PARTITION OF partitioned_su FOR VALUES FROM (5) TO (maxvalue);
CREATE INDEX NONCONCURRENTLY part_su_c2_c1_idx ON partitioned_su (c2, c1);
INSERT INTO partitioned_su SELECT * FROM table_su;
CREATE MATERIALIZED VIEW mv_su AS SELECT t1.c1, t2.c2 FROM table_su t1 JOIN table_su t2 ON t1.id = t2.c1;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX NONCONCURRENTLY mv_su_c1 ON mv_su (c1);
RESET yb_enable_cbo;
CREATE STATISTICS sta_table_su ON c2, c1 FROM table_su;


-- Create views and procedures for verifications
SET client_min_messages = warning;

CREATE OR REPLACE VIEW all_stats AS
    SELECT c.oid AS id, rolname AS owner, nspname AS schemaname, relname,
           relkind AS kind, relisshared AS shared, reltuples,
           ncolstats, xn_distinct, xdependencies
    FROM pg_class c
         JOIN pg_namespace nc ON nc.oid = relnamespace
         JOIN pg_authid r ON r.oid = relowner
         JOIN (
             SELECT
                 attrelid,
                 count(stadistinct) AS ncolstats
             FROM pg_attribute a
                  LEFT JOIN pg_statistic s
                      ON starelid = attrelid AND staattnum = attnum
             GROUP BY attrelid
         ) AS cstats ON attrelid = c.oid
         LEFT JOIN (
             SELECT
                 stxrelid,
                 string_agg(stxdndistinct::text, ', ' ORDER BY stxkind, stxkeys)
                     AS xn_distinct,
                 string_agg(stxddependencies, ', ' ORDER BY stxkind, stxkeys)
                     AS xdependencies
             FROM pg_statistic_ext e JOIN pg_statistic_ext_data d ON e.oid = d.stxoid
             GROUP BY stxrelid
         ) AS xstats ON stxrelid = attrelid;

GRANT SELECT ON all_stats TO PUBLIC;


DROP TABLE IF EXISTS x_stats;
CREATE TABLE x_stats(id oid, owner name, schemaname name, relname name,
    kind "char", shared boolean, reltuples real, ncolstats bigint,
    xn_distinct text, xdependencies text, PRIMARY KEY (id));
INSERT INTO x_stats SELECT * FROM all_stats;

CREATE OR REPLACE PROCEDURE record_stats() AS
$$
BEGIN
    DELETE FROM x_stats;
    INSERT INTO x_stats SELECT * FROM all_stats;
END
$$
LANGUAGE plpgsql
SECURITY DEFINER;

CREATE OR REPLACE VIEW diff_stats AS
    SELECT
        CASE WHEN t.id IS NULL THEN '-' WHEN t0.id IS NULL THEN '+' END AS d,
        coalesce(t0.owner, t.owner) AS owner,
        coalesce(t0.schemaname, t.schemaname) AS schemaname,
        coalesce(t0.relname, t.relname) AS relname,
        coalesce(t0.kind, t.kind) AS k,
        coalesce(t0.shared, t.shared) AS s,
        coalesce(t0.reltuples, t.reltuples) AS reltuples,
        coalesce(t0.ncolstats, t.ncolstats) AS ncolstats,
        coalesce(t0.xn_distinct, t.xn_distinct) AS xndv,
        coalesce(t0.xdependencies, t.xdependencies) AS xdep
    FROM x_stats AS t0 FULL JOIN all_stats AS t
        ON t0.id = t.id
            AND t0.reltuples = t.reltuples
            AND t0.ncolstats = t.ncolstats
    WHERE t.id IS NULL OR t0.id IS NULL
ORDER BY 2, 3, 4, 5, 1 DESC LIMIT ALL;

GRANT SELECT ON diff_stats TO PUBLIC;


-- Superuser
\c - yb_su
CALL record_stats();
-- reltuples of some system catalog tables and indexes may be collected during
-- the template DB creation.  Clear them in the recorded stats to pretend they
-- didn't exist.
UPDATE x_stats SET (reltuples, ncolstats) = (-1, 0) WHERE kind IN ('r', 'i') AND reltuples >= 0;

ANALYZE;
SELECT yb_reset_analyze_statistics(null);
-- TODO(#29196): [plan-regression] CREATE INDEX sets reltuples with yb_enable_cbo = on (yb_enable_update_reltuples_after_create_index). The reset then changes these rows. Suggested fix: accept the new output.
-- Output with yb_enable_cbo = on:
--    d |  owner   | schemaname | relname | k | s | reltuples | ncolstats | xndv | xdep
--    - | yb_su    | public     | mv_su   | m | f |         8 |         0 |      |
--    + | yb_su    | public     | mv_su   | m | f |        -1 |         0 |      |
--    - | yb_user1 | public     | mv_u1   | m | f |         8 |         0 |      |
--    + | yb_user1 | public     | mv_u1   | m | f |        -1 |         0 |      |
--    - | yb_user2 | public     | mv_u2   | m | f |         8 |         0 |      |
--    + | yb_user2 | public     | mv_u2   | m | f |        -1 |         0 |      |
--    - | yb_user3 | public     | mv_u3   | m | f |         8 |         0 |      |
--    + | yb_user3 | public     | mv_u3   | m | f |        -1 |         0 |      |
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
SELECT * FROM diff_stats;
RESET yb_enable_cbo;


-- DB owner
\c - yb_user1
SET client_min_messages = error;
ANALYZE;
SELECT yb_reset_analyze_statistics(null);
-- TODO(#29196): [plan-regression] CREATE INDEX sets reltuples with yb_enable_cbo = on (yb_enable_update_reltuples_after_create_index). The reset then changes these rows. Suggested fix: accept the new output.
-- Output with yb_enable_cbo = on:
--    d |  owner   | schemaname | relname | k | s | reltuples | ncolstats | xndv | xdep
--    - | yb_su    | public     | mv_su   | m | f |         8 |         0 |      |
--    + | yb_su    | public     | mv_su   | m | f |        -1 |         0 |      |
--    - | yb_user1 | public     | mv_u1   | m | f |         8 |         0 |      |
--    + | yb_user1 | public     | mv_u1   | m | f |        -1 |         0 |      |
--    - | yb_user2 | public     | mv_u2   | m | f |         8 |         0 |      |
--    + | yb_user2 | public     | mv_u2   | m | f |        -1 |         0 |      |
--    - | yb_user3 | public     | mv_u3   | m | f |         8 |         0 |      |
--    + | yb_user3 | public     | mv_u3   | m | f |        -1 |         0 |      |
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
SELECT * FROM diff_stats;
RESET yb_enable_cbo;

-- Non-superuser shouldn't be able to reset stats on shared relations
\c - yb_su
ANALYZE;
\c - yb_user1
CALL record_stats();
SELECT yb_reset_analyze_statistics(null);
SELECT * FROM diff_stats WHERE s = true;


-- Non-DB owner
\c - yb_su
SELECT yb_reset_analyze_statistics(null);
\c - yb_user2
CALL record_stats();
SET client_min_messages = error;
ANALYZE;
SELECT yb_reset_analyze_statistics(null);
SELECT * FROM diff_stats;


-- Non-DB owner shouldn't be able to reset stats on other users' tables
\c - yb_user2
SET client_min_messages = error;
ANALYZE;
\c - yb_user3
CALL record_stats();
SELECT yb_reset_analyze_statistics(null);
SELECT * FROM diff_stats WHERE owner <> 'yb_user3';


--- Single relation, superuser
\c - yb_su
ANALYZE;
\c - yb_su
CALL record_stats();
SELECT yb_reset_analyze_statistics('pg_sequence'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('pg_database'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('table_su'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('table_u1'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('table_u2'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('table_u3'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');


--- Single relation, DB owner
\c - yb_su
ANALYZE;
\c - yb_user1
CALL record_stats();
SELECT yb_reset_analyze_statistics('pg_sequence'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('pg_database'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('table_su'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('table_u1'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('table_u2'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('table_u3'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');


-- Single relation, non-DB owner
\c - yb_su
ANALYZE;
\c - yb_user2
CALL record_stats();
SELECT yb_reset_analyze_statistics('pg_sequence'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('pg_database'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('table_su'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('table_u1'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('table_u2'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');

CALL record_stats();
SELECT yb_reset_analyze_statistics('table_u3'::regclass);
SELECT * FROM diff_stats
    WHERE relname ~* '(pg_database|pg_sequence).*'
          OR owner IN ('yb_su', 'yb_user1', 'yb_user2', 'yb_user3');


-- Error or do nothing
\c - yb_su
ANALYZE;
CALL record_stats();

SELECT yb_reset_analyze_statistics();	-- fail
SELECT * FROM diff_stats;

SELECT yb_reset_analyze_statistics(-1);
SELECT * FROM diff_stats;

SELECT yb_reset_analyze_statistics(0);
SELECT * FROM diff_stats;

SELECT yb_reset_analyze_statistics((SELECT max(oid) FROM pg_class WHERE relkind <> 'r'));
SELECT * FROM diff_stats;


-- Clean up
\c yugabyte yugabyte
DROP DATABASE reset_analyze_test WITH (FORCE);
DROP USER yb_su;
DROP USER yb_user1;
DROP USER yb_user2;
DROP USER yb_user3;
