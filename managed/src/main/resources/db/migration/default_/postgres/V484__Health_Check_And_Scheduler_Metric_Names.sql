-- Copyright (c) YugabyteDB, Inc.

-- Regenerate HEALTH_CHECK_NOT_RUNNING and YBA_SCHEDULER_NOT_RUNNING: the metrics they query now end
-- with their unit, _sec.
UPDATE alert_definition SET config_written = false WHERE configuration_uuid IN
(SELECT uuid from alert_configuration
 where template in ('HEALTH_CHECK_NOT_RUNNING', 'YBA_SCHEDULER_NOT_RUNNING'));
