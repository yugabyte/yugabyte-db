-- GROUP BY pushdown, plans that are pushed down.
--
-- A sorted GroupAggregate is pushed down when it sits directly above an Index
-- Scan on a primary key, or an Index Only Scan on a secondary index, and its
-- group keys are the leading index columns. DocDB returns one partial per
-- group per page, and the Agg merges the partials of a group with each
-- aggregate's combine function. EXPLAIN shows Partial Aggregate on the scan.
-- The aggregates are sum, min, max, count, and avg of an int2 or int4 column.
-- An aggregate argument is a column or a constant.
--
-- Hashing is off for the whole file so that every Agg is sorted, and each
-- query has a scan hint so that its plan does not depend on costs. Cases with
-- the same table schema share one table and replace its rows when they need
-- other rows. yb.orig.groupby_pushdown_negative has the plans that are not
-- pushed down, and yb.orig.groupby_pushdown_parallel has the parallel plans.

SET yb_enable_group_by_pushdown to on;
SET enable_hashagg = off;

--
-- P1) Primary key Index Scan and secondary Index Only Scan
--
CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))
  SPLIT AT VALUES ((3), (6));
CREATE INDEX t_v_idx ON t (v ASC) SPLIT AT VALUES ((10), (20));
INSERT INTO t VALUES (1, 0), (2, 0), (3, 10), (4, 10), (5, 20), (6, 30);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(k), MIN(k), MAX(k), COUNT(k), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(k), MIN(k), MAX(k), COUNT(k), COUNT(*) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, SUM(v), MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  v, SUM(v), MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
-- A range condition on the group key is an Index Cond and needs no recheck.
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, SUM(v), MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t
  WHERE v > 10 GROUP BY v ORDER BY v;
-- The grouped pushdown must not break the plain one. A plain aggregate is
-- still pushed down when the SELECT list also has a constant.
EXPLAIN (COSTS OFF) /*+ SeqScan(t) */
  SELECT 1, count(*), sum(v) FROM t;
SELECT /*+ SeqScan(t) */ 1, count(*), sum(v) FROM t;

--
-- P2) Group key fully bound by IN
--
-- IN on every key column makes point lookups. A grouped read keeps the
-- original binds and is not rewritten into a ybctid batch. An ordered ybctid
-- batch is merged across tablets by one order tag per row, which grouped
-- partials do not have. The IN values are on three tablets. The backward scan
-- returns the groups from high to low.
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v) FROM t WHERE k IN (2, 4, 6) GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v) FROM t WHERE k IN (2, 4, 6) GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v) FROM t WHERE k IN (2, 4, 6) GROUP BY k ORDER BY k DESC;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v) FROM t WHERE k IN (2, 4, 6) GROUP BY k ORDER BY k DESC;
DROP TABLE t;

--
-- P3) Large groups, and more groups than the fetch limit
--
CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))
  SPLIT AT VALUES ((10000), (20000));
INSERT INTO t SELECT i, i % 10 FROM generate_series(1, 30000) i;
CREATE INDEX t_v_idx ON t (v ASC) SPLIT AT VALUES ((3), (8));
-- A group has 3000 rows, more than yb_fetch_row_limit. The limit counts
-- groups, so each tablet still answers in one page.
EXPLAIN (DIST, ANALYZE, COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, SUM(v), MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  v, SUM(v), MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
EXPLAIN (DIST, ANALYZE, COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, SUM(v), MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t
  WHERE v < 9 AND v >= 3 GROUP BY v ORDER BY v;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  v, SUM(v), MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t
  WHERE v < 9 AND v >= 3 GROUP BY v ORDER BY v;
-- With a limit of 2, the three tablets return their 3, 5 and 2 groups in
-- pages of at most two groups.
SET yb_fetch_row_limit = 2;
EXPLAIN (DIST, ANALYZE, COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, SUM(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  v, SUM(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
RESET yb_fetch_row_limit;
-- The primary key has 30000 groups of one row. Each tablet has about 10000 of
-- them, more than the default yb_fetch_row_limit of 1024, so it returns them
-- in several pages. The outer aggregate keeps the output short. The results
-- must match the run with the GUC off.
EXPLAIN (DIST, ANALYZE, COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT count(*), sum(c), sum(s) FROM
    (SELECT k, count(*) AS c, sum(v) AS s FROM t GROUP BY k) q;
SELECT /*+ IndexScan(t t_pkey) */ count(*), sum(c), sum(s) FROM
  (SELECT k, count(*) AS c, sum(v) AS s FROM t GROUP BY k) q;
SET yb_enable_group_by_pushdown = off;
SELECT /*+ IndexScan(t t_pkey) */ count(*), sum(c), sum(s) FROM
  (SELECT k, count(*) AS c, sum(v) AS s FROM t GROUP BY k) q;
SET yb_enable_group_by_pushdown = on;
DROP TABLE t;

--
-- P4) Empty table
--
-- P4 to P20 share this table. Its splits cut group 1 into three tablets and
-- group 2 into two, so DocDB returns more than one partial for them. v2 is
-- only for P8.
CREATE TABLE t (k int, id int, v int, v2 int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((1, 2), (1, 3), (2, 2));
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;

--
-- P5) Groups split across tablets
--
-- The scan returns six partials for three groups.
INSERT INTO t VALUES
  (1, 1, 10), (1, 2, 20), (1, 3, 30),
  (2, 1, 5), (2, 2, 7), (2, 3, 8),
  (3, 1, 40), (3, 2, 1);
EXPLAIN (DIST, ANALYZE, COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
-- LIMIT and OFFSET above the merged groups.
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k LIMIT 2;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k LIMIT 2;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k OFFSET 1 LIMIT 1;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k OFFSET 1 LIMIT 1;
-- A WindowAgg and a DISTINCT above the merged groups.
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, count(*) AS cnt, sum(count(*)) OVER () AS total
  FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, count(*) AS cnt, sum(count(*)) OVER () AS total
  FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT DISTINCT k, count(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  DISTINCT k, count(*) FROM t GROUP BY k ORDER BY k;

--
-- P6) Constant arguments
--
-- DocDB evaluates a constant argument once for each row. avg of a constant is
-- pushed down as a sum and a count, as avg of a column is. The results must
-- match the run with the GUC off.
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(1), count(1), min(1) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(1), count(1), min(1) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(NULL::int) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(NULL::int) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, avg(2), count(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, avg(2), count(*) FROM t GROUP BY k ORDER BY k;
SET yb_enable_group_by_pushdown TO off;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(1), count(1), min(1) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(NULL::int) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, avg(2), count(*) FROM t GROUP BY k ORDER BY k;
SET yb_enable_group_by_pushdown TO on;

--
-- P7) Leading key IN and equality on the next key
--
-- Point lookups as in P2, on a two-column key. The three rows are on three
-- tablets, and the scan runs forward and backward.
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v), count(*) FROM t
  WHERE k IN (1, 2, 3) AND id = 1 GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t
  WHERE k IN (1, 2, 3) AND id = 1 GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v), count(*) FROM t
  WHERE k IN (1, 2, 3) AND id = 1 GROUP BY k ORDER BY k DESC;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t
  WHERE k IN (1, 2, 3) AND id = 1 GROUP BY k ORDER BY k DESC;

--
-- P8) Aggregate inputs that differ from the group key and from each other
--
DELETE FROM t;
INSERT INTO t VALUES
  (1, 1, 10, 100), (1, 2, 20, 50),
  (2, 1, 5, 40), (2, 2, NULL, 60),
  (3, 1, 7, NULL);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), MIN(v), MAX(v), COUNT(v), MAX(v2), COUNT(*) FROM t
  GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), MIN(v), MAX(v), COUNT(v), MAX(v2), COUNT(*) FROM t
  GROUP BY k ORDER BY k;

--
-- P9) One-group pages
--
-- DocDB checks yb_fetch_row_limit only between groups. With a limit of 1, a
-- page holds one group, aggregated over all the rows that the tablet has of
-- it. The GROUP BY has no ORDER BY. The outer ORDER BY only keeps the output
-- stable.
DELETE FROM t;
INSERT INTO t SELECT 1, i, i FROM generate_series(1, 12) i;
INSERT INTO t SELECT 2, i, i * 2 FROM generate_series(1, 12) i;
INSERT INTO t SELECT 3, i, i * 3 FROM generate_series(1, 8) i;
SET yb_fetch_row_limit = 1;
EXPLAIN (DIST, ANALYZE, COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k;
SELECT * FROM (
  SELECT /*+ IndexScan(t t_pkey) */ k, SUM(v) AS s, COUNT(*) AS c
  FROM t GROUP BY k
) q ORDER BY k;
RESET yb_fetch_row_limit;

--
-- P10) NULL aggregate inputs
--
-- count(v) skips NULLs and count(*) does not. The only row of group 1 on the
-- second tablet has a NULL v, so that partial has a NULL sum.
DELETE FROM t;
INSERT INTO t VALUES
  (1, 1, 10), (1, 2, NULL), (1, 3, 20),
  (2, 1, 5), (2, 2, NULL),
  (3, 1, NULL), (3, 2, 7);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, COUNT(v), COUNT(*), SUM(v) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, COUNT(v), COUNT(*), SUM(v) FROM t GROUP BY k ORDER BY k;
-- Every v of group 1 is NULL, so its sum is NULL.
DELETE FROM t;
INSERT INTO t VALUES
  (1, 1, NULL), (1, 2, NULL),
  (2, 1, 5), (2, 2, NULL);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(v), COUNT(*) FROM t GROUP BY k ORDER BY k;

--
-- P11) int8 partial combine
--
-- Two tablets, one group. Each partial is INT_MAX, and combining them must
-- stay in int8 (4294967294), not wrap.
DELETE FROM t;
INSERT INTO t VALUES (1, 1, 2147483647), (1, 2, 2147483647);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v) FROM t GROUP BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v) FROM t GROUP BY k;

--
-- P12) Uncommitted writes in the same transaction
--
DELETE FROM t;
INSERT INTO t VALUES (1, 1, 10), (2, 1, 20), (2, 2, 21), (3, 1, 30);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
BEGIN;
INSERT INTO t VALUES (2, 3, 22), (4, 1, 40);
DELETE FROM t WHERE k = 1;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
SAVEPOINT s;
UPDATE t SET v = v + 100 WHERE k = 2;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
ROLLBACK TO SAVEPOINT s;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
ROLLBACK;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
INSERT INTO t VALUES (3, 2, 31);
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
COMMIT;

--
-- P13) Cursor fetching one group at a time
--
-- P13 to P16 use these rows.
DELETE FROM t;
INSERT INTO t VALUES
  (1, 1, 10), (2, 1, 20), (2, 2, 21), (2, 3, 22), (3, 1, 30);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
BEGIN;
DECLARE c CURSOR FOR
  SELECT /*+ IndexScan(t t_pkey) */
    k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
FETCH 1 FROM c;
FETCH 1 FROM c;
FETCH 1 FROM c;
FETCH 1 FROM c;
CLOSE c;
COMMIT;

--
-- P14) Generic plan with a parameter
--
SET plan_cache_mode = force_generic_plan;
PREPARE q(int) AS
  SELECT /*+ IndexScan(t t_pkey) */
    k, sum(v), count(*) FROM t WHERE k > $1 GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) EXECUTE q(1);
EXECUTE q(0);
EXECUTE q(1);
EXECUTE q(2);
DEALLOCATE q;
RESET plan_cache_mode;

--
-- P15) Rescan
--
-- Each outer row rescans the aggregate with a new key bound. Group 2 is on
-- two tablets, so each rescan that reads it merges two partials. x = 4
-- matches no row, so the LATERAL subquery returns no rows. P21 uses t_outer
-- again.
CREATE TABLE t_outer (x int PRIMARY KEY);
INSERT INTO t_outer VALUES (1), (2), (3), (4);
EXPLAIN (COSTS OFF)
  /*+ SeqScan(o) IndexScan(t t_pkey) Set(enable_memoize off) */
  SELECT o.x, s.k, s.total, s.n
  FROM t_outer o,
    LATERAL (SELECT k, sum(v) AS total, count(*) AS n FROM t
             WHERE k >= o.x GROUP BY k) s
  ORDER BY o.x, s.k;
SELECT /*+ SeqScan(o) IndexScan(t t_pkey) Set(enable_memoize off) */
  o.x, s.k, s.total, s.n
FROM t_outer o,
  LATERAL (SELECT k, sum(v) AS total, count(*) AS n FROM t
           WHERE k >= o.x GROUP BY k) s
ORDER BY o.x, s.k;

--
-- P16) Rescan with a pending partial
--
-- LIMIT 1 stops the Agg after the first group. The first partial of the next
-- group is then pending in the scan slot. The rescan for the next outer row
-- must drop it and not merge it into the first group that it reads.
EXPLAIN (COSTS OFF)
  /*+ SeqScan(o) IndexScan(t t_pkey) Set(enable_memoize off) */
  SELECT o.x, s.k, s.total, s.n
  FROM t_outer o,
    LATERAL (SELECT k, sum(v) AS total, count(*) AS n FROM t
             WHERE k >= o.x GROUP BY k LIMIT 1) s
  ORDER BY o.x;
SELECT /*+ SeqScan(o) IndexScan(t t_pkey) Set(enable_memoize off) */
  o.x, s.k, s.total, s.n
FROM t_outer o,
  LATERAL (SELECT k, sum(v) AS total, count(*) AS n FROM t
           WHERE k >= o.x GROUP BY k LIMIT 1) s
ORDER BY o.x;

--
-- P17) Group key not selected, and GROUPING without grouping sets
--
-- The output can leave out the group key, and GROUPING(k) is 0 for every row
-- when there are no grouping sets.
DELETE FROM t;
INSERT INTO t SELECT k, id, k * 10 + id
  FROM generate_series(1, 3) k, generate_series(1, 3) id;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT count(*), sum(v) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */ count(*), sum(v) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, GROUPING(k), count(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, GROUPING(k), count(*) FROM t GROUP BY k ORDER BY k;

--
-- P18) Filter evaluated in DocDB
--
-- DocDB evaluates v > 10 (Storage Filter) before it aggregates. Group k = 1
-- has no row that passes, so it must not come back, and group k = 2 loses
-- rows on both sides of the split. The results must match the run with
-- pushdown off.
DELETE FROM t;
INSERT INTO t VALUES (1, 1, 1), (1, 2, 2), (2, 0, 5), (2, 1, 15), (2, 2, 8),
  (2, 3, 25), (2, 4, 30), (3, 1, 11), (3, 2, 12);
CREATE TABLE t2 (id int, k int, v int, PRIMARY KEY (id ASC));
INSERT INTO t2 SELECT k * 10 + id, k, v FROM t;
CREATE INDEX t2_k_idx ON t2 (k ASC, id ASC) INCLUDE (v)
  SPLIT AT VALUES ((2, 22));
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v), count(*) FROM t WHERE v > 10 GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t WHERE v > 10 GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t2 t2_k_idx) */
  SELECT k, sum(v), count(*) FROM t2 WHERE v > 10 GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t2 t2_k_idx) */
  k, sum(v), count(*) FROM t2 WHERE v > 10 GROUP BY k ORDER BY k;
SET yb_enable_group_by_pushdown = off;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t WHERE v > 10 GROUP BY k ORDER BY k;
SET yb_enable_group_by_pushdown = on;
DROP TABLE t2;

--
-- P19) Aggregates that share a transition state
--
-- An aggregate with the transition function, combine function and initial
-- value of another one shares its transition state. One partial is pushed for
-- the shared state and it is added once, for grouped and for plain pushdown.
-- The v + 0 argument is not pushed down and gives the results to match.
--
-- The test uses user-defined aggregates only because no two built-in
-- aggregates that are pushed down today share a state. The built-in ones that
-- do, such as sum(int8) with avg(int8) or avg(float8) with stddev(float8), are
-- not pushed down yet. Copies of sum and count are the only way to reach this
-- code until they are.
--
-- TODO: replace this section with built-in aggregates once two of them that
-- share a state are pushed down. The user-defined copies are pushed down only
-- because the pushdown check matches an aggregate by name (#34356), so this
-- section stops testing a shared state when that is fixed.
DELETE FROM t;
INSERT INTO t SELECT i % 3, i, i FROM generate_series(1, 12) i;
CREATE SCHEMA yb_gp_shared;
CREATE AGGREGATE yb_gp_shared.sum(int4)
  (sfunc = int4_sum, stype = int8, combinefunc = int8pl);
CREATE AGGREGATE yb_gp_shared.count(int4)
  (sfunc = int8inc_any, stype = int8, combinefunc = int8pl, initcond = '0');
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v), yb_gp_shared.sum(v), count(v), yb_gp_shared.count(v)
  FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), yb_gp_shared.sum(v), count(v), yb_gp_shared.count(v)
  FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v + 0), yb_gp_shared.sum(v + 0), count(v + 0),
         yb_gp_shared.count(v + 0)
  FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v + 0), yb_gp_shared.sum(v + 0), count(v + 0),
  yb_gp_shared.count(v + 0)
  FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ SeqScan(t) */
  SELECT sum(v), yb_gp_shared.sum(v), count(v), yb_gp_shared.count(v) FROM t;
SELECT /*+ SeqScan(t) */
  sum(v), yb_gp_shared.sum(v), count(v), yb_gp_shared.count(v) FROM t;
EXPLAIN (COSTS OFF) /*+ SeqScan(t) */
  SELECT sum(v + 0), yb_gp_shared.sum(v + 0), count(v + 0),
         yb_gp_shared.count(v + 0)
  FROM t;
SELECT /*+ SeqScan(t) */
  sum(v + 0), yb_gp_shared.sum(v + 0), count(v + 0),
  yb_gp_shared.count(v + 0)
  FROM t;
DROP AGGREGATE yb_gp_shared.sum(int4);
DROP AGGREGATE yb_gp_shared.count(int4);
DROP SCHEMA yb_gp_shared;

--
-- P20) Column added with a default after rows exist
--
-- The old rows have no stored w, so DocDB reads its default.
DELETE FROM t;
INSERT INTO t VALUES (1, 1, 10), (2, 1, 20), (2, 2, 21), (3, 1, 30);
ALTER TABLE t ADD COLUMN w int DEFAULT 5;
INSERT INTO t (k, id, v, w) VALUES (2, 3, 22, 7);
CREATE INDEX t_w_idx ON t (w ASC) INCLUDE (v);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(w), min(w), count(w) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(w), min(w), count(w) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_w_idx) */
  SELECT w, sum(v), count(*) FROM t GROUP BY w ORDER BY w;
SELECT /*+ IndexOnlyScan(t t_w_idx) */
  w, sum(v), count(*) FROM t GROUP BY w ORDER BY w;
DROP TABLE t;

--
-- P21) Secondary index with groups split across tablets
--
-- P21 to P23 share this table. The index splits are inside groups 1 and 2.
CREATE TABLE t (id int, k int, v int, PRIMARY KEY (id ASC));
INSERT INTO t VALUES
  (1, 1, 10), (2, 1, 20), (3, 1, 30),
  (4, 2, 5), (5, 2, 7), (6, 2, 8),
  (7, 3, 40), (8, 3, 1);
CREATE INDEX t_k_idx ON t (k ASC, id ASC) INCLUDE (v)
  SPLIT AT VALUES ((1, 3), (2, 5));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
-- Rescans of the Index Only Scan, as in P15 and P16.
EXPLAIN (COSTS OFF)
  /*+ SeqScan(o) IndexOnlyScan(t t_k_idx) Set(enable_memoize off) */
  SELECT o.x, s.k, s.total, s.n
  FROM t_outer o,
    LATERAL (SELECT k, sum(v) AS total, count(*) AS n FROM t
             WHERE k >= o.x GROUP BY k) s
  ORDER BY o.x, s.k;
SELECT /*+ SeqScan(o) IndexOnlyScan(t t_k_idx) Set(enable_memoize off) */
  o.x, s.k, s.total, s.n
FROM t_outer o,
  LATERAL (SELECT k, sum(v) AS total, count(*) AS n FROM t
           WHERE k >= o.x GROUP BY k) s
ORDER BY o.x, s.k;
EXPLAIN (COSTS OFF)
  /*+ SeqScan(o) IndexOnlyScan(t t_k_idx) Set(enable_memoize off) */
  SELECT o.x, s.k, s.total, s.n
  FROM t_outer o,
    LATERAL (SELECT k, sum(v) AS total, count(*) AS n FROM t
             WHERE k >= o.x GROUP BY k LIMIT 1) s
  ORDER BY o.x;
SELECT /*+ SeqScan(o) IndexOnlyScan(t t_k_idx) Set(enable_memoize off) */
  o.x, s.k, s.total, s.n
FROM t_outer o,
  LATERAL (SELECT k, sum(v) AS total, count(*) AS n FROM t
           WHERE k >= o.x GROUP BY k LIMIT 1) s
ORDER BY o.x;
DROP TABLE t_outer;

--
-- P22) Index Only Scan that aggregates a column other than the group key
--
DELETE FROM t;
CREATE INDEX t_v_idx ON t (v ASC) INCLUDE (k);
INSERT INTO t VALUES
  (1, 1, 10), (2, 2, 10),
  (3, 3, 20), (4, 4, 30),
  (5, 5, 20);
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, SUM(k), COUNT(*) FROM t GROUP BY v ORDER BY v;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  v, SUM(k), COUNT(*) FROM t GROUP BY v ORDER BY v;

--
-- P23) Primary key columns decoded from a secondary index
--
-- With yb_enable_primary_key_decode_from_index on, the planner appends the
-- primary key columns that the index lacks to the Index Only Scan's target
-- list. The scan slot then has more columns than the index, and the aggregates
-- must start after all of them. The results must match the run with the
-- setting off.
DROP INDEX t_k_idx;
DELETE FROM t;
INSERT INTO t SELECT i, i % 3, i FROM generate_series(1, 12) i;
CREATE INDEX t_k_idx ON t (k ASC, v ASC) SPLIT AT VALUES ((1, 7), (2, 5));
SET yb_enable_primary_key_decode_from_index = on;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, SUM(v), COUNT(*), AVG(v) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, SUM(v), COUNT(*), AVG(v) FROM t GROUP BY k ORDER BY k;
RESET yb_enable_primary_key_decode_from_index;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, SUM(v), COUNT(*), AVG(v) FROM t GROUP BY k ORDER BY k;
DROP TABLE t;

--
-- P24) Two-column secondary index
--
-- The keys are also written as ordinals and selected in another order than
-- the index.
CREATE TABLE t (id int, k1 int, k2 int, v int, PRIMARY KEY (id ASC));
INSERT INTO t VALUES
  (1, 1, 1, 10), (2, 1, 2, 20), (3, 1, 1, 5),
  (4, 2, 1, 7), (5, 2, 2, 8), (6, 2, 1, 3),
  (7, 3, 1, 4), (8, 3, 2, 6);
CREATE INDEX t_k_idx ON t (k1 ASC, k2 ASC) INCLUDE (v)
  SPLIT AT VALUES ((1, 2), (2, 2));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1, k2;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1, k2;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k1, k2, SUM(v), COUNT(*) FROM t GROUP BY 1, 2 ORDER BY 1, 2;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k1, k2, SUM(v), COUNT(*) FROM t GROUP BY 1, 2 ORDER BY 1, 2;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k2, k1, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1, k2;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k2, k1, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1, k2;
-- GROUP BY lists the keys in another order than the index, and the grouped
-- query has no ORDER BY. The planner reorders the keys to match the scan, so
-- the Agg's keys are still the leading index columns. The outer ORDER BY only
-- keeps the output stable.
EXPLAIN (COSTS OFF) SELECT * FROM (
  SELECT /*+ IndexOnlyScan(t t_k_idx) */ k1, k2, SUM(v) AS s, COUNT(*) AS c
  FROM t GROUP BY k2, k1
) q ORDER BY k1, k2;
SELECT * FROM (
  SELECT /*+ IndexOnlyScan(t t_k_idx) */ k1, k2, SUM(v) AS s, COUNT(*) AS c
  FROM t GROUP BY k2, k1
) q ORDER BY k1, k2;
-- That relies on enable_group_by_reordering. Without it the planner sorts by
-- (k2, k1) below the Agg, and nothing is pushed down.
SET enable_group_by_reordering = off;
EXPLAIN (COSTS OFF) SELECT * FROM (
  SELECT /*+ IndexOnlyScan(t t_k_idx) */ k1, k2, SUM(v) AS s, COUNT(*) AS c
  FROM t GROUP BY k2, k1
) q ORDER BY k1, k2;
RESET enable_group_by_reordering;
-- GROUP BY a prefix of the index key. The splits are inside groups 1 and 2.
DELETE FROM t;
INSERT INTO t VALUES
  (1, 1, 1, 10), (2, 1, 2, 20), (3, 1, 3, 30),
  (4, 2, 1, 5), (5, 2, 2, 7), (6, 2, 3, 8),
  (7, 3, 1, 40), (8, 3, 2, 1);
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
DROP TABLE t;

--
-- P25) SELECT list that omits or reorders the group keys
--
-- P25 and P26 share this table. The split is inside group (2, 1).
CREATE TABLE t (k1 int, k2 int, k3 int, v int,
                PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC))
  SPLIT AT VALUES ((2, 1, 2));
INSERT INTO t VALUES
  (1, 1, 1, 10), (1, 1, 2, 20),
  (1, 2, 1, 7),
  (2, 1, 1, 5), (2, 1, 2, 8),
  (2, 2, 1, 3);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT SUM(v), COUNT(*) FROM t GROUP BY k1, k2, k3 ORDER BY k1, k2, k3;
SELECT /*+ IndexScan(t t_pkey) */
  SUM(v), COUNT(*) FROM t GROUP BY k1, k2, k3 ORDER BY k1, k2, k3;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k3, k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2, k3 ORDER BY k1, k2, k3;
SELECT /*+ IndexScan(t t_pkey) */
  k3, k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2, k3 ORDER BY k1, k2, k3;
-- Group keys interleaved with aggregates in the SELECT list
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v), k2, COUNT(*), k3 FROM t GROUP BY k1, k2, k3 ORDER BY k1, k2, k3;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v), k2, COUNT(*), k3 FROM t GROUP BY k1, k2, k3 ORDER BY k1, k2, k3;
-- More visible outputs than keys plus aggregates (repeated aggregate, key
-- expression), and fewer than aggregates (aggregates combined in expressions)
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v), SUM(v), k1 + 1 FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v), SUM(v), k1 + 1 FROM t GROUP BY k1 ORDER BY k1;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT SUM(v) + MAX(v), COUNT(*) * 2 FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  SUM(v) + MAX(v), COUNT(*) * 2 FROM t GROUP BY k1 ORDER BY k1;
-- Group keys written as ordinals
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, k2, SUM(v), COUNT(*) FROM t GROUP BY 1, 2 ORDER BY 1, 2;
SELECT /*+ IndexScan(t t_pkey) */
  k1, k2, SUM(v), COUNT(*) FROM t GROUP BY 1, 2 ORDER BY 1, 2;

--
-- P26) Range condition on the leading key column
--
-- A plain range on the leading key column needs no recheck, so the GROUP BY
-- is pushed down. A ROW comparison does need one, see the negative tests.
DELETE FROM t;
INSERT INTO t SELECT k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v), COUNT(*) FROM t WHERE k1 > 1 GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v), COUNT(*) FROM t WHERE k1 > 1 GROUP BY k1 ORDER BY k1;
DROP TABLE t;
-- The same on a secondary index. P27 uses this table too.
CREATE TABLE t (id int, k1 int, k2 int, k3 int, v int, PRIMARY KEY (id ASC));
INSERT INTO t SELECT row_number() OVER (), k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
CREATE INDEX t_k_idx ON t (k1 ASC, k2 ASC, k3 ASC) INCLUDE (v)
  SPLIT AT VALUES ((2, 1, 2));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k1, SUM(v), COUNT(*) FROM t WHERE k1 > 1 GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k1, SUM(v), COUNT(*) FROM t WHERE k1 > 1 GROUP BY k1 ORDER BY k1;
DROP INDEX t_k_idx;

--
-- P27) ASC and DESC combinations on a three-column key
--
-- Each split cuts a (k1, k2) group, so the group arrives as two partials.
-- Each order is scanned forward and backward.
CREATE INDEX t_k_idx ON t (k1 ASC, k2 DESC, k3 ASC) INCLUDE (v)
  SPLIT AT VALUES ((2, 1, 2));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1, k2 DESC;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1, k2 DESC;
-- Backward scan
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1 DESC;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1 DESC;
DROP INDEX t_k_idx;
CREATE INDEX t_k_idx ON t (k1 DESC, k2 ASC, k3 DESC) INCLUDE (v)
  SPLIT AT VALUES ((2, 1, 2));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1 DESC, k2;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1 DESC, k2;
-- Backward scan
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
DROP INDEX t_k_idx;
DROP TABLE t;

-- The same on a primary key
CREATE TABLE t (k1 int, k2 int, k3 int, v int,
                PRIMARY KEY (k1 ASC, k2 DESC, k3 ASC))
  SPLIT AT VALUES ((2, 1, 2));
INSERT INTO t SELECT k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1, k2 DESC;
SELECT /*+ IndexScan(t t_pkey) */
  k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1, k2 DESC;
-- Backward scan
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1 DESC;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1 DESC;
DROP TABLE t;

CREATE TABLE t (k1 int, k2 int, k3 int, v int,
                PRIMARY KEY (k1 DESC, k2 ASC, k3 DESC))
  SPLIT AT VALUES ((2, 1, 2));
INSERT INTO t SELECT k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1 DESC, k2;
SELECT /*+ IndexScan(t t_pkey) */
  k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1 DESC, k2;
-- Backward scan
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
DROP TABLE t;

--
-- P28) One-group pages when the next key column is text or DESC
--
-- With a limit of 1, each page ends at a group boundary and the next page
-- resumes from there. The key column after the group key is text in the first
-- table and DESC in the second.
CREATE TABLE t (k int, r text, v int, PRIMARY KEY (k ASC, r ASC));
INSERT INTO t VALUES
  (1, 'aa', 10), (1, 'ab', 20), (1, 'ac', 30),
  (2, 'ba', 5), (2, 'bb', 7),
  (3, 'ca', 40);
SET yb_fetch_row_limit = 1;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
RESET yb_fetch_row_limit;
DROP TABLE t;

CREATE TABLE t (k int, r int, v int, PRIMARY KEY (k ASC, r DESC));
INSERT INTO t VALUES
  (1, 3, 10), (1, 2, 20), (1, 1, 30),
  (2, 2, 5), (2, 1, 7),
  (3, 1, 40);
SET yb_fetch_row_limit = 1;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
RESET yb_fetch_row_limit;
DROP TABLE t;

--
-- P29) Page that ends inside a group
--
-- A group splits across pages when the page's size limit is reached inside
-- it. DocDB checks the size on every row only when an aggregate's value can
-- grow, as max of text does. The long string in group 2 ends the first page
-- there, so the scan returns two partials for group 2 (4 rows for 3 groups),
-- and Postgres merges them.
CREATE TABLE t (k int, id int, s text COLLATE "C", PRIMARY KEY (k ASC, id ASC));
INSERT INTO t VALUES
  (1, 1, 'a'), (2, 1, 'b'), (2, 2, repeat('c', 4000)), (2, 3, 'd'),
  (3, 1, 'e');
SET yb_fetch_size_limit = '1kB';
EXPLAIN (DIST, ANALYZE, COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, left(max(s), 1), length(max(s)), count(*) FROM t GROUP BY k
  ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, left(max(s), 1), length(max(s)), count(*) FROM t GROUP BY k ORDER BY k;
RESET yb_fetch_size_limit;
-- min and max of long strings with one-group pages
DELETE FROM t;
INSERT INTO t VALUES
  (1, 1, repeat('a', 256)), (1, 2, repeat('z', 256)),
  (2, 1, repeat('m', 256)), (2, 2, repeat('b', 256));
SET yb_fetch_row_limit = 1;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, length(MIN(s)), length(MAX(s)), left(MIN(s), 1), left(MAX(s), 1),
    COUNT(*)
  FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, length(MIN(s)), length(MAX(s)), left(MIN(s), 1), left(MAX(s), 1), COUNT(*)
  FROM t GROUP BY k ORDER BY k;
RESET yb_fetch_row_limit;
DROP TABLE t;

--
-- P30) NULL group key across pages
--
-- NULLs sort last in the index, and a split point cannot be NULL, so the NULL
-- group is split across pages with the size limit instead, as in P29. The long
-- string in the NULL group ends the first page there, so the scan returns two
-- NULL-key partials (3 rows for 2 groups), and Postgres merges them into one
-- NULL group. The backward scan reads the NULL group first, before any page
-- is full, so it gets one NULL partial.
CREATE TABLE t (id int, k int, s text COLLATE "C", PRIMARY KEY (id ASC));
INSERT INTO t VALUES (1, 1, 'a'), (2, NULL, 'b'), (3, NULL, repeat('c', 4000)),
  (4, NULL, 'd');
CREATE INDEX t_k_idx ON t (k ASC, id ASC) INCLUDE (s);
SET yb_fetch_size_limit = '1kB';
EXPLAIN (DIST, ANALYZE, COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, left(max(s), 1), count(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, left(max(s), 1), count(*) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, left(max(s), 1), count(*) FROM t GROUP BY k ORDER BY k DESC;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, left(max(s), 1), count(*) FROM t GROUP BY k ORDER BY k DESC;
RESET yb_fetch_size_limit;
DROP TABLE t;

--
-- P31) One-group pages on a secondary index of a hash-partitioned table
--
-- The index has three tablets. The GROUP BY has no ORDER BY, and the outer
-- ORDER BY only keeps the output stable.
CREATE TABLE t (id int, k int, v int, PRIMARY KEY (id HASH));
INSERT INTO t VALUES
  (1, 1, 10), (2, 1, 20), (3, 2, 5), (4, 2, 7),
  (5, 1, 30), (6, 3, 40), (7, 3, 1), (8, 2, 8),
  (9, 1, 4), (10, 2, 6), (11, 3, 2), (12, 4, 9);
CREATE INDEX t_k_idx ON t (k ASC) INCLUDE (v) SPLIT AT VALUES ((2), (3));
SET yb_fetch_row_limit = 1;
EXPLAIN (COSTS OFF) SELECT * FROM (
  SELECT /*+ IndexOnlyScan(t t_k_idx) */ k, SUM(v) AS s, COUNT(*) AS c
  FROM t GROUP BY k
) q ORDER BY k;
SELECT * FROM (
  SELECT /*+ IndexOnlyScan(t t_k_idx) */ k, SUM(v) AS s, COUNT(*) AS c
  FROM t GROUP BY k
) q ORDER BY k;
RESET yb_fetch_row_limit;
DROP TABLE t;

--
-- P32) Group key and aggregate input types
--
-- pgsql_operation_grouped_aggregate-test covers integer, float and string
-- group keys and aggregate inputs in DocDB. These cases check a few types end
-- to end.

-- Text leading key, with a split inside group 'b'
CREATE TABLE t (k text, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES (('b', 2), ('c', 1));
INSERT INTO t VALUES
  ('a', 1, 10), ('a', 2, 20), ('a', 3, 30),
  ('b', 1, 5), ('b', 2, 7), ('b', 3, 8),
  ('c', 1, 40), ('c', 2, 1);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
DROP TABLE t;

-- Text, int and date keys of a covering index, and a real aggregate input
CREATE TABLE t (id int, a text, b int, d date, v real, PRIMARY KEY (id ASC));
INSERT INTO t VALUES
  (1, 'x', 1, '2023-01-01', 1.5), (2, 'x', 1, '2023-01-02', 2.5),
  (3, 'x', 2, '2023-01-01', 3.0),
  (4, 'y', 1, '2023-02-01', 4.0), (5, 'y', 2, '2023-02-01', 5.5),
  (6, 'z', 1, '2023-03-01', 6.0);
CREATE INDEX t_idx ON t (a ASC, b ASC, d ASC) INCLUDE (v)
  SPLIT AT VALUES (('y', 1, '2023-02-01'), ('z', 1, '2023-03-01'));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_idx) */
  SELECT a, b, d, SUM(v), COUNT(*) FROM t GROUP BY a, b, d ORDER BY a, b, d;
SELECT /*+ IndexOnlyScan(t t_idx) */
  a, b, d, SUM(v), COUNT(*) FROM t GROUP BY a, b, d ORDER BY a, b, d;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_idx) */
  SELECT a, SUM(v), COUNT(*) FROM t GROUP BY a ORDER BY a;
SELECT /*+ IndexOnlyScan(t t_idx) */
  a, SUM(v), COUNT(*) FROM t GROUP BY a ORDER BY a;
DROP TABLE t;

-- Timestamp
CREATE TABLE t (k int, v timestamp, PRIMARY KEY (k ASC));
INSERT INTO t VALUES
  (1, '2023-01-01 12:00:00'),
  (2, '2023-02-01 12:00:00'),
  (3, '2023-03-01 15:00:00'),
  (4, '2023-01-01 12:00:00'),
  (5, '2023-06-01 12:00:00'),
  (6, '2023-07-01 12:00:00'),
  (7, '2023-04-01 12:00:00'),
  (8, '2023-05-01 12:00:00'),
  (9, '2023-01-01 12:00:00'),
  (10, '2023-11-01 12:00:00');
CREATE INDEX t_v_idx ON t (v ASC)
  SPLIT AT VALUES (('2023-03-01 12:00:00'), ('2023-07-01 12:00:00'));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  v, MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
DROP TABLE t;

-- bool
CREATE TABLE t (k int, v bool, PRIMARY KEY (k ASC));
INSERT INTO t VALUES (1, true), (2, false), (3, true);
CREATE INDEX t_v_idx ON t (v ASC);
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  v, COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
DROP TABLE t;

-- uuid
CREATE TABLE t (id int, u uuid, v int, PRIMARY KEY (id ASC));
INSERT INTO t VALUES
  (1, 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11', 10),
  (2, 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11', 20),
  (3, 'b0eebc99-9c0b-4ef8-bb6d-6bb9bd380a22', 5),
  (4, 'c0eebc99-9c0b-4ef8-bb6d-6bb9bd380a33', 7),
  (5, 'c0eebc99-9c0b-4ef8-bb6d-6bb9bd380a33', 8);
CREATE INDEX t_u_idx ON t (u ASC) INCLUDE (v)
  SPLIT AT VALUES (('b0eebc99-9c0b-4ef8-bb6d-6bb9bd380a22'));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_u_idx) */
  SELECT u, SUM(v), COUNT(*) FROM t GROUP BY u ORDER BY u;
SELECT /*+ IndexOnlyScan(t t_u_idx) */
  u, SUM(v), COUNT(*) FROM t GROUP BY u ORDER BY u;
DROP TABLE t;

-- numeric keys that are equal but written differently. 1.0, 1.00 and 1 are
-- one group, and the split puts it on two tablets.
CREATE TABLE t (k numeric, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((1, 2));
INSERT INTO t VALUES (1.0, 1, 1), (1.00, 2, 2), (1, 3, 3), (2.50, 1, 4);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, count(*), sum(v) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, count(*), sum(v) FROM t GROUP BY k ORDER BY k;
DROP TABLE t;

-- float8 group keys. NaN equals NaN, and -0.0 equals 0.0. Splits cut those
-- groups (and both infinities) so each is more than one DocDB partial.
CREATE TABLE t (k double precision, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((('-Infinity'), 2), ((0), 3), (('Infinity'), 2), (('NaN'), 3));
INSERT INTO t VALUES
  ('-Infinity', 1, 1), ('-Infinity', 2, 2),
  (-1, 1, 10),
  ('-0', 1, 1), ('-0', 2, 2), (0, 3, 4),
  (1, 1, 10),
  ('Infinity', 1, 1), ('Infinity', 2, 2),
  ('NaN', 1, 100), ('NaN', 2, 200), ('NaN', 3, 50);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
-- The same query with the GUC off must return the same rows.
SET yb_enable_group_by_pushdown TO off;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SET yb_enable_group_by_pushdown TO on;
DROP TABLE t;

-- float / double SUM
CREATE TABLE t (k int, id int, f real, d double precision, PRIMARY KEY (k ASC, id ASC));
INSERT INTO t VALUES
  (1, 1, 1.5, 1.25), (1, 2, 2.5, 2.75),
  (2, 1, 3.0, 3.5), (2, 2, 4.5, 0.5);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(f), SUM(d), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(f), SUM(d), COUNT(*) FROM t GROUP BY k ORDER BY k;
DROP TABLE t;

--
-- P33) Non-C collation group key
--
-- en-US-x-icu orders 'a' before 'Z'. C would put 'Z' first. The split puts
-- the two 'a' rows on different tablets, so the pushed sum returns two
-- partials that Postgres merges.
CREATE TABLE t_coll (
  k text COLLATE "en-US-x-icu", r int, v int,
  PRIMARY KEY (k ASC, r ASC))
  SPLIT AT VALUES (('a', 2));
INSERT INTO t_coll VALUES ('a', 1, 10), ('a', 2, 11), ('Z', 1, 7);
EXPLAIN (COSTS OFF) /*+ IndexScan(t_coll t_coll_pkey) */
  SELECT k, sum(v) FROM t_coll GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t_coll t_coll_pkey) */
  k, sum(v) FROM t_coll GROUP BY k ORDER BY k;
DROP TABLE t_coll;
-- The same on a secondary Index Only Scan
CREATE TABLE t (id int, k text COLLATE "en-US-x-icu", v int, PRIMARY KEY (id ASC));
INSERT INTO t VALUES (1, 'a', 1), (2, 'Z', 2), (3, 'a', 3), (4, 'b', 4),
  (5, 'Z', 5);
CREATE INDEX t_k_idx ON t (k ASC, id ASC) INCLUDE (v);
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
DROP TABLE t;

--
-- P34) Group key that is not the first table column
--
-- k is the second table column, so the Agg must read the group key from
-- attno 2 of the scan slot. Attno 1 is a, which is 0 in every row, so reading
-- it would merge both rows into one group.
CREATE TABLE t (a int, k int, v int, PRIMARY KEY (k ASC));
INSERT INTO t VALUES (0, 1, 100), (0, 2, 1);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v) FROM t WHERE k IN (1, 2) GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v) FROM t WHERE k IN (1, 2) GROUP BY k ORDER BY k;
DROP TABLE t;

--
-- P35) Dropped columns, GROUP BY a prefix of a multi-column key
--
-- PK is (k1, k2). GROUP BY k1 only. x1..x5 are dropped, so v stays attno 8,
-- past the three columns that remain. SUM(v) is read at slot 8 (natts).
CREATE TABLE t_drop (
  k1 int,
  k2 int,
  x1 int, x2 int, x3 int, x4 int, x5 int,
  v int,
  PRIMARY KEY (k1 ASC, k2 ASC));
INSERT INTO t_drop VALUES
  (1, 1, 0, 0, 0, 0, 0, 10),
  (1, 2, 0, 0, 0, 0, 0, 11),
  (2, 1, 0, 0, 0, 0, 0, 20);
ALTER TABLE t_drop DROP COLUMN x1, DROP COLUMN x2, DROP COLUMN x3,
  DROP COLUMN x4, DROP COLUMN x5;
EXPLAIN (COSTS OFF) /*+ IndexScan(t_drop t_drop_pkey) */
  SELECT k1, SUM(v), COUNT(*) FROM t_drop GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t_drop t_drop_pkey) */
  k1, SUM(v), COUNT(*) FROM t_drop GROUP BY k1 ORDER BY k1;
DROP TABLE t_drop;

--
-- P36) Primary key column order differs from table column order
--
-- Table order is (r, v, k) and the key is (k, r), so key position and table
-- attno disagree for both key columns. The split puts group k = 2 on two
-- tablets.
CREATE TABLE t_pkord (r int, v int, k int, PRIMARY KEY (k ASC, r ASC))
  SPLIT AT VALUES ((2, 2));
INSERT INTO t_pkord VALUES
  (1, 10, 1), (2, 11, 1),
  (1, 20, 2), (2, 21, 2), (3, 22, 2),
  (1, 30, 3);
EXPLAIN (COSTS OFF) /*+ IndexScan(t_pkord t_pkord_pkey) */
  SELECT k, SUM(v), MIN(r), MAX(r), COUNT(*) FROM t_pkord GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t_pkord t_pkord_pkey) */
  k, SUM(v), MIN(r), MAX(r), COUNT(*) FROM t_pkord GROUP BY k ORDER BY k;
-- Both key columns as group keys, selected in table order rather than key
-- order.
EXPLAIN (COSTS OFF) /*+ IndexScan(t_pkord t_pkord_pkey) */
  SELECT r, k, SUM(v) FROM t_pkord GROUP BY k, r ORDER BY k, r;
SELECT /*+ IndexScan(t_pkord t_pkord_pkey) */
  r, k, SUM(v) FROM t_pkord GROUP BY k, r ORDER BY k, r;
DROP TABLE t_pkord;

--
-- P37) Leaf partition of a partitioned table, named directly
--
-- A leaf partition named directly is an ordinary table and pushes down.
-- p_ord_2 has a different column order from the parent, so its attnos
-- differ.
CREATE TABLE p_ord (k int, r int, v int, PRIMARY KEY (k ASC, r ASC))
  PARTITION BY RANGE (r);
CREATE TABLE p_ord_1 PARTITION OF p_ord FOR VALUES FROM (1) TO (2);
CREATE TABLE p_ord_2 (v int, r int, k int, PRIMARY KEY (k ASC, r ASC));
ALTER TABLE p_ord ATTACH PARTITION p_ord_2 FOR VALUES FROM (2) TO (5);
INSERT INTO p_ord VALUES
  (1, 1, 10), (1, 2, 11), (2, 1, 20), (3, 1, 30), (3, 2, 31), (3, 3, 32),
  (4, 3, 40);
EXPLAIN (COSTS OFF) /*+ IndexScan(p_ord_2 p_ord_2_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM p_ord_2 GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(p_ord_2 p_ord_2_pkey) */
  k, SUM(v), COUNT(*) FROM p_ord_2 GROUP BY k ORDER BY k;
DROP TABLE p_ord;

--
-- P38) Partial index
--
-- The scan returns only rows that match the index predicate.
CREATE TABLE t (id int, b int, c int, v int, PRIMARY KEY (id ASC));
INSERT INTO t SELECT i, i % 3, i % 5, i FROM generate_series(1, 60) i;
CREATE INDEX t_part_idx ON t (b ASC) INCLUDE (v) WHERE c = 0;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_part_idx) */
  SELECT b, sum(v), count(*) FROM t WHERE c = 0 GROUP BY b ORDER BY b;
SELECT /*+ IndexOnlyScan(t t_part_idx) */
  b, sum(v), count(*) FROM t WHERE c = 0 GROUP BY b ORDER BY b;
DROP TABLE t;

--
-- P39) Catalog table
--
-- Compare with the GUC off rather than print counts that change between
-- releases. The EXCEPT queries return no rows.
EXPLAIN (COSTS OFF)
  /*+ IndexScan(pg_attribute pg_attribute_relid_attnum_index) */
  SELECT attrelid, count(*), max(attnum) FROM pg_attribute
  WHERE attrelid IN ('pg_class'::regclass, 'pg_type'::regclass)
  GROUP BY attrelid ORDER BY attrelid;
CREATE TEMP TABLE r_on AS
  SELECT /*+ IndexScan(pg_attribute pg_attribute_relid_attnum_index) */
    attrelid, count(*), max(attnum) FROM pg_attribute
  WHERE attrelid IN ('pg_class'::regclass, 'pg_type'::regclass)
  GROUP BY attrelid;
SET yb_enable_group_by_pushdown = off;
CREATE TEMP TABLE r_off AS
  SELECT /*+ IndexScan(pg_attribute pg_attribute_relid_attnum_index) */
    attrelid, count(*), max(attnum) FROM pg_attribute
  WHERE attrelid IN ('pg_class'::regclass, 'pg_type'::regclass)
  GROUP BY attrelid;
SET yb_enable_group_by_pushdown = on;
SELECT count(*) FROM r_on;
SELECT * FROM r_on EXCEPT SELECT * FROM r_off;
SELECT * FROM r_off EXCEPT SELECT * FROM r_on;
DROP TABLE r_on;
DROP TABLE r_off;

--
-- P40) AVG
--
-- AVG of an int2 or int4 column is pushed down as a SUM and a COUNT. The
-- splits put groups on more than one tablet. Every v in group k = 9 is NULL,
-- so its AVG is NULL.
CREATE TABLE t (k int, id int, v int, s smallint, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((2, 3), (4, 1));
INSERT INTO t SELECT i % 6, i,
  CASE WHEN i % 7 = 0 THEN NULL ELSE i * 1000 END, (i % 100)::smallint
  FROM generate_series(1, 60) i;
INSERT INTO t VALUES (9, 1, NULL, NULL), (9, 2, NULL, NULL);
CREATE INDEX t_k_idx ON t (k ASC, id ASC) INCLUDE (v, s);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, avg(v), avg(s), count(*), sum(v) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, avg(v), avg(s), count(*), sum(v) FROM t GROUP BY k ORDER BY k;
-- Backward scan with one-group pages
SET yb_fetch_row_limit = 1;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, avg(v), avg(s) FROM t GROUP BY k ORDER BY k DESC;
SELECT /*+ IndexScan(t t_pkey) */
  k, avg(v), avg(s) FROM t GROUP BY k ORDER BY k DESC;
RESET yb_fetch_row_limit;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, avg(v), avg(s) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, avg(v), avg(s) FROM t GROUP BY k ORDER BY k;
-- The same results with the GUC off
SET yb_enable_group_by_pushdown TO off;
SELECT /*+ IndexScan(t t_pkey) */
  k, avg(v), avg(s), count(*), sum(v) FROM t GROUP BY k ORDER BY k;
SET yb_enable_group_by_pushdown TO on;
DROP TABLE t;

--
-- P41) Colocated tables
--
-- The tables and indexes of a colocated database share one tablet. The
-- colocation ids put the rows of t_lo before those of t, and the rows of t_hi
-- after those of t and of its index. t_lo and t_hi have the keys of t with
-- other values, so a scan that left its own table or index would change the
-- sums. The first run pages one group at a time. This case is last because
-- it connects to another database, where the settings are set again.
CREATE DATABASE groupby_pushdown_colo WITH colocation = true;
\c groupby_pushdown_colo
SET yb_enable_group_by_pushdown = on;
SET enable_hashagg = off;
CREATE TABLE t_lo (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  WITH (colocation_id = 20001);
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  WITH (colocation_id = 20002);
CREATE INDEX t_id_idx ON t (id ASC, k ASC) INCLUDE (v)
  WITH (colocation_id = 20003);
CREATE TABLE t_hi (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  WITH (colocation_id = 20004);
INSERT INTO t SELECT k, id, k * 10 + id
  FROM generate_series(1, 3) k, generate_series(1, 4) id;
INSERT INTO t_lo SELECT k, id, 1000 FROM t;
INSERT INTO t_hi SELECT k, id, 1000 FROM t;
SET yb_fetch_row_limit = 1;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_id_idx) */
  SELECT id, sum(v), count(*) FROM t GROUP BY id ORDER BY id;
SELECT /*+ IndexOnlyScan(t t_id_idx) */
  id, sum(v), count(*) FROM t GROUP BY id ORDER BY id;
RESET yb_fetch_row_limit;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t t_id_idx) */
  id, sum(v), count(*) FROM t GROUP BY id ORDER BY id;
SET yb_enable_group_by_pushdown = off;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t t_id_idx) */
  id, sum(v), count(*) FROM t GROUP BY id ORDER BY id;
DROP TABLE t_lo, t, t_hi;
