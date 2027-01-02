--
-- Plans that stay serial with yb_test_force_parallel = 'force'
--

CREATE DATABASE pctest_force_guc_negative colocation = true;
\c pctest_force_guc_negative

set yb_enable_cbo = on;
set yb_parallel_setup_cost_per_relation = 0;

-- enable parallel query for YB tables
set yb_parallel_range_rows to 1;
set yb_enable_parallel_scan_colocated = on;

set yb_enable_bitmapscan = on;

CREATE TABLE pcneg1(k int primary key, a int) WITH (colocation = true);
INSERT INTO pcneg1 SELECT i, i % 10 FROM generate_series(1, 2000) i;
ANALYZE pcneg1;

set yb_test_force_parallel = force;

-- Parallel sequential scan, for reference
EXPLAIN (costs off)
SELECT * FROM pcneg1 WHERE a = 3;

-- Parallel unsafe function
CREATE FUNCTION pcneg_unsafe(int) RETURNS int AS $$begin return $1; end$$
    LANGUAGE plpgsql PARALLEL UNSAFE;
EXPLAIN (costs off)
SELECT * FROM pcneg1 WHERE a = pcneg_unsafe(3);
DROP FUNCTION pcneg_unsafe(int);

-- No workers
set max_parallel_workers_per_gather = 0;
EXPLAIN (costs off)
SELECT * FROM pcneg1 WHERE a = 3;
reset max_parallel_workers_per_gather;

-- Row locks
EXPLAIN (costs off)
SELECT * FROM pcneg1 WHERE a = 3 FOR UPDATE;

-- Temporary table
CREATE TEMP TABLE pcneg_temp(k int, a int);
INSERT INTO pcneg_temp SELECT i, i % 10 FROM generate_series(1, 2000) i;
ANALYZE pcneg_temp;
EXPLAIN (costs off)
SELECT * FROM pcneg_temp WHERE a = 3;

-- Temporary table and YB table: parallel scan of the YB table only
EXPLAIN (costs off)
SELECT * FROM pcneg1 WHERE a = 3
UNION ALL
SELECT * FROM pcneg_temp WHERE a = 3;

---
--- partitioned tables
---
CREATE TABLE pcneg_p(k int, a int, b int, PRIMARY KEY (k ASC))
    PARTITION BY RANGE (k);
CREATE TABLE pcneg_p1 PARTITION OF pcneg_p FOR VALUES FROM (1) TO (2001);
CREATE TABLE pcneg_p2 PARTITION OF pcneg_p FOR VALUES FROM (2001) TO (4001);
CREATE TABLE pcneg_p3 PARTITION OF pcneg_p FOR VALUES FROM (4001) TO (6001);
CREATE INDEX NONCONCURRENTLY ON pcneg_p(a ASC);
CREATE INDEX NONCONCURRENTLY ON pcneg_p(b ASC);
INSERT INTO pcneg_p
    SELECT i, i % 500, (i * 7) % 400 FROM generate_series(1, 6000) i;
ANALYZE pcneg_p;

-- Parallel sequential scan of each partition, for reference
EXPLAIN (costs off)
SELECT * FROM pcneg_p WHERE a = 5 OR b = 7;

-- Parallel sequential scan disabled: bitmap scan of each partition
set enable_seqscan = off;
EXPLAIN (costs off)
SELECT * FROM pcneg_p WHERE a = 5 OR b = 7;
reset enable_seqscan;

DROP TABLE pcneg1;
DROP TABLE pcneg_temp;
DROP TABLE pcneg_p;
