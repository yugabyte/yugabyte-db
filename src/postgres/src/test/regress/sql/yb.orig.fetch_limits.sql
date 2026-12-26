-- If size limit is exceeded, last row has to be rescanned by the next request.
-- The rescan is not counted again in the rows scanned metrics, which report each
-- row once, but with too large row and too low size limit it means an extra read
-- request for each row, except the last on the tablet.
-- Use explicit number of tablets to achieve predictable number of rows scanned
CREATE TABLE t_large(a int primary key, v varchar(1000)) SPLIT INTO 3 TABLETS;
INSERT INTO t_large SELECT g, REPEAT('x', 1000) FROM generate_series(1, 5000) g;
CREATE INDEX t_large_v_idx_asc ON t_large(v ASC);

CREATE TABLE t_medium (a int primary key, v varchar(100)) SPLIT INTO 3 TABLETS;
INSERT INTO t_medium SELECT g, REPEAT('x', 100) FROM generate_series(1, 5000) g;
CREATE INDEX t_medium_v_idx_asc ON t_medium(v ASC);

CREATE TABLE t_small (a int primary key, v varchar(25)) SPLIT INTO 3 TABLETS;
INSERT INTO t_small SELECT g, REPEAT('x', 25) FROM generate_series(1, 5000) g;
CREATE INDEX t_small_v_idx_asc ON t_small(v ASC);

-- #### default limits just use the row limit ####
-- seq scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small;
-- index scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '';
-- index only scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_large WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_medium WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_small WHERE v > '';

-- #### size limit is less than row size ####
SET yb_fetch_size_limit TO '256';
-- seq scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large;
-- index scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
-- index only scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_large WHERE v > '';

-- #### bounded by size limit when row limit is higher ####
SET yb_fetch_size_limit TO '1kB';
-- seq scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium;
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small;
-- index scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '';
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
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '';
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
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '' LIMIT 1;
-- index only scan
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_large WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_medium WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_small WHERE v > '';

-- #### yb_scale_fetch_row_limit ####
-- A send of fewer requests than the select parallelism (6 on this 3-tserver cluster) raises their
-- row limit, so the send fetches as many rows as a full fan-out would.
RESET yb_fetch_row_limit;
RESET yb_fetch_size_limit;
SET yb_scale_fetch_row_limit = on;
-- seq scan: 3 tablets, so 2x the row limit
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small;
-- index scan and index only scan: 1 index tablet, so 6x the row limit
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_small WHERE v > '';
-- a LIMIT still caps the raised row limit
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_small WHERE v > '' LIMIT 1500;
-- the size limit still applies
SET yb_fetch_size_limit TO '64kB';
EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_small WHERE v > '';
RESET yb_fetch_size_limit;
RESET yb_scale_fetch_row_limit;

--
-- #22648: Avoid duplicate rows for index-scans where the table request does not fit into 1 response
--
create table test_correct(a int, b int, c text);
insert into test_correct select i, i, repeat('1234567890', 100) from generate_series(1, 20) i;
create index on test_correct(a asc);
set yb_fetch_size_limit = '1kB';
explain (analyze, costs off, timing off, summary off) select * from test_correct where a < 20 and b % 5 = 0;
select a, b, substring(c, 0, 10) from test_correct where a < 20 and b % 5 = 0 order by a;

-- #### parallel fetch limits ####
-- Note: effects of this ANALYZE spill into the following tests (yb.orig.fetch_limits_joins).
ANALYZE t_large, t_medium, t_small;
set yb_enable_cbo = on;
set yb_test_force_parallel = 'force';
set max_parallel_workers = 0;
set yb_fetch_row_limit = 10;
set yb_parallel_fetch_row_limit = 0;
set yb_parallel_fetch_size_limit = 0;

/*+ SeqScan(t_large) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large;
/*+ SeqScan(t_medium) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium;
/*+ SeqScan(t_small) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small;
-- index scan
/*+ IndexScan(t_large t_large_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
/*+ IndexScan(t_medium t_medium_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium WHERE v > '';
/*+ IndexScan(t_small t_small_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '';
-- index only scan
/*+ IndexOnlyScan(t_large t_large_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_large WHERE v > '';
/*+ IndexOnlyScan(t_medium t_medium_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_medium WHERE v > '';
/*+ IndexOnlyScan(t_small t_small_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_small WHERE v > '';

set yb_parallel_fetch_row_limit = 100;
set yb_parallel_fetch_size_limit = 0;

/*+ SeqScan(t_large) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large;
/*+ SeqScan(t_medium) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium;
/*+ SeqScan(t_small) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small;
-- index scan
/*+ IndexScan(t_large t_large_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
/*+ IndexScan(t_medium t_medium_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium WHERE v > '';
/*+ IndexScan(t_small t_small_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '';
-- index only scan
/*+ IndexOnlyScan(t_large t_large_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_large WHERE v > '';
/*+ IndexOnlyScan(t_medium t_medium_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_medium WHERE v > '';
/*+ IndexOnlyScan(t_small t_small_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_small WHERE v > '';

set yb_parallel_fetch_row_limit = 0;
set yb_parallel_fetch_size_limit = 10240; -- 10kB

/*+ SeqScan(t_large) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large;
/*+ SeqScan(t_medium) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium;
/*+ SeqScan(t_small) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small;
-- index scan
/*+ IndexScan(t_large t_large_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_large WHERE v > '';
/*+ IndexScan(t_medium t_medium_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_medium WHERE v > '';
/*+ IndexScan(t_small t_small_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT * FROM t_small WHERE v > '';
-- index only scan
/*+ IndexOnlyScan(t_large t_large_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_large WHERE v > '';
/*+ IndexOnlyScan(t_medium t_medium_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_medium WHERE v > '';
/*+ IndexOnlyScan(t_small t_small_v_idx_asc) */ EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF) SELECT v FROM t_small WHERE v > '';

reset yb_enable_cbo;
reset yb_test_force_parallel;
reset max_parallel_workers;
reset yb_fetch_row_limit;
reset yb_parallel_fetch_row_limit;
reset yb_parallel_fetch_size_limit;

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
