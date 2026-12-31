// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.models;

import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.common.RedactingService.SECRET_REPLACEMENT;
import static org.hamcrest.CoreMatchers.allOf;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.CoreMatchers.equalTo;
import static org.hamcrest.CoreMatchers.is;
import static org.hamcrest.CoreMatchers.notNullValue;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.DeserializationFeature;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.Sets;
import com.google.common.net.HostAndPort;
import com.google.common.util.concurrent.ThreadFactoryBuilder;
import com.typesafe.config.Config;
import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.cloud.UniverseResourceDetails;
import com.yugabyte.yw.cloud.UniverseResourceDetails.Context;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.NodeExporterSidecarTestUtil;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeActionType;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.ProviderInitializer;
import com.yugabyte.yw.common.SpecificationProviderInitializer;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseResp;
import com.yugabyte.yw.models.helpers.AllowedActionsHelper;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import io.ebean.DB;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedList;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.ThreadFactory;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.function.Consumer;
import java.util.stream.Collectors;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.apache.commons.lang3.StringUtils;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import play.libs.Json;

@RunWith(JUnitParamsRunner.class)
public class UniverseTest extends FakeDBApplication {
  private Provider defaultProvider;
  private Customer defaultCustomer;
  private CertificateHelper certificateHelper;
  private RuntimeConfGetter mockConfGetter;

  @Before
  public void setUp() {
    defaultCustomer = ModelFactory.testCustomer();
    defaultProvider = ModelFactory.awsProvider(defaultCustomer);
    certificateHelper = new CertificateHelper(app.injector().instanceOf(RuntimeConfGetter.class));
    //    mockConfGetter = Mockito.mock(RuntimeConfGetter.class);
    //    when(mockConfGetter.getStaticConf()).thenReturn(Mockito.mock(Config.class));
    mockConfGetter = app.injector().instanceOf(RuntimeConfGetter.class);
  }

  @Test
  public void testGetSummaries() {
    Customer otherCustomer = ModelFactory.testCustomer("tc2", "Customer 2");
    Universe first = createUniverse("first", defaultCustomer.getId());
    Universe second = createUniverse("second", otherCustomer.getId());
    Universe unparsable = createUniverse("unparsable", defaultCustomer.getId());
    Universe withoutCustomer = createUniverse("without-customer", otherCustomer.getId());
    DB.sqlUpdate(
            "update universe set universe_details_json = 'not json' where universe_uuid = :uuid")
        .setParameter("uuid", unparsable.getUniverseUUID())
        .execute();
    DB.sqlUpdate("update universe set customer_id = null where universe_uuid = :uuid")
        .setParameter("uuid", withoutCustomer.getUniverseUUID())
        .execute();

    // The details are not read, so a universe with details that don't parse is listed. A universe
    // without a customer is not.
    assertEquals(
        Set.of(
            new Universe.Summary(first.getUniverseUUID(), "first", defaultCustomer.getId()),
            new Universe.Summary(second.getUniverseUUID(), "second", otherCustomer.getId()),
            new Universe.Summary(
                unparsable.getUniverseUUID(), "unparsable", defaultCustomer.getId())),
        new HashSet<>(Universe.getSummaries()));
    assertEquals(
        List.of(new Universe.Summary(second.getUniverseUUID(), "second", otherCustomer.getId())),
        Universe.getSummaries(otherCustomer));
  }

  @Test
  public void testShouldEnableNodeExporterHttps() {
    Universe u = createUniverse(defaultCustomer.getId());
    u = Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    u =
        Universe.saveDetails(
            u.getUniverseUUID(),
            univ -> {
              univ.getUniverseDetails().getPrimaryCluster().userIntent.enableNodeToNodeEncrypt =
                  true;
              univ.getUniverseDetails()
                  .nodeDetailsSet
                  .forEach(
                      n -> n.nodeExporterSystemdLevel = NodeDetails.NodeExporterSystemdLevel.USER);
            });
    assertTrue(Universe.shouldEnableNodeExporterHttps(u, true));
    assertFalse(Universe.shouldEnableNodeExporterHttps(u, false));

    // One node not known to be user-level keeps the universe on HTTP...
    NodeDetails node = u.getUniverseDetails().nodeDetailsSet.iterator().next();
    node.nodeExporterSystemdLevel = null;
    assertFalse(Universe.shouldEnableNodeExporterHttps(u, true));
    // ...even while it is being removed: it still runs its exporter...
    node.state = NodeDetails.NodeState.ToBeRemoved;
    assertFalse(Universe.shouldEnableNodeExporterHttps(u, true));
    // ...until it is gone.
    node.state = NodeDetails.NodeState.Removed;
    assertTrue(Universe.shouldEnableNodeExporterHttps(u, true));

    u.getUniverseDetails().getPrimaryCluster().userIntent.enableNodeToNodeEncrypt = false;
    assertFalse(Universe.shouldEnableNodeExporterHttps(u, true));
  }

  @Test
  public void testCreate() {
    Universe u = createUniverse(defaultCustomer.getId());
    assertNotNull(u);
    assertThat(u.getUniverseUUID(), is(allOf(notNullValue(), equalTo(u.getUniverseUUID()))));
    assertThat(u.getVersion(), is(allOf(notNullValue(), equalTo(1))));
    assertThat(u.getName(), is(allOf(notNullValue(), equalTo("Test Universe"))));
    assertThat(u.getUniverseDetails(), is(notNullValue()));
  }

  @Test
  public void testConfig() {
    Universe u = createUniverse(defaultCustomer.getId());
    assertNotNull(u);
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    u.updateConfig(config);
    u.save();
    assertEquals(config, u.getConfig());
  }

  @Test
  public void testGetSingleUniverse() {
    Universe newUniverse = createUniverse(defaultCustomer.getId());
    assertNotNull(newUniverse);
    Universe fetchedUniverse = Universe.getOrBadRequest(newUniverse.getUniverseUUID());
    assertNotNull(fetchedUniverse);
    assertEquals(fetchedUniverse, newUniverse);
  }

  @Test
  public void testCheckIfUniverseExists() {
    Universe newUniverse = createUniverse(defaultCustomer.getId());
    assertNotNull(newUniverse);
    assertThat(Universe.checkIfUniverseExists("Test Universe"), equalTo(true));
    assertThat(Universe.checkIfUniverseExists("Fake Universe"), equalTo(false));
  }

  @Test
  public void testGetMultipleUniverse() {
    Universe u1 = createUniverse("Universe1", defaultCustomer.getId());
    Universe u2 = createUniverse("Universe2", defaultCustomer.getId());
    Universe u3 = createUniverse("Universe3", defaultCustomer.getId());
    Set<UUID> uuids =
        Sets.newHashSet(u1.getUniverseUUID(), u2.getUniverseUUID(), u3.getUniverseUUID());

    Set<Universe> universes = Universe.getAllWithoutResources(uuids);
    assertNotNull(universes);
    assertEquals(universes.size(), 3);
  }

  @Test(expected = RuntimeException.class)
  public void testGetUnknownUniverse() {
    UUID unknownUUID = UUID.randomUUID();
    Universe.getOrBadRequest(unknownUUID);
  }

  @Test
  public void testParallelSaveDetails() {
    int numNodes = 100;
    ThreadFactory namedThreadFactory =
        new ThreadFactoryBuilder().setNameFormat("TaskPool-%d").build();
    ThreadPoolExecutor executor =
        new ThreadPoolExecutor(
            numNodes,
            numNodes,
            60L,
            TimeUnit.SECONDS,
            new LinkedBlockingQueue<>(),
            namedThreadFactory);
    Universe u = createUniverse(defaultCustomer.getId());
    assertEquals(0, u.getNodes().size());
    for (int i = 0; i < numNodes; i++) {
      SaveNode sn = new SaveNode(u.getUniverseUUID(), i);
      executor.execute(sn);
    }
    executor.shutdown();
    try {
      executor.awaitTermination(120, TimeUnit.SECONDS);
    } catch (InterruptedException e) {
      fail();
    }
    Universe updUniv = Universe.getOrBadRequest(u.getUniverseUUID());
    assertEquals(numNodes, updUniv.getNodes().size());
    assertEquals(numNodes + 1, updUniv.getVersion());
  }

  @Test
  public void testStoredDetailsRedactDbPasswordsAndKeepSensitiveGFlags() {
    mutableConfigFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey(), "true");
    String hba =
        "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com ldapbindpasswd=hba-secret";
    Map<String, String> tserverGFlags =
        Map.of("ycql_ldap_bind_passwd", "ycql-ldap-secret", GFlagsUtil.YSQL_HBA_CONF_CSV, hba);
    Consumer<UserIntent> setDbPasswords =
        userIntent -> {
          userIntent.ysqlPassword = "ysql-secret";
          userIntent.ycqlPassword = "ycql-secret";
        };

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.setUniverseUUID(UUID.randomUUID());
    UserIntent userIntent = new UserIntent();
    userIntent.universeName = "stored-secrets";
    userIntent.specificGFlags = SpecificGFlags.construct(Map.of(), tserverGFlags);
    setDbPasswords.accept(userIntent);
    taskParams.upsertPrimaryCluster(userIntent, null, null);
    UUID universeUUID = Universe.create(taskParams, defaultCustomer.getId()).getUniverseUUID();
    assertStoredDetails(universeUUID, tserverGFlags);

    Universe.saveDetails(
        universeUUID,
        u -> setDbPasswords.accept(u.getUniverseDetails().getPrimaryCluster().userIntent));
    assertStoredDetails(universeUUID, tserverGFlags);

    // Universe attach persists through setUniverseDetails and Ebean's save(), not save(boolean).
    Universe universe = Universe.getOrBadRequest(universeUUID);
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    setDbPasswords.accept(details.getPrimaryCluster().userIntent);
    universe.setUniverseDetails(details);
    universe.save();
    assertStoredDetails(universeUUID, tserverGFlags);
  }

  private static void assertStoredDetails(UUID universeUUID, Map<String, String> tserverGFlags) {
    String storedJson =
        DB.sqlQuery("SELECT universe_details_json FROM universe WHERE universe_uuid = :uuid")
            .setParameter("uuid", universeUUID)
            .findOne()
            .getString("universe_details_json");
    UniverseDefinitionTaskParams stored =
        Json.fromJson(Json.parse(storedJson), UniverseDefinitionTaskParams.class);
    Cluster primary = stored.getPrimaryCluster();
    assertEquals(SECRET_REPLACEMENT, primary.userIntent.ysqlPassword);
    assertEquals(SECRET_REPLACEMENT, primary.userIntent.ycqlPassword);
    // Nodes get their gflags from the stored details.
    Map<String, String> nodeGFlags =
        GFlagsUtil.getGFlagsForNode(
            null, UniverseTaskBase.ServerType.TSERVER, primary, stored.clusters);
    tserverGFlags.forEach((name, value) -> assertEquals(value, nodeGFlags.get(name)));
  }

  @Test
  public void testRemovedProviderSpecLoadBalancerFieldsIgnoredOnLoad() throws Exception {
    Universe universe = createUniverse(defaultCustomer.getId());
    UUID providerUUID = UUID.randomUUID();
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams.ProviderSpecification providerSpec =
              new UniverseDefinitionTaskParams.ProviderSpecification();
          providerSpec.setProviderUUID(providerUUID);
          providerSpec.setProviderType(CloudType.kubernetes);
          providerSpec.setHelmOverrides("foo: bar");
          u.getUniverseDetails().getPrimaryCluster().userIntent.providerSpecifications =
              new ArrayList<>(List.of(providerSpec));
        });
    // Details stored before enableLoadBalancer and exposingServiceState were removed.
    ObjectNode details = (ObjectNode) Json.parse(getStoredDetailsJson(universe.getUniverseUUID()));
    ObjectNode storedProviderSpec =
        (ObjectNode) details.at("/clusters/0/userIntent/providerSpecifications/0");
    storedProviderSpec.put("enableLoadBalancer", true);
    storedProviderSpec.put("exposingServiceState", "EXPOSED");
    // The shared mapper skips unknown fields anyway; a strict one relies on @JsonIgnoreProperties.
    ObjectMapper strictMapper =
        Json.mapper().copy().enable(DeserializationFeature.FAIL_ON_UNKNOWN_PROPERTIES);
    UniverseDefinitionTaskParams.ProviderSpecification strictlyRead =
        strictMapper.treeToValue(
            storedProviderSpec, UniverseDefinitionTaskParams.ProviderSpecification.class);
    assertEquals("foo: bar", strictlyRead.getHelmOverrides());
    DB.sqlUpdate("UPDATE universe SET universe_details_json = :json WHERE universe_uuid = :uuid")
        .setParameter("json", details.toString())
        .setParameter("uuid", universe.getUniverseUUID())
        .execute();

    Universe loaded = Universe.getOrBadRequest(universe.getUniverseUUID());
    List<UniverseDefinitionTaskParams.ProviderSpecification> providerSpecs =
        loaded.getUniverseDetails().getPrimaryCluster().userIntent.providerSpecifications;
    assertEquals(1, providerSpecs.size());
    assertEquals(providerUUID, providerSpecs.get(0).getProviderUUID());
    assertEquals("foo: bar", providerSpecs.get(0).getHelmOverrides());

    // The next save drops them from the stored details.
    Universe.saveDetails(universe.getUniverseUUID(), u -> {});
    JsonNode resaved =
        Json.parse(getStoredDetailsJson(universe.getUniverseUUID()))
            .at("/clusters/0/userIntent/providerSpecifications/0");
    assertFalse(resaved.has("enableLoadBalancer"));
    assertFalse(resaved.has("exposingServiceState"));
    assertEquals("foo: bar", resaved.get("helmOverrides").asText());
  }

  private static String getStoredDetailsJson(UUID universeUUID) {
    return DB.sqlQuery("SELECT universe_details_json FROM universe WHERE universe_uuid = :uuid")
        .setParameter("uuid", universeUUID)
        .findOne()
        .getString("universe_details_json");
  }

  @Test
  public void testSaveDetails() {
    Universe u = createUniverse(defaultCustomer.getId());
    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails;
          universeDetails = new UniverseDefinitionTaskParams();
          UserIntent userIntent = new UserIntent();

          // Create some subnets.
          List<String> subnets = new ArrayList<>();
          subnets.add("subnet-1");
          subnets.add("subnet-2");
          subnets.add("subnet-3");

          // Add a desired number of nodes.
          userIntent.numNodes = 5;
          universeDetails.nodeDetailsSet = new HashSet<>();
          for (int idx = 1; idx <= userIntent.numNodes; idx++) {
            NodeDetails node = new NodeDetails();
            node.nodeName = "host-n" + idx;
            node.cloudInfo = new CloudSpecificInfo();
            node.cloudInfo.cloud = "aws";
            node.cloudInfo.az = "az-" + idx;
            node.cloudInfo.region = "test-region";
            node.cloudInfo.subnet_id = subnets.get(idx % subnets.size());
            node.cloudInfo.private_ip = "host-n" + idx;
            node.state = NodeState.Live;
            node.isTserver = true;
            if (idx <= 3) {
              node.isMaster = true;
            }
            node.nodeIdx = idx;
            universeDetails.nodeDetailsSet.add(node);
          }
          universeDetails.upsertPrimaryCluster(userIntent, null, null);
          universe.setUniverseDetails(universeDetails);
        };
    u = Universe.saveDetails(u.getUniverseUUID(), updater);

    int nodeIdx;
    for (NodeDetails node : u.getMasters()) {
      assertTrue(node.isMaster);
      assertNotNull(node.nodeName);
      nodeIdx = Character.getNumericValue(node.nodeName.charAt(node.nodeName.length() - 1));
      assertTrue(nodeIdx <= 3);
    }

    for (NodeDetails node : u.getTServers()) {
      assertTrue(node.isTserver);
      assertNotNull(node.nodeName);
      nodeIdx = Character.getNumericValue(node.nodeName.charAt(node.nodeName.length() - 1));
      assertTrue(nodeIdx <= 5);
    }

    assertTrue(u.getTServers().size() > u.getMasters().size());
    assertEquals(u.getMasters().size(), 3);
    assertEquals(u.getTServers().size(), 5);
  }

  @Test
  public void testVerifyIsTrue() {
    Universe u = createUniverse(defaultCustomer.getId());
    List<NodeDetails> masters = new LinkedList<>();
    NodeDetails mockNode1 = mock(NodeDetails.class);
    masters.add(mockNode1);
    NodeDetails mockNode2 = mock(NodeDetails.class);
    masters.add(mockNode2);
    when(mockNode1.isQueryable()).thenReturn(true);
    when(mockNode2.isQueryable()).thenReturn(true);
    assertTrue(u.verifyMastersAreQueryable(masters));
  }

  @Test
  public void testMastersListEmptyVerifyIsFalse() {
    Universe u = createUniverse(defaultCustomer.getId());
    assertFalse(u.verifyMastersAreQueryable(null));
    List<NodeDetails> masters = new LinkedList<>();
    assertFalse(u.verifyMastersAreQueryable(masters));
  }

  @Test
  public void testMastersInBadStateVerifyIsFalse() {
    Universe u = createUniverse(defaultCustomer.getId());
    List<NodeDetails> masters = new LinkedList<>();
    NodeDetails mockNode1 = mock(NodeDetails.class);
    masters.add(mockNode1);
    NodeDetails mockNode2 = mock(NodeDetails.class);
    masters.add(mockNode2);
    when(mockNode1.isQueryable()).thenReturn(false);
    when(mockNode2.isQueryable()).thenReturn(true);
    assertFalse(u.verifyMastersAreQueryable(masters));
    when(mockNode1.isQueryable()).thenReturn(true);
    when(mockNode2.isQueryable()).thenReturn(false);
    assertFalse(u.verifyMastersAreQueryable(masters));
  }

  @Test
  public void testGetMasterAddresses() {
    Universe u = createUniverse(defaultCustomer.getId());

    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails;
          universeDetails = new UniverseDefinitionTaskParams();
          UserIntent userIntent = new UserIntent();

          // Add a desired number of nodes.
          userIntent.numNodes = 3;
          universeDetails.nodeDetailsSet = new HashSet<>();
          for (int idx = 1; idx <= userIntent.numNodes; idx++) {
            NodeDetails node = new NodeDetails();
            node.nodeName = "host-n" + idx;
            node.cloudInfo = new CloudSpecificInfo();
            node.cloudInfo.cloud = "aws";
            node.cloudInfo.az = "az-" + idx;
            node.cloudInfo.region = "test-region";
            node.cloudInfo.subnet_id = "subnet-" + idx;
            node.cloudInfo.private_ip = "host-n" + idx;
            node.state = NodeState.Live;
            node.isTserver = true;
            if (idx <= 3) {
              node.isMaster = true;
            }
            node.nodeIdx = idx;
            universeDetails.upsertPrimaryCluster(userIntent, null, null);
            universeDetails.nodeDetailsSet.add(node);
          }
          universe.setUniverseDetails(universeDetails);
        };
    u = Universe.saveDetails(u.getUniverseUUID(), updater);
    String masterAddrs = u.getMasterAddresses();
    assertNotNull(masterAddrs);
    for (int idx = 1; idx <= 3; idx++) {
      assertThat(masterAddrs, containsString("host-n" + idx));
    }
  }

  @Test
  public void testGetMasterAddressesFails() {
    Universe u = spy(createUniverse(defaultCustomer.getId()));
    when(u.verifyMastersAreQueryable(anyList())).thenReturn(false);
    assertEquals("", u.getMasterAddresses());
  }

  @Test
  public void testToJSONSuccess() {
    Universe u = createUniverse(defaultCustomer.getId());
    Map<String, String> universeParams = new HashMap<>();
    universeParams.put(Universe.TAKE_BACKUPS, "true");
    u.updateConfig(universeParams);
    u.save();

    // Create regions
    Region r1 = Region.create(defaultProvider, "region-1", "Region 1", "yb-image-1");
    Region r2 = Region.create(defaultProvider, "region-2", "Region 2", "yb-image-1");
    Region r3 = Region.create(defaultProvider, "region-3", "Region 3", "yb-image-1");
    AvailabilityZone z1 = AvailabilityZone.createOrThrow(r1, "az-1", "AZ 1", "subnet-1");
    AvailabilityZone z2 = AvailabilityZone.createOrThrow(r2, "az-2", "AZ 2", "subnet-2");
    AvailabilityZone z3 = AvailabilityZone.createOrThrow(r3, "az-3", "AZ 3", "subnet-3");
    List<UUID> regionList = new ArrayList<>();
    regionList.add(r1.getUuid());
    regionList.add(r2.getUuid());
    regionList.add(r3.getUuid());

    // Add non-EBS instance type with price to each region
    String instanceType = "c3.xlarge";
    double instancePrice = 0.1;
    InstanceType.upsert(defaultProvider.getUuid(), instanceType, 1, 20.0, null);
    PriceComponent.PriceDetails instanceDetails = new PriceComponent.PriceDetails();
    instanceDetails.pricePerHour = instancePrice;
    PriceComponent.upsert(defaultProvider.getUuid(), r1.getCode(), instanceType, instanceDetails);
    PriceComponent.upsert(defaultProvider.getUuid(), r2.getCode(), instanceType, instanceDetails);
    PriceComponent.upsert(defaultProvider.getUuid(), r3.getCode(), instanceType, instanceDetails);

    // Create userIntent
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = 3;
    userIntent.regionList = regionList;

    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.storageType = PublicCloudConstants.StorageType.IO1;
    deviceInfo.numVolumes = 2;
    deviceInfo.diskIops = 1000;
    deviceInfo.volumeSize = 100;

    PlacementInfo placementInfo = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(z1.getUuid(), placementInfo);
    PlacementInfoUtil.addPlacementZone(z2.getUuid(), placementInfo);
    PlacementInfoUtil.addPlacementZone(z3.getUuid(), placementInfo);
    TestUtils.initUserIntent(userIntent, defaultProvider, instanceType, deviceInfo, "demo-access");

    u = Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater(userIntent));
    u =
        Universe.saveDetails(
            u.getUniverseUUID(),
            universe -> {
              UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
              universeDetails.getPrimaryCluster().placementInfo = placementInfo;
              universe.setUniverseDetails(universeDetails);
            });

    Context context = new Context(getApp().config(), u);
    UniverseResourceDetails resourceDetails =
        UniverseResourceDetails.create(
            Optional.of(Util.getDefaultProviderUUID(u)),
            u.getNodes(),
            u.getUniverseDetails(),
            context,
            true);
    JsonNode universeJson = Json.toJson(UniverseResp.create(u, null, mockConfGetter));
    assertThat(
        universeJson.get("universeUUID").asText(),
        allOf(notNullValue(), equalTo(u.getUniverseUUID().toString())));
    assertThat(
        universeJson.get("resources").asText(),
        allOf(notNullValue(), equalTo(Json.toJson(resourceDetails).asText())));
    JsonNode universeConfig = universeJson.get("universeConfig");
    assertEquals(universeConfig.toString(), "{\"takeBackups\":\"true\"}");
    JsonNode clustersListJson = universeJson.get("universeDetails").get("clusters");
    assertThat(clustersListJson, notNullValue());
    assertTrue(clustersListJson.isArray());
    assertEquals(1, clustersListJson.size());
    JsonNode clusterJson = clustersListJson.get(0);
    JsonNode userIntentJson = clusterJson.get("userIntent");
    assertTrue(userIntentJson.get("regionList").isArray());
    assertEquals(3, userIntentJson.get("regionList").size());
    JsonNode masterGFlags = userIntentJson.get("masterGFlags");
    assertThat(masterGFlags, is(notNullValue()));
    assertTrue(masterGFlags.isObject());

    JsonNode providerNode = userIntentJson.get("provider");
    assertThat(providerNode, notNullValue());
    assertThat(
        providerNode.asText(),
        allOf(notNullValue(), equalTo(defaultProvider.getUuid().toString())));

    JsonNode regionsNode = clusterJson.get("regions");
    assertThat(regionsNode, is(notNullValue()));
    assertTrue(regionsNode.isArray());
    assertEquals(3, regionsNode.size());
    assertNull(universeJson.get("dnsName"));
  }

  @Test
  public void testNodeExporterSidecarScrapedInUniverseResp() {
    RuntimeConfGetter confGetter = app.injector().instanceOf(RuntimeConfGetter.class);
    Universe k8s =
        ModelFactory.createUniverse("k8s-resp", defaultCustomer.getId(), CloudType.kubernetes);
    k8s =
        Universe.saveDetails(
            k8s.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
                    NodeExporterSidecarTestUtil.SUPPORTED_VERSION);
    assertTrue(
        new UniverseResp(k8s, null, null, null, null, null, null, null, null, null, confGetter)
            .nodeExporterSidecarScraped);
    assertFalse(new UniverseResp(k8s).nodeExporterSidecarScraped);

    Universe vm = createUniverse("vm-resp", defaultCustomer.getId());
    assertFalse(
        new UniverseResp(vm, null, null, null, null, null, null, null, null, null, confGetter)
            .nodeExporterSidecarScraped);
  }

  private Universe k8sUniverseAtVersion(String name, String ybSoftwareVersion) {
    Universe universe =
        ModelFactory.createUniverse(name, defaultCustomer.getId(), CloudType.kubernetes);
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u ->
            u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
                ybSoftwareVersion);
  }

  @Test
  public void testNodeExporterSidecarScrapedFollowsUniverseKeyAndVersion() {
    RuntimeConfGetter confGetter = app.injector().instanceOf(RuntimeConfGetter.class);

    Universe keyOff =
        k8sUniverseAtVersion("k8s-key-off", NodeExporterSidecarTestUtil.SUPPORTED_VERSION);
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .forUniverse(keyOff)
        .setValue(UniverseConfKeys.k8sNodeExporterEnabled.getKey(), "false");
    assertFalse(
        new UniverseResp(keyOff, null, null, null, null, null, null, null, null, null, confGetter)
            .nodeExporterSidecarScraped);

    Universe belowGate = k8sUniverseAtVersion("k8s-below-gate", "2026.1.2.0-b100");
    assertFalse(
        new UniverseResp(
                belowGate, null, null, null, null, null, null, null, null, null, confGetter)
            .nodeExporterSidecarScraped);

    Universe noVersion = k8sUniverseAtVersion("k8s-no-version", null);
    assertFalse(
        new UniverseResp(
                noVersion, null, null, null, null, null, null, null, null, null, confGetter)
            .nodeExporterSidecarScraped);
  }

  @Test
  public void testToJSONWithRegionList() {
    Universe u = createUniverse(defaultCustomer.getId());
    u = Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    UserIntent ui = u.getUniverseDetails().getPrimaryCluster().userIntent;
    UUID providerUUID = Provider.get(defaultCustomer.getUuid(), CloudType.aws).get(0).getUuid();
    TestUtils.getProviderInitializerForTests(ui, providerUUID).setProviderType(CloudType.aws);

    u.getUniverseDetails().upsertPrimaryCluster(ui, null, null);

    JsonNode universeJson = Json.toJson(new UniverseResp(u));
    assertThat(
        universeJson.get("universeUUID").asText(),
        allOf(notNullValue(), equalTo(u.getUniverseUUID().toString())));
    JsonNode clusterJson = universeJson.get("universeDetails").get("clusters").get(0);
    assertTrue(clusterJson.get("userIntent").has("regionList"));
    assertNull(clusterJson.get("regions"));
    assertNull(clusterJson.get("provider"));
  }

  @Test
  public void testToJSONWithNullGFlags() {
    Universe u = createUniverse(defaultCustomer.getId());
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = 3;
    userIntent.regionList = new ArrayList<>();
    userIntent.masterGFlags = null;
    UUID providerUUID = Provider.get(defaultCustomer.getUuid(), CloudType.aws).get(0).getUuid();

    TestUtils.getProviderInitializerForTests(userIntent, providerUUID)
        .setProviderType(CloudType.aws);

    // SaveDetails in order to generate universeDetailsJson with null gflags
    u = Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater(userIntent));

    // Update in-memory user intent so userDetails no longer has null gflags, but json still does
    UniverseDefinitionTaskParams udtp = u.getUniverseDetails();
    udtp.getPrimaryCluster().userIntent.masterGFlags = new HashMap<>();
    u.setUniverseDetails(udtp);

    // Verify returned json is generated from the non-json userDetails object
    JsonNode universeJson = Json.toJson(new UniverseResp(u));
    assertThat(
        universeJson.get("universeUUID").asText(),
        allOf(notNullValue(), equalTo(u.getUniverseUUID().toString())));
    JsonNode clusterJson = universeJson.get("universeDetails").get("clusters").get(0);
    JsonNode masterGFlags = clusterJson.get("userIntent").get("masterGFlags");
    assertThat(masterGFlags, is(notNullValue()));
    assertTrue(masterGFlags.isObject());
    JsonNode providerNode = universeJson.get("provider");
    assertNull(providerNode);
  }

  @Test
  public void testToJSONWithEmptyRegionList() {
    Universe u = createUniverseWithNodes(3 /* rf */, 3 /* numNodes */, true /* setMasters */);
    JsonNode universeJson = Json.toJson(new UniverseResp(u));
    assertThat(
        universeJson.get("universeUUID").asText(),
        allOf(notNullValue(), equalTo(u.getUniverseUUID().toString())));
    JsonNode clusterJson = universeJson.get("universeDetails").get("clusters").get(0);
    assertTrue(clusterJson.get("userIntent").get("regionList").isArray());
    assertNull(clusterJson.get("regions"));
    assertNull(clusterJson.get("provider"));
  }

  @Test
  public void testToJSONOfGFlags() {
    Universe u = createUniverse(defaultCustomer.getId());
    u = Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    UserIntent ui = u.getUniverseDetails().getPrimaryCluster().userIntent;

    UUID providerUUID = Provider.get(defaultCustomer.getUuid(), CloudType.aws).get(0).getUuid();
    TestUtils.getProviderInitializerForTests(ui, providerUUID).setProviderType(CloudType.aws);

    u.getUniverseDetails().upsertPrimaryCluster(ui, null, null);

    JsonNode universeJson = Json.toJson(new UniverseResp(u));
    assertThat(
        universeJson.get("universeUUID").asText(),
        allOf(notNullValue(), equalTo(u.getUniverseUUID().toString())));
    JsonNode clusterJson = universeJson.get("universeDetails").get("clusters").get(0);
    JsonNode masterGFlags = clusterJson.get("userIntent").get("masterGFlags");
    assertThat(masterGFlags, is(notNullValue()));
    assertEquals(0, masterGFlags.size());
  }

  @Test
  public void testFromJSONWithFlags() {
    Universe u = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    UserIntent userIntent = getBaseIntent();
    userIntent.masterGFlags = new HashMap<>();
    userIntent.masterGFlags.put("emulate_redis_responses", "false");
    taskParams.upsertPrimaryCluster(userIntent, null, null);
    JsonNode clusterJson = Json.toJson(taskParams).get("clusters").get(0);

    assertThat(
        clusterJson.get("userIntent").get("masterGFlags").get("emulate_redis_responses"),
        notNullValue());
  }

  @Test
  public void testAreTagsSame() {
    Universe u = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    UserIntent userIntent = getBaseIntent();
    TestUtils.existingProviderInitializer(userIntent)
        .setProviderType(CloudType.aws)
        .setInstanceTags(ImmutableMap.of("Cust", "Test", "Dept", "Misc"));
    Cluster cluster = taskParams.upsertPrimaryCluster(userIntent, null, null);

    UserIntent newUserIntent = getBaseIntent();
    TestUtils.existingProviderInitializer(newUserIntent)
        .setProviderType(CloudType.aws)
        .setInstanceTags(ImmutableMap.of("Cust", "Test", "Dept", "Misc"));
    Cluster newCluster = new Cluster(ClusterType.PRIMARY, newUserIntent);
    assertTrue(cluster.areTagsSame(newCluster));

    newUserIntent = getBaseIntent();
    TestUtils.existingProviderInitializer(newUserIntent)
        .setProviderType(CloudType.aws)
        .setInstanceTags(ImmutableMap.of("Cust", "Test"));
    newCluster = new Cluster(ClusterType.PRIMARY, newUserIntent);
    assertFalse(cluster.areTagsSame(newCluster));

    newUserIntent = getBaseIntent();
    TestUtils.existingProviderInitializer(newUserIntent).setProviderType(CloudType.aws);
    newCluster = new Cluster(ClusterType.PRIMARY, newUserIntent);
    assertFalse(cluster.areTagsSame(newCluster));
  }

  // Tags do not apply to non-AWS and GCP provider. This checks that tags check are always
  // considered 'same' for those providers.
  @Test
  public void testAreTagsSameOnAzu() {
    Universe u = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    UserIntent userIntent = getBaseIntent();
    TestUtils.existingProviderInitializer(userIntent)
        .setProviderType(CloudType.azu)
        .setInstanceTags(ImmutableMap.of("Cust", "Test", "Dept", "Misc"));
    Cluster cluster = taskParams.upsertPrimaryCluster(userIntent, null, null);

    UserIntent newUserIntent = getBaseIntent();
    TestUtils.existingProviderInitializer(newUserIntent)
        .setProviderType(CloudType.azu)
        .setInstanceTags(ImmutableMap.of("Cust", "Test"));
    Cluster newCluster = new Cluster(ClusterType.PRIMARY, newUserIntent);
    assertTrue(cluster.areTagsSame(newCluster));

    newUserIntent = getBaseIntent();
    TestUtils.existingProviderInitializer(newUserIntent).setProviderType(CloudType.azu);
    newCluster = new Cluster(ClusterType.PRIMARY, newUserIntent);
    assertTrue(cluster.areTagsSame(newCluster));
  }

  @Test
  public void testAreTagsSameMulticloud() {
    UUID providerUUID = defaultProvider.getUuid();
    Map<String, String> tags = ImmutableMap.of("Cust", "Test", "Dept", "Misc");
    UserIntent userIntent1 = getBaseIntent();
    new SpecificationProviderInitializer(userIntent1, providerUUID)
        .setProviderType(CloudType.aws)
        .setInstanceTags(tags);
    Cluster cluster = new Cluster(ClusterType.PRIMARY, userIntent1);

    UserIntent userIntent2 = getBaseIntent();
    ProviderInitializer pi =
        new SpecificationProviderInitializer(userIntent2, providerUUID)
            .setProviderType(CloudType.aws)
            .setInstanceTags(tags);
    assertTrue(cluster.areTagsSame(new Cluster(ClusterType.PRIMARY, userIntent2)));

    // New provider.
    new SpecificationProviderInitializer(userIntent2, UUID.randomUUID())
        .setProviderType(CloudType.aws)
        .setInstanceTags(ImmutableMap.of("Cust", "Test"));

    // Still true as provider was added (existing was not modified)
    assertTrue(cluster.areTagsSame(new Cluster(ClusterType.PRIMARY, userIntent2)));

    pi.setInstanceTags(ImmutableMap.of("modified", "tags"));
    // Now false (since the first provider's tags were changed)
    assertFalse(cluster.areTagsSame(new Cluster(ClusterType.PRIMARY, userIntent2)));
  }

  @Test
  public void testAreTagsSameErrors() {
    UUID providerUUID = defaultProvider.getUuid();
    Universe u = createUniverse(defaultCustomer.getId());
    Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    UserIntent userIntent = getBaseIntent();
    new SpecificationProviderInitializer(userIntent, providerUUID)
        .setProviderType(CloudType.gcp)
        .setInstanceTags(ImmutableMap.of("Cust", "Test", "Dept", "Misc"));
    Cluster cluster = taskParams.upsertPrimaryCluster(userIntent, null, null);

    UserIntent newUserIntent = getBaseIntent();
    new SpecificationProviderInitializer(newUserIntent, providerUUID)
        .setProviderType(CloudType.aws)
        .setInstanceTags(ImmutableMap.of("Cust", "Test"));
    Cluster newCluster = new Cluster(ClusterType.PRIMARY, newUserIntent);
    try {
      cluster.areTagsSame(newCluster);
    } catch (IllegalArgumentException iae) {
      assertThat(
          iae.getMessage(),
          allOf(notNullValue(), containsString("Mismatched provider " + "types")));
    }
  }

  @Test
  public void testGetUniverses() {
    Config spyConf = spy(app.config());
    doReturn("/tmp/certs").when(spyConf).getString("yb.storage.path");
    UUID certUUID = certificateHelper.createRootCA(spyConf, "test", defaultCustomer.getUuid());
    ModelFactory.createUniverse(defaultCustomer.getId(), certUUID);
    Set<Universe> universes =
        Universe.universeDetailsIfCertsExists(certUUID, defaultCustomer.getUuid());
    assertEquals(universes.size(), 1);

    universes = Universe.universeDetailsIfReleaseExists("");
    assertEquals(universes.size(), 0);
  }

  private UserIntent getBaseIntent() {

    // Get or create regions
    List<Region> regions = defaultProvider.getAllRegions();
    Optional<Region> optional =
        regions.stream().filter(r -> r.getCode().equals("region-1")).findFirst();
    Region r1 =
        optional.isPresent()
            ? optional.get()
            : Region.create(defaultProvider, "region-1", "Region 1", "yb-image-1");
    optional = regions.stream().filter(r -> r.getCode().equals("region-2")).findFirst();
    Region r2 =
        optional.isPresent()
            ? optional.get()
            : Region.create(defaultProvider, "region-2", "Region 2", "yb-image-1");
    optional = regions.stream().filter(r -> r.getCode().equals("region-3")).findFirst();
    Region r3 =
        optional.isPresent()
            ? optional.get()
            : Region.create(defaultProvider, "region-3", "Region 3", "yb-image-1");
    List<UUID> regionList = new ArrayList<>();
    regionList.add(r1.getUuid());
    regionList.add(r2.getUuid());
    regionList.add(r3.getUuid());
    String instanceType = "c3.xlarge";
    // Create userIntent
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = 3;
    userIntent.regionList = regionList;

    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.storageType = PublicCloudConstants.StorageType.IO1;
    deviceInfo.numVolumes = 2;
    deviceInfo.diskIops = 1000;
    deviceInfo.volumeSize = 100;

    TestUtils.initUserIntent(userIntent, defaultProvider, instanceType, deviceInfo, "demo-access");

    return userIntent;
  }

  @Test
  public void testUpdateNodesDynamicActions_UnderReplicatedMaster_WithoutReadOnlyCluster() {
    // All nodes are created with t-server only. So they are all
    // areMastersUnderReplicated.
    Universe u = createUniverseWithNodes(3 /* rf */, 3 /* numNodes */, false /* setMasters */);

    UniverseResp universeResp = new UniverseResp(u);

    JsonNode json = Json.toJson(universeResp).get("universeDetails");

    JsonNode nodeDetailsSet = json.get("nodeDetailsSet");
    assertNotNull(nodeDetailsSet);
    assertTrue(nodeDetailsSet.isArray());
    for (int i = 0; i < nodeDetailsSet.size(); i++) {
      assertTrue(
          jsonArrayHasItem(
              nodeDetailsSet.get(i).get("allowedActions"), NodeActionType.START_MASTER.name()));
    }
  }

  @Test
  // @formatter:off
  @Parameters({
    "host-n4,      true,  true", // underReplicated, node from primary cluster
    "yb-tserver-0, true,  false", // underReplicated, node from read only cluster
    "host-n4,      false, false", // not underReplicated, node from primary cluster
    "yb-tserver-0, false, false" // not underReplicated, node from read only cluster
  })
  // @formatter:on
  public void testUpdateNodesDynamicActions_WithReadOnlyCluster(
      String nodeToTest, boolean isMasterUnderReplicated, boolean expectedResult) {
    Universe u = createUniverse(defaultCustomer.getId());
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = 3;
    userIntent.regionList = new ArrayList<>();
    userIntent.numNodes = 3;

    UUID providerUUID = Provider.get(defaultCustomer.getUuid(), CloudType.aws).get(0).getUuid();
    TestUtils.getProviderInitializerForTests(userIntent, providerUUID)
        .setProviderType(CloudType.aws);

    u =
        Universe.saveDetails(
            u.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithInactiveAndReadReplicaNodes(true, 3));

    if (isMasterUnderReplicated) {
      // Stopping master.
      updateNode(u, "host-n1", NodeState.Stopped, false);
      // One t-server is alive.
      updateNode(u, "host-n4", NodeState.Live, false);
      assertTrue(Util.areMastersUnderReplicated(u.getNode("host-n4"), u));
    }

    UniverseResp universeResp = new UniverseResp(u);
    JsonNode json = Json.toJson(universeResp).get("universeDetails");

    JsonNode nodeDetailsSet = json.get("nodeDetailsSet");
    assertNotNull(nodeDetailsSet);
    assertTrue(nodeDetailsSet.isArray());
    assertEquals(
        expectedResult,
        nodeHasAction(nodeDetailsSet, nodeToTest, NodeActionType.START_MASTER.name()));
  }

  // Updates the node state
  private void updateNode(Universe u, String nodeName, NodeState newState, boolean newIsMaster) {
    Universe.UniverseUpdater updater =
        universe -> {
          for (NodeDetails node : u.getUniverseDetails().nodeDetailsSet) {
            if (StringUtils.equals(node.nodeName, nodeName)) {
              node.state = newState;
              node.isMaster = newIsMaster;
              break;
            }
          }
        };
    Universe.saveDetails(u.getUniverseUUID(), updater);
  }

  private static boolean nodeHasAction(
      JsonNode nodeDetailsSet, String nodeName, String actionName) {
    boolean nodeFound = false;
    boolean actionFound = false;
    for (int i = 0; i < nodeDetailsSet.size(); i++) {
      JsonNode jsonNode = nodeDetailsSet.get(i);
      assertNotNull(jsonNode.get("nodeName"));
      if (StringUtils.equals(jsonNode.get("nodeName").asText(), nodeName)) {
        nodeFound = true;
        actionFound = jsonArrayHasItem(jsonNode.get("allowedActions"), actionName);
      }
    }
    assertTrue(nodeFound);
    return actionFound;
  }

  private static boolean jsonArrayHasItem(JsonNode arr, String value) {
    assertNotNull(arr);
    assertTrue(arr.isArray());
    for (JsonNode item : arr) {
      if (StringUtils.equals(item.asText(), value)) {
        return true;
      }
    }
    return false;
  }

  private Universe createUniverseWithNodes(int rf, int numNodes, boolean setMasters) {
    return createUniverseWithNodes(rf, numNodes, setMasters, false);
  }

  private Universe createUniverseWithNodes(
      int rf, int numNodes, boolean setMasters, boolean dedicatedNodes) {
    Universe u = createUniverse(defaultCustomer.getId());
    UserIntent userIntent = new UserIntent();
    userIntent.replicationFactor = rf;
    userIntent.regionList = new ArrayList<>();
    UUID providerUUID = Provider.get(defaultCustomer.getUuid(), CloudType.aws).get(0).getUuid();
    TestUtils.getProviderInitializerForTests(userIntent, providerUUID)
        .setProviderType(CloudType.aws);

    userIntent.numNodes = numNodes;
    userIntent.dedicatedNodes = dedicatedNodes;
    u =
        Universe.saveDetails(
            u.getUniverseUUID(), ApiUtils.mockUniverseUpdater(userIntent, setMasters));
    return u;
  }

  @Test
  public void testGetNodeActions_AllDeletesAllowed() {
    Universe u = createUniverseWithNodes(1 /* rf */, 3 /* numNodes */, true /* setMasters */);
    NodeDetails nd = u.getNodes().iterator().next();

    for (NodeDetails.NodeState nodeState : NodeDetails.NodeState.values()) {
      nd.state = nodeState;
      Set<NodeActionType> actions = new AllowedActionsHelper(u, nd).listAllowedActions();
      assertEquals(nd.isRemovable(), actions.contains(NodeActionType.DELETE));
    }
  }

  @Test
  public void testGetNodeActions_StoppedNode() {
    Universe u = createUniverseWithNodes(1 /* rf */, 3 /* numNodes */, true /* setMasters */);
    NodeDetails nd = u.getNodes().iterator().next();
    nd.state = NodeState.Stopped;
    assertEquals(true, nd.isActionAllowedOnState(NodeActionType.DECOMMISSION));
    assertEquals(true, nd.isActionAllowedOnState(NodeActionType.REPLACE));
  }

  @Test
  public void testGetNodeActions_NoStopAndRemoveForOneNodeUniverse() {
    Universe u = createUniverseWithNodes(1 /* rf */, 1 /* numNodes */, true /* setMasters */);
    NodeDetails nd = u.getNodes().iterator().next();
    Set<NodeActionType> actions = new AllowedActionsHelper(u, nd).listAllowedActions();
    assertFalse(actions.contains(NodeActionType.REMOVE));
    assertFalse(actions.contains(NodeActionType.STOP));
  }

  @Test
  public void testGetNodeActions_CheckDeletePresence() {
    Universe u = createUniverseWithNodes(3 /* rf */, 3 /* numNodes */, true /* setMasters */);
    NodeDetails nd = u.getNodes().iterator().next();

    for (NodeDetails.NodeState nodeState : NodeDetails.NodeState.values()) {
      nd.state = nodeState;
      if (!nd.isRemovable()) {
        continue;
      }
      // It is not allowed to remove normal (state == Decommissioned) node from the
      // universe if number of nodes become less than RF.
      Set<NodeActionType> actions = new AllowedActionsHelper(u, nd).listAllowedActions();
      assertEquals(nodeState != NodeState.Decommissioned, actions.contains(NodeActionType.DELETE));
    }
  }

  @Test
  public void testGetNodeActions_NoStartMasterForDedicated() {
    Universe u = createUniverseWithNodes(1 /* rf */, 1 /* numNodes */, true /* setMasters */, true);
    assertEquals(2, u.getNodes().size());
    Map<UniverseTaskBase.ServerType, NodeDetails> nodes =
        u.getNodes().stream().collect(Collectors.toMap(n -> n.dedicatedTo, n -> n));
    NodeDetails masterNode = nodes.get(UniverseTaskBase.ServerType.MASTER);
    NodeDetails tserverNode = nodes.get(UniverseTaskBase.ServerType.TSERVER);
    // temporary disable master and tserver nodes.
    masterNode.isMaster = false;
    tserverNode.isTserver = false;
    Set<NodeActionType> actions = new AllowedActionsHelper(u, tserverNode).listAllowedActions();
    assertFalse(actions.contains(NodeActionType.START_MASTER));
    actions = new AllowedActionsHelper(u, masterNode).listAllowedActions();
    assertFalse(actions.contains(NodeActionType.START_MASTER));
  }

  @Test
  public void testGetNodeActions_StopProcessesForDedicated() {
    Universe u = createUniverseWithNodes(3 /* rf */, 3 /* numNodes */, true /* setMasters */, true);
    assertEquals(6, u.getNodes().size());
    List<NodeDetails> tserverNodes =
        u.getNodes().stream().filter(n -> n.isTserver).collect(Collectors.toList());
    // Temporary disable tserver node.
    tserverNodes.get(0).isTserver = false;
    Set<NodeActionType> actions =
        new AllowedActionsHelper(u, tserverNodes.get(1)).listAllowedActions();
    // Not allowing stopping second tserver (as it will have only one tserver left)
    assertFalse(actions.contains(NodeActionType.STOP));
    assertFalse(actions.contains(NodeActionType.REMOVE));

    // Cannot decommission first tserver node
    actions = new AllowedActionsHelper(u, tserverNodes.get(0)).listAllowedActions();
    assertFalse(actions.contains(NodeActionType.DELETE));
  }

  @Test
  public void testUserIntentOverridesClone() {
    UserIntent intent = new UserIntent();
    intent.regionList = new ArrayList<>();
    intent.universeName = "univ";
    intent.instanceType = "instType";
    intent.provider = "aws";
    intent.ybSoftwareVersion = "1.2.3";
    UserIntent newIntent = intent.clone();
    intent.setUserIntentOverrides(new UniverseDefinitionTaskParams.UserIntentOverrides());
    intent
        .getUserIntentOverrides()
        .setAzOverrides(
            constructOverrides(UUID.randomUUID(), "az1type", UUID.randomUUID(), "az2type"));
    newIntent = intent.clone();
    assertTrue(intent.equals(newIntent));
    assertFalse(newIntent.getUserIntentOverrides() == intent.getUserIntentOverrides());
    assertTrue(Objects.equals(newIntent.getUserIntentOverrides(), intent.getUserIntentOverrides()));
  }

  private Map<UUID, UniverseDefinitionTaskParams.AZOverrides> constructOverrides(
      UUID az1, String type, UUID az2, String type1) {
    UniverseDefinitionTaskParams.AZOverrides azOverrides1 =
        new UniverseDefinitionTaskParams.AZOverrides();
    azOverrides1.setInstanceType(type);
    UniverseDefinitionTaskParams.AZOverrides azOverrides2 =
        new UniverseDefinitionTaskParams.AZOverrides();
    azOverrides2.setInstanceType(type1);
    return ImmutableMap.of(az1, azOverrides1, az2, azOverrides2);
  }

  @Test
  public void testUserIntentOverrides() {
    UniverseDefinitionTaskParams.UserIntentOverrides overrides =
        new UniverseDefinitionTaskParams.UserIntentOverrides();
    UUID az1 = UUID.randomUUID();
    UUID az2 = UUID.randomUUID();
    overrides.setAzOverrides(constructOverrides(az1, "instType1", az2, "instType2"));
    UserIntent userIntent = new UserIntent();
    UUID providerUUID = UUID.randomUUID();
    ProviderInitializer pi = TestUtils.intentProviderInitializer(userIntent, providerUUID);
    pi.setInstanceType("instType");
    pi.setMasterInstanceType("masterInstType");
    // No overrides
    assertEquals("instType", userIntent.getInstanceType(az1));
    assertEquals("instType", userIntent.getInstanceType(az2));
    assertEquals("instType", userIntent.getInstanceType(UUID.randomUUID()));
    assertEquals("instType", userIntent.getBaseInstanceType(providerUUID));
    assertEquals("instType", userIntent.getInstanceType(UniverseTaskBase.ServerType.TSERVER, null));
    assertEquals("instType", userIntent.getInstanceType(UniverseTaskBase.ServerType.MASTER, null));
    userIntent.dedicatedNodes = true;
    assertEquals("instType", userIntent.getInstanceType(UniverseTaskBase.ServerType.TSERVER, null));
    assertEquals(
        "masterInstType", userIntent.getInstanceType(UniverseTaskBase.ServerType.MASTER, null));
    // With overrides
    userIntent.setUserIntentOverrides(overrides);
    assertEquals("instType1", userIntent.getInstanceType(az1));
    assertEquals("instType2", userIntent.getInstanceType(az2));
    assertEquals("instType", userIntent.getInstanceType(UUID.randomUUID()));
    assertEquals("instType", userIntent.getBaseInstanceType(providerUUID));
    assertEquals("instType1", userIntent.getInstanceType(UniverseTaskBase.ServerType.TSERVER, az1));
    assertEquals(
        "masterInstType", userIntent.getInstanceType(UniverseTaskBase.ServerType.MASTER, az1));
  }

  @Test
  public void testGetNodePrefixesForCustomer() {
    Universe universeA = createUniverse("universe-a", defaultCustomer.getId());
    Universe universeB = createUniverse("universe-b", defaultCustomer.getId());
    Customer otherCustomer = ModelFactory.testCustomer("oc", "other@customer.com");
    ModelFactory.awsProvider(otherCustomer);
    Universe otherUniverse = createUniverse("other-universe", otherCustomer.getId());

    Set<String> prefixes = Universe.getNodePrefixesForCustomer(defaultCustomer.getId());

    assertEquals(2, prefixes.size());
    assertTrue(prefixes.contains(universeA.getUniverseDetails().nodePrefix));
    assertTrue(prefixes.contains(universeB.getUniverseDetails().nodePrefix));
    assertFalse(prefixes.contains(otherUniverse.getUniverseDetails().nodePrefix));
  }

  @Test
  public void testGetNodePrefixesForCustomerSkipsBlankPrefixes() {
    Universe universe = createUniverse(defaultCustomer.getId());
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    details.nodePrefix = "";
    universe.setUniverseDetails(details);
    universe.update();

    Set<String> prefixes = Universe.getNodePrefixesForCustomer(defaultCustomer.getId());

    assertFalse(prefixes.contains(""));
  }

  @Test
  public void testGetNodePrefixesForCustomerEmptyWhenNoUniverses() {
    Customer emptyCustomer = ModelFactory.testCustomer("nc", "no-universes@customer.com");

    Set<String> prefixes = Universe.getNodePrefixesForCustomer(emptyCustomer.getId());

    assertTrue(prefixes.isEmpty());
  }

  @Test
  public void testFindUniverseUuidsByNodePrefix() {
    Universe universe = createUniverse("find-me", defaultCustomer.getId());
    String nodePrefix = universe.getUniverseDetails().nodePrefix;

    List<UUID> universeUuids =
        Universe.findUniverseUuidsByNodePrefix(defaultCustomer.getId(), nodePrefix);

    assertEquals(1, universeUuids.size());
    assertEquals(universe.getUniverseUUID(), universeUuids.get(0));
  }

  @Test
  public void testFindUniverseUuidsByNodePrefixNotFound() {
    createUniverse(defaultCustomer.getId());

    List<UUID> universeUuids =
        Universe.findUniverseUuidsByNodePrefix(defaultCustomer.getId(), "nonexistent-prefix");

    assertTrue(universeUuids.isEmpty());
  }

  @Test
  public void testFindUniverseUuidsByNodePrefixCustomerIsolation() {
    Universe universe = createUniverse("shared-name", defaultCustomer.getId());
    Customer otherCustomer = ModelFactory.testCustomer("ic", "isolated@customer.com");
    ModelFactory.awsProvider(otherCustomer);
    createUniverse("shared-name", otherCustomer.getId());

    List<UUID> universeUuids =
        Universe.findUniverseUuidsByNodePrefix(
            defaultCustomer.getId(), universe.getUniverseDetails().nodePrefix);

    assertEquals(1, universeUuids.size());
    assertEquals(universe.getUniverseUUID(), universeUuids.get(0));
  }

  @Test
  public void testFindUniverseUuidsByNodePrefixReturnsMultipleMatches() {
    Universe universeOne = createUniverse("u1", defaultCustomer.getId());
    Universe universeTwo = createUniverse("u2", defaultCustomer.getId());
    String sharedPrefix = "shared-test-prefix";

    UniverseDefinitionTaskParams detailsOne = universeOne.getUniverseDetails();
    detailsOne.nodePrefix = sharedPrefix;
    universeOne.setUniverseDetails(detailsOne);
    universeOne.update();

    UniverseDefinitionTaskParams detailsTwo = universeTwo.getUniverseDetails();
    detailsTwo.nodePrefix = sharedPrefix;
    universeTwo.setUniverseDetails(detailsTwo);
    universeTwo.update();

    List<UUID> universeUuids =
        Universe.findUniverseUuidsByNodePrefix(defaultCustomer.getId(), sharedPrefix);

    assertEquals(2, universeUuids.size());
    assertTrue(universeUuids.contains(universeOne.getUniverseUUID()));
    assertTrue(universeUuids.contains(universeTwo.getUniverseUUID()));
  }

  @Test
  public void testGetMasterLeaderNodeOrThrowReturnsLeader() {
    Universe u = createUniverse(defaultCustomer.getId());
    final Universe universe =
        Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    NodeDetails expectedLeader = universe.getUniverseDetails().nodeDetailsSet.iterator().next();

    when(mockService.getUniverseClient(any())).thenReturn(mockYBClient);
    when(mockYBClient.getLeaderMasterHostAndPort())
        .thenReturn(
            HostAndPort.fromParts(
                expectedLeader.cloudInfo.private_ip, expectedLeader.masterRpcPort));

    assertEquals(expectedLeader.nodeName, universe.getMasterLeaderNodeOrThrow().nodeName);
  }

  @Test
  public void testGetMasterLeaderNodeOrThrowWithoutLeader() {
    Universe u = createUniverse(defaultCustomer.getId());
    final Universe universe =
        Universe.saveDetails(u.getUniverseUUID(), ApiUtils.mockUniverseUpdater());

    when(mockService.getUniverseClient(any())).thenReturn(mockYBClient);
    when(mockYBClient.getLeaderMasterHostAndPort()).thenReturn(null);

    // The nullable accessor keeps its contract, the strict one fails with an actionable message.
    assertNull(universe.getMasterLeaderNode());
    RuntimeException re =
        assertThrows(RuntimeException.class, () -> universe.getMasterLeaderNodeOrThrow());
    assertThat(
        re.getMessage(),
        allOf(
            containsString("Could not find the master leader node"),
            containsString(universe.getUniverseUUID().toString())));
  }
}
