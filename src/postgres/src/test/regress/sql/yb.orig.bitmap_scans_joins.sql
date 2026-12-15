-- TODO(#29196): [plan-regression][coverage-loss] 14 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
--
-- Joins with YB Bitmap Scans (bitmap index scans + YB bitmap table scans)
--
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set P1 ':explain'
\set P2
\set explain 'EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)'

SET enable_bitmapscan = true;
SET yb_enable_bitmapscan = true;
SET yb_prefer_bnl = false;

CREATE TABLE joina (k INT, a INT, b INT, PRIMARY KEY (k ASC));
CREATE INDEX ON joina (a ASC);
CREATE INDEX ON joina (b ASC);

CREATE TABLE joinb (k INT, c INT, d INT, PRIMARY KEY (k ASC));
CREATE INDEX ON joinb (c ASC);
CREATE INDEX ON joinb (d ASC);

INSERT INTO joina SELECT i, i * 2, i * 3 FROM generate_series(1, 10) i;
INSERT INTO joinb SELECT i, i * 2, i * 3 FROM generate_series(1, 10) i;

--
-- Test Bitmap Scan as Outer Join table --
--

-- join PK to PK
\set Q1 '/*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joina) */'
\set Q2 '/*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joina) */'
\set query ':P :Q SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Materialize.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--                                           QUERY PLAN
--    Sort (actual rows=4.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  Nested Loop (actual rows=4.00 loops=1)
--            Join Filter: (joinb.k = joina.k)
--            Rows Removed by Join Filter: 30
--            ->  Index Scan using joinb_pkey on joinb (actual rows=10.00 loops=1)
--            ->  Materialize (actual rows=3.40 loops=10)
--                  ->  YB Bitmap Table Scan on joina (actual rows=4.00 loops=1)
--                        ->  BitmapOr (actual rows=4.00 loops=1)
--                              ->  Bitmap Index Scan on joina_a_idx (actual rows=4.00 loops=1)
--                                    Index Cond: (a < 10)
--                              ->  Bitmap Index Scan on joina_b_idx (actual rows=4.00 loops=1)
--                                    Index Cond: (b < 15)
--   (14 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--                                        QUERY PLAN
--    Sort (actual rows=4.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  YB Batched Nested Loop Join (actual rows=4.00 loops=1)
--            Join Filter: (joinb.k = joina.k)
--            ->  YB Bitmap Table Scan on joina (actual rows=4.00 loops=1)
--                  ->  BitmapOr (actual rows=4.00 loops=1)
--                        ->  Bitmap Index Scan on joina_a_idx (actual rows=4.00 loops=1)
--                              Index Cond: (a < 10)
--                        ->  Bitmap Index Scan on joina_b_idx (actual rows=4.00 loops=1)
--                              Index Cond: (b < 15)
--            ->  Index Scan using joinb_pkey on joinb (actual rows=4.00 loops=1)
--                  Index Cond: (k = ANY (ARRAY[joina.k, $1, $2, ..., $1023]))
--   (13 rows)
--   /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--    k | a | b  | k | c | d
--    1 | 2 |  3 | 1 | 2 |  3
--    2 | 4 |  6 | 2 | 4 |  6
--    3 | 6 |  9 | 3 | 6 |  9
--    4 | 8 | 12 | 4 | 8 | 12
--   (4 rows)
--   /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--   (output identical to previous)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- join index col to PK
\set query ':P :Q SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Materialize.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--                                        QUERY PLAN
--    Sort (actual rows=4.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  Nested Loop (actual rows=4.00 loops=1)
--            Join Filter: (joinb.k = joina.a)
--            Rows Removed by Join Filter: 16
--            ->  YB Bitmap Table Scan on joina (actual rows=4.00 loops=1)
--                  ->  BitmapOr (actual rows=4.00 loops=1)
--                        ->  Bitmap Index Scan on joina_a_idx (actual rows=4.00 loops=1)
--                              Index Cond: (a < 10)
--                        ->  Bitmap Index Scan on joina_b_idx (actual rows=4.00 loops=1)
--                              Index Cond: (b < 15)
--            ->  Materialize (actual rows=5.00 loops=4)
--                  ->  Index Scan using joinb_pkey on joinb (actual rows=8.00 loops=1)
--   (14 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--                                        QUERY PLAN
--    Sort (actual rows=4.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  YB Batched Nested Loop Join (actual rows=4.00 loops=1)
--            Join Filter: (joinb.k = joina.a)
--            ->  YB Bitmap Table Scan on joina (actual rows=4.00 loops=1)
--                  ->  BitmapOr (actual rows=4.00 loops=1)
--                        ->  Bitmap Index Scan on joina_a_idx (actual rows=4.00 loops=1)
--                              Index Cond: (a < 10)
--                        ->  Bitmap Index Scan on joina_b_idx (actual rows=4.00 loops=1)
--                              Index Cond: (b < 15)
--            ->  Index Scan using joinb_pkey on joinb (actual rows=4.00 loops=1)
--                  Index Cond: (k = ANY (ARRAY[joina.a, $1, $2, ..., $1023]))
--   (13 rows)
--   /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--    k | a | b  | k | c  | d
--    1 | 2 |  3 | 2 |  4 |  6
--    2 | 4 |  6 | 4 |  8 | 12
--    3 | 6 |  9 | 6 | 12 | 18
--    4 | 8 | 12 | 8 | 16 | 24
--   (4 rows)
--   /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--   (output identical to previous)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- join PK to index col
\set query ':P :Q SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Materialize.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--                                           QUERY PLAN
--    Sort (actual rows=2.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  Nested Loop (actual rows=2.00 loops=1)
--            Join Filter: (joinb.c = joina.k)
--            Rows Removed by Join Filter: 36
--            ->  Index Scan using joinb_c_idx on joinb (actual rows=10.00 loops=1)
--            ->  Materialize (actual rows=3.80 loops=10)
--                  ->  YB Bitmap Table Scan on joina (actual rows=4.00 loops=1)
--                        ->  BitmapOr (actual rows=4.00 loops=1)
--                              ->  Bitmap Index Scan on joina_a_idx (actual rows=4.00 loops=1)
--                                    Index Cond: (a < 10)
--                              ->  Bitmap Index Scan on joina_b_idx (actual rows=4.00 loops=1)
--                                    Index Cond: (b < 15)
--   (14 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--                                        QUERY PLAN
--    Sort (actual rows=2.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  YB Batched Nested Loop Join (actual rows=2.00 loops=1)
--            Join Filter: (joinb.c = joina.k)
--            ->  YB Bitmap Table Scan on joina (actual rows=4.00 loops=1)
--                  ->  BitmapOr (actual rows=4.00 loops=1)
--                        ->  Bitmap Index Scan on joina_a_idx (actual rows=4.00 loops=1)
--                              Index Cond: (a < 10)
--                        ->  Bitmap Index Scan on joina_b_idx (actual rows=4.00 loops=1)
--                              Index Cond: (b < 15)
--            ->  Index Scan using joinb_c_idx on joinb (actual rows=2.00 loops=1)
--                  Index Cond: (c = ANY (ARRAY[joina.k, $1, $2, ..., $1023]))
--   (13 rows)
--   /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--    k | a | b  | k | c | d
--    2 | 4 |  6 | 1 | 2 | 3
--    4 | 8 | 12 | 2 | 4 | 6
--   (2 rows)
--   /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--   (output identical to previous)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- join index col to index col
\set query ':P :Q SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Sort -> Materialize.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--                                        QUERY PLAN
--    Nested Loop (actual rows=4.00 loops=1)
--      Join Filter: (joinb.c = joina.a)
--      Rows Removed by Join Filter: 36
--      ->  Index Scan using joinb_c_idx on joinb (actual rows=10.00 loops=1)
--      ->  Materialize (actual rows=4.00 loops=10)
--            ->  YB Bitmap Table Scan on joina (actual rows=4.00 loops=1)
--                  ->  BitmapOr (actual rows=4.00 loops=1)
--                        ->  Bitmap Index Scan on joina_a_idx (actual rows=4.00 loops=1)
--                              Index Cond: (a < 10)
--                        ->  Bitmap Index Scan on joina_b_idx (actual rows=4.00 loops=1)
--                              Index Cond: (b < 15)
--   (11 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--                                        QUERY PLAN
--    Sort (actual rows=4.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  YB Batched Nested Loop Join (actual rows=4.00 loops=1)
--            Join Filter: (joinb.c = joina.a)
--            ->  YB Bitmap Table Scan on joina (actual rows=4.00 loops=1)
--                  ->  BitmapOr (actual rows=4.00 loops=1)
--                        ->  Bitmap Index Scan on joina_a_idx (actual rows=4.00 loops=1)
--                              Index Cond: (a < 10)
--                        ->  Bitmap Index Scan on joina_b_idx (actual rows=4.00 loops=1)
--                              Index Cond: (b < 15)
--            ->  Index Scan using joinb_c_idx on joinb (actual rows=4.00 loops=1)
--                  Index Cond: (c = ANY (ARRAY[joina.a, $1, $2, ..., $1023]))
--   (13 rows)
--   /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--    k | a | b  | k | c | d
--    1 | 2 |  3 | 1 | 2 |  3
--    2 | 4 |  6 | 2 | 4 |  6
--    3 | 6 |  9 | 3 | 6 |  9
--    4 | 8 | 12 | 4 | 8 | 12
--   (4 rows)
--   /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joina) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 ORDER BY joina.a;
--   (output identical to previous)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

--
-- Test Bitmap Scan as Inner Join table --
--

-- join PK to PK
\set Q1 '/*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joinb) */'
\set Q2 '/*+ MergeJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */'
\set Q3 '/*+ HashJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */'
\set Q4 '/*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joinb) */'
\set query ':P :Q SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Bitmap Index Scan, Nested Loop, Seq Scan, YB Bitmap Table Scan -> Index Scan, Sort, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((joina joinb)) NestLoop(joina joinb) IndexScan(joina joina_a_idx) BitmapScan(joinb) */ | /*+ Leading((joina joinb)) MergeJoin(joina joinb) IndexScan(joina joina_pkey) IndexScan(joinb joinb_pkey) */ | /*+ Leading((joina joinb)) HashJoin(joina joinb) SeqScan(joina) SeqScan(joinb) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                        QUERY PLAN
--    Nested Loop (actual rows=4.00 loops=1)
--      ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--      ->  YB Bitmap Table Scan on joinb (actual rows=0.40 loops=10)
--            Storage Recheck Cond: (k = joina.k)
--            Storage Filter: ((joina.a < 10) OR (joina.b < 15) OR (c < 10) OR (d < 15))
--            ->  Bitmap Index Scan on joinb_pkey (actual rows=1.00 loops=10)
--                  Index Cond: (k = joina.k)
--   (7 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ MergeJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                            QUERY PLAN
--    Sort (actual rows=4.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  Merge Join (actual rows=4.00 loops=1)
--            Merge Cond: (joina.k = joinb.k)
--            Join Filter: ((joina.a < 10) OR (joina.b < 15) OR (joinb.c < 10) OR (joinb.d < 15))
--            Rows Removed by Join Filter: 6
--            ->  Index Scan using joina_pkey on joina (actual rows=10.00 loops=1)
--            ->  Materialize (actual rows=10.00 loops=1)
--                  ->  Index Scan using joinb_pkey on joinb (actual rows=10.00 loops=1)
--                        Disabled: true
--   (11 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ HashJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                            QUERY PLAN
--    Sort (actual rows=4.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  Hash Join (actual rows=4.00 loops=1)
--            Hash Cond: (joina.k = joinb.k)
--            Join Filter: ((joina.a < 10) OR (joina.b < 15) OR (joinb.c < 10) OR (joinb.d < 15))
--            Rows Removed by Join Filter: 6
--            ->  Index Scan using joina_pkey on joina (actual rows=10.00 loops=1)
--            ->  Hash (actual rows=10.00 loops=1)
--                  Buckets: 1024 (originally 1024)  Original Batches: 1
--                  ->  Index Scan using joinb_pkey on joinb (actual rows=10.00 loops=1)
--                        Disabled: true
--   (12 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                                      QUERY PLAN
--    YB Batched Nested Loop Join (actual rows=4.00 loops=1)
--      Join Filter: ((joinb.k = joina.k) AND ((joina.a < 10) OR (joina.b < 15) OR (joinb.c < 10) OR (joinb.d < 15)))
--      Rows Removed by Join Filter: 6
--      Sort Keys: joina.a
--      ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--      ->  Index Scan using joinb_pkey on joinb (actual rows=10.00 loops=1)
--            Disabled: true
--            Index Cond: (k = ANY (ARRAY[joina.k, $1, $2, ..., $1023]))
--   (8 rows)
--   /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--    k | a | b  | k | c | d
--    1 | 2 |  3 | 1 | 2 |  3
--    2 | 4 |  6 | 2 | 4 |  6
--    3 | 6 |  9 | 3 | 6 |  9
--    4 | 8 | 12 | 4 | 8 | 12
--   (4 rows)
--   /*+ MergeJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--   (output identical to previous)
--   /*+ HashJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--   ... (3 more lines)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- join index col to PK
\set query ':P :Q SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Bitmap Index Scan, Nested Loop, Seq Scan, YB Bitmap Table Scan -> Index Scan, Sort, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((joina joinb)) NestLoop(joina joinb) IndexScan(joina joina_a_idx) BitmapScan(joinb) */ | /*+ Leading((joina joinb)) MergeJoin(joina joinb) IndexScan(joina joina_a_idx) IndexScan(joinb joinb_pkey) */ | /*+ Leading((joina joinb)) HashJoin(joina joinb) SeqScan(joina) SeqScan(joinb) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                        QUERY PLAN
--    Nested Loop (actual rows=4.00 loops=1)
--      ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--      ->  YB Bitmap Table Scan on joinb (actual rows=0.40 loops=10)
--            Storage Recheck Cond: (k = joina.a)
--            Storage Filter: ((joina.a < 10) OR (joina.b < 15) OR (c < 10) OR (d < 15))
--            ->  Bitmap Index Scan on joinb_pkey (actual rows=0.50 loops=10)
--                  Index Cond: (k = joina.a)
--   (7 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ MergeJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                         QUERY PLAN
--    Merge Join (actual rows=4.00 loops=1)
--      Merge Cond: (joina.a = joinb.k)
--      Join Filter: ((joina.a < 10) OR (joina.b < 15) OR (joinb.c < 10) OR (joinb.d < 15))
--      Rows Removed by Join Filter: 1
--      ->  Index Scan using joina_a_idx on joina (actual rows=6.00 loops=1)
--      ->  Materialize (actual rows=10.00 loops=1)
--            ->  Index Scan using joinb_pkey on joinb (actual rows=10.00 loops=1)
--                  Disabled: true
--   (8 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ HashJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                            QUERY PLAN
--    Sort (actual rows=4.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  Hash Join (actual rows=4.00 loops=1)
--            Hash Cond: (joina.a = joinb.k)
--            Join Filter: ((joina.a < 10) OR (joina.b < 15) OR (joinb.c < 10) OR (joinb.d < 15))
--            Rows Removed by Join Filter: 1
--            ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--            ->  Hash (actual rows=10.00 loops=1)
--                  Buckets: 1024 (originally 1024)  Original Batches: 1
--                  ->  Index Scan using joinb_pkey on joinb (actual rows=10.00 loops=1)
--                        Disabled: true
--   (12 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                                      QUERY PLAN
--    YB Batched Nested Loop Join (actual rows=4.00 loops=1)
--      Join Filter: ((joinb.k = joina.a) AND ((joina.a < 10) OR (joina.b < 15) OR (joinb.c < 10) OR (joinb.d < 15)))
--      Rows Removed by Join Filter: 1
--      Sort Keys: joina.a
--      ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--      ->  Index Scan using joinb_pkey on joinb (actual rows=5.00 loops=1)
--            Disabled: true
--            Index Cond: (k = ANY (ARRAY[joina.a, $1, $2, ..., $1023]))
--   (8 rows)
--   /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--    k | a | b  | k | c  | d
--    1 | 2 |  3 | 2 |  4 |  6
--    2 | 4 |  6 | 4 |  8 | 12
--    3 | 6 |  9 | 6 | 12 | 18
--    4 | 8 | 12 | 8 | 16 | 24
--   (4 rows)
--   /*+ MergeJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--   (output identical to previous)
--   /*+ HashJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--   (output identical to previous)
--   /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.k WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--   (output identical to previous)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- join PK to index col
\set query ':P :Q SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Bitmap Index Scan, Nested Loop, Seq Scan, YB Bitmap Table Scan -> Index Scan, Sort, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((joina joinb)) NestLoop(joina joinb) IndexScan(joina joina_a_idx) BitmapScan(joinb) */ | /*+ Leading((joina joinb)) MergeJoin(joina joinb) IndexScan(joina joina_pkey) IndexScan(joinb joinb_c_idx) */ | /*+ Leading((joinb joina)) HashJoin(joinb joina) SeqScan(joinb) SeqScan(joina) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                        QUERY PLAN
--    Nested Loop (actual rows=4.00 loops=1)
--      ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--      ->  YB Bitmap Table Scan on joinb (actual rows=0.40 loops=10)
--            Storage Recheck Cond: (c = joina.k)
--            Storage Filter: ((joina.a < 10) OR (joina.b < 15) OR (c < 10) OR (d < 15))
--            ->  Bitmap Index Scan on joinb_c_idx (actual rows=0.50 loops=10)
--                  Index Cond: (c = joina.k)
--   (7 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ MergeJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                            QUERY PLAN
--    Sort (actual rows=4.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  Merge Join (actual rows=4.00 loops=1)
--            Merge Cond: (joina.k = joinb.c)
--            Join Filter: ((joina.a < 10) OR (joina.b < 15) OR (joinb.c < 10) OR (joinb.d < 15))
--            Rows Removed by Join Filter: 1
--            ->  Index Scan using joina_pkey on joina (actual rows=10.00 loops=1)
--            ->  Materialize (actual rows=6.00 loops=1)
--                  ->  Index Scan using joinb_c_idx on joinb (actual rows=6.00 loops=1)
--                        Disabled: true
--   (11 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ HashJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                            QUERY PLAN
--    Sort (actual rows=4.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  Hash Join (actual rows=4.00 loops=1)
--            Hash Cond: (joinb.c = joina.k)
--            Join Filter: ((joina.a < 10) OR (joina.b < 15) OR (joinb.c < 10) OR (joinb.d < 15))
--            Rows Removed by Join Filter: 1
--            ->  Index Scan using joinb_c_idx on joinb (actual rows=10.00 loops=1)
--                  Disabled: true
--            ->  Hash (actual rows=10.00 loops=1)
--                  Buckets: 1024 (originally 1024)  Original Batches: 1
--                  ->  Index Scan using joina_pkey on joina (actual rows=10.00 loops=1)
--   (12 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                                      QUERY PLAN
--    YB Batched Nested Loop Join (actual rows=4.00 loops=1)
--      Join Filter: ((joinb.c = joina.k) AND ((joina.a < 10) OR (joina.b < 15) OR (joinb.c < 10) OR (joinb.d < 15)))
--      Rows Removed by Join Filter: 1
--      Sort Keys: joina.a
--      ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--      ->  Index Scan using joinb_c_idx on joinb (actual rows=5.00 loops=1)
--            Disabled: true
--            Index Cond: (c = ANY (ARRAY[joina.k, $1, $2, ..., $1023]))
--   (8 rows)
--   /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--    k | a  | b  | k | c | d
--    2 |  4 |  6 | 1 | 2 |  3
--    4 |  8 | 12 | 2 | 4 |  6
--    6 | 12 | 18 | 3 | 6 |  9
--    8 | 16 | 24 | 4 | 8 | 12
--   (4 rows)
--   /*+ MergeJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--   (output identical to previous)
--   /*+ HashJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.k = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--   ... (3 more lines)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- join index col to index col
\set query ':P :Q SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Bitmap Index Scan, Nested Loop, Seq Scan, YB Bitmap Table Scan -> Index Scan, Sort, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((joina joinb)) NestLoop(joina joinb) IndexScan(joina joina_a_idx) BitmapScan(joinb) */ | /*+ Leading((joina joinb)) MergeJoin(joina joinb) IndexScan(joina joina_a_idx) IndexScan(joinb joinb_c_idx) */ | /*+ Leading((joina joinb)) HashJoin(joina joinb) SeqScan(joina) SeqScan(joinb) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                        QUERY PLAN
--    Nested Loop (actual rows=4.00 loops=1)
--      ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--      ->  YB Bitmap Table Scan on joinb (actual rows=0.40 loops=10)
--            Storage Recheck Cond: (c = joina.a)
--            Storage Filter: ((joina.a < 10) OR (joina.b < 15) OR (c < 10) OR (d < 15))
--            ->  Bitmap Index Scan on joinb_c_idx (actual rows=1.00 loops=10)
--                  Index Cond: (c = joina.a)
--   (7 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ MergeJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                         QUERY PLAN
--    Merge Join (actual rows=4.00 loops=1)
--      Merge Cond: (joina.a = joinb.c)
--      Join Filter: ((joina.a < 10) OR (joina.b < 15) OR (joinb.c < 10) OR (joinb.d < 15))
--      Rows Removed by Join Filter: 6
--      ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--      ->  Materialize (actual rows=10.00 loops=1)
--            ->  Index Scan using joinb_c_idx on joinb (actual rows=10.00 loops=1)
--                  Disabled: true
--   (8 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ HashJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                            QUERY PLAN
--    Sort (actual rows=4.00 loops=1)
--      Sort Key: joina.a
--      Sort Method: quicksort
--      ->  Hash Join (actual rows=4.00 loops=1)
--            Hash Cond: (joina.a = joinb.c)
--            Join Filter: ((joina.a < 10) OR (joina.b < 15) OR (joinb.c < 10) OR (joinb.d < 15))
--            Rows Removed by Join Filter: 6
--            ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--            ->  Hash (actual rows=10.00 loops=1)
--                  Buckets: 1024 (originally 1024)  Original Batches: 1
--                  ->  Index Scan using joinb_c_idx on joinb (actual rows=10.00 loops=1)
--                        Disabled: true
--   (12 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--                                                      QUERY PLAN
--    YB Batched Nested Loop Join (actual rows=4.00 loops=1)
--      Join Filter: ((joinb.c = joina.a) AND ((joina.a < 10) OR (joina.b < 15) OR (joinb.c < 10) OR (joinb.d < 15)))
--      Rows Removed by Join Filter: 6
--      Sort Keys: joina.a
--      ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--      ->  Index Scan using joinb_c_idx on joinb (actual rows=10.00 loops=1)
--            Disabled: true
--            Index Cond: (c = ANY (ARRAY[joina.a, $1, $2, ..., $1023]))
--   (8 rows)
--   /*+ NestLoop(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--    k | a | b  | k | c | d
--    1 | 2 |  3 | 1 | 2 |  3
--    2 | 4 |  6 | 2 | 4 |  6
--    3 | 6 |  9 | 3 | 6 |  9
--    4 | 8 | 12 | 4 | 8 | 12
--   (4 rows)
--   /*+ MergeJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--   (output identical to previous)
--   /*+ HashJoin(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--   (output identical to previous)
--   /*+ YbBatchedNL(joina joinb) Leading(joina joinb) BitmapScan(joinb) */ SELECT * FROM joina JOIN joinb ON joina.a = joinb.c WHERE joina.a < 10 OR joina.b < 15 OR joinb.c < 10 OR joinb.d < 15 ORDER BY joina.a;
--   (output identical to previous)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\unset Q3
\unset Q4

--
-- Test joins where one of the paths is never executed
--
\set Q1 '/*+ BitmapScan(joinb) */'
SELECT $$
:P :Q1
SELECT joina.a,
       (SELECT joinb.c FROM joinb WHERE (joina.k = joinb.k OR joinb.d = 1)
                                    AND joina.b = -1) -- unsatisfiable
  FROM joina ORDER BY joina.a;
$$ AS query \gset
\i :run_query

--
-- test joins with a function scan
--
-- insert entries into pg_yb_tablegroup and analyze so the planner does not
-- think the table is empty.
CREATE TABLEGROUP tg1;
CREATE TABLEGROUP tg2;
ANALYZE pg_yb_tablegroup;

\set Q1 '/*+ BitmapScan(gr) */'
SELECT $$
:P :Q1
   SELECT grpname, is_colocated
     FROM pg_catalog.yb_table_properties(16384) p
LEFT JOIN pg_catalog.pg_yb_tablegroup gr
       ON gr.oid = p.tablegroup_oid;
$$ AS query \gset
\i :run_query

DROP TABLEGROUP tg1;
DROP TABLEGROUP tg2;

--
-- test where a join filter should be required
--
CREATE TABLE test_join_filter(a INT, b INT, v VARCHAR);
CREATE INDEX ON test_join_filter (a ASC);
CREATE INDEX ON test_join_filter (b ASC);
CREATE INDEX ON test_join_filter (v ASC);
INSERT INTO test_join_filter VALUES (1, 4, 'v'), (2, 62, 'v'), (3, 7, 'c'), (4, 1, NULL), (5, 0, 'x'),
                                    (6, 7, 'i'), (7, 7, 'e'), (8, 1, 'p'), (9, 7, 's'), (10, 1, 'j'),
                                    (11, 5, 'z'), (12, 2, 'c'), (13, 0, 'a'), (14, 1, 'q'), (15, 8, 'y'),
                                    (16, 1, NULL), (17, 1, 'r'), (18, 9, 'v'), (19, 1, NULL), (20, 5, 'r');

-- we need a join filter here because the final scan does not contain all quals
\set Q1 '/*+ BitmapScan(table2) SeqScan(table1) Leading(((table3 table2) table1)) */'
-- we don't need a join filter here because the final scan does satisfy all quals (because its a bitmap scan)
\set Q2 '/*+ BitmapScan(table1) Leading(((table3 table2) table1)) */'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Bitmap Index Scan, Materialize, Seq Scan. Index test_join_filter_a_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading(((table3 table2) table1)) NestLoop(table3 table2) NestLoop(table3 table2 table1) SeqScan(table3) BitmapScan(table2) SeqScan(table1) */ | /*+ Leading(((table3 table2) table1)) NestLoop(table3 table2) NestLoop(table3 table2 table1) SeqScan(table3) IndexScan(table2 test_join_filter_a_idx) BitmapScan(table1) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ BitmapScan(table2) SeqScan(table1) Leading(((table3 table2) table1)) */
--       SELECT table1.v, table1.b
--         FROM test_join_filter AS table1
--   INNER JOIN (( test_join_filter AS table2 INNER JOIN test_join_filter AS table3 ON (( table3.v = table2.v ) OR ( table3.b = table2.a ) ) ) )
--           ON (( table3.a >= table2.a ) AND (table3.a <> table2.b ) )
--        WHERE ( table1.v = 'g' AND table1.v = 's' ) OR table1.a <= table2.b;
--                                                      QUERY PLAN
--    Nested Loop (actual rows=173.00 loops=1)
--      Join Filter: ((((table1.v)::text = 'g'::text) AND ((table1.v)::text = 's'::text)) OR (table1.a <= table2.b))
--      Rows Removed by Join Filter: 487
--      ->  Nested Loop (actual rows=33.00 loops=1)
--            ->  Seq Scan on test_join_filter table3 (actual rows=20.00 loops=1)
--            ->  YB Bitmap Table Scan on test_join_filter table2 (actual rows=1.65 loops=20)
--                  Storage Recheck Cond: (((v)::text = (table3.v)::text) OR ((a = table3.b) AND (table3.a >= a)))
--                  Storage Filter: ((table3.a >= a) AND (table3.a <> b))
--                  ->  BitmapOr (actual rows=2.00 loops=20)
--                        ->  Bitmap Index Scan on test_join_filter_v_idx (actual rows=1.35 loops=20)
--                              Index Cond: ((v)::text = (table3.v)::text)
--                        ->  Bitmap Index Scan on test_join_filter_a_idx (actual rows=0.70 loops=20)
--                              Index Cond: (a = table3.b)
--                              Storage Index Filter: (table3.a >= a)
--      ->  Materialize (actual rows=20.00 loops=33)
--            ->  Seq Scan on test_join_filter table1 (actual rows=20.00 loops=1)
--   (16 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ BitmapScan(table1) Leading(((table3 table2) table1)) */
--       SELECT table1.v, table1.b
--         FROM test_join_filter AS table1
--   INNER JOIN (( test_join_filter AS table2 INNER JOIN test_join_filter AS table3 ON (( table3.v = table2.v ) OR ( table3.b = table2.a ) ) ) )
--           ON (( table3.a >= table2.a ) AND (table3.a <> table2.b ) )
--        WHERE ( table1.v = 'g' AND table1.v = 's' ) OR table1.a <= table2.b;
--                                                                     QUERY PLAN
--    Nested Loop (actual rows=173.00 loops=1)
--      ->  Nested Loop (actual rows=33.00 loops=1)
--            Join Filter: ((table3.a >= table2.a) AND (table3.a <> table2.b) AND (((table3.v)::text = (table2.v)::text) OR (table3.b = table2.a)))
--            Rows Removed by Join Filter: 367
--            ->  Seq Scan on test_join_filter table3 (actual rows=20.00 loops=1)
--            ->  Materialize (actual rows=20.00 loops=20)
--                  ->  Seq Scan on test_join_filter table2 (actual rows=20.00 loops=1)
--      ->  YB Bitmap Table Scan on test_join_filter table1 (actual rows=5.24 loops=33)
--            Storage Recheck Cond: ((((v)::text = 'g'::text) AND ((v)::text = 's'::text)) OR (a <= table2.b))
--            ->  BitmapOr (actual rows=5.24 loops=33)
--                  ->  Bitmap Index Scan on test_join_filter_v_idx (actual rows=0.00 loops=33)
--                        Index Cond: (((v)::text = 'g'::text) AND ((v)::text = 's'::text))
--                  ->  Bitmap Index Scan on test_join_filter_a_idx (actual rows=5.24 loops=33)
--                        Index Cond: (a <= table2.b)
--   (14 rows)
SET yb_enable_cbo = legacy_mode;
SELECT $$
:explain :Q
    SELECT table1.v, table1.b
      FROM test_join_filter AS table1
INNER JOIN (( test_join_filter AS table2 INNER JOIN test_join_filter AS table3 ON (( table3.v = table2.v ) OR ( table3.b = table2.a ) ) ) )
        ON (( table3.a >= table2.a ) AND (table3.a <> table2.b ) )
     WHERE ( table1.v = 'g' AND table1.v = 's' ) OR table1.a <= table2.b;
$$ AS query \gset
\i :run_query
RESET yb_enable_cbo;

--
-- Rescans where we don't need the actual rows
-- This test is based off #21526 identified by the random query generator.
-- To speed up the test, don't bother creating new tables.
--
\set Q1 '/*+ BitmapScan(joina) */'
\set Q2 '/*+ Set(enable_bitmapscan false) */'
\set query ':P :Q SELECT * FROM joinb  WHERE EXISTS (SELECT FROM joina WHERE joina.a >= joinb.d) OR joinb.c = 1 ORDER BY joinb.k;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan, Sort -> Index Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(joinb) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ BitmapScan(joina) */ SELECT * FROM joinb  WHERE EXISTS (SELECT FROM joina WHERE joina.a >= joinb.d) OR joinb.c = 1 ORDER BY joinb.k;
--                                    QUERY PLAN
--    Index Scan using joinb_pkey on joinb (actual rows=6.00 loops=1)
--      Filter: (EXISTS(SubPlan exists_1) OR (c = 1))
--      Rows Removed by Filter: 4
--      SubPlan exists_1
--        ->  YB Bitmap Table Scan on joina (actual rows=0.60 loops=10)
--              Storage Recheck Cond: (a >= joinb.d)
--              ->  Bitmap Index Scan on joina_a_idx (actual rows=3.30 loops=10)
--                    Index Cond: (a >= joinb.d)
--   (8 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ Set(enable_bitmapscan false) */ SELECT * FROM joinb  WHERE EXISTS (SELECT FROM joina WHERE joina.a >= joinb.d) OR joinb.c = 1 ORDER BY joinb.k;
--                                      QUERY PLAN
--    Index Scan using joinb_pkey on joinb (actual rows=6.00 loops=1)
--      Filter: (EXISTS(SubPlan exists_1) OR (c = 1))
--      Rows Removed by Filter: 4
--      SubPlan exists_1
--        ->  Index Only Scan using joina_a_idx on joina (actual rows=0.60 loops=10)
--              Index Cond: (a >= joinb.d)
--              Heap Fetches: 0
--   (7 rows)
--   /*+ BitmapScan(joina) */ SELECT * FROM joinb  WHERE EXISTS (SELECT FROM joina WHERE joina.a >= joinb.d) OR joinb.c = 1 ORDER BY joinb.k;
--    k | c  | d
--    1 |  2 |  3
--    2 |  4 |  6
--    3 |  6 |  9
--    4 |  8 | 12
--    5 | 10 | 15
--    6 | 12 | 18
--   (6 rows)
--   /*+ Set(enable_bitmapscan false) */ SELECT * FROM joinb  WHERE EXISTS (SELECT FROM joina WHERE joina.a >= joinb.d) OR joinb.c = 1 ORDER BY joinb.k;
--   (output identical to previous)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

--
-- GHI #26210
-- Test that BitmapIndexScan's StorageFilter is properly set upon rescan
--
\set explain 'EXPLAIN (COSTS OFF)'
\set Q1 '/*+ BitmapScan(b) */'
\set query ':P :Q1 SELECT b.* FROM (VALUES (2,2), (12,12), (4,4), (16,16), (6,6), (20,20), (8,8)) v(c1, c2) JOIN joinb b ON v.c1 = b.c WHERE b.c + 5 > v.c2;'
\i :run_query
\set explain 'EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)'

--
-- BitmapAnd tests
-- This is issue #21495 identified by the random query generator.
--
CREATE TABLE bb (
    pk serial,
    col_int_nokey integer,
    col_int_key integer,
    col_date_key date,
    col_date_nokey date,
    col_time_key time without time zone,
    col_time_nokey time without time zone,
    col_datetime_key timestamp without time zone,
    col_datetime_nokey timestamp without time zone,
    col_varchar_key character varying(1),
    col_varchar_nokey character varying(1),
    CONSTRAINT bb_pkey PRIMARY KEY(pk ASC)
);

CREATE INDEX bb_int_key ON bb USING lsm (col_int_key ASC);

CREATE TABLE c (
    pk serial,
    col_int_nokey integer,
    col_int_key integer,
    col_date_key date,
    col_date_nokey date,
    col_time_key time without time zone,
    col_time_nokey time without time zone,
    col_datetime_key timestamp without time zone,
    col_datetime_nokey timestamp without time zone,
    col_varchar_key character varying(1),
    col_varchar_nokey character varying(1),
    CONSTRAINT c_pkey PRIMARY KEY(pk ASC)
);

CREATE INDEX c_int_key ON c USING lsm (col_int_key ASC);
CREATE INDEX c_varchar_key ON c USING lsm (col_varchar_key ASC, col_int_key ASC);

COPY bb (pk, col_int_nokey, col_int_key, col_date_key, col_date_nokey, col_time_key, col_time_nokey, col_datetime_key, col_datetime_nokey, col_varchar_key, col_varchar_nokey) FROM stdin;
10	7	8	2004-10-02	2004-10-02	04:07:22.028954	04:07:22.028954	2032-10-08 00:00:00	2032-10-08 00:00:00	g	g
\.

COPY c (pk, col_int_nokey, col_int_key, col_date_key, col_date_nokey, col_time_key, col_time_nokey, col_datetime_key, col_datetime_nokey, col_varchar_key, col_varchar_nokey) FROM stdin;
1	2	4	1984-12-05	1984-12-05	22:34:09.023306	22:34:09.023306	1900-01-01 00:00:00	1900-01-01 00:00:00	v	v
2	150	62	2021-03-27	2021-03-27	14:26:02.007788	14:26:02.007788	1979-01-03 10:33:32.027981	1979-01-03 10:33:32.027981	v	v
3	\N	7	2025-04-09	2025-04-09	14:03:03.042673	14:03:03.042673	2027-11-28 00:50:27.051028	2027-11-28 00:50:27.051028	c	c
4	2	1	1972-05-13	1972-05-13	01:46:09.016386	01:46:09.016386	2003-10-09 19:53:04.008332	2003-10-09 19:53:04.008332	\N	\N
5	5	0	1992-05-06	1992-05-06	16:21:18.052408	16:21:18.052408	2027-11-08 21:02:12.009395	2027-11-08 21:02:12.009395	x	x
6	3	7	1977-03-03	1977-03-03	18:56:33.027423	18:56:33.027423	1974-04-01 00:00:00	1974-04-01 00:00:00	i	i
7	1	7	1973-12-28	1973-12-28	\N	\N	1900-01-01 00:00:00	1900-01-01 00:00:00	e	e
8	4	1	2035-10-20	2035-10-20	09:29:08.048031	09:29:08.048031	1973-07-12 00:00:00	1973-07-12 00:00:00	p	p
9	\N	7	2004-04-09	2004-04-09	19:11:10.040728	19:11:10.040728	2006-04-04 01:21:01.040391	2006-04-04 01:21:01.040391	s	s
10	2	1	2021-12-25	2021-12-25	11:57:26.013363	11:57:26.013363	1900-01-01 00:00:00	1900-01-01 00:00:00	j	j
11	6	5	1900-01-01	1900-01-01	00:39:46.041355	00:39:46.041355	1984-03-05 03:41:18.061978	1984-03-05 03:41:18.061978	z	z
12	6	2	\N	\N	03:28:15.007081	03:28:15.007081	1989-08-03 11:33:04.049998	1989-08-03 11:33:04.049998	c	c
13	8	0	1900-01-01	1900-01-01	06:44:18.007092	06:44:18.007092	2010-04-28 21:44:45.050791	2010-04-28 21:44:45.050791	a	a
14	2	1	2027-01-16	2027-01-16	14:36:39.062494	14:36:39.062494	1972-04-06 00:00:00	1972-04-06 00:00:00	q	q
15	6	8	1900-01-01	1900-01-01	18:42:45.053707	18:42:45.053707	2017-04-18 00:00:00	2017-04-18 00:00:00	y	y
16	8	1	2012-11-23	2012-11-23	02:57:29.012755	02:57:29.012755	2009-12-18 19:39:55.005399	2009-12-18 19:39:55.005399	\N	\N
17	3	1	2005-11-04	2005-11-04	16:46:13.01546	16:46:13.01546	2011-08-01 12:19:39.028493	2011-08-01 12:19:39.028493	r	r
18	3	9	1994-03-12	1994-03-12	19:39:02.040624	19:39:02.040624	1995-09-25 21:29:06.004058	1995-09-25 21:29:06.004058	v	v
19	9	1	2013-06-22	2013-06-22	\N	\N	2010-09-20 09:11:48.065041	2010-09-20 09:11:48.065041	\N	\N
20	6	5	1995-10-10	1995-10-10	20:58:33.049572	20:58:33.049572	2020-03-27 09:32:04.056959	2020-03-27 09:32:04.056959	r	r
\.

\set Q1 '/*+ BitmapScan(subquery1_t1) */'
\set Q2 '/*+ Set(enable_bitmapscan false) */'
\set query ':P :Q SELECT table1.pk AS pk FROM ( ( SELECT SUBQUERY1_t1 .* FROM ( C AS SUBQUERY1_t1 INNER JOIN BB ON ( BB.col_int_key = SUBQUERY1_t1.pk ) ) ) AS table1 JOIN ( SELECT * FROM C ) AS table2 ON ( table2.col_varchar_key = table1.col_varchar_key ) ) WHERE table1.col_int_key IN ( SELECT col_int_nokey FROM C AS C WHERE C.col_varchar_key != table2.col_varchar_key AND C.col_varchar_nokey >= table2.col_varchar_nokey ) AND table1.pk = table2 .col_int_key OR table1.col_int_key = table2.col_int_key;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Bitmap Index Scan, Seq Scan, YB Batched Nested Loop -> Index Scan, Materialize, Nested Loop, Sort.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ BitmapScan(subquery1_t1) */ SELECT table1.pk AS pk FROM ( ( SELECT SUBQUERY1_t1 .* FROM ( C AS SUBQUERY1_t1 INNER JOIN BB ON ( BB.col_int_key = SUBQUERY1_t1.pk ) ) ) AS table1 JOIN ( SELECT * FROM C ) AS table2 ON ( table2.col_varchar_key = table1.col_varchar_key ) ) WHERE table1.col_int_key IN ( SELECT col_int_nokey FROM C AS C WHERE C.col_varchar_key != table2.col_varchar_key AND C.col_varchar_nokey >= table2.col_varchar_nokey ) AND table1.pk = table2 .col_int_key OR table1.col_int_key = table2.col_int_key;
--                                                                                  QUERY PLAN
--    Nested Loop (actual rows=1.00 loops=1)
--      Join Filter: (bb.col_int_key = subquery1_t1.pk)
--      Rows Removed by Join Filter: 16
--      ->  Index Only Scan using bb_int_key on bb (actual rows=1.00 loops=1)
--            Heap Fetches: 0
--      ->  Materialize (actual rows=17.00 loops=1)
--            ->  Nested Loop (actual rows=17.00 loops=1)
--                  ->  Index Scan using c_varchar_key on c c_1 (actual rows=20.00 loops=1)
--                  ->  YB Bitmap Table Scan on c subquery1_t1 (actual rows=0.85 loops=20)
--                        Storage Recheck Cond: ((col_varchar_key)::text = (c_1.col_varchar_key)::text)
--                        Filter: (((ANY (col_int_key = (SubPlan any_1).col1)) AND (pk = c_1.col_int_key)) OR (col_int_key = c_1.col_int_key))
--                        Rows Removed by Filter: 0
--                        ->  Bitmap Index Scan on c_varchar_key (actual rows=1.35 loops=20)
--                              Index Cond: ((col_varchar_key)::text = (c_1.col_varchar_key)::text)
--                        SubPlan any_1
--                          ->  Seq Scan on c (actual rows=5.81 loops=27)
--                                Storage Filter: (((col_varchar_key)::text <> (c_1.col_varchar_key)::text) AND ((col_varchar_nokey)::text >= (c_1.col_varchar_nokey)::text))
--   (17 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ Set(enable_bitmapscan false) */ SELECT table1.pk AS pk FROM ( ( SELECT SUBQUERY1_t1 .* FROM ( C AS SUBQUERY1_t1 INNER JOIN BB ON ( BB.col_int_key = SUBQUERY1_t1.pk ) ) ) AS table1 JOIN ( SELECT * FROM C ) AS table2 ON ( table2.col_varchar_key = table1.col_varchar_key ) ) WHERE table1.col_int_key IN ( SELECT col_int_nokey FROM C AS C WHERE C.col_varchar_key != table2.col_varchar_key AND C.col_varchar_nokey >= table2.col_varchar_nokey ) AND table1.pk = table2 .col_int_key OR table1.col_int_key = table2.col_int_key;
--                                                                                                                           QUERY PLAN
--    Merge Join (actual rows=1.00 loops=1)
--      Merge Cond: (bb.col_int_key = subquery1_t1.pk)
--      ->  Index Only Scan using bb_int_key on bb (actual rows=1.00 loops=1)
--            Heap Fetches: 0
--      ->  Materialize (actual rows=8.00 loops=1)
--            ->  YB Batched Nested Loop Join (actual rows=8.00 loops=1)
--                  Join Filter: (((subquery1_t1.col_varchar_key)::text = (c_1.col_varchar_key)::text) AND (((ANY (subquery1_t1.col_int_key = (SubPlan any_1).col1)) AND (subquery1_t1.pk = c_1.col_int_key)) OR (subquery1_t1.col_int_key = c_1.col_int_key)))
--                  Rows Removed by Join Filter: 10
--                  Sort Keys: subquery1_t1.pk
--                  ->  Index Scan using c_pkey on c subquery1_t1 (actual rows=20.00 loops=1)
--                  ->  Index Scan using c_varchar_key on c c_1 (actual rows=17.00 loops=1)
--                        Index Cond: ((col_varchar_key)::text = ANY (ARRAY[(subquery1_t1.col_varchar_key)::text, ($4)::text, ($5)::text, ..., ($1026)::text]))
--                  SubPlan any_1
--                    ->  Seq Scan on c (actual rows=5.81 loops=27)
--                          Storage Filter: (((col_varchar_key)::text <> (c_1.col_varchar_key)::text) AND ((col_varchar_nokey)::text >= (c_1.col_varchar_nokey)::text))
--   (15 rows)
--   /*+ BitmapScan(subquery1_t1) */ SELECT table1.pk AS pk FROM ( ( SELECT SUBQUERY1_t1 .* FROM ( C AS SUBQUERY1_t1 INNER JOIN BB ON ( BB.col_int_key = SUBQUERY1_t1.pk ) ) ) AS table1 JOIN ( SELECT * FROM C ) AS table2 ON ( table2.col_varchar_key = table1.col_varchar_key ) ) WHERE table1.col_int_key IN ( SELECT col_int_nokey FROM C AS C WHERE C.col_varchar_key != table2.col_varchar_key AND C.col_varchar_nokey >= table2.col_varchar_nokey ) AND table1.pk = table2 .col_int_key OR table1.col_int_key = table2.col_int_key;
--    pk
--     8
--   (1 row)
--   /*+ Set(enable_bitmapscan false) */ SELECT table1.pk AS pk FROM ( ( SELECT SUBQUERY1_t1 .* FROM ( C AS SUBQUERY1_t1 INNER JOIN BB ON ( BB.col_int_key = SUBQUERY1_t1.pk ) ) ) AS table1 JOIN ( SELECT * FROM C ) AS table2 ON ( table2.col_varchar_key = table1.col_varchar_key ) ) WHERE table1.col_int_key IN ( SELECT col_int_nokey FROM C AS C WHERE C.col_varchar_key != table2.col_varchar_key AND C.col_varchar_nokey >= table2.col_varchar_nokey ) AND table1.pk = table2 .col_int_key OR table1.col_int_key = table2.col_int_key;
--   (output identical to previous)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

--
-- Semi Join
--
-- TODO(#29894): only the explains are hinted but the runs should also be.
/*+ BitmapScan(joinb) */ EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)
SELECT joina.a FROM joina WHERE EXISTS (SELECT FROM joinb WHERE joinb.c >= joina.b) ORDER BY joina.a;
SELECT joina.a FROM joina WHERE EXISTS (SELECT FROM joinb WHERE joinb.c >= joina.b) ORDER BY joina.a;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan, Sort -> Index Scan, Materialize.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((joina joinb)) NestLoop(joina joinb) SeqScan(joina) IndexOnlyScan(joinb joinb_c_idx) */
-- Output with yb_enable_cbo = on:
--                                        QUERY PLAN
--    Nested Loop Semi Join (actual rows=6.00 loops=1)
--      Join Filter: (joinb.c >= joina.b)
--      Rows Removed by Join Filter: 67
--      ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--      ->  Materialize (actual rows=7.30 loops=10)
--            ->  Index Only Scan using joinb_c_idx on joinb (actual rows=10.00 loops=1)
--                  Heap Fetches: 0
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Set(enable_bitmapscan false) */ EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)
SELECT joina.a FROM joina WHERE EXISTS (SELECT FROM joinb WHERE joinb.c >= joina.b) ORDER BY joina.a;
RESET yb_enable_cbo;
SELECT joina.a FROM joina WHERE EXISTS (SELECT FROM joinb WHERE joinb.c >= joina.b) ORDER BY joina.a;

--
-- Anti Join
--
-- TODO(#29894): only the explains are hinted but the runs should also be.
/*+ BitmapScan(joinb) */ EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)
SELECT joina.a FROM joina WHERE NOT EXISTS (SELECT FROM joinb WHERE joinb.c >= joina.b) ORDER BY joina.a;
SELECT joina.a FROM joina WHERE NOT EXISTS (SELECT FROM joinb WHERE joinb.c >= joina.b) ORDER BY joina.a;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Materialize.
-- Output with yb_enable_cbo = on:
--                                        QUERY PLAN
--    Nested Loop Anti Join (actual rows=4.00 loops=1)
--      Join Filter: (joinb.c >= joina.b)
--      Rows Removed by Join Filter: 67
--      ->  Index Scan using joina_a_idx on joina (actual rows=10.00 loops=1)
--      ->  Materialize (actual rows=7.30 loops=10)
--            ->  Index Only Scan using joinb_c_idx on joinb (actual rows=10.00 loops=1)
--                  Heap Fetches: 0
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Set(enable_bitmapscan false) */ EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)
SELECT joina.a FROM joina WHERE NOT EXISTS (SELECT FROM joinb WHERE joinb.c >= joina.b) ORDER BY joina.a;
RESET yb_enable_cbo;
SELECT joina.a FROM joina WHERE NOT EXISTS (SELECT FROM joinb WHERE joinb.c >= joina.b) ORDER BY joina.a;

--
-- System Table Join where we don't require any values from the Bitmap table
--
\set Q1 '/*+ NestLoop(c ns) SeqScan(c) BitmapScan(ns) */'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan no longer has Memoize.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ NestLoop(c ns) SeqScan(c) BitmapScan(ns) */ SELECT c.relname FROM pg_class c, pg_namespace ns WHERE ns.oid = c.relnamespace AND c.relname = 'pg_class';
--                                        QUERY PLAN
--    Nested Loop (actual rows=1.00 loops=1)
--      ->  Seq Scan on pg_class c (actual rows=1.00 loops=1)
--            Storage Filter: (relname = 'pg_class'::name)
--      ->  YB Bitmap Table Scan on pg_namespace ns (actual rows=1.00 loops=1)
--            Storage Recheck Cond: (oid = c.relnamespace)
--            ->  Bitmap Index Scan on pg_namespace_oid_index (actual rows=1.00 loops=1)
--                  Index Cond: (oid = c.relnamespace)
--   (7 rows)
--   /*+ NestLoop(c ns) SeqScan(c) BitmapScan(ns) */ SELECT c.relname FROM pg_class c, pg_namespace ns WHERE ns.oid = c.relnamespace AND c.relname = 'pg_class';
--    relname
--    pg_class
--   (1 row)
SET yb_enable_cbo = legacy_mode;
SELECT $$
:P :Q1 SELECT c.relname FROM pg_class c, pg_namespace ns WHERE ns.oid = c.relnamespace AND c.relname = 'pg_class';
$$ AS query \gset
\i :run_query
RESET yb_enable_cbo;

RESET enable_bitmapscan;
RESET yb_prefer_bnl;
