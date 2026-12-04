# Site-derived YSQL transaction tests, group E: commit, abort and query-layer retry (C, R and G
# sites). Each case was derived from a code site (the branch it must reach and the rule it checks
# are in its 'case:' / 'checks:' lines) and was validated on PostgreSQL 17 first; source
# E-03.spec. The expected output records today's YB behaviour, including known failures and
# deviations, which are marked with 'YB:' comments.
#
# Group E, spec 03: retry gates G-2 to G-14.
# t has a no-op BEFORE UPDATE trigger so UPDATEs read in PG first and a
# conflict comes back as a query-layer retry (no tserver-side re-read).
# r_retries prints, on YB only, the statements pg_stat_statements saw retried.
# t is range-keyed on YB (hash PK on PG, where heap order is insertion order).
# b is the other session (P2: UPDATE v = v + 10 on row 1). T2 uses gate(k):
# b holds advisory xact lock 0, our UPDATE reads rows 0 and 1, blocks on
# gate(0), b commits, and our write of row 1 conflicts with b's commit.

setup
{
  DROP TABLE IF EXISTS t, lg, cd, p, t2s, n1, n3, n4, nt CASCADE;
  DROP FUNCTION IF EXISTS gate(int), t_noop(), f_ddl(), f_ddl2();
  DROP PROCEDURE IF EXISTS p_commit(), p_rb(), p_sql();
  DO $$ BEGIN
    EXECUTE 'CREATE TABLE t (k int, v int, PRIMARY KEY (k ASC))';
  EXCEPTION WHEN syntax_error THEN
    CREATE TABLE t (k int PRIMARY KEY, v int);
  END $$;
  INSERT INTO t VALUES (0, 0), (1, 10), (2, 20), (3, 30);
  CREATE FUNCTION t_noop() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NEW; END $$;
  CREATE TRIGGER t_b BEFORE UPDATE ON t FOR EACH ROW EXECUTE FUNCTION t_noop();
  CREATE TABLE lg (note text);
  CREATE TABLE t2s (k int PRIMARY KEY);
  CREATE TABLE p (k int PRIMARY KEY);
  INSERT INTO p VALUES (1), (2);
  CREATE TABLE cd (k int PRIMARY KEY, pk int REFERENCES p DEFERRABLE INITIALLY DEFERRED);
  CREATE FUNCTION gate(int) RETURNS bool LANGUAGE plpgsql STABLE AS $$
  BEGIN
    PERFORM pg_advisory_lock_shared($1);
    PERFORM pg_advisory_unlock_shared($1);
    RETURN true;
  END $$;
  CREATE PROCEDURE p_commit() LANGUAGE plpgsql AS $$
  BEGIN
    INSERT INTO lg VALUES ('part1');
    COMMIT;
    UPDATE t SET v = v + 1 WHERE k IN (0, 1);
  END $$;
  CREATE PROCEDURE p_rb() LANGUAGE plpgsql AS $$
  BEGIN
    INSERT INTO lg VALUES ('x');
    ROLLBACK;
    INSERT INTO lg VALUES ('y');
    UPDATE t SET v = v + 1 WHERE k IN (0, 1);
  END $$;
  CREATE PROCEDURE p_sql() LANGUAGE sql AS $$
    ANALYZE t2s;
    UPDATE t SET v = v + 1 WHERE k IN (0, 1) AND gate(k);
  $$;
  CREATE FUNCTION f_ddl() RETURNS int LANGUAGE plpgsql AS $$
  BEGIN
    CREATE TABLE n3 (k int);
    UPDATE t SET v = v + 1 WHERE k IN (0, 1) AND gate(k);
    RETURN 1;
  END $$;
  CREATE FUNCTION f_ddl2() RETURNS int LANGUAGE plpgsql AS $$
  BEGIN
    CREATE TABLE n4 (k int);
    UPDATE t SET v = v + 1 WHERE k IN (0, 1);
    RETURN 1;
  END $$;
  DO $$ BEGIN
    EXECUTE 'SELECT pg_stat_statements_reset(0, (SELECT oid FROM pg_database WHERE datname = current_database()), 0)';
  EXCEPTION WHEN undefined_function THEN NULL;
  END $$;
}

teardown
{
  DROP TABLE IF EXISTS t, lg, cd, p, t2s, n1, n3, n4, nt CASCADE;
  DROP FUNCTION IF EXISTS gate(int), t_noop(), f_ddl(), f_ddl2();
  DROP PROCEDURE IF EXISTS p_commit(), p_rb(), p_sql();
}

session b
setup          { SET lock_timeout = '30s'; }
step b_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_gate0   { SELECT pg_advisory_xact_lock(0); }
step b_upd1    { UPDATE t SET v = v + 10 WHERE k = 1; }
step b_upd2    { UPDATE t SET v = v + 10 WHERE k = 2; }
step b_delp1   { DELETE FROM p WHERE k = 1; }
step b_c       { COMMIT; }

# a: READ COMMITTED (session default).
session a
setup          { SET lock_timeout = '30s'; }
step a_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_rr      { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_one     { SELECT 1; }
step a_selall  { SELECT * FROM t ORDER BY k; }
step a_set     { SET LOCAL work_mem = '8MB'; }
step a_upd1    { UPDATE t SET v = v + 1 WHERE k = 1; }
step a_upd2    { UPDATE t SET v = v + 1 WHERE k = 2; }
step a_gupd    { UPDATE t SET v = v + 1 WHERE k IN (0, 1) AND gate(k); }
step a_multi   { UPDATE t SET v = v + 1 WHERE k = 2; UPDATE t SET v = v + 1 WHERE k IN (0, 1); }
step a_notice  { DO $$ BEGIN RAISE NOTICE 'before'; UPDATE t SET v = v + 1 WHERE k IN (0, 1); END $$; }
step a_callc   { CALL p_commit(); }
step a_callrb  { CALL p_rb(); }
step a_ddl     { ALTER TABLE t ADD COLUMN extra int; }
step a_doddl   { DO $$ BEGIN CREATE TABLE n1 (k int); INSERT INTO n1 VALUES (1); UPDATE t SET v = v + 1 WHERE k IN (0, 1); END $$; }
step a_cntn1   { SELECT count(*) AS n1_rows FROM n1; }
step a_selp    { SELECT * FROM p ORDER BY k; }
step a_inscd   { INSERT INTO cd VALUES (1, 1); }
step a_decl    { DECLARE cur CURSOR FOR SELECT * FROM t ORDER BY k FOR UPDATE; }
step a_fetch   { FETCH 1 FROM cur; }
step a_newtab  { CREATE TABLE nt (k int PRIMARY KEY); }
step a_insnew  { INSERT INTO nt VALUES (1); }
step a_fddl2   { SELECT f_ddl2(); }
step a_c       { COMMIT; }

# m: retry limit 0; q: retry limit 1.
session m
setup          { SET lock_timeout = '30s';
                 DO $$ BEGIN PERFORM set_config('yb_max_query_layer_retries', '0', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step m_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step m_one     { SELECT 1; }
step m_upd1    { UPDATE t SET v = v + 1 WHERE k = 1; }
step m_c       { COMMIT; }

session q
setup          { SET lock_timeout = '30s';
                 DO $$ BEGIN PERFORM set_config('yb_max_query_layer_retries', '1', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step q_begin   { BEGIN ISOLATION LEVEL READ COMMITTED; }
step q_one     { SELECT 1; }
step q_upd1    { UPDATE t SET v = v + 1 WHERE k = 1; }
step q_upd2    { UPDATE t SET v = v + 1 WHERE k = 2; }
step q_c       { COMMIT; }

# v: REPEATABLE READ by default (autocommit statements run RR).
session v
setup          { SET lock_timeout = '30s'; SET default_transaction_isolation = 'repeatable read'; }
step v_inscd   { INSERT INTO cd VALUES (1, 1); }
step v_dogate  { DO $$ BEGIN UPDATE t SET v = v + 1 WHERE k IN (0, 1) AND gate(k); END $$; }
step v_prep    { PREPARE pu AS UPDATE t SET v = v + 1 WHERE k IN (0, 1) AND gate(k); }
step v_begin   { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step v_exec    { EXECUTE pu; }
step v_fddl    { SELECT f_ddl(); }
step v_c       { COMMIT; }

# w: RR, DO opted in.  x: RR, CALL opted in.
session w
setup          { SET lock_timeout = '30s'; SET default_transaction_isolation = 'repeatable read';
                 DO $$ BEGIN PERFORM set_config('yb_extra_commands_to_retry', 'DO', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step w_dogate  { DO $$ BEGIN UPDATE t SET v = v + 1 WHERE k IN (0, 1) AND gate(k); END $$; }
step w_doan    { DO $$ BEGIN ANALYZE t2s; UPDATE t SET v = v + 1 WHERE k IN (0, 1) AND gate(k); END $$; }

session x
setup          { SET lock_timeout = '30s'; SET default_transaction_isolation = 'repeatable read';
                 DO $$ BEGIN PERFORM set_config('yb_extra_commands_to_retry', 'CALL', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step x_callsql { CALL p_sql(); }

session r
step r_sel     { SELECT * FROM t ORDER BY k; }
step r_lg      { SELECT note, count(*) FROM lg GROUP BY note ORDER BY note; }
step r_cd      { SELECT * FROM cd; }
step r_n       { SELECT relname FROM pg_class WHERE relname IN ('n1', 'n3', 'n4', 'nt') ORDER BY relname; }
step r_retries {
  DO $$ DECLARE r record; BEGIN
    FOR r IN EXECUTE 'SELECT query, total_retries FROM pg_stat_statements WHERE dbid = (SELECT oid FROM pg_database WHERE datname = current_database()) AND total_retries > 0 ORDER BY query' LOOP
      RAISE NOTICE 'yb retried % x: %', r.total_retries, r.query;
    END LOOP;
  EXCEPTION WHEN undefined_table OR undefined_column THEN NULL;
  END $$;
}

# ---------------- G-2 to G-5 ----------------

# case: id=G-2-1 kind=3 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=multi-stmt
# checks: RET-5  expect (YB rule): 40001 with the multi-statement note; row 2 not updated. PG17: waits, both apply.
# YB: deviation RET-5: PostgreSQL 17 gives waits; both statements apply; YB gives 40001 with
#   multi-statement note; nothing committed.
permutation b_begin b_upd1 a_multi b_c r_sel r_retries

# case: id=G-3-1 kind=3 other=P8 own=O1 timing=T3 level=RC shape=S1
# settings: context=later
# checks: RET-4  expect: one session gets 40P01 and its block is aborted; the other completes
permutation a_begin a_one a_upd1 b_begin b_upd2 a_upd2 b_upd1 a_c b_c r_sel r_retries

# case: id=G-4-1 kind=16 other=P2 own=O0 timing=T3 level=RR shape=S1
# settings: context=later
# checks: RET-3  expect: 40001 at the second statement
permutation a_rr a_selall b_begin b_upd1 a_upd1 b_c a_c r_sel r_retries

# case: id=G-4-2 kind=16 other=P2 own=O0 timing=T2 level=RR shape=S1
# settings: context=later
# checks: RET-2  expect: owner to decide; PG17 gives 40001; code gives 40001 because SET flushed output
permutation b_begin b_gate0 b_upd1 a_rr a_set a_gupd b_c a_c r_sel r_retries

# case: id=G-5-2 kind=15 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=autocommit
# checks: RC-3  expect (YB rule): 40001 (a notice counts as output, BUG-8). PG17: waits, applies.
# YB: deviation RC-3: PostgreSQL 17 gives waits; applies; YB gives 40001 'data was already
#   transferred' after RAISE NOTICE.
permutation b_begin b_upd1 a_notice b_c r_sel r_retries

# ---------------- G-7, G-8 ----------------

# case: id=G-7-1 kind=15 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=after-commit
# checks: RET-7  expect (YB rule): 40001 with the non-atomic-commit note; lg has part1 once
# YB: deviation RET-7: PostgreSQL 17 gives waits; applies; YB gives 40001 non-atomic-commit note;
#   part1 once.
permutation b_begin b_upd1 a_callc b_c r_lg r_sel r_retries

# case: id=G-7-2 kind=15 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=after-commit
# checks: RET-7  expect: retried; lg has 'y' once and no 'x'; rows 0 = 1, 1 = 21
permutation b_begin b_upd1 a_callrb b_c r_lg r_sel r_retries

# case: id=G-8-1 kind=19 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: DDL-1  expect: ALTER waits on b's table lock, then succeeds; no 40001
permutation b_begin b_upd1 a_begin a_one a_ddl b_c a_c r_sel r_retries

# case: id=G-8-3 kind=19 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: DDL-1  expect: DO retried cleanly (n1 has one row) or fails cleanly; never 'already exists'
permutation b_begin b_upd1 a_begin a_one a_doddl b_c a_cntn1 a_c r_sel r_n r_retries

# ---------------- G-9 ----------------

# case: id=G-9-1 kind=3 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later; config=yb_max_query_layer_retries:0
# checks: RC-3  expect (YB rule): 40001 with the 'exhausted' note
# YB: deviation RC-3: PostgreSQL 17 gives waits; applies; YB gives 40001
#   'yb_max_query_layer_retries set to 0 are exhausted'.
permutation b_begin b_upd1 m_begin m_one m_upd1 b_c m_c r_sel r_retries

# case: id=G-9-2 kind=3 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later; config=yb_max_query_layer_retries:1
# checks: RC-3  expect: both statements succeed (each retried once); rows 1 = 21, 2 = 31
permutation b_begin b_upd1 q_begin q_one q_upd1 b_c b_begin b_upd2 q_upd2 b_c q_c r_sel r_retries

# ---------------- G-10 ----------------

# case: id=G-10-1 kind=10 other=P4 own=O0 timing=T3 level=RR shape=S1
# settings: context=later
# checks: RET-8  expect: COMMIT waits, then 40001; cd empty
permutation a_rr a_selp a_inscd b_begin b_delp1 a_c b_c r_cd r_retries

# case: id=G-10-2 kind=10 other=P4 own=O0 timing=T3 level=RR shape=S1
# settings: context=autocommit
# checks: RET-8  expect (YB rule): retried as first statement, ends with 23503; cd empty. PG17: 40001 expected.
permutation b_begin b_delp1 v_inscd b_c r_cd r_retries

# ---------------- G-11 ----------------

# case: id=G-11-1 kind=15 other=P2 own=O0 timing=T2 level=RR shape=S1
# settings: context=autocommit
# checks: RET-6  expect: 40001 (DO not retried under RR)
permutation b_begin b_gate0 b_upd1 v_dogate b_c r_sel r_retries

# case: id=G-11-2 kind=15 other=P2 own=O0 timing=T2 level=RR shape=S1
# settings: config=yb_extra_commands_to_retry:DO; context=autocommit
# checks: RET-6  expect (YB rule): retried; rows 0 = 1, 1 = 21. PG17: 40001.
permutation b_begin b_gate0 b_upd1 w_dogate b_c r_sel r_retries

# case: id=G-11-3 kind=15 other=P2 own=O0 timing=T2 level=RR shape=S1
# settings: config=yb_extra_commands_to_retry:DO; context=autocommit
# checks: RET-6  expect: 40001 with the 'not been validated' note
permutation b_begin b_gate0 b_upd1 w_doan b_c r_sel r_retries

# case: id=G-11-5 kind=15 other=P2 own=O0 timing=T2 level=RR shape=S1
# settings: config=yb_extra_commands_to_retry:CALL; context=autocommit
# checks: RET-6  expect: not retried (40001), same as a PL/pgSQL body
# YB: known failure new; PostgreSQL 17 gives 40001; YB gives E-04: CALL of LANGUAGE SQL proc that
#   ran COPY is retried; rows 0 = 1, 1 = 21 (both runs). E-03 (ANALYZE body): 40001 with
#   catalog-change note.
permutation b_begin b_gate0 b_upd1 x_callsql b_c r_sel r_retries

# ---------------- G-12 to G-14 ----------------

# case: id=G-12-1 kind=24 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=later
# checks: RET-10  expect: FETCHes return rows 0, 1 (v=20), 2, 3 once each
# YB: known failure #37420; PostgreSQL 17 gives FETCH returns rows 1 (v=20), 2, 3 once; YB gives
#   second FETCH: ERROR portal "cur" cannot be run; txn aborted (both runs).
permutation a_begin a_decl a_fetch b_begin b_upd1 a_fetch b_c a_fetch a_fetch a_c r_sel r_retries

# case: id=G-12-3 kind=3 other=P2 own=O0 timing=T2 level=RR shape=S1
# settings: context=first
# checks: RET-2  expect (YB rule): EXECUTE retried like UPDATE; row 1 = 21. PG17: 40001.
permutation v_prep b_begin b_gate0 b_upd1 v_begin v_exec b_c v_c r_sel r_retries

# case: id=G-13-1 kind=3 other=P2 own=O1 timing=T3 level=RC shape=S1
# settings: context=later
# checks: RC-3  expect: owner to decide; code gives 40001 with the skipped-intents note. PG17: waits, applies.
# YB: known failure #32062; PostgreSQL 17 gives waits; applies; YB gives 40001 'we have skipped
#   intents write'.
permutation b_begin b_upd1 a_begin a_newtab a_insnew a_upd1 b_c a_c r_sel r_n r_retries

# case: id=G-14-1 kind=19 other=P2 own=O0 timing=T2 level=RR shape=S1
# settings: context=autocommit
# checks: DDL-1  expect: 40001; n3 does not exist afterwards
permutation b_begin b_gate0 b_upd1 v_fddl b_c r_sel r_n r_retries

# case: id=G-14-2 kind=19 other=P2 own=O0 timing=T3 level=RC shape=S1
# settings: context=autocommit
# checks: RC-3  expect: owner to decide; code gives 40001 with the catalog note. PG17: waits, applies.
# YB: known failure #37930; PostgreSQL 17 gives waits; applies; YB gives 40001 catalog-change
#   note; n4 absent.
permutation b_begin b_upd1 a_fddl2 b_c r_sel r_n r_retries
