-- Compare the planner's cost ranking of the scans that can answer a
-- single-table query with the ranking by the rows that each scan read.
--
-- DEPENDENCY: yb.orig.bnl_cost_parity_setup
\c bnl_cost_parity_test
set client_min_messages to 'warning';

-- Each query is planned and run once with each of its scans, pinned by a
-- hint:
--   Seq   Seq Scan
--   PK    Index Scan on the primary key
--   IOS   Index Only Scan on the secondary index
-- Each of these scans reads the table or one index and makes one read
-- request, so the rows scanned rank the work.  An Index Scan on the
-- secondary index reads the index and the table, and the rows scanned do
-- not rank a scan of both against a scan of one, so it is not among the
-- scans.
--
-- The report has the columns of yb.orig.bnl_cost_parity's reports:
--   cost_rank  the scans ordered by (total cost, startup cost)
--   chosen     the scan that the planner picks without a hint
--   rt_rank    the scans ordered by (read requests, rows scanned)
-- Scans tied on a ranking's keys are joined with '='.  A query is printed
-- only where cost_rank puts a scan ahead of one that rt_rank puts ahead of
-- it (rank_consistent in the setup).

create schema sc;

-- c40 and c1000 are colocated; n40 and n1000 are not.  id is 1..40 in c40
-- and n40 and 1..1000 in c1000 and n1000.  Every tenth row of c40 and n40,
-- and every hundredth row of c1000 and n1000, has the same v.
create table sc.c40 (id int, v int, primary key (id asc));
create index on sc.c40 (v asc, id asc);
insert into sc.c40 select i, (i - 1) % 10 from generate_series(1, 40) i;

create table sc.c1000 (like sc.c40 including indexes);
insert into sc.c1000 select i, (i - 1) % 100 from generate_series(1, 1000) i;

create table sc.n40 (like sc.c40 including indexes) with (colocation = off);
insert into sc.n40 select * from sc.c40;

create table sc.n1000 (like sc.c40 including indexes) with (colocation = off);
insert into sc.n1000 select * from sc.c1000;

analyze sc.c40, sc.c1000, sc.n40, sc.n1000;

-- The hint that pins each scan, with @T@ for the table's name, and the node
-- type and index that the plan has to show for it.
create table sc.scans (sid int primary key, label text, hint text,
                       node_type text, index_suffix text);
insert into sc.scans values
    (1, 'Seq', 'SeqScan(t)',                    'Seq Scan',        null),
    (2, 'PK',  'IndexScan(t @T@_pkey)',         'Index Scan',      '_pkey'),
    (3, 'IOS', 'IndexOnlyScan(t @T@_v_id_idx)', 'Index Only Scan', '_v_id_idx');

create table sc.queries (qid int primary key, descr text, tbl text,
                         scans text[], query text);
insert into sc.queries
select b.qid + r.qoff, b.descr || ' [sc.' || r.kind || b.size || ']',
       r.kind || b.size, b.scans, replace(b.tmpl, '@T@', r.kind || b.size)
from (values
    (1, '40', 'v = 5', '{Seq,IOS}'::text[],
        'select id from sc.@T@ t where v = 5'),
    (2, '1000', 'v = 5, id <= 50', '{Seq,PK,IOS}',
        'select id from sc.@T@ t where v = 5 and id <= 50')
    ) b(qid, size, descr, scans, tmpl),
    (values ('c', 0), ('n', 1000)) r(kind, qoff);

select qid, scans, query from sc.queries order by qid;

-- scan_plans: the scan node of each (query, scan) pair from a plain EXPLAIN.
create view sc.scan_plans as
select q.qid, s.sid, s.label,
       node->>'Node Type'  node_type,
       node->>'Index Name' index_name,
       node->>'Node Type' = s.node_type
           and coalesce(node->>'Index Name', '') =
               coalesce(q.tbl || s.index_suffix, '') scan_ok
from sc.queries q
     join sc.scans s on s.label = any (q.scans),
     lateral explain_join_json(replace(s.hint, '@T@', q.tbl), q.query,
                               false) plan,
     lateral (
         select jsonb_path_query_first(
             plan, 'strict $.**{0 to last} ? (exists(@."Relation Name"))')
     ) n(node);

-- scan_costs: the cost of each (query, scan) pair and the read requests and
-- rows scanned of its run.
create view sc.scan_costs as
select q.qid, q.descr, s.sid, s.label,
       (root->>'Startup Cost')::float8                           startup_cost,
       (root->>'Total Cost')::float8                             total_cost,
       (root->>'Actual Rows')::float8                            actual_rows,
       coalesce((summary->>'Storage Read Requests')::float8, 0)  read_reqs,
       coalesce((summary->>'Storage Rows Scanned')::float8, 0)   rows_scanned
from sc.queries q
     join sc.scans s on s.label = any (q.scans),
     lateral explain_join_json(replace(s.hint, '@T@', q.tbl), q.query) plan,
     lateral (select plan->0)         s0(summary),
     lateral (select plan->0->'Plan') r0(root);

-- scan_choice: the label of the scan that the planner picks without a hint,
-- or the node type of a scan that has no label.
create view sc.scan_choice as
select q.qid,
       coalesce((select s.label from sc.scans s
                 where s.node_type = node->>'Node Type'
                   and coalesce(q.tbl || s.index_suffix, '') =
                       coalesce(node->>'Index Name', '')),
                node->>'Node Type') chosen
from sc.queries q,
     lateral explain_join_json('', q.query, false) plan,
     lateral (
         select jsonb_path_query_first(
             plan, 'strict $.**{0 to last} ? (exists(@."Relation Name"))')
     ) n(node);

------------------------------------------------------------------------------
-- Plan validation: every (query, scan) pair must have the scan that its hint
-- pins.  Expect no rows -- if any appear, the hints failed and the comparison
-- below would be meaningless.
------------------------------------------------------------------------------
select qid, label, node_type, index_name
from sc.scan_plans
where not scan_ok
order by qid, sid;

------------------------------------------------------------------------------
-- #34525 (fixed): the first block of a Seq Scan and of a primary key scan
-- used to be charged as a sequential read, and the first block of an Index
-- Only Scan as a random read.  With that, cost_rank put IOS behind a scan
-- that reads ten times its rows or more:
--   ...1  Seq reads the 40 rows of the table to IOS's 4.
--   ...2  PK reads 50 rows to IOS's 1.
-- The first block of each scan is charged as a random read now, cost_rank
-- agrees with rt_rank on every query, and the section prints nothing.
------------------------------------------------------------------------------
with m as (
    select qid, descr, label, total_cost, actual_rows,
           read_reqs, rows_scanned,
           rank() over (partition by qid order by total_cost, startup_cost) cost_rank,
           rank() over (partition by qid order by read_reqs, rows_scanned)  rt_rank
    from sc.scan_costs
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
       max(actual_rows)                                                          actual_rows
from m join sc.scan_choice using (qid)
group by qid, descr, chosen
having not rank_consistent(array_agg(cost_rank order by label),
                           array_agg(rt_rank order by label))
order by qid;

drop schema sc cascade;
