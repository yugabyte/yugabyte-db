-- TODO(#29196): [plan-regression] 8 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
CREATE TABLE t_10000 (id int PRIMARY KEY, val int);
CREATE TABLE t_1000 (id int PRIMARY KEY, val int);
CREATE TABLE t_100 (id int PRIMARY KEY, val int);
CREATE TABLE t_1000000 (id int PRIMARY KEY, val int);

INSERT INTO t_10000 SELECT i, i FROM (SELECT generate_series(1, 10000) i) t;
INSERT INTO t_1000 SELECT i, i FROM (SELECT generate_series(1, 1000) i) t;
INSERT INTO t_100 SELECT i, i FROM (SELECT generate_series(1, 100) i) t;
INSERT INTO t_1000000 SELECT i, i FROM (SELECT generate_series(1, 1000000) i) t;

CREATE OR REPLACE PROCEDURE update_sizes(t_10000_size int, t_1000_size int, t_100_size int, t_1000000_size int)
LANGUAGE plpgsql
AS $$
BEGIN
    SET yb_non_ddl_txn_for_sys_tables_allowed=1;
    BEGIN
        UPDATE pg_class SET reltuples=t_10000_size WHERE relname='t_10000';
        UPDATE pg_class SET reltuples=t_1000_size WHERE relname='t_1000';
        UPDATE pg_class SET reltuples=t_100_size WHERE relname='t_100';
        UPDATE pg_class SET reltuples=t_1000000_size WHERE relname='t_1000000';
        UPDATE pg_yb_catalog_version SET current_version=current_version+1 WHERE db_oid=1;
    EXCEPTION
        -- Workaround for [#10405], exception clause makes buffers flushed
        WHEN OTHERS THEN
            SET yb_non_ddl_txn_for_sys_tables_allowed=0;
    END;
    SET yb_non_ddl_txn_for_sys_tables_allowed=0;
END;
$$;
-- Updating table sizes enables the query planner to choose appropriate join orders. In other words,
-- the larger table is chosen as the inner table if the larger table fits in memory.
-- In this example, t_1000 is always being chosen as the the inner table because it's larger.
call update_sizes(10000, 1000, 100, 1000000);
-- Executing a sleep for a small amount of time for the size changes to be reflected.
select pg_sleep(1);
EXPLAIN (COSTS false) SELECT * FROM t_1000, t_100 WHERE t_1000.id = t_100.id;
EXPLAIN (COSTS false) SELECT * FROM t_100, t_1000 WHERE t_100.id = t_1000.id;
EXPLAIN (COSTS false) SELECT * FROM t_10000, t_1000000 WHERE t_10000.id = t_1000000.id;
EXPLAIN (COSTS false) SELECT * FROM t_1000000, t_10000 WHERE t_1000000.id = t_10000.id;
-- Here we, reset the table size to -1. In this situation, query planner is unaware of table sizes
-- Hence, it will choose the inner table based on the order in which it appears in the query
-- irrespective of the actual size.
call update_sizes(-1, -1, -1, -1);
select pg_sleep(1);
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan, YB Batched Nested Loop -> Hash, Hash Join, Seq Scan. Index t_100_pkey is no longer used.
-- Output with yb_enable_cbo = on:
--                QUERY PLAN
--    Hash Join
--      Hash Cond: (t_1000.id = t_100.id)
--      ->  Seq Scan on t_1000
--      ->  Hash
--            ->  Seq Scan on t_100
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS false) SELECT * FROM t_1000, t_100 WHERE t_1000.id = t_100.id;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan, YB Batched Nested Loop -> Hash, Hash Join, Seq Scan. Index t_1000_pkey is no longer used.
-- Output with yb_enable_cbo = on:
--                QUERY PLAN
--    Hash Join
--      Hash Cond: (t_100.id = t_1000.id)
--      ->  Seq Scan on t_100
--      ->  Hash
--            ->  Seq Scan on t_1000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS false) SELECT * FROM t_100, t_1000 WHERE t_100.id = t_1000.id;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan, YB Batched Nested Loop -> Hash, Hash Join, Seq Scan. Index t_1000000_pkey is no longer used.
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Hash Join
--      Hash Cond: (t_10000.id = t_1000000.id)
--      ->  Seq Scan on t_10000
--      ->  Hash
--            ->  Seq Scan on t_1000000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS false) SELECT * FROM t_10000, t_1000000 WHERE t_10000.id = t_1000000.id;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan, YB Batched Nested Loop -> Hash, Hash Join, Seq Scan. Index t_10000_pkey is no longer used.
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Hash Join
--      Hash Cond: (t_1000000.id = t_10000.id)
--      ->  Seq Scan on t_1000000
--      ->  Hash
--            ->  Seq Scan on t_10000
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS false) SELECT * FROM t_1000000, t_10000 WHERE t_1000000.id = t_10000.id;
RESET yb_enable_cbo;
-- Updating table sizes arranges join orders based on table sizes. Updating costs enables the query
-- planner to prioritize NestedLoop vs HashJoins during different occasions based on the size of
-- the tables. In the second example, due to varying sizes of the table, the join order changes.
-- The query planner tries to optimize the join by prioritizing joining smaller tables with larger
-- tables. In this example, it joins t_1000 and t_100 and then subsequently joins the result with
-- t_10000. However, when table sizes are unknown, it joins t_1000 and t_10000 and its resultant
-- with t_100.
call update_sizes(10000, 1000, 100, 1000000);
select pg_sleep(1);
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: YB Batched Nested Loop -> Nested Loop.
-- Output with yb_enable_cbo = on:
--                                     QUERY PLAN
--    Nested Loop
--      ->  YB Batched Nested Loop Join
--            Join Filter: (t4.id = t2.id)
--            ->  YB Batched Nested Loop Join
--                  Join Filter: (t1.id = t4.id)
--                  ->  Seq Scan on t_100 t1
--                  ->  Index Scan using t_1000000_pkey on t_1000000 t4
--                        Index Cond: (id = ANY (ARRAY[t1.id, $1, $2, ..., $1023]))
--            ->  Index Scan using t_1000_pkey on t_1000 t2
--                  Index Cond: (id = ANY (ARRAY[t1.id, $1025, $1026, ..., $2047]))
--      ->  Index Scan using t_10000_pkey on t_10000 t3
--            Index Cond: (id = t4.id)
--   (12 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS false) SELECT * FROM t_1000000 t4 INNER JOIN t_100 t1 ON t4.id = t1.id
                                                 INNER JOIN t_1000 t2 ON t1.id = t2.id
                                                 INNER JOIN t_10000 t3 ON t2.id = t3.id;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                  QUERY PLAN
--    Hash Join
--      Hash Cond: (t2.val = t1.val)
--      ->  YB Batched Nested Loop Join
--            Join Filter: (t2.id = t3.id)
--            ->  Seq Scan on t_1000 t2
--            ->  Index Scan using t_10000_pkey on t_10000 t3
--                  Index Cond: (id = ANY (ARRAY[t2.id, $1, $2, ..., $1023]))
--                  Storage Filter: (id < 10)
--      ->  Hash
--            ->  Seq Scan on t_100 t1
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS false) SELECT * FROM t_10000 t3 INNER JOIN t_1000 t2 ON t3.id = t2.id
                                               INNER JOIN t_100 t1 ON t2.val = t1.val
                                               WHERE t3.id < 10;
RESET yb_enable_cbo;
call update_sizes(-1, -1, -1, -1);
select pg_sleep(1);
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan, YB Batched Nested Loop -> Hash, Hash Join, Seq Scan. Index t_100_pkey, t_1000_pkey, t_10000_pkey is no longer used.
-- Output with yb_enable_cbo = on:
--                     QUERY PLAN
--    Hash Join
--      Hash Cond: (t4.id = t3.id)
--      ->  Hash Join
--            Hash Cond: (t4.id = t2.id)
--            ->  Hash Join
--                  Hash Cond: (t4.id = t1.id)
--                  ->  Seq Scan on t_1000000 t4
--                  ->  Hash
--                        ->  Seq Scan on t_100 t1
--            ->  Hash
--                  ->  Seq Scan on t_1000 t2
--      ->  Hash
--            ->  Seq Scan on t_10000 t3
--   (13 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS false) SELECT * FROM t_1000000 t4 INNER JOIN t_100 t1 ON t4.id = t1.id
                                                 INNER JOIN t_1000 t2 ON t1.id = t2.id
                                                 INNER JOIN t_10000 t3 ON t2.id = t3.id;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Merge Join, Sort -> Hash, Hash Join.
-- Output with yb_enable_cbo = on:
--                                     QUERY PLAN
--    Hash Join
--      Hash Cond: (t1.val = t2.val)
--      ->  Seq Scan on t_100 t1
--      ->  Hash
--            ->  YB Batched Nested Loop Join
--                  Join Filter: (t2.id = t3.id)
--                  ->  Seq Scan on t_10000 t3
--                        Storage Filter: (id < 10)
--                  ->  Index Scan using t_1000_pkey on t_1000 t2
--                        Index Cond: (id = ANY (ARRAY[t3.id, $1, $2, ..., $1023]))
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS false) SELECT * FROM t_10000 t3 INNER JOIN t_1000 t2 ON t3.id = t2.id
                                               INNER JOIN t_100 t1 ON t2.val = t1.val
                                               WHERE t3.id < 10;
RESET yb_enable_cbo;
