// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.Util.SYSTEM_PLATFORM_DB;
import static com.yugabyte.yw.models.TaskInfo.State.Failure;
import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.hamcrest.CoreMatchers.containsString;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThat;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyInt;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.inject.Bindings.bind;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.net.HostAndPort;
import com.google.protobuf.ByteString;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.forms.ITaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.Backup.BackupState;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.stream.Collectors;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.Mockito;
import org.mockito.junit.MockitoJUnitRunner;
import org.yb.CommonTypes.TableType;
import org.yb.client.GetTableSchemaResponse;
import org.yb.client.ListTablesResponse;
import org.yb.client.YBClientApi;
import org.yb.client.YbcClient;
import org.yb.master.MasterDdlOuterClass.ListTablesResponsePB.TableInfo;
import org.yb.master.MasterTypes;
import org.yb.ybc.BackupServiceTaskCreateResponse;
import org.yb.ybc.BackupServiceTaskProgressResponse;
import org.yb.ybc.BackupServiceTaskResultRequest;
import org.yb.ybc.BackupServiceTaskResultResponse;
import org.yb.ybc.BackupServiceTaskStage;
import org.yb.ybc.CloudStoreConfig;
import org.yb.ybc.ControllerStatus;
import org.yb.ybc.RpcControllerStatus;
import play.inject.guice.GuiceApplicationBuilder;

@RunWith(MockitoJUnitRunner.class)
public class CreateBackupTest extends CommissionerBaseTest {

  // Verified safe to reuse the application across this class' methods (green strict-stubs + green
  // assertions) despite the strict MockitoJUnitRunner. See reuseAppDespiteStrictMockito().
  @Override
  protected boolean reuseAppDespiteStrictMockito() {
    return true;
  }

  private Universe defaultUniverse;
  private CustomerConfig storageConfig;
  private Users defaultUser;
  private YbcBackupUtil mockYbcBackupUtil = mock(YbcBackupUtil.class);
  private YbcClient mockYbcClient = mock(YbcClient.class);
  private static final UUID TABLE_1_UUID = UUID.randomUUID();
  private static final UUID TABLE_2_UUID = UUID.randomUUID();
  private static final UUID TABLE_3_UUID = UUID.randomUUID();
  private static final UUID TABLE_4_UUID = UUID.randomUUID();
  private static final UUID TABLE_6_UUID = UUID.randomUUID();
  private static final UUID SYSTEM_TABLE_UUID = UUID.randomUUID();

  @Before
  public void setUp() {
    when(mockOperatorStatusUpdaterFactory.create()).thenReturn(mockOperatorStatusUpdater);
    defaultCustomer = ModelFactory.testCustomer();
    defaultUniverse = ModelFactory.createUniverse();
    defaultUser = ModelFactory.testUser(defaultCustomer);
    storageConfig = ModelFactory.createS3StorageConfig(defaultCustomer, "bar");
    List<TableInfo> tableInfoList = new ArrayList<>();
    List<TableInfo> tableInfoList1 = new ArrayList<>();
    List<TableInfo> tableInfoList2 = new ArrayList<>();
    TableInfo ti1 =
        TableInfo.newBuilder()
            .setName("Table1")
            .setNamespace(MasterTypes.NamespaceIdentifierPB.newBuilder().setName("$$$Default0"))
            .setId(ByteString.copyFromUtf8(TABLE_1_UUID.toString()))
            .setTableType(TableType.REDIS_TABLE_TYPE)
            .build();
    TableInfo ti2 =
        TableInfo.newBuilder()
            .setName("Table2")
            .setNamespace(MasterTypes.NamespaceIdentifierPB.newBuilder().setName("$$$Default1"))
            .setId(ByteString.copyFromUtf8(TABLE_2_UUID.toString()))
            .setTableType(TableType.YQL_TABLE_TYPE)
            .build();
    TableInfo ti3 =
        TableInfo.newBuilder()
            .setName("Table3")
            .setNamespace(MasterTypes.NamespaceIdentifierPB.newBuilder().setName("$$$Default2"))
            .setId(ByteString.copyFromUtf8(TABLE_3_UUID.toString()))
            .setTableType(TableType.PGSQL_TABLE_TYPE)
            .build();
    TableInfo ti4 =
        TableInfo.newBuilder()
            .setName("Table4")
            .setNamespace(MasterTypes.NamespaceIdentifierPB.newBuilder().setName("$$$Default2"))
            .setId(ByteString.copyFromUtf8(TABLE_4_UUID.toString()))
            .setTableType(TableType.PGSQL_TABLE_TYPE)
            .build();
    TableInfo ti5 =
        TableInfo.newBuilder()
            .setName("write_read_test")
            .setNamespace(
                MasterTypes.NamespaceIdentifierPB.newBuilder().setName(SYSTEM_PLATFORM_DB))
            .setId(ByteString.copyFromUtf8(SYSTEM_TABLE_UUID.toString()))
            .setTableType(TableType.PGSQL_TABLE_TYPE)
            .build();
    TableInfo ti6 =
        TableInfo.newBuilder()
            .setName("Table6")
            .setNamespace(MasterTypes.NamespaceIdentifierPB.newBuilder().setName("$$$Default3"))
            .setId(ByteString.copyFromUtf8(TABLE_6_UUID.toString()))
            .setTableType(TableType.PGSQL_TABLE_TYPE)
            .build();
    tableInfoList.add(ti1);
    tableInfoList.add(ti2);
    tableInfoList.add(ti3);
    tableInfoList.add(ti4);
    tableInfoList.add(ti5);
    tableInfoList.add(ti6);
    tableInfoList1.add(ti1);
    tableInfoList2.add(ti3);
    tableInfoList2.add(ti4);
    YBClientApi mockClient = mock(YBClientApi.class);
    ListTablesResponse mockListTablesResponse = mock(ListTablesResponse.class);
    GetTableSchemaResponse mockSchemaResponse1 = mock(GetTableSchemaResponse.class);
    GetTableSchemaResponse mockSchemaResponse2 = mock(GetTableSchemaResponse.class);
    GetTableSchemaResponse mockSchemaResponse3 = mock(GetTableSchemaResponse.class);
    mockClient = mock(YBClientApi.class);
    when(mockYBClient.getUniverseClient(any())).thenReturn(mockClient);
    try {
      when(mockClient.getTablesList(null, true, null)).thenReturn(mockListTablesResponse);
      when(mockClient.getTableSchemaByUUID(TABLE_1_UUID.toString().replace("-", "")))
          .thenReturn(mockSchemaResponse1);
      when(mockClient.getTableSchemaByUUID(TABLE_2_UUID.toString().replace("-", "")))
          .thenReturn(mockSchemaResponse2);
      when(mockClient.getTableSchemaByUUID(TABLE_3_UUID.toString().replace("-", "")))
          .thenReturn(mockSchemaResponse3);
      when(mockClient.getLeaderMasterHostAndPort()).thenReturn(HostAndPort.fromHost("127.0.0.1"));
    } catch (Exception e) {
      // Do nothing.
    }
    when(mockListTablesResponse.getTableInfoList()).thenReturn(tableInfoList);
    when(mockSchemaResponse1.getTableType()).thenReturn(TableType.REDIS_TABLE_TYPE);
    when(mockSchemaResponse2.getTableName()).thenReturn("Table2");
    when(mockSchemaResponse2.getNamespace()).thenReturn("$$$Default1");
    when(mockSchemaResponse2.getTableType()).thenReturn(TableType.YQL_TABLE_TYPE);
    when(mockSchemaResponse3.getTableType()).thenReturn(TableType.PGSQL_TABLE_TYPE);
  }

  @Override
  protected GuiceApplicationBuilder configureApplication(GuiceApplicationBuilder builder) {
    // Add YbcBackupUtil binding override BEFORE calling super
    // This ensures it's applied early and takes precedence over any default bindings
    return super.configureApplication(
        builder.overrides(bind(YbcBackupUtil.class).toInstance(mockYbcBackupUtil)));
  }

  private TaskInfo submitTask(ITaskParams backupTableParams) {
    try {
      UUID taskUUID = commissioner.submit(TaskType.CreateBackup, backupTableParams);
      // Set http context
      TestUtils.setFakeHttpContext(defaultUser);
      CustomerTask.create(
          defaultCustomer,
          defaultUniverse.getUniverseUUID(),
          taskUUID,
          CustomerTask.TargetType.Universe,
          CustomerTask.TaskType.Backup,
          "bar");
      return waitForTask(taskUUID);
    } catch (InterruptedException e) {
      assertNull(e.getMessage());
    }
    return null;
  }

  private TaskInfo submitTask(String keyspace, List<UUID> tableUUIDs, TableType backupType) {
    BackupRequestParams backupTableParams = new BackupRequestParams();
    backupTableParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    backupTableParams.customerUUID = defaultCustomer.getUuid();
    BackupRequestParams.KeyspaceTable keyspaceTable = new BackupRequestParams.KeyspaceTable();
    keyspaceTable.keyspace = keyspace;
    keyspaceTable.tableUUIDList = tableUUIDs;
    backupTableParams.keyspaceTableList = Collections.singletonList(keyspaceTable);
    backupTableParams.backupType = backupType;
    backupTableParams.storageConfigUUID = storageConfig.getConfigUUID();
    return submitTask(backupTableParams);
  }

  private TaskInfo submitTask(TableType backupType) {
    BackupRequestParams backupTableParams = new BackupRequestParams();
    backupTableParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    backupTableParams.customerUUID = defaultCustomer.getUuid();
    backupTableParams.backupType = backupType;
    backupTableParams.storageConfigUUID = storageConfig.getConfigUUID();
    return submitTask(backupTableParams);
  }

  private TaskInfo submitTask(UUID backupUUID) {
    BackupRequestParams backupTableParams = new BackupRequestParams();
    backupTableParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    backupTableParams.customerUUID = defaultCustomer.getUuid();
    backupTableParams.backupUUID = backupUUID;
    backupTableParams.storageConfigUUID = storageConfig.getConfigUUID();
    backupTableParams.backupType = TableType.PGSQL_TABLE_TYPE;
    return submitTask(backupTableParams);
  }

  @Test
  public void testUniverseBackupYcql() {
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();
    ShellResponse shellResponse = new ShellResponse();
    shellResponse.message = "{\"snapshot_url\": \"/tmp/backup\", \"backup_size_in_bytes\": 340}";
    shellResponse.code = 0;
    when(mockTableManagerYb.createBackup(any())).thenReturn(shellResponse);

    // Entire universe backup, only YCQL tables
    TaskInfo taskInfo = submitTask(TableType.YQL_TABLE_TYPE);
    verify(mockTableManagerYb, times(1)).createBackup(any());
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testBackupKeyspaceListYsql() {
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();
    ShellResponse shellResponse = new ShellResponse();
    shellResponse.message = "{\"snapshot_url\": \"/tmp/backup\", \"backup_size_in_bytes\": 340}";
    shellResponse.code = 0;
    when(mockTableManagerYb.createBackup(any())).thenReturn(shellResponse);
    BackupRequestParams backupTableParams = new BackupRequestParams();
    backupTableParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    backupTableParams.customerUUID = defaultCustomer.getUuid();
    BackupRequestParams.KeyspaceTable keyspaceTable1 = new BackupRequestParams.KeyspaceTable();
    BackupRequestParams.KeyspaceTable keyspaceTable2 = new BackupRequestParams.KeyspaceTable();
    keyspaceTable1.keyspace = "$$$Default2";
    keyspaceTable2.keyspace = "$$$Default3";
    List<BackupRequestParams.KeyspaceTable> keyspaceTables = new ArrayList<>();
    keyspaceTables.add(keyspaceTable1);
    keyspaceTables.add(keyspaceTable2);
    backupTableParams.keyspaceTableList = keyspaceTables;
    backupTableParams.backupType = TableType.PGSQL_TABLE_TYPE;
    backupTableParams.storageConfigUUID = storageConfig.getConfigUUID();
    // Entire universe backup, only YCQL tables
    TaskInfo taskInfo = submitTask(backupTableParams);
    verify(mockTableManagerYb, times(2)).createBackup(any());
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testMultiTableBackupKeyspace() {
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();
    ShellResponse shellResponse = new ShellResponse();
    shellResponse.message = "{\"snapshot_url\": \"/tmp/backup\", \"backup_size_in_bytes\": 340}";
    shellResponse.code = 0;
    when(mockTableManagerYb.createBackup(any())).thenReturn(shellResponse);

    TaskInfo taskInfo = submitTask("$$$Default1", new ArrayList<>(), TableType.YQL_TABLE_TYPE);
    verify(mockTableManagerYb, times(1)).createBackup(any());
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testMultiTablebackupInvalidKeyspace() {
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();
    TaskInfo taskInfo =
        submitTask("InvalidKeySpace", new ArrayList<>(), TableType.PGSQL_TABLE_TYPE);
    assertEquals(Failure, taskInfo.getTaskState());
    String errMsg = taskInfo.getTaskError().getMessage();
    assertThat(errMsg, containsString("Invalid Keyspaces or no tables to backup"));
    verify(mockTableManagerYb, times(0)).createBackup(any());
  }

  @Test
  public void testUniverseBackupYsql() {
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();
    ShellResponse shellResponse = new ShellResponse();
    shellResponse.message = "{\"snapshot_url\": \"/tmp/backup\", \"backup_size_in_bytes\": 340}";
    shellResponse.code = 0;
    when(mockTableManagerYb.createBackup(any())).thenReturn(shellResponse);

    TaskInfo taskInfo = submitTask(TableType.PGSQL_TABLE_TYPE);
    verify(mockTableManagerYb, times(2)).createBackup(any());
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testMultiTableBackupList() {
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();
    ShellResponse shellResponse = new ShellResponse();
    shellResponse.message = "{\"snapshot_url\": \"/tmp/backup\", \"backup_size_in_bytes\": 340}";
    shellResponse.code = 0;
    when(mockTableManagerYb.createBackup(any())).thenReturn(shellResponse);
    List<UUID> tableUUIDs = new ArrayList<>();
    tableUUIDs.add(TABLE_1_UUID);
    tableUUIDs.add(TABLE_2_UUID);
    tableUUIDs.add(TABLE_3_UUID);
    TaskInfo taskInfo = submitTask("$$$Default1", tableUUIDs, TableType.YQL_TABLE_TYPE);
    verify(mockTableManagerYb, times(1)).createBackup(any());
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testMultiTableBackupIgnore() {
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "false");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();
    TaskInfo taskInfo = submitTask(TableType.YQL_TABLE_TYPE);
    verify(mockTableManagerYb, times(0)).createBackup(any());
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testAbortBackup() {
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();
    ShellResponse shellResponse = new ShellResponse();
    shellResponse.code = ShellResponse.ERROR_CODE_EXECUTION_CANCELLED;
    when(mockTableManagerYb.createBackup(any())).thenReturn(shellResponse);
    TaskInfo taskInfo = submitTask(TableType.YQL_TABLE_TYPE);
    List<Backup> backupList = Backup.fetchAllBackupsByTaskUUID(taskInfo.getUuid());
    assertNotEquals(0, backupList.size());
    backupList.forEach((backup -> assertEquals(BackupState.Stopped, backup.getState())));
  }

  @Test
  public void testBackupTableYbcRetry() {
    // Create 5x number of backups to test against, to help ensure we hit the deadlock condition,
    // which occurs when the task that has dbstate.nodeIp set is not scheduled in the first
    // `yb.task.max_threads` tasks.
    Integer numBackups = mockConfig.getInt("yb.task.max_threads") * 5;
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
          universeDetails.setYbcInstalled(true);
          universeDetails.setEnableYbc(true);
          u.setUniverseDetails(universeDetails);
        });

    // Create a backup with a list of backups, to help ensure we hit the deadlock condition,
    BackupTableParams params = new BackupTableParams();
    params.baseBackupUUID = null;
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.customerUuid = defaultCustomer.getUuid();
    params.storageConfigUUID = storageConfig.getConfigUUID();
    params.backupType = TableType.PGSQL_TABLE_TYPE;
    params.backupList = new ArrayList<>();
    for (int i = 0; i < numBackups; i++) {
      BackupTableParams backupTableParams = new BackupTableParams();
      backupTableParams.customerUuid = defaultCustomer.getUuid();
      backupTableParams.storageConfigUUID = storageConfig.getConfigUUID();
      backupTableParams.backupType = TableType.PGSQL_TABLE_TYPE;
      backupTableParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
      params.backupList.add(backupTableParams);
    }
    Backup backup =
        Backup.create(
            defaultCustomer.getUuid(),
            params,
            Backup.BackupCategory.YB_CONTROLLER,
            Backup.BackupVersion.V2);
    backup.getBackupInfo().initializeBackupDBStates();
    backup
            .getBackupInfo()
            .backupDBStates
            .get(params.backupList.get(numBackups - 1).backupParamsIdentifier)
            .nodeIp =
        "127.0.0.1";
    backup.save();

    // Mocks here
    when(mockYbcManager.getYbcClient(eq(defaultUniverse), any())).thenReturn(mockYbcClient);
    Mockito.doNothing().when(mockYbcManager).deleteYbcBackupTask(any(), any());
    Mockito.doNothing().when(mockYbcManager).validateCloudConfigWithClient(any(), any(), any());
    when(mockYbcBackupUtil.createCloudStoreConfigForNode(any(), any(), any(), any()))
        .thenReturn(CloudStoreConfig.newBuilder().build());
    when(mockYbcClient.backupNamespace(any()))
        .thenReturn(
            BackupServiceTaskCreateResponse.newBuilder()
                .setStatus(RpcControllerStatus.newBuilder().setCode(ControllerStatus.OK).build())
                .build());
    // Mock backupServiceTaskProgress to return success immediately
    // TASK_COMPLETE stage (value 3) with COMPLETE status will exit the polling loop successfully
    when(mockYbcClient.backupServiceTaskProgress(any()))
        .thenReturn(
            BackupServiceTaskProgressResponse.newBuilder()
                .setStage(BackupServiceTaskStage.TASK_COMPLETE)
                .setTaskStatus(ControllerStatus.COMPLETE)
                .setRetryCount(0)
                .build());
    // Mock createYbcBackupResultRequest
    when(mockYbcBackupUtil.createYbcBackupResultRequest(any()))
        .thenReturn(BackupServiceTaskResultRequest.newBuilder().build());
    // Mock backupServiceTaskResult to return success with backup metadata
    // Create a simple JSON response with required fields
    String backupMetadataJson =
        "{\n"
            + "  \"backup_size\": \"1024\",\n"
            + "  \"cloud_store_spec\": {\n"
            + "    \"default_backup_location\": {\n"
            + "      \"bucket\": \"test-bucket\",\n"
            + "      \"cloud_dir\": \"test-dir\"\n"
            + "    }\n"
            + "  },\n"
            + "  \"snapshot_details\": []\n"
            + "}";
    when(mockYbcClient.backupServiceTaskResult(any()))
        .thenReturn(
            BackupServiceTaskResultResponse.newBuilder()
                .setTaskStatus(ControllerStatus.OK)
                .setMetadataJson(backupMetadataJson)
                .setTimeTakenMs(1000L)
                .build());
    // Run task
    TaskInfo taskInfo = submitTask(backup.getBackupUUID());
    assertEquals(Success, taskInfo.getTaskState());
  }

  @Test
  public void testEnableBackupsDuringDDLFlagInSubtasks() {
    // Set enableBackupsDuringDDL runtime config flag to true
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.enableBackupsDuringDDL.getKey(), "true");

    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();

    // Enable YBC for the universe
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
          universeDetails.setYbcInstalled(true);
          universeDetails.setEnableYbc(true);
          u.setUniverseDetails(universeDetails);
        });
    ModelFactory.addNodesToUniverse(defaultUniverse.getUniverseUUID(), 3);

    // Setup YBC mocks
    when(mockYbcManager.getYbcClient(eq(defaultUniverse), any())).thenReturn(mockYbcClient);
    when(mockYbcManager.ybcPingCheck(anyString(), any(), anyInt())).thenReturn(true);
    Mockito.doNothing().when(mockYbcManager).deleteYbcBackupTask(any(), any());
    Mockito.doNothing().when(mockYbcManager).validateCloudConfigWithClient(any(), any(), any());
    when(mockYbcBackupUtil.createCloudStoreConfigForNode(any(), any(), any(), any()))
        .thenReturn(CloudStoreConfig.newBuilder().build());
    when(mockYbcClient.backupNamespace(any()))
        .thenReturn(
            BackupServiceTaskCreateResponse.newBuilder()
                .setStatus(RpcControllerStatus.newBuilder().setCode(ControllerStatus.OK).build())
                .build());
    when(mockYbcClient.backupServiceTaskProgress(any()))
        .thenReturn(
            BackupServiceTaskProgressResponse.newBuilder()
                .setStage(BackupServiceTaskStage.TASK_COMPLETE)
                .setTaskStatus(ControllerStatus.COMPLETE)
                .setRetryCount(0)
                .build());
    when(mockYbcBackupUtil.createYbcBackupResultRequest(any()))
        .thenReturn(BackupServiceTaskResultRequest.newBuilder().build());
    String backupMetadataJson =
        "{\n"
            + "  \"backup_size\": \"1024\",\n"
            + "  \"cloud_store_spec\": {\n"
            + "    \"default_backup_location\": {\n"
            + "      \"bucket\": \"test-bucket\",\n"
            + "      \"cloud_dir\": \"test-dir\"\n"
            + "    }\n"
            + "  },\n"
            + "  \"snapshot_details\": []\n"
            + "}";
    when(mockYbcClient.backupServiceTaskResult(any()))
        .thenReturn(
            BackupServiceTaskResultResponse.newBuilder()
                .setTaskStatus(ControllerStatus.OK)
                .setMetadataJson(backupMetadataJson)
                .setTimeTakenMs(1000L)
                .build());

    // Submit backup task
    TaskInfo taskInfo = submitTask(TableType.PGSQL_TABLE_TYPE);
    assertEquals(Success, taskInfo.getTaskState());

    // Get all subtasks and filter for BackupTableYbc tasks
    List<TaskInfo> subTasks = taskInfo.getSubTasks();
    List<TaskInfo> backupTableYbcSubtasks =
        subTasks.stream()
            .filter(subTask -> subTask.getTaskType().equals(TaskType.BackupTableYbc))
            .collect(Collectors.toList());

    // Validate that all BackupTableYbc subtasks have enableBackupsDuringDDL set to true
    assertNotEquals(
        "Should have at least one BackupTableYbc subtask", 0, backupTableYbcSubtasks.size());
    for (TaskInfo subTask : backupTableYbcSubtasks) {
      JsonNode taskParams = subTask.getTaskParams();
      JsonNode enableBackupsDuringDDLNode = taskParams.get("enableBackupsDuringDDL");
      assertNotEquals(
          "enableBackupsDuringDDL should be present in subtask params",
          null,
          enableBackupsDuringDDLNode);
      assertEquals(
          "enableBackupsDuringDDL should be true", true, enableBackupsDuringDDLNode.booleanValue());
    }
  }

  @Test
  public void testBackupEntryNotCreatedWhenStorageConfigPreCheckFails()
      throws InterruptedException {
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();

    // Enable YBC so that the storage config pre-check validation runs.
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
          universeDetails.setYbcInstalled(true);
          universeDetails.setEnableYbc(true);
          u.setUniverseDetails(universeDetails);
        });

    // Simulate an unusable storage config during asynchronous task execution.
    Mockito.doThrow(new RuntimeException("Invalid storage config"))
        .when(mockBackupHelper)
        .validateStorageConfigForBackupOnUniverse(any(CustomerConfig.class), any(Universe.class));

    BackupRequestParams params = new BackupRequestParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.customerUUID = defaultCustomer.getUuid();
    params.backupType = TableType.PGSQL_TABLE_TYPE;
    params.storageConfigUUID = storageConfig.getConfigUUID();

    UUID taskUUID = commissioner.submit(TaskType.CreateBackup, params);
    TaskInfo taskInfo = waitForTask(taskUUID);
    assertEquals(Failure, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .anyMatch(
                subTask ->
                    subTask.getTaskType().equals(TaskType.BackupStorageConfigValidate)
                        && subTask.getTaskState().equals(Failure)
                        && subTask.getTaskError() != null
                        && subTask.getTaskError().getMessage().contains("Invalid storage config")));
    assertEquals(
        0,
        Backup.fetchByUniverseUUID(defaultCustomer.getUuid(), defaultUniverse.getUniverseUUID())
            .size());
    verify(mockBackupHelper, times(1))
        .validateStorageConfigForBackupOnUniverse(any(CustomerConfig.class), any(Universe.class));
  }

  @Test
  public void testBackupEntryNotCreatedWhenYbaStorageConfigPreCheckFails()
      throws InterruptedException {
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();

    Mockito.doThrow(new RuntimeException("Storage config credentials cannot list objects"))
        .when(mockBackupHelper)
        .validateStorageConfig(any(CustomerConfig.class));

    BackupRequestParams params = new BackupRequestParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.customerUUID = defaultCustomer.getUuid();
    params.backupType = TableType.PGSQL_TABLE_TYPE;
    params.storageConfigUUID = storageConfig.getConfigUUID();

    UUID taskUUID = commissioner.submit(TaskType.CreateBackup, params);
    TaskInfo taskInfo = waitForTask(taskUUID);
    assertEquals(Failure, taskInfo.getTaskState());
    assertTrue(
        taskInfo.getSubTasks().stream()
            .anyMatch(
                subTask ->
                    subTask.getTaskType().equals(TaskType.BackupStorageConfigValidate)
                        && subTask.getTaskState().equals(Failure)
                        && subTask.getTaskError() != null
                        && subTask
                            .getTaskError()
                            .getMessage()
                            .contains("Storage config credentials cannot list objects")));
    assertEquals(
        0,
        Backup.fetchByUniverseUUID(defaultCustomer.getUuid(), defaultUniverse.getUniverseUUID())
            .size());
    verify(mockBackupHelper, times(1)).validateStorageConfig(any(CustomerConfig.class));
    verify(mockBackupHelper, never())
        .validateStorageConfigForBackupOnUniverse(any(CustomerConfig.class), any(Universe.class));
  }

  @Test
  public void testYbcReinstallGivesReadReplicaNodesTheirOwnYbcFlags() throws InterruptedException {
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "true");
    defaultUniverse.updateConfig(config);
    defaultUniverse.save();
    ModelFactory.addNodesToUniverse(defaultUniverse.getUniverseUUID(), 1);
    UserIntent readReplicaIntent =
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .clone();
    readReplicaIntent.numNodes = 1;
    readReplicaIntent.ybcFlags = new HashMap<>(Map.of("v", "1", "max_concurrent_uploads", "4"));
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        ApiUtils.mockUniverseUpdaterWithReadReplica(readReplicaIntent, null /* placementInfo */));
    Universe universe =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.setYbcInstalled(true);
              details.setEnableYbc(true);
              details.getPrimaryCluster().userIntent.ybcFlags = new HashMap<>(Map.of("v", "1"));
              u.setUniverseDetails(details);
            });
    Cluster readReplica = universe.getUniverseDetails().getReadOnlyClusters().get(0);
    // The ping check is unstubbed, so every node's YBC counts as down and is reconfigured.
    when(mockYbcManager.getAnsibleConfigureYbcServerTaskParams(any(), any(), any(), any(), any()))
        .thenAnswer(
            inv -> {
              AnsibleConfigureServers.Params params = new AnsibleConfigureServers.Params();
              params.setUniverseUUID(defaultUniverse.getUniverseUUID());
              return params;
            });

    BackupRequestParams params = new BackupRequestParams();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.customerUUID = defaultCustomer.getUuid();
    params.backupType = TableType.PGSQL_TABLE_TYPE;
    params.storageConfigUUID = storageConfig.getConfigUUID();
    // The backup then fails at BackupTableYbc, as the YBC client isn't mocked; the reinstall runs
    // before it.
    waitForTask(commissioner.submit(TaskType.CreateBackup, params));

    ArgumentCaptor<NodeDetails> nodes = ArgumentCaptor.forClass(NodeDetails.class);
    @SuppressWarnings("unchecked")
    ArgumentCaptor<Map<String, String>> flags = ArgumentCaptor.forClass(Map.class);
    verify(mockYbcManager, atLeastOnce())
        .getAnsibleConfigureYbcServerTaskParams(
            any(), nodes.capture(), flags.capture(), any(), any());
    assertTrue(
        nodes.getAllValues().stream().anyMatch(n -> readReplica.uuid.equals(n.placementUuid)));
    for (int i = 0; i < nodes.getAllValues().size(); i++) {
      NodeDetails node = nodes.getAllValues().get(i);
      assertEquals(
          node.cloudInfo.private_ip,
          readReplica.uuid.equals(node.placementUuid) ? "4" : null,
          flags.getAllValues().get(i).get("max_concurrent_uploads"));
    }
  }
}
