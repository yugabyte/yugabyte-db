-- Set the yb_xcluster_ddl_replication extension's event triggers to ENABLE
-- ALWAYS in databases where the extension was installed before its script did
-- that, so they also fire when session_replication_role is replica.
-- ALTER EVENT TRIGGER fires no event triggers, so this is neither captured on
-- an xCluster source nor blocked on an xCluster target.
DO $$
DECLARE
    trig RECORD;
BEGIN
    FOR trig IN
        SELECT e.evtname
        FROM pg_catalog.pg_event_trigger e
        JOIN pg_catalog.pg_depend d
            ON d.classid = 'pg_catalog.pg_event_trigger'::pg_catalog.regclass
            AND d.objid = e.oid
            AND d.deptype = 'e'
        JOIN pg_catalog.pg_extension x ON x.oid = d.refobjid
        WHERE x.extname = 'yb_xcluster_ddl_replication'
            AND e.evtenabled <> 'A'
    LOOP
        EXECUTE pg_catalog.format('ALTER EVENT TRIGGER %I ENABLE ALWAYS', trig.evtname);
    END LOOP;
END $$;
