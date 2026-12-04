-- Site-derived YSQL transaction tests, group F: single-shard fast path (F sites). Each case was
-- derived from a code site (the branch it must reach and the rule it checks are in its 'case:' /
-- 'checks:' lines) and was validated on PostgreSQL 17 first; source F-01.sql. The expected output
-- records today's YB behaviour, including known failures and deviations, which are marked with
-- 'YB:' comments.
--
-- Group F regress cases: single-row fast path (F-1, F-2, F-4 .. F-8, F-12 .. F-15).
-- Every statement under test runs in autocommit unless the case names a wrapper.
\set VERBOSITY terse
SET client_min_messages = warning;
DROP TABLE IF EXISTS t, t2, t3, t5, tp, tc, tc2 CASCADE;
DROP FUNCTION IF EXISTS vf(), raiser(int, int), f_explain(), f_sqlexec(), trg_exec(), trg_raise() CASCADE;
SET client_min_messages = error;
DROP TABLEGROUP IF EXISTS tgf;
RESET client_min_messages;
RESET client_min_messages;
CREATE TABLE t (k int PRIMARY KEY, v int);
CREATE TABLE t3 (k int PRIMARY KEY, v int);
INSERT INTO t VALUES (1, 1);
INSERT INTO t3 VALUES (1, 1);
PREPARE p_ins(int, int) AS INSERT INTO t VALUES ($1, $2);

-- case: id=F-1-2 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=later
-- checks: TXN-2  expect: INSERT then ROLLBACK: row absent
BEGIN;
INSERT INTO t VALUES (2, 2);
ROLLBACK;
SELECT 'F-1-2' AS c, count(*) FROM t WHERE k = 2;

-- case: id=F-1-3 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=multi-stmt
-- checks: ATOM-1  expect: 'INSERT ...; SELECT 1/0' leaves no row
INSERT INTO t VALUES (3, 3)\; SELECT 1/(k-k) FROM t WHERE k = 1;
SELECT 'F-1-3' AS c, count(*) FROM t WHERE k = 3;

-- case: id=F-1-5 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=autocommit
-- checks: ATOM-1  expect: INSERT whose rule action fails leaves no row in either table
CREATE TABLE t2 (k int PRIMARY KEY, v int CHECK (v > 0));
CREATE RULE r_also AS ON INSERT TO t2 DO ALSO INSERT INTO t3 VALUES (NEW.k, 1 / (NEW.v - NEW.v));
INSERT INTO t2 VALUES (5, 5);
SELECT 'F-1-5' AS c, (SELECT count(*) FROM t2 WHERE k = 5) AS t2_rows, (SELECT count(*) FROM t3 WHERE k = 5) AS t3_rows;
DROP RULE r_also ON t2;

-- case: id=F-2-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: ATOM-1  expect: the DO block raises; the row is absent
-- YB: known failure #38938; PostgreSQL 17 gives row absent; YB gives DO raises; row kept.
DO $$ BEGIN EXECUTE 'EXECUTE p_ins(10, 10)'; RAISE EXCEPTION 'F-2-1 boom'; END $$;
SELECT 'F-2-1' AS c, count(*) FROM t WHERE k = 10;

-- case: id=F-2-2 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: ATOM-1  expect: the function raises after; the row is absent
-- YB: known failure #38938; PostgreSQL 17 gives row absent; YB gives function raises; row kept.
CREATE FUNCTION f_explain() RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) INSERT INTO t VALUES (11, 11)';
  RAISE EXCEPTION 'F-2-2 boom';
END $$;
SELECT f_explain();
SELECT 'F-2-2' AS c, count(*) FROM t WHERE k = 11;

-- case: id=F-2-3 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: ATOM-1  expect: a later statement in the function fails; the row is absent
-- YB: known failure #38938; PostgreSQL 17 gives 22012; row absent; YB gives 22012; row kept.
CREATE FUNCTION f_sqlexec() RETURNS int LANGUAGE sql AS $$
  EXECUTE p_ins(12, 12);
  SELECT (1 / (count(*) - count(*)))::int FROM t3;
$$;
SELECT f_sqlexec();
SELECT 'F-2-3' AS c, count(*) FROM t WHERE k = 12;

-- case: id=F-2-4 kind=23 other=none own=O3 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: TXN-6  expect: the caught error rolls the row back
DO $$
BEGIN
  BEGIN
    EXECUTE 'EXECUTE p_ins(13, 13)';
    RAISE EXCEPTION 'F-2-4 boom';
  EXCEPTION WHEN others THEN NULL;
  END;
END $$;
SELECT 'F-2-4' AS c, count(*) FROM t WHERE k = 13;

-- case: id=F-2-5 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: ATOM-2  expect: the outer INSERT fails a CHECK; the trigger's row is absent
-- YB: known failure #38938; PostgreSQL 17 gives 23514; row absent; YB gives 23514; trigger's row
--   kept.
CREATE FUNCTION trg_exec() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  EXECUTE 'EXECUTE p_ins(14, 14)';
  RETURN NEW;
END $$;
CREATE TRIGGER t2_bef BEFORE INSERT ON t2 FOR EACH ROW EXECUTE FUNCTION trg_exec();
INSERT INTO t2 VALUES (6, -1);
SELECT 'F-2-5' AS c, (SELECT count(*) FROM t WHERE k = 14) AS t_rows, (SELECT count(*) FROM t2 WHERE k = 6) AS t2_rows;
DROP TRIGGER t2_bef ON t2;

-- case: id=F-4-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: ATOM-1  expect: DO: INSERT t2; EXECUTE p_ins; RAISE leaves both tables unchanged
DO $$ BEGIN INSERT INTO t3 VALUES (41, 41); EXECUTE 'EXECUTE p_ins(41, 41)'; RAISE EXCEPTION 'F-4-1 boom'; END $$;
SELECT 'F-4-1' AS c, (SELECT count(*) FROM t WHERE k = 41) AS t_rows, (SELECT count(*) FROM t3 WHERE k = 41) AS t3_rows;

-- case: id=F-4-2 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: ATOM-1  expect: DO: SELECT t2; EXECUTE p_ins; RAISE leaves no row
-- YB: known failure #38938; PostgreSQL 17 gives row absent; YB gives row kept.
DO $$ BEGIN PERFORM count(*) FROM t3; EXECUTE 'EXECUTE p_ins(42, 42)'; RAISE EXCEPTION 'F-4-2 boom'; END $$;
SELECT 'F-4-2' AS c, count(*) FROM t WHERE k = 42;

-- case: id=F-4-3 kind=23 other=none own=O0 timing=- level=SER shape=S1
-- settings: context=in-function
-- checks: ATOM-1  expect: same DO block leaves no row
SET default_transaction_isolation = serializable;
DO $$ BEGIN PERFORM count(*) FROM t3; EXECUTE 'EXECUTE p_ins(43, 43)'; RAISE EXCEPTION 'F-4-3 boom'; END $$;
RESET default_transaction_isolation;
SELECT 'F-4-3' AS c, count(*) FROM t WHERE k = 43;

-- case: id=F-4-4 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: ATOM-1  expect: DO: pg_advisory_xact_lock; EXECUTE p_ins; RAISE leaves no row
DO $$ BEGIN PERFORM pg_advisory_xact_lock(4404); EXECUTE 'EXECUTE p_ins(44, 44)'; RAISE EXCEPTION 'F-4-4 boom'; END $$;
SELECT 'F-4-4' AS c, count(*) FROM t WHERE k = 44;

-- case: id=F-5-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=autocommit
-- checks: ATOM-2  expect: the UPDATE fails; the row keeps its old value
-- YB: known failure #35828; PostgreSQL 17 gives trigger raises; v=1; YB gives trigger raises; v=2
--   kept.
CREATE TABLE t5 (k int PRIMARY KEY, v int);
INSERT INTO t5 VALUES (1, 1);
CREATE FUNCTION trg_raise() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN RAISE EXCEPTION 'trigger boom on %', TG_TABLE_NAME; END $$;
CREATE TRIGGER t5_after_stmt AFTER UPDATE ON t5 FOR EACH STATEMENT EXECUTE FUNCTION trg_raise();
UPDATE t5 SET v = 2 WHERE k = 1;
SELECT 'F-5-1' AS c, v FROM t5 WHERE k = 1;

-- case: id=F-6-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: ATOM-1  expect: nested EXECUTE of the INSERT then RAISE leaves no row
CREATE FUNCTION vf() RETURNS int LANGUAGE plpgsql VOLATILE AS $$ BEGIN RETURN 60; END $$;
PREPARE p_vf(int) AS INSERT INTO t VALUES ($1, vf());
DO $$ BEGIN EXECUTE 'EXECUTE p_vf(60)'; RAISE EXCEPTION 'F-6-1 boom'; END $$;
SELECT 'F-6-1' AS c, count(*) FROM t WHERE k = 60;

-- case: id=F-7-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=autocommit
-- checks: ATOM-2  expect: UPDATE ... RETURNING v ## 0 whose function raises leaves the row unchanged
-- YB: known failure new; PostgreSQL 17 gives raiser error; v=1; YB gives raiser error; v=70 kept.
CREATE FUNCTION raiser(int, int) RETURNS int LANGUAGE plpgsql VOLATILE AS $$
BEGIN RAISE EXCEPTION 'raiser boom'; END $$;
CREATE OPERATOR ## (LEFTARG = int, RIGHTARG = int, FUNCTION = raiser);
UPDATE t SET v = 70 WHERE k = 1 RETURNING v ## 0;
SELECT 'F-7-1' AS c, v FROM t WHERE k = 1;

-- case: id=F-8-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=autocommit
-- checks: TXN-2  expect: UPDATE t SET v = 2 WHERE k = 1 RETURNING 1/(v-v): 22012; v unchanged
-- YB: known failure #39673; PostgreSQL 17 gives 22012; v unchanged; YB gives 22012; v=2 kept.
UPDATE t SET v = 2 WHERE k = 1 RETURNING 1/(v-v);
SELECT 'F-8-1' AS c, v FROM t WHERE k = 1;

-- case: id=F-8-2 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=autocommit
-- checks: TXN-2  expect: DELETE ... RETURNING 1/(v-v): 22012; row still present
-- YB: known failure #39673; PostgreSQL 17 gives 22012; row present; YB gives 22012; row deleted.
DELETE FROM t WHERE k = 1 RETURNING 1/(v-v);
SELECT 'F-8-2' AS c, count(*) FROM t WHERE k = 1;

-- case: id=F-12-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: placement=partitioned
-- checks: ATOM-2  expect: the leaf trigger raises; the row is absent
CREATE TABLE tp (k int PRIMARY KEY, v int) PARTITION BY RANGE (k);
CREATE TABLE tp1 PARTITION OF tp FOR VALUES FROM (0) TO (100);
CREATE TABLE tp2 PARTITION OF tp FOR VALUES FROM (100) TO (200);
CREATE TRIGGER tp1_after_row AFTER INSERT ON tp1 FOR EACH ROW EXECUTE FUNCTION trg_raise();
INSERT INTO tp VALUES (1, 1);
SELECT 'F-12-1' AS c, count(*) FROM tp WHERE k = 1;

-- case: id=F-13-4 kind=6 other=none own=O0 timing=- level=RC shape=S1
-- settings: config=yb_enable_ioc_do_nothing_pushdown:true
-- checks: TXN-2  expect: INSERT ... ON CONFLICT DO NOTHING RETURNING 1/(k-k): 22012; no row
-- YB: known failure #39673; PostgreSQL 17 gives 22012; row absent; YB gives 22012; row kept.
DO $$ BEGIN PERFORM set_config('yb_enable_ioc_do_nothing_pushdown', 'true', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
INSERT INTO t VALUES (130, 130) ON CONFLICT DO NOTHING RETURNING 1/(k-k);
SELECT 'F-13-4' AS c, count(*) FROM t WHERE k = 130;
DO $$ BEGIN PERFORM set_config('yb_enable_ioc_do_nothing_pushdown', 'false', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;

-- case: id=F-14-1 kind=4 other=none own=O0 timing=- level=RC shape=S1
-- settings: config=yb_disable_transactional_writes:on; context=later
-- checks: TXN-2  expect: row persists (DEV-12)
-- YB: deviation DEV-12: PostgreSQL 17 gives row absent; YB gives row persists.
DO $$ BEGIN PERFORM set_config('yb_disable_transactional_writes', 'on', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
BEGIN;
INSERT INTO t VALUES (141, 141);
ROLLBACK;
SELECT 'F-14-1' AS c, count(*) FROM t WHERE k = 141;

-- case: id=F-14-2 kind=3 other=none own=O0 timing=- level=RC shape=S1
-- settings: config=yb_disable_transactional_writes:on; context=later
-- checks: TXN-2  expect: update rolled back
INSERT INTO t3 VALUES (142, 1);
BEGIN;
UPDATE t3 SET v = 2 WHERE k = 142;
ROLLBACK;
SELECT 'F-14-2' AS c, v FROM t3 WHERE k = 142;
DO $$ BEGIN PERFORM set_config('yb_disable_transactional_writes', 'off', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;

-- colocated tables for F-15: tablegroup on YB; on PG the first three statements fail and
-- the IF NOT EXISTS statements create plain tables.
SET client_min_messages = error;
CREATE TABLEGROUP tgf;
CREATE TABLE tc (k int PRIMARY KEY, v int) TABLEGROUP tgf;
CREATE TABLE tc2 (k int PRIMARY KEY, v int) TABLEGROUP tgf;
CREATE TABLE IF NOT EXISTS tc (k int PRIMARY KEY, v int);
CREATE TABLE IF NOT EXISTS tc2 (k int PRIMARY KEY, v int);
RESET client_min_messages;

-- case: id=F-15-1 kind=20 other=none own=O0 timing=- level=RC shape=S1
-- settings: config=yb_fast_path_for_colocated_copy:on; context=autocommit; placement=colocated
-- checks: INT-12  expect: rows before the bad row persist (DEV-12)
DO $$ BEGIN PERFORM set_config('yb_fast_path_for_colocated_copy', 'on', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
COPY tc FROM stdin;
1	1
2	2
3	3
x	4
\.
SELECT 'F-15-1' AS c, count(*) FROM tc;

-- case: id=F-15-2 kind=20 other=none own=O0 timing=- level=RC shape=S1
-- settings: config=yb_fast_path_for_colocated_copy:on; context=in-function; placement=colocated
-- checks: ATOM-1  expect: the later INSERT is rolled back (COPY rows may persist per DEV-12)
-- YB: known failure new; PostgreSQL 17 gives nothing kept; YB gives COPY rows kept (2) and later
--   INSERT kept (1).
-- The data file path comes from PG_ABS_SRCDIR through a custom setting, so that
-- neither the file nor the expected output holds an absolute path.
\getenv abs_srcdir PG_ABS_SRCDIR
\set copy_ok_file :abs_srcdir '/data/yb_txn_site_copy_ok.tsv'
SET yb_txn_site.copy_ok_file = :'copy_ok_file';
DO $$
BEGIN
  EXECUTE format('COPY tc FROM %L', current_setting('yb_txn_site.copy_ok_file'));
  INSERT INTO tc2 VALUES (152, 152);
  RAISE EXCEPTION 'F-15-2 boom';
END $$;
SELECT 'F-15-2' AS c, (SELECT count(*) FROM tc WHERE k >= 100) AS copy_rows, (SELECT count(*) FROM tc2 WHERE k = 152) AS later_insert_rows;
DO $$ BEGIN PERFORM set_config('yb_fast_path_for_colocated_copy', 'off', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;

-- final state
SELECT 'final t' AS c, k, v FROM t ORDER BY k;
SELECT 'final t3' AS c, k, v FROM t3 ORDER BY k;
DEALLOCATE ALL;
SET client_min_messages = warning;
DROP TABLE IF EXISTS t, t2, t3, t5, tp, tc, tc2 CASCADE;
DROP OPERATOR IF EXISTS ## (int, int);
DROP FUNCTION IF EXISTS vf(), raiser(int, int), f_explain(), f_sqlexec(), trg_exec(), trg_raise() CASCADE;
SET client_min_messages = error;
DROP TABLEGROUP IF EXISTS tgf;
RESET client_min_messages;
