-- Compare the planner's cost estimates for a join whose inner table has
-- ybgin indexes, run with each pair of a join method and a scan of that
-- table, against the work each plan actually performs at run time.  The
-- method labels are the join's (bnl is a YB batched nested loop, nl a nested
-- loop, hj a hash join), then the scan's as in yb.orig.ybgin_cost_parity.
--
-- DEPENDENCY: yb.orig.ybgin_cost_parity_setup
--
-- The table o is the outer side of every join and d or dC, aliased t, the
-- inner side.  A ybgin index scan of t searches for a value of o, which
-- differs from row to row of o, so the planner estimates the rows that the
-- scan fetches from the statistics of o.
--
-- A ybgin index scan is the inner side of a nested loop only: it cannot be
-- the inner side of a batched nested loop, and it returns its rows in no
-- order, which a merge join needs.  yb.orig.bnl_cost_parity ranks the merge
-- join against the other methods.
--
-- Every method is pinned with hints and validated once, up front, from a
-- plain non-executing EXPLAIN (join_plans).  The report is collapsed to one
-- row per query as in yb.orig.ybgin_cost_parity, with these differences:
--   chosen     the method the planner picks when the hint fixes only the
--              join order (see the setup's join_choice).
--   rt_rank    labels ordered by the two work counters, in the order that
--              tracks the run time of the query's methods (rows_first):
--              * read_reqs, then rows_scanned, for the joins that have an
--                equality (1xx).  A request costs far more than a row, and
--                the methods differ in requests first.
--              * rows_scanned, then read_reqs, for the joins that only a
--                ybgin index serves (2xx).  The alternative to the index
--                there is a nested loop with a sequential scan of t on
--                its inner side.  That plan reads the table once, in few
--                requests, and evaluates the join condition on every pair
--                of an outer row and a row scanned, work that neither
--                counter shows.
-- The order of the counters reflects the environment that the expected
-- output was recorded in (single node, round trips below a millisecond).
\c ybgin_cost_parity_test
set client_min_messages to 'warning';

------------------------------------------------------------------------------
-- Build the query set.  Each base query is templated over the inner table as
-- in yb.orig.ybgin_cost_parity.  Every row of o has one row of t with its id
-- and its code, two or three rows with its word, and 100 rows with its org.
-- The queries return ids only, so that the width of the rows of t does not
-- decide between a sequential scan and an index scan.
------------------------------------------------------------------------------
delete from join_queries;

insert into join_queries
with rels(rel, prefix, qoff) as (
    values ('d', 'd', 0), ('dC', 'dc', 1000)
),
base(qid, descr, labels, rows_first, whole_probes, tmpl) as (
    values
    -- 1xx: a join that has an equality, which an LSM index and a hash join
    -- can use.  A trigram ybgin index serves an equality on text too, by the
    -- first trigram of the value: every code has the same one, and one word
    -- in sixteen has a given one.  The last query has the containment of 2xx
    -- besides the equality.
    (101, 'code =',
     '{bnl_lsm_code,nl_lsm_code,nl_gin_code,hj_seq}'::text[], false, false,
     $q$select o.id, t.id from o join @T@ t on t.code = o.code$q$),
    (102, 'word =',
     '{bnl_lsm_word,nl_lsm_word,nl_gin_word,hj_seq}', false, true,
     $q$select o.id, t.id from o join @T@ t on t.word = o.word$q$),
    (103, 'org = and j @> one id',
     '{bnl_lsm_org,nl_gin_j,nl_gin_jpath,hj_seq}', false, true,
     $q$select o.id, t.id from o join @T@ t on t.org = o.org and t.j @> o.jdoc$q$),

    -- 2xx: a join on a condition that only a ybgin index serves.  The value
    -- of o is a jsonb document with the key "id", an array or a text search
    -- query with the common and the unique element in either order, an array
    -- that an expression builds, the arrays of tags_m, of which one repeats
    -- in o, the others differ and a third are NULL, or a text search query
    -- with the unique lexeme and a prefix that one lexeme of every row begins
    -- with.  The last two queries stop early: by a LIMIT, and at the first
    -- match of each row of o.
    (201, 'j @> one id',
     '{nl_gin_j,nl_gin_jpath,nl_seq}', true, true,
     $q$select o.id, t.id from o join @T@ t on t.j @> o.jdoc$q$),
    (202, 'tags @> {unique}',
     '{nl_gin_tags,nl_seq}', true, true,
     $q$select o.id, t.id from o join @T@ t on t.tags @> o.tags_u$q$),
    (203, 'tags @> {common, unique}',
     '{nl_gin_tags,nl_seq}', true, true,
     $q$select o.id, t.id from o join @T@ t on t.tags @> o.tags_cu$q$),
    (204, 'tags @> array[common, unique]',
     '{nl_gin_tags,nl_seq}', true, true,
     $q$select o.id, t.id from o join @T@ t on t.tags @> array[1, o.tag]$q$),
    (205, 'tags @> a repeated array, arrays that differ or NULL',
     '{nl_gin_tags,nl_seq}', true, true,
     $q$select o.id, t.id from o join @T@ t on t.tags @> o.tags_m$q$),
    (206, 'v @@ common & unique',
     '{nl_gin_v,nl_seq}', true, true,
     $q$select o.id, t.id from o join @T@ t on t.v @@ o.tq_cu$q$),
    (207, 'v @@ unique & common',
     '{nl_gin_v,nl_seq}', true, true,
     $q$select o.id, t.id from o join @T@ t on t.v @@ o.tq_uc$q$),
    (208, 'v @@ unique & prefix',
     '{nl_gin_v,nl_seq}', true, true,
     $q$select o.id, t.id from o join @T@ t on t.v @@ o.tq_up$q$),
    (209, 'j @> one id, 5 rows in the order of o',
     '{nl_gin_j,nl_gin_jpath,nl_seq}', true, false,
     $q$select o.id, t.id from o join @T@ t on t.j @> o.jdoc order by o.id limit 5$q$),
    (210, 'exists j @> one id',
     '{nl_gin_j,nl_gin_jpath,nl_seq}', true, false,
     $q$select o.id from o where exists (select 1 from @T@ t where t.j @> o.jdoc)$q$)
)
select b.qid + r.qoff, b.descr || ' [' || r.rel || ']',
       replace(b.tmpl, '@T@', r.rel), r.prefix, b.labels,
       b.rows_first, b.whole_probes
from base b, rels r;

select qid, rows_first, query from join_queries order by qid;

------------------------------------------------------------------------------
-- Plan validation: every (query, method) pair must have planned to the
-- intended join and scan (method_ok).  Expect no rows: if any appear, the
-- hints failed and the comparison of cost and work below would be
-- meaningless.  join_plans only plans the queries, so nothing is executed
-- here.
------------------------------------------------------------------------------
select qid, label, planned
from join_plans
where not method_ok
order by qid, label;

------------------------------------------------------------------------------
-- Run every (query, method) pair once and keep the result for the reports.
-- The methods of a query return the same rows: expect no rows.
------------------------------------------------------------------------------
delete from jcosts;
insert into jcosts select * from join_costs;

select qid, descr, min(actual_rows) min_rows, max(actual_rows) max_rows
from jcosts
group by qid, descr
having min(actual_rows) <> max(actual_rows)
order by qid;

------------------------------------------------------------------------------
-- The planner's choice beside the methods that did the least work.
------------------------------------------------------------------------------
select q.qid, q.descr, c.chosen,
       string_agg(r.label, '=' order by r.label) least_work
from join_queries q join join_choice c using (qid) join join_ranks r using (qid)
where r.rt_rank = 1
group by q.qid, q.descr, c.chosen
order by q.qid;

------------------------------------------------------------------------------
-- The queries whose methods the cost model mis-ranks.
------------------------------------------------------------------------------
select qid, descr,
       rank_labels(array_agg(label order by cost_rank, label),
                   array_agg(cost_rank order by cost_rank, label))               cost_rank,
       chosen,
       rank_labels(array_agg(label order by rt_rank, label),
                   array_agg(rt_rank order by rt_rank, label))                   rt_rank,
       string_agg(cost_mask(total_cost), ' ' order by cost_rank, label)          total_cost,
       string_agg(round(rows_scanned)::bigint::text, ' ' order by rt_rank, label) rows_scanned,
       string_agg(round(read_reqs)::bigint::text, ' ' order by rt_rank, label)   read_reqs,
       max(actual_rows)                                                          actual_rows
from join_ranks join join_choice using (qid)
group by qid, descr, chosen
having not rank_consistent(array_agg(cost_rank order by label),
                           array_agg(rt_rank order by label))
order by qid;

------------------------------------------------------------------------------
-- A ybgin index scan's estimate of the rows that it reads against the rows
-- that it read, in the joins where every row of o probes t and every probe
-- reads all of its rows (whole_probes): est_nexts for each probe against
-- rows_scanned less the rows of o.  The estimate is no lower than the
-- planner's estimate of the rows that satisfy the join condition, which can
-- be far above the rows that a scan reads, so only a scan that read more
-- than a tenth above its estimate is printed.  Expect no rows.
------------------------------------------------------------------------------
select c.qid, c.descr, c.label,
       c.est_nexts * c.probes              est_rows_read,
       c.rows_scanned - c.outer_rows       rows_read
from jcosts c join join_queries q using (qid)
where q.whole_probes
  and c.label like 'nl_gin%'
  and c.rows_scanned - c.outer_rows > c.est_nexts * c.probes * 1.1
order by c.qid, c.label;
