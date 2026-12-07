# NOWAIT fails the statement that uses it, and never aborts the transaction holding the lock,
# whatever the isolation levels of the two transactions.

setup
{
  CREATE TABLE test (k INT PRIMARY KEY, v INT);
  INSERT INTO test VALUES (1, 1);
  CREATE TABLE other (k INT PRIMARY KEY, v INT);
  INSERT INTO other VALUES (1, 1);
}

teardown
{
  DROP TABLE test, other;
}

session "s1"
step "s1_begin_rc"	{ BEGIN ISOLATION LEVEL READ COMMITTED; }
step "s1_begin_rr"	{ BEGIN ISOLATION LEVEL REPEATABLE READ; }
step "s1_begin_sr"	{ BEGIN ISOLATION LEVEL SERIALIZABLE; }
step "s1_update"	{ UPDATE test SET v = v + 1 WHERE k = 1; }
step "s1_lock"		{ SELECT * FROM test WHERE k = 1 FOR SHARE; }
step "s1_update_other"	{ UPDATE other SET v = v + 1 WHERE k = 1; }
step "s1_commit"	{ COMMIT; }
step "s1_select"	{ SELECT * FROM test; }

session "s2"
step "s2_begin_rc"	{ BEGIN ISOLATION LEVEL READ COMMITTED; }
step "s2_begin_rr"	{ BEGIN ISOLATION LEVEL REPEATABLE READ; }
step "s2_begin_sr"	{ BEGIN ISOLATION LEVEL SERIALIZABLE; }
step "s2_nowait"	{ SELECT * FROM test WHERE k = 1 FOR UPDATE NOWAIT; }
step "s2_nowait_join"
{
  SELECT * FROM test JOIN other USING (k) WHERE k = 1 FOR UPDATE OF test NOWAIT;
}
step "s2_rollback"	{ ROLLBACK; }

permutation "s1_begin_rc" "s2_begin_rc" "s1_update" "s2_nowait" "s1_commit" "s2_rollback" "s1_select"
permutation "s1_begin_rc" "s2_begin_rr" "s1_update" "s2_nowait" "s1_commit" "s2_rollback" "s1_select"
permutation "s1_begin_rc" "s2_begin_sr" "s1_update" "s2_nowait" "s1_commit" "s2_rollback" "s1_select"
permutation "s1_begin_rr" "s2_begin_rc" "s1_update" "s2_nowait" "s1_commit" "s2_rollback" "s1_select"
permutation "s1_begin_rr" "s2_begin_rr" "s1_update" "s2_nowait" "s1_commit" "s2_rollback" "s1_select"
permutation "s1_begin_rr" "s2_begin_sr" "s1_update" "s2_nowait" "s1_commit" "s2_rollback" "s1_select"
permutation "s1_begin_sr" "s2_begin_rc" "s1_update" "s2_nowait" "s1_commit" "s2_rollback" "s1_select"
permutation "s1_begin_sr" "s2_begin_rr" "s1_update" "s2_nowait" "s1_commit" "s2_rollback" "s1_select"
permutation "s1_begin_sr" "s2_begin_sr" "s1_update" "s2_nowait" "s1_commit" "s2_rollback" "s1_select"

# The lock holder only has an explicit row lock.
permutation "s1_begin_rr" "s2_begin_rc" "s1_lock" "s2_nowait" "s1_update" "s1_commit" "s2_rollback" "s1_select"
permutation "s1_begin_rr" "s2_begin_rr" "s1_lock" "s2_nowait" "s1_update" "s1_commit" "s2_rollback" "s1_select"
permutation "s1_begin_sr" "s2_begin_sr" "s1_lock" "s2_nowait" "s1_update" "s1_commit" "s2_rollback" "s1_select"

# NOWAIT applies only to the relation it is asked for. A serializable transaction also locks the
# rows it reads from the other relation, and waits for that lock.
permutation "s1_begin_rr" "s2_begin_sr" "s1_update_other" "s2_nowait_join" "s1_commit" "s2_rollback"
permutation "s1_begin_rr" "s2_begin_sr" "s1_update" "s2_nowait_join" "s1_commit" "s2_rollback"
