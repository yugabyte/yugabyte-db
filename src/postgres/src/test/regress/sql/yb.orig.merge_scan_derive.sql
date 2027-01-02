--
-- Test YB's automatic insertion of scalar-array-op conditions for merge scan.
--

\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/merge_scan_setup.sql'
\i :filename

\set off '/*+Set(enable_parallel_append off) Set(yb_max_merge_scan_streams 0)*/'
\set on '/*+Set(enable_parallel_append off) Set(yb_max_merge_scan_streams 64)*/'

SET yb_enable_derived_saops = true;

--
-- Derive from generated column
--

-- No order
-- Merge scan should not be used.
\set query ':explain :Q SELECT * FROM bkt_tbl;'
\i :run_query

-- No limit
\set query ':explain :Q SELECT * FROM bkt_tbl ORDER BY r1, r2, r3;'
\i :run_query

-- Forward scan
\set query ':P :Q SELECT * FROM bkt_tbl ORDER BY r1, r2, r3, n LIMIT 5;'
\i :run_query

-- Backward scan
\set query ':P :Q SELECT * FROM bkt_tbl ORDER BY r1 DESC, r2 DESC, r3 DESC, n LIMIT 5;'
\i :run_query

-- DISTINCT
\set query ':P :Q SELECT DISTINCT r1, r2, r3 FROM bkt_tbl ORDER BY r1, r2, r3 LIMIT 5;'
\i :run_query

-- GROUP BY
\set query ':P :Q SELECT COUNT(*), r1, r2, r3 FROM bkt_tbl GROUP BY r1, r2, r3 ORDER BY r1, r2, r3 LIMIT 5;'
\i :run_query

-- Explicit SAOP smaller than derived SAOP
\set query ':P :Q SELECT r1, r2, r3, n, bkt FROM bkt_tbl WHERE bkt IN (1, 2) ORDER BY r1, r2, r3, n LIMIT 5;'
\i :run_query

-- Explicit SAOP larger than derived SAOP
\set query ':P :Q SELECT r1, r2, r3, n, bkt FROM bkt_tbl WHERE bkt IN (1, 2, 3, 4) ORDER BY r1, r2, r3, n LIMIT 5;'
\i :run_query

CREATE INDEX NONCONCURRENTLY ON bkt_tbl (bkt ASC, r3, r2, r1)
SPLIT AT VALUES (
    (1),
    (2),
    (2, 2),
    (2, 2, 2),
    (2, 2, 2, 2),
    (3));

-- No limit
-- TODO(#29078): this likely should use merge scan.
\set query ':explain :Q SELECT * FROM bkt_tbl ORDER BY r3, r2, r1;'
\i :run_query

-- Forward scan
\set query ':P :Q SELECT * FROM bkt_tbl ORDER BY r3, r2, r1, n LIMIT 5;'
\i :run_query

-- Backward scan
\set query ':P :Q SELECT * FROM bkt_tbl ORDER BY r3 DESC, r2 DESC, r1 DESC, n LIMIT 5;'
\i :run_query

--
-- Derive from secondary index expression, expression being a prefix
--
CREATE INDEX NONCONCURRENTLY ON r5n ((yb_hash_code(r2, r3, r4) % 3) ASC, r2, r3, r4)
SPLIT AT VALUES (
    (1),
    (2),
    (2, 2),
    (2, 2, 2),
    (2, 2, 2, 2),
    (3));
ANALYZE r5n;

-- No limit
-- TODO(#29078): this likely should use merge scan.
\set query ':explain :Q SELECT * FROM r5n ORDER BY r2, r3;'
\i :run_query

-- Forward scan
\set query ':P :Q SELECT * FROM r5n ORDER BY r2, r3, n LIMIT 5;'
\i :run_query

-- Explicit SAOP smaller than derived SAOP
\set query ':P :Q SELECT r2, r3, n, yb_hash_code(r2, r3, r4) % 3 FROM r5n WHERE yb_hash_code(r2, r3, r4) % 3 in (0, 2) ORDER BY r2, r3, n LIMIT 5;'
\i :run_query

-- Explicit SAOP larger than derived SAOP
\set query ':P :Q SELECT r2, r3, n, yb_hash_code(r2, r3, r4) % 3 FROM r5n WHERE yb_hash_code(r2, r3, r4) % 3 in (0, 2, 4, 8) ORDER BY r2, r3, n LIMIT 5;'
\i :run_query

-- Expression bound to constant
-- Merge scan should not be used.
\set query ':explain :Q SELECT yb_hash_code(r2, r3, r4) % 3, r2, r3, n FROM r5n WHERE yb_hash_code(r2, r3, r4) % 3 = 1 ORDER BY r2, r3, n LIMIT 5;'
\i :run_query

-- Range filter; no ORDER BY
-- Merge scan should not be used.
\set query ':explain :Q SELECT * FROM r5n WHERE r2 > 1 LIMIT 5;'
\i :run_query

-- (Drop this index)
DROP INDEX r5n_expr_r2_r3_r4_idx;

--
-- Derive from secondary index expression, expression not being a prefix
--
CREATE INDEX NONCONCURRENTLY r5n_r1_expr_r3_r4_idx ON r5n (r1 ASC, (yb_hash_code(r1, r3, r4) % 5) ASC, r3, r4)
SPLIT AT VALUES (
    (1),
    (2),
    (2, 2),
    (2, 2, 2),
    (2, 2, 2, 2),
    (3));
ANALYZE r5n;

-- Expression in sort, so not derived
-- Merge scan should not be used.
\set query ':explain :Q SELECT r1, yb_hash_code(r1, r3, r4) % 5, r3, n FROM r5n WHERE r1 = 1 ORDER BY yb_hash_code(r1, r3, r4) % 5, r3, n LIMIT 5;'
\i :run_query

-- Expression in sort, so not derived (v2)
\set query ':P :Q SELECT yb_hash_code(r1, r3, r4) % 5, r3, n, r1 FROM r5n WHERE r1 in (0, 1, 2) ORDER BY yb_hash_code(r1, r3, r4) % 5, r3, n LIMIT 5;'
\i :run_query

-- Derived
-- Third hint is to use the expression index.
\set query ':P :Q SELECT r1, r3, r4, n FROM r5n WHERE r1 = 1 ORDER BY r3, r4, n LIMIT 5;'
\set Q3 '/*+IndexScan(r5n r5n_r1_expr_r3_r4_idx) Set(enable_parallel_append off) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query
\unset Q3

-- Following queries send various numbers of requests/scan various number of
-- rows due to non-deterministic order of equal rows in merge sort.  Hide their
-- DIST.
\set explain 'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, SUMMARY OFF, TIMING OFF, BUFFERS OFF)'

-- Derived with multiple stream keys
\set query ':P :Q SELECT r3, r4, n, r1 FROM r5n WHERE r1 IN (0, 1, 2) ORDER BY r3, r4, n LIMIT 5;'
\i :run_query

-- (Reset the explain change)
\set explain 'EXPLAIN (ANALYZE, DIST, VERBOSE, COSTS OFF, SUMMARY OFF, TIMING OFF, BUFFERS OFF)'

-- (Drop this index)
DROP INDEX r5n_r1_expr_r3_r4_idx;

--
-- Derive from partitioned secondary index expression
--
CREATE INDEX NONCONCURRENTLY ON parent ((yb_hash_code(r2, r3) % 3) ASC, r2, r3)
SPLIT AT VALUES (
    (1),
    (2),
    (2, 2),
    (2, 2, 2),
    (3));
ANALYZE parent;

-- Parent
\set query ':P :Q SELECT r2, r3, n FROM parent ORDER BY r2, r3, n LIMIT 5;'
\i :run_query

-- Child
\set query ':P :Q SELECT r2, r3, n FROM child1 ORDER BY r2, r3, n LIMIT 5;'
\i :run_query

-- Grandchild
\set query ':P :Q SELECT r2, r3, n FROM child1b ORDER BY r2, r3, n LIMIT 5;'
\i :run_query

-- (Drop this index)
DROP INDEX parent_expr_r2_r3_idx;

--
-- Joins
--
CREATE INDEX NONCONCURRENTLY ON r5n ((yb_hash_code(r2, r3, r4) % 3) ASC, r2, r3, r4)
SPLIT AT VALUES (
    (1),
    (2),
    (2, 2),
    (2, 2, 2),
    (2, 2, 2, 2),
    (3));
ANALYZE r5n;
CREATE INDEX NONCONCURRENTLY ON parent ((yb_hash_code(r2, r3) % 3) ASC, r2, r3)
SPLIT AT VALUES (
    (1),
    (2),
    (2, 2),
    (2, 2, 2),
    (3));
ANALYZE parent;

-- Derive from r5n
\set query ':P :Q SELECT r5n.r2, r5n.r3, parent.r3, r5n.n, parent.n FROM parent JOIN r5n ON r5n.r3 = parent.r3 ORDER BY r5n.r2 LIMIT 5;'
\i :run_query

-- Derive from parent
\set query ':P :Q SELECT parent.r2, r5n.r3, parent.r3, r5n.n, parent.n FROM parent JOIN r5n ON r5n.r3 = parent.r3 ORDER BY parent.r2 LIMIT 5;'
\i :run_query

-- 2-hop =-const equivalence
-- Third hint is to show that when a JOIN doesn't care about the ordering of
-- the index scan, Merge scan is not used.
-- Fourth hint is to show merge scan in a merge join.
-- Fifth hint is to show merge scan in the inner side of a merge join.
-- TODO(#29030): fifth hint should use merge scan.
\set query ':explain :Q SELECT DISTINCT ON (r5n.r3, r5n.r4) parent.p1, r5n.r2, r5n.r3, parent.r3, r5n.n, parent.n FROM r5n JOIN parent ON r5n.r3 = parent.r3 WHERE parent.p1 = 9 AND r5n.r2 IN (3, 4, 5) LIMIT 5;'
\set Q3 '/*+Leading((parent r5n)) Set(enable_parallel_append off) Set(yb_max_merge_scan_streams 64)*/'
\set Q4 '/*+MergeJoin(parent r5n) Set(enable_parallel_append off) Set(yb_max_merge_scan_streams 64)*/'
\set Q5 '/*+MergeJoin(parent r5n) Leading((parent r5n)) Set(enable_parallel_append off) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query

--
-- An OR of equality tuples on the index key binds a row array, which cannot
-- carry a merge stream for the derived SAOP.
--
CREATE TABLE mt (id int, x int,
                 bkt int GENERATED ALWAYS AS (yb_hash_code(id) % 3) STORED,
                 PRIMARY KEY (id ASC));
CREATE INDEX NONCONCURRENTLY mt_bkt_x ON mt (bkt ASC, x ASC);
INSERT INTO mt (id, x) SELECT i, i % 10 FROM generate_series(1, 300) i;
ANALYZE mt;
SET yb_enable_cbo = on;
\unset Q3
\unset Q4
\unset Q5
\set query ':P :Q SELECT bkt, x FROM mt WHERE (bkt, x) IN ((0, 5), (1, 7)) ORDER BY x LIMIT 5;'
\i :run_query

--
-- With many rows per tuple, a merge scan over the derived SAOP stops at the
-- LIMIT, where the row-array bound reads and sorts every match.  The index
-- keeps its paths without the bound, so costing can pick the merge scan.
--
CREATE TABLE md (id int, x int,
                 bkt int GENERATED ALWAYS AS (yb_hash_code(id) % 3) STORED,
                 PRIMARY KEY (id ASC));
CREATE INDEX NONCONCURRENTLY md_bkt_x ON md (bkt ASC, x ASC);
INSERT INTO md (id, x) SELECT i, i % 2 FROM generate_series(1, 6000) i;
ANALYZE md;
\set query ':P :Q SELECT x FROM md WHERE (bkt, x) IN ((0, 0), (1, 0), (2, 0), (0, 1)) ORDER BY x LIMIT 5;'
\i :run_query
RESET yb_enable_cbo;
DROP TABLE mt, md;
