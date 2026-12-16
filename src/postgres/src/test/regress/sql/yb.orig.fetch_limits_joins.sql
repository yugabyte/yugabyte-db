-- TODO(#29196): [plan-regression][coverage-loss] 14 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
-- #### nested loop joins ####
SET yb_fetch_size_limit = 0;
SET yb_fetch_row_limit = 1024;
SET yb_bnl_batch_size = 1;
-- the default behaviour sends 6 RPCs for the outer table
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan, Nested Loop -> Hash, Hash Join, Seq Scan. Index t_small_pkey is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t_large t_small)) NestLoop(t_large t_small) SeqScan(t_large) IndexScan(t_small t_small_pkey) */
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_large.a = t_small.a)
--      ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 2
--            Storage Table Read Ops: 6
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 2
--                  Storage Table Read Ops: 6
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 4
--    Storage Read Ops: 12
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) SELECT * FROM t_large JOIN t_small ON t_large.a = t_small.a;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan, Nested Loop -> Hash, Hash Join, Seq Scan. Index t_large_pkey is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t_small t_large)) NestLoop(t_small t_large) SeqScan(t_small) IndexScan(t_large t_large_pkey) */
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_large.a = t_small.a)
--      ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 2
--            Storage Table Read Ops: 6
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 2
--                  Storage Table Read Ops: 6
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 4
--    Storage Read Ops: 12
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) SELECT * FROM t_small JOIN t_large ON t_large.a = t_small.a;
RESET yb_enable_cbo;

SET yb_fetch_size_limit = '50kB';
SET yb_fetch_row_limit = 10000;
-- we require more requests to collect the rows of the outer table when it is large.
-- the inner table is unchanged at 1 RPC per row.
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan, Nested Loop -> Hash, Hash Join, Seq Scan. Index t_small_pkey is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t_large t_small)) NestLoop(t_large t_small) SeqScan(t_large) IndexScan(t_small t_small_pkey) */
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_large.a = t_small.a)
--      ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 34
--            Storage Table Read Ops: 101
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 2
--                  Storage Table Read Ops: 6
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 36
--    Storage Read Ops: 107
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) SELECT * FROM t_large JOIN t_small ON t_large.a = t_small.a;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan, Nested Loop -> Hash, Hash Join, Seq Scan. Index t_large_pkey is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t_small t_large)) NestLoop(t_small t_large) SeqScan(t_small) IndexScan(t_large t_large_pkey) */
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_small.a = t_large.a)
--      ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 2
--            Storage Table Read Ops: 6
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 34
--                  Storage Table Read Ops: 101
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 36
--    Storage Read Ops: 107
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) SELECT * FROM t_small JOIN t_large ON t_large.a = t_small.a;
RESET yb_enable_cbo;

-- #### batch nested loop joins ####
SET yb_bnl_batch_size = 1024;
-- now we can request large amounts of rows from the inner table - these are still bound by the size limit
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan, YB Batched Nested Loop -> Hash, Hash Join, Seq Scan. Index t_small_pkey is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t_large t_small)) YbBatchedNL(t_large t_small) SeqScan(t_large) IndexScan(t_small t_small_pkey) */
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_large.a = t_small.a)
--      ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 34
--            Storage Table Read Ops: 101
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 2
--                  Storage Table Read Ops: 6
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 36
--    Storage Read Ops: 107
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) SELECT * FROM t_large JOIN t_small ON t_large.a = t_small.a;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan, YB Batched Nested Loop -> Hash, Hash Join, Seq Scan. Index t_large_pkey is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t_small t_large)) YbBatchedNL(t_small t_large) SeqScan(t_small) IndexScan(t_large t_large_pkey) */
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_small.a = t_large.a)
--      ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 2
--            Storage Table Read Ops: 6
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 34
--                  Storage Table Read Ops: 101
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 36
--    Storage Read Ops: 107
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) SELECT * FROM t_small JOIN t_large ON t_large.a = t_small.a;
RESET yb_enable_cbo;

SET yb_fetch_size_limit = '500kB';
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan, YB Batched Nested Loop -> Hash, Hash Join, Seq Scan. Index t_small_pkey is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t_large t_small)) YbBatchedNL(t_large t_small) SeqScan(t_large) IndexScan(t_small t_small_pkey) */
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_large.a = t_small.a)
--      ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 4
--            Storage Table Read Ops: 12
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 1
--                  Storage Table Read Ops: 3
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 5
--    Storage Read Ops: 15
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) SELECT * FROM t_large JOIN t_small ON t_large.a = t_small.a;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan, YB Batched Nested Loop -> Hash, Hash Join, Seq Scan. Index t_large_pkey is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ Leading((t_small t_large)) YbBatchedNL(t_small t_large) SeqScan(t_small) IndexScan(t_large t_large_pkey) */
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_small.a = t_large.a)
--      ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 1
--            Storage Table Read Ops: 3
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 4
--                  Storage Table Read Ops: 12
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 5
--    Storage Read Ops: 15
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) SELECT * FROM t_small JOIN t_large ON t_large.a = t_small.a;
RESET yb_enable_cbo;

-- YB_TODO: tests here onwards fail because proper join is not successfully chosen
SET yb_bnl_batch_size = 1; -- disable BNLJ

-- #### merge joins ####
-- ANALYZE turns BUFFERS on. The t_large sort spills, and those temp block
-- counts differ on assert builds.
SET yb_fetch_row_limit = 1024;
SET yb_fetch_size_limit = 0;

-- the default behaviour sends 6 RPCs per table
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF, BUFFERS OFF) /*+ MergeJoin(t_small t_large) */ SELECT * FROM t_large JOIN t_small ON t_large.a = t_small.a;

SET yb_fetch_row_limit = 0;
-- size limit affects both tables in a Merge Join
SET yb_fetch_size_limit = '500kB';
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF, BUFFERS OFF) /*+ MergeJoin(t_small t_large) */ SELECT * FROM t_large JOIN t_small ON t_large.a = t_small.a;
SET yb_fetch_size_limit = '50kB';
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF, BUFFERS OFF) /*+ MergeJoin(t_small t_large) */ SELECT * FROM t_large JOIN t_small ON t_large.a = t_small.a;

-- #### hash joins ####
SET yb_fetch_row_limit = 1024;
SET yb_fetch_size_limit = 0;
-- the default behaviour sends 6 RPCs per table
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_large.a = t_small.a)
--      ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 2
--            Storage Table Read Ops: 6
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 2
--                  Storage Table Read Ops: 6
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 4
--    Storage Read Ops: 12
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) /*+ HashJoin(t_small t_large) */ SELECT * FROM t_small JOIN t_large ON t_large.a = t_small.a;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_large.a = t_small.a)
--      ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 2
--            Storage Table Read Ops: 6
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 2
--                  Storage Table Read Ops: 6
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 4
--    Storage Read Ops: 12
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) /*+ HashJoin(t_small t_large) */ SELECT * FROM t_large JOIN t_small ON t_large.a = t_small.a;
RESET yb_enable_cbo;

SET yb_fetch_row_limit = 0;
-- size limit affects both tables in a HashJoin
SET yb_fetch_size_limit = '500kB';
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_small.a = t_large.a)
--      ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 1
--            Storage Table Read Ops: 3
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 4
--                  Storage Table Read Ops: 12
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 5
--    Storage Read Ops: 15
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) /*+ HashJoin(t_small t_large) */ SELECT * FROM t_small JOIN t_large ON t_large.a = t_small.a;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_large.a = t_small.a)
--      ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 4
--            Storage Table Read Ops: 12
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 1
--                  Storage Table Read Ops: 3
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 5
--    Storage Read Ops: 15
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) /*+ HashJoin(t_small t_large) */ SELECT * FROM t_large JOIN t_small ON t_large.a = t_small.a;
RESET yb_enable_cbo;
SET yb_fetch_size_limit = '50kB';
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_small.a = t_large.a)
--      ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 2
--            Storage Table Read Ops: 6
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 34
--                  Storage Table Read Ops: 101
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 36
--    Storage Read Ops: 107
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) /*+ HashJoin(t_small t_large) */ SELECT * FROM t_small JOIN t_large ON t_large.a = t_small.a;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ.
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Hash Join (actual rows=5000.00 loops=1)
--      Hash Cond: (t_large.a = t_small.a)
--      ->  Seq Scan on t_large (actual rows=5000.00 loops=1)
--            Storage Table Read Requests: 34
--            Storage Table Read Ops: 101
--            Storage Table Rows Scanned: 5000
--      ->  Hash (actual rows=5000.00 loops=1)
--            Buckets: 8192 (originally 8192)  Original Batches: 1
--            ->  Seq Scan on t_small (actual rows=5000.00 loops=1)
--                  Storage Table Read Requests: 2
--                  Storage Table Read Ops: 6
--                  Storage Table Rows Scanned: 5000
--    Storage Read Requests: 36
--    Storage Read Ops: 107
--    Storage Rows Scanned: 10000
--    Storage Write Requests: 0
--    Storage Flush Requests: 0
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (ANALYZE ON, DIST ON, COSTS OFF) /*+ HashJoin(t_small t_large) */ SELECT * FROM t_large JOIN t_small ON t_large.a = t_small.a;
RESET yb_enable_cbo;
