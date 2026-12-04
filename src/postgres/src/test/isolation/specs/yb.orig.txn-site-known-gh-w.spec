# Known failures: site-derived YSQL transaction cases that YB gets wrong today, reported on GitHub;
# family W (write buffering). The expected output is PostgreSQL 17's correct answer, so this test
# fails on YB until the issues below are fixed. When a case passes, move it back to its source spec
# (yb.orig.txn-site-<source>) and drop its known-failure line.
#
# Cases (source, issue):
#   W-23-6 (D-03, #37970, flaky).

setup
{
  DROP TABLE IF EXISTS t, c, cd, p, tc CASCADE;
  DROP SEQUENCE IF EXISTS s;
  DROP FUNCTION IF EXISTS gate(int) CASCADE;
  DO $$BEGIN
    EXECUTE 'CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))';
  EXCEPTION WHEN syntax_error THEN
    CREATE TABLE t (k int PRIMARY KEY, v int);
  END$$;
  INSERT INTO t VALUES (1, 0), (2, 0), (3, 0), (4, 0), (6, 0);
  CREATE TABLE p (k int PRIMARY KEY, v int);
  INSERT INTO p SELECT g, 0 FROM generate_series(1, 6) g;
  CREATE TABLE c (k int PRIMARY KEY, p int REFERENCES p);
  CREATE TABLE cd (k int PRIMARY KEY, p int REFERENCES p DEFERRABLE INITIALLY DEFERRED);
  CREATE TABLE tc (k int PRIMARY KEY);
  CREATE SEQUENCE s;
  CREATE FUNCTION gate(int) RETURNS bool LANGUAGE plpgsql VOLATILE AS
  $$BEGIN PERFORM pg_advisory_lock_shared($1); PERFORM pg_advisory_unlock_shared($1); RETURN true; END$$;
}

teardown
{
  DROP TABLE IF EXISTS t, c, cd, p, tc CASCADE;
  DROP SEQUENCE IF EXISTS s;
  DROP FUNCTION IF EXISTS gate(int) CASCADE;
}

session a
setup
{
  SET statement_timeout = '20s';
  SET lock_timeout = '20s';
  DO $$BEGIN PERFORM set_config('yb_insert_on_conflict_read_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END$$;
  DO $$BEGIN PERFORM set_config('ysql_session_max_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END$$;
  DO $$BEGIN PERFORM set_config('yb_fk_references_cache_limit', '0', false); EXCEPTION WHEN undefined_object THEN NULL; END$$;
  DO $$BEGIN PERFORM set_config('yb_default_copy_from_rows_per_transaction', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END$$;
}
step a_begin    { BEGIN; }
step a_cdins    { INSERT INTO cd SELECT g, g FROM generate_series(1, 6) g; }
step a_commit   { COMMIT; }
step a_showcd   { SELECT k, p FROM cd ORDER BY k; }
step a_showp    { SELECT k, v FROM p ORDER BY k; }

session b
setup { SET statement_timeout = '20s'; SET lock_timeout = '20s'; }
step b_begin    { BEGIN; }
step b_pdel5    { DELETE FROM p WHERE k = 5; }
step b_commit   { COMMIT; }

# known-failure: category=gh issue=#37970 family=W (write buffering) flaky
# case: id=W-23-6 kind=10 other=P4 own=O0 timing=T3 level=RC shape=S2
# checks: INT-4  expect: COMMIT waits, then 23503; whole transaction rolled back
# YB: known failure #37970 (flaky); PostgreSQL 17 gives COMMIT waits, then 23503; YB gives yb1:
#   COMMIT 40001 (retries not possible for COMMIT); yb2: 23503.
permutation a_begin a_cdins b_begin b_pdel5 a_commit b_commit a_showcd a_showp
