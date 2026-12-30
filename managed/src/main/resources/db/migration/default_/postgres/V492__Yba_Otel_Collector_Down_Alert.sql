-- Copyright (c) YugabyteDB, Inc.

-- YBA OTel Collector Down alert (PLATFORM): YBA expects the OpenTelemetry collector next to it to
-- run, but its Prometheus has not been able to scrape the collector for 10 minutes.
INSERT INTO alert_configuration
  (uuid, customer_uuid, name, description, create_time, target_type, target, thresholds, threshold_unit, template, duration_sec, active, default_destination)
SELECT
  gen_random_uuid(),
  uuid,
  'YBA OTel Collector Down',
  'The OpenTelemetry collector that runs next to YugabyteDB Anywhere is expected to run, to send YBA''s own metrics to YugabyteDB Aeon, but YBA''s Prometheus can''t scrape it',
  current_timestamp,
  'PLATFORM',
  '{"all":true}',
  '{"SEVERE":{"condition":"LESS_THAN", "threshold":1.0}}',
  'STATUS',
  'YBA_OTEL_COLLECTOR_DOWN',
  600,
  true,
  true
FROM customer;

SELECT create_customer_alert_definitions('YBA OTel Collector Down', false);
