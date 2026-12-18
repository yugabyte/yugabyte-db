-- Cost parity of the three nested loop methods under a LIMIT that lets the
-- join stop after its first outer rows: YB Batched Nested Loop (BNL), the
-- un-batched Nested Loop (NL), and the Nested Loop with a Memoize node over
-- its inner scan (NL/m), with the planner's own choice.
--
-- The outer ce.f has 20480 rows and is read in the order of t, of k, or of
-- its primary key.  Its join keys repeat: k takes 512 values, and in the
-- order of t or of the primary key any 512 consecutive rows hold all of
-- them, so the first rows a LIMIT of up to 512 reads all have different
-- keys.  In the order of k, the 40 rows of a key are adjacent.  g takes 8
-- values in rotation.  The inner is ce.r or ce.rC, joined on its primary
-- key.
--
-- NL reads the inner once for each outer row and NL/m once for each new key.
-- BNL reads it once for the batch, which the LIMIT trims to the outer rows
-- it needs, so BNL takes the fewest requests in every query here.
--
-- Hash join and merge join are left out of the ranking, which
-- yb.orig.bnl_cost_parity has for them.  chosen can still be MJ: with the
-- outer in the order of k or in no order, a merge join over the index on k
-- stops as early as BNL does.
--
-- DEPENDENCY: yb.orig.bnl_cost_parity_setup
--
-- The columns are those of yb.orig.bnl_cost_parity's #30580 report, and
-- rt_rank ranks by read_reqs, then rows_scanned.  The report prints only the
-- queries that the cost mis-ranks.
\c bnl_cost_parity_test
set client_min_messages to 'warning';

create table ce.f (
    id int,
    t int,
    k int,
    g int,
    primary key (id asc)
) with (colocation = on);
create index nonconcurrently on ce.f (t asc);
create index nonconcurrently on ce.f (k asc);
insert into ce.f
    select i, i, (i * 239) % 512 + 1, i % 8 + 1
    from generate_series(1, 20480) i;
analyze ce.f;

-- ...901-...906 join ce.f to the inner alone.  ...911 and ...912 join it to
-- ce.s as well, in a nested loop (...911) or a batched nested loop (...912)
-- above the compared join, so the LIMIT is not directly above that join.
delete from queries;
delete from query_method_hints;
insert into queries (qid, descr, query, leading_hint, memoize_inner, outer_joins)
with rels(rel, qoff) as (
    values ('ce.r', 0), ('ce.rC', 1000)
),
base(qid, descr, tmpl, leading_hint, outer_joins) as (
    values
    (901, 'k limit 5',
        'select s.id from ce.f s join @R@ r on r.pk = s.k order by s.t limit 5',
        'Leading((s r))', 0),
    (902, 'k limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.k order by s.t limit 200',
        'Leading((s r))', 0),
    (903, 'k limit 1000',
        'select s.id from ce.f s join @R@ r on r.pk = s.k order by s.t limit 1000',
        'Leading((s r))', 0),
    (904, 'k unordered limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.k limit 200',
        'Leading((s r))', 0),
    (905, 'g limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.g order by s.t limit 200',
        'Leading((s r))', 0),
    (906, 'k in k order limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.k order by s.k limit 200',
        'Leading((s r))', 0),
    (911, 'k under NL limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.k join ce.s t on t.id = s.k order by s.t limit 200',
        'Leading(((s r) t)) NestLoop(s r t) NoMemoize(s r t)', 1),
    (912, 'k under BNL limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.k join ce.s t on t.id = s.k order by s.t limit 200',
        'Leading(((s r) t)) YbBatchedNL(s r t)', 1)
)
select b.qid + r.qoff, b.descr || ' [' || r.rel || ']',
       replace(b.tmpl, '@R@', r.rel), b.leading_hint, true, b.outer_joins
from base b cross join rels r;

-- With the nested loop hint alone, NL takes the Memoize node wherever NL/m
-- is costed lower.
insert into query_method_hints
select qid, 'NL', 'NoMemoize(s r)'
from queries;

-- Plan validation, as in yb.orig.bnl_cost_parity, and the inner of the
-- nested loop must be a Memoize node under NL/m alone.  Expect no rows.
select qid, label, join_node_type, outer_alias, inner_alias, method_ok,
       leading_ok, inner_shape
from join_plans
where label in ('BNL', 'NL', 'NL/m')
  and not (method_ok and leading_ok
           and (inner_shape like 'Memoize %') = (label = 'NL/m'))
order by qid, label;

-- The outer must be the same scan of ce.f under every method.  Expect one
-- shape for each query.
select qid, count(distinct outer_shape) shapes, min(outer_shape) outer_shape
from join_plans
where label in ('BNL', 'NL', 'NL/m')
group by qid
order by qid;

set yb_bnl_batch_size = 1024;

-- Should return only the rows explained below.
--
-- ...901: NL and NL/m are costed below BNL, and chosen is NL/m.  They take 6
-- requests against BNL's 2.  BNL is charged an inner scan of 1024 keys where
-- its batch has 5.
--
-- ...902 and ...903: NL/m is costed below BNL and chosen, and takes 201 or
-- 513 requests against BNL's 2.  The Memoize node is costed for the share of
-- the outer's 20480 rows that find their key cached, 97.5%, where the first
-- 512 rows the LIMIT reads find none (#37390).
--
-- ...904: as ...902, without the ORDER BY.  chosen is MJ.
--
-- ...905: as ...902.  The first 200 rows hold all 8 keys, so NL/m takes 9
-- requests, still above BNL's 2.
--
-- ...906: NL/m is costed below BNL.  The cost of NL/m is in line with its 6
-- requests, because the first 200 rows in the order of k hold 5 keys.  The
-- cost of BNL is too high, as in ...901.  chosen is MJ.
--
-- ...911: as ...902, with the nested loop to ce.s between the compared join
-- and the LIMIT.
--
-- ...912 is not printed: BNL is costed lowest and chosen.
with m as (
    select qid, descr, label, total_cost, actual_rows,
           read_reqs, rows_scanned,
           table_reads, index_reads,
           rank() over (partition by qid order by total_cost, startup_cost) cost_rank,
           rank() over (partition by qid order by read_reqs, rows_scanned)  rt_rank
    from join_costs
    where label in ('BNL', 'NL', 'NL/m')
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
having not rank_consistent(array_agg(cost_rank order by label),
                           array_agg(rt_rank order by label))
order by qid;

reset yb_bnl_batch_size;
delete from queries;
delete from query_method_hints;
drop table ce.f;
