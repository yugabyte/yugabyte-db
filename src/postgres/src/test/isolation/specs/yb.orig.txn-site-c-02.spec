# Site-derived YSQL transaction tests, group C: FK cache, ON CONFLICT, partitions, table/advisory
# locks and pg_locks (L-14..L-27). Each case was derived from a code site (the branch it must
# reach and the rule it checks are in its 'case:' / 'checks:' lines) and was validated on
# PostgreSQL 17 first; source C-02.spec. The expected output records today's YB behaviour,
# including known failures and deviations, which are marked with 'YB:' comments.
#
# Group C, spec 02: INSERT ... ON CONFLICT sites L-17 (strategy: pushdown,
# batching, index-only read), L-18 (arbiter check, DO UPDATE) and L-19-4
# (upsert mode against a concurrent insert).
# tio: PK only, no triggers, no FKs (pushdown capable).
# tu: PK plus a secondary unique index (pushdown refused).
# tt: PK plus a BEFORE INSERT row trigger that logs (batching off).
# parent/child: FK; child has only FK AFTER triggers (batching stays on).

setup
{
  DROP TABLE IF EXISTS tio, tu, tt, tlog, child, parent, other CASCADE;
  DROP FUNCTION IF EXISTS tt_log();
  DO $$ BEGIN
    IF version() LIKE '%-YB-%' THEN
      EXECUTE 'CREATE TABLE tio (k int, v int, PRIMARY KEY (k ASC))';
      EXECUTE 'CREATE TABLE tt (k int, v int, PRIMARY KEY (k ASC))';
      EXECUTE 'CREATE TABLE parent (k int, v int, PRIMARY KEY (k ASC))';
      EXECUTE 'CREATE TABLE child (k int, p int REFERENCES parent(k), PRIMARY KEY (k ASC))';
    ELSE
      EXECUTE 'CREATE TABLE tio (k int PRIMARY KEY, v int)';
      EXECUTE 'CREATE TABLE tt (k int PRIMARY KEY, v int)';
      EXECUTE 'CREATE TABLE parent (k int PRIMARY KEY, v int)';
      EXECUTE 'CREATE TABLE child (k int PRIMARY KEY, p int REFERENCES parent(k))';
    END IF;
  END $$;
  CREATE TABLE tu (k int PRIMARY KEY, u int UNIQUE, v int);
  CREATE TABLE tlog (id serial PRIMARY KEY, k int, op text);
  CREATE TABLE other (k int PRIMARY KEY);
  CREATE FUNCTION tt_log() RETURNS trigger LANGUAGE plpgsql AS $$
  BEGIN
    INSERT INTO tlog (k, op) VALUES (NEW.k, TG_OP);
    RETURN NEW;
  END $$;
  CREATE TRIGGER tt_bi BEFORE INSERT ON tt FOR EACH ROW EXECUTE FUNCTION tt_log();
  INSERT INTO tio SELECT g, g * 10 FROM generate_series(1, 6) g WHERE g <> 5;
  INSERT INTO tu VALUES (5, 5, 50);
  INSERT INTO tt SELECT g, g * 10 FROM generate_series(1, 6) g WHERE g <> 5;
  INSERT INTO parent SELECT g, g * 10 FROM generate_series(1, 6) g;
  INSERT INTO child SELECT g, g FROM generate_series(1, 3) g;
  INSERT INTO other VALUES (1);
}

teardown
{
  DROP TABLE IF EXISTS tio, tu, tt, tlog, child, parent, other CASCADE;
  DROP FUNCTION IF EXISTS tt_log();
}

session a
setup          { RESET ALL; SET statement_timeout = '40s'; }
step a_rc      { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_rr      { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_other   { SELECT * FROM other; }
step a_push    { DO $$ BEGIN PERFORM set_config('yb_enable_ioc_do_nothing_pushdown', 'true', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_upsmode { DO $$ BEGIN PERFORM set_config('yb_enable_upsert_mode', 'true', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_s2      { DO $$ BEGIN PERFORM set_config('yb_insert_on_conflict_read_batch_size', '2', false); PERFORM set_config('ysql_session_max_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_dn5     { INSERT INTO tio VALUES (5, 1) ON CONFLICT DO NOTHING RETURNING k, v; }
step a_dnu     { INSERT INTO tu VALUES (6, 5, 1) ON CONFLICT DO NOTHING RETURNING k, u, v; }
step a_dnu7    { INSERT INTO tu VALUES (7, 7, 1) ON CONFLICT DO NOTHING RETURNING k, u, v; }
step a_up1     { INSERT INTO tio VALUES (1, 0) ON CONFLICT (k) DO UPDATE SET v = tio.v + 1 RETURNING k, v; }
step a_upw1    { INSERT INTO tio VALUES (1, 0) ON CONFLICT (k) DO UPDATE SET v = 100 WHERE tio.v = 1 RETURNING k, v; }
step a_up7     { INSERT INTO tio VALUES (7, 0) ON CONFLICT (k) DO UPDATE SET v = tio.v + 1 RETURNING k, v; }
step a_upall   { WITH u AS (INSERT INTO tio SELECT g, 0 FROM generate_series(1, 6) g ON CONFLICT (k) DO UPDATE SET v = tio.v + 1 RETURNING k, v) SELECT * FROM u ORDER BY k; }
step a_uptt    { WITH u AS (INSERT INTO tt SELECT g, 0 FROM generate_series(1, 6) g ON CONFLICT (k) DO UPDATE SET v = tt.v + 1 RETURNING k, v) SELECT * FROM u ORDER BY k; }
step a_upch    { INSERT INTO child SELECT g, g FROM generate_series(1, 6) g ON CONFLICT (k) DO UPDATE SET p = excluded.p; }
step a_ins8    { INSERT INTO tio VALUES (8, 2); }
step a_c       { COMMIT; }
step a_rb      { ROLLBACK; }
step a_tio     { SELECT * FROM tio ORDER BY k; }
step a_tu      { SELECT * FROM tu ORDER BY k; }
step a_tt      { SELECT * FROM tt ORDER BY k; }
step a_tlog    { SELECT k, op, count(*) FROM tlog GROUP BY k, op ORDER BY k, op; }
step a_child   { SELECT * FROM child ORDER BY k; }

session b
setup          { RESET ALL; SET statement_timeout = '40s'; }
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_ins5    { INSERT INTO tio VALUES (5, 500); }
step b_ins7    { INSERT INTO tio VALUES (7, 700); }
step b_ins8    { INSERT INTO tio VALUES (8, 800); }
step b_ins5tt  { INSERT INTO tt VALUES (5, 500); }
step b_insu5   { INSERT INTO tu VALUES (7, 7, 700); }
step b_delu5   { DELETE FROM tu WHERE k = 5; }
step b_upd1    { UPDATE tio SET v = v + 100 WHERE k = 1; }
step b_set1    { UPDATE tio SET v = 1 WHERE k = 1; }
step b_upd5    { UPDATE tio SET v = v + 100 WHERE k = 5; }
step b_del1    { DELETE FROM tio WHERE k = 1; }
step b_key1    { UPDATE tio SET k = 50 WHERE k = 1; }
step b_delp5   { DELETE FROM parent WHERE k = 5; }
step b_ins5all { INSERT INTO tio VALUES (5, 50); }
step b_c       { COMMIT; }
step b_rb      { ROLLBACK; }

# case: id=L-17-1 kind=6 other=P1 own=O0 timing=T3 level=RC shape=S1
# settings: config=yb_enable_ioc_do_nothing_pushdown:true
# checks: INT-5; INT-1  expect: waits, then INSERT 0 0 (no row returned); key 5 holds b's row
permutation a_push b_begin b_ins5 a_rc a_dn5 b_c a_c a_tio

# case: id=L-17-2 kind=6 other=P1 own=O0 timing=T4 level=RC shape=S1
# settings: config=yb_enable_ioc_do_nothing_pushdown:true
# checks: INT-5  expect: waits, then INSERT 0 1 (row 5,1 returned)
permutation a_push b_begin b_ins5 a_rc a_dn5 b_rb a_c a_tio

# case: id=L-17-3 kind=6 other=P1 own=O0 timing=T3 level=RR shape=S1
# settings: config=yb_enable_ioc_do_nothing_pushdown:true; context=later
# checks: INT-5; RR-2  expect: waits; then 40001
permutation a_push a_rr a_other b_begin b_ins5 a_dn5 b_c a_rb a_tio

# case: id=L-17-4 kind=6 other=P1 own=O0 timing=T3 level=RC shape=secondary-unique
# settings: config=yb_enable_ioc_do_nothing_pushdown:true
# checks: INT-5  expect: waits; then skipped (no row returned)
permutation a_push b_begin b_insu5 a_rc a_dnu7 b_c a_c a_tu

# case: id=L-17-5 kind=5 other=P1 own=O0 timing=T3 level=RC shape=S2
# settings: yb_insert_on_conflict_read_batch_size=2 (no effect: BEFORE trigger turns batching off)
# checks: INT-5; INT-6  expect: waits on key 5; key 5 updated once (501); trigger fires once per row
permutation a_s2 b_begin b_ins5tt a_rc a_uptt b_c a_c a_tt a_tlog

# case: id=L-17-6 kind=5 other=P4 own=O0 timing=T3 level=RC shape=S2
# settings: yb_insert_on_conflict_read_batch_size=2; ysql_session_max_batch_size=2
# checks: INT-5; INT-2  expect: upsert waits, then 23503 for the row whose parent was deleted
permutation a_s2 b_begin b_delp5 a_rc a_upch b_c a_rb a_child

# case: id=L-17-7 kind=5 other=P4 own=O0 timing=T3 level=RC shape=secondary-unique
# checks: INT-5  expect: we wait, then insert (6,5,1)
# YB: known failure #39866; PostgreSQL 17 gives waits; inserts (6,5,1); YB gives no wait; 0 rows;
#   after b commits neither row exists.
permutation b_begin b_delu5 a_rc a_dnu b_c a_c a_tu

# case: id=L-18-1 kind=5 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: RC-7; INT-5  expect: waits; then updates on top of b's value (v = 111)
permutation b_begin b_upd1 a_rc a_up1 b_c a_c a_tio

# case: id=L-18-2 kind=5 other=P4 own=O0 timing=T3 level=RC shape=S1
# checks: RC-7  expect: waits; then inserts (1,0)
permutation b_begin b_del1 a_rc a_up1 b_c a_c a_tio

# case: id=L-18-3 kind=5 other=P3 own=O0 timing=T3 level=RC shape=S1
# checks: RC-7  expect: waits; then inserts key 1 (1,0); key 50 holds b's row
permutation b_begin b_key1 a_rc a_up1 b_c a_c a_tio

# case: id=L-18-5 kind=5 other=P1 own=O0 timing=T3 level=RR shape=S1
# settings: context=later
# checks: INT-5; RR-2  expect: waits; then 40001
permutation a_rr a_other b_begin b_ins7 a_up7 b_c a_rb a_tio

# case: id=L-18-6 kind=5 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: INT-5; LCK-1; RC-7  expect: we wait, then update the row (v = 100)
# YB: known failure #38016; PostgreSQL 17 gives waits; updates v=100; YB gives no wait; 0 rows; v
#   stays 1.
permutation b_begin b_set1 a_rc a_upw1 b_c a_c a_tio

# case: id=L-18-12 kind=5 other=P2 own=O0 timing=T3 level=RC shape=S2
# settings: yb_insert_on_conflict_read_batch_size=2; ysql_session_max_batch_size=2
# checks: INT-5; INT-14  expect: waits; each of 6 keys updated once; key 5 = 50+100+1
permutation b_ins5all a_s2 b_begin b_upd5 a_rc a_upall b_c a_c a_tio

# case: id=L-19-4 kind=4 other=P1 own=O0 timing=T3 level=RC shape=S1
# settings: yb_enable_upsert_mode=true (YB only)
# checks: INT-1  expect: waits; then 23505 (PostgreSQL 17); never two rows
# YB: known failure new; PostgreSQL 17 gives waits then 23505; YB gives waits; then INSERT
#   succeeds (overwrite); one row.
permutation a_upsmode b_begin b_ins8 a_rc a_ins8 b_c a_rb a_tio
