-- Known failures: site-derived YSQL transaction cases that YB gets wrong today, reported on
-- GitHub; family W (write buffering). The expected output is PostgreSQL 17's correct answer, so
-- this test fails on YB until the issues below are fixed. When a case passes, move it back to its
-- source file (yb.orig.txn_site_<source>) and drop its known-failure line.
--
-- Cases (source, issue):
--   W-4-2 (D-01, #34969), W-4-4 (D-01, #34970), W-9-4 (D-02, #35085, owner to decide),
--   W-26-5 (D-03, #34311).
-- not verbose: its LOCATION lines name source lines
\set VERBOSITY default
\set SHOW_CONTEXT never
SET statement_timeout = '300s';
SET client_min_messages = warning;
DROP SCHEMA IF EXISTS known_gh_w CASCADE;
CREATE SCHEMA known_gh_w;
SET search_path = known_gh_w, public;
SET client_min_messages = notice;
CREATE OR REPLACE FUNCTION ybset(g text, v text) RETURNS void LANGUAGE plpgsql AS
$$BEGIN PERFORM set_config(g, v, false); EXCEPTION WHEN undefined_object THEN NULL; END$$;

-- known-failure: category=gh issue=#34969 family=W (write buffering)
-- case: id=W-4-2 kind=5 other=none own=O3 timing=- level=RC shape=S1
-- checks: INT-5  expect: upsert of 4 keys (2 existing) with a CHECK function that catches an error: existing keys updated, new inserted, no 23505
-- YB: known failure #34969; PostgreSQL 17 gives INSERT 0 4; keys updated/inserted; YB gives 23505
--   on the upsert; nothing inserted or updated (also with DO NOTHING).
DROP TABLE IF EXISTS w42_t CASCADE;
DROP FUNCTION IF EXISTS w42_chk(int);
CREATE FUNCTION w42_chk(int) RETURNS bool LANGUAGE plpgsql AS
$$BEGIN
  BEGIN PERFORM 1 / 0; EXCEPTION WHEN division_by_zero THEN NULL; END;
  RETURN true;
END$$;
CREATE TABLE w42_t (k int PRIMARY KEY, v int CHECK (w42_chk(v)));
INSERT INTO w42_t VALUES (1, 0), (3, 0);
INSERT INTO w42_t VALUES (1, 10), (2, 20), (3, 30), (4, 40)
  ON CONFLICT (k) DO UPDATE SET v = w42_t.v + excluded.v + 100;
SELECT * FROM w42_t ORDER BY k;
-- same with DO NOTHING
INSERT INTO w42_t VALUES (1, 1), (5, 50), (3, 3), (6, 60) ON CONFLICT (k) DO NOTHING;
SELECT * FROM w42_t ORDER BY k;

-- known-failure: category=gh issue=#34970 family=W (write buffering)
-- case: id=W-4-4 kind=7 other=none own=O3 timing=- level=RC shape=S1
-- checks: INT-2  expect: child insert of 3 rows with a CHECK function that catches an error: succeeds, no 23503
-- YB: known failure #34970; PostgreSQL 17 gives INSERT 0 3 twice; YB gives 23503 on child insert
--   of valid rows (even the first 3-row insert).
DROP TABLE IF EXISTS w44_c, w44_p CASCADE;
DROP FUNCTION IF EXISTS w44_chk(int);
CREATE FUNCTION w44_chk(int) RETURNS bool LANGUAGE plpgsql AS
$$BEGIN
  BEGIN PERFORM 1 / 0; EXCEPTION WHEN division_by_zero THEN NULL; END;
  RETURN true;
END$$;
CREATE TABLE w44_p (k int PRIMARY KEY);
CREATE TABLE w44_c (k int PRIMARY KEY, p int REFERENCES w44_p, CHECK (w44_chk(k)));
INSERT INTO w44_p VALUES (1), (2), (3);
INSERT INTO w44_c VALUES (1, 1), (2, 2), (3, 3);
INSERT INTO w44_c VALUES (4, 1), (5, 1), (6, 2);
SELECT * FROM w44_c ORDER BY k;

-- D-02 runs COPY with yb_default_copy_from_rows_per_transaction=2 (set before case W-9-1)
SELECT ybset('yb_default_copy_from_rows_per_transaction', '2');

-- known-failure: category=gh issue=#35085 family=W (write buffering) owner-to-decide
-- case: id=W-9-4 kind=20 other=none own=O4 timing=- level=RC shape=S2
-- settings: context=in-function (autocommit DO block)
-- checks: ATOM-1  expect: PG17 leaves no rows; if YB keeps committed batches, ATOM-1 and DEV-9 conflict (owner to decide)
-- YB: known failure #35085; PostgreSQL 17 gives no rows in all three variants; YB gives COPY rows
--   kept after the DO block raises: 6 rows (rows_per_txn 2), 4 more after a bad row, and 6 with the
--   default 20000.
DROP TABLE IF EXISTS w94_t CASCADE;
CREATE TABLE w94_t (k int PRIMARY KEY);
DO $$BEGIN
  EXECUTE 'COPY w94_t FROM PROGRAM ''seq 1 6''';
  RAISE EXCEPTION 'after copy';
END$$;
SELECT count(*) AS rows_after_raise FROM w94_t;
-- variant: the COPY itself fails in batch 3 inside the DO block
DO $$BEGIN
  EXECUTE 'COPY w94_t FROM PROGRAM ''printf "11\n12\n13\n14\nx\n16\n"''';
END$$;
SELECT count(*) AS rows_after_bad_row FROM w94_t;
-- variant: default rows per transaction (20000), the 6-row COPY is one batch; the block raises after it
SELECT ybset('yb_default_copy_from_rows_per_transaction', '20000');
DO $$BEGIN
  EXECUTE 'COPY w94_t FROM PROGRAM ''seq 21 26''';
  RAISE EXCEPTION 'after copy';
END$$;
SELECT count(*) AS rows_after_raise_default FROM w94_t WHERE k > 20;
SELECT ybset('yb_default_copy_from_rows_per_transaction', '2');

SELECT ybset('yb_default_copy_from_rows_per_transaction', '20000');

-- known-failure: category=gh issue=#34311 family=W (write buffering)
-- case: id=W-26-5 kind=10 other=none own=O5 timing=- level=RC shape=S2
-- settings: ysql_session_max_batch_size=2 (S2). Deferred triggers are the RI triggers of two
--   DEFERRABLE INITIALLY DEFERRED foreign keys c1 (p1) and c2 (p2).
-- checks: INT-17  expect: SET CONSTRAINTS c2 IMMEDIATE checks c2 on every row with its own row, then COMMIT checks c1:
--   run 1 all valid: commits; run 2 bad p2 on k=3: 23503 at SET CONSTRAINTS on (p2)=(999);
--   run 3 bad p1 on k=5: SET CONSTRAINTS passes, 23503 at COMMIT on (p1)=(888)
-- YB: known failure BUG-3; PostgreSQL 17 gives run 1 commits; run 2 23503 at SET CONSTRAINTS
--   (p2)=(999); run 3 23503 at COMMIT (p1)=(888); YB gives SET CONSTRAINTS c2 IMMEDIATE: false 23503
--   with Key (p2)=(0) on valid rows; all 3 runs rolled back.
DROP TABLE IF EXISTS w265_t, w265_p1, w265_p2 CASCADE;
CREATE TABLE w265_p1 (k int PRIMARY KEY);
CREATE TABLE w265_p2 (k int PRIMARY KEY);
INSERT INTO w265_p1 SELECT generate_series(1, 10);
INSERT INTO w265_p2 SELECT generate_series(101, 110);
CREATE TABLE w265_t (k int PRIMARY KEY, p1 int, p2 int,
  CONSTRAINT c1 FOREIGN KEY (p1) REFERENCES w265_p1 DEFERRABLE INITIALLY DEFERRED,
  CONSTRAINT c2 FOREIGN KEY (p2) REFERENCES w265_p2 DEFERRABLE INITIALLY DEFERRED);
SELECT ybset('ysql_session_max_batch_size', '2');
BEGIN;
INSERT INTO w265_t SELECT g, g, g + 100 FROM generate_series(1, 6) g;
UPDATE w265_t SET p1 = 7, p2 = 107 WHERE k IN (2, 5);
SET CONSTRAINTS c2 IMMEDIATE;
SELECT 'before commit';
COMMIT;
SELECT * FROM w265_t ORDER BY k;
BEGIN;
INSERT INTO w265_t SELECT g, g - 10, g + 90 FROM generate_series(11, 16) g;
UPDATE w265_t SET p2 = 999 WHERE k = 13;
SET CONSTRAINTS c2 IMMEDIATE;
SELECT 'before commit';
COMMIT;
BEGIN;
INSERT INTO w265_t SELECT g, g - 20, g + 80 FROM generate_series(21, 26) g;
UPDATE w265_t SET p1 = 888 WHERE k = 25;
SET CONSTRAINTS c2 IMMEDIATE;
SELECT 'before commit';
COMMIT;
SELECT count(*) FROM w265_t;
SELECT ybset('ysql_session_max_batch_size', '0');

SET client_min_messages = warning;
DROP SCHEMA known_gh_w CASCADE;
