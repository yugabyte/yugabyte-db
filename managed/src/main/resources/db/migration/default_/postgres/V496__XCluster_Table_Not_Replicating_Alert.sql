-- Copyright (c) YugabyteDB, Inc.

-- xCluster tables that stay in a transitional status are not replicating, but their status is not
-- below 0, so the XCLUSTER_CONFIG_TABLE_BAD_STATE alert does not cover them.
insert into alert_configuration
  (uuid, customer_uuid, name, description, create_time, target_type, target, thresholds,
   threshold_unit, template, duration_sec, active, default_destination)
select
  gen_random_uuid(),
  uuid,
  'XCluster Tables Not Replicating',
  'XCluster table(s) have stayed in a status other than Running (UnableToFetch, Updating, '
    || 'Bootstrapping or Validated) while no xCluster task is running',
  current_timestamp,
  'UNIVERSE',
  '{"all":true}',
  '{"SEVERE":{"condition":"GREATER_THAN", "threshold":0.0}}',
  'COUNT',
  'XCLUSTER_TABLE_NOT_REPLICATING',
  3600,
  true,
  true
from customer;

select create_universe_alert_definitions('XCluster Tables Not Replicating');
