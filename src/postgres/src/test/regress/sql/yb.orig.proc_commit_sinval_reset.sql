-- #28008: a COMMIT inside a procedure or DO block could send more invalidation
-- messages than the node's shared queue holds (4096).  The queue then reset
-- the sending backend, and the next transaction in the same CALL sent DocDB
-- requests with catalog version 0, which failed.  YSQL no longer writes to
-- the queue.
--
-- Each iteration drops and recreates ten 100-column temp tables, inserts a
-- row into t1 and commits.  From the second iteration on, each commit produces
-- the drop and create messages of all ten tables, more than the queue holds.
-- The test asserts that every iteration commits.  It needs object locking
-- off: with it on, the tserver does not check the catalog version.
CREATE TABLE t1 (id serial PRIMARY KEY, v int);

CREATE PROCEDURE recreate_temp_tables(iterations int) LANGUAGE plpgsql AS $$
DECLARE cols text;
BEGIN
  SELECT string_agg(format('c%s int', g), ', ') INTO cols
    FROM generate_series(1, 100) g;
  FOR i IN 1..iterations LOOP
    FOR t IN 1..10 LOOP
      EXECUTE format('DROP TABLE IF EXISTS tmp%s', t);
      EXECUTE format('CREATE TEMP TABLE tmp%s (%s)', t, cols);
    END LOOP;
    INSERT INTO t1 (v) VALUES (i);
    COMMIT;
  END LOOP;
END $$;

SET client_min_messages = warning;
CALL recreate_temp_tables(4);
SELECT v FROM t1 ORDER BY v;

-- The same loop in a DO block.
TRUNCATE t1;
DO $$
DECLARE cols text;
BEGIN
  SELECT string_agg(format('c%s int', g), ', ') INTO cols
    FROM generate_series(1, 100) g;
  FOR i IN 1..4 LOOP
    FOR t IN 1..10 LOOP
      EXECUTE format('DROP TABLE IF EXISTS tmp%s', t);
      EXECUTE format('CREATE TEMP TABLE tmp%s (%s)', t, cols);
    END LOOP;
    INSERT INTO t1 (v) VALUES (i);
    COMMIT;
  END LOOP;
END $$;
SELECT v FROM t1 ORDER BY v;
RESET client_min_messages;
