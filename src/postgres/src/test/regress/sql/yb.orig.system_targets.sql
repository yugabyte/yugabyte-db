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

-- ybctid does not exist on non-YB relations (#40434)
SELECT ybctid FROM t_temp;
SELECT t_temp.ybctid FROM t_temp;
SELECT * FROM t_temp ORDER BY ybctid;
SELECT * FROM t_temp WHERE ybctid IS NULL;
SELECT 1 FROM t_normal n, t_temp t WHERE t.ybctid=n.ybctid;
INSERT INTO t_temp VALUES (2,2) RETURNING ybctid;
UPDATE t_temp SET v = 2 RETURNING ybctid;
DELETE FROM t_temp RETURNING ybctid;
CREATE TEMP TABLE t_temp_part (k INT) PARTITION BY RANGE (k);
SELECT ybctid FROM t_temp_part;
CREATE TEMP SEQUENCE s_temp;
SELECT ybctid FROM s_temp;
CREATE SEQUENCE s_normal;
SELECT ybctid FROM s_normal;

-- ybctid still exists on YB relations
SELECT ybctid IS NOT NULL AS has_ybctid, k FROM t_normal;
