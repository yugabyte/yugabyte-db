# Continues yb.orig.fk-unique-index-lookup-fallback with other shapes of the
# referenced key: a two-column unique key, and the primary key, for which the
# check keeps locking the referenced row.

setup
{
  CREATE TABLE p_pk (id NUMERIC PRIMARY KEY, v INT);
  CREATE TABLE c_pk (id INT PRIMARY KEY, pid INT REFERENCES p_pk (id));
  INSERT INTO p_pk VALUES (500, 0);

  CREATE TABLE p2 (id INT PRIMARY KEY, a NUMERIC NOT NULL, b NUMERIC NOT NULL, UNIQUE (a, b));
  CREATE TABLE c2 (id INT PRIMARY KEY, a INT, b INT, FOREIGN KEY (a, b) REFERENCES p2 (a, b));
  INSERT INTO p2 VALUES (500, 5, 50);
}

teardown
{
  DROP TABLE c_pk, c2, p_pk, p2;
}

session "s1"
step "s1_rc"		{ BEGIN TRANSACTION ISOLATION LEVEL READ COMMITTED; }
step "s1_ins_pk"		{ INSERT INTO c_pk VALUES (1, 500); }
step "s1_ins2"		{ INSERT INTO c2 VALUES (1, 5, 50); }
step "s1_commit"		{ COMMIT; }
step "s1_orphans"
{
  SELECT 'c_pk' AS tbl, count(*) FROM c_pk k WHERE NOT EXISTS (SELECT 1 FROM p_pk WHERE p_pk.id = k.pid)
  UNION ALL
  SELECT 'c2', count(*) FROM c2 WHERE NOT EXISTS (SELECT 1 FROM p2 WHERE p2.a = c2.a AND p2.b = c2.b)
  ORDER BY 1;
}

session "s2"
step "s2_rc"		{ BEGIN TRANSACTION ISOLATION LEVEL READ COMMITTED; }
step "s2_upd_v_pk"		{ UPDATE p_pk SET v = 1 WHERE id = 500; }
step "s2_del_pk"		{ DELETE FROM p_pk WHERE id = 500; }
step "s2_upd2"		{ UPDATE p2 SET b = 51 WHERE id = 500; }
step "s2_commit"		{ COMMIT; }

# Two-column unique key.
permutation "s1_rc" "s2_rc" "s1_ins2" "s2_upd2" "s1_commit" "s2_commit" "s1_orphans"
permutation "s1_rc" "s2_rc" "s2_upd2" "s1_ins2" "s2_commit" "s1_commit" "s1_orphans"

# Reference to the primary key: the referenced row itself is locked.
permutation "s1_rc" "s2_rc" "s1_ins_pk" "s2_upd_v_pk" "s1_commit" "s2_commit" "s1_orphans"
permutation "s1_rc" "s2_rc" "s1_ins_pk" "s2_del_pk" "s1_commit" "s2_commit" "s1_orphans"
