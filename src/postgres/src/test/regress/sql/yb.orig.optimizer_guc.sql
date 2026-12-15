-- TODO(#29196): [bug][plan-regression] 5 statements change with yb_enable_cbo = on. Each one is marked below.
-- This test checks the default settings. It cannot run with yb_enable_cbo = legacy_mode.
-- The expected output is the output with yb_enable_cbo = on.
-- EXPLAIN (SETTINGS) lists a setting when its value differs from its boot value.
-- yb_enable_cbo = on changes four other settings. Their boot values are still the legacy values.
-- A session with default settings then lists all four.
-- Suggested fix: change the four boot values, or do not list a value that yb_enable_cbo set.
--
-- test YB optimizer GUCs
--


----------------------------------------------------------------
-- yb_enable_parallel_append - enable_parallel_append mapping --
----------------------------------------------------------------
show yb_enable_parallel_append;
show enable_parallel_append;
set yb_enable_parallel_append = off;
show enable_parallel_append;
set enable_parallel_append = on;
show yb_enable_parallel_append;


---------------------------
-- test GUC_EXPLAIN flag --
---------------------------

reset all;

-- TODO(#29196): [bug] No setting was changed here. The plan must not have a Settings line.
explain (settings, costs off)
select * from pg_class;

set yb_enable_cbo = on;

-- TODO(#29196): [plan-regression] Expected change. yb_enable_cbo = 'on' is the default now, so it is not listed.
explain (settings, costs off)
select * from pg_class;

set yb_bnl_optimize_first_batch = off;
set yb_prefer_bnl = off;
set yb_enable_batchednl = off;
set yb_enable_geolocation_costing = off;
set yb_enable_distinct_pushdown = off;
set yb_test_skip_binding_scan_keys = on;
set yb_enable_bitmapscan = on;
set yb_bnl_batch_size = 1;
set yb_fetch_row_limit = 0;
set yb_fetch_size_limit = '2kB';
set yb_parallel_range_rows = 10;
set yb_parallel_range_size = '1kB';
set yb_network_fetch_cost = 100;

-- TODO(#29196): [plan-regression] Expected change. yb_enable_cbo = 'on' is the default now, so it is not listed.
explain (settings, costs off)
select * from pg_class;


---------------------------------------------------------------------
-- reset all then try a few yb_ parameters that won't affect plans --
---------------------------------------------------------------------

reset all;

-- TODO(#29196): [bug] No setting was changed here. The plan must not have a Settings line.
explain (settings, costs off)
select * from pg_class;

set yb_enable_memory_tracking = off;
set yb_enable_planner_trace = on;

-- TODO(#29196): [bug] No setting was changed here. The plan must not have a Settings line.
explain (settings, costs off)
select * from pg_class;


---------------------------------------------------------------------------------
-- reset all after a change to a GUC whose default yb_enable_cbo sets (#39154) --
---------------------------------------------------------------------------------

-- The test configuration file turns yb_explain_hide_non_deterministic_fields
-- on, and reset all brings that value back.
show yb_explain_hide_non_deterministic_fields;
set yb_enable_bitmapscan = on;
set yb_explain_hide_non_deterministic_fields = off;
reset all;
show yb_explain_hide_non_deterministic_fields;
