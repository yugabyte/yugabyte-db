import { UniverseState } from '../../components/universes/helpers/universeHelpers';
import { getBrowserTimezoneOffset } from './DateUtils';

export const QueryApi = {
  YSQL: 'ysql',
  YCQL: 'ycql'
} as const;
export type QueryApi = (typeof QueryApi)[keyof typeof QueryApi];

export const YBTableRelationType = {
  SYSTEM_TABLE_RELATION: 'SYSTEM_TABLE_RELATION',
  USER_TABLE_RELATION: 'USER_TABLE_RELATION',
  INDEX_TABLE_RELATION: 'INDEX_TABLE_RELATION',
  MATVIEW_TABLE_RELATION: 'MATVIEW_TABLE_RELATION',
  COLOCATED_PARENT_TABLE_RELATION: 'COLOCATED_PARENT_TABLE_RELATION'
} as const;
export type YBTableRelationType = (typeof YBTableRelationType)[keyof typeof YBTableRelationType];

export const YBAHost = {
  GCP: 'gcp',
  AWS: 'aws',
  AZU: 'azu',
  SELF_HOSTED: 'selfHosted'
} as const;

export const UnavailableUniverseStates = [UniverseState.PAUSED, UniverseState.PENDING] as const;

/**
 * Values are mapped to the sort order strings from
 * react-boostrap-table ('asc', 'desc').
 */
export const SortOrder = {
  ASCENDING: 'asc',
  DESCENDING: 'desc'
} as const;
export type SortOrder = (typeof SortOrder)[keyof typeof SortOrder];

export const RuntimeConfigKey = {
  PROVIDER_REDESIGN_UI_FEATURE_FLAG: 'yb.ui.feature_flags.provider_redesign',
  EDIT_IN_USE_PROVIDER_UI_FEATURE_FLAG: 'yb.ui.feature_flags.edit_in_use_provider',
  XCLUSTER_TRANSACTIONAL_PITR_RETENTION_PERIOD:
    'yb.xcluster.transactional.pitr.default_retention_period',
  XCLUSTER_TRANSACTIONAL_ATOMICITY_FEATURE_FLAG: 'yb.xcluster.transactional.enabled',
  ENABLE_XCLUSTER_SKIP_BOOTSTRAPPING: 'yb.ui.xcluster.enable_skip_bootstrapping',
  DISASTER_RECOVERY_FEATURE_FLAG: 'yb.xcluster.dr.enabled',
  XCLUSTER_DB_SCOPED_CREATION_FEATURE_FLAG: 'yb.xcluster.db_scoped.creationEnabled',
  XCLUSTER_DB_SCOPED_AUTOMATIC_DDL_CREATION_FEATURE_FLAG:
    'yb.xcluster.db_scoped.automatic_ddl.creationEnabled',
  PERFORMANCE_ADVISOR_UI_FEATURE_FLAG: 'yb.ui.feature_flags.perf_advisor',
  GRANULAR_METRICS_FEATURE_FLAG: 'yb.ui.feature_flags.granular_metrics',
  IS_UNIVERSE_AUTH_ENFORCED: 'yb.universe.auth.is_enforced',
  USE_K8_CUSTOM_RESOURCES_FEATURE_FLAG: 'yb.use_k8s_custom_resources',
  IS_TAGS_ENFORCED: 'yb.universe.user_tags.is_enforced',
  DEFAULT_DEV_TAGS: 'yb.universe.user_tags.dev_tags',
  IS_GFLAG_MULTILINE_ENABLED: 'yb.ui.feature_flags.gflag_multiline_conf',
  ENABLE_NODE_AGENT: 'yb.node_agent.client.enabled',
  GFLAGS_ALLOW_DURING_PREFINALIZE: 'yb.gflags.allow_during_prefinalize',
  ENABLE_DEDICATED_NODES: 'yb.ui.enable_dedicated_nodes',
  GEO_PARTITIONING_UI_FEATURE_FLAG: 'yb.universe.geo_partitioning_enabled',
  ENABLE_PA_COLLECTOR: 'yb.ui.feature_flags.enable_pa_collector',
  ENABLE_PA_ONLINE_MODE: 'yb.ui.feature_flags.enable_pa_online_mode',
  // UNIVERSE_OVERVIEW_REDESIGN: 'yb.ui.feature_flags.universe_overview_redesign',
  UNIVERSE_OVERVIEW_REDESIGN: 'yb.ui.feature_flags.enable_new_universe_experience',
  AWS_COOLDOWN_HOURS: 'yb.aws.disk_resize_cooldown_hours',
  BLOCK_K8_OPERATOR: 'yb.kubernetes.operator.block_api_operator_owned_resources',
  BATCH_ROLLING_UPGRADE_FEATURE_FLAG: 'yb.task.upgrade.batch_roll_enabled',
  SKIP_VERSION_CHECKS: 'yb.skip_version_checks',
  UI_TAG_FILTER: 'yb.runtime_conf_ui.tag_filter',
  ENABLE_AUDIT_LOG: 'yb.universe.audit_logging_enabled',
  AWS_DEFAULT_VOLUME_SIZE: 'yb.aws.default_volume_size_gb',
  AWS_DEFAULT_STORAGE_TYPE: 'yb.aws.storage.default_storage_type',
  GCP_DEFAULT_VOLUME_SIZE: 'yb.gcp.default_volume_size_gb',
  GCP_DEFAULT_STORAGE_TYPE: 'yb.gcp.storage.default_storage_type',
  KUBERNETES_DEFAULT_VOLUME_SIZE: 'yb.kubernetes.default_volume_size_gb',
  AZURE_DEFAULT_VOLUME_SIZE: 'yb.azure.default_volume_size_gb',
  AZURE_DEFAULT_STORAGE_TYPE: 'yb.azure.storage.default_storage_type',
  AZURE_PREMIUM_V2_STORAGE_TYPE: 'yb.azure.show_premiumv2_storage_type',
  DOWNLOAD_METRICS_PDF: 'yb.ui.metrics.enable_download_pdf',
  ENABLE_METRICS_TZ: 'yb.ui.metrics.enable_timezone',
  ENABLE_AUTO_MASTER_FAILOVER: 'yb.auto_master_failover.enabled',
  ENABLE_ROLLBACK_SUPPORT: 'yb.upgrade.enable_rollback_support',
  PER_PROCESS_METRICS_FEATURE_FLAG: 'yb.ui.feature_flags.enable_per_process_metrics',
  ENABLE_CONNECTION_POOLING: 'yb.universe.allow_connection_pooling',
  ALLOW_MULTI_TENANCY_TEST_UI: 'yb.universe.allow_multi_tenancy_test_ui',
  USE_ANSIBLE_PROVISIONING: 'yb.node_agent.use_ansible_provisioning',
  RF_CHANGE_FEATURE_FLAG: 'yb.ui.feature_flags.enable_rf_change',
  NODE_AGENT_CLIENT_ENABLE: 'yb.node_agent.client.enabled',
  NODE_AGENT_ENABLER_SCAN_INTERVAL: 'yb.node_agent.enabler.scan_interval',
  HYPERDISKS_STORAGE_TYPE: 'yb.gcp.show_hyperdisks_storage_type',
  CIPHERTRUST_KMS_ENABLE: 'yb.kms.allow_ciphertrust',
  ENABLE_AUTO_NODE_AGENT_INSTALLATION: 'yb.node_agent.enabler.run_installer',
  LOKI_TELEMETRY_ALLOW: 'yb.telemetry.allow_loki',
  OTLP_TELEMETRY_ALLOW: 'yb.telemetry.allow_otlp',
  S3_TELEMETRY_ALLOW: 'yb.telemetry.allow_s3',
  ENABLE_EBS_VOLUME: 'yb.universe.allow_cloud_volume_encryption',
  CONTINUOUS_PLATFORM_BACKUPS_UI: 'yb.ui.feature_flags.continuous_platform_backups',
  METRICS_EXPORT_FEATURE_FLAG: 'yb.universe.metrics_export_enabled',
  ENABLE_V2_EDIT_UNIVERSE_UI: 'yb.ui.feature_flags.enable_new_universe_experience',
  ENABLE_NEW_UNIVERSE_EXPERIENCE_FOR_ALL_USERS:
    'yb.ui.enable_new_universe_experience_for_all_users',
  ENABLE_NEW_PERF_ADVISOR_UI: 'yb.ui.feature_flags.enable_new_perf_advisor_ui',
  ENABLE_NON_RESTART_GFLAG_UPGRADE_OPTION:
    'yb.ui.feature_flags.enable_non_restart_gflag_upgrade_option',
  ENABLE_AZ_OVERRIDES_K8S: 'yb.ui.feature_flags.enable_az_overrides_k8s',
  ENABLE_MULTI_PROVIDER_UI: 'yb.ui.feature_flags.enable_multi_provider_ui',
  ENABLE_CANARY_UPGRADE: 'yb.upgrade.enable_canary_upgrade',
  OCI_ALLOW_INPLACE_MARKETPLACE_BASED_IMAGE_UPGRADE:
    'yb.oci.allow_boot_volume_replace_for_marketplace_based_images',
  SKIP_XCLUSTER_SNAPSHOT_SCHEDULES: 'yb.xcluster.db_scoped.skip_snapshot_schedules',
  ENABLE_PRIMARY_RF_9: 'yb.universe.enable_primary_rf_9',
  ALLOW_YNP_MANAGED_PROVIDER_EDIT: 'yb.provider.allow_ynp_managed_provider_edit'
} as const;

/** Query param to open Edit Config after navigating to /admin/advanced/global-config. */
export const EDIT_RUNTIME_CONFIG_QUERY_PARAM = 'editRuntimeConfigKey';

/**
 * Toast notification duration in milliseconds.
 */
export const ToastNotificationDuration = {
  SHORT: 2000,
  DEFAULT: 6000,
  LONG: 8000
} as const;

export const CHART_RESIZE_DEBOUNCE = 100;

// Universe actions map to frozen state
export const UNIVERSE_ACTION_TO_FROZEN_TASK_MAP = {
  // Overview tab
  UPGRADE_SOFTWARE: 'SoftwareUpgrade_Universe',
  UPGRADE_DB_VERSION: 'SoftwareUpgrade_Universe',
  ROLLBACK_UPGRADE: 'RollbackUpgrade_Universe',
  UPGRADE_LINUX_VERSION: 'VMImageUpgrade_Universe',
  UPGRADE_VM_IMAGE: 'VMImageUpgrade_Universe',
  UPGRADE_TO_SYSTEMD: 'SystemdUpgrade_Universe',
  UPGRADE_THIRD_PARTY_SOFTWARE: 'ThirdpartySoftwareUpgrade_Universe',
  EDIT_UNIVERSE: 'Update_Universe',
  EDIT_FLAGS: 'GFlagsUpgrade_Universe',
  EDIT_YSQL_CONFIG: 'ConfigureDBApis_Universe',
  EDIT_YCQL_CONFIG: 'ConfigureDBApis_Universe',
  EDIT_KUBERNETES_OVERRIDES: 'KubernetesOverridesUpgrade_Universe',
  INITIATE_ROLLING_RESTART: 'RestartUniverse_Universe',
  ADD_RR: 'Create_Cluster',
  EDIT_RR: 'Update_Universe',
  SUPPORT_BUNDLES: 'CreateSupportBundle_Universe',
  PAUSE_UNIVERSE: 'Pause_Universe',
  DELETE_UNIVERSE: 'Delete_Universe',
  ENCRYPTION_AT_REST: 'EnableEncryptionAtRest_Universe',
  ENCRYPTION_IN_TRANSIT: 'TlsToggle_Universe',
  INSTALL_NODE_AGENT: 'Install_NodeAgent',
  REPROVISION_NODES_WITH_YNP: 'ProvisionUniverseNodes_Universe',
  UPDATE_NODE_AGENT: 'Update_NodeAgent',
  // Enable/Disable Advanced Observability re-register the universe, so they use the register id.
  REGISTER_UNIVERSE_TO_PERF_ADVISOR: 'RegisterWithPACollector_Universe',
  UNREGISTER_UNIVERSE_FROM_PERF_ADVISOR: 'UnregisterFromPACollector_Universe',

  // xCluster replication Tab - refer to the button where you can disable (check api is called from)
  CONFIGURE_REPLICATION: 'Create_XClusterConfig',
  RESTART_REPLICATION: 'Restart_XClusterConfig',
  EDIT_REPLICATION: 'Edit_XClusterConfig',
  DELETE_REPLICATION: 'Delete_XClusterConfig',
  SYNC_REPLICATION: 'Sync_XClusterConfig',

  // xCluster DR tab -
  // refer to the button where you can disable (Refer to api.ts for APIs like restartDrConfig, initiateFailover etc)
  CONFIGURE_DR: 'Create_DrConfig',
  DELETE_DR: 'Delete_DrConfig',
  SWITCHOVER_DR: 'Switchover_DrConfig',
  FAILOVER_DR: 'Failover_DrConfig',
  EDIT_DR: 'Edit_DrConfig',
  SYNC_DR: 'Sync_DrConfig',
  RESTART_DR: 'Restart_DrConfig',

  // Backups tab - Scheduled Backup policies -> BackupScheduleAPI.ts
  CREATE_SCHEDULED_POLICY: 'Create_Schedule',

  // Backups tab - PITR -> PitrAPI.ts
  ENABLE_PITR: 'CreatePitrConfig_Universe',
  DELETE_PITR: 'DeletePitrConfig_Universe',

  // Backups tab - Restore -> RestoreAPI.ts
  RESTORE_BACKUP: 'Restore_Backup',

  // Backups tab - Backups -> BackupAPI.ts
  CREATE_BACKUP: 'Create_Backup'
};

export const UNIVERSE_TASKS = {
  UPGRADE_SOFTWARE: 'UPGRADE_SOFTWARE',
  UPGRADE_DB_VERSION: 'UPGRADE_DB_VERSION',
  ROLLBACK_UPGRADE: 'ROLLBACK_UPGRADE',
  UPGRADE_LINUX_VERSION: 'UPGRADE_LINUX_VERSION',
  UPGRADE_VM_IMAGE: 'UPGRADE_VM_IMAGE',
  UPGRADE_TO_SYSTEMD: 'UPGRADE_TO_SYSTEMD',
  UPGRADE_THIRD_PARTY_SOFTWARE: 'UPGRADE_THIRD_PARTY_SOFTWARE',
  EDIT_UNIVERSE: 'EDIT_UNIVERSE',
  EDIT_FLAGS: 'EDIT_FLAGS',
  EDIT_YSQL_CONFIG: 'EDIT_YSQL_CONFIG',
  EDIT_YCQL_CONFIG: 'EDIT_YCQL_CONFIG',
  EDIT_KUBERNETES_OVERRIDES: 'EDIT_KUBERNETES_OVERRIDES',
  INITIATE_ROLLING_RESTART: 'INITIATE_ROLLING_RESTART',
  ADD_RR: 'ADD_RR',
  EDIT_RR: 'EDIT_RR',
  SUPPORT_BUNDLES: 'SUPPORT_BUNDLES',
  PAUSE_UNIVERSE: 'PAUSE_UNIVERSE',
  DELETE_UNIVERSE: 'DELETE_UNIVERSE',
  ENCRYPTION_AT_REST: 'ENCRYPTION_AT_REST',
  ENCRYPTION_IN_TRANSIT: 'ENCRYPTION_IN_TRANSIT',
  INSTALL_NODE_AGENT: 'INSTALL_NODE_AGENT',
  REPROVISION_NODES_WITH_YNP: 'REPROVISION_NODES_WITH_YNP',
  UPDATE_NODE_AGENT: 'UPDATE_NODE_AGENT',
  REGISTER_UNIVERSE_TO_PERF_ADVISOR: 'REGISTER_UNIVERSE_TO_PERF_ADVISOR',
  UNREGISTER_UNIVERSE_FROM_PERF_ADVISOR: 'UNREGISTER_UNIVERSE_FROM_PERF_ADVISOR',

  // xCluster replication actions
  CONFIGURE_REPLICATION: 'CONFIGURE_REPLICATION',
  RESTART_REPLICATION: 'RESTART_REPLICATION',
  EDIT_REPLICATION: 'EDIT_REPLICATION',
  DELETE_REPLICATION: 'DELETE_REPLICATION',
  SYNC_REPLICATION: 'SYNC_REPLICATION',

  // xCluster DR actions
  CONFIGURE_DR: 'CONFIGURE_DR',
  DELETE_DR: 'DELETE_DR',
  SWITCHOVER_DR: 'SWITCHOVER_DR',
  FAILOVER_DR: 'FAILOVER_DR',
  EDIT_DR: 'EDIT_DR',
  SYNC_DR: 'SYNC_DR',
  RESTART_DR: 'RESTART_DR',

  // Schedule Backups actions
  CREATE_SCHEDULED_POLICY: 'CREATE_SCHEDULED_POLICY',

  // PITR actions
  ENABLE_PITR: 'ENABLE_PITR',
  DELETE_PITR: 'DELETE_PITR',

  // Restore Backup actions
  RESTORE_BACKUP: 'RESTORE_BACKUP',

  // Backup actions
  CREATE_BACKUP: 'CREATE_BACKUP'
};

// Edit-style rollback tasks. When one fails it holds the universe lock, so it is the universe's
// `updatingTask`. Mirrors the backend's TaskRollbackModule.PLACEMENT_ROLLBACK_TASK_TYPES.
export const EDIT_ROLLBACK_TASK_TYPES = [
  'RollbackEditUniverse',
  'RollbackEditKubernetesUniverse',
  'RollbackAddNodeToUniverse',
  'RollbackResizeNode'
];

export const MIN_PG_SUPPORTED_PREVIEW_VERSION = '2.23.0.0-b416';
export const MIN_PG_SUPPORTED_STABLE_VERSION = '2024.1.0.0-b129';

export const CONNECTION_POOL_SUPPORTED_PREV_VERSION = '2.23.1.0-b75';
export const CONNECTION_POOL_SUPPORTED_STABLE_VERSION = '2024.1.0.0-b129';

export const GFLAG_GROUPS = {
  ENHANCED_POSTGRES_COMPATIBILITY: 'ENHANCED_POSTGRES_COMPATIBILITY'
};

export const DEFAULT_TIMEZONE = { value: 'Default', label: `${getBrowserTimezoneOffset()}` };

export const I18N_DURATION_KEY_PREFIX = 'common.duration';
export const I18N_ACCESSABILITY_ALT_TEXT_KEY_PREFIX = 'iconAltText';

// Legacy universe tab path; redirected to MONITORING_PATH.
export const PERF_ADVISOR_PATH = 'perfAdvisor';
export const MONITORING_PATH = 'monitoring';

export const PerfAdvisorModalIntention = {
  ENABLE_OR_DISABLE_PA_COLLECTOR: 'enableOrDisablePACollector',
  ENABLE_ADVANCED_OBSERVABILITY_ONLY: 'enableAdvancedObservabilityOnly',
  DISABLE_ADVANCED_OBSERVABILITY_ONLY: 'disableAdvancedObservabilityOnly'
};
