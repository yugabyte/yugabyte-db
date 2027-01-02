# Known failures: site-derived YSQL transaction cases that YB gets wrong today, not reported on
# GitHub yet (new); family W (write buffering). The expected output is PostgreSQL 17's correct
# answer, so this test fails on YB until the issues below are fixed. When a case passes, move it
# back to its source spec (yb.orig.txn-site-<source>) and drop its known-failure line.
#
# Cases (source, issue):
#   W-9-5 (D-03, BUG-4).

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
step a_copy     { COPY tc FROM PROGRAM 'seq 1 6'; }
step a_showtc   { SELECT k FROM tc ORDER BY k; }

session b
setup { SET statement_timeout = '20s'; SET lock_timeout = '20s'; }
step b_begin    { BEGIN; }
step b_tcins5   { INSERT INTO tc VALUES (5); }
step b_commit   { COMMIT; }

# known-failure: category=new issue=BUG-4 family=W (write buffering)
# case: id=W-9-5 kind=20 other=P1 own=O0 timing=T3 level=RC shape=S2
# settings: context=autocommit; yb_default_copy_from_rows_per_transaction=2 (COPY FROM PROGRAM instead of STDIN)
# checks: INT-12  expect: the batch holding key 5 waits, then 23505 after b commits; earlier batches stay committed (DEV-9); PG17 keeps none
# YB: known failure BUG-4; PostgreSQL 17 gives waits, then 23505; no rows; YB gives waits, then
#   40001 (retries not possible for COPY); rows 1-4 kept (both runs).
permutation b_begin b_tcins5 a_copy b_commit a_showtc
