# Site-derived YSQL transaction tests, group C: FK cache, ON CONFLICT, partitions, table/advisory
# locks and pg_locks (L-14..L-27). Each case was derived from a code site (the branch it must
# reach and the rule it checks are in its 'case:' / 'checks:' lines) and was validated on
# PostgreSQL 17 first; source C-03.spec. The expected output records today's YB behaviour,
# including known failures and deviations, which are marked with 'YB:' comments.
#
# Group C, spec 03: cross-partition UPDATE, site L-20.
# tp is list-partitioned on part (1, 2, 3); a row moves when part changes.

setup
{
  DROP TABLE IF EXISTS tp, other CASCADE;
  DO $$ BEGIN
    IF version() LIKE '%-YB-%' THEN
      EXECUTE 'CREATE TABLE tp (k int, part int, v int, PRIMARY KEY (k ASC, part)) PARTITION BY LIST (part)';
    ELSE
      EXECUTE 'CREATE TABLE tp (k int, part int, v int, PRIMARY KEY (k, part)) PARTITION BY LIST (part)';
    END IF;
  END $$;
  CREATE TABLE tp1 PARTITION OF tp FOR VALUES IN (1);
  CREATE TABLE tp2 PARTITION OF tp FOR VALUES IN (2);
  CREATE TABLE tp3 PARTITION OF tp FOR VALUES IN (3);
  CREATE TABLE other (k int PRIMARY KEY);
  INSERT INTO tp SELECT g, 1, g * 10 FROM generate_series(1, 6) g;
  INSERT INTO other VALUES (1);
}

teardown
{
  DROP TABLE IF EXISTS tp, other CASCADE;
}

session a
setup          { RESET ALL; SET statement_timeout = '40s'; }
step a_rc      { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_rr      { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_other   { SELECT * FROM other; }
step a_s2      { DO $$ BEGIN PERFORM set_config('ysql_session_max_batch_size', '2', false); PERFORM set_config('yb_fetch_row_limit', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_updv    { UPDATE tp SET v = v + 1 WHERE k = 1; }
step a_move2   { UPDATE tp SET part = 2 WHERE k = 1; }
step a_move3   { UPDATE tp SET part = 3 WHERE k = 1; }
step a_moveall { UPDATE tp SET part = 2 WHERE part = 1; }
step a_c       { COMMIT; }
step a_rb      { ROLLBACK; }
step a_tp      { SELECT tableoid::regclass AS rel, * FROM tp ORDER BY k, part; }

session b
setup          { RESET ALL; SET statement_timeout = '40s'; }
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_move2   { UPDATE tp SET part = 2 WHERE k = 1; }
step b_del1    { DELETE FROM tp WHERE k = 1; }
step b_del5    { DELETE FROM tp WHERE k = 5; }
step b_updv    { UPDATE tp SET v = v + 100 WHERE k = 1; }
step b_c       { COMMIT; }

# case: id=L-20-1 kind=13 other=P3 own=O0 timing=T3 level=RC shape=S1
# checks: INT-8  expect: waits; YB re-runs and updates the row in tp2 (CF-4); PostgreSQL 17 gives 40001
# YB: deviation CF-4/INT-8: PostgreSQL 17 gives waits then 40001; YB gives waits; re-runs; v=11 in
#   tp2.
permutation b_begin b_move2 a_rc a_updv b_c a_c a_tp

# case: id=L-20-2 kind=13 other=P4 own=O0 timing=T3 level=RC shape=S1
# checks: INT-8  expect: waits; then 0 rows updated; the row is not resurrected
permutation b_begin b_del1 a_rc a_move2 b_c a_c a_tp

# case: id=L-20-3 kind=13 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: INT-8  expect: waits; then moves the latest version (v = 110 in tp2)
permutation b_begin b_updv a_rc a_move2 b_c a_c a_tp

# case: id=L-20-4 kind=13 other=P3 own=O0 timing=T3 level=RR shape=S1
# settings: context=later
# checks: INT-8; RR-2  expect: waits; then 40001
permutation a_rr a_other b_begin b_move2 a_updv b_c a_rb a_tp

# case: id=L-20-6 kind=13 other=P8 own=O0 timing=T3 level=RC shape=S1
# checks: INT-8; CON-9  expect: one waits; exactly one row for k=1 at the end
# YB: deviation CF-4: PostgreSQL 17 gives waits then 40001; row in tp2; YB gives waits; re-runs;
#   row in tp3; one row.
permutation b_begin b_move2 a_rc a_move3 b_c a_c a_tp

# case: id=L-20-8 kind=13 other=P4 own=O0 timing=T3 level=RC shape=S2
# settings: ysql_session_max_batch_size=2; yb_fetch_row_limit=2
# checks: INT-8; INT-14  expect: waits; row 5 not resurrected; rows 1-4 and 6 in tp2
permutation a_s2 b_begin b_del5 a_rc a_moveall b_c a_c a_tp
