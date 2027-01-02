# Known failures: site-derived YSQL transaction cases that YB gets wrong today, not reported on
# GitHub yet (new); family T (read time). The expected output is PostgreSQL 17's correct answer, so
# this test fails on YB until the issues below are fixed. When a case passes, move it back to its
# source spec (yb.orig.txn-site-<source>) and drop its known-failure line.
#
# Cases (source, issue):
#   T-1-2 (A-01, BUG-9), T-2-3 (A-01, BUG-9), T-9-1 (A-01, BUG-9), T-14-2 (A-02, new, owner to
#   decide), T-14-3 (A-02, new), T-3-4 (A-03, new), T-12-3 (A-03, new).
#
# The cases come from several source specs. Each source's setup runs in its own schema (src_a01,
# src_a02, src_a03), which its sessions use as search_path. Sessions and steps from A-02, A-03
# carry the source as a suffix (step a_c of A-02 is a_c_a02 here); the case comments keep the
# original names.

setup { CREATE SCHEMA IF NOT EXISTS src_a01; SET search_path = src_a01; }

setup
{
  DROP TABLE IF EXISTS t, newt, marks CASCADE;
  DROP FUNCTION IF EXISTS gate(int);
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t SELECT g, g * 10 FROM generate_series(1, 6) g;
  CREATE TABLE marks (ts bigint);
  CREATE FUNCTION gate(int) RETURNS bool LANGUAGE plpgsql STABLE AS $$
  BEGIN
    PERFORM pg_advisory_lock_shared($1);
    PERFORM pg_advisory_unlock_shared($1);
    RETURN true;
  END $$;
}

setup { CREATE SCHEMA IF NOT EXISTS src_a02; SET search_path = src_a02; }

setup
{
  DROP TABLE IF EXISTS t, tr, t2, trg_t, trg_a, audit CASCADE;
  DROP FUNCTION IF EXISTS f(int), scnt(), trg_f(), trg_fa() CASCADE;
  DROP PROCEDURE IF EXISTS pr();
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t SELECT g, g * 10 FROM generate_series(1, 6) g;
  DO $$ BEGIN
    IF version() LIKE '%-YB-%' THEN
      EXECUTE 'CREATE TABLE tr (k int, v int, PRIMARY KEY (k ASC))';
    ELSE
      EXECUTE 'CREATE TABLE tr (k int PRIMARY KEY, v int)';
    END IF;
  END $$;
  INSERT INTO tr SELECT g, g * 10 FROM generate_series(1, 6) g;
  CREATE TABLE t2 (k int PRIMARY KEY);
  CREATE TABLE trg_t (k int PRIMARY KEY, v int);
  CREATE TABLE trg_a (k int PRIMARY KEY, v int);
  CREATE TABLE audit (n bigint);
  CREATE FUNCTION f(int) RETURNS bigint LANGUAGE plpgsql VOLATILE AS $$
  BEGIN
    IF $1 = 1 THEN
      PERFORM pg_advisory_lock_shared(2);
      PERFORM pg_advisory_unlock_shared(2);
    END IF;
    RETURN (SELECT count(*) FROM t2);
  END $$;
  CREATE FUNCTION scnt() RETURNS bigint LANGUAGE plpgsql STABLE AS $$
  BEGIN
    PERFORM pg_advisory_lock_shared(1);
    PERFORM pg_advisory_unlock_shared(1);
    RETURN (SELECT count(*) FROM t2);
  END $$;
  CREATE FUNCTION trg_f() RETURNS trigger LANGUAGE plpgsql AS $$
  DECLARE n bigint;
  BEGIN
    PERFORM pg_advisory_lock_shared(1);
    PERFORM pg_advisory_unlock_shared(1);
    SELECT count(*) INTO n FROM t2;
    NEW.v := n;
    RETURN NEW;
  END $$;
  CREATE FUNCTION trg_fa() RETURNS trigger LANGUAGE plpgsql AS $$
  DECLARE n bigint;
  BEGIN
    PERFORM pg_advisory_lock_shared(1);
    PERFORM pg_advisory_unlock_shared(1);
    INSERT INTO audit SELECT count(*) FROM t2;
    SELECT count(*) INTO n FROM t2;
    NEW.v := n;
    RETURN NEW;
  END $$;
  CREATE TRIGGER trg_t_bi BEFORE INSERT ON trg_t FOR EACH ROW EXECUTE FUNCTION trg_f();
  CREATE TRIGGER trg_a_bi BEFORE INSERT ON trg_a FOR EACH ROW EXECUTE FUNCTION trg_fa();
  CREATE PROCEDURE pr() LANGUAGE plpgsql AS $$
  DECLARE n bigint;
  BEGIN
    SELECT count(*) INTO n FROM t2;
    RAISE NOTICE 'before COMMIT: %', n;
    COMMIT;
    PERFORM pg_advisory_lock_shared(1);
    PERFORM pg_advisory_unlock_shared(1);
    SELECT count(*) INTO n FROM t2;
    RAISE NOTICE 'after COMMIT and gate: %', n;
  END $$;
}

setup { CREATE SCHEMA IF NOT EXISTS src_a03; SET search_path = src_a03; }

setup
{
  DROP TABLE IF EXISTS t, p, c, pn, cn, c2, pp, cpp, pc, cc, g0, g1, g2, pm, cm, pd, cd CASCADE;
  DROP FUNCTION IF EXISTS vgate(int);
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t SELECT g, g * 10 FROM generate_series(1, 6) g;
  CREATE FUNCTION vgate(int) RETURNS bool LANGUAGE plpgsql VOLATILE AS $$
  BEGIN
    IF $1 = 1 THEN
      PERFORM pg_advisory_lock_shared(1);
      PERFORM pg_advisory_unlock_shared(1);
    END IF;
    RETURN true;
  END $$;
  -- plain FK, batched check (T-12) and cascade parent for T-3-1
  CREATE TABLE p (k int PRIMARY KEY);
  INSERT INTO p SELECT generate_series(1, 4);
  CREATE TABLE c (k int PRIMARY KEY, pref int REFERENCES p ON DELETE CASCADE);
  -- NO ACTION (T-3-2)
  CREATE TABLE pn (k int PRIMARY KEY);
  INSERT INTO pn VALUES (1);
  CREATE TABLE cn (k int PRIMARY KEY, pref int REFERENCES pn);
  -- table for ADD FOREIGN KEY (T-3-3)
  CREATE TABLE c2 (k int PRIMARY KEY, pref int);
  INSERT INTO c2 VALUES (1, 1);
  -- partitioned parent (T-3-4)
  CREATE TABLE pp (k int PRIMARY KEY) PARTITION BY RANGE (k);
  CREATE TABLE pp1 PARTITION OF pp FOR VALUES FROM (0) TO (100);
  INSERT INTO pp VALUES (1);
  CREATE TABLE cpp (k int PRIMARY KEY, pref int REFERENCES pp);
  -- cascade parent for T-13-1
  CREATE TABLE pc (k int PRIMARY KEY);
  INSERT INTO pc VALUES (1), (2);
  CREATE TABLE cc (k int PRIMARY KEY, pref int REFERENCES pc ON DELETE CASCADE);
  -- three-level cascade (T-13-2)
  CREATE TABLE g0 (k int PRIMARY KEY);
  CREATE TABLE g1 (k int PRIMARY KEY, pref int REFERENCES g0 ON DELETE CASCADE);
  CREATE TABLE g2 (k int PRIMARY KEY, pref int REFERENCES g1 ON DELETE CASCADE);
  INSERT INTO g0 VALUES (1); INSERT INTO g1 VALUES (10, 1); INSERT INTO g2 VALUES (100, 10);
  -- FK with mismatched types: SPI fallback (T-13-3, T-13-4)
  CREATE TABLE pm (k int PRIMARY KEY);
  INSERT INTO pm VALUES (8);
  CREATE TABLE cm (k int PRIMARY KEY, pref bigint REFERENCES pm);
  -- deferred FK (T-15)
  CREATE TABLE pd (k int PRIMARY KEY);
  INSERT INTO pd SELECT generate_series(1, 4);
  CREATE TABLE cd (k int PRIMARY KEY, pref int REFERENCES pd DEFERRABLE INITIALLY DEFERRED);
}

teardown
{
  SET search_path = src_a01;
  DROP TABLE IF EXISTS t, newt, marks CASCADE;
  DROP FUNCTION IF EXISTS gate(int);
  SET search_path = src_a02;
  DROP TABLE IF EXISTS t, tr, t2, trg_t, trg_a, audit CASCADE;
  DROP FUNCTION IF EXISTS f(int), scnt(), trg_f(), trg_fa() CASCADE;
  DROP PROCEDURE IF EXISTS pr();
  SET search_path = src_a03;
  DROP TABLE IF EXISTS t, p, c, pn, cn, c2, pp, cpp, pc, cc, g0, g1, g2, pm, cm, pd, cd CASCADE;
  DROP FUNCTION IF EXISTS vgate(int);
}

session a
setup
{
  SET lock_timeout = '20s'; SET statement_timeout = '60s';
  SET search_path = src_a01;
}
step a_rc     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_rr     { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_sel    { SELECT k, v FROM t WHERE k = 1; }
step a_selg   { SELECT k, v FROM t WHERE k = 1 AND gate(1); }
step a_one    { SELECT 1 AS one; }
step a_decl   { DECLARE c CURSOR FOR SELECT k, v FROM t WHERE k <= 2 ORDER BY k; }
step a_fetch  { FETCH ALL c; }
step a_c      { COMMIT; }

session b
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; SET search_path = src_a01; }
step b_begin  { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_gate   { SELECT pg_advisory_xact_lock(1); }
step b_upd    { UPDATE t SET v = v + 1 WHERE k = 1; }
step b_c      { COMMIT; }

session s_a02
setup
{
  SET lock_timeout = '20s'; SET statement_timeout = '60s';
  SELECT count(set_config(name, 'on', false)) FROM pg_settings WHERE name = 'yb_speculatively_execute_pl_statements';
  SET search_path = src_a02;
}
step s_ins_a02    { INSERT INTO trg_t SELECT k, 0 FROM t WHERE k = 1; }
step s_insa_a02   { INSERT INTO trg_a SELECT k, 0 FROM t WHERE k = 1; }
step s_show_a02   { SELECT 'trg_t' AS tbl, k, v FROM trg_t UNION ALL SELECT 'trg_a', k, v FROM trg_a UNION ALL SELECT 'audit', n, NULL FROM audit ORDER BY 1, 2; }

session b_a02
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; SET search_path = src_a02; }
step b_begin_a02  { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_gate_a02   { SELECT pg_advisory_xact_lock(1); }
step b_ins2_a02   { INSERT INTO t2 VALUES (1); }
step b_c_a02      { COMMIT; }

session a_a03
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; SET search_path = src_a03; }
step a_rr_a03     { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_sel_a03    { SELECT k, v FROM t WHERE k = 1; }
step a_sleep_a03  { SELECT pg_sleep(0.7) IS NULL AS slept; }
step a_inscpp_a03 { INSERT INTO cpp VALUES (1, 5); }
step a_c12_3_a03  { INSERT INTO c VALUES (102, 6); }
step a_c_a03      { COMMIT; }

session b_a03
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; SET search_path = src_a03; }
step b_inspp_a03  { INSERT INTO pp VALUES (5); }
step b_insp6_a03  { INSERT INTO p VALUES (6); }

# known-failure: category=new issue=BUG-9 family=T (read time)
# case: id=T-1-2 kind=1 other=P2 own=O0 timing=T2 level=RC shape=S1
# checks: RC-1  expect: a_selg shows v=10 (snapshot at statement start)
# YB: known failure BUG-9; PostgreSQL 17 gives returns v=10; YB gives returns v=11 (commit after
#   statement start).
permutation b_begin b_gate b_upd a_rc a_selg b_c a_c

# known-failure: category=new issue=BUG-9 family=T (read time)
# case: id=T-2-3 kind=1 other=P2 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: RR-1  expect: SELECT 1 fixes the snapshot; SELECT v returns 10
# YB: known failure BUG-9; PostgreSQL 17 gives returns v=10; YB gives second SELECT returns v=11.
permutation a_rr a_one b_upd a_sel a_c

# known-failure: category=new issue=BUG-9 family=T (read time)
# case: id=T-9-1 kind=24 other=P2 own=O0 timing=T2 level=RC shape=S1
# settings: context=later
# checks: RC-1, TXN-7  expect: FETCH ALL returns old values (1,10),(2,20) (snapshot at DECLARE)
# YB: known failure BUG-9; PostgreSQL 17 gives returns v=10; YB gives FETCH ALL returns v=11.
permutation a_rc a_decl b_upd a_fetch a_c

# known-failure: category=new issue=new family=T (read time) owner-to-decide
# case: id=T-14-2 kind=11 other=P1 own=O0 timing=T2 level=RC shape=S1
# settings: batching=speculative-pl
# checks: RC-6  expect: the trigger's SELECT still sees b's row: trg_t.v = 1
# YB: known failure new; PostgreSQL 17 gives v=1; YB gives trigger SELECT INTO misses b row: v=0.
permutation b_begin_a02 b_gate_a02 b_ins2_a02 s_ins_a02 b_c_a02 s_show_a02

# known-failure: category=new issue=new family=T (read time)
# case: id=T-14-3 kind=11 other=P1 own=O0 timing=T2 level=RC shape=S1
# settings: batching=speculative-pl
# checks: DEV-13  expect: audit.n may be 0 (DEV-13: DML reuses the outer read point); trg_a.v = 1 (SELECT INTO is fresh). PG17: 1 and 1
# YB: known failure new; PostgreSQL 17 gives audit=1, v=1; YB gives audit=0 (DEV-13 allowed) but
#   SELECT INTO v=0.
permutation b_begin_a02 b_gate_a02 b_ins2_a02 s_insa_a02 b_c_a02 s_show_a02

# known-failure: category=new issue=new family=T (read time)
# case: id=T-3-4 kind=8 other=P1 own=O0 timing=T1 level=RR shape=partitioned-parent
# settings: context=later
# checks: INT-2  expect: child INSERT succeeds (PG17 finds the new parent through the latest snapshot)
# YB: known failure new; PostgreSQL 17 gives INSERT succeeds; YB gives child INSERT fails 40001.
permutation a_rr_a03 a_sel_a03 b_inspp_a03 a_inscpp_a03 a_c_a03
permutation a_rr_a03 a_sel_a03 a_sleep_a03 b_inspp_a03 a_inscpp_a03 a_c_a03

# known-failure: category=new issue=new family=T (read time)
# case: id=T-12-3 kind=7 other=P1 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: INT-2  expect: 23503 (parent not in the snapshot)
# YB: known failure run1203:g7-F2; PostgreSQL 17 gives 23503; YB gives 40001.
permutation a_rr_a03 a_sel_a03 b_insp6_a03 a_c12_3_a03 a_c_a03
permutation a_rr_a03 a_sel_a03 a_sleep_a03 b_insp6_a03 a_c12_3_a03 a_c_a03
