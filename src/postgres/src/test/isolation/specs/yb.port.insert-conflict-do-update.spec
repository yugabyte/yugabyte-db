# INSERT...ON CONFLICT DO UPDATE test
#
# This test tries to expose problems with the interaction between concurrent
# sessions.
# YB: the SET lists read only EXCLUDED, so the statements are eligible for
# conflict-resolution pushdown.  The other column shows which row version
# insert2 updated, since the SET list no longer appends to the old value.

setup
{
  CREATE TABLE upsert (key int primary key, val text, other text);  -- YB: other
}

teardown
{
  DROP TABLE upsert;
}

session s1
setup
{
  BEGIN ISOLATION LEVEL READ COMMITTED;
}
# YB: was VALUES(1, 'insert1') ... set val = upsert.val || ' updated by insert1'
step insert1 { INSERT INTO upsert(key, val, other) VALUES(1, 'insert1', 'insert1') ON CONFLICT (key) DO UPDATE set val = EXCLUDED.val; }
step c1 { COMMIT; }
step a1 { ABORT; }

session s2
setup
{
  BEGIN ISOLATION LEVEL READ COMMITTED;
}
# YB: was VALUES(1, 'insert2') ... set val = upsert.val || ' updated by insert2'
step insert2 { INSERT INTO upsert(key, val, other) VALUES(1, 'insert2', 'insert2') ON CONFLICT (key) DO UPDATE set val = EXCLUDED.val; }
step select2 { SELECT * FROM upsert; }
step c2 { COMMIT; }

# One session (session 2) block-waits on another (session 1) to determine if it
# should proceed with an insert or update.  Notably, this entails updating a
# tuple while there is no version of that tuple visible to the updating
# session's snapshot.  This is permitted only in READ COMMITTED mode.
permutation insert1 insert2 c1 select2 c2
permutation insert1 insert2 a1 select2 c2
