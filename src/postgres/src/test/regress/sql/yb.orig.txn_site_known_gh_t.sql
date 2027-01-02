-- Known failures: site-derived YSQL transaction cases that YB gets wrong today, reported on
-- GitHub; family T (read time). The expected output is PostgreSQL 17's correct answer, so this
-- test fails on YB until the issues below are fixed. When a case passes, move it back to its
-- source file (yb.orig.txn_site_<source>) and drop its known-failure line.
--
-- Cases (source, issue):
--   T-11-1 (A-01, #35981), T-11-3 (A-01, #33802), T-11-6 (A-01, #36147).
SET client_min_messages = warning;
DROP TABLE IF EXISTS r1, r2, r4 CASCADE;
DROP FUNCTION IF EXISTS cnt(), ybset(text, text);
CREATE OR REPLACE FUNCTION ybset(g text, v text) RETURNS void LANGUAGE plpgsql AS
$$BEGIN PERFORM set_config(g, v, false); EXCEPTION WHEN undefined_object THEN NULL; END$$;

-- known-failure: category=gh issue=#35981 family=T (read time)
-- case: id=T-11-1 kind=27 other=none own=O1 timing=- level=RC shape=S1
-- checks: INT-10, TXN-5  expect: the scan of r1 does not show the CTE-inserted row: 3 rows
-- YB: known failure #35981; PostgreSQL 17 gives 3 rows; YB gives scan shows the CTE-inserted row
--   (4 rows).
CREATE TABLE r1 (k int PRIMARY KEY, v int);
INSERT INTO r1 VALUES (1, 10), (2, 20), (3, 30);
WITH a AS (INSERT INTO r1 VALUES (10, 100) RETURNING *) SELECT a.k AS ak, r1.k FROM a, r1 ORDER BY r1.k;

-- setup for T-11-3 (as in A-01 case T-11-2): r2 doubled to 40 rows with
-- yb_fetch_row_limit=2 and ysql_session_max_batch_size=2
CREATE TABLE r2 (k int PRIMARY KEY, v int);
INSERT INTO r2 SELECT g, g FROM generate_series(1, 20) g;
SELECT ybset('yb_fetch_row_limit', '2'), ybset('ysql_session_max_batch_size', '2');
INSERT INTO r2 SELECT k + 1000, v FROM r2;

-- known-failure: category=gh issue=#33802 family=T (read time)
-- case: id=T-11-3 kind=4 other=none own=O1 timing=- level=SER shape=S2
-- settings: yb_fetch_row_limit=2, ysql_session_max_batch_size=2
-- checks: TXN-5  expect: row count doubles exactly: 40 -> 80
-- YB: known failure #33802; PostgreSQL 17 gives 40; YB gives SERIALIZABLE INSERT ... SELECT FROM
--   same table inserts 64 rows, not 40.
BEGIN ISOLATION LEVEL SERIALIZABLE;
INSERT INTO r2 SELECT k + 10000, v FROM r2;
-- the number of extra rows on YB varies from run to run (104 and 106 rows seen)
SELECT count(*) = 80 AS doubled_exactly, count(*) > 80 AS extra_rows FROM r2;
COMMIT;

-- known-failure: category=gh issue=#36147 family=T (read time)
-- case: id=T-11-6 kind=4 other=none own=O1 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: TXN-5, INT-6  expect: every row gets the starting count 0
-- YB: known failure #36147; PostgreSQL 17 gives 0 for every row; YB gives STABLE cnt() returns
--   0,1,2,3,4.
CREATE TABLE r4 (k int PRIMARY KEY, c bigint);
CREATE FUNCTION cnt() RETURNS bigint LANGUAGE plpgsql STABLE AS $$ BEGIN RETURN (SELECT count(*) FROM r4); END $$;
INSERT INTO r4 SELECT g, cnt() FROM generate_series(1, 5) g;
SELECT k, c FROM r4 ORDER BY k;

SELECT ybset('yb_fetch_row_limit', '1024'), ybset('ysql_session_max_batch_size', '0');
DROP TABLE IF EXISTS r1, r2, r4 CASCADE;
DROP FUNCTION IF EXISTS cnt(), ybset(text, text);
