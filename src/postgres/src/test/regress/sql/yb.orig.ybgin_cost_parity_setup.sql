-- Create database objects used by the ybgin cost parity test.
--
-- The parity test compares the planner's cost estimates for a single-table
-- query run with each of the scans that can serve it: an index scan of a
-- ybgin index, an index scan of an LSM index and a sequential scan.  It ranks
-- the scans by cost and by the work each one does (see the header of
-- yb.orig.ybgin_cost_parity.sql).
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
-- Keep plan shapes stable: every plan is one serial scan.
alter database ybgin_cost_parity_test set max_parallel_workers_per_gather = 0;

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
