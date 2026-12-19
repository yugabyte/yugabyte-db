# Known failures: site-derived YSQL transaction cases that YB gets wrong today, reported on GitHub;
# family T (read time). The expected output is PostgreSQL 17's correct answer, so this test fails
# on YB until the issues below are fixed. When a case passes, move it back to its source spec
# (yb.orig.txn-site-<source>) and drop its known-failure line.
#
# Cases (source, issue):
#   T-6-5 (A-01, #39482), T-17-1 (A-01, #36935), T-3-1 (A-03, #38011), T-13-2 (A-03, #38011).
#
# The cases come from several source specs. Each source's setup runs in its own schema (src_a01,
# src_a03), which its sessions use as search_path. Sessions and steps from A-03 carry the source as
# a suffix (step a_c of A-03 is a_c_a03 here); the case comments keep the original names.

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
step a_rr     { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_sel    { SELECT k, v FROM t WHERE k = 1; }
step a_cat    { SELECT count(*) AS newt_in_pg_class FROM pg_class WHERE relname = 'newt'; }
step a_c      { COMMIT; }

session z
setup
{
  SET lock_timeout = '20s'; SET statement_timeout = '60s';
  SET default_transaction_isolation = 'serializable';
  SET search_path = src_a01;
}
step z_ro     { BEGIN READ ONLY; }
step z_rod    { BEGIN READ ONLY DEFERRABLE; }
step z_sel    { SELECT k, v FROM t WHERE k = 1; }
step z_chain  { COMMIT AND CHAIN; }
step z_iso    { SHOW transaction_read_only; }
step z_c      { COMMIT; }

session b
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; SET search_path = src_a01; }
step b_upd    { UPDATE t SET v = v + 1 WHERE k = 1; }
step b_ddl    { CREATE TABLE newt (k int); }

session a_a03
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; SET search_path = src_a03; }
step a_rr_a03     { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_sel_a03    { SELECT k, v FROM t WHERE k = 1; }
step a_sleep_a03  { SELECT pg_sleep(0.7) IS NULL AS slept; }
step a_delp_cas_a03 { DELETE FROM p WHERE k = 1; }
step a_show_c_a03 { SELECT 'c' AS tbl, k, pref FROM c ORDER BY k; }
step a_delg0_a03  { DELETE FROM g0 WHERE k = 1; }
step a_show_g_a03 { SELECT 'g1' AS tbl, k FROM g1 UNION ALL SELECT 'g2', k FROM g2 ORDER BY 1, 2; }
step a_c_a03      { COMMIT; }

session b_a03
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; SET search_path = src_a03; }
step b_insc_a03   { INSERT INTO c VALUES (200, 1); }
step b_insg2_a03  { INSERT INTO g2 VALUES (101, 10); }

# known-failure: category=gh issue=#39482 family=T (read time)
# case: id=T-6-5 kind=1 other=P2 own=O6 timing=T2 level=SER shape=S1
# settings: context=later; default_transaction_isolation=serializable
# checks: TXN-9, SER-6  expect: chained READ ONLY txn takes no read locks: b_upd does not wait
# YB: known failure #39482; PostgreSQL 17 gives no wait; YB gives b UPDATE waits on the chained
#   READ ONLY txn (both READ ONLY and READ ONLY DEFERRABLE).
permutation z_ro z_sel z_chain z_iso z_sel b_upd z_sel z_c
permutation z_rod z_sel z_chain z_iso z_sel b_upd z_sel z_c

# known-failure: category=gh issue=#36935 family=T (read time)
# case: id=T-17-1 kind=19 other=P1 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: RR-1, DDL-3  expect: count = 0 (catalog query uses the transaction snapshot)
# YB: known failure #36935; PostgreSQL 17 gives count = 0; YB gives count = 1 (sees newt).
permutation a_rr a_sel b_ddl a_cat a_c

# known-failure: category=gh issue=#38011 family=T (read time)
# case: id=T-3-1 kind=9 other=P1 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: RR-2, INT-3  expect: 40001 on the parent DELETE (PG17 crosscheck); child 200 survives
# YB: known failure BUG-2; PostgreSQL 17 gives 40001; child survives; YB gives DELETE succeeds;
#   child committed after snapshot deleted silently.
permutation a_rr_a03 a_sel_a03 b_insc_a03 a_delp_cas_a03 a_c_a03 a_show_c_a03
permutation a_rr_a03 a_sel_a03 a_sleep_a03 b_insc_a03 a_delp_cas_a03 a_c_a03 a_show_c_a03

# known-failure: category=gh issue=#38011 family=T (read time)
# case: id=T-13-2 kind=9 other=P1 own=O0 timing=T1 level=RR shape=S3
# settings: context=later
# checks: RR-2, INT-3, INT-14  expect: 40001 (PG17 crosscheck fails at level 2); g2 row 101 survives
# YB: known failure BUG-2; PostgreSQL 17 gives 40001; row survives; YB gives DELETE succeeds; g2
#   row 101 (after snapshot) deleted at level 2.
permutation a_rr_a03 a_sel_a03 b_insg2_a03 a_delg0_a03 a_c_a03 a_show_g_a03
permutation a_rr_a03 a_sel_a03 a_sleep_a03 b_insg2_a03 a_delg0_a03 a_c_a03 a_show_g_a03
