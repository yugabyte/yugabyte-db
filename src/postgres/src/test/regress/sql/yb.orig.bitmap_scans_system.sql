-- TODO(#29196): [plan-regression] 1 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
--
-- YB Bitmap Scans on System Tables (bitmap index scans + YB bitmap table scans)
--
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set P1 ':explain'
\set P2
\set explain 'EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF)'
\set Q1 '/*+ BitmapScan(pg_authid) */'

SET yb_enable_bitmapscan = true;
SET enable_bitmapscan = true;

-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan has fewer Bitmap Index Scan nodes.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, SUMMARY OFF) /*+ BitmapScan(pg_authid) */ SELECT rolname FROM pg_authid WHERE rolname LIKE 'pg_%' OR rolname LIKE 'yb_%' ORDER BY rolname;
--                                             QUERY PLAN
--    Sort (actual rows=20.00 loops=1)
--      Sort Key: rolname
--      Sort Method: quicksort
--      ->  YB Bitmap Table Scan on pg_authid (actual rows=20.00 loops=1)
--            ->  Bitmap Index Scan on pg_authid_rolname_index (actual rows=20.00 loops=1)
--                  Storage Index Filter: ((rolname ~~ 'pg_%'::text) OR (rolname ~~ 'yb_%'::text))
--   (6 rows)
--   /*+ BitmapScan(pg_authid) */ SELECT rolname FROM pg_authid WHERE rolname LIKE 'pg_%' OR rolname LIKE 'yb_%' ORDER BY rolname;
--              rolname
--    pg_checkpoint
--    pg_create_subscription
--    pg_database_owner
--    pg_execute_server_program
--    pg_maintain
--    pg_monitor
--    pg_read_all_data
--    pg_read_all_settings
--    pg_read_all_stats
--    pg_read_server_files
--    pg_signal_autovacuum_worker
--    pg_signal_backend
--    pg_stat_scan_tables
--    pg_use_reserved_connections
--    pg_write_all_data
--    pg_write_server_files
--    yb_db_admin
--    yb_extension
--    yb_fdw
--    yb_global_views_user
--   (20 rows)
SET yb_enable_cbo = legacy_mode;
SELECT $$
:P :Q1 SELECT rolname FROM pg_authid WHERE rolname LIKE 'pg_%' OR rolname LIKE 'yb_%' ORDER BY rolname;
$$ AS query \gset
\i :run_query
RESET yb_enable_cbo;

SELECT $$
:P :Q1
SELECT spcname FROM pg_tablespace WHERE spcowner NOT IN (
    SELECT oid FROM pg_roles WHERE rolname = 'postgres' OR rolname LIKE 'pg_%' OR rolname LIKE 'yb_%');
$$ AS query \gset
\i :run_query

SET yb_enable_expression_pushdown = false;

SELECT $$
:P :Q1
SELECT spcname FROM pg_tablespace WHERE spcowner NOT IN (
    SELECT oid FROM pg_roles WHERE rolname = 'postgres' OR rolname LIKE 'pg_%' OR rolname LIKE 'yb_%');
$$ AS query \gset
\i :run_query

RESET yb_enable_expression_pushdown;
RESET yb_enable_bitmapscan;
RESET enable_bitmapscan;
