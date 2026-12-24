-- Copyright (c) YugabyteDB, Inc.

-- Available memory on a DB node stays low, ahead of the kernel OOM killer or earlyoom.
insert into alert_configuration
  (uuid, customer_uuid, name, description, create_time, target_type, target, thresholds,
   threshold_unit, template, duration_sec, active, default_destination)
select
  gen_random_uuid(),
  uuid,
  'DB node available memory low',
  'Available memory on a DB node stays below threshold, so the kernel OOM killer or earlyoom '
    || 'may soon kill DB processes',
  current_timestamp,
  'UNIVERSE',
  '{"all":true}',
  '{"WARNING":{"condition":"LESS_THAN","threshold":15.0},"SEVERE":{"condition":"LESS_THAN","threshold":7.0}}',
  'PERCENT',
  'NODE_MEMORY_AVAILABLE_LOW',
  120,
  true,
  true
from customer;

select create_universe_alert_definitions('DB node available memory low', 'VM');
