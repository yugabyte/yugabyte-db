-- Check the planner's choice between the serial plan and the parallel plan of
-- a query against the work that each of the two plans does when it runs.
--
-- Each query is run with its cheapest serial plan
-- (max_parallel_workers_per_gather = 0) and with the plan that the planner
-- makes under yb_test_force_parallel = prefer, which has a Gather.  Neither
-- setting changes a cost.
--
-- The plan that runs faster is determined from the counters that
-- EXPLAIN (ANALYZE, DIST, DEBUG) prints for the two runs, not from their
-- times, which depend on the machine and on its load.  plan_work() converts
-- the counters of a plan to milliseconds with fixed weights; its comment has
-- the weights and how they were measured.  A plan is the faster one when the
-- other plan's work is more than work_tie_band() times its own.  Otherwise
-- the two plans tie, and either choice of the planner is right.
--
-- The report prints the faster plan of each query and whether the planner
-- chooses it.  The report does not change when a change of the cost model
-- moves the planner's choice between two plans that tie.
--
-- The last section checks, without running a query, that the planner divides
-- the work of a parallel index scan among no more executors (the workers and
-- the leader of a Gather) than the scan has parallel ranges.

SET client_min_messages = 'warning';

DROP DATABASE IF EXISTS colocated_db WITH (force);

CREATE DATABASE colocated_db WITH colocation = on;

ALTER DATABASE colocated_db SET yb_enable_optimizer_statistics = on;
ALTER DATABASE colocated_db SET yb_enable_base_scans_cost_model = on;
ALTER DATABASE colocated_db SET yb_fetch_row_limit = 0;
ALTER DATABASE colocated_db SET yb_fetch_size_limit = '1MB';
ALTER DATABASE colocated_db SET yb_parallel_range_rows = 10000;
ALTER DATABASE colocated_db SET yb_parallel_range_size = '1MB';

\c colocated_db

SET client_min_messages = 'warning';

-- Create a table with the same value appearing 100 times each in column
-- k1, k2 and k3.  Each column's values are independently shuffled to
-- prevent correlations between columns or with the indexes.

-- A colocated database gives each relation a random colocation ID, and the
-- IDs order the relations in the tablet.  Give t1m and its index fixed IDs,
-- between those of two one-row tables, so that every run scans the same
-- layout and neither relation begins or ends the tablet.

CREATE TABLE tablet_first (k int PRIMARY KEY) WITH (colocation_id = 16384);
CREATE TABLE tablet_last (k int PRIMARY KEY)
    WITH (colocation_id = 4294967295);
INSERT INTO tablet_first VALUES (1);
INSERT INTO tablet_last VALUES (1);

CREATE TABLE t1m (id int, k1 int, k2 int, k3 int, v char(1536),
    PRIMARY KEY (id ASC)) WITH (COLOCATION = on, colocation_id = 20001);

CREATE INDEX NONCONCURRENTLY t1m_k1k2k3 ON t1m (k1 ASC, k2 ASC, k3 ASC)
    WITH (colocation_id = 20002);


-- To avoid temporary file limit error, store shuffled column values in separate
-- temp tables first then join them together.

CREATE TEMPORARY TABLE tmp1 (id int, v int, PRIMARY KEY (id));
CREATE TEMPORARY TABLE tmp2 (id int, v int, PRIMARY KEY (id));
CREATE TEMPORARY TABLE tmp3 (id int, v int, PRIMARY KEY (id));

SELECT setseed(0.777);

SET work_mem = '256MB';

-- k1, k2, k3: Each distinct value repeats 100 times each
INSERT INTO tmp1
  SELECT row_number() OVER (ORDER BY random()) AS id,
         i % (1000000 / 100) + 1 AS v FROM generate_series(1, 1000000) i;

INSERT INTO tmp2
  SELECT row_number() OVER (ORDER BY random()) AS id,
         i % (1000000 / 100) + 1 AS v FROM generate_series(1, 1000000) i;

INSERT INTO tmp3
  SELECT row_number() OVER (ORDER BY random()) AS id,
         i % (1000000 / 100) + 1 AS v FROM generate_series(1, 1000000) i;

ANALYZE tmp1, tmp2, tmp3;

-- Load t1m non-transactionally; the provisional records the transactional path
-- writes for this much data exhaust the test cluster's tserver memory limit,
-- which then gets the ANALYZE below rejected for memory pressure.
SET yb_disable_transactional_writes = true;

/*+
  Leading(((tmp1 tmp2) tmp3))
  MergeJoin(tmp1 tmp2)
  MergeJoin(tmp1 tmp2 tmp3)
*/
INSERT INTO t1m
  SELECT row_number() OVER (), tmp1.v, tmp2.v, tmp3.v,
      lpad(sha512((tmp1.v#tmp2.v#tmp3.v)::bpchar::bytea)::bpchar, 1536, '-')
  FROM tmp1 JOIN tmp2 USING (id) JOIN tmp3 USING(id);

SET yb_disable_transactional_writes = false;

ALTER TABLE t1m ALTER COLUMN k1 SET STATISTICS 500;
ALTER TABLE t1m ALTER COLUMN k2 SET STATISTICS 500;
ALTER TABLE t1m ALTER COLUMN k3 SET STATISTICS 500;

ANALYZE t1m;

-- Run the queries in a new session, so that the load's work_mem and
-- temporary tables do not reach them.
\c colocated_db
set client_min_messages to 'warning';
-- Print the storage counters that plan_work() reads.
set yb_explain_hide_non_deterministic_fields = off;
-- The 4xx queries join t1m to itself by its primary key.  Keep the planner
-- from replacing the join with one scan.
set enable_self_join_elimination = off;

create temp table parity_queries (qid int primary key, descr text,
                                  query text, hint text not null default '');

-- Plan a query with a hint, and with exec also run it, under
-- EXPLAIN (FORMAT JSON), and return the plan tree.  DIST and DEBUG add the
-- storage counters of each node.  The hint precedes EXPLAIN so that
-- pg_hint_plan reads it; an empty hint adds no hint comment.
create function parity_explain(hint text, query_sql text, exec boolean)
returns jsonb
language plpgsql as
$$
declare
    j jsonb;
begin
    execute case when hint = '' then '' else '/*+ ' || hint || ' */ ' end
        || 'explain (format json'
        || case when exec then ', analyze, dist, debug' else '' end
        || ') ' || query_sql
    into j;
    return j -> 0 -> 'Plan';
end;
$$;

-- Work of a plan in milliseconds, as a stand-in for the time of its run.
--
-- A scan's work is the weighted sum of five counters of its node:
--   0.0023   for each seek in DocDB
--   0.00016  for each next in DocDB
--   0.13     for each megabyte that DocDB read
--   0.13     for each read request
--   1.2      for each megabyte that DocDB returned (rows returned times
--            "Estimated Docdb Result Width", since EXPLAIN does not print
--            the size of the responses)
-- EXPLAIN prints a node's counters as the mean of its loops, so the node's
-- work is the sum times the loops.
--
-- The executors of a Gather share the work of the Gather's input, and a
-- Gather whose parent reads all of its rows returns the last row when the
-- last executor finishes.  The input thus counts as one executor's share,
-- which was measured at 1.4 times an equal share.  The share is not taken
-- from the rows of each worker, which change from run to run, so the work is
-- too low when fewer executors than the Gather has do most of the input's
-- work.
-- Launching the workers adds 14 for the Gather and 1.5 for each worker
-- launched.
--
-- The weights are a least-squares fit to the times of 41 pairs of plans on
-- t1m, on a single-node cluster.  In later runs of the plans of this test,
-- no query had one plan as the faster one by work and the other plan as the
-- faster one by time; architecture/design/ysql-parallel-plan-choice-test.md
-- has the comparison.  The weights hold for the fetch limits that this
-- database sets.
create function plan_work(node jsonb, executors int default 1) returns float8
language plpgsql immutable as
$$
declare
    metrics jsonb := coalesce(node -> 'Read Metrics', '{}');
    child jsonb;
    w float8;
    input_executors int := executors;
begin
    w := (node ->> 'Actual Loops')::float8 / executors
        * case when executors > 1 then 1.4 else 1.0 end
        * (0.0023 * coalesce(
                (metrics ->> 'Metric rocksdb_number_db_seek')::float8, 0)
           + 0.00016 * coalesce(
                (metrics ->> 'Metric rocksdb_number_db_next')::float8, 0)
           + 0.13 * coalesce(
                (metrics ->> 'Metric rocksdb_iter_bytes_read')::float8, 0)
                / 1000000
           + 0.13 * (coalesce(
                (node ->> 'Storage Table Read Requests')::float8, 0)
                + coalesce(
                (node ->> 'Storage Index Read Requests')::float8, 0))
           + 1.2 * ((node ->> 'Actual Rows')::float8
                + coalesce(
                (node ->> 'Rows Removed by Filter')::float8, 0)
                + coalesce(
                (node ->> 'Rows Removed by Index Recheck')::float8, 0))
                * coalesce(
                (node ->> 'Estimated Docdb Result Width')::float8, 0)
                / 1000000);
    if node ->> 'Node Type' in ('Gather', 'Gather Merge') then
        input_executors := (node ->> 'Workers Launched')::int + 1;
        w := w + 14 + 1.5 * (node ->> 'Workers Launched')::int;
    end if;
    for child in select jsonb_array_elements(coalesce(node -> 'Plans', '[]'))
    loop
        w := w + plan_work(child, input_executors);
    end loop;
    return w;
end;
$$;

-- Two plans tie when neither does more than this many times the work of the
-- other.  The band covers the error of plan_work() in the ratio of two plans
-- of one query.
create function work_tie_band() returns float8
language sql immutable as
$$
    select 1.5::float8;
$$;

-- Number of Gather and Gather Merge nodes of a plan, and of those that
-- launched fewer workers than planned.
create function gather_count(node jsonb, short_only boolean default false)
returns int
language sql immutable as
$$
    select count(*)::int
    from jsonb_path_query(node, 'strict $.** ? (@."Workers Planned" != null)') g
    where not short_only
        or (g ->> 'Workers Launched')::int < (g ->> 'Workers Planned')::int;
$$;

-- t1m has 1,000,000 rows of about 1.6kB.  Each value of k1, of k2 and of k3
-- is in 100 rows, and the three columns are not correlated with each other
-- or with id.  The index t1m_k1k2k3 is on (k1, k2, k3).
--
-- 1xx: one scan by the primary key or by the index, by the number of rows
--      and the columns that the query returns.
insert into parity_queries (qid, descr, query) values
    (101, 'pk range, 100 rows, all columns',
     'select id, k1, k2, k3, length(v) from t1m t where id between 499951 and 500050'),
    (102, 'pk range, 400 rows, all columns',
     'select id, k1, k2, k3, length(v) from t1m t where id between 499801 and 500200'),
    (103, 'pk range, 100 rows, key columns',
     'select k1, k2, k3 from t1m t where id between 499951 and 500050'),
    (104, 'pk range, 400 rows, key columns',
     'select k1, k2, k3 from t1m t where id between 499801 and 500200'),
    (105, 'pk range, 20,000 rows, key columns',
     'select k1, k2, k3 from t1m t where id between 490001 and 510000'),
    (106, 'pk range, 70,000 rows, key columns',
     'select k1, k2, k3 from t1m t where id between 465001 and 535000'),
    (107, 'pk range, 20,000 rows, no column',
     'select 0 from t1m t where id between 490001 and 510000'),
    (108, 'pk range, 100,000 rows, no column',
     'select 0 from t1m t where id between 450001 and 550000'),
    (109, 'pk range, 600,000 rows, no column',
     'select 0 from t1m t where id between 200001 and 800000'),
    (110, 'index only, k1 = 1 value, 100 rows',
     'select k1, k2, k3 from t1m t where k1 = 5000'),
    (111, 'index only, k1 range of 4 values, 400 rows',
     'select k1, k2, k3 from t1m t where k1 between 4999 and 5002'),
    (112, 'index only, k3 range, 40,000 of 1,000,000 index rows',
     'select k1, k2, k3 from t1m t where k3 between 4801 and 5200'),
    (113, 'index, k1 range of 20 values, 2,000 rows, all columns',
     'select id, k1, k2, k3, length(v) from t1m t where k1 between 4991 and 5010'),
    (114, 'index, k1 range of 700 values, 70,000 rows, all columns',
     'select id, k1, k2, k3, length(v) from t1m t where k1 between 4651 and 5350'),
    (115, 'index, k1 range of 1,000 values, 100,000 rows, all columns',
     'select id, k1, k2, k3, length(v) from t1m t where k1 between 4501 and 5500'),
    (116, 'index, k2 range of 500 values, 50,000 rows, all columns',
     'select id, k1, k2, k3, length(v) from t1m t where k2 between 4751 and 5250'),
    (117, 'index, k2 range of 1,000 values, 100,000 rows, all columns',
     'select id, k1, k2, k3, length(v) from t1m t where k2 between 4501 and 5500');

insert into parity_queries (qid, descr, query)
select 118, 'index, k1 in 100 adjacent values, 10,000 rows, all columns',
    'select id, k1, k2, k3, length(v) from t1m t where k1 in ('
    || string_agg(g::text, ', ' order by g) || ')'
from generate_series(5001, 5100) g;

insert into parity_queries (qid, descr, query)
select 119, 'index, k1 in 100 values 100 apart, 10,000 rows, all columns',
    'select id, k1, k2, k3, length(v) from t1m t where k1 in ('
    || string_agg(g::text, ', ' order by g) || ')'
from generate_series(50, 9950, 100) g;

-- 2xx: a scan of the whole table or index.
insert into parity_queries (qid, descr, query) values
    (201, 'whole table, 2 columns',
     'select id, k1 from t1m t'),
    (202, 'whole table, all columns',
     'select id, k1, k2, k3, length(v) from t1m t'),
    (203, 'whole table, all columns, in pk order',
     'select id, k1, k2, k3, length(v) from t1m t order by id'),
    (204, 'whole table, all columns, sorted by k3',
     'select k1, k2, k3, length(v) from t1m t where k1 >= 1000 order by k3'),
    (205, 'whole index, key columns',
     'select k1, k2, k3 from t1m t'),
    (206, 'whole index, no column',
     'select 0 from t1m t');

-- 3xx: an aggregate of a UNION ALL of four scans.
insert into parity_queries (qid, descr, query) values
    (301, 'union all of 4 scans of 10 to 5,000 rows, key columns',
     'select k1, k2, k3, count(*) from ('
     ' select id, k1, k2, k3 from t1m t1 where id between 499996 and 500005'
     ' union all select -1, k1, k2, k3 from t1m t2 where k1 <= 50'
     ' union all select -2, k1, k2, k3 from t1m t3'
     '  where k1 in (100, 200, 1000, 2000, 5000, 8000)'
     ' union all select -3, k1, k2, k3 from t1m t4'
     '  where k1 in (1000, 3000, 5000, 6000, 7000)) v'
     ' group by k1, k2, k3 order by k1, k2, k3'),
    (302, 'union all of 4 scans, 2 of them of the whole index',
     'select k1, k2, k3, count(*) from ('
     ' select id, k1, k2, k3 from t1m t1 where id between 499996 and 500005'
     ' union all select -1, k1, k2, k3 from t1m t2 where k3 = 5000'
     ' union all select -2, k1, k2, k3 from t1m t3 where k2 = 2000'
     ' union all select -3, k1, k2, k3 from t1m t4 where k1 = 3000) v'
     ' group by k1, k2, k3 order by k1, k2, k3'),
    (303, 'union all of 4 scans of 10,000 rows, all columns',
     'select id, k3, count(*), avg(length(v)) from ('
     ' select id, k1, k2, k3, v from t1m t1 where id between 495001 and 505000'
     ' union all select id, k1, k2, k3, v from t1m t2 where k3 <= 100'
     ' union all select id, k1, k2, k3, v from t1m t3 where k2 <= 100'
     ' union all select id, k1, k2, k3, v from t1m t4 where k1 <= 100) v'
     ' group by k3, id order by k3, id');

-- 4xx: a batched nested loop join of t1m to itself by the primary key, by
--      the number of outer rows.  With yb_test_force_parallel = prefer
--      alone, the plan with a Gather is a Hash Join, so the hint keeps both
--      plans of each query a batched nested loop.
insert into parity_queries (qid, descr, query, hint) values
    (401, 'batched nested loop, 8,000 outer rows',
     'select a.id, b.k2 from t1m a join t1m b on b.id = a.id'
     ' where a.k1 between 4961 and 5040',
     'Leading((a b)) YbBatchedNL(a b)'),
    (402, 'batched nested loop, 33,000 outer rows',
     'select a.id, b.k2 from t1m a join t1m b on b.id = a.id'
     ' where a.k1 between 4836 and 5165',
     'Leading((a b)) YbBatchedNL(a b)');

-- 5xx: a LIMIT.
insert into parity_queries (qid, descr, query) values
    (501, 'limit 5,000 of the whole table',
     'select id, k1, k2, k3, length(v) from t1m t limit 5000'),
    (502, 'limit 100 of the whole table in pk order',
     'select id, k1, k2, k3, length(v) from t1m t order by id limit 100'),
    (503, 'limit 50 of 100,000 rows, sorted by the index columns',
     'select k1, k2, id from t1m t where id <= 100000'
     ' order by k1, k2, k3 offset 100 limit 50'),
    (504, 'limit 10 of the distinct keys of 1 row in 499',
     'select distinct k1, k2, k3 from t1m t where id % 499 = 232'
     ' order by k1 limit 10'),
    (505, 'limit 900,000 of the whole table',
     'select id, k1, k2, k3, length(v) from t1m t limit 900000'),
    (506, 'limit 50 of 1 row in 499, sorted by k1 and id',
     'select k1, k2, id from t1m t where id % 499 = 232'
     ' order by k1, id offset 100 limit 50');

-- Run both plans of each query.  The runs are in a SELECT of their own,
-- because a Gather launches no workers inside a statement that writes.
select jsonb_agg(to_jsonb(r)) parity_runs
from (
    select q.qid, v.variant,
        plan_work(plan) work,
        gather_count(plan) gathers,
        gather_count(plan, true) short_gathers,
        (plan ->> 'Actual Rows')::float8 actual_rows
    from parity_queries q,
        (values ('serial', 'Set(max_parallel_workers_per_gather 0)'),
                ('parallel', 'Set(yb_test_force_parallel prefer)'))
            v(variant, hint),
        parity_explain(btrim(q.hint || ' ' || v.hint), q.query, true) plan
) r
\gset

create temp table parity_runs as
select *
from jsonb_to_recordset(:'parity_runs')
    r(qid int, variant text, work float8, gathers int, short_gathers int,
      actual_rows float8);

-- faster is the plan that does less work, and chosen the plan that the
-- planner chooses with neither setting.
create temp view parity as
select q.qid, q.descr, s.gathers serial_gathers, p.gathers parallel_gathers,
    p.short_gathers, s.actual_rows serial_rows, p.actual_rows parallel_rows,
    s.work / p.work work_ratio,
    case
        when s.work > work_tie_band() * p.work then 'parallel'
        when p.work > work_tie_band() * s.work then 'serial'
        else 'tie'
    end faster,
    case
        when gather_count(parity_explain(q.hint, q.query, false)) > 0
            then 'parallel'
        else 'serial'
    end chosen
from parity_queries q
    join parity_runs s on s.qid = q.qid and s.variant = 'serial'
    join parity_runs p on p.qid = q.qid and p.variant = 'parallel';

-- The pairs that do not compare a serial plan with a parallel plan of the
-- same result: a serial plan with a Gather, a parallel plan with no Gather or
-- with a Gather that launched fewer workers than planned, or a different
-- number of rows.  No row is expected.
select qid, descr, serial_gathers, parallel_gathers, short_gathers,
    serial_rows, parallel_rows
from parity
where serial_gathers > 0
    or parallel_gathers = 0
    or short_gathers > 0
    or serial_rows <> parallel_rows
order by qid;

-- The pairs whose ratio of work is within 10% of an end of the tie band, where
-- a small change of a counter could move the pair into the band or out of
-- it.  No row is expected: resize the query of a pair that gets here.
select qid, descr, faster
from parity
where greatest(work_ratio, 1 / work_ratio)
    between work_tie_band() / 1.1 and work_tie_band() * 1.1
order by qid;

-- The faster plan of each query, and whether the planner chooses it.
-- TODO(#41842): expect yes for 402 once the planner chooses its parallel
-- plan.  The planner chooses its serial plan, which is the slower one.
select qid, descr, faster,
    case
        when faster = 'tie' then ''
        when faster = chosen then 'yes'
        else 'NO'
    end chosen
from parity
order by qid;

-- The cost of a Parallel Index Scan by the number of its parallel ranges
-- (#37392).  An executor reads whole ranges, so the planner divides the work
-- of the scan among no more executors than it estimates ranges for the scan,
-- and among all three (two workers and the leader) from three ranges on.
-- At the range size of this database, 1MB, 100 values of k1 are in one range
-- of the index, 300 values in two and 700 values in more.  The planner
-- spreads the elements of an IN list over the ranges between the first
-- element and the last.  With no condition on k1, the first index column, it
-- spreads the rows of the scan over every range of the index.
--
-- shared_by is the number of executors that the planner divides the work
-- among.  It is read from the cost of the serial Index Scan divided by the
-- cost of the Parallel Index Scan, which is the parallel divisor: 1.0 for one
-- executor, 1.7 for two and 2.4 for three.  A ratio that is none of the three
-- is printed as it is.
create function index_scan_cost(hint text, query_sql text,
                                parallel_aware boolean)
returns float8
language sql as
$$
    select (jsonb_path_query_first(
                parity_explain('IndexScan(t t1m_k1k2k3) ' || hint,
                               query_sql, false),
                'strict $.** ? (@."Node Type" == "Index Scan"'
                ' && @."Parallel Aware" == $aware)',
                jsonb_build_object('aware', parallel_aware))
            ->> 'Total Cost')::float8;
$$;

create temp table divisor_queries (qid int primary key, descr text,
                                   query text);
insert into divisor_queries values
    (601, 'k1 in a range of 100 values: one range',
     'select id, k1, k2, k3, length(v) from t1m t'
     ' where k1 between 4951 and 5050'),
    (602, 'k1 in a range of 300 values: two ranges',
     'select id, k1, k2, k3, length(v) from t1m t'
     ' where k1 between 4851 and 5150'),
    (603, 'k1 in a range of 700 values: more ranges',
     'select id, k1, k2, k3, length(v) from t1m t'
     ' where k1 between 4651 and 5350'),
    (606, 'k2 = 5000: every range of the index',
     'select id, k1, k2, k3, length(v) from t1m t where k2 = 5000');
insert into divisor_queries
select 604, 'k1 in 100 adjacent values: one range', query
from parity_queries where qid = 118;
insert into divisor_queries
select 605, 'k1 in 100 values 100 apart: more ranges', query
from parity_queries where qid = 119;

select d.qid, d.descr,
    case
        when r.ratio between 0.9 and 1.1 then '1'
        when r.ratio between 1.6 and 1.8 then '2'
        when r.ratio between 2.3 and 2.5 then '3'
        else coalesce(round(r.ratio::numeric, 2)::text, 'no such scan')
    end shared_by
from divisor_queries d,
    lateral (
        select index_scan_cost('Set(max_parallel_workers_per_gather 0)',
                               d.query, false)
            / index_scan_cost('Set(yb_test_force_parallel prefer)',
                              d.query, true) ratio
    ) r
order by d.qid;

drop view parity;
drop function index_scan_cost;
drop function parity_explain, plan_work, work_tie_band, gather_count;
drop table t1m;
