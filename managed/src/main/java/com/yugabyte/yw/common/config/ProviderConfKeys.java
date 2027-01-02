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
import com.yugabyte.yw.common.config.ConfKeyInfo.ConfKeyTags;
import com.yugabyte.yw.forms.RuntimeConfigFormData.ScopedConfig.ScopeType;
import java.time.Duration;

public class ProviderConfKeys extends RuntimeConfigKeysModule {

  public static final ConfKeyInfo<Boolean> allowUnsupportedInstances =
      new ConfKeyInfo<>(
          "yb.internal.allow_unsupported_instances",
          ScopeType.PROVIDER,
          "Allow Unsupported Instances",
          "Enabling removes supported instance type filtering on AWS providers.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> defaultAwsInstanceType =
      new ConfKeyInfo<>(
          "yb.aws.default_instance_type",
          ScopeType.PROVIDER,
          "Default AWS Instance Type",
          "Default AWS Instance Type",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> defaultGcpInstanceType =
      new ConfKeyInfo<>(
          "yb.gcp.default_instance_type",
          ScopeType.PROVIDER,
          "Default GCP Instance Type",
          "Default GCP Instance Type",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> defaultAzureInstanceType =
      new ConfKeyInfo<>(
          "yb.azure.default_instance_type",
          ScopeType.PROVIDER,
          "Default Azure Instance Type",
          "Default Azure Instance Type",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> defaultKubInstanceType =
      new ConfKeyInfo<>(
          "yb.kubernetes.default_instance_type",
          ScopeType.PROVIDER,
          "Default Kubernetes Instance Type",
          "Default Kubernetes Instance Type",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> defaultAwsStorageType =
      new ConfKeyInfo<>(
          "yb.aws.storage.default_storage_type",
          ScopeType.PROVIDER,
          "Default AWS Storage Type",
          "Default AWS Storage Type",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> defaultGcpStorageType =
      new ConfKeyInfo<>(
          "yb.gcp.storage.default_storage_type",
          ScopeType.PROVIDER,
          "Default GCP Storage Type",
          "Default GCP Storage Type",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> defaultAzureStorageType =
      new ConfKeyInfo<>(
          "yb.azure.storage.default_storage_type",
          ScopeType.PROVIDER,
          "Default Azure Storage Type",
          "Default Azure Storage Type",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> universeBootScript =
      new ConfKeyInfo<>(
          "yb.universe_boot_script",
          ScopeType.PROVIDER,
          "Universe Boot Script",
          "Custom script to run on VM boot during universe provisioning",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  /**
   * @deprecated Constant value. Remove this after moving to YNP pre-flight checks completely.
   */
  @Deprecated
  public static final ConfKeyInfo<String> minPyVer =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.min_python_version",
          ScopeType.PROVIDER,
          "Min Python Version (inclusive)",
          "",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  /**
   * @deprecated Constant value. Remove this after moving to YNP pre-flight checks completely.
   */
  @Deprecated
  public static final ConfKeyInfo<String> maxPyVer =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.max_python_version",
          ScopeType.PROVIDER,
          "Max Python Version (exclusive)",
          "",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Integer> defaultAwsVolumeCount =
      new ConfKeyInfo<>(
          "yb.aws.default_volume_count",
          ScopeType.PROVIDER,
          "Default AWS Volume Count",
          "Default AWS Volume Count",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> defaultAwsVolumeSize =
      new ConfKeyInfo<>(
          "yb.aws.default_volume_size_gb",
          ScopeType.PROVIDER,
          "Default AWS Volume Size",
          "Default AWS Volume Size",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> defaultGcpVolumeSize =
      new ConfKeyInfo<>(
          "yb.gcp.default_volume_size_gb",
          ScopeType.PROVIDER,
          "Default GCP Volume Size",
          "Default GCP Volume Size",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> defaultAzureVolumeSize =
      new ConfKeyInfo<>(
          "yb.azure.default_volume_size_gb",
          ScopeType.PROVIDER,
          "Default Azure Volume Size",
          "Default Azure Volume Size",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> defaultKubernetesVolumeCount =
      new ConfKeyInfo<>(
          "yb.kubernetes.default_volume_count",
          ScopeType.PROVIDER,
          "Default Kubernetes Volume Count",
          "Default Kubernetes Volume Count",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> defaultKubernetesVolumeSize =
      new ConfKeyInfo<>(
          "yb.kubernetes.default_volume_size_gb",
          ScopeType.PROVIDER,
          "Default Kubernetes Volume Size",
          "Default Kubernetes Volume Size",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> defaultKubernetesCpuCores =
      new ConfKeyInfo<>(
          "yb.kubernetes.default_cpu_cores",
          ScopeType.PROVIDER,
          "Default Kubernetes CPU cores",
          "Default Kubernetes CPU cores",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> minKubernetesCpuCores =
      new ConfKeyInfo<>(
          "yb.kubernetes.min_cpu_cores",
          ScopeType.PROVIDER,
          "Minimum Kubernetes CPU cores",
          "Minimum Kubernetes CPU cores",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> maxKubernetesCpuCores =
      new ConfKeyInfo<>(
          "yb.kubernetes.max_cpu_cores",
          ScopeType.PROVIDER,
          "Maximum Kubernetes CPU cores",
          "Maximum Kubernetes CPU cores",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> defaultKubernetesMemorySize =
      new ConfKeyInfo<>(
          "yb.kubernetes.default_memory_size_gb",
          ScopeType.PROVIDER,
          "Default Kubernetes Memory Size",
          "Default Kubernetes Memory Size",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> minKubernetesMemorySize =
      new ConfKeyInfo<>(
          "yb.kubernetes.min_memory_size_gb",
          ScopeType.PROVIDER,
          "Minimum Kubernetes Memory Size",
          "Minimum Kubernetes Memory Size",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> maxKubernetesMemorySize =
      new ConfKeyInfo<>(
          "yb.kubernetes.max_memory_size_gb",
          ScopeType.PROVIDER,
          "Maximum Kubernetes Memory Size",
          "Maximum Kubernetes Memory Size",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  /**
   * @deprecated Constant value. Remove this after moving to YNP pre-flight checks completely.
   */
  @Deprecated
  public static final ConfKeyInfo<String> user =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.user",
          ScopeType.PROVIDER,
          "User",
          "",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  /**
   * @deprecated Constant value. Remove this after moving to YNP pre-flight checks completely.
   */
  @Deprecated
  public static final ConfKeyInfo<String> userGroup =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.user_group",
          ScopeType.PROVIDER,
          "User Group",
          "",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Integer> minPrometheusSpaceGb =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.min_prometheus_space_gb",
          ScopeType.PROVIDER,
          "Min Prometheus Space GB",
          "",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> minTempDirSpaceGb =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.min_tmp_dir_space_gb",
          ScopeType.PROVIDER,
          "Min Temp Dir Space GB",
          "",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> minHomeDirSpaceGb =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.min_home_dir_space_gb",
          ScopeType.PROVIDER,
          "Min Home Space GB",
          "",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> minMountPointDirSpaceGb =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.min_mount_point_dir_space_gb",
          ScopeType.PROVIDER,
          "Min Mount Point Dir Space GB",
          "",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  /**
   * @deprecated Constant value. Remove this after moving to YNP pre-flight checks completely.
   */
  @Deprecated
  public static final ConfKeyInfo<String> ulimitCore =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.ulimit_core",
          ScopeType.PROVIDER,
          "ulimit core ",
          "",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  /**
   * @deprecated Constant value. Remove this after moving to YNP pre-flight checks completely.
   */
  @Deprecated
  public static final ConfKeyInfo<String> ulimitOpenFiles =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.ulimit_open_files",
          ScopeType.PROVIDER,
          "ulimit open files",
          "",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  /**
   * @deprecated Constant value. Remove this after moving to YNP pre-flight checks completely.
   */
  @Deprecated
  public static final ConfKeyInfo<String> ulimitUserProcesses =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.ulimit_user_processes",
          ScopeType.PROVIDER,
          "ulimit user processes",
          "",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  /**
   * @deprecated Constant value. Remove this after moving to YNP pre-flight checks completely.
   */
  @Deprecated
  public static final ConfKeyInfo<Integer> swappiness =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.swappiness",
          ScopeType.PROVIDER,
          "swappiness",
          "",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  /**
   * @deprecated Constant value. Remove this after moving to YNP pre-flight checks completely.
   */
  @Deprecated
  public static final ConfKeyInfo<Integer> sshTimeout =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.ssh_timeout",
          ScopeType.PROVIDER,
          "SSH connection timeout",
          "",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  /**
   * @deprecated Constant value. Remove this after moving to YNP pre-flight checks completely.
   */
  @Deprecated
  public static final ConfKeyInfo<Integer> vmMaxMemCount =
      new ConfKeyInfo<>(
          "yb.node_agent.preflight_checks.vm_max_map_count",
          ScopeType.PROVIDER,
          "VM max map count",
          "Max count of memory-mapped regions allowed in the system.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Boolean> useSpotInstances =
      new ConfKeyInfo<>(
          "yb.use_spot_instances",
          ScopeType.PROVIDER,
          "Use Spot Instances",
          "Use spot instances instead of On-Demand during universe creation",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> removeStaleLaunchKeyOnVmImageUpgrade =
      new ConfKeyInfo<>(
          "yb.provider.vm_image_upgrade_remove_stale_launch_key",
          ScopeType.PROVIDER,
          "Remove stale launch key on VM image upgrade",
          "After a VM image upgrade on AWS or Azure, remove the node's launch key from"
              + " authorized_keys when it is no longer the universe's access key. The new root"
              + " volume otherwise brings it back after an access key rotation.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<String> remoteTmpDirectory =
      new ConfKeyInfo<>(
          "yb.filepaths.remoteTmpDirectory",
          ScopeType.PROVIDER,
          "Remote tmp directory",
          "A remote temporary directory should be used for performing operations on nodes within"
              + " the provider scope.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipTmpDirGflagConsistencyCheck =
      new ConfKeyInfo<>(
          "yb.filepaths.skip_tmp_dir_gflag_consistency_check",
          ScopeType.PROVIDER,
          "Skip tmp_dir gflag consistency check",
          "When true, skips the on-prem create-universe precheck that requires provider"
              + " remoteTmpDirectory to match master/tserver tmp_dir gflags.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> operationStatusPollingInterval =
      new ConfKeyInfo<>(
          "yb.gcp.operations.status_polling_interval",
          ScopeType.PROVIDER,
          "Polling interval for GCP Opertion status",
          "Interval to poll the status of an ongoing GCP resource creation operation.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> operationTimeoutInterval =
      new ConfKeyInfo<>(
          "yb.gcp.operations.timeout_interval",
          ScopeType.PROVIDER,
          "GCP Operation Timeout interval",
          "Timeout interval to wait for GCP resource creation operations to complete sucessfully.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> ybcListenOnAllInterfacesK8s =
      new ConfKeyInfo<>(
          "yb.ybc_flags.listen_on_all_interfaces_k8s",
          ScopeType.PROVIDER,
          "Make YBC listen on 0.0.0.0",
          "Makes YBC bind on all network interfaces",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> azureVmCustomParams =
      new ConfKeyInfo<>(
          "yb.azure.custom_params.vm",
          ScopeType.PROVIDER,
          "Azure Virtual Machine Params blob",
          "Custom JSON of Azure parameters to apply on top of virtual machine creation.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> azureDiskCustomParams =
      new ConfKeyInfo<>(
          "yb.azure.custom_params.disk",
          ScopeType.PROVIDER,
          "Azure Disk Params blob",
          "Custom JSON of Azure parameters to apply on top of data disk creation.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> azureNetworkCustomParams =
      new ConfKeyInfo<>(
          "yb.azure.custom_params.network",
          ScopeType.PROVIDER,
          "Azure Network Interface Params blob",
          "Custom JSON of Azure parameters to apply on top of network interface creation.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Boolean> azureIgnorePlan =
      new ConfKeyInfo<>(
          "yb.azure.vm.ignore_plan",
          ScopeType.PROVIDER,
          "Ignore VM plan information",
          "Skip passing in any plan information when creating virtual machine, even if found.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Boolean> showPremiumV2StorageType =
      new ConfKeyInfo<>(
          "yb.azure.show_premiumv2_storage_type",
          ScopeType.PROVIDER,
          "Show Premium V2 storage type",
          "Show Premium V2 storage type during create/edit universe flow.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<String> awsNodeInstanceProfile =
      new ConfKeyInfo<>(
          "yb.aws.node_instance_profile",
          ScopeType.PROVIDER,
          "Default AWS node instance profile",
          "ARN of the IAM instance profile to attach to universe nodes when the universe does not"
              + " specify one.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<String> gcpNodeInstanceTemplate =
      new ConfKeyInfo<>(
          "yb.gcp.node_instance_template",
          ScopeType.PROVIDER,
          "Default GCP node instance template",
          "Name of the instance template to create universe nodes from when the provider region"
              + " does not specify one.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Boolean> gcpUseOsLoginSshUser =
      new ConfKeyInfo<>(
          "yb.gcp.use_os_login_ssh_user",
          ScopeType.PROVIDER,
          "Use the OS Login user as the GCP SSH user",
          "When a GCP provider that uses host credentials is created without an SSH user, or a"
              + " Linux version is added to it without one, set the SSH user to the OS Login POSIX"
              + " username of the YBA host's service account instead of the default SSH user. An"
              + " SSH user given in the request is kept.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<String> monitoredMountRoots =
      new ConfKeyInfo<>(
          "yb.provider.monitored_mount_roots",
          ScopeType.PROVIDER,
          "Monitored mount roots",
          "Mount roots, which we show on the merics dashboard and which we're alerting on.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<String> ybopsFaultInjectedPaths =
      new ConfKeyInfo<>(
          "yb.internal.ybops_fault_injected_paths",
          ScopeType.PROVIDER,
          "Enable ybops fault injection",
          "Enable ybobs fault injection for module paths with failure rate.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Boolean> otelCollectorEnabled =
      new ConfKeyInfo<>(
          "yb.universe.otel_collector_enabled",
          ScopeType.PROVIDER,
          "Enable OpenTelemetry Collector",
          "Enables OpenTelemetry Collector installation on DB nodes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Duration> waitForYQLRetryDuration =
      new ConfKeyInfo<>(
          "yb.wait_for_yqlserver_retry",
          ScopeType.PROVIDER,
          "Duration between retries while waiting for ysql to come up",
          "Duration between retries while waiting for ysql to come up",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Boolean> geoPartitioningEnabled =
      new ConfKeyInfo<>(
          "yb.universe.geo_partitioning_enabled",
          ScopeType.PROVIDER,
          "Enable Geo-partitioning",
          "Enables geo-partitioning for universes created with this provider.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Boolean> managedLoadBalancerEnabled =
      new ConfKeyInfo<>(
          "yb.universe.managed_load_balancer_enabled",
          ScopeType.PROVIDER,
          "Enable managed load balancers",
          "Lets universes created with this provider ask YBA to create and manage a private load"
              + " balancer. Preview.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Boolean> ybcEnabledForProvider =
      new ConfKeyInfo<>(
          "ybc.provider.enabled",
          ScopeType.PROVIDER,
          "Enable YBC",
          "Enable YBC for universes created with this provider",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Integer> otelCollectorMetricsPort =
      new ConfKeyInfo<>(
          "yb.universe.otel_collector_metrics_port",
          ScopeType.PROVIDER,
          "Configure OpenTelemetry metrics port",
          "OpenTelemetry metrics port",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> k8sUniverseDefaultServiceScope =
      new ConfKeyInfo<>(
          "yb.universe.default_service_scope_for_k8s",
          ScopeType.PROVIDER,
          "Default service scope for K8s universe",
          "The default service scope for K8s service endpoints. Can be AZ/Namespaced. 'AZ' will"
              + " create a service in each Availability zone, whereas 'Namespaced' will create one"
              + " service per Namespace",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Boolean> showHyperdiskStorageType =
      new ConfKeyInfo<>(
          "yb.gcp.show_hyperdisks_storage_type",
          ScopeType.PROVIDER,
          "Show Hyperdisk storage types",
          "Show Hyperdisk storage types during create/edit universe flow.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> configureClockboundInCloudProvisioning =
      new ConfKeyInfo<>(
          "yb.provider.configure_clockbound_cloud_provisioning",
          ScopeType.PROVIDER,
          "Configure Clockbound when using cloud providers",
          "Configure clockbound when creating cloud provider based Universes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Boolean> enableEarlyoomByDefaultForProvider =
      new ConfKeyInfo<>(
          "yb.node_agent.enable_earlyoom_by_default",
          ScopeType.PROVIDER,
          "Enable earlyoom by default",
          "Enable earlyoom during provisioning",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<String> earlyoomDefaultArgs =
      new ConfKeyInfo<>(
          "yb.node_agent.earlyoom_default_args",
          ScopeType.PROVIDER,
          "Default earlyoom arguments",
          "Default earlyoom arguments",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableEarlyoomOnOSUpgrade =
      new ConfKeyInfo<>(
          "yb.node_agent.enable_earlyoom_on_os_upgrade",
          ScopeType.PROVIDER,
          "Whether to install and enable earlyoom during OS upgrade",
          "Whether to install and enable earlyoom during OS upgrade (for old universes)",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> gcpConnectionDrainingTimeout =
      new ConfKeyInfo<>(
          "yb.gcp.operations.connection_draining_timeout",
          ScopeType.PROVIDER,
          "GCP Connection Draining Timeout",
          "Set the connection draining timeout for the GCP load balancer.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableCapacityReservationAzure =
      new ConfKeyInfo<>(
          "yb.task.enable_capacity_reservation_azure",
          ScopeType.PROVIDER,
          "Enable capacity reservations for azure",
          "Enable capacity reservations for azure for tasks that need new nodes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableCapacityReservationAws =
      new ConfKeyInfo<>(
          "yb.task.enable_capacity_reservation_aws",
          ScopeType.PROVIDER,
          "Enable capacity reservations for AWS",
          "Enable capacity reservations for AWS for tasks that need new nodes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableCgroupConfiguration =
      new ConfKeyInfo<>(
          "yb.node_agent.enable_cgroup_configuration",
          ScopeType.PROVIDER,
          "Enable cgroup configuration",
          "When true, TServer CPU cgroup isolation is configured during provisioning and"
              + " configure-server. Only effective when user-level systemd is in use.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> useSystemLevelSystemd =
      new ConfKeyInfo<>(
          "yb.node_agent.use_system_level_systemd",
          ScopeType.PROVIDER,
          "Use System Level Systemd",
          "Use system-level systemd instead of user-level systemd for service management",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> ynpProvisionTimeout =
      new ConfKeyInfo<>(
          "yb.node_agent.ynp_provision_timeout",
          ScopeType.PROVIDER,
          "YNP provisioning timeout",
          "Maximum time the YNP provisioning command may run on a node before it is aborted."
              + " Without a bound, a provisioning step that hangs on the node (a package manager"
              + " waiting on a lock, an unanswered metadata request) holds the whole universe task"
              + " open indefinitely. Raise it for slow images or air-gapped repositories.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> ynpSetupTimeout =
      new ConfKeyInfo<>(
          "yb.node_agent.ynp_setup_timeout",
          ScopeType.PROVIDER,
          "YNP setup timeout",
          "Maximum time the YNP setup step (uploading and extracting the node-agent package) may"
              + " run on a node before it is aborted.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableCapacityReservationGcp =
      new ConfKeyInfo<>(
          "yb.task.enable_capacity_reservation_gcp",
          ScopeType.PROVIDER,
          "Enable capacity reservations for GCP",
          "Enable capacity reservations for GCP for tasks that need new nodes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> ybUserHomeOverride =
      new ConfKeyInfo<>(
          "yb.internal.yb_user_home_override",
          ScopeType.PROVIDER,
          "YB User Home Override",
          "Custom home directory for the yb user for CSPs and sudo onprem mainly for testing"
              + " purposes",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> allowYnpManagedProviderEdit =
      new ConfKeyInfo<>(
          "yb.provider.allow_ynp_managed_provider_edit",
          ScopeType.PROVIDER,
          "Allow Editing YNP Managed Provider",
          "Allow users to change the configuration of an on-prem provider created by YNP. Use only"
              + " as a workaround when YNP cannot apply a needed change, because changes made here"
              + " are not applied to the nodes that are already provisioned.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> nodeAgentUseUniverseCertificatesOnInstall =
      new ConfKeyInfo<>(
          "yb.node_agent.use_universe_certificates_on_install",
          ScopeType.PROVIDER,
          "Use Universe Certificates in Node Agent Installation",
          "Use universe certificates in new node agent installation instead of the default"
              + " certificates. Existing node agents will not be affected until they are"
              + " reinstalled during tasks like OS Image Upgrade, Reprovisioning node etc",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> storeInstanceTypeDiskLimits =
      new ConfKeyInfo<>(
          "yb.provider.store_instance_type_disk_limits",
          ScopeType.PROVIDER,
          "Store Disk Limits of Instance Types",
          "Store the baseline disk IOPS and throughput of each instance type. They are looked up"
              + " when instance types are refreshed, and again on universe creation for types that"
              + " have none. On AWS and Azure this makes extra cloud API calls, which can slow down"
              + " refresh. On AWS a refresh fails if the lookup fails, turn this off to skip it. On"
              + " universe creation they run in the background. GCP makes no API calls.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
}
