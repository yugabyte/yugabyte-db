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

-- Block 1 (baseline): force parallel paths to surface estimation errors.
-- Range-size-vs-loops policy: if a block's range count creates per-executor
-- unevenness (e.g. only 2 ranges across 4+1 loops) so the integer-rounded
-- per-loop estimate flips on rounding alone, adjust range_size for that
-- block.  Do NOT use this rule to hide legitimate model mismatches such as
-- "way too many empty ranges": empty ranges per se shouldn't accumulate
-- error if model and reality both scale linearly with range count.
set yb_test_force_parallel = force;
set max_parallel_workers_per_gather = 4;
-- The queries of every category but the Seq Scans (2x00x) are meant to be
-- scans by index, and those with an ORDER BY to read the index in that
-- order.  At the default yb_parallel_range_size the planner estimates one
-- parallel range for the rows that their index conditions select, and does
-- not divide the cost of scanning one range among the workers.  Without the
-- two settings below, the planner takes a Parallel Seq Scan, or a forward
-- scan and a Sort, for them.
set enable_seqscan = off;
set enable_sort = off;

select * from queries order by qid;

update explain_query_options set with_analyze = false;

-- verify scan node types: first variant saves baseline; later variants assert symmetric diff is empty.
create temp table baseline_scan_nodes as
select coalesce(q.qid, x.qid) qid, x.nid, "Node Type",
       "Index Name", "Index Cond", "Storage Index Filter",
       "Storage Filter", "Filter"
from queries q full join check_roundtrip_estimates x on x.qid = q.qid;
select * from baseline_scan_nodes order by qid, nid;

set yb_parallel_fetch_row_limit TO 0;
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

-- Block 4: the parallel fetch limits at their defaults.  Blocks 1 to 3 lift
-- the row limit, so that every parallel range is answered in one response and
-- their checks compare the numbers of ranges.  Under a row limit a range is
-- answered in one response for each yb_parallel_fetch_row_limit rows that it
-- returns, and a non-colocated Index Scan fetches the table rows of each index
-- response as one batch (#39145).  At the default yb_parallel_range_size a
-- scan has one or two ranges.
reset yb_parallel_fetch_row_limit;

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

-- Block 4b: 1MB ranges, with which every executor scans at least one range,
-- as in block 1b.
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

-- Block 4c: a row limit of 128, with which every range of the 1MB ranges
-- takes several responses.
set yb_parallel_fetch_row_limit = 128;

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

reset yb_parallel_range_size;
reset yb_parallel_fetch_row_limit;

drop table baseline_scan_nodes;

-- Block 5: a size limit.  yb_parallel_fetch_size_limit ends a response before
-- the row that would take it over the limit, as the RPC response size cap
-- does without a limit.  The row limit is lifted, so that only the size limit
-- ends a response.  A response of 64kB has about 48 rows of these tables.
-- The queries do not select c, a char(10) column that holds three
-- characters.  The estimated width of c counts the padding, which YB does
-- not store or send, and at 64kB those bytes change the number of rows in a
-- response.
delete from queries;

-- QID categories:
--   1xxxx: Parallel Seq Scan, + storage filter on a column that follows the
--          scan order (d), + storage filter on a column that does not (e)
--   2xxxx: Parallel Index Only Scan, + storage filter
--   3xxxx: Parallel Index Scan using PK index, + storage filter
--   4xxxx: Parallel Index Scan using non-PK index, + storage index filter
--          and storage table filter
insert into queries (qid, query)
with relations(rel, qidrel) as (
    values ('ce.r',  0),
           ('ce.rC', 1000)
),
scans(qid, target, predicate) as (
    values (10001, 'v, vv', null),
           (10002, 'v, vv', 'd between 1 and 11000'),
           (10003, 'v, vv', 'e <= 600'),
           (20001, 'b, vv', 'b between 1 and 10000'),
           (20002, 'b, vv', 'b between 1 and 10000 and b % 100 <= 33'),
           (30001, 'pk, v, vv', 'pk between 1 and 10000'),
           (30002, 'pk, v, vv', 'pk between 1 and 10000 and pk % 100 <= 33'),
           (40001, 'b, v', 'b between 1 and 3000'),
           (40002, 'vv', 'b between 1 and 10000 and b % 100 <= 33 and e % 100 <= 33')
)
select
    s.qid + r.qidrel as qid,
    'select ' || s.target || ' from ' || r.rel
    || coalesce(' where ' || s.predicate, '') as query
from relations r, scans s;

set yb_parallel_fetch_row_limit = 0;
set yb_parallel_fetch_size_limit = '64kB';

select * from queries order by qid;

update explain_query_options set with_analyze = false;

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

-- Block 5b: 4MB ranges, about one range for each executor.
set yb_parallel_range_size = 4194304;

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

-- Block 5c: a row limit of 128 at 1MB ranges, without a size limit.  A range
-- has the rows of several responses, so the requests of a Parallel Seq Scan
-- depend on which ranges have its result rows: the rows of 10002 fill most
-- of the ranges and leave the others without rows, and the rows of 10003 are
-- spread over every range.
reset yb_parallel_fetch_size_limit;
set yb_parallel_fetch_row_limit = 128;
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

reset yb_parallel_range_size;
reset yb_parallel_fetch_row_limit;
reset yb_parallel_fetch_size_limit;
reset enable_seqscan;
reset enable_sort;

drop table baseline_scan_nodes;

-- Block 6: LIMIT over a Gather Merge or a Gather.  A worker's rows reach the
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

-- Block 5: an index condition that selects about half of a secondary index.
-- A scan is estimated to request the parallel ranges that hold the rows of
-- its index condition.  The index conditions of blocks 1b and 2 select most
-- of the index, and the rounding of the requests of five loops covers the
-- ranges that they leave out.
--   80001, 81001: Index Scan (ce.r, the colocated ce.rC)
--   80002, 81002: Index Only Scan
delete from queries;
insert into queries (qid, query) values
    (80001, 'select ybctid, vv from ce.r where b between 5001 and 10000'),
    (80002, 'select b, vv from ce.r where b between 5001 and 10000'),
    (81001, 'select ybctid, vv from ce.rC where b between 5001 and 10000'),
    (81002, 'select b, vv from ce.rC where b between 5001 and 10000');

select * from queries order by qid;

set yb_test_force_parallel = force;
set max_parallel_workers_per_gather = 2;
set yb_parallel_range_size = 1048576;
-- The planner estimates one request for each parallel range.  At the default
-- yb_parallel_fetch_row_limit a range of more than 1024 rows takes more.
set yb_parallel_fetch_row_limit to 0;
-- Without this setting the planner takes a Parallel Seq Scan for 80001.
set enable_seqscan = off;

update explain_query_options set with_analyze = false;

select qid, nid, "Node Type", "Index Name"
from check_roundtrip_estimates
order by qid, nid;

update explain_query_options set with_analyze = true;

-- should return only the row of 81001: its Index Scan makes a request for
-- every parallel range of rc_b_idx, also for the ranges that hold no row of
-- its index condition.  The other three scans request only the ranges that
-- hold such rows.
-- TODO(#41843): expect no row once a Parallel Index Scan by a secondary index
-- of a colocated table requests only the parallel ranges that hold rows of
-- its index condition.
select qid, nid, "Node Type", "Index Name", scan_kind, is_colocated,
       "Estimated Table Roundtrips" est_t, "Estimated Index Roundtrips" est_i,
       "Storage Table Read Requests" act_t,
       "Storage Index Read Requests" act_i,
       "Estimated Roundtrips" est, "Actual Roundtrips" act,
       "Planned Loops" plan_loops, "Actual Loops" act_loops,
       "Estimated Total Roundtrips" est_total,
       "Actual Total Roundtrips" act_total,
       "Total Estimates", "Field Layout"
from check_roundtrip_estimates
where "Total Estimates" <> 'passed' or "Field Layout" <> 'passed'
order by qid, nid;

reset enable_seqscan;

-- Block 6: Parallel Append.  The executors spread over the children, so a
-- child can run in fewer loops than the Gather has executors.  The requests
-- of all the loops of a child together do not depend on which executors run
-- it, and "Total Estimates" compares those.
--   82001: Index Scan by the primary key and Seq Scan (ce.r)
--   82002: Index Scan by the primary key, Index Only Scan and a Function
--          Scan, which is not partial and is run by one executor (ce.rC)
delete from queries;
insert into queries (qid, query) values
    (82001, 'select pk, vv from ce.r where pk between 1 and 5000'
            ' union all'
            ' select pk, vv from ce.r where b between 5001 and 10000'),
    (82002, 'select pk, vv from ce.rC where pk between 1 and 5000'
            ' union all'
            ' select b, vv from ce.rC where b between 5001 and 10000'
            ' union all'
            ' select 1, ''x'' from generate_series(1, 10)');

select * from queries order by qid;

update explain_query_options set with_analyze = false;

-- Every scan is a child of the Parallel Append.
with recursive chain as (
    select
        q.qid, 1 lvl,
        js.explain_line::jsonb #> '{0,Plan}' node
    from
        queries q,
        lateral explain_query_json(q.query, false) js
    union all
    select qid, lvl + 1, node #> '{Plans,0}' from chain where node ? 'Plans'
)
select qid,
       string_agg(case when (node->>'Parallel Aware')::boolean
                       then 'Parallel ' else '' end || (node->>'Node Type'),
                  ' / ' order by lvl) shape,
       (select count(*) from check_roundtrip_estimates x
        where x.qid = chain.qid) scans
from chain
where lvl <= 2
group by qid
order by qid;

select qid, nid, "Node Type", "Index Name"
from check_roundtrip_estimates
order by qid, nid;

update explain_query_options set with_analyze = true;

-- should not return any row.
select qid, nid, "Node Type", "Index Name", scan_kind, is_colocated,
       "Estimated Total Roundtrips" est_total,
       "Actual Total Roundtrips" act_total,
       "Total Estimates", "Field Layout"
from check_roundtrip_estimates
where "Total Estimates" <> 'passed' or "Field Layout" <> 'passed'
order by qid, nid;

-- Block 7: a batched nested loop whose join is the input of a Gather.  The
-- outer scan is divided among the executors and the inner scan is not: an
-- executor runs the inner scan once for each batch of its outer rows.
-- check_gather_bnl_estimates compares the two factors of the inner scan's
-- requests:
--   "Batch Requests": the requests of one batch.  EXPLAIN prints the estimate
--     and the average of the loops as whole numbers, so the comparison allows
--     one request.
--   "Batches": the batches of all the executors together.  The plan has the
--     outer scan's rows for one worker, and the Gather's rows divided by the
--     join's rows is the factor between the rows of one worker and the rows
--     of all the executors.  The estimate is the outer scan's rows times that
--     factor, divided by yb_bnl_batch_size.  The last batch of an executor is
--     not full, so the comparison allows one batch for each executor.
-- The batches are not compared for each executor: the leader and the workers
-- do not take equal shares of the outer rows, and their shares differ from
-- run to run.
--   83001, 84001: inner scan by the primary key (ce.r, the colocated ce.rC)
--   83002, 84002: inner scan by the unique secondary index on b
--   83003, 84003: inner scan by the secondary index on a, 10 rows for each
--                 outer row
create view check_gather_bnl_estimates as
with joins as (
    select
        q.qid,
        g.gather,
        jsonb_path_query_first(
            g.gather,
            'strict $.** ? (@."Node Type" == "YB Batched Nested Loop")') bnl
    from
        queries q,
        explain_query_options opt,
        lateral explain_query_json(q.query, opt.with_analyze) js,
        lateral (select jsonb_path_query_first(
                            js.explain_line::jsonb,
                            'strict $.** ? (@."Node Type" == "Gather")')
            ) g(gather)
),
counts as (
    select
        qid,
        inner_scan->>'Node Type' node_type,
        inner_scan->>'Index Name' index_name,
        coalesce((inner_scan->>'Estimated Table Roundtrips')::float8, 0) +
        coalesce((inner_scan->>'Estimated Index Roundtrips')::float8, 0)
            est_batch_requests,
        coalesce((inner_scan->>'Storage Table Read Requests')::float8, 0) +
        coalesce((inner_scan->>'Storage Index Read Requests')::float8, 0)
            act_batch_requests,
        (bnl #>> '{Plans,0,Plan Rows}')::float8 *
        (gather->>'Plan Rows')::float8 / (bnl->>'Plan Rows')::float8 /
        current_setting('yb_bnl_batch_size')::float8 est_batches,
        (inner_scan->>'Actual Loops')::float8 act_batches,
        (gather->>'Workers Launched')::float8 +
        case when current_setting('parallel_leader_participation') = 'on'
             then 1 else 0 end executors
    from
        joins,
        lateral (select bnl #> '{Plans,1}') i(inner_scan)
)
select
    qid,
    node_type "Node Type",
    index_name "Index Name",
    est_batch_requests "Estimated Batch Requests",
    act_batch_requests "Actual Batch Requests",
    est_batches "Estimated Batches",
    act_batches "Actual Batches",
    case when abs(est_batch_requests - act_batch_requests) >
              0.05 * act_batch_requests
              and abs(est_batch_requests - act_batch_requests) > 1.0
         then 'failed' else 'passed' end "Batch Requests",
    case when abs(est_batches - act_batches) > 0.05 * act_batches
              and abs(est_batches - act_batches) > executors
         then 'failed' else 'passed' end "Batches"
from counts;

delete from queries;
insert into queries (qid, query)
with relations(rel, qidrel) as (
    values ('ce.r',  0),
           ('ce.rC', 1000)
),
joins(qidoff, query) as (
    values (1, 'select a.pk, b.vv from @R@ a join @R@ b on b.pk = a.b'
               ' where a.pk between 1 and 10000'),
           (2, 'select a.pk, b.d from @R@ a join @R@ b on b.b = a.pk'
               ' where a.pk between 1 and 10000'),
           (3, 'select a.pk, b.d from @R@ a join @R@ b on b.a = a.pk'
               ' where a.pk between 1 and 1200')
)
select
    83000 + r.qidrel + j.qidoff as qid,
    '/*+ Leading((a b)) YbBatchedNL(a b) IndexScan(b) */ ' ||
    replace(j.query, '@R@', r.rel) as query
from relations r, joins j;

select * from queries order by qid;

-- With batches of 64 outer rows the batches outnumber the executors, and
-- the inner rows of a batch fit in one response.
set yb_bnl_batch_size = 64;

update explain_query_options set with_analyze = false;

select qid, "Node Type", "Index Name"
from check_gather_bnl_estimates
order by qid;

update explain_query_options set with_analyze = true;

-- should not return any row.
select qid, "Node Type", "Index Name",
       "Estimated Batch Requests", "Actual Batch Requests",
       "Batch Requests", "Batches"
from check_gather_bnl_estimates
where "Batch Requests" <> 'passed' or "Batches" <> 'passed'
order by qid;

-- With batches of 256 outer rows the inner rows of a batch of 83003 and
-- 84003 take three responses of yb_fetch_row_limit rows.
set yb_bnl_batch_size = 256;

-- should return only the rows of 83003 and 84003: the inner scan of 84003
-- makes one request for each batch where three are estimated, and the inner
-- scan of 83003 two (index and table) where six are.  The inner scan is not
-- parallel, and it fetches under yb_parallel_fetch_row_limit, which is 0
-- here, and not under yb_fetch_row_limit.
-- TODO(#34903): expect no row once a scan that is not parallel fetches under
-- yb_fetch_row_limit and yb_fetch_size_limit in a plan with a parallel scan.
select qid, "Node Type", "Index Name",
       "Estimated Batch Requests", "Actual Batch Requests",
       "Batch Requests", "Batches"
from check_gather_bnl_estimates
where "Batch Requests" <> 'passed' or "Batches" <> 'passed'
order by qid;

-- should return only the inner scans of 83003 and 84003:
-- check_roundtrip_estimates compares the same estimates with the requests of
-- an average loop of each scan.
-- TODO(#34903): expect no row, for the reason of the listing before this
-- one.
select qid, nid, "Node Type", "Index Name", "Total Estimates", "Field Layout"
from check_roundtrip_estimates
where "Total Estimates" <> 'passed' or "Field Layout" <> 'passed'
order by qid, nid;

reset yb_bnl_batch_size;
reset yb_test_force_parallel;
reset max_parallel_workers_per_gather;
reset yb_parallel_range_size;
reset yb_parallel_fetch_row_limit;
drop view check_gather_bnl_estimates;
