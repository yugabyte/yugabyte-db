# Known failures: site-derived YSQL transaction cases that YB gets wrong today, reported on GitHub;
# family F (single-shard fast path). The expected output is PostgreSQL 17's correct answer, so this
# test fails on YB until the issues below are fixed. When a case passes, move it back to its source
# spec (yb.orig.txn-site-<source>) and drop its known-failure line.
#
# Cases (source, issue):
#   F-14-3 (F-02, #26752), F-19-1 (F-02, #38938).

setup
{
  DROP TABLE IF EXISTS t, tp, tu CASCADE;
}

setup
{
  DROP FUNCTION IF EXISTS gate(int);
}

setup
{
  CREATE TABLE t (k int PRIMARY KEY, v int);
}

setup
{
  INSERT INTO t VALUES (1, 1);
}

setup
{
  CREATE TABLE tp (k int PRIMARY KEY, v int) PARTITION BY RANGE (k);
}

setup
{
  CREATE TABLE tp1 PARTITION OF tp FOR VALUES FROM (0) TO (100);
}

setup
{
  CREATE TABLE tu (k int PRIMARY KEY, v int UNIQUE);
}

setup
{
  CREATE FUNCTION gate(int) RETURNS bool LANGUAGE plpgsql VOLATILE AS $$
  BEGIN
    PERFORM pg_advisory_lock_shared($1);
    PERFORM pg_advisory_unlock_shared($1);
    RETURN true;
  END $$;
}

teardown
{
  DROP TABLE IF EXISTS t, tp, tu CASCADE;
  DROP FUNCTION IF EXISTS gate(int);
}

session a
setup
{
  RESET ALL;
  DEALLOCATE ALL;
  SET statement_timeout = '20s';
  SET lock_timeout = '20s';
  PREPARE p_ins(int, int) AS INSERT INTO t VALUES ($1, $2);
}
step a_rr      { SET default_transaction_isolation = 'repeatable read'; }
step a_ntx     { DO $$ BEGIN PERFORM set_config('yb_disable_transactional_writes', 'on', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_insu    { INSERT INTO tu VALUES (6, 50); }
step a_do19    { DO $$ BEGIN PERFORM count(*) FROM t; PERFORM gate(0); EXECUTE 'EXECUTE p_ins(5, 5)'; END $$; }
step a_sel     { SELECT * FROM t ORDER BY k; }
step a_selu    { SELECT k, v FROM tu ORDER BY k; }
step a_selu_ix { SELECT k FROM tu WHERE v = 50; }
step a_selu_k6 { SELECT count(*) AS k6_rows FROM tu WHERE k = 6; }

session b
setup
{
  RESET ALL;
  SET statement_timeout = '20s';
  SET lock_timeout = '20s';
}
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_gate    { SELECT pg_advisory_xact_lock(0); }
step b_ins5    { INSERT INTO t VALUES (5, 55); }
step b_insu    { INSERT INTO tu VALUES (5, 50); }
step b_c       { COMMIT; }

# known-failure: category=gh issue=#26752 family=F (single-shard fast path)
# case: id=F-14-3 kind=4 other=P1 own=O0 timing=T3 level=RC shape=S1
# settings: config=yb_disable_transactional_writes:on
# checks: INT-1  expect: one row; the other side gets 23505; no orphan index entry
# YB: known failure #26752; PostgreSQL 17 gives waits, then 23505; one row; YB gives no error;
#   rows (5,50) and (6,50); index on v finds only k=6.
permutation a_ntx b_begin b_insu a_insu b_c a_selu a_selu_ix a_selu_k6

# known-failure: category=gh issue=#38938 family=F (single-shard fast path)
# case: id=F-19-1 kind=23 other=P1 own=O0 timing=T2 level=RR shape=S1
# settings: context=in-function
# checks: INT-1  expect: 23505; never two rows or an overwrite (row 5 keeps v=55)
# YB: known failure #38938; PostgreSQL 17 gives 23505; YB gives 40001 (retry of DO has not been
#   validated); row 5 keeps v=55 (both runs).
permutation a_rr b_begin b_gate a_do19 b_ins5 b_c a_sel
