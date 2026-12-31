-- This file tests that the YB CBO costing code itself evaluates without
-- errors, as opposed to which plans the cost model chooses.
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename

SET yb_enable_cbo = ON;
\set explain 'EXPLAIN (COSTS OFF)'
\set P1 ':explain'
\set P2

--------------------------------------------------------------------------------
-- #35015 : name = ANY (text[]) on an analyzed, indexed name column failed at
-- plan time with "compressed pglz data is corrupt" when costing the index
-- scan.  The failure needs a value in the column's histogram whose first byte
-- looks like a compressed-text header, such as 'r'.  Serial and parallel
-- index scans both reach the SAOP estimate today; run both in case
-- partial-path costing is ever split out.
--------------------------------------------------------------------------------
CREATE TABLE t_35015 (n name, PRIMARY KEY (n ASC));
INSERT INTO t_35015 VALUES ('r1'), ('r2');
ANALYZE t_35015;
\set Q1 '/*+ IndexScan(t_35015) */'
\set Q2 '/*+ IndexScan(t_35015) Parallel(t_35015 2 hard) Set(yb_enable_parallel_scan_range_sharded true) Set(yb_parallel_range_rows 1) */'
\set query ':P :Q SELECT count(*) FROM t_35015 WHERE n = ANY (ARRAY[''r1'', ''r2'']);'
\i :run_query
\unset Q1
\unset Q2
DROP TABLE t_35015;

--------------------------------------------------------------------------------
-- #25185 : at a very small yb_parallel_range_size, which gives a scan a very
-- large number of parallel ranges, the cost of a parallel plan must be a
-- number.  explain_filter_to_json prints every number as 0 and fails on a
-- cost that is not a number.
--------------------------------------------------------------------------------
\set filename :abs_srcdir '/yb_commands/explain_filters.sql'
\set ECHO none
\i :filename
\set ECHO all
CREATE TABLE t_25185 (id int, k1 int, k2 int, k3 int, v char(1536),
    PRIMARY KEY (id ASC));
-- Ensure no stats even if we start auto-analyzing in the future.
SELECT yb_reset_analyze_statistics('t_25185'::regclass);
BEGIN;
SET LOCAL yb_parallel_range_size = 10;
SET LOCAL yb_parallel_range_rows = 1;
SELECT j #> '{0, "Plan", "Total Cost"}' AS total_cost,
    jsonb_path_exists(j, '$.** ? (@."Node Type" == "Gather")') AS has_gather
FROM explain_filter_to_json(
    '/*+ Set(yb_test_force_parallel prefer) */'
    ' EXPLAIN (FORMAT json, SUMMARY off)'
    ' SELECT * FROM t_25185 WHERE v LIKE ''Value_9'' ORDER BY k2 DESC') j;
ROLLBACK;
DROP TABLE t_25185;
DROP FUNCTION explain_filter, explain_filter_to_json;
