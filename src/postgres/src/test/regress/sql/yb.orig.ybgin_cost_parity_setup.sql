-- Create database objects used by the ybgin cost parity tests.
--
-- yb.orig.ybgin_cost_parity compares the planner's cost estimates for a
-- single-table query run with each of the scans that can serve it: an index
-- scan of a ybgin index, an index scan of an LSM index and a sequential scan.
-- It ranks the scans by cost and by the work each one does (see its header).
-- yb.orig.ybgin_join_cost_parity does the same for a join to that table, run
-- with each pair of a join method and a scan.
set client_min_messages to 'warning';

drop database if exists ybgin_cost_parity_test with (force);
-- Colocated database so we can exercise both a non-colocated table (d) and a
-- colocated one (dC).
create database ybgin_cost_parity_test with colocation = true;
-- Turn the non-deterministic-field guard OFF so EXPLAIN (DEBUG, DIST) emits
-- the storage read-request and rows-scanned counters we compare against the
-- cost ranking.  The compared counters are deterministic; wall-clock timings
-- are not and are never printed.
alter database ybgin_cost_parity_test set yb_explain_hide_non_deterministic_fields = off;
alter database ybgin_cost_parity_test set yb_enable_cbo = on;
-- Keep plan shapes stable: every scan is serial.
alter database ybgin_cost_parity_test set max_parallel_workers_per_gather = 0;
-- The join methods are ranked by cost alone.
alter database ybgin_cost_parity_test set yb_prefer_bnl = false;
-- A nested loop runs its inner side for every outer row (see join_methods).
alter database ybgin_cost_parity_test set enable_memoize = off;

\c ybgin_cost_parity_test
set client_min_messages to 'warning';

create extension pg_trgm;

------------------------------------------------------------------------------
-- Table d: 10000 rows, each column a function of id so that the rows a
-- predicate returns are known.
--   id    : primary key, 1..10000.
--   org   : id % 100, 100 rows per value.
--   flag  : 1 for the two ids in three that 3 does not divide, else 0.
--   code  : the id as eight digits, unique.  Every code starts with '0'.
--   word  : three syllables out of sixteen, chosen by the base-16 digits of
--           id, lowest first.  Each syllable has its own first letter, so one
--           word in sixteen starts with a given letter.
--   j     : {"id": id, "org": org, "type": 'b' where 5 divides id else 'a'},
--           plus "rare": true where 100 divides id.
--   tags  : {1, 2 where flag = 1 else 3, 10 + org, 100000 + id}.
--   v     : the lexemes 'all', 'org<org>' and 'id<id>'.
--   pad   : filler that makes a row about 300 bytes wide.
-- dC is its colocated twin.
--
-- Each column that the queries filter on has an LSM index, a ybgin index, or
-- both; j has a ybgin index of each of its two operator classes, and tags
-- has a second ybgin index, a partial one that holds the rows of org 22.
------------------------------------------------------------------------------
create table d (
    id int,
    org int,
    flag int,
    code text collate "C",
    word text collate "C",
    j jsonb,
    tags int[],
    v tsvector,
    pad char(200),
    primary key (id asc)
) with (colocation = off);

insert into d
select
    i,
    i % 100,
    case when i % 3 = 0 then 0 else 1 end,
    lpad(i::text, 8, '0'),
    s[1 + i % 16] || s[1 + (i / 16) % 16] || s[1 + (i / 256) % 16],
    jsonb_build_object('id', i, 'org', i % 100,
                       'type', case when i % 5 = 0 then 'b' else 'a' end)
        || case when i % 100 = 0 then '{"rare": true}'::jsonb
                else '{}'::jsonb end,
    array[1, case when i % 3 = 0 then 3 else 2 end, 10 + i % 100, 100000 + i],
    to_tsvector('simple', 'all org' || (i % 100) || ' id' || i),
    lpad(md5(i::text), 200, '#')
from generate_series(1, 10000) i,
     (select array['ba', 'ke', 'lo', 'mi', 'nu', 'po', 'ra', 'se',
                   'ti', 'vo', 'wa', 'xe', 'yo', 'zu', 'da', 'fi'] s) syl;

create table dC (like d including constraints, primary key (id asc))
    with (colocation = on);
insert into dC select * from d;

create index nonconcurrently d_org on d (org asc);
create index nonconcurrently d_flag on d (flag asc);
create unique index nonconcurrently d_code on d (code asc);
create index nonconcurrently d_word on d (word asc);
create index nonconcurrently d_code_trgm on d using ybgin (code gin_trgm_ops);
create index nonconcurrently d_word_trgm on d using ybgin (word gin_trgm_ops);
create index nonconcurrently d_j on d using ybgin (j);
create index nonconcurrently d_j_path on d using ybgin (j jsonb_path_ops);
create index nonconcurrently d_tags on d using ybgin (tags);
create index nonconcurrently d_tags_org22 on d using ybgin (tags)
    where org = 22;
create index nonconcurrently d_v on d using ybgin (v);

create index nonconcurrently dc_org on dC (org asc);
create index nonconcurrently dc_flag on dC (flag asc);
create unique index nonconcurrently dc_code on dC (code asc);
create index nonconcurrently dc_word on dC (word asc);
create index nonconcurrently dc_code_trgm on dC using ybgin (code gin_trgm_ops);
create index nonconcurrently dc_word_trgm on dC using ybgin (word gin_trgm_ops);
create index nonconcurrently dc_j on dC using ybgin (j);
create index nonconcurrently dc_j_path on dC using ybgin (j jsonb_path_ops);
create index nonconcurrently dc_tags on dC using ybgin (tags);
create index nonconcurrently dc_tags_org22 on dC using ybgin (tags)
    where org = 22;
create index nonconcurrently dc_v on dC using ybgin (v);

analyze d;
analyze dC;

------------------------------------------------------------------------------
-- Driver framework.
--
-- queries : single-table queries on d or dC, aliased t, WITHOUT a scan hint.
--           prefix is the prefix of the table's index names, and labels the
--           methods the query is run with: the scans that one of its
--           predicates makes possible.
-- methods : the scans, each pinned by a hint that explain_scan_json()
--           prepends.  '@P@' in a hint stands for the query's prefix, and
--           idx is the index name without the prefix, or null for the
--           sequential scan.
------------------------------------------------------------------------------
create table queries (qid int primary key, descr text, query text,
                      prefix text not null, labels text[] not null);

create table methods (label text primary key, hint text not null, idx text);
insert into methods values
    ('seq',       'SeqScan(t)',                 null),
    ('lsm_org',   'IndexScan(t @P@_org)',       'org'),
    ('lsm_flag',  'IndexScan(t @P@_flag)',      'flag'),
    ('lsm_code',  'IndexScan(t @P@_code)',      'code'),
    ('lsm_word',  'IndexScan(t @P@_word)',      'word'),
    ('gin_code',  'IndexScan(t @P@_code_trgm)', 'code_trgm'),
    ('gin_word',  'IndexScan(t @P@_word_trgm)', 'word_trgm'),
    ('gin_j',     'IndexScan(t @P@_j)',         'j'),
    ('gin_jpath', 'IndexScan(t @P@_j_path)',    'j_path'),
    ('gin_tags',  'IndexScan(t @P@_tags)',      'tags'),
    ('gin_tags_org22', 'IndexScan(t @P@_tags_org22)', 'tags_org22'),
    ('gin_v',     'IndexScan(t @P@_v)',         'v');

-- Run a single query under EXPLAIN (FORMAT JSON) with the supplied hint
-- comment, or with none when hint is null, and return the plan tree.  With
-- exec (the default) the query is executed (ANALYZE, DEBUG, DIST, SUMMARY
-- ON): SUMMARY ON adds the query-level "Storage Read Requests" and "Storage
-- Rows Scanned".  With exec = false the query is only planned.
-- The hint MUST precede EXPLAIN so pg_hint_plan reads it.
create function explain_scan_json(hint text, query_sql text,
                                  exec boolean default true)
returns jsonb
language plpgsql as
$$
declare
    j jsonb;
begin
    execute coalesce('/*+ ' || hint || ' */ ', '')
        || 'explain (format json'
        || case when exec then ', analyze, debug, dist, summary on' else '' end
        || ') '
        || query_sql
    into j;
    return j;
end;
$$;

-- The method label of a plan's scan node: the method whose index the node
-- scans, 'seq' for a sequential scan, and otherwise the node type.
create function scan_label(prefix text, node jsonb) returns text
language sql stable as
$$
    select coalesce(
        (select m.label from methods m
         where node->>'Node Type' = 'Index Scan'
           and node->>'Index Name' = prefix || '_' || m.idx),
        case when node->>'Node Type' = 'Seq Scan' then 'seq'
             else node->>'Node Type' end);
$$;

-- Mask a cost as one '#' per integer digit (fraction dropped), so that the
-- test output shows each plan's magnitude and the cost ranking without
-- pinning cost numbers.
create function cost_mask(c float8) returns text
language sql immutable as
$$
    select repeat('#', length(trunc(abs(c))::bigint::text));
$$;

-- Join ranked method labels into one string, with labels that TIE on the
-- ranking keys joined by '=' instead of ' '.  Both arrays must be ordered by
-- (rank, label).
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
create function rank_consistent(a bigint[], b bigint[]) returns boolean
language sql immutable as
$$
    select not exists (
        select 1
        from generate_subscripts(a, 1) i, generate_subscripts(a, 1) j
        where a[i] < a[j] and b[i] > b[j]);
$$;

-- scan_plans: the scan node each (query, method) pair plans to, from a plain
-- EXPLAIN, so nothing is executed.  Feeds the up-front plan validation
-- (method_ok), so hint failures surface without paying a run of every pair.
create view scan_plans as
select
    q.qid,
    q.descr,
    m.label,
    root->>'Node Type'                                   node_type,
    root->>'Index Name'                                  index_name,
    scan_label(q.prefix, root) = m.label                 method_ok
from
    queries q,
    methods m,
    lateral explain_scan_json(replace(m.hint, '@P@', q.prefix), q.query,
                              false) plan,
    lateral (select plan->0->'Plan') r0(root)
where m.label = any (q.labels);

-- scan_costs: for every (query, method) pair, run the hinted EXPLAIN ANALYZE,
-- then surface
--   * the scan node's cost and row estimate,
--   * the scan node's estimates of its work:
--       est_read_reqs    "Estimated Table Roundtrips" plus "Estimated Index
--                        Roundtrips"
--       est_nexts        "Estimated Nexts"
--   * the deterministic run-time work the scan did:
--       rows_scanned     query-level "Storage Rows Scanned": the rows read
--                        from the table and, for an index scan, from the
--                        index
--       read_reqs        query-level "Storage Read Requests"
--       recheck_removed  the scan node's "Rows Removed by Index Recheck":
--                        rows that the table returned to an index scan and
--                        that failed its index condition
-- Wall-clock timings are intentionally not surfaced.  The plans are the same
-- ones scan_plans validated: planning is deterministic and both views issue
-- the identically hinted statement.
create view scan_costs as
select
    q.qid,
    q.descr,
    m.label,
    (root->>'Startup Cost')::float8                      startup_cost,
    (root->>'Total Cost')::float8                        total_cost,
    (root->>'Plan Rows')::float8                         plan_rows,
    (root->>'Actual Rows')::float8                       actual_rows,
    coalesce((root->>'Estimated Table Roundtrips')::float8, 0) +
        coalesce((root->>'Estimated Index Roundtrips')::float8, 0)
                                                         est_read_reqs,
    coalesce((root->>'Estimated Nexts')::float8, 0)      est_nexts,
    coalesce((summary->>'Storage Rows Scanned')::float8, 0)   rows_scanned,
    coalesce((summary->>'Storage Read Requests')::float8, 0)  read_reqs,
    coalesce((root->>'Rows Removed by Index Recheck')::float8, 0)
                                                         recheck_removed
from
    queries q,
    methods m,
    lateral explain_scan_json(replace(m.hint, '@P@', q.prefix), q.query) plan,
    lateral (select plan->0)         s0(summary),
    lateral (select plan->0->'Plan') r0(root)
where m.label = any (q.labels);

-- costs: scan_costs as of one run, which the test fills, so that every report
-- reads the same executions.
create table costs as select * from scan_costs with no data;

-- scan_choice: the scan the planner picks without a hint, from a plain
-- EXPLAIN.
create view scan_choice as
select
    q.qid,
    scan_label(q.prefix, root)                           chosen
from
    queries q,
    lateral explain_scan_json(null, q.query, false) plan,
    lateral (select plan->0->'Plan') r0(root);

------------------------------------------------------------------------------
-- Join framework, for yb.orig.ybgin_join_cost_parity.
--
-- o is the outer table of every join.  It has 50 rows, one for every 197th
-- row of d, and each column holds a value that finds that row, or the rows
-- that share its word, through an index of d:
--   id, org, code, word : as in d.
--   jdoc    : {"id": id}.
--   tags_u  : {100000 + id}, the element that only this row has.
--   tags_cu : {1, 100000 + id}: the element that every row has comes first.
--   tags_m  : by id % 3: {3}, which a third of the rows of o have and which
--             one row of d in three contains; NULL; or {2, 100000 + id},
--             whose first element two rows of d in three have.
--   tq_cu   : 'all & id<id>', and
--   tq_uc   : 'id<id> & all': the lexeme that every row has and the one
--             that only this row has, in either order.
--   tq_up   : 'id<id> & org:*': the lexeme that only this row has, and a
--             prefix that one lexeme of every row begins with.
--   tag     : 100000 + id.  The statistics o_one_tag are on the expression
--             array[1, tag], which builds the value of tags_cu.
------------------------------------------------------------------------------
create table o (
    id int,
    org int,
    code text collate "C",
    word text collate "C",
    jdoc jsonb,
    tags_u int[],
    tags_cu int[],
    tags_m int[],
    tq_cu tsquery,
    tq_uc tsquery,
    tq_up tsquery,
    tag int,
    primary key (id asc)
);

insert into o
select id, org, code, word, jsonb_build_object('id', id),
       array[100000 + id], array[1, 100000 + id],
       case id % 3 when 0 then array[3] when 2 then array[2, 100000 + id] end,
       ('all & id' || id)::tsquery, ('id' || id || ' & all')::tsquery,
       ('id' || id || ' & org:*')::tsquery,
       100000 + id
from d
where id % 197 = 0;

create statistics o_one_tag on (array[1, tag]) from o;
analyze o;

------------------------------------------------------------------------------
-- join_queries : joins of o to d or dC, aliased t, WITHOUT a hint.  prefix
--                and labels are as in queries.  rows_first is the order of
--                the two work counters that rank the query's methods (see
--                the test's header).  whole_probes is whether every row of
--                o probes t and every probe reads all of its rows: the
--                query has no LIMIT and no probe stops at its first match.
-- join_methods : a join method (bnl, nl or hj) with o as the outer side and
--                one of the scans of methods for t, pinned by hints.  The
--                label is the join's, then the scan's.  The hints of a
--                nested loop rule out a Memoize that caches the rows of
--                the scan of t, which a NestLoop hint allows whatever
--                enable_memoize is.
------------------------------------------------------------------------------
create table join_queries (qid int primary key, descr text, query text,
                           prefix text not null, labels text[] not null,
                           rows_first boolean not null,
                           whole_probes boolean not null);

create table join_methods (label text primary key, hint text not null);
insert into join_methods
select j.label || '_' || m.label,
       'Leading((o t)) ' || j.hint || ' ' || m.hint
from (values ('bnl', 'YbBatchedNL(o t)'),
             ('nl',  'NestLoop(o t) NoMemoize(o t)'),
             ('hj',  'HashJoin(o t)')) j(label, hint),
     methods m;

-- The method label of a join plan: the join node's method, then the label of
-- the scan of t.  A plan that does not have t on the inner side of the join
-- gets no method's label.
create function join_label(prefix text, plan jsonb) returns text
language sql stable as
$$
    select case
               when not jsonb_path_exists(
                        j->'Plans'->1, 'strict $.** ? (@."Alias" == "t")')
                   then 't is not the inner side: '
               else ''
           end
        || case j->>'Node Type'
               when 'YB Batched Nested Loop' then 'bnl'
               when 'Nested Loop'            then 'nl'
               when 'Hash Join'              then 'hj'
               else coalesce(j->>'Node Type', 'no join')
           end
        || '_' || scan_label(prefix, t)
    from jsonb_path_query_first(
             plan, 'strict $.** ? (exists(@."Join Type"))') j,
         jsonb_path_query_first(
             plan, 'strict $.** ? (@."Alias" == "t")') t;
$$;

-- join_plans: the plan each (query, method) pair plans to, from a plain
-- EXPLAIN, so nothing is executed.  Feeds the up-front plan validation
-- (method_ok).
create view join_plans as
select
    q.qid,
    q.descr,
    m.label,
    join_label(q.prefix, plan)                           planned,
    join_label(q.prefix, plan) = m.label                 method_ok
from
    join_queries q,
    join_methods m,
    lateral explain_scan_json(replace(m.hint, '@P@', q.prefix), q.query,
                              false) plan
where m.label = any (q.labels);

-- join_costs: for every (query, method) pair, run the hinted EXPLAIN ANALYZE,
-- then surface
--   * the plan's cost,
--   * the deterministic run-time work the plan did (rows_scanned and
--     read_reqs, as in scan_costs),
--   * of the scan of t: est_nexts, its estimate of the rows that one probe
--     reads ("Estimated Nexts"), and probes, the times that it ran,
--   * outer_rows, the rows that the scan of o returned.
-- Wall-clock timings are intentionally not surfaced.
create view join_costs as
select
    q.qid,
    q.descr,
    m.label,
    (root->>'Startup Cost')::float8                      startup_cost,
    (root->>'Total Cost')::float8                        total_cost,
    (root->>'Actual Rows')::float8                       actual_rows,
    coalesce((summary->>'Storage Rows Scanned')::float8, 0)   rows_scanned,
    coalesce((summary->>'Storage Read Requests')::float8, 0)  read_reqs,
    coalesce((t->>'Estimated Nexts')::float8, 0)         est_nexts,
    (t->>'Actual Loops')::float8                         probes,
    (o->>'Actual Rows')::float8                          outer_rows
from
    join_queries q,
    join_methods m,
    lateral explain_scan_json(replace(m.hint, '@P@', q.prefix), q.query) plan,
    lateral (select plan->0, plan->0->'Plan') s0(summary, root),
    lateral (
        select jsonb_path_query_first(
                   root, 'strict $.** ? (@."Alias" == "t")'),
               jsonb_path_query_first(
                   root, 'strict $.** ? (@."Alias" == "o")')
    ) n(t, o)
where m.label = any (q.labels);

-- jcosts: join_costs as of one run, which the test fills, so that every
-- report reads the same executions.
create table jcosts as select * from join_costs with no data;

-- join_ranks: jcosts with each method's rank among the methods of its query,
-- by cost and by work.  The work counters are compared in the order that the
-- query's rows_first gives.
create view join_ranks as
select
    c.*,
    rank() over (partition by c.qid
                 order by c.total_cost, c.startup_cost)  cost_rank,
    rank() over (partition by c.qid
                 order by case when q.rows_first then c.rows_scanned
                               else c.read_reqs end,
                          case when q.rows_first then c.read_reqs
                               else c.rows_scanned end)  rt_rank
from jcosts c join join_queries q using (qid);

-- join_choice: the method the planner picks when the hint fixes only the
-- join order, from a plain EXPLAIN.
create view join_choice as
select
    q.qid,
    join_label(q.prefix, plan)                           chosen
from
    join_queries q,
    lateral explain_scan_json('Leading((o t))', q.query, false) plan;
