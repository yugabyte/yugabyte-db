--
-- See yb_merge_scan_schedule for details about the test.
--

\c co

\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/merge_scan_setup.sql'
\i :filename

-- No order
-- Merge scan should not be used.
\set query ':explain :Q SELECT * FROM r5n WHERE r1 IN (0, 1, 2, 3) LIMIT 5;'
\i :run_query

-- No limit
\set query ':explain :Q SELECT * FROM r5n WHERE r1 IN (0, 1, 2, 3) ORDER BY r2, r3, r4;'
\i :run_query

-- Forward scan
\set query ':P :Q SELECT * FROM r5n WHERE r1 IN (0, 1, 2, 3) ORDER BY r2, r3, r4, n LIMIT 5;'
\i :run_query

-- Backward scan
\set query ':P :Q SELECT * FROM r5n WHERE r1 IN (0, 1, 2, 3) ORDER BY r2 DESC, r3 DESC, r4 DESC, n LIMIT 5;'
\i :run_query

-- Partial forward scan
\set query ':P :Q SELECT * FROM r5n WHERE r1 IN (0, 1, 2, 3) ORDER BY r2, r3 DESC, r4, n LIMIT 5;'
\i :run_query

-- Partial backward scan
\set query ':P :Q SELECT * FROM r5n WHERE r1 IN (0, 1, 2, 3) ORDER BY r2 DESC, r3, r4 DESC, n LIMIT 5;'
\i :run_query

-- Targets
\set query ':P :Q SELECT r5, 1, r5 FROM r5n WHERE r1 IN (0, 1, 2, 3) ORDER BY r2 DESC, r3, r4 DESC, n LIMIT 5;'
\i :run_query

-- DISTINCT
\set query ':P :Q SELECT DISTINCT r2, r3 FROM r5n WHERE r1 IN (0, 1, 2, 3) ORDER BY r2, r3 LIMIT 5;'
\i :run_query

-- DISTINCT on an expression on the SAOP column (#40820)
\set query ':P :Q SELECT DISTINCT r2, r3, r1 + 0 FROM r5n WHERE r1 IN (0, 1, 2, 3) ORDER BY r2, r3, r1 + 0 LIMIT 5;'
\i :run_query

-- DISTINCT on an expression on a SAOP column after the last merge sort column,
-- =, sort, IN (#40820)
-- Third hint is to force merge scan, which the planner does not pick here.
\set query ':P :Q SELECT DISTINCT r2, r3 + 0 FROM r5n WHERE r1 = 1 AND r3 IN (1, 2) ORDER BY r2, r3 + 0 LIMIT 5;'
\set Q3 '/*+IndexScan(r5n r5n_pkey(merge=on)) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query
\unset Q3

-- DISTINCT on an expression on a SAOP column after the last merge sort column,
-- IN, sort, IN (#40820)
\set query ':P :Q SELECT DISTINCT r2, r3 + 0 FROM r5n WHERE r1 IN (1, 2) AND r3 IN (1, 2) ORDER BY r2, r3 + 0 LIMIT 5;'
\i :run_query

-- DISTINCT on constant boolean columns, one of them a SAOP column
-- The planner considers a merge scan with no column to compare for DISTINCT,
-- and must not fail (#40820).
CREATE TABLE bool_tbl (b1 bool, b2 bool, v int, PRIMARY KEY (b1 ASC, b2 ASC, v ASC));
INSERT INTO bool_tbl SELECT i % 2 = 0, i % 3 = 0, i FROM generate_series(1, 300) i;
ANALYZE bool_tbl;
\set query ':P :Q SELECT DISTINCT NOT b1, b2 FROM bool_tbl WHERE b1 AND b1 IN (true, false) AND b2;'
\i :run_query
DROP TABLE bool_tbl;

-- GROUP BY
\set query ':P :Q SELECT COUNT(*), r2, r3 FROM r5n WHERE r1 IN (0, 1, 2, 3) GROUP BY r2, r3 ORDER BY r2, r3 LIMIT 5;'
\i :run_query

-- sort, IN
-- Merge scan should not be used.
\set query ':explain :Q SELECT r1, n, r2, r3 FROM r5n WHERE r2 IN (0, 1, 2) ORDER BY r1, n LIMIT 5;'
\i :run_query

-- _, IN, sort...
-- Merge scan should not be used.
\set query ':explain :Q SELECT r3, r4, r5, n, r2, r1 FROM r5n WHERE r2 IN (0, 1, 2) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- IN, sort, _, sort...
\set query ':P :Q SELECT r2, r4, r5, n, r1, r3 FROM r5n WHERE r1 IN (0, 1, 2) ORDER BY r2, r4, r5, n LIMIT 5;'
\i :run_query

-- IN, IN, sort...
\set query ':P :Q SELECT r3, r4, r5, n, r1, r2 FROM r5n WHERE r1 IN (0, 1, 2) AND r2 IN (3, 4, 5) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- IN/=, sort...
-- Merge scan should not be used.
\set query ':P :Q SELECT r1, r2, r3, r4, r5, n FROM r5n WHERE r1 = 2 AND r1 IN (0, 2, 4, 6, 8) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- IN, IN/sort, IN, sort...
\set query ':P :Q SELECT r2, r4, r5, n, r1, r3 FROM r5n WHERE r1 IN (1, 2, 3, 4) AND r2 IN (1, 9) AND r3 IN (5, 6, 7, 8) ORDER BY r2, r4, r5, n LIMIT 5;'
\i :run_query

-- IN, =, IN, sort...
\set query ':P :Q SELECT r2, r4, r5, n, r1, r3 FROM r5n WHERE r1 IN (1, 2, 3, 4) AND r2 = 7 AND r3 IN (5, 6, 7, 8) ORDER BY r4, r5, n LIMIT 5;'
\i :run_query

-- IN, =/sort, IN, sort...
\set query ':P :Q SELECT r2, r4, r5, n, r1, r3 FROM r5n WHERE r1 IN (1, 2, 3, 4) AND r2 = 7 AND r3 IN (5, 6, 7, 8) ORDER BY r2, r4, r5, n LIMIT 5;'
\i :run_query

-- IN, =/sort, IN, sort... (out-of-order sort)
\set query ':P :Q SELECT r2, r4, r5, n, r1, r3 FROM r5n WHERE r1 IN (1, 2, 3, 4) AND r2 = 7 AND r3 IN (5, 6, 7, 8) ORDER BY r4, r5, r2, n LIMIT 5;'
\i :run_query

-- IN, =/sort, IN/sort, sort...
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (1, 2, 3, 4) AND r2 = 7 AND r3 IN (5, 6, 7, 8) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- IN, IN/=/IN, sort...
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (0, 1, 2, 3, 4, 5, 6) AND r2 IN (0, 1, 2) AND r2 = 2 AND r2 IN (1, 2, 3) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- IN/=/IN, IN, sort...
\set query ':P :Q SELECT r1, r3, r4, r5, n, r2 FROM r5n WHERE r2 IN (0, 1, 2, 3, 4, 5, 6) AND r1 IN (0, 1, 2) AND r1 = 2 AND r1 IN (1, 2, 3) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- =, IN/IN, sort...
\set query ':P :Q SELECT r1, r3, r4, r5, n, r2 FROM r5n WHERE r1 = 7 AND r2 IN (1, 2, 3, 4) AND r2 IN (0, 2, 4, 6, 8) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- =, not-IN/IN, sort...
\set query ':P :Q SELECT r1, r3, r4, r5, n, r2 FROM r5n WHERE r1 = 7 AND r2 IN (1, 2, 3, 4) AND r2 NOT IN (0, 2, 4, 6, 8) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- IN/>/<, sort...
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 > 1 AND r1 IN (0, 2, 4, 6, 8) AND r1 < 7 ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Not-IN, sort...
-- Merge scan should not be used.
\set query ':explain :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 NOT IN (0, 2, 4, 6, 8) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- =ANY, sort...
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 = ANY (ARRAY[[[0], [2]], [[4], [6]], [[8], [10]]]) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- >ANY, sort...
-- Merge scan should not be used.
\set query ':explain :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 > ANY (ARRAY[0, 2, 4, 6, 8]) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- >=ALL, sort...
-- Merge scan should not be used.
\set query ':explain :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 >= ALL (ARRAY[0, 2, 4, 6, 8]) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- IN/>ANY, sort...
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (0, 2, 4, 6, 8) AND r1 > ANY (ARRAY[0, 2, 4, 6, 8]) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- IN, sort, =, sort
\set query ':P :Q SELECT r3, r2, r4, n, r1 FROM r5n WHERE r1 IN (0, 1, 2, 3, 4, 5) AND r3 = 2 ORDER BY r2, r4, n LIMIT 5;'
\i :run_query

-- =, sort, IN, sort
-- Merge scan should not be used.
\set query ':explain :Q SELECT r1, r2, r4, n, r3 FROM r5n WHERE r1 = 2 AND r3 IN (0, 1, 2, 3, 4, 5) ORDER BY r2, r4, n LIMIT 5;'
\i :run_query

-- IN, sort, IN, sort...
\set query ':P :Q SELECT r2, r4, r5, n, r1, r3 FROM r5n WHERE r1 IN (0, 1, 2) AND r3 IN (3, 4, 5) ORDER BY r2, r4, r5, n LIMIT 5;'
\i :run_query

-- IN, sort, IN
-- r3 comes after the last sort column r2, so the merge does not need its IN and
-- r3 is not a stream key.
\set query ':P :Q SELECT r2, n, r1, r3 FROM r5n WHERE r1 IN (0, 1, 2) AND r3 IN (3, 4) ORDER BY r2, n LIMIT 5;'
\i :run_query

-- IN, sort, IN/sort, sort...
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (0, 1, 2) AND r3 IN (3, 4, 5) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- IN equivalence to first key non-sort column
-- TODO(#29030): this should use merge scan.
\set query ':P :Q SELECT r3, r4, r5, n, r1, r2 FROM r5n WHERE r2 IN (7, 8, 9) AND r2 = r1 ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- The five IN-equivalence queries below, through "last non-key sort column",
-- each estimate 7 result rows (DEFAULT_EQ_SEL on the column = column
-- clause).  That fits one response page at 16 rows, so both plans charge the
-- whole scan to startup_cost and tie, and merge scan's 2% cost penalty makes
-- the plain scan cheaper.  Merge scan needs a much smaller page to win.
-- TODO(#29078): remove this SET and its restore once merge scan is costed.
SET yb_fetch_row_limit = 3;

-- IN equivalence to first key sort column
\set query ':P :Q SELECT r1, r3, r4, r5, n, r2 FROM r5n WHERE r1 IN (1, 2, 3, 4, 5, 6, 7, 8, 9) AND r2 IN (6, 0, 5) AND r1 = r3 ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- IN equivalence to first key sort column (v2)
\set query ':P :Q SELECT r1, r3, r4, r5, n, r2 FROM r5n WHERE r1 IN (1, 2, 3, 4, 5, 6, 7, 8, 9) AND r2 IN (6, 0, 5) AND r1 = r3 ORDER BY r1, r4, r5, n LIMIT 5;'
\i :run_query

-- IN equivalence to last key sort column
\set query ':P :Q SELECT r3, r4, r1, r5, n, r2 FROM r5n WHERE r1 IN (1, 2, 3, 4, 5, 6, 7, 8, 9) AND r2 IN (6, 0, 5) AND r1 = r5 ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- IN equivalence to last key non-sort column
\set query ':P :Q SELECT r3, r4, n, r1, r5, r2 FROM r5n WHERE r1 IN (1, 2, 3, 4, 5, 6, 7, 8, 9) AND r2 IN (6, 0, 5) AND r1 = r5 ORDER BY r3, r4, n LIMIT 5;'
\i :run_query

-- IN equivalence to last non-key sort column
\set query ':P :Q SELECT r3, r4, r5, r1, n, r2 FROM r5n WHERE r1 IN (1, 2, 3, 4, 5, 6, 7, 8, 9) AND r2 IN (6, 0, 5) AND r1 = n ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

SET yb_fetch_row_limit = 16;

-- =-var equivalence prefix
-- Merge scan should not be used.
\set query ':explain :Q SELECT r4, r5, n, r3, r1, r2 FROM r5n WHERE r3 IN (7, 8, 9) AND r1 = r2 ORDER BY r4, r5, n LIMIT 5;'
\i :run_query

-- =-var equivalence suffix
-- Merge scan should not be used.
\set query ':explain :Q SELECT r4, r5, n, r1, r2, r3 FROM r5n WHERE r1 IN (7, 8, 9) AND r2 = r3 ORDER BY r4, r5, n LIMIT 5;'
\i :run_query

-- =-var equivalence pinned by a constant
-- The EquivalenceClass derives both r2 = 5 and r3 = 5, and the merge scan
-- relies on both staying bound.
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (0, 1, 2) AND r2 = r3 AND r2 = 5 ORDER BY r4, r5, n LIMIT 5;'
\i :run_query

-- =-var equivalence pinned by a constant, straddling the last sort column
-- The EquivalenceClass derives r1 = 5 and r2 = 5.  The merge order relies on r1
-- before the sort column r4, but not on r2 after it, so only r1 is a stream
-- key.
-- Third hint pins the index.
CREATE INDEX NONCONCURRENTLY r5n_r3_r1_r4_r2_idx ON r5n (r3 ASC, r1 ASC, r4 ASC, r2 ASC);
\set query ':P :Q SELECT r1, r2, r4, n, r3 FROM r5n WHERE r3 IN (0, 1, 2) AND r1 = r2 AND r1 = 5 ORDER BY r4, n LIMIT 5;'
\set Q3 '/*+IndexScan(r5n r5n_r3_r1_r4_r2_idx) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query
\unset Q3
DROP INDEX r5n_r3_r1_r4_r2_idx;

-- =-const before a pathkey that gets trimmed
-- r2 = r1 gives r2 a pathkey that is useless for ORDER BY r4 and gets trimmed,
-- so the merge sort key is r4 alone and r3, after it, is not a stream key.
-- Third hint pins the index and turns sort off so that the merge scan is
-- chosen.
CREATE INDEX NONCONCURRENTLY r5n_r1_r4_r3_r2_idx ON r5n (r1 ASC, r4 ASC, r3 ASC, r2 ASC);
\set query ':P :Q SELECT r3, r4, n, r1, r2 FROM r5n WHERE r1 IN (0, 1, 2) AND r3 = 5 AND r2 = r1 ORDER BY r4, n LIMIT 5;'
\set Q3 '/*+IndexScan(r5n r5n_r1_r4_r3_r2_idx) Set(yb_max_merge_scan_streams 64) Set(enable_sort off)*/'
\i :run_query
\unset Q3
DROP INDEX r5n_r1_r4_r3_r2_idx;

-- =-var equivalence covering a gap between sort columns
-- r2 = r3 makes r3 redundant for the ORDER BY without binding it, so r3 is not
-- a stream key, and the merge also sorts on r3.
\set query ':P :Q SELECT r2, r4, r5, n, r1, r3 FROM r5n WHERE r1 IN (0, 1, 2, 3, 4, 5, 6) AND r2 = r3 ORDER BY r2, r4, r5, n LIMIT 5;'
\i :run_query

-- OR clause
\set query ':P :Q SELECT r3, r4, r5, n, r1, r2 FROM r5n WHERE r2 IN (0, 1, 2, 3, 4, 5, 6) AND r1 IN (0, 1, 2) AND (r1 = 2 OR r1 IN (1, 2, 3)) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Another OR clause
-- Merge scan should not be used.
\set query ':explain :Q SELECT r3, r4, r5, n, r2, r1 FROM r5n WHERE r2 IN (0, 1, 2, 3, 4, 5, 6) AND (r1 IN (0, 1, 2) OR r1 = 2 OR r1 IN (1, 2, 3)) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Cross-type SAOP: compatible type
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 = ANY (ARRAY[0, 2, 4, 6, 8]::int8[]) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Cross-type SAOP: incompatible type
-- Merge scan should not be used.
\set query ':explain :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 = ANY (ARRAY[0, 2, 4, 6, 8]::float[]) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Typecasted LHS
-- Merge scan should not be used.
\set query ':explain :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1::text = ANY (ARRAY[0, 2, 4, 6, 8]::text[]) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- ArrayExpr containing FuncExpr
-- Merge scan should not be used.
\set query ':explain :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (0, 1, random()::int) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- ArrayExpr containing OpExpr
-- Merge scan should not be used.
\set query ':explain :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (1, 100 + random()::int) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- ArrayExpr containing Param
-- Merge scan should not be used.
\set query ':explain :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (1, (SELECT count(*) FROM r5n)) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Row IN without constant table
-- TODO(#29032): this should use merge scan.
\set query ':P :Q SELECT r3, r4, r5, n, r1, r2 FROM r5n WHERE (r1, r2) IN ((1, 2), (3, 4)) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Row IN with constant table
-- TODO(#29032): this should use merge scan.
\set query ':P :Q SELECT r3, r4, r5, n, r1, r2 FROM r5n WHERE row(r1, r2) IN (values (1, 2), (3, 4)) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Subquery with ORDER inside
\set query ':P :Q SELECT r2, r3, r4, n FROM (SELECT r2, r3, r4, n FROM r5n WHERE r1 IN (0, 1, 2, 3) ORDER BY r2, r3, r4, n LIMIT 5) sub;'
\i :run_query

-- Subquery with ORDER outside
\set query ':P :Q SELECT r2, r3, r4, n FROM (SELECT r2, r3, r4, n FROM r5n WHERE r1 IN (0, 1, 2, 3)) sub ORDER BY r2, r3, r4, n LIMIT 5;'
\i :run_query

-- NULL in IN
-- TODO(#29073) after culling array, number of streams should be 3.
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (1, 2, null, 3) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Only NULLs in IN
-- Third hint is to use merge scan as the second hint ends up using sort.
-- TODO(#29073): after culling array, maybe the third hint should not use SAOP
-- merge.
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (null, null, null) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\set Q3 '/*+Set(enable_sort off) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query

-- Empty array
-- Third hint is to use merge scan as the second hint ends up using sort.
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 = ANY(''{}'') ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query
\unset Q3

-- Only duplicates in IN
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (1, 1) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Non-const in RHS (like var ref)
-- Merge scan should not be used.
\set query ':explain :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (1, r2, 2) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Large number of streams
\set query ':P :Q SELECT r4, r5, n, r1, r2, r3 FROM r5n WHERE r1 IN (0, 1, 2, 3) AND r2 IN (0, 1, 2, 3) AND r3 IN (0, 1, 2, 3) ORDER BY r4, r5, n LIMIT 5;'
\i :run_query

-- Single IN hitting limit
-- Merge scan should not be used.
\set on '/*+Set(yb_max_merge_scan_streams 5)*/'
\set query ':explain :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (0, 2, 4, 6, 8, 10) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Double IN hitting limit
-- Merge scan should not be used.
\set query ':explain :Q SELECT r3, r4, r5, n, r1, r2 FROM r5n WHERE r1 IN (0, 2, 4) AND r2 IN (6, 8) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Triple IN hitting limit before realizing limit could be satisfied with 0x
-- multiplier.
-- Third hint is to encourage use of merge scan like other similar empty array
-- test cases.
-- Merge scan should not be used.
\set query ':explain :Q SELECT r3, r4, r5, n, r1, r2 FROM r5n WHERE r1 IN (0, 2, 4) AND r2 IN (6, 8) AND r3 = ANY(''{}'') ORDER BY r4, r5, n LIMIT 5;'
\set Q3 '/*+Set(enable_sort off) Set(yb_max_merge_scan_streams 5)*/'
\i :run_query

-- Triple IN avoiding limit because of 0x multiplier.
-- Third hint is to use merge scan as the second hint ends up using sort.
\set query ':P :Q SELECT r3, r4, r5, n, r1, r2 FROM r5n WHERE r1 IN (0, 2, 4) AND r2 = ANY(''{}'') AND r3 IN (6, 8) ORDER BY r4, r5, n LIMIT 5;'
\i :run_query
\unset Q3

-- Choose lowest cardinality IN
-- TODO(#20899): this test needs to be reconsidered when fixing this issue.
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (1, 2, 3, 4, 5, 6) AND r1 IN (3, 4, 5, 6, 7) AND r1 IN (5, 6, 7, 8, 9, 10) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Duplicates in IN
-- TODO(#29073): after culling array, this should use merge scan.
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (1, 1, 1, 2, 3, 3, 4, 5, 5, 5, 1) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query

-- (Reset the limit change)
\set on '/*+Set(yb_max_merge_scan_streams 64)*/'

-- #30096: Merge scan shouldn't be used in a parallel scan.
-- Explain without ANALYZE because a parallel query does not necessarily get
-- the workers the planner asked for, so the per worker row counts, loop
-- counts, and sort memory that ANALYZE prints vary from run to run.
\set explain 'EXPLAIN (VERBOSE, COSTS OFF)'
\set query ':explain :Q SELECT * FROM r5n WHERE r1 IN (0, 2, 4) AND r2 IN (6, 8) ORDER BY r3, r4, r5;'
\set Q3 '/*+Parallel(r5n 2) Set(yb_enable_parallel_scan_range_sharded true) Set(yb_parallel_range_rows 1) Set(yb_test_force_parallel force) Set(yb_max_merge_scan_streams 0)*/'
\set Q4 '/*+Parallel(r5n 2) Set(yb_enable_parallel_scan_range_sharded true) Set(yb_parallel_range_rows 1) Set(yb_test_force_parallel force) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query

-- Same thing with backwards scan.
\set query ':explain :Q SELECT * FROM r5n WHERE r1 IN (0, 2, 4) AND r2 IN (6, 8) ORDER BY r3 DESC, r4 DESC, r5 DESC;'
\i :run_query
\unset Q3
\unset Q4
\set explain 'EXPLAIN (ANALYZE, DIST, VERBOSE, COSTS OFF, SUMMARY OFF, TIMING OFF, BUFFERS OFF)'

--
-- Secondary index
--
CREATE INDEX NONCONCURRENTLY ON r5n (r2 ASC, r3, r4, r5);

-- No order
-- Merge scan should not be used.
\set query ':explain :Q SELECT * FROM r5n WHERE r2 IN (0, 1, 2, 3) LIMIT 5;'
\i :run_query

-- No limit
-- TODO(#29078): this likely should use merge scan.
\set query ':explain :Q SELECT * FROM r5n WHERE r2 IN (0, 1, 2, 3) ORDER BY r3, r4, r5;'
\i :run_query

-- Following queries send various numbers of requests/scan various number of rows
-- due to non-deterministic order of equal rows in merge sort, hide their DIST
\set explain 'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, SUMMARY OFF, TIMING OFF, BUFFERS OFF)'

-- Forward scan
\set query ':P :Q SELECT * FROM r5n WHERE r2 IN (0, 1, 2, 3) ORDER BY r3, r4, n LIMIT 5;'
\i :run_query

-- Backward scan
\set query ':P :Q SELECT * FROM r5n WHERE r2 IN (0, 1, 2, 3) ORDER BY r3 DESC, r4 DESC, n LIMIT 5;'
\i :run_query

-- Targets
\set query ':P :Q SELECT r5, 1, r5 FROM r5n WHERE r2 IN (0, 1, 2, 3) ORDER BY r3 DESC, r4 DESC, n LIMIT 5;'
\i :run_query

-- (Reset the explain change)
\set explain 'EXPLAIN (ANALYZE, DIST, VERBOSE, COSTS OFF, SUMMARY OFF, TIMING OFF, BUFFERS OFF)'

-- Only duplicates in IN
\set query ':P :Q SELECT r3, r4, r5, n, r2 FROM r5n WHERE r2 IN (1, 1) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query

-- Secondary index scan VS merge PK scan
-- Expected secondary index scan; merge PK scan likely wins due to missing
-- merge-scan-specific cost model overhead/savings, expected to be fixed by
-- https://github.com/yugabyte/yugabyte-db/issues/29078.
\set query ':P :Q SELECT r2, r3, r4, n, r1 FROM r5n WHERE r1 IN (1, 2, 3, 4, 5) AND r2 = 4 ORDER BY r3, r4, n LIMIT 5;'
-- When PgGate does not have to make a separate round trip to the secondary index, the secondary index scan
-- becomes viable alternative to the merge PK scan. It wins in this case, so we use the third hint to
-- force the use of the primary key.
\set Q3 '/*+IndexScan(r5n r5n_pkey) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query

-- Merge secondary index scan VS merge PK scan
-- Third hint is to use the secondary index as the second hint ends up using
-- the PK index.
\set query ':P :Q SELECT r3, r4, r5, n, r1, r2 FROM r5n WHERE r1 IN (1, 2, 3, 4) AND r2 IN (1, 2, 3, 4) ORDER BY r3, r4, r5, n LIMIT 5;'
\set Q3 '/*+IndexScan(r5n r5n_r2_r3_r4_r5_idx) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query
\unset Q3

-- (Drop this index)
DROP INDEX r5n_r2_r3_r4_r5_idx;

--
-- Custom opclass secondary index
--
CREATE OPERATOR =#= (
    leftarg = int8,
    rightarg = int8,
    procedure = int8eq,
    commutator = =#=
);
CREATE FUNCTION my_int8_sort(int8,int8) RETURNS int LANGUAGE sql AS $$
    SELECT CASE WHEN $1 = $2 THEN 0 WHEN $1 > $2 THEN 1 ELSE -1 END;
$$;
CREATE OPERATOR CLASS test_int8_ops FOR TYPE int8 USING lsm AS
    OPERATOR 1 < (int8,int8), OPERATOR 2 <= (int8,int8),
    OPERATOR 3 =#= (int8,int8), OPERATOR 4 >= (int8,int8),
    OPERATOR 5 > (int8,int8), FUNCTION 1 my_int8_sort(int8,int8);
-- For numeric, treat 0 as highest value.
CREATE FUNCTION my_numeric_lt(numeric,numeric) RETURNS bool LANGUAGE sql AS $$
    SELECT CASE
        WHEN $1 = 0 THEN false
        WHEN $2 = 0 THEN true
        ELSE $1 < $2
    END;
$$;
CREATE FUNCTION my_numeric_le(numeric,numeric) RETURNS bool LANGUAGE sql AS $$
    SELECT CASE
        WHEN $1 = $2 THEN true
        WHEN $1 = 0 THEN false
        WHEN $2 = 0 THEN true
        ELSE $1 <= $2
    END;
$$;
CREATE FUNCTION my_numeric_ge(numeric,numeric) RETURNS bool LANGUAGE sql AS $$
    SELECT CASE
        WHEN $1 = $2 THEN true
        WHEN $2 = 0 THEN false
        WHEN $1 = 0 THEN true
        ELSE $1 >= $2
    END;
$$;
CREATE FUNCTION my_numeric_gt(numeric,numeric) RETURNS bool LANGUAGE sql AS $$
    SELECT CASE
        WHEN $2 = 0 THEN false
        WHEN $1 = 0 THEN true
        ELSE $1 > $2
    END;
$$;
CREATE OPERATOR #<# (
    leftarg = numeric,
    rightarg = numeric,
    procedure = my_numeric_lt,
    commutator = #>#,
    negator = #>=#
);
CREATE OPERATOR #<=# (
    leftarg = numeric,
    rightarg = numeric,
    procedure = my_numeric_le,
    commutator = #>=#,
    negator = #>#
);
CREATE OPERATOR #=# (
    leftarg = numeric,
    rightarg = numeric,
    procedure = numeric_eq,
    commutator = #=#
);
CREATE OPERATOR #>=# (
    leftarg = numeric,
    rightarg = numeric,
    procedure = my_numeric_ge,
    commutator = #<=#,
    negator = #<#
);
CREATE OPERATOR #># (
    leftarg = numeric,
    rightarg = numeric,
    procedure = my_numeric_gt,
    commutator = #<#,
    negator = #<=#
);
CREATE FUNCTION my_numeric_sort(numeric,numeric) RETURNS int LANGUAGE sql AS $$
    SELECT CASE
        WHEN $1 = $2 THEN 0
        WHEN $1 = 0 THEN 1
        WHEN $2 = 0 THEN -1
        WHEN $1 > $2 THEN 1
        ELSE -1
    END;
$$;
CREATE OPERATOR CLASS test_numeric_ops FOR TYPE numeric USING lsm AS
    OPERATOR 1 #<# (numeric,numeric), OPERATOR 2 #<=# (numeric,numeric),
    OPERATOR 3 #=# (numeric,numeric), OPERATOR 4 #>=# (numeric,numeric),
    OPERATOR 5 #># (numeric,numeric), FUNCTION 1 my_numeric_sort(numeric,numeric);
CREATE INDEX NONCONCURRENTLY ON r5n (r2 test_int8_ops ASC, r3, r4 test_numeric_ops, r5);

-- No order
-- Merge scan should not be used.
\set query ':explain :Q SELECT * FROM r5n WHERE r2 =#= ANY(ARRAY[0, 1, 2, 3]) LIMIT 5;'
\i :run_query

-- Forward scan
-- TODO(#29383): the output is incorrect where it relies on DocDB order.
-- \set query ':P :Q SELECT * FROM r5n WHERE r2 =#= ANY(ARRAY[0, 1, 2, 3]) ORDER BY r3, r4 USING #<#, n LIMIT 5;'
-- \i :run_query

-- Backward scan
-- TODO(#29383): the output is incorrect where it relies on DocDB order.
-- \set query ':P :Q SELECT * FROM r5n WHERE r2 =#= ANY(ARRAY[0, 1, 2, 3]) ORDER BY r3 DESC, r4 USING #>#, n LIMIT 5;'
-- \i :run_query

-- (Drop this index)
DROP INDEX r5n_r2_r3_r4_r5_idx;

--
-- INCLUDE index
--
CREATE INDEX NONCONCURRENTLY ON r5n (r2 ASC, r3, r4, r5) INCLUDE (r1, n);

-- No order
-- Merge scan should not be used.
\set query ':explain :Q SELECT * FROM r5n WHERE r2 IN (0, 1, 2, 3) LIMIT 5;'
\i :run_query

-- Following queries send various numbers of requests/scan various number of rows
-- due to non-deterministic order of equal rows in merge sort, hide their DIST
\set explain 'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, SUMMARY OFF, TIMING OFF, BUFFERS OFF)'

-- Forward scan
\set query ':P :Q SELECT * FROM r5n WHERE r2 IN (0, 1, 2, 3) ORDER BY r3, r4, n LIMIT 5;'
\i :run_query

-- Backward scan
\set query ':P :Q SELECT * FROM r5n WHERE r2 IN (0, 1, 2, 3) ORDER BY r3 DESC, r4 DESC, n LIMIT 5;'
\i :run_query

-- Targets
\set query ':P :Q SELECT n, 1, n FROM r5n WHERE r2 IN (0, 1, 2, 3) ORDER BY r3 DESC, r4 DESC, n LIMIT 5;'
\i :run_query

-- (Reset the explain change)
\set explain 'EXPLAIN (ANALYZE, DIST, VERBOSE, COSTS OFF, SUMMARY OFF, TIMING OFF, BUFFERS OFF)'

-- Secondary index only scan VS merge PK scan
-- Expected secondary index-only scan; merge PK scan is expected to be fixed by #29078.
\set query ':P :Q SELECT r2, r3, r4, n, r1 FROM r5n WHERE r1 IN (1, 2, 3, 4, 5) ORDER BY r2, r3, r4, n LIMIT 5;'
\i :run_query

-- (Drop this index)
DROP INDEX r5n_r2_r3_r4_r5_r1_n_idx;

--
-- Expression prefix secondary index
--
CREATE INDEX NONCONCURRENTLY ON r5n ((greatest(r2, r3, r4) - least(r2, r3, r4)) ASC, r2, r3, r4);
ANALYZE r5n;

-- No order
-- Merge scan should not be used.
\set query ':explain :Q SELECT * FROM r5n WHERE (greatest(r2, r3, r4) - least(r2, r3, r4)) IN (0, 2) LIMIT 5;'
\i :run_query

-- Forward scan
\set query ':P :Q SELECT * FROM r5n WHERE (greatest(r2, r3, r4) - least(r2, r3, r4)) IN (0, 2) ORDER BY r2, r3, r4, n LIMIT 5;'
\i :run_query

-- Backward scan
\set query ':P :Q SELECT * FROM r5n WHERE (greatest(r2, r3, r4) - least(r2, r3, r4)) IN (0, 2) ORDER BY r2 DESC, r3 DESC, r4 DESC, n LIMIT 5;'
\i :run_query

-- Targets
\set query ':P :Q SELECT (greatest(r2, r3, r4) - least(r2, r3, r4)), 1, (greatest(r2, r3, r4) - least(r2, r3, r4)) FROM r5n WHERE (greatest(r2, r3, r4) - least(r2, r3, r4)) IN (0, 2) ORDER BY r2 DESC, r3 DESC, r4 DESC, n LIMIT 5;'
\i :run_query

-- Secondary index scan VS merge PK scan
-- Third hint is to use the PK index: a colocated secondary index scan bundles
-- its table read into the index RPC and stays cheaper, so the second hint does
-- not switch to the merge PK scan as it does in yb.orig.merge_scan_range.
\set query ':P :Q SELECT (greatest(r2, r3, r4) - least(r2, r3, r4)), r2, r3, r4, n, r1 FROM r5n WHERE r1 IN (1, 2, 3, 4, 5) AND (greatest(r2, r3, r4) - least(r2, r3, r4)) = 4 ORDER BY r2, r3, r4, n LIMIT 5;'
\set Q3 '/*+IndexScan(r5n r5n_pkey) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query
\unset Q3

-- Merge secondary index scan VS merge PK scan
-- The second hint ends up using the expression index here and the PK index in
-- yb.orig.merge_scan_range, so the third hint is to use the PK index.
-- TODO(#41841): the second hint should use the PK index.
\set query ':P :Q SELECT r2, r3, r4, n, r1, (greatest(r2, r3, r4) - least(r2, r3, r4)) FROM r5n WHERE r1 IN (1, 2, 3, 4) AND (greatest(r2, r3, r4) - least(r2, r3, r4)) IN (1, 2, 3, 4) ORDER BY r2, r3, r4, n LIMIT 5;'
\set Q3 '/*+IndexScan(r5n r5n_pkey) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query
\unset Q3

-- =, IN, sort... on the expression column
\set query ':P :Q SELECT r3, r4, n, r2, (greatest(r2, r3, r4) - least(r2, r3, r4)) FROM r5n WHERE (greatest(r2, r3, r4) - least(r2, r3, r4)) = 4 AND r2 IN (1, 3, 5) ORDER BY r3, r4, n LIMIT 5;'
\set Q3 '/*+IndexScan(r5n r5n_expr_r2_r3_r4_idx) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query
\unset Q3

-- (Drop this index)
DROP INDEX r5n_expr_r2_r3_r4_idx;

--
-- Expression middle secondary index
--
CREATE INDEX NONCONCURRENTLY ON r5n (r2 ASC, r3, (r4 + 0), r5, r4);
ANALYZE r5n;

-- DISTINCT
-- The merge sort keys stop before the expression column, which leaves the
-- merge distinct path with fewer pathkeys than its distinct prefix, the
-- state #36012 guards against.  The path wins as a forward scan whose merge
-- order on r3 feeds an Incremental Sort.  Without the #36012 reset of
-- yb_distinct_nkeys in yb_finalize_merge_scan_info, the merge-on EXPLAIN
-- fails an assertion.
-- Index only scan is off, since only a plain index scan on a colocated index
-- needs its merge sort keys to stop before an expression column (issue #36017).
SET enable_indexonlyscan = off;
\set query ':P :Q SELECT DISTINCT r3, r4 + 0, r5, r4 FROM r5n WHERE r2 IN (0, 1) ORDER BY r3, r4 + 0, r5, r4 LIMIT 5;'
\i :run_query
RESET enable_indexonlyscan;

-- (Drop this index)
DROP INDEX r5n_r2_r3_expr_r5_r4_idx;

--
-- Expression suffix secondary index
-- Expressions in a secondary colocated index are useless for merge scan
--
CREATE INDEX NONCONCURRENTLY ON r5n (r2 ASC, r3 DESC, (-r4));
ANALYZE r5n;

-- Forward scan
\set query ':P :Q SELECT * FROM r5n WHERE r2 IN (0, 2) ORDER BY r3 DESC, -r4, n LIMIT 5;'
\i :run_query

-- Backward scan
\set query ':P :Q SELECT * FROM r5n WHERE r2 IN (0, 2) ORDER BY r3 ASC, -r4 DESC, n LIMIT 5;'
\i :run_query

-- Targets
\set query ':P :Q SELECT -r4, 1, -r4 FROM r5n WHERE r2 IN (0, 2) ORDER BY r3 ASC, -r4 DESC, n LIMIT 5;'
\i :run_query

-- (Drop this index)
DROP INDEX r5n_r2_r3_expr_idx;

--
-- Duplicate columns secondary index
--
CREATE INDEX NONCONCURRENTLY ON r5n (r2 ASC, (r3 + r4), r2 DESC, (r3 + r4), r2, r5);
ANALYZE r5n;

-- No order
-- Merge scan should not be used.
\set query ':explain :Q SELECT * FROM r5n WHERE r2 IN (0, 1, 2, 3) LIMIT 5;'
\i :run_query

-- Following queries send various numbers of requests/scan various number of rows
-- due to non-deterministic order of equal rows in merge sort, hide their DIST
\set explain 'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, SUMMARY OFF, TIMING OFF, BUFFERS OFF)'

-- Forward scan
\set query ':P :Q SELECT * FROM r5n WHERE r2 IN (0, 1, 2, 3) AND (r3 + r4) IN (4, 5) ORDER BY r5, n LIMIT 5;'
\i :run_query

-- Forward scan (v2)
-- Merge scan is not used.
\set query ':explain :Q SELECT * FROM r5n WHERE r2 IN (0, 1, 2, 3) ORDER BY (r3 + r4), r2 DESC, n LIMIT 5;'
\i :run_query

-- Backward scan
\set query ':P :Q SELECT * FROM r5n WHERE r2 IN (0, 1, 2, 3) AND (r3 + r4) IN (4, 5) ORDER BY r5 DESC, n LIMIT 5;'
\i :run_query

-- Backward scan (v2)
-- Merge scan is not used.
\set query ':explain :Q SELECT * FROM r5n WHERE r2 IN (0, 1, 2, 3) ORDER BY (r3 + r4) DESC, r2, n LIMIT 5;'
\i :run_query

-- Targets
-- Order by an expression in the embedded index
-- Merge scan should not be used.
\set query ':P :Q SELECT r5, 1, r5 FROM r5n WHERE r2 IN (0, 1, 2, 3) ORDER BY (r3 + r4) DESC, r5 DESC, n LIMIT 5;'
\i :run_query

-- Targets (v2)
-- Merge scan is not used.
\set query ':explain :Q SELECT r5, 1, r5 FROM r5n WHERE r2 IN (0, 1, 2, 3) ORDER BY (r3 + r4) DESC, r2, n LIMIT 5;'
\i :run_query

-- Expression column tied to a plain column
-- Third hint is to encourage merge scan by pinning the index and disabling
-- sort.
-- TODO(#36180): the third hint should use merge scan.
\set query ':P :Q SELECT r4, r2, n FROM r5n WHERE r2 IN (0, 1, 2, 3) AND r4 = r3 + r4 ORDER BY r4, n LIMIT 5;'
\set Q3 '/*+IndexScan(r5n r5n_r2_expr_r21_expr1_r22_r5_idx) Set(yb_max_merge_scan_streams 64) Set(enable_sort off)*/'
\i :run_query
\unset Q3

-- (Reset the explain change)
\set explain 'EXPLAIN (ANALYZE, DIST, VERBOSE, COSTS OFF, SUMMARY OFF, TIMING OFF, BUFFERS OFF)'

-- (Drop this index)
DROP INDEX r5n_r2_expr_r21_expr1_r22_r5_idx;

--
-- Cast expression secondary index
--
CREATE INDEX NONCONCURRENTLY ON r5n (r2 ASC, (r3::oid), r4);
ANALYZE r5n;

-- Following queries send various numbers of requests/scan various number of rows
-- due to non-deterministic order of equal rows in merge sort, hide their DIST
\set explain 'EXPLAIN (ANALYZE, VERBOSE, COSTS OFF, SUMMARY OFF, TIMING OFF, BUFFERS OFF)'

-- Order by the cast expression
-- TODO(#36180): this should use merge scan.
\set query ':P :Q SELECT r3, r2, n FROM r5n WHERE r2 IN (0, 1, 2, 3) ORDER BY r3::oid, n LIMIT 5;'
\i :run_query

-- (Reset the explain change)
\set explain 'EXPLAIN (ANALYZE, DIST, VERBOSE, COSTS OFF, SUMMARY OFF, TIMING OFF, BUFFERS OFF)'

-- (Drop this index)
DROP INDEX r5n_r2_r3_r4_idx;

-- test yb_enable_advanced_index_cond_fold flag off
SET yb_enable_advanced_index_cond_fold = off;
\set query ':P :Q SELECT r1, r3, r4, r5, n, r2 FROM r5n WHERE r1 = 7 AND r2 IN (1, 2, 3, 4) AND r2 IN (0, 2, 4, 6, 8) ORDER BY r3, r4, r5, n LIMIT 5;'
\i :run_query
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 > 1 AND r1 IN (0, 2, 4, 6, 8) AND r1 < 7 ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (1, 2, 3, 4, 5, 6) AND r1 IN (3, 4, 5, 6, 7) AND r1 IN (5, 6, 7, 8, 9, 10) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query
\set query ':P :Q SELECT r2, r3, r4, r5, n, r1 FROM r5n WHERE r1 IN (0, 2, 4, 6, 8) AND r1 > ANY (ARRAY[0, 2, 4, 6, 8]) ORDER BY r2, r3, r4, r5, n LIMIT 5;'
\i :run_query
RESET yb_enable_advanced_index_cond_fold;

--
-- EXPLAIN FORMAT JSON
--
CREATE FUNCTION get_explain_property(query text, property text) RETURNS jsonb LANGUAGE plpgsql AS $$
DECLARE
    plan jsonb;
BEGIN
    FOR plan IN EXECUTE 'EXPLAIN (ANALYZE, DIST, FORMAT JSON, VERBOSE)' || query LOOP
        RETURN plan->0->'Plan'->property;
    END LOOP;
END $$;

SELECT get_explain_property(hint || 'SELECT * FROM r5n WHERE r1 IN (1, 2, 3) ORDER BY r2', property)
FROM unnest(ARRAY['/*+Set(yb_max_merge_scan_streams 0)*/',
                  '/*+Set(yb_max_merge_scan_streams 64)*/']) AS hint,
     unnest(ARRAY['Merge Sort Key',
                  'Merge Stream Key',
                  'Merge Streams',
                  'Merge Cond']) AS property;
