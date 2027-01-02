-- Known failures: site-derived YSQL transaction cases that YB gets wrong today, not reported on
-- GitHub yet (new); family F (single-shard fast path). The expected output is PostgreSQL 17's
-- correct answer, so this test fails on YB until the issues below are fixed. When a case passes,
-- move it back to its source file (yb.orig.txn_site_<source>) and drop its known-failure line.
--
-- Cases (source, issue):
--   F-7-1 (F-01, new), F-15-2 (F-01, new).
-- Every statement under test runs in autocommit unless the case names a wrapper.
\set VERBOSITY terse
SET client_min_messages = warning;
DROP TABLE IF EXISTS t, tc, tc2 CASCADE;
DROP OPERATOR IF EXISTS ## (int, int);
DROP FUNCTION IF EXISTS raiser(int, int) CASCADE;
SET client_min_messages = error;
DROP TABLEGROUP IF EXISTS tgf;
RESET client_min_messages;
CREATE TABLE t (k int PRIMARY KEY, v int);
INSERT INTO t VALUES (1, 1);

-- known-failure: category=new issue=new family=F (single-shard fast path)
-- case: id=F-7-1 kind=23 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=autocommit
-- checks: ATOM-2  expect: UPDATE ... RETURNING v ## 0 whose function raises leaves the row unchanged
-- YB: known failure new; PostgreSQL 17 gives raiser error; v=1; YB gives raiser error; v=70 kept.
CREATE FUNCTION raiser(int, int) RETURNS int LANGUAGE plpgsql VOLATILE AS $$
BEGIN RAISE EXCEPTION 'raiser boom'; END $$;
CREATE OPERATOR ## (LEFTARG = int, RIGHTARG = int, FUNCTION = raiser);
UPDATE t SET v = 70 WHERE k = 1 RETURNING v ## 0;
SELECT 'F-7-1' AS c, v FROM t WHERE k = 1;

-- colocated tables for F-15: tablegroup on YB; on PG the first three statements fail and
-- the IF NOT EXISTS statements create plain tables.
SET client_min_messages = error;
CREATE TABLEGROUP tgf;
CREATE TABLE tc (k int PRIMARY KEY, v int) TABLEGROUP tgf;
CREATE TABLE tc2 (k int PRIMARY KEY, v int) TABLEGROUP tgf;
CREATE TABLE IF NOT EXISTS tc (k int PRIMARY KEY, v int);
CREATE TABLE IF NOT EXISTS tc2 (k int PRIMARY KEY, v int);
RESET client_min_messages;
-- as in F-01 case F-15-1
DO $$ BEGIN PERFORM set_config('yb_fast_path_for_colocated_copy', 'on', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;

-- known-failure: category=new issue=new family=F (single-shard fast path)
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

SET client_min_messages = warning;
DROP TABLE IF EXISTS t, tc, tc2 CASCADE;
DROP OPERATOR IF EXISTS ## (int, int);
DROP FUNCTION IF EXISTS raiser(int, int) CASCADE;
SET client_min_messages = error;
DROP TABLEGROUP IF EXISTS tgf;
RESET client_min_messages;
