-- Test the planner's estimate of what one rescan of a nested loop's
-- partitioned inner side runs and returns against what EXPLAIN reports.
-- DEPENDENCY: yb.orig.bnl_cost_parity_setup
\c bnl_cost_parity_test
set client_min_messages to 'warning';

-- A nested loop rescans its inner side for each outer row.  When the inner
-- side is an Append over the partitions of a table and the join clauses
-- equate every partition key column with a value of the outer row, run-time
-- pruning leaves at most one partition for each rescan, and the Append is
-- costed as one partition.  A batched nested loop rescans its inner side for
-- each batch of outer rows.  Pruning then leaves the partitions that the keys
-- of the batch select, and the Append is costed as each partition by the
-- probability that a key of the batch selects it (#35742).  For the Append
-- under the nested loop of each query, this test compares
--   the loops of the partition scans that the Append is costed for in each
--     rescan with the loops that the scans ran in each rescan, each scan's
--     loops weighted by its cost;
--   the Append's estimated rows with its actual rows for each rescan.
-- act_scan_loops is the number of partition scans that ran for each rescan.

create schema ar;

-- Inner tables of 4000 rows with k = 1..4000 and outer rows for 80 of the
-- keys, 20 in each quarter of the range.  The other columns follow from the
-- key:
--   g    : 8 values, 500 keys each
--   a, b : (a, b) is unique, with 40 values of a and 100 values of b
create table ar.s (id int, g int, a int, b int, primary key (id asc));
insert into ar.s
    select k, (k / 50) % 8, (k - 1) / 100 + 1, (k - 1) % 100 + 1
    from generate_series(50, 4000, 50) k;
analyze ar.s;

create table ar.r_range (k int, v int, primary key (k asc))
    partition by range (k);
select format('create table ar.r_range_%s partition of ar.r_range for values from (%s) to (%s)',
              i, (i - 1) * 1000 + 1, i * 1000 + 1)
from generate_series(1, 4) i \gexec

create table ar.r_hash (k int, v int, primary key (k asc))
    partition by hash (k);
select format('create table ar.r_hash_%s partition of ar.r_hash for values with (modulus 4, remainder %s)',
              i, i)
from generate_series(0, 3) i \gexec

create table ar.r_list (g int, k int, v int, primary key (g asc, k asc))
    partition by list (g);
select format('create table ar.r_list_%s partition of ar.r_list for values in (%s, %s)',
              i, 2 * i, 2 * i + 1)
from generate_series(0, 3) i \gexec

create table ar.r_hash2 (a int, b int, v int, primary key (a asc, b asc))
    partition by hash (a, b);
select format('create table ar.r_hash2_%s partition of ar.r_hash2 for values with (modulus 4, remainder %s)',
              i, i)
from generate_series(0, 3) i \gexec

-- The rows of a = 11, of a = 21 and of a = 31 are in two partitions each.
create table ar.r_range2 (a int, k int, v int, primary key (a asc, k asc))
    partition by range (a, k);
create table ar.r_range2_1 partition of ar.r_range2 for values from (1, 1) to (11, 1051);
create table ar.r_range2_2 partition of ar.r_range2 for values from (11, 1051) to (21, 2051);
create table ar.r_range2_3 partition of ar.r_range2 for values from (21, 2051) to (31, 3051);
create table ar.r_range2_4 partition of ar.r_range2 for values from (31, 3051) to (41, 1);

-- The second partition is partitioned again, by the same key in ar.r_sub and
-- by a column that no join clause equates in ar.r_subv.
create table ar.r_sub (k int, v int, primary key (k asc))
    partition by range (k);
create table ar.r_sub_1 partition of ar.r_sub for values from (1) to (1001);
create table ar.r_sub_2 partition of ar.r_sub for values from (1001) to (2001)
    partition by range (k);
create table ar.r_sub_2_1 partition of ar.r_sub_2 for values from (1001) to (1501);
create table ar.r_sub_2_2 partition of ar.r_sub_2 for values from (1501) to (2001);
create table ar.r_sub_3 partition of ar.r_sub for values from (2001) to (3001);
create table ar.r_sub_4 partition of ar.r_sub for values from (3001) to (4001);

create table ar.r_subv (k int, v int, primary key (k asc, v asc))
    partition by range (k);
create table ar.r_subv_1 partition of ar.r_subv for values from (1) to (1001);
create table ar.r_subv_2 partition of ar.r_subv for values from (1001) to (2001)
    partition by hash (v);
create table ar.r_subv_2_1 partition of ar.r_subv_2 for values with (modulus 2, remainder 0);
create table ar.r_subv_2_2 partition of ar.r_subv_2 for values with (modulus 2, remainder 1);
create table ar.r_subv_3 partition of ar.r_subv for values from (2001) to (3001);
create table ar.r_subv_4 partition of ar.r_subv for values from (3001) to (4001);

-- Partitioned by list on g as ar.r_list, with the partition of g = 2 and 3
-- partitioned again by hash on k.
create table ar.r_gsub (g int, k int, v int, primary key (g asc, k asc))
    partition by list (g);
create table ar.r_gsub_1 partition of ar.r_gsub for values in (0, 1);
create table ar.r_gsub_2 partition of ar.r_gsub for values in (2, 3)
    partition by hash (k);
select format('create table ar.r_gsub_2_%s partition of ar.r_gsub_2 for values with (modulus 4, remainder %s)',
              i + 1, i)
from generate_series(0, 3) i \gexec
create table ar.r_gsub_3 partition of ar.r_gsub for values in (4, 5);
create table ar.r_gsub_4 partition of ar.r_gsub for values in (6, 7);

insert into ar.r_range select k, k from generate_series(1, 4000) k;
insert into ar.r_hash select * from ar.r_range;
insert into ar.r_list select (k / 50) % 8, k, v from ar.r_range;
insert into ar.r_hash2 select (k - 1) / 100 + 1, (k - 1) % 100 + 1, v from ar.r_range;
insert into ar.r_range2 select (k - 1) / 100 + 1, k, v from ar.r_range;
insert into ar.r_sub select * from ar.r_range;
insert into ar.r_subv select * from ar.r_range;
insert into ar.r_gsub select * from ar.r_list;
analyze ar.r_range, ar.r_hash, ar.r_list, ar.r_hash2, ar.r_range2, ar.r_sub,
        ar.r_subv, ar.r_gsub;

-- Only the second partition has an index on k, so the scan of the first
-- partition applies the join clause as a filter (#41130).  Query 16 joins two
-- rows of ar.s, because with all of them the planner makes the Append the outer
-- side of the nested loop.
create table ar.r_local (k int, c int, v int) partition by range (k);
create table ar.r_local_1 partition of ar.r_local for values from (1) to (2001);
create table ar.r_local_2 partition of ar.r_local for values from (2001) to (4001);
create index on ar.r_local_1 (c asc);
create index on ar.r_local_2 (k asc);
insert into ar.r_local select k, k % 50, k from generate_series(1, 4000) k;
analyze ar.r_local;

-- Partitions of unequal sizes: 3000 rows with one value of g in the first and
-- 1000 rows with ten values of g in the second.  Three of the four outer rows
-- have the first partition's value, as three quarters of the inner rows do.
create table ar.r_skew (g int, k int, primary key (g asc, k asc))
    partition by list (g);
create table ar.r_skew_1 partition of ar.r_skew for values in (0);
create table ar.r_skew_2 partition of ar.r_skew
    for values in (1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
insert into ar.r_skew select 0, k from generate_series(1, 3000) k;
insert into ar.r_skew select (k - 1) / 100 + 1, k from generate_series(1, 1000) k;
analyze ar.r_skew;

create table ar.s_skew (id int, g int, primary key (id asc));
insert into ar.s_skew values (1, 0), (2, 0), (3, 0), (4, 5);
analyze ar.s_skew;

create table ar.queries (qid int primary key, descr text, settings text,
                         query text, batched bool default false);

-- Plan and run a query as a nested loop, batched when 'batched' is true, and
-- return the nested loop's inner child.  Memoize and Materialize are off so
-- that the inner child is the rescanned Append whatever the Append costs.
-- Settings turn the other join methods off, because a NestLoop hint allows
-- Memoize and Materialize whatever enable_memoize and enable_material say
-- (#36917).
create function ar.inner_node(batched bool, settings text, query text)
returns jsonb
language sql as
$$
    select jsonb_path_query_first(
               explain_join_json('Set(enable_hashjoin off) Set(enable_mergejoin off) '
                                 || case when batched
                                         then 'Set(enable_nestloop off) '
                                         else 'Set(yb_bnl_batch_size 1) ' end
                                 || 'Set(enable_memoize off) Set(enable_material off) '
                                 || settings,
                                 query),
               'strict $.**{0 to last} ? (@."Node Type" == "Nested Loop" || @."Node Type" == "YB Batched Nested Loop")')
           ->'Plans'->1;
$$;

-- An estimate fails when it is off from the measured value by more than 25%
-- of it, a measured value under one counting as one.
create function ar.verdict(est float8, act float8) returns text
language sql immutable as
$$
    select case when abs(est - act) > 0.25 * greatest(1, act)
                then 'failed' else 'passed' end;
$$;

-- EXPLAIN shows no estimate of the loops of each partition scan.  The
-- Append's cost is the expected loops of each scan for each rescan times the
-- scan's cost, summed, plus half of cpu_tuple_cost for each of the Append's
-- rows (cost_append).  est_weighted_loops is the Append's cost without the
-- cpu_tuple_cost term, and act_weighted_loops is the loops that each scan ran
-- for each rescan times the scan's cost, summed.  scan_loops_ratio is
-- est_weighted_loops over act_weighted_loops, and is null when no scan ran.
create view ar.check_append_rescan_estimates as
select
    qid,
    descr,
    node_type,
    rescans,
    act_scan_loops,
    round((est_weighted_loops / nullif(act_weighted_loops, 0))::numeric, 2)
        scan_loops_ratio,
    est_rows, act_rows,
    ar.verdict(est_weighted_loops, act_weighted_loops) "Scan Loop Estimates",
    ar.verdict(est_rows, act_rows) "Row Estimates",
    startup_cost <= max_subplan_startup_cost startup_within_subplans
from (
    select
        q.qid,
        q.descr,
        n->>'Node Type'                                          node_type,
        (n->>'Actual Loops')::float8                             rescans,
        round((p.loops / (n->>'Actual Loops')::float8)::numeric, 2)::float8
                                                                 act_scan_loops,
        (n->>'Total Cost')::float8
            - current_setting('cpu_tuple_cost')::float8 * 0.5
              * (n->>'Plan Rows')::float8                        est_weighted_loops,
        p.weighted_loops / (n->>'Actual Loops')::float8          act_weighted_loops,
        (n->>'Plan Rows')::float8                                est_rows,
        (n->>'Actual Rows')::float8                              act_rows,
        (n->>'Startup Cost')::float8                             startup_cost,
        p.max_startup_cost                                       max_subplan_startup_cost
    from
        ar.queries q,
        lateral ar.inner_node(q.batched, q.settings, q.query) n,
        lateral (
            select sum((c->>'Actual Loops')::float8) loops,
                   sum((c->>'Total Cost')::float8
                       * (c->>'Actual Loops')::float8) weighted_loops,
                   max((c->>'Startup Cost')::float8) max_startup_cost
            from jsonb_array_elements(n->'Plans') c
        ) p
) v;

-- QID categories:
--   1x: the join key is the partition key, one row for each key
--   2x: several rows for each key
--   3x: a partition is partitioned again
--   4x: the join clauses or the settings leave several partitions for a
--       rescan
--   5x: no partition holds the outer rows' keys
--   6x: the nested loop is batched
insert into ar.queries values
    (11, 'range', '',
     'select * from ar.s s join ar.r_range r on r.k = s.id'),
    (12, 'hash', '',
     'select * from ar.s s join ar.r_hash r on r.k = s.id'),
    (13, 'hash on two columns', '',
     'select * from ar.s s join ar.r_hash2 r on r.a = s.a and r.b = s.b'),
    (14, 'range on two columns', '',
     'select * from ar.s s join ar.r_range2 r on r.a = s.a and r.k = s.id'),
    (15, 'range, another condition on the key', '',
     'select * from ar.s s join ar.r_range r on r.k = s.id where r.k > 0'),
    (16, 'range, key indexed in one partition', '',
     'select * from ar.s s join ar.r_local r on r.k = s.id where r.c = 0 and s.id % 2000 = 0'),
    (21, 'list, 500 rows for each key', '',
     'select * from ar.s s join ar.r_list r on r.g = s.g'),
    (22, 'list, partitions of unequal sizes', '',
     'select * from ar.s_skew s join ar.r_skew r on r.g = s.g'),
    (23, 'list, key computed under a full join', '',
     'select * from ar.s s full join (select id, coalesce(g, 0) c from ar.s) n on n.id = s.id left join ar.r_list r on r.g = n.c'),
    (31, 'partitioned again by the join key', '',
     'select * from ar.s s join ar.r_sub r on r.k = s.id'),
    (32, 'partitioned again by another column', '',
     'select * from ar.s s join ar.r_subv r on r.k = s.id'),
    (41, 'hash on two columns, one of them joined', '',
     'select * from ar.s s join ar.r_hash2 r on r.a = s.a'),
    (42, 'list, enable_partition_pruning off', 'Set(enable_partition_pruning off)',
     'select * from ar.s s join ar.r_list r on r.g = s.g'),
    (43, 'range, inequality on the partition key', '',
     'select * from ar.s s join ar.r_range r on r.k > s.id'),
    (44, 'range on two columns, one joined', '',
     'select * from ar.s s join ar.r_range2 r on r.a = (s.id - 1) / 1400 * 10 + 11'),
    (51, 'range, keys above every partition', '',
     'select * from ar.s s left join ar.r_range r on r.k = s.id + 4000');

insert into ar.queries values
    (61, 'batched, range', '',
     'select * from ar.s s join ar.r_range r on r.k = s.id', true),
    (62, 'batched, range, keys in two partitions', '',
     'select * from ar.s s join ar.r_range r on r.k = s.id where s.id in (50, 2050)', true),
    (63, 'batched, range, keys in one partition', '',
     'select * from ar.s s join ar.r_range r on r.k = s.id where s.id <= 400', true),
    (64, 'batched, list, 500 rows for each key', '',
     'select * from ar.s s join ar.r_list r on r.g = s.g', true),
    (65, 'batched, hash on two columns', '',
     'select * from ar.s s join ar.r_hash2 r on r.a = s.a and r.b = s.b where s.id in (50, 2050)', true),
    (66, 'batched, hash, one column a constant', '',
     'select * from ar.s s join ar.r_hash2 r on r.b = s.b where r.a = 11 and s.id in (50, 2100)', true),
    (67, 'batched, range, a prefix operator on the inner table', '',
     'select * from ar.s s join ar.r_range r on r.k = s.id where ?- lseg(point(0, 0), point(1, r.k / 50 % 2)) and s.id in (50, 2100)', true),
    (68, 'batched, list, key in a list, join on another column', '',
     'select * from ar.s s join ar.r_list r on r.k = s.id where r.g in (0, 1, 2, 3, 4, 5) and s.id in (50, 2100)', true),
    (69, 'batched, list, one partition left, partitioned again', '',
     'select * from ar.s s join ar.r_gsub r on r.k = s.id where r.g in (2, 3) and s.id in (100, 500)', true),
    (70, 'batched, partitioned again, a constant for its key', '',
     'select * from ar.s s join ar.r_subv r on r.k = s.id where r.v = 2100 and s.id in (50, 2100)', true);

-- Every query runs as a nested loop over an Append.  should return no rows.
select qid, descr, node_type from ar.check_append_rescan_estimates
where node_type is distinct from 'Append'
order by qid;

-- The Append's first row comes from the first subplan that runs, so its
-- startup cost is not above the highest of its subplans' startup costs.
-- should return no rows.
select qid, descr from ar.check_append_rescan_estimates
where startup_within_subplans is distinct from true
order by qid;

-- should show 'failed' only in the rows explained below.
-- 32: a key in the partition that is partitioned by v, a column no join
-- clause equates, runs both of that partition's own partitions, so 1.25
-- partitions run for each rescan here.  The Append is costed as all five
-- partitions and their five rows.
-- 42: with enable_partition_pruning off every partition runs for each rescan,
-- and the Append is costed so.  Its row estimate is the sum of the
-- partitions' estimates, each of which takes the key to be one of the
-- partition's own keys, and three of the four partitions return no row.  The
-- join key is not unique: on a unique key the nested loop ends a rescan at the
-- first match, and the partitions after the matching one do not run.
-- 43: a rescan runs the partitions that hold keys above the outer row's, 2.5
-- of the four here.  The Append is costed as all four partitions.  Its row
-- estimate is the sum of the partitions' estimates, none of which takes the
-- outer row's value into account.
-- 44: the join clause equates the first of the two partition key columns with
-- 11, 21 or 31, and a rescan runs the two partitions that hold the value's
-- rows.  The Append is costed as all four partitions and their rows.
-- 51: no partition holds a key of the outer rows, so no partition runs.  The
-- Append is costed as one partition and one row for each rescan, because the
-- estimate does not compare the outer rows' values with the partition bounds
-- (#34914).
-- 63: the keys of the batch are all in the first partition, so one partition
-- runs.  The Append is costed as the partitions that a batch of its size is
-- expected to reach if the keys are spread over the partitions as the rows
-- are, 3.47 of the four here (#34914).
-- 65: the two join clauses are compared with the batch as one row value,
-- which pruning does not use, so every partition runs, and the Append is
-- costed so.  Its row estimate is the sum of the partitions' estimates, each
-- of which takes both keys of the batch to be in its partition, as
-- PostgreSQL does for an equality with a value not known when planning.
-- 66: the join clause has one of the two partition key columns, and the
-- other is equated with a constant.  Pruning looks up each key of the batch
-- without the constant, so every partition runs, and the Append is costed so.
-- Its row estimate is too high as for 65.
-- 68: the join key is not the partition key, so the three partitions that
-- the list leaves run for every batch, and the Append is costed so.  Its row
-- estimate is too high as for 65.
-- 70: the constant leaves one of the two partitions of ar.r_subv_2, which
-- holds half of ar.r_subv_2's rows but runs for every key of the batch in
-- ar.r_subv_2's range.  The rows of the subplans do not give that share, so
-- the Append is costed as all four subplans and their rows.
select qid, descr, rescans, act_scan_loops, scan_loops_ratio, est_rows,
       act_rows, "Scan Loop Estimates", "Row Estimates"
from ar.check_append_rescan_estimates
order by qid;

drop schema ar cascade;
