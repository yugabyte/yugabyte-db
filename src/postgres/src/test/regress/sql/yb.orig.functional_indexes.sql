-- TODO(#29196): [plan-regression][coverage-loss] 8 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set P1 ':explain'
\set P2
\set explain 'EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE)'

CREATE TABLE test_with_pk (a INT PRIMARY KEY, h INT);
INSERT INTO test_with_pk SELECT x, x FROM generate_series(1, 10) x;

-- This test verifies:
--  * yb_hash_code range queries
--  * yb_hash_code equality queries
--  * cbrt range queries
--  * cbrt equality queries
-- on the following cases
--  * on the primary key
--  * on a regular column
--  * on a regular column that has a hash index
--  * on a regular column that has an asc index
--  * on a regular column that has a hash index on yb_hash_code and a hash
--    index on cbrt
--  * on a regular column that has an asc index on yb_hash_code and an asc
--    index on cbrt
-- cbrt was selected as an example of a simple, standard function, not because
-- of any special attributes. For each of these 4 * 6 cases, they are tested
-- with seqscans disabled and with seqscans enabled. This documents their
-- preferred plan, and also ensures that if the query planner allows them to
-- use an index, the result is still correct.

---- PRIMARY KEY ----
SET enable_seqscan = false;

-- we can pushdown the yb_hash_code call to the pk index
\set query ':P SELECT yb_hash_code(a) FROM test_with_pk WHERE yb_hash_code(a) < 4000;'
\i :run_query

-- we can pushdown the yb_hash_code call to the pk index
\set query ':P SELECT yb_hash_code(a) FROM test_with_pk WHERE yb_hash_code(a) = 2675;'
\i :run_query

\set query ':P SELECT cbrt(a) FROM test_with_pk WHERE cbrt(a) < 1.2;'
\i :run_query

\set query ':P SELECT cbrt(a) FROM test_with_pk WHERE cbrt(a) = 1;'
\i :run_query

SET enable_seqscan = true;

-- we can pushdown the yb_hash_code call to the pk index
\set query ':P SELECT yb_hash_code(a) FROM test_with_pk WHERE yb_hash_code(a) < 4000;'
\i :run_query

-- we can pushdown the yb_hash_code call to the pk index
\set query ':P SELECT yb_hash_code(a) FROM test_with_pk WHERE yb_hash_code(a) = 2675;'
\i :run_query

\set query ':P SELECT cbrt(a) FROM test_with_pk WHERE cbrt(a) < 1.2;'
\i :run_query

\set query ':P SELECT cbrt(a) FROM test_with_pk WHERE cbrt(a) = 1;'
\i :run_query

---- REGULAR COLUMN ----
SET enable_seqscan = false;
-- for these queries, we use seqscan (even when disabled)
-- because there is no other option

\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;'
\i :run_query

\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;'
\i :run_query

\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) < 1.2;'
\i :run_query

\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;'
\i :run_query

---- HASH INDEX ON THE COLUMN ----
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_b_hash_idx ON test_with_pk(h);
RESET yb_enable_cbo;
SET enable_seqscan = false;

-- we can pushdown yb_hash_code(h) on a hash index on h because the index is ordered by hash code
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;'
\i :run_query

-- we can pushdown yb_hash_code(h) on a hash index on h because the index is ordered by hash code
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;'
\i :run_query

\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) < 1.2;'
\i :run_query

\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;'
\i :run_query

SET enable_seqscan = true;

-- we prefer using the index over a seq scan
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_b_hash_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(test_with_pk t_b_hash_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;
--                        QUERY PLAN
--    Seq Scan on test_with_pk (actual rows=1.00 loops=1)
--      Filter: (yb_hash_code(h) < 4000)
--      Rows Removed by Filter: 9
--   (3 rows)
--   SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;
--    yb_hash_code
--            2675
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- we prefer using the index over a seq scan
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_b_hash_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(test_with_pk t_b_hash_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;
--                        QUERY PLAN
--    Seq Scan on test_with_pk (actual rows=1.00 loops=1)
--      Filter: (yb_hash_code(h) = 2675)
--      Rows Removed by Filter: 9
--   (3 rows)
--   SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;
--    yb_hash_code
--            2675
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) < 1.2;'
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;'
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

---- ASC INDEX ON THE COLUMN ----
DROP INDEX t_b_hash_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_b_asc_idx ON test_with_pk(h ASC);
RESET yb_enable_cbo;

SET enable_seqscan = false;

-- cannot pushdown a range yb_hash_code(h) clause on a ascending index on h because the index is not ordered by hash code
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;'
\i :run_query

-- cannot pushdown an equality yb_hash_code(h) clause on a ascending index on h because the index is not ordered by hash code
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;'
\i :run_query

\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) < 1.2;'
\i :run_query

\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;'
\i :run_query

SET enable_seqscan = true;

-- we prefer filtering rows from the seq scan instead of the index scan
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;'
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- we prefer filtering rows from the seq scan instead of the index scan
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;'
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) < 1.2;'
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;'
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

---- HASH INDEX ON yb_hash_code(h), HASH INDEX ON cbrt(h) ----
DROP INDEX t_b_asc_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_b_hash_code_idx ON test_with_pk(yb_hash_code(h));
CREATE INDEX t_b_cbrt_idx ON test_with_pk(cbrt(h));
RESET yb_enable_cbo;

SET enable_seqscan = false;

-- cannot use a hash index for a range clause on yb_hash_code(h) because it's ordered by yb_hash_code(yb_hash_code(h))
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;'
\i :run_query

-- can use a hash index on yb_hash_code for a yb_hash_code equality clause
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;'
\i :run_query

-- cannot use a hash index on cbrt for a cbrt range clause
\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) < 1.2;'
\i :run_query

-- can use a hash index on cbrt for a cbrt equality clause
\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;'
\i :run_query

SET enable_seqscan = true;

-- cannot use a hash index for a range clause on yb_hash_code(h) because it's ordered by yb_hash_code(yb_hash_code(h))
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;'
\i :run_query

-- can use a hash index on yb_hash_code for a yb_hash_code equality clause
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_b_hash_code_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test_with_pk t_b_hash_code_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;
--                        QUERY PLAN
--    Seq Scan on test_with_pk (actual rows=1.00 loops=1)
--      Filter: (yb_hash_code(h) = 2675)
--      Rows Removed by Filter: 9
--   (3 rows)
--   SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;
--    yb_hash_code
--            2675
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- cannot use a hash index on cbrt for a cbrt range clause
\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) < 1.2;'
\i :run_query

-- can use a hash index on cbrt for a cbrt equality clause
\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_b_cbrt_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test_with_pk t_b_cbrt_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;
--                                  QUERY PLAN
--    Seq Scan on test_with_pk (actual rows=1.00 loops=1)
--      Storage Filter: (cbrt((h)::double precision) = '1'::double precision)
--   (2 rows)
--   SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;
--    cbrt
--       1
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

---- ASC INDEX ON yb_hash_code(h), ASC INDEX on cbrt(h) ----
DROP INDEX t_b_hash_code_idx;
DROP INDEX t_b_cbrt_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_b_hash_code_asc_idx ON test_with_pk(yb_hash_code(h) ASC);
CREATE INDEX t_b_cbrt_asc_idx ON test_with_pk(cbrt(h) ASC);
RESET yb_enable_cbo;

SET enable_seqscan = false;

-- can use the ascending index on yb_hash_code for an equality clause
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;'
\i :run_query

-- can use the ascending index on yb_hash_code for an equality clause
\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;'
\i :run_query

-- can use the ascending index on cbrt for an equality clause
\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) < 1.2;'
\i :run_query

-- can use the ascending index on cbrt for an equality clause
\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;'
\i :run_query

SET enable_seqscan = true;
-- for each case, we prefer to use the indexes instead of a seq scan

\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_b_hash_code_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test_with_pk t_b_hash_code_asc_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;
--                        QUERY PLAN
--    Seq Scan on test_with_pk (actual rows=1.00 loops=1)
--      Filter: (yb_hash_code(h) < 4000)
--      Rows Removed by Filter: 9
--   (3 rows)
--   SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) < 4000;
--    yb_hash_code
--            2675
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

\set query ':P SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_b_hash_code_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test_with_pk t_b_hash_code_asc_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;
--                        QUERY PLAN
--    Seq Scan on test_with_pk (actual rows=1.00 loops=1)
--      Filter: (yb_hash_code(h) = 2675)
--      Rows Removed by Filter: 9
--   (3 rows)
--   SELECT yb_hash_code(h) FROM test_with_pk WHERE yb_hash_code(h) = 2675;
--    yb_hash_code
--            2675
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) < 1.2;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_b_cbrt_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test_with_pk t_b_cbrt_asc_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) < 1.2;
--                                   QUERY PLAN
--    Seq Scan on test_with_pk (actual rows=1.00 loops=1)
--      Storage Filter: (cbrt((h)::double precision) < '1.2'::double precision)
--   (2 rows)
--   SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) < 1.2;
--    cbrt
--       1
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

\set query ':P SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_b_cbrt_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test_with_pk t_b_cbrt_asc_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;
--                                  QUERY PLAN
--    Seq Scan on test_with_pk (actual rows=1.00 loops=1)
--      Storage Filter: (cbrt((h)::double precision) = '1'::double precision)
--   (2 rows)
--   SELECT cbrt(h) FROM test_with_pk WHERE cbrt(h) = 1;
--    cbrt
--       1
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
