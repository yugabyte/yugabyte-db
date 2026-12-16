-- TODO(#29196): [plan-regression] 1 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
-- Test null non-hash scan key

-- the test tables are created in yb.orig.index_scan_null_create

SET client_min_messages=error;

DROP INDEX IF EXISTS i_nulltest_a;
CREATE INDEX i_nulltest_a ON nulltest (a ASC);

DROP INDEX IF EXISTS i_nulltest_ba;
CREATE INDEX i_nulltest_ba ON nulltest (b ASC, a ASC);

\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/index_scan_null_queries.sql'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Materialize.
-- Output with yb_enable_cbo = on:
--   -- Queries for the null scan key tests
--   \getenv abs_srcdir PG_ABS_SRCDIR
--   \i :filename
--   SET client_min_messages = DEBUG1;
--   SET yb_bnl_batch_size to 1;
--   -- Should return empty results (actual rows=0)
--   -- The plans should not show any "Recheck"
--   :query
--                                        QUERY PLAN
--    Nested Loop (actual rows=0.00 loops=1)
--      Join Filter: (t2.x = t1.a)
--      Rows Removed by Join Filter: 4
--      ->  Seq Scan on nulltest2 t2 (actual rows=1.00 loops=1)
--            Storage Table Read Requests: 1
--            Storage Table Read Ops: 3
--            Storage Table Rows Scanned: 1
--      ->  Materialize (actual rows=4.00 loops=1)
--            ->  Index Scan using i_nulltest_a on nulltest t1 (actual rows=4.00 loops=1)
--                  Storage Table Read Requests: 1
--                  Storage Table Read Ops: 3
--                  Storage Table Rows Scanned: 4
--                  Storage Index Read Requests: 1
--                  Storage Index Read Ops: 1
--                  Storage Index Rows Scanned: 4
--   (15 rows)
--   :query
--   DEBUG:  rehashing catalog cache id 13 for pg_opclass; 65 tups, 32 buckets
--   DEBUG:  skipping a scan due to unsatisfiable condition
--                                     QUERY PLAN
--    Nested Loop (actual rows=0.00 loops=1)
--      ->  Seq Scan on nulltest2 t2 (actual rows=1.00 loops=1)
--            Storage Table Read Requests: 1
--            Storage Table Read Ops: 3
--            Storage Table Rows Scanned: 1
--      ->  Index Scan using i_nulltest_a on nulltest t1 (actual rows=0.00 loops=1)
--            Index Cond: (a <= t2.x)
--   (7 rows)
--   :query
--   DEBUG:  skipping a scan due to unsatisfiable condition
--                                     QUERY PLAN
--    Nested Loop (actual rows=0.00 loops=1)
--      ->  Seq Scan on nulltest2 t2 (actual rows=1.00 loops=1)
--            Storage Table Read Requests: 1
--            Storage Table Read Ops: 3
--            Storage Table Rows Scanned: 1
--      ->  Index Scan using i_nulltest_a on nulltest t1 (actual rows=0.00 loops=1)
--            Index Cond: ((a >= t2.x) AND (a <= (t2.x + 2)))
--   (7 rows)
--   :query
--                                         QUERY PLAN
--    Nested Loop (actual rows=0.00 loops=1)
--      Join Filter: ((t2.x = t1.a) AND (t2.y = t1.b))
--      Rows Removed by Join Filter: 4
--      ->  Seq Scan on nulltest2 t2 (actual rows=1.00 loops=1)
--            Storage Table Read Requests: 1
--            Storage Table Read Ops: 3
--            Storage Table Rows Scanned: 1
--      ->  Materialize (actual rows=4.00 loops=1)
--            ->  Index Scan using i_nulltest_ba on nulltest t1 (actual rows=4.00 loops=1)
--                  Storage Table Read Requests: 1
--   ... (125 more lines)
SET yb_enable_cbo = legacy_mode;
\i :filename
RESET yb_enable_cbo;
