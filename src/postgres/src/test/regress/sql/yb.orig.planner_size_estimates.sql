-- TODO(#29196): [plan-regression] 6 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
CREATE TABLE s_10000 (id int, r int, val1 int, val2 int, val3 int, val4 int, PRIMARY KEY (id, r));
CREATE TABLE s_1000 (id int PRIMARY KEY, val int);
CREATE TABLE s_100 (id int PRIMARY KEY, val int);

INSERT INTO s_10000 SELECT i, i, i, i % 1000, i % 100, i % 10 FROM (SELECT generate_series(1, 10000) i) t;
INSERT INTO s_1000 SELECT i, i FROM (SELECT generate_series(1, 1000) i) t;
INSERT INTO s_100 SELECT i, i FROM (SELECT generate_series(1, 100) i) t;

SET yb_enable_optimizer_statistics = FALSE;

ANALYZE;
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/planner_size_estimates_cmds.sql'
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index s_10000_val3 is no longer used.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT * FROM s_10000;
--                                              QUERY PLAN
--    Seq Scan on s_10000  (cost=102.31..1014.10 rows=10000 width=24) (actual rows=10000.00 loops=1)
--   (1 row)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT * FROM s_1000;
--                                          QUERY PLAN
--    Seq Scan on s_1000  (cost=86.15..86.15 rows=1000 width=8) (actual rows=1000.00 loops=1)
--   (1 row)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT * FROM s_100;
--                                         QUERY PLAN
--    Seq Scan on s_100  (cost=27.53..27.53 rows=100 width=8) (actual rows=100.00 loops=1)
--   (1 row)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val1 FROM s_10000 WHERE val1 <= 4000;
--                                            QUERY PLAN
--    Seq Scan on s_10000  (cost=176.92..704.69 rows=4000 width=4) (actual rows=4000.00 loops=1)
--      Storage Filter: (val1 <= 4000)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val FROM s_1000  WHERE val <= 4000;
--                                          QUERY PLAN
--    Seq Scan on s_1000  (cost=84.84..84.84 rows=1000 width=4) (actual rows=1000.00 loops=1)
--      Storage Filter: (val <= 4000)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val FROM s_100   WHERE val <= 4000;
--                                         QUERY PLAN
--    Seq Scan on s_100  (cost=27.39..27.39 rows=100 width=4) (actual rows=100.00 loops=1)
--      Storage Filter: (val <= 4000)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val1 FROM s_10000 WHERE val1 <= 40;
--                                          QUERY PLAN
--    Seq Scan on s_10000  (cost=629.18..629.18 rows=40 width=4) (actual rows=40.00 loops=1)
--      Storage Filter: (val1 <= 40)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val FROM s_1000  WHERE val <= 40;
--                                        QUERY PLAN
--    Seq Scan on s_1000  (cost=81.17..81.17 rows=40 width=4) (actual rows=40.00 loops=1)
--      Storage Filter: (val <= 40)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val FROM s_100   WHERE val <= 40;
--                                        QUERY PLAN
--    Seq Scan on s_100  (cost=27.16..27.16 rows=39 width=4) (actual rows=40.00 loops=1)
--      Storage Filter: (val <= 40)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val1 FROM s_10000 WHERE val1 <= 40 AND val1 > 20;
--                                          QUERY PLAN
--    Seq Scan on s_10000  (cost=654.11..654.11 rows=20 width=4) (actual rows=20.00 loops=1)
--      Storage Filter: ((val1 <= 40) AND (val1 > 20))
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val1 FROM s_10000 WHERE val1 <= 40 AND val1 > 20 AND val1 > 10;
--                                          QUERY PLAN
--    Seq Scan on s_10000  (cost=679.11..679.11 rows=20 width=4) (actual rows=20.00 loops=1)
--      Storage Filter: ((val1 <= 40) AND (val1 > 20) AND (val1 > 10))
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT id FROM s_10000 WHERE id <= 4000;
--                                            QUERY PLAN
--    Seq Scan on s_10000  (cost=176.92..704.69 rows=4000 width=4) (actual rows=4000.00 loops=1)
--      Storage Filter: (id <= 4000)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT id FROM s_1000  WHERE id <= 4000;
--                                          QUERY PLAN
--    Seq Scan on s_1000  (cost=84.84..84.84 rows=1000 width=4) (actual rows=1000.00 loops=1)
--   ... (98 more lines)
SET yb_enable_cbo = legacy_mode;
\i :filename
RESET yb_enable_cbo;

-- When we have table statistics enabled, we use Postgres's selectivity functions to estimate how
-- many rows a relation will return, taking into account the supplied constraints.
SET yb_enable_optimizer_statistics = TRUE;

-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT * FROM s_10000;
--                                              QUERY PLAN
--    Seq Scan on s_10000  (cost=102.31..1014.10 rows=10000 width=24) (actual rows=10000.00 loops=1)
--   (1 row)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT * FROM s_1000;
--                                          QUERY PLAN
--    Seq Scan on s_1000  (cost=86.15..86.15 rows=1000 width=8) (actual rows=1000.00 loops=1)
--   (1 row)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT * FROM s_100;
--                                         QUERY PLAN
--    Seq Scan on s_100  (cost=27.53..27.53 rows=100 width=8) (actual rows=100.00 loops=1)
--   (1 row)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val1 FROM s_10000 WHERE val1 <= 4000;
--                                            QUERY PLAN
--    Seq Scan on s_10000  (cost=176.92..704.69 rows=4000 width=4) (actual rows=4000.00 loops=1)
--      Storage Filter: (val1 <= 4000)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val FROM s_1000  WHERE val <= 4000;
--                                          QUERY PLAN
--    Seq Scan on s_1000  (cost=84.84..84.84 rows=1000 width=4) (actual rows=1000.00 loops=1)
--      Storage Filter: (val <= 4000)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val FROM s_100   WHERE val <= 4000;
--                                         QUERY PLAN
--    Seq Scan on s_100  (cost=27.39..27.39 rows=100 width=4) (actual rows=100.00 loops=1)
--      Storage Filter: (val <= 4000)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val1 FROM s_10000 WHERE val1 <= 40;
--                                          QUERY PLAN
--    Seq Scan on s_10000  (cost=629.18..629.18 rows=40 width=4) (actual rows=40.00 loops=1)
--      Storage Filter: (val1 <= 40)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val FROM s_1000  WHERE val <= 40;
--                                        QUERY PLAN
--    Seq Scan on s_1000  (cost=81.17..81.17 rows=40 width=4) (actual rows=40.00 loops=1)
--      Storage Filter: (val <= 40)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val FROM s_100   WHERE val <= 40;
--                                        QUERY PLAN
--    Seq Scan on s_100  (cost=27.16..27.16 rows=39 width=4) (actual rows=40.00 loops=1)
--      Storage Filter: (val <= 40)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val1 FROM s_10000 WHERE val1 <= 40 AND val1 > 20;
--                                          QUERY PLAN
--    Seq Scan on s_10000  (cost=654.11..654.11 rows=20 width=4) (actual rows=20.00 loops=1)
--      Storage Filter: ((val1 <= 40) AND (val1 > 20))
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT val1 FROM s_10000 WHERE val1 <= 40 AND val1 > 20 AND val1 > 10;
--                                          QUERY PLAN
--    Seq Scan on s_10000  (cost=679.11..679.11 rows=20 width=4) (actual rows=20.00 loops=1)
--      Storage Filter: ((val1 <= 40) AND (val1 > 20) AND (val1 > 10))
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT id FROM s_10000 WHERE id <= 4000;
--                                            QUERY PLAN
--    Seq Scan on s_10000  (cost=176.92..704.69 rows=4000 width=4) (actual rows=4000.00 loops=1)
--      Storage Filter: (id <= 4000)
--   (2 rows)
--   EXPLAIN (ANALYZE, SUMMARY off, TIMING off) SELECT id FROM s_1000  WHERE id <= 4000;
--                                          QUERY PLAN
--    Seq Scan on s_1000  (cost=84.84..84.84 rows=1000 width=4) (actual rows=1000.00 loops=1)
--   ... (98 more lines)
-- The test sets yb_enable_optimizer_statistics = TRUE above. The legacy mode for that is legacy_stats_mode.
SET yb_enable_cbo = legacy_stats_mode;
\i :filename
RESET yb_enable_cbo;

-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                            QUERY PLAN
--    Seq Scan on s_10000  (cost=629.06..629.06 rows=1 width=24)
--      Storage Filter: (val1 < '-100000'::integer)
--   (2 rows)
-- The test sets yb_enable_optimizer_statistics = TRUE above. The legacy mode for that is legacy_stats_mode.
SET yb_enable_cbo = legacy_stats_mode;
EXPLAIN SELECT * FROM s_10000 WHERE val1 < -100000;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                            QUERY PLAN
--    Seq Scan on s_10000  (cost=629.06..629.06 rows=1 width=24)
--      Storage Filter: (id < '-100000'::integer)
--   (2 rows)
-- The test sets yb_enable_optimizer_statistics = TRUE above. The legacy mode for that is legacy_stats_mode.
SET yb_enable_cbo = legacy_stats_mode;
EXPLAIN SELECT * FROM s_10000 WHERE id < -100000;
RESET yb_enable_cbo;
SET enable_indexscan = FALSE;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                            QUERY PLAN
--    Seq Scan on s_10000  (cost=629.06..629.06 rows=1 width=24)
--      Storage Filter: (val1 < '-100000'::integer)
--   (2 rows)
-- The test sets yb_enable_optimizer_statistics = TRUE above. The legacy mode for that is legacy_stats_mode.
SET yb_enable_cbo = legacy_stats_mode;
EXPLAIN SELECT * FROM s_10000 WHERE val1 < -100000;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                            QUERY PLAN
--    Seq Scan on s_10000  (cost=629.06..629.06 rows=1 width=24)
--      Storage Filter: (id < '-100000'::integer)
--   (2 rows)
-- The test sets yb_enable_optimizer_statistics = TRUE above. The legacy mode for that is legacy_stats_mode.
SET yb_enable_cbo = legacy_stats_mode;
EXPLAIN SELECT * FROM s_10000 WHERE id < -100000;
RESET yb_enable_cbo;
