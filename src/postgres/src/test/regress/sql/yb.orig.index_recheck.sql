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
--- 6. ORs of inequalities on one column, which are filters rather than index
---    conditions.
--- 7. Non-equality SAOP conditions that reach the scan as index conditions,
---    which yb_unsupported_index_cond_action makes an error or leaves to the
---    recheck.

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

-- these are each within range, so no recheck is required
:explain_analyze SELECT * FROM t_int WHERE i2 = 1;
:explain_analyze SELECT * FROM t_int WHERE i2 > 1;
:explain_analyze SELECT * FROM t_int WHERE i2 < 1;
:explain_analyze SELECT * FROM t_int WHERE i4 = 1;
:explain_analyze SELECT * FROM t_int WHERE i4 > 1;
:explain_analyze SELECT * FROM t_int WHERE i4 < 1;
:explain_analyze SELECT * FROM t_int WHERE i8 = 1;
:explain_analyze SELECT * FROM t_int WHERE i8 > 1;
:explain_analyze SELECT * FROM t_int WHERE i8 < 1;
:explain_analyze SELECT * FROM t_int WHERE s = 1;

-- these equalities are out of range, so no row can match and nothing is read
:explain_analyze SELECT * FROM t_int WHERE i2 = 32768;
:explain_analyze SELECT * FROM t_int WHERE i2 = -32769;
:explain_analyze SELECT * FROM t_int WHERE i4 = 2147483648;
:explain_analyze SELECT * FROM t_int WHERE s = 2147483648;
-- i8 <op> numeric casts the column, so the conditions are filters on a
-- sequential scan
:explain_analyze SELECT * FROM t_int WHERE i8 = 9223372036854775809;

-- these inequalities are out of range, so their key is not bound and recheck is
-- required
:explain_analyze SELECT * FROM t_int WHERE i2 < 32768;
:explain_analyze SELECT * FROM t_int WHERE i2 > 32768;
:explain_analyze SELECT * FROM t_int WHERE i4 > 2147483648;
:explain_analyze SELECT * FROM t_int WHERE i4 < 2147483648;
-- i8 <op> numeric casts the column, so the conditions are filters on a
-- sequential scan
:explain_analyze SELECT * FROM t_int WHERE i8 > 9223372036854775809;
:explain_analyze SELECT * FROM t_int WHERE i8 < 9223372036854775809;

-- the out-of-range element is dropped from the IN list, so no recheck is
-- required
:explain_analyze SELECT * FROM t_int WHERE i2 IN (1, 2, 32767, 32768);
:explain_analyze SELECT * FROM t_int WHERE i4 IN (1, 2, 2147483647, 2147483648);
:explain_analyze SELECT * FROM t_int WHERE s IN (1, 2, 2147483647, 2147483648);
-- i8 <op> numeric casts the column, so the conditions are filters on a
-- sequential scan
:explain_analyze SELECT * FROM t_int WHERE i8 IN (1, 2, 9223372036854775807, 9223372036854775808);

-- in-range and out-of-range equality as a parameter of a generic plan
SET plan_cache_mode = force_generic_plan;
PREPARE t_int_i2_eq(int4) AS SELECT * FROM t_int WHERE i2 = $1;
:explain_analyze EXECUTE t_int_i2_eq(1);
:explain_analyze EXECUTE t_int_i2_eq(32768);
DEALLOCATE t_int_i2_eq;
RESET plan_cache_mode;

-- aggregate pushdown, which a constant out-of-range equality allows since the
-- scan reads nothing
:explain_analyze SELECT count(*) FROM t_int WHERE i4 = 2147483648;
SELECT count(*) FROM t_int WHERE i4 = 2147483648;
:explain_analyze /*+ IndexScan(t_int t_int_i4) */ SELECT count(*) FROM t_int WHERE i4 = 2147483648;
/*+ IndexScan(t_int t_int_i4) */ SELECT count(*) FROM t_int WHERE i4 = 2147483648;
:explain_analyze SELECT count(*) FROM t_int WHERE s = 2147483648;
SELECT count(*) FROM t_int WHERE s = 2147483648;

-- aggregate pushdown with a subquery value, which is not yet known when the
-- executor decides whether to push the aggregate down
:explain_analyze SELECT count(*) FROM t_int WHERE i4 = (SELECT 2147483648::int8);
SELECT count(*) FROM t_int WHERE i4 = (SELECT 2147483648::int8);
:explain_analyze /*+ IndexScan(t_int t_int_i4) */ SELECT count(*) FROM t_int WHERE i4 = (SELECT 2147483648::int8);
/*+ IndexScan(t_int t_int_i4) */ SELECT count(*) FROM t_int WHERE i4 = (SELECT 2147483648::int8);
:explain_analyze SELECT count(*) FROM t_int WHERE s = (SELECT 2147483648::int8);
SELECT count(*) FROM t_int WHERE s = (SELECT 2147483648::int8);

DROP TABLE t_int;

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


:explain_analyze SELECT * FROM t_float WHERE f4 = 1.23456789;
:explain_analyze SELECT * FROM t_float WHERE f4 < 1.23456789;
:explain_analyze SELECT * FROM t_float WHERE f4 > 1.23456789;

:explain_analyze SELECT * FROM t_float WHERE f4 = 1.2345678901234567;
:explain_analyze SELECT * FROM t_float WHERE f4 < 1.2345678901234567;
:explain_analyze SELECT * FROM t_float WHERE f4 > 1.2345678901234566;

:explain_analyze SELECT * FROM t_float WHERE f8 = 1.2345678901234567;
:explain_analyze SELECT * FROM t_float WHERE f8 < 1.2345678901234567;
:explain_analyze SELECT * FROM t_float WHERE f8 > 1.2345678901234566;

DROP TABLE t_float;

-- TODO: add tests for casting between dates and timestamp

----- text comparisons ---- (#24384)
CREATE TABLE t_name(v name);
CREATE TABLE t_text(v text);
CREATE INDEX t_name_range ON t_name(v ASC);
CREATE INDEX t_text_range ON t_text(v ASC);

INSERT INTO t_name VALUES ('aa'), ('ab'), ('ac'), ('ad'), ('ba'), ('bb'), ('bc'), ('bd');
INSERT INTO t_text VALUES ('aa'), ('ab'), ('ac'), ('ad'), ('ba'), ('bb'), ('bc'), ('bd');

:explain_analyze SELECT * FROM t_name WHERE v >= 'b'::name;
:explain_analyze SELECT * FROM t_name WHERE v >= 'b'::text;
:explain_analyze SELECT * FROM t_name WHERE v LIKE 'a%';

:explain_analyze SELECT * FROM t_text WHERE v >= 'b'::name;
:explain_analyze SELECT * FROM t_text WHERE v >= 'b'::text;
:explain_analyze SELECT * FROM t_text WHERE v LIKE 'a%';

DROP TABLE t_name, t_text;

----- domain comparisons ---- (#26726)
CREATE DOMAIN positive_int AS INT CHECK (VALUE > 0);
CREATE DOMAIN non_empty_text AS TEXT CHECK (VALUE <> '');

CREATE TABLE t_domain_int(placeholder int, i positive_int, s serial PRIMARY KEY);
CREATE TABLE t_domain_text(placeholder int, t non_empty_text, s serial PRIMARY KEY);

CREATE INDEX ON t_domain_int(i ASC);
CREATE INDEX ON t_domain_text(t ASC);

INSERT INTO t_domain_int SELECT i, i FROM generate_series(1, 10) i;
INSERT INTO t_domain_text SELECT i, i::text FROM generate_series(1, 10) i;

:explain_analyze SELECT * FROM t_domain_int WHERE i = 1;
:explain_analyze SELECT * FROM t_domain_text WHERE t = '1';

DROP TABLE t_domain_int, t_domain_text;
DROP DOMAIN positive_int, non_empty_text;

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

--- Test SAOP + SAOP different types
:explain_analyze SELECT * FROM t_i2 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k = ANY(ARRAY[5,6,7,8,9,10,11,12,13,14]::bigint[]);
:explain_analyze SELECT * FROM t_i2 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k = ANY(ARRAY[5,6,7,8,9,10,11,12,13,14]::smallint[]);
:explain_analyze SELECT * FROM t_i4 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k = ANY(ARRAY[5,6,7,8,9,10,11,12,13,14]::bigint[]);
:explain_analyze SELECT * FROM t_i4 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k = ANY(ARRAY[5,6,7,8,9,10,11,12,13,14]::smallint[]);
:explain_analyze SELECT * FROM t_i8 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k = ANY(ARRAY[5,6,7,8,9,10,11,12,13,14]::bigint[]);
:explain_analyze SELECT * FROM t_f4 WHERE k IN (1,2,3,4,5) AND k = ANY(ARRAY[3,4,5,6,7]::real[]);
:explain_analyze SELECT * FROM t_f8 WHERE k IN (1,2,3,4,5) AND k = ANY(ARRAY[3,4,5,6,7]::real[]);
:explain_analyze SELECT * FROM t_num WHERE k IN (1,2,3,4,5) AND k = ANY(ARRAY[3,4,5,6,7]::int[]);

-- Test Inequality + SAOP different types
:explain_analyze SELECT * FROM t_i2 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7;
:explain_analyze SELECT * FROM t_i4 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7;
:explain_analyze SELECT * FROM t_i8 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7;
:explain_analyze SELECT * FROM t_f4 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7;
:explain_analyze SELECT * FROM t_f8 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7;
:explain_analyze SELECT * FROM t_num WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7;
:explain_analyze SELECT * FROM t_txt WHERE k IN ('05','06','07','08','09','10','11') AND k >= '08';

:explain_analyze SELECT * FROM t_i2 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7::bigint;
:explain_analyze SELECT * FROM t_i2 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7.0::real;
:explain_analyze SELECT * FROM t_i4 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7::bigint;
:explain_analyze SELECT * FROM t_f4 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7.0::double precision;
:explain_analyze SELECT * FROM t_f4 WHERE k = ANY(ARRAY[1,2,3,4,5,6,7,8,9,10]::real[]) AND k >= 7.0::double precision;
:explain_analyze SELECT * FROM t_f8 WHERE k IN (1,2,3,4,5,6,7,8,9,10) AND k >= 7.0::real;

DROP TABLE t_i2, t_i4, t_i8, t_f4, t_f8, t_num, t_txt;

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

--- - ---
--- 6 --- OR of inequalities on one column (#40725)
--- - ---

CREATE TABLE t_nonequality_or(g int, k int, PRIMARY KEY(g ASC, k ASC));
INSERT INTO t_nonequality_or SELECT g, k FROM generate_series(0, 1) g, generate_series(0, 9) k;

-- Test OR of inequalities with no other condition on its column
:explain_analyze SELECT * FROM t_nonequality_or WHERE g = 0 AND (k > 2 OR k > 5);

-- Test Inequality + OR of inequalities
:explain_analyze SELECT * FROM t_nonequality_or WHERE g = 0 AND k >= 0 AND (k > 2 OR k > 5);
:explain_analyze SELECT * FROM t_nonequality_or WHERE g = 0 AND k <= 9 AND (k < 2 OR k < 5);
SET yb_enable_bitmapscan = true;
:explain_analyze /*+ BitmapScan(t_nonequality_or) */ SELECT * FROM t_nonequality_or WHERE g = 0 AND k >= 0 AND (k > 2 OR k > 5);
RESET yb_enable_bitmapscan;

-- Test Equality + OR of inequalities
:explain_analyze SELECT * FROM t_nonequality_or WHERE g = 0 AND k = 5 AND (k > 2 OR k > 7);

-- Test SAOP + OR of inequalities
:explain_analyze SELECT * FROM t_nonequality_or WHERE g = 0 AND k IN (1, 4, 8) AND (k > 2 OR k > 5);

SET yb_enable_advanced_index_cond_fold = off;
:explain_analyze SELECT * FROM t_nonequality_or WHERE g = 0 AND k >= 0 AND (k > 2 OR k > 5);
:explain_analyze SELECT * FROM t_nonequality_or WHERE g = 0 AND k <= 9 AND (k < 2 OR k < 5);
RESET yb_enable_advanced_index_cond_fold;

CREATE TABLE t_nonequality_or_hash(h int, r int, PRIMARY KEY(h HASH, r ASC));
INSERT INTO t_nonequality_or_hash SELECT i % 10, i FROM generate_series(1, 100) i;
CREATE TABLE t_nonequality_or_hash_f4(h real, r int, PRIMARY KEY(h HASH, r ASC));
INSERT INTO t_nonequality_or_hash_f4 VALUES (0.5, 1), (1.5, 2), (2.5, 3);

-- Test OR of inequalities on a hash column
:explain_analyze SELECT count(*) FROM t_nonequality_or_hash WHERE h > 8 OR h > 9;

-- Test Equality + OR of inequalities on a hash column
:explain_analyze SELECT * FROM t_nonequality_or_hash WHERE h = 6 AND (h > 5 OR h > 2);
:explain_analyze SELECT * FROM t_nonequality_or_hash WHERE h = 6 AND (h < 7 OR h < 9);

-- Test Equality + OR of inequalities different types on a hash column
:explain_analyze SELECT * FROM t_nonequality_or_hash_f4 WHERE h = 1.5::float8 AND (h > 1.0::real OR h > 0.5::real);

DROP TABLE t_nonequality_or, t_nonequality_or_hash, t_nonequality_or_hash_f4;

--- - ---
--- 7 --- Non-equality SAOP as an index condition (#40725)
--- - ---

CREATE TABLE t_unsupported_cond(g int, k int, PRIMARY KEY(g ASC, k ASC));
CREATE INDEX t_unsupported_cond_k_idx ON t_unsupported_cond(k ASC);
INSERT INTO t_unsupported_cond SELECT g, k FROM generate_series(0, 1) g, generate_series(0, 9) k;
SET yb_test_plan_unsupported_index_cond = on;

-- Test non-equality SAOP under yb_unsupported_index_cond_action = error
EXPLAIN (COSTS OFF) SELECT count(*) FROM t_unsupported_cond WHERE g = 0 AND k >= 0 AND k > ANY ('{2,5}');
SELECT count(*) FROM t_unsupported_cond WHERE g = 0 AND k >= 0 AND k > ANY ('{2,5}');
SELECT * FROM t_unsupported_cond WHERE g = 0 AND k > ANY ('{2,5}');

-- Test OR of inequalities under yb_unsupported_index_cond_action = error
SELECT * FROM t_unsupported_cond WHERE g = 0 AND k >= 0 AND (k > 2 OR k > 5);

SET yb_unsupported_index_cond_action = recheck;

-- Test Inequality + non-equality SAOP
:explain_analyze SELECT * FROM t_unsupported_cond WHERE g = 0 AND k >= 0 AND k > ANY ('{2,5}');
:explain_analyze SELECT * FROM t_unsupported_cond WHERE g = 0 AND k <= 9 AND k < ANY ('{2,5}');
:explain_analyze SELECT count(*) FROM t_unsupported_cond WHERE g = 0 AND k >= 0 AND k > ANY ('{2,5}');
:explain_analyze /*+ IndexOnlyScan(t_unsupported_cond t_unsupported_cond_k_idx) */ SELECT k FROM t_unsupported_cond WHERE k >= 0 AND k > ANY ('{2,5}');
SET yb_enable_bitmapscan = true;
:explain_analyze /*+ BitmapScan(t_unsupported_cond) */ SELECT * FROM t_unsupported_cond WHERE g = 0 AND k >= 0 AND k > ANY ('{2,5}');
RESET yb_enable_bitmapscan;

-- Test Inequality + OR of inequalities
:explain_analyze SELECT * FROM t_unsupported_cond WHERE g = 0 AND k >= 0 AND (k > 2 OR k > 5);

-- Test Equality + non-equality SAOP
:explain_analyze SELECT * FROM t_unsupported_cond WHERE g = 0 AND k = 5 AND k > ANY ('{2,7}');

-- Test SAOP + non-equality SAOP
:explain_analyze SELECT * FROM t_unsupported_cond WHERE g = 0 AND k IN (1, 4, 8) AND k > ANY ('{2,5}');

SET yb_enable_advanced_index_cond_fold = off;
:explain_analyze SELECT * FROM t_unsupported_cond WHERE g = 0 AND k >= 0 AND k > ANY ('{2,5}');
:explain_analyze SELECT * FROM t_unsupported_cond WHERE g = 0 AND k <= 9 AND k < ANY ('{2,5}');
RESET yb_enable_advanced_index_cond_fold;

-- Test Inequality + non-equality SAOP in a subquery run for each outer row, with LOG messages shown
SET client_min_messages = log;
:explain_analyze SELECT (SELECT count(*) FROM t_unsupported_cond t WHERE t.g = o.g AND t.k >= 0 AND t.k > ANY ('{2,5}')) FROM generate_series(0, 2) o(g);
RESET client_min_messages;

CREATE TABLE t_unsupported_cond_hash(h int, r int, PRIMARY KEY(h HASH, r ASC));
INSERT INTO t_unsupported_cond_hash SELECT i % 10, i FROM generate_series(1, 100) i;
CREATE TABLE t_unsupported_cond_hash_f4(h real, r int, PRIMARY KEY(h HASH, r ASC));
INSERT INTO t_unsupported_cond_hash_f4 VALUES (0.5, 1), (1.5, 2), (2.5, 3);

-- Test Equality + non-equality SAOP on a hash column
:explain_analyze SELECT * FROM t_unsupported_cond_hash WHERE h = 6 AND h > ANY ('{5,2}');

-- Test Equality + non-equality SAOP different types on a hash column
:explain_analyze SELECT * FROM t_unsupported_cond_hash_f4 WHERE h = 1.5::float8 AND h > ANY ('{1.0,0.5}'::real[]);

RESET yb_unsupported_index_cond_action;
RESET yb_test_plan_unsupported_index_cond;
DROP TABLE t_unsupported_cond, t_unsupported_cond_hash, t_unsupported_cond_hash_f4;
