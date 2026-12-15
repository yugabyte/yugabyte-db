-- TODO(#29196): [plan-regression][coverage-loss] 11 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
--
-- YB Bitmap Scans (bitmap index scans + YB bitmap table scans)
--
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set P1 ':explain'
\set P2

SET yb_enable_bitmapscan = true;
SET enable_bitmapscan = true;

CREATE TABLE simple (k INT PRIMARY KEY, ind_a INT, ind_b INT);
INSERT INTO simple SELECT i, i * 2, i * 3 FROM generate_series(1, 10) i;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX ON simple(ind_a ASC);
CREATE INDEX ON simple(ind_b ASC);
RESET yb_enable_cbo;

\set explain 'EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)'
\set Q1 '/*+ BitmapScan(simple) */'
\set query ':P :Q1 SELECT * FROM simple WHERE k = 1;'
\i :run_query

\set query ':P :Q1 SELECT * FROM simple WHERE ind_a < 5 ORDER BY k;'
\i :run_query

\set query ':P :Q1 SELECT * FROM simple WHERE ind_a BETWEEN 2 AND 6 OR ind_b > 25 ORDER BY k;'
\i :run_query

--
-- test cases where we could skip fetching the table rows (TODO: #22044)
--
-- this query does not need a recheck, so we don't need to fetch the rows for the COUNT(*)
\set explain 'EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF)'
\set query ':P :Q1 SELECT COUNT(*) FROM simple WHERE ind_a = 2 OR ind_b < 10;'
\i :run_query

-- when we require the rows, notice that the YB Bitmap Table Scan sends a table read request
\set query ':explain :Q1 SELECT * FROM simple WHERE ind_a = 2 OR ind_b < 10;'
:query

-- this query has a recheck condition, so we need to fetch the rows
-- TODO(#29894): seems "test_skip" in the hint should be "simple".
/*+ BitmapScan(simple) Set(yb_enable_expression_pushdown false) */ EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF)
SELECT COUNT(*) FROM simple WHERE ind_a = 2 OR (ind_b < 10 AND ind_b % 2 = 0);
/*+ BitmapScan(test_skip) Set(yb_enable_expression_pushdown false) */
SELECT COUNT(*) FROM simple WHERE ind_a = 2 OR (ind_b < 10 AND ind_b % 2 = 0);

-- when the expression can be pushed down, we don't need a recheck but we do
-- still need to send the request.
\set query ':P :Q1 SELECT COUNT(*) FROM simple WHERE ind_a = 2 OR (ind_b < 10 AND ind_b % 2 = 0);'
\i :run_query

-- other aggregates may require the rows
\set query ':P :Q1 SELECT SUM(ind_a) FROM simple WHERE ind_a = 2 OR (ind_b < 10 AND ind_b % 2 = 0);'
\i :run_query
\set query ':P :Q1 SELECT MAX(ind_a) FROM simple WHERE ind_a = 2 OR (ind_b < 10 AND ind_b % 2 = 0);'
\i :run_query

-- when we don't need the actual value, we can avoid fetching
\set query ':P :Q1 SELECT 1 FROM simple WHERE ind_a = 2 OR (ind_b < 10 AND ind_b % 2 = 0);'
\i :run_query
\set query ':explain :Q1 SELECT random() FROM simple WHERE ind_a = 2 OR (ind_b < 10 AND ind_b % 2 = 0);'
:query

--
-- test primary key queries
--
\set query ':P :Q1 SELECT * FROM simple WHERE k = 1 OR ind_a = 2;'
\i :run_query

\set query ':P :Q1 SELECT * FROM simple WHERE k IN (1, 2) OR ind_a IN (4, 6) ORDER BY k;'
\i :run_query

-- The ::int8 casts give the second arm on each column a different operator, so
-- the planner does not group the equalities into one = ANY per index.
\set query ':P :Q1 SELECT * FROM simple WHERE k = 1 OR k = 2::int8 OR ind_a = 4 OR ind_a = 6::int8 ORDER BY k;'
\i :run_query

-- test non-existent results
\set query ':P :Q1 SELECT COUNT(*) FROM simple WHERE k = 2000 OR ind_a < 0;'
\i :run_query

--
-- test unsatisfiable conditions
--
SET yb_test_skip_binding_scan_keys = true;
\set query ':explain :Q1 SELECT * FROM simple WHERE (k <= 1 AND k = 2);'
:query
\set query ':explain :Q1 SELECT * FROM simple WHERE (k = 1 AND k = 2) OR ind_b = 0;'
:query
\set query ':explain :Q1 SELECT * FROM simple WHERE (ind_a <= 1 AND ind_a = 2);'
:query
\set query ':explain :Q1 SELECT * FROM simple WHERE (ind_a = 2 AND ind_a = 2) OR ind_b = 0;'
:query
RESET yb_test_skip_binding_scan_keys;

--
-- #21793: test row compare expressions
--
\set explain 'EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)'
\set query ':P :Q1 SELECT * FROM simple WHERE (ind_a, ind_a) <= (4, 1) OR ind_a IS NULL;'
\i :run_query

--
-- #22062: variable not found in subplan target list
--
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Bitmap Index Scan, YB Bitmap Table Scan -> Materialize, Seq Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((tbl_1 tbl_2)) NestLoop(tbl_1 tbl_2) SeqScan(tbl_1) BitmapScan(tbl_2) */
-- Output with yb_enable_cbo = on:
--                                                QUERY PLAN
--    Nested Loop
--      Join Filter: ((tbl_1.ind_a = tbl_2.ind_a) OR ((tbl_1.ind_b = tbl_2.ind_a) AND (tbl_1.ind_a = 2)))
--      ->  Seq Scan on simple tbl_1
--      ->  Materialize
--            ->  Seq Scan on simple tbl_2
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) /*+ BitmapScan(simple) */
SELECT * FROM simple AS tbl_1 JOIN simple AS tbl_2 ON tbl_1.ind_a = tbl_2.ind_a OR (tbl_1.ind_b = tbl_2.ind_a AND tbl_1.ind_a = 2);
RESET yb_enable_cbo;

--
-- #22065: test pushdowns on Subplans
--
\set Q1 '/*+ BitmapScan(simple_1) BitmapScan(simple) */'
\set query ':P :Q1 SELECT * FROM simple WHERE ind_a = 2 AND ind_a <> (SELECT ind_a FROM simple WHERE ind_b = 1);'
\i :run_query

--
-- test UPDATE
--

\set Q1 '/*+ BitmapScan(simple) */'
\set query ':explain :Q1 UPDATE simple SET ind_a = NULL WHERE ind_a < 10 OR ind_b > 25;'
:query

\set query ':P :Q1 SELECT ind_a, ind_b FROM simple WHERE ind_a < 10 OR ind_a IS NULL OR ind_b < 15 ORDER BY k;'
\i :run_query

-- NOTE: this GUC cannot be set using pg_hint_plan Set(...) because it is
-- currently used during execution, not just planning.
SET yb_test_skip_binding_scan_keys = true;

\i :run_query

RESET yb_test_skip_binding_scan_keys;

-- use Bitmap Scan to delete rows and validate their deletion
\set query ':explain :Q1 DELETE FROM simple WHERE ind_a IS NULL OR ind_b < 15;'
:query

\set query ':P :Q1 SELECT ind_a, ind_b FROM simple WHERE ind_a IS NULL OR ind_b < 15 ORDER BY k;'
\i :run_query


--
-- test indexes on multiple columns / indexes with additional columns
--
CREATE TABLE multi (a INT, b INT, c INT, h INT, PRIMARY KEY (a ASC, b ASC));
CREATE INDEX ON multi (c ASC) INCLUDE (a);
CREATE INDEX ON multi (h HASH) INCLUDE (a);
CREATE INDEX ON multi (b ASC, c ASC);
INSERT INTO multi SELECT i, i * 2, i * 3, i * 4 FROM generate_series(1, 1000) i;

\set explain 'EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF)'
\set Q1 '/*+ BitmapScan(multi) */'
\set query ':P :Q1 SELECT * FROM multi WHERE a < 2 OR b > 1997 ORDER BY a;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan has fewer Bitmap Index Scan nodes.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF) /*+ BitmapScan(multi) */ SELECT * FROM multi WHERE a < 2 OR b > 1997 ORDER BY a;
--                                  QUERY PLAN
--    Sort (actual rows=3.00 loops=1)
--      Sort Key: a
--      Sort Method: quicksort
--      ->  YB Bitmap Table Scan on multi (actual rows=3.00 loops=1)
--            Storage Table Read Requests: 1
--            Storage Table Read Ops: 1
--            Storage Table Rows Scanned: 3
--            ->  Bitmap Index Scan on multi_pkey (actual rows=3.00 loops=1)
--                  Storage Index Filter: ((a < 2) OR (b > 1997))
--                  Storage Table Read Requests: 1
--                  Storage Table Read Ops: 1
--                  Storage Table Rows Scanned: 1000
--   (12 rows)
--   /*+ BitmapScan(multi) */ SELECT * FROM multi WHERE a < 2 OR b > 1997 ORDER BY a;
--     a   |  b   |  c   |  h
--       1 |    2 |    3 |    4
--     999 | 1998 | 2997 | 3996
--    1000 | 2000 | 3000 | 4000
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

\set query ':P :Q1 SELECT * FROM multi WHERE c BETWEEN 10 AND 15 AND a < 30 ORDER BY a;'
\i :run_query

\set query ':P :Q1 SELECT * FROM multi WHERE a < 2 OR b > 1997 OR c BETWEEN 10 AND 15 OR h = 8 ORDER BY a;'
\i :run_query

-- try some slightly complex nested logical operands queries
\set explain 'EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)'
\set query ':P :Q1 SELECT * FROM multi WHERE a < 2 OR (b > 1797 AND (c BETWEEN 2709 AND 2712 OR c = 2997)) ORDER BY a;'
\i :run_query

\set query ':P :Q1 SELECT * FROM multi WHERE (a < 3 AND a % 2 = 0) OR (b IN (10, 270, 1800) AND (c < 20 OR c > 2500)) ORDER BY a;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan has fewer Bitmap Index Scan nodes.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ BitmapScan(multi) */ SELECT * FROM multi WHERE (a < 3 AND a % 2 = 0) OR (b IN (10, 270, 1800) AND (c < 20 OR c > 2500)) ORDER BY a;
--                                                              QUERY PLAN
--    Sort (actual rows=3.00 loops=1)
--      Sort Key: a
--      Sort Method: quicksort
--      ->  YB Bitmap Table Scan on multi (actual rows=3.00 loops=1)
--            Storage Filter: (((a < 3) AND ((a % 2) = 0)) OR ((b = ANY ('{10,270,1800}'::integer[])) AND ((c < 20) OR (c > 2500))))
--            ->  BitmapOr (actual rows=4.00 loops=1)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=1.00 loops=1)
--                        Index Cond: (a < 3)
--                        Storage Index Filter: ((a % 2) = 0)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=3.00 loops=1)
--                        Index Cond: (b = ANY ('{10,270,1800}'::integer[]))
--   (11 rows)
--   /*+ BitmapScan(multi) */ SELECT * FROM multi WHERE (a < 3 AND a % 2 = 0) OR (b IN (10, 270, 1800) AND (c < 20 OR c > 2500)) ORDER BY a;
--     a  |  b   |  c   |  h
--      2 |    4 |    6 |    8
--      5 |   10 |   15 |   20
--    900 | 1800 | 2700 | 3600
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

--
-- test limits
--
SET yb_fetch_row_limit = 100;
SET yb_fetch_size_limit = 0;

\set explain 'EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF)'
\set query ':explain :Q1 SELECT * FROM multi WHERE a < 200 LIMIT 10;'
:query

SET yb_fetch_row_limit = 0;
SET yb_fetch_size_limit = '1kB';

\set explain 'EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF, BUFFERS OFF)'
:query

RESET yb_fetch_row_limit;
RESET yb_fetch_size_limit;

--
-- test exceeding work_mem
--
INSERT INTO multi SELECT i, i * 2, i * 3, i * 4 FROM generate_series(1001, 10000) i;

SET work_mem TO '4MB'; -- does not exceed work_mem

\set query ':explain :Q1 SELECT * FROM multi WHERE a < 5000 OR (b > 0 AND (c < 3000 OR c > 27000)) ORDER BY a;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan has fewer Bitmap Index Scan nodes.
-- Output with yb_enable_cbo = on:
--                                       QUERY PLAN
--    Sort (actual rows=5999.00 loops=1)
--      Sort Key: a
--      Sort Method: quicksort
--      ->  YB Bitmap Table Scan on multi (actual rows=5999.00 loops=1)
--            Storage Filter: ((a < 5000) OR ((b > 0) AND ((c < 3000) OR (c > 27000))))
--            ->  BitmapOr (actual rows=10000.00 loops=1)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=4999.00 loops=1)
--                        Index Cond: (a < 5000)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=10000.00 loops=1)
--                        Index Cond: (b > 0)
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
:query
RESET yb_enable_cbo;

SET work_mem TO '4GB'; -- does not exceed very large work_mem

-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan has fewer Bitmap Index Scan nodes.
-- Output with yb_enable_cbo = on:
--                                       QUERY PLAN
--    Sort (actual rows=5999.00 loops=1)
--      Sort Key: a
--      Sort Method: quicksort
--      ->  YB Bitmap Table Scan on multi (actual rows=5999.00 loops=1)
--            Storage Filter: ((a < 5000) OR ((b > 0) AND ((c < 3000) OR (c > 27000))))
--            ->  BitmapOr (actual rows=10000.00 loops=1)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=4999.00 loops=1)
--                        Index Cond: (a < 5000)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=10000.00 loops=1)
--                        Index Cond: (b > 0)
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
:query
RESET yb_enable_cbo;

SET work_mem TO '100kB';
-- normal case
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan has fewer Bitmap Index Scan nodes.
-- Output with yb_enable_cbo = on:
--   NOTICE:  exceeded work_mem, switching to full table scan
--                                       QUERY PLAN
--    Sort (actual rows=5999.00 loops=1)
--      Sort Key: a
--      Sort Method: external merge
--      ->  YB Bitmap Table Scan on multi (actual rows=5999.00 loops=1)
--            Storage Filter: ((a < 5000) OR ((b > 0) AND ((c < 3000) OR (c > 27000))))
--            Exceeded work_mem: true
--            ->  BitmapOr (actual rows=0.00 loops=1)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=0.00 loops=1)
--                        Index Cond: (a < 5000)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=0.00 loops=1)
--                        Index Cond: (b > 0)
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
:query
RESET yb_enable_cbo;

-- verify remote filters apply to the table scan when we've exceeded work_mem
-- hint2: verify local filters still apply when pushdown is disabled
\set Q2 '/*+ BitmapScan(multi) Set(yb_enable_expression_pushdown false) */'
\set query ':explain :Q SELECT * FROM multi WHERE a < 5000 OR (b > 0 AND (c < 3000 OR c > 27000) AND b % 2 = 0) ORDER BY a;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan has fewer Bitmap Index Scan nodes.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF, BUFFERS OFF) /*+ BitmapScan(multi) */ SELECT * FROM multi WHERE a < 5000 OR (b > 0 AND (c < 3000 OR c > 27000) AND b % 2 = 0) ORDER BY a;
--   NOTICE:  exceeded work_mem, switching to full table scan
--                                                QUERY PLAN
--    Sort (actual rows=5999.00 loops=1)
--      Sort Key: a
--      Sort Method: external merge
--      ->  YB Bitmap Table Scan on multi (actual rows=5999.00 loops=1)
--            Storage Filter: ((a < 5000) OR ((b > 0) AND ((c < 3000) OR (c > 27000)) AND ((b % 2) = 0)))
--            Exceeded work_mem: true
--            ->  BitmapOr (actual rows=0.00 loops=1)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=0.00 loops=1)
--                        Index Cond: (a < 5000)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=0.00 loops=1)
--                        Index Cond: (b > 0)
--                        Storage Index Filter: ((b % 2) = 0)
--   (12 rows)
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF, BUFFERS OFF) /*+ BitmapScan(multi) Set(yb_enable_expression_pushdown false) */ SELECT * FROM multi WHERE a < 5000 OR (b > 0 AND (c < 3000 OR c > 27000) AND b % 2 = 0) ORDER BY a;
--   NOTICE:  exceeded work_mem, switching to full table scan
--                                            QUERY PLAN
--    Sort (actual rows=5999.00 loops=1)
--      Sort Key: a
--      Sort Method: external merge
--      ->  YB Bitmap Table Scan on multi (actual rows=5999.00 loops=1)
--            Filter: ((a < 5000) OR ((b > 0) AND ((c < 3000) OR (c > 27000)) AND ((b % 2) = 0)))
--            Rows Removed by Filter: 4001
--            Exceeded work_mem: true
--            ->  BitmapOr (actual rows=0.00 loops=1)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=0.00 loops=1)
--                        Index Cond: (a < 5000)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=0.00 loops=1)
--                        Index Cond: (b > 0)
--   (12 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- where the first bitmap index scan exceeds work_mem
\set query ':explain :Q1 SELECT * FROM multi WHERE a < 5000 OR (b > 0 AND (c < 3000 OR c > 27000)) ORDER BY a;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan has fewer Bitmap Index Scan nodes.
-- Output with yb_enable_cbo = on:
--   NOTICE:  exceeded work_mem, switching to full table scan
--                                       QUERY PLAN
--    Sort (actual rows=5999.00 loops=1)
--      Sort Key: a
--      Sort Method: external merge
--      ->  YB Bitmap Table Scan on multi (actual rows=5999.00 loops=1)
--            Storage Filter: ((a < 5000) OR ((b > 0) AND ((c < 3000) OR (c > 27000))))
--            Exceeded work_mem: true
--            ->  BitmapOr (actual rows=0.00 loops=1)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=0.00 loops=1)
--                        Index Cond: (a < 5000)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=0.00 loops=1)
--                        Index Cond: (b > 0)
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
:query
RESET yb_enable_cbo;

-- where the second bitmap index scan exceeds work_mem
\set query ':explain :Q1 SELECT * FROM multi WHERE a < 1000 OR (b > 0 AND (c < 15000 OR c > 27000)) ORDER BY a;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan has fewer Bitmap Index Scan nodes.
-- Output with yb_enable_cbo = on:
--   NOTICE:  exceeded work_mem, switching to full table scan
--                                        QUERY PLAN
--    Sort (actual rows=5999.00 loops=1)
--      Sort Key: a
--      Sort Method: external merge
--      ->  YB Bitmap Table Scan on multi (actual rows=5999.00 loops=1)
--            Storage Filter: ((a < 1000) OR ((b > 0) AND ((c < 15000) OR (c > 27000))))
--            Exceeded work_mem: true
--            ->  BitmapOr (actual rows=0.00 loops=1)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=999.00 loops=1)
--                        Index Cond: (a < 1000)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=0.00 loops=1)
--                        Index Cond: (b > 0)
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
:query
RESET yb_enable_cbo;

-- where the third bitmap index scan exceeds work_mem
\set query ':explain :Q1 SELECT * FROM multi WHERE a < 1000 OR (b > 0 AND (c < 3000 OR c > 15000)) ORDER BY a;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan has fewer Bitmap Index Scan nodes.
-- Output with yb_enable_cbo = on:
--   NOTICE:  exceeded work_mem, switching to full table scan
--                                       QUERY PLAN
--    Sort (actual rows=5999.00 loops=1)
--      Sort Key: a
--      Sort Method: external merge
--      ->  YB Bitmap Table Scan on multi (actual rows=5999.00 loops=1)
--            Storage Filter: ((a < 1000) OR ((b > 0) AND ((c < 3000) OR (c > 15000))))
--            Exceeded work_mem: true
--            ->  BitmapOr (actual rows=0.00 loops=1)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=999.00 loops=1)
--                        Index Cond: (a < 1000)
--                  ->  Bitmap Index Scan on multi_pkey (actual rows=0.00 loops=1)
--                        Index Cond: (b > 0)
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
:query
RESET yb_enable_cbo;

-- A bitmap scan does not take a pushed-down LIMIT, so its first page comes
-- back full.  Exceeding work_mem drops the node to a full table scan, which
-- does take the bound.  Own table because the fallback has to be predicted by
-- the planner as well as hit by the executor, and that needs statistics;
-- "multi" is deliberately never analyzed.  DEBUG needs the
-- non-deterministic-field guard off, so the helper drops the volatile lines
-- and leaves the plan shape, the storage counters and the first fetch limit
-- as the assertion.
CREATE TABLE bm_limit (a INT, b INT, PRIMARY KEY (a ASC));
CREATE INDEX ON bm_limit (b ASC);
INSERT INTO bm_limit SELECT i, i FROM generate_series(1, 10000) i;
ANALYZE bm_limit;

CREATE FUNCTION explain_bitmap_first_fetch(query text) RETURNS SETOF text
LANGUAGE plpgsql AS $$
DECLARE
    line text;
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (ANALYZE, DIST, DEBUG, COSTS OFF, SUMMARY OFF, TIMING OFF) ' || query
    LOOP
        CONTINUE WHEN line ~ '^\s*(Metric |Estimated |Average ybctid|Storage \w+ Read Execution Time)';
        RETURN NEXT line;
    END LOOP;
END;
$$;

-- yb_enable_cbo rather than yb_enable_base_scans_cost_model, which the rest
-- of this file uses: RESET on the latter lands on its own built-in default
-- and drags yb_enable_cbo down to legacy_mode with it, changing later plans.
SET yb_enable_cbo = on;
SET yb_explain_hide_non_deterministic_fields = off;
\set bmlimit '/*+ BitmapScan(bm_limit) */ SELECT * FROM bm_limit WHERE a < 5000 OR b > 9000 LIMIT 10'

-- exceeds work_mem: the fallback table scan takes the bound, and DocDB
-- returns only its rows
SELECT explain_bitmap_first_fetch(:'bmlimit');

-- does not exceed work_mem: no bound, the first page comes back full
SET work_mem TO '4MB';
SELECT explain_bitmap_first_fetch(:'bmlimit');

SET work_mem TO '100kB';
RESET yb_explain_hide_non_deterministic_fields;
RESET yb_enable_cbo;
DROP FUNCTION explain_bitmap_first_fetch(text);
DROP TABLE bm_limit;

-- check aggregate pushdown
SET yb_enable_expression_pushdown = true;
SET yb_enable_index_aggregate_pushdown = true;
\set query ':P :Q1 SELECT COUNT(*) FROM multi WHERE a > 10;'
\i :run_query

SET yb_enable_expression_pushdown = false;
SET yb_enable_index_aggregate_pushdown = true;
\set query ':P :Q1 SELECT COUNT(*) FROM multi WHERE a > 10;'
\i :run_query

SET yb_enable_expression_pushdown = false;
SET yb_enable_index_aggregate_pushdown = false;
\set query ':P :Q1 SELECT COUNT(*) FROM multi WHERE a > 10;'
\i :run_query

SET yb_enable_expression_pushdown = true;
SET yb_enable_index_aggregate_pushdown = false;
\set query ':P :Q1 SELECT COUNT(*) FROM multi WHERE a > 10;'
\i :run_query

RESET yb_enable_index_aggregate_pushdown;
RESET yb_enable_expression_pushdown;

RESET work_mem;

--
-- test remote pushdown
--

\set explain 'EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF)'
\set Q1 '/*+ BitmapScan(multi multi_b_c_idx) */'
\set Q2 '/*+ BitmapScan(multi multi_b_c_idx) Set(yb_enable_expression_pushdown false) */'
\set query ':P :Q SELECT * FROM multi WHERE (b < 10 AND b % 4 = 0) ORDER BY b;'
\i :run_query

\set Q1 '/*+ BitmapScan(multi) */'
\set Q2 '/*+ BitmapScan(multi) Set(yb_enable_expression_pushdown false) */'
\set query ':P :Q SELECT * FROM multi WHERE (a < 5 AND a % 2 = 0) OR (c <= 10 AND a % 3 = 0) ORDER BY a;'
\i :run_query

--
-- test recheck index conditions
--
create table recheck_test (int4_col int4, text_col TEXT, bigint_col bigint);
create index on recheck_test (int4_col ASC);
create index on recheck_test (text_col ASC);
create index on recheck_test (bigint_col ASC);

insert into recheck_test VALUES
    (1, 'a', 1),
    (2, 'b', 2),
    (3, 'c', 3),
    (4, 'd', 4),
    (5, 'e', 5),
    (6, 'f', 6),
    (7, 'g', 7),
    (8, 'h', 2147483647),
    (9, 'i', 2147483648);

-- #21930: test recheck conditions on text columns
\set Q1 '/*+ BitmapScan(t) */'
SELECT $$
:P :Q1 SELECT text_col FROM recheck_test AS t WHERE text_col = 'i' AND text_col < 'j';
$$ AS query \gset
\i :run_query

-- PxR: explain/run x target (int4_col vs COUNT(*))
\set explain 'EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)'
\set R1 'int4_col'
\set R2 'COUNT(*)'

\set query ':P :Q1 SELECT :R FROM recheck_test t WHERE int4_col < 3 AND int4_col IN (2, 5, 6);'
\i :run_query
\set query ':P :Q1 SELECT :R FROM recheck_test t WHERE int4_col IN (2, 5, 6) AND int4_col < 3;'
\i :run_query

\set query ':P :Q1 SELECT :R FROM recheck_test t WHERE int4_col < 3 AND int4_col = 5;'
\i :run_query
\set query ':P :Q1 SELECT :R FROM recheck_test t WHERE int4_col = 5 AND int4_col < 3;'
\i :run_query

-- PxQxR: explain/run x expression_pushdown x target
-- test where casting may cause us to require recheck.  An out-of-range
-- inequality leaves its key unbound, so the scan reads and rechecks.  An
-- out-of-range equality makes the scan unsatisfiable instead, so it reads
-- nothing.
\set explain 'EXPLAIN (ANALYZE, TIMING OFF, COSTS OFF)'
\set Q1 '/*+ BitmapScan(t) */'
\set Q2 '/*+ BitmapScan(t) Set(yb_enable_expression_pushdown false) */'

\set query ':P :Q SELECT :R FROM recheck_test t WHERE int4_col = 2147483647;'
\i :run_query
\set query ':P :Q SELECT :R FROM recheck_test t WHERE int4_col = 2147483648;'
\i :run_query
\set query ':P :Q SELECT :R FROM recheck_test t WHERE int4_col > 2147483648;'
\i :run_query

\set Q1 '/*+ NestLoop(s t) BitmapScan(t) Set(yb_bnl_batch_size 1) */'
\set Q2 '/*+ NestLoop(s t) BitmapScan(t) Set(yb_bnl_batch_size 1) Set(yb_enable_expression_pushdown false) */'
\set query ':explain :Q SELECT s.bigint_col, t.int4_col FROM recheck_test s JOIN recheck_test t ON s.bigint_col = t.int4_col;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((s t)) NestLoop(s t) SeqScan(s) BitmapScan(t) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, TIMING OFF, COSTS OFF) /*+ NestLoop(s t) BitmapScan(t) Set(yb_bnl_batch_size 1) */ SELECT s.bigint_col, t.int4_col FROM recheck_test s JOIN recheck_test t ON s.bigint_col = t.int4_col;
--                                                 QUERY PLAN
--    Nested Loop (actual rows=7.00 loops=1)
--      ->  Index Only Scan using recheck_test_bigint_col_idx on recheck_test s (actual rows=9.00 loops=1)
--            Heap Fetches: 0
--      ->  YB Bitmap Table Scan on recheck_test t (actual rows=0.78 loops=9)
--            Storage Recheck Cond: (int4_col = s.bigint_col)
--            ->  Bitmap Index Scan on recheck_test_int4_col_idx (actual rows=0.78 loops=9)
--                  Index Cond: (int4_col = s.bigint_col)
--   (7 rows)
--   EXPLAIN (ANALYZE, TIMING OFF, COSTS OFF) /*+ NestLoop(s t) BitmapScan(t) Set(yb_bnl_batch_size 1) Set(yb_enable_expression_pushdown false) */ SELECT s.bigint_col, t.int4_col FROM recheck_test s JOIN recheck_test t ON s.bigint_col = t.int4_col;
--                                                 QUERY PLAN
--    Nested Loop (actual rows=7.00 loops=1)
--      ->  Index Only Scan using recheck_test_bigint_col_idx on recheck_test s (actual rows=9.00 loops=1)
--            Heap Fetches: 0
--      ->  YB Bitmap Table Scan on recheck_test t (actual rows=0.78 loops=9)
--            Recheck Cond: (int4_col = s.bigint_col)
--            ->  Bitmap Index Scan on recheck_test_int4_col_idx (actual rows=0.78 loops=9)
--                  Index Cond: (int4_col = s.bigint_col)
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

--
-- #22622: test local recheck of condition for a column that is not a target
--
\set explain 'EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)'
\set Q1 '/*+ IndexScan(t) */'
-- the second condition is necessary to force a recheck
-- the first condition is rechecked locally, so k2 must be fetched.
\set Q2 '/*+ BitmapScan(t) */'
SELECT $$
:explain :Q select int4_col from recheck_test t where text_col like 'a%' AND text_col IN ('a', 'b', 'c');
$$ AS query \gset
\i :run_query

-- also check for aggregate pushdowns
SELECT $$
:P :Q select count(*) from recheck_test t where text_col like 'a%' AND text_col IN ('a', 'b', 'c');
$$ AS query \gset
\i :run_query

--
-- test pk of different types
--
CREATE TABLE pk_text (k_text varchar PRIMARY KEY, v_int INT);
CREATE INDEX ON pk_text(v_int ASC);
INSERT INTO pk_text SELECT i::text, i FROM generate_series(1, 100) i;

\set explain 'EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF)'
\set Q1 '/*+ BitmapScan(pk_text) */'
SELECT $$
:P :Q1 SELECT * FROM pk_text WHERE v_int = 12 OR k_text = '12';
$$ AS query \gset
\i :run_query

-- The hash primary key cannot serve the k_text ranges, so these statements
-- have no bitmap path. Name the primary key in the hint to keep
-- pk_text_v_int_idx out of the fallback plan.
SELECT $$
:P /*+ BitmapScan(pk_text pk_text_pkey) */ SELECT * FROM pk_text WHERE (v_int < 10 AND v_int % 2 = 1) OR (k_text LIKE '999%' AND k_text LIKE '%5') ORDER BY v_int;
$$ AS query \gset
\i :run_query

SELECT $$
:P /*+ BitmapScan(pk_text pk_text_pkey) */ SELECT * FROM pk_text WHERE v_int < 5 OR k_text < '11' ORDER BY v_int;
$$ AS query \gset
\i :run_query

SELECT $$
:P :Q1 SELECT * FROM pk_text WHERE v_int IN (12, 13) OR k_text IN ('11', '12') ORDER BY v_int;
$$ AS query \gset
\i :run_query

-- test count
\set explain 'EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)'
SELECT $$
:P :Q1 SELECT COUNT(*) FROM pk_text WHERE v_int IN (12, 13) OR k_text IN ('11', '12');
$$ AS query \gset
\i :run_query

-- test non-existent results
SELECT $$
:P :Q1 SELECT COUNT(*) FROM pk_text WHERE v_int = 2000 OR k_text = 'nonexistent';
$$ AS query \gset
\i :run_query

--
-- BitmapAnd
-- These tests require CBO because the basic cost model does not properly cost
-- remote filters, so BitmapAnds were comparatively more expensive.
--
-- Hints can tell the planner to use a Bitmap Scan, but they cannot tell the
-- planner how to design the plan. The planner chooses for itself how it should
-- apply remote filters, Bitmap Ands, Bitmap Ors. For these queries, we are
-- interested in testing the behaviour of a BitmapAnd, not testing the planner's
-- ability to choose between a bitmap scan and a sequential scan. IF the planner
-- must choose a bitmap scan, what plan does it choose? Does that plan work?
--
SET yb_enable_base_scans_cost_model = true;
SET yb_fetch_size_limit = 0;
SET yb_fetch_row_limit = 0;

CREATE TABLE test_and (a INT, b INT, c INT);
CREATE INDEX ON test_and (a ASC);
CREATE INDEX ON test_and (b ASC);
CREATE INDEX ON test_and (c ASC);
INSERT INTO test_and SELECT i, j, k FROM generate_series(1, 50) i, generate_series(1, 52) j, generate_series(1, 56) k;
ALTER TABLE test_and ALTER COLUMN a SET STATISTICS 1000;
ALTER TABLE test_and ALTER COLUMN b SET STATISTICS 1000;
ALTER TABLE test_and ALTER COLUMN c SET STATISTICS 1000;
ANALYZE test_and;

\set explain 'EXPLAIN (ANALYZE, SUMMARY OFF, COSTS OFF)'
\set Q1 '/*+ BitmapScan(t) */'
\set query ':explain :Q1 SELECT * FROM test_and t WHERE a < 6 AND b < 6;'
:query
\set query ':explain :Q1 SELECT * FROM test_and t WHERE a < 6 AND c < 6;'
:query
\set query ':explain :Q1 SELECT * FROM test_and t WHERE b < 6 AND c < 6;'
:query
\set query ':explain :Q1 SELECT * FROM test_and t WHERE a < 6 AND b < 6 AND c < 7;'
:query

\set query ':explain :Q1 SELECT * FROM test_and t WHERE a < 10 AND b < 10;'
:query
\set query ':explain :Q1 SELECT * FROM test_and t WHERE a < 10 AND c < 10;'
:query
\set query ':explain :Q1 SELECT * FROM test_and t WHERE b < 10 AND c < 10;'
:query
\set query ':explain :Q1 SELECT * FROM test_and t WHERE a < 10 AND b < 10 AND c < 10;'
:query

-- complex nested queries
\set query ':explain :Q1 SELECT * FROM test_and t WHERE a < 5 AND (b < 3 OR b > 48);'
:query
\set query ':explain :Q1 SELECT * FROM test_and t WHERE (b < 3 AND a < 5) OR (b > 48 AND a < 5);'
:query
\set query ':explain :Q1 SELECT * FROM test_and t WHERE (b < 3 AND a < 5) OR (b > 48 AND a < 7);'
:query

-- #32132, 32123: bitmap scan storage filter reading wrong col
--
-- Postgres passes column references for filter columns to the execution layer
-- and further to DocDB to execute the filters. These column references are the
-- index of the key in the index columns. This works for secondary indexes, but
-- primary indexes in YB are part of the base table and ordering of columns in
-- the base table can be different from the ordering of the primary index keys
-- and we must send the index of the column in the base table.
--
-- However, this logic was incorrectly implemented in case of Bitmap Index Scan
-- and incorrect column references were passed.
--
-- This can lead to different types of errors if the type of the column doesn't
-- match the type expected by the filter, but this can also lead to wrong
-- results if the type matched because the filter would get executed on the
-- wrong column. These errors may be harder to spot.
-- A non-key column (v1) is declared before the range key (k2), so k2's position
-- among the index key columns (2) differs from its position in the base table
-- (3). Without this fix, the LIKE filter would be executed on a column of type
-- numeric and fail with 'invalid byte sequence for encoding "UTF8"'.
CREATE TABLE bitmap_pk_diff_type_1 (k1 int NOT NULL, v1 numeric, k2 varchar NOT NULL,
                                  PRIMARY KEY (k1 HASH, k2 ASC));
INSERT INTO bitmap_pk_diff_type_1 VALUES (1, 10, 'aa'), (1, 20, 'bb');
EXPLAIN (COSTS OFF) /*+ BitmapScan(bitmap_pk_diff_type_1) */
SELECT k2 FROM bitmap_pk_diff_type_1 WHERE k2 LIKE '%a' AND k1 = 1;
/*+ BitmapScan(bitmap_pk_diff_type_1) */
SELECT k2 FROM bitmap_pk_diff_type_1 WHERE k2 LIKE '%a' AND k1 = 1 ORDER BY k2;

-- In the following case, ILIKE filter would be executed on a column of type
-- date and fail with 'ERROR:  recvmsg error: Connection reset by peer'
-- instead of the encoding error.
CREATE TABLE bitmap_pk_diff_type_2 (k1 int NOT NULL, v1 date, k2 varchar NOT NULL,
                                  PRIMARY KEY (k1 HASH, k2 ASC));
INSERT INTO bitmap_pk_diff_type_2 VALUES (1, '2026-06-01', 'aa'), (1, '2026-06-02', 'bb');
EXPLAIN (COSTS OFF) /*+ BitmapScan(bitmap_pk_diff_type_2) */
SELECT k2 FROM bitmap_pk_diff_type_2 WHERE k2 LIKE '%a' AND k1 = 1;
/*+ BitmapScan(bitmap_pk_diff_type_2) */
SELECT k2 FROM bitmap_pk_diff_type_2 WHERE k2 LIKE '%a' AND k1 = 1 ORDER BY k2;

-- Same layout but v1 and k2 share a type, so there is no encoding error.
-- Without this fix, the filter on k2 silently runs against v1 instead,
-- returning the wrong result.
-- The following query should return 'y2', but without this fix it returned 'x1'
-- when bitmap scan was used and 'y2' when bitmap scan was not used.
CREATE TABLE bitmap_pk_same_type (k1 int NOT NULL, v1 text NOT NULL, k2 text NOT NULL,
                                  PRIMARY KEY (k1 HASH, k2 ASC));
INSERT INTO bitmap_pk_same_type VALUES (1, 'x1', 'x2'), (1, 'y2', 'y1');
EXPLAIN (COSTS OFF) /*+ BitmapScan(bitmap_pk_same_type) */
SELECT v1 FROM bitmap_pk_same_type WHERE k2 LIKE '%1' AND k1 = 1;
/*+ BitmapScan(bitmap_pk_same_type) */
SELECT v1 FROM bitmap_pk_same_type WHERE k2 LIKE '%1' AND k1 = 1;
-- Cross-check: the bitmap result must equal the non-bitmap (seq scan) result.
/*+ SeqScan(bitmap_pk_same_type) */
SELECT v1 FROM bitmap_pk_same_type WHERE k2 LIKE '%1' AND k1 = 1;

DROP TABLE bitmap_pk_diff_type_1;
DROP TABLE bitmap_pk_diff_type_2;
DROP TABLE bitmap_pk_same_type;

-- In a Bitmap Index Scan, filters pushed down as Storage Index Filters must be
-- included in the recheck conditions.
-- The table has no primary key, so rows get a random internal ybrowid and are
-- hash-distributed randomly across tablets.  Because count(*) is pushed down as
-- a partial aggregate, the scan node's actual row count equals the number of
-- tablets holding a matching row, which is nondeterministic across runs.  Pin
-- the table to a single tablet to make the plan output deterministic.
CREATE TABLE bitmap_recheck (a float4, b INT, c INT) SPLIT INTO 1 TABLETS;
INSERT INTO bitmap_recheck (a, b, c) (SELECT s::float4/10, s, s % 10 FROM generate_series(1,40) s);

CREATE INDEX bitmap_recheck_a ON bitmap_recheck (a ASC);
CREATE INDEX bitmap_recheck_b_c ON bitmap_recheck (b ASC) INCLUDE (c) WHERE c > 2;

-- In the Bitmap Index Scan plan, recheck is triggered because the filter
-- `a = 0.4` is pushed down as Index Condition, but not enforced during the
-- index scan because of type mismatch. The column `a` is of type `float4` but
-- PG assigns type `float8` to the literal decimal `0.4`.
-- The filter `c > 5` is pushed down as a Storage Index Filter on
-- index `bitmap_recheck_b_c` and it must be included in the recheck conditions.
\set Q1 '/*+ SeqScan(bitmap_recheck) */'
\set Q2 '/*+ BitmapScan(bitmap_recheck) */'
\set query ':P :Q SELECT count(*) FROM bitmap_recheck WHERE a = 0.4 OR c > 5;'
\i :run_query

DROP TABLE bitmap_recheck;

RESET yb_fetch_size_limit;
RESET yb_fetch_row_limit;
RESET yb_enable_base_scans_cost_model;
RESET enable_bitmapscan;
