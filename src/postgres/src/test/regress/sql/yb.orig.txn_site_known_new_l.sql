-- Known failures: site-derived YSQL transaction cases that YB gets wrong today, not reported on
-- GitHub yet (new); family L (locks). The expected output is PostgreSQL 17's correct answer, so
-- this test fails on YB until the issues below are fixed. When a case passes, move it back to its
-- source file (yb.orig.txn_site_<source>) and drop its known-failure line.
--
-- Cases (source, issue):
--   L-19-1 (C-01, new), L-19-3 (C-01, new).
\set VERBOSITY default
SET client_min_messages = notice;
DROP TABLE IF EXISTS t, tpart CASCADE;
-- t as C-01 leaves it before case L-19-1
CREATE TABLE t (k int PRIMARY KEY, v int);
INSERT INTO t VALUES (1, 5), (3, 1), (100, 10);

-- known-failure: category=new issue=new family=L (locks)
-- case: id=L-19-1 kind=4 other=P1 own=O0 timing=T1 level=RC shape=S1
-- settings: yb_enable_upsert_mode=true (YB only)
-- checks: INT-1  expect: 23505 (PostgreSQL 17)
-- YB: known failure new; PostgreSQL 17 gives 23505; YB gives INSERT 0 1; row overwritten (v=999).
DO $$ BEGIN PERFORM set_config('yb_enable_upsert_mode', 'true', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
INSERT INTO t VALUES (3, 999);
SELECT * FROM t ORDER BY k;

-- known-failure: category=new issue=new family=L (locks)
-- case: id=L-19-3 kind=4 other=P1 own=O0 timing=T1 level=RC shape=partitioned
-- settings: yb_enable_upsert_mode=true (YB only)
-- checks: INT-1  expect: 23505 on every leaf (PostgreSQL 17)
-- YB: known failure new; PostgreSQL 17 gives 23505 on both leaves; YB gives leaf without index:
--   row overwritten; leaf with index: WARNING then 23505.
CREATE TABLE tpart (k int, part int, v int, PRIMARY KEY (k, part)) PARTITION BY LIST (part);
CREATE TABLE tpart1 PARTITION OF tpart FOR VALUES IN (1);
CREATE TABLE tpart2 PARTITION OF tpart FOR VALUES IN (2);
CREATE INDEX tpart2_v ON tpart2 (v);
INSERT INTO tpart VALUES (1, 1, 1), (1, 2, 1);
INSERT INTO tpart VALUES (1, 1, 2);
INSERT INTO tpart VALUES (1, 2, 2);
SELECT tableoid::regclass, * FROM tpart ORDER BY part;
RESET ALL;
SET client_min_messages = notice;

DROP TABLE IF EXISTS t, tpart CASCADE;
