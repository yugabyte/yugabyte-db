# An online CREATE INDEX runs while a batched COPY is loading (GH #34963).
# The index build waits only for the transactions that hold locks when it
# looks, so it can move on at a batch commit of the COPY, while the COPY is
# still loading. Each later batch must then maintain the new index:
# yb_index_check must find every row of the table in it.
#
# The COPY loads 200 rows in batches of 10 and is stopped in its third batch
# by the same advisory lock gate as in yb.orig.batched_copy_concurrent_ddl.
# The COPY also runs ON_ERROR ignore over one bad row, whose NOTICE must be
# printed once, not once per batch.

setup
{
  CREATE FUNCTION copy_gate(k int) RETURNS bool LANGUAGE plpgsql AS $$
    BEGIN
      IF k = 25 THEN
        PERFORM pg_advisory_lock(1);
        PERFORM pg_advisory_unlock(1);
      END IF;
      RETURN true;
    END $$;
  CREATE TABLE t (k int PRIMARY KEY, b int, CONSTRAINT gate CHECK (copy_gate(k)));
  CREATE TABLE pt (k int PRIMARY KEY, b int, CONSTRAINT gate CHECK (copy_gate(k))) PARTITION BY HASH (k);
  CREATE TABLE pt0 PARTITION OF pt FOR VALUES WITH (MODULUS 2, REMAINDER 0);
  CREATE TABLE pt1 PARTITION OF pt FOR VALUES WITH (MODULUS 2, REMAINDER 1);
}

teardown
{
  DROP TABLE t; DROP TABLE pt; DROP FUNCTION copy_gate(int);
}

session s1
step s1_copy		{ COPY t FROM PROGRAM $$seq -f "%g,1" 1 100; echo x,1; seq -f "%g,1" 101 200$$ WITH (FORMAT csv, ROWS_PER_TRANSACTION 10, ON_ERROR ignore); }
step s1_copy_part	{ COPY pt FROM PROGRAM $$seq -f "%g,1" 1 100; echo x,1; seq -f "%g,1" 101 200$$ WITH (FORMAT csv, ROWS_PER_TRANSACTION 10, ON_ERROR ignore); }

session s2
step s2_index		{ CREATE INDEX t_b_idx ON t (b); }
step s2_index_part	{ CREATE INDEX pt_b_idx ON pt (b); }
step s2_check
{
  SELECT yb_index_check('t_b_idx'::regclass);
  /*+ IndexOnlyScan(t t_b_idx) */ SELECT count(*) FROM t WHERE b = 1;
}
step s2_check_part
{
  SELECT yb_index_check('pt0_b_idx'::regclass);
  SELECT yb_index_check('pt1_b_idx'::regclass);
  /*+ IndexOnlyScan(pt0 pt0_b_idx) IndexOnlyScan(pt1 pt1_b_idx) */ SELECT count(*) FROM pt WHERE b = 1;
}

session s3
step s3_lock		{ SELECT pg_advisory_lock(1); }
step s3_unlock		{ SELECT pg_advisory_unlock(1); }

permutation s3_lock s1_copy s2_index s3_unlock s2_check
permutation s3_lock s1_copy_part s2_index_part s3_unlock s2_check_part
