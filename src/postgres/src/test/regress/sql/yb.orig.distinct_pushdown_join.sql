-- TODO(#29196): [plan-regression][coverage-loss] 31 statements change with yb_enable_cbo = on.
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
INSERT INTO t (SELECT 10, i%3, i, i/3 FROM GENERATE_SERIES(1, 1000) AS i);

-- Start with CROSS/INNER/LEFT/RIGHT/FULL joins.
-- CROSS JOIN
\set query ':P SELECT DISTINCT t1.r1, t2.r1 FROM t t1 CROSS JOIN t t2;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan no longer has Materialize.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r1, t2.r1 FROM t t1 CROSS JOIN t t2;
--                                      QUERY PLAN
--    Nested Loop (actual rows=4.00 loops=1)
--      ->  Unique (actual rows=2.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=1)
--                  Distinct Keys: t1.r1
--      ->  Unique (actual rows=2.00 loops=2)
--            ->  Distinct Index Scan using t_pkey on t t2 (actual rows=3.00 loops=2)
--                  Distinct Keys: t2.r1
--   (7 rows)
--   SELECT DISTINCT t1.r1, t2.r1 FROM t t1 CROSS JOIN t t2;
--    r1 | r1
--     1 |  1
--     1 | 10
--    10 |  1
--    10 | 10
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- INNER JOIN
\set query ':P SELECT DISTINCT t1.r1 FROM t t1 INNER JOIN t t2 USING (r1);'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Materialize, Merge Join -> Sort, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t1 t2)) MergeJoin(t1 t2) IndexScan(t1 t_pkey) IndexScan(t2 t_pkey) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r1 FROM t t1 INNER JOIN t t2 USING (r1);
--                                      QUERY PLAN
--    YB Batched Nested Loop Join (actual rows=2.00 loops=1)
--      Join Filter: (t1.r1 = t2.r1)
--      Sort Keys: t1.r1
--      ->  Unique (actual rows=2.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=1)
--                  Distinct Keys: t1.r1
--      ->  Unique (actual rows=2.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t2 (actual rows=3.00 loops=1)
--                  Index Cond: (r1 = ANY (ARRAY[t1.r1, $1, $2, ..., $1023]))
--                  Distinct Keys: t2.r1
--   (10 rows)
--   SELECT DISTINCT t1.r1 FROM t t1 INNER JOIN t t2 USING (r1);
--    r1
--     1
--    10
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- In the Distinct Index Scan of t2, there are 7 rows, not 6, because the tablet split ends up with 1, 1 represented in two tablets.
\set query ':P SELECT DISTINCT t1.r1 FROM t t1 INNER JOIN t t2 ON t1.r1 = t2.r2;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Merge Join, Sort -> Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t1 t2)) MergeJoin(t1 t2) IndexScan(t1 t_pkey) IndexScan(t2 t_pkey) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r1 FROM t t1 INNER JOIN t t2 ON t1.r1 = t2.r2;
--                                         QUERY PLAN
--    Unique (actual rows=1.00 loops=1)
--      ->  Nested Loop (actual rows=3.00 loops=1)
--            Join Filter: (t1.r1 = t2.r2)
--            Rows Removed by Join Filter: 11
--            ->  Unique (actual rows=2.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=1)
--                        Distinct Keys: t1.r1
--            ->  Distinct Index Scan using t_pkey on t t2 (actual rows=7.00 loops=2)
--                  Distinct Keys: t2.r1, t2.r2
--   (9 rows)
--   SELECT DISTINCT t1.r1 FROM t t1 INNER JOIN t t2 ON t1.r1 = t2.r2;
--    r1
--     1
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- LEFT JOIN
\set query ':P SELECT DISTINCT t1.r1 FROM t t1 LEFT JOIN t t2 ON t1.r1 = t2.r2;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Sort -> Nested Loop.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r1 FROM t t1 LEFT JOIN t t2 ON t1.r1 = t2.r2;
--                                         QUERY PLAN
--    Unique (actual rows=2.00 loops=1)
--      ->  Nested Loop Left Join (actual rows=4.00 loops=1)
--            Join Filter: (t1.r1 = t2.r2)
--            Rows Removed by Join Filter: 11
--            ->  Unique (actual rows=2.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=1)
--                        Distinct Keys: t1.r1
--            ->  Distinct Index Scan using t_pkey on t t2 (actual rows=7.00 loops=2)
--                  Distinct Keys: t2.r1, t2.r2
--   (9 rows)
--   SELECT DISTINCT t1.r1 FROM t t1 LEFT JOIN t t2 ON t1.r1 = t2.r2;
--    r1
--     1
--    10
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- RIGHT JOIN
\set query ':P SELECT DISTINCT t1.r1 FROM t t1 RIGHT JOIN t t2 ON t1.r1 = t2.r2;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Hash -> YB Batched Nested Loop.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r1 FROM t t1 RIGHT JOIN t t2 ON t1.r1 = t2.r2;
--                                         QUERY PLAN
--    HashAggregate (actual rows=2.00 loops=1)
--      Group Key: t1.r1
--      ->  YB Batched Nested Loop Left Join (actual rows=7.00 loops=1)
--            Join Filter: (t1.r1 = t2.r2)
--            ->  Distinct Index Scan using t_pkey on t t2 (actual rows=7.00 loops=1)
--                  Distinct Keys: t2.r1, t2.r2
--            ->  Unique (actual rows=1.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t t1 (actual rows=2.00 loops=1)
--                        Index Cond: (r1 = ANY (ARRAY[t2.r2, $1, $2, ..., $1023]))
--                        Distinct Keys: t1.r1
--   (10 rows)
--   SELECT DISTINCT t1.r1 FROM t t1 RIGHT JOIN t t2 ON t1.r1 = t2.r2;
--    r1
--     1
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- FULL JOIN
\set query ':P SELECT DISTINCT t1.r1, t2.r2 FROM t t1 FULL JOIN t t2 ON t1.r1 = t2.r2;'
\i :run_query

-- Now, let's test various join predicate types.
-- Range predicates.
\set query ':P SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 ON t1.r1 < t2.r2;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan no longer has Materialize.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 ON t1.r1 < t2.r2;
--                                         QUERY PLAN
--    Unique (actual rows=1.00 loops=1)
--      ->  Nested Loop (actual rows=2.00 loops=1)
--            Join Filter: (t1.r1 < t2.r2)
--            Rows Removed by Join Filter: 12
--            ->  Unique (actual rows=2.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=1)
--                        Distinct Keys: t1.r1
--            ->  Distinct Index Scan using t_pkey on t t2 (actual rows=7.00 loops=2)
--                  Distinct Keys: t2.r1, t2.r2
--   (9 rows)
--   SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 ON t1.r1 < t2.r2;
--    r1
--     1
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\set query ':P SELECT DISTINCT t2.r1 FROM t t1 JOIN t t2 ON t1.r1 < t2.r2;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan no longer has Materialize.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t2.r1 FROM t t1 JOIN t t2 ON t1.r1 < t2.r2;
--                                      QUERY PLAN
--    Unique (actual rows=2.00 loops=1)
--      ->  Nested Loop (actual rows=4.00 loops=1)
--            Join Filter: (t1.r1 < t2.r2)
--            Rows Removed by Join Filter: 17
--            ->  Distinct Index Scan using t_pkey on t t2 (actual rows=7.00 loops=1)
--                  Distinct Keys: t2.r1, t2.r2
--            ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=7)
--                  Distinct Keys: t1.r1
--   (8 rows)
--   SELECT DISTINCT t2.r1 FROM t t1 JOIN t t2 ON t1.r1 < t2.r2;
--    r1
--     1
--    10
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- "DISTINCT" Semijoin. These queries could be optimized by extending our distinctness analysis.
\set query ':P SELECT DISTINCT r1 FROM t WHERE r2 IN (SELECT r1 FROM t);'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Hash, HashAggregate -> Sort, Unique, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t t_1)) HashJoin(t t_1) IndexScan(t t_pkey) IndexScan(t_1 t_pkey) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT r1 FROM t WHERE r2 IN (SELECT r1 FROM t);
--                                          QUERY PLAN
--    Unique (actual rows=2.00 loops=1)
--      ->  YB Batched Nested Loop Semi Join (actual rows=2.00 loops=1)
--            Join Filter: (t.r2 = t_1.r1)
--            Sort Keys: t.r1
--            ->  Unique (actual rows=6.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t (actual rows=7.00 loops=1)
--                        Distinct Keys: t.r1, t.r2
--            ->  Unique (actual rows=1.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t t_1 (actual rows=2.00 loops=1)
--                        Index Cond: (r1 = ANY (ARRAY[t.r2, $1, $2, ..., $1023]))
--                        Distinct Keys: t_1.r1
--   (11 rows)
--   SELECT DISTINCT r1 FROM t WHERE r2 IN (SELECT r1 FROM t);
--    r1
--     1
--    10
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- Join clauses have volatile functions. Do not use a Distinct Index Scan in this case.
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 ON t1.r1 + RANDOM() < t2.r1 + RANDOM();
SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 ON t1.r1 + RANDOM() < t2.r1 + RANDOM();
-- Targets have volatile functions. Do not use a Distinct Index Scan in this case.
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r1 * RANDOM() FROM t t1 JOIN t t2 USING (r1);

-- Join methods - Merge/Hash/Nestloop.
\set Q1 '/*+MergeJoin(t1 t2)*/'
\set Q2 '/*+HashJoin(t1 t2)*/'
\set Q3 '/*+Nestloop(t1 t2)*/'
\set query ':P :Q SELECT DISTINCT r1 FROM t t1 JOIN t t2 USING (r1);'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Materialize, Nested Loop -> Sort, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t1 t2)) MergeJoin(t1 t2) IndexScan(t1 t_pkey) IndexScan(t2 t_pkey) */ | /*+ Leading((t1 t2)) HashJoin(t1 t2) IndexScan(t1 t_pkey) IndexScan(t2 t_pkey) */ | /*+ Leading((t1 t2)) NestLoop(t1 t2) IndexScan(t1 t_pkey) IndexScan(t2 t_pkey) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) /*+MergeJoin(t1 t2)*/ SELECT DISTINCT r1 FROM t t1 JOIN t t2 USING (r1);
--                                         QUERY PLAN
--    Merge Join (actual rows=2.00 loops=1)
--      Merge Cond: (t1.r1 = t2.r1)
--      ->  Unique (actual rows=2.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=1)
--                  Distinct Keys: t1.r1
--      ->  Materialize (actual rows=2.00 loops=1)
--            ->  Unique (actual rows=2.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t t2 (actual rows=3.00 loops=1)
--                        Distinct Keys: t2.r1
--   (9 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) /*+HashJoin(t1 t2)*/ SELECT DISTINCT r1 FROM t t1 JOIN t t2 USING (r1);
--                                         QUERY PLAN
--    Hash Join (actual rows=2.00 loops=1)
--      Hash Cond: (t1.r1 = t2.r1)
--      ->  Unique (actual rows=2.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=1)
--                  Distinct Keys: t1.r1
--      ->  Hash (actual rows=2.00 loops=1)
--            Buckets: 1024 (originally 1024)  Original Batches: 1
--            ->  Unique (actual rows=2.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t t2 (actual rows=3.00 loops=1)
--                        Distinct Keys: t2.r1
--   (10 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) /*+Nestloop(t1 t2)*/ SELECT DISTINCT r1 FROM t t1 JOIN t t2 USING (r1);
--                                      QUERY PLAN
--    YB Batched Nested Loop Join (actual rows=2.00 loops=1)
--      Join Filter: (t1.r1 = t2.r1)
--      Sort Keys: t1.r1
--      ->  Unique (actual rows=2.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=1)
--                  Distinct Keys: t1.r1
--      ->  Unique (actual rows=2.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t2 (actual rows=3.00 loops=1)
--                  Index Cond: (r1 = ANY (ARRAY[t1.r1, $1, $2, ..., $1023]))
--                  Distinct Keys: t2.r1
--   (10 rows)
--   /*+MergeJoin(t1 t2)*/ SELECT DISTINCT r1 FROM t t1 JOIN t t2 USING (r1);
--    r1
--     1
--    10
--   (2 rows)
--   /*+HashJoin(t1 t2)*/ SELECT DISTINCT r1 FROM t t1 JOIN t t2 USING (r1);
--   (output identical to previous)
--   /*+Nestloop(t1 t2)*/ SELECT DISTINCT r1 FROM t t1 JOIN t t2 USING (r1);
--   (output identical to previous)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Test queries for whether they need a HashAggregate or a Unique node on top of the join plan.
-- Pushdown distinct only into the relation which has no volatile clause.
-- Require additional distinctification on top when distinct is pushed down to only one of the relations.
\set query ':P SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 ON t1.r1 = t2.r2 WHERE t1.r1 + RANDOM() < 5;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Hash, Hash Join, HashAggregate, Seq Scan -> Index Scan, Sort, Unique, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t1 t2)) HashJoin(t1 t2) SeqScan(t1) IndexScan(t2 t_pkey) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 ON t1.r1 = t2.r2 WHERE t1.r1 + RANDOM() < 5;
--                                            QUERY PLAN
--    Unique (actual rows=1.00 loops=1)
--      ->  YB Batched Nested Loop Join (actual rows=3000.00 loops=1)
--            Join Filter: (t1.r1 = t2.r2)
--            Sort Keys: t1.r1
--            ->  Index Scan using t_pkey on t t1 (actual rows=1000.00 loops=1)
--                  Storage Filter: (((r1)::double precision + random()) < '5'::double precision)
--            ->  Distinct Index Scan using t_pkey on t t2 (actual rows=3.00 loops=1)
--                  Index Cond: (r2 = ANY (ARRAY[t1.r1, $1, $2, ..., $1023]))
--                  Distinct Keys: t2.r1, t2.r2
--   (9 rows)
--   SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 ON t1.r1 = t2.r2 WHERE t1.r1 + RANDOM() < 5;
--    r1
--     1
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\set query ':P SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 USING (r1) JOIN t t3 USING (r1) WHERE t3.r1 + RANDOM() < 5;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Materialize, Merge Join -> Sort, YB Batched Nested Loop.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 USING (r1) JOIN t t3 USING (r1) WHERE t3.r1 + RANDOM() < 5;
--                                               QUERY PLAN
--    Unique (actual rows=1.00 loops=1)
--      ->  Merge Join (actual rows=1000.00 loops=1)
--            Merge Cond: (t1.r1 = t2.r1)
--            ->  YB Batched Nested Loop Join (actual rows=1000.00 loops=1)
--                  Join Filter: (t1.r1 = t3.r1)
--                  Sort Keys: t1.r1
--                  ->  Index Scan using t_pkey on t t3 (actual rows=1000.00 loops=1)
--                        Storage Filter: (((r1)::double precision + random()) < '5'::double precision)
--                  ->  Unique (actual rows=1.00 loops=1)
--                        ->  Distinct Index Scan using t_pkey on t t1 (actual rows=2.00 loops=1)
--                              Index Cond: (r1 = ANY (ARRAY[t3.r1, $1, $2, ..., $1023]))
--                              Distinct Keys: t1.r1
--            ->  Materialize (actual rows=1001.00 loops=1)
--                  ->  Unique (actual rows=2.00 loops=1)
--                        ->  Distinct Index Scan using t_pkey on t t2 (actual rows=3.00 loops=1)
--                              Distinct Keys: t2.r1
--   (16 rows)
--   SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 USING (r1) JOIN t t3 USING (r1) WHERE t3.r1 + RANDOM() < 5;
--    r1
--     1
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- Target list order does not matter.
-- In vanilla postgres, the order of the target list matters, i.e. SELECT DISTINCT t1.r1, t2.r1 does not generate the same plan as SELECT DISTINCT t2.r1, t1.r1.
-- Original order.
\set query ':P SELECT DISTINCT t1.r1, t2.r1 FROM t t1 JOIN t t2 USING (r1);'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Materialize, Merge Join -> Sort, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t1 t2)) MergeJoin(t1 t2) IndexScan(t1 t_pkey) IndexScan(t2 t_pkey) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r1, t2.r1 FROM t t1 JOIN t t2 USING (r1);
--                                      QUERY PLAN
--    YB Batched Nested Loop Join (actual rows=2.00 loops=1)
--      Join Filter: (t1.r1 = t2.r1)
--      Sort Keys: t1.r1
--      ->  Unique (actual rows=2.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=1)
--                  Distinct Keys: t1.r1
--      ->  Unique (actual rows=2.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t2 (actual rows=3.00 loops=1)
--                  Index Cond: (r1 = ANY (ARRAY[t1.r1, $1, $2, ..., $1023]))
--                  Distinct Keys: t2.r1
--   (10 rows)
--   SELECT DISTINCT t1.r1, t2.r1 FROM t t1 JOIN t t2 USING (r1);
--    r1 | r1
--     1 |  1
--    10 | 10
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- Permuted order.
\set query ':P SELECT DISTINCT t2.r1, t1.r1 FROM t t1 JOIN t t2 USING (r1);'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Materialize, Merge Join -> Result, Sort, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t1 t2)) MergeJoin(t1 t2) IndexScan(t1 t_pkey) IndexScan(t2 t_pkey) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t2.r1, t1.r1 FROM t t1 JOIN t t2 USING (r1);
--                                         QUERY PLAN
--    Result (actual rows=2.00 loops=1)
--      ->  YB Batched Nested Loop Join (actual rows=2.00 loops=1)
--            Join Filter: (t1.r1 = t2.r1)
--            Sort Keys: t1.r1
--            ->  Unique (actual rows=2.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=1)
--                        Distinct Keys: t1.r1
--            ->  Unique (actual rows=2.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t t2 (actual rows=3.00 loops=1)
--                        Index Cond: (r1 = ANY (ARRAY[t1.r1, $1, $2, ..., $1023]))
--                        Distinct Keys: t2.r1
--   (11 rows)
--   SELECT DISTINCT t2.r1, t1.r1 FROM t t1 JOIN t t2 USING (r1);
--    r1 | r1
--     1 |  1
--    10 | 10
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- Original order.
\set query ':P SELECT DISTINCT t1.r1, t2.r1, t2.r2 FROM t t1 JOIN t t2 USING (r1);'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Materialize, Merge Join -> Sort, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t2 t1)) MergeJoin(t2 t1) IndexScan(t2 t_pkey) IndexScan(t1 t_pkey) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r1, t2.r1, t2.r2 FROM t t1 JOIN t t2 USING (r1);
--                                      QUERY PLAN
--    YB Batched Nested Loop Join (actual rows=6.00 loops=1)
--      Join Filter: (t1.r1 = t2.r1)
--      Sort Keys: t1.r1, t2.r2
--      ->  Unique (actual rows=6.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t2 (actual rows=7.00 loops=1)
--                  Distinct Keys: t2.r1, t2.r2
--      ->  Unique (actual rows=2.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=1)
--                  Index Cond: (r1 = ANY (ARRAY[t2.r1, $1, $2, ..., $1023]))
--                  Distinct Keys: t1.r1
--   (10 rows)
--   SELECT DISTINCT t1.r1, t2.r1, t2.r2 FROM t t1 JOIN t t2 USING (r1);
--    r1 | r1 | r2
--     1 |  1 |  0
--     1 |  1 |  1
--     1 |  1 |  2
--    10 | 10 |  0
--    10 | 10 |  1
--    10 | 10 |  2
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- Permuted order.
\set query ':P SELECT DISTINCT t2.r2, t1.r1, t2.r1 FROM t t1 JOIN t t2 USING (r1);'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Materialize, Merge Join -> Result, Sort, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t2 t1)) MergeJoin(t2 t1) IndexScan(t2 t_pkey) IndexScan(t1 t_pkey) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t2.r2, t1.r1, t2.r1 FROM t t1 JOIN t t2 USING (r1);
--                                         QUERY PLAN
--    Result (actual rows=6.00 loops=1)
--      ->  YB Batched Nested Loop Join (actual rows=6.00 loops=1)
--            Join Filter: (t1.r1 = t2.r1)
--            Sort Keys: t1.r1, t2.r2
--            ->  Unique (actual rows=6.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t t2 (actual rows=7.00 loops=1)
--                        Distinct Keys: t2.r1, t2.r2
--            ->  Unique (actual rows=2.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t t1 (actual rows=3.00 loops=1)
--                        Index Cond: (r1 = ANY (ARRAY[t2.r1, $1, $2, ..., $1023]))
--                        Distinct Keys: t1.r1
--   (11 rows)
--   SELECT DISTINCT t2.r2, t1.r1, t2.r1 FROM t t1 JOIN t t2 USING (r1);
--    r2 | r1 | r1
--     0 |  1 |  1
--     1 |  1 |  1
--     2 |  1 |  1
--     0 | 10 | 10
--     1 | 10 | 10
--     2 | 10 | 10
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- t1.r2 = t2.r2 and t2.r2 = 2 => t1.r2 = 2.
-- Moreover, constants are excluded from the prefix, so r2 is not in either distinct index scan prefix.
\set query ':P SELECT DISTINCT t1.r2 FROM t t1 JOIN t t2 USING (r2) WHERE t2.r2 = 2;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan no longer has Materialize.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT t1.r2 FROM t t1 JOIN t t2 USING (r2) WHERE t2.r2 = 2;
--                                      QUERY PLAN
--    Nested Loop (actual rows=1.00 loops=1)
--      ->  Unique (actual rows=1.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t1 (actual rows=2.00 loops=1)
--                  Index Cond: (r2 = 2)
--                  Distinct Keys: t1.r1
--      ->  Unique (actual rows=1.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t t2 (actual rows=2.00 loops=1)
--                  Index Cond: (r2 = 2)
--                  Distinct Keys: t2.r1
--   (9 rows)
--   SELECT DISTINCT t1.r2 FROM t t1 JOIN t t2 USING (r2) WHERE t2.r2 = 2;
--    r2
--     2
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- Check constants for distinctness as well.
\set Q1 '/*+ Seqscan(t1) */'
\set query ':P :Q1 SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 USING (r1) WHERE t2.r1 = 1;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan no longer has Materialize.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) /*+ Seqscan(t1) */ SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 USING (r1) WHERE t2.r1 = 1;
--                                         QUERY PLAN
--    Limit (actual rows=1.00 loops=1)
--      ->  Nested Loop (actual rows=1.00 loops=1)
--            ->  Unique (actual rows=1.00 loops=1)
--                  ->  Distinct Index Scan using t_pkey on t t2 (actual rows=1.00 loops=1)
--                        Index Cond: (r1 = 1)
--                        Distinct Keys: t2.r1
--            ->  Seq Scan on t t1 (actual rows=1.00 loops=1)
--                  Storage Filter: (r1 = 1)
--   (8 rows)
--   /*+ Seqscan(t1) */ SELECT DISTINCT t1.r1 FROM t t1 JOIN t t2 USING (r1) WHERE t2.r1 = 1;
--    r1
--     1
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Try a hash partitioned table now.
CREATE TABLE th(h1 INT, h2 INT, r1 INT, r2 INT, v INT, PRIMARY KEY((h1, h2) HASH, r1 ASC, r2 ASC)) SPLIT INTO 16 TABLETS;
INSERT INTO th (SELECT 1, i%3, 2-i%3, i, i/3 FROM GENERATE_SERIES(1, 1000) AS i);
INSERT INTO th (SELECT 10, i%3, 2-i%3, i, i/3 FROM GENERATE_SERIES(1, 1000) AS i);

-- Try self join on the hash partitioned table.
\set Q1 '/*+MergeJoin(t1 t2)*/'
\set Q2 '/*+HashJoin(t1 t2)*/'
\set Q3 '/*+Nestloop(t1 t2)*/'
\set query ':P :Q SELECT DISTINCT h1, h2 FROM th t1 JOIN th t2 USING (h1, h2);'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Materialize, Nested Loop -> YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t1 t2)) MergeJoin(t1 t2) IndexScan(t1 th_pkey) IndexScan(t2 th_pkey) */ | /*+ Leading((t1 t2)) HashJoin(t1 t2) IndexScan(t1 th_pkey) IndexScan(t2 th_pkey) */ | /*+ Leading((t1 t2)) NestLoop(t1 t2) IndexScan(t1 th_pkey) IndexScan(t2 th_pkey) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) /*+MergeJoin(t1 t2)*/ SELECT DISTINCT h1, h2 FROM th t1 JOIN th t2 USING (h1, h2);
--                                       QUERY PLAN
--    Merge Join (actual rows=6.00 loops=1)
--      Merge Cond: ((t1.h1 = t2.h1) AND (t1.h2 = t2.h2))
--      ->  Sort (actual rows=6.00 loops=1)
--            Sort Key: t1.h1, t1.h2
--            Sort Method: quicksort
--            ->  Distinct Index Scan using th_pkey on th t1 (actual rows=6.00 loops=1)
--                  Distinct Keys: t1.h1, t1.h2
--      ->  Sort (actual rows=6.00 loops=1)
--            Sort Key: t2.h1, t2.h2
--            Sort Method: quicksort
--            ->  Distinct Index Scan using th_pkey on th t2 (actual rows=6.00 loops=1)
--                  Distinct Keys: t2.h1, t2.h2
--   (12 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) /*+HashJoin(t1 t2)*/ SELECT DISTINCT h1, h2 FROM th t1 JOIN th t2 USING (h1, h2);
--                                       QUERY PLAN
--    Hash Join (actual rows=6.00 loops=1)
--      Hash Cond: ((t1.h1 = t2.h1) AND (t1.h2 = t2.h2))
--      ->  Distinct Index Scan using th_pkey on th t1 (actual rows=6.00 loops=1)
--            Distinct Keys: t1.h1, t1.h2
--      ->  Hash (actual rows=6.00 loops=1)
--            Buckets: 1024 (originally 1024)  Original Batches: 1
--            ->  Distinct Index Scan using th_pkey on th t2 (actual rows=6.00 loops=1)
--                  Distinct Keys: t2.h1, t2.h2
--   (8 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) /*+Nestloop(t1 t2)*/ SELECT DISTINCT h1, h2 FROM th t1 JOIN th t2 USING (h1, h2);
--                                                            QUERY PLAN
--    YB Batched Nested Loop Join (actual rows=6.00 loops=1)
--      Join Filter: ((t1.h1 = t2.h1) AND (t1.h2 = t2.h2))
--      ->  Distinct Index Scan using th_pkey on th t1 (actual rows=6.00 loops=1)
--            Distinct Keys: t1.h1, t1.h2
--      ->  Distinct Index Scan using th_pkey on th t2 (actual rows=6.00 loops=1)
--            Index Cond: (ROW(h1, h2) = ANY (ARRAY[ROW(t1.h1, t1.h2), ROW($1, $1025), ROW($2, $1026), ..., ROW($1023, $2047)]))
--            Distinct Keys: t2.h1, t2.h2
--   (7 rows)
--   /*+MergeJoin(t1 t2)*/ SELECT DISTINCT h1, h2 FROM th t1 JOIN th t2 USING (h1, h2);
--    h1 | h2
--     1 |  0
--     1 |  1
--     1 |  2
--    10 |  0
--    10 |  1
--    10 |  2
--   (6 rows)
--   /*+HashJoin(t1 t2)*/ SELECT DISTINCT h1, h2 FROM th t1 JOIN th t2 USING (h1, h2);
--    h1 | h2
--     1 |  0
--    10 |  1
--    10 |  0
--    10 |  2
--     1 |  1
--     1 |  2
--   (6 rows)
--   /*+Nestloop(t1 t2)*/ SELECT DISTINCT h1, h2 FROM th t1 JOIN th t2 USING (h1, h2);
--    h1 | h2
--     1 |  0
--    10 |  1
--    10 |  2
--     1 |  1
--   ... (3 more lines)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Try join across hash and range partitioned tables.
\set Q1 '/*+MergeJoin(th t)*/'
\set Q2 '/*+HashJoin(th t)*/'
\set Q3 '/*+Nestloop(th t)*/'
\set query ':P :Q SELECT DISTINCT th.h1, th.h2 FROM th JOIN t ON th.h1 = t.r1 AND th.h2 = t.r2;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Materialize, Nested Loop -> Sort, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t th)) MergeJoin(t th) IndexScan(t t_pkey) IndexScan(th th_pkey) */ | /*+ Leading((t th)) HashJoin(t th) IndexScan(t t_pkey) IndexScan(th th_pkey) */ | /*+ Leading((t th)) NestLoop(t th) IndexScan(t t_pkey) IndexScan(th th_pkey) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) /*+MergeJoin(th t)*/ SELECT DISTINCT th.h1, th.h2 FROM th JOIN t ON th.h1 = t.r1 AND th.h2 = t.r2;
--                                      QUERY PLAN
--    Merge Join (actual rows=6.00 loops=1)
--      Merge Cond: ((t.r1 = th.h1) AND (t.r2 = th.h2))
--      ->  Unique (actual rows=6.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t (actual rows=7.00 loops=1)
--                  Distinct Keys: t.r1, t.r2
--      ->  Sort (actual rows=6.00 loops=1)
--            Sort Key: th.h1, th.h2
--            Sort Method: quicksort
--            ->  Distinct Index Scan using th_pkey on th (actual rows=6.00 loops=1)
--                  Distinct Keys: th.h1, th.h2
--   (10 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) /*+HashJoin(th t)*/ SELECT DISTINCT th.h1, th.h2 FROM th JOIN t ON th.h1 = t.r1 AND th.h2 = t.r2;
--                                      QUERY PLAN
--    Hash Join (actual rows=6.00 loops=1)
--      Hash Cond: ((t.r1 = th.h1) AND (t.r2 = th.h2))
--      ->  Unique (actual rows=6.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t (actual rows=7.00 loops=1)
--                  Distinct Keys: t.r1, t.r2
--      ->  Hash (actual rows=6.00 loops=1)
--            Buckets: 1024 (originally 1024)  Original Batches: 1
--            ->  Distinct Index Scan using th_pkey on th (actual rows=6.00 loops=1)
--                  Distinct Keys: th.h1, th.h2
--   (9 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) /*+Nestloop(th t)*/ SELECT DISTINCT th.h1, th.h2 FROM th JOIN t ON th.h1 = t.r1 AND th.h2 = t.r2;
--                                                           QUERY PLAN
--    YB Batched Nested Loop Join (actual rows=6.00 loops=1)
--      Join Filter: ((t.r1 = th.h1) AND (t.r2 = th.h2))
--      Sort Keys: th.h1, th.h2
--      ->  Unique (actual rows=6.00 loops=1)
--            ->  Distinct Index Scan using t_pkey on t (actual rows=7.00 loops=1)
--                  Distinct Keys: t.r1, t.r2
--      ->  Distinct Index Scan using th_pkey on th (actual rows=6.00 loops=1)
--            Index Cond: (ROW(h1, h2) = ANY (ARRAY[ROW(t.r1, t.r2), ROW($1, $1025), ROW($2, $1026), ..., ROW($1023, $2047)]))
--            Distinct Keys: th.h1, th.h2
--   (9 rows)
--   /*+MergeJoin(th t)*/ SELECT DISTINCT th.h1, th.h2 FROM th JOIN t ON th.h1 = t.r1 AND th.h2 = t.r2;
--    h1 | h2
--     1 |  0
--     1 |  1
--     1 |  2
--    10 |  0
--    10 |  1
--    10 |  2
--   (6 rows)
--   /*+HashJoin(th t)*/ SELECT DISTINCT th.h1, th.h2 FROM th JOIN t ON th.h1 = t.r1 AND th.h2 = t.r2;
--   (output identical to previous)
--   /*+Nestloop(th t)*/ SELECT DISTINCT th.h1, th.h2 FROM th JOIN t ON th.h1 = t.r1 AND th.h2 = t.r2;
--   (output identical to previous)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

DROP TABLE th;

-- Secondary index only scan.
CREATE INDEX irv ON t(v, r1);

-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Hash, Hash Join -> YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t1 t2)) HashJoin(t1 t2) IndexOnlyScan(t1 irv) IndexOnlyScan(t2 irv) */
-- Output with yb_enable_cbo = on:
--                                     QUERY PLAN
--    YB Batched Nested Loop Join (actual rows=334.00 loops=1)
--      Join Filter: (t1.v = t2.v)
--      ->  Distinct Index Only Scan using irv on t t1 (actual rows=334.00 loops=1)
--            Distinct Keys: t1.v
--            Heap Fetches: 0
--      ->  Distinct Index Only Scan using irv on t t2 (actual rows=334.00 loops=1)
--            Index Cond: (v = ANY (ARRAY[t1.v, $1, $2, ..., $1023]))
--            Distinct Keys: t2.v
--            Heap Fetches: 0
--   (9 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT v FROM t t1 JOIN t t2 USING (v);
RESET yb_enable_cbo;

DROP INDEX irv;

-- Do not partially translate uniqkeys through a subquery scan.
\set query ':P SELECT DISTINCT s.r1 FROM (SELECT DISTINCT r1 FROM t WHERE r1 = r2) s;'
\set Pnext :_iter_query
\i :run_query

-- Retain the outer distinct when the subquery has additional distinct keys.
\set query ':P SELECT DISTINCT s.r1 FROM (SELECT DISTINCT r1, r2 FROM t) s;'
\i :run_query

DROP TABLE t;

CREATE TABLE distinct_expr (a INT);
INSERT INTO distinct_expr
  SELECT i % 5 FROM GENERATE_SERIES(1, 1000) AS i;
ANALYZE distinct_expr;

-- Do not propagate uniqkeys when the subquery has no distinct pushdown.
CREATE INDEX distinct_expr_a_idx ON distinct_expr (a ASC);
\set query ':P SELECT DISTINCT s.a FROM (SELECT DISTINCT a, a + 1 FROM distinct_expr) s ORDER BY 1;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: HashAggregate -> Unique.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(distinct_expr distinct_expr_a_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT s.a FROM (SELECT DISTINCT a, a + 1 FROM distinct_expr) s ORDER BY 1;
--                                                                 QUERY PLAN
--    Subquery Scan on s (actual rows=5.00 loops=1)
--      ->  Unique (actual rows=5.00 loops=1)
--            ->  Sort (actual rows=5.00 loops=1)
--                  Sort Key: distinct_expr.a, ((distinct_expr.a + 1))
--                  Sort Method: quicksort
--                  ->  Result distinct_expr (actual rows=5.00 loops=1)
--                        ->  Unique (actual rows=5.00 loops=1)
--                              ->  Distinct Index Only Scan Backward using distinct_expr_a_idx on distinct_expr (actual rows=5.00 loops=1)
--                                    Distinct Keys: distinct_expr.a
--                                    Heap Fetches: 0
--   (10 rows)
--   SELECT DISTINCT s.a FROM (SELECT DISTINCT a, a + 1 FROM distinct_expr) s ORDER BY 1;
--    a
--    0
--    1
--    2
--    3
--    4
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Preserve distinct pushdown through a subquery without DISTINCT.
\set query ':P SELECT DISTINCT s.a FROM (SELECT a FROM distinct_expr) s ORDER BY 1;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT s.a FROM (SELECT a FROM distinct_expr) s ORDER BY 1;
--                                                        QUERY PLAN
--    Sort (actual rows=5.00 loops=1)
--      Sort Key: distinct_expr.a
--      Sort Method: quicksort
--      ->  Unique (actual rows=5.00 loops=1)
--            ->  Distinct Index Only Scan Backward using distinct_expr_a_idx on distinct_expr (actual rows=5.00 loops=1)
--                  Distinct Keys: distinct_expr.a
--                  Heap Fetches: 0
--   (7 rows)
--   SELECT DISTINCT s.a FROM (SELECT a FROM distinct_expr) s ORDER BY 1;
--    a
--    0
--    1
--    2
--    3
--    4
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Translate uniqkeys through nested subquery scans.
\set query ':P SELECT DISTINCT s2.a FROM (SELECT DISTINCT s1.a FROM (SELECT DISTINCT a FROM distinct_expr) s1) s2 ORDER BY 1;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT s2.a FROM (SELECT DISTINCT s1.a FROM (SELECT DISTINCT a FROM distinct_expr) s1) s2 ORDER BY 1;
--                                                        QUERY PLAN
--    Sort (actual rows=5.00 loops=1)
--      Sort Key: distinct_expr.a
--      Sort Method: quicksort
--      ->  Unique (actual rows=5.00 loops=1)
--            ->  Distinct Index Only Scan Backward using distinct_expr_a_idx on distinct_expr (actual rows=5.00 loops=1)
--                  Distinct Keys: distinct_expr.a
--                  Heap Fetches: 0
--   (7 rows)
--   SELECT DISTINCT s2.a FROM (SELECT DISTINCT s1.a FROM (SELECT DISTINCT a FROM distinct_expr) s1) s2 ORDER BY 1;
--    a
--    0
--    1
--    2
--    3
--    4
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

DROP INDEX distinct_expr_a_idx;

-- Drop uniqkeys when one key is not exposed by the subquery scan.
CREATE INDEX distinct_expr_a_expr_idx
  ON distinct_expr (a ASC, (a + 1) ASC);
\set query ':P SELECT DISTINCT s.a FROM (SELECT DISTINCT a, a + 1 FROM distinct_expr) s ORDER BY 1;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT s.a FROM (SELECT DISTINCT a, a + 1 FROM distinct_expr) s ORDER BY 1;
--                                                                    QUERY PLAN
--    Subquery Scan on s (actual rows=5.00 loops=1)
--      ->  Unique (actual rows=5.00 loops=1)
--            ->  Sort (actual rows=5.00 loops=1)
--                  Sort Key: distinct_expr.a, ((distinct_expr.a + 1))
--                  Sort Method: quicksort
--                  ->  Result distinct_expr (actual rows=5.00 loops=1)
--                        ->  Unique (actual rows=5.00 loops=1)
--                              ->  Distinct Index Only Scan Backward using distinct_expr_a_expr_idx on distinct_expr (actual rows=5.00 loops=1)
--                                    Distinct Keys: distinct_expr.a
--                                    Heap Fetches: 0
--   (10 rows)
--   SELECT DISTINCT s.a FROM (SELECT DISTINCT a, a + 1 FROM distinct_expr) s ORDER BY 1;
--    a
--    0
--    1
--    2
--    3
--    4
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

DROP TABLE distinct_expr;

CREATE DOMAIN dint AS INT4;
CREATE TABLE td (x dint);
CREATE INDEX td_x_idx ON td (x ASC);
INSERT INTO td
  SELECT (i % 5)::dint FROM GENERATE_SERIES(1, 1000) AS i;
ANALYZE td;

-- Translate a domain-to-base relabel through a subquery scan.
\set query ':P SELECT DISTINCT s.a FROM (SELECT DISTINCT x::INT4 AS a FROM td) s ORDER BY 1;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT s.a FROM (SELECT DISTINCT x::INT4 AS a FROM td) s ORDER BY 1;
--                                                   QUERY PLAN
--    Unique (actual rows=5.00 loops=1)
--      ->  Sort (actual rows=5.00 loops=1)
--            Sort Key: ((td.x)::integer)
--            Sort Method: quicksort
--            ->  Result td (actual rows=5.00 loops=1)
--                  ->  Unique (actual rows=5.00 loops=1)
--                        ->  Distinct Index Only Scan Backward using td_x_idx on td (actual rows=5.00 loops=1)
--                              Distinct Keys: td.x
--                              Heap Fetches: 0
--   (9 rows)
--   SELECT DISTINCT s.a FROM (SELECT DISTINCT x::INT4 AS a FROM td) s ORDER BY 1;
--    a
--    0
--    1
--    2
--    3
--    4
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

DROP TABLE td;
DROP DOMAIN dint;

-- Do not translate uniqkeys when collations do not match.
CREATE TABLE distinct_collate (a TEXT);
CREATE INDEX distinct_collate_c_idx ON distinct_collate (a COLLATE "C" ASC);
INSERT INTO distinct_collate
  SELECT (i % 5)::TEXT FROM GENERATE_SERIES(1, 1000) AS i;
ANALYZE distinct_collate;

\set query ':P SELECT DISTINCT s.x FROM (SELECT DISTINCT a COLLATE "C" AS x FROM distinct_collate) s ORDER BY 1;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT s.x FROM (SELECT DISTINCT a COLLATE "C" AS x FROM distinct_collate) s ORDER BY 1;
--                                                                 QUERY PLAN
--    Unique (actual rows=5.00 loops=1)
--      ->  Sort (actual rows=5.00 loops=1)
--            Sort Key: ((distinct_collate.a)::text) COLLATE "C"
--            Sort Method: quicksort
--            ->  Result distinct_collate (actual rows=5.00 loops=1)
--                  ->  Unique (actual rows=5.00 loops=1)
--                        ->  Distinct Index Only Scan Backward using distinct_collate_c_idx on distinct_collate (actual rows=5.00 loops=1)
--                              Distinct Keys: distinct_collate.a
--                              Heap Fetches: 0
--   (9 rows)
--   SELECT DISTINCT s.x FROM (SELECT DISTINCT a COLLATE "C" AS x FROM distinct_collate) s ORDER BY 1;
--    x
--    0
--    1
--    2
--    3
--    4
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

DROP TABLE distinct_collate;

-- Regression test for untranslated uniqkeys leaking from subquery paths.
CREATE TABLE distinct_outer(k INT);
CREATE TABLE distinct_inner(a INT);
CREATE INDEX distinct_outer_k_idx ON distinct_outer(k ASC);
CREATE INDEX distinct_inner_a_idx ON distinct_inner(a ASC);

INSERT INTO distinct_outer
  SELECT CASE WHEN i <= 500 THEN 1 ELSE 2 END
  FROM GENERATE_SERIES(1, 1000) AS i;
INSERT INTO distinct_inner
  SELECT i % 3
  FROM GENERATE_SERIES(1, 1000) AS i;
ANALYZE distinct_outer;
ANALYZE distinct_inner;

\set query ':P SELECT DISTINCT o.k FROM distinct_outer o, (SELECT DISTINCT a FROM distinct_inner) s ORDER BY 1;'
\set Pnext :_iter_query
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT o.k FROM distinct_outer o, (SELECT DISTINCT a FROM distinct_inner) s ORDER BY 1;
--                                                                  QUERY PLAN
--    Unique (actual rows=2.00 loops=1)
--      ->  Nested Loop (actual rows=6.00 loops=1)
--            ->  Unique (actual rows=2.00 loops=1)
--                  ->  Distinct Index Only Scan using distinct_outer_k_idx on distinct_outer o (actual rows=2.00 loops=1)
--                        Distinct Keys: o.k
--                        Heap Fetches: 0
--            ->  Materialize (actual rows=3.00 loops=2)
--                  ->  Subquery Scan on s (actual rows=3.00 loops=1)
--                        ->  Unique (actual rows=3.00 loops=1)
--                              ->  Distinct Index Only Scan Backward using distinct_inner_a_idx on distinct_inner (actual rows=3.00 loops=1)
--                                    Distinct Keys: distinct_inner.a
--                                    Heap Fetches: 0
--   (12 rows)
--   SELECT DISTINCT o.k FROM distinct_outer o, (SELECT DISTINCT a FROM distinct_inner) s ORDER BY 1;
--    k
--    1
--    2
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Propagate uniqkeys from a subquery through a cross join.
\set query ':P SELECT DISTINCT o.k, s.a FROM distinct_outer o, (SELECT DISTINCT a FROM distinct_inner) s ORDER BY 1, 2;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Sort -> Incremental Sort.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT o.k, s.a FROM distinct_outer o, (SELECT DISTINCT a FROM distinct_inner) s ORDER BY 1, 2;
--                                                               QUERY PLAN
--    Incremental Sort (actual rows=6.00 loops=1)
--      Sort Key: o.k, distinct_inner.a
--      Presorted Key: o.k
--      Full-sort Groups: 1  Sort Method: quicksort
--      ->  Nested Loop (actual rows=6.00 loops=1)
--            ->  Unique (actual rows=2.00 loops=1)
--                  ->  Distinct Index Only Scan using distinct_outer_k_idx on distinct_outer o (actual rows=2.00 loops=1)
--                        Distinct Keys: o.k
--                        Heap Fetches: 0
--            ->  Materialize (actual rows=3.00 loops=2)
--                  ->  Unique (actual rows=3.00 loops=1)
--                        ->  Distinct Index Only Scan Backward using distinct_inner_a_idx on distinct_inner (actual rows=3.00 loops=1)
--                              Distinct Keys: distinct_inner.a
--                              Heap Fetches: 0
--   (14 rows)
--   SELECT DISTINCT o.k, s.a FROM distinct_outer o, (SELECT DISTINCT a FROM distinct_inner) s ORDER BY 1, 2;
--    k | a
--    1 | 0
--    1 | 1
--    1 | 2
--    2 | 0
--    2 | 1
--    2 | 2
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Propagate uniqkeys from a subquery through an inner join.
\set query ':P SELECT DISTINCT o.k, s.a FROM distinct_outer o, (SELECT DISTINCT a FROM distinct_inner) s WHERE o.k = s.a ORDER BY 1, 2;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Merge Join -> Sort, YB Batched Nested Loop.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((o distinct_inner)) MergeJoin(o distinct_inner) IndexOnlyScan(o distinct_outer_k_idx) IndexOnlyScan(distinct_inner distinct_inner_a_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT o.k, s.a FROM distinct_outer o, (SELECT DISTINCT a FROM distinct_inner) s WHERE o.k = s.a ORDER BY 1, 2;
--                                                      QUERY PLAN
--    YB Batched Nested Loop Join (actual rows=2.00 loops=1)
--      Join Filter: (distinct_inner.a = o.k)
--      Sort Keys: o.k
--      ->  Unique (actual rows=3.00 loops=1)
--            ->  Distinct Index Only Scan using distinct_inner_a_idx on distinct_inner (actual rows=3.00 loops=1)
--                  Distinct Keys: distinct_inner.a
--                  Heap Fetches: 0
--      ->  Unique (actual rows=2.00 loops=1)
--            ->  Distinct Index Only Scan using distinct_outer_k_idx on distinct_outer o (actual rows=2.00 loops=1)
--                  Index Cond: (k = ANY (ARRAY[distinct_inner.a, $1, $2, ..., $1023]))
--                  Distinct Keys: o.k
--                  Heap Fetches: 0
--   (12 rows)
--   SELECT DISTINCT o.k, s.a FROM distinct_outer o, (SELECT DISTINCT a FROM distinct_inner) s WHERE o.k = s.a ORDER BY 1, 2;
--    k | a
--    1 | 1
--    2 | 2
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Handle propagated uniqkeys from the nullable side of a left join.
-- YBTODO: Redundant grouping in this query due to GHI #34714
\set query ':P SELECT DISTINCT o.k, s.a FROM distinct_outer o LEFT JOIN (SELECT DISTINCT a FROM distinct_inner) s ON o.k = s.a AND s.a = 1 ORDER BY 1, 2;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Hash -> Materialize, Nested Loop.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT o.k, s.a FROM distinct_outer o LEFT JOIN (SELECT DISTINCT a FROM distinct_inner) s ON o.k = s.a AND s.a = 1 ORDER BY 1, 2;
--                                                              QUERY PLAN
--    Sort (actual rows=2.00 loops=1)
--      Sort Key: o.k, distinct_inner.a
--      Sort Method: quicksort
--      ->  HashAggregate (actual rows=2.00 loops=1)
--            Group Key: o.k, distinct_inner.a
--            ->  Nested Loop Left Join (actual rows=2.00 loops=1)
--                  Join Filter: (o.k = distinct_inner.a)
--                  Rows Removed by Join Filter: 1
--                  ->  Unique (actual rows=2.00 loops=1)
--                        ->  Distinct Index Only Scan using distinct_outer_k_idx on distinct_outer o (actual rows=2.00 loops=1)
--                              Distinct Keys: o.k
--                              Heap Fetches: 0
--                  ->  Materialize (actual rows=1.00 loops=2)
--                        ->  Unique (actual rows=1.00 loops=1)
--                              ->  Distinct Index Only Scan using distinct_inner_a_idx on distinct_inner (actual rows=1.00 loops=1)
--                                    Index Cond: (a = 1)
--                                    Distinct Keys: distinct_inner.a
--                                    Heap Fetches: 0
--   (18 rows)
--   SELECT DISTINCT o.k, s.a FROM distinct_outer o LEFT JOIN (SELECT DISTINCT a FROM distinct_inner) s ON o.k = s.a AND s.a = 1 ORDER BY 1, 2;
--    k | a
--    1 | 1
--    2 |
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Preserve correct results through a UNION subquery.
\set query ':P SELECT DISTINCT s.x FROM (SELECT k FROM distinct_outer UNION SELECT a FROM distinct_inner) s(x) ORDER BY 1;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Append, HashAggregate, Seq Scan, Sort -> Index Only Scan, Merge Append, Unique.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(distinct_outer) SeqScan(distinct_inner) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT DISTINCT s.x FROM (SELECT k FROM distinct_outer UNION SELECT a FROM distinct_inner) s(x) ORDER BY 1;
--                                                     QUERY PLAN
--    Unique (actual rows=3.00 loops=1)
--      ->  Unique (actual rows=3.00 loops=1)
--            ->  Merge Append (actual rows=2000.00 loops=1)
--                  Sort Key: distinct_outer.k
--                  ->  Index Only Scan using distinct_outer_k_idx on distinct_outer (actual rows=1000.00 loops=1)
--                        Heap Fetches: 0
--                  ->  Index Only Scan using distinct_inner_a_idx on distinct_inner (actual rows=1000.00 loops=1)
--                        Heap Fetches: 0
--   (8 rows)
--   SELECT DISTINCT s.x FROM (SELECT k FROM distinct_outer UNION SELECT a FROM distinct_inner) s(x) ORDER BY 1;
--    x
--    0
--    1
--    2
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

DROP TABLE distinct_outer;
DROP TABLE distinct_inner;

-- Regression test case for GitHub issue #20827

CREATE TABLE t1 (col_int_key int, pad int, primary key(col_int_key asc, pad asc));
INSERT INTO t1 (select 3, i from generate_series(1, 1000) i);
INSERT INTO t1 (select 4, i from generate_series(1, 1000) i);
ANALYZE t1;

CREATE TABLE t2 (pk int, col_int int, primary key(pk asc));
INSERT INTO t2 (SELECT i, i FROM generate_series(1, 1000) i);
ANALYZE t2;

\set Q1 '/*+ Set(enable_mergejoin off) Set(enable_hashjoin off) Set(enable_material off) */'
\set query ':P :Q1 SELECT DISTINCT t2.pk FROM t1 JOIN t2 ON t1.col_int_key = t2.col_int WHERE t2.pk < 5;'
\i :run_query

DROP TABLE t1;
DROP TABLE t2;

-- Regression test for #20893

CREATE TABLE t (k1 INT, k2 INT, PRIMARY KEY(k1 ASC, k2 ASC));

-- Protect against memory corruption bug when not using ANALYZE.
SELECT DISTINCT a1.k1 FROM t a1 RIGHT OUTER JOIN t a2 RIGHT OUTER JOIN t a3
USING (k1) USING (k1) WHERE a2.k1 = 5 AND a3.k1 = 5 GROUP BY a1.k1 ORDER BY a1.k1;

INSERT INTO t (SELECT i%10, i FROM GENERATE_SERIES(1, 10000) AS i);
ANALYZE t;

-- Protect against memory corruption bug when using ANALYZE.
SELECT DISTINCT a1.k1 FROM t a1 RIGHT OUTER JOIN t a2 USING (k1) WHERE a2.k1 = 5 GROUP BY a1.k1 ORDER BY a1.k1;

-- Grouping Sets with distinct.
SELECT DISTINCT t.k1 FROM t GROUP BY GROUPING SETS ((k1), (k1)) ORDER BY k1;

DROP TABLE t;

CREATE TABLE th (h1 INT, r1 INT, PRIMARY KEY(h1 HASH, r1 ASC));

-- Protect against memory corruption bug when using hash partitioned table.
SELECT DISTINCT a1.h1 FROM th a1, th a2, th a3 where a1.h1 < a2.h1 and a2.h1 = a3.h1 and a2.h1 = 5 AND a3.h1 = 5 GROUP BY a1.h1;

DROP TABLE th;
