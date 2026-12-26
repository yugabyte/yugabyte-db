--
-- WHERE clauses that DocDB compiles with the Postgres interpreter, the default with
-- ysql_docdb_pg_compiled_exprs on. yb.orig.tree_walk_where runs the same queries with it off.
-- Only the three pushed-down queries that divide by zero give different results there.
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

-- Row 1 has a NULL a and a zero b. Postgres evaluates every argument of a strict function before
-- it checks for NULL, so 10 / b raises an error.
EXPLAIN (COSTS OFF) SELECT k FROM cw WHERE a + 10 / b > 0;
SELECT k FROM cw WHERE a + 10 / b > 0 ORDER BY k;

-- Postgres evaluates the scalar side of an array operator before the array, even when the array
-- is NULL or empty.
EXPLAIN (COSTS OFF) SELECT k FROM cw WHERE 10 / b = ANY (NULL::int[]);
SELECT k FROM cw WHERE 10 / b = ANY (NULL::int[]) ORDER BY k;
SELECT k FROM cw WHERE 10 / b = ANY ('{}'::int[]) ORDER BY k;

-- Postgres gives the same errors when it evaluates the clause itself.
SET yb_enable_expression_pushdown = off;
EXPLAIN (COSTS OFF) SELECT k FROM cw WHERE a + 10 / b > 0;
SELECT k FROM cw WHERE a + 10 / b > 0 ORDER BY k;
SELECT k FROM cw WHERE 10 / b = ANY (NULL::int[]) ORDER BY k;
SELECT k FROM cw WHERE 10 / b = ANY ('{}'::int[]) ORDER BY k;
RESET yb_enable_expression_pushdown;

DROP TABLE cw;
