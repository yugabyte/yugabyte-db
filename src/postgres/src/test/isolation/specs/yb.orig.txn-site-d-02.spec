# Site-derived YSQL transaction tests, group D: write buffering and batching (W sites). Each case
# was derived from a code site (the branch it must reach and the rule it checks are in its 'case:'
# / 'checks:' lines) and was validated on PostgreSQL 17 first; source D-02.spec. The expected
# output records today's YB behaviour, including known failures and deviations, which are marked
# with 'YB:' comments.
#
# Group D, spec 2: W-13 (FK cache across transactions), W-17 (write batch fills), W-18 (non-bufferable
# single-row writes), W-20 (flush before advisory / object lock waits).

setup
{
  DROP TABLE IF EXISTS t, c, p, u, tp CASCADE;
  DROP FUNCTION IF EXISTS f_adv(), f_obj() CASCADE;
  DO $$BEGIN
    EXECUTE 'CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))';
  EXCEPTION WHEN syntax_error THEN
    CREATE TABLE t (k int PRIMARY KEY, v int);
  END$$;
  CREATE TABLE p (k int PRIMARY KEY);
  CREATE TABLE c (k int PRIMARY KEY, p int REFERENCES p);
  CREATE TABLE u (k int PRIMARY KEY);
  CREATE TABLE tp (k int, v int, PRIMARY KEY (k)) PARTITION BY RANGE (k);
  CREATE TABLE tp1 PARTITION OF tp FOR VALUES FROM (0) TO (100);
  CREATE TABLE tp2 PARTITION OF tp FOR VALUES FROM (100) TO (200);
  INSERT INTO tp VALUES (1, 0), (2, 0);
  INSERT INTO p VALUES (1), (2);
  CREATE FUNCTION f_adv() RETURNS text LANGUAGE plpgsql AS
  $$BEGIN INSERT INTO u VALUES (1); PERFORM pg_advisory_xact_lock(4242); RETURN 'f_adv done'; END$$;
  CREATE FUNCTION f_obj() RETURNS text LANGUAGE plpgsql AS
  $$BEGIN INSERT INTO u VALUES (1); LOCK TABLE t IN ACCESS EXCLUSIVE MODE; RETURN 'f_obj done'; END$$;
}

teardown
{
  DROP TABLE IF EXISTS t, c, p, u, tp CASCADE;
  DROP FUNCTION IF EXISTS f_adv(), f_obj() CASCADE;
}

session a
setup
{
  SET statement_timeout = '20s';
  SET lock_timeout = '20s';
  SET deadlock_timeout = '1s';
  DO $$BEGIN PERFORM set_config('ysql_session_max_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END$$;
}
step a_begin    { BEGIN; }
step a_begin_rr { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_prior    { SELECT count(*) FROM t; }
step a_ks1      { SELECT k FROM p WHERE k = 1 FOR KEY SHARE; }
step a_cins     { INSERT INTO c VALUES (10, 1); }
step a_cdel     { DELETE FROM c WHERE k = 10; }
step a_cins2    { INSERT INTO c VALUES (1, 1); }
step a_commit   { COMMIT; }
step a_rollback { ROLLBACK; }
step a_ins6     { INSERT INTO t SELECT g, 0 FROM generate_series(1, 6) g; }
step a_upd_all  { UPDATE t SET v = v + 1; }
step a_del1_ret { DELETE FROM t WHERE k = 1 RETURNING *; }
step a_upd1     { UPDATE t SET v = v + 1 WHERE k = 1; }
step a_move     { UPDATE tp SET k = 150 WHERE k = 1; }
step a_fadv     { SELECT f_adv(); }
step a_fobj     { SELECT f_obj(); }
step a_show     { SELECT k, v FROM t ORDER BY k; }
step a_showtp   { SELECT tableoid::regclass AS part, k, v FROM tp ORDER BY k; }
step a_showc    { SELECT k, p FROM c ORDER BY k; }
step a_showu    { SELECT k FROM u ORDER BY k; }

session a1
setup
{
  SET statement_timeout = '20s';
  DO $$BEGIN PERFORM set_config('yb_explicit_row_locking_batch_size', '1', false); EXCEPTION WHEN undefined_object THEN NULL; END$$;
}
step a1_begin   { BEGIN; }
step a1_ks1     { SELECT k FROM p WHERE k = 1 FOR KEY SHARE; }
step a1_cins2   { INSERT INTO c VALUES (1, 1); }
step a1_commit  { COMMIT; }
step a1_rollback { ROLLBACK; }

session b
setup { SET statement_timeout = '20s'; SET lock_timeout = '20s'; SET deadlock_timeout = '1s'; }
step b_begin    { BEGIN; }
step b_delp1    { DELETE FROM p WHERE k = 1; }
step b_ins5     { INSERT INTO t VALUES (5, 50); }
step b_seed     { INSERT INTO t SELECT g, 0 FROM generate_series(1, 6) g; }
step b_upd5     { UPDATE t SET v = v + 10 WHERE k = 5; }
step b_del1     { DELETE FROM t WHERE k = 1; }
step b_upd1     { UPDATE t SET v = v + 10 WHERE k = 1; }
step b_deltp1   { DELETE FROM tp WHERE k = 1; }
step b_adv      { SELECT pg_advisory_xact_lock(4242); }
step b_locktab  { LOCK TABLE t IN ACCESS EXCLUSIVE MODE; }
step b_insu     { INSERT INTO u VALUES (1); }
step b_commit   { COMMIT; }
step b_rollback { ROLLBACK; }

# case: id=W-13-1 kind=7 other=P4 own=O0 timing=T1 level=RC shape=S1
# checks: INT-2  expect: txn 1 locks the parent FOR KEY SHARE and commits; b deletes the parent; txn 2's child insert fails with 23503
permutation a_begin a_ks1 a_commit b_delp1 a_begin a_cins2 a_commit a_showc
# same, with yb_explicit_row_locking_batch_size=1 (the unbatched lock path adds the key to the FK cache)
permutation a1_begin a1_ks1 a1_commit b_delp1 a1_begin a1_cins2 a1_commit a_showc
# same, the FK cache filled by a child insert's own FK check in txn 1
permutation a_begin a_cins a_cdel a_commit b_delp1 a_begin a_cins2 a_commit a_showc

# case: id=W-13-2 kind=7 other=P4 own=O4 timing=T1 level=RC shape=S1
# checks: INT-2  expect: same with ROLLBACK ending txn 1: 23503
permutation a_begin a_ks1 a_rollback b_delp1 a_begin a_cins2 a_commit a_showc
permutation a1_begin a1_ks1 a1_rollback b_delp1 a1_begin a1_cins2 a1_commit a_showc
permutation a_begin a_cins a_rollback b_delp1 a_begin a_cins2 a_commit a_showc

# case: id=W-17-1 kind=4 other=P1 own=O0 timing=T3 level=RC shape=S2
# settings: ysql_session_max_batch_size=2
# checks: INT-14  expect: waits, then 23505; no row of the statement persists (only b's row 5)
permutation b_begin b_ins5 a_ins6 b_commit a_show

# case: id=W-17-2 kind=4 other=P1 own=O0 timing=T4 level=RC shape=S2
# settings: ysql_session_max_batch_size=2
# checks: INT-14  expect: waits, then all 6 rows are inserted
permutation b_begin b_ins5 a_ins6 b_rollback a_show

# case: id=W-17-3 kind=3 other=P2 own=O0 timing=T3 level=RR shape=S2
# settings: context=later; ysql_session_max_batch_size=2
# checks: RR-2  expect: waits, then 40001; none of the statement's writes visible after ROLLBACK
permutation b_seed a_begin_rr a_prior b_begin b_upd5 a_upd_all b_commit a_rollback a_show

# case: id=W-18-1 kind=3 other=P4 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: INT-5  expect: waits; DELETE 0 and no RETURNING row
permutation b_seed a_begin a_prior b_begin b_del1 a_del1_ret b_commit a_commit a_show

# case: id=W-18-2 kind=3 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: RC-2  expect: waits, then updates the latest version; UPDATE 1, k=1 v=11
permutation b_seed a_begin a_prior b_begin b_upd1 a_upd1 b_commit a_commit a_show

# case: id=W-18-3 kind=13 other=P4 own=O0 timing=T3 level=RC shape=partitioned
# settings: context=later
# checks: INT-8  expect: waits; UPDATE 0; the row stays deleted and no row appears in the new partition
permutation a_begin a_prior b_begin b_deltp1 a_move b_commit a_commit a_showtp

# case: id=W-20-1 kind=22 other=P1 own=O0 timing=T3 level=RC shape=S1
# settings: context=in-function
# checks: CON-3  expect: f inserts u=1, then waits on b's advisory lock; b inserts u=1 and waits on a: one side gets 40P01
permutation b_begin b_adv a_fadv b_insu b_commit a_showu

# case: id=W-20-3 kind=22 other=P1 own=O0 timing=T3 level=RC shape=S1
# settings: context=in-function
# checks: CON-3  expect: f inserts u=1, then waits on LOCK TABLE held by b; b inserts u=1 and waits on a: one side gets 40P01
permutation b_begin b_locktab a_fobj b_insu b_commit a_showu
