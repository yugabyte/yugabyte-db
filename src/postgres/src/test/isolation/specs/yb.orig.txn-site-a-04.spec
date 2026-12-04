# Site-derived YSQL transaction tests, group A: read time and read points (T sites). Each case was
# derived from a code site (the branch it must reach and the rule it checks are in its 'case:' /
# 'checks:' lines) and was validated on PostgreSQL 17 first; source A-04.spec. The expected output
# records today's YB behaviour, including known failures and deviations, which are marked with
# 'YB:' comments.
#
# Group A, file 04: ON CONFLICT arbiter reads (T-16).
# vgate_at(g, n): VOLATILE; waits on advisory lock 1 (held by b) when g = n.

setup
{
  DROP TABLE IF EXISTS t, u CASCADE;
  DROP FUNCTION IF EXISTS vgate_at(int, int);
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t SELECT g, g * 10 FROM generate_series(1, 6) g;
  CREATE TABLE u (k int PRIMARY KEY, v int);
  CREATE FUNCTION vgate_at(int, int) RETURNS bool LANGUAGE plpgsql VOLATILE AS $$
  BEGIN
    IF $1 = $2 THEN
      PERFORM pg_advisory_lock_shared(1);
      PERFORM pg_advisory_unlock_shared(1);
    END IF;
    RETURN true;
  END $$;
}

teardown
{
  DROP TABLE IF EXISTS t, u CASCADE;
  DROP FUNCTION IF EXISTS vgate_at(int, int);
}

session a
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; }
step a_rr     { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_ser    { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step a_sel    { SELECT k, v FROM t WHERE k = 1; }
step a_sleep  { SELECT pg_sleep(0.7) IS NULL AS slept; }
step a_upsg   { INSERT INTO u SELECT k, 100 FROM t WHERE k = 1 AND vgate_at(k, 1) ON CONFLICT (k) DO UPDATE SET v = u.v + 1000; }
step a_nothg  { INSERT INTO u SELECT k, 100 FROM t WHERE k = 1 AND vgate_at(k, 1) ON CONFLICT (k) DO NOTHING; }
step a_ups    { INSERT INTO u VALUES (1, 100) ON CONFLICT (k) DO UPDATE SET v = u.v + 1000; }
step a_show   { SELECT k, v FROM u ORDER BY k; }
step a_c      { COMMIT; }

# S2: arbiter batches of 2 rows; the gate sits on row 3, key 5 is in batch 3
session a2
setup
{
  SET lock_timeout = '20s'; SET statement_timeout = '60s';
  SELECT count(set_config(name, '2', false)) FROM pg_settings WHERE name = 'yb_insert_on_conflict_read_batch_size';
}
step a2_ups   { INSERT INTO u SELECT g, 100 FROM generate_series(1, 8) g WHERE vgate_at(g, 3) ON CONFLICT (k) DO UPDATE SET v = u.v + 1000; }

# batching off
session a0
setup
{
  SET lock_timeout = '20s'; SET statement_timeout = '60s';
  SELECT count(set_config(name, '0', false)) FROM pg_settings WHERE name = 'yb_insert_on_conflict_read_batch_size';
}
step a0_upsg  { INSERT INTO u SELECT k, 100 FROM t WHERE k = 1 AND vgate_at(k, 1) ON CONFLICT (k) DO UPDATE SET v = u.v + 1000; }

session b
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; }
step b_begin  { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_gate   { SELECT pg_advisory_xact_lock(1); }
step b_ins1   { INSERT INTO u VALUES (1, 1); }
step b_ins5   { INSERT INTO u VALUES (5, 5); }
step b_c      { COMMIT; }

# case: id=T-16-1 kind=5 other=P1 own=O0 timing=T2 level=RC shape=S1
# checks: RC-7, INT-5  expect: u(1) = 1001; no 23505 or 40001
permutation b_begin b_gate b_ins1 a_upsg b_c a_show

# case: id=T-16-2 kind=5 other=P1 own=O0 timing=T2 level=RC shape=S2
# settings: yb_insert_on_conflict_read_batch_size=2
# checks: RC-7, INT-14  expect: key 5 = 1005; every other key 100
permutation b_begin b_gate b_ins5 a2_ups b_c a_show

# case: id=T-16-3 kind=5 other=P1 own=O0 timing=T2 level=RC shape=S1
# checks: INT-5  expect: DO NOTHING skips; u(1) = 1; no error
permutation b_begin b_gate b_ins1 a_nothg b_c a_show

# case: id=T-16-4 kind=5 other=P1 own=O0 timing=T2 level=RC shape=S1
# settings: batching=batch-off
# checks: RC-7, INT-5  expect: u(1) = 1001; no error
permutation b_begin b_gate b_ins1 a0_upsg b_c a_show

# case: id=T-16-5 kind=5 other=P1 own=O0 timing=T3 level=RC shape=S1
# checks: RC-7, CON-1, INT-1  expect: waits for b, then u(1) = 1001
permutation b_begin b_ins1 a_ups b_c a_show

# case: id=T-16-6 kind=5 other=P1 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: INT-5, RR-2  expect: 40001
permutation a_rr a_sel b_ins1 a_ups a_c a_show
permutation a_rr a_sel a_sleep b_ins1 a_ups a_c a_show

# case: id=T-16-7 kind=5 other=P1 own=O0 timing=T2 level=SER shape=S1
# settings: context=later
# checks: SER-1, INT-5  expect: u(1) = 1001, or 40001; never 23505
permutation a_ser a_sel b_ins1 a_ups a_c a_show
