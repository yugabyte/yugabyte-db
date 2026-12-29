-- Testing IN queries on hash keys
set yb_enable_hash_batch_in = false;
set yb_push_hash_column_lists_to_docdb = false;
CREATE TABLE test_method (h1 int, a int, b int, c int, d int, e int, PRIMARY KEY (h1 HASH));
INSERT INTO test_method VALUES (1, 1, 1, 1, 1, 11), (2, 1, 1, 2, 2, 12), (19, 1, 2, 1, 3, 13), (3, 1, 2, 2, 4, 14), (4, 2, 1, 1, 5, 15), (5, 2, 1, 2, 6, 16), (6, 2, 2, 1, 7, 17), (7, 2, 2, 2, 8, 18), (8, 2, 999, 2, 8, 18), (9, 0, 1, 1, 9, 19), (10, 1, 1, 2, 10, 20), (11, 3, 1, 1, 1, 11), (12, 3, 1, 2, 2, 12), (13, 3, 2, 1, 3, 13), (14, 3, 2, 2, 4, 14), (15, 4, 1, 1, 1, 11), (16, 4, 1, 2, 2, 12), (17, 4, 2, 1, 3, 13), (18, 4, 2, 2, 4, 14);
SELECT * FROM test_method where h1 = 1;
SELECT * FROM test_method where h1 = 1 AND a = 1;
SELECT * FROM test_method where h1 = 1 AND b = 2;
SELECT * FROM test_method where h1 = 2 AND a = 1 AND b = 1;
SELECT * FROM test_method where h1 = 1 AND a IN (1, 2, 3, 4);
SELECT * FROM test_method where h1 = 1 AND a IN (1, 2, 3, 4) AND b IN (1, 2, 3, 4);

EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4);
SELECT yb_hash_code(h1), * FROM test_method where h1 IN (1, 2, 3, 4);

EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND a = 1;
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND a = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND yb_hash_code(h1) < 8192;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND a = 1 AND yb_hash_code(h1) < 8192;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND yb_hash_code(h1) < 4624;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND yb_hash_code(h1) <= 4624;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND yb_hash_code(h1) > 64672;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND yb_hash_code(h1) >= 64672;

set yb_enable_hash_batch_in = true;
set yb_push_hash_column_lists_to_docdb = true;
SELECT * FROM test_method where h1 = 1;
SELECT * FROM test_method where h1 = 1 AND a = 1;
SELECT * FROM test_method where h1 = 1 AND b = 2;
SELECT * FROM test_method where h1 = 2 AND a = 1 AND b = 1;
SELECT * FROM test_method where h1 = 1 AND a IN (1, 2, 3, 4);
SELECT * FROM test_method where h1 = 1 AND a IN (1, 2, 3, 4) AND b IN (1, 2, 3, 4);
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4);
SELECT yb_hash_code(h1), * FROM test_method where h1 IN (1, 2, 3, 4);

EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND a = 1;
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND a = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND yb_hash_code(h1) < 8192;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND a = 1 AND yb_hash_code(h1) < 8192;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND yb_hash_code(h1) < 4624;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND yb_hash_code(h1) <= 4624;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND yb_hash_code(h1) > 64672;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND yb_hash_code(h1) >= 64672;
DROP TABLE test_method;

-- Testing IN queries on range keys
set yb_enable_hash_batch_in = false;
CREATE TABLE test_method (r1 int, a int, b int, c int, d int, e int, PRIMARY KEY (r1 ASC));
INSERT INTO test_method VALUES (1, 1, 1, 1, 1, 11), (2, 1, 1, 2, 2, 12), (19, 1, 2, 1, 3, 13), (3, 1, 2, 2, 4, 14), (4, 2, 1, 1, 5, 15), (5, 2, 1, 2, 6, 16), (6, 2, 2, 1, 7, 17), (7, 2, 2, 2, 8, 18), (8, 2, 999, 2, 8, 18), (9, 0, 1, 1, 9, 19), (10, 1, 1, 2, 10, 20), (11, 3, 1, 1, 1, 11), (12, 3, 1, 2, 2, 12), (13, 3, 2, 1, 3, 13), (14, 3, 2, 2, 4, 14), (15, 4, 1, 1, 1, 11), (16, 4, 1, 2, 2, 12), (17, 4, 2, 1, 3, 13), (18, 4, 2, 2, 4, 14);
SELECT * FROM test_method where r1 = 1;
SELECT * FROM test_method where r1 = 1 AND a = 1;
SELECT * FROM test_method where r1 = 1 AND b = 2;
SELECT * FROM test_method where r1 = 2 AND a = 1 AND b = 1;
SELECT * FROM test_method where r1 = 1 AND a IN (1, 2, 3, 4);
SELECT * FROM test_method where r1 = 1 AND a IN (1, 2, 3, 4) AND b IN (1, 2, 3, 4);
SELECT * FROM test_method where r1 IN (1, 2, 3, 4);
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND a = 1;
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND b = 2;
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND a = 1 AND b = 1;
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND a IN (1, 2, 3, 4);
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND a IN (1, 2, 3, 4) AND b IN (1, 2, 3, 4);
set yb_enable_hash_batch_in = true;
SELECT * FROM test_method where r1 = 1;
SELECT * FROM test_method where r1 = 1 AND a = 1;
SELECT * FROM test_method where r1 = 1 AND b = 2;
SELECT * FROM test_method where r1 = 2 AND a = 1 AND b = 1;
SELECT * FROM test_method where r1 = 1 AND a IN (1, 2, 3, 4);
SELECT * FROM test_method where r1 = 1 AND a IN (1, 2, 3, 4) AND b IN (1, 2, 3, 4);
SELECT * FROM test_method where r1 IN (1, 2, 3, 4);
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND a = 1;
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND b = 2;
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND a = 1 AND b = 1;
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND a IN (1, 2, 3, 4);
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND a IN (1, 2, 3, 4) AND b IN (1, 2, 3, 4);
DROP TABLE test_method;

-- Testing IN queries on multi column hash keys
CREATE TABLE test_method (h1 int, h2 int, a int, b int, v1 int, v2 int, PRIMARY KEY ((h1, h2) HASH));
INSERT INTO test_method VALUES (1, 1, 1, 1, 1, 11), (2, 1, 1, 2, 2, 12), (19, 1, 2, 1, 3, 13), (3, 1, 2, 2, 4, 14), (4, 2, 1, 1, 5, 15), (5, 2, 1, 2, 6, 16), (6, 2, 2, 1, 7, 17), (7, 2, 2, 2, 8, 18), (8, 2, 999, 2, 8, 18);
INSERT INTO test_method VALUES (9, 0, 1, 1, 9, 19), (10, 1, 1, 2, 10, 20), (11, 3, 1, 1, 1, 11), (12, 3, 1, 2, 2, 12),   (13, 3, 2, 1, 3, 13), (14, 3, 2, 2, 4, 14), (15, 4, 1, 1, 1, 11), (16, 4, 1, 2, 2, 12), (17, 4, 2, 1, 3, 13), (18, 4, 2, 2, 4, 14);
set yb_enable_hash_batch_in = false;
set yb_push_hash_column_lists_to_docdb = false;
SELECT * FROM test_method where h1 = 1 ;
SELECT * FROM test_method where h1 = 1 AND h2 = 2;
SELECT * FROM test_method where h1 = 1 AND h2 = 2 AND a = 1;
SELECT * FROM test_method where h1 = 1 AND h2 = 2 AND a = 1 AND b = 2;
SELECT * FROM test_method where h1 = 1 AND h2 = 1 AND a IN (1, 2, 3, 4) AND b IN (1, 2, 3, 4);
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2);
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2);
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND yb_hash_code(h1, h2) < 8192;

set yb_enable_hash_batch_in = true;
set yb_push_hash_column_lists_to_docdb = true;
SELECT * FROM test_method where h1 = 1 ;
SELECT * FROM test_method where h1 = 1 AND h2 = 2;
SELECT * FROM test_method where h1 = 1 AND h2 = 2 AND a = 1;
SELECT * FROM test_method where h1 = 1 AND h2 = 2 AND a = 1 AND b = 2;
SELECT * FROM test_method where h1 = 1 AND h2 = 1 AND a IN (1, 2, 3, 4) AND b IN (1, 2, 3, 4);
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2);
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2);
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND yb_hash_code(h1, h2) < 8192;

-- Equality on one hash column is a one-element list on the compact path.
-- Both settings must return the same rows.
set yb_push_hash_column_lists_to_docdb = false;
SELECT * FROM test_method where h1 = 1 AND h2 IN (1, 2);
set yb_push_hash_column_lists_to_docdb = true;
SELECT * FROM test_method where h1 = 1 AND h2 IN (1, 2);

-- Tuple bind stays on the permutation path. Both settings return the same rows.
-- (2, 2) is not a stored row; (2, 1) is, and must not be returned.
set yb_push_hash_column_lists_to_docdb = false;
SELECT * FROM test_method where ROW(h1, h2) IN (ROW(1, 1), ROW(4, 2), ROW(2, 2)) ORDER BY h1, h2;
set yb_push_hash_column_lists_to_docdb = true;
SELECT * FROM test_method where ROW(h1, h2) IN (ROW(1, 1), ROW(4, 2), ROW(2, 2)) ORDER BY h1, h2;
DROP TABLE test_method;

-- Testing IN queries on multi column range keys
CREATE TABLE test_method (r1 int, r2 int, a int, b int, v1 int, v2 int, PRIMARY KEY (r1 ASC, r2 ASC));
INSERT INTO test_method VALUES (1, 1, 1, 1, 1, 11), (2, 1, 1, 2, 2, 12), (19, 1, 2, 1, 3, 13), (3, 1, 2, 2, 4, 14), (4, 2, 1, 1, 5, 15), (5, 2, 1, 2, 6, 16), (6, 2, 2, 1, 7, 17), (7, 2, 2, 2, 8, 18), (8, 2, 999, 2, 8, 18);
INSERT INTO test_method VALUES (9, 0, 1, 1, 9, 19), (10, 1, 1, 2, 10, 20), (11, 3, 1, 1, 1, 11), (12, 3, 1, 2, 2, 12),   (13, 3, 2, 1, 3, 13), (14, 3, 2, 2, 4, 14), (15, 4, 1, 1, 1, 11), (16, 4, 1, 2, 2, 12), (17, 4, 2, 1, 3, 13), (18, 4, 2, 2, 4, 14);
set yb_enable_hash_batch_in = false;
SELECT * FROM test_method where r1 = 1 ;
SELECT * FROM test_method where r1 = 1 AND r2 = 2;
SELECT * FROM test_method where r1 = 1 AND r2 = 2 AND a = 1;
SELECT * FROM test_method where r1 = 1 AND r2 = 2 AND a = 1 AND b = 2;
SELECT * FROM test_method where r1 = 1 AND r2 = 1 AND a IN (1, 2, 3, 4) AND b IN (1, 2, 3, 4);
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND r2 IN (1, 2);
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND r2 IN (1, 2) AND a = 1;
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND r2 IN (1, 2) AND a = 1 AND b = 2;
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND r2 IN (1, 2) AND a IN (1, 2, 3, 4) AND b IN (1, 2, 3, 4);
set yb_enable_hash_batch_in = true;
SELECT * FROM test_method where r1 = 1 ;
SELECT * FROM test_method where r1 = 1 AND r2 = 2;
SELECT * FROM test_method where r1 = 1 AND r2 = 2 AND a = 1;
SELECT * FROM test_method where r1 = 1 AND r2 = 2 AND a = 1 AND b = 2;
SELECT * FROM test_method where r1 = 1 AND r2 = 1 AND a IN (1, 2, 3, 4) AND b IN (1, 2, 3, 4);
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND r2 IN (1, 2);
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND r2 IN (1, 2) AND a = 1;
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND r2 IN (1, 2) AND a = 1 AND b = 2;
SELECT * FROM test_method where r1 IN (1, 2, 3, 4) AND r2 IN (1, 2) AND a IN (1, 2, 3, 4) AND b IN (1, 2, 3, 4);
DROP TABLE test_method;


-- Testing IN queries on multi column hash and range keys
CREATE TABLE test_method (h1 int, h2 int, r1 int, r2 int, v1 int, v2 int, PRIMARY KEY ((h1, h2) HASH, r1, r2));
INSERT INTO test_method VALUES (1, 1, 1, 1, 1, 11), (1, 1, 1, 2, 2, 12), (1, 1, 2, 1, 3, 13), (1, 1, 2, 2, 4, 14), (1, 2, 1, 1, 5, 15), (1, 2, 1, 2, 6, 16), (1, 2, 2, 1, 7, 17), (1, 2, 2, 2, 8, 18), (1, 2, 999, 2, 8, 18);
INSERT INTO test_method VALUES (2, 0, 1, 1, 9, 19), (2, 1, 1, 2, 10, 20), (1, 3, 1, 1, 1, 11), (1, 3, 1, 2, 2, 12), (1, 3, 2, 1, 3, 13), (1, 3, 2, 2, 4, 14), (1, 4, 1, 1, 1, 11), (1, 4, 1, 2, 2, 12), (1, 4, 2, 1, 3, 13), (1, 4, 2, 2, 4, 14);

set yb_enable_hash_batch_in = false;
set yb_push_hash_column_lists_to_docdb = false;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 = 1 ;
SELECT * FROM test_method where h1 = 1 ;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 = 1 AND h2 = 2;
SELECT * FROM test_method where h1 = 1 AND h2 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 = 1 AND h2 = 2 AND r1 = 1;
SELECT * FROM test_method where h1 = 1 AND h2 = 2 AND r1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 = 1 AND h2 = 2 AND r1 = 1 AND r2 = 2;
SELECT * FROM test_method where h1 = 1 AND h2 = 2 AND r1 = 1 AND r2 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 = 1 AND h2 = 1 AND r1 IN (1, 2, 3, 4) AND r2 IN (1, 2, 3, 4);
SELECT * FROM test_method where h1 = 1 AND h2 = 1 AND r1 IN (1, 2, 3, 4) AND r2 IN (1, 2, 3, 4);
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2);
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2);
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1;
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1 AND r2 = 2;
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1 AND r2 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 IN (1, 2, 3, 4) AND r2 IN (1, 2, 3, 4);
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 IN (1, 2, 3, 4) AND r2 IN (1, 2, 3, 4);
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND yb_hash_code(h1, h2) < 8192;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1 AND yb_hash_code(h1, h2) < 8192;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1 AND r2 = 2 AND yb_hash_code(h1, h2) < 8192;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 IN (1, 2, 3, 4) AND r2 IN (1, 2, 3, 4) AND yb_hash_code(h1, h2) < 8192;

set yb_enable_hash_batch_in = true;
set yb_push_hash_column_lists_to_docdb = true;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 = 1 ;
SELECT * FROM test_method where h1 = 1 ;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 = 1 AND h2 = 2;
SELECT * FROM test_method where h1 = 1 AND h2 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 = 1 AND h2 = 2 AND r1 = 1;
SELECT * FROM test_method where h1 = 1 AND h2 = 2 AND r1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 = 1 AND h2 = 2 AND r1 = 1 AND r2 = 2;
SELECT * FROM test_method where h1 = 1 AND h2 = 2 AND r1 = 1 AND r2 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 = 1 AND h2 = 1 AND r1 IN (1, 2, 3, 4) AND r2 IN (1, 2, 3, 4);
SELECT * FROM test_method where h1 = 1 AND h2 = 1 AND r1 IN (1, 2, 3, 4) AND r2 IN (1, 2, 3, 4);
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2);
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2);
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1;
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1 AND r2 = 2;
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1 AND r2 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 IN (1, 2, 3, 4) AND r2 IN (1, 2, 3, 4);
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 IN (1, 2, 3, 4) AND r2 IN (1, 2, 3, 4);
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND yb_hash_code(h1, h2) < 8192;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1 AND yb_hash_code(h1, h2) < 8192;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1 AND r2 = 2 AND yb_hash_code(h1, h2) < 8192;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 IN (1, 2, 3, 4) AND r2 IN (1, 2, 3, 4) AND yb_hash_code(h1, h2) < 8192;

-- yb_enable_hash_batch_in = false turns column_lists off too: one request per permutation.
-- A range equality must still filter every hash key.
set yb_enable_hash_batch_in = false;
set yb_push_hash_column_lists_to_docdb = true;
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1 ORDER BY h1, h2, r2;
SELECT * FROM test_method where h1 IN (1, 2, 3, 4) AND h2 IN (1, 2) AND r1 = 1 AND r2 = 2 ORDER BY h1, h2, r2;
set yb_enable_hash_batch_in = true;
DROP TABLE test_method;

CREATE TABLE test_method (h1 int, h2 int, h3 int, h4 int, v1 int, v2 int, PRIMARY KEY ((h1, h2, h3, h4) HASH));
INSERT INTO test_method VALUES (1, 1, 1, 1, 1, 11), (1, 1, 1, 2, 2, 12), (1, 1, 2, 1, 3, 13), (1, 1, 2, 2, 4, 14), (1, 2, 1, 1, 5, 15), (1, 2, 1, 2, 6, 16), (1, 2, 2, 1, 7, 17), (1, 2, 2, 2, 8, 18), (1, 2, 999, 2, 8, 18);
INSERT INTO test_method VALUES (2, 0, 1, 1, 9, 19), (2, 1, 1, 2, 10, 20), (1, 3, 1, 1, 1, 11), (1, 3, 1, 2, 2, 12), (1, 3, 2, 1, 3, 13), (1, 3, 2, 2, 4, 14), (1, 4, 1, 1, 1, 11), (1, 4, 1, 2, 2, 12), (1, 4, 2, 1, 3, 13), (1, 4, 2, 2, 4, 14);
-- Compact column_lists keep the full cartesian IN in one round-trip even at
-- low work_mem (the legacy permutation path flushed batches here).
SET work_mem = 2147483647;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method WHERE h1 IN (1,2,3,4,5,6,7,8,9,0) AND h2 IN (1,2,3,4,5,6,7,8,9,0) AND h3 IN (1,2,3,4,5,6,7,8,9,0) AND h4 IN (1,2,3,4,5,6,7,8,9,0);

SET work_mem = 64;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT * FROM test_method WHERE h1 IN (1,2,3,4,5,6,7,8,9,0) AND h2 IN (1,2,3,4,5,6,7,8,9,0) AND h3 IN (1,2,3,4,5,6,7,8,9,0) AND h4 IN (1,2,3,4,5,6,7,8,9,0);
DROP TABLE test_method;

CREATE TABLE sample (h int primary key);
INSERT INTO sample VALUES (24), (262095);
SELECT * FROM sample WHERE h = ANY('{{{24, 101}, {911, 262095}}}') ORDER BY h;
DROP TABLE sample;

CREATE TABLE in_with_single_asc_key (r INT, v INT, PRIMARY KEY(r ASC)) SPLIT AT VALUES((100));
INSERT INTO in_with_single_asc_key VALUES(1, 1), (3, 3), (2, 2), (101, 101), (102, 102), (103, 103);
SELECT * FROM in_with_single_asc_key WHERE r IN (1, 3, 2, 102, 103, 101) ORDER BY r ASC;
SELECT * FROM in_with_single_asc_key WHERE r IN (1, 3, 2, 102, 103, 101) ORDER BY r DESC;
DROP TABLE in_with_single_asc_key;

CREATE TABLE in_with_single_desc_key (r INT, v INT, PRIMARY KEY(r DESC)) SPLIT AT VALUES((100));
INSERT INTO in_with_single_desc_key VALUES(1, 1), (3, 3), (2, 2), (101, 101), (102, 102), (103, 103);
SELECT * FROM in_with_single_desc_key WHERE r IN (1, 3, 2, 102, 103, 101) ORDER BY r ASC;
SELECT * FROM in_with_single_desc_key WHERE r IN (1, 3, 2, 102, 103, 101) ORDER BY r DESC;
DROP TABLE in_with_single_desc_key;

CREATE TABLE in_with_compound_asc_key (r1 INT, r2 INT, v INT, PRIMARY KEY(r1 ASC, r2 ASC)) SPLIT AT VALUES((1, 100));
INSERT INTO in_with_compound_asc_key VALUES(1, 1, 1), (1, 3, 3), (1, 2, 2), (1, 101, 101), (1, 102, 102), (1, 103, 103);
SELECT * FROM in_with_compound_asc_key WHERE r1 = 1 AND r2 IN (1, 3, 2, 102, 103, 101) ORDER BY r1 DESC, r2 DESC;
SELECT * FROM in_with_compound_asc_key WHERE r1 = 1 AND r2 IN (1, 3, 2, 102, 103, 101) ORDER BY r1 DESC, r2 ASC;
SELECT * FROM in_with_compound_asc_key WHERE r1 = 1 AND r2 IN (1, 3, 2, 102, 103, 101) ORDER BY r1 ASC, r2 DESC;
SELECT * FROM in_with_compound_asc_key WHERE r1 = 1 AND r2 IN (1, 3, 2, 102, 103, 101) ORDER BY r1 ASC, r2 ASC;
DROP TABLE in_with_compound_asc_key;

CREATE TABLE in_with_compound_desc_key (r1 INT, r2 INT, v INT, PRIMARY KEY(r1 ASC, r2 DESC)) SPLIT AT VALUES((1, 100));
INSERT INTO in_with_compound_desc_key VALUES(1, 1, 1), (1, 3, 3), (1, 2, 2), (1, 101, 101), (1, 102, 102), (1, 103, 103);
SELECT * FROM in_with_compound_desc_key WHERE r1 = 1 AND r2 IN (1, 3, 2, 102, 103, 101) ORDER BY r1 DESC, r2 DESC;
SELECT * FROM in_with_compound_desc_key WHERE r1 = 1 AND r2 IN (1, 3, 2, 102, 103, 101) ORDER BY r1 DESC, r2 ASC;
SELECT * FROM in_with_compound_desc_key WHERE r1 = 1 AND r2 IN (1, 3, 2, 102, 103, 101) ORDER BY r1 ASC, r2 DESC;
SELECT * FROM in_with_compound_desc_key WHERE r1 = 1 AND r2 IN (1, 3, 2, 102, 103, 101) ORDER BY r1 ASC, r2 ASC;
DROP TABLE in_with_compound_desc_key;

-- GHI #29041
create table test_29041(id varchar primary key, f1 varchar, f2 timestamptz, f3 timestamptz) split into 6 tablets;
insert into test_29041 select 'first_col_filler' || i::varchar, 'second_col_filler' || i::varchar, now(), now() + '10 days'::interval from generate_series(1, 100000) i;
SET work_mem = '256MB';
explain (analyze, dist) select * from test_29041 where id = ANY (array(select 'first_col_filler' || i::varchar from generate_series(1, 10000) i)) and yb_hash_code(id) >= 0 and yb_hash_code(id) < 8192;
drop table test_29041;

-- Condition on a hash column h=<v> makes derived condition on the hash code yb_hash_code(h) = yb_hash_code(<v>)
-- We have a number of test cases with arbitrary filter values, but apparently we don't have coverage for
-- the age cases where yb_hash_code(<v>) is 0 or 65535.
-- While working on GHI #31027 we nearly missed a regression in these cases, so we are explicitly adding coverage.
CREATE TABLE test_31027(h int, r int, v int, primary key (h HASH, r asc)) SPLIT INTO 3 TABLETS;
-- yb_hash_code(110359) = 0, yb_hash_code(262095) = 65535
SELECT yb_hash_code(110359), yb_hash_code(262095);
INSERT INTO test_31027 VALUES (110359, 1, 10), (110359, 2, 20), (262095, 1, 11), (262095, 2, 21);

EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF)
SELECT yb_hash_code(h), * FROM test_31027 WHERE h = 110359 ORDER BY r;
SELECT yb_hash_code(h), * FROM test_31027 WHERE h = 110359 ORDER BY r;

EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF)
SELECT yb_hash_code(h), * FROM test_31027 WHERE h = 262095 ORDER BY r;
SELECT yb_hash_code(h), * FROM test_31027 WHERE h = 262095 ORDER BY r;

EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF)
SELECT yb_hash_code(h), * FROM test_31027 WHERE h IN (110359, 262095);
SELECT yb_hash_code(h), * FROM test_31027 WHERE h IN (110359, 262095);

set yb_allow_dockey_bounds to false;

EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF)
SELECT yb_hash_code(h), * FROM test_31027 WHERE h = 110359 ORDER BY r;
SELECT yb_hash_code(h), * FROM test_31027 WHERE h = 110359 ORDER BY r;

EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF)
SELECT yb_hash_code(h), * FROM test_31027 WHERE h = 262095 ORDER BY r;
SELECT yb_hash_code(h), * FROM test_31027 WHERE h = 262095 ORDER BY r;

EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF)
SELECT yb_hash_code(h), * FROM test_31027 WHERE h IN (110359, 262095);
SELECT yb_hash_code(h), * FROM test_31027 WHERE h IN (110359, 262095);

reset yb_allow_dockey_bounds;
DROP TABLE test_31027;

-- Forced parallel scan with a hash IN. Each parallel range rebuilds its requests
-- from the same template, so the hash binds must survive the first range. A lost
-- bind scans the later ranges unconstrained and returns extra rows.
CREATE TABLE test_parallel_hash_in (k int, c int, v int, PRIMARY KEY (k HASH)) SPLIT INTO 3 TABLETS;
CREATE INDEX ON test_parallel_hash_in (c HASH) SPLIT INTO 3 TABLETS;
INSERT INTO test_parallel_hash_in SELECT i, i % 50, i FROM generate_series(1, 400) i;
ANALYZE test_parallel_hash_in;
set yb_enable_cbo = on;
set yb_enable_parallel_scan_hash_sharded = on;
set yb_parallel_range_rows = 1;
set yb_parallel_range_size = 1024;
set yb_test_force_parallel = force;
-- The hints keep ORDER BY from turning the plan into a parallel seq scan.
\set QC '/*+ IndexScan(test_parallel_hash_in test_parallel_hash_in_c_idx) */'
\set QK '/*+ IndexScan(test_parallel_hash_in test_parallel_hash_in_pkey) */'
:QC EXPLAIN (COSTS OFF) SELECT k, c FROM test_parallel_hash_in WHERE c IN (10, 20) ORDER BY k;
set yb_push_hash_column_lists_to_docdb = false;
:QC SELECT k, c FROM test_parallel_hash_in WHERE c IN (10, 20) ORDER BY k;
set yb_push_hash_column_lists_to_docdb = true;
:QC SELECT k, c FROM test_parallel_hash_in WHERE c IN (10, 20) ORDER BY k;
:QK EXPLAIN (COSTS OFF) SELECT k, v FROM test_parallel_hash_in WHERE k IN (5, 105, 205, 305) ORDER BY k;
set yb_push_hash_column_lists_to_docdb = false;
:QK SELECT k, v FROM test_parallel_hash_in WHERE k IN (5, 105, 205, 305) ORDER BY k;
set yb_push_hash_column_lists_to_docdb = true;
:QK SELECT k, v FROM test_parallel_hash_in WHERE k IN (5, 105, 205, 305) ORDER BY k;
reset yb_enable_parallel_scan_hash_sharded;
reset yb_parallel_range_rows;
reset yb_parallel_range_size;
reset yb_test_force_parallel;
reset yb_enable_cbo;
DROP TABLE test_parallel_hash_in;

-- IN values that hash to only some tablets. A tablet with no matching
-- permutation must return nothing, not every row it holds.
CREATE TABLE test_empty_hash_group (h int, v int, PRIMARY KEY (h HASH)) SPLIT INTO 3 TABLETS;
INSERT INTO test_empty_hash_group SELECT i, i FROM generate_series(1, 40) i;
set yb_enable_hash_batch_in = true;
-- A product below the walk cap: pggate walks the permutations and sends
-- column_lists only to the tablets they hash to.
set yb_push_hash_column_lists_to_docdb = false;
SELECT h, v FROM test_empty_hash_group WHERE h IN (1, 2, 3) ORDER BY h;
set yb_push_hash_column_lists_to_docdb = true;
SELECT h, v FROM test_empty_hash_group WHERE h IN (1, 2, 3) ORDER BY h;
-- All 12 values hash to the first tablet [0x0000, 0x5554]. The walk finds no
-- permutation for the other two, so pggate sends no op to them: 1 read op, as
-- on the legacy path. (A product past the walk cap fans out to every tablet;
-- ScanChoicesTest.HashColumnListsNoPermutationInTablet covers a tablet that
-- then expands no permutation.)
set yb_push_hash_column_lists_to_docdb = false;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT h, v FROM test_empty_hash_group WHERE h IN (1, 5, 6, 7, 11, 12, 13, 15, 16, 21, 29, 32);
SELECT h, v FROM test_empty_hash_group WHERE h IN (1, 5, 6, 7, 11, 12, 13, 15, 16, 21, 29, 32) ORDER BY h;
set yb_push_hash_column_lists_to_docdb = true;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF, TIMING OFF) SELECT h, v FROM test_empty_hash_group WHERE h IN (1, 5, 6, 7, 11, 12, 13, 15, 16, 21, 29, 32);
SELECT h, v FROM test_empty_hash_group WHERE h IN (1, 5, 6, 7, 11, 12, 13, 15, 16, 21, 29, 32) ORDER BY h;
DROP TABLE test_empty_hash_group;

-- Two-column IN lists whose lengths are not multiples of 32, read over
-- several pages on several tablets. Each key has one row, so a page often ends
-- exactly on a chunk boundary and the next page must return to the same tablet.
-- Then keys get zero, one, or two rows, so a page also stops inside a chunk
-- that a smaller budget produced. Every run must match the legacy path.
CREATE TABLE test_hash_in_chunks (h1 int, h2 int, r int, PRIMARY KEY ((h1, h2) HASH, r ASC)) SPLIT INTO 3 TABLETS;
INSERT INTO test_hash_in_chunks SELECT h1, h2, 1 FROM generate_series(1, 40) h1, generate_series(1, 40) h2;
\set H '/*+ IndexScan(test_hash_in_chunks) */'
\set Q 'SELECT count(*), sum(h1 * 100000 + h2 * 100 + r) FROM (SELECT h1, h2, r FROM test_hash_in_chunks WHERE h1 = ANY (ARRAY[1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40]) AND h2 = ANY (ARRAY[1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40]) OFFSET 0) s;'
set yb_push_hash_column_lists_to_docdb = false;
:H :Q
set yb_push_hash_column_lists_to_docdb = true;
:H :Q
set yb_fetch_row_limit = 100;
:H :Q
set yb_fetch_row_limit = 37;
:H :Q
reset yb_fetch_row_limit;
DELETE FROM test_hash_in_chunks WHERE (h1 + h2) % 3 = 0;
INSERT INTO test_hash_in_chunks SELECT h1, h2, 2 FROM generate_series(1, 40) h1, generate_series(1, 40) h2 WHERE (h1 + h2) % 3 = 2;
set yb_push_hash_column_lists_to_docdb = false;
:H :Q
set yb_push_hash_column_lists_to_docdb = true;
:H :Q
set yb_fetch_row_limit = 100;
:H :Q
set yb_fetch_row_limit = 37;
:H :Q
reset yb_fetch_row_limit;
DROP TABLE test_hash_in_chunks;

-- GHI #41701
-- DISTINCT on a prefix that includes range columns, with an IN list on the hash
-- columns and no other condition. The error needs two listed keys in one tablet,
-- so the indexes have one tablet. Both settings must return the same rows.
CREATE TABLE test_distinct_hash_in (h1 int, h2 int, r1 int, r2 int, r3 int);
CREATE INDEX test_distinct_hash_in_h1 ON test_distinct_hash_in (h1 HASH, r1 ASC, r2 DESC, r3 ASC) SPLIT INTO 1 TABLETS;
CREATE INDEX test_distinct_hash_in_h1_h2 ON test_distinct_hash_in ((h1, h2) HASH, r1 ASC) SPLIT INTO 1 TABLETS;
INSERT INTO test_distinct_hash_in SELECT i % 4, i % 3, (i / 4) % 2, i % 5, i % 7 FROM generate_series(1, 840) i;
CREATE TABLE test_distinct_hash_in_outer (k int);
INSERT INTO test_distinct_hash_in_outer VALUES (1), (2), (9);
\set H1 '/*+ IndexOnlyScan(test_distinct_hash_in test_distinct_hash_in_h1) */'
\set H2 '/*+ IndexOnlyScan(test_distinct_hash_in test_distinct_hash_in_h1_h2) */'
\set BNL '/*+ Leading((o i)) YbBatchedNL(o i) IndexOnlyScan(i test_distinct_hash_in_h1) */'
\set Q1 'SELECT DISTINCT h1, r1 FROM test_distinct_hash_in WHERE h1 IN (1, 2, 3) ORDER BY h1, r1;'
\set Q2 'SELECT count(*), sum(h1 * 1000 + r1 * 100 + r2 * 10 + r3) FROM (SELECT DISTINCT h1, r1, r2, r3 FROM test_distinct_hash_in WHERE h1 IN (1, 2, 3)) s;'
\set Q3 'SELECT DISTINCT h1, h2, r1 FROM test_distinct_hash_in WHERE h1 IN (1, 2) AND h2 IN (0, 1) ORDER BY h1, h2, r1;'
\set Q4 'SELECT DISTINCT o.k, i.h1, i.r1 FROM test_distinct_hash_in_outer o LEFT JOIN test_distinct_hash_in i ON o.k = i.h1 ORDER BY o.k, i.r1;'
:H1 EXPLAIN (COSTS OFF) :Q1
:H1 EXPLAIN (COSTS OFF) :Q2
:H2 EXPLAIN (COSTS OFF) :Q3
:BNL EXPLAIN (COSTS OFF) :Q4
set yb_push_hash_column_lists_to_docdb = false;
:H1 :Q1
:H1 :Q2
:H2 :Q3
:BNL :Q4
set yb_push_hash_column_lists_to_docdb = true;
:H1 :Q1
:H1 :Q2
:H2 :Q3
:BNL :Q4
-- Later pages resume from a row key instead of the lower bound.
set yb_fetch_row_limit = 2;
:H1 :Q1
:H1 :Q2
reset yb_fetch_row_limit;
DROP TABLE test_distinct_hash_in_outer;
DROP TABLE test_distinct_hash_in;
