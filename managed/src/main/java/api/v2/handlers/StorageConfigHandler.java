// Copyright (c) YugabyteDB, Inc.

package api.v2.handlers;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.NOT_FOUND;
import static play.mvc.Http.Status.PRECONDITION_FAILED;

import api.v2.mappers.StorageConfigMapper;
import api.v2.models.AzureCredentials;
import api.v2.models.AzureRegionLocation;
import api.v2.models.AzureSasTokenCredentials;
import api.v2.models.AzureStorageSpec;
import api.v2.models.GcsServiceAccountKeyCredentials;
import api.v2.models.GcsStorageSpec;
import api.v2.models.NfsRegionLocation;
import api.v2.models.NfsStorageSpec;
import api.v2.models.OciIamCredentials;
import api.v2.models.OciRegionLocation;
import api.v2.models.OciS3CompatibleCredentials;
import api.v2.models.OciStorageSpec;
import api.v2.models.S3AccessKeyCredentials;
import api.v2.models.S3RegionLocation;
import api.v2.models.S3StorageSpec;
import api.v2.models.StorageConfig;
import api.v2.models.StorageConfigApiFilter;
import api.v2.models.StorageConfigPagedQuerySpec;
import api.v2.models.StorageConfigPagedResp;
import api.v2.models.StorageConfigSpec;
import api.v2.models.StorageConfigUsage;
import api.v2.models.StorageSpec;
import api.v2.models.YBATask;
import api.v2.utils.NormalizedPaginationSpec;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.tasks.DeleteStorageConfig;
import com.yugabyte.yw.commissioner.tasks.EditStorageConfig;
import com.yugabyte.yw.commissioner.tasks.ValidateStorageConfig;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.customer.config.UnsavedStorageConfigs;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.configs.CustomerConfig.ConfigState;
import com.yugabyte.yw.models.configs.CustomerConfig.ConfigType;
import com.yugabyte.yw.models.configs.data.CustomerConfigData;
import com.yugabyte.yw.models.configs.data.CustomerConfigStorageGCSData;
import com.yugabyte.yw.models.configs.data.CustomerConfigStorageS3Data;
import com.yugabyte.yw.models.helpers.CustomerConfigConsts;
import com.yugabyte.yw.models.helpers.CustomerConfigValidator;
import com.yugabyte.yw.models.helpers.TaskType;
import io.ebean.DuplicateKeyException;
import io.ebean.ExpressionList;
import io.ebean.PagedList;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.function.Function;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

/**
 * v2 storage configs: typed specs over the v1 {@link CustomerConfig} of type STORAGE.
 *
 * <p>Create and validate run on the request only the checks that need no storage, and return a
 * {@link ValidateStorageConfig} task that runs the storage validators, which block on cloud SDK
 * calls. Create saves the config in state Validating, which the task makes Active, or deletes the
 * config when the check fails. Validate saves nothing: the task gets the config in memory, through
 * {@link UnsavedStorageConfigs}.
 *
 * <p>Status codes, unlike v1: 400 for an invalid spec, 409 with a code and the existing config's
 * UUID for a name conflict (also when the DB unique constraint catches a concurrent create), and
 * 404 for a missing config. A failed storage check fails the task, with the error code in its
 * message.
 */
@Slf4j
@Singleton
public class StorageConfigHandler {

  public static final String NAME_CONFLICT = "STORAGE_CONFIG_NAME_CONFLICT";
  public static final String NOT_ACTIVE = "STORAGE_CONFIG_NOT_ACTIVE";
  public static final String EDIT_IN_PROGRESS = "STORAGE_CONFIG_EDIT_IN_PROGRESS";
  public static final String REVISION_MISMATCH = "STORAGE_CONFIG_REVISION_MISMATCH";
  public static final String CONFIG_INVALID = StorageValidationErrors.CONFIG_INVALID;
  public static final String VALIDATION_FAILED = StorageValidationErrors.VALIDATION_FAILED;
  public static final String PROVIDER_UNAVAILABLE = StorageValidationErrors.PROVIDER_UNAVAILABLE;

  // Matches no config, for an in_use filter that nothing satisfies.
  private static final UUID NO_CONFIG = new UUID(0, 0);

  private final CustomerConfigValidator configValidator;
  private final Commissioner commissioner;
  private final UnsavedStorageConfigs unsavedConfigs;
  private final RuntimeConfGetter confGetter;

  @Inject
  public StorageConfigHandler(
      CustomerConfigValidator configValidator,
      Commissioner commissioner,
      UnsavedStorageConfigs unsavedConfigs,
      RuntimeConfGetter confGetter) {
    this.configValidator = configValidator;
    this.commissioner = commissioner;
    this.unsavedConfigs = unsavedConfigs;
    this.confGetter = confGetter;
  }

  public YBATask createStorageConfig(UUID cUUID, StorageConfigSpec spec) {
    Customer customer = Customer.getOrNotFound(cUUID);
    CustomerConfig config = validate(cUUID, spec);
    config.generateUUID();
    config.setState(ConfigState.Validating);
    try {
      config.save();
    } catch (DuplicateKeyException e) {
      // A concurrent request created a config with the same name after the check in validate.
      throw nameConflict(cUUID, config.getConfigName());
    }
    ValidateStorageConfig.Params params = new ValidateStorageConfig.Params();
    params.customerUUID = cUUID;
    params.configUUID = config.getConfigUUID();
    UUID taskUUID;
    try {
      taskUUID = commissioner.submit(TaskType.ValidateStorageConfig, params);
    } catch (RuntimeException e) {
      // No task will make it Active.
      config.delete();
      throw e;
    }
    log.info(
        "Submitted task {} to check the storage of config {}", taskUUID, config.getConfigUUID());
    CustomerTask.create(
        customer,
        config.getConfigUUID(),
        taskUUID,
        CustomerTask.TargetType.CustomerConfiguration,
        CustomerTask.TaskType.Create,
        config.getConfigName());
    return new YBATask().taskUuid(taskUUID).resourceUuid(config.getConfigUUID());
  }

  public YBATask validateStorageConfig(UUID cUUID, StorageConfigSpec spec) {
    Customer customer = Customer.getOrNotFound(cUUID);
    CustomerConfig config = validate(cUUID, spec);
    // Kept in memory for the task: the task params are stored unencrypted, the secrets aren't.
    UUID key = unsavedConfigs.put(config);
    ValidateStorageConfig.Params params = new ValidateStorageConfig.Params();
    params.customerUUID = cUUID;
    params.configUUID = key;
    params.dryRun = true;
    UUID taskUUID;
    try {
      taskUUID = commissioner.submit(TaskType.ValidateStorageConfig, params);
    } catch (RuntimeException e) {
      unsavedConfigs.remove(key);
      throw e;
    }
    CustomerTask.create(
        customer,
        key,
        taskUUID,
        CustomerTask.TargetType.CustomerConfiguration,
        CustomerTask.TaskType.Validate,
        config.getConfigName());
    return new YBATask().taskUuid(taskUUID);
  }

  /**
   * Edits a storage config through a task, which checks the edited config and applies it; the
   * stored config stays as it is until then. See the editStorageConfig operation for the contract.
   */
  public YBATask editStorageConfig(
      UUID cUUID, UUID scUUID, StorageConfigSpec spec, @Nullable String ifMatch) {
    Customer customer = Customer.getOrNotFound(cUUID);
    CustomerConfig stored = CustomerConfig.get(cUUID, scUUID);
    if (stored == null || stored.getType() != ConfigType.STORAGE) {
      throw new PlatformServiceException(NOT_FOUND, "No storage config with UUID " + scUUID);
    }
    if (!stored.isActive()) {
      throw notActive(stored, "edited");
    }
    if (ifMatch != null
        && confGetter.getGlobalConf(GlobalConfKeys.conditionalGetEnabled)
        && !StorageConfigRevisionProvider.matchesIfMatch(ifMatch, stored)) {
      ObjectNode error = Json.newObject();
      error.put("code", REVISION_MISMATCH);
      error.put(
          "message",
          String.format(
              "Storage config %s changed since the ETag in If-Match; get it and edit it again",
              scUUID));
      throw new PlatformServiceException(PRECONDITION_FAILED, error);
    }
    checkNoEditInProgress(scUUID);
    CustomerConfig edited = validateEdit(cUUID, stored, spec);
    // Kept in memory for the task: the task params are stored unencrypted, the secrets aren't.
    UUID key = unsavedConfigs.put(edited);
    EditStorageConfig.Params params = new EditStorageConfig.Params();
    params.customerUUID = cUUID;
    params.configUUID = scUUID;
    params.editKey = key;
    params.revision = stored.getUpdateTime().getTime();
    UUID taskUUID;
    try {
      taskUUID = commissioner.submit(TaskType.EditStorageConfig, params);
    } catch (RuntimeException e) {
      unsavedConfigs.remove(key);
      throw e;
    }
    log.info("Submitted task {} to edit storage config {}", taskUUID, scUUID);
    CustomerTask.create(
        customer,
        scUUID,
        taskUUID,
        CustomerTask.TargetType.CustomerConfiguration,
        CustomerTask.TaskType.Edit,
        edited.getConfigName());
    return new YBATask().taskUuid(taskUUID).resourceUuid(scUUID);
  }

  public YBATask deleteStorageConfig(UUID cUUID, UUID scUUID, boolean deleteBackups) {
    Customer customer = Customer.getOrNotFound(cUUID);
    CustomerConfig stored = CustomerConfig.get(cUUID, scUUID);
    if (stored == null || stored.getType() != ConfigType.STORAGE) {
      throw new PlatformServiceException(NOT_FOUND, "No storage config with UUID " + scUUID);
    }
    // A repeated delete gets the task of the delete that queued the config, or is deleting it.
    if (stored.getState() == ConfigState.QueuedForDeletion || deleteInProgress(scUUID)) {
      Optional<CustomerTask> earlier =
          CustomerTask.maybeGetByTargetUUIDTaskTypeTargetType(
              cUUID,
              scUUID,
              CustomerTask.TaskType.Delete,
              CustomerTask.TargetType.CustomerConfiguration);
      if (earlier.isPresent()) {
        return new YBATask().taskUuid(earlier.get().getTaskUUID()).resourceUuid(scUUID);
      }
    }
    if (!stored.isActive()) {
      throw notActive(stored, "deleted");
    }
    checkNoEditInProgress(scUUID);
    ObjectNode inUse = StorageConfigDeletion.inUseError(cUUID, scUUID, deleteBackups);
    if (inUse != null) {
      throw new PlatformServiceException(CONFLICT, inUse);
    }
    DeleteStorageConfig.Params params = new DeleteStorageConfig.Params();
    params.customerUUID = cUUID;
    params.configUUID = scUUID;
    params.deleteBackups = deleteBackups;
    UUID taskUUID = commissioner.submit(TaskType.DeleteStorageConfig, params);
    log.info(
        "Submitted task {} to delete storage config {} (delete_backups={})",
        taskUUID,
        scUUID,
        deleteBackups);
    CustomerTask.create(
        customer,
        scUUID,
        taskUUID,
        CustomerTask.TargetType.CustomerConfiguration,
        CustomerTask.TaskType.Delete,
        stored.getConfigName());
    return new YBATask().taskUuid(taskUUID).resourceUuid(scUUID);
  }

  private static boolean deleteInProgress(UUID scUUID) {
    return CustomerTask.findIncompleteByTargetUUID(scUUID).stream()
        .anyMatch(task -> task.getType() == CustomerTask.TaskType.Delete);
  }

  /**
   * The customer's storage config that a backup or a schedule is about to use: 404 when there is
   * none, 409 NOT_ACTIVE while it is validated or deleted.
   */
  public static CustomerConfig getActiveOrThrow(UUID cUUID, UUID configUUID) {
    CustomerConfig config = CustomerConfig.get(cUUID, configUUID);
    if (config == null || config.getType() != ConfigType.STORAGE) {
      throw new PlatformServiceException(
          NOT_FOUND, "No storage configuration with UUID " + configUUID);
    }
    if (!config.isActive()) {
      ObjectNode error = Json.newObject();
      error.put("code", NOT_ACTIVE);
      error.put(
          "message",
          String.format(
              "Storage configuration %s is %s, not ACTIVE",
              configUUID, StorageConfigMapper.INSTANCE.toStorageConfigInfo(config).getState()));
      error.put("storage_config_uuid", configUUID.toString());
      throw new PlatformServiceException(CONFLICT, error);
    }
    return config;
  }

  private static PlatformServiceException notActive(CustomerConfig stored, String verb) {
    ObjectNode error = Json.newObject();
    error.put("code", NOT_ACTIVE);
    error.put(
        "message",
        String.format(
            "Storage config %s is %s and can't be %s",
            stored.getConfigUUID(), stored.getState(), verb));
    error.put(
        "storage_config_state",
        StorageConfigMapper.INSTANCE.toStorageConfigInfo(stored).getState().toString());
    return new PlatformServiceException(CONFLICT, error);
  }

  public StorageConfig getStorageConfig(UUID cUUID, UUID scUUID) {
    CustomerConfig config = CustomerConfig.get(cUUID, scUUID);
    if (config == null || config.getType() != ConfigType.STORAGE) {
      throw new PlatformServiceException(NOT_FOUND, "No storage config with UUID " + scUUID);
    }
    StorageConfig storageConfig = StorageConfigMapper.INSTANCE.toStorageConfig(config);
    storageConfig.getInfo().usage(StorageConfigUsages.of(cUUID, List.of(scUUID)).get(scUUID));
    return storageConfig;
  }

  public StorageConfigPagedResp pageListStorageConfigs(
      UUID cUUID, StorageConfigPagedQuerySpec query) {
    NormalizedPaginationSpec paging = HandlerPagingSupport.normalize(query);
    ExpressionList<CustomerConfig> where =
        CustomerConfig.find
            .query()
            .where()
            .eq("customer_uuid", cUUID)
            .eq("type", ConfigType.STORAGE);
    StorageConfigApiFilter filter = query.getFilter();
    if (filter != null) {
      if (filter.getStorageTypes() != null && !filter.getStorageTypes().isEmpty()) {
        where.in(
            "name",
            filter.getStorageTypes().stream()
                .map(StorageConfigMapper::toV1Subtype)
                .collect(Collectors.toList()));
      }
      if (filter.getName() != null) {
        where.eq("config_name", filter.getName().trim());
      }
      if (filter.getStates() != null && !filter.getStates().isEmpty()) {
        where.in(
            "state",
            filter.getStates().stream()
                .map(StorageConfigMapper::toV1State)
                .collect(Collectors.toList()));
      }
      if (filter.getInUse() != null) {
        // Configs are few per customer, so the in_use filter runs on the candidates the other
        // filters leave (see StorageConfigUsages for how each kind of use is looked up).
        List<UUID> candidates =
            where.query().copy().select("configUUID").findIds().stream()
                .map(UUID.class::cast)
                .collect(Collectors.toList());
        Set<UUID> inUse = StorageConfigUsages.inUse(cUUID, candidates);
        if (filter.getInUse()) {
          where.in("configUUID", inUse.isEmpty() ? Set.of(NO_CONFIG) : inUse);
        } else if (!inUse.isEmpty()) {
          where.notIn("configUUID", inUse);
        }
      }
    }
    PagedList<CustomerConfig> page =
        HandlerPagingSupport.getPagedList(
            where,
            paging,
            String.format("lower(config_name) %s, config_uuid %s", paging.order(), paging.order()));
    Map<UUID, StorageConfigUsage> usages =
        StorageConfigUsages.of(
            cUUID,
            page.getList().stream()
                .map(CustomerConfig::getConfigUUID)
                .collect(Collectors.toList()));
    return HandlerPagingSupport.pagedResponse(
        new StorageConfigPagedResp(),
        page,
        config -> {
          StorageConfig storageConfig = StorageConfigMapper.INSTANCE.toStorageConfig(config);
          storageConfig.getInfo().usage(usages.get(config.getConfigUUID()));
          return storageConfig;
        });
  }

  /**
   * Runs the checks of a create that need no storage and returns the v1 config to save. The storage
   * validators run in the task.
   */
  private CustomerConfig validate(UUID cUUID, StorageConfigSpec spec) {
    checkSpec(spec.getStorage());
    // Stored trimmed, as v1 does; the schema's minLength applies before trimming.
    String name = spec.getName().trim();
    if (name.isEmpty()) {
      throw badRequest("name must not be blank");
    }
    if (CustomerConfig.get(cUUID, name) != null) {
      throw nameConflict(cUUID, name);
    }
    CustomerConfig config = StorageConfigMapper.INSTANCE.toV1CustomerConfig(cUUID, spec);
    // Field constraints of the v1 data that the v2 schema doesn't express, such as the maximum
    // length of a backup location: 400.
    try {
      configValidator.validateConfigData(config);
    } catch (PlatformServiceException e) {
      throw StorageValidationErrors.toV2Error(e);
    }
    return config;
  }

  /**
   * Runs the checks of an edit that need no storage and returns the edited v1 config, not saved:
   * the stored config with the spec's name and data, its left-out secrets kept from the stored one.
   */
  private CustomerConfig validateEdit(UUID cUUID, CustomerConfig stored, StorageConfigSpec spec) {
    StorageSpec storage = spec.getStorage();
    if (!v1Subtype(storage).equals(stored.getName())) {
      throw badRequest(
          "storage.storage_type can't change: the configuration is " + stored.getName());
    }
    // Null when the stored data no longer parses: the edit then keeps nothing from it, so the
    // client
    // must send the secrets, and the task runs the storage check.
    CustomerConfigData storedData = storedDataOrNull(stored);
    if (storedData != null) {
      StorageConfigSecrets.keepStored(storage, storedData);
    }
    checkSpec(storage);
    String name = spec.getName().trim();
    if (name.isEmpty()) {
      throw badRequest("name must not be blank");
    }
    CustomerConfig named = CustomerConfig.get(cUUID, name);
    if (named != null && !named.getConfigUUID().equals(stored.getConfigUUID())) {
      throw nameConflict(cUUID, name);
    }
    CustomerConfig edited = StorageConfigMapper.INSTANCE.toV1CustomerConfig(cUUID, spec);
    edited.setConfigUUID(stored.getConfigUUID());
    // Backups and schedules refer to their files under it.
    if (!StringUtils.equals(backupLocation(edited), backupLocation(stored))) {
      throw badRequest("storage.backup_location can't change");
    }
    if (storedData != null) {
      keepWhatTheSpecCantExpress(edited, storedData);
    }
    edited.setConfigName(name);
    try {
      configValidator.validateConfigData(edited);
    } catch (PlatformServiceException e) {
      throw StorageValidationErrors.toV2Error(e);
    }
    return edited;
  }

  private static String v1Subtype(StorageSpec storage) {
    if (storage instanceof S3StorageSpec) {
      return CustomerConfigConsts.NAME_S3;
    } else if (storage instanceof GcsStorageSpec) {
      return CustomerConfigConsts.NAME_GCS;
    } else if (storage instanceof AzureStorageSpec) {
      return CustomerConfigConsts.NAME_AZURE;
    } else if (storage instanceof NfsStorageSpec) {
      return CustomerConfigConsts.NAME_NFS;
    } else if (storage instanceof OciStorageSpec) {
      return CustomerConfigConsts.NAME_OCI;
    }
    throw new IllegalArgumentException("Unknown storage spec: " + storage.getClass());
  }

  /**
   * Keeps what the stored config has that the v2 spec can't express, which the edited data, built
   * from the spec, would otherwise drop or rewrite:
   *
   * <ul>
   *   <li>the S3 proxy (deprecated, but still used by YBC and YBA's STS calls);
   *   <li>for an S3 config federated both before and after the edit, the access keys, IAM flag and
   *       IAM settings that v1 lets it keep: the keys are YBA's own credential where it doesn't
   *       federate, e.g. after an HA promotion;
   *   <li>the GCS external account config and IMDSv2 flag;
   *   <li>for a GCS config on IAM both before and after the edit, the service account key that v1
   *       lets a config saved with both keep.
   * </ul>
   */
  private static void keepWhatTheSpecCantExpress(
      CustomerConfig edited, CustomerConfigData storedData) {
    CustomerConfigData editedData = edited.getDataObject();
    if (editedData instanceof CustomerConfigStorageS3Data
        && storedData instanceof CustomerConfigStorageS3Data) {
      CustomerConfigStorageS3Data s3 = (CustomerConfigStorageS3Data) editedData;
      CustomerConfigStorageS3Data storedS3 = (CustomerConfigStorageS3Data) storedData;
      s3.proxySetting = storedS3.proxySetting;
      if (s3.useCrossCloudFederation && storedS3.useCrossCloudFederation) {
        s3.awsAccessKeyId = storedS3.awsAccessKeyId;
        s3.awsSecretAccessKey = storedS3.awsSecretAccessKey;
        s3.isIAMInstanceProfile = storedS3.isIAMInstanceProfile;
        s3.iamConfig = storedS3.iamConfig;
      }
    } else if (editedData instanceof CustomerConfigStorageGCSData
        && storedData instanceof CustomerConfigStorageGCSData) {
      CustomerConfigStorageGCSData gcs = (CustomerConfigStorageGCSData) editedData;
      CustomerConfigStorageGCSData storedGcs = (CustomerConfigStorageGCSData) storedData;
      gcs.externalAccountConfig = storedGcs.externalAccountConfig;
      gcs.useImdsv2 = storedGcs.useImdsv2;
      if (gcs.useGcpIam && storedGcs.useGcpIam && gcs.gcsCredentialsJson == null) {
        gcs.gcsCredentialsJson = storedGcs.gcsCredentialsJson;
      }
    } else {
      return;
    }
    edited.setData((ObjectNode) StorageConfigMapper.DATA_MAPPER.valueToTree(editedData));
  }

  /** The stored data, or null if it no longer parses (a field whose type changed since). */
  @Nullable
  private static CustomerConfigData storedDataOrNull(CustomerConfig stored) {
    try {
      return stored.getDataObjectLenient();
    } catch (RuntimeException e) {
      log.warn(
          "Editing storage config {} as a new config: its stored data doesn't parse: {}",
          stored.getConfigUUID(),
          e.getMessage());
      return null;
    }
  }

  private static String backupLocation(CustomerConfig config) {
    return config.getData().path(CustomerConfigConsts.BACKUP_LOCATION_FIELDNAME).asText(null);
  }

  /**
   * Refuses an edit while the task of an earlier one runs, so that clients don't race each other.
   * It doesn't exclude anything: two concurrent requests can both pass it, and an earlier edit that
   * fails doesn't block a later one. What prevents a lost update is the task's check that the
   * config is unchanged since the request.
   */
  private static void checkNoEditInProgress(UUID scUUID) {
    for (CustomerTask task : CustomerTask.findIncompleteByTargetUUID(scUUID)) {
      if (task.getType() == CustomerTask.TaskType.Edit) {
        ObjectNode error = Json.newObject();
        error.put("code", EDIT_IN_PROGRESS);
        error.put(
            "message",
            String.format(
                "Storage config %s is being edited by task %s; try again once it finishes",
                scUUID, task.getTaskUUID()));
        error.put("task_uuid", task.getTaskUUID().toString());
        throw new PlatformServiceException(CONFLICT, error);
      }
    }
  }

  /**
   * Checks what the schema can't: the secrets the credentials need (they aren't required in the
   * schema, because responses leave them out), and region locations.
   */
  private static void checkSpec(StorageSpec storage) {
    if (storage instanceof S3StorageSpec) {
      S3StorageSpec s3 = (S3StorageSpec) storage;
      if (s3.getCredentials() instanceof S3AccessKeyCredentials) {
        S3AccessKeyCredentials keys = (S3AccessKeyCredentials) s3.getCredentials();
        requireSecret(keys.getAccessKeyId(), "storage.credentials.access_key_id");
        requireSecret(keys.getSecretAccessKey(), "storage.credentials.secret_access_key");
      }
      checkRegions(s3.getRegionLocations(), S3RegionLocation::getRegion);
    } else if (storage instanceof GcsStorageSpec) {
      GcsStorageSpec gcs = (GcsStorageSpec) storage;
      if (gcs.getCredentials() instanceof GcsServiceAccountKeyCredentials) {
        GcsServiceAccountKeyCredentials key =
            (GcsServiceAccountKeyCredentials) gcs.getCredentials();
        requireSecret(key.getCredentialsJson(), "storage.credentials.credentials_json");
      }
      checkRegions(gcs.getRegionLocations(), r -> r.getRegion());
    } else if (storage instanceof AzureStorageSpec) {
      AzureStorageSpec azure = (AzureStorageSpec) storage;
      checkAzure(azure);
    } else if (storage instanceof NfsStorageSpec) {
      NfsStorageSpec nfs = (NfsStorageSpec) storage;
      checkRegions(nfs.getRegionLocations(), NfsRegionLocation::getRegion);
    } else if (storage instanceof OciStorageSpec) {
      OciStorageSpec oci = (OciStorageSpec) storage;
      if (oci.getCredentials() instanceof OciS3CompatibleCredentials) {
        OciS3CompatibleCredentials keys = (OciS3CompatibleCredentials) oci.getCredentials();
        requireSecret(keys.getAccessKeyId(), "storage.credentials.access_key_id");
        requireSecret(keys.getSecretAccessKey(), "storage.credentials.secret_access_key");
      } else if (oci.getCredentials() instanceof OciIamCredentials
          && StringUtils.isBlank(oci.getNamespace())) {
        throw badRequest("storage.namespace is required with IAM credentials");
      }
      checkRegions(oci.getRegionLocations(), OciRegionLocation::getRegion);
    }
  }

  private static void checkAzure(AzureStorageSpec azure) {
    AzureCredentials credentials = azure.getCredentials();
    boolean sas = credentials instanceof AzureSasTokenCredentials;
    if (sas) {
      requireSecret(
          ((AzureSasTokenCredentials) credentials).getSasToken(), "storage.credentials.sas_token");
    }
    List<AzureRegionLocation> regions = azure.getRegionLocations();
    checkRegions(regions, AzureRegionLocation::getRegion);
    if (regions != null) {
      for (AzureRegionLocation region : regions) {
        if (sas && StringUtils.isEmpty(region.getSasToken())) {
          throw badRequest(
              "storage.region_locations.sas_token of region "
                  + region.getRegion()
                  + " is required with SAS_TOKEN credentials");
        }
        if (!sas && region.getSasToken() != null) {
          throw badRequest(
              "storage.region_locations.sas_token applies only to SAS_TOKEN credentials");
        }
      }
    }
  }

  private static void requireSecret(String secret, String field) {
    if (StringUtils.isEmpty(secret)) {
      throw badRequest(field + " is required");
    }
  }

  private static <T> void checkRegions(List<T> regions, Function<T, String> region) {
    if (regions == null) {
      return;
    }
    Set<String> seen = new HashSet<>();
    for (T location : regions) {
      if (!seen.add(region.apply(location))) {
        throw badRequest(
            "storage.region_locations has region " + region.apply(location) + " more than once");
      }
    }
  }

  private PlatformServiceException nameConflict(UUID cUUID, String name) {
    ObjectNode error = Json.newObject();
    error.put("code", NAME_CONFLICT);
    error.put("message", String.format("A configuration named %s already exists", name));
    CustomerConfig existing = CustomerConfig.get(cUUID, name);
    // The name is unique among all the customer's configs, not only storage ones.
    if (existing != null && existing.getType() == ConfigType.STORAGE) {
      error.put("storage_config_uuid", existing.getConfigUUID().toString());
      error.put(
          "storage_config_state",
          StorageConfigMapper.INSTANCE.toStorageConfigInfo(existing).getState().toString());
    }
    return new PlatformServiceException(CONFLICT, error);
  }

  private static PlatformServiceException badRequest(String message) {
    return new PlatformServiceException(BAD_REQUEST, message);
  }
}
