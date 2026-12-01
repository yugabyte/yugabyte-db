-- Rollback of CREATE TABLE
BEGIN;
SAVEPOINT a;
CREATE TABLE test_table (a INT);
ROLLBACK TO a;
SELECT * FROM test_table;
ROLLBACK;
SELECT * FROM test_table;

-- Rollback with ALTER TABLE (ADD and DROP COLUMN).
BEGIN;
CREATE TABLE test_table (a INT, b INT);
SAVEPOINT a;
ALTER TABLE test_table ADD COLUMN c TEXT;
SAVEPOINT b;
ALTER TABLE test_table ADD COLUMN d TEXT;
ALTER TABLE test_table DROP COLUMN b;
ROLLBACK TO b;
\d test_table
ROLLBACK TO a;
\d test_table
ROLLBACK;
\d test_table

-- Drop Table DDL + DML Rollback
BEGIN;
CREATE TABLE test_table (a INT, b INT);
INSERT INTO test_table VALUES (1, 2);
SAVEPOINT a;
INSERT INTO test_table (a, b) VALUES (3, 4);
DROP TABLE test_table;
ROLLBACK TO a;
\d test_table
ROLLBACK;

-- Rollback of CREATE INDEX
BEGIN;
CREATE TABLE test_table (a INT, b INT);
SAVEPOINT a;
CREATE INDEX ON test_table(a);
ROLLBACK TO a;
\di
ROLLBACK;

-- Rollback of DROP + CREATE TABLE with the same name works.
BEGIN;
CREATE TABLE test_table (a INT, b INT);
SAVEPOINT svpt;
DROP TABLE test_table;
CREATE TABLE test_table (a INT, c INT, d INT);
ROLLBACK TO SAVEPOINT svpt;
SELECT * FROM test_table;
ROLLBACK;

-- Rollback of TRUNCATE
BEGIN;
CREATE TABLE test_table (a INT, b INT);
INSERT INTO test_table VALUES (1, 1);
INSERT INTO test_table VALUES (2, 2);
INSERT INTO test_table VALUES (3, 3);
SELECT * FROM test_table ORDER BY a;
SAVEPOINT svpt;
TRUNCATE test_table;
SELECT * FROM test_table ORDER BY a;
ROLLBACK TO SAVEPOINT svpt;
SELECT * FROM test_table ORDER BY a;
ROLLBACK;

-- #28955: CREATE INDEX (separate DDL transaction) works when savepoint is enabled.
CREATE TABLE employees(id INT PRIMARY KEY, code VARCHAR(20) UNIQUE, department VARCHAR(50));
CREATE INDEX idx_department ON employees(department);
DROP TABLE employees;

-- #28956: Transaction doesn't self abort
CREATE TABLE projects (id INT PRIMARY KEY, project_name VARCHAR(100));
INSERT INTO projects (id, project_name) VALUES (101, 'Project Alpha');
BEGIN ISOLATION LEVEL REPEATABLE READ;
UPDATE projects SET project_name = 'Project Phoenix' WHERE id = 101;
SAVEPOINT sp_mixed;
CREATE TABLE project_logs (log_id INT, entry TEXT);
INSERT INTO project_logs VALUES (1, 'Initial log');
-- This will drop table project_logs but shouldn't abort the entire transaction.
ROLLBACK TO SAVEPOINT sp_mixed;
SELECT project_name FROM projects WHERE id = 101;
ROLLBACK;

-- #28957: Rollback to savepoint of ALTER TABLE should complete and not run forever
CREATE TABLE departments (
    dept_id INT PRIMARY KEY,
    dept_name VARCHAR(50)
);
CREATE TABLE employees (
    emp_id INT PRIMARY KEY,
    emp_name VARCHAR(50),
    department_id INT,
    FOREIGN KEY (department_id) REFERENCES departments(dept_id)
);
INSERT INTO departments VALUES (1, 'Engineering'), (2, 'Sales');
INSERT INTO employees VALUES (101, 'Alice', 1), (102, 'Bob', 2);
BEGIN;
SAVEPOINT sp_initial_state;
UPDATE employees SET department_id = 2 WHERE emp_name = 'Alice';
CREATE INDEX idx_emp_dept ON employees(department_id);
SAVEPOINT sp_after_index;
ALTER TABLE employees ADD COLUMN start_date DATE;
INSERT INTO employees (emp_id, emp_name, department_id, start_date) VALUES (103, 'Charlie', 1, '2025-10-15');
SAVEPOINT sp_after_alter;
TRUNCATE TABLE departments; -- This will fail
ROLLBACK TO SAVEPOINT sp_after_alter;
ROLLBACK TO SAVEPOINT sp_after_index;
ROLLBACK TO SAVEPOINT sp_initial_state;
COMMIT;

-- #29013: Savepoint rollback due to failure in first DDL statement of a
-- transaction block doesn't lead to a crash.
BEGIN;
SAVEPOINT sp_before_constraint_change;
ALTER TABLE employees DROP CONSTRAINT positive_salary;
COMMIT;

-- #29373: Transaction doesn't self abort when index deletion skipped due to base table deletion.
CREATE TABLE txn_self_abort_base (id INT PRIMARY KEY, val INT, category TEXT);
INSERT INTO txn_self_abort_base (id, val, category) SELECT i, i*10, 'A' FROM generate_series(1, 10) i;
CREATE MATERIALIZED VIEW txn_self_abort_mv AS SELECT id, val, category FROM txn_self_abort_base;
CREATE UNIQUE INDEX txn_self_abort_mv_idx ON txn_self_abort_mv (id);
INSERT INTO txn_self_abort_base (id, val, category) SELECT i, i*10, 'B' FROM generate_series(11, 20) i;
BEGIN ISOLATION LEVEL REPEATABLE READ;
SAVEPOINT s1_start;
REFRESH MATERIALIZED VIEW CONCURRENTLY txn_self_abort_mv;
SAVEPOINT s2_refreshed_concurrently;
INSERT INTO txn_self_abort_base (id, val, category) SELECT i, i*10, 'C' FROM generate_series(21, 30) i;
REFRESH MATERIALIZED VIEW txn_self_abort_mv;
SAVEPOINT s3_refreshed_normal;
DELETE FROM txn_self_abort_base WHERE category = 'A';
REFRESH MATERIALIZED VIEW CONCURRENTLY txn_self_abort_mv;
SAVEPOINT s4_refreshed_final;
INSERT INTO txn_self_abort_base (id, val, category) SELECT i, i*10, 'D' FROM generate_series(31, 40) i;
REFRESH MATERIALIZED VIEW txn_self_abort_mv;
-- This will drop and recreate txn_self_abort_mv_idx as part of table rewrite
-- but it shouldn't lead to self abort.
ROLLBACK TO SAVEPOINT s4_refreshed_final;
SELECT COUNT(*) FROM txn_self_abort_base;
ROLLBACK;

-- #29414
CREATE TABLE test_table (id INT PRIMARY KEY, val TEXT);
INSERT INTO test_table SELECT i, 'val' || i FROM generate_series(1, 1000) i;
BEGIN ISOLATION LEVEL REPEATABLE READ;
SAVEPOINT s1_start;
CREATE MATERIALIZED VIEW test_table_mv AS SELECT * FROM test_table;
SAVEPOINT s2_created_mv;
INSERT INTO test_table SELECT i, 'val' || i FROM generate_series(1001, 2000) i;
REFRESH MATERIALIZED VIEW test_table_mv;
SAVEPOINT s3_refreshed_mv;
CREATE INDEX test_table_idx_mv ON test_table_mv (val);
SELECT indexname FROM pg_indexes WHERE indexname = 'test_table_idx_mv';
ROLLBACK TO SAVEPOINT s3_refreshed_mv;
ROLLBACK;

-- #29538: No Schema version mismatch in case of ALTER TABLE
CREATE TABLE schema_version_mismatch_table (
    id INT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    val TEXT
);
BEGIN ISOLATION LEVEL REPEATABLE READ;
SAVEPOINT s1_start;
ALTER TABLE schema_version_mismatch_table ALTER COLUMN id RESTART WITH 100;
INSERT INTO schema_version_mismatch_table (val) VALUES ('c');
SELECT id FROM schema_version_mismatch_table WHERE val = 'c';
SAVEPOINT s2_restarted;
ALTER TABLE schema_version_mismatch_table ALTER COLUMN id DROP IDENTITY;
INSERT INTO schema_version_mismatch_table (id, val) VALUES (500, 'd');
ROLLBACK TO SAVEPOINT s2_restarted;
INSERT INTO schema_version_mismatch_table (val) VALUES ('e');
SELECT id FROM schema_version_mismatch_table WHERE val = 'e';
ROLLBACK TO SAVEPOINT s1_start;
INSERT INTO schema_version_mismatch_table (val) VALUES ('f');
SELECT id FROM schema_version_mismatch_table WHERE val = 'f';
ROLLBACK;

-- #29881
CREATE TABLE _33_s_1_data (id INT PRIMARY KEY);
CREATE TABLE _33_s_1_audit (
    log_id SERIAL PRIMARY KEY,
    data_id INT,
    notes TEXT
);
CREATE FUNCTION _33_func_audit() RETURNS TRIGGER AS $$
BEGIN
    INSERT INTO _33_s_1_audit (data_id, notes) VALUES (NEW.id, 'V1');
    RETURN NEW;
END;
$$ LANGUAGE plpgsql;
CREATE TRIGGER _33_trig_data
AFTER INSERT ON _33_s_1_data
FOR EACH ROW EXECUTE FUNCTION _33_func_audit();
CREATE PROCEDURE _33_sp_insert(val INT) LANGUAGE SQL AS $$
    INSERT INTO _33_s_1_data (id) VALUES (val);
$$;
CALL _33_sp_insert(1);
SELECT COUNT(*) FROM _33_s_1_audit WHERE notes = 'V1';
BEGIN;
SAVEPOINT s1_start;
CREATE OR REPLACE FUNCTION _33_func_audit() RETURNS TRIGGER AS $$
BEGIN
    INSERT INTO _33_s_1_audit (data_id, notes) VALUES (NEW.id, 'V2');
    RETURN NEW;
END;
$$ LANGUAGE plpgsql;
CREATE OR REPLACE PROCEDURE _33_sp_insert(val INT) LANGUAGE SQL AS $$
    INSERT INTO _33_s_1_data (id) VALUES (val * 100);
$$;
CALL _33_sp_insert(2);
SELECT COUNT(*) FROM _33_s_1_data WHERE id = 200;
SELECT COUNT(*) FROM _33_s_1_audit WHERE notes = 'V2';
SAVEPOINT s2_v2_created;
DROP TRIGGER _33_trig_data ON _33_s_1_data;
CALL _33_sp_insert(3);
SELECT COUNT(*) FROM _33_s_1_data WHERE id = 300;
SELECT COUNT(*) FROM _33_s_1_audit WHERE notes = 'V2';
ROLLBACK TO SAVEPOINT s2_v2_created;
SELECT COUNT(*) FROM pg_trigger WHERE tgname = '_33_trig_data';
CALL _33_sp_insert(4);
SELECT COUNT(*) FROM _33_s_1_audit WHERE notes = 'V2';
ROLLBACK TO SAVEPOINT s1_start;
SELECT COUNT(*) FROM _33_s_1_data WHERE id > 1;
SELECT COUNT(*) FROM _33_s_1_audit WHERE notes = 'V2';
CALL _33_sp_insert(5);
SELECT COUNT(*) FROM _33_s_1_data WHERE id = 5;
SELECT COUNT(*) FROM _33_s_1_audit WHERE notes = 'V1';
select * from _33_s_1_audit;
select * from _33_s_1_audit;
COMMIT;
SELECT id FROM _33_s_1_data ORDER BY id;
SELECT COUNT(*) FROM _33_s_1_audit WHERE notes = 'V1';
SELECT COUNT(*) FROM _33_s_1_audit WHERE notes = 'V2';

-- DROP TABLE is reverted correctly with ROLLBACK TO SAVEPOINT operation.
CREATE TABLE test_drop_table_with_savepoint (id INT PRIMARY KEY, val TEXT);
BEGIN;
INSERT INTO test_drop_table_with_savepoint VALUES (1, 'sample');
SAVEPOINT sp1;
DROP TABLE test_drop_table_with_savepoint;
SELECT * FROM test_drop_table_with_savepoint;
ROLLBACK TO SAVEPOINT sp1;
SELECT * FROM test_drop_table_with_savepoint;
DROP TABLE test_drop_table_with_savepoint;
SELECT * FROM test_drop_table_with_savepoint;
COMMIT;

-- More involved save point test case
CREATE OR REPLACE FUNCTION process_work1() RETURNS void AS $$
BEGIN
    CREATE TABLE users1 (first_name TEXT, last_name TEXT);
    CREATE TABLE audit_log1 (
        id INT PRIMARY KEY,
        msg TEXT
    );
    INSERT INTO users1 SELECT md5(random()::text), md5(random()::text) FROM
                         (SELECT * FROM generate_series(1,10000) AS id) AS id;
    INSERT INTO audit_log1 VALUES (1, 'Starting the main process...'); -- This is part of the main transaction.

    -- >>> PostgreSQL creates an internal SAVEPOINT here <<<
    BEGIN
        INSERT INTO audit_log1 VALUES (2, 'Processing a sub-task...');

        -- This next line will fail because of the primary key constraint (id=1 already exists)
        INSERT INTO audit_log1 VALUES (1, 'This will cause a unique_violation error!');

    EXCEPTION
        WHEN unique_violation THEN
            -- >>> PostgreSQL has already performed an internal ROLLBACK TO SAVEPOINT before this
            -- code runs <<<
            RAISE NOTICE 'Caught a duplicate key! The sub-task was rolled back.';
    END;
    -- >>> If the block had succeeded, an internal RELEASE SAVEPOINT would happen here <<<

    INSERT INTO audit_log1 VALUES (3, 'Main process finished.'); -- This runs because the error was handled.
END;
$$ LANGUAGE plpgsql;
-- Clear the table and run the function
SELECT process_work1();

-- Check the final state of the table
SELECT * FROM audit_log1 ORDER BY id;
SELECT COUNT(*) FROM users1;


-- create table users2 is outside begin exception block
-- insert into users2 is inside begin exception block
CREATE OR REPLACE FUNCTION process_work2() RETURNS void AS $$
BEGIN
    CREATE TABLE users2 (first_name TEXT, last_name TEXT);
    CREATE TABLE audit_log2 (
        id INT PRIMARY KEY,
        msg TEXT
    );
    INSERT INTO audit_log2 VALUES (1, 'Starting the main process...'); -- This is part of the main transaction.

    -- >>> PostgreSQL creates an internal SAVEPOINT here <<<
    BEGIN
        INSERT INTO users2 SELECT md5(random()::text), md5(random()::text) FROM
                             (SELECT * FROM generate_series(1,10000) AS id) AS id;
        INSERT INTO audit_log2 VALUES (2, 'Processing a sub-task...');

        -- This next line will fail because of the primary key constraint (id=1 already exists)
        INSERT INTO audit_log2 VALUES (1, 'This will cause a unique_violation error!');

    EXCEPTION
        WHEN unique_violation THEN
            -- >>> PostgreSQL has already performed an internal ROLLBACK TO SAVEPOINT before this
            -- code runs <<<
            RAISE NOTICE 'Caught a duplicate key! The sub-task was rolled back.';
    END;
    -- >>> If the block had succeeded, an internal RELEASE SAVEPOINT would happen here <<<

    INSERT INTO audit_log2 VALUES (3, 'Main process finished.'); -- This runs because the error was handled.
END;
$$ LANGUAGE plpgsql;
-- Clear the table and run the function
SELECT process_work2();

-- Check the final state of the table
SELECT * FROM audit_log2 ORDER BY id;
SELECT COUNT(*) FROM users2;

-- both create table users3 and insert into users3 are inside begin exception block
CREATE OR REPLACE FUNCTION process_work3() RETURNS void AS $$
BEGIN
    CREATE TABLE audit_log3 (
        id INT PRIMARY KEY,
        msg TEXT
    );
    INSERT INTO audit_log3 VALUES (1, 'Starting the main process...'); -- This is part of the main transaction.

    -- >>> PostgreSQL creates an internal SAVEPOINT here <<<
    BEGIN
        CREATE TABLE users3 (first_name TEXT, last_name TEXT);
        INSERT INTO users3 SELECT md5(random()::text), md5(random()::text) FROM
                             (SELECT * FROM generate_series(1,10000) AS id) AS id;
        INSERT INTO audit_log3 VALUES (2, 'Processing a sub-task...');

        -- This next line will fail because of the primary key constraint (id=1 already exists)
        INSERT INTO audit_log3 VALUES (1, 'This will cause a unique_violation error!');

    EXCEPTION
        WHEN unique_violation THEN
            -- >>> PostgreSQL has already performed an internal ROLLBACK TO SAVEPOINT before this
            -- code runs <<<
            RAISE NOTICE 'Caught a duplicate key! The sub-task was rolled back.';
    END;
    -- >>> If the block had succeeded, an internal RELEASE SAVEPOINT would happen here <<<

    INSERT INTO audit_log3 VALUES (3, 'Main process finished.'); -- This runs because the error was handled.
END;
$$ LANGUAGE plpgsql;
-- Clear the table and run the function
SELECT process_work3();

-- Check the final state of the table
SELECT * FROM audit_log3 ORDER BY id;
SELECT COUNT(*) FROM users3;

-- #34485: a function replaced after a savepoint must run its old definition
-- after ROLLBACK TO.
BEGIN;
CREATE OR REPLACE FUNCTION f_34485_a() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN 401; END $$;
SELECT f_34485_a();
SAVEPOINT sp1;
CREATE OR REPLACE FUNCTION f_34485_a() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN 402; END $$;
SELECT f_34485_a();
ROLLBACK TO SAVEPOINT sp1;
SELECT f_34485_a();
ROLLBACK;

-- Same, with the function created before the transaction.
CREATE FUNCTION f_34485_b() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN 401; END $$;
CREATE FUNCTION f_34485_b_other() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN 1; END $$;
SELECT f_34485_b();
BEGIN;
SAVEPOINT sp1;
CREATE OR REPLACE FUNCTION f_34485_b() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN 402; END $$;
CREATE OR REPLACE FUNCTION f_34485_b_other() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN 2; END $$;
SELECT f_34485_b();
ROLLBACK TO SAVEPOINT sp1;
SELECT f_34485_b();
ROLLBACK;
SELECT f_34485_b();

-- Same, with the replacement undone by an exception block instead of
-- ROLLBACK TO.
BEGIN;
DO $d$
BEGIN
  CREATE OR REPLACE FUNCTION f_34485_b() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN 403; END $$;
  RAISE NOTICE 'inside block: %', f_34485_b();
  RAISE EXCEPTION 'undo';
EXCEPTION WHEN raise_exception THEN
  RAISE NOTICE 'after block: %', f_34485_b();
END $d$;
SELECT f_34485_b();
ROLLBACK;

-- Same, with the replacement undone by aborting the whole transaction.
BEGIN;
CREATE OR REPLACE FUNCTION f_34485_b() RETURNS int LANGUAGE plpgsql AS $$ BEGIN RETURN 404; END $$;
SELECT f_34485_b();
ROLLBACK;
SELECT f_34485_b();

-- Rolling back a subtransaction that created a temp table removes the table
-- and its file.  Temp DDL that writes no tuples assigns no PG xid, so this
-- must not depend on one.
-- ROLLBACK TO a savepoint
BEGIN;
SAVEPOINT a;
CREATE TEMP TABLE sp_t (k int);
SELECT pg_relation_filepath('sp_t') AS sp_path \gset
SELECT (pg_stat_file(:'sp_path', true)).size IS NOT NULL AS file_exists;
ROLLBACK TO a;
COMMIT;
SELECT to_regclass('pg_temp.sp_t') IS NULL AS table_gone,
       (pg_stat_file(:'sp_path', true)).size IS NULL AS file_removed;

-- PL/pgSQL exception block
DO $$
BEGIN
  CREATE TEMP TABLE exc_t (k int);
  INSERT INTO exc_t VALUES (1);
  RAISE EXCEPTION 'boom';
EXCEPTION WHEN others THEN
  NULL;
END $$;
SELECT to_regclass('pg_temp.exc_t') IS NULL AS table_gone;
CREATE TEMP TABLE exc_t (k int);
INSERT INTO exc_t VALUES (2);
SELECT * FROM exc_t;
DROP TABLE exc_t;

-- #39406: ROLLBACK TO SAVEPOINT over a DDL that alters the DocDB table outside
-- ALTER TABLE's own path (a rename, SET SCHEMA, creating a partition next to
-- a default partition, or a column dropped with its type) must invalidate the
-- table cache entry. The FOR ALL TABLES publication, created in this session,
-- makes it process a relcache-wide invalidation, after which it no longer
-- drops a table cache entry when it processes that table's relcache
-- invalidation.
CREATE TABLE t_39406 (k int PRIMARY KEY, a int);
CREATE SCHEMA s_39406;
CREATE TYPE ty_39406 AS (x int);
CREATE TABLE td_39406 (k int PRIMARY KEY, c ty_39406, v int);
CREATE TABLE tp_39406 (k int, v int) PARTITION BY RANGE (k);
CREATE TABLE tp_39406_def PARTITION OF tp_39406 DEFAULT;
CREATE PUBLICATION pub_39406 FOR ALL TABLES;
BEGIN;
SAVEPOINT s1;
ALTER TABLE t_39406 RENAME COLUMN a TO a2;
INSERT INTO t_39406 VALUES (1, 1);
ROLLBACK TO SAVEPOINT s1;
INSERT INTO t_39406 VALUES (2, 2);
COMMIT;
BEGIN;
SAVEPOINT s1;
ALTER TABLE t_39406 RENAME TO t2_39406;
INSERT INTO t2_39406 VALUES (3, 3);
ROLLBACK TO SAVEPOINT s1;
UPDATE t_39406 SET a = 20 WHERE k = 2;
COMMIT;
BEGIN;
SAVEPOINT s1;
ALTER TABLE t_39406 SET SCHEMA s_39406;
INSERT INTO s_39406.t_39406 VALUES (4, 4);
ROLLBACK TO SAVEPOINT s1;
INSERT INTO t_39406 VALUES (5, 5);
COMMIT;
SELECT * FROM t_39406 ORDER BY k;
BEGIN;
SAVEPOINT s1;
CREATE TABLE tp_39406_1 PARTITION OF tp_39406 FOR VALUES FROM (0) TO (10);
INSERT INTO tp_39406 VALUES (100, 1);
ROLLBACK TO SAVEPOINT s1;
INSERT INTO tp_39406 VALUES (5, 1);
COMMIT;
SELECT tableoid::regclass, * FROM tp_39406 ORDER BY k;
BEGIN;
SAVEPOINT s1;
DROP TYPE ty_39406 CASCADE;
INSERT INTO td_39406 VALUES (1, 1);
ROLLBACK TO SAVEPOINT s1;
INSERT INTO td_39406 VALUES (2, ROW(2), 2);
COMMIT;
SELECT * FROM td_39406 ORDER BY k;
DROP PUBLICATION pub_39406;
