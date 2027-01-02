# Site-derived YSQL transaction tests, group B: row locks, wait policy, wait queue and FK checks
# (L-1..L-13). Each case was derived from a code site (the branch it must reach and the rule it
# checks are in its 'case:' / 'checks:' lines) and was validated on PostgreSQL 17 first; source
# B-01.spec. The expected output records today's YB behaviour, including known failures and
# deviations, which are marked with 'YB:' comments.
#
# Group B, sites L-1 (YBCLockTuple / ExecLockRows), L-2 (ExecLockRowsImpl
# conflict mapping), L-3 (locking index scan, yb_lock_pk_single_rpc).
# Session a runs the statement under test; b is the other session; c is a
# checker. Tables are range-sharded (ASC) so scan order is k order on both
# systems. YB-only GUCs are set in steps through set_config inside DO blocks
# that ignore undefined_object, so PostgreSQL runs the same steps as no-ops.
# gate(0) blocks while b holds advisory lock 0: it pauses a's statement after
# the scan read its rows (T2).

setup
{
  DO $$ BEGIN PERFORM set_config('yb_use_hash_splitting_by_default', 'false', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
  DROP TABLE IF EXISTS t, ta, tb, one;
  DROP FUNCTION IF EXISTS gate(int);
  DROP FUNCTION IF EXISTS fexc(int);
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t SELECT g, g * 10 FROM generate_series(1, 5) g;
  CREATE TABLE ta (k int PRIMARY KEY, v int);
  CREATE TABLE tb (k int PRIMARY KEY, v int);
  INSERT INTO ta VALUES (1, 10), (2, 20);
  INSERT INTO tb VALUES (1, 10), (2, 20);
  CREATE TABLE one (x int PRIMARY KEY);
  INSERT INTO one VALUES (1);
  CREATE FUNCTION gate(int) RETURNS bool LANGUAGE plpgsql STABLE AS $$
  BEGIN
    PERFORM pg_advisory_lock_shared($1);
    PERFORM pg_advisory_unlock_shared($1);
    RETURN true;
  END $$;
  CREATE FUNCTION fexc(int) RETURNS int LANGUAGE plpgsql AS $$
  BEGIN
    PERFORM 1 / 0;
    RETURN $1;
  EXCEPTION WHEN division_by_zero THEN
    RETURN -$1;
  END $$;
}

teardown
{
  DROP TABLE t, ta, tb, one;
  DROP FUNCTION gate(int);
  DROP FUNCTION fexc(int);
}

session a
setup { RESET ALL; SET statement_timeout = '30s'; DEALLOCATE ALL; }
step a_bs2   { DO $$ BEGIN PERFORM set_config('yb_explicit_row_locking_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_boff  { DO $$ BEGIN PERFORM set_config('yb_explicit_row_locking_batch_size', '1', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_ra8   { DO $$ BEGIN PERFORM set_config('yb_explicit_row_lock_skip_locked_max_read_ahead', '8', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_pk    { DO $$ BEGIN PERFORM set_config('yb_lock_pk_single_rpc', 'on', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_b     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_brr   { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_bser  { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step a_rd2   { SELECT v FROM t WHERE k = 2; }
step a_lk1   { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step a_lk1nw { SELECT * FROM t WHERE k = 1 FOR UPDATE NOWAIT; }
step a_lk1sk { SELECT * FROM t WHERE k = 1 FOR UPDATE SKIP LOCKED; }
step a_lkall { SELECT * FROM t ORDER BY k FOR UPDATE; }
step a_skip  { SELECT k FROM t WHERE k IN (1, 2, 3) ORDER BY k FOR UPDATE SKIP LOCKED; }
step a_skiplim { SELECT k FROM t ORDER BY k FOR UPDATE SKIP LOCKED LIMIT 2; }
step a_cur   { DECLARE cur CURSOR FOR SELECT k FROM t ORDER BY k FOR UPDATE SKIP LOCKED; }
step a_fetch { FETCH 1 FROM cur; }
step a_nowait { SELECT * FROM t WHERE k IN (1, 2) ORDER BY k FOR UPDATE NOWAIT; }
step a_mix   { SELECT ta.k AS ak, tb.k AS bk FROM ta JOIN tb ON ta.k = tb.k WHERE ta.k = 1 FOR UPDATE OF ta FOR SHARE OF tb NOWAIT; }
step a_fexc  { SELECT k, fexc(k) FROM t WHERE k <= 3 FOR UPDATE; }
step a_glk1  { SELECT * FROM t WHERE CASE WHEN gate(0) THEN k = 1 END FOR UPDATE; }
step a_lkv   { SELECT * FROM t WHERE v = 10 FOR UPDATE; }
step a_prep  { PREPARE plk AS SELECT * FROM t WHERE k = 1 FOR UPDATE NOWAIT; }
step a_exec  { EXECUTE plk; }
step a_gpk   { SELECT * FROM t WHERE k = (SELECT CASE WHEN gate(0) THEN 1 END FROM one) FOR UPDATE; }
step a_c     { COMMIT; }
step a_show  { SELECT * FROM t ORDER BY k; }

session b
setup { RESET ALL; SET statement_timeout = '30s'; }
step b_b     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_gate  { SELECT pg_advisory_xact_lock(0); }
step b_upd1  { UPDATE t SET v = v + 1 WHERE k = 1; }
step b_upd5  { UPDATE t SET v = v + 1 WHERE k = 5; }
step b_setv1 { UPDATE t SET v = 99 WHERE k = 1; }
step b_del1  { DELETE FROM t WHERE k = 1; }
step b_lk1   { SELECT k FROM t WHERE k = 1 FOR UPDATE; }
step b_lk2   { SELECT k FROM t WHERE k = 2 FOR UPDATE; }
step b_lkta1 { SELECT k FROM ta WHERE k = 1 FOR UPDATE; }
step b_lktb1 { SELECT k FROM tb WHERE k = 1 FOR UPDATE; }
step b_skip1 { SELECT k FROM t ORDER BY k FOR UPDATE SKIP LOCKED LIMIT 1; }
step b_c     { COMMIT; }

session c
setup { RESET ALL; SET statement_timeout = '30s'; }
step c_chk45 { SELECT k FROM t WHERE k IN (4, 5) ORDER BY k FOR UPDATE NOWAIT; }
step c_upd1  { UPDATE t SET v = 0 WHERE k = 1; }
step c_upd2  { UPDATE t SET v = 0 WHERE k = 2; }

# ---------------- L-1 ----------------

# case: id=L-1-1 kind=2 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-1, RC-2  expect: a waits; returns (1,11)
permutation b_b b_upd1 a_b a_lk1 b_c a_c

# case: id=L-1-2 kind=2 other=P2 own=O0 timing=T3 level=RC shape=S2
# settings: yb_explicit_row_locking_batch_size=2
# checks: LCK-1, INT-14  expect: a waits; 5 rows once, row 5 = 51
permutation a_bs2 b_b b_upd5 a_b a_lkall b_c a_c

# case: id=L-1-3 kind=2 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: batching=batch-off (yb_explicit_row_locking_batch_size=1)
# checks: LCK-1, RC-2  expect: a waits; returns (1,11)
permutation a_boff b_b b_upd1 a_b a_lk1 b_c a_c

# case: id=L-1-4 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-5, LCK-1  expect: no wait; rows 1 and 3
permutation b_b b_lk2 a_b a_skip a_c b_c

# case: id=L-1-5 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: yb_explicit_row_lock_skip_locked_max_read_ahead=8
# checks: CON-5, LCK-1  expect: rows 1 and 3; c locks rows 4,5 NOWAIT without error
permutation a_ra8 b_b b_lk2 a_b a_skiplim c_chk45 a_c b_c

# case: id=L-1-6 kind=24 other=P8 own=O0 timing=T3 level=RC shape=S1
# settings: yb_explicit_row_lock_skip_locked_max_read_ahead=8 (session a)
# checks: CON-5, LCK-1  expect: a FETCH 1 -> 1; b SKIP LOCKED LIMIT 1 -> 2
permutation a_ra8 a_b a_cur a_fetch b_b b_skip1 b_c a_c

# case: id=L-1-7 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-5, ERR-2  expect: 55P03 at once (could not obtain lock)
permutation b_b b_lk1 a_b a_nowait a_c b_c

# case: id=L-1-8 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-5, LCK-1  expect: b holds tb row (FOR SHARE OF tb NOWAIT) -> 55P03
permutation b_b b_lktb1 a_b a_mix a_c b_c
# case: id=L-1-8 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-5, LCK-1  expect: b holds only ta row (FOR UPDATE OF ta, waits) -> waits, then (1,1)
permutation b_b b_lkta1 a_b a_mix b_c a_c

# case: id=L-1-9 kind=2 other=P2 own=O3 timing=T3 level=RC shape=S1
# checks: TXN-7, LCK-1  expect: rows 1..3 with f=-k; c's UPDATE of row 1 waits until a commits
permutation a_b a_fexc c_upd1 a_c a_show
# case: id=L-1-9 kind=2 other=P2 own=O3 timing=T3 level=RC shape=S1
# checks: TXN-7, LCK-1  expect: c's UPDATE of row 2 waits until a commits
permutation a_b a_fexc c_upd2 a_c a_show
# case: id=L-1-9 kind=2 other=P2 own=O3 timing=T3 level=RC shape=S1
# settings: batching=batch-off (unbatched control)
# checks: TXN-7, LCK-1  expect: c's UPDATE of row 1 waits until a commits
permutation a_boff a_b a_fexc c_upd1 a_c a_show

# ---------------- L-2 ----------------

# case: id=L-2-1 kind=2 other=P2 own=O0 timing=T2 level=RC shape=S1
# checks: RC-2, RC-3  expect: a blocks on gate; returns (1,11); no error
permutation b_b b_gate b_upd1 a_b a_glk1 b_c a_c

# case: id=L-2-2 kind=2 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: RC-2  expect: a waits; returns no row
permutation b_b b_setv1 a_b a_lkv b_c a_c

# case: id=L-2-3 kind=2 other=P4 own=O0 timing=T3 level=RC shape=S1
# checks: RC-2  expect: a waits; returns no row
permutation b_b b_del1 a_b a_lk1 b_c a_c

# case: id=L-2-4 kind=2 other=P2 own=O0 timing=T3 level=RR shape=S1
# settings: context=first
# checks: RR-2, RET-2  expect: a waits; YB restarts and returns (1,11); PG17 gives 40001 (RET-2 deviation)
permutation b_b b_upd1 a_brr a_lk1 b_c a_c

# case: id=L-2-5 kind=2 other=P2 own=O0 timing=T3 level=RR shape=S1
# settings: context=later
# checks: RR-2, LCK-8, RET-3  expect: a waits; then 40001
permutation a_brr a_rd2 b_b b_upd1 a_lk1 b_c a_c

# ---------------- L-3 ----------------

# case: id=L-3-1 kind=2 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: batching=pk-single-rpc
# checks: LCK-1, RC-2  expect: a waits; returns (1,11)
permutation a_pk b_b b_upd1 a_b a_lk1 b_c a_c

# case: id=L-3-2 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: batching=pk-single-rpc
# checks: CON-5  expect: 55P03 at once
permutation a_pk b_b b_lk1 a_b a_lk1nw a_c b_c

# case: id=L-3-3 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: batching=pk-single-rpc
# checks: CON-5  expect: no wait; returns no row
permutation a_pk b_b b_lk1 a_b a_lk1sk a_c b_c

# case: id=L-3-4 kind=2 other=P2 own=O0 timing=T3 level=RR shape=S1
# settings: batching=pk-single-rpc; context=later
# checks: LCK-8, RR-2  expect: a waits; then 40001
permutation a_pk a_brr a_rd2 b_b b_upd1 a_lk1 b_c a_c

# case: id=L-3-5 kind=2 other=P5 own=O0 timing=T3 level=SER shape=S1
# settings: batching=pk-single-rpc (plan prepared at RC, run at SER)
# checks: CON-5, LCK-1  expect: YB warning, waits, returns (1,10); PG17 55P03 (CON-5 SER deviation)
# YB: deviation CON-5: PostgreSQL 17 gives 55P03 at once; YB gives warning; waits; returns (1;10).
permutation a_pk a_prep b_b b_lk1 a_bser a_exec b_c a_c

# case: id=L-3-6 kind=2 other=P4 own=O0 timing=T2 level=RC shape=S1
# settings: batching=pk-single-rpc
# checks: RC-2  expect: a blocks on gate; returns no row; no error
permutation a_pk b_b b_gate b_del1 a_b a_gpk b_c a_c
