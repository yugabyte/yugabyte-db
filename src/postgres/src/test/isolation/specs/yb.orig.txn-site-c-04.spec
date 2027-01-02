# Site-derived YSQL transaction tests, group C: FK cache, ON CONFLICT, partitions, table/advisory
# locks and pg_locks (L-14..L-27). Each case was derived from a code site (the branch it must
# reach and the rule it checks are in its 'case:' / 'checks:' lines) and was validated on
# PostgreSQL 17 first; source C-04.spec. The expected output records today's YB behaviour,
# including known failures and deviations, which are marked with 'YB:' comments.
#
# Group C, spec 04: table locks (L-21), advisory locks (L-22), row locks on a
# table created in this transaction (L-23) and aborted-subtransaction intents
# (L-24). a is us; b the other session; c a third session.

setup
{
  DROP TABLE IF EXISTS t, nt CASCADE;
  DROP PROCEDURE IF EXISTS mk_nt();
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t VALUES (1, 1), (2, 1);
  CREATE PROCEDURE mk_nt() LANGUAGE plpgsql AS $$
  BEGIN
    CREATE TABLE nt (k int PRIMARY KEY, v int);
    INSERT INTO nt VALUES (1, 1);
    COMMIT;
    PERFORM * FROM nt WHERE k = 1 FOR UPDATE;
    -- gate: hold the row lock until session b releases advisory lock 50
    PERFORM pg_advisory_xact_lock(50);
  END $$;
}

teardown
{
  DROP TABLE IF EXISTS t, nt CASCADE;
  DROP PROCEDURE IF EXISTS mk_nt();
}

session a
setup          { RESET ALL; SET statement_timeout = '40s'; SET deadlock_timeout = '10s'; }
step a_rc      { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_ser     { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step a_sp      { SAVEPOINT s; }
step a_rbsp    { ROLLBACK TO SAVEPOINT s; }
step a_rel     { RELEASE SAVEPOINT s; }
step a_lt      { LOCK TABLE t IN ACCESS EXCLUSIVE MODE; }
step a_x1      { SELECT pg_advisory_xact_lock(1); }
step a_try1    { SELECT pg_try_advisory_lock(1); }
step a_s2lk    { SELECT pg_advisory_lock(2); }
step a_lk7     { SELECT pg_advisory_lock(7), v FROM t WHERE k = 1 FOR UPDATE; }
step a_unl7    { SELECT pg_advisory_unlock(7); }
step a_call    { CALL mk_nt(); }
step a_sel1    { SELECT v FROM t WHERE k = 1; }
step a_lock1   { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step a_upd1b   { UPDATE t SET v = v + 10 WHERE k = 1; }
step a_c       { COMMIT; }
step a_unall   { SELECT pg_advisory_unlock_all(); }

session b
setup          { RESET ALL; SET statement_timeout = '40s'; SET deadlock_timeout = '10ms'; }
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_selt    { SELECT * FROM t ORDER BY k; }
step b_x1      { SELECT pg_advisory_xact_lock(1); }
step b_xs1     { SELECT pg_advisory_xact_lock_shared(1); }
step b_tryx1   { SELECT pg_try_advisory_xact_lock(1); }
step b_try2    { SELECT pg_try_advisory_lock(2); }
step b_upd1    { UPDATE t SET v = v + 1 WHERE k = 1; }
step b_g50     { SELECT pg_advisory_lock(50); }
step b_ug50    { SELECT pg_advisory_unlock(50); }
step b_c       { COMMIT; }
step b_unall   { SELECT pg_advisory_unlock_all(); }

session c
setup          { RESET ALL; SET statement_timeout = '40s'; }
step c_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step c_xs1     { SELECT pg_advisory_xact_lock_shared(1); }
step c_try7    { SELECT pg_try_advisory_lock(7); }
step c_unl7    { SELECT pg_advisory_unlock_all(); }
step c_updnt   { UPDATE nt SET v = 2 WHERE k = 1; }
step c_nt      { SELECT * FROM nt; }
step c_c       { COMMIT; }
step c_t       { SELECT * FROM t ORDER BY k; }

# case: id=L-21-3 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-4; LCK-5  expect: after RELEASE SAVEPOINT b's SELECT waits until we commit
permutation a_rc a_sp a_lt a_rel b_selt a_c

# case: id=L-22-1 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-7  expect: our pg_advisory_xact_lock(1) waits until b commits
permutation b_begin b_x1 a_rc a_x1 b_c a_c

# case: id=L-22-2 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-7  expect: pg_try_advisory_lock(1) returns false at once
permutation b_begin b_x1 a_try1 b_c a_unall

# case: id=L-22-3 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-7  expect: two shared locks granted together; our exclusive waits for both holders
permutation b_begin b_xs1 c_begin c_xs1 a_rc a_x1 b_c c_c a_c

# case: id=L-22-4 kind=22 other=P5 own=O2 timing=T3 level=RC shape=S1
# checks: LCK-6; LCK-7  expect: after ROLLBACK TO, b gets the lock at once (true)
permutation a_rc a_sp a_x1 a_rbsp b_begin b_tryx1 b_c a_c

# case: id=L-22-5 kind=22 other=P5 own=O2 timing=T3 level=RC shape=S1
# checks: LCK-7  expect: the session lock is kept; b's pg_try_advisory_lock(2) returns false
permutation a_rc a_sp a_s2lk a_rbsp b_try2 a_c a_unall b_unall

# case: id=L-22-8 kind=22 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-7; RC-5  expect: after one pg_advisory_unlock(7) c can take lock 7 (true); false is at most RC-5
permutation b_begin b_upd1 a_rc a_lk7 b_c a_c a_unl7 c_try7 c_unl7 a_unall

# case: id=L-23-1 kind=2 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=after-commit; placement=new-table
# checks: LCK-1  expect: c's UPDATE of nt waits until the procedure ends
permutation b_g50 a_call c_updnt b_ug50 c_nt

# case: id=L-24-3 kind=1 other=P2 own=O2 timing=T3 level=SER shape=S1
# checks: SER-8  expect: b's UPDATE of the row we read waits until we end (DEV-3; PostgreSQL does not wait)
# YB: known failure #37017; PostgreSQL 17 gives does not wait (SSI); YB gives b UPDATE does not
#   wait.
permutation a_ser a_sp a_sel1 a_rbsp b_upd1 a_c c_t

# case: id=L-24-4 kind=2 other=P2 own=O2 timing=T3 level=RC shape=S1
# checks: LCK-6; LCK-9  expect: b's UPDATE proceeds right after ROLLBACK TO
permutation a_rc a_sp a_lock1 a_rbsp b_upd1 a_c c_t

# case: id=L-24-5 kind=3 other=P2 own=O2 timing=T3 level=RC shape=S1
# checks: LCK-9; TXN-6  expect: b's UPDATE proceeds right after ROLLBACK TO
permutation a_rc a_sp a_upd1b a_rbsp b_upd1 a_c c_t
