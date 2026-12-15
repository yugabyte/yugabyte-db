-- TODO(#29196): [plan-regression] 41 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
--------------------------------------
-- Hash-partitioned tables/indexes.
--------------------------------------

CREATE TABLE t1(h int, r int, v1 int, v2 int, v3 int, primary key(h HASH, r ASC));
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t1_v1_v2_idx on t1(v1 HASH, v2 ASC);
CREATE UNIQUE INDEX t1_v3_uniq_idx on t1(v3 HASH);
RESET yb_enable_cbo;
INSERT INTO t1 VALUES (1,1,1,1,1), (1,2,1,2,5), (5,2,8,9,0), (3,4,2,2,2), (8,2,4,5,9);

--------------------------------------
-- Test unique vs non-unique indexes.

-- Expect to use t1_v3_uniq_idx because will guarantee a single-row scan (due to uniqueness).
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index t1_v3_uniq_idx is no longer used (now t1_v1_v2_idx).
-- Output with yb_enable_cbo = on:
--                                   QUERY PLAN
--    Index Scan using t1_v1_v2_idx on t1  (cost=48.26..48.26 rows=1 width=20)
--      Index Cond: ((v1 = 1) AND (v2 = 1))
--      Storage Filter: (v3 = 1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE v1 = 1 and v2 = 1 and v3 = 1;
RESET yb_enable_cbo;

-- Expect to use t1_v1_v2_idx because the inequality condition on v3 (HASH) is not useful.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                   QUERY PLAN
--    Index Scan using t1_v1_v2_idx on t1  (cost=48.26..48.26 rows=1 width=20)
--      Index Cond: ((v1 = 1) AND (v2 = 1))
--      Storage Filter: (v3 > 1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE v1 = 1 and v2 = 1 and v3 > 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                   QUERY PLAN
--    Index Scan using t1_v1_v2_idx on t1  (cost=48.26..48.26 rows=1 width=20)
--      Index Cond: ((v1 = 1) AND (v2 > 1))
--      Storage Filter: (v3 > 1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE v1 = 1 and v2 > 1 and v3 > 1;
RESET yb_enable_cbo;

--------------------------------------
-- Test covered vs uncovered indexes.

-- Should prioritize the pkey index because it covers all columns (index only scan).
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t1_pkey on t1  (cost=21.15..21.15 rows=1 width=20)
--      Index Cond: (h = 1)
--      Storage Filter: (v1 = 1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE h = 1 and v1 = 1;
RESET yb_enable_cbo;
SELECT * FROM t1 WHERE h = 1 and v1 = 1;

-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t1_pkey on t1  (cost=21.15..21.15 rows=1 width=20)
--      Index Cond: (yb_hash_code(h) = 4624)
--      Storage Filter: (v1 = 1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE yb_hash_code(h) = yb_hash_code(1) and v1 = 1;
RESET yb_enable_cbo;
SELECT * FROM t1 WHERE yb_hash_code(h) = yb_hash_code(1) and v1 = 1;

-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t1_pkey on t1  (cost=21.10..21.10 rows=1 width=20)
--      Index Cond: ((h = 1) AND (r = 2))
--      Storage Filter: ((v1 = 1) AND (v2 = 2))
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE h = 1 and r = 2 and v1 = 1 and v2 = 2;
RESET yb_enable_cbo;
SELECT * FROM t1 WHERE h = 1 and r = 2 and v1 = 1 and v2 = 2;

-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t1_pkey on t1  (cost=21.10..21.10 rows=1 width=20)
--      Index Cond: ((yb_hash_code(h) = 4624) AND (r = 2))
--      Storage Filter: ((v2 = 2) AND (v1 = 1))
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE yb_hash_code(h) = yb_hash_code(1) and r = 2 and v1 = 1 and v2 = 2;
RESET yb_enable_cbo;
SELECT * FROM t1 WHERE yb_hash_code(h) = yb_hash_code(1) and r = 2 and v1 = 1 and v2 = 2;

-- Should prioritize the t1_v1_v2_idx because it is fully specified.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index t1_v1_v2_idx is no longer used (now t1_pkey).
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t1_pkey on t1  (cost=21.15..21.15 rows=1 width=20)
--      Index Cond: (h = 1)
--      Storage Filter: ((v1 = 1) AND (v2 = 2))
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE h = 1 and v1 = 1 and v2 = 2;
RESET yb_enable_cbo;
SELECT * FROM t1 WHERE h = 1 and v1 = 1 and v2 = 2;

-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t1_pkey on t1  (cost=21.15..21.15 rows=1 width=20)
--      Index Cond: (yb_hash_code(h) = 4624)
--      Storage Filter: ((v1 = 1) AND (v2 = 2))
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE yb_hash_code(h) = yb_hash_code(1) and v1 = 1 and v2 = 2;
RESET yb_enable_cbo;
SELECT * FROM t1 WHERE yb_hash_code(h) = yb_hash_code(1) and v1 = 1 and v2 = 2;

--------------------------------------
-- Test partial indexes.

-- Should use t1_v1_v2_idx because conditions partly match.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                   QUERY PLAN
--    Index Scan using t1_v1_v2_idx on t1  (cost=48.31..48.31 rows=2 width=20)
--      Index Cond: (v1 = 1)
--      Storage Filter: (v3 > 1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE v1 = 1 AND v3 > 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                   QUERY PLAN
--    Index Scan using t1_v1_v2_idx on t1  (cost=48.31..48.31 rows=2 width=20)
--      Index Cond: (v1 = 1)
--      Storage Filter: (v3 > 2)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE v1 = 1 AND v3 > 2;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                   QUERY PLAN
--    Index Scan using t1_v1_v2_idx on t1  (cost=48.31..48.31 rows=2 width=20)
--      Index Cond: (v1 = 1)
--      Storage Filter: (v3 > 3)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE v1 = 1 AND v3 > 3;
RESET yb_enable_cbo;

-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t1_v1_v2_uniq_partial_idx ON t1(v1, v2) WHERE v3 > 2;
RESET yb_enable_cbo;

-- Should still use t1_v1_v2_idx because partial index condition does not match.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t1_v1_v2_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                        QUERY PLAN
--    Seq Scan on t1  (cost=21.32..21.32 rows=1 width=20)
--      Storage Filter: ((v3 > 1) AND (v1 = 1))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE v1 = 1 AND v3 > 1;
RESET yb_enable_cbo;

-- Should both use t1_v1_v2_uniq_partial_idx.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t1_v1_v2_uniq_partial_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                        QUERY PLAN
--    Seq Scan on t1  (cost=21.32..21.32 rows=1 width=20)
--      Storage Filter: ((v3 > 2) AND (v1 = 1))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE v1 = 1 AND v3 > 2;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t1_v1_v2_uniq_partial_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                        QUERY PLAN
--    Seq Scan on t1  (cost=21.32..21.32 rows=1 width=20)
--      Storage Filter: ((v3 > 3) AND (v1 = 1))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t1 WHERE v1 = 1 AND v3 > 3;
RESET yb_enable_cbo;

--------------------------------------
-- Multiple hash columns.

CREATE TABLE t4(h1 int, h2 int, v1 int, primary key((h1, h2) hash));
INSERT INTO t4 (SELECT s, s, s FROM generate_series(1,1000) s);

-- Should use index scan when equality conditions use all hash columns
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t4_pkey on t4  (cost=21.10..21.10 rows=1 width=12)
--      Index Cond: ((h1 = 1) AND (h2 = 2))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * from t4 where h1 = 1 and h2 = 2;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t4_pkey on t4  (cost=21.10..21.10 rows=1 width=12)
--      Index Cond: ((h1 = 4624) AND (h2 = 2))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * from t4 where h1 = yb_hash_code(1) and h2 = 2;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t4_pkey on t4  (cost=21.10..21.10 rows=1 width=12)
--      Index Cond: ((h1 = 4624) AND (h2 = 49348))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * from t4 where h1 = yb_hash_code(1) and h2 = yb_hash_code(2);
RESET yb_enable_cbo;

-- Should not use index scan when the filter does not have equality on all hash columns
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Scan.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t4_pkey on t4  (cost=21.00..21.00 rows=5 width=12)
--      Index Cond: (h1 = 1)
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * from t4 where h1 = 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Scan.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t4_pkey on t4  (cost=21.00..21.00 rows=2 width=12)
--      Index Cond: (h1 = 1)
--      Storage Filter: (h2 > 10)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * from t4 where h1 = 1 and h2 > 10;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                         QUERY PLAN
--    Seq Scan on t4  (cost=83.78..83.78 rows=111 width=12)
--      Storage Filter: ((h1 > 1) AND (h2 > 10))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * from t4 where h1 > 1 and h2 > 10;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Scan.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t4_pkey on t4  (cost=21.00..21.00 rows=2 width=12)
--      Index Cond: (h2 = 10)
--      Storage Filter: (h1 > 1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * from t4 where h1 > 1 and h2 = 10;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan -> Bitmap Index Scan, YB Bitmap Table Scan.
-- Output with yb_enable_cbo = on:
--                                      QUERY PLAN
--    YB Bitmap Table Scan on t4  (cost=67.35..67.35 rows=10 width=12)
--      Storage Recheck Cond: ((h1 = 1) OR (h2 = 2))
--      ->  BitmapOr  (cost=42.03..42.03 rows=1000 width=0)
--            ->  Bitmap Index Scan on t4_pkey  (cost=0.00..21.01 rows=1000 width=0)
--                  Index Cond: (h1 = 1)
--            ->  Bitmap Index Scan on t4_pkey  (cost=0.00..21.01 rows=1000 width=0)
--                  Index Cond: (h2 = 2)
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * from t4 where h1 = 1 or h2 = 2;
RESET yb_enable_cbo;

--------------------------------------
-- Range-partitioned tables/indexes.
--------------------------------------

CREATE TABLE t2(h int, r int, v1 int, v2 int, v3 int, primary key(h ASC, r ASC));
CREATE INDEX t2_v1_v2_idx on t2(v1 ASC, v2 ASC);
CREATE UNIQUE INDEX t2_v3_uniq_idx on t2(v3 ASC);

-- Expect to use t2_v3_uniq_idx because will guarantee a single-row scan (due to uniqueness).
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index t2_v3_uniq_idx is no longer used (now t2_v1_v2_idx).
-- Output with yb_enable_cbo = on:
--                                   QUERY PLAN
--    Index Scan using t2_v1_v2_idx on t2  (cost=48.25..48.25 rows=1 width=20)
--      Index Cond: ((v1 = 1) AND (v2 = 1))
--      Storage Filter: (v3 = 1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t2 WHERE v1 = 1 and v2 = 1 and v3 = 1;
RESET yb_enable_cbo;

-- Expect to use t2_v1_v2_idx because condition partly matches.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                    QUERY PLAN
--    Index Scan using t2_v1_v2_idx on t2  (cost=48.24..48.24 rows=111 width=20)
--      Index Cond: ((v1 >= 1) AND (v2 > 1))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t2 WHERE v1 >= 1 and v2 > 1;
RESET yb_enable_cbo;

--------------------------------------
-- Test covered vs uncovered indexes.

-- Should prioritize the pkey index because it covers all columns (index only scan).
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t2_pkey on t2  (cost=21.15..21.15 rows=1 width=20)
--      Index Cond: (h = 1)
--      Storage Filter: (v1 = 1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t2 WHERE h = 1 and v1 = 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t2_pkey on t2  (cost=21.10..21.10 rows=1 width=20)
--      Index Cond: ((h = 1) AND (r = 2))
--      Storage Filter: ((v1 = 1) AND (v2 = 2))
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t2 WHERE h = 1 and r = 2 and v1 = 1 and v2 = 2;
RESET yb_enable_cbo;

-- Should prioritize the t1_v1_v2_idx because it is fully specified.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index t2_v1_v2_idx is no longer used (now t2_pkey).
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using t2_pkey on t2  (cost=21.15..21.15 rows=1 width=20)
--      Index Cond: (h = 1)
--      Storage Filter: ((v1 = 1) AND (v2 = 2))
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t2 WHERE h = 1 and v1 = 1 and v2 = 2;
RESET yb_enable_cbo;

--------------------------------------
-- Test partial indexes.

DROP INDEX t2_v3_uniq_idx;

-- Should use t1_v1_v2_idx because conditions partly match.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                   QUERY PLAN
--    Index Scan using t2_v1_v2_idx on t2  (cost=48.30..48.30 rows=2 width=20)
--      Index Cond: (v1 = 1)
--      Storage Filter: (v3 > 1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t2 WHERE v1 = 1 AND v3 > 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                   QUERY PLAN
--    Index Scan using t2_v1_v2_idx on t2  (cost=48.30..48.30 rows=2 width=20)
--      Index Cond: (v1 = 1)
--      Storage Filter: (v3 > 2)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t2 WHERE v1 = 1 AND v3 > 2;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                   QUERY PLAN
--    Index Scan using t2_v1_v2_idx on t2  (cost=48.30..48.30 rows=2 width=20)
--      Index Cond: (v1 = 1)
--      Storage Filter: (v3 > 3)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t2 WHERE v1 = 1 AND v3 > 3;
RESET yb_enable_cbo;

CREATE INDEX t2_v1_v2_uniq_partial_idx ON t2(v1, v2) WHERE v3 > 2;

-- Should still use t1_v1_v2_idx because partial index condition does not match.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                   QUERY PLAN
--    Index Scan using t2_v1_v2_idx on t2  (cost=48.30..48.30 rows=2 width=20)
--      Index Cond: (v1 = 1)
--      Storage Filter: (v3 > 1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t2 WHERE v1 = 1 AND v3 > 1;
RESET yb_enable_cbo;

-- Should both use t1_v1_v2_uniq_partial_idx.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                         QUERY PLAN
--    Index Scan using t2_v1_v2_uniq_partial_idx on t2  (cost=48.30..48.30 rows=2 width=20)
--      Index Cond: (v1 = 1)
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t2 WHERE v1 = 1 AND v3 > 2;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index t2_v1_v2_uniq_partial_idx is no longer used (now t2_v1_v2_idx).
-- Output with yb_enable_cbo = on:
--                                   QUERY PLAN
--    Index Scan using t2_v1_v2_idx on t2  (cost=48.30..48.30 rows=2 width=20)
--      Index Cond: (v1 = 1)
--      Storage Filter: (v3 > 3)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t2 WHERE v1 = 1 AND v3 > 3;
RESET yb_enable_cbo;

--------------------------------------
-- Backwards vs forward scans.
--------------------------------------

CREATE TABLE t3(k int primary key, v1 int, v2 int);
CREATE INDEX asc_idx on t3(v1 HASH, v2 ASC);
CREATE INDEX desc_idx on t3(v1 HASH, v2 DESC);

-- Should use asc index.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using asc_idx on t3  (cost=48.30..48.30 rows=5 width=12)
--      Index Cond: (v1 = 1)
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t3 WHERE v1 = 1 ORDER BY v2 ASC;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using asc_idx on t3  (cost=48.25..48.25 rows=2 width=12)
--      Index Cond: ((v1 = 1) AND (v2 > 3))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t3 WHERE v1 = 1 AND v2 > 3 ORDER BY v2 ASC;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Index Scan using asc_idx on t3  (cost=48.30..48.30 rows=2 width=12)
--      Index Cond: ((v1 = 1) AND (v2 <= 3))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t3 WHERE v1 = 1 AND v2 <= 3 ORDER BY v2 ASC;
RESET yb_enable_cbo;

-- Should use desc index.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                 QUERY PLAN
--    Index Scan using desc_idx on t3  (cost=48.30..48.30 rows=5 width=12)
--      Index Cond: (v1 = 1)
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t3 WHERE v1 = 1 ORDER BY v2 DESC;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                 QUERY PLAN
--    Index Scan using desc_idx on t3  (cost=48.25..48.25 rows=2 width=12)
--      Index Cond: ((v1 = 1) AND (v2 > 3))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t3 WHERE v1 = 1 AND v2 > 3 ORDER BY v2 DESC;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                 QUERY PLAN
--    Index Scan using desc_idx on t3  (cost=48.30..48.30 rows=2 width=12)
--      Index Cond: ((v1 = 1) AND (v2 <= 3))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN SELECT * FROM t3 WHERE v1 = 1 AND v2 <= 3 ORDER BY v2 DESC;
RESET yb_enable_cbo;

DROP TABLE t1;
DROP TABLE t2;
DROP TABLE t3;
DROP TABLE t4;

-- Issue #21133
CREATE TABLE bb (
    pk serial NOT NULL,
    col_int_key integer,
    CONSTRAINT bb_pkey PRIMARY KEY(pk ASC)
);

CREATE TABLE c (
    pk serial NOT NULL,
    col_int_key integer,
    CONSTRAINT c_pkey PRIMARY KEY(pk ASC)
);

CREATE TABLE cc (
    pk serial NOT NULL,
    col_int_nokey integer,
    col_int_key integer,
    CONSTRAINT cc_pkey PRIMARY KEY(pk ASC)
);
CREATE INDEX bb_int_key ON bb (col_int_key ASC);
CREATE INDEX c_int_key ON c (col_int_key ASC);
CREATE INDEX cc_int_key ON cc (col_int_key ASC);
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Nested Loop, Seq Scan, YB Batched Nested Loop -> Hash, Hash Join, Index Scan. Index c_int_key, bb_int_key is no longer used (now cc_pkey, bb_pkey, c_pkey).
-- Output with yb_enable_cbo = on:
--                                               QUERY PLAN
--    Hash Join (actual rows=0.00 loops=1)
--      Hash Cond: (table2.col_int_key = table1.pk)
--      Join Filter: (table2.col_int_key < (SubPlan expr_1))
--      ->  Index Only Scan using cc_int_key on cc table2 (never executed)
--            Heap Fetches: 0
--      ->  Hash (actual rows=0.00 loops=1)
--            Buckets: 1024 (originally 1024)  Original Batches: 1
--            ->  Index Scan using cc_pkey on cc table1 (actual rows=0.00 loops=1)
--      SubPlan expr_1
--        ->  Hash Semi Join (never executed)
--              Hash Cond: (cc.col_int_nokey = child_subquery1_t1.pk)
--              ->  Seq Scan on cc (never executed)
--              ->  Hash (never executed)
--                    ->  Hash Join (never executed)
--                          Hash Cond: (child_subquery1_t1.col_int_key = child_subquery1_t2.pk)
--                          ->  Index Scan using bb_pkey on bb child_subquery1_t1 (never executed)
--                          ->  Hash (never executed)
--                                ->  Index Scan using c_pkey on c child_subquery1_t2 (never executed)
--                                      Storage Filter: (col_int_key <= table1.pk)
--   (19 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT
FROM
    CC AS table1
    JOIN CC AS table2 ON (
        table2.col_int_key = table1.pk
    )
WHERE
    table2.col_int_key < (
        SELECT
            col_int_nokey
        FROM
            CC
        WHERE
            col_int_nokey IN (
                SELECT
                    CHILD_SUBQUERY1_t1.pk
                FROM
                    BB AS CHILD_SUBQUERY1_t1
                    JOIN C AS CHILD_SUBQUERY1_t2 ON (
                        CHILD_SUBQUERY1_t2.pk = CHILD_SUBQUERY1_t1.col_int_key
                    )
                WHERE
                    CHILD_SUBQUERY1_t2.col_int_key <= table1.pk
            )
    );
RESET yb_enable_cbo;
DROP TABLE bb;
DROP TABLE c;
DROP TABLE cc;
