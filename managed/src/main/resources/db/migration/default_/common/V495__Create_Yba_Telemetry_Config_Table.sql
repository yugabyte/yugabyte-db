-- Copyright (c) YugabyteDB, Inc.
-- What YBA exports about itself. At most one row.

CREATE TABLE IF NOT EXISTS yba_telemetry_config (
  id                   INTEGER NOT NULL,
  logs_export_config   JSON_ALIAS,
  CONSTRAINT pk_yba_telemetry_config PRIMARY KEY (id),
  CONSTRAINT ck_yba_telemetry_config_id CHECK (id = 1)
);
