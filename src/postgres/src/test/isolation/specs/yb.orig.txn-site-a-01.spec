# Site-derived YSQL transaction tests, group A: read time and read points (T sites). Each case was
# derived from a code site (the branch it must reach and the rule it checks are in its 'case:' /
# 'checks:' lines) and was validated on PostgreSQL 17 first; source A-01.spec. The expected output
# records today's YB behaviour, including known failures and deviations, which are marked with
# 'YB:' comments.
#
# Group A, file 01: read points for plain reads (T-1, T-2, T-6, T-7, T-9, T-17, T-18, T-20).
# gate(n): STABLE; waits on advisory lock n held by b. With constant args it is a one-time
# filter, so it runs after the statement took its snapshot and before the scan reads a row.

setup
{
  DROP TABLE IF EXISTS t, newt, marks CASCADE;
  DROP FUNCTION IF EXISTS gate(int);
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t SELECT g, g * 10 FROM generate_series(1, 6) g;
  CREATE TABLE marks (ts bigint);
  CREATE FUNCTION gate(int) RETURNS bool LANGUAGE plpgsql STABLE AS $$
  BEGIN
    PERFORM pg_advisory_lock_shared($1);
    PERFORM pg_advisory_unlock_shared($1);
    RETURN true;
  END $$;
}

teardown
{
  DROP TABLE IF EXISTS t, newt, marks CASCADE;
  DROP FUNCTION IF EXISTS gate(int);
}

session a
setup
{
  SET lock_timeout = '20s'; SET statement_timeout = '60s';
}
step a_rc     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_rr     { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_ser    { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step a_serro  { BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY; }
step a_begin  { BEGIN; }
step a_setrr  { SET TRANSACTION ISOLATION LEVEL REPEATABLE READ; }
step a_sel    { SELECT k, v FROM t WHERE k = 1; }
step a_selg   { SELECT k, v FROM t WHERE k = 1 AND gate(1); }
step a_one    { SELECT 1 AS one; }
step a_range  { SELECT k, v FROM t WHERE k BETWEEN 1 AND 8 ORDER BY k; }
step a_sp     { SAVEPOINT s1; }
step a_chain  { COMMIT AND CHAIN; }
step a_iso    { SHOW transaction_isolation; }
step a_decl   { DECLARE c CURSOR FOR SELECT k, v FROM t WHERE k <= 2 ORDER BY k; }
step a_fetch  { FETCH ALL c; }
step a_cat    { SELECT count(*) AS newt_in_pg_class FROM pg_class WHERE relname = 'newt'; }
step a_mixed  { SELECT (SELECT v FROM t WHERE k = 1) AS v1, (SELECT count(*) FROM pg_class WHERE relname = 't') AS cat, (SELECT v FROM t WHERE k = 1) AS v2; }
step a_mark   { INSERT INTO marks SELECT (extract(epoch FROM clock_timestamp()) * 1000000)::bigint; SELECT pg_sleep(0.3); }
# set_config through pg_settings: a no-op on PG17. (A DO block with EXCEPTION opens a
# subtransaction, which YB's check_yb_read_time counts as a transaction block.)
step a_setrt  { SELECT count(set_config(name, (SELECT max(ts)::text FROM marks), false)) AS set FROM pg_settings WHERE name = 'yb_read_time'; }
step a_unsetrt { SELECT count(set_config(name, '0', false)) AS unset FROM pg_settings WHERE name = 'yb_read_time'; }
step a_c      { COMMIT; }

session z
setup
{
  SET lock_timeout = '20s'; SET statement_timeout = '60s';
  SET default_transaction_isolation = 'serializable';
}
step z_ro     { BEGIN READ ONLY; }
step z_rod    { BEGIN READ ONLY DEFERRABLE; }
step z_sel    { SELECT k, v FROM t WHERE k = 1; }
step z_chain  { COMMIT AND CHAIN; }
step z_iso    { SHOW transaction_read_only; }
step z_c      { COMMIT; }

session p
setup
{
  SET lock_timeout = '20s'; SET statement_timeout = '60s';
  SET parallel_setup_cost = 0; SET parallel_tuple_cost = 0; SET min_parallel_table_scan_size = 0;
  SET parallel_leader_participation = off;
  DO $$ BEGIN PERFORM set_config('debug_parallel_query', 'on', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
  DO $$ BEGIN PERFORM set_config('force_parallel_mode', 'on', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
  DO $$ BEGIN PERFORM set_config('yb_enable_parallel_scan_hash_sharded', 'on', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
}
step p_rr     { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step p_ser    { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step p_sel    { SELECT k, v FROM t WHERE k = 1; }
step p_range  { SELECT k, v FROM t WHERE k BETWEEN 1 AND 8 ORDER BY k; }
step p_c      { COMMIT; }

session b
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; }
step b_begin  { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_gate   { SELECT pg_advisory_xact_lock(1); }
step b_upd    { UPDATE t SET v = v + 1 WHERE k = 1; }
step b_ins    { INSERT INTO t VALUES (7, 70); }
step b_ddl    { CREATE TABLE newt (k int); }
step b_c      { COMMIT; }

# case: id=T-1-1 kind=1 other=P2 own=O0 timing=T1 level=RC shape=S1
# settings: context=later
# checks: RC-1  expect: second SELECT sees the update (v=11)
permutation a_rc a_sel b_upd a_sel a_c

# case: id=T-1-2 kind=1 other=P2 own=O0 timing=T2 level=RC shape=S1
# checks: RC-1  expect: a_selg shows v=10 (snapshot at statement start)
# YB: known failure BUG-9; PostgreSQL 17 gives returns v=10; YB gives returns v=11 (commit after
#   statement start).
permutation b_begin b_gate b_upd a_rc a_selg b_c a_c

# case: id=T-2-1 kind=1 other=P2 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: RR-1  expect: second SELECT returns v=10
permutation a_rr a_sel b_upd a_sel a_c

# case: id=T-2-2 kind=1 other=P2 own=O0 timing=T1 level=RR shape=S1
# settings: context=first
# checks: RR-1  expect: first SELECT sees v=11 (update committed after BEGIN)
permutation a_rr b_upd a_sel a_c

# case: id=T-2-3 kind=1 other=P2 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: RR-1  expect: SELECT 1 fixes the snapshot; SELECT v returns 10
# YB: known failure BUG-9; PostgreSQL 17 gives returns v=10; YB gives second SELECT returns v=11.
permutation a_rr a_one b_upd a_sel a_c

# case: id=T-2-4 kind=1 other=P1 own=O0 timing=T2 level=SER shape=S1
# settings: context=later
# checks: SER-4, ANOM-PMP  expect: YB: b_ins waits for a_c; both a_range return 6 rows (PG17: no wait, SSI)
# YB: deviation SER-4/DEV-3: PostgreSQL 17 gives no wait; same 6 rows twice; YB gives b INSERT
#   waits for a COMMIT; same 6 rows twice.
permutation a_ser a_range b_ins a_range a_c

# case: id=T-6-3 kind=1 other=P2 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: RR-1  expect: second SELECT returns v=10
permutation a_begin a_setrr a_sel b_upd a_sel a_iso a_c

# case: id=T-6-4 kind=1 other=P2 own=O6 timing=T1 level=RR shape=S1
# settings: context=later
# checks: TXN-9, RR-1  expect: chained txn is RR; both SELECTs after the chain return v=10
permutation a_rr a_sel a_chain a_iso a_sel b_upd a_sel a_c

# case: id=T-6-5 kind=1 other=P2 own=O6 timing=T2 level=SER shape=S1
# settings: context=later; default_transaction_isolation=serializable
# checks: TXN-9, SER-6  expect: chained READ ONLY txn takes no read locks: b_upd does not wait
# YB: known failure #39482; PostgreSQL 17 gives no wait; YB gives b UPDATE waits on the chained
#   READ ONLY txn (both READ ONLY and READ ONLY DEFERRABLE).
permutation z_ro z_sel z_chain z_iso z_sel b_upd z_sel z_c
permutation z_rod z_sel z_chain z_iso z_sel b_upd z_sel z_c

# case: id=T-7-1,T-7-2 kind=1 other=P2 own=O0 timing=T2 level=SER shape=S1
# settings: context=later
# checks: SER-6, SER-2  expect: b_upd does not wait; second SELECT returns v=10
permutation a_serro a_sel b_upd a_sel a_c

# case: id=T-7-4 kind=1 other=P2 own=O0 timing=T2 level=SER shape=S1
# settings: context=later
# checks: SER-6  expect: after SAVEPOINT, b_upd does not wait; SELECT returns v=10
permutation a_serro a_sel a_sp a_sel b_upd a_sel a_c

# case: id=T-9-1 kind=24 other=P2 own=O0 timing=T2 level=RC shape=S1
# settings: context=later
# checks: RC-1, TXN-7  expect: FETCH ALL returns old values (1,10),(2,20) (snapshot at DECLARE)
# YB: known failure BUG-9; PostgreSQL 17 gives returns v=10; YB gives FETCH ALL returns v=11.
permutation a_rc a_decl b_upd a_fetch a_c

# case: id=T-17-1 kind=19 other=P1 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: RR-1, DDL-3  expect: count = 0 (catalog query uses the transaction snapshot)
# YB: known failure #36935; PostgreSQL 17 gives count = 0; YB gives count = 1 (sees newt).
permutation a_rr a_sel b_ddl a_cat a_c

# case: id=T-17-3 kind=1 other=P2 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: RR-1  expect: v1 = v2 = 10
permutation a_rr a_sel b_upd a_mixed a_c

# case: id=T-18-2 kind=18 other=P2 own=O0 timing=T1 level=RR shape=S1
# settings: context=later; forced parallel plan
# checks: RR-1  expect: parallel SELECT returns v=10
permutation p_rr p_sel b_upd p_sel p_c

# case: id=T-18-4 kind=18 other=P1 own=O0 timing=T2 level=SER shape=S1
# settings: forced parallel plan, parallel_leader_participation=off
# checks: SER-3  expect: YB: leader scans and locks; b_ins waits for p_c (PG17: no wait)
# YB: deviation SER-3/SER-4: PostgreSQL 17 gives no wait; YB gives no workers; b INSERT waits for
#   COMMIT.
permutation p_ser p_range b_ins p_range p_c

# case: id=T-20-1 kind=1 other=P2 own=O0 timing=T1 level=RC shape=S1
# settings: yb_read_time
# checks: VIS-12  expect: YB: SELECT returns v=10 (as of yb_read_time); PG17 has no GUC: v=11
permutation a_mark b_upd a_setrt a_sel a_unsetrt a_sel

# case: id=T-20-4 kind=1 other=P2 own=O0 timing=T1 level=SER shape=S1
# settings: yb_read_time
# checks: VIS-12  expect: YB: SERIALIZABLE READ ONLY returns v=10; PG17: v=11
permutation a_mark b_upd a_setrt a_serro a_sel a_c a_unsetrt
