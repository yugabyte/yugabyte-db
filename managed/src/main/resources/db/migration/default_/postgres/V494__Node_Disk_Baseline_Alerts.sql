-- Copyright (c) YugabyteDB, Inc.

-- Node disk throughput held near the instance type's baseline
insert into alert_configuration
  (uuid, customer_uuid, name, description, create_time, target_type, target, thresholds, threshold_unit, template, duration_sec, active, default_destination)
select
  gen_random_uuid(),
  uuid,
  'DB node disk throughput at instance baseline',
  'Node disk read and write throughput, as a percentage of the instance type''s baseline disk throughput, is above threshold',
  current_timestamp,
  'UNIVERSE',
  '{"all":true}',
  '{"WARNING":{"condition":"GREATER_THAN", "threshold":90.0}}',
  'PERCENT',
  'NODE_DISK_THROUGHPUT_BASELINE',
  600,
  true,
  true
from customer;

select create_universe_alert_definitions('DB node disk throughput at instance baseline', 'VM');

-- Node disk IOPS held near the instance type's baseline
insert into alert_configuration
  (uuid, customer_uuid, name, description, create_time, target_type, target, thresholds, threshold_unit, template, duration_sec, active, default_destination)
select
  gen_random_uuid(),
  uuid,
  'DB node disk IOPS at instance baseline',
  'Node disk read and write IOPS, as a percentage of the instance type''s baseline disk IOPS, is above threshold',
  current_timestamp,
  'UNIVERSE',
  '{"all":true}',
  '{"WARNING":{"condition":"GREATER_THAN", "threshold":90.0}}',
  'PERCENT',
  'NODE_DISK_IOPS_BASELINE',
  600,
  true,
  true
from customer;

select create_universe_alert_definitions('DB node disk IOPS at instance baseline', 'VM');
