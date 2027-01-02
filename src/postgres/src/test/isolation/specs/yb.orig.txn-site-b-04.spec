# Site-derived YSQL transaction tests, group B: row locks, wait policy, wait queue and FK checks
# (L-1..L-13). Each case was derived from a code site (the branch it must reach and the rule it
# checks are in its 'case:' / 'checks:' lines) and was validated on PostgreSQL 17 first; source
# B-04.spec. The expected output records today's YB behaviour, including known failures and
# deviations, which are marked with 'YB:' comments.
#
# Group B, foreign-key check sites L-11 (RI_FKey_check: batched lookup vs SPI,
# partition routing, unique-index target), L-12 (AfterTriggerSaveEvent: FK
# intents per row, deferred vs immediate) and L-13 (FK reference cache).
# Session a inserts or updates child rows; b changes parent rows.
# cm.pid is float4 against a float8 parent key: not on YB's whitelist of
# FK/PK type pairs, so YB checks it through SPI (yb_cast_paths_valid false).

setup
{
  DO $$ BEGIN PERFORM set_config('yb_use_hash_splitting_by_default', 'false', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
  DROP TABLE IF EXISTS c, c3, p, cm, pm, cp, pp, cu, pu;
  CREATE TABLE p (id int PRIMARY KEY, v int);
  INSERT INTO p SELECT g, 0 FROM generate_series(1, 6) g;
  CREATE TABLE c (id int PRIMARY KEY, pid int REFERENCES p, v int);
  INSERT INTO c VALUES (100, 6, 0);
  CREATE TABLE c3 (id int PRIMARY KEY, p1 int REFERENCES p, p2 int REFERENCES p DEFERRABLE INITIALLY DEFERRED);
  CREATE TABLE pm (id float8 PRIMARY KEY);
  INSERT INTO pm VALUES (1), (2);
  CREATE TABLE cm (id int PRIMARY KEY, pid float4 REFERENCES pm);
  CREATE TABLE pp (id int PRIMARY KEY) PARTITION BY RANGE (id);
  CREATE TABLE pp1 PARTITION OF pp FOR VALUES FROM (0) TO (10);
  CREATE TABLE pp2 PARTITION OF pp FOR VALUES FROM (10) TO (100);
  INSERT INTO pp VALUES (1), (15);
  CREATE TABLE cp (id int PRIMARY KEY, pid int REFERENCES pp);
  CREATE TABLE pu (id int PRIMARY KEY, u int UNIQUE);
  INSERT INTO pu VALUES (1, 10), (2, 20);
  CREATE TABLE cu (id int PRIMARY KEY, u int REFERENCES pu (u));
}

teardown
{
  DROP TABLE c, c3, p, cm, pm, cp, pp, cu, pu;
}

session a
setup { RESET ALL; SET statement_timeout = '30s'; }
step a_tiny  { DO $$ BEGIN PERFORM set_config('ysql_session_max_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_b     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_insc1 { INSERT INTO c VALUES (1, 1, 0); }
step a_insc2 { INSERT INTO c VALUES (2, 1, 0); }
step a_inscm { INSERT INTO cm VALUES (1, 1); }
step a_inscp { INSERT INTO cp VALUES (1, 15); }
step a_inscu { INSERT INTO cu VALUES (1, 10); }
step a_ins6  { INSERT INTO c SELECT g, g, 0 FROM generate_series(1, 6) g; }
step a_updc  { UPDATE c SET v = v + 1 WHERE id = 100; }
step a_ins3  { INSERT INTO c3 VALUES (1, 2, 3); }
step a_c     { COMMIT; }
step a_showc { SELECT id, pid FROM c ORDER BY id; }
step a_show3 { SELECT * FROM c3 ORDER BY id; }

session b
setup { RESET ALL; SET statement_timeout = '30s'; }
step b_b     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_delp1 { DELETE FROM p WHERE id = 1; }
step b_delp2 { DELETE FROM p WHERE id = 2; }
step b_delp3 { DELETE FROM p WHERE id = 3; }
step b_delp5 { DELETE FROM p WHERE id = 5; }
step b_delp6 { DELETE FROM p WHERE id = 6; }
step b_delpm { DELETE FROM pm WHERE id = 1; }
step b_delpp { DELETE FROM pp WHERE id = 15; }
step b_delpu { DELETE FROM pu WHERE id = 1; }
step b_c     { COMMIT; }

# ---------------- L-11 ----------------

# case: id=L-11-1 kind=7 other=P4 own=O0 timing=T3 level=RC shape=S1
# checks: INT-2  expect: a waits; then 23503
permutation b_b b_delp1 a_b a_insc1 b_c a_c

# case: id=L-11-2 kind=8 other=P4 own=O0 timing=T3 level=RC shape=fk-type-mismatch
# checks: INT-2  expect: a waits; then 23503 (SPI path: float4 FK -> float8 PK)
permutation b_b b_delpm a_b a_inscm b_c a_c

# case: id=L-11-3 kind=7 other=P4 own=O0 timing=T3 level=RC shape=partitioned-parent
# checks: INT-2  expect: a waits; then 23503
permutation b_b b_delpp a_b a_inscp b_c a_c

# case: id=L-11-7 kind=7 other=P4 own=O0 timing=T3 level=RC shape=fk-to-unique
# checks: INT-2  expect: a waits; then 23503
permutation b_b b_delpu a_b a_inscu b_c a_c

# ---------------- L-12 ----------------

# case: id=L-12-1 kind=7 other=P4 own=O0 timing=T3 level=RC shape=S2
# settings: ysql_session_max_batch_size=2
# checks: INT-2, INT-14  expect: a waits; then 23503 (parent 5); no child of the statement inserted
permutation a_tiny b_b b_delp5 a_b a_ins6 b_c a_c a_showc

# case: id=L-12-2 kind=7 other=P4 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-2, INT-2  expect: a's UPDATE of non-FK column returns at once; b's DELETE of parent 6 fails 23503 without waiting
permutation a_b a_updc b_delp6 a_c a_showc

# case: id=L-12-3 kind=10 other=P4 own=O0 timing=T3 level=RC shape=S1
# checks: INT-2, INT-4  expect: immediate FK (p1=2): a waits, then 23503 at the INSERT
permutation b_b b_delp2 a_b a_ins3 b_c a_c a_show3
# case: id=L-12-3 kind=10 other=P4 own=O0 timing=T3 level=RC shape=S1
# checks: INT-2, INT-4  expect: deferred FK (p2=3): INSERT does not wait; 23503 at COMMIT
permutation b_b b_delp3 a_b a_ins3 b_c a_c a_show3

# ---------------- L-13 ----------------

# case: id=L-13-6 kind=7 other=P4 own=O1 timing=T3 level=RC shape=S1
# settings: context=later
# checks: INT-2, LCK-4  expect: both child inserts succeed; b's DELETE of parent 1 waits until a commits, then 23503
permutation a_b a_insc1 a_insc2 b_delp1 a_c a_showc
