-- TODO(#29196): [bug][plan-regression][coverage-loss] 18 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set P1 ':explain'
\set P2
\set explain 'EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE)'

-- test yb_hash_code as a function
SELECT yb_hash_code(1,2,3);
SELECT yb_hash_code(1,2,'abc'::text);

-- test on unsupported primary key types
SELECT yb_hash_code('asdf');
SELECT yb_hash_code('{"a": {"b":{"c": "foo"}}}'::jsonb);
SELECT yb_hash_code(ARRAY[1,2,3]);

-- test basic filtering on different datatypes with yb_hash_code
CREATE TABLE test_table_int (x INT PRIMARY KEY);
INSERT INTO test_table_int SELECT generate_series(1, 20);
SELECT yb_hash_code(x), x FROM test_table_int;
DROP TABLE test_table_int;

CREATE TABLE test_table_real (x REAL PRIMARY KEY);
INSERT INTO test_table_real SELECT generate_series(1, 20);
SELECT yb_hash_code(x), x FROM test_table_real;
DROP TABLE test_table_real;

CREATE TABLE test_table_double (x DOUBLE PRECISION PRIMARY KEY);
INSERT INTO test_table_double SELECT generate_series(1, 20);
SELECT yb_hash_code(x), x FROM test_table_double;
DROP TABLE test_table_double;

CREATE TABLE test_table_small (x SMALLINT PRIMARY KEY);
INSERT INTO test_table_small SELECT generate_series(1, 20);
SELECT yb_hash_code(x), x FROM test_table_small;
DROP TABLE test_table_small;

CREATE TABLE test_table_text (x TEXT PRIMARY KEY);
INSERT INTO test_table_text SELECT generate_series(800001, 800020);
SELECT yb_hash_code(x), x FROM test_table_text;
DROP TABLE test_table_text;

CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy');
SELECT yb_hash_code('sad'::mood);
SELECT yb_hash_code('happy'::mood);
CREATE TABLE test_table_mood (x mood, y INT, PRIMARY KEY((x,y) HASH));
INSERT INTO test_table_mood VALUES ('sad'::mood, 1), ('happy'::mood, 4),
('ok'::mood, 4), ('sad'::mood, 34), ('ok'::mood, 23);
SELECT yb_hash_code(x,y), * FROM test_table_mood;
DROP TABLE test_table_mood;
DROP TYPE mood;

-- test basic pushdown on a table with one primary hash key column
CREATE TABLE test_table_one_primary (x INT PRIMARY KEY, y INT);
INSERT INTO test_table_one_primary SELECT i,i FROM generate_series(1, 10000) i;
\set query ':P SELECT * FROM test_table_one_primary WHERE yb_hash_code(x) = 10427;'
\i :run_query
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test_table_one_primary WHERE yb_hash_code(x) < 512;
SELECT * FROM test_table_one_primary WHERE yb_hash_code(x) < 512 LIMIT 5;
\set query ':P SELECT x, yb_hash_code(x) FROM test_table_one_primary WHERE x IN (1, 2, 3, 4) AND yb_hash_code(x) < 50000 ORDER BY x;'
\i :run_query
\set query ':P SELECT yb_hash_code(x) FROM test_table_one_primary WHERE yb_hash_code(x) <= 20 AND yb_hash_code(x) < 9;'
\i :run_query
\set query ':P SELECT yb_hash_code(x) FROM test_table_one_primary WHERE yb_hash_code(x) <= 20 AND yb_hash_code(x) > 90;'
\i :run_query

-- this should not be pushed down as (x,y) is not a hash primary key yet
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test_table_one_primary WHERE yb_hash_code(x, y) < 512;
SELECT * FROM test_table_one_primary WHERE yb_hash_code(x, y) < 512 LIMIT 5;

-- pushdown on yb_hash_code(x,y) should work after this index
-- on (x,y) hash is created
CREATE INDEX test_secondary ON test_table_one_primary ((x, y) HASH);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test_table_one_primary WHERE yb_hash_code(x, y) < 512;
SELECT * FROM test_table_one_primary WHERE yb_hash_code(x, y) < 512 LIMIT 5;
\set query ':P SELECT * FROM test_table_one_primary WHERE yb_hash_code(x, y) = 10;'
\i :run_query
\set query ':P SELECT yb_hash_code(x, y) FROM test_table_one_primary WHERE yb_hash_code(x, y) <= 20 AND yb_hash_code(x, y) < 11;'
\i :run_query
\set query ':P SELECT yb_hash_code(x, y) FROM test_table_one_primary WHERE yb_hash_code(x, y) <= 20 AND yb_hash_code(x, y) > 110;'
\i :run_query


-- testing with a qualification on yb_hash_code(x) and x
\set query ':P SELECT * FROM test_table_one_primary WHERE yb_hash_code(x) < 512 AND x < 90;'
\i :run_query

-- should not be pushed down as the selectivity of this filter is too high
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(test_table_one_primary) */
-- Output with yb_enable_cbo = on:
--                                             QUERY PLAN
--    Index Only Scan using test_secondary on test_table_one_primary (actual rows=9122.00 loops=1)
--      Index Cond: (yb_hash_code(x, y) < 60000)
--      Heap Fetches: 0
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test_table_one_primary WHERE yb_hash_code(x, y) < 60000;
RESET yb_enable_cbo;

-- should select the more selective index on x
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test_table_one_primary WHERE yb_hash_code(x, y) < 60000 AND yb_hash_code(x) > 60000;

-- this should not be pushed down as the order of (x,y) is not correct
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(test_table_one_primary) */
-- Output with yb_enable_cbo = on:
--                                            QUERY PLAN
--    Index Only Scan using test_secondary on test_table_one_primary (actual rows=76.00 loops=1)
--      Filter: (yb_hash_code(y, x) < 512)
--      Rows Removed by Filter: 9924
--      Heap Fetches: 0
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test_table_one_primary WHERE yb_hash_code(y,x) < 512;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Output changes with yb_enable_cbo = on.
-- Output with yb_enable_cbo = on:
--     x   |  y
--    2430 | 2430
--    8867 | 8867
--    7400 | 7400
--    3129 | 3129
--    8546 | 8546
--    5739 | 5739
--    8536 | 8536
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
SELECT * FROM test_table_one_primary WHERE yb_hash_code(y,x) < 512 LIMIT 7;
RESET yb_enable_cbo;

-- should not be pushed down as we don't support pushdown on IN filters yet
\set query ':P SELECT * FROM test_table_one_primary WHERE yb_hash_code(x, y) IN (1, 200, 326);'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(test_table_one_primary) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test_table_one_primary WHERE yb_hash_code(x, y) IN (1, 200, 326);
--                                           QUERY PLAN
--    Index Only Scan using test_secondary on test_table_one_primary (actual rows=1.00 loops=1)
--      Filter: (yb_hash_code(x, y) = ANY ('{1,200,326}'::integer[]))
--      Rows Removed by Filter: 9999
--      Heap Fetches: 0
--   (4 rows)
--   SELECT * FROM test_table_one_primary WHERE yb_hash_code(x, y) IN (1, 200, 326);
--     x   |  y
--    1862 | 1862
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE)  SELECT * FROM test_table_one_primary WHERE yb_hash_code(x, y) BETWEEN 4 AND 512;
SELECT * FROM test_table_one_primary WHERE yb_hash_code(x, y) BETWEEN 4 AND 512 LIMIT 5;

-- test ordering
\set query ':P SELECT yb_hash_code(x), * FROM test_table_one_primary ORDER BY yb_hash_code(x), x LIMIT 10;'
\i :run_query

-- incomplete key
\set query ':P SELECT yb_hash_code(x), * FROM test_table_one_primary ORDER BY yb_hash_code(x) LIMIT 10;'
\i :run_query

-- reverse order
\set query ':P SELECT yb_hash_code(x), * FROM test_table_one_primary ORDER BY yb_hash_code(x) DESC, x DESC LIMIT 10;'
\i :run_query

-- yb_hash_code mismatch
\set query ':P SELECT yb_hash_code(y), * FROM test_table_one_primary ORDER BY yb_hash_code(y), x LIMIT 10;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(test_table_one_primary) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(y), * FROM test_table_one_primary ORDER BY yb_hash_code(y), x LIMIT 10;
--                                                   QUERY PLAN
--    Limit (actual rows=10.00 loops=1)
--      ->  Sort (actual rows=10.00 loops=1)
--            Sort Key: (yb_hash_code(y)), x
--            Sort Method: top-N heapsort
--            ->  Index Only Scan using test_secondary on test_table_one_primary (actual rows=10000.00 loops=1)
--                  Heap Fetches: 0
--   (6 rows)
--   SELECT yb_hash_code(y), * FROM test_table_one_primary ORDER BY yb_hash_code(y), x LIMIT 10;
--    yb_hash_code |  x   |  y
--               3 |  854 |  854
--               9 | 9643 | 9643
--              11 | 1862 | 1862
--              13 | 8965 | 8965
--              17 | 7947 | 7947
--              19 | 2550 | 2550
--              25 | 8957 | 8957
--              29 | 5861 | 5861
--              33 | 3528 | 3528
--              35 | 4452 | 4452
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\set query ':P SELECT yb_hash_code(x, -y), * FROM test_table_one_primary ORDER BY yb_hash_code(x, -y), x LIMIT 10;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(test_table_one_primary) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x, -y), * FROM test_table_one_primary ORDER BY yb_hash_code(x, -y), x LIMIT 10;
--                                                   QUERY PLAN
--    Limit (actual rows=10.00 loops=1)
--      ->  Sort (actual rows=10.00 loops=1)
--            Sort Key: (yb_hash_code(x, (- y))), x
--            Sort Method: top-N heapsort
--            ->  Index Only Scan using test_secondary on test_table_one_primary (actual rows=10000.00 loops=1)
--                  Heap Fetches: 0
--   (6 rows)
--   SELECT yb_hash_code(x, -y), * FROM test_table_one_primary ORDER BY yb_hash_code(x, -y), x LIMIT 10;
--    yb_hash_code |  x   |  y
--               4 | 7924 | 7924
--               8 | 2877 | 2877
--               9 | 1305 | 1305
--               9 | 7048 | 7048
--              10 | 1557 | 1557
--              18 | 4241 | 4241
--              20 | 2554 | 2554
--              20 | 9608 | 9608
--              22 | 3375 | 3375
--              36 | 7876 | 7876
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- direction mismatch
\set query ':P SELECT yb_hash_code(x), * FROM test_table_one_primary ORDER BY yb_hash_code(x) DESC, x ASC LIMIT 10;'
\i :run_query
\set query ':P SELECT yb_hash_code(x), * FROM test_table_one_primary ORDER BY yb_hash_code(x) ASC, x DESC LIMIT 10;'
\i :run_query

-- redundant key
\set query ':P SELECT * FROM test_table_one_primary WHERE yb_hash_code(x) = 11 ORDER BY x;'
\i :run_query
\set query ':P SELECT * FROM test_table_one_primary WHERE yb_hash_code(x) = 11 ORDER BY x DESC;'
\i :run_query

-- non-redundant key
\set query ':P SELECT * FROM test_table_one_primary WHERE yb_hash_code(y) = 11 ORDER BY x;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(test_table_one_primary) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test_table_one_primary WHERE yb_hash_code(y) = 11 ORDER BY x;
--                                              QUERY PLAN
--    Sort (actual rows=1.00 loops=1)
--      Sort Key: x
--      Sort Method: quicksort
--      ->  Index Only Scan using test_secondary on test_table_one_primary (actual rows=1.00 loops=1)
--            Filter: (yb_hash_code(y) = 11)
--            Rows Removed by Filter: 9999
--            Heap Fetches: 0
--   (7 rows)
--   SELECT * FROM test_table_one_primary WHERE yb_hash_code(y) = 11 ORDER BY x;
--     x   |  y
--    1862 | 1862
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\set query ':P SELECT * FROM test_table_one_primary WHERE yb_hash_code(x + 1) = 11 ORDER BY x;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(test_table_one_primary) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test_table_one_primary WHERE yb_hash_code(x + 1) = 11 ORDER BY x;
--                                              QUERY PLAN
--    Sort (actual rows=1.00 loops=1)
--      Sort Key: x
--      Sort Method: quicksort
--      ->  Index Only Scan using test_secondary on test_table_one_primary (actual rows=1.00 loops=1)
--            Filter: (yb_hash_code((x + 1)) = 11)
--            Rows Removed by Filter: 9999
--            Heap Fetches: 0
--   (7 rows)
--   SELECT * FROM test_table_one_primary WHERE yb_hash_code(x + 1) = 11 ORDER BY x;
--     x   |  y
--    1861 | 1861
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

DROP TABLE test_table_one_primary;

-- testing pushdown where the hash column is of type text
CREATE TABLE text_table (hr text, ti text, tj text, i int, j int, primary key (hr));
INSERT INTO text_table SELECT i::TEXT, i::TEXT, i::TEXT, i, i FROM generate_series(1,10000) i;
\set query ':P SELECT * FROM text_table WHERE yb_hash_code(hr) = 30;'
\i :run_query

-- testing pushdown on a secondary index with a text hash column
CREATE INDEX textidx ON text_table (tj);
\set query ':P SELECT * FROM text_table WHERE yb_hash_code(tj) = 63;'
\i :run_query
\set query ':P SELECT * FROM text_table WHERE yb_hash_code(tj) <= 63;'
\i :run_query
\set query ':P SELECT tj FROM text_table WHERE yb_hash_code(tj) <= 63;'
\i :run_query
\set query ':P SELECT hr FROM text_table WHERE yb_hash_code(tj) < 63;'
\i :run_query
\set query ':P SELECT tj FROM text_table WHERE 63 >= yb_hash_code(tj);'
\i :run_query

-- test ordering
\set query ':P SELECT yb_hash_code(tj), * FROM text_table ORDER BY yb_hash_code(tj), tj LIMIT 5;'
\i :run_query
\set query ':P SELECT yb_hash_code(tj), tj FROM text_table ORDER BY yb_hash_code(tj), tj LIMIT 5;'
\i :run_query

-- reverse order
\set query ':P SELECT yb_hash_code(tj), * FROM text_table ORDER BY yb_hash_code(tj) DESC, tj DESC LIMIT 5;'
\i :run_query
\set query ':P SELECT yb_hash_code(tj), tj FROM text_table ORDER BY yb_hash_code(tj) DESC, tj DESC LIMIT 5;'
\i :run_query

-- redundant key
\set query ':P SELECT * FROM text_table WHERE yb_hash_code(tj) = 63 ORDER BY tj;'
\i :run_query
\set query ':P SELECT * FROM text_table WHERE yb_hash_code(tj) = 63 ORDER BY tj DESC;'
\i :run_query

DROP TABLE text_table;

-- testing on a table with multiple hash key columns on
-- multiple types
CREATE TABLE test_table_multi_col_key(h1 BIGINT, h2 FLOAT, h3 TEXT, r1 TIMESTAMPTZ, r2 DOUBLE PRECISION, v1 INT, v2  DATE, v3 BOOLEAN, PRIMARY KEY ((h1, h2, h3) HASH, r1, r2));
INSERT INTO test_table_multi_col_key SELECT i::BIGINT, i::FLOAT, i::TEXT, '2018-12-18 04:59:54-08'::TIMESTAMPTZ, i::DOUBLE PRECISION, i::INT, '2016-06-02'::DATE,(i%2)::BOOLEAN FROM generate_series(1, 10000) i;
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) < 60;'
\i :run_query

-- limit and order by
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) < 60 LIMIT 3;'
\i :run_query
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) < 60 ORDER BY h1;'
\i :run_query
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) < 60 ORDER BY h1 LIMIT 3;'
\i :run_query
\set query ':P SELECT yb_hash_code(h1,h2,h3), * from test_table_multi_col_key ORDER BY yb_hash_code(h1,h2,h3), h1, h2, h3 LIMIT 3;'
\i :run_query
\set query ':P SELECT yb_hash_code(h1,h2,h3), * from test_table_multi_col_key ORDER BY yb_hash_code(h1,h2,h3), h1, h2 LIMIT 3;'
\i :run_query
\set query ':P SELECT yb_hash_code(h1,h2,h3), * from test_table_multi_col_key ORDER BY yb_hash_code(h1,h2,h3), h1 LIMIT 3;'
\i :run_query
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) = 7 ORDER BY h1, h2, h3;'
\i :run_query
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) = 7 ORDER BY h1 DESC;'
\i :run_query
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) = 7 ORDER BY h1, h3;'
\i :run_query

-- create an index with the same set of primary keys as
-- the primary index
CREATE INDEX multi_key_index_1 ON test_table_multi_col_key((h1,h2,h3) HASH, r1 ASC, r2 ASC);

-- create other indexes on other columns that are not
-- hashed in the primary index
CREATE INDEX multi_key_index_2 ON test_table_multi_col_key((r1, r2, v1) HASH, v3, v2);
CREATE INDEX multi_key_index_3 ON test_table_multi_col_key((r1, r2, v2, v3) HASH, v1);

-- index only scan on multi_key_index
\set query ':P SELECT h1 from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) < 60;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan. Index multi_key_index_1 is no longer used (now test_table_multi_col_key_pkey).
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(test_table_multi_col_key multi_key_index_1) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT h1 from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) < 60;
--                                                 QUERY PLAN
--    Index Scan using test_table_multi_col_key_pkey on test_table_multi_col_key (actual rows=8.00 loops=1)
--      Index Cond: (yb_hash_code(h1, h2, h3) < 60)
--   (2 rows)
--   SELECT h1 from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) < 60;
--     h1
--    5258
--    5214
--    8274
--     651
--     314
--    1261
--    4204
--    2215
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- index scan on primary key index
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) < 60;'
\i :run_query

-- sequential scan as the selectivity of this filter is
-- high
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) < 60000 LIMIT 10;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(test_table_multi_col_key) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) < 60000 LIMIT 10;
--                                                     QUERY PLAN
--    Limit (actual rows=10.00 loops=1)
--      ->  Index Scan using test_table_multi_col_key_pkey on test_table_multi_col_key (actual rows=10.00 loops=1)
--            Index Cond: (yb_hash_code(h1, h2, h3) < 60000)
--   (3 rows)
--   SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) < 60000 LIMIT 10;
--     h1  |  h2  |  h3  |              r1              |  r2  |  v1  |     v2     | v3
--    5258 | 5258 | 5258 | Tue Dec 18 04:59:54 2018 PST | 5258 | 5258 | 06-02-2016 | f
--    5214 | 5214 | 5214 | Tue Dec 18 04:59:54 2018 PST | 5214 | 5214 | 06-02-2016 | f
--    8274 | 8274 | 8274 | Tue Dec 18 04:59:54 2018 PST | 8274 | 8274 | 06-02-2016 | f
--     651 |  651 | 651  | Tue Dec 18 04:59:54 2018 PST |  651 |  651 | 06-02-2016 | t
--     314 |  314 | 314  | Tue Dec 18 04:59:54 2018 PST |  314 |  314 | 06-02-2016 | f
--    1261 | 1261 | 1261 | Tue Dec 18 04:59:54 2018 PST | 1261 | 1261 | 06-02-2016 | t
--    4204 | 4204 | 4204 | Tue Dec 18 04:59:54 2018 PST | 4204 | 4204 | 06-02-2016 | f
--    2215 | 2215 | 2215 | Tue Dec 18 04:59:54 2018 PST | 2215 | 2215 | 06-02-2016 | t
--    5783 | 5783 | 5783 | Tue Dec 18 04:59:54 2018 PST | 5783 | 5783 | 06-02-2016 | t
--    6291 | 6291 | 6291 | Tue Dec 18 04:59:54 2018 PST | 6291 | 6291 | 06-02-2016 | t
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- testing pushdown where the input to the yb_hash_code
-- does not match any index hash key

-- sequential scan as no index has (h1,h2,h3,v1) as the
-- hash key
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3,v1) < 60 LIMIT 10;'
\i :run_query

-- sequential scan as no index has (h1,h3,h2) as the
-- hash key
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h3,h2) < 60 LIMIT 10;'
\i :run_query

\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,v3,v2,r2) < 60 LIMIT 10;'
\i :run_query

\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(r2,r1,v1) < 60 LIMIT 10;'
\i :run_query

-- pushdown for multi_key_index_2 and multi_key_index_3
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v1) < 60 LIMIT 10;'
\i :run_query

\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v2,v3) < 60 LIMIT 10;'
\i :run_query

\set query ':P SELECT yb_hash_code(r1,r2,v1), * from test_table_multi_col_key ORDER BY yb_hash_code(r1,r2,v1), r1, r2, v1 LIMIT 3;'
\i :run_query
\set query ':P SELECT yb_hash_code(r1,r2,v2,v3), * from test_table_multi_col_key ORDER BY yb_hash_code(r1,r2,v2,v3), r1, r2, v2 LIMIT 3;'
\i :run_query
\set query ':P SELECT yb_hash_code(r1,r2,v1), * from test_table_multi_col_key ORDER BY yb_hash_code(r1,r2,v1), r1, r2, v2 LIMIT 3;'
\i :run_query
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v1) = 6 ORDER BY r1, r2, v1;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan, Sort. Index multi_key_index_2 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test_table_multi_col_key multi_key_index_2) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v1) = 6 ORDER BY r1, r2, v1;
--                                 QUERY PLAN
--    Sort (actual rows=2.00 loops=1)
--      Sort Key: r1, r2, v1
--      Sort Method: quicksort
--      ->  Seq Scan on test_table_multi_col_key (actual rows=2.00 loops=1)
--            Filter: (yb_hash_code(r1, r2, v1) = 6)
--            Rows Removed by Filter: 9998
--   (6 rows)
--   SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v1) = 6 ORDER BY r1, r2, v1;
--     h1  |  h2  |  h3  |              r1              |  r2  |  v1  |     v2     | v3
--    5205 | 5205 | 5205 | Tue Dec 18 04:59:54 2018 PST | 5205 | 5205 | 06-02-2016 | t
--    5763 | 5763 | 5763 | Tue Dec 18 04:59:54 2018 PST | 5763 | 5763 | 06-02-2016 | t
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v2,v3) = 9 ORDER BY r1 DESC, r2 DESC;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan, Sort. Index multi_key_index_3 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test_table_multi_col_key multi_key_index_3) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v2,v3) = 9 ORDER BY r1 DESC, r2 DESC;
--                                 QUERY PLAN
--    Sort (actual rows=1.00 loops=1)
--      Sort Key: r1 DESC, r2 DESC
--      Sort Method: quicksort
--      ->  Seq Scan on test_table_multi_col_key (actual rows=1.00 loops=1)
--            Filter: (yb_hash_code(r1, r2, v2, v3) = 9)
--            Rows Removed by Filter: 9999
--   (6 rows)
--   SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v2,v3) = 9 ORDER BY r1 DESC, r2 DESC;
--     h1  |  h2  |  h3  |              r1              |  r2  |  v1  |     v2     | v3
--    5872 | 5872 | 5872 | Tue Dec 18 04:59:54 2018 PST | 5872 | 5872 | 06-02-2016 | f
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- cost model tests to make sure that pushdown occurs on the
-- most selective yb_hash_code filter
-- TODO(#29196): [plan-regression][coverage-loss] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index multi_key_index_3 is no longer used (now test_table_multi_col_key_pkey).
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test_table_multi_col_key multi_key_index_3) */
-- Output with yb_enable_cbo = on:
--                                                  QUERY PLAN
--    Index Scan using test_table_multi_col_key_pkey on test_table_multi_col_key (actual rows=88.00 loops=1)
--      Index Cond: (yb_hash_code(h1, h2, h3) < 65500)
--      Filter: ((yb_hash_code(r1, r2, v2, v3) < 600) AND (yb_hash_code(r1, r2, v1) > 5500))
--      Rows Removed by Filter: 9907
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v2,v3) < 600 AND yb_hash_code(h1,h2,h3) < 65500 AND yb_hash_code(r1, r2, v1) > 5500;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Output changes with yb_enable_cbo = on.
-- Output with yb_enable_cbo = on:
--     h1  |  h2  |  h3  |              r1              |  r2  |  v1  |     v2     | v3
--    3827 | 3827 | 3827 | Tue Dec 18 04:59:54 2018 PST | 3827 | 3827 | 06-02-2016 | t
--    5069 | 5069 | 5069 | Tue Dec 18 04:59:54 2018 PST | 5069 | 5069 | 06-02-2016 | t
--    5709 | 5709 | 5709 | Tue Dec 18 04:59:54 2018 PST | 5709 | 5709 | 06-02-2016 | t
--    3996 | 3996 | 3996 | Tue Dec 18 04:59:54 2018 PST | 3996 | 3996 | 06-02-2016 | f
--    9468 | 9468 | 9468 | Tue Dec 18 04:59:54 2018 PST | 9468 | 9468 | 06-02-2016 | f
--    2835 | 2835 | 2835 | Tue Dec 18 04:59:54 2018 PST | 2835 | 2835 | 06-02-2016 | t
--    2537 | 2537 | 2537 | Tue Dec 18 04:59:54 2018 PST | 2537 | 2537 | 06-02-2016 | t
--    9707 | 9707 | 9707 | Tue Dec 18 04:59:54 2018 PST | 9707 | 9707 | 06-02-2016 | t
--    4278 | 4278 | 4278 | Tue Dec 18 04:59:54 2018 PST | 4278 | 4278 | 06-02-2016 | f
--    1151 | 1151 | 1151 | Tue Dec 18 04:59:54 2018 PST | 1151 | 1151 | 06-02-2016 | t
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v2,v3) < 600 AND yb_hash_code(h1,h2,h3) < 65500 AND yb_hash_code(r1, r2, v1) > 5500 LIMIT 10;
RESET yb_enable_cbo;

\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v2,v3) < 600 AND yb_hash_code(h1,h2,h3) > 65500 AND yb_hash_code(r1, r2, v1) > 5500;'
\i :run_query

-- all given filters here have very high selectivity so this
-- should be a sequential scan
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(test_table_multi_col_key) */
-- Output with yb_enable_cbo = on:
--                                                   QUERY PLAN
--    Index Scan using test_table_multi_col_key_pkey on test_table_multi_col_key (actual rows=9044.00 loops=1)
--      Index Cond: (yb_hash_code(h1, h2, h3) < 65500)
--      Filter: ((yb_hash_code(r1, r2, v2, v3) > 600) AND (yb_hash_code(r1, r2, v1) > 5500))
--      Rows Removed by Filter: 951
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v2,v3) > 600 AND yb_hash_code(h1,h2,h3) < 65500 AND yb_hash_code(r1, r2, v1) > 5500;
RESET yb_enable_cbo;
SELECT * from test_table_multi_col_key WHERE yb_hash_code(r1,r2,v2,v3) > 600 AND yb_hash_code(h1,h2,h3) < 65500 AND yb_hash_code(r1, r2, v1) > 5500 LIMIT 10;

-- yb_hash_code with partial hash key should not error.
-- TODO(#30756): recheck should not be needed.
\set query ':P SELECT * from test_table_multi_col_key WHERE yb_hash_code(h1,h2,h3) < 6000 AND h1 = 48;'
\i :run_query

DROP TABLE test_table_multi_col_key;

-- test recheck of index only scan with yb_hash_code
CREATE TABLE test_index_only_scan_recheck(k INT PRIMARY KEY, v1 INT, v2 INT, v3 INT, v4 INT);
CREATE INDEX ON test_index_only_scan_recheck(v4) INCLUDE (v1);
INSERT INTO test_index_only_scan_recheck SELECT s, s, s, s, s FROM generate_series(1, 100) AS s;
\set query ':P SELECT v1, yb_hash_code(v4) FROM test_index_only_scan_recheck WHERE v4 IN (1, 2, 3) AND yb_hash_code(v4) < 50000;'
\i :run_query

DROP TABLE test_index_only_scan_recheck;

-- Issue #17043
CREATE TABLE t as select x, x as y from generate_series(1, 10) x;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX t_x_hash_y_asc_idx ON t (x HASH, y ASC);
RESET yb_enable_cbo;
\set query ':P SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6);'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index t_x_hash_y_asc_idx is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(t t_x_hash_y_asc_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6);
--                       QUERY PLAN
--    Seq Scan on t (actual rows=1.00 loops=1)
--      Storage Filter: (y = ANY ('{5,6}'::integer[]))
--      Filter: (yb_hash_code(x) = 2675)
--      Rows Removed by Filter: 1
--   (4 rows)
--   SELECT yb_hash_code(x), y FROM t WHERE yb_hash_code(x) = 2675 AND y IN (5, 6);
--    yb_hash_code | y
--            2675 | 5
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
DROP TABLE t;

CREATE TABLE tt (i int, j int);
CREATE INDEX ON tt (i, j);

-- Issue #18360 (yb_hash_code compared to constant out of the range [0..65535])
INSERT INTO tt VALUES (1, 2);
-- Negative values
\set explain 'EXPLAIN (COSTS OFF)'
\set Q1 '/*+IndexScan(tt)*/'
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) > -1;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) >= -2;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) = -3;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) < -4;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) <= -5;'
\i :run_query

-- Higher than upper bound values
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) > 65536;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) >= 65537;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) = 65538;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) < 65539;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) <= 65540;'
\i :run_query

-- Values other than int4
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) > -2147483649;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) >= -2147483650;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) = -2147483651;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) < -2147483652;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) <= -2147483653;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) > 9223372036854775808;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) >= 9223372036854775809;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) = 9223372036854775810;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) < 9223372036854775811;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) <= 9223372036854775812;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) > -0.01;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) >= 123456.78;'
\i :run_query
\set query ':P :Q1 SELECT * FROM tt WHERE yb_hash_code(i) = 3.14;'
\i :run_query

-- GH18347 : yb_hash_code() in row constructor in predicate with an inequality fails
TRUNCATE TABLE tt;
INSERT INTO tt VALUES(0, 0);
INSERT INTO tt VALUES(0, 1);
INSERT INTO tt VALUES(0, 2);
INSERT INTO tt VALUES(0, 3);
INSERT INTO tt VALUES(1, 0);
INSERT INTO tt VALUES(1, 1);
INSERT INTO tt VALUES(2, 2);
INSERT INTO tt VALUES(3, 3);
INSERT INTO tt VALUES(2147483647, 0);
INSERT INTO tt VALUES(2147483647, 1);
INSERT INTO tt VALUES(2147483647, 2);
INSERT INTO tt VALUES(2147483647, 3);
INSERT INTO tt VALUES(-2147483648, 0);
INSERT INTO tt VALUES(-2147483648, 1);
INSERT INTO tt VALUES(-2147483648, 2);
INSERT INTO tt VALUES(-2147483648, 3);

-- Failing query pattern.
\set Q1 '/*+IndexOnlyScan(tt)*/'
\set Q2 '/*+SeqScan(tt)*/'
\set query ':P :Q SELECT i, j, yb_hash_code(i) hash_code_i, yb_hash_code(1) hash_code_1 FROM tt WHERE row(j, yb_hash_code(i)) > row(1, yb_hash_code(1)) ORDER BY 1, 2;'
\i :run_query

-- Try variation.
\set query ':P :Q SELECT i, j, yb_hash_code(i) hash_code_i, yb_hash_code(2) hash_code_2 FROM tt WHERE row(j, yb_hash_code(i)) < row(1, yb_hash_code(2)) ORDER BY 1, 2;'
\i :run_query

-- Try a 1 element IN with row constructor. Should get an index scan since this turns into an equality.
\set query ':P :Q SELECT i, j, yb_hash_code(i) hash_code_i, yb_hash_code(1) hash_code_1 FROM tt WHERE row(j, yb_hash_code(i)) IN (row(1, yb_hash_code(1))) ORDER BY 1, 2;'
\i :run_query

-- Try an IN with yb_hash_code().
-- TODO(#23362): expect index condition to be pushed down rather than PG filter.
\set query ':P :Q SELECT i, j, yb_hash_code(i) hash_code_i, yb_hash_code(1) hash_code_1, yb_hash_code(2) hash_code_2 FROM tt WHERE yb_hash_code(i) IN (yb_hash_code(1), yb_hash_code(2)) ORDER BY 1, 2;'
\i :run_query

drop table tt;

-- GH-34210: large arguments must be handled correctly.
SELECT yb_hash_code(repeat('x', 10000000)) IS NOT NULL;
CREATE TEMP TABLE large_hash_input (n int);
INSERT INTO large_hash_input VALUES (10000000);
SELECT yb_hash_code(repeat('x', n)) IS NOT NULL FROM large_hash_input;
DROP TABLE large_hash_input;

-- GH-34733: yb_hash_code is not unique.  Keys 534 and 1970 share hash code
-- 63516, so a yb_hash_code condition must not prove uniqueness of a key
-- column.
CREATE TABLE hash_pk (k int PRIMARY KEY);
INSERT INTO hash_pk VALUES (1), (534), (1970), (2000);
CREATE TABLE hash_range_pk (k int, r int, PRIMARY KEY (k HASH, r ASC));
INSERT INTO hash_range_pk SELECT k, k FROM hash_pk;
CREATE TABLE hash_codes (id int PRIMARY KEY, h int);
INSERT INTO hash_codes VALUES (1, yb_hash_code(534));
SELECT k, yb_hash_code(k) FROM hash_pk ORDER BY k;
-- A LEFT JOIN whose inner table appears only in its ON clause can be removed
-- only if each outer row matches at most one inner row.  The hash_codes row
-- matches both 534 and 1970, so the join stays and returns 2 rows.
\set Q1 'hash_codes.h'
\set Q2 'yb_hash_code(534)'
\set query ':P SELECT hash_codes.id FROM hash_codes LEFT JOIN hash_pk ON yb_hash_code(hash_pk.k) = :Q;'
-- TODO(#29196): [bug] Fails with yb_enable_cbo = on: ERROR:  indexqual doesn't have key on left side (#34212)
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) SELECT hash_codes.id FROM hash_codes LEFT JOIN hash_pk ON yb_hash_code(hash_pk.k) = hash_codes.h;
--                                         QUERY PLAN
--    YB Batched Nested Loop Left Join
--      Join Filter: (yb_hash_code(hash_pk.k) = hash_codes.h)
--      ->  Seq Scan on hash_codes
--      ->  Index Scan using hash_pk_pkey on hash_pk
--            Index Cond: (yb_hash_code(k) = ANY (ARRAY[hash_codes.h, $1, $2, ..., $1023]))
--   (5 rows)
--   EXPLAIN (COSTS OFF) SELECT hash_codes.id FROM hash_codes LEFT JOIN hash_pk ON yb_hash_code(hash_pk.k) = yb_hash_code(534);
--                         QUERY PLAN
--    Nested Loop Left Join
--      ->  Seq Scan on hash_codes
--      ->  Materialize
--            ->  Index Scan using hash_pk_pkey on hash_pk
--                  Index Cond: (yb_hash_code(k) = 63516)
--   (5 rows)
--   SELECT hash_codes.id FROM hash_codes LEFT JOIN hash_pk ON yb_hash_code(hash_pk.k) = hash_codes.h;
--   ERROR:  indexqual doesn't have key on left side
--   SELECT hash_codes.id FROM hash_codes LEFT JOIN hash_pk ON yb_hash_code(hash_pk.k) = yb_hash_code(534);
--    id
--     1
--     1
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- Different keys can share a hash code, so yb_hash_code(hash_pk.k) =
-- hash_codes.h can match several hash_pk rows, and no join method may treat
-- hash_pk as unique.  So the plans must not show Inner Unique, which only
-- EXPLAIN VERBOSE prints in text format, and each count is 2.
\set explain 'EXPLAIN (VERBOSE, COSTS OFF)'
\set Q1 '/*+ Leading((hash_codes hash_pk)) HashJoin(hash_codes hash_pk) */'
\set Q2 '/*+ Leading((hash_codes hash_pk)) MergeJoin(hash_codes hash_pk) */'
\set Q3 '/*+ Leading((hash_codes hash_pk)) NestLoop(hash_codes hash_pk) SeqScan(hash_pk) */'
\set query ':P :Q SELECT count(*) FROM hash_codes JOIN hash_pk ON yb_hash_code(hash_pk.k) = hash_codes.h;'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan, Sort -> Index Scan, Materialize.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (VERBOSE, COSTS OFF) /*+ Leading((hash_codes hash_pk)) HashJoin(hash_codes hash_pk) */ SELECT count(*) FROM hash_codes JOIN hash_pk ON yb_hash_code(hash_pk.k) = hash_codes.h;
--                               QUERY PLAN
--    Aggregate
--      Output: count(*)
--      ->  Hash Join
--            Hash Cond: (hash_codes.h = yb_hash_code(hash_pk.k))
--            ->  Seq Scan on public.hash_codes
--                  Output: hash_codes.h
--            ->  Hash
--                  Output: hash_pk.k
--                  ->  Index Scan using hash_pk_pkey on public.hash_pk
--                        Output: hash_pk.k
--   (10 rows)
--   EXPLAIN (VERBOSE, COSTS OFF) /*+ Leading((hash_codes hash_pk)) MergeJoin(hash_codes hash_pk) */ SELECT count(*) FROM hash_codes JOIN hash_pk ON yb_hash_code(hash_pk.k) = hash_codes.h;
--                               QUERY PLAN
--    Aggregate
--      Output: count(*)
--      ->  Merge Join
--            Merge Cond: (hash_codes.h = yb_hash_code(hash_pk.k))
--            ->  Sort
--                  Output: hash_codes.h
--                  Sort Key: hash_codes.h
--                  ->  Seq Scan on public.hash_codes
--                        Output: hash_codes.h
--            ->  Materialize
--                  Output: hash_pk.k
--                  ->  Index Scan using hash_pk_pkey on public.hash_pk
--                        Output: hash_pk.k
--   (13 rows)
--   EXPLAIN (VERBOSE, COSTS OFF) /*+ Leading((hash_codes hash_pk)) NestLoop(hash_codes hash_pk) SeqScan(hash_pk) */ SELECT count(*) FROM hash_codes JOIN hash_pk ON yb_hash_code(hash_pk.k) = hash_codes.h;
--                             QUERY PLAN
--    Aggregate
--      Output: count(*)
--      ->  Nested Loop
--            Join Filter: (yb_hash_code(hash_pk.k) = hash_codes.h)
--            ->  Seq Scan on public.hash_codes
--                  Output: hash_codes.h
--            ->  Materialize
--                  Output: hash_pk.k
--                  ->  Seq Scan on public.hash_pk
--                        Output: hash_pk.k
--   (10 rows)
--   /*+ Leading((hash_codes hash_pk)) HashJoin(hash_codes hash_pk) */ SELECT count(*) FROM hash_codes JOIN hash_pk ON yb_hash_code(hash_pk.k) = hash_codes.h;
--    count
--        2
--   (1 row)
--   /*+ Leading((hash_codes hash_pk)) MergeJoin(hash_codes hash_pk) */ SELECT count(*) FROM hash_codes JOIN hash_pk ON yb_hash_code(hash_pk.k) = hash_codes.h;
--   (output identical to previous)
--   /*+ Leading((hash_codes hash_pk)) NestLoop(hash_codes hash_pk) SeqScan(hash_pk) */ SELECT count(*) FROM hash_codes JOIN hash_pk ON yb_hash_code(hash_pk.k) = hash_codes.h;
--   (output identical to previous)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\unset Q3
\set explain 'EXPLAIN (COSTS OFF)'

-- GH-34733, GH-31403: yb_hash_code(k) is not key column k or r, so a NullTest
-- on it is not an index condition on either column.
-- TODO(#34807): use the fact that yb_hash_code never returns NULL to avoid a
-- post-scan filter.
\set Q1 'IS NULL'
\set Q2 'IS NOT NULL'
\set query ':P /*+ IndexScan(hash_range_pk) */ SELECT count(*) FROM hash_range_pk WHERE yb_hash_code(k) :Q;'
\i :run_query

-- The comparison value of an index condition must be known before the scan
-- starts, so a yb_hash_code comparison with a column of the scanned row or
-- with a volatile value is a filter.
CREATE TABLE same_row_cmp (k int PRIMARY KEY, j int);
INSERT INTO same_row_cmp SELECT k, yb_hash_code(k) + (k % 2) FROM hash_pk;
-- A column of the scanned row.  Both operand orders are tested because
-- yb_match_clause_to_index checks each separately.
\set Q1 'yb_hash_code(k) = j'
\set Q2 'j = yb_hash_code(k)'
\set query ':P /*+ IndexScan(same_row_cmp) */ SELECT * FROM same_row_cmp WHERE :Q ORDER BY k;'
\i :run_query
-- A volatile value.  PG evaluates a volatile function at every row where its
-- value is needed, and never in an index condition, which evaluates its
-- comparison value once.  So each row is compared with a new value: the first
-- with 0, which passes, and every later one with 100000 or more, which fails,
-- so the count is 1.
CREATE SEQUENCE hash_code_seq MINVALUE 0 START 0 INCREMENT 100000;
\set query ':P /*+ IndexScan(same_row_cmp) */ SELECT count(*) FROM same_row_cmp WHERE yb_hash_code(k) >= nextval(''hash_code_seq'');'
\i :run_query
DROP SEQUENCE hash_code_seq;
DROP TABLE hash_pk, hash_range_pk, hash_codes, same_row_cmp;
