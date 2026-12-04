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

-- case: id=F-4-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: ATOM-1  expect: DO: INSERT t2; EXECUTE p_ins; RAISE leaves both tables unchanged
DO $$ BEGIN INSERT INTO t3 VALUES (41, 41); EXECUTE 'EXECUTE p_ins(41, 41)'; RAISE EXCEPTION 'F-4-1 boom'; END $$;
SELECT 'F-4-1' AS c, (SELECT count(*) FROM t WHERE k = 41) AS t_rows, (SELECT count(*) FROM t3 WHERE k = 41) AS t3_rows;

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

CREATE FUNCTION trg_raise() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN RAISE EXCEPTION 'trigger boom on %', TG_TABLE_NAME; END $$;

-- case: id=F-6-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: ATOM-1  expect: nested EXECUTE of the INSERT then RAISE leaves no row
CREATE FUNCTION vf() RETURNS int LANGUAGE plpgsql VOLATILE AS $$ BEGIN RETURN 60; END $$;
PREPARE p_vf(int) AS INSERT INTO t VALUES ($1, vf());
DO $$ BEGIN EXECUTE 'EXECUTE p_vf(60)'; RAISE EXCEPTION 'F-6-1 boom'; END $$;
SELECT 'F-6-1' AS c, count(*) FROM t WHERE k = 60;

-- case: id=F-12-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: placement=partitioned
-- checks: ATOM-2  expect: the leaf trigger raises; the row is absent
CREATE TABLE tp (k int PRIMARY KEY, v int) PARTITION BY RANGE (k);
CREATE TABLE tp1 PARTITION OF tp FOR VALUES FROM (0) TO (100);
CREATE TABLE tp2 PARTITION OF tp FOR VALUES FROM (100) TO (200);
CREATE TRIGGER tp1_after_row AFTER INSERT ON tp1 FOR EACH ROW EXECUTE FUNCTION trg_raise();
INSERT INTO tp VALUES (1, 1);
SELECT 'F-12-1' AS c, count(*) FROM tp WHERE k = 1;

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
