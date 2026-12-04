# Site-derived YSQL transaction tests, group C: FK cache, ON CONFLICT, partitions, table/advisory
# locks and pg_locks (L-14..L-27). Each case was derived from a code site (the branch it must
# reach and the rule it checks are in its 'case:' / 'checks:' lines) and was validated on
# PostgreSQL 17 first; source C-05.spec. The expected output records today's YB behaviour,
# including known failures and deviations, which are marked with 'YB:' comments.
#
# Group C, spec 05: lock waits and timeouts (L-26) and pg_locks (L-27).
# Roles: b holds a lock; a waits (us); c is a third session or the pg_locks
# observer; d only sleeps so that a timeout can fire before b ends.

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
                 WHERE datname = current_database() AND application_name ~ 'yb.orig.txn-site-c-05/[ab]$')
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
                 WHERE datname = current_database() AND application_name ~ 'yb.orig.txn-site-c-05/[ab]$')
    SELECT s.nm,
      (SELECT string_agg(DISTINCT y.nm, ',') FROM ss y WHERE y.pid = ANY (pg_blocking_pids(s.pid))),
      (SELECT string_agg(DISTINCT h.nm, ',')
         FROM lk w JOIN ss h ON h.ytx IN (SELECT jsonb_array_elements_text(w.j -> 'blocked_by'))
        WHERE (w.pid = s.pid OR (w.pid IS NULL AND w.j ->> 'transactionid' = s.ytx)) AND NOT w.granted)
    FROM ss s ORDER BY 1 $$;
}

teardown
{
  DROP TABLE IF EXISTS t, th CASCADE;
  DROP FUNCTION IF EXISTS lv_locks(), lv_wait();
}

session a
setup          { SET statement_timeout = '40s'; SET lock_timeout = 0; }
step a_rc      { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_lt1     { SET LOCAL lock_timeout = '1s'; }
step a_st1     { SET LOCAL statement_timeout = '1s'; }
step a_both    { SET LOCAL lock_timeout = '1s'; SET LOCAL statement_timeout = '3s'; }
step a_lock1   { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step a_upd1    { UPDATE t SET v = v + 10 WHERE k = 1; }
step a_adv     { SELECT pg_advisory_lock(20); }
step a_ltas    { LOCK TABLE t IN ACCESS SHARE MODE; }
step a_updth   { UPDATE th SET v = v + 1; }
step a_c       { COMMIT; }
step a_rb      { ROLLBACK; }
step a_unall   { SELECT pg_advisory_unlock_all(); }
step a_t       { SELECT * FROM t ORDER BY k; }

session b
setup          { SET statement_timeout = '40s'; }
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_lock1   { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step b_upd1    { UPDATE t SET v = v + 1 WHERE k = 1; }
step b_adv     { SELECT pg_advisory_xact_lock(20); }
step b_lt      { LOCK TABLE t IN ACCESS EXCLUSIVE MODE; }
step b_lockth  { SELECT count(*) FROM (SELECT * FROM th FOR UPDATE) s; }
step b_c       { COMMIT; }
step b_rb      { ROLLBACK; }

session c
setup          { SET statement_timeout = '40s'; DO $$ BEGIN PERFORM set_config('yb_locks_min_txn_age', '0', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step c_upd1    { UPDATE t SET v = v + 100 WHERE k = 1; }
step c_locks   { SELECT * FROM lv_locks(); }
step c_locksg  { SELECT who, locktype, granted, CASE WHEN granted THEN n::text ELSE 'some' END AS n FROM lv_locks(); }
step c_wait    { SELECT * FROM lv_wait(); }
step c_dflt    { DO $$ BEGIN EXECUTE 'RESET yb_locks_min_txn_age'; EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step c_seen    { SELECT count(*) > 0 AS a_seen FROM pg_locks l JOIN pg_stat_activity s ON true WHERE s.application_name ~ 'yb.orig.txn-site-c-05/a$' AND s.datname = current_database() AND l.locktype <> 'virtualxid' AND (l.pid = s.pid OR l.pid IS NULL AND to_jsonb(l) -> 'ybdetails' ->> 'transactionid' = to_jsonb(s) ->> 'yb_backend_xid'); }

session d
step d_sleep3  { SELECT pg_sleep(3); }
step d_sleep5  { SELECT pg_sleep(5); }

# case: id=L-26-1 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-4  expect: 55P03 'canceling statement due to lock timeout' after 1 s
# YB: known failure #29549; PostgreSQL 17 gives 55P03 after 1 s; YB gives ignores lock_timeout;
#   gets row after holder commits.
permutation b_begin b_lock1 a_rc a_lt1 a_lock1 d_sleep3 b_c a_rb

# case: id=L-26-2 kind=3 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: CON-4  expect: 55P03 after 1 s
# YB: known failure #29549; PostgreSQL 17 gives 55P03 after 1 s; YB gives ignores lock_timeout;
#   update proceeds after holder ends.
permutation b_begin b_upd1 a_rc a_lt1 a_upd1 d_sleep3 b_rb a_rb

# case: id=L-26-3 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-4  expect: 57014 after 1 s
permutation b_begin b_lock1 a_rc a_st1 a_lock1 d_sleep3 b_c a_rb

# case: id=L-26-4 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-4; LCK-7  expect: 55P03 after 1 s
# YB: known failure new; PostgreSQL 17 gives 55P03 lock timeout; YB gives XX000 Timed out waiting
#   for Acquire Advisory Lock.
permutation b_begin b_adv a_rc a_lt1 a_adv d_sleep3 b_c a_rb a_unall

# case: id=L-26-5 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-4; LCK-5  expect: 55P03 after 1 s
permutation b_begin b_lt a_rc a_lt1 a_ltas d_sleep3 b_c a_rb

# case: id=L-26-7 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: lock_timeout=1s; statement_timeout=3s
# checks: CON-4  expect: 55P03, not 57014 (table lock, advisory lock, and row lock waits)
# YB: known failure #29549 / new; PostgreSQL 17 gives 55P03 for all three; YB gives table: 55P03;
#   advisory: XX000 (yb1) or 57014 (yb2); row: 57014.
permutation b_begin b_lt a_rc a_both a_ltas d_sleep5 b_c a_rb
permutation b_begin b_adv a_rc a_both a_adv d_sleep5 b_c a_rb a_unall
permutation b_begin b_lock1 a_rc a_both a_lock1 d_sleep5 b_c a_rb

# case: id=L-26-8 kind=3 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-4; CON-10  expect: a canceled with 57014; when b commits, c (waiting behind b) proceeds; a can ROLLBACK and retry
permutation b_begin b_upd1 a_rc a_st1 a_upd1 c_upd1 d_sleep3 b_c a_rb a_upd1 a_t

# case: id=L-27-1 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: yb_locks_min_txn_age=0 (observer)
# checks: CON-7  expect: holder b granted; waiter a not granted, blocked by b
permutation b_begin b_lock1 a_rc a_lock1 c_locks c_wait b_c a_rb

# case: id=L-27-2 kind=23 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: context=autocommit; yb_locks_min_txn_age=0 (observer)
# checks: CON-7  expect: the autocommit UPDATE (a) waiting on b's lock appears as a waiter blocked by b
# YB: known failure new; PostgreSQL 17 gives waiter shown, blocked by holder; YB gives autocommit
#   waiter not shown (no ungranted row, no blocked_by).
permutation b_begin b_lock1 a_upd1 c_locks c_wait b_c

# case: id=L-27-3 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: yb_locks_min_txn_age=0 (observer)
# checks: CON-7; LCK-7  expect: both appear with locktype advisory; a not granted, blocked by b
# YB: known failure new; PostgreSQL 17 gives both advisory rows; waiter blocked by holder; YB
#   gives advisory waiter not shown; only holder's advisory row.
permutation b_begin b_adv a_rc a_adv c_locks c_wait b_c a_rb a_unall

# case: id=L-27-4 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: yb_locks_min_txn_age=0 (observer)
# checks: CON-7; LCK-5  expect: both appear with locktype relation; a not granted, blocked by b
permutation b_begin b_lt a_rc a_ltas c_locks c_wait b_c a_rb

# case: id=L-27-5 kind=3 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: placement=hash-split (th, 2 tablets); yb_locks_min_txn_age=0 (observer)
# checks: CON-7  expect: b's row locks each appear once; a is blocked by b
permutation b_begin b_lockth a_rc a_updth c_locksg c_wait b_c a_rb

# case: id=L-27-6 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: yb_locks_min_txn_age default (1 s)
# checks: CON-7  expect: pg_locks shows a's lock at once (PostgreSQL)
# YB: known failure new; PostgreSQL 17 gives shown (t); YB gives a's lock hidden (a_seen=f).
permutation c_dflt a_rc a_lock1 c_seen a_rb
