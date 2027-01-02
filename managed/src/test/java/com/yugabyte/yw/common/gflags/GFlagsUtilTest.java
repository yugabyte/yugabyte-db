// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.gflags;

import static com.yugabyte.yw.common.RedactingService.SECRET_REPLACEMENT;
import static com.yugabyte.yw.common.gflags.GFlagsUtil.YSQL_HBA_CONF_CSV;
import static com.yugabyte.yw.common.gflags.GFlagsUtil.mergeCSVs;
import static org.hamcrest.Matchers.equalTo;
import static org.junit.Assert.*;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.doReturn;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableMap;
import com.typesafe.config.Config;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.common.gflags.SpecificGFlags.PerProcessFlags;
import com.yugabyte.yw.common.utils.FileUtils;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent.ManagedLoadBalancerConfig;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig;
import com.yugabyte.yw.models.helpers.exporters.query.YSQLQueryLogConfig;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.mockito.Mock;
import org.mockito.Mockito;
import play.libs.Json;

public class GFlagsUtilTest extends FakeDBApplication {

  /**
   * ysql_pg_conf_csv for user log_statement=DDL, new install yb_enable_cbo=on, and query logging
   * with log_statement=MOD and other defaults. The gflags file and the in-memory value must both
   * have this exact string (GFlagsUpgradeTest checks the in-memory one).
   */
  public static final String USER_DDL_CBO_AND_QUERY_LOG_MOD_PG_CONF_CSV =
      "log_statement=MOD,yb_enable_cbo=on,log_duration=OFF,debug_print_plan=OFF,"
          + "log_connections=OFF,log_disconnections=OFF,log_min_error_statement=ERROR,"
          + "log_error_verbosity=DEFAULT,log_min_duration_statement=-1";

  @Mock private GFlagsValidation gFlagsValidation;

  @Before
  public void setup() {
    gFlagsValidation = Mockito.mock(GFlagsValidation.class);
    mutableConfigFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey(), "true");
  }

  @Test
  public void testGetChangedGFlags() {
    UUID clusterUuid = UUID.randomUUID();
    Cluster currentCluster =
        createCluster(
            clusterUuid,
            ImmutableMap.of("removed", "1", "changed", "1", "unchanged", "1"),
            ImmutableMap.of());
    Cluster updatedCluster =
        createCluster(
            clusterUuid,
            ImmutableMap.of("added", "1", "changed", "2", "unchanged", "1"),
            ImmutableMap.of("non-candidate", "new"));

    assertEquals(
        Set.of("added", "changed", "removed"),
        GFlagsUtil.getChangedGFlags(
            List.of(currentCluster),
            List.of(updatedCluster),
            Set.of("added", "changed", "removed", "unchanged")));
  }

  private static Cluster createCluster(
      UUID clusterUuid, Map<String, String> masterGFlags, Map<String, String> tserverGFlags) {
    UserIntent userIntent = new UserIntent();
    userIntent.masterGFlags = new HashMap<>(masterGFlags);
    userIntent.tserverGFlags = new HashMap<>(tserverGFlags);
    Cluster cluster = new Cluster(ClusterType.PRIMARY, userIntent);
    cluster.uuid = clusterUuid;
    return cluster;
  }

  @Test
  public void testGflagsAndIntentConsistency() {
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.enableYSQLAuth = true;
    // Check consistent by default.
    GFlagsUtil.checkGflagsAndIntentConsistency(userIntent);
    userIntent.masterGFlags.put(GFlagsUtil.YSQL_ENABLE_AUTH, "true");
    userIntent.tserverGFlags.put(GFlagsUtil.START_CQL_PROXY, "true");
    userIntent.tserverGFlags.put(GFlagsUtil.USE_CASSANDRA_AUTHENTICATION, "false");
    GFlagsUtil.checkGflagsAndIntentConsistency(userIntent);

    userIntent.tserverGFlags.put(GFlagsUtil.USE_NODE_TO_NODE_ENCRYPTION, "true");
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.checkGflagsAndIntentConsistency(userIntent));
    assertEquals(
        "Tserver G-Flag value 'true' for 'use_node_to_node_encryption' is not"
            + " compatible with intent value 'false'",
        exception.getLocalizedMessage());
  }

  @Test
  public void testYsqlHbaGFlagsRequireYsqlAuth() {
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.tserverGFlags.put(GFlagsUtil.YSQL_HBA_CONF_CSV, "host all all all md5");
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.checkGflagsAndIntentConsistency(userIntent));
    assertEquals(GFlagsUtil.YSQL_HBA_REQUIRES_AUTH_ERROR, exception.getLocalizedMessage());

    userIntent.tserverGFlags.clear();
    userIntent.specificGFlags = SpecificGFlags.construct(new HashMap<>(), new HashMap<>());
    PerProcessFlags azFlags = new PerProcessFlags();
    azFlags.value =
        ImmutableMap.of(
            ServerType.MASTER, ImmutableMap.of(GFlagsUtil.YSQL_HBA_CONF, "host all all all md5"));
    userIntent.specificGFlags.setPerAZ(ImmutableMap.of(UUID.randomUUID(), azFlags));
    exception =
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.checkGflagsAndIntentConsistency(userIntent));
    assertEquals(GFlagsUtil.YSQL_HBA_REQUIRES_AUTH_ERROR, exception.getLocalizedMessage());

    userIntent.enableYSQLAuth = true;
    GFlagsUtil.checkGflagsAndIntentConsistency(userIntent);
  }

  @Test
  public void testYsqlHbaHelmOverridesRequireYsqlAuth() {
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.universeOverrides =
        "gflags:\n  tserver:\n    ysql_hba_conf_csv: host all all all md5\n";
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.checkGflagsAndIntentConsistency(userIntent));
    assertEquals(GFlagsUtil.YSQL_HBA_REQUIRES_AUTH_ERROR, exception.getLocalizedMessage());

    userIntent.universeOverrides = "tserver:\n  podLabels:\n    env: test\n";
    userIntent.azOverrides =
        Map.of("az-1", "gflags:\n  master:\n    ysql_hba_conf: host all all all md5\n");
    assertEquals(
        Map.of("az-1/gflags.master.ysql_hba_conf", "host all all all md5"),
        GFlagsUtil.getYsqlHbaHelmOverrides(userIntent.universeOverrides, userIntent.azOverrides));
    exception =
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.checkGflagsAndIntentConsistency(userIntent));
    assertEquals(GFlagsUtil.YSQL_HBA_REQUIRES_AUTH_ERROR, exception.getLocalizedMessage());

    userIntent.enableYSQLAuth = true;
    GFlagsUtil.checkGflagsAndIntentConsistency(userIntent);
  }

  @Test
  public void testCheckGFlagsChanged() {
    UniverseDefinitionTaskParams.UserIntent intent = new UniverseDefinitionTaskParams.UserIntent();
    UniverseDefinitionTaskParams.UserIntent intent2 = new UniverseDefinitionTaskParams.UserIntent();
    assertFalse(GFlagsUtil.checkGFlagsByIntentChange(intent, intent2));

    intent.assignPublicIP = !intent.assignPublicIP;
    assertFalse(GFlagsUtil.checkGFlagsByIntentChange(intent, intent2));

    intent2.enableClientToNodeEncrypt = !intent2.enableClientToNodeEncrypt;
    assertTrue(GFlagsUtil.checkGFlagsByIntentChange(intent, intent2));
  }

  @Test
  public void testSyncGflagsToIntent() {
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    assertFalse(userIntent.enableNodeToNodeEncrypt);
    assertFalse(userIntent.enableYSQLAuth);
    assertFalse(userIntent.enableYEDIS);
    GFlagsUtil.syncGflagsToIntent(
        ImmutableMap.of(GFlagsUtil.USE_NODE_TO_NODE_ENCRYPTION, "false"), userIntent);
    assertFalse(userIntent.enableNodeToNodeEncrypt);
    GFlagsUtil.syncGflagsToIntent(
        ImmutableMap.of(
            GFlagsUtil.USE_NODE_TO_NODE_ENCRYPTION,
            "true",
            GFlagsUtil.YSQL_ENABLE_AUTH,
            "true",
            GFlagsUtil.START_REDIS_PROXY,
            "false"),
        userIntent);
    assertTrue(userIntent.enableNodeToNodeEncrypt);
    assertTrue(userIntent.enableYSQLAuth);
    assertFalse(userIntent.enableYEDIS);
  }

  @Test
  public void testCheckConsistency() {
    Map<String, String> master = ImmutableMap.of("flag1", "1", "flag2", "2");
    Map<String, String> tserver = ImmutableMap.of("flag1", "2", "flag2", "2", "flag3", "abc");
    // Check other values.
    GFlagsUtil.checkConsistency(master, tserver);

    // Check same values.
    GFlagsUtil.checkConsistency(
        ImmutableMap.of(GFlagsUtil.ENABLE_YSQL, "true", "gflag1", "5"),
        ImmutableMap.of(GFlagsUtil.ENABLE_YSQL, "true"));

    // Check with no intersection in flags.
    GFlagsUtil.checkConsistency(
        ImmutableMap.of(GFlagsUtil.ENABLE_YSQL, "true"),
        ImmutableMap.of(GFlagsUtil.START_CQL_PROXY, "true"));

    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                GFlagsUtil.checkConsistency(
                    ImmutableMap.of("gflag1", "1", GFlagsUtil.USE_NODE_TO_NODE_ENCRYPTION, "true"),
                    ImmutableMap.of(GFlagsUtil.USE_NODE_TO_NODE_ENCRYPTION, "false")));
    assertEquals(
        "G-Flag value for 'use_node_to_node_encryption' is inconsistent between "
            + "master and tserver ('true' vs 'false')",
        exception.getLocalizedMessage());
  }

  @Test
  public void testMergeCsv() {
    String csv1 = "key1=val1,key2=val2,qwe";
    String csv2 = "key1=val11,key3=val3,qwe asd";

    String mergeNoKeyValues = mergeCSVs(csv1, csv2, false);
    assertThat(mergeNoKeyValues, equalTo("key1=val1,key2=val2,qwe,key1=val11,key3=val3,qwe asd"));

    String mergeKeyValues = mergeCSVs(csv1, csv2, true);
    assertThat(mergeKeyValues, equalTo("key1=val1,key2=val2,qwe,key3=val3,qwe asd"));
  }

  @Test
  public void testAreNewInstallGFlagsApplied() {
    long customerId = ModelFactory.testCustomer().getId();
    Universe vmUniverse =
        ModelFactory.createUniverse("vm-universe", customerId, Common.CloudType.aws);
    assertTrue(GFlagsUtil.areNewInstallGFlagsApplied(vmUniverse));

    Universe k8sUniverse =
        ModelFactory.createUniverse("k8s-universe", customerId, Common.CloudType.kubernetes);
    assertFalse(GFlagsUtil.areNewInstallGFlagsApplied(k8sUniverse));
    k8sUniverse.updateConfig(
        ImmutableMap.of(Universe.K8S_APPLY_NEW_INSTALL_GFLAGS, Boolean.toString(true)));
    assertTrue(GFlagsUtil.areNewInstallGFlagsApplied(k8sUniverse));
  }

  @Test
  public void testDefaultGFlagsMergeQueryLogPgConfWithNewInstallPgConf() {
    Customer customer = ModelFactory.testCustomer();
    Provider provider = ModelFactory.awsProvider(customer);
    Region region = Region.create(provider, "region-1", "Region 1", "yb-image-1");
    AvailabilityZone az = AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
    Universe universe = ModelFactory.createUniverse("pg-conf-universe", customer.getId());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              Cluster primary = details.getPrimaryCluster();
              primary.userIntent.provider = provider.getUuid().toString();
              primary.userIntent.enableYSQL = true;
              NodeDetails node = ApiUtils.getDummyNodeDetails(1);
              node.azUuid = az.getUuid();
              node.placementUuid = primary.uuid;
              node.isTserver = true;
              details.nodeDetailsSet = new HashSet<>(Set.of(node));
              u.setUniverseDetails(details);
            });
    PerProcessFlags newInstallGFlags = new PerProcessFlags();
    newInstallGFlags.value.put(
        ServerType.TSERVER, ImmutableMap.of(GFlagsUtil.YSQL_PG_CONF_CSV, "yb_enable_cbo=on"));
    universe.setNewInstallGFlags(newInstallGFlags);
    universe.save();
    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    assertEquals(
        "yb_enable_cbo=on",
        universe.getNewInstallGFlags(ServerType.TSERVER).get(GFlagsUtil.YSQL_PG_CONF_CSV));
    NodeDetails node = universe.getUniverseDetails().nodeDetailsSet.iterator().next();

    YSQLQueryLogConfig ysqlQueryLogConfig = new YSQLQueryLogConfig();
    ysqlQueryLogConfig.setEnabled(true);
    ysqlQueryLogConfig.setLogStatement(YSQLQueryLogConfig.YSQLLogStatement.MOD);
    QueryLogConfig queryLogConfig = new QueryLogConfig();
    queryLogConfig.setYsqlQueryLogConfig(ysqlQueryLogConfig);

    AnsibleConfigureServers.Params params = new AnsibleConfigureServers.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = node.nodeName;
    params.azUuid = az.getUuid();
    params.placementUuid = node.placementUuid;
    params.deviceInfo = new DeviceInfo();
    params.deviceInfo.mountPoints = "/mnt/d0";
    params.enableYSQL = true;
    params.setProperty("processType", ServerType.TSERVER.toString());
    params.telemetryConfig = TelemetryConfig.builder().queryLogConfig(queryLogConfig).build();

    Map<String, String> gflags =
        GFlagsUtil.getAllDefaultGFlags(
            params,
            universe,
            universe.getUniverseDetails().getPrimaryCluster().userIntent,
            false /* useHostname */,
            app.injector().instanceOf(RuntimeConfGetter.class));

    String pgConfCsv = gflags.get(GFlagsUtil.YSQL_PG_CONF_CSV);
    assertTrue(pgConfCsv, pgConfCsv.contains("log_statement=MOD"));
    assertTrue(pgConfCsv, pgConfCsv.contains("yb_enable_cbo=on"));
  }

  @Test
  public void testProcessGFlagGroups() throws IOException {

    List<GFlagGroup> gFlagGroups = new ArrayList<>();
    GFlagGroup gFlagGroup = new GFlagGroup();
    gFlagGroup.groupName = GFlagGroup.GroupName.ENHANCED_POSTGRES_COMPATIBILITY;
    GFlagGroup.ServerTypeFlags flags = new GFlagGroup.ServerTypeFlags();
    flags.masterGFlags = new HashMap<>();
    flags.tserverGFlags = new HashMap<>();
    flags.tserverGFlags.put("yb_enable_read_committed_isolation", "true");
    flags.tserverGFlags.put("ysql_enable_read_request_caching", "true");
    flags.tserverGFlags.put(
        "ysql_pg_conf_csv",
        "yb_enable_base_scans_cost_model=true,"
            + "yb_enable_optimizer_statistics=true,"
            + "yb_bnl_batch_size=1024,"
            + "yb_parallel_range_rows=10000,"
            + "yb_fetch_row_limit=0,"
            + "yb_fetch_size_limit='1MB',"
            + "yb_use_hash_splitting_by_default=false");

    gFlagGroup.flags = flags;
    gFlagGroups.add(gFlagGroup);
    doReturn(gFlagGroups).when(mockGFlagsValidation).extractGFlagGroups(any());

    SpecificGFlags specificGFlags1 = new SpecificGFlags();
    List<GFlagGroup.GroupName> gflagGroups = new ArrayList<>();
    gflagGroups.add(GFlagGroup.GroupName.ENHANCED_POSTGRES_COMPATIBILITY);
    specificGFlags1.setGflagGroups(gflagGroups);

    Map<String, String> master = new HashMap<>();
    master.put("flag1", "1");
    master.put("flag2", "2");
    Map<String, String> tserver = new HashMap<>();
    tserver.put("flag1", "2");
    tserver.put("flag2", "2");
    tserver.put("flag3", "abc");

    SpecificGFlags.PerProcessFlags perProcessFlags = new SpecificGFlags.PerProcessFlags();
    perProcessFlags.value = new HashMap<>();
    perProcessFlags.value.put(ServerType.TSERVER, new HashMap<>(tserver));
    perProcessFlags.value.put(ServerType.MASTER, new HashMap<>(master));
    specificGFlags1.setPerProcessFlags(perProcessFlags);

    UniverseDefinitionTaskParams.UserIntent userIntent1 =
        new UniverseDefinitionTaskParams.UserIntent();

    userIntent1.specificGFlags = specificGFlags1;

    // Test with lower DB version
    userIntent1.ybSoftwareVersion = "2024.0.0.0";
    PlatformServiceException exception1 =
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.processGFlagGroups(master, userIntent1, ServerType.MASTER));

    // Test with correct DB version
    userIntent1.ybSoftwareVersion = "2.23.0.0-b417";
    GFlagsUtil.processGFlagGroups(master, userIntent1, ServerType.MASTER);
    assertThat(master, equalTo(ImmutableMap.of("flag1", "1", "flag2", "2")));

    GFlagsUtil.processGFlagGroups(tserver, userIntent1, ServerType.TSERVER);
    assertThat(
        tserver,
        equalTo(
            ImmutableMap.of(
                "flag1",
                "2",
                "flag2",
                "2",
                "flag3",
                "abc",
                "yb_enable_read_committed_isolation",
                "true",
                "ysql_enable_read_request_caching",
                "true",
                "ysql_pg_conf_csv",
                "yb_enable_base_scans_cost_model=true,"
                    + "yb_enable_optimizer_statistics=true,"
                    + "yb_bnl_batch_size=1024,"
                    + "yb_parallel_range_rows=10000,"
                    + "yb_fetch_row_limit=0,"
                    + "yb_fetch_size_limit='1MB',"
                    + "yb_use_hash_splitting_by_default=false")));

    Map<String, String> tserver1 = new HashMap<>();
    tserver1.put("flag1", "2");
    tserver1.put("flag2", "2");
    tserver1.put("flag3", "abc");
    tserver1.put("ysql_pg_conf_csv", "abc=def");
    perProcessFlags.value.put(ServerType.TSERVER, new HashMap<>(tserver1));
    specificGFlags1.setPerProcessFlags(perProcessFlags);
    userIntent1.specificGFlags = specificGFlags1;

    GFlagsUtil.processGFlagGroups(tserver1, userIntent1, ServerType.TSERVER);
    assertThat(
        tserver1,
        equalTo(
            ImmutableMap.of(
                "flag1",
                "2",
                "flag2",
                "2",
                "flag3",
                "abc",
                "yb_enable_read_committed_isolation",
                "true",
                "ysql_enable_read_request_caching",
                "true",
                "ysql_pg_conf_csv",
                "yb_enable_base_scans_cost_model=true,"
                    + "yb_enable_optimizer_statistics=true,"
                    + "yb_bnl_batch_size=1024,"
                    + "yb_parallel_range_rows=10000,"
                    + "yb_fetch_row_limit=0,"
                    + "yb_fetch_size_limit='1MB',"
                    + "yb_use_hash_splitting_by_default=false,"
                    + "abc=def")));

    Map<String, String> tserver2 = new HashMap<>();
    tserver2.put("flag1", "2");
    tserver2.put("flag2", "2");
    tserver2.put("flag3", "abc");
    tserver2.put("ysql_pg_conf_csv", "abc=def,yb_enable_base_scans_cost_model=false");
    tserver2.put("ysql_enable_read_request_caching", "false");
    perProcessFlags.value.put(ServerType.TSERVER, new HashMap<>(tserver2));
    specificGFlags1.setPerProcessFlags(perProcessFlags);
    userIntent1.specificGFlags = specificGFlags1;

    GFlagsUtil.processGFlagGroups(tserver2, userIntent1, ServerType.TSERVER);
    assertThat(
        tserver2,
        equalTo(
            ImmutableMap.of(
                "flag1",
                "2",
                "flag2",
                "2",
                "flag3",
                "abc",
                "yb_enable_read_committed_isolation",
                "true",
                "ysql_enable_read_request_caching",
                "true",
                "ysql_pg_conf_csv",
                "yb_enable_base_scans_cost_model=true,"
                    + "yb_enable_optimizer_statistics=true,"
                    + "yb_bnl_batch_size=1024,"
                    + "yb_parallel_range_rows=10000,"
                    + "yb_fetch_row_limit=0,"
                    + "yb_fetch_size_limit='1MB',"
                    + "yb_use_hash_splitting_by_default=false,"
                    + "abc=def")));

    Map<String, String> tserver3 = new HashMap<>();
    tserver3.put("flag1", "2");
    tserver3.put("flag2", "2");
    tserver3.put("flag3", "abc");
    tserver3.put("ysql_pg_conf_csv", "abc=def");
    perProcessFlags.value.put(ServerType.TSERVER, new HashMap<>(tserver3));
    specificGFlags1.setPerProcessFlags(perProcessFlags);
    gflagGroups = new ArrayList<>();
    specificGFlags1.setGflagGroups(gflagGroups);
    userIntent1.specificGFlags = specificGFlags1;

    GFlagsUtil.processGFlagGroups(tserver, userIntent1, ServerType.TSERVER);
    assertThat(
        tserver3,
        equalTo(
            ImmutableMap.of(
                "flag1", "2", "flag2", "2", "flag3", "abc", "ysql_pg_conf_csv", "abc=def")));
  }

  @Test
  public void testSpecificGflagsMerge() {
    // Create the base specific gflags.
    SpecificGFlags baseSpecificGFlags = new SpecificGFlags();

    // Add gflag groups.
    List<GFlagGroup.GroupName> gflagGroups1 = new ArrayList<>();
    // gflagGroups1.add(GFlagGroup.GroupName.ENHANCED_POSTGRES_COMPATIBILITY);
    baseSpecificGFlags.setGflagGroups(gflagGroups1);

    // Add per process flags.
    Map<String, String> master1 = new HashMap<>();
    master1.put("flag1", "1");
    master1.put("flag2", "2");
    // Map<String, String> tserver1 = new HashMap<>();
    SpecificGFlags.PerProcessFlags perProcessFlags1 = new SpecificGFlags.PerProcessFlags();
    perProcessFlags1.value = new HashMap<>();
    perProcessFlags1.value.put(ServerType.MASTER, new HashMap<>(master1));
    baseSpecificGFlags.setPerProcessFlags(perProcessFlags1);

    // Add per az flags.
    UUID azUUID1 = UUID.randomUUID();

    Map<UUID, PerProcessFlags> perAzFlags1 = new HashMap<>();
    perAzFlags1.put(azUUID1, perProcessFlags1);
    baseSpecificGFlags.setPerAZ(perAzFlags1);

    // Create the extra specific gflags.
    SpecificGFlags extraSpecificGFlags = new SpecificGFlags();

    // Add gflag groups.
    List<GFlagGroup.GroupName> gflagGroups2 = new ArrayList<>();
    gflagGroups2.add(GFlagGroup.GroupName.ENHANCED_POSTGRES_COMPATIBILITY);
    extraSpecificGFlags.setGflagGroups(gflagGroups2);

    // Add per process flags.
    Map<String, String> master2 = new HashMap<>();
    master2.put("flag2", "a");
    master2.put("flag3", "b");
    master2.put("flag4", "c");
    Map<String, String> tserver2 = new HashMap<>();
    tserver2.put("flag3", "d");
    tserver2.put("flag4", "e");
    tserver2.put("flag5", "f");
    SpecificGFlags.PerProcessFlags perProcessFlags2 = new SpecificGFlags.PerProcessFlags();
    perProcessFlags2.value = new HashMap<>();
    perProcessFlags2.value.put(ServerType.MASTER, new HashMap<>(master2));
    perProcessFlags2.value.put(ServerType.TSERVER, new HashMap<>(tserver2));
    extraSpecificGFlags.setPerProcessFlags(perProcessFlags2);

    // Add per az flags.
    UUID azUUID2 = UUID.randomUUID();

    Map<UUID, PerProcessFlags> perAzFlags2 = new HashMap<>();
    perAzFlags2.put(azUUID1, perProcessFlags2);
    perAzFlags2.put(azUUID2, perProcessFlags1);
    extraSpecificGFlags.setPerAZ(perAzFlags2);

    // Combine and check.
    SpecificGFlags finalSpecificGFlags =
        SpecificGFlags.combine(baseSpecificGFlags, extraSpecificGFlags);

    // Validate the gflag groups.
    assertEquals(baseSpecificGFlags.getGflagGroups().size(), 0);
    assertEquals(extraSpecificGFlags.getGflagGroups().size(), 1);
    assertEquals(finalSpecificGFlags.getGflagGroups().size(), 1);
    assertEquals(
        finalSpecificGFlags.getGflagGroups().get(0),
        GFlagGroup.GroupName.ENHANCED_POSTGRES_COMPATIBILITY);

    // Validate the per process groups.
    // Check that the base flags don't change.
    assertEquals(baseSpecificGFlags.getPerProcessFlags().value.size(), 1);
    assertEquals(baseSpecificGFlags.getPerProcessFlags().value.get(ServerType.MASTER).size(), 2);
    // Check that the extra flags don't change.
    assertEquals(extraSpecificGFlags.getPerProcessFlags().value.size(), 2);
    assertEquals(extraSpecificGFlags.getPerProcessFlags().value.get(ServerType.MASTER).size(), 3);
    assertEquals(extraSpecificGFlags.getPerProcessFlags().value.get(ServerType.TSERVER).size(), 3);
    // Check the final per process master flags.
    assertEquals(finalSpecificGFlags.getPerProcessFlags().value.size(), 2);
    assertEquals(finalSpecificGFlags.getPerProcessFlags().value.get(ServerType.MASTER).size(), 4);
    assertEquals(
        finalSpecificGFlags.getPerProcessFlags().value.get(ServerType.MASTER).get("flag1"), "1");
    assertEquals(
        finalSpecificGFlags.getPerProcessFlags().value.get(ServerType.MASTER).get("flag2"), "a");
    assertEquals(
        finalSpecificGFlags.getPerProcessFlags().value.get(ServerType.MASTER).get("flag3"), "b");
    assertEquals(
        finalSpecificGFlags.getPerProcessFlags().value.get(ServerType.MASTER).get("flag4"), "c");
    // Check the final per process tserver flags.
    assertEquals(finalSpecificGFlags.getPerProcessFlags().value.get(ServerType.TSERVER).size(), 3);
    assertEquals(
        finalSpecificGFlags.getPerProcessFlags().value.get(ServerType.TSERVER).get("flag3"), "d");
    assertEquals(
        finalSpecificGFlags.getPerProcessFlags().value.get(ServerType.TSERVER).get("flag4"), "e");
    assertEquals(
        finalSpecificGFlags.getPerProcessFlags().value.get(ServerType.TSERVER).get("flag5"), "f");

    // Validate the per az flags.
    // Check that the base flags don't change.
    assertEquals(baseSpecificGFlags.getPerAZ().size(), 1);
    assertEquals(baseSpecificGFlags.getPerAZ().get(azUUID1).value.size(), 1);
    assertEquals(baseSpecificGFlags.getPerAZ().get(azUUID1).value.get(ServerType.MASTER).size(), 2);

    // Check that the extra flags don't change.
    assertEquals(extraSpecificGFlags.getPerAZ().size(), 2);
    // Check that the az1 flags are same.
    assertEquals(extraSpecificGFlags.getPerAZ().get(azUUID1).value.size(), 2);
    assertEquals(
        extraSpecificGFlags.getPerAZ().get(azUUID1).value.get(ServerType.MASTER).size(), 3);
    assertEquals(
        extraSpecificGFlags.getPerAZ().get(azUUID1).value.get(ServerType.TSERVER).size(), 3);
    // Check that the az2 flags are same.
    assertEquals(extraSpecificGFlags.getPerAZ().get(azUUID2).value.size(), 1);
    assertEquals(
        extraSpecificGFlags.getPerAZ().get(azUUID2).value.get(ServerType.MASTER).size(), 2);

    // Check the final gflags.
    assertEquals(finalSpecificGFlags.getPerAZ().size(), 2);
    // Check the az1 master gflags.
    assertEquals(finalSpecificGFlags.getPerAZ().get(azUUID1).value.size(), 2);
    assertEquals(
        finalSpecificGFlags.getPerAZ().get(azUUID1).value.get(ServerType.MASTER).size(), 4);
    assertEquals(
        finalSpecificGFlags.getPerAZ().get(azUUID1).value.get(ServerType.MASTER).get("flag1"), "1");
    assertEquals(
        finalSpecificGFlags.getPerAZ().get(azUUID1).value.get(ServerType.MASTER).get("flag2"), "a");
    assertEquals(
        finalSpecificGFlags.getPerAZ().get(azUUID1).value.get(ServerType.MASTER).get("flag3"), "b");
    assertEquals(
        finalSpecificGFlags.getPerAZ().get(azUUID1).value.get(ServerType.MASTER).get("flag4"), "c");
    // Check the az1 tserver gflags.
    assertEquals(
        finalSpecificGFlags.getPerAZ().get(azUUID1).value.get(ServerType.TSERVER).size(), 3);
    assertEquals(
        finalSpecificGFlags.getPerAZ().get(azUUID1).value.get(ServerType.TSERVER).get("flag3"),
        "d");
    assertEquals(
        finalSpecificGFlags.getPerAZ().get(azUUID1).value.get(ServerType.TSERVER).get("flag4"),
        "e");
    assertEquals(
        finalSpecificGFlags.getPerAZ().get(azUUID1).value.get(ServerType.TSERVER).get("flag5"),
        "f");
    // Check the az2 master gflags.
    assertEquals(finalSpecificGFlags.getPerAZ().get(azUUID2).value.size(), 1);
    assertEquals(
        finalSpecificGFlags.getPerAZ().get(azUUID2).value.get(ServerType.MASTER).size(), 2);
    assertEquals(
        finalSpecificGFlags.getPerAZ().get(azUUID2).value.get(ServerType.MASTER).get("flag1"), "1");
    assertEquals(
        finalSpecificGFlags.getPerAZ().get(azUUID2).value.get(ServerType.MASTER).get("flag2"), "2");
    // Check the az2 tserver gflags not present.
    assertFalse(finalSpecificGFlags.getPerAZ().get(azUUID2).value.containsKey(ServerType.TSERVER));

    // This checks the number of fields present in the SpecificGflags class. If this number
    // increases, then the developer needs to accomodate that in the `SpecificGFlags.combine()`
    // function, update this UT, and increase this count here. This is just so that we don't miss
    // combining the objects in the future when we add new child fields to this class.
    assertEquals(finalSpecificGFlags.getClass().getDeclaredFields().length, 4);
  }

  @Test
  public void testConfigParsing() {
    StringBuilder sb = new StringBuilder();
    sb.append("#some comment\n")
        .append("  # --commented=out\n")
        .append("--key=true\n")
        .append("--key2\n")
        .append("some=rrr\n") // will be ignored
        .append("--key3 = val3\n")
        .append("--ysql_pg_conf_csv=yb_enable_cbo=on,timezone=UTC\n")
        .append("--ysql_hba_conf_csv=host all all 192.0.2.0/24 ldap ldapbindpasswd=pa#ss");
    Map<String, String> gflags = GFlagsUtil.parseConfigContents(sb.toString());
    assertEquals(
        Map.of(
            "key",
            "true",
            "key2",
            "",
            "key3",
            "val3",
            "ysql_pg_conf_csv",
            "yb_enable_cbo=on,timezone=UTC",
            "ysql_hba_conf_csv",
            "host all all 192.0.2.0/24 ldap ldapbindpasswd=pa#ss"),
        gflags);
  }

  @Test
  public void testMergeSensitiveGFlags() {
    try (var mockedRedactingService = Mockito.mockStatic(RedactingService.class)) {
      Set<String> sensitiveGFlags =
          new HashSet<>(Arrays.asList("ycql_ldap_bind_passwd", "ysql_hba_conf_csv"));

      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(sensitiveGFlags);
      mockedRedactingService
          .when(() -> RedactingService.redactAllLdapBindPasswdHbaFormattedValues(any()))
          .thenCallRealMethod();
      mockedRedactingService
          .when(() -> RedactingService.isGFlagRedacted(any()))
          .thenCallRealMethod();

      // Test case 1: entire ycql_ldap_bind_passwd being REDACTED
      Map<String, String> existingGFlags1 = new HashMap<>();
      existingGFlags1.put("ycql_ldap_bind_passwd", "secret");
      existingGFlags1.put("some_other_flag", "value1");

      Map<String, String> newGFlags1 = new HashMap<>();
      newGFlags1.put("ycql_ldap_bind_passwd", "REDACTED");
      newGFlags1.put("some_other_flag", "value2");

      Map<String, String> mergedGFlags1 =
          GFlagsUtil.mergeSensitiveGFlags(existingGFlags1, newGFlags1, gFlagsValidation, "2.18");

      assertEquals("secret", mergedGFlags1.get("ycql_ldap_bind_passwd"));
      assertEquals("value2", mergedGFlags1.get("some_other_flag"));

      // Test case 2: ysql_hba_conf_csv containing a redacted field
      String originalYsqlHbaConf =
          "host all all 0.0.0.0/0 ldap ldapbindpasswd=\"super-secret-password\"";
      String newYsqlHbaConf = "host all all 0.0.0.0/0 ldap ldapbindpasswd=\"REDACTED\"";

      Map<String, String> existingGFlags2 = new HashMap<>();
      existingGFlags2.put("ysql_hba_conf_csv", originalYsqlHbaConf);

      Map<String, String> newGFlags2 = new HashMap<>();
      newGFlags2.put("ysql_hba_conf_csv", newYsqlHbaConf);

      Map<String, String> mergedGFlags2 =
          GFlagsUtil.mergeSensitiveGFlags(existingGFlags2, newGFlags2, gFlagsValidation, "2.18");

      assertEquals(originalYsqlHbaConf, mergedGFlags2.get("ysql_hba_conf_csv"));

      // Test case 3: ysql_hba_conf_csv with other HBA field changes + redacted password must throw.
      // Users who want to change HBA fields alongside a new password must provide the full value
      // with the actual ldapbindpasswd; the platform cannot splice per-field changes.
      String originalYsqlHbaConf3 =
          "host all all 0.0.0.0/0 ldap ldapserver=old.example.com ldapbindpasswd=\"secret123\"";
      String newYsqlHbaConf3 =
          "host all all 0.0.0.0/0 ldap ldapserver=new.example.com ldapbindpasswd=REDACTED";

      Map<String, String> existingGFlags3 = new HashMap<>();
      existingGFlags3.put("ysql_hba_conf_csv", originalYsqlHbaConf3);

      Map<String, String> newGFlags3 = new HashMap<>();
      newGFlags3.put("ysql_hba_conf_csv", newYsqlHbaConf3);

      PlatformServiceException ex3 =
          assertThrows(
              PlatformServiceException.class,
              () ->
                  GFlagsUtil.mergeSensitiveGFlags(
                      existingGFlags3, newGFlags3, gFlagsValidation, "2.18"));
      assertEquals(BAD_REQUEST, ex3.getHttpStatus());

      // Test case 4: Double-quote CSV format with special characters (real user case). The # is
      // outside quotes, so Postgres reads a comment, which is redacted too.
      String originalYsqlHbaConf4 =
          "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com "
              + "ldapbindpasswd=\"\"My$ecret!With@Special#Chars\"\"";
      String newYsqlHbaConf4 =
          "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com"
              + " ldapbindpasswd=\"REDACTED\"#REDACTED";

      Map<String, String> existingGFlags4 = new HashMap<>();
      existingGFlags4.put("ysql_hba_conf_csv", originalYsqlHbaConf4);

      Map<String, String> newGFlags4 = new HashMap<>();
      newGFlags4.put("ysql_hba_conf_csv", newYsqlHbaConf4);

      Map<String, String> mergedGFlags4 =
          GFlagsUtil.mergeSensitiveGFlags(existingGFlags4, newGFlags4, gFlagsValidation, "2.18");

      // Should restore the original password in double-quote format
      assertEquals(originalYsqlHbaConf4, mergedGFlags4.get("ysql_hba_conf_csv"));
    }
  }

  @Test
  public void testMergeSensitiveGFlagsSimpleFlagStoredAsRedactedThrowsBadRequest() {
    try (var mockedRedactingService = Mockito.mockStatic(RedactingService.class)) {
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ycql_ldap_bind_passwd"));
      mockedRedactingService
          .when(() -> RedactingService.isGFlagRedacted(any()))
          .thenCallRealMethod();

      Map<String, String> existing = new HashMap<>();
      existing.put("ycql_ldap_bind_passwd", "REDACTED");
      Map<String, String> newFlags = new HashMap<>();
      newFlags.put("ycql_ldap_bind_passwd", "REDACTED");

      PlatformServiceException ex =
          assertThrows(
              PlatformServiceException.class,
              () -> GFlagsUtil.mergeSensitiveGFlags(existing, newFlags, gFlagsValidation, "2.18"));
      assertEquals(BAD_REQUEST, ex.getHttpStatus());
      assertTrue(ex.getMessage().contains("ycql_ldap_bind_passwd"));
    }
  }

  @Test
  public void testMergeSensitiveGFlagsRedactedWithNoStoredValueThrowsBadRequest() {
    try (var mockedRedactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ycql_ldap_bind_passwd", "ysql_hba_conf_csv"));
      Map<String, String> newFlags = Map.of("ycql_ldap_bind_passwd", SECRET_REPLACEMENT);
      String hba = "host all all 0.0.0.0/0 ldap ldapbindpasswd=" + SECRET_REPLACEMENT;

      for (Map<String, String> existing : Arrays.asList(null, Map.of("webserver_port", "9000"))) {
        PlatformServiceException ex =
            assertThrows(
                PlatformServiceException.class,
                () ->
                    GFlagsUtil.mergeSensitiveGFlags(existing, newFlags, gFlagsValidation, "2.18"));
        assertEquals(BAD_REQUEST, ex.getHttpStatus());
        assertTrue(ex.getMessage(), ex.getMessage().contains("ycql_ldap_bind_passwd"));
      }
      PlatformServiceException ex =
          assertThrows(
              PlatformServiceException.class,
              () ->
                  GFlagsUtil.mergeSensitiveGFlags(
                      null, Map.of(YSQL_HBA_CONF_CSV, hba), gFlagsValidation, "2.18"));
      assertEquals(BAD_REQUEST, ex.getHttpStatus());
      assertTrue(ex.getMessage(), ex.getMessage().contains(YSQL_HBA_CONF_CSV));

      Map<String, String> plain = Map.of("webserver_port", "9100");
      assertEquals(plain, GFlagsUtil.mergeSensitiveGFlags(null, plain, gFlagsValidation, "2.18"));
    }
  }

  @Test
  public void testMergeSensitiveSpecificGFlagsRedactedWithNoStoredGFlagsThrowsBadRequest() {
    try (var mockedRedactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ycql_ldap_bind_passwd"));
      SpecificGFlags newSpecificGFlags =
          SpecificGFlags.construct(
              new HashMap<>(), new HashMap<>(Map.of("ycql_ldap_bind_passwd", SECRET_REPLACEMENT)));

      PlatformServiceException ex =
          assertThrows(
              PlatformServiceException.class,
              () ->
                  GFlagsUtil.mergeSensitiveSpecificGFlags(
                      null, newSpecificGFlags, gFlagsValidation, "2.18"));
      assertEquals(BAD_REQUEST, ex.getHttpStatus());
    }
  }

  @Test
  public void testCheckNoRedactedGFlagsOnCreate() {
    try (var mockedRedactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      mockedRedactingService
          .when(RedactingService::isGFlagsSensitiveDataApiRedactionEnabled)
          .thenReturn(true);
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ycql_ldap_bind_passwd"));
      UserIntent legacy = new UserIntent();
      legacy.tserverGFlags = new HashMap<>(Map.of("ycql_ldap_bind_passwd", SECRET_REPLACEMENT));
      UserIntent specific = new UserIntent();
      specific.specificGFlags =
          SpecificGFlags.construct(
              new HashMap<>(
                  Map.of(
                      YSQL_HBA_CONF_CSV,
                      "host all all 0.0.0.0/0 ldap ldapbindpasswd=" + SECRET_REPLACEMENT)),
              new HashMap<>());

      for (UserIntent userIntent : List.of(legacy, specific)) {
        PlatformServiceException ex =
            assertThrows(
                PlatformServiceException.class,
                () -> GFlagsUtil.checkNoRedactedGFlagsOnCreate(userIntent, "2.25.0.0", null));
        assertEquals(BAD_REQUEST, ex.getHttpStatus());
      }

      UserIntent real = new UserIntent();
      real.tserverGFlags =
          new HashMap<>(
              Map.of(
                  "ycql_ldap_bind_passwd",
                  "ycql-bind-secret-xyz",
                  "ysql_pg_conf_csv",
                  "application_name=" + SECRET_REPLACEMENT));
      GFlagsUtil.checkNoRedactedGFlagsOnCreate(real, "2.25.0.0", null);

      // Create rebuilds the deprecated maps from specificGFlags, so a REDACTED there is unused.
      UserIntent copiedFromGet = new UserIntent();
      copiedFromGet.specificGFlags =
          SpecificGFlags.construct(
              new HashMap<>(),
              new HashMap<>(Map.of("ycql_ldap_bind_passwd", "ycql-bind-secret-xyz")));
      copiedFromGet.tserverGFlags =
          new HashMap<>(Map.of("ycql_ldap_bind_passwd", SECRET_REPLACEMENT));
      GFlagsUtil.checkNoRedactedGFlagsOnCreate(copiedFromGet, "2.25.0.0", null);
    }
  }

  @Test
  public void testKeepStoredGFlags() {
    Universe universe =
        Universe.saveDetails(
            ModelFactory.createUniverse(ModelFactory.testCustomer().getId()).getUniverseUUID(),
            u -> {
              UserIntent intent = u.getUniverseDetails().getPrimaryCluster().userIntent;
              intent.specificGFlags =
                  SpecificGFlags.construct(Map.of("max_log_size", "100"), Map.of());
              intent.masterGFlags = new HashMap<>(Map.of("max_log_size", "100"));
              intent.tserverGFlags = null;
            });
    UserIntent stored = universe.getUniverseDetails().getPrimaryCluster().userIntent;

    Cluster existing =
        Json.fromJson(
            Json.toJson(universe.getUniverseDetails().getPrimaryCluster()), Cluster.class);
    existing.userIntent.specificGFlags =
        SpecificGFlags.construct(Map.of("max_log_size", "200"), Map.of());
    existing.userIntent.masterGFlags = new HashMap<>(Map.of("max_log_size", "200"));
    existing.userIntent.tserverGFlags = new HashMap<>(Map.of("log_min_seconds_to_retain", "60"));
    UserIntent newIntent = new UserIntent();
    SpecificGFlags newGFlags = SpecificGFlags.construct(Map.of(), Map.of("max_log_size", "300"));
    newIntent.specificGFlags = newGFlags;
    Cluster added = new Cluster(ClusterType.ASYNC, newIntent);

    GFlagsUtil.keepStoredGFlags(List.of(existing, added), universe);

    assertEquals(stored.specificGFlags, existing.userIntent.specificGFlags);
    assertNotSame(stored.specificGFlags, existing.userIntent.specificGFlags);
    assertEquals(stored.masterGFlags, existing.userIntent.masterGFlags);
    assertNotSame(stored.masterGFlags, existing.userIntent.masterGFlags);
    assertNull(existing.userIntent.tserverGFlags);
    assertSame(newGFlags, added.userIntent.specificGFlags);
  }

  @Test
  public void testCheckNoRedactedGFlagsOnCreateChecksKubernetesOverrides() {
    String redacted =
        "gflags:\n  tserver:\n    ycql_ldap_bind_passwd: " + SECRET_REPLACEMENT + "\n";
    UserIntent universeLevel = new UserIntent();
    universeLevel.universeOverrides = redacted;
    UserIntent azLevel = new UserIntent();
    azLevel.azOverrides = new HashMap<>(Map.of("az-1", "tserver:\n  cpu: 2\n", "az-2", redacted));
    UserIntent hiddenWhole = new UserIntent();
    hiddenWhole.universeOverrides = SECRET_REPLACEMENT;
    try (var mockedRedactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      mockedRedactingService
          .when(RedactingService::isGFlagsSensitiveDataApiRedactionEnabled)
          .thenReturn(true);
      for (UserIntent userIntent : List.of(universeLevel, azLevel, hiddenWhole)) {
        PlatformServiceException ex =
            assertThrows(
                PlatformServiceException.class,
                () -> GFlagsUtil.checkNoRedactedGFlagsOnCreate(userIntent, "2.25.0.0", null));
        assertEquals(BAD_REQUEST, ex.getHttpStatus());
      }
      PlatformServiceException azEx =
          assertThrows(
              PlatformServiceException.class,
              () -> GFlagsUtil.checkNoRedactedGFlagsOnCreate(azLevel, "2.25.0.0", null));
      assertTrue(azEx.getMessage(), azEx.getMessage().contains("Kubernetes overrides of AZ az-2"));

      UserIntent real = new UserIntent();
      real.universeOverrides = redacted.replace(SECRET_REPLACEMENT, "dummy-bind-pass");
      // Only a secret can't be REDACTED.
      real.azOverrides =
          new HashMap<>(
              Map.of(
                  "az-1", "# " + SECRET_REPLACEMENT + "\ntserver:\n  note: " + SECRET_REPLACEMENT));
      GFlagsUtil.checkNoRedactedGFlagsOnCreate(real, "2.25.0.0", null);
    }
    // With the redaction off, a client gets the overrides unredacted and nothing is checked.
    try (var mockedRedactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      mockedRedactingService
          .when(RedactingService::isGFlagsSensitiveDataApiRedactionEnabled)
          .thenReturn(false);
      GFlagsUtil.checkNoRedactedGFlagsOnCreate(universeLevel, "2.25.0.0", null);
    }
  }

  @Test
  public void testMergeSensitiveGFlagsYsqlHbaFirstTimeWithRedactedThrowsBadRequest() {
    try (var mockedRedactingService = Mockito.mockStatic(RedactingService.class)) {
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ycql_ldap_bind_passwd", "ysql_hba_conf_csv"));
      mockedRedactingService
          .when(() -> RedactingService.isGFlagRedacted(any()))
          .thenCallRealMethod();

      Map<String, String> existing = new HashMap<>();
      Map<String, String> newFlags = new HashMap<>();
      newFlags.put(
          "ysql_hba_conf_csv",
          "host all all 0.0.0.0/0 ldap ldapbindpasswd=REDACTED ldapsearchattribute=uid");

      PlatformServiceException ex =
          assertThrows(
              PlatformServiceException.class,
              () -> GFlagsUtil.mergeSensitiveGFlags(existing, newFlags, gFlagsValidation, "2.18"));
      assertEquals(BAD_REQUEST, ex.getHttpStatus());
    }
  }

  @Test
  public void testMergeSensitiveGFlagsYsqlHbaExistingDiffersFromNewThrowsBadRequest() {
    try (var mockedRedactingService = Mockito.mockStatic(RedactingService.class)) {
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ysql_hba_conf_csv"));
      mockedRedactingService
          .when(() -> RedactingService.redactAllLdapBindPasswdHbaFormattedValues(any()))
          .thenCallRealMethod();
      mockedRedactingService
          .when(() -> RedactingService.isGFlagRedacted(any()))
          .thenCallRealMethod();

      Map<String, String> existing = new HashMap<>();
      existing.put("ysql_hba_conf_csv", "local all yugabyte trust");
      Map<String, String> newFlags = new HashMap<>();
      newFlags.put(
          "ysql_hba_conf_csv",
          "host all all 0.0.0.0/0 ldap ldapbindpasswd=REDACTED ldapsearchattribute=uid");

      PlatformServiceException ex =
          assertThrows(
              PlatformServiceException.class,
              () -> GFlagsUtil.mergeSensitiveGFlags(existing, newFlags, gFlagsValidation, "2.18"));
      assertEquals(BAD_REQUEST, ex.getHttpStatus());
    }
  }

  @Test
  public void testMergeSensitiveGFlagsYsqlHbaExistingLdapAlreadyRedactedThrowsBadRequest() {
    try (var mockedRedactingService = Mockito.mockStatic(RedactingService.class)) {
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ysql_hba_conf_csv"));
      mockedRedactingService
          .when(() -> RedactingService.isGFlagRedacted(any()))
          .thenCallRealMethod();

      Map<String, String> existing = new HashMap<>();
      existing.put(
          "ysql_hba_conf_csv",
          "host all all 0.0.0.0/0 ldap ldapbindpasswd=REDACTED ldapsearchattribute=uid");
      Map<String, String> newFlags = new HashMap<>();
      newFlags.put(
          "ysql_hba_conf_csv",
          "host all all 0.0.0.0/0 ldap ldapbindpasswd=REDACTED ldapsearchattribute=uid");

      PlatformServiceException ex =
          assertThrows(
              PlatformServiceException.class,
              () -> GFlagsUtil.mergeSensitiveGFlags(existing, newFlags, gFlagsValidation, "2.18"));
      assertEquals(BAD_REQUEST, ex.getHttpStatus());
    }
  }

  @Test
  public void testMergeSensitiveSpecificGFlags() {
    try (var mockedRedactingService = Mockito.mockStatic(RedactingService.class)) {
      Set<String> sensitiveGFlags =
          new HashSet<>(Arrays.asList("ycql_ldap_bind_passwd", "ysql_hba_conf_csv"));
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(sensitiveGFlags);
      mockedRedactingService
          .when(() -> RedactingService.redactAllLdapBindPasswdHbaFormattedValues(any()))
          .thenCallRealMethod();
      mockedRedactingService
          .when(() -> RedactingService.isGFlagRedacted(any()))
          .thenCallRealMethod();

      // --- Setup Existing SpecificGFlags ---
      SpecificGFlags existingSpecificGFlags = new SpecificGFlags();
      PerProcessFlags existingPerProcessFlags = new PerProcessFlags();
      Map<String, String> existingMasterGflags = new HashMap<>();

      existingMasterGflags.put("ycql_ldap_bind_passwd", "secret-password");
      String originalYsqlHbaConf =
          "host all all 0.0.0.0/0 ldap ldapbindpasswd=\"super-secret-password\"";
      existingMasterGflags.put("ysql_hba_conf_csv", originalYsqlHbaConf);

      existingPerProcessFlags.value.put(ServerType.MASTER, existingMasterGflags);
      existingSpecificGFlags.setPerProcessFlags(existingPerProcessFlags);

      // --- Setup New SpecificGFlags with REDACTED values ---
      SpecificGFlags newSpecificGFlags = new SpecificGFlags();
      PerProcessFlags newPerProcessFlags = new PerProcessFlags();
      Map<String, String> newMasterGflags = new HashMap<>();

      newMasterGflags.put("ycql_ldap_bind_passwd", "REDACTED");
      String newYsqlHbaConf = "host all all 0.0.0.0/0 ldap ldapbindpasswd=\"REDACTED\"";
      newMasterGflags.put("ysql_hba_conf_csv", newYsqlHbaConf);

      newPerProcessFlags.value.put(ServerType.MASTER, newMasterGflags);
      newSpecificGFlags.setPerProcessFlags(newPerProcessFlags);

      // --- Perform merge and assert ---
      SpecificGFlags mergedSpecificGFlags =
          GFlagsUtil.mergeSensitiveSpecificGFlags(
              existingSpecificGFlags, newSpecificGFlags, gFlagsValidation, "2.18");

      Map<String, String> mergedMasterGflags =
          mergedSpecificGFlags.getPerProcessFlags().value.get(ServerType.MASTER);

      assertEquals("secret-password", mergedMasterGflags.get("ycql_ldap_bind_passwd"));
      assertEquals(originalYsqlHbaConf, mergedMasterGflags.get("ysql_hba_conf_csv"));
    }
  }

  /**
   * filterSecretFields(APIS) shaped client payload merged with universe restores secrets. With the
   * simplified merge strategy the full stored ysql_hba_conf_csv is copied when the REDACTED form
   * matches the stored form exactly; changing any other HBA field while keeping REDACTED throws.
   */
  @Test
  public void testApiRedactionThenMergeSensitiveGFlagsRestoresSecrets() {
    try (var mockedRedactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ycql_ldap_bind_passwd", "ysql_hba_conf_csv"));
      mockedRedactingService
          .when(() -> RedactingService.isGFlagRedacted(any()))
          .thenCallRealMethod();

      final String ldapHost = "ldap.prod.example.com";

      String[] passwords = {
        "h*Y(^979hAB%$|~\"abc\"`P-=/.,;'",
        "Xv|k)=4#|Z{n1Q@rp",
        "cost$1\\2",
        "weird\"pwd\"",
        "\u5bc6\u7801\ud83d\udd10",
        "a,b,cd",
        "line1\nline2",
      };

      for (String password : passwords) {
        String encoded = "\"\"" + password.replace("\"", "\"\"") + "\"\"";
        String hbaOriginal =
            "host all all 0.0.0.0/0 ldap ldapserver="
                + ldapHost
                + " ldapbindpasswd="
                + encoded
                + " ldapport=389 ldaptls=0";

        Map<String, String> existing = new HashMap<>();
        existing.put(YSQL_HBA_CONF_CSV, hbaOriginal);
        existing.put("ycql_ldap_bind_passwd", password);
        existing.put("webserver_port", "9000");

        JsonNode apiRedacted =
            RedactingService.filterSecretFields(
                universeJsonWithTserverGFlags(hbaOriginal, password, "9000"),
                RedactionTarget.APIS,
                null,
                null,
                true);

        Map<String, String> clientPayload =
            new HashMap<>(tserverGFlagsFromUniverseJson(apiRedacted));

        assertTrue(
            "API response hba should still contain redaction token: " + passwordPreview(password),
            clientPayload.get(YSQL_HBA_CONF_CSV).contains(SECRET_REPLACEMENT));
        assertEquals(SECRET_REPLACEMENT, clientPayload.get("ycql_ldap_bind_passwd"));

        // Submit the redacted payload unchanged (no other HBA field changes).
        clientPayload.put("webserver_port", "9100");

        Map<String, String> merged =
            GFlagsUtil.mergeSensitiveGFlags(existing, clientPayload, gFlagsValidation, "2.18");

        assertEquals(
            "ycql password restored after merge: " + passwordPreview(password),
            password,
            merged.get("ycql_ldap_bind_passwd"));
        assertEquals("9100", merged.get("webserver_port"));

        // The entire stored hba value (with real password) is copied.
        assertEquals(
            "stored hba restored intact: " + passwordPreview(password),
            hbaOriginal,
            merged.get(YSQL_HBA_CONF_CSV));
      }
    }
  }

  /** gflags reads a dash in a flag name as an underscore, so these name the same secrets. */
  @Test
  public void testSensitiveGFlagNamesWithDashesRestoredAndChecked() {
    try (var mockedRedactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ycql_ldap_bind_passwd", "ysql_hba_conf_csv"));
      mockedRedactingService
          .when(RedactingService::isGFlagsSensitiveDataApiRedactionEnabled)
          .thenReturn(true);
      String hba = "host all all 0.0.0.0/0 ldap ldapbindpasswd=dummy-hba-pw ldaptls=0";
      Map<String, String> stored =
          Map.of(
              "ysql-hba-conf-csv", hba,
              "ycql-ldap-bind-passwd", "dummy-ycql-pw",
              "webserver_port", "9000");
      ObjectNode tserver = Json.newObject();
      stored.forEach(tserver::put);
      ObjectNode universe = Json.newObject();
      universe
          .putArray("clusters")
          .addObject()
          .putObject("userIntent")
          .set("tserverGFlags", tserver);

      Map<String, String> fromApi =
          tserverGFlagsFromUniverseJson(
              RedactingService.filterSecretFields(
                  universe, RedactionTarget.APIS, null, null, true));
      assertEquals(SECRET_REPLACEMENT, fromApi.get("ycql-ldap-bind-passwd"));
      assertTrue(fromApi.get("ysql-hba-conf-csv").contains(SECRET_REPLACEMENT));
      assertEquals(
          stored, GFlagsUtil.mergeSensitiveGFlags(stored, fromApi, gFlagsValidation, "2.18"));

      assertEquals(
          Map.of("ycql_ldap_bind_passwd", "dummy-ycql-pw"),
          GFlagsUtil.mergeSensitiveGFlags(
              Map.of("ycql-ldap-bind-passwd", "dummy-ycql-pw"),
              Map.of("ycql_ldap_bind_passwd", SECRET_REPLACEMENT),
              gFlagsValidation,
              "2.18"));
      PlatformServiceException noStored =
          assertThrows(
              PlatformServiceException.class,
              () ->
                  GFlagsUtil.mergeSensitiveGFlags(
                      Map.of("webserver_port", "9000"),
                      Map.of("ycql-ldap-bind-passwd", SECRET_REPLACEMENT),
                      gFlagsValidation,
                      "2.18"));
      assertEquals(BAD_REQUEST, noStored.getHttpStatus());

      UserIntent create = new UserIntent();
      create.tserverGFlags = new HashMap<>(Map.of("ycql-ldap-bind-passwd", SECRET_REPLACEMENT));
      PlatformServiceException onCreate =
          assertThrows(
              PlatformServiceException.class,
              () -> GFlagsUtil.checkNoRedactedGFlagsOnCreate(create, "2.25.0.0", null));
      assertEquals(BAD_REQUEST, onCreate.getHttpStatus());
    }
  }

  /** A gflag stored with a null value under another spelling has nothing to restore. */
  @Test
  public void testSensitiveGFlagStoredAsNullUnderAnotherSpelling() {
    try (var mockedRedactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ycql_ldap_bind_passwd", "ysql_hba_conf_csv"));
      Map<String, String> stored = new HashMap<>();
      stored.put("ycql-ldap-bind-passwd", null);
      stored.put("ysql-hba-conf-csv", null);

      Map<String, String> changed =
          Map.of(
              "ycql_ldap_bind_passwd", "dummy-new-pw",
              "ysql_hba_conf_csv", "host all all 0.0.0.0/0 ldap ldapbindpasswd=dummy-new-pw");
      assertEquals(
          changed, GFlagsUtil.mergeSensitiveGFlags(stored, changed, gFlagsValidation, "2.18"));

      for (Map.Entry<String, String> redacted :
          Map.of(
                  "ycql_ldap_bind_passwd",
                  SECRET_REPLACEMENT,
                  "ysql_hba_conf_csv",
                  "host all all 0.0.0.0/0 ldap ldapbindpasswd=" + SECRET_REPLACEMENT)
              .entrySet()) {
        PlatformServiceException e =
            assertThrows(
                PlatformServiceException.class,
                () ->
                    GFlagsUtil.mergeSensitiveGFlags(
                        stored,
                        Map.of(redacted.getKey(), redacted.getValue()),
                        gFlagsValidation,
                        "2.18"));
        assertEquals(redacted.getKey(), BAD_REQUEST, e.getHttpStatus());
      }
    }
  }

  /**
   * Changing other HBA fields while keeping REDACTED ldapbindpasswd throws BAD_REQUEST; the user
   * must supply the full ysql_hba_conf_csv with the actual ldapbindpasswd when editing HBA fields.
   */
  @Test
  public void testMergeSensitiveGFlagsYsqlHbaOtherFieldChangeWithRedactedThrowsBadRequest() {
    try (var mockedRedactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ycql_ldap_bind_passwd", "ysql_hba_conf_csv"));
      mockedRedactingService
          .when(() -> RedactingService.isGFlagRedacted(any()))
          .thenCallRealMethod();

      String existing =
          "host all all 0.0.0.0/0 ldap ldapserver=old.example.com "
              + "ldapbindpasswd=\"\"secret123\"\" ldapport=389";
      // Same HBA structure but ldapserver changed + password still REDACTED
      String newHba =
          "host all all 0.0.0.0/0 ldap ldapserver=new.example.com "
              + "ldapbindpasswd=\"\"REDACTED\"\" ldapport=389";

      Map<String, String> existingGFlags = new HashMap<>();
      existingGFlags.put(YSQL_HBA_CONF_CSV, existing);
      Map<String, String> newGFlags = new HashMap<>();
      newGFlags.put(YSQL_HBA_CONF_CSV, newHba);

      PlatformServiceException ex =
          assertThrows(
              PlatformServiceException.class,
              () ->
                  GFlagsUtil.mergeSensitiveGFlags(
                      existingGFlags, newGFlags, gFlagsValidation, "2.18"));
      assertEquals(BAD_REQUEST, ex.getHttpStatus());
    }
  }

  @Test
  public void testRedactSensitiveSpecificGFlags() {
    String hba = "host all all 0.0.0.0/0 ldap ldapbindpasswd=dummy-hba-lr23812";
    UUID azUuid = UUID.randomUUID();
    PerProcessFlags azFlags = new PerProcessFlags();
    azFlags.value =
        ImmutableMap.of(
            ServerType.TSERVER, ImmutableMap.of("ycql_ldap_bind_passwd", "dummy-az-lr23812"));
    SpecificGFlags specificGFlags =
        SpecificGFlags.construct(
            ImmutableMap.of("m", "1"),
            ImmutableMap.of(
                "ycql_ldap_bind_passwd", "dummy-lr23812", YSQL_HBA_CONF_CSV, hba, "t", "1"));
    specificGFlags.setPerAZ(ImmutableMap.of(azUuid, azFlags));
    specificGFlags.setGflagGroups(List.of(GFlagGroup.GroupName.ENHANCED_POSTGRES_COMPATIBILITY));

    SpecificGFlags redacted =
        GFlagsUtil.redactSensitiveSpecificGFlags(specificGFlags, gFlagsValidation, "2.18");

    Map<String, String> tserver = redacted.getPerProcessFlags().value.get(ServerType.TSERVER);
    assertEquals(SECRET_REPLACEMENT, tserver.get("ycql_ldap_bind_passwd"));
    assertEquals(
        hba.replace("dummy-hba-lr23812", SECRET_REPLACEMENT), tserver.get(YSQL_HBA_CONF_CSV));
    assertEquals("1", tserver.get("t"));
    assertEquals("1", redacted.getPerProcessFlags().value.get(ServerType.MASTER).get("m"));
    assertEquals(
        SECRET_REPLACEMENT,
        redacted.getPerAZ().get(azUuid).value.get(ServerType.TSERVER).get("ycql_ldap_bind_passwd"));
    assertEquals(specificGFlags.getGflagGroups(), redacted.getGflagGroups());
    assertEquals(
        hba,
        specificGFlags.getPerProcessFlags().value.get(ServerType.TSERVER).get(YSQL_HBA_CONF_CSV));
  }

  @Test
  public void testMergeSensitiveGFlagsYsqlHbaRedactedIgnoresSurroundingWhitespace() {
    try (var mockedRedactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ycql_ldap_bind_passwd", "ysql_hba_conf_csv"));

      String existing = "\n host all all 0.0.0.0/0 ldap ldapbindpasswd=dummy-hba-lr23812 \n";
      Map<String, String> existingGFlags = Map.of(YSQL_HBA_CONF_CSV, existing);
      String trimmedRedacted =
          RedactingService.redactAllLdapBindPasswdHbaFormattedValues(existing).trim();

      Map<String, String> merged =
          GFlagsUtil.mergeSensitiveGFlags(
              existingGFlags, Map.of(YSQL_HBA_CONF_CSV, trimmedRedacted), gFlagsValidation, "2.18");
      assertEquals(existing, merged.get(YSQL_HBA_CONF_CSV));

      Map<String, String> changed =
          Map.of(YSQL_HBA_CONF_CSV, trimmedRedacted.replace("0.0.0.0/0", "192.0.2.0/24"));
      PlatformServiceException ex =
          assertThrows(
              PlatformServiceException.class,
              () ->
                  GFlagsUtil.mergeSensitiveGFlags(
                      existingGFlags, changed, gFlagsValidation, "2.18"));
      assertEquals(BAD_REQUEST, ex.getHttpStatus());
    }
  }

  /** Small JSON tree with clusters[0].userIntent.tserverGFlags for redaction tests. */
  private static ObjectNode universeJsonWithTserverGFlags(
      String ysqlHbaConfCsv, String ycqlLdapBindPasswd, String webserverPort) {
    ObjectNode tserver = Json.newObject();
    tserver.put(YSQL_HBA_CONF_CSV, ysqlHbaConfCsv);
    tserver.put("ycql_ldap_bind_passwd", ycqlLdapBindPasswd);
    tserver.put("webserver_port", webserverPort);
    ObjectNode userIntent = Json.newObject();
    userIntent.set("tserverGFlags", tserver);
    ObjectNode cluster = Json.newObject();
    cluster.set("userIntent", userIntent);
    ArrayNode clusters = Json.newArray();
    clusters.add(cluster);
    ObjectNode root = Json.newObject();
    root.set("clusters", clusters);
    return root;
  }

  private static Map<String, String> tserverGFlagsFromUniverseJson(JsonNode universeJson) {
    JsonNode tserver = universeJson.get("clusters").get(0).get("userIntent").get("tserverGFlags");
    Map<String, String> map = new HashMap<>();
    tserver
        .fields()
        .forEachRemaining(
            e -> {
              if (e.getValue() != null && e.getValue().isTextual()) {
                map.put(e.getKey(), e.getValue().asText());
              }
            });
    return map;
  }

  private static String passwordPreview(String password) {
    if (password.length() <= 20) {
      return password.replace("\n", "\\n");
    }
    return password.substring(0, 20).replace("\n", "\\n") + "...";
  }

  @Test
  public void testValidateFipsCompliancyAllowsProvidersWithNodeProvisioning() {
    // Kubernetes runs the database from a container image carrying the validated module; the
    // others have their node OS put into FIPS mode during provisioning.
    for (Common.CloudType providerType :
        List.of(
            Common.CloudType.kubernetes,
            Common.CloudType.aws,
            Common.CloudType.gcp,
            Common.CloudType.azu,
            Common.CloudType.oci,
            Common.CloudType.onprem)) {
      UserIntent userIntent = new UserIntent();
      userIntent.providerType = providerType;
      GFlagsUtil.validateFipsCompliancy(userIntent, true);
    }
  }

  @Test
  public void testValidateFipsCompliancyRejectsProvidersWithoutNodeProvisioning() {
    UserIntent userIntent = new UserIntent();
    userIntent.providerType = Common.CloudType.local;

    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.validateFipsCompliancy(userIntent, true));
    assertEquals(
        "FIPS compliant universes are not supported on provider(s): [local]",
        exception.getLocalizedMessage());
  }

  @Test
  public void testValidateFipsCompliancyIgnoresProviderWhenFipsIsOff() {
    // The provider restriction only applies to a FIPS enabled universe.
    UserIntent userIntent = new UserIntent();
    userIntent.providerType = Common.CloudType.local;

    GFlagsUtil.validateFipsCompliancy(userIntent, false);
  }

  @Test
  public void testValidateFipsCompliancyRejectsDisablingTheFipsGFlag() {
    UserIntent userIntent = new UserIntent();
    userIntent.providerType = Common.CloudType.aws;
    userIntent.specificGFlags =
        SpecificGFlags.construct(
            Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "false"),
            Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "false"));

    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.validateFipsCompliancy(userIntent, true));
    assertEquals(
        "A FIPS enabled universe needs openssl_require_fips set to true or left unset, but the"
            + " master gflags set it to false.",
        exception.getLocalizedMessage());
  }

  @Test
  public void testValidateFipsCompliancyNamesTheAzThatDisablesTheFipsGFlag() {
    Customer customer = ModelFactory.testCustomer();
    Provider provider = ModelFactory.awsProvider(customer);
    Region region = Region.create(provider, "region-1", "Region 1", "default-image");
    AvailabilityZone az = AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
    UserIntent userIntent = new UserIntent();
    userIntent.providerType = Common.CloudType.aws;
    userIntent.specificGFlags = SpecificGFlags.construct(Map.of(), Map.of());
    PerProcessFlags azFlags = new PerProcessFlags();
    azFlags.value = Map.of(ServerType.TSERVER, Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "1"));
    userIntent.specificGFlags.setPerAZ(new HashMap<>(Map.of(az.getUuid(), azFlags)));

    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.validateFipsCompliancy(userIntent, true));
    assertEquals(
        "A FIPS enabled universe needs openssl_require_fips set to true or left unset, but the"
            + " tserver gflags of AZ az-1 set it to 1.",
        exception.getLocalizedMessage());
  }

  @Test
  public void testValidateFipsCompliancyRejectsDisablingTheFipsGFlagInDeprecatedFields() {
    for (ServerType serverType : List.of(ServerType.MASTER, ServerType.TSERVER)) {
      UserIntent userIntent = new UserIntent();
      userIntent.providerType = Common.CloudType.aws;
      Map<String, String> gflags = new HashMap<>(Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "false"));
      if (serverType == ServerType.MASTER) {
        userIntent.masterGFlags = gflags;
      } else {
        userIntent.tserverGFlags = gflags;
      }

      PlatformServiceException exception =
          assertThrows(
              PlatformServiceException.class,
              () -> GFlagsUtil.validateFipsCompliancy(userIntent, true));
      assertEquals(
          String.format(
              "A FIPS enabled universe needs openssl_require_fips set to true or left unset, but"
                  + " the %s gflags set it to false.",
              serverType.name().toLowerCase()),
          exception.getLocalizedMessage());
    }
  }

  @Test
  public void testValidateFipsCompliancyAcceptsFipsGFlagEnabledInDeprecatedFields() {
    UserIntent userIntent = new UserIntent();
    userIntent.providerType = Common.CloudType.aws;
    userIntent.masterGFlags = new HashMap<>(Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "true"));
    userIntent.tserverGFlags = new HashMap<>(Map.of("max_log_size", "256"));

    GFlagsUtil.validateFipsCompliancy(userIntent, true);
  }

  @Test
  public void testProcessUserGFlagsKeepsFipsOnEvenWhenOverrideAllIsAllowed() {
    NodeDetails node = new NodeDetails();
    node.nodeName = "host-n1";
    for (boolean allowOverrideAll : List.of(false, true)) {
      Map<String, String> userGFlags =
          new HashMap<>(Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "false", "max_log_size", "100"));
      Map<String, String> platformGFlags =
          new HashMap<>(Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "true", "max_log_size", "256"));

      GFlagsUtil.processUserGFlags(node, userGFlags, platformGFlags, allowOverrideAll, null, null);

      assertEquals(
          Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "true", "max_log_size", "100"), userGFlags);
    }
  }

  @Test
  public void testProcessUserGFlagsKeepsFipsOnWhenPlatformAndUserGFlagsAreMerged() {
    NodeDetails node = new NodeDetails();
    node.nodeName = "host-n1";
    Map<String, String> platformGFlags =
        new HashMap<>(Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "true", "max_log_size", "256"));
    for (String value : List.of("false", "True", "1")) {
      // The node agent path merges both and passes the result as the user gflags.
      Map<String, String> gflags = new HashMap<>(platformGFlags);
      gflags.put(GFlagsUtil.OPENSSL_REQUIRE_FIPS, value);

      GFlagsUtil.processUserGFlags(node, gflags, platformGFlags, false, null, null);

      assertEquals("true", gflags.get(GFlagsUtil.OPENSSL_REQUIRE_FIPS));
    }
  }

  @Test
  public void testProcessUserGFlagsResetsForbiddenGFlagToPlatformValue() {
    NodeDetails node = new NodeDetails();
    node.nodeName = "host-n1";
    Map<String, String> platformGFlags =
        new HashMap<>(Map.of(GFlagsUtil.PLACEMENT_CLOUD, "aws", "max_log_size", "256"));
    // The node agent path merges both and passes the result as the user gflags.
    Map<String, String> gflags = new HashMap<>(platformGFlags);
    gflags.put(GFlagsUtil.PLACEMENT_CLOUD, "gcp");

    GFlagsUtil.processUserGFlags(node, gflags, platformGFlags, false, null, null);
    assertEquals("aws", gflags.get(GFlagsUtil.PLACEMENT_CLOUD));

    gflags.put(GFlagsUtil.PLACEMENT_CLOUD, "gcp");
    GFlagsUtil.processUserGFlags(node, gflags, platformGFlags, true, null, null);
    assertEquals("gcp", gflags.get(GFlagsUtil.PLACEMENT_CLOUD));
  }

  @Test
  public void testProcessUserGFlagsLeavesFipsGFlagAloneOnNonFipsUniverse() {
    NodeDetails node = new NodeDetails();
    node.nodeName = "host-n1";
    Map<String, String> userGFlags =
        new HashMap<>(Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "false"));

    GFlagsUtil.processUserGFlags(node, userGFlags, new HashMap<>(), false, null, null);

    assertEquals(Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "false"), userGFlags);
  }

  @Test
  public void testProcessUserGFlagsTelemetryPgConfWinsOverUserPgConf() {
    NodeDetails node = new NodeDetails();
    node.nodeName = "host-n1";
    YSQLQueryLogConfig ysqlQueryLogConfig = new YSQLQueryLogConfig();
    ysqlQueryLogConfig.setEnabled(true);
    ysqlQueryLogConfig.setLogStatement(YSQLQueryLogConfig.YSQLLogStatement.MOD);
    QueryLogConfig queryLogConfig = new QueryLogConfig();
    queryLogConfig.setYsqlQueryLogConfig(ysqlQueryLogConfig);
    AnsibleConfigureServers.Params params = new AnsibleConfigureServers.Params();
    params.telemetryConfig = TelemetryConfig.builder().queryLogConfig(queryLogConfig).build();
    params.enableYSQL = true;
    Map<String, String> userGFlags =
        new HashMap<>(Map.of(GFlagsUtil.YSQL_PG_CONF_CSV, "log_statement=all,yb_enable_cbo=off"));
    Map<String, String> platformGFlags =
        new HashMap<>(
            Map.of(
                GFlagsUtil.YSQL_PG_CONF_CSV,
                GFlagsUtil.mergeCSVs(
                    GFlagsUtil.getYsqlPgConfCsv(params), "yb_enable_cbo=on", true)));

    GFlagsUtil.processUserGFlags(node, userGFlags, platformGFlags, false, null, params);

    String pgConfCsv = userGFlags.get(GFlagsUtil.YSQL_PG_CONF_CSV);
    assertTrue(pgConfCsv, pgConfCsv.contains("log_statement=MOD"));
    assertFalse(pgConfCsv, pgConfCsv.contains("log_statement=all"));
    // User entries still win over non-telemetry platform defaults.
    assertTrue(pgConfCsv, pgConfCsv.contains("yb_enable_cbo=off"));
    assertFalse(pgConfCsv, pgConfCsv.contains("yb_enable_cbo=on"));

    // Without YSQL, getYSQLGFlags adds no telemetry entries, so the user value stays as is.
    params.enableYSQL = false;
    userGFlags = new HashMap<>(Map.of(GFlagsUtil.YSQL_PG_CONF_CSV, "log_statement=all"));
    GFlagsUtil.processUserGFlags(node, userGFlags, new HashMap<>(), false, null, params);
    assertEquals("log_statement=all", userGFlags.get(GFlagsUtil.YSQL_PG_CONF_CSV));
  }

  @Test
  public void testProcessUserGFlagsPgConfOrderMatchesInMemoryOrder() {
    NodeDetails node = new NodeDetails();
    node.nodeName = "host-n1";
    YSQLQueryLogConfig ysqlQueryLogConfig = new YSQLQueryLogConfig();
    ysqlQueryLogConfig.setEnabled(true);
    ysqlQueryLogConfig.setLogStatement(YSQLQueryLogConfig.YSQLLogStatement.MOD);
    QueryLogConfig queryLogConfig = new QueryLogConfig();
    queryLogConfig.setYsqlQueryLogConfig(ysqlQueryLogConfig);
    AnsibleConfigureServers.Params params = new AnsibleConfigureServers.Params();
    params.telemetryConfig = TelemetryConfig.builder().queryLogConfig(queryLogConfig).build();
    params.enableYSQL = true;
    // Platform value as getAllDefaultGFlags builds it: new install entries, then telemetry.
    Map<String, String> platformGFlags =
        new HashMap<>(
            Map.of(
                GFlagsUtil.YSQL_PG_CONF_CSV,
                GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv(
                    "yb_enable_cbo=on", GFlagsUtil.getYsqlPgConfCsv(params))));
    // A case variant of a telemetry key gives the same value: PostgreSQL ignores the case.
    for (String userPgConfCsv : List.of("log_statement=DDL", "Log_Statement=all")) {
      Map<String, String> userGFlags =
          new HashMap<>(Map.of(GFlagsUtil.YSQL_PG_CONF_CSV, userPgConfCsv));

      GFlagsUtil.processUserGFlags(
          node, userGFlags, new HashMap<>(platformGFlags), false, null, params);

      assertEquals(
          USER_DDL_CBO_AND_QUERY_LOG_MOD_PG_CONF_CSV, userGFlags.get(GFlagsUtil.YSQL_PG_CONF_CSV));
    }
  }

  @Test
  public void testOverrideWithTelemetryYsqlPgConfCsv() {
    // No conflict: the base keeps its exact string and new keys are appended.
    String base = mergeCSVs("yb_enable_cbo=off,log_statement=MOD", "", true);
    assertEquals(base, GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv(base, "log_statement=MOD"));
    assertEquals(
        "yb_enable_cbo=off,log_duration=ON",
        GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv("yb_enable_cbo=off", "log_duration=ON"));
    // Conflict: the telemetry value replaces the base one in place.
    assertEquals(
        "log_statement=MOD,yb_enable_cbo=off,log_duration=ON",
        GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv(
            "log_statement=all,yb_enable_cbo=off", "log_statement=MOD,log_duration=ON"));
    // PostgreSQL setting names are case-insensitive: a telemetry key replaces the first base
    // entry for it in any case and drops the later ones.
    assertEquals(
        "log_statement=MOD",
        GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv("Log_Statement=all", "log_statement=MOD"));
    assertEquals(
        "log_statement=MOD,work_mem=4MB",
        GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv(
            "log_statement=ddl,work_mem=4MB,Log_Statement=all", "log_statement=MOD"));
    // Other keys match exactly and, as in mergeCSVs, the first base entry for a key wins.
    assertEquals(
        "work_mem=4MB,Work_Mem=8MB,log_statement=MOD",
        GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv(
            "work_mem=4MB,Work_Mem=8MB,work_mem=64MB", "log_statement=MOD"));
    assertEquals(
        "log_statement=MOD",
        GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv(null, "log_statement=MOD"));
    // With no telemetry entries, the base is printed as mergeCSVs prints it.
    assertEquals("a=1", GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv("a=1", ""));
    assertEquals("", GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv(null, null));
    String userCsv = "work_mem=4MB,work_mem=64MB,\"log_line_prefix='%m [%p] '\"";
    assertEquals(
        mergeCSVs(userCsv, "", true), GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv(userCsv, ""));
  }

  @Test
  public void testGetLogLinePrefixPrefersQueryLogConfig() {
    String userCsv = mergeCSVs("\"log_line_prefix='%m user '\"", "", true);
    YSQLQueryLogConfig ysqlQueryLogConfig = new YSQLQueryLogConfig();
    ysqlQueryLogConfig.setEnabled(true);
    ysqlQueryLogConfig.setLogLinePrefix("%m api ");
    QueryLogConfig queryLogConfig = new QueryLogConfig();
    queryLogConfig.setYsqlQueryLogConfig(ysqlQueryLogConfig);

    assertEquals("%m api ", GFlagsUtil.getLogLinePrefix(queryLogConfig, userCsv));
    // getYsqlPgConfCsv emits nothing for a disabled config, so the user value is in effect.
    ysqlQueryLogConfig.setEnabled(false);
    assertEquals("%m user ", GFlagsUtil.getLogLinePrefix(queryLogConfig, userCsv));
    assertEquals("%m user ", GFlagsUtil.getLogLinePrefix(null, userCsv));
    // PostgreSQL ignores the case of setting names.
    assertEquals(
        "%m upper ",
        GFlagsUtil.getLogLinePrefix(null, mergeCSVs("\"LOG_LINE_PREFIX='%m upper '\"", "", true)));
    assertEquals(
        GFlagsUtil.getLogLinePrefix(null, ""),
        GFlagsUtil.getLogLinePrefix(queryLogConfig, "yb_enable_cbo=on"));
  }

  @Test
  public void testValidateFipsCompliancyRejectsHelmOverridesDisablingTheFipsGFlag() {
    // Helm overrides are merged over the generated gflags, so they are checked like specificGFlags.
    UserIntent userIntent = new UserIntent();
    userIntent.providerType = Common.CloudType.kubernetes;
    userIntent.universeOverrides = "gflags:\n  master:\n    openssl_require_fips: \"false\"\n";

    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.validateFipsCompliancy(userIntent, true));
    assertEquals(
        "A FIPS enabled universe needs openssl_require_fips set to true or left unset, but the"
            + " Kubernetes universe overrides (gflags.master) set it to false.",
        exception.getLocalizedMessage());
  }

  @Test
  public void testValidateHelmOverridesGFlagsChecksAzOverridesAndYamlBooleans() {
    // A YAML boolean is as much a way to turn the flag off as the quoted string is.
    Map<String, String> azOverrides =
        Map.of("az-1", "gflags:\n  tserver:\n    openssl_require_fips: false\n");

    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.validateHelmOverridesGFlags("", azOverrides, true));
    assertEquals(
        "A FIPS enabled universe needs openssl_require_fips set to true or left unset, but the"
            + " Kubernetes overrides of AZ az-1 (gflags.tserver) set it to false.",
        exception.getLocalizedMessage());
  }

  @Test
  public void testValidateHelmOverridesGFlagsRejectsUnparseableYaml() {
    // Overrides the check cannot read are not accepted, since the flag could be hidden in them.
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.validateHelmOverridesGFlags("not: [valid", null, true));
    assertTrue(
        exception.getLocalizedMessage(),
        exception.getLocalizedMessage().startsWith("Kubernetes overrides are not valid YAML: "));
    // Only a FIPS universe is checked.
    GFlagsUtil.validateHelmOverridesGFlags("not: [valid", null, false);
  }

  @Test
  public void testValidateHelmOverridesGFlagsAllowsOtherOverrides() {
    String universeOverrides =
        "gflags:\n  master:\n    openssl_require_fips: \"true\"\n"
            + "  tserver:\n    ysql_enable_auth: \"true\"\n"
            + "tserver:\n  podLabels:\n    env: test\n";
    GFlagsUtil.validateHelmOverridesGFlags(universeOverrides, null, true);
    GFlagsUtil.validateHelmOverridesGFlags(null, null, true);
    // Nothing is checked on a non-FIPS YBA.
    GFlagsUtil.validateHelmOverridesGFlags(
        "gflags:\n  master:\n    openssl_require_fips: \"false\"\n", null, false);
  }

  @Test
  public void testValidateGFlagValuesRejectsLineBreaks() {
    // Each would add a --openssl_require_fips=false line to the flagfile after the forced one.
    for (String value : List.of("/tmp\n--openssl_require_fips=false", "/tmp\r--a=b")) {
      UserIntent userIntent = new UserIntent();
      userIntent.specificGFlags =
          SpecificGFlags.construct(Collections.emptyMap(), Map.of("tmp_dir", value));
      PlatformServiceException exception =
          assertThrows(
              PlatformServiceException.class, () -> GFlagsUtil.validateGFlagValues(userIntent));
      assertEquals("GFlag tmp_dir cannot contain a line break", exception.getLocalizedMessage());
    }

    UserIntent deprecatedFields = new UserIntent();
    deprecatedFields.masterGFlags = Map.of("tmp_dir", "/tmp\n--a=b");
    assertThrows(
        PlatformServiceException.class, () -> GFlagsUtil.validateGFlagValues(deprecatedFields));

    UserIntent overrides = new UserIntent();
    overrides.universeOverrides = "gflags:\n  tserver:\n    tmp_dir: \"/tmp\\n--a=b\"\n";
    assertThrows(PlatformServiceException.class, () -> GFlagsUtil.validateGFlagValues(overrides));

    UserIntent valid = new UserIntent();
    valid.specificGFlags =
        SpecificGFlags.construct(Map.of("tmp_dir", "/tmp"), Map.of("ysql_pg_conf_csv", "a=1,b=2"));
    valid.universeOverrides = "gflags:\n  tserver:\n    tmp_dir: /tmp\n";
    GFlagsUtil.validateGFlagValues(valid);
  }

  @Test
  public void testValidateFipsCompliancyRejectsFipsGFlagFromEnv() {
    for (String value : List.of("openssl_require_fips", "a, openssl_require_fips")) {
      for (String flag : List.of("fromenv", "tryfromenv")) {
        UserIntent userIntent = new UserIntent();
        userIntent.providerType = Common.CloudType.kubernetes;
        userIntent.specificGFlags =
            SpecificGFlags.construct(Collections.emptyMap(), Map.of(flag, value));
        assertThrows(
            PlatformServiceException.class,
            () -> GFlagsUtil.validateFipsCompliancy(userIntent, true));
        GFlagsUtil.validateFipsCompliancy(userIntent, false);
      }
    }
    UserIntent otherFlags = new UserIntent();
    otherFlags.providerType = Common.CloudType.kubernetes;
    otherFlags.specificGFlags =
        SpecificGFlags.construct(Collections.emptyMap(), Map.of("tryfromenv", "tmp_dir"));
    GFlagsUtil.validateFipsCompliancy(otherFlags, true);
  }

  @Test
  public void testValidateHelmOverridesGFlagsRejectsFipsGFlagFromEnv() {
    String fromEnv = "gflags:\n  tserver:\n    tryfromenv: openssl_require_fips\n";
    String extraEnv =
        "tserver:\n  extraEnv:\n  - name: FLAGS_openssl_require_fips\n    value: \"false\"\n";
    for (String overrides : List.of(fromEnv, extraEnv)) {
      assertThrows(
          PlatformServiceException.class,
          () -> GFlagsUtil.validateHelmOverridesGFlags(overrides, null, true));
      assertThrows(
          PlatformServiceException.class,
          () -> GFlagsUtil.validateHelmOverridesGFlags(null, Map.of("az-1", overrides), true));
      GFlagsUtil.validateHelmOverridesGFlags(overrides, null, false);
    }
    GFlagsUtil.validateHelmOverridesGFlags(
        "tserver:\n  extraEnv:\n  - name: FLAGS_tmp_dir\n    value: /tmp\n", null, true);
  }

  @Test
  public void testProcessUserGFlagsRejectsInjectedGFlags() {
    NodeDetails node = new NodeDetails();
    node.nodeName = "host-n1";
    Map<String, String> fipsPlatformGFlags =
        new HashMap<>(Map.of(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "true"));
    assertThrows(
        PlatformServiceException.class,
        () ->
            GFlagsUtil.processUserGFlags(
                node,
                new HashMap<>(Map.of("tmp_dir", "/tmp\n--openssl_require_fips=false")),
                new HashMap<>(),
                true,
                null,
                null));
    assertThrows(
        PlatformServiceException.class,
        () ->
            GFlagsUtil.processUserGFlags(
                node,
                new HashMap<>(Map.of("tryfromenv", GFlagsUtil.OPENSSL_REQUIRE_FIPS)),
                fipsPlatformGFlags,
                true,
                null,
                null));
    // Not a FIPS universe: reading the flag from the environment is left alone.
    GFlagsUtil.processUserGFlags(
        node,
        new HashMap<>(Map.of("tryfromenv", GFlagsUtil.OPENSSL_REQUIRE_FIPS)),
        new HashMap<>(),
        false,
        null,
        null);
  }

  private static Cluster lbCluster(Common.CloudType cloud, boolean enableLB, boolean managedLb) {
    UserIntent userIntent = new UserIntent();
    userIntent.providerType = cloud;
    userIntent.enableLB = enableLB;
    if (managedLb) {
      ManagedLoadBalancerConfig config = new ManagedLoadBalancerConfig();
      config.setEnablePrivate(true);
      userIntent.setManagedLoadBalancer(config);
    }
    return new Cluster(ClusterType.PRIMARY, userIntent);
  }

  @Test
  public void testGcpProxiesListenOnEveryAddressWithUserCreatedLoadBalancer() {
    assertTrue(
        GFlagsUtil.listensOnLoadBalancerAddress(lbCluster(Common.CloudType.gcp, true, false)));
  }

  @Test
  public void testGcpProxiesListenOnEveryAddressWithManagedLoadBalancer() {
    assertTrue(
        GFlagsUtil.listensOnLoadBalancerAddress(lbCluster(Common.CloudType.gcp, false, true)));
  }

  @Test
  public void testGcpProxiesKeepPrivateIpWithoutLoadBalancer() {
    assertFalse(
        GFlagsUtil.listensOnLoadBalancerAddress(lbCluster(Common.CloudType.gcp, false, false)));
  }

  @Test
  public void testAwsProxiesKeepPrivateIpWithLoadBalancers() {
    assertFalse(
        GFlagsUtil.listensOnLoadBalancerAddress(lbCluster(Common.CloudType.aws, true, true)));
  }

  @Test
  public void testJwtJWKSPathByProvider() throws IOException {
    Customer customer = ModelFactory.testCustomer();
    String hbaConf = "host all all 0.0.0.0/0 jwt jwks={\"keys\":[]}";
    Path localDir = Files.createTempDirectory("jwks");
    try {
      String k8sHbaConf =
          GFlagsUtil.updateJwtJWKSPath(
              hbaConf, localDir, ModelFactory.kubernetesProvider(customer).getUuid().toString());
      String awsHbaConf =
          GFlagsUtil.updateJwtJWKSPath(
              hbaConf, localDir, ModelFactory.awsProvider(customer).getUuid().toString());

      String[] jwksFiles = localDir.toFile().list();
      assertEquals(1, jwksFiles.length);
      String jwksFile = jwksFiles[0];
      assertEquals("{\"keys\":[]}", Files.readString(localDir.resolve(jwksFile)));
      assertEquals(
          "host all all 0.0.0.0/0 jwt jwt_jwks_path=\"\"/mnt/disk0/yw-data/conf/gflag_files/"
              + jwksFile
              + "\"\"",
          k8sHbaConf);
      assertEquals(
          "host all all 0.0.0.0/0 jwt jwt_jwks_path=\"\"/home/yugabyte/tserver/conf/gflag_files/"
              + jwksFile
              + "\"\"",
          awsHbaConf);
    } finally {
      FileUtils.deleteDirectory(localDir.toFile());
    }
  }

  @Test
  public void testCheckTmpDirGflagConsistencyPassWhenBothDefaultTmp() {
    Provider provider = setupOnPremProviderWithTmp(GFlagsUtil.DEFAULT_TMP_DIRECTORY);
    Cluster cluster = createOnPremClusterWithTmpGflag(null);
    assertNull(checkTmpDirConsistency(provider, cluster));
  }

  @Test
  public void testCheckTmpDirGflagConsistencyPassWhenProviderAndGflagMatch() {
    Provider provider = setupOnPremProviderWithTmp("/data/tmp");
    Cluster cluster = createOnPremClusterWithTmpGflag("/data/tmp");
    assertNull(checkTmpDirConsistency(provider, cluster));
  }

  @Test
  public void testCheckTmpDirGflagConsistencyFailWhenProviderOverriddenNoGflag() {
    Provider provider = setupOnPremProviderWithTmp("/data/tmp");
    Cluster cluster = createOnPremClusterWithTmpGflag(null);
    String errMsg = checkTmpDirConsistency(provider, cluster);
    assertNotNull(errMsg);
    assertTrue(errMsg.contains("/data/tmp"));
    assertTrue(errMsg.contains("tmp_dir gflag is '/tmp'"));
    assertTrue(errMsg.contains(ProviderConfKeys.skipTmpDirGflagConsistencyCheck.getKey()));
  }

  @Test
  public void testCheckTmpDirGflagConsistencyFailWhenGflagSetProviderDefault() {
    Provider provider = setupOnPremProviderWithTmp(GFlagsUtil.DEFAULT_TMP_DIRECTORY);
    Cluster cluster = createOnPremClusterWithTmpGflag("/data/tmp");
    String errMsg = checkTmpDirConsistency(provider, cluster);
    assertNotNull(errMsg);
    assertTrue(errMsg.contains("/data/tmp"));
  }

  @Test
  public void testCheckTmpDirGflagConsistencyFailWhenTserverMissingGflag() {
    Provider provider = setupOnPremProviderWithTmp("/data/tmp");
    Cluster cluster = createOnPremClusterWithTmpGflag("/data/tmp");
    cluster.userIntent.tserverGFlags = new HashMap<>();
    cluster.userIntent.specificGFlags =
        SpecificGFlags.construct(cluster.userIntent.masterGFlags, cluster.userIntent.tserverGFlags);
    String errMsg = checkTmpDirConsistency(provider, cluster);
    assertNotNull(errMsg);
    assertTrue(errMsg.toLowerCase().contains("tserver"));
  }

  @Test
  public void testCheckTmpDirGflagConsistencySkipsNonOnPremProvider() {
    Customer customer = ModelFactory.testCustomer();
    Provider provider = ModelFactory.gcpProvider(customer);
    Cluster cluster = createOnPremClusterWithTmpGflag("/data/tmp");
    assertNull(checkTmpDirConsistency(provider, cluster));
  }

  @Test
  public void testCheckTmpDirGflagConsistencyPassWhenPlacementAzInheritsPerProcessFlags() {
    Provider provider = setupOnPremProviderWithTmp("/data/tmp");
    UUID az1 = UUID.randomUUID();
    UUID az2 = UUID.randomUUID();
    UUID az3 = UUID.randomUUID();
    Cluster cluster = createOnPremClusterWithPlacementAzs(provider, "/data/tmp", az1, az2, az3);
    PerProcessFlags unrelatedFlags =
        perAzGflags(
            Map.of(ServerType.MASTER, Map.of("enable_ysql", "true"), ServerType.TSERVER, Map.of()));
    cluster.userIntent.specificGFlags.getPerAZ().put(az1, unrelatedFlags);
    cluster.userIntent.specificGFlags.getPerAZ().put(az2, unrelatedFlags);
    assertNull(checkTmpDirConsistency(provider, cluster));
  }

  @Test
  public void testCheckTmpDirGflagConsistencyFailWhenPlacementAzMissingPerAzOverride() {
    Provider provider = setupOnPremProviderWithTmp("/data/tmp");
    UUID az1 = UUID.randomUUID();
    UUID az2 = UUID.randomUUID();
    UUID az3 = UUID.randomUUID();
    Cluster cluster = createOnPremClusterWithPlacementAzs(provider, null, az1, az2, az3);
    cluster.userIntent.specificGFlags.getPerAZ().put(az1, tmpDirOverride("/data/tmp"));
    cluster.userIntent.specificGFlags.getPerAZ().put(az2, tmpDirOverride("/data/tmp"));
    String errMsg = checkTmpDirConsistency(provider, cluster);
    assertNotNull(errMsg);
    assertTrue(errMsg.contains("tmp_dir gflag is '/tmp'"));
    assertTrue(errMsg.toLowerCase().contains("master"));
  }

  @Test
  public void testCheckTmpDirGflagConsistencyPassForMultiProviderPlacementAzs() {
    Customer customer = ModelFactory.testCustomer();
    Provider providerA = setupOnPremProviderWithTmp(customer, "onprem-a", "/data/tmp-a");
    Provider providerB = setupOnPremProviderWithTmp(customer, "onprem-b", "/data/tmp-b");
    UUID azA = UUID.randomUUID();
    UUID azB = UUID.randomUUID();
    Cluster cluster = createOnPremClusterWithTmpGflag(null);
    cluster.placementInfo =
        createPlacementInfo(
            Map.of(providerA.getUuid(), new UUID[] {azA}, providerB.getUuid(), new UUID[] {azB}));
    cluster.userIntent.specificGFlags.getPerAZ().put(azA, tmpDirOverride("/data/tmp-a"));
    cluster.userIntent.specificGFlags.getPerAZ().put(azB, tmpDirOverride("/data/tmp-b"));
    assertNull(checkTmpDirConsistency(providerA, cluster));
    assertNull(checkTmpDirConsistency(providerB, cluster));
  }

  private String checkTmpDirConsistency(Provider provider, Cluster cluster) {
    RuntimeConfGetter confGetter = app.injector().instanceOf(RuntimeConfGetter.class);
    return GFlagsUtil.checkTmpDirGflagConsistency(confGetter, provider, cluster, List.of(cluster));
  }

  private Provider setupOnPremProviderWithTmp(String tmpPath) {
    return setupOnPremProviderWithTmp(ModelFactory.testCustomer(), "OnPrem", tmpPath);
  }

  private Provider setupOnPremProviderWithTmp(Customer customer, String name, String tmpPath) {
    Provider provider = ModelFactory.newProvider(customer, Common.CloudType.onprem, name);
    mutableConfigFactory
        .forProvider(provider)
        .setValue(ProviderConfKeys.remoteTmpDirectory.getKey(), tmpPath);
    return provider;
  }

  private PerProcessFlags perAzGflags(Map<ServerType, Map<String, String>> gflags) {
    PerProcessFlags flags = new PerProcessFlags();
    flags.value = gflags;
    return flags;
  }

  private PerProcessFlags tmpDirOverride(String tmpDir) {
    return perAzGflags(
        Map.of(
            ServerType.MASTER, Map.of(GFlagsUtil.TMP_DIRECTORY, tmpDir),
            ServerType.TSERVER, Map.of(GFlagsUtil.TMP_DIRECTORY, tmpDir)));
  }

  @Test
  public void testGetYbcFlagsDropsStoredFlagLeftOutOfPassedFlags() {
    Customer customer = ModelFactory.testCustomer();
    Universe universe =
        createUniverseWithYbcFlags(
            customer,
            ModelFactory.awsProvider(customer),
            Map.of("max_concurrent_uploads", "3", "v", "1"));

    Map<String, String> ybcFlags = getYbcFlags(universe, Map.of("v", "2"));

    assertFalse(ybcFlags.containsKey("max_concurrent_uploads"));
    assertEquals("2", ybcFlags.get("v"));
    // Flags YBA computes stay.
    assertTrue(ybcFlags.containsKey("server_port"));
    assertTrue(ybcFlags.containsKey("log_dir"));
  }

  @Test
  public void testGetYbcFlagsForK8sDropsStoredFlagLeftOutOfPassedFlags() {
    Customer customer = ModelFactory.testCustomer();
    Universe universe =
        createUniverseWithYbcFlags(
            customer,
            ModelFactory.kubernetesProvider(customer),
            Map.of("max_concurrent_uploads", "3", "v", "1"));
    NodeDetails node = universe.getUniverseDetails().nodeDetailsSet.iterator().next();

    Map<String, String> ybcFlags =
        GFlagsUtil.getYbcFlagsForK8s(
            universe,
            node.nodeName,
            false /* listenOnAllInterfaces */,
            2 /* hardwareConcurrency */,
            Map.of("v", "2"),
            app.injector().instanceOf(RuntimeConfGetter.class));

    assertFalse(ybcFlags.containsKey("max_concurrent_uploads"));
    assertEquals("2", ybcFlags.get("v"));
    assertTrue(ybcFlags.containsKey("server_port"));
  }

  private Universe createUniverseWithYbcFlags(
      Customer customer, Provider provider, Map<String, String> ybcFlags) {
    Region region = Region.create(provider, "region-1", "Region 1", "yb-image");
    AvailabilityZone.createOrThrow(region, "az-1", "AZ 1", "subnet-1");
    InstanceType instanceType =
        InstanceType.upsert(
            provider.getUuid(), "c5.large", 2, 4.0, new InstanceType.InstanceTypeDetails());
    UserIntent userIntent = ApiUtils.getTestUserIntent(region, provider, instanceType, 3);
    userIntent.ybcFlags = new HashMap<>(ybcFlags);
    Universe universe = ModelFactory.createUniverse("ybc-flags-universe", customer.getId());
    return Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater(userIntent));
  }

  private Map<String, String> getYbcFlags(Universe universe, Map<String, String> passedYbcFlags) {
    NodeDetails node = universe.getUniverseDetails().nodeDetailsSet.iterator().next();
    AnsibleConfigureServers.Params params = new AnsibleConfigureServers.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.nodeName = node.nodeName;
    params.azUuid = node.azUuid;
    params.placementUuid = node.placementUuid;
    return GFlagsUtil.getYbcFlags(
        universe,
        params,
        app.injector().instanceOf(RuntimeConfGetter.class),
        app.injector().instanceOf(Config.class),
        passedYbcFlags);
  }

  private Cluster createOnPremClusterWithTmpGflag(String tmpDir) {
    UserIntent userIntent = new UserIntent();
    Cluster cluster = new Cluster(ClusterType.PRIMARY, userIntent);
    userIntent.universeName = "test-universe";
    Map<String, String> masterGFlags =
        tmpDir != null ? Map.of(GFlagsUtil.TMP_DIRECTORY, tmpDir) : Map.of();
    Map<String, String> tserverGFlags =
        tmpDir != null ? Map.of(GFlagsUtil.TMP_DIRECTORY, tmpDir) : Map.of();
    userIntent.masterGFlags = new HashMap<>(masterGFlags);
    userIntent.tserverGFlags = new HashMap<>(tserverGFlags);
    userIntent.specificGFlags = SpecificGFlags.construct(masterGFlags, tserverGFlags);
    return cluster;
  }

  private Cluster createOnPremClusterWithPlacementAzs(
      Provider provider, String tmpDir, UUID... azUuids) {
    Cluster cluster = createOnPremClusterWithTmpGflag(tmpDir);
    cluster.placementInfo = createPlacementInfo(Map.of(provider.getUuid(), azUuids));
    return cluster;
  }

  private PlacementInfo createPlacementInfo(Map<UUID, UUID[]> providerToAzUuids) {
    PlacementInfo placementInfo = new PlacementInfo();
    placementInfo.cloudList = new ArrayList<>();
    for (Map.Entry<UUID, UUID[]> entry : providerToAzUuids.entrySet()) {
      PlacementInfo.PlacementCloud cloud = new PlacementInfo.PlacementCloud();
      cloud.uuid = entry.getKey();
      PlacementInfo.PlacementRegion region = new PlacementInfo.PlacementRegion();
      region.azList = new ArrayList<>();
      for (UUID azUuid : entry.getValue()) {
        PlacementInfo.PlacementAZ placementAz = new PlacementInfo.PlacementAZ();
        placementAz.uuid = azUuid;
        region.azList.add(placementAz);
      }
      cloud.regionList = List.of(region);
      placementInfo.cloudList.add(cloud);
    }
    return placementInfo;
  }

  @Test
  public void testRedactedWholeHbaIsRestoredFromStoredValue() {
    try (var mockedRedactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      mockedRedactingService
          .when(() -> RedactingService.getSensitiveGflagsForRedaction(any(), any()))
          .thenReturn(Set.of("ycql_ldap_bind_passwd", "ysql_hba_conf_csv"));
      mockedRedactingService
          .when(RedactingService::isGFlagsSensitiveDataApiRedactionEnabled)
          .thenReturn(true);
      String hba = "host all all 0.0.0.0/0 ldap ldapbindpasswd=dummy-hba-pw";
      // API responses redact the whole value when the per-password redaction fails.
      Map<String, String> merged =
          GFlagsUtil.mergeSensitiveGFlags(
              Map.of("ysql_hba_conf_csv", hba, "max_log_size", "256"),
              new HashMap<>(
                  Map.of(
                      "ysql_hba_conf_csv", " " + SECRET_REPLACEMENT + " ", "max_log_size", "512")),
              gFlagsValidation,
              "2.18");
      assertEquals(hba, merged.get("ysql_hba_conf_csv"));
      assertEquals("512", merged.get("max_log_size"));
      // Nothing stored, or a stored value that is already REDACTED, still has nothing to restore.
      assertThrows(
          PlatformServiceException.class,
          () ->
              GFlagsUtil.mergeSensitiveGFlags(
                  Map.of("max_log_size", "256"),
                  new HashMap<>(Map.of("ysql_hba_conf_csv", SECRET_REPLACEMENT)),
                  gFlagsValidation,
                  "2.18"));
      assertThrows(
          PlatformServiceException.class,
          () ->
              GFlagsUtil.mergeSensitiveGFlags(
                  Map.of("ysql_hba_conf_csv", "host all all all ldap ldapbindpasswd=REDACTED"),
                  new HashMap<>(Map.of("ysql_hba_conf_csv", SECRET_REPLACEMENT)),
                  gFlagsValidation,
                  "2.18"));
    }
  }
}
