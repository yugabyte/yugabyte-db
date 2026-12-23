-- Create database objects used by the BNL cost parity tests and the BNL
-- inner scan estimate test.
--
-- The parity tests compare the planner's cost estimates for a 2-table join run
-- with four join methods -- YB Batched Nested Loop (BNL), Hash Join (HJ),
-- Merge Join (MJ) and (un-batched) Nested Loop (NL) -- and rank them by cost.
-- They are written to expose known BNL cost-model defects (see the header of
-- yb.orig.bnl_cost_parity.sql) where the cheapest/most-expensive plan by cost
-- disagrees with the fastest/slowest plan by run time.
-- yb.orig.bnl_inner_estimate checks the inputs of that model: the per-batch
-- estimates of a BNL's inner index scan (see the end of this file).
set client_min_messages to 'warning';

drop database if exists bnl_cost_parity_test with (force);
-- Colocated database so we can exercise both non-colocated (ce.r) and
-- colocated (ce.rC, ce.s) tables.
create database bnl_cost_parity_test with colocation = true;
-- Turn the non-deterministic-field guard OFF so EXPLAIN (DEBUG, DIST) emits the
-- storage read-request and rows-scanned counters we compare against the cost
-- ranking, plus the rocksdb seek/next counters.  The compared counters are
-- deterministic; wall-clock timings are not and are never printed, and the
-- layout-sensitive rocksdb counters are printed only as the DISTINCT
-- section's masked work key (see join_costs / the test for details).
alter database bnl_cost_parity_test set yb_explain_hide_non_deterministic_fields = off;
alter database bnl_cost_parity_test set yb_enable_cbo = on;
-- 78ab6ade00d68e0919866b52292c1cd65b9b2d58 (#19494) moved BNL preference to
-- the hints; off so they pin.
alter database bnl_cost_parity_test set yb_prefer_bnl = false;
-- Keep plan shapes stable: no parallelism, and let the cost hints pick the
-- join method rather than the executor's parallel machinery.
alter database bnl_cost_parity_test set max_parallel_workers_per_gather = 0;

\c bnl_cost_parity_test
set client_min_messages to 'warning';

------------------------------------------------------------------------------
-- Schema "ce": same cardinality_estimate-style tables created by
-- yb.orig.roundtrip_estimate_setup.sql.  ce.r is the non-unique join feeder
-- and ce.rC its colocated twin.  Both are used as the BNL "inner" relation.
------------------------------------------------------------------------------
drop schema if exists ce cascade;
create schema ce;

create table ce.r (
    pk int,
    a int,
    a5 int,
    b int,
    c char(10),
    d int,
    e int,
    bl bool,
    v char(666),
    primary key (pk asc)
) with (colocation = off);

create index nonconcurrently on ce.r (a asc);
create index nonconcurrently on ce.r (a5 asc);
create unique index nonconcurrently on ce.r (b asc);
create index nonconcurrently on ce.r (c asc);
create index nonconcurrently on ce.r (bl asc);

-- Column a is the non-unique (10 duplicates) join key for the #30565/#30738
-- leading-mismatch tests.  Its values are placed at the TOP of the outer's
-- range -- a in [3886, 5120] rather than [1, 1235] -- so those tests can drive
-- the outer with a forward ascending index scan ("s.y >= k order by s.y") and
-- still meet the absent join values first (the low outer rows below 3886).
-- That keeps the leading mismatch without any backward index scan.  Column a5
-- (5 rows per value, 1..2469) is the inner key of the DISTINCT family: with 5
-- rows per group a distinct skip scan pays a seek and 3 nexts per group where
-- the plain scan pays 5 nexts.  All other columns mirror the
-- cardinality_estimate / roundtrip_estimate tables.
insert into ce.r
    select
        i, ((i - 1) / 10) + 3886, ((i - 1) / 5) + 1, i,
        concat(chr((((i-1)/26/26) % 26) + ascii('a')),
               chr((((i-1)/26) % 26) + ascii('a')),
               chr(((i-1) % 26) + ascii('a'))),
        i, ((hashint4(i) % 1234) + 1234) % 1234 + 1,
        i % 2 = 1,
        sha512(('x'||i)::bytea)::bpchar||lpad(sha512((i||'y')::bytea)::bpchar, 536, '#')
    from generate_series(1, 12345) i;

alter table ce.r alter column a set statistics 10000;
alter table ce.r alter column a5 set statistics 10000;
alter table ce.r alter column b set statistics 10000;
alter table ce.r alter column e set statistics 10000;

create table ce.rC (like ce.r including constraints including indexes including statistics)
    with (colocation = on);
insert into ce.rC select * from ce.r;

analyze ce.r;
analyze ce.rC;

------------------------------------------------------------------------------
-- Outer relation ce.s: 5120 rows == 5 x 1024 (default BNL batch) == 10 x 512.
--   id, x, y : the same unique values 1..5120 in the same order.
--   z        : the same unique values, randomly shuffled (seeded, repeatable).
--   xx,yy,zz : non-unique groupings (10/100/512 duplicate factors) used for
--              single-table predicates and as non-unique outer join keys.
--   v        : unique 3-letter code sequence, matching ce.r.c so s.v = r.c.
-- A unique index covers x; non-unique indexes cover y, z, xx, yy and zz so the
-- outer can be driven by an ordered index scan on either a unique-valued or a
-- duplicate-valued column.
------------------------------------------------------------------------------
drop table if exists ce.s cascade;
create table ce.s (
    id int,
    x int,
    y int,
    z int,
    xx int,
    yy int,
    zz int,
    v text,
    primary key (id asc)
) with (colocation = on);

create unique index nonconcurrently on ce.s (x asc);
create index nonconcurrently on ce.s (y asc);
create index nonconcurrently on ce.s (z asc);
create index nonconcurrently on ce.s (xx asc);
create index nonconcurrently on ce.s (yy asc);
create index nonconcurrently on ce.s (zz asc);

-- shuffle z repeatably
set seed = 0.42;

insert into ce.s
select
    id,
    id,                                            -- x
    id,                                            -- y
    z,                                             -- z (shuffled 1..5120)
    ((id - 1) / 10) + 1,                           -- xx (10 dups)
    ((id - 1) / 100) + 1,                          -- yy (100 dups)
    ((id - 1) / 512) + 1,                          -- zz (512 dups == batch no)
    concat(chr((((id-1)/26/26) % 26) + ascii('a')),
           chr((((id-1)/26) % 26) + ascii('a')),
           chr(((id-1) % 26) + ascii('a')))        -- v (matches ce.r.c)
from (
    select id, row_number() over (order by random()) z
    from generate_series(1, 5120) id
) t;

analyze ce.s;

------------------------------------------------------------------------------
-- Driver framework.
--
-- queries  : base join queries WITHOUT the leading/join-method hint.  The hint
--            comment is prepended per join method by explain_join_json().
--            leading_hint is the hint that pins the join order, empty to
--            leave the order to the planner, and join_rels the relations of
--            the join that the methods are compared on.  The defaults are
--            those of a 2-table join with s the outer and r (ce.r or ce.rC,
--            aliased r) the inner.  join_path leads from the plan's
--            topmost join to the compared join, with a letter for each join
--            on the way: o where the next join is that join's outer side, i
--            where it is the inner side (compared_join).  The leading_hint
--            pins the methods of the joins on the way too.
-- methods  : the four join methods, each pinned with the query's
--            leading_hint (@L@) plus the method hint on its join_rels (@J@),
--            or the Set hint, that disables the others.  The
--            '/p' rows repeat them with distinct pushdown off (plain inner
--            scan, DISTINCT resolved above the join) and run only for the
--            queries flagged distinct_inner.  The 'NL/m' row is the nested
--            loop whose inner side is a Memoize node and runs only for
--            the queries flagged memoize_inner, whose test keeps the NL row
--            from taking the Memoize node with a NoMemoize hint.
-- query_method_hints : hints added to a method's hint for one query, where
--            the method's own hint does not give the scans the test compares.
--            A test fills it together with queries.
------------------------------------------------------------------------------
drop table if exists queries cascade;
create table queries (qid int primary key, descr text, query text,
                      distinct_inner boolean not null default false,
                      leading_hint text not null default 'Leading((s r))',
                      join_rels text not null default 's r',
                      memoize_inner boolean not null default false,
                      join_path text not null default '');

drop table if exists methods cascade;
create table methods (mid int primary key, label text, family text, hint text,
                      expect text, plain_inner boolean not null default false,
                      memoize_inner boolean not null default false);
insert into methods values
    (1, 'BNL', 'BNL', '@L@ YbBatchedNL(@J@)',                        'Batched Nested Loop', false),
    (2, 'HJ',  'HJ',  '@L@ HashJoin(@J@)',                           'Hash Join',           false),
    (3, 'MJ',  'MJ',  '@L@ MergeJoin(@J@)',                          'Merge Join',          false),
    (4, 'NL',  'NL',  '@L@ NestLoop(@J@)',                           'Nested Loop',         false),
    (11, 'BNL/p', 'BNL', '@L@ YbBatchedNL(@J@) Set(yb_enable_distinct_pushdown off)',
                                                                     'Batched Nested Loop', true),
    (12, 'HJ/p',  'HJ',  '@L@ HashJoin(@J@) Set(yb_enable_distinct_pushdown off)',
                                                                     'Hash Join',           true),
    (13, 'MJ/p',  'MJ',  '@L@ MergeJoin(@J@) Set(yb_enable_distinct_pushdown off)',
                                                                     'Merge Join',          true),
    (14, 'NL/p',  'NL',  '@L@ NestLoop(@J@) Set(yb_enable_distinct_pushdown off)',
                                                                     'Nested Loop',         true);
insert into methods (mid, label, family, hint, expect, memoize_inner) values
    (21, 'NL/m',  'NL',  '@L@ NestLoop(@J@) Memoize(@J@)',           'Nested Loop',         true);

drop table if exists query_method_hints cascade;
create table query_method_hints (qid int, label text, hint text not null,
                                 primary key (qid, label));

-- The hint a method runs a query with: the method's own hint with the query's
-- leading_hint and join_rels, then the query's hints for the method, if any.
drop function if exists method_hint cascade;
create function method_hint(qid int, label text, hint text) returns text
language sql stable as
$$
    select replace(replace(hint, '@L@', q.leading_hint), '@J@', q.join_rels)
        || coalesce(
            (select ' ' || h.hint from query_method_hints h
             where h.qid = method_hint.qid and h.label = method_hint.label), '')
    from queries q
    where q.qid = method_hint.qid;
$$;

-- Run a single base query with the supplied hint comment under
-- EXPLAIN (FORMAT JSON) and return the plan tree.  With exec (the default)
-- the query is executed (ANALYZE, DEBUG, DIST, SUMMARY ON): DEBUG+DIST add
-- the per-node storage read-request counters and the query-level
-- "Read Metrics" (rocksdb seeks/nexts); SUMMARY ON adds the query-level
-- "Storage Read Requests"/"Storage Rows Scanned" aggregates.  With
-- exec = false the query is only planned.
-- The hint MUST precede EXPLAIN so pg_hint_plan reads it.  An empty hint runs
-- the query without a hint comment.
drop function if exists explain_join_json cascade;
create function explain_join_json(hint text, query_sql text,
                                  exec boolean default true)
returns jsonb
language plpgsql as
$$
declare
    j jsonb;
begin
    execute case when hint = '' then '' else '/*+ ' || hint || ' */ ' end
        || 'explain (format json'
        || case when exec then ', analyze, debug, dist, summary on' else '' end
        || ') '
        || query_sql
    into j;
    return j;
end;
$$;

-- Map a join node type to its method family label.
drop function if exists join_family cascade;
create function join_family(node_type text) returns text
language sql immutable as
$$
    select case
        when node_type like '%Batched Nested Loop%' then 'BNL'
        when node_type like 'Hash%'                  then 'HJ'
        when node_type like 'Merge%'                 then 'MJ'
        when node_type like '%Nested Loop%'          then 'NL'
        else 'other'
    end;
$$;

-- Alias of the first scanned relation under a sub-plan (outer/inner side).
drop function if exists side_alias cascade;
create function side_alias(node jsonb) returns text
language sql immutable as
$$
    select jsonb_path_query_first(
        node, 'strict $.**{0 to last} ? (exists(@."Alias"))'
    )->>'Alias';
$$;

-- The join that a query's methods are compared on: the topmost join of the
-- plan, or the join that join_path leads to from there.
drop function if exists compared_join cascade;
create function compared_join(plan jsonb, join_path text) returns jsonb
language plpgsql immutable as
$$
declare
    node jsonb := plan;
begin
    for i in 0 .. length(join_path) loop
        node := jsonb_path_query_first(
            case substr(join_path, i, 1)
                when 'o' then node->'Plans'->0
                when 'i' then node->'Plans'->1
                else node
            end,
            'strict $.**{0 to last} ? (@."Node Type" like_regex "(Join|Nested Loop)")');
    end loop;
    return node;
end;
$$;

-- Shape of a sub-plan: each node's type, join type, index, alias and
-- conditions, followed by its children in parentheses.  Sub-plans of the same
-- shape read the same relations through the same scans and joins.  A Sort,
-- Hash or Materialize node has the shape of its input: it serves the join
-- above it and reads nothing itself.
drop function if exists plan_shape cascade;
create function plan_shape(node jsonb) returns text
language plpgsql immutable as
$$
declare
    children text;
begin
    if node->>'Node Type' in ('Sort', 'Hash', 'Materialize') then
        return plan_shape(node->'Plans'->0);
    end if;
    select string_agg(plan_shape(c), ', ' order by ord) into children
    from jsonb_array_elements(node->'Plans') with ordinality t(c, ord);
    return concat_ws(' ', node->>'Node Type', node->>'Join Type',
                     node->>'Index Name', node->>'Alias',
                     node->>'Join Filter', node->>'Hash Cond',
                     node->>'Merge Cond', node->>'Index Cond',
                     node->>'Storage Index Filter', node->>'Storage Filter',
                     node->>'Filter')
        || coalesce(' (' || children || ')', '');
end;
$$;

-- Mask a cost as one '#' per integer digit (fraction dropped).  The collapsed
-- test output prints masked costs so it shows each plan's relative magnitude
-- (digit count) and the cost ranking without pinning the exact cost numbers,
-- which are expected to move once the BNL cost-model bugs are fixed.
drop function if exists cost_mask cascade;
create function cost_mask(c float8) returns text
language sql immutable as
$$
    select repeat('#', length(trunc(abs(c))::bigint::text));
$$;

-- Join ranked method labels into one string, with labels that TIE on the
-- ranking keys joined by '=' instead of ' ' (e.g. 'BNL=NL MJ HJ').  Without
-- the tie marker, tied labels order alphabetically and read as if the first
-- one won.  Both arrays must be ordered by (rank, label).
drop function if exists rank_labels cascade;
create function rank_labels(labels text[], ranks bigint[]) returns text
language plpgsql immutable as
$$
declare
    s text := labels[1];
    i int;
begin
    for i in 2 .. coalesce(array_length(labels, 1), 0) loop
        s := s || case when ranks[i] = ranks[i - 1] then '=' else ' ' end ||
             labels[i];
    end loop;
    return s;
end;
$$;

-- rank_consistent: whether two rankings of the same labels agree, a tie on
-- either side counting as agreement: no pair of labels that one ranking puts
-- one way and the other the other way.  Both arrays are ordered by label.
drop function if exists rank_consistent cascade;
create function rank_consistent(a bigint[], b bigint[]) returns boolean
language sql immutable as
$$
    select not exists (
        select 1
        from generate_subscripts(a, 1) i, generate_subscripts(a, 1) j
        where a[i] < a[j] and b[i] > b[j]);
$$;

-- Storage-work key of the DISTINCT section (see the test header): nexts and
-- prevs count 1, a seek counts seek_weight() nexts.  3 is DocDB's own
-- break-even (it probes 2 nexts before it seeks), the in-memory timing of
-- #28635's scans (about 2.9 nexts per seek) and the cost model's 1.7-2.8.
drop function if exists seek_weight cascade;
create function seek_weight() returns float8
language sql immutable as
$$
    select 3.0::float8;
$$;

-- Two methods tie on work when they differ by no more than this: 2% of the
-- work, 24 units, or seek_weight() units per read request, whichever is
-- largest.  A layout boundary trades a next for a seek (seek_weight() - 1
-- units) and a plan crosses a handful at most; every request positions anew,
-- and on a colocated tablet that positioning has cost a step more or less
-- from run to run, so probe-per-row plans need the per-request term.
drop function if exists work_slack cascade;
create function work_slack(w float8, reqs float8) returns float8
language sql immutable as
$$
    select greatest(0.02 * w, 24.0::float8, seek_weight() * reqs);
$$;

-- join_plans: plan shape and costs from a plain EXPLAIN -- nothing is
-- executed.  Feeds the up-front plan validation (method_ok / leading_ok), so
-- hint failures surface without paying a run of every (query, method) pair.
-- join_type, outer_shape and inner_shape serve the queries whose outer or
-- inner side is a join.
drop view if exists join_plans cascade;
create view join_plans as
select
    q.qid,
    q.descr,
    m.mid,
    m.label,
    join_node->>'Node Type'                              join_node_type,
    side_alias(join_node->'Plans'->0)                    outer_alias,
    side_alias(join_node->'Plans'->1)                    inner_alias,
    join_node->>'Join Type'                              join_type,
    plan_shape(join_node->'Plans'->0)                    outer_shape,
    plan_shape(join_node->'Plans'->1)                    inner_shape,
    (root->>'Startup Cost')::float8                      startup_cost,
    (root->>'Total Cost')::float8                        total_cost,
    (root->>'Plan Rows')::float8                         plan_rows,
    join_family(join_node->>'Node Type') = m.family      method_ok,
    side_alias(join_node->'Plans'->0) = 's'
        and side_alias(join_node->'Plans'->1) = 'r'      leading_ok
from
    queries q,
    methods m,
    lateral explain_join_json(method_hint(q.qid, m.label, m.hint), q.query,
                              false) plan,
    lateral (select plan->0->'Plan') r0(root),
    lateral compared_join(plan, q.join_path) jn(join_node)
where (not m.plain_inner or q.distinct_inner)
  and (not m.memoize_inner or q.memoize_inner);

-- join_costs: for every (query, method) pair, run the hinted EXPLAIN ANALYZE,
-- then surface
--   * the root-node cost (what the planner compares, and what a LIMIT adjusts),
--   * the deterministic run-time work the plan actually did:
--       read_reqs    -- query-level "Storage Read Requests" (DocDB RPCs; the
--                       dominant latency factor and our execution-time proxy)
--       rows_scanned -- query-level "Storage Rows Scanned"
--       seeks, nexts -- query-level rocksdb seek / (next+prev) counters
--       work         -- nexts + seek_weight() * seeks: the storage-work key of
--                       the DISTINCT section (layout-sensitive, so it is
--                       printed through cost_mask and tolerance-ranked)
--       table_reads,
--       index_reads  -- read requests split by side, summed over scan nodes as
--                       (per-loop value * Actual Loops); these reconcile to
--                       read_reqs.
-- Wall-clock timings (Actual Total Time / Execution Time) are intentionally not
-- surfaced: they are non-deterministic and must not enter the expected output.
-- The plans are the same ones join_plans validated: planning is deterministic
-- and both views issue the identically hinted statement.
drop view if exists join_costs cascade;
create view join_costs as
select
    q.qid,
    q.descr,
    m.mid,
    m.label,
    (root->>'Startup Cost')::float8                      startup_cost,
    (root->>'Total Cost')::float8                        total_cost,
    (root->>'Plan Rows')::float8                         plan_rows,
    (root->>'Actual Rows')::float8                       actual_rows,
    coalesce((summary->>'Storage Read Requests')::float8, 0)        read_reqs,
    coalesce((summary->>'Storage Rows Scanned')::float8, 0)         rows_scanned,
    rk.seeks,
    rk.nexts,
    rk.nexts + seek_weight() * rk.seeks                  work,
    reads.table_reads,
    reads.index_reads
from
    queries q,
    methods m,
    lateral explain_join_json(method_hint(q.qid, m.label, m.hint),
                              q.query) plan,
    lateral (select plan->0)         s0(summary),
    lateral (select plan->0->'Plan') r0(root),
    lateral (
        select
            coalesce((summary->'Read Metrics'->>'Metric rocksdb_number_db_seek')::float8, 0)
                                                         seeks,
            coalesce((summary->'Read Metrics'->>'Metric rocksdb_number_db_next')::float8, 0)
                + coalesce((summary->'Read Metrics'->>'Metric rocksdb_number_db_prev')::float8, 0)
                                                         nexts
    ) rk,
    lateral (
        -- Sum read requests over every scan node (those carry "Relation Name"),
        -- scaling each per-loop counter by its Actual Loops to get plan totals.
        select
            coalesce(sum((n->>'Storage Table Read Requests')::float8
                * coalesce((n->>'Actual Loops')::float8, 1)), 0)::float8 table_reads,
            coalesce(sum((n->>'Storage Index Read Requests')::float8
                * coalesce((n->>'Actual Loops')::float8, 1)), 0)::float8 index_reads
        from jsonb_path_query(plan,
            'strict $.**{0 to last} ? (exists(@."Relation Name"))') n
    ) reads
where (not m.plain_inner or q.distinct_inner)
  and (not m.memoize_inner or q.memoize_inner);

-- distinct_join_ranks: the DISTINCT section's rankings over join_costs.
-- cost_rank as in the other sections; rt_rank by read_reqs, then by work
-- with a tolerance: ordered by (read_reqs, work), a method starts a new rank
-- when its read_reqs differ from the previous method's or its work exceeds
-- the previous method's by more than work_slack(); ties chain.
drop view if exists distinct_join_ranks cascade;
create view distinct_join_ranks as
with m as (
    select c.*,
           rank() over (partition by qid order by total_cost, startup_cost) cost_rank,
           lag(read_reqs) over w prev_reqs,
           lag(work) over w prev_work
    from join_costs c
    where qid in (select qid from queries where distinct_inner)
    window w as (partition by qid order by read_reqs, work, label)
)
select *,
       sum(case when prev_reqs is null
                  or read_reqs <> prev_reqs
                  or work > prev_work + work_slack(prev_work, read_reqs)
                then 1 else 0 end)
           over (partition by qid order by read_reqs, work, label
                 rows between unbounded preceding and current row) rt_rank
from m;

-- join_choice: the join method the planner picks when the hint fixes only the
-- join order (the query's leading_hint, no method), from a plain EXPLAIN.
-- Printed beside the rankings, it asserts the planner's own choice on data
-- whose fastest method is measured.  For the distinct_inner queries, '/p'
-- marks a choice whose inner is not a distinct index scan, as the '/p'
-- methods' inners are not.  For the memoize_inner queries, '/m' marks a
-- choice whose inner side is a Memoize node, as the 'NL/m' method has.
drop view if exists join_choice cascade;
create view join_choice as
select
    q.qid,
    join_family(jn.join_node->>'Node Type')
        || case when q.distinct_inner
                     and not jsonb_path_exists(jn.join_node->'Plans'->1,
                         'strict $.** ? (@."Node Type" starts with "Distinct")')
                then '/p' else '' end
        || case when q.memoize_inner
                     and jn.join_node->'Plans'->1->>'Node Type' = 'Memoize'
                then '/m' else '' end                    chosen
from
    queries q,
    lateral explain_join_json(q.leading_hint, q.query, false) plan,
    lateral compared_join(plan, q.join_path) jn(join_node);

------------------------------------------------------------------------------
-- Multi-column keys.
--
-- ce.s2 and ce.r2 are the key of yb.orig.bnl_cost_parity's 6xx section and
-- of yb.orig.bnl_inner_estimate's 3xxxx cases:
--   ce.s2 : ce.s's ids and z shuffle with the pair
--           (g, h) = ((id - 1) / 10 + 1, (id - 1) % 10 + 1), one pair per id.
--   ce.r2 : every (g, h) of the 128 x 128 grid, one row each, so g and h are
--           independent and each has 128 distinct values.  ce.r2C is its
--           colocated twin and ce.r2H holds the same rows under a hash primary
--           key.
-- An outer row has its inner row iff its g <= 128, that is iff id <= 1280.
--
-- ce.s3 and ce.r3 are the key of yb.orig.bnl_inner_estimate's 2xxxx cases:
--   ce.r3 : h unique over 1..12345 and g = (h - 1) % 16 + 1, so g follows
--           from h and has 16 values, and h has one row per value.  ce.r3C
--           is its colocated twin and ce.r3H holds the same rows under a hash
--           primary key.
--   ce.s3 : ce.s's ids and z shuffle with the (g, h) of ce.r3's row h = id, so
--           every outer row has its inner row.
--
-- ce.s4 and ce.r4 are the key of yb.orig.bnl_cost_parity's 7xx section, the
-- tables #19549 reports:
--   ce.r4 : (a, b) = (i / 100, i % 100) for the even i in 1..10000, 5000
--           rows.  ce.r4C is its colocated twin.
--   ce.s4 : the same pairs for the i in 1..10000 divisible by 3, 3333 rows,
--           so an outer row has its inner row iff its i is even, and the
--           outer read in key order feeds each batch consecutive inner keys.
--
-- ce.s5 and ce.r5 are the key of yb.orig.bnl_inner_estimate's 4xxxx cases:
--   ce.r5 : ce.r3's rows under the three-column key (g, h, m) with
--           m = (h - 1) % 4 + 1, so g and m both follow from h.
--   ce.s5 : the first 1024 ids with the (g, h, m) of ce.r5's row h = id.
------------------------------------------------------------------------------
drop table if exists ce.s2 cascade;
create table ce.s2 (
    id int,
    g int,
    h int,
    z int,
    primary key (id asc)
) with (colocation = on);
insert into ce.s2 select id, (id - 1) / 10 + 1, (id - 1) % 10 + 1, z from ce.s;
analyze ce.s2;

drop table if exists ce.r2 cascade;
create table ce.r2 (
    g int,
    h int,
    d int,
    primary key (g asc, h asc)
) with (colocation = off);
insert into ce.r2
    select g, h, g * 1000 + h
    from generate_series(1, 128) g, generate_series(1, 128) h;

create table ce.r2C (like ce.r2 including constraints including indexes)
    with (colocation = on);
insert into ce.r2C select * from ce.r2;

drop table if exists ce.r2H cascade;
create table ce.r2H (
    g int,
    h int,
    d int,
    primary key ((g, h) hash)
) with (colocation = off);
insert into ce.r2H select * from ce.r2;

analyze ce.r2;
analyze ce.r2C;
analyze ce.r2H;

drop table if exists ce.s3 cascade;
create table ce.s3 (
    id int,
    g int,
    h int,
    z int,
    primary key (id asc)
) with (colocation = on);
insert into ce.s3 select id, (id - 1) % 16 + 1, id, z from ce.s;
create index nonconcurrently on ce.s3 (z asc);
analyze ce.s3;

drop table if exists ce.r3 cascade;
create table ce.r3 (
    g int,
    h int,
    d int,
    primary key (g asc, h asc)
) with (colocation = off);
insert into ce.r3 select (h - 1) % 16 + 1, h, h from generate_series(1, 12345) h;

create table ce.r3C (like ce.r3 including constraints including indexes)
    with (colocation = on);
insert into ce.r3C select * from ce.r3;

drop table if exists ce.r3H cascade;
create table ce.r3H (
    g int,
    h int,
    d int,
    primary key ((g, h) hash)
) with (colocation = off);
insert into ce.r3H select * from ce.r3;

analyze ce.r3;
analyze ce.r3C;
analyze ce.r3H;

drop table if exists ce.s4 cascade;
create table ce.s4 (
    a int,
    b int,
    primary key (a asc, b asc)
) with (colocation = on);
insert into ce.s4
    select i / 100, i % 100 from generate_series(1, 10000) i where i % 3 = 0;
analyze ce.s4;

drop table if exists ce.r4 cascade;
create table ce.r4 (
    a int,
    b int,
    primary key (a asc, b asc)
) with (colocation = off);
insert into ce.r4
    select i / 100, i % 100 from generate_series(1, 10000) i where i % 2 = 0;

create table ce.r4C (like ce.r4 including constraints including indexes)
    with (colocation = on);
insert into ce.r4C select * from ce.r4;

analyze ce.r4;
analyze ce.r4C;

drop table if exists ce.s5 cascade;
create table ce.s5 (
    id int,
    g int,
    h int,
    m int,
    primary key (id asc)
) with (colocation = on);
insert into ce.s5
    select id, g, h, (h - 1) % 4 + 1 from ce.s3 where id <= 1024;
analyze ce.s5;

drop table if exists ce.r5 cascade;
create table ce.r5 (
    g int,
    h int,
    m int,
    d int,
    primary key (g asc, h asc, m asc)
) with (colocation = off);
insert into ce.r5 select g, h, (h - 1) % 4 + 1, d from ce.r3;
analyze ce.r5;

-- bnl_inner_queries: each query joins outer s to inner r on the key under
-- test and runs as a BNL at batch size bs.
drop table if exists bnl_inner_queries cascade;
create table bnl_inner_queries (qid int primary key, bs int not null,
                                descr text, query text);

-- Plan (and, with exec, run) a query as a BNL with s outer and r inner at
-- batch size bs; return the BNL's inner child.  set_config(..., true) keeps
-- the batch size to the current transaction, which covers both planning and
-- execution here.
drop function if exists bnl_inner_node cascade;
create function bnl_inner_node(bs int, query_sql text, exec boolean default true)
returns jsonb
language plpgsql as
$$
declare
    j jsonb;
begin
    perform set_config('yb_bnl_batch_size', bs::text, true);
    execute '/*+ Leading((s r)) YbBatchedNL(s r) */ '
        || 'explain (format json'
        || case when exec then ', analyze, debug, dist' else '' end
        || ') '
        || query_sql
    into j;
    return jsonb_path_query_first(
        j, 'strict $.**{0 to last} ? (@."Node Type" == "YB Batched Nested Loop")')
        ->'Plans'->1;
end;
$$;

-- An estimate fails when it is off from the measured value by more than 25%
-- of it and by more than one.  The defects the test targets are factors (2 and
-- more); 25% stays clear of the finer seek and next modeling that
-- yb.orig.seeknext_estimate checks at 5%, which on dense keys overcharges
-- seeks by 10% and nexts by 5%.
drop function if exists bnl_inner_verdict cascade;
create function bnl_inner_verdict(est float8, act float8) returns text
language sql immutable as
$$
    select case when abs(est - act) > 0.25 * greatest(1, act)
                     and abs(est - act) > 1
                then 'failed' else 'passed' end;
$$;

-- check_bnl_inner_estimates runs every bnl_inner_queries query and compares
-- its BNL inner scan's per-batch estimates with the measured per-batch values.
-- EXPLAIN reports a rescanned node's actuals as averages over its loops, and
-- the inner scan runs one loop per batch.  Compared: rows, read requests
-- (table plus index side, as check_roundtrip_estimates in
-- yb.orig.roundtrip_estimate_setup sums them), rocksdb seeks, and rocksdb
-- nexts plus prevs.
drop view if exists check_bnl_inner_estimates cascade;
create view check_bnl_inner_estimates as
select
    qid,
    bs,
    descr,
    batches,
    est_rows, act_rows,
    est_reqs, act_reqs,
    est_seeks, act_seeks,
    est_nexts, act_nexts,
    bnl_inner_verdict(est_rows, act_rows)   "Row Estimates",
    bnl_inner_verdict(est_reqs, act_reqs)   "Roundtrip Estimates",
    bnl_inner_verdict(est_seeks, act_seeks) "Seek Estimates",
    bnl_inner_verdict(est_nexts, act_nexts) "Next Estimates"
from (
    select
        q.qid,
        q.bs,
        q.descr,
        (n->>'Actual Loops')::float8                                     batches,
        (n->>'Plan Rows')::float8                                        est_rows,
        (n->>'Actual Rows')::float8                                      act_rows,
        coalesce((n->>'Estimated Table Roundtrips')::float8, 0)
            + coalesce((n->>'Estimated Index Roundtrips')::float8, 0)    est_reqs,
        coalesce((n->>'Storage Table Read Requests')::float8, 0)
            + coalesce((n->>'Storage Index Read Requests')::float8, 0)   act_reqs,
        (n->>'Estimated Seeks')::float8                                  est_seeks,
        coalesce((n->'Read Metrics'->>'Metric rocksdb_number_db_seek')::float8, 0)
                                                                         act_seeks,
        (n->>'Estimated Nexts')::float8
            + coalesce((n->>'Estimated Prevs')::float8, 0)               est_nexts,
        coalesce((n->'Read Metrics'->>'Metric rocksdb_number_db_next')::float8, 0)
            + coalesce((n->'Read Metrics'->>'Metric rocksdb_number_db_prev')::float8, 0)
                                                                         act_nexts
    from
        bnl_inner_queries q,
        lateral bnl_inner_node(q.bs, q.query) n
) v;
