CREATE TABLE t_normal (k INT PRIMARY KEY, v INT);
CREATE TEMP TABLE t_temp(k INT PRIMARY KEY, v INT);
INSERT INTO t_normal VALUES (1,1);
INSERT INTO t_temp VALUES (1,1);

-- check system columns in YbSeqScan (#18485)
explain (costs off)
/*+ SeqScan(t_normal) */ SELECT tableoid::regclass, * FROM t_normal;
/*+ SeqScan(t_normal) */ SELECT tableoid::regclass, * FROM t_normal;
/*+ SeqScan(t_normal) */ SELECT xmin, * FROM t_normal;
/*+ SeqScan(t_normal) */ SELECT xmax, * FROM t_normal;
/*+ SeqScan(t_normal) */ SELECT ctid, * FROM t_normal;

-- check system columns in YbSeqScan on temp tables
SELECT tableoid::regclass, * FROM t_temp;
SELECT xmin, * FROM t_temp;
SELECT xmax, * FROM t_temp;
SELECT ctid, * FROM t_temp;

-- aggregates of system columns are not pushed down (#18621)
CREATE TABLE t_range (k INT, v INT, PRIMARY KEY (k ASC));
INSERT INTO t_range VALUES (1, 1), (2, 2);
explain (costs off)
/*+ SeqScan(t_normal) */ SELECT min(tableoid), max(tableoid) FROM t_normal;
/*+ SeqScan(t_normal) */ SELECT min(tableoid)::regclass, max(tableoid)::regclass FROM t_normal;
explain (costs off)
/*+ IndexScan(t_range t_range_pkey) */ SELECT max(tableoid) FROM t_range WHERE k > 0;
/*+ IndexScan(t_range t_range_pkey) */ SELECT max(tableoid)::regclass FROM t_range WHERE k > 0;
-- count(tableoid) is the query in #18621. From PG 19, the planner turns it
-- into count(*), which is pushed down.
explain (costs off)
/*+ SeqScan(t_normal) */ SELECT count(tableoid) FROM t_normal;
/*+ SeqScan(t_normal) */ SELECT count(tableoid) FROM t_normal;
-- an aggregate of a user column is still pushed down
explain (costs off)
/*+ IndexScan(t_range t_range_pkey) */ SELECT max(v) FROM t_range WHERE k > 0;
DROP TABLE t_range;
