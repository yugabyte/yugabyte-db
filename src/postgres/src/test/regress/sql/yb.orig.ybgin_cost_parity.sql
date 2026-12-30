-- Compare the planner's cost estimates for a single-table query run with
-- each scan that can serve it against the work each scan actually performs
-- at run time.  The scans are an index scan of a ybgin index (gin_*), an
-- index scan of an LSM index (lsm_*) and a sequential scan (seq).
--
-- DEPENDENCY: yb.orig.ybgin_cost_parity_setup
--
-- Every method is pinned with an IndexScan or SeqScan hint, and the scan node
-- that each one plans to is validated (method_ok) once, up front, from a
-- plain non-executing EXPLAIN (scan_plans).  All the methods of a query
-- return the same rows, so actual_rows must agree per query.
--
-- Each query prints the deterministic run-time work every scan did
-- (EXPLAIN ANALYZE, DEBUG, DIST, SUMMARY ON):
--   rows_scanned     query-level "Storage Rows Scanned": the rows read from
--                    the table and, for an index scan, from the index
--   read_reqs        query-level "Storage Read Requests"
--   recheck_removed  the scan node's "Rows Removed by Index Recheck": rows
--                    that the table returned to an index scan and that
--                    failed its index condition
-- Wall-clock timings vary run to run and are NOT printed.
--
-- The output is COLLAPSED to one row per query, with two method orderings
-- and the planner's own choice:
--   cost_rank  labels ordered by the planner's (total cost, startup cost),
--              cheapest first: the order the planner prefers.
--   chosen     the scan the planner picks without a hint (see the setup's
--              scan_choice).
--   rt_rank    labels ordered by (rows_scanned, read_reqs), least first.
--              rows_scanned counts a row that an index scan fetches from the
--              table like a row that a sequential scan reads in passing,
--              although the fetch is the dearer of the two.  The queries stay
--              clear of the range where that could decide an order: an index
--              scan here reads rows numbering under a quarter of the
--              table's, or more than all of them.
-- Labels tied on a ranking's keys are joined with '=' (e.g. 'gin_j=seq').
-- Cost columns list their values in cost_rank order, work columns in rt_rank
-- order.  The cost model mis-ranks the scans where cost_rank puts a method
-- ahead of one that rt_rank puts ahead of it, and the ranking report prints
-- only those queries: a tie on either side agrees with any order on the
-- other (rank_consistent in the setup).  Costs are masked to one '#' per
-- integer digit to pin each plan's magnitude and the ranking without
-- churning the expected output on small cost moves.
\c ybgin_cost_parity_test
set client_min_messages to 'warning';

------------------------------------------------------------------------------
-- Build the query set.  Each base query is templated over the table: @T@ is
-- d, which is not colocated, or dC, which is colocated, with 1000 added to
-- the qid.  The queries search for the values of the row with id 4321 (org
-- 21, flag 1, code '00004321', word 'kedaba', type 'a'), except the ones on
-- the key "rare" and on the partial index.
------------------------------------------------------------------------------
delete from queries;

insert into queries
with rels(rel, prefix, qoff) as (
    values ('d', 'd', 0), ('dC', 'dc', 1000)
),
base(qid, descr, labels, tmpl) as (
    values
    -- 1xx: an equality on a text column that has a trigram ybgin index and
    -- an LSM index.  One row has the code and three have the word.  Every
    -- code starts with '0', and 625 words start with 'k'.
    (101, 'code = const',
     '{gin_code,lsm_code,lsm_org,seq}'::text[],
     $q$select * from @T@ t where code = '00004321' and org = 21$q$),
    (102, 'word = const',
     '{gin_word,lsm_word,seq}',
     $q$select * from @T@ t where word = 'kedaba'$q$),

    -- 2xx: a containment or a key test on the jsonb column, which has a
    -- ybgin index of each operator class: gin_j is jsonb_ops and gin_jpath
    -- is jsonb_path_ops.  Every row has the keys "id" and "type", four rows
    -- in five have "type": "a", and 100 rows have the key "rare".
    (201, 'j @> one id',
     '{gin_j,gin_jpath,lsm_org,lsm_flag,seq}',
     $q$select * from @T@ t where j @> '{"id": 4321}' and org = 21 and flag = 1$q$),
    (202, 'j @> common type',
     '{gin_j,gin_jpath,lsm_org,seq}',
     $q$select * from @T@ t where j @> '{"type": "a"}' and org = 21$q$),
    (203, 'j ? rare key',
     '{gin_j,lsm_flag,seq}',
     $q$select * from @T@ t where j ? 'rare' and flag = 1$q$),
    (204, 'j @> rare key',
     '{gin_j,gin_jpath,seq}',
     $q$select * from @T@ t where j @> '{"rare": true}'$q$),

    -- 3xx: a containment of two elements on the array column, written in
    -- either order.  Every row has the element 1, and one row has 104321.
    (301, 'tags @> {common, unique}',
     '{gin_tags,lsm_org,seq}',
     $q$select * from @T@ t where tags @> '{1, 104321}' and org = 21$q$),
    (302, 'tags @> {unique, common}',
     '{gin_tags,lsm_org,seq}',
     $q$select * from @T@ t where tags @> '{104321, 1}' and org = 21$q$),

    -- 4xx: a text search on the tsvector column, for two lexemes written in
    -- either order, for one lexeme, for a prefix, and for a lexeme and a
    -- prefix written in either order.  Every row has 'all', one row has
    -- 'id4321', 100 rows have 'org21', and 1100 rows have a lexeme that
    -- begins with 'org2'.  625 words start with 'k'.
    (401, 'v @@ common & unique',
     '{gin_v,lsm_org,seq}',
     $q$select * from @T@ t where v @@ 'all & id4321' and org = 21$q$),
    (402, 'v @@ unique & common',
     '{gin_v,lsm_org,seq}',
     $q$select * from @T@ t where v @@ 'id4321 & all' and org = 21$q$),
    (403, 'v @@ one lexeme',
     '{gin_v,lsm_flag,seq}',
     $q$select * from @T@ t where v @@ 'org21' and flag = 1$q$),
    (404, 'v @@ prefix',
     '{gin_v,seq}',
     $q$select * from @T@ t where v @@ 'org2:*'$q$),
    (405, 'v @@ unique & prefix',
     '{gin_v,gin_word,lsm_word,seq}',
     $q$select * from @T@ t where v @@ 'id4321 & org2:*' and word like 'k%'$q$),
    (406, 'v @@ prefix & unique',
     '{gin_v,gin_word,lsm_word,seq}',
     $q$select * from @T@ t where v @@ 'org2:* & id4321' and word like 'k%'$q$),

    -- 9xx: pairs of a ybgin index scan (odd qid) and an LSM index scan (the
    -- next qid) that return the same rows: one row, the 100 rows of an org,
    -- and the 6667 rows with flag 1.  The ybgin index of the last pair is the
    -- partial one, which holds the 100 rows of org 22, and the scan looks up
    -- an element that every row of the table has.
    (901, 'j @> one id',      '{gin_jpath}',
     $q$select * from @T@ t where j @> '{"id": 4321}'$q$),
    (902, 'code = const',     '{lsm_code}',
     $q$select * from @T@ t where code = '00004321'$q$),
    (903, 'tags @> {org 21}', '{gin_tags}',
     $q$select * from @T@ t where tags @> '{31}'$q$),
    (904, 'org = 21',         '{lsm_org}',
     $q$select * from @T@ t where org = 21$q$),
    (905, 'tags @> {flag 1}', '{gin_tags}',
     $q$select * from @T@ t where tags @> '{2}'$q$),
    (906, 'flag = 1',         '{lsm_flag}',
     $q$select * from @T@ t where flag = 1$q$),
    (907, 'tags @> {common}, org 22', '{gin_tags_org22}',
     $q$select * from @T@ t where tags @> '{1}' and org = 22$q$),
    (908, 'org = 22',         '{lsm_org}',
     $q$select * from @T@ t where org = 22$q$)
)
select b.qid + r.qoff, b.descr || ' [' || r.rel || ']',
       replace(b.tmpl, '@T@', r.rel), r.prefix, b.labels
from base b, rels r;

select qid, query from queries order by qid;

------------------------------------------------------------------------------
-- Plan validation: every (query, method) pair must have planned to the
-- intended scan (method_ok).  Expect no rows: if any appear, the hints
-- failed and the comparison of cost and work below would be meaningless.
-- scan_plans only plans the queries (plain EXPLAIN), so nothing is executed
-- here.
------------------------------------------------------------------------------
select qid, label, node_type, index_name
from scan_plans
where not method_ok
order by qid, label;

------------------------------------------------------------------------------
-- Run every (query, method) pair once and keep the result for the reports.
-- The methods of a query return the same rows: expect no rows.
------------------------------------------------------------------------------
delete from costs;
insert into costs select * from scan_costs;

select qid, descr, min(actual_rows) min_rows, max(actual_rows) max_rows
from costs
group by qid, descr
having min(actual_rows) <> max(actual_rows)
order by qid;

------------------------------------------------------------------------------
-- The planner's choice beside the methods that did the least work.
------------------------------------------------------------------------------
with m as (
    select qid, label,
           rank() over (partition by qid order by rows_scanned, read_reqs) rt_rank
    from costs
    where qid % 1000 < 900
)
select q.qid, q.descr, c.chosen,
       string_agg(m.label, '=' order by m.label) least_work
from queries q join scan_choice c using (qid) join m using (qid)
where m.rt_rank = 1
group by q.qid, q.descr, c.chosen
order by q.qid;

------------------------------------------------------------------------------
-- The queries whose scans the cost model mis-ranks.
------------------------------------------------------------------------------
with m as (
    select qid, descr, label, total_cost, actual_rows,
           rows_scanned, read_reqs, recheck_removed,
           rank() over (partition by qid order by total_cost, startup_cost) cost_rank,
           rank() over (partition by qid order by rows_scanned, read_reqs)  rt_rank
    from costs
    where qid % 1000 < 900
)
select qid, descr,
       rank_labels(array_agg(label order by cost_rank, label),
                   array_agg(cost_rank order by cost_rank, label))               cost_rank,
       chosen,
       rank_labels(array_agg(label order by rt_rank, label),
                   array_agg(rt_rank order by rt_rank, label))                   rt_rank,
       string_agg(cost_mask(total_cost), ' ' order by cost_rank, label)          total_cost,
       string_agg(round(rows_scanned)::bigint::text, ' ' order by rt_rank, label) rows_scanned,
       string_agg(round(read_reqs)::bigint::text, ' ' order by rt_rank, label)   read_reqs,
       string_agg(round(recheck_removed)::bigint::text, ' ' order by rt_rank, label)
                                                                                 recheck_removed,
       max(actual_rows)                                                          actual_rows
from m join scan_choice using (qid)
group by qid, descr, chosen
having not rank_consistent(array_agg(cost_rank order by label),
                           array_agg(rt_rank order by label))
order by qid;

------------------------------------------------------------------------------
-- 9xx: a ybgin index scan and an LSM index scan that return the same rows
-- read as many rows from storage (same_rows_scanned) and must be costed
-- alike: costed_alike is whether the ybgin scan's total cost is between 0.95
-- and 1.2 times the LSM scan's.
------------------------------------------------------------------------------
select g.qid, g.descr gin_query, l.descr lsm_query, g.actual_rows,
       g.rows_scanned = l.rows_scanned                          same_rows_scanned,
       g.total_cost / l.total_cost between 0.95 and 1.2         costed_alike
from costs g join costs l on l.qid = g.qid + 1
where g.qid % 1000 in (901, 903, 905, 907)
order by g.qid;

------------------------------------------------------------------------------
-- The pair that returns 6667 rows, with a LIMIT that the first response of
-- neither scan satisfies.  The two Limit nodes must be costed alike as well:
-- a Limit pays for the responses that follow a scan's first one in
-- proportion to the rows that it reads from them, whichever index the scan
-- reads.  The queries are only planned.
------------------------------------------------------------------------------
select r.rel,
       g.plan->'Plans'->0->>'Index Name'                        gin_index,
       l.plan->'Plans'->0->>'Index Name'                        lsm_index,
       (g.plan->>'Total Cost')::float8 / (l.plan->>'Total Cost')::float8
           between 0.95 and 1.2                                 costed_alike
from (values ('d'), ('dc')) r(rel),
     lateral (select explain_scan_json(
                  'IndexScan(t ' || r.rel || '_tags)',
                  'select * from ' || r.rel ||
                  ' t where tags @> ''{2}'' limit 2000',
                  false)->0->'Plan') g(plan),
     lateral (select explain_scan_json(
                  'IndexScan(t ' || r.rel || '_flag)',
                  'select * from ' || r.rel ||
                  ' t where flag = 1 limit 2000',
                  false)->0->'Plan') l(plan)
order by r.rel;

------------------------------------------------------------------------------
-- A ybgin index scan's estimates against what the scan did: est_read_reqs
-- against read_reqs, and est_nexts against rows_scanned, since the scan
-- reports one next for each row that it reads.  A scan is printed when the
-- requests differ, or when the rows differ by more than a tenth and by more
-- than two rows.  Expect no rows.
------------------------------------------------------------------------------
select qid, descr, label, est_read_reqs, read_reqs, est_nexts, rows_scanned
from costs
where label like 'gin%'
  and (est_read_reqs <> read_reqs
       or abs(est_nexts - rows_scanned) > greatest(rows_scanned / 10, 2))
order by qid, label;

------------------------------------------------------------------------------
-- Queries that are planned without the frequency of an entry: the text
-- search has no lexeme, the array is a parameter of a generic plan, the
-- table has no statistics, or the query has no condition on the indexed
-- column and qualifies for a partial index by its predicate alone.
------------------------------------------------------------------------------
explain (costs off) select id from d t where v @@ '';

set plan_cache_mode = force_generic_plan;
prepare tags_contain(int[]) as select id from d t where tags @> $1;
explain (costs off) execute tags_contain('{104321}');
deallocate tags_contain;
reset plan_cache_mode;

create table unanalyzed (id int primary key, tags int[]);
create index nonconcurrently unanalyzed_tags on unanalyzed using ybgin (tags)
    where id < 100;
explain (costs off)
select id from unanalyzed t where tags @> '{1, 104321}' and id < 100;
explain (costs off) select id from unanalyzed t where id < 100;
drop table unanalyzed;
