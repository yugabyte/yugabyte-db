-- Copyright (c) YugabyteDB, Inc.

-- Whether the xCluster config was created without PITR snapshot schedules, in which case DR
-- failover uses on-demand snapshots. The existing configs are backfilled by
-- V487__Backfill_XCluster_Skip_Snapshot_Schedules.
ALTER TABLE IF EXISTS xcluster_config
    ADD COLUMN IF NOT EXISTS skip_snapshot_schedules BOOLEAN DEFAULT FALSE NOT NULL;

-- The databases, per universe, whose PITR config was not created for DR and was deleted by the
-- xCluster config in order to recreate it. It is a json map of universe uuid to database names.
ALTER TABLE IF EXISTS xcluster_config
    ADD COLUMN IF NOT EXISTS externally_owned_pitr_dbs TEXT;
