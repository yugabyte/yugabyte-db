# Site-derived YSQL transaction tests, group E: commit, abort and query-layer retry (C, R and G
# sites). Each case was derived from a code site (the branch it must reach and the rule it checks
# are in its 'case:' / 'checks:' lines) and was validated on PostgreSQL 17 first; source
# E-01.spec. The expected output records today's YB behaviour, including known failures and
# deviations, which are marked with 'YB:' comments.
#
# Group E, spec 01: commit/abort sites C-1, C-2, C-3.
# t is range-keyed on YB (hash PK on PG, where heap order is insertion order).
# C-2 permutations put the failing session's ROLLBACK before the waiters'
# later steps, so PG shows the waiter finishing right after the failed
# statement and YB (if it keeps the locks) right after the ROLLBACK.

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
step o_rr     { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step o_ser    { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step o_upd1   { UPDATE t SET v = v + 1 WHERE k = 1; }
step o_sel1   { SELECT v FROM t WHERE k = 1; }
step o_sp     { SAVEPOINT s; }
step o_fail   { SELECT 1/0; }
step o_rb     { ROLLBACK; }
step o_cancel {
  DO $$ DECLARE r boolean; BEGIN
    EXECUTE 'SELECT yb_cancel_transaction(yb_backend_xid) FROM pg_stat_activity
             WHERE datname = current_database() AND pid <> pg_backend_pid()
               AND state = ''idle in transaction''' INTO r;
    RAISE NOTICE 'cancelled: %', r;
  EXCEPTION WHEN undefined_function OR undefined_column THEN
    RAISE NOTICE 'yb_cancel_transaction not available';
  END $$;
}

# a: our session.
session a
setup         { SET lock_timeout = '30s'; }
step a_rc     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_ins    { INSERT INTO t VALUES (10, 100), (11, 110); }
step a_upd1   { UPDATE t SET v = v + 100 WHERE k = 1; }
step a_c      { COMMIT; }

# c, d: chained transactions.
session c
setup         { SET lock_timeout = '30s'; }
step c_rr     { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step c_one    { SELECT 1; }
step c_fail   { SELECT 1/0; }
step c_sp     { SAVEPOINT s; }
step c_rbch   { ROLLBACK AND CHAIN; }
step c_cch    { COMMIT AND CHAIN; }
step c_read   { SELECT current_setting('transaction_isolation') AS iso, v FROM t WHERE k = 1; }
step c_call   { CALL pchain(); }
step c_c      { COMMIT; }

# b: plain writer and advisory gate holder.
session b
step b_upd    { UPDATE t SET v = v + 1 WHERE k = 1; }
step b_lock   { SELECT pg_advisory_lock(55); }
step b_unlock { SELECT pg_advisory_unlock(55); }
step b_sel    { SELECT * FROM t ORDER BY k; }

# ---------------- C-1 ----------------

# case: id=C-1-1 kind=3 other=none own=O0 timing=- level=RC shape=S1
# checks: TXN-4  expect: COMMIT returns an error (40001 class); none of a's writes visible. PG has no yb_cancel_transaction (n/a there).
permutation a_rc a_ins a_upd1 o_cancel a_c b_sel

# ---------------- C-2 ----------------

# case: id=C-2-2 kind=3 other=P2 own=O0 timing=T5 level=RR shape=S1
# settings: context=later
# checks: TXN-8  expect: a_upd1 completes right after o_fail
permutation o_rr o_upd1 o_fail a_rc a_upd1 o_rb a_c b_sel

# case: id=C-2-3 kind=1 other=P2 own=O0 timing=T5 level=SER shape=S1
# settings: context=later
# checks: TXN-8  expect: a_upd1 (row o only read) completes at once after o_fail
permutation o_ser o_sel1 o_fail a_rc a_upd1 o_rb a_c b_sel

# case: id=C-2-6 kind=3 other=P2 own=O2 timing=T5 level=RC shape=S1
# settings: context=later
# checks: TXN-6  expect: a_upd1 waits until o_rb (failure inside the savepoint keeps earlier locks)
permutation o_rc o_upd1 o_sp o_fail a_rc a_upd1 o_rb a_c b_sel

# ---------------- C-3 ----------------

# case: id=C-3-2 kind=1 other=P2 own=O6 timing=T2 level=RR shape=S1
# checks: TXN-9  expect: chained txn is repeatable read; both c_read return the same v (10)
permutation c_rr c_one c_rbch c_read b_upd c_read c_c

# case: id=C-3-3 kind=1 other=P2 own=O6 timing=T2 level=RR shape=S1
# checks: TXN-9  expect: after a failed statement, ROLLBACK AND CHAIN gives RR; both reads return 10
permutation c_rr c_fail c_rbch c_read b_upd c_read c_c

# case: id=C-3-8 kind=1 other=P2 own=O6 timing=T2 level=RR shape=S1
# checks: TXN-9  expect: COMMIT AND CHAIN with an open savepoint keeps RR; both reads return 10
permutation c_rr c_sp c_one c_cch c_read b_upd c_read c_c

# case: id=C-3-7 kind=1 other=P2 own=O6 timing=T2 level=RR shape=S1
# settings: context=after-commit
# checks: TXN-9  expect: NOTICE iso=repeatable read x=10 y=10
permutation b_lock c_call b_upd b_unlock b_sel
