-- Known failures: site-derived YSQL transaction cases that YB gets wrong today, reported on
-- GitHub; family L (locks). The expected output is PostgreSQL 17's correct answer, so this test
-- fails on YB until the issues below are fixed. When a case passes, move it back to its source
-- file (yb.orig.txn_site_<source>) and drop its known-failure line.
--
-- Cases (source, issue):
--   L-2-6 (B-01, #39173), L-11-5 (B-01, #17657), L-11-6 (B-01, #17657), L-13-1 (B-01, #34311),
--   L-13-2 (B-01, #39365), L-13-3 (B-01, #39365), L-16-1 (C-01, #34970), L-16-2 (C-01, #34970).
\set VERBOSITY default
-- B-01 cases
SET client_min_messages = warning;
DO $$ BEGIN PERFORM set_config('yb_use_hash_splitting_by_default', 'false', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
DROP TABLE IF EXISTS w, cd, pd, sr, sp CASCADE;
CREATE TABLE w (k int PRIMARY KEY, v int);
INSERT INTO w VALUES (1, 0), (2, 0);
CREATE TABLE pd (id int PRIMARY KEY);
INSERT INTO pd VALUES (1);
CREATE TABLE cd (id int PRIMARY KEY, pid int REFERENCES pd DEFERRABLE INITIALLY DEFERRED);
CREATE TABLE sr (id int PRIMARY KEY, u int UNIQUE, pu int REFERENCES sr (u));
CREATE TABLE sp (id int PRIMARY KEY, pid int REFERENCES sp (id));
RESET client_min_messages;

-- known-failure: category=gh issue=#39173 family=L (locks)
-- case: id=L-2-6 kind=27 other=none own=O1 timing=- level=RC shape=S1
-- checks: LCK-1  expect: same rows as PostgreSQL 17
-- YB: known failure #39173; PostgreSQL 17 gives returns 0 rows (TM_SelfModified skip); YB gives
--   WITH u AS (UPDATE ... k=2) SELECT ... JOIN u FOR UPDATE returns (2;2).
BEGIN ISOLATION LEVEL READ COMMITTED;
WITH u AS (UPDATE w SET v = 1 WHERE k = 1 RETURNING k) SELECT * FROM w WHERE k = 1 FOR UPDATE;
WITH u AS (UPDATE w SET v = 2 WHERE k = 2 RETURNING k) SELECT w.* FROM w JOIN u ON w.k = u.k FOR UPDATE OF w;
SELECT * FROM w ORDER BY k;
COMMIT;

-- known-failure: category=gh issue=#17657 family=L (locks)
-- case: id=L-11-5 kind=10 other=none own=O1 timing=- level=RC shape=S1
-- checks: INT-4, INT-17  expect: COMMIT succeeds
-- YB: known failure #17657; PostgreSQL 17 gives COMMIT succeeds; YB gives COMMIT fails 23503 for
--   the deleted child.
BEGIN ISOLATION LEVEL READ COMMITTED;
INSERT INTO cd VALUES (1, 99);
DELETE FROM cd WHERE id = 1;
COMMIT;
SELECT * FROM cd ORDER BY id;

-- known-failure: category=gh issue=#17657 family=L (locks)
-- case: id=L-11-6 kind=10 other=none own=O1 timing=- level=RC shape=S1
-- checks: INT-4, INT-17  expect: COMMIT succeeds; row (2,1)
-- YB: known failure #17657; PostgreSQL 17 gives COMMIT succeeds; row (2;1); YB gives COMMIT fails
--   23503 for the overwritten pid=99.
BEGIN ISOLATION LEVEL READ COMMITTED;
INSERT INTO cd VALUES (2, 99);
UPDATE cd SET pid = 1 WHERE id = 2;
COMMIT;
SELECT * FROM cd ORDER BY id;

-- known-failure: category=gh issue=#34311 family=L (locks)
-- case: id=L-13-1 kind=7 other=none own=O5 timing=- level=RC shape=S1
-- checks: INT-17  expect: no error; COMMIT succeeds
-- YB: known failure BUG-3 / #34311; PostgreSQL 17 gives no error; COMMIT; YB gives SET CONSTRAINTS
--   ALL IMMEDIATE fails 23503 (parent exists).
BEGIN ISOLATION LEVEL READ COMMITTED;
INSERT INTO cd VALUES (3, 1);
SET CONSTRAINTS ALL IMMEDIATE;
COMMIT;
SELECT * FROM cd ORDER BY id;

-- known-failure: category=gh issue=#39365 family=L (locks)
-- case: id=L-13-2 kind=7 other=none own=O1 timing=- level=RC shape=S2
-- settings: ysql_session_max_batch_size=2
-- checks: INT-2, INT-14  expect: INSERT of 6 self-referencing rows (FK to UNIQUE u) succeeds
-- YB: known failure #39365; PostgreSQL 17 gives INSERT 0 6; YB gives 6-row self-referencing INSERT
--   (FK to UNIQUE) fails 23503 with session batch 2; passes at default batch.
DO $$ BEGIN PERFORM set_config('ysql_session_max_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
INSERT INTO sr VALUES (1, 10, 40), (2, 20, 50), (3, 30, 60), (4, 40, NULL), (5, 50, NULL), (6, 60, NULL);
SELECT count(*) FROM sr;
-- same at the default batch size (control)
DELETE FROM sr;
DO $$ BEGIN PERFORM set_config('ysql_session_max_batch_size', '0', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
INSERT INTO sr VALUES (1, 10, 40), (2, 20, 50), (3, 30, 60), (4, 40, NULL), (5, 50, NULL), (6, 60, NULL);
SELECT count(*) FROM sr;

-- known-failure: category=gh issue=#39365 family=L (locks)
-- case: id=L-13-3 kind=7 other=none own=O1 timing=- level=RC shape=S2
-- settings: batching=tiny (ysql_session_max_batch_size=2, yb_fk_references_cache_limit=0)
-- checks: INT-2  expect: INSERT of 6 self-referencing rows (FK to PK) succeeds
-- YB: known failure #39365; PostgreSQL 17 gives INSERT 0 6; YB gives 6-row self-referencing INSERT
--   (FK to PK) fails 23503 with batch 2 and cache limit 0.
DO $$ BEGIN PERFORM set_config('ysql_session_max_batch_size', '2', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
DO $$ BEGIN PERFORM set_config('yb_fk_references_cache_limit', '0', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
INSERT INTO sp VALUES (1, 4), (2, 5), (3, 6), (4, NULL), (5, NULL), (6, NULL);
SELECT count(*) FROM sp;
DO $$ BEGIN PERFORM set_config('ysql_session_max_batch_size', '0', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
DO $$ BEGIN PERFORM set_config('yb_fk_references_cache_limit', '65535', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;

SET client_min_messages = warning;
DROP TABLE w, cd, pd, sr, sp CASCADE;

-- C-01 cases
DROP TABLE IF EXISTS child, parent CASCADE;
DROP FUNCTION IF EXISTS trg_catch(), f_catch(int);
SET client_min_messages = notice;
DO $$ BEGIN
  IF version() LIKE '%-YB-%' THEN
    EXECUTE 'CREATE TABLE parent (k int, v int, PRIMARY KEY (k ASC))';
    EXECUTE 'CREATE TABLE child (k int, p int REFERENCES parent(k), PRIMARY KEY (k ASC))';
  ELSE
    EXECUTE 'CREATE TABLE parent (k int PRIMARY KEY, v int)';
    EXECUTE 'CREATE TABLE child (k int PRIMARY KEY, p int REFERENCES parent(k))';
  END IF;
END $$;
INSERT INTO parent SELECT g, g * 10 FROM generate_series(1, 8) g;

-- known-failure: category=gh issue=#34970 family=L (locks)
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

-- known-failure: category=gh issue=#34970 family=L (locks)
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

DROP TABLE IF EXISTS child, parent CASCADE;
DROP FUNCTION IF EXISTS trg_catch(), f_catch(int);
