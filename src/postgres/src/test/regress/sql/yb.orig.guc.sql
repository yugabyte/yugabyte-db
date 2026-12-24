-- Check transaction priority bounds.

set log_error_verbosity = default;

-- Values should be in interval [0,1] (inclusive).
-- Invalid values.
set yb_transaction_priority_upper_bound = 2;
set yb_transaction_priority_lower_bound = -1;

-- Valid values.
set yb_transaction_priority_upper_bound = 1;
set yb_transaction_priority_lower_bound = 0;
set yb_transaction_priority_lower_bound = 0.3;
set yb_transaction_priority_upper_bound = 0.7;

-- Lower bound should be less or equal to upper bound.
-- Invalid values.
set yb_transaction_priority_upper_bound = 0.2;
set yb_transaction_priority_lower_bound = 0.8;

-- Valid values.
set yb_transaction_priority_upper_bound = 0.3;
set yb_transaction_priority_upper_bound = 0.6;
set yb_transaction_priority_lower_bound = 0.4;
set yb_transaction_priority_lower_bound = 0.6;

-- Abort restores the GUCs in the reverse order of their first SET in the
-- transaction. Setting the upper bound first makes abort restore the lower
-- bound first, so the pair is briefly inverted.
begin;
set yb_transaction_priority_upper_bound = 0.7;
set yb_transaction_priority_lower_bound = 0.1;
set yb_transaction_priority_upper_bound = 0.2;
rollback;
show yb_transaction_priority_lower_bound;
show yb_transaction_priority_upper_bound;

-- Test yb_fetch_row_limit
set yb_fetch_row_limit = 100;
show yb_fetch_row_limit;

set yb_fetch_row_limit = -1;  -- ERROR since yb_fetch_row_limit must be non-negative.

-- Test yb_fetch_size_limit
set yb_fetch_size_limit = '2MB';
show yb_fetch_size_limit;
set yb_fetch_size_limit = 789;
show yb_fetch_size_limit;
set yb_fetch_size_limit = 2048;
show yb_fetch_size_limit;

set yb_fetch_size_limit = -1;  -- ERROR since yb_fetch_size_limit must be non-negative.

-- Check enable_seqscan, enable_indexscan, enable_indexonlyscan for YB scans.
CREATE TABLE test_scan (i int, j int);
CREATE INDEX NONCONCURRENTLY ON test_scan (j);

-- Report the top scan node and whether any node was disabled during planning.
-- A disabled node shows up on its own "Disabled: true" line, so scan all lines.
CREATE OR REPLACE FUNCTION get_plan_details(stmt text) RETURNS TABLE (
    scan_type text,
    disabled boolean
) AS
$_$
DECLARE
    line text;
    first_line text := NULL;
    is_disabled boolean := false;
BEGIN
    FOR line IN EXECUTE format('EXPLAIN (FORMAT text) %s', stmt)
    LOOP
        IF first_line IS NULL THEN
            first_line := line; -- top plan node
        END IF;
        IF line LIKE '%Disabled: true%' THEN
            is_disabled := true;
        END IF;
    END LOOP;
    -- return (first two words of the top line, is_disabled)
    RETURN QUERY
      SELECT trim(split_part(first_line, ' ', 1) || ' ' || split_part(first_line, ' ', 2)) AS scan_type,
      is_disabled AS disabled;
END;
$_$
LANGUAGE plpgsql;

set yb_enable_bitmapscan = on;
set enable_seqscan = on;
set enable_indexscan = on;
set enable_indexonlyscan = on;
set enable_bitmapscan = on;
SELECT * FROM get_plan_details('SELECT * FROM test_scan;');
SELECT * FROM get_plan_details('SELECT * FROM test_scan WHERE j = 1;');
SELECT * FROM get_plan_details('SELECT j FROM test_scan;');
set enable_seqscan = on;
set enable_indexscan = off;
set enable_bitmapscan = off;
SELECT * FROM get_plan_details('SELECT * FROM test_scan;');
SELECT * FROM get_plan_details('SELECT * FROM test_scan WHERE j = 1;');
SELECT * FROM get_plan_details('SELECT j FROM test_scan;');
set enable_seqscan = off;
set enable_indexscan = off;
set enable_bitmapscan = off;
SELECT * FROM get_plan_details('SELECT * FROM test_scan;');
SELECT * FROM get_plan_details('SELECT * FROM test_scan WHERE j = 1;');
SELECT * FROM get_plan_details('SELECT j FROM test_scan;');
set enable_seqscan = off;
set enable_indexscan = on;
set enable_bitmapscan = off;
SELECT * FROM get_plan_details('SELECT * FROM test_scan;');
SELECT * FROM get_plan_details('SELECT * FROM test_scan WHERE j = 1;');
SELECT * FROM get_plan_details('SELECT j FROM test_scan;');
set enable_seqscan = off;
set enable_indexscan = off;
set enable_bitmapscan = on;
SELECT * FROM get_plan_details('SELECT * FROM test_scan;');
SELECT * FROM get_plan_details('SELECT * FROM test_scan WHERE j = 1;');
SELECT * FROM get_plan_details('SELECT j FROM test_scan;');
set enable_indexonlyscan = off;
SELECT * FROM get_plan_details('SELECT j FROM test_scan;');

-- Check yb_enable_batchednl, yb_prefer_bnl and enable_nestloop for YB joins.
-- A batched nested loop is available when yb_enable_batchednl is on, or when
-- yb_prefer_bnl is on and plain nestloops are allowed. enable_nestloop governs
-- the plain nestloop only.
CREATE TABLE test_join_outer (a int, b int);
CREATE TABLE test_join_inner (a int PRIMARY KEY, b int);
INSERT INTO test_join_outer SELECT i, i FROM generate_series(1, 100) i;
INSERT INTO test_join_inner SELECT i, i FROM generate_series(1, 100) i;
ANALYZE test_join_outer, test_join_inner;
set enable_seqscan = on;
set enable_indexscan = on;
set enable_indexonlyscan = on;
set enable_bitmapscan = off;
set enable_mergejoin = off;
set enable_material = off;
set enable_memoize = off;

-- Only the nestloop family is left, so the top node names the chosen variant.
set enable_hashjoin = off;
set enable_nestloop = on;
set yb_enable_batchednl = on;
set yb_prefer_bnl = on;
SELECT * FROM get_plan_details('SELECT * FROM test_join_outer o, test_join_inner i WHERE o.a = i.a;');
-- yb_prefer_bnl keeps the batched nested loop available on its own.
set yb_enable_batchednl = off;
SELECT * FROM get_plan_details('SELECT * FROM test_join_outer o, test_join_inner i WHERE o.a = i.a;');
-- Neither GUC allows it now, so the plain nestloop is used.
set yb_prefer_bnl = off;
SELECT * FROM get_plan_details('SELECT * FROM test_join_outer o, test_join_inner i WHERE o.a = i.a;');
-- yb_enable_batchednl is independent of enable_nestloop.
set yb_enable_batchednl = on;
set enable_nestloop = off;
SELECT * FROM get_plan_details('SELECT * FROM test_join_outer o, test_join_inner i WHERE o.a = i.a;');
-- yb_prefer_bnl does not apply when plain nestloops are disabled, so the join
-- falls back to the hash join.
set enable_hashjoin = on;
set yb_enable_batchednl = off;
set yb_prefer_bnl = on;
SELECT * FROM get_plan_details('SELECT * FROM test_join_outer o, test_join_inner i WHERE o.a = i.a;');
reset enable_hashjoin;
reset enable_mergejoin;
reset enable_nestloop;
reset enable_material;
reset enable_memoize;
reset yb_enable_batchednl;
reset yb_prefer_bnl;

DROP FUNCTION get_plan_details;

-- Show transaction priority. As it is not possible to have a deterministic
-- yb_transaction_priority, we set yb_transaction_priority_lower_bound and
-- yb_transaction_priority_upper_bound to be the same, which forces
-- yb_transaction_priority to be equal to those two.
set yb_transaction_priority_lower_bound = 0.4;
set yb_transaction_priority_upper_bound = 0.4;
BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ;
INSERT INTO test_scan (i, j) values (1, 1), (2, 2), (3, 3);
show yb_transaction_priority;
COMMIT;

-- Trying to set yb_transaction_priority will be an error
set yb_transaction_priority = 0.3; -- ERROR

-- High priority transaction
set yb_transaction_priority_lower_bound = 0.4;
set yb_transaction_priority_upper_bound = 0.4;
BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ;
SELECT i, j FROM test_scan WHERE i = 1 FOR UPDATE;
show yb_transaction_priority;
COMMIT;

-- Highest priority transaction
set yb_transaction_priority_upper_bound = 1;
set yb_transaction_priority_lower_bound = 1;
BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ;
SELECT i, j FROM test_scan WHERE i = 1 FOR UPDATE;
show yb_transaction_priority;
COMMIT;

-- Showing yb_transaction_priority outside a transaction block
show yb_transaction_priority;

-- SET LOCAL is restricted by a function SET option
create or replace function myfunc(int) returns text as $$
begin
  set local work_mem = '2MB';
  return current_setting('work_mem');
end $$
language plpgsql
set work_mem = '1MB';

select myfunc(0), current_setting('work_mem');

-- test SET unrecognized parameter
SET foo = false;  -- no such setting

-- test temp_file_limit default
SHOW temp_file_limit;
-- test temp_File_limit update
SET temp_file_limit="100MB";
SHOW temp_file_limit;
SET temp_file_limit=-1;
SHOW temp_file_limit;

-- test `yb_db_admin` role can set and reset yb_db_admin-allowed PGC_SUSET variables
SET SESSION AUTHORIZATION yb_db_admin;
SHOW session_replication_role;
SET session_replication_role TO replica;
SHOW session_replication_role;
RESET session_replication_role;
SHOW session_replication_role;
SHOW backtrace_functions;
SET backtrace_functions TO 'SearchCatCacheMiss';
SHOW backtrace_functions;
RESET backtrace_functions;
SHOW backtrace_functions;
-- test `yb_db_admin` role cannot set and reset other PGC_SUSET variables
SET track_functions TO TRACK_FUNC_PL;
RESET track_functions;
-- test a non-privileged role cannot set backtrace_functions
RESET SESSION AUTHORIZATION;
CREATE ROLE yb_backtrace_test_regular_user;
SET SESSION AUTHORIZATION yb_backtrace_test_regular_user;
SET backtrace_functions TO 'SearchCatCacheMiss';
RESET SESSION AUTHORIZATION;
DROP ROLE yb_backtrace_test_regular_user;

-- Test the parsers for yb_extra_commands_to_retry and
-- yb_extra_commands_to_retry_in_proc: case-insensitivity, whitespace
-- tolerance, multi-word tags, the unknown-tag error path, and the
-- COPY / COPY FROM / ANALYZE rejection.
SET yb_extra_commands_to_retry = 'alter table';
SHOW yb_extra_commands_to_retry;
SET yb_extra_commands_to_retry = '  alter table  ,  truncate table  ';
SHOW yb_extra_commands_to_retry;
SET yb_extra_commands_to_retry = '';
SHOW yb_extra_commands_to_retry;
SET yb_extra_commands_to_retry_in_proc = 'LOCK TABLE, CREATE INDEX';
SHOW yb_extra_commands_to_retry_in_proc;
SET yb_extra_commands_to_retry_in_proc = '';
SHOW yb_extra_commands_to_retry_in_proc;
SET yb_extra_commands_to_retry = 'NONSENSE TAG';                -- ERROR
SET yb_extra_commands_to_retry_in_proc = 'select, NOPE';        -- ERROR
SET yb_extra_commands_to_retry = 'COPY';                        -- ERROR
SET yb_extra_commands_to_retry_in_proc = 'ANALYZE';             -- ERROR
SET yb_extra_commands_to_retry = 'COPY FROM, ALTER TABLE';      -- ERROR
RESET yb_extra_commands_to_retry;
RESET yb_extra_commands_to_retry_in_proc;

-- Test replacing and resetting yb_xcluster_consistency_level, which frees the
-- extra data allocated by its check hook.
SET yb_xcluster_consistency_level = 'database';
SET yb_xcluster_consistency_level = 'tablet';
SHOW yb_xcluster_consistency_level;
RESET yb_xcluster_consistency_level;
SHOW yb_xcluster_consistency_level;
BEGIN;
SET LOCAL yb_xcluster_consistency_level = 'tablet';
SHOW yb_xcluster_consistency_level;
COMMIT;
SHOW yb_xcluster_consistency_level;

-- cleanup
RESET foo;
RESET yb_enable_bitmapscan;
