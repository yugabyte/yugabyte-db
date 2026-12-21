-- Tests for DDLs that run other statements nested beneath them.
CALL TEST_reset();
SELECT yb_xcluster_ddl_replication.get_replication_role();

-- REFRESH MATERIALIZED VIEW CONCURRENTLY internally runs utility statements
-- (e.g., CREATE TEMP TABLE, DROP TABLE) via SPI.  Only the REFRESH itself
-- should be captured, with its full query text; the internal statements must
-- not be captured or clear the captured text.
CREATE TABLE base_tbl (id INT PRIMARY KEY, v TEXT);
CREATE MATERIALIZED VIEW mv AS SELECT * FROM base_tbl;
CREATE UNIQUE INDEX mv_idx ON mv (id);
REFRESH MATERIALIZED VIEW CONCURRENTLY mv;

SELECT yb_data FROM public.TEST_filtered_ddl_queue() ORDER BY ddl_end_time;
select * from TEST_verify_replicated_ddls();

CALL TEST_reset();

-- DDLs run from inside DO blocks and procedures are real user DDLs; each is
-- captured with its own query text.
DO $$
BEGIN
  CREATE TABLE do_tbl1 (id INT);
  CREATE TABLE do_tbl2 (id INT);
END $$;

CREATE PROCEDURE create_tables() LANGUAGE plpgsql AS $$
BEGIN
  CREATE TABLE proc_tbl (id INT);
  CREATE INDEX proc_idx ON proc_tbl (id);
END $$;
CALL create_tables();

-- REFRESH MATERIALIZED VIEW CONCURRENTLY run from inside a procedure.  The
-- REFRESH is captured; its internal statements are still ignored.
CREATE PROCEDURE refresh_mv() LANGUAGE plpgsql AS $$
BEGIN
  REFRESH MATERIALIZED VIEW CONCURRENTLY mv;
END $$;
CALL refresh_mv();

SELECT yb_data FROM public.TEST_filtered_ddl_queue() ORDER BY ddl_end_time;
select * from TEST_verify_replicated_ddls();

CALL TEST_reset();

-- Extension DDLs are captured as a single statement; the member DDLs that the
-- extension script runs are not captured separately.
CREATE EXTENSION pgcrypto;
DROP EXTENSION pgcrypto;

-- Same when the extension DDL itself is nested inside a DO block.
DO $$
BEGIN
  CREATE EXTENSION pgcrypto;
END $$;
DROP EXTENSION pgcrypto;

SELECT yb_data FROM public.TEST_filtered_ddl_queue() ORDER BY ddl_end_time;
select * from TEST_verify_replicated_ddls();

CALL TEST_reset();

-- CREATE TABLE AS that references PL/pgSQL variables is rejected: the target
-- re-parses the query text without the variable values.
CREATE TABLE ctas_base (k INT, v TEXT);
DO $$
#variable_conflict use_variable
DECLARE
  v BIGINT := 1;
BEGIN
  CREATE TABLE ctas_shadow AS SELECT k, v FROM ctas_base;
END $$;

DO $$
DECLARE
  x INT := 1;
BEGIN
  CREATE TABLE ctas_var AS SELECT k, x AS v FROM ctas_base;
END $$;

DO $$
DECLARE
  x INT := 1;
BEGIN
  EXECUTE 'CREATE TABLE ctas_using AS SELECT k, $1 AS v FROM ctas_base' USING x;
END $$;

-- So are $n function parameters, also in the SELECT INTO form.
CREATE FUNCTION ctas_sql_fn(INT) RETURNS VOID LANGUAGE SQL AS
  'CREATE TABLE ctas_sql_param AS SELECT k, $1 AS v FROM ctas_base';
SELECT ctas_sql_fn(1);
CREATE FUNCTION ctas_sql_into_fn(INT) RETURNS VOID LANGUAGE SQL AS
  'SELECT k, $1 AS v INTO ctas_sql_into FROM ctas_base';
SELECT ctas_sql_into_fn(1);
CREATE FUNCTION ctas_plpgsql_fn(INT) RETURNS VOID LANGUAGE plpgsql AS $$
BEGIN
  CREATE TABLE ctas_plpgsql_param AS SELECT k, $1 AS v FROM ctas_base;
END $$;
SELECT ctas_plpgsql_fn(1);

-- SQL prepared statements are rejected: the target has no CREATE TABLE AS
-- EXECUTE's prepared statement, and an EXECUTE of a prepared SELECT INTO
-- captures the PREPARE text.
PREPARE ctas_select AS SELECT k, v FROM ctas_base;
CREATE TABLE IF NOT EXISTS ctas_execute AS EXECUTE ctas_select;
PREPARE ctas_select_into AS SELECT k, v INTO ctas_prepared_into FROM ctas_base;
EXECUTE ctas_select_into;

-- With a temporary target table, CREATE TABLE AS with variables or a prepared
-- statement is allowed: temporary tables are not replicated.
DO $$
DECLARE
  x INT := 1;
BEGIN
  CREATE TEMP TABLE ctas_temp AS SELECT k, x AS v FROM ctas_base;
  CREATE TABLE pg_temp.ctas_pg_temp AS SELECT k, x AS v FROM ctas_base;
  PERFORM set_config('search_path', 'pg_temp, public', true);
  CREATE TABLE ctas_temp_path AS SELECT k, x AS v FROM ctas_base;
END $$;
CREATE TEMP TABLE IF NOT EXISTS ctas_execute_temp AS EXECUTE ctas_select;
PREPARE ctas_select_into_temp AS
  SELECT k, v INTO TEMP ctas_prepared_into_temp FROM ctas_base;
EXECUTE ctas_select_into_temp;
DEALLOCATE ALL;

-- Without parameters, CREATE TABLE AS in a DO block is still replicated, and
-- so is one whose values are inlined with EXECUTE format().
DO $$
DECLARE
  x BIGINT := 1;
BEGIN
  CREATE TABLE ctas_noparam AS SELECT k, v FROM ctas_base;
  EXECUTE format('CREATE TABLE ctas_format AS SELECT k, %L::BIGINT AS v '
                 'FROM ctas_base', x);
END $$;

SELECT yb_data FROM public.TEST_filtered_ddl_queue() ORDER BY ddl_end_time;
select * from TEST_verify_replicated_ddls();
