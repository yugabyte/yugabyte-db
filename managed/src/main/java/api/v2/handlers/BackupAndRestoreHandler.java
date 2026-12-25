// Copyright (c) YugabyteDB, Inc.

package api.v2.handlers;

import static com.yugabyte.yw.models.helpers.CommonUtils.performPagedQuery;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.NOT_FOUND;
import static play.mvc.Http.Status.UNPROCESSABLE_ENTITY;

import api.v2.mappers.BackupMapper;
import api.v2.mappers.GflagsMetadataMapper;
import api.v2.mappers.RestoreMapper;
import api.v2.models.BackupApiFilter;
import api.v2.models.BackupCreateSpec;
import api.v2.models.BackupKeyspaceTables;
import api.v2.models.BackupPagedQuerySpec;
import api.v2.models.BackupPagedResp;
import api.v2.models.BackupRegionLocation;
import api.v2.models.BackupScheduleTableType;
import api.v2.models.GflagMetadata;
import api.v2.models.IncrementalBackupPagedQuerySpec;
import api.v2.models.IncrementalBackupPagedResp;
import api.v2.models.PaginationSpec;
import api.v2.models.RestoreApiFilter;
import api.v2.models.RestoreCreateSpec;
import api.v2.models.RestoreItemSpec;
import api.v2.models.RestoreKeyspacePagedQuerySpec;
import api.v2.models.RestoreKeyspacePagedResp;
import api.v2.models.RestorePagedQuerySpec;
import api.v2.models.RestorePagedResp;
import api.v2.models.YBATask;
import api.v2.utils.NormalizedPaginationSpec;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.backuprestore.BackupHelper;
import com.yugabyte.yw.common.backuprestore.BackupUtil;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.forms.BackupTableParams.ActionType;
import com.yugabyte.yw.forms.RestoreBackupParams;
import com.yugabyte.yw.forms.RestoreBackupParams.BackupStorageInfo;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.SoftwareUpgradeState;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.ybc.YbcGflags;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.Backup.BackupCategory;
import com.yugabyte.yw.models.Backup.BackupState;
import com.yugabyte.yw.models.Backup.StorageConfigType;
import com.yugabyte.yw.models.BackupResp;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.KmsConfig;
import com.yugabyte.yw.models.Restore;
import com.yugabyte.yw.models.RestoreKeyspace;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.configs.CustomerConfig.ConfigType;
import com.yugabyte.yw.models.filters.BackupFilter;
import com.yugabyte.yw.models.filters.RestoreFilter;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.paging.BackupPagedApiResponse;
import com.yugabyte.yw.models.paging.BackupPagedQuery;
import com.yugabyte.yw.models.paging.PagedQuery.SortDirection;
import com.yugabyte.yw.models.paging.RestorePagedQuery;
import com.yugabyte.yw.models.paging.RestorePagedResponse;
import io.ebean.ExpressionList;
import io.ebean.PagedList;
import io.ebean.Query;
import java.time.OffsetDateTime;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import javax.annotation.Nullable;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import org.yb.CommonTypes.TableType;
import play.libs.Json;

@Singleton
public class BackupAndRestoreHandler {

  public static final String UNIVERSE_LOCKED = BackupScheduleHandler.UNIVERSE_LOCKED;
  public static final String STORAGE_CONFIG_NOT_ACTIVE = StorageConfigHandler.NOT_ACTIVE;
  public static final String BACKUPS_DISABLED = "BACKUPS_DISABLED";
  public static final String BACKUP_TYPE_DISABLED = "BACKUP_TYPE_DISABLED";
  public static final String YBC_REQUIRED = "YBC_REQUIRED";
  public static final String BASE_BACKUP_MISMATCH = "BASE_BACKUP_MISMATCH";
  public static final String NO_COMPLETED_BACKUP_IN_CHAIN = "NO_COMPLETED_BACKUP_IN_CHAIN";
  public static final String BACKUP_IN_PROGRESS = "BACKUP_IN_PROGRESS";
  public static final String BACKUP_DELETING = "BACKUP_DELETING";
  public static final String INCREMENTAL_BACKUP_NOT_DELETABLE = "INCREMENTAL_BACKUP_NOT_DELETABLE";
  public static final String STORAGE_CONFIG_NOT_FOUND = "STORAGE_CONFIG_NOT_FOUND";
  public static final String STORAGE_CONFIG_TYPE_MISMATCH = "STORAGE_CONFIG_TYPE_MISMATCH";
  public static final String UPGRADE_IN_PROGRESS = "UPGRADE_IN_PROGRESS";
  public static final String BACKUP_NOT_COMPLETED = "BACKUP_NOT_COMPLETED";
  public static final String KEYSPACE_NOT_IN_BACKUP = "KEYSPACE_NOT_IN_BACKUP";
  public static final String POINT_IN_TIME_NOT_ENABLED = "POINT_IN_TIME_NOT_ENABLED";
  public static final String SELECTIVE_RESTORE_UNSUPPORTED = "SELECTIVE_RESTORE_UNSUPPORTED";
  public static final String BACKUP_NOT_FOUND = "BACKUP_NOT_FOUND";
  public static final String UNIVERSE_NOT_FOUND = "UNIVERSE_NOT_FOUND";
  public static final String KMS_CONFIG_NOT_FOUND = "KMS_CONFIG_NOT_FOUND";

  private final BackupHelper backupHelper;

  @Inject
  public BackupAndRestoreHandler(BackupHelper backupHelper) {
    this.backupHelper = backupHelper;
  }

  public List<GflagMetadata> listYbcGflagsMetadata() {
    return GflagsMetadataMapper.INSTANCE.toGflagMetadataList(YbcGflags.ybcGflagsMetadata.values());
  }

  public BackupPagedResp pageListBackups(UUID cUUID, BackupPagedQuerySpec spec) {
    Customer.getOrNotFound(cUUID);
    BackupPagedApiResponse response = Backup.pagedList(toPagedQuery(cUUID, spec));
    boolean maskLocations = BackupUtil.isStorageLocationMasked(cUUID);
    return HandlerPagingSupport.pagedResponse(
        new BackupPagedResp(), response, r -> toV2Backup(r, maskLocations));
  }

  public api.v2.models.Backup getBackup(UUID cUUID, UUID bUUID) {
    Customer.getOrNotFound(cUUID);
    Backup backup = getListedOrNotFound(cUUID, bUUID);
    return toV2Backup(BackupUtil.toBackupResp(backup), BackupUtil.isStorageLocationMasked(cUUID));
  }

  /**
   * A backup that get, create and delete can name. Not the rows older restore tasks left in the
   * backup table, which pageListBackups never returns, nor hidden xCluster bootstrap backups, which
   * it returns only with show_hidden; the operations' descriptions say so.
   */
  private static Optional<Backup> maybeGetListed(UUID cUUID, UUID bUUID) {
    return Backup.maybeGet(cUUID, bUUID)
        .filter(
            b ->
                !b.isHidden()
                    && (b.getBackupInfo().actionType == null
                        || b.getBackupInfo().actionType == ActionType.CREATE));
  }

  private static Backup getListedOrNotFound(UUID cUUID, UUID bUUID) {
    return maybeGetListed(cUUID, bUUID)
        .orElseThrow(
            () ->
                new PlatformServiceException(
                    NOT_FOUND, "Cannot find backup " + bUUID + " for customer " + cUUID));
  }

  public YBATask createBackup(UUID cUUID, BackupCreateSpec spec) {
    Customer.getOrNotFound(cUUID);
    if (spec.getUniverseUuid() == null
        || spec.getStorageConfigUuid() == null
        || spec.getBackupType() == null) {
      throw new PlatformServiceException(
          BAD_REQUEST, "universe_uuid, storage_config_uuid and backup_type are required");
    }
    BackupScheduleHandler.checkNewBackupType(spec.getBackupType());
    BackupScheduleHandler.checkKeyspaces(spec.getKeyspaces());
    Universe universe = Universe.getOrNotFound(spec.getUniverseUuid(), cUUID);
    StorageConfigHandler.getActiveOrThrow(cUUID, spec.getStorageConfigUuid());
    if ("false".equalsIgnoreCase(universe.getConfig().get(Universe.TAKE_BACKUPS))) {
      throw error(
          UNPROCESSABLE_ENTITY,
          BACKUPS_DISABLED,
          "Universe " + universe.getUniverseUUID() + " is set to take no backups",
          "universe_uuid",
          universe.getUniverseUUID());
    }
    if (universe.getUniverseDetails().updateInProgress) {
      throw error(
          CONFLICT,
          UNIVERSE_LOCKED,
          "A task holds universe " + universe.getUniverseUUID(),
          "universe_uuid",
          universe.getUniverseUUID());
    }
    UserIntent intent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    if ((spec.getBackupType() == BackupScheduleTableType.BackupScheduleTableTypeYSQL
            && !intent.enableYSQL)
        || (spec.getBackupType() == BackupScheduleTableType.BackupScheduleTableTypeYCQL
            && !intent.enableYCQL)) {
      throw error(
          UNPROCESSABLE_ENTITY,
          BACKUP_TYPE_DISABLED,
          "Universe "
              + universe.getUniverseUUID()
              + " has its "
              + spec.getBackupType()
              + " API off",
          "universe_uuid",
          universe.getUniverseUUID());
    }
    if ((spec.getBaseBackupUuid() != null || Boolean.TRUE.equals(spec.getPointInTimeRestore()))
        && !universe.isYbcEnabled()) {
      throw error(
          UNPROCESSABLE_ENTITY,
          YBC_REQUIRED,
          "Incremental and point-in-time-restore backups need YB-Controller, which universe "
              + universe.getUniverseUUID()
              + " doesn't have",
          "universe_uuid",
          universe.getUniverseUUID());
    }
    if (spec.getBaseBackupUuid() != null) {
      checkBaseBackup(cUUID, spec);
    }
    if (spec.getRetention() != null) {
      BackupScheduleHandler.checkDuration("retention", spec.getRetention());
    }
    BackupRequestParams params = BackupMapper.toBackupRequestParams(cUUID, spec);
    // The task creates the backup with this UUID, so that the response can name it.
    params.newBackupUUID = UUID.randomUUID();
    UUID taskUUID = backupHelper.createBackupTask(cUUID, params);
    return new YBATask().taskUuid(taskUUID).resourceUuid(params.newBackupUUID);
  }

  private static void checkBaseBackup(UUID cUUID, BackupCreateSpec spec) {
    Backup base = getListedOrNotFound(cUUID, spec.getBaseBackupUuid());
    if (base.isIncrementalBackup()
        || !base.getUniverseUUID().equals(spec.getUniverseUuid())
        || !base.getStorageConfigUUID().equals(spec.getStorageConfigUuid())) {
      throw error(
          UNPROCESSABLE_ENTITY,
          BASE_BACKUP_MISMATCH,
          "Backup "
              + base.getBackupUUID()
              + " isn't a full backup of universe "
              + spec.getUniverseUuid()
              + " with storage configuration "
              + spec.getStorageConfigUuid(),
          "base_backup_uuid",
          base.getBackupUUID());
    }
    if (Backup.getLastSuccessfulBackupInChain(cUUID, base.getBackupUUID()) == null) {
      throw error(
          UNPROCESSABLE_ENTITY,
          NO_COMPLETED_BACKUP_IN_CHAIN,
          "The chain of backup " + base.getBackupUUID() + " has no completed backup",
          "base_backup_uuid",
          base.getBackupUUID());
    }
  }

  public YBATask deleteBackup(UUID cUUID, UUID bUUID, @Nullable UUID storageConfigUUID) {
    Customer customer = Customer.getOrNotFound(cUUID);
    Backup backup = getListedOrNotFound(cUUID, bUUID);
    if (backup.getState() == BackupState.Deleted) {
      throw new PlatformServiceException(NOT_FOUND, "Backup " + bUUID + " is deleted");
    }
    if (storageConfigUUID != null) {
      checkStorageConfigOverride(cUUID, backup, storageConfigUUID);
    }
    // A repeated delete gets the task still queueing the backup for deletion, unless it asks for
    // another storage config than that task deletes the files with: the task's override, or else
    // the backup's own, which holds the override of a v1 deleteYb task that carries none (one
    // submitted before v1 passed its override to the task).
    List<TaskInfo> deleting = incompleteDeleteTasks(backup);
    Optional<TaskInfo> queueing =
        deleting.stream().filter(task -> task.getTaskType() == TaskType.DeleteBackupYb).findFirst();
    if (queueing.isPresent()) {
      JsonNode queueingConfig = queueing.get().getTaskParams().get("storageConfigUUID");
      UUID deletingWith =
          queueingConfig == null || queueingConfig.isNull()
              ? backup.getStorageConfigUUID()
              : UUID.fromString(queueingConfig.asText());
      UUID requested =
          storageConfigUUID != null ? storageConfigUUID : backup.getStorageConfigUUID();
      if (!Objects.equals(deletingWith, requested)) {
        throw error(
            CONFLICT,
            BACKUP_DELETING,
            "Task "
                + queueing.get().getUuid()
                + " is deleting backup "
                + bUUID
                + " with another storage configuration",
            "task_uuid",
            queueing.get().getUuid());
      }
      return new YBATask().taskUuid(queueing.get().getUuid()).resourceUuid(bUUID);
    }
    // v1's older delete deletes the one backup itself, without queuing it or its chain, so it
    // isn't a task this request can return.
    Optional<TaskInfo> legacy =
        deleting.stream()
            .filter(
                task ->
                    task.getTaskType() == TaskType.DeleteBackup
                        && bUUID
                            .toString()
                            .equals(task.getTaskParams().path("backupUUID").asText()))
            .findFirst();
    if (legacy.isPresent()) {
      throw error(
          CONFLICT,
          BACKUP_DELETING,
          "Task " + legacy.get().getUuid() + " is deleting backup " + bUUID,
          "task_uuid",
          legacy.get().getUuid());
    }
    if (Backup.DELETION_STATES.contains(backup.getState())) {
      throw error(
          CONFLICT,
          BACKUP_DELETING,
          "Backup " + bUUID + " is already " + backup.getState(),
          "backup_state",
          backup.getState());
    }
    if (backup.getState() == BackupState.InProgress) {
      throw error(
          CONFLICT,
          BACKUP_IN_PROGRESS,
          "Backup " + bUUID + " is being taken",
          "backup_uuid",
          bUUID);
    }
    if (backup.isParentBackup()) {
      List<Backup> running =
          Backup.fetchAllBackupsByBaseBackupUUID(cUUID, bUUID, BackupState.InProgress);
      if (!running.isEmpty()) {
        UUID runningUUID = running.get(0).getBackupUUID();
        throw error(
            CONFLICT,
            BACKUP_IN_PROGRESS,
            "Backup " + runningUUID + " of the chain of " + bUUID + " is being taken",
            "backup_uuid",
            runningUUID);
      }
    } else if (backup.getState() == BackupState.Completed) {
      throw error(
          UNPROCESSABLE_ENTITY,
          INCREMENTAL_BACKUP_NOT_DELETABLE,
          "A completed incremental backup is deleted only with its full backup "
              + backup.getBaseBackupUUID(),
          "base_backup_uuid",
          backup.getBaseBackupUUID());
    }
    if (storageConfigUUID == null
        && CustomerConfig.get(cUUID, backup.getStorageConfigUUID()) == null) {
      throw error(
          UNPROCESSABLE_ENTITY,
          STORAGE_CONFIG_NOT_FOUND,
          "The storage configuration of backup "
              + bUUID
              + " no longer exists; pass storage_config_uuid",
          "storage_config_uuid",
          backup.getStorageConfigUUID());
    }
    UUID taskUUID =
        backupHelper.submitDeleteBackupTask(
            customer,
            backup,
            false /* deleteForcefully */,
            storageConfigUUID,
            backup.getUniverseUUID(),
            null /* taskUserEmail */);
    return new YBATask().taskUuid(taskUUID).resourceUuid(bUUID);
  }

  /** As v1 edit backup checks the storage config it assigns: existing, ACTIVE, of its type. */
  private static void checkStorageConfigOverride(
      UUID cUUID, Backup backup, UUID storageConfigUUID) {
    CustomerConfig override = StorageConfigHandler.getActiveOrThrow(cUUID, storageConfigUUID);
    StorageConfigType backupType = backup.getBackupInfo().storageConfigType;
    if (backupType != null && !backupType.name().equals(override.getName())) {
      throw error(
          UNPROCESSABLE_ENTITY,
          STORAGE_CONFIG_TYPE_MISMATCH,
          "Backup "
              + backup.getBackupUUID()
              + " is stored in "
              + backupType
              + ", not "
              + override.getName(),
          "storage_config_uuid",
          storageConfigUUID);
    }
  }

  /**
   * The incomplete top-level delete tasks of this backup and of the full backup of its chain, from
   * v1, v2 or the backup garbage collector. A DeleteBackupYb task of the full backup queues its
   * chain too; v1's older DeleteBackup deletes only its own backup.
   */
  private static List<TaskInfo> incompleteDeleteTasks(Backup backup) {
    return Stream.of(backup.getBackupUUID(), backup.getBaseBackupUUID())
        .distinct()
        .flatMap(
            uuid ->
                TaskInfo.findIncompleteDeleteBackupTasks(backup.getCustomerUUID(), uuid).stream())
        // A subtask, such as a universe destroy's, has no CustomerTask that the task API knows.
        .filter(task -> task.getParentUuid() == null)
        .collect(Collectors.toList());
  }

  private static PlatformServiceException error(
      int status, String code, String message, String field, Object value) {
    ObjectNode error = Json.newObject();
    error.put("code", code);
    error.put("message", message);
    error.put(field, String.valueOf(value));
    return new PlatformServiceException(status, error);
  }

  public IncrementalBackupPagedResp pageListIncrementalBackups(
      UUID cUUID, UUID bUUID, IncrementalBackupPagedQuerySpec spec) {
    Customer.getOrNotFound(cUUID);
    Backup backup =
        Backup.maybeGet(cUUID, bUUID)
            .orElseThrow(
                () ->
                    new PlatformServiceException(
                        NOT_FOUND, "Cannot find backup " + bUUID + " for customer " + cUUID));
    NormalizedPaginationSpec normalized = HandlerPagingSupport.normalize(spec);
    String order = spec.getDirection() == PaginationSpec.DirectionEnum.ASC ? "asc" : "desc";
    String orderBy = String.format("create_time %s, backup_uuid %s", order, order);
    ExpressionList<Backup> expr =
        Backup.find
            .query()
            .where()
            .eq("customer_uuid", cUUID)
            .eq("base_backup_uuid", backup.getBaseBackupUUID());
    PagedList<Backup> pagedList = HandlerPagingSupport.getPagedList(expr, normalized, orderBy);
    List<Backup> page = pagedList.getList();
    List<BackupResp> resps = BackupUtil.toBackupResps(page);
    Map<UUID, BackupResp> respsByUUID = new HashMap<>();
    for (int i = 0; i < page.size(); i++) {
      respsByUUID.put(page.get(i).getBackupUUID(), resps.get(i));
    }
    boolean maskLocations = BackupUtil.isStorageLocationMasked(cUUID);
    return HandlerPagingSupport.pagedResponse(
        new IncrementalBackupPagedResp(),
        pagedList,
        b -> toV2Backup(respsByUUID.get(b.getBackupUUID()), maskLocations));
  }

  /**
   * Masks the storage locations when the customer's or the user's features hide them, as v1 get
   * masks backupInfo.storageLocation.
   */
  private static api.v2.models.Backup toV2Backup(BackupResp resp, boolean maskLocations) {
    api.v2.models.Backup backup = BackupMapper.INSTANCE.toBackup(resp);
    if (maskLocations) {
      for (BackupKeyspaceTables tables : backup.getSpec().getKeyspaceTables()) {
        if (StringUtils.isNotEmpty(tables.getDefaultLocation())) {
          tables.setDefaultLocation(BackupUtil.MASKED_STORAGE_LOCATION);
        }
        if (tables.getPerRegionLocations() != null) {
          for (BackupRegionLocation region : tables.getPerRegionLocations()) {
            if (StringUtils.isNotEmpty(region.getLocation())) {
              region.setLocation(BackupUtil.MASKED_STORAGE_LOCATION);
            }
          }
        }
      }
    }
    return backup;
  }

  public api.v2.models.Restore getRestore(UUID cUUID, UUID rUUID) {
    Customer.getOrNotFound(cUUID);
    // Not a hidden (xCluster bootstrap) restore, which pageListRestores returns only with
    // show_hidden; the operation's description says so.
    Restore restore =
        Restore.maybeGet(rUUID)
            .filter(r -> cUUID.equals(r.getCustomerUUID()) && !r.isHidden())
            .orElseThrow(
                () ->
                    new PlatformServiceException(
                        NOT_FOUND, "Cannot find restore " + rUUID + " for customer " + cUUID));
    return RestoreMapper.INSTANCE.toRestore(restore);
  }

  public YBATask createRestore(UUID cUUID, RestoreCreateSpec spec) {
    Customer customer = Customer.getOrNotFound(cUUID);
    if (spec.getBackupUuid() == null || spec.getUniverseUuid() == null) {
      throw new PlatformServiceException(BAD_REQUEST, "backup_uuid and universe_uuid are required");
    }
    Map<String, RestoreItemSpec> items = checkRestoreItems(spec.getItems());
    // Each missing reference has its own code, so that clients don't parse the message.
    Backup backup =
        maybeGetListed(cUUID, spec.getBackupUuid())
            .orElseThrow(
                () ->
                    error(
                        NOT_FOUND,
                        BACKUP_NOT_FOUND,
                        "No backup with UUID " + spec.getBackupUuid(),
                        "backup_uuid",
                        spec.getBackupUuid()));
    Universe universe =
        Universe.maybeGet(spec.getUniverseUuid())
            .filter(u -> u.getCustomerId().equals(customer.getId()))
            .orElseThrow(
                () ->
                    error(
                        NOT_FOUND,
                        UNIVERSE_NOT_FOUND,
                        "No universe with UUID " + spec.getUniverseUuid(),
                        "universe_uuid",
                        spec.getUniverseUuid()));
    UUID storageConfigUUID = spec.getStorageConfigUuid();
    if (storageConfigUUID != null) {
      CustomerConfig named = CustomerConfig.get(cUUID, storageConfigUUID);
      if (named == null || named.getType() != ConfigType.STORAGE) {
        throw error(
            NOT_FOUND,
            STORAGE_CONFIG_NOT_FOUND,
            "No storage configuration with UUID " + storageConfigUUID,
            "storage_config_uuid",
            storageConfigUUID);
      }
      checkStorageConfigOverride(cUUID, backup, storageConfigUUID);
    } else {
      storageConfigUUID = backup.getStorageConfigUUID();
      if (CustomerConfig.get(cUUID, storageConfigUUID) == null) {
        throw error(
            UNPROCESSABLE_ENTITY,
            STORAGE_CONFIG_NOT_FOUND,
            "The storage configuration of backup "
                + backup.getBackupUUID()
                + " no longer exists; pass storage_config_uuid",
            "storage_config_uuid",
            storageConfigUUID);
      }
      StorageConfigHandler.getActiveOrThrow(cUUID, storageConfigUUID);
    }
    // The task looks the KMS config up by UUID alone, and skips the universe keys without one.
    if (spec.getKmsConfigUuid() != null
        && KmsConfig.maybeGet(cUUID, spec.getKmsConfigUuid()).isEmpty()) {
      throw error(
          NOT_FOUND,
          KMS_CONFIG_NOT_FOUND,
          "No KMS configuration with UUID " + spec.getKmsConfigUuid(),
          "kms_config_uuid",
          spec.getKmsConfigUuid());
    }
    if (backup.getState() != BackupState.Completed) {
      throw error(
          UNPROCESSABLE_ENTITY,
          BACKUP_NOT_COMPLETED,
          "Backup " + backup.getBackupUUID() + " is " + backup.getState() + ", not Completed",
          "backup_state",
          backup.getState());
    }
    checkUniverseCanRestore(universe, backup, spec);

    BackupTableParams backupInfo = backup.getBackupInfo();
    List<BackupStorageInfo> storageInfos = new ArrayList<>();
    Set<String> backupKeyspaces = new HashSet<>();
    for (BackupTableParams piece : backup.getBackupParamsCollection()) {
      backupKeyspaces.add(piece.getKeyspace());
      RestoreItemSpec item = items.get(piece.getKeyspace());
      if (!items.isEmpty() && item == null) {
        continue;
      }
      BackupStorageInfo storageInfo = new BackupStorageInfo();
      storageInfo.backupType = backupInfo.backupType;
      storageInfo.storageLocation = piece.storageLocation;
      storageInfo.sse = backupInfo.sse;
      storageInfo.keyspace =
          item != null && item.getTargetKeyspace() != null
              ? item.getTargetKeyspace()
              : piece.getKeyspace();
      if (item != null && CollectionUtils.isNotEmpty(item.getTables())) {
        // Only YB-Controller restores YCQL tables selectively; the task's preflight would fail.
        if (backupInfo.backupType != TableType.YQL_TABLE_TYPE
            || backup.getCategory() != BackupCategory.YB_CONTROLLER) {
          throw error(
              UNPROCESSABLE_ENTITY,
              SELECTIVE_RESTORE_UNSUPPORTED,
              "Backup "
                  + backup.getBackupUUID()
                  + " can't be restored for some tables: only a YCQL backup taken with"
                  + " YB-Controller can",
              "keyspace",
              piece.getKeyspace());
        }
        storageInfo.tableNameList = new ArrayList<>(item.getTables());
        storageInfo.selectiveTableRestore = true;
      } else if (backupInfo.backupType == TableType.YQL_TABLE_TYPE
          && CollectionUtils.isNotEmpty(piece.getTableNameList())) {
        // A whole YCQL keyspace with its tables, as the UI sends it: the task's overwrite check of
        // a YCQL keyspace reads them.
        storageInfo.tableNameList = new ArrayList<>(piece.getTableNameList());
      }
      if (item != null && item.getNewOwner() != null) {
        storageInfo.newOwner = item.getNewOwner();
      }
      if (item != null && item.getOldOwner() != null) {
        storageInfo.oldOwner = item.getOldOwner();
      }
      storageInfo.setUseTablespaces(Boolean.TRUE.equals(spec.getUseTablespaces()));
      storageInfo.setUseRoles(Boolean.TRUE.equals(spec.getUseRoles()));
      storageInfos.add(storageInfo);
    }
    for (String keyspace : items.keySet()) {
      if (!backupKeyspaces.contains(keyspace)) {
        throw error(
            UNPROCESSABLE_ENTITY,
            KEYSPACE_NOT_IN_BACKUP,
            "Backup " + backup.getBackupUUID() + " has no keyspace " + keyspace,
            "keyspace",
            keyspace);
      }
    }

    RestoreBackupParams params = new RestoreBackupParams();
    params.customerUUID = cUUID;
    params.setUniverseUUID(universe.getUniverseUUID());
    params.storageConfigUUID = storageConfigUUID;
    params.category = backup.getCategory();
    params.kmsConfigUUID = spec.getKmsConfigUuid();
    params.useTablespaces = Boolean.TRUE.equals(spec.getUseTablespaces());
    params.backupStorageInfoList = storageInfos;
    if (spec.getRestoreToPointInTimeMillis() != null) {
      params.restoreToPointInTimeMillis = spec.getRestoreToPointInTimeMillis();
    }
    params.sourceBackupUUID = backup.getBackupUUID();
    // The preflight subtask, not this request, reads the storage.
    params.validateStorageConfigInTask = true;
    // Picks the restore's UUID, prefixUUID, which the task creates the restore with.
    UUID taskUUID = backupHelper.createRestoreTask(cUUID, params);
    return new YBATask().taskUuid(taskUUID).resourceUuid(params.prefixUUID);
  }

  /** The items by source keyspace; each names its source once, and a target once. */
  private static Map<String, RestoreItemSpec> checkRestoreItems(
      @Nullable List<RestoreItemSpec> items) {
    Map<String, RestoreItemSpec> bySource = new HashMap<>();
    Set<String> targets = new HashSet<>();
    if (items == null) {
      return bySource;
    }
    for (RestoreItemSpec item : items) {
      String source = item.getSourceKeyspace();
      if (StringUtils.isBlank(source)) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Each items entry needs its source_keyspace");
      }
      if (bySource.put(source, item) != null) {
        throw new PlatformServiceException(BAD_REQUEST, "Keyspace " + source + " is listed twice");
      }
      String target = item.getTargetKeyspace() != null ? item.getTargetKeyspace() : source;
      if (StringUtils.isBlank(target) || !targets.add(target)) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Two items entries restore to keyspace " + target);
      }
      // Both go into the regular expression that rewrites the owners in the dump.
      for (String owner : Arrays.asList(item.getNewOwner(), item.getOldOwner())) {
        if (owner != null && !Pattern.matches(BackupHelper.VALID_OWNER_REGEX, owner)) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Owner " + owner + " isn't a valid role name");
        }
      }
    }
    return bySource;
  }

  private static void checkUniverseCanRestore(
      Universe universe, Backup backup, RestoreCreateSpec spec) {
    UUID universeUUID = universe.getUniverseUUID();
    if (universe.getUniverseDetails().updateInProgress) {
      throw error(
          CONFLICT,
          UNIVERSE_LOCKED,
          "A task holds universe " + universeUUID,
          "universe_uuid",
          universeUUID);
    }
    if (!SoftwareUpgradeState.Ready.equals(universe.getUniverseDetails().softwareUpgradeState)) {
      throw error(
          CONFLICT,
          UPGRADE_IN_PROGRESS,
          "The software upgrade of universe " + universeUUID + " isn't finished",
          "universe_uuid",
          universeUUID);
    }
    TableType backupType = backup.getBackupInfo().backupType;
    UserIntent intent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
    if ((backupType == TableType.PGSQL_TABLE_TYPE && !intent.enableYSQL)
        || (backupType == TableType.YQL_TABLE_TYPE && !intent.enableYCQL)) {
      throw error(
          UNPROCESSABLE_ENTITY,
          BACKUP_TYPE_DISABLED,
          "Universe " + universeUUID + " has the API of backup type " + backupType + " off",
          "universe_uuid",
          universeUUID);
    }
    if (backup.getCategory() == BackupCategory.YB_CONTROLLER && !universe.isYbcEnabled()) {
      throw error(
          UNPROCESSABLE_ENTITY,
          YBC_REQUIRED,
          "Backup "
              + backup.getBackupUUID()
              + " needs YB-Controller, which universe "
              + universeUUID
              + " doesn't have",
          "universe_uuid",
          universeUUID);
    }
    if (spec.getRestoreToPointInTimeMillis() != null
        && !backup.getBackupInfo().isPointInTimeRestoreEnabled()) {
      throw error(
          UNPROCESSABLE_ENTITY,
          POINT_IN_TIME_NOT_ENABLED,
          "Backup " + backup.getBackupUUID() + " wasn't taken with point_in_time_restore",
          "backup_uuid",
          backup.getBackupUUID());
    }
  }

  public RestorePagedResp pageListRestores(UUID cUUID, RestorePagedQuerySpec spec) {
    Customer.getOrNotFound(cUUID);
    RestorePagedResponse response = pagedListRestores(toPagedQuery(cUUID, spec));
    return HandlerPagingSupport.pagedResponse(
        new RestorePagedResp(), response, RestoreMapper.INSTANCE::toRestore);
  }

  public RestorePagedResponse pagedListRestores(RestorePagedQuery pagedQuery) {
    if (pagedQuery.getSortBy() == null) {
      pagedQuery.setSortBy(Restore.SortBy.createTime);
      pagedQuery.setDirection(SortDirection.DESC);
    }

    Query<Restore> query = Restore.createQueryByFilter(pagedQuery.getFilter()).query();
    return performPagedQuery(query, pagedQuery, RestorePagedResponse.class);
  }

  public RestoreKeyspacePagedResp pageListRestoreKeyspaces(
      UUID cUUID, UUID rUUID, RestoreKeyspacePagedQuerySpec spec) {
    Customer.getOrNotFound(cUUID);
    Restore restore =
        Restore.maybeGet(rUUID)
            .filter(r -> cUUID.equals(r.getCustomerUUID()))
            .orElseThrow(
                () ->
                    new PlatformServiceException(
                        NOT_FOUND, "Cannot find restore " + rUUID + " for customer " + cUUID));
    NormalizedPaginationSpec normalized = HandlerPagingSupport.normalize(spec);
    String order = spec.getDirection() == PaginationSpec.DirectionEnum.ASC ? "asc" : "desc";
    String orderBy = String.format("create_time %s, uuid %s", order, order);
    ExpressionList<RestoreKeyspace> expr =
        RestoreKeyspace.find.query().where().eq("restore_uuid", restore.getRestoreUUID());
    PagedList<RestoreKeyspace> pagedList =
        HandlerPagingSupport.getPagedList(expr, normalized, orderBy);
    return HandlerPagingSupport.pagedResponse(
        new RestoreKeyspacePagedResp(), pagedList, RestoreMapper.INSTANCE::toRestoreKeyspaceInfo);
  }

  private static RestorePagedQuery toPagedQuery(UUID cUUID, RestorePagedQuerySpec spec) {
    com.yugabyte.yw.forms.filters.RestoreApiFilter apiFilter = toFormsFilter(spec.getFilter());
    RestoreFilter.RestoreFilterBuilder filter =
        apiFilter.toFilter().toBuilder().customerUUID(cUUID);
    // Not in the forms filter, which is also v1's request body.
    RestoreApiFilter v2Filter = spec.getFilter();
    if (v2Filter != null && CollectionUtils.isNotEmpty(v2Filter.getTaskUuidList())) {
      filter.taskUUIDList(Set.copyOf(v2Filter.getTaskUuidList()));
    }
    if (v2Filter != null && CollectionUtils.isNotEmpty(v2Filter.getBackupUuidList())) {
      filter.backupUUIDList(Set.copyOf(v2Filter.getBackupUuidList()));
    }
    return HandlerPagingSupport.toPagedQuery(
        spec, new RestorePagedQuery(), Restore.SortBy.createTime, filter.build());
  }

  private static com.yugabyte.yw.forms.filters.RestoreApiFilter toFormsFilter(
      RestoreApiFilter filter) {
    com.yugabyte.yw.forms.filters.RestoreApiFilter formsFilter =
        new com.yugabyte.yw.forms.filters.RestoreApiFilter();

    if (filter == null) {
      return formsFilter;
    }

    if (filter.getDateRangeStart() != null) {
      formsFilter.setDateRangeStart(toDate(filter.getDateRangeStart()));
    }

    if (filter.getDateRangeEnd() != null) {
      formsFilter.setDateRangeEnd(toDate(filter.getDateRangeEnd()));
    }

    if (CollectionUtils.isNotEmpty(filter.getStates())) {
      Set<Restore.State> states =
          filter.getStates().stream()
              .map(s -> Restore.State.valueOf(s.toString()))
              .collect(Collectors.toSet());
      formsFilter.setStates(states);
    }

    if (CollectionUtils.isNotEmpty(filter.getUniverseNameList())) {
      formsFilter.setUniverseNameList(Set.copyOf(filter.getUniverseNameList()));
    }

    if (CollectionUtils.isNotEmpty(filter.getSourceUniverseNameList())) {
      formsFilter.setSourceUniverseNameList(Set.copyOf(filter.getSourceUniverseNameList()));
    }

    if (CollectionUtils.isNotEmpty(filter.getStorageConfigUuidList())) {
      formsFilter.setStorageConfigUUIDList(Set.copyOf(filter.getStorageConfigUuidList()));
    }

    if (CollectionUtils.isNotEmpty(filter.getUniverseUuidList())) {
      formsFilter.setUniverseUUIDList(Set.copyOf(filter.getUniverseUuidList()));
    }

    if (CollectionUtils.isNotEmpty(filter.getRestoreUuidList())) {
      formsFilter.setRestoreUUIDList(Set.copyOf(filter.getRestoreUuidList()));
    }

    if (Boolean.TRUE.equals(filter.getOnlyShowDeletedSourceUniverses())) {
      formsFilter.setOnlyShowDeletedSourceUniverses(true);
    }

    if (Boolean.TRUE.equals(filter.getShowHidden())) {
      formsFilter.setShowHidden(true);
    }

    return formsFilter;
  }

  private static BackupPagedQuery toPagedQuery(UUID cUUID, BackupPagedQuerySpec spec) {
    com.yugabyte.yw.forms.filters.BackupApiFilter apiFilter = toFormsFilter(spec.getFilter());
    BackupFilter.BackupFilterBuilder filter = apiFilter.toFilter().toBuilder().customerUUID(cUUID);
    // Not in the forms filter, which is also v1's request body.
    if (spec.getFilter() != null
        && CollectionUtils.isNotEmpty(spec.getFilter().getTaskUuidList())) {
      filter.taskUUIDList(Set.copyOf(spec.getFilter().getTaskUuidList()));
    }
    return HandlerPagingSupport.toPagedQuery(
        spec, new BackupPagedQuery(), Backup.SortBy.createTime, filter.build());
  }

  private static com.yugabyte.yw.forms.filters.BackupApiFilter toFormsFilter(
      BackupApiFilter filter) {
    com.yugabyte.yw.forms.filters.BackupApiFilter formsFilter =
        new com.yugabyte.yw.forms.filters.BackupApiFilter();

    if (filter == null) {
      return formsFilter;
    }

    if (filter.getDateRangeStart() != null) {
      formsFilter.setDateRangeStart(toDate(filter.getDateRangeStart()));
    }

    if (filter.getDateRangeEnd() != null) {
      formsFilter.setDateRangeEnd(toDate(filter.getDateRangeEnd()));
    }

    if (CollectionUtils.isNotEmpty(filter.getStates())) {
      Set<BackupState> states =
          filter.getStates().stream()
              .map(s -> BackupState.valueOf(s.toString()))
              .collect(Collectors.toSet());
      formsFilter.setStates(states);
    }

    if (CollectionUtils.isNotEmpty(filter.getKeyspaceList())) {
      formsFilter.setKeyspaceList(Set.copyOf(filter.getKeyspaceList()));
    }

    if (CollectionUtils.isNotEmpty(filter.getUniverseNameList())) {
      formsFilter.setUniverseNameList(Set.copyOf(filter.getUniverseNameList()));
    }

    if (CollectionUtils.isNotEmpty(filter.getStorageConfigUuidList())) {
      formsFilter.setStorageConfigUUIDList(Set.copyOf(filter.getStorageConfigUuidList()));
    }

    if (CollectionUtils.isNotEmpty(filter.getScheduleUuidList())) {
      formsFilter.setScheduleUUIDList(Set.copyOf(filter.getScheduleUuidList()));
    }

    if (CollectionUtils.isNotEmpty(filter.getUniverseUuidList())) {
      formsFilter.setUniverseUUIDList(Set.copyOf(filter.getUniverseUuidList()));
    }

    if (CollectionUtils.isNotEmpty(filter.getBackupUuidList())) {
      formsFilter.setBackupUUIDList(Set.copyOf(filter.getBackupUuidList()));
    }

    if (Boolean.TRUE.equals(filter.getOnlyShowDeletedUniverses())) {
      formsFilter.setOnlyShowDeletedUniverses(true);
    }

    if (Boolean.TRUE.equals(filter.getOnlyShowDeletedConfigs())) {
      formsFilter.setOnlyShowDeletedConfigs(true);
    }

    if (Boolean.TRUE.equals(filter.getShowHidden())) {
      formsFilter.setShowHidden(true);
    }

    return formsFilter;
  }

  private static Date toDate(OffsetDateTime value) {
    return Date.from(value.toInstant());
  }
}
