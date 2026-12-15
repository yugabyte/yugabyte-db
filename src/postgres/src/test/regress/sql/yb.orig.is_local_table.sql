-- TODO(#29196): [bug] 16 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
-- Tests for yb_is_local_table: Verify that use of this function in different cases
-- ensures that only data FROM the local region is picked.

-- Test setup.
-- The cluster has been setup with 4 nodes: cloud1.region1.zone1, cloud1.region1.zone2,
-- cloud1.region2.zone2, cloud2.region2.zone2.
-- By default, we connect to the node with cloud1.region1.zone1, therefore tables in
-- cloud1.region1 are considered local.

-- Create two tablespaces, one cloud local and the other region local.
CREATE TABLESPACE regionlocal WITH (replica_placement='{"num_replicas":1, "placement_blocks":[{"cloud":"cloud1","region":"region1","zone":"zone2","min_num_replicas":1}]}');
CREATE TABLESPACE cloudlocal WITH (replica_placement='{"num_replicas":1, "placement_blocks":[{"cloud":"cloud1","region":"region2","zone":"zone1","min_num_replicas":1}]}');

-- Sanity test with LIST partition hierarchy.
CREATE TABLE list_partitioned (partkey char) PARTITION BY LIST(partkey);
-- Default partition is local.
CREATE TABLE lp_default_local PARTITION OF list_partitioned DEFAULT TABLESPACE regionlocal;
-- Partition without a custom  tablespace.
CREATE TABLE lp_ad_notbsp PARTITION OF list_partitioned FOR VALUES in ('a', 'd');
-- Local partition.
CREATE TABLE lp_bc_local PARTITION OF list_partitioned FOR VALUES in ('b', 'c') TABLESPACE regionlocal;
-- Null partition, remote.
CREATE TABLE lp_null_remote PARTITION OF list_partitioned FOR VALUES in (null) TABLESPACE cloudlocal;
-- Sub-partitions, one local and one remote.
CREATE TABLE lp_efgh PARTITION OF list_partitioned FOR VALUES in ('e', 'f', 'g', 'h') PARTITION BY LIST(partkey);
CREATE TABLE lp_ef_notbsp PARTITION OF lp_efgh FOR VALUES in ('e', 'f');
CREATE TABLE lp_gh_local PARTITION OF lp_efgh FOR VALUES in ('g', 'h') TABLESPACE regionlocal;

-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                         QUERY PLAN
--    Append
--      ->  Seq Scan on lp_ad_notbsp list_partitioned_1
--            Filter: yb_is_local_table(tableoid)
--      ->  Seq Scan on lp_bc_local list_partitioned_2
--            Filter: yb_is_local_table(tableoid)
--      ->  Seq Scan on lp_ef_notbsp list_partitioned_4
--            Filter: yb_is_local_table(tableoid)
--      ->  Seq Scan on lp_gh_local list_partitioned_5
--            Filter: yb_is_local_table(tableoid)
--      ->  Seq Scan on lp_default_local list_partitioned_6
--            Filter: yb_is_local_table(tableoid)
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM list_partitioned WHERE yb_is_local_table(tableoid);
RESET yb_enable_cbo;

-- Sanity test with HASH partition hierarchy.
CREATE TABLE hash_partitioned (partkey int, partkey2 int) PARTITION BY HASH(partkey);
CREATE TABLE hp0_local PARTITION OF hash_partitioned FOR VALUES WITH (modulus 3, remainder 0) TABLESPACE regionlocal;
CREATE TABLE hp1_remote PARTITION OF hash_partitioned FOR VALUES WITH (modulus 3, remainder 1) TABLESPACE cloudlocal;
-- Sub partitions, one local and the other remote.
CREATE TABLE hp2 PARTITION OF hash_partitioned FOR VALUES WITH (modulus 3, remainder 2) PARTITION BY HASH(partkey);
CREATE TABLE hp2_1_local PARTITION OF hp2 FOR VALUES WITH (modulus 2, remainder 0) TABLESPACE regionlocal;
CREATE TABLE hp2_2_notbsp PARTITION OF hp2 FOR VALUES WITH (modulus 2, remainder 1);

-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Append
--      ->  Seq Scan on hp0_local hash_partitioned_1
--            Filter: yb_is_local_table(tableoid)
--      ->  Seq Scan on hp2_1_local hash_partitioned_3
--            Filter: yb_is_local_table(tableoid)
--      ->  Seq Scan on hp2_2_notbsp hash_partitioned_4
--            Filter: yb_is_local_table(tableoid)
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM hash_partitioned WHERE yb_is_local_table(tableoid);
RESET yb_enable_cbo;

-- Sanity test with RANGE partition hierarchy.
CREATE TABLE range_partitioned (partkey int, partvalue int) PARTITION BY RANGE (partkey);
-- Remote default partition.
CREATE TABLE rp_default_remote PARTITION OF range_partitioned DEFAULT TABLESPACE cloudlocal;
-- One local and one remote partition.
CREATE TABLE rp_10_15_remote PARTITION OF range_partitioned FOR VALUES FROM (10) TO (15) TABLESPACE cloudlocal;
CREATE TABLE rp_15_20_local PARTITION OF range_partitioned FOR VALUES FROM (15) TO (20) TABLESPACE regionlocal;
--Sub-partitions, one local and one remote.
CREATE TABLE rp_1_10 PARTITION OF range_partitioned FOR VALUES FROM (1) TO (10) PARTITION BY RANGE(partkey);
CREATE TABLE rp_1_5_notbsp PARTITION OF rp_1_10 FOR VALUES FROM (1) TO (5);
CREATE TABLE rp_5_10_local PARTITION OF rp_1_10 FOR VALUES FROM (5) TO (10) TABLESPACE regionlocal;

-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                         QUERY PLAN
--    Append
--      ->  Seq Scan on rp_1_5_notbsp range_partitioned_2
--            Filter: yb_is_local_table(tableoid)
--      ->  Seq Scan on rp_5_10_local range_partitioned_3
--            Filter: yb_is_local_table(tableoid)
--      ->  Seq Scan on rp_15_20_local range_partitioned_4
--            Filter: yb_is_local_table(tableoid)
--   (7 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM range_partitioned WHERE yb_is_local_table(tableoid);
RESET yb_enable_cbo;

-- Sanity test with JOIN across partition hierarchies.
-- The function is invoked only across hash_partitioned, so scan all partitions of
-- range_partitioned, but only local partitions of hash_partitioned.
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                                 QUERY PLAN
--    Merge Join
--      Merge Cond: (hash_partitioned.partkey = range_partitioned.partkey)
--      ->  Sort
--            Sort Key: hash_partitioned.partkey
--            ->  Append
--                  ->  Seq Scan on hp0_local hash_partitioned_1
--                        Filter: yb_is_local_table(tableoid)
--                  ->  Seq Scan on hp2_1_local hash_partitioned_3
--                        Filter: yb_is_local_table(tableoid)
--                  ->  Seq Scan on hp2_2_notbsp hash_partitioned_4
--                        Filter: yb_is_local_table(tableoid)
--      ->  Sort
--            Sort Key: range_partitioned.partkey
--            ->  Append
--                  ->  Seq Scan on rp_1_5_notbsp range_partitioned_2
--                  ->  Seq Scan on rp_5_10_local range_partitioned_3
--                  ->  Seq Scan on rp_10_15_remote range_partitioned_4
--                  ->  Seq Scan on rp_15_20_local range_partitioned_5
--                  ->  Seq Scan on rp_default_remote range_partitioned_6
--   (19 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM range_partitioned INNER JOIN hash_partitioned ON range_partitioned.partkey = hash_partitioned.partkey WHERE yb_is_local_table(hash_partitioned.tableoid);
RESET yb_enable_cbo;

-- TODO (deepthi): The following query should prune out the local partition but it does not.
-- Fix this in a later patch.
EXPLAIN (COSTS OFF) SELECT * FROM range_partitioned WHERE NOT yb_is_local_table(tableoid);

-- TODO (deepthi): The following query should result in an IndexOnly scan but currently it does not.
-- Fix this in a later patch.
CREATE INDEX rp_idx ON range_partitioned(partvalue);
-- Because of varying costs, sometimes seq scan may be picked instead of IndexScan. For the purposes
-- of this test, it does not matter either way. Disable seq scan for this test to make the test
-- deterministic.
SET enable_seqscan=false;
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                                           QUERY PLAN
--    Append
--      ->  Index Scan using rp_1_5_notbsp_partvalue_idx on rp_1_5_notbsp range_partitioned_2
--            Index Cond: (partvalue = 5)
--            Filter: yb_is_local_table(tableoid)
--      ->  Index Scan using rp_5_10_local_partvalue_idx on rp_5_10_local range_partitioned_3
--            Index Cond: (partvalue = 5)
--            Filter: yb_is_local_table(tableoid)
--      ->  Index Scan using rp_15_20_local_partvalue_idx on rp_15_20_local range_partitioned_4
--            Index Cond: (partvalue = 5)
--            Filter: yb_is_local_table(tableoid)
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT partvalue FROM range_partitioned WHERE yb_is_local_table(tableoid) AND partvalue = 5;
RESET yb_enable_cbo;
SET enable_seqscan=true;

-- Update test.
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                            QUERY PLAN
--    Update on range_partitioned
--      Update on rp_1_5_notbsp range_partitioned_2
--      Update on rp_5_10_local range_partitioned_3
--      Update on rp_15_20_local range_partitioned_4
--      ->  Append
--            ->  Seq Scan on rp_1_5_notbsp range_partitioned_2
--                  Filter: yb_is_local_table(tableoid)
--            ->  Seq Scan on rp_5_10_local range_partitioned_3
--                  Filter: yb_is_local_table(tableoid)
--            ->  Seq Scan on rp_15_20_local range_partitioned_4
--                  Filter: yb_is_local_table(tableoid)
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) UPDATE range_partitioned SET partvalue = 5 WHERE yb_is_local_table(tableoid);
RESET yb_enable_cbo;
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                            QUERY PLAN
--    Update on list_partitioned
--      Update on lp_ad_notbsp list_partitioned_1
--      Update on lp_bc_local list_partitioned_2
--      Update on lp_ef_notbsp list_partitioned_4
--      Update on lp_gh_local list_partitioned_5
--      Update on lp_default_local list_partitioned_6
--      ->  Append
--            ->  Seq Scan on lp_ad_notbsp list_partitioned_1
--                  Filter: yb_is_local_table(tableoid)
--            ->  Seq Scan on lp_bc_local list_partitioned_2
--                  Filter: yb_is_local_table(tableoid)
--            ->  Seq Scan on lp_ef_notbsp list_partitioned_4
--                  Filter: yb_is_local_table(tableoid)
--            ->  Seq Scan on lp_gh_local list_partitioned_5
--                  Filter: yb_is_local_table(tableoid)
--            ->  Seq Scan on lp_default_local list_partitioned_6
--                  Filter: yb_is_local_table(tableoid)
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) UPDATE list_partitioned SET partkey = 5 WHERE yb_is_local_table(tableoid);
RESET yb_enable_cbo;
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Update on hash_partitioned
--      Update on hp0_local hash_partitioned_1
--      Update on hp2_1_local hash_partitioned_3
--      Update on hp2_2_notbsp hash_partitioned_4
--      ->  Append
--            ->  Seq Scan on hp0_local hash_partitioned_1
--                  Filter: yb_is_local_table(tableoid)
--            ->  Seq Scan on hp2_1_local hash_partitioned_3
--                  Filter: yb_is_local_table(tableoid)
--            ->  Seq Scan on hp2_2_notbsp hash_partitioned_4
--                  Filter: yb_is_local_table(tableoid)
--   (11 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) UPDATE hash_partitioned SET partkey = 5 WHERE yb_is_local_table(tableoid);
RESET yb_enable_cbo;

-- Sanity test for multi-key partitioning.
CREATE TABLE multikey (a int, b int) PARTITION BY RANGE (a, b);
CREATE TABLE multikey_default_local PARTITION OF multikey DEFAULT TABLESPACE regionlocal;
CREATE TABLE multikey0 PARTITION OF multikey FOR VALUES FROM (minvalue, minvalue) TO (1, minvalue) TABLESPACE cloudlocal;
CREATE TABLE multikey1_local PARTITION OF multikey FOR VALUES FROM (1, minvalue) TO (1, 1) TABLESPACE regionlocal;
CREATE TABLE multikey2 PARTITION OF multikey FOR VALUES FROM (1, 1) TO (2, minvalue);
CREATE TABLE multikey3_local PARTITION OF multikey FOR VALUES FROM (2, minvalue) TO (2, 1) TABLESPACE regionlocal;
CREATE TABLE multikey4 PARTITION OF multikey FOR VALUES FROM (2, 1) TO (2, maxvalue) TABLESPACE cloudlocal;
CREATE TABLE multikey5 PARTITION OF multikey FOR VALUES FROM (2, maxvalue) TO (maxvalue, maxvalue);

-- Query with one partition key and function.
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                        QUERY PLAN
--    Append
--      ->  Seq Scan on multikey1_local multikey_1
--            Storage Filter: (a < 2)
--            Filter: yb_is_local_table(tableoid)
--      ->  Seq Scan on multikey2 multikey_2
--            Storage Filter: (a < 2)
--            Filter: yb_is_local_table(tableoid)
--      ->  Seq Scan on multikey_default_local multikey_3
--            Storage Filter: (a < 2)
--            Filter: yb_is_local_table(tableoid)
--   (10 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM multikey WHERE a < 2 AND yb_is_local_table(tableoid);
RESET yb_enable_cbo;
-- Query with both partition keys.
EXPLAIN (COSTS OFF) SELECT * FROM multikey WHERE a = 2 AND b < 1 AND yb_is_local_table(tableoid);
-- Query with null check.
EXPLAIN (COSTS OFF) SELECT * FROM multikey WHERE b is null AND yb_is_local_table(tableoid);

-- Sanity Test for 3 types of JOINs.
-- Create prt1, a partition hierarchy with multiples of 20 in the range 0 to 600.
CREATE TABLE prt1 (a int) PARTITION BY RANGE(a);
CREATE TABLE prt1_p1 PARTITION OF prt1 FOR VALUES FROM (0) TO (250);
CREATE TABLE prt1_p2_local PARTITION OF prt1 FOR VALUES FROM (250) TO (500) TABLESPACE regionlocal;
CREATE TABLE prt1_p3 PARTITION OF prt1 FOR VALUES FROM (500) TO (600);
INSERT INTO prt1 SELECT i FROM generate_series(0, 599) i WHERE i % 20 = 0;

-- Create prt2 with same partition hierarchy as prt1 but with multiples of 30.
CREATE TABLE prt2 ( b int) PARTITION BY RANGE(b);
CREATE TABLE prt2_p1 PARTITION OF prt2 FOR VALUES FROM (0) TO (250);
CREATE TABLE prt2_p2_local PARTITION OF prt2 FOR VALUES FROM (250) TO (500) TABLESPACE regionlocal;
CREATE TABLE prt2_p3 PARTITION OF prt2 FOR VALUES FROM (500) TO (600);
INSERT INTO prt2 SELECT i FROM generate_series(0, 599) i WHERE i % 30 = 0;

-- Inner Join. Pick local tables with a < 450.
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Merge Join
--      Merge Cond: (t1.a = t2.b)
--      ->  Sort
--            Sort Key: t1.a
--            ->  Append
--                  ->  Seq Scan on prt1_p1 t1_1
--                        Storage Filter: (a < 450)
--                        Filter: yb_is_local_table(tableoid)
--                  ->  Seq Scan on prt1_p2_local t1_2
--                        Storage Filter: (a < 450)
--                        Filter: yb_is_local_table(tableoid)
--      ->  Sort
--            Sort Key: t2.b
--            ->  Append
--                  ->  Seq Scan on prt2_p1 t2_1
--                  ->  Seq Scan on prt2_p2_local t2_2
--                  ->  Seq Scan on prt2_p3 t2_3
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF)
SELECT t1.a, t2.b FROM prt1 t1, prt2 t2 WHERE t1.a = t2.b AND t1.a < 450 AND yb_is_local_table(t1.tableoid) ORDER BY t1.a, t2.b;
RESET yb_enable_cbo;
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--     a  |  b
--      0 |   0
--     60 |  60
--    120 | 120
--    180 | 180
--    240 | 240
--    300 | 300
--    360 | 360
--    420 | 420
--   (8 rows)
SET yb_enable_cbo = legacy_mode;
SELECT t1.a, t2.b FROM prt1 t1, prt2 t2 WHERE t1.a = t2.b AND t1.a < 450 AND yb_is_local_table(t1.tableoid) ORDER BY t1.a, t2.b;
RESET yb_enable_cbo;

-- Left Join.
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Incremental Sort
--      Sort Key: prt1.a, prt2.b
--      Presorted Key: prt1.a
--      ->  Merge Left Join
--            Merge Cond: (prt1.a = prt2.b)
--            ->  Sort
--                  Sort Key: prt1.a
--                  ->  Append
--                        ->  Seq Scan on prt1_p1 prt1_1
--                              Storage Filter: (a < 450)
--                        ->  Seq Scan on prt1_p2_local prt1_2
--                              Storage Filter: (a < 450)
--            ->  Sort
--                  Sort Key: prt2.b
--                  ->  Append
--                        ->  Seq Scan on prt2_p1 prt2_1
--                              Filter: yb_is_local_table(tableoid)
--                        ->  Seq Scan on prt2_p2_local prt2_2
--                              Filter: yb_is_local_table(tableoid)
--                        ->  Seq Scan on prt2_p3 prt2_3
--                              Filter: yb_is_local_table(tableoid)
--   (21 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF)
SELECT t1.a, t2.b FROM (SELECT * FROM prt1 WHERE a < 450) t1 LEFT JOIN (SELECT * FROM prt2 WHERE yb_is_local_table(prt2.tableoid)) t2 ON t1.a = t2.b ORDER BY t1.a, t2.b;
RESET yb_enable_cbo;
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--     a  |  b
--      0 |   0
--     20 |
--     40 |
--     60 |  60
--     80 |
--    100 |
--    120 | 120
--    140 |
--    160 |
--    180 | 180
--    200 |
--    220 |
--    240 | 240
--    260 |
--    280 |
--    300 | 300
--    320 |
--    340 |
--    360 | 360
--    380 |
--    400 |
--    420 | 420
--    440 |
--   (23 rows)
SET yb_enable_cbo = legacy_mode;
SELECT t1.a, t2.b FROM (SELECT * FROM prt1 WHERE a < 450) t1 LEFT JOIN (SELECT * FROM prt2 WHERE yb_is_local_table(prt2.tableoid)) t2 ON t1.a = t2.b ORDER BY t1.a, t2.b;
RESET yb_enable_cbo;

-- Full Join.
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                           QUERY PLAN
--    Sort
--      Sort Key: prt1.a, prt2.b
--      ->  Hash Full Join
--            Hash Cond: (prt1.a = prt2.b)
--            ->  Append
--                  ->  Seq Scan on prt1_p1 prt1_1
--                        Filter: yb_is_local_table(tableoid)
--                  ->  Seq Scan on prt1_p2_local prt1_2
--                        Filter: yb_is_local_table(tableoid)
--                  ->  Seq Scan on prt1_p3 prt1_3
--                        Filter: yb_is_local_table(tableoid)
--            ->  Hash
--                  ->  Append
--                        ->  Seq Scan on prt2_p2_local prt2_1
--                              Storage Filter: (b > 250)
--                        ->  Seq Scan on prt2_p3 prt2_2
--                              Storage Filter: (b > 250)
--   (17 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF)
SELECT t1.a, t2.b FROM (SELECT * FROM prt1 WHERE yb_is_local_table(prt1.tableoid)) t1 FULL JOIN (SELECT * FROM prt2 WHERE b > 250) t2 ON t1.a = t2.b ORDER BY t1.a, t2.b;
RESET yb_enable_cbo;
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--     a  |  b
--      0 |
--     20 |
--     40 |
--     60 |
--     80 |
--    100 |
--    120 |
--    140 |
--    160 |
--    180 |
--    200 |
--    220 |
--    240 |
--    260 |
--    280 |
--    300 | 300
--    320 |
--    340 |
--    360 | 360
--    380 |
--    400 |
--    420 | 420
--    440 |
--    460 |
--    480 | 480
--    500 |
--    520 |
--    540 | 540
--    560 |
--    580 |
--        | 270
--        | 330
--        | 390
--        | 450
--        | 510
--        | 570
--   (36 rows)
SET yb_enable_cbo = legacy_mode;
SELECT t1.a, t2.b FROM (SELECT * FROM prt1 WHERE yb_is_local_table(prt1.tableoid)) t1 FULL JOIN (SELECT * FROM prt2 WHERE b > 250) t2 ON t1.a = t2.b ORDER BY t1.a, t2.b;
RESET yb_enable_cbo;

-- Semi-join
-- TODO(#29196): [bug] WRONG RESULTS with yb_enable_cbo = on. yb_is_local_table() returns true for a table without a tablespace.
-- yb_enable_cbo = on turns yb_use_cluster_config_for_geolocation_costing on. This cluster has no placement policy.
-- get_geolocation_distance_from_cluster_config() then returns ZONE_LOCAL. Partitions without a tablespace are not pruned.
-- Output with yb_enable_cbo = on:
--                                QUERY PLAN
--    Sort
--      Sort Key: t1.a
--      ->  Hash Join
--            Hash Cond: (t1.a = t2.b)
--            ->  Append
--                  ->  Seq Scan on prt1_p1 t1_1
--                  ->  Seq Scan on prt1_p2_local t1_2
--                  ->  Seq Scan on prt1_p3 t1_3
--            ->  Hash
--                  ->  HashAggregate
--                        Group Key: t2.b
--                        ->  Append
--                              ->  Seq Scan on prt2_p1 t2_1
--                                    Filter: yb_is_local_table(tableoid)
--                              ->  Seq Scan on prt2_p2_local t2_2
--                                    Filter: yb_is_local_table(tableoid)
--                              ->  Seq Scan on prt2_p3 t2_3
--                                    Filter: yb_is_local_table(tableoid)
--   (18 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF)
SELECT t1.* FROM prt1 t1 WHERE t1.a IN (SELECT t2.b FROM prt2 t2 WHERE yb_is_local_table(t2.tableoid)) ORDER BY t1.a;
RESET yb_enable_cbo;

-- TEMP tables.
CREATE TEMP TABLE temp_partitioned (partkey char) PARTITION BY LIST(partkey);
CREATE TEMP TABLE tp1 PARTITION OF temp_partitioned FOR VALUES in ('a', 'd');
CREATE TEMP TABLE tp2 PARTITION OF temp_partitioned FOR VALUES in ('b', 'c');

EXPLAIN (COSTS OFF) SELECT * FROM temp_partitioned WHERE yb_is_local_table(tableoid);

-- Cleanup.
DROP TABLE range_partitioned;
DROP TABLE list_partitioned;
DROP TABLE hash_partitioned;
DROP TABLE multikey;
DROP TABLE prt1;
DROP TABLE prt2;
DROP TABLE temp_partitioned;
DROP TABLESPACE regionlocal;
DROP TABLESPACE cloudlocal;
