--
-- See yb_merge_scan_schedule for details about the test.
--

\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/merge_scan_setup.sql'
\i :filename

-- No order
-- Merge scan should not be used.
\set query ':explain :Q SELECT * FROM parent WHERE r1 IN (0, 1, 2, 3) LIMIT 5;'
\i :run_query

-- Forward scan
\set query ':P :Q SELECT * FROM parent WHERE r1 IN (0, 1, 2, 3) ORDER BY r2, r3, p1, p2, n LIMIT 5;'
\i :run_query

-- Backward scan
\set query ':P :Q SELECT * FROM parent WHERE r1 IN (0, 1, 2, 3) ORDER BY r2 DESC, r3 DESC, p1 DESC, p2 DESC, n LIMIT 5;'
\i :run_query

-- DISTINCT on the SAOP column, partitioned table in a join
-- Planning must not fail.  The planner costs a copy of a partition's merge scan
-- path, which the chosen plan does not use (#40820).
CREATE TABLE part_tbl (r1 int, r2 int, r3 int, PRIMARY KEY (r1 ASC, r2 ASC, r3 ASC))
PARTITION BY RANGE (r1);
CREATE TABLE part_tbl1 PARTITION OF part_tbl FOR VALUES FROM (MINVALUE) TO (2);
CREATE TABLE part_tbl2 PARTITION OF part_tbl FOR VALUES FROM (2) TO (MAXVALUE);
INSERT INTO part_tbl SELECT i % 4, i % 7, i FROM generate_series(1, 2000) i;
CREATE TABLE join_tbl (x int, y int, PRIMARY KEY (x ASC, y ASC));
INSERT INTO join_tbl SELECT i % 4, i FROM generate_series(1, 200) i;
ANALYZE part_tbl, join_tbl;
\set query ':P :Q SELECT DISTINCT a.r2, a.r1 FROM part_tbl a JOIN join_tbl b ON b.x = a.r1 WHERE a.r1 IN (0, 1, 2) ORDER BY a.r2, a.r1 LIMIT 5;'
\i :run_query
DROP TABLE part_tbl, join_tbl;

--
-- Partitioned index
--
CREATE INDEX ON parent (p2 ASC, r2, p1, r3, r1);

-- No order
-- Merge scan should not be used.
\set query ':explain :Q SELECT * FROM parent WHERE p2 IN (0, 1, 2, 3) LIMIT 5;'
\i :run_query

-- Forward scan
\set query ':P :Q SELECT * FROM parent WHERE p2 IN (0, 1, 2, 3) ORDER BY r2, p1, r3, r1, n LIMIT 5;'
\i :run_query

-- Backward scan
\set query ':P :Q SELECT * FROM parent WHERE p2 IN (0, 1, 2, 3) ORDER BY r2 DESC, p1 DESC, r3 DESC, r1 DESC, n LIMIT 5;'
\i :run_query

-- (Drop this index)
DROP INDEX parent_p2_r2_p1_r3_r1_idx;
