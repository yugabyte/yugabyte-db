// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.Util.SYSTEM_PLATFORM_DB;
import static com.yugabyte.yw.common.Util.WRITE_READ_TABLE;
import static com.yugabyte.yw.common.Util.getUUIDRepresentation;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.BooleanNode;
import com.google.api.client.util.Throwables;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.base.Strings;
import com.google.common.collect.ArrayListMultimap;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.google.common.collect.Multimap;
import com.google.common.collect.Sets;
import com.google.common.collect.Streams;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.ITask;
import com.yugabyte.yw.commissioner.NodeAgentEnabler;
import com.yugabyte.yw.commissioner.TaskExecutor.RunnableTask;
import com.yugabyte.yw.commissioner.TaskExecutor.SubTaskGroup;
import com.yugabyte.yw.commissioner.UserTaskDetails;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.KubernetesTaskBase.KubernetesPlacement;
import com.yugabyte.yw.commissioner.tasks.UniverseDefinitionTaskBase.PortType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.params.ServerSubTaskParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.*;
import com.yugabyte.yw.commissioner.tasks.subtasks.ManageOtelCollector;
import com.yugabyte.yw.commissioner.tasks.subtasks.check.CheckCpuCgroup;
import com.yugabyte.yw.commissioner.tasks.subtasks.check.CheckGlibc;
import com.yugabyte.yw.commissioner.tasks.subtasks.check.CheckLocale;
import com.yugabyte.yw.commissioner.tasks.subtasks.check.CheckMemory;
import com.yugabyte.yw.commissioner.tasks.subtasks.check.CheckSoftwareVersion;
import com.yugabyte.yw.commissioner.tasks.subtasks.check.CheckUpgrade;
import com.yugabyte.yw.commissioner.tasks.subtasks.check.CheckXUniverseAutoFlags;
import com.yugabyte.yw.commissioner.tasks.subtasks.check.PGUpgradeTServerCheck;
import com.yugabyte.yw.commissioner.tasks.subtasks.nodes.UpdateNodeProcess;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.ChangeXClusterRole;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.DeleteBootstrapIds;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.DeleteReplication;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.DeleteReplicationOnSource;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.DeleteXClusterBackupRestoreEntries;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.DeleteXClusterConfigEntry;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.DeleteXClusterTableConfigEntry;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.PromoteSecondaryConfigToMainConfig;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.ResetXClusterConfigEntry;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.SetDrStates;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.UpdateDrConfigParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.XClusterConfigModifyTables;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.XClusterConfigSetStatus;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.XClusterConfigUpdateMasterAddresses;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.XClusterInfoPersist;
import com.yugabyte.yw.commissioner.tasks.subtasks.xcluster.XClusterNetworkConnectivityCheck;
import com.yugabyte.yw.common.DeltaEvaluator;
import com.yugabyte.yw.common.DnsManager;
import com.yugabyte.yw.common.DrConfigStates;
import com.yugabyte.yw.common.DrConfigStates.SourceUniverseState;
import com.yugabyte.yw.common.DrConfigStates.TargetUniverseState;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeAgentManager;
import com.yugabyte.yw.common.NodeDetailsArrayComparator;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.NodeUIApiHelper;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.ReleaseContainer;
import com.yugabyte.yw.common.RetryTaskUntilCondition;
import com.yugabyte.yw.common.ScheduleUtil;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.UniverseInProgressException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.common.audit.otel.OtelCollectorUtil;
import com.yugabyte.yw.common.backuprestore.BackupUtil;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupNodeRetriever;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil;
import com.yugabyte.yw.common.backuprestore.ybc.YbcManager;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.certmgmt.RpcClientCert;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.common.gflags.AutoFlagUtil;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.kms.util.EncryptionAtRestUtil;
import com.yugabyte.yw.common.nodeui.DumpEntitiesResponse;
import com.yugabyte.yw.common.operator.KubernetesOperatorStatusUpdater;
import com.yugabyte.yw.common.pa.PaRegistrationMode;
import com.yugabyte.yw.common.rollback.TaskRollbackModule;
import com.yugabyte.yw.common.utils.ManagedLoadBalancerUtil;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.forms.BulkImportParams;
import com.yugabyte.yw.forms.CertsRotateParams;
import com.yugabyte.yw.forms.CreatePitrConfigParams;
import com.yugabyte.yw.forms.DrConfigCreateForm;
import com.yugabyte.yw.forms.DrConfigTaskParams;
import com.yugabyte.yw.forms.ITaskParams;
import com.yugabyte.yw.forms.RestoreBackupParams;
import com.yugabyte.yw.forms.RestoreBackupParams.BackupStorageInfo;
import com.yugabyte.yw.forms.RestoreSnapshotScheduleParams;
import com.yugabyte.yw.forms.TableInfoForm.NamespaceInfoResp;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.SoftwareUpgradeState;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeTaskSubType;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeTaskType;
import com.yugabyte.yw.forms.XClusterConfigCreateFormData;
import com.yugabyte.yw.forms.XClusterConfigTaskParams;
import com.yugabyte.yw.forms.YbcThrottleParameters;
import com.yugabyte.yw.forms.backuprestore.BackupScheduleTaskParams;
import com.yugabyte.yw.metrics.MetricQueryHelper;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.Backup.BackupCategory;
import com.yugabyte.yw.models.Backup.BackupState;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.DrConfig;
import com.yugabyte.yw.models.HighAvailabilityConfig;
import com.yugabyte.yw.models.KmsHistory;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.PitrConfig;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Restore;
import com.yugabyte.yw.models.Schedule;
import com.yugabyte.yw.models.Schedule.State;
import com.yugabyte.yw.models.ScheduleTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Universe.UniverseUpdater;
import com.yugabyte.yw.models.Universe.UniverseUpdaterConfig;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.XClusterConfig.ConfigType;
import com.yugabyte.yw.models.XClusterConfig.XClusterConfigStatusType;
import com.yugabyte.yw.models.helpers.ClusterAZ;
import com.yugabyte.yw.models.helpers.ColumnDetails;
import com.yugabyte.yw.models.helpers.ColumnDetails.YQLDataType;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.LoadBalancerConfig;
import com.yugabyte.yw.models.helpers.LoadBalancerPlacement;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancer;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancerState;
import com.yugabyte.yw.models.helpers.MetricSourceState;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.MasterState;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.NodeStatus;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TableDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import io.ebean.Model;
import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Base64;
import java.util.Collection;
import java.util.Collections;
import java.util.Comparator;
import java.util.Date;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.BiConsumer;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.function.Predicate;
import java.util.function.Supplier;
import java.util.stream.Collectors;
import java.util.stream.IntStream;
import java.util.stream.Stream;
import javax.annotation.Nullable;
import javax.inject.Inject;
import javax.validation.constraints.NotNull;
import lombok.Builder;
import lombok.Getter;
import lombok.Setter;
import lombok.Singular;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.collections4.MapUtils;
import org.apache.commons.lang3.StringUtils;
import org.joda.time.DateTime;
import org.slf4j.MDC;
import org.yb.ColumnSchema.SortOrder;
import org.yb.CommonTypes;
import org.yb.CommonTypes.TableType;
import org.yb.cdc.CdcConsumer.XClusterRole;
import org.yb.client.GetTableSchemaResponse;
import org.yb.client.ListLiveTabletServersResponse;
import org.yb.client.ListMasterRaftPeersResponse;
import org.yb.client.ListNamespacesResponse;
import org.yb.client.ListTablesResponse;
import org.yb.client.ModifyClusterConfigIncrementVersion;
import org.yb.client.YBClient;
import org.yb.client.YBClientApi;
import org.yb.master.MasterDdlOuterClass;
import org.yb.master.MasterTypes;
import org.yb.util.PeerInfo;
import org.yb.util.TabletServerInfo;
import org.yb.ybc.ControllerFlagsSetRequest;
import play.libs.Json;
import play.mvc.Http;
import reactor.core.Exceptions;

@Slf4j
public abstract class UniverseTaskBase extends AbstractTaskBase {

  @Builder
  @Getter
  public static class AllowedTasks {
    private boolean restricted;
    private boolean rerun;
    private TaskType lockedTaskType;
    // Allowed task types.
    @Singular private Set<TaskType> taskTypes;

    public static AllowedTasks.AllowedTasksBuilder builder() {
      return new CustomBuilder();
    }

    private static class CustomBuilder extends AllowedTasks.AllowedTasksBuilder {
      @Override
      public CustomBuilder taskTypes(Collection<? extends TaskType> taskTypes) {
        taskTypes.stream().forEach(t -> super.taskType(t));
        return this;
      }
    }
  }

  // Tasks that modify cluster placement.
  // If one of such tasks is failed, we should not allow starting most of other tasks,
  // until failed task is retried.
  // The default of yb.task.universe_unlock_retry_timeout.
  private static final Duration UNLOCK_RETRY_TIMEOUT_FALLBACK = Duration.ofMinutes(2);

  private static final Set<TaskType> PLACEMENT_MODIFICATION_TASKS =
      ImmutableSet.of(
          TaskType.CreateUniverse,
          TaskType.CreateKubernetesUniverse,
          TaskType.ReadOnlyClusterCreate,
          TaskType.ReadOnlyClusterDelete,
          TaskType.ReadOnlyKubernetesClusterCreate,
          TaskType.ReadOnlyKubernetesClusterDelete,
          TaskType.AddNodeToUniverse,
          TaskType.RemoveNodeFromUniverse,
          TaskType.DeleteNodeFromUniverse,
          TaskType.EditUniverse,
          TaskType.ReplaceNodeInUniverse,
          TaskType.ReleaseInstanceFromUniverse,
          TaskType.StartNodeInUniverse,
          TaskType.StopNodeInUniverse,
          TaskType.ResizeNode,
          TaskType.KubernetesOverridesUpgrade,
          TaskType.GFlagsKubernetesUpgrade,
          TaskType.UpdateProxyConfig,
          TaskType.SoftwareKubernetesUpgrade,
          TaskType.SoftwareKubernetesUpgradeYB,
          TaskType.EditKubernetesUniverse,
          TaskType.RestartUniverseKubernetesUpgrade,
          TaskType.CertsRotateKubernetesUpgrade,
          TaskType.GFlagsUpgrade,
          TaskType.SoftwareUpgrade,
          TaskType.SoftwareUpgradeYB,
          TaskType.FinalizeUpgrade,
          TaskType.FinalizeKubernetesUpgrade,
          TaskType.RollbackUpgrade,
          TaskType.RollbackKubernetesUpgrade,
          TaskType.RollbackEditUniverse,
          TaskType.RollbackEditKubernetesUniverse,
          TaskType.RollbackAddNodeToUniverse,
          TaskType.RollbackResizeNode,
          TaskType.RollbackGFlagsUpgrade,
          TaskType.RestartUniverse,
          TaskType.RebootNodeInUniverse,
          TaskType.VMImageUpgrade,
          TaskType.ThirdpartySoftwareUpgrade,
          TaskType.CertsRotate,
          TaskType.TlsToggle,
          TaskType.TlsToggleKubernetes,
          TaskType.MasterFailover,
          TaskType.SyncMasterAddresses,
          TaskType.PauseUniverse,
          TaskType.ResumeUniverse,
          TaskType.PauseXClusterUniverses,
          TaskType.ResumeXClusterUniverses,
          TaskType.DecommissionNode,
          TaskType.ProvisionUniverseNodes);

  // Tasks that are allowed to run if cluster placement modification task failed. None of them may
  // be a placement modification task: one would take over the failed task's placement lock and
  // rollback checkpoint.
  // This mapping blocks/allows actions on the UI done by a mapping defined in
  // UNIVERSE_ACTION_TO_FROZEN_TASK_MAP in "./managed/ui/src/redesign/helpers/constants.ts".
  private static final Set<TaskType> SAFE_TO_RUN_IF_UNIVERSE_BROKEN =
      ImmutableSet.of(
          TaskType.CreateBackup,
          TaskType.BackupUniverse,
          TaskType.MultiTableBackup,
          TaskType.RestoreBackup,
          TaskType.CreatePitrConfig,
          TaskType.DeletePitrConfig,
          TaskType.CreateXClusterConfig,
          TaskType.EditXClusterConfig,
          TaskType.DeleteXClusterConfig,
          TaskType.RestartXClusterConfig,
          TaskType.SyncXClusterConfig,
          TaskType.CreateDrConfig,
          TaskType.SetTablesDrConfig,
          TaskType.RestartDrConfig,
          TaskType.EditDrConfig,
          TaskType.SwitchoverDrConfig,
          TaskType.FailoverDrConfig,
          TaskType.SyncDrConfig,
          TaskType.DeleteDrConfig,
          TaskType.DestroyUniverse,
          TaskType.DestroyKubernetesUniverse,
          TaskType.ReinstallNodeAgent,
          TaskType.UpgradeNodeAgent,
          TaskType.CreateSupportBundle,
          TaskType.CreateSupportBundleV2,
          TaskType.CreateBackupSchedule,
          TaskType.CreateBackupScheduleKubernetes,
          TaskType.EditBackupSchedule,
          TaskType.EditBackupScheduleKubernetes,
          TaskType.DeleteBackupSchedule,
          TaskType.DeleteBackupScheduleKubernetes,
          TaskType.EnableNodeAgentInUniverse,
          TaskType.UpdateYbcThrottleFlags,
          TaskType.UpdateK8sYbcThrottleFlags);

  private static final Set<TaskType> SKIP_CONSISTENCY_CHECK_TASKS =
      ImmutableSet.of(
          TaskType.CreateBackup,
          TaskType.CreateBackupSchedule,
          TaskType.CreateBackupScheduleKubernetes,
          TaskType.CreateKubernetesUniverse,
          TaskType.CreateSupportBundle,
          TaskType.CreateSupportBundleV2,
          TaskType.CreateUniverse,
          TaskType.BackupUniverse,
          TaskType.DeleteBackupSchedule,
          TaskType.DeleteBackupScheduleKubernetes,
          TaskType.DeleteDrConfig,
          TaskType.DeletePitrConfig,
          TaskType.DeleteXClusterConfig,
          TaskType.DestroyUniverse,
          TaskType.DestroyKubernetesUniverse,
          TaskType.EditBackupSchedule,
          TaskType.EditBackupScheduleKubernetes,
          TaskType.MultiTableBackup,
          TaskType.ResumeKubernetesUniverse,
          TaskType.ReadOnlyClusterDelete,
          TaskType.FailoverDrConfig,
          TaskType.ResumeUniverse,
          TaskType.MigrateUniverse,
          TaskType.UpdateYbcThrottleFlags,
          TaskType.UpdateK8sYbcThrottleFlags);

  private static final Set<TaskType> RERUNNABLE_PLACEMENT_MODIFICATION_TASKS =
      ImmutableSet.of(
          TaskType.GFlagsUpgrade,
          TaskType.RestartUniverse,
          TaskType.VMImageUpgrade,
          TaskType.GFlagsKubernetesUpgrade,
          TaskType.KubernetesOverridesUpgrade,
          TaskType.UpdateProxyConfig,
          TaskType.EditKubernetesUniverse /* Partially allowing this for resource spec changes */,
          TaskType.PauseUniverse /* TODO Validate this, added for YBM only */,
          TaskType.ResumeUniverse /* TODO Validate this, added for YBM only */,
          TaskType.PauseXClusterUniverses /* TODO Validate this, added for YBM only */,
          TaskType.ResumeXClusterUniverses /* TODO Validate this, added for YBM only */);

  private static final Set<TaskType> SOFTWARE_UPGRADE_ROLLBACK_TASKS =
      ImmutableSet.of(TaskType.RollbackKubernetesUpgrade, TaskType.RollbackUpgrade);

  private static final Set<TaskType> ROLLBACK_SUPPORTED_SOFTWARE_UPGRADE_TASKS =
      ImmutableSet.of(TaskType.SoftwareKubernetesUpgradeYB, TaskType.SoftwareUpgradeYB);

  /** Tasks allowed while a canary software upgrade is paused at a checkpoint. */
  private static final Set<TaskType> TASKS_ALLOWED_DURING_CANARY_PAUSE =
      ImmutableSet.of(
          TaskType.SoftwareUpgradeYB,
          TaskType.SoftwareKubernetesUpgradeYB,
          TaskType.RollbackUpgrade,
          TaskType.RollbackKubernetesUpgrade,
          TaskType.DestroyUniverse,
          TaskType.DestroyKubernetesUniverse);

  protected Set<UUID> lockedXClusterUniversesUuidSet = null;

  protected static final String MIN_WRITE_READ_TABLE_CREATION_RELEASE = "2.6.0.0";

  protected String ysqlPassword;
  protected String ycqlPassword;
  private String ysqlCurrentPassword = Util.DEFAULT_YSQL_PASSWORD;
  private String ysqlUsername = Util.DEFAULT_YSQL_USERNAME;
  private String ycqlCurrentPassword = Util.DEFAULT_YCQL_PASSWORD;
  private String ycqlUsername = Util.DEFAULT_YCQL_USERNAME;
  private String ysqlDb = Util.YUGABYTE_DB;

  protected YbcBackupNodeRetriever ybcBackupNodeRetriever;

  public enum VersionCheckMode {
    NEVER,
    ALWAYS,
    HA_ONLY
  }

  // Enum for specifying the server type.
  public enum ServerType {
    MASTER,
    TSERVER,
    CONTROLLER,
    // TODO: Replace all YQLServer with YCQLserver
    YQLSERVER,
    YSQLSERVER,
    REDISSERVER,
    EITHER
  }

  public static final String DUMP_ENTITIES_URL_SUFFIX = "/dump-entities";
  public static final String TABLET_REPLICATION_URL_SUFFIX = "/api/v1/tablet-replication";
  public static final String LEADERLESS_TABLETS_KEY = "leaderless_tablets";

  @Inject
  protected UniverseTaskBase(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  private final AtomicReference<ExecutionContext> executionContext = new AtomicReference<>();

  /** Ensures MarkRollbackUnsafe is enqueued only once per task build. */
  private boolean markRollbackUnsafeAdded;

  public class ExecutionContext {
    private final UUID universeUuid;
    private final boolean blacklistLeaders;
    private final int leaderBacklistWaitTimeMs;
    private final Duration waitForServerReadyTimeout;
    private final Duration waitForServerReadyStallTimeout;
    private final boolean followerLagCheckEnabled;
    private boolean loadBalancerOff = false;
    private final Map<UUID, UniverseUpdaterConfig> lockedUniverses = new ConcurrentHashMap<>();
    private final AtomicReference<Set<NodeDetails>> masterNodes = new AtomicReference<>();
    @Getter @Setter private SubTaskGroup precheckTaskGroup;

    ExecutionContext() {
      this.universeUuid = taskParams().getUniverseUUID();
      Universe universe = Universe.getOrBadRequest(this.universeUuid);
      blacklistLeaders =
          confGetter.getConfForScope(universe, UniverseConfKeys.ybUpgradeBlacklistLeaders);

      leaderBacklistWaitTimeMs =
          confGetter.getConfForScope(universe, UniverseConfKeys.ybUpgradeBlacklistLeaderWaitTimeMs);

      followerLagCheckEnabled =
          confGetter.getConfForScope(universe, UniverseConfKeys.followerLagCheckEnabled);

      waitForServerReadyTimeout =
          confGetter.getConfForScope(universe, UniverseConfKeys.waitForServerReadyTimeout);

      waitForServerReadyStallTimeout =
          confGetter.getConfForScope(universe, UniverseConfKeys.waitForServerReadyStallTimeout);
    }

    public boolean isLoadBalancerOff() {
      return loadBalancerOff;
    }

    public boolean isBlacklistLeaders() {
      return blacklistLeaders;
    }

    public boolean isFollowerLagCheckEnabled() {
      return followerLagCheckEnabled;
    }

    public Duration getWaitForServerReadyTimeout() {
      return waitForServerReadyTimeout;
    }

    public Duration getWaitForServerReadyStallTimeout() {
      return waitForServerReadyStallTimeout;
    }

    public void lockUniverse(UUID universeUUID, UniverseUpdaterConfig config) {
      lockedUniverses.put(universeUUID, config);
    }

    public UniverseUpdaterConfig getUniverseUpdaterConfig(UUID universeUUID) {
      return lockedUniverses.get(universeUUID);
    }

    public boolean isUniverseLocked(UUID universeUUID) {
      return lockedUniverses.containsKey(universeUUID);
    }

    public void unlockUniverse(UUID universeUUID) {
      lockedUniverses.remove(universeUUID);
    }

    public void setMasterNodes(Set<NodeDetails> nodes) {
      masterNodes.set(ImmutableSet.copyOf(Objects.requireNonNull(nodes)));
    }

    // A supplier is evaluated late when the subtask is run. Initially, when a subtask is created
    // the node may not have IP.
    public Supplier<String> getMasterAddrsSupplier() {
      // Take the current set of the masters when this is invoked.
      final Set<NodeDetails> nodes = masterNodes.get();
      if (CollectionUtils.isEmpty(nodes)) {
        return null;
      }
      return () -> {
        // Refresh the nodes from the DB to get IPs.
        Universe universe = Universe.getOrBadRequest(universeUuid);
        // TODO cloudEnabled is supposed to be a static config but this is read from runtime config
        // to make itests work.
        boolean cloudEnabled =
            confGetter.getConfForScope(
                Customer.get(universe.getCustomerId()), CustomerConfKeys.cloudEnabled);
        return universe.getHostPortsString(
            universe.getNodes().stream().filter(n -> nodes.contains(n)).collect(Collectors.toSet()),
            ServerType.MASTER,
            PortType.RPC,
            cloudEnabled);
      };
    }

    public void removeMasterNode(NodeDetails node) {
      masterNodes.getAndUpdate(
          v -> {
            if (v != null) {
              Set<NodeDetails> nodes = new HashSet<>(v);
              nodes.remove(node);
              return Collections.unmodifiableSet(nodes);
            }
            return null;
          });
    }

    public void addMasterNode(NodeDetails node) {
      masterNodes.getAndUpdate(
          v -> {
            Set<NodeDetails> nodes = v == null ? new HashSet<>() : new HashSet<>(v);
            nodes.add(node);
            return Collections.unmodifiableSet(nodes);
          });
    }
  }

  // The task params.
  @Override
  protected UniverseTaskParams taskParams() {
    return (UniverseTaskParams) taskParams;
  }

  protected Consumer<Universe> getAdditionalValidator() {
    TaskType taskType = getTaskExecutor().getTaskType(getClass());
    Consumer<Universe> releaseValidator =
        universe -> {
          if (!SAFE_TO_RUN_IF_UNIVERSE_BROKEN.contains(taskType)
              && confGetter.getConfForScope(universe, UniverseConfKeys.validateLocalRelease)) {
            if (!validateLocalFilepath(
                universe,
                releaseManager.getReleaseByVersion(
                    universe
                        .getUniverseDetails()
                        .getPrimaryCluster()
                        .userIntent
                        .ybSoftwareVersion))) {
              throw new PlatformServiceException(
                  INTERNAL_SERVER_ERROR, "Error validating local release for universe.");
            }
          }
        };
    return releaseValidator;
  }

  public static boolean validateLocalFilepath(Universe universe, ReleaseContainer release) {
    if (release == null) {
      String msg =
          String.format("Universe %s does not have valid metadata.", universe.getUniverseUUID());
      log.error(msg);
      return false;
    }
    Architecture arch = universe.getUniverseDetails().arch;
    if (arch != null) {
      try {
        release.getLocalReleasePathStringForArchitecture(arch);
        return true;
      } catch (Exception e) {
        log.error("Error validating local release for universe: {}", e.getMessage(), e);
        return false;
      }
    }
    log.debug(
        "Universe arch not set, falling back to validating all local release artifacts for "
            + "version {}",
        release.getVersion());
    Set<String> localFilePaths = release.getLocalReleasePathStrings();
    for (String path : localFilePaths) {
      Path localPath = Paths.get(path);
      if (!Files.exists(localPath)) {
        String msg =
            String.format(
                "Could not find path %s on system for YB software version %s",
                localPath, release.getVersion());
        log.error(msg);
        return false;
      }
    }
    return true;
  }

  /**
   * Returns the allowed tasks object when the universe is in a frozen failed state.
   *
   * @param placementModificationTaskInfo the task_info for task which froze the universe and
   *     failed.
   * @return the allowed tasks.
   */
  public static AllowedTasks getAllowedTasksOnFailure(TaskInfo placementModificationTaskInfo) {
    // A paused task (e.g. canary software upgrade checkpoint) is not a failure.
    // The paused state is handled separately by validateUniverseState.
    if (placementModificationTaskInfo.getTaskState() == TaskInfo.State.Paused) {
      return AllowedTasks.builder().build();
    }
    TaskType lockedTaskType = placementModificationTaskInfo.getTaskType();
    AllowedTasks.AllowedTasksBuilder builder =
        AllowedTasks.builder().lockedTaskType(lockedTaskType);
    if (PLACEMENT_MODIFICATION_TASKS.contains(lockedTaskType)) {
      builder.restricted(true);
      builder.taskTypes(SAFE_TO_RUN_IF_UNIVERSE_BROKEN);
      if (ROLLBACK_SUPPORTED_SOFTWARE_UPGRADE_TASKS.contains(lockedTaskType)) {
        builder.taskTypes(SOFTWARE_UPGRADE_ROLLBACK_TASKS);
      }
      // 1:1 placement rollback types live next to the Guice bindings. Additive with the rerun
      // path below (EditKubernetesUniverse is rerunnable), so both roll back and rerun stay
      // allowed on a failed K8s edit.
      TaskType rollbackType = TaskRollbackModule.PLACEMENT_ROLLBACK_TASK_TYPES.get(lockedTaskType);
      if (rollbackType != null) {
        builder.taskTypes(ImmutableSet.of(rollbackType));
      }
      if (RERUNNABLE_PLACEMENT_MODIFICATION_TASKS.contains(lockedTaskType)) {
        builder.rerun(true);
        switch (lockedTaskType) {
          case EditKubernetesUniverse:
            if (EditKubernetesUniverse.checkEditKubernetesRerunAllowed(
                placementModificationTaskInfo)) {
              builder.taskType(lockedTaskType);
            }
            break;
          default:
            builder.taskType(lockedTaskType);
        }
      }
    }
    return builder.build();
  }

  /**
   * Returns the allowed task object when the universe is in a frozen failed state. This does not
   * check universe specific states. Consider using {@link #validateAllowedTasksOnFailure(Universe,
   * TaskType)} if universe specific checks are required.
   *
   * @param lockedPlacementModificationTaskUuid the placement modification task UUID.
   * @return the allowed tasks.
   */
  public static AllowedTasks getAllowedTasksOnFailure(UUID lockedPlacementModificationTaskUuid) {
    if (lockedPlacementModificationTaskUuid == null) {
      return AllowedTasks.builder().build();
    }
    Optional<TaskInfo> optional = TaskInfo.maybeGet(lockedPlacementModificationTaskUuid);
    if (!optional.isPresent()) {
      // Just log a message as this should not happen.
      log.warn("Task info record is not found for {}", lockedPlacementModificationTaskUuid);
      return AllowedTasks.builder()
          .restricted(true)
          .taskTypes(SAFE_TO_RUN_IF_UNIVERSE_BROKEN)
          .build();
    }
    return getAllowedTasksOnFailure(optional.get());
  }

  /**
   * Validate and get the allowed tasks on a universe. This also checks universe specific states by
   * calling {@link #checkSafeToRunOnRestriction(Universe, TaskInfo)}.
   *
   * @param universe the given universe.
   * @param taskType the task type to be checked.
   * @return the allowed tasks if validation passes.
   */
  public AllowedTasks validateAllowedTasksOnFailure(Universe universe, TaskType taskType) {
    Consumer<AllowedTasks> errorHandler =
        allowedTasks -> {
          log.error(
              "Task {} cannot be run because a previously failed task {}({}) has frozen the"
                  + " universe",
              getUserTaskUUID(),
              universe.getUniverseDetails().placementModificationTaskUuid,
              allowedTasks.lockedTaskType);
          throw new RuntimeException(
              String.format(
                  "Task %s cannot be run because a previous task %s failed on the universe."
                      + " Please retry the previous task first to fix the universe.",
                  taskType, allowedTasks.lockedTaskType));
        };
    AllowedTasks allowedTasks =
        getAllowedTasksOnFailure(universe.getUniverseDetails().placementModificationTaskUuid);
    if (allowedTasks.isRestricted() && !allowedTasks.getTaskTypes().contains(taskType)) {
      errorHandler.accept(allowedTasks);
    }
    if (universe.getUniverseDetails().placementModificationTaskUuid != null) {
      TaskInfo.maybeGet(universe.getUniverseDetails().placementModificationTaskUuid)
          .ifPresent(
              t -> {
                if (!checkSafeToRunOnRestriction(universe, t, allowedTasks)) {
                  errorHandler.accept(allowedTasks);
                }
              });
    }
    return allowedTasks;
  }

  @Override
  public void validateParams(boolean isFirstTry) {
    TaskType taskType = getTaskExecutor().getTaskType(getClass());
    if (taskType == null) {
      String msg = "TaskType not found for class " + getClass().getCanonicalName();
      log.error(msg);
      throw new IllegalStateException(msg);
    }
    if (taskParams().getUniverseUUID() != null) {
      Universe.maybeGet(taskParams().getUniverseUUID())
          .ifPresent(
              universe -> {
                if (isFirstTry) {
                  validateAllowedTasksOnFailure(universe, taskType);
                  Consumer<Universe> validator = getAdditionalValidator();
                  if (validator != null) {
                    validator.accept(universe);
                  }
                }
                validateUniverseState(universe);
              });
    }
  }

  @Override
  public Duration getQueueWaitTime(TaskType taskType, ITaskParams taskParams) {
    TaskType thisTaskType = getRunnableTask().getTaskType();
    if (thisTaskType == TaskType.CreateBackup
        || thisTaskType == TaskType.EnableNodeAgentInUniverse) {
      if (PLACEMENT_MODIFICATION_TASKS.contains(taskType)) {
        return confGetter.getConfForScope(getUniverse(), UniverseConfKeys.queuedTaskWaitTime);
      }
    }
    if (taskType == TaskType.AddOnClusterDelete
        || taskType == TaskType.DestroyUniverse
        || taskType == TaskType.ReadOnlyClusterDelete
        || taskType == TaskType.DestroyKubernetesUniverse
        || taskType == TaskType.ReadOnlyKubernetesClusterDelete) {
      JsonNode isforceDelete = Json.toJson(taskParams).get("isForceDelete");
      if (isforceDelete != null && !isforceDelete.isNull() && isforceDelete.asBoolean()) {
        if (confGetter.getConfForScope(
            getUniverse(), UniverseConfKeys.taskOverrideForceUniverseLock)) {
          return Duration.ZERO;
        }
        return confGetter.getConfForScope(getUniverse(), UniverseConfKeys.queuedTaskWaitTime);
      }
    }
    // Let the incoming task fail by not allowing queuing.
    return null;
  }

  /**
   * Override this to perform additional universe state check in addition to {@link
   * #validateParams(boolean)}.
   */
  protected void validateUniverseState(Universe universe) {
    TaskType taskType = getTaskExecutor().getTaskType(getClass());
    validateUniverseMigrationPending(taskType, universe);
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    boolean isResumeOrDelete =
        (taskType == TaskType.ResumeUniverse
            || taskType == TaskType.ResumeKubernetesUniverse
            || taskType == TaskType.DestroyUniverse
            || taskType == TaskType.DestroyKubernetesUniverse
            || taskType == TaskType.ResumeXClusterUniverses);
    if (universeDetails.universePaused && !isResumeOrDelete) {
      String msg = "Universe " + universe.getUniverseUUID() + " is currently paused";
      log.error(msg);
      throw new RuntimeException(msg);
    }
    if (universeDetails.softwareUpgradeState
        == UniverseDefinitionTaskParams.SoftwareUpgradeState.Paused) {
      if (!TASKS_ALLOWED_DURING_CANARY_PAUSE.contains(taskType)) {
        String msg =
            "Universe "
                + universe.getUniverseUUID()
                + " has a paused canary software upgrade."
                + " Only rollback or resume of the upgrade is allowed.";
        log.error(msg);
        throw new PlatformServiceException(BAD_REQUEST, msg);
      }
    }
    // If this universe is already being edited, fail the request.
    if (universeDetails.updateInProgress) {
      String msg = "Universe " + universe.getUniverseUUID() + " is already being updated";
      log.error(msg);
      throw new UniverseInProgressException(msg);
    }
  }

  /**
   * Check safe to run task can really be run on top of previously failed Placement modification
   * task.
   */
  protected boolean checkSafeToRunOnRestriction(
      Universe universe, TaskInfo placementModificationTaskInfo, AllowedTasks allowedTasks) {
    return true;
  }

  /**
   * This is first invoked with the universe to create long running async validation subtasks after
   * the universe is locked.
   *
   * @param universe the locked universe.
   */
  protected void createPrecheckTasks(Universe universe) {
    validateUniverseMigrationPending(getRunnableTask().getTaskType(), universe);
  }

  private void validateUniverseMigrationPending(TaskType taskType, Universe universe) {
    if (taskType != null && taskType != TaskType.MigrateUniverse) {
      if (universe.getUniverseDetails().clusters.stream()
          .anyMatch(c -> c.userIntent != null && c.userIntent.getMigrationConfig() != null)) {
        String msg = "Migration is pending for universe " + universe.getName();
        log.error(msg);
        throw new IllegalStateException(msg);
      }
    }
  }

  protected Universe getUniverse() {
    return Universe.getOrBadRequest(taskParams().getUniverseUUID());
  }

  protected ExecutionContext getOrCreateExecutionContext() {
    if (!getUserTaskUUID().equals(getTaskUUID())) {
      log.warn(
          "Execution context is getting created for subtasks {} in task {}",
          getUserTaskUUID(),
          getTaskUUID());
    }
    if (executionContext.get() == null) {
      executionContext.compareAndSet(null, new ExecutionContext());
    }
    return executionContext.get();
  }

  /**
   * For the case of prechecks-only execution, we put all the prechecks into the same task group. So
   * we cache this task group in that case (or create separate group otherwise).
   *
   * @param name - specific name for subtask group if we use separate group.
   * @return
   */
  protected SubTaskGroup doInPrecheckSubTaskGroup(String name, Consumer<SubTaskGroup> consumer) {
    boolean addToRunnableTask = true;
    SubTaskGroup subTaskGroup;
    if (taskParams().isRunOnlyPrechecks()) {
      ExecutionContext context = getOrCreateExecutionContext();
      if (context.precheckTaskGroup == null) {
        context.precheckTaskGroup =
            createSubTaskGroup("AllPreflightChecks", SubTaskGroupType.PreflightChecks);
      }
      subTaskGroup = context.precheckTaskGroup;
      addToRunnableTask = false;
    } else {
      subTaskGroup = createSubTaskGroup(name, SubTaskGroupType.PreflightChecks);
    }
    consumer.accept(subTaskGroup);
    if (addToRunnableTask && subTaskGroup.getSubTaskCount() > 0) {
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
    return subTaskGroup;
  }

  protected boolean isLeaderBlacklistValidRF(NodeDetails nodeDetails) {
    Cluster curCluster = getUniverse().getCluster(nodeDetails.placementUuid);
    if (curCluster == null) {
      return false;
    }
    return curCluster.userIntent.replicationFactor > 1;
  }

  /**
   * User intent for {@code clusterUUID} from current task params (for subclasses of
   * UniverseDefinitionTaskBase) Otherwise the intent persisted on the universe.
   *
   * @param clusterUUID cluster whose intent is required
   * @return pending intent from the task params, or the persisted intent if the cluster is absent
   *     there
   */
  protected UserIntent getUpdatedUserIntent(UUID clusterUUID) {
    if (taskParams() instanceof UniverseDefinitionTaskParams) {
      Cluster cluster = ((UniverseDefinitionTaskParams) taskParams()).getClusterByUuid(clusterUUID);
      if (cluster != null) {
        return cluster.userIntent;
      }
    }
    return getStoredUserIntent(clusterUUID);
  }

  /**
   * User intent persisted on the universe for the primary cluster.
   *
   * @return primary cluster intent as stored on the universe
   */
  protected UserIntent getStoredUserIntent() {
    return getStoredUserIntent(ClusterType.PRIMARY);
  }

  /**
   * User intent persisted on the universe for the single cluster of {@code clusterType}.
   *
   * @param clusterType cluster type to look up; only one cluster of each type is supported
   * @return persisted intent for that cluster type
   * @throws IllegalArgumentException if the universe has no cluster of {@code clusterType}
   */
  protected UserIntent getStoredUserIntent(@NotNull ClusterType clusterType) {
    return getUserIntent(clusterType, getUniverse().getUniverseDetails())
        .orElseThrow(
            () -> new IllegalArgumentException("Cannot find cluster of type " + clusterType));
  }

  /**
   * User intent persisted on the universe for {@code clusterUUID}.
   *
   * @param clusterUUID cluster whose intent is required
   * @return persisted intent for that cluster
   * @throws IllegalStateException if the universe has no cluster with {@code clusterUUID}
   */
  protected UserIntent getStoredUserIntent(@NotNull UUID clusterUUID) {
    Cluster cluster = getUniverse().getUniverseDetails().getClusterByUuid(clusterUUID);
    if (cluster == null) {
      throw new IllegalStateException("Cannot find cluster " + clusterUUID);
    }
    return cluster.userIntent;
  }

  /**
   * Intent to stop or destroy an existing node of {@code universe} with. The intent decides the
   * access key, SSH user and device info, so it must know the node's provider. The stored intent
   * does not while an edit that adds a provider has created nodes but not yet saved its intent;
   * then the pending intent is taken from this task's params, or else from the target state that
   * the edit recorded on the universe (e.g. when a failed edit is followed by a delete).
   */
  protected UserIntent getUserIntentForExistingNode(Universe universe, NodeDetails node) {
    Cluster stored = universe.getCluster(node.placementUuid);
    if (stored != null
        && (node.azUuid == null || stored.searchProviderUUIDByAz(node.azUuid).isPresent())) {
      return stored.userIntent;
    }
    UUID providerUuid =
        node.azUuid == null
            ? null
            : AvailabilityZone.maybeGet(node.azUuid)
                .map(az -> az.getProvider().getUuid())
                .orElse(null);
    UserIntent pending = null;
    if (universe.getUniverseUUID().equals(taskParams().getUniverseUUID())
        && taskParams() instanceof UniverseDefinitionTaskParams) {
      Cluster cluster =
          ((UniverseDefinitionTaskParams) taskParams()).getClusterByUuid(node.placementUuid);
      pending = cluster == null ? null : cluster.userIntent;
    }
    if (pending == null
        || (providerUuid != null && !pending.getAllProviderUUIDs().contains(providerUuid))) {
      StateTransitionDetails transition = universe.getStateTransitionDetails();
      if (transition != null) {
        try {
          Cluster cluster =
              transition.getTargetUniverseDetails().getClusterByUuid(node.placementUuid);
          if (cluster != null) {
            pending = cluster.userIntent;
          }
        } catch (RuntimeException e) {
          log.warn("Cannot read the target state of universe {}", universe.getUniverseUUID(), e);
        }
      }
    }
    return chooseUserIntentForProvider(
        stored == null ? null : stored.userIntent, pending, providerUuid);
  }

  /**
   * Picks the stored intent unless it lacks {@code providerUuid} and the pending intent has it.
   *
   * @throws IllegalStateException if neither intent is present
   */
  @VisibleForTesting
  static UserIntent chooseUserIntentForProvider(
      @Nullable UserIntent stored, @Nullable UserIntent pending, @Nullable UUID providerUuid) {
    if (stored == null) {
      if (pending == null) {
        throw new IllegalStateException("No user intent for the node");
      }
      return pending;
    }
    if (providerUuid == null
        || pending == null
        || stored.getAllProviderUUIDs().contains(providerUuid)
        || !pending.getAllProviderUUIDs().contains(providerUuid)) {
      return stored;
    }
    log.info("Using the pending intent for a node of provider {}", providerUuid);
    return pending;
  }

  /**
   * Intent of the cluster of {@code node} in {@code universe}, which may be another universe than
   * the one this task runs on (e.g. the other side of an xCluster config). Only this task's own
   * universe can have a pending intent in the task params.
   */
  protected UserIntent getUserIntentForNodeOf(Universe universe, NodeDetails node) {
    if (universe.getUniverseUUID().equals(taskParams().getUniverseUUID())) {
      return getUpdatedUserIntent(node.placementUuid);
    }
    return universe.getCluster(node.placementUuid).userIntent;
  }

  /**
   * Pending intents of the clusters of {@code nodes}, by cluster UUID, for subtasks that run before
   * the intent is saved. See {@link #getUpdatedUserIntent(UUID)}.
   *
   * @param nodes nodes whose clusters are needed
   * @return map from cluster UUID to its pending intent
   */
  protected Map<UUID, UserIntent> getUpdatedUserIntentMap(Iterable<NodeDetails> nodes) {
    Map<UUID, UserIntent> userIntentMap = new HashMap<>();
    nodes.forEach(
        node -> userIntentMap.computeIfAbsent(node.placementUuid, this::getUpdatedUserIntent));
    return userIntentMap;
  }

  /**
   * Intents by cluster UUID that a subtask got in its params, or, when it got none (params from
   * before the field existed), the intents of all clusters persisted on the universe.
   *
   * @param userIntentMap the map from the subtask params, may be null
   * @return map from cluster UUID to intent
   */
  protected Map<UUID, UserIntent> getUserIntentMap(@Nullable Map<UUID, UserIntent> userIntentMap) {
    if (userIntentMap != null) {
      return userIntentMap;
    }
    return getUniverse().getUniverseDetails().clusters.stream()
        .collect(Collectors.toMap(c -> c.uuid, c -> c.userIntent));
  }

  protected Optional<UserIntent> getUserIntent(
      ClusterType clusterType, UniverseDefinitionTaskParams udtp) {
    List<Cluster> clusters = udtp.getClusterByType(clusterType);
    if (clusters.isEmpty()) {
      return Optional.empty();
    }
    // Right now we can have only single cluster per type.
    return Optional.of(clusters.iterator().next().userIntent);
  }

  protected void putDateIntoCache(String key) {
    getTaskCache().put(key, Json.toJson(new Date()));
  }

  protected Date getDateFromCache(String key) {
    JsonNode jsonNode = getTaskCache().get(key);
    if (jsonNode != null) {
      return Json.fromJson(jsonNode, Date.class);
    }
    return null;
  }

  protected UniverseUpdater getLockingUniverseUpdater(UniverseUpdaterConfig updaterConfig) {
    TaskType owner = getTaskExecutor().getTaskType(getClass());
    if (owner == null) {
      String msg = "TaskType not found for class " + this.getClass().getCanonicalName();
      log.error(msg);
      throw new IllegalStateException(msg);
    }
    return new UniverseUpdater() {
      @Override
      public void run(Universe universe) {
        if (isFirstTry()) {
          // Universe already has a reference to the last task UUID in case of retry.
          // Check version only when it is a first try.
          verifyUniverseVersion(getConfig().getExpectedUniverseVersion(), universe);
        }
        UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
        boolean isResumeOrDelete =
            (owner == TaskType.ResumeUniverse
                || owner == TaskType.ResumeKubernetesUniverse
                || owner == TaskType.DestroyUniverse
                || owner == TaskType.DestroyKubernetesUniverse
                || owner == TaskType.ResumeXClusterUniverses);
        if (universeDetails.universePaused && !isResumeOrDelete) {
          String msg = "Universe " + universe.getUniverseUUID() + " is currently paused";
          log.error(msg);
          throw new RuntimeException(msg);
        }
        // If this universe is already being edited, fail the request.
        if (universeDetails.updateInProgress) {
          String msg = "Universe " + universe.getUniverseUUID() + " is already being updated";
          log.error(msg);
          throw new UniverseInProgressException(msg);
        }
        // Another universe that this task locks without freezing never records the task, so a
        // retry locks it as the first try did.
        boolean isRetryOnThisUniverse =
            taskParams().getPreviousTaskUUID() != null
                && (getConfig().isFreezeUniverse()
                    || universe.getUniverseUUID().equals(taskParams().getUniverseUUID()));
        if (isRetryOnThisUniverse) {
          // Check this condition only on retry to retain same behavior as before.
          boolean isLastTaskOrLastPlacementTaskRetry = true;
          // For xCluster tasks, don't perform this check because the updatingTaskUUID is not set
          // on one of the participating universes.
          if (!(taskParams() instanceof XClusterConfigTaskParams)) {
            // If the task is retried, check if the task UUID is same as the one in the universe.
            isLastTaskOrLastPlacementTaskRetry =
                Objects.equals(taskParams().getPreviousTaskUUID(), universeDetails.updatingTaskUUID)
                    || Objects.equals(
                        taskParams().getPreviousTaskUUID(),
                        universeDetails.placementModificationTaskUuid);
          }
          if (!isLastTaskOrLastPlacementTaskRetry) {
            String msg =
                "Only the last task " + taskParams().getPreviousTaskUUID() + " can be retried";
            log.error(msg);
            throw new RuntimeException(msg);
          }
        } else if (universeDetails.placementModificationTaskUuid != null) {
          // If we're in the middle of placement modification task (failed and waiting to be
          // retried), only allow subset of safe to execute tasks.
          validateAllowedTasksOnFailure(universe, owner);
        }
        markUniverseUpdateInProgress(owner, universe, getConfig());
      }

      @Override
      public UniverseUpdaterConfig getConfig() {
        return updaterConfig;
      }
    };
  }

  // This performs the reverse of the locking updater.
  protected UniverseUpdater getUnlockingUniverseUpdater(UniverseUpdaterConfig updaterConfig) {
    return new UniverseUpdater() {
      @Override
      public void run(Universe universe) {
        // If this universe is not being edited, fail the request.
        UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
        if (!universeDetails.updateInProgress) {
          String msg = "Universe " + universe.getUniverseUUID() + " is not being edited";
          log.error(msg);
          throw new RuntimeException(msg);
        }
        if (universeDetails.lockingTaskUUID != null
            && !universeDetails.lockingTaskUUID.equals(getUserTaskUUID())) {
          String msg =
              String.format(
                  "Universe %s is locked by a different task %s",
                  universe.getUniverseUUID(), universeDetails.lockingTaskUUID);
          log.error(msg);
          throw new RuntimeException(msg);
        }
        TaskType owner = getTaskExecutor().getTaskType(UniverseTaskBase.this.getClass());
        universeDetails.updateInProgress = false;
        universeDetails.lockingTaskUUID = null;
        if (updaterConfig.isFreezeUniverse()) {
          // The below fields are set inside isFreezeUniverse conditional block in locking updater.
          if (owner != universeDetails.updatingTask
              || !Objects.equals(getUserTaskUUID(), universeDetails.updatingTaskUUID)) {
            String msg =
                String.format(
                    "Universe %s is already locked by a different task %s (%s)",
                    universe.getUniverseUUID(),
                    universeDetails.updatingTask,
                    universeDetails.updatingTaskUUID);
            log.error(msg);
            throw new RuntimeException(msg);
          }
          if (updaterConfig.getCallback() != null) {
            updaterConfig.getCallback().accept(universe);
          }
          boolean clearUpdatingTask =
              universeDetails.updateSucceeded && updaterConfig.isCheckSuccess();

          // TODO When checkSuccess = false, lock and unlock are not reverse of each other, but this
          // existing behaviour is retained to not cause regression.
          if (clearUpdatingTask || updaterConfig.isRollbackPerformed()) {
            // A task allowed on a universe broken by another task keeps that task's checkpoint.
            if (!isPlacementLockHeldByOtherTask(universeDetails)) {
              universe.setStateTransitionDetails(null);
            }
            if (PLACEMENT_MODIFICATION_TASKS.contains(universeDetails.updatingTask)) {
              boolean pausedTask =
                  getTaskExecutor()
                      .maybeGetRunnableTask(getUserTaskUUID())
                      .map(RunnableTask::isPaused)
                      .orElse(false);
              // Keep placementModificationTaskUuid set while paused so resume can match this
              // upgrade.
              if (!pausedTask) {
                universeDetails.placementModificationTaskUuid = null;
                // Do not save the transient state in the universe.
                universeDetails.nodeDetailsSet.forEach(n -> n.masterState = null);
              }
            }
          }
          if (clearUpdatingTask) {
            // Clear the task UUIDs only if the update succeeded.
            universeDetails.updatingTaskUUID = null;
          }
          universeDetails.updatingTask = null;
          universeDetails.autoRollbackPerformed = updaterConfig.isRollbackPerformed();
          log.debug("Autorollback {}", universeDetails.autoRollbackPerformed);
        }
        universe.setUniverseDetails(universeDetails);
      }

      @Override
      public UniverseUpdaterConfig getConfig() {
        return updaterConfig;
      }
    };
  }

  protected UniverseUpdater getFreezeUniverseUpdater(UniverseUpdaterConfig updaterConfig) {
    TaskType owner = getRunnableTask().getTaskInfo().getTaskType();
    if (owner == null) {
      String msg = "User task is not found for class " + this.getClass().getCanonicalName();
      log.error(msg);
      throw new IllegalStateException(msg);
    }
    return new UniverseUpdater() {
      @Override
      public void run(Universe universe) {
        UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
        if (!universeDetails.updateInProgress) {
          String msg = "Universe " + universe.getUniverseUUID() + " is not being updated";
          log.error(msg);
          throw new IllegalStateException(msg);
        }
        if (getUserTaskUUID().equals(universeDetails.updatingTaskUUID)) {
          String msg = "Universe " + universe.getUniverseUUID() + " is already frozen";
          log.error(msg);
          throw new IllegalStateException(msg);
        }
        markUniverseUpdateInProgress(owner, universe, getConfig());
      }

      @Override
      public UniverseUpdaterConfig getConfig() {
        return updaterConfig;
      }
    };
  }

  private void markUniverseUpdateInProgress(
      TaskType owner, Universe universe, UniverseUpdaterConfig updaterConfig) {
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    // This locks the universe.
    universeDetails.updateInProgress = true;
    universeDetails.lockingTaskUUID = getUserTaskUUID();
    if (updaterConfig.isFreezeUniverse()) {
      universeDetails.updatingTask = owner;
      universeDetails.updatingTaskUUID = getUserTaskUUID();
      if (updaterConfig.isCheckSuccess()) {
        if (PLACEMENT_MODIFICATION_TASKS.contains(owner)) {
          universeDetails.placementModificationTaskUuid = getUserTaskUUID();
        }
        universeDetails.updateSucceeded = false;
      }
      Consumer<Universe> callback = updaterConfig.getCallback();
      if (callback != null) {
        callback.accept(universe);
      }
    }
    universe.setUniverseDetails(universeDetails);
  }

  /**
   * verifyUniverseVersion
   *
   * @param universe
   *     <p>This is attempting to flag situations where the UI is operating on a stale copy of the
   *     universe for example, when multiple browsers or users are operating on the same universe.
   *     <p>This assumes that the UI supplies the expectedUniverseVersion in the API call but this
   *     is not always true. If the UI does not supply it, expectedUniverseVersion is set from
   *     universe.version itself so this check is not useful in that case.
   */
  public void verifyUniverseVersion(int expectedUniverseVersion, Universe universe) {
    if (expectedUniverseVersion != -1 && expectedUniverseVersion != universe.getVersion()) {
      String msg =
          "Universe "
              + taskParams().getUniverseUUID()
              + " version "
              + universe.getVersion()
              + ", is different from the expected version of "
              + expectedUniverseVersion
              + ". User "
              + "would have to sumbit the operation from a refreshed top-level universe page.";
      log.error(msg);
      throw new IllegalStateException(msg);
    }
  }

  private Universe lockUniverseForUpdate(UUID universeUuid, UniverseUpdater updater) {
    Universe universe = saveUniverseDetails(universeUuid, updater);
    getOrCreateExecutionContext().lockUniverse(universeUuid, updater.getConfig());
    log.debug("Locked universe {}", universeUuid);
    return universe;
  }

  public SubTaskGroup createManageEncryptionAtRestTask() {
    SubTaskGroup subTaskGroup = null;
    AbstractTaskBase task;
    switch (taskParams().encryptionAtRestConfig.opType) {
      case ENABLE:
        subTaskGroup = createSubTaskGroup("EnableEncryptionAtRest");
        task = createTask(EnableEncryptionAtRest.class);
        EnableEncryptionAtRest.Params enableParams = new EnableEncryptionAtRest.Params();
        enableParams.setUniverseUUID(taskParams().getUniverseUUID());
        enableParams.encryptionAtRestConfig = taskParams().encryptionAtRestConfig;
        task.initialize(enableParams);
        subTaskGroup.addSubTask(task);
        getRunnableTask().addSubTaskGroup(subTaskGroup);
        break;
      case DISABLE:
        subTaskGroup = createSubTaskGroup("DisableEncryptionAtRest");
        task = createTask(DisableEncryptionAtRest.class);
        DisableEncryptionAtRest.Params disableParams = new DisableEncryptionAtRest.Params();
        disableParams.setUniverseUUID(taskParams().getUniverseUUID());
        disableParams.encryptionAtRestConfig = taskParams().encryptionAtRestConfig;
        task.initialize(disableParams);
        subTaskGroup.addSubTask(task);
        getRunnableTask().addSubTaskGroup(subTaskGroup);
        break;
      default:
      case UNDEFINED:
        break;
    }
    return subTaskGroup;
  }

  public SubTaskGroup createSetActiveUniverseKeysTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("SetActiveUniverseKeys");
    SetActiveUniverseKeys task = createTask(SetActiveUniverseKeys.class);
    SetActiveUniverseKeys.Params params = new SetActiveUniverseKeys.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Adds a precheck that fails the task if YBA cannot get the active universe key from KMS. Use it
   * in tasks that stop, start or restart masters, so they do not leave masters without the key.
   */
  protected void createCheckUniverseKeyInKmsTask(Universe universe) {
    // Not EncryptionAtRestUtil.getNumUniverseKeys: it turns a DB error into 0, which would skip
    // the check.
    if (KmsHistory.countUniverseKeysWithActiveMasterKey(universe.getUniverseUUID()) == 0
        || !confGetter.getConfForScope(universe, UniverseConfKeys.kmsUniverseKeyPrecheckEnabled)) {
      return;
    }
    doInPrecheckSubTaskGroup(
        "CheckUniverseKeyInKms",
        subTaskGroup -> {
          CheckUniverseKeyInKms.Params params = new CheckUniverseKeyInKms.Params();
          params.setUniverseUUID(universe.getUniverseUUID());
          CheckUniverseKeyInKms task = createTask(CheckUniverseKeyInKms.class);
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
  }

  /** Whether the YBA cache holds the active universe key, so a key push needs no KMS call. */
  private boolean isActiveUniverseKeyCached(Universe universe) {
    KmsHistory activeKey = EncryptionAtRestUtil.getActiveKey(universe.getUniverseUUID());
    // SetUniverseKey treats a key with no keyRef as no key.
    return activeKey != null
        && StringUtils.isNotEmpty(activeKey.getUuid().keyRef)
        && EncryptionAtRestUtil.getUniverseKeyCacheEntry(
                universe.getUniverseUUID(), Base64.getDecoder().decode(activeKey.getUuid().keyRef))
            != null;
  }

  /** Whether this run finishes a task that already started changing the universe. */
  protected boolean finishesStartedTask() {
    return !isFirstTry();
  }

  /**
   * Whether this run does the KMS key check. A run that finishes a started task skips it if the key
   * push can use the YBA cache, which a YBA restart empties.
   */
  protected boolean checksUniverseKeyOnThisTry(Universe universe) {
    if (finishesStartedTask() && isActiveUniverseKeyCached(universe)) {
      log.info(
          "Skipping the KMS key check for universe {}: this run finishes a started task and the"
              + " key is in the YBA cache",
          universe.getUniverseUUID());
      return false;
    }
    return true;
  }

  public SubTaskGroup createDestroyEncryptionAtRestTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DestroyEncryptionAtRest");
    DestroyEncryptionAtRest task = createTask(DestroyEncryptionAtRest.class);
    DestroyEncryptionAtRest.Params params = new DestroyEncryptionAtRest.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  @Override
  public void initialize(ITaskParams params) {
    super.initialize(params);
    if (taskParams().getUniverseUUID() != null) {
      MDC.put("universe-id", taskParams().getUniverseUUID().toString());
    }
  }

  @Override
  public String getName() {
    return super.getName() + "(" + taskParams().getUniverseUUID() + ")";
  }

  /**
   * Locks the universe by setting the 'updateInProgress' flag and associating with the task. If the
   * universe is already being modified, it throws an exception. Any tasks involving tables should
   * use this method, not any other because this does not update the 'updateSucceeded' flag.
   *
   * @param expectedUniverseVersion Lock only if the current version of the universe is at this
   *     version. -1 implies always lock the universe.
   * @return the universe.
   */
  public Universe lockUniverse(int expectedUniverseVersion) {
    UniverseUpdaterConfig updaterConfig =
        UniverseUpdaterConfig.builder().expectedUniverseVersion(expectedUniverseVersion).build();
    UniverseUpdater updater = getLockingUniverseUpdater(updaterConfig);
    return lockUniverseForUpdate(taskParams().getUniverseUUID(), updater);
  }

  /** See {@link #lockAndFreezeUniverseForUpdate(UUID, int, Consumer)} */
  public Universe lockAndFreezeUniverseForUpdate(
      int expectedUniverseVersion, @Nullable Consumer<Universe> firstRunTxnCallback) {
    return lockAndFreezeUniverseForUpdate(
        taskParams().getUniverseUUID(), expectedUniverseVersion, firstRunTxnCallback);
  }

  protected boolean maybeRunOnlyPrechecks() {
    if (taskParams().isRunOnlyPrechecks()) {
      initAndAddPrecheckTasks(getUniverse());
      getRunnableTask().runSubTasks();
      return true;
    }
    return false;
  }

  /**
   * Returns the post-success steady-state universe definition to diff against the pre-lock snapshot
   * when capturing state transition delta during freeze. Derives from interim task params (e.g.
   * {@code ToBeAdded}/{@code ToBeRemoved}/{@code masterState}). Subclasses may override to
   * customize or return null to skip capture.
   */
  @Nullable
  protected UniverseDefinitionTaskParams getTargetUniverseDetails() {
    UniverseDefinitionTaskParams target =
        Json.fromJson(Json.toJson(taskParams()), UniverseDefinitionTaskParams.class);
    if (target.nodeDetailsSet != null) {
      target.nodeDetailsSet.removeIf(node -> node.state == NodeState.ToBeRemoved);
      for (NodeDetails node : target.nodeDetailsSet) {
        if (node.state == NodeState.ToBeAdded) {
          node.state = NodeState.Live;
        }
        if (node.masterState == MasterState.ToStart) {
          node.isMaster = true;
        } else if (node.masterState == MasterState.ToStop) {
          node.isMaster = false;
        }
        node.masterState = null;
      }
    }
    if (target.clusters != null) {
      // Primary cluster is moved to the front of the list. This is a fix for any regression that
      // can happen if the primary cluster is not at index 0.
      // TODO: Fix other places that assume the primary cluster is always at index 0.
      target.clusters.sort(Comparator.comparing(c -> c.clusterType != ClusterType.PRIMARY));
    }
    target.updateInProgress = false;
    return target;
  }

  /**
   * Captures the delta between the clean pre-task universe definition and the intended target
   * definition. Invoked from the freeze callback wrapper in {@link #createFreezeUniverseTask} after
   * the freeze callback, using the pre-lock snapshot as {@code beforeUDTP}. A rerun keeps the
   * failed attempt's "before", rollbackSafe and rollbackSupported, and diffs that "before" against
   * its own target.
   */
  protected void captureStateTransitionDelta(
      Universe universe,
      UniverseDefinitionTaskParams beforeUDTP,
      UniverseDefinitionTaskParams targetUDTP) {
    // A checkpoint is still here only if this task took over the placement lock of a failed task.
    // A rerun (same task type) keeps it whole: the failed attempt may have changed nodes inside the
    // rollback-safe window (a VM image upgrade records each finished node's image), so the current
    // universe is no longer the pre-task state. Another task type taking over the lock, such as
    // the ReadOnlyClusterDelete that rolls back a failed ReadOnlyClusterCreate, gets its own
    // checkpoint, unless the failed task already left its safe window: then the current universe
    // isn't the pre-task state either, so it keeps that "before" and stays not rollbackable.
    StateTransitionDetails existing = universe.getStateTransitionDetails();
    boolean rerun =
        existing != null
            && isPlacementLockHeldBy(beforeUDTP, getTaskExecutor().getTaskType(getClass()));
    boolean keepBefore = existing != null && (rerun || !existing.isRollbackSafe());
    boolean rollbackSafe = !keepBefore || existing.isRollbackSafe();
    // Boxed: checkpoints from older builds have no marker, and a rerun keeps that.
    Boolean rollbackSupported =
        rerun ? existing.getRollbackSupported() : Boolean.valueOf(isRollbackSupported());
    UniverseDefinitionTaskParams before = beforeUDTP;
    if (keepBefore) {
      log.info(
          "Universe {} keeps the pre-task state of the failed task (rerun={}, rollbackSafe={})",
          universe.getUniverseUUID(),
          rerun,
          rollbackSafe);
      before = existing.getBeforeUniverseDetails();
    }
    // state_transition_details is saved without the redaction universe_details_json gets, so
    // redact both sides here. Nothing reads the DB passwords back from it: CreateUniverse keeps
    // them in memory, and a rollback restores them as REDACTED, as universe_details_json has them.
    JsonNode delta =
        DeltaEvaluator.buildDeltaJsonTree(
            RedactingService.filterSecretFieldsForStorage(Json.toJson(before)),
            RedactingService.filterSecretFieldsForStorage(Json.toJson(targetUDTP)),
            new NodeDetailsArrayComparator());
    universe.setStateTransitionDetails(
        new StateTransitionDetails(rollbackSafe, delta, rollbackSupported));
    auditService.updateTaskDiff(getTaskUUID(), DeltaEvaluator.generateOnlyDelta(delta));
  }

  /**
   * Whether this build's rollback of this task type restores its checkpoint, recorded in the
   * checkpoint as {@code rollbackSupported}. Not {@code @CanRollback} or the rollback task map:
   * those also cover tasks such as SoftwareUpgradeYB and ReadOnlyClusterCreate, whose rollback is a
   * separate task that ignores the checkpoint, and which never mark it unsafe.
   */
  protected boolean isRollbackSupported() {
    return getCommissioner()
        .rollbackRequiresStateTransitionDetails(getTaskExecutor().getTaskType(getClass()));
  }

  /**
   * Whether freeze should write {@code state_transition_details}. Rollback tasks must return {@code
   * false} so they do not overwrite the failed task's delta (needed to restore {@code before} and
   * enumerate nodes to destroy).
   */
  protected boolean shouldCaptureStateTransitionDelta() {
    return true;
  }

  /**
   * Whether this run retries the task that holds the universe's placement lock, so an earlier
   * attempt already started changing the universe.
   */
  protected boolean isRetryOfPlacementLockHolder(Universe universe) {
    UUID previousTaskUuid = taskParams().getPreviousTaskUUID();
    return previousTaskUuid != null
        && previousTaskUuid.equals(universe.getUniverseDetails().placementModificationTaskUuid);
  }

  /**
   * Whether another task holds the placement lock. The rollback checkpoint ({@code
   * state_transition_details}) is then that task's, so this task must not write or clear it.
   */
  private boolean isPlacementLockHeldByOtherTask(UniverseDefinitionTaskParams universeDetails) {
    return universeDetails.placementModificationTaskUuid != null
        && !universeDetails.placementModificationTaskUuid.equals(getUserTaskUUID());
  }

  /** Whether the universe's placement lock is held by a task of the given type. */
  protected static boolean isPlacementLockHeldBy(Universe universe, TaskType taskType) {
    return isPlacementLockHeldBy(universe.getUniverseDetails(), taskType);
  }

  /**
   * As {@link #isPlacementLockHeldBy(Universe, TaskType)}, for a snapshot of the universe details,
   * such as the one taken before this task's freeze took the lock.
   */
  private static boolean isPlacementLockHeldBy(
      UniverseDefinitionTaskParams universeDetails, TaskType taskType) {
    UUID taskUuid = universeDetails.placementModificationTaskUuid;
    return taskUuid != null
        && TaskInfo.maybeGet(taskUuid).map(t -> t.getTaskType() == taskType).orElse(false);
  }

  private void initAndAddPrecheckTasks(Universe universe) {
    createPrecheckTasks(universe);
    ExecutionContext context = getOrCreateExecutionContext();
    SubTaskGroup precheckTaskGroup = context.precheckTaskGroup;
    if (precheckTaskGroup != null && precheckTaskGroup.getSubTaskCount() > 0) {
      getRunnableTask().addSubTaskGroup(precheckTaskGroup);
      context.precheckTaskGroup = null;
    }
  }

  protected boolean isSkipUpdateConsistencyCheck() {
    return false;
  }

  /**
   * This method locks the universe, runs {@link #createPrecheckTasks(Universe)}, and freezes the
   * universe with the given txnCallback. By freezing, the association between the task and the
   * universe is set up such that the universe always has a reference to the task.
   *
   * @param universeUuid the universe UUID.
   * @param expectedUniverseVersion Lock only if the current version of the universe is at this
   *     version. -1 implies always lock the universe.
   * @param firstRunTxnCallback the callback to be invoked in transaction when the universe is
   *     frozen on the first run of the task.
   * @return the universe.
   */
  public Universe lockAndFreezeUniverseForUpdate(
      UUID universeUuid,
      int expectedUniverseVersion,
      @Nullable Consumer<Universe> firstRunTxnCallback) {
    return lockAndFreezeUniverseForUpdate(
        universeUuid, expectedUniverseVersion, firstRunTxnCallback, null);
  }

  /**
   * This method locks the universe, runs {@link #createPrecheckTasks(Universe)}, and freezes the
   * universe with the given txnCallback. By freezing, the association between the task and the
   * universe is set up such that the universe always has a reference to the task.
   *
   * @param universeUuid the universe UUID.
   * @param expectedUniverseVersion Lock only if the current version of the universe is at this
   *     version. -1 implies always lock the universe.
   * @param firstRunTxnCallback the callback to be invoked in transaction when the universe is
   *     frozen on the first run of the task.
   * @param retryTxnCallback the callback to be invoked in transaction when the universe is frozen
   *     on the retry of the task.
   * @return the universe.
   */
  public Universe lockAndFreezeUniverseForUpdate(
      UUID universeUuid,
      int expectedUniverseVersion,
      @Nullable Consumer<Universe> firstRunTxnCallback,
      @Nullable Consumer<Universe> retryTxnCallback) {
    if (taskParams().isRunOnlyPrechecks()) {
      throw new PlatformServiceException(
          Http.Status.FORBIDDEN, "Current task doesn't support running only prechecks");
    }
    UniverseUpdaterConfig updaterConfig =
        UniverseUpdaterConfig.builder()
            .expectedUniverseVersion(expectedUniverseVersion)
            .freezeUniverse(false)
            .build();
    UniverseUpdater updater = getLockingUniverseUpdater(updaterConfig);
    Universe universe = lockUniverseForUpdate(universeUuid, updater);
    try {
      Universe universeBeforePrechecks = Universe.getOrBadRequest(universeUuid);
      initAndAddPrecheckTasks(universe);
      TaskType taskType = getTaskExecutor().getTaskType(getClass());
      if (!isSkipUpdateConsistencyCheck()
          && !SKIP_CONSISTENCY_CHECK_TASKS.contains(taskType)
          && confGetter.getConfForScope(universe, UniverseConfKeys.enableConsistencyCheck)) {
        log.info("Creating consistency check task for task {}", taskType);
        checkAndCreateConsistencyCheckTableTask(universe.getUniverseDetails().getPrimaryCluster());
      }
      if (isFirstTry()) {
        createFreezeUniverseTask(universeBeforePrechecks, firstRunTxnCallback)
            .setSubTaskGroupType(SubTaskGroupType.ValidateConfigurations);
      } else if (!getUserTaskUUID().equals(universe.getUniverseDetails().updatingTaskUUID)) {
        createFreezeUniverseTask(universeBeforePrechecks, retryTxnCallback)
            .setSubTaskGroupType(SubTaskGroupType.ValidateConfigurations);
      } else {
        log.info(
            "Skipping freeze for universe {} as it is already frozen by task {}",
            universeUuid,
            getUserTaskUUID());
      }
      // Run to apply the change first before adding the rest of the subtasks.
      getRunnableTask().runSubTasks();
      return Universe.getOrBadRequest(universeUuid);
    } catch (RuntimeException e) {
      unlockUniverseForUpdate(universeUuid);
      throw e;
    }
  }

  /**
   * Creates a subtask to freeze the universe {@link #freezeUniverse(Consumer)}.
   *
   * @param universe the universe to be used as the expected state before freezing.
   * @param callback the callback to be executed in transaction when the universe is frozen.
   * @return the subtask group.
   */
  private SubTaskGroup createFreezeUniverseTask(
      Universe universe, @Nullable Consumer<Universe> callback) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(
            FreezeUniverse.class.getSimpleName(), SubTaskGroupType.ValidateConfigurations);
    FreezeUniverse task = createTask(FreezeUniverse.class);
    FreezeUniverse.Params params = new FreezeUniverse.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.setUniverse(universe);
    params.setExecutionContext(getOrCreateExecutionContext());
    // Compute target after the freeze callback so taskParams() are finalized. EditUniverse
    // already finalizes params in precheck; this keeps the generic path correct for other tasks.
    // Deep-copy before so a freeze callback that mutates universe details cannot alias the
    // snapshot used for the delta (otherwise new nodes look like REPLACE, not ADD).
    // A retry after an auto-rollback starts again from the restored universe, and the unlock that
    // performed the rollback cleared the earlier checkpoint, so capture a new one.
    if ((isFirstTry() || universe.getUniverseDetails().autoRollbackPerformed)
        && shouldCaptureStateTransitionDelta()) {
      UniverseDefinitionTaskParams beforeDetails =
          Json.fromJson(
              Json.toJson(universe.getUniverseDetails()), UniverseDefinitionTaskParams.class);
      Consumer<Universe> originalCallback = callback;
      callback =
          univ -> {
            if (originalCallback != null) {
              originalCallback.accept(univ);
            }
            // The freeze has already taken the placement lock if this task modifies placement.
            // This check goes first: a getTargetUniverseDetails that loads the universe resets
            // univ's details to the stored ones, which still have the lock of the failed task that
            // this one reruns.
            if (isPlacementLockHeldByOtherTask(univ.getUniverseDetails())) {
              return;
            }
            UniverseDefinitionTaskParams target = getTargetUniverseDetails();
            if (target != null) {
              captureStateTransitionDelta(univ, beforeDetails, target);
            }
          };
    }
    params.setCallback(callback);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Similar to {@link #lockUniverse(int)} but it ignores if the universe does not exist. */
  public Universe lockUniverseIfExist(UUID universeUuid, int expectedUniverseVersion) {
    UniverseUpdaterConfig updaterConfig =
        UniverseUpdaterConfig.builder()
            .expectedUniverseVersion(expectedUniverseVersion)
            .ignoreAbsence(true)
            .build();
    return lockUniverseForUpdate(universeUuid, getLockingUniverseUpdater(updaterConfig));
  }

  public Universe unlockUniverseForUpdate(UUID universeUuid) {
    return unlockUniverseForUpdate(universeUuid, null);
  }

  public Universe unlockUniverseForUpdate() {
    return unlockUniverseForUpdate(taskParams().getUniverseUUID(), null);
  }

  protected Universe unlockUniverseForUpdate(UUID universeUUID, String error) {
    return unlockUniverseForUpdate(universeUUID, error, false);
  }

  protected Universe unlockUniverseForUpdate(
      UUID universeUUID, String error, boolean rollbackPerformed) {
    ExecutionContext executionContext = getOrCreateExecutionContext();
    if (!executionContext.isUniverseLocked(universeUUID)) {
      log.warn("Unlock universe({}) called when it was not locked.", universeUUID);
      return null;
    }
    log.debug("Rollback performed {}", rollbackPerformed);
    UniverseUpdater updater =
        getUnlockingUniverseUpdater(
            executionContext.getUniverseUpdaterConfig(universeUUID).toBuilder()
                .callback(u -> u.getUniverseDetails().setErrorString(error))
                .rollbackPerformed(rollbackPerformed)
                .build());
    // Update the progress flag to false irrespective of the version increment failure.
    // Universe version in master does not need to be updated as this does not change
    // the Universe state. It simply sets updateInProgress flag to false.
    Universe universe = saveUnlockWithRetry(universeUUID, updater);
    executionContext.unlockUniverse(universeUUID);
    log.info("Unlocked universe {} for updates.", universeUUID);
    return universe;
  }

  // A failed release leaves the universe locked after the task ends, so a transient error (a
  // database error, or the random source failing while the universe is loaded) is retried until
  // yb.task.universe_unlock_retry_timeout. A refusal from the updater itself and a universe that no
  // longer exists are not retried. The sleep is not abort-aware because the unlock also runs while
  // a task is being aborted.
  private Universe saveUnlockWithRetry(UUID universeUUID, UniverseUpdater updater) {
    long startMs = System.currentTimeMillis();
    AtomicBoolean refused = new AtomicBoolean();
    int attempt = 0;
    while (true) {
      try {
        return Universe.saveDetails(
            universeUUID,
            universe -> {
              try {
                updater.run(universe);
              } catch (RuntimeException e) {
                refused.set(true);
                throw e;
              }
            },
            false);
      } catch (RuntimeException e) {
        if (refused.get()
            || e instanceof PlatformServiceException
            || System.currentTimeMillis() - startMs >= unlockRetryTimeoutMs()) {
          throw e;
        }
        long delayMs = Util.getExponentialBackoffDelayMs(1000, 15000, attempt++);
        log.warn("Failed to unlock universe {}, retrying in {}ms", universeUUID, delayMs, e);
        try {
          Thread.sleep(delayMs);
        } catch (InterruptedException ie) {
          Thread.currentThread().interrupt();
          throw e;
        }
      }
    }
  }

  // Read after a failure rather than before the first attempt, so that the unlock is retried even
  // when this read fails, as it can on the same database error.
  private long unlockRetryTimeoutMs() {
    try {
      return confGetter.getGlobalConf(GlobalConfKeys.universeUnlockRetryTimeout).toMillis();
    } catch (RuntimeException e) {
      log.warn(
          "Failed to read the unlock retry timeout, using {}", UNLOCK_RETRY_TIMEOUT_FALLBACK, e);
      return UNLOCK_RETRY_TIMEOUT_FALLBACK.toMillis();
    }
  }

  public SubTaskGroup getUpdateParentTaskParamsTask(Consumer<TaskInfo> taskInfoConsumer) {
    SubTaskGroup updateParentTaskParamsSubTaskGroup =
        createSubTaskGroup("UpdateParentTaskParams")
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    UpdateParentTaskParams.Params params = new UpdateParentTaskParams.Params();
    params.setTaskInfoConsumer(taskInfoConsumer);
    UpdateParentTaskParams task = createTask(UpdateParentTaskParams.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    updateParentTaskParamsSubTaskGroup.addSubTask(task);
    return updateParentTaskParamsSubTaskGroup;
  }

  public SubTaskGroup getAnsibleConfigureYbcServerTasks(
      AnsibleConfigureServers.Params params, Universe universe) {
    String subGroupDescription =
        String.format(
            "AnsibleConfigureServers (%s) on the universe: %s",
            SubTaskGroupType.UpdatingYbcGFlags, universe.getName());
    SubTaskGroup subTaskGroup = createSubTaskGroup(subGroupDescription);
    AnsibleConfigureServers task = createTask(AnsibleConfigureServers.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public AnsibleConfigureServers.Params getBaseAnsibleServerTaskParams(
      UserIntent userIntent,
      NodeDetails node,
      ServerType processType,
      UpgradeTaskParams.UpgradeTaskType type,
      UpgradeTaskParams.UpgradeTaskSubType taskSubType) {
    AnsibleConfigureServers.Params params = new AnsibleConfigureServers.Params();

    // Set the device information (numVolumes, volumeSize, etc.)
    params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
    // Add the node name.
    params.nodeName = node.nodeName;
    // Add the az uuid.
    params.azUuid = node.azUuid;
    // Add in the node placement uuid.
    params.placementUuid = node.placementUuid;
    params.enableYSQL = userIntent.enableYSQL;
    params.enableConnectionPooling = userIntent.enableConnectionPooling;
    params.enableYCQL = userIntent.enableYCQL;
    params.enableYCQLAuth = userIntent.enableYCQLAuth;
    params.enableYSQLAuth = userIntent.enableYSQLAuth;
    params.userIntent = userIntent;

    // Add audit log config from the primary cluster
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    params.telemetryConfig = OtelCollectorUtil.getCurrentTelemetryConfig(universe);

    // The software package to install for this cluster.
    params.ybSoftwareVersion = userIntent.ybSoftwareVersion;

    params.instanceType = node.cloudInfo.instance_type;
    params.enableNodeToNodeEncrypt = userIntent.enableNodeToNodeEncrypt;
    params.enableClientToNodeEncrypt = userIntent.enableClientToNodeEncrypt;
    params.enableYEDIS = userIntent.enableYEDIS;

    if (type != null) {
      params.type = type;
    }
    if (processType != null) {
      params.setProperty("processType", processType.toString());
    }
    if (taskSubType != null) {
      params.setProperty("taskSubType", taskSubType.toString());
    }
    params.ybcGflags = userIntent.ybcFlags;

    return params;
  }

  /** Create a task to validate gflags for universe */
  public SubTaskGroup createValidateGFlagsTask(
      List<UniverseDefinitionTaskParams.Cluster> newClusters,
      boolean useCLIBinary,
      String ybSoftwareVersion) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("ValidateGFlags");
    ValidateGFlags task = createTask(ValidateGFlags.class);
    ValidateGFlags.Params params = new ValidateGFlags.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.newClusters = newClusters;
    params.useCLIBinary = useCLIBinary;
    params.ybSoftwareVersion = ybSoftwareVersion;
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected void createValidateGFlagsTaskInGFlagsUpgrades(
      List<UniverseDefinitionTaskParams.Cluster> newClusters,
      String softwareVersion,
      boolean skipValidation) {
    if (!isFirstTry()
        || skipValidation
        || confGetter.getGlobalConf(GlobalConfKeys.skipRuntimeGflagValidation)) {
      return;
    }
    if (Util.compareYBVersions(
            softwareVersion, "2024.2.0.0-b1", "2.27.0.0-b1", true /* suppressFormatError */)
        < 0) {
      return;
    }
    boolean useCLIBinary =
        Util.compareYBVersions(
                softwareVersion, "2026.2.0.0-b1", "2.31.0.0-b49", true /* suppressFormatError */)
            < 0;
    createValidateGFlagsTask(newClusters, useCLIBinary, softwareVersion);
  }

  /**
   * Creates a subtask that flips {@code state_transition_details.rollbackSafe} to false when the
   * task crosses the rollback checkpoint.
   */
  public SubTaskGroup createMarkRollbackUnsafeTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("MarkRollbackUnsafe");
    MarkRollbackUnsafe.Params params = new MarkRollbackUnsafe.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    MarkRollbackUnsafe task = createTask(MarkRollbackUnsafe.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Enqueues {@link #createMarkRollbackUnsafeTask()} at most once so the checkpoint flip sits
   * immediately before the placement update on the master leader.
   */
  protected void createMarkRollbackUnsafeTaskOnce() {
    if (markRollbackUnsafeAdded) {
      return;
    }
    createMarkRollbackUnsafeTask().setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    markRollbackUnsafeAdded = true;
  }

  /**
   * Whether the subtasks queued from here on run past the rollback checkpoint: this build already
   * queued it, or an earlier attempt of this task crossed it.
   */
  protected boolean isPastRollbackCheckpoint(Universe universe) {
    StateTransitionDetails details = universe.getStateTransitionDetails();
    return markRollbackUnsafeAdded || (details != null && !details.isRollbackSafe());
  }

  protected SubTaskGroup createRestoreUniverseDetailsFromDeltaTask(
      StateTransitionDetails stateTransitionDetails) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("RestoreUniverseDetailsFromDelta", SubTaskGroupType.ConfigureUniverse);
    RestoreUniverseDetailsFromDelta.Params params = new RestoreUniverseDetailsFromDelta.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.stateTransitionDetails = stateTransitionDetails;
    RestoreUniverseDetailsFromDelta task = createTask(RestoreUniverseDetailsFromDelta.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * When {@code rollbackSafe}, confirm master cluster config (including server_blacklist) is
   * reachable. Do not trust the YBA flag alone.
   */
  protected void confirmMasterServerBlacklistReadable(Universe universe) {
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      org.yb.client.GetMasterClusterConfigResponse configResponse = client.getMasterClusterConfig();
      if (configResponse == null || configResponse.getConfig() == null) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "Cannot roll back: master cluster config is unavailable to confirm server_blacklist");
      }
      int blacklistSize = configResponse.getConfig().getServerBlacklist().getHostsCount();
      log.info(
          "Rollback precheck: master server_blacklist has {} host(s) for universe {}",
          blacklistSize,
          universe.getUniverseUUID());
    } catch (PlatformServiceException e) {
      throw e;
    } catch (Exception e) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot roll back: failed to read master server_blacklist - " + e.getMessage());
    }
  }

  /** Creates subtasks that must run last, just before the universe update is marked successful. */
  protected void createFinalSubTasks() {}

  /** Create a task to mark the change on a universe as success. */
  public SubTaskGroup createMarkUniverseUpdateSuccessTasks() {
    return createMarkUniverseUpdateSuccessTasks(taskParams().getUniverseUUID());
  }

  /**
   * Create a subtask that is finally invoked to mark the universe task has succeeded.
   *
   * @param universeUuid the universe UUID.
   * @return the subtask group.
   */
  public SubTaskGroup createMarkUniverseUpdateSuccessTasks(UUID universeUuid) {
    if (Objects.equals(universeUuid, taskParams().getUniverseUUID())) {
      createFinalSubTasks();
    }
    SubTaskGroup subTaskGroup = createSubTaskGroup("FinalizeUniverseUpdate");
    UniverseUpdateSucceeded.Params params = new UniverseUpdateSucceeded.Params();
    params.setUniverseUUID(universeUuid);
    UniverseUpdateSucceeded task = createTask(UniverseUpdateSucceeded.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Create a subtask to register the universe with the first PA Collector for the customer. Only
   * runs when yb.pa.auto_registration.enabled is true; uses
   * yb.pa.auto_registration.advanced_observability for the advanced observability flag.
   */
  public SubTaskGroup createRegisterUniverseWithPaCollectorTask(UUID universeUuid) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("RegisterUniverseWithPaCollector", SubTaskGroupType.ConfigureUniverse);
    RegisterUniverseWithPaCollector.Params params = new RegisterUniverseWithPaCollector.Params();
    params.setUniverseUUID(universeUuid);
    RegisterUniverseWithPaCollector task = createTask(RegisterUniverseWithPaCollector.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Create a subtask to unregister the universe from the PA Collector. No-op if the universe is not
   * registered. Clears paCollectorUuid from universe details on success or on PA unregister failure
   * so destroy can proceed.
   */
  public SubTaskGroup createUnregisterUniverseFromPaCollectorTask(UUID universeUuid) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(
            "UnregisterUniverseFromPaCollector", SubTaskGroupType.RemovingUnusedServers);
    UnregisterUniverseFromPaCollector.Params params =
        new UnregisterUniverseFromPaCollector.Params();
    params.setUniverseUUID(universeUuid);
    UnregisterUniverseFromPaCollector task = createTask(UnregisterUniverseFromPaCollector.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createChangeAdminPasswordTask(
      Cluster primaryCluster,
      String ysqlPassword,
      String ysqlCurrentPassword,
      String ysqlUserName,
      String ysqlDbName,
      String ycqlPassword,
      String ycqlCurrentPassword,
      String ycqlUserName) {
    return createChangeAdminPasswordTask(
        primaryCluster,
        ysqlPassword,
        ysqlCurrentPassword,
        ysqlUserName,
        ysqlDbName,
        ycqlPassword,
        ycqlCurrentPassword,
        ycqlUsername,
        false /* validateCurrentPassword */);
  }

  public SubTaskGroup createChangeAdminPasswordTask(
      Cluster primaryCluster,
      String ysqlPassword,
      String ysqlCurrentPassword,
      String ysqlUserName,
      String ysqlDbName,
      String ycqlPassword,
      String ycqlCurrentPassword,
      String ycqlUserName,
      boolean validateCurrentPassword) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("ChangeAdminPassword");
    ChangeAdminPassword.Params params = new ChangeAdminPassword.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.primaryCluster = primaryCluster;
    params.ycqlNewPassword = ycqlPassword;
    params.ysqlNewPassword = ysqlPassword;
    params.ycqlCurrentPassword = ycqlCurrentPassword;
    params.ysqlCurrentPassword = ysqlCurrentPassword;
    params.ycqlUserName = ycqlUserName;
    params.ysqlUserName = ysqlUserName;
    params.ysqlDbName = ysqlDbName;
    params.validateCurrentPassword = validateCurrentPassword;
    ChangeAdminPassword task = createTask(ChangeAdminPassword.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  private SubTaskGroup createDropTableTask(
      Universe universe, CommonTypes.TableType tableType, String dbName, String tableName) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DropTable");
    DropTable.Params dropTableParams = new DropTable.Params();
    dropTableParams.setUniverseUUID(universe.getUniverseUUID());
    dropTableParams.dbName = dbName;
    dropTableParams.tableName = tableName;
    dropTableParams.tableType = tableType;
    DropTable task = createTask(DropTable.class);
    task.initialize(dropTableParams);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public void createDropSystemPlatformDBTablesTask(
      Universe universe, SubTaskGroupType subTaskGroupType) {
    createDropTableTask(
            universe,
            CommonTypes.TableType.PGSQL_TABLE_TYPE,
            Util.SYSTEM_PLATFORM_DB,
            Util.WRITE_READ_TABLE)
        .setSubTaskGroupType(subTaskGroupType);

    createDropTableTask(
            universe,
            CommonTypes.TableType.PGSQL_TABLE_TYPE,
            Util.SYSTEM_PLATFORM_DB,
            Util.CONSISTENCY_CHECK_TABLE_NAME)
        .setSubTaskGroupType(subTaskGroupType);

    createDropTableTask(
            universe,
            CommonTypes.TableType.PGSQL_TABLE_TYPE,
            Util.SYSTEM_PLATFORM_DB,
            Util.SLOW_QUERIES_AGGREGATATION_TABLE)
        .setSubTaskGroupType(subTaskGroupType);
  }

  public void checkAndCreateChangeAdminPasswordTask(Cluster primaryCluster) {
    boolean changeYCQLAdminPass =
        primaryCluster.userIntent.enableYCQL
            && primaryCluster.userIntent.enableYCQLAuth
            && !primaryCluster.userIntent.defaultYcqlPassword;
    boolean changeYSQLAdminPass =
        primaryCluster.userIntent.enableYSQL
            && primaryCluster.userIntent.enableYSQLAuth
            && !primaryCluster.userIntent.defaultYsqlPassword;
    // Change admin password for Admin user, as specified.
    if (changeYCQLAdminPass || changeYSQLAdminPass) {
      createChangeAdminPasswordTask(
              primaryCluster,
              ysqlPassword,
              ysqlCurrentPassword,
              ysqlUsername,
              ysqlDb,
              ycqlPassword,
              ycqlCurrentPassword,
              ycqlUsername)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    }
  }

  /** Create a task to mark the final software version on a universe. */
  public SubTaskGroup createUpdateSoftwareVersionTask(
      String softwareVersion, boolean isSoftwareUpdateViaVm) {
    return createUpdateSoftwareVersionTask(
        softwareVersion, isSoftwareUpdateViaVm, null /* softwareUpgradeState */);
  }

  public SubTaskGroup createUpdateSoftwareVersionTask(
      String softwareVersion,
      boolean isSoftwareUpdateViaVm,
      @Nullable SoftwareUpgradeState softwareUpgradeState) {
    return createUpdateSoftwareVersionTask(
        softwareVersion,
        isSoftwareUpdateViaVm,
        softwareUpgradeState,
        null /* isSoftwareRollbackAllowed */);
  }

  /**
   * Create a task to mark the final software version on a universe, also setting {@code
   * softwareUpgradeState} (and {@code isSoftwareRollbackAllowed} when not null) in the same
   * universe save when it is not null.
   */
  public SubTaskGroup createUpdateSoftwareVersionTask(
      String softwareVersion,
      boolean isSoftwareUpdateViaVm,
      @Nullable SoftwareUpgradeState softwareUpgradeState,
      @Nullable Boolean isSoftwareRollbackAllowed) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("FinalizeUniverseUpdate");
    UpdateSoftwareVersion.Params params = new UpdateSoftwareVersion.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.softwareVersion = softwareVersion;
    params.prevSoftwareVersion = taskParams().ybPrevSoftwareVersion;
    params.isSoftwareUpdateViaVm = isSoftwareUpdateViaVm;
    params.softwareUpgradeState = softwareUpgradeState;
    params.isSoftwareRollbackAllowed = isSoftwareRollbackAllowed;
    UpdateSoftwareVersion task = createTask(UpdateSoftwareVersion.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createUpdateYbcTask(String ybcSoftwareVersion) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("FinalizeYbcUpdate");
    UpdateUniverseYbcDetails.Params params = new UpdateUniverseYbcDetails.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.setYbcSoftwareVersion(ybcSoftwareVersion);
    params.setEnableYbc(true);
    params.setYbcInstalled(true);
    UpdateUniverseYbcDetails task = createTask(UpdateUniverseYbcDetails.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createUpdateYbcGFlagInTheUniverseDetailsTask(Map<String, String> ybcGflags) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("FinalizeYbcUpdate");
    UpdateUniverseYbcGflagsDetails.Params params = new UpdateUniverseYbcGflagsDetails.Params();
    params.ybcGflags = ybcGflags;
    UpdateUniverseYbcGflagsDetails task = createTask(UpdateUniverseYbcGflagsDetails.class);
    params.setUniverseUUID(taskParams().getUniverseUUID());
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Creates task to update disabled ybc state in universe details. */
  public SubTaskGroup createDisableYbcUniverseDetails() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateDisableYbcDetails");
    UpdateUniverseYbcDetails.Params params = new UpdateUniverseYbcDetails.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.setYbcSoftwareVersion(null);
    params.setEnableYbc(false);
    params.setYbcInstalled(false);
    UpdateUniverseYbcDetails task = createTask(UpdateUniverseYbcDetails.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createMarkUniverseForHealthScriptReUploadTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("MarkUniverseForHealthScriptReUpload");
    MarkUniverseForHealthScriptReUpload task =
        createTask(MarkUniverseForHealthScriptReUpload.class);
    task.initialize(taskParams());
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createUpdateSoftwareVersionTask(String softwareVersion) {
    return createUpdateSoftwareVersionTask(softwareVersion, false /*isSoftwareUpdateViaVm*/);
  }

  /** Create a task to run YSQL upgrade on the universe. */
  public SubTaskGroup createRunYsqlUpgradeTask(String ybSoftwareVersion) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("RunYsqlUpgrade");

    RunYsqlUpgrade task = createTask(RunYsqlUpgrade.class);

    RunYsqlUpgrade.Params params = new RunYsqlUpgrade.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.ybSoftwareVersion = ybSoftwareVersion;

    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * @deprecated Create a task to promote external class auto flags on a universe.
   * @param universeUUID
   * @param ignoreErrors
   * @return
   */
  @Deprecated
  public SubTaskGroup createPromoteAutoFlagTask(UUID universeUUID, boolean ignoreErrors) {
    return createPromoteAutoFlagTask(
        universeUUID, ignoreErrors, AutoFlagUtil.EXTERNAL_AUTO_FLAG_CLASS_NAME);
  }

  /**
   * Create a task to promote autoflags upto a maxClass on a universe.
   *
   * @param universeUUID
   * @param ignoreErrors
   * @param maxClass
   * @return
   */
  public SubTaskGroup createPromoteAutoFlagTask(
      UUID universeUUID, boolean ignoreErrors, String maxClass) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("PromoteAutoFlag");
    PromoteAutoFlags task = createTask(PromoteAutoFlags.class);
    PromoteAutoFlags.Params params = new PromoteAutoFlags.Params();
    params.ignoreErrors = ignoreErrors;
    params.maxClass = maxClass;
    params.setUniverseUUID(universeUUID);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Create a task to promote auto flags to the rollback version on a universe.
   *
   * @param universeUUID
   * @param rollbackVersion
   * @return
   */
  public SubTaskGroup createRollbackAutoFlagTask(UUID universeUUID, int rollbackVersion) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("RollbackAutoFlag");
    RollbackAutoFlags task = createTask(RollbackAutoFlags.class);
    RollbackAutoFlags.Params params = new RollbackAutoFlags.Params();
    params.rollbackVersion = rollbackVersion;
    params.setUniverseUUID(universeUUID);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Create a task to store auto flags version of current software version.
   *
   * @param universeUUID
   * @param targetUpgradeSoftwareVersion
   * @return
   */
  public SubTaskGroup createStoreAutoFlagConfigVersionTask(
      UUID universeUUID, String targetUpgradeSoftwareVersion) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("StoreAutoFlagConfig");
    StoreAutoFlagConfigVersion task = createTask(StoreAutoFlagConfigVersion.class);
    StoreAutoFlagConfigVersion.Params params = new StoreAutoFlagConfigVersion.Params();
    params.setUniverseUUID(universeUUID);
    params.targetUpgradeSoftwareVersion = targetUpgradeSoftwareVersion;
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Create a task to check the software version on the universe node. */
  public SubTaskGroup createCheckSoftwareVersionTask(
      Collection<NodeDetails> nodes, String ybSoftwareVersion) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("CheckSoftwareVersion");
    for (NodeDetails node : nodes) {
      CheckSoftwareVersion task = createTask(CheckSoftwareVersion.class);
      CheckSoftwareVersion.Params params = new CheckSoftwareVersion.Params();
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.nodeName = node.nodeName;
      params.requiredVersion = ybSoftwareVersion;
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createPGUpgradeTServerCheckTask(String ybSoftwareVersion) {
    return doInPrecheckSubTaskGroup(
        "PGUpgradeTServerCheck",
        subTaskGroup -> {
          PGUpgradeTServerCheck task = createTask(PGUpgradeTServerCheck.class);
          PGUpgradeTServerCheck.Params params = new PGUpgradeTServerCheck.Params();
          params.setUniverseUUID(taskParams().getUniverseUUID());
          params.ybSoftwareVersion = ybSoftwareVersion;
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
  }

  public SubTaskGroup createCleanUpPGUpgradeDataDirTask() {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("CleanUpPGUpgradeDataDir", SubTaskGroupType.ConfigureUniverse);
    CleanUpPGUpgradeDataDir task = createTask(CleanUpPGUpgradeDataDir.class);
    CleanUpPGUpgradeDataDir.Params params = new CleanUpPGUpgradeDataDir.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createManageCatalogUpgradeSuperUserTask(
      ManageCatalogUpgradeSuperUser.Action action) {
    return createManageCatalogUpgradeSuperUserTask(action, null);
  }

  public SubTaskGroup createManageCatalogUpgradeSuperUserTask(
      ManageCatalogUpgradeSuperUser.Action action, String password) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("ManageCatalogUpgradeSuperUser", SubTaskGroupType.ConfigureUniverse);
    ManageCatalogUpgradeSuperUser task = createTask(ManageCatalogUpgradeSuperUser.class);
    ManageCatalogUpgradeSuperUser.Params params = new ManageCatalogUpgradeSuperUser.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.action = action;
    params.catalogUpgradePassword = password;
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createRunYsqlMajorVersionCatalogUpgradeTask() {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("RunYsqlMajorVersionCatalogUpgrade", SubTaskGroupType.UpgradingSoftware);
    RunYsqlMajorVersionCatalogUpgrade task = createTask(RunYsqlMajorVersionCatalogUpgrade.class);
    RunYsqlMajorVersionCatalogUpgrade.Params params =
        new RunYsqlMajorVersionCatalogUpgrade.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createRollbackYsqlMajorVersionCatalogUpgradeTask() {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(
            "RollbackYsqlMajorVersionCatalogUpgrade", SubTaskGroupType.RollingBackSoftware);
    RollbackYsqlMajorVersionCatalogUpgrade task =
        createTask(RollbackYsqlMajorVersionCatalogUpgrade.class);
    RollbackYsqlMajorVersionCatalogUpgrade.Params params =
        new RollbackYsqlMajorVersionCatalogUpgrade.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createFinalizeYsqlMajorCatalogUpgradeTask() {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(
            "FinalizeYsqlMajorVersionCatalogUpgrade", SubTaskGroupType.FinalizingUpgrade);
    FinalizeYsqlMajorCatalogUpgrade task = createTask(FinalizeYsqlMajorCatalogUpgrade.class);
    FinalizeYsqlMajorCatalogUpgrade.Params params = new FinalizeYsqlMajorCatalogUpgrade.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    subTaskGroup.setSubTaskGroupType(SubTaskGroupType.UpgradingSoftware);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Create a task to check auto flags before XCluster replication. */
  public SubTaskGroup createCheckXUniverseAutoFlag(
      Universe sourceUniverse,
      Universe targetUniverse,
      boolean checkAutoFlagsEqualityOnBothUniverses) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("CheckXUniverseAutoFlag");
    CheckXUniverseAutoFlags task = createTask(CheckXUniverseAutoFlags.class);
    CheckXUniverseAutoFlags.Params params = new CheckXUniverseAutoFlags.Params();
    params.sourceUniverseUUID = sourceUniverse.getUniverseUUID();
    params.targetUniverseUUID = targetUniverse.getUniverseUUID();
    params.checkAutoFlagsEqualityOnBothUniverses = checkAutoFlagsEqualityOnBothUniverses;
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Create a task to check memory limit on the universe nodes. */
  public void createAvailableMemoryCheck(
      Collection<NodeDetails> nodes, String memoryType, Long memoryLimitKB) {
    doInPrecheckSubTaskGroup(
        "CheckMemory",
        subTaskGroup -> {
          CheckMemory task = createTask(CheckMemory.class);
          CheckMemory.Params params = new CheckMemory.Params();
          params.setUniverseUUID(taskParams().getUniverseUUID());
          params.memoryType = memoryType;
          params.memoryLimitKB = memoryLimitKB;
          params.nodeIpList =
              nodes.stream().map(node -> node.cloudInfo.private_ip).collect(Collectors.toList());
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
  }

  /** Creates a task to check locale on the universe nodes. */
  public SubTaskGroup createLocaleCheckTask(Collection<NodeDetails> nodes) {
    return doInPrecheckSubTaskGroup(
        "CheckLocale",
        subTaskGroup -> {
          CheckLocale task = createTask(CheckLocale.class);
          CheckLocale.Params params = new CheckLocale.Params();
          params.setUniverseUUID(taskParams().getUniverseUUID());
          params.nodeNames = nodes.stream().map(node -> node.nodeName).collect(Collectors.toSet());
          params.userIntentMap = getUpdatedUserIntentMap(nodes);
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
  }

  /** Creates a task to check glibc on the universe nodes */
  public SubTaskGroup createCheckGlibcTask(
      Collection<NodeDetails> nodes, String ybSoftwareVersion) {
    return doInPrecheckSubTaskGroup(
        "CheckGlibc",
        subTaskGroup -> {
          CheckGlibc task = createTask(CheckGlibc.class);
          CheckGlibc.Params params = new CheckGlibc.Params();
          params.setUniverseUUID(taskParams().getUniverseUUID());
          params.ybSoftwareVersion = ybSoftwareVersion;
          params.nodeNames = nodes.stream().map(node -> node.nodeName).collect(Collectors.toSet());
          params.userIntentMap = getUpdatedUserIntentMap(nodes);
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
  }

  /**
   * Creates a task to verify that the CPU cgroup required for YugabyteDB is configured on the given
   * on-prem nodes. No-op for non-onprem providers; the subtask itself also guards on provider type.
   */
  public SubTaskGroup createCheckCpuCgroupTask(Collection<NodeDetails> nodes) {
    return doInPrecheckSubTaskGroup(
        "CheckCpuCgroup",
        subTaskGroup -> {
          CheckCpuCgroup task = createTask(CheckCpuCgroup.class);
          CheckCpuCgroup.Params params = new CheckCpuCgroup.Params();
          params.setUniverseUUID(taskParams().getUniverseUUID());
          params.nodeNames = nodes.stream().map(node -> node.nodeName).collect(Collectors.toSet());
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
  }

  /** Create a task to preform pre-check for software upgrade. */
  public void createCheckUpgradeTask(String ybSoftwareVersion) {
    doInPrecheckSubTaskGroup(
        "CheckUpgrade",
        subTaskGroup -> {
          CheckUpgrade task = createTask(CheckUpgrade.class);
          CheckUpgrade.Params params = new CheckUpgrade.Params();
          params.setUniverseUUID(taskParams().getUniverseUUID());
          params.ybSoftwareVersion = ybSoftwareVersion;
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
  }

  /** Create a task to persist changes by ResizeNode task for specific clusters */
  public SubTaskGroup createPersistResizeNodeTask(UserIntent newUserIntent, UUID clusterUUID) {
    return createPersistResizeNodeTask(
        newUserIntent, clusterUUID, false /* onlyPersistDeviceInfo */);
  }

  public SubTaskGroup createPersistResizeNodeTask(
      UserIntent newUserIntent, UUID clusterUUID, boolean onlyPersistDeviceInfo) {
    return createPersistResizeNodeTask(
        newUserIntent,
        clusterUUID,
        onlyPersistDeviceInfo,
        null /* skipMasterAZs */,
        null /* skipTserverAZs */);
  }

  public SubTaskGroup createPersistResizeNodeTask(
      UserIntent newUserIntent,
      UUID clusterUUID,
      boolean onlyPersistDeviceInfo,
      Set<UUID> skipMasterAZs,
      Set<UUID> skipTserverAZs) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("PersistResizeNode");
    PersistResizeNode.Params params = new PersistResizeNode.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.newUserIntent = newUserIntent;
    params.clusterUUID = clusterUUID;
    params.onlyPersistDeviceInfo = onlyPersistDeviceInfo;
    params.skipMasterAZs = skipMasterAZs;
    params.skipTserverAZs = skipTserverAZs;
    PersistResizeNode task = createTask(PersistResizeNode.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Create a task to persist changes by Systemd Upgrade task */
  public SubTaskGroup createPersistSystemdUpgradeTask(Boolean useSystemd) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("PersistSystemdUpgrade");
    PersistSystemdUpgrade.Params params = new PersistSystemdUpgrade.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.useSystemd = useSystemd;
    PersistSystemdUpgrade task = createTask(PersistSystemdUpgrade.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Create a task to mark the updated cert on a universe. */
  public SubTaskGroup createUnivSetCertTask(UUID certUUID) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("FinalizeUniverseUpdate");
    UnivSetCertificate.Params params = new UnivSetCertificate.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.certUUID = certUUID;
    UnivSetCertificate task = createTask(UnivSetCertificate.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Create a task to create default alert definitions on a universe. */
  public SubTaskGroup createUnivCreateAlertDefinitionsTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("CreateAlertDefinitions");
    CreateAlertDefinitions task = createTask(CreateAlertDefinitions.class);
    task.initialize(taskParams());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Create a task to activate or diactivate universe alert definitions. */
  public SubTaskGroup createUnivManageAlertDefinitionsTask(boolean active) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("ManageAlertDefinitions");
    ManageAlertDefinitions task = createTask(ManageAlertDefinitions.class);
    ManageAlertDefinitions.Params params = new ManageAlertDefinitions.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.active = active;
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createWaitForYbcServerTask(Collection<NodeDetails> nodeDetailsSet) {
    return createWaitForYbcServerTask(
        nodeDetailsSet, false /* ignoreErrors */, 20 /* numRetries */);
  }

  /** Create a task to ping yb-controller servers on each node */
  public SubTaskGroup createWaitForYbcServerTask(
      Collection<NodeDetails> nodeDetailsSet, boolean ignoreErrors, int numRetries) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForYbcServer", ignoreErrors);
    WaitForYbcServer task = createTask(WaitForYbcServer.class);
    WaitForYbcServer.Params params = new WaitForYbcServer.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.nodeDetailsSet = nodeDetailsSet == null ? null : new HashSet<>(nodeDetailsSet);
    params.nodeNameList =
        nodeDetailsSet == null
            ? null
            : nodeDetailsSet.stream().map(node -> node.nodeName).collect(Collectors.toSet());
    params.numRetries = numRetries;
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates a task list to destroy nodes and adds it to the task queue.
   *
   * @param nodes : a collection of nodes that need to be removed
   * @param isForceDelete if this is true, ignore ansible errors
   * @param deleteNode if true, the node info is deleted from the universe db.
   * @param deleteRootVolumes if true, the volumes are deleted.
   * @param skipDestroyPrecheck if true, skips the pre-check validation subtask before destroying
   *     server.
   */
  public SubTaskGroup createDestroyServerTasks(
      Universe universe,
      Collection<NodeDetails> nodes,
      Function<NodeDetails, Boolean> isForceDelete,
      boolean deleteNode,
      boolean deleteRootVolumes,
      boolean skipDestroyPrecheck) {
    return createDestroyServerTasks(
        universe,
        nodes,
        isForceDelete,
        deleteNode,
        deleteRootVolumes,
        skipDestroyPrecheck,
        false /* skipUpdateNodeState */);
  }

  public SubTaskGroup createDestroyServerTasks(
      Universe universe,
      Collection<NodeDetails> nodes,
      Function<NodeDetails, Boolean> isForceDelete,
      boolean deleteNode,
      boolean deleteRootVolumes,
      boolean skipDestroyPrecheck,
      boolean skipUpdateNodeState) {
    return createDestroyServerTasks(
        universe,
        nodes,
        isForceDelete,
        deleteNode,
        deleteRootVolumes,
        skipDestroyPrecheck,
        skipUpdateNodeState,
        node -> getUserIntentForExistingNode(universe, node));
  }

  /**
   * Like {@link #createDestroyServerTasks(Universe, Collection, Function, boolean, boolean,
   * boolean, boolean)}, but the destroy of each node uses the intent {@code userIntentResolver}
   * returns for it. The intent decides the access key, SSH user and device info of the destroy, so
   * it must know the provider of the node.
   */
  public SubTaskGroup createDestroyServerTasks(
      Universe universe,
      Collection<NodeDetails> nodes,
      Function<NodeDetails, Boolean> isForceDelete,
      boolean deleteNode,
      boolean deleteRootVolumes,
      boolean skipDestroyPrecheck,
      boolean skipUpdateNodeState,
      Function<NodeDetails, UserIntent> userIntentResolver) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("AnsibleDestroyServers");
    nodes = filterUniverseNodes(universe, nodes, n -> true);

    // TODO: Update to use node whitelist when the db implements this.
    if (!skipDestroyPrecheck) {
      createCheckNodeSafeToDeleteTasks(universe, nodes);
    }

    for (NodeDetails node : nodes) {
      UserIntent userIntent = userIntentResolver.apply(node);
      AnsibleDestroyServer.Params params = new AnsibleDestroyServer.Params();
      // Set the device information (numVolumes, volumeSize, etc.)
      params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
      // Set the region name to the proper provider code so we can use it in the cloud API calls.
      params.azUuid = node.azUuid;
      // Add the node name.
      params.nodeName = node.nodeName;
      // Add the node UUID.
      params.nodeUuid = node.nodeUuid;
      // Add the universe uuid.
      params.setUniverseUUID(taskParams().getUniverseUUID());
      // Flag to be set where errors during Ansible Destroy Server will be ignored.
      params.isForceDelete = isForceDelete.apply(node);
      // Flag to track if node info should be deleted from universe db.
      params.deleteNode = deleteNode;
      // Flag to track if volumes should be deleted from universe.
      params.deleteRootVolumes = deleteRootVolumes;
      // Add the instance type
      params.instanceType = node.cloudInfo.instance_type;
      // Assign the node IP to ensure deletion of the correct node.
      params.nodeIP = node.cloudInfo.private_ip;
      params.useSystemd = userIntent.useSystemd;
      params.userIntent = userIntent;
      params.otelCollectorInstalled = universe.getUniverseDetails().otelCollectorEnabled;
      params.skipUpdateNodeState = skipUpdateNodeState;
      // Create the Ansible task to destroy the server.
      AnsibleDestroyServer task = createTask(AnsibleDestroyServer.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);

    createMarkUniverseForHealthScriptReUploadTask();

    return subTaskGroup;
  }

  /**
   * Creates a subtask to remove node agent locally. It is idempotent.
   *
   * @param universe the universe to which the nodes belong.
   * @param nodes the nodes in the universe.
   * @param isForceDelete if true, removal errors are ignored.
   * @return the subtask group.
   */
  public SubTaskGroup createRemoveNodeAgentTasks(
      Universe universe, Collection<NodeDetails> nodes, boolean isForceDelete) {
    SubTaskGroup subTaskGroup = createSubTaskGroup(RemoveNodeAgent.class.getSimpleName());
    nodes =
        filterUniverseNodes(
            universe, nodes, n -> n.cloudInfo != null && n.cloudInfo.private_ip != null);
    if (nodes.size() > 0) {
      for (NodeDetails node : nodes) {
        RemoveNodeAgent.Params params = new RemoveNodeAgent.Params();
        params.setUniverseUUID(universe.getUniverseUUID());
        params.isForceDelete = isForceDelete;
        params.nodeName = node.getNodeName();
        RemoveNodeAgent task = createTask(RemoveNodeAgent.class);
        task.initialize(params);
        subTaskGroup.addSubTask(task);
      }
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
    return subTaskGroup;
  }

  protected Collection<NodeDetails> filterNodesForInstallNodeAgent(
      Universe universe, Collection<NodeDetails> nodes, boolean includeOnPremManual) {
    Map<UUID, Boolean> clusterSkip = new HashMap<>();
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(universe);
    return nodes.stream()
        .filter(n -> n.cloudInfo != null)
        .filter(
            n ->
                clusterSkip.computeIfAbsent(
                    n.placementUuid,
                    k -> {
                      Provider provider = providerGetter.apply(n);
                      if (provider.getCloudCode() == CloudType.onprem) {
                        return !provider.getDetails().skipProvisioning || includeOnPremManual;
                      }
                      if (provider.getCloudCode() != CloudType.aws
                          && provider.getCloudCode() != CloudType.azu
                          && provider.getCloudCode() != CloudType.gcp
                          && provider.getCloudCode() != CloudType.oci) {
                        return false;
                      }
                      return true;
                    }))
        .collect(Collectors.toSet());
  }

  /**
   * Filter out nodes that are not in the given universe and do not satisfy the predicate.
   *
   * @param universe the universe against which the nodes are checked.
   * @param nodes the given nodes.
   * @param predicate the predicate on the universe node.
   * @return set of filtered nodes.
   */
  protected Set<NodeDetails> filterUniverseNodes(
      Universe universe, Collection<NodeDetails> nodes, Predicate<NodeDetails> predicate) {
    if (universe != null) {
      // Node name can be null if the submission of the tasks itself fails.
      // Any subsequent task like destroy which calls this method will fail.
      Map<String, NodeDetails> universeNodeDetailsMap =
          universe.getNodes().stream()
              .filter(n -> StringUtils.isNotBlank(n.getNodeName()))
              .collect(Collectors.toMap(NodeDetails::getNodeName, Function.identity()));
      return nodes.stream()
          .map(n -> universeNodeDetailsMap.get(n.getNodeName()))
          .filter(Objects::nonNull)
          .filter(n -> predicate == null || predicate.test(n))
          .collect(Collectors.toSet());
    }
    return Collections.emptySet();
  }

  public SubTaskGroup createCheckSshConnectionTasks(Collection<NodeDetails> nodes) {
    return doInPrecheckSubTaskGroup(
        "CheckSshConnection",
        subTaskGroup ->
            nodes.forEach(
                n -> {
                  CheckSshConnection task = createTask(CheckSshConnection.class);
                  NodeTaskParams params = new NodeTaskParams();
                  params.setUniverseUUID(taskParams().getUniverseUUID());
                  params.nodeName = n.nodeName;
                  params.azUuid = n.azUuid;
                  task.initialize(params);
                  subTaskGroup.addSubTask(task);
                }));
  }

  public SubTaskGroup createCheckNodeCommandExecutionTasks(Collection<NodeDetails> nodes) {
    return doInPrecheckSubTaskGroup(
        "CheckNodeCommandExecution",
        subTaskGroup ->
            nodes.forEach(
                n -> {
                  CheckNodeCommandExecution.Params params = new CheckNodeCommandExecution.Params();
                  params.setUniverseUUID(taskParams().getUniverseUUID());
                  params.nodeName = n.nodeName;
                  params.azUuid = n.azUuid;
                  params.timeoutSecs = 10;
                  CheckNodeCommandExecution task = createTask(CheckNodeCommandExecution.class);
                  task.initialize(params);
                  subTaskGroup.addSubTask(task);
                }));
  }

  public SubTaskGroup createInstallNodeAgentTasks(
      Universe universe, Collection<NodeDetails> nodes) {
    return createInstallNodeAgentTasks(universe, nodes, false /* reinstall */);
  }

  public SubTaskGroup createInstallNodeAgentTasks(
      Universe universe, Collection<NodeDetails> nodes, boolean reinstall) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(InstallNodeAgent.class.getSimpleName(), SubTaskGroupType.Provisioning);
    String installPath = confGetter.getGlobalConf(GlobalConfKeys.nodeAgentInstallPath);
    if (!new File(installPath).isAbsolute()) {
      String errMsg = String.format("Node agent installation path %s is invalid", installPath);
      log.error(errMsg);
      throw new IllegalArgumentException(errMsg);
    }
    int serverPort = confGetter.getGlobalConf(GlobalConfKeys.nodeAgentServerPort);
    getInstanceOf(NodeAgentEnabler.class).cancelForUniverse(universe.getUniverseUUID());
    Customer customer = Customer.get(universe.getCustomerId());
    AtomicReference<CertificateInfo> certificateInfoRef = new AtomicReference<>();
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(universe);
    filterNodesForInstallNodeAgent(universe, nodes, reinstall /* includeOnPremManual */)
        .forEach(
            n -> {
              InstallNodeAgent.Params params = new InstallNodeAgent.Params();
              Provider provider = providerGetter.apply(n);
              CertificateInfo certificateInfo = null;
              if (confGetter.getConfForScope(
                  provider, ProviderConfKeys.nodeAgentUseUniverseCertificatesOnInstall)) {
                certificateInfo =
                    certificateInfoRef.updateAndGet(
                        info -> info == null ? universe.getCertificateInfoNodeToNode() : info);
              }
              if (certificateInfo != null) {
                if (provider.getCloudCode() != CloudType.onprem
                    && certificateInfo.getCertType() == CertConfigType.CustomCertHostPath) {
                  throw new PlatformServiceException(
                      BAD_REQUEST,
                      "CustomCertHostPath type certificate is only supported for onprem provider"
                          + " for node agent installation. Disable provider runtime config "
                          + ProviderConfKeys.nodeAgentUseUniverseCertificatesOnInstall.getKey()
                          + " to not use universe certificates for node agent installation and"
                          + " retry.");
                }
                if (certificateInfo.getCertType() != CertConfigType.CustomCertHostPath
                    && certificateInfo.getCertType() != CertConfigType.SelfSigned) {
                  throw new PlatformServiceException(
                      BAD_REQUEST,
                      String.format(
                          "Certificate %s is of type %s, but only CustomCertHostPath or SelfSigned"
                              + " type certificate is supported for node agent. Disable provider"
                              + " runtime config %s to not use universe certificates for node"
                              + " agent installation and retry.",
                          certificateInfo.getLabel(),
                          certificateInfo.getCertType(),
                          ProviderConfKeys.nodeAgentUseUniverseCertificatesOnInstall.getKey()));
                }
              }
              params.userIntent = getUpdatedUserIntent(n.placementUuid);
              params.certificateUuid = certificateInfo == null ? null : certificateInfo.getUuid();
              params.sshUser =
                  imageBundleUtil.findEffectiveSshUser(provider, universe, params.userIntent, n);
              params.airgap = provider.getAirGapInstall();
              params.nodeName = n.nodeName;
              params.customerUuid = customer.getUuid();
              params.azUuid = n.azUuid;
              params.setUniverseUUID(universe.getUniverseUUID());
              params.nodeAgentInstallDir = installPath;
              params.nodeAgentPort = serverPort;
              params.reinstall = reinstall;
              params.sudoAccess = true;
              if (StringUtils.isNotEmpty(n.sshUserOverride)) {
                params.sshUser = n.sshUserOverride;
              }
              if (provider.getCloudCode() == CloudType.onprem
                  && provider.getDetails().skipProvisioning) {
                params.sshUser = ShellProcessContext.DEFAULT_REMOTE_USER;
                params.sudoAccess = false;
                params.nodeAgentInstallDir = provider.getYbHome();
              }
              InstallNodeAgent task = createTask(InstallNodeAgent.class);
              task.initialize(params);
              subTaskGroup.addSubTask(task);
            });
    if (subTaskGroup.getSubTaskCount() > 0) {
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
    return subTaskGroup;
  }

  /**
   * Creates tasks to perform upgrade of node agents. Optionally, only the certs can be replaced
   * without upgrading the node agent binary.
   *
   * @param universe the universe to which the nodes belong.
   * @param nodes the nodes in the universe.
   * @param certificateUuid the optional certificate to be used for the node agent.
   * @param certsOnly if true, only the certs are replaced when the node agent version already
   *     matches YBA; otherwise a full upgrade is performed so RPC stays compatible.
   * @return the subtask group.
   */
  public SubTaskGroup createRunUpgradeNodeAgentTasks(
      Universe universe,
      Collection<NodeDetails> nodes,
      @Nullable UUID certificateUuid,
      boolean certsOnly) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(
            RunUpgradeNodeAgent.class.getSimpleName(), SubTaskGroupType.Provisioning);
    getInstanceOf(NodeAgentEnabler.class).cancelForUniverse(universe.getUniverseUUID());
    for (NodeDetails node : nodes) {
      RunUpgradeNodeAgent.Params params = new RunUpgradeNodeAgent.Params();
      params.nodeIp = node.cloudInfo.private_ip;
      params.certificateUuid = certificateUuid;
      params.certsOnly = certsOnly;
      params.azUuid = node.azUuid;
      params.placementUuid = node.placementUuid;
      params.setUniverseUUID(universe.getUniverseUUID());
      RunUpgradeNodeAgent task = createTask(RunUpgradeNodeAgent.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    if (subTaskGroup.getSubTaskCount() > 0) {
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
    return subTaskGroup;
  }

  protected void deleteNodeAgent(NodeDetails nodeDetails) {
    if (nodeDetails.cloudInfo != null && nodeDetails.cloudInfo.private_ip != null) {
      NodeAgentManager nodeAgentManager = getInstanceOf(NodeAgentManager.class);
      Cluster cluster = getUniverse().getCluster(nodeDetails.placementUuid);
      Provider provider = Util.getProviderForNode(nodeDetails, cluster);
      if (!provider.isManualOnprem()) {
        // CSPs and onprem sudo.
        NodeAgent.maybeGetByIp(nodeDetails.cloudInfo.private_ip)
            .ifPresent(n -> nodeAgentManager.purge(n));
      }
    }
  }

  public SubTaskGroup createWaitForNodeAgentTasks(Collection<NodeDetails> nodes) {
    SubTaskGroup subTaskGroup = createSubTaskGroup(WaitForNodeAgent.class.getSimpleName());
    NodeAgentClient nodeAgentClient = getInstanceOf(NodeAgentClient.class);
    Universe universe = getUniverse();
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(universe);
    for (NodeDetails node : nodes) {
      if (node.cloudInfo == null) {
        continue;
      }
      Provider provider = providerGetter.apply(node);
      if (nodeAgentClient.isClientEnabled(provider, universe)) {
        Duration waitTimeout =
            confGetter.getConfForScope(universe, UniverseConfKeys.nodeAgentServerWaitTimeout);
        WaitForNodeAgent.Params params = new WaitForNodeAgent.Params();
        params.nodeName = node.nodeName;
        params.azUuid = node.azUuid;
        params.setUniverseUUID(taskParams().getUniverseUUID());
        params.timeout = waitTimeout;
        WaitForNodeAgent task = createTask(WaitForNodeAgent.class);
        task.initialize(params);
        subTaskGroup.addSubTask(task);
      }
    }
    if (subTaskGroup.getSubTaskCount() > 0) {
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
    return subTaskGroup;
  }

  /**
   * Creates tasks that send the server settings YBA owns, such as the allowed TLS cipher suites, to
   * the node agents on the given nodes.
   */
  public SubTaskGroup createUpdateNodeAgentServerConfigTasks(Collection<NodeDetails> nodes) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(
            UpdateNodeAgentServerConfig.class.getSimpleName(), SubTaskGroupType.InstallingSoftware);
    for (NodeDetails node : nodes) {
      if (node.cloudInfo == null) {
        continue;
      }
      NodeTaskParams params = new NodeTaskParams();
      params.nodeName = node.nodeName;
      params.azUuid = node.azUuid;
      params.setUniverseUUID(taskParams().getUniverseUUID());
      UpdateNodeAgentServerConfig task = createTask(UpdateNodeAgentServerConfig.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    if (subTaskGroup.getSubTaskCount() > 0) {
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
    return subTaskGroup;
  }

  /**
   * Creates a task to delete unused root volumes matching the tags for both the nodes and the
   * universe. If volumeIds is not set or empty, all the matching volumes are deleted, else only the
   * specified matching volumes are deleted.
   *
   * @param universe the universe to which the nodes belong.
   * @param nodes the nodes to which the volumes were attached before.
   * @param volumeIds the volume IDs.
   * @return SubTaskGroup.
   */
  public SubTaskGroup createDeleteRootVolumesTasks(
      Universe universe, Collection<NodeDetails> nodes, Set<String> volumeIds) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteRootVolumes");
    for (NodeDetails node : nodes) {
      if (node.cloudInfo == null || CloudType.onprem.name().equals(node.cloudInfo.cloud)) {
        continue;
      }
      Cluster cluster = universe.getCluster(node.placementUuid);
      DeleteRootVolumes.Params params = new DeleteRootVolumes.Params();
      // Set the device information (numVolumes, volumeSize, etc.)
      params.deviceInfo = cluster.userIntent.evaluateDeviceInfoForNode(node);
      params.azUuid = node.azUuid;
      params.nodeName = node.nodeName;
      params.nodeUuid = node.nodeUuid;
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.volumeIds = volumeIds;
      params.isForceDelete = true;
      DeleteRootVolumes task = createTask(DeleteRootVolumes.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates a task list to pause the nodes and adds to the task queue.
   *
   * @param nodes : a collection of nodes that need to be paused.
   */
  public SubTaskGroup createPauseServerTasks(Universe universe, Collection<NodeDetails> nodes) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("PauseServer");
    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    for (NodeDetails node : nodes) {
      // Check if the private ip for the node is set. If not, that means we don't have
      // a clean state to pause the node. Log it and skip the node.
      if (node.cloudInfo.private_ip == null) {
        log.warn(
            String.format("Node %s doesn't have a private IP. Skipping pause.", node.nodeName));
        continue;
      }
      PauseServer.Params params = new PauseServer.Params();
      Cluster cluster = universe.getCluster(node.placementUuid);
      // Set the device information (numVolumes, volumeSize, etc.)
      params.deviceInfo = cluster.userIntent.evaluateDeviceInfoForNode(node);
      // Set the region name to the proper provider code so we can use it in the cloud API calls.
      params.azUuid = node.azUuid;
      // Add the node name.
      params.nodeName = node.nodeName;
      // Add the universe uuid.
      params.setUniverseUUID(taskParams().getUniverseUUID());
      // Add the instance type
      params.instanceType = node.cloudInfo.instance_type;
      // Assign the node IP to pause the node.
      params.nodeIP = node.cloudInfo.private_ip;
      params.useSystemd = userIntent.useSystemd;
      // Create the task to pause the server.
      PauseServer task = createTask(PauseServer.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      // Add it to the task list.
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Creates a task list to resume nodes in the universe and adds it to the task queue. */
  public SubTaskGroup createResumeServerTasks(Universe universe) {
    Collection<NodeDetails> nodes = universe.getNodes();
    SubTaskGroup subTaskGroup = createSubTaskGroup("ResumeServer");
    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    for (NodeDetails node : nodes) {
      // Check if the private ip for the node is set. If not, that means we don't have
      // a clean state to resume the node. Log it and skip the node.
      if (node.cloudInfo.private_ip == null) {
        log.warn(
            String.format(
                "Node %s doesn't have a private IP. Skipping node resume.", node.nodeName));
        continue;
      }
      Cluster cluster = universe.getCluster(node.placementUuid);
      ResumeServer.Params params = new ResumeServer.Params();
      // Set the device information (numVolumes, volumeSize, etc.)
      params.deviceInfo = cluster.userIntent.evaluateDeviceInfoForNode(node);
      // Set the region name to the proper provider code so we can use it in the cloud API calls.
      params.azUuid = node.azUuid;
      // Add the node name.
      params.nodeName = node.nodeName;
      // Add the universe uuid.
      params.setUniverseUUID(taskParams().getUniverseUUID());
      // Add the instance type
      params.instanceType = node.cloudInfo.instance_type;
      // Assign the node IP to resume the nodes.
      params.nodeIP = node.cloudInfo.private_ip;
      params.useSystemd = userIntent.useSystemd;
      // Create the task to resume the server.
      ResumeServer task = createTask(ResumeServer.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      // Add it to the task list.
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Create tasks to update the state of the nodes.
   *
   * @param nodes set of nodes to be updated.
   * @param nodeState State into which these nodes will be transitioned.
   */
  public SubTaskGroup createSetNodeStateTasks(
      Collection<NodeDetails> nodes, NodeDetails.NodeState nodeState) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("SetNodeState");
    for (NodeDetails node : nodes) {
      SetNodeState.Params params = new SetNodeState.Params();
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.azUuid = node.azUuid;
      params.nodeName = node.nodeName;
      params.state = nodeState;
      SetNodeState task = createTask(SetNodeState.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createWaitForKeyInMemoryTasks(List<NodeDetails> nodes) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForEncryptionKeyInMemory");
    for (NodeDetails node : nodes) {
      WaitForEncryptionKeyInMemory.Params params = new WaitForEncryptionKeyInMemory.Params();
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.nodeAddress = HostAndPort.fromParts(node.cloudInfo.private_ip, node.masterRpcPort);
      params.nodeName = node.nodeName;
      WaitForEncryptionKeyInMemory task = createTask(WaitForEncryptionKeyInMemory.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createWaitForKeyInMemoryTask(NodeDetails node) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForEncryptionKeyInMemory");
    WaitForEncryptionKeyInMemory.Params params = new WaitForEncryptionKeyInMemory.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.nodeAddress = HostAndPort.fromParts(node.cloudInfo.private_ip, node.masterRpcPort);
    params.nodeName = node.nodeName;
    WaitForEncryptionKeyInMemory task = createTask(WaitForEncryptionKeyInMemory.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Create task to execute a Cluster CTL command against specific process
   *
   * @param node node for which the CTL command needs to be executed
   * @param processType, Master/TServer process type
   * @param command, actual command (start, stop, create)
   * @return SubTaskGroup
   */
  public SubTaskGroup createServerControlTask(
      NodeDetails node,
      ServerType processType,
      String command,
      Consumer<AnsibleClusterServerCtl.Params> paramsCustomizer) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("AnsibleClusterServerCtl");
    subTaskGroup.addSubTask(getServerControlTask(node, processType, command, 0, paramsCustomizer));
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createServerControlTask(
      NodeDetails node, ServerType processType, String command) {
    return createServerControlTask(node, processType, command, params -> {});
  }

  /**
   * Create task to check if a specific process is ready to serve requests on a given node.
   *
   * @param node node for which the check needs to be executed.
   * @param serverType server process type on the node to the check.
   * @return SubTaskGroup
   */
  public SubTaskGroup createWaitForServerReady(NodeDetails node, ServerType serverType) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForServerReady");
    subTaskGroup.addSubTask(getWaitForServerReadyTask(node, serverType));
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public WaitForServerReady getWaitForServerReadyTask(NodeDetails node, ServerType serverType) {
    WaitForServerReady.Params params = new WaitForServerReady.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.nodeName = node.nodeName;
    params.serverType = serverType;
    params.waitTimeMs = getOrCreateExecutionContext().getWaitForServerReadyTimeout().toMillis();
    params.stallTimeoutMs =
        getOrCreateExecutionContext().getWaitForServerReadyStallTimeout().toMillis();
    WaitForServerReady task = createTask(WaitForServerReady.class);
    task.initialize(params);
    return task;
  }

  public SubTaskGroup createCheckFollowerLagTask(NodeDetails node, ServerType serverType) {
    return createCheckFollowerLagTasks(Collections.singletonList(node), serverType);
  }

  public SubTaskGroup createCheckFollowerLagTasks(List<NodeDetails> nodes, ServerType serverType) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("CheckFollowerLag");
    for (NodeDetails node : nodes) {
      ServerSubTaskParams params = new ServerSubTaskParams();
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.serverType = serverType;
      params.nodeName = node.nodeName;
      CheckFollowerLag task = createTask(CheckFollowerLag.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /*
   * Create subtask to determine that the node is not part of the universe quorum.
   * Checks that no tablets exists on the tserver (if applicable) and node ip is not
   * part of the quorum.
   *
   * @param universe universe for which the node belongs.
   * @param node node we want to check.
   */
  public void createCheckNodeSafeToDeleteTasks(Universe universe, Collection<NodeDetails> nodes) {
    boolean clusterMembershipCheckEnabled =
        confGetter.getConfForScope(universe, UniverseConfKeys.clusterMembershipCheckEnabled);
    if (clusterMembershipCheckEnabled) {
      SubTaskGroup subTaskGroup = createSubTaskGroup("CheckNodeSafeToDelete");
      for (NodeDetails node : nodes) {
        NodeTaskParams params = new NodeTaskParams();
        params.setUniverseUUID(taskParams().getUniverseUUID());
        params.nodeName = node.getNodeName();
        CheckNodeSafeToDelete task = createTask(CheckNodeSafeToDelete.class);
        task.initialize(params);
        subTaskGroup.addSubTask(task);
      }
      getRunnableTask().addSubTaskGroup(subTaskGroup);
      subTaskGroup.setSubTaskGroupType(SubTaskGroupType.ValidatingNode);
    }
  }

  public DumpEntitiesResponse dumpDbEntities(
      Universe universe, @Nullable Predicate<DumpEntitiesResponse> moreStopCondition) {
    return dumpDbEntities(universe, moreStopCondition, this.nodeUIApiHelper);
  }

  /**
   * Fetch DB entities from /dump-entities endpoint.
   *
   * @param universe the universe.
   * @param moreStopCondition more stop condition to be checked if needed.
   * @return the API response.
   */
  public static DumpEntitiesResponse dumpDbEntities(
      Universe universe,
      @Nullable Predicate<DumpEntitiesResponse> moreStopCondition,
      NodeUIApiHelper nodeUIApiHelper) {
    return dumpDbEntities(universe, moreStopCondition, nodeUIApiHelper, 60);
  }

  @VisibleForTesting
  static DumpEntitiesResponse dumpDbEntities(
      Universe universe,
      @Nullable Predicate<DumpEntitiesResponse> moreStopCondition,
      NodeUIApiHelper nodeUIApiHelper,
      long timeoutSecs) {
    // The leader is looked up on every attempt: it can move while this waits, e.g. when a new
    // placement makes the current leader step down.
    String noLeaderError =
        "Could not find the master leader node in universe " + universe.getUniverseUUID();
    AtomicBoolean leaderMissing = new AtomicBoolean();
    RetryTaskUntilCondition<DumpEntitiesResponse> waitForCheck =
        new RetryTaskUntilCondition<>(
            () -> {
              NodeDetails masterLeaderNode = universe.getMasterLeaderNode();
              leaderMissing.set(masterLeaderNode == null);
              if (masterLeaderNode == null) {
                log.warn(noLeaderError);
                return null;
              }
              HostAndPort masterLeaderHostPort =
                  HostAndPort.fromParts(
                      masterLeaderNode.cloudInfo.private_ip, masterLeaderNode.masterHttpPort);
              String masterLeaderUrl =
                  String.format(
                      "http://%s%s", masterLeaderHostPort.toString(), DUMP_ENTITIES_URL_SUFFIX);
              try {
                log.debug("Making url request to endpoint: {}", masterLeaderUrl);
                JsonNode masterLeaderDumpJson = nodeUIApiHelper.getRequest(masterLeaderUrl);
                DumpEntitiesResponse response =
                    Json.fromJson(masterLeaderDumpJson, DumpEntitiesResponse.class);
                if (response.getError() != null) {
                  log.warn(
                      "Url request to {} failed with error {}",
                      masterLeaderUrl,
                      response.getError());
                  return null;
                }
                return response;
              } catch (RuntimeException e) {
                String errMsg =
                    String.format(
                        "Error in sending request to endpoint: %s - %s",
                        masterLeaderUrl, e.getMessage());
                log.error(errMsg);
              }
              return null;
            },
            d -> d != null && (moreStopCondition == null || moreStopCondition.test(d)));
    try {
      return waitForCheck.retryWithBackoff(1, 2, timeoutSecs);
    } catch (RuntimeException e) {
      if (leaderMissing.get()) {
        throw new IllegalStateException(noLeaderError, e);
      }
      throw e;
    }
  }

  /**
   * Fetch leaderless tablets for the universe.
   *
   * @param universeUuid the universe UUID.
   * @return the set of leaderless tablet UUIDs.
   */
  public Set<String> getLeaderlessTablets(UUID universeUuid) {
    Universe universe = Universe.getOrBadRequest(universeUuid);
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      HostAndPort leaderMasterHostAndPort = client.getLeaderMasterHostAndPort();
      if (leaderMasterHostAndPort == null) {
        throw new RuntimeException(
            "Could not find the master leader address in universe "
                + taskParams().getUniverseUUID());
      }
      int httpPort = universe.getUniverseDetails().communicationPorts.masterHttpPort;
      HostAndPort hostAndPort = HostAndPort.fromParts(leaderMasterHostAndPort.getHost(), httpPort);
      String url =
          String.format("http://%s%s", hostAndPort.toString(), TABLET_REPLICATION_URL_SUFFIX);
      log.debug("Making url request to endpoint: {}", url);
      JsonNode response = nodeUIApiHelper.getRequest(url);
      log.debug("Received {}", response);
      JsonNode errors = response.get("error");
      if (errors != null) {
        throw new RuntimeException("Received error: " + errors.asText());
      }
      ArrayNode leaderlessTablets = (ArrayNode) response.get(LEADERLESS_TABLETS_KEY);
      if (leaderlessTablets == null) {
        throw new RuntimeException(
            "Unexpected response, no " + LEADERLESS_TABLETS_KEY + " in it: " + response);
      }
      Set<String> result = new HashSet<>();
      for (JsonNode leaderlessTabletInfo : leaderlessTablets) {
        result.add(leaderlessTabletInfo.get("tablet_uuid").asText());
      }
      return result;
    } catch (RuntimeException e) {
      log.error("Error in getting leaderless tablets {}", e.getMessage());
      throw e;
    } catch (Exception e) {
      log.error("Error in getting leaderless tablets {}", e.getMessage());
      throw new RuntimeException(e);
    }
  }

  /**
   * For a given node, finds the tablets assigned to its tserver (if relevant).
   *
   * @param universe universe for which the node belongs.
   * @param currentNode node we want to check.
   * @return a set of tablets for the associated tserver.
   */
  public Set<String> getTserverTablets(Universe universe, NodeDetails currentNode) {
    // TODO cloudEnabled is supposed to be a static config but this is read from runtime config to
    // make itests work.
    boolean cloudEnabled =
        confGetter.getConfForScope(
            Customer.get(universe.getCustomerId()), CustomerConfKeys.cloudEnabled);
    DumpEntitiesResponse dumpEntitiesResponse =
        dumpDbEntities(universe, null /* moreStopCondition */);
    boolean useSecondaryIp = GFlagsUtil.isUseSecondaryIP(universe, currentNode, cloudEnabled);
    HostAndPort currentNodeHP =
        HostAndPort.fromParts(
            useSecondaryIp
                ? currentNode.cloudInfo.secondary_private_ip
                : currentNode.cloudInfo.private_ip,
            currentNode.tserverRpcPort);
    return dumpEntitiesResponse.getTabletIdsByTserverAddress(currentNodeHP);
  }

  /**
   * After data-move is done, this method is invoked to verify that no tablets are assigned to the
   * blacklisted nodes. It throws illegal exception for the first node it finds.
   *
   * @param universe the universe.
   */
  public void verifyNoTabletsOnBlacklistedTservers(Universe universe) {
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      Set<HostAndPort> backlistedHostAndPorts = getBlacklistedHostAndPorts(universe, client);
      if (CollectionUtils.isEmpty(backlistedHostAndPorts)) {
        log.info("No tserver is blacklisted for universe {}", universe.getUniverseUUID());
        return;
      }
      dumpDbEntities(
          universe,
          r -> {
            for (HostAndPort hp : backlistedHostAndPorts) {
              Set<String> tabletIds = r.getTabletIdsByTserverAddress(hp);
              if (log.isDebugEnabled()) {
                log.debug(
                    "Number of tablets on tserver {} is {} tablets. Example tablets {}...",
                    hp.getHost(),
                    tabletIds.size(),
                    tabletIds.stream().limit(20).collect(Collectors.toSet()));
              }
              if (CollectionUtils.isNotEmpty(tabletIds)) {
                log.error(
                    "Expected 0 tablets on node {}. Got {} tablets",
                    hp.getHost(),
                    tabletIds.size());
                // Return false to retry the fetch and check.
                return false;
              }
            }
            return true;
          });
    } catch (Exception e) {
      log.error("Error in verifying no tablets on blacklisted tservers - {}", e.getMessage());
      throw new RuntimeException(
          "Error in verifying no tablets on blacklisted tservers - " + e.getMessage());
    }
  }

  private Set<HostAndPort> getBlacklistedHostAndPorts(Universe universe, YBClientApi client)
      throws Exception {
    return client.getMasterClusterConfig().getConfig().getServerBlacklist().getHostsList().stream()
        .map(
            hp -> {
              NodeDetails node = universe.getNodeByAnyIP(hp.getHost());
              if (node == null) {
                // The node can be an old permanently blacklisted one.
                log.info(
                    "Unknown blacklisted node {} in universe {}", hp, universe.getUniverseUUID());
                return null;
              }
              // Use the RPC port from node because it is generally not set in the HostAndPort
              // response.
              return HostAndPort.fromParts(hp.getHost(), node.tserverRpcPort);
            })
        .filter(Objects::nonNull)
        .collect(Collectors.toSet());
  }

  /**
   * Checks that no tablets are assigned on the current node, otherwise throws an error.
   *
   * @param universe the universe the current node is in.
   * @param currentNode the current node we are checking the number of tablets against.
   * @param error the error message to show when check fails.
   */
  public void checkNoTabletsOnNode(Universe universe, NodeDetails currentNode) {
    Duration timeout =
        confGetter.getConfForScope(universe, UniverseConfKeys.clusterMembershipCheckTimeout);
    boolean result =
        doWithExponentialTimeout(
            4000 /* initialDelayMs */,
            30000 /* maxDelaysMs */,
            timeout.toMillis(),
            () -> {
              Set<String> tabletsOnServer;
              try {
                tabletsOnServer = getTserverTablets(universe, currentNode);
              } catch (Exception e) {
                log.error(
                    "Error fetching tablets for node {}: {}",
                    currentNode.getNodeName(),
                    e.getMessage());
                return false;
              }
              log.debug(
                  "Number of tablets on node {}'s tserver is {} tablets",
                  currentNode.getNodeName(),
                  tabletsOnServer.size());

              if (!tabletsOnServer.isEmpty()) {
                log.debug(
                    "Expected 0 tablets on node {}. Got {} tablets. Example tablets {} ...",
                    currentNode.getNodeName(),
                    tabletsOnServer.size(),
                    tabletsOnServer.stream().limit(20).collect(Collectors.toSet()));
              }
              return tabletsOnServer.isEmpty();
            });
    if (!result) {
      throw new RuntimeException(
          String.format(
              "Could not verify that tserver %s has 0 tablets as expected."
                  + " Removal of a tserver with non-zero tablets can cause data loss."
                  + " To adjust this check, use the runtime configs %s and %s.",
              currentNode.getNodeName(),
              UniverseConfKeys.clusterMembershipCheckEnabled.getKey(),
              UniverseConfKeys.clusterMembershipCheckTimeout.getKey()));
    }
  }

  /*
   * Checks whether or not the node has a master process in the universe quorum
   *
   * @param universe universe for which the node belongs
   * @param currentNode node we want to check for
   * @return whether or not the node has a master process in the universe in the quorum
   */
  protected boolean nodeInMasterConfig(Universe universe, NodeDetails node) {
    String ip = node.cloudInfo.private_ip;
    String secondaryIp = node.cloudInfo.secondary_private_ip;
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      ListMasterRaftPeersResponse response = client.listMasterRaftPeers();
      List<PeerInfo> peers = response.getPeersList();
      return peers.stream().anyMatch(p -> p.hasHost(ip) || p.hasHost(secondaryIp));
    } catch (Exception e) {
      String msg =
          String.format(
              "Error when fetching listRaftPeersMasters rpc for node %s - %s",
              node.nodeName, e.getMessage());
      throw new RuntimeException(msg, e);
    }
  }

  /**
   * Gets the current masters reported by the DB for the given universe.
   *
   * @param universe the given universe.
   * @return Set of master nodes.
   */
  protected Set<NodeDetails> getRemoteMasterNodes(Universe universe) {
    String masterAddresses = universe.getMasterAddresses();
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      return client.listMasterRaftPeers().getPeersList().stream()
          .map(
              peerInfo -> {
                // The Raft private address can differ from YBA's private_ip for the same pod,
                // e.g. on K8s with Istio the master binds 0.0.0.0 and registers its headless
                // Service name, while YBA stores the per-pod Service name, which is the
                // broadcast address. hasHost matches either.
                NodeDetails node =
                    universe.getNodes().stream()
                        .filter(n -> n.isMaster && n.cloudInfo != null)
                        .filter(
                            n ->
                                peerInfo.hasHost(n.cloudInfo.private_ip)
                                    || peerInfo.hasHost(n.cloudInfo.secondary_private_ip))
                        .findFirst()
                        .orElse(null);
                if (node == null) {
                  String errMsg =
                      String.format(
                          "Master %s (broadcast %s) on DB is not in YBA masters %s",
                          peerInfo.getLastKnownPrivateIps(),
                          peerInfo.getLastKnownBroadcastIps(),
                          masterAddresses);
                  log.error(errMsg);
                  throw new IllegalStateException(errMsg);
                }
                return node;
              })
          .collect(Collectors.toSet());
    } catch (Exception e) {
      String msg =
          String.format(
              "Error while getting masters from DB. Current YBA masters %s - %s",
              masterAddresses, e.getMessage());
      log.error(msg, e);
      throw new RuntimeException(msg, e);
    }
  }

  /**
   * Create tasks to execute Cluster CTL command against specific process in parallel
   *
   * @param nodes set of nodes to issue control command in parallel.
   * @param processType, Master/TServer process type
   * @param command, actual command (start, stop, create)
   * @return SubTaskGroup
   */
  public SubTaskGroup createServerControlTasks(
      Collection<NodeDetails> nodes,
      ServerType processType,
      String command,
      Consumer<AnsibleClusterServerCtl.Params> paramsCustomizer) {
    Universe universe = getUniverse();
    return createServerControlTasks(
        n -> getUserIntentForExistingNode(universe, n),
        nodes,
        processType,
        command,
        paramsCustomizer);
  }

  public SubTaskGroup createServerControlTasks(
      Function<NodeDetails, UserIntent> intentGetter,
      Collection<NodeDetails> nodes,
      ServerType processType,
      String command,
      Consumer<AnsibleClusterServerCtl.Params> paramsCustomizer) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("AnsibleClusterServerCtl");
    for (NodeDetails node : nodes) {
      subTaskGroup.addSubTask(
          getServerControlTask(
              intentGetter.apply(node), node, processType, command, 0, paramsCustomizer));
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createServerControlTasks(
      List<NodeDetails> nodes, ServerType processType, String command) {
    return createServerControlTasks(nodes, processType, command, params -> {});
  }

  private AnsibleClusterServerCtl getServerControlTask(
      NodeDetails node,
      ServerType processType,
      String command,
      int sleepAfterCmdMillis,
      @Nullable Consumer<AnsibleClusterServerCtl.Params> paramsCustomizer) {
    return getServerControlTask(
        getUserIntentForExistingNode(getUniverse(), node),
        node,
        processType,
        command,
        sleepAfterCmdMillis,
        paramsCustomizer);
  }

  private AnsibleClusterServerCtl getServerControlTask(
      UserIntent userIntent,
      NodeDetails node,
      ServerType processType,
      String command,
      int sleepAfterCmdMillis,
      @Nullable Consumer<AnsibleClusterServerCtl.Params> paramsCustomizer) {
    AnsibleClusterServerCtl.Params params = new AnsibleClusterServerCtl.Params();
    // Add the node name.
    params.nodeName = node.nodeName;
    // Add the universe uuid.
    params.setUniverseUUID(taskParams().getUniverseUUID());
    // Add the az uuid.
    params.azUuid = node.azUuid;
    // The service and the command we want to run.
    params.process = processType.toString().toLowerCase();
    params.command = command;
    params.sleepAfterCmdMills = sleepAfterCmdMillis;
    params.userIntent = userIntent;

    params.setEnableYbc(taskParams().isEnableYbc());
    params.setYbcSoftwareVersion(taskParams().getYbcSoftwareVersion());
    params.installYbc = taskParams().installYbc;
    params.setYbcInstalled(taskParams().isYbcInstalled());
    // sshPortOverride, in case the passed imageBundle has a different port
    // configured for the region.
    params.sshPortOverride = node.sshPortOverride;

    // Set the InstanceType
    params.instanceType = node.cloudInfo.instance_type;
    params.useSystemd = userIntent.useSystemd;
    if (paramsCustomizer != null) {
      paramsCustomizer.accept(params);
    }
    // Create the Ansible task to get the server info.
    AnsibleClusterServerCtl task = createTask(AnsibleClusterServerCtl.class);
    task.initialize(params);
    return task;
  }

  /**
   * Create task to update the state of single node.
   *
   * @param node node for which we need to update the state
   * @param nodeState State into which these nodes will be transitioned.
   */
  public SubTaskGroup createSetNodeStateTask(NodeDetails node, NodeDetails.NodeState nodeState) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("SetNodeState");
    SetNodeState.Params params = new SetNodeState.Params();
    params.azUuid = node.azUuid;
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.nodeName = node.nodeName;
    params.state = nodeState;
    SetNodeState task = createTask(SetNodeState.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Create tasks to update the status of the nodes.
   *
   * @param nodes the set if nodes to be updated.
   * @param nodeStatus the status into which these nodes will be transitioned.
   */
  public SubTaskGroup createSetNodeStatusTasks(
      Collection<NodeDetails> nodes, NodeStatus nodeStatus) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("SetNodeStatus");
    for (NodeDetails node : nodes) {
      SetNodeStatus.Params params = new SetNodeStatus.Params();
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.azUuid = node.azUuid;
      params.nodeName = node.nodeName;
      params.nodeStatus = nodeStatus;
      SetNodeStatus task = createTask(SetNodeStatus.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Registers the universe with its Perf Advisor collector, in the mode asked: with YBM first when
   * it sends to an Aeon integration, then with the destination on the collector, then the universe
   * itself.
   */
  protected void createPaRegistrationTasks(
      UUID universeUuid,
      UUID paCollectorUuid,
      @Nullable PaRegistrationMode mode,
      @Nullable UUID paEndpointUuid,
      @Nullable UUID aeonIntegrationUuid) {
    // YBM hears of the universe before its collector is told to send YBM anything, and what YBM
    // refuses fails the task here.
    if (mode != null && mode.requiresExportConfig() && aeonIntegrationUuid != null) {
      SubTaskGroup aeonGroup =
          createSubTaskGroup("RegisterUniverseWithAeon", SubTaskGroupType.ConfigureUniverse);
      RegisterUniverseWithAeon.Params aeonParams = new RegisterUniverseWithAeon.Params();
      aeonParams.setUniverseUUID(universeUuid);
      aeonParams.aeonIntegrationUuid = aeonIntegrationUuid;
      RegisterUniverseWithAeon aeonTask = createTask(RegisterUniverseWithAeon.class);
      aeonTask.initialize(aeonParams);
      aeonTask.setUserTaskUUID(getUserTaskUUID());
      aeonGroup.addSubTask(aeonTask);
      getRunnableTask().addSubTaskGroup(aeonGroup);
    }

    // The destination has to exist on the collector before a universe can name it, so this runs
    // as its own group ahead of the registration rather than inside it.
    if (mode != null && mode.requiresExportConfig()) {
      SubTaskGroup pushGroup =
          createSubTaskGroup("PushPaExportConfig", SubTaskGroupType.ConfigureUniverse);
      PushPaExportConfig.Params pushParams = new PushPaExportConfig.Params();
      pushParams.setUniverseUUID(universeUuid);
      pushParams.paCollectorUuid = paCollectorUuid;
      pushParams.paEndpointUuid = paEndpointUuid;
      pushParams.aeonIntegrationUuid = aeonIntegrationUuid;
      PushPaExportConfig pushTask = createTask(PushPaExportConfig.class);
      pushTask.initialize(pushParams);
      pushTask.setUserTaskUUID(getUserTaskUUID());
      pushGroup.addSubTask(pushTask);
      getRunnableTask().addSubTaskGroup(pushGroup);
    }

    SubTaskGroup subTaskGroup =
        createSubTaskGroup("RegisterUniverseWithPaCollector", SubTaskGroupType.ConfigureUniverse);
    RegisterUniverseWithPaCollector.Params subtaskParams =
        new RegisterUniverseWithPaCollector.Params();
    subtaskParams.setUniverseUUID(universeUuid);
    subtaskParams.paCollectorUuid = paCollectorUuid;
    subtaskParams.mode = mode;
    subtaskParams.paEndpointUuid = paEndpointUuid;
    subtaskParams.aeonIntegrationUuid = aeonIntegrationUuid;
    RegisterUniverseWithPaCollector task = createTask(RegisterUniverseWithPaCollector.class);
    task.initialize(subtaskParams);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  /**
   * Unregisters the universe from its Perf Advisor collector, or with {@code
   * keepForAdvancedMetrics} switches its collection OFF where PA metrics are on.
   */
  protected void createPaUnregistrationTasks(UUID universeUuid, boolean keepForAdvancedMetrics) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("UnregisterUniverseFromPaCollector", SubTaskGroupType.ConfigureUniverse);
    UnregisterUniverseFromPaCollector.Params subtaskParams =
        new UnregisterUniverseFromPaCollector.Params();
    subtaskParams.setUniverseUUID(universeUuid);
    subtaskParams.keepForAdvancedMetrics = keepForAdvancedMetrics;
    UnregisterUniverseFromPaCollector task = createTask(UnregisterUniverseFromPaCollector.class);
    task.initialize(subtaskParams);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  /**
   * Brings the collectors of the universe's VM nodes in line with the Aeon pipeline the universe
   * has just gained or lost: rewrites their config, installing the collector where the universe
   * gains the pipeline and stopping it where nothing else needs it, then records the scrape
   * interval and ingest key the nodes run with. Runs after the subtask that sets or clears the
   * universe's Aeon integration, as the config is generated from the universe as it is then.
   * Kubernetes nodes are not touched: a sidecar's config changes only with its pod.
   *
   * <p>What is recorded is the integration as it is now, {@code sendingTo}, or nothing when the
   * universe stops sending. The nodes get the integration as it is when they are written, which a
   * rotation or an edit in between makes newer than the record. That only makes the sync loop write
   * them again; a record never claims a key or interval the nodes may lack.
   */
  protected void createAeonPipelineTasks(Universe universe, @Nullable AeonIntegration sendingTo) {
    boolean sending = sendingTo != null;
    if (!sending && !universe.getUniverseDetails().otelCollectorEnabled) {
      return;
    }
    List<NodeDetails> nodes =
        universe.getNodes().stream()
            .filter(n -> n.state == NodeState.Live && (n.isMaster || n.isTserver))
            .filter(
                n ->
                    universe.getCluster(n.placementUuid).getProviderCloudType(n)
                        != CloudType.kubernetes)
            .collect(Collectors.toList());
    if (nodes.isEmpty()) {
      return;
    }
    if (sending) {
      createUpdateUniverseFieldsTask(u -> u.getUniverseDetails().otelCollectorEnabled = true);
    }
    SubTaskGroup group =
        createSubTaskGroup("ManageOtelCollector", SubTaskGroupType.ManageOtelCollector);
    TelemetryConfig telemetryConfig = OtelCollectorUtil.getCurrentTelemetryConfig(universe);
    List<Cluster> clusters = universe.getUniverseDetails().clusters;
    for (NodeDetails node : nodes) {
      Cluster cluster = universe.getCluster(node.placementUuid);
      ManageOtelCollector.Params params = new ManageOtelCollector.Params();
      params.nodeName = node.nodeName;
      params.setUniverseUUID(universe.getUniverseUUID());
      params.azUuid = node.azUuid;
      params.installOtelCollector = sending;
      params.otelCollectorEnabled = true;
      params.telemetryConfig = telemetryConfig;
      params.deviceInfo = cluster.userIntent.evaluateDeviceInfoForNode(node);
      params.gflags = GFlagsUtil.getGFlagsForNode(node, ServerType.TSERVER, cluster, clusters);
      ManageOtelCollector task = createTask(ManageOtelCollector.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      group.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(group);
    Integer interval = sending ? sendingTo.getMetricsScrapeIntervalSec() : null;
    UUID keyId = sending ? sendingTo.currentKey().map(AeonIngestKey::getId).orElse(null) : null;
    createUpdateUniverseFieldsTask(
        u -> {
          u.getUniverseDetails().setPaMetricsScrapeIntervalSec(interval);
          u.getUniverseDetails().setAeonIngestKeyId(keyId);
        });
    createSwamperTargetUpdateTask(false);
  }

  /**
   * Create a task to update the swamper target file
   *
   * @param removeFile, flag to state if we want to remove the swamper or not
   */
  public void createSwamperTargetUpdateTask(boolean removeFile) {
    if (!config.getBoolean(MetricQueryHelper.PROMETHEUS_MANAGEMENT_ENABLED)) {
      return;
    }
    SubTaskGroup subTaskGroup = createSubTaskGroup("SwamperTargetFileUpdate");
    SwamperTargetsFileUpdate.Params params = new SwamperTargetsFileUpdate.Params();
    SwamperTargetsFileUpdate task = createTask(SwamperTargetsFileUpdate.class);
    params.universeUUID = taskParams().getUniverseUUID();
    params.removeFile = removeFile;
    task.initialize(params);
    subTaskGroup.setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  /**
   * Create a task to create a table.
   *
   * @param tableType type of the table.
   * @param tableName name of the table.
   * @param tableDetails table options and related details.
   * @param ifNotExist create only if it does not exist.
   */
  public SubTaskGroup createTableTask(
      TableType tableType, String tableName, TableDetails tableDetails, boolean ifNotExist) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("CreateTable");
    CreateTable task = createTask(CreateTable.class);
    CreateTable.Params params = new CreateTable.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.tableType = tableType;
    params.tableName = tableName;
    params.tableDetails = tableDetails;
    params.ifNotExist = ifNotExist;
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public void checkAndCreateRedisTableTask(Cluster primaryCluster) {
    if (primaryCluster.userIntent.enableYEDIS) {
      // Create a simple redis table.
      createTableTask(
              TableType.REDIS_TABLE_TYPE,
              YBClient.REDIS_DEFAULT_TABLE_NAME,
              null /* table details */,
              true /* ifNotExist */)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    }
  }

  /** Create a task to create write/read test table wor write/read metric and alert. */
  public SubTaskGroup createReadWriteTestTableTask(int numPartitions, boolean ifNotExist) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("CreateReadWriteTestTable");

    CreateTable task = createTask(CreateTable.class);

    ColumnDetails idColumn = new ColumnDetails();
    idColumn.isClusteringKey = true;
    idColumn.name = "id";
    idColumn.type = YQLDataType.SMALLINT;
    idColumn.sortOrder = SortOrder.ASC;

    TableDetails details = new TableDetails();
    details.tableName = WRITE_READ_TABLE;
    details.keyspace = SYSTEM_PLATFORM_DB;
    details.columns = new ArrayList<>();
    details.columns.add(idColumn);
    // Split at 0, 100, 200, 300 ... (numPartitions - 1) * 100
    if (numPartitions > 1) {
      details.splitValues =
          IntStream.range(0, numPartitions)
              .mapToObj(num -> String.valueOf(num * 100))
              .collect(Collectors.toList());
    }

    CreateTable.Params params = new CreateTable.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.tableType = TableType.PGSQL_TABLE_TYPE;
    params.tableName = details.tableName;
    params.tableDetails = details;
    params.ifNotExist = ifNotExist;

    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public void checkAndCreateReadWriteTestTableTask(Cluster primaryCluster) {
    boolean isWriteReadTableRelease =
        CommonUtils.isReleaseEqualOrAfter(
            MIN_WRITE_READ_TABLE_CREATION_RELEASE, primaryCluster.userIntent.ybSoftwareVersion);
    boolean isWriteReadTableEnabled =
        confGetter.getConfForScope(getUniverse(), UniverseConfKeys.dbReadWriteTest);
    if (primaryCluster.userIntent.enableYSQL
        && isWriteReadTableRelease
        && isWriteReadTableEnabled) {
      // Create read-write test table
      List<NodeDetails> tserverLiveNodes =
          getUniverse().getUniverseDetails().getNodesInCluster(primaryCluster.uuid).stream()
              .filter(nodeDetails -> nodeDetails.isTserver)
              .collect(Collectors.toList());
      createReadWriteTestTableTask(tserverLiveNodes.size(), true)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    }
  }

  public void checkAndCreateConsistencyCheckTableTask(Cluster primaryCluster) {
    if (primaryCluster.userIntent.enableYSQL) {
      createUpdateConsistencyCheckTask().setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    }
  }

  // The amp controller opens yb_storage at startup, so it must exist before the universe is
  // handed over.
  public void checkAndCreateYbStorageDatabaseTask(Cluster primaryCluster) {
    if (primaryCluster.userIntent.enableYSQL
        && confGetter.getGlobalConf(GlobalConfKeys.createYbStorageDb)) {
      SubTaskGroup subTaskGroup =
          createSubTaskGroup(
              CreateYbStorageDatabase.class.getSimpleName(), SubTaskGroupType.ConfigureUniverse);
      CreateYbStorageDatabase task = createTask(CreateYbStorageDatabase.class);
      CreateYbStorageDatabase.Params params = new CreateYbStorageDatabase.Params();
      params.setUniverseUUID(taskParams().getUniverseUUID());
      task.initialize(params);
      subTaskGroup.addSubTask(task);
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
  }

  public void createWaitForRpcClientCertTask(Universe universe) {
    if (!RpcClientCert.isClientCertRequired(universe)) {
      return;
    }
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(
            WaitForRpcClientCert.class.getSimpleName(), SubTaskGroupType.ConfigureUniverse);
    WaitForRpcClientCert task = createTask(WaitForRpcClientCert.class);
    WaitForRpcClientCert.Params params = new WaitForRpcClientCert.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  public SubTaskGroup createUpdateConsistencyCheckTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateConsistencyCheckTable");
    UpdateConsistencyCheck task = createTask(UpdateConsistencyCheck.class);
    UpdateConsistencyCheck.Params params = new UpdateConsistencyCheck.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Create a task to delete a table.
   *
   * @param params The necessary parameters for dropping a table.
   */
  public SubTaskGroup createDeleteTableFromUniverseTask(DeleteTableFromUniverse.Params params) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteTableFromUniverse");
    DeleteTableFromUniverse task = createTask(DeleteTableFromUniverse.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * It creates a subtask to delete a set of tables in one universe.
   *
   * <p>Note: DeleteTablesFromUniverse deletes the tables in sequence because the coreDB might not
   * support deleting several tables in parallel.
   *
   * @param universeUuid The UUID of the universe to delete the tables from
   * @param keyspaceTablesMap A map from keyspace name to a list of tables' names in that keyspace
   *     to be deleted
   */
  public SubTaskGroup createDeleteTablesFromUniverseTask(
      UUID universeUuid, Map<String, List<String>> keyspaceTablesMap) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteTablesFromUniverse");
    DeleteTablesFromUniverse.Params deleteTablesFromUniverseParams =
        new DeleteTablesFromUniverse.Params();
    deleteTablesFromUniverseParams.setUniverseUUID(universeUuid);
    deleteTablesFromUniverseParams.keyspaceTablesMap = keyspaceTablesMap;

    DeleteTablesFromUniverse task = createTask(DeleteTablesFromUniverse.class);
    task.initialize(deleteTablesFromUniverseParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Create a subtask to delete a database/keyspace if it exists.
   *
   * @param keyspaceName : name of the database/keyspace to delete.
   * @param tableType : Type of the Table YSQL/ YCQL
   */
  public SubTaskGroup createDeleteKeySpaceTask(
      String keyspaceName, TableType tableType, boolean ysqlForce) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteKeyspace");
    // Create required params for this subtask.
    DeleteKeyspace.Params params = new DeleteKeyspace.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.setKeyspace(keyspaceName);
    params.backupType = tableType;
    params.ysqlForce = ysqlForce;
    // Create the task.
    DeleteKeyspace task = createTask(DeleteKeyspace.class);
    // Initialize the task.
    task.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(task);
    // Add the task list to the task queue.
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createWaitForServersTasks(Collection<NodeDetails> nodes, ServerType type) {
    return createWaitForServersTasks(
        nodes,
        type,
        config.getDuration("yb.wait_for_server_timeout") /* default timeout */,
        null /* currentUniverseState */);
  }

  public SubTaskGroup createWaitForServersTasks(
      Collection<NodeDetails> nodes, ServerType type, @Nullable Universe currentUniverseState) {
    return createWaitForServersTasks(
        nodes,
        type,
        config.getDuration("yb.wait_for_server_timeout") /* default timeout */,
        currentUniverseState);
  }

  public SubTaskGroup createWaitForServersTasks(
      Collection<NodeDetails> nodes, ServerType type, Duration timeout) {
    return createWaitForServersTasks(nodes, type, timeout, null /* currentUniverseState */);
  }

  /**
   * Create a task list to ping all servers until they are up.
   *
   * @param nodes : a collection of nodes that need to be pinged.
   * @param type : Master or tserver type server running on this node.
   * @param timeout : time to wait for each rpc call to the server.
   * @param currentUniverseState : Universe state at the moment (not persisted in DB).
   */
  public SubTaskGroup createWaitForServersTasks(
      Collection<NodeDetails> nodes,
      ServerType type,
      Duration timeout,
      @Nullable Universe currentUniverseState) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForServer");
    for (NodeDetails node : nodes) {
      WaitForServer.Params params = new WaitForServer.Params();
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.nodeName = node.nodeName;
      params.serverType = type;
      params.serverWaitTimeoutMs = timeout.toMillis();
      params.currentUniverseState = currentUniverseState;
      WaitForServer task = createTask(WaitForServer.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createUpdateMountedDisksTask(
      NodeDetails node, String currentInstanceType, DeviceInfo currentDeviceInfo) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateMountedDisks");
    UpdateMountedDisks.Params params = new UpdateMountedDisks.Params();

    params.nodeName = node.nodeName;
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.azUuid = node.azUuid;
    params.instanceType = currentInstanceType;
    params.deviceInfo = currentDeviceInfo;
    if (StringUtils.isNotEmpty(node.machineImage)) {
      params.machineImage = node.machineImage;
    }

    UpdateMountedDisks updateMountedDisksTask = createTask(UpdateMountedDisks.class);
    updateMountedDisksTask.initialize(params);
    subTaskGroup.addSubTask(updateMountedDisksTask);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup updateGFlagsPersistTasks(
      Map<String, String> masterGFlags, Map<String, String> tserverGFlags) {
    return updateGFlagsPersistTasks(null, masterGFlags, tserverGFlags, null);
  }

  /** Creates a task to persist customized gflags to be used by server processes. */
  public SubTaskGroup updateGFlagsPersistTasks(
      @Nullable Cluster cluster,
      Map<String, String> masterGFlags,
      Map<String, String> tserverGFlags,
      @Nullable SpecificGFlags specificGFlags) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateAndPersistGFlags");
    UpdateAndPersistGFlags.Params params = new UpdateAndPersistGFlags.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.masterGFlags = masterGFlags;
    params.tserverGFlags = tserverGFlags;
    params.specificGFlags = specificGFlags;
    if (cluster != null) {
      params.clusterUUIDs = Collections.singletonList(cluster.uuid);
    }
    UpdateAndPersistGFlags task = createTask(UpdateAndPersistGFlags.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates a task to bulk import data from an s3 bucket into a given table.
   *
   * @param taskParams Info about the table and universe of the table to import into.
   */
  public SubTaskGroup createBulkImportTask(BulkImportParams taskParams) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("BulkImport");
    BulkImport task = createTask(BulkImport.class);
    task.initialize(taskParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates a task delete the given node name from the univers.
   *
   * @param nodeName name of a node in the taskparams' uuid universe.
   */
  public SubTaskGroup createDeleteNodeFromUniverseTask(String nodeName) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteNode");
    NodeTaskParams params = new NodeTaskParams();
    params.nodeName = nodeName;
    params.setUniverseUUID(taskParams().getUniverseUUID());
    DeleteNode task = createTask(DeleteNode.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Add or Remove Master process on the node.
   *
   * @param node the node to add/remove master process on.
   * @param isAdd whether Master is being added or removed.
   * @param subTask subtask type
   */
  public void createChangeConfigTasks(
      NodeDetails node, boolean isAdd, UserTaskDetails.SubTaskGroupType subTask) {
    boolean followerLagCheckEnabled =
        confGetter.getConfForScope(getUniverse(), UniverseConfKeys.followerLagCheckEnabled);
    createChangeConfigTask(node, isAdd, subTask);
    if (isAdd && followerLagCheckEnabled) {
      createCheckFollowerLagTask(node, ServerType.MASTER);
    }
  }

  private void createChangeConfigTask(
      NodeDetails node, boolean isAdd, UserTaskDetails.SubTaskGroupType subTask) {
    // Create a new task list for the change config so that it happens one by one.
    String subtaskGroupName =
        "ChangeMasterConfig(" + node.nodeName + ", " + (isAdd ? "add" : "remove") + ")";
    SubTaskGroup subTaskGroup = createSubTaskGroup(subtaskGroupName);
    // Create the task params.
    ChangeMasterConfig.Params params = new ChangeMasterConfig.Params();
    // Set the azUUID
    params.azUuid = node.azUuid;
    // Add the node name.
    params.nodeName = node.nodeName;
    // Add the universe uuid.
    params.setUniverseUUID(taskParams().getUniverseUUID());
    // This is an add master.
    params.opType =
        isAdd ? ChangeMasterConfig.OpType.AddMaster : ChangeMasterConfig.OpType.RemoveMaster;
    // Create the task.
    ChangeMasterConfig changeConfig = createTask(ChangeMasterConfig.class);
    changeConfig.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(changeConfig);
    // Add the task list to the task queue.
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    // Configure the user facing subtask for this task list.
    subTaskGroup.setSubTaskGroupType(subTask);
  }

  public SubTaskGroup createTServerTaskForNode(NodeDetails currentNode, String taskType) {
    return createTServerTaskForNode(currentNode, taskType, false /*isIgnoreError*/);
  }

  /**
   * Start T-Server process on the given node
   *
   * @param currentNode the node to operate upon
   * @param taskType Command start/stop
   * @return Subtask group
   */
  public SubTaskGroup createTServerTaskForNode(
      NodeDetails currentNode, String taskType, boolean isIgnoreError) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("AnsibleClusterServerCtl");
    AnsibleClusterServerCtl.Params params = new AnsibleClusterServerCtl.Params();
    UserIntent userIntent = getUserIntentForExistingNode(getUniverse(), currentNode);
    // Add the node name.
    params.nodeName = currentNode.nodeName;
    // Add the universe uuid.
    params.setUniverseUUID(taskParams().getUniverseUUID());
    // Add the az uuid.
    params.azUuid = currentNode.azUuid;
    // The service and the command we want to run.
    params.process = "tserver";
    params.command = taskType;
    params.isIgnoreError = isIgnoreError;
    // Set the InstanceType
    params.instanceType = currentNode.cloudInfo.instance_type;
    params.useSystemd = userIntent.useSystemd;
    params.userIntent = userIntent;
    // Create the Ansible task to get the server info.
    AnsibleClusterServerCtl task = createTask(AnsibleClusterServerCtl.class);
    task.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Wait for Master Leader Election
   *
   * @return subtask group
   */
  public SubTaskGroup createWaitForMasterLeaderTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForMasterLeader");
    WaitForMasterLeader task = createTask(WaitForMasterLeader.class);
    WaitForMasterLeader.Params params = new WaitForMasterLeader.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  // Helper function to create a process update object.
  private UpdateNodeProcess getUpdateTaskProcess(
      String nodeName, ServerType processType, Boolean isAdd) {
    // Create the task params.
    UpdateNodeProcess.Params params = new UpdateNodeProcess.Params();
    params.processType = processType;
    params.isAdd = isAdd;
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.nodeName = nodeName;
    UpdateNodeProcess updateNodeProcess = createTask(UpdateNodeProcess.class);
    updateNodeProcess.initialize(params);
    return updateNodeProcess;
  }

  /**
   * Update the process state across all the given servers in Yugaware DB.
   *
   * @param servers : Set of nodes whose process state is to be updated.
   * @param processType : process type: master or tserver.
   * @param isAdd : true if the process is being added, false otherwise.
   */
  public SubTaskGroup createUpdateNodeProcessTasks(
      Set<NodeDetails> servers, ServerType processType, Boolean isAdd) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateNodeProcess");
    for (NodeDetails server : servers) {
      UpdateNodeProcess updateNodeProcess =
          getUpdateTaskProcess(server.nodeName, processType, isAdd);
      // Add it to the task list.
      subTaskGroup.addSubTask(updateNodeProcess);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Update the given node's process state in Yugaware DB,
   *
   * @param nodeName : name of the node where the process state is to be updated.
   * @param processType : process type: master or tserver.
   * @param isAdd : boolean signifying if the process is being added or removed.
   * @return The subtask group.
   */
  public SubTaskGroup createUpdateNodeProcessTask(
      String nodeName, ServerType processType, Boolean isAdd) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateNodeProcess");
    UpdateNodeProcess updateNodeProcess = getUpdateTaskProcess(nodeName, processType, isAdd);
    // Add it to the task list.
    subTaskGroup.addSubTask(updateNodeProcess);
    // Add the task list to the task queue.
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createStartMasterTasks(Collection<NodeDetails> nodes) {
    return createStartServerTasks(nodes, ServerType.MASTER, null /* param customizer */);
  }

  public SubTaskGroup createStartTServerTasks(Collection<NodeDetails> nodes) {
    return createStartServerTasks(nodes, ServerType.TSERVER, null /* param customizer */);
  }

  /**
   * Creates subtasks to start the servers of the given type with the optional params customizer
   * callback.
   *
   * @param nodes the nodes on which the servers are to be started.
   * @param serverType the server type.
   * @param paramsCustomizer the callback to set custom params.
   * @return the subtask group.
   */
  public SubTaskGroup createStartServerTasks(
      Collection<NodeDetails> nodes,
      ServerType serverType,
      @Nullable Consumer<AnsibleClusterServerCtl.Params> paramsCustomizer) {
    return createServerControlTasks(
        // The pending intent only for nodes of a provider or cluster the stored intent lacks yet;
        // other nodes keep the stored intent, as stop does, whatever the request carried.
        n -> getUserIntentForExistingNode(getUniverse(), n),
        nodes,
        serverType,
        "start",
        paramsCustomizer);
  }

  /**
   * Creates a task list to stop the masters of the cluster and adds it to the task queue.
   *
   * @param nodes set of nodes to be stopped as master.
   */
  public SubTaskGroup createStopMasterTasks(Collection<NodeDetails> nodes) {
    return createStopServerTasks(nodes, ServerType.MASTER, false);
  }

  /**
   * Creates a task list to stop the tservers of the cluster and adds it to the task queue.
   *
   * @param nodes set of nodes to be stopped as tserver.
   */
  public SubTaskGroup createStopTServerTasks(Collection<NodeDetails> nodes) {
    return createStopServerTasks(nodes, ServerType.TSERVER, false);
  }

  /**
   * Creates a task list to stop the yb-controller process on cluster's node and adds it to the
   * queue.
   *
   * @param nodes set of nodes on which yb-controller has to be stopped
   */
  public SubTaskGroup createStopYbControllerTasks(
      Collection<NodeDetails> nodes, boolean isIgnoreError) {
    return createStopServerTasks(nodes, ServerType.CONTROLLER, isIgnoreError);
  }

  public SubTaskGroup createStopYbControllerTasks(Collection<NodeDetails> nodes) {
    return createStopYbControllerTasks(nodes, false /*isIgnoreError*/);
  }

  public SubTaskGroup createStopServerTasks(
      Collection<NodeDetails> nodes, ServerType serverType, boolean isIgnoreError) {
    return createStopServerTasks(nodes, serverType, params -> params.isIgnoreError = isIgnoreError);
  }

  /**
   * Creates subtasks to stop the servers of the given type with the optional params customizer
   * callback.
   *
   * @param nodes the nodes on which the servers are running.
   * @param serverType the server type.
   * @param paramsCustomizer the callback to set custom params.
   * @return the subtask group.
   */
  public SubTaskGroup createStopServerTasks(
      Collection<NodeDetails> nodes,
      ServerType serverType,
      @Nullable Consumer<AnsibleClusterServerCtl.Params> paramsCustomizer) {
    return createServerControlTasks(nodes, serverType, "stop", paramsCustomizer);
  }

  public SubTaskGroup createTableBackupTask(BackupTableParams taskParams) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("BackupTable");
    BackupTable task = createTask(BackupTable.class);
    task.initialize(taskParams);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  // Todo: This code is mostly copied from the createBackup task. Use these method in createBackup.
  public BackupTableParams getBackupTableParams(
      BackupRequestParams backupRequestParams, Set<String> tablesToBackup) {
    BackupTableParams backupTableParams = new BackupTableParams(backupRequestParams);
    backupHelper.maybeSetBackupRevertToPreRolesBehaviour(backupTableParams, getUniverse());
    List<BackupTableParams> backupTableParamsList = new ArrayList<>();
    HashMap<String, BackupTableParams> keyspaceMap = new HashMap<>();
    // Todo: add comments. Backup the whole keyspace.
    Universe universe = Universe.getOrBadRequest(backupRequestParams.getUniverseUUID());
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      ListTablesResponse listTablesResponse =
          client.getTablesList(
              null /* nameFilter */, true /* excludeSystemTables */, null /* namespace */);
      List<MasterDdlOuterClass.ListTablesResponsePB.TableInfo> tableInfoList =
          listTablesResponse.getTableInfoList();
      if (!backupTableParams.isFullBackup) {
        for (BackupRequestParams.KeyspaceTable keyspaceTable :
            backupRequestParams.keyspaceTableList) {
          BackupTableParams backupParams =
              new BackupTableParams(backupRequestParams, keyspaceTable.keyspace);
          if (CollectionUtils.isNotEmpty(keyspaceTable.tableUUIDList)) {
            Set<UUID> tableSet = new HashSet<>(keyspaceTable.tableUUIDList);
            for (UUID tableUUID : tableSet) {
              GetTableSchemaResponse tableSchema = null;
              try {
                tableSchema = client.getTableSchemaByUUID(tableUUID.toString().replace("-", ""));
              } catch (Exception e) {
                log.warn(
                    "Error fetching table with UUID: "
                        + tableUUID.toString()
                        + ", skipping backup.");
                continue;
              }
              // If table is not REDIS or YCQL, ignore.
              if (tableSchema.getTableType().equals(TableType.PGSQL_TABLE_TYPE)
                  || !tableSchema.getTableType().equals(backupRequestParams.backupType)
                  || tableSchema.getTableType().equals(TableType.TRANSACTION_STATUS_TABLE_TYPE)
                  || !keyspaceTable.keyspace.equals(tableSchema.getNamespace())) {
                log.info(
                    "Skipping backup of table with UUID: "
                        + tableUUID.toString()
                        + " and keyspace: "
                        + keyspaceTable.keyspace);
                continue;
              }
              backupParams.tableNameList.add(tableSchema.getTableName());
              backupParams.tableUUIDList.add(tableUUID);
              log.info(
                  "Queuing backup for table {}:{}",
                  tableSchema.getNamespace(),
                  CommonUtils.logTableName(tableSchema.getTableName()));
              if (tablesToBackup != null) {
                tablesToBackup.add(
                    String.format("%s:%s", tableSchema.getNamespace(), tableSchema.getTableName()));
              }
            }
            if (CollectionUtils.isNotEmpty(backupParams.tableUUIDList)) {
              backupTableParamsList.add(backupParams);
            }
          } else {
            backupParams.allTables = true;
            for (MasterDdlOuterClass.ListTablesResponsePB.TableInfo table : tableInfoList) {
              TableType tableType = table.getTableType();
              String tableKeySpace = table.getNamespace().getName();
              String tableUUIDString = table.getId().toStringUtf8();
              String tableName = table.getName();
              UUID tableUUID = getUUIDRepresentation(tableUUIDString);
              if (!tableType.equals(backupRequestParams.backupType)
                  || tableType.equals(TableType.TRANSACTION_STATUS_TABLE_TYPE)
                  || table.getRelationType().equals(MasterTypes.RelationType.INDEX_TABLE_RELATION)
                  || !keyspaceTable.keyspace.equals(tableKeySpace)) {
                log.info(
                    "Skipping keyspace/universe backup of table "
                        + tableUUID
                        + ". Expected keyspace is "
                        + keyspaceTable.keyspace
                        + "; actual keyspace is "
                        + tableKeySpace);
                continue;
              }

              if (tableType.equals(TableType.PGSQL_TABLE_TYPE)) {
                if (!keyspaceMap.containsKey(tableKeySpace)) {
                  keyspaceMap.put(tableKeySpace, backupParams);
                  backupTableParamsList.add(backupParams);
                  if (tablesToBackup != null) {
                    tablesToBackup.add(String.format("%s:%s", tableKeySpace, tableName));
                  }
                }
              } else if (tableType.equals(TableType.YQL_TABLE_TYPE)
                  || tableType.equals(TableType.REDIS_TABLE_TYPE)) {
                if (!keyspaceMap.containsKey(tableKeySpace)) {
                  keyspaceMap.put(tableKeySpace, backupParams);
                  backupTableParamsList.add(backupParams);
                }
                BackupTableParams currentBackup = keyspaceMap.get(tableKeySpace);
                currentBackup.tableNameList.add(tableName);
                currentBackup.tableUUIDList.add(tableUUID);
                if (tablesToBackup != null) {
                  tablesToBackup.add(String.format("%s:%s", tableKeySpace, tableName));
                }
              } else {
                log.error(
                    "Unrecognized table type {} for {}:{}",
                    tableType,
                    tableKeySpace,
                    CommonUtils.logTableName(tableName));
              }
              log.info(
                  "Queuing backup for table {}:{}",
                  tableKeySpace,
                  CommonUtils.logTableName(tableName));
            }
          }
        }
      } else {
        for (MasterDdlOuterClass.ListTablesResponsePB.TableInfo table : tableInfoList) {
          TableType tableType = table.getTableType();
          String tableKeySpace = table.getNamespace().getName();
          String tableUUIDString = table.getId().toStringUtf8();
          String tableName = table.getName();
          UUID tableUUID = getUUIDRepresentation(tableUUIDString);
          if (!tableType.equals(backupRequestParams.backupType)
              || tableType.equals(TableType.TRANSACTION_STATUS_TABLE_TYPE)
              || table.getRelationType().equals(MasterTypes.RelationType.INDEX_TABLE_RELATION)) {
            log.info("Skipping backup of table " + tableUUID);
            continue;
          }
          if (tableType.equals(TableType.PGSQL_TABLE_TYPE)
              && SYSTEM_PLATFORM_DB.equals(tableKeySpace)) {
            log.info("Skipping " + SYSTEM_PLATFORM_DB + " database");
            continue;
          }

          if (tableType.equals(TableType.PGSQL_TABLE_TYPE)) {
            if (!keyspaceMap.containsKey(tableKeySpace)) {
              BackupTableParams backupParams =
                  new BackupTableParams(backupRequestParams, tableKeySpace);
              backupParams.allTables = true;
              keyspaceMap.put(tableKeySpace, backupParams);
              backupTableParamsList.add(backupParams);
              if (tablesToBackup != null) {
                tablesToBackup.add(String.format("%s:%s", tableKeySpace, tableName));
              }
            }
          } else if (tableType.equals(TableType.YQL_TABLE_TYPE)
              || tableType.equals(TableType.REDIS_TABLE_TYPE)) {
            if (!keyspaceMap.containsKey(tableKeySpace)) {
              BackupTableParams backupParams =
                  new BackupTableParams(backupRequestParams, tableKeySpace);
              backupParams.allTables = true;
              keyspaceMap.put(tableKeySpace, backupParams);
              backupTableParamsList.add(backupParams);
            }
            BackupTableParams currentBackup = keyspaceMap.get(tableKeySpace);
            currentBackup.tableNameList.add(tableName);
            currentBackup.tableUUIDList.add(tableUUID);
            if (tablesToBackup != null) {
              tablesToBackup.add(String.format("%s:%s", tableKeySpace, tableName));
            }
          } else {
            log.error(
                "Unrecognized table type {} for {}:{}",
                tableType,
                tableKeySpace,
                CommonUtils.logTableName(tableName));
          }
          log.info(
              "Queuing backup for table {}:{}", tableKeySpace, CommonUtils.logTableName(tableName));
        }
      }
    } catch (Exception e) {
      log.error("{} hit error : {}", getName(), e.getMessage());
      throw new RuntimeException(e);
    }

    if (backupTableParamsList.isEmpty()) {
      throw new RuntimeException("Invalid Keyspaces or no tables to backup");
    }
    if (backupRequestParams.backupType.equals(TableType.YQL_TABLE_TYPE)
        && backupRequestParams.tableByTableBackup) {
      boolean isTableByTableAllowed =
          confGetter.getConfForScope(universe, UniverseConfKeys.allowTableByTableBackupYCQL);
      if (!isTableByTableAllowed) {
        throw new RuntimeException("YCQL Table by table backup not allowed for this universe");
      }
      backupTableParams.tableByTableBackup = true;
      backupTableParams.backupList = convertToPerTableParams(backupTableParamsList);
    } else {
      backupTableParams.backupList = backupTableParamsList;
    }
    if (confGetter.getConfForScope(universe, UniverseConfKeys.enableBackupsDuringDDL)) {
      backupTableParams.setEnableBackupsDuringDDL(true);
    }
    return backupTableParams;
  }

  private List<BackupTableParams> convertToPerTableParams(
      List<BackupTableParams> backupTableParamsList) {
    List<BackupTableParams> flatParamsList = new ArrayList<>();
    backupTableParamsList.stream()
        .forEach(
            bP -> {
              Iterator<UUID> tableUUIDIter = bP.tableUUIDList.iterator();
              Iterator<String> tableNameIter = bP.tableNameList.iterator();
              while (tableUUIDIter.hasNext()) {
                BackupTableParams perTableParam =
                    new BackupTableParams(bP, tableUUIDIter.next(), tableNameIter.next());
                perTableParam.tableByTableBackup = true;
                flatParamsList.add(perTableParam);
              }
            });
    return flatParamsList;
  }

  protected void handleFailedBackupAndRestore(
      List<Backup> backupList,
      List<Restore> restoreList,
      boolean isAbort,
      boolean isLoadBalancerAltered) {
    if (!CollectionUtils.isEmpty(backupList)) {
      for (Backup backup : backupList) {
        if (backup != null && !isAbort) {
          backup.refresh();
          if (backup.getState() == BackupState.InProgress) {
            backup.transitionState(BackupState.Failed);
            backup.setCompletionTime(new Date());
            backup.save();
          }
        }
      }
    }
    if (!CollectionUtils.isEmpty(restoreList)) {
      for (Restore restore : restoreList) {
        if (restore != null && !isAbort) {
          // Some of the restore related code, fetch the restore object from the DB by task UUID and
          // directly updates the DB without affecting the object that is already retrieved in the
          // parent task.
          restore.refresh();
          if (restore.getState() == Restore.State.InProgress) {
            restore.update(restore.getTaskUUID(), Restore.State.Failed);
          }
        }
      }
    }
    if (isLoadBalancerAltered) {
      setTaskQueueAndRun(
          () ->
              createLoadBalancerStateChangeTask(true)
                  .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.ConfigureUniverse));
    }
  }

  protected Backup createAllBackupSubtasks(
      BackupRequestParams backupRequestParams,
      SubTaskGroupType subTaskGroupType,
      boolean ybcBackup,
      @Nullable Set<String> tablesToBackup) {
    Predicate<ITask> predicate = t -> true;
    return createAllBackupSubtasks(
        backupRequestParams,
        subTaskGroupType,
        ybcBackup,
        null /* tablesToBackup */,
        predicate,
        false /* forXCluster */);
  }

  protected Backup createAllBackupSubtasks(
      BackupRequestParams backupRequestParams,
      SubTaskGroupType subTaskGroupType,
      boolean ybcBackup,
      @Nullable Set<String> tablesToBackup,
      Predicate<ITask> predicate,
      boolean forXCluster) {
    ObjectMapper mapper = new ObjectMapper();
    Universe universe = Universe.getOrBadRequest(backupRequestParams.getUniverseUUID());
    backupHelper.validateBackupRequest(
        backupRequestParams.keyspaceTableList, universe, backupRequestParams.backupType);
    BackupTableParams backupTableParams = getBackupTableParams(backupRequestParams, tablesToBackup);
    boolean isK8s = Util.isKubernetesBasedUniverse(universe);

    createPreflightValidateBackupTask(
            backupTableParams, ybcBackup, forXCluster /* validateStorageConfig */)
        .setSubTaskGroupType(SubTaskGroupType.PreflightChecks)
        .setShouldRunPredicate(predicate);

    if (!ybcBackup) {
      if (isK8s) {
        installThirdPartyPackagesTaskK8s(
                universe, InstallThirdPartySoftwareK8s.SoftwareUpgradeType.XXHSUM)
            .setSubTaskGroupType(SubTaskGroupType.InstallingThirdPartySoftware)
            .setShouldRunPredicate(predicate);
      } else {
        // Skip the backup tools installation as it depends on the removed ansible dependency
        log.warn(
            "YB Controller backup is not enabled. Assuming legacy backups tools are already"
                + " installed");
      }
    }

    if (backupRequestParams.alterLoadBalancer) {
      createLoadBalancerStateChangeTask(false)
          .setSubTaskGroupType(subTaskGroupType)
          .setShouldRunPredicate(predicate);
    }

    Backup backup;
    if (backupRequestParams.backupUUID != null) {
      backup =
          Backup.getOrBadRequest(backupRequestParams.customerUUID, backupRequestParams.backupUUID);
      backup.transitionState(Backup.BackupState.InProgress);
    } else {
      backup =
          Backup.create(
              backupRequestParams.customerUUID,
              backupTableParams,
              ybcBackup
                  ? Backup.BackupCategory.YB_CONTROLLER
                  : Backup.BackupCategory.YB_BACKUP_SCRIPT,
              Backup.BackupVersion.V2);
      backupRequestParams.backupUUID = backup.getBackupUUID();
      if (ybcBackup) {
        backup.getBackupInfo().initializeBackupDBStates();
      }
      if (!forXCluster) {
        // Save backupUUID to taskInfo of the CreateBackup task.
        try {
          TaskInfo.updateInTxn(
              getUserTaskUUID(), tf -> tf.setTaskParams(mapper.valueToTree(backupRequestParams)));
        } catch (Exception ex) {
          log.error(ex.getMessage());
        }
      }
    }
    backup.setTaskUUID(getUserTaskUUID());
    if (forXCluster) {
      backup.setHidden(true);
    }
    backup.save();
    backupTableParams = backup.getBackupInfo();
    backupTableParams.backupUuid = backup.getBackupUUID();
    backupTableParams.baseBackupUUID = backup.getBaseBackupUUID();

    // Remove hidden backup state if backup subtasks will be run.
    if (forXCluster) {
      createSetBackupHiddenStateTask(backup.getCustomerUUID(), backup.getBackupUUID(), false)
          .setSubTaskGroupType(subTaskGroupType)
          .setShouldRunPredicate(predicate);
    }

    if (ybcBackup) {
      createTableBackupTasksYbc(
          backupTableParams, backupRequestParams.parallelDBBackups, subTaskGroupType, predicate);
    } else {
      // Creating encrypted universe key file only needed for non-ybc backups.
      backupTableParams.backupList.forEach(
          paramEntry ->
              createEncryptedUniverseKeyBackupTask(paramEntry)
                  .setSubTaskGroupType(subTaskGroupType)
                  .setShouldRunPredicate(predicate));
      createTableBackupTaskYb(backupTableParams)
          .setSubTaskGroupType(subTaskGroupType)
          .setShouldRunPredicate(predicate);
    }

    if (backupRequestParams.alterLoadBalancer) {
      createLoadBalancerStateChangeTask(true)
          .setSubTaskGroupType(subTaskGroupType)
          .setShouldRunPredicate(predicate);
    }

    if (ybcBackup) {
      createMarkYBCBackupSucceeded(backup.getCustomerUUID(), backup.getBackupUUID())
          .setSubTaskGroupType(subTaskGroupType)
          .setShouldRunPredicate(predicate);
    }

    return backup;
  }

  // Save restore category to task params.
  private void getAndSaveRestoreBackupCategory(
      RestoreBackupParams restoreParams, TaskInfo taskInfo, boolean forXCluster) {
    Set<String> backupLocations =
        restoreParams.backupStorageInfoList.stream()
            .map(bSI -> bSI.storageLocation)
            .collect(Collectors.toSet());
    boolean isYbc =
        backupHelper.checkFileExistsOnBackupLocation(
            restoreParams.storageConfigUUID,
            restoreParams.customerUUID,
            backupLocations,
            restoreParams.getUniverseUUID(),
            YbcBackupUtil.YBC_SUCCESS_MARKER_FILE_NAME,
            true);
    restoreParams.category = isYbc ? BackupCategory.YB_CONTROLLER : BackupCategory.YB_BACKUP_SCRIPT;
    if (!forXCluster) {
      // Update task params for this
      ObjectMapper mapper = new ObjectMapper();
      taskInfo.setTaskParams(mapper.valueToTree(restoreParams));
      taskInfo.save();
    }
  }

  protected Restore createAllRestoreSubtasks(
      RestoreBackupParams restoreBackupParams, SubTaskGroupType subTaskGroupType) {
    return createAllRestoreSubtasks(
        restoreBackupParams, subTaskGroupType, t -> true, false /* forXCluster */);
  }

  protected Restore createAllRestoreSubtasks(
      RestoreBackupParams restoreBackupParams,
      SubTaskGroupType subTaskGroupType,
      Predicate<ITask> predicate,
      boolean forXCluster) {
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(getUserTaskUUID());
    Universe universe = Universe.getOrBadRequest(restoreBackupParams.getUniverseUUID());
    Cluster pCluster = universe.getUniverseDetails().getPrimaryCluster();

    // No validation for xcluster/localProvider type tasks, since the backup
    // itself is used for populating restore task.
    if (taskInfo.getTaskType().equals(TaskType.RestoreBackup)
        && !pCluster.userIntent.getAllCloudTypes().contains(CloudType.local)) {
      getAndSaveRestoreBackupCategory(restoreBackupParams, taskInfo, forXCluster);
      backupHelper.maybeSetRestoreRevertToPreRolesBehaviour(restoreBackupParams, getUniverse());
      createPreflightValidateRestoreTask(restoreBackupParams)
          .setSubTaskGroupType(SubTaskGroupType.PreflightChecks)
          .setShouldRunPredicate(predicate);
    }
    if (restoreBackupParams.alterLoadBalancer) {
      createLoadBalancerStateChangeTask(false)
          .setSubTaskGroupType(subTaskGroupType)
          .setShouldRunPredicate(predicate);
    }

    boolean isK8s =
        universe
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .getAllCloudTypes()
            .contains(CloudType.kubernetes);
    boolean isYbc = restoreBackupParams.category.equals(BackupCategory.YB_CONTROLLER);

    // Remove hidden restore state if restore subtasks will be run.
    if (forXCluster) {
      createSetRestoreHiddenStateTask(restoreBackupParams.prefixUUID, false)
          .setSubTaskGroupType(subTaskGroupType)
          .setShouldRunPredicate(predicate);
    }
    if (!isYbc) {
      if (isK8s) {
        installThirdPartyPackagesTaskK8s(
                universe, InstallThirdPartySoftwareK8s.SoftwareUpgradeType.XXHSUM)
            .setSubTaskGroupType(SubTaskGroupType.InstallingThirdPartySoftware)
            .setShouldRunPredicate(predicate);
      } else {
        // Skip the backup tools installation as it depends on the removed ansible dependency
        log.warn(
            "YB Controller backup is not enabled. Assuming legacy backups tools are already"
                + " installed");
      }
    }

    if (isYbc) {
      String currentYbcTaskId = restoreBackupParams.currentYbcTaskId;
      int idx = 0;
      for (BackupStorageInfo backupStorageInfo : restoreBackupParams.backupStorageInfoList) {
        if (restoreBackupParams.currentIdx <= idx) {
          if (currentYbcTaskId == null) {
            RestoreBackupParams restoreKeyParams =
                BackupUtil.createRestoreKeyParams(restoreBackupParams, backupStorageInfo);
            if (restoreKeyParams != null) {
              createEncryptedUniverseKeyRestoreTaskYbc(restoreKeyParams)
                  .setSubTaskGroupType(subTaskGroupType)
                  .setShouldRunPredicate(predicate);
            }
          }

          // Restore the data.
          RestoreBackupParams restoreDataParams =
              new RestoreBackupParams(
                  restoreBackupParams, backupStorageInfo, RestoreBackupParams.ActionType.RESTORE);
          createRestoreBackupYbcTask(restoreDataParams, idx)
              .setSubTaskGroupType(subTaskGroupType)
              .setShouldRunPredicate(predicate);
        }
        idx++;
      }
    } else {
      for (BackupStorageInfo backupStorageInfo : restoreBackupParams.backupStorageInfoList) {
        RestoreBackupParams restoreKeyParams =
            BackupUtil.createRestoreKeyParams(restoreBackupParams, backupStorageInfo);
        if (restoreKeyParams != null) {
          createRestoreBackupTask(restoreKeyParams)
              .setSubTaskGroupType(subTaskGroupType)
              .setShouldRunPredicate(predicate);
          createEncryptedUniverseKeyRestoreTaskYb(restoreKeyParams)
              .setSubTaskGroupType(subTaskGroupType)
              .setShouldRunPredicate(predicate);
        }
        // Restore the data.
        RestoreBackupParams restoreDataParams =
            new RestoreBackupParams(
                restoreBackupParams, backupStorageInfo, RestoreBackupParams.ActionType.RESTORE);
        createRestoreBackupTask(restoreDataParams)
            .setSubTaskGroupType(subTaskGroupType)
            .setShouldRunPredicate(predicate);
      }
    }

    if (restoreBackupParams.alterLoadBalancer) {
      createLoadBalancerStateChangeTask(true)
          .setSubTaskGroupType(subTaskGroupType)
          .setShouldRunPredicate(predicate);
    }

    Restore restore = null;
    if (restoreBackupParams.prefixUUID == null) {
      return restore;
    }
    Optional<Restore> restoreIfPresent = Restore.fetchRestore(restoreBackupParams.prefixUUID);
    if (restoreIfPresent.isPresent()) {
      restore = restoreIfPresent.get();
      restore.updateTaskUUID(getTaskUUID());
      restore.update(getTaskUUID(), Restore.State.InProgress);
    } else {
      log.info(
          "Creating entry for restore taskUUID: {}, restoreUUID: {} ",
          getTaskUUID(),
          restoreBackupParams.prefixUUID);
      restore = Restore.create(getTaskUUID(), restoreBackupParams);
    }

    if (forXCluster) {
      restore.setHidden(true);
      restore.update();
    }

    return restore;
  }

  protected SubTaskGroup createDeleteXClusterBackupRestoreEntriesTask(
      Backup backup, Restore restore) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteXClusterBackupRestoreEntries");
    DeleteXClusterBackupRestoreEntries.Params params =
        new DeleteXClusterBackupRestoreEntries.Params();
    params.backupUUID = backup.getBackupUUID();
    params.restoreUUID = restore.getRestoreUUID();
    params.customerUUID = backup.getCustomerUUID();
    log.debug("restore uuid {}", restore.getRestoreUUID());
    log.debug("backup uuid {}", backup.getBackupUUID());

    DeleteXClusterBackupRestoreEntries task = createTask(DeleteXClusterBackupRestoreEntries.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createSetRestoreStateTask(Restore restore, Restore.State state) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("SetRestoreState");
    SetRestoreState.Params params = new SetRestoreState.Params();
    params.restoreUUID = restore.getRestoreUUID();
    params.state = state;

    SetRestoreState task = createTask(SetRestoreState.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createCreatePitrConfigTask(
      Universe universe,
      String keyspaceName,
      TableType tableType,
      long retentionPeriodSeconds,
      long snapshotIntervalSeconds) {
    return createCreatePitrConfigTask(
        universe,
        keyspaceName,
        tableType,
        retentionPeriodSeconds,
        snapshotIntervalSeconds,
        null /* xClusterConfig */);
  }

  protected SubTaskGroup createCreatePitrConfigTask(
      Universe universe,
      String keyspaceName,
      TableType tableType,
      long retentionPeriodSeconds,
      long snapshotIntervalSeconds,
      @Nullable XClusterConfig xClusterConfig) {
    return createCreatePitrConfigTask(
        universe,
        keyspaceName,
        tableType,
        retentionPeriodSeconds,
        snapshotIntervalSeconds,
        xClusterConfig,
        false /* createdForDr */);
  }

  protected SubTaskGroup createCreatePitrConfigTask(
      Universe universe,
      String keyspaceName,
      TableType tableType,
      long retentionPeriodSeconds,
      long snapshotIntervalSeconds,
      @Nullable XClusterConfig xClusterConfig,
      boolean createdForDr) {
    return createCreatePitrConfigTask(
        universe,
        keyspaceName,
        tableType,
        retentionPeriodSeconds,
        snapshotIntervalSeconds,
        xClusterConfig,
        createdForDr,
        null /* name */);
  }

  /**
   * @param name The name of the PITR config; when it replaces a PITR config that had a name, it
   *     must be that name, because that is how the owner of that PITR config refers to it
   */
  protected SubTaskGroup createCreatePitrConfigTask(
      Universe universe,
      String keyspaceName,
      TableType tableType,
      long retentionPeriodSeconds,
      long snapshotIntervalSeconds,
      @Nullable XClusterConfig xClusterConfig,
      boolean createdForDr,
      @Nullable String name) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("CreatePitrConfig");
    CreatePitrConfigParams createPitrConfigParams = new CreatePitrConfigParams();
    createPitrConfigParams.setUniverseUUID(universe.getUniverseUUID());
    createPitrConfigParams.customerUUID = Customer.get(universe.getCustomerId()).getUuid();
    createPitrConfigParams.name = name;
    createPitrConfigParams.keyspaceName = keyspaceName;
    createPitrConfigParams.tableType = tableType;
    createPitrConfigParams.retentionPeriodInSeconds = retentionPeriodSeconds;
    createPitrConfigParams.xClusterConfig = xClusterConfig;
    createPitrConfigParams.intervalInSeconds = snapshotIntervalSeconds;
    createPitrConfigParams.createdForDr = createdForDr;

    CreatePitrConfig task = createTask(CreatePitrConfig.class);
    task.initialize(createPitrConfigParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createRestoreSnapshotScheduleTask(
      Universe universe, PitrConfig pitrConfig, long restoreTimeMs) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("RestoreSnapshotSchedule");
    RestoreSnapshotScheduleParams params = new RestoreSnapshotScheduleParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.pitrConfigUUID = pitrConfig.getUuid();
    params.restoreTimeInMillis = restoreTimeMs;
    RestoreSnapshotSchedule task = createTask(RestoreSnapshotSchedule.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createDeletePitrConfigTask(
      UUID pitrConfigUuid, UUID universeUUID, boolean ignoreErrors) {
    return createDeletePitrConfigTask(
        pitrConfigUuid, universeUUID, ignoreErrors, null /* recreatingXClusterConfig */);
  }

  /**
   * @param recreatingXClusterConfig The xCluster config that deletes the PITR config in order to
   *     recreate it; the subtask records on it that the PITR config was not created for DR, if that
   *     is the case, for the PITR config that replaces it to keep that ownership
   */
  protected SubTaskGroup createDeletePitrConfigTask(
      UUID pitrConfigUuid,
      UUID universeUUID,
      boolean ignoreErrors,
      @Nullable XClusterConfig recreatingXClusterConfig) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeletePitrConfig");
    DeletePitrConfig.Params deletePitrConfigParams = new DeletePitrConfig.Params();
    deletePitrConfigParams.setUniverseUUID(universeUUID);
    deletePitrConfigParams.pitrConfigUuid = pitrConfigUuid;
    deletePitrConfigParams.ignoreErrors = ignoreErrors;
    deletePitrConfigParams.recreatingXClusterConfig = recreatingXClusterConfig;

    DeletePitrConfig task = createTask(DeletePitrConfig.class);
    task.initialize(deletePitrConfigParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup installThirdPartyPackagesTaskK8s(
      Universe universe, InstallThirdPartySoftwareK8s.SoftwareUpgradeType upgradeType) {
    return installThirdPartyPackagesTaskK8s(universe, upgradeType, null /* universeParams */);
  }

  public SubTaskGroup installThirdPartyPackagesTaskK8s(
      Universe universe,
      InstallThirdPartySoftwareK8s.SoftwareUpgradeType upgradeType,
      @Nullable UniverseDefinitionTaskParams universeParams) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("InstallingThirdPartySoftware");
    InstallThirdPartySoftwareK8s task = createTask(InstallThirdPartySoftwareK8s.class);
    InstallThirdPartySoftwareK8s.Params params = new InstallThirdPartySoftwareK8s.Params();
    params.universeUUID = universe.getUniverseUUID();
    params.softwareType = upgradeType;
    if (universeParams != null) {
      params.universeParams = universeParams;
    }
    task.initialize(params);

    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createTableBackupTaskYb(BackupTableParams taskParams) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("BackupTableYb", taskParams.ignoreErrors);
    BackupTableYb task = createTask(BackupTableYb.class);
    task.initialize(taskParams);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createPreflightValidateBackupTask(
      BackupTableParams backupParams, boolean ybcBackup, boolean validateStorageConfig) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("BackupPreflightValidate");
    BackupPreflightValidate task = createTask(BackupPreflightValidate.class);
    BackupPreflightValidate.Params params =
        new BackupPreflightValidate.Params(backupParams, ybcBackup, validateStorageConfig);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createBackupStorageConfigValidateTask(
      UUID storageConfigUUID, UUID customerUUID, UUID universeUUID, boolean ybcBackup) {
    return doInPrecheckSubTaskGroup(
        "BackupStorageConfigValidate",
        group -> {
          BackupStorageConfigValidate task = createTask(BackupStorageConfigValidate.class);
          BackupStorageConfigValidate.Params params = new BackupStorageConfigValidate.Params();
          params.storageConfigUUID = storageConfigUUID;
          params.customerUUID = customerUUID;
          params.universeUUID = universeUUID;
          params.ybcBackup = ybcBackup;
          task.initialize(params);
          task.setUserTaskUUID(getUserTaskUUID());
          group.addSubTask(task);
        });
  }

  public SubTaskGroup createPreflightValidateBackupTask(
      UUID storageConfigUUID, UUID customerUUID, UUID universeUUID, boolean ybcBackup) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("BackupPreflightValidate");
    BackupPreflightValidate task = createTask(BackupPreflightValidate.class);
    BackupPreflightValidate.Params params =
        new BackupPreflightValidate.Params(
            storageConfigUUID, customerUUID, universeUUID, ybcBackup);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createPreflightValidateRestoreTask(RestoreBackupParams restoreParams) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("RestorePreflightValidate");
    RestorePreflightValidate task = createTask(RestorePreflightValidate.class);
    task.initialize(restoreParams);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public void createTableBackupTasksYbc(
      BackupTableParams backupParams,
      int parallelDBBackups,
      SubTaskGroupType subTaskGroupType,
      Predicate<ITask> predicate) {
    SubTaskGroup doneGroup = createSubTaskGroup("BackupTableYBC", subTaskGroupType);
    doneGroup.setShouldRunPredicate(predicate);
    SubTaskGroup subTaskGroup = createSubTaskGroup("BackupTableYbc", subTaskGroupType);
    subTaskGroup.setShouldRunPredicate(predicate);
    Universe universe = Universe.getOrBadRequest(backupParams.getUniverseUUID());
    YbcBackupNodeRetriever nodeRetriever =
        new YbcBackupNodeRetriever(universe, parallelDBBackups, backupParams.backupDBStates);
    Duration scheduleRetention = ScheduleUtil.getScheduleRetention(backupParams.baseBackupUUID);
    Backup previousBackup =
        (!backupParams.baseBackupUUID.equals(backupParams.backupUuid))
            ? Backup.getLastSuccessfulBackupInChain(
                backupParams.customerUuid, backupParams.baseBackupUUID)
            : null;
    backupParams.backupList.stream()
        .filter(
            paramsEntry ->
                !backupParams.backupDBStates.get(paramsEntry.backupParamsIdentifier)
                    .alreadyScheduled)
        .filter(
            /* Filter out the entries that have gotten a node ip*/
            paramsEntry ->
                !Strings.isNullOrEmpty(
                    backupParams.backupDBStates.get(paramsEntry.backupParamsIdentifier).nodeIp))
        .forEach(
            /* Create the subtasks */
            paramsEntry -> {
              BackupTableYbc task = createTask(BackupTableYbc.class);
              log.debug("creating backup table task for entry with nodeip");
              BackupTableYbc.Params backupYbcParams =
                  new BackupTableYbc.Params(paramsEntry, nodeRetriever, universe);
              backupYbcParams.previousBackup = previousBackup;
              backupYbcParams.nodeIp =
                  backupParams.backupDBStates.get(paramsEntry.backupParamsIdentifier).nodeIp;
              backupYbcParams.taskID =
                  backupParams.backupDBStates.get(paramsEntry.backupParamsIdentifier)
                      .currentYbcTaskId;
              backupYbcParams.scheduleRetention = scheduleRetention;
              backupYbcParams.setRevertToPreRolesBehaviour(
                  backupParams.getRevertToPreRolesBehaviour());
              backupYbcParams.setEnableBackupsDuringDDL(backupParams.getEnableBackupsDuringDDL());
              task.initialize(backupYbcParams);
              task.setUserTaskUUID(getUserTaskUUID());
              doneGroup.addSubTask(task);
            });
    getRunnableTask().addSubTaskGroup(doneGroup);
    backupParams.backupList.stream()
        .filter(
            paramsEntry ->
                !backupParams.backupDBStates.get(paramsEntry.backupParamsIdentifier)
                    .alreadyScheduled)
        .filter(
            /* Filter out the entries that have not gotten a node ip*/
            paramsEntry ->
                Strings.isNullOrEmpty(
                    backupParams.backupDBStates.get(paramsEntry.backupParamsIdentifier).nodeIp))
        .forEach(
            /* Create the subtasks */
            paramsEntry -> {
              BackupTableYbc task = createTask(BackupTableYbc.class);
              BackupTableYbc.Params backupYbcParams =
                  new BackupTableYbc.Params(paramsEntry, nodeRetriever, universe);
              backupYbcParams.previousBackup = previousBackup;
              backupYbcParams.nodeIp =
                  backupParams.backupDBStates.get(paramsEntry.backupParamsIdentifier).nodeIp;
              backupYbcParams.taskID =
                  backupParams.backupDBStates.get(paramsEntry.backupParamsIdentifier)
                      .currentYbcTaskId;
              backupYbcParams.scheduleRetention = scheduleRetention;
              backupYbcParams.setEnableBackupsDuringDDL(backupParams.getEnableBackupsDuringDDL());
              backupYbcParams.setRevertToPreRolesBehaviour(
                  backupParams.getRevertToPreRolesBehaviour());
              task.initialize(backupYbcParams);
              task.setUserTaskUUID(getUserTaskUUID());
              subTaskGroup.addSubTask(task);
            });
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  public SubTaskGroup createSetBackupHiddenStateTask(
      UUID customerUUID, UUID backupUUID, boolean hidden) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("SetBackupHiddenState");
    SetBackupHiddenState task = createTask(SetBackupHiddenState.class);
    SetBackupHiddenState.Params params = new SetBackupHiddenState.Params();
    params.customerUUID = customerUUID;
    params.backupUUID = backupUUID;
    params.hidden = hidden;
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createSetRestoreHiddenStateTask(UUID restoreUUID, boolean hidden) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("SetRestoreHiddenState");
    SetRestoreHiddenState task = createTask(SetRestoreHiddenState.class);
    SetRestoreHiddenState.Params params = new SetRestoreHiddenState.Params();
    params.restoreUUID = restoreUUID;
    params.hidden = hidden;
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createRestoreBackupTask(RestoreBackupParams taskParams) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("RestoreBackupYb");
    RestoreBackupYb task = createTask(RestoreBackupYb.class);
    task.initialize(taskParams);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createRestoreBackupYbcTask(RestoreBackupParams taskParams, int index) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("RestoreBackupYbc");
    RestoreBackupYbc task = createTask(RestoreBackupYbc.class);
    RestoreBackupYbc.Params restoreParams = new RestoreBackupYbc.Params(taskParams);
    restoreParams.index = index;
    task.initialize(restoreParams);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createDeleteBackupTasks(List<Backup> backups, UUID customerUUID) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteBackup");
    for (Backup backup : backups) {
      DeleteBackup.Params params = new DeleteBackup.Params();
      params.backupUUID = backup.getBackupUUID();
      params.customerUUID = customerUUID;
      DeleteBackup task = createTask(DeleteBackup.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createDeleteBackupYbTasks(List<Backup> backups, UUID customerUUID) {
    return createDeleteBackupYbTasks(backups, customerUUID, false /* ignoreErrors */);
  }

  public SubTaskGroup createDeleteBackupYbTasks(
      List<Backup> backups, UUID customerUUID, boolean ignoreErrors) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteBackupYb");
    for (Backup backup : backups) {
      DeleteBackupYb.Params params = new DeleteBackupYb.Params();
      params.backupUUID = backup.getBackupUUID();
      params.customerUUID = customerUUID;
      params.ignoreErrors = ignoreErrors;
      DeleteBackupYb task = createTask(DeleteBackupYb.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createEncryptedUniverseKeyBackupTask() {
    return createEncryptedUniverseKeyBackupTask((BackupTableParams) taskParams());
  }

  public SubTaskGroup createEncryptedUniverseKeyBackupTask(BackupTableParams params) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("BackupUniverseKeys");
    BackupUniverseKeys task = createTask(BackupUniverseKeys.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createEncryptedUniverseKeyRestoreTask(BackupTableParams params) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("RestoreUniverseKeys");
    RestoreUniverseKeys task = createTask(RestoreUniverseKeys.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createEncryptedUniverseKeyRestoreTaskYb(RestoreBackupParams params) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("RestoreUniverseKeysYb");
    RestoreUniverseKeysYb task = createTask(RestoreUniverseKeysYb.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createEncryptedUniverseKeyRestoreTaskYbc(RestoreBackupParams params) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("RestoreUniverseKeysYbc");
    RestoreUniverseKeysYbc task = createTask(RestoreUniverseKeysYbc.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates a task to upgrade desired ybc version on a universe.
   *
   * @param universeUUID universe on which ybc need to be upgraded
   * @param ybcVersion desired ybc version
   * @param validateOnlyMasterLeader flag to check only if master leader node's ybc is upgraded or
   *     not
   */
  public SubTaskGroup createUpgradeYbcTask(
      UUID universeUUID, String ybcVersion, boolean validateOnlyMasterLeader) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpgradeYbc");
    UpgradeYbc task = createTask(UpgradeYbc.class);
    UpgradeYbc.Params params = new UpgradeYbc.Params();
    params.universeUUID = universeUUID;
    params.ybcVersion = ybcVersion;
    params.validateOnlyMasterLeader = validateOnlyMasterLeader;
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates a task to upgrade desired ybc version on a k8s universe.
   *
   * @param universeUUID universe on which ybc need to be upgraded
   * @param ybcSoftwareVersion desired ybc version not
   */
  public SubTaskGroup createUpgradeYbcTaskOnK8s(UUID universeUUID, String ybcSoftwareVersion) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpgradeYbc");
    InstallYbcSoftwareOnK8s task = createTask(InstallYbcSoftwareOnK8s.class);
    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(universeUUID);
    params.setYbcSoftwareVersion(ybcSoftwareVersion);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Create subtask for copying YBC package on K8s pod and add to subtask group. Callsite should
   * check if this does not need to be run for some universes, for eg: Universes using inbuilt YBC
   * in K8s.
   *
   * @param subTaskGroup
   * @param node
   * @param providerUUID
   * @param ybcSoftwareVersion
   * @param ybcGflags
   * @param placement (Optional)
   */
  public void createKubernetesYbcCopyPackageSubTask(
      SubTaskGroup subTaskGroup,
      NodeDetails node,
      UUID providerUUID,
      String ybcSoftwareVersion,
      Map<String, String> ybcGflags,
      @Nullable KubernetesPlacement placement) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.commandType = KubernetesCommandExecutor.CommandType.COPY_PACKAGE;
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.ybcServerName = node.nodeName;
    // Capture the stable node identifier alongside the name so KubernetesCommandExecutor
    // can survive a rename between here and subtask execution (see resolveTargetNode).
    params.nodeUuid = node.nodeUuid;
    params.setYbcSoftwareVersion(ybcSoftwareVersion);
    params.ybcGflags = ybcGflags;
    params.providerUUID = providerUUID;
    if (placement != null) {
      params.placementInfo = placement.placementInfo;
    }
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
  }

  /**
   * Create subtask for running YBC action and add to subtask group.
   *
   * @param subTaskGroup
   * @param node
   * @param providerUUID
   * @param isReadOnlyCluster
   * @param command
   * @param placement (Optional)
   */
  public void createKubernetesYbcActionSubTask(
      SubTaskGroup subTaskGroup,
      NodeDetails node,
      UUID providerUUID,
      boolean isReadOnlyCluster,
      String command,
      @Nullable KubernetesPlacement placement) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.commandType = KubernetesCommandExecutor.CommandType.YBC_ACTION;
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.ybcServerName = node.nodeName;
    // Capture the stable node identifier alongside the name so KubernetesCommandExecutor
    // can survive a rename between here and subtask execution (see resolveTargetNode).
    params.nodeUuid = node.nodeUuid;
    params.isReadOnlyCluster = isReadOnlyCluster;
    params.providerUUID = providerUUID;
    params.command = command;
    if (placement != null) {
      params.placementInfo = placement.placementInfo;
    }
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
  }

  @FunctionalInterface
  public interface PreInMemoryApplyTask {
    public void runPreApply(Universe u, Map<String, String> gflags);
  }

  protected void createSetYbcThrottleParamsSubTasks(
      Universe universe, YbcThrottleParameters throttleParams, YbcManager ybcManager) {
    createSetYbcThrottleParamsSubTasks(
        universe, throttleParams, ybcManager, null /* preInMemoryApplyTask */);
  }

  protected void createSetYbcThrottleParamsSubTasks(
      Universe universe,
      YbcThrottleParameters throttleParams,
      YbcManager ybcManager,
      @Nullable PreInMemoryApplyTask preInMemoryApplyTask) {
    Map<String, String> currentYbcFlagsMap =
        new HashMap<>(universe.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags);

    List<SubTaskGroup> inMemoryGflagsUpgrades = new ArrayList<>();
    Util.splitTserversByProviders(universe)
        .forEach(
            (providerUUID, nodes) -> {
              ControllerFlagsSetRequest controllerFlagsSetRequest =
                  ybcManager.prepareFlagsSetRequest(
                      universe,
                      Provider.getOrBadRequest(providerUUID),
                      nodes,
                      throttleParams,
                      currentYbcFlagsMap);
              for (Cluster c : universe.getUniverseDetails().clusters) {
                List<NodeDetails> clusterNodes =
                    nodes.stream()
                        .filter(n -> n.isInPlacement(c.uuid))
                        .collect(Collectors.toList());
                if (!clusterNodes.isEmpty()) {
                  inMemoryGflagsUpgrades.add(
                      createSetYbcThrottleParamsInMemory(
                          universe, clusterNodes, controllerFlagsSetRequest));
                }
              }
            });

    // For universe using in-built YBC, run helm upgrade with new ybc gflags
    if (preInMemoryApplyTask != null) {
      preInMemoryApplyTask.runPreApply(universe, currentYbcFlagsMap);
    }
    // Apply YBC gflags in memory
    inMemoryGflagsUpgrades.stream().forEach(sTG -> getRunnableTask().addSubTaskGroup(sTG));

    createUpdateYbcGFlagInTheUniverseDetailsTask(currentYbcFlagsMap)
        .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
  }

  /**
   * Create subtask to set controller flags in-memory on YB-Controller servers.
   *
   * @param universe
   * @param nodes
   * @param controllerFlagsRequest
   */
  public SubTaskGroup createSetYbcThrottleParamsInMemory(
      Universe universe,
      List<NodeDetails> nodes,
      ControllerFlagsSetRequest controllerFlagsRequest) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("SetYbcThrottleParamsInMemory", SubTaskGroupType.UpdatingYbcGFlags);
    SetYbcThrottleParamsInMemory.Params params = new SetYbcThrottleParamsInMemory.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.setNodes(nodes);
    params.setControllerFlagsRequest(controllerFlagsRequest);
    SetYbcThrottleParamsInMemory task = createTask(SetYbcThrottleParamsInMemory.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    return subTaskGroup;
  }

  public void handleUnavailableYbcServers(Universe universe, YbcManager ybcManager) {
    if (universe.getUniverseDetails().getPrimaryCluster().userIntent.isUseYbdbInbuiltYbc()) {
      log.debug("Skipping configure YBC as 'useYBDBInbuiltYbc' is enabled");
      return;
    }
    int ybcPort = universe.getUniverseDetails().communicationPorts.ybControllerrRpcPort;
    Map<String, String> ybcGflags =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybcFlags;
    String ybcSoftwareVersion = ybcManager.getStableYbcVersion();
    Consumer<AnsibleClusterServerCtl.Params> paramsCustomizer = params -> {};

    String configureSubTaskDescription =
        String.format("ConfigureYbcServer on Universe %s", universe.getUniverseUUID());
    SubTaskGroup configureYbcGroup =
        createSubTaskGroup(
            configureSubTaskDescription,
            SubTaskGroupType.ConfigureUniverse,
            true /* ignoreErrors */);
    SubTaskGroup stopYbcActionGroup =
        createSubTaskGroup(
            "StopYbcAction", SubTaskGroupType.StoppingNodeProcesses, true /* ignoreErrors */);
    SubTaskGroup startYbcActionGroup =
        createSubTaskGroup(
            "StartYbcAction", SubTaskGroupType.StartingNodeProcesses, true /* ignoreErrors */);

    List<NodeDetails> reinstallNodes = new ArrayList<>();
    for (Cluster cluster : universe.getUniverseDetails().clusters) {
      universe.getTserversInCluster(cluster.uuid).stream()
          .filter(NodeDetails::isQueryable)
          .filter(node -> !ybcManager.ybcPingCheck(node.cloudInfo.private_ip, universe, ybcPort))
          .forEach(
              node -> {
                boolean isK8s = cluster.getProviderCloudType(node) == CloudType.kubernetes;
                if (isK8s) {
                  UUID providerUUID = cluster.getProviderUUIDForNode(node);
                  createKubernetesYbcCopyPackageSubTask(
                      configureYbcGroup,
                      node,
                      providerUUID,
                      ybcSoftwareVersion,
                      ybcGflags,
                      null /* placement */);
                  createKubernetesYbcActionSubTask(
                      stopYbcActionGroup,
                      node,
                      providerUUID,
                      cluster.clusterType == ClusterType.ASYNC,
                      "stop" /* command */,
                      null /* placement */);
                } else {
                  AnsibleConfigureServers.Params params =
                      ybcManager.getAnsibleConfigureYbcServerTaskParams(
                          universe,
                          node,
                          ybcGflags,
                          UpgradeTaskType.YbcGFlags,
                          UpgradeTaskSubType.YbcGflagsUpdate);
                  AnsibleConfigureServers task = createTask(AnsibleConfigureServers.class);
                  task.initialize(params);
                  task.setUserTaskUUID(getUserTaskUUID());
                  configureYbcGroup.addSubTask(task);
                  stopYbcActionGroup.addSubTask(
                      getServerControlTask(
                          node,
                          ServerType.CONTROLLER,
                          "stop" /* command */,
                          0 /* sleepAfterCmdMillis */,
                          paramsCustomizer));
                  startYbcActionGroup.addSubTask(
                      getServerControlTask(
                          node,
                          ServerType.CONTROLLER,
                          "start" /* command */,
                          0 /* sleepAfterCmdMillis */,
                          paramsCustomizer));
                }
                reinstallNodes.add(node);
              });
    }
    if (reinstallNodes.size() > 0) {
      getRunnableTask().addSubTaskGroup(configureYbcGroup);
      getRunnableTask().addSubTaskGroup(stopYbcActionGroup);
      getRunnableTask().addSubTaskGroup(startYbcActionGroup);
      createWaitForYbcServerTask(reinstallNodes, true /* ignoreErrors */, 10 /* numRetries */)
          .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);
    }
  }

  public SubTaskGroup createDnsManipulationTask(
      DnsManager.DnsCommandType eventType, boolean isForceDelete, Universe universe) {
    return createDnsManipulationTask(eventType, isForceDelete, universe, Collections.emptySet());
  }

  public SubTaskGroup createDnsManipulationTask(
      DnsManager.DnsCommandType eventType,
      boolean isForceDelete,
      Universe universe,
      Set<String> serversToExclude) {
    Cluster primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    return createDnsManipulationTask(eventType, isForceDelete, primaryCluster, serversToExclude);
  }

  /**
   * Creates a task list to manipulate the DNS record available for this universe.
   *
   * @param eventType the type of manipulation to do on the DNS records.
   * @param isForceDelete if this is a delete operation, set this to true to ignore errors
   * @param primaryCluster primary cluster information.
   * @param serversToExclude servers to exclude
   * @return subtask group
   */
  public SubTaskGroup createDnsManipulationTask(
      DnsManager.DnsCommandType eventType,
      boolean isForceDelete,
      Cluster primaryCluster,
      Set<String> serversToExclude) {
    UserIntent userIntent = primaryCluster.userIntent;
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateDnsEntry");
    for (UUID providerUUID : userIntent.getAllProviderUUIDs()) {
      Provider p = Provider.getOrBadRequest(providerUUID);
      if (!p.getCloudCode().isHostedZoneEnabled()) {
        continue;
      }
      // TODO: shared constant with javascript land?
      String hostedZoneId = p.getHostedZoneId();
      if (hostedZoneId == null || hostedZoneId.isEmpty()) {
        continue;
      }
      ManipulateDnsRecordTask.Params params = new ManipulateDnsRecordTask.Params();
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.type = eventType;
      params.providerUUID = providerUUID;
      params.hostedZoneId = hostedZoneId;
      params.domainNamePrefix =
          String.format(
              "%s.%s", userIntent.universeName, Customer.get(p.getCustomerUUID()).getCode());
      params.isForceDelete = isForceDelete;
      params.serversToExclude = serversToExclude;
      // Create the task to update DNS entries.
      ManipulateDnsRecordTask task = createTask(ManipulateDnsRecordTask.class);
      task.initialize(params);
      // Add it to the task list.
      subTaskGroup.addSubTask(task);
    }
    if (subTaskGroup.getSubTaskCount() > 0) {
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
    return subTaskGroup;
  }

  /**
   * Creates a task list to update the placement information by making a call to the master leader
   * and adds it to the task queue.
   *
   * @param blacklistNodes list of nodes which are being removed.
   */
  public SubTaskGroup createPlacementInfoTask(Collection<NodeDetails> blacklistNodes) {
    return createPlacementInfoTask(blacklistNodes, null);
  }

  /**
   * Creates a task list to update the placement information by making a call to the master leader
   * and adds it to the task queue.
   *
   * @param blacklistNodes list of nodes which are being removed.
   * @param targetClusterStates new state of clusters (for the case when placement info is updated
   *     but not persisted in db)
   */
  public SubTaskGroup createPlacementInfoTask(
      Collection<NodeDetails> blacklistNodes, @Nullable List<Cluster> targetClusterStates) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdatePlacementInfo");
    UpdatePlacementInfo.Params params = new UpdatePlacementInfo.Params();
    // Add the universe uuid.
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.targetClusterStates = targetClusterStates;
    // Set the blacklist nodes if any are passed in.
    if (blacklistNodes != null && !blacklistNodes.isEmpty()) {
      Set<String> blacklistNodeNames = new HashSet<>();
      for (NodeDetails node : blacklistNodes) {
        blacklistNodeNames.add(node.nodeName);
      }
      params.blacklistNodes = blacklistNodeNames;
    }
    // Create the task to update placement info.
    UpdatePlacementInfo task = createTask(UpdatePlacementInfo.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    // Add it to the task list.
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates a task to move the data out of blacklisted servers.
   *
   * @return the created task group.
   */
  public SubTaskGroup createWaitForDataMoveTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForDataMove");
    WaitForDataMove.Params params = new WaitForDataMove.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    // Create the task.
    WaitForDataMove waitForMove = createTask(WaitForDataMove.class);
    waitForMove.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(waitForMove);
    // Add the task list to the task queue.
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createWaitForLeaderBlacklistCompletionTask(int waitTimeMs) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForLeaderBlacklistCompletion");
    WaitForLeaderBlacklistCompletion.Params params = new WaitForLeaderBlacklistCompletion.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.waitTimeMs = waitTimeMs;
    // Create the task.
    WaitForLeaderBlacklistCompletion leaderBlacklistCompletion =
        createTask(WaitForLeaderBlacklistCompletion.class);
    leaderBlacklistCompletion.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(leaderBlacklistCompletion);
    // Add the task list to the task queue.
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Creates a task to wait for leaders to be on preferred regions only. */
  public void createWaitForLeadersOnPreferredOnlyTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForLeadersOnPreferredOnly");
    WaitForLeadersOnPreferredOnly.Params params = new WaitForLeadersOnPreferredOnly.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    // Create the task.
    WaitForLeadersOnPreferredOnly waitForLeadersOnPreferredOnly =
        createTask(WaitForLeadersOnPreferredOnly.class);
    waitForLeadersOnPreferredOnly.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(waitForLeadersOnPreferredOnly);
    // Add the task list to the task queue.
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    // Set the subgroup task type.
    subTaskGroup.setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.WaitForDataMigration);
  }

  /**
   * Creates a task to move the data onto any lesser loaded servers.
   *
   * @return the created task group.
   */
  public SubTaskGroup createWaitForLoadBalanceTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForLoadBalance");
    WaitForLoadBalance.Params params = new WaitForLoadBalance.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    // Create the task.
    WaitForLoadBalance waitForLoadBalance = createTask(WaitForLoadBalance.class);
    waitForLoadBalance.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(waitForLoadBalance);
    // Add the task list to the task queue.
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates tasks to gracefully stop processes on node.
   *
   * @param nodes a list of nodes to stop processes.
   * @param processes set of processes to stop.
   * @param removeMasterFromQuorum true if this stop is a for long time.
   * @param deconfigure true if the server needs to be deconfigured (stopped permanently).
   * @param flushTablets true if tablets should be flushed before stopping tserver.
   * @param ignoreStopError true to ignore stop failures (e.g. process already stopped / node agent
   *     unreachable on retry).
   * @param subTaskGroupType subtask group type.
   */
  protected void stopProcessesOnNodes(
      List<NodeDetails> nodes,
      Set<ServerType> processes,
      boolean removeMasterFromQuorum,
      boolean deconfigure,
      boolean flushTablets,
      boolean ignoreStopError,
      SubTaskGroupType subTaskGroupType) {
    stopProcessesOnNodes(
        nodes,
        processes,
        removeMasterFromQuorum,
        deconfigure,
        params -> {
          params.flushTabletsOnStopTserver = flushTablets;
          params.isIgnoreError = ignoreStopError;
        },
        subTaskGroupType);
  }

  /**
   * Creates tasks to gracefully stop processes on node.
   *
   * @param nodes a list of nodes to stop processes.
   * @param processes set of processes to stop.
   * @param removeMasterFromQuorum true if this stop is a for long time.
   * @param deconfigure true if the server needs to be deconfigured (stopped permanently).
   * @param paramsCustomizer Callback to update params for server control task.
   * @param subTaskGroupType subtask group type.
   */
  protected void stopProcessesOnNodes(
      List<NodeDetails> nodes,
      Set<ServerType> processes,
      boolean removeMasterFromQuorum,
      boolean deconfigure,
      Consumer<AnsibleClusterServerCtl.Params> paramsCustomizer,
      SubTaskGroupType subTaskGroupType) {
    if (processes.contains(ServerType.TSERVER)) {
      addLeaderBlackListIfAvailable(nodes, subTaskGroupType);
      if (deconfigure) {
        UUID placementUuid = nodes.get(0).placementUuid;
        // Remove node from load balancer.
        UniverseDefinitionTaskParams universeDetails = getUniverse().getUniverseDetails();
        createManageLoadBalancerTasks(
            createLoadBalancerMap(
                universeDetails,
                ImmutableList.of(universeDetails.getClusterByUuid(placementUuid)),
                ImmutableSet.copyOf(nodes),
                null));
      }
    }
    for (ServerType processType : processes) {
      createServerControlTasks(
              nodes,
              processType,
              "stop",
              params -> {
                params.deconfigure = deconfigure;
                if (paramsCustomizer != null) {
                  paramsCustomizer.accept(params);
                }
              })
          .setSubTaskGroupType(subTaskGroupType);
      if (processType == ServerType.MASTER && removeMasterFromQuorum) {
        createWaitForMasterLeaderTask().setSubTaskGroupType(subTaskGroupType);
        for (NodeDetails node : nodes) {
          createChangeConfigTasks(node, false /* isAdd */, subTaskGroupType);
        }
      }
    }
  }

  /**
   * Creates tasks to gracefully start processes on node
   *
   * @param node node to start processes.
   * @param processTypes set of processes to start.
   * @param subGroupType subtask group type.
   * @param addMasterToQuorum true if started for the first time (or after long stop).
   * @param wasStopped true if process was stopped before.
   * @param waitForServerReady whether to wait for server ready.
   */
  protected void startProcessesOnNode(
      NodeDetails node,
      Set<ServerType> processTypes,
      SubTaskGroupType subGroupType,
      boolean addMasterToQuorum,
      boolean wasStopped,
      boolean waitForServerReady) {
    for (ServerType processType : processTypes) {
      createServerControlTask(node, processType, "start").setSubTaskGroupType(subGroupType);
      createWaitForServersTasks(Collections.singletonList(node), processType)
          .setSubTaskGroupType(subGroupType);
      if (processType == ServerType.MASTER && addMasterToQuorum) {
        // Add stopped master to the quorum.
        createChangeConfigTasks(node, true /* isAdd */, subGroupType);
      }
      if (waitForServerReady) {
        createWaitForServerReady(node, processType).setSubTaskGroupType(subGroupType);
      }
      if (wasStopped && processType == ServerType.TSERVER) {
        removeFromLeaderBlackListIfAvailable(Collections.singletonList(node), subGroupType);
      }
      if (wasStopped && processType == ServerType.MASTER) {
        if (EncryptionAtRestUtil.getNumUniverseKeys(taskParams().getUniverseUUID()) > 0) {
          createSetActiveUniverseKeysTask()
              .setSubTaskGroupType(SubTaskGroupType.StartingMasterProcess);
        }
      }
    }
  }

  /**
   * Disables master on non-master nodes after validating that they are not in the master config.
   *
   * @param nodes List of nodes to disable master on.
   * @param subTaskGroupType Sub task group type for tasks.
   */
  public void createDisableMasterOnNonMasterNodesTasks(
      List<NodeDetails> nodes, SubTaskGroupType subTaskGroupType) {
    createDisableMasterOnNonMasterNodesTasks(nodes, subTaskGroupType, params -> {});
  }

  public void createDisableMasterOnNonMasterNodesTasks(
      List<NodeDetails> nodes,
      SubTaskGroupType subTaskGroupType,
      Consumer<AnsibleClusterServerCtl.Params> paramsCustomizer) {
    Universe universe = getUniverse();
    if (!confGetter.getConfForScope(
        universe, UniverseConfKeys.allowDisableMasterOnNonMasterNodeSubtask)) {
      log.info(
          "Skipping disable master on non-master nodes; "
              + "yb.universe.allow_disable_master_on_non_master_node_subtask is false");
      return;
    }
    // Filter out all nodes that are not masters according to both YBA and YBDB.
    nodes =
        nodes.stream()
            .filter(node -> !node.isMaster)
            .filter(node -> !nodeInMasterConfig(universe, node))
            .collect(Collectors.toList());

    if (nodes.isEmpty()) {
      log.info("No non-master nodes to disable master on");
      return;
    }
    log.info("Disabling master on non-master nodes: {}", nodes);
    createServerControlTasks(nodes, ServerType.MASTER, "stop", paramsCustomizer)
        .setSubTaskGroupType(subTaskGroupType);
  }

  /**
   * Creates a task to add nodes to leader blacklist on server if available and wait for completion.
   *
   * @param nodes Nodes that have to be added to the blacklist.
   * @param subTaskGroupType Sub task group type for tasks.
   * @return true if tasks were created.
   */
  public boolean addLeaderBlackListIfAvailable(
      Collection<NodeDetails> nodes, SubTaskGroupType subTaskGroupType) {
    if (modifyLeaderBlacklistIfAvailable(nodes, true, subTaskGroupType)) {
      createWaitForLeaderBlacklistCompletionTask(
              getOrCreateExecutionContext().leaderBacklistWaitTimeMs)
          .setSubTaskGroupType(subTaskGroupType);
      // Optional, runtime-configurable wait after the leader-blacklist operation completes and
      // before the tserver is stopped. This gives resident tablet leaders extra time to drain
      // when WaitForLeaderBlacklistCompletion returns before leaders have fully moved off the
      // node. Defaults to 0 (disabled).
      Universe universe = getUniverse();
      Duration waitAfterBlacklist =
          confGetter.getConfForScope(
              universe, UniverseConfKeys.ybUpgradeBlacklistLeaderWaitAfterCompletion);
      if (waitAfterBlacklist.compareTo(Duration.ZERO) > 0) {
        createWaitForDurationSubtask(
                universe.getUniverseUUID(),
                waitAfterBlacklist,
                "Waiting after leader blacklist completion before stopping tserver")
            .setSubTaskGroupType(subTaskGroupType);
      }
      return true;
    }
    return false;
  }

  /**
   * Creates a task to remove nodes from leader blacklist on server if available.
   *
   * @param nodes Nodes that have to be removed from blacklist.
   * @param subTaskGroupType Sub task group type for tasks.
   * @return true if tasks were created.
   */
  public boolean removeFromLeaderBlackListIfAvailable(
      Collection<NodeDetails> nodes, SubTaskGroupType subTaskGroupType) {
    return modifyLeaderBlacklistIfAvailable(nodes, false, subTaskGroupType);
  }

  private boolean modifyLeaderBlacklistIfAvailable(
      Collection<NodeDetails> nodes, boolean isAdd, SubTaskGroupType subTaskGroupType) {
    if (isBlacklistLeaders()) {
      Collection<NodeDetails> availableToBlacklist =
          nodes.stream().filter(this::isLeaderBlacklistValidRF).collect(Collectors.toSet());
      if (availableToBlacklist.size() > 0) {
        createModifyBlackListTask(
                isAdd ? availableToBlacklist : null /* addNodes */,
                isAdd ? null : availableToBlacklist /* removeNodes */,
                true)
            .setSubTaskGroupType(subTaskGroupType);
        return true;
      }
    }
    return false;
  }

  protected void clearLeaderBlacklistIfAvailable(SubTaskGroupType subTaskGroupType) {
    removeFromLeaderBlackListIfAvailable(getUniverse().getTServers(), subTaskGroupType);
  }

  protected boolean isBlacklistLeaders() {
    return getOrCreateExecutionContext().isBlacklistLeaders();
  }

  protected boolean isFollowerLagCheckEnabled() {
    return getOrCreateExecutionContext().isFollowerLagCheckEnabled();
  }

  public void addToBlackListTask(
      Collection<NodeDetails> addNodes,
      boolean isLeaderBlacklist,
      SubTaskGroupType subTaskGroupType) {
    if (addNodes.isEmpty()) {
      return;
    }
    createModifyBlackListTask(addNodes, Collections.emptyList(), isLeaderBlacklist)
        .setSubTaskGroupType(subTaskGroupType);
  }

  public void removeFromBlackListTask(
      Collection<NodeDetails> removedNodes,
      boolean isLeaderBlacklist,
      SubTaskGroupType subTaskGroupType) {
    if (removedNodes.isEmpty()) {
      return;
    }
    createModifyBlackListTask(Collections.emptyList(), removedNodes, isLeaderBlacklist)
        .setSubTaskGroupType(subTaskGroupType);
  }

  /**
   * Removes tservers that were just deleted from the server blacklist, after waiting {@code
   * yb.edit.wait_before_blacklist_clear} (when set) so the master stops treating them as live
   * first.
   */
  public void createClearTserverBlacklistTasks(
      Universe universe, Collection<NodeDetails> tservers) {
    Duration sleepBeforeClear =
        confGetter.getConfForScope(
            universe, UniverseConfKeys.ybEditWaitDurationBeforeBlacklistClear);
    if (sleepBeforeClear.compareTo(Duration.ZERO) > 0) {
      createWaitForDurationSubtask(universe, sleepBeforeClear)
          .setSubTaskGroupType(SubTaskGroupType.RemovingUnusedServers);
    }
    createModifyBlackListTask(null /* addNodes */, tservers, false /* isLeaderBlacklist */)
        .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
  }

  /**
   * Creates a task to add/remove nodes from blacklist on server.
   *
   * @param addNodes The nodes that have to be added to the blacklist.
   * @param removeNodes The nodes that have to be removed from the blacklist.
   * @param isLeaderBlacklist true if we are leader blacklisting the node
   */
  public SubTaskGroup createModifyBlackListTask(
      Collection<NodeDetails> addNodes,
      Collection<NodeDetails> removeNodes,
      boolean isLeaderBlacklist) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("ModifyBlackList");
    ModifyBlackList.Params params = new ModifyBlackList.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.addNodes = addNodes;
    params.removeNodes = removeNodes;
    params.isLeaderBlacklist = isLeaderBlacklist;
    // Create the task.
    ModifyBlackList modifyBlackList = createTask(ModifyBlackList.class);
    modifyBlackList.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(modifyBlackList);
    // Add the task list to the task queue.
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates a task list to add/remove nodes from load balancer.
   *
   * @param lbMap The mapping for each cluster (Provider UUID + Region + LB Name) -> List of nodes
   *     per AZ
   */
  public void createManageLoadBalancerTasks(Map<LoadBalancerPlacement, LoadBalancerConfig> lbMap) {
    if (MapUtils.isNotEmpty(lbMap)) {
      SubTaskGroup subTaskGroup = createSubTaskGroup("ManageLoadBalancerGroup");
      for (Map.Entry<LoadBalancerPlacement, LoadBalancerConfig> lb : lbMap.entrySet()) {
        LoadBalancerPlacement lbPlacement = lb.getKey();
        LoadBalancerConfig lbConfig = lb.getValue();
        ManageLoadBalancerGroup.Params params = new ManageLoadBalancerGroup.Params();
        // Add the universe uuid.
        params.setUniverseUUID(taskParams().getUniverseUUID());
        // Add the provider uuid.
        params.providerUUID = lbPlacement.getProviderUUID();
        // Add the region for this load balancer
        params.regionCode = lbPlacement.getRegionCode();
        // Add the load balancer nodes to be added/removed
        params.lbConfig = lbConfig;
        // Create and add a task for this load balancer
        ManageLoadBalancerGroup task = createTask(ManageLoadBalancerGroup.class);
        task.initialize(params);
        subTaskGroup.addSubTask(task);
      }
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
  }

  /**
   * Create Load Balancer map to add/remove nodes from load balancer.
   *
   * @param taskParams the universe task params.
   * @param targetClusters list of clusters with nodes that need to be added/removed. If null/empty,
   *     default to all clusters.
   * @param nodesToIgnore list of nodes to exclude.
   * @param nodesToAdd list of nodes to add that may not be updated in the taskParams by the time
   *     the map is created.
   * @return a map. Key is LoadBalancerPlacement (cloud provider uuid, region code, load balancer
   *     name) and value is LoadBalancerConfig (load balancer name, map of AZs and their list of
   *     nodes)
   */
  public Map<LoadBalancerPlacement, LoadBalancerConfig> createLoadBalancerMap(
      UniverseDefinitionTaskParams taskParams,
      List<Cluster> targetClusters,
      Set<NodeDetails> nodesToIgnore,
      Set<NodeDetails> nodesToAdd) {
    boolean allClusters = CollectionUtils.isEmpty(targetClusters);
    // Get load balancer map for target clusters
    Map<LoadBalancerPlacement, LoadBalancerConfig> targetLbMap =
        generateLoadBalancerMap(taskParams, targetClusters, nodesToIgnore, nodesToAdd);
    // Get load balancer map remaining clusters in universe
    List<Cluster> remainingClusters = taskParams.clusters;
    if (!allClusters) {
      remainingClusters =
          remainingClusters.stream()
              .filter(c -> !targetClusters.contains(c))
              .collect(Collectors.toList());
    }
    Map<LoadBalancerPlacement, LoadBalancerConfig> remainingLbMap =
        generateLoadBalancerMap(taskParams, remainingClusters, nodesToIgnore, nodesToAdd);

    // Filter by target load balancers and
    // merge nodes in other clusters that are part of the same load balancer
    for (Map.Entry<LoadBalancerPlacement, LoadBalancerConfig> lb : targetLbMap.entrySet()) {
      LoadBalancerPlacement lbPlacement = lb.getKey();
      LoadBalancerConfig lbConfig = lb.getValue();
      if (remainingLbMap.containsKey(lbPlacement)) {
        lbConfig.addAll(remainingLbMap.get(lbPlacement).getAzNodes());
      }
    }
    return (allClusters) ? remainingLbMap : targetLbMap;
  }

  /**
   * Generates Load Balancer map for a list of clusters.
   *
   * @param taskParams the universe task params.
   * @param clusters list of clusters.
   * @param nodesToIgnore list of nodes to exclude.
   * @param nodesToAdd list of nodes to add that may not be updated to show in the taskParams by the
   *     time the map is created.
   * @return a map. Key is LoadBalancerPlacement (cloud provider uuid, region code, load balancer
   *     name) and value is LoadBalancerConfig (load balancer name, map of AZs and their list of
   *     nodes)
   */
  public Map<LoadBalancerPlacement, LoadBalancerConfig> generateLoadBalancerMap(
      UniverseDefinitionTaskParams taskParams,
      List<Cluster> clusters,
      Set<NodeDetails> nodesToIgnore,
      Set<NodeDetails> nodesToAdd) {
    // Prov1 + Reg1 + LB1 -> AZ1 (n1, n2, n3,...), AZ2 (n4, n5), AZ3(nX)
    Map<LoadBalancerPlacement, LoadBalancerConfig> loadBalancerMap = new HashMap<>();
    if (CollectionUtils.isEmpty(clusters)) {
      return loadBalancerMap;
    }
    // Get load balancers for each cluster
    for (Cluster cluster : clusters) {
      if (ManagedLoadBalancerUtil.isEnabled(cluster)) {
        // Names from the saved state: params are the client's copy.
        addManagedLoadBalancers(
            taskParams,
            cluster,
            ManagedLoadBalancerUtil.planLoadBalancers(
                cluster, getUniverse().getUniverseDetails().getManagedLoadBalancerState()),
            loadBalancerMap,
            nodesToIgnore,
            nodesToAdd);
        continue;
      }
      Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(cluster);
      if (cluster.userIntent.enableLB) {

        Multimap<UUID, NodeDetails> nodesByProvider = ArrayListMultimap.create();
        taskParams.getNodesInCluster(cluster.uuid).stream()
            .filter(n -> n.isActive() && n.isTserver)
            .forEach(n -> nodesByProvider.put(providerGetter.apply(n).getUuid(), n));

        for (PlacementInfo.PlacementCloud placementCloud :
            cluster.getOverallPlacement().cloudList) {
          Collection<NodeDetails> nodes = nodesByProvider.get(placementCloud.uuid);
          initLoadBalancerConfig(
              cluster.uuid,
              taskParams.existingLBs,
              loadBalancerMap,
              placementCloud,
              nodes,
              nodesToIgnore,
              nodesToAdd);
        }
      }
    }
    return loadBalancerMap;
  }

  /**
   * Adds one entry per load balancer that the cluster calls for, with the cluster's active tservers
   * in the zones it serves. The names are fixed by the plan, so a task can plan node registration
   * before the load balancer exists. A load balancer that an edit drops from the plan gets no
   * entry: the edit deletes it with the target groups, so there is nothing left to deregister from.
   */
  protected void addManagedLoadBalancers(
      UniverseDefinitionTaskParams taskParams,
      Cluster cluster,
      List<ManagedLoadBalancer> lbs,
      Map<LoadBalancerPlacement, LoadBalancerConfig> loadBalancerMap,
      Set<NodeDetails> nodesToIgnore,
      Set<NodeDetails> nodesToAdd) {
    // A load balancer whose last node is being removed keeps its entry, so that the node is
    // deregistered.
    Map<UUID, LoadBalancerConfig> configByZone = new HashMap<>();
    for (ManagedLoadBalancer lb : lbs) {
      Region region = Region.getOrBadRequest(lb.getRegionUuid());
      LoadBalancerConfig config =
          loadBalancerMap.computeIfAbsent(
              new LoadBalancerPlacement(
                  region.getProvider().getUuid(), region.getCode(), lb.getName()),
              p -> new LoadBalancerConfig(lb.getName()));
      lb.getAzUuids().forEach(azUuid -> configByZone.put(azUuid, config));
    }
    Stream<NodeDetails> nodes =
        taskParams.getNodesInCluster(cluster.uuid).stream()
            .filter(n -> n.isActive() && n.isTserver)
            .filter(n -> nodesToIgnore == null || !nodesToIgnore.contains(n));
    if (nodesToAdd != null) {
      nodes =
          Stream.concat(
              nodes, nodesToAdd.stream().filter(n -> cluster.uuid.equals(n.placementUuid)));
    }
    nodes.forEach(
        node -> {
          LoadBalancerConfig config = configByZone.get(node.azUuid);
          if (config != null) {
            config.addNodes(
                AvailabilityZone.getOrBadRequest(node.azUuid), Collections.singleton(node));
          }
        });
  }

  /**
   * Applies the change to the saved managed load balancer state. A missing state is created first,
   * and a state left empty is removed.
   */
  protected void updateManagedLoadBalancerState(Consumer<ManagedLoadBalancerState> updater) {
    saveUniverseDetails(
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.updateManagedLoadBalancerState(updater);
          u.setUniverseDetails(details);
        });
  }

  private void initLoadBalancerConfig(
      UUID clusterUUID,
      Map<ClusterAZ, String> existingLBs,
      Map<LoadBalancerPlacement, LoadBalancerConfig> loadBalancerMap,
      PlacementInfo.PlacementCloud placementCloud,
      Collection<NodeDetails> nodes,
      Set<NodeDetails> nodesToIgnore,
      Set<NodeDetails> nodesToAdd) {
    // Map AZ -> nodes for each cluster
    Map<AvailabilityZone, Set<NodeDetails>> azNodes = new HashMap<>();
    // Ignore nodes
    Set<AvailabilityZone> ignoredAzs = new HashSet<>();
    if (CollectionUtils.isNotEmpty(nodesToIgnore)) {
      nodes = nodes.stream().filter(n -> !nodesToIgnore.contains(n)).collect(Collectors.toSet());
      for (NodeDetails n : nodesToIgnore) {
        AvailabilityZone az = AvailabilityZone.getOrBadRequest(n.azUuid);
        ignoredAzs.add(az);
      }
    }
    // Add new nodes
    if (CollectionUtils.isNotEmpty(nodesToAdd)) {
      nodes.addAll(nodesToAdd);
    }
    for (NodeDetails node : nodes) {
      AvailabilityZone az = AvailabilityZone.getOrBadRequest(node.azUuid);
      azNodes.computeIfAbsent(az, v -> new HashSet<>()).add(node);
    }
    UUID providerUUID = placementCloud.uuid;
    PlacementInfo copy = new PlacementInfo();
    copy.cloudList = Collections.singletonList(placementCloud);
    List<PlacementInfo.PlacementAZ> azList = PlacementInfoUtil.getAZsSortedByNumNodes(copy);
    for (PlacementInfo.PlacementAZ placementAZ : azList) {
      String lbName = placementAZ.lbName;
      AvailabilityZone az = AvailabilityZone.getOrBadRequest(placementAZ.uuid);
      // Skip map creation if all nodes in entire Regions/AZs have been ignored
      if (!Strings.isNullOrEmpty(lbName) && azNodes.containsKey(az)) {
        LoadBalancerPlacement lbPlacement =
            new LoadBalancerPlacement(providerUUID, az.getRegion().getCode(), lbName);
        LoadBalancerConfig lbConfig = new LoadBalancerConfig(lbName);
        loadBalancerMap.computeIfAbsent(lbPlacement, v -> lbConfig).addNodes(az, azNodes.get(az));
      }
    }
    // Ensure removal of ignored nodes with PlacementAZs not in PlacementInfo
    if (MapUtils.isNotEmpty(existingLBs)) {
      for (AvailabilityZone az : ignoredAzs) {
        ClusterAZ clusterAZ = new ClusterAZ(clusterUUID, az);
        if (existingLBs.containsKey(clusterAZ)) {
          String lbName = existingLBs.get(clusterAZ);
          LoadBalancerPlacement lbPlacement =
              new LoadBalancerPlacement(providerUUID, az.getRegion().getCode(), lbName);
          loadBalancerMap.computeIfAbsent(lbPlacement, v -> new LoadBalancerConfig(lbName));
        }
      }
    }
  }

  public SubTaskGroup createUpdateMasterAddrsInMemoryTasks(
      Collection<NodeDetails> nodes, ServerType serverType) {
    return createUpdateMasterAddrsInMemoryTasks(
        nodes, serverType, getOrCreateExecutionContext().getMasterAddrsSupplier());
  }

  public SubTaskGroup createUpdateMasterAddrsInMemoryTasks(
      Collection<NodeDetails> nodes, ServerType serverType, Supplier<String> masterAddresses) {
    return createUpdateMasterAddrsInMemoryTasks(
        nodes, serverType, masterAddresses, false /* ignoreErrors */);
  }

  /**
   * @param ignoreErrors log a failed push instead of failing the task, for servers that may be down
   */
  public SubTaskGroup createUpdateMasterAddrsInMemoryTasks(
      Collection<NodeDetails> nodes,
      ServerType serverType,
      Supplier<String> masterAddresses,
      boolean ignoreErrors) {
    return createSetFlagInMemoryTasks(
        nodes,
        serverType,
        (node, params) -> {
          params.force = true;
          params.updateMasterAddrs = true;
          params.masterAddrsOverride = masterAddresses;
          params.ignoreErrors = ignoreErrors;
        });
  }

  // Subtask to update gflags in memory.
  public SubTaskGroup createSetFlagInMemoryTasks(
      Collection<NodeDetails> nodes,
      ServerType serverType,
      BiConsumer<NodeDetails, SetFlagInMemory.Params> paramCustomizer) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("InMemoryGFlagUpdate");
    for (NodeDetails node : nodes) {
      // Create the task params.
      SetFlagInMemory.Params params = new SetFlagInMemory.Params();
      // Add the node name.
      params.nodeName = node.nodeName;
      // Add the universe uuid.
      params.setUniverseUUID(taskParams().getUniverseUUID());
      // The server type for the flag.
      params.serverType = serverType;
      paramCustomizer.accept(node, params);
      // Create the task.
      SetFlagInMemory setFlag = createTask(SetFlagInMemory.class);
      setFlag.initialize(params);
      // Add it to the task list.
      subTaskGroup.addSubTask(setFlag);
    }
    // Add the task list to the task queue.
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates a task list to wait until every tserver of the universe has registered with the master
   * leader (see WaitForTServerHeartBeats).
   */
  public SubTaskGroup createWaitForTServerHeartBeatsTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForTServerHeartBeats");
    WaitForTServerHeartBeats task = createTask(WaitForTServerHeartBeats.class);
    WaitForTServerHeartBeats.Params params = new WaitForTServerHeartBeats.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createMasterLeaderStepdownTask() {
    return createMasterLeaderStepdownTask(null);
  }

  /**
   * Steps the master leader down. With a node name, it does so only if the master on that node is
   * the leader when the subtask runs.
   */
  public SubTaskGroup createMasterLeaderStepdownTask(@Nullable String nodeName) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("MasterLeaderStepdown");
    MasterLeaderStepdown task = createTask(MasterLeaderStepdown.class);
    MasterLeaderStepdown.Params params = new MasterLeaderStepdown.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.nodeName = nodeName;
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  // Check if the node present in taskParams has a backing instance alive on the IaaS.
  public boolean instanceExists(NodeTaskParams taskParams) {
    ImmutableMap.Builder<String, String> expectedTags = ImmutableMap.builder();
    Universe universe = Universe.getOrBadRequest(taskParams.getUniverseUUID());
    NodeDetails node = universe.getNodeOrBadRequest(taskParams.getNodeName());
    Provider provider = Util.getProviderByAz(node.azUuid);
    if (provider.getCloudCode() != CloudType.onprem) {
      expectedTags.put("universe_uuid", taskParams.getUniverseUUID().toString());
      if (taskParams.nodeUuid == null) {
        taskParams.nodeUuid = node.nodeUuid;
      }
      if (taskParams.nodeUuid != null) {
        expectedTags.put("node_uuid", taskParams.nodeUuid.toString());
      }
    }
    Optional<Boolean> optional = instanceExists(taskParams, expectedTags.build());
    if (!optional.isPresent()) {
      return false;
    }
    if (optional.get()) {
      return true;
    }
    // False means not matching the expected tags.
    throw new RuntimeException(
        String.format("Node %s already exist. Pick different universe name.", taskParams.nodeName));
  }

  /**
   * Fetches the instance details from the IaaS for the node in taskParams. If ensureSingleInstance
   * is true, it will throw exception if multiple instances are found. It returns empty if no
   * instance is found.
   *
   * @param taskParams the task params containing the node information.
   * @param ensureSingleInstance if true, it will throw exception if multiple instances are found
   *     for the node, else it will return all the instances found for the node.
   * @return Optional of list of instance details. It will be empty if and only if no instance is
   *     found for the node.
   */
  public Optional<List<Map<String, JsonNode>>> maybeGetInstancesDetails(
      NodeTaskParams taskParams, boolean ensureSingleInstance) {
    ShellResponse response =
        nodeManager.nodeCommand(NodeManager.NodeCommandType.List, taskParams).processErrors();
    if (Strings.isNullOrEmpty(response.message)) {
      // Instance does not exist.
      return Optional.empty();
    }
    JsonNode jsonNode = Json.parse(response.message);
    if (!jsonNode.isArray()) {
      jsonNode = Json.newArray().add(jsonNode);
    }
    List<Map<String, JsonNode>> details =
        Streams.stream(jsonNode.elements())
            .map(
                n ->
                    Streams.stream(n.fields())
                        .collect(Collectors.toMap(e -> e.getKey(), e -> e.getValue())))
            .collect(Collectors.toList());
    if (ensureSingleInstance && details.size() > 1) {
      String errMsg =
          String.format(
              "Multiple instances found for node %s. Details: %s",
              taskParams.nodeName, Util.filterInstanceDetailsForLogging(details));
      log.error(errMsg);
      throw new RuntimeException(errMsg);
    }
    return details.isEmpty() ? Optional.empty() : Optional.of(details);
  }

  public boolean isInstanceRunning(NodeTaskParams taskParams) {
    Optional<List<Map<String, JsonNode>>> optional =
        maybeGetInstancesDetails(taskParams, true /* ensureSingleInstance */);
    if (!optional.isPresent()) {
      String errMsg = String.format("Node %s is not found", taskParams.nodeName);
      log.error(errMsg);
      throw new RuntimeException(errMsg);
    }
    JsonNode node = optional.get().get(0).getOrDefault("is_running", BooleanNode.TRUE);
    return !node.isNull() && node.asBoolean();
  }

  // It returns 3 states - empty for not found, false for not matching and true for matching.
  public Optional<Boolean> instanceExists(
      NodeTaskParams taskParams, Map<String, String> expectedTags) {
    log.info("Expected tags: {}", expectedTags);
    Optional<List<Map<String, JsonNode>>> optional =
        maybeGetInstancesDetails(taskParams, true /* ensureSingleInstance */);
    if (!optional.isPresent()) {
      // Instance does not exist.
      return Optional.empty();
    }
    if (MapUtils.isEmpty(expectedTags)) {
      return Optional.of(true);
    }
    Map<String, JsonNode> properties = optional.get().get(0);
    int unmatchedCount = 0;
    for (Map.Entry<String, String> entry : expectedTags.entrySet()) {
      JsonNode node = properties.get(entry.getKey());
      if (node == null || node.isNull()) {
        continue;
      }
      String value = node.asText();
      log.info(
          "Node: {}, Key: {}, Value: {}, Expected: {}",
          taskParams.nodeName,
          entry.getKey(),
          value,
          entry.getValue());
      if (!entry.getValue().equals(value)) {
        unmatchedCount++;
      }
    }
    // Old nodes don't have tags. So, unmatched count is 0.
    // New nodes must have unmatched count = 0.
    return Optional.of(unmatchedCount == 0);
  }

  /**
   * Fetches the list of masters from the DB and checks if the master config change operation has
   * already been performed.
   *
   * @param universe Universe to query.
   * @param node Node to check.
   * @param isAddMasterOp True if the IP is to be added, false otherwise.
   * @param ipToUse IP to be checked.
   * @return true if it is already done, else false.
   */
  protected boolean isChangeMasterConfigDone(
      Universe universe, NodeDetails node, boolean isAddMasterOp, String ipToUse) {
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      ListMasterRaftPeersResponse response = client.listMasterRaftPeers();
      List<PeerInfo> peers = response.getPeersList();
      boolean anyMatched = peers.stream().anyMatch(p -> p.hasHost(ipToUse));
      return anyMatched == isAddMasterOp;
    } catch (Exception e) {
      String msg =
          String.format(
              "Error while performing master change config on node %s (%s:%d) - %s",
              node.nodeName, ipToUse, node.masterRpcPort, e.getMessage());
      log.error(msg, e);
      throw new RuntimeException(msg);
    }
  }

  // On master leader failover and tserver was already down, within the
  // "follower_unavailable_considered_failed_sec" time, the tserver will be instantly marked as
  // "dead" and not "live".
  public List<TabletServerInfo> getLiveTabletServers(Universe universe) {
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      ListLiveTabletServersResponse response = client.listLiveTabletServers();

      return response.getTabletServers();
    } catch (Exception e) {
      String msg = String.format("Error while getting live tablet servers");
      throw new RuntimeException(msg, e);
    }
  }

  public Set<NodeDetails> getLiveTserverNodes(Universe universe) {
    return getLiveTabletServers(universe).stream()
        .map(
            sInfo -> {
              String host = sInfo.getPrivateAddress().getHost();
              NodeDetails nodeDetails = universe.getNodeByAnyIP(host);
              if (nodeDetails == null) {
                log.warn(
                    "Unknown node with IP {} in universe {}", host, universe.getUniverseUUID());
              }
              return nodeDetails;
            })
        .filter(Objects::nonNull)
        .collect(Collectors.toSet());
  }

  protected boolean isServerAlive(NodeDetails node, ServerType server, String masterAddrs) {
    return isServerAlive(node, server, masterAddrs, 5000);
  }

  protected boolean isServerAlive(
      NodeDetails node, ServerType server, String masterAddrs, long timeoutMs) {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    try (YBClientApi client = ybService.getUniverseClient(universe, masterAddrs)) {
      HostAndPort hp =
          HostAndPort.fromParts(
              node.cloudInfo.private_ip,
              server == ServerType.MASTER ? node.masterRpcPort : node.tserverRpcPort);
      return client.waitForServer(hp, timeoutMs);
    } catch (Exception e) {
      throw Exceptions.propagate(e);
    }
  }

  public boolean isMasterAliveOnNode(NodeDetails node, String masterAddrs) {
    return isMasterAliveOnNode(node, masterAddrs, 5000);
  }

  public boolean isMasterAliveOnNode(NodeDetails node, String masterAddrs, long timeoutMs) {
    if (!node.isMaster) {
      return false;
    }
    return isServerAlive(node, ServerType.MASTER, masterAddrs, timeoutMs);
  }

  public boolean isTserverAliveOnNode(NodeDetails node, String masterAddrs) {
    return isTserverAliveOnNode(node, masterAddrs, 5000);
  }

  public boolean isTserverAliveOnNode(NodeDetails node, String masterAddrs, long timeoutMs) {
    return isServerAlive(node, ServerType.TSERVER, masterAddrs, timeoutMs);
  }

  public UniverseUpdater nodeStateUpdater(final String nodeName, final NodeStatus nodeStatus) {
    UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          NodeDetails node = universe.getNode(nodeName);
          if (node == null) {
            return;
          }
          NodeStatus currentStatus = NodeStatus.fromNode(node);
          log.info(
              "Changing node {} state from {} to {} in universe {}.",
              nodeName,
              currentStatus,
              nodeStatus,
              universe.getUniverseUUID());
          nodeStatus.fillNodeStates(node);
          if (nodeStatus.getNodeState() == NodeDetails.NodeState.Decommissioned) {
            node.cloudInfo.private_ip = null;
            node.cloudInfo.public_ip = null;
            // The node may come back on another machine, which may run on another cloud.
            node.cloudInfo.physicalCloud = null;
          }

          // Update the node details.
          universeDetails.nodeDetailsSet.add(node);
          universe.setUniverseDetails(universeDetails);
        };
    return updater;
  }

  // Helper API to update the db for the node with the given state.
  public void setNodeState(String nodeName, NodeDetails.NodeState state) {
    UniverseUpdater updater =
        nodeStateUpdater(nodeName, NodeStatus.builder().nodeState(state).build());
    saveUniverseDetails(updater);
  }

  // Return list of nodeNames from the given set of node details.
  public String nodeNames(Collection<NodeDetails> nodes) {
    StringBuilder nodeNames = new StringBuilder();
    for (NodeDetails node : nodes) {
      nodeNames.append(node.nodeName).append(",");
    }
    return nodeNames.substring(0, nodeNames.length() - 1);
  }

  /** Disable the loadbalancer to not move data. Used during rolling upgrades. */
  public SubTaskGroup createLoadBalancerStateChangeTask(boolean enable) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("LoadBalancerStateChange");
    LoadBalancerStateChange.Params params = new LoadBalancerStateChange.Params();
    // Add the universe uuid.
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.enable = enable;
    LoadBalancerStateChange task = createTask(LoadBalancerStateChange.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createUpdateUniverseSoftwareUpgradeStateTask(SoftwareUpgradeState state) {
    return createUpdateUniverseSoftwareUpgradeStateTask(
        state, null /* isSoftwareRollbackAllowed */);
  }

  /** Creates a task to update universe state */
  protected SubTaskGroup createUpdateUniverseSoftwareUpgradeStateTask(
      SoftwareUpgradeState state, Boolean isSoftwareRollbackAllowed) {
    return createUpdateUniverseSoftwareUpgradeStateTask(
        state, isSoftwareRollbackAllowed, false) /* retainPrevYBSoftwareConfig */;
  }

  protected SubTaskGroup createUpdateUniverseSoftwareUpgradeStateTask(
      SoftwareUpgradeState state,
      Boolean isSoftwareRollbackAllowed,
      boolean retainPrevYBSoftwareConfig) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateUniverseState");
    UpdateUniverseSoftwareUpgradeState.Params params =
        new UpdateUniverseSoftwareUpgradeState.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.state = state;
    params.isSoftwareRollbackAllowed = isSoftwareRollbackAllowed;
    params.retainPrevYBSoftwareConfig = retainPrevYBSoftwareConfig;
    UpdateUniverseSoftwareUpgradeState task = createTask(UpdateUniverseSoftwareUpgradeState.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Mark YBC backup state as completed and updates its expiry time. */
  public SubTaskGroup createMarkYBCBackupSucceeded(UUID customerUUID, UUID backupUUID) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("MarkYBCBackupSucceed");
    YBCBackupSucceeded.Params params = new YBCBackupSucceeded.Params();
    params.customerUUID = customerUUID;
    params.backupUUID = backupUUID;
    YBCBackupSucceeded task = createTask(YBCBackupSucceeded.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createResetUniverseVersionTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("ResetUniverseVersion");
    ResetUniverseVersion task = createTask(ResetUniverseVersion.class);
    task.initialize(taskParams());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Whether to increment the universe/cluster config version. Skip incrementing version if the task
   * updating the universe metadata is create/destroy/pause/resume universe. Also, skip incrementing
   * version if task must manually handle version incrementing (such as in the case of XCluster).
   *
   * @return true if we should increment the version, false otherwise
   */
  protected boolean shouldIncrementVersion(UUID universeUuid) {
    Optional<Universe> universe = Universe.maybeGet(universeUuid);
    if (!universe.isPresent()) {
      return false;
    }

    final VersionCheckMode mode =
        confGetter.getConfForScope(universe.get(), UniverseConfKeys.universeVersionCheckMode);

    if (mode == VersionCheckMode.NEVER) {
      return false;
    }

    if (mode == VersionCheckMode.HA_ONLY && !HighAvailabilityConfig.get().isPresent()) {
      return false;
    }

    // For create/destroy/pause/resume operations, do not attempt to bump up
    // the cluster config version on the leader master because the cluster
    // and the leader master may not be available at the time we are attempting to do this.
    if (getUserTaskUUID() == null) {
      return false;
    }

    Optional<TaskInfo> optional = TaskInfo.maybeGet(getUserTaskUUID());
    if (!optional.isPresent()) {
      return false;
    }

    TaskType taskType = optional.get().getTaskType();
    return !(taskType == TaskType.CreateUniverse
        || taskType == TaskType.CreateKubernetesUniverse
        || taskType == TaskType.DestroyUniverse
        || taskType == TaskType.DestroyKubernetesUniverse
        || taskType == TaskType.PauseUniverse
        || taskType == TaskType.ResumeUniverse
        || taskType == TaskType.CreateXClusterConfig
        || taskType == TaskType.EditXClusterConfig
        || taskType == TaskType.SyncXClusterConfig
        || taskType == TaskType.DeleteXClusterConfig);
  }

  private int getClusterConfigVersion(Universe universe) {
    int version;
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      version = client.getMasterClusterConfig().getConfig().getVersion();
    } catch (Exception e) {
      log.error("Error occurred retrieving cluster config version", e);
      throw new RuntimeException("Error incrementing cluster config version", e);
    }
    return version;
  }

  private boolean versionsMatch(UUID universeUUID) {
    Universe universe = Universe.getOrBadRequest(universeUUID);
    Universe.UNIVERSE_KEY_LOCK.acquireLock(universeUUID);
    try {
      final int clusterConfigVersion = getClusterConfigVersion(universe);
      // For backwards compatibility (see V56__Alter_Universe_Version.sql)
      if (universe.getVersion() == -1) {
        universe.setVersion(clusterConfigVersion);
        log.info(
            "Updating version for universe {} from -1 to cluster config version {}",
            universeUUID,
            universe.getVersion());
        universe.save();
      }
      return universe.getVersion() == clusterConfigVersion;
    } finally {
      Universe.UNIVERSE_KEY_LOCK.releaseLock(universeUUID);
    }
  }

  /**
   * checkUniverseVersion
   *
   * @param universeUUID
   *     <p>Check that the universe version in the Platform database matches the one in the cluster
   *     config on the yugabyte db master. A mismatch could indicate one of two issues: 1. Multiple
   *     Platform replicas in a HA config are operating on the universe and (async) replication has
   *     failed to sychronize Platform db state correctly across different Platforms. We want to
   *     flag this case. 2. Manual yb-admin operations on the cluster have bumped up the database
   *     cluster config version. This is not necessarily always a problem, so we choose to ignore
   *     this case for now. When we get to a point where manual yb-admin operations are never
   *     needed, we can consider flagging this case. For now, we will let the universe version on
   *     Platform and the cluster config version on the master diverge.
   * @param mode version check mode
   */
  private void checkUniverseVersion(UUID universeUUID, VersionCheckMode mode) {
    if (mode == VersionCheckMode.NEVER) {
      return;
    }

    if (mode == VersionCheckMode.HA_ONLY && !HighAvailabilityConfig.get().isPresent()) {
      log.debug("Skipping cluster config version check for universe {}", universeUUID);
      return;
    }

    if (!versionsMatch(universeUUID)) {
      throw new RuntimeException("Universe version does not match cluster config version");
    }
  }

  protected void checkUniverseVersion() {
    checkUniverseVersion(
        taskParams().getUniverseUUID(),
        confGetter.getConfForScope(getUniverse(), UniverseConfKeys.universeVersionCheckMode));
  }

  /** Increment the cluster config version */
  private synchronized void incrementClusterConfigVersion(UUID universeUUID) {
    Universe universe = Universe.getOrBadRequest(universeUUID);
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      int version = universe.getVersion();
      ModifyClusterConfigIncrementVersion modifyConfig =
          new ModifyClusterConfigIncrementVersion(client, version);
      int newVersion = modifyConfig.incrementVersion();
      log.info(
          "Updated cluster config version for universe {} from {} to {}",
          universeUUID,
          version,
          newVersion);
    } catch (Exception e) {
      log.error(
          "Error occurred incrementing cluster config version for universe " + universeUUID, e);
      throw new RuntimeException("Error incrementing cluster config version", e);
    }
  }

  protected Universe saveUniverseDetails(UUID universeUUID, UniverseUpdater updater) {
    Function<UUID, Boolean> versionIncrementCallback =
        uuid -> {
          if (shouldIncrementVersion(universeUUID)) {
            incrementClusterConfigVersion(universeUUID);
            return true;
          }
          return false;
        };
    return Universe.saveUniverseDetails(universeUUID, versionIncrementCallback, updater);
  }

  protected Universe saveUniverseDetails(UniverseUpdater updater) {
    return saveUniverseDetails(taskParams().getUniverseUUID(), updater);
  }

  protected void saveNodeStatus(String nodeName, NodeStatus status) {
    saveUniverseDetails(nodeStateUpdater(nodeName, status));
  }

  protected void preTaskActions() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    preTaskActions(universe);
  }

  // Use this if it is already in transaction or the field changes are not yet written to the DB.
  protected void preTaskActions(Universe universe) {
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    if ((details != null) && details.updateInProgress) {
      log.debug("Cancelling any active health-checks for universe {}", universe.getUniverseUUID());
      healthChecker.cancelHealthCheck(universe.getUniverseUUID());
    }
  }

  protected SubTaskGroup createRebootTasks(Collection<NodeDetails> nodes, boolean isHardReboot) {
    Class<? extends NodeTaskBase> taskClass =
        isHardReboot ? HardRebootServer.class : RebootServer.class;
    SubTaskGroup subTaskGroup = createSubTaskGroup(taskClass.getSimpleName());
    for (NodeDetails node : nodes) {
      NodeTaskParams params = isHardReboot ? new NodeTaskParams() : new RebootServer.Params();
      params.nodeName = node.nodeName;
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.azUuid = node.azUuid;
      params.userIntent = getUpdatedUserIntent(node.placementUuid);

      NodeTaskBase task = createTask(taskClass);
      task.initialize(params);

      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public int getSleepTimeForProcess(ServerType processType) {
    Universe universe = getUniverse();
    if (processType == ServerType.MASTER) {
      Integer param = taskParams().sleepAfterMasterRestartMillis;
      if (param == null) {
        return confGetter.getConfForScope(universe, UniverseConfKeys.sleepAfterMasterRestartMs);
      }
      return param;
    } else {
      Integer param = taskParams().sleepAfterTServerRestartMillis;
      if (param == null) {
        return confGetter.getConfForScope(universe, UniverseConfKeys.sleepAfterTServerRestartMs);
      }
      return param;
    }
  }

  protected SubTaskGroup createWaitForDurationSubtask(Universe universe, Duration waitTime) {
    return createWaitForDurationSubtask(universe.getUniverseUUID(), waitTime);
  }

  protected SubTaskGroup createWaitForDurationSubtask(UUID universeUUID, Duration waitTime) {
    return createWaitForDurationSubtask(universeUUID, waitTime, null);
  }

  protected SubTaskGroup createWaitForDurationSubtask(
      UUID universeUUID, Duration waitTime, String infoMessage) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForDuration");
    WaitForDuration.Params params = new WaitForDuration.Params();
    params.setUniverseUUID(universeUUID);
    params.waitTime = waitTime;
    params.infoMessage = infoMessage;
    WaitForDuration task = createTask(WaitForDuration.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * It creates a map of keyspace name to keyspace ID for a specific table type by gathering the
   * list of NamespaceIdentifiers from a YBClient connected to a universe. The namespace name is
   * unique for a table type.
   *
   * @param client The client connected to the universe
   * @param tableType The table type for which you want the map
   * @return A map of keyspace name to keyspace ID
   */
  public static Map<String, String> getKeyspaceNameKeyspaceIdMap(
      YBClientApi client, CommonTypes.TableType tableType) {
    try {
      ListNamespacesResponse listNamespacesResponse = client.getNamespacesList();
      if (listNamespacesResponse.hasError()) {
        throw new RuntimeException(
            String.format(
                "Failed to get list of namespaces: %s", listNamespacesResponse.errorMessage()));
      }
      Map<String, String> keyspaceNameKeyspaceIdMap = new HashMap<>();
      listNamespacesResponse.getNamespacesList().stream()
          .map(NamespaceInfoResp::createFromNamespaceIdentifier)
          .filter(namespaceInfo -> namespaceInfo.tableType.equals(tableType))
          .forEach(
              namespaceInfo ->
                  keyspaceNameKeyspaceIdMap.put(
                      namespaceInfo.name, Util.getIdRepresentation(namespaceInfo.namespaceUUID)));
      return keyspaceNameKeyspaceIdMap;
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
  }

  public static Map<String, String> getFilteredKeyspaceNameKeyspaceIdMap(
      YBClientApi client, Set<String> namespaceIds, CommonTypes.TableType tableType) {
    try {
      ListNamespacesResponse listNamespacesResponse = client.getNamespacesList();
      if (listNamespacesResponse.hasError()) {
        throw new RuntimeException(
            String.format(
                "Failed to get list of namespaces: %s", listNamespacesResponse.errorMessage()));
      }
      Map<String, String> keyspaceNameKeyspaceIdMap = new HashMap<>();
      listNamespacesResponse.getNamespacesList().stream()
          .map(NamespaceInfoResp::createFromNamespaceIdentifier)
          .filter(namespaceInfo -> namespaceInfo.tableType.equals(tableType))
          .filter(
              namespaceInfo ->
                  namespaceIds.contains(Util.getIdRepresentation(namespaceInfo.namespaceUUID)))
          .forEach(
              namespaceInfo ->
                  keyspaceNameKeyspaceIdMap.put(
                      namespaceInfo.name, Util.getIdRepresentation(namespaceInfo.namespaceUUID)));
      return keyspaceNameKeyspaceIdMap;
    } catch (Exception e) {
      throw Throwables.propagate(e);
    }
  }

  // This is used by both DestroyKubernetesUniverse and EditKubernetesUniverse.
  protected KubernetesCommandExecutor createDeleteKubernetesNamespacedServiceTask(
      String universeName,
      Map<String, String> config,
      String nodePrefix,
      String azName,
      @Nullable Set<String> serviceNames) {
    KubernetesCommandExecutor.Params params = new KubernetesCommandExecutor.Params();
    params.namespace =
        KubernetesUtil.getKubernetesNamespace(nodePrefix, azName, config, true, false);
    params.config = config;
    params.universeName = universeName;
    params.deleteServiceNames = serviceNames;
    params.commandType = KubernetesCommandExecutor.CommandType.NAMESPACED_SVC_DELETE;
    params.setUniverseUUID(taskParams().getUniverseUUID());
    KubernetesCommandExecutor task = createTask(KubernetesCommandExecutor.class);
    task.initialize(params);
    return task;
  }

  // XCluster: All the xCluster related code resides in this section.
  // --------------------------------------------------------------------------------
  protected SubTaskGroup createXClusterConfigModifyTablesTask(
      XClusterConfig xClusterConfig,
      Set<String> tables,
      XClusterConfigModifyTables.Params.Action action) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("XClusterConfigModifyTables");
    XClusterConfigModifyTables.Params modifyTablesParams = new XClusterConfigModifyTables.Params();
    modifyTablesParams.setUniverseUUID(xClusterConfig.getTargetUniverseUUID());
    modifyTablesParams.xClusterConfig = xClusterConfig;
    modifyTablesParams.tables = tables;
    modifyTablesParams.action = action;

    XClusterConfigModifyTables task = createTask(XClusterConfigModifyTables.class);
    task.initialize(modifyTablesParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createDeleteReplicationTask(
      XClusterConfig xClusterConfig, boolean ignoreErrors) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteReplication");
    DeleteReplication.Params deleteReplicationParams = new DeleteReplication.Params();
    deleteReplicationParams.setUniverseUUID(xClusterConfig.getTargetUniverseUUID());
    deleteReplicationParams.xClusterConfig = xClusterConfig;
    deleteReplicationParams.ignoreErrors = ignoreErrors;

    DeleteReplication task = createTask(DeleteReplication.class);
    task.initialize(deleteReplicationParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createXClusterNetworkConnectivityCheckTask(XClusterConfig xClusterConfig) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(
            "XClusterNetworkConnectivityCheck", UserTaskDetails.SubTaskGroupType.PreflightChecks);
    Universe targetUniverse = Universe.getOrBadRequest(xClusterConfig.getTargetUniverseUUID());
    for (NodeDetails node : targetUniverse.getUniverseDetails().nodeDetailsSet) {
      XClusterNetworkConnectivityCheck.Params params =
          new XClusterNetworkConnectivityCheck.Params();
      params.setUniverseUUID(xClusterConfig.getTargetUniverseUUID());
      params.nodeName = node.nodeName;
      params.xClusterConfig = xClusterConfig;

      XClusterNetworkConnectivityCheck task = createTask(XClusterNetworkConnectivityCheck.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }

    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createDeleteBootstrapIdsTask(
      XClusterConfig xClusterConfig, Set<String> tableIds, boolean forceDelete) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteBootstrapIds");
    DeleteBootstrapIds.Params deleteBootstrapIdsParams = new DeleteBootstrapIds.Params();
    deleteBootstrapIdsParams.setUniverseUUID(xClusterConfig.getSourceUniverseUUID());
    deleteBootstrapIdsParams.xClusterConfig = xClusterConfig;
    deleteBootstrapIdsParams.tableIds = tableIds;
    deleteBootstrapIdsParams.forceDelete = forceDelete;

    DeleteBootstrapIds task = createTask(DeleteBootstrapIds.class);
    task.initialize(deleteBootstrapIdsParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createDeleteXClusterConfigEntryTask(XClusterConfig xClusterConfig) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteXClusterConfigEntry");
    XClusterConfigTaskParams deleteXClusterConfigEntryParams = new XClusterConfigTaskParams();
    deleteXClusterConfigEntryParams.xClusterConfig = xClusterConfig;

    DeleteXClusterConfigEntry task = createTask(DeleteXClusterConfigEntry.class);
    task.initialize(deleteXClusterConfigEntryParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * @param droppedDatabases The names of the databases that stop being part of the xCluster config
   *     because all of their tables in it are deleted from it
   */
  protected SubTaskGroup createDeleteXClusterTableConfigEntryTask(
      XClusterConfig xClusterConfig, Set<String> tableIds, @Nullable Set<String> droppedDatabases) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteXClusterTableConfigEntry");
    DeleteXClusterTableConfigEntry.Params params = new DeleteXClusterTableConfigEntry.Params();
    params.setUniverseUUID(xClusterConfig.getTargetUniverseUUID());
    params.xClusterConfig = xClusterConfig;
    params.tableIds = tableIds;
    params.droppedDatabases = droppedDatabases;

    DeleteXClusterTableConfigEntry task = createTask(DeleteXClusterTableConfigEntry.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createPromoteSecondaryConfigToMainConfigTask(
      XClusterConfig xClusterConfig) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("PromoteSecondaryConfigToMainConfig");
    XClusterConfigTaskParams params = new XClusterConfigTaskParams();
    params.setUniverseUUID(xClusterConfig.getTargetUniverseUUID());
    params.xClusterConfig = xClusterConfig;
    PromoteSecondaryConfigToMainConfig task = createTask(PromoteSecondaryConfigToMainConfig.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createResetXClusterConfigEntryTask(XClusterConfig xClusterConfig) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("ResetXClusterConfigEntry");
    XClusterConfigTaskParams resetXClusterConfigEntryParams = new XClusterConfigTaskParams();
    resetXClusterConfigEntryParams.setUniverseUUID(xClusterConfig.getTargetUniverseUUID());
    resetXClusterConfigEntryParams.xClusterConfig = xClusterConfig;

    ResetXClusterConfigEntry task = createTask(ResetXClusterConfigEntry.class);
    task.initialize(resetXClusterConfigEntryParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public void createTransferXClusterCertsRemoveTasks(
      XClusterConfig xClusterConfig, String replicationGroupName) {
    Universe sourceUniverse = Universe.getOrBadRequest(xClusterConfig.getSourceUniverseUUID());
    Universe targetUniverse = Universe.getOrBadRequest(xClusterConfig.getTargetUniverseUUID());

    Optional<File> sourceCertificate =
        getOriginCertficateIfNecessary(sourceUniverse, targetUniverse);
    sourceCertificate.ifPresent(
        cert ->
            createTransferXClusterCertsRemoveTasks(
                xClusterConfig,
                replicationGroupName,
                targetUniverse.getUniverseDetails().getSourceRootCertDirPath(),
                targetUniverse,
                false /* ignoreErrors */));
    if (xClusterConfig.getType() == ConfigType.Db) {
      Optional<File> targetCertificate =
          getOriginCertficateIfNecessary(targetUniverse, sourceUniverse);
      targetCertificate.ifPresent(
          cert ->
              createTransferXClusterCertsRemoveTasks(
                  xClusterConfig,
                  replicationGroupName,
                  sourceUniverse.getUniverseDetails().getSourceRootCertDirPath(),
                  sourceUniverse,
                  false /* ignoreErrors */));
    }
  }

  protected SubTaskGroup createTransferXClusterCertsRemoveTasks(
      XClusterConfig xClusterConfig,
      String replicationGroupName,
      File certificate,
      Universe universe,
      boolean ignoreErrors) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("TransferXClusterCerts");

    for (NodeDetails node : universe.getNodes()) {
      TransferXClusterCerts.Params transferParams = new TransferXClusterCerts.Params();
      transferParams.setUniverseUUID(universe.getUniverseUUID());
      transferParams.nodeName = node.nodeName;
      transferParams.azUuid = node.azUuid;
      transferParams.action = TransferXClusterCerts.Params.Action.REMOVE;
      transferParams.replicationGroupName = replicationGroupName;
      transferParams.destinationCertsDir = certificate;
      transferParams.ignoreErrors = ignoreErrors;
      transferParams.userIntent = getUserIntentForNodeOf(universe, node);

      TransferXClusterCerts transferXClusterCertsTask = createTask(TransferXClusterCerts.class);
      transferXClusterCertsTask.initialize(transferParams);
      subTaskGroup.addSubTask(transferXClusterCertsTask);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createChangeXClusterRoleTask(
      XClusterConfig xClusterConfig,
      @Nullable XClusterRole sourceRole,
      @Nullable XClusterRole targetRole,
      boolean ignoreErrors) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("ChangeXClusterRole");
    ChangeXClusterRole.Params ChangeXClusterRoleParams = new ChangeXClusterRole.Params();
    ChangeXClusterRoleParams.xClusterConfig = xClusterConfig;
    ChangeXClusterRoleParams.sourceRole = sourceRole;
    ChangeXClusterRoleParams.targetRole = targetRole;
    ChangeXClusterRoleParams.ignoreErrors = ignoreErrors;

    ChangeXClusterRole task = createTask(ChangeXClusterRole.class);
    task.initialize(ChangeXClusterRoleParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createSetDrStatesTask(
      XClusterConfig xClusterConfig,
      @Nullable DrConfigStates.State drConfigState,
      @Nullable SourceUniverseState sourceUniverseState,
      @Nullable TargetUniverseState targetUniverseState,
      @Nullable String keyspacePending) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("SetDrStates");
    SetDrStates.Params params = new SetDrStates.Params();
    params.xClusterConfig = xClusterConfig;
    params.drConfigState = drConfigState;
    params.sourceUniverseState = sourceUniverseState;
    params.targetUniverseState = targetUniverseState;
    params.keyspacePending = keyspacePending;

    SetDrStates task = createTask(SetDrStates.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createUpdateDrConfigParamsTask(
      UUID drConfigUUID,
      @Nullable XClusterConfigCreateFormData.BootstrapParams bootstrapParams,
      @Nullable DrConfigCreateForm.PitrParams pitrParams,
      @Nullable List<String> webhookUrls) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateDrConfigParams");
    UpdateDrConfigParams.Params params = new UpdateDrConfigParams.Params();
    params.drConfigUUID = drConfigUUID;
    params.setBootstrapParams(bootstrapParams);
    params.setPitrParams(pitrParams);
    params.setWebhookUrls(webhookUrls);
    UpdateDrConfigParams task = createTask(UpdateDrConfigParams.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected void createRemoveTableFromXClusterConfigSubtasks(
      XClusterConfig xClusterConfig, Set<String> tableIds, boolean keepEntry) {
    createRemoveTableFromXClusterConfigSubtasks(
        xClusterConfig, tableIds, keepEntry, null /* droppedDatabases */);
  }

  protected void createRemoveTableFromXClusterConfigSubtasks(
      XClusterConfig xClusterConfig,
      Set<String> tableIds,
      boolean keepEntry,
      Set<String> droppedDatabases) {
    // Remove the tables from the replication group.
    createXClusterConfigModifyTablesTask(
            xClusterConfig, tableIds, XClusterConfigModifyTables.Params.Action.REMOVE)
        .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.ConfigureUniverse);

    if (!CollectionUtils.isEmpty(droppedDatabases)) {
      // Filter pitr configs for dropped database and which were created as part of xcluster/DR.
      Set<PitrConfig> pitrConfigsToBeDropped =
          xClusterConfig.getPitrConfigs().stream()
              .filter(pitr -> droppedDatabases.contains(pitr.getDbName()) && pitr.isCreatedForDr())
              .collect(Collectors.toSet());
      for (PitrConfig pitrConfig : pitrConfigsToBeDropped) {
        createDeletePitrConfigTask(
            pitrConfig.getUuid(),
            pitrConfig.getUniverse().getUniverseUUID(),
            false /* ignoreErrors */);
      }
    }

    // Delete bootstrap IDs created by bootstrap universe subtask.
    createDeleteBootstrapIdsTask(xClusterConfig, tableIds, false /* forceDelete */)
        .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.ConfigureUniverse);

    if (!keepEntry) {
      // Delete the xCluster table configs from DB.
      createDeleteXClusterTableConfigEntryTask(xClusterConfig, tableIds, droppedDatabases);
    } else {
      // Reset the backup/restore objects for the config to ensure bootstrapping happens
      // properly. These fields are set in the parent task and thus cannot be reset in the subtasks.
      xClusterConfig.getTables().stream()
          .filter(tableConfig -> tableIds.contains(tableConfig.getTableId()))
          .forEach(
              tableConfig -> {
                tableConfig.setBackup(null);
                tableConfig.setRestore(null);
                tableConfig.update();
              });
    }
  }

  /**
   * It creates a subtask to set the status of an xCluster config and save it in the Platform DB.
   *
   * @param desiredStatus The xCluster config will have this status
   * @return The created subtask group; it can be used to assign a subtask group type to this
   *     subtask
   */
  protected SubTaskGroup createXClusterConfigSetStatusTask(
      XClusterConfig xClusterConfig, XClusterConfigStatusType desiredStatus) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("XClusterConfigSetStatus");
    XClusterConfigSetStatus.Params setStatusParams = new XClusterConfigSetStatus.Params();
    setStatusParams.setUniverseUUID(xClusterConfig.getTargetUniverseUUID());
    setStatusParams.xClusterConfig = xClusterConfig;
    setStatusParams.desiredStatus = desiredStatus;
    XClusterConfigSetStatus task = createTask(XClusterConfigSetStatus.class);
    task.initialize(setStatusParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected void createDeleteXClusterConfigSubtasks(
      XClusterConfig xClusterConfig,
      boolean keepEntry,
      boolean forceDelete,
      boolean deleteSourcePitrConfigs,
      boolean deleteTargetPitrConfigs,
      boolean isSwitchover) {

    // If target universe is destroyed, ignore creating this subtask.
    if (xClusterConfig.getTargetUniverseUUID() != null
        && xClusterConfig.getType() == ConfigType.Txn) {
      // Set back the target universe role to Active.
      createChangeXClusterRoleTask(
              xClusterConfig,
              null /* sourceRole */,
              XClusterRole.ACTIVE /* targetRole */,
              forceDelete)
          .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.DeleteXClusterReplication);
    }
    // Do not run the following for automatic mode switchover because DeleteReplicationOnSource
    // task will delete the replication group on the target and also updates some required metadata
    // while the DeleteUniverseReplication RPC doesn't.
    if (!(xClusterConfig.isAutomaticDdlMode() && isSwitchover)) {
      // Delete the replication group on the target universe.
      createDeleteReplicationTask(xClusterConfig, forceDelete)
          .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.DeleteXClusterReplication);
    }
    if (xClusterConfig.getType() == ConfigType.Db) {
      // If it's in the middle of a repair, there's no replication on source.
      if (!(xClusterConfig.isUsedForDr() && xClusterConfig.getDrConfig().isHalted())) {
        // TODO: add forceDelete.
        createDeleteReplicationOnSourceTask(xClusterConfig, forceDelete)
            .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.DeleteXClusterReplication);
      }
    } else {
      // Delete bootstrap IDs created by bootstrap universe subtask.
      createDeleteBootstrapIdsTask(xClusterConfig, xClusterConfig.getTableIds(), forceDelete)
          .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.DeleteXClusterReplication);
    }

    if ((xClusterConfig.getType() == ConfigType.Txn || xClusterConfig.getType() == ConfigType.Db)
        && xClusterConfig.getTargetUniverseUUID() != null) {
      List<PitrConfig> pitrConfigsToDelete =
          xClusterConfig.getPitrConfigs().stream()
              .filter(pitrConfig -> pitrConfig.isCreatedForDr())
              .filter(
                  pitrConfig ->
                      (deleteSourcePitrConfigs
                              && pitrConfig
                                  .getUniverse()
                                  .getUniverseUUID()
                                  .equals(xClusterConfig.getSourceUniverseUUID())
                              && pitrConfig.getXClusterConfigs().size() <= 1)
                          || (deleteTargetPitrConfigs
                              && pitrConfig
                                  .getUniverse()
                                  .getUniverseUUID()
                                  .equals(xClusterConfig.getTargetUniverseUUID())))
              .collect(Collectors.toList());
      for (PitrConfig pitrConfig : pitrConfigsToDelete) {
        createDeletePitrConfigTask(
            pitrConfig.getUuid(),
            pitrConfig.getUniverse().getUniverseUUID(),
            forceDelete /* ignoreErrors */);
      }
    }

    // If target universe is destroyed, ignore creating this subtask.
    if (xClusterConfig.getTargetUniverseUUID() != null
        && (config.getBoolean(TransferXClusterCerts.K8S_TLS_SUPPORT_CONFIG_KEY)
            || !Universe.getOrBadRequest(xClusterConfig.getTargetUniverseUUID())
                .getUniverseDetails()
                .getPrimaryCluster()
                .userIntent
                .getAllCloudTypes()
                .contains(CloudType.kubernetes))) {
      Universe targetUniverse = Universe.getOrBadRequest(xClusterConfig.getTargetUniverseUUID());
      File sourceRootCertDirPath = targetUniverse.getUniverseDetails().getSourceRootCertDirPath();
      // Delete the source universe root cert from the target universe if it is transferred.
      if (sourceRootCertDirPath != null) {
        createTransferXClusterCertsRemoveTasks(
                xClusterConfig,
                xClusterConfig.getReplicationGroupName(),
                sourceRootCertDirPath,
                targetUniverse,
                forceDelete
                    || xClusterConfig.getStatus()
                        == XClusterConfig.XClusterConfigStatusType.DeletedUniverse)
            .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.DeleteXClusterReplication);
      }
    }

    // If source universe is destroyed, ignore creating this subtask.
    if (xClusterConfig.getType() == ConfigType.Db
        && xClusterConfig.getSourceUniverseUUID() != null
        && (config.getBoolean(TransferXClusterCerts.K8S_TLS_SUPPORT_CONFIG_KEY)
            || !Universe.getOrBadRequest(xClusterConfig.getSourceUniverseUUID())
                .getUniverseDetails()
                .getPrimaryCluster()
                .userIntent
                .getAllCloudTypes()
                .contains(CloudType.kubernetes))) {
      Universe sourceUniverse = Universe.getOrBadRequest(xClusterConfig.getSourceUniverseUUID());
      File targetRootCertDirPath = sourceUniverse.getUniverseDetails().getSourceRootCertDirPath();
      // For the failover task, ignore running this subtask to improve its performance.
      TaskType taskType = getTaskExecutor().getTaskType(getClass());
      // Delete the target universe root cert from the source universe if it is transferred.
      if (targetRootCertDirPath != null && taskType != TaskType.FailoverDrConfig) {
        createTransferXClusterCertsRemoveTasks(
                xClusterConfig,
                xClusterConfig.getReplicationGroupName(),
                targetRootCertDirPath,
                sourceUniverse,
                forceDelete
                    || xClusterConfig.getStatus()
                        == XClusterConfig.XClusterConfigStatusType.DeletedUniverse)
            .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.DeleteXClusterReplication);
      }
    }

    if (keepEntry) {
      createResetXClusterConfigEntryTask(xClusterConfig)
          .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.DeleteXClusterReplication);
      // Reset the backup/restore objects for the config to ensure bootstrapping happens
      // properly. These fields are set in the parent task and thus cannot be reset in the subtasks.
      xClusterConfig
          .getTables()
          .forEach(
              tableConfig -> {
                tableConfig.setBackup(null);
                tableConfig.setRestore(null);
                tableConfig.update();
              });
      xClusterConfig
          .getNamespaces()
          .forEach(
              namespaceConfig -> {
                namespaceConfig.setBackup(null);
                namespaceConfig.setRestore(null);
                namespaceConfig.update();
              });
    } else {
      // Delete the xCluster config from DB.
      createDeleteXClusterConfigEntryTask(xClusterConfig)
          .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.DeleteXClusterReplication);
    }
  }

  protected void createDeleteXClusterConfigSubtasks(
      XClusterConfig xClusterConfig,
      boolean keepEntry,
      boolean forceDelete,
      boolean deleteSourcePitrConfigs,
      boolean deleteTargetPitrConfigs) {
    createDeleteXClusterConfigSubtasks(
        xClusterConfig,
        keepEntry,
        forceDelete,
        deleteSourcePitrConfigs,
        deleteTargetPitrConfigs,
        false /* isSwitchover */);
  }

  protected SubTaskGroup createDeleteDrConfigEntryTask(DrConfig drConfig) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteDrConfigEntry");
    DrConfigTaskParams params = new DrConfigTaskParams();
    params.setUniverseUUID(drConfig.getActiveXClusterConfig().getTargetUniverseUUID());
    params.setDrConfig(drConfig);

    DeleteDrConfigEntry task = createTask(DeleteDrConfigEntry.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * It updates the source master addresses on the target universe cluster config for all xCluster
   * configs on the source universe.
   */
  public void createXClusterConfigUpdateMasterAddressesTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("XClusterConfigUpdateMasterAddresses");
    List<XClusterConfig> xClusterConfigs =
        XClusterConfig.getBySourceUniverseUUID(taskParams().getUniverseUUID()).stream()
            .filter(xClusterConfig -> !XClusterConfigTaskBase.isInMustDeleteStatus(xClusterConfig))
            .collect(Collectors.toList());
    Set<UUID> updatedTargetUniverses = new HashSet<>();
    for (XClusterConfig config : xClusterConfigs) {
      UUID targetUniverseUUID = config.getTargetUniverseUUID();
      // Each target universe needs to be updated only once, even though there could be several
      // xCluster configs between each source and target universe pair.
      if (updatedTargetUniverses.contains(targetUniverseUUID)) {
        continue;
      }
      updatedTargetUniverses.add(targetUniverseUUID);

      XClusterConfigUpdateMasterAddresses.Params params =
          new XClusterConfigUpdateMasterAddresses.Params();
      // Set the target universe UUID to be told the new master addresses.
      params.setUniverseUUID(targetUniverseUUID);
      // Set the source universe UUID to get the new master addresses.
      params.sourceUniverseUuid = taskParams().getUniverseUUID();

      XClusterConfigUpdateMasterAddresses task =
          createTask(XClusterConfigUpdateMasterAddresses.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      // Add it to the task list.
      subTaskGroup.addSubTask(task);
    }
    if (subTaskGroup.getSubTaskCount() > 0) {
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
  }

  /**
   * It checks if it is necessary to copy the origin universe root certificate to the destination
   * universe for the xCluster replication config to work. If it is necessary, an optional
   * containing the path to the origin universe's root certificate on the Platform host will be
   * returned. Otherwise, it will be empty.
   *
   * @param originUniverse The origin universe in which we want to copy the certs from in the
   *     xCluster replication config
   * @param destUniverse The destination universe in which we want to copy the certs to in the
   *     xCluster replication config
   * @return An optional File that is present if transferring the origin root certificate is
   *     necessary
   * @throws IllegalArgumentException If setting up a replication config between a universe with
   *     node-to-node TLS and one without; It is not supported by coreDB
   */
  public static Optional<File> getOriginCertficateIfNecessary(
      Universe originUniverse, Universe destUniverse) {
    String originCertificatePath = originUniverse.getCertificateNodetoNode();
    String destCertificatePath = destUniverse.getCertificateNodetoNode();

    if (originCertificatePath == null && destCertificatePath == null) {
      return Optional.empty();
    }
    if (originCertificatePath != null && destCertificatePath != null) {
      UniverseDefinitionTaskParams destUniverseDetails = destUniverse.getUniverseDetails();
      UniverseDefinitionTaskParams.UserIntent userIntent =
          destUniverseDetails.getPrimaryCluster().userIntent;
      // If the "certs_for_cdc_dir" gflag is set, it must be set on masters and tservers with the
      // same value.
      String gflagValueOnMasters =
          userIntent.masterGFlags.get(XClusterConfigTaskBase.XCLUSTER_ROOT_CERTS_DIR_GFLAG);
      String gflagValueOnTServers =
          userIntent.tserverGFlags.get(XClusterConfigTaskBase.XCLUSTER_ROOT_CERTS_DIR_GFLAG);
      if ((gflagValueOnMasters != null || gflagValueOnTServers != null)
          && !java.util.Objects.equals(gflagValueOnMasters, gflagValueOnTServers)) {
        throw new IllegalStateException(
            String.format(
                "The %s gflag must "
                    + "be set on masters and tservers with the same value or not set at all: "
                    + "gflagValueOnMasters: %s, gflagValueOnTServers: %s",
                XClusterConfigTaskBase.XCLUSTER_ROOT_CERTS_DIR_GFLAG,
                gflagValueOnMasters,
                gflagValueOnTServers));
      }
      // If the "certs_for_cdc_dir" gflag is set on the target universe, the certificate must
      // be transferred even though the universes are using the same certs.
      if (!originCertificatePath.equals(destCertificatePath)
          || gflagValueOnMasters != null
          || destUniverseDetails.xClusterInfo.isSourceRootCertDirPathGflagConfigured()) {
        File originCertificate = new File(originCertificatePath);
        if (!originCertificate.exists()) {
          throw new IllegalStateException(
              String.format("originCertificate file \"%s\" does not exist", originCertificate));
        }
        return Optional.of(originCertificate);
      }
      // The "certs_for_cdc_dir" gflag is not set and certs are equal, so the target universe does
      // not need the source cert.
      return Optional.empty();
    }
    throw new IllegalArgumentException(
        "A replication config cannot be set between a universe with node-to-node encryption "
            + "enabled and a universe with node-to-node encryption disabled.");
  }

  /**
   * Copies the certificate from YBA to the associated nodes in the universe based on xclusterConfig
   * replicationGroupName.
   *
   * @param nodes specific nodes we will copy the certificate to in the universe
   * @param replicationGroupName name of the replication group for xcluster (certificate will be
   *     copied under this directory)
   * @param certificate the certificate file to copy
   * @param universe destination universe to copy certificate to.
   * @return
   */
  protected SubTaskGroup createTransferXClusterCertsCopyTasks(
      Collection<NodeDetails> nodes,
      String replicationGroupName,
      File certificate,
      Universe universe) {
    return createTransferXClusterCertsCopyTasks(
        nodes, replicationGroupName, certificate, null /* rootCertUniverseUuid */, universe);
  }

  /**
   * Like {@link #createTransferXClusterCertsCopyTasks(Collection, String, File, Universe)}, but
   * copies {@code rootCertUniverse}'s node-to-node root CA as it is when the subtasks run.
   */
  protected SubTaskGroup createTransferXClusterCertsCopyTasks(
      Collection<NodeDetails> nodes,
      String replicationGroupName,
      Universe rootCertUniverse,
      Universe universe) {
    return createTransferXClusterCertsCopyTasks(
        nodes,
        replicationGroupName,
        null /* certificate */,
        rootCertUniverse.getUniverseUUID(),
        universe);
  }

  private SubTaskGroup createTransferXClusterCertsCopyTasks(
      Collection<NodeDetails> nodes,
      String replicationGroupName,
      File certificate,
      UUID rootCertUniverseUuid,
      Universe universe) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("TransferXClusterCerts");
    log.debug(
        "Creating subtasks to transfer {} to {} on nodes {} in universe {}",
        certificate != null
            ? certificate
            : "the root certificate of universe " + rootCertUniverseUuid,
        universe.getUniverseDetails().getSourceRootCertDirPath(),
        nodes.stream().map(node -> node.nodeName).collect(Collectors.toSet()),
        universe.getUniverseUUID());
    for (NodeDetails node : nodes) {
      TransferXClusterCerts.Params transferParams = new TransferXClusterCerts.Params();
      transferParams.setUniverseUUID(universe.getUniverseUUID());
      transferParams.nodeName = node.nodeName;
      transferParams.azUuid = node.azUuid;
      transferParams.rootCertPath = certificate;
      transferParams.rootCertUniverseUuid = rootCertUniverseUuid;
      transferParams.action = TransferXClusterCerts.Params.Action.COPY;
      transferParams.replicationGroupName = replicationGroupName;
      transferParams.destinationCertsDir = universe.getUniverseDetails().getSourceRootCertDirPath();
      transferParams.ignoreErrors = false;
      // sshPortOverride, in case the passed imageBundle has a different port
      // configured for the region.
      transferParams.sshPortOverride = node.sshPortOverride;
      transferParams.userIntent = getUserIntentForNodeOf(universe, node);

      TransferXClusterCerts transferXClusterCertsTask = createTask(TransferXClusterCerts.class);
      transferXClusterCertsTask.initialize(transferParams);
      subTaskGroup.addSubTask(transferXClusterCertsTask);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected void createTransferXClusterCertsCopyTasks(
      Collection<NodeDetails> nodes, Universe universe, SubTaskGroupType subTaskGroupType) {
    List<XClusterConfig> xClusterConfigsAsTarget =
        XClusterConfig.getByTargetUniverseUUID(universe.getUniverseUUID()).stream()
            .filter(xClusterConfig -> !XClusterConfigTaskBase.isInMustDeleteStatus(xClusterConfig))
            .collect(Collectors.toList());

    // We only copy target universe's certs to source universe nodes for db scoped xcluster
    // replication.
    List<XClusterConfig> xClusterConfigAsSource =
        XClusterConfig.getBySourceUniverseUUID(universe.getUniverseUUID()).stream()
            .filter(xClusterConfig -> !XClusterConfigTaskBase.isInMustDeleteStatus(xClusterConfig))
            .filter(xClusterConfig -> xClusterConfig.getType() == ConfigType.Db)
            .collect(Collectors.toList());

    xClusterConfigsAsTarget.forEach(
        xClusterConfig -> {
          Optional<File> sourceCertificate =
              getOriginCertficateIfNecessary(
                  Universe.getOrBadRequest(xClusterConfig.getSourceUniverseUUID()), universe);
          sourceCertificate.ifPresent(
              cert ->
                  createTransferXClusterCertsCopyTasks(
                          nodes, xClusterConfig.getReplicationGroupName(), cert, universe)
                      .setSubTaskGroupType(subTaskGroupType));
        });

    xClusterConfigAsSource.forEach(
        xClusterConfig -> {
          Optional<File> targetCertificate =
              getOriginCertficateIfNecessary(
                  Universe.getOrBadRequest(xClusterConfig.getTargetUniverseUUID()), universe);
          targetCertificate.ifPresent(
              cert ->
                  createTransferXClusterCertsCopyTasks(
                          nodes, xClusterConfig.getReplicationGroupName(), cert, universe)
                      .setSubTaskGroupType(subTaskGroupType));
        });
  }

  /**
   * Returns the xCluster configs whose other universe keeps a copy of this universe's root CA to
   * verify its servers, keyed by that universe: the targets of the configs this universe is the
   * source of, and the sources of the db-scoped configs it is the target of. Empty without
   * node-to-node TLS, as xCluster then verifies no certificates.
   */
  protected static Map<UUID, List<XClusterConfig>> getXClusterPeersHoldingRootCert(
      Universe universe) {
    Map<UUID, List<XClusterConfig>> peerToConfigs = new LinkedHashMap<>();
    if (!universe.getUniverseDetails().getPrimaryCluster().userIntent.enableNodeToNodeEncrypt) {
      return peerToConfigs;
    }
    UUID universeUuid = universe.getUniverseUUID();
    Stream.concat(
            XClusterConfig.getBySourceUniverseUUID(universeUuid).stream(),
            XClusterConfig.getByTargetUniverseUUID(universeUuid).stream()
                .filter(xClusterConfig -> xClusterConfig.getType() == ConfigType.Db))
        .filter(xClusterConfig -> !XClusterConfigTaskBase.isInMustDeleteStatus(xClusterConfig))
        .forEach(
            xClusterConfig -> {
              UUID peerUuid =
                  universeUuid.equals(xClusterConfig.getSourceUniverseUUID())
                      ? xClusterConfig.getTargetUniverseUUID()
                      : xClusterConfig.getSourceUniverseUUID();
              if (peerUuid != null) {
                peerToConfigs.computeIfAbsent(peerUuid, k -> new ArrayList<>()).add(xClusterConfig);
              }
            });
    return peerToConfigs;
  }

  /**
   * Fails if a universe from {@link #getXClusterPeersHoldingRootCert} cannot take this universe's
   * new root CA: the rotation locks it and copies the CA to all its nodes. Call it before this
   * universe is frozen, so that a peer that is busy or down fails the rotation before any change,
   * not midway, where this universe then accepts only a retry.
   */
  protected void checkXClusterPeersCanTakeRootCert(Universe universe) {
    TaskType taskType = getTaskExecutor().getTaskType(getClass());
    for (UUID peerUuid : getXClusterPeersHoldingRootCert(universe).keySet()) {
      Optional<Universe> maybePeer = Universe.maybeGet(peerUuid);
      if (!maybePeer.isPresent()) {
        continue;
      }
      Universe peer = maybePeer.get();
      UniverseDefinitionTaskParams peerDetails = peer.getUniverseDetails();
      String gflag = XClusterConfigTaskBase.XCLUSTER_ROOT_CERTS_DIR_GFLAG;
      if (peerDetails.getSourceRootCertDirPath() == null) {
        UserIntent peerIntent = peerDetails.getPrimaryCluster().userIntent;
        String certsDir;
        try {
          certsDir = XClusterConfigTaskBase.getProducerCertsDir(peerIntent);
        } catch (IllegalArgumentException e) {
          // Its providers have different home directories.
          certsDir = "a directory that exists on all its nodes";
        }
        throw xClusterPeerCannotTakeRootCert(
            peer,
            String.format(
                "has no %s gflag to take the new root CA, so rotating it would stop that"
                    + " replication. Set %s to %s on universe %s first.",
                gflag, gflag, certsDir, peer.getName()));
      }
      if (peerDetails.universePaused) {
        throw xClusterPeerCannotTakeRootCert(
            peer, "is paused. The rotation copies the new root CA to it, so resume it first.");
      }
      if (peerDetails.updateInProgress) {
        throw xClusterPeerCannotTakeRootCert(
            peer,
            "is being updated by another task. The rotation copies the new root CA to it, so wait"
                + " for that task to finish first.");
      }
      // The same check as locking the peer, which this task does without freezing it.
      try {
        validateAllowedTasksOnFailure(peer, taskType);
      } catch (RuntimeException e) {
        throw xClusterPeerCannotTakeRootCert(
            peer, "cannot be locked to take the new root CA. " + e.getMessage());
      }
      List<String> nonLiveNodes =
          peer.getNodes().stream()
              .filter(node -> node.state != NodeState.Live)
              .map(node -> node.nodeName + " (" + node.state + ")")
              .collect(Collectors.toList());
      if (!nonLiveNodes.isEmpty()) {
        throw xClusterPeerCannotTakeRootCert(
            peer,
            String.format(
                "has nodes that are not Live: %s. The rotation copies the new root CA to all its"
                    + " nodes, so bring them back first.",
                String.join(", ", nonLiveNodes)));
      }
    }
  }

  private static PlatformServiceException xClusterPeerCannotTakeRootCert(
      Universe peer, String reason) {
    return new PlatformServiceException(
        BAD_REQUEST,
        String.format(
            "Universe %s replicates with this universe over xCluster and %s",
            peer.getName(), reason));
  }

  /**
   * Locks the universes from {@link #getXClusterPeersHoldingRootCert} until the task ends, and
   * returns those that still exist.
   */
  protected Map<UUID, List<XClusterConfig>> lockXClusterPeersHoldingRootCert(Universe universe) {
    Map<UUID, List<XClusterConfig>> peerToConfigs = getXClusterPeersHoldingRootCert(universe);
    // Added before locking, so a failed lock still unlocks the peers locked before it.
    Set<UUID> lockedUniverseUuids = new HashSet<>(peerToConfigs.keySet());
    if (lockedXClusterUniversesUuidSet != null) {
      lockedUniverseUuids.addAll(lockedXClusterUniversesUuidSet);
    }
    lockedXClusterUniversesUuidSet = lockedUniverseUuids;
    // Freezing would record this task as the peer's last task. That blocks the retry of the
    // peer's own failed task, and the retry of this one once another task freezes the peer.
    UniverseUpdaterConfig updaterConfig =
        UniverseUpdaterConfig.builder().freezeUniverse(false).ignoreAbsence(true).build();
    peerToConfigs
        .keySet()
        .removeIf(
            peerUuid ->
                lockUniverseForUpdate(peerUuid, getLockingUniverseUpdater(updaterConfig)) == null);
    return peerToConfigs;
  }

  /**
   * Copies this universe's node-to-node root CA, as it is when the subtasks run, to the universes
   * from {@link #lockXClusterPeersHoldingRootCert} and hot-reloads it there. A universe that cannot
   * hot-reload still gets the file and loads it when its servers restart.
   */
  protected void createTransferRootCertToXClusterPeersTasks(
      Universe universe,
      Map<UUID, List<XClusterConfig>> peerToConfigs,
      SubTaskGroupType subTaskGroupType) {
    peerToConfigs.forEach(
        (peerUuid, xClusterConfigs) -> {
          Universe peer = Universe.getOrBadRequest(peerUuid);
          xClusterConfigs.forEach(
              xClusterConfig ->
                  createTransferXClusterCertsCopyTasks(
                          peer.getNodes(), xClusterConfig.getReplicationGroupName(), universe, peer)
                      .setSubTaskGroupType(subTaskGroupType));
          if (!isCertReloadable(peer)) {
            log.warn(
                "Universe {} cannot hot-reload certificates. Its xCluster replication with"
                    + " universe {} stops once the latter's servers present certificates of the"
                    + " new root CA, until the servers of {} restart. Configs: {}",
                peer.getName(),
                universe.getName(),
                peer.getName(),
                xClusterConfigs);
            return;
          }
          List<NodeDetails> masters = peer.getMasters();
          CertReloadTaskCreator certReloadTaskCreator =
              new CertReloadTaskCreator(
                  peerUuid, getUserTaskUUID(), getRunnableTask(), getTaskExecutor(), masters);
          certReloadTaskCreator.run(masters, Collections.singleton(ServerType.MASTER));
          certReloadTaskCreator.run(
              peer.getTServersInPrimaryCluster(), Collections.singleton(ServerType.TSERVER));
        });
  }

  protected boolean isCertReloadable(Universe universe) {
    boolean featureFlagEnabled = confGetter.getGlobalConf(GlobalConfKeys.enableCertReload);
    boolean universeConfigured =
        Boolean.parseBoolean(
            universe
                .getConfig()
                .getOrDefault(Universe.KEY_CERT_HOT_RELOADABLE, Boolean.FALSE.toString()));
    log.debug(
        "cert reloadable => feature flag [{}], universe configured [{}]",
        featureFlagEnabled,
        universeConfigured);
    if (!featureFlagEnabled || !universeConfigured) {
      log.info(
          "hot cert reload cannot be performed. Feature flag [{}], universe configured [{}]",
          featureFlagEnabled,
          universeConfigured);
      return false;
    }
    UserIntent userIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    if (!CertsRotateParams.isHotCertReloadSupportedForUniverse(
        userIntent.ybSoftwareVersion,
        userIntent.enableClientToNodeEncrypt,
        userIntent.enableNodeToNodeEncrypt)) {
      log.info(
          "hot cert reload cannot be performed for client-to-node-only universe with DB < {}",
          CertsRotateParams.HOT_CERT_RELOAD_C2N_ONLY_MIN_VERSION);
      return false;
    }
    return Util.compareYbVersions(
            userIntent.ybSoftwareVersion, "2.14.0.0-b1", true /* suppressFormatError */)
        >= 0;
  }

  protected SubTaskGroup createXClusterInfoPersistTask(
      UniverseDefinitionTaskParams.XClusterInfo xClusterInfo) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("XClusterInfoPersist");
    XClusterInfoPersist.Params xClusterInfoPersistParams = new XClusterInfoPersist.Params();
    xClusterInfoPersistParams.setUniverseUUID(taskParams().getUniverseUUID());
    xClusterInfoPersistParams.xClusterInfo = xClusterInfo;

    XClusterInfoPersist task = createTask(XClusterInfoPersist.class);
    task.initialize(xClusterInfoPersistParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createXClusterInfoPersistTask() {
    return createXClusterInfoPersistTask(getUniverse().getUniverseDetails().xClusterInfo);
  }

  protected void unlockXClusterUniverses(
      Set<UUID> lockedXClusterUniversesUuidSet, boolean ignoreErrors) {
    if (lockedXClusterUniversesUuidSet == null) {
      return;
    }
    Exception firstException = null;
    for (UUID universeUuid : lockedXClusterUniversesUuidSet) {
      try {
        // Unlock the universe.
        unlockUniverseForUpdate(universeUuid);
      } catch (Exception e) {
        // Log the error message, and continue to unlock as many universes as possible.
        log.error(
            "{} hit error : could not unlock universe {} that was locked because of "
                + "participating in an XCluster config: {}",
            getName(),
            universeUuid,
            e.getMessage());
        if (firstException == null) {
          firstException = e;
        }
      }
    }
    if (firstException != null) {
      if (!ignoreErrors) {
        throw new RuntimeException(firstException);
      } else {
        log.debug("Error ignored");
      }
    }
  }

  protected void createPromoteAutoFlagsAndLockOtherUniverse(
      Universe universe, Set<UUID> alreadyLockedUniverseUUIDSet, boolean ignoreErrors) {
    if (lockedXClusterUniversesUuidSet == null) {
      lockedXClusterUniversesUuidSet = new HashSet<>();
    }
    // Lock the other universe if it is not locked already.
    if (!(lockedXClusterUniversesUuidSet.contains(universe.getUniverseUUID())
        || alreadyLockedUniverseUUIDSet.contains(universe.getUniverseUUID()))) {
      lockedXClusterUniversesUuidSet =
          Sets.union(
              lockedXClusterUniversesUuidSet, Collections.singleton(universe.getUniverseUUID()));
      if (lockUniverseIfExist(universe.getUniverseUUID(), -1 /* expectedUniverseVersion */)
          == null) {
        log.info("universe is deleted; No further action is needed");
        return;
      }
    }
    // Create subtask to promote autoFlags on the universe.
    createPromoteAutoFlagTask(universe.getUniverseUUID(), ignoreErrors)
        .setSubTaskGroupType(SubTaskGroupType.PromoteAutoFlags);
  }

  protected void createPromoteAutoFlagsAndLockOtherUniversesForUniverseSet(
      Set<UUID> xClusterConnectedUniverseSet,
      Set<UUID> alreadyLockedUniverseUUIDSet,
      XClusterUniverseService xClusterUniverseService,
      Set<UUID> excludeXClusterConfigSet,
      boolean ignoreErrors) {
    createPromoteAutoFlagsAndLockOtherUniversesForUniverseSet(
        xClusterConnectedUniverseSet,
        alreadyLockedUniverseUUIDSet,
        xClusterUniverseService,
        excludeXClusterConfigSet,
        null /* univUpgradeInProgress */,
        null /* upgradeUniverseSoftwareVersion */,
        ignoreErrors);
  }

  protected void createPromoteAutoFlagsAndLockOtherUniversesForUniverseSet(
      Set<UUID> xClusterConnectedUniverseSet,
      Set<UUID> alreadyLockedUniverseUUIDSet,
      XClusterUniverseService xClusterUniverseService,
      Set<UUID> excludeXClusterConfigSet) {
    createPromoteAutoFlagsAndLockOtherUniversesForUniverseSet(
        xClusterConnectedUniverseSet,
        alreadyLockedUniverseUUIDSet,
        xClusterUniverseService,
        excludeXClusterConfigSet,
        null /* univUpgradeInProgress */,
        null /* upgradeUniverseSoftwareVersion */,
        false /* ignoreErrors */);
  }

  protected void createPromoteAutoFlagsAndLockOtherUniversesForUniverseSet(
      Set<UUID> xClusterConnectedUniverseSet,
      Set<UUID> alreadyLockedUniverseUUIDSet,
      XClusterUniverseService xClusterUniverseService,
      Set<UUID> excludeXClusterConfigSet,
      @Nullable Universe univUpgradeInProgress,
      @Nullable String upgradeUniverseSoftwareVersion) {
    createPromoteAutoFlagsAndLockOtherUniversesForUniverseSet(
        xClusterConnectedUniverseSet,
        alreadyLockedUniverseUUIDSet,
        xClusterUniverseService,
        excludeXClusterConfigSet,
        univUpgradeInProgress,
        upgradeUniverseSoftwareVersion,
        false /* ignoreErrors */);
  }

  protected void createPromoteAutoFlagsAndLockOtherUniversesForUniverseSet(
      Set<UUID> xClusterConnectedUniverseSet,
      Set<UUID> alreadyLockedUniverseUUIDSet,
      XClusterUniverseService xClusterUniverseService,
      Set<UUID> excludeXClusterConfigSet,
      @Nullable Universe univUpgradeInProgress,
      @Nullable String upgradeUniverseSoftwareVersion,
      boolean ignoreErrors) {
    // Fetch all separate xCluster connected universe group and promote auto flags
    // if possible.
    xClusterUniverseService
        .getMultipleXClusterConnectedUniverseSet(
            xClusterConnectedUniverseSet, excludeXClusterConfigSet)
        .stream()
        .filter(universeSet -> !CollectionUtils.isEmpty(universeSet))
        .forEach(
            universeSet -> {
              Universe universe = universeSet.stream().findFirst().get();
              String softwareVersion =
                  universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
              if (!StringUtils.isEmpty(upgradeUniverseSoftwareVersion)
                  && Objects.nonNull(univUpgradeInProgress)) {
                if (universeSet.stream()
                    .anyMatch(
                        univ ->
                            univ.getUniverseUUID()
                                .equals(univUpgradeInProgress.getUniverseUUID()))) {
                  universe = univUpgradeInProgress;
                  softwareVersion = upgradeUniverseSoftwareVersion;
                }
              }
              if (CommonUtils.isAutoFlagSupported(softwareVersion)) {
                try {
                  if (xClusterUniverseService.canPromoteAutoFlags(
                      universeSet, universe, softwareVersion)) {
                    universeSet.forEach(
                        univ ->
                            createPromoteAutoFlagsAndLockOtherUniverse(
                                univ, alreadyLockedUniverseUUIDSet, ignoreErrors));
                  }
                } catch (IOException e) {
                  throw new PlatformServiceException(INTERNAL_SERVER_ERROR, e.getMessage());
                }
              }
            });
  }

  // DB Scoped replication methods.
  // --------------------------------------------------------------------------------

  /**
   * Deletes db scope replication on the source universe db side.
   *
   * @param xClusterConfig config used
   * @return the created subtask group
   */
  protected SubTaskGroup createDeleteReplicationOnSourceTask(
      XClusterConfig xClusterConfig, boolean ignoreErrors) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteReplicationOnSource");
    DeleteReplicationOnSource.Params deleteReplicationOnSourceParams =
        new DeleteReplicationOnSource.Params();
    deleteReplicationOnSourceParams.xClusterConfig = xClusterConfig;
    deleteReplicationOnSourceParams.ignoreErrors = ignoreErrors;

    DeleteReplicationOnSource task = createTask(DeleteReplicationOnSource.class);
    task.initialize(deleteReplicationOnSourceParams);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  // --------------------------------------------------------------------------------
  // End of DB Scoped replication methods.

  // --------------------------------------------------------------------------------
  // End of XCluster.

  protected SubTaskGroup createRunNodeCommandTask(
      Universe universe,
      Collection<NodeDetails> nodes,
      List<String> command,
      BiConsumer<NodeDetails, ShellResponse> responseConsumer,
      @Nullable ShellProcessContext shellContext) {
    return doInPrecheckSubTaskGroup(
        "RunNodeCommand",
        subTaskGroup -> {
          nodes.stream()
              .forEach(
                  n -> {
                    RunNodeCommand.Params params = new RunNodeCommand.Params();
                    params.setUniverseUUID(taskParams().getUniverseUUID());
                    params.nodeName = n.getNodeName();
                    params.command = command;
                    params.responseConsumer = response -> responseConsumer.accept(n, response);
                    params.shellContext = shellContext;
                    RunNodeCommand task = createTask(RunNodeCommand.class);
                    task.initialize(params);
                    subTaskGroup.addSubTask(task);
                  });
        });
  }

  // Start Schedule backup methods

  /**
   * @param createTaskParams the create task's params; for the v2 create, their {@code
   *     newScheduleUUID} is the UUID to create the schedule with
   */
  protected void addAllCreateBackupScheduleTasks(
      Runnable backupScheduleSubTasks,
      BackupRequestParams scheduleParams,
      UUID customerUUID,
      String stableYbcVersion,
      BackupScheduleTaskParams createTaskParams) {
    addAllCreateBackupScheduleTasks(
        backupScheduleSubTasks,
        scheduleParams,
        customerUUID,
        stableYbcVersion,
        createTaskParams,
        null /* kubernetesStatus */);
  }

  protected void addAllCreateBackupScheduleTasks(
      Runnable backupScheduleSubTasks,
      BackupRequestParams scheduleParams,
      UUID customerUUID,
      String stableYbcVersion,
      BackupScheduleTaskParams createTaskParams,
      @Nullable KubernetesOperatorStatusUpdater kubernetesStatus) {
    Universe universe = getUniverse();
    // The v2 create: the request picked the schedule's UUID; the row is created below, under the
    // universe lock, as v1 creates it.
    boolean v2Create = createTaskParams.newScheduleUUID != null;
    Schedule schedule = null;
    boolean locked = false;
    // Whether the subtasks that change the universe's history retention may have run.
    boolean retentionMayHaveChanged = false;
    try {
      // Lock universe. This runs the prechecks; a failure there leaves no schedule for the v2
      // create.
      lockAndFreezeUniverseForUpdate(
          universe.getUniverseUUID(), universe.getVersion(), null /* firstRunTxnCallback */);
      locked = true;
      // Create schedule
      schedule =
          v2Create
              ? createTaskParams.findOrCreateNewSchedule()
              : Schedule.getOrCreateSchedule(customerUUID, scheduleParams);
      UUID scheduleUUID = schedule.getScheduleUUID();
      log.info(
          "Creating backup schedule for customer {}, schedule uuid = {}.",
          scheduleParams.customerUUID,
          scheduleUUID);

      // Update kubernetes status
      if (kubernetesStatus != null) {
        kubernetesStatus.updateBackupScheduleStatus(
            scheduleParams.getKubernetesResourceDetails(), schedule);
      }

      boolean ybcBackup =
          !BackupCategory.YB_BACKUP_SCRIPT.equals(scheduleParams.backupCategory)
              && universe.isYbcEnabled()
              && !scheduleParams.backupType.equals(TableType.REDIS_TABLE_TYPE);
      // Upgrade YBC version on universe. Universes using YBDB inbuilt YBC get YBC from the DB
      // image, so YBA must not install or version it here.
      if (ybcBackup
          && universe.isYbcEnabled()
          && !universe.getUniverseDetails().getPrimaryCluster().userIntent.isUseYbdbInbuiltYbc()
          && !StringUtils.equals(
              universe.getUniverseDetails().getYbcSoftwareVersion(), stableYbcVersion)) {
        if (Util.isKubernetesBasedUniverse(universe)) {
          createUpgradeYbcTaskOnK8s(universe.getUniverseUUID(), stableYbcVersion)
              .setSubTaskGroupType(SubTaskGroupType.UpgradingYbc);
        } else {
          createUpgradeYbcTask(universe.getUniverseUUID(), stableYbcVersion, true)
              .setSubTaskGroupType(SubTaskGroupType.UpgradingYbc);
        }
      }

      // Validate customer config to be used on the Universe
      createPreflightValidateBackupTask(
              scheduleParams.storageConfigUUID,
              scheduleParams.customerUUID,
              scheduleParams.getUniverseUUID(),
              ybcBackup)
          .setSubTaskGroupType(SubTaskGroupType.PreflightChecks);

      if (scheduleParams.enablePointInTimeRestore) {
        // Run the checks above first, so that a failure in them is told apart from one after the
        // history retention may have changed.
        getRunnableTask().runSubTasks();
        retentionMayHaveChanged = true;
        backupScheduleSubTasks.run();
      }

      // Mark universe update succeeded
      createMarkUniverseUpdateSuccessTasks(universe.getUniverseUUID())
          .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.ConfigureUniverse);
      getRunnableTask().runSubTasks();

      // Mark schedule Active
      schedule = Schedule.updateStatusAndSave(customerUUID, scheduleUUID, Schedule.State.Active);

      if (kubernetesStatus != null) {
        kubernetesStatus.updateBackupScheduleStatus(
            scheduleParams.getKubernetesResourceDetails(), schedule);
      }
    } catch (Throwable t) {
      log.error("Error executing task {} with error='{}'.", getName(), t.getMessage(), t);
      if (v2Create && !retentionMayHaveChanged) {
        // The v2 create: remove the schedule this task created, if it got that far, so that the
        // name is free for a retry. The task fails with this error. Once the history retention
        // may have changed, the schedule is kept in Error as in v1, so that deleting it restores
        // the retention.
        if (schedule != null) {
          BackupScheduleTaskParams.removeCreatingSchedule(customerUUID, schedule.getScheduleUUID());
        }
      } else if (schedule != null) {
        // Update schedule state to Error
        schedule =
            Schedule.updateStatusAndSave(
                customerUUID, schedule.getScheduleUUID(), Schedule.State.Error);
        if (kubernetesStatus != null) {
          kubernetesStatus.updateBackupScheduleStatus(
              scheduleParams.getKubernetesResourceDetails(), schedule);
        }
      }
      throw t;
    } finally {
      // Unlock the universe. A failed lock call unlocks it itself.
      if (locked) {
        unlockUniverseForUpdate(universe.getUniverseUUID());
      }
    }
  }

  protected void addAllEditBackupScheduleTasks(
      Runnable backupScheduleSubTasks,
      BackupRequestParams scheduleParams,
      UUID customerUUID,
      UUID scheduleUUID) {
    addAllEditBackupScheduleTasks(
        backupScheduleSubTasks,
        scheduleParams,
        customerUUID,
        scheduleUUID,
        null /* kubernetesStatus */);
  }

  protected void addAllEditBackupScheduleTasks(
      Runnable backupScheduleSubTasks,
      BackupRequestParams scheduleParams,
      UUID customerUUID,
      UUID scheduleUUID,
      @Nullable KubernetesOperatorStatusUpdater kubernetesStatus) {
    Schedule schedule = Schedule.getOrBadRequest(customerUUID, scheduleUUID);
    Universe universe = getUniverse();
    // Lock schedule
    // Ok to fail, don't put this inside try block.
    Schedule.modifyScheduleRunningAndSave(
        customerUUID, schedule.getScheduleUUID(), true /* isRunning */);
    try {
      // The schedule may have changed since the request checked it, e.g. a create or delete task
      // moved it on. Fail without touching it when it can't be edited now.
      State state = Schedule.getOrBadRequest(customerUUID, scheduleUUID).getStatus();
      if (!state.stateTransitionAllowed(State.Editing)) {
        throw new PlatformServiceException(
            CONFLICT, String.format("Schedule is %s, so it can't be edited now", state));
      }
      // Lock universe if PIT based schedule
      if (scheduleParams.enablePointInTimeRestore) {
        lockAndFreezeUniverseForUpdate(
            universe.getUniverseUUID(), universe.getVersion(), null /* firstRunTxnCallback */);
      }
    } catch (Throwable t) {
      // Nothing changed; just release the schedule.
      Schedule.modifyScheduleRunningAndSave(
          customerUUID, schedule.getScheduleUUID(), false /* isRunning */);
      throw t;
    }
    try {
      log.info(
          "Editing backup schedule for customer {}, schedule uuid = {}.",
          customerUUID,
          scheduleUUID);
      // Modify params and set state to Editing
      schedule =
          Schedule.updateNewBackupScheduleTimeAndStatusAndSave(
              customerUUID, scheduleUUID, State.Editing, scheduleParams);

      if (kubernetesStatus != null) {
        kubernetesStatus.updateBackupScheduleStatus(
            scheduleParams.getKubernetesResourceDetails(), schedule);
      }

      if (scheduleParams.enablePointInTimeRestore) {
        backupScheduleSubTasks.run();
        // Mark universe update succeeded
        createMarkUniverseUpdateSuccessTasks(universe.getUniverseUUID())
            .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.ConfigureUniverse);
        getRunnableTask().runSubTasks();
      }
      if (scheduleParams.timeBeforeDelete > 0L) {
        // Update expiry time of backups related to this schedule.
        Backup.fetchAllCompletedBackupsByScheduleUUID(customerUUID, scheduleUUID)
            .forEach(
                backup -> {
                  Date newExpiry =
                      new DateTime(backup.getCreateTime())
                          .plus(scheduleParams.timeBeforeDelete)
                          .toDate();
                  backup.setExpiry(newExpiry);
                  backup.save();
                });
      }
      // Restore schedule status
      schedule.setStatus(schedule.getPrevStableStatus());
      if (kubernetesStatus != null) {
        kubernetesStatus.updateBackupScheduleStatus(
            scheduleParams.getKubernetesResourceDetails(), schedule);
      }
    } catch (Throwable t) {
      log.error("Error executing task {} with error='{}'.", getName(), t.getMessage(), t);
      // Update schedule state to Error
      if (schedule != null) {
        schedule =
            Schedule.updateStatusAndSave(
                customerUUID, schedule.getScheduleUUID(), Schedule.State.Error);
        if (kubernetesStatus != null) {
          kubernetesStatus.updateBackupScheduleStatus(
              scheduleParams.getKubernetesResourceDetails(), schedule);
        }
      }
      throw t;
    } finally {
      // Unlock the source universe.
      if (scheduleParams.enablePointInTimeRestore) {
        unlockUniverseForUpdate(universe.getUniverseUUID());
      }
      // Unlock schedule
      Schedule.modifyScheduleRunningAndSave(
          customerUUID, schedule.getScheduleUUID(), false /* isRunning */);
    }
  }

  protected void addAllDeleteBackupScheduleTasks(
      Runnable backupScheduleSubTasks,
      BackupRequestParams scheduleParams,
      UUID customerUUID,
      UUID scheduleUUID) {
    addAllDeleteBackupScheduleTasks(
        backupScheduleSubTasks,
        scheduleParams,
        customerUUID,
        scheduleUUID,
        null /* kubernetesStatus */);
  }

  protected void addAllDeleteBackupScheduleTasks(
      Runnable backupScheduleSubTasks,
      BackupRequestParams scheduleParams,
      UUID customerUUID,
      UUID scheduleUUID,
      @Nullable KubernetesOperatorStatusUpdater kubernetesStatus) {
    Optional<Schedule> optSchedule = Schedule.maybeGet(customerUUID, scheduleUUID);
    if (!optSchedule.isPresent()) {
      log.info("Schedule already deleted!");
      return;
    }
    Schedule schedule = optSchedule.get();
    Universe universe = getUniverse();
    // Lock schedule
    // Ok to fail, don't put this inside try block.
    Schedule.modifyScheduleRunningAndSave(
        customerUUID, schedule.getScheduleUUID(), true /* isRunning */);
    try {
      // The schedule may have changed since the request checked it, e.g. an edit task ran while
      // this task was queued. Fail without touching it when it can't be deleted now.
      State state = Schedule.getOrBadRequest(customerUUID, scheduleUUID).getStatus();
      if (!state.stateTransitionAllowed(State.Deleting)) {
        throw new PlatformServiceException(
            CONFLICT, String.format("Schedule is %s, so it can't be deleted now", state));
      }
      // Lock universe if PIT based schedule
      if (scheduleParams.enablePointInTimeRestore) {
        lockAndFreezeUniverseForUpdate(
            universe.getUniverseUUID(), universe.getVersion(), null /* firstRunTxnCallback */);
      }
    } catch (Throwable t) {
      // Nothing changed; just release the schedule, so that a later delete can run. The original
      // error is the one reported.
      try {
        Schedule.modifyScheduleRunningAndSave(
            customerUUID, schedule.getScheduleUUID(), false /* isRunning */);
      } catch (Throwable releaseError) {
        t.addSuppressed(releaseError);
      }
      throw t;
    }
    try {
      log.info(
          "Deleting backup schedule for customer {}, schedule uuid = {}.",
          customerUUID,
          scheduleUUID);
      schedule = Schedule.updateStatusAndSave(customerUUID, scheduleUUID, State.Deleting);

      if (kubernetesStatus != null) {
        kubernetesStatus.updateBackupScheduleStatus(
            scheduleParams.getKubernetesResourceDetails(), schedule);
      }

      if (scheduleParams.enablePointInTimeRestore) {
        backupScheduleSubTasks.run();
        // Mark universe update succeeded
        createMarkUniverseUpdateSuccessTasks(universe.getUniverseUUID())
            .setSubTaskGroupType(UserTaskDetails.SubTaskGroupType.ConfigureUniverse);
        getRunnableTask().runSubTasks();
      }
      // Delete schedule tasks and finally the schedule
      ScheduleTask.getAllTasks(scheduleUUID).forEach(Model::delete);
      if (schedule.delete()) {
        schedule = null;
      }
    } catch (Throwable t) {
      log.error("Error executing task {} with error='{}'.", getName(), t.getMessage(), t);
      // Update schedule state to Error
      if (schedule != null) {
        schedule =
            Schedule.updateStatusAndSave(
                customerUUID, schedule.getScheduleUUID(), Schedule.State.Error);
        if (kubernetesStatus != null) {
          kubernetesStatus.updateBackupScheduleStatus(
              scheduleParams.getKubernetesResourceDetails(), schedule);
        }
      }
      throw t;
    } finally {
      // Unlock the source universe.
      if (scheduleParams.enablePointInTimeRestore) {
        unlockUniverseForUpdate(universe.getUniverseUUID());
      }
      // Unlock schedule
      if (schedule != null) {
        Schedule.modifyScheduleRunningAndSave(
            customerUUID, schedule.getScheduleUUID(), false /* isRunning */);
      }
    }
  }

  // End of Schedule backup methods

  public SubTaskGroup createUpdateUniverseFieldsTask(Consumer<Universe> fieldModifer) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("UpdateUniverseFields", SubTaskGroupType.ConfigureUniverse);
    UpdateUniverseFields.Params params = new UpdateUniverseFields.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.fieldModifier = fieldModifer;
    UpdateUniverseFields task = createTask(UpdateUniverseFields.class);
    task.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createUpdatePitrConfigIntermittentMinRecoverTimeTask() {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(
            "UpdatePitrConfigIntermittentMinRecoverTime", SubTaskGroupType.ConfigureUniverse);
    UpdatePitrConfigIntermittentMinRecoverTime.Params params =
        new UpdatePitrConfigIntermittentMinRecoverTime.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    UpdatePitrConfigIntermittentMinRecoverTime task =
        createTask(UpdatePitrConfigIntermittentMinRecoverTime.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public Collection<NodeDetails> getActiveUniverseNodes(Universe universe) {
    Collection<NodeDetails> activeNodes = new HashSet<>();
    for (NodeDetails node : universe.getNodes()) {
      NodeTaskParams nodeParams = new NodeTaskParams();
      nodeParams.setUniverseUUID(universe.getUniverseUUID());
      nodeParams.nodeName = node.nodeName;
      nodeParams.nodeUuid = node.nodeUuid;
      nodeParams.azUuid = node.azUuid;
      nodeParams.placementUuid = node.placementUuid;

      if (instanceExists(nodeParams)) {
        activeNodes.add(node);
      }
    }
    return activeNodes;
  }

  /**
   * Throws if a master or tserver node of the universe has no cloud instance. Pausing stops
   * processes on those nodes, which fails for a node whose instance is gone, and by then the
   * universe is frozen, which blocks the Replace Node or Remove Node that would fix it. Other
   * nodes, such as a removed and released one, are not stopped and may have no instance. Only
   * existence is checked: a stopped VM must still pause.
   */
  /**
   * Elsewhere pause stops the DB and then fails. Local covers imported universes, where pause only
   * stops processes.
   */
  public static void checkCloudSupportsPause(Universe universe) {
    for (Cluster cluster : universe.getUniverseDetails().clusters) {
      cluster.userIntent.getAllCloudTypes().stream()
          .filter(cloud -> !cloud.isPublicCloud() && cloud != CloudType.local)
          .findFirst()
          .ifPresent(
              cloud -> {
                throw new PlatformServiceException(
                    BAD_REQUEST,
                    String.format(
                        "Cannot pause universe %s: pause is not supported for %s providers.",
                        universe.getName(), cloud));
              });
    }
  }

  protected void checkNodeInstancesExistForPause(Universe universe) {
    if (universe.getUniverseDetails().isImportedUniverse()) {
      return;
    }
    Set<String> existingNodeNames =
        getActiveUniverseNodes(universe).stream().map(n -> n.nodeName).collect(Collectors.toSet());
    List<String> missingNodeNames =
        universe.getNodes().stream()
            .filter(n -> n.isMaster || n.isTserver)
            .map(n -> n.nodeName)
            .filter(name -> !existingNodeNames.contains(name))
            .sorted()
            .collect(Collectors.toList());
    if (!missingNodeNames.isEmpty()) {
      String msg =
          String.format(
              "Unable to pause universe \"%s\": no cloud instance found for nodes %s. Replace or"
                  + " remove these nodes first.",
              universe.getName(), missingNodeNames);
      log.error(msg);
      throw new RuntimeException(msg);
    }
  }

  public void createPauseUniverseTasks(Universe universe, UUID customerUUID) {

    preTaskActions();

    Map<UUID, UniverseDefinitionTaskParams.Cluster> clusterMap =
        universe.getUniverseDetails().clusters.stream()
            .collect(Collectors.toMap(c -> c.uuid, c -> c));

    List<NodeDetails> masters = universe.getMasters();
    List<NodeDetails> tservers = universe.getTServers();
    Set<NodeDetails> allServers =
        Stream.concat(masters.stream(), tservers.stream()).collect(Collectors.toSet());
    for (NodeDetails node : allServers) {
      if (!node.disksAreMountedByUUID) {
        UniverseDefinitionTaskParams.Cluster cluster = clusterMap.get(node.placementUuid);
        createUpdateMountedDisksTask(
            node, node.getInstanceType(), cluster.userIntent.evaluateDeviceInfoForNode(node));
      }
    }
    boolean isNextFallThrough =
        applyOnNodesWithStatus(
            universe,
            allServers,
            false,
            NodeStatus.builder().nodeState(NodeState.Live).build(),
            filteredNodes -> {
              createSetNodeStateTasks(filteredNodes, NodeState.Stopping)
                  .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses);
            });
    // Stop yb-controller processes on nodes
    if (universe.isYbcEnabled()) {
      isNextFallThrough =
          applyOnNodesWithStatus(
              universe,
              allServers,
              isNextFallThrough,
              NodeStatus.builder().nodeState(NodeState.Stopping).build(),
              filteredNodes ->
                  createStopServerTasks(
                          filteredNodes,
                          ServerType.CONTROLLER,
                          params -> params.skipStopForPausedVM = true)
                      .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses));
    }

    isNextFallThrough =
        applyOnNodesWithStatus(
            universe,
            tservers,
            isNextFallThrough,
            NodeStatus.builder().nodeState(NodeState.Stopping).build(),
            filteredNodes ->
                createStopServerTasks(
                        filteredNodes,
                        ServerType.TSERVER,
                        params -> params.skipStopForPausedVM = true)
                    .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses));
    isNextFallThrough =
        applyOnNodesWithStatus(
            universe,
            masters,
            isNextFallThrough,
            NodeStatus.builder().nodeState(NodeState.Stopping).build(),
            filteredNodes ->
                createStopServerTasks(
                        filteredNodes,
                        ServerType.MASTER,
                        params -> params.skipStopForPausedVM = true)
                    .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses));
    isNextFallThrough =
        applyOnNodesWithStatus(
            universe,
            allServers,
            isNextFallThrough,
            NodeStatus.builder().nodeState(NodeState.Stopping).build(),
            filteredNodes ->
                createSetNodeStateTasks(filteredNodes, NodeState.Stopped)
                    .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses));
    if (!universe.getUniverseDetails().isImportedUniverse()) {
      // Create tasks to pause the existing nodes.
      Collection<NodeDetails> activeUniverseNodes = getActiveUniverseNodes(universe);
      createPauseServerTasks(universe, activeUniverseNodes) // Pass in filtered nodes
          .setSubTaskGroupType(SubTaskGroupType.PauseUniverse);
    }
    createSwamperTargetUpdateTask(false);
    // Remove alert definition files.
    createUnivManageAlertDefinitionsTask(false).setSubTaskGroupType(SubTaskGroupType.PauseUniverse);

    createMarkSourceMetricsTask(universe, MetricSourceState.INACTIVE)
        .setSubTaskGroupType(SubTaskGroupType.PauseUniverse);

    createUpdateUniverseFieldsTask(
        u -> {
          UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
          universeDetails.universePaused = true;
          for (NodeDetails node : universeDetails.nodeDetailsSet) {
            if (node.isMaster || node.isTserver) {
              node.disksAreMountedByUUID = true;
            }
          }
          u.setUniverseDetails(universeDetails);
        });
  }

  public SubTaskGroup createMarkSourceMetricsTask(Universe universe, MetricSourceState state) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("MarkSourceMetrics");
    MarkSourceMetric.Params params = new MarkSourceMetric.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.customerUUID = (Customer.get(universe.getCustomerId()).getUuid());
    params.metricState = state;
    MarkSourceMetric task = createTask(MarkSourceMetric.class);
    task.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createPodDisruptionBudgetPolicyTask(boolean deletePDB) {
    return createPodDisruptionBudgetPolicyTask(deletePDB, false /* reCreatePDB */);
  }

  public SubTaskGroup createPodDisruptionBudgetPolicyTask(boolean deletePDB, boolean reCreatePDB) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("PodDisruptionBudgetPolicy");
    PodDisruptionBudgetPolicy.Params params = new PodDisruptionBudgetPolicy.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.deletePDB = deletePDB;
    params.reCreatePDB = reCreatePDB;
    PodDisruptionBudgetPolicy task = createTask(PodDisruptionBudgetPolicy.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Fetch conf file information from the given IPs for the specific server type and name.
   *
   * @param ips the given IPs.
   * @param serverType the given server type.
   * @param serviceName the service name.
   * @param userSystemd true if it is user systemd else false.
   * @param consumer the callback for further processing of the output.
   * @return the SubTaskGroup.
   */
  public SubTaskGroup createFetchServerConfTasks(
      Set<String> ips,
      ServerType serverType,
      String serviceName,
      boolean userSystemd,
      Consumer<FetchServerConf.Output> consumer) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(FetchServerConf.class.getSimpleName(), SubTaskGroupType.Configuring);
    ips.forEach(
        ip -> {
          FetchServerConf task = createTask(FetchServerConf.class);
          FetchServerConf.Params params = new FetchServerConf.Params();
          params.ip = ip;
          params.serverType = serverType;
          params.serviceName = serviceName;
          params.userSystemd = userSystemd;
          params.consumer = consumer;
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Finds the given list of nodes in the universe. The lookup is done by the node name.
   *
   * @param universe Universe to which the node belongs.
   * @param nodes Collection of nodes to be searched.
   * @return stream of the matching nodes.
   */
  public Stream<NodeDetails> findNodesInUniverse(Universe universe, Collection<NodeDetails> nodes) {
    // Node names to nodes in Universe map to find.
    Map<String, NodeDetails> nodesInUniverseMap =
        universe.getUniverseDetails().nodeDetailsSet.stream()
            .collect(Collectors.toMap(NodeDetails::getNodeName, Function.identity()));

    // Locate the given node in the Universe by using the node name.
    return nodes.stream()
        .map(
            node -> {
              String nodeName = node.getNodeName();
              NodeDetails nodeInUniverse = nodesInUniverseMap.get(nodeName);
              if (nodeInUniverse == null) {
                log.warn(
                    "Node {} is not found in the Universe {}",
                    nodeName,
                    universe.getUniverseUUID());
              }
              return nodeInUniverse;
            })
        .filter(Objects::nonNull);
  }

  /**
   * The methods performs the following in order:
   *
   * <p>1. Filters out nodes that do not exist in the given Universe, 2. Finds nodes matching the
   * given node state only if ignoreNodeStatus is set to false. Otherwise, it ignores the given node
   * state, 3. Consumer callback is invoked with the nodes found in 2. 4. If the callback is invoked
   * because of some nodes in 2, the method returns true.
   *
   * <p>The method is used to find nodes in a given state and perform subsequent operations on all
   * the nodes without state checking to mimic fall-through case because node states differ by only
   * one if any subtask operation fails (mix of completed and failed).
   *
   * @param universe the Universe to which the nodes belong.
   * @param nodes subset of the universe nodes on which the filters are applied.
   * @param ignoreNodeStatus the flag to ignore the node status.
   * @param nodeStatus the status to be matched against.
   * @param consumer the callback to be invoked with the filtered nodes.
   * @return true if some nodes are found to invoke the callback.
   */
  public boolean applyOnNodesWithStatus(
      Universe universe,
      Collection<NodeDetails> nodes,
      boolean ignoreNodeStatus,
      NodeStatus nodeStatus,
      Consumer<Set<NodeDetails>> consumer) {
    boolean wasCallbackRun = false;
    Set<NodeDetails> filteredNodes =
        findNodesInUniverse(universe, nodes)
            .filter(
                n -> {
                  if (ignoreNodeStatus) {
                    log.info("Ignoring node status check");
                    return true;
                  }
                  NodeStatus currentNodeStatus = NodeStatus.fromNode(n);
                  log.info(
                      "Expected node status {}, found {} for node {}",
                      nodeStatus,
                      currentNodeStatus,
                      n.getNodeName());
                  return currentNodeStatus.equalsIgnoreNull(nodeStatus);
                })
            .collect(Collectors.toSet());

    if (CollectionUtils.isNotEmpty(filteredNodes)) {
      consumer.accept(filteredNodes);
      wasCallbackRun = true;
    }
    return wasCallbackRun;
  }

  public SubTaskGroup createUpdateSoftwareUpdatePrevConfigTask(
      boolean canRollbackCatalogUpgrade, boolean allTserversUpgradedToYsqlMajorVersion) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateSoftwareUpdatePrevConfig");
    UpdateSoftwareUpdatePrevConfig.Params params = new UpdateSoftwareUpdatePrevConfig.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.canRollbackCatalogUpgrade = canRollbackCatalogUpgrade;
    params.allTserversUpgradedToYsqlMajorVersion = allTserversUpgradedToYsqlMajorVersion;
    UpdateSoftwareUpdatePrevConfig task = createTask(UpdateSoftwareUpdatePrevConfig.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }
}
