# Foreign keys that reference a unique column other than the primary key, with
# a referencing column of a type for which the check cannot use the batched
# lookup (int referencing numeric).
#
# A concurrent change of the referenced value must not leave a referencing row
# without its referenced row: one of the two transactions has to wait for the
# other and then fail, or, when a deferred check runs only after the change
# has committed, fail at commit without a wait. Changes that keep the
# referenced value must not wait.
#
# Every permutation ends with a count of the referencing rows that have no
# referenced row.
#
# The tables are created for every permutation, so other shapes of the
# referenced key are in yb.orig.fk-unique-index-lookup-fallback-keys and
# partitioned referenced tables in
# yb.orig.fk-unique-index-lookup-fallback-partitioned.

setup
{
  CREATE TABLE p (id INT PRIMARY KEY, u NUMERIC NOT NULL UNIQUE, v INT);
  CREATE TABLE c (id INT PRIMARY KEY, pu INT REFERENCES p (u));
  CREATE TABLE c_deferred (id INT PRIMARY KEY, pu INT REFERENCES p (u) DEFERRABLE INITIALLY DEFERRED);
  INSERT INTO p VALUES (500, 500, 0);
}

teardown
{
  DROP TABLE c, c_deferred, p;
}

session "s1"
step "s1_rc"		{ BEGIN TRANSACTION ISOLATION LEVEL READ COMMITTED; }
step "s1_rr"		{ BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ; }
step "s1_sr"		{ BEGIN TRANSACTION ISOLATION LEVEL SERIALIZABLE; }
step "s1_lock_off"		{ SET yb_fkey_check_lock_unique_index_entry = off; }
step "s1_ins"		{ INSERT INTO c VALUES (1, 500); }
step "s1_ins_deferred"	{ INSERT INTO c_deferred VALUES (1, 500); }
step "s1_commit"		{ COMMIT; }
step "s1_orphans"
{
  SELECT 'c' AS tbl, count(*) FROM c WHERE NOT EXISTS (SELECT 1 FROM p WHERE p.u = c.pu)
  UNION ALL
  SELECT 'c_deferred', count(*) FROM c_deferred d WHERE NOT EXISTS (SELECT 1 FROM p WHERE p.u = d.pu)
  ORDER BY 1;
}
teardown		{ RESET yb_fkey_check_lock_unique_index_entry; }

session "s2"
step "s2_rc"		{ BEGIN TRANSACTION ISOLATION LEVEL READ COMMITTED; }
step "s2_rr"		{ BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ; }
step "s2_sr"		{ BEGIN TRANSACTION ISOLATION LEVEL SERIALIZABLE; }
step "s2_upd_u"		{ UPDATE p SET u = 100500 WHERE id = 500; }
step "s2_upd_v"		{ UPDATE p SET v = 1 WHERE id = 500; }
step "s2_upd_id"		{ UPDATE p SET id = 100500 WHERE id = 500; }
step "s2_del"		{ DELETE FROM p WHERE id = 500; }
step "s2_ins"		{ INSERT INTO c VALUES (2, 500); }
step "s2_commit"		{ COMMIT; }

# Update of the referenced column. Referencing row inserted first: the update
# waits and then fails.
permutation "s1_rc" "s2_rc" "s1_ins" "s2_upd_u" "s1_commit" "s2_commit" "s1_orphans"
permutation "s1_rr" "s2_rr" "s1_ins" "s2_upd_u" "s1_commit" "s2_commit" "s1_orphans"
permutation "s1_sr" "s2_sr" "s1_ins" "s2_upd_u" "s1_commit" "s2_commit" "s1_orphans"

# Update of the referenced column first: the insert waits and then fails.
permutation "s1_rc" "s2_rc" "s2_upd_u" "s1_ins" "s2_commit" "s1_commit" "s1_orphans"
permutation "s1_rr" "s2_rr" "s2_upd_u" "s1_ins" "s2_commit" "s1_commit" "s1_orphans"
permutation "s1_sr" "s2_sr" "s2_upd_u" "s1_ins" "s2_commit" "s1_commit" "s1_orphans"

# Delete of the referenced row, in both orders.
permutation "s1_rc" "s2_rc" "s1_ins" "s2_del" "s1_commit" "s2_commit" "s1_orphans"
permutation "s1_rc" "s2_rc" "s2_del" "s1_ins" "s2_commit" "s1_commit" "s1_orphans"

# The referenced value stays: nothing waits.
permutation "s1_rc" "s2_rc" "s1_ins" "s2_upd_v" "s1_commit" "s2_commit" "s1_orphans"
permutation "s1_rc" "s2_rc" "s1_ins" "s2_upd_id" "s1_commit" "s2_commit" "s1_orphans"
permutation "s1_rc" "s2_rc" "s2_upd_id" "s1_ins" "s2_commit" "s1_commit" "s1_orphans"
permutation "s1_rc" "s2_rc" "s1_ins" "s2_ins" "s1_commit" "s2_commit" "s1_orphans"

# Deferred constraint: the check runs at commit.
permutation "s1_rc" "s2_rc" "s1_ins_deferred" "s2_upd_u" "s2_commit" "s1_commit" "s1_orphans"
permutation "s1_rc" "s2_rc" "s2_upd_u" "s1_ins_deferred" "s1_commit" "s2_commit" "s1_orphans"

# With yb_fkey_check_lock_unique_index_entry off, the referenced row is locked
# and not the unique index entry. Neither transaction waits and the
# referencing row is left without its referenced row.
permutation "s1_lock_off" "s1_rc" "s2_rc" "s1_ins" "s2_upd_u" "s1_commit" "s2_commit" "s1_orphans"
