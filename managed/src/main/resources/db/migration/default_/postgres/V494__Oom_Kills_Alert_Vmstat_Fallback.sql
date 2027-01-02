-- Copyright (c) YugabyteDB, Inc.

-- NODE_OOM_KILLS now evaluates only VM universes.
-- This alert could never fire on Kubernetes universes. Its only source was yb_node_oom_kills_10min,
-- which the node health check doesn't collect on Kubernetes.
-- The new fallback to node_vmstat_oom_kill counts the whole host's kills,
-- so on Kubernetes it would include other pods.

-- Its definitions on Kubernetes universes are
-- deleted with their labels and alerts, and the alert config writer removes their rule files.
delete from alert_definition definition
  using alert_configuration configuration, alert_definition_label label, universe
  where definition.configuration_uuid = configuration.uuid
    and configuration.template = 'NODE_OOM_KILLS'
    and label.definition_uuid = definition.uuid
    and label.name = 'universe_uuid'
    and label.value = universe.universe_uuid::text
    and exists (
      select 1 from jsonb_array_elements(universe.universe_details_json::jsonb -> 'clusters') cluster
      where cluster -> 'userIntent' ->> 'providerType' = 'kubernetes');

-- Regenerate the rest: the query now falls back to node_vmstat_oom_kill.
UPDATE alert_definition SET config_written = false WHERE configuration_uuid IN
(SELECT uuid from alert_configuration where template = 'NODE_OOM_KILLS');
