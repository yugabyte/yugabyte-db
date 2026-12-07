\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/yb_commands/parameterized_query.sql'
\i :filename
\set P1 ':explain'
\set P2
\set explain 'EXPLAIN (COSTS OFF)'

-- Enable CBO
SET yb_enable_optimizer_statistics = true;
SET yb_enable_base_scans_cost_model = true;
-- With yb_prefer_bnl the NestLoop hint also allows BNL; turn it off so the
-- join hints below select exactly one join method.
SET yb_prefer_bnl = false;

SET yb_enable_derived_equalities = true;
-- Don't want derived SAOPs to mask coverage of derived equalities.
SET yb_enable_derived_saops = false;

-- Point lookups on single relation
CREATE TABLE orders (
    order_id int,
    user_id int,
    created_at timestamptz,
    bucket_id int GENERATED ALWAYS AS (yb_hash_code(user_id::text || order_id::text) % 5) STORED,
    PRIMARY KEY (bucket_id ASC, user_id ASC, order_id ASC)
);

-- Secondary index with expression (not generated column)
CREATE INDEX orders_created_idx ON orders((yb_hash_code(created_at) % 3) ASC, created_at ASC);

INSERT INTO orders SELECT i, 100, '2024-01-01'::timestamptz + ((i-1)::text||' days')::interval
    FROM generate_series(1, 100) i;

ANALYZE orders;

-- Multi-column bucket (bucket depends on user_id AND order_id)
\set query ':P SELECT * FROM orders WHERE user_id = 100 AND order_id = 1;'
\i :run_query

\set hint '/*+ IndexScan(orders orders_created_idx) */'

-- Expression index
SELECT $$
:P :hint SELECT * FROM orders WHERE created_at = '2024-01-02'::timestamptz;
$$ AS query \gset
\i :run_query

-- Stable expression
SELECT $$
:P :hint SELECT * FROM orders WHERE created_at = date_trunc('day', '2024-01-02 15:30:12.789'::timestamptz);
$$ AS query \gset
\i :run_query

-- Parameterized query
PREPARE order_query AS SELECT * FROM orders WHERE user_id = $1 AND order_id = $2;
\set query ':P EXECUTE order_query(100, 2);'
\i :run_query

-- An equality the query already has on the bucket key is not derived again
SELECT $$
:P SELECT * FROM orders WHERE bucket_id = yb_hash_code('1001'::text) % 5 AND user_id = 100 AND order_id = 1;
$$ AS query \gset
\i :run_query

SELECT $$
:P :hint SELECT * FROM orders WHERE yb_hash_code(created_at) % 3 = yb_hash_code('2024-01-02'::timestamptz) % 3 AND created_at = '2024-01-02'::timestamptz;
$$ AS query \gset
\i :run_query

-- An equality condition on yb_hash_code(bucket_id) is pushed down as
-- YB_SK_SEARCHHASHCODE.  It is kept with the index clauses on bucket_id, but
-- it is not an equality on the column.  An equality on bucket_id is still
-- derived in this case.
CREATE TABLE orders_hash (
    order_id int,
    user_id int,
    bucket_id int GENERATED ALWAYS AS (yb_hash_code(user_id) % 5) STORED,
    PRIMARY KEY (bucket_id HASH, user_id ASC, order_id ASC)
);
INSERT INTO orders_hash SELECT i, 100 + i % 10 FROM generate_series(1, 20) i;
ANALYZE orders_hash;

\set query ':P SELECT * FROM orders_hash WHERE yb_hash_code(bucket_id) = yb_hash_code(2) AND user_id = 105 ORDER BY order_id;'
\i :run_query

DROP TABLE orders, orders_hash;

-- Tests for joins
CREATE TABLE users (
    id int,
    email text
);

INSERT INTO users VALUES (50, 'user50@test.com'), (60, 'user60@test.com'), (70, 'user70@test.com'), (80, 'user80@test.com');

-- Table 1: No bucket (baseline)
CREATE TABLE orders_no_bucket (
    order_id int,
    user_id int
);
CREATE INDEX orders_no_bucket_user_id_idx ON orders_no_bucket(user_id ASC);

-- Table 2: With generated column in PRIMARY KEY
CREATE TABLE orders_gen (
    order_id int,
    user_id int,
    bucket_id int GENERATED ALWAYS AS (yb_hash_code(user_id) % 5) STORED,
    PRIMARY KEY (bucket_id ASC, user_id ASC, order_id ASC)
);

-- Table 3: With expression index
CREATE TABLE orders_expr (
    order_id int,
    user_id int
);
CREATE INDEX orders_expr_idx ON orders_expr((yb_hash_code(user_id) % 3) ASC, user_id ASC);

\set R1 'orders_no_bucket'
\set R2 'orders_gen'
\set R3 'orders_expr'
\set query 'INSERT INTO :R VALUES (1, 50), (2, 50), (3, 60), (4, 70);'
\i :run_query

ANALYZE users, orders_no_bucket, orders_gen, orders_expr;

\set Q1 '/*+ NestLoop(u o) IndexScan(o) */'
\set Q2 '/*+ YbBatchedNL(u o) IndexScan(o) */'
\set query ':explain :Q SELECT * FROM users u JOIN :R o ON o.user_id = u.id;'

\i :run_query
\unset R3

\set hint '/*+ NestLoop(u o) IndexScan(o) */'
\set R1 'u.id = 50'
\set R2 'u.id IN (50, 60, 70)'

-- With WHERE clause filter
\set query ':explain :hint SELECT * FROM users u JOIN orders_gen o ON o.user_id = u.id WHERE :R;'
\i :run_query

-- Condition in ON clause
\set query ':explain :hint SELECT * FROM users u JOIN orders_gen o ON o.user_id = u.id AND :R;'
\i :run_query

-- A join equality on the bucket key.  The equality that the join clause on
-- user_id would derive is not added to the batch.
:explain /*+ YbBatchedNL(u o) IndexScan(o) */ SELECT * FROM users u JOIN orders_gen o ON o.user_id = u.id AND o.bucket_id = yb_hash_code(u.id) % 5;

-- The join equality does not suppress the equality derived from a constant
:explain /*+ YbBatchedNL(u o) IndexScan(o) */ SELECT * FROM users u JOIN orders_gen o ON o.bucket_id = yb_hash_code(u.id) % 5 WHERE o.user_id = 50;

-- Equality conditions in outer joins

-- Left join with WHERE on non-nullable side
\set query ':P :hint SELECT * FROM users u LEFT JOIN orders_gen o ON o.user_id = u.id WHERE u.id = 80 ORDER BY u.id, o.order_id;'
\i :run_query

-- Left join with WHERE on nullable side
\set query ':P :hint SELECT * FROM users u LEFT JOIN orders_gen o ON o.user_id = u.id WHERE o.user_id = 50 ORDER BY u.id, o.order_id;'
\i :run_query

-- Left join with WHERE in ON clause
\set query ':P :hint SELECT * FROM users u LEFT JOIN orders_gen o ON o.user_id = u.id AND o.user_id = 50 ORDER BY u.id, o.order_id;'
\i :run_query

-- Left join with expression index
\set query ':P :hint SELECT * FROM users u LEFT JOIN orders_expr o ON o.user_id = u.id WHERE u.id = 50 ORDER BY u.id, o.order_id;'
\i :run_query

-- Full join with WHERE on either side
\set query ':P :hint SELECT * FROM users u FULL JOIN orders_gen o ON o.user_id = u.id WHERE u.id = 50 ORDER BY u.id, o.order_id;'
\i :run_query

\set query ':P :hint SELECT * FROM users u FULL JOIN orders_gen o ON o.user_id = u.id WHERE o.user_id = 60 ORDER BY u.id, o.order_id;'
\i :run_query

-- Full join with WHERE on both sides
\set query ':P :hint SELECT * FROM users u FULL JOIN orders_gen o ON o.user_id = u.id WHERE u.id = 50 AND o.user_id = 50 ORDER BY u.id, o.order_id;'
\i :run_query

-- Full join with expression index
\set query ':P :hint SELECT * FROM users u FULL JOIN orders_expr o ON o.user_id = u.id WHERE u.id = 50 ORDER BY u.id, o.order_id;'
\i :run_query

-- OR clauses (bitmap scan paths)
-- A bitmap scan builds a separate index path for each arm of an OR.  So the
-- derived equality must be inferred independently inside each arm; then an arm
-- that constrains user_id can still drive an index whose leading column is the
-- generated/expression bucket computed from user_id.
-- An OR whose arms are all "column = constant" on the same index column is
-- merged into one "column = ANY (...)" condition before any per-arm index path
-- is built, so those arms never reach the per-arm derivation.  The ORs below
-- therefore have at most one bare equality arm; each other arm also constrains
-- a second column.
-- TODO(#31354 or #31355): Recheck Cond should be removed.
SET yb_enable_bitmapscan = true;
SET enable_bitmapscan = true;

-- Use a custom Rnext that builds BitmapScan(:R) hint per table.
\set Rnext :abs_srcdir '/yb_commands/bitmap_hint_from_R.sql'
\set R1 'orders_no_bucket'
\set R2 'orders_gen'
\set R3 'orders_expr'

-- Three-way OR
\set query ':P :hint SELECT * FROM :R WHERE user_id = 50 OR (user_id = 60 AND order_id = 3) OR (user_id = 70 AND order_id = 4) ORDER BY user_id, order_id;'
\i :run_query

-- OR with AND
\set Rnext :abs_srcdir '/yb_commands/bitmap_hint_from_R.sql'
\set query ':P :hint SELECT * FROM :R WHERE (user_id = 50 AND order_id = 1) OR (order_id = 3 AND user_id = 60) ORDER BY user_id, order_id;'
\i :run_query
\unset R3

-- Join with an OR on a column that is also the join key.  The derivation must
-- still apply within each arm so the bitmap scan on orders_gen uses the bucket.
\set hint '/*+ NestLoop(u o) BitmapScan(o) */'
SELECT $$
:P :hint SELECT * FROM users u JOIN orders_gen o ON o.user_id = u.id WHERE o.user_id = 50 OR (o.user_id = 60 AND o.order_id = 3) ORDER BY u.id, o.order_id;
$$ AS query \gset
\i :run_query

-- A NULL constant does not pin the column to a value, so no bucket is derived
-- from a "user_id = NULL" arm (the arm is also a constant the planner drops).
\set hint '/*+ BitmapScan(orders_gen) */'
\set query ':P :hint SELECT * FROM orders_gen WHERE user_id = 50 OR user_id = NULL ORDER BY user_id, order_id;'
\i :run_query

-- An OR arm that already has an equality on the bucket key does not get a
-- derived one.  The other arm still does.
\set query ':P :hint SELECT * FROM orders_gen WHERE (bucket_id = yb_hash_code(50) % 5 AND user_id = 50) OR user_id = 60 ORDER BY user_id, order_id;'
\i :run_query

-- TODO(#31672): within an OR arm an equality is only followed one step.
-- bucket_id is computed from z, so deriving it needs a constant value for z.
-- In arm 1, (x = 5 AND z = y), the only path to a constant is the chain z = y,
-- then y = x (a condition outside the OR), then x = 5 -- and that chain is not
-- followed, so arm 1 does not derive and falls back to a filter.  Arm 2 gives
-- z = 6 directly, so it derives.
CREATE TABLE transitive (
    id int,
    x int,
    y int,
    z int,
    bucket_id int GENERATED ALWAYS AS (yb_hash_code(z) % 5) STORED,
    PRIMARY KEY (bucket_id ASC, x ASC)
);
INSERT INTO transitive(id, x, y, z) VALUES (1, 5, 5, 5), (2, 6, 6, 2);
\set hint '/*+ BitmapScan(transitive transitive_pkey) */'
\set query ':P :hint SELECT * FROM transitive WHERE y = x AND ((x = 5 AND z = y) OR (x = 6 AND z = 6)) ORDER BY id;'
\i :run_query
DROP TABLE transitive;

-- Guards on when an OR-arm equality may be derived.
--
-- Deriving a bucket_id from an arm means substituting the constant from a
-- "column = constant" condition into the bucket expression.  That is only
-- valid when the condition truly pins the column to that one value: the
-- constant must be type-compatible with the column, and the operator must be a
-- real (btree) equality, not merely one the planner treats like equality for
-- selectivity.  The next three cases check both requirements.
--
-- Each case runs against both forms the derivation handles: the bucket as a
-- generated column in the primary key (_gen) and as an equivalent expression
-- index (_expr).  :R iterates the two tables; BitmapScan(:R) hints whichever
-- index applies.

-- Type guard.  The bucket hashes c, an int.  "c = 5::bigint" uses the
-- cross-type int4/int8 "=", and yb_hash_code hashes 5::int4 and 5::int8
-- differently, so the bigint constant is converted to int before it is
-- substituted and the arm derives the bucket of 5.  Both rows (5 and 6) are
-- returned.
CREATE TABLE guard_type_gen (
    c int,
    bucket_id int GENERATED ALWAYS AS (yb_hash_code(c) % 5) STORED,
    PRIMARY KEY (bucket_id ASC, c ASC)
);
CREATE TABLE guard_type_expr (c int);
CREATE INDEX NONCONCURRENTLY ON guard_type_expr ((yb_hash_code(c) % 5) ASC, c ASC);
\set R1 'guard_type_gen'
\set R2 'guard_type_expr'
\set query 'INSERT INTO :R(c) VALUES (5), (6), (7);'
\i :run_query
\set Rnext :abs_srcdir '/yb_commands/bitmap_hint_from_R.sql'
\set query ':P :hint SELECT c FROM :R WHERE c = 6 OR c = 5::bigint ORDER BY c;'
\i :run_query
DROP TABLE guard_type_gen, guard_type_expr;

-- An integer of another width is converted to the column's type before it is
-- substituted.  Widening always fits.  A narrowing constant that does not fit
-- equals no row and derives nothing.  A narrowing parameter or join value that
-- does not fit is guarded to NULL, and the original equality matches no row.
CREATE TABLE int_b8 (c bigint);
CREATE INDEX NONCONCURRENTLY int_b8_idx ON int_b8 ((yb_hash_code(c) % 5) ASC, c ASC);
CREATE TABLE int_i4 (c int);
CREATE INDEX NONCONCURRENTLY int_i4_idx ON int_i4 ((yb_hash_code(c) % 5) ASC, c ASC);
INSERT INTO int_b8 VALUES (5), (6), (7);
INSERT INTO int_i4 VALUES (5), (6), (7);
ANALYZE int_b8, int_i4;
-- Widening: an int constant, and an int parameter in a generic plan
\set query ':P /*+ IndexScan(int_b8 int_b8_idx) */ SELECT c FROM int_b8 WHERE c = 5;'
\i :run_query
SET plan_cache_mode = force_generic_plan;
PREPARE int_widen(int) AS
    /*+ IndexScan(int_b8 int_b8_idx) */ SELECT c FROM int_b8 WHERE c = $1;
\set query ':P EXECUTE int_widen(5);'
\i :run_query
-- Narrowing constant: one that fits, one that does not
\set query ':P /*+ IndexScan(int_i4 int_i4_idx) */ SELECT c FROM int_i4 WHERE c = 5::bigint;'
\i :run_query
\set query ':P /*+ IndexScan(int_i4 int_i4_idx) */ SELECT c FROM int_i4 WHERE c = 4294967301::bigint;'
\i :run_query
-- Narrowing parameter in a generic plan: a value that fits, one that does not
PREPARE int_narrow(bigint) AS
    /*+ IndexScan(int_i4 int_i4_idx) */ SELECT c FROM int_i4 WHERE c = $1;
\set query ':P EXECUTE int_narrow(5);'
\i :run_query
\set query ':P EXECUTE int_narrow(4294967301);'
\i :run_query
DEALLOCATE int_widen;
DEALLOCATE int_narrow;
RESET plan_cache_mode;
-- Joins: an int column to the bigint bucket key, a bigint column to the int one
CREATE TABLE int_ref (id int PRIMARY KEY, r4 int, r8 bigint);
INSERT INTO int_ref VALUES (1, 5, 5), (2, 7, 4294967301);
ANALYZE int_ref;
\set hint '/*+ Leading((int_ref int_b8)) NestLoop(int_ref int_b8) IndexScan(int_b8 int_b8_idx) */'
\set query ':P :hint SELECT int_ref.id, int_b8.c FROM int_ref JOIN int_b8 ON int_b8.c = int_ref.r4 ORDER BY int_ref.id;'
\i :run_query
\set hint '/*+ Leading((int_ref int_i4)) NestLoop(int_ref int_i4) IndexScan(int_i4 int_i4_idx) */'
\set query ':P :hint SELECT int_ref.id, int_i4.c FROM int_ref JOIN int_i4 ON int_i4.c = int_ref.r8 ORDER BY int_ref.id;'
\i :run_query
DROP TABLE int_b8, int_i4, int_ref;

-- Positive control.  Here c is varchar and one arm compares it to a text
-- constant.  text is binary-coercible to varchar (same representation), so
-- substituting the constant is safe and the derivation SHOULD still happen --
-- confirming the type requirement above does not over-reject compatible types.
CREATE TABLE guard_coerce_gen (
    id int,
    c varchar,
    bucket_id int GENERATED ALWAYS AS (yb_hash_code(c) % 5) STORED,
    PRIMARY KEY (bucket_id ASC, c ASC)
);
CREATE TABLE guard_coerce_expr (id int, c varchar);
CREATE INDEX NONCONCURRENTLY ON guard_coerce_expr ((yb_hash_code(c) % 5) ASC, c ASC);
\set R1 'guard_coerce_gen'
\set R2 'guard_coerce_expr'
SELECT $$
INSERT INTO :R(id, c) VALUES (1, 'a'), (2, 'b'), (3, 'c');
$$ AS query \gset
\i :run_query
\set Rnext :abs_srcdir '/yb_commands/bitmap_hint_from_R.sql'
SELECT $$
:P :hint SELECT c FROM :R WHERE c = 'a'::text OR (c = 'b' AND id = 2) ORDER BY c;
$$ AS query \gset
\i :run_query
DROP TABLE guard_coerce_gen, guard_coerce_expr;

-- Operator guard.  The operator must be a real equality, not just one the
-- planner treats like equality for selectivity (an eqsel operator).  box's "="
-- is exactly that trap: it compares AREA (and box has no btree equality
-- opclass), so two different boxes of equal area count as equal.  Thus
-- "y = '((0,0),(2,2))'" (area 4) matches every area-4 box, not one specific
-- box.  The bucket hashes y, so deriving a single bucket from that constant
-- would wrongly drop the other equal-area rows.  The planner must skip the
-- derivation: the bucket stays out of the Index Cond and both equal-area rows
-- come back (matched by the recheck, not the index).
--
-- Test construction notes:
-- - each arm also constrains x (a plain indexed column) so the arm is a
--   candidate for an index path at all; otherwise the derivation step is never
--   reached;
-- - the arms use distinct box constants, because a condition common to every
--   arm is factored out of the OR before per-arm derivation runs (the same
--   one-step limitation as the transitive case above, #31672), so a shared
--   "y = <box>" would not be exercised here.
CREATE TABLE guard_op_gen (
    id int,
    x int,
    y box,
    bucket_id int GENERATED ALWAYS AS (yb_hash_code(y::text) % 5) STORED,
    PRIMARY KEY (bucket_id ASC, x ASC, id ASC)
);
CREATE TABLE guard_op_expr (id int, x int, y box);
CREATE INDEX NONCONCURRENTLY ON guard_op_expr ((yb_hash_code(y::text) % 5) ASC, x ASC, id ASC);
\set R1 'guard_op_gen'
\set R2 'guard_op_expr'
SELECT $$
INSERT INTO :R(id, x, y) VALUES (1, 1, '((0,0),(4,1))'), (2, 2, '((0,0),(1,4))');
$$ AS query \gset
\i :run_query
\set Rnext :abs_srcdir '/yb_commands/bitmap_hint_from_R.sql'
SELECT $$
:P :hint SELECT id, x FROM :R WHERE (x = 1 AND y = '((0,0),(2,2))'::box) OR (x = 2 AND y = '((1,1),(3,3))'::box) ORDER BY id;
$$ AS query \gset
\i :run_query
DROP TABLE guard_op_gen, guard_op_expr;

-- Multi-way joins
CREATE TABLE t1 (x int);
CREATE TABLE t2 (x int, bucket_id int GENERATED ALWAYS AS (yb_hash_code(x) % 5) STORED,
                 PRIMARY KEY (bucket_id, x));
CREATE TABLE t3 (x int);

\set R1 't1'
\set R2 't2'
\set R3 't3'
\set query 'INSERT INTO :R SELECT generate_series(1, 1000);'
\i :run_query

ANALYZE t1, t2, t3;
SET enable_hashjoin = false;
SET enable_mergejoin = false;

:explain SELECT * FROM t1 JOIN t2 ON t2.x = t1.x JOIN t3 ON t3.x = t1.x;
:explain SELECT * FROM t3 JOIN t2 ON t2.x = t3.x JOIN t1 ON t1.x = t3.x;

-- Cleanup
DROP TABLE users;
DROP TABLE orders_no_bucket;
DROP TABLE orders_gen;
DROP TABLE orders_expr;
DROP TABLE t1, t2, t3;

-- Ensure yb_derive_equal_cond does not crash when an index relcache entry
-- is invalidated mid-planning (after get_relation_info but before path
-- generation reads it).  (see GH#31313)
SET yb_test_invalidate_relcache_in_planner = true;
CREATE TABLE t_invalidate (a int, b int);
CREATE INDEX ON t_invalidate ((a + b));
INSERT INTO t_invalidate VALUES (1, 4), (2, 3);
SELECT * FROM t_invalidate WHERE a + b = 5 ORDER BY a;
RESET yb_test_invalidate_relcache_in_planner;
DROP TABLE t_invalidate;

-- Constant index expressions must not produce trivial derived equalities
-- like "Index Cond: ((1) = 1)" (GH#31195).
CREATE TABLE t_const_expr (a int);
CREATE INDEX NONCONCURRENTLY t_const_expr_idx ON t_const_expr ((1)) INCLUDE (a);
INSERT INTO t_const_expr VALUES (10), (20);
ANALYZE t_const_expr;
\set hint '/*+ IndexScan(t_const_expr t_const_expr_idx) */'
\set query ':P :hint SELECT * FROM t_const_expr ORDER BY a;'
\i :run_query

-- Mixed index where only some expression columns are constant: derived
-- equalities should still fire for the non-constant expression column.
CREATE TABLE t_mixed_expr (a int, b int);
CREATE INDEX NONCONCURRENTLY t_mixed_expr_idx
    ON t_mixed_expr ((b + 1), (1)) INCLUDE (a);
INSERT INTO t_mixed_expr VALUES (1, 9), (2, 4);
ANALYZE t_mixed_expr;
\set hint '/*+ IndexScan(t_mixed_expr t_mixed_expr_idx) */'
\set query ':P :hint SELECT * FROM t_mixed_expr WHERE b = 4 ORDER BY a;'
\i :run_query

-- An equality the query already has on the first expression column does not
-- stop the derivation for the second one.
CREATE INDEX NONCONCURRENTLY t_mixed_expr_idx2
    ON t_mixed_expr ((b + 1), (b * 2)) INCLUDE (a);
\set hint '/*+ IndexScan(t_mixed_expr t_mixed_expr_idx2) */'
\set query ':P :hint SELECT * FROM t_mixed_expr WHERE b + 1 = 5 AND b = 4 ORDER BY a;'
\i :run_query

DROP TABLE t_const_expr;
DROP TABLE t_mixed_expr;

-- Derived equalities must not push a clause whose substituted RHS
-- evaluates (or could evaluate) to NULL.  (see GH#31971)
CREATE TABLE demo_a (id int PRIMARY KEY, x int);
INSERT INTO demo_a SELECT g, g % 7 FROM generate_series(1, 70) g;
CREATE INDEX demo_a_nullif_idx ON demo_a (nullif(x, 0));
ANALYZE demo_a;
CREATE TABLE demo_b (id int PRIMARY KEY, x int);
INSERT INTO demo_b SELECT g, g % 7 FROM generate_series(1, 70) g;
CREATE INDEX demo_b_nullif_idx ON demo_b (nullif(x, 0));
ANALYZE demo_b;

\set hint '/*+ IndexScan(demo_a demo_a_nullif_idx) */'

-- Single-rel, NULL-yielding const (no derived clause emitted)
\set query ':P :hint SELECT count(*) FROM demo_a WHERE x = 0;'
\i :run_query

-- Single-rel, non-NULL const (derived clause emitted)
\set query ':P :hint SELECT count(*) FROM demo_a WHERE x = 3;'
\i :run_query

\set hint '/*+ NestLoop(a b) IndexScan(b demo_b_nullif_idx) */'

-- Join with no constant predicate (no derived clause emitted)
\set query ':P :hint SELECT count(*) FROM demo_a a JOIN demo_b b ON a.x = b.x;'
\i :run_query

-- Join + WHERE on a join column = const (derived clause emitted)
\set query ':P :hint SELECT count(*) FROM demo_a a JOIN demo_b b ON a.x = b.x WHERE a.x = 5;'
\i :run_query

DROP TABLE demo_a, demo_b;

-- Fold-error guard: an index expression that would error during constant
-- folding (e.g. division by zero in (100 / 0)) must not propagate the
-- error out of planning.  The PG_TRY in yb_safely_fold_substituted
-- swallows the error and treats it as "can't derive, skip."
CREATE TABLE demo_err (id int PRIMARY KEY, x int);
INSERT INTO demo_err VALUES (1, 5), (2, 10);
CREATE INDEX demo_err_div_idx ON demo_err ((100 / x));
ANALYZE demo_err;
-- WHERE x = 0 has no matching rows; without the PG_TRY the planner errors
-- on (100 / 0) while folding the substituted side.
SELECT count(*) FROM demo_err WHERE x = 0;
DROP TABLE demo_err;

-- OR-arm variant: the bitmap-OR path's clause-based derivation must apply
-- the same NULL guard.  An arm like arr = '{}' would otherwise derive
-- array_length(arr, 1) = array_length('{}', 1), which folds to NULL and
-- silently drops the empty-array rows from that arm of the bitmap.
SET yb_enable_bitmapscan = true;
SET enable_bitmapscan = true;
CREATE TABLE demo_or (
    id int PRIMARY KEY,
    arr varchar[],
    bucket int GENERATED ALWAYS AS (array_length(arr, 1)) STORED
);
INSERT INTO demo_or (id, arr)
    SELECT g,
           CASE g % 3 WHEN 0 THEN '{}'::varchar[]
                      WHEN 1 THEN ARRAY['a']
                      ELSE ARRAY['a','b']
           END
    FROM generate_series(1, 30) g;
CREATE INDEX demo_or_bucket_idx ON demo_or (bucket);
ANALYZE demo_or;
-- id = 1 matches one row (arr = ARRAY['a']); arr = '{}' matches 10 rows; no
-- overlap.  Without the OR-arm guard the second arm derives bucket = NULL,
-- returns zero rows, and the count drops to 1.
\set hint '/*+ BitmapScan(demo_or) */'
\set query ':P :hint SELECT count(*) FROM demo_or WHERE id = 1 OR arr = ''{}'';'
\i :run_query
DROP TABLE demo_or;
RESET yb_enable_bitmapscan;
RESET enable_bitmapscan;

-- Substitution requires the const to be the same datum as the column, not
-- merely equal to it.  Differing width, display scale or blank padding each
-- derive an index condition the stored row fails.  (see GH#33908)
CREATE TABLE t_xtype (id int PRIMARY KEY, v real, n numeric, c char(3));
CREATE INDEX t_xtype_v ON t_xtype ((v::double precision));
CREATE INDEX t_xtype_n ON t_xtype ((n::text));
CREATE INDEX t_xtype_c ON t_xtype ((octet_length(c)));
INSERT INTO t_xtype VALUES (1, 81, 1.0, 'a');
ANALYZE t_xtype;
SET enable_seqscan = off;

-- real column vs double precision const
\set query ':P SELECT v FROM t_xtype WHERE v = 81.0;'
\i :run_query

-- numeric 1.0 vs 1.00
\set query ':P SELECT n FROM t_xtype WHERE n = 1.00;'
\i :run_query

-- char(3) vs char(1)
\set query ':P SELECT c FROM t_xtype WHERE c = ''a''::char(1);'
\i :run_query

-- bpchar without a length: same type and typmod, but different padding
CREATE TABLE t_bpchar (id int PRIMARY KEY, b bpchar);
CREATE INDEX t_bpchar_b ON t_bpchar ((octet_length(b)));
INSERT INTO t_bpchar VALUES (1, 'a  ');
ANALYZE t_bpchar;
\set query ':P SELECT id FROM t_bpchar WHERE b = ''a'';'
\i :run_query

-- Positive control: varchar(n) stores what it compares, so a const with a
-- different typmod still derives.
CREATE TABLE t_varchar (s varchar(3));
CREATE INDEX t_varchar_idx ON t_varchar ((yb_hash_code(s) % 5) ASC, s ASC);
INSERT INTO t_varchar VALUES ('a'), ('b'), ('c');
ANALYZE t_varchar;
SET yb_enable_bitmapscan = true;
SET enable_bitmapscan = true;
\set hint '/*+ BitmapScan(t_varchar) */'
\set query ':P :hint SELECT s FROM t_varchar WHERE s = ''a'' OR s = ''b'' ORDER BY s;'
\i :run_query
RESET yb_enable_bitmapscan;
RESET enable_bitmapscan;

-- A coarser user-defined equality on int4 (absolute value) binds x =# 5 to a
-- stored -5.  int4's default equalimage holds, but the binding equality is
-- not the default one, so neither the EC nor the OR-arm path may derive.
CREATE SCHEMA yb_abs;
SET search_path = yb_abs, public;
CREATE FUNCTION abs_lt(int4, int4) RETURNS bool LANGUAGE plpgsql IMMUTABLE
    AS 'BEGIN RETURN abs($1) < abs($2); END';
CREATE FUNCTION abs_le(int4, int4) RETURNS bool LANGUAGE plpgsql IMMUTABLE
    AS 'BEGIN RETURN abs($1) <= abs($2); END';
CREATE FUNCTION abs_eq(int4, int4) RETURNS bool LANGUAGE plpgsql IMMUTABLE
    AS 'BEGIN RETURN abs($1) = abs($2); END';
CREATE FUNCTION abs_ge(int4, int4) RETURNS bool LANGUAGE plpgsql IMMUTABLE
    AS 'BEGIN RETURN abs($1) >= abs($2); END';
CREATE FUNCTION abs_gt(int4, int4) RETURNS bool LANGUAGE plpgsql IMMUTABLE
    AS 'BEGIN RETURN abs($1) > abs($2); END';
CREATE FUNCTION abs_cmp(int4, int4) RETURNS int4 LANGUAGE plpgsql IMMUTABLE
    AS 'BEGIN RETURN btint4cmp(abs($1), abs($2)); END';
CREATE OPERATOR <# (LEFTARG = int4, RIGHTARG = int4, FUNCTION = abs_lt);
CREATE OPERATOR <=# (LEFTARG = int4, RIGHTARG = int4, FUNCTION = abs_le);
CREATE OPERATOR =# (LEFTARG = int4, RIGHTARG = int4, FUNCTION = abs_eq,
    COMMUTATOR = =#, RESTRICT = eqsel, JOIN = eqjoinsel, MERGES);
CREATE OPERATOR >=# (LEFTARG = int4, RIGHTARG = int4, FUNCTION = abs_ge);
CREATE OPERATOR ># (LEFTARG = int4, RIGHTARG = int4, FUNCTION = abs_gt);
CREATE OPERATOR CLASS abs_int4_ops FOR TYPE int4 USING btree AS
    OPERATOR 1 <#, OPERATOR 2 <=#, OPERATOR 3 =#, OPERATOR 4 >=#,
    OPERATOR 5 >#, FUNCTION 1 abs_cmp(int4, int4);
-- EC path
CREATE TABLE t_abs (id int PRIMARY KEY, x int);
CREATE INDEX t_abs_idx ON t_abs ((x * 10));
INSERT INTO t_abs VALUES (1, -5), (2, 7);
ANALYZE t_abs;
\set query ':P SELECT id FROM t_abs WHERE x =# 5;'
\i :run_query
-- OR-arm path; the built-in = derives in the same query shape
CREATE TABLE t_abs_or (k int PRIMARY KEY, id int, x int);
CREATE INDEX t_abs_or_idx ON t_abs_or ((yb_hash_code(x) % 5) ASC, id ASC);
INSERT INTO t_abs_or VALUES (1, 1, -5), (2, 2, 7);
ANALYZE t_abs_or;
SET yb_enable_bitmapscan = true;
SET enable_bitmapscan = true;
\set hint '/*+ BitmapScan(t_abs_or t_abs_or_idx) */'
\set query ':P :hint SELECT id FROM t_abs_or WHERE (x = -5 AND id = 1) OR (x = 7 AND id = 2) ORDER BY id;'
\i :run_query
\set query ':P :hint SELECT id FROM t_abs_or WHERE (x =# 5 AND id = 1) OR (x =# -7 AND id = 2) ORDER BY id;'
\i :run_query
RESET yb_enable_bitmapscan;
RESET enable_bitmapscan;
RESET search_path;
SET client_min_messages = warning;
DROP SCHEMA yb_abs CASCADE;
RESET client_min_messages;

RESET enable_seqscan;
DROP TABLE t_xtype, t_bpchar, t_varchar;
