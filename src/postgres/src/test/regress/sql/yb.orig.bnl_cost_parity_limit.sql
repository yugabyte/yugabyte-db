-- Cost parity of the three nested loop methods with a LIMIT that lets the
-- join stop after its first outer rows: YB Batched Nested Loop (BNL), the
-- un-batched Nested Loop (NL), and the Nested Loop whose inner side is a
-- Memoize node (NL/m), with the planner's own choice.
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
-- outer in the order of k or in no order (...904, ...906, ...918 and
-- ...919), a merge join that reads ce.f by the index on k stops as early as
-- BNL does and is ranked as well.  ...906 also ranks the hash join: NL/m
-- reads the inner for 10 keys there and must be costed below the hash join,
-- which reads both tables whole.  ...913 ranks the hash join for the
-- opposite case: NL/m reads the inner for every outer row that the LIMIT
-- takes there, and must be costed above the hash join, which takes fewer
-- requests.
--
-- ...908 is ...902 with DISTINCT, so that the Limit reads the join's rows
-- from a Unique node.  NL/m reads the inner for every outer row that the
-- LIMIT takes, as in ...902.
--
-- ...909 is ...902 with GROUP BY s.t, so that the Limit reads the join's
-- rows from a GroupAggregate node.  NL/m reads the inner for every outer row
-- that the LIMIT takes, as in ...902.
--
-- ...916 has a LIMIT of 41 and a batch size of 40, so the batched nested
-- loop that reads the compared join's rows reads a second batch of them for
-- the LIMIT's last row.  NL/m reads the inner for the keys of both batches
-- and must be costed above the hash join, which takes fewer requests.
--
-- ...917 joins ce.s to ce.f on k, so that an outer row with a match has 40
-- inner rows.  BNL takes the 210 rows of the LIMIT from the first probe of
-- its first batch, in fewer requests than NL and NL/m take for the outer
-- rows of the LIMIT.  A merge join stops as early as BNL does and is ranked
-- as well.
--
-- ...918 is ...904 with a LIMIT of 1100, more than the batch size of 1024,
-- so BNL reads a second batch of outer rows for the last rows of the LIMIT.
-- The merge join takes fewer requests than BNL and must be costed lower.
-- ...919 is ...918 with OFFSET 1000 LIMIT 100 in place of its LIMIT.  Every
-- method reads the same rows as in ...918, so the methods must be ranked as
-- in ...918.
--
-- ...931 to ...935 are ...902 with the Limit reading the join's rows from a
-- Group node (GROUP BY s.t), a WindowAgg node (row_number() in the order of
-- t), an Incremental Sort node (ORDER BY s.t, r.b), a ProjectSet node
-- (generate_series() in the select list) and a Subquery Scan node (the join
-- in a subquery that has the ORDER BY), one kind of node in each query.
-- NL/m reads the inner for every outer row that the LIMIT takes, as in
-- ...902.
--
-- ...936 is ...913 with FOR UPDATE OF s, so the Limit reads the rows of the
-- joins from a LockRows node.  The hash join is ranked as in ...913.
--
-- ...921 joins ce.s5 on its primary key with yb_fetch_row_limit = 16, so
-- that a scan of all of its 1024 rows takes a request for every 16 rows.
-- NL must scan ce.s5 with the join condition, which takes one request for
-- each outer row, as NL/m does.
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

-- ...901-...909, ...918, ...919 and ...931-...935 join ce.f to the inner
-- alone.  ...911-...916 and ...936 join ce.s as well, so the LIMIT does not
-- read the compared join itself.  The compared join is the outer side of a
-- nested loop (...911), of a batched nested loop (...912 and ...916) and of
-- a hash join (...913 and ...936).  The hint of ...916 sets the batch size
-- for that query alone.
--
-- ...908 needs a Unique node that reads the join's rows in the order of t.
-- With hash aggregation on, the planner removes the duplicates with a
-- HashAggregate, which reads the whole join whatever the LIMIT, so the hint
-- turns hash aggregation off.  ...909 needs a GroupAggregate node and ...931
-- a Group node in the same way.
--
-- ...933 needs an Incremental Sort node that reads the join's rows in the
-- order of t.  With the join hints alone, the planner sorts all of the
-- join's rows with a Sort node, whatever the LIMIT (#42122), so the hint
-- makes every method read ce.f by the index on t.
--
-- ...917 has no twin, because its inner is ce.f.
delete from queries;
delete from query_method_hints;
insert into queries (qid, descr, query, leading_hint, memoize_inner, join_path)
with rels(rel, qoff) as (
    values ('ce.r', 0), ('ce.rC', 1000)
),
base(qid, descr, tmpl, leading_hint, join_path) as (
    values
    (901, 'k limit 5',
        'select s.id from ce.f s join @R@ r on r.pk = s.k order by s.t limit 5',
        'Leading((s r))', ''),
    (902, 'k limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.k order by s.t limit 200',
        'Leading((s r))', ''),
    (903, 'k limit 1000',
        'select s.id from ce.f s join @R@ r on r.pk = s.k order by s.t limit 1000',
        'Leading((s r))', ''),
    (904, 'k unordered limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.k limit 200',
        'Leading((s r))', ''),
    (905, 'g limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.g order by s.t limit 200',
        'Leading((s r))', ''),
    (906, 'k in k order limit 400',
        'select s.id from ce.f s join @R@ r on r.pk = s.k order by s.k limit 400',
        'Leading((s r))', ''),
    (907, 'h limit 400',
        'select s.id from ce.f s join @R@ r on r.pk = s.h order by s.t limit 400',
        'Leading((s r))', ''),
    (908, 'k distinct limit 200',
        'select distinct s.t from ce.f s join @R@ r on r.pk = s.k order by s.t limit 200',
        'Leading((s r)) Set(enable_hashagg off)', ''),
    (909, 'k group by t limit 200',
        'select s.t, count(*) from ce.f s join @R@ r on r.pk = s.k group by s.t order by s.t limit 200',
        'Leading((s r)) Set(enable_hashagg off)', ''),
    (911, 'k as NL outer limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.k join ce.s t on t.id = s.k order by s.t limit 200',
        'Leading(((s r) t)) NestLoop(s r t) NoMemoize(s r t)', 'o'),
    (912, 'k as BNL outer limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.k join ce.s t on t.id = s.k order by s.t limit 200',
        'Leading(((s r) t)) YbBatchedNL(s r t)', 'o'),
    (913, 'k as HJ outer limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.k join ce.s t on t.id = s.k limit 200',
        'Leading(((s r) t)) HashJoin(s r t)', 'o'),
    (916, 'h as BNL outer batch 40 limit 41',
        'select s.id from ce.f s join @R@ r on r.pk = s.h join ce.s t on t.id = s.k limit 41',
        'Leading(((s r) t)) YbBatchedNL(s r t) Set(yb_bnl_batch_size 40)', 'o'),
    (918, 'k unordered limit 1100',
        'select s.id from ce.f s join @R@ r on r.pk = s.k limit 1100',
        'Leading((s r))', ''),
    (919, 'k unordered offset 1000 limit 100',
        'select s.id from ce.f s join @R@ r on r.pk = s.k limit 100 offset 1000',
        'Leading((s r))', ''),
    (931, 'k group by t without aggregate limit 200',
        'select s.t from ce.f s join @R@ r on r.pk = s.k group by s.t order by s.t limit 200',
        'Leading((s r)) Set(enable_hashagg off)', ''),
    (932, 'k window limit 200',
        'select s.id, row_number() over (order by s.t) from ce.f s join @R@ r on r.pk = s.k order by s.t limit 200',
        'Leading((s r))', ''),
    (933, 'k incremental sort limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.k order by s.t, r.b limit 200',
        'Leading((s r)) IndexScan(s f_t_idx)', ''),
    (934, 'k set-returning limit 200',
        'select s.id, generate_series(1, 2) from ce.f s join @R@ r on r.pk = s.k order by s.t limit 200',
        'Leading((s r))', ''),
    (935, 'k subquery limit 200',
        'select q.id from (select s.id, s.t from ce.f s join @R@ r on r.pk = s.k order by s.t) q limit 200',
        'Leading((s r))', ''),
    (936, 'k as HJ outer for update limit 200',
        'select s.id from ce.f s join @R@ r on r.pk = s.k join ce.s t on t.id = s.k limit 200 for update of s',
        'Leading(((s r) t)) HashJoin(s r t)', 'o')
)
select b.qid + r.qoff, b.descr || ' [' || r.rel || ']',
       replace(b.tmpl, '@R@', r.rel), b.leading_hint, true, b.join_path
from base b cross join rels r;
insert into queries (qid, descr, query, leading_hint, memoize_inner, join_path)
values
    (917, 'ce.s to ce.f on k limit 210',
     'select r.id from ce.s s join ce.f r on r.k = s.id limit 210',
     'Leading((s r))', true, '');

-- With the nested loop hint alone, NL takes the Memoize node wherever NL/m
-- is costed lower.
insert into query_method_hints
select qid, 'NL', 'NoMemoize(s r)'
from queries;

-- Plan validation, as in yb.orig.bnl_cost_parity, and the inner of the
-- nested loop must be a Memoize node for NL/m alone.  Expect no rows.
select qid, label, join_node_type, outer_alias, inner_alias, method_ok,
       leading_ok, inner_shape
from join_plans
where label in ('BNL', 'NL', 'NL/m')
  and not (method_ok and leading_ok
           and (inner_shape like 'Memoize %') = (label = 'NL/m'))
order by qid, label;

-- The outer must be the same scan of ce.f, or of ce.s in ...917, for every
-- method.  Expect one shape for each query.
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
       or (label = 'MJ' and qid % 1000 in (904, 906, 917, 918, 919))
       or (label = 'HJ' and qid % 1000 in (906, 913, 916, 936))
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
-- BNL is costed lower with the LIMIT.  For the join without the LIMIT, NL/m
-- is costed below BNL on startup and in total, as its 28 requests against
-- BNL's 40 warrant.
--
-- ...906: chosen is MJ, which takes the same 2 requests as BNL and scans
-- more rows, although BNL is costed lower with the LIMIT.  For the join
-- without the LIMIT, MJ is costed below BNL on startup and in total, as its
-- 21 requests against BNL's 40 warrant.
--
-- ...913: chosen is HJ, which takes 20 requests against BNL's 8, although
-- BNL is costed lower with the LIMIT.  For the compared join without the
-- LIMIT, BNL is costed lowest neither on startup, where NL/m is, nor in
-- total, where HJ is, as HJ's 33 requests against BNL's 40 warrant.
--
-- ...916: chosen is HJ, which takes 18 requests against BNL's 6, although
-- BNL is costed lower with the LIMIT.  For the compared join without the
-- LIMIT, BNL is costed lowest neither on startup, where NL/m is, nor in
-- total, where HJ is, as HJ's 33 requests against BNL's 532 warrant.
--
-- ...917: chosen is MJ, which is costed lowest with the LIMIT, as its 2
-- requests against BNL's 3 warrant.
--
-- ...918 and ...919: chosen is MJ, which is costed lowest with the LIMIT, as
-- its 3 requests against BNL's 5 warrant.
--
-- ...933: chosen is HJ with a Sort node, which takes 33 requests against
-- BNL's 4, although BNL is costed lower with the LIMIT (#42122).
--
-- ...936: chosen is HJ, which takes 21 requests against BNL's 9, although
-- BNL is costed lower with the LIMIT, for the reason given at ...913.
select qid, descr, chosen
from join_choice join queries using (qid)
order by qid;

-- ...921.  The test fails when NL is costed lower with a Materialize node as
-- its inner side: that node's input is a scan of ce.s5 without the join
-- condition, which takes more requests than the scans with the join
-- condition take for the outer rows of the LIMIT.
delete from queries;
delete from query_method_hints;
insert into queries (qid, descr, query, memoize_inner) values
    (921, 'k fetch 16 limit 5 [ce.s5]',
     'select s.id from ce.f s join ce.s5 r on r.id = s.k order by s.t limit 5',
     true);
insert into query_method_hints
select qid, 'NL', 'NoMemoize(s r)'
from queries;

-- The test needs a scan of all of ce.s5 that takes many requests.  At the
-- default yb_fetch_row_limit that scan takes 2 requests, and NL then takes
-- fewer requests with a Materialize node than without one.
set yb_fetch_row_limit = 16;

-- Plan validation, as above.  Expect no rows.
select qid, label, join_node_type, outer_alias, inner_alias, method_ok,
       leading_ok, inner_shape
from join_plans
where label in ('BNL', 'NL', 'NL/m')
  and not (method_ok and leading_ok
           and (inner_shape like 'Memoize %') = (label = 'NL/m'))
order by qid, label;

-- The outer must be the same scan of ce.f for every method.  Expect one
-- shape.
select qid, count(distinct outer_shape) shapes, min(outer_shape) outer_shape
from join_plans
where label in ('BNL', 'NL', 'NL/m')
group by qid
order by qid;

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

reset yb_fetch_row_limit;
reset yb_bnl_batch_size;
delete from queries;
delete from query_method_hints;
drop table ce.f;
