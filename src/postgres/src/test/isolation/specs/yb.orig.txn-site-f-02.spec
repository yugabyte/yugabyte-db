# Site-derived YSQL transaction tests, group F: single-shard fast path (F sites). Each case was
# derived from a code site (the branch it must reach and the rule it checks are in its 'case:' /
# 'checks:' lines) and was validated on PostgreSQL 17 first; source F-02.spec. The expected output
# records today's YB behaviour, including known failures and deviations, which are marked with
# 'YB:' comments.
#
# Group F, spec 02: IOC DO NOTHING pushdown (F-13), non-transactional INSERT (F-14) and a
# nested fast-path INSERT after a read in the same DO block (F-19).
# YB-only GUCs are set with set_config inside a DO block that ignores undefined_object.
# F-19 pauses session a's DO block between its read and its nested EXECUTE with gate(0),
# while b holds advisory lock 0 in the transaction that inserts the same key.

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
step a_push    { DO $$ BEGIN PERFORM set_config('yb_enable_ioc_do_nothing_pushdown', 'true', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_ntx     { DO $$ BEGIN PERFORM set_config('yb_disable_transactional_writes', 'on', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_ioc1    { INSERT INTO t VALUES (1, 100) ON CONFLICT DO NOTHING; }
step a_ioc5    { INSERT INTO t VALUES (5, 5) ON CONFLICT DO NOTHING; }
step a_iocp5   { INSERT INTO tp VALUES (5, 5) ON CONFLICT DO NOTHING; }
step a_insu    { INSERT INTO tu VALUES (6, 50); }
step a_do19    { DO $$ BEGIN PERFORM count(*) FROM t; PERFORM gate(0); EXECUTE 'EXECUTE p_ins(5, 5)'; END $$; }
step a_sel     { SELECT * FROM t ORDER BY k; }
step a_selp    { SELECT * FROM tp ORDER BY k; }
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
step b_insp5   { INSERT INTO tp VALUES (5, 55); }
step b_del1    { DELETE FROM t WHERE k = 1; }
step b_insu    { INSERT INTO tu VALUES (5, 50); }
step b_c       { COMMIT; }

# case: id=F-13-3 kind=6 other=P4 own=O0 timing=T3 level=RC shape=S1
# settings: config=yb_enable_ioc_do_nothing_pushdown:true
# checks: INT-5  expect: waits, then INSERT 0 1
permutation a_push b_begin b_del1 a_ioc1 b_c a_sel

# case: id=F-13-5 kind=6 other=P1 own=O0 timing=T3 level=RR shape=S1
# settings: config=yb_enable_ioc_do_nothing_pushdown:true
# checks: INT-5  expect: skips with no error (equivalent to a RET-2 retry; PG17 gives 40001)
# YB: deviation DEV-11: PostgreSQL 17 gives waits, then 40001; YB gives waits, then INSERT 0 0, no
#   error.
permutation a_push a_rr b_begin b_ins5 a_ioc5 b_c a_sel

# case: id=F-13-6 kind=6 other=P1 own=O0 timing=T3 level=RC shape=S1
# settings: config=yb_enable_ioc_do_nothing_pushdown:true; placement=partitioned
# checks: INT-5  expect: waits, then INSERT 0 0 via the non-pushdown path
permutation a_push b_begin b_insp5 a_iocp5 b_c a_selp

# case: id=F-14-3 kind=4 other=P1 own=O0 timing=T3 level=RC shape=S1
# settings: config=yb_disable_transactional_writes:on
# checks: INT-1  expect: one row; the other side gets 23505; no orphan index entry
# YB: known failure #26752; PostgreSQL 17 gives waits, then 23505; one row; YB gives no error;
#   rows (5,50) and (6,50); index on v finds only k=6.
permutation a_ntx b_begin b_insu a_insu b_c a_selu a_selu_ix a_selu_k6

# case: id=F-19-1 kind=23 other=P1 own=O0 timing=T2 level=RR shape=S1
# settings: context=in-function
# checks: INT-1  expect: 23505; never two rows or an overwrite (row 5 keeps v=55)
# YB: known failure #38938; PostgreSQL 17 gives 23505; YB gives 40001 (retry of DO has not been
#   validated); row 5 keeps v=55 (both runs).
permutation a_rr b_begin b_gate a_do19 b_ins5 b_c a_sel

# case: id=F-19-2 kind=23 other=P1 own=O0 timing=T2 level=RC shape=S1
# settings: context=in-function
# checks: INT-1  expect: 23505 (row 5 keeps v=55)
permutation b_begin b_gate a_do19 b_ins5 b_c a_sel
