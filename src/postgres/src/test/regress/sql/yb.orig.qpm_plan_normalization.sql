-- TODO(#29196): [plan-regression][coverage-loss] 5 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
-- Tests normalization (masking) of constants in QPM plan text.

drop schema if exists qpm_plan_normalization cascade;
create schema qpm_plan_normalization;
reset all;
set search_path to qpm_plan_normalization;

set yb_pg_stat_plans_track=top;
set yb_pg_stat_plans_track_catalog_queries=false;
set yb_pg_stat_plans_verbose_plans=true;

CREATE TABLE simple_table1(c1 INT, c2 INT, c3 text);
CREATE INDEX simple_index1 ON simple_table1(c2);
INSERT INTO simple_table1 VALUES(1, 1, 'abc');

-- The marker follows the first keyword. pg_stat_statements stores query text from
-- stmt_location, which starts at that token, so a leading comment is omitted
-- and the LIKE lookups below would not match.
/*+ SeqScan(st) */ SELECT /* QPM NORMALIZE QUERY 1 */ c1+5,
						 99,
						 'xyzw',
						 c3 || 'xyz',
						 U&'!0041!0042' UESCAPE '!',
						 X'1F'::INT + c2,
						 TIMESTAMP '2026-04-20 14:30:00',
						 true,
						 null,
						 CASE WHEN c1+1<5 THEN TRUE ELSE FALSE END,
						 SQRT(c2+1),
						 COALESCE(NULL, NULL, '0'::INT/4, 10/c1),
						 '\x48656c6c6f0a'::bytea,
						 CAST('123' AS numeric),
						 CAST(3.14159 AS numeric),
						 CAST(true::int AS numeric),
						 '99.95'::numeric,
						 CAST('123.456' AS numeric(6,2)),
						 CAST('1.23e4' AS numeric),
						 CAST('9.876e2' AS numeric(10,2))
FROM simple_table1 st WHERE c2<9+1;

SELECT plan FROM yb_pg_stat_plans sp JOIN pg_stat_statements ss ON sp.queryid=ss.queryid
WHERE query LIKE '%QPM NORMALIZE QUERY 1%';

-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statement below. The plan below is recorded from this statement.
SET yb_enable_cbo = legacy_mode;
/*+ HashJoin(st1 st2) Leading((st1 st2)) IndexScan(st1) SeqScan(st2) */
SELECT /* QPM NORMALIZE QUERY 2 */ SUM(st1.c1+5)
    FROM simple_table1 st1 LEFT JOIN (SELECT 1 c1, c2%9 c2, null c3 FROM simple_table1) st2
								ON st1.c1=st2.c1+1
	WHERE st1.c2<7 AND (st2.c2<>8 OR st2.c2 IS NULL);

-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Output with yb_enable_cbo = on:
--                                               plan
--    [                                                                                         +
--      {                                                                                       +
--        "Plan": {                                                                             +
--          "Node Type": "Aggregate",                                                           +
--          "Strategy": "Plain",                                                                +
--          "Partial Mode": "Simple",                                                           +
--          "Parallel Aware": false,                                                            +
--          "Async Capable": false,                                                             +
--          "Disabled": false,                                                                  +
--          "Output": ["sum((st1.c1 + ?))"],                                                    +
--          "Plans": [                                                                          +
--            {                                                                                 +
--              "Node Type": "Nested Loop",                                                     +
--              "Parent Relationship": "Outer",                                                 +
--              "Parallel Aware": false,                                                        +
--              "Async Capable": false,                                                         +
--              "Join Type": "Left",                                                            +
--              "Disabled": false,                                                              +
--              "Output": ["st1.c1"],                                                           +
--              "Inner Unique": false,                                                          +
--              "Join Filter": "(st1.c1 = ?)",                                                  +
--              "Filter": "(((simple_table1.c2 % ?) <> ?) OR ((simple_table1.c2 % ?) IS NULL))",+
--              "Plans": [                                                                      +
--                {                                                                             +
--                  "Node Type": "Seq Scan",                                                    +
--                  "Parent Relationship": "Outer",                                             +
--                  "Parallel Aware": false,                                                    +
--                  "Async Capable": false,                                                     +
--                  "Relation Name": "simple_table1",                                           +
--                  "Schema": "qpm_plan_normalization",                                         +
--                  "Alias": "st1",                                                             +
--                  "Disabled": true,                                                           +
--                  "Output": ["st1.c1"],                                                       +
--                  "Storage Filter": "(st1.c2 < ?)"                                            +
--                },                                                                            +
--                {                                                                             +
--                  "Node Type": "Materialize",                                                 +
--                  "Parent Relationship": "Inner",                                             +
--                  "Parallel Aware": false,                                                    +
--                  "Async Capable": false,                                                     +
--                  "Disabled": false,                                                          +
--                  "Output": ["simple_table1.c2"],                                             +
--                  "Plans": [                                                                  +
--                    {                                                                         +
--                      "Node Type": "Index Only Scan",                                         +
--                      "Parent Relationship": "Outer",                                         +
--                      "Parallel Aware": false,                                                +
--                      "Async Capable": false,                                                 +
--                      "Scan Direction": "Default",                                            +
--                      "Index Name": "simple_index1",                                          +
--                      "Relation Name": "simple_table1",                                       +
--                      "Schema": "qpm_plan_normalization",                                     +
--                      "Alias": "simple_table1",                                               +
--                      "Disabled": false,                                                      +
--                      "Output": ["simple_table1.c2"]                                          +
--                    }                                                                         +
--                  ]                                                                           +
--                }                                                                             +
--              ]                                                                               +
--   ... (6 more lines)
SELECT plan FROM yb_pg_stat_plans sp LEFT JOIN pg_stat_statements ss ON sp.queryid=ss.queryid
WHERE query LIKE '%QPM NORMALIZE QUERY 2%';
RESET yb_enable_cbo;

-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statement below. The plan below is recorded from this statement.
SET yb_enable_cbo = legacy_mode;
SELECT /* QPM NORMALIZE QUERY 3 */
E'This is a string with:\n\
- a newline\n\
- a tab\tbetween words\n\
- a backslash \\\n\
- a single quote \' inside\n\
- unicode snowman: \u2603'
FROM simple_table1;

-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Output with yb_enable_cbo = on:
--                      plan
--    [                                        +
--      {                                      +
--        "Plan": {                            +
--          "Node Type": "Index Only Scan",    +
--          "Parallel Aware": false,           +
--          "Async Capable": false,            +
--          "Scan Direction": "Default",       +
--          "Index Name": "simple_index1",     +
--          "Relation Name": "simple_table1",  +
--          "Schema": "qpm_plan_normalization",+
--          "Alias": "simple_table1",          +
--          "Disabled": false,                 +
--          "Output": ["'?'::text"]            +
--        }                                    +
--      }                                      +
--    ]
--   (1 row)
SELECT plan FROM yb_pg_stat_plans sp JOIN pg_stat_statements ss ON sp.queryid=ss.queryid
WHERE query LIKE '%QPM NORMALIZE QUERY 3%';
RESET yb_enable_cbo;

-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statement below. The plan below is recorded from this statement.
SET yb_enable_cbo = legacy_mode;
SELECT /* QPM NORMALIZE QUERY 4 */
	   'It''s a test string with a ''quoted'' word',
       '{"path": "C:\\Program Files\\App", "note": "Line1\nLine2"}'::jsonb,
	   E'{"text": "Hello\\nWorld", "quote": "O\'Reilly"}'::jsonb,
	   convert_to('Hello\nWorld', 'UTF8'),
	   '',
	   ''''
FROM simple_table1;

-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Output with yb_enable_cbo = on:
--                                                             plan
--    [                                                                                                                      +
--      {                                                                                                                    +
--        "Plan": {                                                                                                          +
--          "Node Type": "Index Only Scan",                                                                                  +
--          "Parallel Aware": false,                                                                                         +
--          "Async Capable": false,                                                                                          +
--          "Scan Direction": "Default",                                                                                     +
--          "Index Name": "simple_index1",                                                                                   +
--          "Relation Name": "simple_table1",                                                                                +
--          "Schema": "qpm_plan_normalization",                                                                              +
--          "Alias": "simple_table1",                                                                                        +
--          "Disabled": false,                                                                                               +
--          "Output": ["'?'::text", "'?'::jsonb", "'?'::jsonb", "convert_to('?'::text, '?'::name)", "'?'::text", "'?'::text"]+
--        }                                                                                                                  +
--      }                                                                                                                    +
--    ]
--   (1 row)
SELECT plan FROM yb_pg_stat_plans sp JOIN pg_stat_statements ss ON sp.queryid=ss.queryid
WHERE query LIKE '%QPM NORMALIZE QUERY 4%';
RESET yb_enable_cbo;

SELECT /* QPM NORMALIZE QUERY 5 */
       c1 FROM simple_table1 ORDER BY c2 + 50000;

SELECT plan FROM yb_pg_stat_plans sp JOIN pg_stat_statements ss ON sp.queryid=ss.queryid
WHERE query LIKE '%QPM NORMALIZE QUERY 5%';

SELECT /* QPM NORMALIZE QUERY 6 */
       c1 + 50000, count(*) FROM simple_table1 GROUP BY c1 + 50000 ORDER BY c1 + 50000;

SELECT plan FROM yb_pg_stat_plans sp JOIN pg_stat_statements ss ON sp.queryid=ss.queryid
WHERE query LIKE '%QPM NORMALIZE QUERY 6%';

-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statement below. The plan below is recorded from this statement.
SET yb_enable_cbo = legacy_mode;
SELECT /* QPM NORMALIZE QUERY 7 */
       'x' || 'y', sum(1+2+CAST('9.876e2' AS numeric(10,2))) FROM simple_table1 GROUP BY 'x' || 'y';

-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Output with yb_enable_cbo = on:
--                        plan
--    [                                            +
--      {                                          +
--        "Plan": {                                +
--          "Node Type": "Aggregate",              +
--          "Strategy": "Sorted",                  +
--          "Partial Mode": "Simple",              +
--          "Parallel Aware": false,               +
--          "Async Capable": false,                +
--          "Disabled": false,                     +
--          "Output": ["'?'::text", "sum(?)"],     +
--          "Plans": [                             +
--            {                                    +
--              "Node Type": "Index Only Scan",    +
--              "Parent Relationship": "Outer",    +
--              "Parallel Aware": false,           +
--              "Async Capable": false,            +
--              "Scan Direction": "Default",       +
--              "Index Name": "simple_index1",     +
--              "Relation Name": "simple_table1",  +
--              "Schema": "qpm_plan_normalization",+
--              "Alias": "simple_table1",          +
--              "Disabled": false                  +
--            }                                    +
--          ]                                      +
--        }                                        +
--      }                                          +
--    ]
--   (1 row)
SELECT plan FROM yb_pg_stat_plans sp JOIN pg_stat_statements ss ON sp.queryid=ss.queryid
WHERE query LIKE '%QPM NORMALIZE QUERY 7%';
RESET yb_enable_cbo;

-- Negative tests.

CREATE TABLE /* QPM NORMALIZE QUERY 8 */ test_copy AS SELECT * FROM simple_table1 WHERE c1 > 0;

SELECT query, plan FROM yb_pg_stat_plans sp RIGHT JOIN pg_stat_statements ss ON sp.queryid=ss.queryid
WHERE query LIKE '%QPM NORMALIZE QUERY 8%';

-- TODO(#29196): [plan-regression] Costs or row estimates change with yb_enable_cbo = on. The plan shape is the same.
-- Output with yb_enable_cbo = on:
--                               QUERY PLAN
--    Seq Scan on simple_table1  (cost=84.82..84.82 rows=333 width=40)
--      Storage Filter: (c1 > 0)
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN /* QPM NORMALIZE QUERY 9 */ SELECT * FROM simple_table1 WHERE c1 > 0;
RESET yb_enable_cbo;

SELECT query, plan FROM yb_pg_stat_plans sp RIGHT JOIN pg_stat_statements ss ON sp.queryid=ss.queryid
WHERE query LIKE '%QPM NORMALIZE QUERY 9%';

drop schema qpm_plan_normalization cascade;
