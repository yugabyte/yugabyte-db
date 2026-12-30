SET yb_fetch_row_limit TO 1024;

--
-- Tests to validate index updates in a table with no primary key.
--
DROP TABLE IF EXISTS no_pkey_table;
CREATE TABLE no_pkey_table (v1 INT, v2 INT, v3 INT, v4 INT);
CREATE INDEX NONCONCURRENTLY no_pkey_v1 ON no_pkey_table (v1 HASH);
CREATE INDEX NONCONCURRENTLY no_pkey_v2_hash_v3 ON no_pkey_table (v2 HASH) INCLUDE (v3);
CREATE INDEX NONCONCURRENTLY no_pkey_v2_range_v3 ON no_pkey_table (v2 ASC) INCLUDE (v3);

INSERT INTO no_pkey_table (SELECT i, i, i, i FROM generate_series(1, 10) AS i);

-- Updating a column with no indexes should not require index writes
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE no_pkey_table SET v4 = v4 + 1 WHERE v1 = 1;
-- Updating the key columns of an index should require a DELETE + INSERT
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE no_pkey_table SET v2 = v2 + 1 WHERE v1 = 1;
-- Updating non-key columns of an index should only require an UPDATE
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE no_pkey_table SET v3 = v3 + 1 WHERE v1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE no_pkey_table SET v3 = v3 + 1, v4 = v4 + 1 WHERE v1 = 1;
-- Updating a mix of key and non-key columns of an index should require a DELETE + INSERT
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE no_pkey_table SET v2 = v2 + 1, v3 = v3 + 1 WHERE v1 = 1;

-- Validate the updates above using both SeqScan and IndexOnlyScan
/*+ SeqScan(no_pkey_table) */ SELECT * FROM no_pkey_table WHERE v1 = 1 ORDER BY v1;
/*+ IndexOnlyScan(no_pkey_table no_pkey_v2_hash_v3) */ SELECT v2, v3 FROM no_pkey_table WHERE v2 = 3 ORDER BY (v2, v3);
/*+ IndexOnlyScan(no_pkey_table no_pkey_v2_range_v3) */ SELECT v2, v3 FROM no_pkey_table WHERE v2 = 3 ORDER BY (v2, v3);

DROP TABLE IF EXISTS t_simple;
CREATE TABLE t_simple (k1 INT, k2 INT NULL, v1 INT, v2 INT, v3 INT, v4 INT, PRIMARY KEY (k1, k2));
INSERT INTO t_simple (SELECT i, i, i, i, i, i FROM generate_series(1, 10) AS i);

--
-- Vanilla tests to validate index updates in a table with a primary key.
--
CREATE INDEX NONCONCURRENTLY simple_v1 ON t_simple (v1 HASH);
CREATE INDEX NONCONCURRENTLY simple_v2_hash_v3 ON t_simple (v2 HASH) INCLUDE (v3);
CREATE INDEX NONCONCURRENTLY simple_v2_range_v3 ON t_simple (v2 ASC) INCLUDE (v3);

-- Updating a column with no indexes should not require index writes
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v4 = v4 + 1 WHERE k1 = 1;
-- Updating the key columns of an index should require a DELETE + INSERT
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = v2 + 1 WHERE k1 = 1;
-- Updating non-key columns of an index should only require an UPDATE
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v3 = v3 + 1 WHERE k1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v3 = v3 + 1, v4 = v4 + 1 WHERE k1 = 1;
-- Updating a mix of key and non-key columns of an index should require a DELETE + INSERT
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = v2 + 1, v3 = v3 + 1 WHERE k1 = 1;

-- Validate the updates above using both SeqScan and IndexOnlyScan
/*+ SeqScan(t_simple) */ SELECT * FROM t_simple WHERE k1 = 1 ORDER BY (k1, k2);
/*+ IndexOnlyScan(t_simple simple_v2_hash_v3) */ SELECT v2, v3 FROM t_simple WHERE v2 = 3 ORDER BY (v2, v3);
/*+ IndexOnlyScan(t_simple simple_v2_range_v3) */ SELECT v2, v3 FROM t_simple WHERE v2 = 3 ORDER BY (v2, v3);

-- Updating the primary key columns should require a DELETE + INSERT on the main table
-- as well as on non-unique indexes.
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k1 = k1 + 10, v3 = v3 + 1 WHERE k1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k2 = k2 + 10, v3 = v3 + 1 WHERE k1 = 11;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k1 = 12, k2 = 22, v3 = v3 + 1 WHERE k1 < 3;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k1 = k1 + 10, k2 = k2 + 10, v2 = v2 + 1 WHERE k2 = 3;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k1 = k1 + 10, k2 = k2 + 10, v2 = v2 + 1, v3 = v3 + 1 WHERE k2 = 4;

/*+ SeqScan(t_simple) */ SELECT * FROM t_simple WHERE k1 > 10 ORDER BY (k1, k2);
/*+ IndexOnlyScan(t_simple simple_v2_hash_v3) */ SELECT v2, v3 FROM t_simple WHERE v2 <= 5 ORDER BY (v2, v3);
/*+ IndexOnlyScan(t_simple simple_v2_range_v3) */ SELECT v2, v3 FROM t_simple WHERE v2 <= 5 ORDER BY (v2, v3);
/*+ IndexScan(simple_v2_hash_v3) */ SELECT * FROM t_simple WHERE v2 <= 5 ORDER BY (v2, v3);
/*+ IndexScan(simple_v2_range_v3) */ SELECT * FROM t_simple WHERE v2 <= 5 ORDER BY (v2, v3);

DROP INDEX simple_v1;
DROP INDEX simple_v2_hash_v3;
DROP INDEX simple_v2_range_v3;

--
-- Vanilla tests to validate index updates in unique indexes.
--
TRUNCATE t_simple;
INSERT INTO t_simple (SELECT i, i, i, i, i, i FROM generate_series(1, 10) AS i);
CREATE UNIQUE INDEX NONCONCURRENTLY simple_v2_hash_v3 ON t_simple (v2 HASH) INCLUDE (v3);
CREATE UNIQUE INDEX NONCONCURRENTLY simple_v2_range_v3 ON t_simple (v2 ASC) INCLUDE (v3);

-- Updating the key columns of a unique index should require a DELETE + INSERT
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = v2 + 10 WHERE k1 = 1;
-- Updating non-key columns of an index should only require an UPDATE
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v3 = v3 + 1 WHERE k1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v3 = v3 + 1, v4 = v4 + 1 WHERE k1 = 1;
-- Updating a mix of key and non-key columns of an index should require a DELETE + INSERT
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = v2 + 10, v3 = v3 + 1 WHERE k1 = 1;

-- Updating the primary key columns should require a DELETE + INSERT on the main table
-- but only an UPDATE on a non-unique index.
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k1 = k1 + 10, v3 = v3 + 1 WHERE k1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k2 = k2 + 10, v3 = v3 + 1 WHERE k1 = 11;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k1 = 12, k2 = 22, v3 = v3 + 1 WHERE k1 < 3;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k1 = k1 + 10, k2 = k2 + 10, v2 = v2 + 10 WHERE k2 = 3;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k1 = k1 + 10, k2 = k2 + 10, v2 = v2 + 10, v3 = v3 + 1 WHERE k2 = 4;

/*+ SeqScan(t_simple) */ SELECT * FROM t_simple WHERE k1 > 10 ORDER BY (k1, k2);
/*+ IndexOnlyScan(t_simple simple_v2_hash_v3) */ SELECT v2, v3 FROM t_simple WHERE v2 <= 5 ORDER BY (v2, v3);
/*+ IndexOnlyScan(t_simple simple_v2_range_v3) */ SELECT v2, v3 FROM t_simple WHERE v2 <= 5 ORDER BY (v2, v3);
/*+ IndexScan(simple_v2_hash_v3) */ SELECT * FROM t_simple WHERE v2 <= 5 ORDER BY (v2, v3);
/*+ IndexScan(simple_v2_range_v3) */ SELECT * FROM t_simple WHERE v2 <= 5 ORDER BY (v2, v3);

DROP INDEX simple_v2_hash_v3;
DROP INDEX simple_v2_range_v3;

--
-- Tests to validate multi-column index update behavior
--
TRUNCATE t_simple;
INSERT INTO t_simple (SELECT i, i, i, i, i, i FROM generate_series(1, 10) AS i);
CREATE INDEX NONCONCURRENTLY simple_v1_v2_v3 ON t_simple ((v1, v2) HASH) INCLUDE (v3);
-- Updating any of the key columns of the non-unique index should require a DELETE + INSERT
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = v1 + 10, v2 = v2 + 10 WHERE k1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = v1 + 10, v3 = v3 + 1 WHERE k1 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = v1 + 10, v3 = v3 + 1 WHERE k1 = 3;
-- Similaryly, updating the primary key should require a DELETE + INSERT
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k2 = k2 + 10, v3 = v3 + 1 WHERE k1 = 4;
-- Updating non-key columns of the index should only require an UPDATE
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v3 = v3 + 1, v4 = v4 + 1 WHERE k1 = 5;

/*+ IndexOnlyScan(t_simple simple_v1_v2_v3) */ SELECT v1, v2, v3 FROM t_simple WHERE v2 <= 5 ORDER BY (v1, v2);
/*+ IndexScan(simple_v1_v2_v3) */ SELECT * FROM t_simple WHERE k1 <= 5 ORDER BY (v1, v2);

DROP INDEX simple_v1_v2_v3;

-- Create an index that has columns out of order and repeat the test above.
CREATE INDEX NONCONCURRENTLY out_of_order_v1_v2_v3 ON t_simple ((v3, v1) HASH) INCLUDE (v2);
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = v1 + 10, v2 = v2 + 10 WHERE k1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = v1 + 10, v3 = v3 + 1 WHERE k1 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = v1 + 10, v3 = v3 + 1 WHERE k1 = 3;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k2 = k2 + 10, v2 = v2 + 1 WHERE k1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = v2 + 1, v4 = v4 + 1 WHERE k1 = 1;

/*+ IndexOnlyScan(t_simple out_of_order_v1_v2_v3) */ SELECT v1, v2, v3 FROM t_simple WHERE v2 <= 5 ORDER BY (v1, v2);
/*+ IndexScan(out_of_order_v1_v2_v3) */ SELECT * FROM t_simple WHERE k1 <= 5 ORDER BY (v1, v2);

DROP INDEX out_of_order_v1_v2_v3;

-- Range indexes

--
-- Tests to validate index update behavior when the index contains NULL values
--
CREATE INDEX NONCONCURRENTLY simple_v1_v2_v3 ON t_simple (v1, v2) INCLUDE (v3);
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = NULL WHERE k1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = NULL, v3 = NULL WHERE k1 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v3 = NULL, v4 = NULL WHERE k1 = 3;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = NULL WHERE k1 = 4;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = NULL, v2 = NULL, v3 = NULL WHERE k1 = 5;

/*+ IndexOnlyScan(t_simple simple_v1_v2_v3) */ SELECT v1, v2, v3 FROM t_simple WHERE v1 <= 25 OR v1 IS NULL ORDER BY (v1, v2);
/*+ IndexScan(simple_v1_v2_v3) */ SELECT * FROM t_simple WHERE k1 <= 5 ORDER BY (v1, v2);

EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = 1 WHERE k1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = 2, v3 = k1 WHERE k1 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v4 = k1 - k2 + v1, v3 = 3 WHERE k1 = 3;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = 4 WHERE k1 = 4;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = 5, v2 = 5, v3 = 5 WHERE k1 = 5;

/*+ IndexOnlyScan(t_simple simple_v1_v2_v3) */ SELECT v1, v2, v3 FROM t_simple WHERE v1 <= 25 OR v1 IS NULL ORDER BY (v1, v2);
/*+ IndexScan(simple_v1_v2_v3) */ SELECT * FROM t_simple WHERE k1 <= 5 ORDER BY (v1, v2);

DROP INDEX simple_v1_v2_v3;

-- Create a unique index with nullable values and repeat the tests above.
CREATE INDEX NONCONCURRENTLY simple_unique_v1_v2_v3 ON t_simple (v1, v2) INCLUDE (v3);
-- Setting any of the primary key columns to NULL should be done via a single UPDATE
-- Setting any of the secondary index key columns to NULL will still require the delete + update
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = NULL WHERE k1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = NULL, v3 = NULL WHERE k1 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v3 = NULL, v4 = NULL WHERE k1 = 3;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = NULL WHERE k1 = 4;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = NULL, v2 = NULL, v3 = NULL WHERE k1 = 5;

/*+ IndexOnlyScan(t_simple simple_unique_v1_v2_v3) */ SELECT v1, v2, v3 FROM t_simple WHERE v1 <= 25 OR v1 IS NULL ORDER BY (v1, v2);
/*+ IndexScan(simple_unique_v1_v2_v3) */ SELECT * FROM t_simple WHERE k1 <= 5 ORDER BY (v1, v2);

EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = 1 WHERE k1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = 2, v3 = k1 WHERE k1 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v4 = k1 - k2 + v1, v3 = 3 WHERE k1 = 3;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = 4 WHERE k1 = 4;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = 5, v2 = 5, v3 = 5 WHERE k1 = 5;

/*+ IndexOnlyScan(t_simple simple_unique_v1_v2_v3) */ SELECT v1, v2, v3 FROM t_simple WHERE v1 <= 25 OR v1 IS NULL ORDER BY (v1, v2);
/*+ IndexScan(simple_unique_v1_v2_v3) */ SELECT * FROM t_simple WHERE k1 <= 5 ORDER BY (v1, v2);

DROP INDEX simple_unique_v1_v2_v3;

--
-- Tests to validate index update behavior for partial indexes
--
TRUNCATE t_simple;
INSERT INTO t_simple (SELECT i, i, i, i, i, i FROM generate_series(1, 10) AS i);
CREATE INDEX NONCONCURRENTLY simple_partial_or ON t_simple (v1, v2) INCLUDE (v3) WHERE v1 < 5 OR v2 < 10;
CREATE INDEX NONCONCURRENTLY simple_partial_and ON t_simple (v1, v2) INCLUDE (v3) WHERE v1 < 5 AND v2 < 10;

-- The row must be deleted from both indexes
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = 11, v2 = 10 WHERE k1 = 1;
-- The rows must be deleted from the AND index but not the OR index
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = 12, v2 = 8 WHERE k1 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = 15 WHERE k1 = 3;
-- Modifying the INCLUDE columns should have no impact on the index
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v3 = v3 + 10 WHERE k1 = 6;
-- The row must be inserted into both indexes
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = 5, v2 = -5 WHERE k1 = 1;
-- The row must be inserted into one of the indexes but not the other
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = 4 WHERE k1 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = 4, v2 = 8, v3 = 100 WHERE k1 = 7;
-- Modifying the primary key columns should neither delete nor insert into the index
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k2 = k1 + 10, v3 = v3 + 1 WHERE k1 = 8;

/*+ IndexOnlyScan(t_simple simple_partial_or) */ SELECT v1, v2, v3 FROM t_simple WHERE v1 < 5 OR v2 < 10 ORDER BY (v1, v2);
/*+ IndexScan(simple_unique_v1_v2_v3) */ SELECT * FROM t_simple WHERE v1 < 5 OR v2 < 10 ORDER BY (v1, v2);
/*+ IndexOnlyScan(t_simple simple_partial_and) */ SELECT v1, v2, v3 FROM t_simple WHERE v1 < 5 AND v2 < 10 ORDER BY (v1, v2);
/*+ IndexScan(simple_unique_v1_v2_v3) */ SELECT * FROM t_simple WHERE v1 < 5 AND v2 < 10 ORDER BY (v1, v2);
SELECT * FROM t_simple;

DROP INDEX simple_partial_or;
DROP INDEX simple_partial_and;

--
-- Tests to validate index update behavior for expression indexes
--
TRUNCATE t_simple;
INSERT INTO t_simple (SELECT i, i, i, i, i, i FROM generate_series(1, 10) AS i);
CREATE UNIQUE INDEX NONCONCURRENTLY simple_expr ON t_simple ((v1 + 10)) INCLUDE (v3);

-- Updating any of the columns making up the expression should require a DELETE + INSERT
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = 11 WHERE k1 = 1;
-- Any other column update should only require an UPDATE
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k2 = k2 + 1 WHERE k1 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k1 = k1 + 10 WHERE k1 = 3;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k2 = k2 + 5, v3 = v3 + 5 WHERE k1 = 4;

/*+ IndexScan(simple_expr) */ SELECT *, v1 + 10 FROM t_simple WHERE v1 + 10 IN (21, 12, 13, 14, 15, 16, 17, 18, 19, 20) ORDER BY (v1, v2);
SELECT * FROM t_simple;

-- CREATE INDEX NONCONCURRENTLY complex_expr_v2 ON t_simple ((v1 * v2), v3) INCLUDE (v4);

--
-- Tests to validate multiple include columns
--
TRUNCATE t_simple;
INSERT INTO t_simple (SELECT i, i, i, i, i, i FROM generate_series(1, 10) AS i);
CREATE UNIQUE INDEX NONCONCURRENTLY multi_include ON t_simple (v1, v2) INCLUDE (v4, v3, v2);

-- Updating any of the key columns should require a DELETE + INSERT
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = 11 WHERE k1 = 1;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v2 = v2 + 1 WHERE k1 = 2;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v1 = v2 + 10, v2 = v1 + 1 WHERE k1 = 3;
-- Any other column update should only require an UPDATE
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v3 = v3 + 1 WHERE k1 = 4;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v3 = v4, v4 = v3 WHERE k1 = 5;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET v4 = v2 + 1 WHERE k1 = 6;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k1 = k1 + 10, k2 = k2 + 1 WHERE k1 = 7;
EXPLAIN (ANALYZE, DIST, COSTS OFF) UPDATE t_simple SET k1 = k1 + 10, k2 = k2 + 1 WHERE k1 = 8;

EXPLAIN (VERBOSE) /*+ IndexOnlyScan(t_simple multi_include) */ SELECT v1, v2, v3, v4 FROM t_simple ORDER BY (v1, v2);
/*+ IndexOnlyScan(t_simple multi_include) */ SELECT v1, v2, v3, v4 FROM t_simple ORDER BY (v1, v2);
EXPLAIN (VERBOSE) /*+ IndexScan(multi_include) */ SELECT * FROM t_simple ORDER BY (v1, v2);
/*+ IndexScan(multi_include) */ SELECT * FROM t_simple ORDER BY (v1, v2);
SELECT * FROM t_simple;

--
-- Additional coverage for hidden unique index key suffix changes.
--
SET yb_enable_inplace_index_update TO on;

DROP TABLE IF EXISTS t_unique_key_update;
CREATE TABLE t_unique_key_update (
  h INT,
  r INT,
  k INT,
  a INT,
  b INT,
  active BOOLEAN DEFAULT true,
  PRIMARY KEY ((h) HASH, r ASC, k ASC)
);
CREATE UNIQUE INDEX NONCONCURRENTLY t_unique_key_update_uq
ON t_unique_key_update (a ASC, b ASC);
INSERT INTO t_unique_key_update (h, r, k, a, b) VALUES
  (1, 1, 0, NULL, 10),
  (1, 2, 0, 20, 20),
  (1, 3, 0, NULL, 30),
  (1, 4, 0, NULL, 40);
-- Non-expression unique index: key changes from NULL to not-NULL.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_key_update SET a = 10 WHERE h = 1 AND r = 1;
-- Non-expression unique index: key changes from not-NULL to NULL.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_key_update SET a = NULL WHERE h = 1 AND r = 2;
-- Non-expression unique index: key is NULL; primary key update.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_key_update SET k = 1 WHERE h = 1 AND r = 3 AND k = 0;
-- Non-expression unique index: some keys are NULL; another key becomes NULL.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_key_update SET b = NULL WHERE h = 1 AND r = 4;
SELECT yb_index_check('t_unique_key_update_uq'::regclass);
SELECT * FROM t_unique_key_update ORDER BY h, r, k;
DROP TABLE t_unique_key_update;

DROP TABLE IF EXISTS t_unique_key_update_nnd;
CREATE TABLE t_unique_key_update_nnd (
  h INT,
  r INT,
  k INT,
  a INT,
  b INT,
  active BOOLEAN DEFAULT true,
  PRIMARY KEY ((h) HASH, r ASC, k ASC)
);
CREATE UNIQUE INDEX NONCONCURRENTLY t_unique_key_update_nnd_uq
ON t_unique_key_update_nnd (a ASC, b ASC) NULLS NOT DISTINCT;
INSERT INTO t_unique_key_update_nnd (h, r, k, a, b) VALUES
  (2, 1, 0, NULL, 10),
  (2, 2, 0, 20, 20),
  (2, 3, 0, NULL, 30),
  (2, 4, 0, NULL, 40);
-- Non-expression unique NULLS NOT DISTINCT index: key changes from NULL to not-NULL.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_key_update_nnd SET a = 10 WHERE h = 2 AND r = 1;
-- Non-expression unique NULLS NOT DISTINCT index: key changes from not-NULL to NULL.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_key_update_nnd SET a = NULL WHERE h = 2 AND r = 2;
-- Non-expression unique NULLS NOT DISTINCT index: key is NULL; primary key update.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_key_update_nnd SET k = 1 WHERE h = 2 AND r = 3 AND k = 0;
-- Non-expression unique NULLS NOT DISTINCT index: some keys are NULL; another key becomes NULL.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_key_update_nnd SET b = NULL WHERE h = 2 AND r = 4;
SELECT yb_index_check('t_unique_key_update_nnd_uq'::regclass);
SELECT * FROM t_unique_key_update_nnd ORDER BY h, r, k;
DROP TABLE t_unique_key_update_nnd;

DROP TABLE IF EXISTS t_unique_expr_update;
CREATE TABLE t_unique_expr_update (
  h INT,
  r INT,
  k INT,
  a INT,
  b INT,
  c INT,
  d INT,
  active BOOLEAN DEFAULT true,
  PRIMARY KEY ((h) HASH, r ASC, k ASC)
);
CREATE UNIQUE INDEX NONCONCURRENTLY t_unique_expr_update_uq
ON t_unique_expr_update ((a + b), (c + d));
INSERT INTO t_unique_expr_update (h, r, k, a, b, c, d) VALUES
  (3, 1, 0, NULL, 10, 1, 1),
  (3, 2, 0, 20, 20, 2, 2),
  (3, 3, 0, NULL, 30, 3, 3),
  (3, 4, 0, NULL, 40, 4, 4);
-- Expression unique index: key changes from NULL to not-NULL.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_expr_update SET a = 10 WHERE h = 3 AND r = 1;
-- Expression unique index: key changes from not-NULL to NULL.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_expr_update SET a = NULL WHERE h = 3 AND r = 2;
-- Expression unique index: key is NULL; primary key update.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_expr_update SET k = 1 WHERE h = 3 AND r = 3 AND k = 0;
-- Expression unique index: some keys are NULL; another key becomes NULL.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_expr_update SET c = NULL WHERE h = 3 AND r = 4;
SELECT yb_index_check('t_unique_expr_update_uq'::regclass);
SELECT * FROM t_unique_expr_update ORDER BY h, r, k;
DROP TABLE t_unique_expr_update;

DROP TABLE IF EXISTS t_unique_expr_update_nnd;
CREATE TABLE t_unique_expr_update_nnd (
  h INT,
  r INT,
  k INT,
  a INT,
  b INT,
  c INT,
  d INT,
  active BOOLEAN DEFAULT true,
  PRIMARY KEY ((h) HASH, r ASC, k ASC)
);
CREATE UNIQUE INDEX NONCONCURRENTLY t_unique_expr_update_nnd_uq
ON t_unique_expr_update_nnd ((a + b), (c + d)) NULLS NOT DISTINCT;
INSERT INTO t_unique_expr_update_nnd (h, r, k, a, b, c, d) VALUES
  (4, 1, 0, NULL, 10, 1, 1),
  (4, 2, 0, 20, 20, 2, 2),
  (4, 3, 0, NULL, 30, 3, 3),
  (4, 4, 0, NULL, 40, 4, 4);
-- Expression unique NULLS NOT DISTINCT index: key changes from NULL to not-NULL.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_expr_update_nnd SET a = 10 WHERE h = 4 AND r = 1;
-- Expression unique NULLS NOT DISTINCT index: key changes from not-NULL to NULL.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_expr_update_nnd SET a = NULL WHERE h = 4 AND r = 2;
-- Expression unique NULLS NOT DISTINCT index: key is NULL; primary key update.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_expr_update_nnd SET k = 1 WHERE h = 4 AND r = 3 AND k = 0;
-- Expression unique NULLS NOT DISTINCT index: some keys are NULL; another key becomes NULL.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_unique_expr_update_nnd SET c = NULL WHERE h = 4 AND r = 4;
SELECT yb_index_check('t_unique_expr_update_nnd_uq'::regclass);
SELECT * FROM t_unique_expr_update_nnd ORDER BY h, r, k;
DROP TABLE t_unique_expr_update_nnd;

DROP TABLE IF EXISTS t_partial_unique_expr_update;
CREATE TABLE t_partial_unique_expr_update (
  h INT,
  r INT,
  k INT,
  a INT,
  b INT,
  c INT,
  d INT,
  active BOOLEAN,
  PRIMARY KEY ((h) HASH, r ASC, k ASC)
);
CREATE UNIQUE INDEX NONCONCURRENTLY t_partial_unique_expr_update_uq
ON t_partial_unique_expr_update ((a + b), (c + d)) WHERE active;
INSERT INTO t_partial_unique_expr_update VALUES
  (5, 1, 0, NULL, 10, 1, 1, true),
  (5, 2, 0, 20, 20, 2, 2, false),
  (5, 3, 0, NULL, 30, 3, 3, true),
  (5, 4, 0, NULL, 40, 4, 4, false),
  (5, 5, 0, NULL, 50, 5, 5, false);
-- Partial expression unique index: NULL to not-NULL and exits the index.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_partial_unique_expr_update SET a = 10, active = false WHERE h = 5 AND r = 1;
-- Partial expression unique index: not-NULL to NULL and enters the index.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_partial_unique_expr_update SET a = NULL, active = true WHERE h = 5 AND r = 2;
-- Partial expression unique index: key is NULL, primary key update, and exits the index.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_partial_unique_expr_update SET k = 1, active = false WHERE h = 5 AND r = 3 AND k = 0;
-- Partial expression unique index: some keys are NULL, another key becomes NULL, and enters the index.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_partial_unique_expr_update SET c = NULL, active = true WHERE h = 5 AND r = 4;
-- Partial expression unique index: key is NULL, primary key update, and enters the index.
EXPLAIN (ANALYZE, DIST, COSTS OFF)
UPDATE t_partial_unique_expr_update SET k = 1, active = true WHERE h = 5 AND r = 5 AND k = 0;
SELECT yb_index_check('t_partial_unique_expr_update_uq'::regclass);
SELECT * FROM t_partial_unique_expr_update ORDER BY h, r, k;
DROP TABLE t_partial_unique_expr_update;

--
-- Indexes whose expression or predicate references the whole row (#36052).
-- A whole-row reference reads every column, so an UPDATE of any column has to
-- maintain them.
--
CREATE TABLE t_wholerow (k INT PRIMARY KEY, a INT, b INT);
CREATE FUNCTION t_wholerow_sum(t_wholerow) RETURNS INT IMMUTABLE LANGUAGE plpgsql
  AS $$ BEGIN RETURN $1.a + $1.b; END $$;
CREATE UNIQUE INDEX NONCONCURRENTLY t_wholerow_sum_uq ON t_wholerow (t_wholerow_sum(t_wholerow));
CREATE INDEX NONCONCURRENTLY t_wholerow_part ON t_wholerow (k) WHERE t_wholerow IS NOT NULL;
INSERT INTO t_wholerow VALUES (1, 1, 1), (2, 2, 2), (3, 3, NULL), (4, 4, NULL);
-- The indexes need maintenance, so the update can't take the single-row path.
EXPLAIN (COSTS OFF) UPDATE t_wholerow SET b = 3 WHERE k = 1;
-- The new sum duplicates row 2's.
UPDATE t_wholerow SET b = 3 WHERE k = 1;
-- Row 3 starts to satisfy the predicate.
UPDATE t_wholerow SET b = 0 WHERE k = 3;
-- Row 2 stops satisfying it, in a multi-row update.
UPDATE t_wholerow SET a = NULL WHERE a = 2;
-- Row 4 starts to satisfy it through INSERT ... ON CONFLICT DO UPDATE.
INSERT INTO t_wholerow VALUES (4, 0, 0) ON CONFLICT (k) DO UPDATE SET b = 10;
SELECT yb_index_check('t_wholerow_sum_uq'::regclass);
SELECT yb_index_check('t_wholerow_part'::regclass);
/*+ IndexScan(t_wholerow t_wholerow_part) */
SELECT k FROM t_wholerow WHERE t_wholerow IS NOT NULL ORDER BY k;
SELECT * FROM t_wholerow ORDER BY k;
-- The predicate stays true, on an index with an INCLUDE column: each UPDATE
-- deletes and re-inserts the index row.
CREATE INDEX NONCONCURRENTLY t_wholerow_incl ON t_wholerow (k) INCLUDE (a)
  WHERE t_wholerow IS NOT NULL;
UPDATE t_wholerow SET b = 11 WHERE k = 4;
UPDATE t_wholerow SET a = 5 WHERE k = 4;
SELECT yb_index_check('t_wholerow_incl'::regclass);
-- A BEFORE trigger changes a column that isn't in the SET list. The dropped
-- column matters because the planner only considers dropped columns when
-- there is such a trigger.
ALTER TABLE t_wholerow ADD COLUMN c INT;
ALTER TABLE t_wholerow DROP COLUMN c;
CREATE FUNCTION t_wholerow_trig() RETURNS trigger LANGUAGE plpgsql
  AS $$ BEGIN NEW.b := NEW.b + 1; RETURN NEW; END $$;
CREATE TRIGGER t_wholerow_trig BEFORE UPDATE ON t_wholerow
  FOR EACH ROW EXECUTE FUNCTION t_wholerow_trig();
-- Row 1's sum becomes 3, the same as row 3's.
UPDATE t_wholerow SET a = a WHERE k = 1;
-- The index is on one partition and the UPDATE goes through the parent. The
-- planner doesn't analyze this index, so only the executor's check protects
-- it.
CREATE TABLE t_wholerow_p (k INT PRIMARY KEY, a INT, b INT) PARTITION BY RANGE (k);
CREATE TABLE t_wholerow_p1 PARTITION OF t_wholerow_p FOR VALUES FROM (0) TO (10);
CREATE TABLE t_wholerow_p2 PARTITION OF t_wholerow_p FOR VALUES FROM (10) TO (20);
CREATE FUNCTION t_wholerow_p2_sum(t_wholerow_p2) RETURNS INT IMMUTABLE LANGUAGE plpgsql
  AS $$ BEGIN RETURN $1.a + $1.b; END $$;
CREATE UNIQUE INDEX NONCONCURRENTLY t_wholerow_p2_uq
  ON t_wholerow_p2 (t_wholerow_p2_sum(t_wholerow_p2));
INSERT INTO t_wholerow_p VALUES (1, 1, 1), (11, 1, 1), (12, 2, 2);
-- Both give row 11 the same sum as row 12.
UPDATE t_wholerow_p SET b = 3 WHERE a = 1;
INSERT INTO t_wholerow_p VALUES (11, 0, 0) ON CONFLICT (k) DO UPDATE SET b = 3;
-- Control: an expression index that reads only a doesn't make an update of b
-- maintain it.
CREATE TABLE t_wholerow_ctl (k INT PRIMARY KEY, a INT, b INT);
CREATE INDEX NONCONCURRENTLY t_wholerow_ctl_a ON t_wholerow_ctl ((a * 2));
EXPLAIN (COSTS OFF) UPDATE t_wholerow_ctl SET b = 3 WHERE k = 1;
DROP INDEX t_wholerow_sum_uq;
DROP INDEX t_wholerow_p2_uq;
DROP FUNCTION t_wholerow_sum, t_wholerow_p2_sum;
DROP TABLE t_wholerow, t_wholerow_ctl, t_wholerow_p;
DROP FUNCTION t_wholerow_trig;
