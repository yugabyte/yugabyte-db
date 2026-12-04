# Site-derived YSQL transaction tests, group F: single-shard fast path (F sites). Each case was
# derived from a code site (the branch it must reach and the rule it checks are in its 'case:' /
# 'checks:' lines) and was validated on PostgreSQL 17 first; source F-01.spec. The expected output
# records today's YB behaviour, including known failures and deviations, which are marked with
# 'YB:' comments.
#
# Group F, spec 01: single-row fast path conflict handling (F-1, F-8, F-9, F-10, F-11, F-12).
# Session a runs the statement under test in autocommit (one statement per step), so the
# fast path gate sees one statement outside a transaction block. Session b is the other
# transaction and always uses an explicit READ COMMITTED block.

setup
{
  DROP TABLE IF EXISTS t, tp CASCADE;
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
  INSERT INTO tp VALUES (1, 1);
}

teardown
{
  DROP TABLE IF EXISTS t, tp CASCADE;
}

session a
setup
{
  RESET ALL;
  SET statement_timeout = '20s';
  SET lock_timeout = '20s';
}
step a_rr      { SET default_transaction_isolation = 'repeatable read'; }
step a_ser     { SET default_transaction_isolation = 'serializable'; }
step a_ins5    { INSERT INTO t VALUES (5, 5); }
step a_ins1    { INSERT INTO t VALUES (1, 100); }
step a_inc     { UPDATE t SET v = v + 1 WHERE k = 1; }
step a_set2    { UPDATE t SET v = 2 WHERE k = 1; }
step a_del1    { DELETE FROM t WHERE k = 1; }
step a_insp5   { INSERT INTO tp VALUES (5, 5); }
step a_sel     { SELECT * FROM t ORDER BY k; }
step a_selp    { SELECT * FROM tp ORDER BY k; }

session b
setup
{
  RESET ALL;
  SET statement_timeout = '20s';
  SET lock_timeout = '20s';
}
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_ins5    { INSERT INTO t VALUES (5, 55); }
step b_insp5   { INSERT INTO tp VALUES (5, 55); }
step b_inc     { UPDATE t SET v = v + 10 WHERE k = 1; }
step b_del1    { DELETE FROM t WHERE k = 1; }
step b_ks      { SELECT * FROM t WHERE k = 1 FOR KEY SHARE; }
step b_fu      { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step b_sp      { SAVEPOINT s; }
step b_rbsp    { ROLLBACK TO SAVEPOINT s; }
step b_lock    { LOCK TABLE t IN ACCESS EXCLUSIVE MODE; }
step b_ins5c   { INSERT INTO t VALUES (5, 55); }
step b_c       { COMMIT; }
step b_rb      { ROLLBACK; }

# case: id=F-1-1 kind=23 other=P1 own=O0 timing=T3 level=RC shape=S1
# settings: context=autocommit
# checks: INT-1  expect: waits, then 23505
permutation b_begin b_ins5 a_ins5 b_c a_sel

# case: id=F-8-3 kind=23 other=P1 own=O0 timing=T1 level=RC shape=S1
# settings: context=autocommit
# checks: INT-1  expect: 23505 at the INSERT
permutation b_ins5c a_ins5 a_sel

# case: id=F-9-1 kind=23 other=P2 own=O0 timing=T3 level=RR shape=S1
# settings: context=autocommit
# checks: CON-8  expect: waits, then builds on b's commit (v=12); no 40001 (DEV-11; PG17 gives 40001)
# YB: deviation DEV-11/CON-8: PostgreSQL 17 gives waits, then 40001; YB gives waits, then v=12, no
#   error.
permutation a_rr b_begin b_inc a_inc b_c a_sel

# case: id=F-10-1 kind=23 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=autocommit
# checks: CON-8  expect: waits, then applies on top of the committed row (v=12)
permutation b_begin b_inc a_inc b_c a_sel

# case: id=F-10-2 kind=23 other=P2 own=O0 timing=T3 level=SER shape=S1
# settings: context=autocommit
# checks: CON-8  expect: waits, then applies on top (v=12) (DEV-11; PG17 gives 40001)
# YB: deviation DEV-11: PostgreSQL 17 gives waits, then 40001; YB gives waits, then v=12, no
#   error.
permutation a_ser b_begin b_inc a_inc b_c a_sel

# case: id=F-10-3 kind=23 other=P4 own=O0 timing=T3 level=RC shape=S1
# settings: context=autocommit
# checks: CON-1  expect: waits, then DELETE 0; no error
permutation b_begin b_del1 a_del1 b_c a_sel

# case: id=F-10-4 kind=23 other=P4 own=O0 timing=T4 level=RC shape=S1
# settings: context=autocommit
# checks: INT-1  expect: waits, then 23505 because the row is still there
permutation b_begin b_del1 a_ins1 b_rb a_sel

# case: id=F-10-5 kind=23 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: context=autocommit
# checks: LCK-2  expect: the UPDATE does not wait
permutation b_begin b_ks a_set2 b_c a_sel

# case: id=F-10-6 kind=23 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: context=autocommit
# checks: CON-1  expect: waits until the locker commits, then applies (v=2)
permutation b_begin b_fu a_set2 b_c a_sel

# case: id=F-10-7 kind=23 other=P6 own=O0 timing=T3 level=RC shape=S1
# settings: context=autocommit
# checks: CON-2  expect: the INSERT does not wait and succeeds
permutation b_begin b_sp b_ins5 b_rbsp a_ins5 b_c a_sel

# case: id=F-11-2 kind=23 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: context=autocommit
# checks: CON-3  expect: no hang; one side gets 40P01 or the autocommit write is retried
permutation b_begin b_inc a_set2 b_lock b_c a_sel

# case: id=F-12-2 kind=23 other=P1 own=O0 timing=T3 level=RC shape=S1
# settings: placement=partitioned
# checks: INT-1  expect: waits, then 23505
permutation b_begin b_insp5 a_insp5 b_c a_selp
