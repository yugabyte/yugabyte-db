-- TODO(#29196): [plan-regression][coverage-loss] 1 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
--
-- Yugabyte-owned test on ybgin index access method for things not covered
-- elsewhere.
--

\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set P1 ':explain'
\set P2
\set explain 'EXPLAIN (costs off)'

-- Always choose index scan.
SET enable_seqscan = off;
SET yb_test_ybgin_unsupported_disabled_nodes = 0;

-- Set jsonbs to have jsonb_ops index, not jsonb_path_ops index.
DROP INDEX jsonbs_j_idx;
CREATE INDEX ON jsonbs USING ybgin (j);

--
-- DELETE/UPDATE
--

-- tsvector
INSERT INTO vectors (v) VALUES ('a b c i k'), ('abc j k');
SELECT $$
:P UPDATE vectors SET v = ts_delete(v, '{c, j}'::text[]) WHERE v @@ 'k';
$$ AS query \gset
\i :run_query
SELECT v FROM vectors WHERE v @@ 'k' ORDER BY i;
DELETE FROM vectors WHERE v @@ 'k';
-- jsonb
INSERT INTO jsonbs (j) VALUES ('[4,7,"sh",3,"du"]'), ('{"du":[7,9], "sh":13}');
SELECT $$
:P UPDATE jsonbs SET j = j - 'sh' WHERE j ? 'du';
$$ AS query \gset
\i :run_query
SELECT j FROM jsonbs WHERE j ? 'du' ORDER BY i;
DELETE FROM jsonbs WHERE j ? 'du';

--
-- Long strings.
--
DO $$
DECLARE
    c int;
    s text := '0000000000'
           || '1111111111'
           || '2222222222'
           || '3333333333'
           || '4444444444'
           || '5555555555'
           || '6666666666'
           || '7777777777'
           || '8888888888'
           || '9999999999'
           || 'aaaaaaaaaa'
           || 'bbbbbbbbbb'
           || 'cccccccccc'
           || 'dddddddddd'
           || 'eeeeeeeeee'
           || 'ffffffffff';
BEGIN
    -- tsvector_ops
    INSERT INTO vectors (v) VALUES (to_tsvector('simple', s));
    SELECT count(*) FROM vectors WHERE v @@ to_tsquery('simple', s) INTO c;
    RAISE NOTICE 'tsvector_ops count: %', c;
    DELETE FROM vectors WHERE v @@ to_tsquery('simple', s);
    -- jsonb_ops
    INSERT INTO jsonbs (j) VALUES (('"' || s || '"')::jsonb);
    SELECT count(*) FROM jsonbs WHERE j ? s INTO c;
    RAISE NOTICE 'jsonb_ops count: %', c;
    DELETE FROM jsonbs WHERE j ? s;
END $$;

--
-- Prefix match without greater string.
--
INSERT INTO vectors (v) VALUES
    (E'\x7F\x7F\x7F'),
    (E'\x7F\x7F\x7Fa'),
    (E'\x7F\x7F\x7F\x7F'),
    (E'\x7F\x7F');
SELECT $$
:P SELECT v FROM vectors WHERE v @@ E'\x7F\x7F\x7F:*' ORDER BY i;
$$ AS query \gset
\i :run_query
SELECT $$
:P DELETE FROM vectors WHERE v @@ E'\x7F:*';
$$ AS query \gset
\i :run_query

--
-- Prefix match with other odd characters.
--
INSERT INTO vectors (v) VALUES
    (E'\x7F\u00bf'),
    (E'\x7F\u00c0'),
    (E'\x7F\u00cf'),
    (E'\x7F\u00d0'),
    (E'\x7F\u00df'),
    (E'\x7F\u00e0'),
    (E'\x7F\u00ef'),
    (E'\x7F\u00f0'),
    (E'\x7F\u00ff'),
    (E'\x7F\u0100'),
    (E'\x7F\u013f'),
    (E'\x7F\u0140'),
    (E'\x7F\u017f'),
    (E'\x7F\u0180'),
    (E'\x7F\u07ff'),
    (E'\x7F\u0800'),
    (E'\x7F\ufeff'),
    (E'\x7F\uff00'),
    (E'\x7F\uffff'),
    (E'\x7F\U00010000'),
    (E'\x7F\U0001ffff'),
    (E'\x7F\U00100000'),
    (E'\x7F\U0010ffff'),
    (E'\x7F\U0010ffff\x7F');
SELECT count(*) FROM vectors WHERE v @@ E'\x7F\u00bf:*';
SELECT count(*) FROM vectors WHERE v @@ E'\x7F\u00cf:*';
SELECT count(*) FROM vectors WHERE v @@ E'\x7F\u00df:*';
SELECT count(*) FROM vectors WHERE v @@ E'\x7F\u00ef:*';
SELECT count(*) FROM vectors WHERE v @@ E'\x7F\u00ff:*';
SELECT count(*) FROM vectors WHERE v @@ E'\x7F\u013f:*';
SELECT count(*) FROM vectors WHERE v @@ E'\x7F\u017f:*';
SELECT count(*) FROM vectors WHERE v @@ E'\x7F\u07ff:*';
SELECT count(*) FROM vectors WHERE v @@ E'\x7F\ufeff:*';
SELECT count(*) FROM vectors WHERE v @@ E'\x7F\uffff:*';
SELECT count(*) FROM vectors WHERE v @@ E'\x7F\U0001ffff:*';
SELECT count(*) FROM vectors WHERE v @@ E'\x7F\U0010ffff:*';
SELECT count(*) FROM vectors WHERE v @@ E'\x7F:*';
DELETE FROM vectors WHERE v @@ E'\x7F:*';

--
-- Three ways to query tsvectors containing both of two specific words.
--

-- AND inside tsquery
SELECT $$
:P SELECT * FROM vectors WHERE v @@ 'a & bb';
$$ AS query \gset
\i :run_query
-- AND between '@@' ops
SELECT $$
:P SELECT * FROM vectors WHERE v @@ 'a' and v @@ 'bb';
$$ AS query \gset
\i :run_query
-- INTERSECT between '@@' selects
SELECT $$
:P SELECT * FROM vectors WHERE v @@ 'a' INTERSECT SELECT * FROM vectors WHERE v @@ 'bb';
$$ AS query \gset
\i :run_query

--
-- Three ways to query tsvectors containing at least one of two specific words.
--

-- OR inside tsquery
SELECT $$
:P SELECT * FROM vectors WHERE v @@ 'a | c';
$$ AS query \gset
\i :run_query
-- OR between '@@' ops
SELECT $$
:P SELECT * FROM vectors WHERE v @@ 'a' or v @@ 'c';
$$ AS query \gset
\i :run_query
-- UNION between '@@' selects
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Merge Append, Sort -> Append.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(vectors vectors_v_idx) IndexScan(vectors_1 vectors_v_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (costs off) SELECT * FROM vectors WHERE v @@ 'a' UNION SELECT * FROM vectors WHERE v @@ 'c';
--                                 QUERY PLAN
--    Unique
--      ->  Sort
--            Sort Key: vectors.i, vectors.v
--            ->  Append
--                  ->  Index Scan using vectors_v_idx on vectors
--                        Index Cond: (v @@ '''a'''::tsquery)
--                  ->  Index Scan using vectors_v_idx on vectors vectors_1
--                        Index Cond: (v @@ '''c'''::tsquery)
--   (8 rows)
--   SELECT * FROM vectors WHERE v @@ 'a' UNION SELECT * FROM vectors WHERE v @@ 'c';
--    i |                  v
--    1 | 'a':1 'bb':2 'ccc':3
--    2 | 'a':2 'bb':1 'e':3 'i':4 'o':5 'u':6
--    4 | 'a':1,2,3,4,5,6
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
SELECT $$
:P SELECT * FROM vectors WHERE v @@ 'a' UNION SELECT * FROM vectors WHERE v @@ 'c';
$$ AS query \gset
\i :run_query
RESET yb_enable_cbo;

--
-- Complicated query
--

-- Top-level disjunction where the last item is simple
SELECT $$
:P SELECT * FROM vectors WHERE v @@ '((a & e) | (ccc & ccd)) & o';
$$ AS query \gset
\i :run_query
-- Top-level disjunction where the last item is complex
SELECT $$
:P SELECT * FROM vectors WHERE v @@ 'o & ((a & e) | (ccc & ccd))';
$$ AS query \gset
\i :run_query
-- TODO(jason): add top-level conjunction tests

--
-- Index build without online schema change
--
CREATE INDEX NONCONCURRENTLY idx_nonconcurrent ON jsonbs USING ybgin (j jsonb_path_ops);
DROP INDEX idx_nonconcurrent;

--
-- Various array types
--
CREATE TABLE manyarrays (
    a text[],
    b int2[],
    c char[],
    d oidvector[],
    e pg_lsn[],
    f timestamptz[]);
INSERT INTO manyarrays VALUES (
    ARRAY['abc', '123'],
    ARRAY[123, -456],
    ARRAY['g', 'h', 'i'],
    ARRAY['123456 0', '4294967295', '1 2 4']::oidvector[],
    ARRAY['0/12345', 'AC/FD', '0/0']::pg_lsn[],
    ARRAY[make_timestamptz(1970, 1, 2, 3, 4, 5.6, 'UTC'),
          make_timestamptz(1971, 2, 3, 4, 5, 6.7, 'UTC')]);
CREATE INDEX NONCONCURRENTLY ON manyarrays USING ybgin (a);
CREATE INDEX NONCONCURRENTLY ON manyarrays USING ybgin (b);
CREATE INDEX NONCONCURRENTLY ON manyarrays USING ybgin (c);
CREATE INDEX NONCONCURRENTLY ON manyarrays USING ybgin (d);
CREATE INDEX NONCONCURRENTLY ON manyarrays USING ybgin (e);
CREATE INDEX NONCONCURRENTLY ON manyarrays USING ybgin (f);

--
-- Column ordering
--

-- ASC
CREATE INDEX idx_hash ON jsonbs USING ybgin (j ASC);
-- DESC
CREATE INDEX idx_hash ON jsonbs USING ybgin (j DESC);
-- HASH
CREATE INDEX idx_hash ON jsonbs USING ybgin (j HASH);
-- NULLS FIRST
CREATE INDEX idx_hash ON jsonbs USING ybgin (j NULLS FIRST);
-- NULLS LAST
CREATE INDEX idx_hash ON jsonbs USING ybgin (j NULLS LAST);

--
-- Colocation
--

-- Setup
CREATE TABLEGROUP g;
-- Colocated table and index
CREATE TABLE garrays (i serial PRIMARY KEY, a int[]) TABLEGROUP g;
INSERT INTO garrays (a) VALUES ('{11, 22}');
CREATE INDEX ON garrays USING ybgin (a);
INSERT INTO garrays (a) VALUES ('{22, 33}'), ('{33, 11}');
SELECT $$
:P SELECT * FROM garrays WHERE a && '{11}';
$$ AS query \gset
\i :run_query
-- Cleanup
DROP TABLE garrays;
DROP TABLEGROUP g;

--
-- ALTER TABLE ... COLUMN
--

-- Setup
CREATE TABLE altercoltab (a int[], i int);
CREATE INDEX NONCONCURRENTLY ON altercoltab USING ybgin (a);
INSERT INTO altercoltab VALUES ('{1}', 2);
-- Test
ALTER TABLE altercoltab DROP COLUMN i;
SELECT * FROM altercoltab WHERE a && '{1}';
ALTER TABLE altercoltab ADD COLUMN j int;
SELECT * FROM altercoltab WHERE a && '{1}';
ALTER TABLE altercoltab RENAME COLUMN j TO k;
SELECT * FROM altercoltab WHERE a && '{1}';
-- Cleanup
DROP TABLE altercoltab;

--
-- Join on a ybgin-indexed column (GH#33922).  A batched nested loop join turns
-- the join clause into a ScalarArrayOpExpr, which ybgin cannot execute, so the
-- hinted query must fall back to an unbatched ybgin index scan.  The arrays are
-- non-empty: that scan still fails on an outer '{}' (GH#12322).
--
CREATE TABLE ybgin_selfjoin (k int PRIMARY KEY, v int[]);
CREATE INDEX NONCONCURRENTLY ON ybgin_selfjoin USING ybgin (v);
INSERT INTO ybgin_selfjoin VALUES (1, '{1,2}'), (2, '{1,2}'), (3, '{3}'), (4, '{1}');
SET enable_memoize = off;
EXPLAIN (COSTS OFF) /*+ Leading((p c)) YbBatchedNL(p c) */ SELECT p.k, c.k FROM ybgin_selfjoin p JOIN ybgin_selfjoin c ON c.v = p.v ORDER BY p.k, c.k;
/*+ Leading((p c)) YbBatchedNL(p c) */ SELECT p.k, c.k FROM ybgin_selfjoin p JOIN ybgin_selfjoin c ON c.v = p.v ORDER BY p.k, c.k;
RESET enable_memoize;
DROP TABLE ybgin_selfjoin;

--
-- Prefix match on a non-C collation
--

-- Setup
CREATE DATABASE ybgin_en_us_db LOCALE "en_US.UTF-8" TEMPLATE template0;
\c ybgin_en_us_db
CREATE TABLE vectors (i serial PRIMARY KEY, v tsvector);
CREATE INDEX ON vectors USING ybgin (v);
INSERT INTO vectors (v) VALUES
    ('c-c'),
    ('c-d'),
    ('c-zz');
-- Test the scan fails because yb_make_greater_string does not give a reliable
-- upper bound in a non-C collation.  Otherwise, it would miss 'c-zz': en_US
-- ignores "-" at the first comparison level, so 'c-zz' sorts after the greater
-- string for 'c-'.
SELECT $$
:P /*+IndexScan(vectors)*/ SELECT v FROM vectors WHERE v @@ '''c-'':*' ORDER BY i;
$$ AS query \gset
\i :run_query
