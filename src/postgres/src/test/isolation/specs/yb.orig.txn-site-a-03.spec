# Site-derived YSQL transaction tests, group A: read time and read points (T sites). Each case was
# derived from a code site (the branch it must reach and the rule it checks are in its 'case:' /
# 'checks:' lines) and was validated on PostgreSQL 17 first; source A-03.spec. The expected output
# records today's YB behaviour, including known failures and deviations, which are marked with
# 'YB:' comments.
#
# Group A, file 03: read points of FK checks, FK actions and deferred checks (T-3, T-12, T-13, T-15).
# vgate(n): VOLATILE; waits on advisory lock 1 (held by b) when called with n = 1. Used per row
# after the statement already read a row, so YB has picked the statement's read time.

setup
{
  DROP TABLE IF EXISTS t, p, c, pn, cn, c2, pp, cpp, pc, cc, g0, g1, g2, pm, cm, pd, cd CASCADE;
  DROP FUNCTION IF EXISTS vgate(int);
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t SELECT g, g * 10 FROM generate_series(1, 6) g;
  CREATE FUNCTION vgate(int) RETURNS bool LANGUAGE plpgsql VOLATILE AS $$
  BEGIN
    IF $1 = 1 THEN
      PERFORM pg_advisory_lock_shared(1);
      PERFORM pg_advisory_unlock_shared(1);
    END IF;
    RETURN true;
  END $$;
  -- plain FK, batched check (T-12) and cascade parent for T-3-1
  CREATE TABLE p (k int PRIMARY KEY);
  INSERT INTO p SELECT generate_series(1, 4);
  CREATE TABLE c (k int PRIMARY KEY, pref int REFERENCES p ON DELETE CASCADE);
  -- NO ACTION (T-3-2)
  CREATE TABLE pn (k int PRIMARY KEY);
  INSERT INTO pn VALUES (1);
  CREATE TABLE cn (k int PRIMARY KEY, pref int REFERENCES pn);
  -- table for ADD FOREIGN KEY (T-3-3)
  CREATE TABLE c2 (k int PRIMARY KEY, pref int);
  INSERT INTO c2 VALUES (1, 1);
  -- partitioned parent (T-3-4)
  CREATE TABLE pp (k int PRIMARY KEY) PARTITION BY RANGE (k);
  CREATE TABLE pp1 PARTITION OF pp FOR VALUES FROM (0) TO (100);
  INSERT INTO pp VALUES (1);
  CREATE TABLE cpp (k int PRIMARY KEY, pref int REFERENCES pp);
  -- cascade parent for T-13-1
  CREATE TABLE pc (k int PRIMARY KEY);
  INSERT INTO pc VALUES (1), (2);
  CREATE TABLE cc (k int PRIMARY KEY, pref int REFERENCES pc ON DELETE CASCADE);
  -- three-level cascade (T-13-2)
  CREATE TABLE g0 (k int PRIMARY KEY);
  CREATE TABLE g1 (k int PRIMARY KEY, pref int REFERENCES g0 ON DELETE CASCADE);
  CREATE TABLE g2 (k int PRIMARY KEY, pref int REFERENCES g1 ON DELETE CASCADE);
  INSERT INTO g0 VALUES (1); INSERT INTO g1 VALUES (10, 1); INSERT INTO g2 VALUES (100, 10);
  -- FK with mismatched types: SPI fallback (T-13-3, T-13-4)
  CREATE TABLE pm (k int PRIMARY KEY);
  INSERT INTO pm VALUES (8);
  CREATE TABLE cm (k int PRIMARY KEY, pref bigint REFERENCES pm);
  -- deferred FK (T-15)
  CREATE TABLE pd (k int PRIMARY KEY);
  INSERT INTO pd SELECT generate_series(1, 4);
  CREATE TABLE cd (k int PRIMARY KEY, pref int REFERENCES pd DEFERRABLE INITIALLY DEFERRED);
}

teardown
{
  DROP TABLE IF EXISTS t, p, c, pn, cn, c2, pp, cpp, pc, cc, g0, g1, g2, pm, cm, pd, cd CASCADE;
  DROP FUNCTION IF EXISTS vgate(int);
}

session a
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; }
step a_rc     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_rr     { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_sel    { SELECT k, v FROM t WHERE k = 1; }
step a_sleep  { SELECT pg_sleep(0.7) IS NULL AS slept; }
step a_delp_cas { DELETE FROM p WHERE k = 1; }
step a_show_c { SELECT 'c' AS tbl, k, pref FROM c ORDER BY k; }
step a_delpn  { DELETE FROM pn WHERE k = 1; }
step a_addfk  { ALTER TABLE c2 ADD FOREIGN KEY (pref) REFERENCES p; }
step a_inscpp { INSERT INTO cpp VALUES (1, 5); }
step a_c12_1  { INSERT INTO c SELECT 100, k FROM p WHERE k = 2 AND vgate(1); }
step a_c12_2  { INSERT INTO c SELECT 101, 5 FROM t WHERE k = 1 AND vgate(1); }
step a_c12_3  { INSERT INTO c VALUES (102, 6); }
step a_delpc  { DELETE FROM pc WHERE k = 1 AND vgate(1); }
step a_show_cc { SELECT 'cc' AS tbl, k, pref FROM cc ORDER BY k; }
step a_delg0  { DELETE FROM g0 WHERE k = 1; }
step a_show_g { SELECT 'g1' AS tbl, k FROM g1 UNION ALL SELECT 'g2', k FROM g2 ORDER BY 1, 2; }
step a_inscm7 { INSERT INTO cm SELECT 300, 7 FROM t WHERE k = 1 AND vgate(1); }
step a_inscm8 { INSERT INTO cm VALUES (301, 8); }
step a_cd1    { INSERT INTO cd VALUES (400, 1); }
step a_cd2    { INSERT INTO cd VALUES (401, 2); }
step a_cd9    { INSERT INTO cd VALUES (402, 9); }
step a_cd3    { INSERT INTO cd VALUES (403, 3); }
step a_show_cd { SELECT 'cd' AS tbl, k, pref FROM cd ORDER BY k; }
step a_c      { COMMIT; }
step a_rb     { ROLLBACK; }

session b
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; }
step b_begin  { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_gate   { SELECT pg_advisory_xact_lock(1); }
step b_insc   { INSERT INTO c VALUES (200, 1); }
step b_inscn  { INSERT INTO cn VALUES (200, 1); }
step b_orphan { INSERT INTO c2 VALUES (2, 99); }
step b_inspp  { INSERT INTO pp VALUES (5); }
step b_delp2  { DELETE FROM p WHERE k = 2; }
step b_insp5  { INSERT INTO p VALUES (5); }
step b_insp6  { INSERT INTO p VALUES (6); }
step b_inscc  { INSERT INTO cc VALUES (200, 1); }
step b_insg2  { INSERT INTO g2 VALUES (101, 10); }
step b_inspm7 { INSERT INTO pm VALUES (7); }
step b_delpm8 { DELETE FROM pm WHERE k = 8; }
step b_delpd1 { DELETE FROM pd WHERE k = 1; }
step b_delpd2 { DELETE FROM pd WHERE k = 2; }
step b_inspd9 { INSERT INTO pd VALUES (9); }
step b_delpd3 { DELETE FROM pd WHERE k = 3; }
step b_c      { COMMIT; }

# case: id=T-3-1 kind=9 other=P1 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: RR-2, INT-3  expect: 40001 on the parent DELETE (PG17 crosscheck); child 200 survives
# YB: known failure BUG-2; PostgreSQL 17 gives 40001; child survives; YB gives DELETE succeeds;
#   child committed after snapshot deleted silently.
permutation a_rr a_sel b_insc a_delp_cas a_c a_show_c
permutation a_rr a_sel a_sleep b_insc a_delp_cas a_c a_show_c

# case: id=T-3-2 kind=9 other=P1 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: INT-3  expect: 23503 on the parent DELETE
permutation a_rr a_sel b_inscn a_delpn a_c
permutation a_rr a_sel a_sleep b_inscn a_delpn a_c

# case: id=T-3-3 kind=19 other=P1 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: DDL-8, INT-2  expect: ADD FOREIGN KEY fails with 23503
permutation a_rr a_sel b_orphan a_addfk a_c
permutation a_rr a_sel a_sleep b_orphan a_addfk a_c

# case: id=T-3-4 kind=8 other=P1 own=O0 timing=T1 level=RR shape=partitioned-parent
# settings: context=later
# checks: INT-2  expect: child INSERT succeeds (PG17 finds the new parent through the latest snapshot)
# YB: known failure new; PostgreSQL 17 gives INSERT succeeds; YB gives child INSERT fails 40001.
permutation a_rr a_sel b_inspp a_inscpp a_c
permutation a_rr a_sel a_sleep b_inspp a_inscpp a_c

# case: id=T-12-1 kind=7 other=P4 own=O0 timing=T2 level=RC shape=S1
# checks: INT-2, RC-2  expect: 23503; no orphan child
# YB: deviation RC-2/INT-2: PostgreSQL 17 gives 23503; YB gives waits, then INSERT 0 rows, no
#   error; no orphan (both runs).
permutation b_begin b_gate b_delp2 a_c12_1 b_c a_show_c

# case: id=T-12-2 kind=7 other=P1 own=O0 timing=T2 level=RC shape=S1
# checks: INT-2  expect: child INSERT succeeds (PG17 RI query takes a fresh RC snapshot)
permutation b_begin b_gate b_insp5 a_c12_2 b_c a_show_c

# case: id=T-12-3 kind=7 other=P1 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: INT-2  expect: 23503 (parent not in the snapshot)
# YB: known failure run1203:g7-F2; PostgreSQL 17 gives 23503; YB gives 40001.
permutation a_rr a_sel b_insp6 a_c12_3 a_c
permutation a_rr a_sel a_sleep b_insp6 a_c12_3 a_c

# case: id=T-13-1 kind=9 other=P1 own=O0 timing=T2 level=RC shape=S1
# checks: INT-3  expect: child 200 committed after the DELETE started is cascaded too; no orphan
permutation b_begin b_gate b_inscc a_delpc b_c a_show_cc

# case: id=T-13-2 kind=9 other=P1 own=O0 timing=T1 level=RR shape=S3
# settings: context=later
# checks: RR-2, INT-3, INT-14  expect: 40001 (PG17 crosscheck fails at level 2); g2 row 101 survives
# YB: known failure BUG-2; PostgreSQL 17 gives 40001; row survives; YB gives DELETE succeeds; g2
#   row 101 (after snapshot) deleted at level 2.
permutation a_rr a_sel b_insg2 a_delg0 a_c a_show_g
permutation a_rr a_sel a_sleep b_insg2 a_delg0 a_c a_show_g

# case: id=T-13-3 kind=8 other=P1 own=O0 timing=T2 level=RC shape=fk-type-mismatch
# checks: INT-2  expect: child INSERT succeeds
permutation b_begin b_gate b_inspm7 a_inscm7 b_c

# case: id=T-13-4 kind=8 other=P4 own=O0 timing=T1 level=RR shape=fk-type-mismatch
# settings: context=later
# checks: RR-2  expect: 40001 (contract fix CF-1)
permutation a_rr a_sel b_delpm8 a_inscm8 a_c
permutation a_rr a_sel a_sleep b_delpm8 a_inscm8 a_c

# case: id=T-15-1 kind=10 other=P4 own=O0 timing=T3 level=RC shape=S1
# checks: INT-4, RET-8  expect: COMMIT waits, then 23503; nothing persists
permutation b_begin b_delpd1 a_rc a_cd1 a_c b_c a_show_cd

# case: id=T-15-2 kind=10 other=P4 own=O0 timing=T2 level=RC shape=S1
# checks: INT-4  expect: COMMIT fails with 23503
permutation a_rc a_cd2 b_delpd2 a_c a_show_cd

# case: id=T-15-3 kind=10 other=P1 own=O0 timing=T2 level=RC shape=S1
# checks: INT-4  expect: COMMIT succeeds
permutation a_rc a_cd9 b_inspd9 a_c a_show_cd

# case: id=T-15-4 kind=10 other=P4 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: INT-4, RR-2  expect: COMMIT fails with 40001 (contract fix CF-1)
permutation a_rr a_sel b_delpd3 a_cd3 a_c a_show_cd
permutation a_rr a_sel a_sleep b_delpd3 a_cd3 a_c a_show_cd
