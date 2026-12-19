-- Site-derived YSQL transaction tests, group D: write buffering and batching (W sites). Each case
-- was derived from a code site (the branch it must reach and the rule it checks are in its 'case:'
-- / 'checks:' lines) and was validated on PostgreSQL 17 first; source D-04.sql. Its one case is
-- a known failure: the expected output is PostgreSQL 17's correct answer, so this test fails on YB
-- until #34969 is fixed.
--
-- Group D, regress file 4: cases that crash the YB backend (kept apart so the other files run to the end).
-- Run with psql -X -a -v ON_ERROR_STOP=0 on PG17 and YB; diff after dropping LOCATION lines.
-- not verbose: its LOCATION lines name source lines
\set VERBOSITY default
\set SHOW_CONTEXT never
SET statement_timeout = '60s';
SET client_min_messages = warning;
DROP SCHEMA IF EXISTS d04 CASCADE;
CREATE SCHEMA d04;
SET search_path = d04, public;
SET client_min_messages = notice;
CREATE OR REPLACE FUNCTION ybset(g text, v text) RETURNS void LANGUAGE plpgsql AS
$$BEGIN PERFORM set_config(g, v, false); EXCEPTION WHEN undefined_object THEN NULL; END$$;
-- YB-only: print the storage flush/write counts of a statement (NOTICE ybdist ...); no-op on PG.
CREATE OR REPLACE FUNCTION ybdist(q text) RETURNS void LANGUAGE plpgsql AS
$$DECLARE r text; BEGIN
  FOR r IN EXECUTE 'EXPLAIN (ANALYZE, DIST, COSTS OFF, TIMING OFF, SUMMARY OFF) ' || q LOOP
    IF r ~ 'Storage .*(Flush|Write)' THEN RAISE NOTICE 'ybdist %', trim(r); END IF;
  END LOOP;
EXCEPTION WHEN syntax_error THEN NULL; END$$;

-- known-failure: category=gh issue=#34969 family=W (write buffering)
-- case: id=W-4-3 kind=5 other=none own=O3 timing=- level=RC shape=S2
-- settings: yb_insert_on_conflict_read_batch_size=2 (S2)
-- checks: INT-5  expect: DO UPDATE with key 1 repeated in batch 2 and an EXCEPTION block in the SET function: 21000
-- YB: known failure #34969; PostgreSQL 17 gives 21000; YB gives backend aborts: Check failed
--   insert_on_conflict_buffers_.empty() == false (SIGABRT, connection lost), both runs.
DROP TABLE IF EXISTS w43_t CASCADE;
DROP FUNCTION IF EXISTS w43_f(int);
CREATE FUNCTION w43_f(int) RETURNS int LANGUAGE plpgsql AS
$$BEGIN
  BEGIN PERFORM 1 / 0; EXCEPTION WHEN division_by_zero THEN NULL; END;
  RETURN $1;
END$$;
CREATE TABLE w43_t (k int PRIMARY KEY, v int);
INSERT INTO w43_t VALUES (1, 0), (2, 0);
SELECT ybset('yb_insert_on_conflict_read_batch_size', '2');
INSERT INTO w43_t VALUES (1, 1), (2, 2), (3, 3), (1, 4)
  ON CONFLICT (k) DO UPDATE SET v = w43_f(excluded.v);
SELECT * FROM w43_t ORDER BY k;
-- same key twice where the first is a new key
INSERT INTO w43_t VALUES (7, 1), (8, 2), (7, 3)
  ON CONFLICT (k) DO UPDATE SET v = w43_f(excluded.v);
SELECT * FROM w43_t ORDER BY k;
SELECT ybset('yb_insert_on_conflict_read_batch_size', '1024');

