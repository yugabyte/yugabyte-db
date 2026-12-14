-- Test primary key ordering
CREATE TABLE pk_asc(k int, v int, PRIMARY KEY(k ASC));
INSERT INTO pk_asc VALUES (20, 2),(30, 3),(10, 1);
SELECT * FROM pk_asc;
EXPLAIN (COSTS OFF) SELECT * FROM pk_asc ORDER BY k;
SELECT * FROM pk_asc ORDER BY k;
EXPLAIN (COSTS OFF) SELECT * FROM pk_asc ORDER BY k DESC;
SELECT * FROM pk_asc ORDER BY k DESC;
EXPLAIN (COSTS OFF) SELECT * FROM pk_asc ORDER BY k NULLS FIRST;
SELECT * FROM pk_asc ORDER BY k NULLS FIRST;

CREATE TABLE pk_desc(k int, v int, PRIMARY KEY(k DESC NULLS LAST));
INSERT INTO pk_desc VALUES (20, 12),(30, 13),(10, 11);
SELECT * FROM pk_desc;
EXPLAIN (COSTS OFF) SELECT * FROM pk_desc ORDER BY k;
SELECT * FROM pk_desc ORDER BY k;
EXPLAIN (COSTS OFF) SELECT * FROM pk_desc ORDER BY k DESC;
SELECT * FROM pk_desc ORDER BY k DESC;
EXPLAIN (COSTS OFF) SELECT * FROM pk_desc ORDER BY k NULLS FIRST;
SELECT * FROM pk_desc ORDER BY k NULLS FIRST;

-- Testing yb_pushdown_strict_inequality
SELECT k FROM pk_desc WHERE k < 30 AND k > 10;
/*+Set(yb_pushdown_strict_inequality false)*/ SELECT k FROM pk_desc WHERE k < 30 AND k > 10;

CREATE TABLE  pk_multi(h int, r int, v text, PRIMARY KEY(h, r DESC));
INSERT INTO pk_multi(h, r, v) VALUES (1, 0, '1-0'),(1, 1, '1-1'),(1, 2, '1-2'),(1, 3, '1-3');
EXPLAIN (COSTS OFF) SELECT * FROM pk_multi WHERE h = 1;
SELECT * FROM pk_multi WHERE h = 1;

-- We should still get correct results even if hash key is unset
/*+IndexScan(pk_multi pk_multi_pkey)*/ EXPLAIN (COSTS OFF) SELECT * FROM pk_multi WHERE r IN (5,3,9,2);
/*+IndexScan(pk_multi pk_multi_pkey)*/ SELECT * FROM pk_multi WHERE r IN (5,3,9,2);

EXPLAIN (COSTS OFF) SELECT * FROM pk_multi WHERE yb_hash_code(h) = yb_hash_code(1);
SELECT * FROM pk_multi WHERE yb_hash_code(h) = yb_hash_code(1);

-- Test yb_pushdown_is_not_null
CREATE TABLE inn_hash(k int PRIMARY KEY, v int) SPLIT INTO 1 TABLETS;
CREATE INDEX ON inn_hash(v ASC);
INSERT INTO inn_hash VALUES (1,NULL),(2,102),(3,NULL),(4,104),(5,105),(6,NULL);
SELECT * FROM inn_hash WHERE v IS NOT NULL;
/*+Set(yb_pushdown_is_not_null false)*/ SELECT * FROM inn_hash WHERE v IS NOT NULL;

-- Test unique secondary index ordering
CREATE TABLE usc_asc(k int, v int);
CREATE UNIQUE INDEX ON usc_asc(v ASC NULLS FIRST);
INSERT INTO usc_asc VALUES (44, NULL),(22, 20),(33, 30),(11, 10),(44, NULL);
EXPLAIN (COSTS OFF) SELECT * FROM usc_asc ORDER BY v;
SELECT * FROM usc_asc ORDER BY v;
EXPLAIN (COSTS OFF) SELECT * FROM usc_asc ORDER BY v DESC NULLS LAST;
SELECT * FROM usc_asc ORDER BY v DESC NULLS LAST;
EXPLAIN (COSTS OFF) SELECT * FROM usc_asc ORDER BY v NULLS FIRST;
SELECT * FROM usc_asc ORDER BY v NULLS FIRST;

CREATE TABLE usc_multi_asc(k int, r int, v int) SPLIT INTO 1 TABLETS;
CREATE INDEX ON usc_multi_asc(k, r ASC NULLS FIRST);
INSERT INTO usc_multi_asc(k, r, v) VALUES (1, 10, 1),(1, NULL, 2),(1, 20, 3);
EXPLAIN (COSTS OFF) SELECT * FROM usc_multi_asc WHERE k = 1;
SELECT * FROM usc_multi_asc WHERE k = 1;

-- Test non-unique secondary index ordering
CREATE TABLE sc_desc(k int, v int);
CREATE INDEX ON sc_desc(v DESC NULLS LAST);
INSERT INTO sc_desc VALUES (4, NULL),(2, 20),(3, 30),(1, 10),(4, NULL);
EXPLAIN (COSTS OFF) SELECT * FROM sc_desc ORDER BY v;
SELECT * FROM sc_desc ORDER BY v;
EXPLAIN (COSTS OFF) SELECT * FROM sc_desc ORDER BY v DESC NULLS LAST;
SELECT * FROM sc_desc ORDER BY v DESC NULLS LAST;
EXPLAIN (COSTS OFF) SELECT * FROM sc_desc ORDER BY v NULLS FIRST;
SELECT * FROM sc_desc ORDER BY v NULLS FIRST;

CREATE TABLE sc_multi_desc(k int, r int, v int) SPLIT INTO 1 TABLETS;
CREATE INDEX ON sc_multi_desc(k, r DESC);
INSERT INTO sc_multi_desc(k, r, v) VALUES (1, 10, 10),(1, 10, 10),(1, NULL, 2),(1, 20, 3);
EXPLAIN (COSTS OFF) SELECT * FROM sc_multi_desc WHERE k = 1;
SELECT * FROM sc_multi_desc WHERE k = 1;

-- Testing for the case in issue #12481
CREATE INDEX range_ind ON sc_multi_desc(v ASC, r ASC);
EXPLAIN (COSTS OFF) SELECT v,r FROM sc_multi_desc WHERE v IN (2,4) and r is null;
SELECT v,r FROM sc_multi_desc WHERE v IN (2,4) and r is null;

-- Test NULLS last ordering.
CREATE TABLE sc_desc_nl(h int, r int, v int) SPLIT INTO 1 TABLETS;
CREATE INDEX on sc_desc_nl(h HASH, r DESC NULLS LAST);
INSERT INTO sc_desc_nl(h,r,v) values (1,1,1), (1,2,2), (1,3,3), (1,4,4), (1,5,5), (1, null, 6);
-- Rows should be ordered DESC NULLS LAST by r.
SELECT * FROM sc_desc_nl WHERE h = 1;
SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1);
SELECT * FROM sc_desc_nl WHERE h = 1 AND r >= 2;
SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r >= 2;
SELECT * FROM sc_desc_nl WHERE h = 1 AND r < 4;
SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r < 4;
SELECT * FROM sc_desc_nl WHERE h = 1 AND r > 1 AND r <= 4;
SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r > 1 AND r <= 4;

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
SELECT * FROM sc_desc_nl WHERE h = 1 AND r IS null;
EXPLAIN (COSTS OFF) SELECT * FROM sc_desc_nl WHERE h = 1 AND r IS null;

SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r IS null;
EXPLAIN (COSTS OFF) SELECT * FROM sc_desc_nl WHERE yb_hash_code(h) = yb_hash_code(1) AND r IS null;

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
EXPLAIN (COSTS OFF) SELECT * from test where col9 = 88;
EXPLAIN (COSTS OFF) SELECT * from test where col9 = 99;
select * from test where col9 = 88;
select * from test where col9 = 99;

-- testing index on expressions
create index idx_col7 ON test(col7);
EXPLAIN (COSTS OFF) SELECT * from test where col7 = 'Dd';
EXPLAIN (COSTS OFF) SELECT * from test where lower(col7) = 'dd';
select * from test where col7 = 'Dd';
drop index idx_col7;
create index idx_col7 ON test(lower(col7));
update test set col7='DdD' where pk=4;
EXPLAIN (COSTS OFF) SELECT * from test where lower(col7) = lower('DdD');
select * from test;
select * from test where lower(col7) = lower('DdD');

-- testing multi-column indices
create index idx_col4_idx_col5_idx_col6 on test(col4, col5, col6);
update test set col4=112 where pk=1;
EXPLAIN (COSTS OFF) SELECT * FROM test WHERE col4 = 112;
SELECT * FROM test WHERE col4 = 112;

update test set col4=222, col5=223 where pk=2;
EXPLAIN (COSTS OFF) SELECT * FROM test WHERE col4 = 222 and col5 = 223;
SELECT * FROM test WHERE col4 = 222 and col5 = 223;

update test set col4=232, col5=345, col6=456 where pk=3;
EXPLAIN (COSTS OFF) SELECT * FROM test WHERE col4 = 232 and col5 = 345 and col6 = 456;
SELECT * FROM test WHERE col4 = 232 and col5 = 345 and col6 = 456;
EXPLAIN (COSTS OFF) SELECT * FROM test WHERE col5 = 345;
SELECT * FROM test WHERE col5 = 345;

update test set col5=444, col6=35 where pk=4;
EXPLAIN (COSTS OFF) SELECT * FROM test WHERE col5 = 444 and col6 = 35;
SELECT * FROM test WHERE col5 = 444 and col6 = 35;

update test set col6=5554 where pk=5;
EXPLAIN (COSTS OFF) SELECT * FROM test WHERE col6 = 5554;
SELECT * FROM test WHERE col6 = 5554;

-- test index only scan with non-target column refs in qual (github issue #9176)
-- baseline, col5 is in target columns
EXPLAIN (COSTS OFF) SELECT col4, col5 FROM test WHERE col4 = 232 and col5 % 3 = 0;
SELECT col4, col5 FROM test WHERE col4 = 232 and col5 % 3 = 0;
-- same lines are expected without col5 in the target list
EXPLAIN (COSTS OFF) SELECT col4 FROM test WHERE col4 = 232 and col5 % 3 = 0;
SELECT col4 FROM test WHERE col4 = 232 and col5 % 3 = 0;

-- test index scans where the filter trivially rejects everything and
-- no request should be sent to DocDB
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test WHERE col3 = ANY('{}');
SELECT * FROM test WHERE col3 = ANY('{}');
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test WHERE col3 = ANY('{NULL}');
SELECT * FROM test WHERE col3 = ANY('{NULL}');
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT col3 FROM test WHERE col3 = ANY('{NULL}');
SELECT col3 FROM test WHERE col3 = ANY('{NULL}');
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test WHERE col3 = ANY('{NULL, NULL}');
SELECT * FROM test WHERE col3 = ANY('{NULL, NULL}');

-- testing update on primary key
update test set pk=17 where pk=1;
update test set pk=25, col4=777 where pk=2;
select * from test;
EXPLAIN (COSTS OFF) SELECT * from test where pk=17;
select * from test where pk=17;
EXPLAIN (COSTS OFF) SELECT * from test where pk=25;
select * from test where pk=25;

-- test a query after first connecting
\c
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM test WHERE col3 = ANY('{}');

-- test index scan where the column type does not match value type
CREATE TABLE pk_real(c0 REAL, PRIMARY KEY(c0 asc));
INSERT INTO pk_real(c0) VALUES(0.4);
EXPLAIN (COSTS OFF) SELECT ALL pk_real.c0 FROM pk_real WHERE ((0.6)>(pk_real.c0));
SELECT ALL pk_real.c0 FROM pk_real WHERE ((0.6)>(pk_real.c0));
EXPLAIN (COSTS OFF) SELECT ALL pk_real.c0 FROM pk_real WHERE pk_real.c0 = ANY(ARRAY[0.6, 0.4]);
-- 0.4::FLOAT4 is not equal to 0.4::DOUBLE PRECISION
SELECT ALL pk_real.c0 FROM pk_real WHERE pk_real.c0 = ANY(ARRAY[0.6, 0.4]);
INSERT INTO pk_real(c0) VALUES(0.5);
EXPLAIN (COSTS OFF) SELECT ALL pk_real.c0 FROM pk_real WHERE pk_real.c0 = 0.5;
-- 0.5::FLOAT4 is equal to 0.5::DOUBLE PRECISION
SELECT ALL pk_real.c0 FROM pk_real WHERE pk_real.c0 = 0.5;

CREATE TABLE pk_smallint(c0 SMALLINT, PRIMARY KEY(c0 asc));
INSERT INTO pk_smallint VALUES(123), (-123);
EXPLAIN (COSTS OFF) SELECT c0 FROM pk_smallint WHERE (65568 > c0);
SELECT c0 FROM pk_smallint WHERE (65568 > c0);
EXPLAIN (COSTS OFF) SELECT c0 FROM pk_smallint WHERE (c0 > -65539);
SELECT c0 FROM pk_smallint WHERE (c0 > -65539);
EXPLAIN (COSTS OFF) SELECT c0 FROM pk_smallint WHERE (c0 = ANY(ARRAY[-65539, 65568]));
SELECT c0 FROM pk_smallint WHERE (c0 = ANY(ARRAY[-65539, 65568]));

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
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (2,3,2);
SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (2,3,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, v, r3) <= (2,3,60,1);
SELECT * FROM pk_range_int_asc WHERE (r1, r2, v, r3) <= (2,3,60,1);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) < (2,3,2);
SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) < (2,3,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (3,3,2);
SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (3,3,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) >= (3,3,2);
SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) >= (3,3,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) > (3,3,2);
SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) > (3,3,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) >= (1,4,5) AND (r1, r2, r3) <= (2,4,5);
SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) >= (1,4,5) AND (r1, r2, r3) <= (2,4,5);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) >= (1,2,3) AND (r1, r2, r3) <= (1,3,2) AND r3 IN (3,2,6);
SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) >= (1,2,3) AND (r1, r2, r3) <= (1,3,2) AND r3 IN (3,2,6);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) >= (1,1,5) AND (r1, r2, r3) <= (1,4,5) ORDER BY r1 DESC, r2 DESC, r3 DESC;
SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) >= (1,1,5) AND (r1, r2, r3) <= (1,4,5) ORDER BY r1 DESC, r2 DESC, r3 DESC;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) = (1,6,5);
SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) = (1,6,5);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (1,6,5) AND (r1,r2,r3) < (1,6,5);
SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (1,6,5) AND (r1,r2,r3) < (1,6,5);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (1,1,5) AND (r1,r2,r3) < (1,2,4) AND (r1,r2,r3) > (1,2,3) AND (r1,r2,r3) < (1,2,4) AND (r1,r2,r3) >= (1,2,3);
SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (1,1,5) AND (r1,r2,r3) < (1,2,4) AND (r1,r2,r3) > (1,2,3) AND (r1,r2,r3) < (1,2,4) AND (r1,r2,r3) >= (1,2,3);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (1,1,5) AND (r1, r2, r3) > (1,2,3) AND v IS NOT NULL;
SELECT * FROM pk_range_int_asc WHERE (r1, r2, r3) <= (1,1,5) AND (r1, r2, r3) > (1,2,3) AND v IS NOT NULL;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2);
SELECT * FROM pk_range_int_asc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_asc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2) AND (r1,r2,r3) = (1,2,3);
SELECT * FROM pk_range_int_asc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2) AND (r1,r2,r3) = (1,2,3);
DROP TABLE pk_range_int_asc;

-- Test composite keys and integer overflow (issue #32153 / DB-21846).
CREATE TABLE pk_comp (a INT, b TEXT, PRIMARY KEY (a ASC, b ASC));
INSERT INTO pk_comp VALUES (-5, 'q'), (-1, 'p'), (0, 'a'), (3, 'z');
-- Lower bound below int4 range: every row qualifies.
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_comp WHERE (a, b) >= (-4294967296, 'p') ORDER BY a, b;
SELECT * FROM pk_comp WHERE (a, b) >= (-4294967296, 'p') ORDER BY a, b;
-- Upper bound above int4 range: every row qualifies.
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_comp WHERE (a, b) < (4294967297, 'p') ORDER BY a, b;
SELECT * FROM pk_comp WHERE (a, b) < (4294967297, 'p') ORDER BY a, b;
-- Upper bound below int4 range: no row qualifies.
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_comp WHERE (a, b) < (-4294967296, 'p') ORDER BY a, b;
SELECT * FROM pk_comp WHERE (a, b) < (-4294967296, 'p') ORDER BY a, b;
-- Lower bound above int4 range: no row qualifies.
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_comp WHERE (a, b) >= (4294967297, 'p') ORDER BY a, b;
SELECT * FROM pk_comp WHERE (a, b) >= (4294967297, 'p') ORDER BY a, b;

-- NULL on a varlena key column must not crash while binding row bounds
-- (YbDatumToBinary used to detoast a null pointer).
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_comp WHERE (a, b) > (0, NULL) ORDER BY a, b;
SELECT * FROM pk_comp WHERE (a, b) > (0, NULL) ORDER BY a, b;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_comp WHERE (a, b) <= (0, NULL) ORDER BY a, b;
SELECT * FROM pk_comp WHERE (a, b) <= (0, NULL) ORDER BY a, b;
DROP TABLE pk_comp;

-- Same tests as above but the overflowing subkey is in the middle of PK
CREATE TABLE pk_comp (a TEXT, b INT, c TEXT, PRIMARY KEY (a ASC, b ASC, c ASC));
INSERT INTO pk_comp VALUES ('q', -5, 'a'), ('p', -1, 'b'), ('p', 5, 'b'), ('a', 1, 'c'), ('z', 3, 'd');
-- Lower bound below int4 range: 4 rows qualify.
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_comp WHERE (a, b, c) >= ('p', -4294967296, 'a') ORDER BY a, b, c;
SELECT * FROM pk_comp WHERE (a, b, c) >= ('p', -4294967296, 'a') ORDER BY a, b, c;
-- Upper bound above int4 range: 3 rows qualify.
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_comp WHERE (a, b, c) < ('p', 4294967297, 'a') ORDER BY a, b, c;
SELECT * FROM pk_comp WHERE (a, b, c) < ('p', 4294967297, 'a') ORDER BY a, b, c;
-- Upper bound below int4 range: 1 row qualifies.
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_comp WHERE (a, b, c) < ('p', -4294967296, 'a') ORDER BY a, b, c;
SELECT * FROM pk_comp WHERE (a, b, c) < ('p', -4294967296, 'a') ORDER BY a, b, c;
-- Lower bound above int4 range: 2 rows qualify.
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_comp WHERE (a, b, c) >= ('p', 4294967297, 'c') ORDER BY a, b, c;
SELECT * FROM pk_comp WHERE (a, b, c) >= ('p', 4294967297, 'c') ORDER BY a, b, c;
DROP TABLE pk_comp;

-- Row comparison on a range primary key whose columns are not at the same
-- positions in the table as in the index (#39289).  The leading column's
-- IS NOT NULL must be bound to that column, not to table column 1.  One
-- table goes through column drops/adds and primary key changes, and the row
-- comparisons are rerun after each step.
CREATE TABLE pk_alter (c1 INT, k1 INT, c2 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 DESC));
INSERT INTO pk_alter SELECT NULL, i % 3, i % 6, i % 7, i FROM generate_series(0, 11) i;
-- Column 1 is a live, all-NULL non-key column: rows must not be filtered on it.
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k2) < (1, 2) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k2) < (1, 2) ORDER BY v;
-- Drop the column before the key.
ALTER TABLE pk_alter DROP COLUMN c1;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k2) < (1, 2) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k2) < (1, 2) ORDER BY v;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k2) >= (2, 1) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k2) >= (2, 1) ORDER BY v;
-- Drop the column between the key columns.
ALTER TABLE pk_alter DROP COLUMN c2;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k2) < (1, 2) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k2) < (1, 2) ORDER BY v;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k2) >= (2, 1) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k2) >= (2, 1) ORDER BY v;
-- Add a column and put it in the middle of a new all-DESC key; its index
-- column order (k1, k3, k2) no longer follows table order.
ALTER TABLE pk_alter ADD COLUMN k3 INT;
UPDATE pk_alter SET k3 = v % 2;
ALTER TABLE pk_alter DROP CONSTRAINT pk_alter_pkey;
ALTER TABLE pk_alter ADD PRIMARY KEY (k1 DESC, k3 DESC, k2 DESC);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k3, k2) < (1, 1, 2) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k3, k2) < (1, 1, 2) ORDER BY v;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k3) >= (2, 1) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k3) >= (2, 1) ORDER BY v;
-- Dropping a key column drops the primary key.
ALTER TABLE pk_alter ADD COLUMN c3 INT;
ALTER TABLE pk_alter DROP COLUMN k3;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k2) < (1, 2) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k2) < (1, 2) ORDER BY v;
-- New key led by the last table column.
UPDATE pk_alter SET c3 = 90 + (v * 5) % 12;
ALTER TABLE pk_alter ADD PRIMARY KEY (c3 ASC, k1 ASC);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (c3, k1) < (93, 0) ORDER BY v;
SELECT * FROM pk_alter WHERE (c3, k1) < (93, 0) ORDER BY v;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (c3, k1) >= (99, 2) ORDER BY v;
SELECT * FROM pk_alter WHERE (c3, k1) >= (99, 2) ORDER BY v;
-- Mixed-direction key (ASC, DESC, ASC).
ALTER TABLE pk_alter DROP CONSTRAINT pk_alter_pkey;
ALTER TABLE pk_alter ADD PRIMARY KEY (k1 ASC, k2 DESC, v ASC);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k2, v) <= (1, 3, 10) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k2, v) <= (1, 3, 10) ORDER BY v;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k2, v) > (1, 3, 10) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k2, v) > (1, 3, 10) ORDER BY v;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k2) < (2, 0) AND (k1, k2) >= (1, 1) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k2) < (2, 0) AND (k1, k2) >= (1, 1) ORDER BY v;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE k2 > 1 AND (k1, k2, v) <= (1, 3, 10) ORDER BY v;
SELECT * FROM pk_alter WHERE k2 > 1 AND (k1, k2, v) <= (1, 3, 10) ORDER BY v;
-- A row comparison that does not start at the first key column is not
-- pushed down; the condition on the first key column is.
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE k1 = 1 AND (k2, v) < (3, 10) ORDER BY v;
SELECT * FROM pk_alter WHERE k1 = 1 AND (k2, v) < (3, 10) ORDER BY v;
ALTER TABLE pk_alter DROP CONSTRAINT pk_alter_pkey;
ALTER TABLE pk_alter ADD PRIMARY KEY (k1 DESC, k2 ASC, v DESC);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k2, v) <= (1, 3, 10) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k2, v) <= (1, 3, 10) ORDER BY v;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (k1, k2, v) > (1, 3, 10) ORDER BY v;
SELECT * FROM pk_alter WHERE (k1, k2, v) > (1, 3, 10) ORDER BY v;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE k1 = 1 AND (k2, v) < (3, 10) ORDER BY v;
SELECT * FROM pk_alter WHERE k1 = 1 AND (k2, v) < (3, 10) ORDER BY v;
-- Single-column key.
ALTER TABLE pk_alter DROP CONSTRAINT pk_alter_pkey;
ALTER TABLE pk_alter ADD PRIMARY KEY (v ASC);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (v, v) < (3, 3) ORDER BY v;
SELECT * FROM pk_alter WHERE (v, v) < (3, 3) ORDER BY v;
DROP TABLE pk_alter;
-- Partition with a dropped column, attached to a parent.
CREATE TABLE pk_alter (x INT, y INT, z INT, PRIMARY KEY (x ASC, y ASC)) PARTITION BY RANGE (x);
CREATE TABLE pk_alter_1 (junk INT, x INT, y INT, z INT, PRIMARY KEY (x ASC, y ASC));
ALTER TABLE pk_alter_1 DROP COLUMN junk;
ALTER TABLE pk_alter ATTACH PARTITION pk_alter_1 FOR VALUES FROM (0) TO (100);
INSERT INTO pk_alter SELECT i % 10, i, i FROM generate_series(1, 50) i;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_alter WHERE (x, y) < (3, 3) ORDER BY x, y;
SELECT * FROM pk_alter WHERE (x, y) < (3, 3) ORDER BY x, y;
DROP TABLE pk_alter;
-- Secondary index on a table with a dropped column, in a different column
-- order than the table.  Binds use index attnums, so the leading column's
-- IS NOT NULL is on c and must filter the rows where c is NULL.
CREATE TABLE sec_alter (junk INT, a INT, b INT, c INT, v INT PRIMARY KEY);
ALTER TABLE sec_alter DROP COLUMN junk;
CREATE INDEX sec_alter_cb ON sec_alter (c ASC, b DESC);
INSERT INTO sec_alter SELECT i % 5, i % 3, NULLIF(i % 4, 0), i FROM generate_series(0, 11) i;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) /*+ IndexScan(sec_alter sec_alter_cb) */ SELECT * FROM sec_alter WHERE (c, b) < (2, 1) ORDER BY v;
/*+ IndexScan(sec_alter sec_alter_cb) */ SELECT * FROM sec_alter WHERE (c, b) < (2, 1) ORDER BY v;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) /*+ IndexOnlyScan(sec_alter sec_alter_cb) */ SELECT c, b FROM sec_alter WHERE (c, b) >= (2, 1) ORDER BY c, b;
/*+ IndexOnlyScan(sec_alter sec_alter_cb) */ SELECT c, b FROM sec_alter WHERE (c, b) >= (2, 1) ORDER BY c, b;
DROP TABLE sec_alter;
-- A row comparison that does not start at the first key column is pushed
-- down on this branch.  Its leading column b is at index position 2 and
-- table column 2 is dropped: the IS NOT NULL must be bound to b, not to
-- table column 2.
CREATE TABLE pk_skip (a INT, junk INT, b INT, c INT, PRIMARY KEY (a ASC, b ASC, c ASC));
ALTER TABLE pk_skip DROP COLUMN junk;
INSERT INTO pk_skip SELECT i % 2, i, i FROM generate_series(1, 8) i;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_skip WHERE a = 1 AND (b, c) > (2, 2) ORDER BY b;
SELECT * FROM pk_skip WHERE a = 1 AND (b, c) > (2, 2) ORDER BY b;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_skip WHERE a = 1 AND (b, c) <= (4, 4) ORDER BY b;
SELECT * FROM pk_skip WHERE a = 1 AND (b, c) <= (4, 4) ORDER BY b;
DROP TABLE pk_skip;

-- test row comparison expressions where we have differing column orderings
CREATE TABLE pk_range_asc_desc_asc (r1 BIGINT, r2 INT, r3 INT, v INT, PRIMARY KEY(r1 asc, r2 desc, r3 asc));
INSERT INTO pk_range_asc_desc_asc SELECT i/25, (i/5) % 5, i % 5, i FROM generate_series(1, 125) AS i;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) <= (2,3,2);
SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) <= (2,3,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, v, r3) <= (2,3,60,1);
SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, v, r3) <= (2,3,60,1);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) >= (1,7,2);
SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) >= (1,7,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) > (8,7,3);
SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) > (8,7,3);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) >= (1,7,2) AND (r1, r2, r3) <= (3,2,1);
SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) >= (1,7,2) AND (r1, r2, r3) <= (3,2,1);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) >= (1,7,2) AND (r1, r2, r3) <= (3,2,1) ORDER BY r1 DESC, r2 ASC, r3 DESC;
SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r2, r3) >= (1,7,2) AND (r1, r2, r3) <= (3,2,1) ORDER BY r1 DESC, r2 ASC, r3 DESC;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2);
SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2) AND (r1,r2,r3) = (1,2,3);
SELECT * FROM pk_range_asc_desc_asc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2) AND (r1,r2,r3) = (1,2,3);
DROP TABLE pk_range_asc_desc_asc;

CREATE TABLE pk_range_desc_asc_desc (r1 BIGINT, r2 INT, r3 INT, v INT, PRIMARY KEY(r1 desc, r2 asc, r3 desc));
INSERT INTO pk_range_desc_asc_desc SELECT i/25, (i/5) % 5, i % 5, i FROM generate_series(1, 125) AS i;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, r3) <= (2,3,2);
SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, r3) <= (2,3,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, v, r3) <= (2,3,60,1);
SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, v, r3) <= (2,3,60,1);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, r3) >= (1,7,2);
SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, r3) >= (1,7,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, r3) >= (1,7,2) AND (r1, r2, r3) <= (3,2,1);
SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, r3) >= (1,7,2) AND (r1, r2, r3) <= (3,2,1);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, r3) >= (1,7,2) AND (r1, r2, r3) <= (3,2,1) ORDER BY r1 DESC, r2 ASC, r3 DESC;
SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r2, r3) >= (1,7,2) AND (r1, r2, r3) <= (3,2,1) ORDER BY r1 DESC, r2 ASC, r3 DESC;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2);
SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2) AND (r1,r2,r3) = (1,2,3);
SELECT * FROM pk_range_desc_asc_desc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2) AND (r1,r2,r3) = (1,2,3);
DROP TABLE pk_range_desc_asc_desc;

CREATE TABLE pk_range_int_desc (r1 INT, r2 INT, r3 INT, v INT, PRIMARY KEY(r1 desc, r2 desc, r3 desc));
INSERT INTO pk_range_int_desc SELECT i/25, (i/5) % 5, i % 5, i FROM generate_series(1, 125) AS i;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) <= (2,3,2);
SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) <= (2,3,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r2, v, r3) <= (2,3,60,1);
SELECT * FROM pk_range_int_desc WHERE (r1, r2, v, r3) <= (2,3,60,1);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) < (2,3,2);
SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) < (2,3,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) <= (3,3,2);
SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) <= (3,3,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) >= (3,3,2);
SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) >= (3,3,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) > (3,3,2);
SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) > (3,3,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) >= (1,4,5) AND (r1, r2, r3) <= (2,4,5);
SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) >= (1,4,5) AND (r1, r2, r3) <= (2,4,5);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) >= (1,2,3) AND (r1, r2, r3) <= (1,3,2) AND r3 IN (3,2,6);
SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) >= (1,2,3) AND (r1, r2, r3) <= (1,3,2) AND r3 IN (3,2,6);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) >= (1,4,5) AND (r1, r2, r3) <= (1,6,5) ORDER BY r1 ASC, r2 ASC, r3 ASC;
SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) >= (1,4,5) AND (r1, r2, r3) <= (1,6,5) ORDER BY r1 ASC, r2 ASC, r3 ASC;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) = (1,6,5);
SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) = (1,6,5);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) <= (1,6,5) AND (r1,r2,r3) < (1,6,5);
SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) <= (1,6,5) AND (r1,r2,r3) < (1,6,5);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) <= (1,1,5) AND (r1,r2,r3) < (1,2,4) AND (r1,r2,r3) > (1,2,3) AND (r1,r2,r3) < (1,2,4) AND (r1,r2,r3) >= (1,2,3);
SELECT * FROM pk_range_int_desc WHERE (r1, r2, r3) <= (1,1,5) AND (r1,r2,r3) < (1,2,4) AND (r1,r2,r3) > (1,2,3) AND (r1,r2,r3) < (1,2,4) AND (r1,r2,r3) >= (1,2,3);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2);
SELECT * FROM pk_range_int_desc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_desc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2) AND (r1,r2,r3) = (1,2,3);
SELECT * FROM pk_range_int_desc WHERE (r1, r3) <= (1,3) AND (r1,r2) < (1,3) AND (r1,r2) >= (1,2) AND (r1,r2,r3) = (1,2,3);
EXPLAIN (COSTS OFF) SELECT * FROM pk_range_int_desc WHERE r2 IN (1,3,5) ORDER BY r1 DESC, r2 DESC LIMIT 10;
SELECT * FROM pk_range_int_desc WHERE r2 IN (1,3,5) ORDER BY r1 DESC, r2 DESC LIMIT 10;
DROP TABLE pk_range_int_desc;

CREATE TABLE pk_range_int_text (r1 INT, r2 TEXT, r3 BIGINT, v INT, PRIMARY KEY(r1 asc, r2 asc, r3 asc));
INSERT INTO pk_range_int_text SELECT i/25, concat('abc', ((i/5) % 5)::TEXT), i % 5, i FROM generate_series(1, 125) AS i;
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) <= (2,'ab2'::text,2);
SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) <= (2,'ab2'::text,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_text WHERE (r1, r2, v, r3) <= (2,'abc3'::text,60,1);
SELECT * FROM pk_range_int_text WHERE (r1, r2, v, r3) <= (2,'abc3'::text,60,1);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) < (2,'abc3'::text,2);
SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) < (2,'abc3'::text,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) <= (3,'abb3'::text,2);
SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) <= (3,'abb3'::text,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) >= (3,'abc3'::text,2);
SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) >= (3,'abc3'::text,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) > (3,'abc3'::text,2);
SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) > (3,'abc3'::text,2);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) >= (1,'abc4'::text,5) AND (r1, r2, r3) <= (2,'abc4'::text,5);
SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) >= (1,'abc4'::text,5) AND (r1, r2, r3) <= (2,'abc4'::text,5);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) >= (1,'abc2'::text,3) AND (r1, r2, r3) <= (1,'abc3'::text,2) AND r3 IN (3,2,6);
SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) >= (1,'abc2'::text,3) AND (r1, r2, r3) <= (1,'abc3'::text,2) AND r3 IN (3,2,6);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) >= (1,'ab'::text,5) AND (r1, r2, r3) <= (1,'abcd'::text,5) ORDER BY r1 ASC, r2 ASC, r3 ASC;
SELECT * FROM pk_range_int_text WHERE (r1, r2, r3) >= (1,'ab'::text,5) AND (r1, r2, r3) <= (1,'abcd'::text,5) ORDER BY r1 ASC, r2 ASC, r3 ASC;
DROP TABLE pk_range_int_text;

CREATE TABLE null_test(a int, b int);
CREATE INDEX ON null_test(a asc, b asc);
INSERT INTO null_test VALUES (NULL, 9), (9, NULL), (9,8), (10,9);
EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM null_test WHERE (a,b) >= (9, 8);
SELECT * FROM null_test WHERE (a,b) >= (9, 8);

EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM null_test WHERE (a,b) <= (9, 8);
SELECT * FROM null_test WHERE (a,b) <= (9, 8);

EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM null_test WHERE (a,b) <= (9, 8);
SELECT * FROM null_test WHERE (a,b) <= (9, 8);

EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM null_test WHERE (a,b) >= (8, 9);
SELECT * FROM null_test WHERE (a,b) >= (8, 9);

EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE)
/*+ IndexOnlyScan(null_test) */
SELECT * FROM null_test WHERE (a,b) >= (8, 9);
/*+ IndexOnlyScan(null_test) */
SELECT * FROM null_test WHERE (a,b) >= (8, 9);


EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE)
/*+ IndexOnlyScan(null_test) */
SELECT * FROM null_test WHERE a > 8 OR (a = 8 AND b >= NULL);

/*+ IndexOnlyScan(null_test) */
SELECT * FROM null_test WHERE a > 8 OR (a = 8 AND b >= NULL);


EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE)
/*+ Set(enable_material OFF) Leading((t1 t2)) IndexOnlyScan(t1) IndexOnlyScan(t2) */
SELECT * FROM null_test t1 JOIN null_test t2 ON (t1.a, t1.b) >= (t2.a, t2.b);

/*+ Set(enable_material OFF) Leading((t1 t2)) IndexOnlyScan(t1) IndexOnlyScan(t2) */
SELECT * FROM null_test t1 JOIN null_test t2 ON (t1.a, t1.b) >= (t2.a, t2.b);


EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE)
/*+ Set(enable_material OFF) Leading((t1 t2)) IndexOnlyScan(t1) IndexOnlyScan(t2) */
SELECT * FROM null_test t1 JOIN null_test t2 ON t1.a > t2.a OR (t1.a = t2.a AND t1.b >= t2.b);

/*+ Set(enable_material OFF) Leading((t1 t2)) IndexOnlyScan(t1) IndexOnlyScan(t2) */
SELECT * FROM null_test t1 JOIN null_test t2 ON t1.a > t2.a OR (t1.a = t2.a AND t1.b >= t2.b);
DROP TABLE null_test;

-- make sure row comparisons don't operate on hash keys yet
CREATE TABLE pk_hash_range_int (h int, r1 int, r2 int, r3 int, PRIMARY KEY(h hash, r1 asc, r2 asc, r3 asc));
INSERT INTO pk_hash_range_int SELECT i/25, (i/5) % 5, i % 5, i FROM generate_series(1, 125) AS i;
/*+ IndexScan(pk_hash_range_int) */ EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_hash_range_int WHERE (r1, r2) <= (3, 2);
/*+ IndexScan(pk_hash_range_int) */ SELECT * FROM pk_hash_range_int WHERE (r1, r2) <= (3, 2);
/*+ IndexScan(pk_hash_range_int) */ EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT * FROM pk_hash_range_int WHERE h = 1 AND (r1, r2) <= (3, 2) AND r1 <= 2;
/*+ IndexScan(pk_hash_range_int) */ SELECT * FROM pk_hash_range_int WHERE h = 1 AND (r1, r2) <= (3, 2) AND r1 <= 2;
/*+ IndexScan(pk_hash_range_int) */ EXPLAIN (COSTS OFF, TIMING OFF, SUMMARY OFF, ANALYZE) SELECT sum(r1) FROM pk_hash_range_int WHERE h = 1 AND (r1, r2) <= (3, 2) AND r1 <= 2;
/*+ IndexScan(pk_hash_range_int) */ SELECT sum(r1) FROM pk_hash_range_int WHERE h = 1 AND (r1, r2) <= (3, 2) AND r1 <= 2;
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
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT a, b FROM test_tbl WHERE a = 4;
SELECT a, b FROM test_tbl WHERE a = 4;
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) SELECT a, b FROM test_tbl WHERE b = 4;
SELECT a, b FROM test_tbl WHERE b = 4;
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

explain (costs off) select * from sample where b < 2 and b >= 2;
select * from sample where b < 2 and b >= 2;

explain (costs off) select * from sample where b >= 2 and b < 2;
select * from sample where b >= 2 and b < 2;

explain (costs off) select * from sample where b < 2 and b >= 2;
select * from sample where b < 2 and b >= 2;

explain (costs off) select * from sample where b <= 2 and b < 2 and b >= 2;
select * from sample where b <= 2 and b < 2 and b >= 2;

explain (costs off) select * from sample where b <= 2 and b >= 2;
select * from sample where b <= 2 and b >= 2;

explain (costs off) select * from sample where b <= 3 and b <= 2 and b >= 2;
select * from sample where b <= 3 and b <= 2 and b >= 2;

drop table sample;

-- GHI 21451 HASH Index on multiple expressions
drop table IF EXISTS t1;
create table t1 (c1 bigint, c2 jsonb, primary key ((c1)));
insert into t1 (c1,c2) values (1,'{"c3":1,"c4":1}');
insert into t1 (c1,c2) values (2,'{"c3":2,"c4":2}');
create index t1_idx on t1 (((c2->>'c3'), (c2->>'c4')) hash);

select * from t1;
/*+IndexScan(t1 t1_idx)*/ explain (costs off) select * from t1 where (c2->>'c3') = '4';
/*+IndexScan(t1 t1_idx)*/ select * from t1 where (c2->>'c3') = '4';
/*+IndexScan(t1 t1_idx)*/ explain (costs off) select * from t1 where (c2->>'c4') = '4';
/*+IndexScan(t1 t1_idx)*/ select * from t1 where (c2->>'c4') = '4';
/*+IndexScan(t1 t1_idx)*/ explain (costs off) select * from t1 where (c2->>'c3') = '4' and (c2->>'c4') = '4';
/*+IndexScan(t1 t1_idx)*/ select * from t1 where (c2->>'c3') = '4' and (c2->>'c4') = '4';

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
-- prevents "all_ordinary_keys_bound"
set yb_pushdown_is_not_null to false;
-- inequality prevents PK usage, IN sets a scan key flag that makes v1 wanted for rechecks
explain (costs off) select v2 from t1 where k1 = 1 and k2 > 0 and v1 IN (1, 2);
select v2 from t1 where k1 = 1 and k2 > 0 and v1 IN (1, 2);
drop table t1;

-- Test row compares with shuffled column orders (tests internal attnum handling).
create table t1(y int, a uuid, z text, b timestamptz, PRIMARY KEY(b asc, y, a, z));
insert into t1 (a, b, y, z) values ('00000000-0000-0000-0000-000000000000', '2021-01-01 00:00:00', 2, 'foo');
insert into t1 (a, b, y, z) values ('00000000-0000-0000-0000-000000000001', '2021-01-01 00:00:00', 1, 'bar');
insert into t1 (a, b, y, z) values ('00000000-0000-0000-0000-000000000001', '2021-01-01 00:00:00', 2, 'foo');
explain (costs off) select * from t1 where (b, a) >= ('2021-01-01 00:00:00', '00000000-0000-0000-0000-000000000001') and (y, z) >= (2, 'baz');
select * from t1 where (b, a) >= ('2021-01-01 00:00:00', '00000000-0000-0000-0000-000000000001') and (y, z) >= (2, 'baz');
drop table t1;

-- GHI #26717 IndexOnlyScan recheck - selecting a constant
create table simple (i int);
create index on simple(i, i asc);
insert into simple values (1);
explain (analyze, costs off, timing off, summary off)
/*+ IndexOnlyScan(simple) */ SELECT 'a' FROM simple WHERE i < 5;
/*+ IndexOnlyScan(simple) */ SELECT 'a' FROM simple WHERE i < 5;

-- GHI #26713 IndexOnlyScan recheck - selecting an aggregate
explain (analyze, costs off, timing off, summary off)
/*+ IndexOnlyScan(simple) */ SELECT COUNT(*) FROM simple WHERE i < 5;
/*+ IndexOnlyScan(simple) */ SELECT COUNT(*) FROM simple WHERE i < 5;

-- GHI #26705 IndexOnlyScan recheck - selecting nothing from the table
explain (analyze, costs off, timing off, summary off)
/*+ IndexOnlyScan(s2) */ SELECT s1.* FROM simple s1, simple s2 WHERE s2.i < 5;
/*+ IndexOnlyScan(s2) */ SELECT s1.* FROM simple s1, simple s2 WHERE s2.i < 5;

-- set a size limit. this indicates the size of the response
set yb_fetch_row_limit = 0;
set yb_fetch_size_limit = '3kB';
insert into simple select * from generate_series(2, 1000);
explain (analyze, dist, costs off, timing off, summary off)
/*+ IndexOnlyScan(simple) */ SELECT 'a' FROM simple WHERE i < 5;

reset yb_fetch_row_limit;
reset yb_fetch_size_limit;

drop table simple;
