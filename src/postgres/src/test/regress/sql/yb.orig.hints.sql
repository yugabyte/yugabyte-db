-- TODO(#29196): [plan-regression] 77 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
\set ECHO all
SET client_min_messages = warning;
drop schema if exists yb_hints cascade;
create schema yb_hints;
reset all;
set search_path to yb_hints;

-- Turn on internal hint generation testing. For all query without hints,
-- hints will be generated and used to generate a plan that should be
-- identical (in terms on plan shape and access/join methods) to the one
-- the planner returned for the query originally.
set pg_hint_plan.yb_enable_internal_hint_test to on;

-- Want to issue a warning if we find bad hints.
set pg_hint_plan.yb_bad_hint_mode to warn;

create  table t0 (a0 int, b0 int, c0 int, d0 int, e0 int, f0 int, g0 int, h0 int, i0 int, j0 int, k0 int, ch0 char(5), vch0 varchar(5), unn0 int unique not null, primary key(unn0));
insert into t0 values(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, '00000', '00000', 0);
insert into t0 values(1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, '11111', '11111', 1);
insert into t0 values(2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, '22222', '22222', 2);
insert into t0 values(3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, '33333', '33333', 3);
insert into t0 values(3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, '3333', '3333', 4);
insert into t0 values(null, null, null, null, null, null, null, null, null, null, null, null, null, 5);
insert into t0 values(6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, '66666', '66666', 6);
insert into t0 values(7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, '77777', '77777', 7);
insert into t0 values(7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, '7777', '7777', 8);
insert into t0 values(null, null, null, null, null, null, null, null, null, null, null, null, null, 9);
create  table t1 (a1 int, b1 int, c1 int, d1 int, ch1 char(5), vch1 varchar(5), unn1 int unique not null, primary key(unn1));
insert into t1 select a0, b0, c0, d0, ch0, vch0, unn0 from t0;
insert into t1 select a0, b0, c0, d0, ch0, vch0, unn0+10 from t0;
create index t1_a1_asc_idx on t1(a1);
create index t1_a1_asc_b1_asc_idx on t1(a1 asc, b1 asc);
create index t1_a1_desc_idx on t1(a1 desc);
create  table t2 (a2 int, b2 int, c2 int, d2 int, ch2 char(5), vch2 varchar(5), unn2 int unique not null, primary key(unn2));
create index t2_a2_idx on t2(a2) ;
insert into t2 select * from t1;
insert into t2 select a1, b1, c1, d1, ch1, vch1, unn1+20 from t1;
insert into t2 select a1, null, c1, null, ch1, vch1, unn1+40 from t1;
insert into t2 select null, b1, null, d1, ch1, vch1, unn1+60 from t1;
create  table t3 (a3 int, b3 int, c3 int, d3 int, ch3 char(5), vch3 varchar(5), unn3 int unique not null, primary key(unn3));
insert into t3 select * from t2;
insert into t3 select a0, b0, c0, d0, ch0, vch0, unn0+80 from t0;
create  table t4 (a4 int, b4 int, c4 int, d4 int, ch4 char(5), vch4 varchar(5), unn4 int unique not null, primary key(unn4));
insert into t4 select * from t3;
insert into t4 select a0, b0, c0, d0, ch0, vch0, unn0+90 from t0;
create  table t5 (a5 int, b5 int, c5 int, d5 int, ch5 char(5), vch5 varchar(5), unn5 int unique not null, primary key(unn5));
insert into t5 select * from t4;
insert into t5 select a0, b0, c0, d0, ch0, vch0, unn0+100 from t0;
create  table t6 (a6 int, b6 int, c6 int, d6 int, ch6 char(5), vch6 varchar(5), unn6 int unique not null, primary key(unn6));
insert into t6 select * from t5;
insert into t6 select a0, b0, c0, d0, ch0, vch0, unn0+110 from t0;
create  table t7 (a7 int, b7 int, c7 int, d7 int, ch7 char(5), vch7 varchar(5), unn7 int unique not null, primary key(unn7));
insert into t7 select * from t6;
insert into t7 select a0, b0, c0, d0, ch0, vch0, unn0+120 from t0;
create  table t8 (a8 int, b8 int, c8 int, d8 int, ch8 char(5), vch8 varchar(5), unn8 int unique not null, primary key(unn8));
insert into t8 select * from t7;
insert into t8 select a0, b0, c0, d0, ch0, vch0, unn0+130 from t0;
create  table t9 (a9 int, b9 int, c9 int, d9 int, ch9 char(5), vch9 varchar(5), unn9 int unique not null, primary key(unn9));
insert into t9 select * from t8;
insert into t9 select a0, b0, c0, d0, ch0, vch0, unn0+140 from t0;
create  table t10 (a10 int, b10 int, c10 int, d10 int, ch10 char(5), vch10 varchar(5), unn10 int unique not null, primary key(unn10));
insert into t10 select * from t9;
insert into t10 select a0, b0, c0, d0, ch0, vch0, unn0+150 from t0;

CREATE TABLE prt1 (a int, b int, c varchar) PARTITION BY RANGE(a);
CREATE TABLE prt1_p1 PARTITION OF prt1 FOR VALUES FROM (0) TO (250);
CREATE TABLE prt1_p3 PARTITION OF prt1 FOR VALUES FROM (500) TO (600);
CREATE TABLE prt1_p2 PARTITION OF prt1 FOR VALUES FROM (250) TO (500);
INSERT INTO prt1 SELECT i, i % 25, to_char(i, 'FM0000') FROM generate_series(0, 599) i WHERE i % 2 = 0;
CREATE INDEX iprt1_p1_a on prt1_p1(a);
CREATE INDEX iprt1_p1_a_asc on prt1_p1(a asc);
CREATE INDEX iprt1_p2_a on prt1_p2(a);
CREATE INDEX iprt1_p3_a on prt1_p3(a);

CREATE TABLE prt2 (a int, b int, c varchar) PARTITION BY RANGE(b);
CREATE TABLE prt2_p1 PARTITION OF prt2 FOR VALUES FROM (0) TO (250);
CREATE TABLE prt2_p2 PARTITION OF prt2 FOR VALUES FROM (250) TO (500);
CREATE TABLE prt2_p3 PARTITION OF prt2 FOR VALUES FROM (500) TO (600);
INSERT INTO prt2 SELECT i % 25, i, to_char(i, 'FM0000') FROM generate_series(0, 599) i WHERE i % 3 = 0;
CREATE INDEX iprt2_p1_b on prt2_p1(b);
CREATE INDEX iprt2_p1_b_desc on prt2_p1(b desc);
CREATE INDEX iprt2_p2_b on prt2_p2(b);
CREATE INDEX iprt2_p3_b on prt2_p3(b);

CREATE TABLE tbl (c1 INT, c2 INT, PRIMARY KEY (c1 ASC, c2 ASC));

analyze t0 ;
analyze t1 ;
analyze t2 ;
analyze t3 ;
analyze t4 ;
analyze t5 ;
analyze t6 ;
analyze t7 ;
analyze t8 ;
analyze t9 ;
analyze t10 ;
ANALYZE prt1;
ANALYZE prt2;
ANALYZE tbl;

-- Simple query.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                       QUERY PLAN
--    Seq Scan on t1
--      Storage Filter: (a1 = 1)
--    Generated hints: /*+ SeqScan(t1) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select * from t1 where a1=1;
RESET yb_enable_cbo;

-- Simple join query.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan. Index t1_a1_asc_b1_asc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                              QUERY PLAN
--    Sort  (cost=55.09..55.27 rows=72 width=62)
--      Sort Key: t1.a1
--      ->  Hash Join  (cost=51.65..52.87 rows=72 width=62)
--            Hash Cond: (t2.b2 = t1.b1)
--            ->  Seq Scan on t2  (cost=28.91..28.91 rows=80 width=31)
--            ->  Hash  (cost=22.62..22.62 rows=10 width=31)
--                  ->  Seq Scan on t1  (cost=22.62..22.62 rows=10 width=31)
--                        Storage Filter: (a1 < 5)
--    Generated hints: /*+ Leading((t2 t1)) SeqScan(t2) SeqScan(t1) HashJoin(t1 t2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (9 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs on) select * from t1, t2 where a1<5 and b1=b2 order by a1 asc;
RESET yb_enable_cbo;

-- Force an index and change the join order.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Materialize.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                      QUERY PLAN
--    Nested Loop
--      Join Filter: (t2.b2 = t1.b1)
--      ->  Index Scan Backward using t1_a1_desc_idx on t1
--            Index Cond: (a1 < 5)
--      ->  Materialize
--            ->  Seq Scan on t2
--    Generated hints: /*+ Leading((t1 t2)) IndexScan(t1 t1_a1_desc_idx) SeqScan(t2) NestLoop(t1 t2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((t1 t2)) SeqScan(t2) IndexScan(t1 t1_a1_desc_idx) NestLoop(t2 t1) */ explain (hints on, costs off) select * from t1, t2 where a1<5 and b1=b2 order by a1 asc;
RESET yb_enable_cbo;

-- OK since t1 and t2 do not have to be directly joined. Should not generate warnings.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan. Index t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                   QUERY PLAN
--    Aggregate
--      ->  Nested Loop
--            Join Filter: (t1.a1 < t2.a2)
--            ->  Hash Join
--                  Hash Cond: (t3.a3 = t1.a1)
--                  ->  Seq Scan on t3
--                  ->  Hash
--                        ->  Seq Scan on t1
--            ->  Materialize
--                  ->  Seq Scan on t2
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
/*+ noNestLoop(t1 t2) */ explain (costs off) select max(a1) from t1 join t2 on a1<a2 join t3 on a1=a3;
RESET yb_enable_cbo;

-- Force t0-t1 join to be first. Should see no warnings/errors.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                     QUERY PLAN
--    Aggregate
--      ->  Hash Join
--            Hash Cond: (t0.b0 = t2.b2)
--            ->  Hash Left Join
--                  Hash Cond: (t0.a0 = t1.a1)
--                  ->  Seq Scan on t0
--                  ->  Hash
--                        ->  Seq Scan on t1
--            ->  Hash
--                  ->  Index Scan using t2_pkey on t2
--                        Index Cond: (unn2 = 1)
--    Generated hints: /*+ Leading(((t0 t1) t2)) SeqScan(t0) SeqScan(t1) HashJoin(t0 t1) IndexScan(t2 t2_pkey) HashJoin(t0 t1 t2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (12 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading(((t0 t1) t2)) */ explain (hints on, costs off) select count(*) from t0 left join t1 on a0=a1 inner join t2 on b0=b2 where unn2=1;
RESET yb_enable_cbo;

-- Force t2-t0 join first and make this inner input to hash join with t1. Should see no errors/warnings.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                     QUERY PLAN
--    Aggregate
--      ->  Hash Right Join
--            Hash Cond: (t1.a1 = t0.a0)
--            ->  Seq Scan on t1
--            ->  Hash
--                  ->  Nested Loop
--                        Join Filter: (t2.b2 = t0.b0)
--                        ->  Index Scan using t2_pkey on t2
--                              Index Cond: (unn2 = 1)
--                        ->  Seq Scan on t0
--    Generated hints: /*+ Leading((t1 (t2 t0))) SeqScan(t1) IndexScan(t2 t2_pkey) SeqScan(t0) NestLoop(t0 t2) HashJoin(t0 t1 t2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((t1 (t2 t0))) hashJoin(t0 t1 t2)  */ explain (hints on, costs off) select count(*) from t0 left join t1 on a0=a1 inner join t2 on b0=b2 where unn2=1;
RESET yb_enable_cbo;

-- 'dt' should appear in the EXPLAIN since a subquery scan is required. No warnings/errors expected.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize, Nested Loop, Subquery Scan -> Hash, Hash Join, Seq Scan, YB Batched Nested Loop. Index t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                   QUERY PLAN
--    Aggregate
--      ->  YB Batched Nested Loop Join
--            Join Filter: (t2.a2 = t1.a1)
--            ->  Hash Join
--                  Hash Cond: (t3.a3 = t1.a1)
--                  ->  Seq Scan on t3
--                  ->  Hash
--                        ->  Hash Join
--                              Hash Cond: (t4.b4 = t1.a1)
--                              ->  HashAggregate (Hint Alias : dt)
--                                    Group Key: t4.b4, t5.b5
--                                    ->  Hash Join
--                                          Hash Cond: (t5.a5 = t4.a4)
--                                          ->  Seq Scan on t5
--                                          ->  Hash
--                                                ->  Seq Scan on t4
--                              ->  Hash
--                                    ->  Seq Scan on t1
--            ->  Index Only Scan using t2_a2_idx on t2
--                  Index Cond: (a2 = ANY (ARRAY[t1.a1, $1, $2, ..., $1023]))
--    Generated hints: /*+ Leading(((t3 (dt t1)) t2)) SeqScan(t3) SeqScan(t1) HashJoin(dt t1) HashJoin(dt t1 t3) IndexOnlyScan(t2 t2_a2_idx) YbBatchedNL(dt t1 t2 t3) Leading((t5 t4)) SeqScan(t5) SeqScan(t4) HashJoin(t4 t5) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (21 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select count(*) from t1, t2, t3, (select b4 from t4, t5 where a4=a5 group by b4, b5) dt where t1.a1=t2.a2 and a1=a3 and a1=b4;
RESET yb_enable_cbo;

-- 'dt' will not appear in the EXPLAIN since a subquery scan is not required. (Removed a GROUP BY column so simple subquery scan is removed).
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan, YB Batched Nested Loop. Index t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                  QUERY PLAN
--    Aggregate
--      ->  YB Batched Nested Loop Join
--            Join Filter: (t2.a2 = t1.a1)
--            ->  Hash Join
--                  Hash Cond: (t3.a3 = t1.a1)
--                  ->  Hash Join
--                        Hash Cond: (t3.a3 = t4.b4)
--                        ->  Seq Scan on t3
--                        ->  Hash
--                              ->  HashAggregate
--                                    Group Key: t4.b4
--                                    ->  Hash Join
--                                          Hash Cond: (t5.a5 = t4.a4)
--                                          ->  Seq Scan on t5
--                                          ->  Hash
--                                                ->  Seq Scan on t4
--                  ->  Hash
--                        ->  Seq Scan on t1
--            ->  Index Only Scan using t2_a2_idx on t2
--                  Index Cond: (a2 = ANY (ARRAY[t4.b4, $1, $2, ..., $1023]))
--   (20 rows)
SET yb_enable_cbo = legacy_mode;
explain (costs off) select count(*) from t1, t2, t3, (select b4 from t4, t5 where a4=a5 group by b4) dt where t1.a1=t2.a2 and a1=a3 and a1=b4;
RESET yb_enable_cbo;

-- Turn hints on for previous query. 'dt' will now appear in the EXPLAIN as 'Hint Alias'. No warnings/errors expected.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan, YB Batched Nested Loop. Index t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                   QUERY PLAN
--    Aggregate
--      ->  YB Batched Nested Loop Join
--            Join Filter: (t2.a2 = t1.a1)
--            ->  Hash Join
--                  Hash Cond: (t3.a3 = t1.a1)
--                  ->  Hash Join
--                        Hash Cond: (t3.a3 = t4.b4)
--                        ->  Seq Scan on t3
--                        ->  Hash
--                              ->  HashAggregate (Hint Alias : dt)
--                                    Group Key: t4.b4
--                                    ->  Hash Join
--                                          Hash Cond: (t5.a5 = t4.a4)
--                                          ->  Seq Scan on t5
--                                          ->  Hash
--                                                ->  Seq Scan on t4
--                  ->  Hash
--                        ->  Seq Scan on t1
--            ->  Index Only Scan using t2_a2_idx on t2
--                  Index Cond: (a2 = ANY (ARRAY[t4.b4, $1, $2, ..., $1023]))
--    Generated hints: /*+ Leading((((t3 dt) t1) t2)) SeqScan(t3) HashJoin(dt t3) SeqScan(t1) HashJoin(dt t1 t3) IndexOnlyScan(t2 t2_a2_idx) YbBatchedNL(dt t1 t2 t3) Leading((t5 t4)) SeqScan(t5) SeqScan(t4) HashJoin(t4 t5) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (21 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select count(*) from t1, t2, t3, (select b4 from t4, t5 where a4=a5 group by b4) dt where t1.a1=t2.a2 and a1=a3 and a1=b4;
RESET yb_enable_cbo;

-- Force a bushy plan.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan. Index t2_a2_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                            QUERY PLAN
--    Aggregate
--      ->  Hash Join
--            Hash Cond: (t3.a3 = t1.a1)
--            ->  Hash Join
--                  Hash Cond: (t3.a3 = t4.b4)
--                  ->  Seq Scan on t3
--                  ->  Hash
--                        ->  HashAggregate
--                              Group Key: t4.b4
--                              ->  Hash Join
--                                    Hash Cond: (t5.a5 = t4.a4)
--                                    ->  Seq Scan on t5
--                                    ->  Hash
--                                          ->  Seq Scan on t4
--            ->  Hash
--                  ->  Hash Join
--                        Hash Cond: (t1.a1 = t2.a2)
--                        ->  Seq Scan on t1
--                        ->  Hash
--                              ->  Seq Scan on t2
--   (20 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading(((t3 dt) (t1 t2))) */ explain (costs off) select count(*) from t1, t2, t3, (select b4 from t4, t5 where a4=a5 group by b4) dt where t1.a1=t2.a2 and a1=a3 and a1=b4;
RESET yb_enable_cbo;

-- Change top join method to NLJ.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan. Index t2_a2_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                            QUERY PLAN
--    Aggregate
--      ->  Nested Loop
--            Join Filter: (t1.a1 = t3.a3)
--            ->  Hash Join
--                  Hash Cond: (t3.a3 = t4.b4)
--                  ->  Seq Scan on t3
--                  ->  Hash
--                        ->  HashAggregate
--                              Group Key: t4.b4
--                              ->  Hash Join
--                                    Hash Cond: (t5.a5 = t4.a4)
--                                    ->  Seq Scan on t5
--                                    ->  Hash
--                                          ->  Seq Scan on t4
--            ->  Materialize
--                  ->  Hash Join
--                        Hash Cond: (t1.a1 = t2.a2)
--                        ->  Seq Scan on t1
--                        ->  Hash
--                              ->  Seq Scan on t2
--   (20 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading(((t3 dt) (t1 t2))) NestLoop(t2 dt t3 t1) */ explain (costs off) select count(*) from t1, t2, t3, (select b4 from t4, t5 where a4=a5 group by b4) dt where t1.a1=t2.a2 and a1=a3 and a1=b4;
RESET yb_enable_cbo;

-- Hint generation for WHERE subqueries.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Hash, Index Scan, Memoize, Nested Loop -> Index Only Scan, Sort, Unique, YB Batched Nested Loop. Index t2_a2_idx is no longer used (now t1_a1_asc_b1_asc_idx).
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                                                                           QUERY PLAN
--    Aggregate
--      ->  YB Batched Nested Loop Join
--            Join Filter: (t2.a2 = t1.a1)
--            ->  Hash Join
--                  Hash Cond: (t3.a3 = t2.a2)
--                  ->  Seq Scan on t3
--                  ->  Hash
--                        ->  Hash Semi Join
--                              Hash Cond: (t2.b2 = unnamed_subquery_1.a5)
--                              ->  Seq Scan on t2
--                              ->  Hash
--                                    ->  Subquery Scan on unnamed_subquery_1
--                                          ->  HashAggregate
--                                                Group Key: t5.a5, t5.b5
--                                                ->  Seq Scan on t5
--            ->  YB Batched Nested Loop Join
--                  Join Filter: (t1.b1 = unnamed_subquery.a4)
--                  ->  Unique
--                        ->  Sort
--                              Sort Key: unnamed_subquery.a4
--                              ->  Subquery Scan on unnamed_subquery
--                                    ->  HashAggregate
--                                          Group Key: t4.a4, t4.b4
--                                          ->  Seq Scan on t4
--                  ->  Index Only Scan using t1_a1_asc_b1_asc_idx on t1
--                        Index Cond: ((b1 = ANY (ARRAY[unnamed_subquery.a4, $1, $2, ..., $1023])) AND (a1 = ANY (ARRAY[t2.a2, $1025, $1026, ..., $2047])))
--    Generated hints: /*+ Leading(((t3 (t2 unnamed_subquery_1)) (unnamed_subquery t1))) SeqScan(t3) SeqScan(t2) HashJoin(t2 unnamed_subquery_1) HashJoin(t2 t3 unnamed_subquery_1) IndexOnlyScan(t1 t1_a1_asc_b1_asc_idx) YbBatchedNL(t1 unnamed_subquery) YbBatchedNL(t1 t2 t3 unnamed_subquery unnamed_subquery_1) SeqScan(t5) SeqScan(t4) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (27 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select count(*) from t1, t2, t3 where a1=a2 and a1=a3 and b1 in (select a4 from t4 group by a4, b4) and b2 in (select a5 from t5 group by a5, b5);
RESET yb_enable_cbo;

-- Hint generation for VALUES clause(s). Should see no errors/warnings.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, YB Batched Nested Loop -> Hash, Hash Join, Seq Scan. Index t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                QUERY PLAN
--    Hash Join
--      Hash Cond: (t0.a0 = "*VALUES*".column2)
--      ->  Seq Scan on t0
--      ->  Hash
--            ->  Hash Join
--                  Hash Cond: (t1.a1 = "*VALUES*".column2)
--                  ->  Hash Join
--                        Hash Cond: (t1.a1 = "*VALUES*_1".column2)
--                        ->  Seq Scan on t1
--                        ->  Hash
--                              ->  Values Scan on "*VALUES*_1"
--                  ->  Hash
--                        ->  Values Scan on "*VALUES*"
--    Generated hints: /*+ Leading((t0 ((t1 *VALUES*_1) *VALUES*))) SeqScan(t0) SeqScan(t1) HashJoin(*VALUES*_1 t1) HashJoin(*VALUES* *VALUES*_1 t1) HashJoin(*VALUES* *VALUES*_1 t0 t1) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (14 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select val1.c1 from (values(1, 1), (2, 2), (3, 3)) val1(c0, c1), t0, t1, (values(1, 1), (2, 2), (3, 3)) val2(c0, c1)  where val1.c1=a0 and a0=a1 and val2.c1=val1.c1;
RESET yb_enable_cbo;

-- Change query and force cross join between VALUES derived tables. Should work fine.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                   QUERY PLAN
--    Hash Join
--      Hash Cond: (("*VALUES*".column2 = t0.a0) AND (t1.b1 = t0.b0))
--      ->  Hash Join
--            Hash Cond: ("*VALUES*".column2 = t1.a1)
--            ->  Nested Loop
--                  ->  Values Scan on "*VALUES*"
--                  ->  Materialize
--                        ->  Values Scan on "*VALUES*_1"
--            ->  Hash
--                  ->  Seq Scan on t1
--      ->  Hash
--            ->  Seq Scan on t0
--    Generated hints: /*+ Leading((((*VALUES* *VALUES*_1) t1) t0)) NestLoop(*VALUES* *VALUES*_1) SeqScan(t1) HashJoin(*VALUES* *VALUES*_1 t1) SeqScan(t0) HashJoin(*VALUES* *VALUES*_1 t0 t1) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (13 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((((*VALUES* *VALUES*_1) t1) t0)) */ explain (hints on, costs off) select val1.c1 from (values(1, 1), (2, 2), (3, 3)) val1(c0, c1), t0, t1, (values(1, 1), (2, 2), (3, 3)) val2(c0, c1)  where val1.c1=a0 and a0=a1 and b0=b1;
RESET yb_enable_cbo;

-- Disable all join methods but hint the query. Should still give plan defined by hints.
set enable_mergejoin to 0; set enable_hashjoin to 0; set enable_nestloop to 0;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                          QUERY PLAN
--    Nested Loop
--      Join Filter: (t1.b1 = t3.a3)
--      ->  YB Batched Nested Loop Join
--            Join Filter: (t2.b2 = t1.b1)
--            ->  Seq Scan on t2
--            ->  Index Scan using t1_a1_asc_b1_asc_idx on t1
--                  Index Cond: ((b1 = ANY (ARRAY[t2.b2, $1, $2, ..., $1023])) AND (a1 = 1))
--      ->  Materialize
--            ->  HashAggregate (Hint Alias : dt)
--                  Group Key: t3.a3
--                  ->  Hash Join
--                        Hash Cond: (t4.a4 = t3.a3)
--                        ->  Seq Scan on t4
--                        ->  Hash
--                              ->  Hash Join
--                                    Hash Cond: (t3.a3 = t5.a5)
--                                    ->  Seq Scan on t3
--                                    ->  Hash
--                                          ->  Index Scan using t5_pkey on t5
--                                                Index Cond: (unn5 = 1)
--    Generated hints: /*+ Leading(((t2 t1) dt)) SeqScan(t2) IndexScan(t1 t1_a1_asc_b1_asc_idx) YbBatchedNL(t1 t2) NestLoop(dt t1 t2) Leading((t4 (t3 t5))) SeqScan(t4) SeqScan(t3) IndexScan(t5 t5_pkey) HashJoin(t3 t5) HashJoin(t3 t4 t5) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (21 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading(((t2 t1) dt)) SeqScan(t2) IndexScan(t1 t1_a1_asc_b1_asc_idx) YbBatchedNL(t1 t2) NestLoop(dt t1 t2)  Leading((t4 (t3 t5))) SeqScan(t4) SeqScan(t3) IndexScan(t5 t5_pkey) HashJoin(t3 t5) HashJoin(t3 t4 t5) */ explain (hints on, costs off) select * from t1, t2, (select a3 from t3 join t4 on a3=a4 join t5 on a3=a5 where unn5=1 group by a3) dt where a1=1 and b1=b2 and b1=a3;
RESET yb_enable_cbo;
reset enable_mergejoin; reset enable_hashjoin; reset enable_nestloop;

-- Hint a cross join with ROWS. Should work.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Memoize, Nested Loop, Seq Scan -> Index Only Scan, YB Batched Nested Loop.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                         QUERY PLAN
--    Aggregate
--      ->  YB Batched Nested Loop Join
--            Join Filter: (t3.a3 = t2.a2)
--            ->  Hash Join
--                  Hash Cond: (t4.a4 = t3.a3)
--                  ->  Nested Loop
--                        ->  Hash Join
--                              Hash Cond: (t5.a5 = t4.a4)
--                              ->  Seq Scan on t5
--                              ->  Hash
--                                    ->  Seq Scan on t4
--                        ->  Materialize
--                              ->  Index Only Scan using t1_pkey on t1
--                  ->  Hash
--                        ->  Seq Scan on t3
--            ->  Index Only Scan using t2_a2_idx on t2
--                  Index Cond: (a2 = ANY (ARRAY[t3.a3, $1, $2, ..., $1023]))
--    Generated hints: /*+ Leading(((((t5 t4) t1) t3) t2)) SeqScan(t5) SeqScan(t4) HashJoin(t4 t5) IndexOnlyScan(t1 t1_pkey) NestLoop(t1 t4 t5) SeqScan(t3) HashJoin(t1 t3 t4 t5) IndexOnlyScan(t2 t2_a2_idx) YbBatchedNL(t1 t2 t3 t4 t5) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (18 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading(((((t5 t4) t1) t3) t2)) Rows(t4 t5 #10000) */ explain (hints on, costs off) select count(*) from t1, t2, t3, t4, t5 where a2=a3 and a2=a4 and a2=a5;
RESET yb_enable_cbo;

-- Query with derived tables but no actual tables. Will have *RESULT* type names in generated hints.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                             QUERY PLAN
--    Nested Loop Left Join
--      ->  Result *RESULT*
--      ->  Nested Loop Left Join
--            ->  Result *RESULT*_1
--            ->  Nested Loop Left Join
--                  Join Filter: false
--                  ->  Result *RESULT*_2
--                  ->  Result *RESULT*_3
--                        One-Time Filter: false
--    Generated hints: /*+ Leading((*RESULT* (*RESULT*_1 (*RESULT*_2 *RESULT*_3)))) NestLoop(*RESULT*_2 *RESULT*_3) NestLoop(*RESULT*_1 *RESULT*_2 *RESULT*_3) NestLoop(*RESULT* *RESULT*_1 *RESULT*_2 *RESULT*_3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) SELECT * FROM
( SELECT 1 as key1 ) sub1
LEFT JOIN
( SELECT sub3.key3, sub4.value2, COALESCE(sub4.value2, 66) as value3 FROM
    ( SELECT 1 as key3 ) sub3
    LEFT JOIN
    ( SELECT sub5.key5, COALESCE(sub6.value1, 1) as value2 FROM
        ( SELECT 1 as key5 ) sub5
        LEFT JOIN
        ( SELECT 2 as key6, 42 as value1 ) sub6
        ON sub5.key5 = sub6.key6
    ) sub4
    ON sub4.key5 = sub3.key3
) sub2
ON sub1.key1 = sub2.key3;
RESET yb_enable_cbo;

-- Lateral join
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan -> Materialize, Seq Scan. Index t1_a1_desc_idx is no longer used (now t2_pkey).
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                   QUERY PLAN
--    Nested Loop
--      ->  Nested Loop
--            ->  Seq Scan on t1 i41
--                  Storage Filter: (a1 > 0)
--            ->  Nested Loop
--                  Join Filter: (i42.a1 = i41.a1)
--                  ->  Index Only Scan using t2_pkey on t2 i81
--                  ->  Materialize
--                        ->  Seq Scan on t1 i42
--      ->  Materialize
--            ->  Seq Scan on t1 i43
--                  Storage Filter: (a1 > 1)
--    Generated hints: /*+ Leading(((i41 (i81 i42)) i43)) SeqScan(i41) IndexOnlyScan(i81 t2_pkey) SeqScan(i42) NestLoop(i42 i81) NestLoop(i41 i42 i81) SeqScan(i43) NestLoop(i41 i42 i43 i81) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (13 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off)
select * from
  t1 as i41,
  lateral
    (select 1 as x from
      (select i41.a1 as lat,
              i42.a1 as loc from
         t2 as i81, t1 as i42) as ss1
      right join t1 as i43 on (i43.a1 > 1)
      where ss1.loc = ss1.lat) as ss2
where i41.a1 > 0;
RESET yb_enable_cbo;

-- Outer joins and VALUES clause.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Hash, Hash Join, Materialize, Seq Scan -> Index Only Scan, Index Scan, YB Batched Nested Loop.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                       QUERY PLAN
--    Nested Loop Left Join
--      Join Filter: ((3) = t2.unn2)
--      ->  YB Batched Nested Loop Join
--            Join Filter: ((t1.ch1 > t2.ch2) AND (t1.unn1 = (11)))
--            ->  Nested Loop Left Join
--                  Join Filter: (t2.b2 = 0)
--                  ->  Seq Scan on t2
--                  ->  Materialize
--                        ->  Result *RESULT*
--            ->  Index Scan using t1_pkey on t1
--                  Index Cond: (unn1 = ANY (ARRAY[(11), $1, $2, ..., $1023]))
--                  Storage Filter: (unn1 < 4)
--      ->  Index Only Scan using t3_pkey on t3
--    Generated hints: /*+ Leading((((t2 *RESULT*) t1) t3)) SeqScan(t2) NestLoop(*RESULT* t2) IndexScan(t1 t1_pkey) YbBatchedNL(*RESULT* t1 t2) IndexOnlyScan(t3 t3_pkey) NestLoop(*RESULT* t1 t2 t3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (14 rows)
SET yb_enable_cbo = legacy_mode;
explain (costs off, hints on)
select a1, b1, a2, b2 from
  t1
  inner join t2
    left join (select v1.x2, v2.y1, 11 AS d1
               from (values(1,0)) v1(x1,x2)
               left join (values(3,1)) v2(y1,y2)
               on v1.x1 = v2.y2) subq1
    on b2 = subq1.x2
  on unn1 = subq1.d1
  left join t3
  on subq1.y1 = unn2
where unn1 < 4 and ch1 > ch2;
RESET yb_enable_cbo;

-- Hints with CTEs. Should work.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan. Index t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                              QUERY PLAN
--    Aggregate
--      CTE cte1
--        ->  Hash Join
--              Hash Cond: (t1.a1 = t0.a0)
--              ->  Hash Join
--                    Hash Cond: (t2.a2 = t1.a1)
--                    ->  Seq Scan on t2
--                    ->  Hash
--                          ->  Seq Scan on t1
--              ->  Hash
--                    ->  Seq Scan on t0
--      ->  Hash Join
--            Hash Cond: (y.a0 = x.a0)
--            Join Filter: (x.a1 < y.a1)
--            ->  CTE Scan on cte1 y
--            ->  Hash
--                  ->  CTE Scan on cte1 x
--    Generated hints: /*+ Leading((y x)) HashJoin(x y) Leading(((t2 t1) t0)) SeqScan(t2) SeqScan(t1) HashJoin(t1 t2) SeqScan(t0) HashJoin(t0 t1 t2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (18 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((y x)) Leading(((t2 t1) t0)) */ explain (hints on, costs off) with cte1 as (select a0, a1 from t0, t1, t2 where a0=a1 and a0=a2) select count(*) from cte1 x, cte1 y where x.a0=y.a0 and x.a1<y.a1;
RESET yb_enable_cbo;

-- Complex query;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Materialize, Memoize, Merge Join, Nested Loop, Seq Scan, Sort -> Hash, Hash Join, Index Only Scan, YB Batched Nested Loop.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            QUERY PLAN
--    Aggregate
--      ->  Hash Join
--            Hash Cond: (t1.a1 = t2.a2)
--            ->  Nested Loop
--                  ->  Index Only Scan using t10_pkey on t10
--                  ->  Materialize
--                        ->  Seq Scan on t1
--            ->  Hash
--                  ->  YB Batched Nested Loop Join
--                        Join Filter: (t2.a2 = t3.a3)
--                        ->  Hash Join
--                              Hash Cond: (t1_1.a1 = t3.a3)
--                              ->  Hash Join
--                                    Hash Cond: (t2_1.a2 = t1_1.a1)
--                                    ->  YB Batched Nested Loop Join
--                                          Join Filter: (t2_1.a2 = t3_1.a3)
--                                          ->  Hash Join
--                                                Hash Cond: (t3_1.a3 = t4_1.a4)
--                                                ->  Hash Join
--                                                      Hash Cond: (t3_1.a3 = t9_1.a9)
--                                                      ->  Hash Join
--                                                            Hash Cond: (t3_1.a3 = t8_1.a8)
--                                                            ->  Hash Join
--                                                                  Hash Cond: (t3_1.a3 = t6_1.a6)
--                                                                  ->  Hash Join
--                                                                        Hash Cond: (t3_1.a3 = t7_1.a7)
--                                                                        ->  Seq Scan on t3 t3_1
--                                                                        ->  Hash
--                                                                              ->  Seq Scan on t7 t7_1
--                                                                                    Storage Filter: (b7 = 1)
--                                                                  ->  Hash
--                                                                        ->  Seq Scan on t6 t6_1
--                                                            ->  Hash
--                                                                  ->  Seq Scan on t8 t8_1
--                                                      ->  Hash
--                                                            ->  Seq Scan on t9 t9_1
--                                                ->  Hash
--                                                      ->  Hash Join
--                                                            Hash Cond: (t5_1.a5 = t4_1.a4)
--                                                            ->  Seq Scan on t5 t5_1
--                                                            ->  Hash
--                                                                  ->  Seq Scan on t4 t4_1
--                                          ->  Index Only Scan using t2_a2_idx on t2 t2_1
--                                                Index Cond: (a2 = ANY (ARRAY[t7_1.a7, $1, $2, ..., $1023]))
--                                    ->  Hash
--                                          ->  Nested Loop
--                                                ->  Index Only Scan using t10_pkey on t10 t10_1
--                                                ->  Materialize
--                                                      ->  Seq Scan on t1 t1_1
--                              ->  Hash
--                                    ->  Hash Join
--                                          Hash Cond: (t3.a3 = t4.a4)
--                                          ->  Hash Join
--                                                Hash Cond: (t3.a3 = t9.a9)
--                                                ->  Hash Join
--                                                      Hash Cond: (t3.a3 = t8.a8)
--                                                      ->  Hash Join
--                                                            Hash Cond: (t3.a3 = t6.a6)
--                                                            ->  Hash Join
--   ... (21 more lines)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select count(*) from t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, (select a1 x from t1, t2, t3, t4, t5, t6, t7, t8, t9, t10 where a1=a2 and a1=a3 and a1=a4 and a1=a5 and a5=a6 and a5=a7 and a5=a8 and a5=a9 and b7=1) dt where a1=a2 and a1=a3 and a1=a4 and a1=a5 and a5=a6 and a5=a7 and a5=a8 and a5=a9 and b7=1 and a1=x;
RESET yb_enable_cbo;

-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     QUERY PLAN
--    Aggregate
--      ->  YB Batched Nested Loop Join
--            Join Filter: (t2.a2 = t1.a1)
--            ->  YB Batched Nested Loop Join
--                  Join Filter: (t2.a2 = t3.a3)
--                  ->  Hash Join
--                        Hash Cond: (t1_1.a1 = t3.a3)
--                        ->  Nested Loop
--                              ->  Seq Scan on t10
--                              ->  Materialize
--                                    ->  YB Batched Nested Loop Join
--                                          Join Filter: (t1_1.a1 = t2_1.a2)
--                                          ->  YB Batched Nested Loop Join
--                                                Join Filter: (t2_1.a2 = t3_1.a3)
--                                                ->  Hash Join
--                                                      Hash Cond: (t3_1.a3 = t9_1.a9)
--                                                      ->  Hash Join
--                                                            Hash Cond: (t3_1.a3 = t4_1.a4)
--                                                            ->  Hash Join
--                                                                  Hash Cond: (t3_1.a3 = t8_1.a8)
--                                                                  ->  Hash Join
--                                                                        Hash Cond: (t3_1.a3 = t6_1.a6)
--                                                                        ->  Hash Join
--                                                                              Hash Cond: (t7_1.a7 = t3_1.a3)
--                                                                              ->  Seq Scan on t7 t7_1
--                                                                                    Storage Filter: (b7 = 1)
--                                                                              ->  Hash
--                                                                                    ->  Seq Scan on t3 t3_1
--                                                                        ->  Hash
--                                                                              ->  Seq Scan on t6 t6_1
--                                                                  ->  Hash
--                                                                        ->  Seq Scan on t8 t8_1
--                                                            ->  Hash
--                                                                  ->  Hash Join
--                                                                        Hash Cond: (t5_1.a5 = t4_1.a4)
--                                                                        ->  Seq Scan on t5 t5_1
--                                                                        ->  Hash
--                                                                              ->  Seq Scan on t4 t4_1
--                                                      ->  Hash
--                                                            ->  Nested Loop
--                                                                  ->  Seq Scan on t10 t10_1
--                                                                  ->  Materialize
--                                                                        ->  Seq Scan on t9 t9_1
--                                                ->  Index Only Scan using t2_a2_idx on t2 t2_1
--                                                      Index Cond: (a2 = ANY (ARRAY[t7_1.a7, $1, $2, ..., $1023]))
--                                          ->  Index Only Scan using t1_a1_asc_idx on t1 t1_1
--                                                Index Cond: (a1 = ANY (ARRAY[t7_1.a7, $1025, $1026, ..., $2047]))
--                        ->  Hash
--                              ->  Hash Join
--                                    Hash Cond: (t3.a3 = t4.a4)
--                                    ->  Hash Join
--                                          Hash Cond: (t3.a3 = t5.a5)
--                                          ->  Hash Join
--                                                Hash Cond: (t3.a3 = t8.a8)
--                                                ->  Hash Join
--                                                      Hash Cond: (t9.a9 = t3.a3)
--                                                      ->  Seq Scan on t9
--                                                      ->  Hash
--                                                            ->  Seq Scan on t3
--   ... (21 more lines)
SET yb_enable_cbo = legacy_mode;
/*+ Leading(((((t10 (((((((t7_1 t3_1) t6_1) t8_1) (t5_1 t4_1)) (t10_1 t9_1)) t2_1) t1_1)) ((((t9 t3) t8) (t6 t5)) (t7 t4))) t2) t1)) SeqScan(t10) SeqScan(t7_1) SeqScan(t3_1) HashJoin(t3_1 t7_1) SeqScan(t6_1) HashJoin(t3_1 t6_1 t7_1) SeqScan(t8_1) HashJoin(t3_1 t6_1 t7_1 t8_1) SeqScan(t5_1) SeqScan(t4_1) HashJoin(t4_1 t5_1) HashJoin(t3_1 t4_1 t5_1 t6_1 t7_1 t8_1) SeqScan(t10_1) SeqScan(t9_1) NestLoop(t10_1 t9_1) HashJoin(t10_1 t3_1 t4_1 t5_1 t6_1 t7_1 t8_1 t9_1) IndexOnlyScan(t2_1 t2_a2_idx) YbBatchedNL(t10_1 t2_1 t3_1 t4_1 t5_1 t6_1 t7_1 t8_1 t9_1) IndexOnlyScan(t1_1 t1_a1_asc_idx) YbBatchedNL(t10_1 t1_1 t2_1 t3_1 t4_1 t5_1 t6_1 t7_1 t8_1 t9_1) NestLoop(t10 t10_1 t1_1 t2_1 t3_1 t4_1 t5_1 t6_1 t7_1 t8_1 t9_1) SeqScan(t9) SeqScan(t3) HashJoin(t3 t9) SeqScan(t8) HashJoin(t3 t8 t9) SeqScan(t6) SeqScan(t5) HashJoin(t5 t6) HashJoin(t3 t5 t6 t8 t9) SeqScan(t7) SeqScan(t4) HashJoin(t4 t7) HashJoin(t3 t4 t5 t6 t7 t8 t9) HashJoin(t10 t10_1 t1_1 t2_1 t3 t3_1 t4 t4_1 t5 t5_1 t6 t6_1 t7 t7_1 t8 t8_1 t9 t9_1) IndexOnlyScan(t2 t2_a2_idx) YbBatchedNL(t10 t10_1 t1_1 t2 t2_1 t3 t3_1 t4 t4_1 t5 t5_1 t6 t6_1 t7 t7_1 t8 t8_1 t9 t9_1) IndexOnlyScan(t1 t1_a1_asc_idx) YbBatchedNL(t1 t10 t10_1 t1_1 t2 t2_1 t3 t3_1 t4 t4_1 t5 t5_1 t6 t6_1 t7 t7_1 t8 t8_1 t9 t9_1) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.10) Set(parallel_setup_cost 1000.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 20) Set(join_collapse_limit 20) Set(geqo false) */ explain (hints on, costs off) select count(*) from t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, (select a1 x from t1, t2, t3, t4, t5, t6, t7, t8, t9, t10 where a1=a2 and a1=a3 and a1=a4 and a1=a5 and a5=a6 and a5=a7 and a5=a8 and a5=a9 and b7=1) dt where a1=a2 and a1=a3 and a1=a4 and a1=a5 and a5=a6 and a5=a7 and a5=a8 and a5=a9 and b7=1 and a1=x;
RESET yb_enable_cbo;

-- Correlated subquery with multiple blocks. Should not give any warnings/errors.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan -> Materialize, Seq Scan. Index t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                               QUERY PLAN
--    Nested Loop Left Join
--      Join Filter: ((t1.a1 = t2.a2) OR (NOT (ANY ((t1.b1 + t2.b2) = (SubPlan any_1).col1))))
--      InitPlan expr_1
--        ->  Aggregate
--              ->  Nested Loop
--                    Join Filter: (t4_1.a4 <> t5_1.a5)
--                    ->  Seq Scan on t5 t5_1
--                    ->  Materialize
--                          ->  Seq Scan on t4 t4_1
--      ->  Seq Scan on t1
--            Storage Filter: (a1 < (InitPlan expr_1).col1)
--      ->  Materialize
--            ->  Seq Scan on t2
--      SubPlan any_1
--        ->  Hash Join
--              Hash Cond: (t3.a3 = t5.a5)
--              ->  Hash Join
--                    Hash Cond: (t4.a4 = t3.a3)
--                    ->  Seq Scan on t4
--                    ->  Hash
--                          ->  Seq Scan on t3
--                                Storage Filter: (c3 <> (t1.c1 - t2.c2))
--              ->  Hash
--                    ->  Seq Scan on t5
--    Generated hints: /*+ Leading((t1 t2)) SeqScan(t1) SeqScan(t2) NestLoop(t1 t2) Leading(((t4 t3) t5)) SeqScan(t4) SeqScan(t3) HashJoin(t3 t4) SeqScan(t5) HashJoin(t3 t4 t5) Leading((t5_1 t4_1)) SeqScan(t5_1) SeqScan(t4_1) NestLoop(t4_1 t5_1) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (25 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select * from t1 left join t2 on a1=a2 or b1+b2 not in (select b3 from t3, t4, t5 where a3=a4 and a3=a5 and c3 != c1-c2) where a1 < (select max(a4) from t4, t5 where a4 != a5);
RESET yb_enable_cbo;

-- Try a view that is a security barrier. Should see an inherited hint alias.
create temporary view v1(x, y, z) with(security_barrier) as select a1, a2, a3 from t1 right join t2 on a1+1=a2 join t3 on b2=b3;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Index Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan, YB Batched Nested Loop. Index t2_a2_idx, t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                      QUERY PLAN
--    Aggregate
--      ->  Hash Join
--            Hash Cond: (t1.a1 = t1_1.a1)
--            ->  Seq Scan on t1
--            ->  Hash
--                  ->  YB Batched Nested Loop Join
--                        Join Filter: (t1_1.a1 = t2.unn2)
--                        ->  Hash Join (Hint Alias : v1)
--                              Hash Cond: ((t2_1.a2 = t1_1.a1) AND (t2_1.b2 = t3.b3))
--                              ->  Seq Scan on t2 t2_1
--                              ->  Hash
--                                    ->  Hash Join
--                                          Hash Cond: (t3.a3 = t1_1.a1)
--                                          ->  Seq Scan on t3
--                                          ->  Hash
--                                                ->  Seq Scan on t1 t1_1
--                                                      Storage Filter: ((a1 + 1) = a1)
--                        ->  Index Scan using t2_pkey on t2
--                              Index Cond: (unn2 = ANY (ARRAY[t1_1.a1, $1, $2, ..., $1023]))
--    Generated hints: /*+ Leading((t1 (v1 t2))) SeqScan(t1) IndexScan(t2 t2_pkey) YbBatchedNL(t2 v1) HashJoin(t1 t2 v1) Leading((t2_1 (t3 t1_1))) SeqScan(t2_1) SeqScan(t3) SeqScan(t1_1) HashJoin(t1_1 t3) HashJoin(t1_1 t2_1 t3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (20 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select sum(a1+x) from v1, t1, t2 where x=a1 and x=y and y=z and z=unn2;
RESET yb_enable_cbo;

-- View on a view. Should see 2 inherited hint aliases and no warnings/errors.
create temporary view v2(x, y, z) as select x, y, z from v1 where x<5 group by x, y, z ;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Index Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan, Sort. Index t1_a1_desc_idx, t2_a2_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                      QUERY PLAN
--    Aggregate
--      ->  Hash Join
--            Hash Cond: (t1.a1 = t1_1.a1)
--            ->  Seq Scan on t1
--            ->  Hash
--                  ->  YB Batched Nested Loop Join
--                        Join Filter: (t1_1.a1 = t2.unn2)
--                        Sort Keys: t1_1.a1
--                        ->  Group (Hint Alias : v2)
--                              Group Key: t1_1.a1
--                              ->  Sort
--                                    Sort Key: t1_1.a1
--                                    ->  Hash Join (Hint Alias : v1)
--                                          Hash Cond: ((t2_1.a2 = t1_1.a1) AND (t2_1.b2 = t3.b3))
--                                          ->  Seq Scan on t2 t2_1
--                                          ->  Hash
--                                                ->  Hash Join
--                                                      Hash Cond: (t3.a3 = t1_1.a1)
--                                                      ->  Seq Scan on t3
--                                                      ->  Hash
--                                                            ->  Seq Scan on t1 t1_1
--                                                                  Storage Filter: ((a1 < 5) AND ((a1 + 1) = a1))
--                        ->  Index Scan using t2_pkey on t2
--                              Index Cond: (unn2 = ANY (ARRAY[t1_1.a1, $1, $2, ..., $1023]))
--    Generated hints: /*+ Leading((t1 (v2 t2))) SeqScan(t1) IndexScan(t2 t2_pkey) YbBatchedNL(t2 v2) HashJoin(t1 t2 v2) Leading((t2_1 (t3 t1_1))) SeqScan(t2_1) SeqScan(t3) SeqScan(t1_1) HashJoin(t1_1 t3) HashJoin(t1_1 t2_1 t3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (25 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select sum(a1+x) from v2, t1, t2 where x=a1 and x=y and y=z and z=unn2;
RESET yb_enable_cbo;

-- Views with set ops. Should get no warnings/errors.
create temporary view v3 as select a7, a8, a9 z from t7, t8, t9 where a7=a8 and a7=a9 union select a7, a8, a9 from t7, t8, t9 where a7=a8 and a7=a9;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                                                   QUERY PLAN
--    Hash Join
--      Hash Cond: (t9.a9 = t9_1.a9)
--      ->  Seq Scan on t9
--      ->  Hash
--            ->  HashAggregate (Hint Alias : v3)
--                  Group Key: t7.a7, t8.a8, t9_1.a9
--                  ->  Append
--                        ->  Hash Join
--                              Hash Cond: (t7.a7 = t9_1.a9)
--                              ->  Hash Join
--                                    Hash Cond: (t8.a8 = t7.a7)
--                                    ->  Seq Scan on t8
--                                    ->  Hash
--                                          ->  Seq Scan on t7
--                              ->  Hash
--                                    ->  Seq Scan on t9 t9_1
--                        ->  Hash Join
--                              Hash Cond: (t7_1.a7 = t9_2.a9)
--                              ->  Hash Join
--                                    Hash Cond: (t8_1.a8 = t7_1.a7)
--                                    ->  Seq Scan on t8 t8_1
--                                    ->  Hash
--                                          ->  Seq Scan on t7 t7_1
--                              ->  Hash
--                                    ->  Seq Scan on t9 t9_2
--    Generated hints: /*+ Leading((t9 v3)) SeqScan(t9) HashJoin(t9 v3) Leading(((t8 t7) t9_1)) SeqScan(t8) SeqScan(t7) HashJoin(t7 t8) SeqScan(t9_1) HashJoin(t7 t8 t9_1) Leading(((t8_1 t7_1) t9_2)) SeqScan(t8_1) SeqScan(t7_1) HashJoin(t7_1 t8_1) SeqScan(t9_2) HashJoin(t7_1 t8_1 t9_2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (26 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select * from v3, t9 where z=a9;
RESET yb_enable_cbo;

create temporary view v4 as select a7, a8, a9 z from t7, t8, t9 where a7=a8 and a7=a9 intersect all select a7, a8, a9 from t7, t8, t9 where a7=a8 and a7=a9;
-- TODO(#33985): the hints generated from this plan have a syntax error, which
-- the internal hint test reports; expected: no warnings or errors.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--   INFO:  pg_hint_plan: hint syntax error at or near "((t8_1 t7_1) t9_2)) SeqScan(t8) SeqScan(t7) HashJoin(t7 t8) SeqScan(t9_1) HashJoin(t7 t8 t9_1) SeqScan(t8_1) SeqScan(t7_1) HashJoin(t7_1 t8_1) SeqScan(t9_2) HashJoin(t7_1 t8_1 t9_2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) "
--   DETAIL:  Closing parenthesis is necessary.
--   WARNING:  errors found in hints
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                                                                                                                                              QUERY PLAN
--    Hash Join
--      Hash Cond: (t9.a9 = t9_1.a9)
--      ->  Seq Scan on t9
--      ->  Hash
--            ->  HashSetOp Intersect All (Hint Alias : v4)
--                  ->  Hash Join
--                        Hash Cond: (t7.a7 = t9_1.a9)
--                        ->  Hash Join
--                              Hash Cond: (t8.a8 = t7.a7)
--                              ->  Seq Scan on t8
--                              ->  Hash
--                                    ->  Seq Scan on t7
--                        ->  Hash
--                              ->  Seq Scan on t9 t9_1
--                  ->  Hash Join
--                        Hash Cond: (t7_1.a7 = t9_2.a9)
--                        ->  Hash Join
--                              Hash Cond: (t8_1.a8 = t7_1.a7)
--                              ->  Seq Scan on t8 t8_1
--                              ->  Hash
--                                    ->  Seq Scan on t7 t7_1
--                        ->  Hash
--                              ->  Seq Scan on t9 t9_2
--    Generated hints: /*+ Leading((t9 v4)) SeqScan(t9) HashJoin(t9 v4) Leading(((t8 t7) t9_1)((t8_1 t7_1) t9_2)) SeqScan(t8) SeqScan(t7) HashJoin(t7 t8) SeqScan(t9_1) HashJoin(t7 t8 t9_1) SeqScan(t8_1) SeqScan(t7_1) HashJoin(t7_1 t8_1) SeqScan(t9_2) HashJoin(t7_1 t8_1 t9_2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (24 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select * from v4, t9 where z=a9;
RESET yb_enable_cbo;

create temporary view v5 as select a7, a8, a9 z from t7, t8, t9 where a7=a8 and a7=a9 except all select a7, a8, a9 from t7, t8, t9 where a7=a8 and a7=a9;
-- TODO(#33985): the hints generated from this plan have a syntax error, which
-- the internal hint test reports; expected: no warnings or errors.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--   INFO:  pg_hint_plan: hint syntax error at or near "((t8_1 t7_1) t9_2)) SeqScan(t8) SeqScan(t7) HashJoin(t7 t8) SeqScan(t9_1) HashJoin(t7 t8 t9_1) SeqScan(t8_1) SeqScan(t7_1) HashJoin(t7_1 t8_1) SeqScan(t9_2) HashJoin(t7_1 t8_1 t9_2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) "
--   DETAIL:  Closing parenthesis is necessary.
--   WARNING:  errors found in hints
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                                                                                                                                              QUERY PLAN
--    Hash Join
--      Hash Cond: (t9.a9 = t9_1.a9)
--      ->  Seq Scan on t9
--      ->  Hash
--            ->  HashSetOp Except All (Hint Alias : v5)
--                  ->  Hash Join
--                        Hash Cond: (t7.a7 = t9_1.a9)
--                        ->  Hash Join
--                              Hash Cond: (t8.a8 = t7.a7)
--                              ->  Seq Scan on t8
--                              ->  Hash
--                                    ->  Seq Scan on t7
--                        ->  Hash
--                              ->  Seq Scan on t9 t9_1
--                  ->  Hash Join
--                        Hash Cond: (t7_1.a7 = t9_2.a9)
--                        ->  Hash Join
--                              Hash Cond: (t8_1.a8 = t7_1.a7)
--                              ->  Seq Scan on t8 t8_1
--                              ->  Hash
--                                    ->  Seq Scan on t7 t7_1
--                        ->  Hash
--                              ->  Seq Scan on t9 t9_2
--    Generated hints: /*+ Leading((t9 v5)) SeqScan(t9) HashJoin(t9 v5) Leading(((t8 t7) t9_1)((t8_1 t7_1) t9_2)) SeqScan(t8) SeqScan(t7) HashJoin(t7 t8) SeqScan(t9_1) HashJoin(t7 t8 t9_1) SeqScan(t8_1) SeqScan(t7_1) HashJoin(t7_1 t8_1) SeqScan(t9_2) HashJoin(t7_1 t8_1 t9_2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (24 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select * from v5, t9 where z=a9;
RESET yb_enable_cbo;

CREATE OR REPLACE FUNCTION func1(integer, integer) RETURNS integer
    AS 'select count(*) from t1, t2 where a1<$1 and b2>$2 and a1=a2;'
    LANGUAGE SQL
    IMMUTABLE
    RETURNS NULL ON NULL INPUT;

-- Scalar function should be OK.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan, Memoize -> Materialize, Seq Scan. Index t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                QUERY PLAN
--    Nested Loop
--      ->  Nested Loop
--            Join Filter: (t1.a1 < t2.a2)
--            ->  Seq Scan on t2
--            ->  Materialize
--                  ->  Seq Scan on t1
--                        Storage Filter: (a1 = 0)
--      ->  Materialize
--            ->  Seq Scan on t3
--                  Storage Filter: (a3 = 0)
--    Generated hints: /*+ Leading(((t2 t1) t3)) SeqScan(t2) SeqScan(t1) NestLoop(t1 t2) SeqScan(t3) NestLoop(t1 t2 t3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select * from t1, t2, t3 where a1<a2 and a1=a3 and a1=func1(1, 2);
RESET yb_enable_cbo;

CREATE OR REPLACE FUNCTION func2(integer, integer) RETURNS TABLE(f1 int, f2 text)
     AS '/*+ Leading((t2 t1)) MergeJoin(t1 t2) */ select a1, a2 from t1, t2 where a1<$1 and b2>$2 and a1=a2;'
    LANGUAGE SQL;

-- Table function should be OK.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize -> Materialize, Seq Scan. Index t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                QUERY PLAN
--    Hash Join
--      Hash Cond: (t1.a1 = t3.a3)
--      ->  Nested Loop
--            Join Filter: (t1.a1 < t2.a2)
--            ->  Seq Scan on t2
--            ->  Materialize
--                  ->  Seq Scan on t1
--      ->  Hash
--            ->  Hash Join
--                  Hash Cond: (funky.f1 = t3.a3)
--                  ->  Function Scan on func2 funky
--                  ->  Hash
--                        ->  Seq Scan on t3
--    Generated hints: /*+ Leading(((t2 t1) (funky t3))) SeqScan(t2) SeqScan(t1) NestLoop(t1 t2) SeqScan(t3) HashJoin(funky t3) HashJoin(funky t1 t2 t3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (14 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select f2 from t1, t2, t3, func2(1, 2) funky where a1<a2 and a1=a3 and a3=f1 ;
RESET yb_enable_cbo;

-- Make sure uniqueness can be proved using indices for hinted query generated for internal hint test.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Memoize, Nested Loop -> Hash, Hash Join, YB Batched Nested Loop. Index t1_a1_desc_idx is no longer used (now t1_pkey).
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                              QUERY PLAN
--    YB Batched Nested Loop Join
--      Join Filter: (t1.a1 = t2.a2)
--      ->  Hash Join
--            Hash Cond: (t3.a3 = t1.a1)
--            ->  Seq Scan on t3
--            ->  Hash
--                  ->  Index Scan using t1_pkey on t1
--                        Index Cond: (unn1 = 1)
--      ->  Index Only Scan using t2_a2_idx on t2
--            Index Cond: (a2 = ANY (ARRAY[t1.a1, $1, $2, ..., $1023]))
--    Generated hints: /*+ Leading(((t3 t1) t2)) SeqScan(t3) IndexScan(t1 t1_pkey) HashJoin(t1 t3) IndexOnlyScan(t2 t2_a2_idx) YbBatchedNL(t1 t2 t3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) select 1 from t2, t3, t1 where a1=a2 and a1=a3 and unn1=1;
RESET yb_enable_cbo;

-- Check hint generation for partitioned tables.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Merge Append, Merge Join, Sort -> Append, Hash, Hash Join, Seq Scan. Index iprt1_p1_a_asc is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                            QUERY PLAN
--    Aggregate
--      ->  Hash Join
--            Hash Cond: (p2.a = p1.a)
--            ->  Append
--                  ->  Seq Scan on prt2_p1 p2_1
--                  ->  Seq Scan on prt2_p2 p2_2
--                  ->  Seq Scan on prt2_p3 p2_3
--            ->  Hash
--                  ->  Append
--                        ->  Seq Scan on prt1_p1 p1_1
--                        ->  Seq Scan on prt1_p2 p1_2
--                        ->  Seq Scan on prt1_p3 p1_3
--    Generated hints: /*+ Leading((p2 p1)) HashJoin(p1 p2) SeqScan(p2_1) SeqScan(p2_2) SeqScan(p2_3) SeqScan(p1_1) SeqScan(p1_2) SeqScan(p1_3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (13 rows)
SET yb_enable_cbo = legacy_mode;
/*
 * Make sure individual partitions can be hinted corretcly.
 */
explain (hints on, costs off) select count(*) from prt1 p1 join prt2 p2 on p1.a=p2.a;
RESET yb_enable_cbo;

-- Partitioned table where all partition-wise joins are forced to be merge joins. Should give no warnings/errors.
SET enable_partitionwise_join to true;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                          QUERY PLAN
--    Merge Append
--      Sort Key: t1.a
--      ->  Merge Join
--            Merge Cond: (t1_1.a = t2_1.b)
--            ->  Sort
--                  Sort Key: t1_1.a
--                  ->  Seq Scan on prt1_p1 t1_1
--                        Storage Filter: (b = 0)
--            ->  Sort
--                  Sort Key: t2_1.b
--                  ->  Seq Scan on prt2_p1 t2_1
--      ->  Merge Join
--            Merge Cond: (t1_2.a = t2_2.b)
--            ->  Sort
--                  Sort Key: t1_2.a
--                  ->  Seq Scan on prt1_p2 t1_2
--                        Storage Filter: (b = 0)
--            ->  Sort
--                  Sort Key: t2_2.b
--                  ->  Seq Scan on prt2_p2 t2_2
--      ->  Merge Join
--            Merge Cond: (t1_3.a = t2_3.b)
--            ->  Sort
--                  Sort Key: t1_3.a
--                  ->  Seq Scan on prt1_p3 t1_3
--                        Storage Filter: (b = 0)
--            ->  Sort
--                  Sort Key: t2_3.b
--                  ->  Seq Scan on prt2_p3 t2_3
--    Generated hints: /*+ Leading((t1_1 t2_1)) SeqScan(t1_1) SeqScan(t2_1) MergeJoin(t1_1 t2_1) Leading((t1_2 t2_2)) SeqScan(t1_2) SeqScan(t2_2) MergeJoin(t1_2 t2_2) Leading((t1_3 t2_3)) SeqScan(t1_3) SeqScan(t2_3) MergeJoin(t1_3 t2_3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (30 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Mergejoin(t1 t2) */ explain (hints on, costs off) SELECT t1.a, t1.c, t2.b, t2.c FROM prt1 t1, prt2 t2 WHERE t1.a = t2.b AND t1.b = 0 ORDER BY t1.a, t2.b;
RESET yb_enable_cbo;

-- Leading on partitioned tables with partitionwise joins enabled. The partition joins follow
-- the hinted order too, but the Leading hint registers only the join at the parent level,
-- which ranks ahead of any partitionwise plan, so the hinted order is planned there.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                            QUERY PLAN
--    Sort
--      Sort Key: t1.a
--      ->  Hash Join
--            Hash Cond: (t2.b = t1.a)
--            ->  Append
--                  ->  Seq Scan on prt2_p1 t2_1
--                  ->  Seq Scan on prt2_p2 t2_2
--                  ->  Seq Scan on prt2_p3 t2_3
--            ->  Hash
--                  ->  Append
--                        ->  Seq Scan on prt1_p1 t1_1
--                              Storage Filter: (b = 0)
--                        ->  Seq Scan on prt1_p2 t1_2
--                              Storage Filter: (b = 0)
--                        ->  Seq Scan on prt1_p3 t1_3
--                              Storage Filter: (b = 0)
--    Generated hints: /*+ Leading((t2 t1)) HashJoin(t1 t2) SeqScan(t2_1) SeqScan(t2_2) SeqScan(t2_3) SeqScan(t1_1) SeqScan(t1_2) SeqScan(t1_3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((t2 t1)) HashJoin(t1 t2) */ explain (hints on, costs off) SELECT t1.a, t1.c, t2.b, t2.c FROM prt1 t1, prt2 t2 WHERE t1.a = t2.b AND t1.b = 0 ORDER BY t1.a, t2.b;
RESET yb_enable_cbo;

-- Hint/join 2 partitions individually and union results. Should be OK.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                      QUERY PLAN
--    Aggregate
--      ->  Append
--            ->  Subquery Scan on unnamed_subquery
--                  ->  Merge Join
--                        Merge Cond: (((t1.a + 1)) = t2.b)
--                        ->  Sort
--                              Sort Key: ((t1.a + 1))
--                              ->  Index Scan using iprt1_p1_a on prt1_p1 t1
--                                    Index Cond: (a = 5)
--                        ->  Sort
--                              Sort Key: t2.b
--                              ->  Seq Scan on prt2_p1 t2
--            ->  Subquery Scan on unnamed_subquery_1
--                  ->  Nested Loop
--                        ->  Index Only Scan using iprt1_p2_a on prt1_p2 t1_1
--                              Index Cond: (a = 10)
--                        ->  Index Scan using iprt2_p2_b on prt2_p2 t2_1
--                              Index Cond: (b = 10)
--    Generated hints: /*+ Leading((t1 t2)) IndexScan(t1 iprt1_p1_a) SeqScan(t2) MergeJoin(t1 t2) Leading((t1_1 t2_1)) IndexOnlyScan(t1_1 iprt1_p2_a) IndexScan(t2_1 iprt2_p2_b) NestLoop(t1_1 t2_1) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (19 rows)
SET yb_enable_cbo = legacy_mode;
/*+ NestLoop(t1_1 t2_1) Leading(t2_1 t1_1) MergeJoin(t1 t2) Leading((t1 t2)) IndexScan(t1 iprt1_p1_a) IndexScan(t2_1 iprt2_p2_b) */ explain (hints on, costs off) select count(*) from (select *
 from prt1_p1 t1, prt2_p1 t2 where t1.a+1=t2.b and t1.a=5 union all select * from prt1_p2 t1, prt2_p2 t2 where t1.a=t2.b and t1.a=10) dt;
RESET yb_enable_cbo;

-- Turn off join partitioning and try hinting. Should work fine.
SET enable_partitionwise_join to false;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                            QUERY PLAN
--    Sort
--      Sort Key: t1.a
--      ->  Hash Join
--            Hash Cond: (t2.b = t1.a)
--            ->  Append
--                  ->  Seq Scan on prt2_p1 t2_1
--                  ->  Seq Scan on prt2_p2 t2_2
--                  ->  Seq Scan on prt2_p3 t2_3
--            ->  Hash
--                  ->  Append
--                        ->  Seq Scan on prt1_p1 t1_1
--                              Storage Filter: (b = 0)
--                        ->  Seq Scan on prt1_p2 t1_2
--                              Storage Filter: (b = 0)
--                        ->  Seq Scan on prt1_p3 t1_3
--                              Storage Filter: (b = 0)
--    Generated hints: /*+ Leading((t2 t1)) HashJoin(t1 t2) SeqScan(t2_1) SeqScan(t2_2) SeqScan(t2_3) SeqScan(t1_1) SeqScan(t1_2) SeqScan(t1_3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((t2 t1)) HashJoin(t1 t2) */ explain (hints on, costs off) SELECT t1.a, t1.c, t2.b, t2.c FROM prt1 t1, prt2 t2 WHERE t1.a = t2.b AND t1.b = 0 ORDER BY t1.a, t2.b;
RESET yb_enable_cbo;

-- Make sure the internal hint test passes.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                            QUERY PLAN
--    Sort
--      Sort Key: t1.a
--      ->  Hash Join
--            Hash Cond: (t2.b = t1.a)
--            ->  Append
--                  ->  Seq Scan on prt2_p1 t2_1
--                  ->  Seq Scan on prt2_p2 t2_2
--                  ->  Seq Scan on prt2_p3 t2_3
--            ->  Hash
--                  ->  Append
--                        ->  Seq Scan on prt1_p1 t1_1
--                              Storage Filter: (b = 0)
--                        ->  Seq Scan on prt1_p2 t1_2
--                              Storage Filter: (b = 0)
--                        ->  Seq Scan on prt1_p3 t1_3
--                              Storage Filter: (b = 0)
--    Generated hints: /*+ Leading((t2 t1)) HashJoin(t1 t2) SeqScan(t2_1) SeqScan(t2_2) SeqScan(t2_3) SeqScan(t1_1) SeqScan(t1_2) SeqScan(t1_3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) SELECT t1.a, t1.c, t2.b, t2.c FROM prt1 t1, prt2 t2 WHERE t1.a = t2.b AND t1.b = 0 ORDER BY t1.a, t2.b;
RESET yb_enable_cbo;

-- Test hint table using query id instead of query text.
create extension if not exists pg_hint_plan;
set pg_hint_plan.enable_hint_table to on;

delete from hint_plan.hints;

-- Query id is expected to be -7371982929224359937 for 'select * from information_schema.columns'.
INSERT INTO hint_plan.hints (query_id, application_name, hints) VALUES (-7371982929224359937, '', 'Leading(((dep seq) ((co nco) (nt (((((c a) t) (bt nbt)) ad) nc))))) set(yb_prefer_bnl false) set(yb_enable_batchednl false) Set(from_collapse_limit 12) Set(join_collapse_limit 12) Set(geqo false)');

select * from hint_plan.hints;

-- TODO(#36091): the hint table row is keyed by PG15's query id, so it never
-- matches and the query plans without hints.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Materialize, Memoize, Merge Join, Nested Loop, Seq Scan, Sort, YB Batched Nested Loop -> Hash, Hash Join, Index Scan. Index pg_class_relname_nsp_index is no longer used (now pg_class_oid_index, pg_sequence_seqrelid_index).
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   QUERY PLAN
--    Hash Left Join
--      Output: (current_database())::information_schema.sql_identifier, (nc.nspname)::information_schema.sql_identifier, (c.relname)::information_schema.sql_identifier, (a.attname)::information_schema.sql_identifier, (a.attnum)::information_schema.cardinal_number, (CASE WHEN (a.attgenerated = ''::"char") THEN pg_get_expr(ad.adbin, ad.adrelid) ELSE NULL::text END)::information_schema.character_data, (CASE WHEN (a.attnotnull OR ((t.typtype = 'd'::"char") AND t.typnotnull)) THEN 'NO'::text ELSE 'YES'::text END)::information_schema.yes_or_no, (CASE WHEN (t.typtype = 'd'::"char") THEN CASE WHEN ((bt.typelem <> '0'::oid) AND (bt.typlen = '-1'::integer)) THEN 'ARRAY'::text WHEN (nbt.nspname = 'pg_catalog'::name) THEN format_type(t.typbasetype, NULL::integer) ELSE 'USER-DEFINED'::text END ELSE CASE WHEN ((t.typelem <> '0'::oid) AND (t.typlen = '-1'::integer)) THEN 'ARRAY'::text WHEN (nt.nspname = 'pg_catalog'::name) THEN format_type(a.atttypid, NULL::integer) ELSE 'USER-DEFINED'::text END END)::information_schema.character_data, (information_schema._pg_char_max_length(information_schema._pg_truetypid(a.*, t.*), information_schema._pg_truetypmod(a.*, t.*)))::information_schema.cardinal_number, (information_schema._pg_char_octet_length(information_schema._pg_truetypid(a.*, t.*), information_schema._pg_truetypmod(a.*, t.*)))::information_schema.cardinal_number, (information_schema._pg_numeric_precision(information_schema._pg_truetypid(a.*, t.*), information_schema._pg_truetypmod(a.*, t.*)))::information_schema.cardinal_number, (information_schema._pg_numeric_precision_radix(information_schema._pg_truetypid(a.*, t.*), information_schema._pg_truetypmod(a.*, t.*)))::information_schema.cardinal_number, (information_schema._pg_numeric_scale(information_schema._pg_truetypid(a.*, t.*), information_schema._pg_truetypmod(a.*, t.*)))::information_schema.cardinal_number, (information_schema._pg_datetime_precision(information_schema._pg_truetypid(a.*, t.*), information_schema._pg_truetypmod(a.*, t.*)))::information_schema.cardinal_number, (information_schema._pg_interval_type(information_schema._pg_truetypid(a.*, t.*), information_schema._pg_truetypmod(a.*, t.*)))::information_schema.character_data, (NULL::integer)::information_schema.cardinal_number, NULL::information_schema.sql_identifier, NULL::information_schema.sql_identifier, NULL::information_schema.sql_identifier, (CASE WHEN (nco.nspname IS NOT NULL) THEN current_database() ELSE NULL::name END)::information_schema.sql_identifier, (nco.nspname)::information_schema.sql_identifier, (co.collname)::information_schema.sql_identifier, (CASE WHEN (t.typtype = 'd'::"char") THEN current_database() ELSE NULL::name END)::information_schema.sql_identifier, (CASE WHEN (t.typtype = 'd'::"char") THEN nt.nspname ELSE NULL::name END)::information_schema.sql_identifier, (CASE WHEN (t.typtype = 'd'::"char") THEN t.typname ELSE NULL::name END)::information_schema.sql_identifier, (current_database())::information_schema.sql_identifier, (COALESCE(nbt.nspname, nt.nspname))::information_schema.sql_identifier, (COALESCE(bt.typname, t.typname))::information_schema.sql_identifier, NULL::information_schema.sql_identifier, NULL::information_schema.sql_identifier, NULL::information_schema.sql_identifier, (NULL::integer)::information_schema.cardinal_number, (a.attnum)::information_schema.sql_identifier, ('NO'::character varying(3))::information_schema.yes_or_no, (CASE WHEN (a.attidentity = ANY ('{a,d}'::"char"[])) THEN 'YES'::text ELSE 'NO'::text END)::information_schema.yes_or_no, (CASE a.attidentity WHEN 'a'::"char" THEN 'ALWAYS'::text WHEN 'd'::"char" THEN 'BY DEFAULT'::text ELSE NULL::text END)::information_schema.character_data, (seq.seqstart)::information_schema.character_data, (seq.seqincrement)::information_schema.character_data, (seq.seqmax)::information_schema.character_data, (seq.seqmin)::information_schema.character_data, (CASE WHEN seq.seqcycle THEN 'YES'::text ELSE 'NO'::text END)::information_schema.yes_or_no, (CASE WHEN (a.attgenerated <> ''::"char") THEN 'ALWAYS'::text ELSE 'NEVER'::text END)::information_schema.character_data, (CASE WHEN (a.attgenerated <> ''::"char") THEN pg_get_expr(ad.adbin, ad.adrelid) ELSE NULL::text END)::information_schema.character_data, (CASE WHEN ((c.relkind = ANY ('{r,p}'::"char"[])) OR ((c.relkind = ANY ('{v,f}'::"char"[])) AND pg_column_is_updatable((c.oid)::regclass, a.attnum, false))) THEN 'YES'::text ELSE 'NO'::text END)::information_schema.yes_or_no
--      Hash Cond: (a.attcollation = co.oid)
--      ->  Hash Left Join
--            Output: t.typtype, t.typnotnull, t.typbasetype, t.typelem, t.typlen, t.*, t.typname, bt.typelem, bt.typlen, bt.typname, nbt.nspname, a.attname, a.attnum, a.attgenerated, a.attnotnull, a.atttypid, a.*, a.attidentity, a.attcollation, ad.adbin, ad.adrelid, c.relname, c.relkind, c.oid, nc.nspname, nt.nspname, seq.seqstart, seq.seqincrement, seq.seqmax, seq.seqmin, seq.seqcycle
--            Hash Cond: ((c.oid = dep.refobjid) AND (a.attnum = dep.refobjsubid))
--            ->  Hash Join
--                  Output: t.typtype, t.typnotnull, t.typbasetype, t.typelem, t.typlen, t.*, t.typname, bt.typelem, bt.typlen, bt.typname, nbt.nspname, a.attname, a.attnum, a.attgenerated, a.attnotnull, a.atttypid, a.*, a.attidentity, a.attcollation, ad.adbin, ad.adrelid, c.relname, c.relkind, c.oid, nc.nspname, nt.nspname
--                  Inner Unique: true
--                  Hash Cond: (t.typnamespace = nt.oid)
--                  ->  Hash Left Join
--                        Output: t.typtype, t.typnotnull, t.typbasetype, t.typelem, t.typlen, t.*, t.typname, t.typnamespace, bt.typelem, bt.typlen, bt.typname, nbt.nspname, a.attname, a.attnum, a.attgenerated, a.attnotnull, a.atttypid, a.*, a.attidentity, a.attcollation, ad.adbin, ad.adrelid, c.relname, c.relkind, c.oid, nc.nspname
--                        Inner Unique: true
--                        Hash Cond: ((a.attrelid = ad.adrelid) AND (a.attnum = ad.adnum))
--                        ->  Hash Left Join
--                              Output: t.typtype, t.typnotnull, t.typbasetype, t.typelem, t.typlen, t.*, t.typname, t.typnamespace, bt.typelem, bt.typlen, bt.typname, nbt.nspname, a.attname, a.attnum, a.attgenerated, a.attnotnull, a.atttypid, a.*, a.attidentity, a.attrelid, a.attcollation, c.relname, c.relkind, c.oid, nc.nspname
--                              Hash Cond: (t.typbasetype = bt.oid)
--                              Join Filter: (t.typtype = 'd'::"char")
--                              ->  Hash Join
--                                    Output: a.attname, a.attnum, a.attgenerated, a.attnotnull, a.atttypid, a.*, a.attidentity, a.attrelid, a.attcollation, c.relname, c.relkind, c.oid, nc.nspname, t.typtype, t.typnotnull, t.typbasetype, t.typelem, t.typlen, t.*, t.typname, t.typnamespace
--                                    Inner Unique: true
--                                    Hash Cond: (a.atttypid = t.oid)
--                                    ->  YB Batched Nested Loop Join
--                                          Output: a.attname, a.attnum, a.attgenerated, a.attnotnull, a.atttypid, a.*, a.attidentity, a.attrelid, a.attcollation, c.relname, c.relkind, c.oid, nc.nspname
--                                          Join Filter: ((c.oid = a.attrelid) AND (pg_has_role(c.relowner, 'USAGE'::text) OR has_column_privilege(c.oid, a.attnum, 'SELECT, INSERT, UPDATE, REFERENCES'::text)))
--                                          ->  Hash Join
--                                                Output: c.relname, c.relkind, c.oid, c.relowner, nc.nspname
--                                                Inner Unique: true
--                                                Hash Cond: (c.relnamespace = nc.oid)
--                                                ->  Index Scan using pg_class_oid_index on pg_catalog.pg_class c
--                                                      Output: c.relname, c.relkind, c.oid, c.relnamespace, c.relowner
--                                                      Storage Filter: (c.relkind = ANY ('{r,v,f,p}'::"char"[]))
--                                                ->  Hash
--                                                      Output: nc.nspname, nc.oid
--                                                      ->  Index Scan using pg_namespace_oid_index on pg_catalog.pg_namespace nc
--                                                            Output: nc.nspname, nc.oid
--                                                            Filter: (NOT pg_is_other_temp_schema(nc.oid))
--                                          ->  Index Scan using pg_attribute_relid_attnum_index on pg_catalog.pg_attribute a
--                                                Output: a.attname, a.attnum, a.attgenerated, a.attnotnull, a.atttypid, a.*, a.attidentity, a.attrelid, a.attcollation
--                                                Index Cond: ((a.attrelid = ANY (ARRAY[c.oid, $1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16, $17, $18, $19, $20, $21, $22, $23, $24, $25, $26, $27, $28, $29, $30, $31, $32, $33, $34, $35, $36, $37, $38, $39, $40, $41, $42, $43, $44, $45, $46, $47, $48, $49, $50, $51, $52, $53, $54, $55, $56, $57, $58, $59, $60, $61, $62, $63, $64, $65, $66, $67, $68, $69, $70, $71, $72, $73, $74, $75, $76, $77, $78, $79, $80, $81, $82, $83, $84, $85, $86, $87, $88, $89, $90, $91, $92, $93, $94, $95, $96, $97, $98, $99, $100, $101, $102, $103, $104, $105, $106, $107, $108, $109, $110, $111, $112, $113, $114, $115, $116, $117, $118, $119, $120, $121, $122, $123, $124, $125, $126, $127, $128, $129, $130, $131, $132, $133, $134, $135, $136, $137, $138, $139, $140, $141, $142, $143, $144, $145, $146, $147, $148, $149, $150, $151, $152, $153, $154, $155, $156, $157, $158, $159, $160, $161, $162, $163, $164, $165, $166, $167, $168, $169, $170, $171, $172, $173, $174, $175, $176, $177, $178, $179, $180, $181, $182, $183, $184, $185, $186, $187, $188, $189, $190, $191, $192, $193, $194, $195, $196, $197, $198, $199, $200, $201, $202, $203, $204, $205, $206, $207, $208, $209, $210, $211, $212, $213, $214, $215, $216, $217, $218, $219, $220, $221, $222, $223, $224, $225, $226, $227, $228, $229, $230, $231, $232, $233, $234, $235, $236, $237, $238, $239, $240, $241, $242, $243, $244, $245, $246, $247, $248, $249, $250, $251, $252, $253, $254, $255, $256, $257, $258, $259, $260, $261, $262, $263, $264, $265, $266, $267, $268, $269, $270, $271, $272, $273, $274, $275, $276, $277, $278, $279, $280, $281, $282, $283, $284, $285, $286, $287, $288, $289, $290, $291, $292, $293, $294, $295, $296, $297, $298, $299, $300, $301, $302, $303, $304, $305, $306, $307, $308, $309, $310, $311, $312, $313, $314, $315, $316, $317, $318, $319, $320, $321, $322, $323, $324, $325, $326, $327, $328, $329, $330, $331, $332, $333, $334, $335, $336, $337, $338, $339, $340, $341, $342, $343, $344, $345, $346, $347, $348, $349, $350, $351, $352, $353, $354, $355, $356, $357, $358, $359, $360, $361, $362, $363, $364, $365, $366, $367, $368, $369, $370, $371, $372, $373, $374, $375, $376, $377, $378, $379, $380, $381, $382, $383, $384, $385, $386, $387, $388, $389, $390, $391, $392, $393, $394, $395, $396, $397, $398, $399, $400, $401, $402, $403, $404, $405, $406, $407, $408, $409, $410, $411, $412, $413, $414, $415, $416, $417, $418, $419, $420, $421, $422, $423, $424, $425, $426, $427, $428, $429, $430, $431, $432, $433, $434, $435, $436, $437, $438, $439, $440, $441, $442, $443, $444, $445, $446, $447, $448, $449, $450, $451, $452, $453, $454, $455, $456, $457, $458, $459, $460, $461, $462, $463, $464, $465, $466, $467, $468, $469, $470, $471, $472, $473, $474, $475, $476, $477, $478, $479, $480, $481, $482, $483, $484, $485, $486, $487, $488, $489, $490, $491, $492, $493, $494, $495, $496, $497, $498, $499, $500, $501, $502, $503, $504, $505, $506, $507, $508, $509, $510, $511, $512, $513, $514, $515, $516, $517, $518, $519, $520, $521, $522, $523, $524, $525, $526, $527, $528, $529, $530, $531, $532, $533, $534, $535, $536, $537, $538, $539, $540, $541, $542, $543, $544, $545, $546, $547, $548, $549, $550, $551, $552, $553, $554, $555, $556, $557, $558, $559, $560, $561, $562, $563, $564, $565, $566, $567, $568, $569, $570, $571, $572, $573, $574, $575, $576, $577, $578, $579, $580, $581, $582, $583, $584, $585, $586, $587, $588, $589, $590, $591, $592, $593, $594, $595, $596, $597, $598, $599, $600, $601, $602, $603, $604, $605, $606, $607, $608, $609, $610, $611, $612, $613, $614, $615, $616, $617, $618, $619, $620, $621, $622, $623, $624, $625, $626, $627, $628, $629, $630, $631, $632, $633, $634, $635, $636, $637, $638, $639, $640, $641, $642, $643, $644, $645, $646, $647, $648, $649, $650, $651, $652, $653, $654, $655, $656, $657, $658, $659, $660, $661, $662, $663, $664, $665, $666, $667, $668, $669, $670, $671, $672, $673, $674, $675, $676, $677, $678, $679, $680, $681, $682, $683, $684, $685, $686, $687, $688, $689, $690, $691, $692, $693, $694, $695, $696, $697, $698, $699, $700, $701, $702, $703, $704, $705, $706, $707, $708, $709, $710, $711, $712, $713, $714, $715, $716, $717, $718, $719, $720, $721, $722, $723, $724, $725, $726, $727, $728, $729, $730, $731, $732, $733, $734, $735, $736, $737, $738, $739, $740, $741, $742, $743, $744, $745, $746, $747, $748, $749, $750, $751, $752, $753, $754, $755, $756, $757, $758, $759, $760, $761, $762, $763, $764, $765, $766, $767, $768, $769, $770, $771, $772, $773, $774, $775, $776, $777, $778, $779, $780, $781, $782, $783, $784, $785, $786, $787, $788, $789, $790, $791, $792, $793, $794, $795, $796, $797, $798, $799, $800, $801, $802, $803, $804, $805, $806, $807, $808, $809, $810, $811, $812, $813, $814, $815, $816, $817, $818, $819, $820, $821, $822, $823, $824, $825, $826, $827, $828, $829, $830, $831, $832, $833, $834, $835, $836, $837, $838, $839, $840, $841, $842, $843, $844, $845, $846, $847, $848, $849, $850, $851, $852, $853, $854, $855, $856, $857, $858, $859, $860, $861, $862, $863, $864, $865, $866, $867, $868, $869, $870, $871, $872, $873, $874, $875, $876, $877, $878, $879, $880, $881, $882, $883, $884, $885, $886, $887, $888, $889, $890, $891, $892, $893, $894, $895, $896, $897, $898, $899, $900, $901, $902, $903, $904, $905, $906, $907, $908, $909, $910, $911, $912, $913, $914, $915, $916, $917, $918, $919, $920, $921, $922, $923, $924, $925, $926, $927, $928, $929, $930, $931, $932, $933, $934, $935, $936, $937, $938, $939, $940, $941, $942, $943, $944, $945, $946, $947, $948, $949, $950, $951, $952, $953, $954, $955, $956, $957, $958, $959, $960, $961, $962, $963, $964, $965, $966, $967, $968, $969, $970, $971, $972, $973, $974, $975, $976, $977, $978, $979, $980, $981, $982, $983, $984, $985, $986, $987, $988, $989, $990, $991, $992, $993, $994, $995, $996, $997, $998, $999, $1000, $1001, $1002, $1003, $1004, $1005, $1006, $1007, $1008, $1009, $1010, $1011, $1012, $1013, $1014, $1015, $1016, $1017, $1018, $1019, $1020, $1021, $1022, $1023])) AND (a.attnum > 0))
--                                                Storage Filter: (NOT a.attisdropped)
--                                    ->  Hash
--                                          Output: t.typtype, t.typnotnull, t.typbasetype, t.typelem, t.typlen, t.*, t.typname, t.typnamespace, t.oid
--                                          ->  Index Scan using pg_type_oid_index on pg_catalog.pg_type t
--                                                Output: t.typtype, t.typnotnull, t.typbasetype, t.typelem, t.typlen, t.*, t.typname, t.typnamespace, t.oid
--                              ->  Hash
--                                    Output: bt.typelem, bt.typlen, bt.typname, bt.oid, nbt.nspname
--                                    ->  Hash Join
--                                          Output: bt.typelem, bt.typlen, bt.typname, bt.oid, nbt.nspname
--                                          Inner Unique: true
--                                          Hash Cond: (bt.typnamespace = nbt.oid)
--                                          ->  Index Scan using pg_type_oid_index on pg_catalog.pg_type bt
--                                                Output: bt.typelem, bt.typlen, bt.typname, bt.typnamespace, bt.oid
--                                          ->  Hash
--                                                Output: nbt.nspname, nbt.oid
--                                                ->  Index Scan using pg_namespace_oid_index on pg_catalog.pg_namespace nbt
--                                                      Output: nbt.nspname, nbt.oid
--                        ->  Hash
--                              Output: ad.adbin, ad.adrelid, ad.adnum
--   ... (32 more lines)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off, verbose on) select * from information_schema.columns;
RESET yb_enable_cbo;

delete from hint_plan.hints;

reset pg_hint_plan.enable_hint_table;

-- Test Leading semantics. Since this form of Leading allows (((t1 t2) t3)) or (((t2 t1) t3)) the following
-- 2 queries should give the same plan.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Scan.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                     QUERY PLAN
--    Hash Join
--      Hash Cond: (t3.a3 = t1.a1)
--      ->  Seq Scan on t3
--      ->  Hash
--            ->  Hash Join
--                  Hash Cond: (t2.a2 = t1.a1)
--                  ->  Seq Scan on t2
--                  ->  Hash
--                        ->  Index Scan using t1_pkey on t1
--                              Index Cond: (unn1 = 1)
--    Generated hints: /*+ Leading((t3 (t2 t1))) SeqScan(t3) SeqScan(t2) IndexScan(t1 t1_pkey) HashJoin(t1 t2) HashJoin(t1 t2 t3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
/*+ leading(t1 t2 t3) hashjoin(t1 t2) */ explain (hints on, costs off) select 1 from t1, t2, t3 where a1=a2 and a1=a3 and unn1=1;
RESET yb_enable_cbo;

-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Scan.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                     QUERY PLAN
--    Hash Join
--      Hash Cond: (t3.a3 = t1.a1)
--      ->  Seq Scan on t3
--      ->  Hash
--            ->  Hash Join
--                  Hash Cond: (t2.a2 = t1.a1)
--                  ->  Seq Scan on t2
--                  ->  Hash
--                        ->  Index Scan using t1_pkey on t1
--                              Index Cond: (unn1 = 1)
--    Generated hints: /*+ Leading((t3 (t2 t1))) SeqScan(t3) SeqScan(t2) IndexScan(t1 t1_pkey) HashJoin(t1 t2) HashJoin(t1 t2 t3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
/*+ leading(t2 t1 t3) hashjoin(t1 t2) */ explain (hints on, costs off) select 1 from t1, t2, t3 where a1=a2 and a1=a3 and unn1=1;
RESET yb_enable_cbo;

set pg_hint_plan.yb_bad_hint_mode to error;
-- Update statement with correlated subquery and duplicate name 'dt'. Must resolve conflict on 't1' also as with Insert. Should work.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan. Index t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                     QUERY PLAN
--    Update on t1
--      ->  Seq Scan on t1
--            Filter: EXISTS(SubPlan exists_1)
--            SubPlan exists_1
--              ->  Nested Loop
--                    Join Filter: (t2.a2 = t1_1.a1)
--                    ->  Hash Join
--                          Hash Cond: (t3.a3 = t1_1.a1)
--                          ->  Seq Scan on t3
--                          ->  Hash
--                                ->  Seq Scan on t1 t1_1
--                    ->  Materialize
--                          ->  Hash Join
--                                Hash Cond: (t2.a2 = dt.b4)
--                                ->  Seq Scan on t2
--                                ->  Hash
--                                      ->  Subquery Scan on dt
--                                            ->  HashAggregate
--                                                  Group Key: t4.b4
--                                                  ->  Hash Join
--                                                        Hash Cond: (t4.a4 = dt_1.a5)
--                                                        ->  Seq Scan on t4
--                                                        ->  Hash
--                                                              ->  Seq Scan on t5 dt_1
--                                                                    Storage Filter: (b5 = t1.b1)
--    Generated hints: /*+ SeqScan(t1) Leading(((t3 t1_1) (t2 dt))) SeqScan(t3) SeqScan(t1_1) HashJoin(t1_1 t3) SeqScan(t2) HashJoin(dt t2) NestLoop(dt t1_1 t2 t3) Leading((t4 dt_1)) SeqScan(t4) SeqScan(dt_1) HashJoin(dt_1 t4) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (26 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading(((t3 t1_1) (t2 dt))) Leading((t4 dt_1)) */ explain (hints on, costs off) update t1 set a1=1 where exists (select 1 from t1, t2, t3, (select b4 from t4, t5 dt where a4=a5 and b5=b1 group by b4, b5) dt where t1.a1=t2.a2 and a1=a3 and a1=b4);
RESET yb_enable_cbo;

-- Should get no error.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan, YB Batched Nested Loop. Index t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                                 QUERY PLAN
--    Delete on t1
--      ->  Seq Scan on t1
--            Filter: (NOT (ANY (a1 = (hashed SubPlan any_1).col1)))
--            SubPlan any_1
--              ->  Hash Join
--                    Hash Cond: (t1_1.a1 = dt.b4)
--                    ->  YB Batched Nested Loop Join
--                          Join Filter: (t2.a2 = t1_1.a1)
--                          ->  Hash Join
--                                Hash Cond: (t3.a3 = t1_1.a1)
--                                ->  Seq Scan on t3
--                                ->  Hash
--                                      ->  Seq Scan on t1 t1_1
--                          ->  Index Only Scan using t2_a2_idx on t2
--                                Index Cond: (a2 = ANY (ARRAY[t1_1.a1, $1, $2, ..., $1023]))
--                    ->  Hash
--                          ->  Subquery Scan on dt
--                                ->  HashAggregate
--                                      Group Key: t4.b4, t1_2.b5
--                                      ->  Hash Join
--                                            Hash Cond: (t4.a4 = t1_2.a5)
--                                            ->  Seq Scan on t4
--                                            ->  Hash
--                                                  ->  Seq Scan on t5 t1_2
--    Generated hints: /*+ SeqScan(t1) Leading((((t3 t1_1) t2) dt)) SeqScan(t3) SeqScan(t1_1) HashJoin(t1_1 t3) IndexOnlyScan(t2 t2_a2_idx) YbBatchedNL(t1_1 t2 t3) HashJoin(dt t1_1 t2 t3) Leading((t4 t1_2)) SeqScan(t4) SeqScan(t1_2) HashJoin(t1_2 t4) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (25 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((((t3 t1_1) t2) dt)) Leading((t4 t1_2)) */ explain (hints on, costs off) delete from t1 where a1 not in (select b1 from t1, t2, t3, (select b4 from t4, t5 t1 where a4=a5 group by b4, b5) dt where t1.a1=t2.a2 and a1=a3 and a1=b4);
RESET yb_enable_cbo;

-- Simple delete with index hint. Should work.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                   QUERY PLAN
--    Delete on t1
--      ->  Index Scan using t1_a1_asc_b1_asc_idx on t1
--            Index Cond: (a1 = 5)
--    Generated hints: /*+ IndexScan(t1 t1_a1_asc_b1_asc_idx) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
/*+ IndexScan(t1 t1_a1_asc_b1_asc_idx) */ explain (hints on, costs off) delete from t1 where a1=5;
RESET yb_enable_cbo;

-- Use alias for t1. Should work.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                  QUERY PLAN
--    Delete on t1 x
--      ->  Index Scan using t1_a1_asc_b1_asc_idx on t1 x
--            Index Cond: (a1 = 5)
--    Generated hints: /*+ IndexScan(x t1_a1_asc_b1_asc_idx) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
/*+ IndexScan(x t1_a1_asc_b1_asc_idx) */ explain (hints on, costs off) delete from t1 as x where a1=5;
RESET yb_enable_cbo;

CREATE OR REPLACE FUNCTION dummy(OUT a integer, OUT b integer)
RETURNS SETOF record
LANGUAGE sql
IMMUTABLE PARALLEL SAFE STRICT
AS 'SELECT 1, 1';

set pg_hint_plan.yb_bad_hint_mode to warn;

-- Hint generation should work.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Scan.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                QUERY PLAN
--    Hash Join
--      Hash Cond: ((((dummy())).a)::oid = t.oid)
--      ->  ProjectSet (Hint Alias : ss)
--            ->  Result *RESULT*
--      ->  Hash
--            ->  Index Scan using pg_type_oid_index on pg_type t
--    Generated hints: /*+ Leading((ss t)) IndexScan(t pg_type_oid_index) HashJoin(ss t) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (costs off, hints on) SELECT 1 FROM pg_type t, (SELECT dummy() as x) AS ss WHERE t.oid = (ss.x).a;
RESET yb_enable_cbo;

-- Hint generation should work.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Hash, Hash Join, Seq Scan -> Index Scan, YB Batched Nested Loop.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                              QUERY PLAN
--    Hash Join
--      Hash Cond: (((dummy())).a = tbl.c1)
--      ->  ProjectSet (Hint Alias : ss)
--            ->  Result *RESULT*
--      ->  Hash
--            ->  YB Batched Nested Loop Join
--                  Join Filter: (((dummy())).a = tbl.c2)
--                  ->  ProjectSet (Hint Alias : ss2)
--                        ->  Result *RESULT*_1
--                  ->  Index Scan using tbl_pkey on tbl
--                        Index Cond: (c2 = ANY (ARRAY[((dummy())).a, ($1), ($2), ..., ($1023)]))
--    Generated hints: /*+ Leading((ss (ss2 tbl))) IndexScan(tbl tbl_pkey) YbBatchedNL(ss2 tbl) HashJoin(ss ss2 tbl) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (12 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (costs off, hints on) SELECT 1 FROM tbl, (SELECT dummy() as x) AS ss, (SELECT dummy() as x2) AS ss2 WHERE tbl.c1 = (ss.x).a AND tbl.c2 = (ss2.x2).a;
RESET yb_enable_cbo;

-- Insert should work using t1_1 as alias.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan, YB Batched Nested Loop. Index t1_a1_desc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                                                                           QUERY PLAN
--    Insert on t1
--      ->  Hash Join
--            Hash Cond: (t1_1.a1 = dt.b4)
--            ->  YB Batched Nested Loop Join
--                  Join Filter: (t2.a2 = t1_1.a1)
--                  ->  Hash Join
--                        Hash Cond: (t3.a3 = t1_1.a1)
--                        ->  Seq Scan on t3
--                        ->  Hash
--                              ->  Seq Scan on t1 t1_1
--                  ->  Index Only Scan using t2_a2_idx on t2
--                        Index Cond: (a2 = ANY (ARRAY[t1_1.a1, $2, $3, ..., $1024]))
--            ->  Hash
--                  ->  Subquery Scan on dt
--                        ->  HashAggregate
--                              Group Key: t4.b4, dt_1.b5
--                              ->  Hash Join
--                                    Hash Cond: (dt_1.a5 = t4.a4)
--                                    ->  Seq Scan on t5 dt_1
--                                    ->  Hash
--                                          ->  Seq Scan on t4
--    Generated hints: /*+ Leading((((t3 t1_1) t2) dt)) SeqScan(t3) SeqScan(t1_1) HashJoin(t1_1 t3) IndexOnlyScan(t2 t2_a2_idx) YbBatchedNL(t1_1 t2 t3) HashJoin(dt t1_1 t2 t3) Leading((dt_1 t4)) SeqScan(dt_1) SeqScan(t4) HashJoin(dt_1 t4) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (22 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((((t3 t1_1) t2) dt)) */ explain (hints on, costs off) insert into t1 select t1.* from t1, t2, t3, (select b4 from t4, t5 dt where a4=a5 group by b4, b5) dt where t1.a1=t2.a2 and a1=a3 and a1=b4;
RESET yb_enable_cbo;

-- Should work since we are forcing a cross join t2-t3 (planner would not normally try this join).
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index t1_a1_desc_idx is no longer used (now t1_a1_asc_b1_asc_idx).
-- Output with yb_enable_cbo = on:
--                                    QUERY PLAN
--    Aggregate (UID 55)
--      ->  Nested Loop (UID 49)
--            Join Filter: (t1.a1 > t3.a3)
--            ->  Nested Loop (UID 43)
--                  ->  Seq Scan on t3 (UID 34)
--                  ->  Materialize (UID 42)
--                        ->  Seq Scan on t2 (UID 30)
--            ->  Memoize (UID 48)
--                  Cache Key: t2.a2
--                  Cache Mode: binary
--                  ->  Index Only Scan using t1_a1_asc_b1_asc_idx on t1 (UID 12)
--                        Index Cond: (a1 < t2.a2)
--   (12 rows)
SET yb_enable_cbo = legacy_mode;
/*+ noNestLoop(t1 t2) noNestLoop(t1 t3) Leading(t2 t3) */ explain (costs off, uids on) select max(a1) from t1 join t2 on a1<a2 join t3 on a1>a3;
RESET yb_enable_cbo;

-- Test hints affecting NestLoop and YBBatchedNL join methods.

-- Turn on BNL preference.
set yb_prefer_bnl to on;

-- Should get NestLoop or YBBatchedNL based on cost.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Memoize, Nested Loop -> Sort, YB Batched Nested Loop.
-- Output with yb_enable_cbo = on:
--                                            QUERY PLAN
--    YB Batched Nested Loop Join  (cost=55.56..55.58 rows=144 width=4)
--      Join Filter: (t2.a2 = t1.a1)
--      Sort Keys: t1.a1
--      ->  Index Only Scan using t1_a1_asc_b1_asc_idx on t1  (cost=25.03..25.03 rows=20 width=4)
--      ->  Index Only Scan using t2_a2_idx on t2  (cost=30.53..30.53 rows=80 width=4)
--            Index Cond: (a2 = ANY (ARRAY[t1.a1, $1, $2, ..., $1023]))
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
/*+ NestLoop(t1 t2) */ explain select a1 from t1 join t2 on a1=a2 order by a1;
RESET yb_enable_cbo;

-- Should get HashJoin or MergeJoin since hint prevents both NestLoop and
-- YBBatchedNL.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                              QUERY PLAN
--    Merge Join  (cost=51.11..53.21 rows=144 width=4)
--      Merge Cond: (t1.a1 = t2.a2)
--      ->  Sort  (cost=22.66..22.71 rows=20 width=4)
--            Sort Key: t1.a1
--            ->  Seq Scan on t1  (cost=22.23..22.23 rows=20 width=4)
--      ->  Sort  (cost=28.45..28.65 rows=80 width=4)
--            Sort Key: t2.a2
--            ->  Seq Scan on t2  (cost=25.92..25.92 rows=80 width=4)
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
/*+ NoNestLoop(t1 t2) */ explain select a1 from t1 join t2 on a1=a2 order by a1;
RESET yb_enable_cbo;

-- Should get YBBatchedNL.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                            QUERY PLAN
--    YB Batched Nested Loop Join  (cost=55.56..55.58 rows=144 width=4)
--      Join Filter: (t2.a2 = t1.a1)
--      Sort Keys: t1.a1
--      ->  Index Only Scan using t1_a1_asc_b1_asc_idx on t1  (cost=25.03..25.03 rows=20 width=4)
--      ->  Index Only Scan using t2_a2_idx on t2  (cost=30.53..30.53 rows=80 width=4)
--            Index Cond: (a2 = ANY (ARRAY[t1.a1, $1, $2, ..., $1023]))
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
/*+ YBBatchedNL(t1 t2) */ explain select a1 from t1 join t2 on a1=a2 order by a1;
RESET yb_enable_cbo;

-- Should get NestLoop, HashJoin, or MergeJoin.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize, Nested Loop -> Merge Join, Seq Scan, Sort. Index t1_a1_asc_b1_asc_idx, t2_a2_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                              QUERY PLAN
--    Merge Join  (cost=51.11..53.21 rows=144 width=4)
--      Merge Cond: (t1.a1 = t2.a2)
--      ->  Sort  (cost=22.66..22.71 rows=20 width=4)
--            Sort Key: t1.a1
--            ->  Seq Scan on t1  (cost=22.23..22.23 rows=20 width=4)
--      ->  Sort  (cost=28.45..28.65 rows=80 width=4)
--            Sort Key: t2.a2
--            ->  Seq Scan on t2  (cost=25.92..25.92 rows=80 width=4)
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
/*+ NoYBBatchedNL(t1 t2) */ explain select a1 from t1 join t2 on a1=a2 order by a1;
RESET yb_enable_cbo;

-- Turn off BNL preference.
set yb_prefer_bnl to off;

-- Should get NestLoop.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize -> Materialize, Seq Scan. Index t2_a2_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                                            QUERY PLAN
--    Nested Loop  (cost=50.95..75.15 rows=144 width=4)
--      Join Filter: (t2.a2 = t1.a1)
--      ->  Index Only Scan using t1_a1_asc_b1_asc_idx on t1  (cost=25.03..25.03 rows=20 width=4)
--      ->  Materialize  (cost=25.92..26.32 rows=80 width=4)
--            ->  Seq Scan on t2  (cost=25.92..25.92 rows=80 width=4)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
/*+ NestLoop(t1 t2) */ explain select a1 from t1 join t2 on a1=a2 order by a1;
RESET yb_enable_cbo;

-- Should get HashJoin, MergeJoin, or YBBatchedNL.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, YB Batched Nested Loop -> Merge Join, Seq Scan, Sort. Index t1_a1_asc_b1_asc_idx, t2_a2_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                              QUERY PLAN
--    Merge Join  (cost=51.11..53.21 rows=144 width=4)
--      Merge Cond: (t1.a1 = t2.a2)
--      ->  Sort  (cost=22.66..22.71 rows=20 width=4)
--            Sort Key: t1.a1
--            ->  Seq Scan on t1  (cost=22.23..22.23 rows=20 width=4)
--      ->  Sort  (cost=28.45..28.65 rows=80 width=4)
--            Sort Key: t2.a2
--            ->  Seq Scan on t2  (cost=25.92..25.92 rows=80 width=4)
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
/*+ NoNestLoop(t1 t2) */ explain select a1 from t1 join t2 on a1=a2 order by a1;
RESET yb_enable_cbo;

-- Should get YBBatchedNL.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                            QUERY PLAN
--    YB Batched Nested Loop Join  (cost=55.56..55.58 rows=144 width=4)
--      Join Filter: (t2.a2 = t1.a1)
--      Sort Keys: t1.a1
--      ->  Index Only Scan using t1_a1_asc_b1_asc_idx on t1  (cost=25.03..25.03 rows=20 width=4)
--      ->  Index Only Scan using t2_a2_idx on t2  (cost=30.53..30.53 rows=80 width=4)
--            Index Cond: (a2 = ANY (ARRAY[t1.a1, $1, $2, ..., $1023]))
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
/*+ YBBatchedNL(t1 t2) */ explain select a1 from t1 join t2 on a1=a2 order by a1;
RESET yb_enable_cbo;

-- Should get NestLoop, HashJoin, or MergeJoin.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize, Nested Loop -> Merge Join, Seq Scan, Sort. Index t1_a1_asc_b1_asc_idx, t2_a2_idx is no longer used.
-- Output with yb_enable_cbo = on:
--                              QUERY PLAN
--    Merge Join  (cost=51.11..53.21 rows=144 width=4)
--      Merge Cond: (t1.a1 = t2.a2)
--      ->  Sort  (cost=22.66..22.71 rows=20 width=4)
--            Sort Key: t1.a1
--            ->  Seq Scan on t1  (cost=22.23..22.23 rows=20 width=4)
--      ->  Sort  (cost=28.45..28.65 rows=80 width=4)
--            Sort Key: t2.a2
--            ->  Seq Scan on t2  (cost=25.92..25.92 rows=80 width=4)
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
/*+ NoYBBatchedNL(t1 t2) */ explain select a1 from t1 join t2 on a1=a2 order by a1;
RESET yb_enable_cbo;

-- Should get HashJoin.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                 QUERY PLAN
--    Sort  (cost=55.60..55.96 rows=144 width=4)
--      Sort Key: t1.a1
--      ->  Hash Join  (cost=48.40..50.44 rows=144 width=4)
--            Hash Cond: (t2.a2 = t1.a1)
--            ->  Seq Scan on t2  (cost=25.92..25.92 rows=80 width=4)
--            ->  Hash  (cost=22.23..22.23 rows=20 width=4)
--                  ->  Seq Scan on t1  (cost=22.23..22.23 rows=20 width=4)
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
/*+ NoYBBatchedNL(t1 t2) set(enable_nestloop off) set(enable_mergejoin off) */ explain select a1 from t1 join t2 on a1=a2
 order by a1;
RESET yb_enable_cbo;

reset yb_prefer_bnl;

-- GH28072 - Make sure the internal hint test passes.
set yb_enable_parallel_append = on;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                                                                                                                                                                                                                                                                                                                                            QUERY PLAN
--    Sort
--      Sort Key: t1.a
--      ->  Hash Join
--            Hash Cond: (t2.b = t1.a)
--            ->  Append
--                  ->  Seq Scan on prt2_p1 t2_1
--                  ->  Seq Scan on prt2_p2 t2_2
--                  ->  Seq Scan on prt2_p3 t2_3
--            ->  Hash
--                  ->  Append
--                        ->  Seq Scan on prt1_p1 t1_1
--                              Storage Filter: (b = 0)
--                        ->  Seq Scan on prt1_p2 t1_2
--                              Storage Filter: (b = 0)
--                        ->  Seq Scan on prt1_p3 t1_3
--                              Storage Filter: (b = 0)
--    Generated hints: /*+ Leading((t2 t1)) HashJoin(t1 t2) SeqScan(t2_1) SeqScan(t2_2) SeqScan(t2_3) SeqScan(t1_1) SeqScan(t1_2) SeqScan(t1_3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on, costs off) SELECT t1.a, t1.c, t2.b, t2.c FROM prt1 t1, prt2 t2 WHERE t1.a = t2.b AND t1.b = 0 ORDER BY t1.a, t2.b;
RESET yb_enable_cbo;
reset yb_enable_parallel_append;

-- NEGATIVE TESTS

-- Try to use a bad index. Should get warnings.
/*+ Leading((t2 t1)) SeqScan(t2) IndexScan(t1 badIndex) YbBatchedNL(t2 t1) */ explain (hints off, costs off) select * from t1, t2 where a1=1 and b1=b2;

-- Specify a bad index with a valid one. Should get warnings.
/*+ Leading((t2 t1)) SeqScan(t2) IndexScan(t1 t1_a1_asc_b1_asc_idx badIndex) YbBatchedNL(t2 t1) */ explain (hints off, costs off) select * from t1, t2 where a1=1 and b1=b2;

-- Specify a bad index with a valid one but bad name comes first. Should get warnings.
/*+ Leading((t2 t1)) SeqScan(t2) IndexScan(t1 badIndex t1_a1_asc_b1_asc_idx) YbBatchedNL(t2 t1) */ explain (hints off, costs off) select * from t1, t2 where a1=1 and b1=b2;

-- Make index invalid for read and try to use it. Should get a warning (same as a missing index).
set yb_non_ddl_txn_for_sys_tables_allowed = true;
update pg_index set indisready=true, indisvalid = false where indrelid = 't1'::regclass;
/*+ IndexScan(t1 t1_a1_desc_idx) */ explain (costs off) select * from t1 where a1<5;
update pg_index set indisready=true, indisvalid = true where indrelid = 't1'::regclass;
set yb_non_ddl_txn_for_sys_tables_allowed = false;

-- Turn on replanning. Now should see warnings for bad index and replanning message.
set pg_hint_plan.yb_bad_hint_mode to replan;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan. Index t1_a1_asc_b1_asc_idx is no longer used.
-- Output with yb_enable_cbo = on:
--   WARNING:  bad index hint name "badIndex" for table t1
--   WARNING:  unused hint: IndexScan(t1 badIndex)
--   WARNING:  unused hints, and/or hints causing errors, exist
--   WARNING:  replanning without hints
--                                                                                                                                                                                                                                                                                                              QUERY PLAN
--    Sort
--      Sort Key: t1.a1
--      ->  Hash Join
--            Hash Cond: (t2.b2 = t1.b1)
--            ->  Seq Scan on t2
--            ->  Hash
--                  ->  Seq Scan on t1
--                        Storage Filter: (a1 < 5)
--    Generated hints: /*+ Leading((t2 t1)) SeqScan(t2) SeqScan(t1) HashJoin(t1 t2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (9 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((t1 t2)) SeqScan(t2) IndexScan(t1 badIndex) NestLoop(t2 t1) */ explain (hints on, costs off) select * from t1, t2 where a1<5 and b1=b2 order by a1 asc;
RESET yb_enable_cbo;
set pg_hint_plan.yb_bad_hint_mode to warn;

-- Bad table name 'x'. Should generate warnings.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Memoize, Nested Loop -> YB Batched Nested Loop.
-- Output with yb_enable_cbo = on:
--   WARNING:  unused hint: YbBatchedNL(t2 x)
--   WARNING:  bad relation name "x" in join hint: YbBatchedNL(t2 x) (use alias name from EXPLAIN)
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                                                           QUERY PLAN
--    YB Batched Nested Loop Join
--      Join Filter: (t2.b2 = t1.b1)
--      ->  Seq Scan on t2
--      ->  Index Scan using t1_a1_asc_b1_asc_idx on t1
--            Index Cond: ((b1 = ANY (ARRAY[t2.b2, $1, $2, ..., $1023])) AND (a1 = 1))
--    Generated hints: /*+ Leading((t2 t1)) SeqScan(t2) IndexScan(t1 t1_a1_asc_b1_asc_idx) YbBatchedNL(t1 t2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((t2 t1)) SeqScan(t2) IndexScan(t1 t1_a1_asc_b1_asc_idx) YbBatchedNL(t2 x) */ explain (hints on, costs off) select * from t1, t2 where a1=1 and b1=b2;
RESET yb_enable_cbo;

-- No plan can be found using the hint. Should generate warnings.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--   WARNING:  hinting led to no path being found for relation "tab"
--   WARNING:  no valid access method found for relation "tab"
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                        QUERY PLAN
--    Finalize Aggregate
--      ->  Seq Scan on t2 tab
--            Disabled: true
--            Storage Filter: (b2 < 10)
--            Partial Aggregate: true
--    Generated hints: /*+ SeqScan(tab) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
/*+ noSeqScan(tab) */ explain (hints on, costs off) select count(*) from t2 tab where b2<10;
RESET yb_enable_cbo;

-- Same under the YB cost model: the scan copy costed for the pushed-down
-- aggregate keeps the disabled cost, so the plan check still reports the scan.
set yb_enable_cbo = on;
/*+ noSeqScan(tab) */ explain (hints on, costs off) select count(*) from t2 tab where b2<10;
reset yb_enable_cbo;

-- Parallel zeros partial seqscans on a non-inh rel.  That must not hide
-- NoSeqScan: still no valid path.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--   WARNING:  hinting led to no path being found for relation "tab"
--   WARNING:  no valid access method found for relation "tab"
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                        QUERY PLAN
--    Finalize Aggregate
--      ->  Seq Scan on t2 tab
--            Disabled: true
--            Storage Filter: (b2 < 10)
--            Partial Aggregate: true
--    Generated hints: /*+ SeqScan(tab) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
/*+ NoSeqScan(tab) Parallel(tab 2) */ explain (hints on, costs off) select count(*) from t2 tab where b2<10;
RESET yb_enable_cbo;

-- No plan can be found using the hint. Should generate warnings.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--   WARNING:  no valid access method found for relation "tab"
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                        QUERY PLAN
--    Finalize Aggregate
--      ->  Seq Scan on t2 tab
--            Disabled: true
--            Storage Filter: (b2 < 10)
--            Partial Aggregate: true
--    Generated hints: /*+ SeqScan(tab) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
/*+ set(enable_seqscan off) */ explain (hints on, costs off) select count(*) from t2 tab where b2<10;
RESET yb_enable_cbo;

-- This hint makes sense but currently there cannot be > 1 join method hint for the same set of tables so will give warnings/errors.
-- Since pg_hint_plan.yb_bad_hint_mode==WARN, the noNestLoop hint is marked as a duplicate (and is not used) but the
-- NoYbBatchedNL hint remains valid and is used. (This is an artifact of how the hint processing works.)
-- Therefore, for this query and hints, NestLoop is a valid choice but BNL is not.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan, Memoize, Nested Loop -> Hash, Hash Join, Seq Scan. Index t2_a2_idx is no longer used.
-- Output with yb_enable_cbo = on:
--   INFO:  pg_hint_plan: hint syntax error at or near " noNestLoop(t1 t2) NoYbBatchedNL(t1 t2) "
--   DETAIL:  Conflict join method hint.
--   WARNING:  errors found in hints
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                                              QUERY PLAN
--    Aggregate
--      ->  Hash Join
--            Hash Cond: (t2.a2 = t1.a1)
--            ->  Seq Scan on t2
--            ->  Hash
--                  ->  Seq Scan on t1
--    Generated hints: /*+ Leading((t2 t1)) SeqScan(t2) SeqScan(t1) HashJoin(t1 t2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
/*+ noNestLoop(t1 t2) NoYbBatchedNL(t1 t2) */ explain (hints on, costs off) select max(a1) from t1 join t2 on a1=a2;
RESET yb_enable_cbo;

-- Try to force t0-t1 join. Should see errors/warnings since this is not a legal join order.
-- The fallback plan has no Materialize or Memoize: PG19 builds neither
-- under a nested loop that a hint disables (#36009).
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--   WARNING:  no valid method found for join with UID 56
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                                                                                     QUERY PLAN
--    Aggregate (UID 63)
--      ->  YB Batched Nested Loop Left Join (UID 62)
--            Disabled: true
--            Join Filter: (t0.a0 = t1.a1)
--            ->  Seq Scan on t0 (UID 1)
--            ->  YB Batched Nested Loop Join (UID 56)
--                  Disabled: true
--                  Join Filter: (t2.a2 = t1.a1)
--                  ->  Index Only Scan using t1_a1_desc_idx on t1 (UID 7)
--                        Index Cond: (a1 = ANY (ARRAY[t0.a0, $1, $2, ..., $1023]))
--                  ->  Index Only Scan using t2_a2_idx on t2 (UID 48)
--                        Index Cond: (a2 = ANY (ARRAY[t1.a1, $1025, $1026, ..., $2047]))
--    Generated hints: /*+ Leading((t0 (t1 t2))) SeqScan(t0) IndexOnlyScan(t1 t1_a1_desc_idx) IndexOnlyScan(t2 t2_a2_idx) YbBatchedNL(t1 t2) YbBatchedNL(t0 t1 t2) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (13 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading(((t0 t1) t2)) */ explain (hints on, costs off, uids on) select count(*) from t0 left join (t1 join t2 on a1=a2) on a0=a1;
RESET yb_enable_cbo;

-- Syntax error. Should see warnings/error.
-- TODO(#36092): the internal hint test then fails the query with "Multiple
-- hints are not supported"; expected: the plan without hints.
/*+ nestLoop(t4 t5 */ explain (hints on, costs off) select count(*) from t4 full join t5 on a4=a5;

-- Fix the syntax error and try again. No joy since NLJ cannot be used for FULL join. Will give warnings.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--   WARNING:  no valid method found for join with UID 6
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                                              QUERY PLAN
--    Aggregate (UID 7)
--      ->  Hash Full Join (UID 6)
--            Disabled: true
--            Hash Cond: (t5.a5 = t4.a4)
--            ->  Seq Scan on t5 (UID 2)
--            ->  Hash (UID 8)
--                  ->  Seq Scan on t4 (UID 1)
--    Generated hints: /*+ Leading((t5 t4)) SeqScan(t5) SeqScan(t4) HashJoin(t4 t5) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
/*+ nestLoop(t4 t5) */ explain (hints on, costs off, uids on) select count(*) from t4 full join t5 on a4=a5;
RESET yb_enable_cbo;

-- Cannot do a ROJ so should get a warning.
-- The fallback plan has no Materialize or Memoize: PG19 builds neither
-- under a nested loop that a hint disables (#36009).
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--   WARNING:  no valid method found for join with UID 3
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                    QUERY PLAN
--    Aggregate  (cost=3153.22..3153.23 rows=1 width=8) (UID 4)
--      ->  Nested Loop Left Join  (cost=54.90..3151.06 rows=864 width=0) (UID 3)
--            Disabled: true
--            Join Filter: (t4.a4 = t5.a5)
--            ->  Seq Scan on t5  (cost=27.76..27.76 rows=110 width=4) (UID 2)
--            ->  Seq Scan on t4  (cost=27.14..27.14 rows=100 width=4) (UID 1)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
/*+ leading((t4 t5)) nestLoop(t4 t5) */ explain (costs on, uids on) select count(*) from t4 right join t5 on a4=a5;
RESET yb_enable_cbo;

-- Change join order and use all merge joins.  The middle join has no merge
-- clause, so its MergeJoin hint cannot be honored and gets a warning.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: HashAggregate -> Sort, Subquery Scan, Unique.
-- Output with yb_enable_cbo = on:
--   WARNING:  no valid method found for join with UID 67
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                                                                                                                                        QUERY PLAN
--    Aggregate
--      ->  Merge Join
--            Merge Cond: ((t1.a1 = t2.a2) AND (unnamed_subquery_1.a5 = t2.b2))
--            ->  Sort
--                  Sort Key: t1.a1, unnamed_subquery_1.a5
--                  ->  Nested Loop
--                        Disabled: true
--                        ->  Merge Semi Join
--                              Merge Cond: (t1.b1 = unnamed_subquery.a4)
--                              ->  Sort
--                                    Sort Key: t1.b1
--                                    ->  Seq Scan on t1
--                              ->  Sort
--                                    Sort Key: unnamed_subquery.a4
--                                    ->  Subquery Scan on unnamed_subquery
--                                          ->  HashAggregate
--                                                Group Key: t4.a4, t4.b4
--                                                ->  Seq Scan on t4
--                        ->  Unique
--                              ->  Sort
--                                    Sort Key: unnamed_subquery_1.a5
--                                    ->  Subquery Scan on unnamed_subquery_1
--                                          ->  HashAggregate
--                                                Group Key: t5.a5, t5.b5
--                                                ->  Seq Scan on t5
--            ->  Sort
--                  Sort Key: t2.a2, t2.b2
--                  ->  Seq Scan on t2
--    Generated hints: /*+ Leading((((t1 unnamed_subquery) unnamed_subquery_1) t2)) SeqScan(t1) MergeJoin(t1 unnamed_subquery) NestLoop(t1 unnamed_subquery unnamed_subquery_1) SeqScan(t2) MergeJoin(t1 t2 unnamed_subquery unnamed_subquery_1) SeqScan(t4) SeqScan(t5) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (29 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((((t1 unnamed_subquery) unnamed_subquery_1) t2)) MergeJoin(t1 unnamed_subquery) MergeJoin(t1 unnamed_subquery unnamed_subquery_1) MergeJoin(unnamed_subquery unnamed_subquery_1 t1 t2) */ explain (hints on, costs off) select count(*) from t1, t2 where a1=a2 and b1 in (select a4 from t4 group by a4, b4) and b2 in (select a5 from t5 group by a5, b5);
RESET yb_enable_cbo;

-- Same with sort-based deduping of the subqueries; the Leading order must
-- still hold.
set enable_hashagg to off;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--   WARNING:  no valid method found for join with UID 55
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                                                                                                                                         QUERY PLAN
--    Aggregate
--      ->  Merge Join
--            Merge Cond: ((t1.a1 = t2.a2) AND (t5.a5 = t2.b2))
--            ->  Sort
--                  Sort Key: t1.a1, t5.a5
--                  ->  Nested Loop
--                        Disabled: true
--                        ->  Merge Semi Join
--                              Merge Cond: (t1.b1 = t4.a4)
--                              ->  Sort
--                                    Sort Key: t1.b1
--                                    ->  Seq Scan on t1
--                              ->  Group (Hint Alias : unnamed_subquery)
--                                    Group Key: t4.a4, t4.b4
--                                    ->  Sort
--                                          Sort Key: t4.a4, t4.b4
--                                          ->  Seq Scan on t4
--                        ->  Unique
--                              ->  Group (Hint Alias : unnamed_subquery_1)
--                                    Group Key: t5.a5, t5.b5
--                                    ->  Sort
--                                          Sort Key: t5.a5, t5.b5
--                                          ->  Seq Scan on t5
--            ->  Sort
--                  Sort Key: t2.a2, t2.b2
--                  ->  Seq Scan on t2
--    Generated hints: /*+ Leading((((t1 unnamed_subquery) unnamed_subquery_1) t2)) SeqScan(t1) MergeJoin(t1 unnamed_subquery) NestLoop(t1 unnamed_subquery unnamed_subquery_1) SeqScan(t2) MergeJoin(t1 t2 unnamed_subquery unnamed_subquery_1) SeqScan(t4) SeqScan(t5) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg off) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (27 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((((t1 unnamed_subquery) unnamed_subquery_1) t2)) MergeJoin(t1 unnamed_subquery) MergeJoin(t1 unnamed_subquery unnamed_subquery_1) MergeJoin(unnamed_subquery unnamed_subquery_1 t1 t2) */ explain (hints on, costs off) select count(*) from t1, t2 where a1=a2 and b1 in (select a4 from t4 group by a4, b4) and b2 in (select a5 from t5 group by a5, b5);
RESET yb_enable_cbo;
reset enable_hashagg;

-- Try to use hash join without an equality predicate. Should get an error, re-plan, and get first 5 rows.
set pg_hint_plan.yb_bad_hint_mode to replan;
/*+ hashJoin(t3 t4) */ select unn3, unn4 from t3 join t4 on a3<a4 order by unn3, unn4 limit 5;
set pg_hint_plan.yb_bad_hint_mode to warn;

-- Hint a cross join with bad ROWS hint syntax error. Should get warnings/errors.
-- TODO(#36093): "errors found in hints" is missing; the parse error is
-- reported only after planning.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Memoize, Nested Loop, Seq Scan -> Index Only Scan, YB Batched Nested Loop.
-- Output with yb_enable_cbo = on:
--   INFO:  pg_hint_plan: hint syntax error at or near "!10000"
--   DETAIL:  Unrecognized rows value type notation.
--   WARNING:  error in hint: Rows(t4 t5 !10000)
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                                                                                                                         QUERY PLAN
--    Aggregate
--      ->  YB Batched Nested Loop Join
--            Join Filter: (t3.a3 = t2.a2)
--            ->  Hash Join
--                  Hash Cond: (t4.a4 = t3.a3)
--                  ->  Nested Loop
--                        ->  Hash Join
--                              Hash Cond: (t5.a5 = t4.a4)
--                              ->  Seq Scan on t5
--                              ->  Hash
--                                    ->  Seq Scan on t4
--                        ->  Materialize
--                              ->  Index Only Scan using t1_pkey on t1
--                  ->  Hash
--                        ->  Seq Scan on t3
--            ->  Index Only Scan using t2_a2_idx on t2
--                  Index Cond: (a2 = ANY (ARRAY[t3.a3, $1, $2, ..., $1023]))
--    Generated hints: /*+ Leading(((((t5 t4) t1) t3) t2)) SeqScan(t5) SeqScan(t4) HashJoin(t4 t5) IndexOnlyScan(t1 t1_pkey) NestLoop(t1 t4 t5) SeqScan(t3) HashJoin(t1 t3 t4 t5) IndexOnlyScan(t2 t2_a2_idx) YbBatchedNL(t1 t2 t3 t4 t5) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (18 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading(((((t5 t4) t1) t3) t2)) Rows(t4 t5 !10000) */ explain (hints on, costs off) select count(*) from t1, t2, t3, t4, t5 where a2=a3 and a2=a4 and a2=a5;
RESET yb_enable_cbo;

-- Hint a cross join with bad table name ROWS hint. Should get warnings/errors.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Memoize, Nested Loop, Seq Scan -> Index Only Scan, YB Batched Nested Loop.
-- Output with yb_enable_cbo = on:
--   WARNING:  unused hint: Rows(t0 t4 #10000)
--   WARNING:  bad relation name "t0" in rows hint: Rows(t0 t4 #10000) (use alias name from EXPLAIN)
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                                                                                                                         QUERY PLAN
--    Aggregate
--      ->  YB Batched Nested Loop Join
--            Join Filter: (t3.a3 = t2.a2)
--            ->  Hash Join
--                  Hash Cond: (t4.a4 = t3.a3)
--                  ->  Nested Loop
--                        ->  Hash Join
--                              Hash Cond: (t5.a5 = t4.a4)
--                              ->  Seq Scan on t5
--                              ->  Hash
--                                    ->  Seq Scan on t4
--                        ->  Materialize
--                              ->  Index Only Scan using t1_pkey on t1
--                  ->  Hash
--                        ->  Seq Scan on t3
--            ->  Index Only Scan using t2_a2_idx on t2
--                  Index Cond: (a2 = ANY (ARRAY[t3.a3, $1, $2, ..., $1023]))
--    Generated hints: /*+ Leading(((((t5 t4) t1) t3) t2)) SeqScan(t5) SeqScan(t4) HashJoin(t4 t5) IndexOnlyScan(t1 t1_pkey) NestLoop(t1 t4 t5) SeqScan(t3) HashJoin(t1 t3 t4 t5) IndexOnlyScan(t2 t2_a2_idx) YbBatchedNL(t1 t2 t3 t4 t5) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (18 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading(((((t5 t4) t1) t3) t2)) Rows(t4 t0 #10000) */ explain (hints on, costs off) select count(*) from t1, t2, t3, t4, t5 where a2=a3 and a2=a4 and a2=a5;
RESET yb_enable_cbo;

-- Syntax error in parallel hint. Should get warnings/errors.
-- TODO(#36093): "errors found in hints" is missing; the parse error is
-- reported only after planning.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Output with yb_enable_cbo = on:
--   INFO:  pg_hint_plan: hint syntax error at or near "hrd"
--   DETAIL:  enforcement must be soft or hard: Parallel
--   WARNING:  error in hint: Parallel(t1 3 soft)
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                              QUERY PLAN
--    Finalize Aggregate
--      ->  Index Only Scan using t1_pkey on t1
--            Partial Aggregate: true
--    Generated hints: /*+ IndexOnlyScan(t1 t1_pkey) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Parallel(t1 3 hrd) */ explain (hints on, costs off) select count(*) from t1;
RESET yb_enable_cbo;

-- Bad table name in parallel hint. Should get warnings/errors.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Output with yb_enable_cbo = on:
--   WARNING:  unused hint: Parallel(t11 3 hard)
--   WARNING:  bad relation name "t11" in parallel hint: Parallel(t11 3 hard) (use alias name from EXPLAIN)
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                              QUERY PLAN
--    Finalize Aggregate
--      ->  Index Only Scan using t1_pkey on t1
--            Partial Aggregate: true
--    Generated hints: /*+ IndexOnlyScan(t1 t1_pkey) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model on) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Parallel(t11 3 hard) */ explain (hints on, costs off) select count(*) from t1;
RESET yb_enable_cbo;

-- Hard Parallel on a partitioned table disables non-partial paths on the
-- inheritance parent but leaves hinted partial paths.  Should not warn that
-- hinting found no path.
set pg_hint_plan.yb_enable_internal_hint_test to off;
set yb_enable_base_scans_cost_model to on;
set yb_enable_parallel_append to on;
set parallel_setup_cost to 0;
set parallel_tuple_cost to 0;
/*+ Parallel(prt1 2 hard) */ explain (costs off) select count(*) from prt1;
reset parallel_setup_cost;
reset parallel_tuple_cost;

-- Hard Parallel gets the parallel plan at the default parallel costs too.
/*+ Parallel(prt1 2 hard) */ explain (costs off) select count(*) from prt1;

-- pg_current_xact_id() is parallel unsafe, so the query cannot run in
-- parallel.  Hard Parallel is not used as intended.
/*+ Parallel(prt1 2 hard) */ explain (costs off) select count(*) from prt1 where pg_current_xact_id() is not null;
set pg_hint_plan.yb_bad_hint_mode to error;
/*+ Parallel(prt1 2 hard) */ explain (costs off) select count(*) from prt1 where pg_current_xact_id() is not null;
set pg_hint_plan.yb_bad_hint_mode to warn;
reset yb_enable_base_scans_cost_model;
reset yb_enable_parallel_append;
set pg_hint_plan.yb_enable_internal_hint_test to on;

-- Use bad name 't22' in hint. Should get warnings and whatever plan was found without the bad leading hint.
/*+ Leading(((((t5 t4) t1) t3) t22)) */ explain (hints on, costs off) select count(*) from t1, t2, t3, t4, t5 where a2=a3 and a2=a4 and a2=a5;

-- Turn on flag to force failure on bad hint and try query. Should get an error.
set pg_hint_plan.yb_bad_hint_mode to error;
/*+ Leading(((((t5 t4) t1) t3) t22)) */ explain (hints on, costs off) select count(*) from t1, t2, t3, t4, t5 where a2=a3 and a2=a4 and a2=a5;

-- Turn on replanning flag and try query again.
set pg_hint_plan.yb_bad_hint_mode to replan;
/*+ Leading(((((t5 t4) t1) t3) t22)) */ explain (hints on, costs off) select count(*) from t1, t2, t3, t4, t5 where a2=a3 and a2=a4 and a2=a5;
set pg_hint_plan.yb_bad_hint_mode to error;

-- Try Insert statement. Should give an error since 't1' is used for the target relation.
/*+ Leading((((t3 t1) t2) dt)) */ explain (hints on, costs off) insert into t1 select t1.* from t1, t2, t3, (select b4 from t4, t5 dt where a4=a5 group by b4, b5) dt where t1.a1=t2.a2 and a1=a3 and a1=b4;

-- Delete statement with wrong relation 't1_3' in the hint. Should give error.
/*+ Leading((((t3 t1_1) t2) dt)) Leading((t4 t1_3)) */ explain (hints on, costs off) delete from t1 where a1 not in (select b1 from t1, t2, t3, (select b4 from t4, t5 t1 where a4=a5 group by b4, b5) dt where t1.a1=t2.a2 and a1=a3 and a1=b4);

-- Should fail because alias is not used.
/*+ IndexScan(t1 t1_a1_asc_b1_asc_idx) */ explain (hints on, costs off) delete from t1 as x where a1=5;

-- Try to join subqueries first. This is illegal because they are semijoined so should see warnings.
set pg_hint_plan.yb_bad_hint_mode to warn;
-- The fallback plan has no Materialize or Memoize: PG19 builds neither
-- under a nested loop that a hint disables (#36009).
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--   WARNING:  no valid method found for join with UID 53
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                                                                                                                                                                                                                                                                                                                                                                                                      QUERY PLAN
--    Aggregate (UID 84)
--      ->  Nested Loop (UID 82)
--            Disabled: true
--            Join Filter: (t2.b2 = t5.a5)
--            ->  HashAggregate (UID 64)
--                  Group Key: t5.a5
--                  ->  HashAggregate (Hint Alias : unnamed_subquery_1) (UID 10)
--                        Group Key: t5.a5, t5.b5
--                        ->  Seq Scan on t5 (UID 7)
--            ->  YB Batched Nested Loop Join (UID 76)
--                  Disabled: true
--                  Join Filter: (t2.a2 = t1.a1)
--                  ->  YB Batched Nested Loop Join (UID 53)
--                        Disabled: true
--                        Join Filter: (t1.b1 = t4.a4)
--                        ->  HashAggregate (UID 49)
--                              Group Key: t4.a4
--                              ->  HashAggregate (Hint Alias : unnamed_subquery) (UID 4)
--                                    Group Key: t4.a4, t4.b4
--                                    ->  Seq Scan on t4 (UID 1)
--                        ->  Index Only Scan using t1_a1_asc_b1_asc_idx on t1 (UID 26)
--                              Index Cond: (b1 = ANY (ARRAY[t4.a4, $1, $2, ..., $1023]))
--                  ->  Index Scan using t2_a2_idx on t2 (UID 35)
--                        Index Cond: (a2 = ANY (ARRAY[t1.a1, $1025, $1026, ..., $2047]))
--    Generated hints: /*+ Leading((unnamed_subquery_1 ((unnamed_subquery t1) t2))) IndexOnlyScan(t1 t1_a1_asc_b1_asc_idx) YbBatchedNL(t1 unnamed_subquery) IndexScan(t2 t2_a2_idx) YbBatchedNL(t1 t2 unnamed_subquery) NestLoop(t1 t2 unnamed_subquery unnamed_subquery_1) SeqScan(t5) SeqScan(t4) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model off) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (25 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading((((unnamed_subquery unnamed_subquery_1) t1) t2)) */ explain (hints on, costs off, uids on) select count(*) from t1, t2 where a1=a2 and b1 in (select a4 from t4 group by a4, b4) and b2 in (select a5 from t5 group by a5, b5);
RESET yb_enable_cbo;

set pg_hint_plan.yb_bad_hint_mode to replan;
-- Not OK since forcing t1 and t2 to be directly joined. Should generate warnings and replan.
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--   WARNING:  no valid method found for join with UID 48
--   WARNING:  unused hints, and/or hints causing errors, exist
--   WARNING:  replanning without hints
--                                                                                                                                                                                                                                                                                                                                           QUERY PLAN
--    Aggregate (UID 73)
--      ->  Hash Join (UID 65)
--            Hash Cond: (t1.a1 = t3.a3)
--            ->  Nested Loop (UID 53)
--                  ->  Seq Scan on t2 (UID 40)
--                  ->  Memoize (UID 52)
--                        Cache Key: t2.a2
--                        Cache Mode: binary
--                        ->  Index Only Scan using t1_a1_desc_idx on t1 (UID 6)
--                              Index Cond: (a1 < t2.a2)
--            ->  Hash (UID 74)
--                  ->  Seq Scan on t3 (UID 44)
--    Generated hints: /*+ Leading(((t2 t1) t3)) SeqScan(t2) IndexOnlyScan(t1 t1_a1_desc_idx) NestLoop(t1 t2) SeqScan(t3) HashJoin(t1 t2 t3) Set(yb_enable_optimizer_statistics off) Set(yb_enable_base_scans_cost_model off) Set(enable_hashagg on) Set(enable_material on) Set(enable_memoize on) Set(enable_sort on) Set(enable_incremental_sort on) Set(max_parallel_workers_per_gather 2) Set(parallel_tuple_cost 0.22) Set(parallel_setup_cost 4080.00) Set(min_parallel_table_scan_size 1024) Set(yb_prefer_bnl on) Set(yb_bnl_batch_size 1024) Set(yb_fetch_row_limit 1024) Set(from_collapse_limit 8) Set(join_collapse_limit 8) Set(yb_max_merge_scan_streams 64) Set(geqo false) */
--   (13 rows)
SET yb_enable_cbo = legacy_mode;
/*+ Leading(((t1 t2) t3)) noNestLoop(t1 t2) */ explain (hints on, costs off, uids on) select max(a1) from t1 join t2 on a1<a2 join t3 on a1=a3;
RESET yb_enable_cbo;

set pg_hint_plan.yb_bad_hint_mode to warn;
-- Should warn since planner will not try joining t2-t3.
-- The fallback plan has no Materialize or Memoize: PG19 builds neither
-- under a nested loop that a hint disables (#36009).
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--   WARNING:  no valid method found for join with UID 37
--   WARNING:  unused hints, and/or hints causing errors, exist
--                                 QUERY PLAN
--    Aggregate (UID 50)
--      ->  Nested Loop (UID 43)
--            Join Filter: (t1.a1 > t3.a3)
--            ->  Nested Loop (UID 37)
--                  Disabled: true
--                  ->  Seq Scan on t2 (UID 30)
--                  ->  Index Only Scan using t1_a1_desc_idx on t1 (UID 4)
--                        Index Cond: (a1 < t2.a2)
--            ->  Materialize (UID 41)
--                  ->  Seq Scan on t3 (UID 34)
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
/*+ noNestLoop(t1 t2) noNestLoop(t1 t3) */ explain (costs off, uids on) select max(a1) from t1 join t2 on a1<a2 join t3 on a1>a3;
RESET yb_enable_cbo;

drop schema yb_hints cascade;

-- Test fix for incorrect pruning of joins.
drop schema if exists yb26670 cascade;
create schema yb26670;
set search_path to yb26670;

create table t0(c0 int4range , c1 BIT VARYING(40) );
create table t1(c0 DECIMAL );
create table t2(c0 bytea , c1 REAL );
create table t3(c0 inet , c1 int4range ) WITHOUT OIDS ;
create table t4(c0 TEXT );
create temporary view v6(c0) AS (SELECT '132.63.53.50' FROM t2*, t1*, t3, t4*, t0* WHERE lower_inf(((((t0.c0)*(t3.c1)))+(((t3.c1)+(t3.c1))))) LIMIT 2444285747789238479);

-- Can't generate hints here because the final plan has a join replaced by a RESULT node.
-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                                      QUERY PLAN
--    HashAggregate  (cost=27512797.00..27513497.00 rows=40000 width=12)
--      Group Key: (- (+ strpos(t4.c0, v6.c0)))
--      ->  Nested Loop  (cost=0.00..20012797.00 rows=1000000000 width=4)
--            ->  Nested Loop  (cost=0.00..12700.50 rows=1000000 width=64)
--                  ->  Nested Loop Left Join  (cost=0.00..104.00 rows=1000 width=64)
--                        Join Filter: false
--                        ->  Seq Scan on t2  (cost=0.00..94.00 rows=1000 width=0)
--                        ->  Result  (cost=0.00..0.00 rows=0 width=64)
--                              Replaces: Join on v6, t4
--                              One-Time Filter: false
--                  ->  Materialize  (cost=0.00..99.00 rows=1000 width=0)
--                        ->  Seq Scan on t1  (cost=0.00..94.00 rows=1000 width=0)
--            ->  Materialize  (cost=0.00..99.00 rows=1000 width=0)
--                  ->  Seq Scan on t0  (cost=0.00..94.00 rows=1000 width=0)
--    Generated hints: none
--   (15 rows)
SET yb_enable_cbo = legacy_mode;
explain (hints on) SELECT MAX((0.6002056)::MONEY) FROM t1*, ONLY t0, ONLY v6 LEFT OUTER JOIN t4* ON TRUE RIGHT OUTER JOIN t2* ON FALSE GROUP BY - (+ (strpos(t4.c0, v6.c0)));
RESET yb_enable_cbo;
SELECT MAX((0.6002056)::MONEY) FROM t1*, ONLY t0, ONLY v6 LEFT OUTER JOIN t4* ON TRUE RIGHT OUTER JOIN t2* ON FALSE GROUP BY - (+ (strpos(t4.c0, v6.c0)));

drop schema yb26670 cascade;

drop schema if exists yb_merge_scan_hint cascade;
create schema yb_merge_scan_hint;
reset all;
set search_path to yb_merge_scan_hint;
set pg_hint_plan.yb_enable_internal_hint_test to on;

create table test (k1 INT, v1 INT, v2 INT, bucket_id INT GENERATED ALWAYS AS (yb_hash_code(k1) % 3) STORED, PRIMARY KEY (bucket_id ASC, k1));
insert into test (select s, s from generate_series (1, 123456) s);
create index test_pkey2 on test(bucket_id ASC, k1 DESC);
create index i1 on test(bucket_id asc, v1 asc);
create index i2 on test(v2 asc);
create index i2d on test(v2 desc);
analyze test;

set yb_enable_cbo to on;
set pg_hint_plan.yb_bad_hint_mode to warn;

-- Unhinted merge scan via SET.  These have no hint, so the internal hint
-- test round-trips generated IndexScan / IndexOnlyScan (merge = on).
-- i1d is created after this: i1 and i1d are cost-tied for ORDER BY v1.
set pg_hint_plan.yb_internal_hint_test_fail to on;
reset yb_max_merge_scan_streams;
explain (hints on, costs off) select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
explain (hints on, costs off) select bucket_id, v1 from test where v1 > 112345 and bucket_id IN (0, 1, 2) order by v1;
set pg_hint_plan.yb_internal_hint_test_fail to off;
create index i1d on test(bucket_id asc, v1 desc);

-- Same query across GUC default/1 and IndexScan with no merge option, merge=on, merge=off.
-- GUC 1 is below the 3-stream SAOP, so merge does not fire even with merge=on.
reset yb_max_merge_scan_streams;
/*+ indexscan(test test_pkey) */ explain (hints on, costs off) select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;

/*+ indexscan(test test_pkey(merge=on)) */ explain (hints on, costs off) select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;

/*+ indexscan(test test_pkey(merge=off)) */ explain (hints on, costs off) select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;

set yb_max_merge_scan_streams = 1;
/*+ indexscan(test test_pkey) */ explain (hints on, costs off) select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;

/*+ indexscan(test test_pkey(merge=on)) */ explain (hints on, costs off) select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;

/*+ indexscan(test test_pkey(merge=off)) */ explain (hints on, costs off) select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;

reset yb_max_merge_scan_streams;

-- TODO(#33985): for the three EXCEPT ALL statements below, the hints generated from
-- PG19's HashSetOp plan include Leading(dt1dt2); expected: no Leading hint.
explain (hints on, costs off) /*+ IndexScan(test i1d (merge=on)) IndexScan(test_1 i1 (merge=off)) */
SELECT *
FROM (
    SELECT *
    FROM test
    WHERE v1 > 112345
      AND bucket_id IN (0, 1, 2)
    ORDER BY v1
) AS dt1

EXCEPT ALL

SELECT *
FROM (
    SELECT *
    FROM test
    WHERE v1 > 112345
      AND bucket_id IN (0, 1, 2)
    ORDER BY v1
) AS dt2;

explain (hints on, costs off) /*+ IndexScan(test (merge=off) i1d (merge=on)) IndexScan(test_1 (merge=on) i1 (merge=off)) */
SELECT *
FROM (
    SELECT *
    FROM test
    WHERE v1 > 112345
      AND bucket_id IN (0, 1, 2)
    ORDER BY v1
) AS dt1

EXCEPT ALL

SELECT *
FROM (
    SELECT *
    FROM test
    WHERE v1 > 112345
      AND bucket_id IN (0, 1, 2)
    ORDER BY v1
) AS dt2;

explain (hints on, costs off)
/*+ IndexScan(test (merge=off) test_pkey (merge=on)) IndexScan(test_1 (merge=off) i1d) */
SELECT *
FROM (
    SELECT *
    FROM test
    WHERE v1 > 112345
      AND bucket_id IN (0, 1, 2)
    ORDER BY k1
) AS dt1
EXCEPT ALL
SELECT *
FROM (
    SELECT *
    FROM test
    WHERE v1 > 112345
      AND bucket_id IN (0, 1, 2)
    ORDER BY k1
) AS dt2;

-- One IndexScan, two named indexes.  Per-index merge overrides the table
-- option and the two indexes disagree with each other.  ORDER BY k1 uses
-- test_pkey; ORDER BY v1 uses i1.
/*+ IndexScan(test (merge=on) test_pkey (merge=off) i1 (merge=on)) */ explain (hints on, costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
/*+ IndexScan(test (merge=on) test_pkey (merge=off) i1 (merge=on)) */ explain (hints on, costs off)
select * from test where v1 > 112345 and bucket_id IN (0, 1, 2) order by v1;
/*+ IndexScan(test (merge=off) test_pkey (merge=on) i1 (merge=off)) */ explain (hints on, costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
/*+ IndexScan(test (merge=off) test_pkey (merge=on) i1 (merge=off)) */ explain (hints on, costs off)
select * from test where v1 > 112345 and bucket_id IN (0, 1, 2) order by v1;

-- IndexOnlyScan on a secondary index (i1).  YB primary keys cannot
-- IndexOnlyScan.
/*+ IndexOnlyScan(test i1 (merge=on)) */ explain (hints on, costs off)
select bucket_id, v1 from test where v1 > 112345 and bucket_id IN (0, 1, 2) order by v1;
/*+ IndexOnlyScan(test i1 (merge=off)) */ explain (hints on, costs off)
select bucket_id, v1 from test where v1 > 112345 and bucket_id IN (0, 1, 2) order by v1;

-- Interaction of merge=on/off with yb_max_merge_scan_streams.
-- PK (c1, c2, c3): c1 IN (0,1,2) AND c2 IN (0,1,2) is 3 streams for ORDER BY
-- c2 and 9 streams for ORDER BY c3.
create table t (c1 int, c2 int, c3 int, n int,
  primary key (c1 asc, c2 asc, c3 asc));
insert into t
select c1, c2, c3, c1 * 100 + c2 * 10 + c3
from generate_series(0, 2) c1,
     generate_series(0, 2) c2,
     generate_series(0, 9) c3;
analyze t;

-- Covering secondary index: YB PKs cannot IndexOnlyScan.
create index t_idx on t(c1, c2, c3);

-- GUC 3: merge=on should merge ORDER BY c2 (3 streams) but not ORDER BY c3 (9).
set yb_max_merge_scan_streams = 3;
/*+ IndexScan(t t_pkey (merge=on)) */ explain (costs off)
select * from t where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c2;
/*+ IndexScan(t t_pkey (merge=on)) */ explain (costs off)
select * from t where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c3;
/*+ IndexOnlyScan(t t_idx (merge=on)) */ explain (costs off)
select c2, c3 from t where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c2;
/*+ IndexOnlyScan(t t_idx (merge=on)) */ explain (costs off)
select c2, c3 from t where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c3;

-- GUC 0: merge=on uses the GUC default, so ORDER BY c3 (9 streams) merges.
set yb_max_merge_scan_streams = 0;
/*+ IndexScan(t t_pkey (merge=on)) */ explain (costs off)
select * from t where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c3;

-- Set() disagrees with the session GUC.  Placement relative to IndexScan
-- should not matter: Set hints are applied at planner start.
-- merge=off still suppresses merge when Set() would otherwise allow it.
set yb_max_merge_scan_streams = 0;
/*+ Set(yb_max_merge_scan_streams 3) IndexScan(t t_pkey (merge=on)) */ explain (costs off)
select * from t where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c2;
/*+ IndexScan(t t_pkey (merge=on)) Set(yb_max_merge_scan_streams 3) */ explain (costs off)
select * from t where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c2;
/*+ Set(yb_max_merge_scan_streams 3) IndexScan(t t_pkey (merge=off)) */ explain (costs off)
select * from t where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c2;
/*+ IndexScan(t t_pkey (merge=off)) Set(yb_max_merge_scan_streams 3) */ explain (costs off)
select * from t where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c2;

-- Set(0) with merge=on: merge=on still uses the GUC default of 64.
reset yb_max_merge_scan_streams;
/*+ Set(yb_max_merge_scan_streams 0) IndexScan(t t_pkey (merge=on)) */ explain (costs off)
select * from t where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c3;

-- Keys are folded at parse, so MERGE=on and merge=off are the same option
-- and per-index merge=off replaces the relation-level on.
/*+ IndexScan(t (MERGE=on) t_pkey (merge=off)) */ explain (costs off)
select * from t where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c2;

-- Partitioned table.  Relation-level and per-index merge=off must reach
-- the partitions (aliases pt_1, ...; partition index names are not pt_pkey).
create table pt (c1 int, c2 int, c3 int, n int,
  primary key (c1 asc, c2 asc, c3 asc)) partition by list (c1);
create table pt_0 partition of pt for values in (0);
create table pt_1 partition of pt for values in (1);
create table pt_2 partition of pt for values in (2);
insert into pt
select c1, c2, c3, c1 * 100 + c2 * 10 + c3
from generate_series(0, 2) c1,
     generate_series(0, 2) c2,
     generate_series(0, 9) c3;
analyze pt;

reset yb_max_merge_scan_streams;
/*+ IndexScan(pt pt_pkey (merge=on)) */ explain (costs off)
select * from pt where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c2;
/*+ IndexScan(pt (merge=off)) */ explain (costs off)
select * from pt where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c2;
/*+ IndexScan(pt pt_pkey (merge=off)) */ explain (costs off)
select * from pt where c1 in (0, 1, 2) and c2 in (0, 1, 2) order by c2;

-- Derived SAOPs.  The query has no condition on bucket_id; the merge scan's
-- bucket_id IN (0, 1, 2) is derived from the generated column.  A merge=on
-- hint derives it whether yb_max_merge_scan_streams is 0 or > 0, and a
-- merge=off hint suppresses it in both cases.
set yb_enable_derived_saops to on;
set yb_max_merge_scan_streams = 0;
/*+ IndexScan(test test_pkey (merge=on)) */ explain (costs off)
select * from test where k1 > 112345 order by k1;
/*+ IndexScan(test test_pkey (merge=off)) */ explain (costs off)
select * from test where k1 > 112345 order by k1;
reset yb_max_merge_scan_streams;
/*+ IndexScan(test test_pkey (merge=on)) */ explain (costs off)
select * from test where k1 > 112345 order by k1;
/*+ IndexScan(test test_pkey (merge=off)) */ explain (costs off)
select * from test where k1 > 112345 order by k1;

-- merge=on does not override the cost model.  Only the YB cost model costs
-- merge streams, so with yb_enable_cbo off no merge path is built and the
-- hint is reported as unused.
set yb_enable_cbo to off;
/*+ IndexScan(test test_pkey (merge=on)) */ explain (costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
set yb_enable_cbo to on;

-- Malformed merge options are parse errors, so yb_bad_hint_mode can catch them.
reset yb_max_merge_scan_streams;
/*+ IndexScan(test test_pkey (merge=yes)) */ explain (costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
/*+ IndexScan(test test_pkey (foo=on)) */ explain (costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
/*+ IndexScan(test test_pkey (merge)) */ explain (costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
/*+ IndexScan((merge=on) test test_pkey) */ explain (costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
/*+ IndexScan(test test_pkey (merge=on)*/ explain (costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
/*+ SeqScan(test (merge=on)) */ explain (costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
/*+ NestLoop(a b (merge=on)) */ explain (costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
/*+ IndexScanRegexp(test test_pkey (merge=on)) */ explain (costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
/*+ IndexScan(test test_pkey ()) */ explain (costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
-- Unusable index must not apply relation-level merge=on to every index.
set yb_max_merge_scan_streams = 0;
/*+ IndexScan(test (merge=on) nosuch) */ explain (hints on, costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
reset yb_max_merge_scan_streams;
set pg_hint_plan.yb_bad_hint_mode to error;
/*+ IndexScan(test test_pkey (merge=yes)) */ explain (costs off)
select * from test where k1 > 112345 and bucket_id IN (0, 1, 2) order by k1;
set pg_hint_plan.yb_bad_hint_mode to warn;

drop schema yb_merge_scan_hint cascade;

\set ECHO none
