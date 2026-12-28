-- Update yb_xcluster_ddl_replication to version 1.1 if it is installed at 1.0.
-- 1.1 sets the extension's event triggers to ENABLE ALWAYS. No event triggers
-- fire during upgrade_ysql, and the extension's ProcessUtility hook allows the
-- statement on an xCluster target, so this is neither captured on an xCluster
-- source nor blocked on an xCluster target.
DO $$
BEGIN
    IF EXISTS (SELECT 1 FROM pg_catalog.pg_extension
               WHERE extname OPERATOR(pg_catalog.=) 'yb_xcluster_ddl_replication'
               AND extversion OPERATOR(pg_catalog.=) '1.0') THEN
        ALTER EXTENSION yb_xcluster_ddl_replication UPDATE TO '1.1';
    END IF;
END $$;
