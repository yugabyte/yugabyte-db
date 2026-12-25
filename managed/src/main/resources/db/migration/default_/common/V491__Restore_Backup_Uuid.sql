-- Copyright (c) YugabyteDB, Inc.

-- The backup a restore created through the v2 API restores, which the v2 restore list filters by.
-- Null for a restore created with a backup's storage locations, as v1 restores are.
ALTER TABLE restore ADD COLUMN IF NOT EXISTS backup_uuid UUID;
CREATE INDEX IF NOT EXISTS ix_restore_backup_uuid ON restore (backup_uuid);
