-- Copyright (c) YugabyteDB, Inc.

-- Follower lag of TServer tablet(s) grows at close to clock rate: the followers are stuck.
insert into alert_configuration
  (uuid, customer_uuid, name, description, create_time, target_type, target, thresholds,
   threshold_unit, template, duration_sec, active, default_destination)
select
  gen_random_uuid(),
  uuid,
  'TServer follower lag growing',
  'Follower lag of TServer tablet(s) grows at close to clock rate, so the followers get no '
    || 'updates from their leaders',
  current_timestamp,
  'UNIVERSE',
  '{"all":true}',
  '{"SEVERE":{"condition":"GREATER_THAN", "threshold":90.0}}',
  'PERCENT',
  'TSERVER_FOLLOWER_LAG',
  300,
  true,
  true
from customer;

select create_universe_alert_definitions('TServer follower lag growing');
