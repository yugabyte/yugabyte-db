/*
 * Copyright 2022 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.common.config;

import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.common.LdapUtil.TlsProtocol;
import com.yugabyte.yw.common.YbaOidcCallbackUrlResolver.OidcCallbackMode;
import com.yugabyte.yw.common.config.ConfKeyInfo.ConfKeyTags;
import com.yugabyte.yw.forms.RuntimeConfigFormData.ScopedConfig.ScopeType;
import com.yugabyte.yw.models.Users.Role;
import java.time.Duration;
import java.util.List;
import org.apache.directory.api.ldap.model.message.SearchScope;

public class GlobalConfKeys extends RuntimeConfigKeysModule {

  public static final ConfKeyInfo<Integer> maxParallelNodeChecks =
      new ConfKeyInfo<>(
          "yb.health.max_num_parallel_node_checks",
          ScopeType.GLOBAL,
          "Max Number of Parallel Node Checks",
          "Number of parallel node checks, spawned as part of universes health check process",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> logScriptOutput =
      new ConfKeyInfo<>(
          "yb.ha.logScriptOutput",
          ScopeType.GLOBAL,
          "Log Script Output For YBA HA Feature",
          "To log backup restore script output for debugging issues",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> useKubectl =
      new ConfKeyInfo<>(
          "yb.use_kubectl",
          ScopeType.GLOBAL,
          "Use Kubectl",
          "Use java library instead of spinning up kubectl process.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  // TODO(): Add correct metadata
  public static final ConfKeyInfo<Boolean> useNewHelmNaming =
      new ConfKeyInfo<>(
          "yb.use_new_helm_naming",
          ScopeType.GLOBAL,
          "Use New Helm Naming",
          "TODO - Leave this for feature owners to fill in",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Boolean> usek8sCustomResources =
      new ConfKeyInfo<>(
          "yb.use_k8s_custom_resources",
          ScopeType.GLOBAL,
          "Specify custom CPU/memory values for k8s universes",
          "Use custom CPU/Memory for kubernetes nodes. Once enabled, shouldn't be disabled.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Boolean> useSingleZone =
      new ConfKeyInfo<>(
          "yb.use_single_zone",
          ScopeType.GLOBAL,
          "Use single zone node placement in case of create universe",
          "Use single zone node placement in case of create universe",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Boolean> useOauth =
      new ConfKeyInfo<>(
          "yb.security.use_oauth",
          ScopeType.GLOBAL,
          "Use OAUTH",
          "Hidden because this key has dedicated UI",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> ybSecurityType =
      new ConfKeyInfo<>(
          "yb.security.type",
          ScopeType.GLOBAL,
          "YB Security Type",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> displayJWTToken =
      new ConfKeyInfo<>(
          "yb.security.showJWTInfoOnLogin",
          ScopeType.GLOBAL,
          "Display JWT Token on Login Screen",
          "Display JWT Token on Login Screen",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<OidcCallbackMode> oidcCallbackMode =
      new ConfKeyInfo<>(
          "yb.security.oidc_callback_mode",
          ScopeType.GLOBAL,
          "OIDC Callback Mode",
          "Controls whether OIDC callback URLs use the default query parameter style or path"
              + " parameter style. Possible values are: query, path.",
          ConfDataType.OidcCallbackModeEnum,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> ybClientID =
      new ConfKeyInfo<>(
          "yb.security.clientID",
          ScopeType.GLOBAL,
          "YB Client ID",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> ybSecuritySecret =
      new ConfKeyInfo<>(
          "yb.security.secret",
          ScopeType.GLOBAL,
          "YB Security Secret",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> discoveryURI =
      new ConfKeyInfo<>(
          "yb.security.discoveryURI",
          ScopeType.GLOBAL,
          "Discovery URI",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> oidcProviderMetadata =
      new ConfKeyInfo<>(
          "yb.security.oidcProviderMetadata",
          ScopeType.GLOBAL,
          "Provider Metadata from discoveryURI",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> oidcScope =
      new ConfKeyInfo<>(
          "yb.security.oidcScope",
          ScopeType.GLOBAL,
          "OIDC Scope",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> oidcEmailAttribute =
      new ConfKeyInfo<>(
          "yb.security.oidcEmailAttribute",
          ScopeType.GLOBAL,
          "OIDC Email Attribute",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> ssh2Enabled =
      new ConfKeyInfo<>(
          "yb.security.ssh2_enabled",
          ScopeType.GLOBAL,
          "Enable SSH2",
          "Flag for enabling ssh2 on YBA",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableCustomHooks =
      new ConfKeyInfo<>(
          "yb.security.custom_hooks.enable_custom_hooks",
          ScopeType.GLOBAL,
          "Enable Custom Hooks",
          "Flag for enabling custom hooks on YBA",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableSudo =
      new ConfKeyInfo<>(
          "yb.security.custom_hooks.enable_sudo",
          ScopeType.GLOBAL,
          "Enable SUDO",
          "Flag for enabling sudo access while running custom hooks",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enabledApiTriggerHooks =
      new ConfKeyInfo<>(
          "yb.security.custom_hooks.enable_api_triggered_hooks",
          ScopeType.GLOBAL,
          "Enable API Triggered Hooks",
          "Flag for enabling API Triggered Hooks on YBA",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> disableXxHashChecksum =
      new ConfKeyInfo<>(
          "yb.backup.disable_xxhash_checksum",
          ScopeType.GLOBAL,
          "Disable XX Hash Checksum",
          "Flag for disabling xxhsum based checksums for computing the backup",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  // TODO(): Add correct metadata
  public static final ConfKeyInfo<Boolean> auditVerifyLogging =
      new ConfKeyInfo<>(
          "yb.audit.log.verifyLogging",
          ScopeType.GLOBAL,
          "Audit Verify Logging",
          "TODO - Leave this for feature owners to fill in",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  // TODO(): Add correct metadata
  public static final ConfKeyInfo<Boolean> auditOutputToStdout =
      new ConfKeyInfo<>(
          "yb.audit.log.outputToStdout",
          ScopeType.GLOBAL,
          "Audit Log Output to Stdout",
          "TODO - Leave this for feature owners to fill in",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  // TODO(): Add correct metadata
  public static final ConfKeyInfo<Boolean> auditOutputToFile =
      new ConfKeyInfo<>(
          "yb.audit.log.outputToFile",
          ScopeType.GLOBAL,
          "Audit Log Output to File",
          "TODO - Leave this for feature owners to fill in",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  // TODO(): Add correct metadata
  public static final ConfKeyInfo<String> auditRolloverPattern =
      new ConfKeyInfo<>(
          "yb.audit.log.rolloverPattern",
          ScopeType.GLOBAL,
          "Audit Log Rollover Pattern",
          "TODO - Leave this for feature owners to fill in",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  // TODO(): Add correct metadata
  public static final ConfKeyInfo<String> auditMaxHistory =
      new ConfKeyInfo<>(
          "yb.audit.log.maxHistory",
          ScopeType.GLOBAL,
          "Audit Log Max History",
          "TODO - Leave this for feature owners to fill in",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> auditLogFileNamePrefix =
      new ConfKeyInfo<>(
          "yb.audit.log.fileNamePrefix",
          ScopeType.GLOBAL,
          "Audit Log File Name Prefix",
          "Flag to set a custom prefix for the audit log files. "
              + "Can only be set through audit_logging_config API.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> supportBundleK8sEnabled =
      new ConfKeyInfo<>(
          "yb.support_bundle.k8s_enabled",
          ScopeType.GLOBAL,
          "Enable K8s Support Bundle",
          "This config lets you enable support bundle creation on k8s universes.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> supportBundleOnPremEnabled =
      new ConfKeyInfo<>(
          "yb.support_bundle.onprem_enabled",
          ScopeType.GLOBAL,
          "Enable On Prem Support Bundle",
          "This config lets you enable support bundle creation for onprem universes.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> supportBundleAllowCoresCollection =
      new ConfKeyInfo<>(
          "yb.support_bundle.allow_cores_collection",
          ScopeType.GLOBAL,
          "Allow collection of cores in Support Bundle",
          "This global config allows you to disable collection of cores in support bundle, even if"
              + " it is passed as a component while creating.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> supportBundleUiV2Enabled =
      new ConfKeyInfo<>(
          "yb.support_bundle.ui_v2_enabled",
          ScopeType.GLOBAL,
          "Enable Support Bundle V2 API in UI",
          "When true, the YBA UI uses the v2 support bundle API (support_bundle_v2 table)."
              + " When false, the UI continues to use the v1 support bundle API. V1 and v2"
              + " bundles are stored separately; toggling this flag switches which bundles"
              + " appear in the UI list.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> supportBundleRedesignEnabled =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.support_bundle_redesign",
          ScopeType.GLOBAL,
          "Enable the Redesigned Support Bundle UI",
          "Temporary flag for developing the redesigned support bundle UI. The UI shows it only"
              + " when yb.support_bundle.ui_v2_enabled is also true. To be removed when the"
              + " redesign ships behind yb.support_bundle.ui_v2_enabled alone.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL, ConfKeyTags.FEATURE_FLAG));
  public static final ConfKeyInfo<List> supportBundleExtraYbAdminCommands =
      new ConfKeyInfo<>(
          "yb.support_bundle.extra_yb_admin_commands",
          ScopeType.GLOBAL,
          "Additional yb-admin commands allowed in Support Bundle",
          "Support bundles only run yb-admin commands from a built-in read-only allow list. This"
              + " config adds command names to that list. Only add commands that do not modify"
              + " cluster state. Ex: [\"list_tables\",\"get_universe_config\"]",
          ConfDataType.StringListType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> supportBundleNodeCheckTimeoutSec =
      new ConfKeyInfo<>(
          "yb.support_bundle.node_check_timeout_sec",
          ScopeType.GLOBAL,
          "Node reachable check timeout in Support Bundle",
          "This global config is a timeout after which the node is deemed unreachable when creating"
              + " a support bundle.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> supportBundleEstimateScriptTimeout =
      new ConfKeyInfo<>(
          "yb.support_bundle.estimate_script_timeout",
          ScopeType.GLOBAL,
          "Support bundle size estimate script timeout",
          "Longest each support bundle size estimate script runs, on a node or the YBA host. A"
              + " script still running then is stopped and its component counts as 0. Default: 2"
              + " minutes.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> supportBundleCgroupEnabled =
      new ConfKeyInfo<>(
          "yb.support_bundle.cgroup.enabled",
          ScopeType.GLOBAL,
          "Apply resource limits to support bundle commands on DB nodes",
          "When true, support bundle commands on a VM DB node run under the CPU and memory"
              + " limits below. Not applied on Kubernetes. Default: true.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> supportBundleCgroupCpuPercent =
      new ConfKeyInfo<>(
          "yb.support_bundle.cgroup.cpu_percent",
          ScopeType.GLOBAL,
          "Support bundle CPU limit per node (percent of one core)",
          "CPU cap shared by all support bundle commands on a node, in percent of one core"
              + " (1-100). Default: 15.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> supportBundleCgroupMemorySoftPercent =
      new ConfKeyInfo<>(
          "yb.support_bundle.cgroup.memory_soft_percent",
          ScopeType.GLOBAL,
          "Support bundle soft memory limit per node (percent of MemAvailable)",
          "Soft memory limit (memory.high) shared by all support bundle commands on a node, in"
              + " percent of its MemAvailable, at least 64 MiB; 0 disables it. Default: 3.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> supportBundleCgroupMemoryHardPercent =
      new ConfKeyInfo<>(
          "yb.support_bundle.cgroup.memory_hard_percent",
          ScopeType.GLOBAL,
          "Support bundle hard memory limit per node (percent of MemAvailable)",
          "Hard memory limit (memory.max) shared by all support bundle commands on a node, in"
              + " percent of its MemAvailable, at least 128 MiB; 0 disables it. Default: 5.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> supportBundleApplicationLogsRegexPattern =
      new ConfKeyInfo<>(
          "yb.support_bundle.application_logs_regex_pattern",
          ScopeType.GLOBAL,
          "Application Logs Regex Pattern",
          "Regex pattern used to filter application log files when creating support bundles.",
          ConfDataType.RawStringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> supportBundleApplicationLogsSdfPattern =
      new ConfKeyInfo<>(
          "yb.support_bundle.application_logs_sdf_pattern",
          ScopeType.GLOBAL,
          "Application Logs SDF Pattern",
          "SimpleDateFormat pattern used to parse dates from application log file names when"
              + " creating support bundles.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> snapshotCreationMaxAttempts =
      new ConfKeyInfo<>(
          "yb.snapshot_creation.max_attempts",
          ScopeType.GLOBAL,
          "Snapshot creation max attempts",
          "Max attempts while waiting for AWS Snapshot Creation",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> snapshotCreationDelay =
      new ConfKeyInfo<>(
          "yb.snapshot_creation.delay",
          ScopeType.GLOBAL,
          "Snapshot creation delay",
          "Delay per attempt while waiting for AWS Snapshot Creation",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> runtimeConfigUiEnableForAll =
      new ConfKeyInfo<>(
          "yb.runtime_conf_ui.enable_for_all",
          ScopeType.GLOBAL,
          "Runtime Config UI",
          "Allows users to view the runtime configuration properties via UI",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> isPlatformDowngradeAllowed =
      new ConfKeyInfo<>(
          "yb.is_platform_downgrade_allowed",
          ScopeType.GLOBAL,
          "Allow Platform Downgrade",
          "Allow Downgrading the Platform Version",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> ybcUpgradeInterval =
      new ConfKeyInfo<>(
          "ybc.upgrade.scheduler_interval",
          ScopeType.GLOBAL,
          "YBC Upgrade Interval",
          "YBC Upgrade interval",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ybcUniverseBatchSize =
      new ConfKeyInfo<>(
          "ybc.upgrade.universe_batch_size",
          ScopeType.GLOBAL,
          "YBC Universe Upgrade Batch Size",
          "The number of maximum universes on which ybc will be upgraded simultaneously",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ybcNodeBatchSize =
      new ConfKeyInfo<>(
          "ybc.upgrade.node_batch_size",
          ScopeType.GLOBAL,
          "YBC Node Upgrade Batch Size",
          "The number of maximum nodes on which ybc will be upgraded simultaneously",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> ybcStableVersion =
      new ConfKeyInfo<>(
          "ybc.releases.stable_version",
          ScopeType.GLOBAL,
          "YBC Stable Release",
          "Stable version for Yb-Controller",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ybcAdminOperationTimeoutMs =
      new ConfKeyInfo<>(
          "ybc.timeout.admin_operation_timeout_ms",
          ScopeType.GLOBAL,
          "YBC admin operation timeout",
          "YBC client timeout in milliseconds for admin operations",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> xclusterDbSyncTimeoutMs =
      new ConfKeyInfo<>(
          "yb.xcluster.db_sync_timeout_ms",
          ScopeType.GLOBAL,
          "XCluster config DB sync timeout",
          "XCluster config background DB sync timeout in milliseconds",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> xclusterGetApiTimeoutMs =
      new ConfKeyInfo<>(
          "yb.xcluster.get_api_timeout_ms",
          ScopeType.GLOBAL,
          "XCluster/DR config GET API timeout",
          "XCluster/DR config GET API timeout in milliseconds",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> pitrListApiTimeoutMs =
      new ConfKeyInfo<>(
          "yb.pitr.list_api.snapshot_schedules.request_timeout_ms",
          ScopeType.GLOBAL,
          "PITR list API snapshot schedules request timeout",
          "YB client admin operation timeout in milliseconds for PITR list APIs that call"
              + " listSnapshotSchedules",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> pitrListSnapshotSchedulesCacheTtlMs =
      new ConfKeyInfo<>(
          "yb.pitr.list_api.snapshot_schedules.cache.ttl_ms",
          ScopeType.GLOBAL,
          "PITR list API snapshot schedules cache TTL",
          "Per-universe cache TTL in milliseconds for listSnapshotSchedules results used by PITR"
              + " list APIs",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> pitrListSnapshotSchedulesCacheMaxUniverses =
      new ConfKeyInfo<>(
          "yb.pitr.list_api.snapshot_schedules.cache.max_size",
          ScopeType.GLOBAL,
          "PITR list API snapshot schedules cache max size",
          "Maximum number of universes whose listSnapshotSchedules results are cached for PITR"
              + " list APIs",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Integer> ybcSocketReadTimeoutMs =
      new ConfKeyInfo<>(
          "ybc.timeout.socket_read_timeout_ms",
          ScopeType.GLOBAL,
          "YBC socket read timeout",
          "YBC client socket read timeout in milliseconds",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ybcOperationTimeoutMs =
      new ConfKeyInfo<>(
          "ybc.timeout.operation_timeout_ms",
          ScopeType.GLOBAL,
          "YBC operation timeout",
          "YBC client timeout in milliseconds for operations",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ybClientDnsDebugThresholdNs =
      new ConfKeyInfo<>(
          "yb.client.dns_debug_threshold_ns",
          ScopeType.GLOBAL,
          "DNS debug logging threshold",
          "Threshold in nanoseconds above which DNS lookups are logged at DEBUG level",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ybClientDnsWarningThresholdNs =
      new ConfKeyInfo<>(
          "yb.client.dns_warning_threshold_ns",
          ScopeType.GLOBAL,
          "DNS warning logging threshold",
          "Threshold in nanoseconds above which DNS lookups are logged at WARN level",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enforceCertVerificationBackupRestore =
      new ConfKeyInfo<>(
          "yb.certVerifyBackupRestore.is_enforced",
          ScopeType.GLOBAL,
          "Server certificate verification for S3 backup/restore",
          "Enforce server certificate verification during S3 backup/restore",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> javaxNetSslTrustStore =
      new ConfKeyInfo<>(
          "yb.wellKnownCA.trustStore.path",
          ScopeType.GLOBAL,
          "Javax Net SSL TrustStore",
          "Java property javax.net.ssl.trustStore",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> javaxNetSslTrustStoreType =
      new ConfKeyInfo<>(
          "yb.wellKnownCA.trustStore.type",
          ScopeType.GLOBAL,
          "Javax Net SSL TrustStore Type",
          "Java property javax.net.ssl.trustStoreType",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> javaxNetSslTrustStorePassword =
      new ConfKeyInfo<>(
          "yb.wellKnownCA.trustStore.password",
          ScopeType.GLOBAL,
          "Javax Net SSL TrustStore Password",
          "Java property javax.net.ssl.trustStorePassword",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableCertReload =
      new ConfKeyInfo<>(
          "yb.features.cert_reload.enabled",
          ScopeType.GLOBAL,
          "Enable Cert Reload",
          "Enable hot reload of TLS certificates without restart of the DB nodes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> orgNameSelfSignedCert =
      new ConfKeyInfo<>(
          "yb.tlsCertificate.organizationName",
          ScopeType.GLOBAL,
          "Organization name for self signed certificates",
          "Specify an organization name for self signed certificates",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> cmdOutputDelete =
      new ConfKeyInfo<>(
          "yb.logs.cmdOutputDelete",
          ScopeType.GLOBAL,
          "Delete Output File",
          "Flag to delete temp output file created by the shell command",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> shellOutputRetentationHours =
      new ConfKeyInfo<>(
          "yb.logs.shell.output_retention_hours",
          ScopeType.GLOBAL,
          "Shell Output Retention Duration",
          "Output logs for shell commands are written to tmp folder."
              + "This setting defines how long will we wait before garbage collecting them.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> shellMaxOutputDirSize =
      new ConfKeyInfo<>(
          "yb.logs.shell.output_dir_max_size",
          ScopeType.GLOBAL,
          "Shell Output Max Directory Size",
          "Output logs for shell commands are written to tmp folder."
              + "This setting defines rotation policy based on directory size.",
          ConfDataType.BytesType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> logsMaxMsgSize =
      new ConfKeyInfo<>(
          "yb.logs.max_msg_size",
          ScopeType.GLOBAL,
          "Max Size of each log message",
          "We limit the length of each log line as sometimes we dump entire output"
              + " of script. If you want to debug something specific and the script output is"
              + "getting truncated in application log then increase this limit",
          ConfDataType.BytesType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> keepSensitiveShellOutputInMemory =
      new ConfKeyInfo<>(
          "yb.logs.shell.keep_sensitive_output_in_memory",
          ScopeType.GLOBAL,
          "Keep Sensitive Shell Output In Memory",
          "Read the output of the slow query YSQL commands, run while"
              + " yb.query_stats.slow_queries.disable_command_logging is on, into memory instead"
              + " of writing it to output files in the tmp folder. When off, it is written to"
              + " those files, as the output of other commands is.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> kmsRefreshInterval =
      new ConfKeyInfo<>(
          "yb.kms.refresh_interval",
          ScopeType.GLOBAL,
          "KMS Refresh Interval",
          "Default refresh interval for the KMS providers.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> kmsAllowCiphertrust =
      new ConfKeyInfo<>(
          "yb.kms.allow_ciphertrust",
          ScopeType.GLOBAL,
          "Allow CipherTrust KMS",
          "Allow the usage of CipherTrust KMS.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> kmsAllowOCI =
      new ConfKeyInfo<>(
          "yb.kms.allow_oci",
          ScopeType.GLOBAL,
          "Allow OCI KMS",
          "Allow the usage of OCI KMS.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> telemetryAllowLoki =
      new ConfKeyInfo<>(
          "yb.telemetry.allow_loki",
          ScopeType.GLOBAL,
          "Allow Loki Exporter in Telemetry Provider",
          "Allow the usage of Loki Exporter in Telemetry Provider.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> telemetryAllowS3 =
      new ConfKeyInfo<>(
          "yb.telemetry.allow_s3",
          ScopeType.GLOBAL,
          "Allow S3 Exporter in Telemetry Provider",
          "Allow the usage of S3 Exporter in Telemetry Provider.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> telemetryAllowOTLP =
      new ConfKeyInfo<>(
          "yb.telemetry.allow_otlp",
          ScopeType.GLOBAL,
          "Allow OTLP Exporter in Telemetry Provider",
          "Allow the usage of OTLP Exporter in Telemetry Provider.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> telemetrySkipConnectivityValidations =
      new ConfKeyInfo<>(
          "yb.telemetry.skip_connectivity_validations",
          ScopeType.GLOBAL,
          "Skip connectivity validations while creating Telemetry Provider",
          "Skip connectivity and permission validations while creating Telemetry Provider.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> hcvTokenRenewPercent =
      new ConfKeyInfo<>(
          "yb.kms.hcv_token_renew_percent",
          ScopeType.GLOBAL,
          "Percentage of Hashicorp vault TTL to renew the token after",
          "HashiCorp Vault tokens expire when their TTL is reached. This setting renews the token"
              + " after it has used the specified percentage of its original TTL. Default: 70%.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  // TODO() Add metadata
  public static final ConfKeyInfo<Boolean> startMasterOnStopNode =
      new ConfKeyInfo<>(
          "yb.start_master_on_stop_node",
          ScopeType.GLOBAL,
          "Start Master On Stop Node",
          "Auto-start master process on a similar available node on stopping a master node",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> startMasterOnRemoveNode =
      new ConfKeyInfo<>(
          "yb.start_master_on_remove_node",
          ScopeType.GLOBAL,
          "Start Master On Remove Node",
          "Auto-start master process on a similar available node on removal of a master node",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static ConfKeyInfo<Boolean> useLdap =
      new ConfKeyInfo<>(
          "yb.security.ldap.use_ldap",
          ScopeType.GLOBAL,
          "Use LDAP",
          "Hidden because this key has dedicated UI",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<String> ldapUrl =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_url",
          ScopeType.GLOBAL,
          "LDAP URL",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<String> ldapPort =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_port",
          ScopeType.GLOBAL,
          "LDAP Port",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<String> ldapBaseDn =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_basedn",
          ScopeType.GLOBAL,
          "LDAP Base DN",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<String> ldapDnPrefix =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_dn_prefix",
          ScopeType.GLOBAL,
          "LDAP DN Prefix",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<String> ldapCustomerUUID =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_customeruuid",
          ScopeType.GLOBAL,
          "LDAP Customer UUID",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<String> ldapServiceAccountDistinguishedName =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_service_account_distinguished_name",
          ScopeType.GLOBAL,
          "LDAP Service Account Username",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<String> ldapServiceAccountPassword =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_service_account_password",
          ScopeType.GLOBAL,
          "LDAP Service Account Password",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<Boolean> enableLdap =
      new ConfKeyInfo<>(
          "yb.security.ldap.enable_ldaps",
          ScopeType.GLOBAL,
          "Enable LDAPS",
          "TODO - Leave this for feature owners to fill in",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<Boolean> enableLdapStartTls =
      new ConfKeyInfo<>(
          "yb.security.ldap.enable_ldap_start_tls",
          ScopeType.GLOBAL,
          "Enable LDAPS start TLS",
          "Hidden because this key has dedicated UI",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<Boolean> ldapUseSearchAndBind =
      new ConfKeyInfo<>(
          "yb.security.ldap.use_search_and_bind",
          ScopeType.GLOBAL,
          "Use Search and Bind",
          "Hidden because this key has dedicated UI",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<String> ldapSearchAttribute =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_search_attribute",
          ScopeType.GLOBAL,
          "LDAP Search Attribute",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<String> ldapGroupSearchFilter =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_group_search_filter",
          ScopeType.GLOBAL,
          "LDAP Group Search Filter Query",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<SearchScope> ldapGroupSearchScope =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_group_search_scope",
          ScopeType.GLOBAL,
          "LDAP group search scope in case of filter query",
          "Hidden because this key has dedicated UI",
          ConfDataType.LdapSearchScopeEnum,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<String> ldapGroupSearchBaseDn =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_group_search_base_dn",
          ScopeType.GLOBAL,
          "LDAP group search base DN in case of filter query",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<String> ldapGroupMemberOfAttribute =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_group_member_of_attribute",
          ScopeType.GLOBAL,
          "memberOf attribute in user LDAP entry to be used for group memberships",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<Boolean> ldapGroupUseQuery =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_group_use_query",
          ScopeType.GLOBAL,
          "Whether to use query search filter or user attribute "
              + "for establishing LDAP group membership",
          "Hidden because this key has dedicated UI",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<Boolean> ldapGroupUseRoleMapping =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_group_use_role_mapping",
          ScopeType.GLOBAL,
          "Whether to use ldap group to role mapping",
          "Hidden because this key has dedicated UI",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<Role> ldapDefaultRole =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_default_role",
          ScopeType.GLOBAL,
          "LDAP Default Role",
          "Which role to use in case role cannot be discerned via LDAP",
          ConfDataType.UserRoleEnum,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<TlsProtocol> ldapTlsProtocol =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_tls_protocol",
          ScopeType.GLOBAL,
          "Which TLS protocol to use for StartTLS or LDAPS",
          "Hidden because this key has dedicated UI",
          ConfDataType.LdapTlsProtocol,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<Boolean> ldapsEnforceCertVerification =
      new ConfKeyInfo<>(
          "yb.security.ldap.enforce_server_cert_verification",
          ScopeType.GLOBAL,
          "Server certificate verification for LDAPs/LDAP-TLS",
          "Enforce server certificate verification for LDAPs/LDAP-TLS",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static ConfKeyInfo<Integer> ldapPageQuerySize =
      new ConfKeyInfo<>(
          "yb.security.ldap.page_query_size",
          ScopeType.GLOBAL,
          "Pagination query size for LDAP server",
          "Pagination query size for LDAP server",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static ConfKeyInfo<Boolean> enableDetailedLogs =
      new ConfKeyInfo<>(
          "yb.security.enable_detailed_logs",
          ScopeType.GLOBAL,
          "Enable Detailed Logs",
          "Enable detailed security logs",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static ConfKeyInfo<Integer> maxVolumeCount =
      new ConfKeyInfo<>(
          "yb.max_volume_count",
          ScopeType.GLOBAL,
          "Maximum Volume Count",
          "Maximum Volume Count",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static ConfKeyInfo<Boolean> fsStatelessSuppressError =
      new ConfKeyInfo<>(
          "yb.fs_stateless.suppress_error",
          ScopeType.GLOBAL,
          "Supress Error",
          "If set, suppresses exceptions to be thrown as part of FS <-> DB sync on YBA startup",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<Long> fsStatelessMaxFileSizeBytes =
      new ConfKeyInfo<>(
          "yb.fs_stateless.max_file_size_bytes",
          ScopeType.GLOBAL,
          "Max File Size",
          "Maximum size of file that can be persisted in DB",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<Integer> fsStatelessMaxFilesCountPersist =
      new ConfKeyInfo<>(
          "yb.fs_stateless.max_files_count_persist",
          ScopeType.GLOBAL,
          "Max Files Persist",
          "Maximum number of files that can be persisted in DB",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<Boolean> disableSyncDbToFsStartup =
      new ConfKeyInfo<>(
          "yb.fs_stateless.disable_sync_db_to_fs_startup",
          ScopeType.GLOBAL,
          "Sync DB State to FS",
          "If disables does not syncs the files in DB to FS on every YBA startup",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<Duration> taskGcCheckInterval =
      new ConfKeyInfo<>(
          "yb.taskGC.gc_check_interval",
          ScopeType.GLOBAL,
          "Task Garbage Collector Check Interval",
          "How frequently do we check for completed tasks in database",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<List> tagList =
      new ConfKeyInfo<>(
          "yb.runtime_conf_ui.tag_filter",
          ScopeType.GLOBAL,
          "UI Tag Filters",
          "List of tags to filter which keys are displayed",
          ConfDataType.TagListType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> dataValidationEnabled =
      new ConfKeyInfo<>(
          "runtime_config.data_validation.enabled",
          ScopeType.GLOBAL,
          "Enable Data Validation",
          "Enable data validation while setting runtime keys",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> scopeStrictnessEnabled =
      new ConfKeyInfo<>(
          "runtime_config.scope_strictness.enabled",
          ScopeType.GLOBAL,
          "Enable Scope Strictness",
          "Enable scope strictness while setting runtime keys",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> nodeAgentPollerInterval =
      new ConfKeyInfo<>(
          "yb.node_agent.poller_interval",
          ScopeType.GLOBAL,
          "Node Agent Poller Interval",
          "Node agent poller interval",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> deadNodeAgentRetention =
      new ConfKeyInfo<>(
          "yb.node_agent.retention_duration",
          ScopeType.GLOBAL,
          "Dead Node Agent Retention Duration",
          "Retention duration for a dead node agent before deletion",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> backwardCompatibleDate =
      new ConfKeyInfo<>(
          "yb.api.backward_compatible_date",
          ScopeType.GLOBAL,
          "API support for backward compatible date fields",
          "Enable when a client to the YBAnywhere API wants to continue using the older date "
              + " fields in non-ISO format. Default behaviour is to not populate such deprecated "
              + "API fields and only return newer date fields.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> attachDetachEnabled =
      new ConfKeyInfo<>(
          "yb.attach_detach.enabled",
          ScopeType.GLOBAL,
          "Allow universes to be detached/attached",
          "Allow universes to be detached from a source platform and attached to dest platform",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowAutoProviderToK8sPlatform =
      new ConfKeyInfo<>(
          "yb.attach_detach.allow_auto_provider_to_k8s_platform",
          ScopeType.GLOBAL,
          "Allow auto-provider K8s universes to attach to K8s-based YBA",
          "Allow Kubernetes auto-provider universes to be attached to Kubernetes-based YBA. "
              + "Note that you must only attach auto-provider universe to Kubernetes-based YBA "
              + "if the destination and source YBA exist on the same Kubernetes cluster",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> transactionalXClusterEnabled =
      new ConfKeyInfo<>(
          "yb.xcluster.transactional.enabled",
          ScopeType.GLOBAL,
          "Whether YBA supports transactional xCluster configs",
          "It indicates whether YBA should support transactional xCluster configs",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> disasterRecoveryEnabled =
      new ConfKeyInfo<>(
          "yb.xcluster.dr.enabled",
          ScopeType.GLOBAL,
          "Enable disaster recovery",
          "It indicates whether creating disaster recovery configs are enabled",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> xclusterEnableAutoFlagValidation =
      new ConfKeyInfo<>(
          "yb.xcluster.enable_auto_flag_validation",
          ScopeType.GLOBAL,
          "Enable xcluster/DR auto flag validation",
          "Enables checks for xcluster/disaster recovery validations for autoflags for xcluster/DR"
              + " operations",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> xClusterTableStatusLoggingEnabled =
      new ConfKeyInfo<>(
          "yb.xcluster.table_status_logging_enabled",
          ScopeType.GLOBAL,
          "Whether to log information about gathering table statuses in xCluster",
          "Whether to log information about gathering bad table statuses in xCluster; the logs can"
              + " be huge and this gives you a leverage to disable it",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableYbcForXCluster =
      new ConfKeyInfo<>(
          "yb.xcluster.use_ybc",
          ScopeType.GLOBAL,
          "Enable YBC for xCluster",
          "Enable YBC to take backup and restore during xClsuter bootstrap",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowDbVersionMoreThanYbaVersion =
      new ConfKeyInfo<>(
          "yb.allow_db_version_more_than_yba_version",
          ScopeType.GLOBAL,
          "Whether installation of YugabyteDB version higher than YBA version is allowed",
          "It indicates whether the installation of YugabyteDB with a version higher than "
              + "YBA version is allowed on universe nodes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipVersionChecks =
      new ConfKeyInfo<>(
          "yb.skip_version_checks",
          ScopeType.GLOBAL,
          "Skip DB / YBA version comparison checks",
          "Whether we should skip DB / YBA version comparison checks during upgrades, etc. "
              + "Gives more flexibilty, but user should be careful when enabling this.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> pgDumpPath =
      new ConfKeyInfo<>(
          "db.default.pg_dump_path",
          ScopeType.GLOBAL,
          "Path to pg_dump on the YBA node",
          "Set during yba-installer for both custom postgres and version specific postgres "
              + "installation",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> pgRestorePath =
      new ConfKeyInfo<>(
          "db.default.pg_restore_path",
          ScopeType.GLOBAL,
          "Path to pg_restore on the YBA node",
          "Set during yba-installer for both custom postgres and version specific postgres "
              + "installation",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> ybdbReleasePathRegex =
      new ConfKeyInfo<>(
          "yb.regex.release_pattern.ybdb",
          ScopeType.GLOBAL,
          "Regex for match Yugabyte DB release .tar.gz files",
          "Regex pattern used to find Yugabyte DB release .tar.gz files",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> ybdbHelmReleasePathRegex =
      new ConfKeyInfo<>(
          "yb.regex.release_pattern.helm",
          ScopeType.GLOBAL,
          "Regex for match Yugabyte DB release helm .tar.gz files",
          "Regex pattern used to find Yugabyte DB helm .tar.gz files",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableTaskAndFailedRequestDetailedLogging =
      new ConfKeyInfo<>(
          "yb.logging.enable_task_failed_request_logs",
          ScopeType.GLOBAL,
          "Enables extra logging",
          "Enables extra logging for task params and request body",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableGFlagsSensitiveDataApiRedaction =
      new ConfKeyInfo<>(
          "yb.api.enable_gflags_sensitive_data_redaction",
          ScopeType.GLOBAL,
          "Enable gflags sensitive data API redaction",
          "When true, API responses redact gflags sensitive data that is not covered by JsonPath "
              + "(for example ldapbindpasswd in ysql_hba_conf_csv and audit additionalDetails). "
              + "JsonPath based API redaction remains enabled.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> applicationLogFileNamePrefix =
      new ConfKeyInfo<>(
          "yb.logging.fileNamePrefix",
          ScopeType.GLOBAL,
          "Application Log File Name Prefix",
          "Flag to set a custom prefix for the application log files. "
              + "Can only be set through logging_config API.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> fixDatabaseFullPaths =
      new ConfKeyInfo<>(
          "yb.fixPaths",
          ScopeType.GLOBAL,
          "Whether YBA should fix paths on startup",
          "When enabled YBA will try to replace all filepaths in the database with updated values "
              + "for the configurable part of the path (like storage or releases path)",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> awsDiskResizeCooldownHours =
      new ConfKeyInfo<>(
          "yb.aws.disk_resize_cooldown_hours",
          ScopeType.GLOBAL,
          "Cooldown after disk resize in aws (in hours)",
          "Cooldown after disk resize in aws (in hours)",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> gcpHyperdiskResizeCooldownHours =
      new ConfKeyInfo<>(
          "yb.gcp.hyperdisk_resize_cooldown_hours",
          ScopeType.GLOBAL,
          "Cooldown after hyperdisk resize in gcp (in hours)",
          "Cooldown after hyperdisk resize in gcp (in hours)",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> ociFailFastMultiVolumeInstanceTypeChange =
      new ConfKeyInfo<>(
          "yb.oci.fail_fast_multi_volume_instance_type_change",
          ScopeType.GLOBAL,
          "Fail fast OCI instance type change with multiple volumes",
          "When enabled, ResizeNode precheck fails instance type changes if the node has more than"
              + " one data volume. OCI UpdateInstance allows at most one boot volume and one"
              + " secondary volume.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> ybTmpDirectoryPath =
      new ConfKeyInfo<>(
          "yb.filepaths.tmpDirectory",
          ScopeType.GLOBAL,
          "tmp directory path",
          "Path to the tmp directory to be used by YBA",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> nodeAgentRestrictJwtRoutes =
      new ConfKeyInfo<>(
          "yb.node_agent.restrict_jwt_routes",
          ScopeType.GLOBAL,
          "Restrict Node Agent Token Routes",
          "Allow requests authenticated with a node agent token only on the endpoints the node"
              + " agent calls, for its own customer, node agent and node IP. The checks that the"
              + " token's user is in the agent's customer and that a node add or validate names"
              + " the agent's own IP always apply",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> nodeAgentTokenLifetime =
      new ConfKeyInfo<>(
          "yb.node_agent.client.token_lifetime",
          ScopeType.GLOBAL,
          "Node Agent Token Lifetime",
          "Lifetime of token used by node agent clients",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> nodeAgentServerMaxTokenLifetime =
      new ConfKeyInfo<>(
          "yb.node_agent.server.max_token_lifetime",
          ScopeType.GLOBAL,
          "Node Agent Server Max Token Lifetime",
          "Longest lifetime (exp - iat) YBA accepts on a token signed by a node agent. Node"
              + " agents sign 10-minute tokens, so a value below that rejects every node agent",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> nodeAgentServerPort =
      new ConfKeyInfo<>(
          "yb.node_agent.server.port",
          ScopeType.GLOBAL,
          "Node Agent Server Port",
          "Listening port for node agent servers",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> nodeAgentInstallPath =
      new ConfKeyInfo<>(
          "yb.node_agent.server.install_path",
          ScopeType.GLOBAL,
          "Node Agent Server Installation Path",
          "Installation path for node agent",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<List> nodeAgentServerAllowedTlsCiphers =
      new ConfKeyInfo<>(
          "yb.node_agent.server.tls_cipher_suites",
          ScopeType.GLOBAL,
          "Node Agent Server TLS Cipher Suites",
          "IANA names of the TLS 1.2 cipher suites node agents accept. Empty allows all the suites"
              + " Go considers secure, including AES-CBC. With FIPS enabled, only the four ECDHE"
              + " AES-GCM suites can be used, and empty means those. TLS 1.3 suites are not"
              + " configurable. Include a TLS_ECDHE_RSA_ suite; a node agent using a"
              + " CustomCertHostPath certificate with an EC key also needs a TLS_ECDHE_ECDSA_"
              + " suite. New node agents get it at install. For existing node agents in a"
              + " universe, run the node agent upgrade task, which sends it and restarts them."
              + " Node agents outside a universe get it only when reinstalled. Ex:"
              + " [\"TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256\","
              + "\"TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384\"]",
          ConfDataType.StringListType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> waitForProviderTasksTimeoutMs =
      new ConfKeyInfo<>(
          "yb.edit_provider.new.wait_for_tasks_timeout_ms",
          ScopeType.GLOBAL,
          "Provider edit wait timeout in milliseconds",
          "Timeout, that is used in edit provider task to wait until concurrent"
              + " provider tasks are completed",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> waitForProviderTasksStepMs =
      new ConfKeyInfo<>(
          "yb.edit_provider.new.wait_for_tasks_step_ms",
          ScopeType.GLOBAL,
          "Provider edit wait step in milliseconds",
          "Time between checks, that is used in edit provider task to wait until"
              + " concurrent provider tasks are completed ",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> KubernetesOperatorCustomerUUID =
      new ConfKeyInfo<>(
          "yb.kubernetes.operator.customer_uuid",
          ScopeType.GLOBAL,
          "Customer UUID to use with Kubernentes Operator",
          "Customer UUID to use with Kubernentes Operator, do not change once set",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> KubernetesOperatorEnabled =
      new ConfKeyInfo<>(
          "yb.kubernetes.operator.enabled",
          ScopeType.GLOBAL,
          "Enable Kubernentes Operator",
          "Enable Kubernentes Operator, requires restart to take effect",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> KubernetesOperatorNamespace =
      new ConfKeyInfo<>(
          "yb.kubernetes.operator.namespace",
          ScopeType.GLOBAL,
          "Change the namespace kubernetes operator listens on",
          "Change the namespace kubernetes operator listens on. By default, all namespaces "
              + "are watched. Requires restart to take effect",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> acceptableClockSkewWaitEnabled =
      new ConfKeyInfo<>(
          "yb.wait_for_clock_sync.inline_enabled",
          ScopeType.GLOBAL,
          "Whether to wait for clock skew decrease",
          "Whether to wait for the clock skew to go below the threshold before starting the "
              + "master and tserver processes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> waitForClockSyncMaxAcceptableClockSkew =
      new ConfKeyInfo<>(
          "yb.wait_for_clock_sync.max_acceptable_clock_skew",
          ScopeType.GLOBAL,
          "Max acceptable clock skew on the DB nodes",
          "The maximum clock skew on the DB nodes before the tserver or master process can"
              + "start",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> waitForClockSyncTimeout =
      new ConfKeyInfo<>(
          "yb.wait_for_clock_sync.timeout",
          ScopeType.GLOBAL,
          "Timeout for the waitForClockSync subtask",
          "The amount of time that the waitForClockSync subtask waits for the clocks of the "
              + "DB nodes to sync; if the sync does not happen within this the time specified in "
              + "this config value, the subtask will fail",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<Boolean> editProviderWaitForTasks =
      new ConfKeyInfo<>(
          "yb.edit_provider.new.allow_wait",
          ScopeType.GLOBAL,
          "Enable wait for autotasks to finish during provider edit",
          "Enable wait for autotasks to finish during provider edit",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> deleteExpiredBackupMaxGCSize =
      new ConfKeyInfo<>(
          "yb.backup.delete_expired_backup_max_gc_size",
          ScopeType.GLOBAL,
          "Delete Expired Backup MAX GC Size",
          "Number of expired backups to be deleted in a single GC iteration.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> metricsExternalUrl =
      new ConfKeyInfo<>(
          "yb.metrics.external.url",
          ScopeType.GLOBAL,
          "Prometheus external URL",
          "URL used to generate Prometheus metrics on YBA UI and to set up HA metrics federation.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> metricsLinkUseBrowserFqdn =
      new ConfKeyInfo<>(
          "yb.metrics.link.use_browser_fqdn",
          ScopeType.GLOBAL,
          "Prometheus link use browser FQDN",
          "If Prometheus link in browser should point to current FQDN in browser"
              + " or use value from backend.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> oidcFeatureEnhancements =
      new ConfKeyInfo<>(
          "yb.security.oidc_feature_enhancements",
          ScopeType.GLOBAL,
          "OIDC feature enhancements",
          "Enables the OIDC enhancements such as auth_token retrieval, user registration in YBA"
              + " on login, etc.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> installLocalesDbNodes =
      new ConfKeyInfo<>(
          "yb.install_locales_db_nodes",
          ScopeType.GLOBAL,
          "Install Locales DB nodes",
          "If enabled YBA will install locales on the DB nodes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> disableImageBundleValidation =
      new ConfKeyInfo<>(
          "yb.edit_provider.new.disable_image_bundle_validations",
          ScopeType.GLOBAL,
          "Image Bundle Validation",
          "Disables Image Bundle Validation",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> devopsCommandTimeout =
      new ConfKeyInfo<>(
          "yb.devops.command_timeout",
          ScopeType.GLOBAL,
          "Devops command timeout",
          "Devops command timeout",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> destroyServerCommandTimeout =
      new ConfKeyInfo<>(
          "yb.node_ops.destroy_server_timeout",
          ScopeType.GLOBAL,
          "Node destroy command timeout",
          "Timeout for node destroy command before failing.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> nodeScriptReachabilityCheckTimeoutSec =
      new ConfKeyInfo<>(
          "yb.node_script.reachability_check_timeout_sec",
          ScopeType.GLOBAL,
          "Node reachability check timeout",
          "Timeout in seconds for the pre-check that determines whether a node is reachable for"
              + " per-node platform APIs such as run-script and file-collections. Unreachable"
              + " nodes are reported as failed nodes rather than producing per-file/per-command"
              + " errors.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> ybcCompatibleDbVersion =
      new ConfKeyInfo<>(
          "ybc.compatible_db_version",
          ScopeType.GLOBAL,
          "YBC Compatible DB Version",
          "Minimum YBDB version which supports YBC",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> metricsAuth =
      new ConfKeyInfo<>(
          "yb.metrics.auth",
          ScopeType.GLOBAL,
          "Prometheus auth enabled",
          "Enables basic authentication for Prometheus web UI/APIs access",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> metricsAuthUsername =
      new ConfKeyInfo<>(
          "yb.metrics.auth_username",
          ScopeType.GLOBAL,
          "Prometheus auth username",
          "Username, used for request authentication against embedded Prometheus",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> metricsAuthPassword =
      new ConfKeyInfo<>(
          "yb.metrics.auth_password",
          ScopeType.GLOBAL,
          "Prometheus auth password",
          "Password, used for request authentication against embedded Prometheus",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> forceYbcShutdownDuringUpgrade =
      new ConfKeyInfo<>(
          "ybc.upgrade.force_shutdown",
          ScopeType.GLOBAL,
          "Force YBC Shutdown during upgrade",
          "For YBC Shutdown during upgrade",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> useNewRbacAuthz =
      new ConfKeyInfo<>(
          "yb.rbac.use_new_authz",
          ScopeType.GLOBAL,
          "New RBAC Authz feature",
          "New RBAC Authz feature with custom role creation",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL, ConfKeyTags.FEATURE_FLAG));
  public static final ConfKeyInfo<Boolean> enableVMOSPatching =
      new ConfKeyInfo<>(
          "yb.provider.vm_os_patching",
          ScopeType.GLOBAL,
          "VM OS Patching",
          "Enables VM OS Patching with image bundles",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> ybaApiStrictMode =
      new ConfKeyInfo<>(
          "yb.api.mode.strict",
          ScopeType.GLOBAL,
          "Enable strict mode to ignore deprecated YBA APIs",
          "Will ignore deprecated APIs",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> ybaApiSafeMode =
      new ConfKeyInfo<>(
          "yb.api.mode.safe",
          ScopeType.GLOBAL,
          "Enable safe mode to ignore preview YBA APIs",
          "Will ignore preview APIs",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> ybcDiagThreadDumpsGCSEnabled =
      new ConfKeyInfo<>(
          "yb.diag.thread_dumps.gcs.enabled",
          ScopeType.GLOBAL,
          "Enable publishing thread dumps to GCS",
          "Enable publishing thread dumps to GCS",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> ybcDiagSupportBundlesGCSEnabled =
      new ConfKeyInfo<>(
          "yb.diag.support_bundles.gcs.enabled",
          ScopeType.GLOBAL,
          "Enable publishing support bundles to GCS",
          "Enable publishing support bundles to GCS",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> blockOperatorApiResources =
      new ConfKeyInfo<>(
          "yb.kubernetes.operator.block_api_operator_owned_resources",
          ScopeType.GLOBAL,
          "Operator owned resources api block",
          "A resource controlled by the kubernetes operator cannot be updated using the REST API",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<List> devTagsMap =
      new ConfKeyInfo<>(
          "yb.universe.user_tags.dev_tags",
          ScopeType.GLOBAL,
          "Default Dev Tags List",
          "A list of default dev tags during universe creation. "
              + " Ex: [\"yb_task:dev\",\"yb_owner:dev\",\"yb_dept:eng\"]",
          ConfDataType.StringListType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> granularMetrics =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.granular_metrics",
          ScopeType.GLOBAL,
          "Granular level metrics",
          "View granular level metrics when user selects specific time period in a chart",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> gflagMultilineConf =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.gflag_multiline_conf",
          ScopeType.GLOBAL,
          "Enable multiline option for GFlag conf.",
          "Allows user to enter postgres hba rules and ident map rules in multiple rows",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> replicationFrequency =
      new ConfKeyInfo<>(
          "yb.ha.replication_frequency",
          ScopeType.GLOBAL,
          "Replication frequency",
          "Replication frequency",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> haDisableCertHostValidation =
      new ConfKeyInfo<>(
          "yb.ha.ws.ssl.loose.disableHostnameVerification",
          ScopeType.GLOBAL,
          "Disable hostname cert validation for HA communication",
          "When set, the hostname in https certs will not be validated for HA communication."
              + " Communication will still be encrypted.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> haTestConnectionRequestTimeout =
      new ConfKeyInfo<>(
          "yb.ha.test_request_timeout",
          ScopeType.GLOBAL,
          "HA test connection request timeout",
          "The request to test HA connection to standby will timeout after the specified amount of"
              + " time.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> haTestConnectionConnectionTimeout =
      new ConfKeyInfo<>(
          "yb.ha.test_connection_timeout",
          ScopeType.GLOBAL,
          "HA test connection connection timeout",
          "The client will wait for the specified amount of time to make a connection to the remote"
              + " address.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> KubernetesOperatorCrashYbaOnOperatorFail =
      new ConfKeyInfo<>(
          "yb.kubernetes.operator.crash_yba_on_operator_failure",
          ScopeType.GLOBAL,
          "Crash YBA if Kubernentes Operator thread fails",
          "If Kubernetes Operator thread fails, crash YBA",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> xclusterBootstrapRequiredRpcMaxThreads =
      new ConfKeyInfo<>(
          "yb.xcluster.is_bootstrap_required_rpc_pool.max_threads",
          ScopeType.GLOBAL,
          "XCluster isBootstrapRequired rpc max parallel threads",
          "Sets the maximum allowed number of threads to be run concurrently for xcluster"
              + " isBootstrapRequired rpc",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableOidcAutoCreateUser =
      new ConfKeyInfo<>(
          "yb.security.oidc_enable_auto_create_users",
          ScopeType.GLOBAL,
          "Auto create user on SSO login",
          "Enable user creation on SSO login",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  // TODO(bhavin192): this could be moved to customer keys later, and
  // become public.
  public static final ConfKeyInfo<Boolean> enableK8sProviderValidation =
      new ConfKeyInfo<>(
          "yb.provider.kubernetes_provider_validation",
          ScopeType.GLOBAL,
          "Kubernetes provider validation",
          "Enable the Kubernetes provider quick validation",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableAwsProviderValidation =
      new ConfKeyInfo<>(
          "yb.provider.aws_provider_validation",
          ScopeType.GLOBAL,
          "AWS provider validation",
          "Enable AWS Provider quick validation",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableOnPremProviderValidation =
      new ConfKeyInfo<>(
          "yb.provider.onprem_provider_validation",
          ScopeType.GLOBAL,
          "OnPrem provider validation",
          "Enable OnPrem Provider quick validation",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> maxYbcUpgradePollResultTries =
      new ConfKeyInfo<>(
          "ybc.upgrade.poll_result_tries",
          ScopeType.GLOBAL,
          "YBC poll upgrade result tries",
          "YBC poll upgrade result tries count.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> ybcUpgradePollResultSleepMs =
      new ConfKeyInfo<>(
          "ybc.upgrade.poll_result_sleep_ms",
          ScopeType.GLOBAL,
          "YBC poll upgrade result Sleep time",
          "YBC poll upgrade result sleep time.",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static ConfKeyInfo<Role> oidcDefaultRole =
      new ConfKeyInfo<>(
          "yb.security.oidc_default_role",
          ScopeType.GLOBAL,
          "OIDC default role",
          "Which role to use incase group memberships are not found",
          ConfDataType.UserRoleEnum,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableReleasesRedesign =
      new ConfKeyInfo<>(
          "yb.releases.use_redesign",
          ScopeType.GLOBAL,
          "Use new releases",
          "Enable the new releases design",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableAzureProviderValidation =
      new ConfKeyInfo<>(
          "yb.provider.azure_provider_validation",
          ScopeType.GLOBAL,
          "Azure provider validation",
          "Enable Azure Provider quick validation",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> haShutdownLevel =
      new ConfKeyInfo<>(
          "yb.ha.shutdown_level",
          ScopeType.GLOBAL,
          "HA Shutdown Level",
          "When to shutdown - 0 for never, 1 for promotion, 2 for promotion and demotion",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableGcpProviderValidation =
      new ConfKeyInfo<>(
          "yb.provider.gcp_provider_validation",
          ScopeType.GLOBAL,
          "GCP provider validation",
          "Enables validation for GCP Provider and returns the validation errors json if any",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> readGcpInstanceTemplate =
      new ConfKeyInfo<>(
          "yb.gcp.read_instance_template",
          ScopeType.GLOBAL,
          "Read GCP instance templates",
          "Read the instance template configured on a GCP region and carry its settings over to"
              + " the nodes YBA creates, currently its CMEK disk encryption keys and its"
              + " enable-oslogin metadata. With OS Login on, YBA imports its SSH key into the OS"
              + " Login profile of its GCP principal, and the SSH user (from the universe's Linux"
              + " version, or the provider if the Linux version does not set one) must be that"
              + " profile's POSIX username. YBA never removes that key from the profile, so"
              + " rotating or deleting the access key does not revoke it on OS Login nodes;"
              + " remove it with gcloud compute os-login ssh-keys remove. Requires"
              + " compute.instanceTemplates.get, which is not needed to pass the template to"
              + " instance creation as a source.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableOciProviderValidation =
      new ConfKeyInfo<>(
          "yb.provider.oci_provider_validation",
          ScopeType.GLOBAL,
          "OCI provider validation",
          "Enable OCI Provider quick validation",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static ConfKeyInfo<String> ldapSearchFilter =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_search_filter",
          ScopeType.GLOBAL,
          "LDAP Search Filter",
          "Hidden because this key has dedicated UI",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> oidcRefreshTokenEndpoint =
      new ConfKeyInfo<>(
          "yb.security.oidcRefreshTokenEndpoint",
          ScopeType.GLOBAL,
          "Endpoint for fetching the access token",
          "YBA will fetch the access token using the refresh token if specified from the endpoint",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> oidcRefreshTokenInterval =
      new ConfKeyInfo<>(
          "yb.security.oidcRefreshTokenInterval",
          ScopeType.GLOBAL,
          "OIDC Refresh Access Token Interval",
          "If configured, YBA will refresh the access token at the specified duration, defaulted to"
              + " 5 minutes.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowUsedBundleEdit =
      new ConfKeyInfo<>(
          "yb.edit_provider.new.allow_used_bundle_edit",
          ScopeType.GLOBAL,
          "Allow Editing of in-use Linux Versions",
          "Caution: If enabled, YBA will blindly allow editing the name/AMI associated with the"
              + " bundle, without propagating it to the in-use Universes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> dbAuditLoggingEnabled =
      new ConfKeyInfo<>(
          "yb.universe.audit_logging_enabled",
          ScopeType.GLOBAL,
          "Enable DB Audit Logging",
          "If this flag is enabled, user will be able to create telemetry providers and"
              + " enable/disable DB audit logging on universes.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> queryLoggingEnabled =
      new ConfKeyInfo<>(
          "yb.universe.query_logging_enabled",
          ScopeType.GLOBAL,
          "Enable Query Logging",
          "If this flag is enabled, user will be able to create telemetry providers and"
              + " enable/disable YSQL query logging on universes.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> metricsExportEnabled =
      new ConfKeyInfo<>(
          "yb.universe.metrics_export_enabled",
          ScopeType.GLOBAL,
          "Enable Metrics Export",
          "If this flag is enabled, user will be able to create telemetry providers and"
              + " enable/disable metrics export on universes.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowConnectionPooling =
      new ConfKeyInfo<>(
          "yb.universe.allow_connection_pooling",
          ScopeType.GLOBAL,
          "Allow users to enable or disable connection pooling",
          "If this flag is enabled, user will be able to enable/disable connection pooling on"
              + " universes.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enablePrimaryRf9 =
      new ConfKeyInfo<>(
          "yb.universe.enable_primary_rf_9",
          ScopeType.GLOBAL,
          "Enable primary replication factor 9",
          "When enabled, allows creating universes and increasing primary cluster replication"
              + " factor to 9.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> xClusterSyncSchedulerInterval =
      new ConfKeyInfo<>(
          "yb.xcluster.xcluster_sync_scheduler_interval",
          ScopeType.GLOBAL,
          "XCluster Sync Scheduler Interval",
          "Interval at which the XCluster Sync Scheduler runs",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> xClusterMetricsSchedulerInterval =
      new ConfKeyInfo<>(
          "yb.xcluster.xcluster_metrics_scheduler_interval",
          ScopeType.GLOBAL,
          "XCluster Metrics Scheduler Interval",
          "Interval at which the XCluster Metrics Scheduler runs",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> xClusterMasterAddressSyncInterval =
      new ConfKeyInfo<>(
          "yb.xcluster.xcluster_master_address_sync_interval",
          ScopeType.GLOBAL,
          "XCluster Master Address Sync Interval",
          "Interval at which the XCluster Master Address Sync Scheduler runs to keep"
              + " source master addresses up to date on target universe replication groups",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ybcClientMaxUnavailableRetries =
      new ConfKeyInfo<>(
          "ybc.client_settings.max_unavailable_retries",
          ScopeType.GLOBAL,
          "Max retries on UNAVAILABLE status",
          "Max client side retries when server returns UNAVAILABLE status",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ybcClientWaitEachUnavailableRetryMs =
      new ConfKeyInfo<>(
          "ybc.client_settings.wait_each_unavailable_retry_ms",
          ScopeType.GLOBAL,
          "Wait( in milliseconds ) between each retries on UNAVAILABLE status",
          "Wait( in milliseconds ) between client side retries when server returns UNAVAILABLE"
              + " status",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ybcClientMaxInboundMsgSize =
      new ConfKeyInfo<>(
          "ybc.client_settings.max_inbound_msg_size_bytes",
          ScopeType.GLOBAL,
          "Max size of YB-Controller RPC response",
          "Max size( in bytes ) of YB-Controller RPC response",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> ybcClientDeadlineMs =
      new ConfKeyInfo<>(
          "ybc.client_settings.deadline_ms",
          ScopeType.GLOBAL,
          "Wait( in milliseconds ) for YB-Controller RPC response",
          "Wait( in milliseconds ) for YB-Controller RPC response before throwing client-side"
              + " DEADLINE_EXCEEDED",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ybcClientCleanupDeadlineMs =
      new ConfKeyInfo<>(
          "ybc.client_settings.cleanup_deadline_ms",
          ScopeType.GLOBAL,
          "Wait( in milliseconds ) for YB-Controller to abort and delete a task",
          "Wait( in milliseconds ) for YB-Controller to abort and delete a task after its backup"
              + " or restore subtask failed or was aborted. It bounds the RPCs, their retries"
              + " while YB-Controller is unavailable, and the waits between delete attempts"
              + " together",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> ybcClientKeepAlivePingsMs =
      new ConfKeyInfo<>(
          "ybc.client_settings.keep_alive_ping_ms",
          ScopeType.GLOBAL,
          "Wait between each KeepAlive ping to YB-Controller server",
          "Wait( in milliseconds ) between each KeepAlive ping to YB-Controller server",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> ybcClientKeepAlivePingsTimeoutMs =
      new ConfKeyInfo<>(
          "ybc.client_settings.keep_alive_ping_timeout_ms",
          ScopeType.GLOBAL,
          "Wait( in milliseconds ) for KeepAlive ping response from YB-Controller server",
          "Wait( in milliseconds ) for KeepAlive ping response from YB-Controller server before"
              + " throwing UNAVAILABLE",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  // Also need rbac to be on for this key to have effect.
  public static final ConfKeyInfo<Boolean> groupMappingRbac =
      new ConfKeyInfo<>(
          "yb.security.group_mapping_rbac_support",
          ScopeType.GLOBAL,
          "Enable RBAC for Groups",
          "Map LDAP/OIDC groups to custom roles defined by RBAC.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowSuperadminUserGroupMapping =
      new ConfKeyInfo<>(
          "yb.security.allow_superadmin_user_group_mapping",
          ScopeType.GLOBAL,
          "Allow SuperAdmin in LDAP/OIDC group and user role mappings",
          "When true, a SuperAdmin may assign the SuperAdmin system role"
              + " via role bindings (including to LDAP/OIDC users) and may"
              + " include SuperAdmin in LDAP/OIDC group mappings. When false,"
              + " those operations are rejected.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> autoMasterFailoverPollerInterval =
      new ConfKeyInfo<>(
          "yb.auto_master_failover.poller_interval",
          ScopeType.GLOBAL,
          "Universe Poller Interval for Master Failover",
          "Poller interval for universes to schedule master failover",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> perProcessMetricsEnabled =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.enable_per_process_metrics",
          ScopeType.GLOBAL,
          "Enable Per Process Metrics",
          "Enable Per Process Metrics",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> nodeAgentEnablerScanInterval =
      new ConfKeyInfo<>(
          "yb.node_agent.enabler.scan_interval",
          ScopeType.GLOBAL,
          "Node Agent Enabler Scan Interval",
          "Node agent enabler scan interval",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> nodeAgentEnablerRunInstaller =
      new ConfKeyInfo<>(
          "yb.node_agent.enabler.run_installer",
          ScopeType.GLOBAL,
          "Node Agent Enabler Run Installer",
          "Enable or disable the background installer in node agent enabler",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> supportBundleDefaultPromDumpRange =
      new ConfKeyInfo<>(
          "yb.support_bundle.default_prom_dump_range",
          ScopeType.GLOBAL,
          "Support bundle prometheus dump range",
          "The start-end duration to collect the prometheus dump inside the support bundle (in"
              + " minutes)",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> supportBundleDefaultPaDumpRange =
      new ConfKeyInfo<>(
          "yb.support_bundle.default_pa_dump_range",
          ScopeType.GLOBAL,
          "Support bundle perf advisor dump range",
          "The start-end duration to collect the perf advisor dump inside the support bundle (in"
              + " minutes)",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> supportBundlePromDumpBatchDurationInMins =
      new ConfKeyInfo<>(
          "yb.support_bundle.batch_duration_prom_dump_mins",
          ScopeType.GLOBAL,
          "Batch duration for the prometheus dump (in minutes)",
          "For longer time periods of the prometheus dump in the support bundle, the exports can be"
              + " collected batchwise with a specific batch duration",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> supportBundlePromDumpStepInSecs =
      new ConfKeyInfo<>(
          "yb.support_bundle.step_prom_dump_secs",
          ScopeType.GLOBAL,
          "Query resolution width for prometheus query",
          "The \"step\" parameter in the query specifies the interval in secs at which data points"
              + " will be evaluated and returned",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> numCloudYbaBackupsRetention =
      new ConfKeyInfo<>(
          "yb.auto_yba_backups.num_cloud_retention",
          ScopeType.GLOBAL,
          "Number of cloud YBA backups to retain",
          "When continuous backups feature is enabled only the most recent n backups will be"
              + " retained in the storage bucket",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> autoRetryTasksOnYbaRestartTimeWindow =
      new ConfKeyInfo<>(
          "yb.task.auto_retry_on_yba_restart_time_window",
          ScopeType.GLOBAL,
          "Auto Retry Aborted Tasks on YBA Restart Time Window",
          "On YBA startup, retry tasks automatically that were aborted due to YBA shutdown if time"
              + " window is non-zero",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> metricScrapeIntervalStandby =
      new ConfKeyInfo<>(
          "yb.metrics.scrape_interval_standby",
          ScopeType.GLOBAL,
          "Standby Prometheus scrape interval",
          "Need to increase it in case federation metrics request takes more time "
              + " than main Prometheus scrape period to complete",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> clusterConsistencyCheckParallelism =
      new ConfKeyInfo<>(
          "yb.health.consistency_check_parallelism",
          ScopeType.GLOBAL,
          "Max Number of Parallel cluster consistency checks",
          "Max Number of Parallel cluster consistency checks",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> connectivityCheckParallelism =
      new ConfKeyInfo<>(
          "yb.health.connectivity_check_parallelism",
          ScopeType.GLOBAL,
          "Max Number of Parallel connectivity checks",
          "Max Number of Parallel connectivity checks",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> oidcGroupClaim =
      new ConfKeyInfo<>(
          "yb.security.oidc_group_claim",
          ScopeType.GLOBAL,
          "OIDC Group Claim",
          "Claim in the ID token containing the list of groups. Default value: \"groups\"",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Boolean> disableV1APIToken =
      new ConfKeyInfo<>(
          "yb.user.disable_v1_api_token",
          ScopeType.GLOBAL,
          "Disable V1 API Token",
          "Disable support for V1 API Token",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Boolean> enableRFChange =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.enable_rf_change",
          ScopeType.GLOBAL,
          "Enable RF Change For Existing Universes",
          "Enable RF change for existing universes through edit universe flow",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL, ConfKeyTags.FEATURE_FLAG));
  public static final ConfKeyInfo<Integer> waitForK8sGFlagSyncSec =
      new ConfKeyInfo<>(
          "yb.kubernetes.wait_for_gflag_sync_sec",
          ScopeType.GLOBAL,
          "Wait for GFlag Sync in K8s universe",
          "Wait for GFlag Sync in K8s universe",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableMetricsTimezone =
      new ConfKeyInfo<>(
          "yb.ui.metrics.enable_timezone",
          ScopeType.GLOBAL,
          "Enable viewing metrics in timezone selected at the metrics page",
          "Enable viewing metrics in timezone selected at the metrics page and will be preserved at"
              + " session level",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipYbaMinVersionCheck =
      new ConfKeyInfo<>(
          "yb.skip_yba_min_version_check",
          ScopeType.GLOBAL,
          "Skip YBA Minimum Version Check",
          "Skip YBA Minimum Version Check when adding a new YugabyteDB Release.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enablePathStyleAccess =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.enable_path_style_access",
          ScopeType.GLOBAL,
          "Enable Path Access Style for Amazon S3",
          "Enable Path Access Style for Amazon S3, mainly used when configuring S3 compatible"
              + " storage.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableChunkedEncoding =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.enable_chunked_encoding",
          ScopeType.GLOBAL,
          "Enable Chunked Encoding for Amazon S3",
          "Enable Chunked Encoding for Amazon S3, mainly used when configuring S3 compatible"
              + " storage.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> k8sYbaRestoreSkipDumpFileDelete =
      new ConfKeyInfo<>(
          "yb.ha.k8s_restore_skip_dump_file_delete",
          ScopeType.GLOBAL,
          "Restore YBA postgres metadata during Yugaware container restart",
          "Restore YBA postgres metadata during Yugaware container restart",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> nodeAgentServerCertExpiryNotice =
      new ConfKeyInfo<>(
          "yb.node_agent.server_cert_expiry_notice",
          ScopeType.GLOBAL,
          "Node Agent Server Cert Expiry Notice",
          "Duration to start notifying about expiry before node agent server cert actually expires",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> nodeAgentEnableMessageCompression =
      new ConfKeyInfo<>(
          "yb.node_agent.enable_message_compression",
          ScopeType.GLOBAL,
          "Enable Node Agent Message Compression",
          "Enable compression for message sent over node agent channel.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableTaskRuntimeInfoOnRetry =
      new ConfKeyInfo<>(
          "yb.task.enable_task_runtime_info_on_retry",
          ScopeType.GLOBAL,
          "Enable Task Runtime Info on Retry",
          "Use the runtime info from the previously failed task on retry",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> gcpBlobDeleteRetryCount =
      new ConfKeyInfo<>(
          "yb.gcp.blob_delete_retry_count",
          ScopeType.GLOBAL,
          "GCP Blob Delete Retry Count",
          "Number of times to retry deleting blobs in GCP. This is used to handle the case where"
              + " the blob deletion fails due to some transient error.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> nodeAgentConnectionCacheSize =
      new ConfKeyInfo<>(
          "yb.node_agent.connection_cache_size",
          ScopeType.GLOBAL,
          "Node Agent Client Connection Cache Size",
          "Cache size for node agent client connections",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> nodeAgentIgnoreConnectionCacheSize =
      new ConfKeyInfo<>(
          "yb.node_agent.ignore_connection_cache_size",
          ScopeType.GLOBAL,
          "Ignore Node Agent Client Connection Cache Size",
          "Ignore the cache size (limit) for node agent client connections",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> nodeAgentConnectTimeout =
      new ConfKeyInfo<>(
          "yb.node_agent.connect_timeout",
          ScopeType.GLOBAL,
          "Node Agent Client Connection Time-out",
          "Client connection time-out for node agent.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> nodeAgentIdleConnectionTimeout =
      new ConfKeyInfo<>(
          "yb.node_agent.idle_connection_timeout",
          ScopeType.GLOBAL,
          "Node Agent Client Idle Connection Time-out",
          "Client idle connection timeout for node agent.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> nodeAgentConnectionKeepAliveTime =
      new ConfKeyInfo<>(
          "yb.node_agent.connection_keep_alive_time",
          ScopeType.GLOBAL,
          "Node Agent Client Keep Alive Time",
          "Client connection keep-alive time for node agent.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> nodeAgentConnectionKeepAliveTimeout =
      new ConfKeyInfo<>(
          "yb.node_agent.connection_keep_alive_timeout",
          ScopeType.GLOBAL,
          "Node Agent Client Keep Alive Time-out",
          "Client connection keep-alive timeout for node agent.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> nodeAgentDescribePollDeadline =
      new ConfKeyInfo<>(
          "yb.node_agent.describe_poll_deadline",
          ScopeType.GLOBAL,
          "Node Agent Describe Poll Deadline",
          "Node agent describe polling deadline.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowCloudVolumeEncryption =
      new ConfKeyInfo<>(
          "yb.universe.allow_cloud_volume_encryption",
          ScopeType.GLOBAL,
          "Allow Cloud Volume Encryption feature",
          "Allows enabling the volume encryption feature for new universes. Currently only"
              + " supported for AWS universes.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableYbcBackgroundUpgrade =
      new ConfKeyInfo<>(
          "ybc.upgrade.enable_background_upgrade",
          ScopeType.GLOBAL,
          "Enable YBC Background Upgrade",
          "Enable background upgrade for YBC.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipRuntimeGflagValidation =
      new ConfKeyInfo<>(
          "yb.skip_runtime_gflag_validation",
          ScopeType.GLOBAL,
          "Skip Runtime GFlag validation before cluster operations.",
          "Skip Runtime GFlag validation before cluster operations.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<List> capacityReservationOperationsAzure =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation_supported_operations_azure",
          ScopeType.GLOBAL,
          "Capacity reservations operations for azure",
          "List of operations that use capacity reservation in azure",
          ConfDataType.StringListType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> ybcSuccessMarkerDownloadTimeoutSecs =
      new ConfKeyInfo<>(
          "ybc.success_marker_download_timeout_secs",
          ScopeType.GLOBAL,
          "Timeout for backup success marker download",
          "Timeout for backup success marker download from backup location",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<List> capacityReservationOperationsAws =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation_supported_operations_aws",
          ScopeType.GLOBAL,
          "Capacity reservations operations for aws",
          "List of operations that use capacity reservation in aws",
          ConfDataType.StringListType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<List> capacityReservationOperationsGcp =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation_supported_operations_gcp",
          ScopeType.GLOBAL,
          "Capacity reservations operations for gcp",
          "List of operations that use capacity reservation in gcp",
          ConfDataType.StringListType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<List> capacityReservationOperationsOci =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation_supported_operations_oci",
          ScopeType.GLOBAL,
          "Capacity reservations operations for oci",
          "List of operations that use capacity reservation in oci",
          ConfDataType.StringListType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> verifyGFlagsOnNodeDuringUpgrade =
      new ConfKeyInfo<>(
          "yb.task.verify_gflags_on_node",
          ScopeType.GLOBAL,
          "Verify actual gflags state on node before upgrade",
          "Verify actual gflags state on node before upgrade",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableEditAutoRollback =
      new ConfKeyInfo<>(
          "yb.task.enable_edit_auto_rollback",
          ScopeType.GLOBAL,
          "Enable Performing Automatic Rollback of Edit Operation",
          "Enable performing automatic rollback of edit operation (if possible)",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowEditUniverseRollback =
      new ConfKeyInfo<>(
          "yb.task.allow_edit_universe_rollback",
          ScopeType.GLOBAL,
          "Allow Rollback of Edit Universe Tasks",
          "Allow rolling back a failed edit universe task (VM and Kubernetes) via the task"
              + " rollback API",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowAddNodeRollback =
      new ConfKeyInfo<>(
          "yb.task.allow_add_node_rollback",
          ScopeType.GLOBAL,
          "Allow Rollback of Add Node Tasks",
          "Allow rolling back a failed add-node-to-universe task via the task rollback API."
              + " Rollback is limited to the window before tserver start / raft join; Kubernetes"
              + " is out of scope.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowGFlagsUpgradeRollback =
      new ConfKeyInfo<>(
          "yb.task.allow_gflags_upgrade_rollback",
          ScopeType.GLOBAL,
          "Allow Rollback of GFlags Upgrade Tasks",
          "Allow rolling back a failed VM gflags upgrade task via the task rollback API. Refused"
              + " when the upgrade changed an AutoFlag.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowResizeNodeRollback =
      new ConfKeyInfo<>(
          "yb.task.allow_resize_node_rollback",
          ScopeType.GLOBAL,
          "Allow Rollback of Resize Node Tasks",
          "Allow rolling back a failed resize node task via the task rollback API. Kubernetes"
              + " and disk-size shrink are out of scope; IOPS/throughput revert during the cloud"
              + " disk-modify cooldown window is rejected.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipResizeNodeRollbackCooldown =
      new ConfKeyInfo<>(
          "yb.task.skip_resize_node_rollback_cooldown",
          ScopeType.GLOBAL,
          "Skip Cloud Disk-modify Cooldown Check on Resize Node Rollback",
          "Bypass the cloud disk-modify cooldown gate when submitting or executing a resize node"
              + " rollback. The cooldown protects against cloud-side rejection of IOPS/throughput"
              + " reverts; enable only when the operator has independently confirmed the window"
              + " has expired or the cloud will accept the reverse modify.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableContinuousPlatformBackups =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.continuous_platform_backups",
          ScopeType.GLOBAL,
          "Enable new YBA platform backup and restore UI",
          "Exposes a new subtab on the platform administration page where users can enable"
              + " automated platform backups.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableSigningRegion =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.enable_signing_region",
          ScopeType.GLOBAL,
          "Enable Signing Region",
          "Enable AWS signing region for S3 access",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableCrossCloudFederatedIam =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.enable_cross_cloud_federated_iam",
          ScopeType.GLOBAL,
          "Enable Cross-Cloud Federated IAM",
          "Exposes the cross-cloud federated IAM fields on the provider and backup storage"
              + " configuration pages. Off by default while the feature is in preview; a provider"
              + " or storage config that already has it set keeps working regardless.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableMultiProviderUi =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.enable_multi_provider_ui",
          ScopeType.GLOBAL,
          "Enable Multi-Provider Universe Creation UI",
          "Shows the multi-provider selection and per-provider placement and hardware steps in the"
              + " create universe wizard. Display only; the universe API is unaffected.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableS3BackupProxy =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.enable_s3_backup_proxy",
          ScopeType.GLOBAL,
          "Enable S3 Backup Proxy",
          "Enable proxy configuration for S3 backup storage",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> capacityReservationMaxRetries =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation.max_retries",
          ScopeType.GLOBAL,
          "Max retries for capacity reservation",
          "Max retries for capacity reservation",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> capacityReservationRetrySeconds =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation.retry_delay_seconds",
          ScopeType.GLOBAL,
          "Wait( in seconds ) between each retry for capacity reservation failures",
          "Wait( in seconds ) between each retry for capacity reservation failures",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> allowYbaRestoreWithUniverses =
      new ConfKeyInfo<>(
          "yb.yba_backup.allow_restore_with_universes",
          ScopeType.GLOBAL,
          "Allow YBA Restore With Universes",
          "Allow YBA restore from one time restore or continuous backup when existing universes are"
              + " present",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowYbaRestoreWithOldBackup =
      new ConfKeyInfo<>(
          "yb.yba_backup.allow_restore_with_old_backup",
          ScopeType.GLOBAL,
          "Allow YBA Restore With Old Backup",
          "Allow YBA restore from one time restore or continuous backup when backup file is more"
              + " than 1 day old",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<List> accessLogExcludeRegex =
      new ConfKeyInfo<>(
          "yb.log.access.exclude_regex",
          ScopeType.GLOBAL,
          "List of 'METHOD uri' regexes to exclude from the access log",
          "List of 'METHOD uri' regexes which we don't print in access log, like 'GET"
              + " \\/some\\/path\\/.+",
          ConfDataType.StringListType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> logWSRequests =
      new ConfKeyInfo<>(
          "yb.log.logWSRequests",
          ScopeType.GLOBAL,
          "Log WS Requests",
          "When enabled, logs outgoing WS client request details (method, URL, proxy host) at debug"
              + " level",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> allowLocalLoginWithSso =
      new ConfKeyInfo<>(
          "yb.security.allow_local_login_with_sso",
          ScopeType.GLOBAL,
          "Allow Local Login with SSO",
          "Allow local user login with SSO enabled. when disabled, only superAdmin can login using"
              + " local credentials.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> nodeAgentServerRequestLogLevel =
      new ConfKeyInfo<>(
          "yb.node_agent.server.request_log_level",
          ScopeType.GLOBAL,
          "Node Agent Server Log Level Per Request",
          "Log level for Node Agent server per request (0 for debug, -1 for default)",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> disablePlatformHARestoreTransaction =
      new ConfKeyInfo<>(
          "yb.ha.disable_platform_ha_restore_transaction",
          ScopeType.GLOBAL,
          "Disable Platform HA Restore Transaction",
          "Disable running platform HA restore operations in a transaction",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> nodeAgentUpgradeRestartWaitTime =
      new ConfKeyInfo<>(
          "yb.node_agent.upgrade_restart_wait_time",
          ScopeType.GLOBAL,
          "Node Agent Upgrade Restart Wait Time",
          "Maximum time to wait for node agent to restart after an upgrade",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  // File Collection configs (Internal - for troubleshooting APIs)
  public static final ConfKeyInfo<Duration> fileCollectionDownloadTimeout =
      new ConfKeyInfo<>(
          "yb.file_collection.download_timeout",
          ScopeType.GLOBAL,
          "File Collection Download Timeout",
          "Maximum time to wait for downloading collected files from all DB nodes",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> fileCollectionNodeDownloadTimeout =
      new ConfKeyInfo<>(
          "yb.file_collection.node_download_timeout",
          ScopeType.GLOBAL,
          "File Collection Per-Node Download Timeout",
          "Maximum time to wait for downloading collected files from a single DB node",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> fileCollectionCleanupTimeout =
      new ConfKeyInfo<>(
          "yb.file_collection.cleanup_timeout",
          ScopeType.GLOBAL,
          "File Collection Cleanup Timeout",
          "Maximum time to wait for cleaning up collected files from DB nodes",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableConnectivityMetricCollection =
      new ConfKeyInfo<>(
          "yb.metrics.enable_connectivity_metric_collection",
          ScopeType.GLOBAL,
          "Enable Connectivity Metric Collection",
          "Enable connectivity metric collection for all universes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableNonRestartGFlagUpgradeOption =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.enable_non_restart_gflag_upgrade_option",
          ScopeType.GLOBAL,
          "Enable Non-Restart GFlag Upgrade Option",
          "Enable the option to upgrade GFlags without restarting the nodes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowExistingDuplicateAz =
      new ConfKeyInfo<>(
          "yb.provider.allow_existing_duplicate_az",
          ScopeType.GLOBAL,
          "Allow Duplicates in Existing AZs",
          "Allow duplicates in already existing availability zones",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> disableYnpNodePreflightCheck =
      new ConfKeyInfo<>(
          "yb.node_agent.disable_ynp_node_preflight_check",
          ScopeType.GLOBAL,
          "Disable YNP Node Preflight Check",
          "Disable preflight check in YNP node agent provision",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableYnpVersionCheck =
      new ConfKeyInfo<>(
          "yb.node_agent.enable_ynp_version_check",
          ScopeType.GLOBAL,
          "Enable YNP Version Check",
          "Enable YNP version check when adding nodes to a universe."
              + " When enabled, the node's YNP major version must match the expected version.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> bgRedactAuditBatchSize =
      new ConfKeyInfo<>(
          "yb.audit.bg_redact_audit_batch_size",
          ScopeType.GLOBAL,
          "Background Redaction Batch Size for Audit",
          "Batch size for redacting secrets from audit entries",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> bgRedactAuditInterval =
      new ConfKeyInfo<>(
          "yb.audit.bg_redact_audit_interval",
          ScopeType.GLOBAL,
          "Background Redaction Interval for Audit",
          "Background interval for redacting secrets from audit entries",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> tabletsMovementVerificationTimeoutSec =
      new ConfKeyInfo<>(
          "yb.task.tablets_movement_verification_timeout_secs",
          ScopeType.GLOBAL,
          "Timeout for checking till tablets are moved away from the node",
          "Timeout for checking till tablets are moved away from the node.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> allowIncorrectTablespaces =
      new ConfKeyInfo<>(
          "yb.checks.allow_incorrect_tablespaces",
          ScopeType.GLOBAL,
          "Allow having incorrect tablespaces after edit operations",
          "Allow having incorrect tablespaces after edit operations.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> automaticTablespaceUpdate =
      new ConfKeyInfo<>(
          "yb.task.automatic_tablespace_update",
          ScopeType.GLOBAL,
          "Allow YBA to update tablespaces automatically during edit operations",
          "Allow YBA to update tablespaces automatically during edit operations.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> tablespaceMoveWithTemporary =
      new ConfKeyInfo<>(
          "yb.task.tablespace_move_with_temporary",
          ScopeType.GLOBAL,
          "Whether to move tables using temporary partition",
          "When tablespace update is required, tables are moved to new tablespace through temporary"
              + " tablespace.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> editUniverseV2UiEnabled =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.enable_new_universe_experience",
          ScopeType.GLOBAL,
          "Enable new Universe experience",
          "Enable new Universe experience in UI",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> gcpCapacityReservationGcEnabled =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation.gcp_gc_enabled",
          ScopeType.GLOBAL,
          "Whether to enable GCP capacity reservation garbage collection",
          "Whether to enable GCP capacity reservation garbage collection",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> gcpCapacityReservationGcInterval =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation.gcp_gc_interval",
          ScopeType.GLOBAL,
          "Interval for GCP capacity reservation garbage collection",
          "Interval for GCP capacity reservation garbage collection",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> gcpCapacityReservationGcEmptyAge =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation.gcp_gc_empty_reservation_age",
          ScopeType.GLOBAL,
          "Age after which empty GCP capacity reservations are garbage collected",
          "Minimum age of an unused (empty) GCP capacity reservation before the background"
              + " garbage collector may delete it. Fully utilized reservations are deleted"
              + " immediately regardless of age.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> gcpCapacityReservationTtl =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation.gcp_ttl",
          ScopeType.GLOBAL,
          "Time to live for GCP capacity reservation",
          "Time to live for GCP capacity reservation",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> awsCapacityReservationTtl =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation.aws_ttl",
          ScopeType.GLOBAL,
          "Time to live for AWS capacity reservation",
          "Time to live for AWS capacity reservation. Reservations are created with a limited"
              + " end date so AWS auto-releases them after this duration.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> ociCapacityReservationTimeout =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation.oci_timeout",
          ScopeType.GLOBAL,
          "Timeout for OCI capacity reservation operations",
          "Maximum time to wait for an OCI capacity reservation to become active, or to be"
              + " detached from its instances and deleted.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> ociCapacityReservationPollInterval =
      new ConfKeyInfo<>(
          "yb.task.capacity_reservation.oci_poll_interval",
          ScopeType.GLOBAL,
          "Poll interval for OCI capacity reservation state",
          "Interval between polls of OCI capacity reservation state",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> paMemoryPerNodeAdvancedObservabilityMb =
      new ConfKeyInfo<>(
          "yb.pa.memory_per_node_advanced_observability_mb",
          ScopeType.GLOBAL,
          "Memory per node for advanced observability",
          "Estimated memory usage per node when advanced observability is enabled (in MB). Used"
              + " to precheck YBA node memory headroom before enabling advanced observability.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> paMemoryPerNodePaCollectorMb =
      new ConfKeyInfo<>(
          "yb.pa.memory_per_node_pa_collector_mb",
          ScopeType.GLOBAL,
          "Memory per node for PA collector",
          "Estimated memory usage per node when PA collector is enabled without advanced"
              + " observability (in MB). Used to precheck YBA node memory headroom before enabling"
              + " PA collection.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> aeonIngestKeyLifetime =
      new ConfKeyInfo<>(
          "yb.pa.aeon.ingest_key_lifetime",
          ScopeType.GLOBAL,
          "Aeon ingest key lifetime",
          "How long the integration keys YBA mints for an Aeon integration stay valid. YBA replaces"
              + " a key once half of this has passed.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipPaMemoryValidation =
      new ConfKeyInfo<>(
          "yb.pa.skip_memory_validation",
          ScopeType.GLOBAL,
          "Skip PA Collector memory validation",
          "Skip memory availability validation when enabling Performance Advisor Collection",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> paAdvancedMetricsEnabled =
      new ConfKeyInfo<>(
          "yb.pa.advanced_metrics.enabled",
          ScopeType.GLOBAL,
          "Perf Advisor metrics for every universe",
          "When enabled, the universe Monitoring tab shows Perf Advisor's metrics view instead of"
              + " YBA's wherever the embedded PA Collector is enabled. Every non-paused universe"
              + " not registered with Perf Advisor is registered with collection off, so no"
              + " troubleshooting data is collected for it.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> paEmbeddedUiReverseProxyEnabled =
      new ConfKeyInfo<>(
          "yb.pa.embedded_ui.reverse_proxy.enabled",
          ScopeType.GLOBAL,
          "Reverse-proxy API calls from embedded PA Collector UI via YBA",
          "When true, embedded PA Collector UI traffic is proxied through YBA (same origin)"
              + " so YBA performs all authentication and universe RBAC; requires PA Collector to"
              + " accept the X-AUTH-TP-API-TOKEN service token as full user-request auth.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> showNewUniverseUIToEveryone =
      new ConfKeyInfo<>(
          "yb.ui.enable_new_universe_experience_for_all_users",
          ScopeType.GLOBAL,
          "Enable new universe experience for all users",
          "Enable new universe experience for all users",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> nodeAgentDescribeMaxOutputBufferLines =
      new ConfKeyInfo<>(
          "yb.node_agent.max_describe_output_buffer_lines",
          ScopeType.GLOBAL,
          "Node Agent Max Describe Output Buffer Lines",
          "Maximum number of lines to buffer in memory for node agent describe output",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipStorageConfigValidation =
      new ConfKeyInfo<>(
          "yb.storage_config.skip_validation",
          ScopeType.GLOBAL,
          "Skip storage config validation",
          "Skip the storage config validators that reach out to the backup storage to check"
              + " credentials and bucket access, on config create and edit. Escape hatch for"
              + " storage that YBA itself cannot reach. Field level validation, the config name"
              + " conflict and the read-only backup location check still apply, and non-storage"
              + " configs are unaffected.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> storageConfigValidationTimeout =
      new ConfKeyInfo<>(
          "yb.storage_config.validation_timeout",
          ScopeType.GLOBAL,
          "Storage config validation timeout",
          "How long the storage check of a storage config created or validated through the v2 API"
              + " may take to reach the backup storage before it fails as timed out.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> taskExecutorShutdownMaxWaitTime =
      new ConfKeyInfo<>(
          "yb.task_executor.shutdown_max_wait_time",
          ScopeType.GLOBAL,
          "Task Executor Shutdown Max Wait Time",
          "Maximum time to wait for task executor to shutdown gracefully before forcefully"
              + " terminating it",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> createYbStorageDb =
      new ConfKeyInfo<>(
          "yb.universe.create_yb_storage_db",
          ScopeType.GLOBAL,
          "Create yb_storage database on universe creation",
          "When enabled, universe creation creates the yb_storage YSQL database used by the amp"
              + " controller, if it does not already exist.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> nodeAgentHealthCheckerDisabled =
      new ConfKeyInfo<>(
          "yb.node_agent.health_checker.disabled",
          ScopeType.GLOBAL,
          "Node Agent Health Checker Disabled",
          "Node agent checker offloaded to run asynchronously on its own schedule",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> multicloudEnabled =
      new ConfKeyInfo<>(
          "yb.multicloud.enabled",
          ScopeType.GLOBAL,
          "Enable multi-cloud schema (non-k8s)",
          "When enabled, all internal logic will use multicloud schema."
              + "V1 API still pretend to use old schema.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> conditionalGetEnabled =
      new ConfKeyInfo<>(
          "yb.api.conditional_get.enabled",
          ScopeType.GLOBAL,
          "HTTP conditional GET (ETag / 304)",
          "When enabled, eligible single-resource GET endpoints may return 304 Not Modified when"
              + " the client sends a matching If-None-Match ETag, skipping heavy response"
              + " construction. When disabled, those endpoints always return a full 200 body.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC, ConfKeyTags.FEATURE_FLAG));
  public static final ConfKeyInfo<Duration> idempotencyKeyRetention =
      new ConfKeyInfo<>(
          "yb.api.idempotency.retention",
          ScopeType.GLOBAL,
          "Idempotency key retention",
          "How long the response of a request sent with an Idempotency-Key header is kept for"
              + " replay. A retry with the same key after this period runs the operation again.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
}
