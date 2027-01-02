-- Test: utility statements prepared with the extended query protocol are
-- counted on every execution, not only the first.
CREATE EXTENSION pg_stat_statements;

SET pg_stat_statements.track_utility = TRUE;

SELECT pg_stat_statements_reset() IS NOT NULL AS t;
BEGIN \parse begin_stmt
COMMIT \parse commit_stmt
ROLLBACK \parse rollback_stmt
\bind_named begin_stmt \g
\bind_named commit_stmt \g
\bind_named begin_stmt \g
\bind_named commit_stmt \g
\bind_named begin_stmt \g
\bind_named commit_stmt \g
\bind_named begin_stmt \g
\bind_named rollback_stmt \g
\bind_named begin_stmt \g
\bind_named rollback_stmt \g

-- Each statement should show one call per execution.
SELECT calls, query FROM pg_stat_statements
  WHERE query IN ('BEGIN', 'COMMIT', 'ROLLBACK')
  ORDER BY query COLLATE "C";

DROP EXTENSION pg_stat_statements;
