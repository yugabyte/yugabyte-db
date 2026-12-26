SET pgaudit.log_client = ON;
SET pgaudit.log_level = 'notice';
SET pgaudit.log_parameter = ON;

-- Testing if setting pgaudit.log is audited. We perform an early bail out when logging is disabled.
-- When we are trying to set pgaudit.log this set statement should be logged although the state
-- of the current system is such that logging is disable. We test that corner case here.
SET pgaudit.log = 'NONE';
SET pgaudit.log = 'ALL';

-- Test that FK checks made by the RI fast path are not logged against the
-- statement, and that a deferred check at a top-level COMMIT, which runs with
-- the stack empty, does not fail.  YB tables look the key up in DocDB instead
-- of taking the fast path (see yb.port.pgaudit), so this uses temp tables.
-- pgaudit.log_relation stays off: it would log the temp schema, whose name
-- includes the tserver UUID.
CREATE TEMP TABLE ri_tmp_pk (id int PRIMARY KEY);
CREATE TEMP TABLE ri_tmp_fk (id int REFERENCES ri_tmp_pk (id) DEFERRABLE);
INSERT INTO ri_tmp_pk VALUES (1), (2);

CREATE PROCEDURE ri_tmp_proc() LANGUAGE plpgsql AS $$
BEGIN
	SET CONSTRAINTS ALL DEFERRED;
	INSERT INTO ri_tmp_fk VALUES (1);
	COMMIT;
END $$;

-- With pgaudit.log_rows off, then on: log_rows saves the statement's range
-- table to read after the statement finishes.
SET pgaudit.log_rows = OFF;
INSERT INTO ri_tmp_fk VALUES (1);
BEGIN;
SET CONSTRAINTS ALL DEFERRED;
INSERT INTO ri_tmp_fk VALUES (2);
COMMIT;
BEGIN;
SET CONSTRAINTS ALL DEFERRED;
INSERT INTO ri_tmp_fk VALUES (1);
SET CONSTRAINTS ALL IMMEDIATE;
COMMIT;
CALL ri_tmp_proc();

SET pgaudit.log_rows = ON;
INSERT INTO ri_tmp_fk VALUES (1);
BEGIN;
SET CONSTRAINTS ALL DEFERRED;
INSERT INTO ri_tmp_fk VALUES (2);
COMMIT;
BEGIN;
SET CONSTRAINTS ALL DEFERRED;
INSERT INTO ri_tmp_fk VALUES (1);
SET CONSTRAINTS ALL IMMEDIATE;
COMMIT;
CALL ri_tmp_proc();
SET pgaudit.log_rows = OFF;

DROP PROCEDURE ri_tmp_proc();
DROP TABLE ri_tmp_fk;
DROP TABLE ri_tmp_pk;

-- A role password sent in a multi-statement query must be redacted in the
-- records of every statement of that query, not only the role statement's.
CREATE ROLE regress_yb_pw_role LOGIN;
SELECT 1 \; ALTER ROLE regress_yb_pw_role PASSWORD 'pw_middle' \; SELECT 2;
ALTER ROLE regress_yb_pw_role PASSWORD 'pw_first' \; SELECT 3;
BEGIN \; ALTER ROLE regress_yb_pw_role PASSWORD 'pw_txn' \; COMMIT;
CREATE ROLE regress_yb_pw_role2 PASSWORD 'pw_create' \; GRANT regress_yb_pw_role2 TO regress_yb_pw_role;
SELECT query FROM pg_stat_activity WHERE pid = pg_backend_pid() \; ALTER ROLE regress_yb_pw_role PASSWORD 'pw_activity';
-- Without a role statement, text containing the password token is kept.
SELECT 'password' AS col \; SELECT 4;
DO $$ BEGIN EXECUTE 'ALTER ROLE regress_yb_pw_role PASSWORD ''pw_do'''; END $$;
CREATE FOREIGN DATA WRAPPER regress_yb_pw_fdw;
CREATE SERVER regress_yb_pw_srv FOREIGN DATA WRAPPER regress_yb_pw_fdw;
CREATE USER MAPPING FOR regress_yb_pw_role SERVER regress_yb_pw_srv OPTIONS (user 'u', password 'pw_um');
ALTER USER MAPPING FOR regress_yb_pw_role SERVER regress_yb_pw_srv OPTIONS (SET password 'pw_um_alter');
-- A password that passwordcheck rejects must not be logged either. The role
-- statement fails, so pgaudit writes no record for it, only for the SELECT.
LOAD 'passwordcheck';
ALTER ROLE regress_yb_pw_role PASSWORD 'pw_bad';
SELECT 5 \; ALTER ROLE regress_yb_pw_role PASSWORD 'pw_weak';
DROP SERVER regress_yb_pw_srv CASCADE;
DROP FOREIGN DATA WRAPPER regress_yb_pw_fdw;
DROP ROLE regress_yb_pw_role2;
DROP ROLE regress_yb_pw_role;
