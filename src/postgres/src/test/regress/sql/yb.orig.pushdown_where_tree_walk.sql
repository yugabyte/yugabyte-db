--
-- WHERE clauses that DocDB evaluates by walking the expression tree, with
-- ysql_docdb_pg_compiled_exprs off. yb.orig.pushdown_where_compiled runs the same shared queries
-- with it on. Only the queries below that divide by zero give different results there.
--
\getenv abs_srcdir PG_ABS_SRCDIR
\set pushdown_where_queries :abs_srcdir '/yb_commands/pushdown_where_queries.sql'
\i :pushdown_where_queries

-- Row 1 has a NULL a and a zero b. The tree walk stops at the NULL argument and drops the row.
-- Postgres evaluates 10 / b too and raises an error, see yb.orig.pushdown_where_compiled.
EXPLAIN (COSTS OFF) SELECT k FROM cw WHERE a + 10 / b > 0;
SELECT k FROM cw WHERE a + 10 / b > 0 ORDER BY k;

-- The tree walk checks the array first, and drops every row when it is NULL or empty, without
-- evaluating 10 / b. Postgres evaluates 10 / b first and raises an error.
EXPLAIN (COSTS OFF) SELECT k FROM cw WHERE 10 / b = ANY (NULL::int[]);
SELECT k FROM cw WHERE 10 / b = ANY (NULL::int[]) ORDER BY k;
SELECT k FROM cw WHERE 10 / b = ANY ('{}'::int[]) ORDER BY k;

DROP TABLE cw;
