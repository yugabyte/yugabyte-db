-- Site-derived YSQL transaction tests, group D: write buffering and batching (W sites). Each case
-- was derived from a code site (the branch it must reach and the rule it checks are in its 'case:'
-- / 'checks:' lines) and was validated on PostgreSQL 17 first; source D-01.sql. The expected
-- output records today's YB behaviour, including known failures and deviations, which are marked
-- with 'YB:' comments.
--
-- Group D, regress file 1: write-buffer sites W-1 to W-8.
-- Run with psql -X -a -v ON_ERROR_STOP=0 on PG17 and YB; diff after dropping LOCATION lines.
-- not verbose: its LOCATION lines name source lines
\set VERBOSITY default
\set SHOW_CONTEXT never
SET statement_timeout = '60s';
SET client_min_messages = warning;
DROP SCHEMA IF EXISTS d01 CASCADE;
CREATE SCHEMA d01;
SET search_path = d01, public;
SET client_min_messages = notice;
CREATE OR REPLACE FUNCTION ybset(g text, v text) RETURNS void LANGUAGE plpgsql AS
$$BEGIN PERFORM set_config(g, v, false); EXCEPTION WHEN undefined_object THEN NULL; END$$;
-- YB-only: print the storage flush/write counts of a statement (NOTICE ybdist ...); no-op on PG.
CREATE OR REPLACE FUNCTION ybdist(q text) RETURNS void LANGUAGE plpgsql AS
$$DECLARE r text; BEGIN
  FOR r IN EXECUTE 'EXPLAIN (ANALYZE, DIST, COSTS OFF, TIMING OFF) ' || q LOOP
    IF r ~ 'Storage .*(Flush|Write)' THEN RAISE NOTICE 'ybdist %', trim(r); END IF;
  END LOOP;
EXCEPTION WHEN syntax_error THEN NULL; END$$;

-- case: id=W-1-1 kind=11 other=none own=O1 timing=- level=RC shape=S2
-- settings: ysql_session_max_batch_size=2 (S2)
-- checks: INT-6  expect: each AFTER ROW trigger's count of t equals PG17 (6 every time)
DROP TABLE IF EXISTS w11_t, w11_log CASCADE;
CREATE TABLE w11_t (k int PRIMARY KEY, v int);
CREATE TABLE w11_log (k int, cnt int);
CREATE FUNCTION w11_f() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN INSERT INTO w11_log SELECT NEW.k, count(*) FROM w11_t; RETURN NULL; END$$;
CREATE TRIGGER w11_a AFTER INSERT ON w11_t FOR EACH ROW EXECUTE FUNCTION w11_f();
SELECT ybset('ysql_session_max_batch_size', '2');
INSERT INTO w11_t SELECT g, g FROM generate_series(1, 6) g;
SELECT * FROM w11_log ORDER BY k;
SELECT ybset('ysql_session_max_batch_size', '0');

-- case: id=W-1-2 kind=11 other=none own=O4 timing=- level=RC shape=S1
-- checks: ATOM-2  expect: 23505 from the trigger's duplicate insert; no row of t or of the trigger persists
DROP TABLE IF EXISTS w12_t, w12_u CASCADE;
CREATE TABLE w12_t (k int PRIMARY KEY);
CREATE TABLE w12_u (k int PRIMARY KEY);
INSERT INTO w12_u VALUES (102);
CREATE FUNCTION w12_f() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN INSERT INTO w12_u VALUES (NEW.k + 100); RETURN NULL; END$$;
CREATE TRIGGER w12_a AFTER INSERT ON w12_t FOR EACH ROW EXECUTE FUNCTION w12_f();
INSERT INTO w12_t VALUES (1), (2), (3);
SELECT 't' AS tab, k FROM w12_t UNION ALL SELECT 'u', k FROM w12_u ORDER BY 1, 2;

-- case: id=W-1-3 kind=12 other=none own=O3 timing=- level=RC shape=S1
-- checks: TXN-5  expect: same as PG17 for f() and the later statements; no 'Buffering has been already started'; a later SET ysql_session_max_batch_size takes effect
-- YB: known failure new; PostgreSQL 17 gives n/a (YB-only check); SQL results same; YB gives SQL
--   results = PG; but right after f() the next INSERT shows 0 storage flushes with
--   ysql_session_max_batch_size=2 (buffering stuck on; SET has no effect until the next top-level
--   error).
DROP TABLE IF EXISTS w13_t CASCADE;
CREATE TABLE w13_t (k int PRIMARY KEY, v int);
INSERT INTO w13_t VALUES (1, 1);
CREATE FUNCTION w13_f() RETURNS int LANGUAGE plpgsql AS
$$BEGIN
  INSERT INTO w13_t VALUES (2, 2);
  BEGIN
    PERFORM 1 / (v - v) FROM w13_t;   -- inner query fails inside ExecutorRun
  EXCEPTION WHEN division_by_zero THEN RAISE NOTICE 'caught';
  END;
  INSERT INTO w13_t VALUES (3, 3);
  RETURN (SELECT count(*) FROM w13_t WHERE k < 100);
END$$;
-- baseline flush counts in a clean state (YB only). The EXPLAIN output is piped through
-- grep: only the write and flush counts are stable.
-- YB only (PG: syntax error); compare Storage Flush Requests
EXPLAIN (ANALYZE, DIST, COSTS OFF, TIMING OFF) INSERT INTO w13_t SELECT g, g FROM generate_series(100, 105) g \g | grep -E 'Storage (Write|Flush) Requests'
SELECT w13_f();
-- right after f(), before any top-level error: is buffering still stuck on? (YB only)
SELECT ybset('ysql_session_max_batch_size', '2');
-- YB only: expect 3 flushes
EXPLAIN (ANALYZE, DIST, COSTS OFF, TIMING OFF) INSERT INTO w13_t SELECT g, g FROM generate_series(150, 155) g \g | grep -E 'Storage (Write|Flush) Requests'
SELECT ybset('ysql_session_max_batch_size', '0');
SELECT * FROM w13_t WHERE k < 100 ORDER BY k;
INSERT INTO w13_t VALUES (1, 9);          -- duplicate: must fail here, at this statement
INSERT INTO w13_t VALUES (4, 4), (5, 5);
SELECT * FROM w13_t WHERE k < 100 ORDER BY k;
BEGIN;
INSERT INTO w13_t VALUES (6, 6);
INSERT INTO w13_t VALUES (1, 1);          -- duplicate inside a block
SELECT 1;
ROLLBACK;
SELECT * FROM w13_t WHERE k < 100 ORDER BY k;
-- a later SET ysql_session_max_batch_size takes effect: flush counts change (YB only)
SELECT ybset('ysql_session_max_batch_size', '2');
-- YB only (PG: syntax error); compare Storage Flush Requests
EXPLAIN (ANALYZE, DIST, COSTS OFF, TIMING OFF) INSERT INTO w13_t SELECT g, g FROM generate_series(200, 205) g \g | grep -E 'Storage (Write|Flush) Requests'
SELECT ybset('ysql_session_max_batch_size', '0');
-- YB only (PG: syntax error); compare Storage Flush Requests
EXPLAIN (ANALYZE, DIST, COSTS OFF, TIMING OFF) INSERT INTO w13_t SELECT g, g FROM generate_series(300, 305) g \g | grep -E 'Storage (Write|Flush) Requests'

-- case: id=W-1-4 kind=4 other=none own=O1 timing=- level=RC shape=S1
-- settings: context=later
-- checks: TXN-5  expect: EXPLAIN ANALYZE INSERT of a duplicate pair fails with 23505; without the duplicate the next statement sees both rows
DROP TABLE IF EXISTS w14_t, w14_o CASCADE;
CREATE TABLE w14_t (k int PRIMARY KEY);
CREATE TABLE w14_o (k int);
BEGIN;
INSERT INTO w14_o VALUES (0);
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) INSERT INTO w14_t VALUES (1), (1);
ROLLBACK;
BEGIN;
INSERT INTO w14_o VALUES (0);
EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF, SUMMARY OFF) INSERT INTO w14_t VALUES (1), (2);
SELECT * FROM w14_t ORDER BY k;
COMMIT;
SELECT * FROM w14_t ORDER BY k;

-- case: id=W-2-3 kind=4 other=none own=O4 timing=- level=RC shape=S1
-- settings: context=autocommit
-- checks: ATOM-1  expect: 23505; none of the block's earlier inserts persist
DROP TABLE IF EXISTS w23_t CASCADE;
CREATE TABLE w23_t (k int PRIMARY KEY);
DO $$BEGIN
  INSERT INTO w23_t VALUES (1);
  INSERT INTO w23_t VALUES (2);
  INSERT INTO w23_t VALUES (1);
END$$;
SELECT * FROM w23_t ORDER BY k;

-- case: id=W-4-1 kind=12 other=none own=O3 timing=- level=RC shape=S1
-- checks: TXN-7  expect: only the write made before the block persists
DROP TABLE IF EXISTS w41_t CASCADE;
CREATE TABLE w41_t (k int PRIMARY KEY);
DO $$BEGIN
  INSERT INTO w41_t VALUES (1);
  BEGIN
    INSERT INTO w41_t VALUES (2);
    INSERT INTO w41_t VALUES (3);
    RAISE EXCEPTION 'boom';
  EXCEPTION WHEN others THEN RAISE NOTICE 'caught';
  END;
END$$;
SELECT * FROM w41_t ORDER BY k;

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

-- case: id=W-5-2 kind=24 other=none own=O1 timing=- level=RC shape=S2
-- settings: ysql_session_max_batch_size=2, yb_explicit_row_locking_batch_size=2 (S2)
-- checks: TXN-5  expect: final rows and RETURNING values equal PG17
DROP TABLE IF EXISTS w52_t CASCADE;
CREATE TABLE w52_t (k int PRIMARY KEY, v int);
INSERT INTO w52_t SELECT g, 0 FROM generate_series(1, 6) g;
SELECT ybset('ysql_session_max_batch_size', '2');
SELECT ybset('yb_explicit_row_locking_batch_size', '2');
DO $$DECLARE r record; nv int; tot int;
BEGIN
  FOR r IN SELECT * FROM w52_t ORDER BY k FOR UPDATE LOOP
    UPDATE w52_t SET v = (SELECT sum(v) FROM w52_t) + r.k WHERE k = r.k RETURNING v INTO nv;
    RAISE NOTICE 'k=% v=%', r.k, nv;
  END LOOP;
END$$;
SELECT * FROM w52_t ORDER BY k;
SELECT ybset('ysql_session_max_batch_size', '0');
SELECT ybset('yb_explicit_row_locking_batch_size', '1024');

-- case: id=W-5-3 kind=4 other=none own=O1 timing=- level=RC shape=S1
-- settings: context=multi-stmt
-- checks: ATOM-1  expect: 'INSERT k=1; INSERT k=1' fails with 23505 on the second; neither row persists
DROP TABLE IF EXISTS w53_t CASCADE;
CREATE TABLE w53_t (k int PRIMARY KEY);
INSERT INTO w53_t VALUES (1) \; INSERT INTO w53_t VALUES (1);
SELECT * FROM w53_t ORDER BY k;

-- case: id=W-6-1 kind=12 other=none own=O3 timing=- level=RC shape=S1
-- checks: TXN-6  expect: duplicate INSERT just before the BEGIN ... EXCEPTION block is not caught by it; f fails with 23505
DROP TABLE IF EXISTS w61_t CASCADE;
CREATE TABLE w61_t (k int PRIMARY KEY);
INSERT INTO w61_t VALUES (1);
CREATE FUNCTION w61_f() RETURNS text LANGUAGE plpgsql AS
$$BEGIN
  INSERT INTO w61_t VALUES (1);
  BEGIN
    INSERT INTO w61_t VALUES (5);
  EXCEPTION WHEN unique_violation THEN RAISE NOTICE 'caught in block'; RETURN 'caught';
  END;
  RETURN 'done';
END$$;
SELECT w61_f();
SELECT * FROM w61_t ORDER BY k;

-- case: id=W-6-2 kind=12 other=none own=O3 timing=- level=RC shape=S1
-- checks: TXN-6  expect: duplicate INSERT as the block's last statement is caught by that block; block's writes gone
DROP TABLE IF EXISTS w62_t CASCADE;
CREATE TABLE w62_t (k int PRIMARY KEY);
INSERT INTO w62_t VALUES (1);
CREATE FUNCTION w62_f() RETURNS text LANGUAGE plpgsql AS
$$BEGIN
  INSERT INTO w62_t VALUES (2);
  BEGIN
    INSERT INTO w62_t VALUES (5);
    INSERT INTO w62_t VALUES (1);
  EXCEPTION WHEN unique_violation THEN RAISE NOTICE 'caught in block';
  END;
  RETURN 'done';
END$$;
SELECT w62_f();
SELECT * FROM w62_t ORDER BY k;

-- case: id=W-7-1 kind=11 other=none own=O4 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: INT-13  expect: SQL function duplicate INSERT then SELECT nextval: 23505; next nextval in a new transaction returns 1
DROP TABLE IF EXISTS w71_t CASCADE;
DROP SEQUENCE IF EXISTS w71_s;
CREATE TABLE w71_t (k int PRIMARY KEY);
CREATE SEQUENCE w71_s;
INSERT INTO w71_t VALUES (1);
CREATE FUNCTION w71_f() RETURNS bigint LANGUAGE sql AS
$$INSERT INTO w71_t VALUES (1); SELECT nextval('w71_s');$$;
SELECT w71_f();
SELECT nextval('w71_s');

-- case: id=W-7-2 kind=11 other=none own=O1 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: TXN-5  expect: SELECT count(*) includes the row the function just inserted
DROP TABLE IF EXISTS w72_t CASCADE;
CREATE TABLE w72_t (k int PRIMARY KEY);
INSERT INTO w72_t VALUES (1);
CREATE FUNCTION w72_f() RETURNS bigint LANGUAGE sql AS
$$INSERT INTO w72_t VALUES (9); SELECT count(*) FROM w72_t;$$;
SELECT w72_f();

-- case: id=W-8-1 kind=11 other=none own=O4 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: INT-6  expect: duplicate INSERT then RAISE NOTICE: 23505 and no NOTICE
DROP TABLE IF EXISTS w81_t CASCADE;
CREATE TABLE w81_t (k int PRIMARY KEY);
INSERT INTO w81_t VALUES (1);
DO $$BEGIN INSERT INTO w81_t VALUES (1); RAISE NOTICE 'after insert'; END$$;

-- case: id=W-8-2 kind=11 other=none own=O4 timing=- level=RC shape=S1
-- settings: batching=speculative-pl (yb_speculatively_execute_pl_statements=on, yb_whitelist_extra_statements_for_pl_speculative_execution=on)
-- checks: RC-6  expect: PG17 23505 and the sequence is not advanced (next nextval returns 1); YB advancing it = deviation of the speculative setting
DROP TABLE IF EXISTS w82_t CASCADE;
DROP SEQUENCE IF EXISTS w82_s;
CREATE TABLE w82_t (k int PRIMARY KEY);
CREATE SEQUENCE w82_s;
INSERT INTO w82_t VALUES (1);
SELECT ybset('yb_speculatively_execute_pl_statements', 'on');
SELECT ybset('yb_whitelist_extra_statements_for_pl_speculative_execution', 'on');
DO $$BEGIN INSERT INTO w82_t VALUES (1); PERFORM nextval('w82_s'); RAISE NOTICE 'after perform'; END$$;
SELECT nextval('w82_s');

-- case: id=W-8-3 kind=11 other=none own=O3 timing=- level=RC shape=S1
-- settings: batching=speculative-pl
-- checks: TXN-6  expect: inside BEGIN ... EXCEPTION: duplicate INSERT then RAISE NOTICE: handler runs, no 'after' NOTICE, block writes gone
DROP TABLE IF EXISTS w83_t CASCADE;
CREATE TABLE w83_t (k int PRIMARY KEY);
INSERT INTO w83_t VALUES (1);
DO $$BEGIN
  BEGIN
    INSERT INTO w83_t VALUES (5);
    INSERT INTO w83_t VALUES (1);
    RAISE NOTICE 'after insert';
  EXCEPTION WHEN unique_violation THEN RAISE NOTICE 'caught';
  END;
END$$;
SELECT * FROM w83_t ORDER BY k;
SELECT ybset('yb_speculatively_execute_pl_statements', 'off');
SELECT ybset('yb_whitelist_extra_statements_for_pl_speculative_execution', 'off');
