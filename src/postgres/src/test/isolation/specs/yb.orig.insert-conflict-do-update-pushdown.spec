# INSERT ... ON CONFLICT DO UPDATE statements that are eligible for
# conflict-resolution pushdown: one VALUES row, the primary key as arbiter, and
# a SET list that reads only EXCLUDED.  The schedule runs with and without
# pushdown against this one expected file, so both paths must give the same
# results.  s2 sets only val, so RETURNING shows which row version it updated.

setup
{
  CREATE TABLE upsert (key int PRIMARY KEY, val text, other text);
  INSERT INTO upsert VALUES (1, 'orig', 'orig');
}

teardown
{
  DROP TABLE upsert;
}

session s1
step rc1 { BEGIN ISOLATION LEVEL READ COMMITTED; }
step sr1 { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step update1 { UPDATE upsert SET val = 's1', other = 's1' WHERE key = 1; }
step delete1 { DELETE FROM upsert WHERE key = 1; }
step lock1 { SELECT * FROM upsert WHERE key = 1 FOR UPDATE; }
step upsert1 { INSERT INTO upsert VALUES (1, 's1', 's1') ON CONFLICT (key) DO UPDATE SET val = EXCLUDED.val RETURNING *; }
step c1 { COMMIT; }
step a1 { ROLLBACK; }

session s2
step rc2 { BEGIN ISOLATION LEVEL READ COMMITTED; }
step rr2 { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step sr2 { BEGIN ISOLATION LEVEL SERIALIZABLE; }
step read2 { SELECT * FROM upsert; }
step upsert2 { INSERT INTO upsert VALUES (1, 's2', 's2') ON CONFLICT (key) DO UPDATE SET val = EXCLUDED.val RETURNING *; }
# No BEGIN, so this runs in autocommit.
step upsert2ac { INSERT INTO upsert VALUES (1, 's2', 's2') ON CONFLICT (key) DO UPDATE SET val = EXCLUDED.val RETURNING *; }
step c2 { COMMIT; }
step select2 { SELECT * FROM upsert; }

# READ COMMITTED: s2 waits for s1's update, then updates the latest committed
# row version.
permutation rc1 update1 rc2 upsert2 c1 c2 select2
permutation rc1 update1 rc2 upsert2 a1 c2 select2

# READ COMMITTED: s2 waits for s1's delete, then inserts if the delete
# committed and updates if it rolled back.
permutation rc1 delete1 rc2 upsert2 c1 c2 select2
permutation rc1 delete1 rc2 upsert2 a1 c2 select2

# READ COMMITTED: a row lock held by s1 makes s2 wait.
permutation rc1 lock1 rc2 upsert2 c1 c2 select2

# Autocommit: s2's upsert waits for s1's update, then updates s1's version.
# YSQL can rerun an autocommit statement after a conflict, so the pushed-down
# request may be sent more than once.
permutation rc1 update1 upsert2ac c1 select2

# REPEATABLE READ: s2's snapshot is older than s1's committed change, so its
# upsert fails with a serialization error.  After the committed delete,
# PostgreSQL would insert instead.
permutation rr2 read2 rc1 update1 c1 upsert2 c2 select2
permutation rr2 read2 rc1 delete1 c1 upsert2 c2 select2

# SERIALIZABLE: s2 waits for s1's upsert of the same key, then updates the row
# s1 committed.
permutation sr1 upsert1 sr2 upsert2 c1 c2 select2
