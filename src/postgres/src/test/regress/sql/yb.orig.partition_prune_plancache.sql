-- TODO(#29196): [plan-regression] 17 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
-- Test Setup.
-- Create a range-partitioning hierarchy with multiple keys and default partitions.
CREATE TABLE rp (a int, b int, c varchar, d text, PRIMARY KEY(a,b,c)) PARTITION BY RANGE(a);
CREATE TABLE rp_p1 PARTITION OF rp FOR VALUES FROM (0) TO (100);
CREATE TABLE rp_sub PARTITION OF rp FOR VALUES FROM (100) TO (200) PARTITION BY RANGE (b, c);
CREATE TABLE rp_p2 PARTITION OF rp_sub FOR VALUES FROM (0, 'a') TO (100, 'j');
CREATE TABLE rp_p3 PARTITION OF rp_sub DEFAULT;

-- Create a list-partitioning hierarchy with multiple keys, NULL partitions and default partitions.
CREATE TABLE lp (a int, b int, c varchar, d text) PARTITION BY LIST(a);
CREATE INDEX ON lp(a);
CREATE TABLE lp_p1 PARTITION OF lp FOR VALUES IN (0, 1, 2, 3, 4, 5);
CREATE TABLE lp_sub PARTITION OF lp FOR VALUES IN (6, 7, 8, 9, 10) PARTITION BY LIST (b);
CREATE TABLE lp_p2 PARTITION OF lp_sub FOR VALUES IN (null);
CREATE TABLE lp_p3 PARTITION OF lp_sub FOR VALUES IN (1, 2);

-- Create a non-partitioned table.
CREATE TABLE np (a int, b int, c varchar, d text);

-- Set the number of times custom plans are chosen over generic plans unconditionally.
-- This means that the first time a prepared statement is executed, it will always be
-- executed with a custom plan. Cost comparison between custom and generic plans will
-- take effect at the second invocation.
SET yb_test_planner_custom_plan_threshold=1;

-- Note: The presence of actual values provided to the bound parameters in EXPLAIN
-- output indicates a custom plan. The presence of symbols like '$1' in the EXPLAIN
-- output indicates that a generic plan was chosen.
-- SELECT query where one of the partition key values is a bound parameter and the other is
-- not a bound parameter.
PREPARE t1(int) AS SELECT * FROM rp WHERE a=$1 AND b=3 AND c='1';
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                      QUERY PLAN
--    Index Scan using rp_p1_pkey on rp_p1 rp_1  (cost=21.12..21.12 rows=1 width=72)
--      Index Cond: ((a = 1) AND (b = 3) AND ((c)::text = '1'::text))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t1(1);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                      QUERY PLAN
--    Index Scan using rp_p1_pkey on rp_p1 rp_1  (cost=21.12..21.12 rows=1 width=72)
--      Index Cond: ((a = 1) AND (b = 3) AND ((c)::text = '1'::text))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t1(1);
RESET yb_enable_cbo;

-- Turn off favoring custom plan over generic plan based on partition pruning.
SET yb_planner_custom_plan_for_partition_pruning=false;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan no longer has Append.
-- Output with yb_enable_cbo = on:
--                                      QUERY PLAN
--    Index Scan using rp_p1_pkey on rp_p1 rp_1  (cost=21.12..21.12 rows=1 width=72)
--      Index Cond: ((a = 1) AND (b = 3) AND ((c)::text = '1'::text))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t1(1);
RESET yb_enable_cbo;

-- Turn it back on.
SET yb_planner_custom_plan_for_partition_pruning=true;

-- UPDATE list partitioned table using a JOIN with a non-partitioned table.
PREPARE t2(int) AS UPDATE np SET d = 1 FROM lp WHERE lp.a = np.a AND lp.a = $1;
EXPLAIN(COSTS OFF) EXECUTE t2(1);
EXPLAIN(COSTS OFF) EXECUTE t2(1);

-- DELETE range partitioned table using a JOIN with a non-partitioned table.
PREPARE t3(int) AS DELETE FROM rp USING np WHERE rp.a = np.a AND rp.a = $1;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                            QUERY PLAN
--    Delete on rp  (cost=104.32..104.64 rows=0 width=0)
--      Delete on rp_p1 rp_1
--      ->  Nested Loop  (cost=104.32..104.64 rows=25 width=68)
--            ->  Index Scan using rp_p1_pkey on rp_p1 rp_1  (cost=21.17..21.17 rows=5 width=40)
--                  Index Cond: (a = 1)
--            ->  Materialize  (cost=83.15..83.18 rows=5 width=36)
--                  ->  Seq Scan on np  (cost=83.15..83.15 rows=5 width=36)
--                        Storage Filter: (a = 1)
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t3(1);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                            QUERY PLAN
--    Delete on rp  (cost=104.32..104.64 rows=0 width=0)
--      Delete on rp_p1 rp_1
--      ->  Nested Loop  (cost=104.32..104.64 rows=25 width=68)
--            ->  Index Scan using rp_p1_pkey on rp_p1 rp_1  (cost=21.17..21.17 rows=5 width=40)
--                  Index Cond: (a = 1)
--            ->  Materialize  (cost=83.15..83.18 rows=5 width=36)
--                  ->  Seq Scan on np  (cost=83.15..83.15 rows=5 width=36)
--                        Storage Filter: (a = 1)
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t3(1);
RESET yb_enable_cbo;

-- Subquery test where the outer query has a partition key as a bound parameter.
PREPARE t4 AS SELECT * FROM rp WHERE rp.a = $1 AND rp.b IN (SELECT b FROM np WHERE a < 5) ;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Hash Join, HashAggregate -> Hash.
-- Output with yb_enable_cbo = on:
--                                            QUERY PLAN
--    Hash Right Semi Join  (cost=104.50..105.83 rows=2 width=72)
--      Hash Cond: (np.b = rp_1.b)
--      ->  Seq Scan on np  (cost=83.28..83.28 rows=333 width=4)
--            Storage Filter: (a < 5)
--      ->  Hash  (cost=21.17..21.17 rows=5 width=72)
--            ->  Index Scan using rp_p1_pkey on rp_p1 rp_1  (cost=21.17..21.17 rows=5 width=72)
--                  Index Cond: (a = 1)
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t4(1);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Hash Join, HashAggregate -> Hash.
-- Output with yb_enable_cbo = on:
--                                            QUERY PLAN
--    Hash Right Semi Join  (cost=104.50..105.83 rows=2 width=72)
--      Hash Cond: (np.b = rp_1.b)
--      ->  Seq Scan on np  (cost=83.28..83.28 rows=333 width=4)
--            Storage Filter: (a < 5)
--      ->  Hash  (cost=21.17..21.17 rows=5 width=72)
--            ->  Index Scan using rp_p1_pkey on rp_p1 rp_1  (cost=21.17..21.17 rows=5 width=72)
--                  Index Cond: (a = 1)
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t4(1);
RESET yb_enable_cbo;

-- Subquery test whether the inner query has a partition key as a bound parameter.
PREPARE t5(int) AS SELECT * FROM np WHERE np.a = 1 AND np.b IN (SELECT b FROM lp WHERE a=$1 AND c='1');
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                            QUERY PLAN
--    Hash Semi Join  (cost=131.38..131.39 rows=1 width=72)
--      Hash Cond: (np.b = lp_1.b)
--      ->  Seq Scan on np  (cost=83.10..83.10 rows=5 width=72)
--            Storage Filter: (a = 1)
--      ->  Hash  (cost=48.27..48.27 rows=1 width=4)
--            ->  Index Scan using lp_p1_a_idx on lp_p1 lp_1  (cost=48.27..48.27 rows=1 width=4)
--                  Index Cond: (a = 1)
--                  Storage Filter: ((c)::text = '1'::text)
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t5(1);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                            QUERY PLAN
--    Hash Semi Join  (cost=131.38..131.39 rows=1 width=72)
--      Hash Cond: (np.b = lp_1.b)
--      ->  Seq Scan on np  (cost=83.10..83.10 rows=5 width=72)
--            Storage Filter: (a = 1)
--      ->  Hash  (cost=48.27..48.27 rows=1 width=4)
--            ->  Index Scan using lp_p1_a_idx on lp_p1 lp_1  (cost=48.27..48.27 rows=1 width=4)
--                  Index Cond: (a = 1)
--                  Storage Filter: ((c)::text = '1'::text)
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t5(1);
RESET yb_enable_cbo;

-- CTE on partitioned tables.
PREPARE t6(int) AS
WITH x AS (UPDATE lp SET d=1 WHERE a = $1 returning a, b, c, d)
SELECT * FROM rp INNER JOIN x ON rp.a = x.a;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Hash, Hash Join, Seq Scan -> Index Scan, YB Batched Nested Loop.
-- Output with yb_enable_cbo = on:
--                                              QUERY PLAN
--    YB Batched Nested Loop Join  (cost=69.96..113.47 rows=75 width=144)
--      Join Filter: (x.a = rp.a)
--      CTE x
--        ->  Update on lp  (cost=48.30..48.30 rows=5 width=100)
--              Update on lp_p1 lp_1
--              ->  Index Scan using lp_p1_a_idx on lp_p1 lp_1  (cost=48.30..48.30 rows=5 width=100)
--                    Index Cond: (a = 1)
--      ->  CTE Scan on x  (cost=0.00..0.10 rows=5 width=72)
--      ->  Append  (cost=21.57..65.07 rows=75 width=72)
--            ->  Index Scan using rp_p1_pkey on rp_p1 rp_1  (cost=21.57..21.57 rows=25 width=72)
--                  Index Cond: (a = ANY (ARRAY[x.a, $3, $4, ..., $1025]))
--            ->  Index Scan using rp_p2_pkey on rp_p2 rp_3  (cost=21.57..21.57 rows=25 width=72)
--                  Index Cond: (a = ANY (ARRAY[x.a, $3, $4, ..., $1025]))
--            ->  Index Scan using rp_p3_pkey on rp_p3 rp_4  (cost=21.57..21.57 rows=25 width=72)
--                  Index Cond: (a = ANY (ARRAY[x.a, $3, $4, ..., $1025]))
--   (15 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t6(1);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Hash, Hash Join, Seq Scan -> Index Scan, YB Batched Nested Loop.
-- Output with yb_enable_cbo = on:
--                                              QUERY PLAN
--    YB Batched Nested Loop Join  (cost=69.96..113.47 rows=75 width=144)
--      Join Filter: (x.a = rp.a)
--      CTE x
--        ->  Update on lp  (cost=48.30..48.30 rows=5 width=100)
--              Update on lp_p1 lp_1
--              ->  Index Scan using lp_p1_a_idx on lp_p1 lp_1  (cost=48.30..48.30 rows=5 width=100)
--                    Index Cond: (a = 1)
--      ->  CTE Scan on x  (cost=0.00..0.10 rows=5 width=72)
--      ->  Append  (cost=21.57..65.07 rows=75 width=72)
--            ->  Index Scan using rp_p1_pkey on rp_p1 rp_1  (cost=21.57..21.57 rows=25 width=72)
--                  Index Cond: (a = ANY (ARRAY[x.a, $3, $4, ..., $1025]))
--            ->  Index Scan using rp_p2_pkey on rp_p2 rp_3  (cost=21.57..21.57 rows=25 width=72)
--                  Index Cond: (a = ANY (ARRAY[x.a, $3, $4, ..., $1025]))
--            ->  Index Scan using rp_p3_pkey on rp_p3 rp_4  (cost=21.57..21.57 rows=25 width=72)
--                  Index Cond: (a = ANY (ARRAY[x.a, $3, $4, ..., $1025]))
--   (15 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t6(1);
RESET yb_enable_cbo;

-- Generic plan must be chosen for SELECTs/UPDATEs/DELETEs if the number of partitions
-- pruned by generic plan is equal to that of custom plan.
PREPARE t7(char) AS SELECT * FROM rp WHERE a=1 AND b=1 AND c=$1;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                      QUERY PLAN
--    Index Scan using rp_p1_pkey on rp_p1 rp_1  (cost=21.17..21.17 rows=1 width=72)
--      Index Cond: ((a = 1) AND (b = 1))
--      Storage Filter: ((c)::bpchar = 'a'::bpchar)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t7('a');
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                      QUERY PLAN
--    Index Scan using rp_p1_pkey on rp_p1 rp_1  (cost=21.17..21.17 rows=1 width=72)
--      Index Cond: ((a = 1) AND (b = 1))
--      Storage Filter: ((c)::bpchar = $1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t7('a');
RESET yb_enable_cbo;

PREPARE t8(char) AS UPDATE lp SET d=3 WHERE a=1 AND b=1 AND c=$1;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                          QUERY PLAN
--    Update on lp  (cost=48.31..48.31 rows=0 width=0)
--      Update on lp_p1 lp_1
--      ->  Index Scan using lp_p1_a_idx on lp_p1 lp_1  (cost=48.31..48.31 rows=1 width=100)
--            Index Cond: (a = 1)
--            Storage Filter: ((b = 1) AND ((c)::bpchar = 'a'::bpchar))
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t8('a');
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                          QUERY PLAN
--    Update on lp  (cost=48.31..48.31 rows=0 width=0)
--      Update on lp_p1 lp_1
--      ->  Index Scan using lp_p1_a_idx on lp_p1 lp_1  (cost=48.31..48.31 rows=1 width=100)
--            Index Cond: (a = 1)
--            Storage Filter: ((b = 1) AND ((c)::bpchar = $1))
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t8('a');
RESET yb_enable_cbo;

PREPARE t9(int) AS DELETE FROM np WHERE a < $1;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                            QUERY PLAN
--    Delete on np  (cost=91.41..91.41 rows=0 width=0)
--      ->  Seq Scan on np  (cost=91.41..91.41 rows=333 width=32)
--            Storage Filter: (a < 1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t9(1);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                            QUERY PLAN
--    Delete on np  (cost=91.41..91.41 rows=0 width=0)
--      ->  Seq Scan on np  (cost=91.41..91.41 rows=333 width=32)
--            Storage Filter: (a < $1)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN EXECUTE t9(1);
RESET yb_enable_cbo;
