# Site-derived YSQL transaction tests, group B: row locks, wait policy, wait queue and FK checks
# (L-1..L-13). Each case was derived from a code site (the branch it must reach and the rule it
# checks are in its 'case:' / 'checks:' lines) and was validated on PostgreSQL 17 first; source
# B-03.spec. The expected output records today's YB behaviour, including known failures and
# deviations, which are marked with 'YB:' comments.
#
# Group B, sites L-7 (write conflict policy, wait on conflict), L-9 (wait
# queue: savepoint rollback signals, deadlocks, chains), L-10 (prefix locks,
# skip_prefix_locks at release default). Session a runs the statement under
# test; b and c are other sessions. th is hash-split into 3 tablets on YB:
# keys 1 (yb_hash_code 4624) and 2 (49348) land in different tablets.

setup
{
  DO $$ BEGIN PERFORM set_config('yb_use_hash_splitting_by_default', 'false', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
  DROP TABLE IF EXISTS t, th, r;
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t SELECT g, g * 10 FROM generate_series(1, 5) g;
  DO $$ BEGIN
    IF version() LIKE '%-YB-%' THEN
      EXECUTE 'CREATE TABLE th (k int, v int, PRIMARY KEY (k HASH)) SPLIT INTO 3 TABLETS';
    ELSE
      CREATE TABLE th (k int PRIMARY KEY, v int);
    END IF;
  END $$;
  INSERT INTO th SELECT g, g * 10 FROM generate_series(1, 5) g;
  CREATE TABLE r (h int, r int, v int, PRIMARY KEY (h, r));
  INSERT INTO r VALUES (1, 1, 0), (1, 2, 0), (2, 1, 0);
}

teardown
{
  DROP TABLE t, th, r;
}

session a
setup { RESET ALL; SET statement_timeout = '30s'; }
step a_b     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_brr   { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_bser  { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step a_rd2   { SELECT v FROM t WHERE k = 2; }
step a_upd1  { UPDATE t SET v = v * 2 WHERE k = 1; }
step a_upd2  { UPDATE t SET v = v * 2 WHERE k = 2; }
step a_hupd1 { UPDATE th SET v = v * 2 WHERE k = 1; }
step a_hupd2 { UPDATE th SET v = v * 2 WHERE k = 2; }
step a_lkh1  { SELECT * FROM r WHERE h = 1 ORDER BY r FOR UPDATE; }
step a_rdh1  { SELECT * FROM r WHERE h = 1 ORDER BY r; }
step a_c     { COMMIT; }
step a_show  { SELECT * FROM t ORDER BY k; }
step a_showr { SELECT * FROM r ORDER BY h, r; }

session b
setup { RESET ALL; SET statement_timeout = '30s'; }
step b_b     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_sp    { SAVEPOINT s; }
step b_rbsp  { ROLLBACK TO SAVEPOINT s; }
step b_upd1  { UPDATE t SET v = v + 1 WHERE k = 1; }
step b_upd2  { UPDATE t SET v = v + 1 WHERE k = 2; }
step b_hupd1 { UPDATE th SET v = v + 1 WHERE k = 1; }
step b_hupd2 { UPDATE th SET v = v + 1 WHERE k = 2; }
step b_updr12 { UPDATE r SET v = v + 1 WHERE h = 1 AND r = 2; }
step b_ins19 { INSERT INTO r VALUES (1, 9, 0); }
step b_c     { COMMIT; }
step b_rb    { ROLLBACK; }

session c
setup { RESET ALL; SET statement_timeout = '30s'; }
step c_b     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step c_upd1  { UPDATE t SET v = v + 100 WHERE k = 1; }
step c_c     { COMMIT; }

# ---------------- L-7 ----------------

# case: id=L-7-1 kind=3 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: CON-1, RC-2  expect: a waits; row 1 = (10+1)*2 = 22
permutation b_b b_upd1 a_b a_upd1 b_c a_c a_show

# case: id=L-7-2 kind=3 other=P2 own=O0 timing=T4 level=RC shape=S1
# checks: CON-1, CON-2  expect: a waits; b rolls back; row 1 = 20; no error
permutation b_b b_upd1 a_b a_upd1 b_rb a_c a_show

# case: id=L-7-3 kind=3 other=P2 own=O0 timing=T3 level=RR shape=S1
# settings: context=later
# checks: CON-1, RR-2  expect: a waits; then 40001
permutation a_brr a_rd2 b_b b_upd1 a_upd1 b_c a_c a_show

# ---------------- L-9 ----------------

# case: id=L-9-1 kind=3 other=P6 own=O0 timing=T3 level=RC shape=S1
# checks: CON-2, LCK-9  expect: a completes right after b's ROLLBACK TO SAVEPOINT (before b_c); row 1 = 20
permutation b_b b_sp b_upd1 a_b a_upd1 b_rbsp b_c a_c a_show

# case: id=L-9-2 kind=3 other=P6 own=O0 timing=T3 level=RC shape=S1
# checks: CON-2, LCK-6  expect: a keeps waiting after b's ROLLBACK TO SAVEPOINT; completes after b_c; row 1 = 22
permutation b_b b_upd1 b_sp b_upd2 a_b a_upd1 b_rbsp b_c a_c a_show

# case: id=L-9-3 kind=3 other=P8 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: CON-3  expect: one session gets 40P01, the other completes
permutation a_b a_upd1 b_b b_upd2 a_upd2 b_upd1 a_c b_c a_show

# case: id=L-9-4 kind=3 other=P8 own=O0 timing=T3 level=RC shape=S1
# settings: context=later; placement=hash-split (rows 1 and 2 on different tablets)
# checks: CON-3  expect: one session gets 40P01, the other completes
permutation a_b a_hupd1 b_b b_hupd2 a_hupd2 b_hupd1 a_c b_c

# case: id=L-9-6 kind=3 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: context=later (third session)
# checks: CON-10  expect: a commits -> b completes, c still waits; b commits -> c completes; no 40P01; row 1 = 10*2+1+100 = 121
# YB: known failure #36996 (similar) (flaky); PostgreSQL 17 gives B gets the lock first then C; YB
#   gives waiters sometimes released out of order (c before b; b then hits statement_timeout, row 1
#   = 120); the expected file holds the PG17 outcome.
permutation a_b a_upd1 b_b b_upd1 c_b c_upd1 a_c b_c c_c a_show

# ---------------- L-10 ----------------

# case: id=L-10-1 kind=2 other=P2 own=O0 timing=T3 level=SER shape=range-pk
# checks: LCK-3  expect: b's RC UPDATE of (1,2) waits until a commits
permutation a_bser a_lkh1 b_b b_updr12 a_c b_c a_showr

# case: id=L-10-3 kind=1 other=P1 own=O0 timing=T3 level=SER shape=range-pk
# checks: LCK-3, SER-1  expect: no phantom in a (2 rows both reads); YB: b's INSERT (1,9) waits for a or 40001 (DEV-3); PG: no wait
# YB: deviation LCK-3; SER-1: PostgreSQL 17 gives no wait; no phantom; YB gives RC INSERT (1;9)
#   waits for SER reader (DEV-3); no phantom.
permutation a_bser a_rdh1 b_b b_ins19 a_rdh1 a_c b_c a_showr
