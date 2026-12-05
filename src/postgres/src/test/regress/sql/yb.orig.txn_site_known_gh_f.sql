-- Known failures: site-derived YSQL transaction cases that YB gets wrong today, reported on
-- GitHub; family F (single-shard fast path). The expected output is PostgreSQL 17's correct
-- answer, so this test fails on YB until the issues below are fixed. When a case passes, move it
-- back to its source file (yb.orig.txn_site_<source>) and drop its known-failure line.
--
-- Cases (source, issue):
--   F-2-1 (F-01, #38938), F-2-2 (F-01, #38938), F-2-3 (F-01, #38938), F-2-5 (F-01, #38938),
--   F-4-2 (F-01, #38938), F-5-1 (F-01, #35828), F-8-1 (F-01, #39673), F-8-2 (F-01, #39673),
--   F-13-4 (F-01, #39673).
-- Every statement under test runs in autocommit unless the case names a wrapper.
\set VERBOSITY terse
SET client_min_messages = warning;
DROP TABLE IF EXISTS t, t2, t3, t5 CASCADE;
DROP FUNCTION IF EXISTS f_explain(), f_sqlexec(), trg_exec(), trg_raise() CASCADE;
RESET client_min_messages;
CREATE TABLE t (k int PRIMARY KEY, v int);
CREATE TABLE t3 (k int PRIMARY KEY, v int);
INSERT INTO t VALUES (1, 1);
INSERT INTO t3 VALUES (1, 1);
PREPARE p_ins(int, int) AS INSERT INTO t VALUES ($1, $2);
-- t2 as F-01 creates it in case F-1-5
CREATE TABLE t2 (k int PRIMARY KEY, v int CHECK (v > 0));

-- known-failure: category=gh issue=#38938 family=F (single-shard fast path)
-- case: id=F-2-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: ATOM-1  expect: the DO block raises; the row is absent
-- YB: known failure #38938; PostgreSQL 17 gives row absent; YB gives DO raises; row kept.
DO $$ BEGIN EXECUTE 'EXECUTE p_ins(10, 10)'; RAISE EXCEPTION 'F-2-1 boom'; END $$;
SELECT 'F-2-1' AS c, count(*) FROM t WHERE k = 10;

-- known-failure: category=gh issue=#38938 family=F (single-shard fast path)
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

-- known-failure: category=gh issue=#38938 family=F (single-shard fast path)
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

-- known-failure: category=gh issue=#38938 family=F (single-shard fast path)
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

-- known-failure: category=gh issue=#38938 family=F (single-shard fast path)
-- case: id=F-4-2 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: ATOM-1  expect: DO: SELECT t2; EXECUTE p_ins; RAISE leaves no row
-- YB: known failure #38938; PostgreSQL 17 gives row absent; YB gives row kept.
DO $$ BEGIN PERFORM count(*) FROM t3; EXECUTE 'EXECUTE p_ins(42, 42)'; RAISE EXCEPTION 'F-4-2 boom'; END $$;
SELECT 'F-4-2' AS c, count(*) FROM t WHERE k = 42;

-- known-failure: category=gh issue=#35828 family=F (single-shard fast path)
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

-- known-failure: category=gh issue=#39673 family=F (single-shard fast path)
-- case: id=F-8-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=autocommit
-- checks: TXN-2  expect: UPDATE t SET v = 2 WHERE k = 1 RETURNING 1/(v-v): 22012; v unchanged
-- YB: known failure #39673; PostgreSQL 17 gives 22012; v unchanged; YB gives 22012; v=2 kept.
UPDATE t SET v = 2 WHERE k = 1 RETURNING 1/(v-v);
SELECT 'F-8-1' AS c, v FROM t WHERE k = 1;

-- known-failure: category=gh issue=#39673 family=F (single-shard fast path)
-- case: id=F-8-2 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=autocommit
-- checks: TXN-2  expect: DELETE ... RETURNING 1/(v-v): 22012; row still present
-- YB: known failure #39673; PostgreSQL 17 gives 22012; row present; YB gives 22012; row deleted.
DELETE FROM t WHERE k = 1 RETURNING 1/(v-v);
SELECT 'F-8-2' AS c, count(*) FROM t WHERE k = 1;

-- known-failure: category=gh issue=#39673 family=F (single-shard fast path)
-- case: id=F-13-4 kind=6 other=none own=O0 timing=- level=RC shape=S1
-- settings: config=yb_enable_ioc_do_nothing_pushdown:true
-- checks: TXN-2  expect: INSERT ... ON CONFLICT DO NOTHING RETURNING 1/(k-k): 22012; no row
-- YB: known failure #39673; PostgreSQL 17 gives 22012; row absent; YB gives 22012; row kept.
DO $$ BEGIN PERFORM set_config('yb_enable_ioc_do_nothing_pushdown', 'true', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
INSERT INTO t VALUES (130, 130) ON CONFLICT DO NOTHING RETURNING 1/(k-k);
SELECT 'F-13-4' AS c, count(*) FROM t WHERE k = 130;
DO $$ BEGIN PERFORM set_config('yb_enable_ioc_do_nothing_pushdown', 'false', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;

DEALLOCATE ALL;
SET client_min_messages = warning;
DROP TABLE IF EXISTS t, t2, t3, t5 CASCADE;
DROP FUNCTION IF EXISTS f_explain(), f_sqlexec(), trg_exec(), trg_raise() CASCADE;
RESET client_min_messages;
