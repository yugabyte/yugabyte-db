# Site-derived YSQL transaction tests, group D: write buffering and batching (W sites). Each case
# was derived from a code site (the branch it must reach and the rule it checks are in its 'case:'
# / 'checks:' lines) and was validated on PostgreSQL 17 first; source D-03.spec. The expected
# output records today's YB behaviour, including known failures and deviations, which are marked
# with 'YB:' comments.
#
# Group D, spec 3: W-22 (ON CONFLICT batches), W-23 (FK intents), W-25 (sequence cache), W-9-5 (COPY batches).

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
step a_begin_rr { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_prior    { SELECT count(*) FROM t; }
step a_priorp   { SELECT count(*) FROM p; }
step a_upsert   { INSERT INTO t SELECT g, 0 FROM generate_series(1, 6) g ON CONFLICT (k) DO UPDATE SET v = t.v + 1; }
step a_cins     { INSERT INTO c SELECT g, g FROM generate_series(1, 6) g; }
step a_cdins    { INSERT INTO cd SELECT g, g FROM generate_series(1, 6) g; }
step a_commit   { COMMIT; }
step a_rollback { ROLLBACK; }
step a_nv       { SELECT nextval('s'); }
step a_sequpd   { UPDATE t SET v = nextval('s') WHERE gate(k); }
step a_copy     { COPY tc FROM PROGRAM 'seq 1 6'; }
step a_show     { SELECT k, v FROM t ORDER BY k; }
step a_showc    { SELECT k, p FROM c ORDER BY k; }
step a_showcd   { SELECT k, p FROM cd ORDER BY k; }
step a_showp    { SELECT k, v FROM p ORDER BY k; }
step a_showtc   { SELECT k FROM tc ORDER BY k; }

session b
setup { SET statement_timeout = '20s'; SET lock_timeout = '20s'; }
step b_begin    { BEGIN; }
step b_upd5     { UPDATE t SET v = v + 10 WHERE k = 5; }
step b_seed5    { INSERT INTO t VALUES (5, 0); }
step b_upd2     { UPDATE t SET v = v + 10 WHERE k = 2; }
step b_ins5     { INSERT INTO t VALUES (5, 50); }
step b_pupd5    { UPDATE p SET v = v + 1 WHERE k = 5; }
step b_pkey5    { UPDATE p SET k = 50 WHERE k = 5; }
step b_pdel5    { DELETE FROM p WHERE k = 5; }
step b_nv       { SELECT nextval('s'); }
step b_setval   { SELECT setval('s', 1000); }
step b_tcins5   { INSERT INTO tc VALUES (5); }
step b_commit   { COMMIT; }
step b_rollback { ROLLBACK; }

session c
step c_lock1    { SELECT pg_advisory_lock(1); }
step c_unlock1  { SELECT pg_advisory_unlock(1); }

# case: id=W-22-2 kind=5 other=P2 own=O0 timing=T3 level=RR shape=S2
# settings: context=later; yb_insert_on_conflict_read_batch_size=2
# checks: RR-2  expect: waits, then 40001
permutation b_seed5 a_begin_rr a_prior b_begin b_upd5 a_upsert b_commit a_rollback a_show

# case: id=W-22-3 kind=5 other=P1 own=O0 timing=T3 level=RC shape=S2
# settings: yb_insert_on_conflict_read_batch_size=2
# checks: RC-7  expect: waits, then updates key 5 (v=51); no 23505, no 40001
permutation b_begin b_ins5 a_upsert b_commit a_show

# case: id=W-22-4 kind=5 other=P1 own=O0 timing=T4 level=RC shape=S2
# settings: yb_insert_on_conflict_read_batch_size=2
# checks: INT-5  expect: waits, then inserts key 5 (v=0)
permutation b_begin b_ins5 a_upsert b_rollback a_show

# case: id=W-23-2 kind=7 other=P2 own=O0 timing=T3 level=RC shape=S2
# settings: ysql_session_max_batch_size=2, yb_fk_references_cache_limit=0
# checks: LCK-2  expect: no wait; insert succeeds
permutation b_begin b_pupd5 a_cins b_commit a_showc

# case: id=W-23-3 kind=7 other=P3 own=O0 timing=T3 level=RC shape=S2
# settings: ysql_session_max_batch_size=2, yb_fk_references_cache_limit=0
# checks: INT-2  expect: waits, then 23503
permutation b_begin b_pkey5 a_cins b_commit a_showc

# case: id=W-23-4 kind=7 other=P4 own=O0 timing=T2 level=RR shape=S2
# settings: context=later
# checks: RR-2  expect: 40001, not 23503 (CF-1)
permutation a_begin_rr a_priorp b_pdel5 a_cins a_rollback a_showc

# case: id=W-23-6 kind=10 other=P4 own=O0 timing=T3 level=RC shape=S2
# checks: INT-4  expect: COMMIT waits, then 23503; whole transaction rolled back
# YB: known failure #37970 (flaky); PostgreSQL 17 gives COMMIT waits, then 23503; YB gives yb1:
#   COMMIT 40001 (retries not possible for COMMIT); yb2: 23503.
permutation a_begin a_cdins b_begin b_pdel5 a_commit b_commit a_showcd a_showp

# case: id=W-25-2 kind=28 other=P8 own=O0 timing=T2 level=RC shape=S1
# checks: INT-11  expect: interleaved nextval calls from two sessions are not in call order (DEV-8); PG17: 1,2,3,4
# YB: deviation DEV-8: PostgreSQL 17 gives 1,2,3,4; YB gives 1,101,2,102.
permutation a_nv b_nv a_nv b_nv

# case: id=W-25-3 kind=28 other=P2 own=O0 timing=T1 level=RC shape=S1
# checks: INT-11  expect: after b's setval(1000), a keeps returning its cached values (DEV-8); never a value returned before. PG17: 1001
# YB: deviation DEV-8: PostgreSQL 17 gives a: 1, 1001, 1003; b: 1002; YB gives a: 1, 2, 3 after
#   setval(1000); b: 1001.
permutation a_nv b_setval a_nv b_nv a_nv

# case: id=W-25-4 kind=28 other=P2 own=O0 timing=T2 level=RC shape=S1
# checks: RC-5  expect: re-run consumes new values; each row gets a value from the final attempt; values distinct
permutation c_lock1 a_sequpd b_upd2 c_unlock1 a_show a_nv

# case: id=W-9-5 kind=20 other=P1 own=O0 timing=T3 level=RC shape=S2
# settings: context=autocommit; yb_default_copy_from_rows_per_transaction=2 (COPY FROM PROGRAM instead of STDIN)
# checks: INT-12  expect: the batch holding key 5 waits, then 23505 after b commits; earlier batches stay committed (DEV-9); PG17 keeps none
# YB: known failure BUG-4; PostgreSQL 17 gives waits, then 23505; no rows; YB gives waits, then
#   40001 (retries not possible for COPY); rows 1-4 kept (both runs).
permutation b_begin b_tcins5 a_copy b_commit a_showtc
