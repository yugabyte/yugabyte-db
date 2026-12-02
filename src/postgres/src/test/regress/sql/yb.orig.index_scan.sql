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

-- GHI #18004: a disjunction on one key can use the same bounds as IN.
\set query ':P :Q1 SELECT * FROM pk_multi WHERE r = 5 OR 3 = r OR r = 9 OR r = 2;'
\i :run_query

-- An arm on a different column must not be discarded.
SELECT array_agg(r ORDER BY r) AS matches FROM pk_multi WHERE r = 2 OR v = '1-0';

-- A disjunction on the hash key binds the hash key like IN.
EXPLAIN (COSTS OFF) SELECT * FROM pk_multi WHERE h = 1 OR h = 2;
SELECT * FROM pk_multi WHERE h = 1 OR h = 2 ORDER BY r;

-- A cross-type constant outside the key's range matches nothing.
\set query ':P :Q1 SELECT * FROM pk_multi WHERE h = 1 AND (r = 2::bigint OR r = 5000000000::bigint);'
\i :run_query

-- Duplicate and NULL constants return each matching row once.
\set query ':P :Q1 SELECT * FROM pk_multi WHERE r = 2 OR r = 2 OR r = 3;'
\i :run_query
\set query ':P :Q1 SELECT * FROM pk_multi WHERE r = 2 OR r = NULL::int;'
\i :run_query

-- A generic plan with parameterized arms returns the requested rows.
PREPARE or_prep(int, int) AS SELECT * FROM pk_multi WHERE r = $1 OR r = $2 ORDER BY r;
SET plan_cache_mode = force_generic_plan;
EXECUTE or_prep(2, 3);
RESET plan_cache_mode;
DEALLOCATE or_prep;

-- An OR that no key matches can still match a boolean index on the OR.
CREATE TABLE or_boolidx(k int PRIMARY KEY, a int);
CREATE INDEX or_boolidx_idx ON or_boolidx(((a = 1 OR a = 2)) ASC);
INSERT INTO or_boolidx VALUES (1, 1), (2, 2), (3, 3);
\set query ':P /*+IndexScan(or_boolidx or_boolidx_idx)*/ SELECT k FROM or_boolidx WHERE a = 1 OR a = 2 ORDER BY k;'
\i :run_query
DROP TABLE or_boolidx;

-- Enum equality has polymorphic operands, so the OR stays a filter.
CREATE TYPE or_enum AS ENUM ('x', 'y', 'z');
CREATE TABLE or_enum_t(k or_enum, PRIMARY KEY (k ASC));
INSERT INTO or_enum_t VALUES ('x'), ('y'), ('z');
\set query ':P SELECT k FROM or_enum_t WHERE k = ''x'' OR k = ''z'' ORDER BY k;'
\i :run_query
DROP TABLE or_enum_t;
DROP TYPE or_enum;

-- A bitmap OR arm does not also match the OR it belongs to.
CREATE TABLE or_bitmap(k int, r int, PRIMARY KEY (k ASC));
CREATE INDEX or_bitmap_r ON or_bitmap(r ASC);
INSERT INTO or_bitmap SELECT i, i % 100 FROM generate_series(1, 20000) i;
ANALYZE or_bitmap;
SET yb_enable_bitmapscan = on;
SET yb_enable_cbo = on;
EXPLAIN (COSTS OFF) /*+BitmapScan(or_bitmap)*/ SELECT * FROM or_bitmap WHERE r = 5 OR r = 3;
/*+BitmapScan(or_bitmap)*/ SELECT count(*) FROM or_bitmap WHERE r = 5 OR r = 3;
-- The bound and a BitmapOr of its arms select the same rows, so they are not ANDed.
CREATE TABLE or_bitmap_wide(k int PRIMARY KEY, r int, pad text);
CREATE INDEX or_bitmap_wide_r ON or_bitmap_wide(r ASC);
INSERT INTO or_bitmap_wide SELECT i, i % 50, repeat('x', 800) FROM generate_series(1, 5000) i;
ANALYZE or_bitmap_wide;
EXPLAIN (COSTS OFF) SELECT * FROM or_bitmap_wide WHERE r = 5 OR r = 3;
-- Around the 100-clause limit of choose_bitmap_and's classification.
SET enable_indexscan = off;
SET enable_seqscan = off;
DO $$
DECLARE n int; q text; line text; band bool; saop bool;
BEGIN
  FOREACH n IN ARRAY ARRAY[99, 100, 101] LOOP
    SELECT string_agg(format('r = %s', i), ' OR ') INTO q FROM generate_series(0, n - 1) i;
    band := false; saop := false;
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) SELECT * FROM or_bitmap_wide WHERE ' || q LOOP
      band := band OR line LIKE '%BitmapAnd%';
      saop := saop OR line LIKE '%ANY%';
    END LOOP;
    RAISE NOTICE '% arms: BitmapAnd %, ANY %', n, band, saop;
  END LOOP;
END $$;
RESET enable_indexscan;
RESET enable_seqscan;
DROP TABLE or_bitmap_wide;
-- ORs matched whole by boolean-expression indexes still form a BitmapAnd.
CREATE TABLE or_bitmap_bool(k int PRIMARY KEY, a bool, b bool, c bool, pad text);
CREATE INDEX or_bitmap_bool_ab ON or_bitmap_bool(((a OR b)) ASC);
CREATE INDEX or_bitmap_bool_ac ON or_bitmap_bool(((a OR c)) ASC);
INSERT INTO or_bitmap_bool SELECT i, false, i % 10 = 0, i % 7 = 0, repeat('x', 800) FROM generate_series(1, 5000) i;
ANALYZE or_bitmap_bool;
EXPLAIN (COSTS OFF) SELECT * FROM or_bitmap_bool WHERE (a OR b) AND (a OR c);
SELECT count(*) FROM or_bitmap_bool WHERE (a OR b) AND (a OR c);
DROP TABLE or_bitmap_bool;
RESET yb_enable_cbo;
RESET yb_enable_bitmapscan;
DROP TABLE or_bitmap;
-- float8 constants do not bind to a float4 key, so the OR stays a filter.
-- Other integer widths do bind.
CREATE TABLE or_cross(k int PRIMARY KEY, f4 real, i2 int2);
CREATE INDEX or_cross_f4 ON or_cross(f4 ASC);
CREATE INDEX or_cross_i2 ON or_cross(i2 ASC);
INSERT INTO or_cross SELECT i, (i % 100) / 2.0, i % 100 FROM generate_series(1, 1000) i;
EXPLAIN (COSTS OFF) SELECT k FROM or_cross WHERE f4 = 1.5::float8 OR f4 = 2.5::float8;
SELECT count(*) FROM or_cross WHERE f4 = 1.5::float8 OR f4 = 2.5::float8;
EXPLAIN (COSTS OFF) SELECT k FROM or_cross WHERE f4 = 1.5::real OR f4 = 2.5::real;
EXPLAIN (COSTS OFF) SELECT k FROM or_cross WHERE i2 = 3 OR i2 = 5;
SELECT count(*) FROM or_cross WHERE i2 = 3 OR i2 = 5;
DROP TABLE or_cross;
-- A domain key does not bind an array of its base type, so the OR stays a
-- filter and the distinct scan returns every group.
CREATE DOMAIN or_dint AS int;
-- A varchar key still binds text constants.
CREATE TABLE or_domain(k int PRIMARY KEY, a int, b or_dint, v varchar);
CREATE INDEX or_domain_ab ON or_domain(a ASC, b ASC);
CREATE INDEX or_domain_v ON or_domain(v ASC);
INSERT INTO or_domain SELECT i, i / 3, (i % 3) + 1, i::text FROM generate_series(0, 299) i;
EXPLAIN (COSTS OFF) SELECT DISTINCT a FROM or_domain WHERE b = 2 OR b = 3 ORDER BY a;
SELECT count(*) FROM (SELECT DISTINCT a FROM or_domain WHERE b = 2 OR b = 3) s;
EXPLAIN (COSTS OFF) SELECT k FROM or_domain WHERE v = '5'::text OR v = '7'::text;
SELECT count(*) FROM or_domain WHERE v = '5'::text OR v = '7'::text;
DROP TABLE or_domain;
DROP DOMAIN or_dint;

-- The bound keeps the key's collation.
CREATE TABLE or_collate(k text COLLATE "C", PRIMARY KEY (k ASC));
INSERT INTO or_collate VALUES ('A'), ('a'), ('b');
\set query ':P SELECT k FROM or_collate WHERE k = ''A'' OR k = ''b'' ORDER BY k;'
\i :run_query
DROP TABLE or_collate;

-- Complete equality tuples use correlated row-array bounds, not a Cartesian product.
CREATE TABLE tuple_or(k int PRIMARY KEY, r1 int, r2 int);
CREATE INDEX tuple_or_idx ON tuple_or(r1 ASC, r2 ASC);
INSERT INTO tuple_or VALUES
  (1, 3, 5), (2, 5, 3), (3, 3, 3), (4, 5, 5), (5, 3, NULL), (6, NULL, 5);
\set query ':P /*+IndexScan(tuple_or tuple_or_idx)*/ SELECT k, r1, r2 FROM tuple_or WHERE (r1 = 3 AND r2 = 5) OR (r2 = 3 AND r1 = 5) ORDER BY k;'
\i :run_query

-- An overlapping scan key disables the tuple bound without changing results.
SELECT array_agg(k ORDER BY k) AS matches FROM tuple_or
 WHERE ((r1 = 3 AND r2 = 5) OR (r2 = 3 AND r1 = 5)) AND r1 >= 3;
\set query ':P /*+IndexScan(tuple_or tuple_or_idx)*/ SELECT k FROM tuple_or WHERE ((r1 = 3 AND r2 = 5) OR (r2 = 3 AND r1 = 5)) AND r2 < 5 ORDER BY k;'
\i :run_query

-- An unsupported NULL arm must retain the complete OR filter.
SELECT array_agg(k ORDER BY k) AS matches FROM tuple_or
 WHERE (r1 = 3 AND r2 = 5) OR (r1 = 3 AND r2 IS NULL);

-- Duplicate tuples return each row once, and a NULL constant arm matches nothing.
\set query ':P /*+IndexScan(tuple_or tuple_or_idx)*/ SELECT k FROM tuple_or WHERE (r1 = 3 AND r2 = 5) OR (r1 = 3 AND r2 = 5) OR (r1 = 5 AND r2 = 3) ORDER BY k;'
\i :run_query
SELECT array_agg(k ORDER BY k) AS matches FROM tuple_or
 WHERE (r1 = 3 AND r2 = 5) OR (r1 = 3 AND r2 = NULL::int);

DROP TABLE tuple_or;
-- A key type without a default comparator keeps the OR, since the executor
-- sorts the rows with it.
CREATE OPERATOR CLASS tuple_or_xid8_ops FOR TYPE xid8 USING lsm AS
  OPERATOR 1 <, OPERATOR 2 <=, OPERATOR 3 =, OPERATOR 4 >=, OPERATOR 5 >,
  FUNCTION 1 xid8cmp(xid8, xid8);
CREATE TABLE tuple_or_xid8(k int PRIMARY KEY, a xid8, b xid8);
CREATE INDEX ON tuple_or_xid8(a tuple_or_xid8_ops ASC, b tuple_or_xid8_ops ASC);
INSERT INTO tuple_or_xid8 SELECT i, (i % 10)::text::xid8, (i % 7)::text::xid8 FROM generate_series(1, 1000) i;
EXPLAIN (COSTS OFF) SELECT k FROM tuple_or_xid8 WHERE (a = '3'::xid8 AND b = '1'::xid8) OR (a = '5'::xid8 AND b = '2'::xid8);
SELECT count(*) FROM tuple_or_xid8 WHERE (a = '3'::xid8 AND b = '1'::xid8) OR (a = '5'::xid8 AND b = '2'::xid8);
-- Each field is checked on its own, so other key types still bind.
CREATE TABLE tuple_or_xid8_int(k int PRIMARY KEY, a int, b xid8);
CREATE INDEX ON tuple_or_xid8_int(a ASC, b tuple_or_xid8_ops ASC);
INSERT INTO tuple_or_xid8_int SELECT i, i % 10, (i % 7)::text::xid8 FROM generate_series(1, 1000) i;
EXPLAIN (COSTS OFF) SELECT k FROM tuple_or_xid8_int WHERE (a = 3 AND b = '1'::xid8) OR (a = 5 AND b = '2'::xid8);
SELECT count(*) FROM tuple_or_xid8_int WHERE (a = 3 AND b = '1'::xid8) OR (a = 5 AND b = '2'::xid8);
DROP TABLE tuple_or_xid8_int;
DROP TABLE tuple_or_xid8;
DROP OPERATOR CLASS tuple_or_xid8_ops USING lsm;
-- Key columns of different types bind as one row array.
CREATE TABLE tuple_or_mixed(k int PRIMARY KEY, a int, b text, c bigint);
CREATE INDEX ON tuple_or_mixed(a ASC, b ASC, c ASC);
INSERT INTO tuple_or_mixed SELECT i, i % 10, (i % 7)::text, i % 3 FROM generate_series(1, 1000) i;
EXPLAIN (COSTS OFF) SELECT k FROM tuple_or_mixed WHERE (a = 3 AND b = '1' AND c = 0::bigint) OR (a = 5 AND b = '2' AND c = 1::bigint);
SELECT count(*) FROM tuple_or_mixed WHERE (a = 3 AND b = '1' AND c = 0::bigint) OR (a = 5 AND b = '2' AND c = 1::bigint);
SELECT count(*) FROM tuple_or_mixed WHERE CASE WHEN (a = 3 AND b = '1' AND c = 0::bigint) OR (a = 5 AND b = '2' AND c = 1::bigint) THEN true ELSE false END;
DROP TABLE tuple_or_mixed;

-- Constants with different collations still compare under the key's collation.
CREATE TABLE tuple_or_c(k int PRIMARY KEY, a text COLLATE "C", b text COLLATE "C");
CREATE INDEX tuple_or_c_idx ON tuple_or_c(a ASC, b ASC);
INSERT INTO tuple_or_c VALUES (1, 'a', 'b'), (2, 'c', 'd'), (3, 'a', 'd'), (4, 'B', 'b');
\set query ':P /*+IndexScan(tuple_or_c tuple_or_c_idx)*/ SELECT k FROM tuple_or_c WHERE (a = ''a'' COLLATE "C" AND b = ''b'') OR (a = ''c'' AND b = ''d'') ORDER BY k;'
\i :run_query
DROP TABLE tuple_or_c;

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
CREATE INDEX ON sc_multi_desc(k, r DESC);
INSERT INTO sc_multi_desc(k, r, v) VALUES (1, 10, 10),(1, 10, 10),(1, NULL, 2),(1, 20, 3);
-- YB divergence (see usc_multi_asc above): explicit ORDER BY added so the no-PK result is
-- reproducible; the index still supplies it with no Sort node (shown by the :P EXPLAIN).
\set query ':P SELECT * FROM sc_multi_desc WHERE k = 1 ORDER BY r DESC NULLS FIRST;'
\i :run_query

-- Testing for the case in issue #12481
CREATE INDEX range_ind ON sc_multi_desc(v ASC, r ASC);
\set query ':P SELECT v,r FROM sc_multi_desc WHERE v IN (2,4) and r is null;'
\i :run_query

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
create index idx_col3 on test(col3) include (col4,col5,col6);
create index idx_col5 on test(col5) include (col6,col7);
-- Ordering is disallowed for included columns
create index on test(col5) include (col6 hash, col7);

-- Performing a few updates and checking if subsequent commands exhibit expected behavior
update test set col3=11, col4=11 where pk=1;
select * from test;

-- testing partial index on where clause
create index idx_col9 on test(col9) where col9 = 88;
update test set col9=199 where pk=2;
update test set col9=199 where pk=5;
select * from test;
\set query ':P select * from test where col9 = 88;'
\i :run_query
\set query ':P select * from test where col9 = 99;'
\i :run_query

-- testing index on expressions
create index idx_col7 ON test(col7);
SELECT $$
:P select * from test where col7 = 'Dd';
$$ AS query \gset
\i :run_query
SELECT $$
:explain select * from test where lower(col7) = 'dd';
$$ AS query \gset
:query
drop index idx_col7;
create index idx_col7 ON test(lower(col7));
update test set col7='DdD' where pk=4;
SELECT $$
:P select * from test where lower(col7) = lower('DdD');
$$ AS query \gset
\i :run_query
select * from test;

-- testing multi-column indices
create index idx_col4_idx_col5_idx_col6 on test(col4, col5, col6);
update test set col4=112 where pk=1;
\set query ':P SELECT * FROM test WHERE col4 = 112;'
\i :run_query

update test set col4=222, col5=223 where pk=2;
\set query ':P SELECT * FROM test WHERE col4 = 222 and col5 = 223;'
\i :run_query

update test set col4=232, col5=345, col6=456 where pk=3;
\set query ':P SELECT * FROM test WHERE col4 = 232 and col5 = 345 and col6 = 456;'
\i :run_query
\set query ':P SELECT * FROM test WHERE col5 = 345;'
\i :run_query

update test set col5=444, col6=35 where pk=4;
\set query ':P SELECT * FROM test WHERE col5 = 444 and col6 = 35;'
\i :run_query

update test set col6=5554 where pk=5;
\set query ':P SELECT * FROM test WHERE col6 = 5554;'
\i :run_query

-- test index only scan with non-target column refs in qual (github issue #9176)
-- baseline, col5 is in target columns
\set query ':P SELECT col4, col5 FROM test WHERE col4 = 232 and col5 % 3 = 0;'
\i :run_query
-- same lines are expected without col5 in the target list
\set query ':P SELECT col4 FROM test WHERE col4 = 232 and col5 % 3 = 0;'
\i :run_query

-- test index scans where the filter trivially rejects everything and
-- no request should be sent to DocDB
\set explain 'EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE)'
SELECT $$
:P SELECT * FROM test WHERE col3 = ANY('{}');
$$ AS query \gset
\i :run_query
SELECT $$
:P SELECT * FROM test WHERE col3 = ANY('{NULL}');
$$ AS query \gset
\i :run_query
SELECT $$
:P SELECT col3 FROM test WHERE col3 = ANY('{NULL}');
$$ AS query \gset
\i :run_query
SELECT $$
:P SELECT * FROM test WHERE col3 = ANY('{NULL, NULL}');
$$ AS query \gset
\i :run_query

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
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test WHERE col3 = ANY('{}');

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
\i :run_query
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
CREATE INDEX bb_varchar_key ON bb (col_varchar_key ASC);
-- Correlation between two different tables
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
\i :run_query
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
\i :run_query

-- set a size limit. this indicates the size of the response
set yb_fetch_row_limit = 0;
set yb_fetch_size_limit = '3kB';
insert into simple select * from generate_series(2, 1000);
explain (analyze, dist, costs off, timing off, summary off)
/*+ IndexOnlyScan(simple) */ SELECT 'a' FROM simple WHERE i < 5;

reset yb_fetch_row_limit;
reset yb_fetch_size_limit;

drop table simple;

-- An ordered scan can stop at LIMIT. Do not price many unique probes as one.
CREATE TABLE tuple_lim(id int, a int, b int, PRIMARY KEY (id ASC));
CREATE UNIQUE INDEX NONCONCURRENTLY tuple_lim_ab ON tuple_lim(a ASC, b ASC);
INSERT INTO tuple_lim SELECT i, i, i FROM generate_series(1, 100000) i;
ANALYZE tuple_lim;
SET yb_enable_cbo = legacy_mode;
SET yb_enable_bitmapscan = off;
DO $$
DECLARE
  points text;
  plan json;
BEGIN
  SELECT string_agg(format('(%s,%s)', i, i), ',') INTO points FROM generate_series(1, 200) i;
  EXECUTE format('EXPLAIN (FORMAT JSON, ANALYZE, TIMING OFF) SELECT * FROM tuple_lim WHERE (a,b) IN (%s) ORDER BY id LIMIT 10', points) INTO plan;
  IF plan #>> '{0,Plan,Plans,0,Index Name}' IS DISTINCT FROM 'tuple_lim_pkey' THEN
    RAISE EXCEPTION 'expected ordered primary key scan';
  END IF;
  EXECUTE format('EXPLAIN (FORMAT JSON) /*+ IndexScan(tuple_lim tuple_lim_ab) */ SELECT * FROM tuple_lim WHERE (a,b) IN (%s)', points) INTO plan;
  IF plan #>> '{0,Plan,Plan Rows}' IS DISTINCT FROM '200' THEN
    RAISE EXCEPTION 'expected 200 unique point lookups';
  END IF;
  -- The planner must decline oversized tuple candidates even when the index is forced.
  SELECT string_agg(format('(%s,%s)', i, i), ',') INTO points FROM generate_series(1, 5000) i;
  EXECUTE format('EXPLAIN (FORMAT JSON) /*+ IndexScan(tuple_lim tuple_lim_ab) */ SELECT * FROM tuple_lim WHERE (a,b) IN (%s)', points) INTO plan;
  IF plan #>> '{0,Plan,Index Cond}' IS NOT NULL THEN
    RAISE EXCEPTION 'unexpected tuple index bound for 5000 arms';
  END IF;
END $$;
RESET yb_enable_cbo;
RESET yb_enable_bitmapscan;
DROP TABLE tuple_lim;

-- An unrelated NULL filter does not disable tuple point lookups.
CREATE TABLE tuple_filter(id int, a int NOT NULL, b int, deleted_at int, PRIMARY KEY(id ASC));
INSERT INTO tuple_filter SELECT i, ((i-1)/100)%100, (i-1)%100,
    CASE WHEN i%7=0 THEN 1 END FROM generate_series(1,50000) i;
CREATE INDEX NONCONCURRENTLY tuple_filter_ab ON tuple_filter(a ASC,b ASC);
ANALYZE tuple_filter;
SET yb_enable_cbo = on;
SET yb_enable_bitmapscan = off;
DO $$
DECLARE p json;
BEGIN
  EXECUTE $q$EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) SELECT id FROM tuple_filter
    WHERE (a,b) IN ((1,10),(1,20),(1,30),(2,40)) AND deleted_at IS NULL$q$ INTO p;
  IF COALESCE(p #>> '{0,Plan,Index Cond}', '') NOT LIKE '%ROW(%' OR
     p #>> '{0,Plan,Actual Rows}' IS DISTINCT FROM '16' THEN
    RAISE EXCEPTION 'expected tuple bound and 16 filtered rows';
  END IF;
END $$;
RESET yb_enable_bitmapscan;
RESET yb_enable_cbo;
DROP TABLE tuple_filter;
