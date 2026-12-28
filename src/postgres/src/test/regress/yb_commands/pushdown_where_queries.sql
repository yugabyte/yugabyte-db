-- Pushed-down WHERE clauses whose results are the same on the compiled path and on the tree walk.
-- yb.orig.pushdown_where_compiled and yb.orig.pushdown_where_tree_walk include it, and then run
-- the queries whose results differ. It leaves table cw for them.

CREATE TABLE cw (k int PRIMARY KEY, a int, b int, s smallint, i int, l bigint, d date, f4 real,
                 f8 float8, ts timestamp, t text, bo bool, o oid, tm time, tz timestamptz,
                 n numeric);
INSERT INTO cw VALUES
    (1, NULL, 0, -2, -100000, -5000000000, '1999-12-31', -1.5, -2.5, '1999-12-31 23:59:59',
     'neg', false, 4294967295, '23:59:59', '1999-12-31 23:59:59+00', -1.5),
    (2, 1, 1, 2, 100000, 5000000000, '2000-01-02', 1.5, 2.5, '2000-01-01 00:00:01',
     'pos', true, 1, '00:00:01', '2000-01-01 00:00:01+00', 1.5),
    (3, 2, 2, 0, 0, 0, '2000-01-01', 0, 0, '2000-01-01 00:00:00',
     'zero', true, 2147483648, '12:00:00', '2000-01-01 00:00:00+00', 0),
    (4, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
     NULL, NULL, NULL, NULL, NULL, NULL);

-- Values of the types that DocDB copies into the slot directly, negative ones included.
EXPLAIN (COSTS OFF) SELECT k FROM cw WHERE s < 0;
SELECT k FROM cw WHERE s < 0 ORDER BY k;
SELECT k FROM cw WHERE i < -1 ORDER BY k;
SELECT k FROM cw WHERE l < 0 ORDER BY k;
SELECT k FROM cw WHERE d < '2000-01-01' ORDER BY k;
SELECT k FROM cw WHERE f4 < -1 ORDER BY k;
SELECT k FROM cw WHERE f8 < -1 ORDER BY k;
SELECT k FROM cw WHERE ts < '2000-01-01' ORDER BY k;
SELECT k FROM cw WHERE tz < '2000-01-01 00:00:00+00' ORDER BY k;
SELECT k FROM cw WHERE tm < '12:00' ORDER BY k;
SELECT k FROM cw WHERE s + i + 1 = -100001 ORDER BY k;

-- A bool column can be a clause on its own.
EXPLAIN (COSTS OFF) SELECT k FROM cw WHERE bo;
SELECT k FROM cw WHERE bo ORDER BY k;
SELECT k FROM cw WHERE NOT bo ORDER BY k;

-- An oid of 2^31 or more is not sign-extended.
EXPLAIN (COSTS OFF) SELECT k FROM cw WHERE o > 2147483647;
SELECT k FROM cw WHERE o > 2147483647 ORDER BY k;

-- Text and numeric values are converted, not copied.
SELECT k FROM cw WHERE t > 'n' ORDER BY k;
SELECT k FROM cw WHERE n * 2 > 0 ORDER BY k;
SELECT k FROM cw WHERE s IS NULL ORDER BY k;

-- A list of 9 or more values is hashed, also for types passed by reference.
SELECT k FROM cw WHERE i IN (-100000, 1, 2, 3, 4, 5, 6, 7, 8, 9) ORDER BY k;
SELECT k FROM cw WHERE i NOT IN (-100000, 1, 2, 3, 4, 5, 6, 7, 8, 9) ORDER BY k;
SELECT k FROM cw WHERE i NOT IN (1, 2, 3, 4, 5, 6, 7, 8, 9, NULL) ORDER BY k;
SELECT k FROM cw WHERE t IN ('neg', 'pos', 'a', 'b', 'c', 'd', 'e', 'f', 'g') ORDER BY k;
SELECT k FROM cw WHERE n IN (-1.5, 1.5, 2, 3, 4, 5, 6, 7, 8) ORDER BY k;

-- CASE, and AND, OR and NOT with NULLs. Each AND-ed clause is pushed down on its own.
SELECT k FROM cw WHERE CASE WHEN i < 0 THEN -i ELSE i END > 50000 ORDER BY k;
EXPLAIN (COSTS OFF) SELECT k FROM cw WHERE a > 0 AND b > 1;
SELECT k FROM cw WHERE a > 0 AND b > 1 ORDER BY k;
SELECT k FROM cw WHERE a > 1 OR b > 0 ORDER BY k;
SELECT k FROM cw WHERE NOT (a > 1) ORDER BY k;

-- A value that UPDATE changes is stored apart from the rest of the row.
UPDATE cw SET i = -7 WHERE k = 3;
SELECT k FROM cw WHERE i + 0 < -5 ORDER BY k;

-- A column that ALTER TABLE adds gives the existing rows its default, which is not stored with
-- them.
ALTER TABLE cw ADD COLUMN m int DEFAULT -3;
SELECT k FROM cw WHERE m + 0 < 0 ORDER BY k;

-- Key columns, ascending and descending, are decoded from the key. The + 0 keeps each clause out
-- of the index condition.
CREATE TABLE cw_key (s smallint, i int, f8 float8, PRIMARY KEY (s DESC, i ASC, f8 DESC));
INSERT INTO cw_key VALUES (-2, -100000, -2.5), (2, 100000, 2.5), (0, 0, 0);
EXPLAIN (COSTS OFF) SELECT s FROM cw_key WHERE s + 0 < 0;
SELECT s FROM cw_key WHERE s + 0 < 0 ORDER BY s;
SELECT i FROM cw_key WHERE i + 0 < 0 ORDER BY i;
SELECT f8 FROM cw_key WHERE f8 + 0 < 0 ORDER BY f8;
DROP TABLE cw_key;
