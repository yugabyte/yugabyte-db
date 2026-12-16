-- TODO(#29196): [plan-regression][coverage-loss] 2 statements change with yb_enable_cbo = on.
-- Each one is marked below and runs with yb_enable_cbo = legacy_mode. Remove the SET and RESET
-- around a statement once it is fixed.
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE type = 'closed' AND iso_region = 'US-CA';
SELECT * FROM airports WHERE type = 'closed' AND iso_region = 'US-CA';
--
-- This queries the first 10 rows.
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE type = 'small_airport' AND iso_region = 'US-CA'
  ORDER BY ident LIMIT 10;
SELECT * FROM airports WHERE type = 'small_airport' AND iso_region = 'US-CA'
  ORDER BY ident LIMIT 10;
--
-- This queries the last 10 rows.
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE type = 'small_airport' AND iso_region = 'US-CA'
  ORDER BY ident DESC LIMIT 10;
SELECT * FROM airports WHERE type = 'small_airport' AND iso_region = 'US-CA'
  ORDER BY ident DESC LIMIT 10;
--
-- This queries the first 10 rows with names in a specified range.
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index airports_idx_name is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(airports airports_idx_name) */
-- Output with yb_enable_cbo = on:
--                                                    QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: ident
--            ->  Seq Scan on airports
--                  Storage Filter: ((name > 'H'::text) AND (name < 'R'::text) AND (iso_region = 'US-CA'::text))
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE name > 'H' AND name < 'R' AND iso_region = 'US-CA'
  ORDER BY ident LIMIT 10;
RESET yb_enable_cbo;
SELECT * FROM airports WHERE name > 'H' AND name < 'R' AND iso_region = 'US-CA'
  ORDER BY ident LIMIT 10;
--
-- This queries the last 10 rows with names in a specified range.
-- TODO(#29196): [plan-regression][coverage-loss] Plan changes with yb_enable_cbo = on: Index Scan -> Seq Scan. Index airports_idx_name is no longer used.
-- Suggested hint to keep the legacy plan (not verified): /*+ IndexScan(airports airports_idx_name) */
-- Output with yb_enable_cbo = on:
--                                                    QUERY PLAN
--    Limit
--      ->  Sort
--            Sort Key: ident DESC
--            ->  Seq Scan on airports
--                  Storage Filter: ((name > 'H'::text) AND (name < 'R'::text) AND (iso_region = 'US-CA'::text))
--   (5 rows)
SET yb_enable_cbo = legacy_mode;
EXPLAIN (COSTS OFF) SELECT * FROM airports WHERE name > 'H' AND name < 'R' AND iso_region = 'US-CA'
  ORDER BY ident DESC LIMIT 10;
RESET yb_enable_cbo;
SELECT * FROM airports WHERE name > 'H' AND name < 'R' AND iso_region = 'US-CA'
  ORDER BY ident DESC LIMIT 10;
