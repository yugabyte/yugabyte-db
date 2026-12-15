-- TODO(#29196): [plan-regression][coverage-loss] 1 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
-- Test levenshtein function pushdown to DocDB
-- Verifies that all levenshtein variants use Storage Filter and return correct results.

\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set P1 ':explain'
\set P2
\set explain 'EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF)'

CREATE TABLE test_levenshtein (id SERIAL PRIMARY KEY, name TEXT);
INSERT INTO test_levenshtein (name) VALUES ('GUMBO'), ('GAMBOL'), ('JUMBO'), ('BUMBO'), ('HELLO'), ('WORLD');

-- Test levenshtein(text, text) push down
\set query ':P SELECT name FROM test_levenshtein WHERE levenshtein(name, ''GUMBO'') < 3 ORDER BY name;'
\i :run_query

-- Test levenshtein(text, text, int, int, int) push down
\set query ':P SELECT name FROM test_levenshtein WHERE levenshtein(name, ''GUMBO'', 1, 1, 2) < 3 ORDER BY name;'
\i :run_query

-- Test levenshtein_less_equal(text, text, int) push down
\set query ':P SELECT name FROM test_levenshtein WHERE levenshtein_less_equal(name, ''GUMBO'', 2) <= 2 ORDER BY name;'
\i :run_query

-- Test levenshtein_less_equal(text, text, int, int, int, int) push down
\set query ':P SELECT name FROM test_levenshtein WHERE levenshtein_less_equal(name, ''GUMBO'', 1, 1, 2, 2) <= 2 ORDER BY name;'
\i :run_query

-- Test exact match (distance = 0)
\set query ':P SELECT name FROM test_levenshtein WHERE levenshtein(name, ''GUMBO'') = 0;'
\i :run_query

-- Test no matches case
\set query ':P SELECT name FROM test_levenshtein WHERE levenshtein(name, ''XXXXX'') < 2;'
\i :run_query

-- Test SELECT with levenshtein function call
\set query ':P SELECT levenshtein(''GUMBO'', ''GAMBOL'');'
\i :run_query

-- Test levenshtein in complex expression
\set query ':P SELECT name FROM test_levenshtein WHERE levenshtein(name, ''GUMBO'') + length(name) < 10 ORDER BY name;'
\i :run_query

-- Create fuzzystrmatch extension with levenshtein functions in the public schema
-- This version of levenshtein will not be pushed down to DocDB
CREATE EXTENSION IF NOT EXISTS fuzzystrmatch SCHEMA public;

-- Test levenshtein with schema qualified
\set query ':P SELECT name FROM test_levenshtein WHERE public.levenshtein(name, ''GUMBO'') < 3 ORDER BY name;'
\i :run_query

-- Test levenshtein with setting search_path
-- There is a default prioritized scan of pg_catalog over other schemas,
-- so levenshtein functions will still be pushed down when search_path is set to public
SET search_path = public;
\set query ':P SELECT name FROM test_levenshtein WHERE levenshtein(name, ''GUMBO'') < 3 ORDER BY name;'
\i :run_query
-- If pg_catalog is explicitly put after other schemas in the search_path,
-- levenshtein calls will then refer to the non built-in version
SET search_path = public, pg_catalog;
\set query ':P SELECT name FROM test_levenshtein WHERE levenshtein(name, ''GUMBO'') < 3 ORDER BY name;'
\i :run_query

-- Cleanup
RESET search_path;
DROP TABLE test_levenshtein;

-- Test LIMIT optimization with levenshtein pushdown (from github #29299)
-- This tests early exit when LIMIT is present with pushed-down filter

-- Helper function to normalize text for fuzzy matching
CREATE OR REPLACE FUNCTION sort_words(t text)
RETURNS text
LANGUAGE sql
IMMUTABLE
RETURNS NULL ON NULL INPUT
AS $$
WITH tokens AS (
  SELECT lower(x) AS tok
  FROM regexp_split_to_table(t, E'\\s+') AS x
  WHERE x <> ''
  ORDER BY 1
)
SELECT string_agg(tok, ' ')
FROM tokens
$$;

DROP TABLE IF EXISTS t1 CASCADE;

CREATE TABLE t1 (
  id bigserial PRIMARY KEY,
  c1 int NOT NULL,
  c2 timestamptz NOT NULL,
  c3 text,
  c4 text
);

INSERT INTO t1 (c1, c2, c3, c4)
SELECT
  100,
  ts,
  n,
  sort_words(n)
FROM (
  SELECT
    (timestamp '2025-03-01' + (g*interval '1 minute')) AS ts,
    CASE (g % 12)
      WHEN 0 THEN 'body95855317'
      WHEN 1 THEN '95855317 body'
      WHEN 2 THEN 'b0dy95855317'
      WHEN 3 THEN 'body 95855317'
      WHEN 4 THEN 'bod y95855317'
      WHEN 5 THEN 'john doe'
      WHEN 6 THEN 'mary jane'
      WHEN 7 THEN 'body9585531'
      WHEN 8 THEN 'buddy95855317'
      WHEN 9 THEN '95855317body'
      WHEN 10 THEN 'alpha beta'
      ELSE 'totally different'
    END AS n
  FROM generate_series(0, 9999) AS g
) s
WHERE ts < '2025-09-01';

INSERT INTO t1 (c1, c2, c3, c4)
SELECT
  200,
  ts,
  n,
  sort_words(n)
FROM (
  SELECT
    (timestamp '2025-03-01' + (g*interval '2 minute')) AS ts,
    CASE (g % 6)
      WHEN 0 THEN 'other customer'
      WHEN 1 THEN 'alice'
      WHEN 2 THEN 'bob'
      WHEN 3 THEN 'charlie'
      WHEN 4 THEN 'david'
      ELSE 'eve'
    END AS n
  FROM generate_series(0, 3000) AS g
) s
WHERE ts < '2025-09-01';

-- Test expression index with levenshtein uses Index Cond without Sort
CREATE INDEX t1_levenshtein_idx ON t1 (levenshtein(c4, 'body95855317') asc);
\set query ':P SELECT c3 FROM t1 WHERE levenshtein(c4, ''body95855317'') < 3 ORDER BY levenshtein(c4, ''body95855317'') LIMIT 5;'
\i :run_query
DROP INDEX t1_levenshtein_idx;

CREATE INDEX ON t1 (c1 asc, c2);
CREATE INDEX ON t1 (c1 asc, c2, c3);

-- This query should use Index Scan with Storage Index Filter and exit early due to LIMIT
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index t1_c1_c2_c3_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t t1_c1_c2_c3_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF)
--   SELECT count(x.agg_field) AS aggr
--   FROM (
--     SELECT t.c3 AS agg_field
--     FROM t1 AS t
--     WHERE t.c1 = 100
--       AND t.c3 IS NOT NULL
--       AND t.c3 != ''
--       AND t.c3 != 'body95855317'
--       AND ((length('body95855317') + length(t.c3)
--             - levenshtein(sort_words('body95855317'), t.c4))::float
--            / (length('body95855317') + length(t.c3)))::float >= 0.85
--       AND t.c2 >= '2025-03-01'
--       AND t.c2 < '2025-09-01'
--     LIMIT 3
--   ) AS x;
--                                                                                                                                                                                                            QUERY PLAN
--    Aggregate (actual rows=1.00 loops=1)
--      ->  Limit (actual rows=3.00 loops=1)
--            ->  Seq Scan on t1 t (actual rows=3.00 loops=1)
--                  Storage Filter: ((c3 IS NOT NULL) AND (c3 <> ''::text) AND (c3 <> 'body95855317'::text) AND (c2 >= 'Sat Mar 01 00:00:00 2025 PST'::timestamp with time zone) AND (c2 < 'Mon Sep 01 00:00:00 2025 PDT'::timestamp with time zone) AND (c1 = 100) AND (((((12 + length(c3)) - levenshtein('body95855317'::text, c4)))::double precision / ((12 + length(c3)))::double precision) >= '0.85'::double precision))
--   (4 rows)
--   SELECT count(x.agg_field) AS aggr
--   FROM (
--     SELECT t.c3 AS agg_field
--     FROM t1 AS t
--     WHERE t.c1 = 100
--       AND t.c3 IS NOT NULL
--       AND t.c3 != ''
--       AND t.c3 != 'body95855317'
--       AND ((length('body95855317') + length(t.c3)
--             - levenshtein(sort_words('body95855317'), t.c4))::float
--            / (length('body95855317') + length(t.c3)))::float >= 0.85
--       AND t.c2 >= '2025-03-01'
--       AND t.c2 < '2025-09-01'
--     LIMIT 3
--   ) AS x;
--    aggr
--       3
--   (1 row)
SET yb_enable_cbo = legacy_mode;
SELECT $$
:P
SELECT count(x.agg_field) AS aggr
FROM (
  SELECT t.c3 AS agg_field
  FROM t1 AS t
  WHERE t.c1 = 100
    AND t.c3 IS NOT NULL
    AND t.c3 != ''
    AND t.c3 != 'body95855317'
    AND ((length('body95855317') + length(t.c3)
          - levenshtein(sort_words('body95855317'), t.c4))::float
         / (length('body95855317') + length(t.c3)))::float >= 0.85
    AND t.c2 >= '2025-03-01'
    AND t.c2 < '2025-09-01'
  LIMIT 3
) AS x;
$$ AS query \gset
\i :run_query
RESET yb_enable_cbo;

-- Cleanup
DROP TABLE t1 CASCADE;
DROP FUNCTION sort_words(text);
