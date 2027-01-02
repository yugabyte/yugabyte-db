-- Copyright (c) YugabyteDB, Inc.

-- DB_YSQL_CONNECTION now also reads yb_node_internal_ysql_connect. Rule files are rewritten only
-- for definitions with config_written = false.
UPDATE alert_definition
SET config_written = false
WHERE configuration_uuid IN
  (SELECT uuid FROM alert_configuration WHERE template = 'DB_YSQL_CONNECTION');
