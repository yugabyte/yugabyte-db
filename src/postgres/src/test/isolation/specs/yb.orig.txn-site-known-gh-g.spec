# Known failures: site-derived YSQL transaction cases that YB gets wrong today, reported on GitHub;
# family G (retry gates). The expected output is PostgreSQL 17's correct answer, so this test fails
# on YB until the issues below are fixed. When a case passes, move it back to its source spec
# (yb.orig.txn-site-<source>) and drop its known-failure line.
#
# Cases (source, issue):
#   G-12-1 (E-03, #37420), G-13-1 (E-03, #32062, owner to decide), G-14-2 (E-03, #37930, owner to
#   decide).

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

teardown
{
  DROP TABLE IF EXISTS t, lg, cd, p, t2s, n1, n3, n4, nt CASCADE;
  DROP FUNCTION IF EXISTS gate(int), t_noop(), f_ddl(), f_ddl2();
  DROP PROCEDURE IF EXISTS p_commit(), p_rb(), p_sql();
}

session b
setup          { SET lock_timeout = '30s'; }
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_upd1    { UPDATE t SET v = v + 10 WHERE k = 1; }
step b_c       { COMMIT; }

# a: READ COMMITTED (session default).
session a
setup          { SET lock_timeout = '30s'; }
step a_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_upd1    { UPDATE t SET v = v + 1 WHERE k = 1; }
step a_decl    { DECLARE cur CURSOR FOR SELECT * FROM t ORDER BY k FOR UPDATE; }
step a_fetch   { FETCH 1 FROM cur; }
step a_newtab  { CREATE TABLE nt (k int PRIMARY KEY); }
step a_insnew  { INSERT INTO nt VALUES (1); }
step a_fddl2   { SELECT f_ddl2(); }
step a_c       { COMMIT; }

session r
step r_sel     { SELECT * FROM t ORDER BY k; }
step r_n       { SELECT relname FROM pg_class WHERE relname IN ('n1', 'n3', 'n4', 'nt') ORDER BY relname; }
step r_retries {
  DO $$ DECLARE r record; BEGIN
    FOR r IN EXECUTE 'SELECT query, total_retries FROM pg_stat_statements WHERE dbid = (SELECT oid FROM pg_database WHERE datname = current_database()) AND total_retries > 0 ORDER BY query' LOOP
      RAISE NOTICE 'yb retried % x: %', r.total_retries, r.query;
    END LOOP;
  EXCEPTION WHEN undefined_table OR undefined_column THEN NULL;
  END $$;
}

# known-failure: category=gh issue=#37420 family=G (retry gates)
# case: id=G-12-1 kind=24 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: RET-10  expect: FETCHes return rows 0, 1 (v=20), 2, 3 once each
# YB: known failure #37420; PostgreSQL 17 gives FETCH returns rows 1 (v=20), 2, 3 once; YB gives
#   second FETCH: ERROR portal "cur" cannot be run; txn aborted (both runs).
permutation a_begin a_decl a_fetch b_begin b_upd1 a_fetch b_c a_fetch a_fetch a_c r_sel r_retries

# known-failure: category=gh issue=#32062 family=G (retry gates) owner-to-decide
# case: id=G-13-1 kind=3 other=P2 own=O1 timing=T3 level=RC shape=S1
# settings: context=later
# checks: RC-3  expect: owner to decide; code gives 40001 with the skipped-intents note. PG17: waits, applies.
# YB: known failure #32062; PostgreSQL 17 gives waits; applies; YB gives 40001 'we have skipped
#   intents write'.
permutation b_begin b_upd1 a_begin a_newtab a_insnew a_upd1 b_c a_c r_sel r_n r_retries

# known-failure: category=gh issue=#37930 family=G (retry gates) owner-to-decide
# case: id=G-14-2 kind=19 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=autocommit
# checks: RC-3  expect: owner to decide; code gives 40001 with the catalog note. PG17: waits, applies.
# YB: known failure #37930; PostgreSQL 17 gives waits; applies; YB gives 40001 catalog-change
#   note; n4 absent.
permutation b_begin b_upd1 a_fddl2 b_c r_sel r_n r_retries
