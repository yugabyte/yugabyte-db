# The FOR KEY SHARE lock that a foreign key check takes on the referenced row conflicts with a
# FOR UPDATE lock on that row and with its deletion.

setup
{
  CREATE TABLE parent (k INT PRIMARY KEY);
  CREATE TABLE child (k INT PRIMARY KEY, v INT REFERENCES parent (k) ON DELETE SET NULL);
  INSERT INTO parent VALUES (1);
}

teardown
{
  DROP TABLE child, parent;
}

session "s1"
step "s1_begin_rc"	{ BEGIN ISOLATION LEVEL READ COMMITTED; }
step "s1_begin_rr"	{ BEGIN ISOLATION LEVEL REPEATABLE READ; }
step "s1_begin_sr"	{ BEGIN ISOLATION LEVEL SERIALIZABLE; }
step "s1_lock_parent"	{ SELECT * FROM parent WHERE k = 1 FOR UPDATE; }
step "s1_insert_child"	{ INSERT INTO child VALUES (1, 1); }
step "s1_commit"	{ COMMIT; }
step "s1_select"	{ SELECT * FROM parent; SELECT * FROM child ORDER BY k; }

session "s2"
# The wait queues schedules set yb_max_query_layer_retries to 0. Without wait queues, the
# conflicting statement has to be retried until s1 commits.
setup			{ SET yb_max_query_layer_retries = 60; }
step "s2_insert_child"	{ INSERT INTO child VALUES (2, 1); }
step "s2_delete_parent"	{ DELETE FROM parent WHERE k = 1; }

# s2's foreign key check waits for s1's FOR UPDATE lock on the parent row.
permutation "s1_begin_rc" "s1_lock_parent" "s2_insert_child" "s1_commit" "s1_select"
permutation "s1_begin_rr" "s1_lock_parent" "s2_insert_child" "s1_commit" "s1_select"
permutation "s1_begin_sr" "s1_lock_parent" "s2_insert_child" "s1_commit" "s1_select"

# s2's delete of the parent row waits for the lock of s1's foreign key check, and then sees the
# row that s1 inserted.
permutation "s1_begin_rc" "s1_insert_child" "s2_delete_parent" "s1_commit" "s1_select"
permutation "s1_begin_rr" "s1_insert_child" "s2_delete_parent" "s1_commit" "s1_select"
permutation "s1_begin_sr" "s1_insert_child" "s2_delete_parent" "s1_commit" "s1_select"
