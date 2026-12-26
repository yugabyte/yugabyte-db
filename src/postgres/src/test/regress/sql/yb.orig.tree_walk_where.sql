--
-- WHERE clauses that DocDB evaluates by walking the expression tree, with
-- ysql_docdb_pg_compiled_exprs off. yb.orig.compiled_where runs the same queries with it on.
-- Only the three queries that divide by zero give different results there.
--
CREATE TABLE cw (k int PRIMARY KEY, a int, b int, s smallint, i int, l bigint, d date, f4 real,
                 f8 float8, ts timestamp, t text);
INSERT INTO cw VALUES
    (1, NULL, 0, -2, -100000, -5000000000, '1999-12-31', -1.5, -2.5, '1999-12-31 23:59:59', 'neg'),
    (2, 1, 1, 2, 100000, 5000000000, '2000-01-02', 1.5, 2.5, '2000-01-01 00:00:01', 'pos'),
    (3, 2, 2, 0, 0, 0, '2000-01-01', 0, 0, '2000-01-01 00:00:00', 'zero'),
    (4, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);

-- Negative values of the types that DocDB copies into the slot directly.
EXPLAIN (COSTS OFF) SELECT k FROM cw WHERE s < 0;
SELECT k FROM cw WHERE s < 0 ORDER BY k;
SELECT k FROM cw WHERE i < -1 ORDER BY k;
SELECT k FROM cw WHERE l < 0 ORDER BY k;
SELECT k FROM cw WHERE d < '2000-01-01' ORDER BY k;
SELECT k FROM cw WHERE f4 < -1 ORDER BY k;
SELECT k FROM cw WHERE f8 < -1 ORDER BY k;
SELECT k FROM cw WHERE ts < '2000-01-01' ORDER BY k;
SELECT k FROM cw WHERE s + i + 1 = -100001 ORDER BY k;

-- Text is converted into the slot, not copied.
SELECT k FROM cw WHERE t > 'n' ORDER BY k;
SELECT k FROM cw WHERE s IS NULL ORDER BY k;

-- A list of 9 or more values is hashed.
SELECT k FROM cw WHERE i IN (-100000, 1, 2, 3, 4, 5, 6, 7, 8, 9) ORDER BY k;
SELECT k FROM cw WHERE i NOT IN (-100000, 1, 2, 3, 4, 5, 6, 7, 8, 9) ORDER BY k;
SELECT k FROM cw WHERE i NOT IN (1, 2, 3, 4, 5, 6, 7, 8, 9, NULL) ORDER BY k;

-- Row 1 has a NULL a and a zero b. The tree walk stops at the NULL argument and drops the row.
-- Postgres evaluates 10 / b too and raises an error, see yb.orig.compiled_where.
EXPLAIN (COSTS OFF) SELECT k FROM cw WHERE a + 10 / b > 0;
SELECT k FROM cw WHERE a + 10 / b > 0 ORDER BY k;

-- The tree walk checks the array first, and drops every row when it is NULL or empty, without
-- evaluating 10 / b. Postgres evaluates 10 / b first and raises an error.
EXPLAIN (COSTS OFF) SELECT k FROM cw WHERE 10 / b = ANY (NULL::int[]);
SELECT k FROM cw WHERE 10 / b = ANY (NULL::int[]) ORDER BY k;
SELECT k FROM cw WHERE 10 / b = ANY ('{}'::int[]) ORDER BY k;

DROP TABLE cw;
