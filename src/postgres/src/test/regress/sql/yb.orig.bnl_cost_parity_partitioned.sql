-- Cost parity of the four join methods over a partitioned inner relation, with
-- the planner's own choice.  The inner is a partitioned copy of ce.r, and the
-- joins on the partition key are yb.orig.bnl_cost_parity's #30580 unique-key
-- probes.  chosen is the join method planned when the hint fixes only the join
-- order.  The batched nested loop needs an Append in which every partition's
-- scan takes the batch of keys.  Without such an Append, the BNL rows fail the
-- plan validation and chosen is never BNL (#35384, #35551).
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
--   661-693  ce.rL, ce.rT, ce.rS and ce.rH, whose primary key adds to pk a
--            column that the query equates with a constant or an IN list,
--            joined on pk: inner joins with a 16- and a 256-row outer, and
--            with the 256-row outer under LIMIT 10.
--
-- Join on the partition key.  The nested loop reads one partition for each
-- outer row, and the batched nested loop reads the partitions that hold the
-- keys of the batch.  The batched nested loop makes the fewest requests,
-- except with the 1-row outer, where the two nested loops make the same two
-- requests.  The nested loop is costed for one partition for each outer row.
-- The batched nested loop is costed for the partitions that a batch is
-- expected to reach if its keys are spread over the partitions as the
-- table's rows are.  With the 1-row outer, the two nested loops are costed
-- alike.  The planner chooses the batched nested loop, except with the
-- 1024-row outer, where it chooses the merge join, which makes 7 requests
-- where the batched nested loop makes 3 or 4.  The keys of ce.s are in two of
-- ce.rP's four leaf partitions, and the batched nested loop is costed for all
-- four.
-- 611-613 fail until the cost follows where the outer rows' keys are (#34914).
--
-- Join on b.  Both nested loops read every partition, for each outer row or
-- for the batch, and both are costed for every partition.  The planner
-- chooses the batched nested loop, which makes the fewest requests.
--
-- Key with a constant or an IN list.  The batched nested loop reads, for each
-- batch, the partitions that the constant or the list leaves: on ce.rT and
-- ce.rS those that hold keys of the batch, and on ce.rL and ce.rH all of them,
-- because the batched clause on pk alone does not prune them.  On ce.rT it is
-- costed for the partitions that a batch is expected to reach, nearly all four
-- for a batch of 16 or more keys.  On the other three it is costed for every
-- partition that the constant or the list leaves, on ce.rS including
-- ce.rS_hi, which no batch reaches.
-- It is first by cost_rank and by rt_rank, except in 663 and 693 (below) and
-- in 672 and 692.  In 672 and 692, the constant leaves four partitions of
-- ce.rT or ce.rH, and the 256 keys of the batch, looked up in all four, cost
-- more work than the hash join's read of the rows that the constant leaves:
-- the batched nested loop makes as many requests as the hash join, with more
-- work, and the planner chooses the hash join.  The rows where cost_rank and
-- rt_rank disagree:
-- - 661, 662 and 681: one method makes fewer requests and another does less
--   work, and the cost weighs the two where rt_rank takes the requests first:
--   the hash join's 7 requests against the merge join's 4 (661, 662), and the
--   nested loop's 17 against the hash and merge joins' 4 (681).
-- - 672, 673 and 692: the nested loop reads the inner side once into a
--   Materialize and compares every pair in its Join Filter, as it does in 691
--   and 693.  The requests and the work count only the reads, so it ties with
--   the hash join, and the cost puts it last.  It disagrees with the cost in
--   672 and 692, where rt_rank puts it ahead of the batched nested loop, and
--   in 673, where rt_rank puts it ahead of the merge join (below).
-- - 663 and 673: the merge join is costed for the rows it takes from each
--   input, but each input reads a full page after its first request (#41442).
--   In 663 the planner chooses it, with 8 requests against the batched nested
--   loop's 6.
-- - 693: the partition scans under the hash join make two requests each, and
--   the cost counts one (#41441).  The planner chooses the hash join, and the
--   batched nested loop, which makes the merge join's requests with more
--   work, comes after the merge join by cost_rank and by rt_rank.
--
-- DEPENDENCY: yb.orig.bnl_cost_parity_setup
--
-- The columns of the first report are those of yb.orig.bnl_cost_parity's
-- #30580 report, and those of the 661-693 report are those of its DISTINCT
-- section without rows_scanned.  Unlike those reports, these also print the
-- queries whose cost_rank and rt_rank agree, because the planner's choice is
-- part of the assertion.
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

-- Partitioned copies of ce.r whose key adds a column that the queries equate
-- with a constant or an IN list, and that the join does not use.
-- ce.rL: g = pk % 8, partitioned by list on g, two values per partition, so
-- that g in (0..5) leaves three of the four partitions.
create table ce.rL (
    g int,
    pk int,
    e int,
    v char(666),
    primary key (g asc, pk asc)
) partition by list (g);
select format('create table ce.rL_%s partition of ce.rL for values in (%s, %s)'
              ' with (colocation = off)', i, 2 * i, 2 * i + 1)
from generate_series(0, 3) i \gexec
alter table ce.rL alter column e set statistics 10000;
insert into ce.rL select pk % 8, pk, e, v from ce.r;
analyze ce.rL;

-- ce.rT: ce.rL's rows, with the partition of g = 2 and 3 partitioned again by
-- hash on pk, so that g = 2 leaves four partitions, which a batch reaches by
-- pk.
create table ce.rT (
    g int,
    pk int,
    e int,
    v char(666),
    primary key (g asc, pk asc)
) partition by list (g);
create table ce.rT_0 partition of ce.rT for values in (0, 1)
    with (colocation = off);
create table ce.rT_1 partition of ce.rT for values in (2, 3)
    partition by hash (pk);
select format('create table ce.rT_1_%s partition of ce.rT_1'
              ' for values with (modulus 4, remainder %s) with (colocation = off)',
              i, i)
from generate_series(0, 3) i \gexec
create table ce.rT_2 partition of ce.rT for values in (4, 5)
    with (colocation = off);
create table ce.rT_3 partition of ce.rT for values in (6, 7)
    with (colocation = off);
alter table ce.rT alter column e set statistics 10000;
insert into ce.rT select * from ce.rL;
analyze ce.rT;

-- ce.rS: w = pk % 4, partitioned by range on pk as ce.rP, with the partition
-- of pk 4000..7999 partitioned again by hash on w, so that w = 1 leaves three
-- partitions: ce.rS_lo, one of ce.rS_mid's two and ce.rS_hi.  A batch reaches
-- by pk the two that hold ids of ce.s, ce.rS_lo and the one of ce.rS_mid.
create table ce.rS (
    pk int,
    w int,
    e int,
    v char(666),
    primary key (pk asc, w asc)
) partition by range (pk);
create table ce.rS_lo partition of ce.rS for values from (minvalue) to (4000)
    with (colocation = off);
create table ce.rS_mid partition of ce.rS for values from (4000) to (8000)
    partition by hash (w);
create table ce.rS_mid_0 partition of ce.rS_mid
    for values with (modulus 2, remainder 0) with (colocation = off);
create table ce.rS_mid_1 partition of ce.rS_mid
    for values with (modulus 2, remainder 1) with (colocation = off);
create table ce.rS_hi partition of ce.rS for values from (8000) to (maxvalue)
    with (colocation = off);
alter table ce.rS alter column e set statistics 10000;
insert into ce.rS select pk, pk % 4, e, v from ce.r;
analyze ce.rS;

-- ce.rH: a = pk % 10, partitioned by hash on (a, pk), so that a = 3 leaves
-- every partition, and every partition runs for each batch: the batched
-- clause on pk alone does not prune a key on (a, pk).
create table ce.rH (
    a int,
    pk int,
    e int,
    v char(666),
    primary key (a asc, pk asc)
) partition by hash (a, pk);
select format('create table ce.rH_%s partition of ce.rH'
              ' for values with (modulus 4, remainder %s) with (colocation = off)',
              i, i)
from generate_series(0, 3) i \gexec
alter table ce.rH alter column e set statistics 10000;
insert into ce.rH select pk % 10, pk, e, v from ce.r;
analyze ce.rH;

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

insert into queries (qid, descr, query)
with outers(qoff, n, lim) as (
    values (1, 16, ''), (2, 256, ''), (3, 256, ' limit 10')
),
base(qid, descr, tmpl) as (
    values
    (660, 'rL g in (0..5), pk',
        'select s.id from ce.s s join ce.rL r on r.pk = s.id where s.z <= @N@ and r.g in (0, 1, 2, 3, 4, 5) and r.e <= 600@O@'),
    (670, 'rT g = 2, pk',
        'select s.id from ce.s s join ce.rT r on r.pk = s.id where s.z <= @N@ and r.g = 2 and r.e <= 600@O@'),
    (680, 'rS pk, w = 1',
        'select s.id from ce.s s join ce.rS r on r.pk = s.id where s.z <= @N@ and r.w = 1 and r.e <= 600@O@'),
    (690, 'rH a = 3, pk',
        'select s.id from ce.s s join ce.rH r on r.pk = s.id where s.z <= @N@ and r.a = 3 and r.e <= 600@O@')
)
select b.qid + o.qoff,
       b.descr || ' ' || o.n || '-outer' || case when o.lim = '' then '' else ' limit 10' end,
       replace(replace(b.tmpl, '@N@', o.n::text),
               '@O@', case when o.lim = '' then ' order by s.id' else o.lim end)
from base b, outers o;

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
    where qid < 660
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

-- 661-693: every method but the nested loop that probes for each outer row
-- makes one to three requests for each partition it reads, so the requests tie
-- more often, and a batch's keys looked up in a partition that holds few of
-- them cost seeks that rows_scanned leaves out.
-- rt_rank ranks by read_reqs, then by work with a tolerance, as for the
-- DISTINCT section of yb.orig.bnl_cost_parity.
with c as (
    select *,
           rank() over (partition by qid order by total_cost, startup_cost) cost_rank,
           lag(read_reqs) over w prev_reqs,
           lag(work) over w prev_work
    from join_costs
    where qid > 660
    window w as (partition by qid order by read_reqs, work, label)
),
m as (
    select *,
           sum(case when prev_reqs is null
                      or read_reqs <> prev_reqs
                      or work > prev_work + work_slack(prev_work, read_reqs)
                    then 1 else 0 end)
               over (partition by qid order by read_reqs, work, label
                     rows between unbounded preceding and current row) rt_rank
    from c
)
select qid, descr,
       rank_labels(array_agg(label order by cost_rank, label),
                   array_agg(cost_rank order by cost_rank, label))               cost_rank,
       chosen,
       rank_labels(array_agg(label order by rt_rank, label),
                   array_agg(rt_rank::bigint order by rt_rank, label))           rt_rank,
       string_agg(cost_mask(total_cost), ' ' order by cost_rank, label)          total_cost,
       string_agg(round(read_reqs)::bigint::text, ' ' order by rt_rank, label)   read_reqs,
       string_agg(cost_mask(work), ' ' order by rt_rank, label)                  work,
       max(actual_rows)                                                          actual_rows
from m join join_choice using (qid)
group by qid, descr, chosen
order by qid;

reset yb_bnl_batch_size;
delete from queries;
delete from query_method_hints;
drop table ce.rP;
drop table ce.rP16;
drop table ce.rL;
drop table ce.rT;
drop table ce.rS;
drop table ce.rH;
