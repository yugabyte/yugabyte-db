-- Grouped aggregate pushdown coverage.
--
-- Supported shapes:
--   1) IndexScan on the primary key, with GROUP BY a PK key prefix
--   2) IndexOnlyScan on a secondary index, with GROUP BY a
--      scan-index key prefix (covering INCLUDE when aggregates need non-keys)
--
-- Secondary IndexScan is not supported for grouped pushdown: heap fetches
-- aggregate on main-table tablets that need not preserve group-key order.
-- Supported aggregates: SUM, MIN, MAX, COUNT (including COUNT(*)), and AVG of
-- an int2 or int4 column. An aggregate argument is a column or a constant.
--
-- Fallback coverage: nearby unsupported or disabled configurations should still
-- produce correct plans through regular aggregation paths.
--
-- Current assumptions list:
-- 1) grouped aggregate pushdown is tested only for AGG_SORTED
-- 2) range-ordered index scans (PK IndexScan or secondary IndexOnlyScan,
--    ASC/DESC) keep groups contiguous so GroupAggregate can merge DocDB
--    partials; some cases use SET enable_hashagg = off to prefer AGG_SORTED
--
-- Positive tests: the GROUP BY is pushed down (Partial Aggregate: true)
--   P2) Multi-tablet IndexScan / IndexOnlyScan
--   P3) Large datasets
--   P4) Aggregate inputs / multi-key PK
--   P5) Scalar types as group keys
--   P6) Cross-tablet same-group merge (PK IndexScan + secondary IndexOnlyScan)
--   P7) Paging / no ORDER BY merge correctness
--   P8) GROUP BY ordinal positions
--   P9) SELECT omit / reorder vs GROUP BY
--   P11) Mixed / non-integer leading keys + covering
--   P12) DocDB-mirrored edge cases (null COUNT, float/double, suffixes)
--   P13) Empty table
--   P15) All-NULL SUM under pushdown
--   P21) uuid group keys
--   P23) Single group spanning tablets
--   P25) Window / DISTINCT
--   P26) Plain aggregate pushdown with constant in SELECT list
--   P27) int8 partial combine
--   P28) Group key that is not table attno 1
--   P29) Fully bound group key (equality and IN)
--   P30) Dropped columns, GROUP BY a prefix of a multi-column key
--   P31) Non-C collation group key
--   P32) Rescan: LATERAL
--   P33) Primary key column order differs from table column order
--   P34) Leaf partition of a partitioned table, named directly
--   P35) Key-range condition without ROW comparison
--   P36) ASC/DESC combinations on a three-column key
--   P37) Rescan with a stashed partial
--   P38) NULL group key across tablets and pages
--   P39) numeric keys that are equal but written differently
--   P40) Uncommitted writes in the same transaction
--   P41) Column added with a default after rows exist
--   P42) Non-C collation group key on a secondary Index Only Scan
--   P43) Cursor fetching one group at a time
--   P44) Generic plan with a parameter
--   P45) Partial index
--   P46) Catalog table
--   P47) AVG
--   P48) Constant arguments
--
-- Negative tests follow the positive ones and have their own list.

SET yb_enable_docdb_groupby_pushdown to on;

-- =============================================================================
-- P2) Multi-tablet IndexScan / IndexOnlyScan
-- =============================================================================

CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))
  SPLIT AT VALUES ((3), (6));
INSERT INTO t VALUES (1, 10), (2, 20), (3, 30), (4, 40), (5, 50), (6, 60);
EXPLAIN (COSTS OFF)
  SELECT k, SUM(k), MIN(k), MAX(k), COUNT(k), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT k, SUM(k), MIN(k), MAX(k), COUNT(k), COUNT(*) FROM t GROUP BY k ORDER BY k;
DROP TABLE t;

CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))
  SPLIT AT VALUES ((3), (6));
CREATE INDEX t_v_idx ON t (v ASC) SPLIT AT VALUES ((10), (20));
INSERT INTO t VALUES (1, 0), (2, 0), (3, 10), (4, 10), (5, 20), (6, 30);
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, SUM(v), MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  v, SUM(v), MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
-- The same query without the hint picks the Index Only Scan.
EXPLAIN (COSTS OFF)
  SELECT v, SUM(v), MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t
  WHERE v > 10 GROUP BY v ORDER BY v;
DROP TABLE t;

-- =============================================================================
-- P3) Large datasets
-- =============================================================================

CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))
  SPLIT AT VALUES ((10000), (20000));
INSERT INTO t SELECT i, i % 10 FROM generate_series(1, 30000) i;
CREATE INDEX t_v_idx ON t (v ASC) SPLIT AT VALUES ((3), (8));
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
DROP TABLE t;

-- =============================================================================
-- P4) Aggregate inputs / multi-key PK
-- =============================================================================

-- Aggregate inputs differ from the group key and from each other.
CREATE TABLE t (k int, id int, v int, v2 int, PRIMARY KEY (k ASC, id ASC));
INSERT INTO t VALUES
  (1, 1, 10, 100), (1, 2, 20, 50),
  (2, 1, 5, 40), (2, 2, NULL, 60),
  (3, 1, 7, NULL);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), MIN(v), MAX(v), COUNT(v), MAX(v2), COUNT(*) FROM t
  GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), MIN(v), MAX(v), COUNT(v), MAX(v2), COUNT(*) FROM t
  GROUP BY k ORDER BY k;
DROP TABLE t;
RESET enable_hashagg;

-- Multi-key secondary covering IndexOnlyScan. The keys are also written as
-- ordinals and selected in another order than the index.
CREATE TABLE t (id int, k1 int, k2 int, v int, PRIMARY KEY (id ASC));
INSERT INTO t VALUES
  (1, 1, 1, 10), (2, 1, 2, 20), (3, 1, 1, 5),
  (4, 2, 1, 7), (5, 2, 2, 8), (6, 2, 1, 3),
  (7, 3, 1, 4), (8, 3, 2, 6);
CREATE INDEX t_k_idx ON t (k1 ASC, k2 ASC) INCLUDE (v)
  SPLIT AT VALUES ((2, 1), (3, 1));
SET enable_hashagg = off;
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
RESET enable_hashagg;
DROP TABLE t;

-- Secondary IndexOnlyScan with aggregate on non-grouped key
CREATE TABLE t (id int, k int, v int, PRIMARY KEY (id ASC));
CREATE INDEX t_v_idx ON t (v ASC) INCLUDE (k);
INSERT INTO t VALUES
  (1, 1, 10), (2, 2, 10),
  (3, 3, 20), (4, 4, 30),
  (5, 5, 20);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, SUM(k), COUNT(*) FROM t GROUP BY v ORDER BY v;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  v, SUM(k), COUNT(*) FROM t GROUP BY v ORDER BY v;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P5) Scalar types as group keys
-- =============================================================================

-- Text
CREATE TABLE t (k int, v text, PRIMARY KEY (k ASC));
INSERT INTO t VALUES (1, 'foo'), (2, 'bar'), (3, 'baz'), (4, 'foo'),
  (5, 'foo'), (6, 'bar'), (7, 'baz'), (8, 'foo'), (9, 'cat'), (10, 'dog');
CREATE INDEX t_v_idx ON t (v ASC) SPLIT AT VALUES (('baz'), ('foo'));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  v, MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
DROP TABLE t;

-- Date
CREATE TABLE t (k int, v date, PRIMARY KEY (k ASC));
INSERT INTO t VALUES (1, '2023-01-01'), (2, '2023-02-01'), (3, '2023-03-01'),
  (4, '2023-04-01'), (5, '2023-05-01'), (6, '2023-02-01'),
  (7, '2023-07-01'), (8, '2023-03-01'), (9, '2023-04-01'), (10, '2023-2-01');
CREATE INDEX t_v_idx ON t (v ASC) SPLIT AT VALUES (('2023-03-01'), ('2023-05-01'));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  v, MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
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
CREATE INDEX t_v_idx ON t (v ASC) SPLIT AT VALUES (('2023-03-01 12:00:00'), ('2023-07-01 12:00:00'));
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT v, MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  v, MIN(v), MAX(v), COUNT(v), COUNT(*) FROM t GROUP BY v ORDER BY v;
DROP TABLE t;

-- BigInt
CREATE TABLE t (k int, v bigint, PRIMARY KEY (k ASC));
INSERT INTO t VALUES (1, 10), (2, 20), (3, 30), (4, 20), (5, 30), (6, 40), (7, 50), (8, 50), (9, 60), (10, 70);
CREATE INDEX t_v_idx ON t (v ASC) SPLIT AT VALUES ((30), (50));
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

-- =============================================================================
-- P6) Cross-tablet same-group merge (PK IndexScan + secondary IndexOnlyScan)
-- Composite range keys with splits that cut through groups so DocDB returns
-- multiple partials for the same group key across tablets.
-- =============================================================================

-- PK IndexScan
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((1, 2), (2, 2));
INSERT INTO t VALUES
  (1, 1, 10), (1, 2, 20), (1, 3, 30),
  (2, 1, 5), (2, 2, 7), (2, 3, 8),
  (3, 1, 40), (3, 2, 1);
SET enable_hashagg = off;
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
RESET enable_hashagg;
DROP TABLE t;

-- Secondary covering IndexOnlyScan (composite index; split mid-group)
CREATE TABLE t (id int, k int, v int, PRIMARY KEY (id ASC));
INSERT INTO t VALUES
  (1, 1, 10), (2, 1, 20), (3, 1, 30),
  (4, 2, 5), (5, 2, 7), (6, 2, 8),
  (7, 3, 40), (8, 3, 1);
CREATE INDEX t_k_idx ON t (k ASC, id ASC) INCLUDE (v)
  SPLIT AT VALUES ((1, 3), (2, 5));
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t;

-- Multi-key secondary: GROUP BY prefix with mid-group tablet split
CREATE TABLE t (id int, k1 int, k2 int, v int, PRIMARY KEY (id ASC));
INSERT INTO t VALUES
  (1, 1, 1, 10), (2, 1, 2, 20), (3, 1, 3, 30),
  (4, 2, 1, 5), (5, 2, 2, 7), (6, 2, 3, 8),
  (7, 3, 1, 40), (8, 3, 2, 1);
CREATE INDEX t_k_idx ON t (k1 ASC, k2 ASC) INCLUDE (v)
  SPLIT AT VALUES ((1, 2), (2, 2));
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
RESET enable_hashagg;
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
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
-- The same query with the GUC off must return the same rows.
SET yb_enable_docdb_groupby_pushdown TO off;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SET yb_enable_docdb_groupby_pushdown TO on;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P7) Paging / no ORDER BY merge correctness
-- Same tablet (and multi-tablet) can return the same group key across multiple
-- DocDB pages when yb_fetch_row_limit is small. Outer ORDER BY is only for a
-- stable expected file; the GROUP BY itself has no ORDER BY.
-- =============================================================================

-- Single-tablet, many rows per group, fetch_row_limit=1, no ORDER BY on GROUP BY
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC));
INSERT INTO t SELECT 1, i, i FROM generate_series(1, 12) i;
INSERT INTO t SELECT 2, i, i * 2 FROM generate_series(1, 12) i;
INSERT INTO t SELECT 3, i, i * 3 FROM generate_series(1, 8) i;
SET enable_hashagg = off;
SET yb_fetch_row_limit = 1;
EXPLAIN (DIST, ANALYZE, COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k;
SELECT * FROM (
  SELECT /*+ IndexScan(t t_pkey) */ k, SUM(v) AS s, COUNT(*) AS c
  FROM t GROUP BY k
) q ORDER BY k;
RESET yb_fetch_row_limit;
RESET enable_hashagg;
DROP TABLE t;

-- Multi-tablet secondary covering + fetch_row_limit=1, no ORDER BY on GROUP BY
CREATE TABLE t (id int, k int, v int, PRIMARY KEY (id HASH));
INSERT INTO t VALUES
  (1, 1, 10), (2, 1, 20), (3, 2, 5), (4, 2, 7),
  (5, 1, 30), (6, 3, 40), (7, 3, 1), (8, 2, 8),
  (9, 1, 4), (10, 2, 6), (11, 3, 2), (12, 4, 9);
CREATE INDEX t_k_idx ON t (k ASC) INCLUDE (v) SPLIT AT VALUES ((2), (3));
SET enable_hashagg = off;
SET yb_fetch_row_limit = 1;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k;
SELECT * FROM (
  SELECT /*+ IndexOnlyScan(t t_k_idx) */ k, SUM(v) AS s, COUNT(*) AS c
  FROM t GROUP BY k
) q ORDER BY k;
RESET yb_fetch_row_limit;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P8) GROUP BY ordinal positions
-- =============================================================================

-- PK multiple ordinals
CREATE TABLE t (k1 int, k2 int, k3 int, v int, PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC));
INSERT INTO t VALUES
  (1, 1, 1, 10), (1, 1, 2, 20),
  (1, 2, 1, 7),
  (2, 1, 1, 5), (2, 1, 2, 8);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, k2, SUM(v), COUNT(*) FROM t GROUP BY 1, 2 ORDER BY 1, 2;
SELECT /*+ IndexScan(t t_pkey) */
  k1, k2, SUM(v), COUNT(*) FROM t GROUP BY 1, 2 ORDER BY 1, 2;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P9) SELECT omit / reorder vs GROUP BY
-- =============================================================================

-- Multi-key PK
CREATE TABLE t (k1 int, k2 int, k3 int, v int, PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC));
INSERT INTO t VALUES
  (1, 1, 1, 10), (1, 1, 2, 20),
  (1, 2, 1, 7),
  (2, 1, 1, 5), (2, 1, 2, 8),
  (2, 2, 1, 3);
SET enable_hashagg = off;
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
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P11) Mixed / non-integer leading keys + covering
-- =============================================================================

-- Text leading PK + int suffix, mid-group split
CREATE TABLE t (k text, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES (('b', 2), ('c', 1));
INSERT INTO t VALUES
  ('a', 1, 10), ('a', 2, 20), ('a', 3, 30),
  ('b', 1, 5), ('b', 2, 7), ('b', 3, 8),
  ('c', 1, 40), ('c', 2, 1);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t;

-- Mixed secondary: text + int + date, covering INCLUDE, multi-key GROUP BY
CREATE TABLE t (id int, a text, b int, d date, v real, PRIMARY KEY (id ASC));
INSERT INTO t VALUES
  (1, 'x', 1, '2023-01-01', 1.5), (2, 'x', 1, '2023-01-02', 2.5),
  (3, 'x', 2, '2023-01-01', 3.0),
  (4, 'y', 1, '2023-02-01', 4.0), (5, 'y', 2, '2023-02-01', 5.5),
  (6, 'z', 1, '2023-03-01', 6.0);
CREATE INDEX t_idx ON t (a ASC, b ASC, d ASC) INCLUDE (v)
  SPLIT AT VALUES (('y', 1, '2023-02-01'), ('z', 1, '2023-03-01'));
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_idx) */
  SELECT a, b, d, SUM(v), COUNT(*) FROM t GROUP BY a, b, d ORDER BY a, b, d;
SELECT /*+ IndexOnlyScan(t t_idx) */
  a, b, d, SUM(v), COUNT(*) FROM t GROUP BY a, b, d ORDER BY a, b, d;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_idx) */
  SELECT a, SUM(v), COUNT(*) FROM t GROUP BY a ORDER BY a;
SELECT /*+ IndexOnlyScan(t t_idx) */
  a, SUM(v), COUNT(*) FROM t GROUP BY a ORDER BY a;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P12) DocDB-mirrored edge cases (null COUNT, float/double, suffixes)
-- =============================================================================

-- COUNT(nullable) vs COUNT(*) with NULL agg inputs (each group has >=1 non-NULL
-- for SUM so we do not rely on all-NULL SUM semantics under pushdown).
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC));
INSERT INTO t VALUES
  (1, 1, 10), (1, 2, NULL), (1, 3, 20),
  (2, 1, 5), (2, 2, NULL),
  (3, 1, NULL), (3, 2, 7);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, COUNT(v), COUNT(*), SUM(v) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, COUNT(v), COUNT(*), SUM(v) FROM t GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t;

-- float / double SUM
CREATE TABLE t (k int, id int, f real, d double precision, PRIMARY KEY (k ASC, id ASC));
INSERT INTO t VALUES
  (1, 1, 1.5, 1.25), (1, 2, 2.5, 2.75),
  (2, 1, 3.0, 3.5), (2, 2, 4.5, 0.5);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(f), SUM(d), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(f), SUM(d), COUNT(*) FROM t GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t;

-- Text suffix PK + paging (mirrors StringSuffixGroupStartPaging)
CREATE TABLE t (k int, r text, v int, PRIMARY KEY (k ASC, r ASC));
INSERT INTO t VALUES
  (1, 'aa', 10), (1, 'ab', 20), (1, 'ac', 30),
  (2, 'ba', 5), (2, 'bb', 7),
  (3, 'ca', 40);
SET enable_hashagg = off;
SET yb_fetch_row_limit = 1;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
RESET yb_fetch_row_limit;
RESET enable_hashagg;
DROP TABLE t;

-- DESC suffix PK + paging (mirrors DescSuffixGroupStartPaging)
CREATE TABLE t (k int, r int, v int, PRIMARY KEY (k ASC, r DESC));
INSERT INTO t VALUES
  (1, 3, 10), (1, 2, 20), (1, 1, 30),
  (2, 2, 5), (2, 1, 7),
  (3, 1, 40);
SET enable_hashagg = off;
SET yb_fetch_row_limit = 1;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
RESET yb_fetch_row_limit;
RESET enable_hashagg;
DROP TABLE t;

-- Oversized text MIN/MAX under row limit (approx DocDB oversized STRING)
CREATE TABLE t (k int, id int, s text, PRIMARY KEY (k ASC, id ASC));
INSERT INTO t VALUES
  (1, 1, repeat('a', 256)), (1, 2, repeat('z', 256)),
  (2, 1, repeat('m', 256)), (2, 2, repeat('b', 256));
SET enable_hashagg = off;
SET yb_fetch_row_limit = 1;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, MIN(s), MAX(s), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, length(MIN(s)), length(MAX(s)), left(MIN(s), 1), left(MAX(s), 1), COUNT(*)
  FROM t GROUP BY k ORDER BY k;
RESET yb_fetch_row_limit;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P13) Empty table
-- =============================================================================
CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC));
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P15) All-NULL SUM under pushdown
-- =============================================================================
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC));
INSERT INTO t VALUES
  (1, 1, NULL), (1, 2, NULL),
  (2, 1, 5), (2, 2, NULL);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P21) uuid group keys
-- =============================================================================
CREATE TABLE t (id int, u uuid, v int, PRIMARY KEY (id ASC));
INSERT INTO t VALUES
  (1, 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11', 10),
  (2, 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11', 20),
  (3, 'b0eebc99-9c0b-4ef8-bb6d-6bb9bd380a22', 5),
  (4, 'c0eebc99-9c0b-4ef8-bb6d-6bb9bd380a33', 7),
  (5, 'c0eebc99-9c0b-4ef8-bb6d-6bb9bd380a33', 8);
CREATE INDEX t_u_idx ON t (u ASC) INCLUDE (v)
  SPLIT AT VALUES (('b0eebc99-9c0b-4ef8-bb6d-6bb9bd380a22'));
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_u_idx) */
  SELECT u, SUM(v), COUNT(*) FROM t GROUP BY u ORDER BY u;
SELECT /*+ IndexOnlyScan(t t_u_idx) */
  u, SUM(v), COUNT(*) FROM t GROUP BY u ORDER BY u;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P23) Single group spanning tablets
-- =============================================================================
-- One group key spanning multiple tablets via mid-group splits
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((1, 2), (1, 4));
INSERT INTO t VALUES
  (1, 1, 10), (1, 2, 20), (1, 3, 30), (1, 4, 40), (1, 5, 50);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P25) Window / DISTINCT
-- =============================================================================

SET enable_hashagg = off;

-- -----------------------------------------------------------------------------
-- Setup A: single-column ASC PK - window
-- -----------------------------------------------------------------------------
CREATE TABLE grp (a int, b text, c int, PRIMARY KEY (a ASC));
INSERT INTO grp VALUES
  (1, 'x', 10), (2, 'y', 20), (3, 'x', 30), (4, 'x', 40);

-- P25.3) Window over grouped pushdown (Partial Aggregate under WindowAgg)
EXPLAIN (COSTS OFF) /*+ IndexScan(grp grp_pkey) */
  SELECT a, count(*) AS cnt, sum(count(*)) OVER () AS total
  FROM grp GROUP BY a ORDER BY a;
SELECT /*+ IndexScan(grp grp_pkey) */
  a, count(*) AS cnt, sum(count(*)) OVER () AS total
  FROM grp GROUP BY a ORDER BY a;
DROP TABLE grp;

-- -----------------------------------------------------------------------------
-- Setup B: composite ASC PK - DISTINCT
-- -----------------------------------------------------------------------------
CREATE TABLE grp (a int, b text, c int, PRIMARY KEY (a ASC, b ASC, c ASC));
INSERT INTO grp VALUES
  (1, 'x', 1), (1, 'x', 2),
  (1, 'y', 1),
  (2, 'x', 1), (2, 'x', 2), (2, 'y', 3);

-- P25.6) SELECT DISTINCT combined with GROUP BY
EXPLAIN (COSTS OFF) /*+ IndexScan(grp grp_pkey) */
  SELECT DISTINCT a, count(*) FROM grp GROUP BY a ORDER BY a;
SELECT /*+ IndexScan(grp grp_pkey) */
  DISTINCT a, count(*) FROM grp GROUP BY a ORDER BY a;
DROP TABLE grp;

RESET enable_hashagg;

-- =============================================================================
-- P26) Plain aggregate pushdown with constant in SELECT list
-- =============================================================================
-- Regression: grouped-pushdown wiring must not break plain AGG_PLAIN pushdown
-- when the SELECT list also projects a non-aggregate constant. Contrast with
-- N8.4 (SELECT 1, count(*) ... GROUP BY 1), which is not pushed down.
CREATE TABLE plain_agg (k int, v int, PRIMARY KEY (k ASC));
INSERT INTO plain_agg VALUES (1, 10), (2, 20), (3, 30);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF)
  SELECT 1, count(*) FROM plain_agg;
SELECT 1, count(*) FROM plain_agg;
EXPLAIN (COSTS OFF)
  SELECT 1, count(*), sum(v) FROM plain_agg;
SELECT 1, count(*), sum(v) FROM plain_agg;
RESET enable_hashagg;
DROP TABLE plain_agg;

-- =============================================================================
-- P27) int8 partial combine
-- =============================================================================
-- Two tablets, one group. Each partial is INT_MAX; combining them must
-- stay in int8 (4294967294), not wrap.
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((1, 2));
INSERT INTO t VALUES (1, 1, 2147483647), (1, 2, 2147483647);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(v) FROM t GROUP BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(v) FROM t GROUP BY k;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P28) Group key that is not table attno 1
-- =============================================================================
-- k is attno 2. Guards against comparing group keys at the wrong slot
-- position: reading the sum there would put k = 2 (sum 1) before k = 1
-- (sum 100). Expect k = 1 first.
SET enable_hashagg = off;
CREATE TABLE t (a int, k int, v int, PRIMARY KEY (k ASC));
INSERT INTO t VALUES (0, 1, 100), (0, 2, 1);
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v) FROM t WHERE k IN (1, 2) GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v) FROM t WHERE k IN (1, 2) GROUP BY k ORDER BY k;
DROP TABLE t;

RESET enable_hashagg;

-- =============================================================================
-- P29) Fully bound group key (equality and IN)
-- =============================================================================
-- Grouped reads keep the original binds (no ybctid-batch rewrite): an ordered
-- ybctid batch is merged across tablets by one order tag per row, which
-- grouped partials don't have. Backward IN returns groups high-to-low.
CREATE TABLE grouped_single_key (k int, v int, PRIMARY KEY (k ASC));
INSERT INTO grouped_single_key VALUES (1, 10), (2, 20);
SET enable_hashagg = off;
SELECT k, sum(v) FROM grouped_single_key WHERE k = 1 GROUP BY k;
SELECT k, sum(v) FROM grouped_single_key WHERE k IN (1, 2) GROUP BY k ORDER BY k;
SELECT k, sum(v) FROM grouped_single_key WHERE k IN (1, 2) GROUP BY k ORDER BY k DESC;
-- Leading key IN plus equality on the next key, across three tablets, forward
-- and backward. The IN values land on different tablets, so a ybctid batch
-- would need the ordered merge.
CREATE TABLE grouped_in_eq_split (a int, b int, v int, PRIMARY KEY (a ASC, b ASC))
  SPLIT AT VALUES ((2, 0), (3, 0));
INSERT INTO grouped_in_eq_split
  SELECT a, b, a * 100 + b FROM generate_series(1, 4) a, generate_series(1, 9) b;
EXPLAIN (COSTS OFF) SELECT a, sum(v), count(*) FROM grouped_in_eq_split
  WHERE a IN (1, 2, 3, 4) AND b = 5 GROUP BY a ORDER BY a DESC;
SELECT a, sum(v), count(*) FROM grouped_in_eq_split
  WHERE a IN (1, 2, 3, 4) AND b = 5 GROUP BY a ORDER BY a;
SELECT a, sum(v), count(*) FROM grouped_in_eq_split
  WHERE a IN (1, 2, 3, 4) AND b = 5 GROUP BY a ORDER BY a DESC;
RESET enable_hashagg;
DROP TABLE grouped_single_key;
DROP TABLE grouped_in_eq_split;

-- =============================================================================
-- P30) Dropped columns, GROUP BY a prefix of a multi-column key
-- =============================================================================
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
SET enable_hashagg = off;
EXPLAIN (COSTS OFF)
  SELECT k1, SUM(v), COUNT(*) FROM t_drop GROUP BY k1 ORDER BY k1;
SELECT k1, SUM(v), COUNT(*) FROM t_drop GROUP BY k1 ORDER BY k1;
RESET enable_hashagg;
DROP TABLE t_drop;

-- =============================================================================
-- P31) Non-C collation group key
-- =============================================================================
-- en_US orders 'a' before 'Z'. C would put 'Z' first. The split puts the two
-- 'a' rows on different tablets, so the pushed sum returns two partials that
-- Postgres merges.
CREATE TABLE t_coll (
  k text COLLATE "en_US", r int, v int,
  PRIMARY KEY (k ASC, r ASC))
  SPLIT AT VALUES (('a', 2));
INSERT INTO t_coll VALUES ('a', 1, 10), ('a', 2, 11), ('Z', 1, 7);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF)
  SELECT k, sum(v) FROM t_coll GROUP BY k ORDER BY k;
SELECT k, sum(v) FROM t_coll GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t_coll;

-- =============================================================================
-- P32) Rescan: LATERAL
-- =============================================================================
-- Each outer row rescans the aggregate with a new key bound. The split puts
-- group k = 2 on two tablets, so each pushed-down rescan that reads it merges
-- two partials. x = 4 matches no row: the LATERAL subquery returns no rows.
CREATE TABLE t_rescan (k int, r int, v int, PRIMARY KEY (k ASC, r ASC))
  SPLIT AT VALUES ((2, 2));
INSERT INTO t_rescan VALUES
  (1, 1, 10), (2, 1, 20), (2, 2, 21), (2, 3, 22), (3, 1, 30);
CREATE TABLE t_outer (x int PRIMARY KEY);
INSERT INTO t_outer VALUES (1), (2), (3), (4);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF)
  SELECT o.x, s.k, s.total, s.n
  FROM t_outer o,
    LATERAL (SELECT k, sum(v) AS total, count(*) AS n FROM t_rescan
             WHERE k >= o.x GROUP BY k) s
  ORDER BY o.x, s.k;
SELECT o.x, s.k, s.total, s.n
FROM t_outer o,
  LATERAL (SELECT k, sum(v) AS total, count(*) AS n FROM t_rescan
           WHERE k >= o.x GROUP BY k) s
ORDER BY o.x, s.k;

-- =============================================================================
-- P37) Rescan with a stashed partial
-- =============================================================================
-- LIMIT 1 stops the Agg after the first group, when the first partial of the
-- next group is already in the stash. The rescan for the next outer row must
-- not merge that stale partial.
EXPLAIN (COSTS OFF)
  SELECT o.x, s.k, s.total, s.n
  FROM t_outer o,
    LATERAL (SELECT k, sum(v) AS total, count(*) AS n FROM t_rescan
             WHERE k >= o.x GROUP BY k LIMIT 1) s
  ORDER BY o.x;
SELECT o.x, s.k, s.total, s.n
FROM t_outer o,
  LATERAL (SELECT k, sum(v) AS total, count(*) AS n FROM t_rescan
           WHERE k >= o.x GROUP BY k LIMIT 1) s
ORDER BY o.x;
RESET enable_hashagg;
DROP TABLE t_outer;
DROP TABLE t_rescan;

-- =============================================================================
-- P33) Primary key column order differs from table column order
-- =============================================================================
-- Table order is (r, v, k) and the key is (k, r), so key position and table
-- attno disagree for both key columns. The split puts group k = 2 on two
-- tablets.
CREATE TABLE t_pkord (r int, v int, k int, PRIMARY KEY (k ASC, r ASC))
  SPLIT AT VALUES ((2, 2));
INSERT INTO t_pkord VALUES
  (1, 10, 1), (2, 11, 1),
  (1, 20, 2), (2, 21, 2), (3, 22, 2),
  (1, 30, 3);
SET enable_hashagg = off;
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
RESET enable_hashagg;
DROP TABLE t_pkord;

-- =============================================================================
-- P34) Leaf partition of a partitioned table, named directly
-- =============================================================================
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
SET enable_hashagg = off;
SET enable_seqscan = off;
SET max_parallel_workers_per_gather = 0;
SET enable_partitionwise_aggregate = on;
EXPLAIN (COSTS OFF)
  SELECT k, SUM(v), COUNT(*) FROM p_ord_2 GROUP BY k ORDER BY k;
SELECT k, SUM(v), COUNT(*) FROM p_ord_2 GROUP BY k ORDER BY k;
RESET enable_partitionwise_aggregate;
RESET max_parallel_workers_per_gather;
RESET enable_seqscan;
RESET enable_hashagg;
DROP TABLE p_ord;

-- =============================================================================
-- P35) Key-range condition without ROW comparison
-- A plain range on the leading key column needs no recheck, so the
-- GROUP BY is pushed down.
-- =============================================================================

-- PK IndexScan
CREATE TABLE t (k1 int, k2 int, k3 int, v int,
                PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC))
  SPLIT AT VALUES ((2, 1, 2));
INSERT INTO t SELECT k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v), COUNT(*) FROM t WHERE k1 > 1 GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v), COUNT(*) FROM t WHERE k1 > 1 GROUP BY k1 ORDER BY k1;
RESET enable_hashagg;
DROP TABLE t;

-- Secondary covering IndexOnlyScan
CREATE TABLE t (id int, k1 int, k2 int, k3 int, v int, PRIMARY KEY (id ASC));
INSERT INTO t SELECT row_number() OVER (), k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
CREATE INDEX t_k_idx ON t (k1 ASC, k2 ASC, k3 ASC) INCLUDE (v)
  SPLIT AT VALUES ((2, 1, 2));
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k1, SUM(v), COUNT(*) FROM t WHERE k1 > 1 GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k1, SUM(v), COUNT(*) FROM t WHERE k1 > 1 GROUP BY k1 ORDER BY k1;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P36) ASC/DESC combinations on a three-column key
-- Each split cuts a (k1, k2) group, so the group arrives as two partials.
-- Each order is scanned forward and backward.
-- =============================================================================

-- PK IndexScan
CREATE TABLE t (k1 int, k2 int, k3 int, v int,
                PRIMARY KEY (k1 ASC, k2 DESC, k3 ASC))
  SPLIT AT VALUES ((2, 1, 2));
INSERT INTO t SELECT k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1, k2 DESC;
SELECT /*+ IndexScan(t t_pkey) */
  k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1, k2 DESC;
-- Backward scan
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1 DESC;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1 DESC;
RESET enable_hashagg;
DROP TABLE t;

CREATE TABLE t (k1 int, k2 int, k3 int, v int,
                PRIMARY KEY (k1 DESC, k2 ASC, k3 DESC))
  SPLIT AT VALUES ((2, 1, 2));
INSERT INTO t SELECT k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1 DESC, k2;
SELECT /*+ IndexScan(t t_pkey) */
  k1, k2, SUM(v), COUNT(*) FROM t GROUP BY k1, k2 ORDER BY k1 DESC, k2;
-- Backward scan
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
RESET enable_hashagg;
DROP TABLE t;

-- Secondary covering IndexOnlyScan
CREATE TABLE t (id int, k1 int, k2 int, k3 int, v int, PRIMARY KEY (id ASC));
INSERT INTO t SELECT row_number() OVER (), k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
SET enable_hashagg = off;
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
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P38) NULL group key across tablets and pages
-- =============================================================================
-- The split puts the NULL keys on two tablets, and a one-row page splits them
-- further. Expect one NULL group, forward and backward.
CREATE TABLE t (id int, k int, v int, PRIMARY KEY (id ASC));
INSERT INTO t VALUES (1, 1, 1), (2, 2, 2), (3, NULL, 3), (4, NULL, 4),
  (5, NULL, 5), (6, NULL, 6), (7, 2, 7);
CREATE INDEX t_k_idx ON t (k ASC, id ASC) INCLUDE (v)
  SPLIT AT VALUES ((2, 5));
SET enable_hashagg = off;
SET yb_fetch_row_limit = 1;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k DESC;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k DESC;
RESET yb_fetch_row_limit;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P39) numeric keys that are equal but written differently
-- =============================================================================
-- 1.0, 1.00 and 1 are one group, and the split puts it on two tablets.
CREATE TABLE t (k numeric, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((1, 2));
INSERT INTO t VALUES (1.0, 1, 1), (1.00, 2, 2), (1, 3, 3), (2.50, 1, 4);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) SELECT k, count(*), sum(v) FROM t GROUP BY k ORDER BY k;
SELECT k, count(*), sum(v) FROM t GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P40) Uncommitted writes in the same transaction
-- =============================================================================
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((2, 2));
INSERT INTO t VALUES (1, 1, 10), (2, 1, 20), (2, 2, 21), (3, 1, 30);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
BEGIN;
INSERT INTO t VALUES (2, 3, 22), (4, 1, 40);
DELETE FROM t WHERE k = 1;
SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
SAVEPOINT s;
UPDATE t SET v = v + 100 WHERE k = 2;
SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
ROLLBACK TO SAVEPOINT s;
SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
ROLLBACK;
SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
INSERT INTO t VALUES (3, 2, 31);
SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
COMMIT;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P41) Column added with a default after rows exist
-- =============================================================================
-- The old rows have no stored w, so DocDB reads its default.
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((2, 2));
INSERT INTO t VALUES (1, 1, 10), (2, 1, 20), (2, 2, 21), (3, 1, 30);
ALTER TABLE t ADD COLUMN w int DEFAULT 5;
INSERT INTO t VALUES (2, 3, 22, 7);
CREATE INDEX t_w_idx ON t (w ASC) INCLUDE (v);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, sum(w), min(w), count(w) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, sum(w), min(w), count(w) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_w_idx) */
  SELECT w, sum(v), count(*) FROM t GROUP BY w ORDER BY w;
SELECT /*+ IndexOnlyScan(t t_w_idx) */
  w, sum(v), count(*) FROM t GROUP BY w ORDER BY w;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P42) Non-C collation group key on a secondary Index Only Scan
-- =============================================================================
-- en_US orders 'a' before 'Z'. C would put 'Z' first.
CREATE TABLE t (id int, k text COLLATE "en_US", v int, PRIMARY KEY (id ASC));
INSERT INTO t VALUES (1, 'a', 1), (2, 'Z', 2), (3, 'a', 3), (4, 'b', 4),
  (5, 'Z', 5);
CREATE INDEX t_k_idx ON t (k ASC, id ASC) INCLUDE (v);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P43) Cursor fetching one group at a time
-- =============================================================================
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((2, 2));
INSERT INTO t VALUES
  (1, 1, 10), (2, 1, 20), (2, 2, 21), (2, 3, 22), (3, 1, 30);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
BEGIN;
DECLARE c CURSOR FOR
  SELECT k, sum(v), count(*) FROM t GROUP BY k ORDER BY k;
FETCH 1 FROM c;
FETCH 1 FROM c;
FETCH 1 FROM c;
FETCH 1 FROM c;
CLOSE c;
COMMIT;

-- =============================================================================
-- P44) Generic plan with a parameter
-- =============================================================================
SET plan_cache_mode = force_generic_plan;
PREPARE q(int) AS
  SELECT k, sum(v), count(*) FROM t WHERE k > $1 GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) EXECUTE q(1);
EXECUTE q(0);
EXECUTE q(1);
EXECUTE q(2);
DEALLOCATE q;
RESET plan_cache_mode;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P45) Partial index
-- =============================================================================
-- The scan returns only rows that match the index predicate.
CREATE TABLE t (id int, b int, c int, v int, PRIMARY KEY (id ASC));
INSERT INTO t SELECT i, i % 3, i % 5, i FROM generate_series(1, 60) i;
CREATE INDEX t_part_idx ON t (b ASC) INCLUDE (v) WHERE c = 0;
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_part_idx) */
  SELECT b, sum(v), count(*) FROM t WHERE c = 0 GROUP BY b ORDER BY b;
SELECT /*+ IndexOnlyScan(t t_part_idx) */
  b, sum(v), count(*) FROM t WHERE c = 0 GROUP BY b ORDER BY b;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P46) Catalog table
-- =============================================================================
-- Compare with the GUC off rather than print counts that change between
-- releases. The EXCEPT queries return no rows.
SET enable_hashagg = off;
EXPLAIN (COSTS OFF)
  SELECT attrelid, count(*), max(attnum) FROM pg_attribute
  WHERE attrelid IN ('pg_class'::regclass, 'pg_type'::regclass)
  GROUP BY attrelid ORDER BY attrelid;
CREATE TEMP TABLE r_on AS
  SELECT attrelid, count(*), max(attnum) FROM pg_attribute
  WHERE attrelid IN ('pg_class'::regclass, 'pg_type'::regclass)
  GROUP BY attrelid;
SET yb_enable_docdb_groupby_pushdown = off;
CREATE TEMP TABLE r_off AS
  SELECT attrelid, count(*), max(attnum) FROM pg_attribute
  WHERE attrelid IN ('pg_class'::regclass, 'pg_type'::regclass)
  GROUP BY attrelid;
SET yb_enable_docdb_groupby_pushdown = on;
SELECT count(*) FROM r_on;
SELECT * FROM r_on EXCEPT SELECT * FROM r_off;
SELECT * FROM r_off EXCEPT SELECT * FROM r_on;
DROP TABLE r_on;
DROP TABLE r_off;
RESET enable_hashagg;

-- =============================================================================
-- P47) AVG
-- =============================================================================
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
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, avg(v), avg(s), count(*), sum(v) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, avg(v), avg(s), count(*), sum(v) FROM t GROUP BY k ORDER BY k;
-- Backward scan with one-row pages
SET yb_fetch_row_limit = 1;
SELECT /*+ IndexScan(t t_pkey) */
  k, avg(v), avg(s) FROM t GROUP BY k ORDER BY k DESC;
RESET yb_fetch_row_limit;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, avg(v), avg(s) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, avg(v), avg(s) FROM t GROUP BY k ORDER BY k;
-- The same results with the GUC off
SET yb_enable_docdb_groupby_pushdown TO off;
SELECT /*+ IndexScan(t t_pkey) */
  k, avg(v), avg(s), count(*), sum(v) FROM t GROUP BY k ORDER BY k;
SET yb_enable_docdb_groupby_pushdown TO on;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- P48) Constant arguments
-- =============================================================================
CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC)) SPLIT AT VALUES ((2));
INSERT INTO t VALUES (1, 10), (2, 20), (3, 30);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF)
  SELECT k, sum(1), count(1), min(1) FROM t GROUP BY k ORDER BY k;
SELECT k, sum(1), count(1), min(1) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF)
  SELECT k, sum(NULL::int) FROM t GROUP BY k ORDER BY k;
SELECT k, sum(NULL::int) FROM t GROUP BY k ORDER BY k;
SET yb_enable_docdb_groupby_pushdown TO off;
SELECT k, sum(1), count(1), min(1) FROM t GROUP BY k ORDER BY k;
SELECT k, sum(NULL::int) FROM t GROUP BY k ORDER BY k;
SET yb_enable_docdb_groupby_pushdown TO on;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- Negative tests: the GROUP BY is not pushed down
--
-- No Partial Aggregate in the plan: the GUC is off, the shape is
-- unsupported, or the scan needs a recheck. Results stay correct through
-- regular aggregation.
--   N6) Prepared statement re-execution + GUC flip
--   N7) Fallback paths: unsupported aggregates, clauses, scan paths and
--      GROUP BY shapes
--   N8) Whole-row / ROW / functional dependency / constant edge cases
--   N10) Hash column as the group key
--   N12) MIN on a non-C collation column
--   N13) Rescan: correlated scalar subquery
--   N15) Partitioned tables do not push down
--   N16) ROW comparison on the scan index's key columns (recheck)
--   N17) The infra GUC cannot be changed by a session
--   N18) Parallel-aware scan
--   N19) Aggregates whose transition type DocDB does not compute
--   N20) Group keys that are not a prefix of the scanned index
--   N21) yb_enable_index_aggregate_pushdown off
--   N22) Temporary table
--   N24) ORDER BY inside an aggregate call
--   N25) Ordered-set aggregate
--   N26) Expression key of a secondary index
-- =============================================================================

-- =============================================================================
-- N6) Prepared statement re-execution + GUC flip
-- =============================================================================
-- Pushdown is decided in ExecInitAgg from the current GUC, so flipping
-- yb_enable_docdb_groupby_pushdown between EXECUTEs must take effect without
-- DEALLOCATE / re-PREPARE.
-- The last EXECUTE also checks that pushdown returns once the GUC is on
-- again.
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC));
INSERT INTO t VALUES
  (1, 1, 10), (1, 2, 20),
  (2, 1, 5), (2, 2, 7),
  (3, 1, 40);
SET enable_hashagg = off;
PREPARE yb_grp_push_q AS
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
-- GUC on: Partial Aggregate
EXPLAIN (COSTS OFF) EXECUTE yb_grp_push_q;
EXECUTE yb_grp_push_q;
-- GUC off: same cached plan shape, no pushdown
SET yb_enable_docdb_groupby_pushdown = off;
EXPLAIN (COSTS OFF) EXECUTE yb_grp_push_q;
EXECUTE yb_grp_push_q;
-- GUC on again: pushdown returns
SET yb_enable_docdb_groupby_pushdown = on;
EXPLAIN (COSTS OFF) EXECUTE yb_grp_push_q;
EXECUTE yb_grp_push_q;
DEALLOCATE yb_grp_push_q;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- N7) Fallback paths: unsupported aggregates, clauses, scan paths and
-- GROUP BY shapes
-- =============================================================================
CREATE TABLE t (k1 int, k2 int, v int, PRIMARY KEY (k1 ASC, k2 ASC));
INSERT INTO t VALUES
  (1, 1, 10), (1, 2, 20),
  (2, 1, 5), (2, 2, 7),
  (3, 1, 40);
CREATE INDEX t_v_idx ON t (v ASC);
SET enable_hashagg = off;

-- FILTER clause blocks pushdown
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, COUNT(*) FILTER (WHERE v > 10), SUM(v) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, COUNT(*) FILTER (WHERE v > 10), SUM(v) FROM t GROUP BY k1 ORDER BY k1;

-- DISTINCT aggregate blocks pushdown
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, COUNT(DISTINCT v), SUM(v) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, COUNT(DISTINCT v), SUM(v) FROM t GROUP BY k1 ORDER BY k1;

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

-- Non-prefix GROUP BY (k2 is not a leading index prefix)
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k2, SUM(v), COUNT(*) FROM t GROUP BY k2 ORDER BY k2;
SELECT /*+ IndexScan(t t_pkey) */
  k2, SUM(v), COUNT(*) FROM t GROUP BY k2 ORDER BY k2;

-- HashAggregate path (not AGG_SORTED): unsorted SeqScan input prefers hash
RESET enable_hashagg;
SET enable_sort = off;
EXPLAIN (COSTS OFF) /*+ SeqScan(t) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1;
SELECT * FROM (
  SELECT /*+ SeqScan(t) */ k1, SUM(v) AS s, COUNT(*) AS c FROM t GROUP BY k1
) q ORDER BY k1;
RESET enable_sort;

-- SeqScan path
SET enable_indexscan = off;
SET enable_indexonlyscan = off;
SET enable_bitmapscan = off;
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ SeqScan(t) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ SeqScan(t) */
  k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
RESET enable_indexscan;
RESET enable_indexonlyscan;
RESET enable_bitmapscan;

RESET enable_hashagg;
DROP TABLE t;

-- Secondary IndexScan is not pushed down. Its heap fetches aggregate on
-- main-table tablets, which need not return rows in group-key order.
CREATE TABLE t (id int, k int, v int, PRIMARY KEY (id ASC))
  SPLIT AT VALUES ((4), (7));
INSERT INTO t VALUES
  (1, 1, 10), (2, 2, 100), (3, 3, 1000),
  (4, 1, 20), (5, 2, 200), (6, 3, 2000),
  (7, 1, 30), (8, 2, 300), (9, 3, 3000);
CREATE INDEX t_k_idx ON t (k ASC);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_k_idx) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_k_idx) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t;

-- IndexOnlyScan on a secondary index whose order is NOT the group key.
-- GROUP BY k1 matches the PK prefix, but not the scanned index (v).
-- Pushdown must be refused: the old pk_prefix || scan_index_prefix check
-- would incorrectly enable it. Rows are interleaved in v-order as
-- k1 = 1,2,1,2,3, so DocDB partials would not be consecutive and
-- GroupAggregate would emit unmerged duplicate group keys.
CREATE TABLE t (k1 int, k2 int, v int, PRIMARY KEY (k1 ASC, k2 ASC));
INSERT INTO t VALUES
  (1, 1, 10), (2, 1, 20),
  (1, 2, 30), (2, 2, 40),
  (3, 1, 50);
CREATE INDEX t_v_idx ON t (v ASC) INCLUDE (k1);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_v_idx) */
  SELECT k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexOnlyScan(t t_v_idx) */
  k1, SUM(v), COUNT(*) FROM t GROUP BY k1 ORDER BY k1;
RESET enable_hashagg;
DROP TABLE t;

-- Residual WHERE qual blocks pushdown
CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC));
INSERT INTO t VALUES (1, 10), (2, 20), (3, 5), (4, 30);
SET enable_hashagg = off;
-- Residual filter on non-key column must not push down (keep qual local)
SET yb_enable_expression_pushdown = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, SUM(v), COUNT(*) FROM t WHERE v > 10 GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, SUM(v), COUNT(*) FROM t WHERE v > 10 GROUP BY k ORDER BY k;
SET yb_enable_expression_pushdown = on;
RESET enable_hashagg;
DROP TABLE t;

-- NULLS FIRST forces a Sort above the scan, so grouped pushdown does not apply
CREATE TABLE t (id int, k int, v int, PRIMARY KEY (id ASC));
INSERT INTO t VALUES
  (1, NULL, 10), (2, NULL, 20),
  (3, 1, 5), (4, 1, 7),
  (5, 2, 40);
CREATE INDEX t_k_idx ON t (k ASC) INCLUDE (v);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k NULLS FIRST;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k, SUM(v), COUNT(*) FROM t GROUP BY k ORDER BY k NULLS FIRST;
RESET enable_hashagg;
DROP TABLE t;

-- Join outer plan: grouped pushdown requires a bare Index(Only)Scan child
CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC));
CREATE TABLE t2 (k int, PRIMARY KEY (k ASC));
INSERT INTO t VALUES (1, 10), (2, 20), (3, 30);
INSERT INTO t2 VALUES (1), (2), (3);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF)
  SELECT t.k, SUM(t.v), COUNT(*) FROM t JOIN t2 ON t.k = t2.k GROUP BY t.k ORDER BY t.k;
SELECT t.k, SUM(t.v), COUNT(*) FROM t JOIN t2 ON t.k = t2.k GROUP BY t.k ORDER BY t.k;
RESET enable_hashagg;
DROP TABLE t, t2;

-- GROUP BY expression / ROLLUP / GROUPING SETS (not bare prefix Vars)
CREATE TABLE t (a int, b text, c int, PRIMARY KEY (a ASC));
INSERT INTO t VALUES
  (1, 'x', 10), (2, 'y', 20), (3, 'x', 30), (4, 'y', 40);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT a + 1, count(*) FROM t GROUP BY a + 1 ORDER BY 1;
SELECT /*+ IndexScan(t t_pkey) */
  a + 1, count(*) FROM t GROUP BY a + 1 ORDER BY 1;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT a, count(*) FROM t GROUP BY ROLLUP (a) ORDER BY a NULLS LAST;
SELECT /*+ IndexScan(t t_pkey) */
  a, count(*) FROM t GROUP BY ROLLUP (a) ORDER BY a NULLS LAST;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT a, b, count(*) FROM t GROUP BY GROUPING SETS ((a), (a, b), ())
  ORDER BY a NULLS LAST, b NULLS LAST;
SELECT /*+ IndexScan(t t_pkey) */
  a, b, count(*) FROM t GROUP BY GROUPING SETS ((a), (a, b), ())
  ORDER BY a NULLS LAST, b NULLS LAST;
-- System column as the aggregate argument: not a table column, so neither
-- plain nor grouped pushdown is used.
EXPLAIN (COSTS OFF) SELECT max(tableoid) FROM t;
SELECT max(tableoid) = 't'::regclass FROM t;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT max(tableoid) FROM t WHERE a > 0;
SELECT /*+ IndexScan(t t_pkey) */
  max(tableoid) = 't'::regclass FROM t WHERE a > 0;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT a, max(tableoid) FROM t GROUP BY a ORDER BY a;
SELECT /*+ IndexScan(t t_pkey) */
  a, max(tableoid) = 't'::regclass FROM t GROUP BY a ORDER BY a;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- N8) Whole-row / ROW / functional dependency / constant edge cases
-- =============================================================================

SET enable_hashagg = off;

CREATE TABLE grp (a int, b text, c int, PRIMARY KEY (a ASC));
INSERT INTO grp VALUES
  (1, 'x', 10), (2, 'y', 20), (3, 'x', 30), (4, 'x', 40);

-- N8.1) Whole-row GROUP BY
EXPLAIN (COSTS OFF)
  SELECT grp, count(*), sum(c), min(c), max(c)
  FROM grp GROUP BY grp ORDER BY grp;
SELECT grp, count(*), sum(c), min(c), max(c)
FROM grp GROUP BY grp ORDER BY grp;

-- N8.2) GROUP BY ROW(a, b)
EXPLAIN (COSTS OFF) /*+ IndexScan(grp grp_pkey) */
  SELECT ROW(a, b), count(*), sum(c) FROM grp GROUP BY ROW(a, b) ORDER BY 1;
SELECT /*+ IndexScan(grp grp_pkey) */
  ROW(a, b), count(*), sum(c) FROM grp GROUP BY ROW(a, b) ORDER BY 1;

-- N8.3) GROUP BY PK alone + functional dependency on non-key column
EXPLAIN (COSTS OFF) /*+ IndexScan(grp grp_pkey) */
  SELECT a, b FROM grp GROUP BY a ORDER BY a;
SELECT /*+ IndexScan(grp grp_pkey) */
  a, b FROM grp GROUP BY a ORDER BY a;

-- Omit the grouping column. A non-key Var must not be pushed down:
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

-- N8.4) GROUP BY constant ordinal
EXPLAIN (COSTS OFF)
  SELECT 1, count(*) FROM grp GROUP BY 1;
SELECT 1, count(*) FROM grp GROUP BY 1;

DROP TABLE grp;

RESET enable_hashagg;

-- =============================================================================
-- N10) Hash column as the group key
-- =============================================================================
-- A hash column is not ordered across tablets. The equality makes this an
-- index scan; the group key is still a hash column, so it must not push down.
CREATE TABLE t (k1 int, k2 int, r int, v int,
				PRIMARY KEY ((k1, k2) HASH, r ASC));
INSERT INTO t VALUES
  (1, 1, 1, 10), (1, 1, 2, 20), (1, 2, 1, 5), (2, 1, 1, 7);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v), COUNT(*) FROM t
  WHERE k1 = 1 AND k2 = 1 GROUP BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v), COUNT(*) FROM t
  WHERE k1 = 1 AND k2 = 1 GROUP BY k1;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- N12) MIN on a non-C collation column
-- =============================================================================
-- min(k) stays in Postgres: DocDB has no collation for MIN.
CREATE TABLE t_coll (
  k text COLLATE "en_US", r int, v int,
  PRIMARY KEY (k ASC, r ASC))
  SPLIT AT VALUES (('a', 2));
INSERT INTO t_coll VALUES ('a', 1, 10), ('a', 2, 11), ('Z', 1, 7);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF)
  SELECT min(k) FROM t_coll;
SELECT min(k) FROM t_coll;
RESET enable_hashagg;
DROP TABLE t_coll;

-- =============================================================================
-- N13) Rescan: correlated scalar subquery
-- =============================================================================
-- Each outer row rescans the aggregate with a new key bound. k = o.x fixes
-- the only group key, so the planner drops it; a keyless sorted Agg returns
-- no row for empty input, which plain pushdown cannot express, so it stays
-- in Postgres. x = 4 matches no row: the scalar subquery returns NULL.
CREATE TABLE t_rescan (k int, r int, v int, PRIMARY KEY (k ASC, r ASC))
  SPLIT AT VALUES ((2, 2));
INSERT INTO t_rescan VALUES
  (1, 1, 10), (2, 1, 20), (2, 2, 21), (2, 3, 22), (3, 1, 30);
CREATE TABLE t_outer (x int PRIMARY KEY);
INSERT INTO t_outer VALUES (1), (2), (3), (4);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF)
  SELECT o.x,
    (SELECT sum(t.v) FROM t_rescan t WHERE t.k = o.x GROUP BY t.k)
  FROM t_outer o ORDER BY o.x;
SELECT o.x,
  (SELECT sum(t.v) FROM t_rescan t WHERE t.k = o.x GROUP BY t.k)
FROM t_outer o ORDER BY o.x;
RESET enable_hashagg;
DROP TABLE t_outer;
DROP TABLE t_rescan;

-- =============================================================================
-- N15) Partitioned tables do not push down
-- =============================================================================
-- Partitionwise aggregation puts an Agg directly on each partition's scan:
-- a full Agg when the group keys include the partition key r, a Partial Agg
-- when they do not. Neither may push down. p_ord_2 has a different column
-- order from the parent, so its attnos differ.
CREATE TABLE p_ord (k int, r int, v int, PRIMARY KEY (k ASC, r ASC))
  PARTITION BY RANGE (r);
CREATE TABLE p_ord_1 PARTITION OF p_ord FOR VALUES FROM (1) TO (2);
CREATE TABLE p_ord_2 (v int, r int, k int, PRIMARY KEY (k ASC, r ASC));
ALTER TABLE p_ord ATTACH PARTITION p_ord_2 FOR VALUES FROM (2) TO (5);
INSERT INTO p_ord VALUES
  (1, 1, 10), (1, 2, 11), (2, 1, 20), (3, 1, 30), (3, 2, 31), (3, 3, 32),
  (4, 3, 40);
SET enable_hashagg = off;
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
RESET enable_hashagg;
DROP TABLE p_ord;

-- =============================================================================
-- N16) ROW comparison on the scan index's key columns (recheck)
-- A ROW comparison is bound to DocDB as a range, but the scan still rechecks
-- it, so the GROUP BY is not pushed down.
-- =============================================================================

-- PK IndexScan
CREATE TABLE t (k1 int, k2 int, k3 int, v int,
                PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC))
  SPLIT AT VALUES ((2, 1, 2));
INSERT INTO t SELECT k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k1, SUM(v), COUNT(*) FROM t WHERE (k1, k2) > (1, 1)
  GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexScan(t t_pkey) */
  k1, SUM(v), COUNT(*) FROM t WHERE (k1, k2) > (1, 1)
  GROUP BY k1 ORDER BY k1;
RESET enable_hashagg;
DROP TABLE t;

-- Secondary covering IndexOnlyScan
CREATE TABLE t (id int, k1 int, k2 int, k3 int, v int, PRIMARY KEY (id ASC));
INSERT INTO t SELECT row_number() OVER (), k1, k2, k3, k1 * 100 + k2 * 10 + k3
  FROM generate_series(1, 3) k1, generate_series(1, 2) k2,
       generate_series(1, 3) k3;
CREATE INDEX t_k_idx ON t (k1 ASC, k2 ASC, k3 ASC) INCLUDE (v)
  SPLIT AT VALUES ((2, 1, 2));
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_k_idx) */
  SELECT k1, SUM(v), COUNT(*) FROM t WHERE (k1, k2) > (1, 1)
  GROUP BY k1 ORDER BY k1;
SELECT /*+ IndexOnlyScan(t t_k_idx) */
  k1, SUM(v), COUNT(*) FROM t WHERE (k1, k2) > (1, 1)
  GROUP BY k1 ORDER BY k1;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- N17) The infra GUC cannot be changed by a session
-- =============================================================================
SET yb_enable_docdb_groupby_pushdown_infra = off;

-- =============================================================================
-- N18) Parallel-aware scan
-- =============================================================================
-- A range boundary can split a group between two workers, so a parallel scan
-- is not pushed down.
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((50, 1), (100, 1));
INSERT INTO t SELECT i / 10, i, i FROM generate_series(1, 2000) i;
ANALYZE t;
SET enable_hashagg = off;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_index_scan_size = 0;
SET yb_parallel_range_rows = 10;
SET max_parallel_workers_per_gather = 2;
EXPLAIN (COSTS OFF) /*+ Parallel(t 2 hard) IndexScan(t t_pkey) */
  SELECT k, sum(v), count(*) FROM t WHERE k < 120 GROUP BY k ORDER BY k;
SELECT /*+ Parallel(t 2 hard) IndexScan(t t_pkey) */
  count(*), sum(s), sum(c)
  FROM (SELECT k, sum(v) s, count(*) c FROM t WHERE k < 120 GROUP BY k) q;
RESET max_parallel_workers_per_gather;
RESET yb_parallel_range_rows;
RESET min_parallel_index_scan_size;
RESET parallel_tuple_cost;
RESET parallel_setup_cost;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- N19) Aggregates whose transition type DocDB does not compute
-- =============================================================================
-- DocDB does not compute the transition state of sum or avg of a bigint
-- column, or of avg of a float8 column.
CREATE TABLE t (k int, id int, b bigint, f float8, PRIMARY KEY (k ASC, id ASC));
INSERT INTO t VALUES (1, 1, 10, 1.5), (1, 2, 20, 2.5), (2, 1, 30, 3.5);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) SELECT k, sum(b) FROM t GROUP BY k ORDER BY k;
SELECT k, sum(b) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) SELECT k, avg(b) FROM t GROUP BY k ORDER BY k;
SELECT k, avg(b) FROM t GROUP BY k ORDER BY k;
EXPLAIN (COSTS OFF) SELECT k, avg(f) FROM t GROUP BY k ORDER BY k;
SELECT k, avg(f) FROM t GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- N20) Group keys that are not a prefix of the scanned index
-- =============================================================================
CREATE TABLE t (id int, a int, b int, c int, v int, PRIMARY KEY (id ASC));
INSERT INTO t SELECT i, i % 2, i % 3, i % 5, i FROM generate_series(1, 60) i;
CREATE INDEX t_abc_idx ON t (a ASC, b ASC, c ASC) INCLUDE (v);
SET enable_hashagg = off;
-- IN on b, grouped by a column after it
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_abc_idx) */
  SELECT a, c, sum(v), count(*) FROM t WHERE a = 1 AND b IN (1, 2)
  GROUP BY a, c ORDER BY a, c;
SELECT /*+ IndexOnlyScan(t t_abc_idx) */
  a, c, sum(v), count(*) FROM t WHERE a = 1 AND b IN (1, 2)
  GROUP BY a, c ORDER BY a, c;
-- The planner drops the equality-bound a from the keys, leaving b alone
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_abc_idx) */
  SELECT a, b, sum(v) FROM t WHERE a = 1 GROUP BY a, b ORDER BY a, b;
SELECT /*+ IndexOnlyScan(t t_abc_idx) */
  a, b, sum(v) FROM t WHERE a = 1 GROUP BY a, b ORDER BY a, b;

-- =============================================================================
-- N21) yb_enable_index_aggregate_pushdown off
-- =============================================================================
-- As for plain pushdown, the GUC gates Index Scans only: the Index Only Scan
-- still pushes down.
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
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- N22) Temporary table
-- =============================================================================
CREATE TEMP TABLE tt (k int, v int, PRIMARY KEY (k));
INSERT INTO tt VALUES (1, 1), (2, 3);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) SELECT k, sum(v) FROM tt GROUP BY k ORDER BY k;
SELECT k, sum(v) FROM tt GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE tt;

-- =============================================================================
-- N24) ORDER BY inside an aggregate call
-- =============================================================================
-- The scan returns id in order within each k, so the planner adds no Sort and
-- the Agg reads the scan directly. The ORDER BY in the aggregate call still
-- blocks pushdown.
CREATE TABLE t (k int, id int, v int, PRIMARY KEY (k ASC, id ASC))
  SPLIT AT VALUES ((2, 2));
INSERT INTO t VALUES
  (1, 1, 10), (1, 2, 20), (2, 1, 5), (2, 2, 7), (2, 3, 8), (3, 1, 40);
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, min(id ORDER BY id), max(id ORDER BY id) FROM t
  GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, min(id ORDER BY id), max(id ORDER BY id) FROM t
  GROUP BY k ORDER BY k;

-- =============================================================================
-- N25) Ordered-set aggregate
-- =============================================================================
-- An ordered-set aggregate is not pushed down even when the Agg reads the scan
-- directly.
EXPLAIN (COSTS OFF) /*+ IndexScan(t t_pkey) */
  SELECT k, percentile_disc(0.5) WITHIN GROUP (ORDER BY v) FROM t
  GROUP BY k ORDER BY k;
SELECT /*+ IndexScan(t t_pkey) */
  k, percentile_disc(0.5) WITHIN GROUP (ORDER BY v) FROM t
  GROUP BY k ORDER BY k;
RESET enable_hashagg;
DROP TABLE t;

-- =============================================================================
-- N26) Expression key of a secondary index
-- =============================================================================
-- The Index Only Scan returns k + 1 from the index expression column. That
-- column has no table column behind it, so the GROUP BY is not pushed down.
CREATE TABLE t (id int, k int, v int, PRIMARY KEY (id ASC));
INSERT INTO t SELECT i, i % 4, i FROM generate_series(1, 24) i;
CREATE INDEX t_expr_idx ON t ((k + 1) ASC) INCLUDE (k, v)
  SPLIT AT VALUES ((3));
SET enable_hashagg = off;
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(t t_expr_idx) */
  SELECT k + 1, sum(v), count(*) FROM t GROUP BY k + 1 ORDER BY k + 1;
SELECT /*+ IndexOnlyScan(t t_expr_idx) */
  k + 1, sum(v), count(*) FROM t GROUP BY k + 1 ORDER BY k + 1;
RESET enable_hashagg;
DROP TABLE t;
