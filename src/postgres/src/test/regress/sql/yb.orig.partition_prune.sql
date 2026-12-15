-- TODO(#29196): [plan-regression] 2 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
set yb_enable_bitmapscan = true;

create table ab (a int not null, b int not null) partition by list (a);
create table ab_a2 partition of ab for values in(2) partition by list (b);
create table ab_a2_b1 partition of ab_a2 for values in (1);
create table ab_a2_b2 partition of ab_a2 for values in (2);
create table ab_a2_b3 partition of ab_a2 for values in (3);
create table ab_a1 partition of ab for values in(1) partition by list (b);
create table ab_a1_b1 partition of ab_a1 for values in (1);
create table ab_a1_b2 partition of ab_a1 for values in (2);
create table ab_a1_b3 partition of ab_a1 for values in (3);
create table ab_a3 partition of ab for values in(3) partition by list (b);
create table ab_a3_b1 partition of ab_a3 for values in (1);
create table ab_a3_b2 partition of ab_a3 for values in (2);
create table ab_a3_b3 partition of ab_a3 for values in (3);

create index ab_a2_b1_a_idx on ab_a2_b1 (a);
create index ab_a2_b2_a_idx on ab_a2_b2 (a);
create index ab_a2_b3_a_idx on ab_a2_b3 (a);
create index ab_a1_b1_a_idx on ab_a1_b1 (a);
create index ab_a1_b2_a_idx on ab_a1_b2 (a);
create index ab_a1_b3_a_idx on ab_a1_b3 (a);
create index ab_a3_b1_a_idx on ab_a3_b1 (a);
create index ab_a3_b2_a_idx on ab_a3_b2 (a);
create index ab_a3_b3_a_idx on ab_a3_b3 (a);

insert into ab values (1, 1), (2, 1), (3, 1), (1, 2), (1, 3), (2, 2), (2, 3), (3, 3);

set enable_bitmapscan to true;

-- Test Bitmap Scans
create index on ab (b ASC);
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                 QUERY PLAN
--    YB Bitmap Table Scan on ab_a1_b1 ab_2 (actual rows=1.00 loops=1)
--      Storage Filter: (b = 1)
--      ->  Bitmap Index Scan on ab_a1_b1_a_idx (actual rows=1.00 loops=1)
--            Index Cond: (a = 1)
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
explain (analyze, costs off, summary off, timing off)
/*+ bitmapscan(ab) */ select * from ab where (ab.a = 1 AND ab.b = 1);
RESET yb_enable_cbo;

-- all ab_a(1|2)_b(1|2) partitions
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                       QUERY PLAN
--    Append (actual rows=2.00 loops=1)
--      ->  YB Bitmap Table Scan on ab_a1_b1 ab_2 (actual rows=1.00 loops=1)
--            Storage Filter: (((a = 1) AND (b = 1)) OR ((a = 2) AND (b = 2)))
--            ->  BitmapOr (actual rows=1.00 loops=1)
--                  ->  Bitmap Index Scan on ab_a1_b1_a_idx (actual rows=1.00 loops=1)
--                        Index Cond: (a = 1)
--                  ->  Bitmap Index Scan on ab_a1_b1_a_idx (actual rows=0.00 loops=1)
--                        Index Cond: (a = 2)
--      ->  YB Bitmap Table Scan on ab_a1_b2 ab_3 (actual rows=0.00 loops=1)
--            Storage Filter: (((a = 1) AND (b = 1)) OR ((a = 2) AND (b = 2)))
--            ->  BitmapOr (actual rows=1.00 loops=1)
--                  ->  Bitmap Index Scan on ab_a1_b2_a_idx (actual rows=1.00 loops=1)
--                        Index Cond: (a = 1)
--                  ->  Bitmap Index Scan on ab_a1_b2_a_idx (actual rows=0.00 loops=1)
--                        Index Cond: (a = 2)
--      ->  YB Bitmap Table Scan on ab_a2_b1 ab_5 (actual rows=0.00 loops=1)
--            Storage Filter: (((a = 1) AND (b = 1)) OR ((a = 2) AND (b = 2)))
--            ->  BitmapOr (actual rows=1.00 loops=1)
--                  ->  Bitmap Index Scan on ab_a2_b1_a_idx (actual rows=0.00 loops=1)
--                        Index Cond: (a = 1)
--                  ->  Bitmap Index Scan on ab_a2_b1_a_idx (actual rows=1.00 loops=1)
--                        Index Cond: (a = 2)
--      ->  YB Bitmap Table Scan on ab_a2_b2 ab_6 (actual rows=1.00 loops=1)
--            Storage Filter: (((a = 1) AND (b = 1)) OR ((a = 2) AND (b = 2)))
--            ->  BitmapOr (actual rows=1.00 loops=1)
--                  ->  Bitmap Index Scan on ab_a2_b2_a_idx (actual rows=0.00 loops=1)
--                        Index Cond: (a = 1)
--                  ->  Bitmap Index Scan on ab_a2_b2_a_idx (actual rows=1.00 loops=1)
--                        Index Cond: (a = 2)
--   (29 rows)
SET yb_enable_cbo = legacy_mode;
explain (analyze, costs off, summary off, timing off)
/*+ bitmapscan(ab) */ select * from ab where (ab.a = 1 AND ab.b = 1) OR (ab.a = 2 AND ab.b = 2);
RESET yb_enable_cbo;

-- all ab_a1_* and ab_*_b1 tables
explain (analyze, costs off, summary off, timing off)
/*+ bitmapscan(ab) */ select * from ab where (ab.a = 1 OR ab.b = 1);

reset enable_bitmapscan;
reset yb_enable_bitmapscan;

drop table ab;
