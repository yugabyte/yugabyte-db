--
-- See yb_merge_scan_schedule for details about the test.  Tests merge scan
-- with collation mismatches.
--
\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/merge_scan_setup.sql'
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
\set Q1 '/*+IndexScan(tv_tbl idx) Set(yb_max_merge_scan_streams 0)*/'
\set Q2 '/*+IndexScan(tv_tbl idx) Set(yb_max_merge_scan_streams 64)*/'

-- Where the clause collation comes from for each parameter:
-- - R1: an explicit override matching the index collation.  The clause forms
--   an index condition and merge streams.
-- - R2: the bare column carries its default collation, which does not match
--   the index collation.  No index condition is possible, and the hint falls
--   back to a sorted plan.
-- - R3: an explicit override that differs from the index collation.  No
--   index condition is possible, and the hint falls back to a sorted plan.
--   "POSIX" and "C" are distinct collation OIDs with identical semantics.
SELECT $$COLLATE "C" IN ('0', '1', '2')$$ AS "R1" \gset
SELECT $$IN ('0', '1', '2')$$ AS "R2" \gset
SELECT $$COLLATE "POSIX" IN ('0', '1', '2')$$ AS "R3" \gset

\set query ':P :Q SELECT i2, i4, n, t FROM tv_tbl WHERE t :R ORDER BY i2, i4, n LIMIT 5;'
\i :run_query

-- Cleanup
DROP INDEX idx;

-- Merge sort columns of an index that holds a column in two collations
--
-- coll_sort_tbl_idx holds a in collation "C" and again in "en_US", which order
-- 'Y' and 'x' differently.  Each stream returns its rows in index order, which
-- sorts a in "C" and then in "en_US", so the merge must compare each ORDER BY
-- item on a on the index column in that item's collation.
SET enable_sort = off;
SET yb_enable_expression_pushdown = off;
CREATE TABLE coll_sort_tbl (bkt int, b text COLLATE "C", a text COLLATE "C",
    ord int);
CREATE INDEX NONCONCURRENTLY coll_sort_tbl_idx
    ON coll_sort_tbl (bkt ASC, b ASC, a ASC, a COLLATE "en_US" ASC, ord ASC);
INSERT INTO coll_sort_tbl VALUES
    (1, 'x', 'x', 10), (1, 'x', 'x', 30),  -- stream bkt = 1
    (2, 'x', 'x', 20),                     -- stream bkt = 2
    (1, 'x', 'Y', 99);                     -- decoy, fails a = b
ANALYZE coll_sort_tbl;

\set Q1 '/*+IndexOnlyScan(coll_sort_tbl coll_sort_tbl_idx) Set(yb_max_merge_scan_streams 0)*/'
\set Q2 '/*+IndexOnlyScan(coll_sort_tbl coll_sort_tbl_idx) Set(yb_max_merge_scan_streams 64)*/'

-- a = b puts a and b in one class in "C", so the index column of a in "C" makes
-- no pathkey of its own, and the merge must compare the "en_US" item on the
-- "en_US" index column.  The filter runs after the merge, since expression
-- pushdown is off.  The decoy fails a = b and comes first in stream bkt = 1 in
-- "C" order.
\set query ':P :Q SELECT b, a, ord, bkt FROM coll_sort_tbl WHERE bkt IN (1, 2) AND a = b ORDER BY b, a COLLATE "en_US", ord;'
\i :run_query

-- The ORDER BY sorts on a in both collations.
\set query ':P :Q SELECT b, a, ord, bkt FROM coll_sort_tbl WHERE bkt IN (1, 2) ORDER BY b, a, a COLLATE "en_US", ord;'
\i :run_query

-- coll_sort_tbl_bidx holds b in collation "C" and a in "en_US".  The equality
-- between a and b in "en_US" puts them in one class in "en_US", so b is a
-- member of the class of the "en_US" ORDER BY item on a.  The merge must
-- compare that item on the "en_US" index column of a, not on the "C" index
-- column of b.
CREATE INDEX NONCONCURRENTLY coll_sort_tbl_bidx
    ON coll_sort_tbl (bkt ASC, b ASC, a COLLATE "en_US" ASC, ord ASC);
\set Q1 '/*+IndexOnlyScan(coll_sort_tbl coll_sort_tbl_bidx) Set(yb_max_merge_scan_streams 0)*/'
\set Q2 '/*+IndexOnlyScan(coll_sort_tbl coll_sort_tbl_bidx) Set(yb_max_merge_scan_streams 64)*/'
\set query ':P :Q SELECT b, a, ord, bkt FROM coll_sort_tbl WHERE bkt IN (1, 2) AND a = b COLLATE "en_US" ORDER BY b, a COLLATE "en_US", ord;'
\i :run_query

-- Cleanup
DROP TABLE coll_sort_tbl;
RESET yb_enable_expression_pushdown;
RESET enable_sort;
