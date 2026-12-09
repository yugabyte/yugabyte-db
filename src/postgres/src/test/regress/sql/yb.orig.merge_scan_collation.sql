--
-- See yb_merge_scan_schedule for details about the test.  Tests merge scan
-- with collation mismatches.
--
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/data/explainrun_merge_scan.sql'
\i :filename

-- The explicit "C" collation on the index column differs from the default
-- collation of the underlying t column, so a query clause on t matches the
-- index expression while its comparison collation may not match the index
-- collation.  All collations involved compare the single-character digit
-- values identically, so correct query results are the same in every case.
CREATE INDEX NONCONCURRENTLY idx ON tv_tbl (t COLLATE "C" ASC, i2, i4)
SPLIT AT VALUES (('0'), ('1'), ('2'), ('3'));

-- Pin the index with a hint so that ineligible cases show their fallback
-- plan instead of a cost-based choice.
\set hint1 '/*+IndexScan(tv_tbl idx) Set(yb_max_merge_scan_streams 0)*/'
\set hint2 '/*+IndexScan(tv_tbl idx) Set(yb_max_merge_scan_streams 64)*/'

-- Where the clause collation comes from for each query:
-- - an explicit override matching the index collation.  The clause forms an
--   index condition and merge streams.
\set query 'SELECT i2, i4, n, t FROM tv_tbl WHERE t COLLATE "C" IN (''0'', ''1'', ''2'') ORDER BY i2, i4, n LIMIT 5'
:explain2run2

-- - the bare column carries its default collation, which does not match the
--   index collation.  No index condition is possible, and the hint falls
--   back to a sorted plan.
\set query 'SELECT i2, i4, n, t FROM tv_tbl WHERE t IN (''0'', ''1'', ''2'') ORDER BY i2, i4, n LIMIT 5'
:explain2run2

-- - an explicit override that differs from the index collation.  No index
--   condition is possible, and the hint falls back to a sorted plan.
--   "POSIX" and "C" are distinct collation OIDs with identical semantics.
\set query 'SELECT i2, i4, n, t FROM tv_tbl WHERE t COLLATE "POSIX" IN (''0'', ''1'', ''2'') ORDER BY i2, i4, n LIMIT 5'
:explain2run2

-- Cleanup
DROP INDEX idx;

-- Merge sort columns of an index that holds a column in two collations
--
-- "C" and "en_US" order 'Y' and 'x' differently.  The merge must compare an
-- "en_US" ORDER BY item on the "en_US" index column of txt, not on a "C" one.
SET enable_sort = off;
SET yb_enable_expression_pushdown = off;
CREATE TABLE coll_sort_tbl (bkt int, ord1 text COLLATE "C",
    txt text COLLATE "C", ord2 int);
INSERT INTO coll_sort_tbl VALUES
    (1, 'x', 'x', 10), (1, 'x', 'x', 30),  -- stream bkt = 1
    (2, 'x', 'x', 20),                     -- stream bkt = 2
    (1, 'x', 'Y', 99);                     -- decoy, fails txt = ord1
ANALYZE coll_sort_tbl;

-- txt = ord1 leaves the "C" index column of txt without a pathkey of its own.
-- The filter runs after the merge, since expression pushdown is off, and the
-- decoy comes first in stream bkt = 1.
CREATE INDEX NONCONCURRENTLY coll_sort_tbl_twice_idx ON coll_sort_tbl
    (bkt ASC, ord1 ASC, txt ASC, txt COLLATE "en_US" ASC, ord2 ASC);
\set hint1 '/*+IndexOnlyScan(coll_sort_tbl coll_sort_tbl_twice_idx) Set(yb_max_merge_scan_streams 0)*/'
\set hint2 '/*+IndexOnlyScan(coll_sort_tbl coll_sort_tbl_twice_idx) Set(yb_max_merge_scan_streams 64)*/'
\set query 'SELECT ord1, txt, ord2, bkt FROM coll_sort_tbl WHERE bkt IN (1, 2) AND txt = ord1 ORDER BY ord1, txt COLLATE "en_US", ord2'
:explain2run2

-- txt = ord1 COLLATE "en_US" ties txt to ord1 in "en_US", so the "C" index
-- column of ord1 holds a member of the class of the "en_US" ORDER BY item.
CREATE INDEX NONCONCURRENTLY coll_sort_tbl_tied_idx ON coll_sort_tbl
    (bkt ASC, ord1 ASC, txt COLLATE "en_US" ASC, ord2 ASC);
\set hint1 '/*+IndexOnlyScan(coll_sort_tbl coll_sort_tbl_tied_idx) Set(yb_max_merge_scan_streams 0)*/'
\set hint2 '/*+IndexOnlyScan(coll_sort_tbl coll_sort_tbl_tied_idx) Set(yb_max_merge_scan_streams 64)*/'
\set query 'SELECT ord1, txt, ord2, bkt FROM coll_sort_tbl WHERE bkt IN (1, 2) AND txt = ord1 COLLATE "en_US" ORDER BY ord1, txt COLLATE "en_US", ord2'
:explain2run2

-- Cleanup
DROP TABLE coll_sort_tbl;
RESET yb_enable_expression_pushdown;
RESET enable_sort;
