--
-- Test pg_stat backend functions.
--
-- Avoid outputting beid, pid, dbid, catalog_version since those can vary
-- between runs.
--
-- With Connection Manager, the output depends on yb.orig.pg_stat running
-- right before this test in yb_pg_stat_schedule: its test_db and colocated_db
-- sessions stay pooled and show up below with their last statement.  Changing
-- the database connections or the final statements in yb.orig.pg_stat
-- requires updating yb.orig.pg_stat_backend_1.out.
--

-- Test pg_stat_activity view.  Without Connection Manager, the four rows
-- correspond to checkpointer, this connection, the java test, and the ASH
-- collector.  With Connection Manager (yb.orig.pg_stat_backend_1.out), the
-- connections are yb-conn-mgr worker connections, and the output also has the
-- control connection and the idle pooled backends that yb.orig.pg_stat left
-- in test_db and colocated_db.  Those rows share usename, so datname and
-- backend_type break the ties.
SELECT datname, usename, state, query, backend_type,
       catalog_version IS NOT null AS has_catalog_snapshot
    FROM pg_stat_activity
    ORDER BY usename, datname, backend_type;

-- Test yb_pg_stat_get_backend_catalog_version.
-- beid depends on backend slot assignment order, so do not output it.
SELECT backend_type,
       yb_pg_stat_get_backend_catalog_version(beid) IS NOT NULL AS has_catalog_snapshot
FROM pg_stat_get_backend_idset() beid
JOIN pg_stat_activity s ON pg_stat_get_backend_pid(beid) = s.pid
ORDER BY backend_type, has_catalog_snapshot;

-- Test that yb_pg_stat_get_backend_catalog_version for this backend matches
-- yb_catalog_version.
SELECT backend_type,
       s.pid = pg_backend_pid() AS is_self,
       yb_catalog_version() - be_catalog_version AS catalog_version_diff
FROM pg_stat_get_backend_idset() AS beid
JOIN pg_stat_activity s ON pg_stat_get_backend_pid(beid) = s.pid
CROSS JOIN yb_pg_stat_get_backend_catalog_version(beid) AS be_catalog_version
WHERE be_catalog_version IS NOT NULL;

-- Test pg_stat_get_backend_dbid for backends with yugabyte database.  With
-- Connection Manager, this also includes its control connection.  beid
-- depends on backend slot assignment order, so do not output it.
SELECT backend_type,
       d.datname AS database_name
FROM pg_stat_get_backend_idset() AS beid
JOIN pg_database d ON pg_stat_get_backend_dbid(beid) = d.oid
JOIN pg_stat_activity s ON pg_stat_get_backend_pid(beid) = s.pid
WHERE d.datname = current_database()
ORDER BY backend_type;

-- Test pg_stat_get_backend_dbid for backends with postgres database after
-- switching current connection to postgres database.
\c postgres
SELECT backend_type,
       d.datname AS database_name
FROM pg_stat_get_backend_idset() AS beid
JOIN pg_database d ON pg_stat_get_backend_dbid(beid) = d.oid
JOIN pg_stat_activity s ON pg_stat_get_backend_pid(beid) = s.pid
WHERE d.datname = current_database()
ORDER BY backend_type;


-- Test yb_pg_stat_get_backend_catalog_version follows yb_catalog_version
-- during DDLs.
CREATE TABLE actual_expected (actual int, expected int);
ALTER TABLE actual_expected ADD UNIQUE (actual);
ALTER TABLE actual_expected ADD UNIQUE (expected);
INSERT INTO actual_expected
    SELECT catalog_version, yb_catalog_version()
    FROM pg_stat_get_backend_idset() beid,
         yb_pg_stat_get_backend_catalog_version(beid) catalog_version,
         pg_stat_get_backend_pid(beid) pid
    WHERE pid = pg_backend_pid();
CREATE TABLE tmp (i int);
DROP TABLE tmp;
INSERT INTO actual_expected
    SELECT catalog_version, yb_catalog_version()
    FROM pg_stat_get_backend_idset() beid,
         yb_pg_stat_get_backend_catalog_version(beid) catalog_version,
         pg_stat_get_backend_pid(beid) pid
    WHERE pid = pg_backend_pid();
SELECT actual = expected AS check FROM actual_expected;
