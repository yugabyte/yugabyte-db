-- TODO(#29196): [plan-regression] 1 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
--
-- Test disabling YB Bitmap Scans
--
-- for each combination of yb_enable_bitmapscan and enable_bitmapscan, try
--  1. a case where the planner chooses bitmap scans
--  2. a case where we tell the planner to use bitmap scans
--
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename

CREATE TABLE test_disable(a int, b int);
CREATE INDEX ON test_disable(a ASC);
CREATE INDEX ON test_disable(b ASC);

CREATE TEMP TABLE tmp_test_disable(a int, b int);
CREATE INDEX ON tmp_test_disable(a ASC);
CREATE INDEX ON tmp_test_disable(b ASC);

\set P1 'test_disable'
\set P2 'tmp_test_disable'
\set Q1
\set Q2 ':hint'
\set bitmap_hint_from_P :abs_srcdir '/yb_commands/bitmap_hint_from_P.sql'
SELECT $$EXPLAIN (COSTS OFF) :Q SELECT * FROM :P WHERE a < 5 OR b < 5;$$ AS query \gset

SET yb_enable_bitmapscan = true;
SET enable_bitmapscan = true;
\set Pnext :bitmap_hint_from_P
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan has more Seq Scan nodes.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF)  SELECT * FROM test_disable WHERE a < 5 OR b < 5;
--                  QUERY PLAN
--    Seq Scan on test_disable
--      Storage Filter: ((a < 5) OR (b < 5))
--   (2 rows)
--   EXPLAIN (COSTS OFF) /*+BitmapScan(test_disable)*/ SELECT * FROM test_disable WHERE a < 5 OR b < 5;
--                        QUERY PLAN
--    YB Bitmap Table Scan on test_disable
--      ->  BitmapOr
--            ->  Bitmap Index Scan on test_disable_a_idx
--                  Index Cond: (a < 5)
--            ->  Bitmap Index Scan on test_disable_b_idx
--                  Index Cond: (b < 5)
--   (6 rows)
--   EXPLAIN (COSTS OFF)  SELECT * FROM tmp_test_disable WHERE a < 5 OR b < 5;
--              QUERY PLAN
--    Seq Scan on tmp_test_disable
--      Filter: ((a < 5) OR (b < 5))
--   (2 rows)
--   EXPLAIN (COSTS OFF) /*+BitmapScan(tmp_test_disable)*/ SELECT * FROM tmp_test_disable WHERE a < 5 OR b < 5;
--                          QUERY PLAN
--    Bitmap Heap Scan on tmp_test_disable
--      Recheck Cond: ((a < 5) OR (b < 5))
--      ->  BitmapOr
--            ->  Bitmap Index Scan on tmp_test_disable_a_idx
--                  Index Cond: (a < 5)
--            ->  Bitmap Index Scan on tmp_test_disable_b_idx
--                  Index Cond: (b < 5)
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

SET yb_enable_bitmapscan = true;
SET enable_bitmapscan = false;
\set Pnext :bitmap_hint_from_P
\i :run_query

SET yb_enable_bitmapscan = false;
SET enable_bitmapscan = true;
\set Pnext :bitmap_hint_from_P
\i :run_query

SET yb_enable_bitmapscan = false;
SET enable_bitmapscan = false;
\set Pnext :bitmap_hint_from_P
\i :run_query

RESET enable_bitmapscan;
RESET yb_enable_bitmapscan;
