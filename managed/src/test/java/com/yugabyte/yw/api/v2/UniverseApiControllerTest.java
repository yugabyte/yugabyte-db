// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.api.v2;

import static com.yugabyte.yw.common.AssertHelper.assertAuditEntry;
import static com.yugabyte.yw.common.ModelFactory.createFromConfig;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsInAnyOrder;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.empty;
import static org.hamcrest.Matchers.hasSize;
import static org.hamcrest.Matchers.is;
import static org.hamcrest.Matchers.not;
import static org.hamcrest.Matchers.notNullValue;
import static org.hamcrest.Matchers.nullValue;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.test.Helpers.contentAsString;

import api.v2.handlers.UniverseManagementHandler;
import ch.qos.logback.classic.Logger;
import ch.qos.logback.classic.spi.ILoggingEvent;
import ch.qos.logback.core.read.ListAppender;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableMap;
import com.yugabyte.yba.v2.client.ApiException;
import com.yugabyte.yba.v2.client.api.UniverseApi;
import com.yugabyte.yba.v2.client.models.AvailabilityZoneNodeSpec;
import com.yugabyte.yba.v2.client.models.CheckResizeOptionsResp;
import com.yugabyte.yba.v2.client.models.CheckResizeOptionsSpec;
import com.yugabyte.yba.v2.client.models.ClusterNodeSpec;
import com.yugabyte.yba.v2.client.models.ClusterPartitionSpec;
import com.yugabyte.yba.v2.client.models.ClusterPerProcessNodeSpec;
import com.yugabyte.yba.v2.client.models.ClusterPerProviderSpec;
import com.yugabyte.yba.v2.client.models.ClusterPlacementSpec;
import com.yugabyte.yba.v2.client.models.ClusterSpec;
import com.yugabyte.yba.v2.client.models.ClusterStorageBase;
import com.yugabyte.yba.v2.client.models.ClusterStorageSpec;
import com.yugabyte.yba.v2.client.models.PerProcessNodeSpec;
import com.yugabyte.yba.v2.client.models.PerProviderResizeNodesSpec;
import com.yugabyte.yba.v2.client.models.PlacementAZ;
import com.yugabyte.yba.v2.client.models.PlacementCloud;
import com.yugabyte.yba.v2.client.models.PlacementRegion;
import com.yugabyte.yba.v2.client.models.ProviderNodeSpec;
import com.yugabyte.yba.v2.client.models.ProviderRootNodesSpec;
import com.yugabyte.yba.v2.client.models.ResizeUpdateOption;
import com.yugabyte.yba.v2.client.models.UniverseCreateSpec;
import com.yugabyte.yba.v2.client.models.UniverseDeleteSpec;
import com.yugabyte.yba.v2.client.models.UniverseListApiFilter;
import com.yugabyte.yba.v2.client.models.UniversePagedQuerySpec;
import com.yugabyte.yba.v2.client.models.UniversePagedResp;
import com.yugabyte.yba.v2.client.models.UniverseResourceDetails;
import com.yugabyte.yba.v2.client.models.UniverseResourcesPerProvider;
import com.yugabyte.yba.v2.client.models.UniverseSettings;
import com.yugabyte.yba.v2.client.models.YBATask;
import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.DestroyUniverse;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.ProviderInitializer;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.AZOverrides;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PerProcessDetails;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntentOverrides;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.ImageBundleDetails;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import io.ebean.DB;
import java.io.IOException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicReference;
import java.util.stream.Collectors;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import lombok.extern.slf4j.Slf4j;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.slf4j.LoggerFactory;
import play.libs.Json;
import play.mvc.Result;

/** Tests for Create/Get/Delete of Universe using v2.UniverseApiControllerImp */
@Slf4j
@RunWith(JUnitParamsRunner.class)
public class UniverseApiControllerTest extends UniverseTestBase {

  private void stubGFlagsValidation() throws IOException {
    when(mockGFlagsValidation.getGFlagDetails(anyString(), anyString(), anyString()))
        .thenReturn(Optional.empty());
  }

  private UniverseApi universeApi() {
    return new UniverseApi();
  }

  /** Three universes with distinct names for case-insensitive sort checks (A, M, Z). */
  private void createZamNamedUniverses() {
    createUniverse("Z-Universe", customer.getId());
    createUniverse("A-Universe", customer.getId());
    createUniverse("M-Universe", customer.getId());
  }

  private static UniverseListApiFilter nameFilter(String name) {
    UniverseListApiFilter filter = new UniverseListApiFilter();
    filter.setName(name);
    return filter;
  }

  private void assertPageListBadRequest(UniversePagedQuerySpec query) {
    ApiException e =
        assertThrows(
            ApiException.class, () -> universeApi().pageListUniverses(customer.getUuid(), query));
    assertEquals(400, e.getCode());
    assertThat(e.getResponseBody(), notNullValue());
    assertThat(e.getResponseBody(), containsString("Bean validation"));
  }

  @Test
  public void testPageListUniversesV2() throws ApiException, IOException {
    stubGFlagsValidation();
    createZamNamedUniverses();

    UniversePagedQuerySpec query = new UniversePagedQuerySpec();
    query.setOffset(1);
    query.setLimit(2);
    query.setDirection(UniversePagedQuerySpec.DirectionEnum.ASC);
    UniversePagedResp resp = universeApi().pageListUniverses(customer.getUuid(), query);
    assertThat(resp.getTotalCount(), is(3));
    assertThat(resp.getHasPrev(), is(true));
    assertThat(resp.getHasNext(), is(false));
    assertThat(resp.getEntities(), hasSize(2));
    assertThat(resp.getEntities().get(0).getSpec().getName(), is("M-Universe"));
    assertThat(resp.getEntities().get(1).getSpec().getName(), is("Z-Universe"));

    query = new UniversePagedQuerySpec();
    query.setFilter(nameFilter("A-Universe"));
    query.setLimit(10);
    resp = universeApi().pageListUniverses(customer.getUuid(), query);
    assertThat(resp.getTotalCount(), is(1));
    assertThat(resp.getEntities(), hasSize(1));
    assertThat(resp.getEntities().get(0).getSpec().getName(), is("A-Universe"));
  }

  @Test
  public void testPageListUniversesV2_descAndDefaultsAndHasNext() throws ApiException, IOException {
    stubGFlagsValidation();
    createZamNamedUniverses();

    UniversePagedQuerySpec descAll = new UniversePagedQuerySpec();
    descAll.setDirection(UniversePagedQuerySpec.DirectionEnum.DESC);
    UniversePagedResp resp = universeApi().pageListUniverses(customer.getUuid(), descAll);
    assertThat(resp.getTotalCount(), is(3));
    assertThat(resp.getEntities(), hasSize(3));
    assertThat(resp.getEntities().get(0).getSpec().getName(), is("Z-Universe"));
    assertThat(resp.getEntities().get(2).getSpec().getName(), is("A-Universe"));

    UniversePagedQuerySpec defaults = new UniversePagedQuerySpec();
    resp = universeApi().pageListUniverses(customer.getUuid(), defaults);
    assertThat(resp.getTotalCount(), is(3));
    assertThat(resp.getEntities(), hasSize(3));
    assertThat(resp.getHasPrev(), is(false));
    assertThat(resp.getHasNext(), is(false));

    UniversePagedQuerySpec firstOfMany = new UniversePagedQuerySpec();
    firstOfMany.setLimit(1);
    resp = universeApi().pageListUniverses(customer.getUuid(), firstOfMany);
    assertThat(resp.getTotalCount(), is(3));
    assertThat(resp.getEntities(), hasSize(1));
    assertThat(resp.getEntities().get(0).getSpec().getName(), is("A-Universe"));
    assertThat(resp.getHasNext(), is(true));
  }

  @Test
  public void testPageListUniversesV2_filterNoMatchAndWhitespace()
      throws ApiException, IOException {
    stubGFlagsValidation();
    createZamNamedUniverses();

    UniversePagedQuerySpec noMatch = new UniversePagedQuerySpec();
    noMatch.setFilter(nameFilter("does-not-exist"));
    noMatch.setLimit(10);
    UniversePagedResp resp = universeApi().pageListUniverses(customer.getUuid(), noMatch);
    assertThat(resp.getTotalCount(), is(0));
    assertThat(resp.getEntities(), empty());

    UniversePagedQuerySpec blankName = new UniversePagedQuerySpec();
    blankName.setFilter(nameFilter("   "));
    blankName.setLimit(10);
    resp = universeApi().pageListUniverses(customer.getUuid(), blankName);
    assertThat(resp.getTotalCount(), is(3));
    assertThat(resp.getEntities(), hasSize(3));
  }

  @Test
  public void testPageListUniversesV2_filterOffsetPastMatch() throws ApiException, IOException {
    stubGFlagsValidation();
    createZamNamedUniverses();

    UniversePagedQuerySpec query = new UniversePagedQuerySpec();
    query.setFilter(nameFilter("A-Universe"));
    query.setOffset(1);
    query.setLimit(10);
    UniversePagedResp resp = universeApi().pageListUniverses(customer.getUuid(), query);
    assertThat(resp.getTotalCount(), is(1));
    assertThat(resp.getEntities(), empty());
  }

  @Test
  public void testPageListUniversesV2_invalidPagination() throws ApiException {
    UniversePagedQuerySpec negOffset = new UniversePagedQuerySpec();
    negOffset.setOffset(-1);
    negOffset.setLimit(10);
    assertPageListBadRequest(negOffset);

    UniversePagedQuerySpec zeroLimit = new UniversePagedQuerySpec();
    zeroLimit.setLimit(0);
    assertPageListBadRequest(zeroLimit);

    UniversePagedQuerySpec limitTooLarge = new UniversePagedQuerySpec();
    limitTooLarge.setLimit(501);
    assertPageListBadRequest(limitTooLarge);
  }

  @Test
  public void testGetUniverseV2() throws ApiException, IOException {
    UUID uUUID = createUniverse(customer.getId()).getUniverseUUID();
    Universe dbUniverse =
        Universe.saveDetails(
            uUUID,
            universe -> {
              // arch
              universe.getUniverseDetails().arch = PublicCloudConstants.Architecture.aarch64;
              // systemd
              universe.getUniverseDetails().getPrimaryCluster().userIntent.useSystemd = true;
              // ysql
              universe.getUniverseDetails().getPrimaryCluster().userIntent.enableYSQL = true;
              universe.getUniverseDetails().getPrimaryCluster().userIntent.enableYSQLAuth = true;
              universe.getUniverseDetails().getPrimaryCluster().userIntent.dedicatedNodes = true;
              universe.getUniverseDetails().getPrimaryCluster().userIntent.ysqlPassword =
                  "password#1";
              // regionList
              List<Region> regions = Region.getByProvider(providerUuid);
              universe.getUniverseDetails().getPrimaryCluster().userIntent.regionList =
                  regions != null
                      ? regions.stream().map(r -> r.getUuid()).toList()
                      : new ArrayList<>();
              // Volumes
              ProviderInitializer pi =
                  TestUtils.existingProviderInitializer(
                          universe.getUniverseDetails().getPrimaryCluster().userIntent)
                      .setDeviceInfo(ApiUtils.getDummyDeviceInfo(2, 150))
                      .setMasterInstanceType("c5.4xlarge")
                      .setMasterDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 50));

              PerProcessDetails tserverDetails = new PerProcessDetails();
              tserverDetails.setInstanceType("c5.2xlarge");
              tserverDetails.setDeviceInfo(ApiUtils.getDummyDeviceInfo(2, 200));
              UserIntentOverrides userIntentOverrides = new UserIntentOverrides();
              userIntentOverrides.setPerProcess(Map.of(ServerType.TSERVER, tserverDetails));
              universe
                  .getUniverseDetails()
                  .getPrimaryCluster()
                  .userIntent
                  .setUserIntentOverrides(userIntentOverrides);
              // instanceTags
              pi.setInstanceTags(Map.of("tag1", "value1", "tag2", "value2"));
              // instanceType
              pi.setInstanceType(ApiUtils.UTIL_INST_TYPE);
              // GFlags
              universe.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags =
                  SpecificGFlags.construct(
                      Map.of("mflag1", "mval1", "mflag2", "mval2"),
                      Map.of("tflag1", "tval1", "tflag2", "tval2"));
              SpecificGFlags.PerProcessFlags azFlags = new SpecificGFlags.PerProcessFlags();
              azFlags.value.put(ServerType.MASTER, Map.of("mperaz1", "val1", "mperaz2", "val2"));
              azFlags.value.put(ServerType.TSERVER, Map.of("tperaz1", "v1", "tperaz2", "v2"));
              universe
                  .getUniverseDetails()
                  .getPrimaryCluster()
                  .userIntent
                  .specificGFlags
                  .setPerAZ(
                      Map.of(universe.getUniverseDetails().getPrimaryCluster().uuid, azFlags));
            });
    stubGFlagsValidation();
    UniverseApi api = new UniverseApi();
    com.yugabyte.yba.v2.client.models.Universe universeResp =
        api.getUniverse(customer.getUuid(), uUUID);
    validateUniverseSpec(universeResp.getSpec(), dbUniverse);
    validateUniverseInfo(universeResp.getInfo(), dbUniverse);
  }

  private static final String YCQL_LDAP_SECRET = "ycql-ldap-lr23812";
  private static final String HBA_WITH_SECRET =
      "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com ldapbindpasswd=hba-lr23812";
  private static final String HBA_REDACTED =
      "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com ldapbindpasswd=REDACTED";

  /**
   * The primary holds the LDAP gflags per process and per AZ. The stored row holds the admin
   * passwords, as rows saved before storage redaction still do.
   */
  private Universe createUniverseWithSecrets() {
    Universe universe = createUniverse("secrets-universe", customer.getId());
    Map<String, String> ldapGFlags =
        Map.of(
            "ycql_ldap_bind_passwd",
            YCQL_LDAP_SECRET,
            GFlagsUtil.YSQL_HBA_CONF_CSV,
            HBA_WITH_SECRET);
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UserIntent userIntent = u.getUniverseDetails().getPrimaryCluster().userIntent;
          userIntent.specificGFlags = SpecificGFlags.construct(ldapGFlags, ldapGFlags);
          SpecificGFlags.PerProcessFlags azFlags = new SpecificGFlags.PerProcessFlags();
          azFlags.value.put(ServerType.TSERVER, ldapGFlags);
          userIntent.specificGFlags.setPerAZ(Map.of(UUID.randomUUID(), azFlags));
        });
    ObjectNode details =
        (ObjectNode)
            Json.parse(
                DB.sqlQuery(
                        "SELECT universe_details_json FROM universe WHERE universe_uuid = :uuid")
                    .setParameter("uuid", universe.getUniverseUUID())
                    .findOne()
                    .getString("universe_details_json"));
    ObjectNode userIntent = (ObjectNode) details.at("/clusters/0/userIntent");
    userIntent.put("ysqlPassword", "ysql-admin-lr23812");
    userIntent.put("ycqlPassword", "ycql-admin-lr23812");
    DB.sqlUpdate("UPDATE universe SET universe_details_json = :json WHERE universe_uuid = :uuid")
        .setParameter("json", details.toString())
        .setParameter("uuid", universe.getUniverseUUID())
        .execute();
    return universe;
  }

  private JsonNode rawGetUniverse(UUID universeUUID) {
    Result result =
        doRequestWithAuthToken(
            "GET",
            String.format("/api/v2/customers/%s/universes/%s", customer.getUuid(), universeUUID),
            authToken);
    assertEquals(contentAsString(result), 200, result.status());
    return Json.parse(contentAsString(result));
  }

  private JsonNode rawPageListUniverses() {
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            String.format("/api/v2/customers/%s/universes/page", customer.getUuid()),
            authToken,
            Json.newObject());
    assertEquals(contentAsString(result), 200, result.status());
    return Json.parse(contentAsString(result));
  }

  private static void assertSecretsRedacted(JsonNode universe) {
    assertFalse(universe.toString(), universe.toString().contains("lr23812"));
    JsonNode gflags = universe.at("/spec/clusters/0/gflags");
    for (JsonNode processGFlags :
        List.of(
            gflags.get("tserver"),
            gflags.get("master"),
            gflags.get("az_gflags").elements().next().get("tserver"))) {
      assertEquals("REDACTED", processGFlags.get("ycql_ldap_bind_passwd").asText());
      assertEquals(HBA_REDACTED, processGFlags.get(GFlagsUtil.YSQL_HBA_CONF_CSV).asText());
    }
    assertAdminPasswordsOmitted(universe);
  }

  private static void assertAdminPasswordsOmitted(JsonNode universe) {
    for (String api : List.of("ysql", "ycql")) {
      JsonNode apiSpec = universe.at("/spec/" + api);
      assertTrue(universe.toString(), apiSpec.isObject());
      assertFalse(apiSpec.toString(), apiSpec.has("password"));
    }
  }

  @Test
  public void testGetAndListUniverseV2RedactSecrets() throws IOException {
    when(mockRuntimeConfig.getBoolean(
            GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey()))
        .thenReturn(true);
    stubGFlagsValidation();
    Universe universe = createUniverseWithSecrets();

    assertSecretsRedacted(rawGetUniverse(universe.getUniverseUUID()));
    JsonNode page = rawPageListUniverses();
    assertThat(page.get("entities").size(), is(1));
    assertSecretsRedacted(page.get("entities").get(0));
  }

  @Test
  public void testGetAndListUniverseV2RedactKubernetesOverrides() throws IOException {
    when(mockRuntimeConfig.getBoolean(
            GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey()))
        .thenReturn(true);
    stubGFlagsValidation();
    String overrides = "gflags:\n  tserver:\n    ycql_ldap_bind_passwd: " + YCQL_LDAP_SECRET + "\n";
    Universe universe = createUniverse("overrides-universe", customer.getId());
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UserIntent userIntent = u.getUniverseDetails().getPrimaryCluster().userIntent;
          userIntent.universeOverrides = overrides;
          userIntent.azOverrides = new HashMap<>(Map.of("az-1", overrides));
        });

    String redacted = "gflags:\n  tserver:\n    ycql_ldap_bind_passwd: REDACTED\n";
    for (JsonNode resp :
        List.of(
            rawGetUniverse(universe.getUniverseUUID()),
            rawPageListUniverses().get("entities").get(0))) {
      assertFalse(resp.toString(), resp.toString().contains("lr23812"));
      JsonNode providerSpec = resp.at("/spec/clusters/0/provider_spec");
      assertEquals(redacted, providerSpec.get("helm_overrides").asText());
      assertEquals(redacted, providerSpec.at("/az_helm_overrides/az-1").asText());
    }
  }

  @Test
  public void testGetUniverseV2KeepsLdapGFlagsWithApiRedactionOff() throws IOException {
    // The mocked runtime config leaves enableGFlagsSensitiveDataApiRedaction off.
    stubGFlagsValidation();
    Universe universe = createUniverseWithSecrets();

    JsonNode resp = rawGetUniverse(universe.getUniverseUUID());
    JsonNode tserver = resp.at("/spec/clusters/0/gflags/tserver");
    assertEquals(YCQL_LDAP_SECRET, tserver.get("ycql_ldap_bind_passwd").asText());
    assertEquals(HBA_WITH_SECRET, tserver.get(GFlagsUtil.YSQL_HBA_CONF_CSV).asText());
    assertAdminPasswordsOmitted(resp);
  }

  @Test
  public void testCreateUniverseV2() throws ApiException, IOException {
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2();
    AtomicReference<UniverseDefinitionTaskParams> paramsRef = new AtomicReference<>();
    setupUniverse(universeCreateSpec, paramsRef::set);
    UniverseDefinitionTaskParams v1CreateParams = paramsRef.get();

    // validate that the Universe create params matches properties specified in the createSpec
    validateUniverseCreateSpec(universeCreateSpec, v1CreateParams);
  }

  // Placing the universe in two providers that are copies of each other puts the same
  // cloud:region:zone in the placement twice. The master would reject that, so YBA must answer 400
  // and not submit the task.
  @Test
  public void testCreateUniverseV2MultiproviderDuplicateZones() throws ApiException, IOException {
    setNewUIEnabled();
    UniverseCreateSpec universeCreateSpec =
        getUniverseCreateSpecV2DuplicateZones(createDuplicateProvider());
    stubGFlagsValidation();
    when(mockRuntimeConfig.getInt("yb.universe.otel_collector_metrics_port")).thenReturn(8889);

    ApiException e =
        assertThrows(
            ApiException.class,
            () -> universeApi().createUniverse(customer.getUuid(), universeCreateSpec));

    assertDuplicateZoneRejected(e);
    verify(mockCommissioner, never()).submit(any(TaskType.class), any());
  }

  @Test
  public void testCreateUniverseV2WithAzPerProcessOverrides() throws ApiException, IOException {
    UniverseApi api = new UniverseApi();
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2();
    ClusterNodeSpec nodeSpec = universeCreateSpec.getSpec().getClusters().get(0).getNodeSpec();
    nodeSpec.setDedicatedNodes(true);

    ClusterPerProcessNodeSpec clusterMasterSpec = new ClusterPerProcessNodeSpec();
    clusterMasterSpec.setInstanceType("c5.4xlarge");
    // Explicit master storage so dedicated create does not auto-fill masterDeviceInfo from
    // deviceInfo (which would break validateUniverseCreateSpec).
    clusterMasterSpec.setStorageSpec(
        new ClusterStorageSpec()
            .volumeSize(50)
            .numVolumes(1)
            .storageType(nodeSpec.getStorageSpec().getStorageType()));
    nodeSpec.setMaster(clusterMasterSpec);

    ClusterPerProcessNodeSpec clusterTserverSpec = new ClusterPerProcessNodeSpec();
    clusterTserverSpec.setInstanceType("c5.2xlarge");
    nodeSpec.setTserver(clusterTserverSpec);

    UUID azUUID =
        AvailabilityZone.getAZsForRegion(Region.getByProvider(providerUuid).get(0).getUuid())
            .get(0)
            .getUuid();

    AvailabilityZoneNodeSpec azSpec = new AvailabilityZoneNodeSpec();
    PerProcessNodeSpec azMasterSpec = new PerProcessNodeSpec();
    azMasterSpec.setStorageSpec(new ClusterStorageBase().volumeSize(50).numVolumes(1));
    azSpec.setMaster(azMasterSpec);

    PerProcessNodeSpec azTserverSpec = new PerProcessNodeSpec();
    azTserverSpec.setStorageSpec(
        new ClusterStorageBase().volumeSize(300).diskIops(4000).numVolumes(2));
    azSpec.setTserver(azTserverSpec);

    Map<String, AvailabilityZoneNodeSpec> azNodeSpec = new HashMap<>();
    azNodeSpec.put(azUUID.toString(), azSpec);
    nodeSpec.setAzNodeSpec(azNodeSpec);

    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CreateUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseDefinitionTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    when(mockRuntimeConfig.getInt("yb.universe.otel_collector_metrics_port")).thenReturn(8889);
    stubGFlagsValidation();
    YBATask createTask = api.createUniverse(customer.getUuid(), universeCreateSpec);
    assertThat(createTask.getTaskUuid(), is(fakeTaskUUID));
    ArgumentCaptor<UniverseDefinitionTaskParams> v1CreateParamsCapture =
        ArgumentCaptor.forClass(UniverseDefinitionTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.CreateUniverse), v1CreateParamsCapture.capture());
    UniverseDefinitionTaskParams v1CreateParams = v1CreateParamsCapture.getValue();

    UserIntent userIntent = v1CreateParams.getPrimaryCluster().userIntent;
    assertThat(userIntent.dedicatedNodes, is(true));
    assertThat(userIntent.getUserIntentOverrides(), is(notNullValue()));
    assertThat(userIntent.getUserIntentOverrides().getAzOverrides(), is(notNullValue()));

    AZOverrides azOverrides = userIntent.getUserIntentOverrides().getAzOverrides().get(azUUID);
    assertThat(azOverrides, is(notNullValue()));
    assertThat(azOverrides.getPerProcess(), is(notNullValue()));
    assertThat(azOverrides.getPerProcess().get(ServerType.MASTER), is(notNullValue()));
    assertThat(azOverrides.getPerProcess().get(ServerType.TSERVER), is(notNullValue()));
    assertEquals(
        Integer.valueOf(50),
        azOverrides.getPerProcess().get(ServerType.MASTER).getDeviceInfo().volumeSize);
    assertEquals(
        Integer.valueOf(300),
        azOverrides.getPerProcess().get(ServerType.TSERVER).getDeviceInfo().volumeSize);
    assertEquals(
        Integer.valueOf(4000),
        azOverrides.getPerProcess().get(ServerType.TSERVER).getDeviceInfo().diskIops);

    NodeDetails azMasterNode = new NodeDetails();
    azMasterNode.azUuid = azUUID;
    azMasterNode.dedicatedTo = ServerType.MASTER;
    assertEquals("c5.4xlarge", userIntent.getInstanceTypeForNode(azMasterNode));

    NodeDetails azTserverNode = new NodeDetails();
    azTserverNode.azUuid = azUUID;
    azTserverNode.dedicatedTo = ServerType.TSERVER;
    assertEquals("c5.2xlarge", userIntent.getInstanceTypeForNode(azTserverNode));
    assertEquals(
        Integer.valueOf(300), userIntent.evaluateDeviceInfoForNode(azTserverNode).volumeSize);

    validateUniverseCreateSpec(universeCreateSpec, v1CreateParams);
  }

  @Test
  public void testCreateUniverseV2WithUniverseSettings() throws ApiException, IOException {
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2();
    universeCreateSpec.getSpec().universeSettings(new UniverseSettings().expertMode(true));

    UUID uuid = setupUniverse(universeCreateSpec, null);
    Universe dbUniverse = Universe.getOrBadRequest(uuid);
    assertThat(getExpertMode(dbUniverse), is(true));
    UniverseApi api = new UniverseApi();
    assertThat(
        api.getUniverse(customer.getUuid(), uuid).getSpec().getUniverseSettings().getExpertMode(),
        is(true));
  }

  @Test
  public void testCreateUniverseV2LogsNoSecrets() throws ApiException, IOException {
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2();
    universeCreateSpec
        .getSpec()
        .getClusters()
        .get(0)
        .getGflags()
        .setTserver(
            // Ordered so that a redaction fallback, which drops the text after the HBA password,
            // would also drop tflag1. ldaptls=0 keeps the password off the end of the HBA line,
            // which falls back until PLAT-23624.
            ImmutableMap.of(
                "ycql_ldap_bind_passwd",
                "ycql-bind-secret-xyz",
                "ysql_hba_conf_csv",
                "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com"
                    + " ldapbindpasswd=hba-bind-secret-xyz ldaptls=0",
                "tflag1",
                "tval1"));
    Logger logger = (Logger) LoggerFactory.getLogger(UniverseManagementHandler.class);
    ListAppender<ILoggingEvent> appender = new ListAppender<>();
    appender.start();
    logger.addAppender(appender);
    try {
      setupUniverse(universeCreateSpec, null);
    } finally {
      logger.detachAppender(appender);
    }

    List<String> logged =
        appender.list.stream()
            .map(ILoggingEvent::getFormattedMessage)
            .filter(message -> message.startsWith("Create Universe"))
            .collect(Collectors.toList());
    assertEquals(2, logged.size());
    for (String message : logged) {
      for (String secret :
          List.of(
              "ysqlPassword#1", "ycqlPassword#1", "hba-bind-secret-xyz", "ycql-bind-secret-xyz")) {
        assertFalse(secret + " in: " + message, message.contains(secret));
      }
      assertTrue(message, message.contains("tval1"));
      assertFalse(message, message.contains("_redactionParseError"));
    }
  }

  @Test
  public void testCreateUniverseV2Multiprovider() throws ApiException, IOException {
    setNewUIEnabled();
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2Geo(true);
    AtomicReference<UniverseDefinitionTaskParams> paramsRef = new AtomicReference<>();
    setupUniverse(universeCreateSpec, paramsRef::set);
    UniverseDefinitionTaskParams v1CreateParams = paramsRef.get();
    validateUniverseCreateSpec(universeCreateSpec, v1CreateParams);
    assertThat(v1CreateParams.getPrimaryCluster().userIntent.isMulticloudSupport(), is(true));
    assertThat(v1CreateParams.getPrimaryCluster().userIntent.providerSpecifications, hasSize(1));
  }

  private UniverseDefinitionTaskParams createUniverseCapturingParams(UniverseCreateSpec createSpec)
      throws ApiException, IOException {
    setNewUIEnabled();
    AtomicReference<UniverseDefinitionTaskParams> paramsRef = new AtomicReference<>();
    setupUniverse(createSpec, paramsRef::set);
    return paramsRef.get();
  }

  // A provider without zones in the placement needs no node settings yet.
  @Test
  public void testCreateUniverseV2WithUnplacedProviderSpec() throws ApiException, IOException {
    Provider unplaced = createUnplacedProvider();
    UniverseCreateSpec createSpec = getUniverseCreateSpecV2Multicloud();
    createSpec
        .getSpec()
        .getClusters()
        .get(0)
        .addProviderSpecsItem(new ClusterPerProviderSpec().provider(unplaced.getUuid()));

    UserIntent userIntent =
        createUniverseCapturingParams(createSpec).getPrimaryCluster().userIntent;

    assertNoNodeSettings(userIntent.getProviderSpecification(unplaced.getUuid()));
  }

  // Node settings become required once the provider's zones are in the placement.
  @Test
  public void testCreateUniverseV2PlacedProviderSpecWithoutNodeSettings() throws ApiException {
    setNewUIEnabled();
    Provider duplicate = createDuplicateProvider();
    UniverseCreateSpec createSpec = getUniverseCreateSpecV2Multicloud();
    ClusterSpec primarySpec = createSpec.getSpec().getClusters().get(0);
    primarySpec.addProviderSpecsItem(new ClusterPerProviderSpec().provider(duplicate.getUuid()));
    primarySpec.setPartitionsSpec(geoPartitionsWithDuplicateProvider(duplicate, false));

    ApiException ex = assertThrows(ApiException.class, () -> setupUniverse(createSpec, null));
    assertEquals(400, ex.getCode());
    assertThat(ex.getResponseBody(), containsString("nodesSpecs.tserverSpecification must be set"));
  }

  @Test
  public void testCreateUniverseV2DedicatedWithUnplacedProviderSpec()
      throws ApiException, IOException {
    Provider unplaced = createUnplacedProvider();
    UniverseCreateSpec createSpec = getUniverseCreateSpecV2Multicloud();
    ClusterSpec primarySpec = createSpec.getSpec().getClusters().get(0);
    primarySpec.dedicatedNodes(true);
    ProviderRootNodesSpec placedNodesSpec = primarySpec.getProviderSpecs().get(0).getNodesSpecs();
    placedNodesSpec.masterSpecification(
        new ProviderNodeSpec()
            .instanceType(ApiUtils.UTIL_INST_TYPE)
            .storageSpec(placedNodesSpec.getTserverSpecification().getStorageSpec()));
    primarySpec.addProviderSpecsItem(new ClusterPerProviderSpec().provider(unplaced.getUuid()));

    UserIntent userIntent =
        createUniverseCapturingParams(createSpec).getPrimaryCluster().userIntent;

    assertNoNodeSettings(userIntent.getProviderSpecification(unplaced.getUuid()));
  }

  @Test
  public void testCreateUniverseWithRRV2() throws ApiException, IOException {
    AtomicReference<UniverseDefinitionTaskParams> paramsRef = new AtomicReference<>();
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecWithRRV2();
    setupUniverse(universeCreateSpec, paramsRef::set);
    UniverseDefinitionTaskParams v1CreateParams = paramsRef.get();

    // validate that the Universe create params matches properties specified in the createSpec
    validateUniverseCreateSpec(universeCreateSpec, v1CreateParams);
  }

  @Test
  public void testCreateUniverseV2PartitionedReadReplicaWithPlainPrimary()
      throws ApiException, IOException {
    AtomicReference<UniverseDefinitionTaskParams> paramsRef = new AtomicReference<>();
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecWithRRV2();
    ClusterSpec rrClusterSpec = universeCreateSpec.getSpec().getClusters().get(1);
    List<ClusterPartitionSpec> rrPartitions = new ArrayList<>();
    for (int i = 0; i < 2; i++) {
      rrPartitions.add(
          new ClusterPartitionSpec()
              .name("rr" + i)
              .defaultPartition(i == 0)
              .tablespaceName("rr_tablespace" + i)
              .replicationFactor(3)
              .placement(
                  new ClusterPlacementSpec().cloudList(List.of(placementFromProvider(i, 3, 3)))));
    }
    rrClusterSpec.setPartitionsSpec(rrPartitions);
    rrClusterSpec.setNumNodes(6);
    setNewUIEnabled();

    // The read replica is configured on its own partitions, not with the plain primary's path.
    setupUniverse(universeCreateSpec, paramsRef::set);
    UniverseDefinitionTaskParams v1CreateParams = paramsRef.get();
    assertThat(v1CreateParams.getPrimaryCluster().isGeoPartitioned(), is(false));
    assertThat(v1CreateParams.getReadOnlyClusters().get(0).isGeoPartitioned(), is(true));
    assertThat(((UniverseConfigureTaskParams) v1CreateParams).newUI, is(false));
  }

  private UniverseCreateSpec getGeoPrimaryWithPlainReadReplicaCreateSpec() {
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2Geo(false);
    ClusterSpec rrClusterSpec = getUniverseCreateSpecWithRRV2().getSpec().getClusters().get(1);
    universeCreateSpec.getSpec().addClustersItem(rrClusterSpec);
    return universeCreateSpec;
  }

  @Test
  public void testCreateUniverseV2GeoPrimaryInitsReadReplicaDefaultPartition()
      throws ApiException, IOException {
    UniverseCreateSpec universeCreateSpec = getGeoPrimaryWithPlainReadReplicaCreateSpec();
    universeCreateSpec
        .getSpec()
        .getClusters()
        .get(1)
        .setPlacementSpec(
            new ClusterPlacementSpec().cloudList(List.of(placementFromProvider(0, 3, 3))));
    setNewUIEnabled();
    AtomicReference<UniverseDefinitionTaskParams> paramsRef = new AtomicReference<>();
    setupUniverse(universeCreateSpec, paramsRef::set);

    UniverseDefinitionTaskParams.Cluster readReplica = paramsRef.get().getReadOnlyClusters().get(0);
    assertThat(readReplica.getPartitions(), hasSize(1));
    UniverseDefinitionTaskParams.PartitionInfo partition = readReplica.getPartitions().get(0);
    assertThat(partition.isDefaultPartition(), is(true));
    assertThat(partition.getReplicationFactor(), is(3));
  }

  @Test
  public void testCreateUniverseV2ReadReplicaDefaultPartitionDropsDefaultRegion()
      throws ApiException, IOException {
    UniverseCreateSpec universeCreateSpec = getGeoPrimaryWithPlainReadReplicaCreateSpec();
    PlacementCloud rrCloud = placementFromProvider(0, 3, 3);
    rrCloud.setDefaultRegion(rrCloud.getRegionList().get(0).getUuid());
    universeCreateSpec
        .getSpec()
        .getClusters()
        .get(1)
        .setPlacementSpec(new ClusterPlacementSpec().cloudList(List.of(rrCloud)));
    setNewUIEnabled();
    AtomicReference<UniverseDefinitionTaskParams> paramsRef = new AtomicReference<>();
    setupUniverse(universeCreateSpec, paramsRef::set);

    UniverseDefinitionTaskParams.Cluster readReplica = paramsRef.get().getReadOnlyClusters().get(0);
    assertThat(readReplica.getPartitions(), hasSize(1));
    PlacementInfo partitionPlacement = readReplica.getPartitions().get(0).getPlacement();
    assertThat(partitionPlacement == readReplica.placementInfo, is(false));
    partitionPlacement.cloudList.forEach(cloud -> assertThat(cloud.defaultRegion, nullValue()));
  }

  @Test
  public void testCreateUniverseV2GeoPrimaryReadReplicaWithoutPlacement() {
    UniverseCreateSpec universeCreateSpec = getGeoPrimaryWithPlainReadReplicaCreateSpec();
    setNewUIEnabled();
    ApiException ex =
        assertThrows(
            ApiException.class,
            () -> new UniverseApi().createUniverse(customer.getUuid(), universeCreateSpec));
    assertEquals(400, ex.getCode());
    assertThat(ex.getResponseBody(), containsString("Placement should be provided"));
  }

  @Test
  public void testCreateUniverseV2PartitionsWithDefaultRegion() throws ApiException, IOException {
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2Geo(false);
    PlacementCloud placementCloud = placementFromProvider(0, 5, 3);
    placementCloud.setDefaultRegion(placementCloud.getRegionList().get(0).getUuid());
    universeCreateSpec
        .getSpec()
        .getClusters()
        .get(0)
        .setPlacementSpec(new ClusterPlacementSpec().cloudList(List.of(placementCloud)));

    // A v2 request with partitions takes the partitions path, so the default-region guard of the
    // v1 path does not apply.
    AtomicReference<UniverseDefinitionTaskParams> paramsRef = new AtomicReference<>();
    setupUniverse(universeCreateSpec, paramsRef::set);
    assertThat(((UniverseConfigureTaskParams) paramsRef.get()).newUI, is(true));
  }

  // With partitions num_nodes is read-only: it may be omitted, and a wrong value is ignored.
  private void assertCreateGeoNumNodesFromPartitions(Integer numNodes)
      throws ApiException, IOException {
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2Geo(false);
    ClusterSpec primarySpec = universeCreateSpec.getSpec().getClusters().get(0);
    int partitionNodes = primarySpec.getNumNodes();
    primarySpec.setNumNodes(numNodes);
    AtomicReference<UniverseDefinitionTaskParams> paramsRef = new AtomicReference<>();
    setupUniverse(universeCreateSpec, paramsRef::set);
    assertThat(paramsRef.get().getPrimaryCluster().userIntent.numNodes, is(partitionNodes));
  }

  @Test
  public void testCreateUniverseV2GeoWithoutNumNodes() throws ApiException, IOException {
    assertCreateGeoNumNodesFromPartitions(null);
  }

  @Test
  public void testCreateUniverseV2GeoIgnoresNumNodes() throws ApiException, IOException {
    assertCreateGeoNumNodesFromPartitions(100);
  }

  @Test
  public void testCreateUniverseV2WithoutNumNodesAndPartitions() {
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2();
    universeCreateSpec.getSpec().getClusters().get(0).setNumNodes(null);
    ApiException ex =
        assertThrows(
            ApiException.class,
            () -> new UniverseApi().createUniverse(customer.getUuid(), universeCreateSpec));
    assertEquals(400, ex.getCode());
    assertThat(ex.getResponseBody(), containsString("num_nodes is required"));
  }

  @Test
  public void testCreateUniverseV2Geo() throws ApiException, IOException {
    AtomicReference<UniverseDefinitionTaskParams> paramsRef = new AtomicReference<>();
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2Geo(false);
    setNewUIEnabled();
    setupUniverse(universeCreateSpec, paramsRef::set);
    UniverseDefinitionTaskParams v1CreateParams = paramsRef.get();

    // validate that the Universe create params matches properties specified in the createSpec
    validateUniverseCreateSpec(universeCreateSpec, v1CreateParams);

    assertThat(v1CreateParams.getPrimaryCluster().isGeoPartitioned(), is(true));

    UniverseApi api = new UniverseApi();
    com.yugabyte.yba.v2.client.models.Universe universeResp =
        api.getUniverse(customer.getUuid(), v1CreateParams.getUniverseUUID());

    assertThat(universeResp.getInfo().getClusters().get(0).getGeoPartitioned(), is(true));
  }

  @Test
  public void testDeleteUniverseV2() throws ApiException {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.DestroyUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(DestroyUniverse.Params.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = createUniverse(customer.getId());
    // Add the cloud info into the universe.
    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = new UniverseDefinitionTaskParams();
          UniverseDefinitionTaskParams.UserIntent userIntent =
              new UniverseDefinitionTaskParams.UserIntent();
          userIntent.providerType = Common.CloudType.aws;
          universeDetails.upsertPrimaryCluster(userIntent, null, null);
          universe.setUniverseDetails(universeDetails);
        };
    // Save the updates to the universe.
    Universe.saveDetails(u.getUniverseUUID(), updater);

    UniverseApi api = new UniverseApi();
    YBATask deleteTask = api.deleteUniverse(customer.getUuid(), u.getUniverseUUID(), null);
    UUID taskUUID = deleteTask.getTaskUuid();
    assertThat(taskUUID, is(fakeTaskUUID));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  @Parameters({
    "true, true, false",
    "false, true, true",
    "true, false, false",
    "false, false, true",
    "null, true, false",
  })
  public void testDeleteUniverseWithParamsV2(
      Boolean isForceDelete, Boolean isDeleteBackups, Boolean isDeleteAssociatedCerts)
      throws ApiException {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.DestroyUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(DestroyUniverse.Params.class)))
        .thenReturn(fakeTaskUUID);
    Universe u = createUniverse(customer.getId());
    // Add the cloud info into the universe.
    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = new UniverseDefinitionTaskParams();
          UniverseDefinitionTaskParams.UserIntent userIntent =
              new UniverseDefinitionTaskParams.UserIntent();
          userIntent.providerType = Common.CloudType.aws;
          universeDetails.upsertPrimaryCluster(userIntent, null, null);
          universe.setUniverseDetails(universeDetails);
        };
    // Save the updates to the universe.
    Universe.saveDetails(u.getUniverseUUID(), updater);

    UniverseDeleteSpec universeDeleteSpec = new UniverseDeleteSpec();
    universeDeleteSpec
        .isForceDelete(isForceDelete)
        .isDeleteBackups(isDeleteBackups)
        .isDeleteAssociatedCerts(isDeleteAssociatedCerts);
    UniverseApi api = new UniverseApi();
    YBATask deleteTask =
        api.deleteUniverse(customer.getUuid(), u.getUniverseUUID(), universeDeleteSpec);
    UUID taskUUID = deleteTask.getTaskUuid();
    assertThat(taskUUID, is(fakeTaskUUID));
    assertAuditEntry(1, customer.getUuid());
    ArgumentCaptor<DestroyUniverse.Params> destroyParams =
        ArgumentCaptor.forClass(DestroyUniverse.Params.class);
    verify(mockCommissioner).submit(eq(TaskType.DestroyUniverse), destroyParams.capture());
    assertThat(destroyParams.getValue().isForceDelete, is(isForceDelete));
    assertThat(destroyParams.getValue().isDeleteBackups, is(isDeleteBackups));
    assertThat(destroyParams.getValue().isDeleteAssociatedCerts, is(isDeleteAssociatedCerts));
  }

  @Test
  public void testGetResizeOptions() throws ApiException, IOException {
    Universe universe =
        createFromConfig(
            Provider.getOrBadRequest(providerUuid),
            "Existing",
            "r1-z1r1-3-2;r1-z2r1-3-2;r1-z3r1-3-1");
    UUID uUUID = universe.getUniverseUUID();
    UniverseApi api = new UniverseApi();
    com.yugabyte.yba.v2.client.models.Universe universeResp =
        api.getUniverse(customer.getUuid(), uUUID);
    ClusterSpec clusterSpec = universeResp.getSpec().getClusters().get(0);
    String newInstanceType = "c4.xlarge";
    InstanceType i =
        InstanceType.upsert(
            providerUuid, newInstanceType, 10, 5.5, new InstanceType.InstanceTypeDetails());
    ClusterNodeSpec nodeSpec = universeResp.getSpec().getClusters().get(0).getNodeSpec();

    CheckResizeOptionsSpec spec =
        new CheckResizeOptionsSpec().nodeSpec(nodeSpec).clusterUuid(clusterSpec.getUuid());

    CheckResizeOptionsResp checkResizeOptionsResp =
        api.checkResizeOptions(customer.getUuid(), uUUID, spec);
    assertThat(checkResizeOptionsResp.getHasResizeChanges(), is(false));
    assertThat(checkResizeOptionsResp.getResizeRestrictions(), is(empty()));

    nodeSpec.getStorageSpec().volumeSize(500000);
    checkResizeOptionsResp = api.checkResizeOptions(customer.getUuid(), uUUID, spec);
    assertThat(
        new HashSet<>(checkResizeOptionsResp.getOptions()),
        is(Set.of(ResizeUpdateOption.SMART_RESIZE_NON_RESTART, ResizeUpdateOption.FULL_MOVE)));
    assertThat(checkResizeOptionsResp.getHasResizeChanges(), is(true));
    assertThat(checkResizeOptionsResp.getResizeRestrictions(), is(empty()));

    nodeSpec.instanceType(newInstanceType);
    checkResizeOptionsResp = api.checkResizeOptions(customer.getUuid(), uUUID, spec);
    assertThat(
        new HashSet<>(checkResizeOptionsResp.getOptions()),
        is(Set.of(ResizeUpdateOption.FULL_MOVE, ResizeUpdateOption.SMART_RESIZE)));
    assertThat(checkResizeOptionsResp.getHasResizeChanges(), is(true));
    assertThat(checkResizeOptionsResp.getResizeRestrictions(), is(empty()));

    nodeSpec.getStorageSpec().numVolumes(100);
    checkResizeOptionsResp = api.checkResizeOptions(customer.getUuid(), uUUID, spec);
    assertThat(
        new HashSet<>(checkResizeOptionsResp.getOptions()),
        is(Set.of(ResizeUpdateOption.FULL_MOVE)));
    assertThat(checkResizeOptionsResp.getHasResizeChanges(), is(true));
    assertThat(checkResizeOptionsResp.getResizeRestrictions(), is(not(empty())));
  }

  @Test
  public void testGetResizeOptionsK8s() throws ApiException, IOException {
    // Kubernetes universes never do a smart resize; hardware/volume edits are applied by
    // recreating the StatefulSet pods. getUpdateOptions reports this as UPDATE (which is not a
    // ResizeUpdateOption), so the v2 endpoint must surface it as FULL_MOVE.
    Provider k8sProvider = ModelFactory.newProvider(customer, Common.CloudType.kubernetes);
    k8sProvider.setConfigMap(Map.of("KUBECONFIG", "foo"));
    k8sProvider.save();
    Universe universe =
        createFromConfig(k8sProvider, "ExistingK8s", "r1-z1r1-3-2;r1-z2r1-3-2;r1-z3r1-3-1");
    UUID uUUID = universe.getUniverseUUID();
    UniverseApi api = new UniverseApi();
    com.yugabyte.yba.v2.client.models.Universe universeResp =
        api.getUniverse(customer.getUuid(), uUUID);
    ClusterSpec clusterSpec = universeResp.getSpec().getClusters().get(0);
    ClusterNodeSpec nodeSpec = clusterSpec.getNodeSpec();
    // Volume expansion is classified by getUpdateOptions as a (k8s) UPDATE.
    nodeSpec.getStorageSpec().volumeSize(nodeSpec.getStorageSpec().getVolumeSize() + 100);

    CheckResizeOptionsSpec spec =
        new CheckResizeOptionsSpec().nodeSpec(nodeSpec).clusterUuid(clusterSpec.getUuid());

    CheckResizeOptionsResp checkResizeOptionsResp =
        api.checkResizeOptions(customer.getUuid(), uUUID, spec);
    assertThat(
        new HashSet<>(checkResizeOptionsResp.getOptions()),
        is(Set.of(ResizeUpdateOption.FULL_MOVE)));
    assertThat(checkResizeOptionsResp.getHasResizeChanges(), is(true));
  }

  @Test
  public void testGetResizeOptionsMultiprovider() throws ApiException, IOException {
    setNewUIEnabled();
    UUID uUUID = setupUniverse(true);
    UniverseApi api = new UniverseApi();
    com.yugabyte.yba.v2.client.models.Universe universeResp =
        api.getUniverse(customer.getUuid(), uUUID);
    ClusterSpec clusterSpec = universeResp.getSpec().getClusters().get(0);
    String newInstanceType = "c4.xlarge";
    InstanceType.upsert(
        providerUuid, newInstanceType, 10, 5.5, new InstanceType.InstanceTypeDetails());

    PerProviderResizeNodesSpec providerNodesSpec =
        buildPerProviderResizeNodesSpec(providerUuid, ApiUtils.UTIL_INST_TYPE, 500000);

    CheckResizeOptionsSpec spec =
        new CheckResizeOptionsSpec()
            .clusterUuid(clusterSpec.getUuid())
            .providerNodesSpecs(List.of(providerNodesSpec));

    CheckResizeOptionsResp checkResizeOptionsResp =
        api.checkResizeOptions(customer.getUuid(), uUUID, spec);
    assertThat(
        new HashSet<>(checkResizeOptionsResp.getOptions()),
        is(Set.of(ResizeUpdateOption.SMART_RESIZE_NON_RESTART, ResizeUpdateOption.FULL_MOVE)));
    assertThat(checkResizeOptionsResp.getHasResizeChanges(), is(true));

    providerNodesSpec.getNodesSpec().getTserverSpecification().instanceType(newInstanceType);
    checkResizeOptionsResp = api.checkResizeOptions(customer.getUuid(), uUUID, spec);
    assertThat(
        new HashSet<>(checkResizeOptionsResp.getOptions()),
        is(Set.of(ResizeUpdateOption.FULL_MOVE, ResizeUpdateOption.SMART_RESIZE)));
    assertThat(checkResizeOptionsResp.getHasResizeChanges(), is(true));
  }

  @Test
  public void testGetResizeOptionsProviderNodesSpecsRequiresMulticloud()
      throws ApiException, IOException {
    UUID uUUID = setupUniverse(false);
    UniverseApi api = new UniverseApi();
    com.yugabyte.yba.v2.client.models.Universe universeResp =
        api.getUniverse(customer.getUuid(), uUUID);
    ClusterSpec clusterSpec = universeResp.getSpec().getClusters().get(0);

    CheckResizeOptionsSpec spec =
        new CheckResizeOptionsSpec()
            .clusterUuid(clusterSpec.getUuid())
            .providerNodesSpecs(
                List.of(
                    buildPerProviderResizeNodesSpec(
                        providerUuid, ApiUtils.UTIL_INST_TYPE, 500000)));

    ApiException ex =
        assertThrows(
            ApiException.class, () -> api.checkResizeOptions(customer.getUuid(), uUUID, spec));
    assertEquals(400, ex.getCode());
    assertThat(ex.getResponseBody(), containsString("provider_nodes_specs"));
  }

  @Test
  public void testGetPerProviderDetails() throws ApiException, IOException {
    setNewUIEnabled();
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2(true);
    ClusterSpec clusterSpec = universeCreateSpec.getSpec().getClusters().get(0);
    ClusterPerProviderSpec primaryProviderSpec = clusterSpec.getProviderSpecs().get(0);
    ClusterStorageSpec storageSpec =
        primaryProviderSpec.getNodesSpecs().getTserverSpecification().getStorageSpec();

    Provider secondProvider = ModelFactory.newProvider(customer, Common.CloudType.gcp, "gcp-2");
    Region secondRegion = Region.create(secondProvider, "us-central1", "us-central1", "yb-image");
    AvailabilityZone secondZone =
        AvailabilityZone.createOrThrow(secondRegion, "gcp-az-1", "GCP AZ 1", "subnet-1");
    ImageBundleDetails imageDetails = new ImageBundleDetails();
    imageDetails.setArch(Architecture.aarch64);
    imageDetails.setGlobalYbImage("yb-image-global");
    ImageBundle imageBundle =
        ImageBundle.create(secondProvider, "centos-image", imageDetails, true);
    double coresPerNode = 4.0;
    double memGbPerNode = 8.0;
    InstanceType.upsert(
        providerUuid,
        ApiUtils.UTIL_INST_TYPE,
        coresPerNode,
        memGbPerNode,
        new InstanceType.InstanceTypeDetails());
    InstanceType.upsert(
        secondProvider.getUuid(),
        ApiUtils.UTIL_INST_TYPE,
        coresPerNode,
        memGbPerNode,
        new InstanceType.InstanceTypeDetails());

    clusterSpec.addProviderSpecsItem(
        new ClusterPerProviderSpec()
            .provider(secondProvider.getUuid())
            .imageBundleUuid(imageBundle.getUuid())
            .accessKeyCode(ApiUtils.DEFAULT_ACCESS_KEY_CODE)
            .instanceTags(Map.of("itag1", "ival1"))
            .nodesSpecs(
                new ProviderRootNodesSpec()
                    .tserverSpecification(
                        new ProviderNodeSpec()
                            .instanceType(ApiUtils.UTIL_INST_TYPE)
                            .storageSpec(storageSpec))));

    PlacementCloud primaryCloud = clusterSpec.getPlacementSpec().getCloudList().get(0);
    PlacementRegion primaryRegion = primaryCloud.getRegionList().get(0);
    List<PlacementAZ> primaryAzs = new ArrayList<>(primaryRegion.getAzList());
    PlacementAZ replacedAz = primaryAzs.remove(0);
    primaryRegion.setAzList(primaryAzs);
    int replacedNodes = replacedAz.getNumNodesInAz();
    int primaryNodes = primaryAzs.stream().mapToInt(PlacementAZ::getNumNodesInAz).sum();
    PlacementCloud secondCloud =
        new PlacementCloud()
            .uuid(secondProvider.getUuid())
            .code(secondProvider.getCode())
            .regionList(
                List.of(
                    new PlacementRegion()
                        .uuid(secondRegion.getUuid())
                        .code(secondRegion.getCode())
                        .name(secondRegion.getName())
                        .azList(
                            List.of(
                                new PlacementAZ()
                                    .uuid(secondZone.getUuid())
                                    .name(secondZone.getName())
                                    .subnet(secondZone.getSubnet())
                                    .numNodesInAz(replacedNodes)
                                    .replicationFactor(replacedAz.getReplicationFactor())
                                    .leaderPreference(replacedAz.getLeaderPreference())
                                    .leaderAffinity(true)))));
    clusterSpec.getPlacementSpec().setCloudList(List.of(primaryCloud, secondCloud));
    // A multi-provider placement is only supported on the partitions path, so send it as the
    // default partition, as the new UI does.
    clusterSpec.setPartitionsSpec(
        List.of(
            new ClusterPartitionSpec()
                .name("Default")
                .defaultPartition(true)
                .replicationFactor(clusterSpec.getReplicationFactor())
                .placement(clusterSpec.getPlacementSpec())));

    UniverseResourcesPerProvider universeResourcesPerProvider =
        new UniverseApi().getUniverseResourcesPerProvider(customer.getUuid(), universeCreateSpec);
    Map<String, UniverseResourceDetails> resourcesPerProvider =
        universeResourcesPerProvider.getResourcesPerProvider();
    assertThat(resourcesPerProvider.keySet(), hasSize(2));

    UniverseResourceDetails primaryDetails = resourcesPerProvider.get(providerUuid.toString());
    UniverseResourceDetails secondDetails =
        resourcesPerProvider.get(secondProvider.getUuid().toString());
    assertProviderResources(
        primaryDetails,
        primaryNodes,
        primaryAzs.stream().map(PlacementAZ::getName).toArray(String[]::new),
        storageSpec,
        coresPerNode,
        memGbPerNode);
    assertProviderResources(
        secondDetails,
        replacedNodes,
        new String[] {secondZone.getName()},
        storageSpec,
        coresPerNode,
        memGbPerNode);
    assertThat(
        primaryDetails.getNumNodes() + secondDetails.getNumNodes(), is(clusterSpec.getNumNodes()));
  }

  private static void assertProviderResources(
      UniverseResourceDetails details,
      int numNodes,
      String[] azNames,
      ClusterStorageSpec storageSpec,
      double coresPerNode,
      double memGbPerNode) {
    assertThat(details, notNullValue());
    assertThat(details.getNumNodes(), is(numNodes));
    assertThat(details.getAzList(), containsInAnyOrder(azNames));
    int numVolumes = storageSpec.getNumVolumes();
    assertThat(details.getVolumeCount(), is(numNodes * numVolumes));
    assertThat(details.getVolumeSizeGb(), is(numNodes * numVolumes * storageSpec.getVolumeSize()));
    assertThat(details.getNumCores(), is(numNodes * coresPerNode));
    assertThat(details.getMemSizeGb(), is(numNodes * memGbPerNode));
  }
}
