-- At COMMIT, a YSQL backend applies the invalidation messages of every
-- command in the transaction to its own caches.  Before #28008 it read them
-- back from the shared invalidation queue after the commit.
--
-- Inside the procedure, the INSERT after DROP COLUMN reloads t's DocDB table
-- entry.  With transactional DDL, the master raises t's schema version again
-- when the DDL transaction commits, so the INSERT after COMMIT must not use the
-- entry loaded before the commit.  TestPgRegressCatalogCachingTxnDdl pins that
-- mode.  The test asserts that every row commits.
CREATE TABLE t (a int PRIMARY KEY, b int, c int);
INSERT INTO t VALUES (1, 1, 1);

CREATE PROCEDURE write_after_ddl() LANGUAGE plpgsql AS $$
BEGIN
  ALTER TABLE t DROP COLUMN c;
  INSERT INTO t VALUES (2, 2);
  COMMIT;
  INSERT INTO t VALUES (3, 3);
END $$;

CALL write_after_ddl();
SELECT * FROM t ORDER BY a;
