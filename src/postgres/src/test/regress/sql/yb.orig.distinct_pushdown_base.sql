-- TODO(#29196): [plan-regression][coverage-loss] 9 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set P1 ':explain'
\set P2
\set explain 'EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF)'

-- Split at 1, ... to ensure that the value r1 = 1 is present in more than one tablet.
-- See #18101.
CREATE TABLE t(r1 INT, r2 INT, r3 INT, v INT, PRIMARY KEY(r1 ASC, r2 ASC, r3 ASC)) SPLIT AT VALUES ((1, 1, 500));
INSERT INTO t (SELECT 1, i%3, i, i/3 FROM GENERATE_SERIES(1, 1000) AS i);
-- Add one more distinct value to catch bugs that arise only with more than one distinct value.
INSERT INTO t (SELECT 2, i%3, i, i/3 FROM GENERATE_SERIES(1, 1000) AS i);

-- Test the flag.
SET yb_enable_distinct_pushdown TO off;

-- Do not pick Distinct Index Scan since the flag is off.
-- XXX: Results may not be consistent (no explicit ordering).
\set query ':P SELECT DISTINCT r1 FROM t;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: HashAggregate, Seq Scan -> Index Scan, Unique.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(t) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT r1 FROM t;
--                               QUERY PLAN
--    Unique (actual rows=2.00 loops=1)
--      ->  Index Scan using t_pkey on t (actual rows=2000.00 loops=1)
--   (2 rows)
--   SELECT DISTINCT r1 FROM t;
--    r1
--     1
--     2
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Turn the flag back on.
SET yb_enable_distinct_pushdown TO on;

-- Pick Distinct Index Scan.
\set query ':P SELECT DISTINCT r1 FROM t;'
\i :run_query

-- Test a larger prefix.
\set query ':P SELECT DISTINCT r1, r2 FROM t;'
\i :run_query

-- Even though the index scan does not return distinct values of r2, using
--   a Distinct Index Scan can still help retrieve fewer rows from storage.
-- Observe that this behavior deviates from ORDER BY where partial sorts
--   are not useful but partial DISTINCT scans are still worth it.
\set query ':P SELECT DISTINCT r2 FROM t;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: HashAggregate -> Sort, Unique.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_pkey) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT r2 FROM t;
--                                     QUERY PLAN
--    Unique (actual rows=3.00 loops=1)
--      ->  Sort (actual rows=7.00 loops=1)
--            Sort Key: r2
--            Sort Method: quicksort
--            ->  Distinct Index Scan using t_pkey on t (actual rows=7.00 loops=1)
--                  Distinct Keys: r1, r2
--   (6 rows)
--   SELECT DISTINCT r2 FROM t;
--    r2
--     0
--     1
--     2
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Limit clauses.
-- Limit goes after DISTINCT (this includes the Unique node).
\set query ':P SELECT DISTINCT r1 FROM t LIMIT 2;'
\i :run_query

-- Now, test other data types.

-- Test floating point data.
CREATE TABLE tr(r1 REAL, r2 REAL, PRIMARY KEY(r1 ASC, r2 ASC));
INSERT INTO tr (SELECT 0.5, i FROM GENERATE_SERIES(1, 1000) AS i);

\set query ':P SELECT DISTINCT r1 FROM tr;'
\i :run_query

DROP TABLE tr;

-- Test text data as well.
CREATE TABLE ts(r1 TEXT, r2 TEXT, v TEXT, PRIMARY KEY(r1 ASC, r2 ASC));
INSERT INTO ts (SELECT 'uniq', i::TEXT, 'value' FROM GENERATE_SERIES(1, 1000) AS i);

\set query ':P SELECT DISTINCT r1 FROM ts;'
\i :run_query

DROP TABLE ts;

-- Ensure that Distinct Index Scan is not generated for a non-LSM index.
-- Non-LSM indexes such as GIN do not necessarily support distinct index scan.
CREATE TABLE vectors (v tsvector, k SERIAL PRIMARY KEY);
INSERT INTO vectors SELECT to_tsvector('simple', 'filler') FROM generate_series(1, 10);

CREATE INDEX NONCONCURRENTLY igin ON vectors USING ybgin (v);

-- Avoid fetching primary key and fetch secondary key instead since
--   there is already an LSM index on the primary key and LSM supports distinct index scan.
\set query ':P SELECT DISTINCT v FROM vectors;'
\i :run_query

DROP INDEX igin;
DROP TABLE vectors;

-- Test distinct index scans in scenarios where user provides explicit ordering.

-- Start off easy with forward and backward scans.
\set query ':P SELECT DISTINCT r1 FROM t ORDER BY r1;'
\i :run_query
\set query ':P SELECT DISTINCT r1 FROM t ORDER BY r1 DESC;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT r1 FROM t ORDER BY r1 DESC;
--                                     QUERY PLAN
--    Sort (actual rows=2.00 loops=1)
--      Sort Key: r1 DESC
--      Sort Method: quicksort
--      ->  Unique (actual rows=2.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t (actual rows=3.00 loops=1)
--                  Distinct Keys: r1
--   (6 rows)
--   SELECT DISTINCT r1 FROM t ORDER BY r1 DESC;
--    r1
--     2
--     1
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Now, try a larger prefix.
\set query ':P SELECT DISTINCT r1, r2 FROM t ORDER BY r1, r2;'
\i :run_query
\set query ':P SELECT DISTINCT r1, r2 FROM t ORDER BY r1 DESC, r2 DESC;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT r1, r2 FROM t ORDER BY r1 DESC, r2 DESC;
--                                     QUERY PLAN
--    Sort (actual rows=6.00 loops=1)
--      Sort Key: r1 DESC, r2 DESC
--      Sort Method: quicksort
--      ->  Unique (actual rows=6.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t (actual rows=7.00 loops=1)
--                  Distinct Keys: r1, r2
--   (6 rows)
--   SELECT DISTINCT r1, r2 FROM t ORDER BY r1 DESC, r2 DESC;
--    r1 | r2
--     2 |  2
--     2 |  1
--     2 |  0
--     1 |  2
--     1 |  1
--     1 |  0
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Now, we try only a subset of the prefix.
-- Picking a Distinct Index Scan for such cases can still be useful since
--   the storage layer retrieves and returns fewer rows overall.
\set query ':P SELECT DISTINCT r1, r2 FROM t ORDER BY r2;'
\i :run_query

-- m in tm refers to mixed ordering.
-- Sort order does not matter when distinct-ifying the columns.
-- Hence, generate Distinct Index Scans even for keys with a mix of
--   ascending and descending orders in the LSM index.
CREATE TABLE tm(r1 INT, r2 INT, r3 INT, v INT, PRIMARY KEY(r1 DESC, r2 ASC, r3 ASC));
INSERT INTO tm (SELECT i%3, 2-i%3, i, i/3 FROM GENERATE_SERIES(1, 1000) AS i);

-- Test both forward and backwards scans.
\set query ':P SELECT DISTINCT r1, r2 FROM tm;'
\i :run_query
-- This is a backwards scan because of how the keys are ordered in the primary index.
\set query ':P SELECT DISTINCT r1, r2 FROM tm ORDER BY r1, r2 DESC;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT r1, r2 FROM tm ORDER BY r1, r2 DESC;
--                                      QUERY PLAN
--    Sort (actual rows=3.00 loops=1)
--      Sort Key: r1, r2 DESC
--      Sort Method: quicksort
--      ->  Unique (actual rows=3.00 loops=1)
--            ->  Distinct Index Scan using tm_pkey on tm (actual rows=3.00 loops=1)
--                  Distinct Keys: r1, r2
--   (6 rows)
--   SELECT DISTINCT r1, r2 FROM tm ORDER BY r1, r2 DESC;
--    r1 | r2
--     0 |  2
--     1 |  1
--     2 |  0
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

DROP TABLE tm;

-- Aggregates.
-- Unless the aggregate is pushed down into distinct index scan,
-- cannot currently push down DISTINCT.
\set query ':P SELECT DISTINCT r1, COUNT(r1) FROM t GROUP BY r1;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: HashAggregate, Seq Scan -> GroupAggregate, Index Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(t) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT r1, COUNT(r1) FROM t GROUP BY r1;
--                                  QUERY PLAN
--    HashAggregate (actual rows=2.00 loops=1)
--      Group Key: r1, count(*)
--      ->  GroupAggregate (actual rows=2.00 loops=1)
--            Group Key: r1
--            ->  Index Scan using t_pkey on t (actual rows=2000.00 loops=1)
--   (5 rows)
--   SELECT DISTINCT r1, COUNT(r1) FROM t GROUP BY r1;
--    r1 | count
--     1 |  1000
--     2 |  1000
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Window Funcs.
-- Same reasoning applies to window funcs as well.
\set query ':P SELECT DISTINCT r1, COUNT(r1) OVER (PARTITION BY r1) FROM t;'
\i :run_query

SELECT DISTINCT r1 FROM t WHERE r1 = 1 AND r2 IN (0, 1);

-- DISTINCT ON query for regression purposes.
SELECT DISTINCT ON (r1) r1, r2 FROM t ORDER BY r1, r2;

DROP TABLE t;

-- #22822: Include columns of an index are not sorted.
CREATE TABLE kv(k INT, v1 INT, v2 INT);
CREATE INDEX kv_idx ON kv (k ASC) INCLUDE (v1, v2);
INSERT INTO kv (SELECT i%10, i%10, i%10 FROM GENERATE_SERIES(1, 100) AS i);

-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(kv) */
-- Output with yb_enable_cbo = on:
--                                 QUERY PLAN
--    HashAggregate (actual rows=10.00 loops=1)
--      Group Key: k, v1, v2
--      ->  Index Only Scan using kv_idx on kv (actual rows=100.00 loops=1)
--            Heap Fetches: 0
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF)
SELECT DISTINCT k, v1, v2 FROM kv;
RESET yb_enable_cbo;

SELECT DISTINCT k, v1, v2 FROM kv ORDER BY k;

DROP TABLE kv;
-- Test #22923
CREATE TABLE demo(k INT, x INT, v INT, a INT, d DATE, PRIMARY KEY(k,x,v,d));

EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF)
SELECT v FROM (SELECT DISTINCT v FROM demo WHERE k=1 AND x=1) foo;

DROP TABLE demo;

-- Test #32692: DISTINCT over UNION ALL or partitioned table was failing with "could not find pathkey item to sort"
CREATE TABLE u1(a INT);
CREATE TABLE u2(a INT);
CREATE INDEX u1_a_idx ON u1 (a ASC);
CREATE INDEX u2_a_idx ON u2 (a ASC);
INSERT INTO u1 (SELECT i%2 FROM GENERATE_SERIES(1, 100) AS i);
INSERT INTO u2 (SELECT i%3 FROM GENERATE_SERIES(1, 100) AS i);

-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Merge Append -> Append, Sort.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(u1 u1_a_idx) IndexOnlyScan(u2 u2_a_idx) */
-- Output with yb_enable_cbo = on:
--                                 QUERY PLAN
--    Unique
--      ->  Sort
--            Sort Key: u1.a
--            ->  Append
--                  ->  Unique
--                        ->  Distinct Index Only Scan using u1_a_idx on u1
--                              Distinct Keys: u1.a
--                  ->  Unique
--                        ->  Distinct Index Only Scan using u2_a_idx on u2
--                              Distinct Keys: u2.a
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF)
SELECT DISTINCT x FROM (SELECT a FROM u1 UNION ALL SELECT a FROM u2) s(x) ORDER BY 1;
RESET yb_enable_cbo;

SELECT DISTINCT x FROM (SELECT a FROM u1 UNION ALL SELECT a FROM u2) s(x) ORDER BY 1;

DROP TABLE u1;
DROP TABLE u2;

CREATE TABLE pt(k INT, v INT) PARTITION BY RANGE (k);
CREATE TABLE pt1 PARTITION OF pt FOR VALUES FROM (0) TO (5);
CREATE TABLE pt2 PARTITION OF pt FOR VALUES FROM (5) TO (10);
CREATE INDEX pt_v_idx ON pt (v ASC);
INSERT INTO pt (SELECT i%10, i%3 FROM GENERATE_SERIES(1, 100) AS i);

-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Merge Append -> Append, Sort.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(pt_1 pt1_v_idx) IndexOnlyScan(pt_2 pt2_v_idx) */
-- Output with yb_enable_cbo = on:
--                                     QUERY PLAN
--    Unique
--      ->  Sort
--            Sort Key: pt.v
--            ->  Append
--                  ->  Unique
--                        ->  Distinct Index Only Scan using pt1_v_idx on pt1 pt_1
--                              Distinct Keys: pt_1.v
--                  ->  Unique
--                        ->  Distinct Index Only Scan using pt2_v_idx on pt2 pt_2
--                              Distinct Keys: pt_2.v
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT DISTINCT v FROM pt ORDER BY 1;
RESET yb_enable_cbo;

SELECT DISTINCT v FROM pt ORDER BY 1;

DROP TABLE pt;
