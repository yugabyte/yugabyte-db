# yb_index_check() racing a GRANT on the base table (GH #33467).
#
# yb_index_check() scans the base table through dummy index fields set on the
# table's relcache entry.  A concurrent GRANT invalidates that entry without
# waiting for the check's AccessShareLock, and the rebuild must keep the fields:
# losing them crashes the backend.

setup
{
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t SELECT i, i FROM generate_series(1, 5) i;

  -- The checker evaluates the index expression on each base table row, so this
  -- function can stop it mid-scan.  Each to_regtype() argument is new, so the
  -- lookup misses the catalog cache.  The miss locks a catalog, and that is what
  -- processes pending invalidations.
  CREATE FUNCTION f(i int) RETURNS int IMMUTABLE LANGUAGE plpgsql AS $$
  BEGIN
    PERFORM pg_advisory_xact_lock_shared(33467);
    PERFORM to_regtype('no_such_type_' || i);
    RETURN i;
  END $$;
  CREATE INDEX NONCONCURRENTLY t_f_idx ON t (f(v));
}

teardown
{
  DROP TABLE t;
  DROP FUNCTION f(int);
}

session s1
step s1_index_check	{ SELECT count(*) FROM yb_index_check('t_f_idx'::regclass); }

session s2
step s2_block		{ SELECT pg_advisory_lock(33467); }
step s2_grant		{ GRANT SELECT ON t TO PUBLIC; }
step s2_unblock		{ SELECT pg_advisory_unlock(33467); }

permutation s2_block s1_index_check s2_grant s2_unblock
