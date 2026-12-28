-- GROUP BY pushdown, parallel plans.
--
-- Each worker pushes down its Partial GroupAggregate over its ranges of the
-- parallel scan, and the Finalize GroupAggregate above the Gather combines
-- them. Each query runs with pushdown off and then on, and the two checksums
-- must match. yb.orig.groupby_pushdown has the serial plans.

SET yb_enable_group_by_pushdown = on;
SET enable_hashagg = off;
SET parallel_setup_cost = 0;
-- A high tuple cost makes the planner aggregate in the workers.
SET parallel_tuple_cost = 1000;
SET min_parallel_index_scan_size = 0;
SET yb_parallel_range_rows = 10;
SET max_parallel_workers_per_gather = 2;

--
-- X1) Parallel Index Scan and Index Only Scan
--
-- The split points are inside groups, so the rows of one group can be read by
-- more than one worker. The planner can use Gather or Gather Merge, so each
-- query turns off the one it does not test. The last query reads the index
-- backward.
CREATE TABLE t (k int, id int, g int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((50, 505), (100, 1003));
INSERT INTO t
  SELECT i / 10, i, i / 25, CASE WHEN i % 7 = 0 THEN NULL ELSE i END
  FROM generate_series(1, 2000) i;
CREATE INDEX t_g ON t (g ASC, id ASC) INCLUDE (v) SPLIT AT VALUES ((30, 760));
ANALYZE t;
SET enable_gathermerge = off;
EXPLAIN (COSTS OFF) SELECT /*+ Parallel(t 2 hard) IndexScan(t t_pkey) */
  count(*), md5(string_agg(q::text, ',' ORDER BY k))
  FROM (SELECT k, count(*), count(v), sum(v), min(v), max(v), avg(v)
        FROM t WHERE k < 120 GROUP BY k) q;
SET yb_enable_group_by_pushdown = off;
SELECT /*+ Parallel(t 2 hard) IndexScan(t t_pkey) */
  count(*), md5(string_agg(q::text, ',' ORDER BY k))
  FROM (SELECT k, count(*), count(v), sum(v), min(v), max(v), avg(v)
        FROM t WHERE k < 120 GROUP BY k) q;
SET yb_enable_group_by_pushdown = on;
SELECT /*+ Parallel(t 2 hard) IndexScan(t t_pkey) */
  count(*), md5(string_agg(q::text, ',' ORDER BY k))
  FROM (SELECT k, count(*), count(v), sum(v), min(v), max(v), avg(v)
        FROM t WHERE k < 120 GROUP BY k) q;
EXPLAIN (COSTS OFF) SELECT /*+ Parallel(t 2 hard) IndexOnlyScan(t t_g) */
  count(*), md5(string_agg(q::text, ',' ORDER BY g))
  FROM (SELECT g, count(*), sum(v), min(v), max(v) FROM t GROUP BY g) q;
SET yb_enable_group_by_pushdown = off;
SELECT /*+ Parallel(t 2 hard) IndexOnlyScan(t t_g) */
  count(*), md5(string_agg(q::text, ',' ORDER BY g))
  FROM (SELECT g, count(*), sum(v), min(v), max(v) FROM t GROUP BY g) q;
SET yb_enable_group_by_pushdown = on;
SELECT /*+ Parallel(t 2 hard) IndexOnlyScan(t t_g) */
  count(*), md5(string_agg(q::text, ',' ORDER BY g))
  FROM (SELECT g, count(*), sum(v), min(v), max(v) FROM t GROUP BY g) q;
RESET enable_gathermerge;
SET enable_sort = off;
EXPLAIN (COSTS OFF) SELECT /*+ Parallel(t 2 hard) IndexScan(t t_pkey) */
  count(*), md5(string_agg(q::text, ',' ORDER BY k))
  FROM (SELECT k, count(*), count(v), sum(v), min(v), max(v), avg(v)
        FROM t WHERE k < 120 GROUP BY k ORDER BY k) q;
SET yb_enable_group_by_pushdown = off;
SELECT /*+ Parallel(t 2 hard) IndexScan(t t_pkey) */
  count(*), md5(string_agg(q::text, ',' ORDER BY k))
  FROM (SELECT k, count(*), count(v), sum(v), min(v), max(v), avg(v)
        FROM t WHERE k < 120 GROUP BY k ORDER BY k) q;
SET yb_enable_group_by_pushdown = on;
SELECT /*+ Parallel(t 2 hard) IndexScan(t t_pkey) */
  count(*), md5(string_agg(q::text, ',' ORDER BY k))
  FROM (SELECT k, count(*), count(v), sum(v), min(v), max(v), avg(v)
        FROM t WHERE k < 120 GROUP BY k ORDER BY k) q;
EXPLAIN (COSTS OFF) SELECT /*+ Parallel(t 2 hard) IndexScan(t t_pkey) */
  count(*), md5(string_agg(q::text, ',' ORDER BY k DESC))
  FROM (SELECT k, count(*), count(v), sum(v), min(v), max(v), avg(v)
        FROM t WHERE k < 120 GROUP BY k ORDER BY k DESC) q;
SET yb_enable_group_by_pushdown = off;
SELECT /*+ Parallel(t 2 hard) IndexScan(t t_pkey) */
  count(*), md5(string_agg(q::text, ',' ORDER BY k DESC))
  FROM (SELECT k, count(*), count(v), sum(v), min(v), max(v), avg(v)
        FROM t WHERE k < 120 GROUP BY k ORDER BY k DESC) q;
SET yb_enable_group_by_pushdown = on;
SELECT /*+ Parallel(t 2 hard) IndexScan(t t_pkey) */
  count(*), md5(string_agg(q::text, ',' ORDER BY k DESC))
  FROM (SELECT k, count(*), count(v), sum(v), min(v), max(v), avg(v)
        FROM t WHERE k < 120 GROUP BY k ORDER BY k DESC) q;
DROP TABLE t;

--
-- X2) Leaf partition named directly
--
-- A serial plan pushes down the GROUP BY on a leaf partition that the query
-- names directly, but not on one that it reaches through its parent. A
-- parallel worker cannot tell the two apart, so the workers aggregate in
-- Postgres. The leader can, so it pushes down its own part of the scan, and
-- EXPLAIN shows the leader's plan. p_1 has the rows of t in X1. The query is
-- the Gather Merge query of X1, and enable_sort is still off for it.
CREATE TABLE p (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  PARTITION BY RANGE (k);
CREATE TABLE p_1 PARTITION OF p FOR VALUES FROM (0) TO (1000)
  SPLIT AT VALUES ((50, 505), (100, 1003));
INSERT INTO p
  SELECT i / 10, i, CASE WHEN i % 7 = 0 THEN NULL ELSE i END
  FROM generate_series(1, 2000) i;
ANALYZE p_1;
EXPLAIN (COSTS OFF) SELECT /*+ Parallel(p_1 2 hard) IndexScan(p_1 p_1_pkey) */
  count(*), md5(string_agg(q::text, ',' ORDER BY k))
  FROM (SELECT k, count(*), count(v), sum(v), min(v), max(v), avg(v)
        FROM p_1 WHERE k < 120 GROUP BY k ORDER BY k) q;
SET yb_enable_group_by_pushdown = off;
SELECT /*+ Parallel(p_1 2 hard) IndexScan(p_1 p_1_pkey) */
  count(*), md5(string_agg(q::text, ',' ORDER BY k))
  FROM (SELECT k, count(*), count(v), sum(v), min(v), max(v), avg(v)
        FROM p_1 WHERE k < 120 GROUP BY k ORDER BY k) q;
SET yb_enable_group_by_pushdown = on;
SELECT /*+ Parallel(p_1 2 hard) IndexScan(p_1 p_1_pkey) */
  count(*), md5(string_agg(q::text, ',' ORDER BY k))
  FROM (SELECT k, count(*), count(v), sum(v), min(v), max(v), avg(v)
        FROM p_1 WHERE k < 120 GROUP BY k ORDER BY k) q;
DROP TABLE p;
