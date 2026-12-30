--
-- WHERE clauses that DocDB compiles with the Postgres interpreter. This is the default, with
-- ysql_docdb_pg_compiled_exprs on. yb.orig.pushdown_where_tree_walk runs the same shared queries
-- with it off. Only the queries below that divide by zero give different results there.
--
\getenv abs_srcdir PG_ABS_SRCDIR
\set pushdown_where_queries :abs_srcdir '/yb_commands/pushdown_where_queries.sql'
\i :pushdown_where_queries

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

-- A clause on an index expression can read an index column that the request does not list
-- (#22241). DocDB reports it with an error, in both orders of the index columns. The tree walk
-- cannot read that column either, so this file alone runs these queries.
CREATE TABLE tx (k int PRIMARY KEY, s text);
INSERT INTO tx SELECT g, g::text FROM generate_series(1, 20) g;
CREATE INDEX tx_s_lower ON tx (s ASC, lower(s) ASC);
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(tx tx_s_lower) */
SELECT count(*) FROM tx WHERE lower(s) LIKE '%1';
/*+ IndexOnlyScan(tx tx_s_lower) */ SELECT count(*) FROM tx WHERE lower(s) LIKE '%1';
DROP INDEX tx_s_lower;
CREATE INDEX tx_lower_s ON tx (lower(s) ASC, s ASC);
EXPLAIN (COSTS OFF) /*+ IndexOnlyScan(tx tx_lower_s) */
SELECT count(*) FROM tx WHERE lower(s) LIKE '%1';
/*+ IndexOnlyScan(tx tx_lower_s) */ SELECT count(*) FROM tx WHERE lower(s) LIKE '%1';
DROP TABLE tx;
