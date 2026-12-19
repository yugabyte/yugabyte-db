-- Known failures: site-derived YSQL transaction cases that YB gets wrong today, not reported on
-- GitHub yet (new); family T (read time). The expected output is PostgreSQL 17's correct answer,
-- so this test fails on YB until the issues below are fixed. When a case passes, move it back to
-- its source file (yb.orig.txn_site_<source>) and drop its known-failure line.
--
-- Cases (source, issue):
--   T-11-4 (A-01, new).
SET client_min_messages = warning;
DROP TABLE IF EXISTS r1 CASCADE;
-- r1 as A-01 leaves it after case T-11-1 (the CTE inserted row 10)
CREATE TABLE r1 (k int PRIMARY KEY, v int);
INSERT INTO r1 VALUES (1, 10), (2, 20), (3, 30), (10, 100);

-- known-failure: category=new issue=new family=T (read time)
-- case: id=T-11-4 kind=24 other=none own=O1 timing=- level=RC shape=S1
-- settings: context=later
-- checks: TXN-5, TXN-7  expect: FETCH ALL returns pre-update values 10, 20, 30, 100
-- YB: known failure new; PostgreSQL 17 gives pre-update values; YB gives FETCH ALL shows
--   post-update values.
BEGIN;
DECLARE c1 CURSOR FOR SELECT k, v FROM r1 ORDER BY k;
UPDATE r1 SET v = v + 1;
FETCH ALL c1;
COMMIT;

DROP TABLE IF EXISTS r1 CASCADE;
