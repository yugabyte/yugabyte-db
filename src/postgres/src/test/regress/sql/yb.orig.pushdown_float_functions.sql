--
-- Floating point functions must return the same value whether PostgreSQL or
-- DocDB evaluates them.
--
-- #33911: a release yb-tserver is statically linked, and took cbrt() from a
-- library linked into it instead of from libm. The last bit differed from
-- PostgreSQL's cbrt() for over 40% of the values below. Dynamically linked
-- builds use libm in both processes, so only a statically linked (LTO) build
-- tests this.
--
-- The tests compare results instead of printing them, because the last digits
-- depend on the platform's libm.
--

-- The stored results are computed by PostgreSQL.
SET yb_enable_expression_pushdown = off;
CREATE TABLE float_fn (k int PRIMARY KEY, x float8, cbrt_x float8, sqrt_x float8,
                       ln_x float8, exp_x float8, power_x float8, updated float8);
INSERT INTO float_fn
  SELECT g, g, cbrt(g::float8), sqrt(g::float8), ln(g::float8),
         exp(g::float8 / 100), power(g::float8, 0.3::float8), 0
  FROM generate_series(1, 2000) g;

--
-- Filters: no row differs from its own stored result.
--
SELECT count(*) FROM float_fn WHERE cbrt(x) <> cbrt_x;
SET yb_enable_expression_pushdown = on;
EXPLAIN (COSTS OFF) SELECT count(*) FROM float_fn WHERE cbrt(x) <> cbrt_x;
SELECT count(*) FROM float_fn WHERE cbrt(x) <> cbrt_x;
SELECT count(*) FROM float_fn WHERE cbrt(-x) <> -cbrt_x;
EXPLAIN (COSTS OFF) SELECT count(*) FROM float_fn WHERE (||/ x) <> cbrt_x;
SELECT count(*) FROM float_fn WHERE (||/ x) <> cbrt_x;
EXPLAIN (COSTS OFF) SELECT count(*) FROM float_fn
  WHERE sqrt(x) <> sqrt_x OR ln(x) <> ln_x OR exp(x / 100) <> exp_x
        OR power(x, 0.3::float8) <> power_x;
SELECT count(*) FROM float_fn
  WHERE sqrt(x) <> sqrt_x OR ln(x) <> ln_x OR exp(x / 100) <> exp_x
        OR power(x, 0.3::float8) <> power_x;

--
-- Single-row UPDATE: DocDB computes the new value, and must store the one that
-- PostgreSQL computes.
--
EXPLAIN (COSTS OFF) UPDATE float_fn SET updated = cbrt(x) WHERE k = 1;
DO $$
BEGIN
  FOR i IN 1..100 LOOP
    UPDATE float_fn SET updated = cbrt(x) WHERE k = i;
  END LOOP;
END $$;
SELECT count(*) AS updated_rows, count(*) FILTER (WHERE updated <> cbrt_x) AS mismatches
  FROM float_fn WHERE k <= 100;

RESET yb_enable_expression_pushdown;
DROP TABLE float_fn;
