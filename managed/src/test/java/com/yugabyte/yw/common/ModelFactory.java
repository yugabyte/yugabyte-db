// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static com.yugabyte.yw.common.AlertTemplate.MEMORY_CONSUMPTION;
import static com.yugabyte.yw.models.helpers.CommonUtils.nowMinusWithoutMillis;
import static com.yugabyte.yw.models.helpers.CommonUtils.nowPlusWithoutMillis;
import static com.yugabyte.yw.models.helpers.CommonUtils.nowWithoutMillis;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.TableSpaceStructures.PlacementBlock;
import com.yugabyte.yw.common.TableSpaceStructures.TableSpaceInfo;
import com.yugabyte.yw.common.alerts.AlertChannelEmailParams;
import com.yugabyte.yw.common.alerts.AlertChannelParams;
import com.yugabyte.yw.common.alerts.AlertChannelSlackParams;
import com.yugabyte.yw.common.alerts.impl.AlertTemplateService;
import com.yugabyte.yw.common.alerts.impl.AlertTemplateService.AlertTemplateDescription;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.inject.StaticInjectorHolder;
import com.yugabyte.yw.common.kms.EncryptionAtRestManager;
import com.yugabyte.yw.common.kms.services.EncryptionAtRestService;
import com.yugabyte.yw.common.metrics.MetricLabelsBuilder;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.forms.AlertingData;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.BackupRequestParams.KeyspaceTable;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.forms.CreateTablespaceParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent.K8SNodeResourceSpec;
import com.yugabyte.yw.forms.filters.AlertConfigurationApiFilter;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Alert;
import com.yugabyte.yw.models.AlertChannel;
import com.yugabyte.yw.models.AlertConfiguration;
import com.yugabyte.yw.models.AlertConfigurationTarget;
import com.yugabyte.yw.models.AlertConfigurationThreshold;
import com.yugabyte.yw.models.AlertDefinition;
import com.yugabyte.yw.models.AlertDestination;
import com.yugabyte.yw.models.AlertLabel;
import com.yugabyte.yw.models.AlertTemplateSettings;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.KmsConfig;
import com.yugabyte.yw.models.MaintenanceWindow;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Schedule;
import com.yugabyte.yw.models.ScheduleTask;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Universe.UniverseUpdater;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.common.Condition;
import com.yugabyte.yw.models.common.Unit;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementCloud;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementRegion;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import com.yugabyte.yw.models.rbac.ResourceGroup;
import com.yugabyte.yw.models.rbac.Role;
import com.yugabyte.yw.models.rbac.RoleBinding;
import com.yugabyte.yw.models.rbac.RoleBinding.RoleBindingType;
import io.ebean.DB;
import io.fabric8.kubernetes.api.model.ObjectMeta;
import io.yugabyte.operator.v1alpha1.YBUniverse;
import io.yugabyte.operator.v1alpha1.YBUniverseSpec;
import io.yugabyte.operator.v1alpha1.YBUniverseStatus;
import java.io.IOException;
import java.security.NoSuchAlgorithmException;
import java.time.temporal.ChronoUnit;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Date;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.function.Consumer;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.RandomStringUtils;
import org.apache.commons.lang3.StringUtils;
import org.yb.CommonTypes.TableType;
import play.libs.Json;

@Slf4j
public class ModelFactory {

  /*
   * Customer creation helpers.
   */

  public static Customer testCustomer() {
    return testCustomer("test@customer.com");
  }

  public static Customer testCustomer(String name) {
    return testCustomer("tc", name);
  }

  public static Customer testCustomer(String code, String name) {
    return Customer.create(code, name);
  }

  /*
   * Users creation helpers.
   */
  public static Users testUser(Customer customer) {
    return testUser(customer, "test@customer.com");
  }

  public static Users testUser(Customer customer, String email) {
    return testUser(customer, email, Users.Role.SuperAdmin);
  }

  public static Users testUser(Customer customer, Users.Role role) {
    return testUser(customer, "test@customer.com", role);
  }

  public static Users testUser(Customer customer, String email, Users.Role role) {
    Users user = Users.create(email, "password", role, customer.getUuid(), false);
    Role newRbacRole = Role.get(customer.getUuid(), role.name());

    // Now add the role binding for the above user.
    ResourceGroup resourceGroup =
        ResourceGroup.getSystemDefaultResourceGroup(customer.getUuid(), user);
    // Create a single role binding for the user.
    RoleBinding createdRoleBinding =
        RoleBinding.create(user, RoleBindingType.System, newRbacRole, resourceGroup);

    log.info(
        "Created new system role binding for user '{}' (email '{}') of new customer '{}', "
            + "with role '{}' (name '{}'), and default role binding '{}'.",
        user.getUuid(),
        user.getEmail(),
        customer.getUuid(),
        newRbacRole.getRoleUUID(),
        newRbacRole.getName(),
        createdRoleBinding.toString());
    return user;
  }

  public static Users testSuperAdminUserNewRbac(Customer customer) {
    return testUser(customer, "test@customer.com", Users.Role.SuperAdmin);
  }

  /*
   * Provider creation helpers.
   */

  public static Provider awsProvider(Customer customer) {
    return Provider.create(customer.getUuid(), Common.CloudType.aws, "Amazon");
  }

  public static Provider gcpProvider(Customer customer) {
    return Provider.create(customer.getUuid(), Common.CloudType.gcp, "Google");
  }

  public static Provider azuProvider(Customer customer) {
    return Provider.create(customer.getUuid(), Common.CloudType.azu, "Azure");
  }

  public static Provider ociProvider(Customer customer) {
    return Provider.create(customer.getUuid(), Common.CloudType.oci, "OCI");
  }

  public static Provider onpremProvider(Customer customer) {
    return Provider.create(customer.getUuid(), Common.CloudType.onprem, "OnPrem");
  }

  public static Provider kubernetesProvider(Customer customer) {
    return Provider.create(customer.getUuid(), Common.CloudType.kubernetes, "Kubernetes");
  }

  public static Provider kubernetesProvider(Customer customer, String name) {
    return Provider.create(customer.getUuid(), Common.CloudType.kubernetes, name);
  }

  public static Provider newProvider(Customer customer, Common.CloudType cloud) {
    return Provider.create(customer.getUuid(), cloud, cloud.toString());
  }

  public static Provider newProvider(Customer customer, Common.CloudType cloud, String name) {
    return Provider.create(customer.getUuid(), cloud, name);
  }

  public static Provider newProvider(
      Customer customer, Common.CloudType cloud, Map<String, String> config) {
    return Provider.create(customer.getUuid(), cloud, cloud.toString(), config);
  }

  public static Provider newProvider(
      Customer customer, Common.CloudType cloud, ProviderDetails details) {
    return Provider.create(customer.getUuid(), cloud, cloud.toString(), details);
  }

  /*
   * Universe creation helpers.
   */

  /** A saved Aeon integration with one current ingest key. */
  public static AeonIntegration createAeonIntegration(UUID customerUuid) {
    Date now = new Date();
    AeonIntegration integration = new AeonIntegration();
    integration.setUuid(UUID.randomUUID());
    integration.setCustomerUUID(customerUuid);
    integration.setName("aeon-prod");
    integration.setYbmUrl("https://cloud.example.com");
    integration.setIngestUrl("https://ingest.cloud.example.com");
    integration.setServiceKey("service-key");
    integration.setMetricsScrapeIntervalSec(15);
    integration.setYbmAccountId(UUID.randomUUID());
    integration.setYbmProjectId(UUID.randomUUID());
    integration.setYbmIntegrationId(UUID.randomUUID());
    integration.setCreateTime(now);
    integration.setUpdateTime(now);
    integration.setIngestKeys(
        new ArrayList<>(
            List.of(
                new AeonIngestKey()
                    .setId(UUID.randomUUID())
                    .setToken("ingest-token")
                    .setCreateTime(now)
                    .setExpiryTime(new Date(now.getTime() + 86_400_000L)))));
    integration.save();
    return integration;
  }

  public static Universe createUniverse() {
    return createUniverse("Test Universe", 1L);
  }

  public static Universe createUniverse(String universeName) {
    return createUniverse(universeName, 1L);
  }

  public static Universe createUniverse(long customerId) {
    return createUniverse("Test Universe", customerId);
  }

  public static Universe createUniverse(long customerId, UUID rootCA) {
    return createUniverse(
        "Test Universe", UUID.randomUUID(), customerId, Common.CloudType.aws, null, rootCA);
  }

  public static Universe createUniverse(String universeName, long customerId, boolean useSystemd) {
    return createUniverse(
        universeName,
        UUID.randomUUID(),
        customerId,
        Common.CloudType.aws,
        null,
        UUID.randomUUID(),
        true,
        useSystemd);
  }

  public static Universe createUniverse(String universeName, long customerId) {
    return createUniverse(universeName, UUID.randomUUID(), customerId, Common.CloudType.aws);
  }

  public static Universe createUniverse(String universeName, UUID universeUUID) {
    return createUniverse(universeName, universeUUID, 1L, Common.CloudType.aws);
  }

  public static Universe createUniverse(
      String universeName, long customerId, Common.CloudType cloudType) {
    return createUniverse(universeName, UUID.randomUUID(), customerId, cloudType);
  }

  public static Universe createUniverse(
      String universeName, UUID universeUUID, long customerId, Common.CloudType cloudType) {
    return createUniverse(universeName, universeUUID, customerId, cloudType, null);
  }

  public static Universe createUniverse(
      String universeName,
      UUID universeUUID,
      long customerId,
      Common.CloudType cloudType,
      PlacementInfo pi) {
    return createUniverse(universeName, universeUUID, customerId, cloudType, pi, null);
  }

  public static Universe createUniverse(
      String universeName,
      UUID universeUUID,
      long customerId,
      Common.CloudType cloudType,
      PlacementInfo pi,
      UUID rootCA) {
    return createUniverse(universeName, universeUUID, customerId, cloudType, pi, rootCA, false);
  }

  public static Universe createUniverse(
      String universeName,
      UUID universeUUID,
      long customerId,
      Common.CloudType cloudType,
      PlacementInfo pi,
      UUID rootCA,
      boolean enableYbc) {
    return createUniverse(
        universeName, universeUUID, customerId, cloudType, pi, rootCA, enableYbc, true);
  }

  public static Universe createUniverse(
      String universeName,
      UUID universeUUID,
      long customerId,
      Common.CloudType cloudType,
      PlacementInfo pi,
      UUID rootCA,
      boolean enableYbc,
      boolean useSystemd) {
    Customer c = Customer.get(customerId);
    // Custom setup a default AWS provider, can be overridden later.
    List<Provider> providerList = Provider.get(c.getUuid(), cloudType);
    Provider p = providerList.isEmpty() ? newProvider(c, cloudType) : providerList.get(0);
    List<Region> regions = p.getAllRegions();
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.universeName = universeName;
    userIntent.ybSoftwareVersion = "2.17.0.0-b1";
    userIntent.useSystemd = useSystemd;

    String instanceType = ApiUtils.UTIL_INST_TYPE;

    TestUtils.initUserIntent(
        userIntent,
        p.getUuid(),
        cloudType,
        instanceType,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    userIntent.regionList = regions.stream().map(Region::getUuid).collect(Collectors.toList());
    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(universeUUID);
    params.nodeDetailsSet = new HashSet<>();
    params.nodePrefix = universeName;
    params.rootCA = rootCA;
    params.setEnableYbc(enableYbc);
    params.setYbcInstalled(enableYbc);
    params.nodePrefix = Util.getNodePrefix(customerId, universeName);
    if (enableYbc) {
      params.setYbcSoftwareVersion("1.0.0-b1");
      NodeDetails node = new NodeDetails();
      node.nodeUuid = UUID.randomUUID();
      node.cloudInfo = new CloudSpecificInfo();
      node.cloudInfo.cloud = cloudType.toString();
      node.cloudInfo.instance_type = instanceType;
      node.cloudInfo.private_ip = "127.0.0.1";
      params.nodeDetailsSet.add(node);
      NodeDetails node2 = node.clone();
      node2.nodeUuid = UUID.randomUUID();
      node.cloudInfo = new CloudSpecificInfo();
      node.cloudInfo.instance_type = instanceType;
      node.cloudInfo.cloud = cloudType.toString();
      node2.cloudInfo.private_ip = "127.0.0.2";
      params.nodeDetailsSet.add(node2);
    }
    params.upsertPrimaryCluster(userIntent, null, pi);
    // Test universes stand in for fully created universes; keep the default behavior of health
    // checks and alert definitions covering them by pretending creation succeeded. Tests that
    // specifically want to exercise the "creation failed" behavior can override this on the
    // returned universe.
    params.creationSucceeded = true;
    return Universe.create(params, customerId);
  }

  public static Universe createK8sUniverseCustomCores(
      String universeName,
      UUID universeUUID,
      long customerId,
      PlacementInfo pi,
      UUID rootCA,
      boolean enableYbc,
      double cores) {
    Customer c = Customer.get(customerId);
    // Custom setup a default AWS provider, can be overridden later.
    List<Provider> providerList = Provider.get(c.getUuid(), CloudType.kubernetes);
    Provider p =
        providerList.isEmpty() ? newProvider(c, CloudType.kubernetes) : providerList.get(0);

    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.universeName = universeName;
    userIntent.provider = p.getUuid().toString();
    userIntent.ybSoftwareVersion = "2.17.0.0-b1";
    TestUtils.existingProviderInitializer(userIntent).setProviderType(CloudType.kubernetes);
    K8SNodeResourceSpec spec = new K8SNodeResourceSpec();
    spec.cpuCoreCount = cores;
    userIntent.tserverK8SNodeResourceSpec = spec;
    UniverseDefinitionTaskParams params = new UniverseDefinitionTaskParams();
    params.setUniverseUUID(universeUUID);
    params.nodeDetailsSet = new HashSet<>();
    params.nodePrefix = universeName;
    params.rootCA = rootCA;
    params.setEnableYbc(enableYbc);
    params.setYbcInstalled(enableYbc);
    params.nodePrefix = Util.getNodePrefix(customerId, universeName);
    params.upsertPrimaryCluster(userIntent, null, pi);
    // Same rationale as createUniverse(): test universes stand in for fully created universes.
    params.creationSucceeded = true;
    Universe u = Universe.create(params, customerId);
    Map<String, String> config = new HashMap<>();
    config.put(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString());
    u.setConfig(config);
    u.update();
    return addNodesToUniverse(u.getUniverseUUID(), 3);
  }

  public static Universe addNodesToUniverse(UUID universeUUID, int numNodesToAdd) {
    return Universe.saveDetails(
        universeUUID,
        new UniverseUpdater() {
          @Override
          public void run(Universe universe) {
            UniverseDefinitionTaskParams params = universe.getUniverseDetails();
            if (params.nodeDetailsSet == null) {
              params.nodeDetailsSet = new HashSet<>();
            }
            UUID azUUID = UUID.randomUUID();
            for (int i = 1; i <= numNodesToAdd; i++) {
              NodeDetails node = new NodeDetails();
              node.cloudInfo = new CloudSpecificInfo();
              node.cloudInfo.region = "region-1";
              node.cloudInfo.az = "az-1";
              node.state = NodeState.Live;
              node.isTserver = true;
              node.azUuid = azUUID;
              node.placementUuid = params.getPrimaryCluster().uuid;
              node.cloudInfo.private_ip = "127.0.0." + Integer.toString(i);
              params.nodeDetailsSet.add(node);
            }
            universe.setUniverseDetails(params);
          }
        },
        false);
  }

  public static CustomerConfig createS3StorageConfig(Customer customer, String configName) {
    JsonNode formData = getS3ConfigFormData(configName);
    return CustomerConfig.createWithFormData(customer.getUuid(), formData);
  }

  public static JsonNode getS3ConfigFormData(String configName) {
    return Json.parse(
        "{\"configName\": \""
            + configName
            + "\", \"name\": \"S3\","
            + " \"type\": \"STORAGE\", \"data\": {\"BACKUP_LOCATION\": \"s3://foo\","
            + " \"AWS_ACCESS_KEY_ID\": \"A-KEY\", \"AWS_SECRET_ACCESS_KEY\": \"A-SECRET\"}}");
  }

  public static CustomerConfig createS3StorageConfigWithIAM(Customer customer, String configName) {
    JsonNode formData =
        Json.parse(
            "{\"configName\": \""
                + configName
                + "\", \"name\": \"S3\","
                + " \"type\": \"STORAGE\", \"data\": {\"BACKUP_LOCATION\": \"s3://foo\","
                + " \"IAM_INSTANCE_PROFILE\": \"true\"}}");
    return CustomerConfig.createWithFormData(customer.getUuid(), formData);
  }

  public static CustomerConfig createNfsStorageConfig(Customer customer, String configName) {
    return createNfsStorageConfig(customer, configName, "/foo/bar");
  }

  public static CustomerConfig createNfsStorageConfig(
      Customer customer, String configName, String backupLocation) {
    return createNfsStorageConfig(customer, configName, backupLocation, "yugabyte_backup");
  }

  public static CustomerConfig createNfsStorageConfig(
      Customer customer, String configName, String backupLocation, String bucketName) {
    JsonNode formData =
        Json.parse(
            "{\"configName\": \""
                + configName
                + "\", \"name\": \"NFS\","
                + " \"type\": \"STORAGE\", \"data\": {\"BACKUP_LOCATION\": \""
                + backupLocation
                + "\", \"NFS_BUCKET\": \""
                + bucketName
                + "\"}}");
    return CustomerConfig.createWithFormData(customer.getUuid(), formData);
  }

  public static CustomerConfig createNfsStorageConfig(
      Customer customer,
      String configName,
      String backupLocation,
      String bucketName,
      List<String> nfsVolumes) {
    ObjectNode data = Json.newObject();
    data.put("BACKUP_LOCATION", backupLocation);
    data.put("NFS_BUCKET", bucketName);
    if (nfsVolumes != null) {
      data.set("NFS_VOLUMES", Json.toJson(nfsVolumes));
    }
    ObjectNode formData = Json.newObject();
    formData.put("configName", configName);
    formData.put("name", "NFS");
    formData.put("type", "STORAGE");
    formData.set("data", data);
    return CustomerConfig.createWithFormData(customer.getUuid(), formData);
  }

  public static CustomerConfig createGcsStorageConfig(Customer customer, String configName) {
    JsonNode formData =
        Json.parse(
            "{\"configName\": \""
                + configName
                + "\", \"name\": \"GCS\","
                + " \"type\": \"STORAGE\", \"data\": {\"BACKUP_LOCATION\": \"gs://foo\","
                + " \"GCS_CREDENTIALS_JSON\": \"G-CREDS\"}}");
    return CustomerConfig.createWithFormData(customer.getUuid(), formData);
  }

  public static CustomerConfig createAZStorageConfig(Customer customer, String configName) {
    JsonNode formData =
        Json.parse(
            "{\"configName\": \""
                + configName
                + "\", \"name\": \"AZ\","
                + " \"type\": \"STORAGE\","
                + " \"data\":"
                + " {\"BACKUP_LOCATION\": \"https://foo.blob.core.windows.net/azurecontainer\","
                + " \"AZURE_STORAGE_SAS_TOKEN\": \"AZ-TOKEN\"}}");
    return CustomerConfig.createWithFormData(customer.getUuid(), formData);
  }

  public static CustomerConfig createOCIStorageConfig(
      Customer customer, String configName, String backupLocation) {
    JsonNode formData =
        Json.parse(
            "{\"configName\": \""
                + configName
                + "\", \"name\": \"OCI\","
                + " \"type\": \"STORAGE\", \"data\": {"
                + "\"BACKUP_LOCATION\": \""
                + backupLocation
                + "\","
                + " \"OCI_REGION\": \"us-sanjose-1\","
                + " \"OCI_NAMESPACE\": \"test-namespace\","
                + " \"USE_OCI_IAM\": true}}");
    return CustomerConfig.createWithFormData(customer.getUuid(), formData);
  }

  public static CustomerConfig createOCIStorageConfigWithS3Compat(
      Customer customer, String configName) {
    return createOCIStorageConfigWithS3Compat(customer, configName, "s3://test-bucket/prefix");
  }

  public static CustomerConfig createOCIStorageConfigWithS3Compat(
      Customer customer, String configName, String backupLocation) {
    JsonNode formData =
        Json.parse(
            "{\"configName\": \""
                + configName
                + "\", \"name\": \"OCI\","
                + " \"type\": \"STORAGE\", \"data\": {"
                + "\"BACKUP_LOCATION\": \""
                + backupLocation
                + "\","
                + " \"OCI_S3_ACCESS_KEY_ID\": \"test-access-key\","
                + " \"OCI_S3_SECRET_ACCESS_KEY\": \"test-secret-key\","
                + " \"OCI_REGION\": \"us-sanjose-1\","
                + " \"OCI_S3_HOST_BASE\":"
                + " \"test-namespace.compat.objectstorage.us-sanjose-1.oraclecloud.com\","
                + " \"USE_OCI_IAM\": false}}");
    return CustomerConfig.createWithFormData(customer.getUuid(), formData);
  }

  public static Backup createBackup(UUID customerUUID, UUID universeUUID, UUID configUUID) {
    BackupTableParams params = new BackupTableParams();
    params.storageConfigUUID = configUUID;
    params.setUniverseUUID(universeUUID);
    params.setKeyspace("foo");
    params.setTableName("bar");
    params.tableUUID = UUID.randomUUID();
    params.actionType = BackupTableParams.ActionType.CREATE;
    return Backup.create(customerUUID, params);
  }

  public static Backup restoreBackup(UUID customerUUID, UUID universeUUID, UUID configUUID) {
    BackupTableParams params = new BackupTableParams();
    params.storageConfigUUID = configUUID;
    params.setUniverseUUID(universeUUID);
    params.setKeyspace("foo");
    params.setTableName("bar");
    params.tableUUID = UUID.randomUUID();
    params.actionType = BackupTableParams.ActionType.RESTORE;
    return Backup.create(customerUUID, params);
  }

  public static Backup createExpiredBackupWithScheduleUUID(
      UUID customerUUID, UUID universeUUID, UUID configUUID, UUID scheduleUUID) {
    BackupTableParams params = new BackupTableParams();
    params.storageConfigUUID = configUUID;
    params.setUniverseUUID(universeUUID);
    params.setKeyspace("foo");
    params.setTableName("bar");
    params.tableUUID = UUID.randomUUID();
    params.scheduleUUID = scheduleUUID;
    params.timeBeforeDelete = -100L;
    return Backup.create(customerUUID, params);
  }

  public static Backup createBackupWithExpiry(
      UUID customerUUID, UUID universeUUID, UUID configUUID) {
    BackupTableParams params = new BackupTableParams();
    params.storageConfigUUID = configUUID;
    params.setUniverseUUID(universeUUID);
    params.setKeyspace("foo");
    params.setTableName("bar");
    params.tableUUID = UUID.randomUUID();
    params.timeBeforeDelete = -100L;
    return Backup.create(customerUUID, params);
  }

  public static Schedule createScheduleBackup(
      UUID customerUUID, UUID universeUUID, UUID configUUID) {
    return createScheduleBackup(customerUUID, universeUUID, configUUID, TaskType.BackupUniverse);
  }

  public static Schedule createScheduleBackup(
      UUID customerUUID, UUID universeUUID, UUID configUUID, TaskType taskType) {
    BackupTableParams params = new BackupTableParams();
    params.storageConfigUUID = configUUID;
    params.setUniverseUUID(universeUUID);
    params.setKeyspace("foo");
    params.setTableName("bar");
    params.backupType = TableType.PGSQL_TABLE_TYPE;
    params.tableUUID = UUID.randomUUID();
    return Schedule.create(customerUUID, params, taskType, 1000, null);
  }

  public static Schedule createScheduleBackupRequestParams(
      UUID customerUUID, UUID universeUUID, UUID configUUID, TaskType taskType) {
    BackupRequestParams params = new BackupRequestParams();
    params.storageConfigUUID = configUUID;
    params.setUniverseUUID(universeUUID);
    params.keyspaceTableList = new ArrayList<>();
    KeyspaceTable keyspaceTable = new KeyspaceTable();
    keyspaceTable.keyspace = "foo";
    params.keyspaceTableList.add(keyspaceTable);
    params.backupType = TableType.PGSQL_TABLE_TYPE;
    return Schedule.create(customerUUID, params, taskType, 1000, null);
  }

  public static ScheduleTask createScheduleTask(UUID taskUUID, UUID scheduleUUID) {
    return ScheduleTask.create(taskUUID, scheduleUUID);
  }

  public static CustomerConfig setCallhomeLevel(Customer customer, String level) {
    return CustomerConfig.createCallHomeConfig(customer.getUuid(), level);
  }

  public static CustomerConfig createAlertConfig(
      Customer customer, String alertingEmail, boolean sendAlertsToYb, boolean reportOnlyErrors) {
    AlertingData data = new AlertingData();
    data.sendAlertsToYb = sendAlertsToYb;
    data.alertingEmail = alertingEmail;
    data.reportOnlyErrors = reportOnlyErrors;

    CustomerConfig config = CustomerConfig.createAlertConfig(customer.getUuid(), Json.toJson(data));
    config.save();
    return config;
  }

  public static AlertConfiguration createAlertConfiguration(
      Customer customer, Universe universe, Consumer<AlertConfiguration> modifier) {
    AlertConfiguration configuration =
        new AlertConfiguration()
            .setName("alertConfiguration")
            .setDescription("alertConfiguration description")
            .setCustomerUUID(customer.getUuid())
            .setTargetType(AlertConfiguration.TargetType.UNIVERSE)
            .setCreateTime(nowWithoutMillis())
            .setThresholds(
                ImmutableMap.of(
                    AlertConfiguration.Severity.SEVERE,
                    new AlertConfigurationThreshold()
                        .setCondition(Condition.GREATER_THAN)
                        .setThreshold(1D)))
            .setThresholdUnit(Unit.PERCENT)
            .setDefaultDestination(true)
            .generateUUID();
    if (universe != null) {
      configuration
          .setTarget(
              new AlertConfigurationTarget().setUuids(ImmutableSet.of(universe.getUniverseUUID())))
          .setTemplate(AlertTemplate.MEMORY_CONSUMPTION);
    } else {
      configuration
          .setTarget(new AlertConfigurationTarget().setAll(true))
          .setTemplate(AlertTemplate.BACKUP_FAILURE);
    }
    modifier.accept(configuration);
    configuration.save();
    return configuration;
  }

  public static AlertConfiguration createAlertConfiguration(Customer customer, Universe universe) {
    return createAlertConfiguration(customer, universe, c -> {});
  }

  public static AlertDefinition createAlertDefinition(Customer customer, Universe universe) {
    AlertConfiguration configuration = createAlertConfiguration(customer, universe);
    return createAlertDefinition(customer, universe, configuration);
  }

  public static AlertDefinition createAlertDefinition(
      Customer customer, Universe universe, AlertConfiguration configuration) {
    AlertDefinition alertDefinition =
        new AlertDefinition()
            .setConfigurationUUID(configuration.getUuid())
            .setCustomerUUID(customer.getUuid())
            .generateUUID();
    if (universe != null) {
      alertDefinition.setLabels(
          MetricLabelsBuilder.create().fromUniverse(customer, universe).getDefinitionLabels());
    } else {
      alertDefinition.setLabels(
          MetricLabelsBuilder.create().fromCustomer(customer).getDefinitionLabels());
    }
    alertDefinition.save();
    return alertDefinition;
  }

  public static AlertTemplateSettings createTemplateSettings(Customer customer) {
    AlertTemplateSettings templateSettings =
        new AlertTemplateSettings()
            .generateUUID()
            .setCustomerUUID(customer.getUuid())
            .setTemplate(MEMORY_CONSUMPTION.name())
            .setLabels(ImmutableMap.of("foo", "bar", "one", "two"))
            .setCreateTime(new Date());
    templateSettings.save();
    return templateSettings;
  }

  public static Alert createAlert(Customer customer) {
    return createAlert(customer, null, null, null);
  }

  public static Alert createAlert(Customer customer, Universe universe) {
    return createAlert(customer, universe, null);
  }

  public static Alert createAlert(Customer customer, AlertDefinition definition) {
    return createAlert(customer, null, definition);
  }

  public static Alert createAlert(
      Customer customer, AlertDefinition definition, Consumer<Alert> modifier) {
    return createAlert(customer, null, definition, modifier);
  }

  public static Alert createAlert(
      Customer customer, Universe universe, AlertDefinition definition) {
    return createAlert(customer, universe, definition, a -> {});
  }

  public static Alert createAlert(
      Customer customer, Universe universe, AlertDefinition definition, Consumer<Alert> modifier) {
    AlertTemplateService alertTemplateService =
        StaticInjectorHolder.injector().instanceOf(AlertTemplateService.class);
    RuntimeConfGetter runtimeConfGetter =
        StaticInjectorHolder.injector().instanceOf(RuntimeConfGetter.class);
    Alert alert =
        new Alert()
            .setCustomerUUID(customer.getUuid())
            .setName("Alert 1")
            .setSourceName("Source 1")
            .setSourceUUID(
                universe == null
                    ? UUID.fromString("3ea389e6-07e7-487e-8592-c1b2a7339590")
                    : universe.getUniverseUUID())
            .setSeverity(AlertConfiguration.Severity.SEVERE)
            .setMessage("Universe on fire!")
            .generateUUID();
    if (definition == null) {
      AlertConfiguration configuration = createAlertConfiguration(customer, universe);
      definition = createAlertDefinition(customer, universe, configuration);
    }
    AlertConfiguration configuration =
        DB.getDefault().find(AlertConfiguration.class, definition.getConfigurationUUID());
    alert.setConfigurationUuid(definition.getConfigurationUUID());
    alert.setConfigurationType(configuration.getTargetType());
    alert.setDefinitionUuid(definition.getUuid());
    AlertTemplateDescription alertTemplateDescription =
        alertTemplateService.getTemplateDescription(configuration.getTemplate());
    List<AlertLabel> labels =
        definition
            .getEffectiveLabels(
                alertTemplateDescription,
                configuration,
                null,
                AlertConfiguration.Severity.SEVERE,
                runtimeConfGetter)
            .stream()
            .map(l -> new AlertLabel(l.getName(), l.getValue()))
            .collect(Collectors.toList());
    alert.setLabels(labels);
    if (modifier != null) {
      modifier.accept(alert);
    }
    alert.save();
    return alert;
  }

  public static AlertChannel createAlertChannel(
      UUID customerUUID, String name, AlertChannelParams params) {
    AlertChannel channel =
        new AlertChannel()
            .generateUUID()
            .setCustomerUUID(customerUUID)
            .setName(name)
            .setParams(params);
    channel.save();
    return channel;
  }

  public static AlertChannel createEmailChannel(UUID customerUUID, String name) {
    return createAlertChannel(customerUUID, name, createEmailChannelParams());
  }

  public static AlertChannel createSlackChannel(UUID customerUUID, String name) {
    return createAlertChannel(customerUUID, name, createSlackChannelParams());
  }

  public static AlertChannelEmailParams createEmailChannelParams() {
    AlertChannelEmailParams params = new AlertChannelEmailParams();
    params.setRecipients(Collections.singletonList("test@test.com"));
    params.setSmtpData(EmailFixtures.createSmtpData());
    return params;
  }

  public static AlertChannelSlackParams createSlackChannelParams() {
    AlertChannelSlackParams params = new AlertChannelSlackParams();
    params.setUsername("channel");
    params.setWebhookUrl("http://www.google.com");
    return params;
  }

  public static AlertDestination createAlertDestination(
      UUID customerUUID, String name, List<AlertChannel> channels) {
    AlertDestination destination =
        new AlertDestination()
            .generateUUID()
            .setCustomerUUID(customerUUID)
            .setName(name)
            .setChannelsList(channels);
    destination.save();
    return destination;
  }

  public static MaintenanceWindow createMaintenanceWindow(UUID customerUUID) {
    return createMaintenanceWindow(customerUUID, window -> {});
  }

  public static MaintenanceWindow createMaintenanceWindow(
      UUID customerUUID, Consumer<MaintenanceWindow> modifier) {
    Date startDate = nowMinusWithoutMillis(1, ChronoUnit.HOURS);
    Date endDate = nowPlusWithoutMillis(1, ChronoUnit.HOURS);
    AlertConfigurationApiFilter filter = new AlertConfigurationApiFilter();
    filter.setName("Replication Lag");
    MaintenanceWindow window =
        new MaintenanceWindow()
            .generateUUID()
            .setName("Test")
            .setDescription("Test Description")
            .setStartTime(startDate)
            .setEndTime(endDate)
            .setCustomerUUID(customerUUID)
            .setCreateTime(nowWithoutMillis())
            .setAlertConfigurationFilter(filter);
    modifier.accept(window);
    window.save();
    return window;
  }

  /*
   * KMS Configuration creation helpers.
   */
  public static KmsConfig createKMSConfig(
      UUID customerUUID, String keyProvider, ObjectNode authConfig) {
    return createKMSConfig(customerUUID, keyProvider, authConfig, "Test KMS Configuration");
  }

  public static KmsConfig createKMSConfig(
      UUID customerUUID, String keyProvider, ObjectNode authConfig, String configName) {
    RuntimeConfGetter mockRuntimeConfGetter = mock(RuntimeConfGetter.class);
    lenient()
        .when(mockRuntimeConfGetter.getConfForScope(any(Universe.class), any()))
        .thenReturn(false);
    EncryptionAtRestManager keyManager = new EncryptionAtRestManager(mockRuntimeConfGetter);
    EncryptionAtRestService keyService = keyManager.getServiceInstance(keyProvider);
    return keyService.createAuthConfig(customerUUID, configName, authConfig);
  }

  /*
   * CertificateInfo creation helpers.
   */
  public static CertificateInfo createCertificateInfo(
      UUID customerUUID, String certificate, CertConfigType certType)
      throws IOException, NoSuchAlgorithmException {
    return CertificateInfo.create(
        UUID.randomUUID(),
        customerUUID,
        "test-" + RandomStringUtils.randomAlphanumeric(8),
        new Date(),
        new Date(),
        "",
        certificate,
        certType);
  }

  // Create a universe from the configuration string. The configuration string
  // format is:
  //
  // config = zone1 descr; zone2 descr; ...; zoneK descr
  // zone descr = region - zone - nodes in zone - masters in zone.
  //
  // Example:
  // r1-az1-5-1;r1-az2-4-1;r1-az3-3-1;r2-az4-2-1;r2-az5-2-1;r2-az6-1-0
  //
  // Additional details:
  // - RF could be calculated as a sum of all masters across these zones;
  // - Region+zone may not have any nodes - in such case it will be created and
  // can be used in further required operations (as example, to add some nodes in
  // this region/zone);
  // - For each mentioned regions we are trying to find it at first. If the region
  // isn't found, it is created. The same is about availability zones.
  public static Universe createFromConfig(Provider provider, String univName, String config) {
    return createFromConfig(provider, univName, config, false);
  }

  public static Universe createFromConfig(
      Provider provider, String univName, String config, boolean initPartitions) {
    Customer customer = Customer.get(provider.getCustomerUUID());
    Universe universe =
        createUniverse(univName, UUID.randomUUID(), customer.getId(), provider.getCloudCode());

    UUID placementUuid = universe.getUniverseDetails().getPrimaryCluster().uuid;
    PlacementCloud cloud = new PlacementCloud();
    cloud.uuid = provider.getUuid();
    cloud.code = provider.getCode();

    PlacementInfo placementInfo = new PlacementInfo();
    placementInfo.cloudList.add(cloud);

    String[] zoneDescr = config.split(";");
    Set<NodeDetails> nodes = new HashSet<>();
    int index = 0;
    int rf = 0;
    int numNodes = 0;
    List<UUID> regionList = new ArrayList<>();

    for (String descriptor : zoneDescr) {
      String[] parts = descriptor.split("-");

      String regionCode = parts[0];
      Region region = Region.getByCode(provider, regionCode);
      if (region == null) {
        region = Region.create(provider, regionCode, regionCode, "yb-image-1");
      }

      String zone = parts[1];
      Optional<AvailabilityZone> azOpt = AvailabilityZone.maybeGetByCode(provider, zone);
      AvailabilityZone az =
          !azOpt.isPresent()
              ? AvailabilityZone.createOrThrow(region, zone, zone, "subnet-" + zone)
              : azOpt.get();
      int count = Integer.parseInt(parts[2]);
      if (count == 0) {
        // No nodes in this zone yet.
        continue;
      }

      PlacementAZ zonePlacement = getOrCreatePlacementAZ(placementInfo, region, az);
      int mastersCount = Integer.parseInt(parts[3]);
      rf += mastersCount;
      numNodes += count;
      zonePlacement.replicationFactor = mastersCount;
      for (int i = 0; i < count; i++) {
        NodeDetails node =
            ApiUtils.getDummyNodeDetails(
                index++,
                NodeDetails.NodeState.Live,
                mastersCount-- > 0,
                true,
                provider.getCode(),
                regionCode,
                az.getCode(),
                null);
        node.placementUuid = placementUuid;
        node.azUuid = az.getUuid();
        nodes.add(node);

        zonePlacement.numNodesInAZ++;
      }
      regionList.add(region.getUuid());
    }

    // Update userIntent for Universe
    UserIntent userIntent = new UserIntent();
    userIntent.universeName = univName;
    userIntent.replicationFactor = rf;
    userIntent.numNodes = numNodes;
    userIntent.regionList = regionList;
    userIntent.ybSoftwareVersion = "0.0.1";
    userIntent.preferredRegion = null;
    userIntent.useSystemd = true;

    TestUtils.initUserIntent(
        userIntent,
        provider,
        ApiUtils.UTIL_INST_TYPE,
        ApiUtils.getDummyDeviceInfo(1, 100),
        "demo-access");

    UniverseUpdater updater =
        u -> {
          UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
          universeDetails.nodeDetailsSet = nodes;
          Cluster primaryCluster = universeDetails.getPrimaryCluster();
          primaryCluster.userIntent = userIntent;
          primaryCluster.placementInfo = placementInfo;
          if (initPartitions) {
            UniverseDefinitionTaskParams.PartitionInfo partitionInfo =
                new UniverseDefinitionTaskParams.PartitionInfo();
            partitionInfo.setReplicationFactor(userIntent.replicationFactor);
            partitionInfo.setDefaultPartition(true);
            partitionInfo.setPlacement(placementInfo);
            primaryCluster.setPartitions(Collections.singletonList(partitionInfo));
          }
        };

    return Universe.saveDetails(universe.getUniverseUUID(), updater);
  }

  private static PlacementRegion createRegionPlacement(Region region) {
    PlacementRegion regionPlacement;
    regionPlacement = new PlacementRegion();
    regionPlacement.code = region.getCode();
    regionPlacement.name = region.getName();
    regionPlacement.uuid = region.getUuid();
    return regionPlacement;
  }

  /*
   * Finds region placement and then AZ placement in the passed PlacementInfo. If
   * region or/and AZ placements don't exists, they are created.
   */
  public static PlacementAZ getOrCreatePlacementAZ(
      PlacementInfo pi, Region region, AvailabilityZone az) {
    PlacementAZ zonePlacement = PlacementInfoUtil.findPlacementAzByUuid(pi, az.getUuid());
    if (zonePlacement == null) {
      // Need to add the zone itself.
      PlacementRegion regionPlacement = findPlacementRegionByUuid(pi, region.getUuid());
      if (regionPlacement == null) {
        // The region is missed as well.
        regionPlacement = createRegionPlacement(region);
        pi.cloudList.get(0).regionList.add(regionPlacement);
      }

      zonePlacement = new PlacementAZ();
      zonePlacement.name = az.getName();
      zonePlacement.uuid = az.getUuid();
      regionPlacement.azList.add(zonePlacement);
    }
    return zonePlacement;
  }

  private static PlacementRegion findPlacementRegionByUuid(PlacementInfo placementInfo, UUID uuid) {
    for (PlacementCloud cloud : placementInfo.cloudList) {
      for (PlacementRegion region : cloud.regionList) {
        if (region.uuid.equals(uuid)) {
          return region;
        }
      }
    }
    return null;
  }

  public static PlacementInfo constructPlacementInfoObject(Map<UUID, Integer> azToNumNodesMap) {
    Map<UUID, PlacementInfo.PlacementCloud> placementCloudMap = new HashMap<>();
    Map<UUID, PlacementInfo.PlacementRegion> placementRegionMap = new HashMap<>();
    for (UUID azUUID : azToNumNodesMap.keySet()) {
      AvailabilityZone currentAz = AvailabilityZone.get(azUUID);

      // Get existing PlacementInfo Cloud or set up a new one.
      Provider currentProvider = currentAz.getProvider();
      PlacementInfo.PlacementCloud cloudItem =
          placementCloudMap.getOrDefault(currentProvider.getUuid(), null);
      if (cloudItem == null) {
        cloudItem = new PlacementInfo.PlacementCloud();
        cloudItem.uuid = currentProvider.getUuid();
        cloudItem.code = currentProvider.getCode();
        cloudItem.regionList = new ArrayList<>();
        placementCloudMap.put(currentProvider.getUuid(), cloudItem);
      }

      // Get existing PlacementInfo Region or set up a new one.
      Region currentRegion = currentAz.getRegion();
      PlacementInfo.PlacementRegion regionItem =
          placementRegionMap.getOrDefault(currentRegion.getUuid(), null);
      if (regionItem == null) {
        regionItem = new PlacementInfo.PlacementRegion();
        regionItem.uuid = currentRegion.getUuid();
        regionItem.name = currentRegion.getName();
        regionItem.code = currentRegion.getCode();
        regionItem.azList = new ArrayList<>();
        cloudItem.regionList.add(regionItem);
        placementRegionMap.put(currentRegion.getUuid(), regionItem);
      }

      // Get existing PlacementInfo AZ or set up a new one.
      PlacementInfo.PlacementAZ azItem = new PlacementInfo.PlacementAZ();
      azItem.name = currentAz.getName();
      azItem.subnet = currentAz.getSubnet();
      azItem.replicationFactor = 1;
      azItem.uuid = currentAz.getUuid();
      azItem.numNodesInAZ = azToNumNodesMap.get(azUUID);
      regionItem.azList.add(azItem);
    }
    PlacementInfo placementInfo = new PlacementInfo();
    placementInfo.cloudList = ImmutableList.copyOf(placementCloudMap.values());
    return placementInfo;
  }

  public static Pair<ObjectNode, List<AvailabilityZone>> addClusterAndNodeDetailsK8s(
      String ybVersion, boolean createRR, Customer customer, ObjectNode deviceInfo) {
    Provider p = ModelFactory.kubernetesProvider(customer);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone az2 = AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    AvailabilityZone az3 = AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ 3", "subnet-3");
    Map<String, String> config = new HashMap<>();
    config.put("KUBECONFIG", "xyz");
    CloudInfoInterface.setCloudProviderInfoFromConfig(p, config);
    p.getDetails().getCloudInfo().getKubernetes().setLegacyK8sProvider(false);
    p.save();
    InstanceType i =
        InstanceType.upsert(p.getUuid(), "small", 10, 5.5, new InstanceType.InstanceTypeDetails());
    ObjectNode bodyJson = Json.newObject();
    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", "K8sUniverseNewStyle")
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("numNodes", 3)
            .put("provider", p.getUuid().toString())
            .put("providerType", "kubernetes")
            .put("ybSoftwareVersion", ybVersion);
    ArrayNode regionList = Json.newArray().add(r.getUuid().toString());

    userIntentJson.set("regionList", regionList);
    userIntentJson.set("deviceInfo", deviceInfo);
    UniverseDefinitionTaskParams.Cluster cluster =
        new UniverseDefinitionTaskParams.Cluster(
            UniverseDefinitionTaskParams.ClusterType.PRIMARY,
            Json.fromJson(userIntentJson, UserIntent.class));
    Map<UUID, Integer> azToNumNodesMap = new HashMap<>();
    azToNumNodesMap.put(az1.getUuid(), 1);
    azToNumNodesMap.put(az2.getUuid(), 1);
    azToNumNodesMap.put(az3.getUuid(), 1);
    PlacementInfo pi = ModelFactory.constructPlacementInfoObject(azToNumNodesMap);
    cluster.placementInfo = pi;

    NodeDetails node1 = new NodeDetails();
    node1.cloudInfo = new CloudSpecificInfo();
    node1.cloudInfo.instance_type = i.getInstanceTypeCode();
    node1.cloudInfo.az = az1.getName();
    node1.cloudInfo.region = r.getName();
    node1.azUuid = az1.getUuid();
    node1.placementUuid = cluster.uuid;
    node1.isMaster = true;
    node1.state = NodeState.ToBeAdded;
    NodeDetails node2 = new NodeDetails();
    node2.cloudInfo = new CloudSpecificInfo();
    node2.cloudInfo.instance_type = i.getInstanceTypeCode();
    node2.cloudInfo.az = az2.getName();
    node2.cloudInfo.region = r.getName();
    node2.azUuid = az2.getUuid();
    node2.placementUuid = cluster.uuid;
    node2.isMaster = true;
    node2.state = NodeState.ToBeAdded;
    NodeDetails node3 = new NodeDetails();
    node3.cloudInfo = new CloudSpecificInfo();
    node3.cloudInfo.instance_type = i.getInstanceTypeCode();
    node3.cloudInfo.az = az3.getName();
    node3.cloudInfo.region = r.getName();
    node3.azUuid = az3.getUuid();
    node3.placementUuid = cluster.uuid;
    node3.isMaster = true;
    node3.state = NodeState.ToBeAdded;

    ArrayNode clusters = Json.newArray();
    clusters.add(Json.toJson(cluster));

    ArrayNode nodes = Json.newArray();
    nodes.add(Json.toJson(node1)).add(Json.toJson(node2)).add(Json.toJson(node3));

    List<AvailabilityZone> azs = new ArrayList<>(Arrays.asList(az1, az2, az3));

    if (createRR) {
      AvailabilityZone az4 = AvailabilityZone.createOrThrow(r, "az-4", "PlacementAZ 4", "subnet-4");
      ObjectNode rrIntentJson = userIntentJson.deepCopy();
      rrIntentJson.put("numNodes", 1);
      rrIntentJson.put("replicationFactor", 1);
      UniverseDefinitionTaskParams.Cluster rrCluster =
          new UniverseDefinitionTaskParams.Cluster(
              UniverseDefinitionTaskParams.ClusterType.ASYNC,
              Json.fromJson(rrIntentJson, UserIntent.class));
      Map<UUID, Integer> azToNumNodesMapRR = new HashMap<>();
      azToNumNodesMapRR.put(az4.getUuid(), 1);
      PlacementInfo piRR = ModelFactory.constructPlacementInfoObject(azToNumNodesMapRR);
      rrCluster.placementInfo = piRR;
      NodeDetails node1RR = new NodeDetails();
      node1RR.cloudInfo = new CloudSpecificInfo();
      node1RR.cloudInfo.instance_type = i.getInstanceTypeCode();
      node1RR.cloudInfo.az = az4.getName();
      node1RR.azUuid = az4.getUuid();
      node1RR.state = NodeState.ToBeAdded;
      node1RR.placementUuid = rrCluster.uuid;
      clusters.add(Json.toJson(rrCluster));
      nodes.add(Json.toJson(node1RR));
      azs.add(az4);
    }

    bodyJson.set("clusters", clusters);
    bodyJson.put("nodePrefix", Util.getNodePrefix(customer.getId(), "K8sUniverseNewStyle"));
    bodyJson.set("nodeDetailsSet", nodes);
    bodyJson.put("userAZSelected", true);
    return new Pair<>(bodyJson, azs);
  }

  /*
   * Creates list with one tablespaceInfo record according to passed parameters.
   *
   * Example 1:<br>
   *   generateTablespaceParams(universeUUID, 'aws', 3, "r1-az1-1;r1-az2-1;r1-az3-1")
   *
   * It creates a list with one TableSpaceInfo with three placement blocks. The
   * number of replicas for all placement blocks is 3, three blocks for az1, az2
   * and az3 in cloud 'aws', region 'r1' with min_num_replicas=1 in each block.
   *
   * Example 2:<br>
   *   generateTablespaceParams(universeUUID, 'aws', 3, "r1-az1-1;r1-az2-1-1;r1-az3-1-2")
   *
   * The same configuration but for az1 we have leader_preference=1 and for az2 - 2.
   */
  public static CreateTablespaceParams generateTablespaceParams(
      UUID universeUUID, String cloud, int numReplicas, String config) {
    TableSpaceInfo tsi = new TableSpaceInfo();
    tsi.name = "test_tablespace";
    tsi.numReplicas = numReplicas;
    tsi.placementBlocks = new ArrayList<>();

    if (!StringUtils.isEmpty(config)) {
      String[] placements = config.split(";");
      for (String placement : placements) {
        String[] parts = placement.split("-");
        PlacementBlock pb = new PlacementBlock();
        pb.cloud = cloud;
        pb.region = parts[0];
        pb.zone = parts[1];
        pb.minNumReplicas = Integer.valueOf(parts[2]);
        pb.leaderPreference = parts.length > 3 ? Integer.valueOf(parts[3]) : null;
        tsi.placementBlocks.add(pb);
      }
    }

    CreateTablespaceParams params = new CreateTablespaceParams();
    params.tablespaceInfos = Collections.singletonList(tsi);
    return params;
  }

  // Operator resource objects

  public static YBUniverse createYbUniverse(Provider provider) {
    return createYbUniverse("test-universe", provider);
  }

  public static YBUniverse createYbUniverse(String univName, Provider provider) {
    YBUniverse universe = new YBUniverse();
    ObjectMeta metadata = new ObjectMeta();
    metadata.setName(univName);
    metadata.setNamespace("test-namespace");
    metadata.setUid(UUID.randomUUID().toString());
    metadata.setGeneration((long) 123);
    YBUniverseStatus status = new YBUniverseStatus();
    YBUniverseSpec spec = new YBUniverseSpec();
    List<String> zones = new ArrayList<>();
    zones.add("one");
    zones.add("two");
    spec.setYbSoftwareVersion("2.21.0.0-b1");
    spec.setNumNodes(1L);
    spec.setZoneFilter(zones);
    spec.setReplicationFactor((long) 1);
    spec.setEnableYSQL(true);
    spec.setEnableYCQL(false);
    spec.setEnableNodeToNodeEncrypt(false);
    spec.setEnableClientToNodeEncrypt(false);
    spec.setYsqlPassword(null);
    spec.setYcqlPassword(null);
    spec.setProviderName(provider.getName());
    io.yugabyte.operator.v1alpha1.ybuniversespec.DeviceInfo deviceInfo =
        new io.yugabyte.operator.v1alpha1.ybuniversespec.DeviceInfo();
    deviceInfo.setVolumeSize(10L);
    spec.setDeviceInfo(deviceInfo);

    universe.setMetadata(metadata);
    universe.setStatus(status);
    universe.setSpec(spec);
    return universe;
  }
}
