-- Cost parity of the four join methods over an inner side that is itself a
-- join, with the planner's own choice.  The query is a semijoin of the first
-- 1024 rows of ce.s, one BNL batch, to the join of ce.r (or ce.rC) and ce.x,
-- which links each of the first 5120 r.pk values to four s.id values.
--
-- The batched nested loop passes the batch of s.id values into the inner
-- join, where the scan of ce.x looks up its primary key (pk, sk) with the
-- batch of r.pk values and the batch of s.id values together.  It is costed
-- lowest and does the least work, and chosen is BNL.  chosen is the join
-- method planned without any hint.  Without an inner join that takes the
-- batch through the primary key of ce.x, BNL is costed above HJ and MJ, and
-- chosen is HJ (#40274).
--
-- The work of the four methods is comparable only when their plans differ
-- in the semijoin alone.  The plan validation checks that they scan s the
-- same way and join r to x the same way.
--
-- DEPENDENCY: yb.orig.bnl_cost_parity_setup
--
-- The columns are those of yb.orig.bnl_cost_parity's #30580 report.  Unlike
-- that report, this one also prints the queries whose cost and work orders
-- agree, because the planner's choice of the batched nested loop is part of
-- the assertion.
\c bnl_cost_parity_test
set client_min_messages to 'warning';

create table ce.x (
    pk int,
    sk int,
    primary key (pk asc, sk asc)
) with (colocation = off);
create index nonconcurrently on ce.x (sk asc);
insert into ce.x
    select i, (i + j * 1280) % 5120 + 1
    from generate_series(1, 5120) i, generate_series(0, 3) j;
analyze ce.x;

-- The queries carry no Leading hint: the join order that BNL and chosen take
-- is part of the assertion, and the plan validation below checks it.
delete from queries;
delete from query_method_hints;
insert into queries (qid, descr, query, leading_hint, join_rels)
with rels(rel, qoff) as (
    values ('ce.r', 0), ('ce.rC', 1000)
)
select 801 + r.qoff, 'semi [' || r.rel || ']',
       replace('select s.id from ce.s s where s.id <= 1024 and s.id in (select x.sk from ce.x x join @R@ r on r.pk = x.pk where r.e <= 12)',
               '@R@', r.rel),
       '', 's r x'
from rels r;

-- With the nested loop hint alone, the planner makes the distinct x.sk values
-- the outer of a plain join to s.  With the join order pinned as well, the
-- inner reads x through the index on sk for each outer row.  Pin the join
-- order and the inner join that the other methods take.
insert into query_method_hints
select qid, 'NL', 'Leading((s (r x))) YbBatchedNL(r x) IndexScan(x x_pkey)'
from queries;

select qid, label, hint from query_method_hints order by qid, label;

-- Plan validation, as in yb.orig.bnl_cost_parity, except that the inner is
-- a join: every method must have realized a semijoin with s as its outer.
-- Expect no rows.
select qid, label, join_node_type, join_type, outer_alias, method_ok
from join_plans
where not (method_ok and join_type = 'Semi' and outer_alias = 's')
order by qid, label;

-- The work of the methods is comparable only when their plans differ in the
-- semijoin alone.  The outer must be the same scan of s under every method.
-- Expect one shape for each query.
select qid, count(distinct outer_shape) shapes, min(outer_shape) outer_shape
from join_plans
group by qid
order by qid;

-- The inner must be the same join of r to x under every method.  Expect two
-- shapes for each query, which differ in one condition: the scan of x takes
-- the batch of s.id values under the batched nested loop only.
select qid, string_agg(label, ' ' order by label) labels, inner_shape
from join_plans
group by qid, inner_shape
order by qid, labels;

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
drop table ce.x;
