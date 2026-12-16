-- TODO(#29196): [plan-regression][coverage-loss] 7 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
--
-- test distinct bitmap scans (distinct pushdown is not supported by bitmap scans)
--
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set P1 ':explain'
\set P2
\set explain 'EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)'

SET yb_enable_bitmapscan = true;

CREATE TABLE test_distinct (r1 INT, r2 INT, r3 INT, v INT, PRIMARY KEY(r1 ASC, r2 ASC, r3 ASC)) SPLIT AT VALUES ((1, 1, 500));
INSERT INTO test_distinct (SELECT 1, i%3, i, i/3 FROM GENERATE_SERIES(1, 1000) AS i);
-- Add one more distinct value to catch bugs that arise only with more than one distinct value.
INSERT INTO test_distinct (SELECT 2, i%3, i, i/3 FROM GENERATE_SERIES(1, 1000) AS i);

SET yb_enable_distinct_pushdown = true;
SET enable_bitmapscan = false;

\set query ':P SELECT DISTINCT r1 FROM test_distinct WHERE r1 < 2 ORDER BY r1;'
\i :run_query
\set query ':P SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 ORDER BY r1, r2;'
\i :run_query
\set query ':P SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 OR r3 < 2 ORDER BY r1, r2;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: HashAggregate, Seq Scan, Sort -> Index Scan, Unique.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(test_distinct) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 OR r3 < 2 ORDER BY r1, r2;
--                                           QUERY PLAN
--    Unique (actual rows=6.00 loops=1)
--      ->  Index Scan using test_distinct_pkey on test_distinct (actual rows=2000.00 loops=1)
--            Storage Filter: ((r1 < 2) OR (r2 < 3) OR (r3 < 2))
--   (3 rows)
--   SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 OR r3 < 2 ORDER BY r1, r2;
--    r1 | r2
--     1 |  0
--     1 |  1
--     1 |  2
--     2 |  0
--     2 |  1
--     2 |  2
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

RESET enable_bitmapscan;

\set Q1 '/*+ BitmapScan(test_distinct) */'
\set query ':P :Q1 SELECT DISTINCT r1 FROM test_distinct WHERE r1 < 2 ORDER BY r1;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Unique -> HashAggregate.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ BitmapScan(test_distinct) */ SELECT DISTINCT r1 FROM test_distinct WHERE r1 < 2 ORDER BY r1;
--                                          QUERY PLAN
--    Sort (actual rows=1.00 loops=1)
--      Sort Key: r1
--      Sort Method: quicksort
--      ->  HashAggregate (actual rows=1.00 loops=1)
--            Group Key: r1
--            ->  YB Bitmap Table Scan on test_distinct (actual rows=1000.00 loops=1)
--                  ->  Bitmap Index Scan on test_distinct_pkey (actual rows=1000.00 loops=1)
--                        Index Cond: (r1 < 2)
--   (8 rows)
--   /*+ BitmapScan(test_distinct) */ SELECT DISTINCT r1 FROM test_distinct WHERE r1 < 2 ORDER BY r1;
--    r1
--     1
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\set query ':P :Q1 SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 ORDER BY r1, r2;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Bitmap Index Scan, Unique -> HashAggregate.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ BitmapScan(test_distinct) */ SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 ORDER BY r1, r2;
--                                          QUERY PLAN
--    Sort (actual rows=6.00 loops=1)
--      Sort Key: r1, r2
--      Sort Method: quicksort
--      ->  HashAggregate (actual rows=6.00 loops=1)
--            Group Key: r1, r2
--            ->  YB Bitmap Table Scan on test_distinct (actual rows=2000.00 loops=1)
--                  ->  Bitmap Index Scan on test_distinct_pkey (actual rows=2000.00 loops=1)
--                        Storage Index Filter: ((r1 < 2) OR (r2 < 3))
--   (8 rows)
--   /*+ BitmapScan(test_distinct) */ SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 ORDER BY r1, r2;
--    r1 | r2
--     1 |  0
--     1 |  1
--     1 |  2
--     2 |  0
--     2 |  1
--     2 |  2
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\set query ':P :Q1 SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 OR r3 < 2 ORDER BY r1, r2;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Bitmap Index Scan, Unique -> HashAggregate.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ BitmapScan(test_distinct) */ SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 OR r3 < 2 ORDER BY r1, r2;
--                                          QUERY PLAN
--    Sort (actual rows=6.00 loops=1)
--      Sort Key: r1, r2
--      Sort Method: quicksort
--      ->  HashAggregate (actual rows=6.00 loops=1)
--            Group Key: r1, r2
--            ->  YB Bitmap Table Scan on test_distinct (actual rows=2000.00 loops=1)
--                  ->  Bitmap Index Scan on test_distinct_pkey (actual rows=2000.00 loops=1)
--                        Storage Index Filter: ((r1 < 2) OR (r2 < 3) OR (r3 < 2))
--   (8 rows)
--   /*+ BitmapScan(test_distinct) */ SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 OR r3 < 2 ORDER BY r1, r2;
--    r1 | r2
--     1 |  0
--     1 |  1
--     1 |  2
--     2 |  0
--     2 |  1
--     2 |  2
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

SET yb_enable_distinct_pushdown TO false;
SET enable_bitmapscan = false;

\set query ':P SELECT DISTINCT r1 FROM test_distinct WHERE r1 < 2 ORDER BY r1;'
\i :run_query
\set query ':P SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 ORDER BY r1, r2;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: HashAggregate, Seq Scan, Sort -> Index Scan, Unique.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(test_distinct) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 ORDER BY r1, r2;
--                                           QUERY PLAN
--    Unique (actual rows=6.00 loops=1)
--      ->  Index Scan using test_distinct_pkey on test_distinct (actual rows=2000.00 loops=1)
--            Storage Filter: ((r1 < 2) OR (r2 < 3))
--   (3 rows)
--   SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 ORDER BY r1, r2;
--    r1 | r2
--     1 |  0
--     1 |  1
--     1 |  2
--     2 |  0
--     2 |  1
--     2 |  2
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

RESET enable_bitmapscan;

\set query ':P :Q1 SELECT DISTINCT r1 FROM test_distinct WHERE r1 < 2 ORDER BY r1;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Unique -> HashAggregate.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ BitmapScan(test_distinct) */ SELECT DISTINCT r1 FROM test_distinct WHERE r1 < 2 ORDER BY r1;
--                                          QUERY PLAN
--    Sort (actual rows=1.00 loops=1)
--      Sort Key: r1
--      Sort Method: quicksort
--      ->  HashAggregate (actual rows=1.00 loops=1)
--            Group Key: r1
--            ->  YB Bitmap Table Scan on test_distinct (actual rows=1000.00 loops=1)
--                  ->  Bitmap Index Scan on test_distinct_pkey (actual rows=1000.00 loops=1)
--                        Index Cond: (r1 < 2)
--   (8 rows)
--   /*+ BitmapScan(test_distinct) */ SELECT DISTINCT r1 FROM test_distinct WHERE r1 < 2 ORDER BY r1;
--    r1
--     1
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\set query ':P :Q1 SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 ORDER BY r1, r2;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Bitmap Index Scan, Unique -> HashAggregate.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ BitmapScan(test_distinct) */ SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 ORDER BY r1, r2;
--                                          QUERY PLAN
--    Sort (actual rows=6.00 loops=1)
--      Sort Key: r1, r2
--      Sort Method: quicksort
--      ->  HashAggregate (actual rows=6.00 loops=1)
--            Group Key: r1, r2
--            ->  YB Bitmap Table Scan on test_distinct (actual rows=2000.00 loops=1)
--                  ->  Bitmap Index Scan on test_distinct_pkey (actual rows=2000.00 loops=1)
--                        Storage Index Filter: ((r1 < 2) OR (r2 < 3))
--   (8 rows)
--   /*+ BitmapScan(test_distinct) */ SELECT DISTINCT r1, r2 FROM test_distinct WHERE r1 < 2 OR r2 < 3 ORDER BY r1, r2;
--    r1 | r2
--     1 |  0
--     1 |  1
--     1 |  2
--     2 |  0
--     2 |  1
--     2 |  2
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

RESET yb_enable_distinct_pushdown;
DROP TABLE test_distinct;

-- #32166 : SELECT DISTINCT returns wrong results over bitmap scan
-- This bug led to wrong results being returned in the case when DISTINCT keys
-- included all the hash keys of an index. In the test below, the column 'k' is
-- the hash key for the index 'test_distinct_hash_k' and the query selects
-- DISTINCT k. The result should be the 4 distinct values of k.
CREATE TABLE test_distinct_hash (id INT PRIMARY KEY, k INT);
INSERT INTO test_distinct_hash SELECT g, g % 4 FROM GENERATE_SERIES(1, 1000) g;
CREATE INDEX test_distinct_hash_k ON test_distinct_hash (k HASH);

SET yb_enable_distinct_pushdown = true;

-- Default plan and different hints to enforce bitmap scan. Result should be 4
-- distinct values of k in each case.
\set Q1
\set Q2 '/*+ Set(enable_seqscan off) Set(enable_indexscan off) */'
\set Q3 '/*+ BitmapScan(test_distinct_hash) */'
\set query ':P :Q SELECT DISTINCT k FROM test_distinct_hash ORDER BY k;'
\i :run_query

RESET yb_enable_distinct_pushdown;
DROP TABLE test_distinct_hash;

-- A bitmap path whose entries are estimated to exceed work_mem is costed as a
-- sequential scan fallback on choose_bitmap_and's dummy path, and under a
-- DISTINCT with an ORDER BY and a LIMIT that costing reads the path's
-- uniqkeys.  Fails if the dummy path's YB fields are left uninitialized, but
-- only when the stack happens to hold a non-empty list in that slot.
SET yb_enable_cbo = on;
SET work_mem = '64kB';

CREATE TABLE test_bitmap_limit (k INT, a INT, b INT, PRIMARY KEY (k ASC));
CREATE INDEX ON test_bitmap_limit (a ASC);
CREATE INDEX ON test_bitmap_limit (b ASC);
INSERT INTO test_bitmap_limit SELECT g, g % 2, g % 3 FROM GENERATE_SERIES(1, 5000) g;

SELECT DISTINCT k FROM test_bitmap_limit WHERE a = 1 AND b = 2 ORDER BY k LIMIT 10;

DROP TABLE test_bitmap_limit;

RESET work_mem;
RESET yb_enable_cbo;
