-- Copyright (c) YugabyteDB, Inc.

-- More than one yb-controller-server process runs on a node of the universe.
insert into alert_configuration
  (uuid, customer_uuid, name, description, create_time, target_type, target, thresholds,
   threshold_unit, template, duration_sec, active, default_destination)
select
  gen_random_uuid(),
  uuid,
  'Extra YB-Controller processes are running in the universe',
  'Found more than one yb-controller-server process running on a node',
  current_timestamp,
  'UNIVERSE',
  '{"all":true}',
  '{"SEVERE":{"condition":"GREATER_THAN", "threshold":0.0}}',
  'COUNT',
  'UNIVERSE_EXTRA_YB_CONTROLLERS_RUNNING',
  600,
  true,
  true
from customer;

select create_universe_alert_definitions(
  'Extra YB-Controller processes are running in the universe', 'VM');
