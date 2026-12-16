-- TODO(#29196): [plan-regression] 10 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
-- avoid bit-exact output here because operations may not be bit-exact.
SET extra_float_digits = 0;

-- Create new tables
CREATE TABLE x(a int PRIMARY KEY, b text);
CREATE TABLE y(a int PRIMARY KEY, b text);

INSERT INTO x
  SELECT i, chr(ascii('A') + i) FROM generate_series(0, 24) as s(i);
INSERT INTO y
  SELECT i, CASE i % 4 WHEN 1 THEN 'odd' WHEN 2 THEN 'two' WHEN 3 THEN 'odd' END
  FROM generate_series(1, 25000) as s(i);

-- Check statistics is not there
SELECT
  relname,
  reltuples,
  staattnum,
  stanullfrac,
  stawidth,
  stadistinct
FROM
  pg_class LEFT JOIN pg_statistic ON pg_class.oid = starelid
WHERE
  relname IN ('x', 'y')
ORDER BY
  relname, staattnum;

-- Explain queries without statistics
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                         QUERY PLAN
--    Seq Scan on x  (cost=87.15..87.15 rows=1000 width=36)
--   (1 row)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM x;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                         QUERY PLAN
--    Seq Scan on y  (cost=87.15..87.15 rows=1000 width=36)
--   (1 row)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM y;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                            QUERY PLAN
--    HashAggregate  (cost=88.89..90.89 rows=200 width=32)
--      Group Key: b
--      ->  Seq Scan on y  (cost=86.39..86.39 rows=1000 width=32)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT DISTINCT b FROM y;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan, YB Batched Nested Loop -> Hash, Hash Join, Seq Scan. Index y_pkey is no longer used.
-- Output with yb_enable_cbo = on:
--                               QUERY PLAN
--    Hash Join  (cost=186.80..200.55 rows=1000 width=72)
--      Hash Cond: (x.a = y.a)
--      ->  Seq Scan on x  (cost=87.15..87.15 rows=1000 width=36)
--      ->  Hash  (cost=87.15..87.15 rows=1000 width=36)
--            ->  Seq Scan on y  (cost=87.15..87.15 rows=1000 width=36)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM x, y WHERE x.a = y.a;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan, YB Batched Nested Loop -> Hash, Hash Join, Seq Scan. Index x_pkey is no longer used.
-- Output with yb_enable_cbo = on:
--                               QUERY PLAN
--    Hash Join  (cost=186.80..200.55 rows=1000 width=72)
--      Hash Cond: (y.a = x.a)
--      ->  Seq Scan on y  (cost=87.15..87.15 rows=1000 width=36)
--      ->  Hash  (cost=87.15..87.15 rows=1000 width=36)
--            ->  Seq Scan on x  (cost=87.15..87.15 rows=1000 width=36)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM y, x WHERE x.a = y.a;
RESET yb_enable_cbo;

ANALYZE x, y;

-- Check statistic is there
SELECT
  relname,
  reltuples,
  staattnum,
  stanullfrac,
  stawidth,
  stadistinct
FROM
  pg_class LEFT JOIN pg_statistic ON pg_class.oid = starelid
WHERE
  relname IN ('x', 'y')
ORDER BY
  relname, staattnum;

-- Explain queries with statistics
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                        QUERY PLAN
--    Seq Scan on x  (cost=22.75..22.75 rows=25 width=6)
--   (1 row)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM x;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Seq Scan on y  (cost=92.72..2294.12 rows=25000 width=8)
--   (1 row)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM y;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    HashAggregate  (cost=2261.26..2261.28 rows=2 width=4)
--      Group Key: b
--      ->  Seq Scan on y  (cost=88.91..2198.76 rows=25000 width=4)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT DISTINCT b FROM y;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                  QUERY PLAN
--    YB Batched Nested Loop Join  (cost=48.74..48.75 rows=25 width=14)
--      Join Filter: (y.a = x.a)
--      ->  Seq Scan on x  (cost=22.75..22.75 rows=25 width=6)
--      ->  Index Scan using y_pkey on y  (cost=26.00..26.00 rows=25 width=8)
--            Index Cond: (a = ANY (ARRAY[x.a, $1, $2, ..., $1023]))
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM x, y WHERE x.a = y.a;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                  QUERY PLAN
--    YB Batched Nested Loop Join  (cost=48.74..48.75 rows=25 width=14)
--      Join Filter: (x.a = y.a)
--      ->  Seq Scan on x  (cost=22.75..22.75 rows=25 width=6)
--      ->  Index Scan using y_pkey on y  (cost=26.00..26.00 rows=25 width=8)
--            Index Cond: (a = ANY (ARRAY[x.a, $1, $2, ..., $1023]))
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM y, x WHERE x.a = y.a;
RESET yb_enable_cbo;

-- Modify tables
INSERT INTO x VALUES (25, 'Z');
DELETE FROM y WHERE a % 10 = 0;
ALTER TABLE y ADD COLUMN c int;
UPDATE y SET c = LENGTH(b) WHERE b IS NOT NULL;

ANALYZE x;
ANALYZE y;

-- Check updated statistics
SELECT
  relname,
  reltuples,
  staattnum,
  stanullfrac,
  stawidth,
  stadistinct
FROM
  pg_class LEFT JOIN pg_statistic ON pg_class.oid = starelid
WHERE
  relname IN ('x', 'y')
ORDER BY
  relname, staattnum;

create temp table prtx1 (a integer, b integer, c integer)
  partition by range (a);
create temp table prtx1_1 partition of prtx1 for values from (1) to (11);
create temp table prtx1_2 partition of prtx1 for values from (11) to (21);
create temp table prtx1_3 partition of prtx1 for values from (21) to (31);
insert into prtx1 select 1 + i%30, i, i
  from generate_series(1,1000) i;
analyze prtx1;

-- Verify analyze works after dropping a table column.
ALTER TABLE x DROP COLUMN b;
ANALYZE x;
SELECT
  relname,
  reltuples,
  staattnum,
  stanullfrac,
  stawidth,
  stadistinct
FROM
  pg_class LEFT JOIN pg_statistic ON pg_class.oid = starelid
WHERE
  relname = 'x'
ORDER BY
  relname, staattnum;

-- Cleanup
DROP TABLE x;
DROP TABLE y;

-- Analyze all tables
ANALYZE;


-- Analyze partitioned table
CREATE TABLE t_part (i int, a int, b int) PARTITION BY RANGE (i);
CREATE TABLE t_part1 PARTITION OF t_part FOR VALUES FROM (1) TO (501);
CREATE TABLE t_part2 PARTITION OF t_part FOR VALUES FROM (501) TO (601);
CREATE TABLE t_part3 PARTITION OF t_part FOR VALUES FROM (601) TO (MAXVALUE)
    PARTITION BY RANGE (a);
CREATE TABLE t_part3s1 PARTITION OF t_part3 FOR VALUES FROM (10) TO (51);
CREATE TABLE t_part3s2 PARTITION OF t_part3 FOR VALUES FROM (51) TO (401);
CREATE TABLE t_part3s3 PARTITION OF t_part3 DEFAULT;

INSERT INTO t_part
    SELECT i, a, b
    FROM (
        SELECT
            i, a,
            CASE
                WHEN i BETWEEN 1 AND 500 THEN
                    i % 20 + 1
                WHEN i BETWEEN 501 AND 600 THEN
                    i % 100 + 1
                WHEN i >= 601 THEN
                    CASE
                        WHEN a BETWEEN 10 AND 50 THEN
                            i
                        WHEN a BETWEEN 51 AND 400 THEN
                            NULL
                        ELSE
                            CASE WHEN i % 20 = 0 THEN i END
                    END
                ELSE
                    i % 20 + 1
            END AS b
        FROM (
            SELECT i, i % 500 + 1 AS a
            FROM generate_series(1, 10000) i
        ) vv
    ) v;

-- Same size of sample from each (sub)partition
ANALYZE t_part;

SELECT relname, attname, reltuples, stadistinct, stanullfrac
    FROM pg_statistic s, pg_class c, pg_attribute a
    WHERE c.oid = starelid
      AND c.oid = attrelid
      AND attnum = staattnum
      AND relname LIKE 't_part%'
    ORDER BY starelid, attnum;

-- Varying size of sample based on previously collected reltuples
ANALYZE t_part;

SELECT relname, attname, reltuples, stadistinct, stanullfrac
    FROM pg_statistic s, pg_class c, pg_attribute a
    WHERE c.oid = starelid
      AND c.oid = attrelid
      AND attnum = staattnum
      AND relname LIKE 't_part%'
    ORDER BY starelid, attnum;

DROP TABLE t_part;

-- ANALYZE is allowed in a read-only transaction, including the catalog version
-- increment it performs.
\set db_oid 'CASE WHEN (SELECT count(*) FROM pg_yb_catalog_version) = 1 THEN 1 ELSE (SELECT oid FROM pg_database WHERE datname = current_database()) END'
\set get_version 'SELECT current_version AS version_before FROM pg_yb_catalog_version WHERE db_oid = :db_oid'
\set check_version 'SELECT current_version > :version_before AS version_incremented FROM pg_yb_catalog_version WHERE db_oid = :db_oid'
CREATE TABLE t_read_only (a int);
INSERT INTO t_read_only SELECT generate_series(1, 10);
:get_version \gset
BEGIN READ ONLY;
ANALYZE t_read_only;
COMMIT;
:check_version;
SELECT reltuples FROM pg_class WHERE relname = 't_read_only';

:get_version \gset
SET default_transaction_read_only = on;
ANALYZE t_read_only;
RESET default_transaction_read_only;
:check_version;

-- In a SERIALIZABLE READ ONLY transaction, DocDB uses snapshot isolation.
:get_version \gset
BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY;
ANALYZE t_read_only;
COMMIT;
:check_version;

-- A read-only transaction uses follower reads when they are enabled. Wait
-- longer than the staleness so that the stale read sees the table data.
SET yb_read_from_followers = on;
SET yb_follower_read_staleness_ms = 1000;
SELECT pg_sleep(2);
:get_version \gset
BEGIN READ ONLY;
ANALYZE t_read_only;
COMMIT;
:check_version;
RESET yb_follower_read_staleness_ms;
RESET yb_read_from_followers;

-- Other writes are still rejected in a read-only transaction.
BEGIN READ ONLY;
ANALYZE t_read_only;
INSERT INTO t_read_only VALUES (11);
ROLLBACK;
SELECT count(*) FROM t_read_only;

DROP TABLE t_read_only;

-- pg_stat_user_tables last_analyze vs last_autoanalyze.
-- Manual ANALYZE updates last_analyze; YB auto-analyze (simulated via the
-- internal-connection GUC) updates last_autoanalyze.
CREATE TABLE pgstat_analyze_stats (k int PRIMARY KEY);
SELECT last_analyze IS NOT NULL AS has_last_analyze,
       last_autoanalyze IS NOT NULL AS has_last_autoanalyze,
       analyze_count, autoanalyze_count
  FROM pg_stat_user_tables WHERE relname = 'pgstat_analyze_stats';
ANALYZE pgstat_analyze_stats;
SELECT last_analyze IS NOT NULL AS has_last_analyze,
       last_autoanalyze IS NOT NULL AS has_last_autoanalyze,
       analyze_count, autoanalyze_count
  FROM pg_stat_user_tables WHERE relname = 'pgstat_analyze_stats';
SET yb_use_internal_auto_analyze_service_conn = true;
ANALYZE pgstat_analyze_stats;
RESET yb_use_internal_auto_analyze_service_conn;
SELECT last_analyze IS NOT NULL AS has_last_analyze,
       last_autoanalyze IS NOT NULL AS has_last_autoanalyze,
       analyze_count, autoanalyze_count
  FROM pg_stat_user_tables WHERE relname = 'pgstat_analyze_stats';
DROP TABLE pgstat_analyze_stats;
