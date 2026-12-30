package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.common.ApiUtils.getTestUserIntent;
import static com.yugabyte.yw.common.AssertHelper.assertAuditEntry;
import static com.yugabyte.yw.common.AssertHelper.assertBadRequest;
import static com.yugabyte.yw.common.AssertHelper.assertErrorResponse;
import static com.yugabyte.yw.common.AssertHelper.assertOk;
import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static com.yugabyte.yw.common.AssertHelper.assertValue;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.common.PlacementInfoUtil.getAzUuidToNumNodes;
import static com.yugabyte.yw.common.PlacementInfoUtil.updateUniverseDefinition;
import static com.yugabyte.yw.common.RedactingService.SECRET_REPLACEMENT;
import static com.yugabyte.yw.forms.UniverseConfigureTaskParams.ClusterOperationType.CREATE;
import static com.yugabyte.yw.forms.UniverseConfigureTaskParams.ClusterOperationType.EDIT;
import static org.hamcrest.CoreMatchers.allOf;
import static org.hamcrest.CoreMatchers.equalTo;
import static org.hamcrest.CoreMatchers.notNullValue;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.test.Helpers.contentAsString;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.fasterxml.jackson.databind.type.TypeFactory;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseDefinitionTaskBase;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.ProviderInitializer;
import com.yugabyte.yw.common.TestHelper;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.forms.UpgradeParams;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeTaskType;
import com.yugabyte.yw.models.AccessKey;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.BiConsumer;
import java.util.function.Consumer;
import java.util.stream.Collectors;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import lombok.extern.slf4j.Slf4j;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import play.libs.Json;
import play.mvc.Result;

@RunWith(JUnitParamsRunner.class)
@Slf4j
public class UniverseUiOnlyControllerTest extends UniverseCreateControllerTestBase {

  private static final String LDAP_HBA =
      "host all all 0.0.0.0/0 ldap ldapbindpasswd=dummy-hba-pass";

  @Override
  public Result sendCreateRequest(ObjectNode bodyJson) {
    return doRequestWithAuthTokenAndBody(
        "POST", "/api/customers/" + customer.getUuid() + "/universes", authToken, bodyJson);
  }

  @Override
  public Result sendCreateRequestWithNodeDetailsSet(ObjectNode bodyJson) {
    return doRequestWithAuthTokenAndBody(
        "POST", "/api/customers/" + customer.getUuid() + "/universes", authToken, bodyJson);
  }

  @Override
  public Result sendPrimaryCreateConfigureRequest(ObjectNode bodyJson) {
    bodyJson.put("currentClusterType", "PRIMARY");
    bodyJson.put("clusterOperation", "CREATE");
    return sendOldApiConfigureRequest(bodyJson);
  }

  @Override
  public Result sendPrimaryEditConfigureRequest(ObjectNode bodyJson) {
    bodyJson.put("currentClusterType", "PRIMARY");
    bodyJson.put("clusterOperation", "EDIT");
    return sendOldApiConfigureRequest(bodyJson);
  }

  public Result sendAsyncCreateConfigureRequest(ObjectNode topJson) {
    topJson.put("currentClusterType", "ASYNC");
    topJson.put("clusterOperation", "CREATE");
    return sendOldApiConfigureRequest(topJson);
  }

  public Result sendOldApiConfigureRequest(ObjectNode topJson) {
    return doRequestWithAuthTokenAndBody(
        "POST", "/api/customers/" + customer.getUuid() + "/universe_configure", authToken, topJson);
  }

  @Override
  protected JsonNode getUniverseJson(Result universeCreateResponse) {
    return Json.parse(contentAsString(universeCreateResponse));
  }

  @Override
  protected JsonNode getUniverseDetailsJson(Result universeConfigureResponse) {
    return Json.parse(contentAsString(universeConfigureResponse));
  }

  /** Migrated to {@link UniverseControllerTest#testUniverseFindByName(String, int)} */
  @Test
  @Parameters({
    "FakeUniverse, 0",
    "TestUniverse, 1",
  })
  public void testFind(String name, int expected) {
    createUniverse("TestUniverse", customer.getId());
    String url = "/api/customers/" + customer.getUuid() + "/universes/find?name=" + name;
    Result result = doRequestWithAuthToken("GET", url, authToken);

    JsonNode json = Json.parse(contentAsString(result));
    assertTrue(json.isArray());
    assertEquals(expected, json.size());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testConfigureInvalidParams() {
    ObjectNode bodyJson = Json.newObject();
    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", "Foo_Bar")
            .put("replicationFactor", 3)
            .put("numNodes", 3)
            .put("provider", UUID.randomUUID().toString());
    ArrayNode regionList = Json.newArray().add(UUID.randomUUID().toString());
    userIntentJson.set("regionList", regionList);
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.put("clusterOperation", "CREATE");

    Result result = assertPlatformException(() -> sendOldApiConfigureRequest(bodyJson));
    assertBadRequest(result, "currentClusterType");

    bodyJson.remove("clusterOperation");
    bodyJson.put("currentClusterType", "PRIMARY");
    result = assertPlatformException(() -> sendOldApiConfigureRequest(bodyJson));
    assertBadRequest(result, "clusterOperation");
  }

  @Test
  public void testConfigureCreateWithReadOnlyClusters() {
    Provider p = ModelFactory.awsProvider(customer);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");

    Region rReadOnly = Region.create(p, "region-readOnly-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(rReadOnly, "az-readOnly-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(rReadOnly, "az-readOnly-2", "PlacementAZ 2", "subnet-2");
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.nodePrefix = "univWithReadOnlyCreate";
    UUID readOnlyUuid0 = UUID.randomUUID();
    UUID readOnlyUuid1 = UUID.randomUUID();
    taskParams.upsertPrimaryCluster(getTestUserIntent(r, p, i, 5), null, null);
    taskParams.upsertCluster(getTestUserIntent(rReadOnly, p, i, 5), null, null, readOnlyUuid0);
    taskParams.upsertCluster(getTestUserIntent(rReadOnly, p, i, 5), null, null, readOnlyUuid1);

    PlacementInfoUtil.updateUniverseDefinition(
        taskParams, customer.getId(), taskParams.getPrimaryCluster().uuid, CREATE);
    PlacementInfoUtil.updateUniverseDefinition(taskParams, customer.getId(), readOnlyUuid0, CREATE);
    PlacementInfoUtil.updateUniverseDefinition(taskParams, customer.getId(), readOnlyUuid1, CREATE);

    UniverseDefinitionTaskParams.Cluster primaryCluster = taskParams.getPrimaryCluster();
    List<PlacementInfo.PlacementAZ> azList =
        primaryCluster.placementInfo.cloudList.get(0).regionList.get(0).azList;
    assertEquals(azList.size(), 2);

    UniverseDefinitionTaskParams.Cluster readOnlyCluster0 =
        taskParams.getClusterByUuid(readOnlyUuid0);
    azList = readOnlyCluster0.placementInfo.cloudList.get(0).regionList.get(0).azList;
    assertEquals(azList.size(), 2);

    UniverseDefinitionTaskParams.Cluster readOnlyCluster1 =
        taskParams.getClusterByUuid(readOnlyUuid1);
    azList = readOnlyCluster1.placementInfo.cloudList.get(0).regionList.get(0).azList;
    assertEquals(azList.size(), 2);

    Map<UUID, Integer> azUUIDToNumNodeMap = getAzUuidToNumNodes(primaryCluster.placementInfo);
    Map<UUID, Integer> azUUIDToNumNodeMapReadOnly0 =
        getAzUuidToNumNodes(readOnlyCluster0.placementInfo);
    Map<UUID, Integer> azUUIDToNumNodeMapReadOnly1 =
        getAzUuidToNumNodes(readOnlyCluster1.placementInfo);
    for (Map.Entry<UUID, Integer> entry : azUUIDToNumNodeMapReadOnly0.entrySet()) {
      UUID uuid = entry.getKey();
      int numNodes = entry.getValue();
      if (azUUIDToNumNodeMap.containsKey(uuid)) {
        int prevNumNodes = azUUIDToNumNodeMap.get(uuid);
        azUUIDToNumNodeMap.put(uuid, prevNumNodes + numNodes);
      } else {
        azUUIDToNumNodeMap.put(uuid, numNodes);
      }
    }
    for (Map.Entry<UUID, Integer> entry : azUUIDToNumNodeMapReadOnly1.entrySet()) {
      UUID uuid = entry.getKey();
      int numNodes = entry.getValue();
      if (azUUIDToNumNodeMap.containsKey(uuid)) {
        int prevNumNodes = azUUIDToNumNodeMap.get(uuid);
        azUUIDToNumNodeMap.put(uuid, prevNumNodes + numNodes);
      } else {
        azUUIDToNumNodeMap.put(uuid, numNodes);
      }
    }
    ObjectNode topJson = (ObjectNode) Json.toJson(taskParams);
    Result result = sendAsyncCreateConfigureRequest(topJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertTrue(json.get("nodeDetailsSet").isArray());
    ArrayNode nodeDetailJson = (ArrayNode) json.get("nodeDetailsSet");
    assertEquals(15, nodeDetailJson.size());
    assertTrue(areConfigObjectsEqual(nodeDetailJson, azUUIDToNumNodeMap));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testConfigureEditOnPremInvalidNodeAZCombo_fail() {
    Provider p = ModelFactory.newProvider(customer, Common.CloudType.onprem);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone az2 = AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");

    List<AvailabilityZone> azList = new ArrayList<>();
    azList.add(az1);
    azList.add(az2);

    UniverseDefinitionTaskParams taskParams = setupOnPremTestData(6, p, r, azList);

    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "type.small", 10, 5.5, new InstanceType.InstanceTypeDetails());

    taskParams.nodePrefix = "test_uni";
    UniverseDefinitionTaskParams.UserIntent userIntent = getTestUserIntent(r, p, i, 5);
    TestUtils.existingProviderInitializer(userIntent)
        .setProviderType(Common.CloudType.onprem)
        .setInstanceType("type.small");
    userIntent.universeName = "megauniverse";
    taskParams.upsertPrimaryCluster(userIntent, null, null);
    UniverseDefinitionTaskParams.Cluster primaryCluster = taskParams.getPrimaryCluster();
    updateUniverseDefinition(taskParams, customer.getId(), primaryCluster.uuid, CREATE);

    Universe.create(taskParams, customer.getId());

    // Set the nodes state to inUse
    int k = 0;
    for (NodeInstance ni : NodeInstance.listByProvider(p.getUuid())) {
      if (k < 5) {
        k++;
        ni.setState(NodeInstance.State.USED);
        ni.save();
      } else {
        break;
      }
    }

    // Simulate a running universe by setting existing nodes to Live state.
    for (NodeDetails nd : taskParams.nodeDetailsSet) {
      nd.state = NodeState.Live;
    }

    PlacementInfo placementInfo = taskParams.getPrimaryCluster().placementInfo;
    placementInfo.azStream().findFirst().get().numNodesInAZ += 7;
    taskParams.userAZSelected = true;
    // HERE
    ObjectNode topJson = (ObjectNode) Json.toJson(taskParams);
    Result result = assertPlatformException(() -> sendPrimaryEditConfigureRequest(topJson));
    assertBadRequest(
        result,
        "Couldn't find 12 node(s) of type type.small in PlacementAZ 1 zone (1 free and 5 currently"
            + " occupied)");
    assertAuditEntry(0, customer.getUuid());
  }

  // configure (EDIT) keeps the universe's port for every port that the request leaves out.
  @Test
  public void testConfigureEditKeepsPortsTheRequestLeavesOut() {
    Provider p = ModelFactory.awsProvider(customer);
    Universe u = createUniverse(customer.getId());
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());
    UniverseDefinitionTaskParams utd = new UniverseDefinitionTaskParams();
    utd.setUniverseUUID(u.getUniverseUUID());
    UniverseDefinitionTaskParams.UserIntent ui = getTestUserIntent(r, p, i, 3);
    ui.universeName = u.getName();
    ui.ybSoftwareVersion = "1.0";
    utd.upsertPrimaryCluster(ui, null, null);
    PlacementInfoUtil.updateUniverseDefinition(
        utd,
        customer.getId(),
        utd.getPrimaryCluster().uuid,
        UniverseConfigureTaskParams.ClusterOperationType.CREATE);
    utd.communicationPorts.otelCollectorMetricsPort = 8899;
    utd.communicationPorts.masterHttpPort = 7011;
    Universe.saveDetails(u.getUniverseUUID(), universe -> universe.setUniverseDetails(utd));
    u = Universe.getOrBadRequest(u.getUniverseUUID());

    ObjectNode editJson = (ObjectNode) Json.toJson(u.getUniverseDetails());
    editJson.set("communicationPorts", Json.newObject().put("masterHttpPort", 7012));
    Result result = sendPrimaryEditConfigureRequest(editJson);
    assertOk(result);
    JsonNode ports = Json.parse(contentAsString(result)).get("communicationPorts");
    assertEquals(7012, ports.get("masterHttpPort").asInt());
    assertEquals(8899, ports.get("otelCollectorMetricsPort").asInt());

    // Ports that are not a JSON object give 400, not the universe's ports.
    editJson.put("communicationPorts", "abc");
    result = assertPlatformException(() -> sendPrimaryEditConfigureRequest(editJson));
    assertBadRequest(result, "communicationPorts must be a JSON object.");
  }

  @Test
  public void testCustomConfigureEditWithPureExpand() {
    Provider p = ModelFactory.awsProvider(customer);
    Universe u = createUniverse(customer.getId());

    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ 3", "subnet-3");
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());

    UniverseDefinitionTaskParams utd = new UniverseDefinitionTaskParams();
    utd.setUniverseUUID(u.getUniverseUUID());
    UniverseDefinitionTaskParams.UserIntent ui = getTestUserIntent(r, p, i, 5);
    ui.universeName = u.getName();
    ui.ybSoftwareVersion = "1.0";
    ui.preferredRegion = ui.regionList.get(0);
    utd.upsertPrimaryCluster(ui, null, null);
    PlacementInfoUtil.updateUniverseDefinition(
        utd,
        customer.getId(),
        utd.getPrimaryCluster().uuid,
        UniverseConfigureTaskParams.ClusterOperationType.CREATE);
    Universe.UniverseUpdater updater = universe -> universe.setUniverseDetails(utd);
    Universe.saveDetails(u.getUniverseUUID(), updater);
    u = Universe.getOrBadRequest(u.getUniverseUUID());
    int totalNumNodesAfterExpand = 0;
    Map<UUID, Integer> azUuidToNumNodes =
        getAzUuidToNumNodes(u.getUniverseDetails().nodeDetailsSet);
    for (Map.Entry<UUID, Integer> entry : azUuidToNumNodes.entrySet()) {
      totalNumNodesAfterExpand += entry.getValue() + 1;
      azUuidToNumNodes.put(entry.getKey(), entry.getValue() + 1);
    }
    UniverseDefinitionTaskParams editTestUTD = u.getUniverseDetails();
    UniverseDefinitionTaskParams.Cluster primaryCluster = editTestUTD.getPrimaryCluster();
    primaryCluster.userIntent.numNodes = totalNumNodesAfterExpand;
    primaryCluster.placementInfo = ModelFactory.constructPlacementInfoObject(azUuidToNumNodes);

    ObjectNode editJson = (ObjectNode) Json.toJson(editTestUTD);
    Result result = sendPrimaryEditConfigureRequest(editJson);
    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertTrue(json.get("nodeDetailsSet").isArray());
    ArrayNode nodeDetailJson = (ArrayNode) json.get("nodeDetailsSet");
    assertEquals(nodeDetailJson.size(), totalNumNodesAfterExpand);
    assertTrue(areConfigObjectsEqual(nodeDetailJson, azUuidToNumNodes));
    assertAuditEntry(1, customer.getUuid());
    assertTrue(json.get("updateOptions").isArray());
    ArrayNode updateOptionsJson = (ArrayNode) json.get("updateOptions");
    assertEquals(1, updateOptionsJson.size());
    assertEquals("FULL_MOVE", updateOptionsJson.get(0).asText());
  }

  @Test
  public void testConfigureEditResetRedactsStoredLdapGFlags() {
    enableGFlagsSensitiveDataApiRedaction();
    Universe u = setUpUniverseWithLdapGFlags();
    UniverseDefinitionTaskParams taskParams = u.getUniverseDetails();
    // A reset returns the stored clusters, whatever gflags the request has.
    taskParams.getPrimaryCluster().userIntent.specificGFlags =
        SpecificGFlags.construct(Collections.emptyMap(), Collections.emptyMap());
    taskParams.resetAZConfig = true;
    Result result = sendPrimaryEditConfigureRequest((ObjectNode) Json.toJson(taskParams));
    assertOk(result);
    String body = contentAsString(result);
    assertFalse(body, body.contains("dummy-bind-pass"));
    assertFalse(body, body.contains("dummy-hba-pass"));
    JsonNode tserverGFlags =
        Json.parse(body).at("/clusters/0/userIntent/specificGFlags/perProcessFlags/value/TSERVER");
    assertEquals(SECRET_REPLACEMENT, tserverGFlags.get("ycql_ldap_bind_passwd").asText());
    assertEquals(
        LDAP_HBA.replace("dummy-hba-pass", SECRET_REPLACEMENT),
        tserverGFlags.get(GFlagsUtil.YSQL_HBA_CONF_CSV).asText());
    assertEquals(
        storedPrimaryIntent(u).specificGFlags,
        bindConfigureResponse(body, u).getPrimaryCluster().userIntent.specificGFlags);
  }

  @Test
  public void testConfigureEditResetRedactsStoredKubernetesOverrides() {
    enableGFlagsSensitiveDataApiRedaction();
    Universe u = setUpUniverseWithK8sOverrides();
    UniverseDefinitionTaskParams taskParams = u.getUniverseDetails();
    taskParams.getPrimaryCluster().userIntent.universeOverrides = null;
    taskParams.getPrimaryCluster().userIntent.azOverrides = null;
    taskParams.resetAZConfig = true;
    Result result = sendPrimaryEditConfigureRequest((ObjectNode) Json.toJson(taskParams));
    assertOk(result);
    String body = contentAsString(result);
    assertFalse(body, body.contains("dummy-ovr-pass"));
    assertFalse(body, body.contains("dummy-az-pass"));
    UserIntent stored = storedPrimaryIntent(u);
    UserIntent bound = bindConfigureResponse(body, u).getPrimaryCluster().userIntent;
    assertEquals(stored.universeOverrides, bound.universeOverrides);
    assertEquals(stored.azOverrides, bound.azOverrides);
  }

  @Test
  public void testConfigureEditReturnsChangedAzOverridesAsSent() {
    enableGFlagsSensitiveDataApiRedaction();
    Universe u = setUpUniverseWithK8sOverrides();
    UniverseDefinitionTaskParams taskParams = u.getUniverseDetails();
    String changed = K8S_AZ_OVERRIDES.replace("dummy-az-pass", "dummy-new-pass");
    taskParams.getPrimaryCluster().userIntent.azOverrides.put("az-2", changed);
    Result result = sendPrimaryEditConfigureRequest((ObjectNode) Json.toJson(taskParams));
    assertOk(result);
    String body = contentAsString(result);
    assertFalse(body, body.contains("dummy-ovr-pass"));
    assertFalse(body, body.contains("dummy-az-pass"));
    assertEquals(changed, Json.parse(body).at("/clusters/0/userIntent/azOverrides/az-2").asText());
    UserIntent bound = bindConfigureResponse(body, u).getPrimaryCluster().userIntent;
    assertEquals(Map.of("az-1", K8S_AZ_OVERRIDES, "az-2", changed), bound.azOverrides);
  }

  @Test
  public void testConfigureEditReturnsChangedGFlagsAsSent() {
    enableGFlagsSensitiveDataApiRedaction();
    Universe u = setUpUniverseWithLdapGFlags();
    UniverseDefinitionTaskParams taskParams = u.getUniverseDetails();
    SpecificGFlags requested =
        SpecificGFlags.construct(
            Collections.emptyMap(),
            Map.of(
                "ycql_ldap_bind_passwd", "dummy-new-pass", GFlagsUtil.YSQL_HBA_CONF_CSV, LDAP_HBA));
    taskParams.getPrimaryCluster().userIntent.specificGFlags = requested;
    Result result = sendPrimaryEditConfigureRequest((ObjectNode) Json.toJson(taskParams));
    assertOk(result);
    String body = contentAsString(result);
    assertEquals(
        requested, bindConfigureResponse(body, u).getPrimaryCluster().userIntent.specificGFlags);
    assertEquals(
        requested,
        Json.fromJson(
            Json.parse(body).at("/clusters/0/userIntent/specificGFlags"), SpecificGFlags.class));
  }

  @Test
  public void testConfigureReadReplicaCreateRedactsOnlyTheStoredPrimaryGFlags() {
    enableGFlagsSensitiveDataApiRedaction();
    Universe u = setUpUniverseWithLdapGFlags();
    UniverseDefinitionTaskParams taskParams = u.getUniverseDetails();
    UserIntent readOnlyIntent = taskParams.getPrimaryCluster().userIntent.clone();
    readOnlyIntent.specificGFlags =
        SpecificGFlags.construct(
            Collections.emptyMap(), Map.of("ycql_ldap_bind_passwd", "dummy-rr-pass"));
    taskParams.upsertCluster(readOnlyIntent, null, null, UUID.randomUUID());
    Result result = sendAsyncCreateConfigureRequest((ObjectNode) Json.toJson(taskParams));
    assertOk(result);
    String body = contentAsString(result);
    assertFalse(body, body.contains("dummy-bind-pass"));
    assertFalse(body, body.contains("dummy-hba-pass"));
    assertTrue(body, body.contains("dummy-rr-pass"));
    assertEquals(
        storedPrimaryIntent(u).specificGFlags,
        bindConfigureResponse(body, u).getPrimaryCluster().userIntent.specificGFlags);
  }

  @Test
  public void testConfigureRejectsAnotherCustomersUniverse() {
    Universe u = setUpUniverseWithLdapGFlags();
    UniverseDefinitionTaskParams taskParams = u.getUniverseDetails();
    taskParams.resetAZConfig = true;
    ObjectNode bodyJson = (ObjectNode) Json.toJson(taskParams);
    bodyJson.put("currentClusterType", "PRIMARY");
    bodyJson.put("clusterOperation", "EDIT");
    Customer otherCustomer = ModelFactory.testCustomer("tc2", "Test Customer 2");
    String otherAuthToken =
        ModelFactory.testUser(otherCustomer, "other@customer.com").createAuthToken();
    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "POST",
                    "/api/customers/" + otherCustomer.getUuid() + "/universe_configure",
                    otherAuthToken,
                    bodyJson));
    assertBadRequest(result, "doesn't belong to Customer");
  }

  @Test
  public void testOnPremConfigureValidAZNodeComboNonEmptyNodeDetailsSet() {
    Provider p = ModelFactory.newProvider(customer, Common.CloudType.onprem);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");

    List<AvailabilityZone> azList = new ArrayList<>();
    azList.add(az1);

    UniverseDefinitionTaskParams taskParams = setupOnPremTestData(6, p, r, azList);

    UniverseDefinitionTaskParams.Cluster primaryCluster = taskParams.getPrimaryCluster();

    updateUniverseDefinition(taskParams, customer.getId(), primaryCluster.uuid, CREATE);

    ObjectNode topJson = (ObjectNode) Json.toJson(taskParams);
    Result result = sendPrimaryCreateConfigureRequest(topJson);
    assertOk(result);
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testConfigurePartitionsWithDefaultRegion() {
    Provider p = ModelFactory.newProvider(customer, Common.CloudType.onprem);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    UniverseDefinitionTaskParams taskParams = setupOnPremTestData(6, p, r, List.of(az1));
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    updateUniverseDefinition(taskParams, customer.getId(), primaryCluster.uuid, CREATE);
    primaryCluster.placementInfo.cloudList.get(0).defaultRegion = r.getUuid();
    UniverseDefinitionTaskParams.PartitionInfo partition =
        new UniverseDefinitionTaskParams.PartitionInfo();
    partition.setName("Default");
    partition.setDefaultPartition(true);
    partition.setReplicationFactor(primaryCluster.userIntent.replicationFactor);
    partition.setPlacement(primaryCluster.placementInfo);
    primaryCluster.setPartitions(List.of(partition));

    ObjectNode topJson = (ObjectNode) Json.toJson(taskParams);
    Result result = assertPlatformException(() -> sendPrimaryCreateConfigureRequest(topJson));
    assertBadRequest(result, "Default region cannot be set for a primary cluster with partitions");
  }

  // newUI selects the partitions path in configure(); only the v2 handler may set it.
  @Test
  public void testConfigureIgnoresNewUIFromRequest() {
    Provider p = ModelFactory.newProvider(customer, Common.CloudType.onprem);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    UniverseDefinitionTaskParams taskParams = setupOnPremTestData(6, p, r, List.of(az1));
    updateUniverseDefinition(
        taskParams, customer.getId(), taskParams.getPrimaryCluster().uuid, CREATE);

    ObjectNode topJson = (ObjectNode) Json.toJson(taskParams);
    topJson.put("newUI", true);
    Result result = sendPrimaryCreateConfigureRequest(topJson);
    assertOk(result);
    assertFalse(Json.parse(contentAsString(result)).get("newUI").asBoolean());
  }

  // The cluster placement has no default region; only the partition placement does.
  private ObjectNode partitionWithDefaultRegionRequest() {
    Provider p = ModelFactory.newProvider(customer, Common.CloudType.onprem);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    UniverseDefinitionTaskParams taskParams = setupOnPremTestData(6, p, r, List.of(az1));
    Cluster primaryCluster = taskParams.getPrimaryCluster();
    primaryCluster.userIntent.universeName = "partitions-default-region";
    updateUniverseDefinition(taskParams, customer.getId(), primaryCluster.uuid, CREATE);
    PlacementInfo partitionPlacement =
        Json.fromJson(Json.toJson(primaryCluster.placementInfo), PlacementInfo.class);
    partitionPlacement.cloudList.get(0).defaultRegion = r.getUuid();
    UniverseDefinitionTaskParams.PartitionInfo partition =
        new UniverseDefinitionTaskParams.PartitionInfo();
    partition.setName("Default");
    partition.setDefaultPartition(true);
    partition.setReplicationFactor(primaryCluster.userIntent.replicationFactor);
    partition.setPlacement(partitionPlacement);
    primaryCluster.setPartitions(List.of(partition));
    return (ObjectNode) Json.toJson(taskParams);
  }

  @Test
  public void testConfigurePartitionPlacementWithDefaultRegion() {
    ObjectNode topJson = partitionWithDefaultRegionRequest();
    Result result = assertPlatformException(() -> sendPrimaryCreateConfigureRequest(topJson));
    assertBadRequest(result, "Default region cannot be set for a primary cluster with partitions");
  }

  @Test
  public void testCreatePartitionPlacementWithDefaultRegion() {
    Provider p = ModelFactory.awsProvider(customer);
    String accessKeyCode = "someKeyCode";
    AccessKey.create(p.getUuid(), accessKeyCode, new AccessKey.KeyInfo());
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());
    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", "PartitionsDefaultRegion")
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("numNodes", 3)
            .put("provider", p.getUuid().toString())
            .put("enableYSQL", "false")
            .put("accessKeyCode", accessKeyCode)
            .put("ybSoftwareVersion", "0.0.0.1-b1");
    userIntentJson.set("regionList", Json.newArray().add(r.getUuid().toString()));
    userIntentJson.set("deviceInfo", createValidDeviceInfo(Common.CloudType.aws));
    PlacementInfo placementInfo = placement(p, 2);
    ObjectNode bodyJson = Json.newObject();
    setClustersAndNodeDetailsSet(bodyJson, userIntentJson, placementInfo, i.getInstanceTypeCode());
    PlacementInfo partitionPlacement =
        Json.fromJson(Json.toJson(placementInfo), PlacementInfo.class);
    partitionPlacement.cloudList.get(0).defaultRegion = r.getUuid();
    UniverseDefinitionTaskParams.PartitionInfo partition =
        new UniverseDefinitionTaskParams.PartitionInfo();
    partition.setName("Default");
    partition.setDefaultPartition(true);
    partition.setReplicationFactor(3);
    partition.setPlacement(partitionPlacement);
    ((ObjectNode) bodyJson.get("clusters").get(0))
        .set("partitions", Json.toJson(List.of(partition)));

    Result result = assertPlatformException(() -> sendCreateRequest(bodyJson));
    assertBadRequest(result, "Default region cannot be set for a primary cluster with partitions");
    verify(mockCommissioner, never()).submit(any(TaskType.class), any());
  }

  @Test
  public void testUpdatePartitionsWithDefaultRegion() {
    Provider p = ModelFactory.awsProvider(customer);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ 3", "subnet-3");
    PlacementInfo placementInfo = placement(p);
    Universe u =
        createUniverse(
            "Test Universe", UUID.randomUUID(), customer.getId(), CloudType.aws, placementInfo);
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());

    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", u.getName())
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("numNodes", 3)
            .put("provider", p.getUuid().toString());
    userIntentJson.set("regionList", Json.newArray().add(r.getUuid().toString()));
    Cluster cluster = u.getUniverseDetails().clusters.get(0);
    PlacementInfo partitionPlacement =
        Json.fromJson(Json.toJson(placementInfo), PlacementInfo.class);
    partitionPlacement.cloudList.get(0).defaultRegion = r.getUuid();
    UniverseDefinitionTaskParams.PartitionInfo partition =
        new UniverseDefinitionTaskParams.PartitionInfo();
    partition.setName("Default");
    partition.setDefaultPartition(true);
    partition.setReplicationFactor(3);
    partition.setPlacement(partitionPlacement);
    ObjectNode clusterJson = Json.newObject();
    clusterJson.set("userIntent", userIntentJson);
    clusterJson.set("placementInfo", Json.toJson(placementInfo));
    clusterJson.set("partitions", Json.toJson(List.of(partition)));
    clusterJson.set("uuid", Json.toJson(cluster.uuid));
    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", Json.newArray().add(clusterJson));
    bodyJson.put("nodePrefix", u.getUniverseDetails().nodePrefix);
    bodyJson.set(
        "nodeDetailsSet",
        nodeDetailsSetJson(
            placementInfo, cluster.uuid, NodeState.ToBeAdded, i.getInstanceTypeCode()));

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertBadRequest(result, "Default region cannot be set for a primary cluster with partitions");
    verify(mockCommissioner, never()).submit(any(TaskType.class), any());
  }

  @Test
  public void testCreateRegionsFilled() {
    Provider p = ModelFactory.newProvider(customer, Common.CloudType.onprem);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");

    List<AvailabilityZone> azList = new ArrayList<>();
    azList.add(az1);

    UniverseDefinitionTaskParams taskParams = setupOnPremTestData(6, p, r, azList);

    UniverseDefinitionTaskParams.Cluster primaryCluster = taskParams.getPrimaryCluster();

    updateUniverseDefinition(taskParams, customer.getId(), primaryCluster.uuid, CREATE);

    ObjectNode topJson = (ObjectNode) Json.toJson(taskParams);
    Result result = sendPrimaryCreateConfigureRequest(topJson);
    assertOk(result);
    JsonNode resultJson = Json.parse(contentAsString(result));
    ArrayNode regionsArray = (ArrayNode) resultJson.get("clusters").get(0).get("regions");
    assertFalse(regionsArray.isEmpty());
    Region resultReginon = Json.fromJson(regionsArray.get(0), Region.class);
    assertThat(resultReginon, equalTo(r));
  }

  @Test
  public void testUniverseCreateWithInvalidTServerJson() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CheckTServers);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Provider p = ModelFactory.awsProvider(customer);
    String accessKeyCode = "someKeyCode";
    AccessKey.create(p.getUuid(), accessKeyCode, new AccessKey.KeyInfo());
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ 3", "subnet-3");
    PlacementInfo placementInfo = placement(p);

    Universe u =
        createUniverse(
            "Test Universe", UUID.randomUUID(), customer.getId(), CloudType.aws, placementInfo);
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());

    ObjectNode bodyJson = Json.newObject();
    ObjectNode userIntentJson =
        Json.newObject()
            .put("masterGFlags", "abcd")
            .put("universeName", u.getName())
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("numNodes", 3)
            .put("provider", p.getUuid().toString())
            .put("accessKeyCode", accessKeyCode);
    ArrayNode regionList = Json.newArray().add(r.getUuid().toString());
    userIntentJson.set("regionList", regionList);
    Cluster cluster = u.getUniverseDetails().clusters.get(0);
    ObjectNode clusterJson = Json.newObject();
    clusterJson.set("userIntent", userIntentJson);
    clusterJson.set("placementInfo", Json.toJson(placementInfo));
    clusterJson.set("uuid", Json.toJson(cluster.uuid));
    ArrayNode clustersJsonArray = Json.newArray().add(clusterJson);
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.put("nodePrefix", u.getUniverseDetails().nodePrefix);
    bodyJson.set(
        "nodeDetailsSet",
        nodeDetailsSetJson(
            placementInfo, cluster.uuid, NodeState.ToBeAdded, i.getInstanceTypeCode()));

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result = doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "universeUUID", u.getUniverseUUID().toString());
    assertNotNull(json.get("universeDetails"));
    assertTrue(json.get("universeConfig").asText().isEmpty());

    CustomerTask th = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(th);
    assertThat(th.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(th.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(th.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.Update)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testUniverseExpandWithTransitNodes() {
    UUID fakeTaskUUID = UUID.randomUUID();

    Provider p = ModelFactory.awsProvider(customer);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ 3", "subnet-3");
    PlacementInfo placementInfo = placement(p);
    Universe u =
        createUniverse(
            "Test Universe", UUID.randomUUID(), customer.getId(), CloudType.aws, placementInfo);
    Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());

    setInTransitNode(u.getUniverseUUID());
    ObjectNode bodyJson = Json.newObject();
    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", u.getName())
            .put("numNodes", 5)
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("provider", p.getUuid().toString());
    ArrayNode regionList = Json.newArray().add(r.getUuid().toString());
    userIntentJson.set("regionList", regionList);
    ObjectNode clusterJson = Json.newObject();
    clusterJson.set("userIntent", userIntentJson);
    clusterJson.set("placementInfo", Json.toJson(placementInfo));
    ArrayNode clustersJsonArray = Json.newArray().add(clusterJson);
    bodyJson.set("clusters", clustersJsonArray);

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertBadRequest(result, "as it has nodes in one of");
    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUniverseUpdateWithInvalidParams() {
    Universe u = createUniverse(customer.getId());
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, Json.newObject()));
    assertBadRequest(result, "clusters: This field is required");
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUniverseUpdateWithChangingIP() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Provider p = ModelFactory.awsProvider(customer);
    String accessKeyCode = "someKeyCode";
    AccessKey.create(p.getUuid(), accessKeyCode, new AccessKey.KeyInfo());
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    Universe u = createUniverse(customer.getId());
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());

    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", u.getName())
            .put("numNodes", 3)
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("provider", p.getUuid().toString())
            .put("accessKeyCode", accessKeyCode);
    ArrayNode regionList = Json.newArray().add(r.getUuid().toString());
    userIntentJson.set("regionList", regionList);
    ArrayNode nodeDetailsJsonArray = Json.newArray();
    Universe.saveDetails(
        u.getUniverseUUID(),
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          Cluster cluster = universeDetails.clusters.get(0);
          cluster.userIntent = Json.fromJson(userIntentJson, UserIntent.class);
          for (int idx = 0; idx < 3; idx++) {
            NodeDetails node = ApiUtils.getDummyNodeDetails(idx, NodeState.Live);
            node.cloudInfo.instance_type = i.getInstanceTypeCode();
            node.placementUuid = cluster.uuid;
            nodeDetailsJsonArray.add(Json.toJson(node));
            if (idx == 1) {
              node.cloudInfo.private_ip += "1"; // changing ip from 10.0.0.1 to 10.0.0.11
            }
            universeDetails.nodeDetailsSet.add(node);
          }
        });

    Cluster cluster = u.getUniverseDetails().clusters.get(0);
    ObjectNode clusterJson = Json.newObject();
    clusterJson.set("userIntent", userIntentJson);
    clusterJson.set("uuid", Json.toJson(cluster.uuid));
    ArrayNode clustersJsonArray = Json.newArray().add(clusterJson);

    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.set("nodeDetailsSet", nodeDetailsJsonArray);

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertBadRequest(result, "Illegal attempt to change private ip to 10.0.0.1 for node host-n1");
  }

  @Test
  public void testUniverseUpdateIllegalIP() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Provider p = ModelFactory.awsProvider(customer);
    String accessKeyCode = "someKeyCode";
    AccessKey.create(p.getUuid(), accessKeyCode, new AccessKey.KeyInfo());
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    Universe u = createUniverse(customer.getId());
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());

    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", u.getName())
            .put("numNodes", 3)
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("provider", p.getUuid().toString())
            .put("providerType", p.getCode())
            .put("accessKeyCode", accessKeyCode);
    ArrayNode regionList = Json.newArray().add(r.getUuid().toString());
    userIntentJson.set("regionList", regionList);
    ArrayNode nodeDetailsJsonArray = Json.newArray();
    Universe.saveDetails(
        u.getUniverseUUID(),
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          Cluster cluster = universeDetails.clusters.get(0);
          cluster.userIntent = Json.fromJson(userIntentJson, UserIntent.class);
          for (int idx = 0; idx < 3; idx++) {
            NodeDetails node = ApiUtils.getDummyNodeDetails(idx, NodeState.ToBeAdded);
            node.nodeName = "";
            node.placementUuid = cluster.uuid;
            if (idx == 0) {
              node.cloudInfo.private_ip = FORBIDDEN_IP_2;
            }
            nodeDetailsJsonArray.add(Json.toJson(node));
            universeDetails.nodeDetailsSet.add(node);
          }
        });

    Cluster cluster = u.getUniverseDetails().clusters.get(0);
    ObjectNode clusterJson = Json.newObject();
    clusterJson.set("userIntent", userIntentJson);
    clusterJson.set("uuid", Json.toJson(cluster.uuid));
    ArrayNode clustersJsonArray = Json.newArray().add(clusterJson);

    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.set("nodeDetailsSet", nodeDetailsJsonArray);

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertBadRequest(result, String.format("Forbidden ip %s for node", FORBIDDEN_IP_2));
  }

  @Test
  public void testUniverseUpdateWithAllNodesRemoved() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Provider p = ModelFactory.awsProvider(customer);
    String accessKeyCode = "someKeyCode";
    AccessKey.create(p.getUuid(), accessKeyCode, new AccessKey.KeyInfo());
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    Universe u = createUniverse(customer.getId());
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());

    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", u.getName())
            .put("numNodes", 3)
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("provider", p.getUuid().toString())
            .put("accessKeyCode", accessKeyCode);
    ArrayNode regionList = Json.newArray().add(r.getUuid().toString());
    userIntentJson.set("regionList", regionList);
    ArrayNode nodeDetailsJsonArray = Json.newArray();
    Universe.saveDetails(
        u.getUniverseUUID(),
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          Cluster cluster = universeDetails.clusters.get(0);
          cluster.userIntent = Json.fromJson(userIntentJson, UserIntent.class);
          for (int idx = 0; idx < 3; idx++) {
            NodeDetails node = ApiUtils.getDummyNodeDetails(idx, NodeState.ToBeRemoved);
            node.placementUuid = cluster.uuid;
            nodeDetailsJsonArray.add(Json.toJson(node));
            universeDetails.nodeDetailsSet.add(node);
          }
        });

    Cluster cluster = u.getUniverseDetails().clusters.get(0);
    ObjectNode clusterJson = Json.newObject();
    clusterJson.set("userIntent", userIntentJson);
    clusterJson.set("uuid", Json.toJson(cluster.uuid));
    ArrayNode clustersJsonArray = Json.newArray().add(clusterJson);

    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.set("nodeDetailsSet", nodeDetailsJsonArray);

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertBadRequest(result, "All nodes cannot be removed for cluster " + cluster.uuid);
  }

  @Test
  public void testUniverseUpdateWithMissingNodes() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Provider p = ModelFactory.awsProvider(customer);
    String accessKeyCode = "someKeyCode";
    AccessKey.create(p.getUuid(), accessKeyCode, new AccessKey.KeyInfo());
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    Universe u = createUniverse(customer.getId());
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());
    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", u.getName())
            .put("numNodes", 3)
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("provider", p.getUuid().toString())
            .put("accessKeyCode", accessKeyCode);

    ArrayNode regionList = Json.newArray().add(r.getUuid().toString());
    userIntentJson.set("regionList", regionList);

    ArrayNode nodeDetailsJsonArray = Json.newArray();
    Universe.saveDetails(
        u.getUniverseUUID(),
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          Cluster cluster = universeDetails.clusters.get(0);
          cluster.userIntent = Json.fromJson(userIntentJson, UserIntent.class);
          for (int idx = 0; idx < 3; idx++) {
            NodeDetails node = ApiUtils.getDummyNodeDetails(idx, NodeState.Live);
            node.cloudInfo.instance_type = i.getInstanceTypeCode();
            node.placementUuid = cluster.uuid;
            if (idx > 0) {
              // Exclude the first node in the payload.
              nodeDetailsJsonArray.add(Json.toJson(node));
            }
            universeDetails.nodeDetailsSet.add(node);
          }
        });
    UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
    Cluster cluster = universeDetails.clusters.get(0);
    ObjectNode clusterJson = Json.newObject();
    clusterJson.set("userIntent", userIntentJson);
    clusterJson.set("uuid", Json.toJson(cluster.uuid));
    ArrayNode clustersJsonArray = Json.newArray().add(clusterJson);

    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.set("nodeDetailsSet", nodeDetailsJsonArray);
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertBadRequest(result, "Node host-n0 is missing");
  }

  @Test
  public void testUniverseUpdateWithUnknownNodes() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Provider p = ModelFactory.awsProvider(customer);
    String accessKeyCode = "someKeyCode";
    AccessKey.create(p.getUuid(), accessKeyCode, new AccessKey.KeyInfo());
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    Universe u = createUniverse(customer.getId());
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());
    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", u.getName())
            .put("numNodes", 3)
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("provider", p.getUuid().toString())
            .put("accessKeyCode", accessKeyCode);

    ArrayNode regionList = Json.newArray().add(r.getUuid().toString());
    userIntentJson.set("regionList", regionList);

    ArrayNode nodeDetailsJsonArray = Json.newArray();
    u =
        Universe.saveDetails(
            u.getUniverseUUID(),
            universe -> {
              UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
              Cluster cluster = universeDetails.clusters.get(0);
              cluster.userIntent = Json.fromJson(userIntentJson, UserIntent.class);
              for (int idx = 0; idx < 3; idx++) {
                NodeDetails node = ApiUtils.getDummyNodeDetails(idx, NodeState.Live);
                node.cloudInfo.instance_type = i.getInstanceTypeCode();
                node.placementUuid = cluster.uuid;
                nodeDetailsJsonArray.add(Json.toJson(node));
                if (idx > 0) {
                  // Exclude the first node in the universe.
                  universeDetails.nodeDetailsSet.add(node);
                }
              }
            });
    UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
    Cluster cluster = universeDetails.clusters.get(0);
    ObjectNode clusterJson = Json.newObject();
    clusterJson.set("userIntent", userIntentJson);
    clusterJson.set("uuid", Json.toJson(cluster.uuid));
    ArrayNode clustersJsonArray = Json.newArray().add(clusterJson);

    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.set("nodeDetailsSet", nodeDetailsJsonArray);
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertBadRequest(result, "Unknown nodes host-n0");
  }

  @Test
  public void testUniverseUpdateWithNodeNameInToBeAdded() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Provider p = ModelFactory.awsProvider(customer);
    String accessKeyCode = "someKeyCode";
    AccessKey.create(p.getUuid(), accessKeyCode, new AccessKey.KeyInfo());
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    Universe u = createUniverse(customer.getId());
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());

    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", u.getName())
            .put("numNodes", 3)
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("provider", p.getUuid().toString())
            .put("accessKeyCode", accessKeyCode);
    ArrayNode regionList = Json.newArray().add(r.getUuid().toString());
    userIntentJson.set("regionList", regionList);

    Cluster cluster = u.getUniverseDetails().clusters.get(0);
    ObjectNode clusterJson = Json.newObject();
    clusterJson.set("userIntent", userIntentJson);
    clusterJson.set("uuid", Json.toJson(cluster.uuid));
    ArrayNode clustersJsonArray = Json.newArray().add(clusterJson);

    ArrayNode nodeDetailsJsonArray = Json.newArray();
    for (int idx = 0; idx < 3; idx++) {
      NodeDetails node = ApiUtils.getDummyNodeDetails(idx, NodeState.Live);
      node.placementUuid = cluster.uuid;
      if (idx == 0) {
        node.state = NodeState.ToBeAdded;
      }
      nodeDetailsJsonArray.add(Json.toJson(node));
    }

    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.set("nodeDetailsSet", nodeDetailsJsonArray);

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertBadRequest(result, "Node name host-n0 cannot be present");
  }

  @Test
  public void testUniverseUpdateWithValidParams() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Provider p = ModelFactory.awsProvider(customer);
    String accessKeyCode = "someKeyCode";
    AccessKey.create(p.getUuid(), accessKeyCode, new AccessKey.KeyInfo());
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone az2 = AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    AvailabilityZone az3 = AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ 3", "subnet-3");
    PlacementInfo placementInfo = placement(p);
    Universe u =
        createUniverse(
            "Test Universe", UUID.randomUUID(), customer.getId(), CloudType.aws, placementInfo);
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());

    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", u.getName())
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("numNodes", 3)
            .put("provider", p.getUuid().toString())
            .put("accessKeyCode", accessKeyCode)
            .set("deviceInfo", Json.toJson(ApiUtils.getDummyDeviceInfo(1, 1)));

    ArrayNode regionList = Json.newArray().add(r.getUuid().toString());
    userIntentJson.set("regionList", regionList);

    ArrayNode nodeDetailsJsonArray = Json.newArray();

    u =
        Universe.saveDetails(
            u.getUniverseUUID(),
            universe -> {
              UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
              Cluster cluster = universeDetails.clusters.get(0);
              cluster.userIntent = Json.fromJson(userIntentJson, UserIntent.class);
              for (int idx = 0; idx < 3; idx++) {
                NodeDetails node = ApiUtils.getDummyNodeDetails(idx, NodeState.Live);
                node.cloudInfo.instance_type = i.getInstanceTypeCode();
                node.placementUuid = cluster.uuid;
                node.azUuid = Arrays.asList(az1, az2, az3).get(idx).getUuid();
                nodeDetailsJsonArray.add(Json.toJson(node));
                universeDetails.nodeDetailsSet.add(node);
              }
            });
    UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
    Cluster cluster = universeDetails.clusters.get(0);
    ObjectNode clusterJson = Json.newObject();
    clusterJson.set("userIntent", userIntentJson);
    clusterJson.set("uuid", Json.toJson(cluster.uuid));
    clusterJson.set("placementInfo", Json.toJson(placementInfo));
    ArrayNode clustersJsonArray = Json.newArray().add(clusterJson);

    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.put("nodePrefix", u.getUniverseDetails().nodePrefix);
    bodyJson.set("nodeDetailsSet", nodeDetailsJsonArray);

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result = doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson);
    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "universeUUID", u.getUniverseUUID().toString());
    assertNotNull(json.get("universeDetails"));

    CustomerTask th = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(th);
    assertThat(th.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(th.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(th.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.Update)));
    assertAuditEntry(1, customer.getUuid());
  }

  // PLAT-23125: an edit request without otelCollectorEnabled must not turn it off for new nodes.
  @Test
  public void testUniverseUpdateCarriesOtelCollectorEnabledFromUniverse() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Provider p = ModelFactory.awsProvider(customer);
    String accessKeyCode = "someKeyCode";
    AccessKey.create(p.getUuid(), accessKeyCode, new AccessKey.KeyInfo());
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone az2 = AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    AvailabilityZone az3 = AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ 3", "subnet-3");
    PlacementInfo placementInfo = placement(p);
    Universe u =
        createUniverse(
            "Test Universe", UUID.randomUUID(), customer.getId(), CloudType.aws, placementInfo);
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());

    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", u.getName())
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("numNodes", 3)
            .put("provider", p.getUuid().toString())
            .put("accessKeyCode", accessKeyCode)
            .set("deviceInfo", Json.toJson(ApiUtils.getDummyDeviceInfo(1, 1)));

    ArrayNode regionList = Json.newArray().add(r.getUuid().toString());
    userIntentJson.set("regionList", regionList);

    ArrayNode nodeDetailsJsonArray = Json.newArray();

    u =
        Universe.saveDetails(
            u.getUniverseUUID(),
            universe -> {
              UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
              // The request body below omits otelCollectorEnabled, as the CLI does.
              universeDetails.otelCollectorEnabled = true;
              Cluster cluster = universeDetails.clusters.get(0);
              cluster.userIntent = Json.fromJson(userIntentJson, UserIntent.class);
              for (int idx = 0; idx < 3; idx++) {
                NodeDetails node = ApiUtils.getDummyNodeDetails(idx, NodeState.Live);
                node.cloudInfo.instance_type = i.getInstanceTypeCode();
                node.placementUuid = cluster.uuid;
                node.azUuid = Arrays.asList(az1, az2, az3).get(idx).getUuid();
                nodeDetailsJsonArray.add(Json.toJson(node));
                universeDetails.nodeDetailsSet.add(node);
              }
            });
    UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
    Cluster cluster = universeDetails.clusters.get(0);
    ObjectNode clusterJson = Json.newObject();
    clusterJson.set("userIntent", userIntentJson);
    clusterJson.set("uuid", Json.toJson(cluster.uuid));
    clusterJson.set("placementInfo", Json.toJson(placementInfo));
    ArrayNode clustersJsonArray = Json.newArray().add(clusterJson);

    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.put("nodePrefix", u.getUniverseDetails().nodePrefix);
    bodyJson.set("nodeDetailsSet", nodeDetailsJsonArray);

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    // An edit validates a changed port as create does: 9300 is the node exporter port.
    bodyJson.set("communicationPorts", Json.newObject().put("otelCollectorMetricsPort", 9300));
    Result bad =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertBadRequest(
        bad,
        "Invalid communicationPorts: nodeExporterPort, otelCollectorMetricsPort share port 9300.");
    bodyJson.remove("communicationPorts");

    Result result = doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson);
    assertOk(result);
    ArgumentCaptor<UniverseDefinitionTaskParams> captor =
        ArgumentCaptor.forClass(UniverseDefinitionTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), captor.capture());
    // Nodes added by the edit install the OTEL collector only when this is set.
    assertTrue(captor.getValue().otelCollectorEnabled);
  }

  @Test
  public void testVMImageUpgradeWithUnsupportedProvider() {
    when(mockRuntimeConfig.getBoolean("yb.cloud.enabled")).thenReturn(true);

    UUID fakeTaskUUID = UUID.randomUUID();
    UUID uUUID = createUniverse(customer.getId()).getUniverseUUID();
    Universe.saveDetails(uUUID, ApiUtils.mockUniverseUpdater());

    Provider p = ModelFactory.onpremProvider(customer);
    ObjectNode bodyJson = setupVMImageUpgradeParams(uUUID, p, "type.small");

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + uUUID + "/upgrade";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));

    assertBadRequest(result, "VM image upgrade is only supported for AWS / GCP");
    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testVMImageUpgradeWithEphemerals() {
    when(mockRuntimeConfig.getBoolean("yb.cloud.enabled")).thenReturn(true);

    UUID fakeTaskUUID = UUID.randomUUID();
    Universe universe = createUniverse(customer.getId());
    UUID uUUID = universe.getUniverseUUID();
    CloudType providerType =
        universe
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .getAllCloudTypes()
            .iterator()
            .next();
    Universe.saveDetails(
        uUUID,
        univ -> {
          ApiUtils.mockUniverseUpdater(providerType).run(univ);
          univ.getUniverseDetails()
              .nodeDetailsSet
              .forEach(node -> node.cloudInfo.instance_type = "i3.xlarge");
        });

    Provider p = ModelFactory.awsProvider(customer);
    ObjectNode bodyJson = setupVMImageUpgradeParams(uUUID, p, "i3.xlarge");

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + uUUID + "/upgrade";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));

    assertBadRequest(result, "Cannot upgrade a universe with ephemeral storage");
    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testVMImageUpgradeWithNoImage() {
    when(mockRuntimeConfig.getBoolean("yb.cloud.enabled")).thenReturn(true);

    UUID fakeTaskUUID = UUID.randomUUID();
    UUID uUUID = createUniverse(customer.getId()).getUniverseUUID();
    Universe.saveDetails(uUUID, ApiUtils.mockUniverseUpdater());

    Provider p = ModelFactory.awsProvider(customer);
    ObjectNode bodyJson = setupVMImageUpgradeParams(uUUID, p, "c5.xlarge");

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + uUUID + "/upgrade";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));

    assertBadRequest(result, "machineImages param is required for taskType: VMImage");
    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testVMImageUpgradeValidParams() {
    when(mockRuntimeConfig.getBoolean("yb.cloud.enabled")).thenReturn(true);
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.VMImageUpgrade);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Universe u = createUniverse(customer.getId());
    Provider p = ModelFactory.awsProvider(customer);
    ObjectNode bodyJson = setupVMImageUpgradeParams(u.getUniverseUUID(), p, "c5.xlarge");
    ObjectNode images = Json.newObject();
    UUID r = UUID.randomUUID();
    images.put(r.toString(), "image-" + r.toString());
    bodyJson.set("machineImages", images);
    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    verify(mockCommissioner).submit(eq(TaskType.UpgradeUniverse), any(UniverseTaskParams.class));

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    CustomerTask th = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(th);
    assertThat(th.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(th.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(th.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.UpgradeVMImage)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testUniverseUpgradeWithEmptyParams() {
    UUID fakeTaskUUID = UUID.randomUUID();
    UUID uUUID = createUniverse(customer.getId()).getUniverseUUID();
    Universe.saveDetails(uUUID, ApiUtils.mockUniverseUpdater());

    String url = "/api/customers/" + customer.getUuid() + "/universes/" + uUUID + "/upgrade";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, Json.newObject()));
    assertBadRequest(result, "clusters: This field is required");
    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  @Parameters({
    "Rolling",
    "Non-Rolling",
    "Non-Restart",
  })
  public void testUniverseUpgradeWithNodesInTransit(String upgradeOption) {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.UpgradeUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    UUID uUUID = createUniverse(customer.getId()).getUniverseUUID();
    Universe.saveDetails(uUUID, ApiUtils.mockUniverseUpdater());

    setInTransitNode(uUUID);

    ObjectNode bodyJson = getValidPayload(uUUID, upgradeOption);
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + uUUID + "/upgrade";
    if (upgradeOption.equals("Rolling")) {
      Result result =
          assertPlatformException(
              () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
      assertBadRequest(result, "as it has nodes in one of");
      assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
      assertAuditEntry(0, customer.getUuid());
    } else {
      Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
      assertOk(result);
      JsonNode json = Json.parse(contentAsString(result));
      assertValue(json, "taskUUID", fakeTaskUUID.toString());
      assertAuditEntry(1, customer.getUuid());
    }
  }

  ObjectNode getValidPayload(UUID univUUID, String upgradeOption) {
    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", univUUID.toString())
            .put("taskType", "Software")
            .put("upgradeOption", upgradeOption)
            .put("ybSoftwareVersion", "0.0.1");
    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", "Single UserUniverse")
            .put("ybSoftwareVersion", "0.0.1");
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);
    return bodyJson;
  }

  protected ObjectNode setupVMImageUpgradeParams(UUID uUUID, Provider p, String instanceType) {
    when(mockRuntimeConfig.getBoolean("yb.cloud.enabled")).thenReturn(true);

    ObjectNode bodyJson = getValidPayload(uUUID, "Rolling");
    bodyJson.put("taskType", UpgradeTaskType.VMImage.toString());
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), instanceType, 10, 5.5, new InstanceType.InstanceTypeDetails());
    ObjectNode userIntentJson =
        Json.newObject()
            .put("numNodes", 3)
            .put("instanceType", i.getInstanceTypeCode())
            .put("replicationFactor", 3)
            .put("providerType", p.getCode())
            .put("provider", p.getUuid().toString());
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);

    return bodyJson;
  }

  @Test
  public void testUniverseSoftwareUpgradeValidParams() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.SoftwareUpgrade);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJson = getValidPayload(u.getUniverseUUID(), "Rolling");
    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    verify(mockCommissioner).submit(eq(TaskType.UpgradeUniverse), any(UniverseTaskParams.class));

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    CustomerTask th = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(th);
    assertThat(th.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(th.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(th.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.UpgradeSoftware)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testUniverseRollingRestartValidParams() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.RestartUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", "Restart")
            .put("upgradeOption", "Rolling");
    ObjectNode userIntentJson = Json.newObject().put("universeName", "Single UserUniverse");
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);
    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    verify(mockCommissioner).submit(eq(TaskType.UpgradeUniverse), any(UniverseTaskParams.class));

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    CustomerTask th = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(th);
    assertThat(th.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(th.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(th.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.Restart)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testUniverseRollingRestartNonRolling() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.RestartUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", "Restart")
            .put("upgradeOption", "Non-Rolling");
    ObjectNode userIntentJson = Json.newObject().put("universeName", "Single UserUniverse");
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);
    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));

    assertBadRequest(result, "Rolling restart has to be a ROLLING UPGRADE.");
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUniverseSoftwareUpgradeWithInvalidParams() {
    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", "Software");
    ObjectNode userIntentJson = Json.newObject().put("universeName", "Single UserUniverse");
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));

    assertBadRequest(result, "ybSoftwareVersion param is required for taskType: Software");
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUniverseGFlagsUpgradeValidParams() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.GFlagsUpgrade);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", "GFlags");
    ObjectNode userIntentJson = Json.newObject().put("universeName", "Single UserUniverse");
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);

    JsonNode masterGFlags = Json.parse("[{ \"name\": \"master-flag\", \"value\": \"123\"}]");
    JsonNode tserverGFlags = Json.parse("[{ \"name\": \"tserver-flag\", \"value\": \"456\"}]");
    userIntentJson.set("masterGFlags", masterGFlags);
    userIntentJson.set("tserverGFlags", tserverGFlags);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());
    verify(mockCommissioner).submit(eq(TaskType.UpgradeUniverse), any(UniverseTaskParams.class));

    CustomerTask th = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(th);
    assertThat(th.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(th.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(th.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.UpgradeGflags)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testUniverseGFlagsUpgradeWithTrimParams() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.GFlagsUpgrade);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", "GFlags");
    ObjectNode userIntentJson = Json.newObject().put("universeName", "Single UserUniverse");
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);

    JsonNode masterGFlags = Json.parse("[{ \"name\": \" master-flag \", \"value\": \" 123 \"}]");
    JsonNode tserverGFlags = Json.parse("[{ \"name\": \" tserver-flag \", \"value\": \" 456 \"}]");
    userIntentJson.set("masterGFlags", masterGFlags);
    userIntentJson.set("tserverGFlags", tserverGFlags);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());
    verify(mockCommissioner).submit(eq(TaskType.UpgradeUniverse), any(UniverseTaskParams.class));

    CustomerTask th = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(th);
    assertThat(th.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(th.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(th.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.UpgradeGflags)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testUniverseGFlagsUpgradeWithInvalidParams() {
    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", "GFlags");
    ObjectNode userIntentJson = Json.newObject().put("universeName", "Test Universe");
    userIntentJson.set("masterGFlags", Json.parse("[\"gflag1\", \"123\"]"));
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));

    assertBadRequest(result, "Neither master nor tserver gflags changed.");
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUniverseGFlagsUpgradeWithSameGFlags() {
    Universe u = createUniverse(customer.getId());

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          UniverseDefinitionTaskParams.UserIntent userIntent =
              universeDetails.getPrimaryCluster().userIntent;
          userIntent.masterGFlags = ImmutableMap.of("master-flag", "123");
          userIntent.tserverGFlags = ImmutableMap.of("tserver-flag", "456");
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(u.getUniverseUUID(), updater);

    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", "GFlags")
            .put("upgradeOption", "Non-Rolling");
    ObjectNode userIntentJson = Json.newObject().put("universeName", u.getName());
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);

    JsonNode masterGFlags = Json.parse("[{ \"name\": \"master-flag\", \"value\": \"123\"}]");
    JsonNode tserverGFlags = Json.parse("[{ \"name\": \"tserver-flag\", \"value\": \"456\"}]");
    userIntentJson.set("masterGFlags", masterGFlags);
    userIntentJson.set("tserverGFlags", tserverGFlags);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));

    assertBadRequest(result, "Neither master nor tserver gflags changed");
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUniverseGFlagsUpgradeWithMissingGflags() {
    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJsonMissingGFlags =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", "GFlags");
    ObjectNode userIntentJson = Json.newObject().put("universeName", "Single UserUniverse");
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJsonMissingGFlags.set("clusters", clustersJsonArray);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJsonMissingGFlags));

    assertBadRequest(result, "Neither master nor tserver gflags changed.");
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUniverseGFlagsUpgradeWithMalformedTServerFlags() {
    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", "GFlags");
    ObjectNode userIntentJson =
        Json.newObject().put("universeName", "Single UserUniverse").put("tserverGFlags", "abcd");
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));

    assertBadRequest(result, "Neither master nor tserver gflags changed.");
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUniverseGFlagsUpgradeWithMalformedMasterGFlags() {
    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", "GFlags");
    ObjectNode userIntentJson =
        Json.newObject().put("universeName", "Single UserUniverse").put("masterGFlags", "abcd");
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));

    assertBadRequest(result, "Neither master nor tserver gflags changed.");
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUniverseNonRollingGFlagsUpgrade() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.GFlagsUpgrade);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", "GFlags")
            .put("upgradeOption", "Non-Rolling");
    ObjectNode userIntentJson = Json.newObject().put("universeName", "Single UserUniverse");
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);

    JsonNode masterGFlags = Json.parse("[{ \"name\": \"master-flag\", \"value\": \"123\"}]");
    JsonNode tserverGFlags = Json.parse("[{ \"name\": \"tserver-flag\", \"value\": \"456\"}]");
    userIntentJson.set("masterGFlags", masterGFlags);
    userIntentJson.set("tserverGFlags", tserverGFlags);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    ArgumentCaptor<UniverseTaskParams> taskParams =
        ArgumentCaptor.forClass(UniverseTaskParams.class);
    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());
    verify(mockCommissioner).submit(eq(TaskType.UpgradeUniverse), taskParams.capture());
    UpgradeParams taskParam = (UpgradeParams) taskParams.getValue();
    assertEquals(taskParam.upgradeOption, UpgradeParams.UpgradeOption.NON_ROLLING_UPGRADE);
    assertEquals(taskParam.masterGFlags, ImmutableMap.of("master-flag", "123"));
    assertEquals(taskParam.tserverGFlags, ImmutableMap.of("tserver-flag", "456"));
    UniverseDefinitionTaskParams.UserIntent primaryClusterIntent =
        taskParam.getPrimaryCluster().userIntent;
    assertEquals(primaryClusterIntent.masterGFlags, taskParam.masterGFlags);
    assertEquals(primaryClusterIntent.tserverGFlags, taskParam.tserverGFlags);
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testUniverseNonRollingSoftwareUpgrade() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.SoftwareUpgrade);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", "Software")
            .put("upgradeOption", "Non-Rolling")
            .put("ybSoftwareVersion", "new-version");
    ObjectNode userIntentJson =
        Json.newObject()
            .put("universeName", "Single UserUniverse")
            .put("ybSoftwareVersion", "new-version");
    ArrayNode clustersJsonArray =
        Json.newArray().add(Json.newObject().set("userIntent", userIntentJson));
    bodyJson.set("clusters", clustersJsonArray);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    ArgumentCaptor<UniverseTaskParams> taskParams =
        ArgumentCaptor.forClass(UniverseTaskParams.class);
    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());
    verify(mockCommissioner).submit(eq(TaskType.UpgradeUniverse), taskParams.capture());
    UpgradeParams taskParam = (UpgradeParams) taskParams.getValue();
    assertEquals(taskParam.upgradeOption, UpgradeParams.UpgradeOption.NON_ROLLING_UPGRADE);
    assertEquals("new-version", taskParam.ybSoftwareVersion);
    assertAuditEntry(1, customer.getUuid());
  }

  private ObjectNode getResizeNodeValidPayload(Universe u, Provider p) {
    UUID fakeClusterUUID = UUID.randomUUID();
    ObjectNode bodyJson =
        Json.newObject()
            .put("universeUUID", u.getUniverseUUID().toString())
            .put("taskType", UpgradeTaskType.ResizeNode.toString())
            .put("upgradeOption", "Rolling");

    ObjectNode deviceInfoJson = Json.newObject().put("volumeSize", 600);

    ObjectNode userIntentJson = Json.newObject().put("instanceType", "test-instance-type");
    userIntentJson.set("deviceInfo", deviceInfoJson);

    if (p != null) {
      userIntentJson.put("providerType", p.getCode()).put("provider", p.getUuid().toString());
    }

    ObjectNode primaryCluster =
        Json.newObject().put("uuid", fakeClusterUUID.toString()).put("clusterType", "PRIMARY");
    primaryCluster.set("userIntent", userIntentJson);

    ArrayNode clustersJsonArray = Json.newArray().add(primaryCluster);
    bodyJson.set("clusters", clustersJsonArray);

    return bodyJson;
  }

  @Test
  public void testResizeNodeWithUnsupportedProvider() {
    when(mockRuntimeConfig.getBoolean("yb.cloud.enabled")).thenReturn(true);
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.ResizeNode);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Universe u = createUniverse(customer.getId());

    Provider p = ModelFactory.newProvider(customer, Common.CloudType.azu);
    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          UniverseDefinitionTaskParams.UserIntent userIntent =
              universeDetails.getPrimaryCluster().userIntent;
          TestUtils.existingProviderInitializer(userIntent)
              .setProviderUUID(p.getUuid())
              .setProviderType(CloudType.azu);
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(u.getUniverseUUID(), updater);

    ObjectNode bodyJson = getResizeNodeValidPayload(u, p);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result =
        assertThrows(
                PlatformServiceException.class,
                () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson))
            .buildResult(fakeRequest);

    assertBadRequest(
        result, "Smart resizing is only supported for AWS / GCP, It is: " + p.getCode());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testResizeNodeValidParams() {
    when(mockRuntimeConfig.getBoolean("yb.cloud.enabled")).thenReturn(true);
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.ResizeNode);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);

    Universe u = createUniverse(customer.getId());

    ObjectNode bodyJson = getResizeNodeValidPayload(u, null);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/upgrade";
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    verify(mockCommissioner).submit(eq(TaskType.UpgradeUniverse), any(UniverseTaskParams.class));

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    CustomerTask th = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(th);
    assertThat(th.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(th.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(th.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.ResizeNode)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testExpandDiskSizeFailureInvalidSize() {
    Universe u = createUniverse(customer.getId());
    setupDiskUpdateTest(100, "c4.xlarge", PublicCloudConstants.StorageType.GP2, u);
    u = Universe.getOrBadRequest(u.getUniverseUUID());

    ObjectNode bodyJson = (ObjectNode) Json.toJson(u.getUniverseDetails());
    bodyJson.put("size", 50);

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + u.getUniverseUUID()
            + "/disk_update";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "Size can only be increased.");
  }

  @Test
  public void testExpandDiskSizeFailureInvalidStorage() {
    Universe u = createUniverse("Test universe", customer.getId(), Common.CloudType.gcp);
    setupDiskUpdateTest(100, "c4.xlarge", PublicCloudConstants.StorageType.Scratch, u);
    Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater(CloudType.gcp));
    u = Universe.getOrBadRequest(u.getUniverseUUID());

    ObjectNode bodyJson = (ObjectNode) Json.toJson(u.getUniverseDetails());
    bodyJson.put("size", 150);

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + u.getUniverseUUID()
            + "/disk_update";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "Cannot modify instance volumes.");
  }

  @Test
  public void testExpandDiskSizeFailureInvalidInstance() {
    Universe u = createUniverse(customer.getId());
    setupDiskUpdateTest(100, "i3.xlarge", PublicCloudConstants.StorageType.GP2, u);
    Universe.saveDetails(
        u.getUniverseUUID(),
        univ -> {
          NodeDetails nodeDetails = new NodeDetails();
          nodeDetails.placementUuid = univ.getUniverseDetails().getPrimaryCluster().uuid;
          nodeDetails.cloudInfo = new CloudSpecificInfo();
          nodeDetails.cloudInfo.instance_type = "i3.xlarge";
          nodeDetails.azUuid = UUID.randomUUID();
          nodeDetails.nodeName = "q";
          univ.getUniverseDetails().nodeDetailsSet = Collections.singleton(nodeDetails);
        });
    u = Universe.getOrBadRequest(u.getUniverseUUID());

    ObjectNode bodyJson = (ObjectNode) Json.toJson(u.getUniverseDetails());
    bodyJson.put("size", 150);

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + u.getUniverseUUID()
            + "/disk_update";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "Cannot modify instance volumes.");
  }

  @Test
  public void testExpandDiskSizeSuccess() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = createUniverse(customer.getId());
    setupDiskUpdateTest(100, "c4.xlarge", PublicCloudConstants.StorageType.GP2, u);
    u = Universe.getOrBadRequest(u.getUniverseUUID());

    ObjectNode bodyJson = (ObjectNode) Json.toJson(u.getUniverseDetails());
    bodyJson.put("size", 150);

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + u.getUniverseUUID()
            + "/disk_update";
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    assertOk(result);
    ArgumentCaptor<UniverseTaskParams> argCaptor =
        ArgumentCaptor.forClass(UniverseTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.UpdateDiskSize), argCaptor.capture());
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testExpandDiskSizeKeepsStoredGFlags() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = createUniverse(customer.getId());
    setupDiskUpdateTest(100, "c4.xlarge", PublicCloudConstants.StorageType.GP2, u);
    SpecificGFlags stored =
        SpecificGFlags.construct(Map.of("master-flag", "1"), Map.of("tserver-flag", "2"));
    u =
        Universe.saveDetails(
            u.getUniverseUUID(),
            univ ->
                univ.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags =
                    stored.clone());

    UniverseDefinitionTaskParams request =
        Json.fromJson(Json.toJson(u.getUniverseDetails()), UniverseDefinitionTaskParams.class);
    UserIntent requestIntent = request.getPrimaryCluster().userIntent;
    requestIntent.specificGFlags =
        SpecificGFlags.construct(Map.of("master-flag", "1"), Map.of("tserver-flag", "3"));
    requestIntent.tserverGFlags = new HashMap<>(Map.of("tserver-flag", "3"));
    ObjectNode bodyJson = (ObjectNode) Json.toJson(request);
    bodyJson.put("size", 150);

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + u.getUniverseUUID()
            + "/disk_update";
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    assertOk(result);
    ArgumentCaptor<UniverseDefinitionTaskParams> argCaptor =
        ArgumentCaptor.forClass(UniverseDefinitionTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.UpdateDiskSize), argCaptor.capture());
    UserIntent submitted = argCaptor.getValue().getPrimaryCluster().userIntent;
    UserIntent storedIntent =
        Universe.getOrBadRequest(u.getUniverseUUID())
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent;
    assertEquals(stored, submitted.specificGFlags);
    assertEquals(storedIntent.tserverGFlags, submitted.tserverGFlags);
  }

  @Test
  public void testGetUpdateOptionsCreate() throws IOException {
    testGetAvailableOptions(x -> {}, CREATE, UniverseDefinitionTaskParams.UpdateOptions.UPDATE);
  }

  @Test
  public void testGetUpdateOptionsEditEmpty() throws IOException {
    testGetAvailableOptions(x -> {}, EDIT);
  }

  // A port change blocks smart resize. On a universe with custom ports, a resize body that leaves
  // out the ports changes no port, so smart resize stays possible.
  @Test
  public void testGetUpdateOptionsEditKeepsPortsTheBodyLeavesOut() throws IOException {
    testGetAvailableOptions(
        CloudType.aws,
        x ->
            TestUtils.updateDeviceInfo(
                x.getPrimaryCluster().userIntent,
                UniverseTaskBase.ServerType.TSERVER,
                deviceInfo -> deviceInfo.volumeSize += 50),
        (universe, body) -> {
          Universe.saveDetails(
              universe.getUniverseUUID(),
              univ -> {
                UniverseDefinitionTaskParams details = univ.getUniverseDetails();
                details.communicationPorts.otelCollectorMetricsPort = 8899;
                univ.setUniverseDetails(details);
              });
          body.remove("communicationPorts");
        },
        EDIT,
        UniverseDefinitionTaskParams.UpdateOptions.SMART_RESIZE_NON_RESTART);
  }

  @Test
  public void testGetUpdateOptionsEditModifyTags() throws IOException {
    testGetAvailableOptions(
        u ->
            TestUtils.existingProviderInitializer(u.getPrimaryCluster().userIntent)
                .setInstanceTags(Map.of("aa", "bb")),
        EDIT,
        UniverseDefinitionTaskParams.UpdateOptions.UPDATE);
  }

  @Test
  public void testGetUpdateOptionsEditAddNode() throws IOException {
    testGetAvailableOptions(
        x -> {
          NodeDetails node = new NodeDetails();
          node.state = NodeState.ToBeAdded;
          node.placementUuid = x.nodeDetailsSet.iterator().next().placementUuid;
          x.nodeDetailsSet.add(node);
        },
        EDIT,
        UniverseDefinitionTaskParams.UpdateOptions.UPDATE);
  }

  @Test
  public void testGetUpdateOptionsEditSmartResizeNonRestart() throws IOException {
    testGetAvailableOptions(
        x ->
            TestUtils.updateDeviceInfo(
                x.getPrimaryCluster().userIntent,
                UniverseTaskBase.ServerType.TSERVER,
                deviceInfo -> deviceInfo.volumeSize += 50),
        EDIT,
        UniverseDefinitionTaskParams.UpdateOptions.SMART_RESIZE_NON_RESTART);
  }

  @Test
  public void testGetUpdateOptionsEditRegions() throws IOException {
    testGetAvailableOptions(
        x -> {
          x.getPrimaryCluster().userIntent.regionList =
              new ArrayList<>(x.getPrimaryCluster().userIntent.regionList);
          x.getPrimaryCluster().userIntent.regionList.add(UUID.randomUUID());
        },
        EDIT,
        UniverseDefinitionTaskParams.UpdateOptions.UPDATE);
  }

  @Test
  public void testGetUpdateOptionsEditDefaultRegion() throws IOException {
    testGetAvailableOptions(
        x -> x.getPrimaryCluster().placementInfo.cloudList.get(0).defaultRegion = UUID.randomUUID(),
        EDIT,
        UniverseDefinitionTaskParams.UpdateOptions.UPDATE);
  }

  @Test
  public void testGetUpdateOptionsEditRF() throws IOException {
    testGetAvailableOptions(
        x -> x.getPrimaryCluster().userIntent.replicationFactor++,
        EDIT,
        UniverseDefinitionTaskParams.UpdateOptions.UPDATE);
  }

  @Test
  public void testGetUpdateOptionsEditSmartResizeAndFullMove() throws IOException {
    testGetAvailableOptions(
        u -> {
          List<NodeDetails> nodesToAdd = new ArrayList<>();
          u.nodeDetailsSet.forEach(
              node -> {
                node.state = NodeState.ToBeRemoved;
                NodeDetails newNode = new NodeDetails();
                newNode.state = NodeState.ToBeAdded;
                newNode.placementUuid = node.placementUuid;
                nodesToAdd.add(newNode);
              });
          u.nodeDetailsSet.addAll(nodesToAdd);
          TestUtils.existingProviderInitializer(u.getPrimaryCluster().userIntent)
              .updateDeviceInfo(deviceInfo -> deviceInfo.volumeSize += 50)
              .setInstanceType("c3.large");
        },
        EDIT,
        UniverseDefinitionTaskParams.UpdateOptions.SMART_RESIZE,
        UniverseDefinitionTaskParams.UpdateOptions.FULL_MOVE);
  }

  @Test
  public void testGetUpdateOptionsNoSRforK8s() throws IOException {
    testGetAvailableOptions(
        CloudType.kubernetes,
        u -> {
          List<NodeDetails> nodesToAdd = new ArrayList<>();
          u.nodeDetailsSet.forEach(
              node -> {
                node.state = NodeState.ToBeRemoved;
                NodeDetails newNode = new NodeDetails();
                newNode.state = NodeState.ToBeAdded;
                newNode.placementUuid = node.placementUuid;
                nodesToAdd.add(newNode);
              });
          u.nodeDetailsSet.addAll(nodesToAdd);
          TestUtils.existingProviderInitializer(u.getPrimaryCluster().userIntent)
              .updateDeviceInfo(deviceInfo -> deviceInfo.volumeSize += 50)
              .setInstanceType("c3.large");
        },
        EDIT,
        UniverseDefinitionTaskParams.UpdateOptions.FULL_MOVE);
  }

  @Test
  public void testGetUpdateOptionsEditFullMove() throws IOException {
    testGetAvailableOptions(
        u -> {
          List<NodeDetails> nodesToAdd = new ArrayList<>();
          u.nodeDetailsSet.forEach(
              node -> {
                node.state = NodeState.ToBeRemoved;
                NodeDetails newNode = new NodeDetails();
                newNode.state = NodeState.ToBeAdded;
                newNode.placementUuid = node.placementUuid;
                nodesToAdd.add(newNode);
              });
          u.nodeDetailsSet.addAll(nodesToAdd);
          TestUtils.updateDeviceInfo(
              u.getPrimaryCluster().userIntent,
              UniverseTaskBase.ServerType.TSERVER,
              deviceInfo -> deviceInfo.volumeSize += 50);
          // change placement => SR is not available.
          PlacementInfo.PlacementAZ az =
              u.getPrimaryCluster().placementInfo.azStream().findFirst().get();
          az.isAffinitized = !az.isAffinitized;
        },
        EDIT,
        UniverseDefinitionTaskParams.UpdateOptions.FULL_MOVE);
  }

  @Test
  public void testGetUpdateOptionsAffinitizedChanged() throws IOException {
    testGetAvailableOptions(
        x -> {
          PlacementInfo.PlacementAZ placementAZ =
              x.getPrimaryCluster().placementInfo.azStream().findFirst().get();
          placementAZ.isAffinitized = !placementAZ.isAffinitized;
        },
        EDIT,
        UniverseDefinitionTaskParams.UpdateOptions.UPDATE);
  }

  @Test
  public void testUniverseCreateWithDeletedRegionFail() {
    Provider p = ModelFactory.awsProvider(customer);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    Region r2 = Region.create(p, "region-2", "PlacementRegion 2", "default-image");
    AvailabilityZone.createOrThrow(r2, "az2-1", "PlacementAZ 1/2", "subnet-1");
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());

    ObjectNode bodyJson = Json.newObject();
    UserIntent userIntent = new UserIntent();
    userIntent.universeName = "foo";
    userIntent.numNodes = 3;
    userIntent.regionList = Arrays.asList(r.getUuid(), r2.getUuid());

    DeviceInfo di = new DeviceInfo();
    di.storageType = PublicCloudConstants.StorageType.GP2;
    di.volumeSize = 100;
    di.numVolumes = 2;

    TestUtils.initUserIntent(userIntent, p, i.getInstanceTypeCode(), di, "demo-access");

    PlacementInfo placementInfo =
        PlacementInfoUtil.getPlacementInfo(
            UniverseDefinitionTaskParams.ClusterType.PRIMARY,
            userIntent,
            3,
            null,
            Collections.emptyList());
    UniverseDefinitionTaskParams.Cluster cluster =
        new UniverseDefinitionTaskParams.Cluster(
            UniverseDefinitionTaskParams.ClusterType.PRIMARY, userIntent);
    cluster.placementInfo = placementInfo;

    ArrayNode clustersJsonArray = Json.newArray().add(Json.toJson(cluster));
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.set(
        "nodeDetailsSet",
        nodeDetailsSetJson(
            placementInfo, cluster.uuid, NodeState.ToBeAdded, i.getInstanceTypeCode()));
    r.disableRegionAndZones();
    Result result = assertPlatformException(() -> sendCreateRequest(bodyJson));
    assertErrorResponse(result, "Region region-1 is deleted");
    assertBadRequest(result, "");
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUniverseCreateIncorrectOrderFail() {
    Provider p = ModelFactory.awsProvider(customer);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());
    ObjectNode bodyJson = Json.newObject();
    UserIntent userIntent = new UserIntent();
    userIntent.universeName = "foo";
    userIntent.numNodes = 3;
    userIntent.regionList = Arrays.asList(r.getUuid());

    DeviceInfo di = new DeviceInfo();
    di.storageType = PublicCloudConstants.StorageType.GP2;
    di.volumeSize = 100;
    di.numVolumes = 2;

    TestUtils.initUserIntent(userIntent, p, i.getInstanceTypeCode(), di, "demo-access");

    PlacementInfo placementInfo =
        PlacementInfoUtil.getPlacementInfo(
            UniverseDefinitionTaskParams.ClusterType.PRIMARY,
            userIntent,
            2,
            null,
            Collections.emptyList());
    AtomicInteger j = new AtomicInteger(1);
    placementInfo.azStream().forEach(az -> az.leaderPreference = j.addAndGet(2));
    UniverseDefinitionTaskParams.Cluster cluster =
        new UniverseDefinitionTaskParams.Cluster(
            UniverseDefinitionTaskParams.ClusterType.PRIMARY, userIntent);
    cluster.placementInfo = placementInfo;

    ArrayNode clustersJsonArray = Json.newArray().add(Json.toJson(cluster));
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.set(
        "nodeDetailsSet",
        nodeDetailsSetJson(
            placementInfo, cluster.uuid, NodeState.ToBeAdded, i.getInstanceTypeCode()));
    Result result = assertPlatformException(() -> sendCreateRequest(bodyJson));
    assertErrorResponse(result, "Found a gap between priorities");
    assertBadRequest(result, "");
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testUniverseUpdateUnchangedFail() {
    Universe u = setUpUniverse();
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "PUT", url, authToken, Json.toJson(u.getUniverseDetails())));
    assertErrorResponse(result, "No changes that could be applied by EditUniverse");
  }

  @Test
  public void testUniverseUpdateChangeInstanceTypeFail() {
    Universe u = setUpUniverse();
    TestUtils.existingProviderInitializer(u.getUniverseDetails().getPrimaryCluster().userIntent)
        .setInstanceType("newInstanceType")
        .setInstanceTags(Map.of("foo", "bar"));
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "PUT", url, authToken, Json.toJson(u.getUniverseDetails())));
    assertErrorResponse(result, "Cannot change instance type for existing node");
  }

  @Test
  public void testUniverseUpdateChangeVolumeSizeFail() {
    Universe u = setUpUniverse();
    TestUtils.existingProviderInitializer(u.getUniverseDetails().getPrimaryCluster().userIntent)
        .updateDeviceInfo(deviceInfo -> deviceInfo.volumeSize++)
        .setInstanceTags(Map.of("foo", "bar"));
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "PUT", url, authToken, Json.toJson(u.getUniverseDetails())));
    assertErrorResponse(result, "Cannot change volume size for existing node");
  }

  @Test
  public void testUniverseUpdateChangeVolumeSizeK8sOk() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CheckTServers);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = setUpUniverse(CloudType.kubernetes);
    u =
        Universe.saveDetails(
            u.getUniverseUUID(),
            universe -> {
              universe.updateConfig(Map.of(Universe.HELM2_LEGACY, "true"));
              UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
              universeDetails.getPrimaryCluster().userIntent.ybSoftwareVersion = "2.7.9.0";
              universe.setUniverseDetails(universeDetails);
            });
    u = addNode(u);
    TestUtils.existingProviderInitializer(u.getUniverseDetails().getPrimaryCluster().userIntent)
        .updateDeviceInfo(deviceInfo -> deviceInfo.volumeSize++);
    JsonNode bodyJson = Json.toJson(u.getUniverseDetails());
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result = doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson);
    assertOk(result);
  }

  @Test
  public void testUniverseUpdateChangeNumVolumesFail() {
    Universe u = setUpUniverse();
    u = addNode(u);
    TestUtils.existingProviderInitializer(u.getUniverseDetails().getPrimaryCluster().userIntent)
        .updateDeviceInfo(deviceInfo -> deviceInfo.numVolumes++);
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    JsonNode bodyJson = Json.toJson(u.getUniverseDetails());
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertErrorResponse(result, "Cannot change num of volumes for existing node");
  }

  @Test
  public void testUniverseUpdateChangeTserverGFlagsFail() {
    Universe u = setUpUniverse();
    u = addNode(u);
    u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags =
        SpecificGFlags.construct(Collections.emptyMap(), Map.of("a", "b"));
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    JsonNode bodyJson = Json.toJson(u.getUniverseDetails());
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertErrorResponse(result, "Cannot change tserver gflags for existing node");
  }

  @Test
  public void testUniverseUpdateChangeMasterGFlagsFail() {
    Universe u = setUpUniverse();
    u = addNode(u);
    u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags =
        SpecificGFlags.construct(Map.of("a", "b"), Collections.emptyMap());
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    JsonNode bodyJson = Json.toJson(u.getUniverseDetails());
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertErrorResponse(result, "Cannot change master gflags for existing node");
  }

  @Test
  public void testUniverseUpdateChangeGFlagsErrorRedactsLdapGFlags() {
    Universe u = setUpUniverseWithLdapGFlags();
    u = addNode(u);
    u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags =
        SpecificGFlags.construct(
            Collections.emptyMap(),
            Map.of(
                "ycql_ldap_bind_passwd", "dummy-new-pass", GFlagsUtil.YSQL_HBA_CONF_CSV, LDAP_HBA));
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    JsonNode bodyJson = Json.toJson(u.getUniverseDetails());
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertErrorResponse(result, "Cannot change tserver gflags for existing node");
    String body = contentAsString(result);
    for (String secret : List.of("dummy-bind-pass", "dummy-new-pass", "dummy-hba-pass")) {
      assertFalse(body, body.contains(secret));
    }
    assertTrue(body, body.contains("ldapbindpasswd=" + SECRET_REPLACEMENT));
  }

  @Test
  public void testUniverseUpdateFipsGFlagDisabledFail() {
    Universe u = setUpUniverse();
    u =
        Universe.saveDetails(
            u.getUniverseUUID(), univ -> univ.getUniverseDetails().fipsEnabled = true);
    for (String value : List.of("false", "True", "1")) {
      u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags =
          SpecificGFlags.construct(
              Collections.emptyMap(), Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, value));
      String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
      JsonNode bodyJson = Json.toJson(u.getUniverseDetails());
      Result result =
          assertPlatformException(
              () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
      assertErrorResponse(result, "FIPS enabled universe");
    }
  }

  @Test
  public void testUniverseUpdateKeepsStoredFipsGFlagValue() {
    Universe u = setUpUniverse();
    u =
        Universe.saveDetails(
            u.getUniverseUUID(),
            univ -> {
              univ.getUniverseDetails().fipsEnabled = true;
              univ.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags =
                  SpecificGFlags.construct(
                      Collections.emptyMap(), Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "false"));
            });
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    JsonNode bodyJson = Json.toJson(u.getUniverseDetails());
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    // Unchanged gflags pass the FIPS check and reach the next validation.
    assertErrorResponse(result, "No changes that could be applied by EditUniverse");
  }

  @Test
  public void testUniverseUpdateChangeSystemdFail() {
    Universe u = setUpUniverse();
    u = addNode(u);
    u.getUniverseDetails().getPrimaryCluster().userIntent.useSystemd =
        !u.getUniverseDetails().getPrimaryCluster().userIntent.useSystemd;
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    JsonNode bodyJson = Json.toJson(u.getUniverseDetails());
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("PUT", url, authToken, bodyJson));
    assertErrorResponse(result, "Cannot change systemd setting for existing node");
  }

  @Test
  public void testUniverseUpdateNodePrefixFail() {
    Universe u = setUpUniverse();
    u.getUniverseDetails().nodePrefix = "new_prefix";
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "PUT", url, authToken, Json.toJson(u.getUniverseDetails())));
    assertErrorResponse(
        result, "Cannot change node prefix (from yb-tc-Test universe to new_prefix)");
  }

  @Test
  public void testUniverseUpdateK8sChangeClientToNodeEncryptFail() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.EditKubernetesUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = setUpUniverse(CloudType.kubernetes);
    u =
        Universe.saveDetails(
            u.getUniverseUUID(),
            universe -> {
              universe.updateConfig(Map.of(Universe.HELM2_LEGACY, "true"));
              UserIntent intent = universe.getUniverseDetails().getPrimaryCluster().userIntent;
              intent.ybSoftwareVersion = "2.7.9.0";
              intent.enableClientToNodeEncrypt = true;
              intent.enableNodeToNodeEncrypt = false;
            });
    // Without the TLS change, this edit would be submitted.
    Universe edited = addNode(u);
    edited.getUniverseDetails().getPrimaryCluster().userIntent.enableClientToNodeEncrypt = false;
    Result result = assertPlatformException(() -> doUpdateRequest(edited));
    assertErrorResponse(
        result,
        "Cannot change encryption in transit through EditUniverse (enableClientToNodeEncrypt from"
            + " true to false).");
    verify(mockCommissioner, never()).submit(any(TaskType.class), any());
  }

  @Test
  public void testUniverseUpdateOnlyNodeToNodeEncryptChangedFail() {
    Universe u = setUpUniverse();
    u.getUniverseDetails().getPrimaryCluster().userIntent.enableNodeToNodeEncrypt = true;
    Result result = assertPlatformException(() -> doUpdateRequest(u));
    // Not "No changes that could be applied by EditUniverse".
    assertErrorResponse(
        result,
        "Cannot change encryption in transit through EditUniverse (enableNodeToNodeEncrypt from"
            + " false to true).");
  }

  @Test
  public void testUniverseUpdateIgnoresChangedCAs() throws Exception {
    stubEditSubmit();
    UUID rootCA = createCA("root_ca.crt");
    UUID clientRootCA = createCA("client_ca.crt");
    Universe u = addNode(setUpUniverseWithCAs(rootCA, clientRootCA, false));
    u.getUniverseDetails().rootCA = UUID.randomUUID();
    u.getUniverseDetails().setClientRootCA(UUID.randomUUID());
    u.getUniverseDetails().rootAndClientRootCASame = true;
    assertOk(doUpdateRequest(u));
    assertCAs(captureEditParams(), rootCA, clientRootCA);
  }

  @Test
  public void testUniverseUpdateWithoutCAFieldsKeepsStoredOnes() throws Exception {
    stubEditSubmit();
    UUID rootCA = createCA("root_ca.crt");
    UUID clientRootCA = createCA("client_ca.crt");
    Universe u = addNode(setUpUniverseWithCAs(rootCA, clientRootCA, false));
    // As the CLI sends it. The omitted rootAndClientRootCASame reads as true.
    assertOk(doUpdateRequest(u, "rootCA", "clientRootCA", "rootAndClientRootCASame"));
    assertCAs(captureEditParams(), rootCA, clientRootCA);
  }

  private static void assertCAs(
      UniverseDefinitionTaskParams params, UUID rootCA, UUID clientRootCA) {
    assertFalse(params.rootAndClientRootCASame);
    assertEquals(rootCA, params.rootCA);
    assertEquals(clientRootCA, params.getClientRootCA());
  }

  private Result doUpdateRequest(Universe u, String... omittedFields) {
    ObjectNode body = (ObjectNode) Json.toJson(u.getUniverseDetails());
    body.remove(Arrays.asList(omittedFields));
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID();
    return doRequestWithAuthTokenAndBody("PUT", url, authToken, body);
  }

  private void stubEditSubmit() {
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(FakeDBApplication.buildTaskInfo(null, TaskType.EditUniverse));
  }

  private UniverseDefinitionTaskParams captureEditParams() {
    ArgumentCaptor<UniverseDefinitionTaskParams> captor =
        ArgumentCaptor.forClass(UniverseDefinitionTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditUniverse), captor.capture());
    return captor.getValue();
  }

  // The edit response reads the CA's file.
  private UUID createCA(String fileName) throws Exception {
    return ModelFactory.createCertificateInfo(
            customer.getUuid(),
            TestHelper.createTempFile(fileName, "test content"),
            CertConfigType.SelfSigned)
        .getUuid();
  }

  private Universe setUpUniverseWithCAs(
      UUID rootCA, UUID clientRootCA, boolean rootAndClientRootCASame) {
    Universe u = setUpUniverse();
    return Universe.saveDetails(
        u.getUniverseUUID(),
        universe -> {
          UniverseDefinitionTaskParams details = universe.getUniverseDetails();
          details.getPrimaryCluster().userIntent.enableNodeToNodeEncrypt = rootCA != null;
          details.getPrimaryCluster().userIntent.enableClientToNodeEncrypt = true;
          details.rootAndClientRootCASame = rootAndClientRootCASame;
          details.rootCA = rootCA;
          details.setClientRootCA(clientRootCA);
        });
  }

  private Universe addNode(Universe u) {
    return Universe.saveDetails(
        u.getUniverseUUID(),
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          universeDetails.getPrimaryCluster().userIntent.numNodes++;
          PlacementInfoUtil.updateUniverseDefinition(
              universeDetails, customer.getId(), universeDetails.getPrimaryCluster().uuid, EDIT);
          universe.setUniverseDetails(universeDetails);
        });
  }

  private Universe setUpUniverse() {
    return setUpUniverse(CloudType.aws);
  }

  private Universe setUpUniverseWithLdapGFlags() {
    Universe u = setUpUniverse();
    return Universe.saveDetails(
        u.getUniverseUUID(),
        univ ->
            univ.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags =
                SpecificGFlags.construct(
                    Collections.emptyMap(),
                    Map.of(
                        "ycql_ldap_bind_passwd",
                        "dummy-bind-pass",
                        GFlagsUtil.YSQL_HBA_CONF_CSV,
                        LDAP_HBA)));
  }

  private static final String K8S_OVERRIDES =
      "gflags:\n  tserver:\n    ycql_ldap_bind_passwd: dummy-ovr-pass\n";
  private static final String K8S_AZ_OVERRIDES =
      "gflags:\n  master:\n    ycql_ldap_bind_passwd: dummy-az-pass\n";

  private Universe setUpUniverseWithK8sOverrides() {
    Universe u = setUpUniverse();
    return Universe.saveDetails(
        u.getUniverseUUID(),
        univ -> {
          UserIntent intent = univ.getUniverseDetails().getPrimaryCluster().userIntent;
          intent.universeOverrides = K8S_OVERRIDES;
          intent.azOverrides =
              new HashMap<>(Map.of("az-1", K8S_AZ_OVERRIDES, "az-2", K8S_AZ_OVERRIDES));
        });
  }

  private void enableGFlagsSensitiveDataApiRedaction() {
    when(mockRuntimeConfig.getBoolean(
            GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey()))
        .thenReturn(true);
  }

  private UserIntent storedPrimaryIntent(Universe u) {
    return Universe.getOrBadRequest(u.getUniverseUUID())
        .getUniverseDetails()
        .getPrimaryCluster()
        .userIntent;
  }

  // Binds a configure response as the edit and read replica create APIs bind their requests.
  private UniverseConfigureTaskParams bindConfigureResponse(String body, Universe u) {
    return UniverseControllerRequestBinder.mergeBoundTaskParamsWithUniverse(
        Json.fromJson(Json.parse(body), UniverseConfigureTaskParams.class),
        Universe.getOrBadRequest(u.getUniverseUUID()),
        UniverseConfigureTaskParams.class);
  }

  private Universe setUpUniverse(CloudType providerType) {
    Provider p =
        Provider.create(
            customer.getUuid(),
            providerType,
            providerType.name() + " Provider",
            new ProviderDetails());
    String accessKeyCode = "someKeyCode";
    AccessKey.create(p.getUuid(), accessKeyCode, new AccessKey.KeyInfo());
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ 2", "subnet-2");
    AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ 3", "subnet-3");
    Universe u =
        createUniverse(
            "Test universe", UUID.randomUUID(), customer.getId(), providerType, placement(p));
    InstanceType i =
        InstanceType.upsert(
            p.getUuid(), "c3.xlarge", 10, 5.5, new InstanceType.InstanceTypeDetails());
    Universe result =
        Universe.saveDetails(
            u.getUniverseUUID(),
            universe -> {
              UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
              UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;
              userIntent.regionList = Collections.singletonList(r.getUuid());

              TestUtils.existingProviderInitializer(
                      u.getUniverseDetails().getPrimaryCluster().userIntent)
                  .setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 100))
                  .setInstanceType(i.getInstanceTypeCode());

              PlacementInfoUtil.updateUniverseDefinition(
                  universeDetails,
                  customer.getId(),
                  universeDetails.getPrimaryCluster().uuid,
                  CREATE);
              AtomicInteger idx = new AtomicInteger();
              universeDetails.nodeDetailsSet.forEach(
                  node -> {
                    node.state = NodeState.Live;
                    node.nodeName =
                        UniverseDefinitionTaskBase.getNodeName(
                            universeDetails.getPrimaryCluster(),
                            "",
                            universeDetails.nodePrefix,
                            idx.incrementAndGet(),
                            node.cloudInfo.region,
                            node.cloudInfo.az);
                  });
              universe.setUniverseDetails(universeDetails);
            });
    return result;
  }

  private void testGetAvailableOptions(
      Consumer<UniverseDefinitionTaskParams> mutator,
      UniverseConfigureTaskParams.ClusterOperationType operationType,
      UniverseDefinitionTaskParams.UpdateOptions... expectedOptions)
      throws IOException {
    testGetAvailableOptions(CloudType.aws, mutator, operationType, expectedOptions);
  }

  private void testGetAvailableOptions(
      CloudType providerType,
      Consumer<UniverseDefinitionTaskParams> mutator,
      UniverseConfigureTaskParams.ClusterOperationType operationType,
      UniverseDefinitionTaskParams.UpdateOptions... expectedOptions)
      throws IOException {
    testGetAvailableOptions(
        providerType, mutator, (universe, body) -> {}, operationType, expectedOptions);
  }

  private void testGetAvailableOptions(
      CloudType providerType,
      Consumer<UniverseDefinitionTaskParams> mutator,
      BiConsumer<Universe, ObjectNode> bodyMutator,
      UniverseConfigureTaskParams.ClusterOperationType operationType,
      UniverseDefinitionTaskParams.UpdateOptions... expectedOptions)
      throws IOException {
    Universe u = createUniverse(customer.getId());
    Provider provider = Provider.create(customer.getUuid(), providerType, "Provider");
    Region region = Region.create(provider, "test-region", "Region 1", "yb-image-1");
    AvailabilityZone.createOrThrow(region, "az-1", "az-1", "subnet-1");
    // create default universe
    UserIntent userIntent = new UserIntent();
    userIntent.numNodes = 3;
    userIntent.ybSoftwareVersion = "yb-version";
    userIntent.replicationFactor = 3;
    userIntent.regionList = ImmutableList.of(region.getUuid());

    TestUtils.initUserIntent(
        userIntent, provider, "c5.large", ApiUtils.getDummyDeviceInfo(1, 100), "demo-access");

    u = Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater(userIntent, true));
    UniverseDefinitionTaskParams udtp = u.getUniverseDetails();
    mutator.accept(udtp);
    udtp.setUniverseUUID(u.getUniverseUUID());

    ObjectNode bodyJson = (ObjectNode) Json.toJson(udtp);
    if (udtp.getPrimaryCluster().userIntent.getInstanceTagsForProvider(provider.getUuid()).size()
        > 0) {
      ArrayNode clusters = (ArrayNode) bodyJson.get("clusters");
      ObjectNode cluster = (ObjectNode) clusters.get(0);
      ArrayNode instanceTags = Json.newArray();

      udtp.getPrimaryCluster()
          .userIntent
          .getInstanceTagsForProvider(provider.getUuid())
          .entrySet()
          .forEach(
              entry -> {
                instanceTags.add(
                    Json.newObject().put("name", entry.getKey()).put("value", entry.getValue()));
              });
      ObjectNode userIntentNode = (ObjectNode) cluster.get("userIntent");
      userIntentNode.replace("instanceTags", instanceTags);
    }
    InstanceType.upsert(
        provider.getUuid(),
        udtp.getPrimaryCluster().userIntent.getBaseInstanceType(provider.getUuid()),
        10,
        5.5,
        new InstanceType.InstanceTypeDetails());
    bodyJson.put("currentClusterType", "PRIMARY");
    bodyJson.put("clusterOperation", operationType.name());
    bodyMutator.accept(u, bodyJson);

    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + customer.getUuid() + "/universe_update_options",
            authToken,
            bodyJson);
    assertEquals(
        Arrays.asList(expectedOptions).stream().map(o -> o.name()).collect(Collectors.toSet()),
        new HashSet<>(parseArrayOfStrings(result)));
  }

  private List<String> parseArrayOfStrings(Result result) throws IOException {
    ObjectMapper mapper = new ObjectMapper();
    String[] strings =
        mapper.readValue(
            contentAsString(result),
            TypeFactory.defaultInstance().constructArrayType(String.class));
    return Arrays.asList(strings);
  }

  private void setupDiskUpdateTest(
      int diskSize, String instanceType, PublicCloudConstants.StorageType storageType, Universe u) {

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = new UniverseDefinitionTaskParams();
          UniverseDefinitionTaskParams.UserIntent userIntent =
              new UniverseDefinitionTaskParams.UserIntent();

          DeviceInfo di = new DeviceInfo();
          di.volumeSize = diskSize;
          di.numVolumes = 2;
          di.storageType = storageType;

          ProviderInitializer providerInitializer =
              TestUtils.getProviderInitializerForTests(
                      userIntent,
                      universe
                          .getUniverseDetails()
                          .getPrimaryCluster()
                          .userIntent
                          .maybeGetSingleProviderUUID()
                          .get())
                  .setProviderType(storageType.getCloudType())
                  .setInstanceType(instanceType)
                  .setDeviceInfo(di);

          universeDetails.upsertPrimaryCluster(userIntent, null, null);
          universe.setUniverseDetails(universeDetails);
        };
    // Save the updates to the universe.
    Universe.saveDetails(u.getUniverseUUID(), updater);
  }
}
