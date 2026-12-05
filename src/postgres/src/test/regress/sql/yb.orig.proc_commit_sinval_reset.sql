-- #28008: a COMMIT inside a procedure or DO block can send more invalidation
-- messages than the node's shared queue holds (4096).  The backend then
-- resets its own read position, and the next transaction in the same CALL
-- reads that reset.  The writes after it must still succeed.
--
-- Each iteration drops and recreates ten 100-column temp tables, inserts a
-- row into t1 and commits.  From the second iteration on, the commit sends
-- the drop and create messages of all ten tables, which overflows the queue.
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

-- A table altered in one iteration is written in the next, naming the new
-- column.  The reset drops the ALTER's own messages, so the write needs the
-- in-place invalidation to see the new column in the catalog and to reload
-- the table's DocDB descriptor with the new schema version.  The write and the
-- ALTER commit separately: with transactional DDL off, an ALTER of a table
-- the same transaction wrote makes the CALL retry while the ALTER persists.
CREATE TABLE t2 (id int);
CREATE PROCEDURE alter_then_write(iterations int) LANGUAGE plpgsql AS $$
DECLARE cols text;
BEGIN
  SELECT string_agg(format('c%s int', g), ', ') INTO cols
    FROM generate_series(1, 100) g;
  FOR i IN 1..iterations LOOP
    IF i = 1 THEN
      INSERT INTO t2 (id) VALUES (i);
    ELSE
      EXECUTE format('INSERT INTO t2 (id, a%s) VALUES (%s, %s)', i - 1, i, i);
    END IF;
    COMMIT;
    FOR t IN 1..10 LOOP
      EXECUTE format('DROP TABLE IF EXISTS tmp%s', t);
      EXECUTE format('CREATE TEMP TABLE tmp%s (%s)', t, cols);
    END LOOP;
    EXECUTE format('ALTER TABLE t2 ADD COLUMN a%s int', i);
    COMMIT;
  END LOOP;
END $$;
CALL alter_then_write(4);
SELECT * FROM t2 ORDER BY id;
RESET client_min_messages;
