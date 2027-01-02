-- Create database objects used by planner's roundtrip estimate tests
set client_min_messages to 'warning';

drop database if exists roundtrip_test with (force);
create database roundtrip_test with colocation = true;
alter database roundtrip_test set yb_explain_hide_non_deterministic_fields = off;
alter database roundtrip_test set yb_enable_cbo = on;

\c roundtrip_test
set client_min_messages to 'warning';

drop function if exists explain_query_json cascade;
create function explain_query_json(query_sql text, with_analyze bool)
returns table (explain_line json)
language plpgsql as
$$
begin
  return query execute
    case when with_analyze then
      'explain (format json, analyze, debug, dist, summary off) '
    else
      'explain (format json, summary off) '
    end
    || query_sql;
end;
$$;

-- non-pushable expression to force a local Filter; parallel safe so it does
-- not disable parallel plans in the forced-parallel suite.
drop function if exists non_pushable cascade;
create function non_pushable(v bigint) returns bigint
language plpgsql immutable parallel safe as
$$
begin
  return v + 1;
end;
$$;


drop type if exists index_plan_rows cascade;
create type index_plan_rows as (
    "Node Type" text,
    "Scan Direction" text,
    "Index Name" text,
    "Workers Launched" float8,
    "Workers Planned" float8,
    "Parallel Aware" boolean,
    "Index Cond" text,
    "Storage Index Filter" text,
    "Storage Filter" text,
    "Filter" text,
    "Actual Loops" float8,
    "Plan Rows" float8,
    "Total Cost" float8,
    "Estimated Table Roundtrips" float8,
    "Estimated Index Roundtrips" float8,
    "Storage Table Read Requests" float8,
    "Storage Index Read Requests" float8
);


-- Schema "ce": cardinality_estimate-style tables.
drop schema if exists ce cascade;
create schema ce;

create table ce.r (
    pk int,
    a int,
    b int,
    c char(10),
    d int,
    e int,
    bl bool,
    v char(666),
    -- wide stub mirroring "v": the parallel suite's covering payload.  Serial
    -- never projects vv, so its scans stay uncovered.  Width matches v.
    vv char(666),
    primary key (pk asc)
) with (colocation = off);

-- Shared secondaries INCLUDE (vv): serial projects v/* (uncovered -> Index
-- Scan), the parallel suite projects vv (covered -> Index Only Scan).
create index nonconcurrently r_a_idx  on ce.r (a asc)  include (vv);
create unique index nonconcurrently r_b_idx on ce.r (b asc) include (vv);
create index nonconcurrently r_c_idx  on ce.r (c asc)  include (vv);
create index nonconcurrently r_bl_idx on ce.r (bl asc) include (vv);

insert into ce.r
    select
        i, ((i - 1) / 10) + 1, i,
        concat(chr((((i-1)/26/26) % 26) + ascii('a')),
               chr((((i-1)/26) % 26) + ascii('a')),
               chr(((i-1) % 26) + ascii('a'))),
        i, ((hashint4(i) % 1234) + 1234) % 1234 + 1,
        i % 2 = 1,
        sha512(('x'||i)::bytea)::bpchar||lpad(sha512((i||'y')::bytea)::bpchar, 536, '#'),
        lpad(sha512(('z'||i)::bytea)::bpchar, 666, '#')
    from generate_series(1, 12345) i;

alter table ce.r alter column a set statistics 10000;
alter table ce.r alter column b set statistics 10000;
alter table ce.r alter column e set statistics 10000;

-- Clone without "including indexes" (which would auto-name the secondaries
-- rc_<col>_vv_idx); declare the PK explicitly so rc_pkey survives, then build
-- the secondaries with the baseline rc_<col>_idx names.
create table ce.rC (like ce.r including constraints including statistics,
    primary key (pk asc)) with (colocation = on);
create index nonconcurrently rc_a_idx  on ce.rC (a asc)  include (vv);
create unique index nonconcurrently rc_b_idx on ce.rC (b asc) include (vv);
create index nonconcurrently rc_c_idx  on ce.rC (c asc)  include (vv);
create index nonconcurrently rc_bl_idx on ce.rC (bl asc) include (vv);
insert into ce.rC select * from ce.r;

-- Extended stats on (b % 100, e % 100): without this, the conjunction
-- "b % 100 <= 33 and e % 100 <= 33" combines under independence and
-- over-counts vs the joint selectivity once b is also range-bounded.
create statistics ce_r_b_e_mod100 on ((b % 100)), ((e % 100)) from ce.r;
alter statistics ce_r_b_e_mod100 set statistics 10000;

create statistics ce_rc_b_e_mod100 on ((b % 100)), ((e % 100)) from ce.rC;
alter statistics ce_rc_b_e_mod100 set statistics 10000;

analyze ce.r;
analyze ce.rC;

-- Dependent columns: s = k % 5, so a value of k implies its s.  With the
-- dependency statistics, "k = .. and s = .." is estimated as the condition on
-- k alone; without them the two selectivities are multiplied.  v is as wide
-- as ce.r's.  The colocated table's secondary index is named rc*, by which
-- check_roundtrip_estimates takes an index as colocated.
create table ce.rd (
    pk int,
    k int,
    s int,
    v char(666),
    primary key (pk asc)
) with (colocation = off);
create index nonconcurrently rd_k_idx on ce.rd (k asc) include (s);

insert into ce.rd
    select i, i % 10, i % 5, lpad(sha512(('x'||i)::bytea)::bpchar, 666, '#')
    from generate_series(1, 12345) i;

create table ce.rdC (like ce.rd, primary key (pk asc))
    with (colocation = on);
create index nonconcurrently rcd_k_idx on ce.rdC (k asc) include (s);
insert into ce.rdC select * from ce.rd;

create statistics ce_rd_k_s (dependencies) on k, s from ce.rd;
create statistics ce_rdc_k_s (dependencies) on k, s from ce.rdC;

analyze ce.rd;
analyze ce.rdC;


-- Schema "sn": seeknext_estimate-style tables.
drop schema if exists sn cascade;
create schema sn;

create table sn.r (
    pk int,
    -- discrete uniform distribution
    f1 int,
    f2 int,
    f3 int,
    f4 int,
    f5 int,
    f10 int,
    f100 int,
    f1000 int,
    dv1 int,
    -- discrete normal distribution
    skw1 int,
    skw2 int,
    skw3 int,
    -- stub data
    v int,
    vv char(512),
    primary key (pk asc)
) with (colocation = off);

alter table sn.r alter column skw1 set statistics 500;
alter table sn.r alter column skw2 set statistics 500;
alter table sn.r alter column skw3 set statistics 500;

-- INCLUDE (vv) serves both suites: serial projects narrow "v" (uncovered ->
-- Index Scan); the parallel suite projects "vv" (covered -> Index Only Scan).
create index nonconcurrently r_f1_idx    on sn.r (f1 asc) include (vv);
create index nonconcurrently r_f2_idx    on sn.r (f2 asc) include (vv);
create index nonconcurrently r_f3_idx    on sn.r (f3 asc) include (vv);
create index nonconcurrently r_f4_idx    on sn.r (f4 asc) include (vv);
create index nonconcurrently r_f5_idx    on sn.r (f5 asc) include (vv);
create index nonconcurrently r_f10_idx   on sn.r (f10 asc) include (vv);
create index nonconcurrently r_f100_idx  on sn.r (f100 asc) include (vv);
create index nonconcurrently r_f1000_idx on sn.r (f1000 asc) include (vv);
create index nonconcurrently r_dv1_idx   on sn.r (dv1 asc) include (vv);
create index nonconcurrently r_skw1_idx  on sn.r (skw1 asc) include (vv);
create index nonconcurrently r_skw2_idx  on sn.r (skw2 asc) include (vv);
create index nonconcurrently r_skw3_idx  on sn.r (skw3 asc) include (vv);

-- make index ybctids and table rows uncorrelated
set seed = 0.1234;

with t as (
    select
        i, rn,
        round((sqrt(-2.0 * ln(1.0 - random())) * cos(2.0 * pi() * random())) * 2.0)::integer skw1,
        round((sqrt(-2.0 * ln(1.0 - random())) * cos(2.0 * pi() * random())) * 5.0)::integer skw2,
        round((sqrt(-2.0 * ln(1.0 - random())) * cos(2.0 * pi() * random())) * 10.0)::integer skw3
    from (
        select i, row_number() over (order by random()) rn
        from generate_series(1, 12345) i
    ) v
)
insert into sn.r
    select
        rn,
        i,
        (i - 1) / 2 + 1,
        (i - 1) / 3 + 1,
        (i - 1) / 4 + 1,
        (i - 1) / 5 + 1,
        (i - 1) / 10 + 1,
        (i - 1) / 100 + 1,
        (i - 1) / 1000 + 1,
        1,
        skw1 - min(skw1) over () + 1 skw1,
        skw2 - min(skw2) over () + 1 skw2,
        skw3 - min(skw3) over () + 1 skw3,
        rn,
        lpad(sha512(i::bpchar::bytea)::bpchar, 512, '-')
    from t;

analyze sn.r;

-- Clone without "including indexes" (avoids the rc_<col>_vv_idx auto-names);
-- declare the PK explicitly so rc_pkey survives, then build the secondaries
-- with the baseline rc_<col>_idx names.
create table sn.rC (like sn.r including constraints including statistics,
    primary key (pk asc)) with (colocation = on);
create index nonconcurrently rc_f1_idx    on sn.rC (f1 asc) include (vv);
create index nonconcurrently rc_f2_idx    on sn.rC (f2 asc) include (vv);
create index nonconcurrently rc_f3_idx    on sn.rC (f3 asc) include (vv);
create index nonconcurrently rc_f4_idx    on sn.rC (f4 asc) include (vv);
create index nonconcurrently rc_f5_idx    on sn.rC (f5 asc) include (vv);
create index nonconcurrently rc_f10_idx   on sn.rC (f10 asc) include (vv);
create index nonconcurrently rc_f100_idx  on sn.rC (f100 asc) include (vv);
create index nonconcurrently rc_f1000_idx on sn.rC (f1000 asc) include (vv);
create index nonconcurrently rc_dv1_idx   on sn.rC (dv1 asc) include (vv);
create index nonconcurrently rc_skw1_idx  on sn.rC (skw1 asc) include (vv);
create index nonconcurrently rc_skw2_idx  on sn.rC (skw2 asc) include (vv);
create index nonconcurrently rc_skw3_idx  on sn.rC (skw3 asc) include (vv);
insert into sn.rC select * from sn.r;
analyze sn.rC;

-- Composite primary key for distinct scans of the base table itself: g
-- repeats every value 10 times, so a distinct scan on it skips from group to
-- group with a seek.
create table sn.rp (
    g int,
    pk int,
    v int,
    primary key (g asc, pk asc)
) with (colocation = off);

insert into sn.rp select (i - 1) / 10 + 1, i, i from generate_series(1, 12345) i;

analyze sn.rp;

create table sn.rpC (like sn.rp including constraints including indexes including statistics)
    with (colocation = on);
insert into sn.rpC select * from sn.rp;
analyze sn.rpC;

-- Composite primary key of two columns that are not unique by themselves:
-- every (g, h) is distinct, and g repeats every value twice.  For a DISTINCT
-- on both columns, the Unique's estimated rows are a little below the scan's.
create table sn.rgh (
    g int,
    h int,
    v int,
    primary key (g asc, h asc)
) with (colocation = off);

insert into sn.rgh select (i - 1) / 2 + 1, (i - 1) % 2, i from generate_series(1, 12345) i;

analyze sn.rgh;


drop table if exists queries cascade;
create table queries (qid int, query text, primary key (qid asc));
create table explain_query_options (with_analyze bool not null);
insert into explain_query_options values (false);


-- check_roundtrip_estimates compares per-scan-node estimated vs actual
-- roundtrips.  For colocated non-PK Index Scans, DocDB bundles the index
-- lookup and base-table fetch into a single index-side RPC, while the
-- planner attributes that bundled work to the table side; we move
-- act_index into act_table for that case (act_table + act_index invariant).
--
-- This view is parallel-aware: it derives per-scan planned/actual loop
-- counts from the enclosing Gather via parallel_context and exposes
-- "Actual Workers"/"Went Parallel".  For serial plans there is no Gather,
-- so planned_workers = 0, planned_loops = 1, and every "Field Layout"
-- branch collapses to the strict serial check.  This lets the serial and
-- forced-parallel suites share one view definition.
--
-- A scan that has an enclosing Gather and is not parallel aware (such as the
-- inner side of a join, or a child of a Parallel Append that is not partial)
-- is not divided among the executors: each of its loops is a whole scan, and
-- its estimate is for one loop.  The view compares that estimate with the
-- average of the loops that the scan ran.  The number of loops is not checked
-- here; check_gather_bnl_estimates in yb.orig.roundtrip_estimate_parallel
-- checks it for the inner side of a batched nested loop.
--
-- A partial child of a Parallel Append is run by the executors that reach it,
-- which can be fewer than the Gather's.  Its planned loops are still the
-- Gather's, so only its totals compare, and only when the child is planned
-- for all of the Gather's workers, as it is under
-- yb_test_force_parallel = force.
--
-- Outputs:
--   "Total Estimates": passed iff est_total ~ act_total within tolerance.
--   "Field Layout":    passed iff (act_table, act_index) match per scan kind
--                      ("= 0" matches an absent or zero counter):
--      Seq Scan                         : act_table > 0,  act_index = 0
--      PK Index Scan                    : act_table > 0,  act_index = 0
--      Index Only Scan                  : act_table = 0,  act_index > 0
--      colocated     non-PK Index Scan  : act_table > 0,  act_index = 0
--      non-colocated non-PK Index Scan  : act_table > 0,  act_index > 0
--      A Distinct Index [Only] Scan follows the scan kind it derives from.
drop view if exists check_roundtrip_estimates;
create view check_roundtrip_estimates as
with recursive plan_tree as (
    select
        q.qid,
        q.query,
        ''::text path,
        0 depth,
        js.explain_line::jsonb #> '{0,Plan}' node
    from
        queries q,
        explain_query_options opt,
        lateral explain_query_json(q.query, opt.with_analyze) js

    union all

    select
        pt.qid,
        pt.query,
        pt.path || child.ord::text || '.' path,
        pt.depth + 1 depth,
        child.node
    from
        plan_tree pt,
        lateral jsonb_array_elements(coalesce(pt.node->'Plans', '[]'::jsonb))
            with ordinality as child(node, ord)
),
plan_rows as (
    select
        pt.qid,
        pt.query,
        pt.path,
        pt.depth,
        rec.*
    from
        plan_tree pt,
        lateral jsonb_populate_record(
            null::index_plan_rows,
            coalesce(pt.node, '{}'::jsonb)
        ) rec
),
scan_nodes as (
    select *
    from plan_rows
    where "Node Type" like '%Index% Scan%' or "Node Type" = 'Seq Scan'
),
parallel_context as (
    select
        idx.qid,
        idx.path,
        close_parallel."Node Type" parallel_node_type,
        coalesce(close_workers."Workers Planned", 0) planned_workers,
        coalesce(close_workers."Workers Launched",
                 close_workers."Workers Planned", 0) actual_workers
    from
        scan_nodes idx
        left join lateral (
            select anc."Node Type", anc.path, anc.depth
            from plan_rows anc
            where anc.qid = idx.qid
              and anc.depth < idx.depth
              and idx.path like anc.path || '%'
              and anc."Node Type" in ('Gather', 'Gather Merge', 'Parallel Append')
            order by anc.depth desc
            limit 1
        ) close_parallel on true
        left join lateral (
            select anc."Workers Launched", anc."Workers Planned"
            from plan_rows anc
            where close_parallel.path is not null
              and anc.qid = idx.qid
              and close_parallel.path like anc.path || '%'
              and anc."Node Type" in ('Gather', 'Gather Merge')
            order by anc.depth desc
            limit 1
        ) close_workers on true
)
select
    qid,
    query,
    nid,
    "Node Type",
    "Index Name",
    "Actual Workers",
    "Went Parallel",
    is_colocated,
    scan_kind,
    "Index Cond",
    "Storage Index Filter",
    "Storage Filter",
    "Filter",
    est_table "Estimated Table Roundtrips",
    est_index "Estimated Index Roundtrips",
    act_table "Storage Table Read Requests",
    act_index "Storage Index Read Requests",
    estimated_roundtrips "Estimated Roundtrips",
    actual_roundtrips "Actual Roundtrips",
    planned_loops "Planned Loops",
    actual_loops "Actual Loops",
    est_table_total "Estimated Table Total Roundtrips",
    est_index_total "Estimated Index Total Roundtrips",
    act_table_total "Storage Table Total Read Requests",
    act_index_total "Storage Index Total Read Requests",
    estimated_total_roundtrips "Estimated Total Roundtrips",
    actual_total_roundtrips "Actual Total Roundtrips",
    -- Tolerance includes EXPLAIN's integer per-loop counter rounding.
    case when error_total_roundtrips > 0.05
            and abs(diff_total_roundtrips) > greatest(1.0, actual_loops) then
        'failed' else 'passed' end "Total Estimates",
    case
        -- Degenerate parallel scan: when the swept range spans fewer parallel
        -- partitions than executors, every per-loop counter rounds to zero on
        -- both sides (estimated and actual agree at ~0), so per-side roundtrip
        -- attribution cannot be checked from the zeroed counters here.  The
        -- node-type baseline and the smaller-range blocks (where the counters
        -- are non-zero) cover correctness for these queries.
        when actual_loops > 1
                and act_table = 0 and act_index = 0
                and est_table = 0 and est_index = 0 then 'passed'
        -- The same on the index side alone of a non-colocated non-PK Index
        -- Scan, whose table requests can outnumber the executors while its
        -- index requests do not.
        when actual_loops > 1 and scan_kind = 'idx' and not is_colocated
                and act_index = 0 and est_index = 0
                and (act_table > 0 or est_table > 0) then 'passed'
        when scan_kind = 'seq' and act_index = 0
                and (act_table > 0
                     or (actual_loops > 1 and est_table > 0)) then 'passed'
        when scan_kind = 'pk' and act_index = 0
                and (act_table > 0
                     or (actual_loops > 1 and est_index > 0)) then 'passed'
        when scan_kind = 'ios' and act_table = 0
                and (act_index > 0
                     or (actual_loops > 1 and est_index > 0)) then 'passed'
        when scan_kind = 'idx' and is_colocated and act_index = 0
                and (act_table > 0
                     or (actual_loops > 1 and est_table > 0)) then 'passed'
        when scan_kind = 'idx' and not is_colocated
                and (act_table > 0
                     or (actual_loops > 1 and est_table > 0))
                and (act_index > 0
                     or (actual_loops > 1 and est_index > 0)) then 'passed'
        else 'failed'
    end "Field Layout"
from (
    select
        qid,
        query,
        row_number() over (partition by qid order by path) nid,
        case
            when actual_workers > 0 and "Parallel Aware" then
                'Parallel ' || "Node Type" || case when "Scan Direction" = 'Backward'
                    then ' Backward' else '' end
            else
                "Node Type" || case when "Scan Direction" = 'Backward'
                    then ' Backward' else '' end
        end "Node Type",
        "Index Name",
        actual_workers "Actual Workers",
        actual_workers > 0 "Went Parallel",
        "Index Name" like 'rc_%' is_colocated,
        case
            when "Node Type" = 'Seq Scan' then 'seq'
            when "Index Name" like '%_pkey' then 'pk'
            when "Node Type" like '%Index Only Scan%' then 'ios'
            else 'idx'
        end scan_kind,
        "Index Cond",
        "Storage Index Filter",
        "Storage Filter",
        "Filter",
        est_table,
        est_index,
        act_table,
        act_index,
        est_table + est_index estimated_roundtrips,
        act_table + act_index actual_roundtrips,
        planned_loops,
        actual_loops,
        est_table * planned_loops est_table_total,
        est_index * planned_loops est_index_total,
        act_table * actual_loops act_table_total,
        act_index * actual_loops act_index_total,
        (est_table + est_index) * planned_loops estimated_total_roundtrips,
        (act_table + act_index) * actual_loops actual_total_roundtrips,
        abs((est_table + est_index) * planned_loops
            - (act_table + act_index) * actual_loops)
            / greatest(1, (act_table + act_index) * actual_loops)
            error_total_roundtrips,
        (est_table + est_index) * planned_loops
            - (act_table + act_index) * actual_loops diff_total_roundtrips
    from (
        select
            scan_nodes.*,
            pc.actual_workers,
            -- Planned per-scan loop count: workers, plus the leader iff it
            -- participates.  current_setting() reads the live GUC at view-eval
            -- time so blocks that toggle the setting see the right value.
            -- A scan that has an enclosing Gather and is not parallel aware
            -- is planned for the loops that it ran; see header comment.
            case
                when pc.planned_workers > 0
                        and not coalesce("Parallel Aware", false) then
                    coalesce("Actual Loops", 1)
                else
                    pc.planned_workers
                    + case when current_setting('parallel_leader_participation')
                                = 'on'
                           then 1 else 0 end
            end planned_loops,
            coalesce("Actual Loops", 1) actual_loops,
            coalesce("Estimated Table Roundtrips", 0) est_table,
            coalesce("Estimated Index Roundtrips", 0) est_index,
            -- Normalize colocated non-PK Index Scan actuals; see header comment.
            case
                when "Index Name" not like '%_pkey'
                    and "Node Type" not like '%Index Only Scan%'
                    and "Index Name" like 'rc_%' then
                    coalesce("Storage Table Read Requests", 0)
                    + coalesce("Storage Index Read Requests", 0)
                else coalesce("Storage Table Read Requests", 0)
            end act_table,
            case
                when "Index Name" not like '%_pkey'
                    and "Node Type" not like '%Index Only Scan%'
                    and "Index Name" like 'rc_%' then 0::float8
                else coalesce("Storage Index Read Requests", 0)
            end act_index
        from
            scan_nodes
            join parallel_context pc using (qid, path)
    ) b
) v;
