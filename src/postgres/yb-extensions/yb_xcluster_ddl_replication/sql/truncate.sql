CALL TEST_reset();
SELECT yb_xcluster_ddl_replication.get_replication_role();

CREATE TEMP TABLE temp_foo(i int PRIMARY KEY);
CREATE TABLE foo(i int PRIMARY KEY);
TRUNCATE foo, temp_foo;  -- should fail
TRUNCATE foo;
TRUNCATE temp_foo;

SELECT yb_data FROM public.TEST_filtered_ddl_queue() ORDER BY ddl_end_time;

-- The target skips TRUNCATE triggers, so a DDL inside one is rejected.
CREATE VIEW v AS SELECT 1;
CREATE FUNCTION drop_v() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  DROP VIEW v;
  RETURN NULL;
END $$;
CREATE TRIGGER drop_v_trigger BEFORE TRUNCATE ON foo
  FOR EACH STATEMENT EXECUTE FUNCTION drop_v();
TRUNCATE foo;  -- should fail
CREATE OR REPLACE TRIGGER drop_v_trigger AFTER TRUNCATE ON foo
  FOR EACH STATEMENT EXECUTE FUNCTION drop_v();
TRUNCATE foo;  -- should fail

DROP TABLE temp_foo;
