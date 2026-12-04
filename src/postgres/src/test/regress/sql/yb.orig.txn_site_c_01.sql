-- Site-derived YSQL transaction tests, group C: FK cache, ON CONFLICT, partitions, table/advisory
-- locks and pg_locks (L-14..L-27). Each case was derived from a code site (the branch it must
-- reach and the rule it checks are in its 'case:' / 'checks:' lines) and was validated on
-- PostgreSQL 17 first; source C-01.sql. The expected output records today's YB behaviour,
-- including known failures and deviations, which are marked with 'YB:' comments.
--
-- Group C, regress file 01: single-session cases for L-14-4 (detail), L-15,
-- L-16, L-18 (dup keys), L-19 (upsert mode), L-20 (partition moves) and L-25
-- (rules on internal statements). Run with psql -X -a -v ON_ERROR_STOP=0.
\set VERBOSITY default
SET client_min_messages = notice;
DROP TABLE IF EXISTS child, child_d, parent, t, tsec, tpart, tp, r, log, c2, c1, p0, tr, tr2 CASCADE;
DROP FUNCTION IF EXISTS trg_catch(), f_catch(int), tr_fn();
DO $$ BEGIN
  IF version() LIKE '%-YB-%' THEN
    EXECUTE 'CREATE TABLE parent (k int, v int, PRIMARY KEY (k ASC))';
    EXECUTE 'CREATE TABLE child (k int, p int REFERENCES parent(k), PRIMARY KEY (k ASC))';
  ELSE
    EXECUTE 'CREATE TABLE parent (k int PRIMARY KEY, v int)';
    EXECUTE 'CREATE TABLE child (k int PRIMARY KEY, p int REFERENCES parent(k))';
  END IF;
END $$;
CREATE TABLE child_d (k int PRIMARY KEY, p int REFERENCES parent(k) DEFERRABLE INITIALLY DEFERRED);
INSERT INTO parent SELECT g, g * 10 FROM generate_series(1, 8) g;

-- case: id=L-14-4 kind=7 other=P4 own=O0 timing=T1 level=RC shape=S2
-- settings: ysql_session_max_batch_size=2
-- checks: INT-2; ERR-2  expect: 23503; DETAIL names the same key as PostgreSQL 17
DELETE FROM parent WHERE k IN (4, 6);
DO $$ BEGIN PERFORM set_config('ysql_session_max_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
BEGIN;
INSERT INTO child SELECT g, g FROM generate_series(1, 8) g;
ROLLBACK;
RESET ALL;
SET client_min_messages = notice;
INSERT INTO parent VALUES (4, 40), (6, 60);

-- case: id=L-15-3 kind=7 other=none own=O2 timing=- level=RC shape=S1
-- checks: INT-2; TXN-6  expect: 23503
BEGIN;
SAVEPOINT s;
INSERT INTO parent VALUES (9, 90);
ROLLBACK TO SAVEPOINT s;
INSERT INTO child VALUES (9, 9);
ROLLBACK;

-- case: id=L-15-4 kind=7 other=none own=O1 timing=- level=RC shape=S1
-- checks: INT-2  expect: 23503
BEGIN;
INSERT INTO parent VALUES (9, 90);
DELETE FROM parent WHERE k = 9;
INSERT INTO child VALUES (9, 9);
ROLLBACK;

-- case: id=L-15-5 kind=7 other=none own=O1 timing=- level=RC shape=S1
-- settings: batching=tiny (yb_fk_references_cache_limit=0, ysql_session_max_batch_size=2)
-- checks: INT-2; TXN-5  expect: child insert succeeds
DO $$ BEGIN PERFORM set_config('yb_fk_references_cache_limit', '0', false); PERFORM set_config('ysql_session_max_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
BEGIN;
INSERT INTO parent VALUES (9, 90);
INSERT INTO child VALUES (9, 9);
SELECT * FROM child WHERE k = 9;
ROLLBACK;
RESET ALL;
SET client_min_messages = notice;

-- case: id=L-16-1 kind=12 other=none own=O3 timing=- level=RC shape=S1
-- checks: TXN-7; INT-2  expect: all 3 rows inserted, no 23503
-- YB: known failure #34970; PostgreSQL 17 gives 3 rows inserted; 6 in block variant; YB gives
--   23503 Key (p)=(1) (autocommit) and (p)=(4) (in block); 0 rows.
CREATE FUNCTION trg_catch() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  BEGIN
    IF NEW.p = 2 THEN PERFORM 1 / 0; END IF;
  EXCEPTION WHEN division_by_zero THEN NULL;
  END;
  RETURN NEW;
END $$;
CREATE TRIGGER child_bi BEFORE INSERT ON child FOR EACH ROW EXECUTE FUNCTION trg_catch();
INSERT INTO child VALUES (11, 1), (12, 2), (13, 3);
SELECT * FROM child WHERE k BETWEEN 11 AND 13 ORDER BY k;
-- same inside a transaction block
BEGIN;
INSERT INTO child VALUES (14, 4), (15, 2), (16, 5);
COMMIT;
SELECT * FROM child WHERE k BETWEEN 11 AND 16 ORDER BY k;
DROP TRIGGER child_bi ON child;
DELETE FROM child;

-- case: id=L-16-2 kind=12 other=none own=O3 timing=- level=RC shape=S1
-- checks: TXN-7; INT-2  expect: succeeds; 3 rows
-- YB: known failure #34970; PostgreSQL 17 gives 3 rows inserted; YB gives 23503 Key (p)=(1).
CREATE FUNCTION f_catch(g int) RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  BEGIN
    IF g = 2 THEN PERFORM 1 / 0; END IF;
  EXCEPTION WHEN division_by_zero THEN NULL;
  END;
  RETURN g;
END $$;
INSERT INTO child SELECT g, f_catch(g) FROM generate_series(1, 3) g;
SELECT * FROM child ORDER BY k;
DELETE FROM child;

-- case: id=L-16-4 kind=10 other=none own=O2 timing=- level=RC shape=S1
-- checks: INT-17; TXN-6  expect: COMMIT succeeds; only row (2,1) kept
BEGIN;
SAVEPOINT s;
INSERT INTO child_d VALUES (1, 99);
ROLLBACK TO SAVEPOINT s;
INSERT INTO child_d VALUES (2, 1);
COMMIT;
SELECT * FROM child_d ORDER BY k;
DELETE FROM child_d;

-- ON CONFLICT single-session cases
CREATE TABLE t (k int PRIMARY KEY, v int);
INSERT INTO t VALUES (1, 10);

-- case: id=L-18-7 kind=5 other=none own=O1 timing=- level=RC shape=dup-keys-in-statement
-- checks: INT-5  expect: 21000
INSERT INTO t VALUES (2, 1), (2, 2) ON CONFLICT (k) DO UPDATE SET v = excluded.v;
SELECT * FROM t ORDER BY k;

-- case: id=L-18-8 kind=5 other=none own=O1 timing=- level=RC shape=dup-keys-in-statement
-- checks: INT-5  expect: second row skipped; 1 row inserted
INSERT INTO t VALUES (3, 1), (3, 2) ON CONFLICT (k) DO NOTHING RETURNING *;
SELECT * FROM t ORDER BY k;

-- case: id=L-18-9 kind=5 other=none own=O1 timing=- level=RC shape=dup-keys-in-statement
-- checks: INT-5  expect: same as PostgreSQL 17 (the later row with the old key is inserted)
INSERT INTO t VALUES (1, 0), (1, 5) ON CONFLICT (k) DO UPDATE SET k = 100 RETURNING *;
SELECT * FROM t ORDER BY k;
-- variant: the later row proposes the new key
INSERT INTO t VALUES (3, 0), (300, 5) ON CONFLICT (k) DO UPDATE SET k = 300 RETURNING *;
SELECT * FROM t ORDER BY k;

-- case: id=L-19-1 kind=4 other=P1 own=O0 timing=T1 level=RC shape=S1
-- settings: yb_enable_upsert_mode=true (YB only)
-- checks: INT-1  expect: 23505 (PostgreSQL 17)
-- YB: known failure new; PostgreSQL 17 gives 23505; YB gives INSERT 0 1; row overwritten (v=999).
DO $$ BEGIN PERFORM set_config('yb_enable_upsert_mode', 'true', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
INSERT INTO t VALUES (3, 999);
SELECT * FROM t ORDER BY k;

-- case: id=L-19-2 kind=4 other=P1 own=O0 timing=T1 level=RC shape=non-unique-index
-- settings: yb_enable_upsert_mode=true (YB only)
-- checks: INT-1  expect: warning; then 23505
CREATE TABLE tsec (k int PRIMARY KEY, v int);
CREATE INDEX tsec_v ON tsec (v);
INSERT INTO tsec VALUES (1, 1);
INSERT INTO tsec VALUES (1, 2);
SELECT * FROM tsec ORDER BY k;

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

-- case: id=L-20-5 kind=13 other=none own=O1 timing=- level=RC shape=join-twice
-- checks: INT-8; INT-10  expect: the row moves once; total row count unchanged
CREATE TABLE tp (k int, part int, v int, PRIMARY KEY (k, part)) PARTITION BY LIST (part);
CREATE TABLE tp1 PARTITION OF tp FOR VALUES IN (1);
CREATE TABLE tp2 PARTITION OF tp FOR VALUES IN (2);
INSERT INTO tp VALUES (1, 1, 10), (2, 1, 20);
UPDATE tp SET part = 2, v = tp.v + 1 FROM (VALUES (1), (1)) AS x(k) WHERE tp.k = x.k;
SELECT tableoid::regclass, * FROM tp ORDER BY k;

-- case: id=L-20-7 kind=13 other=none own=O0 timing=- level=RC shape=partitioned
-- checks: INT-8  expect: same as PostgreSQL 17
CREATE TABLE r (k int, part int, v int) PARTITION BY LIST (part);
CREATE TABLE r1 PARTITION OF r (PRIMARY KEY (k)) FOR VALUES IN (1);
CREATE TABLE r2 PARTITION OF r (PRIMARY KEY (k)) FOR VALUES IN (2);
INSERT INTO r VALUES (1, 1, 10), (2, 1, 20);
UPDATE r SET part = 2 WHERE k = 1;
SELECT tableoid::regclass, * FROM r ORDER BY k;
-- update through the leaf, by its PK: the row cannot leave the leaf
UPDATE r1 SET part = 2 WHERE k = 2;
SELECT tableoid::regclass, * FROM r ORDER BY k;

-- L-25: rules on tables written by FK actions and trigger queries
CREATE TABLE log (id serial PRIMARY KEY, src text, k int);
CREATE TABLE p0 (k int PRIMARY KEY);
CREATE TABLE c1 (k int PRIMARY KEY, p int REFERENCES p0(k) ON DELETE CASCADE);
CREATE TABLE c2 (k int PRIMARY KEY, p int REFERENCES c1(k) ON DELETE CASCADE);
CREATE RULE c1_del AS ON DELETE TO c1 DO ALSO INSERT INTO log (src, k) VALUES ('c1', old.k);
CREATE RULE c2_del AS ON DELETE TO c2 DO ALSO INSERT INTO log (src, k) VALUES ('c2', old.k);
INSERT INTO p0 SELECT g FROM generate_series(1, 6) g;
INSERT INTO c1 SELECT g, (g + 1) / 2 FROM generate_series(1, 12) g;
INSERT INTO c2 SELECT g, g FROM generate_series(1, 12) g;

-- case: id=L-25-1 kind=9 other=none own=O0 timing=- level=RC shape=S1
-- checks: INT-15; INT-3  expect: log row count equals PostgreSQL 17's
DELETE FROM p0 WHERE k = 1;
SELECT src, count(*) FROM log GROUP BY src ORDER BY src;
TRUNCATE log;

-- case: id=L-25-2 kind=9 other=none own=O0 timing=- level=RC shape=S2
-- settings: ysql_session_max_batch_size=2
-- checks: INT-15; INT-14  expect: log row count equals PostgreSQL 17's
DO $$ BEGIN PERFORM set_config('ysql_session_max_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
DELETE FROM p0 WHERE k IN (2, 3, 4);
SELECT src, count(*) FROM log GROUP BY src ORDER BY src;
RESET ALL;
SET client_min_messages = notice;
TRUNCATE log;

-- case: id=L-25-3 kind=9 other=none own=O0 timing=- level=RC shape=S3
-- checks: INT-15; INT-3  expect: log row count equals PostgreSQL 17's (c2 rows logged at level 2)
DELETE FROM p0 WHERE k = 5;
SELECT src, count(*) FROM log GROUP BY src ORDER BY src;
SELECT (SELECT count(*) FROM c1) AS c1_rows, (SELECT count(*) FROM c2) AS c2_rows;
TRUNCATE log;

-- case: id=L-25-4 kind=11 other=none own=O0 timing=- level=RC shape=S1
-- checks: INT-15; INT-6  expect: log row count equals PostgreSQL 17's
CREATE TABLE tr (k int PRIMARY KEY);
CREATE TABLE tr2 (k int PRIMARY KEY);
CREATE RULE tr2_ins AS ON INSERT TO tr2 DO ALSO INSERT INTO log (src, k) VALUES ('tr2', new.k);
CREATE FUNCTION tr_fn() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  INSERT INTO tr2 VALUES (NEW.k);
  RETURN NEW;
END $$;
CREATE TRIGGER tr_ai AFTER INSERT ON tr FOR EACH ROW EXECUTE FUNCTION tr_fn();
INSERT INTO tr SELECT g FROM generate_series(1, 5) g;
SELECT src, count(*) FROM log GROUP BY src ORDER BY src;
TRUNCATE log;

-- case: id=L-25-5 kind=9 other=none own=O0 timing=- level=RC shape=S1
-- checks: INT-15; INT-3  expect: final rows equal PostgreSQL 17's
DROP RULE c1_del ON c1;
CREATE RULE c1_nodel AS ON DELETE TO c1 DO INSTEAD NOTHING;
DELETE FROM p0 WHERE k = 6;
SELECT * FROM p0 ORDER BY k;
SELECT * FROM c1 ORDER BY k;
SELECT src, count(*) FROM log GROUP BY src ORDER BY src;

DROP TABLE IF EXISTS child, child_d, parent, t, tsec, tpart, tp, r, log, c2, c1, p0, tr, tr2 CASCADE;
DROP FUNCTION IF EXISTS trg_catch(), f_catch(int), tr_fn();
