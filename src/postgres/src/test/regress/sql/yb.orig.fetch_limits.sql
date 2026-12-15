-- TODO(#29196): [plan-regression][coverage-loss] 15 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
-- If size limit is exceeded, last row has to be rescanned by the next request.
-- The rescan is not counted again in the rows scanned metrics, which report each
-- row once, but with too large row and too low size limit it means an extra read
-- request for each row, except the last on the tablet.
-- Use explicit number of tablets to achieve predictable number of rows scanned
CREATE TABLE t_large(a int primary key, v varchar(1000)) SPLIT INTO 3 TABLETS;
INSERT INTO t_large SELECT g, REPEAT('x', 1000) FROM generate_series(1, 5000) g;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements in yb.orig.fetch_limits_joins. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_large_v_idx_asc ON t_large(v ASC);
RESET yb_enable_cbo;

CREATE TABLE t_medium (a int primary key, v varchar(100)) SPLIT INTO 3 TABLETS;
INSERT INTO t_medium SELECT g, REPEAT('x', 100) FROM generate_series(1, 5000) g;
CREATE INDEX t_medium_v_idx_asc ON t_medium(v ASC);

CREATE TABLE t_small (a int primary key, v varchar(25)) SPLIT INTO 3 TABLETS;
INSERT INTO t_small SELECT g, REPEAT('x', 25) FROM generate_series(1, 5000) g;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements in yb.orig.fetch_limits_joins. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_small_v_idx_asc ON t_small(v ASC);
RESET yb_enable_cbo;

-- #### default limits just use the row limit ####
-- seq scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small;
-- index scan
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_large_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_large t_large_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t_large (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 2
--      Storage Table Read Ops: 6
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_medium_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_medium t_medium_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                        QUERY PLAN
--    Seq Scan on t_medium (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 2
--      Storage Table Read Ops: 6
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium WHERE v > '';
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_small_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_small t_small_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t_small (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 2
--      Storage Table Read Ops: 6
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '';
RESET yb_enable_cbo;
-- index only scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_large WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_medium WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_small WHERE v > '';

-- #### size limit is less than row size ####
SET yb_fetch_size_limit TO '256';
-- seq scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large;
-- index scan
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_large_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_large t_large_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t_large (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 1696
--      Storage Table Read Ops: 5000
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
RESET yb_enable_cbo;
-- index only scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_large WHERE v > '';

-- #### bounded by size limit when row limit is higher ####
SET yb_fetch_size_limit TO '1kB';
-- seq scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small;
-- index scan
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_large_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_large t_large_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t_large (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 1696
--      Storage Table Read Ops: 5000
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_medium_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_medium t_medium_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                        QUERY PLAN
--    Seq Scan on t_medium (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 212
--      Storage Table Read Ops: 626
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium WHERE v > '';
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_small_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_small t_small_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t_small (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 68
--      Storage Table Read Ops: 201
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '';
RESET yb_enable_cbo;
-- index only scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_large WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_medium WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_small WHERE v > '';

SET yb_fetch_row_limit = 10000;
SET yb_fetch_size_limit = '1MB';
-- seq scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small;
-- index scan
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_large_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_large t_large_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t_large (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 2
--      Storage Table Read Ops: 6
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_medium_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_medium t_medium_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                        QUERY PLAN
--    Seq Scan on t_medium (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 1
--      Storage Table Read Ops: 3
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium WHERE v > '';
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_small_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_small t_small_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t_small (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 1
--      Storage Table Read Ops: 3
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '';
RESET yb_enable_cbo;
-- index only scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_large WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_medium WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_small WHERE v > '';

-- #### bounded by whatever is hit first: row or size limit ####
SET yb_fetch_size_limit TO '500kB';
-- seq scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small;
-- index scan
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_large_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_large t_large_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t_large (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 4
--      Storage Table Read Ops: 12
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_medium_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_medium t_medium_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                        QUERY PLAN
--    Seq Scan on t_medium (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 1
--      Storage Table Read Ops: 3
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium WHERE v > '';
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_small_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_small t_small_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t_small (actual rows=5000.00 loops=1)
--      Storage Filter: ((v)::text > ''::text)
--      Storage Table Read Requests: 1
--      Storage Table Read Ops: 3
--      Storage Table Rows Scanned: 5000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '';
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_small_v_idx_asc is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t_small t_small_v_idx_asc) */
-- Output with yb_enable_cbo = on:
--                         QUERY PLAN
--    Limit (actual rows=1.00 loops=1)
--      ->  Seq Scan on t_small (actual rows=1.00 loops=1)
--            Storage Filter: ((v)::text > ''::text)
--            Storage Table Read Requests: 1
--            Storage Table Read Ops: 3
--            Storage Table Rows Scanned: 3
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '' LIMIT 1;
RESET yb_enable_cbo;
-- index only scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_large WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_medium WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_small WHERE v > '';

--
-- #22648: Avoid duplicate rows for index-scans where the table request does not fit into 1 response
--
create table test_correct(a int, b int, c text);
insert into test_correct select i, i, repeat('1234567890', 100) from generate_series(1, 20) i;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
create index on test_correct(a asc);
RESET yb_enable_cbo;
set yb_fetch_size_limit = '1kB';
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index test_correct_a_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test_correct test_correct_a_idx) */
-- Output with yb_enable_cbo = on:
--                        QUERY PLAN
--    Seq Scan on test_correct (actual rows=3.00 loops=1)
--      Storage Filter: ((a < 20) AND ((b % 5) = 0))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
explain (analyze, costs off, timing off, summary off) select * from test_correct where a < 20 and b % 5 = 0;
RESET yb_enable_cbo;
select a, b, substring(c, 0, 10) from test_correct where a < 20 and b % 5 = 0 order by a;

--
-- #33454: A scan driven by a colocated index reads the index and the table in one request.  A
-- response that reaches the size limit drops its last row, which the request that follows reads
-- again along with the index row that produced it, and both are counted once.  Rows are sized so
-- that one fits under the size limit and two do not, since a row wider than the limit truncates
-- nothing.
--
CREATE DATABASE colo WITH colocation = true;
\c colo
CREATE TABLE t_colo(k int PRIMARY KEY, a int, v varchar(600));
INSERT INTO t_colo SELECT g, 1, REPEAT('x', 600) FROM generate_series(1, 200) g;
CREATE INDEX ON t_colo(a ASC, k ASC);
SET enable_seqscan = off;
SET yb_fetch_size_limit = '1kB';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_colo WHERE a = 1;
