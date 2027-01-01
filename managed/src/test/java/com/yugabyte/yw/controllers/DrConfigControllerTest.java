package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.common.AssertHelper.assertBadRequest;
import static com.yugabyte.yw.common.AssertHelper.assertOk;
import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static com.yugabyte.yw.common.FakeDBApplication.buildTaskInfo;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.common.TestHelper.testDatabase;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.nullable;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.inject.Bindings.bind;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.protobuf.ByteString;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.XClusterScheduler;
import com.yugabyte.yw.commissioner.tasks.XClusterConfigTaskBase;
import com.yugabyte.yw.common.DrConfigStates.State;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformGuiceApplicationBaseTest;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.SoftwareUpgradeHelper;
import com.yugabyte.yw.common.TestHelper;
import com.yugabyte.yw.common.XClusterGlobalObjectsPrecheck;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.common.XClusterUtil;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.common.backuprestore.BackupHelper;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.customer.config.CustomerConfigService;
import com.yugabyte.yw.common.dr.DrConfigHelper;
import com.yugabyte.yw.common.gflags.AutoFlagUtil;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.forms.CreatePitrConfigParams;
import com.yugabyte.yw.forms.DrConfigCreateForm;
import com.yugabyte.yw.forms.DrConfigCreateForm.PitrParams;
import com.yugabyte.yw.forms.DrConfigEditForm;
import com.yugabyte.yw.forms.DrConfigFailoverForm;
import com.yugabyte.yw.forms.DrConfigReplaceReplicaForm;
import com.yugabyte.yw.forms.DrConfigRestartForm;
import com.yugabyte.yw.forms.DrConfigSetDatabasesForm;
import com.yugabyte.yw.forms.DrConfigSetTablesForm;
import com.yugabyte.yw.forms.DrConfigSwitchoverForm;
import com.yugabyte.yw.forms.DrConfigTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.SoftwareUpgradeState;
import com.yugabyte.yw.forms.XClusterConfigCreateFormData.BootstrapParams;
import com.yugabyte.yw.forms.XClusterConfigCreateFormData.BootstrapParams.BootstrapBackupParams;
import com.yugabyte.yw.forms.XClusterConfigRestartFormData.RestartBootstrapParams;
import com.yugabyte.yw.forms.XClusterConfigTaskParams;
import com.yugabyte.yw.metrics.MetricQueryHelper;
import com.yugabyte.yw.models.Audit;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.DrConfig;
import com.yugabyte.yw.models.PitrConfig;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.XClusterConfig.ConfigType;
import com.yugabyte.yw.models.XClusterConfig.XClusterConfigStatusType;
import com.yugabyte.yw.models.XClusterNamespaceConfig;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.CommonTypes;
import org.yb.CommonTypes.TableType;
import org.yb.Schema;
import org.yb.client.GetMasterClusterConfigResponse;
import org.yb.client.GetTableSchemaResponse;
import org.yb.client.GetUniverseReplicationInfoResponse;
import org.yb.client.GetXClusterOutboundReplicationGroupInfoResponse;
import org.yb.client.ListNamespacesResponse;
import org.yb.client.ListTablesResponse;
import org.yb.client.YBClientApi;
import org.yb.master.CatalogEntityInfo;
import org.yb.master.MasterDdlOuterClass;
import org.yb.master.MasterReplicationOuterClass;
import org.yb.master.MasterReplicationOuterClass.GetXClusterOutboundReplicationGroupInfoResponsePB.NamespaceInfoPB;
import org.yb.master.MasterTypes;
import org.yb.master.MasterTypes.RelationType;
import play.Application;
import play.inject.guice.GuiceApplicationBuilder;
import play.libs.Json;
import play.mvc.Http;
import play.mvc.Result;

@RunWith(MockitoJUnitRunner.class)
public class DrConfigControllerTest extends PlatformGuiceApplicationBaseTest {
  private final Commissioner mockCommissioner = mock(Commissioner.class);
  private final MetricQueryHelper mockMetricQueryHelper = mock(MetricQueryHelper.class);
  private final BackupHelper mockBackupHelper = mock(BackupHelper.class);
  private final DrConfigHelper mockDrConfigHelper = mock(DrConfigHelper.class);
  private final CustomerConfigService mockCustomerConfigService = mock(CustomerConfigService.class);
  private final YBClientService mockYBClientService = mock(YBClientService.class);
  private final XClusterUniverseService mockXClusterUniverseService =
      mock(XClusterUniverseService.class);
  private final AutoFlagUtil mockAutoFlagUtil = mock(AutoFlagUtil.class);
  private final SoftwareUpgradeHelper mockSoftwareUpgradeHelper = mock(SoftwareUpgradeHelper.class);
  private final XClusterScheduler mockXClusterScheduler = mock(XClusterScheduler.class);
  private final XClusterGlobalObjectsPrecheck mockXClusterGlobalObjectsPrecheck =
      mock(XClusterGlobalObjectsPrecheck.class);
  private final YBClientApi mockYBClient = mock(YBClientApi.class);
  private final AuditService auditService = spy(new AuditService());

  private Universe sourceUniverse;
  private Universe targetUniverse;
  private Customer defaultCustomer;
  private String authToken;
  private BootstrapBackupParams backupRequestParams;
  private SettableRuntimeConfigFactory settableRuntimeConfigFactory;
  private final List<String> namespaceIds = new ArrayList<>();

  private DrConfigController drConfigController;

  private static String matviewTableId(String namespaceId) {
    return "matview" + namespaceId;
  }

  private CustomerConfig createData(Customer customer) {
    JsonNode formData =
        Json.parse(
            "{\"name\": \"Test\", \"configName\": \"Test\", \"type\": "
                + "\"STORAGE\", \"data\": {\"foo\": \"bar\"},"
                + "\"configUUID\": \"5e8e4887-343b-47dd-a126-71c822904c06\"}");
    return CustomerConfig.createWithFormData(customer.getUuid(), formData);
  }

  private DrConfigCreateForm createDefaultCreateForm(String name) throws Exception {
    return createDefaultCreateForm(name, namespaceIds);
  }

  private DrConfigCreateForm createDefaultCreateForm(String name, Collection<String> dbIds)
      throws Exception {
    return createDefaultCreateForm(name, dbIds, false /* includeMatview */);
  }

  private DrConfigCreateForm createDefaultCreateForm(
      String name, Collection<String> dbIds, boolean includeMatview) throws Exception {
    DrConfigCreateForm createForm = new DrConfigCreateForm();
    createForm.name = name;
    createForm.sourceUniverseUUID = sourceUniverse.getUniverseUUID();
    createForm.targetUniverseUUID = targetUniverse.getUniverseUUID();
    createForm.dbs = new HashSet<>(dbIds);
    createForm.bootstrapParams = new RestartBootstrapParams();
    createForm.bootstrapParams.backupRequestParams = backupRequestParams;

    List<MasterDdlOuterClass.ListTablesResponsePB.TableInfo> tableInfoList = new ArrayList<>();
    for (String namespaceId : namespaceIds) {
      MasterDdlOuterClass.ListTablesResponsePB.TableInfo.Builder table1TableInfoBuilder =
          MasterDdlOuterClass.ListTablesResponsePB.TableInfo.newBuilder()
              .setTableType(TableType.PGSQL_TABLE_TYPE)
              .setId(ByteString.copyFromUtf8(UUID.randomUUID().toString().replace("-", "")))
              .setName("table_1")
              .setRelationType(RelationType.USER_TABLE_RELATION)
              .setNamespace(
                  MasterTypes.NamespaceIdentifierPB.newBuilder()
                      .setName(namespaceId)
                      .setId(ByteString.copyFromUtf8(namespaceId))
                      .build());
      tableInfoList.add(table1TableInfoBuilder.build());
      if (includeMatview) {
        tableInfoList.add(
            MasterDdlOuterClass.ListTablesResponsePB.TableInfo.newBuilder()
                .setTableType(TableType.PGSQL_TABLE_TYPE)
                .setId(ByteString.copyFromUtf8(matviewTableId(namespaceId)))
                .setName("matview_1")
                .setRelationType(RelationType.MATVIEW_TABLE_RELATION)
                .setNamespace(
                    MasterTypes.NamespaceIdentifierPB.newBuilder()
                        .setName(namespaceId)
                        .setId(ByteString.copyFromUtf8(namespaceId))
                        .build())
                .build());
      }
    }

    ListTablesResponse mockListTablesResponse = mock(ListTablesResponse.class);
    when(mockListTablesResponse.getTableInfoList()).thenReturn(tableInfoList);
    when(mockYBClient.getTablesList(nullable(String.class), eq(false), nullable(String.class)))
        .thenReturn(mockListTablesResponse);

    GetMasterClusterConfigResponse fakeClusterConfigResponse =
        new GetMasterClusterConfigResponse(
            0, "", CatalogEntityInfo.SysClusterConfigEntryPB.getDefaultInstance(), null);
    when(mockYBClient.getMasterClusterConfig()).thenReturn(fakeClusterConfigResponse);

    return createForm;
  }

  @Override
  protected Application provideApplication() {
    return new GuiceApplicationBuilder()
        .configure(testDatabase())
        .overrides(bind(Commissioner.class).toInstance(mockCommissioner))
        .overrides(bind(MetricQueryHelper.class).toInstance(mockMetricQueryHelper))
        .overrides(bind(BackupHelper.class).toInstance(mockBackupHelper))
        .overrides(bind(CustomerConfigService.class).toInstance(mockCustomerConfigService))
        .overrides(bind(AutoFlagUtil.class).toInstance(mockAutoFlagUtil))
        .overrides(bind(XClusterUniverseService.class).toInstance(mockXClusterUniverseService))
        .overrides(bind(YBClientService.class).toInstance(mockYBClientService))
        .overrides(bind(XClusterScheduler.class).toInstance(mockXClusterScheduler))
        .overrides(
            bind(XClusterGlobalObjectsPrecheck.class).toInstance(mockXClusterGlobalObjectsPrecheck))
        .overrides(bind(AuditService.class).toInstance(auditService))
        .overrides(bind(SoftwareUpgradeHelper.class).toInstance(mockSoftwareUpgradeHelper))
        .build();
  }

  @Before
  public void setUp() {
    when(mockYBClientService.getUniverseClient(any())).thenReturn(mockYBClient);
    when(mockCustomerConfigService.getOrBadRequest(any(), any())).thenCallRealMethod();
    settableRuntimeConfigFactory = app.injector().instanceOf(SettableRuntimeConfigFactory.class);
    settableRuntimeConfigFactory.globalRuntimeConf().setValue("yb.xcluster.dr.enabled", "true");
    defaultCustomer = ModelFactory.testCustomer();
    Users user = ModelFactory.testUser(defaultCustomer);
    authToken = user.createAuthToken();
    CustomerConfig config = createData(defaultCustomer);
    sourceUniverse = createUniverse("source Universe");
    TestHelper.updateUniverseVersion(sourceUniverse, "2.23.0.0-b394");
    targetUniverse = createUniverse("target Universe");
    TestHelper.updateUniverseVersion(targetUniverse, "2.23.0.0-b394");
    namespaceIds.add(UUID.randomUUID().toString().replace("-", ""));

    backupRequestParams = new BootstrapBackupParams();
    backupRequestParams.storageConfigUUID = config.getConfigUUID();

    drConfigController =
        new DrConfigController(
            mockCommissioner,
            mockMetricQueryHelper,
            mockDrConfigHelper,
            mockYBClientService,
            null,
            mockXClusterUniverseService,
            mockAutoFlagUtil,
            mockXClusterScheduler,
            null,
            mockSoftwareUpgradeHelper);
  }

  @Test
  // Runtime config `yb.xcluster.db_scoped.creationEnabled` = false.
  public void testCreateSuccess() throws Exception {
    settableRuntimeConfigFactory
        .globalRuntimeConf()
        .setValue("yb.xcluster.db_scoped.creationEnabled", "false");
    DrConfigCreateForm data = createDefaultCreateForm("txnDR");
    UUID taskUUID = buildTaskInfo(null, TaskType.CreateDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    GetTableSchemaResponse mockTableSchemaResponseTable1 =
        new GetTableSchemaResponse(
            0,
            "",
            new Schema(Collections.emptyList()),
            "db1",
            "table_1",
            "000030af000030008000000000004000",
            null,
            true,
            CommonTypes.TableType.PGSQL_TABLE_TYPE,
            Collections.emptyList(),
            false);
    when(mockYBClient.getTableSchemaByUUID(any())).thenReturn(mockTableSchemaResponseTable1);
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
            authToken,
            Json.toJson(data));

    assertOk(result);
    List<DrConfig> drConfigs =
        DrConfig.getBetweenUniverses(
            sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID());
    assertEquals(1, drConfigs.size());
    DrConfig drConfig = drConfigs.get(0);
    assertNotNull(drConfig);
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    assertEquals(ConfigType.Txn, xClusterConfig.getType());
  }

  @Test
  // Runtime config `yb.xcluster.db_scoped.creationEnabled` = true for source universe.
  public void testCreateDbScopedSuccess() throws Exception {
    settableRuntimeConfigFactory
        .forUniverse(sourceUniverse)
        .setValue("yb.xcluster.db_scoped.creationEnabled", "true");
    settableRuntimeConfigFactory
        .forUniverse(targetUniverse)
        .setValue("yb.xcluster.db_scoped.creationEnabled", "false");
    DrConfigCreateForm data = createDefaultCreateForm("dbScopedDR");
    UUID taskUUID = buildTaskInfo(null, TaskType.CreateDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
            authToken,
            Json.toJson(data));

    assertOk(result);
    List<DrConfig> drConfigs =
        DrConfig.getBetweenUniverses(
            sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID());
    assertEquals(1, drConfigs.size());
    DrConfig drConfig = drConfigs.get(0);
    assertNotNull(drConfig);
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    assertEquals(ConfigType.Db, xClusterConfig.getType());
  }

  @Test
  public void testCreateDRConfigWhenUpgradeIsInProgress() throws Exception {
    targetUniverse =
        Universe.saveDetails(
            targetUniverse.getUniverseUUID(),
            universe -> {
              universe.getUniverseDetails().softwareUpgradeState = SoftwareUpgradeState.PreFinalize;
            });
    settableRuntimeConfigFactory
        .forUniverse(sourceUniverse)
        .setValue("yb.xcluster.db_scoped.creationEnabled", "true");
    settableRuntimeConfigFactory
        .forUniverse(targetUniverse)
        .setValue("yb.xcluster.db_scoped.creationEnabled", "false");
    DrConfigCreateForm data = createDefaultCreateForm("dbScopedDR");
    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "POST",
                    "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
                    authToken,
                    Json.toJson(data)));

    assertBadRequest(
        result,
        "Cannot configure XCluster/DR config because target universe is not in ready software"
            + " upgrade state.");
  }

  @Test
  // Only target universe has db scoped runtime config set as true.
  public void testNonDbScopedCreate() throws Exception {
    settableRuntimeConfigFactory
        .forUniverse(sourceUniverse)
        .setValue("yb.xcluster.db_scoped.creationEnabled", "false");
    settableRuntimeConfigFactory
        .forUniverse(targetUniverse)
        .setValue("yb.xcluster.db_scoped.creationEnabled", "true");
    GetTableSchemaResponse mockTableSchemaResponseTable1 =
        new GetTableSchemaResponse(
            0,
            "",
            new Schema(Collections.emptyList()),
            "db1",
            "table_1",
            "000030af000030008000000000004000",
            null,
            true,
            CommonTypes.TableType.PGSQL_TABLE_TYPE,
            Collections.emptyList(),
            false);
    when(mockYBClient.getTableSchemaByUUID(any())).thenReturn(mockTableSchemaResponseTable1);
    DrConfigCreateForm data = createDefaultCreateForm("txnDR");
    UUID taskUUID = buildTaskInfo(null, TaskType.CreateDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
            authToken,
            Json.toJson(data));

    assertOk(result);
    List<DrConfig> drConfigs =
        DrConfig.getBetweenUniverses(
            sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID());
    assertEquals(1, drConfigs.size());
    DrConfig drConfig = drConfigs.get(0);
    assertNotNull(drConfig);
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    assertEquals(ConfigType.Txn, xClusterConfig.getType());
  }

  @Test
  // Runtime config `yb.xcluster.db_scoped.creationEnabled` = true.
  public void testSetDatabasesDbScopedSuccess() throws Exception {
    settableRuntimeConfigFactory
        .globalRuntimeConf()
        .setValue("yb.xcluster.db_scoped.creationEnabled", "true");

    for (int i = 0; i < 2; i++) {
      namespaceIds.add(UUID.randomUUID().toString().replace("-", ""));
    }

    DrConfigCreateForm data = createDefaultCreateForm("dbScopedDR", Set.of(namespaceIds.get(0)));
    UUID taskUUID = buildTaskInfo(null, TaskType.CreateDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
            authToken,
            Json.toJson(data));

    assertOk(result);
    List<DrConfig> drConfigs =
        DrConfig.getBetweenUniverses(
            sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID());
    assertEquals(1, drConfigs.size());
    DrConfig drConfig = drConfigs.get(0);
    assertNotNull(drConfig);
    UUID drConfigId = drConfig.getUuid();
    DrConfigSetDatabasesForm setDatabasesData = new DrConfigSetDatabasesForm();
    setDatabasesData.dbs = Set.of(namespaceIds.get(0), namespaceIds.get(1));
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    xClusterConfig.updateStatus(XClusterConfigStatusType.Running);
    drConfig.setState(State.Replicating);
    drConfig.update();

    taskUUID = buildTaskInfo(null, TaskType.EditDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    result =
        doRequestWithAuthTokenAndBody(
            "PUT",
            "/api/customers/"
                + defaultCustomer.getUuid()
                + "/dr_configs/"
                + drConfigId
                + "/set_dbs",
            authToken,
            Json.toJson(setDatabasesData));

    assertOk(result);

    // Try adding a database and deleting a database.
    setDatabasesData.dbs = Set.of(namespaceIds.get(1), namespaceIds.get(2));
    xClusterConfig = drConfig.getActiveXClusterConfig();
    xClusterConfig.updateStatus(XClusterConfigStatusType.Running);

    taskUUID = buildTaskInfo(null, TaskType.EditDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    result =
        doRequestWithAuthTokenAndBody(
            "PUT",
            "/api/customers/"
                + defaultCustomer.getUuid()
                + "/dr_configs/"
                + drConfigId
                + "/set_dbs",
            authToken,
            Json.toJson(setDatabasesData));

    assertOk(result);
  }

  @Test
  // Runtime config `yb.xcluster.db_scoped.creationEnabled` = true.
  public void testSetDatabasesDbScopedSuccessWhenUpgradeIsInProgress() throws Exception {
    settableRuntimeConfigFactory
        .globalRuntimeConf()
        .setValue("yb.xcluster.db_scoped.creationEnabled", "true");
    namespaceIds.add(UUID.randomUUID().toString().replace("-", ""));
    DrConfigCreateForm data = createDefaultCreateForm("dbScopedDR");
    UUID taskUUID = buildTaskInfo(null, TaskType.CreateDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
            authToken,
            Json.toJson(data));

    assertOk(result);
    List<DrConfig> drConfigs =
        DrConfig.getBetweenUniverses(
            sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID());
    assertEquals(1, drConfigs.size());
    DrConfig drConfig = drConfigs.get(0);
    assertNotNull(drConfig);
    UUID drConfigId = drConfig.getUuid();
    DrConfigSetDatabasesForm setDatabasesData = new DrConfigSetDatabasesForm();
    setDatabasesData.dbs = new HashSet<>(namespaceIds);
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    xClusterConfig.updateStatus(XClusterConfigStatusType.Running);
    drConfig.setState(State.Replicating);
    drConfig.update();

    targetUniverse =
        Universe.saveDetails(
            targetUniverse.getUniverseUUID(),
            universe -> {
              universe.getUniverseDetails().softwareUpgradeState = SoftwareUpgradeState.PreFinalize;
            });
    result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "PUT",
                    "/api/customers/"
                        + defaultCustomer.getUuid()
                        + "/dr_configs/"
                        + drConfigId
                        + "/set_dbs",
                    authToken,
                    Json.toJson(setDatabasesData)));

    assertBadRequest(
        result,
        "Cannot configure XCluster/DR config because target universe is not in ready software"
            + " upgrade state.");
  }

  @Test
  // Runtime config `yb.xcluster.db_scoped.creationEnabled` = true.
  public void testSetDatabasesDbScopedFailureNoChange() throws Exception {
    settableRuntimeConfigFactory
        .globalRuntimeConf()
        .setValue("yb.xcluster.db_scoped.creationEnabled", "true");
    DrConfigCreateForm data = createDefaultCreateForm("dbScopedDR");
    UUID taskUUID = buildTaskInfo(null, TaskType.CreateDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
            authToken,
            Json.toJson(data));
    assertOk(result);
    List<DrConfig> drConfigs =
        DrConfig.getBetweenUniverses(
            sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID());
    assertEquals(1, drConfigs.size());
    DrConfig drConfig = drConfigs.get(0);
    assertNotNull(drConfig);
    UUID drConfigId = drConfig.getUuid();
    DrConfigSetDatabasesForm setDatabasesData = new DrConfigSetDatabasesForm();
    String namespaceId = namespaceIds.get(0);
    setDatabasesData.dbs = Set.of(namespaceId);
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    xClusterConfig.updateStatus(XClusterConfigStatusType.Running);
    xClusterConfig.updateStatusForNamespace(namespaceId, XClusterNamespaceConfig.Status.Running);
    drConfig.setState(State.Replicating);
    drConfig.update();

    // Trying to add the existing databases.
    Exception exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                doRequestWithAuthTokenAndBody(
                    "PUT",
                    "/api/customers/"
                        + defaultCustomer.getUuid()
                        + "/dr_configs/"
                        + drConfigId
                        + "/set_dbs",
                    authToken,
                    Json.toJson(setDatabasesData)));
    assertThat(
        exception.getMessage(),
        containsString("The list of new databases to add/remove is empty."));
  }

  @Test
  // Runtime config `yb.xcluster.db_scoped.creationEnabled` = true.
  public void testSetDatabasesDbScopedFailureNoDbs() throws Exception {
    settableRuntimeConfigFactory
        .globalRuntimeConf()
        .setValue("yb.xcluster.db_scoped.creationEnabled", "true");
    DrConfigCreateForm data = createDefaultCreateForm("dbScopedDR");
    UUID taskUUID = buildTaskInfo(null, TaskType.CreateDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
            authToken,
            Json.toJson(data));

    assertOk(result);
    List<DrConfig> drConfigs =
        DrConfig.getBetweenUniverses(
            sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID());
    assertEquals(1, drConfigs.size());
    DrConfig drConfig = drConfigs.get(0);
    assertNotNull(drConfig);
    UUID drConfigId = drConfig.getUuid();
    DrConfigSetDatabasesForm setDatabasesData = new DrConfigSetDatabasesForm();
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    xClusterConfig.updateStatus(XClusterConfigStatusType.Running);
    drConfig.setState(State.Replicating);
    drConfig.update();

    // Try giving an empty list.
    setDatabasesData.dbs = new HashSet<>();
    xClusterConfig = drConfig.getActiveXClusterConfig();
    xClusterConfig.updateStatus(XClusterConfigStatusType.Running);
    Exception exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                doRequestWithAuthTokenAndBody(
                    "PUT",
                    String.format(
                        "/api/customers/%s/dr_configs/%s/set_dbs",
                        defaultCustomer.getUuid(), drConfigId),
                    authToken,
                    Json.toJson(setDatabasesData)));
    assertThat(exception.getMessage(), containsString("error.required"));
  }

  private void setupMockGetUniverseReplicationInfo(
      DrConfig drConfig, String sourceNamespace, String targetNamespace) throws Exception {
    GetUniverseReplicationInfoResponse mockResponse =
        new GetUniverseReplicationInfoResponse(
            0,
            "",
            null,
            CommonTypes.XClusterReplicationType.XCLUSTER_YSQL_DB_SCOPED,
            List.of(
                MasterReplicationOuterClass.GetUniverseReplicationInfoResponsePB.DbScopedInfoPB
                    .newBuilder()
                    .setSourceNamespaceId(sourceNamespace)
                    .setTargetNamespaceId(targetNamespace)
                    .build()),
            Collections.emptyList());
    when(mockYBClient.getUniverseReplicationInfo(
            eq(drConfig.getActiveXClusterConfig().getReplicationGroupName())))
        .thenReturn(mockResponse);
  }

  public void setupMockGetXClusterOutboundReplicationGroupInfo(
      DrConfig drConfig, String sourceNamespace) throws Exception {
    NamespaceInfoPB namespaceInfo =
        NamespaceInfoPB.newBuilder().setNamespaceId(sourceNamespace).clearTableStreams().build();
    GetXClusterOutboundReplicationGroupInfoResponse mockResponse =
        new GetXClusterOutboundReplicationGroupInfoResponse(0, "", null, List.of(namespaceInfo));
    when(mockYBClient.getXClusterOutboundReplicationGroupInfo(
            eq(drConfig.getActiveXClusterConfig().getReplicationGroupName())))
        .thenReturn(mockResponse);
  }

  @Test
  public void testDbScopedSwitchover() throws Exception {
    String sourceNamespace = "sourceNamespace";
    DrConfig drConfig =
        DrConfig.create(
            "test",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            new BootstrapBackupParams(),
            new PitrParams(),
            Set.of(sourceNamespace),
            false);
    drConfig.setState(State.Replicating);
    drConfig.getActiveXClusterConfig().setStatus(XClusterConfigStatusType.Running);
    drConfig.update();
    UUID taskUUID = buildTaskInfo(null, TaskType.SwitchoverDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    String targetNamespace = "targetNamespace";
    setupMockGetUniverseReplicationInfo(drConfig, sourceNamespace, targetNamespace);
    setupMockGetXClusterOutboundReplicationGroupInfo(drConfig, sourceNamespace);
    ListTablesResponse mockListTablesResponse = mock(ListTablesResponse.class);
    when(mockListTablesResponse.getTableInfoList()).thenReturn(Collections.emptyList());
    when(mockYBClient.getTablesList(nullable(String.class), eq(false), nullable(String.class)))
        .thenReturn(mockListTablesResponse);

    DrConfigSwitchoverForm form = new DrConfigSwitchoverForm();
    form.primaryUniverseUuid = sourceUniverse.getUniverseUUID();
    form.drReplicaUniverseUuid = targetUniverse.getUniverseUUID();

    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            String.format(
                "/api/customers/%s/dr_configs/%s/switchover",
                defaultCustomer.getUuid(), drConfig.getUuid()),
            authToken,
            Json.toJson(form));

    assertOk(result);
    verify(mockYBClient, times(2))
        .getUniverseReplicationInfo(
            eq(drConfig.getActiveXClusterConfig().getReplicationGroupName()));
    verify(mockYBClient, times(2))
        .getXClusterOutboundReplicationGroupInfo(
            eq(drConfig.getActiveXClusterConfig().getReplicationGroupName()));
    ArgumentCaptor<DrConfigTaskParams> paramsArgumentCaptor =
        ArgumentCaptor.forClass(DrConfigTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.SwitchoverDrConfig), paramsArgumentCaptor.capture());
    DrConfigTaskParams params = paramsArgumentCaptor.getValue();
    assertEquals(drConfig.getUuid(), params.getDrConfig().getUuid());
    assertEquals(1, params.getDbs().size());
    assertEquals(targetNamespace, params.getDbs().iterator().next());
    assertTrue(params.getNamespaceIdSafetimeEpochUsMap().isEmpty());
    assertTrue(params.getMainTableIndexTablesMap().isEmpty());
    assertTrue(params.getTableInfoList().isEmpty());
    assertTrue(params.getSourceTableIdsWithNoTableOnTargetUniverse().isEmpty());

    XClusterConfig oldXClusterConfig = params.getOldXClusterConfig();
    assertEquals(drConfig.getActiveXClusterConfig().getUuid(), oldXClusterConfig.getUuid());

    XClusterConfig switchoverConfig = params.getXClusterConfig();
    assertEquals(oldXClusterConfig.getType(), switchoverConfig.getType());
    drConfig.refresh();
    assertEquals(2, drConfig.getXClusterConfigs().size());
    assertEquals(switchoverConfig.getUuid(), drConfig.getFailoverXClusterConfig().getUuid());
    assertEquals(1, switchoverConfig.getNamespaces().size());
    XClusterNamespaceConfig namespaceConfig = switchoverConfig.getNamespaces().iterator().next();
    assertEquals(targetNamespace, namespaceConfig.getSourceNamespaceId());
    assertEquals(XClusterNamespaceConfig.Status.Validated, namespaceConfig.getStatus());
    assertTrue(switchoverConfig.getTableDetails().isEmpty());
  }

  @Test
  public void testSwitchoverWhenUpgradeIsInProgress() throws Exception {
    targetUniverse =
        Universe.saveDetails(
            targetUniverse.getUniverseUUID(),
            universe -> {
              universe.getUniverseDetails().softwareUpgradeState = SoftwareUpgradeState.PreFinalize;
            });
    String sourceNamespace = "sourceNamespace";
    DrConfig drConfig =
        DrConfig.create(
            "test",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            new BootstrapBackupParams(),
            new PitrParams(),
            Set.of(sourceNamespace),
            false);
    drConfig.setState(State.Replicating);
    drConfig.getActiveXClusterConfig().setStatus(XClusterConfigStatusType.Running);
    drConfig.update();
    String targetNamespace = "targetNamespace";
    setupMockGetUniverseReplicationInfo(drConfig, sourceNamespace, targetNamespace);
    setupMockGetXClusterOutboundReplicationGroupInfo(drConfig, sourceNamespace);
    ListTablesResponse mockListTablesResponse = mock(ListTablesResponse.class);
    // when(mockListTablesResponse.getTableInfoList()).thenReturn(Collections.emptyList());
    // when(mockYBClient.getTablesList(nullable(String.class), eq(false), nullable(String.class)))
    //     .thenReturn(mockListTablesResponse);

    DrConfigSwitchoverForm form = new DrConfigSwitchoverForm();
    form.primaryUniverseUuid = sourceUniverse.getUniverseUUID();
    form.drReplicaUniverseUuid = targetUniverse.getUniverseUUID();

    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "POST",
                    String.format(
                        "/api/customers/%s/dr_configs/%s/switchover",
                        defaultCustomer.getUuid(), drConfig.getUuid()),
                    authToken,
                    Json.toJson(form)));

    assertBadRequest(
        result,
        "Cannot configure XCluster/DR config because target universe is not in ready software"
            + " upgrade state.");
  }

  @Test
  public void testDbScopedFailover() throws Exception {
    String sourceNamespace = "sourceNamespace";
    DrConfig drConfig =
        DrConfig.create(
            "test",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            new BootstrapBackupParams(),
            new PitrParams(),
            Set.of(sourceNamespace),
            false);
    drConfig.setState(State.Replicating);
    drConfig.getActiveXClusterConfig().setStatus(XClusterConfigStatusType.Running);
    drConfig.update();
    UUID taskUUID = buildTaskInfo(null, TaskType.FailoverDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    String targetNamespace = "targetNamespace";
    setupMockGetUniverseReplicationInfo(drConfig, sourceNamespace, targetNamespace);

    DrConfigFailoverForm form = new DrConfigFailoverForm();
    form.primaryUniverseUuid = sourceUniverse.getUniverseUUID();
    form.drReplicaUniverseUuid = targetUniverse.getUniverseUUID();
    form.namespaceIdSafetimeEpochUsMap = Map.of(targetNamespace, 100L);

    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            String.format(
                "/api/customers/%s/dr_configs/%s/failover",
                defaultCustomer.getUuid(), drConfig.getUuid()),
            authToken,
            Json.toJson(form));

    assertOk(result);
    verify(mockYBClient)
        .getUniverseReplicationInfo(
            eq(drConfig.getActiveXClusterConfig().getReplicationGroupName()));

    ArgumentCaptor<DrConfigTaskParams> paramsArgumentCaptor =
        ArgumentCaptor.forClass(DrConfigTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.FailoverDrConfig), paramsArgumentCaptor.capture());

    DrConfigTaskParams params = paramsArgumentCaptor.getValue();
    assertEquals(drConfig.getUuid(), params.getDrConfig().getUuid());
    assertEquals(1, params.getDbs().size());
    assertEquals(targetNamespace, params.getDbs().iterator().next());
    assertEquals(form.namespaceIdSafetimeEpochUsMap, params.getNamespaceIdSafetimeEpochUsMap());
    assertTrue(params.getMainTableIndexTablesMap().isEmpty());
    assertTrue(params.getTableInfoList().isEmpty());
    assertTrue(params.getSourceTableIdsWithNoTableOnTargetUniverse().isEmpty());

    XClusterConfig oldXClusterConfig = params.getOldXClusterConfig();
    assertEquals(drConfig.getActiveXClusterConfig().getUuid(), oldXClusterConfig.getUuid());

    XClusterConfig failoverConfig = params.getXClusterConfig();
    assertEquals(oldXClusterConfig.getType(), failoverConfig.getType());
    drConfig.refresh();
    assertEquals(2, drConfig.getXClusterConfigs().size());
    assertEquals(failoverConfig.getUuid(), drConfig.getFailoverXClusterConfig().getUuid());
    assertEquals(1, failoverConfig.getNamespaces().size());
    XClusterNamespaceConfig namespaceConfig = failoverConfig.getNamespaces().iterator().next();
    assertEquals(targetNamespace, namespaceConfig.getSourceNamespaceId());
    assertEquals(XClusterNamespaceConfig.Status.Validated, namespaceConfig.getStatus());
    assertTrue(failoverConfig.getTableDetails().isEmpty());
  }

  /**
   * Creates a replicating db scoped DR config in automatic DDL mode that was set up with or without
   * PITR snapshot schedules, and then sets the runtime config to the opposite, as if it was changed
   * after the DR config was created.
   */
  private DrConfig createDrConfigAndFlipSkipSnapshotSchedules(
      String sourceNamespace, boolean skipSnapshotSchedules) {
    DrConfig drConfig =
        DrConfig.create(
            "test",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            new BootstrapBackupParams(),
            new PitrParams(),
            Set.of(sourceNamespace),
            true /* isAutomaticDdlMode */,
            skipSnapshotSchedules);
    drConfig.setState(State.Replicating);
    drConfig.getActiveXClusterConfig().setStatus(XClusterConfigStatusType.Running);
    drConfig.update();
    settableRuntimeConfigFactory
        .globalRuntimeConf()
        .setValue(
            UniverseConfKeys.skipXClusterSnapshotSchedules.getKey(),
            String.valueOf(!skipSnapshotSchedules));
    return drConfig;
  }

  private XClusterConfig switchoverAndGetNewXClusterConfig(boolean skipSnapshotSchedules)
      throws Exception {
    String sourceNamespace = "sourceNamespace";
    DrConfig drConfig =
        createDrConfigAndFlipSkipSnapshotSchedules(sourceNamespace, skipSnapshotSchedules);
    UUID taskUUID = buildTaskInfo(null, TaskType.SwitchoverDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    setupMockGetUniverseReplicationInfo(drConfig, sourceNamespace, "targetNamespace");
    setupMockGetXClusterOutboundReplicationGroupInfo(drConfig, sourceNamespace);
    ListTablesResponse mockListTablesResponse = mock(ListTablesResponse.class);
    when(mockListTablesResponse.getTableInfoList()).thenReturn(Collections.emptyList());
    when(mockYBClient.getTablesList(nullable(String.class), eq(false), nullable(String.class)))
        .thenReturn(mockListTablesResponse);

    DrConfigSwitchoverForm form = new DrConfigSwitchoverForm();
    form.primaryUniverseUuid = sourceUniverse.getUniverseUUID();
    form.drReplicaUniverseUuid = targetUniverse.getUniverseUUID();
    assertOk(
        doRequestWithAuthTokenAndBody(
            "POST",
            String.format(
                "/api/customers/%s/dr_configs/%s/switchover",
                defaultCustomer.getUuid(), drConfig.getUuid()),
            authToken,
            Json.toJson(form)));
    drConfig.refresh();
    return XClusterConfig.getOrBadRequest(drConfig.getFailoverXClusterConfig().getUuid());
  }

  private XClusterConfig failoverAndGetNewXClusterConfig(boolean skipSnapshotSchedules)
      throws Exception {
    String sourceNamespace = "sourceNamespace";
    String targetNamespace = "targetNamespace";
    DrConfig drConfig =
        createDrConfigAndFlipSkipSnapshotSchedules(sourceNamespace, skipSnapshotSchedules);
    UUID taskUUID = buildTaskInfo(null, TaskType.FailoverDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    setupMockGetUniverseReplicationInfo(drConfig, sourceNamespace, targetNamespace);

    DrConfigFailoverForm form = new DrConfigFailoverForm();
    form.primaryUniverseUuid = sourceUniverse.getUniverseUUID();
    form.drReplicaUniverseUuid = targetUniverse.getUniverseUUID();
    form.namespaceIdSafetimeEpochUsMap = Map.of(targetNamespace, 100L);
    assertOk(
        doRequestWithAuthTokenAndBody(
            "POST",
            String.format(
                "/api/customers/%s/dr_configs/%s/failover",
                defaultCustomer.getUuid(), drConfig.getUuid()),
            authToken,
            Json.toJson(form)));
    drConfig.refresh();
    return XClusterConfig.getOrBadRequest(drConfig.getFailoverXClusterConfig().getUuid());
  }

  // Swapping the roles must not change whether the DR config uses PITR snapshot schedules: the new
  // xCluster config takes what is recorded on the one it replaces, not the current runtime config.
  @Test
  public void testDbScopedSwitchoverKeepsSkipSnapshotSchedules() throws Exception {
    assertTrue(
        switchoverAndGetNewXClusterConfig(true /* skipSnapshotSchedules */)
            .isSkipSnapshotSchedules());
  }

  @Test
  public void testDbScopedSwitchoverKeepsSnapshotSchedules() throws Exception {
    assertFalse(
        switchoverAndGetNewXClusterConfig(false /* skipSnapshotSchedules */)
            .isSkipSnapshotSchedules());
  }

  @Test
  public void testDbScopedFailoverKeepsSkipSnapshotSchedules() throws Exception {
    assertTrue(
        failoverAndGetNewXClusterConfig(true /* skipSnapshotSchedules */)
            .isSkipSnapshotSchedules());
  }

  @Test
  public void testDbScopedFailoverKeepsSnapshotSchedules() throws Exception {
    assertFalse(
        failoverAndGetNewXClusterConfig(false /* skipSnapshotSchedules */)
            .isSkipSnapshotSchedules());
  }

  @Test
  public void testDbScopedFailoverWhenUpgradeIsInProgress() throws Exception {

    targetUniverse =
        Universe.saveDetails(
            targetUniverse.getUniverseUUID(),
            universe -> {
              universe.getUniverseDetails().softwareUpgradeState = SoftwareUpgradeState.PreFinalize;
            });

    String sourceNamespace = "sourceNamespace";
    DrConfig drConfig =
        DrConfig.create(
            "test",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            new BootstrapBackupParams(),
            new PitrParams(),
            Set.of(sourceNamespace),
            false);
    drConfig.setState(State.Replicating);
    drConfig.getActiveXClusterConfig().setStatus(XClusterConfigStatusType.Running);
    drConfig.update();

    String targetNamespace = "targetNamespace";
    setupMockGetUniverseReplicationInfo(drConfig, sourceNamespace, targetNamespace);

    DrConfigFailoverForm form = new DrConfigFailoverForm();
    form.primaryUniverseUuid = sourceUniverse.getUniverseUUID();
    form.drReplicaUniverseUuid = targetUniverse.getUniverseUUID();
    form.namespaceIdSafetimeEpochUsMap = Map.of(targetNamespace, 100L);

    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "POST",
                    String.format(
                        "/api/customers/%s/dr_configs/%s/failover",
                        defaultCustomer.getUuid(), drConfig.getUuid()),
                    authToken,
                    Json.toJson(form)));

    assertBadRequest(
        result,
        "Cannot configure XCluster/DR config because target universe is not in ready state");
  }

  @Test
  public void testDbScopedRepair() {
    String sourceNamespace = "sourceNamespace";
    DrConfig drConfig =
        DrConfig.create(
            "test",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            new BootstrapBackupParams(),
            new PitrParams(),
            Set.of(sourceNamespace),
            false);
    drConfig.setState(State.Halted);
    drConfig.getActiveXClusterConfig().setStatus(XClusterConfigStatusType.Initialized);
    drConfig.update();
    UUID taskUUID = buildTaskInfo(null, TaskType.RestartDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    DrConfigRestartForm form = new DrConfigRestartForm();
    form.dbs = Set.of(sourceNamespace);

    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            String.format(
                "/api/customers/%s/dr_configs/%s/restart",
                defaultCustomer.getUuid(), drConfig.getUuid()),
            authToken,
            Json.toJson(form));

    assertOk(result);
    ArgumentCaptor<XClusterConfigTaskParams> paramsArgumentCaptor =
        ArgumentCaptor.forClass(XClusterConfigTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.RestartDrConfig), paramsArgumentCaptor.capture());
    XClusterConfigTaskParams params = paramsArgumentCaptor.getValue();
    assertNotNull(params.getPitrParams());
    assertEquals(drConfig.getActiveXClusterConfig().getDbIds(), params.getDbs());
    assertTrue(params.isForceBootstrap());
  }

  @Test
  public void testDbScopedRepairWhenUpgradeIsInProgress() {
    targetUniverse =
        Universe.saveDetails(
            targetUniverse.getUniverseUUID(),
            universe -> {
              universe.getUniverseDetails().softwareUpgradeState = SoftwareUpgradeState.PreFinalize;
            });
    String sourceNamespace = "sourceNamespace";
    DrConfig drConfig =
        DrConfig.create(
            "test",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            new BootstrapBackupParams(),
            new PitrParams(),
            Set.of(sourceNamespace),
            false);
    drConfig.setState(State.Halted);
    drConfig.getActiveXClusterConfig().setStatus(XClusterConfigStatusType.Initialized);
    drConfig.update();

    DrConfigRestartForm form = new DrConfigRestartForm();
    form.dbs = Set.of(sourceNamespace);

    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "POST",
                    String.format(
                        "/api/customers/%s/dr_configs/%s/restart",
                        defaultCustomer.getUuid(), drConfig.getUuid()),
                    authToken,
                    Json.toJson(form)));

    assertBadRequest(
        result,
        "Cannot configure XCluster/DR config because target universe is not in ready software"
            + " upgrade state.");
  }

  @Test
  public void testDbScopedReplicaReplacement() {
    Universe newReplica = createUniverse("new replication target");
    DrConfig drConfig =
        spy(
            DrConfig.create(
                "test",
                sourceUniverse.getUniverseUUID(),
                targetUniverse.getUniverseUUID(),
                new BootstrapBackupParams(),
                new PitrParams(),
                Set.of("sourceNamespace"),
                false));
    drConfig.setState(State.Replicating);
    drConfig.update();
    UUID taskUUID = buildTaskInfo(null, TaskType.EditDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    DrConfigReplaceReplicaForm form = new DrConfigReplaceReplicaForm();
    form.primaryUniverseUuid = sourceUniverse.getUniverseUUID();
    form.drReplicaUniverseUuid = newReplica.getUniverseUUID();

    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            String.format(
                "/api/customers/%s/dr_configs/%s/replace_replica",
                defaultCustomer.getUuid(), drConfig.getUuid()),
            authToken,
            Json.toJson(form));

    assertOk(result);
    ArgumentCaptor<XClusterConfigTaskParams> paramsArgumentCaptor =
        ArgumentCaptor.forClass(XClusterConfigTaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.EditDrConfig), paramsArgumentCaptor.capture());
    XClusterConfigTaskParams params = paramsArgumentCaptor.getValue();
    assertEquals(drConfig.getActiveXClusterConfig().getDbIds(), params.getDbs());
    assertNotNull(params.getPitrParams());

    drConfig.refresh();
    XClusterConfig newConfig = drConfig.getFailoverXClusterConfig();
    assertNotNull(newConfig);
    assertEquals(newConfig.getDbIds(), drConfig.getActiveXClusterConfig().getDbIds());
    assertTrue(newConfig.getTableIds().isEmpty());
  }

  @Test
  public void testReplicaReplacementWithDifferentFipsMode() {
    Universe newReplica = createUniverse("new replication target");
    Universe.saveDetails(
        newReplica.getUniverseUUID(), u -> u.getUniverseDetails().fipsEnabled = true);
    DrConfig drConfig =
        DrConfig.create(
            "test",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            new BootstrapBackupParams(),
            new PitrParams(),
            Set.of("sourceNamespace"),
            false);
    drConfig.setState(State.Replicating);
    drConfig.update();

    DrConfigReplaceReplicaForm form = new DrConfigReplaceReplicaForm();
    form.primaryUniverseUuid = sourceUniverse.getUniverseUUID();
    form.drReplicaUniverseUuid = newReplica.getUniverseUUID();

    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "POST",
                    String.format(
                        "/api/customers/%s/dr_configs/%s/replace_replica",
                        defaultCustomer.getUuid(), drConfig.getUuid()),
                    authToken,
                    Json.toJson(form)));

    assertBadRequest(
        result,
        String.format(
            "Cannot configure XCluster/DR config between universes '%s' and '%s': one is"
                + " FIPS-enabled and the other is not.",
            sourceUniverse.getName(), newReplica.getName()));
    verify(mockCommissioner, never()).submit(any(), any());
    drConfig.refresh();
    assertEquals(1, drConfig.getXClusterConfigs().size());
  }

  private DrConfig createReplicatingDbScopedDrConfig(boolean automaticDdlMode) {
    DrConfig drConfig =
        DrConfig.create(
            "test",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            new BootstrapBackupParams(),
            new PitrParams(),
            Set.of("sourceNamespace"),
            automaticDdlMode);
    drConfig.setState(State.Replicating);
    drConfig.update();
    return drConfig;
  }

  private Result replaceReplica(DrConfig drConfig, Universe newReplica) {
    DrConfigReplaceReplicaForm form = new DrConfigReplaceReplicaForm();
    form.primaryUniverseUuid = sourceUniverse.getUniverseUUID();
    form.drReplicaUniverseUuid = newReplica.getUniverseUUID();
    return doRequestWithAuthTokenAndBody(
        "POST",
        String.format(
            "/api/customers/%s/dr_configs/%s/replace_replica",
            defaultCustomer.getUuid(), drConfig.getUuid()),
        authToken,
        Json.toJson(form));
  }

  private static Universe universeWithUuid(Universe universe) {
    return argThat(u -> u != null && universe.getUniverseUUID().equals(u.getUniverseUUID()));
  }

  @Test
  // Replacing the replica of an automatic mode config verifies the global objects of the primary
  // against the new replica, not against the current one.
  public void testAutomaticModeReplicaReplacementVerifiesGlobalObjects() {
    Universe newReplica = createUniverse("new replication target");
    DrConfig drConfig = createReplicatingDbScopedDrConfig(true /* automaticDdlMode */);
    UUID taskUUID = buildTaskInfo(null, TaskType.EditDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    assertOk(replaceReplica(drConfig, newReplica));

    verify(mockXClusterGlobalObjectsPrecheck)
        .verifyGlobalObjectsExistOnTarget(
            universeWithUuid(sourceUniverse), universeWithUuid(newReplica));
    verify(mockCommissioner).submit(eq(TaskType.EditDrConfig), any());
  }

  @Test
  // The task drops the working replication before it sets up the new one, so a new replica that
  // lacks global objects must be rejected before the task is submitted and before the DR config
  // is changed.
  public void testAutomaticModeReplicaReplacementWithMissingGlobalObjects() {
    Universe newReplica = createUniverse("new replication target");
    DrConfig drConfig = createReplicatingDbScopedDrConfig(true /* automaticDdlMode */);
    String error = "roles [app_owner] are missing on the target universe";
    doThrow(new PlatformServiceException(Http.Status.BAD_REQUEST, error))
        .when(mockXClusterGlobalObjectsPrecheck)
        .verifyGlobalObjectsExistOnTarget(any(), any());

    Result result = assertPlatformException(() -> replaceReplica(drConfig, newReplica));

    assertBadRequest(result, error);
    verify(mockCommissioner, never()).submit(any(), any());
    drConfig.refresh();
    assertEquals(1, drConfig.getXClusterConfigs().size());
    assertEquals(State.Replicating, drConfig.getState());
  }

  @Test
  // Semi-automatic mode does not replay DDLs on the replica, so global objects are not verified.
  public void testSemiAutomaticModeReplicaReplacementSkipsGlobalObjectsCheck() {
    Universe newReplica = createUniverse("new replication target");
    DrConfig drConfig = createReplicatingDbScopedDrConfig(false /* automaticDdlMode */);
    UUID taskUUID = buildTaskInfo(null, TaskType.EditDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    assertOk(replaceReplica(drConfig, newReplica));

    verify(mockXClusterGlobalObjectsPrecheck, never())
        .verifyGlobalObjectsExistOnTarget(any(), any());
  }

  @Test
  public void testDbScopedReplicaReplacementWhenUpgradeIsInProgress() {
    targetUniverse =
        Universe.saveDetails(
            targetUniverse.getUniverseUUID(),
            universe -> {
              universe.getUniverseDetails().softwareUpgradeState = SoftwareUpgradeState.PreFinalize;
            });

    Universe newReplica = createUniverse("new replication target");
    DrConfig drConfig =
        spy(
            DrConfig.create(
                "test",
                sourceUniverse.getUniverseUUID(),
                targetUniverse.getUniverseUUID(),
                new BootstrapBackupParams(),
                new PitrParams(),
                Set.of("sourceNamespace"),
                false));
    drConfig.setState(State.Replicating);
    drConfig.update();

    DrConfigReplaceReplicaForm form = new DrConfigReplaceReplicaForm();
    form.primaryUniverseUuid = sourceUniverse.getUniverseUUID();
    form.drReplicaUniverseUuid = newReplica.getUniverseUUID();

    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "POST",
                    String.format(
                        "/api/customers/%s/dr_configs/%s/replace_replica",
                        defaultCustomer.getUuid(), drConfig.getUuid()),
                    authToken,
                    Json.toJson(form)));

    assertBadRequest(
        result,
        "Cannot configure XCluster/DR config because target universe is not in ready software"
            + " upgrade state.");
  }

  private void testToggleState(String operation) {
    DrConfig drConfig =
        DrConfig.create(
            "test",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            new BootstrapBackupParams(),
            new PitrParams(),
            Set.of("sourceNamespace"),
            false);
    drConfig.setState(State.Replicating);
    drConfig.getActiveXClusterConfig().setStatus(XClusterConfigStatusType.Running);
    drConfig.update();
    UUID taskUUID = buildTaskInfo(null, TaskType.EditXClusterConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    Result result =
        doRequestWithAuthToken(
            "POST",
            String.format(
                "/api/customers/%s/dr_configs/%s/%s",
                defaultCustomer.getUuid(), drConfig.getUuid(), operation),
            authToken);

    assertOk(result);
    ArgumentCaptor<XClusterConfigTaskParams> paramsArgumentCaptor =
        ArgumentCaptor.forClass(XClusterConfigTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.EditXClusterConfig), paramsArgumentCaptor.capture());
    XClusterConfigTaskParams params = paramsArgumentCaptor.getValue();
    String status = params.getEditFormData().status;
    ArgumentCaptor<Audit.ActionType> auditActionTypeCaptor =
        ArgumentCaptor.forClass(Audit.ActionType.class);
    verify(auditService)
        .createAuditEntryWithReqBody(
            any(Http.Request.class),
            eq(Audit.TargetType.DrConfig),
            eq(drConfig.getUuid().toString()),
            auditActionTypeCaptor.capture(),
            any(),
            eq(taskUUID));
    Audit.ActionType auditActionType = auditActionTypeCaptor.getValue();

    if (operation.equals("pause")) {
      assertEquals("Paused", status);
      assertEquals(Audit.ActionType.Pause, auditActionType);
    } else {
      assertEquals("Running", status);
      assertEquals(Audit.ActionType.Resume, auditActionType);
    }
  }

  @Test
  public void testPause() {
    testToggleState("pause");
  }

  @Test
  public void testResume() {
    testToggleState("resume");
  }

  @Test
  public void testPauseUniversesPrechecks() {
    DrConfig drConfig = createDefaultDrConfig();
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();

    // XClusterConfig not in running state.
    assertThrows(
        PlatformServiceException.class,
        () ->
            drConfigController.pauseUniversesPrechecks(
                xClusterConfig, sourceUniverse, targetUniverse));
    xClusterConfig.setStatus(XClusterConfigStatusType.Running);
    xClusterConfig.update();

    // Precheck should succeed.
    drConfigController.pauseUniversesPrechecks(xClusterConfig, sourceUniverse, targetUniverse);

    // Onprem has no pause command.
    targetUniverse.getUniverseDetails().getPrimaryCluster().userIntent.providerType =
        CloudType.onprem;
    PlatformServiceException onprem =
        assertThrows(
            PlatformServiceException.class,
            () ->
                drConfigController.pauseUniversesPrechecks(
                    xClusterConfig, sourceUniverse, targetUniverse));
    assertEquals(Http.Status.BAD_REQUEST, onprem.getHttpStatus());
    targetUniverse.getUniverseDetails().getPrimaryCluster().userIntent.providerType = CloudType.aws;

    // One universe is paused already.
    sourceUniverse.getUniverseDetails().universePaused = true;
    sourceUniverse.save();
    assertThrows(
        PlatformServiceException.class,
        () ->
            drConfigController.pauseUniversesPrechecks(
                xClusterConfig, sourceUniverse, targetUniverse));
    sourceUniverse.getUniverseDetails().universePaused = false;
    sourceUniverse.save();

    // XCluster is already paused.
    xClusterConfig.setPaused(true);
    assertThrows(
        PlatformServiceException.class,
        () ->
            drConfigController.pauseUniversesPrechecks(
                xClusterConfig, sourceUniverse, targetUniverse));
  }

  @Test
  public void testResumeUniversesPrechecks() {
    DrConfig drConfig = createDefaultDrConfig();
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    sourceUniverse.getUniverseDetails().universePaused = true;
    sourceUniverse.save();
    targetUniverse.getUniverseDetails().universePaused = true;
    targetUniverse.save();

    // XClusterConfig is not paused.
    xClusterConfig.setStatus(XClusterConfigStatusType.Running);
    xClusterConfig.setPaused(false);
    xClusterConfig.update();
    assertThrows(
        PlatformServiceException.class,
        () ->
            drConfigController.resumeUniversesPrechecks(
                xClusterConfig, sourceUniverse, targetUniverse));
    xClusterConfig.setPaused(true);

    // Precheck should succeed.
    drConfigController.resumeUniversesPrechecks(xClusterConfig, sourceUniverse, targetUniverse);

    // One universe is not paused.
    sourceUniverse.getUniverseDetails().universePaused = false;
    sourceUniverse.save();
    assertThrows(
        PlatformServiceException.class,
        () ->
            drConfigController.resumeUniversesPrechecks(
                xClusterConfig, sourceUniverse, targetUniverse));
  }

  public DrConfig createDefaultDrConfig() {
    return DrConfig.create(
        "testing",
        sourceUniverse.getUniverseUUID(),
        targetUniverse.getUniverseUUID(),
        backupRequestParams,
        new PitrParams(),
        Set.of("db1Id"),
        false);
  }

  private void enableAutomaticDdlMode(String ybSoftwareVersion) {
    settableRuntimeConfigFactory
        .forUniverse(sourceUniverse)
        .setValue("yb.xcluster.db_scoped.creationEnabled", "true");
    settableRuntimeConfigFactory
        .forUniverse(sourceUniverse)
        .setValue("yb.xcluster.db_scoped.automatic_ddl.creationEnabled", "true");
    TestHelper.updateUniverseVersion(sourceUniverse, ybSoftwareVersion);
    TestHelper.updateUniverseVersion(targetUniverse, ybSoftwareVersion);
  }

  @Test
  // Automatic mode on a YBDB version that replicates materialized views: the matview in the
  // requested database is accepted and creation succeeds.
  public void testCreateAutomaticModeWithMatviewSupportedVersion() throws Exception {
    enableAutomaticDdlMode(XClusterUtil.MINIMUM_VERSION_MATVIEW_XCLUSTER_SUPPORT_PREVIEW);
    DrConfigCreateForm data =
        createDefaultCreateForm("automaticDR", namespaceIds, true /* includeMatview */);
    UUID taskUUID = buildTaskInfo(null, TaskType.CreateDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
            authToken,
            Json.toJson(data));

    assertOk(result);
    DrConfig drConfig =
        DrConfig.getBetweenUniverses(
                sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID())
            .get(0);
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    assertEquals(ConfigType.Db, xClusterConfig.getType());
    assertTrue(xClusterConfig.isAutomaticDdlMode());
    verify(mockXClusterGlobalObjectsPrecheck)
        .verifyGlobalObjectsExistOnTarget(
            universeWithUuid(sourceUniverse), universeWithUuid(targetUniverse));
    assertTrue(
        XClusterUtil.isMatviewReplicationSupported(
            true /* automaticDdlMode */, sourceUniverse, targetUniverse));
    // The matview is part of the tables the config replicates.
    assertTrue(
        XClusterConfigTaskBase.getTableIds(
                XClusterConfigTaskBase.getRequestedTableInfoList(
                    data.dbs,
                    XClusterConfigTaskBase.getTableInfoList(mockYBClientService, sourceUniverse),
                    XClusterUtil.isMatviewReplicationSupported(xClusterConfig)))
            .contains(matviewTableId(namespaceIds.get(0))));
  }

  @Test
  // Automatic mode on a YBDB version that does not replicate materialized views yet: creation of a
  // database containing a matview still succeeds, and the matview stays out of replication.
  public void testCreateAutomaticModeWithMatviewUnsupportedVersion() throws Exception {
    // This version supports automatic DDL but is one build below matview support.
    enableAutomaticDdlMode("2.29.0.0-b399");
    DrConfigCreateForm data =
        createDefaultCreateForm("automaticDR", namespaceIds, true /* includeMatview */);
    UUID taskUUID = buildTaskInfo(null, TaskType.CreateDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
            authToken,
            Json.toJson(data));

    assertOk(result);
    DrConfig drConfig =
        DrConfig.getBetweenUniverses(
                sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID())
            .get(0);
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    assertTrue(xClusterConfig.isAutomaticDdlMode());
    assertFalse(XClusterUtil.isMatviewReplicationSupported(xClusterConfig));
    assertFalse(
        XClusterConfigTaskBase.getTableIds(
                XClusterConfigTaskBase.getRequestedTableInfoList(
                    data.dbs,
                    XClusterConfigTaskBase.getTableInfoList(mockYBClientService, sourceUniverse),
                    XClusterUtil.isMatviewReplicationSupported(xClusterConfig)))
            .contains(matviewTableId(namespaceIds.get(0))));
  }

  @Test
  // Semi-automatic mode on a YBDB version that replicates materialized views: the matview stays
  // out of replication, and creation still succeeds.
  public void testCreateSemiAutomaticModeWithMatview() throws Exception {
    settableRuntimeConfigFactory
        .forUniverse(sourceUniverse)
        .setValue("yb.xcluster.db_scoped.creationEnabled", "true");
    settableRuntimeConfigFactory
        .forUniverse(sourceUniverse)
        .setValue("yb.xcluster.db_scoped.automatic_ddl.creationEnabled", "false");
    TestHelper.updateUniverseVersion(
        sourceUniverse, XClusterUtil.MINIMUM_VERSION_MATVIEW_XCLUSTER_SUPPORT_PREVIEW);
    TestHelper.updateUniverseVersion(
        targetUniverse, XClusterUtil.MINIMUM_VERSION_MATVIEW_XCLUSTER_SUPPORT_PREVIEW);
    DrConfigCreateForm data =
        createDefaultCreateForm("semiAutomaticDR", namespaceIds, true /* includeMatview */);
    UUID taskUUID = buildTaskInfo(null, TaskType.CreateDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
            authToken,
            Json.toJson(data));

    assertOk(result);
    DrConfig drConfig =
        DrConfig.getBetweenUniverses(
                sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID())
            .get(0);
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    assertEquals(ConfigType.Db, xClusterConfig.getType());
    assertFalse(xClusterConfig.isAutomaticDdlMode());
    assertFalse(XClusterUtil.isMatviewReplicationSupported(xClusterConfig));
    // Semi-automatic mode does not replay DDLs on the replica, so global objects are not verified.
    verify(mockXClusterGlobalObjectsPrecheck, never())
        .verifyGlobalObjectsExistOnTarget(any(), any());
  }

  @Test
  // Automatic mode with global objects missing on the replica: the request is rejected with the
  // reason, and neither a DR config nor a task is created.
  public void testCreateAutomaticModeWithMissingGlobalObjects() throws Exception {
    enableAutomaticDdlMode("2.29.0.0-b399");
    DrConfigCreateForm data = createDefaultCreateForm("automaticDR", namespaceIds);
    String error = "roles [app_owner] are missing on the target universe";
    doThrow(new PlatformServiceException(Http.Status.BAD_REQUEST, error))
        .when(mockXClusterGlobalObjectsPrecheck)
        .verifyGlobalObjectsExistOnTarget(any(), any());

    Result result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "POST",
                    "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
                    authToken,
                    Json.toJson(data)));

    assertBadRequest(result, error);
    verify(mockCommissioner, never()).submit(any(), any());
    assertTrue(
        DrConfig.getBetweenUniverses(
                sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID())
            .isEmpty());
  }

  @Test
  // A dry run reports the same failure as the real request.
  public void testCreateAutomaticModeDryRunVerifiesGlobalObjects() throws Exception {
    enableAutomaticDdlMode("2.29.0.0-b399");
    DrConfigCreateForm data = createDefaultCreateForm("automaticDR", namespaceIds);
    data.dryRun = true;

    // The helper is called directly: the endpoint does not write the audit entry that the test
    // application requires for a dry run.
    DrConfigHelper.DrConfigTaskResult result =
        app.injector()
            .instanceOf(DrConfigHelper.class)
            .createDrConfigTask(defaultCustomer.getUuid(), data);

    assertNotNull(result.message());
    verify(mockXClusterGlobalObjectsPrecheck)
        .verifyGlobalObjectsExistOnTarget(
            universeWithUuid(sourceUniverse), universeWithUuid(targetUniverse));
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  // Adding a database that contains a materialized view keeps working in automatic mode.
  public void testSetDatabasesAutomaticModeWithMatview() throws Exception {
    enableAutomaticDdlMode(XClusterUtil.MINIMUM_VERSION_MATVIEW_XCLUSTER_SUPPORT_PREVIEW);
    namespaceIds.add(UUID.randomUUID().toString().replace("-", ""));

    DrConfigCreateForm data =
        createDefaultCreateForm(
            "automaticDR", Set.of(namespaceIds.get(0)), true /* includeMatview */);
    UUID taskUUID = buildTaskInfo(null, TaskType.CreateDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
            authToken,
            Json.toJson(data));
    assertOk(result);

    DrConfig drConfig =
        DrConfig.getBetweenUniverses(
                sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID())
            .get(0);
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    xClusterConfig.updateStatus(XClusterConfigStatusType.Running);
    drConfig.setState(State.Replicating);
    drConfig.update();

    DrConfigSetDatabasesForm setDatabasesData = new DrConfigSetDatabasesForm();
    setDatabasesData.dbs = new HashSet<>(namespaceIds);
    taskUUID = buildTaskInfo(null, TaskType.EditDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    result =
        doRequestWithAuthTokenAndBody(
            "PUT",
            "/api/customers/"
                + defaultCustomer.getUuid()
                + "/dr_configs/"
                + drConfig.getUuid()
                + "/set_dbs",
            authToken,
            Json.toJson(setDatabasesData));
    assertOk(result);
  }

  @Test
  // The DR set tables path (txn/manual mode) rejects materialized views even when both universes
  // run a YBDB version that replicates them.
  public void testSetTablesWithMatviewRejected() throws Exception {
    settableRuntimeConfigFactory
        .globalRuntimeConf()
        .setValue("yb.xcluster.db_scoped.creationEnabled", "false");
    TestHelper.updateUniverseVersion(
        sourceUniverse, XClusterUtil.MINIMUM_VERSION_MATVIEW_XCLUSTER_SUPPORT_PREVIEW);
    TestHelper.updateUniverseVersion(
        targetUniverse, XClusterUtil.MINIMUM_VERSION_MATVIEW_XCLUSTER_SUPPORT_PREVIEW);

    DrConfigCreateForm data =
        createDefaultCreateForm("txnDR", namespaceIds, true /* includeMatview */);
    UUID taskUUID = buildTaskInfo(null, TaskType.CreateDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    GetTableSchemaResponse mockTableSchemaResponse =
        new GetTableSchemaResponse(
            0,
            "",
            new Schema(Collections.emptyList()),
            namespaceIds.get(0),
            "table_1",
            "000030af000030008000000000004000",
            null,
            true,
            CommonTypes.TableType.PGSQL_TABLE_TYPE,
            Collections.emptyList(),
            false);
    when(mockYBClient.getTableSchemaByUUID(any())).thenReturn(mockTableSchemaResponse);
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + defaultCustomer.getUuid() + "/dr_configs",
            authToken,
            Json.toJson(data));
    assertOk(result);

    DrConfig drConfig =
        DrConfig.getBetweenUniverses(
                sourceUniverse.getUniverseUUID(), targetUniverse.getUniverseUUID())
            .get(0);
    XClusterConfig xClusterConfig = drConfig.getActiveXClusterConfig();
    assertEquals(ConfigType.Txn, xClusterConfig.getType());
    xClusterConfig.updateStatus(XClusterConfigStatusType.Running);
    drConfig.setState(State.Replicating);
    drConfig.update();

    // Ask for every table of the source universe, which includes the materialized view.
    DrConfigSetTablesForm setTablesForm = new DrConfigSetTablesForm();
    setTablesForm.tables =
        new HashSet<>(
            XClusterConfigTaskBase.getTableIds(
                XClusterConfigTaskBase.getTableInfoList(mockYBClientService, sourceUniverse)));
    assertTrue(setTablesForm.tables.contains(matviewTableId(namespaceIds.get(0))));
    // The set-tables computation and its validations are deferred to the SetTablesDrConfig task,
    // so the API accepts the request; the materialized view is rejected when the task computes the
    // set-tables params.
    UUID setTablesTaskUUID = buildTaskInfo(null, TaskType.SetTablesDrConfig);
    when(mockCommissioner.submit(any(), any())).thenReturn(setTablesTaskUUID);
    Result setTablesResult =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/"
                + defaultCustomer.getUuid()
                + "/dr_configs/"
                + drConfig.getUuid()
                + "/set_tables",
            authToken,
            Json.toJson(setTablesForm));
    assertOk(setTablesResult);

    // Pass bootstrapParams as DrConfigController.setTables does; without them a DR config fails
    // the bootstrapParams check before the materialized view check runs.
    BootstrapParams bootstrapParams =
        app.injector()
            .instanceOf(DrConfigHelper.class)
            .getBootstrapParamsFromRestartBootstrapParams(
                drConfig.getBootstrapBackupParams(), setTablesForm.tables);
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                XClusterConfigController.getSetTablesTaskParams(
                    mockYBClientService,
                    xClusterConfig,
                    sourceUniverse,
                    targetUniverse,
                    setTablesForm.tables,
                    bootstrapParams,
                    false /* autoIncludeIndexTables */,
                    true /* dryRun */,
                    true /* validateRequestedChange */));
    assertEquals(
        "Materialized views can be part of replication only for xCluster/DR configs in automatic"
            + " DDL mode; the following requested tables are materialized views: ["
            + matviewTableId(namespaceIds.get(0))
            + "]",
        exception.getMessage());
  }

  private static final String PITR_EDIT_DB_NAME = "db1";
  private static final long PITR_EDIT_RETENTION_PERIOD_SEC = 3600L;
  private static final long PITR_EDIT_SNAPSHOT_INTERVAL_SEC = 600L;

  /** Creates a replicating db-scoped DR config for one database, with no PITR config. */
  private DrConfig createDrConfigForPitrParamsEdit() throws Exception {
    PitrParams pitrParams = new PitrParams();
    pitrParams.retentionPeriodSec = PITR_EDIT_RETENTION_PERIOD_SEC;
    pitrParams.snapshotIntervalSec = PITR_EDIT_SNAPSHOT_INTERVAL_SEC;
    DrConfig drConfig =
        DrConfig.create(
            "test",
            sourceUniverse.getUniverseUUID(),
            targetUniverse.getUniverseUUID(),
            backupRequestParams,
            pitrParams,
            Set.of(namespaceIds.get(0)),
            false /* isAutomaticDdlMode */);
    drConfig.setState(State.Replicating);
    drConfig.getActiveXClusterConfig().setStatus(XClusterConfigStatusType.Running);
    drConfig.update();

    ListNamespacesResponse mockListNamespacesResponse = mock(ListNamespacesResponse.class);
    when(mockListNamespacesResponse.getNamespacesList())
        .thenReturn(
            List.of(
                MasterTypes.NamespaceIdentifierPB.newBuilder()
                    .setId(ByteString.copyFromUtf8(namespaceIds.get(0)))
                    .setName(PITR_EDIT_DB_NAME)
                    .build()));
    when(mockYBClient.getNamespacesList()).thenReturn(mockListNamespacesResponse);
    return drConfig;
  }

  private void attachPitrConfig(DrConfig drConfig, Universe universe, long retentionPeriodSec) {
    CreatePitrConfigParams params = new CreatePitrConfigParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.customerUUID = defaultCustomer.getUuid();
    params.name = "pitr";
    params.keyspaceName = PITR_EDIT_DB_NAME;
    params.tableType = TableType.PGSQL_TABLE_TYPE;
    params.retentionPeriodInSeconds = retentionPeriodSec;
    params.intervalInSeconds = PITR_EDIT_SNAPSHOT_INTERVAL_SEC;
    params.createdForDr = true;
    drConfig.getActiveXClusterConfig().addPitrConfig(PitrConfig.create(UUID.randomUUID(), params));
  }

  /** Requests an edit to the PITR parameters that the DR config already has. */
  private Result editWithUnchangedPitrParams(DrConfig drConfig) {
    DrConfigEditForm form = new DrConfigEditForm();
    form.pitrParams = new PitrParams();
    form.pitrParams.retentionPeriodSec = PITR_EDIT_RETENTION_PERIOD_SEC;
    form.pitrParams.snapshotIntervalSec = PITR_EDIT_SNAPSHOT_INTERVAL_SEC;
    return doRequestWithAuthTokenAndBody(
        "POST",
        String.format(
            "/api/customers/%s/dr_configs/%s/edit", defaultCustomer.getUuid(), drConfig.getUuid()),
        authToken,
        Json.toJson(form));
  }

  private void assertUnchangedPitrParamsEditIsSubmitted(DrConfig drConfig) {
    UUID taskUUID = buildTaskInfo(null, TaskType.EditDrConfigParams);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    assertOk(editWithUnchangedPitrParams(drConfig));

    ArgumentCaptor<DrConfigTaskParams> paramsArgumentCaptor =
        ArgumentCaptor.forClass(DrConfigTaskParams.class);
    verify(mockCommissioner)
        .submit(eq(TaskType.EditDrConfigParams), paramsArgumentCaptor.capture());
    assertEquals(
        PITR_EDIT_RETENTION_PERIOD_SEC,
        paramsArgumentCaptor.getValue().getPitrParams().retentionPeriodSec);
  }

  @Test
  // Every replicated database has a PITR config with the requested parameters on both universes,
  // so there is nothing to do.
  public void testEditUnchangedPitrParamsWithPitrConfigsInSync() throws Exception {
    DrConfig drConfig = createDrConfigForPitrParamsEdit();
    attachPitrConfig(drConfig, sourceUniverse, PITR_EDIT_RETENTION_PERIOD_SEC);
    attachPitrConfig(drConfig, targetUniverse, PITR_EDIT_RETENTION_PERIOD_SEC);

    Result result = assertPlatformException(() -> editWithUnchangedPitrParams(drConfig));

    assertBadRequest(result, "No changes were made to drConfig");
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  // A DR config that was left without PITR configs is repaired by applying the parameters it
  // already has.
  public void testEditUnchangedPitrParamsWithNoPitrConfig() throws Exception {
    DrConfig drConfig = createDrConfigForPitrParamsEdit();

    assertUnchangedPitrParamsEditIsSubmitted(drConfig);
  }

  @Test
  public void testEditUnchangedPitrParamsWithPitrConfigMissingOnOneUniverse() throws Exception {
    DrConfig drConfig = createDrConfigForPitrParamsEdit();
    attachPitrConfig(drConfig, sourceUniverse, PITR_EDIT_RETENTION_PERIOD_SEC);

    assertUnchangedPitrParamsEditIsSubmitted(drConfig);
  }

  @Test
  public void testEditUnchangedPitrParamsWithPitrConfigHavingOtherParams() throws Exception {
    DrConfig drConfig = createDrConfigForPitrParamsEdit();
    attachPitrConfig(drConfig, sourceUniverse, PITR_EDIT_RETENTION_PERIOD_SEC);
    attachPitrConfig(drConfig, targetUniverse, PITR_EDIT_RETENTION_PERIOD_SEC * 2);

    assertUnchangedPitrParamsEditIsSubmitted(drConfig);
  }

  @Test
  // A restart of the whole config that fails before it changes the DR config state leaves the DR
  // config replicating or halted, and only the xCluster config failed. The edit would take the
  // universe locks from the restart, which then could not be retried.
  public void testEditUnchangedPitrParamsAfterFailedRestart() throws Exception {
    DrConfig drConfig = createDrConfigForPitrParamsEdit();
    drConfig.getActiveXClusterConfig().updateStatus(XClusterConfigStatusType.Failed);

    for (State state : List.of(State.Replicating, State.Halted)) {
      drConfig.setState(state);
      drConfig.update();

      Result result = assertPlatformException(() -> editWithUnchangedPitrParams(drConfig));

      assertBadRequest(result, "EditDrConfigParams task is not allowed; with status `Failed`");
    }
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  // The xCluster config stays in this status when a task that changes the replication does not
  // finish.
  public void testEditIsRejectedWhenXClusterConfigIsUpdating() throws Exception {
    DrConfig drConfig = createDrConfigForPitrParamsEdit();
    drConfig.getActiveXClusterConfig().updateStatus(XClusterConfigStatusType.Updating);

    Result result = assertPlatformException(() -> editWithUnchangedPitrParams(drConfig));

    assertBadRequest(result, "EditDrConfigParams task is not allowed; with status `Updating`");
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  // A failed create leaves both the xCluster config and the DR config failed. The edit would mark
  // the DR config as replicating although replication was never set up.
  public void testEditUnchangedPitrParamsAfterFailedCreate() throws Exception {
    DrConfig drConfig = createDrConfigForPitrParamsEdit();
    drConfig.getActiveXClusterConfig().updateStatus(XClusterConfigStatusType.Failed);
    drConfig.setState(State.Failed);
    drConfig.update();

    Result result = assertPlatformException(() -> editWithUnchangedPitrParams(drConfig));

    assertBadRequest(result, "EditDrConfigParams task is not allowed; with state `Failed`");
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  // On a halted DR config the edit only stores the parameters, so the ones it already has are no
  // change, although no PITR config is attached to its xCluster config.
  public void testEditUnchangedPitrParamsOnHaltedDrConfig() throws Exception {
    DrConfig drConfig = createDrConfigForPitrParamsEdit();
    drConfig.getActiveXClusterConfig().updateStatus(XClusterConfigStatusType.Initialized);
    drConfig.setState(State.Halted);
    drConfig.update();

    Result result = assertPlatformException(() -> editWithUnchangedPitrParams(drConfig));

    assertBadRequest(result, "No changes were made to drConfig");
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  public void testEditIsRejectedWhenDrConfigStateDoesNotAllowIt() throws Exception {
    DrConfig drConfig = createDrConfigForPitrParamsEdit();
    DrConfigEditForm form = new DrConfigEditForm();
    form.webhookUrls = List.of("https://example.com/hook");

    for (State state :
        List.of(
            State.Initializing,
            State.Updating,
            State.SwitchoverInProgress,
            State.FailoverInProgress,
            State.Failed)) {
      drConfig.setState(state);
      drConfig.update();

      Result result =
          assertPlatformException(
              () ->
                  doRequestWithAuthTokenAndBody(
                      "POST",
                      String.format(
                          "/api/customers/%s/dr_configs/%s/edit",
                          defaultCustomer.getUuid(), drConfig.getUuid()),
                      authToken,
                      Json.toJson(form)));

      assertBadRequest(
          result, String.format("EditDrConfigParams task is not allowed; with state `%s`", state));
    }
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  public void testEditIsSubmittedWhenDrConfigStateAllowsIt() throws Exception {
    DrConfig drConfig = createDrConfigForPitrParamsEdit();
    DrConfigEditForm form = new DrConfigEditForm();
    form.webhookUrls = List.of("https://example.com/hook");
    when(mockCommissioner.submit(any(), any()))
        .thenAnswer(invocation -> buildTaskInfo(null, TaskType.EditDrConfigParams));

    List<State> states = List.of(State.Replicating, State.Paused, State.Halted);
    for (State state : states) {
      drConfig.setState(state);
      drConfig.update();

      assertOk(
          doRequestWithAuthTokenAndBody(
              "POST",
              String.format(
                  "/api/customers/%s/dr_configs/%s/edit",
                  defaultCustomer.getUuid(), drConfig.getUuid()),
              authToken,
              Json.toJson(form)));
    }
    verify(mockCommissioner, times(states.size())).submit(eq(TaskType.EditDrConfigParams), any());
  }
}
