-- TODO(#29196): [plan-regression][coverage-loss] 47 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
CREATE TABLE t AS SELECT x, x AS y, x AS z FROM generate_series(1, 10) x;

-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_hcx_hash_y_hash_idx ON t ((yb_hash_code(x), y) HASH);
RESET yb_enable_cbo;
-- Query #2 should use the index
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y > 4;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_hcx_hash_y_hash_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_hcx_hash_y_hash_idx) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y IN (5, 6); -- this one uses index successfully on master (because it has recheck)
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y > 4;
RESET yb_enable_cbo;

DROP INDEX t_hcx_hash_y_hash_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_hcx_asc_y_asc_idx ON t (yb_hash_code(x) ASC, y ASC);
RESET yb_enable_cbo;
-- These should all use the index
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_hcx_asc_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_hcx_asc_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y > 4)
--      Filter: (yb_hash_code(x) < 4000)
--      Rows Removed by Filter: 5
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y > 4;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_hcx_asc_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_hcx_asc_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_hcx_asc_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_hcx_asc_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) < 4000)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_hcx_asc_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_hcx_asc_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y > 4)
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 5
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y > 4;
RESET yb_enable_cbo;

DROP INDEX t_hcx_asc_y_asc_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_hcx_hash_y_asc_idx ON t (yb_hash_code(x) HASH, y ASC);
RESET yb_enable_cbo;
-- Query #2 and #4 should use the index
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y > 4;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_hcx_hash_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_hcx_hash_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_hcx_hash_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_hcx_hash_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y > 4)
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 5
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y > 4;
RESET yb_enable_cbo;

DROP INDEX t_hcx_hash_y_asc_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_y_hash_hcx_asc_idx ON t (y HASH, yb_hash_code(x) ASC);
RESET yb_enable_cbo;
-- Query #2 and #3 should use the index
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y > 4;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_y_hash_hcx_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_y_hash_hcx_asc_idx) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_y_hash_hcx_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_y_hash_hcx_asc_idx) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) < 4000)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y > 4;
RESET yb_enable_cbo;

DROP INDEX t_y_hash_hcx_asc_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_cbrtx_hash_y_hash_idx ON t ((cbrt(x), y) HASH);
RESET yb_enable_cbo;
-- Query #2 should use the index
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) < 1.2 AND y < 2;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_cbrtx_hash_y_hash_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_cbrtx_hash_y_hash_idx) */
-- Output with yb_enable_cbo = on:
--                                         QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: ((y = 1) AND (cbrt((x)::double precision) = '1'::double precision))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) = 1 AND y = 1;
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) < 1.2 AND y = 1;
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) = 1 AND y < 2;
RESET yb_enable_cbo;

DROP INDEX t_cbrtx_hash_y_hash_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_cbrtx_asc_y_asc_idx ON t (cbrt(x) ASC, y ASC);
RESET yb_enable_cbo;
-- These should all use the index
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_cbrtx_asc_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_cbrtx_asc_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                                          QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: ((y < 2) AND (cbrt((x)::double precision) < '1.2'::double precision))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) < 1.2 AND y < 2;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_cbrtx_asc_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_cbrtx_asc_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                                         QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: ((y = 1) AND (cbrt((x)::double precision) = '1'::double precision))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) = 1 AND y = 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_cbrtx_asc_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_cbrtx_asc_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                                          QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: ((y = 1) AND (cbrt((x)::double precision) < '1.2'::double precision))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) < 1.2 AND y = 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_cbrtx_asc_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_cbrtx_asc_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                                         QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: ((y < 2) AND (cbrt((x)::double precision) = '1'::double precision))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) = 1 AND y < 2;
RESET yb_enable_cbo;

DROP INDEX t_cbrtx_asc_y_asc_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_cbrtx_hash_y_asc_idx ON t (cbrt(x) HASH, y ASC);
RESET yb_enable_cbo;
-- Query #2 and #4 should use the index
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) < 1.2 AND y < 2;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_cbrtx_hash_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_cbrtx_hash_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                                         QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: ((y = 1) AND (cbrt((x)::double precision) = '1'::double precision))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) = 1 AND y = 1;
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) < 1.2 AND y = 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_cbrtx_hash_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_cbrtx_hash_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                                         QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: ((y < 2) AND (cbrt((x)::double precision) = '1'::double precision))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) = 1 AND y < 2;
RESET yb_enable_cbo;

DROP INDEX t_cbrtx_hash_y_asc_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_y_hash_cbrtx_asc_idx ON t (y HASH, cbrt(x) ASC);
RESET yb_enable_cbo;
-- Query #2 and #3 should use the index
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) < 1.2 AND y < 2;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_y_hash_cbrtx_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_y_hash_cbrtx_asc_idx) */
-- Output with yb_enable_cbo = on:
--                                         QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: ((y = 1) AND (cbrt((x)::double precision) = '1'::double precision))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) = 1 AND y = 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_y_hash_cbrtx_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_y_hash_cbrtx_asc_idx) */
-- Output with yb_enable_cbo = on:
--                                          QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: ((y = 1) AND (cbrt((x)::double precision) < '1.2'::double precision))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) < 1.2 AND y = 1;
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT cbrt(x), y FROM t WHERE cbrt(x) = 1 AND y < 2;
RESET yb_enable_cbo;

DROP INDEX t_y_hash_cbrtx_asc_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_x_hash_y_hash_idx ON t ((x, y) HASH);
RESET yb_enable_cbo;
-- Query #2 should be able to use the index, but doesn't (even before this diff)
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y > 4;
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y > 4;
RESET yb_enable_cbo;

DROP INDEX t_x_hash_y_hash_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_x_hash_y_asc_idx ON t (x HASH, y ASC);
RESET yb_enable_cbo;
-- All should use the index
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_x_hash_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(t t_x_hash_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y > 4)
--      Filter: (yb_hash_code(x) < 4000)
--      Rows Removed by Filter: 5
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y > 4;
RESET yb_enable_cbo;
-- EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6); -- TODO: #17043
-- EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y IN (5, 6); -- TODO: #17043
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_x_hash_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(t t_x_hash_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y > 4)
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 5
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y > 4;
RESET yb_enable_cbo;

DROP INDEX t_x_hash_y_asc_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_y_hash_x_asc_idx ON t (y HASH, x ASC);
RESET yb_enable_cbo;
-- Query #2 and #3 should use the index
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y > 4;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_y_hash_x_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(t t_y_hash_x_asc_idx) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_y_hash_x_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(t t_y_hash_x_asc_idx) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) < 4000)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y > 4;
RESET yb_enable_cbo;

DROP INDEX t_y_hash_x_asc_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_x_asc_y_asc_idx ON t (x ASC, y ASC);
RESET yb_enable_cbo;
-- These should all use the index
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_x_asc_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(t t_x_asc_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y > 4)
--      Filter: (yb_hash_code(x) < 4000)
--      Rows Removed by Filter: 5
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y > 4;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_x_asc_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(t t_x_asc_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_x_asc_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(t t_x_asc_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) < 4000)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_x_asc_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(t t_x_asc_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y > 4)
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 5
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y > 4;
RESET yb_enable_cbo;

DROP INDEX t_x_asc_y_asc_idx;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_x_hash_y_hashcode ON t (x HASH, yb_hash_code(y));
RESET yb_enable_cbo;
-- These should all be able to use the index, with queries #1-4 needing to filter to satisfy the y constraint
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_y_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_y_hashcode) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y > 4)
--      Filter: (yb_hash_code(x) < 4000)
--      Rows Removed by Filter: 5
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y > 4;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_y_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_y_hashcode) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_y_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_y_hashcode) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) < 4000)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_y_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_y_hashcode) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y > 4)
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 5
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y > 4;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_y_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_y_hashcode) */
-- Output with yb_enable_cbo = on:
--                              QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: ((yb_hash_code(x) < 4000) AND (yb_hash_code(y) > 4))
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), yb_hash_code(y) FROM t WHERE yb_hash_code(x) < 4000 AND yb_hash_code(y) > 4;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_y_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_y_hashcode) */
-- Output with yb_enable_cbo = on:
--                               QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: ((yb_hash_code(x) = 2675) AND (yb_hash_code(y) = 2675))
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), yb_hash_code(y) FROM t WHERE yb_hash_code(x) = 2675 AND yb_hash_code(y) = 2675;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_y_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_y_hashcode) */
-- Output with yb_enable_cbo = on:
--                               QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: ((yb_hash_code(x) < 4000) AND (yb_hash_code(y) = 2675))
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), yb_hash_code(y) FROM t WHERE yb_hash_code(x) < 4000 AND yb_hash_code(y) = 2675;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_y_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_y_hashcode) */
-- Output with yb_enable_cbo = on:
--                              QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: ((yb_hash_code(y) > 4) AND (yb_hash_code(x) = 2675))
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), yb_hash_code(y) FROM t WHERE yb_hash_code(x) = 2675 AND yb_hash_code(y) > 4;
RESET yb_enable_cbo;

DROP INDEX t_x_hash_y_hashcode;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_x_hash_yz_hashcode ON t (x HASH, yb_hash_code(y, z));
RESET yb_enable_cbo;
-- These should all be able to use the index
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_yz_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_yz_hashcode) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: (yb_hash_code(x) < 4000)
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_yz_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_yz_hashcode) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675;
RESET yb_enable_cbo;
-- These should be all be able to use the index, with a filter to satisfy the y constraint
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_yz_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_yz_hashcode) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y > 4)
--      Filter: (yb_hash_code(x) < 4000)
--      Rows Removed by Filter: 5
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y > 4;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_yz_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_yz_hashcode) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_yz_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_yz_hashcode) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) < 4000)
--      Rows Removed by Filter: 1
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) < 4000 AND y IN (5, 6);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_yz_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_yz_hashcode) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y > 4)
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 5
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y > 4;
RESET yb_enable_cbo;
-- These should all be able to use the index
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_yz_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_yz_hashcode) */
-- Output with yb_enable_cbo = on:
--                                 QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: ((yb_hash_code(x) > 40000) AND (yb_hash_code(y, z) < 2500))
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), yb_hash_code(y, z) FROM t WHERE yb_hash_code(x) > 40000 AND yb_hash_code(y, z) < 2500;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_yz_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_yz_hashcode) */
-- Output with yb_enable_cbo = on:
--                                 QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: ((yb_hash_code(x) = 40623) AND (yb_hash_code(y, z) = 2181))
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), yb_hash_code(y, z) FROM t WHERE yb_hash_code(x) = 40623 AND yb_hash_code(y, z) = 2181;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_yz_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_yz_hashcode) */
-- Output with yb_enable_cbo = on:
--                                 QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: ((yb_hash_code(x) > 40000) AND (yb_hash_code(y, z) < 2500))
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), yb_hash_code(y, z) FROM t WHERE yb_hash_code(x) > 40000 AND yb_hash_code(y, z) < 2500;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_x_hash_yz_hashcode is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_x_hash_yz_hashcode) */
-- Output with yb_enable_cbo = on:
--                                 QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: ((yb_hash_code(x) = 40623) AND (yb_hash_code(y, z) = 2181))
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), yb_hash_code(y, z) FROM t WHERE yb_hash_code(x) = 40623 AND yb_hash_code(y, z) = 2181;
RESET yb_enable_cbo;

DROP INDEX t_x_hash_yz_hashcode;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_xy_yb_hash_code ON t (yb_hash_code(x, y));
RESET yb_enable_cbo;
-- Of the following, only the query with an equality clause on yb_hash_code(x, y) should be able to use the index
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x, x) FROM t WHERE yb_hash_code(x, x) = 2181;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x, x) FROM t WHERE yb_hash_code(x, x) < 2500;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t_xy_yb_hash_code is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t_xy_yb_hash_code) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: (yb_hash_code(x, y) = 2181)
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x, y) FROM t WHERE yb_hash_code(x, y) = 2181;
RESET yb_enable_cbo;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x, y) FROM t WHERE yb_hash_code(x, y) < 2500;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(y, x) FROM t WHERE yb_hash_code(y, x) = 2181;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(y, x) FROM t WHERE yb_hash_code(y, x) < 2500;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(y, y) FROM t WHERE yb_hash_code(y, y) = 2181;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(y, y) FROM t WHERE yb_hash_code(y, y) < 2500;

DROP INDEX t_xy_yb_hash_code;
-- In general, a query on yb_hash_code(x) < 4000 could use either the (x HASH)
-- column of the index or the (yb_hash_code(x) ASC) part of the index.
-- We want to ensure that both are allowed, and the presence of one does not
-- forbid the use of the other. In this index, even though we have yb_hash_code(x|y) columns,
-- we won't use them because the index is ordered by (x HASH, y ASC) first.
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_complex_idx ON t (y HASH, y ASC, yb_hash_code(x) ASC, yb_hash_code(y) ASC);
RESET yb_enable_cbo;
-- These queries will not use the index because yb_hash_code(x) is too deep in the index
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x) FROM t WHERE yb_hash_code(x) < 4000;
RESET yb_enable_cbo;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x) FROM t WHERE yb_hash_code(x) = 2675;
RESET yb_enable_cbo;
-- These queries will use the index because the (y HASH) column can answer the query.
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_complex_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(t t_complex_idx) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: (yb_hash_code(y) < 4000)
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(y) FROM t WHERE yb_hash_code(y) < 4000;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_complex_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(t t_complex_idx) */
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Filter: (yb_hash_code(y) = 2675)
--      Rows Removed by Filter: 9
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(y) FROM t WHERE yb_hash_code(y) = 2675;
RESET yb_enable_cbo;

DROP TABLE t;
