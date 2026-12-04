-- Site-derived YSQL transaction tests, group B: row locks, wait policy, wait queue and FK checks
-- (L-1..L-13). Each case was derived from a code site (the branch it must reach and the rule it
-- checks are in its 'case:' / 'checks:' lines) and was validated on PostgreSQL 17 first; source
-- B-01.sql. The expected output records today's YB behaviour, including known failures and
-- deviations, which are marked with 'YB:' comments.
--
-- Group B single-session cases: L-2-6, L-11-4/5/6/8, L-13-1..5.
-- Run with psql -X -a -v ON_ERROR_STOP=0 on both systems; diff the outputs.
\set VERBOSITY default
SET client_min_messages = warning;
DO $$ BEGIN PERFORM set_config('yb_use_hash_splitting_by_default', 'false', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
DROP TABLE IF EXISTS w, ci, ps, cd, pd, cc, pc, sr, sp, cu2, pu2, ct, pt CASCADE;
CREATE TABLE w (k int PRIMARY KEY, v int);
INSERT INTO w VALUES (1, 0), (2, 0);
CREATE TABLE ps (id smallint PRIMARY KEY);
INSERT INTO ps VALUES (1);
CREATE TABLE ci (id int PRIMARY KEY, pid int REFERENCES ps);
CREATE TABLE pd (id int PRIMARY KEY);
INSERT INTO pd VALUES (1);
CREATE TABLE cd (id int PRIMARY KEY, pid int REFERENCES pd DEFERRABLE INITIALLY DEFERRED);
CREATE TABLE pc (a int, b int, PRIMARY KEY (a, b));
INSERT INTO pc VALUES (1, 1);
CREATE TABLE cc (id int PRIMARY KEY, a int, b int, FOREIGN KEY (a, b) REFERENCES pc MATCH FULL);
CREATE TABLE sr (id int PRIMARY KEY, u int UNIQUE, pu int REFERENCES sr (u));
CREATE TABLE sp (id int PRIMARY KEY, pid int REFERENCES sp (id));
CREATE TABLE pu2 (id int PRIMARY KEY, u int UNIQUE);
INSERT INTO pu2 VALUES (1, 10);
CREATE TABLE cu2 (id int PRIMARY KEY, u int REFERENCES pu2 (u));
CREATE TABLE pt (id int PRIMARY KEY);
INSERT INTO pt VALUES (1);
CREATE TABLE ct (id int PRIMARY KEY, pid int REFERENCES pt);
RESET client_min_messages;

-- case: id=L-2-6 kind=27 other=none own=O1 timing=- level=RC shape=S1
-- checks: LCK-1  expect: same rows as PostgreSQL 17
-- YB: known failure #39173; PostgreSQL 17 gives returns 0 rows (TM_SelfModified skip); YB gives
--   WITH u AS (UPDATE ... k=2) SELECT ... JOIN u FOR UPDATE returns (2;2).
BEGIN ISOLATION LEVEL READ COMMITTED;
WITH u AS (UPDATE w SET v = 1 WHERE k = 1 RETURNING k) SELECT * FROM w WHERE k = 1 FOR UPDATE;
WITH u AS (UPDATE w SET v = 2 WHERE k = 2 RETURNING k) SELECT w.* FROM w JOIN u ON w.k = u.k FOR UPDATE OF w;
SELECT * FROM w ORDER BY k;
COMMIT;

-- case: id=L-11-4 kind=8 other=none own=O0 timing=- level=RC shape=fk-type-mismatch
-- checks: INT-2, ERR-2  expect: 23503, not a cast error
INSERT INTO ci VALUES (1, 40000);
INSERT INTO ci VALUES (2, 1);
SELECT * FROM ci ORDER BY id;

-- case: id=L-11-5 kind=10 other=none own=O1 timing=- level=RC shape=S1
-- checks: INT-4, INT-17  expect: COMMIT succeeds
-- YB: known failure #17657; PostgreSQL 17 gives COMMIT succeeds; YB gives COMMIT fails 23503 for
--   the deleted child.
BEGIN ISOLATION LEVEL READ COMMITTED;
INSERT INTO cd VALUES (1, 99);
DELETE FROM cd WHERE id = 1;
COMMIT;
SELECT * FROM cd ORDER BY id;

-- case: id=L-11-6 kind=10 other=none own=O1 timing=- level=RC shape=S1
-- checks: INT-4, INT-17  expect: COMMIT succeeds; row (2,1)
-- YB: known failure #17657; PostgreSQL 17 gives COMMIT succeeds; row (2;1); YB gives COMMIT fails
--   23503 for the overwritten pid=99.
BEGIN ISOLATION LEVEL READ COMMITTED;
INSERT INTO cd VALUES (2, 99);
UPDATE cd SET pid = 1 WHERE id = 2;
COMMIT;
SELECT * FROM cd ORDER BY id;

-- case: id=L-11-8 kind=7 other=none own=O0 timing=- level=RC shape=composite-fk
-- checks: INT-2  expect: 23503 for (1, NULL) under MATCH FULL; (NULL, NULL) passes
INSERT INTO cc VALUES (1, 1, NULL);
INSERT INTO cc VALUES (2, NULL, NULL);
INSERT INTO cc VALUES (3, 1, 1);
SELECT * FROM cc ORDER BY id;

-- case: id=L-13-1 kind=7 other=none own=O5 timing=- level=RC shape=S1
-- checks: INT-17  expect: no error; COMMIT succeeds
-- YB: known failure BUG-3 / #34311; PostgreSQL 17 gives no error; COMMIT; YB gives SET CONSTRAINTS
--   ALL IMMEDIATE fails 23503 (parent exists).
BEGIN ISOLATION LEVEL READ COMMITTED;
INSERT INTO cd VALUES (3, 1);
SET CONSTRAINTS ALL IMMEDIATE;
COMMIT;
SELECT * FROM cd ORDER BY id;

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

-- case: id=L-13-4 kind=7 other=none own=O1 timing=- level=RC shape=fk-to-unique
-- checks: INT-2  expect: last INSERT fails with 23503
BEGIN ISOLATION LEVEL READ COMMITTED;
INSERT INTO cu2 VALUES (1, 10);
DELETE FROM cu2 WHERE id = 1;
UPDATE pu2 SET u = 11 WHERE id = 1;
INSERT INTO cu2 VALUES (2, 10);
SELECT * FROM cu2 ORDER BY id;
ROLLBACK;

-- case: id=L-13-5 kind=7 other=none own=O1 timing=- level=RC shape=S1
-- checks: INT-2  expect: INSERT after TRUNCATE fails with 23503
BEGIN ISOLATION LEVEL READ COMMITTED;
INSERT INTO ct VALUES (1, 1);
TRUNCATE pt, ct;
INSERT INTO ct VALUES (2, 1);
SELECT * FROM ct ORDER BY id;
ROLLBACK;

SET client_min_messages = warning;
DROP TABLE w, ci, ps, cd, pd, cc, pc, sr, sp, cu2, pu2, ct, pt CASCADE;
