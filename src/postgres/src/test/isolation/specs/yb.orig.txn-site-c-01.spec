# Site-derived YSQL transaction tests, group C: FK cache, ON CONFLICT, partitions, table/advisory
# locks and pg_locks (L-14..L-27). Each case was derived from a code site (the branch it must
# reach and the rule it checks are in its 'case:' / 'checks:' lines) and was validated on
# PostgreSQL 17 first; source C-01.spec. The expected output records today's YB behaviour,
# including known failures and deviations, which are marked with 'YB:' comments.
#
# Group C, spec 01: FK reference cache sites L-14 (batched KEY SHARE read),
# L-15 (cache fills) and L-16-3 (ROLLBACK TO clears the cache).
# Session a is "us"; b is the other session. Waits are shown as <waiting ...>.

setup
{
  DROP TABLE IF EXISTS child, parent, other CASCADE;
  DO $$ BEGIN
    IF version() LIKE '%-YB-%' THEN
      EXECUTE 'CREATE TABLE parent (k int, v int, PRIMARY KEY (k ASC))';
      EXECUTE 'CREATE TABLE child (k int, p int REFERENCES parent(k), PRIMARY KEY (k ASC))';
    ELSE
      EXECUTE 'CREATE TABLE parent (k int PRIMARY KEY, v int)';
      EXECUTE 'CREATE TABLE child (k int PRIMARY KEY, p int REFERENCES parent(k))';
    END IF;
  END $$;
  CREATE TABLE other (k int PRIMARY KEY);
  INSERT INTO parent SELECT g, g * 10 FROM generate_series(1, 8) g;
  INSERT INTO other VALUES (1);
}

teardown
{
  DROP TABLE IF EXISTS child, parent, other CASCADE;
}

session a
setup         { RESET ALL; SET statement_timeout = '40s'; }
step a_rc     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_rr     { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_ser    { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step a_other  { SELECT * FROM other; }
step a_ins    { INSERT INTO child VALUES (1, 1); }
step a_ins2   { INSERT INTO child VALUES (2, 1); }
step a_insall { INSERT INTO child SELECT g, g FROM generate_series(1, 8) g; }
step a_s2     { DO $$ BEGIN PERFORM set_config('ysql_session_max_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_nobatch { DO $$ BEGIN PERFORM set_config('yb_explicit_row_locking_batch_size', '1', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_lockks { SELECT * FROM parent WHERE k = 1 FOR KEY SHARE; }
step a_lockup { SELECT * FROM parent WHERE k = 1 FOR UPDATE; }
step a_sp     { SAVEPOINT s; }
step a_rbsp   { ROLLBACK TO SAVEPOINT s; }
step a_sel    { SELECT * FROM child ORDER BY k; }
step a_c      { COMMIT; }
step a_rb     { ROLLBACK; }

session b
setup         { RESET ALL; SET statement_timeout = '40s'; }
step b_begin  { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_updv   { UPDATE parent SET v = v + 1 WHERE k = 1; }
step b_updk   { UPDATE parent SET k = 50 WHERE k = 1; }
step b_del    { DELETE FROM parent WHERE k = 1; }
step b_del46  { DELETE FROM parent WHERE k IN (4, 6); }
step b_c      { COMMIT; }
step b_rb     { ROLLBACK; }
step b_par    { SELECT * FROM parent WHERE k IN (1, 50) ORDER BY k; }

# case: id=L-14-1 kind=7 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-2; INT-2  expect: child insert does not wait; succeeds
permutation b_begin b_updv a_rc a_ins b_c a_c a_sel

# case: id=L-14-2 kind=7 other=P3 own=O0 timing=T3 level=RC shape=S1
# checks: INT-2  expect: waits; then 23503
permutation b_begin b_updk a_rc a_ins b_c a_rb a_sel

# case: id=L-14-3 kind=7 other=P4 own=O0 timing=T4 level=RC shape=S1
# checks: INT-2; CON-1  expect: waits; then the child insert succeeds
permutation b_begin b_del a_rc a_ins b_rb a_c a_sel

# case: id=L-14-4 kind=7 other=P4 own=O0 timing=T1 level=RC shape=S2
# settings: ysql_session_max_batch_size=2
# checks: INT-2; ERR-2  expect: 23503; the error names the same child row as PostgreSQL 17
permutation a_s2 b_del46 a_rc a_insall a_rb a_sel

# case: id=L-14-5 kind=7 other=P4 own=O0 timing=T2 level=RR shape=S1
# settings: context=later
# checks: RR-2  expect: 40001, not 23503
permutation a_rr a_other b_del a_ins a_rb a_sel

# case: id=L-15-1 kind=7 other=P4 own=O1 timing=T3 level=RC shape=S1
# settings: batching=batch-off (yb_explicit_row_locking_batch_size=1)
# checks: INT-2; LCK-4  expect: lock then insert succeeds; b's DELETE waits, then 23503
permutation a_nobatch a_rc a_lockks a_ins b_del a_c b_par a_sel

# case: id=L-15-2 kind=7 other=P4 own=O1 timing=T3 level=SER shape=S1
# checks: INT-2  expect: lock then insert succeeds; b's DELETE waits, then 23503
permutation a_ser a_lockup a_ins b_del a_c b_par a_sel

# case: id=L-16-3 kind=7 other=P4 own=O2 timing=T3 level=RC shape=S1
# checks: INT-2; TXN-6; LCK-6  expect: b's DELETE does not wait and commits; our next insert: 23503
permutation a_rc a_sp a_ins a_rbsp b_del a_ins2 a_rb a_sel b_par
