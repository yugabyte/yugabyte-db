# Site-derived YSQL transaction tests, group E: commit, abort and query-layer retry (C, R and G
# sites). Each case was derived from a code site (the branch it must reach and the rule it checks
# are in its 'case:' / 'checks:' lines) and was validated on PostgreSQL 17 first; source
# E-04.spec. The expected output records today's YB behaviour, including known failures and
# deviations, which are marked with 'YB:' comments.
#
# Group E, spec 04: re-stages.
# G-8-3: the first staging inserted into the new table inside the DO block,
# which made the write skip intents, so G-13 refused the retry before G-8's
# branch mattered. This one only creates the table, then conflicts.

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
  DROP PROCEDURE IF EXISTS p_sqlc();
  DROP TABLE IF EXISTS t, n1 CASCADE;
  DROP FUNCTION IF EXISTS t_noop(), gate(int);
}

session b
setup          { SET lock_timeout = '30s'; }
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_upd1    { UPDATE t SET v = v + 10 WHERE k = 1; }
step b_c       { COMMIT; }

session a
setup          { SET lock_timeout = '30s'; }
step a_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_one     { SELECT 1; }
step a_doddl   { DO $$ BEGIN CREATE TABLE n1 (k int); UPDATE t SET v = v + 1 WHERE k IN (0, 1); END $$; }
step a_cntn1   { SELECT count(*) AS n1_rows FROM n1; }
step a_c       { COMMIT; }

session r
step r_sel     { SELECT * FROM t ORDER BY k; }
step r_n       { SELECT relname FROM pg_class WHERE relname = 'n1'; }

# G-11-5 re-stage: in E-03 the SQL procedure ran ANALYZE, which changes the
# catalog, so the G-14 gate refused the retry first. COPY ... TO does not
# change the catalog, so only the SPI-tracked proc gate could refuse it.
session x
setup          { SET lock_timeout = '30s'; SET default_transaction_isolation = 'repeatable read';
                 DO $$ BEGIN PERFORM set_config('yb_extra_commands_to_retry', 'CALL', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step x_mk      { CREATE OR REPLACE PROCEDURE p_sqlc() LANGUAGE sql AS $$
                   COPY (SELECT 1) TO '/dev/null';
                   UPDATE t SET v = v + 1 WHERE k IN (0, 1) AND gate(k);
                 $$; }
step x_call    { CALL p_sqlc(); }

session g
step g_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step g_gate0   { SELECT pg_advisory_xact_lock(0); }
step g_upd1    { UPDATE t SET v = v + 10 WHERE k = 1; }
step g_c       { COMMIT; }

# case: id=G-8-3 kind=19 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: DDL-1  expect: DO retried cleanly (n1 exists once, rows 0 = 1, 1 = 21) or fails cleanly; never 'already exists'
permutation b_begin b_upd1 a_begin a_one a_doddl b_c a_cntn1 a_c r_sel r_n

# case: id=G-11-5 kind=15 other=P2 own=O0 timing=T2 level=RR shape=S1
# settings: config=yb_extra_commands_to_retry:CALL; context=autocommit
# checks: RET-6  expect: not retried (40001), same as a PL/pgSQL body that ran COPY
# YB: known failure new; PostgreSQL 17 gives 40001; YB gives E-04: CALL of LANGUAGE SQL proc that
#   ran COPY is retried; rows 0 = 1, 1 = 21 (both runs). E-03 (ANALYZE body): 40001 with
#   catalog-change note.
permutation x_mk g_begin g_gate0 g_upd1 x_call g_c r_sel
