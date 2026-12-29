# Table locks taken by a plain CREATE INDEX, which is an online build on an
# ordinary table but a nonconcurrent one on a partitioned table (GH#39036).
#   - On a partitioned table it must ask for ShareLock right away, as in PG.
#     It then holds nothing while it waits for a writer, and the writer can go
#     on to lock a partition.
#   - On an ordinary table it must ask for ShareUpdateExclusiveLock only.
#   - If the name moves from one kind of table to the other while it waits, it
#     must index the table that has the name in the end, the right way.

setup
{
  CREATE TABLE part (id int) PARTITION BY RANGE (id);
  CREATE TABLE part_1 PARTITION OF part FOR VALUES FROM (0) TO (1000);
  CREATE TABLE part_2 PARTITION OF part FOR VALUES FROM (1000) TO (2000);
  CREATE TABLE plain (id int);
  INSERT INTO part VALUES (1), (1001);
  INSERT INTO plain VALUES (1), (1001);
}

teardown
{
  DROP TABLE part, plain;
}

session s1
step s1_begin			{ BEGIN; }
step s1_insert_part		{ INSERT INTO part VALUES (2); }
step s1_lock_partition	{ LOCK TABLE part_2 IN SHARE MODE; }
step s1_lock_plain		{ LOCK TABLE plain IN SHARE UPDATE EXCLUSIVE MODE; }
step s1_swap_names
{
  ALTER TABLE part RENAME TO tmp;
  ALTER TABLE plain RENAME TO part;
  ALTER TABLE tmp RENAME TO plain;
}
step s1_commit			{ COMMIT; }

session s2
step s2_index_part		{ CREATE INDEX idx ON part (id); }
step s2_index_plain		{ CREATE INDEX idx ON plain (id); }
step s2_noop			{ ; }

session s3
setup					{ SET yb_locks_min_txn_age = 0; }
step s3_waiting_locks
{
  SELECT relation::regclass, mode FROM pg_locks
  WHERE NOT granted AND locktype = 'relation' ORDER BY 1, 2;
}
step s3_indexes
{
  SELECT indrelid::regclass, c.relkind AS table_kind, indisvalid
  FROM pg_index JOIN pg_class c ON c.oid = indrelid
  WHERE c.relname IN ('part', 'part_1', 'part_2', 'plain') ORDER BY c.relname;
}

# s2_noop makes the next s3 step wait for the CREATE INDEX that s1_commit
# unblocks, however slow.
permutation s1_begin s1_insert_part s2_index_part s1_lock_partition s1_commit s2_noop s3_indexes
permutation s1_begin s1_lock_plain s2_index_plain s3_waiting_locks s1_commit s2_noop s3_indexes
permutation s1_begin s1_swap_names s2_index_part s1_commit s2_noop s3_indexes
permutation s1_begin s1_swap_names s2_index_plain s1_commit s2_noop s3_indexes
