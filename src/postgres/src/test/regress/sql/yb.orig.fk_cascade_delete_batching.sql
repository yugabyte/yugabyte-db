--
-- FK ON DELETE CASCADE batching (yb_fk_cascade_delete_batch_size)
--
-- Parent keys buffer per constraint; one batched DELETE per child fires at
-- end of statement. Covers single-column and composite FKs, the all-or-none
-- fallback, and rollback. Only counts are asserted for deterministic output.
--

-- ---------------------------------------------------------------------
-- Basic: a parent with two children -- batched delete removes all children.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_p (id int PRIMARY KEY);
CREATE TABLE fkcb_c1 (cid int PRIMARY KEY, pid int REFERENCES fkcb_p(id) ON DELETE CASCADE);
CREATE TABLE fkcb_c2 (cid int PRIMARY KEY, pid int REFERENCES fkcb_p(id) ON DELETE CASCADE);
CREATE INDEX ON fkcb_c1(pid);
CREATE INDEX ON fkcb_c2(pid);
INSERT INTO fkcb_p SELECT g FROM generate_series(1, 50) g;
INSERT INTO fkcb_c1 SELECT g, g FROM generate_series(1, 50) g;
INSERT INTO fkcb_c2 SELECT g, g FROM generate_series(1, 50) g;

SET yb_fk_cascade_delete_batch_size = 1024;
SET pg_stat_statements.track = 'all';
SELECT pg_stat_statements_reset() IS NOT NULL AS t;
DELETE FROM fkcb_p;
SELECT count(*) AS c1_remaining FROM fkcb_c1;
SELECT count(*) AS c2_remaining FROM fkcb_c2;
-- Direct proof that the batched cascade SPI ran: two child DELETEs, one call each.
SELECT count(*) AS batched_stmts, sum(calls) AS total_calls
  FROM pg_stat_statements
 WHERE query LIKE '%DELETE FROM ONLY%WHERE%OPERATOR(pg_catalog.=) ANY ($1)%';
RESET pg_stat_statements.track;
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Multi-level: grandchildren must cascade too (batched DELETE fires child
-- row triggers / nested cascades in their own query level).
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_gp (id int PRIMARY KEY);
CREATE TABLE fkcb_gc (cid int PRIMARY KEY, pid int REFERENCES fkcb_gp(id) ON DELETE CASCADE);
CREATE TABLE fkcb_ggc (gcid int PRIMARY KEY, cid int REFERENCES fkcb_gc(cid) ON DELETE CASCADE);
CREATE INDEX ON fkcb_gc(pid);
CREATE INDEX ON fkcb_ggc(cid);
INSERT INTO fkcb_gp SELECT g FROM generate_series(1, 20) g;
INSERT INTO fkcb_gc SELECT g, g FROM generate_series(1, 20) g;
INSERT INTO fkcb_ggc SELECT g, g FROM generate_series(1, 20) g;

SET yb_fk_cascade_delete_batch_size = 1024;
DELETE FROM fkcb_gp;
SELECT count(*) AS gc_remaining FROM fkcb_gc;
SELECT count(*) AS ggc_remaining FROM fkcb_ggc;
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Eager flush: batch size smaller than the number of cascaded rows forces
-- the buffer to flush mid-DELETE. Exercises the eager-flush code path
-- (attribute_time=false, InstrStart/Stop suppressed inside the trigger call).
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_pe (id int PRIMARY KEY);
CREATE TABLE fkcb_ce (cid int PRIMARY KEY, pid int REFERENCES fkcb_pe(id) ON DELETE CASCADE);
CREATE INDEX ON fkcb_ce(pid);
INSERT INTO fkcb_pe SELECT g FROM generate_series(1, 50) g;
INSERT INTO fkcb_ce SELECT g, g FROM generate_series(1, 50) g;

SET yb_fk_cascade_delete_batch_size = 10;
DELETE FROM fkcb_pe;
SELECT count(*) AS ce_remaining FROM fkcb_ce;
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Self-referential FK: recursive cascade collapses a chain and a tree.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_self (id int PRIMARY KEY,
                        parent_id int REFERENCES fkcb_self(id) ON DELETE CASCADE);
CREATE INDEX ON fkcb_self(parent_id);
-- chain 1<-2<-...<-30 ; tree root 100 -> 101..105 -> 106..125
INSERT INTO fkcb_self VALUES (1, NULL);
INSERT INTO fkcb_self SELECT g, g - 1 FROM generate_series(2, 30) g;
INSERT INTO fkcb_self VALUES (100, NULL);
INSERT INTO fkcb_self SELECT g, 100 FROM generate_series(101, 105) g;
INSERT INTO fkcb_self SELECT g, 101 + ((g - 106) % 5) FROM generate_series(106, 125) g;

SET yb_fk_cascade_delete_batch_size = 1024;
DELETE FROM fkcb_self WHERE id IN (1, 100);
SELECT count(*) AS self_remaining FROM fkcb_self;
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Composite-key FK: batched via a multi-column unnest join. Correctness holds
-- regardless of plan; the batched-vs-legacy speedup depends on batched nested
-- loop (on by default), which this test does not assert.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_pc (a int, b int, PRIMARY KEY (a, b));
CREATE TABLE fkcb_cc (cid int PRIMARY KEY, a int, b int,
                      FOREIGN KEY (a, b) REFERENCES fkcb_pc(a, b) ON DELETE CASCADE);
CREATE INDEX ON fkcb_cc(a, b);
INSERT INTO fkcb_pc SELECT g, g FROM generate_series(1, 20) g;
INSERT INTO fkcb_cc SELECT g, g, g FROM generate_series(1, 20) g;

SET yb_fk_cascade_delete_batch_size = 1024;
DELETE FROM fkcb_pc;
SELECT count(*) AS cc_remaining FROM fkcb_cc;
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Cross-type composite FK (int child columns -> bigint parent key): the
-- batched delete compares across the type boundary and must stay correct.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_pxt (a bigint, b bigint, PRIMARY KEY (a, b));
CREATE TABLE fkcb_cxt (cid int PRIMARY KEY, a int, b int,
                       FOREIGN KEY (a, b) REFERENCES fkcb_pxt(a, b) ON DELETE CASCADE);
CREATE INDEX ON fkcb_cxt(a, b);
INSERT INTO fkcb_pxt SELECT g, g FROM generate_series(1, 20) g;
INSERT INTO fkcb_cxt SELECT g, g, g FROM generate_series(1, 20) g;

SET yb_fk_cascade_delete_batch_size = 1024;
DELETE FROM fkcb_pxt WHERE a <= 12;
SELECT count(*) AS cxt_remaining FROM fkcb_cxt;   -- 8
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Composite FK, MATCH FULL: matching children cascade; a child with all-NULL
-- FK columns is exempt and must survive the parent delete.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_pmf (a int, b int, PRIMARY KEY (a, b));
CREATE TABLE fkcb_cmf (cid int PRIMARY KEY, a int, b int,
                       FOREIGN KEY (a, b) REFERENCES fkcb_pmf(a, b)
                               MATCH FULL ON DELETE CASCADE);
CREATE INDEX ON fkcb_cmf(a, b);
INSERT INTO fkcb_pmf SELECT g, g FROM generate_series(1, 10) g;
INSERT INTO fkcb_cmf SELECT g, g, g FROM generate_series(1, 10) g;
INSERT INTO fkcb_cmf VALUES (100, NULL, NULL);   -- all-NULL: exempt under MATCH FULL

SET yb_fk_cascade_delete_batch_size = 1024;
DELETE FROM fkcb_pmf;
SELECT count(*) AS cmf_remaining FROM fkcb_cmf;                -- 1 (the all-NULL row)
SELECT count(*) AS cmf_nullrow FROM fkcb_cmf WHERE cid = 100;  -- 1
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Composite self-referential FK: recursive cascade over a composite key.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_cself (grp int, id int, pgrp int, pid int,
                         PRIMARY KEY (grp, id),
                         FOREIGN KEY (pgrp, pid)
                             REFERENCES fkcb_cself(grp, id) ON DELETE CASCADE);
CREATE INDEX ON fkcb_cself(pgrp, pid);
-- chain within group 1: (1,1) <- (1,2) <- ... <- (1,20)
INSERT INTO fkcb_cself VALUES (1, 1, NULL, NULL);
INSERT INTO fkcb_cself SELECT 1, g, 1, g - 1 FROM generate_series(2, 20) g;

SET yb_fk_cascade_delete_batch_size = 1024;
DELETE FROM fkcb_cself WHERE grp = 1 AND id = 1;
SELECT count(*) AS cself_remaining FROM fkcb_cself;   -- 0
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Deferrable FK: must fall back (a deferred cascade fires at commit, after
-- the end-of-statement drain). Cascade still correct.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_pd (id int PRIMARY KEY);
CREATE TABLE fkcb_cd (cid int PRIMARY KEY,
                      pid int REFERENCES fkcb_pd(id) ON DELETE CASCADE
                              DEFERRABLE INITIALLY DEFERRED);
CREATE INDEX ON fkcb_cd(pid);
INSERT INTO fkcb_pd SELECT g FROM generate_series(1, 20) g;
INSERT INTO fkcb_cd SELECT g, g FROM generate_series(1, 20) g;

SET yb_fk_cascade_delete_batch_size = 1024;
DELETE FROM fkcb_pd;
SELECT count(*) AS cd_remaining FROM fkcb_cd;
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Rollback atomicity: the batched child DELETEs are provisional writes in the
-- same transaction, so ROLLBACK TO SAVEPOINT undoes a batched delete while a
-- later one commits.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_pr (id int PRIMARY KEY);
CREATE TABLE fkcb_cr (cid int PRIMARY KEY, pid int REFERENCES fkcb_pr(id) ON DELETE CASCADE);
CREATE INDEX ON fkcb_cr(pid);
INSERT INTO fkcb_pr SELECT g FROM generate_series(1, 20) g;
INSERT INTO fkcb_cr SELECT g, g FROM generate_series(1, 20) g;

SET yb_fk_cascade_delete_batch_size = 1024;
BEGIN;
SAVEPOINT sp1;
DELETE FROM fkcb_pr WHERE id <= 5;     -- rolled back
ROLLBACK TO SAVEPOINT sp1;
DELETE FROM fkcb_pr WHERE id > 15;     -- committed
COMMIT;
SELECT count(*) AS pr_remaining FROM fkcb_pr;   -- 1..15 survive => 15
SELECT count(*) AS cr_remaining FROM fkcb_cr;   -- children of 1..15 => 15
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Data-modifying CTE: WITH ... DELETE is one statement -> one drain.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_pcte (id int PRIMARY KEY, val int);
CREATE TABLE fkcb_ccte (cid int PRIMARY KEY, pid int REFERENCES fkcb_pcte(id) ON DELETE CASCADE);
CREATE INDEX ON fkcb_ccte(pid);
INSERT INTO fkcb_pcte SELECT g, g FROM generate_series(1, 30) g;
INSERT INTO fkcb_ccte SELECT g, g FROM generate_series(1, 30) g;

SET yb_fk_cascade_delete_batch_size = 1024;
WITH d AS (DELETE FROM fkcb_pcte WHERE val <= 20 RETURNING id)
SELECT count(*) AS cte_deleted FROM d;
SELECT count(*) AS pcte_remaining FROM fkcb_pcte;   -- 10
SELECT count(*) AS ccte_remaining FROM fkcb_ccte;   -- 10
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Abort recovery: an ERROR mid-flush (e.g. FK violation on a grandchild
-- with no cascade) must not leave batch state stuck. A follow-up cascade
-- DELETE in the SAME session must still batch and remove children;
-- otherwise child rows silently orphan.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_ar_p (id int PRIMARY KEY);
CREATE TABLE fkcb_ar_c (id int PRIMARY KEY, pid int REFERENCES fkcb_ar_p ON DELETE CASCADE);
CREATE TABLE fkcb_ar_blocker (id int PRIMARY KEY, cid int REFERENCES fkcb_ar_c);
CREATE INDEX ON fkcb_ar_c(pid);
INSERT INTO fkcb_ar_p SELECT g FROM generate_series(1, 10) g;
INSERT INTO fkcb_ar_c SELECT g, ((g-1)/2)+1 FROM generate_series(1, 20) g;
INSERT INTO fkcb_ar_blocker VALUES (1, 1);

SET yb_fk_cascade_delete_batch_size = 1024;
-- attempt 1 errors inside the batched flush (blocker refs child id=1)
DELETE FROM fkcb_ar_p;
DELETE FROM fkcb_ar_blocker;
-- attempt 2 must succeed and remove all children (proves the flag was reset)
DELETE FROM fkcb_ar_p;
SELECT count(*) AS ar_p_remaining FROM fkcb_ar_p;   -- 0
SELECT count(*) AS ar_c_remaining FROM fkcb_ar_c;   -- 0
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Savepoint + errored cascade: a cascade that errors inside a SAVEPOINT
-- must not leave buffered keys behind. After ROLLBACK TO, a follow-up
-- statement in the same outer transaction must batch and cascade normally.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_sv_p (id int PRIMARY KEY);
CREATE TABLE fkcb_sv_c (id int PRIMARY KEY, pid int REFERENCES fkcb_sv_p ON DELETE CASCADE);
CREATE TABLE fkcb_sv_blocker (id int PRIMARY KEY, cid int REFERENCES fkcb_sv_c);
CREATE INDEX ON fkcb_sv_c(pid);
INSERT INTO fkcb_sv_p SELECT g FROM generate_series(1, 10) g;
INSERT INTO fkcb_sv_c SELECT g, ((g-1)/2)+1 FROM generate_series(1, 20) g;
INSERT INTO fkcb_sv_blocker VALUES (1, 1);

SET yb_fk_cascade_delete_batch_size = 1024;
BEGIN;
SAVEPOINT sp1;
DELETE FROM fkcb_sv_p;         -- errors inside the savepoint
ROLLBACK TO SAVEPOINT sp1;
DELETE FROM fkcb_sv_blocker;   -- clean the blocker in outer txn
DELETE FROM fkcb_sv_p;         -- must succeed; must not crash
COMMIT;
SELECT count(*) AS sv_p_remaining FROM fkcb_sv_p;   -- 0
SELECT count(*) AS sv_c_remaining FROM fkcb_sv_c;   -- 0
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Semantic parity: BEFORE DELETE user trigger on a cascade child logs
-- deletion order.  Legacy and batched must produce identical logs — the
-- gate walk falls back for any subtree containing a user DELETE trigger.
-- If someone later removes the gate check, this test fails.
--
--   Sibling read (Case B):   BR on c1 reads count(c2).
--                            Legacy sees c2 shrinking (3,2,1); batching
--                            without the gate would see it constant.
--   Grandchild sibling (C):  BR on level-2 gA reads count(gB).
--                            Same shape at depth 2.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_gate_p  (id int PRIMARY KEY);
CREATE TABLE fkcb_gate_c1 (id int PRIMARY KEY, pid int REFERENCES fkcb_gate_p ON DELETE CASCADE);
CREATE TABLE fkcb_gate_c2 (id int PRIMARY KEY, pid int REFERENCES fkcb_gate_p ON DELETE CASCADE);
CREATE TABLE fkcb_gate_log (mode text, deleting_id int, siblings_seen int);

CREATE FUNCTION fkcb_gate_c1_br() RETURNS trigger AS $$
DECLARE m text;
BEGIN
  SHOW yb_fk_cascade_delete_batch_size INTO m;
  INSERT INTO fkcb_gate_log
    VALUES (m, OLD.id, (SELECT count(*) FROM fkcb_gate_c2));
  RETURN OLD;
END $$ LANGUAGE plpgsql;
CREATE TRIGGER fkcb_gate_c1_br BEFORE DELETE ON fkcb_gate_c1
  FOR EACH ROW EXECUTE FUNCTION fkcb_gate_c1_br();

INSERT INTO fkcb_gate_p  SELECT g FROM generate_series(1,3) g;
INSERT INTO fkcb_gate_c1 SELECT g, g FROM generate_series(1,3) g;
INSERT INTO fkcb_gate_c2 SELECT g, g FROM generate_series(1,3) g;

SET yb_fk_cascade_delete_batch_size = 0;
DELETE FROM fkcb_gate_p;

INSERT INTO fkcb_gate_p  SELECT g FROM generate_series(1,3) g;
INSERT INTO fkcb_gate_c1 SELECT g, g FROM generate_series(1,3) g;
INSERT INTO fkcb_gate_c2 SELECT g, g FROM generate_series(1,3) g;
SET yb_fk_cascade_delete_batch_size = 1024;
DELETE FROM fkcb_gate_p;

-- Legacy and batched must show identical shrinking counts (3,2,1 each).
SELECT mode, deleting_id, siblings_seen
FROM fkcb_gate_log ORDER BY mode, deleting_id;
RESET yb_fk_cascade_delete_batch_size;

-- Level-2 sibling: BR on gA reads gB.  Gate must fall back at the ROOT
-- (parent p) — if the walk stopped at direct children, gA's trigger
-- wouldn't be seen and batching would silently reorder writes.
CREATE TABLE fkcb_gate2_p  (id int PRIMARY KEY);
CREATE TABLE fkcb_gate2_a  (id int PRIMARY KEY, pid int REFERENCES fkcb_gate2_p ON DELETE CASCADE);
CREATE TABLE fkcb_gate2_b  (id int PRIMARY KEY, pid int REFERENCES fkcb_gate2_p ON DELETE CASCADE);
CREATE TABLE fkcb_gate2_gA (id int PRIMARY KEY, aid int REFERENCES fkcb_gate2_a ON DELETE CASCADE);
CREATE TABLE fkcb_gate2_gB (id int PRIMARY KEY, bid int REFERENCES fkcb_gate2_b ON DELETE CASCADE);
CREATE TABLE fkcb_gate2_log (mode text, deleting_id int, sibling_gB_count int);

CREATE FUNCTION fkcb_gate2_gA_br() RETURNS trigger AS $$
DECLARE m text;
BEGIN
  SHOW yb_fk_cascade_delete_batch_size INTO m;
  INSERT INTO fkcb_gate2_log
    VALUES (m, OLD.id, (SELECT count(*) FROM fkcb_gate2_gB));
  RETURN OLD;
END $$ LANGUAGE plpgsql;
CREATE TRIGGER fkcb_gate2_gA_br BEFORE DELETE ON fkcb_gate2_gA
  FOR EACH ROW EXECUTE FUNCTION fkcb_gate2_gA_br();

INSERT INTO fkcb_gate2_p  SELECT g FROM generate_series(1,3) g;
INSERT INTO fkcb_gate2_a  SELECT g, g FROM generate_series(1,3) g;
INSERT INTO fkcb_gate2_b  SELECT g, g FROM generate_series(1,3) g;
INSERT INTO fkcb_gate2_gA SELECT g, g FROM generate_series(1,3) g;
INSERT INTO fkcb_gate2_gB SELECT g, g FROM generate_series(1,3) g;

SET yb_fk_cascade_delete_batch_size = 0;
DELETE FROM fkcb_gate2_p;

INSERT INTO fkcb_gate2_p  SELECT g FROM generate_series(1,3) g;
INSERT INTO fkcb_gate2_a  SELECT g, g FROM generate_series(1,3) g;
INSERT INTO fkcb_gate2_b  SELECT g, g FROM generate_series(1,3) g;
INSERT INTO fkcb_gate2_gA SELECT g, g FROM generate_series(1,3) g;
INSERT INTO fkcb_gate2_gB SELECT g, g FROM generate_series(1,3) g;
SET yb_fk_cascade_delete_batch_size = 1024;
DELETE FROM fkcb_gate2_p;

SELECT mode, deleting_id, sibling_gB_count
FROM fkcb_gate2_log ORDER BY mode, deleting_id;
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- PL/pgSQL EXCEPTION block: the flush errors inside the block's
-- subtransaction, the handler swallows the error, and a retry in the same
-- transaction must cascade every child (no keys lost or replayed).
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_ex_p (id int PRIMARY KEY);
CREATE TABLE fkcb_ex_c (id int PRIMARY KEY, pid int REFERENCES fkcb_ex_p ON DELETE CASCADE);
CREATE TABLE fkcb_ex_blocker (id int PRIMARY KEY, cid int REFERENCES fkcb_ex_c);
CREATE INDEX ON fkcb_ex_c(pid);
INSERT INTO fkcb_ex_p SELECT g FROM generate_series(1, 10) g;
INSERT INTO fkcb_ex_c SELECT g, ((g-1)/2)+1 FROM generate_series(1, 20) g;
INSERT INTO fkcb_ex_blocker VALUES (1, 1);

CREATE FUNCTION fkcb_ex_try() RETURNS text AS $$
BEGIN
  DELETE FROM fkcb_ex_p;
  RETURN 'deleted';
EXCEPTION WHEN foreign_key_violation THEN
  RETURN 'caught';
END $$ LANGUAGE plpgsql;

SET yb_fk_cascade_delete_batch_size = 1024;
BEGIN;
SELECT fkcb_ex_try();          -- caught
SELECT count(*) AS ex_c_after_error FROM fkcb_ex_c;   -- 20
DELETE FROM fkcb_ex_blocker;
SELECT fkcb_ex_try();          -- deleted
COMMIT;
SELECT count(*) AS ex_p_remaining FROM fkcb_ex_p;   -- 0
SELECT count(*) AS ex_c_remaining FROM fkcb_ex_c;   -- 0
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Nested query level: a DELETE run from a function batches in the
-- function's own statement and is flushed before the function returns, so
-- the caller already sees the children gone.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_fn_p (id int PRIMARY KEY);
CREATE TABLE fkcb_fn_c (id int PRIMARY KEY, pid int REFERENCES fkcb_fn_p ON DELETE CASCADE);
CREATE TABLE fkcb_fn_gc (id int PRIMARY KEY, cid int REFERENCES fkcb_fn_c ON DELETE CASCADE);
CREATE INDEX ON fkcb_fn_c(pid);
CREATE INDEX ON fkcb_fn_gc(cid);
INSERT INTO fkcb_fn_p SELECT g FROM generate_series(1, 10) g;
INSERT INTO fkcb_fn_c SELECT g, ((g-1)/2)+1 FROM generate_series(1, 20) g;
INSERT INTO fkcb_fn_gc SELECT g, g FROM generate_series(1, 20) g;

CREATE FUNCTION fkcb_fn_delete(lim int) RETURNS bigint AS $$
BEGIN
  DELETE FROM fkcb_fn_p WHERE id <= lim;
  RETURN (SELECT count(*) FROM fkcb_fn_gc);
END $$ LANGUAGE plpgsql;

SET yb_fk_cascade_delete_batch_size = 1024;
SET pg_stat_statements.track = 'all';
SELECT pg_stat_statements_reset() IS NOT NULL AS t;
SELECT fkcb_fn_delete(6) AS gc_seen_inside;   -- 8
SELECT count(*) AS fn_c_remaining FROM fkcb_fn_c;     -- 8
SELECT count(*) AS fn_gc_remaining FROM fkcb_fn_gc;   -- 8
-- One batched DELETE per child table, one call each.
SELECT count(*) AS batched_stmts, sum(calls) AS total_calls
  FROM pg_stat_statements
 WHERE query LIKE '%DELETE FROM ONLY%fkcb_fn_%OPERATOR(pg_catalog.=) ANY ($1)%';
RESET pg_stat_statements.track;
RESET yb_fk_cascade_delete_batch_size;

-- ---------------------------------------------------------------------
-- Reference cycles must terminate: a row that references itself, a
-- two-row cycle, and a three-row cycle, with a normal and a size-1 batch.
-- Each flush only deletes rows that still exist, so the end-of-statement
-- flush loop stops once a cycle's rows are gone.
-- ---------------------------------------------------------------------
CREATE TABLE fkcb_cyc (id int PRIMARY KEY,
                       ref int REFERENCES fkcb_cyc(id) ON DELETE CASCADE);
CREATE INDEX ON fkcb_cyc(ref);
INSERT INTO fkcb_cyc VALUES (1, NULL), (2, NULL), (3, 2), (10, NULL), (11, 10), (12, 11);
UPDATE fkcb_cyc SET ref = 1 WHERE id = 1;    -- 1 -> 1
UPDATE fkcb_cyc SET ref = 3 WHERE id = 2;    -- 2 -> 3 -> 2
UPDATE fkcb_cyc SET ref = 12 WHERE id = 10;  -- 10 -> 12 -> 11 -> 10

SET statement_timeout = '30s';
SET yb_fk_cascade_delete_batch_size = 1024;
DELETE FROM fkcb_cyc WHERE id = 1;
DELETE FROM fkcb_cyc WHERE id = 2;
SET yb_fk_cascade_delete_batch_size = 1;
DELETE FROM fkcb_cyc WHERE id = 10;
SELECT count(*) AS cyc_remaining FROM fkcb_cyc;   -- 0
RESET yb_fk_cascade_delete_batch_size;
RESET statement_timeout;

-- ---------------------------------------------------------------------
-- Batched DELETE uses the constraint's operator, not the "=" search_path
-- finds.  fkcb_ops.= matches every row.
-- ---------------------------------------------------------------------
CREATE SCHEMA fkcb_ops;
CREATE FUNCTION fkcb_ops.always_true(int, int) RETURNS bool
    AS 'SELECT true' LANGUAGE sql IMMUTABLE;
CREATE OPERATOR fkcb_ops.= (LEFTARG = int, RIGHTARG = int,
                            FUNCTION = fkcb_ops.always_true);
CREATE TABLE fkcb_op_p (id int PRIMARY KEY, a int, b int, UNIQUE (a, b));
CREATE TABLE fkcb_op_c (id int PRIMARY KEY,
                        pid int REFERENCES fkcb_op_p(id) ON DELETE CASCADE);
CREATE TABLE fkcb_op_cc (id int PRIMARY KEY, a int, b int,
                         FOREIGN KEY (a, b) REFERENCES fkcb_op_p(a, b) ON DELETE CASCADE);
INSERT INTO fkcb_op_p VALUES (1, 1, 1), (2, 2, 2), (3, 3, 3);
INSERT INTO fkcb_op_c VALUES (10, 1), (20, 2), (30, 3);
INSERT INTO fkcb_op_cc VALUES (10, 1, 1), (20, 2, 2), (30, 3, 3);

SET search_path = fkcb_ops, public, pg_catalog;
SET yb_fk_cascade_delete_batch_size = 1024;
DELETE FROM fkcb_op_p WHERE id OPERATOR(pg_catalog.=) 1;
RESET yb_fk_cascade_delete_batch_size;
RESET search_path;
SELECT * FROM fkcb_op_c ORDER BY id;    -- 20, 30
SELECT * FROM fkcb_op_cc ORDER BY id;   -- 20, 30

-- Key types whose equality operator needs a cast or is polymorphic.
CREATE TYPE fkcb_ty_enum AS ENUM ('a', 'b', 'c');
CREATE TABLE fkcb_ty_p (e fkcb_ty_enum PRIMARY KEY, t text UNIQUE,
                        b bigint UNIQUE, n numeric UNIQUE);
CREATE TABLE fkcb_ty_ce (id int PRIMARY KEY,
                         e fkcb_ty_enum REFERENCES fkcb_ty_p(e) ON DELETE CASCADE);
CREATE TABLE fkcb_ty_ct (id int PRIMARY KEY,
                         t varchar REFERENCES fkcb_ty_p(t) ON DELETE CASCADE);
CREATE TABLE fkcb_ty_cb (id int PRIMARY KEY,
                         b int REFERENCES fkcb_ty_p(b) ON DELETE CASCADE);
CREATE TABLE fkcb_ty_cn (id int PRIMARY KEY,
                         n int REFERENCES fkcb_ty_p(n) ON DELETE CASCADE);
INSERT INTO fkcb_ty_p VALUES ('a', 'x', 1, 1), ('b', 'y', 2, 2), ('c', 'z', 3, 3);
INSERT INTO fkcb_ty_ce VALUES (1, 'a'), (2, 'b'), (3, 'c');
INSERT INTO fkcb_ty_ct VALUES (1, 'x'), (2, 'y'), (3, 'z');
INSERT INTO fkcb_ty_cb VALUES (1, 1), (2, 2), (3, 3);
INSERT INTO fkcb_ty_cn VALUES (1, 1), (2, 2), (3, 3);
SET yb_fk_cascade_delete_batch_size = 1024;
DELETE FROM fkcb_ty_p WHERE e = 'a';
RESET yb_fk_cascade_delete_batch_size;
SELECT (SELECT count(*) FROM fkcb_ty_ce) AS ce, (SELECT count(*) FROM fkcb_ty_ct) AS ct,
       (SELECT count(*) FROM fkcb_ty_cb) AS cb, (SELECT count(*) FROM fkcb_ty_cn) AS cn;   -- 2 each

-- cleanup
DROP TABLE fkcb_c1, fkcb_c2, fkcb_p CASCADE;
DROP TABLE fkcb_ggc, fkcb_gc, fkcb_gp CASCADE;
DROP TABLE fkcb_ce, fkcb_pe CASCADE;
DROP TABLE fkcb_self CASCADE;
DROP TABLE fkcb_cc, fkcb_pc CASCADE;
DROP TABLE fkcb_cxt, fkcb_pxt CASCADE;
DROP TABLE fkcb_cmf, fkcb_pmf CASCADE;
DROP TABLE fkcb_cself CASCADE;
DROP TABLE fkcb_cd, fkcb_pd CASCADE;
DROP TABLE fkcb_cr, fkcb_pr CASCADE;
DROP TABLE fkcb_ccte, fkcb_pcte CASCADE;
DROP TABLE fkcb_ar_blocker, fkcb_ar_c, fkcb_ar_p CASCADE;
DROP TABLE fkcb_sv_blocker, fkcb_sv_c, fkcb_sv_p CASCADE;
DROP TABLE fkcb_gate_c1, fkcb_gate_c2, fkcb_gate_p, fkcb_gate_log CASCADE;
DROP TABLE fkcb_gate2_gA, fkcb_gate2_gB, fkcb_gate2_a, fkcb_gate2_b, fkcb_gate2_p, fkcb_gate2_log CASCADE;
DROP TABLE fkcb_ex_blocker, fkcb_ex_c, fkcb_ex_p CASCADE;
DROP TABLE fkcb_fn_gc, fkcb_fn_c, fkcb_fn_p CASCADE;
DROP TABLE fkcb_cyc CASCADE;
DROP FUNCTION fkcb_gate_c1_br, fkcb_gate2_gA_br, fkcb_ex_try, fkcb_fn_delete;
DROP TABLE fkcb_op_cc, fkcb_op_c, fkcb_op_p CASCADE;
DROP SCHEMA fkcb_ops CASCADE;
DROP TABLE fkcb_ty_ce, fkcb_ty_ct, fkcb_ty_cb, fkcb_ty_cn, fkcb_ty_p CASCADE;
DROP TYPE fkcb_ty_enum;
