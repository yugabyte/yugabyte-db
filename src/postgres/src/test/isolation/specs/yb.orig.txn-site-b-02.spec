# Site-derived YSQL transaction tests, group B: row locks, wait policy, wait queue and FK checks
# (L-1..L-13). Each case was derived from a code site (the branch it must reach and the rule it
# checks are in its 'case:' / 'checks:' lines) and was validated on PostgreSQL 17 first; source
# B-02.spec. The expected output records today's YB behaviour, including known failures and
# deviations, which are marked with 'YB:' comments.
#
# Group B, sites L-4 (SERIALIZABLE row-mark pass-down to scans), L-5
# (YBGetDocDBWaitPolicy), L-6 (intent types per lock mode, colocated and
# hash-split read locks). Session a runs the statement under test; b is the
# other session. Range-sharded tables unless the case needs hash-split. The
# colocated table uses tablegroup tg_b on YB (created in the YB-only
# setup blocks below, since CREATE TABLEGROUP cannot run in a transaction block);
# both the tablegroup and SPLIT INTO are created through dynamic SQL only on YB.

# YB only: CREATE TABLEGROUP cannot run in a transaction block or function, so it gets
# its own setup blocks (remove these three blocks to run the spec on PostgreSQL).
setup { DROP TABLE IF EXISTS wc; }
setup { DROP TABLEGROUP IF EXISTS tg_b; }
setup { CREATE TABLEGROUP tg_b; }

setup
{
  DO $$ BEGIN PERFORM set_config('yb_use_hash_splitting_by_default', 'false', false); EXCEPTION WHEN undefined_object THEN NULL; END $$;
  DROP TABLE IF EXISTS t, t4, ta, tb, tu, wc, wh;
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t SELECT g, g * 10 FROM generate_series(1, 5) g;
  CREATE TABLE t4 (k int PRIMARY KEY, v int, w int);
  CREATE INDEX t4_v ON t4 (v) INCLUDE (w);
  CREATE INDEX t4_w ON t4 (w);
  INSERT INTO t4 SELECT g, g * 10, g * 100 FROM generate_series(1, 5) g;
  ANALYZE t4;
  CREATE TABLE ta (k int PRIMARY KEY, v int);
  CREATE TABLE tb (k int PRIMARY KEY, v int);
  INSERT INTO ta VALUES (1, 10), (2, 20);
  INSERT INTO tb VALUES (1, 10), (2, 20);
  CREATE TABLE tu (k int PRIMARY KEY, u int UNIQUE, v int);
  INSERT INTO tu VALUES (1, 10, 100), (2, 20, 200);
  DO $$ BEGIN
    IF version() LIKE '%-YB-%' THEN
      SET LOCAL client_min_messages = error;
      EXECUTE 'CREATE TABLE wc (k int PRIMARY KEY, g int) TABLEGROUP tg_b';
      EXECUTE 'CREATE TABLE wh (k int, g int, PRIMARY KEY (k HASH)) SPLIT INTO 3 TABLETS';
    ELSE
      CREATE TABLE wc (k int PRIMARY KEY, g int);
      CREATE TABLE wh (k int PRIMARY KEY, g int);
    END IF;
  END $$;
  INSERT INTO wc VALUES (10, 2), (11, 2);
  INSERT INTO wh SELECT g, 2 FROM generate_series(10, 19) g;
}

teardown
{
  DROP TABLE t, t4, ta, tb, tu, wc, wh;
}

session a
setup { RESET ALL; SET statement_timeout = '30s'; }
step a_idx   { SET enable_seqscan = off; SET enable_bitmapscan = off; }
step a_bm    { SET enable_seqscan = off; SET enable_indexscan = off; SET enable_indexonlyscan = off; SET enable_bitmapscan = on;
               DO $$ BEGIN PERFORM set_config('yb_enable_bitmapscan', 'on', false); EXCEPTION WHEN undefined_object THEN NULL; END $$; }
step a_seq   { SET enable_indexscan = off; SET enable_indexonlyscan = off; SET enable_bitmapscan = off; }
step a_b     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step a_bser  { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step a_ios   { SELECT v FROM t4 WHERE v = 10 FOR UPDATE; }
step a_bmu   { SELECT k, w FROM t4 WHERE w = 100 FOR UPDATE; }
step a_sequ  { SELECT k, w FROM t4 WHERE w = 100 FOR UPDATE; }
step a_join  { SELECT ta.k AS ak, tb.k AS bk FROM ta JOIN tb ON ta.k = tb.k WHERE ta.k = 1 FOR SHARE OF ta FOR UPDATE OF tb; }
step a_nw1   { SELECT * FROM t WHERE k = 1 FOR UPDATE NOWAIT; }
step a_sk12  { SELECT k FROM t WHERE k IN (1, 2) ORDER BY k FOR UPDATE SKIP LOCKED; }
step a_ks1   { SELECT * FROM t WHERE k = 1 FOR KEY SHARE; }
step a_sh1   { SELECT * FROM t WHERE k = 1 FOR SHARE; }
step a_nku1  { SELECT * FROM t WHERE k = 1 FOR NO KEY UPDATE; }
step a_u1    { SELECT * FROM t WHERE k = 1 FOR UPDATE; }
step a_ksu   { SELECT * FROM tu WHERE k = 1 FOR KEY SHARE; }
step a_cntc  { SELECT count(*) FROM wc WHERE g = 1; }
step a_insc  { INSERT INTO wc VALUES (1, 1); }
step a_cnth  { SELECT count(*) FROM wh WHERE g = 1; }
step a_insh  { INSERT INTO wh VALUES (1, 1); }
step a_c     { COMMIT; }
step a_showc { SELECT * FROM wc WHERE g = 1 ORDER BY k; }
step a_showh { SELECT * FROM wh WHERE g = 1 ORDER BY k; }

session b
setup { RESET ALL; SET statement_timeout = '30s'; }
step b_b     { BEGIN ISOLATION LEVEL READ COMMITTED; }
step b_bser  { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step b_t4u1  { SELECT k FROM t4 WHERE k = 1 FOR UPDATE; }
step b_t4s1  { SELECT k FROM t4 WHERE k = 1 FOR SHARE; }
step b_tbsh  { SELECT k FROM tb WHERE k = 1 FOR SHARE; }
step b_tash  { SELECT k FROM ta WHERE k = 1 FOR SHARE; }
step b_lk1   { SELECT k FROM t WHERE k = 1 FOR UPDATE; }
step b_upd1  { UPDATE t SET v = v + 1 WHERE k = 1; }
step b_ks1   { SELECT k FROM t WHERE k = 1 FOR KEY SHARE; }
step b_updu  { UPDATE tu SET u = u + 100 WHERE k = 1; }
step b_cntc  { SELECT count(*) FROM wc WHERE g = 1; }
step b_insc  { INSERT INTO wc VALUES (2, 1); }
step b_cnth  { SELECT count(*) FROM wh WHERE g = 1; }
step b_insh  { INSERT INTO wh VALUES (2, 1); }
step b_c     { COMMIT; }

# ---------------- L-4 ----------------

# case: id=L-4-1 kind=2 other=P5 own=O0 timing=T3 level=SER shape=include-index
# checks: LCK-1, SER-3  expect: a's FOR UPDATE (index on v INCLUDE w) waits for b's FOR UPDATE
# note: neither system picks an index-only scan for a FOR UPDATE query; this runs an index scan on t4_v
permutation a_idx b_b b_t4u1 a_bser a_ios b_c a_c
# case: id=L-4-1 kind=2 other=P5 own=O0 timing=T3 level=SER shape=include-index
# checks: LCK-1, SER-3  expect: a holds FOR UPDATE via t4_v; b's FOR SHARE waits until a commits
permutation a_idx a_bser a_ios b_b b_t4s1 a_c b_c

# case: id=L-4-2 kind=2 other=P5 own=O0 timing=T3 level=SER shape=non-unique-index
# checks: LCK-1, SER-3  expect: a's bitmap FOR UPDATE waits for b's FOR SHARE
# YB: known failure new; PostgreSQL 17 gives waits both ways; YB gives bitmap FOR UPDATE does not
#   wait for FOR SHARE; other FOR SHARE does not wait for it.
permutation a_bm b_b b_t4s1 a_bser a_bmu b_c a_c
# case: id=L-4-2 kind=2 other=P5 own=O0 timing=T3 level=SER shape=non-unique-index
# checks: LCK-1, SER-3  expect: a holds bitmap FOR UPDATE; b's FOR SHARE waits until a commits
# YB: known failure new; PostgreSQL 17 gives waits both ways; YB gives bitmap FOR UPDATE does not
#   wait for FOR SHARE; other FOR SHARE does not wait for it.
permutation a_bm a_bser a_bmu b_b b_t4s1 a_c b_c

# case: id=L-4-3 kind=2 other=P5 own=O0 timing=T3 level=SER shape=S1
# checks: LCK-1  expect: a's seq-scan FOR UPDATE waits for b's FOR UPDATE
permutation a_seq b_b b_t4u1 a_bser a_sequ b_c a_c
# case: id=L-4-3 kind=2 other=P5 own=O0 timing=T3 level=SER shape=S1
# checks: LCK-1  expect: a holds seq-scan FOR UPDATE; b's FOR SHARE waits until a commits
permutation a_seq a_bser a_sequ b_b b_t4s1 a_c b_c

# case: id=L-4-4 kind=2 other=P5 own=O0 timing=T3 level=SER shape=S1
# checks: LCK-1  expect: b's FOR SHARE on tb row 1 waits (a holds FOR UPDATE OF tb)
# YB: known failure #33411; PostgreSQL 17 gives FOR SHARE on ta does not wait; on tb waits; YB
#   gives FOR SHARE OF ta FOR UPDATE OF tb: other FOR SHARE on ta row waits (statement timeout); on
#   tb waits.
permutation a_bser a_join b_b b_tbsh a_c b_c
# case: id=L-4-4 kind=2 other=P5 own=O0 timing=T3 level=SER shape=S1
# checks: LCK-1  expect: b's FOR SHARE on ta row 1 does not wait (a holds only FOR SHARE OF ta)
# YB: known failure #33411; PostgreSQL 17 gives FOR SHARE on ta does not wait; on tb waits; YB
#   gives FOR SHARE OF ta FOR UPDATE OF tb: other FOR SHARE on ta row waits (statement timeout); on
#   tb waits.
permutation a_bser a_join b_b b_tash b_c a_c

# ---------------- L-5 ----------------

# case: id=L-5-1 kind=2 other=P5 own=O0 timing=T3 level=SER shape=S1
# checks: CON-5  expect: YB warning, waits, returns (1,10) (CON-5 SER deviation); PG17 55P03
# YB: deviation CON-5: PostgreSQL 17 gives 55P03; YB gives warning; waits; returns (1;10).
permutation b_b b_lk1 a_bser a_nw1 b_c a_c

# case: id=L-5-2 kind=2 other=P5 own=O0 timing=T3 level=SER shape=S1
# checks: CON-5  expect: YB warning, waits, returns 1 and 2 (deviation); PG17 returns 2
# YB: deviation CON-5: PostgreSQL 17 gives returns 2; YB gives warning; waits; returns 1 and 2.
permutation b_b b_lk1 a_bser a_sk12 b_c a_c

# case: id=L-5-3 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: CON-5, CON-10  expect: 55P03 at once while SER b holds the lock
# YB: known failure #34294; PostgreSQL 17 gives 55P03 at once; holder commits; YB gives RC NOWAIT
#   returns the row at once; SER holder's COMMIT fails 40001 (aborted).
permutation b_bser b_lk1 a_b a_nw1 a_c b_c

# ---------------- L-6 ----------------

# case: id=L-6-1 kind=2 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-2  expect: FOR KEY SHARE returns (1,10) at once
permutation b_b b_upd1 a_b a_ks1 a_c b_c

# case: id=L-6-2 kind=2 other=P3 own=O0 timing=T3 level=RC shape=secondary-unique
# checks: LCK-1, LCK-2  expect: FOR KEY SHARE waits; returns (1,110,100)
# YB: known failure #21019; PostgreSQL 17 gives waits; returns u=110; YB gives FOR KEY SHARE does
#   not wait; returns old u=10.
permutation b_b b_updu a_b a_ksu b_c a_c

# case: id=L-6-3 kind=2 other=P2 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-1  expect: FOR SHARE waits; returns (1,11)
permutation b_b b_upd1 a_b a_sh1 b_c a_c

# case: id=L-6-4 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-1  expect: FOR NO KEY UPDATE returns at once
permutation b_b b_ks1 a_b a_nku1 a_c b_c

# case: id=L-6-5 kind=2 other=P5 own=O0 timing=T3 level=RC shape=S1
# checks: LCK-1  expect: FOR UPDATE waits; returns (1,10)
permutation b_b b_ks1 a_b a_u1 b_c a_c

# case: id=L-6-6 kind=1 other=P1 own=O0 timing=T3 level=SER shape=S1
# settings: placement=colocated (tablegroup)
# checks: SER-1, SER-3  expect: write skew: never both inserts commit (one waits/40001/40P01)
permutation a_bser a_cntc b_bser b_cntc a_insc b_insc a_c b_c a_showc
# case: id=L-6-6 kind=1 other=P1 own=O0 timing=T3 level=SER shape=S1
# settings: placement=colocated (tablegroup)
# checks: SER-1, SER-3, DEV-3  expect: YB: b's RC insert of a matching row waits for a (lock-based SER); PG: no wait
permutation a_bser a_cntc b_b b_insc a_c b_c a_showc

# case: id=L-6-7 kind=1 other=P1 own=O0 timing=T3 level=SER shape=S1
# settings: placement=hash-split (3 tablets)
# checks: SER-1, SER-3  expect: write skew: never both inserts commit
permutation a_bser a_cnth b_bser b_cnth a_insh b_insh a_c b_c a_showh
# case: id=L-6-7 kind=1 other=P1 own=O0 timing=T3 level=SER shape=S1
# settings: placement=hash-split (3 tablets)
# checks: SER-1, SER-3, DEV-3  expect: YB: b's RC insert waits for a; PG: no wait
permutation a_bser a_cnth b_b b_insh a_c b_c a_showh
