-- TODO(#29196): [plan-regression][coverage-loss] 4 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
--
-- Table definition
--
CREATE TABLE airports(ident TEXT,
                      type TEXT,
                      name TEXT,
                      elevation_ft INT,
                      continent TEXT,
                      iso_country CHAR(2),
                      iso_region CHAR(7),
                      municipality TEXT,
                      gps_code TEXT,
                      iata_code TEXT,
                      local_code TEXT,
                      coordinates TEXT,
                      PRIMARY KEY (ident));

-- Index for SELECTing ybctid of the same airport country using HASH key.
CREATE INDEX airport_type_hash_idx ON airports(type HASH, iso_country ASC, ident ASC);

-- Index for SELECTing ybctid of the same airport type using RANGE key.
CREATE INDEX airport_type_range_idx ON airports(name ASC, type ASC, ident ASC);

-- Index for checking correctness when using secondary index.
CREATE INDEX airport_type_region_idx ON airports((type, iso_region) HASH, ident ASC);

--
-- SELECT using a hash index, "airport_type_hash_idx", to collect ybctids.
--

-- The following select use batches of ybctid that are selected from "airport_type_hash_idx"
-- TODO(#29196): [plan-regression][coverage-loss] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index airport_type_hash_idx is no longer used (now airport_type_region_idx).
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(airports airport_type_hash_idx) */
-- Output with yb_enable_cbo = on:
--                         QUERY PLAN
--    Index Scan using airport_type_region_idx on airports
--      Index Cond: (type = 'large_airport'::text)
--      Storage Filter: (iso_country > '0'::bpchar)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE type = 'large_airport' AND iso_country > '0';
RESET yb_enable_cbo;

-- The following select executes equivalent plan due to optimizer eliminating redundant self join.
-- TODO(#29196): [plan-regression][coverage-loss] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index airport_type_hash_idx is no longer used (now airport_type_region_idx).
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(airports_1 airport_type_hash_idx) */
-- Output with yb_enable_cbo = on:
--                              QUERY PLAN
--    Index Scan using airport_type_region_idx on airports airports_1
--      Index Cond: (type = 'large_airport'::text)
--      Storage Filter: (iso_country > '0'::bpchar)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE ident IN
  (SELECT ident FROM airports WHERE type = 'large_airport' AND iso_country > '0');
RESET yb_enable_cbo;

--
-- SELECT using a range index, "airport_type_range_idx", to collet ybctids.
--

-- The following select use batches of ybctid that are selected from "airport_type_range_idx"
-- TODO(#29196): [plan-regression][coverage-loss] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index airport_type_range_idx is no longer used (now airport_type_region_idx).
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(airports airport_type_range_idx) */
-- Output with yb_enable_cbo = on:
--                         QUERY PLAN
--    Index Scan using airport_type_region_idx on airports
--      Index Cond: (type = 'large_airport'::text)
--      Storage Filter: (name > '0'::text)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT elevation_ft FROM airports WHERE type = 'large_airport' AND name > '0';
RESET yb_enable_cbo;

-- The following select executes equivalent plan due to optimizer eliminating redundant self join.
-- TODO(#29196): [plan-regression][coverage-loss] Plan output changes with yb_enable_cbo = on. The node types are the same. Join order, conditions or counters differ. Index airport_type_range_idx is no longer used (now airport_type_region_idx).
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(airports_1 airport_type_range_idx) */
-- Output with yb_enable_cbo = on:
--                              QUERY PLAN
--    Index Scan using airport_type_region_idx on airports airports_1
--      Index Cond: (type = 'large_airport'::text)
--      Storage Filter: (name > '0'::text)
--   (3 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT elevation_ft FROM airports WHERE ident IN
  (SELECT ident FROM airports WHERE type = 'large_airport' AND name > '0');
RESET yb_enable_cbo;
