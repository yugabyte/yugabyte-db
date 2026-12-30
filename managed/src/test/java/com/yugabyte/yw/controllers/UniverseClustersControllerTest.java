/*
 * Copyright 2021 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.common.AssertHelper.assertBadRequest;
import static com.yugabyte.yw.common.AssertHelper.assertOk;
import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static com.yugabyte.yw.common.RedactingService.SECRET_REPLACEMENT;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.test.Helpers.contentAsString;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.HbaConfRedactor;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.Collections;
import java.util.HashMap;
import java.util.Map;
import java.util.UUID;
import java.util.function.Consumer;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.MockedStatic;
import org.mockito.Mockito;
import play.libs.Json;
import play.mvc.Result;

@RunWith(JUnitParamsRunner.class)
public class UniverseClustersControllerTest extends UniverseCreateControllerTestBase {

  @Before
  public void setUpTest() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.AddOnClusterCreate);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
  }

  @Override
  protected JsonNode getUniverseJson(Result universeCreateResponse) {
    String universeUUID =
        Json.parse(contentAsString(universeCreateResponse)).get("resourceUUID").asText();
    String url = "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID;
    Result getResponse = doRequestWithAuthToken("GET", url, authToken);
    assertOk(getResponse);
    return Json.parse(contentAsString(getResponse));
  }

  @Override
  protected JsonNode getUniverseDetailsJson(Result universeCreateResponse) {
    return getUniverseJson(universeCreateResponse).get("universeDetails");
  }

  @Override
  public Result sendCreateRequest(ObjectNode bodyJson) {
    ObjectNode body = bodyJson.deepCopy();
    body.remove("nodeDetailsSet");
    body.remove("nodePrefix");
    return doRequestWithAuthTokenAndBody(
        "POST", "/api/customers/" + customer.getUuid() + "/universes/clusters", authToken, body);
  }

  @Override
  public Result sendCreateRequestWithNodeDetailsSet(ObjectNode bodyJson) {
    ObjectNode body = bodyJson.deepCopy();
    body.remove("nodePrefix");
    return doRequestWithAuthTokenAndBody(
        "POST", "/api/customers/" + customer.getUuid() + "/universes/clusters", authToken, body);
  }

  @Override
  public Result sendPrimaryCreateConfigureRequest(ObjectNode body) {
    body.remove("clusterOperation");
    body.remove("currentClusterType");
    return doRequestWithAuthTokenAndBody(
        "POST", "/api/customers/" + customer.getUuid() + "/universes/clusters", authToken, body);
  }

  @Override
  public Result sendPrimaryEditConfigureRequest(ObjectNode body) {
    body.remove("clusterOperation");
    body.remove("currentClusterType");
    return doRequestWithAuthTokenAndBody(
        "PUT",
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + body.get("universeUUID").asText()
            + "/clusters/primary",
        authToken,
        body);
  }

  @Override
  public Result sendAsyncCreateConfigureRequest(ObjectNode body) {
    body.remove("clusterOperation");
    body.remove("currentClusterType");
    return doRequestWithAuthTokenAndBody(
        "POST",
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + body.get("universeUUID").asText()
            + "/clusters/read_only",
        authToken,
        body);
  }

  @Test
  public void createReadonlyClusterSuccessTest() {
    testCreateReadonlyCluster(null, null, true);
  }

  @Test
  public void createReadonlyClusterFailTest() {
    testCreateReadonlyCluster(null, intent -> intent.assignPublicIP = false, false);
  }

  @Test
  public void updatePrimaryNotConsistentFailTest() {
    Universe universe =
        ModelFactory.createFromConfig(ModelFactory.awsProvider(customer), "ahaha", "r1-az1-1-1");
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              TestUtils.existingProviderInitializer(
                      u.getUniverseDetails().getPrimaryCluster().userIntent)
                  .setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 1));
            });
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(
                universe.getUniverseDetails().getPrimaryCluster().userIntent,
                universe.getUniverseDetails().getPrimaryCluster().placementInfo));

    UniverseDefinitionTaskParams.Cluster primaryCluster =
        universe.getUniverseDetails().getPrimaryCluster();
    primaryCluster.userIntent.enableYSQLAuth = !primaryCluster.userIntent.enableYSQLAuth;
    TestUtils.existingProviderInitializer(primaryCluster.userIntent)
        .setInstanceTags(Collections.singletonMap("qq", "vv"));

    ObjectNode bodyJson = Json.newObject();
    ArrayNode clustersJsonArray = Json.newArray().add(Json.toJson(primaryCluster));
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.put("universeUUID", universe.getUniverseUUID().toString());
    bodyJson.set("nodeDetailsSet", Json.toJson(universe.getUniverseDetails().nodeDetailsSet));
    Result result = assertPlatformException(() -> sendPrimaryEditConfigureRequest(bodyJson));
    assertBadRequest(
        result,
        "Ysql auth setting should be the same for primary and readonly replica true vs false");
  }

  // The primary update submits the read replica it carries, so the read replica is checked too.
  @Test
  public void updatePrimaryRejectsReadReplicaPartitionsWithDefaultRegion() {
    Universe universe =
        ModelFactory.createFromConfig(
            ModelFactory.awsProvider(customer), "rr-default-region", "r1-az1-1-1");
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              TestUtils.existingProviderInitializer(
                      u.getUniverseDetails().getPrimaryCluster().userIntent)
                  .setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 1));
            });
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(
                universe.getUniverseDetails().getPrimaryCluster().userIntent,
                universe.getUniverseDetails().getPrimaryCluster().placementInfo));

    UniverseDefinitionTaskParams.Cluster primaryCluster =
        universe.getUniverseDetails().getPrimaryCluster();
    // A primary change, so the update gets past the no-op check.
    primaryCluster.userIntent.numNodes++;
    UniverseDefinitionTaskParams.Cluster readReplica =
        universe.getUniverseDetails().getReadOnlyClusters().get(0);
    PlacementInfo partitionPlacement =
        Json.fromJson(Json.toJson(readReplica.placementInfo), PlacementInfo.class);
    partitionPlacement.cloudList.get(0).defaultRegion =
        partitionPlacement.cloudList.get(0).regionList.get(0).uuid;
    UniverseDefinitionTaskParams.PartitionInfo partition =
        new UniverseDefinitionTaskParams.PartitionInfo();
    partition.setName("Default");
    partition.setDefaultPartition(true);
    partition.setReplicationFactor(readReplica.userIntent.replicationFactor);
    partition.setPlacement(partitionPlacement);
    readReplica.setPartitions(Collections.singletonList(partition));

    ObjectNode bodyJson = Json.newObject();
    bodyJson.set(
        "clusters", Json.newArray().add(Json.toJson(primaryCluster)).add(Json.toJson(readReplica)));
    bodyJson.put("universeUUID", universe.getUniverseUUID().toString());
    bodyJson.set("nodeDetailsSet", Json.toJson(universe.getUniverseDetails().nodeDetailsSet));
    Result result = assertPlatformException(() -> sendPrimaryEditConfigureRequest(bodyJson));
    assertBadRequest(
        result, "Default region cannot be set for a read replica cluster with partitions");
    verify(mockCommissioner, never()).submit(any(TaskType.class), any());
  }

  @Test
  public void updatePrimaryEnablingYbdbInbuiltYbcOnVmFailTest() {
    Universe universe =
        ModelFactory.createFromConfig(ModelFactory.awsProvider(customer), "ahaha", "r1-az1-1-1");
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              TestUtils.existingProviderInitializer(
                      u.getUniverseDetails().getPrimaryCluster().userIntent)
                  .setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 1));
            });
    UniverseDefinitionTaskParams.Cluster primaryCluster =
        universe.getUniverseDetails().getPrimaryCluster();
    primaryCluster.userIntent.setUseYbdbInbuiltYbc(true);
    // The device change makes configure replace every node, and the per-node check that keeps an
    // existing node's YBC setting skips nodes being replaced.
    TestUtils.existingProviderInitializer(primaryCluster.userIntent)
        .updateDeviceInfo(deviceInfo -> deviceInfo.volumeSize += 50);
    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", Json.newArray().add(Json.toJson(primaryCluster)));
    bodyJson.put("universeUUID", universe.getUniverseUUID().toString());
    bodyJson.set("nodeDetailsSet", Json.toJson(universe.getUniverseDetails().nodeDetailsSet));

    Result result = assertPlatformException(() -> sendPrimaryEditConfigureRequest(bodyJson));

    assertBadRequest(result, "useYbdbInbuiltYbc is supported only for Kubernetes universes.");
    verify(mockCommissioner, never())
        .submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class));
  }

  @Test
  @Parameters({"true, true", "true, false", "false, true", "false, false"})
  public void updateReadOnlyClusterKeepsTheExpectedUniverseVersion(
      boolean redaction, boolean sendVersion) {
    when(mockRuntimeConfig.getBoolean(
            GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey()))
        .thenReturn(redaction);
    Universe universe =
        ModelFactory.createFromConfig(ModelFactory.awsProvider(customer), "ahaha", "r1-az1-1-1");
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              TestUtils.existingProviderInitializer(
                      u.getUniverseDetails().getPrimaryCluster().userIntent)
                  .setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 1));
            });
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(
                universe.getUniverseDetails().getPrimaryCluster().userIntent,
                universe.getUniverseDetails().getPrimaryCluster().placementInfo));
    int staleVersion = universe.getVersion();
    // Another change, such as a gflags upgrade, lands after the edit form loaded the universe.
    Universe current = Universe.saveDetails(universe.getUniverseUUID(), u -> {});
    assertNotEquals(staleVersion, current.getVersion());

    UniverseDefinitionTaskParams.Cluster readReplica =
        universe.getUniverseDetails().getReadOnlyClusters().get(0);
    readReplica.userIntent.numNodes++;
    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", Json.newArray().add(Json.toJson(readReplica)));
    bodyJson.put("universeUUID", universe.getUniverseUUID().toString());
    bodyJson.set("nodeDetailsSet", Json.toJson(universe.getUniverseDetails().nodeDetailsSet));
    if (sendVersion) {
      bodyJson.put("expectedUniverseVersion", staleVersion);
    }
    Result result =
        doRequestWithAuthTokenAndBody(
            "PUT",
            "/api/customers/"
                + customer.getUuid()
                + "/universes/"
                + universe.getUniverseUUID()
                + "/clusters/read_only",
            authToken,
            bodyJson);
    assertOk(result);

    ArgumentCaptor<UniverseDefinitionTaskParams> taskParams =
        ArgumentCaptor.forClass(UniverseDefinitionTaskParams.class);
    verify(mockCommissioner).submit(any(TaskType.class), taskParams.capture());
    // As with redaction off: the task rejects a stale version, and -1 skips the check.
    assertEquals(
        sendVersion ? staleVersion : -1, (int) taskParams.getValue().expectedUniverseVersion);
  }

  private Universe setUpUniverseWithReadReplicaGFlags(boolean redaction) {
    when(mockRuntimeConfig.getBoolean(
            GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey()))
        .thenReturn(redaction);
    Universe universe =
        ModelFactory.createFromConfig(ModelFactory.awsProvider(customer), "ahaha", "r1-az1-1-1");
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              TestUtils.existingProviderInitializer(
                      u.getUniverseDetails().getPrimaryCluster().userIntent)
                  .setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 1));
            });
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(
                universe.getUniverseDetails().getPrimaryCluster().userIntent,
                universe.getUniverseDetails().getPrimaryCluster().placementInfo));
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UserIntent intent = u.getUniverseDetails().getReadOnlyClusters().get(0).userIntent;
          intent.specificGFlags =
              SpecificGFlags.construct(
                  new HashMap<>(Map.of("max_log_size", "100")),
                  new HashMap<>(Map.of("log_min_seconds_to_retain", "3600")));
          intent.masterGFlags = new HashMap<>(Map.of("max_log_size", "100"));
          intent.tserverGFlags = new HashMap<>(Map.of("log_min_seconds_to_retain", "3600"));
        });
  }

  /** A copy of the stored read replica, so changing it leaves the stored one as it is. */
  private static UniverseDefinitionTaskParams.Cluster copyOfReadReplica(Universe universe) {
    return Json.fromJson(
        Json.toJson(universe.getUniverseDetails().getReadOnlyClusters().get(0)),
        UniverseDefinitionTaskParams.Cluster.class);
  }

  private Result sendReadOnlyClusterEdit(
      Universe universe, UniverseDefinitionTaskParams.Cluster readReplica) {
    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", Json.newArray().add(Json.toJson(readReplica)));
    bodyJson.put("universeUUID", universe.getUniverseUUID().toString());
    bodyJson.set("nodeDetailsSet", Json.toJson(universe.getUniverseDetails().nodeDetailsSet));
    return doRequestWithAuthTokenAndBody(
        "PUT",
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/clusters/read_only",
        authToken,
        bodyJson);
  }

  @Test
  @Parameters({"true", "false"})
  public void updateReadOnlyClusterFullMoveRejectsGFlagsChange(boolean redaction) {
    Universe universe = setUpUniverseWithReadReplicaGFlags(redaction);
    UniverseDefinitionTaskParams.Cluster readReplica = copyOfReadReplica(universe);
    // The device change makes configure replace every node, so no existing node is left.
    TestUtils.existingProviderInitializer(readReplica.userIntent)
        .updateDeviceInfo(deviceInfo -> deviceInfo.volumeSize += 50);
    readReplica.userIntent.specificGFlags =
        SpecificGFlags.construct(
            new HashMap<>(Map.of("max_log_size", "100")),
            new HashMap<>(Map.of("log_min_seconds_to_retain", "60")));

    Result result = assertPlatformException(() -> sendReadOnlyClusterEdit(universe, readReplica));

    assertBadRequest(result, "Cannot change tserver gflags for new node");
    verify(mockCommissioner, never())
        .submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class));
  }

  @Test
  @Parameters({"true", "false"})
  public void updateReadOnlyClusterKeepsStoredLegacyGFlags(boolean redaction) {
    Universe universe = setUpUniverseWithReadReplicaGFlags(redaction);
    UserIntent stored = copyOfReadReplica(universe).userIntent;
    UniverseDefinitionTaskParams.Cluster readReplica = copyOfReadReplica(universe);
    readReplica.userIntent.numNodes++;
    // The nodes get their gflags from specificGFlags, so a change to these maps reaches no node
    // and passes the per-node check.
    readReplica.userIntent.masterGFlags = new HashMap<>(Map.of("max_log_size", "200"));
    readReplica.userIntent.tserverGFlags = new HashMap<>(Map.of("log_min_seconds_to_retain", "60"));

    assertOk(sendReadOnlyClusterEdit(universe, readReplica));

    ArgumentCaptor<UniverseDefinitionTaskParams> taskParams =
        ArgumentCaptor.forClass(UniverseDefinitionTaskParams.class);
    verify(mockCommissioner).submit(any(TaskType.class), taskParams.capture());
    UserIntent submitted = taskParams.getValue().getReadOnlyClusters().get(0).userIntent;
    assertEquals(stored.numNodes + 1, submitted.numNodes);
    assertEquals(stored.specificGFlags, submitted.specificGFlags);
    assertEquals(stored.masterGFlags, submitted.masterGFlags);
    assertEquals(stored.tserverGFlags, submitted.tserverGFlags);
  }

  @Test
  public void createReadonlyClusterDeprecatedApiFipsGFlagDisabledFailTest() {
    Universe universe = ModelFactory.createUniverse(customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(), univ -> univ.getUniverseDetails().fipsEnabled = true);
    Provider p = ModelFactory.awsProvider(customer);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    UniverseDefinitionTaskParams.Cluster newCluster =
        new UniverseDefinitionTaskParams.Cluster(
            UniverseDefinitionTaskParams.ClusterType.ASYNC,
            universe.getUniverseDetails().getPrimaryCluster().userIntent);
    newCluster.uuid = UUID.randomUUID();
    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.volumeSize = 10;
    deviceInfo.numVolumes = 2;
    deviceInfo.storageType = PublicCloudConstants.StorageType.GP2;
    TestUtils.initUserIntent(newCluster.userIntent, p, "c3.xlarge", deviceInfo, "demo-access");
    newCluster.userIntent.regionList = Collections.singletonList(r.getUuid());
    newCluster.userIntent.replicationFactor = 1;
    newCluster.userIntent.numNodes = 1;
    newCluster.placementInfo =
        PlacementInfoUtil.getPlacementInfo(
            UniverseDefinitionTaskParams.ClusterType.ASYNC,
            newCluster.userIntent,
            1,
            null,
            Collections.emptyList());
    newCluster.userIntent.specificGFlags =
        SpecificGFlags.construct(
            Collections.emptyMap(), Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "false"));

    // No fipsEnabled in the request: the universe's setting applies.
    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("clusters", Json.newArray().add(Json.toJson(newCluster)));
    bodyJson.set("nodeDetailsSet", Json.newArray());
    bodyJson.put("universeUUID", universe.getUniverseUUID().toString());
    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "POST",
                    "/api/customers/"
                        + customer.getUuid()
                        + "/universes/"
                        + universe.getUniverseUUID()
                        + "/cluster",
                    authToken,
                    bodyJson));
    assertBadRequest(result, "FIPS enabled universe");
  }

  @Test
  public void createReadonlyClusterAllowsRedactedInOtherGFlags() {
    enableGFlagsSensitiveDataApiRedaction();
    testCreateReadonlyCluster(
        null,
        intent ->
            intent.specificGFlags =
                SpecificGFlags.construct(
                    Collections.emptyMap(),
                    Map.of("ysql_pg_conf_csv", "application_name=" + SECRET_REPLACEMENT)),
        true);
  }

  @Test
  @Parameters({
    "ycql_ldap_bind_passwd, " + SECRET_REPLACEMENT,
    GFlagsUtil.YSQL_HBA_CONF_CSV
        + ", host all all 0.0.0.0/0 ldap ldapbindpasswd="
        + SECRET_REPLACEMENT,
  })
  public void createReadonlyClusterRejectsRedactedSensitiveGFlags(String gflag, String value) {
    enableGFlagsSensitiveDataApiRedaction();
    ObjectNode bodyJson =
        createReadonlyClusterBody(
            null,
            intent ->
                intent.specificGFlags =
                    SpecificGFlags.construct(Collections.emptyMap(), Map.of(gflag, value)));
    Result result = assertPlatformException(() -> sendAsyncCreateConfigureRequest(bodyJson));
    assertBadRequest(result, "a new cluster has no stored value to restore it from");
  }

  @Test
  public void createReadonlyClusterInheritingIgnoresItsOwnRedactedGFlags() {
    enableGFlagsSensitiveDataApiRedaction();
    // createCluster replaces an inheriting read replica's gflags with the primary's.
    testCreateReadonlyCluster(
        primary ->
            primary.specificGFlags =
                SpecificGFlags.construct(
                    Collections.emptyMap(), Map.of("ycql_ldap_bind_passwd", "dummy-bind-pass")),
        intent -> {
          intent.specificGFlags =
              SpecificGFlags.construct(
                  Collections.emptyMap(), Map.of("ycql_ldap_bind_passwd", SECRET_REPLACEMENT));
          intent.specificGFlags.setInheritFromPrimary(true);
        },
        true);
  }

  private static final String K8S_OVERRIDES =
      "gflags:\n  tserver:\n    ycql_ldap_bind_passwd: dummy-bind-pass\n";
  private static final Map<String, String> K8S_AZ_OVERRIDES =
      Map.of(
          "az-1",
          "gflags:\n  master:\n    ysql_hba_conf_csv: \"host all all 0.0.0.0/0 ldap"
              + " ldapbindpasswd=dummy-hba-pass\"\n");

  private Universe createUniverseWithK8sOverrides(String overrides, Map<String, String> az) {
    return Universe.saveDetails(
        ModelFactory.createUniverse(customer.getId()).getUniverseUUID(),
        u -> {
          u.getUniverseDetails().getPrimaryCluster().userIntent.universeOverrides = overrides;
          u.getUniverseDetails().getPrimaryCluster().userIntent.azOverrides =
              az == null ? null : new HashMap<>(az);
        });
  }

  /** The universe details as the API returns them, bound back as an edit request. */
  private UniverseDefinitionTaskParams paramsFromResponse(Universe universe) {
    JsonNode response =
        RedactingService.filterSecretFields(
            Json.toJson(universe.getUniverseDetails()), RedactionTarget.APIS);
    return Json.fromJson(response, UniverseDefinitionTaskParams.class);
  }

  @Test
  public void editRestoresTheKubernetesOverridesTheResponseRedacts() {
    enableGFlagsSensitiveDataApiRedaction();
    Universe universe = createUniverseWithK8sOverrides(K8S_OVERRIDES, K8S_AZ_OVERRIDES);
    UniverseDefinitionTaskParams params = paramsFromResponse(universe);
    UserIntent sent = params.getPrimaryCluster().userIntent;
    assertFalse(Json.toJson(sent).toString(), Json.toJson(sent).toString().contains("dummy-"));
    String edit = "tserver:\n  podLabels:\n    env: test\n";
    sent.universeOverrides += edit;

    UserIntent merged =
        UniverseControllerRequestBinder.mergeBoundTaskParamsWithUniverse(
                params, universe, UniverseDefinitionTaskParams.class)
            .getPrimaryCluster()
            .userIntent;
    assertEquals(K8S_OVERRIDES + edit, merged.universeOverrides);
    assertEquals(K8S_AZ_OVERRIDES, merged.azOverrides);
  }

  @Test
  public void editRejectsRedactedKubernetesOverridesWithNothingStoredToRestore() {
    enableGFlagsSensitiveDataApiRedaction();
    Universe universe = createUniverseWithK8sOverrides("tserver:\n  cpu: 2\n", null);
    UniverseDefinitionTaskParams params = paramsFromResponse(universe);
    params.getPrimaryCluster().userIntent.universeOverrides =
        K8S_OVERRIDES.replace("dummy-bind-pass", SECRET_REPLACEMENT);
    Result result =
        assertPlatformException(
            () ->
                UniverseControllerRequestBinder.mergeBoundTaskParamsWithUniverse(
                    params, universe, UniverseDefinitionTaskParams.class));
    assertBadRequest(result, "nothing is stored at the same place to restore it from");
  }

  @Test
  public void addReadReplicaRejectsRedactedKubernetesOverrides() {
    enableGFlagsSensitiveDataApiRedaction();
    Universe universe = createUniverseWithK8sOverrides(K8S_OVERRIDES, null);
    UniverseDefinitionTaskParams params = paramsFromResponse(universe);
    // A new cluster has nothing stored to restore from.
    UniverseDefinitionTaskParams.Cluster readReplica =
        new UniverseDefinitionTaskParams.Cluster(
            UniverseDefinitionTaskParams.ClusterType.ASYNC,
            params.getPrimaryCluster().userIntent.clone());
    readReplica.uuid = UUID.randomUUID();
    readReplica.userIntent.universeOverrides =
        params.getPrimaryCluster().userIntent.universeOverrides;
    params.clusters.add(readReplica);

    Result result =
        assertPlatformException(
            () ->
                UniverseControllerRequestBinder.mergeBoundTaskParamsWithUniverse(
                    params, universe, UniverseDefinitionTaskParams.class));
    assertBadRequest(result, "Kubernetes universe overrides");
  }

  // Edits and upgrades bind the universe's own overrides; a stored REDACTED there must not block.
  @Test
  public void editWithUnchangedOverridesHoldingAStoredRedactedValue() {
    enableGFlagsSensitiveDataApiRedaction();
    String stored = K8S_OVERRIDES.replace("dummy-bind-pass", SECRET_REPLACEMENT);
    Universe universe = createUniverseWithK8sOverrides(stored, null);
    UniverseDefinitionTaskParams merged =
        UniverseControllerRequestBinder.mergeBoundTaskParamsWithUniverse(
            paramsFromResponse(universe), universe, UniverseDefinitionTaskParams.class);
    assertEquals(stored, merged.getPrimaryCluster().userIntent.universeOverrides);
  }

  @Test
  public void editRestoresKubernetesOverridesWhoseRedactionFails() {
    enableGFlagsSensitiveDataApiRedaction();
    String stored = K8S_AZ_OVERRIDES.get("az-1") + "tserver:\n  podLabels:\n    edit: fails\n";
    Universe universe = createUniverseWithK8sOverrides(stored, Map.of("az-1", stored));
    try (MockedStatic<HbaConfRedactor> hba =
        Mockito.mockStatic(HbaConfRedactor.class, Mockito.CALLS_REAL_METHODS)) {
      hba.when(() -> HbaConfRedactor.redact(anyString())).thenThrow(new IllegalStateException());
      UniverseDefinitionTaskParams params = paramsFromResponse(universe);
      UserIntent sent = params.getPrimaryCluster().userIntent;
      assertEquals(SECRET_REPLACEMENT, sent.universeOverrides);
      assertEquals(Map.of("az-1", SECRET_REPLACEMENT), sent.azOverrides);

      UserIntent merged =
          UniverseControllerRequestBinder.mergeBoundTaskParamsWithUniverse(
                  params, universe, UniverseDefinitionTaskParams.class)
              .getPrimaryCluster()
              .userIntent;
      assertEquals(stored, merged.universeOverrides);
      assertEquals(Map.of("az-1", stored), merged.azOverrides);
    }
  }

  @Test
  public void editLeavesKubernetesOverridesAsSentWithRedactionOff() {
    Universe universe = createUniverseWithK8sOverrides(K8S_OVERRIDES, null);
    UniverseDefinitionTaskParams params = paramsFromResponse(universe);
    assertEquals(K8S_OVERRIDES, params.getPrimaryCluster().userIntent.universeOverrides);
    String sent = K8S_OVERRIDES.replace("dummy-bind-pass", SECRET_REPLACEMENT);
    params.getPrimaryCluster().userIntent.universeOverrides = sent;
    UniverseDefinitionTaskParams merged =
        UniverseControllerRequestBinder.mergeBoundTaskParamsWithUniverse(
            params, universe, UniverseDefinitionTaskParams.class);
    assertEquals(sent, merged.getPrimaryCluster().userIntent.universeOverrides);
  }

  private void enableGFlagsSensitiveDataApiRedaction() {
    when(mockRuntimeConfig.getBoolean(
            GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey()))
        .thenReturn(true);
  }

  private void testCreateReadonlyCluster(
      Consumer<UniverseDefinitionTaskParams.UserIntent> primaryMutator,
      Consumer<UniverseDefinitionTaskParams.UserIntent> readonlyMutator,
      boolean success) {
    ObjectNode bodyJson = createReadonlyClusterBody(primaryMutator, readonlyMutator);
    if (success) {
      Result result = sendAsyncCreateConfigureRequest(bodyJson);
      assertOk(result);
    } else {
      assertPlatformException(() -> sendAsyncCreateConfigureRequest(bodyJson));
    }
  }

  private ObjectNode createReadonlyClusterBody(
      Consumer<UniverseDefinitionTaskParams.UserIntent> primaryMutator,
      Consumer<UniverseDefinitionTaskParams.UserIntent> readonlyMutator) {
    Universe universe = ModelFactory.createUniverse(customer.getId());
    Provider p = ModelFactory.awsProvider(customer);
    Region r = Region.create(p, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ 1", "subnet-1");
    UniverseDefinitionTaskParams.Cluster primaryCluster =
        universe.getUniverseDetails().getPrimaryCluster();
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(universe.getUniverseUUID());
    UniverseDefinitionTaskParams.Cluster newCluster =
        new UniverseDefinitionTaskParams.Cluster(
            UniverseDefinitionTaskParams.ClusterType.ASYNC, primaryCluster.userIntent);
    newCluster.uuid = UUID.randomUUID();
    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.volumeSize = 10;
    deviceInfo.numVolumes = 2;
    deviceInfo.storageType = PublicCloudConstants.StorageType.GP2;

    TestUtils.initUserIntent(newCluster.userIntent, p, "c3.xlarge", deviceInfo, "demo-access");

    newCluster.userIntent.regionList = Collections.singletonList(r.getUuid());

    if (primaryMutator != null) {
      Universe.saveDetails(
          universe.getUniverseUUID(),
          univ -> {
            primaryMutator.accept(univ.getUniverseDetails().getPrimaryCluster().userIntent);
          });
    }
    if (readonlyMutator != null) {
      readonlyMutator.accept(newCluster.userIntent);
    }
    ObjectNode bodyJson = Json.newObject();
    ArrayNode clustersJsonArray = Json.newArray().add(Json.toJson(newCluster));
    bodyJson.set("clusters", clustersJsonArray);
    bodyJson.set("deviceInfo", Json.toJson(deviceInfo));
    bodyJson.put("universeUUID", universe.getUniverseUUID().toString());
    return bodyJson;
  }
}
