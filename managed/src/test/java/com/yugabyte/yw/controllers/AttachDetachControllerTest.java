// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.common.AssertHelper.assertOk;
import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.common.ModelFactory.testCustomer;
import static com.yugabyte.yw.common.ModelFactory.testUser;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.doNothing;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.METHOD_NOT_ALLOWED;
import static play.mvc.Http.Status.OK;
import static play.test.Helpers.contentAsBytes;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.net.HostAndPort;
import com.google.protobuf.ByteString;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.ConfigHelper;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.YsqlQueryExecutor;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.metrics.MetricService;
import com.yugabyte.yw.forms.HierarchicalNodesSpec;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ProviderSpecification;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AccessKey;
import com.yugabyte.yw.models.AttachDetachSpec;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.MetricKey;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.YugawareProperty;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlatformMetrics;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.provider.AWSCloudInfo;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Consumer;
import java.util.zip.GZIPOutputStream;
import org.apache.commons.compress.archivers.tar.TarArchiveOutputStream;
import org.apache.commons.io.FileUtils;
import org.apache.pekko.stream.javadsl.FileIO;
import org.apache.pekko.stream.javadsl.Source;
import org.junit.Before;
import org.junit.Test;
import org.yb.CommonTypes;
import org.yb.Schema;
import org.yb.client.GetMasterClusterConfigResponse;
import org.yb.client.GetTableSchemaResponse;
import org.yb.client.ListTablesResponse;
import org.yb.client.YBClientApi;
import org.yb.master.CatalogEntityInfo;
import org.yb.master.MasterDdlOuterClass;
import org.yb.master.MasterTypes;
import play.libs.Json;
import play.mvc.Http;
import play.mvc.Result;

public class AttachDetachControllerTest extends FakeDBApplication {

  private RuntimeConfGetter confGetter;
  private Customer customer;
  private Users user;
  private String authToken;
  private String detachEndpoint;
  private String attachEndpoint;
  private String mainUniverseName;
  private UUID mainUniverseUUID;
  private Universe mainUniverse;

  private UUID yugawareUuid;
  private Provider defaultProvider;
  private Region defaultRegion;
  private AvailabilityZone defaultAZ1;
  private AvailabilityZone defaultAZ2;
  private AvailabilityZone defaultAZ3;
  private AccessKey defaultAccessKey;

  // Xcluster test setup.
  private String namespace1Name;
  private String namespace1Id;
  private String exampleTableID1;
  private String exampleTable1Name;
  private Set<String> exampleTables;
  private ObjectNode createXClusterRequestParams;

  @Before
  public void setUp() throws Exception {
    confGetter = app.injector().instanceOf(RuntimeConfGetter.class);

    // Set up YugawareMetadata with UUID for ownership validation
    yugawareUuid = UUID.randomUUID();
    ObjectNode ywMetadata = Json.newObject();
    ywMetadata.put("yugaware_uuid", yugawareUuid.toString());
    ywMetadata.put("version", "2024.2.0.0-b1");
    YugawareProperty.addConfigProperty(
        ConfigHelper.ConfigType.YugawareMetadata.name(), ywMetadata, "Yugaware Metadata");

    // Mock YsqlQueryExecutor to return consistency info
    // For attach/import operations, always return DETACHED_UNIVERSE_UUID on first call
    // to allow the universe to be attached, then return the actual UUID
    final java.util.Set<UUID> seenUniverses = new java.util.HashSet<>();
    when(mockYsqlQueryExecutor.getConsistencyInfo(any()))
        .thenAnswer(
            invocation -> {
              Universe universe = invocation.getArgument(0);
              YsqlQueryExecutor.ConsistencyInfoResp consistencyInfo =
                  new YsqlQueryExecutor.ConsistencyInfoResp();
              try {
                java.lang.reflect.Field ywUuidField =
                    YsqlQueryExecutor.ConsistencyInfoResp.class.getDeclaredField("ywUuid");
                ywUuidField.setAccessible(true);

                UUID universeUuid = universe.getUniverseUUID();
                UUID uuidToReturn;

                // Check if this is the first time we're seeing this universe
                if (!seenUniverses.contains(universeUuid)) {
                  // First call for this universe - return DETACHED_UNIVERSE_UUID to allow attach
                  seenUniverses.add(universeUuid);
                  uuidToReturn = AttachDetachSpec.DETACHED_UNIVERSE_UUID;
                } else {
                  // Subsequent calls - check the actual state
                  Universe existingUniverse = Universe.maybeGet(universeUuid).orElse(null);
                  if (existingUniverse != null
                      && existingUniverse.getUniverseDetails() != null
                      && existingUniverse.getUniverseDetails().universeDetached) {
                    uuidToReturn = AttachDetachSpec.DETACHED_UNIVERSE_UUID;
                  } else {
                    uuidToReturn = yugawareUuid;
                  }
                }

                ywUuidField.set(consistencyInfo, uuidToReturn);
              } catch (Exception e) {
                throw new RuntimeException("Failed to set yw_uuid in consistency info", e);
              }
              return consistencyInfo;
            });

    customer = testCustomer();
    user = testUser(customer, Users.Role.SuperAdmin);
    authToken = user.createAuthToken();

    mainUniverseName = "AttachDetachController-test-universe";
    mainUniverse = createUniverse(mainUniverseName, customer.getId());
    mainUniverseUUID = mainUniverse.getUniverseUUID();
    detachEndpoint =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + mainUniverse.getUniverseUUID().toString()
            + "/export";

    attachEndpoint =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + mainUniverse.getUniverseUUID().toString()
            + "/import";

    String storagePath = confGetter.getStaticConf().getString("yb.storage.path");

    // Creating provider.
    ProviderDetails providerDetails = new ProviderDetails();
    defaultProvider =
        Provider.create(
            customer.getUuid(),
            UUID.randomUUID(),
            Common.CloudType.aws,
            "aws-test-provider",
            providerDetails);
    defaultRegion = Region.create(defaultProvider, "region-1", "region-1", "default-image");
    defaultAZ1 = AvailabilityZone.createOrThrow(defaultRegion, "az-1", "A Zone", "subnet-1");
    defaultAZ2 = AvailabilityZone.createOrThrow(defaultRegion, "az-3", "B Zone", "subnet-2");
    defaultAZ3 = AvailabilityZone.createOrThrow(defaultRegion, "az-2", "C Zone", "subnet-3");
    providerDetails = defaultProvider.getDetails();
    providerDetails.setCloudInfo(new ProviderDetails.CloudInfo());
    AWSCloudInfo awsCloudInfo = new AWSCloudInfo();
    awsCloudInfo.awsAccessKeyID = "awsAccessKeySecretDummyValue";
    awsCloudInfo.awsAccessKeySecret = "awsAccessKeySecretDummyValue";
    providerDetails.getCloudInfo().setAws(awsCloudInfo);
    defaultProvider.getRegions().add(defaultRegion);
    defaultProvider.save();
    defaultRegion.getZones().add(defaultAZ2);
    defaultRegion.getZones().add(defaultAZ3);
    defaultRegion.getZones().add(defaultAZ1);
    defaultRegion.save();

    // Create access key.
    AccessKey.KeyInfo keyInfo = new AccessKey.KeyInfo();
    String accessKeyDir = String.format("%s/keys/%s", storagePath, defaultProvider.getUuid());
    keyInfo.privateKey =
        String.format("%s/keys/%s/private-key.pem", storagePath, defaultProvider.getUuid());
    keyInfo.publicKey =
        String.format("%s/keys/%s/public-key.pem", storagePath, defaultProvider.getUuid());
    Files.createDirectories(Paths.get(accessKeyDir));
    File privateKeyFile = new File(keyInfo.privateKey);
    privateKeyFile.createNewFile();
    File publicKeyFile = new File(keyInfo.publicKey);
    publicKeyFile.createNewFile();
    defaultAccessKey =
        AccessKey.create(defaultProvider.getUuid(), "key-aws-" + mainUniverseName, keyInfo);

    defaultProvider.getAllAccessKeys().add(defaultAccessKey);
    defaultProvider.save();

    String host = "1.2.3.4";
    HostAndPort hostAndPort = HostAndPort.fromParts(host, 9000);
    when(mockYBClient.getLeaderMasterHostAndPort()).thenReturn(hostAndPort);
    when(mockService.getUniverseClient(any())).thenReturn(mockYBClient);
    when(mockService.getClient(any(), any())).thenReturn(mockYBClient);
    doNothing().when(mockSwamperHelper).writeUniverseTargetJson(mainUniverse);
  }

  @Test
  public void testInvalidXClusterDetach() {
    UUID taskUUID = buildTaskInfo(null, TaskType.EditXClusterConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    // Set up simple xcluster config.
    String targetUniverseName = "AttachDetachController-test-universe-2";
    UUID targetUniverseUUID = UUID.randomUUID();
    Universe targetUniverse = createUniverse(targetUniverseName, targetUniverseUUID);

    String configName = "XClusterConfig";
    createXClusterRequestParams =
        Json.newObject()
            .put("name", configName)
            .put("sourceUniverseUUID", mainUniverseUUID.toString())
            .put("targetUniverseUUID", targetUniverseUUID.toString());

    namespace1Name = "ycql-namespace1";
    namespace1Id = UUID.randomUUID().toString();
    exampleTableID1 = "000030af000030008000000000004000";
    exampleTable1Name = "exampleTable1";
    exampleTables = new HashSet<>();
    exampleTables.add(exampleTableID1);

    ArrayNode tables = Json.newArray();
    for (String table : exampleTables) {
      tables.add(table);
    }
    createXClusterRequestParams.putArray("tables").addAll(tables);

    YBClientApi mockClient = mock(YBClientApi.class);
    when(mockService.getUniverseClient(any())).thenReturn(mockClient);
    GetTableSchemaResponse mockTableSchemaResponseTable1 =
        new GetTableSchemaResponse(
            0,
            "",
            new Schema(Collections.emptyList()),
            namespace1Name,
            "exampleTableID1",
            exampleTableID1,
            null,
            true,
            CommonTypes.TableType.YQL_TABLE_TYPE,
            Collections.emptyList(),
            false);

    try {
      lenient()
          .when(mockClient.getTableSchemaByUUID(exampleTableID1))
          .thenReturn(mockTableSchemaResponseTable1);
      GetMasterClusterConfigResponse fakeClusterConfigResponse =
          new GetMasterClusterConfigResponse(
              0, "", CatalogEntityInfo.SysClusterConfigEntryPB.getDefaultInstance(), null);
      lenient().when(mockClient.getMasterClusterConfig()).thenReturn(fakeClusterConfigResponse);
    } catch (Exception ignored) {
    }

    String xClusterApiEndpoint = "/api/customers/" + customer.getUuid() + "/xcluster_configs";

    ListTablesResponse mockListTablesResponse = mock(ListTablesResponse.class);
    List<MasterDdlOuterClass.ListTablesResponsePB.TableInfo> tableInfoList = new ArrayList<>();
    // Adding table 1.
    MasterDdlOuterClass.ListTablesResponsePB.TableInfo.Builder table1TableInfoBuilder =
        MasterDdlOuterClass.ListTablesResponsePB.TableInfo.newBuilder();
    table1TableInfoBuilder.setTableType(CommonTypes.TableType.YQL_TABLE_TYPE);
    table1TableInfoBuilder.setId(ByteString.copyFromUtf8(exampleTableID1));
    table1TableInfoBuilder.setName(exampleTable1Name);
    table1TableInfoBuilder.setNamespace(
        MasterTypes.NamespaceIdentifierPB.newBuilder()
            .setName(namespace1Name)
            .setId(ByteString.copyFromUtf8(namespace1Id))
            .build());
    tableInfoList.add(table1TableInfoBuilder.build());
    try {
      when(mockListTablesResponse.getTableInfoList()).thenReturn(tableInfoList);
      when(mockClient.getTablesList(eq(null), anyBoolean(), eq(null)))
          .thenReturn(mockListTablesResponse);
    } catch (Exception e) {
      e.printStackTrace();
    }

    ObjectNode bodyJson = Json.newObject();
    bodyJson.put("skipReleases", true);

    Result result =
        doRequestWithAuthTokenAndBody(
            "POST", xClusterApiEndpoint, user.createAuthToken(), createXClusterRequestParams);
    assertOk(result);

    result = assertPlatformException(() -> detachUniverse(bodyJson));
    assertEquals(METHOD_NOT_ALLOWED, result.status());
  }

  @Test
  public void testInvalidUpdateInProgressDetach() {
    ObjectNode bodyJson = Json.newObject();
    bodyJson.put("skipReleases", true);
    Universe.saveDetails(
        mainUniverseUUID,
        (universe) -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          universeDetails.updateInProgress = true;
          universe.setUniverseDetails(universeDetails);
        });
    Result result = assertPlatformException(() -> detachUniverse(bodyJson));
    assertEquals(BAD_REQUEST, result.status());
  }

  @Test
  public void testDetachSuccessAWS() throws Exception {

    // Add universe config as it has @JsonIgnore annotation.
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;
          TestUtils.existingProviderInitializer(userIntent)
              .setProviderUUID(defaultProvider.getUuid())
              .setProviderType(Common.CloudType.aws);
          universe.getUniverseDetails().upsertPrimaryCluster(userIntent, null, null);
          universe.setUniverseDetails(universeDetails);
          universe.updateConfig(config);
        };
    mainUniverse = Universe.saveDetails(mainUniverse.getUniverseUUID(), updater);

    // Ignore software releases/ybc releases.
    ObjectNode bodyJson = Json.newObject();
    bodyJson.put("skipReleases", true);

    // Detach universe and save to tarball.
    Result result = detachUniverse(bodyJson);
    assertEquals(OK, result.status());
    byte[] detachUniverseContent = contentAsBytes(result, mat).toArray();
    String specName = AttachDetachSpec.generateSpecName(true);
    String tarFileBase = "/tmp/" + specName;
    String tarFileLocation = tarFileBase + ".tar.gz";
    File tarFile = new File(tarFileLocation);
    FileUtils.writeByteArrayToFile(tarFile, detachUniverseContent);
    mainUniverse = Universe.getOrBadRequest(mainUniverse.getUniverseUUID());

    // Extract tarball and validate required files exist.
    Util.extractFilesFromTarGZ(tarFile.toPath(), tarFileBase);
    File specFolder = new File(tarFileBase);
    File universeJsonFile = new File(tarFileBase + "/attach-detach-spec.json");
    File accessKeyFolder = new File(tarFileBase + "/keys");
    assertTrue(specFolder.exists());
    assertTrue(universeJsonFile.exists());
    assertTrue(accessKeyFolder.exists() && accessKeyFolder.isDirectory());

    // Validate that universe is locked.
    assertEquals(true, mainUniverse.getUniverseDetails().updateInProgress);
    assertEquals(false, mainUniverse.getUniverseDetails().updateSucceeded);

    // Parse json file.
    ObjectMapper mapper = Json.mapper();
    JsonNode specJson = mapper.readTree(universeJsonFile);

    // Assert provider information is retained.
    JsonNode providerJson = specJson.get("provider");
    UUID expectedProviderUUID = defaultProvider.getUuid();
    AccessKey expectedAccessKey = defaultProvider.getAllAccessKeys().get(0);
    String expectedKeyCode = expectedAccessKey.getIdKey().keyCode;
    String expectedPublicKey = expectedAccessKey.getKeyInfo().publicKey;
    String expectedPrivateKey = expectedAccessKey.getKeyInfo().privateKey;
    assertEquals(expectedProviderUUID.toString(), providerJson.get("uuid").textValue());
    JsonNode cloudInfoJson = providerJson.get("details").get("cloudInfo");
    assertEquals(
        defaultProvider.getDetails().getCloudInfo().aws.awsAccessKeyID,
        cloudInfoJson.get("aws").get("awsAccessKeyID").textValue());
    assertEquals(
        defaultProvider.getDetails().getCloudInfo().aws.awsAccessKeySecret,
        cloudInfoJson.get("aws").get("awsAccessKeySecret").textValue());
    JsonNode accessKeyJson = providerJson.get("allAccessKeys").get(0);
    assertEquals(expectedKeyCode, accessKeyJson.get("idKey").get("keyCode").textValue());
    JsonNode keyInfoJson = accessKeyJson.get("keyInfo");
    assertEquals(expectedPublicKey, keyInfoJson.get("publicKey").textValue());
    assertEquals(expectedPrivateKey, keyInfoJson.get("privateKey").textValue());

    // Assert universe information.
    JsonNode universeJson = specJson.get("universe");
    assertEquals(
        mainUniverse.getUniverseUUID().toString(), universeJson.get("universeUUID").textValue());
    assertEquals(
        Boolean.valueOf(mainUniverse.getConfig().get("takeBackups")),
        specJson.get("universeConfig").get("takeBackups").asBoolean());
    assertEquals(
        mainUniverse.getUniverseDetails().updateInProgress,
        universeJson.get("universeDetails").get("updateInProgress").asBoolean());
    assertEquals(
        mainUniverse.getUniverseDetails().updateSucceeded,
        universeJson.get("universeDetails").get("updateSucceeded").asBoolean());

    // Assert source platform paths.
    JsonNode oldPlatformPaths = specJson.get("oldPlatformPaths");
    assertEquals(
        confGetter.getStaticConf().getString("yb.storage.path"),
        oldPlatformPaths.get("storagePath").textValue());
    assertEquals(
        confGetter.getStaticConf().getString("yb.releases.path"),
        oldPlatformPaths.get("releasesPath").textValue());

    // Delete all existing entities and files.
    File expectedPublicKeyFile = new File(expectedPublicKey);
    File expectedPrivateKeyFile = new File(expectedPublicKey);
    expectedPublicKeyFile.delete();
    expectedPrivateKeyFile.delete();
    defaultProvider.delete();
    mainUniverse.delete();
    assertThrows(
        PlatformServiceException.class,
        () -> AccessKey.getOrBadRequest(expectedProviderUUID, expectedKeyCode));
    assertThrows(
        PlatformServiceException.class, () -> Provider.getOrBadRequest(expectedProviderUUID));
    assertThrows(PlatformServiceException.class, () -> Universe.getOrBadRequest(mainUniverseUUID));

    // Import universe spec tarball.
    List<Http.MultipartFormData.Part<Source<org.apache.pekko.util.ByteString, ?>>> bodyData =
        new ArrayList<>();
    Source<org.apache.pekko.util.ByteString, ?> uploadedFile = FileIO.fromFile(tarFile);
    bodyData.add(
        new Http.MultipartFormData.FilePart<>(
            "spec", "test.tar.gz", "application/gzip", uploadedFile));
    result = attachUniverse(bodyData);
    assertEquals(OK, result.status());

    // Verify that all files exist.
    assertTrue(expectedPublicKeyFile.exists());
    assertTrue(expectedPrivateKeyFile.exists());

    // Verify all entities exist.
    assertTrue(Universe.maybeGet(mainUniverseUUID).isPresent());
    assertTrue(Provider.maybeGet(expectedProviderUUID).isPresent());

    // Assert provider information is retained.
    Provider importedProvider = Provider.getOrBadRequest(expectedProviderUUID);
    assertEquals(importedProvider.getAllAccessKeys().size(), 1);
    AccessKey importedAccessKey = importedProvider.getAllAccessKeys().get(0);
    assertEquals(expectedKeyCode, importedAccessKey.getIdKey().keyCode);
    assertEquals(expectedPublicKey, importedAccessKey.getKeyInfo().publicKey);
    assertEquals(expectedPrivateKey, importedAccessKey.getKeyInfo().privateKey);
    // Provider sensitive information.
    assertEquals(
        defaultProvider.getDetails().getCloudInfo().aws.awsAccessKeyID,
        importedProvider.getDetails().getCloudInfo().aws.awsAccessKeyID);
    assertEquals(
        defaultProvider.getDetails().getCloudInfo().aws.awsAccessKeySecret,
        importedProvider.getDetails().getCloudInfo().aws.awsAccessKeySecret);

    // Assert universe information is retained.
    Universe importedUniverse = Universe.getOrBadRequest(mainUniverseUUID);
    assertEquals(
        Boolean.valueOf(mainUniverse.getConfig().get("takeBackups")),
        Boolean.valueOf(importedUniverse.getConfig().get("takeBackups")));
    assertEquals(false, importedUniverse.getUniverseDetails().updateInProgress);
    assertEquals(true, importedUniverse.getUniverseDetails().updateSucceeded);
  }

  @Test
  public void testDeleteMetadataRemovesUniverseMetrics() {
    MetricKey key = universeMetric(mainUniverse);
    Result result =
        doRequestWithAuthToken(
            "POST",
            "/api/customers/"
                + customer.getUuid()
                + "/universes/"
                + mainUniverseUUID
                + "/delete_metadata",
            authToken);
    assertOk(result);
    assertNull(metricService.get(key));
  }

  @Test
  public void testV2DeleteMetadataRemovesUniverseMetrics() {
    mainUniverse =
        Universe.saveDetails(
            mainUniverseUUID,
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.universeDetached = true;
              details.getPrimaryCluster().userIntent.ybSoftwareVersion = "2024.2.0.0-b2";
              u.setUniverseDetails(details);
            });
    MetricKey key = universeMetric(mainUniverse);
    Result result =
        doRequestWithAuthToken(
            "DELETE",
            "/api/v2/customers/"
                + customer.getUuid()
                + "/universes/"
                + mainUniverseUUID
                + "/attach-detach-metadata",
            authToken);
    assertOk(result);
    assertNull(metricService.get(key));
  }

  @Test
  public void testV2DetachAttachProviderSpecification() throws Exception {
    useProviderSpecifications(defaultProvider);
    enableMulticloud();
    UUID providerUUID = defaultProvider.getUuid();
    detachAndAttachV2();

    assertTrue(Provider.maybeGet(providerUUID).isPresent());
    Universe imported = Universe.getOrBadRequest(mainUniverseUUID);
    assertEquals(2, imported.getUniverseDetails().clusters.size());
    for (Cluster cluster : imported.getUniverseDetails().clusters) {
      assertTrue(cluster.userIntent.isMulticloudSupport());
      assertEquals(Set.of(providerUUID), cluster.userIntent.getAllProviderUUIDs());
    }
  }

  // A universe from a YBA without multicloud is stored as ProviderSpecification on attach.
  @Test
  public void testV2AttachConvertsLegacySchemaWhenMulticloudEnabled() throws Exception {
    prepareForV2Detach(
        details -> {
          UserIntent intent = details.getPrimaryCluster().userIntent;
          intent.provider = defaultProvider.getUuid().toString();
          intent.providerType = defaultProvider.getCloudCode();
          intent.instanceType = "c5.large";
          intent.providerSpecifications = null;
        });
    assertFalse(
        mainUniverse.getUniverseDetails().getPrimaryCluster().userIntent.isMulticloudSupport());
    enableMulticloud();
    UUID providerUUID = defaultProvider.getUuid();
    detachAndAttachV2();

    UserIntent intent =
        Universe.getOrBadRequest(mainUniverseUUID)
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent;
    assertTrue(intent.isMulticloudSupport());
    assertNull(intent.provider);
    assertEquals(Set.of(providerUUID), intent.getAllProviderUUIDs());
    assertEquals(
        "c5.large",
        intent
            .providerSpecifications
            .get(0)
            .getNodesSpecs()
            .getTserverSpecification()
            .getInstanceType());
  }

  @Test
  public void testAttachClusterWithMultipleProvidersFailsWhenMulticloudDisabled() throws Exception {
    attachClusterWithMultipleProvidersFails(false);
  }

  @Test
  public void testAttachClusterWithMultipleProvidersFailsWhenMulticloudEnabled() throws Exception {
    attachClusterWithMultipleProvidersFails(true);
  }

  /**
   * Specs from YBA versions whose v1 export checked only the primary's provider can hold a read
   * replica that spans providers; the spec carries only one of them, so attach must reject it.
   */
  private void attachClusterWithMultipleProvidersFails(boolean multicloud) throws Exception {
    Provider otherProvider =
        Provider.create(
            customer.getUuid(),
            UUID.randomUUID(),
            Common.CloudType.gcp,
            "gcp-test-provider",
            new ProviderDetails());
    useProviderSpecifications(defaultProvider);

    Result result = detachUniverse(Json.newObject().put("skipReleases", true));
    assertEquals(OK, result.status());
    File specDir = Files.createTempDirectory("attach-detach-spec").toFile();
    File tarFile = new File(specDir.getPath() + ".tar.gz");
    tarFile.deleteOnExit();
    FileUtils.writeByteArrayToFile(tarFile, contentAsBytes(result, mat).toArray());
    Util.extractFilesFromTarGZ(tarFile.toPath(), specDir.getPath());
    File specFile = new File(specDir, "attach-detach-spec.json");
    ObjectNode specJson = (ObjectNode) Json.mapper().readTree(specFile);
    UserIntent otherIntent = new UserIntent();
    setProviderSpecification(otherIntent, otherProvider);
    for (JsonNode cluster : specJson.get("universe").get("universeDetails").get("clusters")) {
      if (ClusterType.ASYNC.name().equals(cluster.get("clusterType").asText())) {
        ((ArrayNode) cluster.get("userIntent").get("providerSpecifications"))
            .add(Json.toJson(otherIntent.providerSpecifications.get(0)));
      }
    }
    Json.mapper().writeValue(specFile, specJson);
    try (TarArchiveOutputStream tarOS =
        new TarArchiveOutputStream(new GZIPOutputStream(new FileOutputStream(tarFile)))) {
      for (File file : specDir.listFiles()) {
        Util.addFilesToTarGZ(file.getPath(), "", tarOS);
      }
    }
    FileUtils.deleteDirectory(specDir);
    UUID providerUUID = defaultProvider.getUuid();
    mainUniverse.delete();
    defaultProvider.delete();
    if (multicloud) {
      enableMulticloud();
    }

    List<Http.MultipartFormData.Part<Source<org.apache.pekko.util.ByteString, ?>>> bodyData =
        new ArrayList<>();
    bodyData.add(
        new Http.MultipartFormData.FilePart<>(
            "spec", "test.tar.gz", "application/gzip", FileIO.fromFile(tarFile)));
    result = assertPlatformException(() -> attachUniverse(bodyData));
    assertEquals(BAD_REQUEST, result.status());
    assertFalse(Universe.maybeGet(mainUniverseUUID).isPresent());
    assertFalse(Provider.maybeGet(providerUUID).isPresent());
  }

  @Test
  public void testDetachMultipleProvidersFails() {
    Provider otherProvider =
        Provider.create(
            customer.getUuid(),
            UUID.randomUUID(),
            Common.CloudType.gcp,
            "gcp-test-provider",
            new ProviderDetails());
    useProviderSpecifications(otherProvider);

    Result result =
        assertPlatformException(() -> detachUniverse(Json.newObject().put("skipReleases", true)));
    assertEquals(BAD_REQUEST, result.status());
    assertFalse(Universe.getOrBadRequest(mainUniverseUUID).getUniverseDetails().updateInProgress);
  }

  // The spec carries one provider, so a read replica on another provider can't be detached.
  @Test
  public void testV2DetachMultipleProvidersFails() {
    Provider otherProvider =
        Provider.create(
            customer.getUuid(),
            UUID.randomUUID(),
            Common.CloudType.gcp,
            "gcp-test-provider",
            new ProviderDetails());
    useProviderSpecifications(otherProvider);

    Result result = assertPlatformException(this::detachUniverseV2);
    assertEquals(BAD_REQUEST, result.status());
    assertFalse(Universe.getOrBadRequest(mainUniverseUUID).getUniverseDetails().updateInProgress);
  }

  /**
   * Stores the main universe in the provider specification schema, with a read replica on {@code
   * readReplicaProvider} and the primary on the default provider.
   */
  private void useProviderSpecifications(Provider readReplicaProvider) {
    prepareForV2Detach(
        details -> {
          UserIntent primaryIntent = details.getPrimaryCluster().userIntent;
          UserIntent readReplicaIntent = primaryIntent.clone();
          setProviderSpecification(primaryIntent, defaultProvider);
          setProviderSpecification(readReplicaIntent, readReplicaProvider);
          details.clusters.add(new Cluster(ClusterType.ASYNC, readReplicaIntent));
        });
  }

  private void enableMulticloud() {
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .globalRuntimeConf()
        .setValue("yb.multicloud.enabled", "true");
  }

  /** Makes the main universe detachable through v2, then applies {@code customizer}. */
  private void prepareForV2Detach(Consumer<UniverseDefinitionTaskParams> customizer) {
    mainUniverse =
        Universe.saveDetails(
            mainUniverseUUID,
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.ybSoftwareVersion = "2024.2.0.0-b2";
              // Detach and attach update the consistency table through a live tserver; the
              // mocked master leader is at 1.2.3.4.
              NodeDetails node = new NodeDetails();
              node.nodeName = "host-n1";
              node.cloudInfo = new CloudSpecificInfo();
              node.cloudInfo.private_ip = "1.2.3.4";
              node.isMaster = true;
              node.isTserver = true;
              node.state = NodeDetails.NodeState.Live;
              node.placementUuid = details.getPrimaryCluster().uuid;
              node.azUuid = defaultAZ1.getUuid();
              details.nodeDetailsSet.add(node);
              customizer.accept(details);
              u.setUniverseDetails(details);
            });
  }

  /** Detaches the main universe through v2, deletes it and its provider, and attaches it back. */
  private void detachAndAttachV2() throws Exception {
    // Attach requires this YBA's version to match the source's YugawareMetadata version.
    YugawareProperty.addConfigProperty(
        ConfigHelper.ConfigType.SoftwareVersion.name(),
        Json.newObject().put("version", "2024.2.0.0-b1"),
        "Software Version");
    // Stands in for the universe's consistency table, which detach and attach hand over.
    AtomicReference<UUID> owner = new AtomicReference<>(yugawareUuid);
    doAnswer(invocation -> consistencyInfo(owner.get()))
        .when(mockYsqlQueryExecutor)
        .getConsistencyInfo(any());

    Result result = detachUniverseV2();
    assertEquals(OK, result.status());
    owner.set(AttachDetachSpec.DETACHED_UNIVERSE_UUID);
    File tarFile = File.createTempFile("attach-detach-spec", ".tar.gz");
    tarFile.deleteOnExit();
    FileUtils.writeByteArrayToFile(tarFile, contentAsBytes(result, mat).toArray());

    mainUniverse.delete();
    defaultProvider.delete();

    List<Http.MultipartFormData.Part<Source<org.apache.pekko.util.ByteString, ?>>> bodyData =
        new ArrayList<>();
    bodyData.add(
        new Http.MultipartFormData.FilePart<>(
            "downloaded_spec_file", "test.tar.gz", "application/gzip", FileIO.fromFile(tarFile)));
    assertOk(
        doRequestWithAuthTokenAndMultipartData(
            "POST", v2Endpoint("attach"), authToken, bodyData, mat));
  }

  private static void setProviderSpecification(UserIntent userIntent, Provider provider) {
    ProviderSpecification spec = new ProviderSpecification();
    spec.setProviderUUID(provider.getUuid());
    spec.setProviderType(provider.getCloudCode());
    spec.setNodesSpecs(
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(
                HierarchicalNodesSpec.NodeSpec.builder().instanceType("c5.large").build())
            .build());
    userIntent.providerSpecifications = new ArrayList<>(List.of(spec));
    userIntent.provider = null;
    userIntent.providerType = null;
  }

  private static YsqlQueryExecutor.ConsistencyInfoResp consistencyInfo(UUID ywUuid)
      throws ReflectiveOperationException {
    YsqlQueryExecutor.ConsistencyInfoResp consistencyInfo =
        new YsqlQueryExecutor.ConsistencyInfoResp();
    java.lang.reflect.Field ywUuidField =
        YsqlQueryExecutor.ConsistencyInfoResp.class.getDeclaredField("ywUuid");
    ywUuidField.setAccessible(true);
    ywUuidField.set(consistencyInfo, ywUuid);
    return consistencyInfo;
  }

  private Result detachUniverseV2() {
    return doRequestWithAuthTokenAndBody(
        "POST", v2Endpoint("detach"), authToken, Json.newObject().put("skip_releases", true));
  }

  private String v2Endpoint(String action) {
    return "/api/v2/customers/"
        + customer.getUuid()
        + "/universes/"
        + mainUniverseUUID
        + "/"
        + action;
  }

  private MetricKey universeMetric(Universe universe) {
    metricService.setOkStatusMetric(
        MetricService.buildMetricTemplate(PlatformMetrics.UNIVERSE_EXISTS, universe));
    MetricKey key =
        MetricKey.builder()
            .customerUuid(customer.getUuid())
            .name(PlatformMetrics.UNIVERSE_EXISTS.getMetricName())
            .sourceUuid(universe.getUniverseUUID())
            .build();
    assertNotNull(metricService.get(key));
    return key;
  }

  private Result detachUniverse(JsonNode bodyJson) {
    return doRequestWithAuthTokenAndBody("POST", detachEndpoint, authToken, bodyJson);
  }

  private Result attachUniverse(
      List<Http.MultipartFormData.Part<Source<org.apache.pekko.util.ByteString, ?>>> bodyData) {
    return doRequestWithMultipartData("POST", attachEndpoint, bodyData, mat);
  }
}
