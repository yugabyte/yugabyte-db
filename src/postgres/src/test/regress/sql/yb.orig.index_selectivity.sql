-- TODO(#29196): [plan-regression] 27 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
--
-- INDEX SELECTIVITY
--
--
-- The following queries can use any index depending on cost estimator.
--
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan. Index airports_idx2 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                       QUERY PLAN
--    Finalize Aggregate
--      ->  Index Scan using airports_pkey on airports
--            Index Cond: (iso_region = 'US-CA'::text)
--            Partial Aggregate: true
--   (4 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT count(*) FROM airports WHERE iso_region = 'US-CA';
RESET yb_enable_cbo;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY ident;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY ident LIMIT 1;
--
-- The following query should use PRIMARY KEY index.
--
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' LIMIT 1;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' ORDER BY ident LIMIT 1;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' ORDER BY ident ASC LIMIT 1;
EXPLAIN (COSTS OFF) SELECT * FROM airports  WHERE iso_region = 'US-CA' ORDER BY ident DESC LIMIT 1;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' ORDER BY iso_region, ident LIMIT 1;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND ident >= '4' LIMIT 2;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND ident < '4' LIMIT 2;
--
-- The following query should use "airports_idx1" index
--
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort. Index airports_idx1 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: name DESC
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' ORDER BY name DESC LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort. Index airports_idx1 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: name
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' ORDER BY name ASC LIMIT 1;
RESET yb_enable_cbo;
--
-- The following query should use "airports_idx2" index
--
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan, Sort. Index airports_idx2 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: gps_code
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' ORDER BY gps_code ASC LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan, Sort. Index airports_idx2 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: gps_code DESC
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' ORDER BY gps_code DESC LIMIT 1;
RESET yb_enable_cbo;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports ORDER BY iso_region, gps_code LIMIT 1;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports ORDER BY iso_region ASC, gps_code ASC LIMIT 1;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports ORDER BY iso_region DESC, gps_code DESC LIMIT 1;
--
-- The following query should use "airports_idx3" index
--
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan, Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates, ident, name
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates, ident, name LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan, Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates, ident, name
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates ASC, ident, name LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan, Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates DESC, ident DESC, name DESC
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates DESC, ident DESC, name DESC LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan, Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates, ident, name
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates, ident, name ASC LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan, Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates, ident
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates, ident LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan, Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates LIMIT 1;
RESET yb_enable_cbo;
--
-- The following query also use "airports_idx3" index but not fully-covered.
--
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates, ident, name
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates, ident, name LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates, ident, name
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates ASC, ident, name LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates DESC, ident DESC, name DESC
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates DESC, ident DESC, name DESC LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates, ident, name
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates, ident, name ASC LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates, ident
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates, ident LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates LIMIT 1;
RESET yb_enable_cbo;
--
-- The following query should use "airports_idx3" index without LIMIT.
--
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan, Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Sort
--      Sort Key: coordinates, ident, name
--      ->  Index Scan using airports_pkey on airports
--            Index Cond: (iso_region = 'US-CA'::text)
--            Storage Filter: (type = 'small_airport'::text)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates, ident, name;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan, Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Sort
--      Sort Key: coordinates, ident
--      ->  Index Scan using airports_pkey on airports
--            Index Cond: (iso_region = 'US-CA'::text)
--            Storage Filter: (type = 'small_airport'::text)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates, ident;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Index Only Scan -> Index Scan, Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Sort
--      Sort Key: coordinates
--      ->  Index Scan using airports_pkey on airports
--            Index Cond: (iso_region = 'US-CA'::text)
--            Storage Filter: (type = 'small_airport'::text)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates;
RESET yb_enable_cbo;
--
-- The following query should use "airports_idx3" index but not fully-covered and no LIMIT.
--
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Sort
--      Sort Key: coordinates, ident, name
--      ->  Index Scan using airports_pkey on airports
--            Index Cond: (iso_region = 'US-CA'::text)
--            Storage Filter: (type = 'small_airport'::text)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates, ident, name;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Sort
--      Sort Key: coordinates, ident
--      ->  Index Scan using airports_pkey on airports
--            Index Cond: (iso_region = 'US-CA'::text)
--            Storage Filter: (type = 'small_airport'::text)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates, ident;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: the plan adds Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                          QUERY PLAN
--    Sort
--      Sort Key: coordinates
--      ->  Index Scan using airports_pkey on airports
--            Index Cond: (iso_region = 'US-CA'::text)
--            Storage Filter: (type = 'small_airport'::text)
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates;
RESET yb_enable_cbo;
--
-- The following queries cannot be optimized. Either WHERE clause is missing or its given filter
-- cannot be optimized.
--
-- No where clause
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Output with yb_enable_cbo = on:
--                      QUERY PLAN
--    Index Only Scan using airports_idx3 on airports
--   (1 row)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports;
RESET yb_enable_cbo;
-- Use '!=' on hash column.
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Seq Scan -> Index Only Scan.
-- Output with yb_enable_cbo = on:
--                      QUERY PLAN
--    Index Only Scan using airports_idx3 on airports
--      Storage Filter: (iso_region <> 'US-CA'::text)
--   (2 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region != 'US-CA';
RESET yb_enable_cbo;
-- ORDER BY hash column.
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' ORDER BY type, coordinates;
-- ORDER BY in wrong direction.
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports ORDER BY iso_region ASC, gps_code DESC LIMIT 1;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Incremental Sort, Index Only Scan -> Index Scan, Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates DESC, ident, name
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates DESC, ident, name LIMIT 1;
RESET yb_enable_cbo;
-- TODO(#29196): [plan-regression] Plan changes with yb_enable_cbo = on: Incremental Sort, Index Only Scan -> Index Scan, Sort. Index airports_idx3 is no longer used (now airports_pkey).
-- Output with yb_enable_cbo = on:
--                             QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: coordinates, ident, name DESC
--            ->  Index Scan using airports_pkey on airports
--                  Index Cond: (iso_region = 'US-CA'::text)
--                  Storage Filter: (type = 'small_airport'::text)
--   (6 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA' AND type = 'small_airport'
          ORDER BY coordinates, ident, name DESC LIMIT 1;
RESET yb_enable_cbo;
-- HASH column is not completely specified while ordering by RANGE column
EXPLAIN (COSTS OFF) SELECT gps_code FROM airports WHERE iso_region = 'US-CA'
          ORDER BY type, coordinates LIMIT 1;
