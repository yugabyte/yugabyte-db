# Known failures: site-derived YSQL transaction cases that YB gets wrong today, reported on GitHub;
# family L (locks). The expected output is PostgreSQL 17's correct answer, so this test fails on YB
# until the issues below are fixed. When a case passes, move it back to its source spec
# (yb.orig.txn-site-<source>) and drop its known-failure line.
#
# Cases (source, issue):
#   L-4-4 (B-02, #33411), L-5-3 (B-02, #34294), L-6-2 (B-02, #21019), L-9-6 (B-03, #36996, flaky),
#   L-17-7 (C-02, #39866), L-18-6 (C-02, #38016), L-21-1 (C-04, #33629), L-22-6 (C-04, #36996),
#   L-22-7 (C-04, #39835, flaky), L-24-1 (C-04, #37017), L-24-2 (C-04, #37017), L-26-1 (C-05,
#   #29549), L-26-2 (C-05, #29549), L-26-7 (C-05, #29549, flaky).
#
# The cases come from several source specs. Each source's setup runs in its own schema (src_b02,
# src_b03, src_c02, src_c04, src_c05), which its sessions use as search_path. Sessions and steps
# from B-02, B-03, C-02, C-04 carry the source as a suffix (step a_c of B-02 is a_c_b02 here); the
# case comments keep the original names.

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

setup { CREATE SCHEMA IF NOT EXISTS src_b03; SET search_path = src_b03; }

setup
{
  DO $$ BEGIN PERFORM set_config('yb_use_hash_splitting_by_default', 'false', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
  DROP TABLE IF EXISTS t, th, r;
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t SELECT g, g * 10 FROM generate_series(1, 5) g;
  DO $$ BEGIN
    IF version() LIKE '%-YB-%' THEN
      EXECUTE 'CREATE TABLE th (k int, v int, PRIMARY KEY (k HASH)) SPLIT INTO 3 TABLETS';
    ELSE
      CREATE TABLE th (k int PRIMARY KEY, v int);
    END IF;
  END $$;
  INSERT INTO th SELECT g, g * 10 FROM generate_series(1, 5) g;
  CREATE TABLE r (h int, r int, v int, PRIMARY KEY (h, r));
  INSERT INTO r VALUES (1, 1, 0), (1, 2, 0), (2, 1, 0);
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
                 WHERE datname = current_database() AND application_name ~ 'yb.orig.txn-site-known-gh-l/[ab]$')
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
                 WHERE datname = current_database() AND application_name ~ 'yb.orig.txn-site-known-gh-l/[ab]$')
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
  SET search_path = src_b03;
  DROP TABLE t, th, r;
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
step a_b_b02     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_bser_b02  { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step a_join_b02  { SELECT ta.k AS ak, tb.k AS bk FROM ta JOIN tb ON ta.k = tb.k WHERE ta.k = 1 FOR SHARE OF ta FOR UPDATE OF tb; }
step a_nw1_b02   { SELECT * FROM t WHERE k = 1 FOR UPDATE NOWAIT; }
step a_ksu_b02   { SELECT * FROM tu WHERE k = 1 FOR KEY SHARE; }
step a_c_b02     { COMMIT; }

session b_b02
setup { RESET ALL; SET statement_timeout = '30s'; SET search_path = src_b02; }
step b_b_b02     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_bser_b02  { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step b_tbsh_b02  { SELECT k FROM tb WHERE k = 1 FOR SHARE; }
step b_tash_b02  { SELECT k FROM ta WHERE k = 1 FOR SHARE; }
step b_lk1_b02   { SELECT k FROM t WHERE k = 1 FOR UPDATE; }
step b_updu_b02  { UPDATE tu SET u = u + 100 WHERE k = 1; }
step b_c_b02     { COMMIT; }

session a_b03
setup { RESET ALL; SET statement_timeout = '30s'; SET search_path = src_b03; }
step a_b_b03     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_upd1_b03  { UPDATE t SET v = v * 2 WHERE k = 1; }
step a_c_b03     { COMMIT; }
step a_show_b03  { SELECT * FROM t ORDER BY k; }

session b_b03
setup { RESET ALL; SET statement_timeout = '30s'; SET search_path = src_b03; }
step b_b_b03     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_upd1_b03  { UPDATE t SET v = v + 1 WHERE k = 1; }
step b_c_b03     { COMMIT; }

session c_b03
setup { RESET ALL; SET statement_timeout = '30s'; SET search_path = src_b03; }
step c_b_b03     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step c_upd1_b03  { UPDATE t SET v = v + 100 WHERE k = 1; }
step c_c_b03     { COMMIT; }

session a_c02
setup          { RESET ALL; SET statement_timeout = '40s'; SET search_path = src_c02; }
step a_rc_c02      { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_dnu_c02     { INSERT INTO tu VALUES (6, 5, 1) ON CONFLICT DO NOTHING RETURNING k, u, v; }
step a_upw1_c02    { INSERT INTO tio VALUES (1, 0) ON CONFLICT (k) DO UPDATE SET v = 100 WHERE tio.v = 1 RETURNING k, v; }
step a_c_c02       { COMMIT; }
step a_tio_c02     { SELECT * FROM tio ORDER BY k; }
step a_tu_c02      { SELECT * FROM tu ORDER BY k; }

session b_c02
setup          { RESET ALL; SET statement_timeout = '40s'; SET search_path = src_c02; }
step b_begin_c02   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_delu5_c02   { DELETE FROM tu WHERE k = 5; }
step b_set1_c02    { UPDATE tio SET v = 1 WHERE k = 1; }
step b_c_c02       { COMMIT; }

session a_c04
setup          { RESET ALL; SET statement_timeout = '40s'; SET deadlock_timeout = '10s'; SET search_path = src_c04; }
step a_rc_c04      { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_ser_c04     { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step a_sp_c04      { SAVEPOINT s; }
step a_rbsp_c04    { ROLLBACK TO SAVEPOINT s; }
step a_ltnw_c04    { LOCK TABLE t IN ACCESS EXCLUSIVE MODE NOWAIT; }
step a_x3_c04      { SELECT pg_advisory_xact_lock(3); }
step a_fail_c04    { SELECT 1 / 0; }
step a_s10_c04     { SELECT pg_advisory_lock(10); }
step a_s11_c04     { SELECT pg_advisory_lock(11); }
step a_sum_c04     { SELECT sum(v) FROM t; }
step a_upd1_c04    { UPDATE t SET v = 0 WHERE k = 1; }
step a_exc_c04     { DO $$ BEGIN BEGIN PERFORM sum(v) FROM t; RAISE EXCEPTION 'x'; EXCEPTION WHEN raise_exception THEN NULL; END; END $$; }
step a_c_c04       { COMMIT; }
step a_rb_c04      { ROLLBACK; }
step a_unall_c04   { SELECT pg_advisory_unlock_all(); }

session b_c04
setup          { RESET ALL; SET statement_timeout = '40s'; SET deadlock_timeout = '10ms'; SET search_path = src_c04; }
step b_begin_c04   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_ser_c04     { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step b_lt_c04      { LOCK TABLE t IN ACCESS EXCLUSIVE MODE; }
step b_x3_c04      { SELECT pg_advisory_xact_lock(3); }
step b_s10_c04     { SELECT pg_advisory_lock(10); }
step b_s11_c04     { SELECT pg_advisory_lock(11); }
step b_sp_c04      { SAVEPOINT s; }
step b_sum_c04     { SELECT sum(v) FROM t; }
step b_rbsp_c04    { ROLLBACK TO SAVEPOINT s; }
step b_upd2_c04    { UPDATE t SET v = 0 WHERE k = 2; }
step b_exc_c04     { DO $$ BEGIN BEGIN PERFORM sum(v) FROM t; RAISE EXCEPTION 'x'; EXCEPTION WHEN raise_exception THEN NULL; END; END $$; }
step b_c_c04       { COMMIT; }
step b_unall_c04   { SELECT pg_advisory_unlock_all(); }

session c_c04
setup          { RESET ALL; SET statement_timeout = '40s'; SET search_path = src_c04; }
step c_t_c04       { SELECT * FROM t ORDER BY k; }

session a
setup          { SET statement_timeout = '40s'; SET lock_timeout = 0; SET search_path = src_c05; }
step a_rc      { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_lt1     { SET LOCAL lock_timeout = '1s'; }
step a_both    { SET LOCAL lock_timeout = '1s'; SET LOCAL statement_timeout = '3s'; }
step a_lock1   { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step a_upd1    { UPDATE t SET v = v + 10 WHERE k = 1; }
step a_adv     { SELECT pg_advisory_lock(20); }
step a_ltas    { LOCK TABLE t IN ACCESS SHARE MODE; }
step a_rb      { ROLLBACK; }
step a_unall   { SELECT pg_advisory_unlock_all(); }

session b
setup          { SET statement_timeout = '40s'; SET search_path = src_c05; }
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_lock1   { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step b_upd1    { UPDATE t SET v = v + 1 WHERE k = 1; }
step b_adv     { SELECT pg_advisory_xact_lock(20); }
step b_lt      { LOCK TABLE t IN ACCESS EXCLUSIVE MODE; }
step b_c       { COMMIT; }
step b_rb      { ROLLBACK; }

session d
setup { SET search_path = src_c05; }
step d_sleep3  { SELECT pg_sleep(3); }
step d_sleep5  { SELECT pg_sleep(5); }

# known-failure: category=gh issue=#33411 family=L (locks)
# case: id=L-4-4 kind=2 other=P5 own=O0 timing=T3 level=SER shape=S1
# checks: LCK-1  expect: b's FOR SHARE on tb row 1 waits (a holds FOR UPDATE OF tb)
# YB: known failure #33411; PostgreSQL 17 gives FOR SHARE on ta does not wait; on tb waits; YB
#   gives FOR SHARE OF ta FOR UPDATE OF tb: other FOR SHARE on ta row waits (statement timeout); on
#   tb waits.
permutation a_bser_b02 a_join_b02 b_b_b02 b_tbsh_b02 a_c_b02 b_c_b02

# known-failure: category=gh issue=#33411 family=L (locks)
# case: id=L-4-4 kind=2 other=P5 own=O0 timing=T3 level=SER shape=S1
# checks: LCK-1  expect: b's FOR SHARE on ta row 1 does not wait (a holds only FOR SHARE OF ta)
# YB: known failure #33411; PostgreSQL 17 gives FOR SHARE on ta does not wait; on tb waits; YB
#   gives FOR SHARE OF ta FOR UPDATE OF tb: other FOR SHARE on ta row waits (statement timeout); on
#   tb waits.
permutation a_bser_b02 a_join_b02 b_b_b02 b_tash_b02 b_c_b02 a_c_b02

# known-failure: category=gh issue=#34294 family=L (locks)
# case: id=L-5-3 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-5, CON-10  expect: 55P03 at once while SER b holds the lock
# YB: known failure #34294; PostgreSQL 17 gives 55P03 at once; holder commits; YB gives RC NOWAIT
#   returns the row at once; SER holder's COMMIT fails 40001 (aborted).
permutation b_bser_b02 b_lk1_b02 a_b_b02 a_nw1_b02 a_c_b02 b_c_b02

# known-failure: category=gh issue=#21019 family=L (locks)
# case: id=L-6-2 kind=2 other=P3 own=O0 timing=T3 level=RC shape=secondary-unique
# checks: LCK-1, LCK-2  expect: FOR KEY SHARE waits; returns (1,110,100)
# YB: known failure #21019; PostgreSQL 17 gives waits; returns u=110; YB gives FOR KEY SHARE does
#   not wait; returns old u=10.
permutation b_b_b02 b_updu_b02 a_b_b02 a_ksu_b02 b_c_b02 a_c_b02

# known-failure: category=gh issue=#36996 family=L (locks) flaky
# case: id=L-9-6 kind=3 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: context=later (third session)
# checks: CON-10  expect: a commits -> b completes, c still waits; b commits -> c completes; no 40P01; row 1 = 10*2+1+100 = 121
# YB: known failure #36996 (similar) (flaky); PostgreSQL 17 gives B gets the lock first then C; YB
#   gives waiters sometimes released out of order (c before b; b then hits statement_timeout, row 1
#   = 120); the expected file holds the PG17 outcome.
permutation a_b_b03 a_upd1_b03 b_b_b03 b_upd1_b03 c_b_b03 c_upd1_b03 a_c_b03 b_c_b03 c_c_b03 a_show_b03

# known-failure: category=gh issue=#39866 family=L (locks)
# case: id=L-17-7 kind=5 other=P4 own=O0 timing=T3 level=RC shape=secondary-unique
# checks: INT-5  expect: we wait, then insert (6,5,1)
# YB: known failure #39866; PostgreSQL 17 gives waits; inserts (6,5,1); YB gives no wait; 0 rows;
#   after b commits neither row exists.
permutation b_begin_c02 b_delu5_c02 a_rc_c02 a_dnu_c02 b_c_c02 a_c_c02 a_tu_c02

# known-failure: category=gh issue=#38016 family=L (locks)
# case: id=L-18-6 kind=5 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: INT-5; LCK-1; RC-7  expect: we wait, then update the row (v = 100)
# YB: known failure #38016; PostgreSQL 17 gives waits; updates v=100; YB gives no wait; 0 rows; v
#   stays 1.
permutation b_begin_c02 b_set1_c02 a_rc_c02 a_upw1_c02 b_c_c02 a_c_c02 a_tio_c02

# known-failure: category=gh issue=#33629 family=L (locks)
# case: id=L-21-1 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-5; CON-5  expect: 55P03 at once
# YB: known failure #33629; PostgreSQL 17 gives 55P03 at once; YB gives waits until holder
#   commits.
permutation b_begin_c04 b_lt_c04 a_rc_c04 a_ltnw_c04 b_c_c04 a_rb_c04

# known-failure: category=gh issue=#36996 family=L (locks)
# case: id=L-22-6 kind=22 other=P5 own=O4 timing=T3 level=RC shape=S1
# checks: TXN-8; LCK-7  expect: b gets lock 3 as soon as our statement fails (no wait)
# YB: known failure #36996; PostgreSQL 17 gives b gets lock at once; YB gives b waits until our
#   ROLLBACK.
permutation a_rc_c04 a_x3_c04 a_fail_c04 b_begin_c04 b_x3_c04 a_rb_c04 b_c_c04

# known-failure: category=gh issue=#39835 family=L (locks) flaky
# case: id=L-22-7 kind=22 other=P8 own=O0 timing=T3 level=RC shape=S1
# checks: CON-3; LCK-7  expect: one session gets 40P01; the other gets its lock
# YB: known failure #39835 (flaky); PostgreSQL 17 gives b 40P01; a gets lock; YB gives yb1: both a
#   and b get 40P01 (yb_max_query_layer_retries 60 exhausted), neither gets its lock; yb2: b gets
#   40P01 after 60 retries, a gets lock 11.
permutation a_s10_c04 b_s11_c04 a_s11_c04 b_s10_c04 b_unall_c04 a_unall_c04

# known-failure: category=gh issue=#37017 family=L (locks)
# case: id=L-24-1 kind=1 other=P8 own=O2 timing=T3 level=SER shape=S1
# checks: SER-8; SER-1  expect: one of the two transactions fails with 40001 (40P01 acceptable, SER-5)
# YB: known failure #37017; PostgreSQL 17 gives b COMMIT 40001; YB gives both commit; write skew
#   (1|0 2|0).
permutation a_ser_c04 b_ser_c04 a_sp_c04 a_sum_c04 a_rbsp_c04 b_sp_c04 b_sum_c04 b_rbsp_c04 a_upd1_c04 b_upd2_c04 a_c_c04 b_c_c04 c_t_c04

# known-failure: category=gh issue=#37017 family=L (locks)
# case: id=L-24-2 kind=1 other=P8 own=O3 timing=T3 level=SER shape=S1
# checks: SER-8; SER-1  expect: one of the two transactions fails with 40001 (40P01 acceptable, SER-5)
# YB: known failure #37017; PostgreSQL 17 gives b COMMIT 40001; YB gives both commit; write skew.
permutation a_ser_c04 b_ser_c04 a_exc_c04 b_exc_c04 a_upd1_c04 b_upd2_c04 a_c_c04 b_c_c04 c_t_c04

# known-failure: category=gh issue=#29549 family=L (locks)
# case: id=L-26-1 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-4  expect: 55P03 'canceling statement due to lock timeout' after 1 s
# YB: known failure #29549; PostgreSQL 17 gives 55P03 after 1 s; YB gives ignores lock_timeout;
#   gets row after holder commits.
permutation b_begin b_lock1 a_rc a_lt1 a_lock1 d_sleep3 b_c a_rb

# known-failure: category=gh issue=#29549 family=L (locks)
# case: id=L-26-2 kind=3 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: CON-4  expect: 55P03 after 1 s
# YB: known failure #29549; PostgreSQL 17 gives 55P03 after 1 s; YB gives ignores lock_timeout;
#   update proceeds after holder ends.
permutation b_begin b_upd1 a_rc a_lt1 a_upd1 d_sleep3 b_rb a_rb

# known-failure: category=gh issue=#29549 family=L (locks) flaky
# case: id=L-26-7 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: lock_timeout=1s; statement_timeout=3s
# checks: CON-4  expect: 55P03, not 57014 (table lock, advisory lock, and row lock waits)
# YB: known failure #29549 / new; PostgreSQL 17 gives 55P03 for all three; YB gives table: 55P03;
#   advisory: XX000 (yb1) or 57014 (yb2); row: 57014.
permutation b_begin b_lt a_rc a_both a_ltas d_sleep5 b_c a_rb
permutation b_begin b_adv a_rc a_both a_adv d_sleep5 b_c a_rb a_unall
permutation b_begin b_lock1 a_rc a_both a_lock1 d_sleep5 b_c a_rb
