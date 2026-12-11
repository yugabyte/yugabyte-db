--
-- Query layer retries inside a transaction block.
--
-- Inside a block, a retriable error is retried by rolling back to the
-- statement's internal savepoint and re-running it on the same YB transaction
-- (on a new one after kAborted/kDeadlock), in every isolation level. Each
-- function below raises a retriable error on its first call only, keyed on a
-- sequence, so the retry runs once and then succeeds. The checks after each call assert that the failed attempt left
-- nothing behind: user id, GUC levels, cached plans, the transaction's
-- isolation level.
--
CREATE ROLE retry_alice;
CREATE ROLE retry_bob;
CREATE SEQUENCE retry_attempt;
GRANT USAGE ON SEQUENCE retry_attempt TO retry_alice, retry_bob;

-- kConflict (YB003) is retried inside a block.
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
CREATE FUNCTION retry_discard_plans() RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  IF nextval('retry_attempt') = 1 THEN
    EXECUTE 'DISCARD PLANS';
    RAISE EXCEPTION 'injected kConflict' USING ERRCODE = 'YB003';
  END IF;
  RETURN 1;
END $$;

-- kAborted (YB001) ends the YB transaction, so the retry runs the statement
-- on a new one. That is refused once an earlier statement of the block sent
-- output, since its work in the old YB transaction would be lost.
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

-- READ COMMITTED: the same statement retry.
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

DROP TABLE retry_t;
DROP FUNCTION retry_once(), retry_sd(), retry_set_role(), retry_discard_plans(), retry_aborted();
DROP SEQUENCE retry_attempt;
DROP ROLE retry_alice, retry_bob;
