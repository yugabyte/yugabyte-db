SET yb_bnl_batch_size = 3;

-- Basic test
CREATE TABLE abcd(a int primary key, b int, c int, d int) SPLIT INTO 1 TABLETS;
CREATE INDEX abcd_b_c_d_idx ON abcd (b ASC) INCLUDE (c, d);
INSERT INTO abcd SELECT i, i, i, i FROM generate_series(1, 10) i;
EXPLAIN (ANALYZE, DIST, COSTS OFF, SUMMARY OFF) SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);
DROP TABLE abcd;

-- Set up
CREATE TABLE abcd(a int primary key, b int, c int, d int);
CREATE INDEX abcd_b_c_d_idx ON abcd (b ASC) INCLUDE (c, d);
INSERT INTO abcd SELECT i, i, i, i FROM generate_series(1, 10) i;

-- Partial index
CREATE INDEX abcd_b_c_idx ON abcd(b) INCLUDE (c) WHERE d > 5;
SELECT yb_index_check('abcd_b_c_idx'::regclass::oid);

CREATE OR REPLACE FUNCTION double_value(input_value NUMERIC)
RETURNS NUMERIC AS $$
BEGIN
    RETURN input_value * 2;
END;
$$ LANGUAGE plpgsql IMMUTABLE;

CREATE INDEX abcd_b_c_idx1 ON abcd(b) INCLUDE (c) WHERE double_value(d) > 5;
SELECT yb_index_check('abcd_b_c_idx1'::regclass::oid);

-- Expression index
CREATE INDEX abcd_expr_expr1_d_idx ON abcd ((2*c) ASC, (2*b) ASC) INCLUDE (d);
SELECT yb_index_check('abcd_expr_expr1_d_idx'::regclass::oid);
CREATE INDEX abcd_double_value_d_idx ON abcd (double_value(c) ASC) INCLUDE (d);
SELECT yb_index_check('abcd_double_value_d_idx'::regclass::oid);

-- Unique index
CREATE UNIQUE INDEX abcd_b_c_d_idx1 ON abcd (b ASC) INCLUDE (c, d);
SELECT yb_index_check('abcd_b_c_d_idx1'::regclass::oid);

-- NULLS NOT DISTINCT
CREATE UNIQUE INDEX abcd_b_c_d_idx2 ON abcd (b ASC) INCLUDE (c, d) NULLS NOT DISTINCT;
SELECT yb_index_check('abcd_b_c_d_idx2'::regclass::oid);

-- Index does not exist
SELECT yb_index_check('nonexisting_idx'::regclass::oid);

-- PK index
SELECT yb_index_check('abcd_pkey'::regclass::oid);

-- Non-LSM index
CREATE TEMP TABLE mytemp(a int unique);
SELECT yb_index_check('mytemp_a_key'::regclass::oid);

-- Non index relation oid
-- Mask the OID: it is allocated at run time and is not stable across runs.
DO $$
BEGIN
    PERFORM yb_index_check('abcd'::regclass::oid);
EXCEPTION WHEN undefined_object THEN
    RAISE NOTICE '%', regexp_replace(SQLERRM, '\d+', 'N');
END $$;

-- Nonexistent relation oid
SELECT yb_index_check(999999999);

-- Types without equality operator
CREATE TABLE json_table (a TEXT, b JSON, c INT);
CREATE INDEX json_table_a_b_idx ON json_table(a) INCLUDE (b);
INSERT INTO json_table VALUES ('test', '{"test1":"test2", "test3": 4}', 1);
SELECT yb_index_check('json_table_a_b_idx'::regclass::oid);

-- Inconsistent Indexes
\i yb_commands/yb_index_check_setup.sql

-- Missing Index Row
UPDATE pg_index SET indisready = FALSE, indisvalid = FALSE, indislive = FALSE WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
:force_cache_refresh
INSERT INTO abcd VALUES (11, 11, 11, 11);
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);
UPDATE pg_index SET indisready = TRUE, indisvalid = TRUE, indislive = TRUE WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
:force_cache_refresh
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);

DELETE FROM abcd WHERE a = 11; -- Reset
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);

-- Consistent index marked invalid
UPDATE pg_index SET indisvalid = FALSE WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
:force_cache_refresh
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);
SELECT indisvalid FROM pg_index WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
UPDATE pg_index SET indisvalid = TRUE WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
:force_cache_refresh

-- Spurious Index Row
UPDATE pg_index SET indisready = FALSE, indisvalid = FALSE, indislive = FALSE WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
:force_cache_refresh
DELETE FROM abcd WHERE a = 1;
UPDATE pg_index SET indisready = TRUE, indisvalid = TRUE, indislive = TRUE WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
:force_cache_refresh
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);

INSERT INTO abcd VALUES (1, 1, 1, 1);
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);

-- Spurious Index Row with NULL Index Attributes
INSERT INTO abcd VALUES (11, NULL, NULL, NULL);
UPDATE pg_index SET indisready = FALSE, indisvalid = FALSE, indislive = FALSE WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
:force_cache_refresh
DELETE FROM abcd WHERE a = 11;
UPDATE pg_index SET indisready = TRUE, indisvalid = TRUE, indislive = TRUE WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
:force_cache_refresh
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);

INSERT INTO abcd VALUES (11, NULL, NULL, NULL); -- Reset
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);

-- Inconsistent Non-Key Column
UPDATE pg_index SET indisready = FALSE, indisvalid = FALSE, indislive = FALSE WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
:force_cache_refresh
UPDATE abcd SET d = d + 1 WHERE a = 1;
UPDATE pg_index SET indisready = TRUE, indisvalid = TRUE, indislive = TRUE WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
:force_cache_refresh
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);

UPDATE abcd SET d = 1 WHERE a = 1;
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);

-- Inconsistent Key Column
UPDATE pg_index SET indisready = FALSE, indisvalid = FALSE, indislive = FALSE WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
:force_cache_refresh
UPDATE abcd SET b = 9999 WHERE a = 1;
UPDATE pg_index SET indisready = TRUE, indisvalid = TRUE, indislive = TRUE WHERE indexrelid = 'abcd_b_c_d_idx'::regclass;
:force_cache_refresh
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);

UPDATE abcd SET b = 1 WHERE a = 1;
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);

-- Spurious Row Due to Partial Index
UPDATE pg_index SET indisready = FALSE, indisvalid = FALSE, indislive = FALSE WHERE indexrelid = 'abcd_b_c_idx'::regclass;
:force_cache_refresh
UPDATE abcd SET d = 5 WHERE a = 6;
UPDATE pg_index SET indisready = TRUE, indisvalid = TRUE, indislive = TRUE WHERE indexrelid = 'abcd_b_c_idx'::regclass;
:force_cache_refresh
SELECT yb_index_check('abcd_b_c_idx'::regclass::oid);

UPDATE abcd SET d = 6 WHERE a = 6;
SELECT yb_index_check('abcd_b_c_idx'::regclass::oid);

-- Index of a partitioned table
CREATE TABLE part(a int, b int, c int, d int) PARTITION BY RANGE(a);
CREATE INDEX ON part(b) include (c, d);
CREATE TABLE part_1_20 PARTITION OF part FOR VALUES FROM(1) TO (20);
CREATE TABLE part_2 PARTITION OF part FOR VALUES FROM(20) TO (60) PARTITION BY RANGE(a);
CREATE TABLE part_20_40 PARTITION OF part_2 FOR VALUES FROM(20) TO (40);
CREATE TABLE part_40_60 PARTITION OF part_2 FOR VALUES FROM(40) TO (60);
INSERT INTO part SELECT i, i, i, i FROM generate_series(1, 59) i;

SELECT yb_index_check('part_b_c_d_idx'::regclass::oid);
SELECT yb_index_check('part_1_20_b_c_d_idx'::regclass::oid);
SELECT yb_index_check('part_2_b_c_d_idx'::regclass::oid);
SELECT yb_index_check('part_20_40_b_c_d_idx'::regclass::oid);
SELECT yb_index_check('part_40_60_b_c_d_idx'::regclass::oid);

-- Index of a partitioned table whose DEFAULT partition is itself partitioned.
-- A subpartitioned DEFAULT partition is still RELKIND_PARTITIONED_TABLE and
-- holds no rows of its own, so its index is RELKIND_PARTITIONED_INDEX with no
-- storage. yb_index_check must descend past it to the leaves.
CREATE TABLE part_def(a int PRIMARY KEY, b int, c int) PARTITION BY RANGE(a);
CREATE INDEX ON part_def(b) INCLUDE (c);
CREATE TABLE part_def_low PARTITION OF part_def FOR VALUES FROM(1) TO (10);
CREATE TABLE part_def_rest PARTITION OF part_def DEFAULT PARTITION BY RANGE(a);
CREATE TABLE part_def_rest_20_30 PARTITION OF part_def_rest FOR VALUES FROM(20) TO (30);
CREATE TABLE part_def_rest_30_40 PARTITION OF part_def_rest FOR VALUES FROM(30) TO (40);
INSERT INTO part_def SELECT i, i, i FROM generate_series(1, 9) i;
INSERT INTO part_def SELECT i, i, i FROM generate_series(20, 38) i;

SELECT t.relid::regclass AS relation, c.relkind, t.level, t.isleaf,
       pg_get_expr(c.relpartbound, c.oid) AS bound
FROM pg_partition_tree('part_def') t JOIN pg_class c ON c.oid = t.relid
ORDER BY t.level, relation;
SELECT t.relid::regclass AS index_name, c.relkind, t.level, t.isleaf
FROM pg_partition_tree('part_def_b_c_idx') t JOIN pg_class c ON c.oid = t.relid
ORDER BY t.level, index_name;
SELECT tableoid::regclass AS stored_in, count(*) FROM part_def GROUP BY 1 ORDER BY 1;
SELECT count(*) AS rows_in_default_partition_itself FROM ONLY part_def_rest;

SELECT yb_index_check('part_def_b_c_idx'::regclass::oid);
SELECT yb_index_check('part_def_low_b_c_idx'::regclass::oid);
SELECT yb_index_check('part_def_rest_b_c_idx'::regclass::oid);
SELECT yb_index_check('part_def_rest_20_30_b_c_idx'::regclass::oid);
SELECT yb_index_check('part_def_rest_30_40_b_c_idx'::regclass::oid);

-- Corrupting one leaf must be reported when checking the storage-less indexes
-- above it, confirming the subtree is scanned rather than skipped.
UPDATE pg_index SET indisready = FALSE, indisvalid = FALSE, indislive = FALSE WHERE indexrelid = 'part_def_rest_30_40_b_c_idx'::regclass;
:force_cache_refresh
DELETE FROM part_def WHERE a = 38;
UPDATE pg_index SET indisready = TRUE, indisvalid = TRUE, indislive = TRUE WHERE indexrelid = 'part_def_rest_30_40_b_c_idx'::regclass;
:force_cache_refresh
SELECT yb_index_check('part_def_rest_30_40_b_c_idx'::regclass::oid);
SELECT yb_index_check('part_def_rest_b_c_idx'::regclass::oid);
SELECT yb_index_check('part_def_b_c_idx'::regclass::oid);
SELECT yb_index_check('part_def_rest_20_30_b_c_idx'::regclass::oid);

INSERT INTO part_def VALUES (38, 38, 38); -- Reset
SELECT yb_index_check('part_def_b_c_idx'::regclass::oid);

-- Index of materialized view
CREATE MATERIALIZED VIEW matview AS SELECT * FROM abcd;
CREATE INDEX matview_b_idx ON matview (b);
SELECT yb_index_check('matview_b_idx'::regclass);
-- Execute the same command second time to check if the dummy index fields are free'd up.
-- See yb_dummy_baserel_index_open()/yb_free_dummy_baserel_index().
SELECT yb_index_check('matview_b_idx'::regclass);

-- GIN indexes (not support yet)
CREATE TABLE vectors (i serial PRIMARY KEY, v tsvector);
CREATE INDEX ON vectors USING ybgin (v) where i > 5;
SELECT yb_index_check('vectors_v_idx'::regclass::oid);

-- Variable length data type
CREATE TABLE test_bytea(a int primary key, b int, c bytea);
CREATE INDEX test_bytea_b_c_idx ON test_bytea (b ASC) INCLUDE (c);
CREATE INDEX test_bytea_c_b_idx ON test_bytea (c) INCLUDE (b);
INSERT INTO test_bytea (a, b, c)  VALUES (1, 42, E'\\x48656c6c6f20576f726c64');
INSERT INTO test_bytea (a, b, c)  VALUES (2, 42, 'test');
SELECT yb_index_check('test_bytea_b_c_idx'::regclass::oid);
SELECT yb_index_check('test_bytea_c_b_idx'::regclass::oid);

-- Inside a transaction block
BEGIN;
SELECT yb_index_check('abcd_b_c_d_idx'::regclass::oid);
COMMIT;

-- Test with more data
INSERT INTO abcd SELECT i, i, i, i FROM generate_series(12, 2000) i;
INSERT INTO abcd values (2002, 2002, 1, 2);
INSERT INTO abcd values (2003, 2003, 3, NULL);
INSERT INTO abcd values (2004, 2004, NULL, 4);
SELECT yb_index_check('abcd_b_c_idx'::regclass::oid);

-- Index and base table in a schema not on search_path, with single-snapshot
-- mode. The base table must be resolved by its schema-qualified name in the
-- internally-executed row-count query.
DROP SCHEMA IF EXISTS idx_check_schema CASCADE;
CREATE SCHEMA idx_check_schema;
CREATE TABLE idx_check_schema.idx_check_tbl (
  a int PRIMARY KEY,
  b int,
  c int
);
CREATE INDEX idx_check_b_idx
  ON idx_check_schema.idx_check_tbl (b) INCLUDE (c);
INSERT INTO idx_check_schema.idx_check_tbl
  SELECT i, i, i FROM generate_series(1, 5) i;
SET search_path = public;
SELECT yb_index_check('idx_check_schema.idx_check_b_idx'::regclass::oid, true);
-- A same-named table earlier on search_path must not be counted instead.
CREATE TABLE idx_check_tbl (a int PRIMARY KEY, b int, c int);
CREATE INDEX idx_check_b_idx ON idx_check_tbl (b) INCLUDE (c);
INSERT INTO idx_check_tbl SELECT i, i, i FROM generate_series(1, 100) i;
SELECT yb_index_check('idx_check_schema.idx_check_b_idx'::regclass::oid, true);
-- Index of a relation in multisnapshot mode
SELECT yb_index_check('idx_check_schema.idx_check_b_idx'::regclass::oid, false);
-- Index on same-named table on search_path
SELECT yb_index_check('idx_check_b_idx'::regclass::oid, true);
SELECT yb_index_check('idx_check_b_idx'::regclass::oid, false);
DROP TABLE idx_check_tbl;
RESET search_path;
DROP TABLE idx_check_schema.idx_check_tbl;
DROP SCHEMA idx_check_schema;

-- Row-level security must not affect index consistency checking.
CREATE TABLE rls_tbl (id int PRIMARY KEY, tenant text, val text);
CREATE INDEX rls_tbl_val_idx ON rls_tbl (val);
ALTER TABLE rls_tbl ENABLE ROW LEVEL SECURITY;
ALTER TABLE rls_tbl FORCE ROW LEVEL SECURITY;
CREATE POLICY rls_tbl_isolation ON rls_tbl USING (tenant = current_user);
INSERT INTO rls_tbl VALUES (1, 'rls_alice', 'a1'), (2, 'rls_alice', 'a2'),
                           (3, 'rls_bob', 'b1'), (4, 'rls_bob', 'b2');
CREATE USER rls_alice;
GRANT ALL ON rls_tbl TO rls_alice;
SET ROLE rls_alice;
-- RLS limits this role to its own 2 of the 4 rows ...
SELECT count(*) FROM rls_tbl;
-- ... but yb_index_check must still verify all 4 physical rows and pass, in
-- both single-snapshot and multi-snapshot mode.
SELECT yb_index_check('rls_tbl_val_idx'::regclass, true);
SELECT yb_index_check('rls_tbl_val_idx'::regclass, false);
RESET ROLE;
DROP USER rls_alice;
DROP TABLE rls_tbl;

-- Index of a colocated relation
CREATE DATABASE colocateddb COLOCATION = TRUE;
\c colocateddb
SET yb_bnl_batch_size = 3;
CREATE TABLE abcd1(a int primary key, b int, c int, d int);
CREATE INDEX abcd1_b_c_d_idx ON abcd1(b ASC) INCLUDE (c, d);
INSERT INTO abcd1 SELECT i, i, i, i FROM generate_series(1, 1000) i;

CREATE TABLE abcd2(a int primary key, b int, c int, d int);
CREATE INDEX abcd2_b_c_d_idx ON abcd2(b ASC) INCLUDE (c, d);
INSERT INTO abcd2 SELECT i, i, i, i FROM generate_series(1, 1000) i;

SELECT yb_index_check('abcd1_b_c_d_idx'::regclass::oid);
SELECT yb_index_check('abcd2_b_c_d_idx'::regclass::oid);

-- RLS guardrail for yb_index_check(): a caller subject to RLS must be rejected
-- (in both single- and multi-snapshot mode)
-- Only callers who bypass RLS (superuser, BYPASSRLS, exempt owner) may run it.
\c yugabyte
-- Mirroring admin user creation in YBM
CREATE USER rls_admin INHERIT CREATEROLE CREATEDB BYPASSRLS LOGIN;
CREATE USER rls_owner LOGIN;
CREATE USER rls_exec LOGIN;
CREATE USER rls_noexec LOGIN;
GRANT CREATE ON SCHEMA public TO rls_owner;
-- The table is created by the non-superuser owner.
SET ROLE rls_owner;
CREATE TABLE rls_tbl (id int PRIMARY KEY, tenant text, body text);
CREATE INDEX rls_tbl_body_idx ON rls_tbl (body);
INSERT INTO rls_tbl VALUES (1, 'rls_owner', 'a'), (2, 'other', 'b');
CREATE POLICY rls_tbl_isolation ON rls_tbl USING (tenant = current_user);
GRANT SELECT ON rls_tbl TO rls_admin, rls_exec, rls_noexec;
RESET ROLE;
REVOKE EXECUTE ON FUNCTION yb_index_check(oid, boolean, integer) FROM PUBLIC;
GRANT EXECUTE ON FUNCTION yb_index_check(oid, boolean, integer)
  TO rls_admin, rls_owner, rls_exec;

-- Control: RLS disabled. Every caller with EXECUTE passes; the caller without
-- EXECUTE is rejected by the function ACL. Single-snapshot mode only.
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- superuser
SET ROLE rls_admin;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- BYPASSRLS
RESET ROLE;
SET ROLE rls_owner;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- owner
RESET ROLE;
SET ROLE rls_exec;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- non-owner + EXECUTE
RESET ROLE;
SET ROLE rls_noexec;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- non-owner, no EXECUTE
RESET ROLE;

-- RLS enabled, FORCE disabled: the owner is not subject to RLS, so only the
-- non-owner with EXECUTE is rejected by the guardrail (both modes).
ALTER TABLE rls_tbl ENABLE ROW LEVEL SECURITY;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- superuser
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, false);
SET ROLE rls_admin;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- BYPASSRLS
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, false);
RESET ROLE;
SET ROLE rls_owner;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- owner (exempt)
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, false);
RESET ROLE;
SET ROLE rls_exec;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- rejected
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, false);
RESET ROLE;
SET ROLE rls_noexec;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- ACL error
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, false);
RESET ROLE;

-- RLS enabled, FORCE enabled: the owner is now subject to RLS too, so the owner
-- and the non-owner with EXECUTE are both rejected. Superuser and BYPASSRLS
-- users still bypass RLS and pass.
ALTER TABLE rls_tbl FORCE ROW LEVEL SECURITY;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- superuser
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, false);
SET ROLE rls_admin;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- BYPASSRLS
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, false);
RESET ROLE;
SET ROLE rls_owner;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- owner rejected (FORCE)
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, false);
RESET ROLE;
SET ROLE rls_exec;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- rejected
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, false);
RESET ROLE;
SET ROLE rls_noexec;
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, true); -- ACL error
SELECT yb_index_check('rls_tbl_body_idx'::regclass::oid, false);
RESET ROLE;

-- Cleanup. Restore the default PUBLIC EXECUTE on the function and drop roles.
DROP TABLE rls_tbl;
GRANT EXECUTE ON FUNCTION yb_index_check(oid, boolean, integer) TO PUBLIC;
REVOKE CREATE ON SCHEMA public FROM rls_owner;
REVOKE EXECUTE ON FUNCTION yb_index_check(oid, boolean, integer)
  FROM rls_admin, rls_owner, rls_exec;
DROP USER rls_admin, rls_owner, rls_exec, rls_noexec;

-- RLS guardrail on a partitioned index. The privilege is verified for every
-- partition up front. RLS on a leaf partition rejects the whole check
-- RLS on the root partitioned table does not
-- (a leaf without its own policy is fully readable regardless of the parent's).
CREATE TABLE rls_part (id int, tenant text, body text) PARTITION BY RANGE (id);
CREATE TABLE rls_part_1 PARTITION OF rls_part FOR VALUES FROM (1) TO (100);
CREATE TABLE rls_part_2 PARTITION OF rls_part FOR VALUES FROM (100) TO (200);
CREATE INDEX rls_part_body_idx ON rls_part (body);
INSERT INTO rls_part SELECT i, 'alice', 'b' || i FROM generate_series(1, 150) i;
CREATE ROLE rls_part_user;
GRANT ALL ON rls_part, rls_part_1, rls_part_2 TO rls_part_user;
-- RLS on the ROOT only: leaves have no policy, so a plain user may run the
-- check on the partitioned index and on each leaf.
ALTER TABLE rls_part ENABLE ROW LEVEL SECURITY;
ALTER TABLE rls_part FORCE ROW LEVEL SECURITY;
CREATE POLICY rls_part_isolation ON rls_part USING (tenant = current_user);
SET ROLE rls_part_user;
SELECT yb_index_check('rls_part_body_idx'::regclass::oid, true);
SELECT yb_index_check('rls_part_1_body_idx'::regclass::oid, true);
RESET ROLE;
-- RLS on a leaf partition: the up-front check rejects the partitioned-index
ALTER TABLE rls_part_1 ENABLE ROW LEVEL SECURITY;
ALTER TABLE rls_part_1 FORCE ROW LEVEL SECURITY;
CREATE POLICY rls_part_1_isolation ON rls_part_1 USING (tenant = current_user);
SET ROLE rls_part_user;
SELECT yb_index_check('rls_part_body_idx'::regclass::oid, true);
SELECT yb_index_check('rls_part_body_idx'::regclass::oid, false);
-- The leaf without RLS is still checkable directly; the leaf with RLS is not.
SELECT yb_index_check('rls_part_2_body_idx'::regclass::oid, true);
SELECT yb_index_check('rls_part_1_body_idx'::regclass::oid, true);
RESET ROLE;
-- Superuser bypasses RLS everywhere.
SELECT yb_index_check('rls_part_body_idx'::regclass::oid, true);
DROP TABLE rls_part;
DROP ROLE rls_part_user;

-- In multi-snapshot mode, yb_index_check() takes a new snapshot for each batch,
-- which parallel mode does not allow, so the function is PARALLEL UNSAFE: with
-- debug_parallel_query on, the plan has no Gather and the check succeeds.
CREATE TABLE idxcheck_parallel (k int PRIMARY KEY, v int);
CREATE INDEX idxcheck_parallel_v_idx ON idxcheck_parallel (v);
INSERT INTO idxcheck_parallel SELECT i, i FROM generate_series(1, 10) i;
SET debug_parallel_query = on;
EXPLAIN (COSTS OFF) SELECT yb_index_check('idxcheck_parallel_v_idx'::regclass);
SELECT yb_index_check('idxcheck_parallel_v_idx'::regclass);
RESET debug_parallel_query;
DROP TABLE idxcheck_parallel;
