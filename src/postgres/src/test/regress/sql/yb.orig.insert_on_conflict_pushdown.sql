--
-- INSERT ... ON CONFLICT pushdown
--
-- For eligible single-row inserts, DocDB resolves the conflict as part of the
-- write and avoids a separate conflict-check read.  For DO UPDATE, the same
-- write also applies the SET list to the conflicting row.  Most tests below
-- check the path using the storage read count:
--   pushdown: no storage reads
--   fallback: one or more storage reads
--
-- ioc_plan() checks the path with EXPLAIN, without running the statement.
-- Keep this test independent of yb_insert_on_conflict_read_batch_size because
-- it runs as part of the existing INSERT ON CONFLICT schedule.
-- DO NOTHING and DO UPDATE pushdown are enabled for the whole file.  Sections
-- that exercise the fallback path turn the switch off and back on.

-- Execute cmd and identify the path from its storage read count.
CREATE FUNCTION ioc_pushdown(cmd text) RETURNS text
  LANGUAGE plpgsql AS $$
DECLARE
  ln text;
  reads int := 0;
BEGIN
  FOR ln IN EXECUTE 'EXPLAIN (ANALYZE, DIST, COSTS OFF, TIMING OFF) ' || cmd
  LOOP
    ln := btrim(ln);
    IF ln LIKE 'Storage Read Requests:%' THEN
      reads := btrim(split_part(ln, ':', 2))::int;
    END IF;
  END LOOP;
  RETURN CASE WHEN reads = 0 THEN 'pushdown' ELSE 'fallback' END;
END;
$$;

-- Return the affected-row count: 1 for an insert and 0 for a skipped row.
CREATE FUNCTION ins_count(cmd text) RETURNS bigint
  LANGUAGE plpgsql AS $$
DECLARE
  n bigint;
BEGIN
  EXECUTE cmd;
  GET DIAGNOSTICS n = ROW_COUNT;
  RETURN n;
END;
$$;

-- Check the plan without executing cmd.  This is needed for tables where neither
-- path issues a storage read, such as a table without an index.
CREATE FUNCTION ioc_plan(cmd text) RETURNS text
  LANGUAGE plpgsql AS $$
DECLARE
  ln text;
BEGIN
  FOR ln IN EXECUTE 'EXPLAIN (COSTS OFF) ' || cmd
  LOOP
    IF btrim(ln) LIKE 'Conflict Resolution Pushdown:%' THEN
      RETURN 'pushdown';
    END IF;
  END LOOP;
  RETURN 'fallback';
END;
$$;

-- Return the inserted and conflicting tuple counts reported by EXPLAIN ANALYZE.
CREATE FUNCTION ioc_tuples(cmd text) RETURNS text
  LANGUAGE plpgsql AS $$
DECLARE
  ln text;
  ins text := 'none';
  conf text := 'none';
BEGIN
  FOR ln IN EXECUTE 'EXPLAIN (ANALYZE, COSTS OFF, TIMING OFF) ' || cmd
  LOOP
    ln := btrim(ln);
    IF ln LIKE 'Tuples Inserted:%' THEN
      ins := btrim(split_part(ln, ':', 2));
    ELSIF ln LIKE 'Conflicting Tuples:%' THEN
      conf := btrim(split_part(ln, ':', 2));
    END IF;
  END LOOP;
  RETURN format('inserted=%s conflicting=%s', ins, conf);
END;
$$;

-- Execute cmd and return the transaction type reported by EXPLAIN ANALYZE.
CREATE FUNCTION ioc_txn(cmd text) RETURNS text
  LANGUAGE plpgsql AS $$
DECLARE
  ln text;
BEGIN
  FOR ln IN EXECUTE 'EXPLAIN (ANALYZE, DIST, COSTS OFF, TIMING OFF) ' || cmd
  LOOP
    IF btrim(ln) LIKE 'Transaction: Fast Path%' THEN
      RETURN 'fast_path';
    END IF;
  END LOOP;
  RETURN 'distributed';
END;
$$;

SET yb_enable_ioc_do_nothing_pushdown = on;
SET yb_enable_ioc_do_update_pushdown = on;

--- Basic
CREATE TABLE pd_basic (id int PRIMARY KEY, val int);
INSERT INTO pd_basic VALUES (1, 10);

-- Disabling the feature uses the regular ON CONFLICT path.
SET yb_enable_ioc_do_nothing_pushdown = off;
SELECT ioc_pushdown($$INSERT INTO pd_basic VALUES (1, 999) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_basic ORDER BY id;

SET yb_enable_ioc_do_nothing_pushdown = on;
-- Insert a new row.
SELECT ioc_pushdown($$INSERT INTO pd_basic VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_basic ORDER BY id;
-- Skip a conflicting row.
SELECT ioc_pushdown($$INSERT INTO pd_basic VALUES (1, 999) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_basic ORDER BY id;

-- Check the affected-row count for an insert and a skip.
SELECT ins_count($$INSERT INTO pd_basic VALUES (3, 30) ON CONFLICT (id) DO NOTHING$$) AS n;  -- 1
SELECT ins_count($$INSERT INTO pd_basic VALUES (3, 31) ON CONFLICT (id) DO NOTHING$$) AS n;  -- 0
SELECT * FROM pd_basic ORDER BY id;

--- Arbiter and primary key variants

-- Bare DO NOTHING uses the primary key as the arbiter.
SELECT ioc_pushdown($$INSERT INTO pd_basic VALUES (1, 111) ON CONFLICT DO NOTHING$$);

-- Explicit primary key column.
SELECT ioc_pushdown($$INSERT INTO pd_basic VALUES (1, 111) ON CONFLICT (id) DO NOTHING$$);

-- Primary key constraint name.
SELECT ioc_pushdown($$INSERT INTO pd_basic VALUES (1, 111) ON CONFLICT ON CONSTRAINT pd_basic_pkey DO NOTHING$$);

-- Composite primary key.
CREATE TABLE pd_comp_pk (id int, id2 int, val int, PRIMARY KEY (id, id2));
INSERT INTO pd_comp_pk VALUES (1, 1, 100);
SELECT ioc_pushdown($$INSERT INTO pd_comp_pk VALUES (1, 1, 999) ON CONFLICT (id, id2) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_comp_pk VALUES (1, 2, 200) ON CONFLICT (id, id2) DO NOTHING$$);
SELECT * FROM pd_comp_pk ORDER BY id, id2;

-- Range primary key.
CREATE TABLE pd_range_pk (id int, val int, PRIMARY KEY (id ASC));
INSERT INTO pd_range_pk VALUES (1, 10);
SELECT ioc_pushdown($$INSERT INTO pd_range_pk VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_range_pk VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_range_pk ORDER BY id;

-- Tablegroup in a non-colocated database.
CREATE TABLEGROUP pd_tg;
CREATE TABLE pd_tg_tab (id int PRIMARY KEY, val int) TABLEGROUP pd_tg;
INSERT INTO pd_tg_tab VALUES (1, 10);
SELECT ioc_pushdown($$INSERT INTO pd_tg_tab VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_tg_tab VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_tg_tab ORDER BY id;

--- Row shapes

-- Dropped column.
CREATE TABLE pd_drop_col (id int PRIMARY KEY, drop_me int, val int);
ALTER TABLE pd_drop_col DROP COLUMN drop_me;
INSERT INTO pd_drop_col VALUES (1, 10);
SELECT ioc_pushdown($$INSERT INTO pd_drop_col VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_drop_col VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_drop_col ORDER BY id;

-- Single-row INSERT ... SELECT without a FROM clause.
CREATE TABLE pd_ins_select (id int PRIMARY KEY, val int);
INSERT INTO pd_ins_select VALUES (1, 10);
SELECT ioc_pushdown($$INSERT INTO pd_ins_select SELECT 2, 20 ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_ins_select SELECT 1, 99 ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_ins_select ORDER BY id;

--- Unsupported cases

-- Secondary index.
CREATE TABLE pd_sec_idx (id int PRIMARY KEY, val int);
CREATE INDEX ON pd_sec_idx (val);
INSERT INTO pd_sec_idx VALUES (1, 10);
SELECT ioc_pushdown($$INSERT INTO pd_sec_idx VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_sec_idx VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_sec_idx ORDER BY id;

-- Secondary unique index as arbiter.
CREATE TABLE pd_uni_arb (id int PRIMARY KEY, val int UNIQUE);
INSERT INTO pd_uni_arb VALUES (1, 10);
SELECT ioc_pushdown($$INSERT INTO pd_uni_arb VALUES (2, 10) ON CONFLICT (val) DO NOTHING$$);
SELECT * FROM pd_uni_arb ORDER BY id;

-- Primary key as arbiter on a table with another unique index.
SELECT ioc_pushdown($$INSERT INTO pd_uni_arb VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_uni_arb ORDER BY id;

-- Table without a primary key.  Use the plan because neither path issues a
-- storage read.
CREATE TABLE pd_no_pk (id int, val int);
INSERT INTO pd_no_pk VALUES (1, 10);
SELECT ioc_plan($$INSERT INTO pd_no_pk VALUES (1, 10) ON CONFLICT DO NOTHING$$);
INSERT INTO pd_no_pk VALUES (1, 10) ON CONFLICT DO NOTHING;
SELECT * FROM pd_no_pk ORDER BY id, val;

-- Multi-row VALUES.
CREATE TABLE pd_multi_row (id int PRIMARY KEY, val int);
INSERT INTO pd_multi_row VALUES (1, 10);
SELECT ioc_pushdown($$INSERT INTO pd_multi_row VALUES (1, 99), (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_multi_row ORDER BY id;

-- INSERT ... SELECT from a table.
CREATE TABLE pd_scan_src (id int, val int);
INSERT INTO pd_scan_src VALUES (2, 20);
CREATE TABLE pd_scan (id int PRIMARY KEY, val int);
INSERT INTO pd_scan VALUES (1, 10);
SELECT ioc_pushdown($$INSERT INTO pd_scan SELECT id, val FROM pd_scan_src ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_scan ORDER BY id;

-- Partitioned table.
CREATE TABLE pd_part (id int, val int, PRIMARY KEY (id)) PARTITION BY RANGE (id);
CREATE TABLE pd_part_lo PARTITION OF pd_part FOR VALUES FROM (0) TO (10);
CREATE TABLE pd_part_hi PARTITION OF pd_part FOR VALUES FROM (10) TO (20);
INSERT INTO pd_part VALUES (1, 10), (11, 110);
SELECT ioc_pushdown($$INSERT INTO pd_part VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_part VALUES (5, 50) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_part ORDER BY id;

-- Secondary index on a leaf partition.
CREATE INDEX ON pd_part_lo (val);
INSERT INTO pd_part VALUES (2, 20) ON CONFLICT (id) DO NOTHING;
SELECT ioc_pushdown($$INSERT INTO pd_part VALUES (2, 999) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_part_lo WHERE val = 20 ORDER BY id;
SELECT * FROM pd_part ORDER BY id;

-- BEFORE ROW trigger.
CREATE TABLE pd_bef_trig (id int PRIMARY KEY, val int);
CREATE FUNCTION pd_bef_trig_fn() RETURNS trigger LANGUAGE plpgsql AS
  $$ BEGIN RETURN NEW; END; $$;
CREATE TRIGGER pd_bef_trig_bi BEFORE INSERT ON pd_bef_trig FOR EACH ROW EXECUTE FUNCTION pd_bef_trig_fn();
INSERT INTO pd_bef_trig VALUES (1, 10);
SELECT ioc_pushdown($$INSERT INTO pd_bef_trig VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_bef_trig VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_bef_trig ORDER BY id;

-- AFTER ROW trigger.
CREATE TABLE pd_aft_trig (id int PRIMARY KEY, val int);
CREATE TABLE pd_aft_trig_log (id int);
CREATE FUNCTION pd_aft_trig_fn() RETURNS trigger LANGUAGE plpgsql AS
  $$ BEGIN INSERT INTO pd_aft_trig_log VALUES (NEW.id); RETURN NULL; END; $$;
CREATE TRIGGER pd_aft_trig_ai AFTER INSERT ON pd_aft_trig FOR EACH ROW EXECUTE FUNCTION pd_aft_trig_fn();
INSERT INTO pd_aft_trig VALUES (1, 10);
SELECT ioc_pushdown($$INSERT INTO pd_aft_trig VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_aft_trig VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_aft_trig ORDER BY id;
SELECT * FROM pd_aft_trig_log ORDER BY id;

-- Temporary table.  Use the plan because this table does not issue storage
-- requests.
CREATE TEMP TABLE pd_temp (id int PRIMARY KEY, val int);
INSERT INTO pd_temp VALUES (1, 10);
SELECT ioc_plan($$INSERT INTO pd_temp VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
INSERT INTO pd_temp VALUES (1, 99) ON CONFLICT (id) DO NOTHING;
INSERT INTO pd_temp VALUES (2, 20) ON CONFLICT (id) DO NOTHING;
SELECT * FROM pd_temp ORDER BY id;

-- An auto-updatable view is rewritten to target its base table, allowing
-- pushdown.
CREATE TABLE pd_view_base (id int PRIMARY KEY, val int);
CREATE VIEW pd_view AS SELECT * FROM pd_view_base;
INSERT INTO pd_view_base VALUES (1, 10);
SELECT ioc_pushdown($$INSERT INTO pd_view VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_view VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_view_base ORDER BY id;

-- A view with an INSTEAD OF INSERT trigger remains the target, so pushdown
-- falls back.  Use the plan because the trigger body issues storage requests.
-- An arbiter cannot be inferred on a view, so use bare DO NOTHING.  ExecInsert
-- returns after firing the trigger, so duplicate handling happens in the
-- trigger body.
CREATE TABLE pd_view_trig_base (id int PRIMARY KEY, val int);
CREATE VIEW pd_view_trig AS SELECT * FROM pd_view_trig_base;
CREATE FUNCTION pd_view_trig_fn() RETURNS trigger LANGUAGE plpgsql AS
  $$ BEGIN INSERT INTO pd_view_trig_base VALUES (NEW.id, NEW.val)
       ON CONFLICT DO NOTHING; RETURN NEW; END; $$;
CREATE TRIGGER pd_view_trig_ii INSTEAD OF INSERT ON pd_view_trig
  FOR EACH ROW EXECUTE FUNCTION pd_view_trig_fn();
INSERT INTO pd_view_trig_base VALUES (1, 10);
SELECT ioc_plan($$INSERT INTO pd_view_trig VALUES (1, 99) ON CONFLICT DO NOTHING$$);
INSERT INTO pd_view_trig VALUES (1, 99) ON CONFLICT DO NOTHING;
INSERT INTO pd_view_trig VALUES (2, 20) ON CONFLICT DO NOTHING;
SELECT * FROM pd_view_trig_base ORDER BY id;

--- Prepared statements

-- Adding an index invalidates the cached plan and disables pushdown.
CREATE TABLE pd_prep_ddl (id int PRIMARY KEY, val int);
INSERT INTO pd_prep_ddl VALUES (1, 10);
PREPARE pd_prep_ddl_p (int, int) AS INSERT INTO pd_prep_ddl VALUES ($1, $2) ON CONFLICT (id) DO NOTHING;
-- Execute enough times to select a generic plan.
EXECUTE pd_prep_ddl_p (2, 20);
EXECUTE pd_prep_ddl_p (3, 30);
EXECUTE pd_prep_ddl_p (4, 40);
EXECUTE pd_prep_ddl_p (5, 50);
EXECUTE pd_prep_ddl_p (6, 60);
SELECT ioc_pushdown($$EXECUTE pd_prep_ddl_p (1, 99)$$);
CREATE INDEX pd_prep_ddl_val_idx ON pd_prep_ddl (val);
SELECT ioc_pushdown($$EXECUTE pd_prep_ddl_p (1, 99)$$);
EXECUTE pd_prep_ddl_p (7, 70);
SELECT * FROM pd_prep_ddl WHERE val = 70 ORDER BY id;
SELECT * FROM pd_prep_ddl WHERE val = 99;
SELECT * FROM pd_prep_ddl ORDER BY id;

-- Data-modifying CTE.
CREATE TABLE pd_wcte (id int PRIMARY KEY, val int);
CREATE TABLE pd_wcte_log (id int);
INSERT INTO pd_wcte VALUES (1, 10);
SELECT ioc_pushdown($$WITH w AS (INSERT INTO pd_wcte_log VALUES (2) RETURNING id)
  INSERT INTO pd_wcte SELECT id, 20 FROM w ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_wcte ORDER BY id;
SELECT * FROM pd_wcte_log ORDER BY id;

-- Upsert mode does not change DO NOTHING.
SET yb_enable_upsert_mode = on;
CREATE TABLE pd_upsert (id int PRIMARY KEY, val int);
INSERT INTO pd_upsert VALUES (1, 10);
SELECT ioc_pushdown($$INSERT INTO pd_upsert VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_upsert VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_upsert ORDER BY id;
RESET yb_enable_upsert_mode;

--- GUC changes with a cached plan

-- The GUC is checked for every execution of a prepared statement.
CREATE TABLE pd_prep_guc (id int PRIMARY KEY, val int);
INSERT INTO pd_prep_guc VALUES (1, 10);
PREPARE pd_prep_guc_p (int, int) AS INSERT INTO pd_prep_guc VALUES ($1, $2) ON CONFLICT (id) DO NOTHING;
EXECUTE pd_prep_guc_p (2, 20);
EXECUTE pd_prep_guc_p (3, 30);
EXECUTE pd_prep_guc_p (4, 40);
EXECUTE pd_prep_guc_p (5, 50);
EXECUTE pd_prep_guc_p (6, 60);
SELECT ioc_plan($$EXECUTE pd_prep_guc_p (1, 99)$$);
SELECT ioc_pushdown($$EXECUTE pd_prep_guc_p (1, 99)$$);
EXECUTE pd_prep_guc_p (7, 70);
SET yb_enable_ioc_do_nothing_pushdown = off;
SELECT ioc_plan($$EXECUTE pd_prep_guc_p (1, 99)$$);
SELECT ioc_pushdown($$EXECUTE pd_prep_guc_p (1, 99)$$);
EXECUTE pd_prep_guc_p (8, 80);
SET yb_enable_ioc_do_nothing_pushdown = on;
SELECT ioc_plan($$EXECUTE pd_prep_guc_p (1, 99)$$);
EXECUTE pd_prep_guc_p (9, 90);
SELECT * FROM pd_prep_guc ORDER BY id;
DEALLOCATE pd_prep_guc_p;

--- Transaction blocks
CREATE TABLE pd_txn (id int PRIMARY KEY, val int);
INSERT INTO pd_txn VALUES (1, 10);
SELECT ioc_plan($$INSERT INTO pd_txn VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_plan($$INSERT INTO pd_txn VALUES (2, 20) ON CONFLICT (id) DO NOTHING RETURNING id, val$$);
SELECT ins_count($$INSERT INTO pd_txn VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$) AS n;  -- 0
SELECT ins_count($$INSERT INTO pd_txn VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$) AS n;  -- 1

--- Read batching
-- Set the batch size explicitly because this test runs under several batch-size
-- configurations.
SET yb_insert_on_conflict_read_batch_size = 2;
CREATE TABLE pd_batch (id int PRIMARY KEY, val int);
INSERT INTO pd_batch VALUES (1, 10);
-- Single-row inserts use pushdown.
SELECT ioc_pushdown($$INSERT INTO pd_batch VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_batch VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
-- Multi-row inserts use the batched fallback path.
SELECT ioc_plan($$INSERT INTO pd_batch VALUES (2, 99), (3, 30), (4, 40) ON CONFLICT (id) DO NOTHING$$);
SELECT ins_count($$INSERT INTO pd_batch VALUES (2, 99), (3, 30), (4, 40) ON CONFLICT (id) DO NOTHING$$) AS n;  -- 2
SELECT * FROM pd_batch ORDER BY id;
RESET yb_insert_on_conflict_read_batch_size;

--- Tuple accounting

-- RETURNING uses the locally generated row, including default and generated
-- values.
CREATE TABLE pd_tup_def (id int PRIMARY KEY, val int DEFAULT 42,
                 val_dbl int GENERATED ALWAYS AS (val * 2) STORED);
INSERT INTO pd_tup_def (id, val) VALUES (1, 10);
INSERT INTO pd_tup_def (id) VALUES (2) ON CONFLICT (id) DO NOTHING RETURNING *;
INSERT INTO pd_tup_def (id) VALUES (2) ON CONFLICT (id) DO NOTHING RETURNING *;
SELECT * FROM pd_tup_def ORDER BY id;

-- Tuple counts for an insert and a skip.
CREATE TABLE pd_tup_cnt (id int PRIMARY KEY, val int);
INSERT INTO pd_tup_cnt VALUES (1, 10);
SELECT ioc_tuples($$INSERT INTO pd_tup_cnt VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_tuples($$INSERT INTO pd_tup_cnt VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_tup_cnt ORDER BY id;

-- Source produces no rows.
CREATE TABLE pd_empty_src (id int PRIMARY KEY, val int);
SELECT ioc_plan($$INSERT INTO pd_empty_src SELECT 1, 10 WHERE false ON CONFLICT (id) DO NOTHING$$);
SELECT ins_count($$INSERT INTO pd_empty_src SELECT 1, 10 WHERE false ON CONFLICT (id) DO NOTHING$$) AS n;  -- 0
INSERT INTO pd_empty_src SELECT 1, 10 WHERE false ON CONFLICT (id) DO NOTHING RETURNING *;
SELECT count(*) FROM pd_empty_src;

--- Checks before pushdown

-- NULL primary key.
CREATE TABLE pd_null_pk (id int PRIMARY KEY, val int);
INSERT INTO pd_null_pk VALUES (1, 10);
INSERT INTO pd_null_pk VALUES (NULL, 1) ON CONFLICT (id) DO NOTHING;
SELECT * FROM pd_null_pk ORDER BY id;

-- Row-level security policy.
CREATE TABLE pd_rls (id int PRIMARY KEY, val int);
INSERT INTO pd_rls VALUES (1, 10);
ALTER TABLE pd_rls ENABLE ROW LEVEL SECURITY;
CREATE POLICY pd_rls_policy ON pd_rls FOR ALL USING (true) WITH CHECK (val > 0);
CREATE USER pd_rls_user;
GRANT SELECT, INSERT ON pd_rls TO pd_rls_user;
SET ROLE pd_rls_user;
SELECT ioc_plan($$INSERT INTO pd_rls VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
INSERT INTO pd_rls VALUES (2, 0) ON CONFLICT (id) DO NOTHING;   -- policy violation
INSERT INTO pd_rls VALUES (1, 0) ON CONFLICT (id) DO NOTHING;   -- policy violation on a conflicting key
INSERT INTO pd_rls VALUES (2, 20) ON CONFLICT (id) DO NOTHING;  -- allowed, inserted
INSERT INTO pd_rls VALUES (1, 99) ON CONFLICT (id) DO NOTHING;  -- allowed, skipped
RESET ROLE;
SELECT * FROM pd_rls ORDER BY id;
REVOKE ALL ON pd_rls FROM pd_rls_user;
DROP USER pd_rls_user;

--- Fast path
-- An eligible autocommit insert can use a single-shard transaction.
CREATE TABLE pd_fast (id int PRIMARY KEY, val int);
INSERT INTO pd_fast VALUES (1, 10);

-- Control case.
SELECT ioc_txn($$INSERT INTO pd_fast VALUES (100, 100)$$);

-- Insert a new row.
SELECT ioc_txn($$INSERT INTO pd_fast VALUES (2, 20) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_fast WHERE id = 2;

-- Skip a conflicting row.
SELECT ioc_txn($$INSERT INTO pd_fast VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT * FROM pd_fast WHERE id = 1;

-- Pushdown disabled.
SET yb_enable_ioc_do_nothing_pushdown = off;
SELECT ioc_txn($$INSERT INTO pd_fast VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_fast VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
SET yb_enable_ioc_do_nothing_pushdown = on;

-- Explicit transaction block.
BEGIN;
SELECT ioc_txn($$INSERT INTO pd_fast VALUES (3, 30) ON CONFLICT (id) DO NOTHING$$);
SELECT ioc_pushdown($$INSERT INTO pd_fast VALUES (4, 40) ON CONFLICT (id) DO NOTHING$$);
COMMIT;
SELECT * FROM pd_fast WHERE id IN (3, 4) ORDER BY id;

-- Secondary index disqualifies pushdown and fast path.
CREATE INDEX pd_fast_val_idx ON pd_fast (val);
SELECT ioc_txn($$INSERT INTO pd_fast VALUES (1, 99) ON CONFLICT (id) DO NOTHING$$);
DROP INDEX pd_fast_val_idx;

-- RETURNING.
SELECT ioc_txn($$INSERT INTO pd_fast VALUES (6, 60) ON CONFLICT (id) DO NOTHING RETURNING id, val$$);
INSERT INTO pd_fast VALUES (6, 61) ON CONFLICT (id) DO NOTHING RETURNING id, val;
SELECT * FROM pd_fast WHERE id = 6;

-- Scalar subquery in RETURNING.
SELECT ioc_txn($$INSERT INTO pd_fast VALUES (7, 70) ON CONFLICT (id) DO NOTHING
  RETURNING (SELECT max(val) FROM pd_fast)$$);
SELECT * FROM pd_fast WHERE id = 7;

-- Changing the GUC also changes the transaction path of a prepared statement.
CREATE TABLE pd_fast_guc (id int PRIMARY KEY, val int);
INSERT INTO pd_fast_guc VALUES (1, 10);
PREPARE pd_fast_guc_p (int, int) AS
  INSERT INTO pd_fast_guc VALUES ($1, $2) ON CONFLICT (id) DO NOTHING;
EXECUTE pd_fast_guc_p (2, 20);
EXECUTE pd_fast_guc_p (3, 30);
EXECUTE pd_fast_guc_p (4, 40);
EXECUTE pd_fast_guc_p (5, 50);
EXECUTE pd_fast_guc_p (6, 60);
SELECT ioc_txn($$EXECUTE pd_fast_guc_p (10, 100)$$);
SET yb_enable_ioc_do_nothing_pushdown = off;
SELECT ioc_txn($$EXECUTE pd_fast_guc_p (11, 110)$$);
SELECT ioc_pushdown($$EXECUTE pd_fast_guc_p (1, 99)$$);
EXECUTE pd_fast_guc_p (12, 120);
SET yb_enable_ioc_do_nothing_pushdown = on;
SELECT ioc_txn($$EXECUTE pd_fast_guc_p (13, 130)$$);
SELECT * FROM pd_fast_guc ORDER BY id;
DEALLOCATE pd_fast_guc_p;

-- IOC pushdown can use a generic plan.  Plain INSERT and single-row UPDATE
-- continue to use custom plans.
CREATE TABLE pd_plan_cache (id int PRIMARY KEY, val int);
SET yb_test_planner_custom_plan_threshold TO 1;

PREPARE pd_plan_cache_ioc_p (int, int) AS
  INSERT INTO pd_plan_cache VALUES ($1, $2) ON CONFLICT (id) DO NOTHING;
EXECUTE pd_plan_cache_ioc_p (1, 10);
EXECUTE pd_plan_cache_ioc_p (2, 20);
SELECT name, generic_plans > 0 AS uses_generic, custom_plans > 0 AS used_custom
  FROM pg_prepared_statements WHERE name = 'pd_plan_cache_ioc_p';

PREPARE pd_plan_cache_ins_p (int, int) AS INSERT INTO pd_plan_cache VALUES ($1, $2);
EXECUTE pd_plan_cache_ins_p (100, 100);
EXECUTE pd_plan_cache_ins_p (101, 101);
SELECT name, generic_plans = 0 AS stays_custom
  FROM pg_prepared_statements WHERE name = 'pd_plan_cache_ins_p';

PREPARE pd_plan_cache_upd_p (int, int) AS UPDATE pd_plan_cache SET val = $2 WHERE id = $1;
EXECUTE pd_plan_cache_upd_p (1, 11);
EXECUTE pd_plan_cache_upd_p (1, 12);
SELECT name, generic_plans = 0 AS stays_custom
  FROM pg_prepared_statements WHERE name = 'pd_plan_cache_upd_p';

DEALLOCATE pd_plan_cache_ioc_p;
DEALLOCATE pd_plan_cache_ins_p;
DEALLOCATE pd_plan_cache_upd_p;
SET yb_test_planner_custom_plan_threshold TO DEFAULT;

--- DO UPDATE
-- This part checks which DO UPDATE statements push down.  The results of
-- pushed-down statements are checked in yb.orig.insert_on_conflict, which every
-- runner runs with and without pushdown.

--- DO UPDATE: outcomes and accounting
CREATE TABLE pu_basic (id int PRIMARY KEY, v int, w text);
INSERT INTO pu_basic VALUES (1, 10, 'a');
-- Insert a new row, then update a conflicting one.
SELECT ioc_pushdown($$INSERT INTO pu_basic VALUES (2, 20, 'b') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_pushdown($$INSERT INTO pu_basic VALUES (1, 11, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT * FROM pu_basic ORDER BY id;

-- Each action has its own switch.
SET yb_enable_ioc_do_update_pushdown = off;
SELECT ioc_pushdown($$INSERT INTO pu_basic VALUES (1, 12, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SET yb_enable_ioc_do_update_pushdown = on;
SET yb_enable_ioc_do_nothing_pushdown = off;
SELECT ioc_pushdown($$INSERT INTO pu_basic VALUES (1, 13, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SET yb_enable_ioc_do_nothing_pushdown = on;

-- The affected-row count and the tuple counts for an insert and an update.
SELECT ins_count($$INSERT INTO pu_basic VALUES (3, 30, 'c') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$) AS n;  -- 1
SELECT ins_count($$INSERT INTO pu_basic VALUES (3, 31, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$) AS n;  -- 1
SELECT ioc_tuples($$INSERT INTO pu_basic VALUES (4, 40, 'd') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_tuples($$INSERT INTO pu_basic VALUES (4, 41, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);

-- A data-modifying CTE.  It does not set the command tag, so its update must
-- not add to the statement's row count.
SELECT ioc_pushdown($$WITH u AS (INSERT INTO pu_basic VALUES (4, 42, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v RETURNING *) SELECT * FROM u$$);
SELECT ins_count($$WITH u AS (INSERT INTO pu_basic VALUES (4, 43, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v RETURNING *) SELECT * FROM u$$) AS n;  -- 1

-- An eligible autocommit DO UPDATE uses the single-shard fast path, both to
-- insert and to update.
SELECT ioc_txn($$INSERT INTO pu_basic VALUES (5, 50, 'e') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_txn($$INSERT INTO pu_basic VALUES (5, 51, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_txn($$INSERT INTO pu_basic VALUES (5, 52, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v RETURNING *$$);
SELECT * FROM pu_basic WHERE id = 5;
-- A DO UPDATE that falls back at execution time reads the conflicting row in
-- a separate request, so it uses a distributed transaction.  Only the
-- executor checks NOT NULL.
CREATE TABLE pu_fast (id int PRIMARY KEY, nn int NOT NULL);
SELECT ioc_txn($$INSERT INTO pu_fast VALUES (1, 1) ON CONFLICT (id) DO UPDATE SET nn = NULL$$);
SELECT * FROM pu_fast;

--- DO UPDATE: SET lists that push down
CREATE TABLE pu_set (id int PRIMARY KEY, v int, v2 int, w text);
INSERT INTO pu_set VALUES (1, 10, 100, 'a');
-- Constants, including NULL into a nullable column.
SELECT ioc_pushdown($$INSERT INTO pu_set VALUES (1, 0, 0, 'z') ON CONFLICT (id) DO UPDATE SET v = 5$$);
SELECT ioc_pushdown($$INSERT INTO pu_set VALUES (1, 0, 0, 'z') ON CONFLICT (id) DO UPDATE SET w = NULL$$);
-- The proposed row's value for the same column, and for another column.
SELECT ioc_pushdown($$INSERT INTO pu_set VALUES (1, 11, 111, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_pushdown($$INSERT INTO pu_set VALUES (1, 12, 112, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v2$$);
-- Several assignments, and RETURNING.
SELECT ioc_pushdown($$INSERT INTO pu_set VALUES (1, 13, 113, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v, w = 'x'$$);
SELECT ioc_plan($$INSERT INTO pu_set VALUES (1, 14, 114, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v RETURNING *$$);

-- RETURNING OLD or NEW falls back.  DocDB returns only the updated row, so the
-- executor would have no OLD row to return.
CREATE TABLE pu_ret (id int PRIMARY KEY, v int);
INSERT INTO pu_ret VALUES (1, 10);
SELECT ioc_plan($$INSERT INTO pu_ret VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v RETURNING old.v$$);
SELECT ioc_plan($$INSERT INTO pu_ret VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v RETURNING new.v$$);
INSERT INTO pu_ret VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v RETURNING old.v AS old_v, new.v AS new_v;

-- A binary-compatible cast (RelabelType).  A NOT NULL target pushes down only
-- from a NOT NULL source.
CREATE TABLE pu_relabel (id int PRIMARY KEY, o oid, i int,
                         o_nn oid NOT NULL, i_nn int NOT NULL);
INSERT INTO pu_relabel VALUES (1, 10, 20, 30, 40);
SELECT ioc_pushdown($$INSERT INTO pu_relabel VALUES (1, 0, 5, 0, 7) ON CONFLICT (id) DO UPDATE SET o = excluded.i$$);
SELECT ioc_pushdown($$INSERT INTO pu_relabel VALUES (1, 0, 5, 0, 7) ON CONFLICT (id) DO UPDATE SET o_nn = excluded.i_nn$$);
SELECT ioc_plan($$INSERT INTO pu_relabel VALUES (1, 0, 5, 0, 7) ON CONFLICT (id) DO UPDATE SET o_nn = excluded.i$$);  -- fallback: i is nullable

-- A text column with a non-C collation.
CREATE TABLE pu_coll (id int PRIMARY KEY, w text COLLATE "en-US-x-icu");
INSERT INTO pu_coll VALUES (1, 'a');
SELECT ioc_pushdown($$INSERT INTO pu_coll VALUES (1, 'b') ON CONFLICT (id) DO UPDATE SET w = excluded.w$$);

-- A leaf partition named as the target; its primary key does not contain the
-- partition key.  Assigning the partition key falls back.
CREATE TABLE pu_root (id int, pk int, v int) PARTITION BY RANGE (pk);
CREATE TABLE pu_leaf PARTITION OF pu_root (PRIMARY KEY (id)) FOR VALUES FROM (0) TO (10);
INSERT INTO pu_leaf VALUES (1, 5, 10);
SELECT ioc_pushdown($$INSERT INTO pu_leaf VALUES (1, 5, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_leaf VALUES (1, 5, 0) ON CONFLICT (id) DO UPDATE SET pk = 6$$);

--- DO UPDATE: statements that fall back
-- Unless a comment says otherwise, each statement below falls back.

-- Assigning a primary key column.
CREATE TABLE pu_key (id int PRIMARY KEY, v int);
CREATE TABLE pu_key2 (a int, b int, v int, PRIMARY KEY (a, b));
CREATE TABLE pu_key_only (a int, b int, PRIMARY KEY (a, b));
SELECT ioc_plan($$INSERT INTO pu_key VALUES (1, 0) ON CONFLICT (id) DO UPDATE SET id = 2$$);
SELECT ioc_plan($$INSERT INTO pu_key VALUES (1, 0) ON CONFLICT (id) DO UPDATE SET id = excluded.id$$);
SELECT ioc_plan($$INSERT INTO pu_key2 VALUES (1, 1, 0) ON CONFLICT (a, b) DO UPDATE SET b = 9$$);
SELECT ioc_plan($$INSERT INTO pu_key_only VALUES (1, 1) ON CONFLICT (a, b) DO UPDATE SET b = excluded.b$$);

-- A partitioned table as the target.
CREATE TABLE pu_part (id int, v int, PRIMARY KEY (id)) PARTITION BY RANGE (id);
CREATE TABLE pu_part_lo PARTITION OF pu_part FOR VALUES FROM (0) TO (10);
SELECT ioc_plan($$INSERT INTO pu_part VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);

-- A secondary index, a unique-index arbiter, a partial-index arbiter, and a
-- table without a primary key.
CREATE TABLE pu_idx (id int PRIMARY KEY, v int);
CREATE INDEX pu_idx_v ON pu_idx (v);
CREATE TABLE pu_uniq (id int PRIMARY KEY, u int UNIQUE, v int);
CREATE TABLE pu_partial (id int PRIMARY KEY, u int, v int);
CREATE UNIQUE INDEX pu_partial_u ON pu_partial (u) WHERE u > 0;
CREATE TABLE pu_no_pk (id int UNIQUE, v int);
SELECT ioc_plan($$INSERT INTO pu_idx VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_uniq VALUES (1, 1, 11) ON CONFLICT (u) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_partial VALUES (1, 1, 11) ON CONFLICT (u) WHERE u > 0 DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_no_pk VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);

-- Row triggers on UPDATE and INSERT, a statement trigger, a table with a
-- foreign key, and a table referenced by one.
CREATE FUNCTION pu_trig_fn() RETURNS trigger LANGUAGE plpgsql AS
  $$ BEGIN RETURN NEW; END; $$;
CREATE TABLE pu_trig_bu (id int PRIMARY KEY, v int);
CREATE TRIGGER pu_trig_bu BEFORE UPDATE ON pu_trig_bu FOR EACH ROW EXECUTE FUNCTION pu_trig_fn();
CREATE TABLE pu_trig_au (id int PRIMARY KEY, v int);
CREATE TRIGGER pu_trig_au AFTER UPDATE ON pu_trig_au FOR EACH ROW EXECUTE FUNCTION pu_trig_fn();
CREATE TABLE pu_trig_bi (id int PRIMARY KEY, v int);
CREATE TRIGGER pu_trig_bi BEFORE INSERT ON pu_trig_bi FOR EACH ROW EXECUTE FUNCTION pu_trig_fn();
CREATE TABLE pu_trig_as (id int PRIMARY KEY, v int);
CREATE TRIGGER pu_trig_as AFTER INSERT ON pu_trig_as FOR EACH STATEMENT EXECUTE FUNCTION pu_trig_fn();
CREATE TABLE pu_fk_parent (id int PRIMARY KEY, v int);
CREATE TABLE pu_fk_child (id int PRIMARY KEY, pid int REFERENCES pu_fk_parent, v int);
SELECT ioc_plan($$INSERT INTO pu_trig_bu VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_trig_au VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_trig_bi VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_trig_as VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_fk_child VALUES (1, 1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_fk_parent VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);

-- Row-level security policies for a role other than the table owner.
CREATE TABLE pu_rls (id int PRIMARY KEY, v int);
ALTER TABLE pu_rls ENABLE ROW LEVEL SECURITY;
CREATE POLICY pu_rls_policy ON pu_rls FOR ALL USING (true) WITH CHECK (v > 0);
CREATE USER pu_rls_user;
GRANT SELECT, INSERT, UPDATE ON pu_rls TO pu_rls_user;
SET ROLE pu_rls_user;
SELECT ioc_plan($$INSERT INTO pu_rls VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
RESET ROLE;
REVOKE ALL ON pu_rls FROM pu_rls_user;
DROP USER pu_rls_user;

-- NOT NULL target columns.  A NULL constant or a source that may be NULL falls
-- back; a non-null constant or a NOT NULL source pushes down.
CREATE TABLE pu_nn (id int PRIMARY KEY, nn int NOT NULL, nn2 int NOT NULL, n int);
INSERT INTO pu_nn VALUES (1, 10, 100, NULL);
SELECT ioc_plan($$INSERT INTO pu_nn VALUES (1, 0, 0, 0) ON CONFLICT (id) DO UPDATE SET nn = NULL$$);
SELECT ioc_plan($$INSERT INTO pu_nn VALUES (1, 0, 0, 7) ON CONFLICT (id) DO UPDATE SET nn = excluded.n$$);
SELECT ioc_pushdown($$INSERT INTO pu_nn VALUES (1, 0, 300, 0) ON CONFLICT (id) DO UPDATE SET nn = excluded.nn2$$);  -- pushdown
SELECT ioc_pushdown($$INSERT INTO pu_nn VALUES (1, 0, 0, 0) ON CONFLICT (id) DO UPDATE SET nn = 5$$);  -- pushdown

-- A NOT VALID NOT NULL column may hold NULL in the existing row.
-- ExecConstraints checks every column of the updated row, so it falls back,
-- and the fallback raises the error.
CREATE TABLE pu_nn_nv (id int PRIMARY KEY, v int, w int);
INSERT INTO pu_nn_nv VALUES (1, 1, NULL);
ALTER TABLE pu_nn_nv ADD CONSTRAINT pu_nn_nv_w NOT NULL w NOT VALID;
SELECT ioc_plan($$INSERT INTO pu_nn_nv VALUES (1, 2, 0) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
INSERT INTO pu_nn_nv VALUES (1, 2, 0) ON CONFLICT (id) DO UPDATE SET v = excluded.v;

-- CHECK constraints.  A CHECK that reads a SET column, a NOT VALID CHECK, a
-- CHECK that calls a mutable function, and a whole-row CHECK fall back.  A
-- validated, immutable CHECK on other columns pushes down.
CREATE TABLE pu_chk (id int PRIMARY KEY, v int CHECK (v > 0), x int);
CREATE TABLE pu_chk_nv (id int PRIMARY KEY, v int, w int);
ALTER TABLE pu_chk_nv ADD CONSTRAINT pu_chk_nv_w CHECK (w > 0) NOT VALID;
CREATE TABLE pu_chk_now (id int PRIMARY KEY, v int, ts timestamptz CHECK (ts < now() + interval '1 day'));
CREATE TABLE pu_wr (id int PRIMARY KEY, v int, CHECK (pu_wr IS NOT NULL));
SELECT ioc_plan($$INSERT INTO pu_chk VALUES (1, 1, 0) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_chk_nv VALUES (1, 1, 1) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_chk_now VALUES (1, 1, '2000-01-01') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_wr VALUES (1, 2) ON CONFLICT (id) DO UPDATE SET v = NULL$$);
INSERT INTO pu_chk VALUES (1, 10, 0);
SELECT ioc_pushdown($$INSERT INTO pu_chk VALUES (1, 1, 12) ON CONFLICT (id) DO UPDATE SET x = excluded.x$$);  -- pushdown

-- Generated columns.  One that depends on a SET column falls back; one that
-- does not pushes down.  The rewriter removes SET g = DEFAULT, which leaves no
-- assignment.
CREATE TABLE pu_gen (id int PRIMARY KEY, v int, w int, g int GENERATED ALWAYS AS (v * 2) STORED);
INSERT INTO pu_gen (id, v, w) VALUES (1, 10, 100);
SELECT ioc_plan($$INSERT INTO pu_gen (id, v, w) VALUES (1, 11, 0) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_pushdown($$INSERT INTO pu_gen (id, v, w) VALUES (1, 0, 101) ON CONFLICT (id) DO UPDATE SET w = excluded.w$$);  -- pushdown
SELECT ioc_plan($$INSERT INTO pu_gen (id, v, w) VALUES (1, 0, 0) ON CONFLICT (id) DO UPDATE SET g = DEFAULT$$);

-- A virtual generated column falls back the same way.  ExecConstraints
-- computes it from the updated row to check a constraint on it, so the
-- fallback raises the errors below.  The table has no stored generated column.
CREATE TABLE pu_virt (id int PRIMARY KEY, v int, w int, x int, y int,
                      g int GENERATED ALWAYS AS (v * 2) VIRTUAL CHECK (g < 100),
                      n int GENERATED ALWAYS AS (w) VIRTUAL NOT NULL,
                      u int GENERATED ALWAYS AS (x + 1) VIRTUAL);
INSERT INTO pu_virt (id, v, w, x, y) VALUES (1, 1, 1, 1, 1);
SELECT ioc_plan($$INSERT INTO pu_virt (id, v, w, x, y) VALUES (1, 2, 2, 2, 2) ON CONFLICT (id) DO UPDATE SET v = 500$$);
SELECT ioc_plan($$INSERT INTO pu_virt (id, v, w, x, y) VALUES (1, 2, 2, 2, 2) ON CONFLICT (id) DO UPDATE SET w = NULL$$);
SELECT ioc_plan($$INSERT INTO pu_virt (id, v, w, x, y) VALUES (1, 2, 2, 2, 2) ON CONFLICT (id) DO UPDATE SET x = excluded.x$$);
INSERT INTO pu_virt (id, v, w, x, y) VALUES (1, 2, 2, 2, 2) ON CONFLICT (id) DO UPDATE SET v = 500;
INSERT INTO pu_virt (id, v, w, x, y) VALUES (1, 2, 2, 2, 2) ON CONFLICT (id) DO UPDATE SET w = NULL;
-- A column that no generated column reads pushes down.  RETURNING computes
-- the virtual columns from the updated row.
SELECT ioc_pushdown($$INSERT INTO pu_virt (id, v, w, x, y) VALUES (1, 2, 2, 2, 3) ON CONFLICT (id) DO UPDATE SET y = excluded.y$$);  -- pushdown
INSERT INTO pu_virt (id, v, w, x, y) VALUES (1, 2, 2, 2, 4) ON CONFLICT (id) DO UPDATE SET y = excluded.y RETURNING *;

-- SET expressions other than a constant or a proposed-row column.
CREATE TABLE pu_expr (id int PRIMARY KEY, v int, w text, ts timestamptz, f float8);
SELECT ioc_plan($$INSERT INTO pu_expr VALUES (1, 11, 'b') ON CONFLICT (id) DO UPDATE SET v = pu_expr.v$$);
SELECT ioc_plan($$INSERT INTO pu_expr VALUES (1, 11, 'b') ON CONFLICT (id) DO UPDATE SET v = excluded.v + 1$$);
SELECT ioc_plan($$INSERT INTO pu_expr VALUES (1, 11, 'b') ON CONFLICT (id) DO UPDATE SET w = upper(excluded.w)$$);
SELECT ioc_plan($$INSERT INTO pu_expr VALUES (1, 11, 'b') ON CONFLICT (id) DO UPDATE SET ts = now()$$);
SELECT ioc_plan($$INSERT INTO pu_expr VALUES (1, 11, 'b') ON CONFLICT (id) DO UPDATE SET f = random()$$);
SELECT ioc_plan($$INSERT INTO pu_expr VALUES (1, 11, 'b') ON CONFLICT (id) DO UPDATE SET v = (SELECT 1)$$);
SELECT ioc_plan($$INSERT INTO pu_expr VALUES (1, 11, 'b') ON CONFLICT (id) DO UPDATE SET w = excluded::text$$);
SELECT ioc_plan($$INSERT INTO pu_expr VALUES (1, 11, 'b') ON CONFLICT (id) DO UPDATE SET (v, w) = (SELECT excluded.v, excluded.w)$$);
CREATE SEQUENCE pu_seq;
CREATE TABLE pu_seq_t (id int PRIMARY KEY, v int DEFAULT nextval('pu_seq'));
SELECT ioc_plan($$INSERT INTO pu_seq_t VALUES (1, 0) ON CONFLICT (id) DO UPDATE SET v = DEFAULT$$);

-- Casts that are not a RelabelType: a length coercion, a char(n) coercion that
-- pads, int to bigint, a cast through text I/O, an array coercion, and a
-- domain with a constraint.
CREATE DOMAIN pu_pos_int AS int CHECK (VALUE > 0);
CREATE TABLE pu_cast (id int PRIMARY KEY, vc5 varchar(5), t text, c10 char(10),
                      c5 char(5), b bigint, i int, ta text[], va varchar[],
                      d pu_pos_int);
SELECT ioc_plan($$INSERT INTO pu_cast (id, t) VALUES (1, 'abc') ON CONFLICT (id) DO UPDATE SET vc5 = excluded.t$$);
SELECT ioc_plan($$INSERT INTO pu_cast (id, c5) VALUES (1, 'xy') ON CONFLICT (id) DO UPDATE SET c10 = excluded.c5$$);
SELECT ioc_plan($$INSERT INTO pu_cast (id, i) VALUES (1, 7) ON CONFLICT (id) DO UPDATE SET b = excluded.i$$);
SELECT ioc_plan($$INSERT INTO pu_cast (id, i) VALUES (1, 7) ON CONFLICT (id) DO UPDATE SET t = excluded.i::text$$);
SELECT ioc_plan($$INSERT INTO pu_cast (id, va) VALUES (1, '{s,t}') ON CONFLICT (id) DO UPDATE SET ta = excluded.va$$);
SELECT ioc_plan($$INSERT INTO pu_cast (id, i) VALUES (1, 8) ON CONFLICT (id) DO UPDATE SET d = excluded.i$$);
SELECT ioc_plan($$INSERT INTO pu_cast (id) VALUES (1) ON CONFLICT (id) DO UPDATE SET d = 5$$);

-- A parameter in the SET list is a constant in a custom plan, which pushes
-- down, and a Param in a generic plan.
CREATE TABLE pu_param (id int PRIMARY KEY, v int);
INSERT INTO pu_param VALUES (1, 10);
PREPARE pu_param_p (int, int) AS
  INSERT INTO pu_param VALUES ($1, 0) ON CONFLICT (id) DO UPDATE SET v = $2;
SET plan_cache_mode = force_generic_plan;
SELECT ioc_plan($$EXECUTE pu_param_p (1, 11)$$);
SET plan_cache_mode = force_custom_plan;
SELECT ioc_pushdown($$EXECUTE pu_param_p (1, 12)$$);  -- pushdown
RESET plan_cache_mode;
DEALLOCATE pu_param_p;

-- Sources that can produce more than one row, and DO UPDATE ... WHERE.
CREATE TABLE pu_src (id int PRIMARY KEY, v int);
CREATE TABLE pu_src_tab (id int, v int);
SELECT ioc_plan($$INSERT INTO pu_src VALUES (1, 11), (2, 20) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_src VALUES (generate_series(1, 2), 0) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_src SELECT id, v FROM pu_src_tab ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$WITH w AS (INSERT INTO pu_src_tab VALUES (4, 40) RETURNING id, v)
  INSERT INTO pu_src SELECT id, v FROM w ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
SELECT ioc_plan($$INSERT INTO pu_src VALUES (1, 13) ON CONFLICT (id) DO UPDATE SET v = excluded.v WHERE pu_src.v > 0$$);

-- Temporary table.
CREATE TEMP TABLE pu_temp (id int PRIMARY KEY, v int);
SELECT ioc_plan($$INSERT INTO pu_temp VALUES (1, 11) ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);

-- Upsert mode does not change DO UPDATE.
SET yb_enable_upsert_mode = on;
SELECT ioc_pushdown($$INSERT INTO pu_basic VALUES (1, 15, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);  -- pushdown
RESET yb_enable_upsert_mode;

-- With read batching, single-row inserts push down and multi-row inserts use
-- the batched path.
SET yb_insert_on_conflict_read_batch_size = 2;
SELECT ioc_pushdown($$INSERT INTO pu_basic VALUES (1, 16, 'z') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);  -- pushdown
SELECT ioc_plan($$INSERT INTO pu_basic VALUES (1, 17, 'z'), (6, 60, 'f') ON CONFLICT (id) DO UPDATE SET v = excluded.v$$);
RESET yb_insert_on_conflict_read_batch_size;

--- DO UPDATE: cached plans and DDL
-- The switch and the relation checks are evaluated on every execution of a
-- generic plan.
SET plan_cache_mode = force_generic_plan;
CREATE TABLE pu_prep (id int PRIMARY KEY, v int, w int);
INSERT INTO pu_prep VALUES (1, 10, 100);
PREPARE pu_prep_p (int, int) AS
  INSERT INTO pu_prep VALUES ($1, 1, $2) ON CONFLICT (id) DO UPDATE SET v = excluded.w;
SELECT ioc_pushdown($$EXECUTE pu_prep_p (1, 11)$$);
-- The switch.
SET yb_enable_ioc_do_update_pushdown = off;
SELECT ioc_pushdown($$EXECUTE pu_prep_p (1, 12)$$);
SET yb_enable_ioc_do_update_pushdown = on;
SELECT ioc_pushdown($$EXECUTE pu_prep_p (1, 13)$$);
-- An index.
CREATE INDEX pu_prep_w_idx ON pu_prep (w);
SELECT ioc_pushdown($$EXECUTE pu_prep_p (1, 14)$$);
DROP INDEX pu_prep_w_idx;
-- A CHECK on the SET column.
ALTER TABLE pu_prep ADD CONSTRAINT pu_prep_v_chk CHECK (v > 0);
SELECT ioc_pushdown($$EXECUTE pu_prep_p (1, 15)$$);
ALTER TABLE pu_prep DROP CONSTRAINT pu_prep_v_chk;
-- NOT NULL on the SET column, whose source is nullable.
ALTER TABLE pu_prep ALTER COLUMN v SET NOT NULL;
SELECT ioc_pushdown($$EXECUTE pu_prep_p (1, 16)$$);
ALTER TABLE pu_prep ALTER COLUMN v DROP NOT NULL;
-- A trigger.
CREATE TRIGGER pu_prep_trig BEFORE UPDATE ON pu_prep FOR EACH ROW EXECUTE FUNCTION pu_trig_fn();
SELECT ioc_pushdown($$EXECUTE pu_prep_p (1, 17)$$);
DROP TRIGGER pu_prep_trig ON pu_prep;
-- With all of them dropped, the statement pushes down again.
SELECT ioc_pushdown($$EXECUTE pu_prep_p (1, 18)$$);
DEALLOCATE pu_prep_p;
RESET plan_cache_mode;

--- Cleanup
DROP FUNCTION ioc_pushdown(text);
DROP FUNCTION ins_count(text);
DROP FUNCTION ioc_plan(text);
DROP FUNCTION ioc_tuples(text);
DROP FUNCTION ioc_txn(text);
