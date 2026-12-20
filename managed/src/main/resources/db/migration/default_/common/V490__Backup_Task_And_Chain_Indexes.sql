-- Copyright (c) YugabyteDB, Inc.

-- The v2 backup list filters by task, and the backup lists read the chains of a page by
-- base_backup_uuid. Without these, each of those queries scans the backup table. The task index
-- isn't unique: a MultiTableBackup task can take several backups.
CREATE INDEX IF NOT EXISTS ix_backup_task_uuid_lookup ON backup (task_uuid);
CREATE INDEX IF NOT EXISTS ix_backup_base_backup_uuid ON backup (base_backup_uuid);
