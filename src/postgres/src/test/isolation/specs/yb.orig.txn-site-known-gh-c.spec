# Known failures: site-derived YSQL transaction cases that YB gets wrong today, reported on GitHub;
# family C (commit). The expected output is PostgreSQL 17's correct answer, so this test fails on
# YB until the issues below are fixed. When a case passes, move it back to its source spec
# (yb.orig.txn-site-<source>) and drop its known-failure line.
#
# Cases (source, issue):
#   C-2-1 (E-01, #36996), C-2-4 (E-01, #36996), C-2-5 (E-01, #36996), C-3-4 (E-01, #39482), C-2-7
#   (E-01, #36996, flaky).

setup
{
  DROP TABLE IF EXISTS t CASCADE;
  DROP PROCEDURE IF EXISTS pchain();
  DO $$ BEGIN
    EXECUTE 'CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))';
  EXCEPTION WHEN syntax_error THEN
    CREATE TABLE t (k int PRIMARY KEY, v int);
  END $$;
  INSERT INTO t VALUES (0, 0), (1, 10), (2, 20), (3, 30);
  CREATE PROCEDURE pchain() LANGUAGE plpgsql AS $$
  DECLARE x int; y int;
  BEGIN
    COMMIT;
    SET TRANSACTION ISOLATION LEVEL REPEATABLE READ;
    COMMIT AND CHAIN;
    SELECT v INTO x FROM t WHERE k = 1;
    PERFORM pg_advisory_lock(55);
    PERFORM pg_advisory_unlock(55);
    SELECT v INTO y FROM t WHERE k = 1;
    RAISE NOTICE 'iso=% x=% y=%', current_setting('transaction_isolation'), x, y;
  END $$;
}

teardown
{
  DROP TABLE IF EXISTS t CASCADE;
  DROP PROCEDURE IF EXISTS pchain();
}

# o: the other session; for C-1-1 it cancels a's transaction; for C-2 it fails.
session o
setup         { SET lock_timeout = '30s'; }
step o_rc     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step o_upd1   { UPDATE t SET v = v + 1 WHERE k = 1; }
step o_lock   { LOCK TABLE t IN ACCESS EXCLUSIVE MODE; }
step o_adv    { SELECT pg_advisory_xact_lock(101), pg_advisory_lock(102); }
step o_fail   { SELECT 1/0; }
step o_rb     { ROLLBACK; }
step o_unl    { SELECT pg_advisory_unlock_all(); }

# a: our session.
session a
setup         { SET lock_timeout = '30s'; }
step a_rc     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_upd1   { UPDATE t SET v = v + 100 WHERE k = 1; }
step a_lock   { LOCK TABLE t IN ACCESS EXCLUSIVE MODE; }
step a_adv    { SELECT pg_try_advisory_xact_lock(101) AS xact_free, pg_try_advisory_lock(102) AS session_free; }
step a_c      { COMMIT; }

# z: third session.
session z
setup         { SET lock_timeout = '30s'; }
step z_rc     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step z_upd1   { UPDATE t SET v = v + 1000 WHERE k = 1; }
step z_c      { COMMIT; }

# c, d: chained transactions.
session c
setup         { SET lock_timeout = '30s'; }
step c_ser    { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step c_one    { SELECT 1; }
step c_cch    { COMMIT AND CHAIN; }
step c_sum    { SELECT sum(v) FROM t WHERE k IN (1, 2); }
step c_w1     { UPDATE t SET v = v - 5 WHERE k = 1; }
step c_c      { COMMIT; }

session d
setup         { SET lock_timeout = '30s'; }
step d_ser    { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step d_one    { SELECT 1; }
step d_cch    { COMMIT AND CHAIN; }
step d_sum    { SELECT sum(v) FROM t WHERE k IN (1, 2); }
step d_w2     { UPDATE t SET v = v - 5 WHERE k = 2; }
step d_c      { COMMIT; }

# b: plain writer and advisory gate holder.
session b
step b_sel    { SELECT * FROM t ORDER BY k; }

# known-failure: category=gh issue=#36996 family=C (commit)
# case: id=C-2-1 kind=3 other=P2 own=O0 timing=T5 level=RC shape=S1
# settings: context=later
# checks: TXN-8  expect: a_upd1 completes right after o_fail (PG17), not after o_rb
# YB: known failure #36996; PostgreSQL 17 gives a_upd1 runs at once after o's failed statement; YB
#   gives a_upd1 waits until o's ROLLBACK.
permutation o_rc o_upd1 o_fail a_rc a_upd1 o_rb a_c b_sel

# known-failure: category=gh issue=#36996 family=C (commit)
# case: id=C-2-4 kind=22 other=P5 own=O0 timing=T5 level=RC shape=S1
# settings: context=later
# checks: TXN-8  expect: a_lock granted at once after o_fail (PG17)
# YB: known failure #36996; PostgreSQL 17 gives granted at once; YB gives LOCK TABLE waits until
#   o's ROLLBACK.
permutation o_rc o_lock o_fail a_rc a_lock o_rb a_c

# known-failure: category=gh issue=#36996 family=C (commit)
# case: id=C-2-5 kind=22 other=P5 own=O0 timing=T5 level=RC shape=S1
# settings: context=later
# checks: TXN-8  expect: after o_fail, xact lock 101 is free (t), session lock 102 still held (f)
# YB: known failure #36996; PostgreSQL 17 gives xact lock free (t), session lock held (f); YB
#   gives xact lock 101 still held (f), session lock 102 held (f).
permutation o_rc o_adv o_fail a_rc a_adv o_rb o_unl a_c

# known-failure: category=gh issue=#39482 family=C (commit)
# case: id=C-3-4 kind=3 other=P8 own=O6 timing=T3 level=SER shape=S1
# checks: SER-1  expect: write skew in chained SER txns: one side waits or fails (40001/40P01); never both commit
# YB: known failure #39482; PostgreSQL 17 gives d's COMMIT fails 40001; only one update; YB gives
#   both chained SER txns commit: write skew (rows 1=5, 2=15).
permutation c_ser c_one c_cch d_ser d_one d_cch c_sum d_sum c_w1 d_w2 c_c d_c b_sel

# known-failure: category=gh issue=#36996 family=C (commit) flaky
# case: id=C-2-7 kind=3 other=P2 own=O0 timing=T5 level=RC shape=S1
# settings: context=later
# Placed last: on YB the waiters may be released out of order; then a_c waits
# behind z and the tester stalls on this permutation.
# checks: CON-10  expect: a proceeds after o_fail; z proceeds after a_c; no 40P01
# YB: known failure #36996; PostgreSQL 17 gives a proceeds at o's failure; z after a_c; YB gives a
#   waits until o's ROLLBACK; then z sometimes gets the row before a (2 of 3 runs), and a's
#   lock_timeout=30s never fires.
permutation o_rc o_upd1 a_rc a_upd1 z_rc z_upd1 o_fail o_rb a_c z_c b_sel
