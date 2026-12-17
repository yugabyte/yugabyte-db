-- Test planner's roundtrip estimates for Parallel Index/IndexOnly scans.
-- DEPENDENCY: yb.orig.roundtrip_estimate_setup
\c roundtrip_test
set client_min_messages to 'warning';

-- No index rebuild here: the shared setup defines every secondary as
-- INCLUDE (vv).  Serial projects v/* (uncovered -> Index Scan); this suite
-- projects vv (covered -> Index Only Scan).  --memstore_size_mb=1 (see
-- TestPgRegressPlannerEstimates) flushes the setup's indexes to SST so the
-- parallel range splitter (Tablet::GetTabletKeyRanges, which walks SST index
-- blocks) measures real per-range read RPCs.  yb_test_force_parallel = force
-- ignores the parallel_workers reloption.

delete from queries;

-- QID categories:
--   1xxxx: contiguous key ranges
--   2xxxx: Seq Scan + wide key range + storage/local filters
--   3xxxx: sparse IN-list key probes
--   4xxxx: clustered IN-list key probes
--   5xxxx: seeknext-style contiguous index ranges
--   6xxxx: narrow ybctid-projecting Parallel Index Scan width probes
--   8xxxx: Seq Scan of a table in one parallel range at the default range size

-- range queries.
insert into queries (qid, query)
with relations(rel, qidrel) as (
    values ('ce.r',  0),
           ('ce.rC', 1000)
),
ranges(qidbase, predicate) as (
    values (100, '##COL## between 1 and 10000'),
           (200, '##COL## between 1 and 11000')
),
scans(qidoff, target, predicol) as (
    values (1, '*',  'pk'),  -- Parallel Index Scan using PK index
           (2, 'vv',  'b'),   -- Parallel Index Only Scan on non-PK index
           (3, 'b, vv', 'b'), -- Parallel Index Only Scan on non-PK index
           -- request ybctid.  returning ybctid from IOS unsupported.
           (4, 'ybctid, *',  'pk'),  -- Index Scan using PK index
           (5, 'ybctid, vv',  'b')    -- Index Scan using non-PK index
)
select
    10000 + r.qidrel + rng.qidbase + s.qidoff as qid,
    'select ' || s.target || ' from ' || r.rel || ' where ' ||
    replace(rng.predicate, '##COL##', s.predicol) as query
from relations r, ranges rng, scans s;

-- filter combination queries.
insert into queries (qid, query)
with relations(rel, qidrel) as (
    values ('ce.r',  0),
           ('ce.rC', 1000)
),
filter_combos(qidbase, qidoff, target, predicol, extra) as (
    -- Parallel Seq Scan
    values (000, 1, '*', null, null),
           (000, 2, 'ybctid, *', null, null),
    -- PK Index Scan: + storage filter, + local filter
           (100, 1, '*', 'pk', 'pk % 100 <= 33'),
           (100, 2, '*', 'pk', 'pk % 100 <= 33 and non_pushable(pk) <= 12345'),
    -- non-PK Index Scan: + storage index filter, + storage table filter,
    --                    + local filter
           (200, 1, 'vv', 'b',  'b % 100 <= 33'),
           (200, 2, 'vv', 'b',  'b % 100 <= 33 and e % 100 <= 33'),
           (200, 3, 'vv', 'b',  'b % 100 <= 33 and e % 100 <= 33 and non_pushable(e) <= 12345'),
    -- Index Only Scan: + storage filter, + local filter
           (300, 1, 'b, vv', 'b',  'b % 100 <= 33'),
           (300, 2, 'b, vv', 'b',  'b % 100 <= 33 and non_pushable(b) <= 12345')
)
select
    20000 + r.qidrel + fc.qidbase + fc.qidoff as qid,
    'select ' || fc.target || ' from ' || r.rel
    || case when fc.predicol is null then '' else
        ' where ' || fc.predicol || ' between 1 and 10000'
        || ' and ' || fc.extra end as query
from relations r, filter_combos fc;

-- IN-list queries with sparse, non-contiguous first-key matches.
insert into queries (qid, query)
with relations(rel, qidrel) as (
    values ('ce.r',  0),
           ('ce.rC', 1000)
),
in_list(qidoff, target, predicol, items) as (
    values (1, '*', 'pk',
            '1, 100, 1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 9000, 10000, 11000, 12000, 12345'),
           (2, 'vv', 'b',
            '1, 100, 1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 9000, 10000, 11000, 12000, 12345'),
           (3, 'b, vv', 'b',
            '1, 100, 1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 9000, 10000, 11000, 12000, 12345')
)
select
    30000 + r.qidrel + il.qidoff as qid,
    'select ' || il.target || ' from ' || r.rel
    || ' where ' || il.predicol || ' in (' || il.items || ')' as query
from relations r, in_list il;

-- IN-list queries with tightly clustered first-key matches (single scan page).
insert into queries (qid, query)
with relations(rel, qidrel) as (
    values ('ce.r',  0),
           ('ce.rC', 1000)
),
in_list(qidoff, target, predicol, items) as (
    values (1, '*', 'pk', '1, 2, 3, 4, 5, 6, 7, 8'),
           (2, 'vv', 'b',  '1, 2, 3, 4, 5, 6, 7, 8'),
           (3, 'b, vv', 'b', '1, 2, 3, 4, 5, 6, 7, 8')
)
select
    40000 + r.qidrel + il.qidoff as qid,
    'select ' || il.target || ' from ' || r.rel
    || ' where ' || il.predicol || ' in (' || il.items || ')' as query
from relations r, in_list il;

-- seeknext-style queries.
insert into queries (qid, query)
with colocations(colo, qidcolo) as (
    values ('',  0),
           ('C', 5000)
),
columns(col_id, col, forward_pred, backward_pred) as (
    values (1, 'dv1',   '<= 1',    '<= 1 order by dv1 desc'),
           (2, 'f1000', '<= 10',   '<= 10 order by f1000 desc'),
           (3, 'f100',  '<= 100',  '<= 100 order by f100 desc')
),
scans(qidbase, is_only_scan, is_backward) as (
    values (1000, false, false),
           (2000, true,  false),
           (3000, false, true),
           (4000, true,  true)
)
select
    50000 + s.qidbase + c_colo.qidcolo
        + row_number() over (partition by c_colo.colo, s.qidbase order by c.col_id) as qid,
    'select ' ||
    case when s.is_only_scan then c.col || ', vv' else 'vv, ' || c.col end ||
    ' from sn.r' || c_colo.colo ||
    ' where ' || c.col || ' ' ||
    case when s.is_backward then c.backward_pred else c.forward_pred end as query
from colocations c_colo,
     scans s,
     columns c;

-- Narrow ybctid-projecting Parallel Index Scan on the PK.
insert into queries values
    (60001, $$select ybctid, a from ce.r where pk <= 1000$$),
    (61001, $$select ybctid, a from ce.rC where pk <= 1000$$);

-- Parallel Seq Scan of a table smaller than the default parallel range size.
insert into queries values
    (80001, $$select * from sn.r$$),
    (81001, $$select * from sn.rC$$);

-- Block 1 (baseline): force parallel paths to surface estimation errors.
-- Range-size-vs-loops policy: if a block's range count creates per-executor
-- unevenness (e.g. only 2 ranges across 4+1 loops) so the integer-rounded
-- per-loop estimate flips on rounding alone, adjust range_size for that
-- block.  Do NOT use this rule to hide legitimate model mismatches such as
-- "way too many empty ranges": empty ranges per se shouldn't accumulate
-- error if model and reality both scale linearly with range count.
set yb_test_force_parallel = force;
set max_parallel_workers_per_gather = 4;

select * from queries order by qid;

update explain_query_options set with_analyze = false;

-- verify scan node types: first variant saves baseline; later variants assert symmetric diff is empty.
create temp table baseline_scan_nodes as
select coalesce(q.qid, x.qid) qid, x.nid, "Node Type",
       "Index Name", "Index Cond", "Storage Index Filter",
       "Storage Filter", "Filter"
from queries q full join check_roundtrip_estimates x on x.qid = q.qid;
select * from baseline_scan_nodes order by qid, nid;

update explain_query_options set with_analyze = true;

-- should not return any row; columns surface per-field counts on failure.
select qid, nid, "Node Type", "Index Name", scan_kind, is_colocated,
       "Estimated Table Roundtrips" est_t, "Estimated Index Roundtrips" est_i,
       "Storage Table Read Requests" act_t, "Storage Index Read Requests" act_i,
       "Estimated Roundtrips" est, "Actual Roundtrips" act,
       "Planned Loops" plan_loops, "Actual Loops" act_loops,
       "Estimated Total Roundtrips" est_total, "Actual Total Roundtrips" act_total,
       "Total Estimates", "Field Layout"
from check_roundtrip_estimates
where "Total Estimates" <> 'passed' or "Field Layout" <> 'passed'
order by qid, nid;

-- Block 1b: pin yb_parallel_range_size to the pre-bump 1MB default.  Block 1
-- runs at the current (~16MB) default where the swept ranges collapse to a
-- single parallel partition (degenerate parallelism); this block exercises
-- the smaller-range regime where each executor sweeps >= 1 partition, so the
-- per-loop roundtrip counters are non-zero and est/act are compared directly.
set yb_parallel_range_size = 1048576;

update explain_query_options set with_analyze = false;

(table baseline_scan_nodes
 except all
 select coalesce(q.qid, x.qid) qid, x.nid, "Node Type",
        "Index Name", "Index Cond", "Storage Index Filter",
        "Storage Filter", "Filter"
 from queries q full join check_roundtrip_estimates x on x.qid = q.qid)
union all
(select coalesce(q.qid, x.qid) qid, x.nid, "Node Type",
        "Index Name", "Index Cond", "Storage Index Filter",
        "Storage Filter", "Filter"
 from queries q full join check_roundtrip_estimates x on x.qid = q.qid
 except all
 table baseline_scan_nodes);

update explain_query_options set with_analyze = true;

-- should not return any row; columns surface per-field counts on failure.
select qid, nid, "Node Type", "Index Name", scan_kind, is_colocated,
       "Estimated Table Roundtrips" est_t, "Estimated Index Roundtrips" est_i,
       "Storage Table Read Requests" act_t, "Storage Index Read Requests" act_i,
       "Estimated Roundtrips" est, "Actual Roundtrips" act,
       "Planned Loops" plan_loops, "Actual Loops" act_loops,
       "Estimated Total Roundtrips" est_total, "Actual Total Roundtrips" act_total,
       "Total Estimates", "Field Layout"
from check_roundtrip_estimates
where "Total Estimates" <> 'passed' or "Field Layout" <> 'passed'
order by qid, nid;

-- Block 2: halve yb_parallel_range_size to roughly double planned partitions
-- (~5 -> ~10).  Keeps partition count comfortably >= planned loops while
-- avoiding the under-population that 1/8x produced for sparse IN-list probes.
set yb_parallel_range_size = 524288;

update explain_query_options set with_analyze = false;

(table baseline_scan_nodes
 except all
 select coalesce(q.qid, x.qid) qid, x.nid, "Node Type",
        "Index Name", "Index Cond", "Storage Index Filter",
        "Storage Filter", "Filter"
 from queries q full join check_roundtrip_estimates x on x.qid = q.qid)
union all
(select coalesce(q.qid, x.qid) qid, x.nid, "Node Type",
        "Index Name", "Index Cond", "Storage Index Filter",
        "Storage Filter", "Filter"
 from queries q full join check_roundtrip_estimates x on x.qid = q.qid
 except all
 table baseline_scan_nodes);

update explain_query_options set with_analyze = true;

-- should not return any row; columns surface per-field counts on failure.
select qid, nid, "Node Type", "Index Name", scan_kind, is_colocated,
       "Estimated Table Roundtrips" est_t, "Estimated Index Roundtrips" est_i,
       "Storage Table Read Requests" act_t, "Storage Index Read Requests" act_i,
       "Estimated Roundtrips" est, "Actual Roundtrips" act,
       "Planned Loops" plan_loops, "Actual Loops" act_loops,
       "Estimated Total Roundtrips" est_total, "Actual Total Roundtrips" act_total,
       "Total Estimates", "Field Layout"
from check_roundtrip_estimates
where "Total Estimates" <> 'passed' or "Field Layout" <> 'passed'
order by qid, nid;

-- Block 3: leader-off isolates parallel_leader_participation from range-size.
-- Reset range_size to baseline so any new diffs come from leader-off alone.
reset yb_parallel_range_size;
set parallel_leader_participation = off;

update explain_query_options set with_analyze = false;

(table baseline_scan_nodes
 except all
 select coalesce(q.qid, x.qid) qid, x.nid, "Node Type",
        "Index Name", "Index Cond", "Storage Index Filter",
        "Storage Filter", "Filter"
 from queries q full join check_roundtrip_estimates x on x.qid = q.qid)
union all
(select coalesce(q.qid, x.qid) qid, x.nid, "Node Type",
        "Index Name", "Index Cond", "Storage Index Filter",
        "Storage Filter", "Filter"
 from queries q full join check_roundtrip_estimates x on x.qid = q.qid
 except all
 table baseline_scan_nodes);

update explain_query_options set with_analyze = true;

-- should not return any row; columns surface per-field counts on failure.
select qid, nid, "Node Type", "Index Name", scan_kind, is_colocated,
       "Estimated Table Roundtrips" est_t, "Estimated Index Roundtrips" est_i,
       "Storage Table Read Requests" act_t, "Storage Index Read Requests" act_i,
       "Estimated Roundtrips" est, "Actual Roundtrips" act,
       "Planned Loops" plan_loops, "Actual Loops" act_loops,
       "Estimated Total Roundtrips" est_total, "Actual Total Roundtrips" act_total,
       "Total Estimates", "Field Layout"
from check_roundtrip_estimates
where "Total Estimates" <> 'passed' or "Field Layout" <> 'passed'
order by qid, nid;

reset parallel_leader_participation;

-- Block 4: the planner's own number of workers.  Unlike force,
-- yb_test_force_parallel = prefer keeps the computed number of workers,
-- which is limited to the executors that the parallel ranges of the scan can
-- keep busy: the ranges of the table for a sequential scan, and the ranges
-- that the index conditions cover for an index scan (#37392).  The IN-list
-- categories (3xxxx, 4xxxx) are left out: the number of ranges that their
-- elements fall in is an estimate that takes the elements as spread evenly.
set yb_test_force_parallel = prefer;

-- should not return any row: no parallel scan has fewer requests than
-- executors.  At the default range size the index conditions of these
-- queries cover one range, and so do the tables of the sn schema.
select qid, nid, "Node Type", "Index Name",
       "Planned Loops" plan_loops, "Actual Total Roundtrips" act_total
from check_roundtrip_estimates
where "Node Type" like 'Parallel%'
  and "Actual Total Roundtrips" < "Planned Loops"
  and qid / 10000 not in (3, 4)
order by qid, nid;

-- With smaller ranges the same queries get parallel scans.
set yb_parallel_range_size = 1048576;

-- should not return any row
select qid, nid, "Node Type", "Index Name",
       "Planned Loops" plan_loops, "Actual Total Roundtrips" act_total
from check_roundtrip_estimates
where "Node Type" like 'Parallel%'
  and "Actual Total Roundtrips" < "Planned Loops"
  and qid / 10000 not in (3, 4)
order by qid, nid;

select "Node Type" like '%Seq Scan' is_seq_scan, count(*) > 0 has_parallel_scans
from check_roundtrip_estimates
where "Node Type" like 'Parallel%'
  and qid / 10000 not in (3, 4)
group by 1 order by 1;

reset yb_parallel_range_size;
reset yb_test_force_parallel;

drop table baseline_scan_nodes;

-- Block 5: LIMIT over a Gather Merge or a Gather.  A worker's rows reach the
-- leader only when the worker has filled a quarter of its tuple queue or
-- finishes.  The queries below keep one row in a hundred, so a worker's narrow
-- rows fill far less than a quarter of the queue and take several parallel
-- ranges to find, and every request a worker makes before it stops comes
-- before the leader's first row.  The startup cost of the Gather Merge or
-- Gather has to pay for those requests (#36851).
-- A worker stops after LIMIT count + OFFSET rows under a plain LIMIT, with
-- ORDER BY (700xx, and 73020 with an OFFSET) and without (74020, a Gather),
-- and with an outer join below the Gather Merge (77020).
-- With WITH TIES (71020), under a Unique (72020) and below a join (75020) it
-- does not get the bound and reads all of its ranges.
-- Two queries have workers that do not all run to that point, so their
-- requests are not compared and their estimates are compared with another
-- query's.  Under the Gather of 74020 the leader has its rows when the first
-- worker finishes and stops the other one; 74020 is compared with 70020, the
-- same LIMIT under a Gather Merge.  76040 returns wide rows, which fill a
-- quarter of the queue before the LIMIT's 40 rows, and its workers go on
-- scanning after their first rows reach the leader; 76040 is compared with
-- 70040, the same LIMIT with narrow rows.
-- "Requests" compares the requests of a worker before the first row as the
-- startup cost of the Gather Merge or Gather prices them, at the scan's cost
-- per request and rounded up to whole requests, with the requests each worker
-- made.  The leader does not scan, so that the workers make all of the
-- requests.  How the workers share the ranges differs from run to run by a
-- request or two, so the comparison allows 15%.
create view check_gather_limit_estimates as
with recursive plans as (
    select
        q.qid,
        js.explain_line::jsonb #> '{0,Plan}' lim
    from
        queries q,
        explain_query_options opt,
        lateral explain_query_json(q.query, opt.with_analyze) js
),
chain as (
    select qid, 1 lvl, lim node from plans
    union all
    select qid, lvl + 1, node #> '{Plans,0}' from chain where node ? 'Plans'
),
nodes as (
    select
        p.qid, p.lim,
        (select string_agg(c.node->>'Node Type', ' / ' order by c.lvl)
         from chain c where c.qid = p.qid) shape,
        (select c.node from chain c
         where c.qid = p.qid and c.node->>'Node Type' like 'Gather%'
         order by c.lvl limit 1) gm,
        (select c.node from chain c
         where c.qid = p.qid and c.node ? 'Relation Name'
         order by c.lvl limit 1) scan
    from plans p
),
estimates as (
    select
        qid,
        shape,
        (lim->>'Total Cost')::numeric - (lim->>'Startup Cost')::numeric
            limit_run_cost,
        est.scan_requests est_scan_requests,
        -- The startup cost of a Gather Merge has the cost of setting up its
        -- merge as well, hence the cap.
        ceil(1 + least(1.0,
                       ((gm->>'Startup Cost')::numeric -
                        (scan->>'Startup Cost')::numeric -
                        current_setting('parallel_setup_cost')::numeric) /
                       ((scan->>'Total Cost')::numeric -
                        (scan->>'Startup Cost')::numeric)) *
                 (est.scan_requests - 1)) est_requests,
        -- EXPLAIN reports the requests of a parallel scan for each loop
        coalesce((scan->>'Storage Table Read Requests')::numeric, 0) +
        coalesce((scan->>'Storage Index Read Requests')::numeric, 0)
            act_requests
    from nodes,
         lateral (select coalesce((scan->>'Estimated Table Roundtrips')::numeric, 0) +
                         coalesce((scan->>'Estimated Index Roundtrips')::numeric, 0))
             est(scan_requests)
)
select
    qid, shape,
    est_scan_requests "Estimated Scan Requests",
    est_requests "Estimated Requests Before First Row",
    act_requests "Actual Requests",
    case when abs(est_requests - act_requests) <=
              greatest(1.0, 0.15 * act_requests) then 'passed'
         else 'failed' end "Requests",
    limit_run_cost > 0 "Limit Charged Run Cost"
from estimates;

delete from queries;
insert into queries (qid, query)
select 70000 + k,
       'select pk, a from ce.r where pk between 1 and 12345 and b % 100 = 0'
       || ' order by pk limit ' || k
from (values (10), (20), (40)) limits(k);
insert into queries (qid, query) values
    (71020, 'select pk, a from ce.r where pk between 1 and 12345 and b % 100 = 0'
            ' order by pk fetch first 20 rows with ties'),
    (72020, 'select distinct pk from ce.r where pk between 1 and 12345 and b % 100 = 0'
            ' order by pk limit 20'),
    (73020, 'select pk, a from ce.r where pk between 1 and 12345 and b % 100 = 0'
            ' order by pk limit 10 offset 10'),
    (74020, 'select pk, a from ce.r where pk between 1 and 12345 and b % 100 = 0'
            ' limit 20'),
    (75020, 'select r.pk, r.a from ce.r r, one_row_parallel_restricted() f'
            ' where r.pk between 1 and 12345 and r.b % 100 = 0'
            ' order by r.pk limit 20'),
    (76040, 'select pk, vv from ce.r where pk between 1 and 12345 and b % 100 = 0'
            ' order by pk limit 40'),
    (77020, 'select r.pk, r.a from ce.r r'
            ' left join generate_series(1, 1) g on true'
            ' where r.pk between 1 and 12345 and r.b % 100 = 0'
            ' order by r.pk limit 20');

-- A parallel restricted function in FROM cannot run in a worker, so the Gather
-- Merge of 75020 is below the join.
create function one_row_parallel_restricted() returns setof int
rows 1 parallel restricted language sql as
$$
select 1
$$;

select * from queries order by qid;

set yb_test_force_parallel = force;
set max_parallel_workers_per_gather = 2;
set parallel_leader_participation = off;
set yb_parallel_range_size = 524288;
-- The check takes parallel_setup_cost out of the startup cost of a Gather or
-- Gather Merge, and no other setup cost.
set yb_parallel_setup_cost_per_relation = 0;

update explain_query_options set with_analyze = true;

-- The plan's side: under a plain LIMIT each worker is priced to make more
-- requests before the first row as LIMIT count + OFFSET grows; with WITH
-- TIES, under a Unique or below a join each worker is priced to make all of
-- its requests before the first row.  The Limit charges run cost in every
-- case, for passing its rows from the workers to the leader.
select qid, shape, "Estimated Scan Requests",
       "Estimated Requests Before First Row", "Limit Charged Run Cost"
from check_gather_limit_estimates
order by qid;

-- should not return any row.
select qid, shape, "Estimated Scan Requests",
       "Estimated Requests Before First Row", "Actual Requests", "Requests"
from check_gather_limit_estimates
where "Requests" <> 'passed' and qid not in (74020, 76040)
order by qid;

-- should not return any row: the workers of 74020 are priced to make as many
-- requests before the first row as those of 70020, and the workers of 76040
-- fewer than those of 70040.
select q.qid, q."Estimated Requests Before First Row" requests,
       r.qid compared_with, r."Estimated Requests Before First Row" its_requests
from check_gather_limit_estimates q, check_gather_limit_estimates r
where ((q.qid, r.qid) = (74020, 70020)
       and q."Estimated Requests Before First Row" <>
           r."Estimated Requests Before First Row")
   or ((q.qid, r.qid) = (76040, 70040)
       and q."Estimated Requests Before First Row" >=
           r."Estimated Requests Before First Row");

-- The plan's side with the leader scanning as well, which is the default.
-- The leader then makes some of the requests, so the requests are not
-- compared.  A Gather Merge still needs a row from every worker before its
-- first row.  The Gather of 74020 has the leader's own rows after the leader's
-- first response, so it is priced at one request.
set parallel_leader_participation = on;

select qid, shape, "Estimated Scan Requests",
       "Estimated Requests Before First Row", "Limit Charged Run Cost"
from check_gather_limit_estimates
order by qid;

set parallel_leader_participation = off;

-- The Gather of a UNION is below the node that removes the duplicates, so its
-- workers do not get the LIMIT's bound and read all of their rows before the
-- first row.  The startup cost of the Gather is therefore the same with
-- LIMIT 20 and with LIMIT 40: should return one row, with one startup cost.
-- The UNION's first column is cast to xid, a type that can be hashed but not
-- sorted, so that the plan removes the duplicates with a HashAggregate and
-- has no Sort above the Gather.
with recursive chain as (
    select
        l.k, 1 lvl,
        js.explain_line::jsonb #> '{0,Plan}' node
    from
        (values (20), (40)) l(k),
        lateral explain_query_json(
            'select pk::text::xid, a from ce.r where pk between 1 and 12345 and b % 100 = 0'
            ' union'
            ' select pk::text::xid, a from ce.r where pk between 1 and 12345 and b % 100 = 1'
            ' limit ' || l.k, false) js
    union all
    select k, lvl + 1, node #> '{Plans,0}' from chain where node ? 'Plans'
),
plans as (
    select
        k,
        string_agg(node->>'Node Type', ' / ' order by lvl) shape,
        max((node->>'Startup Cost')::numeric)
            filter (where node->>'Node Type' = 'Gather') gather_startup_cost
    from chain
    group by k
)
select shape, count(distinct gather_startup_cost) "Gather Startup Costs"
from plans
group by shape;

reset yb_test_force_parallel;
reset max_parallel_workers_per_gather;
reset parallel_leader_participation;
reset yb_parallel_range_size;
reset yb_parallel_setup_cost_per_relation;
drop view check_gather_limit_estimates;
drop function one_row_parallel_restricted;
