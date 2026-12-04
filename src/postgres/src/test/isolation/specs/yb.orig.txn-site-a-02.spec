# Site-derived YSQL transaction tests, group A: read time and read points (T sites). Each case was
# derived from a code site (the branch it must reach and the rule it checks are in its 'case:' /
# 'checks:' lines) and was validated on PostgreSQL 17 first; source A-02.spec. The expected output
# records today's YB behaviour, including known failures and deviations, which are marked with
# 'YB:' comments.
#
# Group A, file 02: read points around SPI, cursors and triggers (T-4, T-14).
# tr has a range primary key on YB (hash on YB would sort and read every row at once),
# so with yb_fetch_row_limit = 2 an ORDER BY k scan reads one page per 2 rows.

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

teardown
{
  DROP TABLE IF EXISTS t, tr, t2, trg_t, trg_a, audit CASCADE;
  DROP FUNCTION IF EXISTS f(int), scnt(), trg_f(), trg_fa() CASCADE;
  DROP PROCEDURE IF EXISTS pr();
}

session a
setup
{
  SET lock_timeout = '20s'; SET statement_timeout = '60s';
  SELECT count(set_config(name, '2', false)) FROM pg_settings WHERE name = 'yb_fetch_row_limit';
}
step a_rc     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_rr     { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step a_sel    { SELECT k, v FROM t WHERE k = 1; }
step a_fsel   { SELECT k, v, f(k) AS f FROM tr ORDER BY k; }
step a_decl   { DECLARE c CURSOR FOR SELECT k, v FROM tr ORDER BY k; }
step a_fetch1 { FETCH 1 FROM c; }
step a_fetch  { FETCH ALL FROM c; }
step a_other  { SELECT count(*) AS t2_rows FROM t2; }
step a_ins    { INSERT INTO trg_t SELECT k, 0 FROM t WHERE k = 1; }
step a_stable { SELECT k, scnt() AS cnt FROM t WHERE k = 1; }
step a_call   { CALL pr(); }
step a_show   { SELECT 'trg_t' AS tbl, k, v FROM trg_t UNION ALL SELECT 'trg_a', k, v FROM trg_a UNION ALL SELECT 'audit', n, NULL FROM audit ORDER BY 1, 2; }
step a_sleep  { SELECT pg_sleep(0.7) IS NULL AS slept; }
step a_c      { COMMIT; }

session s
setup
{
  SET lock_timeout = '20s'; SET statement_timeout = '60s';
  SELECT count(set_config(name, 'on', false)) FROM pg_settings WHERE name = 'yb_speculatively_execute_pl_statements';
}
step s_ins    { INSERT INTO trg_t SELECT k, 0 FROM t WHERE k = 1; }
step s_insa   { INSERT INTO trg_a SELECT k, 0 FROM t WHERE k = 1; }
step s_show   { SELECT 'trg_t' AS tbl, k, v FROM trg_t UNION ALL SELECT 'trg_a', k, v FROM trg_a UNION ALL SELECT 'audit', n, NULL FROM audit ORDER BY 1, 2; }

session b
setup         { SET lock_timeout = '20s'; SET statement_timeout = '60s'; }
step b_begin  { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_gate   { SELECT pg_advisory_xact_lock(1); }
step b_gate2  { SELECT pg_advisory_xact_lock(2); }
step b_updr6  { UPDATE tr SET v = v + 1 WHERE k = 6; }
step b_ins2   { INSERT INTO t2 VALUES (1); }
step b_c      { COMMIT; }

# case: id=T-4-1 kind=1 other=P2 own=O0 timing=T2 level=RC shape=S2
# settings: context=in-function; yb_fetch_row_limit=2
# checks: RC-1, RC-6  expect: every row as of statement start: k=6 shows v=60
permutation b_begin b_gate2 b_updr6 a_fsel b_c

# case: id=T-4-2 kind=24 other=P2 own=O0 timing=T2 level=RC shape=S2
# settings: context=later; yb_fetch_row_limit=2
# checks: RC-1, TXN-7  expect: FETCH ALL after a newer statement still shows k=6 v=60
permutation a_rc a_decl a_fetch1 b_updr6 a_other a_fetch a_c

# case: id=T-14-1 kind=11 other=P1 own=O0 timing=T2 level=RC shape=S1
# checks: RC-6  expect: the trigger's SELECT sees b's row: trg_t.v = 1
permutation b_begin b_gate b_ins2 a_ins b_c a_show

# case: id=T-14-2 kind=11 other=P1 own=O0 timing=T2 level=RC shape=S1
# settings: batching=speculative-pl
# checks: RC-6  expect: the trigger's SELECT still sees b's row: trg_t.v = 1
# YB: known failure new; PostgreSQL 17 gives v=1; YB gives trigger SELECT INTO misses b row: v=0.
permutation b_begin b_gate b_ins2 s_ins b_c s_show

# case: id=T-14-3 kind=11 other=P1 own=O0 timing=T2 level=RC shape=S1
# settings: batching=speculative-pl
# checks: DEV-13  expect: audit.n may be 0 (DEV-13: DML reuses the outer read point); trg_a.v = 1 (SELECT INTO is fresh). PG17: 1 and 1
# YB: known failure new; PostgreSQL 17 gives audit=1, v=1; YB gives audit=0 (DEV-13 allowed) but
#   SELECT INTO v=0.
permutation b_begin b_gate b_ins2 s_insa b_c s_show

# case: id=T-14-4 kind=11 other=P1 own=O0 timing=T1 level=RR shape=S1
# settings: context=later
# checks: RR-1  expect: trigger's SELECT does not see b's row: trg_t.v = 0
permutation a_rr a_sel b_ins2 a_ins a_show a_c
# same, with b's commit placed outside a's clock-uncertainty window (avoids BUG-6)
permutation a_rr a_sel a_sleep b_ins2 a_ins a_show a_c

# case: id=T-14-5 kind=11 other=P1 own=O0 timing=T2 level=RC shape=S1
# settings: context=after-commit
# checks: RC-6  expect: the NOTICE after COMMIT shows what PG17 shows
permutation b_begin b_gate b_ins2 a_call b_c

# case: id=T-14-6 kind=1 other=P1 own=O0 timing=T2 level=RC shape=S1
# settings: context=in-function (STABLE)
# checks: RC-1  expect: the STABLE function counts 0 rows in t2
permutation b_begin b_gate b_ins2 a_stable b_c
