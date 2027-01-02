# Reads through an index that was rebuilt together with its table by a
# concurrent TRUNCATE or ALTER TABLE rewrite, using a snapshot older than the
# rewrite.
#
# These commands are not MVCC-safe, in PG either: to such a snapshot the table
# appears empty. An index scan must return the same result as a sequential scan,
# rather than fail because the index is newer than the snapshot (GH #39226).
#
# A snapshot taken while the rewriting transaction runs may see rows the
# transaction has already written to the table but not to the index, so an index
# scan must fail for it rather than miss those rows.

setup
{
  CREATE TABLE anchor (k INT PRIMARY KEY);
  INSERT INTO anchor VALUES (1);
  CREATE TABLE t (k INT NOT NULL, v INT, w INT, CONSTRAINT t_v_key UNIQUE (v));
  INSERT INTO t SELECT i, i, i FROM generate_series(1, 10) i;
}

teardown
{
  DROP TABLE t, anchor;
}

session s1
step s1_begin       { BEGIN ISOLATION LEVEL REPEATABLE READ; }
# Takes the snapshot without touching t.
step s1_snapshot    { SELECT k FROM anchor; }
step s1_seqscan     { SET LOCAL enable_indexscan = off; SELECT k, v FROM t WHERE v = 5; RESET enable_indexscan; }
step s1_force_index { SET LOCAL enable_seqscan = off; }
step s1_explain     { EXPLAIN (COSTS OFF) SELECT k, v FROM t WHERE v = 5; }
step s1_indexscan   { SELECT k, v FROM t WHERE v = 5; }
# The error message contains hybrid times, so only report its SQLSTATE.
step s1_indexscan_too_old
{
  DO $$
  BEGIN
    PERFORM k FROM t WHERE w = 5;
    RAISE NOTICE 'index scan succeeded, found: %', FOUND;
  EXCEPTION WHEN SQLSTATE '72000' THEN
    RAISE NOTICE 'snapshot too old';
  END $$;
}
step s1_commit      { COMMIT; }

session s2
# Moves the rewrite out of the clock skew window of s1's snapshot, where rows it
# writes would cause a read restart error.
step s2_sleep       { SELECT pg_sleep(1); }
step s2_begin       { BEGIN; }
step s2_truncate    { TRUNCATE t; }
step s2_alter_type  { ALTER TABLE t ALTER COLUMN w TYPE BIGINT; }
step s2_add_pk      { ALTER TABLE t ADD PRIMARY KEY (k); }
step s2_insert      { INSERT INTO t VALUES (5, 5, 5); }
step s2_create_idx  { CREATE INDEX NONCONCURRENTLY t_w_idx ON t (w); }
step s2_commit      { COMMIT; }

# The reader waits for the TRUNCATE's lock.
permutation s1_begin s1_snapshot s1_force_index s2_sleep s2_begin s2_truncate(yb_never_waits) s1_indexscan s2_commit s1_explain s1_commit

# The rewrite commits before the reader gets to the table.
permutation s1_begin s1_snapshot s2_sleep s2_truncate(yb_never_waits) s1_seqscan s1_force_index s1_explain s1_indexscan s1_commit s1_indexscan
permutation s1_begin s1_snapshot s2_sleep s2_begin s2_truncate(yb_never_waits) s2_insert s2_commit s1_seqscan s1_force_index s1_explain s1_indexscan s1_commit s1_indexscan
permutation s1_begin s1_snapshot s2_sleep s2_alter_type(yb_never_waits) s1_seqscan s1_force_index s1_explain s1_indexscan s1_commit s1_indexscan
permutation s1_begin s1_snapshot s2_sleep s2_add_pk(yb_never_waits) s1_seqscan s1_force_index s1_explain s1_indexscan s1_commit s1_indexscan

# The snapshot is taken after the table's new rows are written and before the
# index on them is built.
permutation s2_begin s2_truncate(yb_never_waits) s2_insert s1_begin s1_snapshot s2_sleep s2_create_idx(yb_never_waits) s2_commit s1_force_index s1_indexscan_too_old s1_commit
