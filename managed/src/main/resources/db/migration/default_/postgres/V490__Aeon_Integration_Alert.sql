-- Copyright (c) YugabyteDB, Inc.

-- Aeon Integration Error alert (PLATFORM): an Aeon integration has not been brought up to date
-- (keys minted or revoked, pushed to the collectors, or cleaned up after a delete) for 30 minutes.
INSERT INTO alert_configuration
  (uuid, customer_uuid, name, description, create_time, target_type, target, thresholds, threshold_unit, template, duration_sec, active, default_destination)
SELECT
  gen_random_uuid(),
  uuid,
  'Aeon Integration Error',
  'YugabyteDB Anywhere has not been able to bring a YugabyteDB Aeon integration up to date: mint or revoke its integration keys, give it to a Performance Advisor collector, or finish deleting it',
  current_timestamp,
  'PLATFORM',
  '{"all":true}',
  '{"SEVERE":{"condition":"LESS_THAN", "threshold":1.0}}',
  'STATUS',
  'AEON_INTEGRATION_ERROR',
  1800,
  true,
  true
FROM customer;

SELECT create_customer_alert_definitions('Aeon Integration Error', false);
