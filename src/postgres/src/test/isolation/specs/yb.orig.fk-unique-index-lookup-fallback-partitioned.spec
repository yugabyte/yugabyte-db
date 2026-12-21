# Continues yb.orig.fk-unique-index-lookup-fallback with partitioned referenced
# tables.

setup
{
  CREATE TABLE pp (id INT, u NUMERIC NOT NULL UNIQUE) PARTITION BY RANGE (u);
  CREATE TABLE pp_1 PARTITION OF pp FOR VALUES FROM (0) TO (1000);
  CREATE TABLE pp_2 PARTITION OF pp FOR VALUES FROM (1000) TO (1000000);
  CREATE TABLE cp (id INT PRIMARY KEY, pu INT REFERENCES pp (u));
  INSERT INTO pp VALUES (500, 500);

  CREATE TABLE ps (a INT, u NUMERIC NOT NULL) PARTITION BY RANGE (a);
  CREATE TABLE ps_1 PARTITION OF ps FOR VALUES FROM (1) TO (10) PARTITION BY RANGE (u);
  CREATE TABLE ps_1_1 PARTITION OF ps_1 FOR VALUES FROM (0) TO (1000);
  CREATE TABLE ps_1_2 PARTITION OF ps_1 FOR VALUES FROM (1000) TO (1000000);
  CREATE UNIQUE INDEX ON ps_1 (u);
  CREATE TABLE cs (id INT PRIMARY KEY, pu INT REFERENCES ps_1 (u));
  INSERT INTO ps VALUES (5, 500);
}

teardown
{
  DROP TABLE cp, cs, pp, ps;
}

session "s1"
step "s1_rc"		{ BEGIN TRANSACTION ISOLATION LEVEL READ COMMITTED; }
step "s1_rr"		{ BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ; }
step "s1_read"		{ SELECT count(*) FROM cp; }
step "s1_insp"		{ INSERT INTO cp VALUES (1, 500); }
step "s1_insp_new"		{ INSERT INTO cp VALUES (1, 700); }
step "s1_inss"		{ INSERT INTO cs VALUES (1, 500); }
step "s1_commit"		{ COMMIT; }
step "s1_orphans"
{
  SELECT 'cp' AS tbl, count(*) FROM cp WHERE NOT EXISTS (SELECT 1 FROM pp WHERE pp.u = cp.pu)
  UNION ALL
  SELECT 'cs', count(*) FROM cs WHERE NOT EXISTS (SELECT 1 FROM ps WHERE ps.u = cs.pu)
  ORDER BY 1;
}

session "s2"
step "s2_rc"		{ BEGIN TRANSACTION ISOLATION LEVEL READ COMMITTED; }
step "s2_updp"		{ UPDATE pp SET u = 600 WHERE id = 500; }
step "s2_movep"		{ UPDATE pp SET u = 100500 WHERE id = 500; }
step "s2_insp_new"		{ INSERT INTO pp VALUES (700, 700); }
step "s2_upds"		{ UPDATE ps SET u = 600 WHERE a = 5; }
step "s2_commit"		{ COMMIT; }

# The referenced row stays in its partition, or moves to another one.
permutation "s1_rc" "s2_rc" "s1_insp" "s2_updp" "s1_commit" "s2_commit" "s1_orphans"
permutation "s1_rc" "s2_rc" "s2_updp" "s1_insp" "s2_commit" "s1_commit" "s1_orphans"
permutation "s1_rc" "s2_rc" "s1_insp" "s2_movep" "s1_commit" "s2_commit" "s1_orphans"
permutation "s1_rc" "s2_rc" "s2_movep" "s1_insp" "s2_commit" "s1_commit" "s1_orphans"

# REPEATABLE READ, with the referenced row committed after the referencing
# transaction took its snapshot. The check finds the row, as it looks for it
# with a new snapshot, but the lock is taken as of the transaction snapshot
# and conflicts with the newer row. The batched lookup behaves the same.
permutation "s1_rr" "s1_read" "s2_insp_new" "s1_insp_new" "s1_commit" "s1_orphans"

# Referenced table that is a partition and is partitioned itself. Its partition
# constraint, from the parent's partition key a, is on a column the foreign
# key does not reference.
permutation "s1_rc" "s2_rc" "s1_inss" "s2_upds" "s1_commit" "s2_commit" "s1_orphans"
permutation "s1_rc" "s2_rc" "s2_upds" "s1_inss" "s2_commit" "s1_commit" "s1_orphans"
