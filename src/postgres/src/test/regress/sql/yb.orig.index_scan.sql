-- TODO(#29196): [plan-regression][coverage-loss] 20 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set P1 ':explain'
\set P2
\set explain 'EXPLAIN (COSTS OFF)'

-- Test primary key ordering
CREATE TABLE pk_asc(k int, v int, PRIMARY KEY(k ASC));
INSERT INTO pk_asc VALUES (20, 2),(30, 3),(10, 1);
SELECT * FROM pk_asc;
\set query ':P SELECT * FROM pk_asc ORDER BY k;'
\i :run_query
\set query ':P SELECT * FROM pk_asc ORDER BY k DESC;'
\i :run_query
\set query ':P SELECT * FROM pk_asc ORDER BY k NULLS FIRST;'
\i :run_query

CREATE TABLE pk_desc(k int, v int, PRIMARY KEY(k DESC NULLS LAST));
INSERT INTO pk_desc VALUES (20, 12),(30, 13),(10, 11);
SELECT * FROM pk_desc;
\set query ':P SELECT * FROM pk_desc ORDER BY k;'
\i :run_query
\set query ':P SELECT * FROM pk_desc ORDER BY k DESC;'
\i :run_query
\set query ':P SELECT * FROM pk_desc ORDER BY k NULLS FIRST;'
\i :run_query

SELECT k FROM pk_desc WHERE k < 30 AND k > 10;
-- NOTE: this GUC cannot be set using pg_hint_plan Set(...) because it is
-- currently used during execution, not just planning.
SET yb_test_skip_binding_scan_keys = true;
SELECT k FROM pk_desc WHERE k < 30 AND k > 10;
RESET yb_test_skip_binding_scan_keys;

CREATE TABLE  pk_multi(h int, r int, v text, PRIMARY KEY(h, r DESC));
INSERT INTO pk_multi(h, r, v) VALUES (1, 0, '1-0'),(1, 1, '1-1'),(1, 2, '1-2'),(1, 3, '1-3');
\set query ':P SELECT * FROM pk_multi WHERE h = 1;'
\i :run_query

-- We should still get correct results even if hash key is unset
\set Q1 '/*+IndexScan(pk_multi pk_multi_pkey)*/'
\set query ':P :Q1 SELECT * FROM pk_multi WHERE r IN (5,3,9,2);'
\i :run_query

\set query ':P SELECT * FROM pk_multi WHERE yb_hash_code(h) = yb_hash_code(1);'
\i :run_query

CREATE TABLE inn_hash(k int PRIMARY KEY, v int) SPLIT INTO 1 TABLETS;
CREATE INDEX ON inn_hash(v ASC);
INSERT INTO inn_hash VALUES (1,NULL),(2,102),(3,NULL),(4,104),(5,105),(6,NULL);
SELECT * FROM inn_hash WHERE v IS NOT NULL;
-- NOTE: this GUC cannot be set using pg_hint_plan Set(...) because it is
-- currently used during execution, not just planning.
SET yb_test_skip_binding_scan_keys = true;
SELECT * FROM inn_hash WHERE v IS NOT NULL;
RESET yb_test_skip_binding_scan_keys;

-- Test unique secondary index ordering
CREATE TABLE usc_asc(k int, v int);
CREATE UNIQUE INDEX ON usc_asc(v ASC NULLS FIRST);
INSERT INTO usc_asc VALUES (44, NULL),(22, 20),(33, 30),(11, 10),(44, NULL);
\set query ':P SELECT * FROM usc_asc ORDER BY v;'
\i :run_query
\set query ':P SELECT * FROM usc_asc ORDER BY v DESC NULLS LAST;'
\i :run_query
\set query ':P SELECT * FROM usc_asc ORDER BY v NULLS FIRST;'
\i :run_query

CREATE TABLE usc_multi_asc(k int, r int, v int) SPLIT INTO 1 TABLETS;
CREATE INDEX ON usc_multi_asc(k, r ASC NULLS FIRST);
INSERT INTO usc_multi_asc(k, r, v) VALUES (1, 10, 1),(1, NULL, 2),(1, 20, 3);
-- YB divergence: this query originally had no ORDER BY and relied on the secondary index scan
-- emitting rows in index order. YB sorts the batched ybctid fetch by ybctid for scans that don't
-- require order, and this table has no primary key (ybctid is a random ybrowid), so that implicit
-- order is not reproducible. Add ORDER BY matching the index; the :P EXPLAIN still
-- shows an Index Scan with no Sort node, so index-order retrieval is still verified.
\set query ':P SELECT * FROM usc_multi_asc WHERE k = 1 ORDER BY r ASC NULLS FIRST;'
\i :run_query

-- Test non-unique secondary index ordering
CREATE TABLE sc_desc(k int, v int);
CREATE INDEX ON sc_desc(v DESC NULLS LAST);
INSERT INTO sc_desc VALUES (4, NULL),(2, 20),(3, 30),(1, 10),(4, NULL);
\set query ':P SELECT * FROM sc_desc ORDER BY v;'
\i :run_query
\set query ':P SELECT * FROM sc_desc ORDER BY v DESC NULLS LAST;'
\i :run_query
\set query ':P SELECT * FROM sc_desc ORDER BY v NULLS FIRST;'
\i :run_query

CREATE TABLE sc_multi_desc(k int, r int, v int) SPLIT INTO 1 TABLETS;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX ON sc_multi_desc(k, r DESC);
RESET yb_enable_cbo;
INSERT INTO sc_multi_desc(k, r, v) VALUES (1, 10, 10),(1, 10, 10),(1, NULL, 2),(1, 20, 3);
-- YB divergence (see usc_multi_asc above): explicit ORDER BY added so the no-PK result is
-- reproducible; the index still supplies it with no Sort node (shown by the :P EXPLAIN).
\set query ':P SELECT * FROM sc_multi_desc WHERE k = 1 ORDER BY r DESC NULLS FIRST;'
\i :run_query

-- Testing for the case in issue #12481
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX range_ind ON sc_multi_desc(v ASC, r ASC);
RESET yb_enable_cbo;
\set query ':P SELECT v,r FROM sc_multi_desc WHERE v IN (2,4) and r is null;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index range_ind is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(sc_multi_desc range_ind) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) SELECT v,r FROM sc_multi_desc WHERE v IN (2,4) and r is null;
--                                QUERY PLAN
--    Seq Scan on sc_multi_desc
--      Storage Filter: ((r IS NULL) AND (v = ANY ('{2,4}'::integer[])))
--   (2 rows)
--   SELECT v,r FROM sc_multi_desc WHERE v IN (2,4) and r is null;
--    v | r
--    2 |
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- Test NULLS last ordering.
CREATE TABLE sc_desc_nl(h int, r int, v int) SPLIT INTO 1 TABLETS;
CREATE INDEX on sc_desc_nl(h HASH, r DESC NULLS LAST);
INSERT INTO sc_desc_nl(h,r,v) values (1,1,1), (1,2,2), (1,3,3), (1,4,4), (1,5,5), (1, null, 6);
-- YB divergence (see usc_multi_asc above): explicit ORDER BY added so the no-PK result is
-- reproducible. Rows come DESC NULLS LAST on r directly from the index (Index Scan, no Sort
-- node); the :P EXPLAIN proves the NULLS LAST encoding.
\set query ':P SELECT * FROM sc_desc_nl WHERE h = 1 ORDER BY r DESC NULLS LAST;'
\i :run_query
\set query ':P SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) ORDER BY h, r DESC NULLS LAST;'
\i :run_query
\set query ':P SELECT * FROM sc_desc_nl WHERE h = 1 AND r >= 2 ORDER BY r DESC NULLS LAST;'
\i :run_query
\set query ':P SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r >= 2 ORDER BY h, r DESC NULLS LAST;'
\i :run_query
\set query ':P SELECT * FROM sc_desc_nl WHERE h = 1 AND r < 4 ORDER BY r DESC NULLS LAST;'
\i :run_query
\set query ':P SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r < 4 ORDER BY h, r DESC NULLS LAST;'
\i :run_query
\set query ':P SELECT * FROM sc_desc_nl WHERE h = 1 AND r > 1 AND r <= 4 ORDER BY r DESC NULLS LAST;'
\i :run_query
\set query ':P SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r > 1 AND r <= 4 ORDER BY h, r DESC NULLS LAST;'
\i :run_query

-- <value> >/>=/=/<=/< null is never true per SQL semantics.
SELECT * FROM sc_desc_nl WHERE h = 1 AND r = null;
SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r = null;
SELECT * FROM sc_desc_nl WHERE h = 1 AND r >= null;
SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r >= null;
SELECT * FROM sc_desc_nl WHERE h = 1 AND r > null;
SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r > null;
SELECT * FROM sc_desc_nl WHERE h = 1 AND r <= null;
SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r <= null;
SELECT * FROM sc_desc_nl WHERE h = 1 AND r < null;
SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r < null;

-- IS NULL should be pushed down and return the expected result.
\set query ':P SELECT * FROM sc_desc_nl WHERE h = 1 AND r IS null;'
\i :run_query

\set query ':P SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r IS null;'
\i :run_query

DROP TABLE sc_desc_nl;

--------------------------------------
-- Testing Selective Updation of Indices
--------------------------------------
-- create table with lot of columns
create table test (pk int primary key, col2 int, col3 int, col4 int, col5 int,
col6 int, col7 name, col8 int, col9 int);
insert into test values(1,1,1,1,1,1,'Aa',1,99);
insert into test values(2,2,2,2,2,2,'Bb',2,99);
insert into test values(3,3,3,3,3,3,'Cc',3,99);
insert into test values(4,4,4,4,4,4,'Dd',4,99);
insert into test values(5,5,5,5,5,5,'Ee',5,88);
insert into test values(6,6,6,6,6,6,'Ff',6,88);

-- Creating indices with included columns
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
create index idx_col3 on test(col3) include (col4,col5,col6);
create index idx_col5 on test(col5) include (col6,col7);
RESET yb_enable_cbo;
-- Ordering is disallowed for included columns
create index on test(col5) include (col6 hash, col7);

-- Performing a few updates and checking if subsequent commands exhibit expected behavior
update test set col3=11, col4=11 where pk=1;
select * from test;

-- testing partial index on where clause
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
create index idx_col9 on test(col9) where col9 = 88;
RESET yb_enable_cbo;
update test set col9=199 where pk=2;
update test set col9=199 where pk=5;
select * from test;
\set query ':P select * from test where col9 = 88;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index idx_col9 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test idx_col9) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) select * from test where col9 = 88;
--             QUERY PLAN
--    Seq Scan on test
--      Storage Filter: (col9 = 88)
--   (2 rows)
--   select * from test where col9 = 88;
--    pk | col2 | col3 | col4 | col5 | col6 | col7 | col8 | col9
--     6 |    6 |    6 |    6 |    6 |    6 | Ff   |    6 |   88
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\set query ':P select * from test where col9 = 99;'
\i :run_query

-- testing index on expressions
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
create index idx_col7 ON test(col7);
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index idx_col7 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test idx_col7) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) select * from test where col7 = 'Dd';
--                 QUERY PLAN
--    Seq Scan on test
--      Storage Filter: (col7 = 'Dd'::name)
--   (2 rows)
--   select * from test where col7 = 'Dd';
--    pk | col2 | col3 | col4 | col5 | col6 | col7 | col8 | col9
--     4 |    4 |    4 |    4 |    4 |    4 | Dd   |    4 |   99
--   (1 row)
SET yb_enable_cbo = legacy_mode;
SELECT $$
:P select * from test where col7 = 'Dd';
$$ AS query \gset
\i :run_query
RESET yb_enable_cbo;
SELECT $$
:explain select * from test where lower(col7) = 'dd';
$$ AS query \gset
:query
drop index idx_col7;
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
create index idx_col7 ON test(lower(col7));
RESET yb_enable_cbo;
update test set col7='DdD' where pk=4;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index idx_col7 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test idx_col7) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) select * from test where lower(col7) = lower('DdD');
--                         QUERY PLAN
--    Seq Scan on test
--      Storage Filter: (lower((col7)::text) = 'ddd'::text)
--   (2 rows)
--   select * from test where lower(col7) = lower('DdD');
--    pk | col2 | col3 | col4 | col5 | col6 | col7 | col8 | col9
--     4 |    4 |    4 |    4 |    4 |    4 | DdD  |    4 |   99
--   (1 row)
SET yb_enable_cbo = legacy_mode;
SELECT $$
:P select * from test where lower(col7) = lower('DdD');
$$ AS query \gset
\i :run_query
RESET yb_enable_cbo;
select * from test;

-- testing multi-column indices
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
create index idx_col4_idx_col5_idx_col6 on test(col4, col5, col6);
RESET yb_enable_cbo;
update test set col4=112 where pk=1;
\set query ':P SELECT * FROM test WHERE col4 = 112;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index idx_col4_idx_col5_idx_col6 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test idx_col4_idx_col5_idx_col6) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) SELECT * FROM test WHERE col4 = 112;
--              QUERY PLAN
--    Seq Scan on test
--      Storage Filter: (col4 = 112)
--   (2 rows)
--   SELECT * FROM test WHERE col4 = 112;
--    pk | col2 | col3 | col4 | col5 | col6 | col7 | col8 | col9
--     1 |    1 |   11 |  112 |    1 |    1 | Aa   |    1 |   99
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

update test set col4=222, col5=223 where pk=2;
\set query ':P SELECT * FROM test WHERE col4 = 222 and col5 = 223;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index idx_col5 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test idx_col5) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) SELECT * FROM test WHERE col4 = 222 and col5 = 223;
--                       QUERY PLAN
--    Seq Scan on test
--      Storage Filter: ((col4 = 222) AND (col5 = 223))
--   (2 rows)
--   SELECT * FROM test WHERE col4 = 222 and col5 = 223;
--    pk | col2 | col3 | col4 | col5 | col6 | col7 | col8 | col9
--     2 |    2 |    2 |  222 |  223 |    2 | Bb   |    2 |  199
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

update test set col4=232, col5=345, col6=456 where pk=3;
\set query ':P SELECT * FROM test WHERE col4 = 232 and col5 = 345 and col6 = 456;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index idx_col4_idx_col5_idx_col6 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test idx_col4_idx_col5_idx_col6) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) SELECT * FROM test WHERE col4 = 232 and col5 = 345 and col6 = 456;
--                                QUERY PLAN
--    Seq Scan on test
--      Storage Filter: ((col4 = 232) AND (col5 = 345) AND (col6 = 456))
--   (2 rows)
--   SELECT * FROM test WHERE col4 = 232 and col5 = 345 and col6 = 456;
--    pk | col2 | col3 | col4 | col5 | col6 | col7 | col8 | col9
--     3 |    3 |    3 |  232 |  345 |  456 | Cc   |    3 |   99
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\set query ':P SELECT * FROM test WHERE col5 = 345;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index idx_col5 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test idx_col5) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) SELECT * FROM test WHERE col5 = 345;
--              QUERY PLAN
--    Seq Scan on test
--      Storage Filter: (col5 = 345)
--   (2 rows)
--   SELECT * FROM test WHERE col5 = 345;
--    pk | col2 | col3 | col4 | col5 | col6 | col7 | col8 | col9
--     3 |    3 |    3 |  232 |  345 |  456 | Cc   |    3 |   99
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

update test set col5=444, col6=35 where pk=4;
\set query ':P SELECT * FROM test WHERE col5 = 444 and col6 = 35;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index idx_col5 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test idx_col5) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) SELECT * FROM test WHERE col5 = 444 and col6 = 35;
--                       QUERY PLAN
--    Seq Scan on test
--      Storage Filter: ((col5 = 444) AND (col6 = 35))
--   (2 rows)
--   SELECT * FROM test WHERE col5 = 444 and col6 = 35;
--    pk | col2 | col3 | col4 | col5 | col6 | col7 | col8 | col9
--     4 |    4 |    4 |    4 |  444 |   35 | DdD  |    4 |   99
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

update test set col6=5554 where pk=5;
\set query ':P SELECT * FROM test WHERE col6 = 5554;'
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode. An index build above runs with legacy_mode and writes
-- no reltuples. Without reltuples this statement gives another output with yb_enable_cbo = on.
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- test index only scan with non-target column refs in qual (github issue #9176)
-- baseline, col5 is in target columns
\set query ':P SELECT col4, col5 FROM test WHERE col4 = 232 and col5 % 3 = 0;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index idx_col4_idx_col5_idx_col6 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(test idx_col4_idx_col5_idx_col6) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) SELECT col4, col5 FROM test WHERE col4 = 232 and col5 % 3 = 0;
--                         QUERY PLAN
--    Seq Scan on test
--      Storage Filter: ((col4 = 232) AND ((col5 % 3) = 0))
--   (2 rows)
--   SELECT col4, col5 FROM test WHERE col4 = 232 and col5 % 3 = 0;
--    col4 | col5
--     232 |  345
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
-- same lines are expected without col5 in the target list
\set query ':P SELECT col4 FROM test WHERE col4 = 232 and col5 % 3 = 0;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index idx_col4_idx_col5_idx_col6 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(test idx_col4_idx_col5_idx_col6) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) SELECT col4 FROM test WHERE col4 = 232 and col5 % 3 = 0;
--                         QUERY PLAN
--    Seq Scan on test
--      Storage Filter: ((col4 = 232) AND ((col5 % 3) = 0))
--   (2 rows)
--   SELECT col4 FROM test WHERE col4 = 232 and col5 % 3 = 0;
--    col4
--     232
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- test index scans where the filter trivially rejects everything and
-- no request should be sent to DocDB
\set explain 'EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE)'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index idx_col3 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test idx_col3) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test WHERE col3 = ANY('{}');
--                       QUERY PLAN
--    Seq Scan on test (actual rows=0.00 loops=1)
--      Storage Filter: (col3 = ANY ('{}'::integer[]))
--   (2 rows)
--   SELECT * FROM test WHERE col3 = ANY('{}');
--    pk | col2 | col3 | col4 | col5 | col6 | col7 | col8 | col9
--   (0 rows)
SET yb_enable_cbo = legacy_mode;
SELECT $$
:P SELECT * FROM test WHERE col3 = ANY('{}');
$$ AS query \gset
\i :run_query
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index idx_col3 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test idx_col3) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test WHERE col3 = ANY('{NULL}');
--                         QUERY PLAN
--    Seq Scan on test (actual rows=0.00 loops=1)
--      Storage Filter: (col3 = ANY ('{NULL}'::integer[]))
--   (2 rows)
--   SELECT * FROM test WHERE col3 = ANY('{NULL}');
--    pk | col2 | col3 | col4 | col5 | col6 | col7 | col8 | col9
--   (0 rows)
SET yb_enable_cbo = legacy_mode;
SELECT $$
:P SELECT * FROM test WHERE col3 = ANY('{NULL}');
$$ AS query \gset
\i :run_query
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index idx_col3 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexOnlyScan(test idx_col3) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT col3 FROM test WHERE col3 = ANY('{NULL}');
--                         QUERY PLAN
--    Seq Scan on test (actual rows=0.00 loops=1)
--      Storage Filter: (col3 = ANY ('{NULL}'::integer[]))
--   (2 rows)
--   SELECT col3 FROM test WHERE col3 = ANY('{NULL}');
--    col3
--   (0 rows)
SET yb_enable_cbo = legacy_mode;
SELECT $$
:P SELECT col3 FROM test WHERE col3 = ANY('{NULL}');
$$ AS query \gset
\i :run_query
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index idx_col3 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test idx_col3) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test WHERE col3 = ANY('{NULL, NULL}');
--                           QUERY PLAN
--    Seq Scan on test (actual rows=0.00 loops=1)
--      Storage Filter: (col3 = ANY ('{NULL,NULL}'::integer[]))
--   (2 rows)
--   SELECT * FROM test WHERE col3 = ANY('{NULL, NULL}');
--    pk | col2 | col3 | col4 | col5 | col6 | col7 | col8 | col9
--   (0 rows)
SET yb_enable_cbo = legacy_mode;
SELECT $$
:P SELECT * FROM test WHERE col3 = ANY('{NULL, NULL}');
$$ AS query \gset
\i :run_query
RESET yb_enable_cbo;

-- testing update on primary key
update test set pk=17 where pk=1;
update test set pk=25, col4=777 where pk=2;
select * from test;
\set explain 'EXPLAIN (COSTS OFF)'
\set query ':P select * from test where pk=17;'
\i :run_query
\set query ':P select * from test where pk=25;'
\i :run_query

-- test a query after first connecting
\c
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index idx_col3 is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(test idx_col3) */
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Seq Scan on test (actual rows=0.00 loops=1)
--      Storage Filter: (col3 = ANY ('{}'::integer[]))
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test WHERE col3 = ANY('{}');
RESET yb_enable_cbo;

-- test index scan where the column type does not match value type
CREATE TABLE pk_real(c0 REAL, PRIMARY KEY(c0 asc));
INSERT INTO pk_real(c0) VALUES(0.4);
\set query ':P SELECT ALL pk_real.c0 FROM pk_real WHERE ((0.6)>(pk_real.c0));'
\i :run_query
-- 0.4::FLOAT4 is not equal to 0.4::DOUBLE PRECISION
\set query ':P SELECT ALL pk_real.c0 FROM pk_real WHERE pk_real.c0 = ANY(ARRAY[0.6, 0.4]);'
\i :run_query
INSERT INTO pk_real(c0) VALUES(0.5);
-- 0.5::FLOAT4 is equal to 0.5::DOUBLE PRECISION
\set query ':P SELECT ALL pk_real.c0 FROM pk_real WHERE pk_real.c0 = 0.5;'
\i :run_query

CREATE TABLE pk_smallint(c0 SMALLINT, PRIMARY KEY(c0 asc));
INSERT INTO pk_smallint VALUES(123), (-123);
\set query ':P SELECT c0 FROM pk_smallint WHERE (65568 > c0);'
\i :run_query
\set query ':P SELECT c0 FROM pk_smallint WHERE (c0 > -65539);'
\i :run_query
\set query ':P SELECT c0 FROM pk_smallint WHERE (c0 = ANY(ARRAY[-65539, 65568]));'
\i :run_query

-- test any/some/all
create TABLE pk_int(c0 int, primary key(c0 ASC));
INSERT INTO pk_int VALUES (1), (2), (3), (4);
SELECT * FROM pk_int WHERE c0 IN (3, 4);
SELECT * FROM pk_int WHERE c0 NOT IN (3, 4);
SELECT * FROM pk_int WHERE c0 < ANY(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 <= ANY(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 = ANY(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 >= ANY(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 > ANY(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 < SOME(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 <= SOME(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 = SOME(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 >= SOME(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 > SOME(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 < ALL(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 <= ALL(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 = ALL(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 >= ALL(ARRAY[3, 4]);
SELECT * FROM pk_int WHERE c0 > ALL(ARRAY[3, 4]);

-- test row comparison expressions
CREATE TABLE pk_range_int_asc (r1 INT, r2 INT, r3 INT, v INT, PRIMARY KEY(r1 asc, r2 asc, r3 asc));
INSERT INTO pk_range_int_asc SELECT i/25, (i/5) % 5, i % 5, i FROM generate_series(1, 125) AS i;
\set explain 'EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE)'
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (2,3,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, v, r3) <= (2,3,60,1);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) < (2,3,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (3,3,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) >= (3,3,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) > (3,3,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) >= (1,4,5) AND (r1, r2, r3) <= (2,4,5);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) >= (1,2,3) AND (r1, r2, r3) <= (1,3,2) AND r3 IN (3,2,6);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) >= (1,1,5) AND (r1, r2, r3) <= (1,4,5) ORDER BY r1 DESC, r2 DESC, r3 DESC;'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) = (1,6,5);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (1,6,5) AND (r1,r2,r3) < (1,6,5);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (1,1,5) AND (r1,r2,r3) < (1,2,4) AND (r1,r2,r3) > (1,2,3) AND (r1,r2,r3) < (1,2,4) AND (r1,r2,r3) >= (1,2,3);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (1,1,5) AND (r1, r2, r3) > (1,2,3) AND v IS NOT NULL;'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_asc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2) AND (r1,r2,r3) = (1,2,3);'
\i :run_query
DROP TABLE pk_range_int_asc;

-- Test composite keys and integer overflow (issue #32153 / DB-21846).
CREATE TABLE pk_comp (a INT, b TEXT, PRIMARY KEY (a ASC, b ASC));
INSERT INTO pk_comp VALUES (-5, 'q'), (-1, 'p'), (0, 'a'), (3, 'z');
-- Lower bound below int4 range: every row qualifies.
\set query ':P SELECT * FROM pk_comp WHERE (a, b) >= (-4294967296, ''p'') ORDER BY a, b;'
\i :run_query
-- Upper bound above int4 range: every row qualifies.
\set query ':P SELECT * FROM pk_comp WHERE (a, b) < (4294967297, ''p'') ORDER BY a, b;'
\i :run_query
-- Upper bound below int4 range: no row qualifies.
\set query ':P SELECT * FROM pk_comp WHERE (a, b) < (-4294967296, ''p'') ORDER BY a, b;'
\i :run_query
-- Lower bound above int4 range: no row qualifies.
\set query ':P SELECT * FROM pk_comp WHERE (a, b) >= (4294967297, ''p'') ORDER BY a, b;'
\i :run_query
-- NULL on a varlena key column must not crash while binding row bounds
-- (YbDatumToBinary used to detoast a null pointer).
\set query ':P SELECT * FROM pk_comp WHERE (a, b) > (0, NULL) ORDER BY a, b;'
\i :run_query
\set query ':P SELECT * FROM pk_comp WHERE (a, b) <= (0, NULL) ORDER BY a, b;'
\i :run_query
DROP TABLE pk_comp;

-- Same tests as above but the overflowing subkey is in the middle of PK
CREATE TABLE pk_comp (a TEXT, b INT, c TEXT, PRIMARY KEY (a ASC, b ASC, c ASC));
INSERT INTO pk_comp VALUES ('q', -5, 'a'), ('p', -1, 'b'), ('p', 5, 'b'), ('a', 1, 'c'), ('z', 3, 'd');
-- Lower bound below int4 range: 4 rows qualify.
\set query ':P SELECT * FROM pk_comp WHERE (a, b, c) >= (''p'', -4294967296, 'a') ORDER BY a, b, c;'
\i :run_query
-- Upper bound above int4 range: 3 rows qualify.
\set query ':P SELECT * FROM pk_comp WHERE (a, b, c) < (''p'', 4294967297, 'a') ORDER BY a, b, c;'
\i :run_query
-- Upper bound below int4 range: 1 row qualifies.
\set query ':P SELECT * FROM pk_comp WHERE (a, b, c) < (''p'', -4294967296, 'a') ORDER BY a, b, c;'
\i :run_query
-- Lower bound above int4 range: 2 rows qualify.
\set query ':P SELECT * FROM pk_comp WHERE (a, b, c) >= (''p'', 4294967297, 'c') ORDER BY a, b, c;'
\i :run_query
DROP TABLE pk_comp;

-- Row comparison on a range primary key whose columns are not at the same
-- positions in the table as in the index (#39289).  The leading column's
-- IS NOT NULL must be bound to that column, not to table column 1.  One
-- table goes through column drops/adds and primary key changes, and the row
-- comparisons are rerun after each step.
CREATE TABLE pk_alter (c1 INT, k1 INT, c2 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 DESC));
INSERT INTO pk_alter SELECT NULL, i % 3, i % 6, i % 7, i FROM generate_series(0, 11) i;
-- Column 1 is a live, all-NULL non-key column: rows must not be filtered on it.
\set query ':P SELECT * FROM pk_alter WHERE (k1, k2) < (1, 2) ORDER BY v;'
\i :run_query
-- Drop the column before the key.
ALTER TABLE pk_alter DROP COLUMN c1;
\set query ':P SELECT * FROM pk_alter WHERE (k1, k2) < (1, 2) ORDER BY v;'
\i :run_query
\set query ':P SELECT * FROM pk_alter WHERE (k1, k2) >= (2, 1) ORDER BY v;'
\i :run_query
-- Drop the column between the key columns.
ALTER TABLE pk_alter DROP COLUMN c2;
\set query ':P SELECT * FROM pk_alter WHERE (k1, k2) < (1, 2) ORDER BY v;'
\i :run_query
\set query ':P SELECT * FROM pk_alter WHERE (k1, k2) >= (2, 1) ORDER BY v;'
\i :run_query
-- Add a column and put it in the middle of a new all-DESC key; its index
-- column order (k1, k3, k2) no longer follows table order.
ALTER TABLE pk_alter ADD COLUMN k3 INT;
UPDATE pk_alter SET k3 = v % 2;
ALTER TABLE pk_alter DROP CONSTRAINT pk_alter_pkey;
ALTER TABLE pk_alter ADD PRIMARY KEY (k1 DESC, k3 DESC, k2 DESC);
\set query ':P SELECT * FROM pk_alter WHERE (k1, k3, k2) < (1, 1, 2) ORDER BY v;'
\i :run_query
\set query ':P SELECT * FROM pk_alter WHERE (k1, k3) >= (2, 1) ORDER BY v;'
\i :run_query
-- Dropping a key column drops the primary key.
ALTER TABLE pk_alter ADD COLUMN c3 INT;
ALTER TABLE pk_alter DROP COLUMN k3;
\set query ':P SELECT * FROM pk_alter WHERE (k1, k2) < (1, 2) ORDER BY v;'
\i :run_query
-- New key led by the last table column.
UPDATE pk_alter SET c3 = 90 + (v * 5) % 12;
ALTER TABLE pk_alter ADD PRIMARY KEY (c3 ASC, k1 ASC);
\set query ':P SELECT * FROM pk_alter WHERE (c3, k1) < (93, 0) ORDER BY v;'
\i :run_query
\set query ':P SELECT * FROM pk_alter WHERE (c3, k1) >= (99, 2) ORDER BY v;'
\i :run_query
-- Mixed-direction key (ASC, DESC, ASC).
ALTER TABLE pk_alter DROP CONSTRAINT pk_alter_pkey;
ALTER TABLE pk_alter ADD PRIMARY KEY (k1 ASC, k2 DESC, v ASC);
\set query ':P SELECT * FROM pk_alter WHERE (k1, k2, v) <= (1, 3, 10) ORDER BY v;'
\i :run_query
\set query ':P SELECT * FROM pk_alter WHERE (k1, k2, v) > (1, 3, 10) ORDER BY v;'
\i :run_query
\set query ':P SELECT * FROM pk_alter WHERE (k1, k2) < (2, 0) AND (k1, k2) >= (1, 1) ORDER BY v;'
\i :run_query
\set query ':P SELECT * FROM pk_alter WHERE k2 > 1 AND (k1, k2, v) <= (1, 3, 10) ORDER BY v;'
\i :run_query
-- A row comparison that does not start at the first key column is not
-- pushed down; the condition on the first key column is.
\set query ':P SELECT * FROM pk_alter WHERE k1 = 1 AND (k2, v) < (3, 10) ORDER BY v;'
\i :run_query
ALTER TABLE pk_alter DROP CONSTRAINT pk_alter_pkey;
ALTER TABLE pk_alter ADD PRIMARY KEY (k1 DESC, k2 ASC, v DESC);
\set query ':P SELECT * FROM pk_alter WHERE (k1, k2, v) <= (1, 3, 10) ORDER BY v;'
\i :run_query
\set query ':P SELECT * FROM pk_alter WHERE (k1, k2, v) > (1, 3, 10) ORDER BY v;'
\i :run_query
\set query ':P SELECT * FROM pk_alter WHERE k1 = 1 AND (k2, v) < (3, 10) ORDER BY v;'
\i :run_query
-- Single-column key.
ALTER TABLE pk_alter DROP CONSTRAINT pk_alter_pkey;
ALTER TABLE pk_alter ADD PRIMARY KEY (v ASC);
\set query ':P SELECT * FROM pk_alter WHERE (v, v) < (3, 3) ORDER BY v;'
\i :run_query
DROP TABLE pk_alter;
-- Partition with a dropped column, attached to a parent.
CREATE TABLE pk_alter (x INT, y INT, z INT, PRIMARY KEY (x ASC, y ASC)) PARTITION BY RANGE (x);
CREATE TABLE pk_alter_1 (junk INT, x INT, y INT, z INT, PRIMARY KEY (x ASC, y ASC));
ALTER TABLE pk_alter_1 DROP COLUMN junk;
ALTER TABLE pk_alter ATTACH PARTITION pk_alter_1 FOR VALUES FROM (0) TO (100);
INSERT INTO pk_alter SELECT i % 10, i, i FROM generate_series(1, 50) i;
\set query ':P SELECT * FROM pk_alter WHERE (x, y) < (3, 3) ORDER BY x, y;'
\i :run_query
DROP TABLE pk_alter;
-- Secondary index on a table with a dropped column, in a different column
-- order than the table.  Binds use index attnums, so the leading column's
-- IS NOT NULL is on c and must filter the rows where c is NULL.
CREATE TABLE sec_alter (junk INT, a INT, b INT, c INT, v INT PRIMARY KEY);
ALTER TABLE sec_alter DROP COLUMN junk;
CREATE INDEX sec_alter_cb ON sec_alter (c ASC, b DESC);
INSERT INTO sec_alter SELECT i % 5, i % 3, NULLIF(i % 4, 0), i FROM generate_series(0, 11) i;
\set query ':P /*+ IndexScan(sec_alter sec_alter_cb) */ SELECT * FROM sec_alter WHERE (c, b) < (2, 1) ORDER BY v;'
\i :run_query
\set query ':P /*+ IndexOnlyScan(sec_alter sec_alter_cb) */ SELECT c, b FROM sec_alter WHERE (c, b) >= (2, 1) ORDER BY c, b;'
\i :run_query
DROP TABLE sec_alter;

-- test row comparison expressions where we have differing column orderings
CREATE TABLE pk_range_asc_desc_asc (r1 BIGINT, r2 INT, r3 INT, v INT, PRIMARY KEY(r1 asc, r2 desc, r3 asc));
INSERT INTO pk_range_asc_desc_asc SELECT i/25, (i/5) % 5, i % 5, i FROM generate_series(1, 125) AS i;
\set query ':P SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) <= (2,3,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, v, r3) <= (2,3,60,1);'
\i :run_query
\set query ':P SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) >= (1,7,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) > (8,7,3);'
\i :run_query
\set query ':P SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) >= (1,7,2) AND (r1, r2, r3) <= (3,2,1);'
\i :run_query
\set query ':P SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) >= (1,7,2) AND (r1, r2, r3) <= (3,2,1) ORDER BY r1 DESC, r2 ASC, r3 DESC;'
\i :run_query
\set query ':P SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2) AND (r1,r2,r3) = (1,2,3);'
\i :run_query
DROP TABLE pk_range_asc_desc_asc;

CREATE TABLE pk_range_desc_asc_desc (r1 BIGINT, r2 INT, r3 INT, v INT, PRIMARY KEY(r1 desc, r2 asc, r3 desc));
INSERT INTO pk_range_desc_asc_desc SELECT i/25, (i/5) % 5, i % 5, i FROM generate_series(1, 125) AS i;
\set query ':P SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, r3) <= (2,3,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, v, r3) <= (2,3,60,1);'
\i :run_query
\set query ':P SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, r3) >= (1,7,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, r3) >= (1,7,2) AND (r1, r2, r3) <= (3,2,1);'
\i :run_query
\set query ':P SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, r3) >= (1,7,2) AND (r1, r2, r3) <= (3,2,1) ORDER BY r1 DESC, r2 ASC, r3 DESC;'
\i :run_query
\set query ':P SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2) AND (r1,r2,r3) = (1,2,3);'
\i :run_query
DROP TABLE pk_range_desc_asc_desc;

CREATE TABLE pk_range_int_desc (r1 INT, r2 INT, r3 INT, v INT, PRIMARY KEY(r1 desc, r2 desc, r3 desc));
INSERT INTO pk_range_int_desc SELECT i/25, (i/5) % 5, i % 5, i FROM generate_series(1, 125) AS i;
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) <= (2,3,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r2, v, r3) <= (2,3,60,1);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) < (2,3,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) <= (3,3,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) >= (3,3,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) > (3,3,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) >= (1,4,5) AND (r1, r2, r3) <= (2,4,5);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) >= (1,2,3) AND (r1, r2, r3) <= (1,3,2) AND r3 IN (3,2,6);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) >= (1,4,5) AND (r1, r2, r3) <= (1,6,5) ORDER BY r1 ASC, r2 ASC, r3 ASC;'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) = (1,6,5);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) <= (1,6,5) AND (r1,r2,r3) < (1,6,5);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) <= (1,1,5) AND (r1,r2,r3) < (1,2,4) AND (r1,r2,r3) > (1,2,3) AND (r1,r2,r3) < (1,2,4) AND (r1,r2,r3) >= (1,2,3);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2) AND (r1,r2,r3) = (1,2,3);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_desc WHERE r2 IN (1,3,5) ORDER BY r1 DESC, r2 DESC LIMIT 10;'
\i :run_query
DROP TABLE pk_range_int_desc;

CREATE TABLE pk_range_int_text (r1 INT, r2 TEXT, r3 BIGINT, v INT, PRIMARY KEY(r1 asc, r2 asc, r3 asc));
INSERT INTO pk_range_int_text SELECT i/25, concat('abc', ((i/5) % 5)::TEXT), i % 5, i FROM generate_series(1, 125) AS i;
\set query ':P SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) <= (2,''ab2''::text,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_text WHERE (r1, r2, v, r3) <= (2,''abc3''::text,60,1);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) < (2,''abc3''::text,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) <= (3,''abb3''::text,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) >= (3,''abc3''::text,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) > (3,''abc3''::text,2);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) >= (1,''abc4''::text,5) AND (r1, r2, r3) <= (2,''abc4''::text,5);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) >= (1,''abc2''::text,3) AND (r1, r2, r3) <= (1,''abc3''::text,2) AND r3 IN (3,2,6);'
\i :run_query
\set query ':P SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) >= (1,''ab''::text,5) AND (r1, r2, r3) <= (1,''abcd''::text,5) ORDER BY r1 ASC, r2 ASC, r3 ASC;'
\i :run_query
DROP TABLE pk_range_int_text;

CREATE TABLE null_test(a int, b int);
CREATE INDEX ON null_test(a asc, b asc);
INSERT INTO null_test VALUES (NULL, 9), (9, NULL), (9,8), (10,9);
\set query ':P SELECT * FROM null_test WHERE (a,b) >= (9, 8);'
\i :run_query

\set query ':P SELECT * FROM null_test WHERE (a,b) <= (9, 8);'
\i :run_query

\set query ':P SELECT * FROM null_test WHERE (a,b) <= (9, 8);'
\i :run_query

\set query ':P SELECT * FROM null_test WHERE (a,b) >= (8, 9);'
\i :run_query

\set query ':P SELECT * FROM null_test WHERE (a,b) >= (8, 9);'
\set Q1 '/*+ IndexOnlyScan(null_test) */'
\i :run_query
\set query ':P :Q1 SELECT * FROM null_test WHERE a > 8 OR (a = 8 AND b >= NULL);'
\i :run_query

\set query ':P :Q1 SELECT * FROM null_test t1 JOIN null_test t2 ON (t1.a, t1.b) >= (t2.a, t2.b);'
\set Q1 '/*+ Set(enable_material OFF) Leading((t1 t2)) IndexOnlyScan(t1) IndexOnlyScan(t2) */'
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Materialize.
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) /*+ Set(enable_material OFF) Leading((t1 t2)) IndexOnlyScan(t1) IndexOnlyScan(t2) */ SELECT * FROM null_test t1 JOIN null_test t2 ON (t1.a, t1.b) >= (t2.a, t2.b);
--                                              QUERY PLAN
--    Nested Loop (actual rows=4.00 loops=1)
--      Join Filter: (ROW(t1.a, t1.b) >= ROW(t2.a, t2.b))
--      Rows Removed by Join Filter: 12
--      ->  Index Only Scan using null_test_a_b_idx on null_test t1 (actual rows=4.00 loops=1)
--            Heap Fetches: 0
--      ->  Materialize (actual rows=4.00 loops=4)
--            ->  Index Only Scan using null_test_a_b_idx on null_test t2 (actual rows=4.00 loops=1)
--                  Heap Fetches: 0
--   (8 rows)
--   /*+ Set(enable_material OFF) Leading((t1 t2)) IndexOnlyScan(t1) IndexOnlyScan(t2) */ SELECT * FROM null_test t1 JOIN null_test t2 ON (t1.a, t1.b) >= (t2.a, t2.b);
--    a  | b | a  | b
--     9 | 8 |  9 | 8
--    10 | 9 |  9 | 8
--    10 | 9 |  9 |
--    10 | 9 | 10 | 9
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
\set query ':P :Q1 SELECT * FROM null_test t1 JOIN null_test t2 ON t1.a > t2.a OR (t1.a = t2.a AND t1.b >= t2.b);'
\i :run_query
DROP TABLE null_test;

-- make sure row comparisons don't operate on hash keys yet
CREATE TABLE pk_hash_range_int (h int, r1 int, r2 int, r3 int, PRIMARY KEY(h hash, r1 asc, r2 asc, r3 asc));
INSERT INTO pk_hash_range_int SELECT i/25, (i/5) % 5, i % 5, i FROM generate_series(1, 125) AS i;
\set Q1 '/*+ IndexScan(pk_hash_range_int) */'
\set query ':P :Q1 SELECT * FROM pk_hash_range_int WHERE (r1, r2) <= (3, 2);'
\i :run_query
\set query ':P :Q1 SELECT * FROM pk_hash_range_int WHERE h = 1 AND (r1, r2) <= (3, 2) AND r1 <= 2;'
\i :run_query
\set query ':P :Q1 SELECT sum(r1) FROM pk_hash_range_int WHERE h = 1 AND (r1, r2) <= (3, 2) AND r1 <= 2;'
\i :run_query
DROP TABLE pk_hash_range_int;

-- Test index SPLIT AT with INCLUDE clause
CREATE TABLE test_tbl (
  a INT,
  b INT,
  PRIMARY KEY (a ASC)
) SPLIT AT VALUES((1));
CREATE INDEX test_idx on test_tbl(
  b ASC
) INCLUDE (a) SPLIT AT VALUES ((1));
INSERT INTO test_tbl VALUES (1, 2),(2, 1),(4, 3),(5, 4);
\set query ':P SELECT a, b FROM test_tbl WHERE a = 4;'
\i :run_query
\set query ':P SELECT a, b FROM test_tbl WHERE b = 4;'
\i :run_query
DROP INDEX test_idx;
DROP TABLE test_tbl;

-- (#21004) The tests in this section validate that computation of range bounds
-- is skipped while prechecking an Index-only Scan's rescan condition.
DROP TABLE IF EXISTS aa;
DROP TABLE IF EXISTS bb;
CREATE TABLE aa (col_varchar_key VARCHAR(1), col_varchar_nokey VARCHAR(1));
CREATE TABLE bb (col_varchar_key VARCHAR(1), col_varchar_nokey VARCHAR(1));
INSERT INTO aa VALUES ('g', 'g');
INSERT INTO bb VALUES ('g', 'g');
-- TODO(#29196): Runs with yb_enable_cbo = legacy_mode for the marked statements below. With
-- yb_enable_cbo = on an index build writes reltuples. The legacy cost model then picks other plans.
SET yb_enable_cbo = legacy_mode;
CREATE INDEX bb_varchar_key ON bb (col_varchar_key ASC);
RESET yb_enable_cbo;
-- Correlation between two different tables
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Only Scan -> Seq Scan. Index bb_varchar_key is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ SeqScan(table2) */
-- Output with yb_enable_cbo = on:
--                                                                               QUERY PLAN
--    Seq Scan on aa table2
--      SubPlan expr_1
--        ->  Finalize Aggregate
--              ->  Seq Scan on bb subquery_t1
--                    Storage Filter: (((col_varchar_key)::text <= (table2.col_varchar_nokey)::text) AND ((col_varchar_key)::text <= (table2.col_varchar_nokey)::text))
--                    Partial Aggregate: true
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT (
  SELECT
    COUNT(*)
  FROM
    bb AS subquery_t1
  WHERE
    subquery_t1.col_varchar_key <= table2.col_varchar_nokey AND
    subquery_t1.col_varchar_key <= table2.col_varchar_nokey
) AS field1
FROM
  aa AS table2;
RESET yb_enable_cbo;
-- Correlation of the same table
SELECT (
  SELECT
    COUNT(*)
  FROM
    bb AS subquery_t1
  WHERE
    subquery_t1.col_varchar_key >= table1.col_varchar_nokey AND
    subquery_t1.col_varchar_key > 'a'
) AS field1
FROM
  bb AS table1;

create table sample(a int, b int, primary key(a asc, b asc));
insert into sample values (1,1);
insert into sample values (1,2);
insert into sample values (2,1);

\set explain 'EXPLAIN (COSTS OFF)'
\set query ':P select * from sample where b < 2 and b >= 2;'
\i :run_query

\set query ':P select * from sample where b >= 2 and b < 2;'
\i :run_query

\set query ':P select * from sample where b < 2 and b >= 2;'
\i :run_query

\set query ':P select * from sample where b <= 2 and b < 2 and b >= 2;'
\i :run_query

\set query ':P select * from sample where b <= 2 and b >= 2;'
\i :run_query

\set query ':P select * from sample where b <= 3 and b <= 2 and b >= 2;'
\i :run_query

drop table sample;

-- GHI 21451 HASH Index on multiple expressions
drop table IF EXISTS t1;
create table t1 (c1 bigint, c2 jsonb, primary key ((c1)));
insert into t1 (c1,c2) values (1,'{"c3":1,"c4":1}');
insert into t1 (c1,c2) values (2,'{"c3":2,"c4":2}');
create index t1_idx on t1 (((c2->>'c3'), (c2->>'c4')) hash);

select * from t1;
\set Q1 '/*+IndexScan(t1 t1_idx)*/'
SELECT $$
:P :Q1 select * from t1 where (c2->>'c3') = '4';
$$ AS query \gset
\i :run_query
SELECT $$
:P :Q1 select * from t1 where (c2->>'c4') = '4';
$$ AS query \gset
\i :run_query
SELECT $$
:P :Q1 select * from t1 where (c2->>'c3') = '4' and (c2->>'c4') = '4';
$$ AS query \gset
\i :run_query

drop table t1;

create table sample(a int, primary key(a asc));
insert into sample values (0);
select * from sample where a = x'8000000000000000'::bigint;
drop table sample;

create table sample(a int2, primary key(a asc));
insert into sample values (0);
select * from sample where a = x'8000000000000000'::bigint;
select * from sample where a = x'80000000'::int;
drop table sample;

-- GHI 22832 possible fetch of a dropped column
create table t1(k1 int, k2 int, v0 int, v1 int, v2 int, primary key ((k1, k2) hash));
alter table t1 drop column v0;
create index on t1(k1, k2, v1);
-- NOTE: this GUC cannot be set using pg_hint_plan Set(...) because it is
-- currently used during execution, not just planning.
SET yb_test_skip_binding_scan_keys = true;
\set query ':P select v2 from t1 where k1 = 1 and k2 > 0 and v1 IN (1, 2);'
-- TODO(#29196): [plan-regression][coverage-loss] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index t1_k1_k2_v1_idx is no longer used (now t1_pkey).
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(t1 t1_k1_k2_v1_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (COSTS OFF) select v2 from t1 where k1 = 1 and k2 > 0 and v1 IN (1, 2);
--                               QUERY PLAN
--    Index Scan using t1_pkey on t1
--      Index Cond: (k1 = 1)
--      Storage Filter: ((k2 > 0) AND (v1 = ANY ('{1,2}'::integer[])))
--   (3 rows)
--   select v2 from t1 where k1 = 1 and k2 > 0 and v1 IN (1, 2);
--    v2
--   (0 rows)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;
RESET yb_test_skip_binding_scan_keys;
drop table t1;

-- Test row compares with shuffled column orders (tests internal attnum handling).
create table t1(y int, a uuid, z text, b timestamptz, PRIMARY KEY(b asc, y, a, z));
insert into t1 (a, b, y, z) values ('00000000-0000-0000-0000-000000000000', '2021-01-01 00:00:00', 2, 'foo');
insert into t1 (a, b, y, z) values ('00000000-0000-0000-0000-000000000001', '2021-01-01 00:00:00', 1, 'bar');
insert into t1 (a, b, y, z) values ('00000000-0000-0000-0000-000000000001', '2021-01-01 00:00:00', 2, 'foo');
SELECT $$
:P select * from t1 where (b, a) >= ('2021-01-01 00:00:00', '00000000-0000-0000-0000-000000000001') and (y, z) >= (2, 'baz');
$$ AS query \gset
\i :run_query
drop table t1;

-- GHI #26717 IndexOnlyScan recheck - selecting a constant
create table simple (i int);
create index on simple(i, i asc);
insert into simple values (1);
\set explain 'EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF)'
\set Q1 '/*+ IndexOnlyScan(simple) */'
SELECT $$
:P :Q1 SELECT 'a' FROM simple WHERE i < 5;
$$ AS query \gset
\i :run_query

-- GHI #26713 IndexOnlyScan recheck - selecting an aggregate
\set Q1 '/*+ IndexOnlyScan(simple) */'
\set query ':P :Q1 SELECT COUNT(*) FROM simple WHERE i < 5;'
\i :run_query

-- GHI #26705 IndexOnlyScan recheck - selecting nothing from the table
\set Q1 '/*+ IndexOnlyScan(s2) */'
\set query ':P :Q1 SELECT s1.* FROM simple s1, simple s2 WHERE s2.i < 5;'
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((s1 s2)) NestLoop(s1 s2) SeqScan(s1) IndexOnlyScan(s2 simple_i_i1_idx) */
-- Output with yb_enable_cbo = on:
--   EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) /*+ IndexOnlyScan(s2) */ SELECT s1.* FROM simple s1, simple s2 WHERE s2.i < 5;
--                                           QUERY PLAN
--    Nested Loop (actual rows=1.00 loops=1)
--      ->  Index Only Scan using simple_i_i1_idx on simple s1 (actual rows=1.00 loops=1)
--            Heap Fetches: 0
--      ->  Materialize (actual rows=1.00 loops=1)
--            ->  Index Only Scan using simple_i_i1_idx on simple s2 (actual rows=1.00 loops=1)
--                  Index Cond: (i < 5)
--                  Heap Fetches: 0
--   (7 rows)
--   /*+ IndexOnlyScan(s2) */ SELECT s1.* FROM simple s1, simple s2 WHERE s2.i < 5;
--    i
--    1
--   (1 row)
SET yb_enable_cbo = legacy_mode;
\i :run_query
RESET yb_enable_cbo;

-- set a size limit. this indicates the size of the response
set yb_fetch_row_limit = 0;
set yb_fetch_size_limit = '3kB';
insert into simple select * from generate_series(2, 1000);
explain (analyze, dist, costs off, timing off, summary off)
/*+ IndexOnlyScan(simple) */ SELECT 'a' FROM simple WHERE i < 5;

reset yb_fetch_row_limit;
reset yb_fetch_size_limit;

drop table simple;
