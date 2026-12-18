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
-- values in rotation.  h takes the 512 values in a pseudo-random order, so
-- the first rows repeat some keys: the first 400 rows hold 286 of them.
-- The inner is ce.r or ce.rC, joined on its primary key.
--
-- NL reads the inner once for each outer row and NL/m once for each new key.
-- BNL reads it once for the batch, which the LIMIT trims to the outer rows
-- it needs, so BNL takes the fewest requests in every query here.
--
-- Hash join (HJ) and merge join (MJ) are left out of the ranking where they
-- read both tables whole; yb.orig.bnl_cost_parity ranks them.  With the
-- outer in the order of k or in no order (...904 and ...906), a merge join
-- over the index on k stops as early as BNL does and is ranked as well.
-- ...906 also ranks the hash join: NL/m reads the inner for 10 keys there
-- and must be costed below the hash join, which reads both tables whole.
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
    h int,
    primary key (id asc)
) with (colocation = on);
create index nonconcurrently on ce.f (t asc);
create index nonconcurrently on ce.f (k asc);
insert into ce.f
    select i, i, (i * 239) % 512 + 1, i % 8 + 1, (hashint4(i) & 511) + 1
    from generate_series(1, 20480) i;
analyze ce.f;

-- ...901-...907 join ce.f to the inner alone.  ...911 and ...912 join it to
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
    (906, 'k in k order limit 400',
        'select s.id from ce.f s join @R@ r on r.pk = s.k order by s.k limit 400',
        'Leading((s r))', 0),
    (907, 'h limit 400',
        'select s.id from ce.f s join @R@ r on r.pk = s.h order by s.t limit 400',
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

-- The cost must rank the methods as their requests do.  Should return no
-- rows.
with m as (
    select qid, descr, label, total_cost, actual_rows,
           read_reqs, rows_scanned,
           table_reads, index_reads,
           rank() over (partition by qid order by total_cost, startup_cost) cost_rank,
           rank() over (partition by qid order by read_reqs, rows_scanned)  rt_rank
    from join_costs
    where label in ('BNL', 'NL', 'NL/m')
       or (label = 'MJ' and qid % 1000 in (904, 906))
       or (label = 'HJ' and qid % 1000 = 906)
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

-- The planner's own choice.  Should be BNL except in the queries explained
-- below.
--
-- ...905: chosen is NL/m, which takes 9 requests against BNL's 2, although
-- BNL is costed lower under the LIMIT.  For the join without the LIMIT, NL/m
-- is costed below BNL on startup and in total, as its 28 requests against
-- BNL's 40 warrant.
--
-- ...906: chosen is MJ, which takes the same 2 requests as BNL and scans
-- more rows, although BNL is costed lower under the LIMIT.  For the join
-- without the LIMIT, MJ is costed below BNL on startup and in total, as its
-- 21 requests against BNL's 40 warrant.
select qid, descr, chosen
from join_choice join queries using (qid)
order by qid;

reset yb_bnl_batch_size;
delete from queries;
delete from query_method_hints;
drop table ce.f;
