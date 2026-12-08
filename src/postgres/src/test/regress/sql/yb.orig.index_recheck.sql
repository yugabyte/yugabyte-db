---
--- YB Index Recheck Test
---
--- Cases:
--- 1. Conditions that are trying to bind to a column that already has a higher
---    priority condition bound to it.  We prioritize equality filters over
---    inequality filters.
--- 2. Incomplete bindings to hash keys.
--- 3. Conditions whose operands don’t match in type. (including UDTs)
--- 4. Unsupported RowComparisonExpressions
--- 5. Non-equality SAOP conditions, which are filters rather than index
---    conditions.

\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename

\set explain_analyze 'EXPLAIN (ANALYZE, DIST, SUMMARY OFF, TIMING OFF, COSTS OFF)'
SET enable_seqscan = off;

--- - ---
--- 1 --- Columns with a higher priority condition
--- - ---

CREATE TABLE t_multiple_binds(a int, b int, primary key(a asc, b asc));
CREATE INDEX t_a_b_idx ON t_multiple_binds(a ASC, b ASC);
INSERT INTO t_multiple_binds SELECT i, j FROM generate_series(1, 10) i, generate_series(1, 10) j;
SET yb_enable_advanced_index_cond_fold = off;
-- These two can send all conditions because the conditions are on seperate keys. No recheck required.
:explain_analyze /*+ IndexScan(t t_multiple_binds_pkey) */ SELECT * FROM t_multiple_binds t WHERE a IN (1,2) and b <= 5;
:explain_analyze /*+ IndexScan(t t_a_b_idx) */ SELECT * FROM t_multiple_binds t WHERE a IN (1,2) and b <= 5;
-- These can only bind one condition to the key, so recheck is required.
:explain_analyze /*+ IndexScan(t t_multiple_binds_pkey) */ SELECT * FROM t_multiple_binds t WHERE a <= 7 AND a = 8;
:explain_analyze /*+ IndexScan(t t_multiple_binds_pkey) */ SELECT * FROM t_multiple_binds t WHERE b <= 7 AND b = 8;
:explain_analyze /*+ IndexScan(t t_a_b_idx) */ SELECT * FROM t_multiple_binds t WHERE a <= 7 AND a = 8;
:explain_analyze /*+ IndexScan(t t_a_b_idx) */ SELECT * FROM t_multiple_binds t WHERE b <= 7 AND b = 8;

RESET yb_enable_advanced_index_cond_fold;

-- Inequality bounds fold into the IN array, reducing rows fetched from DocDB.
-- lower bound: IN (1..5) prunes to (3,4,5)
:explain_analyze /*+ IndexScan(t t_multiple_binds_pkey) */ SELECT * FROM t_multiple_binds t WHERE a IN (1,2,3,4,5) AND a >= 3;
-- both bounds: IN (1..5) prunes to (3,4)
:explain_analyze /*+ IndexScan(t t_multiple_binds_pkey) */ SELECT * FROM t_multiple_binds t WHERE a IN (1,2,3,4,5) AND a >= 3 AND a < 5;
-- all elements pruned, 0 rows
:explain_analyze /*+ IndexScan(t t_multiple_binds_pkey) */ SELECT * FROM t_multiple_binds t WHERE a IN (1,2,3) AND a > 5;
-- Index Only Scan + IN + inequality
:explain_analyze /*+ IndexOnlyScan(t t_a_b_idx) */ SELECT a, b FROM t_multiple_binds t WHERE a IN (1,2,3,4,5) AND a >= 3;

DROP TABLE t_multiple_binds;

--- - ---
--- 2 --- Incomplete bindings to hash partition keys (#26742)
--- - ---

CREATE TABLE t_incomplete_binds (h1 int, h2 int, r1 int, r2 int, s serial PRIMARY KEY);
INSERT INTO t_incomplete_binds SELECT i, j, i, j FROM generate_series(1, 10) i, generate_series(1, 10) j;
CREATE INDEX t_hash_hash ON t_incomplete_binds((h1, h2) HASH);
CREATE INDEX t_hash_range ON t_incomplete_binds(h1, r2 ASC);
CREATE INDEX t_range_range ON t_incomplete_binds(r1 ASC, r2 ASC);

-- full bindings (no recheck required)
:explain_analyze SELECT * FROM t_incomplete_binds WHERE h1 = 1 AND h2 = 5;
:explain_analyze SELECT * FROM t_incomplete_binds WHERE h1 = 1 AND r2 < 5;
:explain_analyze SELECT * FROM t_incomplete_binds WHERE r1 < 1 AND r2 < 5;

-- partial bindings (recheck required)
:explain_analyze /*+ IndexScan(t t_hash_hash) */ SELECT * FROM t_incomplete_binds t WHERE h2 = 5;
:explain_analyze /*+ IndexScan(t t_hash_range) */ SELECT * FROM t_incomplete_binds t WHERE r2 < 5;
:explain_analyze /*+ IndexScan(t t_range_range) */ SELECT * FROM t_incomplete_binds t WHERE r2 < 5;

-- an out-of-range equality means no row can match, so nothing is read, whether
-- or not the hash columns are all bound
:explain_analyze /*+ IndexScan(t t_hash_hash) */ SELECT * FROM t_incomplete_binds t WHERE h1 = 1 AND h2 = 2147483648;
:explain_analyze /*+ IndexScan(t t_hash_hash) */ SELECT * FROM t_incomplete_binds t WHERE h2 = 2147483648;
:explain_analyze /*+ IndexScan(t t_hash_range) */ SELECT * FROM t_incomplete_binds t WHERE r2 = 2147483648;

DROP TABLE t_incomplete_binds;

--- - ---
--- 3 --- Cross type index comparisons
--- - ---

-- A domain is stored like its base type, so each case in this section runs on
-- a table of plain types and on a twin (suffix _dom) whose columns are domains
-- over those types.  The two must agree on what is an index condition and on
-- whether it is rechecked.  Two differences are expected: a domain column
-- shows a ::type relabel in its conditions, and a condition that is not an
-- index condition is a Storage Filter on a plain column but a Filter on a
-- domain column.
-- (#26306): expression pushdown does not support domain types.
-- Cases that only a domain can have are in yb.orig.index_recheck_domain.
CREATE DOMAIN dom_i2 AS int2;
CREATE DOMAIN dom_i4 AS int4;
CREATE DOMAIN dom_i8 AS int8;
CREATE DOMAIN dom_f4 AS float4;
CREATE DOMAIN dom_f8 AS float8;
CREATE DOMAIN dom_num AS numeric;
CREATE DOMAIN dom_name AS name;
CREATE DOMAIN dom_txt AS text;
CREATE DOMAIN dom_vc AS varchar(8);
CREATE DOMAIN dom_bc AS char(8);
\set Q1
\set Q2 '_dom'

----- integer comparisons ----
CREATE TABLE t_int(i2 int2, i4 int4, i8 int8, f4 float4, f8 float8,
                   s serial PRIMARY KEY);
CREATE INDEX t_int_i2 ON t_int(i2 ASC);
CREATE INDEX t_int_i4 ON t_int(i4 ASC);
CREATE INDEX t_int_i8 ON t_int(i8 ASC);
INSERT INTO t_int VALUES (     1,           1,                    1);
INSERT INTO t_int VALUES (     2,           2,                    3);
INSERT INTO t_int VALUES (-32768, -2147483648, -9223372036854775808);
INSERT INTO t_int VALUES ( 32767,  2147483647,  9223372036854775807);
CREATE TABLE t_int_dom(i2 dom_i2, i4 dom_i4, i8 dom_i8, f4 dom_f4, f8 dom_f8,
                       s dom_i4 PRIMARY KEY);
CREATE INDEX t_int_i2_dom ON t_int_dom(i2 ASC);
CREATE INDEX t_int_i4_dom ON t_int_dom(i4 ASC);
CREATE INDEX t_int_i8_dom ON t_int_dom(i8 ASC);
INSERT INTO t_int_dom SELECT * FROM t_int;

-- these are each within range, so no recheck is required, for each pair of
-- column type and value type
\set P1 'i2'
\set P2 'i4'
\set P3 'i8'
\set R1 'int2'
\set R2 'int4'
\set R3 'int8'
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE :P = 1:::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE :P > 1:::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE :P < 1:::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE :P = ANY(ARRAY[1, 2, 3]:::R[]);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE s = 1;'
\i :run_query

-- these equalities are out of range, so no row can match and nothing is read
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i2 = 32768;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i2 = -32769;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i2 = 4294967297;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i4 = 2147483648;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE s = 2147483648;'
\i :run_query
-- i8 <op> numeric casts the column, so the conditions are filters on a
-- sequential scan
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i8 = 9223372036854775809;'
\i :run_query

-- these inequalities are out of range, so their key is not bound and recheck is
-- required
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i2 < 32768;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i2 > 32768;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i2 > 4294967297;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i4 > 2147483648;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i4 < 2147483648;'
\i :run_query
-- i8 <op> numeric casts the column, so the conditions are filters on a
-- sequential scan
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i8 > 9223372036854775809;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i8 < 9223372036854775809;'
\i :run_query

-- the out-of-range element is dropped from the IN list, so no recheck is
-- required
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i2 IN (1, 2, 32767, 32768);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i2 IN (1, 2, 32767, 4294967297);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i4 IN (1, 2, 2147483647, 2147483648);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE s IN (1, 2, 2147483647, 2147483648);'
\i :run_query
-- i8 <op> numeric casts the column, so the conditions are filters on a
-- sequential scan
\set query ':explain_analyze SELECT * FROM t_int:Q WHERE i8 IN (1, 2, 9223372036854775807, 9223372036854775808);'
\i :run_query

-- in-range and out-of-range equality as a parameter of a generic plan
SET plan_cache_mode = force_generic_plan;
\set query 'PREPARE t_int_i2_eq:Q(int4) AS SELECT * FROM t_int:Q WHERE i2 = $1;'
\i :run_query
\set query ':explain_analyze EXECUTE t_int_i2_eq:Q(1);'
\i :run_query
\set query ':explain_analyze EXECUTE t_int_i2_eq:Q(32768);'
\i :run_query
\set query 'DEALLOCATE t_int_i2_eq:Q;'
\i :run_query
RESET plan_cache_mode;

-- aggregate pushdown, which a constant out-of-range equality allows since the
-- scan reads nothing
\unset P3
\set P1 ':explain_analyze'
\set P2
\set hint '/*+ IndexScan(t_int t_int_i4) IndexScan(t_int_dom t_int_i4_dom) */'
\set query ':P SELECT count(*) FROM t_int:Q WHERE i4 = 2147483648;'
\i :run_query
\set query ':P :hint SELECT count(*) FROM t_int:Q WHERE i4 = 2147483648;'
\i :run_query
\set query ':P SELECT count(*) FROM t_int:Q WHERE s = 2147483648;'
\i :run_query

-- aggregate pushdown with a subquery value, which is not yet known when the
-- executor decides whether to push the aggregate down
\set query ':P SELECT count(*) FROM t_int:Q WHERE i4 = (SELECT 2147483648::int8);'
\i :run_query
\set query ':P :hint SELECT count(*) FROM t_int:Q WHERE i4 = (SELECT 2147483648::int8);'
\i :run_query
\set query ':P SELECT count(*) FROM t_int:Q WHERE s = (SELECT 2147483648::int8);'
\i :run_query

DROP TABLE t_int, t_int_dom;

-- a hash key is bound only when each of its columns has a condition
CREATE TABLE t_hash(h1 int2, h2 int2, v int, PRIMARY KEY((h1, h2) HASH));
CREATE TABLE t_hash_dom(h1 dom_i2, h2 dom_i2, v int, PRIMARY KEY((h1, h2) HASH));
INSERT INTO t_hash SELECT i, i, i FROM generate_series(1, 10) i;
INSERT INTO t_hash_dom SELECT * FROM t_hash;
\set query ':explain_analyze SELECT * FROM t_hash:Q WHERE h1 = 5:::R AND h2 = 5:::R;'
\i :run_query

-- yb_hash_code, IS NULL and IS NOT NULL carry no value to compare types with
\set query ':explain_analyze SELECT * FROM t_hash:Q WHERE yb_hash_code(h1, h2) <= 32767;'
\i :run_query
CREATE TABLE t_null(pad int, k int4, s serial PRIMARY KEY);
CREATE TABLE t_null_dom(pad int, k dom_i4, s serial PRIMARY KEY);
CREATE INDEX t_null_k ON t_null(k ASC);
CREATE INDEX t_null_k_dom ON t_null_dom(k ASC);
INSERT INTO t_null
  SELECT i, CASE WHEN i % 2 = 0 THEN NULL ELSE i END FROM generate_series(1, 10) i;
INSERT INTO t_null_dom SELECT * FROM t_null;
\set query ':explain_analyze SELECT * FROM t_null:Q WHERE k IS NULL;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_null:Q WHERE k IS NOT NULL;'
\i :run_query

DROP TABLE t_hash, t_hash_dom, t_null, t_null_dom;

----- row comparisons and row IN ----
CREATE TABLE t_row(a int4, b int4, v int, PRIMARY KEY(a ASC, b ASC));
CREATE TABLE t_row_dom(a dom_i4, b dom_i4, v int, PRIMARY KEY(a ASC, b ASC));
CREATE TABLE t_row_i2(a int2, b int2, v int, PRIMARY KEY(a ASC, b ASC));
CREATE TABLE t_row_i2_dom(a dom_i2, b dom_i2, v int, PRIMARY KEY(a ASC, b ASC));
INSERT INTO t_row SELECT i, i, i FROM generate_series(1, 10) i;
INSERT INTO t_row_dom SELECT * FROM t_row;
INSERT INTO t_row_i2 SELECT * FROM t_row;
INSERT INTO t_row_i2_dom SELECT * FROM t_row;

-- these are each within range, so the row bound needs no recheck
\set query ':explain_analyze SELECT * FROM t_row:Q WHERE (a, b) <= (3:::R, 3:::R);'
\i :run_query
-- a row comparison stops binding at the first value that is out of range
\set query ':explain_analyze SELECT * FROM t_row:Q WHERE (a, b) >= (4294967299, 1);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_row:Q WHERE (a, b) <= (4294967299, 1);'
\i :run_query

-- row IN, which a batched nested loop join produces
CREATE TABLE t_outer(x int, y int);
CREATE TABLE t_outer_wide(x int, y int);
INSERT INTO t_outer VALUES (1, 1), (2, 2), (3, 3);
INSERT INTO t_outer_wide VALUES (3, 3), (65541, 65541);
SET yb_prefer_bnl = on;
SET yb_bnl_batch_size = 3;
SET enable_hashjoin = off;
SET enable_mergejoin = off;
SET enable_nestloop = off;
-- key columns as wide as the outer values, so each tuple is looked up
\set query ':explain_analyze SELECT i.* FROM t_outer o JOIN t_row:Q i ON i.a = o.x AND i.b = o.y;'
\i :run_query
-- key columns narrower than the outer values: (65541, 65541) is out of range,
-- so it is dropped from the batch and only (3, 3) is looked up
\set query ':explain_analyze SELECT i.* FROM t_outer_wide o JOIN t_row_i2:Q i ON i.a = o.x AND i.b = o.y;'
\i :run_query
RESET yb_prefer_bnl;
RESET yb_bnl_batch_size;
RESET enable_hashjoin;
RESET enable_mergejoin;
RESET enable_nestloop;

DROP TABLE t_row, t_row_dom, t_row_i2, t_row_i2_dom, t_outer, t_outer_wide;

----- float comparisons ----
CREATE TABLE t_float(f4 float4, f8 float8, s serial PRIMARY KEY);
CREATE INDEX t_float_f4 ON t_float(f4 ASC);
CREATE INDEX t_float_f8 ON t_float(f8 ASC);

INSERT INTO t_float VALUES (1,                    1);
INSERT INTO t_float VALUES (1.2,                  1.2);
INSERT INTO t_float VALUES (1.2345,               1.2345);
INSERT INTO t_float VALUES (1.23456,              1.23456);
INSERT INTO t_float VALUES (1.234567,             1.234567);
INSERT INTO t_float VALUES (1.2345678,            1.2345678);
INSERT INTO t_float VALUES (1.23456789,           1.23456789);
INSERT INTO t_float VALUES (1.234567890,          1.234567890);
INSERT INTO t_float VALUES (1.2345678901,         1.2345678901);
INSERT INTO t_float VALUES (1.23456789012,        1.23456789012);
INSERT INTO t_float VALUES (1.234567890123,       1.234567890123);
INSERT INTO t_float VALUES (1.2345678901234,      1.2345678901234);
INSERT INTO t_float VALUES (1.23456789012345,     1.23456789012345);
INSERT INTO t_float VALUES (1.234567890123456,    1.234567890123456);
INSERT INTO t_float VALUES (1.2345678901234567,   1.2345678901234567);
INSERT INTO t_float VALUES (1.23456789012345678,  1.23456789012345678);

CREATE TABLE t_float_dom(f4 dom_f4, f8 dom_f8, s serial PRIMARY KEY);
CREATE INDEX t_float_f4_dom ON t_float_dom(f4 ASC);
CREATE INDEX t_float_f8_dom ON t_float_dom(f8 ASC);
INSERT INTO t_float_dom SELECT * FROM t_float;

\set query ':explain_analyze SELECT * FROM t_float:Q WHERE f4 = 1.23456789;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_float:Q WHERE f4 < 1.23456789;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_float:Q WHERE f4 > 1.23456789;'
\i :run_query

\set query ':explain_analyze SELECT * FROM t_float:Q WHERE f4 = 1.2345678901234567;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_float:Q WHERE f4 < 1.2345678901234567;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_float:Q WHERE f4 > 1.2345678901234566;'
\i :run_query

\set query ':explain_analyze SELECT * FROM t_float:Q WHERE f8 = 1.2345678901234567;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_float:Q WHERE f8 < 1.2345678901234567;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_float:Q WHERE f8 > 1.2345678901234566;'
\i :run_query

DROP TABLE t_float, t_float_dom;

-- TODO: add tests for casting between dates and timestamp

----- text comparisons ---- (#24384)
CREATE TABLE t_name(v name);
CREATE TABLE t_text(v text);
CREATE INDEX t_name_range ON t_name(v ASC);
CREATE INDEX t_text_range ON t_text(v ASC);

INSERT INTO t_name VALUES ('aa'), ('ab'), ('ac'), ('ad'), ('ba'), ('bb'), ('bc'), ('bd');
INSERT INTO t_text VALUES ('aa'), ('ab'), ('ac'), ('ad'), ('ba'), ('bb'), ('bc'), ('bd');

CREATE TABLE t_name_dom(v dom_name);
CREATE TABLE t_text_dom(v dom_txt);
CREATE INDEX t_name_range_dom ON t_name_dom(v ASC);
CREATE INDEX t_text_range_dom ON t_text_dom(v ASC);
INSERT INTO t_name_dom SELECT * FROM t_name;
INSERT INTO t_text_dom SELECT * FROM t_text;

\set query ':explain_analyze SELECT * FROM t_name:Q WHERE v >= ''b''::name;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_name:Q WHERE v >= ''b''::text;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_name:Q WHERE v LIKE ''a%'';'
\i :run_query

\set query ':explain_analyze SELECT * FROM t_text:Q WHERE v >= ''b''::name;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_text:Q WHERE v >= ''b''::text;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_text:Q WHERE v LIKE ''a%'';'
\i :run_query

DROP TABLE t_name, t_text, t_name_dom, t_text_dom;

-- Each pair of text, varchar and char as column type and value type.  A
-- varchar column against a bpchar value and a char column against a text value
-- have no operator, so the column is cast and the condition is a filter on a
-- sequential scan.
CREATE TABLE t_str(tx text, vc varchar(8), bc char(8), s serial PRIMARY KEY);
CREATE INDEX t_str_tx ON t_str(tx ASC);
CREATE INDEX t_str_vc ON t_str(vc ASC);
CREATE INDEX t_str_bc ON t_str(bc ASC);
INSERT INTO t_str
  SELECT v, v, v FROM (SELECT lpad(i::text, 2, '0') FROM generate_series(1, 10) i) AS g(v);
CREATE TABLE t_str_dom(tx dom_txt, vc dom_vc, bc dom_bc, s serial PRIMARY KEY);
CREATE INDEX t_str_tx_dom ON t_str_dom(tx ASC);
CREATE INDEX t_str_vc_dom ON t_str_dom(vc ASC);
CREATE INDEX t_str_bc_dom ON t_str_dom(bc ASC);
INSERT INTO t_str_dom SELECT * FROM t_str;
\set P1 'tx'
\set P2 'vc'
\set P3 'bc'
\set R1 'text'
\set R2 'varchar'
\set R3 'bpchar'
\set query ':explain_analyze SELECT * FROM t_str:Q WHERE :P = ''05'':::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_str:Q WHERE :P >= ''08'':::R;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_str:Q WHERE :P = ANY(ARRAY[''02'', ''05'', ''09'']:::R[]);'
\i :run_query

-- a value longer than a varchar or char column allows is a key that no row can
-- hold, so it is pushed down as it is and matches nothing
\set query ':explain_analyze SELECT * FROM t_str:Q WHERE vc = ''0123456789''::text;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_str:Q WHERE vc = ANY(ARRAY[''05'', ''0123456789'']::text[]);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_str:Q WHERE bc = ''0123456789''::bpchar;'
\i :run_query

DROP TABLE t_str, t_str_dom;
\unset P1
\unset P2
\unset P3
\unset R1
\unset R2
\unset R3

---
--- test a query that has multiple recheck types.
---

CREATE TABLE test_multiple_rechecks (a int, b int, c int);
CREATE INDEX ON test_multiple_rechecks (a ASC, b ASC, c ASC);
INSERT INTO test_multiple_rechecks SELECT i, j, k FROM generate_series(1, 10) i, generate_series(1, 10) j, generate_series(1, 10) k;
SET yb_test_skip_binding_scan_keys = true;
:explain_analyze /*+ IndexScan(t) */ SELECT * FROM test_multiple_rechecks t WHERE ROW(a, b) < ROW(4, 4) AND c IN (1, 2, 3, 4, 5, 6) AND c < 4;
RESET yb_test_skip_binding_scan_keys;

DROP TABLE test_multiple_rechecks;

--- - ---
--- 3 --- Cross type conditions when folding
--- - ---

CREATE TABLE t_i2(k smallint, v int, PRIMARY KEY(k ASC));
CREATE TABLE t_i4(k int, v int, PRIMARY KEY(k ASC));
CREATE TABLE t_i8(k bigint, v int, PRIMARY KEY(k ASC));
CREATE TABLE t_f4(k real, v int, PRIMARY KEY(k ASC));
CREATE TABLE t_f8(k double precision, v int, PRIMARY KEY(k ASC));
CREATE TABLE t_num(k numeric, v int, PRIMARY KEY(k ASC));
CREATE TABLE t_txt(k text, v int, PRIMARY KEY(k ASC));
INSERT INTO t_i2  SELECT i, i FROM generate_series(1, 20) i;
INSERT INTO t_i4  SELECT i, i FROM generate_series(1, 20) i;
INSERT INTO t_i8  SELECT i, i FROM generate_series(1, 20) i;
INSERT INTO t_f4  SELECT i, i FROM generate_series(1, 20) i;
INSERT INTO t_f8  SELECT i, i FROM generate_series(1, 20) i;
INSERT INTO t_num SELECT i, i FROM generate_series(1, 20) i;
INSERT INTO t_txt SELECT lpad(i::text, 2, '0'), i FROM generate_series(1, 20) i;
CREATE TABLE t_i2_dom(k dom_i2, v int, PRIMARY KEY(k ASC));
CREATE TABLE t_i4_dom(k dom_i4, v int, PRIMARY KEY(k ASC));
CREATE TABLE t_i8_dom(k dom_i8, v int, PRIMARY KEY(k ASC));
CREATE TABLE t_f4_dom(k dom_f4, v int, PRIMARY KEY(k ASC));
CREATE TABLE t_f8_dom(k dom_f8, v int, PRIMARY KEY(k ASC));
CREATE TABLE t_num_dom(k dom_num, v int, PRIMARY KEY(k ASC));
CREATE TABLE t_txt_dom(k dom_txt, v int, PRIMARY KEY(k ASC));
INSERT INTO t_i2_dom  SELECT * FROM t_i2;
INSERT INTO t_i4_dom  SELECT * FROM t_i4;
INSERT INTO t_i8_dom  SELECT * FROM t_i8;
INSERT INTO t_f4_dom  SELECT * FROM t_f4;
INSERT INTO t_f8_dom  SELECT * FROM t_f8;
INSERT INTO t_num_dom SELECT * FROM t_num;
INSERT INTO t_txt_dom SELECT * FROM t_txt;

--- Test SAOP + SAOP different types
\set query ':explain_analyze SELECT * FROM t_i2:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k = ANY(ARRAY[5,6,7,8,9,10,11,12,13,14]::bigint[]);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_i2:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k = ANY(ARRAY[5,6,7,8,9,10,11,12,13,14]::smallint[]);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_i4:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k = ANY(ARRAY[5,6,7,8,9,10,11,12,13,14]::bigint[]);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_i4:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k = ANY(ARRAY[5,6,7,8,9,10,11,12,13,14]::smallint[]);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_i8:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k = ANY(ARRAY[5,6,7,8,9,10,11,12,13,14]::bigint[]);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_f4:Q WHERE k IN (1,2,3,4,5) AND k = ANY(ARRAY[3,4,5,6,7]::real[]);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_f8:Q WHERE k IN (1,2,3,4,5) AND k = ANY(ARRAY[3,4,5,6,7]::real[]);'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_num:Q WHERE k IN (1,2,3,4,5) AND k = ANY(ARRAY[3,4,5,6,7]::int[]);'
\i :run_query

-- Test Inequality + SAOP different types
\set query ':explain_analyze SELECT * FROM t_i2:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_i4:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_i8:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_f4:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_f8:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_num:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_txt:Q WHERE k IN (''05'',''06'',''07'',''08'',''09'',''10'',''11'') AND k >= ''08'';'
\i :run_query

\set query ':explain_analyze SELECT * FROM t_i2:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7::bigint;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_i2:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7.0::real;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_i4:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7::bigint;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_f4:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7.0::double precision;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_f4:Q WHERE k = ANY(ARRAY[1,2,3,4,5,6,7,8,9,10]::real[]) AND k >= 7.0::double precision;'
\i :run_query
\set query ':explain_analyze SELECT * FROM t_f8:Q WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7.0::real;'
\i :run_query

DROP TABLE t_i2, t_i4, t_i8, t_f4, t_f8, t_num, t_txt;
DROP TABLE t_i2_dom, t_i4_dom, t_i8_dom, t_f4_dom, t_f8_dom, t_num_dom, t_txt_dom;
DROP DOMAIN dom_i2, dom_i4, dom_i8, dom_f4, dom_f8, dom_num, dom_name, dom_txt, dom_vc, dom_bc;
\unset Q1
\unset Q2

--- - ---
--- 5 --- Non-equality SAOP (#35030)
--- - ---

CREATE TABLE t_nonequality_saop(g int, k int, PRIMARY KEY(g ASC, k ASC));
INSERT INTO t_nonequality_saop SELECT g, k FROM generate_series(0, 1) g, generate_series(0, 9) k;

-- Test non-equality SAOP with no other condition on its column
:explain_analyze SELECT * FROM t_nonequality_saop WHERE g = 0 AND k > ANY ('{2,5}');
:explain_analyze SELECT * FROM t_nonequality_saop WHERE g = 0 AND k > ANY ('{NULL,5}');
:explain_analyze SELECT * FROM t_nonequality_saop WHERE g = 0 AND k > ANY ('{}');

-- Test Inequality + non-equality SAOP
:explain_analyze SELECT * FROM t_nonequality_saop WHERE g = 0 AND k >= 0 AND k > ANY ('{2,5}');
:explain_analyze SELECT * FROM t_nonequality_saop WHERE g = 0 AND k <= 9 AND k < ANY ('{2,5}');
:explain_analyze SELECT count(*) FROM t_nonequality_saop WHERE g = 0 AND k >= 0 AND k > ANY ('{2,5}');
SET yb_enable_bitmapscan = true;
:explain_analyze /*+ BitmapScan(t_nonequality_saop) */ SELECT * FROM t_nonequality_saop WHERE g = 0 AND k >= 0 AND k > ANY ('{2,5}');
RESET yb_enable_bitmapscan;

-- Test Equality + non-equality SAOP
:explain_analyze SELECT * FROM t_nonequality_saop WHERE g = 0 AND k = 5 AND k > ANY ('{2,7}');

-- Test SAOP + non-equality SAOP
:explain_analyze SELECT * FROM t_nonequality_saop WHERE g = 0 AND k IN (1, 4, 8) AND k > ANY ('{2,5}');

-- Test Inequality + non-equality SAOP different types
SET plan_cache_mode = force_generic_plan;
PREPARE nonequality_saop_count(bigint[]) AS SELECT count(*) FROM t_nonequality_saop WHERE g = 0 AND k >= 0 AND k > ANY ($1);
:explain_analyze EXECUTE nonequality_saop_count('{5,3000000000}');
EXECUTE nonequality_saop_count('{5,3000000000}');
RESET plan_cache_mode;
DEALLOCATE nonequality_saop_count;

SET yb_enable_advanced_index_cond_fold = off;
:explain_analyze SELECT * FROM t_nonequality_saop WHERE g = 0 AND k >= 0 AND k > ANY ('{2,5}');
:explain_analyze SELECT * FROM t_nonequality_saop WHERE g = 0 AND k <= 9 AND k < ANY ('{2,5}');
RESET yb_enable_advanced_index_cond_fold;

CREATE TABLE t_nonequality_saop_hash(h int, r int, PRIMARY KEY(h HASH, r ASC));
INSERT INTO t_nonequality_saop_hash SELECT i % 10, i FROM generate_series(1, 100) i;
CREATE TABLE t_nonequality_saop_hash_f4(h real, r int, PRIMARY KEY(h HASH, r ASC));
INSERT INTO t_nonequality_saop_hash_f4 VALUES (0.5, 1), (1.5, 2), (2.5, 3);

-- Test non-equality SAOP on a hash column
:explain_analyze SELECT count(*) FROM t_nonequality_saop_hash WHERE h > ANY ('{8,9}');

-- Test Equality + non-equality SAOP on a hash column
:explain_analyze SELECT * FROM t_nonequality_saop_hash WHERE h = 6 AND h > ANY ('{5,2}');
:explain_analyze SELECT * FROM t_nonequality_saop_hash WHERE h = 6 AND h < ANY ('{7,9}');

-- Test Equality + non-equality SAOP different types on a hash column (#37237)
:explain_analyze SELECT * FROM t_nonequality_saop_hash_f4 WHERE h = 1.5::float8 AND h > ANY ('{1.0}'::real[]);
SET yb_enable_advanced_index_cond_fold = off;
:explain_analyze SELECT * FROM t_nonequality_saop_hash_f4 WHERE h = 1.5::float8 AND h > ANY ('{1.0}'::real[]);
RESET yb_enable_advanced_index_cond_fold;

DROP TABLE t_nonequality_saop, t_nonequality_saop_hash, t_nonequality_saop_hash_f4;
