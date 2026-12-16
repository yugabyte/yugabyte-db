// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.backuprestore;

import static com.yugabyte.yw.common.Util.getUUIDRepresentation;
import static java.lang.Math.max;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;
import static play.mvc.Http.Status.PRECONDITION_FAILED;

import com.fasterxml.jackson.core.type.TypeReference;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.google.auth.oauth2.GoogleCredentials;
import com.google.common.collect.Lists;
import com.google.common.util.concurrent.ThreadFactoryBuilder;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.subtasks.DeleteBackupYb;
import com.yugabyte.yw.common.AWSUtil;
import com.yugabyte.yw.common.GCPUtil;
import com.yugabyte.yw.common.HostCloudDetector;
import com.yugabyte.yw.common.IAMTemporaryCredentialsProvider;
import com.yugabyte.yw.common.IAMTemporaryCredentialsProvider.IAMCredentialSource;
import com.yugabyte.yw.common.NodeCloudDetector;
import com.yugabyte.yw.common.NodeUniverseManager;
import com.yugabyte.yw.common.PlatformExecutorFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.SoftwareUpgradeHelper;
import com.yugabyte.yw.common.StorageUtil;
import com.yugabyte.yw.common.StorageUtilFactory;
import com.yugabyte.yw.common.TableSpaceStructures.TableSpaceQueryResponse;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.backuprestore.BackupUtil.PerBackupLocationKeyspaceTables;
import com.yugabyte.yw.common.backuprestore.BackupUtil.PerLocationBackupInfo;
import com.yugabyte.yw.common.backuprestore.BackupUtil.TablespaceResponse;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil.YbcBackupResponse;
import com.yugabyte.yw.common.backuprestore.ybc.YbcManager;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.customer.config.CustomerConfigService;
import com.yugabyte.yw.common.logging.LogUtil;
import com.yugabyte.yw.common.replication.ValidateReplicationInfo;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.BackupRequestParams.KeyspaceTable;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.forms.DeleteBackupParams;
import com.yugabyte.yw.forms.DeleteBackupParams.DeleteBackupInfo;
import com.yugabyte.yw.forms.PlatformResults.YBPTask;
import com.yugabyte.yw.forms.RestoreBackupParams;
import com.yugabyte.yw.forms.RestoreBackupParams.BackupStorageInfo;
import com.yugabyte.yw.forms.RestorePreflightParams;
import com.yugabyte.yw.forms.RestorePreflightResponse;
import com.yugabyte.yw.forms.UniverseBackupRequestParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.SoftwareUpgradeState;
import com.yugabyte.yw.forms.backuprestore.AdvancedRestorePreflightParams;
import com.yugabyte.yw.forms.backuprestore.KeyspaceTables;
import com.yugabyte.yw.forms.backuprestore.RestoreItemsValidationParams;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.Backup.BackupCategory;
import com.yugabyte.yw.models.Backup.BackupState;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.backuprestore.Tablespace;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.configs.data.CustomerConfigData;
import com.yugabyte.yw.models.configs.data.CustomerConfigStorageData;
import com.yugabyte.yw.models.configs.data.CustomerConfigStorageGCSData;
import com.yugabyte.yw.models.configs.data.CustomerConfigStorageS3Data;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.CrossCloudFederationDirections;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import com.yugabyte.yw.models.helpers.CustomerConfigConsts;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.io.IOException;
import java.time.Instant;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.ExecutorService;
import java.util.function.Function;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.collections4.MapUtils;
import org.apache.commons.collections4.Predicate;
import org.apache.commons.lang3.EnumUtils;
import org.apache.commons.lang3.StringUtils;
import org.apache.pekko.Done;
import org.apache.pekko.actor.CoordinatedShutdown;
import org.slf4j.MDC;
import org.yb.CommonTypes.TableType;
import org.yb.CommonTypes.YQLDatabase;
import org.yb.client.YBClientApi;
import org.yb.master.MasterDdlOuterClass.ListTablesResponsePB.TableInfo;
import org.yb.master.MasterTypes.RelationType;
import org.yb.ybc.BackupServiceTaskCreateRequest;
import org.yb.ybc.CloudStoreConfig;
import org.yb.ybc.CloudStoreSpec;
import org.yb.ybc.NamespaceType;
import org.yb.ybc.ProxyConfig;
import play.libs.Json;

@Slf4j
@Singleton
public class BackupHelper {
  private static final String VALID_OWNER_REGEX = "^[\\pL_][\\pL\\pM_0-9]*$";
  private static final int maxRetryCount = 5;
  // Checks of the host's AWS credentials (yb.iam_credentials_check): one submitted while every
  // thread is busy is rejected right away, not run, and the config's own chain is kept.
  private static final String IAM_CREDENTIALS_CHECK_POOL = "iam_credentials_check";
  private static final String TABLESPACES_SQL_QUERY =
      "SELECT jsonb_agg(t) from (SELECT spcname, spcoptions"
          + " from pg_catalog.pg_tablespace where spcname not like 'pg_%') as t;";

  private YbcManager ybcManager;
  private YBClientService ybClientService;
  private CustomerConfigService customerConfigService;
  private RuntimeConfGetter confGetter;
  private StorageUtilFactory storageUtilFactory;
  private ValidateReplicationInfo validateReplicationInfo;
  private NodeUniverseManager nodeUniverseManager;
  private NodeCloudDetector nodeCloudDetector;
  private YbcBackupUtil ybcBackupUtil;
  private SoftwareUpgradeHelper softwareUpgradeHelper;
  // The cloud YBA runs on: YBA needs no federation to reach a bucket there.
  private final HostCloudDetector hostCloudDetector;
  // Runs the check of the host's AWS credentials off request threads, a few at a time.
  private final ExecutorService iamCredentialsCheckExecutor;
  private Commissioner commissioner;

  @Inject
  public BackupHelper(
      YbcManager ybcManager,
      YBClientService ybClientService,
      CustomerConfigService customerConfigService,
      RuntimeConfGetter confGetter,
      StorageUtilFactory storageUtilFactory,
      Commissioner commissioner,
      ValidateReplicationInfo validateReplicationInfo,
      NodeUniverseManager nodeUniverseManager,
      YbcBackupUtil ybcBackupUtil,
      SoftwareUpgradeHelper softwareUpgradeHelper,
      HostCloudDetector hostCloudDetector,
      NodeCloudDetector nodeCloudDetector,
      PlatformExecutorFactory executorFactory,
      CoordinatedShutdown coordinatedShutdown) {
    this.ybcManager = ybcManager;
    this.ybClientService = ybClientService;
    this.customerConfigService = customerConfigService;
    this.confGetter = confGetter;
    this.storageUtilFactory = storageUtilFactory;
    this.validateReplicationInfo = validateReplicationInfo;
    this.nodeUniverseManager = nodeUniverseManager;
    this.nodeCloudDetector = nodeCloudDetector;
    this.ybcBackupUtil = ybcBackupUtil;
    this.softwareUpgradeHelper = softwareUpgradeHelper;
    this.commissioner = commissioner;
    this.hostCloudDetector = hostCloudDetector;
    this.iamCredentialsCheckExecutor =
        executorFactory.createNonBlockingExecutor(
            IAM_CREDENTIALS_CHECK_POOL,
            new ThreadFactoryBuilder()
                .setNameFormat("iam-credentials-check-%d")
                .setDaemon(true)
                .build());
    coordinatedShutdown.addTask(
        CoordinatedShutdown.PhaseServiceStop(),
        "iam-credentials-check-shutdown",
        () -> {
          iamCredentialsCheckExecutor.shutdown();
          return CompletableFuture.completedFuture(Done.done());
        });
  }

  public String getValidOwnerRegex() {
    return VALID_OWNER_REGEX;
  }

  public boolean abortBackupTask(UUID taskUUID) {
    return commissioner.abortTask(taskUUID, false);
  }

  public List<UUID> getBackupUUIDList(UUID taskUUID) {
    List<Backup> backups = Backup.fetchAllBackupsByTaskUUID(taskUUID);
    List<UUID> uuidList = new ArrayList<UUID>(backups.size());

    for (Backup b : backups) {
      uuidList.add(b.getBackupUUID());
    }
    return uuidList;
  }

  public void scheduleBackupDeletionTasks(List<UUID> backupUUIDList) {}

  public void validateIncrementalScheduleFrequency(
      long frequency, long fullBackupFrequency, Universe universe) {
    long minimumIncrementalBackupScheduleFrequency =
        max(
            confGetter.getConfForScope(
                    universe, UniverseConfKeys.minIncrementalScheduleFrequencyInSecs)
                * 1000L,
            Util.YB_SCHEDULER_INTERVAL * 60 * 1000L);
    if (frequency < minimumIncrementalBackupScheduleFrequency) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Minimum incremental backup schedule duration is "
              + minimumIncrementalBackupScheduleFrequency
              + " milliseconds");
    }
    if (frequency >= fullBackupFrequency) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Incremental backup frequency should be lower than full backup frequency.");
    }
  }

  public UUID createUniverseBackupTask(UUID customerUUID, UniverseBackupRequestParams taskParams) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(taskParams.getUniverseUUID(), customer);

    if (universe
        .getConfig()
        .getOrDefault(Universe.TAKE_BACKUPS, "true")
        .equalsIgnoreCase("false")) {
      throw new PlatformServiceException(BAD_REQUEST, "Taking backups on the universe is disabled");
    }

    if (universe.getUniverseDetails().updateInProgress) {
      throw new PlatformServiceException(
          CONFLICT,
          String.format(
              "Cannot run Backup task since the universe %s is currently in a locked state.",
              taskParams.getUniverseUUID().toString()));
    }

    if (taskParams.storageConfigUUID == null) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Missing StorageConfig UUID: " + taskParams.storageConfigUUID);
    }

    CustomerConfig customerConfig =
        customerConfigService.getOrBadRequest(customerUUID, taskParams.storageConfigUUID);

    if (!customerConfig.isActive()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot create backup as config is queued for deletion.");
    }

    return UUID.randomUUID();
    // change to task response once tasks implementation complete
  }

  public UUID createBackupTask(UUID customerUUID, BackupRequestParams taskParams) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    // Validate universe UUID
    Universe universe = Universe.getOrBadRequest(taskParams.getUniverseUUID(), customer);
    UniverseDefinitionTaskParams.UserIntent primaryClusterUserIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent;
    taskParams.customerUUID = customerUUID;

    if (universe
        .getConfig()
        .getOrDefault(Universe.TAKE_BACKUPS, "true")
        .equalsIgnoreCase("false")) {
      throw new PlatformServiceException(BAD_REQUEST, "Taking backups on the universe is disabled");
    }

    if (universe.getUniverseDetails().updateInProgress) {
      throw new PlatformServiceException(
          CONFLICT,
          String.format(
              "Cannot run Backup task since the universe %s is currently in a locked state.",
              taskParams.getUniverseUUID().toString()));
    }
    if (taskParams.parallelDBBackups <= 0) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Invalid parallel backups value provided for universe %s",
              universe.getUniverseUUID()));
    }

    if (taskParams.timeBeforeDelete != 0L && taskParams.expiryTimeUnit == null) {
      throw new PlatformServiceException(BAD_REQUEST, "Please provide time unit for backup expiry");
    }

    if (taskParams.backupType != null) {
      if (taskParams.backupType.equals(TableType.PGSQL_TABLE_TYPE)
          && !primaryClusterUserIntent.enableYSQL) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Cannot take backups on YSQL tables if API is disabled");
      } else if (taskParams.backupType.equals(TableType.YQL_TABLE_TYPE)
          && !primaryClusterUserIntent.enableYCQL) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Cannot take backups on YCQL tables if API is disabled");
      }
    }

    if (taskParams.storageConfigUUID == null) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Missing StorageConfig UUID: " + taskParams.storageConfigUUID);
    }
    CustomerConfig customerConfig =
        customerConfigService.getOrBadRequest(customerUUID, taskParams.storageConfigUUID);

    if (!customerConfig.isActive()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot create backup as config is queued for deletion.");
    }
    if (taskParams.baseBackupUUID != null) {
      Backup previousBackup =
          Backup.getLastSuccessfulBackupInChain(customerUUID, taskParams.baseBackupUUID);
      if (!universe.isYbcEnabled()) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Incremental backup not allowed for non-YBC universes");
      } else if (previousBackup == null) {
        throw new PlatformServiceException(
            BAD_REQUEST, "No previous successful backup found, please trigger a new base backup.");
      }
    }
    if (taskParams.enablePointInTimeRestore && !universe.isYbcEnabled()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Point-In-Time-Restorable backup not allowed for non-YBC universes");
    }

    applyCrossCloudFederationSnapshot(taskParams, universe);

    UUID taskUUID = commissioner.submit(TaskType.CreateBackup, taskParams);
    log.info("Submitted task to universe {}, task uuid = {}.", universe.getName(), taskUUID);
    CustomerTask.create(
        customer,
        taskParams.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Backup,
        CustomerTask.TaskType.Create,
        universe.getName());
    log.info("Saved task uuid {} in customer tasks for universe {}", taskUUID, universe.getName());
    return taskUUID;
  }

  public UUID createRestoreTask(UUID customerUUID, RestoreBackupParams taskParams) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    UUID universeUUID = taskParams.getUniverseUUID();
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    UniverseDefinitionTaskParams.UserIntent primaryClusterUserIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent;

    if (!universe.getUniverseDetails().softwareUpgradeState.equals(SoftwareUpgradeState.Ready)) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot restore backup while software upgrade is in progress");
    }

    taskParams.backupStorageInfoList.forEach(
        bSI -> {
          if (StringUtils.isNotBlank(bSI.newOwner)
              && !Pattern.matches(VALID_OWNER_REGEX, bSI.newOwner)) {
            throw new PlatformServiceException(
                BAD_REQUEST, "Invalid owner rename during restore operation");
          }
          if (StringUtils.isBlank(bSI.keyspace)) {
            throw new PlatformServiceException(
                BAD_REQUEST, "Restore keyspace cannot be empty/blank");
          }
          if (bSI.backupType != null) {
            if (bSI.backupType.equals(TableType.PGSQL_TABLE_TYPE)
                && !primaryClusterUserIntent.enableYSQL) {
              throw new PlatformServiceException(
                  BAD_REQUEST, "Cannot take backups on YSQL tables if API is disabled");
            } else if (bSI.backupType.equals(TableType.YQL_TABLE_TYPE)
                && !primaryClusterUserIntent.enableYCQL) {
              throw new PlatformServiceException(
                  BAD_REQUEST, "Cannot take backups on YCQL tables if API is disabled");
            }
          }
        });

    taskParams.customerUUID = customerUUID;
    taskParams.prefixUUID = UUID.randomUUID();

    if (CollectionUtils.isEmpty(taskParams.backupStorageInfoList)) {
      throw new PlatformServiceException(BAD_REQUEST, "Backup information not provided");
    }

    CustomerConfig customerConfig =
        customerConfigService.getOrBadRequest(customerUUID, taskParams.storageConfigUUID);
    if (!customerConfig.isActive()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot restore backup as config is queued for deletion.");
    }

    CustomerConfigStorageData configData =
        (CustomerConfigStorageData) customerConfig.getDataObject();
    applyCrossCloudFederationAudience(configData, universe);

    if (!isSkipConfigBasedPreflightValidation(universe)) {
      storageUtilFactory
          .getStorageUtil(customerConfig.getName())
          .validateStorageConfigOnDefaultLocationsList(
              configData,
              taskParams.backupStorageInfoList.stream()
                  .map(bSI -> bSI.storageLocation)
                  .collect(Collectors.toSet()),
              false);
    }

    if (taskParams.category.equals(BackupCategory.YB_CONTROLLER) && !universe.isYbcEnabled()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot restore the ybc backup as ybc is not installed on the universe");
    }

    // Set error management flags based on runtime config
    Boolean ignoreErrors =
        confGetter.getConfForScope(universe, UniverseConfKeys.ignoreRestoreErrors);
    log.debug("Configured ignoreErrors: {}", ignoreErrors);
    for (BackupStorageInfo backupStorageInfo : taskParams.backupStorageInfoList) {
      backupStorageInfo.setIgnoreErrors(ignoreErrors || backupStorageInfo.getIgnoreErrors());
    }

    UUID taskUUID = commissioner.submit(TaskType.RestoreBackup, taskParams);
    CustomerTask.create(
        customer,
        universeUUID,
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Restore,
        universe.getName());
    return taskUUID;
  }

  public List<YBPTask> createDeleteBackupTasks(
      UUID customerUUID, DeleteBackupParams deleteBackupParams) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    List<YBPTask> taskList = new ArrayList<>();
    for (DeleteBackupInfo deleteBackupInfo : deleteBackupParams.deleteBackupInfos) {
      UUID backupUUID = deleteBackupInfo.backupUUID;
      Backup backup = Backup.maybeGet(customerUUID, backupUUID).orElse(null);
      if (backup == null) {
        log.error("Can not delete {} backup as it is not present in the database.", backupUUID);
      } else {
        if (Backup.IN_PROGRESS_STATES.contains(backup.getState())) {
          log.error(
              "Backup {} is in the state {}. Deletion is not allowed",
              backupUUID,
              backup.getState());
        } else {
          UUID storageConfigUUID = deleteBackupInfo.storageConfigUUID;
          if (storageConfigUUID == null) {
            // Pick default backup storage config to delete the backup if not provided.
            storageConfigUUID = backup.getBackupInfo().storageConfigUUID;
          }
          if (backup.isIncrementalBackup() && backup.getState().equals(BackupState.Completed)) {
            // Currently, we don't allow users to delete successful standalone incremental backups.
            // They can only delete the full backup, along which all the incremental backups
            // will also be deleted.
            log.error(
                "Cannot delete backup {} as it in {} state",
                backup.getBackupUUID(),
                backup.getState());
            continue;
          }
          BackupTableParams params = backup.getBackupInfo();
          params.storageConfigUUID = storageConfigUUID;
          backup.updateBackupInfo(params);
          DeleteBackupYb.Params taskParams = new DeleteBackupYb.Params();
          taskParams.customerUUID = customerUUID;
          taskParams.backupUUID = backupUUID;
          taskParams.deleteForcefully = deleteBackupParams.deleteForcefully;
          UUID taskUUID = commissioner.submit(TaskType.DeleteBackupYb, taskParams);
          log.info("Saved task uuid {} in customer tasks for backup {}.", taskUUID, backupUUID);
          String target =
              !StringUtils.isEmpty(backup.getUniverseName())
                  ? backup.getUniverseName()
                  : String.format("univ-%s", backup.getUniverseUUID().toString());
          CustomerTask.create(
              customer,
              backup.getUniverseUUID(),
              taskUUID,
              CustomerTask.TargetType.Backup,
              CustomerTask.TaskType.Delete,
              target);
          taskList.add(new YBPTask(taskUUID, taskParams.backupUUID));
        }
      }
    }
    return taskList;
  }

  public boolean stopBackup(UUID customerUUID, UUID backupUUID) {
    Customer.getOrBadRequest(customerUUID);
    Process process = Util.getProcessOrBadRequest(backupUUID);
    Backup backup = Backup.getOrBadRequest(customerUUID, backupUUID);
    if (backup.getState() != Backup.BackupState.InProgress) {
      log.info("The backup {} you are trying to stop is not in progress.", backupUUID);
      throw new PlatformServiceException(
          BAD_REQUEST, "The backup you are trying to stop is not in progress.");
    }
    if (process == null) {
      log.info("The backup {} process you want to stop doesn't exist.", backupUUID);
      throw new PlatformServiceException(
          BAD_REQUEST, "The backup process you want to stop doesn't exist.");
    } else {
      process.destroyForcibly();
    }
    Util.removeProcess(backupUUID);
    try {
      waitForTask(backup.getTaskUUID());
    } catch (InterruptedException e) {
      log.info("Error while waiting for the backup task to get finished.");
    }
    backup.transitionState(BackupState.Stopped);
    return true;
  }

  public static void waitForTask(UUID taskUUID) throws InterruptedException {
    int numRetries = 0;
    while (numRetries < maxRetryCount) {
      TaskInfo taskInfo = TaskInfo.get(taskUUID);
      if (TaskInfo.TERMINAL_STATES.contains(taskInfo.getTaskState())) {
        return;
      }
      Thread.sleep(1000);
      numRetries++;
    }
    throw new PlatformServiceException(
        BAD_REQUEST,
        "WaitFor task exceeded maxRetries! Task state is " + TaskInfo.get(taskUUID).getTaskState());
  }

  public void validateStorageConfigOnBackup(Backup backup) {
    CustomerConfig config =
        customerConfigService.getOrBadRequest(
            backup.getCustomerUUID(), backup.getStorageConfigUUID());
    validateStorageConfigOnBackup(config, backup);
  }

  public void validateStorageConfigOnBackup(CustomerConfig config, Backup backup) {
    StorageUtil storageUtil = storageUtilFactory.getStorageUtil(config.getName());
    List<BackupTableParams> backupParams = backup.getBackupParamsCollection();
    CustomerConfigData configData = config.getDataObject();
    federateGcpIamOnAws(configData, new ConfigIdentity());
    storageUtil.validateStorageConfigOnBackup(configData, backupParams);
  }

  public void validateStorageConfig(CustomerConfig config) throws PlatformServiceException {
    validateStorageConfig(config, null);
  }

  public void validateStorageConfig(CustomerConfig config, @Nullable Universe universe)
      throws PlatformServiceException {
    log.info(String.format("Validating storage config %s", config.getConfigName()));
    CustomerConfigStorageData configData = (CustomerConfigStorageData) config.getDataObject();
    if (StringUtils.isBlank(configData.backupLocation)) {
      throw new PlatformServiceException(BAD_REQUEST, "Default backup location cannot be empty");
    }
    applyCrossCloudFederationAudience(configData, universe);
    storageUtilFactory.getStorageUtil(config.getName()).validateStorageConfig(configData);
  }

  /**
   * Stamps the resolved provider federation values on an in-memory storage config so YBA
   * authenticates to the bucket via in-process WIF (for preflight/delete) instead of default creds:
   * the GCP audience on a useGcpIam GCS config (GCS-on-AWS), or the AWS role ARN + audience on a
   * cross-cloud federation S3 config (S3-on-GCP). With YBA on the bucket's cloud nothing is
   * stamped, so YBA uses its native identity; for a keyless S3 config on confirmed AWS that means
   * switching it to YBA's IAM role, with or without a universe. Otherwise, or when no universe
   * context / value is available, nothing is stamped.
   */
  public void applyCrossCloudFederationAudience(
      CustomerConfigData configData, @Nullable Universe universe) {
    if (configData instanceof CustomerConfigStorageGCSData) {
      CustomerConfigStorageGCSData gcs = (CustomerConfigStorageGCSData) configData;
      // Only when YBA itself needs to federate. A YBA on GCP reaching a GCS bucket is same-cloud
      // and must keep its native identity; stamping an audience there would make it build an
      // AWS-IMDS external_account credential it cannot satisfy.
      if (GCPUtil.isCrossCloudFederationConfig(gcs) && !ybaRunsOn(CloudType.gcp)) {
        stampFederationTarget(gcs, resolveCrossCloudFederationTarget(universe, CloudType.gcp));
      }
      // After the stamping: a GCP IAM config federated only in memory keeps no audience, so
      // GCPUtil skips this check rather than call GCS with no identity. YBA federates with an
      // entry only for its own work on the bucket (applyCrossCloudFederationFromBackup,
      // applyYbaFederatedIdentity).
      federateGcpIamOnAws(gcs, new ConfigIdentity());
    } else if (configData instanceof CustomerConfigStorageS3Data) {
      CustomerConfigStorageS3Data s3 = (CustomerConfigStorageS3Data) configData;
      if (AWSUtil.isCrossCloudFederationConfig(s3) && ybaRunsOn(CloudType.aws)) {
        useYbaIamRole(s3);
      } else if (AWSUtil.isCrossCloudFederationConfig(s3)) {
        stampFederationTarget(s3, resolveCrossCloudFederationTarget(universe, CloudType.aws));
      }
    }
  }

  /**
   * Has YBA reach a federated bucket with its own identity, for the work YBA does on the bucket
   * itself: the continuous YBA backup and its restore, which have no universe, and backup deletion.
   * With YBA on the bucket's cloud that is its native identity. Otherwise YBA federates with the
   * provider entry for the bucket's cloud: the universe's when it has one, else the one entry the
   * customer's providers agree on. The second is what lets a YBA that HA promoted on the other
   * cloud reach a bucket the universe reaches natively, such as an AWS universe's S3 bucket from a
   * YBA on GCP. YBA presents its own host identity with that entry, so the entry's AWS role (S3) or
   * workload identity pool (GCS) must also admit YBA, not only the DB nodes.
   *
   * <p>The universe's entry, like a backup's snapshot, is used ahead of the config's own
   * credentials and on any host, as on every path before this method: it is the identity that
   * universe's backups were made with, and detection can miss a GCP host on which it works. The
   * customer-wide entry is only a fallback for YBA's own access, used when YBA's host can present
   * it and neither the config nor the host has credentials of its own for the bucket's cloud (see
   * {@link #hasCredentialsOfItsOwn}), so a setup that reached the bucket before keeps doing so.
   *
   * @return false when YBA has no way to reach the bucket. With no entry from the universe, that is
   *     when it runs on confirmed AWS with a GCS config that has neither GCP IAM nor a service
   *     account key, whatever the providers' entries, as the client uses an entry only with GCP
   *     IAM. With no entry from the providers either, it is also when it runs on GCP with an S3
   *     config that has no access keys without the IAM role flag, or with the flag an IAM
   *     credential source that has nothing on the host to use (its keys are then ignored), or runs
   *     on confirmed AWS with a GCP IAM GCS config and no application default credentials on the
   *     host. Known limit: on AWS that cannot be confirmed, a keyless S3 config without the flag is
   *     still built from blank keys (see {@link #useYbaIamRole}).
   * @throws PlatformServiceException when the customer's providers cannot be read.
   */
  public boolean applyYbaFederatedIdentity(
      CustomerConfigData configData, @Nullable UUID customerUUID, @Nullable Universe universe) {
    return applyYbaFederatedIdentity(configData, customerUUID, universe, new ConfigIdentity());
  }

  /**
   * YBA's way to one storage config's bucket apart from any universe: the config's own credentials,
   * else the entry the customer's providers agree on. It depends only on the config, YBA's host and
   * the providers, never on a backup, so a run over one config's backups resolves it once with this
   * and reuses it. For one config and one run; deletions running in parallel can share it.
   */
  public static final class ConfigIdentity {
    // Null until asked.
    @Nullable private Boolean ownCredentials;
    private boolean customerTargetResolved;
    @Nullable private CrossCloudFederationTarget customerTarget;
    private boolean reportedUnreachable;
  }

  private boolean applyYbaFederatedIdentity(
      CustomerConfigData configData,
      @Nullable UUID customerUUID,
      @Nullable Universe universe,
      ConfigIdentity configIdentity) {
    federateGcpIamOnAws(configData, configIdentity);
    CloudType bucketCloud = federatedBucketCloud(configData);
    if (bucketCloud == null) {
      return true;
    }
    if (ybaRunsOn(bucketCloud)) {
      if (configData instanceof CustomerConfigStorageS3Data) {
        useYbaIamRole((CustomerConfigStorageS3Data) configData);
      }
      return true;
    }
    boolean canFederate = canPresentFederatedIdentity(bucketCloud);
    CrossCloudFederationTarget target = resolveCrossCloudFederationTarget(universe, bucketCloud);
    if (!canFederate) {
      // Only the universe's entry, used on any host as before, since detection can miss a GCP host
      // on which it works; the customer's providers are not consulted where the host can't present
      // their identity.
      stampFederationTarget(configData, target);
      return true;
    }
    if (target == null) {
      synchronized (configIdentity) {
        if (hasCredentialsOfItsOwn(configData, configIdentity)) {
          return true;
        }
        if (configData instanceof CustomerConfigStorageGCSData
            && !((CustomerConfigStorageGCSData) configData).useGcpIam) {
          // Without GCP IAM the client only uses the config's key, never an entry's audience.
          return false;
        }
        if (!configIdentity.customerTargetResolved) {
          // A failed read is not remembered, so the next backup reads the providers again.
          configIdentity.customerTarget =
              resolveCustomerFederationTarget(customerUUID, bucketCloud);
          configIdentity.customerTargetResolved = true;
        }
        target = configIdentity.customerTarget;
      }
      if (target == null) {
        return false;
      }
    }
    stampFederationTarget(configData, target);
    return true;
  }

  /**
   * {@link #applyYbaFederatedIdentity} for work that cannot go on without the bucket. Fails with
   * what to change, instead of leaving the client to be built from blank keys (S3) or from
   * application default credentials that have nothing to use (GCS).
   */
  public void requireYbaFederatedIdentity(CustomerConfig config, CustomerConfigData configData) {
    if (applyYbaFederatedIdentity(configData, config.getCustomerUUID(), null /* universe */)) {
      return;
    }
    throw new PlatformServiceException(
        BAD_REQUEST, noYbaCredentialsMessage(config.getConfigName(), configData));
  }

  /** Why {@link #applyYbaFederatedIdentity} found no way to the bucket, and each way to fix it. */
  private static String noYbaCredentialsMessage(
      String storageConfig, CustomerConfigData configData) {
    if (federatedBucketCloud(configData) == CloudType.gcp
        && !((CustomerConfigStorageGCSData) configData).useGcpIam) {
      return String.format(
          "YBA has no credentials for the GCS bucket of storage config %s: the config uses neither"
              + " GCP IAM nor a service account key. Give it a service account key, or turn on GCP"
              + " IAM and add a gcp entry whose workload identity pool also admits this YBA's AWS"
              + " role.",
          storageConfig);
    }
    if (federatedBucketCloud(configData) == CloudType.gcp) {
      return String.format(
          "YBA runs on AWS and has no credentials for the GCS bucket of storage config %s: the"
              + " config uses GCP IAM, application default credentials do not resolve on this host,"
              + " and no provider has a usable gcp entry in its federated IAM targets, or the"
              + " providers' gcp entries differ. Add a gcp entry whose workload identity pool also"
              + " admits this YBA's AWS role, or make the providers' gcp entries match. Otherwise"
              + " give this host application default credentials, such as"
              + " GOOGLE_APPLICATION_CREDENTIALS naming a service account key or an"
              + " external_account file, or turn off GCP IAM on the storage config and give it a"
              + " service account key, which is also what a restore onto a new YBA, with no"
              + " providers yet, needs.",
          storageConfig);
    }
    // The config's own way out depends on how it is set up: the host's credentials count only
    // with the IAM role flag, and never for a source that needs AWS instance metadata.
    CustomerConfigStorageS3Data s3 = (CustomerConfigStorageS3Data) configData;
    IAMCredentialSource source =
        s3.iamConfig != null && s3.iamConfig.credentialSource != null
            ? s3.iamConfig.credentialSource
            : IAMCredentialSource.DEFAULT;
    String profile =
        s3.iamConfig != null
            ? StringUtils.defaultIfBlank(s3.iamConfig.iamUserProfile, "default")
            : "default";
    // What the config's IAM credential source needs on this host, with the IAM role flag set.
    String hostNeeds;
    switch (source) {
      case EC2_INSTANCE:
        hostNeeds =
            "switch its IAM credential source from EC2_INSTANCE, which needs AWS instance"
                + " metadata, to one this host can serve";
        break;
      case IAM_USER:
        hostNeeds =
            String.format(
                "give this host the AWS profile '%s' with keys, a credential process or a role",
                profile);
        break;
      case WEB_TOKEN:
        hostNeeds =
            "give this host a web identity token file named by AWS_WEB_IDENTITY_TOKEN_FILE,"
                + " with AWS_ROLE_ARN";
        break;
      case ASSUME_INSTANCE_ROLE:
        hostNeeds =
            "give this host container credentials (AWS_CONTAINER_CREDENTIALS_FULL_URI or"
                + " AWS_CONTAINER_CREDENTIALS_RELATIVE_URI)";
        break;
      default:
        hostNeeds =
            String.format(
                "give this host AWS credentials its IAM role chain can use: the AWS profile"
                    + " '%s' with keys, a credential process or a role, a web identity token"
                    + " file with AWS_ROLE_ARN, or container credentials",
                profile);
    }
    String ownWay =
        s3.isIAMInstanceProfile
            ? "clear the IAM role flag on the storage config and set access keys (with the flag"
                + " set, its keys are not used), or "
                + hostNeeds
                + " (if it has that already, the YBA log says why AWS refused it)"
            : "set access keys on the storage config, or set its IAM role flag and " + hostNeeds;
    return String.format(
        "YBA runs on GCP and has no credentials for the S3 bucket of storage config %s: the config"
            + " has no credentials this host can use, and no provider has a usable aws entry in"
            + " its federated IAM targets, or the providers' aws entries differ. Add an aws entry"
            + " whose AWS role also trusts this YBA's service account, or make the providers' aws"
            + " entries match. Otherwise %s. Access keys are also what a restore onto a new YBA,"
            + " with no providers yet, needs.",
        storageConfig, ownWay);
  }

  /**
   * Whether YBA's host can present the identity a stamped entry calls for: a GCE identity token for
   * an S3 bucket (see {@link AWSUtil#createS3Client}), or the instance's AWS role for a GCS bucket
   * (the external_account built in {@link GCPUtil#getStorageService}). Elsewhere, including on an
   * EC2-compatible cloud taken for AWS, YBA does not look up the customer's providers for one.
   */
  private boolean canPresentFederatedIdentity(CloudType bucketCloud) {
    return bucketCloud == CloudType.aws
        ? hostCloudDetector.isHostCloud(CloudType.gcp)
        : hostCloudDetector.isConfirmedAws();
  }

  /** Cloud of the bucket when its config turns on cross-cloud federation, else null. */
  @Nullable
  private static CloudType federatedBucketCloud(CustomerConfigData configData) {
    if (configData instanceof CustomerConfigStorageS3Data
        && AWSUtil.isCrossCloudFederationConfig((CustomerConfigStorageS3Data) configData)) {
      return CloudType.aws;
    }
    if (configData instanceof CustomerConfigStorageGCSData
        && GCPUtil.isCrossCloudFederationConfig((CustomerConfigStorageGCSData) configData)) {
      return CloudType.gcp;
    }
    return null;
  }

  /**
   * Whether the config, with what YBA's host gives it, has credentials of its own for the bucket's
   * cloud, which YBA keeps using over a customer-wide guess and falls back on when there is no
   * entry, in the order {@link AWSUtil#createS3Client} uses them: with the IAM role flag, a
   * credential source that has something on this host to use (any access keys are then ignored),
   * else S3 access keys; a GCS service account key, or with GCP IAM the application default
   * credentials the host resolves. Only asked off the bucket's cloud. The IAM role flag alone does
   * not count: the UI and v2 API set it on every federated S3 config.
   */
  private boolean hasCredentialsOfItsOwn(CustomerConfigData configData) {
    if (configData instanceof CustomerConfigStorageS3Data) {
      CustomerConfigStorageS3Data s3 = (CustomerConfigStorageS3Data) configData;
      if (s3.isIAMInstanceProfile) {
        return hostHasAwsCredentials(s3);
      }
      return StringUtils.isNotBlank(s3.awsAccessKeyId);
    }
    CustomerConfigStorageGCSData gcs = (CustomerConfigStorageGCSData) configData;
    return gcs.useGcpIam ? hostHasGcpCredentials() : StringUtils.isNotBlank(gcs.gcsCredentialsJson);
  }

  /**
   * {@link #hasCredentialsOfItsOwn(CustomerConfigData)}, asked once per {@code configIdentity}: one
   * deletion works it out while the others sharing it wait, up to the time the check takes, then
   * reuse it instead of repeating the check, which can take calls to the bucket's cloud.
   */
  private boolean hasCredentialsOfItsOwn(
      CustomerConfigData configData, ConfigIdentity configIdentity) {
    synchronized (configIdentity) {
      if (configIdentity.ownCredentials == null) {
        configIdentity.ownCredentials = hasCredentialsOfItsOwn(configData);
      }
      return configIdentity.ownCredentials;
    }
  }

  /**
   * Has YBA reach the bucket of a GCS config with GCP IAM, but without the federation flag, as it
   * reaches that of a federated one, when it runs on AWS with no Google credentials of its own:
   * turns the flag on, in memory only. Such a config is made on a YBA on GCP, which needs no flag
   * there. Without this, its HA standby on AWS, once promoted, calls GCS with no identity
   * ("Anonymous caller"). The backup, restore and deletion paths pass every copy they read the
   * bucket with through here. An edit of the config does not: CustomerConfigStorageGCSValidator
   * checks the bucket with YBA's own identity, so on such a YBA the edit is refused until Federated
   * IAM is turned on for the config. The storage checks before a backup, a restore or a deletion
   * (applyCrossCloudFederationAudience, validateStorageConfigOnBackup, and the restore's success
   * marker and file checks) leave the audience blank, so GCPUtil makes no call to GCS for them, as
   * for any unresolved federation config. The YBC success marker then counts as present, so a
   * restore takes the YBC path. That is the only path such a config has: yb_backup.py reads GCS
   * only with a service account key (GCS_CREDENTIALS_JSON), which the config does not have, so it
   * can neither make nor restore a yb_backup.py backup. The deletion itself
   * (applyCrossCloudFederationFromBackup) and YBA's own backups (applyYbaFederatedIdentity)
   * federate with an entry. Only YBA reads the flag, never the DB nodes. A config that also has a
   * service account key is left as it is, as the flag cannot be turned on for it either (see
   * CustomerConfigStorageGCSValidator).
   */
  private void federateGcpIamOnAws(CustomerConfigData configData, ConfigIdentity configIdentity) {
    if (!(configData instanceof CustomerConfigStorageGCSData)) {
      return;
    }
    CustomerConfigStorageGCSData gcs = (CustomerConfigStorageGCSData) configData;
    if (!gcs.useGcpIam
        || gcs.useCrossCloudFederation
        || StringUtils.isNotBlank(gcs.gcsCredentialsJson)
        || !canPresentFederatedIdentity(CloudType.gcp)
        || hasCredentialsOfItsOwn(configData, configIdentity)) {
      return;
    }
    log.debug("YBA runs on AWS with no Google credentials: federating for a GCP IAM GCS config");
    gcs.useCrossCloudFederation = true;
  }

  /**
   * Whether the config's IAM credential source has something on this host, which is not on AWS, to
   * get AWS credentials from, as {@link IAMTemporaryCredentialsProvider#hasCredentialsOffAws} finds
   * by resolving each source once through the SDK. A source that fails on an error the S3 client's
   * retries can get past (an AWS throttle or server error, STS failing to reach the token's
   * identity provider, a network error) still counts and is left to them, so a transient failure
   * does not switch YBA to another identity. One that AWS rejects, such as a role that does not
   * trust the host's token, does not, so YBA can use the providers' entry instead. Package-private
   * so tests do not depend on the machine they run on.
   */
  boolean hostHasAwsCredentials(CustomerConfigStorageS3Data s3) {
    if (s3.iamConfig == null || s3.iamConfig.credentialSource == null) {
      // The S3 client cannot get credentials from the IAM chain either.
      return false;
    }
    return new IAMTemporaryCredentialsProvider(confGetter)
        .hasCredentialsOffAws(s3, iamCredentialsCheckExecutor);
  }

  /**
   * Whether Google's application default credentials, which {@link GCPUtil#getStorageService} uses
   * for a GCP IAM config, resolve on this host; GCP EAR resolves the host's credentials the same
   * way. Package-private so tests do not depend on the machine they run on.
   */
  boolean hostHasGcpCredentials() {
    try {
      GoogleCredentials.getApplicationDefault();
      return true;
    } catch (Exception e) {
      log.info(
          "Google application default credentials do not resolve on this host: {}", e.getMessage());
      return false;
    }
  }

  /** Puts a provider's federation entry on the in-memory config; no-op when there is none. */
  private static void stampFederationTarget(
      CustomerConfigData configData, @Nullable CrossCloudFederationTarget target) {
    if (target == null) {
      return;
    }
    if (configData instanceof CustomerConfigStorageGCSData) {
      ((CustomerConfigStorageGCSData) configData).crossCloudFederationAudience = target.audience;
    } else if (configData instanceof CustomerConfigStorageS3Data) {
      CustomerConfigStorageS3Data s3 = (CustomerConfigStorageS3Data) configData;
      s3.crossCloudFederationAudience = target.audience;
      s3.crossCloudFederationRoleArn = target.roleArn;
    }
  }

  /**
   * The federation entry for {@code targetCloud} that the customer's providers agree on, or null
   * when none has one or they have different ones: YBA cannot tell which of those admits it.
   */
  @Nullable
  CrossCloudFederationTarget resolveCustomerFederationTarget(
      @Nullable UUID customerUUID, CloudType targetCloud) {
    if (customerUUID == null) {
      return null;
    }
    List<CrossCloudFederationTarget> targets;
    try {
      targets =
          Provider.getAll(customerUUID).stream()
              .map(p -> ybaUsableTarget(p, targetCloud))
              .filter(Objects::nonNull)
              // Compare only what is stamped: a gcp entry's role ARN is unused and may differ.
              .map(
                  t ->
                      CrossCloudFederationTarget.of(
                          t.targetCloud,
                          t.audience,
                          t.targetCloud == CloudType.aws ? t.roleArn : null))
              .distinct()
              .collect(Collectors.toList());
    } catch (Exception e) {
      // Not taken for "no entry", which would reject the config with advice to add one.
      log.warn(
          "Could not read the federated IAM entries for {} from the providers", targetCloud, e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR,
          String.format(
              "Could not read the federated IAM entries for %s from the customer's providers: %s",
              targetCloud, e.getMessage()));
    }
    if (targets.size() > 1) {
      log.warn(
          "Providers have {} different federated IAM entries for {}; YBA cannot tell which one"
              + " admits it",
          targets.size(),
          targetCloud);
      return null;
    }
    return targets.isEmpty() ? null : targets.get(0);
  }

  /**
   * Stamps onto {@code configData} the federation identity YBA needs to reach this backup's bucket
   * itself, for deletion. Prefers the snapshot taken when the backup was created, which survives
   * deletion of the universe and its provider; falls back to the live universe for backups taken
   * before the snapshot existed, then to the customer's providers (see {@link
   * #applyYbaFederatedIdentity}). With YBA on the bucket's cloud the snapshot is ignored and
   * nothing is stamped, so YBA uses its native identity; for a keyless S3 config on confirmed AWS
   * that means switching it to YBA's IAM role. No-op for a config that is not federated, except a
   * GCP IAM GCS config on AWS (see {@link #federateGcpIamOnAws}).
   */
  public void applyCrossCloudFederationFromBackup(
      CustomerConfigStorageData configData, Backup backup) {
    applyCrossCloudFederationFromBackup(configData, backup, new ConfigIdentity());
  }

  /**
   * {@link #applyCrossCloudFederationFromBackup(CustomerConfigStorageData, Backup)} for one of
   * several backups of the same storage config, reusing {@code configIdentity} across them, so the
   * host's credentials and the customer's providers are looked at once, and a config YBA has no way
   * to reach is reported once.
   */
  public void applyCrossCloudFederationFromBackup(
      CustomerConfigStorageData configData, Backup backup, ConfigIdentity configIdentity) {
    federateGcpIamOnAws(configData, configIdentity);
    String snapshotAudience = backup.getBackupInfo().crossCloudFederationAudience;
    String snapshotRoleArn = backup.getBackupInfo().crossCloudFederationRoleArn;
    if (configData instanceof CustomerConfigStorageGCSData
        && GCPUtil.isCrossCloudFederationConfig((CustomerConfigStorageGCSData) configData)) {
      if (ybaRunsOn(CloudType.gcp)) {
        return;
      }
      if (StringUtils.isNotBlank(snapshotAudience)) {
        ((CustomerConfigStorageGCSData) configData).crossCloudFederationAudience = snapshotAudience;
        return;
      }
    } else if (configData instanceof CustomerConfigStorageS3Data
        && AWSUtil.isCrossCloudFederationConfig((CustomerConfigStorageS3Data) configData)) {
      if (ybaRunsOn(CloudType.aws)) {
        useYbaIamRole((CustomerConfigStorageS3Data) configData);
        return;
      }
      if (StringUtils.isNotBlank(snapshotAudience) && StringUtils.isNotBlank(snapshotRoleArn)) {
        CustomerConfigStorageS3Data s3 = (CustomerConfigStorageS3Data) configData;
        s3.crossCloudFederationAudience = snapshotAudience;
        s3.crossCloudFederationRoleArn = snapshotRoleArn;
        return;
      }
    } else {
      return;
    }
    // No snapshot: the backup predates it, or its universe's provider has no entry for the bucket's
    // cloud, as for an AWS universe's S3 backup deleted by a YBA that HA promoted on GCP.
    // Failures are logged, not thrown: an immutable-storage config is deleted without reaching the
    // bucket.
    boolean reachable;
    try {
      reachable =
          applyYbaFederatedIdentity(
              configData,
              backup.getCustomerUUID(),
              Universe.maybeGet(backup.getUniverseUUID()).orElse(null),
              configIdentity);
    } catch (PlatformServiceException e) {
      log.warn("Deleting backup {}: {}", backup.getBackupUUID(), e.getMessage());
      return;
    }
    if (reachable) {
      return;
    }
    boolean reported;
    synchronized (configIdentity) {
      reported = configIdentity.reportedUnreachable;
      configIdentity.reportedUnreachable = true;
    }
    if (reported) {
      log.debug(
          "Deleting backup {}: YBA has no credentials for its bucket", backup.getBackupUUID());
    } else {
      log.warn(
          "Deleting backup {}: {}",
          backup.getBackupUUID(),
          noYbaCredentialsMessage(String.valueOf(backup.getStorageConfigUUID()), configData));
    }
  }

  /**
   * Has YBA on AWS reach a federated S3 bucket with its own IAM role. A federated config usually
   * carries no access keys and need not set the IAM role flag (only the UI does), so without this
   * its client would be built from blank keys. Only on confirmed AWS: on an EC2-compatible cloud
   * the role chain would be probed in vain. A config that does carry keys keeps using them. Known
   * limit: on AWS that cannot be confirmed (see {@link HostCloudDetector#isConfirmedAws}) a keyless
   * config keeps its blank keys, as before, and setting IAM_INSTANCE_PROFILE on it works around it.
   */
  private void useYbaIamRole(CustomerConfigStorageS3Data s3) {
    if (StringUtils.isBlank(s3.awsAccessKeyId) && hostCloudDetector.isConfirmedAws()) {
      log.debug("YBA runs on AWS: using its IAM role for a federated storage config");
      s3.isIAMInstanceProfile = true;
    }
  }

  /**
   * Whether YBA itself runs on {@code cloud}. Where YBA builds its own client for the bucket
   * (backup deletion) it then uses its native identity: it has no identity from another cloud to
   * federate with. For S3 the federated config is still the DB nodes' way to the bucket when they
   * run elsewhere; the GCS flag is YBA's own access only. YBA-side validation of a federated config
   * stays deferred to the nodes either way. False when the host cloud is not detected, which keeps
   * the previous behaviour.
   */
  private boolean ybaRunsOn(CloudType cloud) {
    if (!hostCloudDetector.isHostCloud(cloud)) {
      return false;
    }
    log.debug("YBA runs on {}: not federating its own access to a federated storage config", cloud);
    return true;
  }

  /**
   * Snapshots the cross-cloud federation identity onto the backup request, so the backup can still
   * be deleted once its universe - and with it the provider link - is gone. Every path that submits
   * a {@code CreateBackup} task must call this; scheduled backups do not go through {@link
   * #createBackupTask}. The role ARN is set only when the bucket is on AWS.
   */
  public void applyCrossCloudFederationSnapshot(
      BackupRequestParams taskParams, @Nullable Universe universe) {
    CrossCloudFederationTarget target =
        resolveCrossCloudFederationTarget(
            universe,
            targetCloudForStorageConfig(taskParams.customerUUID, taskParams.storageConfigUUID));
    if (target == null) {
      return;
    }
    taskParams.crossCloudFederationAudience = target.audience;
    taskParams.crossCloudFederationRoleArn = target.roleArn;
  }

  /**
   * Cloud the backup's bucket lives on, or null for a storage type that is not a supported
   * federation target.
   *
   * <p>A backup targets one bucket, so the storage type alone says which cloud the nodes need
   * access to; whether that needs federation depends on the cloud each node runs on, which is
   * decided per node when federation is configured.
   */
  @Nullable
  private CloudType targetCloudForStorageConfig(UUID customerUUID, UUID storageConfigUUID) {
    try {
      CustomerConfig config =
          customerConfigService.getOrBadRequest(customerUUID, storageConfigUUID);
      if (CustomerConfigConsts.NAME_S3.equals(config.getName())) {
        return CloudType.aws;
      }
      if (CustomerConfigConsts.NAME_GCS.equals(config.getName())) {
        return CloudType.gcp;
      }
      return null;
    } catch (Exception e) {
      log.warn("Could not resolve the storage config to pick a federation target cloud", e);
      return null;
    }
  }

  /**
   * Provider-level federation settings for reaching {@code targetCloud} from this universe, or null
   * when federation is off, there is no universe context, or the provider has nothing configured
   * for that cloud.
   */
  @Nullable
  CrossCloudFederationTarget resolveCrossCloudFederationTarget(
      @Nullable Universe universe, @Nullable CloudType targetCloud) {
    if (universe == null || targetCloud == null) {
      return null;
    }
    try {
      Cluster primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
      // Only universes whose nodes are configured for federation (federationConfigured) need these
      // settings for YBA-side WIF (preflight/delete); they themselves come from the provider.
      if (primaryCluster == null
          || primaryCluster.userIntent == null
          || !primaryCluster.userIntent.isFederationConfigured()) {
        return null;
      }
      // A multi-provider cluster cannot reach here with federation configured: that combination
      // is rejected when the universe is created or edited, and by the v2 enable API. So
      // userIntent.provider is the cluster's only provider, not an arbitrary one.
      Provider provider =
          Provider.getOrBadRequest(UUID.fromString(primaryCluster.userIntent.provider));
      return ybaUsableTarget(provider, targetCloud);
    } catch (Exception e) {
      log.warn("Could not resolve cross-cloud federation settings: {}", e.getMessage());
      return null;
    }
  }

  /**
   * The provider's entry YBA itself can use for {@code targetCloud}, or null. A gcp entry that is
   * for OCI nodes has an OIDC audience that does not fit the AWS-based credential YBA builds, so
   * YBA takes its {@code ybaAudience} instead, and nothing when that is unset. Never an OCI
   * provider's aws entry, for the same reason.
   */
  @Nullable
  private static CrossCloudFederationTarget ybaUsableTarget(
      Provider provider, CloudType targetCloud) {
    CrossCloudFederationTarget target =
        CloudInfoInterface.getCrossCloudFederationTarget(provider, targetCloud);
    if (targetCloud == CloudType.gcp && CloudInfoInterface.isGcpTargetForOciNodes(provider)) {
      return target == null || StringUtils.isBlank(target.ybaAudience)
          ? null
          : CrossCloudFederationTarget.of(CloudType.gcp, target.ybaAudience, null);
    }
    if (targetCloud == CloudType.aws && provider.getCloudCode() == CloudType.oci) {
      return null;
    }
    return target;
  }

  public void validateRestoreOverwrites(
      List<BackupStorageInfo> backupStorageInfos, Universe universe)
      throws PlatformServiceException {
    List<TableInfo> tableInfoList = getTableInfosOrEmpty(universe);
    for (BackupStorageInfo backupInfo : backupStorageInfos) {
      if (!backupInfo.backupType.equals(TableType.REDIS_TABLE_TYPE)) {
        if (backupInfo.backupType.equals(TableType.YQL_TABLE_TYPE)
            && CollectionUtils.isNotEmpty(backupInfo.tableNameList)) {
          List<TableInfo> tableInfos =
              tableInfoList.stream()
                  .filter(tableInfo -> backupInfo.backupType.equals(tableInfo.getTableType()))
                  .filter(
                      tableInfo -> backupInfo.keyspace.equals(tableInfo.getNamespace().getName()))
                  .filter(tableInfo -> backupInfo.tableNameList.contains(tableInfo.getName()))
                  .collect(Collectors.toList());
          if (CollectionUtils.isNotEmpty(tableInfos)) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Keyspace %s contains tables with same names, overwriting data is not allowed",
                    backupInfo.keyspace));
          }
        } else if (backupInfo.backupType.equals(TableType.PGSQL_TABLE_TYPE)) {
          List<TableInfo> tableInfos =
              tableInfoList.stream()
                  .filter(tableInfo -> backupInfo.backupType.equals(tableInfo.getTableType()))
                  .filter(
                      tableInfo -> backupInfo.keyspace.equals(tableInfo.getNamespace().getName()))
                  .collect(Collectors.toList());
          if (CollectionUtils.isNotEmpty(tableInfos)) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                String.format(
                    "Keyspace %s already exists, overwriting data is not allowed",
                    backupInfo.keyspace));
          }
        }
      }
    }
  }

  /**
   * Validate Objects to be restored wth actual universe content for YBC restore. Throw exception
   * if,
   *
   * <p>For YCQL: Table level overwrite is attempted.
   *
   * <p>For YSQL: Keyspace level overwrite is attempted.
   *
   * @param universeUUID UUID of the universe
   * @param restoreMap Map of TableType and corresponding Keyspace<->Tables if applicable. This map
   *     is used for checking overwrites, and is generated by BackupUtil method tagged below.
   * @see com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil#generateMapToRestoreNonRedisYBC
   */
  public void validateMapToRestoreWithUniverseNonRedisYBC(
      UUID universeUUID, Map<TableType, Map<String, Set<String>>> restoreMap) {
    List<TableInfo> tableInfos = getTableInfosOrEmpty(Universe.getOrBadRequest(universeUUID));
    tableInfos.stream()
        .filter(t -> !t.getTableType().equals(TableType.REDIS_TABLE_TYPE))
        .forEach(
            t -> {
              if (restoreMap.containsKey(t.getTableType())
                  && restoreMap.get(t.getTableType()).containsKey(t.getNamespace().getName())) {
                if (t.getNamespace().getDatabaseType().equals(YQLDatabase.YQL_DATABASE_PGSQL)) {
                  throw new PlatformServiceException(
                      PRECONDITION_FAILED,
                      String.format(
                          "Restore attempting overwrite on YSQL keyspace %s.",
                          t.getNamespace().getName()));
                } else if (restoreMap
                    .get(t.getTableType())
                    .get(t.getNamespace().getName())
                    .contains(t.getName())) {
                  throw new PlatformServiceException(
                      PRECONDITION_FAILED,
                      String.format(
                          "Restore attempting overwrite for table %s on keyspace %s.",
                          t.getName(), t.getNamespace().getName()));
                }
              }
            });
  }

  /**
   * Validate YB-Controller based restores using success marker metadata. The method validates the
   * following 3 things:
   *
   * <p>1. The Storage config which is used for restore must contain all regions used in the backup.
   *
   * <p>2. The relative path of the backup i.e. the cloud directories inside the buckets must be
   * listable using the credentials provided.
   *
   * <p>3. The step (2) but done on database nodes(only default cloudDir) instead of YBA.
   *
   * @param storageConfigUUID
   * @param customerUUID
   * @param universeUUID
   * @param successMarkers
   */
  public void validateStorageConfigForYbcRestoreTask(
      UUID storageConfigUUID,
      UUID customerUUID,
      UUID universeUUID,
      Collection<YbcBackupResponse> successMarkers) {
    Universe universe = Universe.getOrBadRequest(universeUUID);
    if (isSkipConfigBasedPreflightValidation(universe)) {
      return;
    }
    CustomerConfig storageConfig =
        customerConfigService.getOrBadRequest(customerUUID, storageConfigUUID);
    precheckStorageConfig(storageConfig, universe, true /* forRestore */, true /* probeNodes */);
    StorageUtil storageUtil = storageUtilFactory.getStorageUtil(storageConfig.getName());
    CustomerConfigData configData = storageConfig.getDataObject();
    federateGcpIamOnAws(configData, new ConfigIdentity());
    Map<String, String> configLocationMap = storageUtil.getRegionLocationsMap(configData);
    for (YbcBackupResponse successMarker : successMarkers) {
      Map<String, YbcBackupResponse.ResponseCloudStoreSpec.BucketLocation>
          successMarkerBucketLocationMap =
              successMarker.responseCloudStoreSpec.getBucketLocationsMap();
      successMarkerBucketLocationMap.entrySet().stream()
          .forEach(
              sME -> {
                if (!configLocationMap.containsKey(sME.getKey())) {
                  throw new PlatformServiceException(
                      PRECONDITION_FAILED,
                      String.format("Storage config does not contain region %s", sME.getKey()));
                }
              });
      // Verify all regions locations including default from Platform.
      storageUtil.checkListObjectsWithYbcSuccessMarkerCloudStore(
          configData, successMarker.responseCloudStoreSpec);
      // Verify on Universe nodes.
      validateStorageConfigForRestoreOnUniverse(
          storageConfig, universe, successMarker.responseCloudStoreSpec.getBucketLocationsMap());
    }
  }

  /**
   * @param forRestore whether the read replicas' tservers are checked too. A restore reaches the
   *     bucket from the tservers of every cluster, a backup only from the primary cluster's.
   * @param probeNodes whether an on-prem node whose cloud is not recorded may be probed. A request
   *     thread passes false: a probe is a few commands on each node in turn, and the task that
   *     follows the request runs this precheck again and probes there.
   */
  private void precheckStorageConfig(
      CustomerConfig storageConfig, Universe universe, boolean forRestore, boolean probeNodes) {
    StorageUtil storageUtil = storageUtilFactory.getStorageUtil(storageConfig.getName());
    if (storageUtil.isIamEnabled(storageConfig)
        && storageConfig.getName().equals(CustomerConfigConsts.NAME_AZURE)) {
      validateIfYbdbInbuiltYbcHasAzureIAM(universe);
    }
    if (storageUtil.isImmutableStorageEnabled(storageConfig)) {
      validateIfYbdbInbuiltYbcHasImmutableStorage(universe);
    }
    validateCrossCloudFederationConfigured(storageConfig, universe, forRestore, probeNodes);
  }

  /**
   * Fails fast when cross-cloud federated IAM is not enabled on the universe but one of its nodes
   * needs it to reach this bucket, for example because federated IAM was enabled on the provider
   * after the universe was created. That node has no credentials for the bucket, so the YBC check
   * on it would otherwise wait about 15 minutes and then fail with no error.
   */
  private void validateCrossCloudFederationConfigured(
      CustomerConfig storageConfig, Universe universe, boolean forRestore, boolean probeNodes) {
    CustomerConfigData data = storageConfig.getDataObject();
    CloudType bucketCloud;
    if (data instanceof CustomerConfigStorageS3Data
        && AWSUtil.isCrossCloudFederationConfig((CustomerConfigStorageS3Data) data)) {
      bucketCloud = CloudType.aws;
    } else if (data instanceof CustomerConfigStorageGCSData
        && ((CustomerConfigStorageGCSData) data).useGcpIam) {
      bucketCloud = CloudType.gcp;
    } else {
      // Federation on a node covers only these configs, so enabling it cannot help any other.
      return;
    }
    Cluster primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    // The API that enables federation on a universe refuses a universe whose primary cluster is
    // multicloud or whose primary cluster's provider has no federation targets, so there is nothing
    // to point such a universe at.
    if (primaryCluster == null
        || primaryCluster.userIntent.isMulticloudSupport()
        || isSkipConfigBasedPreflightValidation(universe)
        || CloudInfoInterface.getCrossCloudFederationTargets(
                Provider.getOrBadRequest(UUID.fromString(primaryCluster.userIntent.provider)))
            .isEmpty()) {
      return;
    }
    if (primaryCluster.userIntent.isFederationConfigured()) {
      // Enabled on the universe. EditUniverse, AddNodeToUniverse, ReplaceNodeInUniverse and
      // ReadOnlyClusterCreate then configure it on the nodes of every cluster they touch. A read
      // replica added, or a node re-imaged, by an older YBA has none, which is left to the YBC
      // check. Enabling it on the universe again configures them.
      validateFederationTokensFresh(
          universe,
          forRestore
              ? universe.getUniverseDetails().clusters
              : Collections.singletonList(primaryCluster),
          probeNodes);
      return;
    }
    // Once the API accepts a universe, it configures every cluster, read replicas included, each
    // from its own provider.
    List<Cluster> clusters =
        forRestore
            ? universe.getUniverseDetails().clusters
            : Collections.singletonList(primaryCluster);
    for (Cluster cluster : clusters) {
      // A multicloud read replica has no single provider to read the target from.
      if (cluster.userIntent.isFederationConfigured() || cluster.userIntent.isMulticloudSupport()) {
        continue;
      }
      Provider provider = Provider.getOrBadRequest(UUID.fromString(cluster.userIntent.provider));
      if (CloudInfoInterface.getCrossCloudFederationTarget(provider, bucketCloud) == null) {
        // The provider does not federate to this cloud, so the nodes use their own identity.
        continue;
      }
      for (NodeDetails node : universe.getRunningTserversinCluster(cluster.uuid)) {
        CloudType nodeCloud = nodeCloud(universe, cluster, node, probeNodes);
        // Only a node whose cloud can federate to the bucket's cloud needs it; a node on the
        // bucket's cloud reaches it natively, and one whose cloud is unknown is left to the YBC
        // check.
        if (nodeCloud != null
            && CrossCloudFederationDirections.isSupported(nodeCloud, bucketCloud)) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              String.format(
                  "Universe %s cannot reach this %s bucket: node %s runs on %s and needs"
                      + " cross-cloud federated IAM, which provider %s has enabled but which is"
                      + " not enabled on this universe. Enable it with POST"
                      + " /api/v2/customers/%s/universes/%s/cross-cloud-federation and body"
                      + " {\"enabled\": true}, then retry.",
                  universe.getName(),
                  storageConfig.getName(),
                  node.nodeName,
                  nodeCloud,
                  provider.getName(),
                  storageConfig.getCustomerUUID(),
                  universe.getUniverseUUID()));
        }
      }
    }
  }

  /**
   * Fails when a node whose identity token is kept in a file (see {@link
   * CrossCloudFederationDirections#writesTokenFile}) has an expired one, because its refresher
   * stopped. Without this the backup fails later with an auth error from the bucket. A node whose
   * token cannot be read, for example one with an older node-agent, is left to that error.
   */
  private void validateFederationTokensFresh(
      Universe universe, List<Cluster> clusters, boolean probeNodes) {
    for (Cluster cluster : clusters) {
      if (cluster.userIntent.isMulticloudSupport()) {
        continue;
      }
      for (NodeDetails node : universe.getRunningTserversinCluster(cluster.uuid)) {
        CloudType nodeCloud = nodeCloud(universe, cluster, node, probeNodes);
        if (nodeCloud == null || !CrossCloudFederationDirections.writesTokenFile(nodeCloud)) {
          continue;
        }
        Optional<NodeAgent> nodeAgent =
            nodeUniverseManager.maybeUpgradeAndGetNodeAgent(universe, node);
        if (nodeAgent == null || !nodeAgent.isPresent()) {
          continue;
        }
        Provider provider = Util.getProviderForNode(node, cluster);
        List<String> command =
            Arrays.asList(
                nodeAgent.get().getHome() + "/pkg/bin/node-agent",
                "federation",
                "token-expiry",
                "--dir",
                provider.getYbHome() + "/.yugabyte/federation",
                "--fips_enabled=false");
        List<String> expired = Collections.emptyList();
        try {
          ShellResponse response = nodeUniverseManager.runCommand(node, universe, command);
          if (response != null && response.code == ShellResponse.ERROR_CODE_SUCCESS) {
            expired =
                FederationTokenFreshness.expiredTokens(
                    node.nodeName, response.extractRunCommandOutput(), Instant.now());
          } else {
            log.warn("Could not read the federation token expiry of node {}", node.nodeName);
          }
        } catch (RuntimeException e) {
          log.warn(
              "Could not read the federation token expiry of node {}: {}",
              node.nodeName,
              e.getMessage());
        }
        if (!expired.isEmpty()) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              String.format(
                  "Universe %s cannot reach its bucket: %s. Check that the token refresher on the"
                      + " node is running and can reach its identity domain.",
                  universe.getName(), String.join("; ", expired)));
        }
      }
    }
  }

  /**
   * The cloud a node runs on, or null when it cannot be told. An on-prem node's cloud is recorded
   * when federation is configured on it; until then it is probed here. An answer naming a cloud
   * that can federate is recorded the same way, so later prechecks do not probe that node again.
   * Any other answer is not: a metadata service that was only slow to answer looks the same as a
   * physical machine. For the same reason a recorded {@code onprem} is not trusted and the node is
   * probed again: {@code ManageCloudFederation} records whatever its probe answered. Without {@code
   * probe}, a node that would need a probe is unknown.
   */
  @Nullable
  private CloudType nodeCloud(Universe universe, Cluster cluster, NodeDetails node, boolean probe) {
    CloudType providerCloud = cluster.getProviderCloudType(node);
    if (providerCloud != CloudType.onprem) {
      return providerCloud;
    }
    String physicalCloud = node.cloudInfo == null ? null : node.cloudInfo.physicalCloud;
    CloudType recorded = EnumUtils.getEnum(CloudType.class, physicalCloud);
    if (recorded != null && CrossCloudFederationDirections.isSource(recorded)) {
      return recorded;
    }
    if (!probe) {
      return null;
    }
    CloudType detected =
        nodeCloudDetector.detect(
            universe,
            node,
            confGetter.getConfForScope(universe, UniverseConfKeys.nodeCloudDetectionTimeout));
    if (detected != null && CrossCloudFederationDirections.isSource(detected)) {
      String nodeName = node.nodeName;
      String probedIp = node.cloudInfo.private_ip;
      Universe.saveDetails(
          universe.getUniverseUUID(),
          u -> {
            NodeDetails n = u.getNode(nodeName);
            // Skip a node that moved to another machine while it was probed.
            if (n != null
                && n.cloudInfo != null
                && Objects.equals(n.cloudInfo.private_ip, probedIp)) {
              n.cloudInfo.physicalCloud = detected.name();
            }
          },
          false /* incrementVersion */);
    }
    return detected;
  }

  // For k8s universes: if useYbdbInbuiltYbc is true, need to check if Azure IAM feature is
  // supported
  private void validateIfYbdbInbuiltYbcHasAzureIAM(Universe universe) {
    if (Util.isKubernetesBasedUniverse(universe)
        && universe.getUniverseDetails().getPrimaryCluster().userIntent.isUseYbdbInbuiltYbc()
        && !ybcManager.getEnabledBackupFeatures(universe.getUniverseUUID()).getAzureIam()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Azure IAM is not supported in the YB-Controller version running on this Kubernetes"
              + " Universe.");
    }
  }

  // For k8s universes: if useYbdbInbuiltYbc is true, need to check if immutable storage feature
  // is supported
  private void validateIfYbdbInbuiltYbcHasImmutableStorage(Universe universe) {
    if (Util.isKubernetesBasedUniverse(universe)
        && universe.getUniverseDetails().getPrimaryCluster().userIntent.isUseYbdbInbuiltYbc()
        && !ybcManager.getEnabledBackupFeatures(universe.getUniverseUUID()).getImmutableStorage()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Immutable storage is not supported in the YB-Controller version running on this"
              + " Kubernetes Universe.");
    }
  }

  public void validateBackupRequest(
      List<KeyspaceTable> keyspaceTableList, Universe universe, TableType tableType) {
    if (CollectionUtils.isEmpty(keyspaceTableList)) {
      validateTables(null, universe, null, tableType);
    } else {
      // Verify tables to be backed up are not repeated across parts of request.
      Map<String, Set<UUID>> perKeyspaceTables = new HashMap<>();
      keyspaceTableList.stream()
          .forEach(
              kT -> {
                if (perKeyspaceTables.containsKey(kT.keyspace)) {
                  if (CollectionUtils.isEmpty(perKeyspaceTables.get(kT.keyspace))
                      || CollectionUtils.containsAny(
                          perKeyspaceTables.get(kT.keyspace), kT.tableUUIDList)
                      || CollectionUtils.isEmpty(kT.tableUUIDList)) {
                    throw new PlatformServiceException(
                        BAD_REQUEST,
                        String.format(
                            "Repeated tables in backup request for keyspace %s", kT.keyspace));
                  } else {
                    perKeyspaceTables.computeIfPresent(
                        kT.keyspace,
                        (keyspace, tableSet) -> {
                          tableSet.addAll(kT.tableUUIDList);
                          return tableSet;
                        });
                  }
                } else {
                  perKeyspaceTables.put(kT.keyspace, new HashSet<>(kT.tableUUIDList));
                }
              });
      perKeyspaceTables.entrySet().stream()
          .forEach(
              entry ->
                  validateTables(
                      Lists.newArrayList(entry.getValue()), universe, entry.getKey(), tableType));
    }
  }

  public void validateTables(
      List<UUID> tableUuids, Universe universe, String keyspace, TableType tableType)
      throws PlatformServiceException {

    List<TableInfo> tableInfoList = getTableInfosOrEmpty(universe);
    if (keyspace != null && CollectionUtils.isEmpty(tableUuids)) {
      tableInfoList =
          tableInfoList.stream()
              .filter(tableInfo -> keyspace.equals(tableInfo.getNamespace().getName()))
              .filter(tableInfo -> tableType.equals(tableInfo.getTableType()))
              .collect(Collectors.toList());
      if (CollectionUtils.isEmpty(tableInfoList)) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Cannot initiate backup with empty Keyspace " + keyspace);
      }
      return;
    }

    if (keyspace == null) {
      tableInfoList =
          tableInfoList.stream()
              .filter(tableInfo -> tableType.equals(tableInfo.getTableType()))
              .collect(Collectors.toList());
      if (CollectionUtils.isEmpty(tableInfoList)) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "No tables to backup inside specified Universe "
                + universe.getUniverseUUID().toString()
                + " and Table Type "
                + tableType.name());
      }
      return;
    }

    // Match if the table is an index or ysql table.
    if (CollectionUtils.isNotEmpty(tableUuids)) {
      for (TableInfo tableInfo : tableInfoList) {
        if (tableUuids.contains(
            getUUIDRepresentation(tableInfo.getId().toStringUtf8().replace("-", "")))) {
          if (tableInfo.hasRelationType()
              && tableInfo.getRelationType() == RelationType.INDEX_TABLE_RELATION) {
            throw new PlatformServiceException(
                BAD_REQUEST, "Cannot backup index table " + tableInfo.getName());
          } else if (tableInfo.hasTableType()
              && tableInfo.getTableType() == TableType.PGSQL_TABLE_TYPE) {
            throw new PlatformServiceException(
                BAD_REQUEST, "Cannot backup ysql table " + tableInfo.getName());
          }
        }
      }
    }
  }

  public List<TableInfo> getTableInfosOrEmpty(Universe universe) throws PlatformServiceException {
    final String masterAddresses = universe.getMasterAddresses();
    if (masterAddresses.isEmpty()) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Masters are not currently queryable.");
    }
    try (YBClientApi client = ybClientService.getUniverseClient(universe)) {
      return client.getTablesList().getTableInfoList();
    } catch (Exception e) {
      log.warn(e.toString());
      return Collections.emptyList();
    }
  }

  public List<Tablespace> getTablespacesInUniverse(Universe universe) {
    log.info("Fetching tablespaces for universe {}", universe.getName());
    final String masterAddresses = universe.getMasterAddresses(true);
    if (masterAddresses.isEmpty()) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Masters are not currently queryable.");
    }
    NodeDetails nodeToUse = null;
    try {
      nodeToUse = CommonUtils.getServerToRunYsqlQuery(universe);
    } catch (IllegalStateException e) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Cluster may not have been initialized yet. Please try later");
    }
    ShellResponse shellResponse =
        nodeUniverseManager.runYsqlCommand(nodeToUse, universe, "template1", TABLESPACES_SQL_QUERY);
    if (!shellResponse.isSuccess()) {
      log.warn(
          "Attempt to fetch tablespace info via node {} failed, response {}:{}",
          nodeToUse.nodeName,
          shellResponse.code,
          shellResponse.message);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Error while fetching TableSpace information");
    }
    String jsonData = CommonUtils.extractJsonisedSqlResponse(shellResponse);
    if (jsonData == null || jsonData.trim().isEmpty()) {
      return new ArrayList<>();
    }
    try {
      ObjectMapper objectMapper = Json.mapper();
      List<TableSpaceQueryResponse> tablespaceList =
          objectMapper.readValue(jsonData, new TypeReference<List<TableSpaceQueryResponse>>() {});
      return tablespaceList.stream()
          .map(Tablespace::getTablespaceFromTablespaceQueryResponse)
          .collect(Collectors.toList());
    } catch (IOException e) {
      log.error("Unable to parse fetchTablespaceQuery response {}", jsonData, e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Error while fetching TableSpace information");
    }
  }

  public TablespaceResponse getTablespaceResponse(
      Universe universe,
      List<Tablespace> tablespacesInBackup,
      List<Tablespace> tablespacesInUniverse) {
    if (CollectionUtils.isEmpty(tablespacesInBackup)) {
      return TablespaceResponse.builder().containsTablespaces(false).build();
    }
    Map<String, Tablespace> tablespacesInBackupMap =
        tablespacesInBackup.stream()
            .collect(Collectors.toMap(t -> t.tablespaceName, Function.identity()));

    // Conflicting tablespaces info.
    List<String> conflictingTablespaceNames = new ArrayList<>();
    if (CollectionUtils.isNotEmpty(tablespacesInUniverse)) {
      List<Tablespace> conflictingTablespaces =
          tablespacesInUniverse.stream()
              .filter(t -> tablespacesInBackupMap.containsKey(t.tablespaceName))
              .collect(Collectors.toList());
      conflictingTablespaces.stream()
          .forEach(
              t -> {
                Tablespace backupTs = tablespacesInBackupMap.get(t.tablespaceName);
                String placementComparison =
                    t.replicaPlacement.equals(backupTs.replicaPlacement)
                        ? "identical"
                        : "different";
                log.info(
                    "Tablespace {} with replica placement {}"
                        + " already exists in Universe {} with {}"
                        + " placement",
                    t.tablespaceName,
                    backupTs.getJsonString(),
                    universe.getName(),
                    placementComparison);
              });
      conflictingTablespaces.stream()
          .map(t -> t.tablespaceName)
          .forEach(tName -> conflictingTablespaceNames.add(tName));
      // Remove conflicting tablespaces, we don't need to validate them.
      CollectionUtils.filter(
          tablespacesInBackup,
          new Predicate<Tablespace>() {
            @Override
            public boolean evaluate(Tablespace tablespace) {
              return !conflictingTablespaceNames.contains(tablespace.tablespaceName);
            }
          });
    }
    List<String> unsupportedTablespaceNames =
        validateReplicationInfo
            .getUnsupportedTablespacesOnUniverse(universe, tablespacesInBackup)
            .stream()
            .map(t -> t.tablespaceName)
            .collect(Collectors.toList());

    return TablespaceResponse.builder()
        .conflictingTablespaces(conflictingTablespaceNames)
        .unsupportedTablespaces(unsupportedTablespaceNames)
        .containsTablespaces(true)
        .build();
  }

  /**
   * Generate preflight response for restore. Validates and provides output in form of
   * RestorePreflightResponse.
   *
   * @param preflightParams The RestorePreflightParams to validate
   * @param customerUUID The customerUUID identifier
   */
  public RestorePreflightResponse generateRestorePreflightAPIResponse(
      RestorePreflightParams preflightParams, UUID customerUUID) {
    // Get loggingID
    String loggingID = (String) MDC.get(LogUtil.CORRELATION_ID);

    Universe universe = Universe.getOrBadRequest(preflightParams.getUniverseUUID());
    log.info(
        "Starting preflight checks for restore on Universe {} with logging ID {}",
        universe.getName(),
        loggingID);

    UUID backupUUID = preflightParams.getBackupUUID();
    Backup backup = Backup.getOrBadRequest(customerUUID, backupUUID);
    RestorePreflightResponse preflightResponse =
        restorePreflightWithBackupObject(customerUUID, backup, preflightParams);
    BackupUtil.validateRestoreFipsMode(preflightResponse.getFipsEnabled(), universe);
    return preflightResponse.toBuilder().loggingID(loggingID).build();
  }

  public RestorePreflightResponse generateAdvancedRestorePreflightAPIResponse(
      AdvancedRestorePreflightParams preflightParams, UUID customerUUID) {
    // Get loggingID
    String loggingID = (String) MDC.get(LogUtil.CORRELATION_ID);

    Universe universe = Universe.getOrBadRequest(preflightParams.getUniverseUUID());
    log.info(
        "Starting preflight checks for restore on Universe {} with logging ID {}",
        universe.getName(),
        loggingID);

    // Validate storage config exists
    CustomerConfig storageConfig =
        customerConfigService.getOrBadRequest(customerUUID, preflightParams.getStorageConfigUUID());

    RestorePreflightResponse preflightResponse =
        restorePreflightWithoutBackupObject(customerUUID, preflightParams, storageConfig, true);
    BackupUtil.validateRestoreFipsMode(preflightResponse.getFipsEnabled(), universe);
    return preflightResponse.toBuilder().loggingID(loggingID).build();
  }

  /**
   * Method which runs restore preflight when backup_uuid is provided( and exists ) in Restore
   * preflight API.
   *
   * @param customerUUID
   * @param backup
   * @param preflightParams
   * @return RestorePreflightResponse
   */
  public RestorePreflightResponse restorePreflightWithBackupObject(
      UUID customerUUID, Backup backup, RestorePreflightParams preflightParams) {
    Backup restorableBackup = backup;
    long restoreTimestampMillis = preflightParams.getRestoreToPointInTimeMillis();
    if (restoreTimestampMillis > 0L) {
      Optional<Backup> optBackupClosestToRestoreTimestamp =
          Backup.maybeGetRestorableBackup(
              customerUUID, restorableBackup.getBaseBackupUUID(), restoreTimestampMillis);
      if (!optBackupClosestToRestoreTimestamp.isPresent()) {
        throw new PlatformServiceException(
            PRECONDITION_FAILED, "No backup available for Point in restore to target timestamp");
      }
      // Assign this backup for all further uses.
      restorableBackup = optBackupClosestToRestoreTimestamp.get();
    }

    RestorePreflightResponse.RestorePreflightResponseBuilder preflightResponseBuilder =
        RestorePreflightResponse.builder();

    BackupCategory bCategory = restorableBackup.getCategory();
    preflightResponseBuilder.backupCategory(bCategory);

    Universe universe = Universe.getOrBadRequest(preflightParams.getUniverseUUID());
    if (bCategory.equals(BackupCategory.YB_CONTROLLER) && !universe.isYbcEnabled()) {
      throw new PlatformServiceException(
          PRECONDITION_FAILED,
          "YB-Controller restore attempted on non YB-Controller enabled Universe");
    }

    // Whether backup has KMS history
    preflightResponseBuilder.hasKMSHistory(restorableBackup.isHasKMSHistory());

    preflightResponseBuilder.fipsEnabled(
        BackupUtil.getBackupFipsMode(
            restorableBackup.getBackupInfo().fipsEnabled,
            Collections.singletonList(restorableBackup.getUniverseUUID())));

    // Whether selective restore would be supported for this Universe
    boolean selectiveRestoreYbcCheck = false;
    if (bCategory.equals(BackupCategory.YB_CONTROLLER)) {
      selectiveRestoreYbcCheck =
          ybcManager
              .getEnabledBackupFeatures(preflightParams.getUniverseUUID())
              .getSelectiveTableRestore();
    }

    boolean queryUniverseTablespaces =
        restorableBackup.getBackupParamsCollection().stream()
            .filter(bP -> CollectionUtils.isNotEmpty(bP.getTablespacesList()))
            .findAny()
            .isPresent();
    List<Tablespace> universeTablespaces =
        queryUniverseTablespaces ? getTablespacesInUniverse(universe) : new ArrayList<>();
    Map<String, TablespaceResponse> tablespaceResponsesMap =
        restorableBackup.getBackupParamsCollection().stream()
            .collect(
                Collectors.toMap(
                    bP -> bP.storageLocation,
                    bP ->
                        getTablespaceResponse(
                            universe, bP.getTablespacesList(), universeTablespaces)));

    Map<String, PerBackupLocationKeyspaceTables> backupLocationKeyspaceTablesMap =
        getBackupLocationKeyspaceTablesMap(
            preflightParams.getKeyspaceTables(),
            preflightParams.getRestoreToPointInTimeMillis(),
            restorableBackup);
    // Generate locations and corresponding PerLocationBackupInfo map.
    Map<String, PerLocationBackupInfo> backupLocationInfoMap =
        BackupUtil.getBackupLocationBackupInfoMap(
            restorableBackup.getBackupParamsCollection(),
            selectiveRestoreYbcCheck,
            tablespaceResponsesMap,
            backupLocationKeyspaceTablesMap);
    preflightResponseBuilder.perLocationBackupInfoMap(backupLocationInfoMap);
    return preflightResponseBuilder.build();
  }

  public RestorePreflightResponse restorePreflightWithoutBackupObject(
      UUID customerUUID, AdvancedRestorePreflightParams preflightParams, boolean filterIndexes) {
    return restorePreflightWithoutBackupObject(
        customerUUID,
        preflightParams,
        customerConfigService.getOrBadRequest(customerUUID, preflightParams.getStorageConfigUUID()),
        filterIndexes);
  }

  /**
   * Method which runs restore preflight without backup object( advanced restore ). This is not
   * light weight and will perform metadata download to carry out preflight validations.
   *
   * @param customerUUID
   * @param preflightParams
   */
  public RestorePreflightResponse restorePreflightWithoutBackupObject(
      UUID customerUUID,
      AdvancedRestorePreflightParams preflightParams,
      CustomerConfig storageConfig,
      boolean filterIndexes) {
    RestorePreflightResponse preflightResponse = null;

    // Determine if success file exists on all backup Locations.
    boolean ybcSuccessMarkerExists =
        checkFileExistsOnBackupLocation(
            storageConfig,
            preflightParams.getBackupLocations(),
            preflightParams.getUniverseUUID(),
            YbcBackupUtil.YBC_SUCCESS_MARKER_FILE_NAME,
            true);

    // If success file exists
    if (ybcSuccessMarkerExists) {
      Universe universe = Universe.getOrBadRequest(preflightParams.getUniverseUUID());
      if (!universe.isYbcEnabled()) {
        throw new PlatformServiceException(
            PRECONDITION_FAILED,
            "YB-Controller restore attempted on non YB-Controller enabled Universe");
      }
      preflightResponse =
          generateYBCRestorePreflightResponseWithoutBackupObject(
              preflightParams, storageConfig, filterIndexes, universe);
    } else {
      log.info("Did not find YB-Controller success marker, fallback to script");
      if (preflightParams.getRestoreToPointInTimeMillis() > 0L) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Cannot do Point in Time Restore for this backup location");
      }
      preflightResponse =
          storageUtilFactory
              .getStorageUtil(storageConfig.getName())
              .generateYBBackupRestorePreflightResponseWithoutBackupObject(
                  preflightParams, storageConfig.getDataObject());
    }
    return preflightResponse.toBuilder()
        .fipsEnabled(
            BackupUtil.getBackupFipsMode(
                preflightResponse.getFipsEnabled(),
                BackupUtil.getSourceUniverseUUIDs(preflightParams.getBackupLocations())))
        .build();
  }

  /**
   * Generate RestorePreflightResponse for YBC backup locations.
   *
   * @param preflightParams The RestorePreflightParams object
   * @param storageConfig The CustomerConfig object
   */
  public RestorePreflightResponse generateYBCRestorePreflightResponseWithoutBackupObject(
      AdvancedRestorePreflightParams preflightParams,
      CustomerConfig storageConfig,
      boolean filterIndexes,
      Universe universe) {
    Map<String, YbcBackupResponse> ybcSuccessMarkerMap =
        getYbcSuccessMarker(
            storageConfig, preflightParams.getBackupLocations(), preflightParams.getUniverseUUID());

    // Verify restore to point in time is supported
    ybcSuccessMarkerMap.forEach(
        (location, successMarker) -> {
          if (!successMarker.isRestorableToPointInTime(
              preflightParams.getRestoreToPointInTimeMillis())) {
            throw new PlatformServiceException(
                PRECONDITION_FAILED,
                String.format("Cannot restore backup %s to given restore timestamp", location));
          }
        });

    boolean selectiveRestoreYbcCheck =
        ybcManager
            .getEnabledBackupFeatures(preflightParams.getUniverseUUID())
            .getSelectiveTableRestore();

    boolean queryUniverseTablespaces =
        ybcSuccessMarkerMap.values().stream()
            .filter(yBP -> CollectionUtils.isNotEmpty(yBP.tablespaceInfos))
            .findAny()
            .isPresent();
    List<Tablespace> universeTablespaces =
        queryUniverseTablespaces ? getTablespacesInUniverse(universe) : new ArrayList<>();
    Map<String, TablespaceResponse> tablespaceResponsesMap =
        ybcSuccessMarkerMap.entrySet().stream()
            .collect(
                Collectors.toMap(
                    Map.Entry::getKey,
                    e ->
                        getTablespaceResponse(
                            universe, e.getValue().tablespaceInfos, universeTablespaces)));
    return YbcBackupUtil.generateYBCRestorePreflightResponseUsingMetadata(
        ybcSuccessMarkerMap, selectiveRestoreYbcCheck, filterIndexes, tablespaceResponsesMap);
  }

  public boolean checkFileExistsOnBackupLocation(
      UUID configUUID,
      UUID customerUUID,
      Set<String> storagelocationList,
      UUID universeUUID,
      String fileName,
      boolean checkExistsOnAll) {
    CustomerConfig storageConfig = customerConfigService.getOrBadRequest(customerUUID, configUUID);
    return checkFileExistsOnBackupLocation(
        storageConfig, storagelocationList, universeUUID, fileName, checkExistsOnAll);
  }

  // Pass list of locations and particular file. The checkExistsOnAll
  // will determine OR or AND of file existence.
  public boolean checkFileExistsOnBackupLocation(
      CustomerConfig storageConfig,
      Set<String> storagelocationList,
      UUID universeUUID,
      String fileName,
      boolean checkExistsOnAll) {
    CustomerConfigData configData = storageConfig.getDataObject();
    // For a GCP IAM GCS config on AWS this reports the file present without a call to GCS, which
    // for the YBC success marker is right for it (see federateGcpIamOnAws).
    federateGcpIamOnAws(configData, new ConfigIdentity());
    try {
      return storageUtilFactory
          .getStorageUtil(storageConfig.getName())
          .checkFileExists(
              configData, storagelocationList, fileName, universeUUID, checkExistsOnAll);
    } catch (PlatformServiceException e) {
      // Already a clear error for the user, such as the storage refusing access.
      throw e;
    } catch (Exception e) {
      throw new RuntimeException(
          "Checking file existence on storage location failed", e.getCause());
    }
  }

  /**
   * Get YBC success marker from backup locations, and parse them to YbcBackupResponse class.
   * Expects YBC to be up and running, since YBC restores possible if that is true.
   *
   * @param storageConfig The storage config to use
   * @param storageLocationList List of locations to get the success marker file from
   * @param universeUUID The universe_uuid of target Universe
   */
  public Map<String, YbcBackupResponse> getYbcSuccessMarker(
      CustomerConfig storageConfig, Set<String> storageLocationList, UUID universeUUID) {
    Universe universe = Universe.getOrBadRequest(universeUUID);
    // The restore preflight API reaches this on a request thread. RestorePreflightValidate also
    // does, between its own prechecks, which probe.
    precheckStorageConfig(storageConfig, universe, true /* forRestore */, false /* probeNodes */);
    Map<String, String> successMarkerStrs = new HashMap<>();
    try {
      storageLocationList.stream()
          .forEach(
              bL -> {
                CloudStoreSpec successMarkerCSSpec =
                    storageUtilFactory
                        .getStorageUtil(storageConfig.getName())
                        .createDsmCloudStoreSpec(bL, storageConfig.getDataObject(), universe);
                ProxyConfig proxyConfig =
                    storageUtilFactory
                        .getStorageUtil(storageConfig.getName())
                        .createYbcProxyConfig(universe, storageConfig.getDataObject());
                String taskId = UUID.randomUUID().toString() + "_preflight_success_marker";
                // Need to assign some namespace type here, real context does not change.
                BackupServiceTaskCreateRequest smDownloadRequest =
                    YbcBackupUtil.createDsmRequest(
                        successMarkerCSSpec, taskId, NamespaceType.YCQL, proxyConfig);
                String successMarkerStr =
                    ybcManager.downloadSuccessMarker(smDownloadRequest, universeUUID, taskId);
                if (StringUtils.isBlank(successMarkerStr)) {
                  throw new RuntimeException(
                      String.format(
                          "Unable to download success marker for backup location %s", bL));
                }
                successMarkerStrs.put(bL, successMarkerStr);
              });
    } catch (Exception e) {
      throw new RuntimeException("Fetching success marker failed", e.getCause());
    }
    try {
      return successMarkerStrs.entrySet().stream()
          .collect(
              Collectors.toMap(
                  Map.Entry::getKey, e -> YbcBackupUtil.parseYbcBackupResponse(e.getValue())));
    } catch (Exception e) {
      throw new RuntimeException("Parse error for success marker files", e.getCause());
    }
  }

  /**
   * Generate map of backup location and corresponding keyspace tables to be restored present in
   * that location.
   *
   * @param keyspaceTablesList List of Keyspace and tables to be restored. An empty value means that
   *     everything that was part of the backup( at the given time ) will be returned.
   * @param restoreToPointInTimeMillis Point in time restore timestamp
   * @param backup The backup to generate the result from
   * @return A map of location and corresponding list of restorable items it contains
   */
  public Map<String, PerBackupLocationKeyspaceTables> getBackupLocationKeyspaceTablesMap(
      @Nullable List<KeyspaceTables> keyspaceTablesList,
      long restoreToPointInTimeMillis,
      Backup backup) {
    Map<String, Map<String, Set<String>>> keyspaceAndTablesBackupLocationMap =
        backup.getKeyspaceAndTablesBackupLocationMap(restoreToPointInTimeMillis);
    Map<String, Set<String>> paramsKeyspaceTablesMap =
        BackupUtil.mergeKeyspaceTablesList(keyspaceTablesList);
    Map<String, PerBackupLocationKeyspaceTables> backupLocationKeyspaceTablesMap = new HashMap<>();

    // If restore everything, populate everything in backup in response
    if (MapUtils.isEmpty(paramsKeyspaceTablesMap)) {
      keyspaceAndTablesBackupLocationMap.forEach(
          (keyspace, lTMap) -> {
            lTMap.forEach(
                (l, tables) -> {
                  backupLocationKeyspaceTablesMap.put(
                      l, new PerBackupLocationKeyspaceTables(keyspace, tables));
                });
          });
      return backupLocationKeyspaceTablesMap;
    }
    // Partial/selective restore
    paramsKeyspaceTablesMap.forEach(
        (keyspace, paramsTables) -> {
          if (!keyspaceAndTablesBackupLocationMap.containsKey(keyspace)) {
            throw new PlatformServiceException(
                PRECONDITION_FAILED, String.format("Keyspace %s not found in backup", keyspace));
          }
          // Keep track of tables to be restored and not found in backup metadata yet.
          Set<String> remainingTables =
              paramsTables == null ? (new HashSet<>()) : (new HashSet<>(paramsTables));

          keyspaceAndTablesBackupLocationMap
              .get(keyspace)
              .forEach(
                  (location, backupTables) -> {
                    if (CollectionUtils.isEmpty(paramsTables)) {
                      // If all tables are to be restored, we add all tables.
                      backupLocationKeyspaceTablesMap.put(
                          location, new PerBackupLocationKeyspaceTables(keyspace, backupTables));
                    } else {
                      // Find restorable tables from this backup location and remove from
                      // remainingTables.
                      Set<String> restorableTables =
                          new HashSet<>(
                              CollectionUtils.intersection(remainingTables, backupTables));
                      remainingTables.removeAll(backupTables);
                      backupLocationKeyspaceTablesMap.put(
                          location,
                          new PerBackupLocationKeyspaceTables(keyspace, restorableTables));
                    }
                  });
          // If not empty after removing all restorable tables from list, fail the operation
          // because there are some tables which cannot be restored.
          if (CollectionUtils.isNotEmpty(remainingTables)) {
            throw new PlatformServiceException(
                PRECONDITION_FAILED,
                String.format("Keyspace %s all tables cannot be restored", keyspace));
          }
        });
    return backupLocationKeyspaceTablesMap;
  }

  /**
   * Validate storage config for backup on Universe using YBC gRPC. Currently we only validate
   * default location. Adding region specific validation is a TODO.
   *
   * @param config
   * @param universe
   */
  public void validateStorageConfigForBackupOnUniverse(
      UUID storageConfigUUID, UUID customerUUID, Universe universe) {
    CustomerConfig config = customerConfigService.getOrBadRequest(customerUUID, storageConfigUUID);
    validateStorageConfigForBackupOnUniverse(config, universe);
  }

  public void validateStorageConfigForBackupOnUniverse(CustomerConfig config, Universe universe) {
    if (isSkipConfigBasedPreflightValidation(universe)) {
      return;
    }
    precheckStorageConfig(config, universe, false /* forRestore */, true /* probeNodes */);
    List<NodeDetails> nodeDetailsList = universe.getRunningTserversInPrimaryCluster();
    for (NodeDetails node : nodeDetailsList) {
      ybcManager.validateCloudConfigIgnoreIfYbcUnavailable(
          node.cloudInfo.private_ip,
          universe,
          ybcBackupUtil.getCloudStoreConfigWithProvidedRegions(config, null, universe));
    }
  }

  /**
   * Validate storage config for Restore on Universe using YBC gRPC. We validate default region
   * configuration on available YBC servers. Adding region specific validation is a TODO.
   *
   * @param config
   * @param universe
   * @param bucketLocationsMap
   */
  public void validateStorageConfigForRestoreOnUniverse(
      CustomerConfig config,
      Universe universe,
      Map<String, YbcBackupResponse.ResponseCloudStoreSpec.BucketLocation> bucketLocationsMap) {
    if (isSkipConfigBasedPreflightValidation(universe)) {
      return;
    }
    for (Cluster cluster : universe.getUniverseDetails().clusters) {
      List<NodeDetails> nodesInCluster = universe.getRunningTserversinCluster(cluster.uuid);
      for (NodeDetails node : nodesInCluster) {
        ybcManager.validateCloudConfigIgnoreIfYbcUnavailable(
            node.cloudInfo.private_ip,
            universe,
            ybcBackupUtil.getCloudStoreConfigWithBucketLocationsMap(
                config, bucketLocationsMap, universe));
      }
    }
  }

  public void validateStorageConfigForSuccessMarkerDownloadOnUniverse(
      CustomerConfig config, Universe universe, Set<String> successMarkerLocations) {
    if (isSkipConfigBasedPreflightValidation(universe)) {
      return;
    }
    precheckStorageConfig(config, universe, true /* forRestore */, true /* probeNodes */);
    List<NodeDetails> nodeDetailsList = universe.getRunningTserversInPrimaryCluster();
    for (String successMarkerLoc : successMarkerLocations) {
      CloudStoreSpec successMarkerCSSpec =
          storageUtilFactory
              .getStorageUtil(config.getName())
              .createDsmCloudStoreSpec(successMarkerLoc, config.getDataObject(), universe);
      ProxyConfig proxyConfig =
          storageUtilFactory
              .getStorageUtil(config.getName())
              .createYbcProxyConfig(universe, config.getDataObject());
      CloudStoreConfig csConfig =
          YbcBackupUtil.getCloudStoreConfig(successMarkerCSSpec, null, proxyConfig, true, true);
      for (NodeDetails node : nodeDetailsList) {
        ybcManager.validateCloudConfigIgnoreIfYbcUnavailable(
            node.cloudInfo.private_ip, universe, csConfig);
      }
    }
  }

  /**
   * Validate storage config on running Universe nodes.
   *
   * @param customerConfig
   * @param universe
   * @param ybcBackup
   */
  public void validateStorageConfigOnRunningUniverseNodes(
      CustomerConfig customerConfig, Universe universe, boolean ybcBackup) {
    if (isSkipConfigBasedPreflightValidation(universe)) {
      return;
    }
    // Validate storage config on running Universe nodes.
    if (ybcBackup) {
      validateStorageConfigForBackupOnUniverse(customerConfig, universe);
    } else {
      // Only for NFS non-YBC universes.
      storageUtilFactory
          .getStorageUtil(customerConfig.getName())
          .validateStorageConfigOnUniverseNonRpc(customerConfig, universe);
    }
  }

  public boolean isSkipConfigBasedPreflightValidation(Universe universe) {
    return confGetter.getConfForScope(
        universe, UniverseConfKeys.skipConfigBasedPreflightValidation);
  }

  public void maybeSetBackupRevertToPreRolesBehaviour(BackupTableParams params, Universe universe) {
    // If revert to pre roles behaviour is true, we dont' need further checks.
    if (params.getRevertToPreRolesBehaviour()) {
      log.debug("Revert to pre roles behaviour is true, skipping further checks.");
      return;
    }

    // Runtime config to always use rever to pre roles behaviour.
    if (confGetter.getConfForScope(universe, UniverseConfKeys.revertToPreRolesBehaviour)) {
      params.setRevertToPreRolesBehaviour(true);
      log.debug("runtime config for 'revert to pre roles behaviour' is true");
      return;
    }

    // Set to false by default
    params.setRevertToPreRolesBehaviour(false);
  }

  public void maybeSetRestoreRevertToPreRolesBehaviour(
      RestoreBackupParams params, Universe universe) {
    for (BackupStorageInfo storageInfo : params.backupStorageInfoList) {
      if (storageInfo.getRevertToPreRolesBehaviour()) {
        log.debug("Revert to pre roles behaviour is true, skipping further checks.");
        continue;
      }
      // Runtime config to always use rever to pre roles behaviour.
      if (confGetter.getConfForScope(universe, UniverseConfKeys.revertToPreRolesBehaviour)) {
        storageInfo.setRevertToPreRolesBehaviour(true);
        log.debug("runtime config for 'revert to pre roles behaviour' is true");
        continue;
      }
      // Set to false by default
      storageInfo.setRevertToPreRolesBehaviour(false);
    }
  }

  /* ---- Restorable objects preflight validation ---- */

  /**
   * Validate items to be restored against what is available in the backup. If PITRestore timestamp
   * is provided, the backup chosen will be the closest backup which was created after the given
   * restore timestamp. An empty restorable items request means that everything the given backup
   * contains will be restored.
   *
   * @param customerUUID
   * @param params
   * @return A Pair of (1) boolean which tells if the items are restorable and (2) A list of all
   *     non-restorable items if present.
   */
  public Pair<Boolean, List<KeyspaceTables>> validateRestorableKeyspaceTablesAgainstBackup(
      UUID customerUUID, RestoreItemsValidationParams params) {
    Backup backup = Backup.getOrBadRequest(customerUUID, params.getBackupUUID());
    Backup restorableBackup = backup;
    List<KeyspaceTables> paramKeyspaceTables = params.getKeyspaceTables();
    long restoreTimestampMillis = params.getRestoreToPointInTimeMillis();
    if (restoreTimestampMillis > 0L) {
      Optional<Backup> optBackupClosestToRestoreTimestamp =
          Backup.maybeGetRestorableBackup(
              customerUUID, backup.getBaseBackupUUID(), restoreTimestampMillis);
      if (!optBackupClosestToRestoreTimestamp.isPresent()) {
        throw new PlatformServiceException(
            PRECONDITION_FAILED, "No backup available for Point in restore to target timestamp");
      }
      restorableBackup = optBackupClosestToRestoreTimestamp.get();
    }

    boolean success = true;
    if (CollectionUtils.isEmpty(paramKeyspaceTables)) {
      return new Pair<Boolean, List<KeyspaceTables>>(
          success, null /* nonRestorableKeyspaceTables */);
    }
    Map<String, KeyspaceTables> backupLocationKeyspaceTablesMap =
        restorableBackup.getBackupLocationKeyspaceTablesMap(restoreTimestampMillis);
    List<KeyspaceTables> nonRestorableKeyspaceTables =
        getNonRestorableKeyspaceTables(
            backupLocationKeyspaceTablesMap.values(), paramKeyspaceTables);
    if (MapUtils.isEmpty(backupLocationKeyspaceTablesMap)) {
      success = false;
    } else {
      success = CollectionUtils.isEmpty(nonRestorableKeyspaceTables);
    }
    return new Pair<Boolean, List<KeyspaceTables>>(success, nonRestorableKeyspaceTables);
  }

  /**
   * Get non-restorable keyspace tables from merged map of params request keyspace tables and the
   * keyspace tables list the backup contains.
   *
   * @param keyspaceTablesInBackup
   * @param paramsKeyspaceTables
   * @return
   */
  private static List<KeyspaceTables> getNonRestorableKeyspaceTables(
      Collection<KeyspaceTables> keyspaceTablesInBackup,
      Collection<KeyspaceTables> paramsKeyspaceTables) {
    Map<String, Set<String>> backupKeyspaceTablesMergedMap =
        BackupUtil.mergeKeyspaceTablesList(keyspaceTablesInBackup);
    Map<String, Set<String>> paramsKeyspaceTablesMergedMap =
        BackupUtil.mergeKeyspaceTablesList(paramsKeyspaceTables);
    List<KeyspaceTables> nonRestorableKeyspaceTables = new ArrayList<>();
    paramsKeyspaceTablesMergedMap.forEach(
        (keyspace, tables) -> {
          if (!backupKeyspaceTablesMergedMap.containsKey(keyspace)) {
            nonRestorableKeyspaceTables.add(new KeyspaceTables(tables, keyspace));
          } else if (CollectionUtils.isNotEmpty(tables)
              && !backupKeyspaceTablesMergedMap.get(keyspace).containsAll(tables)) {
            nonRestorableKeyspaceTables.add(
                new KeyspaceTables(
                    new HashSet<>(
                        CollectionUtils.removeAll(
                            tables, backupKeyspaceTablesMergedMap.get(keyspace))),
                    keyspace));
          }
        });
    return nonRestorableKeyspaceTables;
  }

  /* ---- Restorable objects preflight validation ends ---- */
}
