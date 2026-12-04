-- Copyright (c) YugabyteDB, Inc.

-- Whether the xCluster config was created without PITR snapshot schedules, in which case DR
-- failover uses on-demand snapshots. It used to be inferred from the config being in automatic DDL
-- mode and having no PITR config; keep that for the existing configs.
ALTER TABLE IF EXISTS xcluster_config
    ADD COLUMN IF NOT EXISTS skip_snapshot_schedules BOOLEAN DEFAULT FALSE NOT NULL;

UPDATE xcluster_config
SET skip_snapshot_schedules = TRUE
WHERE type = 'Db'
  AND automatic_ddl_mode = TRUE
  AND NOT EXISTS (
    SELECT 1 FROM xcluster_pitr WHERE xcluster_pitr.xcluster_uuid = xcluster_config.uuid);

-- The databases, per universe, whose PITR config was not created for DR and was deleted by the
-- xCluster config in order to recreate it. It is a json map of universe uuid to database names.
ALTER TABLE IF EXISTS xcluster_config
    ADD COLUMN IF NOT EXISTS externally_owned_pitr_dbs TEXT;
