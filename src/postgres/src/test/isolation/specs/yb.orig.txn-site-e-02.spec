# Site-derived YSQL transaction tests, group E: commit, abort and query-layer retry (C, R and G
# sites). Each case was derived from a code site (the branch it must reach and the rule it checks
# are in its 'case:' / 'checks:' lines) and was validated on PostgreSQL 17 first; source
# E-02.spec. The expected output records today's YB behaviour, including known failures and
# deviations, which are marked with 'YB:' comments.
#
# Group E, spec 02: retry sites R-1 to R-7.
# t has a no-op BEFORE UPDATE trigger so UPDATEs read in PG first and a
# conflict comes back as a query-layer retry (no tserver-side re-read).
# r_retries prints, on YB only, the statements pg_stat_statements saw retried.
# t is range-keyed on YB (hash PK on PG, where heap order is insertion order).
# b is the other session (P2: UPDATE v = v + 10). a is our session, in READ
# COMMITTED unless a step says otherwise. a_one is the earlier statement
# that makes a later one "later" (its output is flushed).

setup
{
  DROP TABLE IF EXISTS t, tn, ta, tb, aud, c, p CASCADE;
  DROP SEQUENCE IF EXISTS sn;
  DROP FUNCTION IF EXISTS gate(int), f_others(), f_ser(), tn_trig(), ta_trig(), tb_trig(), t_noop();
  DO $$ BEGIN
    EXECUTE 'CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))';
  EXCEPTION WHEN syntax_error THEN
    CREATE TABLE t (k int PRIMARY KEY, v int);
  END $$;
  INSERT INTO t VALUES (0, 0), (1, 10), (2, 20), (3, 30);
  CREATE FUNCTION t_noop() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NEW; END $$;
  CREATE TRIGGER t_b BEFORE UPDATE ON t FOR EACH ROW EXECUTE FUNCTION t_noop();
  DO $$ BEGIN
    EXECUTE 'SELECT pg_stat_statements_reset(0, (SELECT oid FROM pg_database WHERE datname = current_database()), 0)';
  EXCEPTION WHEN undefined_function THEN NULL;
  END $$;
  CREATE TABLE tn (k int PRIMARY KEY, v int);
  INSERT INTO tn VALUES (1, 10);
  CREATE TABLE ta (k int PRIMARY KEY, v int);
  INSERT INTO ta VALUES (1, 10);
  CREATE TABLE tb (k int PRIMARY KEY, v int);
  INSERT INTO tb VALUES (1, 10);
  CREATE TABLE aud (note text);
  CREATE TABLE p (k int PRIMARY KEY);
  INSERT INTO p VALUES (1), (2);
  CREATE TABLE c (k int PRIMARY KEY, pk int REFERENCES p);
  CREATE SEQUENCE sn;
  CREATE FUNCTION gate(int) RETURNS bool LANGUAGE plpgsql STABLE AS $$
  BEGIN
    PERFORM pg_advisory_lock_shared($1);
    PERFORM pg_advisory_unlock_shared($1);
    RETURN true;
  END $$;
  CREATE FUNCTION tn_trig() RETURNS trigger LANGUAGE plpgsql AS $$
  BEGIN PERFORM pg_notify('ch', 'n' || nextval('sn')); RETURN NEW; END $$;
  CREATE TRIGGER tn_b BEFORE UPDATE ON tn FOR EACH ROW EXECUTE FUNCTION tn_trig();
  CREATE FUNCTION ta_trig() RETURNS trigger LANGUAGE plpgsql AS $$
  BEGIN INSERT INTO aud VALUES ('ta ' || NEW.k || ' ' || NEW.v); RETURN NULL; END $$;
  CREATE TRIGGER ta_a AFTER UPDATE ON ta FOR EACH ROW EXECUTE FUNCTION ta_trig();
  CREATE FUNCTION tb_trig() RETURNS trigger LANGUAGE plpgsql AS $$
  BEGIN PERFORM nextval('sn'); RETURN NEW; END $$;
  CREATE TRIGGER tb_b BEFORE UPDATE ON tb FOR EACH ROW EXECUTE FUNCTION tb_trig();
  CREATE FUNCTION f_others() RETURNS text LANGUAGE plpgsql AS $$
  BEGIN
    BEGIN
      UPDATE t SET v = v + 1 WHERE k = 1;
    EXCEPTION WHEN OTHERS THEN
      RETURN 'caught ' || SQLSTATE;
    END;
    RETURN 'ok';
  END $$;
  CREATE FUNCTION f_ser() RETURNS text LANGUAGE plpgsql AS $$
  BEGIN
    BEGIN
      UPDATE t SET v = v + 1 WHERE k = 1;
    EXCEPTION WHEN serialization_failure THEN
      RETURN 'caught 40001';
    END;
    RETURN 'ok';
  END $$;
}

teardown
{
  DROP TABLE IF EXISTS t, tn, ta, tb, aud, c, p CASCADE;
  DROP SEQUENCE IF EXISTS sn;
  DROP FUNCTION IF EXISTS gate(int), f_others(), f_ser(), tn_trig(), ta_trig(), tb_trig(), t_noop();
}

session b
setup          { SET lock_timeout = '30s';
                 DO $$ BEGIN PERFORM set_config('yb_explicit_row_locking_batch_size', '1', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_gate0   { SELECT pg_advisory_xact_lock(0); }
step b_upd1    { UPDATE t SET v = v + 10 WHERE k = 1; }
step b_updn    { UPDATE tn SET v = v + 10 WHERE k = 1; }
step b_upda    { UPDATE ta SET v = v + 10 WHERE k = 1; }
step b_delp1   { DELETE FROM p WHERE k = 1; }
step b_delp12  { DELETE FROM p WHERE k IN (1, 2); }
step b_lk1     { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step b_lk2     { SELECT * FROM t WHERE k = 2 FOR UPDATE; }
step b_lkdesc  { SELECT k FROM t WHERE k IN (1, 2) ORDER BY k DESC FOR UPDATE; }
step b_updb    { UPDATE tb SET v = v + 10 WHERE k = 1; }
step b_c       { COMMIT; }

session a
setup          { SET lock_timeout = '30s';
                 DO $$ BEGIN PERFORM set_config('yb_explicit_row_locking_batch_size', '1', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_rr      { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_one     { SELECT 1; }
step a_selall  { SELECT * FROM t ORDER BY k; }
step a_upd1    { UPDATE t SET v = v + 1 WHERE k = 1; }
step a_upd2    { UPDATE t SET v = v + 1 WHERE k = 2; }
step a_updm    { UPDATE tb SET v = v - 1 WHERE k = 1; }
step a_upd01   { UPDATE t SET v = v + 1 WHERE k IN (0, 1); }
step a_updret  { UPDATE t SET v = v + 1 WHERE k = 1 RETURNING k, v; }
step a_updn    { UPDATE tn SET v = v + 1 WHERE k = 1; }
step a_upda    { UPDATE ta SET v = v + 1 WHERE k = 1; }
step a_gupd    { UPDATE t SET v = v + 1 WHERE k IN (0, 1) AND gate(k); }
step a_glock   { SELECT k FROM t WHERE k IN (1, 2) AND gate(k) FOR UPDATE; }
step a_fothers { SELECT f_others(); }
step a_fser    { SELECT f_ser(); }
step a_insc    { INSERT INTO c VALUES (1, 1), (2, 2); }
step a_sp      { SAVEPOINT s; }
step a_rbsp    { ROLLBACK TO SAVEPOINT s; }
step a_lk1     { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step a_lk2     { SELECT * FROM t WHERE k = 2 FOR UPDATE; }
step a_do      {
  DO $$ BEGIN
    BEGIN
      INSERT INTO aud VALUES ('do');
      UPDATE t SET v = v + 1 WHERE k IN (0, 1);
    EXCEPTION WHEN division_by_zero THEN NULL;
    END;
  END $$;
}
step a_reset   { DO $$ BEGIN PERFORM pg_stat_statements_reset(); EXCEPTION WHEN undefined_function THEN RAISE NOTICE 'no pg_stat_statements'; END $$; }
step a_stats   {
  DO $$ DECLARE r record; BEGIN
    FOR r IN EXECUTE 'SELECT calls, conflict_retries, total_retries FROM pg_stat_statements WHERE query LIKE ''UPDATE tb SET v = v - %''' LOOP
      RAISE NOTICE 'calls=% conflict_retries=% total_retries=%', r.calls, r.conflict_retries, r.total_retries;
    END LOOP;
  EXCEPTION WHEN undefined_table OR undefined_column THEN RAISE NOTICE 'no pg_stat_statements';
  END $$;
}
step a_c       { COMMIT; }

# n: a session with the explicit row-lock batch off (single-lock path).
session n
setup          { SET lock_timeout = '30s';
                 DO $$ BEGIN PERFORM set_config('yb_explicit_row_locking_batch_size', '1', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step n_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step n_nowait  { SELECT * FROM t WHERE k = 1 FOR UPDATE NOWAIT; }
step n_c       { COMMIT; }

# d: a session with the default (batched) row-lock path, for P8 deadlocks.
session d
setup          { SET lock_timeout = '30s'; }
step d_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step d_one     { SELECT 1; }
step d_lk1     { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step d_lk2     { SELECT * FROM t WHERE k = 2 FOR UPDATE; }
step d_c       { COMMIT; }

session e
setup          { SET lock_timeout = '30s'; }
step e_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step e_one     { SELECT 1; }
step e_lk1     { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step e_lk2     { SELECT * FROM t WHERE k = 2 FOR UPDATE; }
step e_c       { COMMIT; }

# l: listener, and a gate holder.
session l
step l_listen  { LISTEN ch; }
step l_poll    { SELECT 1 AS poll; }
step l_lock2   { SELECT pg_advisory_lock(2); }
step l_unlock2 { SELECT pg_advisory_unlock(2); }

# r: reader.
session r
step r_sel     { SELECT * FROM t ORDER BY k; }
step r_aud     { SELECT note, count(*) FROM aud GROUP BY note ORDER BY note; }
step r_tb      { SELECT * FROM tb; }
step r_retries {
  DO $$ DECLARE r record; BEGIN
    FOR r IN EXECUTE 'SELECT query, total_retries FROM pg_stat_statements WHERE dbid = (SELECT oid FROM pg_database WHERE datname = current_database()) AND total_retries > 0 ORDER BY query' LOOP
      RAISE NOTICE 'yb retried % x: %', r.total_retries, r.query;
    END LOOP;
  EXCEPTION WHEN undefined_table OR undefined_column THEN NULL;
  END $$;
}
step r_fk      { SELECT c.k, c.pk, p.k IS NULL AS orphan FROM c LEFT JOIN p ON p.k = c.pk ORDER BY c.k; }

# ---------------- R-1 ----------------

# case: id=R-1-2 kind=3 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: RET-9  expect: RETURNING shows one row (1, 21)
permutation b_begin b_upd1 a_begin a_one a_updret b_c a_c r_sel r_retries

# case: id=R-1-3 kind=15 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: config=yb_enable_listen_notify:true; context=later
# checks: RET-9  expect: listener gets exactly one notification on ch
permutation l_listen b_begin b_updn a_begin a_one a_updn b_c a_c l_poll r_retries

# case: id=R-1-4 kind=12 other=P2 own=O3 timing=T3 level=RC shape=S1
# settings: context=in-function
# checks: RC-2  expect: f_others returns 'ok' after the wait; row 1 = 21
# YB: known failure #20731; PostgreSQL 17 gives waits, returns 'ok'; row 1 = 21; YB gives f_others
#   returns 'caught YB003'; row 1 = 20 (both runs).
permutation b_begin b_upd1 a_begin a_one a_fothers b_c a_c r_sel r_retries

# case: id=R-1-5 kind=12 other=P2 own=O3 timing=T3 level=RR shape=S1
# settings: context=later
# checks: ERR-2  expect: f_ser returns 'caught 40001' after the wait; row 1 = 20
# YB: known failure #36740; PostgreSQL 17 gives handler catches 40001, returns 'caught 40001'; YB
#   gives 40001 escapes WHEN serialization_failure handler.
permutation a_rr a_selall b_begin b_upd1 a_fser b_c a_c r_sel r_retries

# ---------------- R-2 ----------------

# case: id=R-2-1 kind=3 other=P2 own=O1 timing=T3 level=RC shape=S1
# settings: context=later
# checks: RC-4  expect: row 2 = 21 (earlier statement kept) and row 1 = 21
permutation b_begin b_upd1 a_begin a_upd2 a_upd1 b_c a_c r_sel r_retries

# case: id=R-2-2 kind=3 other=P8 own=O0 timing=T3 level=RC shape=S1
# settings: context=first
# checks: RET-1  expect (YB rule): both lockers finish, no 40P01. PG17 gives 40P01 to one.
# rerun 23:37: a_c moved before b_c; on YB the retried b waits on a, so b_c could never run first.
permutation l_lock2 a_begin a_glock b_begin b_lkdesc l_unlock2 a_c b_c r_sel r_retries

# case: id=R-2-3 kind=3 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=autocommit
# checks: RET-1  expect: a_upd01 waits, then updates; rows 0 = 1, 1 = 21
permutation b_begin b_upd1 a_upd01 b_c r_sel r_retries

# case: id=R-2-4 kind=3 other=P2 own=O0 timing=T2 level=RR shape=S1
# settings: context=first
# checks: RET-2  expect (YB rule): transparent restart, row 1 = 21. PG17: 40001.
permutation b_begin b_gate0 b_upd1 a_rr a_gupd b_c a_c r_sel r_retries

# ---------------- R-3 ----------------

# case: id=R-3-1 kind=11 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: RC-4  expect: aud has one row 'ta 1 21'
permutation b_begin b_upda a_begin a_one a_upda b_c a_c r_aud r_retries

# case: id=R-3-3 kind=7 other=P4 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: INT-2  expect: a_insc waits, then 23503; no orphan in c
permutation b_begin b_delp1 a_begin a_one a_insc b_c a_c r_fk r_retries
permutation b_begin b_delp12 a_begin a_one a_insc b_c a_c r_fk r_retries

# ---------------- R-4, R-5, R-6 ----------------

# case: id=R-4-2 kind=12 other=P2 own=O3 timing=T3 level=RC shape=S1
# settings: context=autocommit
# checks: RET-6  expect: DO waits then completes; aud has 'do' once; rows 0 = 1, 1 = 21
permutation b_begin b_upd1 a_do b_c r_sel r_aud r_retries

# case: id=R-5-1 kind=26 other=P2 own=O2 timing=T3 level=RC shape=S1
# settings: context=later
# checks: TXN-6  expect: after ROLLBACK TO s, row 2 = 21 (kept), row 1 = 20 (only b's)
permutation b_begin b_upd1 a_begin a_upd2 a_sp a_upd1 b_c a_rbsp a_c r_sel r_retries

# case: id=R-6-1 kind=15 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# tb has a BEFORE row trigger so the UPDATE is not pushed down and a query-layer retry happens.
# checks: RET-9  expect: tb row 1 = 19; YB pg_stat_statements: calls=1 and one conflict retry
permutation a_reset b_begin b_updb a_begin a_one a_updm b_c a_c a_stats r_tb r_retries

# ---------------- R-7 ----------------

# case: id=R-7-1 kind=2 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: RC-2  expect: waits, then returns (1, 20)
permutation b_begin b_upd1 d_begin d_one d_lk1 b_c d_c r_retries

# case: id=R-7-3 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: batching=batch-off
# checks: CON-5  expect: 55P03 (could not obtain lock) at once
permutation b_begin b_lk1 n_begin n_nowait b_c n_c r_retries

# case: id=R-7-4 kind=2 other=P8 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: CON-3  expect: one session gets 40P01; the other completes
permutation d_begin d_one e_begin e_one d_lk1 e_lk2 d_lk2 e_lk1 d_c e_c r_retries
