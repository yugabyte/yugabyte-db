--
-- See yb_merge_scan_schedule for details about the test.  Do not sort on the
-- r5n.n column because that ruins the plans.
--

\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/merge_scan_setup.sql'
\i :filename

-- Basic join without order
-- Third hint is to show hash join rightfully does not use merge scan.
-- Fourth hint is to show merge scan in a merge join.
-- Fifth hint is to show merge scan in the inner side of a merge join.
\set query ':explain :Q SELECT DISTINCT ON (a.r3, a.r4) * FROM r5n a JOIN r5n b ON a.r3 = b.r1 WHERE a.r1 = 9 AND a.r2 IN (3, 4, 5) LIMIT 5;'
\set Q3 '/*+HashJoin(a b) Set(yb_max_merge_scan_streams 64)*/'
\set Q4 '/*+MergeJoin(a b) Set(yb_max_merge_scan_streams 64)*/'
\set Q5 '/*+MergeJoin(a b) Leading((b a)) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query

-- Basic join with order
-- Merge scan supplies the leading sort columns (a.r3, a.r4) through the merge
-- join, so an incremental sort finishes the rest (a.n, b.n).
\set query ':P :Q SELECT DISTINCT ON (a.r3, a.r4) * FROM r5n a JOIN r5n b ON a.r3 = b.r1 WHERE a.r1 = 9 AND a.r2 IN (3, 4, 5) ORDER BY a.r3, a.r4, a.n, b.n LIMIT 5;'
\i :run_query
\unset Q3
\unset Q4
\unset Q5

-- DISTINCT on the SAOP column
-- The result has the rows that differ only in a.r1 (#40820).
\set query ':P :Q SELECT DISTINCT a.r2, a.r3, a.r1 FROM r5n a JOIN r5n b ON b.r1 = a.r1 WHERE a.r1 IN (0, 1, 2, 3) ORDER BY a.r2, a.r3, a.r1 LIMIT 5;'
\i :run_query

-- DISTINCT without the SAOP column
-- Only rows with a.r1 = 3 join, so the scan must return every a.r1 of each
-- (r2, r3) (#40820).
\set query ':P :Q SELECT DISTINCT a.r2, a.r3 FROM r5n a JOIN r5n b ON b.r1 = a.r1 WHERE a.r1 IN (0, 1, 2, 3) AND b.r1 >= 3 ORDER BY a.r2, a.r3 LIMIT 5;'
\i :run_query

-- DISTINCT on a stream key column with an equality condition
-- a.r1 has one value, so the merge scan keeps its Unique (#40820).
\set query ':P :Q SELECT DISTINCT a.r1, a.r3 FROM r5n a JOIN r5n b ON b.r1 = a.r3 WHERE a.r1 = 1 AND a.r2 IN (1, 2, 3) ORDER BY a.r3 LIMIT 5;'
\i :run_query

-- Non-const equivalence prefix
-- Merge scan should not be used.
\set query ':explain :Q SELECT DISTINCT ON (r5n.r3, r5n.r4) r5n.r3, r5n.r4, r5n.r5, r5n.r2, r5n.r1, h3r2n.r1 FROM r5n JOIN h3r2n ON r5n.r1 = h3r2n.r1 WHERE r5n.r2 IN (3, 4, 5) ORDER BY r5n.r3, r5n.r4, r5n.r5 LIMIT 5;'
\i :run_query

-- Non-const equivalence suffix
-- Merge scan should not be used.
\set query ':explain :Q SELECT * FROM r5n JOIN h3r2n ON r5n.r4 = h3r2n.r1 AND r5n.r5 = h3r2n.r2 WHERE r5n.r1 = 1 AND r5n.r2 IN (6, 7, 8, 9, 10) AND r5n.r3 IN (1, 2, 3, 4, 5) LIMIT 5;'
\i :run_query

-- 2-hop =-const equivalence
-- Third hint is to show that when a JOIN doesn't care about the ordering of
-- the index scan, Merge scan is not used.
-- Fourth hint is to show merge scan in a merge join.
-- Fifth hint is to show merge scan in the inner side of a merge join.
-- TODO(#29030): fifth hint should use merge scan.
\set query ':P :Q SELECT DISTINCT ON (r5n.r3, r5n.r4) r5n.r1, h3r2n.r1, r5n.r3, r5n.r4, r5n.r5, r5n.r2 FROM r5n JOIN h3r2n ON r5n.r1 = h3r2n.r1 AND r5n.r3 = h3r2n.h3 WHERE h3r2n.r1 = 9 AND r5n.r2 IN (3, 4, 5) LIMIT 5;'
\set Q3 '/*+Leading((h3r2n r5n)) Set(yb_max_merge_scan_streams 64)*/'
\set Q4 '/*+MergeJoin(h3r2n r5n) Set(yb_max_merge_scan_streams 64)*/'
\set Q5 '/*+MergeJoin(h3r2n r5n) Leading((h3r2n r5n)) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query
\unset Q3
\unset Q4
\unset Q5

-- Same as above with no DISTINCT
-- Merge scan should not be used.
-- The batched nested loop gives way to a plain one: a parameterized inner
-- path gets no first-fetch LIMIT trim, so the unparameterized alternative
-- starts cheaper.
-- TODO(#34524): extend the first-fetch trim to parameterized inner paths.
\set query ':explain :Q SELECT r5n.r1, h3r2n.r1, r5n.r3, r5n.r4, r5n.r5, r5n.r2 FROM r5n JOIN h3r2n ON r5n.r1 = h3r2n.r1 AND r5n.r3 = h3r2n.h3 WHERE h3r2n.r1 = 9 AND r5n.r2 IN (3, 4, 5) LIMIT 5;'
\i :run_query

-- Multi-hop =-const equivalence
-- Parallel append is off because a Parallel Append over the one remaining
-- partition runs it in either the leader or the worker, so the plan's row
-- counts vary between runs.
-- Third hint is to show that when a JOIN doesn't care about the ordering of
-- the index scan, Merge scan is not used.
SET enable_parallel_append = off;
\set query ':P :Q SELECT DISTINCT ON (r5n.r3, r5n.r4) r5n.r1, h3r2n.r1, parent.p1, r5n.r3, r5n.r4, r5n.r5 FROM r5n JOIN h3r2n ON r5n.r1 = h3r2n.r1 JOIN parent ON h3r2n.h1 = parent.p1 WHERE parent.p1 = 6 AND h3r2n.h1 = h3r2n.r1 AND r5n.r2 IN (3, 4, 5) ORDER BY r5n.r3, r5n.r4, r5n.r5 LIMIT 5;'
\set Q3 '/*+Leading(((h3r2n r5n) parent)) Set(yb_max_merge_scan_streams 64)*/'
\i :run_query
\unset Q3
RESET enable_parallel_append;

-- 2-hop IN-const equivalence
-- TODO(#29030): this should use merge scan; may want to use :run3.
\set query ':P :Q SELECT DISTINCT ON (r5n.r3, r5n.r4) r5n.r1, h3r2n.r1, r5n.r3, r5n.r4, r5n.r5, r5n.r2 FROM r5n JOIN h3r2n ON r5n.r1 = h3r2n.r1 WHERE h3r2n.r1 IN (1, 2) AND r5n.r2 IN (3, 4, 5) ORDER BY r5n.r3, r5n.r4, r5n.r5 LIMIT 5;'
\i :run_query
