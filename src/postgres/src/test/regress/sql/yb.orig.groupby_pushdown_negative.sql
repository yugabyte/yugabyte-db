-- GROUP BY pushdown, plans that are not pushed down.
--
-- Unless its comment says otherwise, each plan is a sorted Agg directly above
-- an Index Scan or an Index Only Scan, with the GUC on. Only the property
-- under test keeps it from being pushed down, and the results come from
-- regular aggregation in Postgres. N1 and N22 flip a setting and also show
-- the pushed-down plan for contrast. yb.orig.groupby_pushdown has the plans
-- that are pushed down.

SET yb_enable_group_by_pushdown = on;
SET enable_hashagg = off;

--
-- N1) GUC flip between executions of a prepared statement
--
-- Pushdown is decided in ExecInitAgg from the current GUC, so flipping
-- yb_enable_group_by_pushdown between EXECUTEs must take effect without
-- DEALLOCATE / re-PREPARE. The last EXECUTE also checks that pushdown returns
-- once the GUC is on again. N1 to N6 share this table.
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((2, 2));
INSERT INTO t VALUES
  (1, 1, 10), (1, 2, 20),
  (2, 1, 5), (2, 2, 7),
  (3, 1, 40);
PREPARE yb_grp_push_q AS
  SELECT /*+ IndexScan(t t_pkey) */
    k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
-- GUC on. The plan is pushed down.
EXPLAIN (COSTS OFF) EXECUTE yb_grp_push_q;
EXECUTE yb_grp_push_q;
-- GUC off. The cached plan has the same shape and is not pushed down.
SET yb_enable_group_by_pushdown = off;
EXPLAIN (COSTS OFF) EXECUTE yb_grp_push_q;
EXECUTE yb_grp_push_q;
-- GUC on again. Pushdown returns.
SET yb_enable_group_by_pushdown = on;
EXPLAIN (COSTS OFF) EXECUTE yb_grp_push_q;
EXECUTE yb_grp_push_q;
DEALLOCATE yb_grp_push_q;

--
-- N2) ORDER BY inside an aggregate call
--
-- The scan returns id in order within each k, so the planner adds no Sort and
-- the Agg reads the scan directly. The ORDER BY in the aggregate call still
-- blocks pushdown.
INSERT INTO t VALUES (2, 3, 8);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, min(id ORDER BY id), max(id ORDER BY id) FROM t
  GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, min(id ORDER BY id), max(id ORDER BY id) FROM t
  GROUP BY k ORDER BY k;

--
-- N3) Ordered-set aggregate
--
-- An ordered-set aggregate is not pushed down even when the Agg reads the scan
-- directly.
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, percentile_disc(0.5) WITHIN GROUP (ORDER BY v) FROM t
  GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, percentile_disc(0.5) WITHIN GROUP (ORDER BY v) FROM t
  GROUP BY k ORDER BY k;

--
-- N4) Aggregate with no combine function
--
-- The Agg merges DocDB partials with the aggregate's combine function, so an
-- aggregate that has none is not pushed down, grouped or plain. The pushdown
-- check matches an aggregate by name (#34356), so only a user-defined
-- aggregate that is named like a built-in one gets as far as this check.
CREATE SCHEMA yb_gp_nocombine;
CREATE AGGREGATE yb_gp_nocombine.sum(int4) (sfunc = int4pl, stype = int4);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, yb_gp_nocombine.sum(v) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, yb_gp_nocombine.sum(v) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ SeqScan(t) */
  SELECT yb_gp_nocombine.sum(v) FROM t;
SELECT /*+ SeqScan(t) */ yb_gp_nocombine.sum(v) FROM t;
DROP AGGREGATE yb_gp_nocombine.sum(int4);
DROP SCHEMA yb_gp_nocombine;

--
-- N5) Filter that Postgres evaluates
--
-- With yb_enable_expression_pushdown off, v > 10 is a Filter of the scan node
-- and not a Storage Filter. DocDB would aggregate the rows that the filter
-- rejects, so the GROUP BY is not pushed down.
SET yb_enable_expression_pushdown = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t WHERE v > 10 GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t WHERE v > 10 GROUP BY k ORDER BY k;
SET yb_enable_expression_pushdown = on;

--
-- N6) Sorted Agg with no group key
--
-- The planner drops a group key that an equality binds. That leaves a sorted
-- Agg with no key, which returns no row when the scan is empty. A plain
-- pushdown always returns a row, so this Agg is not pushed down.
DELETE FROM t;
INSERT INTO t VALUES
  (1, 1, 10), (2, 1, 20), (2, 2, 21), (2, 3, 22), (3, 1, 30);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v) FROM t WHERE k = 1 GROUP BY k;
SELECT /*+ IndexScan(t t_pkey) */ k, sum(v) FROM t WHERE k = 1 GROUP BY k;
-- The same in a correlated subquery, which rescans the Agg for each outer
-- row. x = 4 matches no row, so the scalar subquery returns NULL.
CREATE TABLE t_outer (x int PRIMARY KEY);
INSERT INTO t_outer VALUES (1), (2), (3), (4);
EXPLAIN (COSTS OFF) /*+ SeqScan(o) IndexScan(t t_pkey) */
  SELECT o.x,
    (SELECT sum(t.v) FROM t WHERE t.k = o.x GROUP BY t.k)
  FROM t_outer o ORDER BY o.x;
SELECT /*+ SeqScan(o) IndexScan(t t_pkey) */ o.x,
  (SELECT sum(t.v) FROM t WHERE t.k = o.x GROUP BY t.k)
FROM t_outer o ORDER BY o.x;
DROP TABLE t_outer;
DROP TABLE t;

--
-- N7) Aggregate clauses and arguments that DocDB does not evaluate
--
-- N7 to N9 share this table.
CREATE TABLE t (k1 int, k2 int, v int, PRIMARY KEY (k1 ASC, k2 ASC));
INSERT INTO t VALUES
  (1, 1, 10), (1, 2, 20),
  (2, 1, 5), (2, 2, 7),
  (3, 1, 40);

-- FILTER clause blocks pushdown
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, COUNT(*) FILTER (WHERE v > 10), SUM(v) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, COUNT(*) FILTER (WHERE v > 10), SUM(v) FROM t GROUP BY k1 ORDER BY k1;

-- DISTINCT aggregate blocks pushdown. The scan returns k2 in order within
-- each k1, so the planner adds no Sort and the Agg reads the scan directly.
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, COUNT(DISTINCT k2), SUM(v) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, COUNT(DISTINCT k2), SUM(v) FROM t GROUP BY k1 ORDER BY k1;

-- HAVING blocks pushdown
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1 HAVING COUNT(*) > 1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v), COUNT(*) FROM t GROUP BY k1 HAVING COUNT(*) > 1 ORDER BY k1;

-- An expression argument blocks pushdown. DocDB evaluates only a column or a
-- constant argument.
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v + 1), MAX(v * 2) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v + 1), MAX(v * 2) FROM t GROUP BY k1 ORDER BY k1;

--
-- N8) Agg that is not a sorted Agg directly above the scan
--
-- These two plans stand for every plan with another node between the Agg and
-- the scan, or with another Agg strategy. A Seq Scan has no order, so a Sort
-- sits between the Agg and the scan.
EXPLAIN (COSTS OFF) /*+ SeqScan(t) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ SeqScan(t) */
  k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
-- With hashing on and sorting off, the Agg is a HashAggregate. The outer
-- aggregate gives a stable output without a Sort.
SET enable_hashagg = on;
SET enable_sort = off;
EXPLAIN (COSTS OFF) /*+ SeqScan(t) */
  SELECT count(*), sum(s), sum(c) FROM
    (SELECT k1, SUM(v) AS s, COUNT(*) AS c FROM t GROUP BY k1) q;
SELECT /*+ SeqScan(t) */ count(*), sum(s), sum(c) FROM
  (SELECT k1, SUM(v) AS s, COUNT(*) AS c FROM t GROUP BY k1) q;
RESET enable_sort;
SET enable_hashagg = off;

--
-- N9) Group key that is not the leading primary key column
--
-- The equality on k1 keeps the scan in k2 order, so the Agg reads the scan
-- directly, but k2 is not the key's first column. N21 has the same on a
-- secondary index.
DELETE FROM t;
INSERT INTO t SELECT i % 2, i, i FROM generate_series(1, 20) i;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k2, sum(v) FROM t WHERE k1 = 1 AND k2 < 6 GROUP BY k2 ORDER BY k2;
SELECT /*+ IndexScan(t t_pkey) */
  k2, sum(v) FROM t WHERE k1 = 1 AND k2 < 6 GROUP BY k2 ORDER BY k2;
DROP TABLE t;

--
-- N10) Secondary Index Scan
--
-- Secondary IndexScan is not pushed down. Its heap fetches aggregate on
-- main-table tablets, which need not return rows in group-key order.
-- N10 to N12 share this table.
CREATE TABLE t (id int, k int, v int, PRIMARY KEY (id ASC))
  SPLIT AT VALUES ((4), (7));
INSERT INTO t VALUES
  (1, 1, 10), (2, 2, 100), (3, 3, 1000),
  (4, 1, 20), (5, 2, 200), (6, 3, 2000),
  (7, 1, 30), (8, 2, 300), (9, 3, 3000);
CREATE INDEX t_k_idx ON t (k ASC);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_k_idx) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_k_idx) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
DROP INDEX t_k_idx;

--
-- N11) Expression key of a secondary index
--
-- The Index Only Scan returns k + 1 from the index expression column. That
-- column has no table column behind it, so the GROUP BY is not pushed down.
DELETE FROM t;
INSERT INTO t SELECT i, i % 4, i FROM generate_series(1, 24) i;
CREATE INDEX t_expr_idx ON t ((k + 1) ASC) INCLUDE (k, v)
  SPLIT AT VALUES ((3));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_expr_idx) */
  SELECT k + 1, sum(v), count(*) FROM t GROUP BY k + 1 ORDER BY k + 1;
SELECT /*+ IndexOnlyScan(t t_expr_idx) */
  k + 1, sum(v), count(*) FROM t GROUP BY k + 1 ORDER BY k + 1;
DROP INDEX t_expr_idx;

--
-- N12) Decoded primary key column as an aggregate input
--
-- With yb_enable_primary_key_decode_from_index on, the Index Only Scan can
-- return id, which the index does not store. DocDB cannot aggregate a column
-- it decodes from the index entry, so sum(id) stays in Postgres.
DELETE FROM t;
INSERT INTO t SELECT i, i % 3, i FROM generate_series(1, 12) i;
CREATE INDEX t_k_idx ON t (k ASC, v ASC);
SET yb_enable_primary_key_decode_from_index = on;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, sum(id), count(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, sum(id), count(*) FROM t GROUP BY k ORDER BY k;
RESET yb_enable_primary_key_decode_from_index;
DROP TABLE t;

--
-- N13) Group node, and columns that are neither group keys nor aggregated
--
-- b depends on the primary key a, so a query that groups by a can use b
-- outside an aggregate. N13 and N14 share this table.
CREATE TABLE grp (a int, b text, c int, PRIMARY KEY (a ASC));
INSERT INTO grp VALUES
  (1, 'x', 10), (2, 'y', 20), (3, 'x', 30), (4, 'x', 40);

-- This query has no aggregate, so the planner uses a Group node, which
-- is not an Agg and is never pushed down.
EXPLAIN (COSTS OFF) /*+ IndexScan(grp grp_pkey) */
  SELECT a, b FROM grp GROUP BY a ORDER BY a;
SELECT /*+ IndexScan(grp grp_pkey) */
  a, b FROM grp GROUP BY a ORDER BY a;

-- Omit the grouping column. A non-key Var must not be pushed down, because
-- DocDB partials have no value for it.
EXPLAIN (COSTS OFF) /*+ IndexScan(grp grp_pkey) */
  SELECT b, sum(c) FROM grp GROUP BY a ORDER BY a;
SELECT /*+ IndexScan(grp grp_pkey) */
  b, sum(c) FROM grp GROUP BY a ORDER BY a;

-- An expression over a functionally dependent column is not a group key.
EXPLAIN (COSTS OFF) /*+ IndexScan(grp grp_pkey) */
  SELECT upper(b), sum(c) FROM grp GROUP BY a ORDER BY a;
SELECT /*+ IndexScan(grp grp_pkey) */
  upper(b), sum(c) FROM grp GROUP BY a ORDER BY a;

-- ORDER BY a non-key is resjunk. The partial has no value for it, so a
-- pushed plan would sort every group by NULL. b DESC puts 'y' first (a = 2).
EXPLAIN (COSTS OFF) /*+ IndexScan(grp grp_pkey) */
  SELECT a, sum(c) FROM grp GROUP BY a ORDER BY b DESC, a;
SELECT /*+ IndexScan(grp grp_pkey) */
  a, sum(c) FROM grp GROUP BY a ORDER BY b DESC, a;

--
-- N14) Grouping sets
--
-- ROLLUP (a) is one sorted Agg directly above the scan with two grouping
-- sets. DocDB returns partials for one set of keys only.
EXPLAIN (COSTS OFF) /*+ IndexScan(grp grp_pkey) */
  SELECT a, count(*) FROM grp GROUP BY ROLLUP (a) ORDER BY a NULLS LAST;
SELECT /*+ IndexScan(grp grp_pkey) */
  a, count(*) FROM grp GROUP BY ROLLUP (a) ORDER BY a NULLS LAST;
DROP TABLE grp;

--
-- N15) Group key after the hash columns of a hash-partitioned key
--
-- A hash column is not ordered across tablets, so a key that has hash columns
-- is never pushed down. A sorted Agg sits directly on a scan of such a key
-- only when equalities bind every hash column. The planner then drops those
-- columns from the group keys, so the group key has to be the range column r
-- to get as far as this check.
CREATE TABLE t (k1 int, k2 int, r int, v int,
                PRIMARY KEY ((k1, k2) HASH, r ASC));
INSERT INTO t VALUES
  (1, 1, 1, 10), (1, 1, 2, 20), (1, 2, 1, 5), (2, 1, 1, 7);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT r, SUM(v), COUNT(*) FROM t
  WHERE k1 = 1 AND k2 = 1 GROUP BY r ORDER BY r;
SELECT /*+ IndexScan(t t_pkey) */
  r, SUM(v), COUNT(*) FROM t
  WHERE k1 = 1 AND k2 = 1 GROUP BY r ORDER BY r;
DROP TABLE t;

--
-- N16) MIN and MAX on a non-C collation column
--
-- DocDB compares text by its bytes, as the C collation does, so min and max of
-- a non-C column stay in Postgres. en-US-x-icu orders 'a' < 'b' < 'Z', and C
-- orders 'Z' first, so a pushed-down min or max would return different rows.
-- The count(*) next to the plain min keeps the planner from replacing the Agg
-- with an index lookup.
CREATE TABLE t_coll (
  g int, k text COLLATE "en-US-x-icu", v int,
  PRIMARY KEY (g ASC, k ASC))
  SPLIT AT VALUES ((1, 'b'));
INSERT INTO t_coll VALUES
  (1, 'a', 1), (1, 'Z', 2), (1, 'b', 3), (2, 'Z', 4), (2, 'c', 5);
EXPLAIN (COSTS OFF) /*+ IndexScan(t_coll t_coll_pkey) */
  SELECT g, min(k), max(k) FROM t_coll GROUP BY g ORDER BY g;
SELECT /*+ IndexScan(t_coll t_coll_pkey) */
  g, min(k), max(k) FROM t_coll GROUP BY g ORDER BY g;
EXPLAIN (COSTS OFF) /*+ SeqScan(t_coll) */
  SELECT min(k), count(*) FROM t_coll;
SELECT /*+ SeqScan(t_coll) */ min(k), count(*) FROM t_coll;
DROP TABLE t_coll;

--
-- N17) Partitioned tables do not push down
--
-- Partitionwise aggregation puts an Agg directly on each partition's scan.
-- It is a full Agg when the group keys include the partition key r, and a
-- Partial Agg when they do not. Neither may push down. p_ord_2 has a
-- different column order from the parent, so its attnos differ.
CREATE TABLE p_ord (k int, r int, v int, PRIMARY KEY (k ASC, r ASC))
  PARTITION BY RANGE (r);
CREATE TABLE p_ord_1 PARTITION OF p_ord FOR VALUES FROM (1) TO (2);
CREATE TABLE p_ord_2 (v int, r int, k int, PRIMARY KEY (k ASC, r ASC));
ALTER TABLE p_ord ATTACH PARTITION p_ord_2 FOR VALUES FROM (2) TO (5);
INSERT INTO p_ord VALUES
  (1, 1, 10), (1, 2, 11), (2, 1, 20), (3, 1, 30), (3, 2, 31), (3, 3, 32),
  (4, 3, 40);
SET enable_seqscan = off;
SET max_parallel_workers_per_gather = 0;
SET enable_partitionwise_aggregate = on;
EXPLAIN (COSTS OFF)
  SELECT k, r, SUM(v), COUNT(*) FROM p_ord GROUP BY k, r ORDER BY k, r;
SELECT k, r, SUM(v), COUNT(*) FROM p_ord GROUP BY k, r ORDER BY k, r;
EXPLAIN (COSTS OFF)
  SELECT k, SUM(v), COUNT(*) FROM p_ord GROUP BY k ORDER BY k;
SELECT k, SUM(v), COUNT(*) FROM p_ord GROUP BY k ORDER BY k;
-- An intermediate partitioned table named directly is still a parent. With
-- one leaf, the Append is removed and the Agg sits on the leaf's scan even
-- without partitionwise aggregation.
RESET enable_partitionwise_aggregate;
CREATE TABLE p_top (k int, r int, v int, PRIMARY KEY (k ASC, r ASC))
  PARTITION BY RANGE (r);
CREATE TABLE p_mid PARTITION OF p_top FOR VALUES FROM (1) TO (5)
  PARTITION BY RANGE (r);
CREATE TABLE p_leaf PARTITION OF p_mid FOR VALUES FROM (1) TO (5);
INSERT INTO p_top VALUES (1, 1, 10), (1, 2, 11), (2, 1, 20);
EXPLAIN (COSTS OFF)
  SELECT k, SUM(v), COUNT(*) FROM p_mid GROUP BY k ORDER BY k;
SELECT k, SUM(v), COUNT(*) FROM p_mid GROUP BY k ORDER BY k;
DROP TABLE p_top;
RESET max_parallel_workers_per_gather;
RESET enable_seqscan;
DROP TABLE p_ord;

--
-- N18) ROW comparison on the scan index's key columns (recheck)
--
-- A ROW comparison is bound to DocDB as a range, but the scan still rechecks
-- it, so the GROUP BY is not pushed down.

-- PK IndexScan
CREATE TABLE t (k1 int, k2 int, k3 int, v int,
                PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC))
  SPLIT AT VALUES ((2, 1, 2));
INSERT INTO t SELECT k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v), COUNT(*) FROM t WHERE (k1, k2) > (1, 1)
  GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v), COUNT(*) FROM t WHERE (k1, k2) > (1, 1)
  GROUP BY k1 ORDER BY k1;
DROP TABLE t;

-- Secondary covering IndexOnlyScan
CREATE TABLE t (id int, k1 int, k2 int, k3 int, v int, PRIMARY KEY (id ASC));
INSERT INTO t SELECT row_number() OVER (), k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
CREATE INDEX t_k_idx ON t (k1 ASC, k2 ASC, k3 ASC) INCLUDE (v)
  SPLIT AT VALUES ((2, 1, 2));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k1, SUM(v), COUNT(*) FROM t WHERE (k1, k2) > (1, 1)
  GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k1, SUM(v), COUNT(*) FROM t WHERE (k1, k2) > (1, 1)
  GROUP BY k1 ORDER BY k1;
DROP TABLE t;

--
-- N19) The infra GUC cannot be changed by a session
--
SET yb_enable_group_by_pushdown_infra = off;

--
-- N20) Aggregates whose transition type DocDB does not compute
--
-- DocDB does not compute the transition state of sum or avg of a bigint
-- column, or of avg of a float8 column.
CREATE TABLE t (k int, id int, b bigint, f float8, PRIMARY KEY (k ASC, id ASC));
INSERT INTO t VALUES (1, 1, 10, 1.5), (1, 2, 20, 2.5), (2, 1, 30, 3.5);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(b) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */ k, sum(b) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, avg(b) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */ k, avg(b) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, avg(f) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */ k, avg(f) FROM t GROUP BY k ORDER BY k;
DROP TABLE t;

--
-- N21) Group keys that are not a prefix of the scanned index
--
-- N21 and N22 share this table.
CREATE TABLE t (id int, a int, b int, c int, v int, PRIMARY KEY (id ASC));
INSERT INTO t SELECT i, i % 2, i % 3, i % 5, i FROM generate_series(1, 60) i;
CREATE INDEX t_abc_idx ON t (a ASC, b ASC, c ASC) INCLUDE (v);
-- The planner drops the equality-bound a from the keys, but a is still
-- selected, so the target list check rejects this before the prefix check.
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_abc_idx) */
  SELECT a, b, sum(v) FROM t WHERE a = 1 GROUP BY a, b ORDER BY a, b;
SELECT /*+ IndexOnlyScan(t t_abc_idx) */
  a, b, sum(v) FROM t WHERE a = 1 GROUP BY a, b ORDER BY a, b;
-- Only b is selected and grouped. The equality on a keeps the scan in b order,
-- but b is not the index's first column, so the prefix check rejects it.
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_abc_idx) */
  SELECT b, sum(v) FROM t WHERE a = 1 GROUP BY b ORDER BY b;
SELECT /*+ IndexOnlyScan(t t_abc_idx) */
  b, sum(v) FROM t WHERE a = 1 GROUP BY b ORDER BY b;

--
-- N22) yb_enable_index_aggregate_pushdown off
--
-- As for plain pushdown, the GUC gates Index Scans only, so the Index Only
-- Scan still pushes down.
SET yb_enable_index_aggregate_pushdown = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_abc_idx) */
  SELECT a, sum(v), count(*) FROM t GROUP BY a ORDER BY a;
SELECT /*+ IndexOnlyScan(t t_abc_idx) */
  a, sum(v), count(*) FROM t GROUP BY a ORDER BY a;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT id, sum(v), count(*) FROM t WHERE id < 4 GROUP BY id ORDER BY id;
SELECT /*+ IndexScan(t t_pkey) */
  id, sum(v), count(*) FROM t WHERE id < 4 GROUP BY id ORDER BY id;
RESET yb_enable_index_aggregate_pushdown;
DROP TABLE t;

--
-- N23) Temporary table
--
-- Postgres stores a temporary table itself, not DocDB, so nothing is pushed
-- down.
CREATE TEMP TABLE tt (k int, v int, PRIMARY KEY (k));
INSERT INTO tt VALUES (1, 1), (2, 3);
EXPLAIN (COSTS OFF) /*+ IndexScan(tt tt_pkey) */
  SELECT k, sum(v) FROM tt GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(tt tt_pkey) */ k, sum(v) FROM tt GROUP BY k ORDER BY k;
DROP TABLE tt;

--
-- N24) Join below the Agg
--
-- With eager aggregation, the planner could aggregate f before the join. A
-- Partial GroupAggregate, grouped by the join column d_id, would then sit
-- directly above the primary key scan of f and be pushed down. Eager
-- aggregation does not apply in YugabyteDB today, even to the upstream
-- eager_aggregate examples, so the Agg stays above the join. If eager
-- aggregation starts to apply, this plan changes, and the results must still
-- match the run with the GUC off. Two rows of d have the same name, so a
-- final group merges two d_id values, and the split is inside group 2. Only
-- the hash join is left on, so the plan does not depend on join costs.
CREATE TABLE d (id int, name text, PRIMARY KEY (id ASC));
CREATE TABLE f (d_id int, seq int, v int, PRIMARY KEY (d_id ASC, seq ASC))
  SPLIT AT VALUES ((2, 50));
INSERT INTO d VALUES (1, 'a'), (2, 'b'), (3, 'a'), (4, 'c'), (5, 'd');
INSERT INTO f
  SELECT d_id, seq, CASE WHEN seq % 7 = 0 THEN NULL ELSE d_id * 1000 + seq END
  FROM generate_series(1, 4) d_id, generate_series(1, 100) seq;
ANALYZE d, f;
SET enable_nestloop = off;
SET enable_mergejoin = off;
SET yb_enable_batchednl = off;
EXPLAIN (COSTS OFF) /*+ SeqScan(d) IndexScan(f f_pkey) */
  SELECT d.name, count(f.v), sum(f.v), min(f.v), max(f.v), avg(f.v)
  FROM d JOIN f ON f.d_id = d.id GROUP BY d.name ORDER BY d.name;
SELECT /*+ SeqScan(d) IndexScan(f f_pkey) */
  d.name, count(f.v), sum(f.v), min(f.v), max(f.v), avg(f.v)
  FROM d JOIN f ON f.d_id = d.id GROUP BY d.name ORDER BY d.name;
SET yb_enable_group_by_pushdown = off;
SELECT /*+ SeqScan(d) IndexScan(f f_pkey) */
  d.name, count(f.v), sum(f.v), min(f.v), max(f.v), avg(f.v)
  FROM d JOIN f ON f.d_id = d.id GROUP BY d.name ORDER BY d.name;
SET yb_enable_group_by_pushdown = on;
RESET yb_enable_batchednl;
RESET enable_mergejoin;
RESET enable_nestloop;
DROP TABLE d, f;
