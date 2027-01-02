-- Test planner's roundtrip estimates
-- DEPENDENCY: yb.orig.roundtrip_estimate_setup
\c roundtrip_test

delete from queries;

-- QID categories:
--   1xxxx: contiguous key ranges
--   2xxxx: Seq Scan + wide key range + storage/local filters
--   3xxxx: sparse IN-list key probes
--   4xxxx: clustered IN-list key probes
--   5xxxx: seeknext-style contiguous index ranges
--   6xxxx: narrow ybctid-projecting PK Index Scan width probes
--   7xxxx: serial-only cardinality-estimate consistency cases
--   8xxxx: distinct index scans (groups per page): 801xx/802xx forward and
--          backward Distinct Index Only Scans over the seeknext-style
--          columns, 803xx/804xx Distinct Index Scans on a composite primary
--          key's prefix, 805xx-808xx scans without DISTINCT; +1000 for the
--          colocated tables.  Scan kind 6 in 1xxxx and 4 in 3xxxx/4xxxx are
--          Distinct Index Only Scans on ce.r(a), kinds 8 and 6 the same scans
--          backward, and kinds 7 and 5 the forward scans without DISTINCT.
--   9xxxx: filters on dependent columns under dependency statistics (PK
--          Index Scan, non-PK Index Scan, Index Only Scan); +1000 for the
--          colocated table.

-- generate colocation x scan kind x index cond range combinations
insert into queries (qid, query)
with relations(rel, qidrel) as (
    values ('ce.r',  0),
           ('ce.rC', 1000)
),
ranges(qidbase, predicate) as (
    values (100, '##COL## = 1'),
           (200, '##COL## between 1 and 100'),
           (300, '##COL## between 1 and 5000'),
           (400, '##COL## between 1 and 12345')
),
scans(qidoff, target, predicol) as (
    values (1, '*',  'pk'),  -- Index Scan using PK index
           (2, 'v',  'b'),   -- Index Scan using non-PK index
           (3, 'b',  'b'),   -- Index Only Scan on non-PK index
           -- request ybctid.  returning ybctid from IOS unsupported.
           (4, 'ybctid, *',  'pk'),  -- Index Scan using PK index
           (5, 'ybctid, v',  'b'),   -- Index Scan using non-PK index
           (6, 'distinct a', 'a'),   -- Distinct Index Only Scan on non-PK index
           (7, 'a', 'a'),            -- the same scan without DISTINCT
           (8, 'distinct a', 'a')    -- scan 6 backward
)
select
    10000 + r.qidrel + rng.qidbase + s.qidoff as qid,
    'select ' || s.target || ' from ' || r.rel || ' where ' ||
    replace(rng.predicate, '##COL##', s.predicol) ||
    case when s.qidoff = 8 then ' order by a desc' else '' end as query
from relations r, ranges rng, scans s
-- an equality makes the ORDER BY redundant, so scan 8 would repeat scan 6
where not (s.qidoff = 8 and rng.qidbase = 100);

-- Distinct Index Only Scans over bl, forward and backward: two groups of about
-- 6000 rows, and the forward scans without DISTINCT.  Column c is unique and is
-- not listed: a forward one-row-per-group distinct scan ties with the plain
-- scan and then loses by the cost of the Unique that a distinct plan adds, and
-- a backward one costs more.
insert into queries values
    (10902, $$select distinct bl from ce.r$$),
    (10903, $$select bl from ce.r$$),
    (10904, $$select distinct bl from ce.r order by bl desc$$),
    (11902, $$select distinct bl from ce.rC$$),
    (11903, $$select bl from ce.rC$$),
    (11904, $$select distinct bl from ce.rC order by bl desc$$);

-- generate colocation x scan kind x filter combination queries:
-- (index cond, +storage [index] filter, +storage table filter, +local filter)
insert into queries (qid, query)
with relations(rel, qidrel) as (
    values ('ce.r',  0),
           ('ce.rC', 1000)
),
filter_combos(qidbase, qidoff, target, predicol, extra) as (
    -- Seq Scan
    values (000, 1, '*', null, null),
           (000, 2, 'ybctid, *', null, null),
    -- PK Index Scan: + storage filter, + local filter
           (100, 1, '*', 'pk', 'pk % 100 <= 33'),
           (100, 2, '*', 'pk', 'pk % 100 <= 33 and non_pushable(pk) <= 5000'),
    -- non-PK Index Scan: + storage index filter, + storage table filter,
    --                    + local filter
           (200, 1, 'v', 'b',  'b % 100 <= 33'),
           (200, 2, 'v', 'b',  'b % 100 <= 33 and e % 100 <= 33'),
           (200, 3, 'v', 'b',  'b % 100 <= 33 and e % 100 <= 33 and non_pushable(e) <= 5000'),
    -- Index Only Scan: + storage filter, + local filter
           (300, 1, 'b', 'b',  'b % 100 <= 33'),
           (300, 2, 'b', 'b',  'b % 100 <= 33 and non_pushable(b) <= 5000')
)
select
    20000 + r.qidrel + fc.qidbase + fc.qidoff as qid,
    'select ' || fc.target || ' from ' || r.rel
    || case when fc.predicol is null then '' else
        ' where ' || fc.predicol || ' between 1 and 5000'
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
           (2, 'v', 'b',
            '1, 100, 1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 9000, 10000, 11000, 12000, 12345'),
           (3, 'b', 'b',
            '1, 100, 1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 9000, 10000, 11000, 12000, 12345'),
           (4, 'distinct a', 'a',
            '1, 100, 1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 9000, 10000, 11000, 12000, 12345'),
           (5, 'a', 'a',
            '1, 100, 1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 9000, 10000, 11000, 12000, 12345'),
           (6, 'distinct a', 'a',    -- scan 4 backward
            '1, 100, 1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000, 9000, 10000, 11000, 12000, 12345')
)
select
    30000 + r.qidrel + il.qidoff as qid,
    'select ' || il.target || ' from ' || r.rel
    || ' where ' || il.predicol || ' in (' || il.items || ')'
    || case when il.qidoff = 6 then ' order by a desc' else '' end as query
from relations r, in_list il;

-- IN-list queries with tightly clustered first-key matches (single scan page).
insert into queries (qid, query)
with relations(rel, qidrel) as (
    values ('ce.r',  0),
           ('ce.rC', 1000)
),
in_list(qidoff, target, predicol, items) as (
    values (1, '*', 'pk', '1, 2, 3, 4, 5, 6, 7, 8'),
           (2, 'v', 'b',  '1, 2, 3, 4, 5, 6, 7, 8'),
           (3, 'b', 'b', '1, 2, 3, 4, 5, 6, 7, 8'),
           (4, 'distinct a', 'a', '1, 2, 3, 4, 5, 6, 7, 8'),
           (5, 'a', 'a', '1, 2, 3, 4, 5, 6, 7, 8'),
           (6, 'distinct a', 'a', '1, 2, 3, 4, 5, 6, 7, 8')  -- scan 4 backward
)
select
    40000 + r.qidrel + il.qidoff as qid,
    'select ' || il.target || ' from ' || r.rel
    || ' where ' || il.predicol || ' in (' || il.items || ')'
    || case when il.qidoff = 6 then ' order by a desc' else '' end as query
from relations r, in_list il;

-- queries from yb.orig.cardinality_estimate_consistency (single index scan only).
insert into queries values
    (60001, $$select ybctid, a from ce.r where pk <= 1000$$),
    (61001, $$select ybctid, a from ce.rC where pk <= 1000$$),
    (70001, $$select pk from ce.r where pk <= 500$$),
    (70002, $$select pk from ce.r where pk <= 500 and pk % 100 <= 33$$),
    (70003, $$select pk from ce.r where pk <= 500 and pk % 100 <= 33 and non_pushable(pk) <= 500$$),
    (70004, $$select pk from ce.r where b <= 500$$),
    (70005, $$select pk from ce.r where b <= 500 and b % 100 <= 33$$),
    (70006, $$select pk from ce.r where b <= 500 and b % 100 <= 33 and non_pushable(b) <= 500$$),
    (70007, $$select b from ce.r where b <= 500$$),
    (70008, $$select b from ce.r where b <= 500 and b % 100 <= 33$$),
    (70009, $$select b from ce.r where b <= 500 and b % 100 <= 33 and non_pushable(b) <= 500$$);

-- queries from yb.orig.seeknext_estimate (colocation x index/IOS x fwd/back).
insert into queries (qid, query)
with colocations(colo, qidcolo) as (
    values ('',  0),
           ('C', 5000)
),
columns(col_id, col) as (
    values (1, 'pk'), (2, 'f1'), (3, 'f2'), (4, 'f3'), (5, 'f4'), (6, 'f5'),
           (7, 'f10'), (8, 'f100'), (9, 'f1000'), (10, 'dv1'),
           (11, 'skw1'), (12, 'skw2'), (13, 'skw3')
),
scans(qidbase, is_only_scan, is_backward) as (
    values (1000, false, false), -- index scan
           (2000, true,  false), -- index only scan
           (3000, false, true),  -- backward index scan
           (4000, true,  true)   -- backward index only scan
)
select
    50000 + s.qidbase + c_colo.qidcolo
        + row_number() over (partition by c_colo.colo, s.qidbase order by c.col_id) as qid,
    'select ' ||
    case when s.is_only_scan then c.col else 'v, ' || c.col end ||
    ' from sn.r' || c_colo.colo ||
    ' where ' || c.col ||
    case when s.is_backward
         then ' <= 1 order by ' || c.col || ' desc'
         else ' = 1'
    end as query
from colocations c_colo,
     scans s,
     columns c
where not (s.is_only_scan and c.col = 'pk');

-- distinct index scans over the seeknext-style columns: forward f3 skips with
-- nexts (group size at the seek-forward threshold), backward f3 and the rest
-- with a seek per group; dv1 is a single group.  f1's one-row groups are left
-- out: the forward distinct scan ties with the plain scan, and the backward
-- one costs more.  Without a hint, the plans of backward f3 and of f4 in both
-- directions change with the fetch limit, while the fetch-limit variants below
-- require them to stay fixed.  The hint on 80103, 80202, 80203 and their
-- colocated twins makes DocDB's seeks, nexts and prevs free for the planner.
-- The distinct scan, which returns fewer rows, then costs less under every
-- fetch limit.
-- 805xx/806xx are the scans of all five columns without DISTINCT.
insert into queries (qid, query)
with colocations(colo, qidcolo) as (
    values ('',  0),
           ('C', 1000)
),
columns(col_id, col) as (
    values (2, 'f3'), (3, 'f4'), (4, 'f10'), (5, 'f100'), (6, 'dv1')
),
scans(qidbase, is_backward, is_distinct) as (
    values (100, false, true),  -- distinct index only scan
           (200, true,  true),  -- backward distinct index only scan
           (500, false, false), -- index only scan
           (600, true,  false)  -- backward index only scan
)
select
    80000 + c_colo.qidcolo + s.qidbase + c.col_id as qid,
    case when s.is_distinct and (c.col = 'f4' or (c.col = 'f3' and s.is_backward))
        then '/*+Set(cpu_operator_cost 0)*/ ' else '' end ||
    'select ' || case when s.is_distinct then 'distinct ' else '' end || c.col ||
    ' from sn.r' || c_colo.colo ||
    case when s.is_backward then ' order by ' || c.col || ' desc' else '' end as query
from colocations c_colo,
     scans s,
     columns c;

-- distinct scans on the composite primary key's prefix read the base table
-- itself (Distinct Index Scan rather than Distinct Index Only Scan).
insert into queries values
    (80301, $$select distinct g from sn.rp$$),
    (80302, $$select distinct g from sn.rp where g <= 100$$),
    (80303, $$select distinct g from sn.rp where g in (1, 100, 1000)$$),
    (80401, $$select distinct g from sn.rp order by g desc$$),
    (80402, $$select distinct g from sn.rp where g <= 100 order by g desc$$),
    (80403, $$select distinct g from sn.rp where g in (1, 100, 1000) order by g desc$$),
    (81301, $$select distinct g from sn.rpC$$),
    (81302, $$select distinct g from sn.rpC where g <= 100$$),
    (81303, $$select distinct g from sn.rpC where g in (1, 100, 1000)$$),
    (81401, $$select distinct g from sn.rpC order by g desc$$),
    (81402, $$select distinct g from sn.rpC where g <= 100 order by g desc$$),
    (81403, $$select distinct g from sn.rpC where g in (1, 100, 1000) order by g desc$$);

-- 803xx, 80401 and their colocated twins without DISTINCT: plain Index Scans
-- on the primary key.
-- The unbounded ones keep the index's order, since without it they would be
-- Seq Scans.
insert into queries values
    (80701, $$select g from sn.rp order by g$$),
    (80702, $$select g from sn.rp where g <= 100$$),
    (80703, $$select g from sn.rp where g in (1, 100, 1000)$$),
    (80801, $$select g from sn.rp order by g desc$$),
    (81701, $$select g from sn.rpC order by g$$),
    (81702, $$select g from sn.rpC where g <= 100$$),
    (81703, $$select g from sn.rpC where g in (1, 100, 1000)$$),
    (81801, $$select g from sn.rpC order by g desc$$);

-- filters on dependent columns: k = 5 implies s = 0, and the dependency
-- statistics on (k, s) give the scans the rows of the condition on k alone.
-- The ordered ones are Index Scans on the primary key.
insert into queries values
    (90001, $$select * from ce.rd where k = 5 and s = 0 order by pk$$),
    (90002, $$select v from ce.rd where k = 5 and s = 0$$),
    (90003, $$select k from ce.rd where k = 5 and s = 0$$),
    (91001, $$select * from ce.rdC where k = 5 and s = 0 order by pk$$),
    (91002, $$select v from ce.rdC where k = 5 and s = 0$$),
    (91003, $$select k from ce.rdC where k = 5 and s = 0$$);

set enable_seqscan = off;
set enable_bitmapscan = off;
set yb_enable_bitmapscan = off;
set enable_sort = off;
set max_parallel_workers_per_gather = 0;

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

-- Fetch limit variant: row-count pagination
set yb_fetch_size_limit = 0;
set yb_fetch_row_limit = 128;

update explain_query_options set with_analyze = false;

-- re-derive the plans into a table first: the EXCEPT ALL over the view
-- itself is planned as a hash set op sized from the CTE estimates.
create temp table current_scan_nodes as
select coalesce(q.qid, x.qid) qid, x.nid, "Node Type",
       "Index Name", "Index Cond", "Storage Index Filter",
       "Storage Filter", "Filter"
from queries q full join check_roundtrip_estimates x on x.qid = q.qid;
(table baseline_scan_nodes except all table current_scan_nodes)
union all
(table current_scan_nodes except all table baseline_scan_nodes);
drop table current_scan_nodes;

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

-- Fetch limit variant: byte-size pagination
set yb_fetch_size_limit = '8kB';
set yb_fetch_row_limit = 0;

update explain_query_options set with_analyze = false;

-- re-derive the plans into a table first: the EXCEPT ALL over the view
-- itself is planned as a hash set op sized from the CTE estimates.
create temp table current_scan_nodes as
select coalesce(q.qid, x.qid) qid, x.nid, "Node Type",
       "Index Name", "Index Cond", "Storage Index Filter",
       "Storage Filter", "Filter"
from queries q full join check_roundtrip_estimates x on x.qid = q.qid;
(table baseline_scan_nodes except all table current_scan_nodes)
union all
(table current_scan_nodes except all table baseline_scan_nodes);
drop table current_scan_nodes;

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

-- Fetch limit variant: unlimited
set yb_fetch_size_limit = 0;
set yb_fetch_row_limit = 0;

update explain_query_options set with_analyze = false;

-- re-derive the plans into a table first: the EXCEPT ALL over the view
-- itself is planned as a hash set op sized from the CTE estimates.
create temp table current_scan_nodes as
select coalesce(q.qid, x.qid) qid, x.nid, "Node Type",
       "Index Name", "Index Cond", "Storage Index Filter",
       "Storage Filter", "Filter"
from queries q full join check_roundtrip_estimates x on x.qid = q.qid;
(table baseline_scan_nodes except all table current_scan_nodes)
union all
(table current_scan_nodes except all table baseline_scan_nodes);
drop table current_scan_nodes;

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

drop table baseline_scan_nodes;
