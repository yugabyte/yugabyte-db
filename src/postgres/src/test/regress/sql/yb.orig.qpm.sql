--
-- GH-30793: Tests that QPM and pg_stat_statements report identical execution times.
--

CREATE TABLE qpm_timing_test (id INT PRIMARY KEY, val INT);
INSERT INTO qpm_timing_test SELECT i, i * 10 FROM generate_series(1, 10) AS i;

-- Test 1: Top-level read query.
SET yb_pg_stat_plans_track = 'top';
SET yb_pg_stat_plans_track_catalog_queries = OFF;

-- The number of plans reset vary between debug and release builds. Therefore discard the result.
DO $$ BEGIN PERFORM yb_pg_stat_plans_reset(NULL, NULL, NULL, NULL); END $$;
-- pg_stat_statements_reset() returns a timestamp, which changes every run, so check IS NOT NULL.
SELECT pg_stat_statements_reset() IS NOT NULL AS t;

SELECT val FROM qpm_timing_test WHERE id = 1;

-- Verify QPM avg_exec_time matches PGSS mean_exec_time exactly.
SELECT
    pgss.query,
    (qpm.avg_exec_time = pgss.mean_exec_time) AS times_match,
    (qpm.avg_exec_time > 0) AS time_positive,
    qpm.calls
FROM yb_pg_stat_plans qpm
JOIN pg_stat_statements pgss USING (queryid)
ORDER BY pgss.queryid ASC
/* __YB_STAT_PLANS_SKIP */;

-- avg_est_cost is the sum of plan costs divided by the number of timed
-- executions. Save it after the first call and check it is unchanged
-- after the repeats below.
CREATE TEMP TABLE qpm_cost_after_one AS
SELECT qpm.avg_est_cost
FROM yb_pg_stat_plans qpm
JOIN pg_stat_statements pgss USING (queryid)
WHERE pgss.query = 'SELECT val FROM qpm_timing_test WHERE id = $1'
/* __YB_STAT_PLANS_SKIP */;

-- Same query run 5 times total to validate Welford's running mean.
SELECT val FROM qpm_timing_test WHERE id = 2;
SELECT val FROM qpm_timing_test WHERE id = 3;
SELECT val FROM qpm_timing_test WHERE id = 4;
SELECT val FROM qpm_timing_test WHERE id = 5;

-- Verify times still match after multiple calls, and avg_est_cost did not decay.
SELECT
    pgss.query,
    (qpm.avg_exec_time = pgss.mean_exec_time) AS times_match,
    (qpm.avg_exec_time > 0) AS time_positive,
    qpm.calls,
    (abs(qpm.avg_est_cost - once.avg_est_cost) < 1e-6) AS cost_stable,
    (qpm.avg_est_cost > 0) AS cost_positive
FROM yb_pg_stat_plans qpm
JOIN pg_stat_statements pgss USING (queryid)
CROSS JOIN qpm_cost_after_one once
ORDER BY pgss.queryid ASC
/* __YB_STAT_PLANS_SKIP */;

DROP TABLE qpm_cost_after_one;

-- Test 2: Top-level catalog query with yb_pg_stat_plans_track_catalog_queries ON.
SET yb_pg_stat_plans_track_catalog_queries = ON;

SELECT relname FROM pg_class WHERE relname = 'pg_class' AND relkind = 'r';

-- Verify QPM avg_exec_time matches PGSS mean_exec_time exactly.
SELECT
    pgss.query,
    (qpm.avg_exec_time = pgss.mean_exec_time) AS times_match,
    (qpm.avg_exec_time > 0) AS time_positive,
    qpm.calls
FROM yb_pg_stat_plans qpm
JOIN pg_stat_statements pgss USING (queryid)
ORDER BY pgss.queryid ASC
/* __YB_STAT_PLANS_SKIP */;

-- Test 3: Non-top-level read query with track='all'.
SET yb_pg_stat_plans_track_catalog_queries = OFF;
SET yb_pg_stat_plans_track = 'all';
SET pg_stat_statements.track = 'all';

CREATE OR REPLACE FUNCTION qpm_inner_select() RETURNS bigint LANGUAGE plpgsql AS $$
DECLARE
    r bigint;
BEGIN
    SELECT count(*) INTO r FROM qpm_timing_test;
    RETURN r;
END;
$$;

SELECT qpm_inner_select();

-- Verify that the non-top-level inner SELECT timing matches PGSS.
SELECT
    pgss.query,
    (qpm.avg_exec_time = pgss.mean_exec_time) AS times_match,
    (qpm.avg_exec_time > 0) AS time_positive,
    qpm.calls
FROM yb_pg_stat_plans qpm
JOIN pg_stat_statements pgss USING (queryid)
ORDER BY pgss.queryid ASC
/* __YB_STAT_PLANS_SKIP */;

-- Cleanup
DROP FUNCTION qpm_inner_select();
DROP TABLE qpm_timing_test;

--
-- Test to validate NULL inputs to yb_pg_stat_plans_insert
--
DO $$ BEGIN PERFORM yb_pg_stat_plans_reset(NULL, NULL, NULL, NULL); END $$;

-- The following is a valid entry.
SELECT yb_pg_stat_plans_insert(
    1, -- dbid
    2, -- user_id
    3, -- query_id
    4, -- plan_id
    'Valid hint text', -- hint_text
    'Valid plan text', -- plan_text
    '2025-01-01 14:00:00+00', -- first_used
    '2025-01-02 14:00:00+00', -- last_used
    1.0, -- total_time
    1.0 -- est_total_cost
) /* __YB_STAT_PLANS_SKIP */;

-- dbid cannot be NULL
SELECT yb_pg_stat_plans_insert(
    NULL, -- dbid
    2, -- user_id
    3, -- query_id
    4, -- plan_id
    'Valid hint text', -- hint_text
    'Valid plan text', -- plan_text
    '2025-01-01 14:00:00+00', -- first_used
    '2025-01-02 14:00:00+00', -- last_used
    1.0, -- total_time
    1.0 -- est_total_cost
) /* __YB_STAT_PLANS_SKIP */;

-- user_id cannot be NULL
SELECT yb_pg_stat_plans_insert(
    1, -- dbid
    NULL, -- user_id
    3, -- query_id
    4, -- plan_id
    'Valid hint text', -- hint_text
    'Valid plan text', -- plan_text
    '2025-01-01 14:00:00+00', -- first_used
    '2025-01-02 14:00:00+00', -- last_used
    1.0, -- total_time
    1.0 -- est_total_cost
) /* __YB_STAT_PLANS_SKIP */;

-- query_id cannot be NULL
SELECT yb_pg_stat_plans_insert(
    1, -- dbid
    2, -- user_id
    NULL, -- query_id
    4, -- plan_id
    'Valid hint text', -- hint_text
    'Valid plan text', -- plan_text
    '2025-01-01 14:00:00+00', -- first_used
    '2025-01-02 14:00:00+00', -- last_used
    1.0, -- total_time
    1.0 -- est_total_cost
) /* __YB_STAT_PLANS_SKIP */;

-- plan_id cannot be NULL
SELECT yb_pg_stat_plans_insert(
    1, -- dbid
    2, -- user_id
    3, -- query_id
    NULL, -- plan_id
    'Valid hint text', -- hint_text
    'Valid plan text', -- plan_text
    '2025-01-01 14:00:00+00', -- first_used
    '2025-01-02 14:00:00+00', -- last_used
    1.0, -- total_time
    1.0 -- est_total_cost
) /* __YB_STAT_PLANS_SKIP */;

-- Hint text cannot be NULL
SELECT yb_pg_stat_plans_insert(
    1, -- dbid
    2, -- user_id
    3, -- query_id
    4, -- plan_id
    NULL, -- hint_text
    'Valid plan text', -- plan_text
    '2025-01-01 14:00:00+00', -- first_used
    '2025-01-02 14:00:00+00', -- last_used
    1.0, -- total_time
    1.0 -- est_total_cost
) /* __YB_STAT_PLANS_SKIP */;

-- Hint text cannot be empty
SELECT yb_pg_stat_plans_insert(
    5, -- dbid
    6, -- user_id
    7, -- query_id
    8, -- plan_id
    '', -- hint_text
    'Valid plan text', -- plan_text
    '2025-01-01 14:00:00+00', -- first_used
    '2025-01-02 14:00:00+00', -- last_used
    1.0, -- total_time
    1.0 -- est_total_cost
) /* __YB_STAT_PLANS_SKIP */;

SELECT yb_pg_stat_plans_insert(
    5, -- dbid
    6, -- user_id
    7, -- query_id
    8, -- plan_id
    '/*+*/', -- hint_text
    'Valid plan text', -- plan_text
    '2025-01-01 14:00:00+00', -- first_used
    '2025-01-02 14:00:00+00', -- last_used
    1.0, -- total_time
    1.0 -- est_total_cost
) /* __YB_STAT_PLANS_SKIP */;

-- Plan text cannot be NULL
SELECT yb_pg_stat_plans_insert(
    1, -- dbid
    2, -- user_id
    3, -- queryid
    4, -- plan_id
    'Valid hint text', -- hint_text
    NULL, -- plan_text
    '2025-01-01 14:00:00+00', -- first_used
    '2025-01-02 14:00:00+00', -- last_used
    1.0, -- total_time
    1.0 -- est_total_cost
) /* __YB_STAT_PLANS_SKIP */;

-- Plan text cannot be empty
SELECT yb_pg_stat_plans_insert(
    5, -- dbid
    6, -- user_id
    7, -- queryid
    8, -- plan_id
    'Valid hint text', -- hint_text
    '', -- plan_text
    '2025-01-01 14:00:00+00', -- first_used
    '2025-01-02 14:00:00+00', -- last_used
    1.0, -- total_time
    1.0 -- est_total_cost
) /* __YB_STAT_PLANS_SKIP */;

-- Stats must be populated as the function is marked as STRICT
SELECT yb_pg_stat_plans_insert(
    1, -- dbid
    2, -- user_id
    3, -- queryid
    4, -- plan_id
    'Valid hint text', -- hint_text
    'Valid plan text', -- plan_text
    NULL, -- first_used
    NULL, -- last_used
    NULL, -- total_time
    NULL -- est_total_cost
) /* __YB_STAT_PLANS_SKIP */;

SELECT * FROM yb_pg_stat_plans /* __YB_STAT_PLANS_SKIP */;

-- Queries that cannot be hinted should not be tracked
CREATE TABLE t_simple (k INT PRIMARY KEY, v INT);
INSERT INTO t_simple VALUES (1, 1);
UPDATE t_simple SET v = 2 WHERE k = 1;
DELETE FROM t_simple WHERE k = 1;
SELECT 1;
DROP TABLE t_simple;

SELECT * FROM yb_pg_stat_plans /* __YB_STAT_PLANS_SKIP */;

--
-- QPM must not grow a non-inlined SQL function's memory context on every
-- call, whether or not it can hint the statement.  On PG15-based branches
-- these statements run in that context, which lives until the outer
-- statement ends; on master they run in the caller's per-row memory.
--
SET yb_pg_stat_plans_track = 'all';
SET pg_stat_statements.track = 'all';
DO $$ BEGIN PERFORM yb_pg_stat_plans_reset(NULL, NULL, NULL, NULL); END $$;
SELECT pg_stat_statements_reset() IS NOT NULL AS t;

CREATE TABLE qpm_fn_t (k INT PRIMARY KEY, v INT);
INSERT INTO qpm_fn_t SELECT i, i FROM generate_series(1, 10) AS i;

-- Multi-statement bodies keep the planner from inlining these functions.
CREATE FUNCTION qpm_unhintable_fn(i INT) RETURNS INT LANGUAGE sql AS $$
    SELECT 1;
    SELECT $1 + 1;
$$;
CREATE FUNCTION qpm_hintable_fn(i INT) RETURNS BIGINT LANGUAGE sql AS $$
    SELECT 1;
    SELECT count(*) FROM qpm_fn_t WHERE v = $1;
$$;

CREATE FUNCTION qpm_sql_function_bytes(fname TEXT) RETURNS BIGINT
LANGUAGE plpgsql AS $$
BEGIN
    RETURN (SELECT sum(total_bytes) FROM pg_backend_memory_contexts
            WHERE name = 'SQL function' AND ident = fname);
END;
$$;

-- Sample the function's context size after 500 and 5000 calls in one
-- statement.  OFFSET 0 keeps the subquery's target list, and so the order
-- in which its columns are evaluated, intact.
SELECT count(r) AS calls,
       max(b) FILTER (WHERE i = 5000) - max(b) FILTER (WHERE i = 500)
           < 1024 * 1024 AS memory_bounded
FROM (SELECT i, qpm_unhintable_fn(i) AS r,
             CASE WHEN i IN (500, 5000)
                  THEN qpm_sql_function_bytes('qpm_unhintable_fn') END AS b
      FROM generate_series(1, 5000) AS i OFFSET 0) s;

SELECT count(r) AS calls,
       max(b) FILTER (WHERE i = 5000) - max(b) FILTER (WHERE i = 500)
           < 1024 * 1024 AS memory_bounded
FROM (SELECT i, qpm_hintable_fn(i) AS r,
             CASE WHEN i IN (500, 5000)
                  THEN qpm_sql_function_bytes('qpm_hintable_fn') END AS b
      FROM generate_series(1, 5000) AS i OFFSET 0) s;

-- QPM tracks the hintable statement once per call and never tracks the
-- unhintable one.  The function's custom and generic plans are separate
-- QPM entries, so sum them.
SELECT pgss.query, pgss.calls AS pgss_calls, sum(qpm.calls) AS qpm_calls
FROM pg_stat_statements pgss
LEFT JOIN yb_pg_stat_plans qpm USING (queryid)
WHERE pgss.query LIKE 'SELECT count(*) FROM qpm_fn_t WHERE v = %'
   OR pgss.query LIKE 'SELECT $1 + %'
GROUP BY pgss.query, pgss.calls
ORDER BY pgss.query
/* __YB_STAT_PLANS_SKIP */;

DROP FUNCTION qpm_sql_function_bytes(TEXT);
DROP FUNCTION qpm_hintable_fn(INT);
DROP FUNCTION qpm_unhintable_fn(INT);
DROP TABLE qpm_fn_t;

--
-- A cached plan keeps one plan id across executions.  Same-named tables in
-- two schemas make the plan id compare schema names.
--
CREATE SCHEMA qpm_s1;
CREATE SCHEMA qpm_s2;
CREATE TABLE qpm_s1.t (k INT PRIMARY KEY, v INT);
CREATE TABLE qpm_s2.t (k INT PRIMARY KEY, v INT);
SET plan_cache_mode = force_generic_plan;
PREPARE qpm_s(INT) AS
    SELECT count(*) FROM qpm_s1.t a JOIN qpm_s2.t b USING (k) WHERE a.v = $1;
EXECUTE qpm_s(1);
EXECUTE qpm_s(2);
EXECUTE qpm_s(3);

SELECT pgss.calls AS pgss_calls, qpm.calls AS qpm_calls
FROM pg_stat_statements pgss
JOIN yb_pg_stat_plans qpm USING (queryid)
WHERE pgss.query LIKE '%qpm_s1.t a JOIN qpm_s2.t b%'
/* __YB_STAT_PLANS_SKIP */;

DEALLOCATE qpm_s;
RESET plan_cache_mode;
DROP SCHEMA qpm_s1 CASCADE;
DROP SCHEMA qpm_s2 CASCADE;
