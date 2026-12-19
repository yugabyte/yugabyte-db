# Known failures: site-derived YSQL transaction cases that YB gets wrong today, reported on GitHub;
# family R (retry). The expected output is PostgreSQL 17's correct answer, so this test fails on YB
# until the issues below are fixed. When a case passes, move it back to its source spec
# (yb.orig.txn-site-<source>) and drop its known-failure line.
#
# Cases (source, issue):
#   R-1-4 (E-02, #20731), R-1-5 (E-02, #36740).

setup
{
  DROP TABLE IF EXISTS t, tn, ta, tb, aud, c, p CASCADE;
  DROP SEQUENCE IF EXISTS sn;
  DROP FUNCTION IF EXISTS gate(int), f_others(), f_ser(), tn_trig(), ta_trig(), tb_trig(), t_noop();
  DO $$ BEGIN
    EXECUTE 'CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))';
  EXCEPTION WHEN syntax_error THEN
    CREATE TABLE t (k int PRIMARY KEY, v int);
  END $$;
  INSERT INTO t VALUES (0, 0), (1, 10), (2, 20), (3, 30);
  CREATE FUNCTION t_noop() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NEW; END $$;
  CREATE TRIGGER t_b BEFORE UPDATE ON t FOR EACH ROW EXECUTE FUNCTION t_noop();
  DO $$ BEGIN
    EXECUTE 'SELECT pg_stat_statements_reset(0, (SELECT oid FROM pg_database WHERE datname = current_database()), 0)';
  EXCEPTION WHEN undefined_function THEN NULL;
  END $$;
  CREATE TABLE tn (k int PRIMARY KEY, v int);
  INSERT INTO tn VALUES (1, 10);
  CREATE TABLE ta (k int PRIMARY KEY, v int);
  INSERT INTO ta VALUES (1, 10);
  CREATE TABLE tb (k int PRIMARY KEY, v int);
  INSERT INTO tb VALUES (1, 10);
  CREATE TABLE aud (note text);
  CREATE TABLE p (k int PRIMARY KEY);
  INSERT INTO p VALUES (1), (2);
  CREATE TABLE c (k int PRIMARY KEY, pk int REFERENCES p);
  CREATE SEQUENCE sn;
  CREATE FUNCTION gate(int) RETURNS bool LANGUAGE plpgsql STABLE AS $$
  BEGIN
    PERFORM pg_advisory_lock_shared($1);
    PERFORM pg_advisory_unlock_shared($1);
    RETURN true;
  END $$;
  CREATE FUNCTION tn_trig() RETURNS trigger LANGUAGE plpgsql AS $$
  BEGIN PERFORM pg_notify('ch', 'n' || nextval('sn')); RETURN NEW; END $$;
  CREATE TRIGGER tn_b BEFORE UPDATE ON tn FOR EACH ROW EXECUTE FUNCTION tn_trig();
  CREATE FUNCTION ta_trig() RETURNS trigger LANGUAGE plpgsql AS $$
  BEGIN INSERT INTO aud VALUES ('ta ' || NEW.k || ' ' || NEW.v); RETURN NULL; END $$;
  CREATE TRIGGER ta_a AFTER UPDATE ON ta FOR EACH ROW EXECUTE FUNCTION ta_trig();
  CREATE FUNCTION tb_trig() RETURNS trigger LANGUAGE plpgsql AS $$
  BEGIN PERFORM nextval('sn'); RETURN NEW; END $$;
  CREATE TRIGGER tb_b BEFORE UPDATE ON tb FOR EACH ROW EXECUTE FUNCTION tb_trig();
  CREATE FUNCTION f_others() RETURNS text LANGUAGE plpgsql AS $$
  BEGIN
    BEGIN
      UPDATE t SET v = v + 1 WHERE k = 1;
    EXCEPTION WHEN OTHERS THEN
      RETURN 'caught ' || SQLSTATE;
    END;
    RETURN 'ok';
  END $$;
  CREATE FUNCTION f_ser() RETURNS text LANGUAGE plpgsql AS $$
  BEGIN
    BEGIN
      UPDATE t SET v = v + 1 WHERE k = 1;
    EXCEPTION WHEN serialization_failure THEN
      RETURN 'caught 40001';
    END;
    RETURN 'ok';
  END $$;
}

teardown
{
  DROP TABLE IF EXISTS t, tn, ta, tb, aud, c, p CASCADE;
  DROP SEQUENCE IF EXISTS sn;
  DROP FUNCTION IF EXISTS gate(int), f_others(), f_ser(), tn_trig(), ta_trig(), tb_trig(), t_noop();
}

session b
setup          { SET lock_timeout = '30s';
                 DO $$ BEGIN PERFORM set_config('yb_explicit_row_locking_batch_size', '1', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_upd1    { UPDATE t SET v = v + 10 WHERE k = 1; }
step b_c       { COMMIT; }

session a
setup          { SET lock_timeout = '30s';
                 DO $$ BEGIN PERFORM set_config('yb_explicit_row_locking_batch_size', '1', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_rr      { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_one     { SELECT 1; }
step a_selall  { SELECT * FROM t ORDER BY k; }
step a_fothers { SELECT f_others(); }
step a_fser    { SELECT f_ser(); }
step a_c       { COMMIT; }

# r: reader.
session r
step r_sel     { SELECT * FROM t ORDER BY k; }
step r_retries {
  DO $$ DECLARE r record; BEGIN
    FOR r IN EXECUTE 'SELECT query, total_retries FROM pg_stat_statements WHERE dbid = (SELECT oid FROM pg_database WHERE datname = current_database()) AND total_retries > 0 ORDER BY query' LOOP
      RAISE NOTICE 'yb retried % x: %', r.total_retries, r.query;
    END LOOP;
  EXCEPTION WHEN undefined_table OR undefined_column THEN NULL;
  END $$;
}

# known-failure: category=gh issue=#20731 family=R (retry)
# case: id=R-1-4 kind=12 other=P2 own=O3 timing=T3 level=RC shape=S1
# settings: context=in-function
# checks: RC-2  expect: f_others returns 'ok' after the wait; row 1 = 21
# YB: known failure #20731; PostgreSQL 17 gives waits, returns 'ok'; row 1 = 21; YB gives f_others
#   returns 'caught YB003'; row 1 = 20 (both runs).
permutation b_begin b_upd1 a_begin a_one a_fothers b_c a_c r_sel r_retries

# known-failure: category=gh issue=#36740 family=R (retry)
# case: id=R-1-5 kind=12 other=P2 own=O3 timing=T3 level=RR shape=S1
# settings: context=later
# checks: ERR-2  expect: f_ser returns 'caught 40001' after the wait; row 1 = 20
# YB: known failure #36740; PostgreSQL 17 gives handler catches 40001, returns 'caught 40001'; YB
#   gives 40001 escapes WHEN serialization_failure handler.
permutation a_rr a_selall b_begin b_upd1 a_fser b_c a_c r_sel r_retries
