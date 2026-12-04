-- Site-derived YSQL transaction tests, group D: write buffering and batching (W sites). Each case
-- was derived from a code site (the branch it must reach and the rule it checks are in its 'case:'
-- / 'checks:' lines) and was validated on PostgreSQL 17 first; source D-03.sql. The expected
-- output records today's YB behaviour, including known failures and deviations, which are marked
-- with 'YB:' comments.
--
-- Group D, regress file 3: W-22 (ON CONFLICT batching), W-23-7, W-25, W-26 (AFTER triggers).
-- not verbose: its LOCATION lines name source lines
\set VERBOSITY default
\set SHOW_CONTEXT never
SET statement_timeout = '300s';
SET client_min_messages = warning;
DROP SCHEMA IF EXISTS d03 CASCADE;
CREATE SCHEMA d03;
SET search_path = d03, public;
SET client_min_messages = notice;
CREATE OR REPLACE FUNCTION ybset(g text, v text) RETURNS void LANGUAGE plpgsql AS
$$BEGIN PERFORM set_config(g, v, false); EXCEPTION WHEN undefined_object THEN NULL; END$$;

-- case: id=W-22-6 kind=5 other=none own=O1 timing=- level=RC shape=S2
-- settings: yb_insert_on_conflict_read_batch_size=2 (S2)
-- checks: INT-5  expect: same key twice across a batch boundary, DO UPDATE: 21000
DROP TABLE IF EXISTS w226_t CASCADE;
CREATE TABLE w226_t (k int PRIMARY KEY, v int);
INSERT INTO w226_t VALUES (1, 0);
SELECT ybset('yb_insert_on_conflict_read_batch_size', '2');
INSERT INTO w226_t VALUES (1, 1), (2, 2), (3, 3), (1, 4) ON CONFLICT (k) DO UPDATE SET v = excluded.v;
INSERT INTO w226_t VALUES (5, 1), (6, 2), (7, 3), (5, 4) ON CONFLICT (k) DO UPDATE SET v = excluded.v;
SELECT * FROM w226_t ORDER BY k;

-- case: id=W-22-7 kind=5 other=none own=O1 timing=- level=RC shape=S2
-- settings: yb_insert_on_conflict_read_batch_size=2 (S2)
-- checks: INT-5  expect: same key twice across a batch boundary, DO NOTHING: second skipped; counts as PG17
DROP TABLE IF EXISTS w227_t CASCADE;
CREATE TABLE w227_t (k int PRIMARY KEY, v int);
INSERT INTO w227_t VALUES (1, 0);
INSERT INTO w227_t VALUES (5, 1), (6, 2), (7, 3), (5, 4) ON CONFLICT DO NOTHING RETURNING *;
INSERT INTO w227_t VALUES (1, 1), (2, 2), (3, 3), (2, 4) ON CONFLICT (k) DO NOTHING RETURNING *;
SELECT * FROM w227_t ORDER BY k;

-- case: id=W-22-8 kind=5 other=none own=O0 timing=- level=RC shape=S2
-- settings: yb_insert_on_conflict_read_batch_size=2 (batching is off because of the BEFORE trigger)
-- checks: INT-5  expect: trigger log, final rows and RETURNING equal PG17
DROP TABLE IF EXISTS w228_t CASCADE;
CREATE TABLE w228_t (k int PRIMARY KEY, v int);
INSERT INTO w228_t VALUES (2, 0), (4, 0);
CREATE FUNCTION w228_f() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN RAISE NOTICE '% % k=% v=%', TG_WHEN, TG_OP, NEW.k, NEW.v; NEW.v := NEW.v + 1000; RETURN NEW; END$$;
CREATE TRIGGER w228_b BEFORE INSERT OR UPDATE ON w228_t FOR EACH ROW EXECUTE FUNCTION w228_f();
INSERT INTO w228_t VALUES (1, 1), (2, 2), (3, 3), (4, 4), (5, 5), (6, 6)
  ON CONFLICT (k) DO UPDATE SET v = w228_t.v + excluded.v RETURNING *;
SELECT * FROM w228_t ORDER BY k;

-- case: id=W-22-9 kind=5 other=none own=O0 timing=- level=RC shape=partitioned
-- settings: yb_insert_on_conflict_read_batch_size=2
-- checks: INT-5  expect: rows routed to a batching and a non-batching leaf: final rows, RETURNING and AFTER trigger order equal PG17
DROP TABLE IF EXISTS w229_t CASCADE;
CREATE TABLE w229_t (k int PRIMARY KEY, v int) PARTITION BY RANGE (k);
CREATE TABLE w229_lo PARTITION OF w229_t FOR VALUES FROM (0) TO (100);
CREATE TABLE w229_hi PARTITION OF w229_t FOR VALUES FROM (100) TO (200);
INSERT INTO w229_t VALUES (1, 0), (101, 0);
CREATE FUNCTION w229_b() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN RAISE NOTICE 'before % k=%', TG_OP, NEW.k; RETURN NEW; END$$;
CREATE TRIGGER w229_b BEFORE INSERT OR UPDATE ON w229_hi FOR EACH ROW EXECUTE FUNCTION w229_b();
CREATE FUNCTION w229_a() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN RAISE NOTICE 'after % k=% v=%', TG_OP, NEW.k, NEW.v; RETURN NULL; END$$;
CREATE TRIGGER w229_a AFTER INSERT OR UPDATE ON w229_t FOR EACH ROW EXECUTE FUNCTION w229_a();
INSERT INTO w229_t VALUES (1, 1), (2, 2), (101, 3), (3, 4), (102, 5), (4, 6), (5, 7)
  ON CONFLICT (k) DO UPDATE SET v = w229_t.v + excluded.v + 100 RETURNING *;
SELECT * FROM w229_t ORDER BY k;

-- case: id=W-22-11 kind=5 other=none own=O1 timing=- level=RC shape=partial-index
-- settings: yb_insert_on_conflict_read_batch_size=2
-- checks: INT-5  expect: rows inside and outside the predicate: inserted or skipped as in PG17
DROP TABLE IF EXISTS w2211_t CASCADE;
CREATE TABLE w2211_t (k int PRIMARY KEY, v int);
CREATE UNIQUE INDEX w2211_v ON w2211_t (v) WHERE v > 10;
INSERT INTO w2211_t VALUES (1, 5), (2, 15);
INSERT INTO w2211_t VALUES (3, 5), (4, 15), (5, 20), (6, 5), (7, 20), (8, 30)
  ON CONFLICT (v) WHERE v > 10 DO NOTHING RETURNING *;
SELECT * FROM w2211_t ORDER BY k;

-- case: id=W-22-12 kind=5 other=none own=O1 timing=- level=RC shape=secondary-unique
-- settings: yb_insert_on_conflict_read_batch_size=2
-- checks: INT-5  expect: two rows with NULL in the unique column, DO UPDATE: both inserted
DROP TABLE IF EXISTS w2212_t CASCADE;
CREATE TABLE w2212_t (k int PRIMARY KEY, u int UNIQUE, v int);
INSERT INTO w2212_t VALUES (0, NULL, 0), (9, 9, 0);
INSERT INTO w2212_t VALUES (1, NULL, 1), (2, NULL, 2), (3, 9, 3), (4, NULL, 4)
  ON CONFLICT (u) DO UPDATE SET v = w2212_t.v + 100 RETURNING *;
SELECT * FROM w2212_t ORDER BY k;
SELECT ybset('yb_insert_on_conflict_read_batch_size', '1024');

-- case: id=W-23-7 kind=7 other=none own=O1 timing=- level=RC shape=S2
-- checks: INT-14  expect: insert 70,000 parents and then a child for each in one transaction: no 23503
DROP TABLE IF EXISTS w237_c, w237_p CASCADE;
CREATE TABLE w237_p (k int PRIMARY KEY);
CREATE TABLE w237_c (k int PRIMARY KEY, p int REFERENCES w237_p);
BEGIN;
INSERT INTO w237_p SELECT generate_series(1, 70000);
INSERT INTO w237_c SELECT g, g FROM generate_series(1, 70000) g;
COMMIT;
SELECT count(*) FROM w237_c;

-- case: id=W-25-1 kind=28 other=none own=O4 timing=- level=RC shape=S1
-- checks: INT-11  expect: nextval in a rolled-back transaction leaves a gap; the next call continues after it (3)
DROP SEQUENCE IF EXISTS w251_s;
CREATE SEQUENCE w251_s;
BEGIN;
SELECT nextval('w251_s');
SELECT nextval('w251_s');
ROLLBACK;
SELECT nextval('w251_s');

-- case: id=W-25-6 kind=28 other=none own=O0 timing=- level=RC shape=S1
-- checks: INT-11  expect: MAXVALUE 5: calls 1-5 succeed, call 6 fails with 2200H
DROP SEQUENCE IF EXISTS w256_s;
CREATE SEQUENCE w256_s MAXVALUE 5;
SELECT nextval('w256_s') FROM generate_series(1, 5);
SELECT nextval('w256_s');
-- with CACHE 3 and CYCLE
DROP SEQUENCE IF EXISTS w256_c;
CREATE SEQUENCE w256_c MAXVALUE 5 CACHE 3 CYCLE;
SELECT nextval('w256_c') FROM generate_series(1, 7);

-- case: id=W-26-2 kind=11 other=none own=O0 timing=- level=RC shape=S2
-- settings: ysql_session_max_batch_size=2 (S2)
-- checks: INT-16b  expect: log of 4 AFTER triggers over 6 rows equals PG17's order
DROP TABLE IF EXISTS w262_t CASCADE;
CREATE TABLE w262_t (k int PRIMARY KEY, v int);
CREATE FUNCTION w262_f() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN RAISE NOTICE '% % k=% v=%', TG_NAME, TG_OP, NEW.k, NEW.v; RETURN NULL; END$$;
CREATE TRIGGER a1 AFTER INSERT OR UPDATE ON w262_t FOR EACH ROW EXECUTE FUNCTION w262_f();
CREATE TRIGGER a2 AFTER INSERT OR UPDATE ON w262_t FOR EACH ROW EXECUTE FUNCTION w262_f();
CREATE TRIGGER a3 AFTER INSERT OR UPDATE ON w262_t FOR EACH ROW EXECUTE FUNCTION w262_f();
CREATE TRIGGER a4 AFTER INSERT OR UPDATE ON w262_t FOR EACH ROW EXECUTE FUNCTION w262_f();
SELECT ybset('ysql_session_max_batch_size', '2');
INSERT INTO w262_t SELECT g, g FROM generate_series(1, 6) g;
UPDATE w262_t SET v = v * 10 WHERE k IN (2, 5);
SELECT ybset('ysql_session_max_batch_size', '0');

-- case: id=W-26-3 kind=11 other=none own=O0 timing=- level=RC shape=S3
-- checks: INT-16b  expect: firing order at both levels equals PG17
DROP TABLE IF EXISTS w263_t1, w263_t2 CASCADE;
CREATE TABLE w263_t1 (k int PRIMARY KEY);
CREATE TABLE w263_t2 (k int PRIMARY KEY);
CREATE FUNCTION w263_log() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN RAISE NOTICE 'depth=% % on % k=%', pg_trigger_depth(), TG_NAME, TG_TABLE_NAME, NEW.k; RETURN NULL; END$$;
CREATE FUNCTION w263_ins() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN
  RAISE NOTICE 'depth=% % on % k=%', pg_trigger_depth(), TG_NAME, TG_TABLE_NAME, NEW.k;
  INSERT INTO w263_t2 VALUES (NEW.k * 10), (NEW.k * 10 + 1);
  RETURN NULL;
END$$;
CREATE TRIGGER t1_a AFTER INSERT ON w263_t1 FOR EACH ROW EXECUTE FUNCTION w263_ins();
CREATE TRIGGER t1_b AFTER INSERT ON w263_t1 FOR EACH ROW EXECUTE FUNCTION w263_log();
CREATE TRIGGER t2_a AFTER INSERT ON w263_t2 FOR EACH ROW EXECUTE FUNCTION w263_log();
CREATE TRIGGER t2_b AFTER INSERT ON w263_t2 FOR EACH ROW EXECUTE FUNCTION w263_log();
INSERT INTO w263_t1 VALUES (1), (2), (3);
SELECT count(*) FROM w263_t2;

-- case: id=W-26-4 kind=10 other=none own=O0 timing=- level=RC shape=S2
-- settings: ysql_session_max_batch_size=2 (S2). YB has no CREATE CONSTRAINT TRIGGER, so the deferred
--   AFTER ROW trigger is the RI trigger of a DEFERRABLE INITIALLY DEFERRED foreign key.
-- checks: INT-16a  expect: immediate trigger and deferred FK trigger each see the right NEW row for every row:
--   valid rows commit; the one bad row (k=4 after the UPDATE) fails at COMMIT with 23503 on key (p)=(999)
DROP TABLE IF EXISTS w264_t, w264_p CASCADE;
CREATE TABLE w264_p (k int PRIMARY KEY);
INSERT INTO w264_p SELECT generate_series(1, 200);
CREATE TABLE w264_t (k int PRIMARY KEY, p int, v int,
  CONSTRAINT def FOREIGN KEY (p) REFERENCES w264_p DEFERRABLE INITIALLY DEFERRED);
CREATE FUNCTION w264_f() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN RAISE NOTICE '% % k=% p=% v=%', TG_NAME, TG_OP, NEW.k, NEW.p, NEW.v; RETURN NULL; END$$;
CREATE TRIGGER imm AFTER INSERT OR UPDATE ON w264_t FOR EACH ROW EXECUTE FUNCTION w264_f();
SELECT ybset('ysql_session_max_batch_size', '2');
BEGIN;
INSERT INTO w264_t SELECT g, g, g FROM generate_series(1, 6) g;
UPDATE w264_t SET p = p + 100 WHERE k IN (2, 6);
SELECT 'before commit';
COMMIT;
SELECT * FROM w264_t ORDER BY k;
BEGIN;
UPDATE w264_t SET p = 999 WHERE k = 4;
UPDATE w264_t SET p = 3 WHERE k = 5;
SELECT 'before commit';
COMMIT;
SELECT * FROM w264_t ORDER BY k;
SELECT ybset('ysql_session_max_batch_size', '0');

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

-- case: id=W-26-7 kind=11 other=none own=O3 timing=- level=RC shape=S1
-- checks: INT-16b  expect: outer AFTER triggers fire once; triggers of the rolled-back inner statement do not fire
DROP TABLE IF EXISTS w267_t, w267_u, w267_log, w267_pp CASCADE;
CREATE TABLE w267_t (k int PRIMARY KEY);
CREATE TABLE w267_pp (k int PRIMARY KEY);
-- the deferred event is the RI trigger of a deferred FK (YB has no CREATE CONSTRAINT TRIGGER):
-- the inner insert uses a missing parent, so a surviving event would fail COMMIT with 23503
CREATE TABLE w267_u (k int PRIMARY KEY, p int REFERENCES w267_pp DEFERRABLE INITIALLY DEFERRED);
CREATE TABLE w267_log (msg text);
CREATE FUNCTION w267_outer() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN
  RAISE NOTICE 'outer % k=%', TG_NAME, NEW.k;
  BEGIN
    INSERT INTO w267_u VALUES (NEW.k * 10, 999);
    RAISE EXCEPTION 'undo inner';
  EXCEPTION WHEN raise_exception THEN RAISE NOTICE 'caught for k=%', NEW.k;
  END;
  RETURN NULL;
END$$;
CREATE FUNCTION w267_inner() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN
  RAISE NOTICE 'inner % k=%', TG_NAME, NEW.k;
  INSERT INTO w267_log VALUES (TG_NAME || ' ' || NEW.k);
  RETURN NULL;
END$$;
CREATE TRIGGER o1 AFTER INSERT ON w267_t FOR EACH ROW EXECUTE FUNCTION w267_outer();
CREATE TRIGGER i1 AFTER INSERT ON w267_u FOR EACH ROW EXECUTE FUNCTION w267_inner();
INSERT INTO w267_t VALUES (1), (2);
BEGIN;
INSERT INTO w267_t VALUES (3), (4);
COMMIT;
SELECT * FROM w267_log ORDER BY 1;
SELECT count(*) AS u_rows FROM w267_u;

-- case: id=W-26-6 kind=11 other=none own=O0 timing=- level=RC shape=S1
-- settings: fresh connection (relcache built from the YB tuple cache)
-- checks: INT-16a  expect: triggers created out of name order fire in name order after reconnect
DROP TABLE IF EXISTS w266_t CASCADE;
CREATE TABLE w266_t (k int PRIMARY KEY);
CREATE FUNCTION w266_f() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN RAISE NOTICE '% % k=%', TG_WHEN, TG_NAME, NEW.k; RETURN CASE WHEN TG_WHEN = 'BEFORE' THEN NEW ELSE NULL END; END$$;
CREATE TRIGGER z_t AFTER INSERT ON w266_t FOR EACH ROW EXECUTE FUNCTION w266_f();
CREATE TRIGGER a_t AFTER INSERT ON w266_t FOR EACH ROW EXECUTE FUNCTION w266_f();
CREATE TRIGGER m_t AFTER INSERT ON w266_t FOR EACH ROW EXECUTE FUNCTION w266_f();
CREATE TRIGGER zb_t BEFORE INSERT ON w266_t FOR EACH ROW EXECUTE FUNCTION w266_f();
CREATE TRIGGER ab_t BEFORE INSERT ON w266_t FOR EACH ROW EXECUTE FUNCTION w266_f();
INSERT INTO w266_t VALUES (1);
\c
-- not verbose: its LOCATION lines name source lines
\set VERBOSITY default
\set SHOW_CONTEXT never
SET search_path = d03, public;
INSERT INTO w266_t VALUES (2);
