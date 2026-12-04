# Known failures: site-derived YSQL transaction cases that YB gets wrong today, not reported on
# GitHub yet (new); family G (retry gates). The expected output is PostgreSQL 17's correct answer,
# so this test fails on YB until the issues below are fixed. When a case passes, move it back to
# its source spec (yb.orig.txn-site-<source>) and drop its known-failure line.
#
# Cases (source, issue):
#   G-11-5 (E-03, new), G-11-5 (E-04, new).
#
# The cases come from several source specs. Each source's setup runs in its own schema (src_e03,
# src_e04), which its sessions use as search_path. Sessions and steps from E-04 carry the source as
# a suffix (step a_c of E-04 is a_c_e04 here); the case comments keep the original names.

setup { CREATE SCHEMA IF NOT EXISTS src_e03; SET search_path = src_e03; }

setup
{
  DROP TABLE IF EXISTS t, lg, cd, p, t2s, n1, n3, n4, nt CASCADE;
  DROP FUNCTION IF EXISTS gate(int), t_noop(), f_ddl(), f_ddl2();
  DROP PROCEDURE IF EXISTS p_commit(), p_rb(), p_sql();
  DO $$ BEGIN
    EXECUTE 'CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))';
  EXCEPTION WHEN syntax_error THEN
    CREATE TABLE t (k int PRIMARY KEY, v int);
  END $$;
  INSERT INTO t VALUES (0, 0), (1, 10), (2, 20), (3, 30);
  CREATE FUNCTION t_noop() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NEW; END $$;
  CREATE TRIGGER t_b BEFORE UPDATE ON t FOR EACH ROW EXECUTE FUNCTION t_noop();
  CREATE TABLE lg (note text);
  CREATE TABLE t2s (k int PRIMARY KEY);
  CREATE TABLE p (k int PRIMARY KEY);
  INSERT INTO p VALUES (1), (2);
  CREATE TABLE cd (k int PRIMARY KEY, pk int REFERENCES p DEFERRABLE INITIALLY DEFERRED);
  CREATE FUNCTION gate(int) RETURNS bool LANGUAGE plpgsql STABLE AS $$
  BEGIN
    PERFORM pg_advisory_lock_shared($1);
    PERFORM pg_advisory_unlock_shared($1);
    RETURN true;
  END $$;
  CREATE PROCEDURE p_commit() LANGUAGE plpgsql AS $$
  BEGIN
    INSERT INTO lg VALUES ('part1');
    COMMIT;
    UPDATE t SET v = v + 1 WHERE k IN (0, 1);
  END $$;
  CREATE PROCEDURE p_rb() LANGUAGE plpgsql AS $$
  BEGIN
    INSERT INTO lg VALUES ('x');
    ROLLBACK;
    INSERT INTO lg VALUES ('y');
    UPDATE t SET v = v + 1 WHERE k IN (0, 1);
  END $$;
  CREATE PROCEDURE p_sql() LANGUAGE sql AS $$
    ANALYZE t2s;
    UPDATE t SET v = v + 1 WHERE k IN (0, 1) AND gate(k);
  $$;
  CREATE FUNCTION f_ddl() RETURNS int LANGUAGE plpgsql AS $$
  BEGIN
    CREATE TABLE n3 (k int);
    UPDATE t SET v = v + 1 WHERE k IN (0, 1) AND gate(k);
    RETURN 1;
  END $$;
  CREATE FUNCTION f_ddl2() RETURNS int LANGUAGE plpgsql AS $$
  BEGIN
    CREATE TABLE n4 (k int);
    UPDATE t SET v = v + 1 WHERE k IN (0, 1);
    RETURN 1;
  END $$;
  DO $$ BEGIN
    EXECUTE 'SELECT pg_stat_statements_reset(0, (SELECT oid FROM pg_database WHERE datname = current_database()), 0)';
  EXCEPTION WHEN undefined_function THEN NULL;
  END $$;
}

setup { CREATE SCHEMA IF NOT EXISTS src_e04; SET search_path = src_e04; }

setup
{
  DROP PROCEDURE IF EXISTS p_sqlc();
  DROP TABLE IF EXISTS t, n1 CASCADE;
  DROP FUNCTION IF EXISTS t_noop(), gate(int);
  DO $$ BEGIN
    EXECUTE 'CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))';
  EXCEPTION WHEN syntax_error THEN
    CREATE TABLE t (k int PRIMARY KEY, v int);
  END $$;
  INSERT INTO t VALUES (0, 0), (1, 10), (2, 20), (3, 30);
  CREATE FUNCTION t_noop() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NEW; END $$;
  CREATE TRIGGER t_b BEFORE UPDATE ON t FOR EACH ROW EXECUTE FUNCTION t_noop();
  CREATE FUNCTION gate(int) RETURNS bool LANGUAGE plpgsql STABLE AS $$
  BEGIN
    PERFORM pg_advisory_lock_shared($1);
    PERFORM pg_advisory_unlock_shared($1);
    RETURN true;
  END $$;
}

teardown
{
  SET search_path = src_e03;
  DROP TABLE IF EXISTS t, lg, cd, p, t2s, n1, n3, n4, nt CASCADE;
  DROP FUNCTION IF EXISTS gate(int), t_noop(), f_ddl(), f_ddl2();
  DROP PROCEDURE IF EXISTS p_commit(), p_rb(), p_sql();
  SET search_path = src_e04;
  DROP PROCEDURE IF EXISTS p_sqlc();
  DROP TABLE IF EXISTS t, n1 CASCADE;
  DROP FUNCTION IF EXISTS t_noop(), gate(int);
}

session b
setup          { SET lock_timeout = '30s'; SET search_path = src_e03; }
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_gate0   { SELECT pg_advisory_xact_lock(0); }
step b_upd1    { UPDATE t SET v = v + 10 WHERE k = 1; }
step b_c       { COMMIT; }

session x
setup          { SET lock_timeout = '30s'; SET default_transaction_isolation = 'repeatable read';
                 DO $$ BEGIN PERFORM set_config('yb_extra_commands_to_retry', 'CALL', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
  SET search_path = src_e03;
}
step x_callsql { CALL p_sql(); }

session r
setup { SET search_path = src_e03; }
step r_sel     { SELECT * FROM t ORDER BY k; }
step r_retries {
  DO $$ DECLARE r record; BEGIN
    FOR r IN EXECUTE 'SELECT query, total_retries FROM pg_stat_statements WHERE dbid = (SELECT oid FROM pg_database WHERE datname = current_database()) AND total_retries > 0 ORDER BY query' LOOP
      RAISE NOTICE 'yb retried % x: %', r.total_retries, r.query;
    END LOOP;
  EXCEPTION WHEN undefined_table OR undefined_column THEN NULL;
  END $$;
}

session r_e04
setup { SET search_path = src_e04; }
step r_sel_e04     { SELECT * FROM t ORDER BY k; }

# G-11-5 re-stage: in E-03 the SQL procedure ran ANALYZE, which changes the
# catalog, so the G-14 gate refused the retry first. COPY ... TO does not
# change the catalog, so only the SPI-tracked proc gate could refuse it.
session x_e04
setup          { SET lock_timeout = '30s'; SET default_transaction_isolation = 'repeatable read';
                 DO $$ BEGIN PERFORM set_config('yb_extra_commands_to_retry', 'CALL', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
  SET search_path = src_e04;
}
step x_mk_e04      { CREATE OR REPLACE PROCEDURE p_sqlc() LANGUAGE sql AS $$
                   COPY (SELECT 1) TO '/dev/null';
                   UPDATE t SET v = v + 1 WHERE k IN (0, 1) AND gate(k);
                 $$; }
step x_call_e04    { CALL p_sqlc(); }

session g_e04
setup { SET search_path = src_e04; }
step g_begin_e04   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step g_gate0_e04   { SELECT pg_advisory_xact_lock(0); }
step g_upd1_e04    { UPDATE t SET v = v + 10 WHERE k = 1; }
step g_c_e04       { COMMIT; }

# known-failure: category=new issue=new family=G (retry gates)
# case: id=G-11-5 kind=15 other=P2 own=O0 timing=T2 level=RR shape=S1
# settings: config=yb_extra_commands_to_retry:CALL; context=autocommit
# checks: RET-6  expect: not retried (40001), same as a PL/pgSQL body
# YB: known failure new; PostgreSQL 17 gives 40001; YB gives E-04: CALL of LANGUAGE SQL proc that
#   ran COPY is retried; rows 0 = 1, 1 = 21 (both runs). E-03 (ANALYZE body): 40001 with
#   catalog-change note.
permutation b_begin b_gate0 b_upd1 x_callsql b_c r_sel r_retries

# known-failure: category=new issue=new family=G (retry gates)
# case: id=G-11-5 kind=15 other=P2 own=O0 timing=T2 level=RR shape=S1
# settings: config=yb_extra_commands_to_retry:CALL; context=autocommit
# checks: RET-6  expect: not retried (40001), same as a PL/pgSQL body that ran COPY
# YB: known failure new; PostgreSQL 17 gives 40001; YB gives E-04: CALL of LANGUAGE SQL proc that
#   ran COPY is retried; rows 0 = 1, 1 = 21 (both runs). E-03 (ANALYZE body): 40001 with
#   catalog-change note.
permutation x_mk_e04 g_begin_e04 g_gate0_e04 g_upd1_e04 x_call_e04 g_c_e04 r_sel_e04
