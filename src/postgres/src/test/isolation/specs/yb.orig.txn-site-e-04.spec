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


# case: id=G-8-3 kind=19 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: DDL-1  expect: DO retried cleanly (n1 exists once, rows 0 = 1, 1 = 21) or fails cleanly; never 'already exists'
permutation b_begin b_upd1 a_begin a_one a_doddl b_c a_cntn1 a_c r_sel r_n
