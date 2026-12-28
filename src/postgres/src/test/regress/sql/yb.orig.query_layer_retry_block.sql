--
-- Query layer retries inside a transaction block.
--
-- Each function below raises a retryable error on its first call only, keyed
-- on a sequence, so a retried statement runs twice. In REPEATABLE READ and
-- SERIALIZABLE, and for kAborted in READ COMMITTED, the retry aborts the
-- transaction and replays its messages, which is done only for the first
-- statement after BEGIN. In READ COMMITTED, kConflict rolls back to the
-- statement's internal savepoint. The checks after each call show that the
-- failed attempt left nothing behind: user id, GUC levels, cached plans, the
-- transaction's isolation level.
--
CREATE ROLE retry_alice;
CREATE ROLE retry_bob;
CREATE SEQUENCE retry_attempt;
GRANT USAGE ON SEQUENCE retry_attempt TO retry_alice, retry_bob;

-- kConflict (YB003).
CREATE FUNCTION retry_once() RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  IF nextval('retry_attempt') = 1 THEN
    RAISE EXCEPTION 'injected kConflict' USING ERRCODE = 'YB003';
  END IF;
  RETURN 1;
END $$;

-- SECURITY DEFINER switches the user id; the retry must switch it back.
CREATE FUNCTION retry_sd() RETURNS int LANGUAGE plpgsql SECURITY DEFINER AS $$
BEGIN
  IF nextval('retry_attempt') = 1 THEN
    RAISE EXCEPTION 'injected kConflict' USING ERRCODE = 'YB003';
  END IF;
  RETURN 1;
END $$;
GRANT EXECUTE ON FUNCTION retry_sd() TO retry_alice;

-- A SET clause pushes a GUC level; the retry must pop it.
CREATE FUNCTION retry_set_role() RETURNS int LANGUAGE plpgsql SET role = retry_bob AS $$
BEGIN
  IF nextval('retry_attempt') = 1 THEN
    RAISE EXCEPTION 'injected kConflict' USING ERRCODE = 'YB003';
  END IF;
  RETURN 1;
END $$;

-- A plan invalidated before the retry must not fail with "plancache reference
-- ... is not owned by resource owner PL/pgSQL simple expressions" (#30540).
-- DISCARD PLANS counts as a catalog change, so REPEATABLE READ and SERIALIZABLE
-- refuse the retry; READ COMMITTED retries it under the savepoint.
CREATE FUNCTION retry_discard_plans() RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  IF nextval('retry_attempt') = 1 THEN
    EXECUTE 'DISCARD PLANS';
    RAISE EXCEPTION 'injected kConflict' USING ERRCODE = 'YB003';
  END IF;
  RETURN 1;
END $$;

-- kAborted (YB001) ends the YB transaction, so the retry needs a new one. It
-- is refused when an earlier statement of the block ran, since that
-- statement's work in the old YB transaction would be lost.
CREATE FUNCTION retry_aborted() RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  IF nextval('retry_attempt') = 1 THEN
    RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001';
  END IF;
  RETURN 1;
END $$;

CREATE TABLE retry_t (k int PRIMARY KEY, v int);

-- REPEATABLE READ
ALTER SEQUENCE retry_attempt RESTART;
BEGIN ISOLATION LEVEL REPEATABLE READ;
INSERT INTO retry_t VALUES (1, retry_once());
SELECT * FROM retry_t;
SHOW transaction_isolation;
COMMIT;
SELECT * FROM retry_t;

ALTER SEQUENCE retry_attempt RESTART;
SET ROLE retry_alice;
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT retry_sd();
SELECT current_user;
COMMIT;
RESET ROLE;
SELECT current_user;

ALTER SEQUENCE retry_attempt RESTART;
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT retry_set_role();
SELECT current_user;
COMMIT;
SELECT current_user;

ALTER SEQUENCE retry_attempt RESTART;
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT retry_discard_plans();
SHOW transaction_isolation;
COMMIT;

ALTER SEQUENCE retry_attempt RESTART;
BEGIN ISOLATION LEVEL REPEATABLE READ;
INSERT INTO retry_t VALUES (2, retry_aborted());
SELECT * FROM retry_t ORDER BY k;
COMMIT;
SELECT * FROM retry_t ORDER BY k;

ALTER SEQUENCE retry_attempt RESTART;
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT 1;
SELECT retry_aborted();
ROLLBACK;

-- SERIALIZABLE
ALTER SEQUENCE retry_attempt RESTART;
BEGIN ISOLATION LEVEL SERIALIZABLE;
UPDATE retry_t SET v = retry_once() + 1 WHERE k = 1;
SELECT * FROM retry_t;
SHOW transaction_isolation;
COMMIT;

ALTER SEQUENCE retry_attempt RESTART;
BEGIN ISOLATION LEVEL SERIALIZABLE;
SELECT retry_set_role();
SELECT current_user;
COMMIT;

ALTER SEQUENCE retry_attempt RESTART;
BEGIN ISOLATION LEVEL SERIALIZABLE;
SELECT retry_discard_plans();
COMMIT;

ALTER SEQUENCE retry_attempt RESTART;
BEGIN ISOLATION LEVEL SERIALIZABLE;
SELECT retry_aborted();
COMMIT;

-- READ COMMITTED: kConflict is retried under the savepoint, kAborted by
-- replaying the transaction.
ALTER SEQUENCE retry_attempt RESTART;
BEGIN ISOLATION LEVEL READ COMMITTED;
SELECT retry_set_role();
SELECT current_user;
SELECT retry_discard_plans();
COMMIT;

ALTER SEQUENCE retry_attempt RESTART;
BEGIN ISOLATION LEVEL READ COMMITTED;
SELECT retry_aborted();
COMMIT;

ALTER SEQUENCE retry_attempt RESTART;
BEGIN ISOLATION LEVEL READ COMMITTED;
SELECT 1;
SELECT retry_aborted();
ROLLBACK;

-- Any user can switch its own session back to the in-place restart.
SET ROLE retry_bob;
SET yb_enable_legacy_transaction_restart = on;
SHOW yb_enable_legacy_transaction_restart;
RESET yb_enable_legacy_transaction_restart;
RESET ROLE;

DROP TABLE retry_t;
DROP FUNCTION retry_once(), retry_sd(), retry_set_role(), retry_discard_plans(), retry_aborted();
DROP SEQUENCE retry_attempt;
DROP ROLE retry_alice, retry_bob;
