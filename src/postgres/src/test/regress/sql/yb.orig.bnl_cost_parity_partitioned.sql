-- Cost parity of the four join methods over a partitioned inner relation, with
-- the planner's own choice.  The inner is ce.rP or ce.rP16, two partitioned
-- copies of ce.r, and the joins on the partition key are
-- yb.orig.bnl_cost_parity's #30580 unique-key probes.  chosen is the join
-- method planned when the hint fixes only the join order.  The batched nested
-- loop needs an Append in which every partition's scan takes the batch of
-- keys.  Without such an Append, the BNL rows fail the plan validation and
-- chosen is never BNL (#35384, #35551).
--
-- Cases:
--   601-633  ce.rP, which has four leaf partitions (one of its three
--            partitions is itself partitioned), joined on its partition key
--            pk: inner, semi and anti joins with a 256-, 1024-, 1- and 16-row
--            outer.
--   641      ce.rP joined on b, which is not its partition key: an inner join
--            with a 4-row outer.
--   651-653  ce.rP16, which has 16 partitions, joined on its partition key:
--            inner joins with a 1-, 16- and 256-row outer.
--
-- Join on the partition key.  The nested loop reads one partition for each
-- outer row, and the batched nested loop reads the partitions that hold the
-- keys of the batch.  The batched nested loop makes the fewest requests,
-- except with the 1-row outer, where the two nested loops make the same two
-- requests.  The nested loop is costed for one partition for each outer row.
-- The batched nested loop is costed as if every key of the batch matched in
-- every partition, including the partitions that run-time pruning skips,
-- which comes to about the partition count times its cost over ce.r (#35742).
-- The planner chooses:
--   1-row outer     the nested loop.
--   16-row outer    the batched nested loop over ce.rP.  Over ce.rP16, the
--                   nested loop, which makes 17 requests where the batched
--                   nested loop makes 7 (#35742).
--   256-row outer   the batched nested loop.
--   1024-row outer  the merge join, which makes 7 requests where the batched
--                   nested loop makes 3 or 4 (#35742).
-- 652 fails until the batched nested loop is costed for the partitions that a
-- batch reaches (#35742), and 611-613 until the cost follows where the outer
-- rows' keys are (#34914).
--
-- Join on b.  Both nested loops read every partition, for each outer row or
-- for the batch, and both are costed for every partition.  The planner
-- chooses the batched nested loop, which makes the fewest requests.
--
-- DEPENDENCY: yb.orig.bnl_cost_parity_setup
--
-- The columns are those of yb.orig.bnl_cost_parity's #30580 report.  Unlike
-- that report, this one also prints the queries whose cost and work orders
-- agree, because the planner's choice is part of the assertion.
\c bnl_cost_parity_test
set client_min_messages to 'warning';

create table ce.rP (
    pk int,
    a int,
    a5 int,
    b int,
    c char(10),
    d int,
    e int,
    bl bool,
    v char(666),
    primary key (pk asc)
) partition by range (pk);
create table ce.rP_lo partition of ce.rP for values from (minvalue) to (4000)
    with (colocation = off);
create table ce.rP_mid partition of ce.rP for values from (4000) to (8000)
    partition by range (pk);
create table ce.rP_mid_lo partition of ce.rP_mid for values from (4000) to (6000)
    with (colocation = off);
create table ce.rP_mid_hi partition of ce.rP_mid for values from (6000) to (8000)
    with (colocation = off);
create table ce.rP_hi partition of ce.rP for values from (8000) to (maxvalue)
    with (colocation = off);
create index nonconcurrently on ce.rP (b asc);
alter table ce.rP alter column e set statistics 10000;
insert into ce.rP select * from ce.r;
analyze ce.rP;

create table ce.rP16 (
    pk int,
    a int,
    a5 int,
    b int,
    c char(10),
    d int,
    e int,
    bl bool,
    v char(666),
    primary key (pk asc)
) partition by range (pk);
do $$
begin
    for i in 0..15 loop
        execute format(
            'create table ce.rP16_%s partition of ce.rP16'
            ' for values from (%s) to (%s) with (colocation = off)',
            i,
            case when i = 0 then 'minvalue' else (i * 800)::text end,
            case when i = 15 then 'maxvalue' else ((i + 1) * 800)::text end);
    end loop;
end $$;
alter table ce.rP16 alter column e set statistics 10000;
insert into ce.rP16 select * from ce.r;
analyze ce.rP16;

delete from queries;
delete from query_method_hints;
insert into queries (qid, descr, query)
with outers(qoff, n) as (
    values (0, 256), (10, 1024), (20, 1), (30, 16)
),
base(qid, descr, tmpl) as (
    values
    (601, 'pk inner',
        'select s.id from ce.s s join ce.rP r on r.pk = s.id where s.z <= @N@ and r.e <= 600 order by s.id'),
    (602, 'pk semi',
        'select s.id from ce.s s where s.z <= @N@ and exists (select 1 from ce.rP r where r.pk = s.id and r.e <= 600) order by s.id'),
    (603, 'pk anti',
        'select s.id from ce.s s where s.z <= @N@ and not exists (select 1 from ce.rP r where r.pk = s.id and r.e <= 600) order by s.id')
)
select b.qid + o.qoff, b.descr || ' ' || o.n || '-outer',
       replace(b.tmpl, '@N@', o.n::text)
from base b, outers o;

insert into queries (qid, descr, query) values
    (641, 'b  inner 4-outer',
        'select s.id from ce.s s join ce.rP r on r.b = s.x where s.z <= 4 and r.e <= 600 order by s.x');

insert into queries (qid, descr, query)
select 650 + o.i, 'rP16 pk ' || o.n || '-outer',
       replace('select s.id from ce.s s join ce.rP16 r on r.pk = s.id where s.z <= @N@ and r.e <= 600 order by s.id',
               '@N@', o.n::text)
from (values (1, 1), (2, 16), (3, 256)) o(i, n);

-- With the 1024-row outer, the batched nested loop of the inner join and the
-- semijoin costs about the same whether it reads the outer in primary key
-- order and keeps that order through the join, or reads it through the index
-- on z and sorts above the join.  Pin the first (#38249).
insert into query_method_hints values
    (611, 'BNL', 'IndexScan(s s_pkey)'),
    (612, 'BNL', 'IndexScan(s s_pkey)');

-- Plan validation, as in yb.orig.bnl_cost_parity, except that the inner's
-- first scanned relation is a partition, aliased r_<n>.  Expect no rows.
select qid, label, join_node_type, outer_alias, inner_alias, method_ok
from join_plans
where not (method_ok and outer_alias = 's' and inner_alias ~ '^r_[0-9]+$')
order by qid, label;

set yb_bnl_batch_size = 1024;

with m as (
    select qid, descr, label, total_cost, actual_rows,
           read_reqs, rows_scanned,
           table_reads, index_reads,
           rank() over (partition by qid order by total_cost, startup_cost) cost_rank,
           rank() over (partition by qid order by read_reqs, rows_scanned)  rt_rank
    from join_costs
)
select qid, descr,
       rank_labels(array_agg(label order by cost_rank, label),
                   array_agg(cost_rank order by cost_rank, label))               cost_rank,
       chosen,
       rank_labels(array_agg(label order by rt_rank, label),
                   array_agg(rt_rank order by rt_rank, label))                   rt_rank,
       string_agg(cost_mask(total_cost), ' ' order by cost_rank, label)          total_cost,
       string_agg(round(read_reqs)::bigint::text, ' ' order by rt_rank, label)   read_reqs,
       string_agg(round(rows_scanned)::bigint::text, ' ' order by rt_rank, label) rows_scanned,
       string_agg(round(table_reads)::bigint::text, ' ' order by rt_rank, label) table_reads,
       string_agg(round(index_reads)::bigint::text, ' ' order by rt_rank, label) index_reads,
       max(actual_rows)                                                          actual_rows
from m join join_choice using (qid)
group by qid, descr, chosen
order by qid;

reset yb_bnl_batch_size;
delete from queries;
delete from query_method_hints;
drop table ce.rP;
drop table ce.rP16;
