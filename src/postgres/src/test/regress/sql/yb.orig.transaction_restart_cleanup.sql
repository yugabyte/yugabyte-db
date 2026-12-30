CREATE TABLE t (k INT PRIMARY KEY, v INT);
INSERT INTO t SELECT g, 0 FROM generate_series(1, 3) g;

--
-- Each function below raises a retryable error on its first call only, counted
-- with a sequence, so the statement that calls it is retried exactly once.
--

--
-- A transaction restart drops the portals the failed attempt opened. Here the
-- failed attempt leaves an open cursor with a fixed name, so the retry can
-- only open it again if the restart dropped it.
--
CREATE SEQUENCE open_cursor_calls;
CREATE FUNCTION open_cursor_fail_once() RETURNS int LANGUAGE plpgsql AS $$
DECLARE
  c refcursor := 'restart_c';
BEGIN
  OPEN c FOR SELECT k FROM t ORDER BY k;
  IF nextval('open_cursor_calls') = 1 THEN
    RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001';
  END IF;
  CLOSE c;
  RETURN 1;
END $$;

BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT open_cursor_fail_once();
COMMIT;
SELECT currval('open_cursor_calls');

--
-- A cursor held over from an earlier transaction does not block a transaction
-- restart, and the restart does not drop it.
--
CREATE SEQUENCE held_cursor_calls;
CREATE FUNCTION held_cursor_fail_once() RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  IF nextval('held_cursor_calls') = 1 THEN
    RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001';
  END IF;
  RETURN 1;
END $$;

BEGIN;
DECLARE h CURSOR WITH HOLD FOR SELECT k FROM t ORDER BY k;
COMMIT;
BEGIN ISOLATION LEVEL REPEATABLE READ;
UPDATE t SET v = v + held_cursor_fail_once() WHERE k = 1;
FETCH h;
COMMIT;
SELECT currval('held_cursor_calls');
FETCH h;
CLOSE h;

--
-- In READ COMMITTED, a conflict causes only the failed statement to be
-- retried, by rolling back to its savepoint. That keeps the cursor declared by
-- an earlier statement, so the retry is not refused.
--
CREATE SEQUENCE rc_cursor_calls;
CREATE FUNCTION rc_conflict_once() RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  IF nextval('rc_cursor_calls') = 1 THEN
    RAISE EXCEPTION 'injected kConflict' USING ERRCODE = 'YB003';
  END IF;
  RETURN 1;
END $$;

BEGIN ISOLATION LEVEL READ COMMITTED;
DECLARE c CURSOR FOR SELECT k FROM t ORDER BY k;
UPDATE t SET v = v + rc_conflict_once() WHERE k = 2;
FETCH c;
COMMIT;
SELECT currval('rc_cursor_calls');

--
-- PL/pgSQL keeps state for simple expressions for the duration of the transaction:
-- a resource owner that the restart frees, and plan references marked with the transaction's lxid.
-- The failed attempt changes search_path, which invalidates its expressions' cached plans,
-- so the retry has to re-plan them and take new references. DISCARD PLANS would also
-- invalidate them, but with transactional DDL it counts as a catalog change, so the
-- restart would be refused.
--
CREATE SEQUENCE plpgsql_calls;
CREATE FUNCTION plpgsql_fail_once() RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  IF nextval('plpgsql_calls') = 1 THEN
    PERFORM set_config('search_path', 'public, pg_catalog', true);
    RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001';
  END IF;
  RETURN 1;
END $$;

BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT plpgsql_fail_once();
COMMIT;
SELECT currval('plpgsql_calls');

--
-- A cursor declared earlier in the same pipeline is still open when a later
-- statement needs a transaction restart. The restart would drop it, so the
-- retry is refused. The function is marked stable because a volatile one would
-- advance the command counter, and a later statement in the pipeline is then
-- not retried at all.
--
CREATE SEQUENCE pipeline_calls;
CREATE FUNCTION pipeline_fail_once() RETURNS int LANGUAGE plpgsql STABLE AS $$
BEGIN
  IF nextval('pipeline_calls') = 1 THEN
    RAISE EXCEPTION 'injected kAborted' USING ERRCODE = 'YB001';
  END IF;
  RETURN 1;
END $$;

\startpipeline
BEGIN ISOLATION LEVEL REPEATABLE READ \bind \sendpipeline
DECLARE p CURSOR FOR SELECT k FROM t ORDER BY k \bind \sendpipeline
UPDATE t SET v = v + pipeline_fail_once() WHERE k = 3 \bind \sendpipeline
FETCH p \bind \sendpipeline
COMMIT \bind \sendpipeline
\endpipeline
ROLLBACK;
SELECT currval('pipeline_calls');

SELECT * FROM t ORDER BY k;
