-- Site-derived YSQL transaction tests, group D: write buffering and batching (W sites). Each case
-- was derived from a code site (the branch it must reach and the rule it checks are in its 'case:'
-- / 'checks:' lines) and was validated on PostgreSQL 17 first; source D-02.sql. The expected
-- output records today's YB behaviour, including known failures and deviations, which are marked
-- with 'YB:' comments.
--
-- Group D, regress file 2: write-buffer sites W-9 to W-21.
-- Run with psql -X -a -v ON_ERROR_STOP=0 on PG17 and YB; diff after normalising.
-- not verbose: its LOCATION lines name source lines
\set VERBOSITY default
\set SHOW_CONTEXT never
SET statement_timeout = '120s';
SET client_min_messages = warning;
DROP SCHEMA IF EXISTS d02 CASCADE;
CREATE SCHEMA d02;
SET search_path = d02, public;
SET client_min_messages = notice;
CREATE OR REPLACE FUNCTION ybset(g text, v text) RETURNS void LANGUAGE plpgsql AS
$$BEGIN PERFORM set_config(g, v, false); EXCEPTION WHEN undefined_object THEN NULL; END$$;
-- YB-only: create a table in tablegroup d02_tg (colocated) when YB; plain table on PG.
-- YB: tablegroup (must be top level; PG: syntax error, ignored)
\set VERBOSITY terse
CREATE TABLEGROUP d02_tg;
-- not verbose: its LOCATION lines name source lines
\set VERBOSITY default
CREATE OR REPLACE FUNCTION mk_coloc(ddl text) RETURNS text LANGUAGE plpgsql AS
$$BEGIN
  EXECUTE ddl || ' TABLEGROUP d02_tg';
  RETURN 'colocated';
EXCEPTION WHEN syntax_error OR undefined_object THEN
  EXECUTE ddl;
  RETURN 'plain';
END$$;

-- case: id=W-9-1 kind=20 other=none own=O4 timing=- level=RC shape=S2
-- settings: context=autocommit; yb_default_copy_from_rows_per_transaction=2 (S2)
-- checks: INT-12  expect: bad row in batch 3: batches 1 and 2 (rows 1-4) stay committed (DEV-9); PG17 keeps none
-- YB: deviation INT-12: PostgreSQL 17 gives no rows; YB gives rows 1-4 kept after bad row 5
--   (DEV-9).
DROP TABLE IF EXISTS w91_t CASCADE;
CREATE TABLE w91_t (k int PRIMARY KEY, v int);
SELECT ybset('yb_default_copy_from_rows_per_transaction', '2');
COPY w91_t FROM STDIN;
1	1
2	2
3	3
4	4
5	x
6	6
\.
SELECT * FROM w91_t ORDER BY k;

-- case: id=W-9-2 kind=20 other=none own=O4 timing=- level=RC shape=S2
-- settings: context=later
-- checks: INT-12  expect: WARNING about ROWS_PER_TRANSACTION (YB); after the error no row from the COPY persists
DROP TABLE IF EXISTS w92_t, w92_o CASCADE;
CREATE TABLE w92_t (k int PRIMARY KEY, v int);
CREATE TABLE w92_o (k int);
BEGIN;
INSERT INTO w92_o VALUES (1);
COPY w92_t FROM STDIN;
1	1
2	2
3	3
4	4
5	x
6	6
\.
COMMIT;
SELECT (SELECT count(*) FROM w92_t) AS t_rows, (SELECT count(*) FROM w92_o) AS o_rows;

-- case: id=W-9-3 kind=20 other=none own=O4 timing=- level=RC shape=S2
-- settings: context=autocommit
-- checks: INT-12  expect: WARNING (YB); the whole COPY is one transaction; after the error no row persists
DROP TABLE IF EXISTS w93_t, w93_log CASCADE;
CREATE TABLE w93_t (k int PRIMARY KEY, v int);
CREATE TABLE w93_log (k int);
CREATE FUNCTION w93_f() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN INSERT INTO w93_log VALUES (NEW.k); RETURN NULL; END$$;
CREATE TRIGGER w93_a AFTER INSERT ON w93_t FOR EACH ROW EXECUTE FUNCTION w93_f();
COPY w93_t FROM STDIN;
1	1
2	2
3	3
4	4
5	x
6	6
\.
SELECT (SELECT count(*) FROM w93_t) AS t_rows, (SELECT count(*) FROM w93_log) AS log_rows;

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

-- case: id=W-9-6 kind=20 other=none own=O4 timing=- level=RC shape=S2
-- settings: context=autocommit
-- checks: INT-12  expect: orphan child row in batch 2: batch 1 committed (DEV-9), 23503, no row of batch 2 persists; PG17 keeps none
-- YB: deviation DEV-9: PostgreSQL 17 gives 23503, no rows; YB gives rows 1,2 (batch 1) kept,
--   23503.
DROP TABLE IF EXISTS w96_c, w96_p CASCADE;
CREATE TABLE w96_p (k int PRIMARY KEY);
CREATE TABLE w96_c (k int PRIMARY KEY, p int REFERENCES w96_p);
INSERT INTO w96_p VALUES (1), (2);
COPY w96_c FROM STDIN;
1	1
2	2
3	1
4	999
5	1
6	2
\.
SELECT * FROM w96_c ORDER BY k;
SELECT ybset('yb_default_copy_from_rows_per_transaction', '20000');

-- case: id=W-10-1 kind=18 other=none own=O1 timing=- level=RC shape=S2
-- settings: context=in-function; parallel plan forced (debug_parallel_query / force_parallel_mode)
-- checks: TXN-5  expect: count after inserting 10 rows in the same function includes them (10)
DROP TABLE IF EXISTS w101_t CASCADE;
SELECT mk_coloc('CREATE TABLE w101_t (k int PRIMARY KEY, v int)') AS w101_placement \gset
SELECT ybset('parallel_setup_cost', '0');
SELECT ybset('parallel_tuple_cost', '0');
SELECT ybset('min_parallel_table_scan_size', '0');
SELECT ybset('max_parallel_workers_per_gather', '2');
SELECT ybset('yb_enable_base_scans_cost_model', 'true');
SELECT ybset('yb_parallel_range_rows', '1');
SELECT ybset('debug_parallel_query', 'on');
SELECT ybset('force_parallel_mode', 'on');
SELECT ybset('ysql_session_max_batch_size', '2');
CREATE FUNCTION w101_f() RETURNS bigint LANGUAGE plpgsql AS
$$DECLARE n bigint; BEGIN
  INSERT INTO w101_t SELECT g, g FROM generate_series(1, 10) g;
  SELECT count(*) INTO n FROM w101_t;
  RETURN n;
END$$;
SELECT w101_f();
-- plan shape (text differs between PG and YB; only whether a Gather appears matters)
EXPLAIN (COSTS OFF) SELECT count(*) FROM w101_t;
SELECT ybset('debug_parallel_query', 'off');
SELECT ybset('force_parallel_mode', 'off');
SELECT ybset('ysql_session_max_batch_size', '0');
RESET max_parallel_workers_per_gather;
RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
SELECT ybset('yb_enable_base_scans_cost_model', 'false');
SELECT ybset('yb_parallel_range_rows', '0');

-- case: id=W-13-3 kind=4 other=none own=O4 timing=- level=RC shape=S1
-- settings: context=in-function (procedure)
-- checks: TXN-4  expect: procedure: duplicate INSERT then COMMIT: 23505, nothing from that transaction persists
DROP TABLE IF EXISTS w133_t CASCADE;
CREATE TABLE w133_t (k int PRIMARY KEY);
INSERT INTO w133_t VALUES (1);
CREATE PROCEDURE w133_p() LANGUAGE plpgsql AS
$$BEGIN
  INSERT INTO w133_t VALUES (10);
  COMMIT;
  INSERT INTO w133_t VALUES (5);
  INSERT INTO w133_t VALUES (1);
  COMMIT;
  INSERT INTO w133_t VALUES (20);
END$$;
CALL w133_p();
SELECT * FROM w133_t ORDER BY k;

-- case: id=W-14-1 kind=11 other=none own=O1 timing=- level=RC shape=S2
-- settings: ysql_session_max_batch_size=2 (S2)
-- checks: INT-6  expect: each BEFORE ROW trigger's count(*) of the target matches PG17 (0..5)
DROP TABLE IF EXISTS w141_t, w141_log CASCADE;
CREATE TABLE w141_t (k int PRIMARY KEY, v int);
CREATE TABLE w141_log (k int, cnt int);
CREATE FUNCTION w141_f() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN INSERT INTO w141_log SELECT NEW.k, count(*) FROM w141_t; RETURN NEW; END$$;
CREATE TRIGGER w141_b BEFORE INSERT ON w141_t FOR EACH ROW EXECUTE FUNCTION w141_f();
SELECT ybset('ysql_session_max_batch_size', '2');
INSERT INTO w141_t SELECT g, g FROM generate_series(1, 6) g;
SELECT * FROM w141_log ORDER BY k;
SELECT ybset('ysql_session_max_batch_size', '0');

-- case: id=W-14-2 kind=11 other=none own=O1 timing=- level=RC shape=S1
-- checks: TXN-5  expect: BEFORE ROW trigger inserts into log; AFTER ROW trigger reads log count: counts match PG17
DROP TABLE IF EXISTS w142_t, w142_log CASCADE;
CREATE TABLE w142_t (k int PRIMARY KEY);
CREATE TABLE w142_log (k int);
CREATE FUNCTION w142_b() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN INSERT INTO w142_log VALUES (NEW.k); RETURN NEW; END$$;
CREATE FUNCTION w142_a() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN RAISE NOTICE 'after k=% log=%', NEW.k, (SELECT count(*) FROM w142_log); RETURN NULL; END$$;
CREATE TRIGGER w142_b BEFORE INSERT ON w142_t FOR EACH ROW EXECUTE FUNCTION w142_b();
CREATE TRIGGER w142_a AFTER INSERT ON w142_t FOR EACH ROW EXECUTE FUNCTION w142_a();
INSERT INTO w142_t VALUES (1);
INSERT INTO w142_t VALUES (2), (3);

-- case: id=W-15-1 kind=11 other=none own=O1 timing=- level=RC shape=non-unique-index
-- checks: TXN-5  expect: AFTER ROW trigger reading through the index (index scan and index-only scan) sees all rows written so far
DROP TABLE IF EXISTS w151_t CASCADE;
CREATE TABLE w151_t (k int PRIMARY KEY, v int);
CREATE INDEX w151_v ON w151_t (v ASC);
CREATE FUNCTION w151_f() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN
  RAISE NOTICE 'k=% idx=% ionly=%', NEW.k,
    (SELECT /*+ IndexScan(w151_t w151_v) */ count(k) FROM w151_t WHERE v >= 0 AND v < 1000),
    (SELECT /*+ IndexOnlyScan(w151_t w151_v) */ count(*) FROM w151_t WHERE v >= 0 AND v < 1000);
  RETURN NULL;
END$$;
CREATE TRIGGER w151_a AFTER INSERT ON w151_t FOR EACH ROW EXECUTE FUNCTION w151_f();
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT ybset('ysql_session_max_batch_size', '2');
INSERT INTO w151_t SELECT g, g FROM generate_series(1, 5) g;
EXPLAIN (COSTS OFF) SELECT /*+ IndexScan(w151_t w151_v) */ count(k) FROM w151_t WHERE v >= 0 AND v < 1000;
EXPLAIN (COSTS OFF) SELECT /*+ IndexOnlyScan(w151_t w151_v) */ count(*) FROM w151_t WHERE v >= 0 AND v < 1000;
RESET enable_seqscan;
RESET enable_bitmapscan;
SELECT ybset('ysql_session_max_batch_size', '0');

-- case: id=W-15-2 kind=11 other=none own=O1 timing=- level=RC shape=partitioned
-- checks: TXN-5  expect: trigger reading the partitioned table sees the rows written to its leaves
DROP TABLE IF EXISTS w152_t CASCADE;
CREATE TABLE w152_t (k int, v int, PRIMARY KEY (k)) PARTITION BY RANGE (k);
CREATE TABLE w152_t1 PARTITION OF w152_t FOR VALUES FROM (0) TO (100);
CREATE TABLE w152_t2 PARTITION OF w152_t FOR VALUES FROM (100) TO (200);
CREATE FUNCTION w152_f() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN RAISE NOTICE 'k=% total=%', NEW.k, (SELECT count(*) FROM w152_t); RETURN NULL; END$$;
CREATE TRIGGER w152_a AFTER INSERT ON w152_t FOR EACH ROW EXECUTE FUNCTION w152_f();
INSERT INTO w152_t VALUES (1, 1), (101, 1), (2, 1), (102, 1);

-- case: id=W-15-3 kind=4 other=none own=O1 timing=- level=RC shape=S1
-- settings: placement=new-table
-- checks: TXN-5  expect: writes to a table created in this transaction and to an existing table in one statement, then a read of both: rows as PG17
DROP TABLE IF EXISTS w153_t, w153_n CASCADE;
CREATE TABLE w153_t (k int PRIMARY KEY);
BEGIN;
CREATE TABLE w153_n (k int PRIMARY KEY);
WITH x AS (INSERT INTO w153_n VALUES (1), (2) RETURNING k)
  INSERT INTO w153_t SELECT k + 100 FROM x;
SELECT 'n' AS tab, k FROM w153_n UNION ALL SELECT 't', k FROM w153_t ORDER BY 1, 2;
COMMIT;
SELECT 'n' AS tab, k FROM w153_n UNION ALL SELECT 't', k FROM w153_t ORDER BY 1, 2;

-- case: id=W-16-1 kind=27 other=none own=O1 timing=- level=RC shape=writable-cte
-- checks: INT-10  expect: WITH d AS (DELETE k=1) INSERT k=1: succeeds, one row
DROP TABLE IF EXISTS w161_t CASCADE;
CREATE TABLE w161_t (k int PRIMARY KEY, v text);
INSERT INTO w161_t VALUES (1, 'old'), (2, 'two');
WITH d AS (DELETE FROM w161_t WHERE k = 1) INSERT INTO w161_t VALUES (1, 'new');
SELECT * FROM w161_t ORDER BY k;

-- case: id=W-16-2 kind=11 other=none own=O1 timing=- level=RC shape=S1
-- checks: INT-6  expect: AFTER ROW trigger updates the row the statement just updated: final row equals PG17
DROP TABLE IF EXISTS w162_t CASCADE;
CREATE TABLE w162_t (k int PRIMARY KEY, v int, w int);
INSERT INTO w162_t VALUES (1, 0, 0), (2, 0, 0);
CREATE FUNCTION w162_f() RETURNS trigger LANGUAGE plpgsql AS
$$BEGIN UPDATE w162_t SET w = w + 10, v = v * 100 WHERE k = NEW.k; RETURN NULL; END$$;
CREATE TRIGGER w162_a AFTER UPDATE ON w162_t FOR EACH ROW
  WHEN (pg_trigger_depth() < 1) EXECUTE FUNCTION w162_f();
UPDATE w162_t SET v = v + 1;
SELECT * FROM w162_t ORDER BY k;

-- case: id=W-16-3 kind=20 other=none own=O1 timing=- level=RC shape=S1
-- settings: context=autocommit; placement=colocated (tablegroup); yb_fast_path_for_colocated_copy=on
-- checks: INT-12  expect: 23505; rows sent before the duplicate stay (DEV-12); PG17 keeps none
-- YB: deviation INT-12: PostgreSQL 17 gives 23505, no rows; YB gives 5 rows: 23505 with no row
--   kept when the duplicate is in the first buffer; rows 1-5 kept when it comes after sent batches
--   (DEV-12).
DROP TABLE IF EXISTS w163_t CASCADE;
SELECT mk_coloc('CREATE TABLE w163_t (k int PRIMARY KEY, v int)') AS w163_placement;
SELECT ybset('yb_fast_path_for_colocated_copy', 'on');
COPY w163_t FROM STDIN;
1	1
2	2
3	3
2	9
5	5
\.
SELECT * FROM w163_t ORDER BY k;
-- variant: tiny write batches, duplicate of row 1 at row 6 (after earlier batches were sent)
SELECT ybset('ysql_session_max_batch_size', '2');
COPY w163_t FROM STDIN;
1	1
2	2
3	3
4	4
5	5
1	9
\.
SELECT * FROM w163_t ORDER BY k;
SELECT ybset('ysql_session_max_batch_size', '0');
SELECT ybset('yb_fast_path_for_colocated_copy', 'off');

-- case: id=W-16-4 kind=3 other=none own=O1 timing=- level=RC shape=S2
-- settings: context=in-function; ysql_session_max_batch_size=2 (S2)
-- checks: INT-14  expect: loop updating the same key 6 times with tiny batches: final v = 6
DROP TABLE IF EXISTS w164_t CASCADE;
CREATE TABLE w164_t (k int PRIMARY KEY, v int);
INSERT INTO w164_t VALUES (1, 0), (2, 0);
SELECT ybset('ysql_session_max_batch_size', '2');
DO $$BEGIN
  FOR i IN 1..6 LOOP
    UPDATE w164_t SET v = v + 1 WHERE k = 1;
    UPDATE w164_t SET v = v + 1 WHERE k IN (1, 2);
  END LOOP;
END$$;
SELECT * FROM w164_t ORDER BY k;
SELECT ybset('ysql_session_max_batch_size', '0');

-- case: id=W-17-5 kind=4 other=none own=O4 timing=- level=RC shape=S2
-- settings: ysql_session_max_batch_size=2 (S2)
-- checks: INT-1  expect: INSERT of 6 rows where row 1 duplicates an existing key: one 23505, no row persists
DROP TABLE IF EXISTS w175_t CASCADE;
CREATE TABLE w175_t (k int PRIMARY KEY);
INSERT INTO w175_t VALUES (100);
SELECT ybset('ysql_session_max_batch_size', '2');
INSERT INTO w175_t VALUES (100), (1), (2), (3), (4), (5);
SELECT * FROM w175_t ORDER BY k;
BEGIN;
INSERT INTO w175_t VALUES (100), (1), (2), (3), (4), (5);
SELECT 1;
ROLLBACK;
SELECT * FROM w175_t ORDER BY k;
SELECT ybset('ysql_session_max_batch_size', '0');

-- case: id=W-18-4 kind=4 other=none own=O4 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: TXN-5  expect: duplicate INSERT into a, then single-row DELETE from b: 23505 on a; b unchanged
DROP TABLE IF EXISTS w184_a, w184_b CASCADE;
CREATE TABLE w184_a (k int PRIMARY KEY);
CREATE TABLE w184_b (k int PRIMARY KEY);
INSERT INTO w184_a VALUES (1);
INSERT INTO w184_b VALUES (1), (2);
DO $$DECLARE n int; BEGIN
  INSERT INTO w184_a VALUES (1);
  DELETE FROM w184_b WHERE k = 1;
  GET DIAGNOSTICS n = ROW_COUNT;
  RAISE NOTICE 'deleted %', n;
END$$;
SELECT * FROM w184_b ORDER BY k;

-- case: id=W-19-1 kind=11 other=none own=O1 timing=- level=RC shape=S2
-- settings: ysql_session_max_batch_size=2 (S2); fresh connection so the catalog cache is cold
-- checks: DDL-5  expect: row trigger that touches a not-yet-cached table each row: final rows and trigger reads equal PG17
DROP TABLE IF EXISTS w191_t, w191_x1, w191_x2, w191_x3, w191_x4, w191_x5, w191_x6 CASCADE;
CREATE TABLE w191_t (k int PRIMARY KEY, v int);
CREATE TABLE w191_x1 (k int); CREATE TABLE w191_x2 (k int); CREATE TABLE w191_x3 (k int);
CREATE TABLE w191_x4 (k int); CREATE TABLE w191_x5 (k int); CREATE TABLE w191_x6 (k int);
CREATE FUNCTION w191_f() RETURNS trigger LANGUAGE plpgsql AS
$$DECLARE n bigint; m bigint; BEGIN
  EXECUTE format('INSERT INTO d02.w191_x%s SELECT k FROM d02.w191_t', NEW.k);
  EXECUTE format('SELECT count(*) FROM d02.w191_x%s', NEW.k) INTO n;
  SELECT count(*) INTO m FROM d02.w191_t;
  RAISE NOTICE 'k=% copied=% t=%', NEW.k, n, m;
  RETURN NULL;
END$$;
CREATE TRIGGER w191_a AFTER INSERT ON w191_t FOR EACH ROW EXECUTE FUNCTION w191_f();
\c
-- not verbose: its LOCATION lines name source lines
\set VERBOSITY default
\set SHOW_CONTEXT never
SET search_path = d02, public;
SELECT ybset('ysql_session_max_batch_size', '2');
INSERT INTO w191_t SELECT g, g FROM generate_series(1, 6) g;
SELECT 'x1', count(*) FROM w191_x1 UNION ALL SELECT 'x6', count(*) FROM w191_x6 ORDER BY 1;
SELECT ybset('ysql_session_max_batch_size', '0');

-- case: id=W-20-2 kind=22 other=none own=O4 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: LCK-7  expect: duplicate INSERT then pg_try_advisory_xact_lock(1): 23505 before the try-lock returns; the lock is not held afterwards
DROP TABLE IF EXISTS w202_t CASCADE;
CREATE TABLE w202_t (k int PRIMARY KEY);
INSERT INTO w202_t VALUES (1);
DO $$DECLARE b bool; BEGIN
  INSERT INTO w202_t VALUES (1);
  b := pg_try_advisory_xact_lock(20201);
  RAISE NOTICE 'xact try-lock returned %', b;
END$$;
SELECT count(*) AS advisory_held FROM pg_locks WHERE locktype = 'advisory' AND pid = pg_backend_pid();
-- session-level variant: a lock taken before the error would survive the abort
DO $$DECLARE b bool; BEGIN
  INSERT INTO w202_t VALUES (1);
  b := pg_try_advisory_lock(20202);
  RAISE NOTICE 'session try-lock returned %', b;
END$$;
SELECT pg_advisory_unlock(20202) AS was_held;

-- case: id=W-21-1 kind=12 other=none own=O3 timing=- level=RC shape=S2
-- settings: ysql_session_max_batch_size=2 (S2)
-- checks: TXN-6  expect: INSERT 5 rows, then an exception block that rolls back: all 5 outer rows persist
DROP TABLE IF EXISTS w211_t CASCADE;
CREATE TABLE w211_t (k int PRIMARY KEY);
SELECT ybset('ysql_session_max_batch_size', '2');
DO $$BEGIN
  INSERT INTO w211_t SELECT generate_series(1, 5);
  BEGIN
    INSERT INTO w211_t VALUES (6), (7), (8);
    RAISE EXCEPTION 'boom';
  EXCEPTION WHEN others THEN RAISE NOTICE 'caught';
  END;
END$$;
SELECT * FROM w211_t ORDER BY k;
SELECT ybset('ysql_session_max_batch_size', '0');

-- case: id=W-21-2 kind=12 other=none own=O2 timing=- level=RC shape=S1
-- checks: TXN-6  expect: SAVEPOINT a; SELECT f() (block with a caught error, then INSERT k=9); ROLLBACK TO a: k=9 is gone
DROP TABLE IF EXISTS w212_t CASCADE;
CREATE TABLE w212_t (k int PRIMARY KEY);
INSERT INTO w212_t VALUES (1);
CREATE FUNCTION w212_f() RETURNS text LANGUAGE plpgsql AS
$$BEGIN
  BEGIN
    INSERT INTO w212_t VALUES (1);
  EXCEPTION WHEN unique_violation THEN RAISE NOTICE 'caught';
  END;
  INSERT INTO w212_t VALUES (9);
  RETURN 'ok';
END$$;
BEGIN;
INSERT INTO w212_t VALUES (2);
SAVEPOINT a;
SELECT w212_f();
SELECT * FROM w212_t ORDER BY k;
ROLLBACK TO a;
SELECT * FROM w212_t ORDER BY k;
COMMIT;
SELECT * FROM w212_t ORDER BY k;

-- case: id=W-21-3 kind=12 other=none own=O3 timing=- level=RC shape=S3
-- checks: TXN-7  expect: three nested blocks, error caught at level 3 only: writes of levels 1 and 2 persist, level 3's are gone
DROP TABLE IF EXISTS w213_t CASCADE;
CREATE TABLE w213_t (lvl int, k int PRIMARY KEY);
DO $$BEGIN
  INSERT INTO w213_t VALUES (1, 10);
  BEGIN
    INSERT INTO w213_t VALUES (2, 20);
    BEGIN
      INSERT INTO w213_t VALUES (3, 30);
      INSERT INTO w213_t VALUES (3, 10);   -- duplicate of level 1's key
      INSERT INTO w213_t VALUES (3, 31);
    EXCEPTION WHEN unique_violation THEN RAISE NOTICE 'caught at level 3';
    END;
    INSERT INTO w213_t VALUES (2, 21);
  EXCEPTION WHEN others THEN RAISE NOTICE 'caught at level 2 (wrong)';
  END;
  INSERT INTO w213_t VALUES (1, 11);
EXCEPTION WHEN others THEN RAISE NOTICE 'caught at level 1 (wrong)';
END$$;
SELECT * FROM w213_t ORDER BY k;
