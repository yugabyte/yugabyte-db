--
-- PARALLEL queries to range sharded tables
--

-- create tables
CREATE TABLE pctest1(k int, a int, b int, c int, d text, primary key(k asc)) SPLIT AT VALUES ((300), (900));
CREATE TABLE pctest2(k int, a int, b int, c int, d text, primary key(k asc));
CREATE UNIQUE INDEX ON pctest1(a asc) SPLIT AT VALUES ((100), (700));
CREATE INDEX ON pctest1(c asc);
CREATE INDEX ON pctest2(b asc);
INSERT INTO pctest1
    SELECT i, 1000 - i, i/3, i%50, 'Value' || i::text FROM generate_series(1, 1000) i;
INSERT INTO pctest2
    SELECT i, 200 + i, i/5, i%10, 'Other value ' || i::text FROM generate_series(1, 200) i;
ANALYZE pctest1, pctest2;

set yb_enable_parallel_scan_range_sharded to true;
-- set smaller parallel interval to produce more ranges
set yb_parallel_range_size to 1024;

-- enable parallel query for YB tables
set yb_parallel_range_rows to 1;
set yb_enable_cbo = on;
-- This file checks the shape of parallel plans, not the planner's choice
-- between them, so the worker launch cost per relation is left out.
set yb_parallel_setup_cost_per_relation = 0;

-- parallel bitmap scan not supported yet
set enable_bitmapscan = false;

-- Parallel sequential scan
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 WHERE d LIKE 'Value_9';
/*+ Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 WHERE d LIKE 'Value_9';

-- with aggregates
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT count(*) FROM pctest1 WHERE d LIKE 'Value_9';
/*+ Parallel(pctest1 2 hard) */
SELECT count(*) FROM pctest1 WHERE d LIKE 'Value_9';

-- with sort
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 WHERE d LIKE 'Value_9' ORDER BY b DESC;
/*+ Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 WHERE d LIKE 'Value_9' ORDER BY b DESC;

-- with grouping
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT b, count(*) FROM pctest1 WHERE d LIKE 'Value9%' GROUP BY b;
/*+ Parallel(pctest1 2 hard) */
SELECT b, count(*) FROM pctest1 WHERE d LIKE 'Value9%' GROUP BY b;

-- Parallel index scan
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 WHERE k < 10;
/*+ Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 WHERE k < 10;

/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 WHERE k > 950;
/*+ Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 WHERE k > 950;

-- with sort
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 WHERE d LIKE 'Value_9' ORDER BY k;
/*+ Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 WHERE d LIKE 'Value_9' ORDER BY k;

/*+ IndexScan(pctest1 pctest1_pkey) Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 WHERE d LIKE 'Value_9' ORDER BY k DESC;
/*+ IndexScan(pctest1 pctest1_pkey) Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 WHERE d LIKE 'Value_9' ORDER BY k DESC;

--secondary index
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 WHERE c = 10;
/*+ Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 WHERE c = 10;

--secondary index
set enable_sort to false;
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 ORDER BY a LIMIT 10;
/*+ Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 ORDER BY a LIMIT 10;

/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 ORDER BY a DESC LIMIT 10;
/*+ Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 ORDER BY a DESC LIMIT 10;
reset enable_sort;

-- with aggregates
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT count(*) FROM pctest1 WHERE k > 123;
/*+ Parallel(pctest1 2 hard) */
SELECT count(*) FROM pctest1 WHERE k > 123;

-- index only
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT a FROM pctest1 WHERE a < 10;
/*+ Parallel(pctest1 2 hard) */
SELECT a FROM pctest1 WHERE a < 10;

-- with grouping
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT c, count(*) FROM pctest1 WHERE c > 40 GROUP BY c;
/*+ Parallel(pctest1 2 hard) */
SELECT c, count(*) FROM pctest1 WHERE c > 40 GROUP BY c;

-- Joins
-- Nest loop
/*+
  Set(enable_mergejoin off) Set(enable_hashjoin off)
  Set(yb_bnl_batch_size 1) Set(enable_material off)
*/
EXPLAIN (costs off)
SELECT pctest1.* FROM pctest1, pctest2
  WHERE pctest1.a = pctest2.b and pctest1.a % 10 = 0;
/*+
  Set(enable_mergejoin off) Set(enable_hashjoin off)
  Set(yb_bnl_batch_size 1) Set(enable_material off)
*/
SELECT pctest1.* FROM pctest1, pctest2
  WHERE pctest1.a = pctest2.b and pctest1.a % 10 = 0;
-- Keep Gather Merge over a sorted BNL on record; the copy in the parallel
-- hints section shows the Sort variant.
EXPLAIN (costs off)
/*+YbBatchedNL(pctest1 pctest2) Parallel(pctest1 2 hard) Set(enable_sort off)*/
SELECT pctest1.*, pctest2.k FROM pctest1, pctest2
  WHERE pctest1.c = 42 AND pctest1.k = pctest2.k ORDER BY pctest1.k;
/*+YbBatchedNL(pctest1 pctest2) Parallel(pctest1 2 hard) Set(enable_sort off)*/
SELECT pctest1.*, pctest2.k FROM pctest1, pctest2
  WHERE pctest1.c = 42 AND pctest1.k = pctest2.k ORDER BY pctest1.k;

-- Hash join
set enable_mergejoin to false;
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
EXPLAIN (costs off)
SELECT pctest1.k, pctest2.k FROM pctest1 JOIN pctest2 USING (a, c);
-- Sort outside a materialized CTE: the Gather on top returns rows in worker
-- order, and ORDER BY in the query itself could change the plan above.
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
WITH r AS MATERIALIZED (
SELECT pctest1.k, pctest2.k FROM pctest1 JOIN pctest2 USING (a, c)
) SELECT * FROM r ORDER BY 1;
reset enable_mergejoin;

-- Merge join
set enable_hashjoin to false;
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
EXPLAIN (costs off)
SELECT pctest1.*, pctest2.k FROM pctest1, pctest2
  WHERE pctest1.c = 42 AND pctest1.k = pctest2.k ORDER BY pctest1.k;
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
SELECT pctest1.*, pctest2.k FROM pctest1, pctest2
  WHERE pctest1.c = 42 AND pctest1.k = pctest2.k ORDER BY pctest1.k;
reset enable_hashjoin;

-- Subquery
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
EXPLAIN (costs off)
SELECT x, d FROM
  (SELECT pctest1.* FROM pctest1, pctest2
     WHERE pctest1.k = pctest2.k AND pctest1.c = pctest2.c) ss RIGHT JOIN
  (values (15),(16),(17)) v(x) on ss.b = v.x ORDER BY x;
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
SELECT x, d FROM
  (SELECT pctest1.* FROM pctest1, pctest2
     WHERE pctest1.k = pctest2.k AND pctest1.c = pctest2.c) ss RIGHT JOIN
  (values (15),(16),(17)) v(x) on ss.b = v.x ORDER BY x;

/*+
  Parallel(pctest1 2 hard) Parallel(pctest2 2 hard)
  Parallel(pctest3 2 hard) Parallel(pctest4 2 hard)
 */
EXPLAIN (costs off)
SELECT * FROM
  (SELECT pctest1.* FROM pctest1, pctest2
     WHERE pctest1.k = pctest2.k AND pctest1.c = pctest2.c) s1 JOIN
  (SELECT pctest4.* FROM pctest1 pctest3, pctest2 pctest4
     WHERE pctest3.k = pctest4.k AND pctest3.b = pctest4.b) s2 ON s1.b = s2.c;
-- Sort outside a materialized CTE: the Gather on top returns rows in worker
-- order, and ORDER BY in the query itself could change the plan above.
/*+
  Parallel(pctest1 2 hard) Parallel(pctest2 2 hard)
  Parallel(pctest3 2 hard) Parallel(pctest4 2 hard)
 */
WITH r AS MATERIALIZED (
SELECT * FROM
  (SELECT pctest1.* FROM pctest1, pctest2
     WHERE pctest1.k = pctest2.k AND pctest1.c = pctest2.c) s1 JOIN
  (SELECT pctest4.* FROM pctest1 pctest3, pctest2 pctest4
     WHERE pctest3.k = pctest4.k AND pctest3.b = pctest4.b) s2 ON s1.b = s2.c
) SELECT * FROM r ORDER BY 1;

-- no parallelism
EXPLAIN (costs off)
SELECT * from pctest2
  WHERE b < (SELECT avg(b) / 20 FROM pctest1 WHERE c = pctest2.c);
SELECT * from pctest2
  WHERE b < (SELECT avg(b) / 20 FROM pctest1 WHERE c = pctest2.c);

-- passing parameters to workers
/*+ Parallel(pctest1 2 hard)  Parallel(pctest1_1 2 hard) Parallel(pctest2 2 hard) */
EXPLAIN (costs off)
SELECT * from pctest2
  WHERE c IN (SELECT b FROM pctest1 WHERE d LIKE 'Value_9')
    AND b < (SELECT avg(b) FROM pctest1 WHERE d LIKE 'Value_9');
-- Sort outside a materialized CTE: the Gather on top returns rows in worker
-- order, and ORDER BY in the query itself could change the plan above.
/*+ Parallel(pctest1 2 hard)  Parallel(pctest1_1 2 hard) Parallel(pctest2 2 hard) */
WITH r AS MATERIALIZED (
SELECT * from pctest2
  WHERE c IN (SELECT b FROM pctest1 WHERE d LIKE 'Value_9')
    AND b < (SELECT avg(b) FROM pctest1 WHERE d LIKE 'Value_9')
) SELECT * FROM r ORDER BY 1;

-- test rescan cases
set enable_material = false;

/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
select * from
  (SELECT count(*) FROM pctest1 WHERE b > 10) ss
  right join (values (1),(2),(3)) v(x) on true;
select * from
  (SELECT count(*) FROM pctest1 WHERE b > 10) ss
  right join (values (1),(2),(3)) v(x) on true;

/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
select * from
  (SELECT count(*) FROM pctest1 WHERE c > 10) ss
  right join (values (1),(2),(3)) v(x) on true;
select * from
  (SELECT count(*) FROM pctest1 WHERE c > 10) ss
  right join (values (1),(2),(3)) v(x) on true;

reset enable_material;

-- Modify table (no parallelism)
EXPLAIN (costs off)
UPDATE pctest1 SET b = 0 WHERE d LIKE 'Value_9';
UPDATE pctest1 SET b = 0 WHERE d LIKE 'Value_9';
SELECT count(*) FROM pctest1 WHERE b = 0;

EXPLAIN (costs off)
DELETE FROM pctest1 WHERE d LIKE 'Value_8';
DELETE FROM pctest1 WHERE d LIKE 'Value_8';
SELECT count(*) FROM pctest1;

-- index scan with aggregates pushdown such that #atts being pushed down > #atts in relation
CREATE TABLE pctest3(k int, a int unique, primary key(k asc));
INSERT INTO pctest3 SELECT i, i FROM generate_series(1, 1000) i;
ANALYZE pctest3;
/*+ Parallel(pctest3 2 hard) */
EXPLAIN (costs off) SELECT count(*), max(k), min(k) FROM pctest3 WHERE k > 123;
/*+ Parallel(pctest3 2 hard) */
SELECT count(*), max(k), min(k) FROM pctest3 WHERE k > 123;

-- Parallel index scan
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 WHERE k < 10;
/*+ Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 WHERE k < 10;

/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 WHERE d LIKE 'Value_9' ORDER BY k;
/*+ Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 WHERE d LIKE 'Value_9' ORDER BY k;

--secondary index
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 WHERE c = 10;
/*+ Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 WHERE c = 10;

--secondary index
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT * FROM pctest1 ORDER BY a LIMIT 10;
/*+ Parallel(pctest1 2 hard) */
SELECT * FROM pctest1 ORDER BY a LIMIT 10;

-- with aggregates
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT count(*) FROM pctest1 WHERE k > 123;
/*+ Parallel(pctest1 2 hard) */
SELECT count(*) FROM pctest1 WHERE k > 123;

-- index only
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT a FROM pctest1 WHERE a < 10;
/*+ Parallel(pctest1 2 hard) */
SELECT a FROM pctest1 WHERE a < 10;

-- with grouping
/*+ Parallel(pctest1 2 hard) */
EXPLAIN (costs off)
SELECT c, count(*) FROM pctest1 WHERE c > 40 GROUP BY c;
/*+ Parallel(pctest1 2 hard) */
SELECT c, count(*) FROM pctest1 WHERE c > 40 GROUP BY c;

-- Joins
-- Nest loop
/*+
  Parallel(pctest1 2 hard) Parallel(pctest2 2 hard)
  Set(enable_mergejoin off) Set(enable_hashjoin off)
  Set(yb_bnl_batch_size 1) Set(enable_material off)
*/
EXPLAIN (costs off)
SELECT pctest1.* FROM pctest1, pctest2
  WHERE pctest1.a = pctest2.b and pctest1.a % 10 = 0;
/*+
  Parallel(pctest1 2 hard) Parallel(pctest2 2 hard)
  Set(enable_mergejoin off) Set(enable_hashjoin off)
  Set(yb_bnl_batch_size 1) Set(enable_material off)
*/
SELECT pctest1.* FROM pctest1, pctest2
  WHERE pctest1.a = pctest2.b and pctest1.a % 10 = 0;
EXPLAIN (costs off)
/*+YbBatchedNL(pctest1 pctest2) Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */ SELECT pctest1.*, pctest2.k FROM pctest1, pctest2
  WHERE pctest1.c = 42 AND pctest1.k = pctest2.k ORDER BY pctest1.k;
/*+YbBatchedNL(pctest1 pctest2) Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */ SELECT pctest1.*, pctest2.k FROM pctest1, pctest2
  WHERE pctest1.c = 42 AND pctest1.k = pctest2.k ORDER BY pctest1.k;

-- Hash join
set enable_mergejoin to false;
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
EXPLAIN (costs off)
SELECT pctest1.k, pctest2.k FROM pctest1 JOIN pctest2 USING (a, c) ORDER BY pctest1.k, pctest2.k;
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
SELECT pctest1.k, pctest2.k FROM pctest1 JOIN pctest2 USING (a, c) ORDER BY pctest1.k, pctest2.k;
reset enable_mergejoin;

-- Merge join
set enable_hashjoin to false;
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
EXPLAIN (costs off)
SELECT pctest1.*, pctest2.k FROM pctest1, pctest2
  WHERE pctest1.c = 42 AND pctest1.k = pctest2.k ORDER BY pctest1.k;
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
SELECT pctest1.*, pctest2.k FROM pctest1, pctest2
  WHERE pctest1.c = 42 AND pctest1.k = pctest2.k ORDER BY pctest1.k;
reset enable_hashjoin;

-- Subquery
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
EXPLAIN (costs off)
SELECT x, d FROM
  (SELECT pctest1.* FROM pctest1, pctest2
     WHERE pctest1.k = pctest2.k AND pctest1.c = pctest2.c) ss RIGHT JOIN
  (values (15),(16),(17)) v(x) on ss.b = v.x ORDER BY x;
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
SELECT x, d FROM
  (SELECT pctest1.* FROM pctest1, pctest2
     WHERE pctest1.k = pctest2.k AND pctest1.c = pctest2.c) ss RIGHT JOIN
  (values (15),(16),(17)) v(x) on ss.b = v.x ORDER BY x;

/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
EXPLAIN (costs off)
SELECT * FROM
  (SELECT pctest1.* FROM pctest1, pctest2
     WHERE pctest1.k = pctest2.k AND pctest1.c = pctest2.c) s1 JOIN
  (SELECT pctest2.* FROM pctest1, pctest2
     WHERE pctest1.k = pctest2.k AND pctest1.b = pctest2.b) s2 ON s1.b = s2.c;
-- Sort outside a materialized CTE: the Gather on top returns rows in worker
-- order, and ORDER BY in the query itself could change the plan above.
/*+ Parallel(pctest1 2 hard) Parallel(pctest2 2 hard) */
WITH r AS MATERIALIZED (
SELECT * FROM
  (SELECT pctest1.* FROM pctest1, pctest2
     WHERE pctest1.k = pctest2.k AND pctest1.c = pctest2.c) s1 JOIN
  (SELECT pctest2.* FROM pctest1, pctest2
     WHERE pctest1.k = pctest2.k AND pctest1.b = pctest2.b) s2 ON s1.b = s2.c
) SELECT * FROM r ORDER BY 1;

-- index only scan with aggregates pushdown such that #atts being pushed down > #atts in relation
/*+ Parallel(pctest3 3 hard) */
EXPLAIN (costs off) SELECT count(*), max(a), min(a) FROM pctest3 WHERE a > 123;
/*+ Parallel(pctest3 3 hard) */
SELECT count(*), max(a), min(a) FROM pctest3 WHERE a > 123;

-- #32778: parallel scan rescan with leader participation disabled
set enable_material = off;
set parallel_leader_participation = off;
-- The cpu_operator_cost bump up below is to increase the cost of the regular scan and make the parallel scan more attractive.
-- Without it optimizer sticks to the regular scan, despite the Parallel hint.
EXPLAIN (costs off)
/*+ IndexScan(pctest1 pctest1_pkey) Parallel(pctest1 2 hard) Set(cpu_operator_cost 1.0) */ SELECT * FROM (SELECT count(*) FROM pctest1 WHERE pctest1.k > (SELECT min(a) FROM pctest2)) ss RIGHT JOIN (VALUES (1),(2),(3)) v(x) ON true;
/*+ IndexScan(pctest1 pctest1_pkey) Parallel(pctest1 2 hard) Set(cpu_operator_cost 1.0) */ SELECT * FROM (SELECT count(*) FROM pctest1 WHERE pctest1.k > (SELECT min(a) FROM pctest2)) ss RIGHT JOIN (VALUES (1),(2),(3)) v(x) ON true;
EXPLAIN (costs off)
/*+ SeqScan(pctest1) Parallel(pctest1 2 hard) Set(cpu_operator_cost 1.0) */ SELECT * FROM (SELECT count(*) FROM pctest1 WHERE pctest1.k > (SELECT min(a) FROM pctest2)) ss RIGHT JOIN (VALUES (1),(2),(3)) v(x) ON true;
/*+ SeqScan(pctest1) Parallel(pctest1 2 hard) Set(cpu_operator_cost 1.0) */ SELECT * FROM (SELECT count(*) FROM pctest1 WHERE pctest1.k > (SELECT min(a) FROM pctest2)) ss RIGHT JOIN (VALUES (1),(2),(3)) v(x) ON true;
reset enable_material;
reset parallel_leader_participation;

DROP TABLE pctest1;
DROP TABLE pctest2;
DROP TABLE pctest3;

-- #32676: Parallel scan with a row condition including the split point
CREATE TABLE t32676 (a int, b int, v int, PRIMARY KEY (a ASC, b ASC)) SPLIT AT VALUES ((500,500));
INSERT INTO t32676 SELECT i/1000, i%1000, i FROM generate_series(1, 1000000) i;
EXPLAIN (costs off)
SELECT count(*) FROM t32676 WHERE (a,b) <= (500,500);
SELECT count(*) FROM t32676 WHERE (a,b) <= (500,500);
set yb_test_force_parallel=force;
EXPLAIN (costs off)
SELECT count(*) FROM t32676 WHERE (a,b) <= (500,500);
SELECT count(*) FROM t32676 WHERE (a,b) <= (500,500);
DROP TABLE t32676;
