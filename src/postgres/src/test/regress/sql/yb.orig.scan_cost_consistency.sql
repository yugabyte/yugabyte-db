-- Test that an index scan has the same cost estimate in two plans that run the
-- same scan (#41130).
-- DEPENDENCY: yb.orig.bnl_cost_parity_setup
\c bnl_cost_parity_test
set client_min_messages to 'warning';

-- Each query is compared with a reference query.  The two plans have an index
-- scan on the same index with the same index condition and filter:
--   1x: a nested loop rescans the partitions of a table, and the scan applies
--       the join clause with the outer row's value.  The reference scan has
--       that value as a constant.
--   2x: the scan locks the row that it reads (Locked FOR UPDATE).  In the
--       reference plan, a LockRows node locks the row that the scan returns.
-- For the scan node of the two plans, this test compares
--   the read requests and the rows scanned, which are equal when the two scans
--     do the same work;
--   the startup cost, the total cost and the estimated rows.

create schema sc;

-- Only the second partition has an index on k.  The scan of the first
-- partition applies the join clause as a filter (11), and the scan of the
-- second as its index condition (12).  Each of the two rows of sc.s has its
-- key in one of the partitions, so each partition's scan runs once.
create table sc.s (id int, primary key (id asc));
insert into sc.s values (2000), (4000);
analyze sc.s;

create table sc.r (k int, c int, v int) partition by range (k);
create table sc.r_1 partition of sc.r for values from (1) to (2001);
create table sc.r_2 partition of sc.r for values from (2001) to (4001);
create index on sc.r_1 (c asc);
create index on sc.r_2 (k asc);
insert into sc.r select k, k % 50, k from generate_series(1, 4000) k;
analyze sc.r;

create table sc.t (k int, v int, primary key (k asc));
insert into sc.t select k, k from generate_series(1, 1000) k;
analyze sc.t;

-- index_name is the index of the scan to compare.
create table sc.queries (qid int primary key, descr text, index_name text,
                         hint text, query text,
                         ref_hint text, ref_query text);

-- Plan and run a query and return its scan node on the index.
create function sc.scan_node(hint text, query text, index_name text)
returns jsonb
language sql as
$$
    select jsonb_path_query_first(
               explain_join_json(hint, query),
               'strict $.**{0 to last} ? (@."Index Name" == $index_name)',
               jsonb_build_object('index_name', index_name));
$$;

create view sc.scans as
select q.qid, q.descr, n.node, r.ref
from
    sc.queries q,
    lateral sc.scan_node(q.hint, q.query, q.index_name) n(node),
    lateral sc.scan_node(q.ref_hint, q.ref_query, q.index_name) r(ref);

-- An estimate fails when it is off from the reference scan's by more than 25%
-- of it, a reference value under one counting as one.
create function sc.verdict(est float8, ref float8) returns text
language sql immutable as
$$
    select case when abs(est - ref) > 0.25 * greatest(1, ref)
                then 'failed' else 'passed' end;
$$;

-- read_reqs and rows_scanned are those of the query's scan, and same_work says
-- whether the reference scan has the same.  Each ratio divides a cost of the
-- query's scan by that cost of the reference scan.
create view sc.check_scan_costs as
select
    qid,
    descr,
    read_reqs,
    rows_scanned,
    (read_reqs, rows_scanned, act_rows)
        = (ref_read_reqs, ref_rows_scanned, ref_act_rows) same_work,
    round((startup_cost / nullif(ref_startup_cost, 0))::numeric, 2) startup_ratio,
    round((total_cost / nullif(ref_total_cost, 0))::numeric, 2) total_ratio,
    est_rows, ref_est_rows,
    case when sc.verdict(startup_cost, ref_startup_cost) = 'passed'
         then sc.verdict(total_cost, ref_total_cost)
         else 'failed' end "Cost Estimates",
    sc.verdict(est_rows, ref_est_rows) "Row Estimates"
from (
    select
        qid,
        descr,
        coalesce((node->>'Storage Table Read Requests')::float8, 0)
            + coalesce((node->>'Storage Index Read Requests')::float8, 0)
                                                         read_reqs,
        coalesce((node->>'Storage Table Rows Scanned')::float8, 0)
            + coalesce((node->>'Storage Index Rows Scanned')::float8, 0)
                                                         rows_scanned,
        (node->>'Actual Rows')::float8                   act_rows,
        (node->>'Startup Cost')::float8                  startup_cost,
        (node->>'Total Cost')::float8                    total_cost,
        (node->>'Plan Rows')::float8                     est_rows,
        coalesce((ref->>'Storage Table Read Requests')::float8, 0)
            + coalesce((ref->>'Storage Index Read Requests')::float8, 0)
                                                         ref_read_reqs,
        coalesce((ref->>'Storage Table Rows Scanned')::float8, 0)
            + coalesce((ref->>'Storage Index Rows Scanned')::float8, 0)
                                                         ref_rows_scanned,
        (ref->>'Actual Rows')::float8                    ref_act_rows,
        (ref->>'Startup Cost')::float8                   ref_startup_cost,
        (ref->>'Total Cost')::float8                     ref_total_cost,
        (ref->>'Plan Rows')::float8                      ref_est_rows
    from sc.scans
) v;

insert into sc.queries values
    (11, 'join clause is a filter', 'r_1_c_idx',
     'Leading((s r)) NestLoop(s r)',
     'select * from sc.s s join sc.r r on r.k = s.id where r.c = 0',
     'IndexScan(r r_1_c_idx)',
     'select * from sc.r_1 r where r.c = 0 and r.k = 2000'),
    (12, 'join clause is an index condition', 'r_2_k_idx',
     'Leading((s r)) NestLoop(s r)',
     'select * from sc.s s join sc.r r on r.k = s.id where r.c = 0',
     'IndexScan(r r_2_k_idx)',
     'select * from sc.r_2 r where r.c = 0 and r.k = 4000'),
    (21, 'scan locks the row', 't_pkey',
     'Set(yb_lock_pk_single_rpc on)',
     'select * from sc.t where k = 5 for update',
     'Set(yb_lock_pk_single_rpc off)',
     'select * from sc.t where k = 5 for update');

-- The two scans of each query.  should differ only in the outer row's value
-- (1x) and in the lock (2x).
select qid, which,
       n->>'Node Type' node_type,
       n->>'Index Cond' index_cond,
       n->>'Storage Filter' storage_filter,
       n->>'Lock Type' lock_type,
       n->>'Actual Loops' loops
from
    sc.scans,
    lateral (values (1, 'query', node), (2, 'reference', ref)) w(ord, which, n)
order by qid, ord;

-- should show t in same_work and 'passed' in every row.
select * from sc.check_scan_costs order by qid;

drop schema sc cascade;
