-- TODO(#29196): [plan-regression] 14 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
--------------------------------------
-- Set up tables.
--------------------------------------

CREATE TABLE t1(h int, r int, v1 int, v2 int, v3 int, primary key(h HASH, r ASC));
CREATE INDEX t1_v1_v2_idx on t1(v1 HASH, v2 ASC);
CREATE UNIQUE INDEX t1_v3_uniq_idx on t1(v3 HASH);
INSERT INTO t1 VALUES (1,2,4,9,2), (2,3,2,4,6);

CREATE TABLE t2(h int, r int, v1 int, v2 int, v3 int, primary key(h HASH, r ASC));
CREATE INDEX t2_v1_v2_idx on t2(v1 HASH, v2 ASC);
CREATE UNIQUE INDEX t2_v3_uniq_idx on t2(v3 HASH);
INSERT INTO t2 VALUES (5,5,4,9,2), (1,2,4,3,4), (2,3,4,5,6), (2,4,4,2,3);

CREATE TABLE t3(h int, r int, v1 int, v2 int, v3 int, primary key(h ASC, r ASC));
CREATE INDEX t3_v1_v2_idx on t3(v1 ASC, v2 ASC);
CREATE UNIQUE INDEX t3_v3_uniq_idx on t3(v3 ASC);
INSERT INTO t3 VALUES (1,2,4,5,7), (1,3,8,6,1), (4,3,7,3,2);

CREATE TABLE t4(h int, r int, v1 int, v2 int, primary key(h ASC, r ASC));

-- Should make use of eq transitivity and use pkey on both tables.
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     JOIN t2 on t1.h = t2.h and t1.r = t2.r
WHERE t1.h = 2 and t2.r = 3;
SELECT *
FROM t1
     JOIN t2 on t1.h = t2.h and t1.r = t2.r
WHERE t1.h = 2 and t2.r = 3;

-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                    QUERY PLAN
--    YB Batched Nested Loop Join
--      Join Filter: (t2.h = t1.h)
--      ->  Index Scan using t2_pkey on t2
--            Index Cond: (r = 3)
--      ->  Index Scan using t1_pkey on t1
--            Index Cond: ((h = ANY (ARRAY[t2.h, $1, $2, ..., $1023])) AND (yb_hash_code(h) = 49348) AND (r = 3))
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     JOIN t2 on t1.h = t2.h and t1.r = t2.r
WHERE yb_hash_code(t1.h) = yb_hash_code(2) and t2.r = 3;
RESET yb_enable_cbo;
SELECT *
FROM t1
     JOIN t2 on t1.h = t2.h and t1.r = t2.r
WHERE yb_hash_code(t1.h) = yb_hash_code(2) and t2.r = 3;

-- Should make use of eq transitivity and use full pkey on t2 and partial pkey on t1.
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     JOIN t2 on t1.h = t2.h
WHERE t1.h = 2 and t2.r = 3;
SELECT *
FROM t1
     JOIN t2 on t1.h = t2.h
WHERE t1.h = 2 and t2.r = 3;

-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                              QUERY PLAN
--    YB Batched Nested Loop Join
--      Join Filter: (t2.h = t1.h)
--      ->  Index Scan using t2_pkey on t2
--            Index Cond: (r = 3)
--      ->  Index Scan using t1_pkey on t1
--            Index Cond: ((h = ANY (ARRAY[t2.h, $1, $2, ..., $1023])) AND (yb_hash_code(h) = 49348))
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     JOIN t2 on t1.h = t2.h
WHERE yb_hash_code(t1.h) = yb_hash_code(2) and t2.r = 3;
RESET yb_enable_cbo;
SELECT *
FROM t1
     JOIN t2 on t1.h = t2.h
WHERE yb_hash_code(t1.h) = yb_hash_code(2) and t2.r = 3;

-- Should use pkey index on t1 (a) and t2_v1_v2_idx (due to join condition).
EXPLAIN (COSTS OFF) SELECT *
FROM t1 as a
     JOIN t1 as b on a.h = b.v1
WHERE a.h = 2 and a.r = 3;
SELECT *
FROM t1 as a
     JOIN t1 as b on a.h = b.v1
WHERE a.h = 2 and a.r = 3;

-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan no longer has Materialize.
-- Output with yb_enable_cbo = on:
--                            QUERY PLAN
--    Nested Loop
--      ->  Index Scan using t1_pkey on t1 a
--            Index Cond: ((yb_hash_code(h) = 49348) AND (r = 3))
--      ->  Index Scan using t1_v1_v2_idx on t1 b
--            Index Cond: (yb_hash_code(v1) = 49348)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1 as a
     JOIN t1 as b on yb_hash_code(a.h) = yb_hash_code(b.v1)
WHERE yb_hash_code(a.h) = yb_hash_code(2) and a.r = 3;
RESET yb_enable_cbo;
SELECT *
FROM t1 as a
     JOIN t1 as b on yb_hash_code(a.h) = yb_hash_code(b.v1)
WHERE yb_hash_code(a.h) = yb_hash_code(2) and a.r = 3;

-- Should make use of eq transitivity and use pkey on all 3 tables (then sort 1 row in memory).
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     JOIN t2 on t1.h = t2.h and t1.r = t2.r
     JOIN t3 on t2.h = t3.h and t1.r = t3.r
WHERE t1.h = 1 and t3.r = 2
ORDER BY t3.v3 DESC;
SELECT *
FROM t1
     JOIN t2 on t1.h = t2.h and t1.r = t2.r
     JOIN t3 on t2.h = t3.h and t1.r = t3.r
WHERE t1.h = 1 and t3.r = 2
ORDER BY t3.v3 DESC;

-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Merge Join, YB Batched Nested Loop -> Hash, Hash Join, Nested Loop.
-- Output with yb_enable_cbo = on:
--                                     QUERY PLAN
--    Sort
--      Sort Key: t3.v3 DESC
--      ->  Hash Join
--            Hash Cond: (t2.h = t1.h)
--            ->  Index Scan using t2_pkey on t2
--                  Index Cond: (r = 2)
--            ->  Hash
--                  ->  Nested Loop
--                        ->  Index Scan using t1_pkey on t1
--                              Index Cond: ((yb_hash_code(h) = 4624) AND (r = 2))
--                        ->  Index Scan using t3_pkey on t3
--                              Index Cond: ((h = t1.h) AND (r = 2))
--   (12 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     JOIN t2 on t1.h = t2.h and t1.r = t2.r
     JOIN t3 on t2.h = t3.h and t1.r = t3.r
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t3.r = 2
ORDER BY t3.v3 DESC;
RESET yb_enable_cbo;

SELECT *
FROM t1
     JOIN t2 on t1.h = t2.h and t1.r = t2.r
     JOIN t3 on t2.h = t3.h and t1.r = t3.r
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t3.r = 2
ORDER BY t3.v3 DESC;

SELECT *
FROM t1
     JOIN t2 on yb_hash_code(t1.h) = yb_hash_code(t2.h) and t1.r = t2.r
     JOIN t3 on t2.h = t3.h and t1.r = t3.r
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t3.r = 2
ORDER BY t3.v3 DESC;

-- Should use v3_uniq_idx on t3 and t2 and v1_v2_idx (on partial key) for t1.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: YB Batched Nested Loop -> Hash, Hash Join. Index t1_v1_v2_idx is no longer used (now t1_pkey).
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Nested Loop
--      ->  Hash Join
--            Hash Cond: (t1.v1 = t2.v1)
--            ->  Index Scan using t1_pkey on t1
--                  Index Cond: (h = 1)
--            ->  Hash
--                  ->  Index Scan using t2_v3_uniq_idx on t2
--                        Index Cond: (v3 = 2)
--      ->  Index Scan using t3_v3_uniq_idx on t3
--            Index Cond: (v3 = 2)
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     JOIN t2 on t1.v1 = t2.v1
     JOIN t3 on t2.v3 = t3.v3
WHERE t1.h = 1 and t3.v3 = 2
ORDER BY t3.v3 ASC;
RESET yb_enable_cbo;
SELECT *
FROM t1
     JOIN t2 on t1.v1 = t2.v1
     JOIN t3 on t2.v3 = t3.v3
WHERE t1.h = 1 and t3.v3 = 2
ORDER BY t3.v3 ASC;

-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Nested Loop -> Hash, Hash Join.
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Nested Loop
--      ->  Hash Join
--            Hash Cond: (t1.v1 = t2.v1)
--            ->  Index Scan using t1_pkey on t1
--                  Index Cond: (yb_hash_code(h) = 4624)
--            ->  Hash
--                  ->  Index Scan using t2_v3_uniq_idx on t2
--                        Index Cond: (v3 = 2)
--      ->  Index Scan using t3_v3_uniq_idx on t3
--            Index Cond: (v3 = 2)
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     JOIN t2 on t1.v1 = t2.v1
     JOIN t3 on t2.v3 = t3.v3
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t3.v3 = 2
ORDER BY t3.v3 ASC;
RESET yb_enable_cbo;
SELECT *
FROM t1
     JOIN t2 on t1.v1 = t2.v1
     JOIN t3 on t2.v3 = t3.v3
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t3.v3 = 2
ORDER BY t3.v3 ASC;

-- Should still use same indexes as above, only t3.v1 > 5 condition for filtering.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: YB Batched Nested Loop -> Hash, Hash Join. Index t1_v1_v2_idx is no longer used (now t1_pkey).
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Nested Loop
--      ->  Hash Join
--            Hash Cond: (t1.v1 = t2.v1)
--            ->  Index Scan using t1_pkey on t1
--                  Index Cond: (h = 1)
--            ->  Hash
--                  ->  Index Scan using t2_v3_uniq_idx on t2
--                        Index Cond: (v3 = 2)
--      ->  Index Scan using t3_v3_uniq_idx on t3
--            Index Cond: (v3 = 2)
--            Storage Filter: (v1 > 5)
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     JOIN t2 on t1.v1 = t2.v1
     JOIN t3 on t2.v3 = t3.v3
WHERE t1.h = 1 and t3.v3 = 2 and t3.v1 > 5
ORDER BY t3.v3 ASC;
RESET yb_enable_cbo;
SELECT *
FROM t1
     JOIN t2 on t1.v1 = t2.v1
     JOIN t3 on t2.v3 = t3.v3
WHERE t1.h = 1 and t3.v3 = 2 and t3.v1 > 5
ORDER BY t3.v3 ASC;

-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Nested Loop -> Hash, Hash Join.
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Nested Loop
--      ->  Hash Join
--            Hash Cond: (t1.v1 = t2.v1)
--            ->  Index Scan using t1_pkey on t1
--                  Index Cond: (yb_hash_code(h) = 4624)
--            ->  Hash
--                  ->  Index Scan using t2_v3_uniq_idx on t2
--                        Index Cond: (v3 = 2)
--      ->  Index Scan using t3_v3_uniq_idx on t3
--            Index Cond: (v3 = 2)
--            Storage Filter: (v1 > 5)
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     JOIN t2 on t1.v1 = t2.v1
     JOIN t3 on t2.v3 = t3.v3
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t3.v3 = 2 and t3.v1 > 5
ORDER BY t3.v3 ASC;
RESET yb_enable_cbo;
SELECT *
FROM t1
     JOIN t2 on t1.v1 = t2.v1
     JOIN t3 on t2.v3 = t3.v3
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t3.v3 = 2 and t3.v1 > 5
ORDER BY t3.v3 ASC;

-- Should use pkey on t1, then v3_uniq_idx on t2 and v1_v2_idx on t3.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: YB Batched Nested Loop -> Nested Loop.
-- Output with yb_enable_cbo = on:
--                           QUERY PLAN
--    Sort
--      Sort Key: t3.v3 DESC
--      ->  Nested Loop Left Join
--            ->  Nested Loop Left Join
--                  ->  Index Scan using t1_pkey on t1
--                        Index Cond: ((h = 1) AND (r = 2))
--                  ->  Index Scan using t2_v3_uniq_idx on t2
--                        Index Cond: (v3 = t1.v3)
--            ->  Index Scan using t3_v1_v2_idx on t3
--                  Index Cond: ((v1 = t1.v1) AND (v1 = t1.v1))
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     FULL JOIN t2 on t1.v3 = t2.v3
     FULL JOIN t3 on t1.v1 = t3.v1 and t3.v1 = t1.v1
WHERE t1.h = 1 and t1.r = 2
ORDER BY t3.v3 DESC;
RESET yb_enable_cbo;
SELECT *
FROM t1
     FULL JOIN t2 on t1.v3 = t2.v3
     FULL JOIN t3 on t1.v1 = t3.v1 and t3.v1 = t1.v1
WHERE t1.h = 1 and t1.r = 2
ORDER BY t3.v3 DESC;

-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: YB Batched Nested Loop -> Nested Loop.
-- Output with yb_enable_cbo = on:
--                                  QUERY PLAN
--    Sort
--      Sort Key: t3.v3 DESC
--      ->  Nested Loop Left Join
--            ->  Nested Loop Left Join
--                  ->  Index Scan using t1_pkey on t1
--                        Index Cond: ((yb_hash_code(h) = 4624) AND (r = 2))
--                  ->  Index Scan using t2_v3_uniq_idx on t2
--                        Index Cond: (v3 = t1.v3)
--            ->  Index Scan using t3_v1_v2_idx on t3
--                  Index Cond: ((v1 = t1.v1) AND (v1 = t1.v1))
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     FULL JOIN t2 on t1.v3 = t2.v3
     FULL JOIN t3 on t1.v1 = t3.v1 and t3.v1 = t1.v1
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t1.r = 2
ORDER BY t3.v3 DESC;
RESET yb_enable_cbo;
SELECT *
FROM t1
     FULL JOIN t2 on t1.v3 = t2.v3
     FULL JOIN t3 on t1.v1 = t3.v1 and t3.v1 = t1.v1
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t1.r = 2
ORDER BY t3.v3 DESC;

-- Should still use same indexes as above, only use t2.r IN condition for filtering.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: YB Batched Nested Loop -> Hash, Hash Join. Index t2_v3_uniq_idx is no longer used (now t2_pkey).
-- Output with yb_enable_cbo = on:
--                               QUERY PLAN
--    Sort
--      Sort Key: t3.v3 DESC
--      ->  Nested Loop Left Join
--            ->  Hash Join
--                  Hash Cond: (t2.v3 = t1.v3)
--                  ->  Index Scan using t2_pkey on t2
--                        Index Cond: (r = ANY ('{3,4,5}'::integer[]))
--                  ->  Hash
--                        ->  Index Scan using t1_pkey on t1
--                              Index Cond: ((h = 1) AND (r = 2))
--            ->  Index Scan using t3_v1_v2_idx on t3
--                  Index Cond: ((v1 = t1.v1) AND (v1 = t1.v1))
--   (12 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     FULL JOIN t2 on t1.v3 = t2.v3
     FULL JOIN t3 on t1.v1 = t3.v1 and t3.v1 = t1.v1
WHERE t1.h = 1 and t1.r = 2 and t2.r IN (3,4,5)
ORDER BY t3.v3 DESC;
RESET yb_enable_cbo;
SELECT *
FROM t1
     FULL JOIN t2 on t1.v3 = t2.v3
     FULL JOIN t3 on t1.v1 = t3.v1 and t3.v1 = t1.v1
WHERE t1.h = 1 and t1.r = 2 and t2.r IN (3,4,5)
ORDER BY t3.v3 DESC;

-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: YB Batched Nested Loop -> Hash, Hash Join. Index t2_v3_uniq_idx is no longer used (now t2_pkey).
-- Output with yb_enable_cbo = on:
--                                     QUERY PLAN
--    Sort
--      Sort Key: t3.v3 DESC
--      ->  Nested Loop Left Join
--            ->  Hash Join
--                  Hash Cond: (t2.v3 = t1.v3)
--                  ->  Index Scan using t2_pkey on t2
--                        Index Cond: (r = ANY ('{3,4,5}'::integer[]))
--                  ->  Hash
--                        ->  Index Scan using t1_pkey on t1
--                              Index Cond: ((yb_hash_code(h) = 4624) AND (r = 2))
--            ->  Index Scan using t3_v1_v2_idx on t3
--                  Index Cond: ((v1 = t1.v1) AND (v1 = t1.v1))
--   (12 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     FULL JOIN t2 on t1.v3 = t2.v3
     FULL JOIN t3 on t1.v1 = t3.v1 and t3.v1 = t1.v1
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t1.r = 2 and t2.r IN (3,4,5)
ORDER BY t3.v3 DESC;
RESET yb_enable_cbo;
SELECT *
FROM t1
     FULL JOIN t2 on t1.v3 = t2.v3
     FULL JOIN t3 on t1.v1 = t3.v1 and t3.v1 = t1.v1
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t1.r = 2 and t2.r IN (3,4,5)
ORDER BY t3.v3 DESC;

-- Should still use same indexes as above, but use the IN condition on v2 for t3.v1_v2_idx.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Sort, YB Batched Nested Loop -> Materialize, Nested Loop. Index t3_v1_v2_idx is no longer used (now t3_v3_uniq_idx).
-- Output with yb_enable_cbo = on:
--                           QUERY PLAN
--    Nested Loop
--      Join Filter: (t3.v1 = t1.v1)
--      ->  Index Scan Backward using t3_v3_uniq_idx on t3
--            Storage Filter: (v2 = ANY ('{3,4,5}'::integer[]))
--      ->  Materialize
--            ->  Nested Loop Left Join
--                  ->  Index Scan using t1_pkey on t1
--                        Index Cond: ((h = 1) AND (r = 2))
--                  ->  Index Scan using t2_v3_uniq_idx on t2
--                        Index Cond: (v3 = t1.v3)
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     FULL JOIN t2 on t1.v3 = t2.v3
     FULL JOIN t3 on t1.v1 = t3.v1 and t3.v1 = t1.v1
WHERE t1.h = 1 and t1.r = 2 and t3.v2 IN (3,4,5)
ORDER BY t3.v3 DESC;
RESET yb_enable_cbo;
SELECT *
FROM t1
     FULL JOIN t2 on t1.v3 = t2.v3
     FULL JOIN t3 on t1.v1 = t3.v1 and t3.v1 = t1.v1
WHERE t1.h = 1 and t1.r = 2 and t3.v2 IN (3,4,5)
ORDER BY t3.v3 DESC;

-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Merge Join, Sort, YB Batched Nested Loop -> Materialize, Nested Loop. Index t3_v1_v2_idx is no longer used (now t3_v3_uniq_idx).
-- Output with yb_enable_cbo = on:
--                                  QUERY PLAN
--    Nested Loop
--      Join Filter: (t3.v1 = t1.v1)
--      ->  Index Scan Backward using t3_v3_uniq_idx on t3
--            Storage Filter: (v2 = ANY ('{3,4,5}'::integer[]))
--      ->  Materialize
--            ->  Nested Loop Left Join
--                  ->  Index Scan using t1_pkey on t1
--                        Index Cond: ((yb_hash_code(h) = 4624) AND (r = 2))
--                  ->  Index Scan using t2_v3_uniq_idx on t2
--                        Index Cond: (v3 = t1.v3)
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     FULL JOIN t2 on t1.v3 = t2.v3
     FULL JOIN t3 on t1.v1 = t3.v1 and t3.v1 = t1.v1
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t1.r = 2 and t3.v2 IN (3,4,5)
ORDER BY t3.v3 DESC;
RESET yb_enable_cbo;
SELECT *
FROM t1
     FULL JOIN t2 on t1.v3 = t2.v3
     FULL JOIN t3 on t1.v1 = t3.v1 and t3.v1 = t1.v1
WHERE yb_hash_code(t1.h) = yb_hash_code(1) and t1.r = 2 and t3.v2 IN (3,4,5)
ORDER BY t3.v3 DESC;

-- Should use merge join for FULL, primary key on t3 and sort t1
EXPLAIN (COSTS OFF) SELECT *
FROM t1
     FULL JOIN t3 on t1.h = t3.h;

-- Should use merge join for FULL, primary key on both t3 and t4 and materialize the inner
EXPLAIN (COSTS OFF) SELECT *
FROM t4
     FULL JOIN t3 on t4.h = t3.h;

-- Clean up
DROP TABLE t1, t2, t3, t4 CASCADE;
