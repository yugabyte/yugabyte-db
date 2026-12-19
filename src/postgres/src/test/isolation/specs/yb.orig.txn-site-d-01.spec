# Site-derived YSQL transaction tests, group D: write buffering and batching (W sites). Each case
# was derived from a code site (the branch it must reach and the rule it checks are in its 'case:'
# / 'checks:' lines) and was validated on PostgreSQL 17 first; source D-01.spec. The expected
# output records today's YB behaviour, including known failures and deviations, which are marked
# with 'YB:' comments.
#
# Group D, spec 1: W-2 (utility wrap re-run), W-3 (attempt reset), W-5-1 (FETCH flush), W-12 (row-lock buffer).
# Tables use a range primary key on YB (k ASC) so scan order is key order, as in PG's heap here.
# gate(k) blocks while session c holds advisory lock k (stages T2 inside a scan).

setup
{
  DROP TABLE IF EXISTS t, log, ta, tb, audit CASCADE;
  DROP PROCEDURE IF EXISTS p_upd(), p_upd_q();
  DROP FUNCTION IF EXISTS gate(int), trg_log() CASCADE;
  DO $$BEGIN
    EXECUTE 'CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))';
    EXECUTE 'CREATE TABLE ta (k int, v int, PRIMARY KEY (k ASC))';
    EXECUTE 'CREATE TABLE tb (k int, v int, PRIMARY KEY (k ASC))';
  EXCEPTION WHEN syntax_error THEN
    CREATE TABLE t (k int PRIMARY KEY, v int);
    CREATE TABLE ta (k int PRIMARY KEY, v int);
    CREATE TABLE tb (k int PRIMARY KEY, v int);
  END$$;
  INSERT INTO t SELECT g, 0 FROM generate_series(1, 6) g;
  INSERT INTO ta SELECT g, 0 FROM generate_series(1, 6) g;
  INSERT INTO tb SELECT g, 0 FROM generate_series(1, 6) g;
  CREATE TABLE log (id serial, msg text);
  CREATE TABLE audit (k int, v int);
  CREATE FUNCTION gate(int) RETURNS bool LANGUAGE plpgsql VOLATILE AS
  $$BEGIN PERFORM pg_advisory_lock_shared($1); PERFORM pg_advisory_unlock_shared($1); RETURN true; END$$;
  CREATE PROCEDURE p_upd() LANGUAGE plpgsql AS
  $$BEGIN RAISE NOTICE 'p_upd run'; UPDATE t SET v = v + 1; END$$;
  CREATE PROCEDURE p_upd_q() LANGUAGE plpgsql AS
  $$BEGIN INSERT INTO log (msg) VALUES ('p_upd_q run'); UPDATE t SET v = v + 1; END$$;
}

teardown
{
  DROP TABLE IF EXISTS t, log, ta, tb, audit CASCADE;
  DROP PROCEDURE IF EXISTS p_upd(), p_upd_q();
  DROP FUNCTION IF EXISTS gate(int), trg_log() CASCADE;
}

session a
setup
{
  SET statement_timeout = '20s';
  SET lock_timeout = '20s';
  DO $$BEGIN PERFORM set_config('ysql_session_max_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END$$;
  DO $$BEGIN PERFORM set_config('yb_explicit_row_locking_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END$$;
}
step a_begin    { BEGIN; }
step a_begin_rr { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_begin_ser { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step a_prior    { INSERT INTO log (msg) VALUES ('prior'); }
step a_count    { SELECT count(*) FROM t; }
step a_do       { DO $$BEGIN RAISE NOTICE 'do run'; UPDATE t SET v = v + 1; END$$; }
step a_call     { CALL p_upd(); }
step a_do_q     { DO $$BEGIN INSERT INTO log (msg) VALUES ('do run'); UPDATE t SET v = v + 1; END$$; }
step a_call_q   { CALL p_upd_q(); }
step a_upd_all  { UPDATE t SET v = v + 1; }
step a_upd_gate { UPDATE t SET v = v + 1 WHERE gate(k); }
step a_trg
{
  CREATE FUNCTION trg_log() RETURNS trigger LANGUAGE plpgsql AS
  $$BEGIN
    INSERT INTO log (msg) VALUES (TG_WHEN || ' ' || TG_NAME || ' k=' || NEW.k || ' v=' || NEW.v);
    IF TG_WHEN = 'AFTER' AND TG_NAME = 'a1' THEN INSERT INTO audit VALUES (NEW.k, NEW.v); END IF;
    RETURN NEW;
  END$$;
  CREATE TRIGGER b2 BEFORE UPDATE ON t FOR EACH ROW EXECUTE FUNCTION trg_log();
  CREATE TRIGGER b1 BEFORE UPDATE ON t FOR EACH ROW EXECUTE FUNCTION trg_log();
  CREATE TRIGGER a2 AFTER UPDATE ON t FOR EACH ROW EXECUTE FUNCTION trg_log();
  CREATE TRIGGER a1 AFTER UPDATE ON t FOR EACH ROW EXECUTE FUNCTION trg_log();
}
step a_curs     { DECLARE c CURSOR FOR SELECT k, v FROM t ORDER BY k FOR UPDATE; }
step a_fetch1   { FETCH 1 FROM c; }
step a_lock_all { SELECT k, v FROM t ORDER BY k FOR UPDATE; }
step a_join_lock { SELECT ta.k, tb.v FROM ta JOIN tb USING (k) WHERE ta.k <= 3 ORDER BY ta.k FOR UPDATE OF ta FOR SHARE OF tb; }
step a_cte_lock { WITH l AS (SELECT k FROM t WHERE k <= 3 FOR UPDATE) INSERT INTO log (msg) SELECT 'locked ' || k FROM l; }
step a_commit   { COMMIT; }
step a_rollback { ROLLBACK; }
step a_show     { SELECT k, v FROM t ORDER BY k; }
step a_showlog  { SELECT msg FROM log ORDER BY id; }
step a_showaudit { SELECT k, v FROM audit ORDER BY k, v; }

session b
setup { SET statement_timeout = '20s'; SET lock_timeout = '20s'; }
step b_begin    { BEGIN; }
step b_upd2     { UPDATE t SET v = v + 10 WHERE k = 2; }
step b_upd5     { UPDATE t SET v = v + 10 WHERE k = 5; }
step b_del2     { DELETE FROM t WHERE k = 2; }
step b_upd1     { UPDATE t SET v = v + 100 WHERE k = 1; }
step b_upd6     { UPDATE t SET v = v + 100 WHERE k = 6; }
step b_upd_tb2  { UPDATE tb SET v = v + 1 WHERE k = 2; }
step b_upd_ta2  { UPDATE ta SET v = v + 1 WHERE k = 2; }
step b_share_tb2 { SELECT k FROM tb WHERE k = 2 FOR SHARE; }
step b_upd_t2   { UPDATE t SET v = v + 1 WHERE k = 2; }
step b_commit   { COMMIT; }

session c
step c_lock1    { SELECT pg_advisory_lock(1); }
step c_unlock1  { SELECT pg_advisory_unlock(1); }

# case: id=W-2-1 kind=15 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: RET-6  expect: waits, then the DO block re-runs once; k=2 ends at 10+1, others at 1
permutation a_begin a_prior b_begin b_upd2 a_do b_commit a_show a_commit
# same without RAISE NOTICE (a notice sent to the client blocks the YB re-run); log must hold one 'do run'
permutation a_begin a_prior b_begin b_upd2 a_do_q b_commit a_show a_showlog a_commit

# case: id=W-2-2 kind=15 other=P4 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: RET-6  expect: waits, then the procedure re-runs; deleted row 2 skipped, others updated once
permutation a_begin a_prior b_begin b_del2 a_call b_commit a_show a_commit
# same without RAISE NOTICE
permutation a_begin a_prior b_begin b_del2 a_call_q b_commit a_show a_showlog a_commit

# case: id=W-3-1 kind=3 other=P2 own=O0 timing=T3 level=RC shape=S2
# settings: ysql_session_max_batch_size=2
# checks: RC-4  expect: waits, then re-runs; every row +1 once; row 5 = 10+1
permutation b_begin b_upd5 a_upd_all b_commit a_show

# case: id=W-3-2 kind=11 other=P2 own=O0 timing=T2 level=RC shape=S1
# checks: RC-4; INT-16b  expect: statement re-runs; log holds one clean pass (b1,b2 per row, then a1,a2 per row), one audit row per updated row
permutation a_trg c_lock1 a_upd_gate b_upd2 c_unlock1 a_show a_showlog a_showaudit

# case: id=W-3-3 kind=16 other=P2 own=O0 timing=T3 level=RR shape=S2
# settings: context=first
# checks: RET-2  expect: waits, then the transaction restarts and the UPDATE acts on the latest versions; no 40001 (PG17: 40001)
permutation a_begin_rr b_begin b_upd5 a_upd_all b_commit a_show a_commit

# case: id=W-5-1 kind=24 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-1  expect: after FETCH 1 from a FOR UPDATE cursor, b's UPDATE of the fetched row waits until a commits
permutation a_begin a_curs a_fetch1 b_upd1 a_commit a_show
# extra (same case): row 6 was not fetched; PG17 does not lock it, b does not wait
permutation a_begin a_curs a_fetch1 b_upd6 a_commit a_show

# case: id=W-12-2 kind=2 other=P2 own=O0 timing=T3 level=RR shape=S2
# settings: context=later; yb_explicit_row_locking_batch_size=2
# checks: LCK-8  expect: waits, then 40001
permutation a_begin_rr a_count b_begin b_upd5 a_lock_all b_commit a_rollback

# case: id=W-12-3 kind=2 other=P2 own=O0 timing=T3 level=RC shape=for-update-join
# checks: LCK-1  expect: FOR UPDATE OF ta FOR SHARE OF tb: b's UPDATE of a tb row waits until a commits
permutation a_begin a_join_lock b_upd_tb2 a_commit
# extra (same case): b's UPDATE of a ta row waits; b's FOR SHARE of the tb row does not wait (SHARE vs SHARE)
permutation a_begin a_join_lock b_upd_ta2 a_commit
permutation a_begin a_join_lock b_share_tb2 a_commit

# case: id=W-12-6 kind=2 other=P2 own=O0 timing=T3 level=RC shape=writable-cte
# checks: LCK-1  expect: rows locked in the CTE stay locked; b's UPDATE waits until a commits
permutation a_begin a_cte_lock b_upd_t2 a_commit a_show

# case: id=W-12-7 kind=2 other=P2 own=O0 timing=T3 level=SER shape=S2
# checks: LCK-1  expect: b's UPDATE waits until a commits
permutation a_begin_ser a_lock_all b_upd5 a_commit a_show
