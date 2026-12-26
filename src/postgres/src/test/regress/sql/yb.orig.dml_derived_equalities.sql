\getenv abs_srcdir PG_ABS_SRCDIR
\set filename :abs_srcdir '/data/explainrun.sql'
\i :filename
\set explain 'EXPLAIN (COSTS OFF)'

-- Enable CBO
SET yb_enable_optimizer_statistics = true;
SET yb_enable_base_scans_cost_model = true;

SET yb_enable_derived_equalities = true;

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
EXPLAIN (COSTS OFF) SELECT * FROM orders WHERE user_id = 100 AND order_id = 1;
SELECT * FROM orders WHERE user_id = 100 AND order_id = 1;

-- Expression index
EXPLAIN (COSTS OFF) SELECT /*+ IndexScan(orders orders_created_idx) */ * FROM orders WHERE created_at = '2024-01-02'::timestamptz;
SELECT * FROM orders WHERE created_at = '2024-01-02'::timestamptz;

-- Stable expression
EXPLAIN (COSTS OFF) SELECT /*+ IndexScan(orders orders_created_idx) */ * FROM orders WHERE created_at = date_trunc('day', '2024-01-02 15:30:12.789'::timestamptz);
SELECT * FROM orders WHERE created_at = date_trunc('day', '2024-01-02 15:30:12.789'::timestamptz);

-- Parameterized query
PREPARE order_query AS SELECT * FROM orders WHERE user_id = $1 AND order_id = $2;
EXPLAIN (COSTS OFF) EXECUTE order_query(100, 2);
EXECUTE order_query(100, 2);

-- An equality the query already has on the bucket key is not derived again
EXPLAIN (COSTS OFF) SELECT * FROM orders WHERE bucket_id = yb_hash_code('1001'::text) % 5 AND user_id = 100 AND order_id = 1;
SELECT * FROM orders WHERE bucket_id = yb_hash_code('1001'::text) % 5 AND user_id = 100 AND order_id = 1;

EXPLAIN (COSTS OFF) /*+ IndexScan(orders orders_created_idx) */ SELECT * FROM orders WHERE yb_hash_code(created_at) % 3 = yb_hash_code('2024-01-02'::timestamptz) % 3 AND created_at = '2024-01-02'::timestamptz;
/*+ IndexScan(orders orders_created_idx) */ SELECT * FROM orders WHERE yb_hash_code(created_at) % 3 = yb_hash_code('2024-01-02'::timestamptz) % 3 AND created_at = '2024-01-02'::timestamptz;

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

EXPLAIN (COSTS OFF) SELECT * FROM orders_hash WHERE yb_hash_code(bucket_id) = yb_hash_code(2) AND user_id = 105 ORDER BY order_id;
SELECT * FROM orders_hash WHERE yb_hash_code(bucket_id) = yb_hash_code(2) AND user_id = 105 ORDER BY order_id;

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

INSERT INTO orders_no_bucket VALUES (1, 50), (2, 50), (3, 60), (4, 70);

-- Table 2: With generated column in PRIMARY KEY
CREATE TABLE orders_gen (
    order_id int,
    user_id int,
    bucket_id int GENERATED ALWAYS AS (yb_hash_code(user_id) % 5) STORED,
    PRIMARY KEY (bucket_id ASC, user_id ASC, order_id ASC)
);

INSERT INTO orders_gen VALUES (1, 50), (2, 50), (3, 60), (4, 70);

-- Table 3: With expression index
CREATE TABLE orders_expr (
    order_id int,
    user_id int
);

CREATE INDEX orders_expr_idx ON orders_expr((yb_hash_code(user_id) % 3) ASC, user_id ASC);

INSERT INTO orders_expr VALUES (1, 50), (2, 50), (3, 60), (4, 70);

ANALYZE users, orders_no_bucket, orders_gen, orders_expr;

SET yb_prefer_bnl = false;
SET yb_enable_batchednl = false;

-- Baseline NL
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o orders_no_bucket_user_id_idx) */ * FROM users u JOIN orders_no_bucket o ON o.user_id = u.id;

-- NL with generated column (should show bucket condition)
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o) */ * FROM users u JOIN orders_gen o ON o.user_id = u.id;

-- NL with expression index (should show bucket condition)
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o orders_expr_idx) */ * FROM users u JOIN orders_expr o ON o.user_id = u.id;

SET yb_prefer_bnl = true;
SET yb_enable_batchednl = true;

-- Baseline BNL
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o orders_no_bucket_user_id_idx) */ * FROM users u JOIN orders_no_bucket o ON o.user_id = u.id;

-- BNL with generated column (should show bucket condition)
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o) */ * FROM users u JOIN orders_gen o ON o.user_id = u.id;

-- TODO: BNL is not supported when the index clause is on an expression column
-- This will pick NL
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o orders_expr_idx) */ * FROM users u JOIN orders_expr o ON o.user_id = u.id;

-- With WHERE clause filter
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o) */ * FROM users u JOIN orders_gen o ON o.user_id = u.id WHERE u.id = 50;
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o) */ * FROM users u JOIN orders_gen o ON o.user_id = u.id WHERE u.id IN (50, 60, 70);

-- Condition in ON clause
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o) */ * FROM users u JOIN orders_gen o ON o.user_id = u.id AND u.id = 50;
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o) */ * FROM users u JOIN orders_gen o ON o.user_id = u.id AND u.id IN (50, 60, 70);

-- A join equality on the bucket key.  The equality that the join clause on
-- user_id would derive is not added to the batch.
:explain /*+ YbBatchedNL(u o) IndexScan(o) */ SELECT * FROM users u JOIN orders_gen o ON o.user_id = u.id AND o.bucket_id = yb_hash_code(u.id) % 5;

-- The join equality does not suppress the equality derived from a constant
:explain /*+ YbBatchedNL(u o) IndexScan(o) */ SELECT * FROM users u JOIN orders_gen o ON o.bucket_id = yb_hash_code(u.id) % 5 WHERE o.user_id = 50;

-- Equality conditions in outer joins

-- Left join with WHERE on non-nullable side
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o) */ * FROM users u LEFT JOIN orders_gen o ON o.user_id = u.id WHERE u.id = 80;
SELECT * FROM users u LEFT JOIN orders_gen o ON o.user_id = u.id WHERE u.id = 80 ORDER BY u.id, o.order_id;

-- Left join with WHERE on nullable side
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o) */ * FROM users u LEFT JOIN orders_gen o ON o.user_id = u.id WHERE o.user_id = 50;
SELECT * FROM users u LEFT JOIN orders_gen o ON o.user_id = u.id WHERE o.user_id = 50 ORDER BY u.id, o.order_id;

-- Left join with WHERE in ON clause
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o) */ * FROM users u LEFT JOIN orders_gen o ON o.user_id = u.id AND o.user_id = 50;
SELECT * FROM users u LEFT JOIN orders_gen o ON o.user_id = u.id AND o.user_id = 50 ORDER BY u.id, o.order_id;

-- Left join with expression index
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o orders_expr_idx) */ * FROM users u LEFT JOIN orders_expr o ON o.user_id = u.id WHERE u.id = 50;
SELECT * FROM users u LEFT JOIN orders_expr o ON o.user_id = u.id WHERE u.id = 50 ORDER BY u.id, o.order_id;

-- Full join with WHERE on either side
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o) */ * FROM users u FULL JOIN orders_gen o ON o.user_id = u.id WHERE u.id = 50;
SELECT * FROM users u FULL JOIN orders_gen o ON o.user_id = u.id WHERE u.id = 50 ORDER BY u.id, o.order_id;

EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o) */ * FROM users u FULL JOIN orders_gen o ON o.user_id = u.id WHERE o.user_id = 60;
SELECT * FROM users u FULL JOIN orders_gen o ON o.user_id = u.id WHERE o.user_id = 60 ORDER BY u.id, o.order_id;

-- Full join with WHERE on both sides
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o) */ * FROM users u FULL JOIN orders_gen o ON o.user_id = u.id WHERE u.id = 50 AND o.user_id = 50;

-- Full join with expression index
EXPLAIN (COSTS OFF) SELECT /*+ NestLoop(u o) IndexScan(o orders_expr_idx) */ * FROM users u FULL JOIN orders_expr o ON o.user_id = u.id WHERE u.id = 50;
SELECT * FROM users u FULL JOIN orders_expr o ON o.user_id = u.id WHERE u.id = 50 ORDER BY u.id, o.order_id;

-- OR clauses (bitmap scan paths)
-- A bitmap scan builds a separate index path for each arm of an OR.  So the
-- derived equality must be inferred independently inside each arm; then an arm
-- that constrains user_id can still drive an index whose leading column is the
-- generated/expression bucket computed from user_id.
-- TODO(#31354 or #31355): Recheck Cond should be removed.
SET yb_enable_bitmapscan = true;
SET enable_bitmapscan = true;

-- Three-way OR
\set query '/*+ BitmapScan(orders_no_bucket) */ SELECT * FROM orders_no_bucket WHERE user_id = 50 OR user_id = 60 OR user_id = 70 ORDER BY user_id, order_id'
:explain1run1
\set query '/*+ BitmapScan(orders_gen) */ SELECT * FROM orders_gen WHERE user_id = 50 OR user_id = 60 OR user_id = 70 ORDER BY user_id, order_id'
:explain1run1
\set query '/*+ BitmapScan(orders_expr) */ SELECT * FROM orders_expr WHERE user_id = 50 OR user_id = 60 OR user_id = 70 ORDER BY user_id, order_id'
:explain1run1

-- OR with AND
\set query '/*+ BitmapScan(orders_no_bucket) */ SELECT * FROM orders_no_bucket WHERE (user_id = 50 AND order_id = 1) OR (order_id = 3 AND user_id = 60) ORDER BY user_id, order_id'
:explain1run1
\set query '/*+ BitmapScan(orders_gen) */ SELECT * FROM orders_gen WHERE (user_id = 50 AND order_id = 1) OR (order_id = 3 AND user_id = 60) ORDER BY user_id, order_id'
:explain1run1
\set query '/*+ BitmapScan(orders_expr) */ SELECT * FROM orders_expr WHERE (user_id = 50 AND order_id = 1) OR (order_id = 3 AND user_id = 60) ORDER BY user_id, order_id'
:explain1run1

-- Join with an OR on a column that is also the join key.  The derivation must
-- still apply within each arm so the bitmap scan on orders_gen uses the bucket.
\set hint '/*+ NestLoop(u o) BitmapScan(o) */'
SELECT $$
:hint SELECT * FROM users u JOIN orders_gen o ON o.user_id = u.id WHERE o.user_id = 50 OR o.user_id = 60 ORDER BY u.id, o.order_id
$$ AS query \gset
:explain1run1

-- A NULL constant does not pin the column to a value, so no bucket is derived
-- from a "user_id = NULL" arm (the arm is also a constant the planner drops).
\set hint '/*+ BitmapScan(orders_gen) */'
\set query ':hint SELECT * FROM orders_gen WHERE user_id = 50 OR user_id = NULL ORDER BY user_id, order_id'
:explain1run1

-- An OR arm that already has an equality on the bucket key does not get a
-- derived one.  The other arm still does.
\set query ':hint SELECT * FROM orders_gen WHERE (bucket_id = yb_hash_code(50) % 5 AND user_id = 50) OR user_id = 60 ORDER BY user_id, order_id'
:explain1run1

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
\set query ':hint SELECT * FROM transitive WHERE y = x AND ((x = 5 AND z = y) OR (x = 6 AND z = 6)) ORDER BY id'
:explain1run1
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
-- index (_expr).

-- Type guard.  The bucket hashes c, an int, and yb_hash_code hashes 5::int4
-- and 5::int8 differently.  An arm comparing c to an integer of another width
-- uses a cross-type "=", so its constant is converted to int before it is
-- substituted: "c = 5::bigint" (narrowing) and "c = 5::smallint" (widening)
-- derive the bucket of 5, and both rows (5 and 6) are returned.  A narrowing
-- constant outside int's range, "c = 4294967301::bigint", equals no row and
-- derives nothing; only row 6 is returned.  The other cross-type cases are in
-- the section on cross-type values at the end of this file.
CREATE TABLE guard_type_gen (
    c int,
    bucket_id int GENERATED ALWAYS AS (yb_hash_code(c) % 5) STORED,
    PRIMARY KEY (bucket_id ASC, c ASC)
);
CREATE TABLE guard_type_expr (c int);
CREATE INDEX NONCONCURRENTLY ON guard_type_expr ((yb_hash_code(c) % 5) ASC, c ASC);
INSERT INTO guard_type_gen(c) VALUES (5), (6), (7);
INSERT INTO guard_type_expr(c) VALUES (5), (6), (7);
\set query '/*+ BitmapScan(guard_type_gen) */ SELECT c FROM guard_type_gen WHERE c = 6 OR c = 5::bigint ORDER BY c'
:explain1run1
\set query '/*+ BitmapScan(guard_type_expr) */ SELECT c FROM guard_type_expr WHERE c = 6 OR c = 5::bigint ORDER BY c'
:explain1run1
\set query '/*+ BitmapScan(guard_type_gen) */ SELECT c FROM guard_type_gen WHERE c = 6 OR c = 5::smallint ORDER BY c'
:explain1run1
\set query '/*+ BitmapScan(guard_type_expr) */ SELECT c FROM guard_type_expr WHERE c = 6 OR c = 5::smallint ORDER BY c'
:explain1run1
\set query '/*+ BitmapScan(guard_type_gen) */ SELECT c FROM guard_type_gen WHERE c = 6 OR c = 4294967301::bigint ORDER BY c'
:explain1run1
\set query '/*+ BitmapScan(guard_type_expr) */ SELECT c FROM guard_type_expr WHERE c = 6 OR c = 4294967301::bigint ORDER BY c'
:explain1run1
DROP TABLE guard_type_gen, guard_type_expr;

-- Positive control.  Here c is varchar and one arm compares it to a text
-- constant.  text is binary-coercible to varchar (same representation), so
-- substituting the constant is safe and the derivation SHOULD still happen --
-- confirming the type requirement above does not over-reject compatible types.
CREATE TABLE guard_coerce_gen (
    c varchar,
    bucket_id int GENERATED ALWAYS AS (yb_hash_code(c) % 5) STORED,
    PRIMARY KEY (bucket_id ASC, c ASC)
);
CREATE TABLE guard_coerce_expr (c varchar);
CREATE INDEX NONCONCURRENTLY ON guard_coerce_expr ((yb_hash_code(c) % 5) ASC, c ASC);
INSERT INTO guard_coerce_gen(c) VALUES ('a'), ('b'), ('c');
INSERT INTO guard_coerce_expr(c) VALUES ('a'), ('b'), ('c');
SELECT $$
/*+ BitmapScan(guard_coerce_gen) */ SELECT c FROM guard_coerce_gen WHERE c = 'a'::text OR c = 'b' ORDER BY c
$$ AS query \gset
:explain1run1
SELECT $$
/*+ BitmapScan(guard_coerce_expr) */ SELECT c FROM guard_coerce_expr WHERE c = 'a'::text OR c = 'b' ORDER BY c
$$ AS query \gset
:explain1run1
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
INSERT INTO guard_op_gen(id, x, y) VALUES (1, 1, '((0,0),(4,1))'), (2, 2, '((0,0),(1,4))');
INSERT INTO guard_op_expr(id, x, y) VALUES (1, 1, '((0,0),(4,1))'), (2, 2, '((0,0),(1,4))');
SELECT $$
/*+ BitmapScan(guard_op_gen) */ SELECT id, x FROM guard_op_gen WHERE (x = 1 AND y = '((0,0),(2,2))'::box) OR (x = 2 AND y = '((1,1),(3,3))'::box) ORDER BY id
$$ AS query \gset
:explain1run1
SELECT $$
/*+ BitmapScan(guard_op_expr) */ SELECT id, x FROM guard_op_expr WHERE (x = 1 AND y = '((0,0),(2,2))'::box) OR (x = 2 AND y = '((1,1),(3,3))'::box) ORDER BY id
$$ AS query \gset
:explain1run1
DROP TABLE guard_op_gen, guard_op_expr;

-- Multi-way joins
CREATE TABLE t1 (x int);
CREATE TABLE t2 (x int, bucket_id int GENERATED ALWAYS AS (yb_hash_code(x) % 5) STORED,
                 PRIMARY KEY (bucket_id, x));
CREATE TABLE t3 (x int);

INSERT INTO t1 SELECT generate_series(1, 1000);
INSERT INTO t2 SELECT generate_series(1, 1000);
INSERT INTO t3 SELECT generate_series(1, 1000);

ANALYZE t1, t2, t3;
SET enable_hashjoin = false;
SET enable_mergejoin = false;

EXPLAIN (COSTS OFF) SELECT * FROM t1 JOIN t2 ON t2.x = t1.x JOIN t3 ON t3.x = t1.x;
SET join_collapse_limit = 1;
EXPLAIN (COSTS OFF) SELECT * FROM t3 JOIN t2 ON t2.x = t3.x JOIN t1 ON t1.x = t3.x;
RESET join_collapse_limit;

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
\set hint1 '/*+ IndexScan(t_const_expr t_const_expr_idx) */'
\set query 'SELECT * FROM t_const_expr ORDER BY a'
:explain1run1

-- Mixed index where only some expression columns are constant: derived
-- equalities should still fire for the non-constant expression column.
CREATE TABLE t_mixed_expr (a int, b int);
CREATE INDEX NONCONCURRENTLY t_mixed_expr_idx
    ON t_mixed_expr ((b + 1), (1)) INCLUDE (a);
INSERT INTO t_mixed_expr VALUES (1, 9), (2, 4);
ANALYZE t_mixed_expr;
\set hint1 '/*+ IndexScan(t_mixed_expr t_mixed_expr_idx) */'
\set query 'SELECT * FROM t_mixed_expr WHERE b = 4 ORDER BY a'
:explain1run1

-- An equality the query already has on the first expression column does not
-- stop the derivation for the second one.
CREATE INDEX NONCONCURRENTLY t_mixed_expr_idx2
    ON t_mixed_expr ((b + 1), (b * 2)) INCLUDE (a);
\set hint1 '/*+ IndexScan(t_mixed_expr t_mixed_expr_idx2) */'
\set query 'SELECT * FROM t_mixed_expr WHERE b + 1 = 5 AND b = 4 ORDER BY a'
:explain1run1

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

-- Single-rel, NULL-yielding const (no derived clause emitted)
\set hint1 '/*+ IndexScan(demo_a demo_a_nullif_idx) */'
\set query 'SELECT count(*) FROM demo_a WHERE x = 0'
:explain1run1

-- Single-rel, non-NULL const (derived clause emitted)
\set query 'SELECT count(*) FROM demo_a WHERE x = 3'
:explain1run1

-- Join with no constant predicate (no derived clause emitted)
\set hint1 '/*+ NestLoop(a b) IndexScan(b demo_b_nullif_idx) */'
\set query 'SELECT count(*) FROM demo_a a JOIN demo_b b ON a.x = b.x'
:explain1run1

-- Join + WHERE on a join column = const (derived clause emitted)
\set query 'SELECT count(*) FROM demo_a a JOIN demo_b b ON a.x = b.x WHERE a.x = 5'
:explain1run1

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
\set hint1 '/*+ BitmapScan(demo_or) */'
\set query 'SELECT count(*) FROM demo_or WHERE id = 1 OR arr = ''{}'''
:explain1run1
DROP TABLE demo_or;
RESET yb_enable_bitmapscan;
RESET enable_bitmapscan;

-- Cross-type values (GH#33908, GH#36121).  Deriving the bucket substitutes
-- the value a column equals into the bucket expression, which must see that
-- value as the stored datum.  So the value must be binary-coercible to the
-- column's type, or the expression reads its datum as the wrong type.
--
-- Other types: a value of another type derives nothing.
\set hint1 ''
SET enable_seqscan = off;
-- A real column with a double precision constant: the expression index on
-- v::double precision would derive an index condition the stored row fails.
CREATE TABLE t_xtype (id int PRIMARY KEY, v real);
CREATE INDEX t_xtype_v ON t_xtype ((v::double precision));
INSERT INTO t_xtype VALUES (1, 81);
ANALYZE t_xtype;
\set query 'SELECT v FROM t_xtype WHERE v = 81.0'
:explain1run1
DROP TABLE t_xtype;
-- A timestamp column with a date constant: substituted into
-- date_trunc('day', ts), the date datum would be read as a timestamp.
CREATE TABLE t_xdate (id int PRIMARY KEY, ts timestamp,
    d timestamp GENERATED ALWAYS AS (date_trunc('day', ts)) STORED);
CREATE INDEX NONCONCURRENTLY t_xdate_idx ON t_xdate (d ASC, ts ASC);
INSERT INTO t_xdate SELECT i, timestamp '2024-01-01' + (i || ' hours')::interval
    FROM generate_series(1, 48) i;
ANALYZE t_xdate;
\set query 'SELECT count(*) FROM t_xdate WHERE ts = ''2024-01-02''::date'
:explain1run1
DROP TABLE t_xdate;
RESET enable_seqscan;

-- Integers: an integer of another width is converted to the column's type
-- before it is substituted.  Widening always fits.  A narrowing constant
-- outside the column's range equals no row and derives nothing.  A narrowing
-- parameter or join value is guarded: outside the column's range it becomes
-- NULL, and the original equality matches no row.
--
-- One table per column type, each with the bucket as a stored generated column
-- in an index (the shape in GH#36121) and as an expression index.  Each query
-- runs with each of the two indexes hinted.
CREATE TABLE xint_i2 (c smallint,
    bk int GENERATED ALWAYS AS (yb_hash_code(c) % 5) STORED);
CREATE TABLE xint_i4 (c int,
    bk int GENERATED ALWAYS AS (yb_hash_code(c) % 5) STORED);
CREATE TABLE xint_i8 (c bigint,
    bk int GENERATED ALWAYS AS (yb_hash_code(c) % 5) STORED);
CREATE INDEX NONCONCURRENTLY xint_i2_gen ON xint_i2 (bk ASC, c ASC);
CREATE INDEX NONCONCURRENTLY xint_i2_expr ON xint_i2 ((yb_hash_code(c) % 5) ASC, c ASC);
CREATE INDEX NONCONCURRENTLY xint_i4_gen ON xint_i4 (bk ASC, c ASC);
CREATE INDEX NONCONCURRENTLY xint_i4_expr ON xint_i4 ((yb_hash_code(c) % 5) ASC, c ASC);
CREATE INDEX NONCONCURRENTLY xint_i8_gen ON xint_i8 (bk ASC, c ASC);
CREATE INDEX NONCONCURRENTLY xint_i8_expr ON xint_i8 ((yb_hash_code(c) % 5) ASC, c ASC);
INSERT INTO xint_i2(c) VALUES (5), (6), (7);
INSERT INTO xint_i4(c) VALUES (5), (6), (7);
INSERT INTO xint_i8(c) VALUES (5), (6), (7);
ANALYZE xint_i2, xint_i4, xint_i8;

-- Constants, every pair of widths
\set query '/*+ IndexScan(xint_i4 xint_i4_gen) */ SELECT c FROM xint_i4 WHERE c = 5::smallint'
:explain1run1
\set query '/*+ IndexScan(xint_i4 xint_i4_expr) */ SELECT c FROM xint_i4 WHERE c = 5::smallint'
:explain1run1
\set query '/*+ IndexScan(xint_i4 xint_i4_gen) */ SELECT c FROM xint_i4 WHERE c = 5::bigint'
:explain1run1
\set query '/*+ IndexScan(xint_i4 xint_i4_expr) */ SELECT c FROM xint_i4 WHERE c = 5::bigint'
:explain1run1
\set query '/*+ IndexScan(xint_i2 xint_i2_gen) */ SELECT c FROM xint_i2 WHERE c = 5'
:explain1run1
\set query '/*+ IndexScan(xint_i2 xint_i2_expr) */ SELECT c FROM xint_i2 WHERE c = 5'
:explain1run1
\set query '/*+ IndexScan(xint_i2 xint_i2_gen) */ SELECT c FROM xint_i2 WHERE c = 5::bigint'
:explain1run1
\set query '/*+ IndexScan(xint_i2 xint_i2_expr) */ SELECT c FROM xint_i2 WHERE c = 5::bigint'
:explain1run1
\set query '/*+ IndexScan(xint_i8 xint_i8_gen) */ SELECT c FROM xint_i8 WHERE c = 5::smallint'
:explain1run1
\set query '/*+ IndexScan(xint_i8 xint_i8_expr) */ SELECT c FROM xint_i8 WHERE c = 5::smallint'
:explain1run1
\set query '/*+ IndexScan(xint_i8 xint_i8_gen) */ SELECT c FROM xint_i8 WHERE c = 5'
:explain1run1
\set query '/*+ IndexScan(xint_i8 xint_i8_expr) */ SELECT c FROM xint_i8 WHERE c = 5'
:explain1run1
-- Narrowing constants outside the column's range
\set query '/*+ IndexScan(xint_i2 xint_i2_gen) */ SELECT c FROM xint_i2 WHERE c = 70000'
:explain1run1
\set query '/*+ IndexScan(xint_i2 xint_i2_expr) */ SELECT c FROM xint_i2 WHERE c = 70000'
:explain1run1
\set query '/*+ IndexScan(xint_i2 xint_i2_gen) */ SELECT c FROM xint_i2 WHERE c = 4294967301::bigint'
:explain1run1
\set query '/*+ IndexScan(xint_i2 xint_i2_expr) */ SELECT c FROM xint_i2 WHERE c = 4294967301::bigint'
:explain1run1

-- Parameters in a generic plan, for the guarded narrowing cases: bigint to
-- int and int to smallint, each with a value inside and one outside the
-- column's range.
SET plan_cache_mode = force_generic_plan;
PREPARE xint_i4_gen(bigint) AS
    /*+ IndexScan(xint_i4 xint_i4_gen) */ SELECT c FROM xint_i4 WHERE c = $1;
PREPARE xint_i4_expr(bigint) AS
    /*+ IndexScan(xint_i4 xint_i4_expr) */ SELECT c FROM xint_i4 WHERE c = $1;
PREPARE xint_i2_gen(int) AS
    /*+ IndexScan(xint_i2 xint_i2_gen) */ SELECT c FROM xint_i2 WHERE c = $1;
PREPARE xint_i2_expr(int) AS
    /*+ IndexScan(xint_i2 xint_i2_expr) */ SELECT c FROM xint_i2 WHERE c = $1;
\set query 'EXECUTE xint_i4_gen(5)'
:explain1run1
\set query 'EXECUTE xint_i4_expr(5)'
:explain1run1
\set query 'EXECUTE xint_i4_gen(4294967301)'
:explain1run1
\set query 'EXECUTE xint_i4_expr(4294967301)'
:explain1run1
\set query 'EXECUTE xint_i2_gen(5)'
:explain1run1
\set query 'EXECUTE xint_i2_expr(5)'
:explain1run1
\set query 'EXECUTE xint_i2_gen(70000)'
:explain1run1
\set query 'EXECUTE xint_i2_expr(70000)'
:explain1run1
DEALLOCATE xint_i4_gen;
DEALLOCATE xint_i4_expr;
DEALLOCATE xint_i2_gen;
DEALLOCATE xint_i2_expr;
-- A parameter inside an expression: COALESCE($1, 0) is an int
PREPARE xint_coalesce(int) AS
    /*+ IndexScan(xint_i8 xint_i8_gen) */ SELECT c FROM xint_i8 WHERE c = COALESCE($1, 0);
\set query 'EXECUTE xint_coalesce(5)'
:explain1run1
-- A value of the column's type is preferred over one that needs a conversion
PREPARE xint_prefer(bigint, int) AS
    /*+ IndexScan(xint_i4 xint_i4_gen) */ SELECT c FROM xint_i4 WHERE c = $1 AND c = $2;
\set query 'EXECUTE xint_prefer(5, 5)'
:explain1run1
DEALLOCATE xint_coalesce;
DEALLOCATE xint_prefer;
RESET plan_cache_mode;

-- Joins: the value comes from another table, with a nested loop and a batched
-- nested loop.
CREATE TABLE xint_ref (id int PRIMARY KEY, r4 int, r8 bigint);
INSERT INTO xint_ref VALUES (1, 5, 5), (2, 7, 7), (3, 70000, 4294967301);
ANALYZE xint_ref;
-- With yb_prefer_bnl the NestLoop hint also allows BNL; turn it off so each
-- join hint selects one method.
SET yb_prefer_bnl = false;
-- int to bigint (widening)
\set query '/*+ Leading((r t)) NestLoop(r t) IndexScan(t xint_i8_gen) */ SELECT r.id, t.c FROM xint_ref r JOIN xint_i8 t ON t.c = r.r4 ORDER BY r.id'
:explain1run1
\set query '/*+ Leading((r t)) YbBatchedNL(r t) IndexScan(t xint_i8_gen) */ SELECT r.id, t.c FROM xint_ref r JOIN xint_i8 t ON t.c = r.r4 ORDER BY r.id'
:explain1run1
-- bigint to int and int to smallint (narrowing)
\set query '/*+ Leading((r t)) NestLoop(r t) IndexScan(t xint_i4_gen) */ SELECT r.id, t.c FROM xint_ref r JOIN xint_i4 t ON t.c = r.r8 ORDER BY r.id'
:explain1run1
\set query '/*+ Leading((r t)) YbBatchedNL(r t) IndexScan(t xint_i4_gen) */ SELECT r.id, t.c FROM xint_ref r JOIN xint_i4 t ON t.c = r.r8 ORDER BY r.id'
:explain1run1
\set query '/*+ Leading((r t)) NestLoop(r t) IndexScan(t xint_i2_gen) */ SELECT r.id, t.c FROM xint_ref r JOIN xint_i2 t ON t.c = r.r4 ORDER BY r.id'
:explain1run1
\set query '/*+ Leading((r t)) YbBatchedNL(r t) IndexScan(t xint_i2_gen) */ SELECT r.id, t.c FROM xint_ref r JOIN xint_i2 t ON t.c = r.r4 ORDER BY r.id'
:explain1run1
SET yb_prefer_bnl = true;

-- An index on the bucket alone, as in GH#36121.  The derived bucket condition
-- drives the scan and the original equality is only a filter.  For a narrowing
-- parameter outside the column's range, the guard's NULL reaches yb_hash_code,
-- which is not strict, so the scan reads the bucket of NULL; the filter then
-- drops every row.  DML gets the same derived condition.
CREATE TABLE xint_bk (id int PRIMARY KEY, c int,
    bk int GENERATED ALWAYS AS (yb_hash_code(c) % 5) STORED);
CREATE INDEX NONCONCURRENTLY xint_bk_idx ON xint_bk (bk ASC, id ASC);
INSERT INTO xint_bk SELECT i, i % 10 FROM generate_series(1, 40) i;
ANALYZE xint_bk;
SET plan_cache_mode = force_generic_plan;
PREPARE xint_bk_p(bigint) AS
    /*+ IndexScan(xint_bk xint_bk_idx) */ SELECT count(*) FROM xint_bk WHERE c = $1;
\set query 'EXECUTE xint_bk_p(5)'
:explain1run1
\set query 'EXECUTE xint_bk_p(4294967301)'
:explain1run1
DEALLOCATE xint_bk_p;
RESET plan_cache_mode;
\set query '/*+ IndexScan(xint_bk xint_bk_idx) */ WITH u AS (UPDATE xint_bk SET c = c WHERE c = 5::bigint RETURNING id) SELECT count(*) FROM u'
:explain1run1
\set query '/*+ IndexScan(xint_bk xint_bk_idx) */ WITH d AS (DELETE FROM xint_bk WHERE c = 9::bigint RETURNING id) SELECT count(*) FROM d'
:explain1run1
DROP TABLE xint_i2, xint_i4, xint_i8, xint_ref, xint_bk;
