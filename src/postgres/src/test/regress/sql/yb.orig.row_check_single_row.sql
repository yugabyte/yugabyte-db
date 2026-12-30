--
-- Row checks (NOT NULL, CHECK, RLS and view checks) on a single-row UPDATE
-- that doesn't read the row, and on a single-row INSERT through a view.
--
-- An UPDATE keeps that path ("Update -> Result") only when no check needs the
-- stored row.  Each UPDATE below also runs on the scan path (k BETWEEN), which
-- must give the same result, except where noted.
--
\set explain 'EXPLAIN (COSTS OFF)'

--
-- NOT NULL on a SET column is checked in PostgreSQL.  A failing check on a
-- missing row reports UPDATE 0 (#36054); on a row that exists it raises the
-- error, with the stored values in its detail.
--
CREATE TABLE nn_set (k int PRIMARY KEY, nn int NOT NULL, v int);
INSERT INTO nn_set VALUES (1, 1, 10);
:explain UPDATE nn_set SET nn = NULL WHERE k = 999;
UPDATE nn_set SET nn = NULL WHERE k = 999;
\echo rows: :ROW_COUNT
UPDATE nn_set SET nn = NULL WHERE k BETWEEN 999 AND 999;
\echo rows: :ROW_COUNT
UPDATE nn_set SET nn = NULL WHERE k = 1;
UPDATE nn_set SET nn = NULL WHERE k BETWEEN 1 AND 1;
-- A generic plan checks the parameter's value.
PREPARE nn_set_upd(int, int) AS UPDATE nn_set SET nn = $1 WHERE k = $2;
SET plan_cache_mode = force_generic_plan;
:explain EXECUTE nn_set_upd(NULL, 999);
EXECUTE nn_set_upd(NULL, 999);
\echo rows: :ROW_COUNT
EXECUTE nn_set_upd(NULL, 1);
EXECUTE nn_set_upd(2, 1);
\echo rows: :ROW_COUNT
RESET plan_cache_mode;
DEALLOCATE nn_set_upd;
-- YB: DocDB computes v here, so the detail shows its stored value rather than the
-- new one, unlike the scan path.
:explain UPDATE nn_set SET nn = NULL, v = v + 1 WHERE k = 1;
UPDATE nn_set SET nn = NULL, v = v + 1 WHERE k = 1;
UPDATE nn_set SET nn = NULL, v = v + 1 WHERE k BETWEEN 1 AND 1;
SELECT * FROM nn_set ORDER BY k;
-- In a transaction block, the check sees the transaction's own writes.
BEGIN;
DELETE FROM nn_set WHERE k = 1;
UPDATE nn_set SET nn = NULL WHERE k = 1;
\echo rows: :ROW_COUNT
INSERT INTO nn_set VALUES (2, 2, 20);
UPDATE nn_set SET nn = NULL WHERE k = 2;
ROLLBACK;
SELECT * FROM nn_set ORDER BY k;

--
-- A NOT VALID NOT NULL may not hold on the stored row, so an UPDATE that
-- doesn't set its column reads the row first (#40782).
--
CREATE TABLE nn_not_valid (k int PRIMARY KEY, a int, b int);
INSERT INTO nn_not_valid VALUES (1, NULL, 0), (2, NULL, 0);
ALTER TABLE nn_not_valid ADD CONSTRAINT nn_not_valid_a NOT NULL a NOT VALID;
:explain UPDATE nn_not_valid SET b = 1 WHERE k = 1;
UPDATE nn_not_valid SET b = 1 WHERE k = 1;
UPDATE nn_not_valid SET b = 1 WHERE k BETWEEN 2 AND 2;
-- Setting the column itself keeps the path.
:explain UPDATE nn_not_valid SET a = 1 WHERE k = 1;
UPDATE nn_not_valid SET a = 1 WHERE k = 1;
UPDATE nn_not_valid SET a = 2 WHERE k = 2;
-- Once validated, an UPDATE that doesn't set it keeps the path.
ALTER TABLE nn_not_valid VALIDATE CONSTRAINT nn_not_valid_a;
:explain UPDATE nn_not_valid SET b = 3 WHERE k = 1;
UPDATE nn_not_valid SET b = 3 WHERE k = 1;
SELECT * FROM nn_not_valid ORDER BY k;

--
-- PostgreSQL can't compute a virtual generated column without the columns it
-- reads, so an UPDATE of a table with a constraint on one reads the row first
-- (#40788).
--
CREATE TABLE nn_virtual (k int PRIMARY KEY, b int, c int, w int,
						 v int GENERATED ALWAYS AS (b + c) VIRTUAL NOT NULL);
INSERT INTO nn_virtual VALUES (1, 1, 2, 0);
:explain UPDATE nn_virtual SET b = 6, c = 7 WHERE k = 1;
UPDATE nn_virtual SET b = 5 WHERE k = 1;
UPDATE nn_virtual SET c = NULL WHERE k = 999;
\echo rows: :ROW_COUNT
UPDATE nn_virtual SET c = NULL WHERE k = 1;
UPDATE nn_virtual SET w = 1 WHERE k = 1;
SELECT * FROM nn_virtual ORDER BY k;
CREATE TABLE chk_virtual (k int PRIMARY KEY, b int, c int, w int,
						  v int GENERATED ALWAYS AS (b + c) VIRTUAL CHECK (v > 0));
INSERT INTO chk_virtual VALUES (1, 1, 2, 0);
:explain UPDATE chk_virtual SET b = 6, c = 7 WHERE k = 1;
UPDATE chk_virtual SET b = -5 WHERE k = 1;
UPDATE chk_virtual SET b = 5 WHERE k = 1;
SELECT * FROM chk_virtual ORDER BY k;
-- Without a constraint on it, the UPDATE keeps the path.
CREATE TABLE virtual_only (k int PRIMARY KEY, b int, c int NOT NULL,
						   v int GENERATED ALWAYS AS (b + c) VIRTUAL);
INSERT INTO virtual_only VALUES (1, 1, 2);
:explain UPDATE virtual_only SET b = 5 WHERE k = 1;
UPDATE virtual_only SET b = 5 WHERE k = 1 RETURNING v;
UPDATE virtual_only SET c = NULL WHERE k = 1;
SELECT * FROM virtual_only ORDER BY k;

--
-- A CHECK that reads only SET values PostgreSQL computes keeps the path.
--
CREATE TABLE chk_set (k int PRIMARY KEY, a int CHECK (a >= 0), v int);
INSERT INTO chk_set VALUES (1, 1, 1);
:explain UPDATE chk_set SET a = 5 WHERE k = 1;
UPDATE chk_set SET a = 5 WHERE k = 1;
UPDATE chk_set SET a = -1 WHERE k = 999;
\echo rows: :ROW_COUNT
UPDATE chk_set SET a = -1 WHERE k BETWEEN 999 AND 999;
\echo rows: :ROW_COUNT
UPDATE chk_set SET a = -1 WHERE k = 1;
UPDATE chk_set SET a = -1 WHERE k BETWEEN 1 AND 1;
-- A CHECK on a column the UPDATE doesn't set reads first, for now.
:explain UPDATE chk_set SET v = 2 WHERE k = 1;
UPDATE chk_set SET v = 2 WHERE k = 1;
SELECT * FROM chk_set ORDER BY k;

-- A CHECK on two columns keeps the path only when both are SET.
CREATE TABLE chk_two (k int PRIMARY KEY, b int, c int, CHECK (b <= c));
INSERT INTO chk_two VALUES (1, 1, 1);
:explain UPDATE chk_two SET b = 1, c = 2 WHERE k = 1;
:explain UPDATE chk_two SET b = 5 WHERE k = 1;
UPDATE chk_two SET b = 5, c = 1 WHERE k = 1;
UPDATE chk_two SET b = 5 WHERE k = 1;
UPDATE chk_two SET b = 5 WHERE k BETWEEN 1 AND 1;
-- A value DocDB computes needs the stored row.
:explain UPDATE chk_two SET b = b + 1, c = 0 WHERE k = 1;
UPDATE chk_two SET b = b + 10, c = 0 WHERE k = 1;
SELECT * FROM chk_two ORDER BY k;

-- A CHECK that can raise an error of its own reads first, as the row may not
-- exist.
CREATE TABLE chk_error (k int PRIMARY KEY, a int CHECK (100 / a > 0));
INSERT INTO chk_error VALUES (1, 1);
:explain UPDATE chk_error SET a = 2 WHERE k = 1;
UPDATE chk_error SET a = 0 WHERE k = 999;
\echo rows: :ROW_COUNT
UPDATE chk_error SET a = 0 WHERE k = 1;
UPDATE chk_error SET a = -1 WHERE k = 1;
UPDATE chk_error SET a = 2 WHERE k = 1;
SELECT * FROM chk_error ORDER BY k;

-- A CHECK can read the whole row, which needs the stored row.
CREATE TABLE chk_whole (k int PRIMARY KEY, a int, b int,
						CONSTRAINT chk_whole_c CHECK (chk_whole IS NOT NULL));
INSERT INTO chk_whole VALUES (1, 1, 1);
:explain UPDATE chk_whole SET a = 2 WHERE k = 1;
UPDATE chk_whole SET a = NULL WHERE k = 1;
UPDATE chk_whole SET a = 2 WHERE k = 1;
SELECT * FROM chk_whole ORDER BY k;

-- A CHECK on a key column reads first: the key's value comes from WHERE.
CREATE TABLE chk_key (tenant int, id int, v int, PRIMARY KEY (tenant, id),
					  CHECK (tenant > 0));
INSERT INTO chk_key VALUES (1, 1, 1);
:explain UPDATE chk_key SET v = 2 WHERE tenant = 1 AND id = 1;
UPDATE chk_key SET v = 2 WHERE tenant = 1 AND id = 1;

-- A volatile CHECK reads first; a stable one is checked in PostgreSQL.
CREATE TABLE chk_volatile (k int PRIMARY KEY, a float8 CHECK (a < random() + 10));
INSERT INTO chk_volatile VALUES (1, 1);
:explain UPDATE chk_volatile SET a = 2 WHERE k = 1;
CREATE TABLE chk_stable (k int PRIMARY KEY,
						 ts timestamptz CHECK (ts < now() + interval '1 day'));
INSERT INTO chk_stable VALUES (1, '2020-01-01');
:explain UPDATE chk_stable SET ts = '2021-01-01' WHERE k = 1;
UPDATE chk_stable SET ts = '2021-01-01' WHERE k = 1;
UPDATE chk_stable SET ts = 'infinity' WHERE k = 999;
UPDATE chk_stable SET ts = 'infinity' WHERE k = 1;

-- A CHECK on a stored generated column reads first.
CREATE TABLE chk_stored (k int PRIMARY KEY, a int, b int,
						 g int GENERATED ALWAYS AS (a + b) STORED CHECK (g >= 0));
INSERT INTO chk_stored VALUES (1, 1, 1);
:explain UPDATE chk_stored SET a = 1, b = 2 WHERE k = 1;
UPDATE chk_stored SET a = -5, b = 2 WHERE k = 1;

-- A stored generated column that depends on a SET column is recomputed before
-- the check, and SET g = DEFAULT doesn't change one that depends on none.
CREATE TABLE gen_stored (k int PRIMARY KEY, a int, b int NOT NULL, c int,
						 g int GENERATED ALWAYS AS (a + 1) STORED);
INSERT INTO gen_stored VALUES (1, 1, 1, 1);
:explain UPDATE gen_stored SET a = 5, b = 2 WHERE k = 1;
UPDATE gen_stored SET a = 5, b = 2 WHERE k = 1;
UPDATE gen_stored SET a = 6, b = NULL WHERE k = 999;
\echo rows: :ROW_COUNT
UPDATE gen_stored SET a = 6, b = NULL WHERE k = 1;
UPDATE gen_stored SET a = 6, b = NULL WHERE k BETWEEN 1 AND 1;
UPDATE gen_stored SET b = NULL, g = DEFAULT WHERE k = 1;
UPDATE gen_stored SET b = NULL, g = DEFAULT WHERE k BETWEEN 1 AND 1;
UPDATE gen_stored SET b = 3, g = DEFAULT WHERE k = 1;
SELECT * FROM gen_stored ORDER BY k;

-- The same when the generated column is NOT NULL (#39260).
CREATE TABLE gen_stored_nn (k int PRIMARY KEY, a int, b int,
							g int GENERATED ALWAYS AS (a + 1) STORED NOT NULL);
INSERT INTO gen_stored_nn VALUES (1, 1, 1);
UPDATE gen_stored_nn SET b = 3, g = DEFAULT WHERE k = 1;
SELECT * FROM gen_stored_nn ORDER BY k;
UPDATE gen_stored_nn SET a = 7, g = DEFAULT WHERE k = 1;
SELECT * FROM gen_stored_nn ORDER BY k;
UPDATE gen_stored_nn SET a = NULL, g = DEFAULT WHERE k = 1;

-- A CHECK added to a partitioned table, whose leaf numbers columns
-- differently.
CREATE TABLE chk_part (k int, dropme int, a int, b int, PRIMARY KEY (k))
	PARTITION BY RANGE (k);
ALTER TABLE chk_part DROP COLUMN dropme;
CREATE TABLE chk_part_1 (k int, a int, b int, PRIMARY KEY (k));
ALTER TABLE chk_part ATTACH PARTITION chk_part_1 FOR VALUES FROM (0) TO (100);
ALTER TABLE chk_part ADD CONSTRAINT chk_part_a CHECK (a >= 0);
INSERT INTO chk_part VALUES (1, 1, 1);
:explain UPDATE chk_part SET a = 2 WHERE k = 1;
UPDATE chk_part SET a = 2 WHERE k = 1;
UPDATE chk_part SET a = -1 WHERE k = 50;
\echo rows: :ROW_COUNT
UPDATE chk_part SET a = -1 WHERE k = 1;
UPDATE chk_part SET a = -1 WHERE k BETWEEN 1 AND 1;
SELECT * FROM chk_part ORDER BY k;

--
-- Partition constraint.  It still holds if no partition key column is SET.  If
-- one is, the UPDATE reads the row first, as the row may have to move.  Only a
-- leaf whose primary key doesn't include the partition key gets that far.
--
CREATE TABLE part_t (k int, p int, v int, w int) PARTITION BY RANGE (p);
CREATE TABLE part_t_1 PARTITION OF part_t (PRIMARY KEY (k)) FOR VALUES FROM (0) TO (10);
-- This leaf numbers its columns differently.
CREATE TABLE part_t_2 (w int, v int, p int, k int PRIMARY KEY);
ALTER TABLE part_t ATTACH PARTITION part_t_2 FOR VALUES FROM (10) TO (20);
CREATE INDEX NONCONCURRENTLY part_t_1_v ON part_t_1 (v);
CREATE INDEX NONCONCURRENTLY part_t_2_v ON part_t_2 (v);
CREATE TABLE part_ref (k int REFERENCES part_t_1 (k));
INSERT INTO part_t VALUES (1, 1, 1, 1), (2, 2, 2, 2), (3, 8, 3, 3), (4, 9, 4, 4), (5, 15, 5, 5);
INSERT INTO part_ref VALUES (4);
-- The partition key isn't SET.
:explain UPDATE part_t_1 SET w = 10 WHERE k = 1;
UPDATE part_t_1 SET w = 10 WHERE k = 1;
:explain UPDATE part_t_2 SET w = 50 WHERE k = 5;
UPDATE part_t_2 SET w = 50 WHERE k = 5;
-- It is, and the row stays.
:explain UPDATE part_t_1 SET p = 3 WHERE k = 1;
UPDATE part_t_1 SET p = 3 WHERE k = 1;
:explain UPDATE part_t_2 SET p = 16 WHERE k = 5;
UPDATE part_t_2 SET p = 16 WHERE k = 5;
-- A row can't leave the leaf that the UPDATE names.
UPDATE part_t_1 SET p = 11 WHERE k = 1;
UPDATE part_t_1 SET p = 11 WHERE k = 999;
\echo rows: :ROW_COUNT
-- Through the root it moves, even though the UPDATE SETs no indexed column.
:explain UPDATE part_t SET p = 11 WHERE k = 1 AND p = 3;
UPDATE part_t SET p = 11 WHERE k = 1 AND p = 3;
-- One row stays and the next one moves.
UPDATE part_t SET p = p + 5 WHERE k IN (2, 3);
-- A foreign key references the row, although not a column that is SET.
UPDATE part_t SET p = 12 WHERE k = 4 AND p = 9;
SELECT tableoid::regclass, k, p, v, w FROM part_t ORDER BY k;
SELECT yb_index_check('part_t_1_v'::regclass);
SELECT yb_index_check('part_t_2_v'::regclass);

--
-- RLS: an UPDATE under a policy always reads the row first.
--
CREATE TABLE rls_t (k int PRIMARY KEY, v int);
INSERT INTO rls_t VALUES (1, 1);
ALTER TABLE rls_t ENABLE ROW LEVEL SECURITY;
CREATE POLICY rls_t_p ON rls_t USING (true) WITH CHECK (v > 0);
CREATE ROLE rls_t_user;
GRANT ALL ON rls_t TO rls_t_user;
SET ROLE rls_t_user;
:explain UPDATE rls_t SET v = 2 WHERE k = 1;
UPDATE rls_t SET v = -1 WHERE k = 999;
\echo rows: :ROW_COUNT
UPDATE rls_t SET v = -1 WHERE k = 1;
UPDATE rls_t SET v = 2 WHERE k = 1;
RESET ROLE;
SELECT * FROM rls_t ORDER BY k;
DROP TABLE rls_t;
DROP ROLE rls_t_user;

--
-- Views.  A view's check on an UPDATE that fixes only key columns already
-- held on the stored row, so the UPDATE keeps the path and skips it.
--
CREATE TABLE view_t (tenant int, id int, status text, note text,
					 PRIMARY KEY (tenant, id));
INSERT INTO view_t VALUES (42, 7, 'new', 'n');
CREATE VIEW view_t_42 WITH (check_option = cascaded) AS
	SELECT id, status, note FROM view_t WHERE tenant = 42;
:explain UPDATE view_t_42 SET status = 'a' WHERE id = 7;
UPDATE view_t_42 SET status = 'a' WHERE id = 7;
UPDATE view_t_42 SET status = 'a' WHERE id = 999;
\echo rows: :ROW_COUNT
-- RETURNING a column that is neither key nor SET (#37779).
UPDATE view_t_42 SET status = 'b' WHERE id = 7 RETURNING note;
-- A filter on another column reads first.
CREATE VIEW view_t_open WITH (check_option = local) AS
	SELECT * FROM view_t WHERE status <> 'closed';
:explain UPDATE view_t_open SET note = 'x' WHERE tenant = 42 AND id = 7;
UPDATE view_t_open SET status = 'closed' WHERE tenant = 42 AND id = 999;
\echo rows: :ROW_COUNT
UPDATE view_t_open SET status = 'closed' WHERE tenant = 42 AND id = 7;
SELECT * FROM view_t ORDER BY tenant, id;

--
-- A single-row INSERT through a view checks it before the write, so a
-- rejected row isn't kept (#40210).
--
CREATE TABLE ins_t (k int PRIMARY KEY, a int);
CREATE VIEW ins_v WITH (check_option = local) AS SELECT * FROM ins_t WHERE a > 0;
:explain INSERT INTO ins_v VALUES (1, -1);
INSERT INTO ins_v VALUES (1, -1);
SELECT * FROM ins_t ORDER BY k;
INSERT INTO ins_v VALUES (1, 1);
-- A duplicate key outside the view reports the view's error.
INSERT INTO ins_v VALUES (1, -1);
-- With ON CONFLICT, a conflicting row raises no view error, as in PostgreSQL.
INSERT INTO ins_v VALUES (1, -1) ON CONFLICT (k) DO NOTHING;
\echo rows: :ROW_COUNT
INSERT INTO ins_v VALUES (2, -1) ON CONFLICT (k) DO NOTHING;
SELECT * FROM ins_t ORDER BY k;
