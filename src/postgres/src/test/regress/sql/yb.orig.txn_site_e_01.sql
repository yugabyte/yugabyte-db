-- Site-derived YSQL transaction tests, group E: commit, abort and query-layer retry (C, R and G
-- sites). Each case was derived from a code site (the branch it must reach and the rule it checks
-- are in its 'case:' / 'checks:' lines) and was validated on PostgreSQL 17 first; source E-01.sql.
-- The expected output records today's YB behaviour, including known failures and deviations, which
-- are marked with 'YB:' comments.
--
-- Group E, regress 01: single-session cases C-1-3, C-2-8, G-1-1.
-- not verbose: its LOCATION lines name source lines
\set VERBOSITY default
SET default_transaction_isolation = 'read committed';
DROP TABLE IF EXISTS rc13, rc28, rc13c, rc13p CASCADE;
DROP FUNCTION IF EXISTS rc13_trig(), g11_f();
DROP SEQUENCE IF EXISTS g11_s;

-- case: id=C-1-3 kind=10 other=none own=O4 timing=- level=RC shape=S1
-- settings: context=autocommit
-- checks: TXN-4  expect: error from the deferred trigger; the row does not persist
CREATE TABLE rc13 (k int PRIMARY KEY, v int);
CREATE FUNCTION rc13_trig() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  IF NEW.v < 0 THEN RAISE EXCEPTION 'deferred check failed for %', NEW.k USING ERRCODE = '23514'; END IF;
  RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER rc13_c AFTER INSERT ON rc13 DEFERRABLE INITIALLY DEFERRED
  FOR EACH ROW EXECUTE FUNCTION rc13_trig();
INSERT INTO rc13 VALUES (1, -1);
INSERT INTO rc13 VALUES (2, 5);
SELECT * FROM rc13 ORDER BY k;
-- C-1-3 variant: YB has no CREATE CONSTRAINT TRIGGER (0A000), so use a deferred
-- FK, whose RI trigger is a deferred constraint trigger fired by the implicit commit.
CREATE TABLE rc13p (k int PRIMARY KEY);
CREATE TABLE rc13c (k int PRIMARY KEY, pk int REFERENCES rc13p DEFERRABLE INITIALLY DEFERRED);
INSERT INTO rc13c VALUES (1, 99);
SELECT * FROM rc13c ORDER BY k;

-- case: id=C-2-8 kind=3 other=none own=O4 timing=- level=RC shape=S1
-- settings: context=later
-- checks: TXN-8  expect: COMMIT reports ROLLBACK; none of the transaction's writes persist
CREATE TABLE rc28 (k int PRIMARY KEY, v int);
INSERT INTO rc28 VALUES (1, 10);
BEGIN ISOLATION LEVEL READ COMMITTED;
INSERT INTO rc28 VALUES (2, 20);
UPDATE rc28 SET v = 11 WHERE k = 1;
SELECT 1/0;
COMMIT;
SELECT * FROM rc28 ORDER BY k;

-- case: id=G-1-1 kind=15 other=none own=O0 timing=- level=RC shape=S1
-- settings: context=autocommit
-- checks: RET-1  expect: 40001 reaches the client once; nextval advanced once
CREATE SEQUENCE g11_s CACHE 1;
CREATE FUNCTION g11_f() RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  PERFORM nextval('g11_s');
  RAISE EXCEPTION 'user serialization failure' USING ERRCODE = '40001';
END $$;
SELECT g11_f();
-- the session cache may hold many values on YB, so read the value nextval returns next
SELECT nextval('g11_s') AS next_value_should_be_2;

DROP TABLE rc13, rc28, rc13c, rc13p;
DROP FUNCTION rc13_trig(), g11_f();
DROP SEQUENCE g11_s;
