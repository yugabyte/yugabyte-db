-- Site-derived YSQL transaction tests, group A: read time and read points (T sites). Each case was
-- derived from a code site (the branch it must reach and the rule it checks are in its 'case:' /
-- 'checks:' lines) and was validated on PostgreSQL 17 first; source A-01.sql. The expected output
-- records today's YB behaviour, including known failures and deviations, which are marked with
-- 'YB:' comments.
--
-- Group A regress cases: own-write visibility limits (T-11), self-ref FK batches (T-12-4),
-- arbiter NULL and partial-index handling (T-16-8..10), yb_read_time refusals (T-20-2,3,5,6).
-- YB-only GUCs are set through pg_settings so the same file runs on PG17.
SET client_min_messages = warning;
DROP TABLE IF EXISTS r1, r2, r3, r4, sr, nn, nd, pi, rt CASCADE;
DROP FUNCTION IF EXISTS cnt();
CREATE FUNCTION ybset(text, text) RETURNS int LANGUAGE sql AS
  $$ SELECT count(set_config(name, $2, false))::int FROM pg_settings WHERE name = $1 $$;

-- case: id=T-11-1 kind=27 other=none own=O1 timing=- level=RC shape=S1
-- checks: INT-10, TXN-5  expect: the scan of r1 does not show the CTE-inserted row: 3 rows
-- YB: known failure #35981; PostgreSQL 17 gives 3 rows; YB gives scan shows the CTE-inserted row
--   (4 rows).
CREATE TABLE r1 (k int PRIMARY KEY, v int);
INSERT INTO r1 VALUES (1, 10), (2, 20), (3, 30);
WITH a AS (INSERT INTO r1 VALUES (10, 100) RETURNING *) SELECT a.k AS ak, r1.k FROM a, r1 ORDER BY r1.k;

-- case: id=T-11-2 kind=4 other=none own=O1 timing=- level=RC shape=S2
-- settings: yb_fetch_row_limit=2, ysql_session_max_batch_size=2
-- checks: TXN-5, INT-14  expect: row count doubles exactly: 20 -> 40
CREATE TABLE r2 (k int PRIMARY KEY, v int);
INSERT INTO r2 SELECT g, g FROM generate_series(1, 20) g;
SELECT ybset('yb_fetch_row_limit', '2') + ybset('ysql_session_max_batch_size', '2') AS ybset;
INSERT INTO r2 SELECT k + 1000, v FROM r2;
SELECT count(*) FROM r2;

-- case: id=T-11-3 kind=4 other=none own=O1 timing=- level=SER shape=S2
-- settings: yb_fetch_row_limit=2, ysql_session_max_batch_size=2
-- checks: TXN-5  expect: row count doubles exactly: 40 -> 80
-- YB: known failure #33802; PostgreSQL 17 gives 40; YB gives SERIALIZABLE INSERT ... SELECT FROM
--   same table inserts 64 rows, not 40.
BEGIN ISOLATION LEVEL SERIALIZABLE;
INSERT INTO r2 SELECT k + 10000, v FROM r2;
-- the number of extra rows on YB varies from run to run (104 and 106 rows seen)
SELECT count(*) = 80 AS doubled_exactly, count(*) > 80 AS extra_rows FROM r2;
COMMIT;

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

-- case: id=T-11-5 kind=24 other=none own=O1 timing=- level=RC shape=S2
-- settings: context=later; yb_fetch_row_limit=2; range primary key on YB
-- checks: TXN-5, TXN-7  expect: rows after the first page keep pre-update values (v = k)
DO $$ BEGIN
  IF version() LIKE '%-YB-%' THEN
    EXECUTE 'CREATE TABLE r3 (k int, v int, PRIMARY KEY (k ASC))';
  ELSE
    EXECUTE 'CREATE TABLE r3 (k int PRIMARY KEY, v int)';
  END IF;
END $$;
INSERT INTO r3 SELECT g, g FROM generate_series(1, 8) g;
BEGIN;
DECLARE c2 CURSOR FOR SELECT k, v FROM r3 ORDER BY k;
FETCH 1 FROM c2;
UPDATE r3 SET v = v + 100;
FETCH ALL FROM c2;
COMMIT;

-- case: id=T-11-6 kind=4 other=none own=O1 timing=- level=RC shape=S1
-- settings: context=in-function
-- checks: TXN-5, INT-6  expect: every row gets the starting count 0
-- YB: known failure #36147; PostgreSQL 17 gives 0 for every row; YB gives STABLE cnt() returns
--   0,1,2,3,4.
CREATE TABLE r4 (k int PRIMARY KEY, c bigint);
CREATE FUNCTION cnt() RETURNS bigint LANGUAGE plpgsql STABLE AS $$ BEGIN RETURN (SELECT count(*) FROM r4); END $$;
INSERT INTO r4 SELECT g, cnt() FROM generate_series(1, 5) g;
SELECT k, c FROM r4 ORDER BY k;
SELECT ybset('yb_fetch_row_limit', '1024') + ybset('ysql_session_max_batch_size', '0') AS ybset;

-- case: id=T-12-4 kind=7 other=none own=O1 timing=- level=RC shape=self-ref-fk
-- settings: ysql_session_max_batch_size=2, yb_fk_references_cache_limit=0 (tiny batches)
-- checks: INT-2, INT-14  expect: the INSERT succeeds; 8 rows
CREATE TABLE sr (k int PRIMARY KEY, parent int REFERENCES sr (k));
SELECT ybset('ysql_session_max_batch_size', '2') + ybset('yb_fk_references_cache_limit', '0') AS ybset;
INSERT INTO sr SELECT g, NULLIF(g - 1, 0) FROM generate_series(1, 8) g;
SELECT count(*) FROM sr;
SELECT ybset('ysql_session_max_batch_size', '0') + ybset('yb_fk_references_cache_limit', '65535') AS ybset;

-- case: id=T-16-8 kind=5 other=none own=O0 timing=- level=RC shape=nulls-not-distinct
-- checks: INT-5  expect: NULLS NOT DISTINCT: DO NOTHING skips (1 row); NULLS DISTINCT: inserted (2 rows)
CREATE TABLE nn (k int PRIMARY KEY, u int, UNIQUE NULLS NOT DISTINCT (u));
CREATE TABLE nd (k int PRIMARY KEY, u int, UNIQUE (u));
INSERT INTO nn VALUES (1, NULL);
INSERT INTO nd VALUES (1, NULL);
INSERT INTO nn VALUES (2, NULL) ON CONFLICT (u) DO NOTHING;
INSERT INTO nd VALUES (2, NULL) ON CONFLICT (u) DO NOTHING;
INSERT INTO nn VALUES (3, NULL), (4, 4) ON CONFLICT (u) DO UPDATE SET k = nn.k + 100;
SELECT 'nn' AS t, k, u FROM nn UNION ALL SELECT 'nd', k, u FROM nd ORDER BY 1, 2;

-- case: id=T-16-9 kind=5 other=none own=O0 timing=- level=RC shape=nulls-not-distinct
-- settings: batching=batch-off
-- checks: INT-5  expect: same result as T-16-8
TRUNCATE nn, nd;
SELECT ybset('yb_insert_on_conflict_read_batch_size', '0') AS ybset;
INSERT INTO nn VALUES (1, NULL);
INSERT INTO nd VALUES (1, NULL);
INSERT INTO nn VALUES (2, NULL) ON CONFLICT (u) DO NOTHING;
INSERT INTO nd VALUES (2, NULL) ON CONFLICT (u) DO NOTHING;
INSERT INTO nn VALUES (3, NULL), (4, 4) ON CONFLICT (u) DO UPDATE SET k = nn.k + 100;
SELECT 'nn' AS t, k, u FROM nn UNION ALL SELECT 'nd', k, u FROM nd ORDER BY 1, 2;
SELECT ybset('yb_insert_on_conflict_read_batch_size', '1024') AS ybset;

-- case: id=T-16-10 kind=5 other=none own=O0 timing=- level=RC shape=partial-index
-- checks: INT-5  expect: (3,5,t) conflicts with row 1 and updates it; (4,6,f) is inserted
CREATE TABLE pi (k int PRIMARY KEY, u int, flag bool, note text);
CREATE UNIQUE INDEX pi_u ON pi (u) WHERE flag;
INSERT INTO pi VALUES (1, 5, true, 'orig'), (2, 6, false, 'orig');
INSERT INTO pi VALUES (3, 5, true, 'new'), (4, 6, false, 'new'), (5, 7, true, 'new')
  ON CONFLICT (u) WHERE flag DO UPDATE SET note = 'updated by ' || excluded.k;
SELECT k, u, flag, note FROM pi ORDER BY k;

-- yb_read_time cases (YB-only GUC; on PG17 the ybset calls are no-ops)
CREATE TABLE rt (k int PRIMARY KEY, v int);
INSERT INTO rt VALUES (1, 10);
SELECT pg_sleep(1);
CREATE TABLE rtmark AS SELECT (extract(epoch FROM clock_timestamp()) * 1000000)::bigint AS ts;
SELECT pg_sleep(0.5);
UPDATE rt SET v = 11 WHERE k = 1;

-- case: id=T-20-2 kind=3 other=none own=O0 timing=- level=RC shape=S1
-- checks: VIS-12  expect: YB: the UPDATE fails with a clear error; PG17 (no GUC): updates
SELECT ybset('yb_read_time', (SELECT ts::text FROM rtmark)) AS ybset;
SELECT k, v FROM rt;
UPDATE rt SET v = v + 1 WHERE k = 1;
SELECT ybset('yb_read_time', '0') AS ybset;
SELECT k, v FROM rt;

-- case: id=T-20-3 kind=1 other=none own=O0 timing=- level=SER shape=S1
-- checks: VIS-12  expect: YB: SELECT in SERIALIZABLE read-write fails with a clear error
SELECT ybset('yb_read_time', (SELECT ts::text FROM rtmark)) AS ybset;
BEGIN ISOLATION LEVEL SERIALIZABLE;
SELECT k, v FROM rt;
ROLLBACK;
SELECT ybset('yb_read_time', '0') AS ybset;

-- case: id=T-20-5 kind=1 other=none own=O0 timing=- level=RC shape=S1
-- checks: DDL-10  expect: YB: after ADD COLUMN past the read time, SELECT fails clearly
-- YB: known failure #37408; PostgreSQL 17 gives n/a (no GUC); YB gives no error: SELECT * returns
--   old schema (k,v) as of read time.
ALTER TABLE rt ADD COLUMN w int DEFAULT 7;
SELECT pg_sleep(0.5);
SELECT ybset('yb_read_time', (SELECT ts::text FROM rtmark)) AS ybset;
SELECT * FROM rt;
SELECT k, v FROM rt;
SELECT ybset('yb_read_time', '0') AS ybset;

-- case: id=T-20-6 kind=1 other=none own=O0 timing=- level=RC shape=S1
-- settings: yb_read_time_skip_catalog=on
-- checks: DDL-10  expect: YB: SELECT * fails clearly or returns old rows with NULL/default for w; never misaligned
SELECT ybset('yb_read_time_skip_catalog', 'on') AS ybset;
SELECT ybset('yb_read_time', (SELECT ts::text FROM rtmark)) AS ybset;
SELECT * FROM rt;
SELECT k, v FROM rt;
SELECT ybset('yb_read_time', '0') AS ybset;
SELECT ybset('yb_read_time_skip_catalog', 'off') AS ybset;

DROP TABLE IF EXISTS r1, r2, r3, r4, sr, nn, nd, pi, rt, rtmark CASCADE;
DROP FUNCTION IF EXISTS cnt(), ybset(text, text);
