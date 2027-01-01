\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set P1 ':explain'
\set P2
\set explain 'EXPLAIN (COSTS OFF)'

--
-- YB tests for locking
--

CREATE TABLE yb_locks_t (k int PRIMARY KEY);
INSERT INTO yb_locks_t VALUES (1),(2),(3),(4),(5);

CREATE TABLE yb_locks_t2 (k1 int, k2 int, k3 int, v int, PRIMARY KEY(k1, k2, k3));
INSERT INTO yb_locks_t2 VALUES (1,2,3,4),(5,6,7,8);

CREATE TABLE yb_locks_tasc (k int, PRIMARY KEY (k ASC));
INSERT INTO yb_locks_tasc VALUES (1),(2),(3);

SET yb_lock_pk_single_rpc TO ON;

-- Test plain (unlocked case).
\set query ':P SELECT * FROM yb_locks_t WHERE k=5;'
\i :run_query

-- Test single-RPC select+lock (no LockRows node).
\set query ':P SELECT * FROM yb_locks_t WHERE k=5 FOR UPDATE;'
\i :run_query

-- Test other types of locking.
\set query ':P SELECT * FROM yb_locks_t WHERE k=5 FOR SHARE;'
\i :run_query

\set query ':P SELECT * FROM yb_locks_t WHERE k=5 FOR NO KEY UPDATE;'
\i :run_query

\set query ':P SELECT * FROM yb_locks_t WHERE k=5 FOR KEY SHARE;'
\i :run_query

-- Test LockRows node (more RPCs), and scan is unlocked.
\set query ':P SELECT * FROM yb_locks_t FOR UPDATE;'
\i :run_query

-- Test with multi-column primary key.
\set query ':P SELECT * FROM yb_locks_t2 WHERE k1=1 AND k2=2 AND k3=3 FOR UPDATE;'
\i :run_query

-- Test with partial column set for primary key (should use LockRows).
\set query ':P SELECT * FROM yb_locks_t2 WHERE k1=1 AND k2=2 FOR UPDATE;'
\i :run_query

-- Test LockRows node is used for join.
\set query ':P SELECT * FROM yb_locks_t2, yb_locks_t WHERE yb_locks_t2.k1 = yb_locks_t.k FOR UPDATE;'
\i :run_query

-- Test LockRows node is used with ASC table when YB Sequential Scan is used.
\set Q1 '/*+ SeqScan(yb_locks_tasc) */'
\set query ':P :Q1 SELECT * FROM yb_locks_tasc WHERE k=1 FOR UPDATE;'
\i :run_query

-- In isolation level SERIALIZABLE, all locks are done during scans.
BEGIN ISOLATION LEVEL SERIALIZABLE;

-- Test same locking as for REPEATABLE READ (default isolation).
\set query ':P SELECT * FROM yb_locks_t WHERE k=5 FOR UPDATE;'
\i :run_query

-- Test no LockRows node for sequential scan.
\set query ':P SELECT * FROM yb_locks_t FOR UPDATE;'
\i :run_query

-- Test no LockRows node for join.
\set query ':P SELECT * FROM yb_locks_t2, yb_locks_t WHERE yb_locks_t2.k1 = yb_locks_t.k FOR UPDATE;'
\i :run_query

-- Test locking, and no LockRows node, when using an ASC table and YB Sequential Scan.
-- (No WHERE clause.)
\set Q1 '/*+ SeqScan(yb_locks_tasc) */'
\set query ':P :Q1 SELECT * FROM yb_locks_tasc FOR UPDATE;'
\i :run_query

-- For an ASC table, should lock inline, with no LockRows node.
\set query ':P SELECT * FROM yb_locks_tasc ORDER BY k FOR UPDATE;'
\i :run_query

COMMIT;

-- Test with single-RPC select+lock turned off.
SET yb_lock_pk_single_rpc TO OFF;

\set query ':P SELECT * FROM yb_locks_t WHERE k=5 FOR UPDATE;'
\i :run_query

-- Test that with the yb_lock_pk_single_rpc off, SERIALIZABLE still locks during the scan
-- (no LockRows).
BEGIN ISOLATION LEVEL SERIALIZABLE;
\set query ':P SELECT * FROM yb_locks_t WHERE k=5 FOR UPDATE;'
\i :run_query
COMMIT;

SET yb_lock_pk_single_rpc TO ON;

CREATE INDEX ON yb_locks_t2 (v);

-- Test with an index. We use a LockRows node for an index.
\set query ':P SELECT * FROM yb_locks_t2 WHERE v=4 FOR UPDATE;'
\i :run_query

-- Test only the indexed column.
\set query ':P SELECT v FROM yb_locks_t2 WHERE v=4 FOR UPDATE;'
\i :run_query

-- Isolation level SERIALIZABLE still locks with the scan though (no LockRows).
BEGIN ISOLATION LEVEL SERIALIZABLE;

\set query ':P SELECT * FROM yb_locks_t2 WHERE v=4 FOR UPDATE;'
\i :run_query

COMMIT;

-- Test partitions.
CREATE TABLE yb_locks_partition (a char PRIMARY KEY) PARTITION BY LIST (a);
CREATE TABLE yb_locks_partition_default PARTITION OF yb_locks_partition DEFAULT;
CREATE TABLE yb_locks_partition_a PARTITION OF yb_locks_partition FOR VALUES IN ('a');

EXPLAIN (COSTS OFF) SELECT * FROM yb_locks_partition WHERE a = 'a' FOR UPDATE;
EXPLAIN (COSTS OFF) SELECT * FROM yb_locks_partition WHERE a = 'b' FOR UPDATE;

BEGIN ISOLATION LEVEL SERIALIZABLE;
EXPLAIN (COSTS OFF) SELECT * FROM yb_locks_partition WHERE a = 'a' FOR UPDATE;
COMMIT;

-- Test JSON.
EXPLAIN (COSTS OFF, FORMAT JSON)
SELECT * FROM yb_locks_t WHERE k=5 FOR UPDATE;

-- Test single-RPC select+lock under the cost model: the planner chooses it, and the
-- scan has the same cost with yb_lock_pk_single_rpc on and off (#41130).
SET yb_enable_cbo TO ON;
EXPLAIN (COSTS OFF) SELECT * FROM yb_locks_t WHERE k=5 FOR UPDATE;
CREATE FUNCTION yb_locks_scan_cost(single_rpc text, query text) RETURNS text
LANGUAGE plpgsql AS $$
DECLARE
  plan jsonb;
BEGIN
  PERFORM set_config('yb_lock_pk_single_rpc', single_rpc, true);
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || query INTO plan;
  RETURN jsonb_path_query_first(plan, 'strict $.**{0 to last} ? (@."Node Type" == "Index Scan")')
         ->>'Total Cost';
END
$$;
SELECT yb_locks_scan_cost('on', query) = yb_locks_scan_cost('off', query) AS same_cost
FROM (VALUES ('SELECT * FROM yb_locks_t WHERE k=5 FOR UPDATE')) q(query);
RESET yb_enable_cbo;
DROP FUNCTION yb_locks_scan_cost;

-- Test that prepared statements made in isolation level RR with a LockRows node do not
-- crash when executed in isolation level SERIALIZABLE.
SET yb_lock_pk_single_rpc TO OFF;
-- Store prepared plans right away.
SET yb_test_planner_custom_plan_threshold to 1;
PREPARE yb_locks_plan_rr (int) AS SELECT * FROM yb_locks_t WHERE k=$1 FOR UPDATE;
\set query 'EXECUTE yb_locks_plan_rr(1);'
:query
-- The $1 in the EXPLAIN output tells you it's a stored plan.
\set query ':explain EXECUTE yb_locks_plan_rr(1);'
:query

BEGIN ISOLATION LEVEL SERIALIZABLE;
-- The LockRows node has a "no-op" annotation.
\set query ':P EXECUTE yb_locks_plan_rr(1);'
\i :run_query
-- In JSON mode, the LockRows node has an "Executes" field set to false.
EXPLAIN (COSTS OFF, FORMAT JSON)
EXECUTE yb_locks_plan_rr(1);
COMMIT;

-- Test that prepared statements made in isolation level SERIALIZABLE, but for a PK, are
-- able to lock PK when run in RR and RC.
SET yb_lock_pk_single_rpc TO ON;
BEGIN ISOLATION LEVEL SERIALIZABLE;
PREPARE yb_locks_plan_ser (int) AS SELECT * FROM yb_locks_t WHERE k=$1 FOR UPDATE;
\set query ':P EXECUTE yb_locks_plan_ser(1);'
\i :run_query
COMMIT;

\set query ':P EXECUTE yb_locks_plan_ser(1);'
\i :run_query

-- Test that prepared statements made in isolation level SERIALIZABLE, for a non-PK, have
-- a LockRows node that functions in RR and RC.
BEGIN ISOLATION LEVEL SERIALIZABLE;
PREPARE yb_locks_plan_ser_all (int) AS SELECT * FROM yb_locks_t FOR UPDATE;
\set query ':P EXECUTE yb_locks_plan_ser_all(1);'
\i :run_query
COMMIT;
\set query ':P EXECUTE yb_locks_plan_ser_all(1);'
\i :run_query

-- Reset
SET yb_lock_pk_single_rpc TO DEFAULT;
SET yb_test_planner_custom_plan_threshold TO DEFAULT;
DROP TABLE yb_locks_t, yb_locks_t2, yb_locks_tasc, yb_locks_partition;
