# Known failures: site-derived YSQL transaction cases that YB gets wrong today, not reported on
# GitHub yet (new); family L (locks). The expected output is PostgreSQL 17's correct answer, so
# this test fails on YB until the issues below are fixed. When a case passes, move it back to its
# source spec (yb.orig.txn-site-<source>) and drop its known-failure line.
#
# Cases (source, issue):
#   L-4-2 (B-02, new), L-19-4 (C-02, new), L-21-2 (C-04, BUG-12), L-26-4 (C-05, new), L-27-6 (C-05,
#   new).
#
# The cases come from several source specs. Each source's setup runs in its own schema (src_b02,
# src_c02, src_c04, src_c05), which its sessions use as search_path. Sessions and steps from B-02,
# C-02, C-04 carry the source as a suffix (step a_c of B-02 is a_c_b02 here); the case comments
# keep the original names.

setup { CREATE SCHEMA IF NOT EXISTS src_b02; SET search_path = src_b02; }

setup
{
  DO $$ BEGIN PERFORM set_config('yb_use_hash_splitting_by_default', 'false', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
  DROP TABLE IF EXISTS t, t4, ta, tb, tu;
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t SELECT g, g * 10 FROM generate_series(1, 5) g;
  CREATE TABLE t4 (k int PRIMARY KEY, v int, w int);
  CREATE INDEX t4_v ON t4 (v) INCLUDE (w);
  CREATE INDEX t4_w ON t4 (w);
  INSERT INTO t4 SELECT g, g * 10, g * 100 FROM generate_series(1, 5) g;
  ANALYZE t4;
  CREATE TABLE ta (k int PRIMARY KEY, v int);
  CREATE TABLE tb (k int PRIMARY KEY, v int);
  INSERT INTO ta VALUES (1, 10), (2, 20);
  INSERT INTO tb VALUES (1, 10), (2, 20);
  CREATE TABLE tu (k int PRIMARY KEY, u int UNIQUE, v int);
  INSERT INTO tu VALUES (1, 10, 100), (2, 20, 200);
}

setup { CREATE SCHEMA IF NOT EXISTS src_c02; SET search_path = src_c02; }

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

setup { CREATE SCHEMA IF NOT EXISTS src_c04; SET search_path = src_c04; }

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

setup { CREATE SCHEMA IF NOT EXISTS src_c05; SET search_path = src_c05; }

setup
{
  DROP TABLE IF EXISTS t, th CASCADE;
  DROP FUNCTION IF EXISTS lv_locks(), lv_wait();
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t VALUES (1, 1), (2, 1);
  DO $$ BEGIN
    IF version() LIKE '%-YB-%' THEN
      EXECUTE 'CREATE TABLE th (k int, v int, PRIMARY KEY (k HASH)) SPLIT INTO 2 TABLETS';
    ELSE
      EXECUTE 'CREATE TABLE th (k int PRIMARY KEY, v int)';
    END IF;
  END $$;
  INSERT INTO th SELECT g, 0 FROM generate_series(1, 20) g;
  -- sessions a and b of this spec; YB's pg_locks leaves pid empty, so map a lock
  -- to a session by pid (PostgreSQL) or by transaction id (YB yb_backend_xid)
  CREATE FUNCTION lv_locks() RETURNS TABLE (who text, locktype text, granted bool, n bigint)
  LANGUAGE sql AS $$
    WITH lk AS MATERIALIZED (SELECT x.*, to_jsonb(x) -> 'ybdetails' ->> 'transactionid' AS ytx FROM pg_locks x),
         ss AS (SELECT pid, regexp_replace(application_name, '.*/', '') AS nm,
                       to_jsonb(a) ->> 'yb_backend_xid' AS ytx
                  FROM pg_stat_activity a
                 WHERE datname = current_database() AND application_name ~ 'yb.orig.txn-site-known-new-l/[ab]$')
    SELECT s.nm, lk.locktype, lk.granted, count(*)
    FROM lk JOIN ss s ON s.pid = lk.pid OR (lk.pid IS NULL AND s.ytx = lk.ytx)
    WHERE lk.locktype <> 'virtualxid'
    GROUP BY 1, 2, 3 ORDER BY 1, 2, 3 $$;
  -- who blocks whom: PostgreSQL via pg_blocking_pids, YB via ybdetails.blocked_by
  CREATE FUNCTION lv_wait() RETURNS TABLE (who text, pg_blocked_by text, yb_blocked_by text)
  LANGUAGE sql AS $$
    WITH lk AS MATERIALIZED (SELECT x.pid, x.granted, to_jsonb(x) -> 'ybdetails' AS j FROM pg_locks x),
         ss AS (SELECT pid, regexp_replace(application_name, '.*/', '') AS nm,
                       to_jsonb(a) ->> 'yb_backend_xid' AS ytx
                  FROM pg_stat_activity a
                 WHERE datname = current_database() AND application_name ~ 'yb.orig.txn-site-known-new-l/[ab]$')
    SELECT s.nm,
      (SELECT string_agg(DISTINCT y.nm, ',') FROM ss y WHERE y.pid = ANY (pg_blocking_pids(s.pid))),
      (SELECT string_agg(DISTINCT h.nm, ',')
         FROM lk w JOIN ss h ON h.ytx IN (SELECT jsonb_array_elements_text(w.j -> 'blocked_by'))
        WHERE (w.pid = s.pid OR (w.pid IS NULL AND w.j ->> 'transactionid' = s.ytx)) AND NOT w.granted)
    FROM ss s ORDER BY 1 $$;
}

teardown
{
  SET search_path = src_b02;
  DROP TABLE t, t4, ta, tb, tu;
  SET search_path = src_c02;
  DROP TABLE IF EXISTS tio, tu, tt, tlog, child, parent, other CASCADE;
  DROP FUNCTION IF EXISTS tt_log();
  SET search_path = src_c04;
  DROP TABLE IF EXISTS t, nt CASCADE;
  DROP PROCEDURE IF EXISTS mk_nt();
  SET search_path = src_c05;
  DROP TABLE IF EXISTS t, th CASCADE;
  DROP FUNCTION IF EXISTS lv_locks(), lv_wait();
}

session a_b02
setup { RESET ALL; SET statement_timeout = '30s'; SET search_path = src_b02; }
step a_bm_b02    { SET enable_seqscan = off; SET enable_indexscan = off; SET enable_indexonlyscan = off; SET enable_bitmapscan = on;
               DO $$ BEGIN PERFORM set_config('yb_enable_bitmapscan', 'on', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_bser_b02  { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step a_bmu_b02   { SELECT k, w FROM t4 WHERE w = 100 FOR UPDATE; }
step a_c_b02     { COMMIT; }

session b_b02
setup { RESET ALL; SET statement_timeout = '30s'; SET search_path = src_b02; }
step b_b_b02     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_t4s1_b02  { SELECT k FROM t4 WHERE k = 1 FOR SHARE; }
step b_c_b02     { COMMIT; }

session a_c02
setup          { RESET ALL; SET statement_timeout = '40s'; SET search_path = src_c02; }
step a_rc_c02      { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_upsmode_c02 { DO $$ BEGIN PERFORM set_config('yb_enable_upsert_mode', 'true', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_ins8_c02    { INSERT INTO tio VALUES (8, 2); }
step a_rb_c02      { ROLLBACK; }
step a_tio_c02     { SELECT * FROM tio ORDER BY k; }

session b_c02
setup          { RESET ALL; SET statement_timeout = '40s'; SET search_path = src_c02; }
step b_begin_c02   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_ins8_c02    { INSERT INTO tio VALUES (8, 800); }
step b_c_c02       { COMMIT; }

session a_c04
setup          { RESET ALL; SET statement_timeout = '40s'; SET deadlock_timeout = '10s'; SET search_path = src_c04; }
step a_rc_c04      { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_sp_c04      { SAVEPOINT s; }
step a_rbsp_c04    { ROLLBACK TO SAVEPOINT s; }
step a_lt_c04      { LOCK TABLE t IN ACCESS EXCLUSIVE MODE; }
step a_c_c04       { COMMIT; }

session b_c04
setup          { RESET ALL; SET statement_timeout = '40s'; SET deadlock_timeout = '10ms'; SET search_path = src_c04; }
step b_selt_c04    { SELECT * FROM t ORDER BY k; }

session a
setup          { SET statement_timeout = '40s'; SET lock_timeout = 0; SET search_path = src_c05; }
step a_rc      { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_lt1     { SET LOCAL lock_timeout = '1s'; }
step a_lock1   { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step a_adv     { SELECT pg_advisory_lock(20); }
step a_rb      { ROLLBACK; }
step a_unall   { SELECT pg_advisory_unlock_all(); }

session b
setup          { SET statement_timeout = '40s'; SET search_path = src_c05; }
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_adv     { SELECT pg_advisory_xact_lock(20); }
step b_c       { COMMIT; }

session c
setup          { SET statement_timeout = '40s'; DO $$ BEGIN PERFORM set_config('yb_locks_min_txn_age', '0', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; SET search_path = src_c05; }
step c_dflt    { DO $$ BEGIN EXECUTE 'RESET yb_locks_min_txn_age'; EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step c_seen    { SELECT count(*) > 0 AS a_seen FROM pg_locks l JOIN pg_stat_activity s ON true WHERE s.application_name ~ 'yb.orig.txn-site-known-new-l/a$' AND s.datname = current_database() AND l.locktype <> 'virtualxid' AND (l.pid = s.pid OR l.pid IS NULL AND to_jsonb(l) -> 'ybdetails' ->> 'transactionid' = to_jsonb(s) ->> 'yb_backend_xid'); }

session d
setup { SET search_path = src_c05; }
step d_sleep3  { SELECT pg_sleep(3); }

# known-failure: category=new issue=new family=L (locks)
# case: id=L-4-2 kind=2 other=P5 own=O0 timing=T3 level=SER shape=non-unique-index
# checks: LCK-1, SER-3  expect: a's bitmap FOR UPDATE waits for b's FOR SHARE
# YB: known failure new; PostgreSQL 17 gives waits both ways; YB gives bitmap FOR UPDATE does not
#   wait for FOR SHARE; other FOR SHARE does not wait for it.
permutation a_bm_b02 b_b_b02 b_t4s1_b02 a_bser_b02 a_bmu_b02 b_c_b02 a_c_b02

# known-failure: category=new issue=new family=L (locks)
# case: id=L-4-2 kind=2 other=P5 own=O0 timing=T3 level=SER shape=non-unique-index
# checks: LCK-1, SER-3  expect: a holds bitmap FOR UPDATE; b's FOR SHARE waits until a commits
# YB: known failure new; PostgreSQL 17 gives waits both ways; YB gives bitmap FOR UPDATE does not
#   wait for FOR SHARE; other FOR SHARE does not wait for it.
permutation a_bm_b02 a_bser_b02 a_bmu_b02 b_b_b02 b_t4s1_b02 a_c_b02 b_c_b02

# known-failure: category=new issue=new family=L (locks)
# case: id=L-19-4 kind=4 other=P1 own=O0 timing=T3 level=RC shape=S1
# settings: yb_enable_upsert_mode=true (YB only)
# checks: INT-1  expect: waits; then 23505 (PostgreSQL 17); never two rows
# YB: known failure new; PostgreSQL 17 gives waits then 23505; YB gives waits; then INSERT
#   succeeds (overwrite); one row.
permutation a_upsmode_c02 b_begin_c02 b_ins8_c02 a_rc_c02 a_ins8_c02 b_c_c02 a_rb_c02 a_tio_c02

# known-failure: category=new issue=BUG-12 family=L (locks)
# case: id=L-21-2 kind=22 other=P5 own=O2 timing=T3 level=RC shape=S1
# checks: LCK-6; LCK-5  expect: after ROLLBACK TO, b's SELECT does not wait
# YB: known failure BUG-12; PostgreSQL 17 gives no wait; YB gives b SELECT waits until our COMMIT.
permutation a_rc_c04 a_sp_c04 a_lt_c04 a_rbsp_c04 b_selt_c04 a_c_c04

# known-failure: category=new issue=new family=L (locks)
# case: id=L-26-4 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-4; LCK-7  expect: 55P03 after 1 s
# YB: known failure new; PostgreSQL 17 gives 55P03 lock timeout; YB gives XX000 Timed out waiting
#   for Acquire Advisory Lock.
permutation b_begin b_adv a_rc a_lt1 a_adv d_sleep3 b_c a_rb a_unall

# known-failure: category=new issue=new family=L (locks)
# case: id=L-27-6 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: yb_locks_min_txn_age default (1 s)
# checks: CON-7  expect: pg_locks shows a's lock at once (PostgreSQL)
# YB: known failure new; PostgreSQL 17 gives shown (t); YB gives a's lock hidden (a_seen=f).
permutation c_dflt a_rc a_lock1 c_seen a_rb
